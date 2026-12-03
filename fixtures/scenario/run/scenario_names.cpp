#include "scenario_names.hpp"

#include <aloe/tcp>
#include <string_view>
#include <utility>

namespace aloe::scenario {

    std::string_view state_name(const tcp::State state) noexcept {
        switch (state) {
            case tcp::State::Closed:
                return "Closed";
            case tcp::State::SynSent:
                return "SynSent";
            case tcp::State::SynReceived:
                return "SynReceived";
            case tcp::State::Established:
                return "Established";
            case tcp::State::FinWait1:
                return "FinWait1";
            case tcp::State::FinWait2:
                return "FinWait2";
            case tcp::State::CloseWait:
                return "CloseWait";
            case tcp::State::Closing:
                return "Closing";
            case tcp::State::LastAck:
                return "LastAck";
            case tcp::State::TimeWait:
                return "TimeWait";
        }
        std::unreachable();
    }

    std::string_view recovery_name(const tcp::RecoveryState state) noexcept {
        switch (state) {
            case tcp::RecoveryState::Open:
                return "Open";
            case tcp::RecoveryState::Recovery:
                return "Recovery";
            case tcp::RecoveryState::Loss:
                return "Loss";
        }
        std::unreachable();
    }

}  // namespace aloe::scenario
