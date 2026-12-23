#pragma once

#include <algorithm>
#include <aloe/core>
#include <aloe/wire>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>

#include <congestion_control.hpp>
#include <detail/ack_recovery.hpp>
#include <detail/control_block.hpp>
#include <detail/loss_recovery.hpp>
#include <detail/stack_context.hpp>
#include <detail/tail_probe.hpp>
#include <detail/transmitter.hpp>
#include <tcp_config.hpp>

namespace aloe::tcp::detail {

    /// Process an acceptable ACK and report the changes for the Receiver to publish. The
    /// handshake uses cumulative accounting alone. On synchronized connections one procedure
    /// orders delivery, RACK, the advertised window, recovery, pending sends and the timer.
    template <typename StackT>
    class AckProcessor {
    public:
        using ControlBlock    = detail::ControlBlock<StackT>;
        using Context         = StackContext<StackT>;
        using Transmitter     = detail::Transmitter<StackT>;
        using Sequence        = wire::TcpSequence;
        using Freed           = Transmitter::Freed;
        using Reported        = Transmitter::Reported;
        using SentNode        = Transmitter::SentNode;
        using DuplicateReport = Transmitter::DuplicateReport;

        /// What an acceptable ACK did, for the Receiver to publish.
        struct Outcome {
            bool advanced = false;  ///< SND.UNA moved forward: `Acked`, and our FIN may be acknowledged.
            bool writable = false;  ///< `writable_bytes()` grew: `Writable`.
        };

        AckProcessor(Context& context, Transmitter& transmitter) noexcept
            : context_{context},
              transmitter_{transmitter} {
        }

        /// The ACK that completes a handshake, of our SYN or SYN-ACK: its entry freed, SND.UNA at `ack`, a sample
        /// taken and the timer stopped with the queue empty (`on_acknowledged`). On a connection that uses SACK the
        /// freed entry gives RACK its first round trip, as Linux's `tcp_clean_rtx_queue` does for the SYN.
        void handshake_acknowledged(ControlBlock& block,
                                    const Sequence ack,
                                    const std::optional<std::uint32_t> echo) noexcept {
            std::ignore = acknowledge(block, ack, echo, block.queue.highest_reported());
            assert(!transmitter_.in_flight(block) && "the handshake's ACK is of SND.NXT: no RTO is left to arm");
        }

        /// The Receiver has checked ack_floor and SND.NXT. Only an ordinary ACK can skip
        /// recovery. Data repeating SND.UNA with unchanged credit still updates WL1 and WL2.
        [[nodiscard, gnu::always_inline]] Outcome on_ack(ControlBlock& block,
                                                         const wire::TcpHeader& header,
                                                         const std::uint16_t payload_length,
                                                         const std::optional<std::uint32_t> echo,
                                                         const std::span<const std::byte> sack) noexcept {
#if !defined(ALOE_TEST_GENERAL_ACKS)
            const Sequence ack = header.acknowledgement;
            if (sack.empty() && ordinary_ack(block, header)) [[likely]] {
                if (payload_length > 0 && ack == block.send.una && block.send.scaled(header.window) == block.send.wnd) {
                    block.rack.on_ack(ack, block.send.nxt, false);
                    block.send.update_window(header);
                    block.probe.answered();
                    return {};
                }
                if (ack == block.send.nxt && ack.after(block.send.una)) [[likely]] {
                    return process_ack<FlightStatus::Drained>(block, header, payload_length, echo, sack);
                }
            }
#endif
            return general_ack(block, header, payload_length, echo, sack);
        }

        /**
         * The end of an acceptable ACK, after its window update: the peer answered, so the probes' count and stamp
         * clear (`ZeroWindowProbe::answered`). A window that opened ends probing; a zero window with nothing in flight
         * starts it: in Established or CloseWait whether or not the application has data, and in any state while a
         * FIN the window did not cover waits in the queue (`shutdown_write`). A FIN that never left must wait for the
         * window again if it closed during a local wait.
         */
        void update_probing(ControlBlock& block) noexcept {
            block.probe.answered();
            if (block.probing()) {
                if (block.send.wnd > 0) {
                    transmitter_.disarm(block);
                }
                return;
            }
            if (block.send.wnd == 0 && !transmitter_.in_flight(block) &&
                (!block.queue.empty() || block.state == State::Established || block.state == State::CloseWait)) {
                if (block.awaiting_send()) {
                    transmitter_.disarm(block);
                }
                transmitter_.start_probing(block);
            }
        }

    private:
        using Recovery = AckRecovery<StackT>;
        using Progress = Recovery::Progress;

        /// Keep recovery, probes, pending RACK work, zero windows and deferred sends on the general path.
        /// A bare ACK of SND.UNA still goes through duplicate classification even when this holds.
        [[nodiscard]] static bool ordinary_ack(const ControlBlock& block, const wire::TcpHeader& header) noexcept {
            // Handshake, close and zero-window transitions need the full procedure.
            if (block.state != State::Established || header.window == 0 || block.send.wnd == 0) {
                return false;
            }
            // Even an open connection can still owe a congestion undo or a tail-probe verdict.
            if (block.recovery.state() != RecoveryState::Open || block.recovery.undo_open() ||
                block.probe_state.verdict_open() || block.probe_state.pending()) {
                return false;
            }
            // A pending detection or scoreboard marks can change what needs retransmission.
            if (block.rack.advanced() || block.queue.reported_segments() != 0 || block.queue.lost_bytes() != 0) {
                return false;
            }
            return !block.send.fin_queued && !block.awaiting_send() && !block.probing();
        }

        /// Facts that have to be read before SND.UNA or the advertised window changes.
        struct Reports {
            bool repeated         = false;
            bool probe_report     = false;
            bool duplicate_report = false;
            bool reordering       = false;
        };

        [[nodiscard]] Reports read_reports(ControlBlock& block,
                                           const wire::TcpHeader& header,
                                           const std::uint16_t payload_length,
                                           const std::span<const std::byte> sack) noexcept {
            const Sequence ack   = header.acknowledgement;
            const Blocks blocks  = read_blocks(block, ack, sack);
            // A probe's own report settles its verdict alone. Only a believed D-SACK
            // of another resend can undo an episode or grow the reordering window.
            const bool probe     = reports_probe(block, blocks);
            const bool duplicate = blocks.duplicate && !probe;
            if (duplicate) {
                block.recovery.on_duplicate_report(*blocks.duplicate);
            }
            // A repeated ACK only counts as a duplicate ACK with data in flight. A tail probe
            // can still use it to settle its verdict after the last entry has been retired.
            const bool repeated = payload_length == 0 && !header.flags.has(wire::TcpFlag::Syn) &&
                                  !header.flags.has(wire::TcpFlag::Fin) && ack == block.send.una &&
                                  block.send.scaled(header.window) == block.send.wnd;
            return {.repeated         = repeated,
                    .probe_report     = probe,
                    .duplicate_report = duplicate,
                    .reordering       = blocks.reordering};
        }

        // Keep the general instantiation out of the ordinary receive path. Both use the
        // same sequence of steps, with recovery and detection compiled out on a drain.
        [[nodiscard]] Outcome general_ack(ControlBlock& block,
                                          const wire::TcpHeader& header,
                                          const std::uint16_t payload_length,
                                          const std::optional<std::uint32_t> echo,
                                          const std::span<const std::byte> sack) noexcept {
            return process_ack<FlightStatus::General>(block, header, payload_length, echo, sack);
        }

        template <FlightStatus Status>
        [[nodiscard, gnu::always_inline]] Outcome process_ack(ControlBlock& block,
                                                              const wire::TcpHeader& header,
                                                              const std::uint16_t payload_length,
                                                              const std::optional<std::uint32_t> echo,
                                                              const std::span<const std::byte> sack) noexcept {
            const Sequence ack       = header.acknowledgement;
            const std::size_t before = transmitter_.writable_bytes(block);
            const Recovery recovery{block, transmitter_, context_.counters, ack};

            // A partially acknowledged head can start below the previous SND.UNA even on a drain.
            constexpr bool drained = Status == FlightStatus::Drained;
            assert(!drained || block.queue.highest_reported() == block.send.una);
            const auto highest    = drained ? std::optional{block.send.una} : block.queue.highest_reported();
            const Reports reports = drained ? Reports{} : read_reports(block, header, payload_length, sack);
            Progress progress{};
            if (drained || ack.after(block.send.una)) {
                progress = acknowledge_data(block, ack, echo, highest);
            } else if (reports.repeated && transmitter_.in_flight(block)) {
                ++context_.counters.duplicate_acks;
                progress.duplicates = block.recovery.count_duplicate();
            }

            // The duplicate report affects RACK only if reordering was known before this ACK.
            if constexpr (drained) {
                assert(block.queue.empty());
                block.rack.on_flight_acked();
            } else {
                block.rack.on_ack(block.send.una, block.send.nxt, reports.duplicate_report);
            }
            progress.reordering = progress.reordering || reports.reordering;
            if (progress.reordering) [[unlikely]] {
                Recovery::record_reordering(block, context_.counters);
            }
            if (!drained && block.probe_state.verdict_open()) {
                on_probe_ack(block, ack, reports.probe_report, reports.repeated && sack.empty());
            }

            // Classify against the old window, resend against the new one. An older ACK can
            // report delivery via SACK but cannot change the peer's window or answer its probes.
            const bool current = drained || !ack.before(block.send.una);
            if (current) {
                block.send.update_window(header);
            }
            if constexpr (drained) {
                block.recovery.template on_ack<Status>(*progress.info, ack);
                block.probe.answered();
                // Credit is capped at one payload MSS. A full offer cannot grow.
                if (before >= progress.info->mss) {
                    return {.advanced = true};
                }
            } else {
                const auto wait = recovery.on_ack(progress, echo);
                // A FIN sent when the window opens can itself arm the send timer. Choose
                // the final timer afterwards, preserving any short RTO for reneging.
                if (current) {
                    update_probing(block);
                    send_unsent(block);
                }
                if (wait) {
                    transmitter_.set_timer(block, *wait);
                }
            }
            return {.advanced = progress.info.has_value(), .writable = transmitter_.writable_bytes(block) > before};
        }

        /// What the cumulative part of an ACK did: the entries it freed, whether one of them, never resent and
        /// reported by no block, lay below the highest sequence reported before, which is reordering, and the
        /// round-trip sample taken.
        struct Cumulative {
            Freed freed{};
            bool reordering = false;
            std::optional<core::Duration> rtt{};
        };

        /// What an ACK's SACK option said.
        struct Blocks {
            bool reordering = false;
            std::optional<wire::TcpSackBlock> duplicate{};  ///< A believed duplicate report.
            /// A duplicate report no longer than the largest window the peer offered, believed or not: what the tail
            /// probe's verdict reads (`reports_probe`).
            std::optional<wire::TcpSackBlock> recognised{};
        };

        /**
         * The first step of an acceptable ACK: its SACK option read into the scoreboard. Nothing on a connection that
         * does not use SACK or with no option. An ACK older than SND.UNA by more than the largest window the peer
         * offered, whose blocks `tcp_sacktag_write_queue` ignores, never reaches it: the Receiver drops every ACK
         * before `SendSequence::ack_floor`, which is never further back. The duplicate report is recognised first, from
         * the option alone, kept for the tail probe's verdict, and counted when believed
         * (`RetransmissionQueue::duplicate_report`); then each other block that is valid marks the entries it covers
         * whole, lowest first, as Linux sorts them, so lower data reported in the same option is not taken for
         * reordering. A believed duplicate report that is valid and names a resent entry a block reported shows
         * reordering. Blocks a correct peer never sends mark nothing and are not an error.
         *
         * One departure from Linux: a duplicate report of the highest entry reported, when that entry was resent, shows
         * reordering as one of a lower entry does, where `tcp_check_sack_reordering` returns for a sequence at or above
         * the highest reported (`tcp_highest_sack_seq`) and counts reordering only below it.
         */
        [[nodiscard]] Blocks
        read_blocks(ControlBlock& block, const Sequence ack, const std::span<const std::byte> sack) noexcept {
            if (!block.sack.in_use() || sack.empty()) {
                return {};
            }
            ++context_.counters.sack_acks_received;
            const std::size_t count =
                std::min(sack.size() / wire::TcpOptions::sack_block_size, wire::TcpOptions::max_sack_blocks);
            const Sequence edge            = ack.after(block.send.una) ? ack : block.send.una;
            const wire::TcpSackBlock first = wire::TcpOptions::read_sack_block(sack, 0);
            const std::optional<wire::TcpSackBlock> second =
                count > 1 ? std::optional{wire::TcpOptions::read_sack_block(sack, 1)} : std::nullopt;
            Blocks blocks{};
            const DuplicateReport report = transmitter_.duplicate_report(block, first, second, ack);
            if (report != DuplicateReport::None) {
                blocks.recognised = first;
            }
            if (report == DuplicateReport::Believed) {
                blocks.duplicate  = first;
                blocks.reordering = valid_block(block, first, edge) && transmitter_.names_reported_resend(block, first);
                ++context_.counters.duplicate_sacks_received;
            }
            std::array<wire::TcpSackBlock, wire::TcpOptions::max_sack_blocks> ordinary{};
            std::size_t used = 0;
            for (std::size_t index = blocks.duplicate ? 1 : 0; index < count; ++index) {
                if (const wire::TcpSackBlock candidate = wire::TcpOptions::read_sack_block(sack, index);
                    valid_block(block, candidate, edge)) {
                    ordinary[used++] = candidate;
                }
            }
            const std::span<wire::TcpSackBlock> valid = std::span{ordinary}.first(used);
            std::ranges::sort(valid, [](const wire::TcpSackBlock& one, const wire::TcpSackBlock& other) noexcept {
                return one.first.before(other.first);  // valid blocks lie within the window: serial order is total
            });
            for (const wire::TcpSackBlock& sack_block : valid) {
                // Each entry newly reported advances RACK (Linux's `tcp_sacktag_one`); a block is no cumulative ACK,
                // so no echo judges a resend here, only the minimum round trip.
                const Reported reported =
                    transmitter_.report(block, sack_block, [this, &block](const SentNode& entry) noexcept {
                        block.rack.advance(entry.sent, entry.first + entry.length, entry.resent(), false, context_.now);
                    });
                blocks.reordering = blocks.reordering || reported.reordering;
            }
            return blocks;
        }

        /**
         * The ACK's duplicate report is the tail probe's: of at most one segment, ending at the end of a probe whose
         * verdict is open, so the original and the probe both arrived. RFC 8985 7.4's "DSACK option matching
         * TLP.end_seq", Linux's `FLAG_DSACK_TLP`, in `tcp_dsack_seen`'s order: after its first test, a report longer
         * than the largest window the peer offered is none (`Blocks::recognised`), and before its second, the count of
         * duplicates against resends, so a report of the probe settles its verdict believed or not. The count still
         * gates all the rest: only a believed report is counted, undoes, or grows RACK's window (`Blocks::duplicate`).
         */
        [[nodiscard]] static bool reports_probe(const ControlBlock& block, const Blocks& blocks) noexcept {
            const std::optional<Sequence> end = block.probe_state.end();
            return end && blocks.recognised && blocks.recognised->end == *end &&
                   static_cast<std::uint32_t>(blocks.recognised->end - blocks.recognised->first) <= block.payload_mss();
        }

        /**
         * The tail probe's ACK, RFC 8985 7.4's `TLP_process_ack` and Linux's `tcp_process_tlp_ack`
         * (`TailProbe::on_ack`), with `plain_duplicate` an ACK that repeats SND.UNA and the window, carries nothing and
         * has no SACK option. A probe both copies of which arrived is counted as needless. One that repaired a loss, an
         * ACK past its end with no duplicate report of it, tells the policy of that loss once, with the flight as a
         * recovery's beginning reads it, and its window becomes the target at once (`LossRecovery::on_repaired`): no
         * state entered, nothing resent, no undo kept. An ACK on the probe's end that says neither leaves the verdict
         * open, for a later ACK or a second probe (`Transmitter::on_tail_probe_timeout`).
         *
         * RFC 8985 7.4.2 reads a plain duplicate as "a DupAck without any SACK option", as here, where Linux's test is
         * that no block newly reported data (`FLAG_DATA_SACKED`): a duplicate that repeats old blocks closes the
         * verdict there and leaves it open here. Neither needs data in flight, which RFC 5681's duplicate ACK does: the
         * probe of a lone segment leaves nothing in flight once its end is acknowledged.
         */
        void on_probe_ack(ControlBlock& block,
                          const Sequence ack,
                          const bool probe_report,
                          const bool plain_duplicate) noexcept {
            switch (block.probe_state.on_ack(ack, probe_report, plain_duplicate)) {
                case TailProbe::Verdict::Open:
                    break;
                case TailProbe::Verdict::Needless:
                    ++context_.counters.tail_probes_needless;
                    break;
                case TailProbe::Verdict::Repaired:
                    block.recovery.on_repaired(block.send.flight(), block.payload_mss());
                    ++context_.counters.tail_probe_recoveries;
                    break;
            }
        }

        /**
         * Linux's `tcp_is_sackblock_valid` for a block that touches the entries, with `edge` the later of the ACK and
         * SND.UNA, where SND.UNA is about to be: it starts before it ends and before SND.NXT, it ends at or before
         * SND.NXT, and it starts after `edge`. A duplicate report at or below `edge` touches no entry.
         */
        [[nodiscard]] static bool
        valid_block(const ControlBlock& block, const wire::TcpSackBlock& sack_block, const Sequence edge) noexcept {
            return sack_block.first.before(sack_block.end) && sack_block.first.before(block.send.nxt) &&
                   !sack_block.end.after(block.send.nxt) && sack_block.first.after(edge);
        }

        /// The head that never left, the FIN of a close the peer's window did not cover: sent once the window covers
        /// it, as Linux's `tcp_push_pending_frames` on an ACK. A local retry already owns a stalled head.
        void send_unsent(ControlBlock& block) noexcept {
            if (block.queue.empty() || transmitter_.in_flight(block) || block.awaiting_send()) {
                return;
            }
            if (const typename Transmitter::SentNode& head = transmitter_.head(block);
                !block.send.covers(head.first + head.length)) {
                return;
            }
            transmitter_.send_fin(block, block.queue.head());
        }

        /**
         * SND.UNA moves to `ack`, here alone, and the sum of its advances with it, which the bound on an old ACK reads
         * (`SendSequence::ack_floor`): the queue frees what it covers (`Transmitter::acknowledge`; a partial entry
         * stays whole), then the sample and the timer (`on_acknowledged`). On a connection that uses SACK each entry it
         * frees that no block reported advances RACK, as Linux's `tcp_clean_rtx_queue` calls `tcp_rack_advance`
         * unless `tcp_skb_spurious_retrans`: a resend is skipped when the ACK's echo is older than the resend
         * (`echo_before`). One such entry never resent that lies below `highest`, the highest sequence reported
         * before this ACK, filled a hole: reordering, as Linux's `tcp_check_sack_reordering` sees it there.
         */
        [[nodiscard, gnu::always_inline]] Cumulative acknowledge(ControlBlock& block,
                                                                 const Sequence ack,
                                                                 const std::optional<std::uint32_t> echo,
                                                                 const std::optional<Sequence> highest) noexcept {
            bool reordering   = false;
            const bool sack   = block.sack.in_use();
            const Freed freed = transmitter_.acknowledge(
                block, ack, [this, &block, &reordering, sack, echo, highest](const SentNode& entry) noexcept {
                    if (!sack) {
                        return;
                    }
                    const bool resent = entry.resent();
                    block.rack.advance(entry.sent,
                                       entry.first + entry.length,
                                       resent,
                                       resent && echo_before(block, echo, entry.sent),
                                       context_.now);
                    reordering = reordering || (!resent && highest && entry.first.before(*highest));
                });
            block.send.count_acked(static_cast<std::uint32_t>(ack - block.send.una));  // Linux's bytes_acked
            block.send.una = ack;
            return {.freed = freed, .reordering = reordering, .rtt = on_acknowledged(block, freed, echo)};
        }

        /// The ACK's echo names a transmission older than the one at `sent`: the ACK cannot be for that transmission.
        /// Nothing without timestamps, without an echo, or with an echo of zero, as Linux's `tcp_skb_spurious_retrans`
        /// reads `rcv_tsecr`.
        [[nodiscard]] static bool echo_before(const ControlBlock& block,
                                              const std::optional<std::uint32_t> echo,
                                              const core::TimePoint sent) noexcept {
            return block.timestamps.enabled() && echo && *echo != 0 &&
                   static_cast<std::int32_t>(*echo - block.timestamps.value(sent)) < 0;
        }

        /**
         * SND.UNA moved forward. The retry count clears. The round-trip sample follows Linux's `tcp_clean_rtx_queue`
         * and `tcp_ack_update_rtt`: from the oldest entry the ACK freed, measured from its transmission, when no entry
         * it freed left more than once (Karn's rule); else, on a connection with timestamps, from the ACK's echo, which
         * names the transmission it answers, so the echo on the ACK of a resend ends the backoff too
         * (`Timestamps::sample`). The sample feeds RACK's minimum round trip too, as Linux's `tcp_update_rtt_min`, and
         * lets the next tail probe go (RFC 8985 7.3: a sample since the last probe; `TailProbe::sampled`). The
         * RTO restarts from now while anything is in flight and the timer stops when nothing is, RFC 6298's rule, which
         * covers RFC 6582's re-arm on a partial ACK; a head that never left, the FIN a close holds for the window, is
         * `send_unsent`'s or the probes'. The restart records the RTO's moment only
         * (`Transmitter::restart_rto_moment`): the ACK's last step arms the wheel once, with the kind it chooses
         * (`Transmitter::set_timer`), or reneging arms the RTO short. A partial ACK frees nothing, samples only from
         * its echo, and restarts the RTO. Returns the sample taken, if any.
         *
         * Where this departs from Linux: the echo of a partial ACK that frees no whole entry gives a sample, where
         * `tcp_clean_rtx_queue` sets no `FLAG_DATA_ACKED` for it and `tcp_ack_update_rtt` takes none, so an RTO after
         * such an ACK can fall a tick away from Linux's.
         */
        [[gnu::always_inline]] std::optional<core::Duration> on_acknowledged(
            ControlBlock& block, const Transmitter::Freed& freed, const std::optional<std::uint32_t> echo) noexcept {
            block.retransmit_count = 0;
            const std::optional<core::Duration> sample =
                freed.length > 0 && !freed.resent
                    ? std::optional{std::max<core::Duration>(context_.now - freed.sent, core::Duration::zero())}
                    : block.timestamps.sample(echo, context_.now);
            if (sample) {
                block.rtt.sample(*sample, context_.config.rto_min, context_.config.rto_max);
                block.rack.sample(*sample, context_.now);
                block.probe_state.sampled();
                ++context_.counters.rtt_samples;
            }
            if (transmitter_.in_flight(block)) {
                transmitter_.restart_rto_moment(block);
            } else {
                transmitter_.disarm(block);
            }
            return sample;
        }

        /// An ACK of new data on a synchronized connection: the entries it frees, SND.UNA, the sample and the timer
        /// (`acknowledge`). Returns what the policy reads of it, should it hear of this ACK
        /// (`AckRecovery::update_recovery`), with the window's use as the sends recorded it (`WindowUse`), before
        /// anything this ACK lets out; and whether it showed reordering.
        [[nodiscard, gnu::always_inline]] Progress acknowledge_data(ControlBlock& block,
                                                                    const Sequence ack,
                                                                    const std::optional<std::uint32_t> echo,
                                                                    const std::optional<Sequence> highest) noexcept {
            const std::uint32_t flight_before = block.send.flight();
            const auto acked                  = static_cast<std::uint32_t>(ack - block.send.una);
            const Cumulative cumulative       = acknowledge(block, ack, echo, highest);
            block.recovery.on_advance(ack);
            return Progress{
                .info       = AckInfo{.acked             = acked,
                                      .flight            = flight_before,
                                      .mss               = block.payload_mss(),
                                      .rtt               = cumulative.rtt,
                                      .now               = context_.now,
                                      .sent              = cumulative.freed.newest_sent,
                                      .delivered         = block.queue.delivered(),
                                      .delivered_at_send = cumulative.freed.delivered_at_send,
                                      .app_limited       = cumulative.freed.app_limited,
                                      .window_limited    = block.window_use.limited(),
                                      .largest_flight    = block.window_use.largest_flight()},
                .reordering = cumulative.reordering
            };
        }

        Context& context_;
        Transmitter& transmitter_;
    };

}  // namespace aloe::tcp::detail
