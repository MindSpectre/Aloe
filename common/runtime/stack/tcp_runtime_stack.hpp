#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/tcp>
#include <aloe/wire>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include <arp_forward.hpp>
#include <shard_context.hpp>
#include <streams.hpp>

namespace aloe::runtime {

    namespace detail {

        /**
         * The learned table a shard's learning brick is built with. On a multi-queue device every shard shares one
         * address, and the reply to a request a sibling sent lands on queue 0, so the brick there reports replies it
         * did not solicit, without storing them, for the loop to forward.
         */
        template <device::IsDevice Device>
        [[nodiscard]] net::LearnedNeighboursConfig shard_neighbours(const loop::ShardQueue<Device>& queue,
                                                                    const net::LearnedNeighboursConfig& config) {
            net::LearnedNeighboursConfig copy = config;
            if (queue.queue_count() > 1) {
                copy.report_unsolicited_replies = true;
            }
            return copy;
        }

        /// A static brick's table, as configured: nothing is reported, so nothing is forwarded.
        template <device::IsDevice Device>
        [[nodiscard]] const net::StaticNeighboursConfig& shard_neighbours(const loop::ShardQueue<Device>& /*queue*/,
                                                                          const net::StaticNeighboursConfig& config) {
            return config;
        }

        /// The forwards a learning stack counts: those that could not be allocated, and those a sibling refused.
        struct ForwardCounts {
            std::uint64_t dropped  = 0;
            std::uint64_t rejected = 0;
        };

        /// What a static stack counts instead: nothing, since it forwards nothing.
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
     * every shard knows its neighbours from its own table: the stack registers no ARP sink, reports and forwards
     * nothing, and has no forwarding counters. A program that wants another composition writes its own IsStack over
     * the same bricks.
     */
    template <device::IsDevice Device,
              typename CongestionControl    = tcp::NewReno,
              net::IsNeighbours NeighboursT = net::Neighbours>
    class TcpStack {
    public:
        using Packet      = typename Device::Packet;
        using Ip          = net::Ipv4<Device, NeighboursT>;
        using Tcp         = tcp::Stack<Ip, CongestionControl>;
        using StreamsType = Streams<Tcp>;
        using StreamType  = Stream<Tcp>;

        TcpStack(ShardContext& context,
                 loop::ShardQueue<Device>& queue,
                 const net::Ipv4Config& ip_config,
                 const tcp::TcpConfig& tcp_config,
                 const typename NeighboursT::Config& neighbours = {})
            : context_{context},
              ip_{queue, ip_config, detail::shard_neighbours(queue, neighbours)},
              tcp_{ip_, context.timers(), tcp_config},
              streams_{tcp_, context} {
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
            if constexpr (Ip::learns_neighbours) {
                for (const net::ArpResolution& resolution : ip_.resolved()) {
                    const detail::ForwardOutcome outcome =
                        detail::forward_resolution(context_.siblings(), resolution.address, resolution.mac);
                    forwards_.dropped  += outcome.dropped;
                    forwards_.rejected += outcome.rejected;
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
        /// Forwards that could not be allocated; read on the shard or after it stopped.
        [[nodiscard]] std::uint64_t forwards_dropped() const noexcept
            requires Ip::learns_neighbours
        {
            return forwards_.dropped;
        }
        /// Forwards a finished sibling refused, freed by this shard; read on the shard or after it stopped.
        [[nodiscard]] std::uint64_t forwards_rejected() const noexcept
            requires Ip::learns_neighbours
        {
            return forwards_.rejected;
        }

    private:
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
        StreamsType streams_;  ///< Over `tcp_`: destroyed first.
        [[no_unique_address]] std::conditional_t<Ip::learns_neighbours, detail::ForwardCounts, detail::NoForwardCounts>
            forwards_{};
    };

}  // namespace aloe::runtime
