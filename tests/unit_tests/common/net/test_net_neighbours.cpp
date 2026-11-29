#include <algorithm>
#include <aloe/core>
#include <aloe/device>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>

namespace {

    using namespace std::chrono_literals;
    using aloe::device::L4Checksum;
    using aloe::net::SendError;
    using aloe::testing::harness_ip;
    using aloe::testing::harness_mac;
    using aloe::testing::stack_ip;
    using aloe::testing::stack_mac;
    using aloe::wire::Ipv4Protocol;
    using StaticIp  = aloe::net::Ipv4<aloe::fabric::Port, aloe::net::StaticNeighbours>;
    using LearnedIp = aloe::net::Ipv4<aloe::fabric::Port, aloe::net::LearnedNeighbours>;

    constexpr aloe::wire::Ipv4Address subnet_broadcast{10, 0, 0, 255};
    constexpr aloe::wire::Ipv4Address all_hosts{224, 0, 0, 1};
    constexpr aloe::wire::MacAddress all_hosts_mac{0x01, 0x00, 0x5e, 0x00, 0x00, 0x01};

    // The learning members, one concept each, so a brick's lack of one is a plain `false` rather than an ill-formed
    // requires-expression outside a template.
    template <typename Ip>
    concept HasLearn = requires(Ip& ip) { ip.learn(harness_ip, harness_mac, aloe::core::TimePoint{}); };
    template <typename Ip>
    concept HasResolve = requires(Ip& ip) { ip.resolve(harness_ip, aloe::core::TimePoint{}); };
    template <typename Ip>
    concept HasResolved = requires(const Ip& ip) { ip.resolved(); };
    template <typename Ip>
    concept HasApplyResolution =
        requires(Ip& ip) { ip.apply_resolution(harness_ip, harness_mac, aloe::core::TimePoint{}); };
    template <typename Ip>
    concept HasGeneration = requires(const Ip& ip) { ip.generation(); };

    static_assert(aloe::net::IsNeighbours<aloe::net::StaticNeighbours>);
    static_assert(aloe::net::IsNeighbours<aloe::net::LearnedNeighbours>);
    static_assert(!aloe::net::IsNeighbours<int>);
    // A configuration and a template's age, but no `learns`: not a neighbour policy.
    struct NoLearns {
        struct Config {};
        struct Validity {};
    };
    static_assert(!aloe::net::IsNeighbours<NoLearns>);
    static_assert(
        std::same_as<aloe::net::Ipv4<aloe::fabric::Port>, aloe::net::Ipv4<aloe::fabric::Port, aloe::net::Neighbours>>);
    static_assert(!StaticIp::learns_neighbours);
    static_assert(LearnedIp::learns_neighbours);
    static_assert(!HasLearn<StaticIp> && !HasResolve<StaticIp> && !HasResolved<StaticIp> &&
                  !HasApplyResolution<StaticIp> && !HasGeneration<StaticIp>);
    static_assert(HasLearn<LearnedIp> && HasResolve<LearnedIp> && HasResolved<LearnedIp> &&
                  HasApplyResolution<LearnedIp> && HasGeneration<LearnedIp>);

    // A static brick's template is the headers alone: no stamp and no generation per connection.
    static_assert(std::is_empty_v<aloe::net::StaticNeighbours::Validity>);
    static_assert(sizeof(StaticIp::Prebuilt) == StaticIp::Prebuilt::size);
    static_assert(sizeof(StaticIp::Prebuilt) < sizeof(LearnedIp::Prebuilt));

    /// A fabric with a harness port and a stack port, and one queue on the stack port that each test builds its
    /// bricks over, one at a time.
    class NetNeighbours : public ::testing::Test {
    protected:
        using Packet = aloe::fabric::Packet;

        /// The configuration with no neighbour in it: a /24 with no gateway.
        static constexpr aloe::net::Ipv4Config bare{.address = stack_ip, .prefix = 24};

        /// A UDP segment from port 40000 to port 80 with the checksum field zero and four bytes, on a fresh packet.
        template <typename Ip>
        [[nodiscard]] static Packet udp_segment(Ip& ip) {
            const auto payload = aloe::frames::pattern(4);
            auto packet        = ip.allocate();
            EXPECT_TRUE(packet.has_value());
            const auto room = packet->append(8 + payload.size());
            EXPECT_TRUE(room.has_value());
            aloe::wire::store_be16(room->subspan(0, 2), 40000);
            aloe::wire::store_be16(room->subspan(2, 2), 80);
            aloe::wire::store_be16(room->subspan(4, 2), static_cast<std::uint16_t>(8 + payload.size()));
            aloe::wire::store_be16(room->subspan(6, 2), 0);
            std::ranges::copy(payload, room->begin() + 8);
            return std::move(*packet);
        }

        [[nodiscard]] static aloe::net::SendRequest udp_to(const aloe::wire::Ipv4Address destination) {
            return {.destination = destination, .protocol = Ipv4Protocol::Udp, .checksum = L4Checksum::Udp};
        }

        /// Sends `frame` from the harness and runs `ip`'s `process` over what the stack port received.
        template <typename Ip>
        void inject(Ip& ip, const std::span<const std::byte> frame) {
            auto packet = harness_.allocate(0);
            ASSERT_TRUE(packet.has_value());
            ASSERT_TRUE(aloe::frames::fill(*packet, frame));
            std::array<Packet, 1> out{std::move(*packet)};
            ASSERT_EQ(harness_.transmit(0, out), 1U);
            const std::size_t count = port_.receive(0, burst_);
            ip.process(std::span<Packet>{burst_}.first(count), aloe::core::TimePoint{});
        }

        /// Flushes the queue and returns every frame the harness received, parsed, oldest first.
        [[nodiscard]] std::vector<aloe::frames::ParsedFrame> harness_received() {
            std::ignore = queue_.flush();
            std::vector<aloe::frames::ParsedFrame> frames;
            std::array<Packet, 16> out;
            for (std::size_t count = harness_.receive(0, out); count > 0; count = harness_.receive(0, out)) {
                for (std::size_t index = 0; index < count; ++index) {
                    if (auto parsed = aloe::frames::parse_frame(aloe::frames::bytes_of(out[index]))) {
                        frames.push_back(std::move(*parsed));
                    }
                    out[index] = Packet{};
                }
            }
            return frames;
        }

        /// Sends to the subnet broadcast and to all-hosts, and prebuilds both: every frame and every template names the
        /// group MAC, with no request and no route refused.
        template <typename Ip>
        void reach_the_groups(Ip& ip) {
            ASSERT_TRUE(ip.send(udp_segment(ip), udp_to(subnet_broadcast), aloe::core::TimePoint{}).has_value());
            ASSERT_TRUE(ip.send(udp_segment(ip), udp_to(all_hosts), aloe::core::TimePoint{}).has_value());
            const auto frames = harness_received();
            ASSERT_EQ(frames.size(), 2U) << "both datagrams, and no request before either";
            EXPECT_EQ(frames[0].ethernet.destination, aloe::wire::MacAddress::broadcast());
            EXPECT_EQ(frames[1].ethernet.destination, all_hosts_mac);

            for (const auto& [destination, mac] : {
                     std::pair{subnet_broadcast, aloe::wire::MacAddress::broadcast()},
                     std::pair{all_hosts,        all_hosts_mac                      }
            }) {
                const auto prebuilt = ip.prebuild(destination, Ipv4Protocol::Udp, aloe::core::TimePoint{});
                ASSERT_TRUE(prebuilt.has_value());
                const auto ethernet = aloe::wire::EthernetHeader::parse(prebuilt->headers);
                ASSERT_TRUE(ethernet.has_value());
                EXPECT_EQ(ethernet->destination, mac);
                if constexpr (!Ip::learns_neighbours) {
                    EXPECT_FALSE(ip.stale(*prebuilt, aloe::core::TimePoint{} + std::chrono::years{100}))
                        << "a static brick's template never goes stale";
                }
            }
            EXPECT_TRUE(harness_received().empty());
            EXPECT_EQ(ip.counters().arp_requests_sent, 0U);
            EXPECT_EQ(ip.counters().send_no_route, 0U);
        }

        aloe::fabric::Fabric fabric_;
        aloe::fabric::Port& harness_ = fabric_.add_port({.mac = harness_mac, .pool_size = 64});
        aloe::fabric::Port& port_    = fabric_.add_port({.mac = stack_mac, .pool_size = 64});
        aloe::loop::ShardQueueCounters counters_;
        aloe::loop::ShardQueue<aloe::fabric::Port> queue_{port_, 0, 16, counters_};
        std::vector<Packet> burst_ = std::vector<Packet>(64);
    };

}  // namespace

TEST_F(NetNeighbours, ABrickBuiltWithNoNeighbourConfiguration) {
    {
        SCOPED_TRACE("static");
        StaticIp ip{queue_, bare};
        EXPECT_FALSE(ip.resolves_neighbours()) << "an empty table";
        const auto sent = ip.send(udp_segment(ip), udp_to(harness_ip), aloe::core::TimePoint{});
        ASSERT_FALSE(sent.has_value());
        EXPECT_EQ(sent.error(), SendError::NoRoute);

        const aloe::frames::EchoSpec echo{
            .destination_mac = stack_mac, .source_mac = harness_mac, .source = harness_ip, .destination = stack_ip};
        inject(ip, aloe::frames::icmp_echo_frame(echo, aloe::frames::pattern(8)));
        const auto replies = harness_received();
        ASSERT_EQ(replies.size(), 1U) << "answered at the request's source MAC, with no ARP";
        EXPECT_EQ(replies[0].ethernet.destination, harness_mac);
        ASSERT_TRUE(replies[0].icmp.has_value());
        EXPECT_EQ(replies[0].icmp->type, aloe::wire::IcmpType::EchoReply);
        EXPECT_EQ(ip.counters().echo_replies_sent, 1U);
        EXPECT_EQ(ip.counters().arp_requests_sent, 0U);
    }
    {
        SCOPED_TRACE("learned");
        LearnedIp ip{queue_, bare};
        EXPECT_TRUE(ip.resolves_neighbours()) << "any neighbour may be resolved on the wire";
        const auto sent = ip.send(udp_segment(ip), udp_to(harness_ip), aloe::core::TimePoint{});
        ASSERT_FALSE(sent.has_value());
        EXPECT_EQ(sent.error(), SendError::Unresolved);
        const auto requests = harness_received();
        ASSERT_EQ(requests.size(), 1U);
        ASSERT_TRUE(requests[0].arp.has_value());
        EXPECT_EQ(requests[0].arp->operation, aloe::wire::ArpOperation::Request);
        EXPECT_EQ(requests[0].arp->target_ip, harness_ip);
        EXPECT_EQ(ip.counters().arp_requests_sent, 1U);
    }
}

TEST_F(NetNeighbours, AGroupDestinationNeedsNoNeighbour) {
    {
        SCOPED_TRACE("static");
        StaticIp ip{queue_, bare};
        reach_the_groups(ip);
    }
    {
        SCOPED_TRACE("learned");
        LearnedIp ip{queue_, bare};
        reach_the_groups(ip);
    }
}

// USE_STATIC_ARP reaches the code as ALOE_USE_STATIC_ARP; CMake hands the test the same option as a value.
TEST(NetNeighboursDefault, TheDefaultIsTheOneTheBuildChose) {
    EXPECT_EQ((std::is_same_v<aloe::net::Neighbours, aloe::net::StaticNeighbours>), ALOE_EXPECTED_STATIC_ARP != 0);
    EXPECT_EQ((std::is_same_v<aloe::net::Neighbours, aloe::net::LearnedNeighbours>), ALOE_EXPECTED_STATIC_ARP == 0);
}
