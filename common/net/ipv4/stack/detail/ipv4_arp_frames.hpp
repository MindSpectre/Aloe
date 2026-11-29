#pragma once

#include <aloe/device>
#include <aloe/loop>
#include <aloe/wire>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>

#include <detail/ipv4_transmit.hpp>
#include <ipv4_counters.hpp>

namespace aloe::net::detail {

    /**
     * @brief An ARP frame for us, past the checks that ask no table, which both neighbour parts make first.
     *
     * Refuses, each counted, a frame that does not parse (`dropped_arp_malformed`) and one whose sender claims
     * `address`, ours (`dropped_arp_conflict`); counts what is left as a request or a reply received; and refuses a
     * request from a group sender MAC (`dropped_martian`), whose reply would go to a group, probe or not. Nothing for a
     * refused frame, which the caller leaves for `process` to release.
     */
    [[nodiscard]] inline std::optional<wire::ArpPacket> accept_arp(const std::span<const std::byte> frame,
                                                                   const wire::Ipv4Address address,
                                                                   Ipv4Counters& counters) noexcept {
        const std::optional<wire::ArpPacket> arp = wire::ArpPacket::parse(frame.subspan(wire::EthernetHeader::size));
        if (!arp) {
            ++counters.dropped_arp_malformed;
            return std::nullopt;
        }
        if (arp->sender_ip == address) {
            ++counters.dropped_arp_conflict;
            return std::nullopt;
        }
        if (arp->operation == wire::ArpOperation::Request) {
            ++counters.arp_requests_received;
            if (arp->sender_mac.is_multicast()) {
                ++counters.dropped_martian;  // the reply would go to a group, probe or not
                return std::nullopt;
            }
            return arp;
        }
        ++counters.arp_replies_received;
        return arp;
    }

    /**
     * @brief Turns `request`, a request for `address`, ours, into its reply in the same packet, to the frame's sender
     * MAC, and transmits it, counted in `arp_replies_sent` or `transmit_refused`. Both neighbour parts answer such a
     * request in every case; `packet` is the request's and is moved.
     */
    template <device::IsDevice Device>
    void answer_arp_request(loop::ShardQueue<Device>& queue,
                            typename Device::Packet& packet,
                            const wire::ArpPacket& request,
                            const wire::Ipv4Address address,
                            Ipv4Counters& counters) noexcept {
        const std::span<std::byte> frame = packet.data();
        wire::EthernetHeader{.destination = request.sender_mac,
                             .source      = queue.mac(),
                             .ethertype   = std::to_underlying(wire::EtherType::Arp)}
            .write(frame.first(wire::EthernetHeader::size));
        wire::ArpPacket{.operation  = wire::ArpOperation::Reply,
                        .sender_mac = queue.mac(),
                        .sender_ip  = address,
                        .target_mac = request.sender_mac,
                        .target_ip  = request.sender_ip}
            .write(frame.subspan(wire::EthernetHeader::size));
        packet.set_tx(device::TxMetadata{});
        transmit_built(queue, std::move(packet), counters.arp_replies_sent, counters.transmit_refused);
    }

}  // namespace aloe::net::detail
