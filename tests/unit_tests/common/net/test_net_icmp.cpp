#include <aloe/frames>
#include <aloe/net>
#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>

namespace {

    using aloe::testing::far_ip;
    using aloe::testing::harness_ip;
    using aloe::testing::harness_mac;
    using aloe::testing::stack_ip;
    using aloe::testing::stack_mac;

    using aloe::wire::IcmpType;
    using aloe::wire::Ipv4Protocol;

    constexpr aloe::frames::Ipv4Spec sent{.destination_mac  = harness_mac,
                                          .source_mac       = stack_mac,
                                          .source           = stack_ip,
                                          .destination      = far_ip,
                                          .source_port      = 40000,
                                          .destination_port = 443,
                                          .protocol         = Ipv4Protocol::Tcp};
    constexpr aloe::frames::IcmpErrorSpec failure{.destination_mac = stack_mac,
                                                  .source_mac      = harness_mac,
                                                  .source          = harness_ip,
                                                  .destination     = stack_ip,
                                                  .code            = 4,
                                                  .mtu             = 1280};

    class NetIcmp : public aloe::testing::BasicNetFixture<aloe::net::LearnedNeighbours, true> {
    protected:
        /// An echo request from the harness to the stack, identifier 0x1234, sequence 1.
        [[nodiscard]] static aloe::frames::EchoSpec echo() {
            return {
                .destination_mac = stack_mac, .source_mac = harness_mac, .source = harness_ip, .destination = stack_ip};
        }
    };

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             NetIcmp,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

}  // namespace

TEST_P(NetIcmp, AnEchoRequestGetsAReplyWithBothChecksumsRight) {
    const auto payload = aloe::frames::pattern(56);  // what `ping` sends
    inject(aloe::frames::icmp_echo_frame(echo(), payload));

    const auto frames = harness_received();
    ASSERT_EQ(frames.size(), 1);
    const auto reply = aloe::frames::parse_frame(frames[0]).value();
    EXPECT_EQ(reply.ethernet.destination, harness_mac);
    EXPECT_EQ(reply.ethernet.source, stack_mac);
    EXPECT_EQ(reply.ethernet.ethertype, aloe::frames::ethertype_ipv4);
    ASSERT_TRUE(reply.ipv4.has_value());
    EXPECT_EQ(reply.ipv4->source, stack_ip);
    EXPECT_EQ(reply.ipv4->destination, harness_ip);
    EXPECT_EQ(reply.ipv4->protocol, aloe::wire::Ipv4Protocol::Icmp);
    EXPECT_EQ(reply.ipv4->header_length, 20);
    EXPECT_EQ(reply.ipv4->total_length, 20 + 8 + 56);
    EXPECT_EQ(reply.ipv4->ttl, 64);
    EXPECT_TRUE(reply.ipv4->dont_fragment);
    EXPECT_FALSE(reply.ipv4->is_fragment());
    EXPECT_EQ(reply.ipv4->identification, 0) << "queue 0 times 4096, first datagram";
    EXPECT_EQ(aloe::wire::internet_checksum(reply.ipv4_header), 0)
        << "header checksum right, by " << (offloads() ? "the device" : "software");
    ASSERT_TRUE(reply.icmp.has_value());
    EXPECT_EQ(reply.icmp->type, aloe::wire::IcmpType::EchoReply);
    EXPECT_EQ(reply.icmp->code, 0);
    EXPECT_EQ(reply.icmp->rest, (std::uint32_t{0x1234} << 16U) | 1U);
    EXPECT_EQ(aloe::wire::internet_checksum(reply.l4), 0) << "ICMP checksum right";
    EXPECT_EQ(std::vector<std::byte>(reply.l4.begin() + 8, reply.l4.end()), payload);
    EXPECT_TRUE(burst_empty());
    EXPECT_EQ(ip_.counters().echo_replies_sent, 1);
    EXPECT_EQ(ip_.counters().datagrams_received, 1);
    EXPECT_EQ(ip_.counters().dropped_icmp, 0);
}

TEST_P(NetIcmp, TheIdentificationAdvancesPerReply) {
    inject(aloe::frames::icmp_echo_frame(echo(), aloe::frames::pattern(8)));
    inject(aloe::frames::icmp_echo_frame(echo(), aloe::frames::pattern(8)));
    const auto frames = harness_received();
    ASSERT_EQ(frames.size(), 2);
    EXPECT_EQ(aloe::frames::parse_frame(frames[0]).value().ipv4->identification, 0);
    EXPECT_EQ(aloe::frames::parse_frame(frames[1]).value().ipv4->identification, 1);
}

TEST_P(NetIcmp, APingerBehindARouterGetsTheReplyAtTheFramesSourceMac) {
    // The harness plays the router: an off-subnet source address behind the harness's own MAC. The fabric
    // delivers a unicast frame only to the port that owns the MAC, so the reply must come back to the harness.
    aloe::frames::EchoSpec routed = echo();
    routed.source                 = far_ip;
    inject(aloe::frames::icmp_echo_frame(routed, aloe::frames::pattern(8)));
    const auto frames = harness_received();
    ASSERT_EQ(frames.size(), 1);
    const auto reply = aloe::frames::parse_frame(frames[0]).value();
    EXPECT_EQ(reply.ethernet.destination, harness_mac) << "the last hop is the next hop back";
    ASSERT_TRUE(reply.ipv4.has_value());
    EXPECT_EQ(reply.ipv4->destination, far_ip);
    EXPECT_EQ(ip_.counters().arp_requests_sent, 0) << "the cache is never consulted";
}

TEST_P(NetIcmp, AnEchoRequestWithOptionsGetsAReplyWithATwentyByteHeader) {
    const auto payload = aloe::frames::pattern(16);
    inject(aloe::frames::with_ipv4_options(aloe::frames::icmp_echo_frame(echo(), payload), 3));
    const auto frames = harness_received();
    ASSERT_EQ(frames.size(), 1);
    const auto reply = aloe::frames::parse_frame(frames[0]).value();
    ASSERT_TRUE(reply.ipv4.has_value());
    EXPECT_EQ(reply.ipv4->header_length, 20) << "options are never sent";
    EXPECT_EQ(reply.ipv4->total_length, 20 + 8 + 16);
    EXPECT_EQ(aloe::wire::internet_checksum(reply.ipv4_header), 0);
    EXPECT_EQ(aloe::wire::internet_checksum(reply.l4), 0);
    EXPECT_EQ(std::vector<std::byte>(reply.l4.begin() + 8, reply.l4.end()), payload) << "the message moved up intact";
}

TEST_P(NetIcmp, AShortEchoPaddedToSixtyBytesGetsAReplyWithTheRightTotalLength) {
    const auto payload = aloe::frames::pattern(2);
    auto frame         = aloe::frames::icmp_echo_frame(echo(), payload);  // 44 bytes
    frame.resize(60);
    inject(frame);
    const auto frames = harness_received();
    ASSERT_EQ(frames.size(), 1);
    const auto reply = aloe::frames::parse_frame(frames[0]).value();
    ASSERT_TRUE(reply.ipv4.has_value());
    EXPECT_EQ(reply.ipv4->total_length, 20 + 8 + 2) << "the padding is not part of the datagram";
    ASSERT_EQ(reply.l4.size(), 10U);
    EXPECT_EQ(aloe::wire::internet_checksum(reply.l4), 0) << "the checksum covers the message, not the padding";
    EXPECT_EQ(std::vector<std::byte>(reply.l4.begin() + 8, reply.l4.end()), payload);
}

TEST_P(NetIcmp, ABadIcmpChecksumIsDropped) {
    aloe::frames::EchoSpec bad = echo();
    bad.bad_icmp_checksum      = true;
    inject(aloe::frames::icmp_echo_frame(bad, aloe::frames::pattern(8)));
    EXPECT_TRUE(harness_received().empty());
    EXPECT_EQ(ip_.counters().dropped_bad_checksum, 1);
    EXPECT_EQ(ip_.counters().echo_replies_sent, 0);
}

TEST_P(NetIcmp, ABroadcastEchoAndOtherTypesAreDropped) {
    aloe::frames::EchoSpec broadcast = echo();
    broadcast.destination_mac        = aloe::wire::MacAddress::broadcast();
    broadcast.destination            = {10, 0, 0, 255};
    inject(aloe::frames::icmp_echo_frame(broadcast, aloe::frames::pattern(8)));
    EXPECT_EQ(ip_.counters().dropped_icmp, 1) << "as the kernel does by default";

    aloe::frames::EchoSpec reply_in = echo();
    reply_in.type                   = aloe::wire::IcmpType::EchoReply;
    inject(aloe::frames::icmp_echo_frame(reply_in, aloe::frames::pattern(8)));
    EXPECT_EQ(ip_.counters().dropped_icmp, 2);
    EXPECT_TRUE(harness_received().empty());
    EXPECT_EQ(ip_.counters().datagrams_received, 2) << "valid IPv4 for us, just not answered";
}

TEST_P(NetIcmp, AShortIcmpMessageIsDropped) {
    const aloe::frames::Ipv4Spec stub{.destination_mac = stack_mac,
                                      .source_mac      = harness_mac,
                                      .source          = harness_ip,
                                      .destination     = stack_ip,
                                      .protocol        = aloe::wire::Ipv4Protocol::Icmp};
    inject(aloe::frames::ipv4_frame(stub, aloe::frames::pattern(4)));  // four bytes where eight are the minimum
    EXPECT_EQ(ip_.counters().dropped_bad_header, 1);
    EXPECT_TRUE(harness_received().empty());
}

TEST_P(NetIcmp, ListsTcpAndUdpErrorsInOrderAndReleasesBothPackets) {
    const auto tcp    = aloe::frames::with_ipv4_options(aloe::frames::ipv4_frame(sent, aloe::frames::pattern(128)), 2);
    auto datagram     = sent;
    datagram.protocol = Ipv4Protocol::Udp;
    auto expired      = failure;
    expired.type      = IcmpType::TimeExceeded;
    expired.code      = 0;
    expired.mtu       = 0;
    const auto udp    = aloe::frames::ipv4_frame(datagram, aloe::frames::pattern(17));
    std::array<Packet, 2> burst{port_.allocate(0).value(), port_.allocate(0).value()};
    ASSERT_TRUE(aloe::frames::fill(burst[0], aloe::frames::icmp_error_frame(failure, tcp)));
    ASSERT_TRUE(aloe::frames::fill(burst[1], aloe::frames::icmp_error_frame(expired, udp)));
    ip_.process(burst, now_);
    EXPECT_TRUE(burst[0].empty());
    EXPECT_TRUE(burst[1].empty());
    EXPECT_TRUE(ip_.received(Ipv4Protocol::Tcp).empty());
    EXPECT_TRUE(ip_.received(Ipv4Protocol::Udp).empty());
    ASSERT_EQ(ip_.errors().size(), 2U);
    const auto& first = ip_.errors()[0];
    EXPECT_EQ(first.type, IcmpType::DestinationUnreachable);
    EXPECT_EQ(first.code, std::to_underlying(aloe::wire::UnreachableCode::FragmentationNeeded));
    EXPECT_EQ(first.mtu, 1280);
    EXPECT_EQ(first.reporter, harness_ip);
    EXPECT_EQ(first.destination, far_ip);
    EXPECT_EQ(first.protocol, Ipv4Protocol::Tcp);
    EXPECT_EQ(aloe::wire::load_be16(first.prefix), sent.source_port);
    EXPECT_EQ(aloe::wire::load_be16(std::span{first.prefix}.subspan(2)), sent.destination_port);
    const auto& second = ip_.errors()[1];
    EXPECT_EQ(second.type, IcmpType::TimeExceeded);
    EXPECT_EQ(second.protocol, Ipv4Protocol::Udp);
    EXPECT_EQ(second.mtu, 0);
    EXPECT_EQ(aloe::wire::load_be16(std::span{second.prefix}.subspan(4)), 8 + 17) << "quoted UDP length";
    EXPECT_EQ(ip_.counters().icmp_errors, 2U);
    EXPECT_TRUE(harness_received().empty());
    process_pending();
    EXPECT_TRUE(ip_.errors().empty());
    EXPECT_EQ(ip_.counters().icmp_errors, 2U);
}

TEST_P(NetIcmp, AParameterProblemKeepsItsReporterAndCode) {
    auto problem   = failure;
    problem.type   = IcmpType::ParameterProblem;
    problem.code   = 1;
    problem.mtu    = 0;
    problem.source = {192, 0, 2, 9};
    inject(aloe::frames::icmp_error_frame(problem, aloe::frames::ipv4_frame(sent, {})));
    ASSERT_EQ(ip_.errors().size(), 1U);
    EXPECT_EQ(ip_.errors().front().type, IcmpType::ParameterProblem);
    EXPECT_EQ(ip_.errors().front().code, 1);
    EXPECT_EQ(ip_.errors().front().reporter, problem.source);
    EXPECT_TRUE(burst_empty());
}

TEST_P(NetIcmp, CountsOnlyErrorsForOurUnicastAddressAndOurTransportHeaders) {
    const auto rejected = [&](const aloe::frames::IcmpErrorSpec& spec, const std::span<const std::byte> quote) {
        const auto before = ip_.counters().dropped_icmp_error;
        inject(aloe::frames::icmp_error_frame(spec, quote));
        EXPECT_TRUE(ip_.errors().empty());
        EXPECT_EQ(ip_.counters().dropped_icmp_error, before + 1);
        EXPECT_TRUE(burst_empty());
    };
    const auto original       = aloe::frames::ipv4_frame(sent, {});
    auto broadcast            = failure;
    broadcast.destination     = {10, 0, 0, 255};
    broadcast.destination_mac = aloe::wire::MacAddress::broadcast();
    rejected(broadcast, original);
    rejected(failure, std::span{original}.first(aloe::wire::EthernetHeader::size + 20 + 7));
    auto other   = sent;
    other.source = harness_ip;
    rejected(failure, aloe::frames::ipv4_frame(other, {}));
    auto fragment           = sent;
    fragment.flags_fragment = 1;
    rejected(failure, aloe::frames::ipv4_frame(fragment, {}));
    auto unsupported     = sent;
    unsupported.protocol = Ipv4Protocol::Icmp;
    rejected(failure, aloe::frames::ipv4_frame(unsupported, aloe::frames::pattern(16)));
    auto bad_code = failure;
    bad_code.code = 16;
    rejected(bad_code, original);
    EXPECT_EQ(ip_.counters().icmp_errors, 0U);
    EXPECT_EQ(ip_.counters().dropped_icmp, 0U);
    EXPECT_TRUE(harness_received().empty());
}

TEST_P(NetIcmp, ChecksTheMessageBeforeTheQuoteAndIgnoresRedirectAndSourceQuench) {
    const auto quote    = aloe::frames::ipv4_frame(sent, {});
    auto report         = failure;
    report.bad_checksum = true;
    inject(aloe::frames::icmp_error_frame(report, quote));
    EXPECT_EQ(ip_.counters().dropped_bad_checksum, 1U);
    EXPECT_TRUE(ip_.errors().empty());

    report.bad_checksum = false;
    report.code         = 0;
    report.mtu          = 0;
    for (const IcmpType type : {IcmpType::SourceQuench, IcmpType::Redirect}) {
        report.type = type;
        inject(aloe::frames::icmp_error_frame(report, quote));
        EXPECT_TRUE(ip_.errors().empty());
    }
    EXPECT_EQ(ip_.counters().dropped_icmp, 2U);
    EXPECT_EQ(ip_.counters().dropped_icmp_error, 0U);
    EXPECT_EQ(ip_.counters().icmp_errors, 0U);
    EXPECT_TRUE(harness_received().empty());
}
