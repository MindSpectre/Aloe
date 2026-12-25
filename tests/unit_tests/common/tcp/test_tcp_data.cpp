#include <algorithm>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tcp_fixture.hpp>

namespace {

    using namespace std::chrono_literals;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using aloe::wire::TcpSequence;
    using TcpReceive = aloe::testing::TcpFixture;

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpReceive,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

    class TcpDirect : public aloe::testing::TcpFixture {
    protected:
        void inject(const std::span<const std::byte> frame) {
            auto packet = harness_->allocate(0);
            ASSERT_TRUE(packet);
            ASSERT_TRUE(aloe::frames::fill(*packet, frame));
            std::array<Packet, 1> out{std::move(*packet)};
            ASSERT_EQ(harness_->transmit(0, out), 1U);
        }

        template <typename Handler>
        void deliver(Handler&& handler) {
            last_burst_ = queue_.receive(burst_);
            ip_.process(std::span<Packet>{burst_}.first(last_burst_), now_);
            tcp_->process(ip_.received(aloe::wire::Ipv4Protocol::Tcp), now_, handler);
            tcp_->process_errors(ip_.errors(), now_);
        }
    };

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpDirect,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

    // A maximum IPv4 datagram fills 65535 bytes behind the Ethernet header. Only the frame offset needs more
    // than 16 bits, and only after a read or a trim.
    struct MaximumMtuPorts {
        aloe::fabric::Fabric fabric;
        aloe::fabric::Port& harness;
        aloe::fabric::Port& port;

        explicit MaximumMtuPorts(const aloe::fabric::EmulatedOffloads offloads)
            : harness{add_port(aloe::testing::harness_mac, offloads)},
              port{add_port(aloe::testing::stack_mac, offloads)} {
        }

        aloe::fabric::Port& add_port(const aloe::wire::MacAddress mac, const aloe::fabric::EmulatedOffloads offloads) {
            return fabric.add_port(
                {.mac = mac, .mtu = 65535, .data_capacity = 65549, .pool_size = 16, .offloads = offloads});
        }
    };

    class TcpMaximumMtu : public ::testing::TestWithParam<aloe::fabric::EmulatedOffloads>,
                          protected MaximumMtuPorts,
                          protected aloe::testing::TcpHarness<aloe::fabric::Port> {
    protected:
        TcpMaximumMtu()
            : MaximumMtuPorts{GetParam()},
              TcpHarness{fabric, harness, port} {
        }
    };

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpMaximumMtu,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

    using TcpSend         = aloe::testing::TcpFixture;
    using TcpSendRefusing = aloe::testing::TcpRefusingFixture;

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpSend,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpSendRefusing,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

    /// A stack without congestion control and a send cap of 64 over a port of 256 packets: the peer's window is the
    /// only limit on the flight.
    class TcpScaledSend : public ::testing::TestWithParam<aloe::fabric::EmulatedOffloads>,
                          protected aloe::testing::detail::FabricPair,
                          protected aloe::testing::TcpHarness<aloe::fabric::Port, aloe::tcp::NoCongestionControl> {
    protected:
        TcpScaledSend()
            : FabricPair{GetParam(), 1, 256},
              TcpHarness{fabric, harness, port, {.send_segments = 64}} {
        }
    };

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpScaledSend,
                             ::testing::Values(aloe::fabric::EmulatedOffloads::None,
                                               aloe::fabric::EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

    [[nodiscard]] std::vector<std::byte> payload_of(const aloe::frames::ParsedFrame& frame) {
        const auto bytes = aloe::frames::tcp_payload(frame);
        return {bytes.begin(), bytes.end()};
    }

    /// The packets the port's queue-0 pool can still supply: drawn out, counted, and returned.
    [[nodiscard]] std::size_t free_packets(aloe::fabric::Port& port) {
        std::vector<aloe::fabric::Packet> taken;
        for (auto packet = port.allocate(0); packet.has_value(); packet = port.allocate(0)) {
            taken.push_back(std::move(*packet));
        }
        return taken.size();
    }

    [[nodiscard]] std::vector<std::byte> text(const char* s) {
        std::vector<std::byte> out;
        for (; *s != '\0'; ++s) {
            out.push_back(static_cast<std::byte>(*s));
        }
        return out;
    }

    /// The unread bytes copied out: for assertions only; the brick itself never copies.
    template <typename C>
    [[nodiscard]] std::vector<std::byte> unread_of(const C& c) {
        std::vector<std::byte> out;
        for (const std::span<const std::byte> chunk : c.unread()) {
            out.insert(out.end(), chunk.begin(), chunk.end());
        }
        return out;
    }

    /// The bytes of `parts`, one after another.
    [[nodiscard]] std::vector<std::byte> joined(const std::initializer_list<std::span<const std::byte>> parts) {
        std::vector<std::byte> out;
        for (const std::span<const std::byte> part : parts) {
            out.insert(out.end(), part.begin(), part.end());
        }
        return out;
    }

    constexpr TcpFlags data_flags{TcpFlag::Psh, TcpFlag::Ack};

    template <typename C>
    [[nodiscard]] std::vector<std::size_t> chunk_sizes(const C& c) {
        std::vector<std::size_t> out;
        for (const std::span<const std::byte> chunk : c.unread()) {
            out.push_back(chunk.size());
        }
        return out;
    }

}  // namespace

TEST_P(TcpDirect, TheReplyAcknowledgesBorrowedBytesWithoutTakingAReceiveNode) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto reserve = tcp_->reserved_nodes_available();
    const auto shared  = tcp_->nodes_available();
    const auto tick    = text("tick");
    const auto order   = text("reply");
    inject(peer_.data(tick));
    unsigned calls = 0;
    deliver([&](auto& connection, std::span<const std::byte> bytes) noexcept {
        ++calls;
        EXPECT_EQ(&connection, c);
        EXPECT_TRUE(std::ranges::equal(bytes, tick));
        EXPECT_TRUE(connection.unread().empty());
        EXPECT_EQ(tcp_->reserved_nodes_available(), reserve);
        EXPECT_EQ(tcp_->nodes_available(), shared);
        EXPECT_EQ(connection.try_send(order), order.size());
        return bytes.size();
    });
    EXPECT_EQ(calls, 1U);
    EXPECT_TRUE(c->unread().empty());
    EXPECT_FALSE(poll());
    const auto out = collect();
    ASSERT_EQ(out.size(), 1U);
    EXPECT_EQ(out.front().tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_TRUE(std::ranges::equal(aloe::frames::tcp_payload(out.front()), order));
    EXPECT_EQ(tcp_->counters().pure_acks_sent, 0U);
}

TEST_P(TcpDirect, OneInPlaceReplyAcknowledgesTheBorrowedTick) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto sequence = c->committed();
    inject(peer_.data(text("tick")));
    unsigned fills = 0;
    deliver([&](auto& connection, std::span<const std::byte> bytes) noexcept {
        EXPECT_TRUE(connection.try_send(bytes.size() + 1, [&](std::span<std::byte> out) noexcept {
            ++fills;
            ASSERT_EQ(out.size(), 5U);
            std::ranges::copy(bytes, out.begin());
            out.back() = std::byte{'!'};
        }));
        return bytes.size();
    });
    EXPECT_EQ(fills, 1U);
    EXPECT_EQ(c->committed(), sequence + 5U);
    EXPECT_EQ(c->queued_segments(), 1U);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames.front().tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_TRUE(std::ranges::equal(aloe::frames::tcp_payload(frames.front()), text("tick!")));
    receive(peer_.ack(frames.front()));
    EXPECT_EQ(c->queued_segments(), 0U);
    EXPECT_EQ(c->delivered(), 5U);
}

TEST_P(TcpDirect, AShortReadQueuesOnlyTheSuffixAndPreservesOrderAcrossTheBurst) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto reserve = tcp_->reserved_nodes_available();
    inject(peer_.data(text("abc")));
    inject(peer_.data(text("def")));
    unsigned calls = 0;
    auto prefix    = [&](auto&, std::span<const std::byte>) noexcept {
        ++calls;
        return std::size_t{2};
    };
    deliver(prefix);
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(c->unread().size_bytes(), 4U);
    EXPECT_EQ(unread_of(*c), text("cdef"));
    EXPECT_EQ(tcp_->reserved_nodes_available(), reserve - 1);
    const auto event = poll();
    ASSERT_TRUE(event);
    EXPECT_TRUE(event->events.readable());
    EXPECT_FALSE(poll());
    c->consume(4);
    EXPECT_EQ(tcp_->reserved_nodes_available(), reserve);
    inject(peer_.data(text("gh")));
    deliver(prefix);
    EXPECT_EQ(calls, 2U);
    EXPECT_TRUE(c->unread().empty());
    EXPECT_FALSE(poll());
}

TEST_P(TcpDirect, DirectReplyRespectsTheLastReceiveSlot) {
    configure_tcp({.receive_segments = 1, .receive_window = 8});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    inject(peer_.data(text("ab")));
    deliver([&](auto& connection, std::span<const std::byte> bytes) noexcept {
        EXPECT_EQ(connection.try_send(bytes.first(1)), 1U);
        return std::size_t{1};
    });
    EXPECT_EQ(unread_of(*c), text("b"));
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames.front().tcp->window, 0U);
    c->consume(1);
    const auto reopened = collect();
    ASSERT_EQ(reopened.size(), 1U);
    EXPECT_EQ(reopened.front().tcp->window, 8U);
    peer_.see(reopened.front());
    receive(peer_.data(text("c")));
    EXPECT_EQ(unread_of(*c), text("c"));
    EXPECT_EQ(tcp_->counters().dropped_no_slot, 0U);
}

TEST_P(TcpDirect, AFullReadReopensTheBorrowedSlotAtFlush) {
    configure_tcp({.receive_segments = 1, .receive_window = 8});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto reserve = tcp_->reserved_nodes_available();
    inject(peer_.data(text("ab")));
    deliver([&](auto& connection, std::span<const std::byte> bytes) noexcept {
        EXPECT_EQ(tcp_->reserved_nodes_available(), reserve);
        EXPECT_EQ(connection.try_send(bytes), bytes.size());
        return bytes.size();
    });
    EXPECT_TRUE(c->unread().empty());
    EXPECT_EQ(tcp_->reserved_nodes_available(), reserve);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(frames[0].tcp->window, 0U);
    EXPECT_EQ(frames[1].tcp->window, 8U);
    EXPECT_EQ(frames[1].tcp->acknowledgement, peer_.snd_nxt());
}

TEST_P(TcpDirect, QueuedReplyRespectsTheLastReceiveSlot) {
    configure_tcp({.receive_segments = 1, .receive_window = 8});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(text("ab")));
    ASSERT_EQ(c->try_send(text("a")), 1U);
    c->consume(1);
    EXPECT_EQ(unread_of(*c), text("b"));
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames.front().tcp->window, 0U);
}

TEST_P(TcpDirect, ADeclinedSegmentIsReadableAndTheWindowReopensOnConsume) {
    configure_tcp({.receive_segments = 1, .receive_window = 4});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    inject(peer_.data(text("abcd")));
    bool called = false;
    deliver([&](auto&, std::span<const std::byte>) noexcept {
        called = true;
        return std::size_t{0};
    });
    EXPECT_TRUE(called);
    EXPECT_EQ(unread_of(*c), text("abcd"));
    const auto closed = collect();
    ASSERT_EQ(closed.size(), 1U);
    EXPECT_EQ(closed[0].tcp->window, 0U);
    c->consume(4);
    const auto opened = collect();
    ASSERT_EQ(opened.size(), 1U);
    EXPECT_EQ(opened[0].tcp->window, 4U);
}

TEST_P(TcpDirect, ReassemblyAndFinKeepTheNormalStreamEvents) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    auto unexpected = [](auto&, std::span<const std::byte> bytes) noexcept {
        ADD_FAILURE() << "out-of-order data, gap fills and FIN use the queue";
        return bytes.size();
    };
    inject(peer_.segment({TcpFlag::Ack}, text("cd"), peer_.snd_nxt() + 2, peer_.rcv_nxt()));
    deliver(unexpected);
    EXPECT_EQ(c->out_of_order_segments(), 1U);
    inject(peer_.data(text("ab")));
    deliver(unexpected);
    EXPECT_EQ(unread_of(*c), text("abcd"));
    c->consume(4);
    std::ignore = poll();
    inject(peer_.segment({TcpFlag::Ack, TcpFlag::Fin}, text("ef"), peer_.snd_nxt() + 2, peer_.rcv_nxt()));
    deliver(unexpected);
    EXPECT_TRUE(c->peer_closed());
    EXPECT_EQ(unread_of(*c), text("ef"));
    const auto end = poll();
    ASSERT_TRUE(end);
    EXPECT_TRUE(end->events.readable());
}

TEST_P(TcpDirect, SetupDataWaitsForAcceptanceAndDirectReadsResumeAfterDraining) {
    ASSERT_TRUE(tcp_->listen(aloe::testing::tcp_listen_port));
    receive(peer_.syn());
    const auto handshake = collect();
    ASSERT_EQ(handshake.size(), 1U);
    peer_.see(handshake[0]);
    unsigned calls = 0;
    auto read      = [&](auto&, std::span<const std::byte> bytes) noexcept {
        ++calls;
        return bytes.size();
    };
    inject(peer_.data(text("a")));
    inject(peer_.data(text("b")));
    deliver(read);
    EXPECT_EQ(calls, 0U);
    const auto opened = poll();
    ASSERT_TRUE(opened);
    EXPECT_TRUE(opened->events.accepted());
    EXPECT_TRUE(opened->events.readable());
    auto& c = *opened->connection;
    EXPECT_EQ(unread_of(c), text("ab"));
    c.consume(2);
    inject(peer_.data(text("c")));
    deliver(read);
    EXPECT_EQ(calls, 1U);
    EXPECT_FALSE(poll());
}

TEST_P(TcpDirect, AReplyInTheCallbackDoesNotAdvertiseUnconsumedSpace) {
    configure_tcp({.receive_segments = 2, .receive_window = 8, .receive_reserved = 0});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto free = tcp_->nodes_available();
    inject(peer_.data(text("abcdefgh")));
    deliver([&](auto& connection, std::span<const std::byte> bytes) noexcept {
        EXPECT_EQ(tcp_->nodes_available(), free);
        EXPECT_EQ(connection.try_send(bytes.first(1)), 1U);
        return std::size_t{2};
    });
    EXPECT_EQ(unread_of(*c), text("cdefgh"));
    EXPECT_EQ(tcp_->nodes_available(), free - 1);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(frames[0].tcp->window, 0U);
    c->consume(6);
    EXPECT_EQ(tcp_->nodes_available(), free);
    const auto update = collect();
    ASSERT_EQ(update.size(), 1U);
    EXPECT_EQ(update[0].tcp->window, 8U);
}

TEST_P(TcpDirect, FullConsumptionKeepsTheDelayedAckAndTheNextDataAckEvent) {
    configure_tcp({.delayed_ack = 10ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(text("prior")), 5U);
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    peer_.see(sent.front());
    inject(peer_.data(text("tick")));
    deliver([](auto&, std::span<const std::byte> bytes) noexcept { return bytes.size(); });
    const auto event = poll();
    ASSERT_TRUE(event);
    EXPECT_TRUE(event->events.acked());
    EXPECT_FALSE(event->events.readable());
    EXPECT_EQ(c->delivered(), 5U);
    EXPECT_TRUE(collect().empty());
    advance(10ms);
    const auto ack = collect();
    ASSERT_EQ(ack.size(), 1U);
    EXPECT_EQ(ack[0].tcp->acknowledgement, peer_.snd_nxt());
}

TEST_P(TcpDirect, ReleaseFromTheCallbackDoesNotResurrectASuffix) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto reserve = tcp_->reserved_nodes_available();
    inject(peer_.data(text("end")));
    deliver([](auto& connection, std::span<const std::byte>) noexcept {
        connection.release();
        return std::size_t{0};
    });
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    EXPECT_EQ(tcp_->reserved_nodes_available(), reserve);
    EXPECT_FALSE(poll());
    const auto out = collect();
    ASSERT_EQ(out.size(), 1U);
    EXPECT_TRUE(out[0].tcp->flags.has(TcpFlag::Rst));
}

TEST_P(TcpReceive, ThreeSegmentsGiveThreeChunksAndConsumeCrossesBoundaries) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const std::size_t nodes = tcp_->nodes_available();
    receive(peer_.data(text("abc")));
    EXPECT_EQ(tcp_->nodes_available(), nodes) << "the first packet uses the connection's reserve";
    auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.readable());
    receive(peer_.data(text("defgh")));
    receive(peer_.data(text("ij")));
    EXPECT_EQ(tcp_->pending_events(), 1U) << "three Readable raises, one entry";
    EXPECT_EQ(c->unread().size_bytes(), 10U);
    EXPECT_EQ(chunk_sizes(*c), (std::vector<std::size_t>{3, 5, 2}));
    EXPECT_EQ(unread_of(*c), text("abcdefghij"));
    EXPECT_EQ(tcp_->nodes_available(), nodes - 2);
    EXPECT_TRUE(burst_empty()) << "the held packets were moved out of the burst";
    EXPECT_TRUE(collect_queued().empty()) << "ordinary in-order data waits for flush";

    c->consume(4);
    EXPECT_EQ(c->unread().size_bytes(), 6U);
    EXPECT_EQ(chunk_sizes(*c), (std::vector<std::size_t>{4, 2}));
    EXPECT_EQ(unread_of(*c), text("efghij"));
    EXPECT_EQ(tcp_->nodes_available(), nodes - 1) << "the two remaining packets need one shared node";
    c->consume(6);
    EXPECT_TRUE(c->unread().empty());
    EXPECT_EQ(tcp_->nodes_available(), nodes);

    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one coalesced ACK for the three segments";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].tcp->acknowledgement, TcpSequence{aloe::testing::tcp_peer_isn + 11});
    EXPECT_EQ(frames[0].tcp->window, aloe::testing::tcp_fabric_budget - 10U)
        << "everything consumed, but ten bytes is less than a full segment: the edge stands";
    EXPECT_EQ(tcp_->counters().pure_acks_sent, 1U);
}

TEST_P(TcpReceive, FinalHandshakeAckCarriesData) {
    ASSERT_TRUE(tcp_->listen(aloe::testing::tcp_listen_port).has_value());
    receive(peer_.syn());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    peer_.see(frames[0]);
    receive(peer_.data(text("abc")));  // the peer's ACK completing the handshake, with its first bytes
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.accepted());
    EXPECT_TRUE(event->events.readable());
    auto& c = *event->connection;
    EXPECT_EQ(c.state(), aloe::tcp::State::Established);
    EXPECT_EQ(c.unread().size_bytes(), 3U);
    EXPECT_EQ(unread_of(c), text("abc"));
    EXPECT_EQ(tcp_->counters().connections_accepted, 1U);
    EXPECT_EQ(tcp_->counters().dropped_out_of_window, 0U) << "the window was offered with the SYN-ACK";
}

TEST_P(TcpReceive, OverlapIsTrimmedByOffsetAndDuplicatesAckedAtOnce) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(text("abcdef")));
    // A retransmission starting three bytes back, carrying three new bytes.
    receive(peer_.segment(
        {TcpFlag::Psh, TcpFlag::Ack}, text("defghi"), TcpSequence{aloe::testing::tcp_peer_isn + 4}, peer_.rcv_nxt()));
    EXPECT_EQ(c->unread().size_bytes(), 9U);
    EXPECT_EQ(unread_of(*c), text("abcdefghi"));
    EXPECT_EQ(chunk_sizes(*c), (std::vector<std::size_t>{6, 3})) << "the second chunk starts after the trimmed prefix";
    EXPECT_EQ(tcp_->counters().dropped_duplicate, 0U);
    EXPECT_TRUE(collect_queued().empty());
    // A fully duplicate segment: dropped, and acknowledged before the next segment is processed.
    receive(peer_.segment(
        {TcpFlag::Psh, TcpFlag::Ack}, text("abc"), TcpSequence{aloe::testing::tcp_peer_isn + 1}, peer_.rcv_nxt()));
    EXPECT_EQ(tcp_->counters().dropped_duplicate, 1U);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->acknowledgement, TcpSequence{aloe::testing::tcp_peer_isn + 10});
    EXPECT_EQ(c->unread().size_bytes(), 9U);
}

TEST_P(TcpReceive, ChecksumVerdicts) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    peer_.spec().checksums = aloe::frames::Checksums::Wrong;
    receive(peer_.data(text("bad")));
    peer_.rewind(3);
    EXPECT_EQ(tcp_->counters().dropped_bad_checksum, 1U)
        << (offloads() ? "the device's Bad verdict" : "the software check");
    EXPECT_TRUE(c->unread().empty());
    EXPECT_TRUE(collect().empty()) << "nothing is acknowledged";
    peer_.spec().checksums = aloe::frames::Checksums::Correct;
    receive(peer_.data(text("good")));
    EXPECT_EQ(c->unread().size_bytes(), 4U);
    EXPECT_EQ(tcp_->counters().dropped_bad_checksum, 1U);
}

TEST_P(TcpMaximumMtu, PartialReadsCrossTheLastSixteenBitOffset) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto payload = aloe::frames::pattern(tcp_->advertised_mss());
    ASSERT_EQ(payload.size(), 65495U);
    receive(peer_.data(payload));
    ASSERT_EQ(c->unread().size_bytes(), payload.size());
    c->consume(payload.size() - 14);  // the next byte is at frame offset 65535
    ASSERT_TRUE(std::ranges::equal(c->unread().front(), std::span{payload}.last(14)));
    c->consume(1);
    ASSERT_EQ(c->unread().size_bytes(), 13U);
    EXPECT_TRUE(std::ranges::equal(c->unread().front(), std::span{payload}.last(13)));
}

TEST_P(TcpMaximumMtu, JoiningAnOverlapKeepsTheTailOfTheHeldPacket) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto bytes = aloe::frames::pattern(tcp_->advertised_mss() + 1U);
    receive(peer_.segment(data_flags, std::span{bytes}.subspan(1), peer_.snd_nxt() + 1U, peer_.rcv_nxt()));
    ASSERT_EQ(c->out_of_order_bytes(), tcp_->advertised_mss());
    // Filling the one-byte gap trims the held packet to its last 13 bytes, starting at frame offset 65536.
    receive(peer_.data(std::span{bytes}.first(bytes.size() - 13)));
    EXPECT_EQ(c->out_of_order_bytes(), 0U);
    EXPECT_EQ(unread_of(*c), bytes);
}

TEST_P(TcpMaximumMtu, TrimmingAnIncomingOverlapKeepsTheTailOfTheNewPacket) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto bytes = aloe::frames::pattern(tcp_->advertised_mss());
    const auto start = peer_.snd_nxt();
    receive(peer_.data(std::span{bytes}.first(bytes.size() - 13)));
    receive(peer_.segment(data_flags, bytes, start, peer_.rcv_nxt()));
    EXPECT_EQ(unread_of(*c), bytes);
}

TEST_P(TcpMaximumMtu, AnOverlapAboveAGapTrimsTheNewPacketBeforeInsertion) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto bytes = aloe::frames::pattern(tcp_->advertised_mss() + 2U);
    const auto first = std::span{bytes}.subspan(1, bytes.size() - 14);
    receive(peer_.segment(data_flags, first, peer_.snd_nxt() + 1U, peer_.rcv_nxt()));
    receive(peer_.segment(data_flags, std::span{bytes}.subspan(2), peer_.snd_nxt() + 2U, peer_.rcv_nxt()));
    ASSERT_EQ(c->out_of_order_bytes(), bytes.size() - 1);
    receive(peer_.data(std::span{bytes}.first(1)));
    EXPECT_EQ(unread_of(*c), bytes);
}

TEST_P(TcpReceive, Ipv4OptionsShiftThePayload) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(aloe::frames::with_ipv4_options(peer_.data(text("options")), 2));
    EXPECT_EQ(c->unread().size_bytes(), 7U);
    EXPECT_EQ(unread_of(*c), text("options"));
}

TEST_P(TcpReceive, ATruncatedDatagramIsDroppedBeforeRetainingOrAcknowledgingData) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto nodes = tcp_->nodes_available();
    const auto frame = peer_.data(text("abc"));
    auto packet      = port.allocate(0);
    ASSERT_TRUE(packet.has_value());
    ASSERT_TRUE(aloe::frames::fill(*packet, frame));
    ip_.process(std::span{&*packet, 1}, now_);
    auto datagrams = ip_.received(aloe::wire::Ipv4Protocol::Tcp);
    ASSERT_EQ(datagrams.size(), 1U);
    // Simulate inconsistent metadata at the IP/TCP boundary, after IPv4 checked the original packet.
    datagrams.front().packet.trim_back(1);
    tcp_->process(datagrams, now_);
    EXPECT_EQ(tcp_->counters().dropped_bad_slice, 1U);
    EXPECT_EQ(tcp_->nodes_available(), nodes);
    EXPECT_TRUE(c->unread().empty());
    EXPECT_TRUE(collect().empty());
    receive(frame);
    EXPECT_EQ(unread_of(*c), text("abc"));
}

TEST_P(TcpReceive, BadHeadersAndMalformedOptionsAreDroppedSilently) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    auto frame          = peer_.data(text("x"));
    frame[14 + 20 + 12] = std::byte{0x40};  // data offset 16: under the fixed header
    receive(frame);
    EXPECT_EQ(tcp_->counters().dropped_bad_header, 1U);
    peer_.rewind(1);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto syn          = other.syn();
    syn[14 + 20 + 21] = std::byte{0};  // the MSS option with length 0
    receive(syn);
    EXPECT_EQ(tcp_->counters().dropped_bad_header, 2U);
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(tcp_->table_size(), 1U);
    EXPECT_TRUE(c->unread().empty());
}

TEST_P(TcpReceive, SlotCapDropsWithoutAdvancingAndRecovers) {
    configure_tcp({.receive_segments = 2});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(text("a")));
    receive(peer_.data(text("b")));
    receive(peer_.data(text("c")));
    EXPECT_EQ(tcp_->counters().dropped_no_slot, 1U);
    EXPECT_EQ(c->unread().size_bytes(), 2U);
    auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U) << "a refused segment is acknowledged at once";
    EXPECT_EQ(frames[0].tcp->acknowledgement, TcpSequence{aloe::testing::tcp_peer_isn + 3}) << "the last accepted byte";
    EXPECT_EQ(frames[0].tcp->window, 0U);
    receive(peer_.data(text("d")));  // a gap now: `c` was never accepted
    EXPECT_EQ(tcp_->counters().dropped_out_of_window, 1U) << "the old offer no longer admits data above a gap";
    frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->acknowledgement, TcpSequence{aloe::testing::tcp_peer_isn + 3});
    c->consume(1);
    frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->window, aloe::testing::tcp_fabric_mss - 1U);
    peer_.rewind(2);
    receive(peer_.data(text("c")));
    EXPECT_EQ(c->unread().size_bytes(), 2U);
    EXPECT_EQ(unread_of(*c), text("bc"));
    receive(peer_.data(text("d")));
    EXPECT_EQ(tcp_->counters().dropped_no_slot, 2U) << "two slots, both held";
}

TEST_P(TcpReceive, ADrainedFlowKeepsReceivingWithTheSharedPoolFull) {
    configure_tcp({.connections = 2, .receive_segments = 2, .receive_pool = 1});
    auto* first = open_passive(peer_);
    ASSERT_NE(first, nullptr);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto* second = open_passive(other);
    ASSERT_NE(second, nullptr);
    receive(peer_.data(text("a")));
    receive(peer_.data(text("b")));
    ASSERT_EQ(tcp_->nodes_available(), 0U);
    std::ignore = collect();
    std::ignore = poll();

    // More rounds than there are slots, without a read on the first flow.
    for (const auto* payload : {"one", "two", "three", "four"}) {
        receive(other.data(text(payload)));
        const auto event = poll();
        ASSERT_TRUE(event && event->connection == second && event->events.readable());
        ASSERT_EQ(unread_of(*second), text(payload));
        const auto frames = collect();
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames[0].tcp->acknowledgement, other.snd_nxt());
        second->consume(second->unread().size_bytes());
        EXPECT_EQ(tcp_->nodes_available(), 0U);
    }
    EXPECT_EQ(unread_of(*first), text("ab"));
    EXPECT_EQ(tcp_->counters().dropped_no_node, 0U);
    first->consume(2);
    EXPECT_EQ(tcp_->nodes_available(), 1U);
}

TEST_P(TcpReceive, EachFlowUsesItsReserveBeforeSharingAndReturnsOverflowFirst) {
    configure_tcp({.connections = 2, .receive_segments = 4, .receive_pool = 2, .receive_reserved = 2});
    ASSERT_EQ(tcp_->reserved_nodes_available(), 4U);
    auto* first = open_passive(peer_);
    ASSERT_NE(first, nullptr);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto* second = open_passive(other);
    ASSERT_NE(second, nullptr);
    receive(peer_.data(text("ab")));
    receive(peer_.data(text("c")));
    EXPECT_EQ(tcp_->nodes_available(), 2U);
    receive(peer_.data(text("d")));
    receive(peer_.data(text("e")));
    ASSERT_EQ(tcp_->nodes_available(), 0U);
    EXPECT_EQ(tcp_->reserved_nodes_available(), 2U);
    receive(other.data(text("x")));
    receive(other.data(text("y")));
    ASSERT_EQ(unread_of(*second), text("xy"));
    EXPECT_EQ(tcp_->reserved_nodes_available(), 0U);
    first->consume(1);
    EXPECT_EQ(tcp_->nodes_available(), 0U) << "the first packet still holds b";
    first->consume(1);
    ASSERT_EQ(tcp_->nodes_available(), 1U);
    receive(other.data(text("z")));
    EXPECT_EQ(tcp_->nodes_available(), 0U);
    EXPECT_EQ(unread_of(*second), text("xyz"));
    EXPECT_EQ(unread_of(*first), text("cde"));
    first->consume(3);
    second->consume(3);
    EXPECT_EQ(tcp_->nodes_available(), 2U);
    EXPECT_EQ(tcp_->reserved_nodes_available(), 4U);
    EXPECT_EQ(tcp_->counters().dropped_no_node, 0U);
}

TEST_P(TcpReceive, AJoinedRunUsesTheRemainingReserveBeforeSharedNodes) {
    configure_tcp({.connections = 1, .receive_segments = 7, .receive_pool = 3, .receive_reserved = 4});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto base = peer_.snd_nxt();
    receive(peer_.segment(data_flags, text("c"), base + 2U, peer_.rcv_nxt()));
    receive(peer_.segment(data_flags, text("d"), base + 3U, peer_.rcv_nxt()));
    receive(peer_.segment(data_flags, text("e"), base + 4U, peer_.rcv_nxt()));
    ASSERT_EQ(tcp_->nodes_available(), 0U);
    receive(peer_.data(text("a")));
    receive(peer_.data(text("b")));
    ASSERT_EQ(unread_of(*c), text("abcde"));
    EXPECT_EQ(tcp_->nodes_available(), 2U) << "two of the three joined packets now fit in the reserve";
    EXPECT_EQ(tcp_->reserved_nodes_available(), 0U);
    c->consume(1);
    EXPECT_EQ(tcp_->nodes_available(), 3U);
    c->consume(4);
    EXPECT_EQ(tcp_->nodes_available(), 3U);
    EXPECT_EQ(tcp_->reserved_nodes_available(), 4U);
}

TEST_P(TcpReceive, AZeroReserveSharesEveryReceiveNode) {
    configure_tcp({.connections = 1, .receive_segments = 2, .receive_pool = 2, .receive_reserved = 0});
    EXPECT_EQ(tcp_->reserved_nodes_available(), 0U);
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(text("a")));
    EXPECT_EQ(tcp_->nodes_available(), 1U);
    receive(peer_.data(text("b")));
    EXPECT_EQ(tcp_->nodes_available(), 0U);
    c->consume(2);
    EXPECT_EQ(tcp_->nodes_available(), 2U);
}

TEST_P(TcpReceive, APartialReadKeepsTheReserveAndRefusedDataDoesNotAdvanceRcvNxt) {
    configure_tcp({.connections = 3, .receive_segments = 2, .receive_pool = 1});
    auto* first = open_passive(peer_);
    ASSERT_NE(first, nullptr);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto* second = open_passive(other);
    ASSERT_NE(second, nullptr);
    aloe::frames::TcpPeer active{aloe::testing::peer_spec(40002), TcpSequence{3000U}};
    auto* third = open_passive(active);
    ASSERT_NE(third, nullptr);
    receive(peer_.data(text("a")));
    receive(peer_.data(text("b")));
    receive(other.data(text("xy")));
    ASSERT_EQ(unread_of(*second), text("xy"));
    second->consume(1);
    std::ignore     = collect();
    const auto next = other.data(text("z"));
    receive(next);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->acknowledgement, TcpSequence{2003U}) << "only xy was accepted";
    EXPECT_EQ(frames[0].tcp->destination_port, 40001U);
    EXPECT_EQ(frames[0].tcp->window, aloe::testing::tcp_fabric_mss - 2U)
        << "shared pool exhaustion alone leaves the offer intact";
    EXPECT_EQ(unread_of(*second), text("y"));
    receive(active.data(text("third")));
    EXPECT_EQ(unread_of(*third), text("third"));
    second->consume(1);
    receive(next);
    EXPECT_EQ(unread_of(*second), text("z"));
    EXPECT_EQ(tcp_->counters().dropped_no_node, 1U);
}

TEST_P(TcpReceive, ReleasingAnUnreadReserveRestoresItForTheNextConnection) {
    configure_tcp({.connections = 2, .receive_segments = 3, .receive_pool = 1, .receive_reserved = 2});
    ASSERT_NE(open_passive(peer_), nullptr);
    receive(peer_.data(text("a")));
    receive(peer_.data(text("b")));
    receive(peer_.data(text("c")));
    std::ignore = collect();
    std::ignore = poll();
    for (std::uint16_t peer_port = 40001; peer_port <= 40004; ++peer_port) {
        aloe::frames::TcpPeer other{aloe::testing::peer_spec(peer_port), TcpSequence{2000U}};
        auto* c = open_passive(other);
        ASSERT_NE(c, nullptr);
        receive(other.data(text("x")));
        receive(other.data(text("y")));
        ASSERT_EQ(unread_of(*c), text("xy"));
        c->release();
        std::ignore = collect();
        EXPECT_EQ(tcp_->nodes_available(), 0U);
        EXPECT_EQ(tcp_->reserved_nodes_available(), 2U);
    }
}

TEST_P(TcpReceive, OnlyInOrderDataCanUseTheReserveAndJoinAHeldRange) {
    configure_tcp({.connections = 2, .receive_segments = 2, .receive_pool = 1});
    ASSERT_NE(open_passive(peer_), nullptr);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto* c = open_passive(other);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(text("a")));
    receive(other.segment(data_flags, text("y"), other.snd_nxt() + 1U, other.rcv_nxt()));
    ASSERT_EQ(tcp_->nodes_available(), 0U);
    receive(other.segment(data_flags, text("z"), other.snd_nxt() + 2U, other.rcv_nxt()));
    ASSERT_EQ(tcp_->counters().dropped_out_of_order, 1U);
    receive(other.data(text("x")));
    ASSERT_EQ(unread_of(*c), text("xy"));
    EXPECT_EQ(tcp_->counters().out_of_order_released, 0U);
    c->consume(1);
    EXPECT_EQ(tcp_->nodes_available(), 1U) << "the remaining packet fits in the reserve";
    c->consume(1);
    EXPECT_EQ(tcp_->nodes_available(), 1U);
}

// Above a gap: the peer offers no SACK, so every such segment is answered with a plain duplicate ACK.

TEST_P(TcpReceive, ASegmentAboveAGapIsHeldAndDeliveredWhenTheGapFills) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence base = peer_.snd_nxt();
    const auto at          = [base](const std::uint32_t offset) { return base + offset; };
    receive(peer_.segment(data_flags, aloe::frames::pattern(1000, 2), at(1000), peer_.rcv_nxt()));
    EXPECT_EQ(c->out_of_order_segments(), 1U);
    EXPECT_EQ(c->out_of_order_bytes(), 1000U);
    EXPECT_TRUE(c->unread().empty());
    EXPECT_EQ(tcp_->counters().out_of_order_held, 1U);
    EXPECT_EQ(tcp_->counters().dropped_out_of_order, 0U);
    EXPECT_FALSE(c->events().readable()) << "nothing was added to unread()";
    std::ignore = collect();
    receive(peer_.data(aloe::frames::pattern(1000, 1)));
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->events, aloe::stream::Events{aloe::stream::Event::Readable}) << "one Readable for the run";
    EXPECT_FALSE(poll().has_value());
    EXPECT_EQ(c->unread().size_bytes(), 2000U);
    EXPECT_EQ(unread_of(*c), joined({aloe::frames::pattern(1000, 1), aloe::frames::pattern(1000, 2)}));
    EXPECT_EQ(c->out_of_order_segments(), 0U);
    EXPECT_EQ(c->out_of_order_bytes(), 0U);
}

TEST_P(TcpReceive, ARunIsDeliveredInOrderWhateverOrderItArrivedIn) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence base = peer_.snd_nxt();
    for (const std::uint8_t index : std::initializer_list<std::uint8_t>{3, 1, 4, 2}) {
        receive(peer_.segment(data_flags, aloe::frames::pattern(500, index), base + (index * 500U), peer_.rcv_nxt()));
    }
    EXPECT_EQ(c->out_of_order_segments(), 4U);
    EXPECT_EQ(tcp_->counters().out_of_order_held, 4U);
    EXPECT_TRUE(c->unread().empty());
    receive(peer_.segment(data_flags, aloe::frames::pattern(500, 0), base, peer_.rcv_nxt()));
    EXPECT_EQ(c->unread().size_bytes(), 2500U);
    EXPECT_EQ(unread_of(*c),
              joined({aloe::frames::pattern(500, 0),
                      aloe::frames::pattern(500, 1),
                      aloe::frames::pattern(500, 2),
                      aloe::frames::pattern(500, 3),
                      aloe::frames::pattern(500, 4)}));
    EXPECT_EQ(c->out_of_order_segments(), 0U);
}

TEST_P(TcpReceive, AnOverlapAboveAGapIsTrimmedAndReadsByteExact) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence base = peer_.snd_nxt();
    const auto first       = aloe::frames::pattern(1000, 2);
    const auto second      = aloe::frames::pattern(1000, 100);
    receive(peer_.segment(data_flags, first, base + 1000U, peer_.rcv_nxt()));
    receive(peer_.segment(data_flags, second, base + 1500U, peer_.rcv_nxt()));
    EXPECT_EQ(c->out_of_order_segments(), 2U);
    EXPECT_EQ(c->out_of_order_bytes(), 1500U) << "the newcomer lost its front to the held bytes";
    const auto gap = aloe::frames::pattern(1000, 1);
    receive(peer_.segment(data_flags, gap, base, peer_.rcv_nxt()));
    EXPECT_EQ(c->unread().size_bytes(), 2500U);
    EXPECT_EQ(unread_of(*c), joined({gap, first, std::span<const std::byte>{second}.subspan(500)}))
        << "[1500, 2000) is the first segment's";
    EXPECT_EQ(tcp_->counters().dropped_duplicate, 0U);
}

TEST_P(TcpReceive, ADuplicateAboveAGapIsCountedAndDropped) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence at = peer_.snd_nxt() + 1000U;
    receive(peer_.segment(data_flags, aloe::frames::pattern(100), at, peer_.rcv_nxt()));
    const std::size_t nodes = tcp_->nodes_available();
    receive(peer_.segment(data_flags, aloe::frames::pattern(100), at, peer_.rcv_nxt()));
    EXPECT_EQ(tcp_->counters().dropped_duplicate, 1U);
    EXPECT_EQ(tcp_->counters().out_of_order_held, 1U);
    EXPECT_EQ(c->out_of_order_segments(), 1U);
    EXPECT_EQ(tcp_->nodes_available(), nodes) << "the duplicate took no node";
    EXPECT_TRUE(burst_empty());
}

TEST_P(TcpReceive, AtTheCapTheLowerSequenceWins) {
    configure_tcp({.receive_segments = 4});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->receive_budget(), 2920U) << "half of four slots of 1460";
    const TcpSequence base = peer_.snd_nxt();
    for (const std::uint32_t offset : {500U, 1000U, 1500U, 2000U}) {
        receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + offset, peer_.rcv_nxt()));
    }
    EXPECT_EQ(c->out_of_order_segments(), 4U) << "at the cap";
    receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + 200U, peer_.rcv_nxt()));
    EXPECT_EQ(tcp_->counters().out_of_order_held, 5U) << "the lower sequence was held";
    EXPECT_EQ(tcp_->counters().out_of_order_released, 1U) << "the one at 2000 gave way";
    EXPECT_EQ(c->out_of_order_segments(), 4U);
    receive(peer_.segment(data_flags, aloe::frames::pattern(100), base, peer_.rcv_nxt()));
    EXPECT_EQ(c->unread().size_bytes(), 100U) << "the in-order segment was held";
    EXPECT_EQ(tcp_->counters().out_of_order_released, 2U) << "the one at 1500 gave way";
    EXPECT_EQ(c->out_of_order_segments(), 3U);
    EXPECT_EQ(c->out_of_order_bytes(), 300U) << "200, 500 and 1000 remain";
    EXPECT_EQ(tcp_->counters().dropped_no_slot, 0U);
    EXPECT_EQ(tcp_->counters().dropped_out_of_order, 0U);
}

TEST_P(TcpReceive, AtTheCapASegmentThatWouldBeTheHighestIsDropped) {
    configure_tcp({.receive_segments = 4});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence base = peer_.snd_nxt();
    for (const std::uint32_t offset : {500U, 1000U, 1500U, 2000U}) {
        receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + offset, peer_.rcv_nxt()));
    }
    std::ignore = collect();
    receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + 2500U, peer_.rcv_nxt()));
    EXPECT_EQ(tcp_->counters().dropped_out_of_order, 1U);
    EXPECT_EQ(tcp_->counters().out_of_order_released, 0U);
    EXPECT_EQ(c->out_of_order_segments(), 4U);
    auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U) << "refused, and answered at once";
    EXPECT_EQ(frames[0].tcp->acknowledgement, base);
    // In-order data, each read at once so the cap never refuses it, is acknowledged at once until RCV.NXT passes the
    // refused segment's end, 2600: the first three join what is held above (and the first takes the node at 2000),
    // the last two only fill the remembered gap.
    std::uint32_t next = 0;
    for (const std::uint32_t length : {500U, 400U, 400U, 400U, 600U}) {
        receive(peer_.segment(data_flags, aloe::frames::pattern(length), base + next, peer_.rcv_nxt()));
        frames = collect_queued();
        ASSERT_EQ(frames.size(), 1U) << "the segment at " << next;
        const auto acknowledged = static_cast<std::uint32_t>(frames[0].tcp->acknowledgement - base);
        EXPECT_GE(acknowledged, next + length);
        next = acknowledged;
        c->consume(c->unread().size_bytes());
    }
    EXPECT_EQ(next, 2600U);
    receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + next, peer_.rcv_nxt()));
    EXPECT_TRUE(collect_queued().empty()) << "past the remembered end: ordinary again";
}

TEST_P(TcpReceive, AtTheCapADuplicateOfTheHighestReleasesNothing) {
    configure_tcp({.receive_segments = 4});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence base = peer_.snd_nxt();
    for (const std::uint32_t offset : {500U, 1000U, 1500U, 2000U}) {
        receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + offset, peer_.rcv_nxt()));
    }
    receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + 2000U, peer_.rcv_nxt()));
    EXPECT_EQ(tcp_->counters().dropped_duplicate, 1U);
    EXPECT_EQ(tcp_->counters().out_of_order_released, 0U);
    EXPECT_EQ(tcp_->counters().dropped_out_of_order, 0U);
    EXPECT_EQ(c->out_of_order_segments(), 4U);
}

TEST_P(TcpReceive, AtTheCapACoveringNewcomerTakesTheSlotItReplaces) {
    configure_tcp({.receive_segments = 4});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence base = peer_.snd_nxt();
    for (const std::uint32_t offset : {500U, 1000U, 1500U, 2000U}) {
        receive(peer_.segment(data_flags, aloe::frames::pattern(100), base + offset, peer_.rcv_nxt()));
    }
    receive(peer_.segment(data_flags, aloe::frames::pattern(200), base + 1000U, peer_.rcv_nxt()));
    EXPECT_EQ(tcp_->counters().out_of_order_released, 0U);
    EXPECT_EQ(tcp_->counters().out_of_order_held, 5U);
    EXPECT_EQ(c->out_of_order_segments(), 4U);
    EXPECT_EQ(c->out_of_order_bytes(), 500U) << "1000:1200 replaced 1000:1100; 2000:2100 still held";
}

TEST_P(TcpReceive, AnEmptyPoolTakesTheConnectionsOwnHighestNodeWithDataUnread) {
    configure_tcp({.receive_segments = 3, .receive_pool = 2});
    auto* first = open_passive(peer_);
    ASSERT_NE(first, nullptr);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto* second = open_passive(other);
    ASSERT_NE(second, nullptr);
    for (int index = 0; index < 2; ++index) {
        receive(peer_.data(aloe::frames::pattern(10)));
    }
    receive(other.data(aloe::frames::pattern(10)));
    receive(other.segment(data_flags, aloe::frames::pattern(10), other.snd_nxt() + 100U, other.rcv_nxt()));
    EXPECT_EQ(second->out_of_order_segments(), 1U);
    EXPECT_EQ(tcp_->nodes_available(), 0U);
    receive(other.data(aloe::frames::pattern(10)));
    EXPECT_EQ(second->unread().size_bytes(), 20U) << "the in-order segment took the node";
    EXPECT_EQ(second->out_of_order_segments(), 0U);
    EXPECT_EQ(tcp_->counters().out_of_order_released, 1U);
    EXPECT_EQ(tcp_->counters().dropped_no_node, 0U);
    receive(peer_.data(aloe::frames::pattern(10)));
    EXPECT_EQ(tcp_->counters().dropped_no_node, 1U) << "nothing of its own to give way";
    EXPECT_EQ(first->unread().size_bytes(), 20U);
}

TEST_P(TcpReceive, TheAckFieldOfASegmentAboveAGapTakesEffect) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    peer_.see(sent[0]);
    receive(peer_.segment(data_flags, aloe::frames::pattern(10), peer_.snd_nxt() + 1000U, peer_.rcv_nxt()));
    EXPECT_EQ(c->acknowledged(), c->committed());
    EXPECT_EQ(c->out_of_order_segments(), 1U);
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.acked());
}

TEST_P(TcpReceive, APureAckAboveRcvNxtIsProcessedAndNotAnswered) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    const auto sent = collect();
    ASSERT_EQ(sent.size(), 1U);
    peer_.see(sent[0]);
    const std::uint64_t pure_acks = tcp_->counters().pure_acks_sent;
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt() + 1000U, peer_.rcv_nxt()));
    EXPECT_EQ(c->acknowledged(), c->committed());
    EXPECT_TRUE(collect().empty()) << "a pure ACK during a hole is not answered";
    EXPECT_EQ(tcp_->counters().pure_acks_sent, pure_acks);
    EXPECT_EQ(c->out_of_order_segments(), 0U);
}

TEST_P(TcpReceive, ARstAboveAGapIsChallengedAndNotHeld) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence next = peer_.snd_nxt();
    receive(peer_.segment({TcpFlag::Rst, TcpFlag::Ack}, aloe::frames::pattern(10), next + 1000U, peer_.rcv_nxt()));
    // The design, "The first checks of a segment", step 3: a RST resets at RCV.NXT, at RCV.NXT - 1 after the peer's
    // FIN, or at the end of what is held above a gap with SACK; "Any other RST that passed the sequence check is
    // dropped, counted, and answered with a challenge ACK." This one is above a gap, nothing is held, no SACK.
    EXPECT_EQ(c->state(), aloe::tcp::State::Established);
    EXPECT_EQ(tcp_->counters().connections_reset, 0U);
    EXPECT_EQ(tcp_->counters().dropped_reset_challenged, 1U);
    EXPECT_EQ(c->out_of_order_segments(), 0U);
    EXPECT_EQ(tcp_->counters().out_of_order_held, 0U);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].tcp->acknowledgement, next) << "the challenge acknowledges RCV.NXT";
    EXPECT_EQ(tcp_->counters().challenge_acks_sent, 1U);
}

TEST_P(TcpReceive, ASynAboveAGapIsChallengedAndNotHeld) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence next = peer_.snd_nxt();
    receive(peer_.segment({TcpFlag::Syn, TcpFlag::Ack}, aloe::frames::pattern(10), next + 1000U, peer_.rcv_nxt()));
    // The design, "The first checks of a segment", step 4: "SYN. On a connection past SynReceived: dropped, counted,
    // challenged." It is counted in dropped_syn_challenged, no longer in dropped_unexpected, and answered.
    EXPECT_EQ(tcp_->counters().dropped_syn_challenged, 1U);
    EXPECT_EQ(tcp_->counters().dropped_unexpected, 0U);
    EXPECT_EQ(tcp_->counters().dropped_out_of_order, 0U);
    EXPECT_EQ(c->out_of_order_segments(), 0U);
    EXPECT_EQ(tcp_->counters().out_of_order_held, 0U);
    EXPECT_EQ(c->state(), aloe::tcp::State::Established);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].tcp->acknowledgement, next) << "the challenge acknowledges RCV.NXT";
    EXPECT_EQ(tcp_->counters().challenge_acks_sent, 1U);
}

TEST_P(TcpSend, PrepareCommitWritesInPlace) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence first = c->committed();
    EXPECT_EQ(c->writable_bytes(), aloe::testing::tcp_fabric_mss) << "min(mss, the peer's 65535)";
    const auto out = c->prepare(5);
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(out->size(), 5U);
    EXPECT_EQ(c->writable_bytes(), 0U) << "a prepare is open";
    std::ranges::copy(text("hello"), out->begin());
    (*out)[0] = static_cast<std::byte>('j');  // written after prepare, before commit: the span is the packet
    ASSERT_TRUE(c->commit(5));
    EXPECT_EQ(c->committed(), first + 5U);
    EXPECT_EQ(c->unacknowledged(), 5U);
    EXPECT_EQ(c->writable_bytes(), aloe::testing::tcp_fabric_mss);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Psh, TcpFlag::Ack}));
    EXPECT_EQ(frames[0].tcp->sequence, first);
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(frames[0].tcp->window, aloe::testing::tcp_fabric_budget);
    EXPECT_EQ(payload_of(frames[0]), text("jello"));
    EXPECT_EQ(aloe::frames::l4_checksum_residue(*frames[0].ipv4, frames[0].l4), 0U)
        << (offloads() ? "completed by the device" : "computed in software");
    EXPECT_EQ(tcp_->counters().data_segments_sent, 1U);
    EXPECT_TRUE(collect().empty()) << "no pure ACK follows data that carried it";
}

TEST_P(TcpSend, TwoCommitsAreTwoSegments) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence first = c->committed();
    EXPECT_EQ(c->try_send(text("ab")), 2U);
    EXPECT_EQ(c->try_send(text("cd")), 2U);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_EQ(payload_of(frames[0]), text("ab"));
    EXPECT_EQ(payload_of(frames[1]), text("cd"));
    EXPECT_EQ(frames[0].tcp->sequence, first);
    EXPECT_EQ(frames[1].tcp->sequence, first + 2U);
    EXPECT_EQ(tcp_->counters().data_segments_sent, 2U);
}

TEST_P(TcpSend, ClampedByPeerMssAndWindow) {
    peer_.spec().mss    = 536;
    peer_.spec().window = 100;
    auto* c             = open_active(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->payload_mss(), 536U);
    EXPECT_EQ(c->writable_bytes(), 100U) << "the peer's window, smaller than its MSS";
    const auto out = c->prepare(2000);
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(out->size(), 100U);
    ASSERT_TRUE(c->commit(0));
    EXPECT_EQ(c->try_send(aloe::frames::pattern(300)), 100U) << "the window, then prepare gives nothing";
    EXPECT_EQ(c->writable_bytes(), 0U);
    auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(payload_of(frames[0]).size(), 100U);
    peer_.see(frames[0]);
    receive(peer_.ack());
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.acked());
    EXPECT_TRUE(event->events.writable());
    EXPECT_EQ(c->writable_bytes(), 100U);
    EXPECT_EQ(c->acknowledged(), c->committed());
    peer_.spec().window = 65535;
    receive(peer_.ack());
    EXPECT_EQ(c->writable_bytes(), 536U) << "now the MSS";
}

TEST_P(TcpSend, PeerWindowShrinkBelowInFlight) {
    peer_.spec().window = 1000;
    auto* c             = open_active(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->try_send(aloe::frames::pattern(600)), 600U);
    auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    peer_.spec().window = 500;
    receive(peer_.ack());  // acknowledges nothing new, shrinks the window below what is in flight
    EXPECT_EQ(c->writable_bytes(), 0U) << "clamped, not wrapped";
    EXPECT_EQ(tcp_->pending_events(), 0U) << "no Writable: nothing increased";
    peer_.see(frames[0]);
    receive(peer_.ack());  // acknowledges the 600 with window 500
    EXPECT_EQ(c->writable_bytes(), 500U);
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.writable());
}

TEST_P(TcpSend, CommitRefusedWhenTheWindowShrankSinceThePrepare) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence before = c->committed();
    const auto out           = c->prepare(1000);
    ASSERT_TRUE(out.has_value());
    ASSERT_EQ(out->size(), 1000U);
    peer_.spec().window = 0;
    receive(peer_.ack());  // the peer retracts its right edge while the preparation is open
    EXPECT_FALSE(c->commit(1000)) << "RFC 1122: the usable window no longer covers the segment";
    EXPECT_EQ(c->committed(), before);
    EXPECT_EQ(tcp_->counters().commits_refused, 1U);
    EXPECT_EQ(tcp_->counters().data_segments_sent, 0U);
    EXPECT_TRUE(collect().empty()) << "nothing left for the peer to drop";
    EXPECT_EQ(c->writable_bytes(), 0U);
    advance(0ms);
    auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.writable()) << "a retry hint, as after any refused commit";
    peer_.spec().window = 65535;
    receive(peer_.ack());
    event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.writable()) << "the reopened window";
    EXPECT_EQ(c->try_send(aloe::frames::pattern(1000)), 1000U);
}

TEST_P(TcpSend, StaleAckDoesNotRewriteTheWindow) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence old_una = c->acknowledged();
    EXPECT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    peer_.see(frames[0]);
    receive(peer_.data(aloe::frames::pattern(10)));  // acknowledges our 100 bytes with data of its own
    EXPECT_EQ(c->acknowledged(), old_una + 100U);
    std::ignore              = poll();
    const std::size_t credit = c->writable_bytes();
    // The next segment in sequence, but its acknowledgement has gone backwards: a broken peer or an injected
    // segment. RFC 793 updates the window only when SND.UNA <= SEG.ACK.
    peer_.spec().window      = 0;
    receive(peer_.segment({TcpFlag::Psh, TcpFlag::Ack}, aloe::frames::pattern(1), peer_.snd_nxt(), old_una));
    peer_.spec().window = 65535;
    EXPECT_EQ(c->unread().size_bytes(), 11U) << "the data itself is in sequence: accepted";
    EXPECT_EQ(c->writable_bytes(), credit) << "the stale acknowledgement's window is ignored";
}

TEST_P(TcpSend, CommitZeroCancelsAndEmptySendPreparesNothing) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence before = c->committed();
    ASSERT_TRUE(c->prepare(10).has_value());
    EXPECT_TRUE(c->commit(0));
    EXPECT_EQ(c->committed(), before);
    EXPECT_EQ(c->writable_bytes(), aloe::testing::tcp_fabric_mss);
    EXPECT_EQ(c->try_send({}), 0U);
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(tcp_->counters().data_segments_sent, 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U) << "no hint for a cancelled preparation";
}

TEST_P(TcpSend, CommitAfterAbortIsRefusedAndCounted) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    advance(0ms);  // the handshake's segments were lent to the device: the step below would bring them back
    const std::size_t initial = free_packets(port);
    const TcpSequence before  = c->committed();
    const auto out            = c->prepare(5);
    ASSERT_TRUE(out.has_value());
    c->abort();  // left the sendable state with the preparation open: the application still owns the span
    std::ranges::fill(*out, std::byte{0x5a});  // still valid memory: the packet was not returned to the pool
    EXPECT_FALSE(c->commit(5));
    EXPECT_EQ(c->committed(), before);
    EXPECT_EQ(tcp_->counters().commits_refused, 1U);
    EXPECT_EQ(tcp_->counters().data_segments_sent, 0U);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the RST only";
    EXPECT_TRUE(aloe::testing::is_flags(frames[0], {TcpFlag::Rst, TcpFlag::Ack}));
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->events, aloe::stream::Events{aloe::stream::Event::Closed}) << "no retry hint";
    advance(0ms);
    EXPECT_FALSE(poll().has_value());
    c->release();
    EXPECT_EQ(free_packets(port), initial) << "the refused preparation went back to the pool";
}

TEST_P(TcpSend, CommitZeroAfterAbortDiscardsAndReleaseLeaksNothing) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const std::size_t initial = free_packets(port);
    const auto out            = c->prepare(5);
    ASSERT_TRUE(out.has_value());
    c->abort();
    std::ranges::fill(*out, std::byte{0x5a});
    EXPECT_TRUE(c->commit(0)) << "a discard is not a refusal";
    EXPECT_EQ(tcp_->counters().commits_refused, 0U);
    std::ignore = collect();
    c->release();
    EXPECT_EQ(free_packets(port), initial);
}

TEST_P(TcpSend, ReleaseWithAPreparationOpenLeaksNothing) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const std::size_t initial = free_packets(port);
    ASSERT_TRUE(c->prepare(5).has_value());
    c->release();  // aborts, then frees the slot and the preparation with it
    std::ignore = collect();
    EXPECT_EQ(free_packets(port), initial);
}

TEST_P(TcpSend, DrainingTheFlightComparesPartialCreditWithTheAcceptedWindow) {
    peer_.spec().window = 100;
    auto* c             = open_active(peer_);
    ASSERT_NE(c, nullptr);
    for (const auto advertised : std::array<std::uint16_t, 3>{40, 41, 39}) {
        ASSERT_EQ(c->writable_bytes(), 100U);
        ASSERT_EQ(c->try_send(aloe::frames::pattern(60)), 60U);
        const auto frames = collect_queued();
        ASSERT_EQ(frames.size(), 1U);
        ASSERT_EQ(c->writable_bytes(), 40U);
        peer_.spec().window = advertised;
        receive(peer_.ack(frames.front()));
        const auto event = poll();
        ASSERT_TRUE(event);
        EXPECT_TRUE(event->events.acked());
        EXPECT_EQ(c->writable_bytes(), advertised);
        EXPECT_EQ(event->events.writable(), advertised > 40U);
        peer_.spec().window = 100;
        receive(peer_.ack());
        const auto update = poll();
        ASSERT_TRUE(update);
        EXPECT_TRUE(update->events.writable());
    }
}

TEST_P(TcpSend, DrainingTheFlightCannotRaiseCreditDuringAnOpenPreparation) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(aloe::frames::pattern(60)), 60U);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    ASSERT_TRUE(c->prepare(10));
    receive(peer_.ack(frames.front()));
    const auto event = poll();
    ASSERT_TRUE(event);
    EXPECT_TRUE(event->events.acked());
    EXPECT_FALSE(event->events.writable());
    EXPECT_EQ(c->writable_bytes(), 0U);
    EXPECT_TRUE(c->commit(0));
}

TEST_P(TcpSend, AckProgressRaisesWritableFromZeroAndAcrossAPositiveValue) {
    peer_.spec().window = 100;
    auto* c             = open_active(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(c->writable_bytes(), 0U);
    const TcpSequence start = frames[0].tcp->sequence;
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), start + 40U));
    auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.acked());
    EXPECT_TRUE(event->events.writable()) << "from zero";
    EXPECT_EQ(c->writable_bytes(), 40U);
    EXPECT_EQ(c->acknowledged(), start + 40U);
    EXPECT_EQ(c->unacknowledged(), 60U);
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), start + 100U));
    event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.writable()) << "from forty to a hundred";
    EXPECT_EQ(c->writable_bytes(), 100U);
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), start + 100U));
    EXPECT_EQ(tcp_->pending_events(), 0U) << "a duplicate ACK increases nothing";
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), start + 200U));
    EXPECT_EQ(tcp_->counters().dropped_unexpected, 1U) << "acknowledges what was never sent";
    EXPECT_EQ(collect_queued().size(), 1U) << "and is answered with an ACK";
}

TEST_P(TcpSend, InPlaceRequiresFullCreditAndLeavesAnOpenPreparationAlone) {
    peer_.spec().window = 4;
    auto* c             = open_active(peer_);
    ASSERT_NE(c, nullptr);
    unsigned fills  = 0;
    const auto fill = [&](std::span<std::byte> out) noexcept {
        ++fills;
        std::ranges::fill(out, std::byte{1});
    };
    EXPECT_FALSE(c->try_send(0, fill));
    EXPECT_FALSE(c->try_send(5, fill));
    auto open = c->prepare(1);
    ASSERT_TRUE(open);
    EXPECT_FALSE(c->try_send(1, fill));
    open->front() = std::byte{'a'};
    ASSERT_TRUE(c->commit(1));
    EXPECT_FALSE(c->try_send(4, fill));
    EXPECT_EQ(fills, 0U);
    EXPECT_TRUE(c->try_send(3, fill));
    EXPECT_FALSE(c->try_send(1, fill));
    EXPECT_EQ(fills, 1U);
    EXPECT_EQ(c->unacknowledged(), 4U);
    EXPECT_EQ(c->queued_segments(), 2U);
}

TEST_P(TcpSendRefusing, OnlyAnOptedInReceiverSkipsLookupOnConsecutivePackets) {
    auto* first = open_passive(peer_);
    ASSERT_NE(first, nullptr);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1),
                                aloe::wire::TcpSequence{aloe::testing::tcp_peer_isn}};
    auto* second = open_passive(other);
    ASSERT_NE(second, nullptr);

    // The final handshake ACK looked up the second flow. A switch must always hash again.
    device.steering_reads = 0;
    receive(other.data(text("b")));
    EXPECT_EQ(device.steering_reads, ALOE_EXPECTED_LAST_FLOW_CACHE ? 0U : 1U);
    device.steering_reads = 0;
    receive(peer_.data(text("a")));
    EXPECT_EQ(device.steering_reads, 1U);
    device.steering_reads = 0;
    receive(peer_.data(text("c")));
    EXPECT_EQ(device.steering_reads, ALOE_EXPECTED_LAST_FLOW_CACHE ? 0U : 1U);
    EXPECT_EQ(unread_of(*first), text("ac"));
    EXPECT_EQ(unread_of(*second), text("b"));
}

TEST_P(TcpSendRefusing, InPlaceRefusalsNeverSpendASequenceNumber) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const auto sequence = c->committed();
    const auto nodes    = tcp_->send_nodes_available();
    unsigned fills      = 0;
    const auto fill     = [&](std::span<std::byte> out) noexcept {
        ++fills;
        std::ranges::fill(out, std::byte{1});
    };
    device.fail_allocations = 1;
    EXPECT_FALSE(c->try_send(c->payload_mss() + 1U, fill));
    EXPECT_FALSE(c->try_send(4, fill));
    EXPECT_EQ(fills, 0U);
    EXPECT_EQ(tcp_->counters().allocation_failures, 1U);
    advance(0ms);
    const auto allocation_hint = poll();
    ASSERT_TRUE(allocation_hint);
    EXPECT_TRUE(allocation_hint->events.writable());
    EXPECT_FALSE(poll());
    refuse();
    EXPECT_FALSE(c->try_send(4, fill));
    EXPECT_EQ(fills, 1U);
    EXPECT_EQ(c->committed(), sequence);
    EXPECT_EQ(c->queued_segments(), 0U);
    EXPECT_EQ(tcp_->send_nodes_available(), nodes);
    EXPECT_EQ(tcp_->counters().send_refused, 1U);
    allow();
    advance(0ms);
    const auto hint = poll();
    ASSERT_TRUE(hint);
    EXPECT_TRUE(hint->events.writable());
    EXPECT_FALSE(poll());
    ASSERT_TRUE(c->try_send(4, fill));
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames.front().tcp->sequence, sequence);
}

TEST_P(TcpSendRefusing, RefusalPreservesNumbersAndRaisesOneHint) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence sequence = c->committed();
    const std::size_t eligible = c->writable_bytes();
    refuse();
    const auto out = c->prepare(5);
    ASSERT_TRUE(out.has_value());
    std::ranges::copy(text("hello"), out->begin());
    EXPECT_FALSE(c->commit(5));
    EXPECT_EQ(c->committed(), sequence);
    EXPECT_EQ(c->unacknowledged(), 0U);
    EXPECT_EQ(c->writable_bytes(), eligible) << "eligibility is unchanged; the device is the problem";
    EXPECT_EQ(tcp_->counters().send_refused, 1U);
    EXPECT_EQ(tcp_->counters().data_segments_sent, 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U) << "the hint is deferred to the next process";
    advance(0ms);
    auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->events, aloe::stream::Events{aloe::stream::Event::Writable});
    advance(0ms);
    EXPECT_FALSE(poll().has_value()) << "one hint per refusal";
    allow();
    EXPECT_EQ(c->try_send(text("hello")), 5U);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->sequence, sequence) << "the refused segment's number was never spent";
}

TEST_P(TcpSendRefusing, AllocationFailureRaisesAHintAndRetainsNothing) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    device.fail_allocations = 1;
    EXPECT_FALSE(c->prepare(5).has_value());
    EXPECT_EQ(tcp_->counters().allocation_failures, 1U);
    EXPECT_EQ(c->writable_bytes(), aloe::testing::tcp_fabric_mss) << "no prepare is open";
    advance(0ms);
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.writable());
    EXPECT_TRUE(c->prepare(5).has_value()) << "the next allocation succeeds";
    EXPECT_TRUE(c->commit(0));
}

TEST_P(TcpSendRefusing, PartialHelperSendStopsAtTheRefusal) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence sequence = c->committed();
    // The ring holds one packet; the device refuses the second flush.
    EXPECT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    refuse();
    EXPECT_EQ(c->try_send(aloe::frames::pattern(3000)), 0U)
        << "the first segment of this send is refused: nothing accepted";
    EXPECT_EQ(c->committed(), sequence + 100U);
    allow();
    EXPECT_EQ(c->try_send(aloe::frames::pattern(3000)), 3000U);
    const auto frames = collect_queued();
    ASSERT_EQ(frames.size(), 4U) << "100, 1460, 1460, 80";
    EXPECT_EQ(payload_of(frames[1]).size(), 1460U);
    EXPECT_EQ(payload_of(frames[3]).size(), 80U);
    EXPECT_EQ(frames[3].tcp->sequence, sequence + 100U + 2920U);
}

TEST_P(TcpScaledSend, APeersScaledWindowLetsTheFlightPass65535Bytes) {
    peer_.set_window_scale(7);
    peer_.set_window(1024);  // 131072 bytes once scaled
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->peer_window_shift(), 7U);
    std::size_t sent = 0;
    for (std::size_t accepted = c->try_send(aloe::frames::pattern(65535)); accepted > 0;
         accepted             = c->try_send(aloe::frames::pattern(65535))) {
        sent += accepted;
    }
    EXPECT_EQ(sent, c->unacknowledged());
    EXPECT_GT(c->unacknowledged(), 65535U) << "the scaled window, not its field, bounds the flight";
    EXPECT_EQ(c->queued_segments(), 64U) << "the send cap stops it, inside 131072 bytes";
    std::ignore = collect();
}
