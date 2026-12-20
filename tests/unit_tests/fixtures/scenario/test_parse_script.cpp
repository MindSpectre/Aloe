#include <aloe/scenario>
#include <aloe/wire>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace {

    using namespace std::chrono_literals;
    using aloe::scenario::Direction;
    using aloe::scenario::PacketLine;
    using aloe::scenario::parse_script;
    using aloe::scenario::Script;
    using aloe::scenario::TcpOption;
    using aloe::scenario::TimeSpec;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;

    const PacketLine& packet(const Script& script, const std::size_t index) {
        return std::get<PacketLine>(script.events.at(index).action);
    }

}  // namespace

TEST(ParseScript, ParsesEveryTimeForm) {
    const auto script = parse_script("+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                     "+.01 > S. 0:0(0) ack 1 <mss 1460>\n"
                                     "0.5 < . 1:1(0) ack 1 win 257\n"
                                     "+1~+2 > . 1:1(0) ack 2\n"
                                     "3~4.25 > F. 1:1(0) ack 2\n"
                                     "* > R 2:2(0)\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    ASSERT_EQ(script->events.size(), 6);
    EXPECT_EQ(script->events[0].time, (TimeSpec{.kind = TimeSpec::Kind::Relative, .low = 0s, .high = 0s}));
    EXPECT_EQ(script->events[1].time, (TimeSpec{.kind = TimeSpec::Kind::Relative, .low = 10ms, .high = 10ms}));
    EXPECT_EQ(script->events[2].time, (TimeSpec{.kind = TimeSpec::Kind::Absolute, .low = 500ms, .high = 500ms}));
    EXPECT_EQ(script->events[3].time, (TimeSpec{.kind = TimeSpec::Kind::Relative, .low = 1s, .high = 2s}));
    EXPECT_EQ(script->events[4].time, (TimeSpec{.kind = TimeSpec::Kind::Absolute, .low = 3s, .high = 4250ms}));
    EXPECT_EQ(script->events[5].time.kind, TimeSpec::Kind::Any);
    EXPECT_EQ(script->events[0].line, 1);
    EXPECT_EQ(script->events[5].line, 6);
    EXPECT_FALSE(script->tolerance.has_value());
}

TEST(ParseScript, ParsesFlagsNumbersAndFields) {
    const auto script = parse_script("+0 > P. 1:1001(1000) ack 1 win 46720 urg 7\n"
                                     "+0 < . 1:1(0) ack 1001\n"
                                     "+0 > R 5:5(0)\n"
                                     "+0 < - 1:1(0)\n"
                                     "+0 < F. 1001:1001(0) ack 1 win 257\n"
                                     "+0 < S 0:0(0) win 65535\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    const PacketLine& data = packet(*script, 0);
    EXPECT_EQ(data.direction, Direction::Outbound);
    EXPECT_EQ(data.flags, (TcpFlags{TcpFlag::Psh, TcpFlag::Ack}));
    EXPECT_EQ(data.first, 1);
    EXPECT_EQ(data.last, 1001);
    EXPECT_EQ(data.length, 1000);
    EXPECT_EQ(data.ack, 1);
    EXPECT_EQ(data.window, 46720);
    EXPECT_EQ(data.urgent, 7);
    EXPECT_FALSE(data.options.any);
    EXPECT_TRUE(data.options.list.empty());

    EXPECT_EQ(packet(*script, 1).direction, Direction::Inbound);
    EXPECT_EQ(packet(*script, 1).flags, (TcpFlags{TcpFlag::Ack}));
    EXPECT_FALSE(packet(*script, 1).window.has_value());
    EXPECT_EQ(packet(*script, 2).flags, (TcpFlags{TcpFlag::Rst}));
    EXPECT_FALSE(packet(*script, 2).ack.has_value());
    EXPECT_EQ(packet(*script, 3).flags, TcpFlags{});
    EXPECT_EQ(packet(*script, 4).flags, (TcpFlags{TcpFlag::Fin, TcpFlag::Ack}));
    EXPECT_EQ(packet(*script, 5).flags, (TcpFlags{TcpFlag::Syn}));
}

TEST(ParseScript, ParsesInboundIcmpWithARelativeQuoteAndAnOptionalMtu) {
    using aloe::scenario::IcmpLine;
    using aloe::wire::IcmpType;
    const auto script = parse_script("+0 < icmp unreachable frag_needed mtu 1200 [1:1449(1448)]\n"
                                     "+0 < icmp unreachable host_unreachable [1:1001(1000)]\n"
                                     "+0 < icmp unreachable\n"
                                     "+0 < icmp time_exceeded [0:0(0)]\n"
                                     "+0 < icmp parameter_problem\n"
                                     "+0 < icmp source_quench\n"
                                     "+0 < icmp redirect\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    const auto line = [&script](const std::size_t index) {
        return std::get<IcmpLine>(script->events.at(index).action);
    };
    EXPECT_EQ(line(0),
              (IcmpLine{.type   = IcmpType::DestinationUnreachable,
                        .code   = 4,
                        .mtu    = 1200,
                        .first  = 1,
                        .last   = 1449,
                        .length = 1448}));
    EXPECT_EQ(
        line(1),
        (IcmpLine{.type = IcmpType::DestinationUnreachable, .code = 1, .first = 1, .last = 1001, .length = 1000}));
    EXPECT_EQ(line(2), (IcmpLine{.type = IcmpType::DestinationUnreachable}));
    EXPECT_EQ(line(3), (IcmpLine{.type = IcmpType::TimeExceeded}));
    EXPECT_EQ(line(4).type, IcmpType::ParameterProblem);
    EXPECT_EQ(line(5).type, IcmpType::SourceQuench);
    EXPECT_EQ(line(6).type, IcmpType::Redirect);
}

TEST(ParseScript, RejectsMalformedOrUnsupportedIcmpLines) {
    for (const auto* input : {"+0 > icmp unreachable",
                              "+0 < icmp",
                              "+0 < icmp type_3",
                              "+0 < icmp unreachable code_3",
                              "+0 < icmp unreachable host_unreachable mtu 1200",
                              "+0 < icmp unreachable frag_needed mtu 65536",
                              "+0 < icmp unreachable frag_needed mtu1200",
                              "+0 < icmp time_exceeded id 5",
                              "+0 < icmp time_exceeded host_unreachable",
                              "+0 < icmp unreachable [udp 1]",
                              "+0 < icmp redirect [raw 123]",
                              "+0 < icmp unreachable [1:9(9)]",
                              "+0 < icmp unreachable [1:2(1)",
                              "+0 < icmp unreachable [1:65536(65535)]"}) {
        const auto result = parse_script(input);
        ASSERT_FALSE(result.has_value()) << input;
        EXPECT_EQ(result.error().line, 1U);
        EXPECT_GT(result.error().column, 3U);
    }
}

TEST(ParseScript, ParsesEveryOption) {
    const auto script = parse_script(
        "+0 < S 0:0(0) win 65535 <mss 1000,sackOK,nop,nop,nop,wscale 7,TS val 100 ecr 200,sack 1:2 3:4,eol>\n"
        "+0 > S. 0:0(0) ack 1 <...>\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    const auto& options = packet(*script, 0).options;
    EXPECT_FALSE(options.any);
    ASSERT_EQ(options.list.size(), 9);
    EXPECT_EQ(options.list[0], (TcpOption{.kind = TcpOption::Kind::Mss, .mss = 1000}));
    EXPECT_EQ(options.list[1].kind, TcpOption::Kind::SackPermitted);
    EXPECT_EQ(options.list[2].kind, TcpOption::Kind::Nop);
    EXPECT_EQ(options.list[5], (TcpOption{.kind = TcpOption::Kind::WindowScale, .shift = 7}));
    EXPECT_EQ(options.list[6], (TcpOption{.kind = TcpOption::Kind::Timestamps, .value = 100, .echo = 200}));
    EXPECT_EQ(options.list[7].kind, TcpOption::Kind::Sack);
    EXPECT_EQ(options.list[7].blocks,
              (std::vector<aloe::scenario::SackBlock>{
                  {.first = 1, .last = 2},
                  {.first = 3, .last = 4}
    }));
    EXPECT_EQ(options.list[8].kind, TcpOption::Kind::Eol);
    EXPECT_TRUE(packet(*script, 1).options.any);
    EXPECT_TRUE(packet(*script, 1).options.list.empty());
}

TEST(ParseScript, SackBlocksAreSeparatedBySpacesAsInPacketdrill) {
    const auto spaces = parse_script("+0 < . 1:1(0) ack 1 <sack 1:2 3:4 5:6,nop,nop>\n");
    ASSERT_TRUE(spaces.has_value()) << spaces.error().message;
    const auto& options = packet(*spaces, 0).options;
    ASSERT_EQ(options.list.size(), 3);
    EXPECT_EQ(options.list[0].blocks.size(), 3);
    EXPECT_EQ(options.list[1].kind, TcpOption::Kind::Nop);

    const auto commas = parse_script("+0 < . 1:1(0) ack 1 <sack 1:2,3:4>\n");
    ASSERT_FALSE(commas.has_value());
    EXPECT_NE(commas.error().message.find("separated by spaces"), std::string_view::npos) << commas.error().message;
}

TEST(ParseScript, SkipsCommentsAndBlankLinesAndKeepsLineNumbers) {
    const auto script = parse_script("// A comment first.\n"
                                     "\n"
                                     "+0 < S 0:0(0) win 65535 <mss 1460>   // the SYN\n"
                                     "   \n"
                                     "// Another.\n"
                                     "+0 > S. 0:0(0) ack 1 <mss 1460>\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    ASSERT_EQ(script->events.size(), 2);
    EXPECT_EQ(script->events[0].line, 3);
    EXPECT_EQ(script->events[1].line, 6);
}

TEST(ParseScript, ReportsErrorsWithTheirLine) {
    const auto length = parse_script("+0 < S 0:0(0)\n+0 < P. 1:1001(999) ack 1\n");
    ASSERT_FALSE(length.has_value());
    EXPECT_EQ(length.error().line, 2);
    EXPECT_NE(length.error().message.find("length"), std::string_view::npos);

    const auto shell = parse_script("`../common/defaults.sh`\n+0 < S 0:0(0)\n");
    ASSERT_FALSE(shell.has_value());
    EXPECT_EQ(shell.error().line, 1);
    EXPECT_NE(shell.error().message.find("shell"), std::string_view::npos);

    const auto udp = parse_script("+0 < udp (1000)\n");
    ASSERT_FALSE(udp.has_value());
    EXPECT_NE(udp.error().message.find("not supported"), std::string_view::npos);

    const auto ip_info = parse_script("+0 < [ect0] S 0:0(0)\n");
    ASSERT_FALSE(ip_info.has_value());
    EXPECT_NE(ip_info.error().message.find("not supported"), std::string_view::npos);

    const auto bad_flag = parse_script("+0 < X 0:0(0)\n");
    ASSERT_FALSE(bad_flag.has_value());
    EXPECT_NE(bad_flag.error().message.find("flag"), std::string_view::npos);

    const auto bad_option = parse_script("+0 < S 0:0(0) <mss>\n");
    ASSERT_FALSE(bad_option.has_value());
    EXPECT_EQ(bad_option.error().line, 1);

    const auto no_time = parse_script("< S 0:0(0)\n");
    ASSERT_FALSE(no_time.has_value());
    EXPECT_NE(no_time.error().message.find("time"), std::string_view::npos);

    const auto trailing = parse_script("+0 < S 0:0(0) win 65535 junk\n");
    ASSERT_FALSE(trailing.has_value());
    EXPECT_NE(trailing.error().message.find("junk"), std::string_view::npos);
}

TEST(ParseScript, AnEmptyScriptHasNoEvents) {
    const auto script = parse_script("// nothing\n\n");
    ASSERT_TRUE(script.has_value());
    EXPECT_TRUE(script->events.empty());
}

TEST(ParseScript, ParsesCallLines) {
    const auto script = parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                     "+0 setsockopt(3, SOL_SOCKET, SO_REUSEADDR, [1], 4) = 0\n"
                                     "+0 fcntl(3, F_SETFL, O_RDWR|O_NONBLOCK) = 0\n"
                                     "+0 connect(3, ..., ...) = -1 EINPROGRESS (Operation now in progress)\n"
                                     "+0 write(4, ..., 1000) = 1000\n"
                                     "+32~+32.01 read(3, ..., 1) = -1 ETIMEDOUT\n"
                                     "+0 close(4) = 0\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    ASSERT_EQ(script->events.size(), 7);
    using aloe::scenario::Argument;
    using aloe::scenario::CallLine;
    const auto& socket = std::get<CallLine>(script->events[0].action);
    EXPECT_EQ(socket.name, "socket");
    ASSERT_EQ(socket.arguments.size(), 3);
    EXPECT_EQ(socket.arguments[0].kind, Argument::Kind::Ellipsis);
    EXPECT_EQ(socket.arguments[1], (Argument{.kind = Argument::Kind::Word, .text = "SOCK_STREAM"}));
    EXPECT_EQ(socket.result, 3);
    EXPECT_TRUE(socket.error.empty());
    EXPECT_EQ(script->events[0].time.kind, TimeSpec::Kind::Absolute);

    const auto& setsockopt = std::get<CallLine>(script->events[1].action);
    ASSERT_EQ(setsockopt.arguments.size(), 5);
    EXPECT_EQ(setsockopt.arguments[0], (Argument{.kind = Argument::Kind::Integer, .integer = 3}));
    EXPECT_EQ(setsockopt.arguments[3], (Argument{.kind = Argument::Kind::Bracketed, .text = "1"}));

    EXPECT_EQ(std::get<CallLine>(script->events[2].action).arguments[2],
              (Argument{.kind = Argument::Kind::Word, .text = "O_RDWR|O_NONBLOCK"}));

    const auto& connect = std::get<CallLine>(script->events[3].action);
    EXPECT_EQ(connect.result, -1);
    EXPECT_EQ(connect.error, "EINPROGRESS");
    EXPECT_EQ(connect.note, "Operation now in progress");

    const auto& read = std::get<CallLine>(script->events[5].action);
    EXPECT_EQ(read.result, -1);
    EXPECT_EQ(read.error, "ETIMEDOUT");
    EXPECT_TRUE(read.note.empty());
    EXPECT_EQ(script->events[5].time, (TimeSpec{.kind = TimeSpec::Kind::Relative, .low = 32s, .high = 32010ms}));

    const auto& close = std::get<CallLine>(script->events[6].action);
    EXPECT_EQ(close.name, "close");
    ASSERT_EQ(close.arguments.size(), 1);
    EXPECT_EQ(close.arguments[0].integer, 4);
}

TEST(ParseScript, ParsesAQuotedStringArgument) {
    const auto script = parse_script("+0 write(4, \"hello\", 5) = 5\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    const auto& write = std::get<aloe::scenario::CallLine>(script->events[0].action);
    EXPECT_EQ(write.arguments[1],
              (aloe::scenario::Argument{.kind = aloe::scenario::Argument::Kind::String, .text = "hello"}));
}

TEST(ParseScript, ParsesTheToleranceOption) {
    const auto script = parse_script("--tolerance_usecs=2000\n\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tolerance, 2ms);
    EXPECT_EQ(script->events.size(), 1);
}

TEST(ParseScript, ReportsCallLineErrors) {
    const auto no_result = parse_script("+0 close(4)\n");
    ASSERT_FALSE(no_result.has_value());
    EXPECT_NE(no_result.error().message.find('='), std::string_view::npos);

    const auto unknown_option = parse_script("--mss=1000\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_FALSE(unknown_option.has_value());
    EXPECT_EQ(unknown_option.error().line, 1);
    EXPECT_NE(unknown_option.error().message.find("mss"), std::string_view::npos);

    const auto late_option = parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n--tolerance_usecs=1\n");
    ASSERT_FALSE(late_option.has_value());
    EXPECT_EQ(late_option.error().line, 2);

    const auto unclosed = parse_script("+0 close(4 = 0\n");
    ASSERT_FALSE(unclosed.has_value());
}

TEST(ParseScript, ParsesTheTcpOptionLines) {
    const auto script = parse_script("--tcp_rto_min_ms=5\n--tcp_rto_max_ms=1000\n--tcp_rto_initial_ms=300\n"
                                     "--tcp_user_timeout_ms=500\n--tcp_retries=2\n--tcp_data_retries=3\n"
                                     "--tcp_retransmit_defers=0\n--tcp_send_segments=2\n--tcp_timestamps=0\n"
                                     "--congestion=newreno\n\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp,
              (aloe::scenario::ScriptTcpOptions{.rto_min           = 5ms,
                                                .rto_max           = 1000ms,
                                                .rto_initial       = 300ms,
                                                .user_timeout      = 500ms,
                                                .retries           = 2,
                                                .data_retries      = 3,
                                                .retransmit_defers = 0,
                                                .send_segments     = 2,
                                                .timestamps        = false}));
    EXPECT_EQ(script->congestion, aloe::scenario::CongestionChoice::NewReno);
    EXPECT_EQ(parse_script("0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n")->congestion,
              aloe::scenario::CongestionChoice::Both);
}

TEST(ParseScript, ParsesTheReceiveSideOptionLines) {
    const auto script = parse_script("--tcp_receive_segments=64\n--tcp_receive_window=100000\n--tcp_sack=0\n"
                                     "--tcp_window_scaling=0\n--tcp_delayed_ack_ms=40\n"
                                     "0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp,
              (aloe::scenario::ScriptTcpOptions{.receive_segments = 64,
                                                .receive_window   = 100000,
                                                .sack             = false,
                                                .window_scaling   = false,
                                                .delayed_ack      = 40ms}));
}

TEST(ParseScript, ParsesTheTailProbeAllowanceLine) {
    const auto script = parse_script("--tcp_tail_probe_ack_delay_ms=0\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.tail_probe_ack_delay = 0ms}));
    const auto twice = parse_script("--tcp_tail_probe_ack_delay_ms=10\n--tcp_tail_probe_ack_delay_ms=20\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
}

TEST(ParseScript, ParsesTheChallengeAckIntervalLine) {
    const auto script =
        parse_script("--tcp_challenge_ack_interval_ms=0\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.challenge_ack_interval = 0ms}));
    const auto twice = parse_script("--tcp_challenge_ack_interval_ms=10\n--tcp_challenge_ack_interval_ms=20\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
}

TEST(ParseScript, ParsesTheMinPeerMssLine) {
    const auto script = parse_script("--tcp_min_peer_mss=600\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.min_peer_mss = 600}));
    const auto twice = parse_script("--tcp_min_peer_mss=48\n--tcp_min_peer_mss=600\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
    const auto wide = parse_script("--tcp_min_peer_mss=65536\n");
    ASSERT_FALSE(wide.has_value()) << "the MSS is sixteen bits";
    EXPECT_NE(wide.error().message.find("out of range"), std::string_view::npos);
}

TEST(ParseScript, ParsesTheReleasedRetriesLine) {
    const auto script = parse_script("--tcp_released_retries=3\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.released_retries = 3}));
    const auto twice = parse_script("--tcp_released_retries=3\n--tcp_released_retries=4\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
    EXPECT_FALSE(parse_script("--tcp_released_retries=256\n").has_value()) << "a count of expiries fits eight bits";
}

TEST(ParseScript, ParsesTheFinWait2TimeoutLine) {
    const auto script = parse_script("--tcp_fin_wait2_timeout_ms=1000\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.fin_wait2_timeout = 1000ms}));
    const auto twice = parse_script("--tcp_fin_wait2_timeout_ms=1000\n--tcp_fin_wait2_timeout_ms=2000\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
}

TEST(ParseScript, ParsesTheTimeWaitLine) {
    const auto script = parse_script("--tcp_time_wait_ms=2000\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.time_wait = 2000ms}));
    const auto twice = parse_script("--tcp_time_wait_ms=1000\n--tcp_time_wait_ms=2000\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
}

TEST(ParseScript, ParsesTheKeepaliveIdleLine) {
    const auto script = parse_script("--tcp_keepalive_idle_ms=1000\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.keepalive_idle = 1000ms}));
    const auto twice = parse_script("--tcp_keepalive_idle_ms=1000\n--tcp_keepalive_idle_ms=2000\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
}

TEST(ParseScript, ParsesTheKeepaliveIntervalLine) {
    const auto script = parse_script("--tcp_keepalive_interval_ms=500\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.keepalive_interval = 500ms}));
    const auto twice = parse_script("--tcp_keepalive_interval_ms=500\n--tcp_keepalive_interval_ms=1000\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
}

TEST(ParseScript, ParsesTheKeepaliveProbesLine) {
    const auto script = parse_script("--tcp_keepalive_probes=2\n0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n");
    ASSERT_TRUE(script.has_value()) << script.error().message;
    EXPECT_EQ(script->tcp, (aloe::scenario::ScriptTcpOptions{.keepalive_probes = 2}));
    const auto twice = parse_script("--tcp_keepalive_probes=2\n--tcp_keepalive_probes=3\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
    EXPECT_FALSE(parse_script("--tcp_keepalive_probes=256\n").has_value()) << "a count of probes fits eight bits";
}

TEST(ParseScript, ARepeatedReceiveSideLineIsAnError) {
    const auto twice = parse_script("--tcp_sack=1\n--tcp_sack=1\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_EQ(twice.error().line, 2);
    EXPECT_NE(twice.error().message.find("given twice"), std::string_view::npos);
    const auto bad = parse_script("--tcp_sack=2\n");
    ASSERT_FALSE(bad.has_value());
    EXPECT_NE(bad.error().message.find("expected 0 or 1"), std::string_view::npos);
}

TEST(ParseScript, RejectsBadTcpOptionLines) {
    EXPECT_FALSE(parse_script("--tcp_timestamps=2\n").has_value());
    EXPECT_FALSE(parse_script("--congestion=cubic\n").has_value());
    EXPECT_FALSE(parse_script("--tcp_retries=300\n").has_value());
    EXPECT_FALSE(parse_script("--tcp_rto_min_ms=\n").has_value());
    const auto twice = parse_script("--tcp_retries=1\n--tcp_retries=2\n");
    ASSERT_FALSE(twice.has_value());
    EXPECT_EQ(twice.error().line, 2);
    EXPECT_FALSE(parse_script("--tcp_rto_min=5\n").has_value()) << "the unit is in the name";
}
