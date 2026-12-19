#pragma once

#include <algorithm>
#include <aloe/wire>
#include <cstdint>

namespace aloe::tcp {

    /// Use the configured IP payload limit for the lifetime of the stack. A reported path MTU
    /// is diagnostic only. It never changes the MSS or splits packets in the retransmission queue.
    struct FixedMtu {
        /// The MSS option on the SYN and SYN-ACK excludes the fixed TCP header.
        [[nodiscard]] static constexpr std::uint16_t advertised_mss(const std::uint16_t max_l4_size) noexcept {
            return max_l4_size > wire::TcpHeader::size ? static_cast<std::uint16_t>(max_l4_size - wire::TcpHeader::size)
                                                       : std::uint16_t{0};
        }

        /// Data follows both endpoints' limits, with room for the negotiated timestamp option.
        [[nodiscard]] static constexpr std::uint16_t
        payload_mss(const std::uint16_t local, const std::uint16_t peer, const bool timestamps) noexcept {
            const std::uint16_t negotiated = std::min(local, peer);
            const std::uint16_t options =
                timestamps ? static_cast<std::uint16_t>(wire::TcpOptions::timestamps_size) : std::uint16_t{0};
            return static_cast<std::uint16_t>(negotiated - std::min(negotiated, options));
        }
    };

}  // namespace aloe::tcp
