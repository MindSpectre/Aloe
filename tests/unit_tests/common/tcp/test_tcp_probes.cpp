#include <aloe/core>
#include <aloe/frames>
#include <aloe/tcp>
#include <aloe/wire>
#include <chrono>
#include <cstdint>
#include <tuple>

#include <gtest/gtest.h>
#include <tcp_fixture.hpp>

// Zero-window probes: a pure ACK at snd_una - 1 after one RTO, then at doubling intervals, while the peer's window is
// zero and nothing is in flight; unanswered probes count against data_retries, the user timeout bounds a run of
// unanswered probes from the first of them, so a peer that answers keeps the connection open (RFC 9293), and a window
// that opens ends probing. A close while probing holds its FIN in the queue, unsent, until the window opens. The
// retransmission timer's expiries at a closed window with data in flight count with the probes (`ZeroWindowProbe::
// unanswered`; the brick's cases are in test_tcp_rto.cpp), and either run starts from nothing after the other. A
// handshake with a zero round trip leaves the RTO at rto_min, 200 ms.
namespace {

    using namespace std::chrono_literals;
    using aloe::wire::TcpFlag;
    using ZeroWindowProbe   = aloe::tcp::detail::ZeroWindowProbe;
    using TcpProbes         = aloe::testing::TcpFixture;
    using TcpProbesRefusing = aloe::testing::TcpRefusingFixture;

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpProbes,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpProbesRefusing,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

}  // namespace

TEST(TcpZeroWindowProbe, AClosedWindowExpiryCountsWithTheProbesAndLeavesTheDeadline) {
    ZeroWindowProbe probe;
    const aloe::core::TimePoint start{};
    const aloe::core::Duration user_timeout = 1s;
    probe.start(200ms);
    ASSERT_EQ(probe.expire(start, user_timeout, 3, 120s), ZeroWindowProbe::Expiry::Probe)
        << "one probe out, stamped at the start, the interval doubled to 400 ms";
    const aloe::core::TimePoint now      = start + 700ms;
    const aloe::core::TimePoint interval = probe.deadline(now, aloe::core::Duration::zero());
    const aloe::core::TimePoint clamped  = probe.deadline(now, user_timeout);
    ASSERT_EQ(interval, now + 400ms);
    ASSERT_EQ(clamped, start + user_timeout);
    EXPECT_TRUE(probe.unanswered(3));
    EXPECT_EQ(probe.out(), 2U);
    EXPECT_TRUE(probe.unanswered(3));
    EXPECT_EQ(probe.out(), 3U);
    EXPECT_FALSE(probe.unanswered(3)) << "three went unanswered already";
    EXPECT_EQ(probe.out(), 3U);
    EXPECT_EQ(probe.deadline(now, aloe::core::Duration::zero()), interval) << "no probe sent: the interval as it was";
    EXPECT_EQ(probe.deadline(now, user_timeout), clamped) << "and the first unanswered probe's stamp";
    EXPECT_EQ(probe.expire(now, aloe::core::Duration::zero(), 3, 120s), ZeroWindowProbe::Expiry::TimedOut)
        << "one count for the probes and the expiries";
    probe.answered();
    EXPECT_EQ(probe.out(), 0U);
    EXPECT_TRUE(probe.unanswered(3));
    EXPECT_EQ(probe.out(), 1U);
}

TEST_P(TcpProbes, AZeroWindowWithAnEmptyQueueStartsProbingAtTheRto) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const aloe::wire::TcpSequence iss{c->committed().value - 1U};
    peer_.set_window(0);
    receive(peer_.ack());
    EXPECT_TRUE(c->probing());
    EXPECT_EQ(c->writable_bytes(), 0U);
    advance(199ms);
    EXPECT_TRUE(collect().empty());
    advance(1ms);
    const auto probe = collect();
    ASSERT_EQ(probe.size(), 1U);
    EXPECT_EQ(probe[0].tcp->flags, aloe::wire::TcpFlags{aloe::wire::TcpFlag::Ack});
    EXPECT_EQ(probe[0].tcp->sequence, iss) << "snd_una - 1";
    EXPECT_EQ(aloe::frames::tcp_payload(probe[0]).size(), 0U);
    EXPECT_EQ(tcp_->counters().zero_window_probes, 1U);
    advance(400ms);
    EXPECT_EQ(collect().size(), 1U) << "doubling";
    advance(800ms);
    EXPECT_EQ(collect().size(), 1U);
    EXPECT_EQ(c->queued_segments(), 0U) << "a probe takes no entry";
}

TEST_P(TcpProbes, AnAckResetsTheCountAndAnOpenedWindowEndsProbing) {
    configure_tcp({.data_retries = 2});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    advance(200ms);
    std::ignore = collect();
    receive(peer_.ack());  // the peer answers the probe, window still zero
    advance(400ms);
    std::ignore = collect();
    receive(peer_.ack());
    advance(800ms);
    std::ignore = collect();
    EXPECT_EQ(c->state(), aloe::tcp::State::Established) << "every probe was answered: the count never reached the cap";
    peer_.set_window(65535);
    receive(peer_.ack());
    EXPECT_FALSE(c->probing());
    EXPECT_TRUE(poll()->events.writable());
    EXPECT_GT(c->writable_bytes(), 0U);
    advance(5s);
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpProbes, UnansweredProbesEndInTimedOut) {
    configure_tcp({.data_retries = 2});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    advance(200ms);
    advance(400ms);
    EXPECT_EQ(tcp_->counters().zero_window_probes, 2U);
    advance(800ms);
    EXPECT_TRUE(poll()->events.timed_out());
    EXPECT_EQ(c->state(), aloe::tcp::State::Closed);
    EXPECT_EQ(tcp_->counters().connections_timed_out, 1U);
}

TEST_P(TcpProbes, TheUserTimeoutBoundsUnansweredProbesOnly) {
    configure_tcp({.user_timeout = std::chrono::milliseconds{500}});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    advance(200ms);  // the first probe
    ASSERT_EQ(collect().size(), 1U);
    receive(peer_.ack());  // answered: the user timeout counts again from the next probe
    advance(400ms);        // 600 ms
    ASSERT_EQ(collect().size(), 1U);
    receive(peer_.ack());
    advance(500ms);  // 1100 ms: the clamp from the second probe brings the third within the timeout
    ASSERT_EQ(collect().size(), 1U);
    receive(peer_.ack());
    EXPECT_EQ(c->state(), aloe::tcp::State::Established)
        << "1100 ms of probing, past the timeout, every probe answered";
    advance(500ms);  // 1600 ms: the fourth probe, the first the peer leaves unanswered
    ASSERT_EQ(collect().size(), 1U);
    EXPECT_EQ(c->state(), aloe::tcp::State::Established);
    advance(500ms);  // 500 ms after it
    EXPECT_TRUE(poll()->events.timed_out());
    EXPECT_EQ(c->state(), aloe::tcp::State::Closed);
    EXPECT_EQ(tcp_->counters().connections_user_timed_out, 1U);
    EXPECT_EQ(tcp_->counters().zero_window_probes, 4U);
}

TEST_P(TcpProbes, ASendWhileTheWindowOpenedTakesTheTimerBack) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    peer_.set_window(100);
    receive(peer_.ack());
    EXPECT_FALSE(c->probing());
    ASSERT_EQ(c->try_send(aloe::frames::pattern(10)), 10U);
    std::ignore = collect();
    advance(200ms);
    EXPECT_EQ(collect().size(), 1U) << "the RTO, not a probe";
    EXPECT_EQ(tcp_->counters().zero_window_probes, 0U);
}

TEST_P(TcpProbes, TheUserTimeoutClampsTheProbeTimerToItsDeadline) {
    configure_tcp({.user_timeout = std::chrono::milliseconds{500}});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    advance(200ms);  // the first probe, at 200 ms, answered
    ASSERT_EQ(collect().size(), 1U);
    receive(peer_.ack());
    advance(400ms);  // the second, at 600 ms, left unanswered
    ASSERT_EQ(collect().size(), 1U);
    advance(499ms);
    EXPECT_EQ(c->state(), aloe::tcp::State::Established) << "the next probe was due at 1400 ms";
    advance(1ms);
    EXPECT_EQ(c->state(), aloe::tcp::State::Closed)
        << "the deadline, 500 ms after the first unanswered probe, came first";
    EXPECT_TRUE(collect().empty()) << "no probe at the deadline";
    EXPECT_EQ(tcp_->counters().connections_user_timed_out, 1U);
}

TEST_P(TcpProbes, ProbesAfterExpiriesAtAClosedWindowCountFromNothing) {
    configure_tcp({.rto_max = std::chrono::seconds{1}, .data_retries = 3});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    const auto data = collect();
    ASSERT_EQ(data.size(), 1U);
    peer_.set_window(0);
    receive(peer_.ack());  // the window closes on the data in flight
    advance(200ms);
    ASSERT_EQ(collect().size(), 1U) << "a resend at the closed window, unanswered";
    advance(400ms);
    ASSERT_EQ(collect().size(), 1U) << "and a second";
    receive(peer_.ack(data[0]));  // the data acknowledged, the window still zero
    EXPECT_TRUE(c->probing());
    advance(799ms);
    EXPECT_TRUE(collect().empty());
    advance(1ms);
    ASSERT_EQ(collect().size(), 1U) << "the first probe one RTO on: 800 ms, backed off, since Karn takes no sample";
    advance(1s);
    advance(1s);
    EXPECT_EQ(tcp_->counters().zero_window_probes, 3U);
    EXPECT_EQ(c->state(), aloe::tcp::State::Established) << "three probes unanswered: the two expiries do not count";
    advance(1s);
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.timed_out());
}

TEST_P(TcpProbes, ExpiriesAtAClosedWindowAfterProbesCountFromNothing) {
    configure_tcp({.rto_max = std::chrono::seconds{1}, .data_retries = 3});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    advance(200ms);
    advance(400ms);
    ASSERT_EQ(collect().size(), 2U) << "two probes, both unanswered";
    peer_.set_window(100);
    receive(peer_.ack());  // the window opens
    EXPECT_FALSE(c->probing());
    EXPECT_TRUE(poll()->events.writable());
    ASSERT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    ASSERT_EQ(collect().size(), 1U);
    peer_.set_window(0);
    receive(peer_.ack());  // and closes on the data in flight
    EXPECT_FALSE(c->probing());
    advance(199ms);
    EXPECT_TRUE(collect().empty());
    advance(1ms);
    ASSERT_EQ(collect().size(), 1U) << "the RTO, 200 ms after the send: the probes never moved it";
    advance(400ms);
    ASSERT_EQ(collect().size(), 1U);
    advance(800ms);
    ASSERT_EQ(collect().size(), 1U);
    EXPECT_EQ(c->state(), aloe::tcp::State::Established) << "three resends unanswered: the two probes do not count";
    advance(1s);
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.timed_out());
    EXPECT_EQ(tcp_->counters().retransmits, 3U);
}

TEST_P(TcpProbes, AZeroWindowInTheSynAckStartsProbing) {
    peer_.set_window(0);
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_TRUE(c->probing()) << "the SYN-ACK is the ACK that emptied the queue";
    advance(200ms);
    const auto probe = collect();
    ASSERT_EQ(probe.size(), 1U);
    EXPECT_EQ(probe[0].tcp->sequence, aloe::wire::TcpSequence{c->acknowledged().value - 1U});
    EXPECT_EQ(tcp_->counters().zero_window_probes, 1U);
}

TEST_P(TcpProbes, ACloseWhileProbingHoldsTheFinUntilTheWindowOpens) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    c->shutdown_write();
    EXPECT_EQ(c->state(), aloe::tcp::State::FinWait1);
    EXPECT_TRUE(c->probing()) << "the FIN waits in the queue for the window: the probes go on";
    EXPECT_EQ(c->committed(), c->acknowledged() + 1U) << "the queued FIN has its sequence number";
    EXPECT_EQ(c->unacknowledged(), 1U) << "the committed sequence includes the FIN";
    EXPECT_EQ(c->in_flight(), 0U) << "the queued FIN has not been submitted";
    EXPECT_TRUE(collect().empty()) << "no FIN into a zero window";
    advance(200ms);
    const auto probe = collect();
    ASSERT_EQ(probe.size(), 1U);
    EXPECT_FALSE(probe[0].tcp->flags.has(TcpFlag::Fin)) << "a probe, not the FIN";
    EXPECT_EQ(tcp_->counters().zero_window_probes, 1U);
    peer_.set_window(65535);
    receive(peer_.ack());
    EXPECT_FALSE(c->probing());
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    EXPECT_TRUE(fin[0].tcp->flags.has(TcpFlag::Fin)) << "the ACK that opened the window sent the FIN";
    EXPECT_EQ(c->in_flight(), 1U) << "submission puts the FIN in flight";
    receive(peer_.ack(fin[0]));
    EXPECT_EQ(c->state(), aloe::tcp::State::FinWait2);
    EXPECT_EQ(tcp_->counters().retransmits, 0U) << "the FIN's first send is no retransmission";
}

TEST_P(TcpProbes, AfterATimeoutTheAckOfTheDataLeavesAHeldFinToTheWindow) {
    peer_.set_window(100);
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    ASSERT_EQ(collect().size(), 1U);
    c->shutdown_write();
    EXPECT_TRUE(collect().empty()) << "the FIN does not fit behind the data: it waits, unsent";
    advance(200ms);
    const auto resent = collect();
    ASSERT_EQ(resent.size(), 1U) << "the timeout's resend of the data, which starts the loss episode";
    EXPECT_FALSE(resent[0].tcp->flags.has(TcpFlag::Fin));
    peer_.set_window(0);
    receive(peer_.ack(resent[0]));  // the data is acknowledged while the FIN still waits
    EXPECT_TRUE(collect().empty()) << "the next head is the FIN that never left: no FIN into a zero window";
    EXPECT_TRUE(c->probing());
    peer_.set_window(65535);
    receive(peer_.ack());
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    EXPECT_TRUE(fin[0].tcp->flags.has(TcpFlag::Fin)) << "the ACK that opened the window sent the FIN";
}

TEST_P(TcpProbes, AcksAtAZeroWindowDoNotFastRetransmitAHeldFin) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    c->shutdown_write();
    for (int repeat = 0; repeat < 3; ++repeat) {
        receive(peer_.ack());
    }
    EXPECT_TRUE(collect().empty()) << "nothing is in flight, so the peer's ACKs are no duplicates";
    EXPECT_EQ(tcp_->counters().fast_retransmits, 0U);
    EXPECT_TRUE(c->probing());
}

TEST_P(TcpProbesRefusing, ARefusedProbeCountsAndTheIntervalDoublesAllTheSame) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    const std::uint64_t refused = tcp_->counters().send_refused;
    refuse();
    advance(200ms);
    EXPECT_EQ(tcp_->counters().send_refused, refused + 1U);
    EXPECT_EQ(tcp_->counters().zero_window_probes, 0U);
    EXPECT_TRUE(c->probing());
    allow();
    std::ignore = collect();
    advance(399ms);
    EXPECT_TRUE(collect().empty());
    advance(1ms);
    EXPECT_EQ(collect().size(), 1U) << "400 ms after the refused probe";
    EXPECT_EQ(tcp_->counters().zero_window_probes, 1U);
}

TEST_P(TcpProbesRefusing, AHeldFinRefusedWhenTheWindowOpensWaitsForTx) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    c->shutdown_write();
    EXPECT_TRUE(c->probing()) << "the FIN waits for the window, not for the device";
    refuse();
    peer_.set_window(65535);
    receive(peer_.ack());
    EXPECT_FALSE(c->probing()) << "the window opened and the FIN awaits local submission";
    allow();
    std::ignore = collect();
    advance(1ms);
    const auto resent = collect();
    ASSERT_EQ(resent.size(), 1U);
    EXPECT_TRUE(resent[0].tcp->flags.has(TcpFlag::Fin));
    EXPECT_EQ(c->retransmit_count(), 0U);
    EXPECT_EQ(c->rto(), 200ms);
    EXPECT_EQ(tcp_->counters().zero_window_probes, 0U);
}

TEST_P(TcpProbes, AZeroFieldFromAScalingPeerIsProbed) {
    peer_.set_window_scale(7);
    peer_.set_window(512);
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.set_window(0);
    receive(peer_.ack());
    EXPECT_TRUE(c->probing());
    advance(200ms);
    EXPECT_EQ(collect().size(), 1U) << "the probe";
    EXPECT_EQ(tcp_->counters().zero_window_probes, 1U);
    peer_.set_window(1);
    receive(peer_.ack());
    EXPECT_FALSE(c->probing());
    EXPECT_EQ(c->writable_bytes(), 128U) << "a field of 1 under shift 7";
}
