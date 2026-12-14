#include <algorithm>
#include <aloe/frames>
#include <aloe/wire>
#include <cstddef>
#include <span>

#include <gtest/gtest.h>

namespace {

    constexpr aloe::frames::Ipv4Spec outgoing{
        .destination_mac  = {2, 0, 0, 0, 0, 1},
        .source_mac       = {2, 0, 0, 0, 0, 2},
        .source           = {10, 0, 0, 2},
        .destination      = {192, 0, 2, 7},
        .source_port      = 40000,
        .destination_port = 443,
        .protocol         = aloe::wire::Ipv4Protocol::Tcp
    };
    constexpr aloe::frames::IcmpErrorSpec router{
        .destination_mac = outgoing.source_mac,
        .source_mac      = outgoing.destination_mac,
        .source          = {10, 0, 0, 1},
        .destination     = outgoing.source,
        .code            = 4,
        .mtu             = 1280
    };

}  // namespace

TEST(IcmpFrames, QuotesTheOriginalIpOptionsAndExactlyEightTransportBytes) {
    const auto original =
        aloe::frames::with_ipv4_options(aloe::frames::ipv4_frame(outgoing, aloe::frames::pattern(64)), 3);
    const auto reply = aloe::frames::parse_frame(aloe::frames::icmp_error_frame(router, original)).value();
    EXPECT_EQ(reply.ethernet.source, router.source_mac);
    EXPECT_EQ(reply.ethernet.destination, router.destination_mac);
    ASSERT_TRUE(reply.ipv4);
    EXPECT_EQ(reply.ipv4->source, router.source);
    EXPECT_EQ(reply.ipv4->destination, router.destination);
    EXPECT_EQ(aloe::wire::internet_checksum(reply.ipv4_header), 0);
    ASSERT_TRUE(reply.icmp);
    EXPECT_EQ(reply.icmp->type, aloe::wire::IcmpType::DestinationUnreachable);
    EXPECT_EQ(reply.icmp->code, 4);
    EXPECT_EQ(reply.icmp->rest, 1280U);
    EXPECT_EQ(aloe::wire::internet_checksum(reply.l4), 0);
    const auto quote = std::span{reply.l4}.subspan(aloe::wire::IcmpHeader::size);
    EXPECT_TRUE(std::ranges::equal(quote, std::span{original}.subspan(aloe::wire::EthernetHeader::size, 32 + 8)));
}

TEST(IcmpFrames, ShortQuotesStayShortAndOnlyTheIcmpChecksumIsCorruptedOnRequest) {
    auto bad               = router;
    bad.type               = aloe::wire::IcmpType::TimeExceeded;
    bad.code               = 0;
    bad.mtu                = 0;
    bad.bad_checksum       = true;
    const auto original    = aloe::frames::ipv4_frame(outgoing, {});
    const auto short_frame = std::span{original}.first(aloe::wire::EthernetHeader::size + 20 + 7);
    const auto reply       = aloe::frames::parse_frame(aloe::frames::icmp_error_frame(bad, short_frame)).value();
    ASSERT_TRUE(reply.icmp);
    EXPECT_EQ(reply.icmp->type, bad.type);
    EXPECT_EQ(reply.l4.size(), aloe::wire::IcmpHeader::size + 20 + 7);
    EXPECT_NE(aloe::wire::internet_checksum(reply.l4), 0);
    EXPECT_EQ(aloe::wire::internet_checksum(reply.ipv4_header), 0);
}
