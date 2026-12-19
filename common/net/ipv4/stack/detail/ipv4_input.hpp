#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/loop>
#include <aloe/wire>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <detail/ipv4_output.hpp>
#include <detail/ipv4_routing.hpp>
#include <detail/ipv4_transmit.hpp>
#include <ipv4_config.hpp>
#include <ipv4_counters.hpp>
#include <ipv4_datagram.hpp>
#include <ipv4_error.hpp>

namespace aloe::net::detail {

    /**
     * @brief What arrives at the IPv4 brick: the frame sorted by ethertype, ARP handed to the neighbour part `ArpT`,
     * IPv4 checked and delivered into one list per transport, an echo request answered in its own packet, framed by
     * `Output`. Every packet handed in is moved into a list, transmitted as a reply, or left for the caller to release.
     */
    template <device::IsDevice Device, typename ArpT, bool CollectIcmpErrors>
    class Input {
    public:
        using Packet = Device::Packet;

        Input(loop::ShardQueue<Device>& owner,
              ArpT& arp,
              Output<Device, ArpT>& output,
              const Routing& routing,
              const Ipv4Config& config,
              Ipv4Counters& counters)
            : queue_{owner},
              arp_{arp},
              output_{output},
              routing_{routing},
              config_{config},
              counters_{counters} {
            tcp_.reserve(config.burst_capacity);
            udp_.reserve(config.burst_capacity);
            if constexpr (CollectIcmpErrors) {
                errors_.reserve(config.burst_capacity);
            }
        }

        /// Empties both transport lists; `Ipv4::process` calls it first.
        void clear() noexcept {
            tcp_.clear();
            udp_.clear();
            if constexpr (CollectIcmpErrors) {
                errors_.clear();
            }
        }

        /// One frame, counted and dispatched by ethertype.
        void receive(Packet& packet, const core::TimePoint now) noexcept {
            ++counters_.frames;
            const std::span<std::byte> frame                   = packet.data();
            const std::optional<wire::EthernetHeader> ethernet = wire::EthernetHeader::parse(frame);
            if (!ethernet) {
                ++counters_.dropped_short;
                return;
            }
            if (ethernet->destination != queue_.mac() && !ethernet->destination.is_broadcast()) {
                ++counters_.dropped_not_for_us;
                return;
            }
            if (ethernet->ethertype == std::to_underlying(wire::EtherType::Arp)) {
                arp_.receive(packet, now);
                return;
            }
            if (ethernet->ethertype == std::to_underlying(wire::EtherType::Ipv4)) {
                receive_ipv4(packet, *ethernet);
                return;
            }
            ++counters_.dropped_ethertype;
        }

        /// The datagrams of `protocol`, TCP or UDP, since the last `clear`.
        [[nodiscard]] std::span<Ipv4Datagram<Packet>> received(const wire::Ipv4Protocol protocol) noexcept {
            assert(protocol == wire::Ipv4Protocol::Tcp || protocol == wire::Ipv4Protocol::Udp);
            return protocol == wire::Ipv4Protocol::Tcp ? std::span<Ipv4Datagram<Packet>>{tcp_}
                                                       : std::span<Ipv4Datagram<Packet>>{udp_};
        }

        [[nodiscard]] std::span<const Ipv4Error> errors() const noexcept {
            if constexpr (CollectIcmpErrors) {
                return errors_;
            } else {
                return {};
            }
        }

    private:
        void receive_ipv4(Packet& packet, const wire::EthernetHeader& ethernet) noexcept {
            const std::span<std::byte> frame             = packet.data();
            const std::span<std::byte> payload           = frame.subspan(wire::EthernetHeader::size);
            const std::optional<wire::Ipv4Header> header = wire::Ipv4Header::parse(payload);
            if (!header) {
                ++counters_.dropped_bad_header;
                return;
            }
            const device::RxMetadata rx = packet.rx();
            const bool bad_checksum     = rx.l3 == device::ChecksumVerdict::Bad ||
                                          (rx.l3 == device::ChecksumVerdict::Unknown &&
                                           wire::internet_checksum(payload.first(header->header_length)) != 0);
            if (bad_checksum) {
                ++counters_.dropped_bad_checksum;
                return;
            }
            if (header->source.is_multicast() || header->source.is_limited_broadcast() ||
                header->source.is_loopback() || header->source == config_.address) {
                ++counters_.dropped_martian;
                return;
            }
            if (!routing_.for_me(header->destination)) {
                ++counters_.dropped_not_for_us;
                return;
            }
            if (header->is_fragment()) {
                ++counters_.dropped_fragment;
                return;
            }
            if (header->protocol == wire::Ipv4Protocol::Tcp && header->destination != config_.address) {
                ++counters_.dropped_tcp_broadcast;  // RFC 1122 4.2.3.10: TCP never answers a broadcast
                return;
            }
            ++counters_.datagrams_received;
            switch (header->protocol) {
                case wire::Ipv4Protocol::Tcp:
                    deliver(tcp_, packet, *header, rx);
                    ++counters_.delivered_tcp;
                    return;
                case wire::Ipv4Protocol::Udp:
                    deliver(udp_, packet, *header, rx);
                    ++counters_.delivered_udp;
                    return;
                case wire::Ipv4Protocol::Icmp:
                    receive_icmp(packet, ethernet, *header);
                    return;
                default:
                    ++counters_.dropped_protocol;
                    return;
            }
        }

        void deliver(std::vector<Ipv4Datagram<Packet>>& list,
                     Packet& packet,
                     const wire::Ipv4Header& header,
                     const device::RxMetadata& rx) noexcept {
            list.push_back(Ipv4Datagram<Packet>{
                .packet      = std::move(packet),
                .source      = header.source,
                .destination = header.destination,
                .protocol    = header.protocol,
                .l3_offset   = static_cast<std::uint8_t>(wire::EthernetHeader::size),
                .l3_length   = header.header_length,
                .l4_length   = static_cast<std::uint16_t>(header.total_length - header.header_length),
                .l4_checksum = rx.l4});
        }

        /// An echo request to our unicast address becomes the reply, in the same packet, back to the frame's source
        /// MAC.
        void
        receive_icmp(Packet& packet, const wire::EthernetHeader& ethernet, const wire::Ipv4Header& header) noexcept {
            const std::span<std::byte> frame = packet.data();
            const std::size_t message_length = header.total_length - header.header_length;
            const std::span<std::byte> message =
                frame.subspan(wire::EthernetHeader::size + header.header_length, message_length);
            const std::optional<wire::IcmpHeader> icmp = wire::IcmpHeader::parse(message);
            if (!icmp) {
                ++counters_.dropped_bad_header;
                return;
            }
            if (wire::internet_checksum(message) != 0) {  // no card offloads ICMP: always software
                ++counters_.dropped_bad_checksum;
                return;
            }
            if constexpr (CollectIcmpErrors) {
                if (wire::IcmpError::supported(icmp->type)) {
                    const auto error = wire::IcmpError::parse(message);
                    if (header.destination != config_.address || !error || error->original.source != config_.address ||
                        error->original.fragment_offset != 0 ||
                        (error->original.protocol != wire::Ipv4Protocol::Tcp &&
                         error->original.protocol != wire::Ipv4Protocol::Udp)) {
                        ++counters_.dropped_icmp_error;
                        return;
                    }
                    errors_.push_back(Ipv4Error{.type           = icmp->type,
                                                .code           = icmp->code,
                                                .mtu            = error->mtu,
                                                .reporter       = header.source,
                                                .destination    = error->original.destination,
                                                .protocol       = error->original.protocol,
                                                .identification = error->original.identification,
                                                .total_length   = error->original.total_length,
                                                .prefix         = error->prefix});
                    ++counters_.icmp_errors;
                    return;
                }
            }
            if (icmp->type != wire::IcmpType::EchoRequest || icmp->code != 0 || header.destination != config_.address) {
                ++counters_.dropped_icmp;  // other types, and echoes to a broadcast address, as the kernel does
                return;
            }
            // Aloe never sends options: drop them from the front. The message already sits after them and stays put.
            packet.trim_front(header.header_length - wire::Ipv4Header::size);
            const std::span<std::byte> reply = packet.data();
            const std::span<std::byte> reply_message =
                reply.subspan(Output<Device, ArpT>::headers_size, message_length);
            reply_message[0] = std::byte{std::to_underlying(wire::IcmpType::EchoReply)};
            wire::store_be16(reply_message.subspan(wire::IcmpHeader::checksum_offset, 2), 0);
            wire::store_be16(reply_message.subspan(wire::IcmpHeader::checksum_offset, 2),
                             wire::internet_checksum(reply_message));
            // The last hop is the next hop back, router or not: the reply goes to the MAC the request came from.
            packet.set_tx(output_.frame_datagram(reply,
                                                 ethernet.source,
                                                 header.source,
                                                 wire::Ipv4Protocol::Icmp,
                                                 message_length,
                                                 device::L4Checksum::None));
            transmit_built(queue_, std::move(packet), counters_.echo_replies_sent, counters_.transmit_refused);
        }

        loop::ShardQueue<Device>& queue_;
        ArpT& arp_;
        Output<Device, ArpT>& output_;
        const Routing& routing_;
        const Ipv4Config& config_;
        Ipv4Counters& counters_;
        std::vector<Ipv4Datagram<Packet>> tcp_;
        std::vector<Ipv4Datagram<Packet>> udp_;
        struct NoErrors {};
        [[no_unique_address]] std::conditional_t<CollectIcmpErrors, std::vector<Ipv4Error>, NoErrors> errors_{};
    };

}  // namespace aloe::net::detail
