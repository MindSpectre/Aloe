#pragma once
#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>
namespace aloe::net {
    /// Value copied from a validated ICMP quote. The reporter is the outer source address.
    struct Ipv4Error {
        wire::IcmpType type = wire::IcmpType::DestinationUnreachable;
        std::uint8_t code   = 0;
        std::uint16_t mtu   = 0;
        wire::Ipv4Address reporter{};
        wire::Ipv4Address destination{};
        wire::Ipv4Protocol protocol  = wire::Ipv4Protocol::Tcp;
        std::uint16_t identification = 0;  ///< IPv4 identification of the original datagram.
        std::uint16_t total_length   = 0;  ///< Original datagram length, including its IP header.
        std::array<std::byte, 8> prefix{};
        friend constexpr bool operator==(const Ipv4Error&, const Ipv4Error&) noexcept = default;
    };
}  // namespace aloe::net
