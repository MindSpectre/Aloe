#include <aloe/tcp>
#include <aloe/wire>
#include <cstddef>
#include <cstdint>
#include <tuple>

#include <gtest/gtest.h>

namespace {

    using aloe::tcp::detail::AckPolicy;
    using Ack      = AckPolicy::Ack;
    using Sequence = aloe::wire::TcpSequence;

}  // namespace

TEST(TcpAckPolicy, ThreeAboveAGapGoAtOnceAndTheRestAtTheFlushWithSack) {
    AckPolicy policy;
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush);
}

TEST(TcpAckPolicy, EveryOneGoesAtOnceWithoutSack) {
    AckPolicy policy;
    for (int index = 0; index < 10; ++index) {
        EXPECT_EQ(policy.on_out_of_order(false), Ack::Now) << index;
    }
}

TEST(TcpAckPolicy, TheCountStartsAgainWhenRcvNxtMoves) {
    AckPolicy policy;
    for (int index = 0; index < 3; ++index) {
        EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    }
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush);
    std::ignore = policy.on_data(1000, 1460, Sequence{2000}, true, false);
    policy.acknowledged();
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
}

namespace {

    constexpr std::size_t full = 1448;

}  // namespace

TEST(TcpAckPolicy, WithADelayOneSegmentWaits) {
    AckPolicy policy;
    EXPECT_EQ(policy.on_data(100, full, Sequence{1101}, false, true), Ack::Delayed);
}

TEST(TcpAckPolicy, WithADelayTwoFullSegmentsWorthGoesAtOnce) {
    AckPolicy policy;
    EXPECT_EQ(policy.on_data(full, full, Sequence{1000 + full}, false, true), Ack::Delayed);
    EXPECT_EQ(policy.on_data(full, full, Sequence{1000 + (2 * full)}, false, true), Ack::Now);
    policy.acknowledged();
    // Counted in bytes: four half-sized segments are two full ones.
    for (std::size_t index = 1; index <= 3; ++index) {
        EXPECT_EQ(policy.on_data(full / 2, full, Sequence{static_cast<std::uint32_t>(index * full / 2)}, false, true),
                  Ack::Delayed)
            << index;
    }
    EXPECT_EQ(policy.on_data(full / 2, full, Sequence{static_cast<std::uint32_t>(2 * full)}, false, true), Ack::Now);
}

TEST(TcpAckPolicy, WithADelayHeldAboveStillGoesAtOnce) {
    AckPolicy policy;
    EXPECT_EQ(policy.on_data(100, full, Sequence{1100}, true, true), Ack::Now);
    EXPECT_EQ(policy.on_data(100, full, Sequence{1200}, true, false), Ack::Now) << "and without one";
    // So does data below the end of a refused segment, until RCV.NXT passes it.
    policy.gap(Sequence{1400});
    EXPECT_EQ(policy.on_data(100, full, Sequence{1300}, false, true), Ack::Now);
    EXPECT_EQ(policy.on_data(100, full, Sequence{1400}, false, true), Ack::Now);
    EXPECT_EQ(policy.on_data(100, full, Sequence{1500}, false, true), Ack::Delayed) << "past it: delayed again";
}

TEST(TcpAckPolicy, AnAckThatLeftStartsTheBytesAgain) {
    AckPolicy policy;
    EXPECT_EQ(policy.on_data(full, full, Sequence{1000 + full}, false, true), Ack::Delayed);
    policy.acknowledged();
    EXPECT_EQ(policy.on_data(full, full, Sequence{1000 + (2 * full)}, false, true), Ack::Delayed);
    EXPECT_EQ(policy.on_data(full, full, Sequence{1000 + (3 * full)}, false, true), Ack::Now);
}

TEST(TcpAckPolicy, WithoutADelayTheRuleIsTheSecondFullSegment) {
    AckPolicy policy;
    EXPECT_EQ(policy.on_data(full, full, Sequence{1000 + full}, false, false), Ack::Flush);
    EXPECT_EQ(policy.on_data(full, full, Sequence{1000 + (2 * full)}, false, false), Ack::Now);
    policy.acknowledged();
    for (std::size_t index = 1; index <= 4; ++index) {
        EXPECT_EQ(policy.on_data(full / 2, full, Sequence{static_cast<std::uint32_t>(index * full / 2)}, false, false),
                  Ack::Flush)
            << "short segments wait for the flush: " << index;
    }
}

// An answer above a gap that also acknowledges in-order data still owed is a new ACK at the peer, not a duplicate: it
// is not one of the three, which must each be a true duplicate for a sender that counts them.

TEST(TcpAckPolicy, AnAnswerThatAlsoAcknowledgesNewDataIsNotOneOfTheThree) {
    AckPolicy policy;
    const Sequence next{1000 + full};
    EXPECT_EQ(policy.on_data(full, full, next, false, false), Ack::Flush) << "the in-order ACK waits for the flush";
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now) << "uncounted: it acknowledges the segment below the gap";
    policy.acknowledged();  // that answer left
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush) << "three duplicates went: the rest wait for the flush";
}

TEST(TcpAckPolicy, OnceTheInOrderAckLeftTheFirstAnswerIsCounted) {
    AckPolicy policy;
    const Sequence next{1000 + full};
    EXPECT_EQ(policy.on_data(full, full, next, false, false), Ack::Flush);
    policy.acknowledged();  // the flush sent it
    for (int index = 0; index < 3; ++index) {
        EXPECT_EQ(policy.on_out_of_order(true), Ack::Now) << index;
    }
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush);
}

TEST(TcpAckPolicy, ARefusedUncountedAnswerLeavesTheNextOneUncounted) {
    AckPolicy policy;
    const Sequence next{1000 + 100};
    EXPECT_EQ(policy.on_data(100, full, next, false, false), Ack::Flush);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now) << "refused: the data below the gap is still owed";
    policy.acknowledged();
    for (int index = 0; index < 3; ++index) {
        EXPECT_EQ(policy.on_out_of_order(true), Ack::Now) << index;
    }
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush);
}

TEST(TcpAckPolicy, WithADelayTheFirstAnswerAboveAGapIsUncountedToo) {
    AckPolicy policy;
    const Sequence next{1000 + 100};
    EXPECT_EQ(policy.on_data(100, full, next, false, true), Ack::Delayed);
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    policy.acknowledged();
    for (int index = 0; index < 3; ++index) {
        EXPECT_EQ(policy.on_out_of_order(true), Ack::Now) << index;
    }
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush);
}

TEST(TcpAckPolicy, AFullSequenceWrapRestoresTheQuotaEvenWhenTheNextGapHasTheSameNumber) {
    AckPolicy policy;
    Sequence next{1001};
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(policy.on_out_of_order(true), Ack::Now);
        policy.acknowledged();
    }
    ASSERT_EQ(policy.on_out_of_order(true), Ack::Flush);
    policy.acknowledged();

    // Advance one sequence space in 4 KiB pieces, without another out-of-order observation.
    for (std::uint32_t i = 0; i < (1U << 20U); ++i) {
        next        = next + 4096U;
        std::ignore = policy.on_data(4096, 4096, next, false, false);
        policy.acknowledged();
    }
    ASSERT_EQ(next, Sequence{1001});
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(policy.on_out_of_order(true), Ack::Now);
    }
    EXPECT_EQ(policy.on_out_of_order(true), Ack::Flush);
}
