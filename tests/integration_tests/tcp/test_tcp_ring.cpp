#include <algorithm>
#include <aloe/ethdev>
#include <aloe/frames>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <eal_environment.hpp>
#include <gtest/gtest.h>

// The brick over DPDK's ring driver, which loops a queue's transmit back into its own receive. A scripted
// peer at another address drives it: what the stack transmits is read back from the ring and never fed to
// IP again; the peer's frames are injected and processed. Real mbufs, headroom, offsets, software checksums.
namespace {

    using namespace std::chrono_literals;
    using Packet    = aloe::ethdev::Packet;
    using Ipv4      = aloe::net::Ipv4<aloe::ethdev::Port, aloe::net::LearnedNeighbours>;
    using Tcp       = aloe::tcp::Stack<Ipv4>;
    using TimePoint = aloe::core::TimePoint;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using aloe::wire::TcpSequence;

    constexpr aloe::wire::Ipv4Address stack_ip{10, 0, 0, 2};
    constexpr aloe::wire::Ipv4Address peer_ip{10, 0, 0, 1};
    constexpr aloe::wire::MacAddress peer_mac{0x02, 0, 0, 0, 0xfe, 0xed};

    const auto* const environment = ::testing::AddGlobalTestEnvironment(new aloe::testing::EalEnvironment{"net_ring0"});

    class TcpRing : public ::testing::Test {
    protected:
        aloe::ethdev::Port port_{
            aloe::ethdev::PortConfig{.name = aloe::testing::probe_vdev("net_ring"), .queues = 1, .pool_size = 256}
        };
        aloe::loop::ShardQueueCounters counters_;
        aloe::loop::ShardQueue<aloe::ethdev::Port> queue_{port_, 0, 16, counters_};
        Ipv4 ip_{
            queue_, {.address = stack_ip, .prefix = 24}
        };
        aloe::loop::TimerWheel wheel_{1ms, TimePoint{}};
        Tcp tcp_{ip_, wheel_, {}};
        TimePoint now_{};
        std::vector<Packet> burst_ = std::vector<Packet>(64);
        aloe::frames::TcpPeer peer_{
            {.destination_mac  = port_.mac(),
             .source_mac       = peer_mac,
             .source           = peer_ip,
             .destination      = stack_ip,
             .source_port      = 40000,
             .destination_port = 7,
             .mss              = 1460},
            TcpSequence{1000U}
        };

        TcpRing() {
            EXPECT_EQ(ip_.learn(peer_ip, peer_mac, now_), aloe::net::ArpCache::Taught::Created) << "the peer's seed";
        }

        /// Flushes, then reads back what the stack put on the ring: its own transmissions, taken apart.
        [[nodiscard]] std::vector<aloe::frames::ParsedFrame> collect() {
            tcp_.flush(now_);
            std::ignore = queue_.flush();
            std::vector<aloe::frames::ParsedFrame> frames;
            std::array<Packet, 16> out;
            for (std::size_t count = port_.receive(0, out); count > 0; count = port_.receive(0, out)) {
                for (std::size_t index = 0; index < count; ++index) {
                    frames.push_back(aloe::frames::parse_frame(aloe::frames::bytes_of(out[index])).value());
                    out[index] = Packet{};
                }
            }
            return frames;
        }

        /// Puts the peer's frame on the ring and processes it: the ring must be empty of our own frames first.
        void receive(const std::span<const std::byte> frame) {
            auto packet = port_.allocate(0);
            ASSERT_TRUE(packet.has_value());
            ASSERT_TRUE(aloe::frames::fill(*packet, frame));
            std::array<Packet, 1> out{std::move(*packet)};
            ASSERT_EQ(port_.transmit(0, out), 1U);
            const std::size_t received = port_.receive(0, burst_);
            ASSERT_EQ(received, 1U) << "only the injected frame: our own were drained by collect()";
            ip_.process(std::span<Packet>{burst_}.first(received), now_);
            tcp_.process(ip_.received(aloe::wire::Ipv4Protocol::Tcp), now_);
            ASSERT_TRUE(burst_[0].empty()) << "taken or freed";
        }

        /// The handshake as the first case does it: listen, SYN, SYN-ACK read back, ACK; the Accepted connection.
        [[nodiscard]] Tcp::ConnectionType* accepted_connection() {
            if (!tcp_.listen(7).has_value()) {
                return nullptr;
            }
            receive(peer_.syn());
            const auto frames = collect();
            if (frames.size() != 1U) {
                return nullptr;
            }
            peer_.see(frames[0]);
            receive(peer_.ack());
            const auto event = tcp_.poll_event();
            return event.has_value() && event->events.accepted() ? event->connection : nullptr;
        }

        [[nodiscard]] static std::vector<std::byte> text(const char* s) {
            std::vector<std::byte> out;
            for (; *s != '\0'; ++s) {
                out.push_back(static_cast<std::byte>(*s));
            }
            return out;
        }
    };

}  // namespace

TEST_F(TcpRing, ScriptedPeerConnectsSendsAndCloses) {
    ASSERT_TRUE(tcp_.listen(7).has_value());
    receive(peer_.syn());
    auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
    EXPECT_EQ(frames[0].tcp->data_offset, 24U);
    EXPECT_EQ(frames[0].ipv4->total_length, 44U) << "20 of IPv4 and 24 of TCP: the 54-byte base plus the option";
    EXPECT_EQ(frames[0].ipv4->header_length, 20U);
    EXPECT_EQ(aloe::frames::l4_checksum_residue(*frames[0].ipv4, frames[0].l4), 0U)
        << "software checksum on a real mbuf";
    EXPECT_EQ(aloe::wire::internet_checksum(frames[0].ipv4_header), 0U);
    peer_.see(frames[0]);
    receive(peer_.ack());
    const auto event = tcp_.poll_event();
    ASSERT_TRUE(event.has_value());
    ASSERT_TRUE(event->events.accepted());
    auto& c = *event->connection;
    EXPECT_EQ(c.payload_mss(), 1460U);

    receive(aloe::frames::with_ipv4_options(peer_.data(text("hello ring")),
                                            2));  // options: a nonzero L4 offset in a real mbuf
    EXPECT_EQ(c.unread().size_bytes(), 10U);
    std::vector<std::byte> seen;
    for (const std::span<const std::byte> chunk : c.unread()) {
        seen.insert(seen.end(), chunk.begin(), chunk.end());
    }
    EXPECT_EQ(seen, text("hello ring"));
    c.consume(6);
    EXPECT_EQ(c.unread().size_bytes(), 4U) << "partial consumption keeps the mbuf";
    const auto reply = text("ring");
    const auto out   = c.prepare(reply.size());
    ASSERT_TRUE(out.has_value());
    std::ranges::copy(reply, out->begin());
    ASSERT_TRUE(c.commit(reply.size()));
    frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the reply carried the ACK";
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Psh, TcpFlag::Ack}));
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(frames[0].ipv4->total_length, 44U);
    EXPECT_EQ(aloe::frames::l4_checksum_residue(*frames[0].ipv4, frames[0].l4), 0U);
    const auto payload = aloe::frames::tcp_payload(frames[0]);
    EXPECT_EQ(std::vector<std::byte>(payload.begin(), payload.end()), reply);
    c.consume(4);

    receive(peer_.ack(frames[0]));
    EXPECT_EQ(c.unacknowledged(), 0U);
    receive(peer_.fin());
    EXPECT_TRUE(c.peer_closed());
    c.shutdown_write();
    frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Fin, TcpFlag::Ack}));
    receive(peer_.ack(frames[0]));
    EXPECT_EQ(c.state(), aloe::tcp::State::Closed);
    c.release();
    EXPECT_EQ(wheel_.pending(), 0U);
    // Slot and flow both gone: the flow left the table at `Closed` and the slot at `release()`, and only
    // `table_size()` shows a flow that a freed slot left behind.
    EXPECT_EQ(tcp_.slots_in_use(), 0U);
    EXPECT_EQ(tcp_.table_size(), 0U);
    EXPECT_EQ(tcp_.nodes_available(), tcp_.config().receive_pool) << "every mbuf went back";
    EXPECT_EQ(ip_.counters().dropped_martian, 0U);
    EXPECT_EQ(tcp_.counters().dropped_bad_checksum, 0U);
    EXPECT_EQ(tcp_.counters().connections_closed, 1U);
}

// The same echo with a peer that offers what a Linux or Aloe peer offers: SACK-permitted, window scaling with
// the shift Aloe's defaults choose, and timestamps. The negotiation two Aloe stacks reach, on real mbufs.
TEST_F(TcpRing, ScriptedPeerNegotiatesSackAndWindowScaling) {
    peer_.set_timestamps(1U);
    peer_.set_window_scale(3U);
    peer_.set_sack_permitted(true);
    ASSERT_TRUE(tcp_.listen(7).has_value());
    receive(peer_.syn());
    auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
    EXPECT_EQ(frames[0].tcp->data_offset, 40U) << "mss, sackOK and TS, nop and wscale: 20 bytes of options";
    EXPECT_EQ(frames[0].tcp->window, 65535U) << "a SYN-ACK's field is never scaled";
    const auto offered = aloe::wire::TcpOptions::parse(aloe::frames::tcp_options_of(frames[0]));
    ASSERT_TRUE(offered.has_value());
    EXPECT_TRUE(offered->sack_permitted);
    EXPECT_EQ(offered->window_scale, std::optional<std::uint8_t>{3U});
    EXPECT_TRUE(offered->timestamp_value.has_value());
    EXPECT_EQ(aloe::frames::l4_checksum_residue(*frames[0].ipv4, frames[0].l4), 0U);
    peer_.see(frames[0]);
    receive(peer_.ack());
    const auto event = tcp_.poll_event();
    ASSERT_TRUE(event.has_value());
    ASSERT_TRUE(event->events.accepted());
    auto& c = *event->connection;
    EXPECT_TRUE(c.sack());
    EXPECT_TRUE(c.window_scaling());
    EXPECT_TRUE(c.timestamps());
    EXPECT_EQ(c.window_shift(), 3U);
    EXPECT_EQ(c.peer_window_shift(), 3U);
    EXPECT_EQ(c.payload_mss(), 1448U);
    EXPECT_EQ(c.receive_budget(), 370688U) << "512 * 1448 / 2";

    receive(peer_.data(text("hello ring")));
    EXPECT_EQ(c.unread().size_bytes(), 10U);
    c.consume(10);
    const auto reply = text("ring");
    const auto out   = c.prepare(reply.size());
    ASSERT_TRUE(out.has_value());
    std::ranges::copy(reply, out->begin());
    ASSERT_TRUE(c.commit(reply.size()));
    frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the reply carried the ACK";
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(frames[0].tcp->window, 370688U >> 3U) << "the first ACK after the handshake states the scaled budget";
    EXPECT_EQ(frames[0].ipv4->total_length, 56U) << "20 of IPv4, 20 of TCP, 12 of timestamps and the reply";
    EXPECT_EQ(aloe::frames::l4_checksum_residue(*frames[0].ipv4, frames[0].l4), 0U);
    const auto payload = aloe::frames::tcp_payload(frames[0]);
    EXPECT_EQ(std::vector<std::byte>(payload.begin(), payload.end()), reply);

    peer_.see(frames[0]);
    receive(peer_.ack(frames[0]));
    EXPECT_EQ(c.unacknowledged(), 0U);
    receive(peer_.fin());
    EXPECT_TRUE(c.peer_closed());
    c.shutdown_write();
    frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Fin, TcpFlag::Ack}));
    peer_.see(frames[0]);
    receive(peer_.ack(frames[0]));
    EXPECT_EQ(c.state(), aloe::tcp::State::Closed);
    c.release();
    EXPECT_EQ(wheel_.pending(), 0U);
    // Slot and flow both gone: the flow left the table at `Closed` and the slot at `release()`, and only
    // `table_size()` shows a flow that a freed slot left behind.
    EXPECT_EQ(tcp_.slots_in_use(), 0U);
    EXPECT_EQ(tcp_.table_size(), 0U);
    EXPECT_EQ(tcp_.nodes_available(), tcp_.config().receive_pool) << "every mbuf went back";
    EXPECT_EQ(tcp_.counters().dropped_paws + tcp_.counters().dropped_bad_checksum, 0U);
    EXPECT_EQ(tcp_.counters().connections_closed, 1U);
}

TEST_F(TcpRing, ActiveOpenToScriptedPeer) {
    const auto connected = tcp_.connect({.address = peer_ip, .port = 40000}, now_);
    ASSERT_TRUE(connected.has_value());
    auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Syn});
    EXPECT_EQ(aloe::frames::l4_checksum_residue(*frames[0].ipv4, frames[0].l4), 0U);
    receive(peer_.syn_ack(frames[0]));
    const auto event = tcp_.poll_event();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.connected());
    frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the deferred handshake ACK";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].ipv4->total_length, 40U);
    peer_.see(frames[0]);
    const auto payload = aloe::frames::pattern(2000);
    EXPECT_EQ((*connected)->try_send(payload), 2000U);
    frames = collect();
    ASSERT_EQ(frames.size(), 2U) << "1460 and 540";
    EXPECT_EQ(aloe::frames::tcp_payload(frames[0]).size(), 1460U);
    EXPECT_EQ(aloe::frames::tcp_payload(frames[1]).size(), 540U);
    EXPECT_EQ(frames[0].ipv4->total_length, 1500U) << "a full MTU on a real mbuf";
    for (const auto& frame : frames) {
        EXPECT_EQ(aloe::frames::l4_checksum_residue(*frame.ipv4, frame.l4), 0U);
    }
    receive(peer_.ack(frames[1]));
    EXPECT_EQ((*connected)->acknowledged(), (*connected)->committed());
    (*connected)->release();
    std::ignore = collect();
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_F(TcpRing, ALostSegmentIsResentOnRealMbufsAndTheRingReadsACopy) {
    auto* c = accepted_connection();
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    tcp_.flush(now_);
    std::ignore = queue_.flush();
    EXPECT_TRUE(tcp_.sent_segment(*c, 0).packet.lent()) << "the ring never frees: the receiver does";
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_FALSE(tcp_.sent_segment(*c, 0).packet.lent()) << "the ring read a copy and dropped the shared mbuf";
    now_              += 200ms;
    std::ignore        = wheel_.advance(now_);
    const auto resent  = collect();
    ASSERT_EQ(resent.size(), 1U) << "resent from the same mbuf, read back as a copy";
    EXPECT_EQ(resent[0].l4.size(), sent[0].l4.size());
    EXPECT_TRUE(std::ranges::equal(aloe::frames::tcp_payload(resent[0]), aloe::frames::tcp_payload(sent[0])));
    EXPECT_EQ(tcp_.counters().retransmits, 1U);
    EXPECT_EQ(tcp_.counters().retransmits_copied, 0U);
    receive(peer_.ack(resent[0]));
    EXPECT_EQ(c->queued_segments(), 0U);
}
