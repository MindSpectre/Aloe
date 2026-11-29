#pragma once

#include <vector>

#include <arp_cache.hpp>
#include <arp_resolution.hpp>
#include <ipv4_config.hpp>

namespace aloe::net::detail {

    /// What `Arp` is built from: the cache's configuration, the static entries and the reporting switch, filled from a
    /// neighbour policy's configuration by `arp_settings`.
    struct ArpSettings {
        ArpCacheConfig cache{};
        std::vector<ArpResolution> entries{};
        bool report_unsolicited_replies = false;
    };

    /// A static brick's: learning off, the entries as configured, nothing reported.
    [[nodiscard]] inline ArpSettings arp_settings(const StaticNeighboursConfig& config) {
        return {.cache = ArpCacheConfig{.learning = false}, .entries = config.entries};
    }

    /// A learning brick's: learning on with the table's size and aging, no static entry, and the reporting switch.
    [[nodiscard]] inline ArpSettings arp_settings(const LearnedNeighboursConfig& config) {
        return {
            .cache                      = ArpCacheConfig{.capacity         = config.capacity,
                                                         .reachable        = config.reachable,
                                                         .expire           = config.expire,
                                                         .request_interval = config.request_interval,
                                                         .learning         = true},
            .entries                    = {},
            .report_unsolicited_replies = config.report_unsolicited_replies
        };
    }

}  // namespace aloe::net::detail
