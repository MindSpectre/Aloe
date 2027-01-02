#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/net>
#include <aloe/stream>
#include <aloe/wire>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#include <detail/ack_policy.hpp>
#include <detail/ack_processor.hpp>
#include <detail/control_block.hpp>
#include <detail/isn_generator.hpp>
#include <detail/lifecycle.hpp>
#include <detail/reassembly_queue.hpp>
#include <detail/receive_window.hpp>
#include <detail/stack_context.hpp>
#include <detail/transmitter.hpp>
#include <flow_table.hpp>
#include <tcp_config.hpp>

namespace aloe::tcp::detail {

    /**
     * @brief What a datagram does to a connection: the header and checksum, the lookup, the handshake, RFC 9293's
     * order on a synchronized connection (in SynReceived the ACK of the SYN-ACK first, then PAWS, the sequence check,
     * RST, SYN, ACK, payload, FIN, a segment at RCV.NXT with no room for its payload going as far as its ACK before
     * the payload is refused) with RFC 5961's positions for a RST, its rules for a SYN and for an ACK and their
     * challenge ACKs, the answers that go through the connection's limiter, the hold of a segment above a gap and the
     * join when it fills, the reset of a released connection that data arrives for, and `consume`. It can cache the
     * last flow lookup. It drives the block's receive side, reassembly queue and limiter, hands an acceptable ACK to
     * the AckProcessor, leaves every change of the connection's state to the Lifecycle and sends through the
     * Transmitter, in place, as each step of the procedure asks.
     */
    template <typename StackT>
    class Receiver {
    public:
        using Packet       = typename StackT::Packet;
        using ControlBlock = detail::ControlBlock<StackT>;
        using Context      = StackContext<StackT>;
        using Lifecycle    = detail::Lifecycle<StackT>;
        using AckProcessor = detail::AckProcessor<StackT>;
        using Transmitter  = detail::Transmitter<StackT>;
        using Datagram     = net::Ipv4Datagram<Packet>;
        using Sequence     = wire::TcpSequence;

        Receiver(Context& context, Lifecycle& lifecycle, AckProcessor& acks, Transmitter& transmitter) noexcept
            : context_{context},
              lifecycle_{lifecycle},
              acks_{acks},
              transmitter_{transmitter} {
        }

        /// One datagram IP sorted out, at the context's stamp; the packet is moved out when it is held.
        template <typename Handler>
        void on_datagram(Datagram& datagram, Handler* handler) noexcept {
            ++context_.counters.segments_received;
            // Check the whole segment before l4() forms its span. Every trim below only narrows this range.
            const std::uint32_t l4_offset = std::uint32_t{datagram.l3_offset} + datagram.l3_length;
            if (l4_offset + datagram.l4_length > datagram.packet.size()) {
                ++context_.counters.dropped_bad_slice;
                return;
            }
            const std::span<std::byte> l4               = datagram.l4();
            const std::optional<wire::TcpHeader> header = wire::TcpHeader::parse(l4);
            if (!header) {
                ++context_.counters.dropped_bad_header;
                return;
            }
            Segment segment{.header         = *header,
                            .frame_offset   = l4_offset + header->data_offset,
                            .payload_length = static_cast<std::uint16_t>(l4.size() - header->data_offset),
                            .mss            = std::nullopt,
                            .base_hash      = 0,
                            .ts_value       = std::nullopt,
                            .ts_echo        = std::nullopt,
                            .window_scale   = std::nullopt,
                            .sack_permitted = false,
                            .sack           = {}};
            if (header->data_offset > wire::TcpHeader::size) {
                const auto bytes = std::span<const std::byte>{l4}.subspan(wire::TcpHeader::size,
                                                                          header->data_offset - wire::TcpHeader::size);
                if (const auto timestamps = wire::TcpOptions::parse_aligned_timestamps(bytes)) {
                    segment.ts_value = timestamps->value;
                    segment.ts_echo  = timestamps->echo;
                } else if (!parse_options(segment, bytes)) {
                    ++context_.counters.dropped_bad_header;
                    return;
                }
            }
            if (!checksum_ok(datagram)) {
                ++context_.counters.dropped_bad_checksum;
                return;
            }
            ControlBlock* const found = lookup(datagram, segment);
            if (found == nullptr) {
                const bool opening = header->flags.has(wire::TcpFlag::Syn) && !header->flags.has(wire::TcpFlag::Ack) &&
                                     !header->flags.has(wire::TcpFlag::Rst);
                if (opening && lifecycle_.table().listening(header->destination_port)) {
                    passive_open(datagram, segment);
                    return;
                }
                ++context_.counters.dropped_no_connection;
                if (!header->flags.has(wire::TcpFlag::Rst)) {
                    transmitter_.reply_reset(datagram.source, segment.header, segment.length());
                }
                return;
            }
            ControlBlock& block = *found;
            // A connection leaves the flow table when it becomes Closed (`Lifecycle::set_closed`), so a segment for a
            // Closed one took the no-connection path above; TimeWait takes its place in the dispatch.
            assert(block.state != State::Closed && "a Closed connection is not in the flow table");
            if (block.state == State::SynSent) {
                receive_syn_sent(block, datagram, segment);
                return;
            }
            if (block.state == State::TimeWait) {
                receive_time_wait(block, datagram, segment);
                return;
            }
            receive_synchronized(block, datagram, segment, handler);
        }

        /// Advances the held payload's front by `count` bytes, freeing packets as they empty; a window that at least
        /// doubles queues an update (`ReceiveWindow::update_due`).
        void consume(ControlBlock& block, const std::size_t count) noexcept {
            block.receive.consume(context_.pool, count);
            update_window(block);
        }

    private:
        void update_window(ControlBlock& block) noexcept {
            const bool receiving =
                block.state == State::Established || block.state == State::FinWait1 || block.state == State::FinWait2;
            if (!receiving) {
                return;  // the peer sends no more data, or the connection is closed: no offer to make
            }
            if (block.window.update_due(block.receive.next(), block.receive.unread(), context_.slot_free(block))) {
                transmitter_.queue_ack(block);  // an ordinary window update, including the reopening of a zero window
            }
        }

        /// What the sequence check made of a segment.
        enum class Sequenced : std::uint8_t {
            Refused,   ///< It goes no further: dropped, counted and answered (`answer_refused`), a RST in silence,
                       ///< a SYN as `answer_syn` says; or a RST one back after the peer's FIN, which reset the
                       ///< connection.
            InOrder,   ///< At RCV.NXT, trimmed to it, with its payload inside the window and a FIN at most one past
                       ///< the edge, or cut at the edge when its payload ran past it (`Segment::cut_at_edge`); or
                       ///< occupying no sequence space from RCV.NXT to the offered edge, the edge itself included.
            AboveGap,  ///< Payload or a FIN above RCV.NXT, inside the window.
            NoRoom,    ///< At RCV.NXT with payload at a zero window: its RST, SYN and ACK are processed and its
                       ///< payload refused.
        };

        /// What the receive path parsed from one datagram.
        struct Segment {
            wire::TcpHeader header{};
            std::uint32_t frame_offset   = 0;  ///< First payload byte in the frame, after any overlap trim.
            std::uint16_t payload_length = 0;
            std::optional<std::uint16_t> mss;  ///< From the options of a SYN.
            std::uint32_t base_hash = 0;
            std::optional<std::uint32_t> ts_value{};     ///< RFC 7323 TSval, when the segment carries the option.
            std::optional<std::uint32_t> ts_echo{};      ///< RFC 7323 TSecr, with it.
            std::optional<std::uint8_t> window_scale{};  ///< From the options of a SYN, as written.
            bool sack_permitted = false;                 ///< From the options of a SYN.
            std::span<const std::byte> sack{};  ///< The SACK option's blocks, eight bytes each; empty without one.
            /// The sequence check cut the payload at the offered edge, and the FIN behind it: answered at once.
            bool cut_at_edge = false;

            /// Sequence space the segment occupies: payload, SYN and FIN.
            [[nodiscard]] std::uint32_t length() const noexcept {
                return payload_length + (header.flags.has(wire::TcpFlag::Syn) ? 1U : 0U) +
                       (header.flags.has(wire::TcpFlag::Fin) ? 1U : 0U);
            }
        };

        [[nodiscard]] static bool parse_options(Segment& segment, const std::span<const std::byte> bytes) noexcept {
            const auto options = wire::TcpOptions::parse(bytes);
            if (!options) {
                return false;
            }
            if (segment.header.flags.has(wire::TcpFlag::Syn)) {
                segment.mss            = options->mss;
                segment.window_scale   = options->window_scale;
                segment.sack_permitted = options->sack_permitted;
            }
            segment.ts_value = options->timestamp_value;
            segment.ts_echo  = options->timestamp_echo;
            if (options->sack_at) {
                segment.sack =
                    bytes.subspan(*options->sack_at + 2, options->sack_count * wire::TcpOptions::sack_block_size);
            }
            return true;
        }

        /// Opens the receive side once the handshake settled the peer's MSS and the options: RCV.NXT, then the window
        /// with the budget counted in `payload_mss()`. `scaling` is whether both ends offered window scaling: the
        /// window then uses our shift, and the budget is what the field states under it.
        void open_receive(ControlBlock& block, const Sequence next, const bool scaling) noexcept {
            block.receive.open(next, static_cast<std::uint32_t>(context_.config.receive_reserved));
            const std::optional<std::uint8_t> scale = scaling ? std::optional{context_.window_shift} : std::nullopt;
            const std::uint32_t budget              = ReceiveWindow::budget_of(context_.config.receive_segments,
                                                                               block.payload_mss(),
                                                                               context_.config.receive_window,
                                                                               scale.value_or(std::uint8_t{0}));
            block.window.open(next, budget, block.payload_mss(), scale);
        }

        /// The peer's SYN or SYN-ACK answered the options: SACK-permitted is in use when both ends sent it. The peer's
        /// window scale when both ends offered scaling, at most 14 (RFC 7323); nothing when scaling is not in use.
        [[nodiscard]] std::optional<std::uint8_t> answer_options(ControlBlock& block,
                                                                 const Segment& segment) const noexcept {
            block.sack.answer(segment.sack_permitted);
            const bool scaling = context_.config.window_scaling && segment.window_scale.has_value();
            if (!scaling) {
                return std::nullopt;
            }
            return std::min(*segment.window_scale, wire::TcpOptions::max_window_scale);
        }

        [[nodiscard, gnu::always_inline]] ControlBlock* lookup(Datagram& datagram, Segment& segment) noexcept {
            const FlowKey key{.remote      = datagram.source,
                              .remote_port = segment.header.source_port,
                              .local_port  = segment.header.destination_port};
#if defined(ALOE_TCP_LAST_FLOW_CACHE)
            // Slots are stable for the stack's lifetime. Recheck membership and the full key
            // on every hit, including after close, slot reuse and replacement of a TimeWait.
            if (last_ != nullptr && last_->indexed && last_->key == key) {
                segment.base_hash = last_->base_hash;
                return last_;
            }
#endif
            segment.base_hash =
                lifecycle_.table().base_hash(context_.ip.queue().steering(),
                                             device::FlowTuple{.source           = datagram.source,
                                                               .destination      = datagram.destination,
                                                               .source_port      = segment.header.source_port,
                                                               .destination_port = segment.header.destination_port,
                                                               .protocol         = wire::Ipv4Protocol::Tcp},
                                             datagram.packet.rx().rss_hash);
            const std::optional<std::uint32_t> found = lifecycle_.table().find(key, segment.base_hash);
            if (!found) {
                return nullptr;
            }
            ControlBlock* const block = &context_.blocks[*found];
#if defined(ALOE_TCP_LAST_FLOW_CACHE)
            last_ = block;
#endif
            return block;
        }

        [[nodiscard]] static bool checksum_ok(Datagram& datagram) noexcept {
            switch (datagram.l4_checksum) {
                case device::ChecksumVerdict::Good:
                    return true;
                case device::ChecksumVerdict::Bad:
                    return false;
                default:
                    break;
            }
            const std::span<const std::byte> l4 = datagram.l4();
            const std::uint32_t pseudo          = wire::ipv4_pseudo_header_sum(
                datagram.source, datagram.destination, wire::Ipv4Protocol::Tcp, static_cast<std::uint16_t>(l4.size()));
            return wire::checksum_finish(wire::checksum_add(pseudo, l4)) == 0;
        }

        /// Whether the peer's MSS, the value its SYN or SYN-ACK states or RFC 1122's 536 without the option, is below
        /// `min_peer_mss`, a stated zero included: the handshake is then refused.
        [[nodiscard]] bool below_mss_floor(const Segment& segment) const noexcept {
            return segment.mss.value_or(default_peer_mss) < context_.config.min_peer_mss;
        }

        /// A SYN to a listener. The checks that refuse it come first, before the retransmission-queue node and the slot
        /// are looked at, so a refused SYN takes neither. A replacement keeps the old wait until a slot is available.
        void passive_open(Datagram& datagram, const Segment& segment, ControlBlock* waiting = nullptr) noexcept {
            // The route question first: a SYN whose source has no next hop is answered with nothing, since no SYN-ACK
            // and no RST could reach it, and takes no slot that would wait out the retry schedule.
            if (!context_.ip.next_hop(datagram.source)) {
                ++context_.counters.dropped_no_route;
                return;
            }
            // The MSS floor: a peer whose MSS, stated or assumed, is below `min_peer_mss` is answered with RFC 793's
            // reset for a segment with no connection, a RST with ACK acknowledging the SYN, not limited as no RST is.
            // Where this departs from Linux, which raises an MSS below its floor, `tcp_min_snd_mss`, to the floor and
            // goes on (`__tcp_mtu_to_mss`).
            if (below_mss_floor(segment)) {
                ++context_.counters.handshakes_refused_mss;
                transmitter_.reply_reset(datagram.source, segment.header, segment.length());
                return;
            }
            if (transmitter_.nodes_available() == 0) {
                ++context_.counters.dropped_no_node;  // no retransmission-queue node for the SYN-ACK
                return;
            }
            ControlBlock* opened = lifecycle_.accept_slot(
                Endpoint{.address = context_.ip.address(), .port = segment.header.destination_port},
                Endpoint{.address = datagram.source, .port = segment.header.source_port},
                segment.base_hash,
                waiting);
            if (opened == nullptr) {
                ++context_.counters.dropped_table_full;
                return;
            }
            if (segment.payload_length > 0) {
                // Neither held nor acknowledged: the SYN-ACK acknowledges the SYN's number alone and the peer sends the
                // payload again after the handshake, as in Linux without Fast Open, whose tcp_rcv_state_process frees
                // the SYN once `conn_request` has answered it.
                ++context_.counters.syn_payload_discarded;
            }
            ControlBlock& block = *opened;
            block.send.peer_mss = segment.mss.value_or(default_peer_mss);
            block.send.wnd      = segment.header.window;
            block.send.wl1      = segment.header.sequence;
            block.send.wl2      = Sequence{};
            block.timestamps.answer(segment.ts_value, context_.now);
            const std::optional<std::uint8_t> peer_shift = answer_options(block, segment);
            block.send.peer_shift                        = peer_shift.value_or(std::uint8_t{0});
            // `payload_mss()` is final: the window opens, and the SYN-ACK carries its first offer.
            open_receive(block, segment.header.sequence + 1, peer_shift.has_value());
            block.timestamps.sent_ack(block.receive.next());  // what the SYN-ACK acknowledges, as Linux's rcv_wup
            transmitter_.queue_control(block, wire::TcpFlags{wire::TcpFlag::Syn, wire::TcpFlag::Ack}, block.send.iss);
        }

        void receive_syn_sent(ControlBlock& block, Datagram& datagram, Segment segment) noexcept {
            const wire::TcpHeader& header = segment.header;
            if (header.flags.has(wire::TcpFlag::Ack) && !block.send.acknowledges_syn(header.acknowledgement)) {
                // RFC 9293 section 3.10.7.3. Leave the active open pending, even if the reset cannot leave.
                if (!header.flags.has(wire::TcpFlag::Rst)) {
                    transmitter_.reply_reset(datagram.source, header, segment.length());
                }
                ++context_.counters.dropped_unexpected;
                return;
            }
            if (header.flags.has(wire::TcpFlag::Rst)) {
                if (!header.flags.has(wire::TcpFlag::Ack)) {
                    ++context_.counters.dropped_unexpected;
                    return;
                }
                lifecycle_.peer_reset(block);
                return;
            }
            if (!header.flags.has(wire::TcpFlag::Syn) || !header.flags.has(wire::TcpFlag::Ack)) {
                ++context_.counters.dropped_unexpected;  // a simultaneous open is out of scope
                return;
            }
            // The MSS floor, on a SYN-ACK that acknowledges our SYN: a peer whose MSS, stated or assumed, is below
            // `min_peer_mss` is answered with `<SEQ=SEG.ACK><CTL=RST>`, RFC 793's reset for a segment that carries an
            // ACK, not limited as no RST is, and the open is refused as one the peer refused. Where this departs from
            // Linux, which raises an MSS below its floor, `tcp_min_snd_mss`, to the floor and completes the open
            // (`__tcp_mtu_to_mss`).
            if (below_mss_floor(segment)) {
                ++context_.counters.handshakes_refused_mss;
                transmitter_.reply_reset(datagram.source, header, segment.length());
                lifecycle_.refuse_open(block);
                return;
            }
            block.timestamps.answer(segment.ts_value, context_.now);  // our offer, answered
            const std::optional<std::uint8_t> peer_shift = answer_options(block, segment);
            // Frees the SYN's entry: a sample, and the timer stopped with the queue empty.
            acks_.handshake_acknowledged(block, header.acknowledgement, segment.ts_echo);
            block.send.peer_mss = segment.mss.value_or(default_peer_mss);
            block.send.synchronize(header);  // the SYN-ACK's field, unscaled
            lifecycle_.connected(block);
            // Established with the peer's MSS stored: `payload_mss()` is final, and our first ACK carries the first
            // offer.
            open_receive(block, header.sequence + 1, peer_shift.has_value());
            block.timestamps.sent_ack(block.receive.next());  // as Linux's rcv_wup: data on the SYN-ACK may update it
            acks_.update_probing(block);  // a SYN-ACK offering no window starts probing as any ACK does
            // Deferred: a commit on the Connected event completes the handshake with data.
            transmitter_.queue_ack(block);
            if (segment.payload_length > 0 || header.flags.has(wire::TcpFlag::Fin)) {
                segment.header.sequence = block.receive.next();
                segment.header.flags    = wire::TcpFlags::from_raw(
                    static_cast<std::uint8_t>(header.flags.raw() & ~std::to_underlying(wire::TcpFlag::Syn)));
                receive_synchronized(block, datagram, segment);
            }
            // The peer's shift applies from the next segment: the ACK step above read this one's field, which a
            // SYN-ACK states unscaled (RFC 7323), as the window update.
            block.send.peer_shift = peer_shift.value_or(std::uint8_t{0});
        }

        // With no SYN or FIN the payload is the entire sequence space. At RCV.NXT and inside
        // the offered window it needs neither trimming nor gap processing. PAWS and ACK checks
        // stay in their usual order on both paths.
        [[nodiscard]] static bool predictable(const ControlBlock& block, const Segment& segment) noexcept {
            constexpr wire::TcpFlags ack{wire::TcpFlag::Ack};
            constexpr wire::TcpFlags data{wire::TcpFlag::Ack, wire::TcpFlag::Psh};
            const auto next = block.receive.next();
            return block.state == State::Established && (segment.header.flags == ack || segment.header.flags == data) &&
                   segment.header.sequence == next && segment.payload_length <= block.window.window(next);
        }

        /// A segment on a synchronized connection, in RFC 9293's order; each step may end it.
        template <typename Handler = std::nullptr_t>
        void receive_synchronized(ControlBlock& block,
                                  Datagram& datagram,
                                  Segment& segment,
                                  Handler* handler = nullptr) noexcept {
            const bool rst         = segment.header.flags.has(wire::TcpFlag::Rst);
            // The SYN as it arrived: the sequence check's trim clears the flag of one that overlaps RCV.NXT. A segment
            // that carries both is a RST, as Linux's tcp_validate_incoming takes its RST bit first at every step.
            const bool syn         = !rst && segment.header.flags.has(wire::TcpFlag::Syn);
            const Sequence arrived = segment.header.sequence;  // SEG.SEQ before any trim: TS.Recent, a RST's place

            // 0. In SynReceived, an ACK that does not acknowledge the SYN-ACK, whatever else the segment carries, a SYN
            // at the first SYN's number included: RFC 9293 3.5.2's reset for a non-synchronized state,
            // `<SEQ=SEG.ACK><CTL=RST>`, and the connection stays as it was, its SYN-ACK's timer running on. Before PAWS
            // and the sequence check, as Linux's tcp_check_req hands such a segment back to the listener, which resets
            // it, before it checks the window. Not limited, as no RST is. A RST with such an ACK is dropped in silence,
            // as the listener Linux hands it to discards every RST; one with no ACK, or the right one, goes on to step
            // 3, which ends the half-open connection when it passed the sequence check.
            if (block.state == State::SynReceived && segment.header.flags.has(wire::TcpFlag::Ack) &&
                !block.send.acknowledges_syn(segment.header.acknowledgement)) {
                ++context_.counters.dropped_unexpected;
                if (!rst) {
                    transmitter_.reply_reset(datagram.source, segment.header, segment.length());
                }
                return;
            }

            if (segment.payload_length > 0) {
                block.sack.forget_duplicate();  // a duplicate not yet reported is not reported late (`tcp_data_queue`)
            }

            // 1. PAWS (RFC 7323), before the sequence check as Linux's tcp_validate_incoming: a timestamp older than
            // TS.Recent is an old duplicate, dropped and answered (`answer_refused`, through the limiter when it
            // occupies no sequence space), with what of it RCV.NXT passed reported as a duplicate (`tcp_send_dupack`).
            // A RST is exempt; a segment without the option goes on, as Linux lets it. A pure ACK below RCV.NXT that
            // fails PAWS draws no answer at all in Linux (`tcp_disordered_ack_check`); here its answer is limited like
            // any other. A SYN past SynReceived that fails it is challenged as step 4 challenges one that passed, and
            // counted there alone (Linux's `syn_challenge`); one in SynReceived is answered as any other segment, as
            // Linux's `tcp_check_req` sends a request's PAWS failure its out-of-window ACK.
            if (block.timestamps.rejects(segment.ts_value, rst, context_.now)) {
                if (syn && block.state != State::SynReceived) {
                    challenge_syn(block);
                    return;
                }
                ++context_.counters.dropped_paws;
                report_old_duplicate(block, segment);
                answer_refused(block, segment);
                return;
            }

            // 2. The sequence check against RCV.NXT and the offered edge: refused, in order, above a gap, or at RCV.NXT
            // with no room for its payload, which goes on to the RST, SYN and ACK steps and is refused at step 6.
            const Sequenced sequenced =
                predictable(block, segment) ? Sequenced::InOrder : accept_sequence(block, segment);
            if (sequenced == Sequenced::Refused) {
                return;
            }

            // 3. RST (RFC 5961 3.2): it resets only at one of the exact positions, read from SEG.SEQ as it arrived,
            // before any trim (`resets_at`); any other RST that passed the sequence check is dropped and challenged.
            // Before TS.Recent moves, as Linux's tcp_validate_incoming discards it before tcp_replace_ts_recent. In
            // SynReceived any RST that passed the check ends the half-open connection, as Linux's tcp_check_req takes
            // every in-window RST to `embryonic_reset`, so a stray one does not hold the slot through the SYN-ACK's
            // retries: freed in silence and counted in `handshakes_failed`, as step 4 frees it for a SYN.
            if (rst) {
                if (block.state == State::SynReceived || resets_at(block, arrived)) {
                    lifecycle_.peer_reset(block);
                    return;
                }
                ++context_.counters.dropped_reset_challenged;
                challenge(block);
                return;
            }

            // 4. SYN (RFC 5961 4.2), as it arrived, and before TS.Recent moves as for the RST. Past SynReceived it is
            // challenged, and in SynReceived the peer's SYN again draws the SYN-ACK again (`answer_syn`). In
            // SynReceived a SYN with ACK at the first SYN's number, which passed the check with payload or a FIN, lost
            // its SYN to the trim (RFC 9293 3.10.7.4) and goes on as the handshake's ACK, as Linux's tcp_check_req
            // clears the SYN of a segment at `rcv_isn`. A SYN at any other number in SynReceived ends the half-open
            // connection: it is answered with RFC 793's reset for a segment with no connection, which the trim leaves
            // right since it keeps SEG.SEQ + SEG.LEN, and the slot is freed as a RST frees it, in silence and counted
            // in `handshakes_failed`, as tcp_check_req takes a RST and a SYN to one place, `embryonic_reset`.
            if (syn) {
                if (answer_syn(block, segment, arrived)) {
                    return;
                }
                if (!at_first_syn(block, arrived)) {
                    transmitter_.reply_reset(datagram.source, segment.header, segment.length());
                    lifecycle_.peer_reset(block);
                    return;
                }
                assert(!segment.header.flags.has(wire::TcpFlag::Syn) && "the trim took the SYN at the first number");
            }

            // 5. ACK, whatever the segment's place: one above a gap is held only once its ACK passed, so the end of
            // what is held, where a RST resets, is never set by a segment whose ACK was too old or of what was never
            // sent. TS.Recent moves only for a segment that passed these checks, as Linux's tcp_ack replaces
            // `ts_recent` after its tests for an ACK too old and of unsent data, an old ACK inside the bound included.
            // Keepalive's stamp moves here only for an ACK not below SND.UNA, as Linux's `tcp_ack` writes `rcv_tstamp`
            // past its jump to `old_ack`, which an old ACK inside the bound takes (RFC 1122 4.2.3.6): a replayed old
            // ACK keeps no dead connection open. In-order data moves it where it is held (`receive_payload`,
            // `receive_below_held`). A store, whether keepalive is on or off, and no timer touched.
            if (!accept_ack(block, segment)) {
                return;
            }
            block.timestamps.update(segment.ts_value, arrived, context_.now);  // acceptable, trimmed or not
            if (!segment.header.acknowledgement.before(block.send.una)) {
                block.keepalive.heard(context_.now);
            }
            if (!receive_ack(block, segment)) {
                return;
            }

            // A connection released during its close takes no data before the peer's FIN: past the ACK step a block
            // nobody owns is a released one, since the handshake's ACK made a passive open its owner's. In FinWait1,
            // and in FinWait2 until the peer's FIN has arrived, payload beyond RCV.NXT, or a FIN above it, is data the
            // application that let go will never read: it is answered with RFC 793's reset built from the segment,
            // `<SEQ=SEG.ACK><CTL=RST>`, and the slot is freed (RFC 1122 4.2.2.13, "if new data is received after CLOSE
            // is called, its TCP SHOULD send a RST"; Linux's `tcp_rcv_state_process`, TCPAbortOnData). The state is the
            // one the ACK step left, so the segment that acknowledges our FIN and brings data resets too
            // (tcp_input.c:7424-7432). A pure ACK and the FIN at RCV.NXT are not data. Once the peer's FIN has arrived,
            // in Closing, LastAck, or FinWait2 while that FIN's ACK waits for the device, the rule for data past the
            // peer's FIN applies, as on an owned connection.
            if (!block.owned && (block.state == State::FinWait1 || block.state == State::FinWait2) &&
                !block.receive.closed() &&
                (segment.payload_length > 0 ||
                 (sequenced == Sequenced::AboveGap && segment.header.flags.has(wire::TcpFlag::Fin)))) {
                transmitter_.reply_reset(datagram.source, segment.header, segment.length());
                lifecycle_.released_data(block);
                return;
            }

            if (sequenced == Sequenced::AboveGap) {
                receive_above_gap(block, datagram, segment);
                return;
            }

            // 6. Payload. A segment with no room, at a zero window, has had its ACK read, and its payload is refused
            // here, counted as out of the window and answered at once with the edge restated: it carries data, so never
            // through the limiter (`answer_refused`). The FIN behind it is not taken.
            if (sequenced == Sequenced::NoRoom) {
                assert(segment.payload_length > 0 &&
                       "only payload at a zero window leaves a segment at RCV.NXT no room");
                ++context_.counters.dropped_out_of_window;
                answer_refused(block, segment);
                return;
            }
            if (segment.payload_length > 0) {
                receive_payload(block, datagram, segment, handler);
                return;
            }

            // 7. A bare FIN. A FIN on data is taken with the accepted payload so one ACK covers both.
            if (segment.header.flags.has(wire::TcpFlag::Fin)) {
                if (block.receive.closed()) {
                    // FinWait2 can outlive the peer's FIN while its ACK waits for TX.
                    ++context_.counters.dropped_unexpected;
                    ack_now(block, Edge::Restate);
                    return;
                }
                receive_fin(block);
            }
        }

        /**
         * A segment for a connection in TimeWait, step by step as Linux's `tcp_timewait_state_process`
         * (tcp_minisocks.c:118-289) and its caller `tcp_v4_rcv` (tcp_ipv4.c:2313-2348) take it, with none of the first
         * checks of a synchronized connection: the acknowledgement number is never read and no challenge ACK is sent,
         * where RFC 9293 3.10.7.4 applies RFC 5961's checks in TIME-WAIT too, as the TCP page's note "Where the brick
         * departs from the RFCs and from Linux" lists. Every segment is counted in `dropped_time_wait` but the SYN that
         * step 2 takes, which ends the wait and opens a new connection on the four-tuple.
         */
        void receive_time_wait(ControlBlock& block, Datagram& datagram, const Segment& segment) noexcept {
            const wire::TcpHeader& header = segment.header;
            const bool rst                = header.flags.has(wire::TcpFlag::Rst);

            // 0. PAWS, when the connection uses timestamps, as the wait applies it: a RST is held to it too, unless
            // TS.Recent is at least 60 s old, where RFC 7323 5.2 exempts every RST and Linux's `tcp_paws_reject` does
            // not (`Timestamps::rejects_in_time_wait`). Remembered, not acted on yet.
            const bool paws = block.timestamps.rejects_in_time_wait(segment.ts_value, rst, context_.now);

            // 1. Exactly at RCV.NXT, past PAWS, empty or a RST. A RST ends the wait: where this departs from RFC 1337,
            // which recommends ignoring every RST in TIME-WAIT, it follows Linux, whose `tcp_rfc1337` is off by
            // default. Anything else restarts the wait and moves TS.Recent, and draws no answer: where this departs
            // from RFC 9293, which restarts it only for a FIN that comes again, it follows Linux, which restarts it for
            // an empty segment at RCV.NXT too.
            if (!paws && header.sequence == block.receive.next() && (segment.length() == 0 || rst)) {
                ++context_.counters.dropped_time_wait;
                if (rst) {
                    lifecycle_.end_wait(block, WaitEnd::Reset);  // the block is not read again
                    return;
                }
                lifecycle_.restart_wait(block);
                block.timestamps.update(segment.ts_value, header.sequence, context_.now);
                return;
            }

            // 2. A newer SYN can replace this wait (RFC 6191). Keep it indexed and armed through admission.
            // The new connection takes the old SND.NXT + 65537 and the flow's timestamp offset.
            // As in Linux, a connection without timestamps uses only sequence numbers. Once a new connection
            // is admitted, a later discovery of an old duplicate does not reinstate the retired wait.
            const bool opening = header.flags.has(wire::TcpFlag::Syn) && !header.flags.has(wire::TcpFlag::Ack) && !rst;
            if (opening && !paws &&
                (header.sequence.after(block.receive.next()) || block.timestamps.newer_than_recent(segment.ts_value)) &&
                lifecycle_.table().listening(header.destination_port)) {
                passive_open(datagram, segment, &block);
                return;
            }
            ++context_.counters.dropped_time_wait;

            // 3. Any other RST is dropped in silence: where this departs from RFC 9293 3.10.7.4, which applies RFC
            // 5961's challenge in TIME-WAIT too, it follows Linux, which checks no acknowledgement number there either.
            if (rst) {
                return;
            }

            // 4. Everything else: a FIN that comes again, data, an ACK out of place, a SYN that is not newer or that
            // found no listener. It restarts the wait when it carries an ACK or failed PAWS, as Linux's does, a restart
            // RFC 9293 keeps for the FIN alone; a SYN without ACK that passed PAWS may be a new connection's with a
            // number below RCV.NXT, so it restarts nothing, and nor does one that found no listener, which Linux
            // answers from `tcp_v4_rcv` without the restart. It is answered with <SEQ=SND.NXT><ACK=RCV.NXT><CTL=ACK>,
            // the edge restated (`answer_refused`): at once when it occupies sequence space, so a FIN that comes again
            // is acknowledged every time, and through the limiter when it occupies none or carries a SYN. A SYN is
            // answered so, as Linux answers it, where RFC 6191 drops in silence one that is not newer. Where this
            // departs from Linux: a SYN that step 2 would have taken but for the listener goes through the limiter too,
            // where `tcp_v4_rcv` answers it through `tcp_v4_timewait_ack` with no limit (TCP_TW_SYN returns before
            // `tcp_timewait_check_oow_rate_limit`); the brick keeps the limiter, which exists so that a stream of SYNs
            // draws at most one answer per `challenge_ack_interval`.
            if (header.flags.has(wire::TcpFlag::Ack) || paws) {
                lifecycle_.restart_wait(block);
            }
            answer_refused(block, segment);
        }

        /**
         * The sequence check against RCV.NXT and the offered edge (RFC 9293 3.10.7.4), with Linux's two allowances
         * (`tcp_sequence`): a FIN's own number is never held against the edge, since it takes no slot, and a segment
         * that occupies no sequence space is acceptable at the edge itself, where a peer that filled the window above a
         * hole sends its ACKs and its RST from. A segment entirely before RCV.NXT, starting past the edge, or above a
         * gap with payload that ends past the edge is refused: dropped and answered with an ACK that restates the edge
         * (`answer_refused`), unless it is a RST, which is dropped in silence except at RCV.NXT - 1 after the peer's
         * FIN, where it resets, or a SYN, which `answer_syn` challenges past SynReceived or, the peer's SYN again in
         * SynReceived, answers with the SYN-ACK again; the payload of one before RCV.NXT is reported as a duplicate.
         * One that overlaps RCV.NXT loses its old prefix, a SYN with it, and reports the prefix's payload as a
         * duplicate; a RST or a SYN reports nothing, since neither reaches the payload step. One whose payload or FIN
         * starts above RCV.NXT inside the window is above a gap; a segment that occupies no sequence space never is.
         * One that starts at RCV.NXT, trimmed or not, is in order, a bare FIN at any window, for stacks that resend
         * one forever at a zero window. Its payload past the edge is cut there, with the FIN behind it, and what the
         * window covers is taken (RFC 9293 3.10.7.4: "the part of the segment that lies outside the window" is trimmed
         * off), so a segment that straddles an edge the rounding of the scaled field moved costs the peer only its
         * tail. At a zero window it has no room: it goes on through the RST, SYN and ACK steps before its payload is
         * refused, its ACK read as RFC 9293 asks ("special allowance should be made to accept valid ACKs, URGs, and
         * RSTs").
         */
        [[nodiscard]] Sequenced accept_sequence(ControlBlock& block, Segment& segment) noexcept {
            wire::TcpHeader& header    = segment.header;
            const bool rst             = header.flags.has(wire::TcpFlag::Rst);
            const bool syn             = !rst && header.flags.has(wire::TcpFlag::Syn);  // before the trim clears it
            const Sequence next        = block.receive.next();
            // Zero once a FIN taken one past the edge put RCV.NXT past it, and the edge then RCV.NXT, as Linux's
            // `tcp_max_receive_window` reads an edge RCV.NXT passed.
            const std::uint32_t window = block.window.window(next);
            const Sequence edge        = next + window;
            const Sequence sequence    = header.sequence;
            const Sequence end         = sequence + segment.length();
            // The end of the payload, held against the edge, which the trim below leaves where it is: a FIN's number is
            // not, as in Linux's `tcp_sequence`, where RFC 9293 3.10.7.4 holds every number against the window.
            const Sequence data_end{end.value - (header.flags.has(wire::TcpFlag::Fin) ? 1U : 0U)};
            const auto drop = [this, &block, &segment, rst, syn, sequence](std::uint64_t& counter) {
                if (rst && one_back_after_fin(block, sequence)) {
                    lifecycle_.peer_reset(block);  // the one position outside the window that resets
                    return Sequenced::Refused;
                }
                if (syn) {
                    // Any other SYN in SynReceived is counted as the check says and answered through the limiter, as
                    // `answer_refused` answers a SYN: the trim may have cleared the flag it reads.
                    if (!answer_syn(block, segment, sequence)) {
                        ++counter;
                        std::ignore = answer_through_limiter(block);
                    }
                    return Sequenced::Refused;
                }
                ++counter;
                // Any other RST outside the window goes in silence (RFC 5961 3.2), below RCV.NXT too, where Linux,
                // whose left edge is the last ACK it sent (`rcv_wup`), challenges one between that and RCV.NXT.
                if (!rst) {
                    answer_refused(block, segment);
                }
                return Sequenced::Refused;
            };
            if (segment.length() == 0) {
                // The edge itself included, as Linux's `tcp_sequence` accepts it, where RFC 9293 3.10.7.4's test stops
                // below it; at a zero window only RCV.NXT.
                const bool acceptable = !sequence.before(next) && !sequence.after(edge);
                return acceptable ? Sequenced::InOrder : drop(context_.counters.dropped_out_of_window);
            }
            if (!end.after(next)) {  // entirely before rcv_nxt
                if (!syn) {
                    report_old_duplicate(block, segment);
                }
                return drop(context_.counters.dropped_duplicate);
            }
            if (sequence.after(next)) {  // a gap before it
                if (window == 0 || data_end.after(edge)) {
                    return drop(context_.counters.dropped_out_of_window);
                }
                return Sequenced::AboveGap;
            }
            if (sequence.before(next)) {  // overlap: the old prefix is already ours, and its payload a duplicate
                if (!rst && !syn) {
                    block.sack.duplicate(sequence, next);
                }
                std::uint32_t trim = next.value - sequence.value;
                if (header.flags.has(wire::TcpFlag::Syn)) {
                    header.flags = wire::TcpFlags::from_raw(
                        static_cast<std::uint8_t>(header.flags.raw() & ~std::to_underlying(wire::TcpFlag::Syn)));
                    --trim;
                }
                assert(trim <= segment.payload_length);
                segment.frame_offset   += trim;
                segment.payload_length  = static_cast<std::uint16_t>(segment.payload_length - trim);
                header.sequence         = next;
            }
            // A bare FIN is in order at any window, as Linux's `tcp_data_queue` takes it, where RFC 9293's table
            // refuses it at a zero window.
            if (!data_end.after(edge)) {
                return Sequenced::InOrder;
            }
            // At a zero window any payload has no room, and the segment's ACK is still read, as RFC 9293 3.10.7.4
            // asks, where Linux's `tcp_sequence` drops it whole unless its receive queue is empty.
            // A SYN still on the header counts in `data_end`, so payload that only meets the edge can reach here: no
            // cut for it, since step 4 ends every such segment before its payload is looked at.
            if (window == 0 || header.flags.has(wire::TcpFlag::Syn)) {
                return Sequenced::NoRoom;
            }
            // Payload past the edge is cut there, with the FIN behind it, whose number the cut no longer reaches. The
            // payload runs past the edge, so the window, which is what is left of it, is below the payload's length.
            assert(header.sequence == next && window < segment.payload_length);
            segment.payload_length = static_cast<std::uint16_t>(window);
            header.flags           = wire::TcpFlags::from_raw(
                static_cast<std::uint8_t>(header.flags.raw() & ~std::to_underlying(wire::TcpFlag::Fin)));
            segment.cut_at_edge = true;
            return Sequenced::InOrder;
        }

        /**
         * The ACK's checks, with SND.UNA as the segment finds it (RFC 5961 5.2, as Linux's `tcp_ack`). A segment with
         * no ACK flag is dropped. One whose ACK is above SND.NXT, of what was never sent, or before
         * `SendSequence::ack_floor`, too old to be the peer's, is dropped whole, payload and FIN included, counted and
         * challenged; the bound is read only for an ACK below SND.UNA, so an in-order ACK pays one comparison. False
         * when the segment goes no further. In SynReceived step 0 checked that the ACK covers the submitted SYN-ACK.
         */
        [[nodiscard]] bool accept_ack(ControlBlock& block, const Segment& segment) noexcept {
            const wire::TcpHeader& header = segment.header;
            if (!header.flags.has(wire::TcpFlag::Ack)) {
                ++context_.counters.dropped_unexpected;
                return false;
            }
            const Sequence ack = header.acknowledgement;
            if (ack.after(block.send.nxt)) {
                ++context_.counters.dropped_unexpected;  // acknowledges what was never sent
                challenge(block);
                return false;
            }
            if (ack.before(block.send.una) && ack.before(block.send.ack_floor())) {
                ++context_.counters.dropped_old_ack;
                challenge(block);
                return false;
            }
            return true;
        }

        /**
         * An ACK that passed `accept_ack`. In SynReceived it completes the passive open. What an acceptable ACK does to
         * the send side is the AckProcessor's (`AckProcessor::on_ack`); this step publishes what it reports, `Acked`
         * and `Writable`, and moves the close on once our FIN is acknowledged. False when the connection finished, at
         * Closed or in TimeWait: the segment that completed the close has nothing left to do.
         */
        [[nodiscard]] bool receive_ack(ControlBlock& block, const Segment& segment) noexcept {
            const wire::TcpHeader& header = segment.header;
            const Sequence ack            = header.acknowledgement;
            if (block.state == State::SynReceived) {
                assert(block.send.acknowledges_syn(ack) && "step 0 checked the SYN-ACK was submitted and acknowledged");
                // Frees the SYN-ACK's entry: a sample, and the timer stopped with the queue empty.
                acks_.handshake_acknowledged(block, ack, segment.ts_echo);
                lifecycle_.accepted(block);
                // The same segment may carry data or a FIN: keep going.
            }
            const typename AckProcessor::Outcome outcome =
                acks_.on_ack(block, header, segment.payload_length, segment.ts_echo, segment.sack);
            if (outcome.advanced) {
                lifecycle_.raise(block, stream::Event::Acked);
                if (block.send.fin_queued && ack == block.send.committed) {
                    lifecycle_.fin_acknowledged(block);
                }
            }
            if (outcome.writable) {
                lifecycle_.raise(block, stream::Event::Writable);
            }
            // Only a finish ends the connection here, so with none pending the segment goes on, at the cost of the test
            // `maybe_finish` makes first anyway.
            if (!block.finish_pending) {
                return true;
            }
            lifecycle_.maybe_finish(block);
            return block.state != State::Closed && block.state != State::TimeWait;
        }

        /**
         * In-order payload, held for the application and acknowledged by the ACK policy. Refused, with an immediate
         * ACK that reports the last byte accepted, past the peer's FIN, past the per-connection cap of held packets
         * or with both the reserve and shared pool exhausted. At the cap that ACK closes the window even when
         * restating the edge (`Transmitter::offer_of`). A FIN follows only accepted data. A connection that holds
         * something above a gap takes `receive_below_held` instead.
         */
        template <typename Handler>
        void
        receive_payload(ControlBlock& block, Datagram& datagram, const Segment& segment, Handler* handler) noexcept {
            if (block.receive.closed()) {  // the peer's sequence space ended at its FIN, whatever state we are in
                ++context_.counters.dropped_unexpected;
                ack_now(block, Edge::Restate);
                return;
            }
            if (block.reassembly.holds()) {  // the one question a clean stream asks
                receive_below_held(block, datagram, segment);
                return;
            }
            if (!context_.slot_free(block)) {
                ++context_.counters.dropped_no_slot;
                ack_now(block, Edge::Restate);
                return;
            }
            if constexpr (!std::is_same_v<Handler, std::nullptr_t>) {
                // Deliver only after the opening event has been drained. A FIN must stay ordered with its data.
                if (block.state == State::Established && block.owned && !block.events.accepted() &&
                    !block.events.connected() && !segment.header.flags.has(wire::TcpFlag::Fin) &&
                    block.receive.can_offer(context_.pool)) {
                    offer_payload(block, datagram, segment, *handler);
                    return;
                }
            }
            if (!block.receive.hold(context_.pool, datagram.packet, segment.frame_offset, segment.payload_length)) {
                ++context_.counters.dropped_no_node;
                ack_now(block, Edge::Restate);
                return;
            }
            lifecycle_.raise(block, stream::Event::Readable);
            accepted_payload(block, segment);
        }

        /// Before a handler can send, RCV.NXT and ACK policy must already cover the whole segment. Count the
        /// borrowed bytes against the advertised window until the handler returns its consumed prefix.
        template <typename Handler>
        void offer_payload(ControlBlock& block, Datagram& datagram, const Segment& segment, Handler& handler) noexcept {
            const auto bytes = std::span<const std::byte>{datagram.packet.data()}.subspan(segment.frame_offset,
                                                                                          segment.payload_length);
            block.receive.begin_offer(segment.payload_length);
            accepted_payload(block, segment);
            const std::size_t used = std::invoke(handler, block.stack.connection(block.index), std::span{bytes});
            // The handler can release and reconnect. The slot may be owned again, but
            // its new receive queue has no outstanding offer from this datagram.
            if (!block.receive.has_offer()) {
                return;
            }
            assert(used <= bytes.size() && "handler consumed more than offered");
            const auto consumed = used <= bytes.size() ? used : std::size_t{0};
            block.receive.finish_offer(
                context_.pool, datagram.packet, segment.frame_offset, static_cast<std::uint16_t>(consumed));
            if (consumed < bytes.size()) {
                lifecycle_.raise(block, stream::Event::Readable);
            }
            if (consumed != 0) {
                update_window(block);
            }
        }

        void accepted_payload(ControlBlock& block, const Segment& segment) noexcept {
            block.keepalive.heard(context_.now);
            // A full-sized segment is the connection's `payload_mss()`: the peer's MSS or ours, less the timestamp
            // option.
            const AckPolicy::Ack ack = block.ack_policy.on_data(
                segment.payload_length, block.payload_mss(), block.receive.next(), false, context_.delay_acks);
            if (segment.header.flags.has(wire::TcpFlag::Fin)) {
                receive_fin(block, ack);
                return;
            }
            acknowledge(block, segment.cut_at_edge ? AckPolicy::Ack::Now : ack);  // the peer resends the tail sooner
        }

        /**
         * In-order payload on a connection that holds something above a gap. Data that ends past a remembered FIN is
         * refused as data after the peer's FIN is, so RCV.NXT never passes it. At the cap or with no eligible node the
         * segment takes the node of the highest segment held above (`make_room`); with none above it, it is refused as
         * on a clean stream. Once held, the run that now follows RCV.NXT joins, `Readable` covers all of it and the ACK
         * goes at once, as the policy says of data below what is held above; a segment that carries the peer's FIN
         * does not join, since its FIN step releases what is held above, and is acknowledged by that step's ACK alone,
         * which reports nothing.
         */
        void receive_below_held(ControlBlock& block, Datagram& datagram, const Segment& segment) noexcept {
            const Sequence next                    = block.receive.next();
            const std::optional<Sequence> peer_fin = block.reassembly.fin();
            if (peer_fin && (next + segment.payload_length).after(*peer_fin)) {
                ++context_.counters.dropped_unexpected;
                ack_now(block, Edge::Restate);
                return;
            }
            if (!context_.slot_free(block) && !make_room(block, next)) {
                ++context_.counters.dropped_no_slot;
                ack_now(block, Edge::Restate);
                return;
            }
            const auto hold = [this, &block, &datagram, &segment] {
                return block.receive.hold(context_.pool, datagram.packet, segment.frame_offset, segment.payload_length);
            };
            if (!hold() && (!make_room(block, next) || !hold())) {
                ++context_.counters.dropped_no_node;
                ack_now(block, Edge::Restate);
                return;
            }
            block.keepalive.heard(context_.now);               // in-order data held, as in `receive_payload`
            lifecycle_.raise(block, stream::Event::Readable);  // once, for the segment and any run it joins
            if (segment.header.flags.has(wire::TcpFlag::Fin)) {
                // The FIN step that follows releases what is held above and drops the blocks, and its ACK, sent or
                // queued, is the only one for the segment: an ACK here would report what that step releases.
                std::ignore = block.ack_policy.on_data(
                    segment.payload_length, block.payload_mss(), block.receive.next(), false, context_.delay_acks);
                receive_fin(block);
                return;
            }
            join(block);
            // After the join, so the policy clears a remembered gap end RCV.NXT reached.
            const AckPolicy::Ack ack = block.ack_policy.on_data(
                segment.payload_length, block.payload_mss(), block.receive.next(), true, context_.delay_acks);
            if (block.receive.closed()) {
                // The join reached a remembered FIN, whose step sent its ACK or queued it: a queued one goes now. The
                // ACK that left may have ended the connection.
                if (block.state != State::Closed && transmitter_.ack_pending(block)) {
                    ack_now(block);
                }
                return;
            }
            acknowledge(block, segment.cut_at_edge ? AckPolicy::Ack::Now : ack);  // the peer resends the tail sooner
        }

        /**
         * The payload and FIN of a segment above a gap, after its RST, SYN and ACK were dealt with: the payload goes on
         * the reassembly queue, the FIN is remembered once every byte below it is held, newly or already, and the SACK
         * blocks are told, with what was held already reported as a duplicate. The segment is answered as the ACK
         * policy says (`AckPolicy::on_out_of_order`): at once with the edge restated, or by the flush. Data after the
         * peer's FIN, or at or past a remembered one, is refused. At the cap or with the pool empty the segment takes
         * the highest held node when it starts below it (`make_room`); otherwise it is refused, and its end is
         * remembered so the data that fills the gap is acknowledged at once. A refused segment is answered at once and
         * does not count towards the policy's three.
         */
        void receive_above_gap(ControlBlock& block, Datagram& datagram, const Segment& segment) noexcept {
            const Sequence sequence                = segment.header.sequence;
            const Sequence data_end                = sequence + segment.payload_length;
            const std::optional<Sequence> peer_fin = block.reassembly.fin();
            if (block.receive.closed() || (peer_fin && data_end.after(*peer_fin))) {
                ++context_.counters.dropped_unexpected;
                ack_now(block, Edge::Restate);
                return;
            }
            const auto refuse = [this, &block, &segment, sequence] {
                ++context_.counters.dropped_out_of_order;
                block.ack_policy.gap(sequence + segment.length());
                ack_now(block, Edge::Restate);
            };
            bool held = segment.payload_length == 0;
            if (segment.payload_length > 0) {
                // At the cap or with the pool empty the queue first places what needs no new node: a duplicate, or a
                // newcomer that takes the slot of a node it replaces. Only a newcomer that needs one asks `make_room`.
                const bool room   = context_.slot_free(block) && context_.pool.available() > 0;
                const auto insert = [this, &block, &datagram, &segment, sequence](const bool fresh_node) {
                    return block.reassembly.insert(context_.pool,
                                                   datagram.packet,
                                                   segment.frame_offset,
                                                   segment.payload_length,
                                                   sequence,
                                                   fresh_node);
                };
                auto inserted = insert(room);
                if (inserted.placed == ReassemblyQueue<Packet>::Placed::NoNode && !room && make_room(block, sequence)) {
                    inserted = insert(true);
                }
                if (inserted.duplicate) {  // reported first, then its block, which the newcomer touched again
                    block.sack.duplicate(inserted.duplicate->first, inserted.duplicate->end);
                    block.sack.held(inserted.duplicate->first, inserted.duplicate->end);
                }
                switch (inserted.placed) {
                    case ReassemblyQueue<Packet>::Placed::Held:
                        ++context_.counters.out_of_order_held;
                        block.sack.held(inserted.kept.first, inserted.kept.end);
                        held = true;
                        break;
                    case ReassemblyQueue<Packet>::Placed::Duplicate:
                        ++context_.counters.dropped_duplicate;  // the packet stays the caller's and goes as dropped
                        held = true;                            // every byte below a FIN it carries is held
                        break;
                    case ReassemblyQueue<Packet>::Placed::NoNode:
                        refuse();
                        return;
                }
            }
            // A FIN below a remembered one replaces it, and the old one's number leaves the blocks; one above it was
            // refused with the data past it, above. The FIN's number is reported with the block that ends at it.
            if (held && segment.header.flags.has(wire::TcpFlag::Fin)) {
                if (peer_fin && *peer_fin != data_end) {
                    block.sack.released(*peer_fin, *peer_fin + 1);
                }
                block.reassembly.remember_fin(data_end);
                block.sack.held(data_end, data_end + 1);
            }
            if (block.ack_policy.on_out_of_order(block.sack.in_use()) == AckPolicy::Ack::Now) {
                ack_now(block, Edge::Restate);
            } else {
                transmitter_.queue_ack(block);  // an ordinary ACK, with the blocks as they stand at the flush
            }
        }

        /// After an in-order segment was held with something held above: the run that now follows RCV.NXT joins the
        /// in-order chain, the blocks RCV.NXT passed go, held data RCV.NXT had passed is reported as a duplicate, and a
        /// remembered FIN the run reaches is taken.
        void join(ControlBlock& block) noexcept {
            auto run = block.reassembly.take_run(context_.pool, block.receive.next());
            block.receive.append(context_.pool, run.chain, run.bytes);
            block.sack.advanced(block.receive.next());
            if (run.duplicate) {
                block.sack.duplicate(run.duplicate->first, run.duplicate->end);
            }
            if (block.reassembly.fin() == block.receive.next()) {
                receive_fin(block);
            }
        }

        /// The connection is at its cap, or the pool is empty, and a segment that starts at `first` needs a node: the
        /// lower sequence wins. True when the highest out-of-order node was released for it, and its block, and a
        /// remembered FIN's, cut back. The one place that decides what gives way at the cap.
        [[nodiscard]] bool make_room(ControlBlock& block, const Sequence first) noexcept {
            const std::optional<wire::TcpSackBlock> highest = block.reassembly.highest();
            if (!highest || !highest->first.after(first)) {
                return false;
            }
            if (const std::optional<Sequence> peer_fin = block.reassembly.fin()) {
                block.sack.released(*peer_fin, *peer_fin + 1);  // the release forgets the FIN
            }
            const wire::TcpSackBlock released = block.reassembly.release_highest(context_.pool);
            block.sack.released(released.first, released.end);  // in the same step: no ACK reports it
            ++context_.counters.out_of_order_released;
            block.ack_policy.gap(released.end);  // as a refused segment's end: the data below it is acked at once
            return true;
        }

        /// The peer's FIN ends the receive side. Answer once, immediately if the close or the payload requires it.
        /// A refused ACK still waits for the flush.
        void receive_fin(ControlBlock& block, const AckPolicy::Ack data_ack = AckPolicy::Ack::Flush) noexcept {
            block.receive.take_fin();
            block.reassembly.release(context_.pool);  // nothing above the peer's FIN is kept
            // A clean segment's immediate data ACK may owe a D-SACK for its trimmed prefix.
            // Retain that report through a refused send. Never report bytes released above the FIN.
            if (data_ack != AckPolicy::Ack::Now || block.sack.count() != 0) {
                block.sack.drop();
            }
            const AckPolicy::Ack fin_ack = lifecycle_.peer_closed(block);
            if (fin_ack == AckPolicy::Ack::Now || data_ack == AckPolicy::Ack::Now) {
                ack_now(block);
            } else {
                transmitter_.queue_ack(block);
            }
        }

        /// A segment refused as old whose payload starts before RCV.NXT: what of the payload RCV.NXT passed is reported
        /// as a duplicate (`tcp_send_dupack`). Payload only: a SYN's or a FIN's number is not data, and a RST reports
        /// nothing.
        static void report_old_duplicate(ControlBlock& block, const Segment& segment) noexcept {
            const Sequence first = segment.header.sequence + (segment.header.flags.has(wire::TcpFlag::Syn) ? 1U : 0U);
            const Sequence next  = block.receive.next();
            if (segment.payload_length == 0 || segment.header.flags.has(wire::TcpFlag::Rst) || !first.before(next)) {
                return;
            }
            const Sequence end = first + segment.payload_length;
            block.sack.duplicate(first, end.before(next) ? end : next);
        }

        /**
         * Whether a RST at `sequence`, its SEG.SEQ as it arrived, resets the connection: RFC 5961 3.2's RCV.NXT, and
         * Linux's two further positions (`tcp_validate_incoming`): RCV.NXT - 1 once the peer's FIN was taken
         * (`one_back_after_fin`), and the end of what is held above a gap on a connection that uses SACK (`held_end`),
         * where a peer whose data was lost resets from its SND.NXT.
         */
        [[nodiscard]] static bool resets_at(const ControlBlock& block, const Sequence sequence) noexcept {
            if (sequence == block.receive.next() || one_back_after_fin(block, sequence)) {
                return true;
            }
            const std::optional<Sequence> held = held_end(block);
            return held.has_value() && sequence == *held;
        }

        /// RCV.NXT - 1 in CloseWait, Closing or LastAck: macOS resets with the number of the FIN it sent before, which
        /// RCV.NXT has passed. In or out of the window, as Linux's `tcp_reset_check`.
        [[nodiscard]] static bool one_back_after_fin(const ControlBlock& block, const Sequence sequence) noexcept {
            const bool fin_taken =
                block.state == State::CloseWait || block.state == State::Closing || block.state == State::LastAck;
            return fin_taken && sequence + 1U == block.receive.next();
        }

        /// The end of the highest range held above a gap, a remembered FIN's number included, on a connection that
        /// uses SACK: the end of the reassembly queue's highest range, where Linux reads only the up to four SACK
        /// blocks it reports and takes the highest of their ends. A FIN takes no node, so one at or past the highest
        /// node's end is the higher. Nothing without SACK or with nothing held. When a remembered FIN sits exactly at
        /// the offered edge, that end is the edge plus one, which the sequence check refuses for an empty segment, so a
        /// RST there is dropped in silence and never reaches the RST rule; Linux behaves the same: `tcp_sequence`
        /// refuses it and only `tcp_reset_check` applies.
        [[nodiscard]] static std::optional<Sequence> held_end(const ControlBlock& block) noexcept {
            if (!block.sack.in_use()) {
                return std::nullopt;
            }
            std::optional<Sequence> end{};
            if (const std::optional<wire::TcpSackBlock> highest = block.reassembly.highest()) {
                end = highest->end;
            }
            if (const std::optional<Sequence> fin = block.reassembly.fin(); fin && (!end || !fin->before(*end))) {
                end = *fin + 1U;
            }
            return end;
        }

        /// A challenge ACK (RFC 5961): the connection's pure ACK with the edge restated, through the limiter.
        void challenge(ControlBlock& block) noexcept {
            if (answer_through_limiter(block)) {
                ++context_.counters.challenge_acks_sent;
            }
        }

        /// A SYN on a connection past SynReceived (RFC 5961 4.2): dropped, counted in `dropped_syn_challenged` alone
        /// and challenged, wherever its sequence number lies and whether or not it passed PAWS, as Linux's
        /// tcp_validate_incoming sends every such SYN to `syn_challenge`.
        void challenge_syn(ControlBlock& block) noexcept {
            ++context_.counters.dropped_syn_challenged;
            challenge(block);
        }

        /**
         * A SYN that passed PAWS, `arrived` its SEG.SEQ before any trim. Past SynReceived it is challenged
         * (`challenge_syn`). In SynReceived the peer's SYN again, at its first number with no ACK, draws the SYN-ACK
         * again from its entry, through the limiter, as Linux's tcp_check_req resends it for a retransmitted SYN; the
         * entry is marked lost so a resend that waits for its packet leaves at the flush. False for any other SYN in
         * SynReceived, which is the caller's: the sequence check answers one it refused, and of one that passed it the
         * SYN step takes one with ACK at the first SYN's number as the handshake's ACK and resets any other.
         */
        [[nodiscard]] bool answer_syn(ControlBlock& block, const Segment& segment, const Sequence arrived) noexcept {
            if (block.state != State::SynReceived) {
                challenge_syn(block);
                return true;
            }
            if (segment.header.flags.has(wire::TcpFlag::Ack) || !at_first_syn(block, arrived)) {
                return false;
            }
            if (!block.awaiting_send() && may_answer(block)) {
                transmitter_.mark_head_lost(block);
                std::ignore = transmitter_.resend(block, block.queue.head());
            }
            return true;
        }

        /// In SynReceived, whether `arrived`, a SEG.SEQ before any trim, is the number of the peer's first SYN: RCV.NXT
        /// stands one past it until the handshake completes.
        [[nodiscard]] static bool at_first_syn(const ControlBlock& block, const Sequence arrived) noexcept {
            return block.state == State::SynReceived && arrived + 1U == block.receive.next();
        }

        /// The connection's limiter at the context's stamp: true, with the stamp taken, when an answer may go; counted
        /// as held back otherwise. The one place an answer asks it.
        [[nodiscard]] bool may_answer(ControlBlock& block) noexcept {
            if (block.answers.allow(context_.now, context_.config.challenge_ack_interval)) {
                return true;
            }
            ++context_.counters.acks_rate_limited;
            return false;
        }

        /// The ACK that answers a refused segment: through the limiter when the segment occupies no sequence space or
        /// carries a SYN (Linux's `tcp_oow_rate_limited`), at once otherwise.
        void answer_refused(ControlBlock& block, const Segment& segment) noexcept {
            if (segment.length() != 0 && !segment.header.flags.has(wire::TcpFlag::Syn)) {
                ack_now(block, Edge::Restate);  // data or a FIN sent again is not part of an ACK loop: never limited
                return;
            }
            std::ignore = answer_through_limiter(block);
        }

        /// The pure ACK with the edge restated, as `ack_now` sends it, when the connection's limiter allows one at the
        /// context's stamp; counted as held back otherwise. True when it was sent or left for the flush: a refused send
        /// keeps the stamp.
        [[nodiscard]] bool answer_through_limiter(ControlBlock& block) noexcept {
            if (!may_answer(block)) {
                return false;
            }
            ack_now(block, Edge::Restate);
            return true;
        }

        /// In-order data is acknowledged as the policy said: at once, by the flush, or when the delay runs out. A
        /// delayed ACK does not queue the connection, so the flush does not send it early.
        void acknowledge(ControlBlock& block, const AckPolicy::Ack ack) noexcept {
            switch (ack) {
                case AckPolicy::Ack::Flush:
                    transmitter_.queue_ack(block);
                    return;
                case AckPolicy::Ack::Delayed:
                    transmitter_.arm_ack(block);
                    return;
                case AckPolicy::Ack::Now:
                    ack_now(block);
                    return;
            }
        }

        /// An immediate ACK, stating the edge `edge` names: queued through IP before the next segment is processed; a
        /// refusal leaves an ordinary ACK pending for flush. When the close only waited for this ACK, Closed follows
        /// it, whichever segment prompted it.
        void ack_now(ControlBlock& block, const Edge edge = Edge::Offer) noexcept {
            if (!transmitter_.send_pure_ack(block, edge)) {
                transmitter_.queue_ack(block);
            }
            lifecycle_.maybe_finish(block);
        }

        Context& context_;
        Lifecycle& lifecycle_;
        AckProcessor& acks_;
        Transmitter& transmitter_;
#if defined(ALOE_TCP_LAST_FLOW_CACHE)
        ControlBlock* last_ = nullptr;
#endif
    };

}  // namespace aloe::tcp::detail
