#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include <arp_forward.hpp>
#include <icmp_forward.hpp>
#include <shard_context.hpp>
#include <streams.hpp>

namespace aloe::runtime {

    namespace detail {

        /// Forwards a learning stack could not post because the sibling's slots were full or admission was closed.
        struct ForwardCounts {
            std::uint64_t dropped  = 0;
            std::uint64_t rejected = 0;
        };

        /// A static stack has no ARP forwards.
        struct NoForwardCounts {};

    }  // namespace detail

    /**
     * @brief The ready-made stack for a TCP shard: the IP brick, the TCP brick and the stream owner,
     * with the tick glue. Models IsStack with both hooks.
     *
     * `on_receive` runs IP then TCP at the step's stamp; `on_tick` runs an empty TCP process, which publishes retry
     * hints, then the wake pass. `on_flush` runs the wake pass again, for events timers and tasks raised, then TCP's
     * flush. Over a learning brick (`net::LearnedNeighbours`) `on_receive` also forwards that pass's ARP resolutions to
     * every sibling once: on a device with more than one queue the IP brick reports unsolicited ARP replies, so queue
     * 0 passes on the answers to what its siblings asked for, and a sibling applies a forwarded resolution with
     * `net::Ipv4::apply_resolution`, which only an entry it holds takes. Over a static brick (`net::StaticNeighbours`)
     * every shard knows its neighbours from its own table and has no ARP forwarding. Both stacks route ICMP errors
     * to the queue that owns the quoted TCP flow. The destination applies a batch before its timers advance.
     * A program that wants another composition writes its own IsStack over the same bricks.
     */
    template <device::IsDevice Device,
              typename CongestionControl        = tcp::NewReno,
              net::IsNeighbours NeighboursT     = net::Neighbours,
              tcp::IsIcmpErrorPolicy IcmpErrors = tcp::FailFastIcmpErrors,
              typename Mtu                      = tcp::FixedMtu>
    class TcpStack {
    public:
        using Packet                              = Device::Packet;
        static constexpr bool handles_icmp_errors = IcmpErrors::enabled;
        using Ip                                  = net::Ipv4<Device, NeighboursT, handles_icmp_errors>;
        using Tcp                                 = tcp::Stack<Ip, CongestionControl, IcmpErrors, Mtu>;
        using StreamsType                         = Streams<Tcp>;
        using StreamType                          = Stream<Tcp>;

        /// A learning brick may start from the default table. A static brick names its table: one built from the
        /// default has no entry, which `tcp::Stack` refuses, so the four arguments do not compile for it.
        TcpStack(ShardContext& context,
                 loop::ShardQueue<Device>& queue,
                 const net::Ipv4Config& ip_config,
                 const tcp::TcpConfig& tcp_config)
            requires Ip::learns_neighbours
            : TcpStack{context, queue, ip_config, tcp_config, typename NeighboursT::Config{}} {
        }

        TcpStack(ShardContext& context,
                 loop::ShardQueue<Device>& queue,
                 const net::Ipv4Config& ip_config,
                 const tcp::TcpConfig& tcp_config,
                 const NeighboursT::Config& neighbours)
            : context_{context},
              ip_{queue, ip_config, shard_neighbours(queue, neighbours)},
              tcp_{ip_, context.timers(), tcp_config},
              streams_{tcp_, context},
              icmp_{context, *this} {
            if constexpr (Ip::learns_neighbours) {
                context.set_arp_sink({.object = this, .learn = &TcpStack::apply_resolution});
            }
        }

        TcpStack(const TcpStack&)            = delete;
        TcpStack& operator=(const TcpStack&) = delete;
        TcpStack(TcpStack&&)                 = delete;
        TcpStack& operator=(TcpStack&&)      = delete;

        /// Tears a learning stack's sink down first, while every member is still alive; then Streams, TCP and IP, in
        /// that order.
        ~TcpStack() {
            if constexpr (Ip::learns_neighbours) {
                context_.set_arp_sink({});
            }
        }

        void on_receive(const std::span<Packet> burst) noexcept {
            const core::TimePoint now = context_.now();
            ip_.process(burst, now);
            tcp_.process(ip_.received(wire::Ipv4Protocol::Tcp), now);
            if constexpr (handles_icmp_errors) {
                for (const net::Ipv4Error& error : ip_.errors()) {
                    const auto destination = tcp_.error_queue(error);
                    if (destination == context_.index()) {
                        tcp_.apply_error(error, now);
                    } else if (destination || !tcp_.apply_error(error, now)) {
                        // Without a prediction, look locally first. Only the receiving shard forwards.
                        icmp_.forwarder.forward(context_.siblings(), destination, error, now);
                    }
                }
            }
            if constexpr (Ip::learns_neighbours) {
                for (const net::ArpResolution& resolution : ip_.resolved()) {
                    const auto [dropped, rejected] =
                        detail::forward_resolution(context_.siblings(), resolution.address, resolution.mac);
                    forwards_.dropped  += dropped;
                    forwards_.rejected += rejected;
                }
            }
        }

        void on_tick(const core::TimePoint now) noexcept {
            tcp_.process({}, now);
            streams_.wake(now);
        }

        void on_flush(const core::TimePoint now) noexcept {
            streams_.wake(now);
            tcp_.flush(now);
        }

        [[nodiscard]] Ip& ip() noexcept {
            return ip_;
        }
        [[nodiscard]] Tcp& tcp() noexcept {
            return tcp_;
        }
        [[nodiscard]] StreamsType& streams() noexcept {
            return streams_;
        }
        [[nodiscard]] const IcmpForwardCounts& icmp_forwards() const noexcept
            requires handles_icmp_errors
        {
            return icmp_.forwarder.counts();
        }

        /// ARP forwards dropped because the destination's slots were full. Read on the shard or after it stopped.
        [[nodiscard]] std::uint64_t forwards_dropped() const noexcept
            requires Ip::learns_neighbours
        {
            return forwards_.dropped;
        }
        /// Forwards rejected by a sibling that closed admission. Read on the shard or after it stopped.
        [[nodiscard]] std::uint64_t forwards_rejected() const noexcept
            requires Ip::learns_neighbours
        {
            return forwards_.rejected;
        }

    private:
        /**
         * The learned table a shard's learning brick is built with. On a multi-queue device every shard shares one
         * address, and the reply to a request a sibling sent lands on queue 0, so the brick there reports replies it
         * did not solicit, without storing them, for the loop to forward. A static brick's table is returned as
         * configured: nothing is reported, so nothing is forwarded.
         */
        [[nodiscard]] static NeighboursT::Config shard_neighbours(const loop::ShardQueue<Device>& queue,
                                                                  const NeighboursT::Config& neighbours) {
            typename NeighboursT::Config copy = neighbours;
            if constexpr (Ip::learns_neighbours) {
                if (queue.queue_count() > 1) {
                    copy.report_unsolicited_replies = true;
                }
            }
            return copy;
        }

        /// On the owning shard, after local receive and before timers. Wake here so selecting a terminal connect
        /// result disarms its deadline even when the deadline falls in this step.
        static void apply_forwarded_errors(void* object, const core::TimePoint now) noexcept {
            auto& self = *static_cast<TcpStack*>(object);
            std::array<net::Ipv4Error, detail::IcmpInbox::batch_size> batch{};
            for (const net::Ipv4Error& error : self.icmp_.inbox.take(batch)) {
                self.tcp_.apply_error(error, now);
            }
            self.streams_.wake(now);
        }

        /// The ARP sink of a learning stack: a resolution a sibling reported, taken only by an entry this shard holds.
        /// Reports nothing, so shards never echo each other.
        static void apply_resolution(void* object,
                                     const wire::Ipv4Address address,
                                     const wire::MacAddress mac,
                                     const core::TimePoint now) noexcept
            requires Ip::learns_neighbours
        {
            static_cast<TcpStack*>(object)->ip_.apply_resolution(address, mac, now);
        }

        ShardContext& context_;
        Ip ip_;                ///< Declared first: destroyed last.
        Tcp tcp_;              ///< Over `ip_` and the context's wheel.
        StreamsType streams_;  ///< Over `tcp_`.
        [[no_unique_address]] std::conditional_t<Ip::learns_neighbours, detail::ForwardCounts, detail::NoForwardCounts>
            forwards_{};
        struct IcmpRouting {
            IcmpRouting(ShardContext& context, TcpStack& stack) noexcept
                : inbox{
                      context, {.object = &stack, .drain = &TcpStack::apply_forwarded_errors}
            } {
            }
            detail::IcmpForwarder forwarder{};
            detail::IcmpInbox inbox;
        };
        struct NoIcmpRouting {
            NoIcmpRouting(ShardContext&, TcpStack&) noexcept {
            }
        };
        // Unregister the inbox before the stack it serves is destroyed.
        [[no_unique_address]] std::conditional_t<handles_icmp_errors, IcmpRouting, NoIcmpRouting> icmp_;
    };

}  // namespace aloe::runtime
