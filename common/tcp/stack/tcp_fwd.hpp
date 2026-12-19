#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/wire>
#include <concepts>
#include <cstdint>
#include <expected>
#include <optional>
#include <type_traits>
#include <utility>

namespace aloe::tcp {

    struct NewReno;
    struct FailFastIcmpErrors;
    struct FixedMtu;

    template <typename Ip,
              typename CongestionControl,
              typename IcmpErrors = FailFastIcmpErrors,
              typename Mtu        = FixedMtu>
    class Connection;

    template <typename Ip,
              typename CongestionControl,
              typename IcmpErrors = FailFastIcmpErrors,
              typename Mtu        = FixedMtu>
    struct ConnectionEvent;

    template <typename Ip,
              typename CongestionControl = NewReno,
              typename IcmpErrors        = FailFastIcmpErrors,
              typename Mtu               = FixedMtu>
    class Stack;

    /// What the brick asks of the IP layer below it: `net::Ipv4<Device, Neighbours>` of either neighbour policy, or
    /// anything with these members. The brick says itself when a template it built is stale, and whether it learns its
    /// neighbours on the wire: only over one that does is the ARP poll compiled.
    template <typename Ip>
    concept IsIp =
        device::IsDevice<typename Ip::Device> && std::same_as<typename Ip::Packet, typename Ip::Device::Packet> &&
        requires(Ip& ip,
                 const Ip& const_ip,
                 typename Ip::Packet packet,
                 typename Ip::Packet& packet_ref,
                 const net::SendRequest& request,
                 const typename Ip::Prebuilt& prebuilt,
                 core::TimePoint now,
                 wire::Ipv4Address address,
                 wire::Ipv4Protocol protocol) {
            { ip.allocate() } -> std::same_as<std::optional<typename Ip::Packet>>;
            { ip.send(std::move(packet), request, now) } -> std::same_as<std::expected<void, net::SendError>>;
            { const_ip.address() } -> std::same_as<wire::Ipv4Address>;
            { const_ip.max_l4_size() } -> std::same_as<std::uint16_t>;
            { const_ip.next_hop(address) } -> std::same_as<std::optional<wire::Ipv4Address>>;
            { const_ip.resolves_neighbours() } -> std::same_as<bool>;
            { ip.queue() } -> std::same_as<loop::ShardQueue<typename Ip::Device>&>;
            typename Ip::Prebuilt;
            {
                ip.prebuild(address, protocol, now)
            } -> std::same_as<std::expected<typename Ip::Prebuilt, net::SendError>>;
            { const_ip.stale(prebuilt, now) } -> std::same_as<bool>;
            typename std::bool_constant<Ip::learns_neighbours>;
            { ip.send_frame(packet_ref, request, now) } -> std::same_as<std::expected<void, net::SendError>>;
        };

}  // namespace aloe::tcp
