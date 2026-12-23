#include <aloe/core>
#include <aloe/loop>
#include <aloe/tcp>
#include <chrono>
#include <vector>

#include <gtest/gtest.h>

namespace {

    using namespace std::chrono_literals;
    using aloe::core::TimePoint;
    using aloe::loop::TimerWheel;

    struct Owner;
    struct Node : aloe::loop::Timer {
        Node(const Function callback, Owner& parent) noexcept
            : Timer{callback},
              owner{parent} {
        }
        Owner& owner;
    };

    using SendTimer = aloe::tcp::detail::SendTimer<Node>;
    using Kind      = SendTimer::Kind;

    struct Owner {
        TimerWheel& wheel;
        std::vector<Kind>& fired;
        SendTimer timer{&expire, *this};
        bool rearm = false;

        static void expire(aloe::loop::Timer& node) noexcept {
            auto& self = static_cast<Node&>(node).owner;
            EXPECT_FALSE(node.armed());
            self.fired.push_back(self.timer.take_expiry());
            EXPECT_EQ(self.timer.kind(), Kind::None);
            if (self.rearm) {
                self.rearm = false;
                self.timer.arm_rto(self.wheel);
            }
        }
    };

    class TcpSendTimer : public ::testing::Test {
    protected:
        TimerWheel wheel{1ms, TimePoint{}};
        std::vector<Kind> fired;
        Owner first{wheel, fired};
        Owner second{wheel, fired};
    };

}  // namespace

TEST_F(TcpSendTimer, RecordingAnRtoLeavesTheReorderingDeadlineInPlace) {
    first.timer.record_rto(TimePoint{} + 200ms);
    first.timer.arm_reorder(wheel, TimePoint{} + 23ms);
    first.timer.record_rto(TimePoint{} + 221ms);
    EXPECT_TRUE(first.timer.reordering());
    EXPECT_FALSE(first.timer.rto_armed());
    first.rearm = true;
    EXPECT_EQ(wheel.advance(TimePoint{} + 22ms), 0U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 23ms), 1U);
    EXPECT_TRUE(first.timer.rto_armed());
    EXPECT_EQ(wheel.advance(TimePoint{} + 220ms), 0U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 221ms), 1U);
    EXPECT_EQ(fired, (std::vector{Kind::Reorder, Kind::Retransmit}));
}

TEST_F(TcpSendTimer, AnArmedRtoMustMatchTheRecordedMoment) {
    first.timer.record_rto(TimePoint{} + 20ms);
    first.timer.arm_rto(wheel);
    EXPECT_TRUE(first.timer.rto_armed());
    first.timer.record_rto(TimePoint{} + 30ms);
    EXPECT_FALSE(first.timer.rto_armed());
    first.timer.arm_rto(wheel);
    EXPECT_EQ(wheel.pending(), 1U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 20ms), 0U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 30ms), 1U);
    EXPECT_EQ(fired, (std::vector{Kind::Retransmit}));
}

TEST_F(TcpSendTimer, BothLossDetectorsAreBoundedByTheRtoAndKeepTheirKinds) {
    first.timer.record_rto(TimePoint{} + 20ms);
    second.timer.record_rto(TimePoint{} + 20ms);
    first.timer.arm_tail_probe(wheel, TimePoint{} + 40ms);
    second.timer.arm_reorder(wheel, TimePoint{} + 21ms);
    EXPECT_EQ(wheel.advance(TimePoint{} + 19ms), 0U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 20ms), 2U);
    EXPECT_EQ(fired, (std::vector{Kind::TailProbe, Kind::Reorder}));
}

TEST_F(TcpSendTimer, ALocalRetryCanReplaceAnArpPollAndBeCancelled) {
    first.timer.arm_arp_poll(wheel, TimePoint{} + 1ms);
    EXPECT_EQ(first.timer.kind(), Kind::ArpPoll);
    EXPECT_TRUE(first.timer.awaiting_send());
    first.timer.arm_tx_retry(wheel, TimePoint{} + 2ms);
    EXPECT_EQ(first.timer.kind(), Kind::TxRetry);
    EXPECT_TRUE(first.timer.awaiting_send());
    EXPECT_EQ(wheel.pending(), 1U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 1ms), 0U);
    first.timer.cancel(wheel);
    EXPECT_FALSE(first.timer.awaiting_send());
    EXPECT_EQ(first.timer.kind(), Kind::None);
    EXPECT_EQ(wheel.pending(), 0U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 2ms), 0U);
}

TEST_F(TcpSendTimer, AReusedSlotKeepsItsCallbackAndForgetsTheOldRto) {
    first.timer.record_rto(TimePoint{} + 3ms);
    first.timer.arm_probe(wheel, TimePoint{} + 5ms);
    EXPECT_TRUE(first.timer.probing());
    EXPECT_FALSE(first.timer.awaiting_send());
    EXPECT_EQ(wheel.advance(TimePoint{} + 4ms), 0U);
    EXPECT_EQ(wheel.advance(TimePoint{} + 5ms), 1U);
    EXPECT_FALSE(first.timer.probing());
    first.timer.reset();
    EXPECT_EQ(first.timer.rto_at(), TimePoint{});
    first.timer.arm_tx_retry(wheel, TimePoint{} + 7ms);
    EXPECT_EQ(wheel.advance(TimePoint{} + 7ms), 1U);
    EXPECT_EQ(fired, (std::vector{Kind::Probe, Kind::TxRetry}));
}

TEST(TcpTimerRequest, DistinguishesAnUnchangedTimerFromNormalSelectionAndReordering) {
    using Request = aloe::tcp::detail::TimerRequest;
    EXPECT_EQ(Request::preserve().action(), Request::Action::Preserve);
    EXPECT_EQ(Request::reschedule().action(), Request::Action::Reschedule);
    constexpr auto request = Request::reorder_after(2500us);
    EXPECT_EQ(request.action(), Request::Action::Reorder);
    EXPECT_EQ(request.delay(), 2500us);
}
