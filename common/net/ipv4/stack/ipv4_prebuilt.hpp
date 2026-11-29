#pragma once

#include <aloe/core>
#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>

namespace aloe::net {

    /// What tells the age of a template a brick with `StaticNeighbours` built: nothing, since its table never changes
    /// and such a template never goes stale.
    struct StaticValidity {
        friend constexpr bool operator==(const StaticValidity&, const StaticValidity&) noexcept = default;
    };

    /// What tells the age of a template a brick with `LearnedNeighbours` built over a learned next hop.
    struct LearnedValidity {
        core::TimePoint valid_until{};  ///< Build again at or after this stamp: the entry wants a refresh.
        std::uint64_t generation = 0;   ///< The brick's generation when built; build again when it moved.

        friend constexpr bool operator==(const LearnedValidity&, const LearnedValidity&) noexcept = default;
    };

    /**
     * @brief The link and network headers of a frame to one destination, built once and patched per datagram by
     * `Ipv4::send_frame`, with what tells their age.
     *
     * `ValidityT` is what the brick that built it reads in `Ipv4::stale`; the template keeps it, and reads it only when
     * its defaulted `==` compares two templates. An empty `ValidityT` takes no room: the template is then its headers
     * alone.
     */
    template <typename ValidityT>
    struct Ipv4Prebuilt {
        static constexpr std::size_t size = wire::EthernetHeader::size + wire::Ipv4Header::size;  // 34

        std::array<std::byte, size> headers{};  ///< Ethernet then IPv4; total length, identification and checksum zero.
        [[no_unique_address]] ValidityT validity{};  ///< When to build again, as the brick that built it tells.

        friend constexpr bool operator==(const Ipv4Prebuilt&, const Ipv4Prebuilt&) noexcept = default;
    };

}  // namespace aloe::net
