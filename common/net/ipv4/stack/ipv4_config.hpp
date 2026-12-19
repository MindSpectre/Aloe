#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/wire>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include <arp_resolution.hpp>

namespace aloe::net {

    /// The build default for IPv4 collection. A caller can override it for an individual brick.
#if defined(ALOE_IGNORE_ICMP_ERRORS)
    inline constexpr bool collect_icmp_errors_by_default = false;
#else
    inline constexpr bool collect_icmp_errors_by_default = true;
#endif

    /// What every brick is built with, whichever neighbours it has: the address, the route and the limits.
    struct Ipv4Config {
        wire::Ipv4Address address{};
        std::uint8_t prefix                      = 24;
        /// Absent: an off-subnet destination is NoRoute. A brick with `StaticNeighbours` must hold it in its entries.
        std::optional<wire::Ipv4Address> gateway = std::nullopt;
        std::uint8_t ttl                         = 64;
        std::size_t burst_capacity               = 64;  ///< The most packets one `process` takes; ethdev's burst.
    };

    /// The neighbours of a brick with `StaticNeighbours`: known from the configuration, and from nothing else.
    struct StaticNeighboursConfig {
        std::vector<ArpResolution> entries{};  ///< Used without any ARP frame, and never changed by anything.
    };

    /// The learned table of a brick with `LearnedNeighbours`: its size and aging, and what it reports.
    struct LearnedNeighboursConfig {
        std::size_t capacity            = 256;  ///< The learned entries held at most: positive, at most 2^30.
        core::Duration reachable        = std::chrono::seconds{60};
        core::Duration expire           = std::chrono::seconds{120};
        core::Duration request_interval = std::chrono::seconds{1};
        /// Report replies to us and gratuitous requests from hosts on our subnet in `resolved()` even for
        /// addresses absent from this brick's table. Only a sibling that holds the entry can use the forward.
        bool report_unsolicited_replies = false;
    };

    struct SendRequest {
        wire::Ipv4Address destination{};
        wire::Ipv4Protocol protocol = wire::Ipv4Protocol::Udp;
        device::L4Checksum checksum = device::L4Checksum::None;  ///< Fill the L4 checksum field the caller left zero.
    };

    enum class SendError : std::uint8_t {
        NoRoute,     ///< Off the subnet with no gateway, or a next hop `StaticNeighbours` has no entry for.
        Unresolved,  ///< The next hop's MAC is unknown: a request is on its way, or the learned table is full; retry.
        Oversized,   ///< The segment does not fit the MTU.
        Refused,     ///< The ring and the device are both full.
    };

}  // namespace aloe::net
