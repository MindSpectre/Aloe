#pragma once

#include <algorithm>
#include <aloe/core>
#include <aloe/loop>
#include <aloe/stream>
#include <aloe/wire>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <tuple>
#include <utility>

#include <detail/ack_policy.hpp>
#include <detail/connection_list.hpp>
#include <detail/connection_table.hpp>
#include <detail/control_block.hpp>
#include <detail/isn_generator.hpp>
#include <detail/stack_context.hpp>
#include <detail/transmitter.hpp>
#include <flow_table.hpp>
#include <tcp_config.hpp>
#include <tcp_counters.hpp>

namespace aloe::tcp::detail {

    /**
     * @brief A connection's life: the slot taken and bound, the handshake's numbers computed, every change of state
     * from the open to `Closed`, the events raised, the end of a connection whose timer gave up, `close`, `abort`
     * and `release`, and the connection `release` hands to the stack during its close and every way that one ends. It
     * owns the connection table, the ISN generator and the event list, arms and cancels each connection's third timer,
     * `life_timer`, and calls down into the Transmitter. No other part writes a connection's state: the Receiver says
     * what arrived and the Lifecycle moves the connection on.
     */
    template <typename Ip, typename CongestionControl>
    class Lifecycle {
    public:
        using ControlBlock = detail::ControlBlock<Ip, CongestionControl>;
        using Context      = StackContext<Ip, CongestionControl>;
        using Transmitter  = detail::Transmitter<Ip, CongestionControl>;
        using Sequence     = wire::TcpSequence;

        /// Draws the ISN generator's key: throws `std::system_error` when the kernel gives no random bytes. `wheel` is
        /// the shard's, which the third timer of every connection is armed on.
        Lifecycle(Context& context, Transmitter& transmitter, loop::TimerWheel& wheel)
            : context_{context},
              transmitter_{transmitter},
              wheel_{wheel},
              table_{context.config, context.ip.queue().steering()},
              isn_{IsnGenerator::draw_key()} {
        }

        // The directory.
        [[nodiscard]] std::expected<void, ListenError> listen(const std::uint16_t port) noexcept {
            return table_.listen(port);
        }

        /// Connections already open stay open.
        void unlisten(const std::uint16_t port) noexcept {
            table_.unlisten(port);
        }

        [[nodiscard]] bool listening(const std::uint16_t port) const noexcept {
            return table_.listening(port);
        }

        [[nodiscard]] std::size_t table_size() const noexcept {
            return table_.size();
        }

        /// Slots taken, owned or not: a Closed connection not yet released holds one and no flow.
        [[nodiscard]] std::size_t slots_in_use() const noexcept {
            return table_.slots_in_use();
        }

        /// The table, for the Receiver's lookup and base hash.
        [[nodiscard]] const ConnectionTable& table() const noexcept {
            return table_;
        }

        /// For tests: the next connection opened takes this initial sequence number instead of its flow's.
        void force_next_isn(const Sequence isn) noexcept {
            isn_.force(isn);
        }

        // Opening.
        /// A SynSent block the caller owns; its SYN is queued, or waits for ARP on the timer.
        [[nodiscard]] std::expected<ControlBlock*, ConnectError> connect(const Endpoint peer) noexcept {
            if (!context_.ip.next_hop(peer.address)) {
                return std::unexpected{ConnectError::NoRoute};
            }
            if (transmitter_.nodes_available() == 0) {
                return std::unexpected{ConnectError::TableFull};  // no retransmission-queue node for the SYN
            }
            const std::expected<Placement, ConnectError> placed =
                table_.place(peer, context_.ip.address(), context_.ip.queue().steering(), context_.ip.queue().index());
            if (!placed) {
                return std::unexpected{placed.error()};
            }
            const std::optional<std::uint32_t> slot = table_.take_slot();
            if (!slot) {
                return std::unexpected{ConnectError::TableFull};
            }
            ControlBlock& block = context_.blocks[*slot];
            block.taken         = true;
            bind_flow(block, Endpoint{.address = context_.ip.address(), .port = placed->port}, peer, placed->base_hash);
            block.state = State::SynSent;
            block.owned = true;
            open(block);
            // Arms the timer on a send or an ARP wait; a refused send leaves the SYN to the RTO.
            std::ignore = transmitter_.queue_control(block, wire::TcpFlags{wire::TcpFlag::Syn}, block.send.iss);
            if (!block.timer.armed()) {
                transmitter_.arm_retransmit(block);
            }
            return &block;
        }

        /// A slot for a SYN a listener took: bound, SynReceived, not owned, opened; null when the table is full.
        [[nodiscard]] ControlBlock*
        accept_slot(const Endpoint local, const Endpoint remote, const std::uint32_t base_hash) noexcept {
            const std::optional<std::uint32_t> slot = table_.take_slot();
            if (!slot) {
                return nullptr;
            }
            ControlBlock& block = context_.blocks[*slot];
            block.taken         = true;
            bind_flow(block, local, remote, base_hash);
            block.state = State::SynReceived;
            block.owned = false;
            open(block);
            return &block;
        }

        /// The active open was answered: Established, counted, `Connected` raised.
        void connected(ControlBlock& block) noexcept {
            assert(block.state == State::SynSent && "only a SYN of ours is answered");
            establish(block);
            // The SYN's byte, as Linux's `tcp_rcv_synsent_state_process` counts it through `tcp_ack`: an ACK of the
            // ISS, the peer's data sent before it saw our handshake ACK, is then old rather than too old, and
            // delivered.
            block.send.count_acked(1);
            ++context_.counters.connections_opened;
            raise(block, stream::Event::Connected);
        }

        /// The passive open's SYN-ACK was acknowledged: Established, and the application's from `Accepted` on.
        void accepted(ControlBlock& block) noexcept {
            assert(block.state == State::SynReceived && "only a passive open is accepted");
            establish(block);
            block.owned = true;
            ++context_.counters.connections_accepted;
            raise(block, stream::Event::Accepted);
        }

        // Events.
        /// Nothing for a connection nobody owns: a passive open not yet accepted, or one released during its close,
        /// which raises no event (the life-cycle design, "A released connection").
        void raise(ControlBlock& block, const stream::Event event) noexcept {
            if (!block.owned) {
                return;
            }
            block.events |= event;
            if (!events_.contains(block)) {
                events_.push_back(block);
            }
        }

        [[nodiscard]] ControlBlock* pop_event() noexcept {
            return events_.pop_front();
        }

        [[nodiscard]] std::size_t pending_events() const noexcept {
            return events_.size();
        }

        // Closing.
        /// The last ACK the peer is owed must be queued before Closed is published; flush retries the rest.
        void maybe_finish(ControlBlock& block) noexcept {
            if (block.finish_pending && !transmitter_.ack_pending(block)) {
                finish(block);
            }
        }

        /// FIN after what was committed: Established moves to FinWait1, CloseWait to LastAck; elsewhere nothing. An
        /// open preparation stays the application's: its next commit refuses it, as the connection left the sendable
        /// states. The FIN's entry is the node Established set aside, so the pool never refuses it. A FIN the peer's
        /// window does not cover, Linux's `tcp_snd_wnd_test`, waits in the queue, unsent, for the ACK that opens the
        /// window (`send_unsent`), while the probes go on; a Linux peer drops a FIN sent into its zero window. The
        /// congestion window does not gate a FIN, as it does not in Linux.
        void close(ControlBlock& block) noexcept {
            switch (block.state) {
                case State::Established:
                    block.state = State::FinWait1;
                    break;
                case State::CloseWait:
                    block.state = State::LastAck;
                    break;
                default:
                    return;
            }
            const Sequence fin  = block.send.nxt;
            const bool idle     = !transmitter_.in_flight(block);  // else the RTO already runs for the data
            block.send.fin_sent = true;
            block.send.nxt      = fin + 1;  // the FIN takes its number whether or not it left: the timer resends it
            const std::optional<std::uint32_t> entry = transmitter_.enqueue_fin(block, fin);
            if (!entry) {
                // Unreachable by construction; a release build resets rather than hangs.
                ++context_.counters.send_refused;
                abort(block);
                return;
            }
            if (!block.send.covers(fin + 1)) {
                if (idle && !block.probing()) {
                    // A zero window with nothing in flight is probed already, as a rule.
                    transmitter_.start_probing(block);
                }
                return;
            }
            std::ignore = transmitter_.transmit_entry(block, *entry);
            if (idle && (!block.timer.armed() || block.probing())) {
                transmitter_.arm_retransmit(block);  // refused: the RTO tries again, and takes the timer from a probe
            }
        }

        /**
         * The peer's FIN arrived in order: `PeerClosed` raised and the state moved on. Says when the FIN's ACK goes:
         * at once where our own close is under way, since the close waits on it, and with the next flush otherwise,
         * where the application's close may carry it.
         */
        [[nodiscard]] AckPolicy::Ack peer_closed(ControlBlock& block) noexcept {
            raise(block, stream::Event::PeerClosed);
            switch (block.state) {
                case State::Established:
                    block.state = State::CloseWait;
                    return AckPolicy::Ack::Flush;
                case State::FinWait1:
                    block.state = State::Closing;
                    return AckPolicy::Ack::Now;
                case State::FinWait2:
                    // A released connection's FIN-WAIT-2 timer waited for this FIN: the wait is over, and what is left
                    // is the FIN's ACK, which the flush retries as an owned connection's, however long the device
                    // refuses it. Linux's timewait sock of substate FIN_WAIT2 likewise leaves that substate on the FIN
                    // (`tcp_timewait_state_process`, tcp_minisocks.c:167-183). Only that use is cancelled.
                    if (block.life_kind == LifeTimerKind::FinWait2) {
                        disarm_life(block);
                    }
                    block.finish_pending = true;  // the terminal ACK goes before Closed is published
                    return AckPolicy::Ack::Now;
                default:
                    return AckPolicy::Ack::Flush;
            }
        }

        /// Our FIN was acknowledged, so the queue is empty: FinWait1 waits for the peer's FIN in FinWait2, a released
        /// connection on the FIN-WAIT-2 timer from now, as Linux's `tcp_rcv_state_process` makes an orphan a timewait
        /// sock of substate FIN_WAIT2 (`tcp_time_wait(sk, TCP_FIN_WAIT2, tmo)`, tcp_input.c:7447) and leaves a held
        /// socket with no timer (7414-7418); Closing and LastAck are done, and `Closed` follows once no ACK is owed
        /// (`maybe_finish`).
        void fin_acknowledged(ControlBlock& block) noexcept {
            switch (block.state) {
                case State::FinWait1:
                    block.state = State::FinWait2;
                    if (!block.owned) {
                        arm_fin_wait2(block);
                    }
                    break;
                case State::Closing:
                case State::LastAck:
                    block.finish_pending = true;
                    break;
                default:
                    break;
            }
        }

        /// The peer's RST was accepted: a passive open nobody took, or a released connection, is freed silently; any
        /// other connection is Closed with `Reset` raised.
        void peer_reset(ControlBlock& block) noexcept {
            if (end_unowned(block, &TcpCounters::released_reset)) {
                return;
            }
            ++context_.counters.connections_reset;
            set_closed(block);
            raise(block, stream::Event::Reset);
        }

        /// An active open the stack refuses on the peer's SYN-ACK: Closed, with `Reset` raised, as an open the peer
        /// refused. Not counted in `connections_reset`, which counts RSTs received.
        void refuse_open(ControlBlock& block) noexcept {
            assert(block.state == State::SynSent && "only an active open is refused on its SYN-ACK");
            set_closed(block);
            raise(block, stream::Event::Reset);
        }

        void abort(ControlBlock& block) noexcept {
            // A connection the stack holds was released: its handle has been invalid since. A release build ignores
            // the call, which would otherwise leave the slot taken, unowned and Closed, with nothing to free it.
            assert((!block.taken || block.owned) && "abort of a connection the stack holds");
            if (block.taken && !block.owned) {
                return;
            }
            if (block.state == State::Closed) {
                return;
            }
            // RFC 9293's ABORT in SYN-SENT: the peer holds nothing of ours to take back, so no RST leaves.
            if (block.state != State::SynSent) {
                std::ignore = transmitter_.send_reset(block);
            }
            set_closed(block);
            raise(block, stream::Event::Closed);
        }

        /**
         * The owner's last call (the life-cycle design, "Ownership: what `release()` means"). In FinWait1, FinWait2,
         * Closing and LastAck, the close under way, with nothing unread, the stack takes the connection and finishes
         * the close (`hand_over`): no RST, and the slot is freed when the connection ends. With bytes unread there, a
         * RST as `abort` sends it, since data was thrown away (RFC 1122 4.2.2.13, RFC 2525 2.17; Linux's
         * `__tcp_close`), counted in `release_resets_unread`. What is held above a gap and the peer's FIN are not
         * unread. In Established, CloseWait and SynSent `abort` first, as before; in Closed nothing is sent. Every
         * path but the hand-over frees the slot here.
         */
        void release(ControlBlock& block) noexcept {
            // A connection the stack holds was released once already: its handle has been invalid since. A free slot
            // is not taken and goes on to `free_slot`'s own assertion. A release build ignores the call.
            assert((!block.taken || block.owned) && "release of a connection the stack holds");
            if (block.taken && !block.owned) {
                return;
            }
            switch (block.state) {
                case State::FinWait1:
                case State::FinWait2:
                case State::Closing:
                case State::LastAck:
                    if (block.receive.unread() == 0) {
                        hand_over(block);
                        return;
                    }
                    ++context_.counters.release_resets_unread;
                    abort(block);
                    break;
                case State::SynSent:
                case State::SynReceived:  // never the owner's: asserted above
                case State::Established:
                case State::CloseWait:
                    abort(block);
                    break;
                case State::Closed:
                    break;
            }
            free_slot(block);
        }

        /// Data arrived for a released connection and its RST was sent, or refused (`Receiver::receive_synchronized`):
        /// counted, and the slot freed.
        void released_data(ControlBlock& block) noexcept {
            assert(!block.owned && "only a released connection is reset for the data it is sent");
            ++context_.counters.released_reset_on_data;
            free_slot(block);
        }

        // The timers.
        /// Called by the wheel through the stack's trampoline with the timer unarmed. The Transmitter resends, probes
        /// or polls and re-arms (`Transmitter::on_timer`); what is left here is the end of a connection it gave up on.
        void on_timer(ControlBlock& block) noexcept {
            switch (transmitter_.on_timer(block)) {
                case TimerExpiry::Handled:
                    return;
                case TimerExpiry::TimedOut:
                    time_out(block, /*by_user_timeout=*/false);
                    return;
                case TimerExpiry::UserTimedOut:
                    time_out(block, /*by_user_timeout=*/true);
                    return;
                case TimerExpiry::Unresolved:
                    fail_unresolved(block);
                    return;
            }
        }

        /**
         * The third timer fired, unarmed by the wheel; `life_kind`, cleared first, says what for. The FIN-WAIT-2 timer:
         * the peer's FIN never came, so the released connection ends, counted in `released_fin_wait2_timeouts`, its
         * slot freed and nothing sent, as Linux's timewait sock of substate FIN_WAIT2 is killed in silence at its
         * expiry (`tw_timer_handler`, `inet_twsk_kill`); a FIN that comes later finds no connection and is reset.
         */
        void on_life_timer(ControlBlock& block) noexcept {
            const LifeTimerKind kind = std::exchange(block.life_kind, LifeTimerKind::None);
            switch (kind) {
                case LifeTimerKind::FinWait2: {
                    [[maybe_unused]] const bool ended = end_unowned(block, &TcpCounters::released_fin_wait2_timeouts);
                    assert(ended && "only a released connection waits on the FIN-WAIT-2 timer");
                    return;
                }
                case LifeTimerKind::None:
                case LifeTimerKind::Keepalive:
                case LifeTimerKind::TimeWait:
                    assert(false && "the third timer is armed only as the FIN-WAIT-2 timer");
                    return;
            }
        }

        /// The third timer stopped, whatever it was armed for, and its use cleared; one branch and no wheel operation
        /// when it was not armed.
        void disarm_life(ControlBlock& block) noexcept {
            if (block.life_timer.armed()) {
                wheel_.cancel(block.life_timer);
            }
            block.life_kind = LifeTimerKind::None;
        }

    private:
        /**
         * Established: the FIN's node set aside, the policy's first window taken from the negotiated MSS, and the sum
         * of SND.UNA's advances zeroed. Both opens come here after the handshake's own ACK moved SND.UNA
         * (`AckProcessor::handshake_acknowledged`), so the SYN's number is not in the sum: that is Linux's passive
         * open, whose child `tcp_create_openreq_child` builds with SND.UNA already past the SYN-ACK and `bytes_acked`
         * at zero, so until the peer acknowledges data every ACK below SND.UNA is too old (`SendSequence::ack_floor`).
         * The active open then counts the SYN (`connected`).
         */
        void establish(ControlBlock& block) noexcept {
            block.state = State::Established;
            transmitter_.reserve_fin_node(block);
            block.recovery.establish(block.mss());
            block.send.bytes_acked = 0;
        }

        void free_slot(ControlBlock& block) noexcept {
            // Every slot connect or accept_slot took is taken until here; a free slot is not, and pushing its index
            // again would hand one slot to two opens. A release build ignores the second call.
            assert(block.taken && "release of a free slot");
            if (!block.taken) {
                return;
            }
            transmitter_.disarm(block);
            transmitter_.disarm_ack(block);
            disarm_life(block);
            if (block.indexed) {
                // A Closed connection left the table at set_closed, and its key may since name another connection's
                // flow: only a block still indexed erases it.
                std::ignore = table_.erase(block.key, block.base_hash);
            }
            return_chain(block);
            transmitter_.drop_queue(block);
            block.prepared.reset();
            events_.remove(block);
            transmitter_.forget(block);
            block.clear();
            table_.free_slot(block.index);
        }

        /// Closed, with nothing armed, pending or queued: after a terminal event nothing is resent, so the
        /// retransmission queue is dropped, its packets back now or when the device returns them, and the packets held
        /// above a gap go back at once, since nothing can fill it any more. In-order held segments stay until release,
        /// and so does an open preparation: the application may still write into its span, and the next commit
        /// refuses it. The flow leaves the table here, not at release (the life-cycle design, "`Closed` leaves the
        /// flow table"): a segment for it is then one for no connection, and a SYN to a listener opens another
        /// connection in a slot of its own while the owner still holds this one.
        void set_closed(ControlBlock& block) noexcept {
            // A connection nobody owns ends through `end_unowned`, `finish` or `released_data`, each of which frees
            // its slot: a Closed connection is always its owner's to release.
            assert(block.owned && "only an owned connection becomes Closed");
            if (block.state == State::SynSent) {
                // The offers were never answered: nothing was negotiated.
                block.timestamps.withdraw();
                block.sack.withdraw();
            }
            assert(block.indexed && "a connection is indexed from its open until Closed");
            if (block.indexed) {
                std::ignore   = table_.erase(block.key, block.base_hash);
                block.indexed = false;
            }
            block.state = State::Closed;
            transmitter_.disarm(block);
            transmitter_.disarm_ack(block);  // no ACK is owed to a closed connection's peer
            disarm_life(block);
            block.unresolved_polls = 0;
            transmitter_.forget(block);
            block.finish_pending = false;
            transmitter_.drop_queue(block);  // and off the deferred list
            block.reassembly.release(context_.pool);
            block.sack.drop();  // nothing is held above the gap any more, so nothing is reported
        }

        /// The close is complete, in FinWait2, Closing or LastAck (`maybe_finish`): counted, then a released
        /// connection's slot is freed, and an owned connection becomes Closed with `Closed` raised.
        void finish(ControlBlock& block) noexcept {
            ++context_.counters.connections_closed;
            if (!block.owned) {
                free_slot(block);
                return;
            }
            set_closed(block);
            raise(block, stream::Event::Closed);
        }

        /**
         * `release()` during the close with nothing unread: the stack takes the connection (the life-cycle design, "A
         * released connection"). It is owned no more, so it raises nothing (`raise`); its pending events go and it
         * leaves the event list; an open preparation is dropped; the packets it holds, in order (none, as nothing is
         * unread) and above a gap, go back to the pool and its SACK blocks with them, since payload it is sent now
         * resets it before the peer's FIN and is refused after it. Otherwise it goes on as a full connection: its FIN
         * and unacknowledged data are resent, the peer's FIN is taken, and every segment meets the first checks.
         * Whatever the third timer was armed for stops first; in FinWait2, while the peer's FIN has not arrived, it is
         * then armed as the FIN-WAIT-2 timer, from now, as Linux's `__tcp_close` turns an orphan already in FIN_WAIT2
         * into a timewait sock of that substate (tcp.c:3265-3284); from FinWait1 it is armed when our FIN is
         * acknowledged (`fin_acknowledged`). Counted in `connections_released`.
         */
        void hand_over(ControlBlock& block) noexcept {
            disarm_life(block);
            block.owned  = false;
            block.events = {};
            events_.remove(block);
            block.prepared.reset();
            // Where this departs from Linux: `__tcp_close` frees only `sk_receive_queue`, the in-order data
            // (tcp.c:3168-3176), and its orphan keeps its out-of-order queue, and with it its SACK blocks, until it
            // becomes a timewait sock. Here what is held above a gap goes back too, as the design's "A released
            // connection" says and as a released connection holds no packet of the receive pool. On the wire: no SACK
            // block is reported after the release, and with nothing held there is no end of the highest range held,
            // so a RST there is challenged like any other inside the window.
            return_chain(block);
            block.sack.drop();
            ++context_.counters.connections_released;
            // The FIN-WAIT-2 timer is for a peer that never sends its FIN. In FinWait2 `finish_pending` is set by that
            // FIN alone, arrived in order while its ACK waits for the device (`peer_closed`): released after it, the
            // connection waits for that ACK only, as when the FIN comes after the release and ends the wait.
            if (block.state == State::FinWait2 && !block.finish_pending) {
                arm_fin_wait2(block);
            }
        }

        /// A connection nobody owns ends: a half-open one counted in `handshakes_failed`, a released one in `released`;
        /// its slot is freed. False, and nothing done, for an owned connection. Replaces `discard_unowned`.
        [[nodiscard]] bool end_unowned(ControlBlock& block, std::uint64_t TcpCounters::* const released) noexcept {
            if (block.owned) {
                return false;
            }
            if (block.state == State::SynReceived) {
                ++context_.counters.handshakes_failed;
            } else {
                assert((block.state == State::FinWait1 || block.state == State::FinWait2 ||
                        block.state == State::Closing || block.state == State::LastAck) &&
                       "a connection is unowned until its handshake completes, and once released during its close");
                ++(context_.counters.*released);
            }
            free_slot(block);
            return true;
        }

        using EventList = ConnectionList<ControlBlock, &ControlBlock::event_link>;

        /// The flow's identity, indexed in the table under `base_hash`; the caller found the flow free.
        void bind_flow(ControlBlock& block,
                       const Endpoint local,
                       const Endpoint remote,
                       const std::uint32_t base_hash) noexcept {
            block.local     = local;
            block.remote    = remote;
            block.key       = FlowKey{.remote = remote.address, .remote_port = remote.port, .local_port = local.port};
            block.base_hash = base_hash;
            [[maybe_unused]] const bool inserted = table_.insert(block.key, block.index, base_hash);
            assert(inserted && "the caller found the flow free");
            block.indexed = true;
        }

        /// Numbers the connection's SYN from its flow's ISN at the context's stamp and starts its sender from scratch:
        /// RFC 6582's `recover` just below the ISN, no round-trip sample, the initial RTO and no retry; makes the
        /// timestamps and SACK-permitted offers, the timestamps with the flow's offset. The caller bound the endpoints.
        void open(ControlBlock& block) noexcept {
            const IsnGenerator::Numbers numbers = isn_.numbers(block.local, block.remote, context_.now);
            block.send.open(numbers.isn);
            block.recovery.open(block.send.iss);
            block.rtt.reset(context_.config.rto_initial);
            // The SYN or SYN-ACK offers; the peer decides.
            block.timestamps.offer(context_.config.timestamps, numbers.timestamp_offset);
            block.sack.offer(context_.config.sack);
            block.retransmit_count = 0;
        }

        /**
         * A released connection in FinWait2 waits for the peer's FIN `max(fin_wait2_timeout, 3.5 RTO)` from now, the
         * RTO as it stands, backoff included: Linux's `tcp_fin_time`, which floors `tcp_fin_timeout` at
         * `(rto << 2) - (rto >> 1)`. Nothing the peer sends but its FIN changes it, which ends it (`peer_closed`), and
         * nothing arms it again.
         */
        void arm_fin_wait2(ControlBlock& block) noexcept {
            const core::Duration rto  = block.rtt.rto();
            // 3.5 times the RTO, `rto * 7 / 2` to the nanosecond, written so that an RTO at `rto_max`'s bound, a
            // quarter of core::Duration, does not overflow.
            const core::Duration wait = std::max(context_.config.fin_wait2_timeout, rto * 3 + rto / 2);
            block.life_kind           = LifeTimerKind::FinWait2;
            wheel_.arm(block.life_timer, context_.now + wait);
        }

        /// Both chains back to the pool: the in-order one and the one above a gap.
        void return_chain(ControlBlock& block) noexcept {
            block.receive.release(context_.pool);
            block.reassembly.release(context_.pool);
        }

        /// The retry cap or the user timeout ran out: `TimedOut` for an owned connection, counted apart when the user
        /// timeout ended it; a connection nobody owns is freed, with nothing sent.
        void time_out(ControlBlock& block, const bool by_user_timeout) noexcept {
            if (end_unowned(block, &TcpCounters::released_timed_out)) {
                return;
            }
            ++context_.counters.connections_timed_out;
            if (by_user_timeout) {
                ++context_.counters.connections_user_timed_out;
            }
            set_closed(block);
            raise(block, stream::Event::TimedOut);
        }

        /// The next hop never answered ARP: a failure of its own, told apart from a segment that left and was ignored;
        /// a connection nobody owns is freed, a released one counted as given up.
        void fail_unresolved(ControlBlock& block) noexcept {
            if (end_unowned(block, &TcpCounters::released_timed_out)) {
                return;
            }
            ++context_.counters.connections_unresolved;
            set_closed(block);
            raise(block, stream::Event::Unresolved);
        }

        Context& context_;
        Transmitter& transmitter_;
        loop::TimerWheel& wheel_;  ///< The shard's: each connection's third timer is armed on it.
        ConnectionTable table_;
        EventList events_ = {};
        IsnGenerator isn_;
    };

}  // namespace aloe::tcp::detail
