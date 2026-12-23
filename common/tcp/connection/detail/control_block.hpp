#pragma once

#include <aloe/core>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/stream>
#include <aloe/wire>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

#include <detail/ack_policy.hpp>
#include <detail/answer_limiter.hpp>
#include <detail/connection_list.hpp>
#include <detail/frame_template.hpp>
#include <detail/keepalive.hpp>
#include <detail/loss_recovery.hpp>
#include <detail/rack.hpp>
#include <detail/reassembly_queue.hpp>
#include <detail/receive_queue.hpp>
#include <detail/receive_window.hpp>
#include <detail/retransmission_queue.hpp>
#include <detail/rtt_estimator.hpp>
#include <detail/sack_blocks.hpp>
#include <detail/send_sequence.hpp>
#include <detail/tail_probe.hpp>
#include <detail/tcp_timestamps.hpp>
#include <detail/window_use.hpp>
#include <detail/zero_window_probe.hpp>
#include <flow_table.hpp>
#include <tcp_config.hpp>
#include <tcp_fwd.hpp>

namespace aloe::tcp::detail {

    /// What the connection's timer for its sends, `timer`, does when it fires.
    enum class TimerKind : std::uint8_t {
        None,        ///< Not armed.
        Retransmit,  ///< The RTO: what is out is marked lost and the head of the retransmission queue goes again.
        ArpPoll,     ///< The queue head awaits a next hop on a brick that learns neighbours.
        TxRetry,     ///< The queue head awaits a packet, loan return or TX ring space.
        Probe,       ///< The peer's window is zero and nothing is in flight: a zero-window probe goes.
        Reorder,     ///< RACK left entries waiting: detection runs again, and what it marks is resent (RFC 8985).
        TailProbe,   ///< The tail of what is out may be lost: the last segment sent goes again (RFC 8985 7.3).
    };

    /// What the connection's third timer, `life_timer`, is armed for; one use at a time.
    enum class LifeTimerKind : std::uint8_t {
        None,       ///< Not armed.
        Keepalive,  ///< An owned connection past the handshake, with keepalive on.
        FinWait2,   ///< A released connection waits for the peer's FIN.
        FinalAck,   ///< A released connection waits only for TX to accept its final ACK.
        TimeWait,   ///< The wait after a close this side began.
    };

    /**
     * @brief One connection's state, RFC 9293's transmission control block: the identity, the events and the
     * list links, the protocol's parts one per concern, and the three wheel timers: the connection's timer, the
     * delayed ACK's and the life timer, which the Lifecycle arms.
     *
     * Plain single-thread memory that the stack's three parts read and write on the shard's thread; nothing in it
     * is shared across threads. `tcp::Connection` is the public handle over one block; the stack owns the blocks in
     * a deque, one per slot, and maps a block back to its handle through `index`.
     */
    template <typename StackT>
    struct ControlBlock {
        using Ip     = typename StackT::Ip;
        using Packet = Ip::Packet;

        /// An open preparation: the packet the application writes into and the bytes it may commit.
        struct Preparation {
            Packet packet{};
            std::size_t size = 0;
        };

        /// The wheel's node, carrying the way back to its block.
        struct TimerNode : loop::Timer {
            TimerNode(const Function callback, ControlBlock& owner) noexcept
                : Timer{callback},
                  block{owner} {
            }

            ControlBlock& block;
        };

        /// `fire`, `fire_ack` and `fire_life` are the stack's trampolines for the three timers; `slot` the block's
        /// index in the stack's deque; `stack_mss` the stack's.
        ControlBlock(StackT& owner,
                     const loop::Timer::Function fire,
                     const loop::Timer::Function fire_ack,
                     const loop::Timer::Function fire_life,
                     const std::uint32_t slot,
                     const std::uint16_t stack_mss) noexcept
            : stack{owner},
              index{slot},
              local_mss{stack_mss},
              timer{fire, *this},
              ack_timer{fire_ack, *this},
              life_timer{fire_life, *this} {
        }

        ControlBlock(const ControlBlock&)            = delete;
        ControlBlock& operator=(const ControlBlock&) = delete;
        ControlBlock(ControlBlock&&)                 = delete;
        ControlBlock& operator=(ControlBlock&&)      = delete;
        ~ControlBlock()                              = default;

        /// The payload a segment carries: the smaller of the peer's MSS option and ours, less the timestamp option
        /// once the connection sends it. The SYN's MSS option keeps the full value.
        [[nodiscard]] std::uint16_t payload_mss() const noexcept {
            return StackT::MtuPolicy::payload_mss(local_mss, send.peer_mss, timestamps_negotiated());
        }
        /// RFC 7323 timestamps were negotiated: both ends offered them in the handshake and the config allows them.
        [[nodiscard]] bool timestamps_negotiated() const noexcept {
            return timestamps.enabled() && state != State::SynSent;
        }
        /// Packets the connection holds, on both chains: in order and above a gap. Both count against
        /// `receive_segments`.
        [[nodiscard]] std::uint32_t held_segments() const noexcept {
            return receive.segments() + reassembly.segments();
        }
        /// The peer's window is zero with nothing in flight: the timer sends zero-window probes until it opens.
        [[nodiscard]] bool probing() const noexcept {
            return timer_kind == TimerKind::Probe;
        }
        /// A first control send or one RTO resend of the current head is pending.
        [[nodiscard]] bool awaiting_send() const noexcept {
            return timer_kind == TimerKind::TxRetry || timer_kind == TimerKind::ArpPoll;
        }
        /// RACK's reordering window as the connection stands (`Rack::window`): in recovery or the loss state or not,
        /// the segments reported received, and the smoothed round trip.
        [[nodiscard]] core::Duration reordering_window() const noexcept {
            return rack.window(recovery.state() != RecoveryState::Open, queue.reported_segments(), rtt.srtt());
        }

        /// Back to the state of a fresh slot; the stack, the index, the MSS and the timers' trampolines stay. The stack
        /// cancels the three timers, unlinks the block from its lists, returns the held packets and drops the queue
        /// first.
        void clear() noexcept {
            assert(!timer.armed() && !ack_timer.armed() && !life_timer.armed());
            assert(!event_link.linked && !ack_link.linked && !retry_link.linked && !deferred_link.linked &&
                   !wait_link.linked);
            assert(receive.segments() == 0 && !reassembly.holds() && queue.empty() &&
                   "the stack returns the packets first");
            state          = State::Closed;
            taken          = false;
            owned          = false;
            indexed        = false;
            local          = {};
            remote         = {};
            key            = {};
            base_hash      = 0;
            frame          = {};
            events         = {};
            finish_pending = false;
            if constexpr (StackT::handles_icmp_errors) {
                icmp_error.reset();
            }
            receive          = {};
            window           = {};
            reassembly       = {};
            ack_policy       = {};
            send             = {};
            prepared         = std::nullopt;
            queue            = {};
            recovery         = {};
            rtt              = {};
            rack             = {};
            probe_state      = {};
            probe            = {};
            timestamps       = {};
            keepalive        = {};
            window_use       = {};
            sack             = {};
            answers          = {};
            timer_kind       = TimerKind::None;
            rto_at           = {};
            retransmit_count = 0;
            send_wait        = {};
            life_kind        = LifeTimerKind::None;
        }

        /// Read the connection at ACK entry. A timer or a deferred send can change
        /// these conditions between packets.
        [[nodiscard]] bool has_ack_blockers() const noexcept {
            if (send.wnd == 0) {
                return true;
            }
            // Recovery can be open while an undo or a tail probe still needs an ACK.
            if (recovery.state() != RecoveryState::Open || recovery.undo_open() || probe_state.verdict_open() ||
                probe_state.pending()) {
                return true;
            }
            // Detection and scoreboard marks require the full resend pass.
            if (rack.advanced() || queue.reported_segments() != 0 || queue.lost_bytes() != 0) {
                return true;
            }
            return send.fin_queued || awaiting_send() || probing();
        }

        // Identity and ownership.
        StackT& stack;
        std::uint32_t index     = 0;
        std::uint16_t local_mss = 0;  ///< The stack's MSS: `max_l4_size() - 20`.
        State state             = State::Closed;
        bool taken              = false;  ///< The slot is a connection's, from the open that took it to `free_slot`.
        /// An application holds it: after Accepted, or from connect, until `release()`, which during the close hands
        /// the connection to the stack with this false again.
        bool owned              = false;
        bool indexed            = false;  ///< Its key is in the flow table: from the open until Closed.
        Endpoint local{};
        Endpoint remote{};
        FlowKey key{};
        std::uint32_t base_hash = 0;
        FrameTemplate<Ip> frame{};  ///< The link and network headers of every segment to the peer.

        // Events and the stack's lists; being on the ACK list is having an ordinary ACK wait for flush.
        stream::Events events{};
        Link<ControlBlock> event_link{};
        Link<ControlBlock> ack_link{};
        Link<ControlBlock> retry_link{};
        Link<ControlBlock> deferred_link{};  ///< A resend of one of its entries waits for its packet, for the flush.
        bool finish_pending = false;  ///< Both FINs are in and ours is acknowledged. Only the final ACK can remain.

        // The protocol's state, one part per concern.
        ReceiveQueue<Packet> receive{};
        ReceiveWindow window{};
        ReassemblyQueue<Packet> reassembly{};
        AckPolicy ack_policy{};
        SendSequence send{};
        std::optional<Preparation> prepared{};
        RetransmissionQueue<Packet, StackT::handles_icmp_errors> queue{};
        LossRecovery<typename StackT::Policy> recovery{};
        RttEstimator rtt{};
        Rack rack{};  ///< RACK's state: every ACK that reports or acknowledges something writes it (SACK in use).
        TailProbe probe_state{};  ///< The tail probe's flight and its open verdict (SACK in use); `probe` is the
                                  ///< zero-window probe's.
        ZeroWindowProbe probe{};
        Timestamps timestamps{};
        /// Keepalive's stamp and count, beside the timestamps, which the same step of the receive path writes: every
        /// segment that passes the ACK's checks stores its stamp here, whether keepalive is on or off.
        Keepalive keepalive{};
        // Behind the parts an in-order ACK touches.
        WindowUse window_use{};  ///< Written by each send of new data, read once by an ACK of new data.
        // Behind the parts an in-order segment touches.
        SackBlocks sack{};
        AnswerLimiter answers{};  ///< Read and written only by the answers to an unacceptable segment.

        // One wheel timer for the network and local waits.
        TimerNode timer;
        TimerKind timer_kind = TimerKind::None;  ///< What `timer` does when it fires.
        core::TimePoint rto_at{};                ///< The moment the RTO would fire, set wherever it is armed.
        /// Submitted RTO retries since the last ACK of new data. A released connection counts probe expiries too.
        std::uint8_t retransmit_count = 0;
        /// Local budgets follow the same head across ARP and TX waits. Only a TX stall starts the deadline.
        struct SendWait {
            core::TimePoint tx_deadline = core::TimePoint::max();
            std::uint16_t arp_polls     = 0;
            bool window_probe           = false;  ///< This RTO expired at an owned connection's closed window.
        };
        SendWait send_wait{};
        /// The delayed ACK's wheel timer: armed only while an ACK of in-order data waits for `delayed_ack`.
        TimerNode ack_timer;
        /// The third wheel timer, the Lifecycle's: armed for one use at a time, which `life_kind` names.
        TimerNode life_timer;
        LifeTimerKind life_kind = LifeTimerKind::None;  ///< What `life_timer` is armed for.
        /// On the Lifecycle's list of released connections in TimeWait, in the order they joined; at the cold end, with
        /// the third timer, since no segment of a live connection reads it.
        Link<ControlBlock> wait_link{};
        struct NoReport {};
        [[no_unique_address]] std::conditional_t<StackT::handles_icmp_errors, std::optional<net::Ipv4Error>, NoReport>
            icmp_error{};
    };

}  // namespace aloe::tcp::detail
