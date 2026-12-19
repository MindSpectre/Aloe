#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

#include <icmp.hpp>
#include <ipv4_header.hpp>

namespace aloe::wire {
    /// An error quotes the original datagram, which can be longer than the quote itself.
    struct IcmpError {
        Ipv4Header original{};
        std::array<std::byte, 8> prefix{};
        std::uint16_t mtu = 0;

        [[nodiscard]] static constexpr bool supported(const IcmpType type) noexcept {
            return type == IcmpType::DestinationUnreachable || type == IcmpType::TimeExceeded ||
                   type == IcmpType::ParameterProblem;
        }

        /// The caller checks the outer checksum. Honour the RFC 4884 quote boundary before reading the prefix.
        [[nodiscard]] static constexpr std::optional<IcmpError>
        parse(const std::span<const std::byte> message) noexcept {
            const auto header = IcmpHeader::parse(message);
            if (!header || !supported(header->type) ||
                (header->type == IcmpType::DestinationUnreachable && header->code > 15) ||
                (header->type == IcmpType::TimeExceeded && header->code > 1) ||
                (header->type == IcmpType::ParameterProblem && header->code > 2)) {
                return std::nullopt;
            }
            auto quote        = message.subspan(IcmpHeader::size);
            const auto length = std::to_integer<std::size_t>(message[5]) * 4U;
            if (length != 0) {
                if (length > quote.size()) {
                    return std::nullopt;
                }
                quote = quote.first(length);
            }
            const auto ip = Ipv4Header::parse_prefix(quote);
            IcmpError error;
            if (!ip ||
                std::min<std::size_t>(ip->total_length, quote.size()) < ip->header_length + error.prefix.size()) {
                return std::nullopt;
            }
            error.original = *ip;
            std::ranges::copy(quote.subspan(ip->header_length, error.prefix.size()), error.prefix.begin());
            if (header->type == IcmpType::DestinationUnreachable &&
                header->code == std::to_underlying(UnreachableCode::FragmentationNeeded)) {
                error.mtu = static_cast<std::uint16_t>(header->rest);
            }
            return error;
        }
    };
}  // namespace aloe::wire
