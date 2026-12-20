#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/scenario>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

    using namespace std::chrono_literals;
    using aloe::scenario::Failure;
    using aloe::scenario::Harness;
    using aloe::scenario::HarnessConfig;
    using aloe::scenario::parse_script;
    using aloe::scenario::Runner;
    using aloe::scenario::RunnerConfig;

    constexpr std::string_view listen_preamble = "0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                                 "+0 setsockopt(3, SOL_SOCKET, SO_REUSEADDR, [1], 4) = 0\n"
                                                 "+0 bind(3, ..., ...) = 0\n"
                                                 "+0 listen(3, 1) = 0\n";

    /// Parses and runs `text` on a fresh harness in the given checksum mode, over the given harness and runner types.
    template <typename HarnessT, typename RunnerT>
    std::expected<void, Failure>
    run_text_over(const std::string& text,
                  const aloe::fabric::EmulatedOffloads offloads = aloe::fabric::EmulatedOffloads::None,
                  const RunnerConfig& runner_config             = {},
                  HarnessConfig config                          = {}) {
        const auto script = parse_script(text);
        EXPECT_TRUE(script.has_value()) << script.error().message;
        if (!script) {
            return std::unexpected{
                Failure{.line = script.error().line, .message = script.error().message}
            };
        }
        config.offloads = offloads;
        HarnessT harness{config};
        RunnerT runner{harness, *script, runner_config};
        return runner.run();
    }

    std::expected<void, Failure>
    run_text(const std::string& text,
             const aloe::fabric::EmulatedOffloads offloads = aloe::fabric::EmulatedOffloads::None,
             const RunnerConfig& runner_config             = {},
             const HarnessConfig& config                   = {}) {
        return run_text_over<Harness, Runner>(text, offloads, runner_config, config);
    }

    std::expected<void, Failure> run_text_without_congestion(const std::string& text,
                                                             const aloe::fabric::EmulatedOffloads offloads) {
        return run_text_over<aloe::scenario::NoCongestionHarness, aloe::scenario::NoCongestionRunner>(
            text, offloads, {}, {});
    }

    bool mentions(const std::expected<void, Failure>& result, const std::string_view word) {
        return !result.has_value() && result.error().message.find(word) != std::string_view::npos;
    }

    class RunnerTest : public ::testing::TestWithParam<aloe::fabric::EmulatedOffloads> {};

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             RunnerTest,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums));

}  // namespace

TEST_P(RunnerTest, AnExpectedSegmentWithinItsWindowPasses) {
    const auto result = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, TheRetransmitComesAtPlusOne) {
    const auto result = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                "+0 > S. 0:0(0) ack 1 <mss 1460>\n"
                                                                "+1 > S. 0:0(0) ack 1 <mss 1460>\n"
                                                                "+2 > S. 0:0(0) ack 1 <mss 1460>\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, ASegmentThatComesEarlyFails) {
    const auto result = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                "+0 > S. 0:0(0) ack 1 <mss 1460>\n"
                                                                "+2 > S. 0:0(0) ack 1 <mss 1460>\n",
                                 GetParam());
    EXPECT_TRUE(mentions(result, "early")) << (result ? "passed" : result.error().message);
    EXPECT_EQ(result.error().line, 7);
}

TEST_P(RunnerTest, AMissingSegmentFails) {
    const auto result = run_text(std::string{listen_preamble} + "+0 > S. 0:0(0) ack 1 <mss 1460>\n", GetParam());
    EXPECT_TRUE(mentions(result, "missing")) << (result ? "passed" : result.error().message);
    EXPECT_EQ(result.error().line, 5);
}

TEST_P(RunnerTest, AMismatchNamesTheFieldAndBothSegments) {
    const auto result = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                "+0 > S 0:0(0) <mss 1460>\n",
                                 GetParam());
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(mentions(result, "flags differ")) << result.error().message;
    EXPECT_TRUE(mentions(result, "> S 0:0(0) <mss 1460>")) << result.error().message;
    EXPECT_TRUE(mentions(result, "> S. 0:0(0) ack 1 win 65535 <mss 1460>")) << result.error().message;
    EXPECT_EQ(result.error().line, 6);
}

TEST_P(RunnerTest, TheQueueSurvivesAnInboundLineBetweenTwoOutboundLines) {
    const auto result = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                "+0 < . 1:1(0) ack 1 win 65535\n"
                                                                "+0 > S. 0:0(0) ack 1 <mss 1460>\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, AnUnexpectedSegmentAtTheEndFails) {
    const auto result = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n", GetParam());
    EXPECT_TRUE(mentions(result, "unexpected")) << (result ? "passed" : result.error().message);
    EXPECT_TRUE(mentions(result, "> S. 0:0(0) ack 1 win 65535 <mss 1460>"));
}

TEST_P(RunnerTest, AnAbsoluteTimeGoingBackwardsFails) {
    const auto result = run_text(std::string{listen_preamble} + "0.5 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                "0.5 > S. 0:0(0) ack 1 <mss 1460>\n"
                                                                "0.2 < . 1:1(0) ack 1 win 65535\n",
                                 GetParam());
    EXPECT_TRUE(mentions(result, "backwards")) << (result ? "passed" : result.error().message);
    EXPECT_EQ(result.error().line, 7);
}

TEST_P(RunnerTest, AnAnyLineGivesUpAtTheBound) {
    const auto result = run_text(
        std::string{listen_preamble} + "* > S. 0:0(0) ack 1 <mss 1460>\n", GetParam(), RunnerConfig{.any_bound = 2s});
    EXPECT_TRUE(mentions(result, "missing")) << (result ? "passed" : result.error().message);
    EXPECT_TRUE(mentions(result, "2.000000"));
}

TEST_P(RunnerTest, TheScriptsToleranceOverridesTheRunners) {
    // The SYN-ACK retransmit lands at exactly one second; a window ending at 0.9 with a 200 ms tolerance admits it.
    const auto result = run_text("--tolerance_usecs=200000\n" + std::string{listen_preamble} +
                                     "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                     "+0 > S. 0:0(0) ack 1 <mss 1460>\n"
                                     "+0.9 > S. 0:0(0) ack 1 <mss 1460>\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, AnUnboundCallFailsWithItsName) {
    const auto result = run_text(
        "0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n+0 getsockopt(3, SOL_TCP, TCP_INFO, ..., ...) = 0\n", GetParam());
    EXPECT_TRUE(mentions(result, "getsockopt")) << (result ? "passed" : result.error().message);
    EXPECT_EQ(result.error().line, 2);
}

TEST_P(RunnerTest, ABadChecksumFailsEvenWhenEveryFieldMatches) {
    HarnessConfig config;
    config.offloads = GetParam();
    Harness harness{config};
    // A forged SYN-ACK from the stack's own port with a corrupted TCP checksum: every field a script would check is
    // right.
    const auto forged = aloe::frames::tcp_frame(
        {
            .destination_mac  = config.peer_mac,
            .source_mac       = config.stack_mac,
            .source           = config.stack_address,
            .destination      = config.peer_address,
            .source_port      = config.stack_port,
            .destination_port = config.peer_port,
            .sequence         = aloe::wire::TcpSequence{7000},
            .acknowledgement  = config.peer_isn + 1,
            .flags            = {aloe::wire::TcpFlag::Syn, aloe::wire::TcpFlag::Ack},
            .window           = 65535,
            .mss              = 1460,
            .checksums        = aloe::frames::Checksums::Wrong
    },
        {});
    auto packet = harness.stack_port().allocate(0);
    ASSERT_TRUE(packet.has_value());
    ASSERT_TRUE(aloe::frames::fill(*packet, forged));
    std::array<aloe::fabric::Packet, 1> burst{std::move(*packet)};
    ASSERT_EQ(harness.stack_port().transmit(0, burst), 1);

    const auto script = parse_script("+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n");
    ASSERT_TRUE(script.has_value());
    Runner runner{harness, *script};
    const auto result = runner.run();
    EXPECT_TRUE(mentions(result, "checksum")) << (result ? "passed" : result.error().message);
}

TEST_P(RunnerTest, AStarLineTakesASegmentAlreadyWaiting) {
    const auto at_once = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                 "* > S. 0:0(0) ack 1 <mss 1460>\n",
                                  GetParam());
    EXPECT_TRUE(at_once.has_value()) << at_once.error().message;
    // The SYN-ACK was sent at 0; the `*` line is reached at 0.5 and still takes it.
    const auto later = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                               "+0.5 < . 1:1(0) ack 1 win 65535\n"
                                                               "* > S. 0:0(0) ack 1 <mss 1460>\n",
                                GetParam());
    EXPECT_TRUE(later.has_value()) << later.error().message;
}

TEST_P(RunnerTest, AnInboundUrgFails) {
    const auto result =
        run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 urg 1 <mss 1460>\n", GetParam());
    EXPECT_TRUE(mentions(result, "inbound urg is not supported")) << (result ? "passed" : result.error().message);
    EXPECT_EQ(result.error().line, 5);
}

TEST_P(RunnerTest, InboundOptionsOutsideWholeWordsFail) {
    const auto result = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <sackOK>\n", GetParam());
    EXPECT_TRUE(mentions(result, "inbound options must be a multiple of 4 bytes; pad with nop"))
        << (result ? "passed" : result.error().message);
    EXPECT_EQ(result.error().line, 5);
}

TEST(RunnerFormat, PrefixesThePathAndLine) {
    EXPECT_EQ(aloe::scenario::format(Failure{.line = 12, .message = "missing: x"}, "tests/scenarios/tcp/a.pkt"),
              "tests/scenarios/tcp/a.pkt:12: missing: x");
}

namespace {

    constexpr std::string_view passive_open = "0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                              "+0 setsockopt(3, SOL_SOCKET, SO_REUSEADDR, [1], 4) = 0\n"
                                              "+0 bind(3, ..., ...) = 0\n"
                                              "+0 listen(3, 1) = 0\n"
                                              "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                              "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                              "+0 < . 1:1(0) ack 1 win 65535\n"
                                              "+0 accept(3, ..., ...) = 4\n";

}  // namespace

TEST_P(RunnerTest, PassiveOpenWithAcceptAndClose) {
    const auto result = run_text(std::string{passive_open} + "+0 close(4) = 0\n"
                                                             "+0 > F. 1:1(0) ack 1 win 65535\n"
                                                             "+0 < . 1:1(0) ack 2 win 65535\n"
                                                             "+0 < F. 1:1(0) ack 2 win 65535\n"
                                                             "+0 > . 2:2(0) ack 2 win 65534\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, CloseWithNothingUnreadSendsAFinAndFreesTheNumberAtOnce) {
    // The life-cycle design: "The descriptor's number is free at once, which removes one of the page's limits": the
    // number is taken again on the line after `close(4)`, while the FIN exchange is still open. A script drives one
    // four-tuple, which the closing connection still holds, so `socket` takes it rather than an `accept`.
    HarnessConfig config;
    config.offloads   = GetParam();
    const auto script = parse_script(std::string{passive_open} + "+0 close(4) = 0\n"
                                                                 "+0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 4\n"
                                                                 "+0 > F. 1:1(0) ack 1 win 65535\n"
                                                                 "+0 < . 1:1(0) ack 2 win 65535\n"
                                                                 "+0 < F. 1:1(0) ack 2 win 65535\n"
                                                                 "+0 > . 2:2(0) ack 2 win 65534\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    Harness harness{config};
    Runner runner{harness, *script};
    const auto result = runner.run();
    EXPECT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(harness.tcp().counters().resets_sent, 0) << "close(fd) is shutdown_write() then release(): no RST";
    EXPECT_EQ(harness.tcp().counters().connections_released, 1);
    EXPECT_EQ(harness.tcp().counters().connections_closed, 1);
}

TEST_P(RunnerTest, CloseWithBytesUnreadSendsAResetAndNoFin) {
    // Linux's close(2) with data unread (`__tcp_close`, RFC 2525 2.17): `release()` alone, a RST at SND.NXT and no FIN.
    // The slot and the four-tuple are free at once: the peer's SYN again, at the same stamp, is answered from the same
    // initial sequence number (the flow's keyed hash and a clock term that has not moved), and the number 4 is taken
    // again by the connection it opens.
    HarnessConfig config;
    config.offloads   = GetParam();
    const auto script = parse_script(std::string{passive_open} + "+0 < P. 1:6(5) ack 1 win 65535\n"
                                                                 "+0 > . 1:1(0) ack 6 win 65530\n"
                                                                 "+0 close(4) = 0\n"
                                                                 "+0 > R. 1:1(0) ack 6 win 65530\n"
                                                                 "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                 "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                                                 "+0 < . 1:1(0) ack 1 win 65535\n"
                                                                 "+0 accept(3, ..., ...) = 4\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    Harness harness{config};
    Runner runner{harness, *script};
    const auto result = runner.run();
    EXPECT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(harness.tcp().counters().resets_sent, 1);
    // In Established `release()` is the abort it always was: `release_resets_unread` counts only a close under way.
    EXPECT_EQ(harness.tcp().counters().release_resets_unread, 0);
    EXPECT_EQ(harness.tcp().counters().connections_released, 0);
    EXPECT_EQ(harness.tcp().slots_in_use(), 1) << "the new connection's alone";
}

TEST_P(RunnerTest, ActiveOpenWithConnect) {
    const auto result = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                 "+0 fcntl(3, F_SETFL, O_RDWR|O_NONBLOCK) = 0\n"
                                 "+0 connect(3, ..., ...) = -1 EINPROGRESS (Operation now in progress)\n"
                                 "+0 > S 0:0(0) win 65535 <mss 1460,sackOK,TS val 0 ecr 0,nop,wscale 3>\n"
                                 "+0 < S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                 "+0 > . 1:1(0) ack 1 win 65535\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, WriteSegmentsByThePeersMssAcrossInterleavedAcks) {
    const auto result = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                 "+0 bind(3, ..., ...) = 0\n"
                                 "+0 listen(3, 1) = 0\n"
                                 "+0 < S 0:0(0) win 65535 <mss 1000>\n"
                                 "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                 "+0 < . 1:1(0) ack 1 win 65535\n"
                                 "+0 accept(3, ..., ...) = 4\n"
                                 "+0 write(4, ..., 2500) = 2500\n"
                                 "+0 > P. 1:1001(1000) ack 1 win 65535\n"
                                 "+0 < . 1:1(0) ack 1001 win 65535\n"
                                 "+0 > P. 1001:2001(1000) ack 1 win 65535\n"
                                 "+0 < . 1:1(0) ack 2001 win 65535\n"
                                 "+0 > P. 2001:2501(500) ack 1 win 65535\n"
                                 "+0 < . 1:1(0) ack 2501 win 65535\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, ReadConsumesWhatArrivedAndEagainWhenNothingIs) {
    const auto result = run_text(std::string{passive_open} + "+0 < P. 1:1001(1000) ack 1 win 65535\n"
                                                             "+0 > . 1:1(0) ack 1001 win 64535\n"
                                                             "+0 read(4, ..., 1000) = 1000\n"
                                                             "+0 read(4, ..., 1000) = -1 EAGAIN\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, WriteBeyondTheWindowFailsWithTheCountAccepted) {
    const auto result = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                 "+0 bind(3, ..., ...) = 0\n"
                                 "+0 listen(3, 1) = 0\n"
                                 "+0 < S 0:0(0) win 500 <mss 1460>\n"
                                 "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                 "+0 < . 1:1(0) ack 1 win 500\n"
                                 "+0 accept(3, ..., ...) = 4\n"
                                 "+0 write(4, ..., 1000) = 1000\n",
                                 GetParam());
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(mentions(result, "500")) << result.error().message;
    EXPECT_TRUE(mentions(result, "1000")) << result.error().message;
    EXPECT_EQ(result.error().line, 8);
}

TEST_P(RunnerTest, ReadBeyondUnreadFailsWithTheCounts) {
    const auto result = run_text(std::string{passive_open} + "+0 < P. 1:101(100) ack 1 win 65535\n"
                                                             "+0 > . 1:1(0) ack 101 win 65435\n"
                                                             "+0 read(4, ..., 1000) = 500\n",
                                 GetParam());
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(mentions(result, "100")) << result.error().message;
    EXPECT_TRUE(mentions(result, "500")) << result.error().message;
}

TEST_P(RunnerTest, AReadWithAWindowWaitsForTheTimeout) {
    HarnessConfig config;
    config.tcp.retries = 1;  // the SYN again at one second, TimedOut two seconds after that
    const auto result  = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                  "+0 connect(3, ..., ...) = -1 EINPROGRESS (Operation now in progress)\n"
                                  "+0 > S 0:0(0) win 65535 <mss 1460,sackOK,TS val 0 ecr 0,nop,wscale 3>\n"
                                  "+1 > S 0:0(0) win 65535 <mss 1460,sackOK,TS val 1000 ecr 0,nop,wscale 3>\n"
                                  // The window starts a second early so the read retries until TimedOut arrives at +2.
                                  "+1~+2.01 read(3, ..., 1) = -1 ETIMEDOUT\n",
                                  GetParam(),
                                  {},
                                  config);
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, AReadWithoutAWindowRunsOnce) {
    HarnessConfig config;
    config.tcp.retries = 1;
    const auto result  = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                  "+0 connect(3, ..., ...) = -1 EINPROGRESS (Operation now in progress)\n"
                                  "+0 > S 0:0(0) win 65535 <mss 1460,sackOK,TS val 0 ecr 0,nop,wscale 3>\n"
                                  "+0.5 read(3, ..., 1) = -1 ETIMEDOUT\n",
                                  GetParam(),
                                  {},
                                  config);
    EXPECT_TRUE(mentions(result, "not satisfied")) << (result ? "passed" : result.error().message);
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(mentions(result, "SynSent")) << result.error().message;
}

TEST_P(RunnerTest, ResetGivesEconnresetAndTheSlotIsReleased) {
    HarnessConfig config;
    config.offloads   = GetParam();
    const auto script = parse_script(std::string{passive_open} + "+0 < R. 1:1(0) ack 1 win 65535\n"
                                                                 "+0 read(4, ..., 1000) = -1 ECONNRESET\n"
                                                                 "+0 < . 1:1(0) ack 1 win 65535\n"
                                                                 "+0 > R 1:1(0) win 0\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    Harness harness{config};
    Runner runner{harness, *script};
    const auto result = runner.run();
    EXPECT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(harness.tcp().counters().dropped_no_connection, 1);
    // A Closed connection leaves the flow table whether released or not (the life-cycle design, "`Closed` leaves the
    // flow table"), so the slot count is what tells that the runner released it.
    EXPECT_EQ(harness.tcp().slots_in_use(), 0);
}

TEST_P(RunnerTest, AReleasedSlotIsReusedByTheNextSyn) {
    HarnessConfig config;
    config.offloads        = GetParam();
    config.tcp.connections = 1;
    const auto script      = parse_script(std::string{passive_open} + "+0 < R. 1:1(0) ack 1 win 65535\n"
                                                                      "+0 read(4, ..., 1000) = -1 ECONNRESET\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    Harness harness{config};
    Runner runner{harness, *script};
    const auto result = runner.run();
    EXPECT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(harness.tcp().counters().connections_reset, 1);
    // The slot is free once the runner has released it. The life-cycle design: "`table_size()` falls at `Closed`
    // instead of at `release()`".
    EXPECT_EQ(harness.tcp().slots_in_use(), 0);
}

TEST_P(RunnerTest, ARefusedConnectGivesEconnrefused) {
    const auto result = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                 "+0 connect(3, ..., ...) = -1 EINPROGRESS (Operation now in progress)\n"
                                 "+0 > S 0:0(0) win 65535 <mss 1460,sackOK,TS val 0 ecr 0,nop,wscale 3>\n"
                                 "+0 < R. 0:0(0) ack 1 win 0\n"
                                 "+0 read(3, ..., 1) = -1 ECONNREFUSED\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, IcmpCodeSelectsTheErrnoAfterTheSlotIsReleased) {
    constexpr std::array<std::pair<std::string_view, std::string_view>, 16> cases{
        {{"net_unreachable", "ENETUNREACH"},
         {"host_unreachable", "EHOSTUNREACH"},
         {"protocol_unreachable", "ENOPROTOOPT"},
         {"port_unreachable", "ECONNREFUSED"},
         {"frag_needed", "EMSGSIZE"},
         {"source_route_failed", "EOPNOTSUPP"},
         {"net_unknown", "ENETUNREACH"},
         {"host_unknown", "EHOSTDOWN"},
         {"source_host_isolated", "ENONET"},
         {"net_prohibited", "ENETUNREACH"},
         {"host_prohibited", "EHOSTUNREACH"},
         {"net_unreachable_for_tos", "ENETUNREACH"},
         {"host_unreachable_for_tos", "EHOSTUNREACH"},
         {"packet_filtered", "EHOSTUNREACH"},
         {"precedence_violation", "EHOSTUNREACH"},
         {"precedence_cutoff", "EHOSTUNREACH"}}
    };
    for (const auto& [code, word] : cases) {
        const auto result = run_text(std::format("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                                 "+0 connect(3, ..., ...) = -1 EINPROGRESS\n"
                                                 "+0 > S 0:0(0) win 65535 <...>\n"
                                                 "+0 < icmp unreachable {}\n"
                                                 "+0 read(3, ..., 1) = -1 {}\n",
                                                 code,
                                                 word),
                                     GetParam());
        EXPECT_TRUE(result.has_value()) << code << ": " << result.error().message;
    }
}

TEST_P(RunnerTest, AReadMustMatchTheReportedError) {
    const auto result = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                 "+0 connect(3, ..., ...) = -1 EINPROGRESS\n"
                                 "+0 > S 0:0(0) win 65535 <...>\n"
                                 "+0 < icmp unreachable host_unreachable\n"
                                 "+0 read(3, ..., 1) = -1 ECONNREFUSED\n",
                                 GetParam());
    EXPECT_TRUE(mentions(result, "Unreachable (EHOSTUNREACH)")) << (result ? "passed" : result.error().message);
}

TEST_P(RunnerTest, CloseOnAListenerUnlistens) {
    const auto result = run_text(std::string{listen_preamble} + "+0 close(3) = 0\n"
                                                                "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                "+0 > R. 0:0(0) ack 1 win 0\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, ShutdownSendsAFinAndKeepsReading) {
    const auto result = run_text(std::string{passive_open} + "+0 shutdown(4, SHUT_WR) = 0\n"
                                                             "+0 > F. 1:1(0) ack 1 win 65535\n"
                                                             "+0 < . 1:1(0) ack 2 win 65535\n"
                                                             "+0 < P. 1:101(100) ack 2 win 65535\n"
                                                             "+0 > . 2:2(0) ack 101 win 65435\n"
                                                             "+0 read(4, ..., 100) = 100\n",
                                 GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, AcceptWithNothingPendingFails) {
    const auto result = run_text(std::string{listen_preamble} + "+0 accept(3, ..., ...) = 4\n", GetParam());
    EXPECT_TRUE(mentions(result, "accept")) << (result ? "passed" : result.error().message);
    EXPECT_TRUE(mentions(result, "not satisfied"));
}

TEST_P(RunnerTest, AnUnknownSetsockoptOptionFails) {
    const auto result =
        run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n+0 setsockopt(3, SOL_TCP, TCP_MAXSEG, [1000], 4) = 0\n",
                 GetParam());
    EXPECT_TRUE(mentions(result, "TCP_MAXSEG")) << (result ? "passed" : result.error().message);
}

TEST_P(RunnerTest, ANegativeDescriptorOtherShutdownsAndFlagsFail) {
    const auto negative = run_text("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = -1\n", GetParam());
    ASSERT_FALSE(negative.has_value());
    EXPECT_TRUE(mentions(negative, "socket: result -1 is not a descriptor")) << negative.error().message;

    const auto shut_rd = run_text(std::string{passive_open} + "+0 shutdown(4, SHUT_RD) = 0\n", GetParam());
    ASSERT_FALSE(shut_rd.has_value());
    EXPECT_TRUE(mentions(shut_rd, "unbound call shutdown(SHUT_RD)")) << shut_rd.error().message;

    const auto peek = run_text(std::string{passive_open} + "+0 recv(4, ..., 1000, MSG_PEEK) = -1 EAGAIN\n", GetParam());
    ASSERT_FALSE(peek.has_value());
    EXPECT_TRUE(mentions(peek, "recv: flags other than 0 are not supported")) << peek.error().message;
}

TEST_P(RunnerTest, APartialWriteWhoseResultIsTheAcceptedCountPasses) {
    HarnessConfig config;
    config.tcp.send_segments = 2;
    const auto result        = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1000>\n"
                                                                       "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                                                       "+0 < . 1:1(0) ack 1 win 65535\n"
                                                                       "+0 accept(3, ..., ...) = 4\n"
                                                                       "+0 write(4, ..., 3000) = 2000\n"
                                                                       "+0 > P. 1:1001(1000) ack 1 win 65535\n"
                                                                       "+0 > P. 1001:2001(1000) ack 1 win 65535\n"
                                                                       "+0 < . 1:1(0) ack 1001 win 65535\n"
                                                                       "+0 write(4, ..., 1000) = 1000\n"
                                                                       "+0 > P. 2001:3001(1000) ack 1 win 65535\n",
                                        GetParam(),
                                        {},
                                        config);
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

TEST_P(RunnerTest, AWriteWhoseResultIsNotTheAcceptedCountFailsWithBothCounts) {
    HarnessConfig config;
    config.tcp.send_segments = 1;
    const auto result        = run_text(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1000>\n"
                                                                       "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                                                       "+0 < . 1:1(0) ack 1 win 65535\n"
                                                                       "+0 accept(3, ..., ...) = 4\n"
                                                                       "+0 write(4, ..., 3000) = 3000\n",
                                        GetParam(),
                                        {},
                                        config);
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(mentions(result, "accepted 1000 of 3000")) << result.error().message;
}

TEST_P(RunnerTest, TheNoCongestionRunnerRunsAScript) {
    const auto result =
        run_text_without_congestion(std::string{listen_preamble} + "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                                   "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n",
                                    GetParam());
    EXPECT_TRUE(result.has_value()) << result.error().message;
}

namespace {

    /// What an observer saw after one line: its number and the live connections, by descriptor and state.
    struct Observed {
        std::size_t line = 0;
        std::vector<std::int64_t> descriptors{};
        std::vector<aloe::tcp::State> states{};
        bool stack_isn_known = false;
    };

    /// Runs `text` on a learning harness configured by its option lines, as the scripts binary and the capture build
    /// theirs, with an observer that records every call; returns the run and the record.
    std::pair<std::expected<void, Failure>, std::vector<Observed>> run_observed(const std::string& text) {
        const auto script = parse_script(text);
        EXPECT_TRUE(script.has_value()) << script.error().message;
        std::vector<Observed> seen;
        if (!script) {
            return {std::unexpected{Failure{.line = script.error().line, .message = script.error().message}}, seen};
        }
        Harness harness{aloe::scenario::configured(HarnessConfig{}, *script)};
        Runner runner{harness, *script};
        runner.observe([&seen](const aloe::scenario::Event& event,
                               const std::span<const Runner::Live> live,
                               const aloe::scenario::Peer& peer,
                               const std::span<const aloe::scenario::Unreachable> /*unreachable*/) {
            Observed observed{.line = event.line, .stack_isn_known = peer.stack_isn().has_value()};
            for (const Runner::Live& connection : live) {
                observed.descriptors.push_back(connection.descriptor);
                observed.states.push_back(connection.connection->state());
            }
            seen.push_back(std::move(observed));
        });
        auto result = runner.run();
        return {std::move(result), std::move(seen)};
    }

}  // namespace

TEST(RunnerObserver, SeesEveryLineAfterItSettles) {
    const auto [result, seen] = run_observed(std::string{passive_open});
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(seen.size(), 8U);
    for (std::size_t index = 0; index < seen.size(); ++index) {
        EXPECT_EQ(seen[index].line, index + 1);
    }
    for (std::size_t index = 0; index < 7; ++index) {
        EXPECT_TRUE(seen[index].descriptors.empty()) << "line " << seen[index].line;
    }
    ASSERT_EQ(seen[7].descriptors, std::vector<std::int64_t>{4});
    EXPECT_EQ(seen[7].states, std::vector<aloe::tcp::State>{aloe::tcp::State::Established});
    EXPECT_TRUE(seen[7].stack_isn_known);
}

TEST(RunnerObserver, AClosedConnectionIsListedUntilItsSlotIsFree) {
    const auto [result, seen] = run_observed("--tcp_time_wait_ms=1000\n" + std::string{passive_open} +
                                             "+0 close(4) = 0\n"
                                             "+0 > F. 1:1(0) ack 1 win 65535\n"
                                             "+0 < . 1:1(0) ack 2 win 65535\n"
                                             "+0 < F. 1:1(0) ack 2 win 65535\n"
                                             "+0 > . 2:2(0) ack 2 win 65534\n"
                                             "+1 close(3) = 0\n");
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(seen.size(), 14U);
    using aloe::tcp::State;
    const std::vector<std::int64_t> four{4};
    // The descriptor was closed at the ninth event and the stack holds the connection: listed under 4 while its slot is
    // taken.
    EXPECT_EQ(seen[8].descriptors, four);
    EXPECT_EQ(seen[8].states, std::vector<State>{State::FinWait1}) << "close(4)";
    EXPECT_EQ(seen[9].descriptors, four);
    EXPECT_EQ(seen[9].states, std::vector<State>{State::FinWait1}) << "the FIN";
    EXPECT_EQ(seen[10].descriptors, four);
    EXPECT_EQ(seen[10].states, std::vector<State>{State::FinWait2}) << "the ACK of the FIN";
    // The life-cycle design: "A connection enters it when the close that this side began is complete": the peer's FIN
    // completed the close and the released connection waits, its slot taken, until `time_wait`, set to 1 s, has passed.
    EXPECT_EQ(seen[11].descriptors, four);
    EXPECT_EQ(seen[11].states, std::vector<State>{State::TimeWait}) << "the peer's FIN";
    EXPECT_EQ(seen[12].descriptors, four);
    EXPECT_EQ(seen[12].states, std::vector<State>{State::TimeWait}) << "the ACK of the peer's FIN";
    EXPECT_TRUE(seen[13].descriptors.empty()) << "the wait ended a second later, and the slot is free";
}

TEST(RunnerObserver, AClosedConnectionIsForgottenOnceANewOneTakesItsSlot) {
    // close/time-wait-syn-opens-anew.pkt: the newer SYN at +0.1 ends the released connection's wait and frees its slot,
    // and the passive open takes that slot at once, in SynReceived, which raises no event. The slot is in use again,
    // but by a connection no descriptor names until its `accept`.
    const auto [result, seen] =
        run_observed("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                     "+0 bind(3, ..., ...) = 0\n"
                     "+0 listen(3, 1) = 0\n"
                     "+0 < S 0:0(0) win 65535 <mss 1460,nop,nop,TS val 100 ecr 0>\n"
                     "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460,nop,nop,TS val 0 ecr 100>\n"
                     "+0 < . 1:1(0) ack 1 win 65535 <nop,nop,TS val 100 ecr 0>\n"
                     "+0 accept(3, ..., ...) = 4\n"
                     "+0 close(4) = 0\n"
                     "+0 > F. 1:1(0) ack 1 win 65535 <nop,nop,TS val 0 ecr 100>\n"
                     "+0 < . 1:1(0) ack 2 win 65535 <nop,nop,TS val 100 ecr 0>\n"
                     "+0 < F. 1:1(0) ack 2 win 65535 <nop,nop,TS val 100 ecr 0>\n"
                     "+0 > . 2:2(0) ack 2 win 65534 <nop,nop,TS val 0 ecr 100>\n"
                     "+0.1 < S 0:0(0) win 65535 <mss 1460,nop,nop,TS val 200 ecr 0>\n"
                     "+0 > S. 65539:65539(0) ack 1 win 65535 <mss 1460,nop,nop,TS val 100 ecr 200>\n"
                     "+0 < . 1:1(0) ack 65540 win 65535 <nop,nop,TS val 200 ecr 100>\n"
                     "+0 accept(3, ..., ...) = 5\n");
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(seen.size(), 16U);
    using aloe::tcp::State;
    EXPECT_EQ(seen[11].descriptors, std::vector<std::int64_t>{4});
    EXPECT_EQ(seen[11].states, std::vector<State>{State::TimeWait}) << "the ACK of the peer's FIN";
    EXPECT_TRUE(seen[12].descriptors.empty()) << "the newer SYN: the slot holds the new connection, not 4's";
    EXPECT_TRUE(seen[13].descriptors.empty()) << "the SYN-ACK";
    EXPECT_TRUE(seen[14].descriptors.empty()) << "accepted, and not yet taken";
    EXPECT_EQ(seen[15].descriptors, std::vector<std::int64_t>{5});
    EXPECT_EQ(seen[15].states, std::vector<State>{State::Established}) << "accept(3) = 5";
}

TEST(RunnerObserver, IsNotCalledForAFailedLine) {
    std::string text{passive_open};
    const std::string expected = "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n";
    text.replace(text.find(expected), expected.size(), "+0 > S. 0:0(0) ack 2 win 65535 <mss 1460>\n");
    const auto [result, seen] = run_observed(text);
    ASSERT_FALSE(result.has_value());
    std::vector<std::size_t> lines;
    for (const Observed& observed : seen) {
        lines.push_back(observed.line);
    }
    EXPECT_EQ(lines, (std::vector<std::size_t>{1, 2, 3, 4, 5}));
}
