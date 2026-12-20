#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/net>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <tuple>
#include <utility>

#include <gtest/gtest.h>
#include <tcp_fixture.hpp>

namespace {
    using namespace std::chrono_literals;
    using aloe::frames::icmp_error_frame;
    using aloe::frames::pattern;
    using aloe::tcp::State;
    using aloe::wire::TcpFlag;
    using TcpIcmp         = aloe::testing::TcpFixture;
    using TcpIcmpRefusing = aloe::testing::TcpRefusingFixture;
    using TcpIcmpHeld     = aloe::testing::TcpHeldFixture;
    using Ip              = aloe::net::Ipv4<aloe::fabric::Port, aloe::net::LearnedNeighbours, true>;
    using ExplicitTcp = aloe::tcp::Stack<Ip, aloe::tcp::NewReno, aloe::tcp::FailFastIcmpErrors, aloe::tcp::FixedMtu>;
    static_assert(std::same_as<ExplicitTcp::MtuPolicy, aloe::tcp::FixedMtu>);
    static_assert(std::same_as<aloe::tcp::Stack<Ip, aloe::tcp::NewReno, aloe::tcp::FailFastIcmpErrors>, ExplicitTcp>);
    static_assert(std::same_as<ExplicitTcp::IcmpPolicy, aloe::tcp::FailFastIcmpErrors>);
    static_assert(std::same_as<ExplicitTcp::ConnectionType,
                               aloe::tcp::Connection<Ip, aloe::tcp::NewReno, aloe::tcp::FailFastIcmpErrors>>);
    static_assert(std::same_as<ExplicitTcp::EventType,
                               aloe::tcp::ConnectionEvent<Ip, aloe::tcp::NewReno, aloe::tcp::FailFastIcmpErrors>>);

    struct KeepEstablishedOnHostUnreachable {
        static constexpr bool enabled = true;

        [[nodiscard]] static constexpr bool terminates(const State state, const aloe::net::Ipv4Error& error) noexcept {
            return state != State::Established || error.type != aloe::wire::IcmpType::DestinationUnreachable ||
                   error.code != std::to_underlying(aloe::wire::UnreachableCode::Host);
        }
    };
    static_assert(aloe::tcp::IsIcmpErrorPolicy<KeepEstablishedOnHostUnreachable>);
    static_assert(!aloe::tcp::IsIcmpErrorPolicy<aloe::tcp::NewReno>);
    using TcpSelectiveIcmp =
        aloe::testing::BasicTcpFixture<aloe::net::LearnedNeighbours, KeepEstablishedOnHostUnreachable>;
    using TcpIgnoreIcmp = aloe::testing::BasicTcpFixture<aloe::net::LearnedNeighbours, aloe::tcp::IgnoreIcmpErrors>;
    using Ignoring      = aloe::tcp::Stack<Ip, aloe::tcp::NewReno, aloe::tcp::IgnoreIcmpErrors>;
    static_assert(
        std::same_as<Ignoring,
                     aloe::tcp::Stack<Ip, aloe::tcp::NewReno, aloe::tcp::IgnoreIcmpErrors, aloe::tcp::FixedMtu>>);
    static_assert(!Ignoring::handles_icmp_errors);
    static_assert(sizeof(aloe::tcp::detail::ControlBlock<Ignoring>) <
                  sizeof(aloe::tcp::detail::ControlBlock<ExplicitTcp>));
    static_assert(sizeof(aloe::tcp::detail::Transmitter<Ignoring>::SentNode) <
                  sizeof(aloe::tcp::detail::Transmitter<ExplicitTcp>::SentNode));
    const auto modes =
        ::testing::Values(aloe::fabric::EmulatedOffloads::None, aloe::fabric::EmulatedOffloads::Checksums);
    INSTANTIATE_TEST_SUITE_P(Offloads, TcpIcmp, modes, aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads, TcpIcmpRefusing, modes, aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads, TcpIcmpHeld, modes, aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads, TcpSelectiveIcmp, modes, aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads, TcpIgnoreIcmp, modes, aloe::testing::offloads_name);

    constexpr aloe::frames::IcmpErrorSpec unreachable{.destination_mac = aloe::testing::stack_mac,
                                                      .source_mac      = aloe::testing::harness_mac,
                                                      .source          = aloe::testing::gateway_ip,
                                                      .destination     = aloe::testing::stack_ip,
                                                      .type            = aloe::wire::IcmpType::DestinationUnreachable,
                                                      .code            = 1};
}  // namespace

TEST_P(TcpIgnoreIcmp, EvenAParsedReportCannotEndTheConnectOrDataFlight) {
    const auto opened =
        tcp_->connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}, now_);
    ASSERT_TRUE(opened);
    auto* c        = *opened;
    const auto syn = collect();
    ASSERT_EQ(syn.size(), 1U);
    receive(icmp_error_frame(unreachable, syn[0]));
    ASSERT_EQ(ip_.errors().size(), 1U) << "the IP brick may still collect errors for other transports";
    EXPECT_FALSE(tcp_->apply_error(ip_.errors().front(), now_));
    EXPECT_EQ(c->state(), State::SynSent);
    EXPECT_FALSE(poll());
    EXPECT_EQ(wheel_.pending(), 1U);
    receive(peer_.syn_ack(syn[0]));
    ASSERT_EQ(c->state(), State::Established);
    ASSERT_TRUE(poll());
    ASSERT_EQ(c->try_send(pattern(100)), 100U);
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    const auto original_mss = c->payload_mss();
    auto mtu                = unreachable;
    mtu.code                = 4;
    mtu.mtu                 = 96;
    receive(icmp_error_frame(mtu, sent[0]));
    EXPECT_EQ(c->state(), State::Established);
    EXPECT_EQ(c->payload_mss(), original_mss);
    EXPECT_FALSE(c->icmp_error());
    EXPECT_FALSE(poll());
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(c->unacknowledged(), 100U);
    EXPECT_EQ(tcp_->counters().icmp_errors, 0U);
    receive(peer_.ack(sent[0]));
    EXPECT_EQ(c->unacknowledged(), 0U);
    c->release();
}

TEST_P(TcpSelectiveIcmp, ThePolicyCanKeepAnEstablishedStreamAndStillRejectTheNextOpen) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(pattern(100)), 100U);
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    receive(icmp_error_frame(unreachable, sent[0]));
    EXPECT_EQ(c->state(), State::Established);
    EXPECT_FALSE(c->icmp_error());
    EXPECT_FALSE(poll());
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(tcp_->counters().icmp_ends, 0U);
    receive(peer_.ack(sent[0]));
    EXPECT_EQ(c->unacknowledged(), 0U);
    c->release();
    std::ignore = collect();

    const auto opened = tcp_->connect({.address = aloe::testing::harness_ip, .port = 7}, now_);
    ASSERT_TRUE(opened);
    const auto syn = collect();
    ASSERT_EQ(syn.size(), 1U);
    receive(icmp_error_frame(unreachable, syn[0]));
    const auto event = poll();
    ASSERT_TRUE(event && event->events.unreachable());
    EXPECT_EQ(tcp_->counters().icmp_ends, 1U);
    (*opened)->release();
}

TEST_P(TcpIcmp, TheRouterReportEndsAnActiveOpenWithoutAReset) {
    const auto opened = tcp_->connect({.address = aloe::testing::harness_ip, .port = 7}, now_);
    ASSERT_TRUE(opened);
    const auto syn = collect();
    ASSERT_EQ(syn.size(), 1U);
    const auto error = icmp_error_frame(unreachable, syn[0]);
    receive(error);
    const auto event = poll();
    ASSERT_TRUE(event);
    EXPECT_EQ(event->events, aloe::stream::Events{aloe::stream::Event::Unreachable});
    EXPECT_EQ((*opened)->state(), State::Closed);
    ASSERT_TRUE((*opened)->icmp_error());
    EXPECT_EQ((*opened)->icmp_error()->reporter, aloe::testing::gateway_ip);
    EXPECT_EQ(tcp_->table_size(), 0U);
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_TRUE(collect().empty());
    receive(error);
    EXPECT_FALSE(poll());
    EXPECT_EQ(tcp_->counters().icmp_no_connection, 1U);
    (*opened)->release();
    auto* fresh = open_passive(peer_);
    ASSERT_NE(fresh, nullptr);
    EXPECT_FALSE(fresh->icmp_error());
}

TEST_P(TcpIcmp, FragmentationNeededReportsTheMtuAndPreservesUnreadData) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->payload_mss(), 1460U);
    receive(peer_.data(pattern(20)));
    ASSERT_TRUE(poll());
    ASSERT_EQ(c->try_send(pattern(1400)), 1400U);
    const auto out = collect();
    ASSERT_EQ(out.size(), 1U);
    auto report = unreachable;
    report.code = 4;
    report.mtu  = 1200;
    receive(icmp_error_frame(report, out[0]));
    const auto event = poll();
    ASSERT_TRUE(event && event->events.unreachable());
    EXPECT_FALSE(event->events.closed());
    EXPECT_EQ(c->state(), State::Closed);
    ASSERT_TRUE(c->icmp_error());
    EXPECT_EQ(c->icmp_error()->mtu, 1200U);
    EXPECT_EQ(c->payload_mss(), 1460U);
    EXPECT_EQ(tcp_->advertised_mss(), 1460U);
    EXPECT_EQ(c->icmp_error()->code, 4U);
    EXPECT_EQ(tcp_->counters().icmp_fragmentation_needed, 1U);
    EXPECT_EQ(c->unread().size_bytes(), 20U);
    EXPECT_EQ(c->queued_segments(), 0U);
    const auto rst = collect();
    ASSERT_EQ(rst.size(), 1U);
    EXPECT_TRUE(aloe::testing::is_flags(rst[0], {TcpFlag::Rst, TcpFlag::Ack}));
    c->release();
    EXPECT_EQ(tcp_->slots_in_use(), 0U);

    auto* fresh = open_passive(peer_);
    ASSERT_NE(fresh, nullptr);
    EXPECT_EQ(fresh->payload_mss(), 1460U) << "a reported path MTU does not carry over into a new connection";
    fresh->release();
}

TEST_P(TcpIcmp, OnlyASubmittedOutstandingStartCanEndTheConnection) {
    peer_.set_sack_permitted(true);
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(pattern(100)), 100U);
    ASSERT_EQ(c->try_send(pattern(100)), 100U);
    auto data = collect();
    ASSERT_EQ(data.size(), 2U);
    const auto first = data[0].tcp->sequence;
    const std::array blocks{
        aloe::wire::TcpSackBlock{.first = first + 100, .end = first + 200}
    };
    receive(peer_.sack(first, blocks));
    receive(icmp_error_frame(unreachable, data[1]));
    auto inside = data[0];
    aloe::wire::store_be32(std::span{inside.l4}.subspan(4, 4), (first + 1).value);
    receive(icmp_error_frame(unreachable, inside));
    EXPECT_EQ(c->state(), State::Established);
    receive(peer_.ack(data[1]));
    receive(icmp_error_frame(unreachable, data[0]));
    EXPECT_EQ(c->state(), State::Established);
    EXPECT_EQ(tcp_->counters().icmp_not_outstanding, 3U);
}

TEST_P(TcpIcmp, AReportForASynAckFreesTheHalfOpenSlot) {
    ASSERT_TRUE(tcp_->listen(aloe::testing::tcp_listen_port));
    receive(peer_.syn());
    const auto syn_ack = collect();
    ASSERT_EQ(syn_ack.size(), 1U);
    receive(icmp_error_frame(unreachable, syn_ack[0]));
    EXPECT_EQ(tcp_->counters().handshakes_failed, 1U);
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_FALSE(poll());
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpIcmp, ReleasedFinEndsSilentlyAndTimeWaitIgnoresOldReports) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    c->release();
    receive(icmp_error_frame(unreachable, fin[0]));
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    EXPECT_EQ(tcp_->counters().released_unreachable, 1U);
    EXPECT_FALSE(poll());
    ASSERT_EQ(collect().size(), 1U);
    aloe::frames::TcpPeer second{aloe::testing::peer_spec(40001), aloe::wire::TcpSequence{5000}};
    auto* other = open_passive(second);
    ASSERT_NE(other, nullptr);
    other->shutdown_write();
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    second.see(sent[0]);
    receive(second.fin());
    ASSERT_EQ(other->state(), State::TimeWait);
    receive(icmp_error_frame(unreachable, sent[0]));
    EXPECT_EQ(tcp_->counters().icmp_time_wait, 1U);
    EXPECT_EQ(other->state(), State::TimeWait);
}

TEST_P(TcpIcmpRefusing, ARefusedTrimDoesNotPublishANewStart) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(pattern(100)), 100U);
    auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    const auto tail = sent[0].tcp->sequence + 20;
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), tail));
    refuse();
    advance(200ms);
    aloe::wire::store_be32(std::span{sent[0].l4}.subspan(4, 4), tail.value);
    const auto error = icmp_error_frame(unreachable, sent[0]);
    receive(error);
    ASSERT_EQ(c->state(), State::Established);
    EXPECT_EQ(tcp_->counters().icmp_not_outstanding, 1U);
    allow();
    advance(1ms);
    const auto retry = collect();
    ASSERT_EQ(retry.size(), 1U);
    receive(error);
    EXPECT_EQ(c->state(), State::Established) << "the original quote still names the wrong datagram";
    receive(icmp_error_frame(unreachable, retry[0]));
    EXPECT_EQ(c->state(), State::Closed);
}

TEST_P(TcpIcmpHeld, ASubmittedTrimmedCopyCountsAfterItsLoanReturns) {
    configure_tcp({.retransmit_defers = 0});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(pattern(100)), 100U);
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), sent[0].tcp->sequence + 20));
    advance(200ms);
    const auto copy = collect();
    ASSERT_EQ(copy.size(), 1U);
    return_loans();
    receive(icmp_error_frame(unreachable, copy[0]));
    EXPECT_EQ(c->state(), State::Closed);
    std::ignore = collect();
    return_loans();
}

TEST_P(TcpIcmp, ADelayedQuoteOfAPureAckCannotEndTheNextSend) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(pattern(10)));
    const auto ack = collect();
    ASSERT_EQ(ack.size(), 1U);
    ASSERT_TRUE(aloe::testing::is_flags(ack[0], {TcpFlag::Ack}));
    ASSERT_TRUE(aloe::frames::tcp_payload(ack[0]).empty());
    const auto report = icmp_error_frame(unreachable, ack[0]);

    ASSERT_EQ(c->try_send(pattern(100)), 100U);
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    ASSERT_EQ(sent[0].tcp->sequence, ack[0].tcp->sequence);
    ASSERT_NE(sent[0].ipv4->total_length, ack[0].ipv4->total_length);
    receive(report);
    ASSERT_EQ(ip_.errors().size(), 1U);
    auto reused_id           = ip_.errors().front();
    reused_id.identification = sent[0].ipv4->identification;
    tcp_->apply_error(reused_id, now_);
    EXPECT_EQ(tcp_->counters().icmp_not_outstanding, 2U) << "the length still differs if the IPv4 ID wraps";
    EXPECT_EQ(tcp_->counters().icmp_ends, 0U);
    EXPECT_EQ(c->state(), State::Established);
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpIcmp, AnAckAndAFinCanHaveTheSameSequenceAndLength) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(pattern(10)));
    const auto ack = collect();
    ASSERT_EQ(ack.size(), 1U);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    ASSERT_EQ(ack[0].tcp->sequence, fin[0].tcp->sequence);
    ASSERT_EQ(ack[0].ipv4->total_length, fin[0].ipv4->total_length);
    ASSERT_NE(ack[0].ipv4->identification, fin[0].ipv4->identification);
    receive(icmp_error_frame(unreachable, ack[0]));
    EXPECT_EQ(c->state(), State::FinWait1);
    receive(icmp_error_frame(unreachable, fin[0]));
    EXPECT_EQ(c->state(), State::Closed);
    EXPECT_EQ(tcp_->counters().icmp_not_outstanding, 1U);
}
