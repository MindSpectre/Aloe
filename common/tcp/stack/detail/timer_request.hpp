#pragma once

#include <aloe/core>
#include <cassert>
#include <cstdint>

namespace aloe::tcp::detail {

    /// The last scheduling step after an ACK or a reordering expiry. The transmitter
    /// applies it after resends, window probes and any FIN that the window let out.
    class TimerRequest {
    public:
        enum class Action : std::uint8_t {
            Preserve,    ///< Leave the timer as it stands, including a short RTO for reneging.
            Reschedule,  ///< Choose between the tail probe and the recorded RTO.
            Reorder,     ///< RACK has a positive wait for entries still in flight.
        };

        [[nodiscard]] static constexpr TimerRequest preserve() noexcept {
            return {Action::Preserve, core::Duration::zero()};
        }

        [[nodiscard]] static constexpr TimerRequest reschedule() noexcept {
            return {Action::Reschedule, core::Duration::zero()};
        }

        [[nodiscard]] static constexpr TimerRequest reorder_after(const core::Duration delay) noexcept {
            assert(delay > core::Duration::zero());
            return {Action::Reorder, delay};
        }

        [[nodiscard]] constexpr Action action() const noexcept {
            return action_;
        }

        [[nodiscard]] constexpr core::Duration delay() const noexcept {
            assert(action_ == Action::Reorder);
            return delay_;
        }

    private:
        constexpr TimerRequest(const Action action, const core::Duration delay) noexcept
            : action_{action},
              delay_{delay} {
        }

        Action action_;
        core::Duration delay_;
    };

}  // namespace aloe::tcp::detail
