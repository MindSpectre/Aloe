#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <gtest/gtest.h>

namespace {

    // The IPv4 header from the textbook checksum example: 20 bytes, checksum field 0xb861.
    constexpr std::array<std::byte, 20> ipv4_header = {
        std::byte{0x45}, std::byte{0x00}, std::byte{0x00}, std::byte{0x73}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x40}, std::byte{0x00}, std::byte{0x40}, std::byte{0x11},
        std::byte{0xb8}, std::byte{0x61}, std::byte{0xc0}, std::byte{0xa8}, std::byte{0x00},
        std::byte{0x01}, std::byte{0xc0}, std::byte{0xa8}, std::byte{0x00}, std::byte{0xc7},
    };

    constexpr std::array<std::byte, 20> ipv4_header_without_checksum = [] {
        auto header = ipv4_header;
        header[10]  = std::byte{0};
        header[11]  = std::byte{0};
        return header;
    }();

}  // namespace

TEST(Checksum, ComputesTheTextbookIpv4HeaderChecksum) {
    static_assert(aloe::wire::internet_checksum(ipv4_header_without_checksum) == 0xb861);
    EXPECT_EQ(aloe::wire::ipv4_header_checksum(ipv4_header_without_checksum), 0xb861);
    EXPECT_EQ(aloe::wire::ipv4_header_checksum(ipv4_header), 0xb861) << "the field's own value is skipped";
}

TEST(Checksum, VerifiesAHeaderWithItsChecksumInPlaceAsZero) {
    EXPECT_EQ(aloe::wire::internet_checksum(ipv4_header), 0);
    auto corrupted = ipv4_header;
    corrupted[16]  = std::byte{0xc1};
    EXPECT_NE(aloe::wire::internet_checksum(corrupted), 0);
}

TEST(Checksum, CountsAnOddTrailingByteAsTheHighByteOfAWord) {
    constexpr std::array<std::byte, 3> odd = {std::byte{0x12}, std::byte{0x34}, std::byte{0x56}};
    EXPECT_EQ(aloe::wire::checksum_add(0, odd), 0x1234U + 0x5600U);
}

TEST(Checksum, FoldsCarriesRepeatedly) {
    EXPECT_EQ(aloe::wire::checksum_fold(0x1ffffU), 0x0001);
    EXPECT_EQ(aloe::wire::checksum_fold(0xffffU), 0xffff);
    EXPECT_EQ(aloe::wire::checksum_finish(0), 0xffff);
}

TEST(Checksum, CompletesAnL4ChecksumFromThePseudoHeaderSumLikeACard) {
    constexpr aloe::wire::Ipv4Address source{192, 168, 0, 1};
    constexpr aloe::wire::Ipv4Address destination{192, 168, 0, 199};
    // A UDP datagram: source port 1234, destination port 5678, length 12, checksum 0, payload "data".
    std::array<std::byte, 12> segment = {std::byte{0x04},
                                         std::byte{0xd2},
                                         std::byte{0x16},
                                         std::byte{0x2e},
                                         std::byte{0x00},
                                         std::byte{0x0c},
                                         std::byte{0x00},
                                         std::byte{0x00},
                                         std::byte{'d'},
                                         std::byte{'a'},
                                         std::byte{'t'},
                                         std::byte{'a'}};

    const std::uint16_t full =
        aloe::wire::ipv4_l4_checksum(source, destination, aloe::wire::Ipv4Protocol::Udp, segment);
    EXPECT_NE(full, 0);

    // The caller seeds the field with the pseudo-header sum; the device sums the segment as it is.
    aloe::wire::store_be16(std::span<std::byte>{segment}.subspan(6, 2),
                           aloe::wire::ipv4_pseudo_header_sum(source, destination, aloe::wire::Ipv4Protocol::Udp, 12));
    EXPECT_EQ(aloe::wire::internet_checksum(segment), full);

    // With the full checksum in place, verification over pseudo-header and segment yields zero.
    aloe::wire::store_be16(std::span<std::byte>{segment}.subspan(6, 2), full);
    const std::uint32_t pseudo =
        aloe::wire::ipv4_pseudo_header_sum(source, destination, aloe::wire::Ipv4Protocol::Udp, 12);
    EXPECT_EQ(aloe::wire::checksum_finish(aloe::wire::checksum_add(pseudo, segment)), 0);
}

namespace {
    // Compute the unfolded sum independently of wire's byte loads, including an odd last byte.
    constexpr std::uint32_t reference_sum(std::uint32_t seed, const std::span<const std::byte> bytes) {
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            seed += std::to_integer<std::uint32_t>(bytes[i]) << (i % 2 == 0 ? 8U : 0U);
        }
        return seed;
    }

    static_assert(aloe::wire::checksum_add(37, ipv4_header) == reference_sum(37, ipv4_header));
}  // namespace

TEST(Checksum, UnalignedLengthsAndSeedsMatchTheUnfoldedByteSum) {
    std::array<std::byte, 320> data{};
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((i * 73U + i / 5U) & 0xffU);
    }
    for (std::size_t offset = 0; offset < 32; ++offset) {
        for (std::size_t length = 0; length <= 257; ++length) {
            const auto bytes         = std::span{data}.subspan(offset, length);
            const std::uint32_t seed = 0xffff1234U;
            EXPECT_EQ(aloe::wire::checksum_add(seed, bytes), reference_sum(seed, bytes))
                << "offset " << offset << " length " << length;
        }
    }
}

TEST(Checksum, LargeSumsMatchModulo32BitsIncludingCarryAndOddTails) {
    std::vector<std::byte> data(262147, std::byte{0xff});
    for (const auto size : {1447U, 1448U, 1500U, 9001U, 65535U, 65536U, 131075U, 262145U}) {
        const auto bytes = std::span{data}.subspan(1, size);
        EXPECT_EQ(aloe::wire::checksum_add(0x12345678U, bytes), reference_sum(0x12345678U, bytes)) << size;
    }
}
