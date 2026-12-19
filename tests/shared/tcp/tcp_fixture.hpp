#pragma once

#include <algorithm>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>
#include <tcp_test_device.hpp>

namespace aloe::testing {

    /// A congestion control that only records what the stack told it: for tests of which hook fires when, with what.
    /// Its window and its target are unbounded, so recovery runs no rate reduction over it.
    struct RecordingCongestionControl {
        struct State {
            std::uint32_t calls = 0;
            std::string_view last_hook{};
            std::uint32_t last_flight    = 0;  ///< The flight `on_ack` or `on_congestion` heard.
            std::uint32_t last_in_flight = 0;  ///< What `on_timeout` heard as in flight.
            std::uint32_t last_acked     = 0;
            std::optional<core::Duration> last_rtt{};
            std::uint64_t last_delivered         = 0;
            std::uint64_t last_delivered_at_send = 0;
            bool last_app_limited                = false;
            bool last_window_limited             = false;
            std::uint32_t last_largest_flight    = 0;
        };

        static constexpr void reset(State& state, const std::uint16_t /*mss*/) noexcept {
            state           = State{};
            state.last_hook = "reset";
        }

        [[nodiscard]] static constexpr std::uint32_t window(const State& /*state*/) noexcept {
            return std::numeric_limits<std::uint32_t>::max();
        }

        [[nodiscard]] static constexpr std::uint32_t target(const State& /*state*/) noexcept {
            return std::numeric_limits<std::uint32_t>::max();
        }

        static constexpr void on_ack(State& state, const tcp::AckInfo& info) noexcept {
            ++state.calls;
            state.last_hook              = "on_ack";
            state.last_acked             = info.acked;
            state.last_flight            = info.flight;
            state.last_rtt               = info.rtt;
            state.last_delivered         = info.delivered;
            state.last_delivered_at_send = info.delivered_at_send;
            state.last_app_limited       = info.app_limited;
            state.last_window_limited    = info.window_limited;
            state.last_largest_flight    = info.largest_flight;
        }

        static constexpr void
        on_congestion(State& state, const std::uint32_t flight, const std::uint16_t /*mss*/) noexcept {
            ++state.calls;
            state.last_hook   = "on_congestion";
            state.last_flight = flight;
        }

        static constexpr void on_recovery_end(State& state) noexcept {
            ++state.calls;
            state.last_hook = "on_recovery_end";
        }

        static constexpr void
        on_timeout(State& state, const std::uint32_t in_flight, const std::uint16_t /*mss*/) noexcept {
            ++state.calls;
            state.last_hook      = "on_timeout";
            state.last_in_flight = in_flight;
        }

        static constexpr void on_idle(State& state, const std::uint16_t /*mss*/) noexcept {
            ++state.calls;
            state.last_hook = "on_idle";
        }

        static constexpr void on_undo(State& state, const State& /*prior*/) noexcept {
            ++state.calls;
            state.last_hook = "on_undo";
        }
    };

    inline constexpr std::uint16_t tcp_listen_port   = 7;
    inline constexpr std::uint16_t tcp_peer_port     = 40000;
    inline constexpr std::uint32_t tcp_peer_isn      = 1000;
    inline constexpr std::uint16_t tcp_fabric_mss    = 1460;  ///< MTU 1500 less both headers.
    /// The default budget against a peer without window scaling.
    inline constexpr std::uint32_t tcp_fabric_budget = 65535;

    /// The peer's outbound orientation towards the stack's listener.
    [[nodiscard]] inline frames::TcpSpec peer_spec(const std::uint16_t peer_port = tcp_peer_port) {
        return {.destination_mac  = stack_mac,
                .source_mac       = harness_mac,
                .source           = harness_ip,
                .destination      = stack_ip,
                .source_port      = peer_port,
                .destination_port = tcp_listen_port,
                .mss              = tcp_fabric_mss};
    }

    [[nodiscard]] inline bool is_flags(const frames::ParsedFrame& frame, const wire::TcpFlags flags) {
        return frame.tcp.has_value() && frame.tcp->flags == flags;
    }

    namespace detail {

        /// A fabric with the harness port and the stack port, constructed before the harness that uses them.
        struct FabricPair {
            explicit FabricPair(const fabric::EmulatedOffloads offloads,
                                const std::uint16_t stack_queues = 1,
                                const std::size_t pool_size      = 64,
                                const fabric::LoanReturn loans   = fabric::LoanReturn::OnStep)
                : harness{fabric.add_port(
                      {.mac = harness_mac, .pool_size = 256, .queue_depth = 4096, .offloads = offloads})},
                  port{fabric.add_port({.mac       = stack_mac,
                                        .queues    = stack_queues,
                                        .pool_size = pool_size,
                                        .offloads  = offloads,
                                        .loans     = loans})} {
            }

            fabric::Fabric fabric;
            fabric::Port& harness;
            fabric::Port& port;
        };

        struct TestDeviceHolder {
            explicit TestDeviceHolder(fabric::Port& port) noexcept
                : device{port} {
            }

            TcpTestDevice device;
        };

    }  // namespace detail

    /**
     * @brief The brick over one queue of a device, a peer scripted by the test, and the helpers
     * to inject, tick and collect. Time is `now_`: the epoch plus what the test adds.
     *
     * `receive` injects through IP and TCP without flushing; `advance` moves the stamp, steps the
     * fabric, runs a receive pass over what it delivered and advances the wheel; `collect` flushes TCP and the queue
     * and returns what the harness port received. No fatal assertion lives in a helper that returns a value. A learning
     * brick is seeded with the harness's address; a static one names it in the neighbour configuration it is given.
     */
    template <device::IsDevice Device,
              typename CongestionControl    = tcp::NewReno,
              net::IsNeighbours NeighboursT = net::LearnedNeighbours,
              typename IcmpErrors           = tcp::FailFastIcmpErrors>
    class TcpHarness {
    public:
        using Packet     = typename Device::Packet;
        using Ipv4       = net::Ipv4<Device, NeighboursT, true>;
        using Tcp        = tcp::Stack<Ipv4, CongestionControl, IcmpErrors>;
        using Connection = typename Tcp::ConnectionType;
        using Event      = typename Tcp::EventType;
        using TimePoint  = core::TimePoint;

        /// `ring_capacity` 1 makes the first refused device transmit refuse the send itself: the refusing fixture's
        /// choice.
        TcpHarness(fabric::Fabric& fabric,
                   fabric::Port& harness,
                   Device& device,
                   const tcp::TcpConfig& config                   = {},
                   const net::Ipv4Config& ip_config               = stack_config(),
                   const std::size_t ring_capacity                = 16,
                   const typename NeighboursT::Config& neighbours = {})
            : fabric_{&fabric},
              harness_{&harness},
              queue_{device, 0, ring_capacity, counters_},
              ip_{queue_, ip_config, neighbours},
              tcp_{std::make_unique<Tcp>(ip_, wheel_, config)} {
            // Every test relies on the harness resolving: a learned entry made here, or a static one already.
            if constexpr (Ipv4::learns_neighbours) {
                EXPECT_EQ(ip_.learn(harness_ip, harness_mac, now_), net::ArpCache::Taught::Created)
                    << "the harness's ARP seed did not take";
            }
        }

        /// The next connection the stack opens takes `isn` as its initial sequence number.
        void force_next_isn(const wire::TcpSequence isn) noexcept {
            tcp_->force_next_isn(isn);
        }

        /// The connection's RFC 6582 `recover` takes `recover`, as if an episode had recorded it.
        void force_recover(Connection& connection, const wire::TcpSequence recover) noexcept {
            tcp_->force_recover(connection, recover);
        }

    protected:
        fabric::Fabric* fabric_ = nullptr;
        fabric::Port* harness_  = nullptr;
        loop::ShardQueueCounters counters_;
        loop::ShardQueue<Device> queue_;
        Ipv4 ip_;
        loop::TimerWheel wheel_{std::chrono::milliseconds{1}, TimePoint{}};
        std::unique_ptr<Tcp> tcp_;
        TimePoint now_{};
        std::vector<Packet> burst_ = std::vector<Packet>(64);
        std::size_t last_burst_    = 0;
        std::size_t timers_fired_  = 0;  ///< The expiries the wheel fired in `advance`, since construction.
        frames::TcpPeer peer_{peer_spec(), wire::TcpSequence{tcp_peer_isn}};

        /// Replaces the stack: setup only, before any connection exists.
        void configure_tcp(const tcp::TcpConfig& config) {
            tcp_.reset();
            tcp_ = std::make_unique<Tcp>(ip_, wheel_, config);
        }

        /// Sends `frame` from the harness, then runs IP and TCP over what the stack port received. No flush.
        void receive(const std::span<const std::byte> frame) {
            auto packet = harness_->allocate(0);
            ASSERT_TRUE(packet.has_value());
            ASSERT_TRUE(frames::fill(*packet, frame));
            std::array<Packet, 1> out{std::move(*packet)};
            ASSERT_EQ(harness_->transmit(0, out), 1U);
            process_pending();
        }

        /// One receive pass over whatever the stack port holds, which may be nothing.
        void process_pending() {
            last_burst_ = queue_.receive(burst_);
            ip_.process(std::span<Packet>{burst_}.first(last_burst_), now_);
            tcp_->process(ip_.received(wire::Ipv4Protocol::Tcp), now_);
            tcp_->process_errors(ip_.errors(), now_);
        }

        /// Moves time, steps the fabric, runs a receive pass at the new stamp over what it delivered (usually
        /// nothing), then fires the timers due, counted in `timers_fired_`.
        void advance(const core::Duration by) {
            now_ += by;
            fabric_->advance(now_);  // delayed frames and finished loans, first, so this tick receives them
            process_pending();
            timers_fired_ += wheel_.advance(now_);
        }

        /// Flushes TCP and the queue, then returns every frame the harness received, oldest first.
        [[nodiscard]] std::vector<frames::ParsedFrame> collect() {
            tcp_->flush(now_);
            return collect_queued();
        }

        /// Flushes only the queue: what was already queued, without TCP's pending ACKs.
        [[nodiscard]] std::vector<frames::ParsedFrame> collect_queued() {
            std::ignore = queue_.flush();
            std::vector<frames::ParsedFrame> frames;
            std::array<Packet, 16> out;
            for (std::size_t count = harness_->receive(0, out); count > 0; count = harness_->receive(0, out)) {
                for (std::size_t index = 0; index < count; ++index) {
                    if (auto parsed = frames::parse_frame(frames::bytes_of(out[index]))) {
                        frames.push_back(std::move(*parsed));
                    }
                    out[index] = Packet{};
                }
            }
            return frames;
        }

        [[nodiscard]] std::optional<Event> poll() {
            return tcp_->poll_event();
        }

        /// A scripted passive open: SYN in, SYN-ACK out, ACK in, `Accepted` drained. Null on failure.
        [[nodiscard]] Connection* open_passive(frames::TcpPeer& peer) {
            return open_passive(peer, core::Duration::zero());
        }

        /// As `open_passive(peer)`, with the clock advanced by `round_trip` between the SYN-ACK and the peer's ACK, so
        /// the handshake's sample is `round_trip`: 10 ms gives an srtt of 10 ms, an RTO of 210 ms and RACK a minimum
        /// round trip of 10 ms. A round trip of zero advances nothing.
        [[nodiscard]] Connection* open_passive(frames::TcpPeer& peer, const core::Duration round_trip) {
            if (!tcp_->listening(tcp_listen_port)) {
                std::ignore = tcp_->listen(tcp_listen_port);
            }
            receive(peer.syn());
            const auto frames = collect();
            if (frames.size() != 1 || !is_flags(frames[0], {wire::TcpFlag::Syn, wire::TcpFlag::Ack})) {
                ADD_FAILURE() << "expected one SYN-ACK, got " << frames.size() << " frames";
                return nullptr;
            }
            peer.see(frames[0]);
            if (round_trip > core::Duration::zero()) {
                advance(round_trip);
            }
            receive(peer.ack());
            const auto event = poll();
            if (!event || !event->events.accepted()) {
                ADD_FAILURE() << "expected the Accepted event";
                return nullptr;
            }
            return event->connection;
        }

        /// A scripted active open: SYN out, SYN-ACK in, `Connected` drained, the deferred ACK flushed. Null on failure.
        [[nodiscard]] Connection* open_active(frames::TcpPeer& peer) {
            const auto connected = tcp_->connect({.address = harness_ip, .port = peer.spec().source_port}, now_);
            if (!connected) {
                ADD_FAILURE() << "connect failed: " << static_cast<int>(connected.error());
                return nullptr;
            }
            const auto frames = collect();
            if (frames.size() != 1 || !is_flags(frames[0], {wire::TcpFlag::Syn})) {
                ADD_FAILURE() << "expected one SYN, got " << frames.size() << " frames";
                return nullptr;
            }
            receive(peer.syn_ack(frames[0]));
            const auto event = poll();
            if (!event || !event->events.connected()) {
                ADD_FAILURE() << "expected the Connected event";
                return nullptr;
            }
            const auto acks = collect();
            if (acks.size() != 1 || !is_flags(acks[0], {wire::TcpFlag::Ack})) {
                ADD_FAILURE() << "expected the handshake ACK, got " << acks.size() << " frames";
                return nullptr;
            }
            peer.see(acks[0]);
            return *connected;
        }

        /// Every slot the last process was handed is empty afterwards.
        [[nodiscard]] bool burst_empty() const {
            return std::ranges::all_of(std::span<const Packet>{burst_}.first(last_burst_),
                                       [](const Packet& packet) { return packet.empty(); });
        }
    };

    /// The brick over a fabric port, with the neighbour policy `NeighboursT`.
    template <net::IsNeighbours NeighboursT, typename IcmpErrors = tcp::FailFastIcmpErrors>
    class BasicTcpFixture : public ::testing::TestWithParam<fabric::EmulatedOffloads>,
                            protected detail::FabricPair,
                            protected TcpHarness<fabric::Port, tcp::NewReno, NeighboursT, IcmpErrors> {
    protected:
        /// `ip_config` and `neighbours` let a derived fixture build the IP brick another way: no gateway, or a static
        /// table.
        explicit BasicTcpFixture(const net::Ipv4Config& ip_config               = stack_config(),
                                 const typename NeighboursT::Config& neighbours = {})
            : FabricPair{GetParam()},
              TcpHarness<fabric::Port, tcp::NewReno, NeighboursT, IcmpErrors>{
                  fabric, harness, port, {}, ip_config, 16, neighbours} {
        }

        [[nodiscard]] static bool offloads() {
            return GetParam() == fabric::EmulatedOffloads::Checksums;
        }
    };

    /// The fixture most TCP tests use: a brick that resolves its neighbours on the wire, seeded with the harness.
    using TcpFixture = BasicTcpFixture<net::LearnedNeighbours>;

    /// As `TcpFixture`, over a stack port whose driver never lets go of a lent packet until told: the fixture for
    /// packets kept past their transmit.
    class TcpHeldFixture : public ::testing::TestWithParam<fabric::EmulatedOffloads>,
                           protected detail::FabricPair,
                           protected TcpHarness<fabric::Port> {
    protected:
        TcpHeldFixture()
            : FabricPair{GetParam(), 1, 64, fabric::LoanReturn::Held},
              TcpHarness{fabric, harness, port} {
        }

        [[nodiscard]] std::size_t loans_outstanding() {
            return port.loans_outstanding(0);
        }

        void return_loans() {
            port.return_loans(0);
        }

        [[nodiscard]] static bool offloads() {
            return GetParam() == fabric::EmulatedOffloads::Checksums;
        }
    };

    /// The brick over a device that can refuse: for refused sends and failed allocations.
    class TcpRefusingFixture : public ::testing::TestWithParam<fabric::EmulatedOffloads>,
                               protected detail::FabricPair,
                               protected detail::TestDeviceHolder,
                               protected TcpHarness<TcpTestDevice> {
    protected:
        /// `neighbours` lets a derived fixture shorten the ARP cache's times; the stack is reconfigured with
        /// `configure_tcp`.
        explicit TcpRefusingFixture(const net::Ipv4Config& ip_config               = stack_config(),
                                    const net::LearnedNeighboursConfig& neighbours = {})
            : FabricPair{GetParam()},
              TestDeviceHolder{port},
              TcpHarness{fabric, harness, device, {}, ip_config, 1, neighbours} {
        }

        /// From now on every send is refused: the device takes nothing, and an empty packet fills the one-slot ring
        /// so the very next transmit meets a full ring and a refusing device. The fabric drops the empty packet later.
        void refuse() {
            device.refuse_transmit = true;
            auto filler            = port.allocate(0);
            ASSERT_TRUE(filler.has_value());
            std::ignore = queue_.transmit(std::move(*filler));
        }

        void allow() {
            device.refuse_transmit = false;
        }

        [[nodiscard]] static bool offloads() {
            return GetParam() == fabric::EmulatedOffloads::Checksums;
        }
    };

    static_assert(tcp::IsCongestionControl<RecordingCongestionControl>);

}  // namespace aloe::testing
