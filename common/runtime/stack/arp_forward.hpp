#pragma once

#include <aloe/wire>
#include <cstddef>
#include <span>

#include <shard_context.hpp>

namespace aloe::runtime::detail {

    /// What one forwarding pass could not deliver.
    struct ForwardOutcome {
        std::size_t dropped  = 0;  ///< The sibling had no free slot.
        std::size_t rejected = 0;  ///< The sibling had already closed admission.
    };

    /// Tries each sibling once and counts the full and closed destinations.
    [[nodiscard]] inline ForwardOutcome forward_resolution(const std::span<ShardContext* const> siblings,
                                                           const wire::Ipv4Address address,
                                                           const wire::MacAddress mac) noexcept {
        ForwardOutcome outcome{};
        for (ShardContext* sibling : siblings) {
            switch (sibling->post_arp(address, mac)) {
                case ShardContext::ArpPostResult::Accepted:
                    break;
                case ShardContext::ArpPostResult::Full:
                    ++outcome.dropped;
                    break;
                case ShardContext::ArpPostResult::Closed:
                    ++outcome.rejected;
                    break;
            }
        }
        return outcome;
    }

}  // namespace aloe::runtime::detail
