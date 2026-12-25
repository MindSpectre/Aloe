#pragma once

#include <algorithm>
#include <aloe/core>
#include <aloe/loop>
#include <cassert>
#include <cstdint>
#include <utility>

namespace aloe::tcp::detail {

    /// One intrusive node for all send deadlines. An RTO can move while a different
    /// deadline is armed. The transmitter decides which work is due and owns retries.
    template <typename Node>
    class SendTimer {
    public:
        enum class Kind : std::uint8_t {
            None,
            Retransmit,  ///< The retransmission timeout.
            ArpPoll,     ///< The queue head needs a next hop.
            TxRetry,     ///< The queue head needs a packet, loan return or TX space.
            Probe,       ///< The peer's window is closed with nothing in flight.
            Reorder,     ///< RACK has entries waiting for detection.
            TailProbe,   ///< The tail of the flight may be lost.
        };

        template <typename Owner>
        SendTimer(const loop::Timer::Function fire, Owner& owner) noexcept
            : node_{fire, owner} {
        }

        [[nodiscard]] Kind kind() const noexcept {
            return kind_;
        }

        [[nodiscard]] bool awaiting_send() const noexcept {
            return kind_ == Kind::TxRetry || kind_ == Kind::ArpPoll;
        }

        [[nodiscard]] bool probing() const noexcept {
            return kind_ == Kind::Probe;
        }

        [[nodiscard]] bool reordering() const noexcept {
            return kind_ == Kind::Reorder;
        }

        [[nodiscard]] core::TimePoint rto_at() const noexcept {
            return rto_at_;
        }

        /// An advancing ACK can record a new deadline before it selects the next timer.
        [[nodiscard]] bool rto_armed() const noexcept {
            return kind_ == Kind::Retransmit && node_.armed() && node_.deadline == rto_at_;
        }

        void record_rto(const core::TimePoint deadline) noexcept {
            rto_at_ = deadline;
        }

        void arm_rto(loop::TimerWheel& wheel) noexcept {
            arm(wheel, Kind::Retransmit, rto_at_);
        }

        void arm_reorder(loop::TimerWheel& wheel, const core::TimePoint deadline) noexcept {
            arm(wheel, Kind::Reorder, std::min(deadline, rto_at_));
        }

        /// A probe due exactly at the RTO still gets its chance to send.
        void arm_tail_probe(loop::TimerWheel& wheel, const core::TimePoint deadline) noexcept {
            arm(wheel, Kind::TailProbe, std::min(deadline, rto_at_));
        }

        void arm_probe(loop::TimerWheel& wheel, const core::TimePoint deadline) noexcept {
            arm(wheel, Kind::Probe, deadline);
        }

        void arm_tx_retry(loop::TimerWheel& wheel, const core::TimePoint deadline) noexcept {
            arm(wheel, Kind::TxRetry, deadline);
        }

        void arm_arp_poll(loop::TimerWheel& wheel, const core::TimePoint deadline) noexcept {
            arm(wheel, Kind::ArpPoll, deadline);
        }

        void cancel(loop::TimerWheel& wheel) noexcept {
            wheel.cancel(node_);
            kind_ = Kind::None;
        }

        /// The wheel unlinked the node before calling back. Consume its kind before
        /// the handler can arm the same node again, retaining the recorded RTO.
        [[nodiscard]] Kind take_expiry() noexcept {
            assert(!node_.armed() && kind_ != Kind::None);
            return std::exchange(kind_, Kind::None);
        }

        /// Recycle an unarmed slot without replacing its node or callback.
        void reset() noexcept {
            assert(!node_.armed() && kind_ == Kind::None);
            rto_at_ = {};
        }

    private:
        void arm(loop::TimerWheel& wheel, const Kind kind, const core::TimePoint deadline) noexcept {
            kind_ = kind;
            wheel.arm(node_, deadline);
        }

        Node node_;
        Kind kind_ = Kind::None;
        core::TimePoint rto_at_{};
    };

}  // namespace aloe::tcp::detail
