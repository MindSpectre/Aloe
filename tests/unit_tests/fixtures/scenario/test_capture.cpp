#include <aloe/scenario>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace {

    using aloe::scenario::CapturedConnection;
    using aloe::scenario::CapturedLine;

    /// A passive open without options, then one write of 1000 bytes and its ACK: lines 1 to 11.
    constexpr std::string_view open_and_write = "0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n"
                                                "+0 setsockopt(3, SOL_SOCKET, SO_REUSEADDR, [1], 4) = 0\n"
                                                "+0 bind(3, ..., ...) = 0\n"
                                                "+0 listen(3, 1) = 0\n"
                                                "+0 < S 0:0(0) win 65535 <mss 1460>\n"
                                                "+0 > S. 0:0(0) ack 1 win 65535 <mss 1460>\n"
                                                "+0 < . 1:1(0) ack 1 win 65535\n"
                                                "+0 accept(3, ..., ...) = 4\n"
                                                "+0 write(4, ..., 1000) = 1000\n"
                                                "+0 > P. 1:1001(1000) ack 1 win 65535\n"
                                                "+0 < . 1:1(0) ack 1001 win 65535\n";

    /// Runs `text` over the static brick with a capture observing; the run must pass.
    std::vector<CapturedLine> run_captured(const std::string_view text) {
        const auto script = aloe::scenario::parse_script(std::string{text});
        EXPECT_TRUE(script.has_value()) << script.error().message;
        if (!script) {
            return {};
        }
        aloe::scenario::StaticHarness harness{aloe::scenario::configured(aloe::scenario::HarnessConfig{}, *script)};
        aloe::scenario::StaticRunner runner{harness, *script};
        aloe::scenario::StaticCapture capture{harness};
        runner.observe(std::ref(capture));
        const auto result = runner.run();
        EXPECT_TRUE(result.has_value()) << result.error().message;
        return capture.lines();
    }

    /// The one connection captured at `line`, which must exist.
    const CapturedConnection& only_connection(const std::vector<CapturedLine>& lines, const std::size_t line) {
        const CapturedLine& captured = lines.at(line - 1);
        EXPECT_EQ(captured.line, line);
        EXPECT_EQ(captured.connections.size(), 1U) << "line " << line;
        return captured.connections.at(0);
    }

}  // namespace

TEST(Capture, NoConnectionBeforeAccept) {
    const auto lines = run_captured(open_and_write);
    ASSERT_EQ(lines.size(), 11U);
    for (std::size_t line = 1; line <= 7; ++line) {
        EXPECT_EQ(lines[line - 1].line, line);
        EXPECT_TRUE(lines[line - 1].connections.empty()) << "line " << line;
        EXPECT_GT(lines[line - 1].send_nodes_available, 0U) << "line " << line;
    }
}

TEST(Capture, TheAcceptedConnectionIsRelativeToItsIsn) {
    const auto lines = run_captured(open_and_write);
    ASSERT_EQ(lines.size(), 11U);
    const CapturedConnection& connection = only_connection(lines, 8);
    EXPECT_EQ(connection.descriptor, 4);
    EXPECT_EQ(connection.state, "Established");
    EXPECT_EQ(connection.snd_una, 1U);
    EXPECT_EQ(connection.snd_nxt, 1U);
    EXPECT_EQ(connection.mss, 1460U);
    EXPECT_EQ(connection.cwnd, 14600U);
    EXPECT_FALSE(connection.ssthresh.has_value());
    EXPECT_EQ(connection.recovery, "Open");
    EXPECT_TRUE(connection.queue.empty());
}

TEST(Capture, AWriteIsAnEntryUntilItsAck) {
    const auto lines = run_captured(open_and_write);
    ASSERT_EQ(lines.size(), 11U);
    const CapturedConnection& written = only_connection(lines, 9);
    EXPECT_EQ(written.snd_nxt, 1001U);
    EXPECT_EQ(written.unacknowledged, 1000U);
    EXPECT_EQ(lines[8].pending_timers, 1U);
    EXPECT_EQ(lines[8].rtt_samples, 1U);
    ASSERT_EQ(written.queue.size(), 1U);
    EXPECT_EQ(written.queue[0].first, 1U);
    EXPECT_EQ(written.queue[0].end, 1001U);
    EXPECT_FALSE(written.queue[0].reported);
    EXPECT_FALSE(written.queue[0].lost);

    const CapturedConnection& acknowledged = only_connection(lines, 11);
    EXPECT_EQ(acknowledged.snd_una, 1001U);
    EXPECT_EQ(acknowledged.writable_bytes, 1460U);
    EXPECT_EQ(lines[10].pending_timers, 0U);
    EXPECT_EQ(lines[10].rtt_samples, 2U);
    EXPECT_EQ(lines[10].reordering_seen, 0U);
    EXPECT_TRUE(acknowledged.queue.empty());
}

TEST(Capture, AReportedMtuIsCapturedOnTheTerminalLineBeforeTheSlotIsReleased) {
    const auto lines =
        run_captured(std::string{open_and_write} + "+0 write(4, ..., 1448) = 1448\n"
                                                   "+0 > P. 1001:2449(1448) ack 1 win 65535\n"
                                                   "+0 < icmp unreachable frag_needed mtu 1200 [1001:2449(1448)]\n"
                                                   "+0 > R. 2449:2449(0) ack 1 win 65535\n"
                                                   "+0 recv(4, ..., 1, 0) = -1 EMSGSIZE\n");
    ASSERT_EQ(lines.size(), 16U);
    const auto& terminal = lines.at(13);
    EXPECT_TRUE(terminal.connections.empty());
    ASSERT_EQ(terminal.unreachable.size(), 1U);
    EXPECT_EQ(terminal.unreachable.front().descriptor, 4);
    EXPECT_EQ(terminal.unreachable.front().error.mtu, 1200U);
    EXPECT_TRUE(lines.back().unreachable.empty());
    const auto json = aloe::scenario::to_json("mtu.pkt", "newreno", "static", lines);
    EXPECT_TRUE(
        json.contains(R"("unreachable":[{"descriptor":4,"type":3,"code":4,"mtu":1200,"reporter":"10.0.0.1"}])"));
}

TEST(Capture, JsonUsesTheDesignsNames) {
    const auto lines       = run_captured(open_and_write);
    const std::string json = aloe::scenario::to_json("x.pkt", "newreno", "static", lines);
    EXPECT_NE(json.find("\"snd.una\":1"), std::string::npos) << json;
    EXPECT_NE(json.find("\"rcv.wnd\":"), std::string::npos);
    EXPECT_NE(json.find("\"queue\":[{\"range\":\"1:1001\""), std::string::npos);
    EXPECT_NE(json.find("\"ssthresh\":null"), std::string::npos);
    EXPECT_NE(json.find("\"srtt\":"), std::string::npos);
    EXPECT_NE(json.find("\"script\":\"x.pkt\""), std::string::npos);
}
