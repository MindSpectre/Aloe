#include <algorithm>
#include <aloe/core>
#include <aloe/device>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/net>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>

namespace {

    using namespace std::chrono_literals;
    using aloe::device::L4Checksum;
    using aloe::net::ArpResolution;
    using aloe::net::SendError;
    using aloe::testing::far_ip;
    using aloe::testing::gateway_ip;
    using aloe::testing::gateway_mac;
    using aloe::testing::harness_ip;
    using aloe::testing::harness_mac;
    using aloe::testing::stack_ip;
    using aloe::testing::stack_mac;
    using aloe::wire::Ipv4Protocol;

    constexpr aloe::wire::Ipv4Address stranger{10, 0, 0, 77};  ///< On the subnet, in no entry.
    constexpr aloe::wire::MacAddress stranger_mac{0x02, 0, 0, 0, 0, 0x77};
    constexpr aloe::wire::Ipv4Address subnet_broadcast{10, 0, 0, 255};
    const aloe::wire::MacAddress broadcast = aloe::wire::MacAddress::broadcast();

    /// The tests' table: the gateway of the fixture's configuration and the harness.
    [[nodiscard]] aloe::net::StaticNeighboursConfig static_table() {
        return {
            .entries = {{.address = gateway_ip, .mac = gateway_mac}, {.address = harness_ip, .mac = harness_mac}}
        };
    }

    // The harness claims the gateway's address at its own MAC, so the answer to a request lands where it can be read.
    [[nodiscard]] std::vector<std::byte> contradicting_reply() {
        return aloe::frames::arp_frame(aloe::frames::arp_reply(harness_mac, gateway_ip, stack_mac, stack_ip),
                                       stack_mac);
    }

    [[nodiscard]] std::vector<std::byte> contradicting_gratuitous_arp() {
        return aloe::frames::arp_frame(aloe::frames::arp_request(harness_mac, gateway_ip, gateway_ip), broadcast);
    }

    [[nodiscard]] std::vector<std::byte> contradicting_request_for_us() {
        return aloe::frames::arp_frame(aloe::frames::arp_request(harness_mac, gateway_ip, stack_ip), broadcast);
    }

    /**
     * The net fixture over a static brick with `static_table()`, and a third port that owns the gateway's MAC, so a
     * frame the brick routes through the gateway can be read.
     */
    class NetStatic : public aloe::testing::BasicNetFixture<aloe::net::StaticNeighbours> {
    protected:
        NetStatic()
            : BasicNetFixture{aloe::testing::stack_config(), static_table()} {
        }

        /// A UDP segment from port 40000 to port 80 with the checksum field zero and four bytes, on a fresh packet.
        [[nodiscard]] Packet udp_segment() {
            const auto payload = aloe::frames::pattern(4);
            auto packet        = ip_.allocate();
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

        /// Flushes the brick's queue and returns every frame `port` received, parsed, oldest first.
        [[nodiscard]] std::vector<aloe::frames::ParsedFrame> received_by(aloe::fabric::Port& port) {
            std::ignore = queue_.flush();
            std::vector<aloe::frames::ParsedFrame> frames;
            std::array<Packet, 16> out;
            for (std::size_t count = port.receive(0, out); count > 0; count = port.receive(0, out)) {
                for (std::size_t index = 0; index < count; ++index) {
                    if (auto parsed = aloe::frames::parse_frame(aloe::frames::bytes_of(out[index]))) {
                        frames.push_back(std::move(*parsed));
                    }
                    out[index] = Packet{};
                }
            }
            return frames;
        }

        aloe::fabric::Port& gateway_ = fabric_.add_port({.mac = gateway_mac, .pool_size = 64, .offloads = GetParam()});
    };

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             NetStatic,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

}  // namespace

TEST_P(NetStatic, AStaticNeighbourResolvesItsFirstSendWithNoRequest) {
    ASSERT_TRUE(ip_.send(udp_segment(), udp_to(harness_ip), now_).has_value());
    const auto frames = received_by(harness_);
    ASSERT_EQ(frames.size(), 1U) << "the datagram, and no request before it";
    EXPECT_EQ(frames[0].ethernet.destination, harness_mac);
    ASSERT_TRUE(frames[0].ipv4.has_value());
    EXPECT_EQ(frames[0].ipv4->destination, harness_ip);
    EXPECT_EQ(ip_.counters().arp_requests_sent, 0U);
    EXPECT_EQ(ip_.counters().send_unresolved, 0U);
    EXPECT_EQ(ip_.counters().datagrams_sent, 1U);
}

TEST_P(NetStatic, AStaticNeighbourNeverAges) {
    for (const aloe::core::TimePoint at : {now_, now_ + std::chrono::years{100}}) {
        ASSERT_TRUE(ip_.send(udp_segment(), udp_to(harness_ip), at).has_value());
        const auto frames = received_by(harness_);
        ASSERT_EQ(frames.size(), 1U) << "resolved, with no request, far past any expiry";
        EXPECT_EQ(frames[0].ethernet.destination, harness_mac);
    }
    EXPECT_EQ(ip_.counters().arp_requests_sent, 0U);
    EXPECT_EQ(ip_.counters().send_unresolved, 0U);
}

TEST_P(NetStatic, ATemplateOfAStaticHopNeverGoesStale) {
    const auto prebuilt = ip_.prebuild(far_ip, Ipv4Protocol::Tcp, now_);
    ASSERT_TRUE(prebuilt.has_value());
    EXPECT_FALSE(ip_.stale(*prebuilt, now_ + 24h * 36500)) << "a static entry never ages";
    const auto ethernet = aloe::wire::EthernetHeader::parse(prebuilt->headers);
    ASSERT_TRUE(ethernet.has_value());
    EXPECT_EQ(ethernet->destination, gateway_mac);
    EXPECT_EQ(ip_.counters().arp_requests_sent, 0U);
}

TEST_P(NetStatic, AFrameThatContradictsAStaticEntryIsCountedAndChangesNothing) {
    inject(contradicting_reply());
    inject(contradicting_gratuitous_arp());
    inject(contradicting_request_for_us());
    EXPECT_EQ(ip_.counters().dropped_arp_static_conflict, 3U);
    EXPECT_EQ(ip_.counters().dropped_arp_unsolicited, 0U) << "the reply moves one drop counter";
    EXPECT_EQ(ip_.counters().resolutions, 0U);

    const auto answers = received_by(harness_);
    ASSERT_EQ(answers.size(), 1U) << "the request for our address is answered, to the frame's sender MAC";
    ASSERT_TRUE(answers[0].arp.has_value());
    EXPECT_EQ(answers[0].ethernet.destination, harness_mac);
    EXPECT_EQ(*answers[0].arp, aloe::frames::arp_reply(stack_mac, stack_ip, harness_mac, gateway_ip));

    std::ignore = received_by(gateway_);  // the gratuitous ARP's broadcast
    ASSERT_TRUE(ip_.send(udp_segment(), udp_to(far_ip), now_).has_value());
    const auto routed = received_by(gateway_);
    ASSERT_EQ(routed.size(), 1U) << "sends still go to the gateway's configured MAC";
    EXPECT_EQ(routed[0].ethernet.destination, gateway_mac);
    EXPECT_TRUE(received_by(harness_).empty());
}

TEST_P(NetStatic, AFrameThatAgreesWithAStaticEntryTeachesNothing) {
    const aloe::net::Ipv4Counters before = ip_.counters();
    inject(aloe::frames::arp_frame(aloe::frames::arp_reply(gateway_mac, gateway_ip, stack_mac, stack_ip), stack_mac));
    aloe::net::Ipv4Counters expected = before;
    ++expected.frames;
    ++expected.arp_replies_received;
    EXPECT_EQ(ip_.counters(), expected) << "no counter but the frame's and the reply's";
    EXPECT_TRUE(burst_empty());
}

TEST_P(NetStatic, NothingChangesTheStaticTable) {
    inject(contradicting_reply());
    inject(contradicting_gratuitous_arp());
    inject(contradicting_request_for_us());
    std::ignore = received_by(harness_);  // the answer to the request
    std::ignore = received_by(gateway_);  // the gratuitous ARP's broadcast
    for (const aloe::core::TimePoint at : {now_, now_ + std::chrono::years{100}}) {
        ASSERT_TRUE(ip_.send(udp_segment(), udp_to(far_ip), at).has_value());
        const auto routed = received_by(gateway_);
        ASSERT_EQ(routed.size(), 1U);
        EXPECT_EQ(routed[0].ethernet.destination, gateway_mac);
        EXPECT_EQ(ip_.next_hop(far_ip), gateway_ip);
    }
    EXPECT_EQ(ip_.counters().dropped_arp_static_conflict, 3U);
    EXPECT_EQ(ip_.counters().arp_requests_sent, 0U);
    EXPECT_EQ(ip_.counters().resolutions, 0U);
}

TEST_P(NetStatic, NoRequestIsEverSent) {
    const auto sent = ip_.send(udp_segment(), udp_to(stranger), now_);
    ASSERT_FALSE(sent.has_value());
    EXPECT_EQ(sent.error(), SendError::NoRoute);
    const auto prebuilt = ip_.prebuild(stranger, Ipv4Protocol::Tcp, now_);
    ASSERT_FALSE(prebuilt.has_value());
    EXPECT_EQ(prebuilt.error(), SendError::NoRoute);
    EXPECT_TRUE(received_by(harness_).empty());
    EXPECT_TRUE(received_by(gateway_).empty());
    EXPECT_EQ(ip_.counters().arp_requests_sent, 0U);
    EXPECT_EQ(ip_.counters().send_no_route, 2U);
    EXPECT_EQ(ip_.counters().send_unresolved, 0U);
}

TEST_P(NetStatic, AReplyTeachesNothing) {
    inject(aloe::frames::arp_frame(aloe::frames::arp_reply(stranger_mac, stranger, stack_mac, stack_ip), stack_mac));
    EXPECT_EQ(ip_.counters().resolutions, 0U);
    EXPECT_EQ(ip_.counters().dropped_arp_unsolicited, 1U);
    const auto sent = ip_.send(udp_segment(), udp_to(stranger), now_);
    ASSERT_FALSE(sent.has_value());
    EXPECT_EQ(sent.error(), SendError::NoRoute);
}

TEST_P(NetStatic, ARequestForOurAddressIsAnswered) {
    // A stranger's address at the harness's MAC, so the answer lands where it can be read.
    inject(aloe::frames::arp_frame(aloe::frames::arp_request(harness_mac, stranger, stack_ip), broadcast));
    const auto answers = received_by(harness_);
    ASSERT_EQ(answers.size(), 1U);
    EXPECT_EQ(answers[0].ethernet.destination, harness_mac);
    ASSERT_TRUE(answers[0].arp.has_value());
    EXPECT_EQ(*answers[0].arp, aloe::frames::arp_reply(stack_mac, stack_ip, harness_mac, stranger));
    EXPECT_EQ(ip_.counters().arp_replies_sent, 1U);
    EXPECT_EQ(ip_.counters().resolutions, 0U);
    EXPECT_EQ(ip_.next_hop(stranger), std::nullopt) << "the request taught nothing";
}

TEST_P(NetStatic, TheRouteQuestionKnowsTheStaticTable) {
    const aloe::net::Ipv4Counters before = ip_.counters();
    EXPECT_EQ(ip_.next_hop(harness_ip), harness_ip);
    EXPECT_EQ(ip_.next_hop(far_ip), gateway_ip);
    EXPECT_EQ(ip_.next_hop(stranger), std::nullopt) << "a neighbour outside the table";
    EXPECT_EQ(ip_.next_hop(subnet_broadcast), subnet_broadcast);
    EXPECT_EQ(queue_.pending(), 0U) << "a question with no side effect";
    EXPECT_EQ(ip_.counters(), before);
}

TEST_P(NetStatic, ABadTableIsRefused) {
    // The message of the refusal, or nothing when the brick is built: over a /24 with no gateway unless one is given.
    const auto refusal = [this](const aloe::net::StaticNeighboursConfig& table,
                                const std::optional<aloe::wire::Ipv4Address> gateway = std::nullopt) {
        try {
            const Ipv4 brick{
                queue_, {.address = stack_ip, .prefix = 24, .gateway = gateway},
                 table
            };
        } catch (const std::invalid_argument& error) {
            return std::string{error.what()};
        }
        return std::string{};
    };
    const auto table = [](const std::vector<ArpResolution>& entries) {
        return aloe::net::StaticNeighboursConfig{.entries = entries};
    };
    const std::string host = refusal(table({
        {.address = stack_ip, .mac = stranger_mac}
    }));
    EXPECT_FALSE(host.empty()) << "our own address";
    EXPECT_EQ(refusal(table({
                  {.address = far_ip, .mac = stranger_mac}
    })),
              host)
        << "an address off the subnet";
    EXPECT_EQ(refusal(table({
                  {.address = subnet_broadcast, .mac = stranger_mac}
    })),
              host)
        << "the subnet's broadcast";

    const std::string mac = refusal(table({
        {.address = stranger, .mac = aloe::wire::MacAddress{}}
    }));
    EXPECT_FALSE(mac.empty()) << "a zero MAC";
    EXPECT_EQ(refusal(table({
                  {.address = stranger, .mac = {0x01, 0x00, 0x5e, 0x00, 0x00, 0x01}}
    })),
              mac)
        << "a group MAC";

    const std::string twice = refusal(table({
        {.address = stranger, .mac = stranger_mac},
        {.address = stranger, .mac = harness_mac }
    }));
    EXPECT_FALSE(twice.empty()) << "an address listed twice";

    const std::string unknown = refusal(table({
                                            {.address = harness_ip, .mac = harness_mac}
    }),
                                        gateway_ip);
    EXPECT_FALSE(unknown.empty()) << "a gateway the table does not hold";

    EXPECT_NE(host, mac);
    EXPECT_NE(host, twice);
    EXPECT_NE(host, unknown);
    EXPECT_NE(mac, twice);
    EXPECT_NE(mac, unknown);
    EXPECT_NE(twice, unknown);
}
