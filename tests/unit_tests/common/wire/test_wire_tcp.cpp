#include <algorithm>
#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <gtest/gtest.h>

namespace {

    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using aloe::wire::TcpHeader;
    using aloe::wire::TcpOptions;
    using aloe::wire::TcpSackBlock;
    using aloe::wire::TcpSequence;

    [[nodiscard]] std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
        std::vector<std::byte> out;
        for (const unsigned value : values) {
            out.push_back(std::byte{static_cast<std::uint8_t>(value)});
        }
        return out;
    }

    // Ports 80 -> 40000, sequence 1, acknowledgement 2, offset 20, ACK, window 65535, checksum 0, urgent 0.
    const std::vector<std::byte> ack_header =
        bytes({0x00, 0x50, 0x9c, 0x40, 0, 0, 0, 1, 0, 0, 0, 2, 0x50, 0x10, 0xff, 0xff, 0, 0, 0, 0});

}  // namespace

TEST(TcpSequence, WrapsAndCompares) {
    EXPECT_EQ((TcpSequence{0xfffffff0U} + 32U).value, 16U);
    EXPECT_EQ(TcpSequence{16U} - TcpSequence{0xfffffff0U}, 32);
    EXPECT_EQ(TcpSequence{0xfffffff0U} - TcpSequence{16U}, -32);
    EXPECT_TRUE(TcpSequence{0xfffffff0U}.before(TcpSequence{16U}));
    EXPECT_TRUE(TcpSequence{16U}.after(TcpSequence{0xfffffff0U}));
    EXPECT_FALSE(TcpSequence{5U}.before(TcpSequence{5U}));
    EXPECT_FALSE(TcpSequence{5U}.after(TcpSequence{5U}));
    EXPECT_EQ(TcpSequence{5U}, TcpSequence{5U});
    EXPECT_TRUE(TcpSequence{0U}.after(TcpSequence{0x80000001U}));  // half the space away: serial order
}

TEST(TcpFlags, SetQueryAndRaw) {
    const TcpFlags flags{TcpFlag::Syn, TcpFlag::Ack};
    EXPECT_TRUE(flags.has(TcpFlag::Syn));
    EXPECT_TRUE(flags.has(TcpFlag::Ack));
    EXPECT_FALSE(flags.has(TcpFlag::Fin));
    EXPECT_EQ(flags.raw(), 0x12U);
    EXPECT_EQ(TcpFlags::from_raw(0xffU).raw(), 0xffU);
    EXPECT_TRUE(TcpFlags::from_raw(0x80U).has(TcpFlag::Cwr));
    EXPECT_EQ(TcpFlags{}.raw(), 0U);
    EXPECT_EQ(TcpFlags::from_raw(0x12U), flags);
}

TEST(TcpHeader, SizeAndChecksumOffset) {
    EXPECT_EQ(TcpHeader::size, 20U);
    EXPECT_EQ(TcpHeader::checksum_offset, 16U);
}

TEST(TcpHeader, ParsesKnownBytes) {
    const auto header = TcpHeader::parse(ack_header);
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header->source_port, 80U);
    EXPECT_EQ(header->destination_port, 40000U);
    EXPECT_EQ(header->sequence, TcpSequence{1U});
    EXPECT_EQ(header->acknowledgement, TcpSequence{2U});
    EXPECT_EQ(header->data_offset, 20U);
    EXPECT_EQ(header->flags, (TcpFlags{TcpFlag::Ack}));
    EXPECT_EQ(header->window, 65535U);
    EXPECT_EQ(header->checksum, 0U);
    EXPECT_EQ(header->urgent_pointer, 0U);
}

TEST(TcpHeader, WritesKnownBytes) {
    std::array<std::byte, 20> out{};
    TcpHeader{.source_port      = 80,
              .destination_port = 40000,
              .sequence         = TcpSequence{1U},
              .acknowledgement  = TcpSequence{2U},
              .data_offset      = 20,
              .flags            = TcpFlags{TcpFlag::Ack},
              .window           = 65535}
        .write(out);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.end()), ack_header);
}

TEST(TcpHeader, RoundTripWithOptionsAndEveryFlag) {
    std::array<std::byte, 24> out{};
    const TcpHeader written{.source_port      = 7,
                            .destination_port = 32768,
                            .sequence         = TcpSequence{0xdeadbeefU},
                            .acknowledgement  = TcpSequence{0x01020304U},
                            .data_offset      = 24,
                            .flags            = TcpFlags::from_raw(0xff),
                            .window           = 1,
                            .checksum         = 0xabcd,
                            .urgent_pointer   = 9};
    written.write(out);
    EXPECT_EQ(out[12], std::byte{0x60}) << "24 bytes is six words in the high nibble";
    const auto parsed = TcpHeader::parse(out);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, written);
}

TEST(TcpHeader, RejectsShortSegments) {
    for (std::size_t length = 0; length < 20; ++length) {
        EXPECT_FALSE(TcpHeader::parse(std::span<const std::byte>{ack_header}.first(length))) << length;
    }
}

TEST(TcpHeader, RejectsInvalidDataOffset) {
    auto under = ack_header;
    under[12]  = std::byte{0x40};  // four words: 16 bytes
    EXPECT_FALSE(TcpHeader::parse(under));
    auto beyond = ack_header;
    beyond[12]  = std::byte{0x60};  // 24 bytes, but the segment is 20
    EXPECT_FALSE(TcpHeader::parse(beyond));
    auto exact = ack_header;
    exact.resize(24);
    exact[12] = std::byte{0x60};
    EXPECT_TRUE(TcpHeader::parse(exact)) << "an offset equal to the segment length is a header without data";
}

TEST(TcpOptions, ParsesMssAndSkipsUnknown) {
    EXPECT_EQ(TcpOptions::mss_size, 4U);
    const auto mss = TcpOptions::parse(bytes({2, 4, 0x05, 0xb4}));
    ASSERT_TRUE(mss.has_value());
    EXPECT_EQ(mss->mss, 1460U);
    const auto small = TcpOptions::parse(bytes({2, 4, 0x02, 0x18}));
    ASSERT_TRUE(small.has_value());
    EXPECT_EQ(small->mss, 536U);
    // A Linux SYN: MSS, SACK permitted, timestamps, NOP, window scale, then EOL padding.
    const auto linux = TcpOptions::parse(bytes({2, 4, 0x05, 0xb4, 4, 2, 8, 10, 1, 2, 3, 4, 0, 0, 0, 0, 1, 3, 3, 7, 0}));
    ASSERT_TRUE(linux.has_value());
    EXPECT_EQ(linux->mss, 1460U);
    const auto none = TcpOptions::parse(bytes({1, 1, 0}));
    ASSERT_TRUE(none.has_value());
    EXPECT_FALSE(none->mss.has_value());
    const auto empty = TcpOptions::parse({});
    ASSERT_TRUE(empty.has_value());
    EXPECT_FALSE(empty->mss.has_value());
    const auto after_eol = TcpOptions::parse(bytes({0, 2, 4, 0x05, 0xb4}));
    ASSERT_TRUE(after_eol.has_value());
    EXPECT_FALSE(after_eol->mss.has_value()) << "nothing after EOL is read";
}

TEST(TcpOptions, RejectsBadLengths) {
    EXPECT_FALSE(TcpOptions::parse(bytes({2, 4, 0x05})));        // MSS truncated
    EXPECT_FALSE(TcpOptions::parse(bytes({2, 3, 0x05, 0xb4})));  // MSS with the wrong length
    EXPECT_FALSE(TcpOptions::parse(bytes({8, 0, 1, 2})));        // length 0
    EXPECT_FALSE(TcpOptions::parse(bytes({8, 1, 1, 2})));        // length 1
    EXPECT_FALSE(TcpOptions::parse(bytes({8, 10, 1, 2})));       // length past the option area
    EXPECT_FALSE(TcpOptions::parse(bytes({8})));                 // a kind with no length byte
}

TEST(TcpOptions, WritesMss) {
    std::array<std::byte, 4> out{};
    TcpOptions::write_mss(out, 1460);
    EXPECT_EQ(std::vector<std::byte>(out.begin(), out.end()), bytes({2, 4, 0x05, 0xb4}));
    const auto back = TcpOptions::parse(out);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->mss, 1460U);
}

TEST(TcpOptions, ParsesTimestampsAndRejectsABadLength) {
    std::array<std::byte, 12> block{};
    aloe::wire::TcpOptions::write_timestamps(block, 0x01020304U, 0x0a0b0c0dU);
    EXPECT_EQ(block[0], std::byte{1});
    EXPECT_EQ(block[1], std::byte{1});
    EXPECT_EQ(block[2], std::byte{8});
    EXPECT_EQ(block[3], std::byte{10});
    const auto parsed = aloe::wire::TcpOptions::parse(block);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->timestamp_value, 0x01020304U);
    EXPECT_EQ(parsed->timestamp_echo, 0x0a0b0c0dU);
    EXPECT_FALSE(parsed->mss.has_value());
    block[3] = std::byte{8};
    EXPECT_FALSE(aloe::wire::TcpOptions::parse(block).has_value()) << "a timestamp option of length 8 is malformed";
}

TEST(TcpOptions, AlignedTimestampsAgreeWithTheOptionWalker) {
    // The option layout is aligned relative to TCP even at an odd address in a packet.
    alignas(4) std::array<std::byte, TcpOptions::timestamps_size + 1> storage{};
    const auto options = std::span{storage}.subspan(1);
    TcpOptions::write_timestamps(options, 0x89abcdefU, 0x01020304U);
    const auto fast = TcpOptions::parse_aligned_timestamps(options);
    const auto full = TcpOptions::parse(options);
    ASSERT_TRUE(fast.has_value());
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(fast->value, 0x89abcdefU);
    EXPECT_EQ(fast->echo, 0x01020304U);
    EXPECT_EQ(full->timestamp_value, fast->value);
    EXPECT_EQ(full->timestamp_echo, fast->echo);
}

TEST(TcpOptions, AlignedTimestampsRequireTheExactList) {
    std::array<std::byte, TcpOptions::timestamps_size> options{};
    TcpOptions::write_timestamps(options, 0, 0);
    ASSERT_TRUE(TcpOptions::parse_aligned_timestamps(options).has_value());
    for (std::size_t size = 0; size < options.size(); ++size) {
        EXPECT_FALSE(TcpOptions::parse_aligned_timestamps(std::span{options}.first(size))) << size;
    }
    for (std::size_t index = 0; index < 4; ++index) {
        auto changed    = options;
        changed[index] ^= std::byte{1};
        EXPECT_FALSE(TcpOptions::parse_aligned_timestamps(changed)) << index;
    }

    TcpOptions::write_sack_permitted_timestamps(options, 9, 0);
    EXPECT_FALSE(TcpOptions::parse_aligned_timestamps(options));
    const auto full = TcpOptions::parse(options);
    ASSERT_TRUE(full.has_value());
    EXPECT_TRUE(full->sack_permitted);
    EXPECT_EQ(full->timestamp_value, 9U);
}

TEST(TcpOptions, RecordsWhereTheTimestampOptionStarts) {
    const auto linux = TcpOptions::parse(bytes({2, 4, 0x05, 0xb4, 4, 2, 8, 10, 1, 2, 3, 4, 0, 0, 0, 0, 1, 3, 3, 7, 0}));
    ASSERT_TRUE(linux.has_value());
    EXPECT_EQ(linux->timestamp_at, 6U) << "kind 8 after the MSS and SACK-permitted options";
    const auto aligned = TcpOptions::parse(bytes({1, 1, 8, 10, 0, 0, 0, 9, 0, 0, 0, 7}));
    ASSERT_TRUE(aligned.has_value());
    EXPECT_EQ(aligned->timestamp_at, 2U) << "behind the two nops of the aligned block";
    const auto none = TcpOptions::parse(bytes({2, 4, 0x05, 0xb4}));
    ASSERT_TRUE(none.has_value());
    EXPECT_FALSE(none->timestamp_at.has_value());
}

TEST(TcpOptions, ParsesWindowScaleAndSackPermitted) {
    // A Linux SYN: mss 1460, sackOK, TS val 100 ecr 0, nop, wscale 7.
    const auto options = bytes({2, 4, 0x05, 0xb4, 4, 2, 8, 10, 0, 0, 0, 100, 0, 0, 0, 0, 1, 3, 3, 7});
    const auto parsed  = TcpOptions::parse(options);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->mss, 1460);
    EXPECT_TRUE(parsed->sack_permitted);
    EXPECT_EQ(parsed->timestamp_value, 100U);
    EXPECT_EQ(parsed->timestamp_at, 6U);
    EXPECT_EQ(parsed->window_scale, 7);
}

TEST(TcpOptions, RejectsAWrongLengthForWindowScaleAndSackPermitted) {
    EXPECT_FALSE(TcpOptions::parse(bytes({3, 4, 7, 0})).has_value());
    EXPECT_FALSE(TcpOptions::parse(bytes({4, 3, 0, 0})).has_value());
}

TEST(TcpOptions, AShiftAboveFourteenIsReportedAsWritten) {
    EXPECT_EQ(TcpOptions::parse(bytes({1, 3, 3, 15}))->window_scale, 15);
}

TEST(TcpOptions, SackBlocksAreSkippedByTheirLength) {
    const auto parsed = TcpOptions::parse(bytes({1, 1, 5, 10, 0, 0, 0, 1, 0, 0, 0, 2}));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_FALSE(parsed->sack_permitted);
    EXPECT_FALSE(parsed->window_scale.has_value());
}

TEST(TcpOptions, WritesTheHandshakeBlocksInLinuxLayout) {
    std::array<std::byte, 20> with{};
    TcpOptions::write_mss(with, 1460);
    TcpOptions::write_sack_permitted_timestamps(std::span{with}.subspan(4), 100, 0);
    TcpOptions::write_window_scale(std::span{with}.subspan(16), 3);
    EXPECT_TRUE(std::ranges::equal(with, bytes({2, 4, 0x05, 0xb4, 4, 2, 8, 10, 0, 0, 0, 100, 0, 0, 0, 0, 1, 3, 3, 3})));
    std::array<std::byte, 12> without{};
    TcpOptions::write_mss(without, 1460);
    TcpOptions::write_sack_permitted(std::span{without}.subspan(4));
    TcpOptions::write_window_scale(std::span{without}.subspan(8), 3);
    EXPECT_TRUE(std::ranges::equal(without, bytes({2, 4, 0x05, 0xb4, 1, 1, 4, 2, 1, 3, 3, 3})));
}

TEST(TcpOptions, WritesOneToFourSackBlocks) {
    EXPECT_EQ(TcpOptions::sack_size(1), 12U);
    EXPECT_EQ(TcpOptions::sack_size(4), 36U);
    const std::array blocks{
        TcpSackBlock{TcpSequence{0x01020304}, TcpSequence{0x01020404}},
        TcpSackBlock{TcpSequence{0xfffffff0}, TcpSequence{0x00000010}}
    };
    std::array<std::byte, 20> out{};
    TcpOptions::write_sack(out, blocks);
    EXPECT_TRUE(
        std::ranges::equal(out, bytes({1, 1, 5, 18, 1, 2, 3, 4, 1, 2, 4, 4, 0xff, 0xff, 0xff, 0xf0, 0, 0, 0, 0x10})));
}

TEST(TcpOptions, ParseRecordsASackOption) {
    const auto parsed =
        TcpOptions::parse(bytes({1, 1, 5, 18, 0, 0, 0x03, 0xe8, 0, 0, 0x07, 0xd0, 0, 0, 0x0b, 0xb8, 0, 0, 0x0f, 0xa0}));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->sack_at, 2U);
    EXPECT_EQ(parsed->sack_count, 2U);
    const auto blocks = bytes({0, 0, 0x03, 0xe8, 0, 0, 0x07, 0xd0, 0, 0, 0x0b, 0xb8, 0, 0, 0x0f, 0xa0});
    EXPECT_EQ(TcpOptions::read_sack_block(blocks, 0), (TcpSackBlock{TcpSequence{1000}, TcpSequence{2000}}));
    EXPECT_EQ(TcpOptions::read_sack_block(blocks, 1), (TcpSackBlock{TcpSequence{3000}, TcpSequence{4000}}));
}

TEST(TcpOptions, ParseRecordsASackOptionAfterTimestamps) {
    const auto options = bytes({1, 1, 8, 10, 0, 0, 0, 5, 0, 0, 0, 6, 1, 1, 5, 10, 0, 0, 0x03, 0xe8, 0, 0, 0x07, 0xd0});
    EXPECT_FALSE(TcpOptions::parse_aligned_timestamps(options));
    const auto parsed = TcpOptions::parse(options);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->timestamp_value, 5U);
    EXPECT_EQ(parsed->timestamp_echo, 6U);
    EXPECT_EQ(parsed->sack_count, 1U);
    EXPECT_EQ(parsed->sack_at, 14U);
}

TEST(TcpOptions, ParseReadsFourBlocksAndNoMore) {
    std::vector<std::byte> options = bytes({1, 1, 5, 34});
    options.resize(options.size() + 32);
    const auto parsed = TcpOptions::parse(options);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->sack_count, 4U);
}

TEST(TcpOptions, ASackOptionWithABadLengthIsIgnoredAndTheRestIsRead) {
    for (const unsigned length : {2U, 9U, 12U}) {
        SCOPED_TRACE(::testing::Message() << "length " << length);
        std::vector<std::byte> options = bytes({1, 1, 5, length});
        options.resize(options.size() + length - 2);
        const auto timestamps = bytes({1, 1, 8, 10, 0, 0, 0, 5, 0, 0, 0, 6});
        options.insert(options.end(), timestamps.begin(), timestamps.end());
        const auto parsed = TcpOptions::parse(options);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->sack_count, 0U);
        EXPECT_FALSE(parsed->sack_at.has_value());
        EXPECT_EQ(parsed->timestamp_value, 5U);
        EXPECT_EQ(parsed->timestamp_echo, 6U);
    }
}

TEST(TcpOptions, ASackOptionThatRunsPastTheListIsMalformed) {
    std::vector<std::byte> options = bytes({1, 1, 5, 18});
    options.resize(options.size() + 6);  // ten bytes left of the eighteen
    EXPECT_FALSE(TcpOptions::parse(options).has_value());
}
