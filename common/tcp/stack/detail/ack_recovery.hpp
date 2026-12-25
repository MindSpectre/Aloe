#pragma once

#include <algorithm>
#include <aloe/core>
#include <aloe/wire>
#include <cassert>
#include <cstdint>
#include <optional>

#include <congestion_control.hpp>
#include <detail/control_block.hpp>
#include <detail/loss_recovery.hpp>
#include <detail/rack.hpp>
#include <detail/timer_request.hpp>
#include <detail/transmitter.hpp>
#include <tcp_counters.hpp>

namespace aloe::tcp::detail {

    /// One ACK's recovery decisions. Snapshot the episode and reported bytes before touching
    /// the scoreboard. Run after the window update so a resend sees the peer's new limit.
    template <typename StackT>
    class AckRecovery {
        using ControlBlock = detail::ControlBlock<StackT>;
        using Transmitter  = detail::Transmitter<StackT>;
        using Sequence     = wire::TcpSequence;

    public:
        struct Progress {
            std::optional<AckInfo> info{};    ///< Present exactly when SND.UNA advanced.
            std::uint8_t duplicates = 0;      ///< Count including this ACK if it was a duplicate.
            bool reordering         = false;  ///< Either the SACK blocks or the cumulative ACK showed it.
        };

        AckRecovery(ControlBlock& block, Transmitter& transmitter, TcpCounters& counters, const Sequence ack) noexcept
            : block_{block},
              transmitter_{transmitter},
              counters_{counters},
              ack_{ack},
              state_{block.recovery.state()},
              reported_{block.queue.reported_bytes()} {
        }

        /// Count this ACK only once even if an undo also reveals reordering.
        static void record_reordering(ControlBlock& block, TcpCounters& counters) noexcept {
            block.rack.see_reordering();
            ++counters.reordering_seen;
        }

        /// Return the send timer request for the transmitter to apply after any pending FIN.
        [[nodiscard]] TimerRequest on_ack(const Progress& progress,
                                          const std::optional<std::uint32_t> echo) const noexcept {
            if (progress.info && transmitter_.head_reported(block_)) {
                // The peer appears to have discarded data it reported. Skip policy growth and PRR.
                transmitter_.arm_reneging(block_);
                return TimerRequest::preserve();
            }

            const Undo undo = try_undo(progress, echo);
            if (undo == Undo::Held) {
                // A partial ACK answered an original. PRR still steps, but marking and resends wait.
                assert(state_ == RecoveryState::Recovery && progress.info);
                reduce_window(progress, false);
                return TimerRequest::reschedule();
            }

            // Detection uses the window of the state left by the episode exit or undo.
            const bool ended              = end_on_this_ack(undo, progress);
            const bool detect             = block_.sack.in_use() && (block_.rack.advanced() || undo != Undo::None);
            const Rack::Detected detected = detect ? transmitter_.detect(block_) : Rack::Detected{};
            if (ended) {
                // Loss above the old recovery point can start another episode on this same ACK.
                if (block_.queue.lost_bytes() > 0) {
                    begin_recovery(progress);
                }
            } else {
                update_recovery(progress, detected);
            }
            transmitter_.resend_lost(block_);
            if (detected.wait > core::Duration::zero()) {
                return TimerRequest::reorder_after(detected.wait);
            }
            return detect || progress.info ? TimerRequest::reschedule() : TimerRequest::preserve();
        }

    private:
        enum class Undo : std::uint8_t {
            None,
            Restored,  ///< A duplicate report undid a reduction after the episode ended.
            Reopened,  ///< The undo itself ended the episode.
            Held,      ///< Wait for an outstanding resend before deciding.
        };

        /// Follow the undo order of Linux's tcp_fastretrans_alert before marking more loss.
        /// A duplicate report for every resend can restore a reduction even after recovery
        /// ended. In recovery it also reopens the connection, so PRR cannot keep reducing
        /// the restored window. Leave lost marks in place and extend RACK's persistence.
        ///
        /// Loss waits for a cumulative advance before accepting either sign. Clear the
        /// timeout's marks before restoring the window, then deliver that ACK to the policy.
        /// In recovery an ACK of the original can be held while a resend is outstanding.
        /// The recovery point still guards against another reduction after an early undo.
        [[nodiscard]] Undo try_undo(const Progress& progress, const std::optional<std::uint32_t> echo) const noexcept {
            if (!block_.recovery.undo_open()) {
                return Undo::None;
            }
            const bool reported = block_.recovery.every_resend_reported();
            if (reported && state_ != RecoveryState::Loss) {
                const bool reopen = state_ == RecoveryState::Recovery;
                block_.recovery.undo(reopen);
                record_report_undo();
                return reopen ? Undo::Reopened : Undo::Restored;
            }
            if (!progress.info || state_ == RecoveryState::Open || (!reported && !answers_original(echo))) {
                return Undo::None;
            }
            if (state_ == RecoveryState::Loss) {
                transmitter_.clear_all_lost(block_);
                block_.recovery.undo(true);
                block_.recovery.on_ack(*progress.info, ack_);
                if (reported) {
                    record_report_undo();
                } else {
                    ++counters_.undos_original_ack;
                }
                return Undo::Reopened;
            }
            if (!block_.recovery.recovered(ack_)) {
                if (!progress.reordering) {
                    record_reordering(block_, counters_);
                }
                if (transmitter_.resends_out(block_) > 0) {
                    return Undo::Held;
                }
                transmitter_.clear_all_lost(block_);
            }
            block_.recovery.undo(true);
            ++counters_.undos_original_ack;
            return Undo::Reopened;
        }

        void record_report_undo() const noexcept {
            block_.rack.undone_by_report();
            ++counters_.undos_duplicate_sack;
        }

        /// The ACK answers an original (`LossRecovery::answers_original`): its echo, with timestamps and not zero, as
        /// Linux's `tcp_tsopt_ecr_before` reads `rcv_tsecr`, against the timestamp value of the episode's first resend.
        [[nodiscard]] bool answers_original(const std::optional<std::uint32_t> echo) const noexcept {
            const bool stamped                         = block_.timestamps.enabled();
            const std::optional<core::TimePoint> first = block_.recovery.first_resend();
            const std::optional<std::uint32_t> echoed  = stamped && echo && *echo != 0 ? echo : std::nullopt;
            const std::optional<std::uint32_t> resent_at =
                stamped && first ? std::optional{block_.timestamps.value(*first)} : std::nullopt;
            return block_.recovery.answers_original(echoed, resent_at);
        }

        /// End an episode before detection so RACK sees the open state's reordering window.
        /// Only a normal exit counts against its persistence. An undo already reopened the
        /// connection. Either exit can forget the first resend once no copy is outstanding.
        ///
        /// In Loss the policy hears the final ACK before the episode ends. If detection
        /// immediately starts another episode, its target includes that growth. Linux's
        /// tcp_cong_control would see recovery by then and apply PRR instead.
        [[nodiscard]] bool end_on_this_ack(const Undo undo, const Progress& progress) const noexcept {
            if (undo != Undo::Reopened) {
                if (state_ == RecoveryState::Open || !block_.recovery.recovered(ack_)) {
                    return false;
                }
                if (state_ == RecoveryState::Loss && progress.info) {
                    block_.recovery.on_ack(*progress.info, ack_);
                }
                block_.recovery.end(ack_);
                block_.rack.recovery_ended();
            }
            if (!transmitter_.resent_unacknowledged(block_)) {
                block_.recovery.forget_first_resend();
            }
            return true;
        }

        /// An ACK that continued the episode it found, or arrived in Open.
        /// Without SACK the third duplicate or a partial ACK marks the head (RFC 6582).
        /// In recovery PRR owns the window. In Loss the policy hears each advance unless
        /// RACK marked a resend lost, which starts recovery with a new target.
        void update_recovery(const Progress& progress, const Rack::Detected& detected) const noexcept {
            const bool sack = block_.sack.in_use();
            switch (state_) {
                case RecoveryState::Open:
                    if (!sack && progress.duplicates == 3 && block_.recovery.admits(ack_)) {
                        transmitter_.mark_head_lost(block_);
                    }
                    if (block_.queue.lost_bytes() > 0) {
                        begin_recovery(progress);
                    } else if (progress.info) {
                        block_.recovery.on_ack(*progress.info, ack_);
                    }
                    break;
                case RecoveryState::Recovery: {
                    const bool marked = sack ? detected.marked > 0 : progress.info && mark_head();
                    reduce_window(progress, marked);
                    break;
                }
                case RecoveryState::Loss:
                    if (detected.resends_lost > 0) {
                        begin_recovery(progress);
                    } else if (progress.info) {
                        block_.recovery.on_ack(*progress.info, ack_);
                    }
                    break;
            }
        }

        void begin_recovery(const Progress& progress) const noexcept {
            transmitter_.begin_recovery(block_, settle_delivery(progress));
        }

        void reduce_window(const Progress& progress, const bool marked) const noexcept {
            // PRR reads the duplicate count through in_flight_bytes. Settle delivery first.
            const std::uint32_t delivery  = settle_delivery(progress);
            const std::uint32_t in_flight = transmitter_.in_flight_bytes(block_);
            block_.recovery.on_recovery_ack(delivery, in_flight, progress.info && !marked, block_.payload_mss());
        }

        [[nodiscard]] bool mark_head() const noexcept {
            const std::uint32_t lost = block_.queue.lost_bytes();
            transmitter_.mark_head_lost(block_);
            return block_.queue.lost_bytes() != lost;
        }

        /// RFC 9937 section 6.2. A cumulative advance can remove bytes from the reported
        /// total. Add its signed change to the advance to count each byte once.
        /// Without SACK this consumes the duplicate count. Bound the estimate by what the
        /// episode has left to deliver, since a peer can inflate it with duplicates.
        [[nodiscard]] std::uint32_t settle_delivery(const Progress& progress) const noexcept {
            const std::uint32_t advance = progress.info ? progress.info->acked : 0;
            const bool duplicate        = progress.duplicates > 0;
            if (block_.sack.in_use()) {
                return advance + (block_.queue.reported_bytes() - reported_);
            }
            if (state_ != RecoveryState::Recovery) {
                return duplicate ? block_.payload_mss() : advance;
            }
            const std::uint32_t estimate = advance > 0
                                               ? block_.recovery.remove_duplicates(advance, block_.payload_mss())
                                           : duplicate ? block_.payload_mss()
                                                       : 0;
            return std::min(estimate, block_.recovery.undelivered());
        }

        ControlBlock& block_;
        Transmitter& transmitter_;
        TcpCounters& counters_;
        const Sequence ack_;
        const RecoveryState state_;
        const std::uint32_t reported_;
    };

}  // namespace aloe::tcp::detail
