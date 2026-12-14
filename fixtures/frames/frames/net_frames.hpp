#pragma once

#include <algorithm>
#include <aloe/device>
#include <aloe/wire>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <frames.hpp>

/**
 * Builders for the ARP and ICMP frames the net tests exchange with the brick, over the module's own
 * writers, and a parser for what the brick transmits.
 */
namespace aloe::frames {

    inline constexpr std::uint16_t ethertype_arp = 0x0806;

    [[nodiscard]] inline wire::ArpPacket arp_request(const wire::MacAddress sender_mac,
                                                     const wire::Ipv4Address sender_ip,
                                                     const wire::Ipv4Address target_ip) {
        return {.operation  = wire::ArpOperation::Request,
                .sender_mac = sender_mac,
                .sender_ip  = sender_ip,
                .target_mac = {},
                .target_ip  = target_ip};
    }

    [[nodiscard]] inline wire::ArpPacket arp_reply(const wire::MacAddress sender_mac,
                                                   const wire::Ipv4Address sender_ip,
                                                   const wire::MacAddress target_mac,
                                                   const wire::Ipv4Address target_ip) {
        return {.operation  = wire::ArpOperation::Reply,
                .sender_mac = sender_mac,
                .sender_ip  = sender_ip,
                .target_mac = target_mac,
                .target_ip  = target_ip};
    }

    /// An ARP frame to `destination_mac` from the packet's sender, padded to the 60-byte minimum as a card pads it.
    [[nodiscard]] inline std::vector<std::byte> arp_frame(const wire::ArpPacket& arp,
                                                          const wire::MacAddress destination_mac) {
        std::vector<std::byte> payload(60 - wire::EthernetHeader::size);
        arp.write(payload);
        return ethernet_frame(destination_mac, arp.sender_mac, ethertype_arp, payload);
    }

    struct IcmpErrorSpec {
        wire::MacAddress destination_mac{};
        wire::MacAddress source_mac{};
        wire::Ipv4Address source{};
        wire::Ipv4Address destination{};
        wire::IcmpType type = wire::IcmpType::DestinationUnreachable;
        std::uint8_t code   = 0;
        std::uint16_t mtu   = 0;
        bool bad_checksum   = false;
    };

    /// Quote the original IP header and up to eight transport bytes, omitting Ethernet.
    [[nodiscard]] inline std::vector<std::byte> icmp_error_frame(const IcmpErrorSpec& spec,
                                                                 const std::span<const std::byte> quoted_frame) {
        const auto ip         = quoted_frame.subspan(std::min(quoted_frame.size(), wire::EthernetHeader::size));
        const std::size_t ihl = ip.empty() ? 0 : (std::to_integer<unsigned>(ip[0]) & 15U) * 4U;
        const auto quote      = ip.first(std::min(ip.size(), ihl + 8U));
        std::vector<std::byte> message(wire::IcmpHeader::size + quote.size());
        wire::IcmpHeader{.type = spec.type, .code = spec.code, .rest = spec.mtu}.write(message);
        std::ranges::copy(quote, std::span{message}.subspan(wire::IcmpHeader::size).begin());
        const auto checksum = wire::internet_checksum(message);
        wire::store_be16(std::span{message}.subspan(wire::IcmpHeader::checksum_offset, 2),
                         static_cast<std::uint16_t>(checksum ^ (spec.bad_checksum ? 1U : 0U)));
        return ipv4_frame({.destination_mac = spec.destination_mac,
                           .source_mac      = spec.source_mac,
                           .source          = spec.source,
                           .destination     = spec.destination,
                           .protocol        = wire::Ipv4Protocol::Icmp},
                          message);
    }

    struct EchoSpec {
        wire::MacAddress destination_mac{};
        wire::MacAddress source_mac{};
        wire::Ipv4Address source{};
        wire::Ipv4Address destination{};
        std::uint16_t identifier = 0x1234;
        std::uint16_t sequence   = 1;
        wire::IcmpType type      = wire::IcmpType::EchoRequest;
        std::uint8_t ttl         = 64;
        bool bad_icmp_checksum   = false;
        bool ipv4_checksum       = true;  ///< False leaves the IPv4 checksum field zero.
    };

    /// An ICMP echo over IPv4 over Ethernet, with `payload` after the 8-byte ICMP header.
    [[nodiscard]] inline std::vector<std::byte> icmp_echo_frame(const EchoSpec& spec,
                                                                const std::span<const std::byte> payload) {
        std::vector<std::byte> ip(wire::Ipv4Header::size + wire::IcmpHeader::size + payload.size());
        const std::span<std::byte> message = std::span<std::byte>{ip}.subspan(wire::Ipv4Header::size);
        wire::IcmpHeader{.type     = spec.type,
                         .code     = 0,
                         .checksum = 0,
                         .rest     = (static_cast<std::uint32_t>(spec.identifier) << 16U) | spec.sequence}
            .write(message);
        std::ranges::copy(payload, message.begin() + static_cast<std::ptrdiff_t>(wire::IcmpHeader::size));
        std::uint16_t checksum = wire::internet_checksum(message);
        if (spec.bad_icmp_checksum) {
            checksum = static_cast<std::uint16_t>(checksum ^ 0x0001U);
        }
        wire::store_be16(message.subspan(wire::IcmpHeader::checksum_offset, 2), checksum);

        const std::span<std::byte> header = std::span<std::byte>{ip}.first(wire::Ipv4Header::size);
        wire::Ipv4Header{.total_length   = static_cast<std::uint16_t>(ip.size()),
                         .identification = 0x0102,
                         .ttl            = spec.ttl,
                         .protocol       = wire::Ipv4Protocol::Icmp,
                         .source         = spec.source,
                         .destination    = spec.destination}
            .write(header);
        if (spec.ipv4_checksum) {
            wire::store_be16(header.subspan(wire::ipv4_checksum_offset, 2), wire::ipv4_header_checksum(header));
        }
        return ethernet_frame(spec.destination_mac, spec.source_mac, ethertype_ipv4, ip);
    }

    /// What the brick transmitted, taken apart for assertions.
    struct ParsedFrame {
        wire::EthernetHeader ethernet{};
        std::optional<wire::ArpPacket> arp;
        std::optional<wire::Ipv4Header> ipv4;
        std::optional<wire::IcmpHeader> icmp;
        std::optional<wire::TcpHeader> tcp;
        std::vector<std::byte> ipv4_header;  ///< The header bytes, for a checksum assertion.
        std::vector<std::byte> l4;           ///< The segment or message: total length less the header, no padding.
    };

    /// Quote a frame collected from the stack. The builder above cuts the quote at the transport prefix.
    [[nodiscard]] inline std::vector<std::byte> icmp_error_frame(const IcmpErrorSpec& spec, const ParsedFrame& frame) {
        auto bytes = frame.ipv4_header;
        bytes.insert(bytes.end(), frame.l4.begin(), frame.l4.end());
        return icmp_error_frame(
            spec, ethernet_frame(frame.ethernet.destination, frame.ethernet.source, ethertype_ipv4, bytes));
    }

    /// The frame taken apart, or nothing for a frame shorter than an Ethernet header.
    [[nodiscard]] inline std::optional<ParsedFrame> parse_frame(const std::span<const std::byte> frame) {
        const std::optional<wire::EthernetHeader> ethernet = wire::EthernetHeader::parse(frame);
        if (!ethernet) {
            return std::nullopt;
        }
        ParsedFrame parsed;
        parsed.ethernet                          = *ethernet;
        const std::span<const std::byte> payload = frame.subspan(wire::EthernetHeader::size);
        if (ethernet->ethertype == ethertype_arp) {
            parsed.arp = wire::ArpPacket::parse(payload);
            return parsed;
        }
        if (ethernet->ethertype != ethertype_ipv4) {
            return parsed;
        }
        parsed.ipv4 = wire::Ipv4Header::parse(payload);
        if (!parsed.ipv4) {
            return parsed;
        }
        const std::size_t header_length = parsed.ipv4->header_length;
        parsed.ipv4_header.assign(payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(header_length));
        const std::span<const std::byte> l4 = payload.subspan(header_length, parsed.ipv4->total_length - header_length);
        parsed.l4.assign(l4.begin(), l4.end());
        if (parsed.ipv4->protocol == wire::Ipv4Protocol::Icmp) {
            parsed.icmp = wire::IcmpHeader::parse(l4);
        }
        if (parsed.ipv4->protocol == wire::Ipv4Protocol::Tcp) {
            parsed.tcp = wire::TcpHeader::parse(l4);
        }
        return parsed;
    }

    /// Zero when the TCP or UDP checksum inside `l4` is right for the addresses and protocol of `header`.
    [[nodiscard]] inline std::uint16_t l4_checksum_residue(const wire::Ipv4Header& header,
                                                           const std::span<const std::byte> l4) {
        const std::uint32_t pseudo = wire::ipv4_pseudo_header_sum(
            header.source, header.destination, header.protocol, static_cast<std::uint16_t>(l4.size()));
        return wire::checksum_finish(wire::checksum_add(pseudo, l4));
    }

}  // namespace aloe::frames
