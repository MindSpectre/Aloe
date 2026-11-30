#pragma once

#include <aloe/tcp>
#include <string_view>

namespace aloe::scenario {

    /// The state's name as `tcp::State` spells it: `Established`, `FinWait1`.
    [[nodiscard]] std::string_view state_name(tcp::State state) noexcept;

    /// Loss recovery's state as `tcp::RecoveryState` spells it: `Open`, `Recovery` or `Loss`.
    [[nodiscard]] std::string_view recovery_name(tcp::RecoveryState state) noexcept;

}  // namespace aloe::scenario
