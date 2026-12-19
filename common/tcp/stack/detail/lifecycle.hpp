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
#include <detail/keepalive.hpp>
#include <detail/stack_context.hpp>
#include <detail/transmitter.hpp>
#include <flow_table.hpp>
#include <tcp_config.hpp>
#include <tcp_counters.hpp>

namespace aloe::tcp::detail {

    /// Why a wait in TimeWait ends (`Lifecycle::end_wait`).
    enum class WaitEnd : std::uint8_t {
        Expired,   ///< `time_wait` passed with nothing to restart it.
        Reset,     ///< The peer's RST exactly at RCV.NXT: counted in `time_wait_reset`.
        Reopened,  ///< A SYN opened a new connection on the four-tuple: counted in `time_wait_reopened`.
        Taken,     ///< A new connection took the slot of a released wait at a full table: counted in `time_wait_taken`.
    };

    /**
     * @brief A connection's life: the slot taken and bound, the handshake's numbers computed, every change of state
     * from the open to `Closed`, through `TimeWait` after a close this side began, the events raised, the end of a
     * connection whose timer gave up, keepalive's probes and the end it gives a silent peer, `close`, `abort` and
     * `release`, and the connection `release` hands to the stack during its close and every way that one ends. It owns
     * the connection table, the ISN generator, the event list and the list of released connections in TimeWait, whose
     * front, the wait that has been the stack's longest, gives its slot to a new connection at a full table, arms and
     * cancels each connection's third timer, `life_timer`, and calls down into the Transmitter. No other part writes a
     * connection's state: the Receiver says what arrived and the Lifecycle moves the connection on.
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

        /// Released connections in TimeWait: the list a full table takes from.
        [[nodiscard]] std::size_t released_in_time_wait() const noexcept {
            return waits_.size();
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
            const std::optional<std::uint32_t> slot = take_slot();
            if (!slot) {
                return std::unexpected{ConnectError::TableFull};
            }
            ControlBlock& block = context_.blocks[*slot];
            block.taken         = true;
            bind_flow(block, Endpoint{.address = context_.ip.address(), .port = placed->port}, peer, placed->base_hash);
            block.state = State::SynSent;
            block.owned = true;
            open(block);
            transmitter_.queue_control(block, wire::TcpFlags{wire::TcpFlag::Syn}, block.send.iss);
            return &block;
        }

        /// Route, MSS and send-node checks have passed. A released wait supplies its own slot. For an owned
        /// wait secure another slot first, since the application retains its handle and unread bytes.
        [[nodiscard]] ControlBlock* accept_slot(const Endpoint local,
                                                const Endpoint remote,
                                                const std::uint32_t base_hash,
                                                ControlBlock* waiting) noexcept {
            std::optional<Sequence> isn;
            if (waiting != nullptr) {
                isn = IsnGenerator::after(waiting->send.nxt);
                if (!waiting->owned) {
                    end_wait(*waiting, WaitEnd::Reopened);
                    waiting = nullptr;  // take_slot now returns the slot just freed
                }
            }
            const auto slot = take_slot();
            if (!slot) {
                return nullptr;
            }
            if (waiting != nullptr) {
                end_wait(*waiting, WaitEnd::Reopened);
            }
            ControlBlock& block = context_.blocks[*slot];
            block.taken         = true;
            bind_flow(block, local, remote, base_hash);
            block.state = State::SynReceived;
            block.owned = false;
            open(block, isn);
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
        /// which raises no event, its handle being invalid since `release()`.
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
        /// Closed waits for the last ACK to leave. After release, bound the wait from the later of release and
        /// completion of both FIN steps. A repeated FIN or another refused answer leaves the deadline alone.
        void maybe_finish(ControlBlock& block) noexcept {
            if (!block.finish_pending) {
                return;
            }
            if (!transmitter_.ack_pending(block)) {
                ++context_.counters.connections_closed;
                finish(block);
            } else if (!block.owned && block.life_kind != LifeTimerKind::FinalAck) {
                block.life_kind = LifeTimerKind::FinalAck;
                wheel_.arm(block.life_timer, context_.now + context_.config.tx_timeout);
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
            const Sequence fin    = block.send.committed;
            const bool idle       = !transmitter_.in_flight(block);  // else the RTO already runs for the data
            block.send.fin_queued = true;
            block.send.committed  = fin + 1;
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
            transmitter_.send_fin(block, *entry);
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
                    // The peer's FIN ends the FIN-WAIT-2 timer. If its ACK is refused, maybe_finish starts the
                    // grace period on that same timer for a released connection.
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

        /// A matching ICMP error ends a live connection. A reset towards a synchronized peer is best effort.
        void unreachable(ControlBlock& block, const net::Ipv4Error& error) noexcept {
            ++context_.counters.icmp_ends;
            if (error.type == wire::IcmpType::DestinationUnreachable &&
                error.code == std::to_underlying(wire::UnreachableCode::FragmentationNeeded)) {
                ++context_.counters.icmp_fragmentation_needed;
            }
            if (block.state != State::SynSent && block.state != State::SynReceived) {
                std::ignore = transmitter_.send_reset(block);
            }
            if (end_unowned(block, &TcpCounters::released_unreachable)) {
                return;
            }
            block.icmp_error = error;
            set_closed(block);
            raise(block, stream::Event::Unreachable);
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
            // In TimeWait nothing of the connection is left to take back: the peer acknowledged our FIN and we its
            // own, and the wait runs on, as Linux's timewait sock runs on whatever its socket's owner does
            // (`tcp_time_wait`).
            if (block.state == State::Closed || block.state == State::TimeWait) {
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
         * The owner's last call. After `close()` the two calls do what Linux's close(2) does (`__tcp_close`); alone, in
         * Established or CloseWait, it aborts where Linux sends a FIN, a departure the TCP page's note "Where the brick
         * departs from the RFCs and from Linux" lists. In FinWait1, FinWait2, Closing and LastAck, the close under way,
         * with nothing unread, the stack takes the connection and finishes the close (`hand_over`): no RST, and the
         * slot is freed when the connection ends. With bytes unread there, a RST as `abort` sends it, since data was
         * thrown away (RFC 1122 4.2.2.13, RFC 2525 2.17; Linux's `__tcp_close`), counted in `release_resets_unread`.
         * What is held above a gap and the peer's FIN are not unread. In TimeWait the protocol is over: the stack takes
         * the connection whatever is unread, with no RST, and the wait runs on and frees the slot at its end. In
         * Established, CloseWait and SynSent it aborts the connection (`abort`), with a RST in all but SynSent; in
         * Closed nothing is sent. Every path but the hand-over frees the slot here.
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
                case State::TimeWait:
                    hand_over(block);
                    return;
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
                    ++context_.counters.tcp_retries_exhausted;
                    time_out(block, /*by_user_timeout=*/false);
                    return;
                case TimerExpiry::TxTimedOut:
                    ++context_.counters.tx_stalls_timed_out;
                    time_out(block, /*by_user_timeout=*/false);
                    return;
                case TimerExpiry::UserTimedOut:
                    time_out(block, /*by_user_timeout=*/true);
                    return;
                case TimerExpiry::Unresolved:
                    ++context_.counters.arp_polls_exhausted;
                    fail_unresolved(block);
                    return;
            }
        }

        /**
         * The third timer fired, unarmed by the wheel; `life_kind`, cleared first, says what for. Keepalive: what an
         * idle period, a probe or the end calls for (`keepalive_expired`). The FIN-WAIT-2 timer: the peer's FIN never
         * came, so the released connection ends, counted in `released_fin_wait2_timeouts`, its slot freed and nothing
         * sent, as Linux's timewait sock of substate FIN_WAIT2 is killed in silence at its expiry (`tw_timer_handler`,
         * `inet_twsk_kill`); a FIN that comes later finds no connection and is reset. FinalAck ends a released
         * close whose ACK is still blocked, without counting a successful close. The TimeWait timer: `time_wait`
         * passed since the wait began or was last restarted, and the wait ends, in silence too (`end_wait`).
         */
        void on_life_timer(ControlBlock& block) noexcept {
            const LifeTimerKind kind = std::exchange(block.life_kind, LifeTimerKind::None);
            switch (kind) {
                case LifeTimerKind::Keepalive:
                    keepalive_expired(block);
                    return;
                case LifeTimerKind::FinWait2: {
                    [[maybe_unused]] const bool ended = end_unowned(block, &TcpCounters::released_fin_wait2_timeouts);
                    assert(ended && "only a released connection waits on the FIN-WAIT-2 timer");
                    return;
                }
                case LifeTimerKind::FinalAck:
                    assert(!block.owned && block.finish_pending && transmitter_.ack_pending(block));
                    ++context_.counters.released_final_ack_timeouts;
                    finish(block);
                    return;
                case LifeTimerKind::TimeWait:
                    end_wait(block, WaitEnd::Expired);
                    return;
                case LifeTimerKind::None:
                    assert(false && "the third timer fires only for the use it was armed for");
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

        /// The wait's timer again for `time_wait` from the context's stamp, as Linux's `inet_twsk_reschedule` restarts
        /// it with TCP_TIMEWAIT_LEN: one wheel operation, which re-arms the one timer, and the block keeps its place
        /// on the list of waits.
        void restart_wait(ControlBlock& block) noexcept {
            assert(block.state == State::TimeWait && "only a wait is restarted");
            block.life_kind = LifeTimerKind::TimeWait;
            wheel_.arm(block.life_timer, context_.now + context_.config.time_wait);
        }

        /**
         * The wait ends, as Linux's timewait sock does (`tw_timer_handler`, `inet_twsk_deschedule_put`), counted by
         * `end`: off the list of waits, then a released connection's slot is freed, and an owned connection becomes
         * Closed and leaves the flow table with no second event, its `Closed` raised at the entry, its slot and unread
         * bytes the owner's until `release()`. The block is then cleared or Closed, and the caller reads none of it.
         */
        void end_wait(ControlBlock& block, const WaitEnd end) noexcept {
            assert(block.state == State::TimeWait && "only a wait ends");
            switch (end) {
                case WaitEnd::Expired:
                    break;
                case WaitEnd::Reset:
                    ++context_.counters.time_wait_reset;
                    break;
                case WaitEnd::Reopened:
                    ++context_.counters.time_wait_reopened;
                    break;
                case WaitEnd::Taken:
                    ++context_.counters.time_wait_taken;
                    break;
            }
            waits_.remove(block);
            if (!block.owned) {
                free_slot(block);
                return;
            }
            set_closed(block);
        }

    private:
        /**
         * Established: the FIN's node set aside, the policy's first window taken from the negotiated MSS, and the sum
         * of SND.UNA's advances zeroed. Both opens come here after the handshake's own ACK moved SND.UNA
         * (`AckProcessor::handshake_acknowledged`), so the SYN's number is not in the sum: that is Linux's passive
         * open, whose child `tcp_create_openreq_child` builds with SND.UNA already past the SYN-ACK and `bytes_acked`
         * at zero, so until the peer acknowledges data every ACK below SND.UNA is too old (`SendSequence::ack_floor`).
         * The active open then counts the SYN (`connected`). Keepalive starts here, the handshake's last segment the
         * first one heard, and with `keepalive_idle` positive its timer is armed for that long, as Linux arms it when
         * an open completes (`tcp_finish_connect`, `tcp_create_openreq_child`): the one arming outside its own expiry;
         * with keepalive off nothing is armed.
         */
        void establish(ControlBlock& block) noexcept {
            block.state = State::Established;
            transmitter_.reserve_fin_node(block);
            block.recovery.establish(block.mss());
            block.send.bytes_acked = 0;
            block.keepalive.start(context_.now);
            if (context_.config.keepalive_idle > core::Duration::zero()) {
                arm_keepalive(block, context_.config.keepalive_idle);
            }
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
            waits_.remove(block);  // `end_wait` took a wait off already; a no-op for a block that is not listed
            transmitter_.forget(block);
            block.clear();
            table_.free_slot(block.index);
        }

        /// Closed, with nothing armed, pending or queued (`end_protocol`, and the third timer stopped). In-order held
        /// segments stay until release, and so does an open preparation: the application may still write into its
        /// span, and the next commit refuses it. The flow leaves the table here, not at release, as a Linux socket
        /// that reaches CLOSE leaves the established hash (`tcp_set_state`, `inet_unhash`): a segment for it is then
        /// one for no connection, and a SYN to a listener opens another connection in a slot of its own while the owner
        /// still holds this one.
        void set_closed(ControlBlock& block) noexcept {
            // A connection nobody owns ends through `end_unowned`, `finish`, `released_data` or `end_wait`, each of
            // which frees its slot: a Closed connection is always its owner's to release.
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
            disarm_life(block);
            end_protocol(block);
        }

        /// What Closed and TimeWait share, the protocol over: the send timer and the delayed ACK's unarmed, no ARP poll
        /// counted, off the ACK and retry lists, nothing left to finish, the retransmission queue dropped, its packets
        /// back now or when the device returns them, and the connection off the deferred list, and the packets held
        /// above a gap back at once, since nothing can fill it any more, with the SACK blocks that reported them. The
        /// third timer is the caller's: Closed stops it, TimeWait arms it.
        void end_protocol(ControlBlock& block) noexcept {
            transmitter_.disarm(block);
            transmitter_.disarm_ack(block);  // no ACK is owed to the peer any more
            block.send_wait = {};
            transmitter_.forget(block);
            block.finish_pending = false;
            transmitter_.drop_queue(block);  // and off the deferred list
            block.reassembly.release(context_.pool);
            block.sack.drop();  // nothing is held above the gap any more, so nothing is reported
        }

        /// The ACK left or the released connection's grace expired. In LastAck, the side that closed second ends at
        /// Closed, as RFC 9293 has it and Linux's `tcp_rcv_state_process` (tcp_input.c:7460-7465): a released
        /// connection's slot is freed, and an owned connection becomes Closed with `Closed` raised. In FinWait2, on the
        /// peer's FIN, and in Closing, on the ACK of our FIN, the close this side began is complete: TimeWait
        /// (`enter_wait`).
        void finish(ControlBlock& block) noexcept {
            if (block.state != State::LastAck) {
                enter_wait(block);
                return;
            }
            if (!block.owned) {
                free_slot(block);
                return;
            }
            set_closed(block);
            raise(block, stream::Event::Closed);
        }

        /**
         * The close this side began is complete, in FinWait2 or Closing, where RFC 9293 3.10.7.4 enters TIME-WAIT and
         * Linux's `tcp_rcv_state_process` calls `tcp_time_wait(sk, TCP_TIME_WAIT, 0)` (tcp_input.c:4997, 7455): counted
         * in `time_waits`; TimeWait; the protocol over as at Closed (`end_protocol`), but the flow stays in the table
         * and the block keeps RCV.NXT, SND.NXT, the edge last offered and the timestamps, which the wait's answers
         * state, and its in-order packets, readable until `release()`; the limiter starts with no stamp; the wait's
         * timer armed for `time_wait`. An owned connection raises `Closed`, once, here; a released one joins the back
         * of the list of waits, whose front a full table takes (`take_slot`). Where this departs from Linux: TimeWait
         * is a state of the connection's own slot, which its owner reads through `state()`, where Linux's socket reads
         * CLOSE at once and a separate timewait sock keeps the four-tuple (`tcp_time_wait`, tcp_minisocks.c:333-394).
         */
        void enter_wait(ControlBlock& block) noexcept {
            assert((block.state == State::FinWait2 || block.state == State::Closing) &&
                   "only the close this side began ends in TimeWait");
            ++context_.counters.time_waits;
            block.state = State::TimeWait;
            end_protocol(block);
            // The wait starts with no limiter stamp, as Linux's `tcp_time_wait` starts its timewait sock
            // (`tw_last_oow_ack_time = 0`, tcp_minisocks.c:351): its first limited answer always goes, however recent
            // the connection's last one.
            block.answers = {};
            restart_wait(block);
            if (block.owned) {
                raise(block, stream::Event::Closed);
                return;
            }
            waits_.push_back(block);
        }

        /**
         * A free slot, slot 0 first; at a full table the slot of the released wait at the front of the list of waits,
         * the wait that has been the stack's longest, which ends, counted in `time_wait_taken`: `free_slot` puts its
         * index back on top, so it is the one taken. The list is in the order connections were handed to the stack in
         * TimeWait, not by the time each spent there: one released during its close joins it when it enters the wait
         * (`enter_wait`), one released in the wait at its release (`hand_over`), and a restart does not move it
         * (`restart_wait`). So one that entered the wait first and was released later stands behind one that entered
         * later and was released earlier. A connection its owner holds is never on the list, and so never taken, nor
         * is a released one still closing, one whose last ACK IP or the device refuses (`maybe_finish`) among them.
         * Nothing when no slot is free and no released connection waits. Where this departs from Linux, which instead
         * gives a closing connection no TIME_WAIT at all once `tcp_max_tw_buckets` are in use (`inet_twsk_alloc`,
         * inet_timewait_sock.c:176-178), as the TCP page's note "Where the brick departs from the RFCs and from Linux"
         * lists.
         */
        [[nodiscard]] std::optional<std::uint32_t> take_slot() noexcept {
            if (const std::optional<std::uint32_t> slot = table_.take_slot()) {
                return slot;
            }
            ControlBlock* const oldest = waits_.front();
            if (oldest == nullptr) {
                return std::nullopt;
            }
            assert(!oldest->owned && "only a released connection waits on the list");
            end_wait(*oldest, WaitEnd::Taken);
            return table_.take_slot();
        }

        /**
         * `release()` during the close with nothing unread: the stack takes the connection, as Linux's `__tcp_close`
         * orphans a socket whose close is under way (`sock_orphan`). It is owned no more, so it raises nothing
         * (`raise`); its pending events go and it leaves the event list; an open preparation is dropped; the packets it
         * holds, in order (none, as nothing is unread) and above a gap, go back to the pool and its SACK blocks with
         * them, since payload it is sent now resets it before the peer's FIN and is refused after it. Otherwise it goes
         * on as a full connection: its FIN and unacknowledged data are resent, the peer's FIN is taken, and every
         * segment meets the first checks. Whatever the third timer was armed for stops first; in FinWait2, while the
         * peer's FIN has not arrived, it is then armed as the FIN-WAIT-2 timer, from now, as Linux's `__tcp_close`
         * turns an orphan already in FIN_WAIT2 into a timewait sock of that substate (tcp.c:3265-3284); from FinWait1
         * it is armed when our FIN is acknowledged (`fin_acknowledged`). Counted in `connections_released`. In
         * TimeWait the close is complete: the wait's timer runs on, nothing is counted, and the connection joins the
         * back of the list of waits now, at its release, which frees its slot at the wait's end, as one released
         * before its close was complete joins it when it enters the wait (`enter_wait`).
         */
        void hand_over(ControlBlock& block) noexcept {
            const bool waiting = block.state == State::TimeWait;
            if (!waiting) {
                disarm_life(block);
            }
            block.owned  = false;
            block.events = {};
            events_.remove(block);
            block.prepared.reset();
            // Where this departs from Linux: `__tcp_close` frees only `sk_receive_queue`, the in-order data
            // (tcp.c:3168-3176), and its orphan keeps its out-of-order queue, and with it its SACK blocks, until it
            // becomes a timewait sock. Here what is held above a gap goes back too, since a released connection holds
            // no packet of the receive pool, as the TCP page's note "Where the brick departs from the RFCs and from
            // Linux" lists. On the wire: no SACK block is reported after the release, and with nothing held there is
            // no end of the highest range held, so a RST there is challenged like any other inside the window.
            return_chain(block);
            block.sack.drop();
            if (waiting) {
                waits_.push_back(block);
                return;
            }
            ++context_.counters.connections_released;
            if (block.finish_pending) {
                maybe_finish(block);  // the ACK was already pending when the owner released the connection
            } else if (block.state == State::FinWait2) {
                arm_fin_wait2(block);
            }
        }

        /// A connection nobody owns ends: a half-open one counted in `handshakes_failed`, a released one in `released`;
        /// its slot is freed. False, and nothing done, for an owned connection.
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
        using WaitList  = ConnectionList<ControlBlock, &ControlBlock::wait_link>;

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

        /// Numbers the connection's SYN from its flow's ISN at the context's stamp, or from `isn` when one is given,
        /// and starts its sender from scratch: RFC 6582's `recover` just below the ISN, no round-trip sample, the
        /// initial RTO and no retry; makes the timestamps and SACK-permitted offers, the timestamps with the flow's
        /// offset in either case. The caller bound the endpoints.
        void open(ControlBlock& block, const std::optional<Sequence> isn = std::nullopt) noexcept {
            const IsnGenerator::Numbers numbers = isn_.numbers(block.local, block.remote, context_.now, isn);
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

        /// The third timer as keepalive's, `after` from the context's stamp: at Established and at its own expiry,
        /// never per segment.
        void arm_keepalive(ControlBlock& block, const core::Duration after) noexcept {
            block.life_kind = LifeTimerKind::Keepalive;
            wheel_.arm(block.life_timer, context_.now + after);
        }

        /**
         * Keepalive's timer ran out (RFC 1122 4.2.3.6, as Linux's `tcp_keepalive_timer` does it): `Keepalive::expire`
         * says what to do, and every outcome but the end arms the timer again. It runs on a connection its owner holds,
         * from Established until TimeWait, Closed or `release()`, each of which stops or replaces it; with our FIN
         * unacknowledged the queue is never empty, so in effect it probes in Established, CloseWait and FinWait2. A
         * probe, and the wait after it, is `probe_keepalive`'s. The end: abort's RST, the connection counted as timed
         * out, by keepalive, Closed, and `TimedOut` raised, as Linux sends `tcp_send_active_reset` and reports
         * ETIMEDOUT (`tcp_write_err`).
         */
        void keepalive_expired(ControlBlock& block) noexcept {
            assert(block.owned && block.state != State::TimeWait && block.state != State::Closed &&
                   "keepalive runs on an owned connection from Established until TimeWait or Closed");
            const TcpConfig& config        = context_.config;
            const Keepalive::Expiry expiry = block.keepalive.expire(context_.now,
                                                                    !block.queue.empty(),
                                                                    config.keepalive_idle,
                                                                    config.keepalive_interval,
                                                                    config.keepalive_probes,
                                                                    config.user_timeout);
            switch (expiry.step) {
                case Keepalive::Step::Wait:
                    arm_keepalive(block, expiry.after);
                    return;
                case Keepalive::Step::Probe:
                    probe_keepalive(block, expiry.after);
                    return;
                case Keepalive::Step::GiveUp:
                    std::ignore = transmitter_.send_reset(block);
                    ++context_.counters.connections_timed_out;
                    ++context_.counters.connections_keepalive_timed_out;
                    set_closed(block);
                    raise(block, stream::Event::TimedOut);
                    return;
            }
        }

        /**
         * A keepalive probe (`Transmitter::send_keepalive`), and the timer armed by what became of it. One that left,
         * counted in `keepalive_probes_sent`, and one that found no next hop, which is not, are both unanswered until a
         * segment is heard (`Keepalive::probed`), and the next expiry is `interval` away. Linux counts both: a probe
         * handed to an unresolved neighbour is queued there and counted (`tcp_keepalive_timer`, `tcp_write_wakeup`
         * returning 0), so a next hop that stopped answering ARP ends the connection after `keepalive_probes`, as here.
         * A probe the pool or the device refused is not counted, and is tried again after the smaller of
         * `Keepalive::refused_retry`, Linux's TCP_RESOURCE_PROBE_INTERVAL, and `interval`, which Linux's socket option
         * sets in whole seconds and so never below it. Linux does that only for a refusal by its local queue
         * (`tcp_write_wakeup` above 0), and counts a probe it could not allocate as sent (`tcp_write_wakeup` returning
         * -1, tcp_timer.c:843-851); where this departs from Linux, one the pool could not supply is not counted. So
         * while every probe is refused by the pool or the device, keepalive does not end the connection.
         */
        void probe_keepalive(ControlBlock& block, const core::Duration interval) noexcept {
            switch (transmitter_.send_keepalive(block)) {
                case KeepaliveProbe::Left:
                case KeepaliveProbe::Unresolved:
                    block.keepalive.probed(context_.now);
                    arm_keepalive(block, interval);
                    return;
                case KeepaliveProbe::Refused:
                    arm_keepalive(block, std::min(Keepalive::refused_retry, interval));
                    return;
            }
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
        /// Released connections in TimeWait, in the order each became a released wait, the wait that has been the
        /// stack's longest at the front (`take_slot`).
        WaitList waits_   = {};
        IsnGenerator isn_;
    };

}  // namespace aloe::tcp::detail
