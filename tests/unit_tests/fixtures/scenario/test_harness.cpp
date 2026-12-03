#include <aloe/core>
#include <aloe/frames>
#include <aloe/scenario>
#include <aloe/wire>
#include <chrono>
#include <cstddef>
#include <vector>

#include <gtest/gtest.h>

namespace {

    using namespace std::chrono_literals;
    using aloe::scenario::Harness;
    using aloe::scenario::HarnessConfig;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using TimePoint = aloe::core::TimePoint;

    /// The peer's SYN towards the harness's listen port, built from its configuration.
    std::vector<std::byte> peer_syn(const HarnessConfig& config) {
        return aloe::frames::tcp_frame({.destination_mac  = config.stack_mac,
                                        .source_mac       = config.peer_mac,
                                        .source           = config.peer_address,
                                        .destination      = config.stack_address,
                                        .source_port      = config.peer_port,
                                        .destination_port = config.stack_port,
                                        .sequence         = config.peer_isn,
                                        .flags            = TcpFlags{TcpFlag::Syn},
                                        .mss              = 1460},
                                       {});
    }

    class HarnessTest : public ::testing::TestWithParam<aloe::fabric::EmulatedOffloads> {};

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             HarnessTest,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums));

}  // namespace

TEST_P(HarnessTest, ASynGetsASynAckWithGoodChecksums) {
    HarnessConfig config;
    config.offloads = GetParam();
    Harness harness{config};
    ASSERT_TRUE(harness.tcp().listen(config.stack_port).has_value());
    harness.inject(peer_syn(config), TimePoint{});
    harness.flush(TimePoint{});
    const auto collected = harness.collect();
    ASSERT_EQ(collected.size(), 1);
    ASSERT_TRUE(collected[0].frame.tcp.has_value());
    EXPECT_EQ(collected[0].frame.tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
    EXPECT_EQ(collected[0].frame.tcp->acknowledgement, config.peer_isn + 1);
    EXPECT_TRUE(collected[0].ipv4_checksum_ok);
    EXPECT_TRUE(collected[0].tcp_checksum_ok);
    EXPECT_TRUE(harness.collect().empty()) << "collected once";
}

TEST_P(HarnessTest, StepFiresTheWheelAndTheRetransmitComesOut) {
    HarnessConfig config;
    config.offloads = GetParam();
    Harness harness{config};
    ASSERT_TRUE(harness.tcp().listen(config.stack_port).has_value());
    harness.inject(peer_syn(config), TimePoint{});
    harness.flush(TimePoint{});
    ASSERT_EQ(harness.collect().size(), 1);
    TimePoint now{};
    for (int tick = 0; tick < 999; ++tick) {
        now += 1ms;
        harness.step(now);
        harness.flush(now);
        ASSERT_TRUE(harness.collect().empty()) << "nothing before one second, at tick " << tick;
    }
    now += 1ms;
    harness.step(now);
    harness.flush(now);
    const auto collected = harness.collect();
    ASSERT_EQ(collected.size(), 1) << "the SYN-ACK again at one second";
    EXPECT_EQ(collected[0].frame.tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
    EXPECT_EQ(harness.tcp().counters().retransmits, 1);
}

TEST_P(HarnessTest, StepHandsTheStackAFrameTheFabricDelivers) {
    HarnessConfig config;
    config.offloads = GetParam();
    Harness harness{config};
    ASSERT_TRUE(harness.tcp().listen(config.stack_port).has_value());
    harness.peer_port().set_impairment({.delay = 5ms});
    harness.inject(peer_syn(config), TimePoint{});
    harness.flush(TimePoint{});
    ASSERT_TRUE(harness.collect().empty()) << "the SYN is still on the fabric";
    const TimePoint due = TimePoint{} + 5ms;
    harness.step(due);
    harness.flush(due);
    const auto collected = harness.collect();
    ASSERT_EQ(collected.size(), 1) << "the SYN-ACK in the step the SYN arrives";
    EXPECT_EQ(collected[0].frame.tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
}

TEST_P(HarnessTest, TheArpCacheOutlivesAnyScript) {
    // `net::Ipv4` exposes no config accessor; the lifetimes show through behaviour: five minutes in, past the
    // cache's default 60 s reachable and 120 s expiry, a reply still needs no ARP request.
    HarnessConfig config;
    config.offloads = GetParam();
    Harness harness{config};
    EXPECT_EQ(harness.wheel().resolution(), 1ms);
    ASSERT_TRUE(harness.tcp().listen(config.stack_port).has_value());
    const TimePoint later = TimePoint{} + std::chrono::minutes{5};
    harness.step(later);
    harness.inject(peer_syn(config), later);
    harness.flush(later);
    const auto collected = harness.collect();
    ASSERT_EQ(collected.size(), 1);
    EXPECT_EQ(collected[0].frame.tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
    EXPECT_EQ(harness.ip().counters().arp_requests_sent, 0);
    EXPECT_EQ(harness.ip().counters().send_unresolved, 0);
}

TEST_P(HarnessTest, TheStaticHarnessNamesThePeerInItsTable) {
    // The static brick has no `learn`: the peer is the one entry of its table, so the SYN-ACK goes to the peer's MAC
    // with no request and nothing unresolved.
    HarnessConfig config;
    config.offloads = GetParam();
    aloe::scenario::StaticHarness harness{config};
    ASSERT_TRUE(harness.tcp().listen(config.stack_port).has_value());
    harness.inject(peer_syn(config), TimePoint{});
    harness.flush(TimePoint{});
    const auto collected = harness.collect();
    ASSERT_EQ(collected.size(), 1);
    ASSERT_TRUE(collected[0].frame.tcp.has_value());
    EXPECT_EQ(collected[0].frame.tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
    EXPECT_EQ(collected[0].frame.ethernet.destination, config.peer_mac);
    EXPECT_EQ(harness.ip().counters().arp_requests_sent, 0);
    EXPECT_EQ(harness.ip().counters().send_unresolved, 0);
}

TEST(Harness, ConfiguredAppliesTheScriptsTcpOptions) {
    const auto script = aloe::scenario::parse_script("--tcp_rto_min_ms=5\n--tcp_data_retries=3\n--tcp_timestamps=0\n"
                                                     "0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    const HarnessConfig config = aloe::scenario::configured(HarnessConfig{}, *script);
    EXPECT_EQ(config.tcp.rto_min, 5ms);
    EXPECT_EQ(config.tcp.data_retries, 3);
    EXPECT_FALSE(config.tcp.timestamps);
    EXPECT_EQ(config.tcp.rto_max, aloe::tcp::TcpConfig{}.rto_max) << "untouched";
}

TEST(Harness, ConfiguredAppliesTheReceiveSideLines) {
    const auto script = aloe::scenario::parse_script(
        "--tcp_receive_segments=64\n--tcp_receive_window=100000\n--tcp_sack=0\n--tcp_window_scaling=0\n"
        "--tcp_delayed_ack_ms=40\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    const HarnessConfig config = aloe::scenario::configured(HarnessConfig{}, *script);
    EXPECT_EQ(config.tcp.receive_segments, 64U);
    EXPECT_EQ(config.tcp.receive_window, 100000U);
    EXPECT_FALSE(config.tcp.sack);
    EXPECT_FALSE(config.tcp.window_scaling);
    EXPECT_EQ(config.tcp.delayed_ack, 40ms);
}

TEST(Harness, ConfiguredAppliesTheTailProbeAllowance) {
    const auto script = aloe::scenario::parse_script(
        "--tcp_tail_probe_ack_delay_ms=500\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.tail_probe_ack_delay, 500ms);
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.tail_probe_ack_delay, 40ms) << "untouched";
}

TEST(Harness, ConfiguredAppliesTheChallengeAckInterval) {
    const auto script = aloe::scenario::parse_script(
        "--tcp_challenge_ack_interval_ms=0\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.challenge_ack_interval, 0ms);
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.challenge_ack_interval, 500ms) << "untouched";
}

TEST(Harness, ConfiguredAppliesTheMinPeerMss) {
    const auto script =
        aloe::scenario::parse_script("--tcp_min_peer_mss=600\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.min_peer_mss, 600U);
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.min_peer_mss, 48U) << "untouched";
}

TEST(Harness, ConfiguredAppliesTheReleasedRetries) {
    const auto script =
        aloe::scenario::parse_script("--tcp_released_retries=3\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.released_retries, 3U);
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.released_retries, 8U) << "untouched";
}

TEST(Harness, ConfiguredAppliesTheFinWait2Timeout) {
    const auto script =
        aloe::scenario::parse_script("--tcp_fin_wait2_timeout_ms=1000\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.fin_wait2_timeout, std::chrono::seconds{1});
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.fin_wait2_timeout, std::chrono::seconds{60})
        << "untouched";
}

TEST(Harness, ConfiguredAppliesTheTimeWait) {
    const auto script =
        aloe::scenario::parse_script("--tcp_time_wait_ms=2000\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.time_wait, std::chrono::seconds{2});
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.time_wait, std::chrono::seconds{60})
        << "untouched";
}

TEST(Harness, ConfiguredAppliesTheKeepaliveIdle) {
    const auto script =
        aloe::scenario::parse_script("--tcp_keepalive_idle_ms=1000\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.keepalive_idle, std::chrono::seconds{1});
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.keepalive_idle, aloe::core::Duration::zero())
        << "untouched: off";
}

TEST(Harness, ConfiguredAppliesTheKeepaliveInterval) {
    const auto script =
        aloe::scenario::parse_script("--tcp_keepalive_interval_ms=500\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.keepalive_interval,
              std::chrono::milliseconds{500});
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.keepalive_interval, std::chrono::seconds{75})
        << "untouched";
}

TEST(Harness, ConfiguredAppliesTheKeepaliveProbes) {
    const auto script =
        aloe::scenario::parse_script("--tcp_keepalive_probes=2\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *script).tcp.keepalive_probes, 2U);
    const auto plain = aloe::scenario::parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(aloe::scenario::configured(HarnessConfig{}, *plain).tcp.keepalive_probes, 9U) << "untouched";
}

TEST(Harness, BothPoliciesBuild) {
    aloe::scenario::NoCongestionHarness harness{HarnessConfig{}};
    EXPECT_EQ(harness.tcp().capacity(), aloe::tcp::TcpConfig{}.connections);
}
