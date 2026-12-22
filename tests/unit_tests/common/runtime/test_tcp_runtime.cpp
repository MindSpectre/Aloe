#include <algorithm>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/runtime>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>
#include <tcp_fixture.hpp>

namespace {

    using namespace std::chrono_literals;
    using aloe::tcp::State;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using aloe::wire::TcpSequence;
    using Bytes       = std::expected<std::size_t, aloe::stream::Error>;  // an alias keeps the comma out of the macros
    using Done        = std::expected<void, aloe::stream::Error>;
    using Stack       = aloe::runtime::TcpStack<aloe::fabric::Port, aloe::tcp::NewReno, aloe::net::LearnedNeighbours>;
    using Shard       = aloe::runtime::Shard<aloe::fabric::Port, Stack>;
    using TimePoint   = aloe::core::TimePoint;
    using StaticStack = aloe::runtime::TcpStack<aloe::fabric::Port, aloe::tcp::NewReno, aloe::net::StaticNeighbours>;

    static_assert(aloe::runtime::IsStack<Stack, aloe::fabric::Port>);
    static_assert(aloe::runtime::detail::HasOnTick<Stack> && aloe::runtime::detail::HasOnFlush<Stack>);
    static_assert(aloe::runtime::IsStack<StaticStack, aloe::fabric::Port>);
    static_assert(std::same_as<aloe::runtime::TcpStack<aloe::fabric::Port>,
                               aloe::runtime::TcpStack<aloe::fabric::Port, aloe::tcp::NewReno, aloe::net::Neighbours>>);

    // A learning stack may start from the default table; a static one names its table, since the default has no entry
    // and the TCP brick refuses a static brick with none: the four arguments fail to compile rather than throw.
    static_assert(std::constructible_from<Stack,
                                          aloe::runtime::ShardContext&,
                                          aloe::loop::ShardQueue<aloe::fabric::Port>&,
                                          const aloe::net::Ipv4Config&,
                                          const aloe::tcp::TcpConfig&>);
    static_assert(!std::constructible_from<StaticStack,
                                           aloe::runtime::ShardContext&,
                                           aloe::loop::ShardQueue<aloe::fabric::Port>&,
                                           const aloe::net::Ipv4Config&,
                                           const aloe::tcp::TcpConfig&>);
    static_assert(std::constructible_from<StaticStack,
                                          aloe::runtime::ShardContext&,
                                          aloe::loop::ShardQueue<aloe::fabric::Port>&,
                                          const aloe::net::Ipv4Config&,
                                          const aloe::tcp::TcpConfig&,
                                          const aloe::net::StaticNeighboursConfig&>);

    // The forwarding counters, one concept each, so a stack's lack of one is a plain `false`.
    template <typename S>
    concept HasForwardsDropped = requires(const S& stack) { stack.forwards_dropped(); };
    template <typename S>
    concept HasForwardsRejected = requires(const S& stack) { stack.forwards_rejected(); };

    static_assert(HasForwardsDropped<Stack> && HasForwardsRejected<Stack>);
    static_assert(!HasForwardsDropped<StaticStack> && !HasForwardsRejected<StaticStack>,
                  "a static stack forwards nothing, so it counts no forward");

    constexpr TimePoint start{};

    /// Stops a shard the test thread plays and steps it until it closes, so no operation outlives its owner.
    void drain(Shard& shard, TimePoint now) {
        {
            const aloe::runtime::ShardContext::Current current{shard.context()};
            shard.context().request_stop();
        }
        for (int step = 0; step < 100 && !shard.context().try_finish(); ++step) {
            now         += std::chrono::milliseconds{1};
            std::ignore  = shard.step(now);
        }
        EXPECT_TRUE(shard.context().drained());
    }

    class TcpRuntime : public ::testing::Test {
    protected:
        aloe::fabric::Fabric fabric_;
        aloe::fabric::Port& harness_ =
            fabric_.add_port({.mac = aloe::testing::harness_mac, .pool_size = 256, .queue_depth = 4096});
        aloe::fabric::Port& port_ = fabric_.add_port({.mac = aloe::testing::stack_mac, .pool_size = 128});
        aloe::runtime::ShardConfig config_{.transmit_ring = 64, .idle = aloe::runtime::IdlePolicy::Yield};
        Shard shard_{config_, port_, 0, start, aloe::testing::stack_config(), aloe::tcp::TcpConfig{}};
        TimePoint now_ = start;
        aloe::frames::TcpPeer peer_{aloe::testing::peer_spec(), TcpSequence{aloe::testing::tcp_peer_isn}};
        std::list<Shard> more_{};  ///< After the ports they use, so destroyed before them.

        TcpRuntime() {
            EXPECT_EQ(shard_.stack().ip().learn(aloe::testing::harness_ip, aloe::testing::harness_mac, start),
                      aloe::net::ArpCache::Taught::Created)
                << "the harness's seed";
        }

    public:
        TcpRuntime(const TcpRuntime&)            = delete;
        TcpRuntime& operator=(const TcpRuntime&) = delete;
        TcpRuntime(TcpRuntime&&)                 = delete;
        TcpRuntime& operator=(TcpRuntime&&)      = delete;

        ~TcpRuntime() override {
            for (Shard& shard : more_) {
                drain(shard, now_);
            }
            drain(shard_, now_);
        }

    protected:
        /// Another shard over a port of the fabric, drained and destroyed with the fixture.
        Shard& add_shard(aloe::fabric::Port& port,
                         const std::uint16_t queue,
                         const aloe::net::Ipv4Config& ip,
                         const aloe::tcp::TcpConfig& tcp) {
            return more_.emplace_back(config_, port, queue, start, ip, tcp);
        }

        void inject(const std::span<const std::byte> frame) {
            auto packet = harness_.allocate(0);
            ASSERT_TRUE(packet.has_value());
            ASSERT_TRUE(aloe::frames::fill(*packet, frame));
            std::array<aloe::fabric::Packet, 1> out{std::move(*packet)};
            ASSERT_EQ(harness_.transmit(0, out), 1U);
        }

        bool step(const aloe::core::Duration by = 1ms) {
            now_ += by;
            return shard_.step(now_);
        }

        [[nodiscard]] std::vector<aloe::frames::ParsedFrame> on_the_wire() {
            std::vector<aloe::frames::ParsedFrame> frames;
            std::array<aloe::fabric::Packet, 16> out;
            for (std::size_t count = harness_.receive(0, out); count > 0; count = harness_.receive(0, out)) {
                for (std::size_t index = 0; index < count; ++index) {
                    frames.push_back(aloe::frames::parse_frame(aloe::frames::bytes_of(out[index])).value());
                    out[index] = aloe::fabric::Packet{};
                }
            }
            return frames;
        }

        /// Spawns on the shard thread, which this test thread plays.
        template <typename Task>
        void spawn(Task&& task) {
            const aloe::runtime::ShardContext::Current current{shard_.context()};
            shard_.scheduler().spawn(std::forward<Task>(task));
        }

        /// A passive open from `peer` to the listen port, where a task is parked on its accept: the SYN, then the ACK
        /// of the SYN-ACK, each in a step of its own. The accept completes, and the task runs on, in the second. Once
        /// the harness's ARP entry is a minute old, `reachable` by default, the SYN-ACK's lookup also sends a request
        /// to refresh it, which is not the handshake's and is set aside.
        void handshake(aloe::frames::TcpPeer& peer) {
            inject(peer.syn());
            std::ignore = step();
            auto frames = on_the_wire();
            std::erase_if(frames, [](const aloe::frames::ParsedFrame& frame) { return frame.arp.has_value(); });
            ASSERT_EQ(frames.size(), 1U) << "the SYN-ACK";
            peer.see(frames[0]);
            inject(peer.ack());
            std::ignore = step();
        }

        /// The peer acknowledges our `fin`, then sends its own FIN, each in a step of its own.
        void peer_closes(aloe::frames::TcpPeer& peer, const aloe::frames::ParsedFrame& fin) {
            inject(peer.ack(fin));
            std::ignore = step();
            inject(peer.fin());
            std::ignore = step();
        }
    };

    /**
     * Echoes one connection, then closes it. Copies into the prepared segment, consumes, then commits: the
     * consume moves the window's edge before the segment is sealed, so the echo carries the ACK and the
     * window it answers and no window update follows it. (Awaiting `send(chunk)` first and consuming after
     * would leave the edge's move for a pure ACK at the flush: `chunk` must outlive the send.)
     */
    aloe::runtime::task<void> echo(Stack::StreamType stream, int* echoed) {
        for (;;) {
            const auto readable = co_await stream.readable(1);
            if (!readable) {
                break;
            }
            while (!stream.unread().empty()) {
                const auto chunk       = stream.unread().front();
                const std::size_t size = std::min(chunk.size(), stream.writable_bytes());
                const auto room        = size == 0 ? std::nullopt : stream.prepare(size);
                if (!room) {
                    co_return;
                }
                std::ranges::copy(chunk.first(size), room->begin());
                stream.consume(size);
                if (!stream.commit(size)) {
                    co_return;
                }
                ++*echoed;
            }
        }
        std::ignore = co_await stream.close();
    }

    aloe::runtime::task<void> serve(Stack::StreamsType* streams, aloe::runtime::Scheduler scheduler, int* echoed) {
        for (;;) {
            auto stream = co_await streams->accept(aloe::testing::tcp_listen_port);
            if (!stream) {
                break;
            }
            scheduler.spawn(echo(std::move(*stream), echoed));
        }
    }

    aloe::runtime::task<void> connect_and_record(Stack::StreamsType* streams,
                                                 const aloe::tcp::Endpoint peer,
                                                 std::optional<aloe::stream::Error>* outcome,
                                                 int* completions) {
        auto stream = co_await streams->connect(peer);
        ++*completions;
        if (!stream) {
            *outcome = stream.error();
        }
    }

    /// What a task saw of the one connection it accepted: its index, and what it awaited on it.
    struct Seen {
        std::optional<std::uint32_t> index{};
        std::optional<Done> closed{};
        std::optional<Bytes> readable{};
        std::vector<std::byte> unread{};  ///< What was unread when `readable` completed.
    };

    /// Accepts one connection, awaits `close()`, which completes once the peer has closed too, and returns: the
    /// handle's destructor releases the connection.
    aloe::runtime::task<void> close_and_return(Stack::StreamsType* streams, Seen* seen) {
        auto stream = co_await streams->accept(aloe::testing::tcp_listen_port);
        if (!stream) {
            co_return;
        }
        seen->index  = stream->index();
        seen->closed = co_await stream->close();
    }

    /// Accepts one connection, closes it through the brick and returns at once, without waiting for the close.
    aloe::runtime::task<void> close_through_the_brick_and_return(Stack::StreamsType* streams, Seen* seen) {
        auto stream = co_await streams->accept(aloe::testing::tcp_listen_port);
        if (!stream) {
            co_return;
        }
        seen->index = stream->index();
        stream->shutdown_write();
    }

    /// Accepts one connection and returns with it open.
    aloe::runtime::task<void> return_open(Stack::StreamsType* streams, Seen* seen) {
        auto stream = co_await streams->accept(aloe::testing::tcp_listen_port);
        if (!stream) {
            co_return;
        }
        seen->index = stream->index();
    }

    /// Accepts one connection, awaits one readable byte, and keeps what is unread then.
    aloe::runtime::task<void> read_one(Stack::StreamsType* streams, Seen* seen) {
        auto stream = co_await streams->accept(aloe::testing::tcp_listen_port);
        if (!stream) {
            co_return;
        }
        seen->index    = stream->index();
        seen->readable = co_await stream->readable(1);
        for (const std::span<const std::byte> chunk : stream->unread()) {
            seen->unread.insert(seen->unread.end(), chunk.begin(), chunk.end());
        }
    }

    aloe::runtime::task<void> persistent_echo(Stack::StreamsType* streams) {
        auto stream = co_await streams->accept(aloe::testing::tcp_listen_port);
        if (stream) {
            std::ignore = co_await stream->receive_each([](auto& c, std::span<const std::byte> bytes) noexcept {
                const bool sent = c.try_send(bytes.size(), [bytes](std::span<std::byte> out) noexcept {
                    std::ranges::copy(bytes, out.begin());
                });
                return aloe::runtime::ReceiveAction{.consumed = sent ? bytes.size() : 0U};
            });
        }
    }

    aloe::runtime::task<void> direct_echo(Stack::StreamsType* streams, std::size_t* echoed) {
        auto stream = co_await streams->accept(aloe::testing::tcp_listen_port);
        if (!stream) {
            co_return;
        }
        for (;;) {
            auto received = co_await stream->receive(
                [](auto& c, std::span<const std::byte> data) noexcept { return c.try_send(data); });
            if (!received || *received == 0) {
                co_return;
            }
            *echoed += *received;
        }
    }

}  // namespace

TEST_F(TcpRuntime, PersistentEchoHandlesABurstWithoutResumingItsTask) {
    spawn(persistent_echo(&shard_.stack().streams()));
    handshake(peer_);
    const auto before = shard_.context().counters().work_run;
    const auto first  = aloe::frames::pattern(10, 0x12);
    const auto second = aloe::frames::pattern(12, 0x34);
    inject(peer_.data(first));
    inject(peer_.data(second));
    EXPECT_TRUE(step());
    const auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 2U);
    EXPECT_TRUE(std::ranges::equal(aloe::frames::tcp_payload(frames.front()), first));
    EXPECT_TRUE(std::ranges::equal(aloe::frames::tcp_payload(frames.back()), second));
    EXPECT_EQ(frames.back().tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(shard_.context().counters().work_run, before);
    EXPECT_EQ(shard_.stack().tcp().counters().pure_acks_sent, 0U);
}

TEST_F(TcpRuntime, DirectEchoRepliesDuringReceiveAndRearmsOnTheShard) {
    std::size_t echoed = 0;
    spawn(direct_echo(&shard_.stack().streams(), &echoed));
    handshake(peer_);
    const auto reserve = shard_.stack().tcp().reserved_nodes_available();
    for (std::size_t n = 1; n <= 3; ++n) {
        inject(peer_.data(aloe::frames::pattern(10)));
        EXPECT_TRUE(step());
        const auto frames = on_the_wire();
        ASSERT_EQ(frames.size(), 1U);
        EXPECT_EQ(frames.front().tcp->acknowledgement, peer_.snd_nxt());
        EXPECT_EQ(aloe::frames::tcp_payload(frames.front()).size(), 10U);
        peer_.see(frames.front());
        EXPECT_EQ(echoed, 10 * n);
        EXPECT_EQ(shard_.stack().tcp().reserved_nodes_available(), reserve);
    }
    EXPECT_EQ(shard_.stack().tcp().counters().pure_acks_sent, 0U);
}

TEST_F(TcpRuntime, SameTickReplyPiggybacksAck) {
    int echoed = 0;
    spawn(serve(&shard_.stack().streams(), shard_.scheduler(), &echoed));
    EXPECT_FALSE(step()) << "the task ran inside spawn and parked on accept";
    inject(peer_.syn());
    EXPECT_TRUE(step());
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    peer_.see(frames[0]);
    inject(peer_.ack());
    EXPECT_TRUE(step());
    EXPECT_TRUE(on_the_wire().empty());
    inject(peer_.data(aloe::frames::pattern(10)));
    EXPECT_TRUE(step());
    frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "the reply, and no pure ACK before or after it";
    EXPECT_EQ(aloe::frames::tcp_payload(frames[0]).size(), 10U);
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(shard_.stack().tcp().counters().pure_acks_sent, 0U);
    EXPECT_EQ(echoed, 1);
    EXPECT_EQ(shard_.context().counters().work_run, 2U) << "the accept completion and the readable completion";
}

TEST_F(TcpRuntime, ZeroWindowReopeningIsAdvertisedInTheSameTick) {
    aloe::fabric::Port& tiny_port = fabric_.add_port({
        .mac = {0x02, 0, 0, 0, 0, 0x33},
          .pool_size = 128
    });
    Shard& tiny                   = add_shard(tiny_port,
                                              0,
                                              aloe::net::Ipv4Config{
                                                  .address = {10, 0, 0, 3},
                                                    .prefix = 24
    },
                                              aloe::tcp::TcpConfig{.receive_segments = 1, .receive_window = 1460});
    ASSERT_EQ(tiny.stack().ip().learn(aloe::testing::harness_ip, aloe::testing::harness_mac, start),
              aloe::net::ArpCache::Taught::Created);
    int echoed = 0;
    {
        const aloe::runtime::ShardContext::Current current{tiny.context()};
        tiny.scheduler().spawn(serve(&tiny.stack().streams(), tiny.scheduler(), &echoed));
    }
    aloe::frames::TcpSpec spec = aloe::testing::peer_spec();
    spec.destination_mac       = {0x02, 0, 0, 0, 0, 0x33};
    spec.destination           = {10, 0, 0, 3};
    aloe::frames::TcpPeer peer{spec, TcpSequence{1000U}};
    std::ignore = tiny.step(now_ += 1ms);
    inject(peer.syn());
    std::ignore = tiny.step(now_ += 1ms);
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    peer.see(frames[0]);
    inject(peer.ack());
    std::ignore = tiny.step(now_ += 1ms);
    inject(peer.data(aloe::frames::pattern(1460)));  // the whole budget
    std::ignore = tiny.step(now_ += 1ms);
    frames      = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "the echo of the full segment";
    EXPECT_EQ(frames[0].tcp->window, 1460U) << "consumed by the task before the reply: the reopening rides along";
    EXPECT_EQ(aloe::frames::tcp_payload(frames[0]).size(), 1460U);
    EXPECT_EQ(echoed, 1);
}

TEST_F(TcpRuntime, TimerEventRunsOnNextEmptyStepAndSurvivesAReceive) {
    std::optional<aloe::stream::Error> outcome;
    int completions = 0;
    spawn(connect_and_record(
        &shard_.stack().streams(), {.address = aloe::testing::harness_ip, .port = 40001}, &outcome, &completions));
    std::ignore = step();
    EXPECT_EQ(on_the_wire().size(), 1U) << "the SYN nobody answers";
    for (int second = 1; second < 63; ++second) {
        std::ignore = step(1s);
        EXPECT_EQ(completions, 0);
    }
    std::ignore = step(1s);  // the timeout fires inside run_once; its completion is queued at on_flush
    EXPECT_EQ(completions, 0) << "not yet: queued work runs on the next step";
    inject(aloe::frames::arp_frame(
        aloe::frames::arp_request(aloe::testing::harness_mac, aloe::testing::harness_ip, aloe::testing::stack_ip),
        aloe::wire::MacAddress::broadcast()));
    std::ignore = step();  // a receive pass does not erase it
    EXPECT_EQ(completions, 1);
    EXPECT_EQ(outcome, aloe::stream::Error::TimedOut);
    // The life-cycle design: "`table_size()` falls at `Closed` instead of at `release()`".
    EXPECT_EQ(shard_.stack().tcp().slots_in_use(), 0U) << "the failed open released its slot";
}

// The life-cycle design, "The runtime": "a task that awaited `close()` and returned leaves a connection in
// `TimeWait`". The handle's destructor releases it there, with no RST, and the wait frees the slot a minute later.
TEST_F(TcpRuntime, AHandleDestroyedAfterCloseLeavesTheSlotWaiting) {
    const auto& tcp = shard_.stack().tcp();
    Seen seen;
    spawn(close_and_return(&shard_.stack().streams(), &seen));
    handshake(peer_);
    ASSERT_TRUE(seen.index.has_value()) << "accepted";
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "the FIN of close()";
    ASSERT_TRUE(frames[0].tcp->flags.has(TcpFlag::Fin));
    EXPECT_FALSE(seen.closed.has_value()) << "close() waits for the peer's FIN";
    peer_closes(peer_, frames[0]);
    ASSERT_TRUE(seen.closed.has_value()) << "close() completed, and the task returned";
    EXPECT_EQ(*seen.closed, Done{}) << "a normal close";
    frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "the ACK of the peer's FIN, and no RST";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(tcp.counters().resets_sent, 0U);
    EXPECT_EQ(tcp.slots_in_use(), 1U) << "the slot waits";
    EXPECT_EQ(tcp.released_in_time_wait(), 1U);
    EXPECT_EQ(tcp.counters().connections_released, 0U) << "released once its close was complete";
    EXPECT_EQ(tcp.connection(*seen.index).state(), State::TimeWait);
    EXPECT_FALSE(tcp.connection(*seen.index).owned()) << "the stack holds it";
    std::ignore = step(59s);
    EXPECT_EQ(tcp.slots_in_use(), 1U) << "at 59 s";
    std::ignore = step(1s);
    EXPECT_EQ(tcp.slots_in_use(), 0U) << "free at 60 s";
    EXPECT_EQ(tcp.released_in_time_wait(), 0U);
    EXPECT_TRUE(on_the_wire().empty()) << "the wait ends in silence";
}

// The life-cycle design, "The runtime": "a task that called `shutdown_write()` and returned without waiting leaves
// a released connection that the stack finishes".
TEST_F(TcpRuntime, ATaskThatReturnsAfterTheBricksCloseLeavesAReleasedConnection) {
    const auto& tcp = shard_.stack().tcp();
    Seen seen;
    spawn(close_through_the_brick_and_return(&shard_.stack().streams(), &seen));
    handshake(peer_);
    ASSERT_TRUE(seen.index.has_value()) << "accepted";
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "the FIN, and no RST";
    ASSERT_TRUE(frames[0].tcp->flags.has(TcpFlag::Fin));
    EXPECT_EQ(tcp.counters().connections_released, 1U) << "released in FinWait1, its close under way";
    EXPECT_FALSE(tcp.connection(*seen.index).owned()) << "the stack holds it";
    EXPECT_EQ(tcp.slots_in_use(), 1U);
    peer_closes(peer_, frames[0]);
    frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "one ACK, for the peer's FIN";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(tcp.counters().resets_sent, 0U);
    EXPECT_EQ(tcp.counters().connections_closed, 1U) << "the stack finished the close";
    EXPECT_EQ(tcp.released_in_time_wait(), 1U);
    std::ignore = step(59s);
    EXPECT_EQ(tcp.slots_in_use(), 1U) << "at 59 s";
    std::ignore = step(1s);
    EXPECT_EQ(tcp.slots_in_use(), 0U) << "free at 60 s";
}

// The life-cycle design, "The runtime": "A task that returns without closing resets, as today."
TEST_F(TcpRuntime, ATaskThatReturnsWithoutClosingStillResets) {
    const auto& tcp = shard_.stack().tcp();
    Seen seen;
    spawn(return_open(&shard_.stack().streams(), &seen));
    handshake(peer_);
    ASSERT_TRUE(seen.index.has_value()) << "accepted";
    const auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "one RST";
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Rst, TcpFlag::Ack}));
    EXPECT_EQ(tcp.counters().resets_sent, 1U);
    EXPECT_EQ(tcp.slots_in_use(), 0U) << "free at once";
    EXPECT_EQ(tcp.counters().connections_released, 0U);
}

// The life-cycle design, "The runtime": "The runtime's slot for an index is clean after `release`; the brick hands that
// index out again only once its own slot is free". The new task parks on `readable(1)` before the byte arrives, so the
// wait reads the slot's terminal state: the old connection's `Closed` left there would end it with `PeerClosed`.
TEST_F(TcpRuntime, TheRuntimesSlotIsCleanForTheNextConnectionOnTheIndex) {
    const auto& tcp = shard_.stack().tcp();
    Seen first;
    spawn(close_and_return(&shard_.stack().streams(), &first));
    handshake(peer_);
    ASSERT_TRUE(first.index.has_value()) << "accepted";
    const auto fin = on_the_wire();
    ASSERT_EQ(fin.size(), 1U) << "the FIN of close()";
    peer_closes(peer_, fin[0]);
    ASSERT_TRUE(first.closed.has_value()) << "the first task returned";
    std::ignore = on_the_wire();  // the ACK of the old peer's FIN
    std::ignore = step(60s);
    ASSERT_EQ(tcp.slots_in_use(), 0U) << "the wait is over";

    Seen second;
    spawn(read_one(&shard_.stack().streams(), &second));
    aloe::frames::TcpPeer next{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    handshake(next);
    ASSERT_TRUE(second.index.has_value()) << "accepted";
    EXPECT_EQ(*second.index, *first.index) << "the index the old connection held";
    EXPECT_FALSE(second.readable.has_value()) << "parked: nothing to read yet";
    const std::vector<std::byte> byte = aloe::frames::pattern(1, 0x6e);
    inject(next.data(byte));
    std::ignore = step();
    ASSERT_TRUE(second.readable.has_value());
    EXPECT_EQ(*second.readable, Bytes{1U}) << "the new peer's byte, not the old connection's end";
    EXPECT_EQ(second.unread, byte);
}

// Derived again by the design's "Several queues", where it stored the reply on queue 0 and on every sibling: "a sibling
// hands a forwarded resolution to a new call of the IP brick, which fills or updates an entry it holds and otherwise
// does nothing ... So a reply is used only by a shard that asked." A third shard, which does not ask, shows the last.
TEST_F(TcpRuntime, ArpForwardedOnceToSiblings) {
    // Three shards over a three-queue port, bound as siblings by hand and ticked from this thread.
    constexpr aloe::wire::MacAddress pair_mac{0x02, 0, 0, 0, 0, 0x44};
    constexpr aloe::wire::Ipv4Address pair_ip{10, 0, 0, 4};
    aloe::fabric::Port& pair = fabric_.add_port({.mac = pair_mac, .queues = 3, .pool_size = 128});
    const aloe::net::Ipv4Config config{.address = pair_ip, .prefix = 24, .gateway = aloe::testing::gateway_ip};
    Shard& first  = add_shard(pair, 0, config, aloe::tcp::TcpConfig{});
    Shard& second = add_shard(pair, 1, config, aloe::tcp::TcpConfig{});
    Shard& third  = add_shard(pair, 2, config, aloe::tcp::TcpConfig{});
    const std::array<aloe::runtime::ShardContext*, 2> for_first{&second.context(), &third.context()};
    const std::array<aloe::runtime::ShardContext*, 2> for_second{&first.context(), &third.context()};
    const std::array<aloe::runtime::ShardContext*, 2> for_third{&first.context(), &second.context()};
    first.context().set_siblings(for_first);
    second.context().set_siblings(for_second);
    third.context().set_siblings(for_third);
    EXPECT_FALSE(second.stack().ip().resolve(aloe::testing::gateway_ip, now_).has_value());
    EXPECT_EQ(second.stack().ip().counters().arp_requests_sent, 1U) << "the second shard asks";
    inject(aloe::frames::arp_frame(
        aloe::frames::arp_reply(aloe::testing::gateway_mac, aloe::testing::gateway_ip, pair_mac, pair_ip),
        pair_mac));  // ARP: queue 0
    std::ignore = first.step(now_ += 1ms);
    EXPECT_EQ(first.stack().ip().counters().resolutions, 1U) << "queue 0 reports the reply";
    EXPECT_FALSE(second.context().inbox().empty()) << "one forward posted to each sibling";
    EXPECT_FALSE(third.context().inbox().empty());
    std::ignore = first.step(now_ += 1ms);  // an empty tick forwards nothing again
    std::ignore = second.step(now_);
    std::ignore = third.step(now_);
    EXPECT_EQ(second.context().counters().inbox_received, 1U) << "forwarded once";
    EXPECT_EQ(third.context().counters().inbox_received, 1U);
    EXPECT_EQ(second.stack().ip().resolve(aloe::testing::gateway_ip, now_), aloe::testing::gateway_mac)
        << "the shard that asked resolves through the forward";
    EXPECT_EQ(second.stack().ip().counters().arp_requests_sent, 1U) << "with no request since its own";
    EXPECT_FALSE(first.stack().ip().resolve(aloe::testing::gateway_ip, now_).has_value())
        << "queue 0, which did not ask, stored nothing";
    EXPECT_EQ(first.stack().ip().counters().arp_requests_sent, 1U) << "so its lookup asks";
    EXPECT_FALSE(third.stack().ip().resolve(aloe::testing::gateway_ip, now_).has_value())
        << "a shard that did not ask stored nothing";
    EXPECT_EQ(third.stack().ip().counters().arp_requests_sent, 1U);
    std::ignore = second.step(now_ += 1ms);
    std::ignore = third.step(now_);
    EXPECT_TRUE(first.context().inbox().empty()) << "a forwarded resolution is not reported again";
    EXPECT_EQ(first.stack().forwards_dropped() + second.stack().forwards_dropped() + third.stack().forwards_dropped(),
              0U);
}

// A forwarded resolution takes the design's rule 1 for a frame, "It extends the entry's life only when it answers a
// request the brick itself has outstanding for that address", so frames that keep naming an address on queue 0 cannot
// keep a sibling's unused entry in its table.
TEST_F(TcpRuntime, FramesNamedAtQueueZeroDoNotKeepASiblingsUnusedEntriesAlive) {
    constexpr aloe::wire::MacAddress pair_mac{0x02, 0, 0, 0, 0, 0x44};
    constexpr aloe::wire::Ipv4Address pair_ip{10, 0, 0, 4};
    aloe::fabric::Port& pair = fabric_.add_port({.mac = pair_mac, .queues = 2, .pool_size = 128});
    const aloe::net::Ipv4Config config{.address = pair_ip, .prefix = 24, .gateway = aloe::testing::gateway_ip};
    Shard& first  = add_shard(pair, 0, config, aloe::tcp::TcpConfig{});
    Shard& second = add_shard(pair, 1, config, aloe::tcp::TcpConfig{});
    const std::array<aloe::runtime::ShardContext*, 1> for_first{&second.context()};
    const std::array<aloe::runtime::ShardContext*, 1> for_second{&first.context()};
    first.context().set_siblings(for_first);
    second.context().set_siblings(for_second);
    const std::vector<std::byte> reply = aloe::frames::arp_frame(
        aloe::frames::arp_reply(aloe::testing::gateway_mac, aloe::testing::gateway_ip, pair_mac, pair_ip), pair_mac);
    const auto deliver_at = [&](const TimePoint at) {
        now_ = at;
        inject(reply);  // ARP: queue 0, which forwards it
        std::ignore = first.step(now_);
        std::ignore = second.step(now_);
    };

    EXPECT_FALSE(second.stack().ip().resolve(aloe::testing::gateway_ip, now_).has_value());
    const TimePoint resolved_at = now_ + 1ms;
    deliver_at(resolved_at);
    ASSERT_EQ(second.stack().ip().resolve(aloe::testing::gateway_ip, now_), aloe::testing::gateway_mac)
        << "resolved by the answer to its own request";

    for (int round = 1; round <= 11; ++round) {  // every 10 s up to 110 s, and the entry is not used again
        deliver_at(resolved_at + round * 10s);
    }
    EXPECT_EQ(second.context().counters().inbox_received, 12U) << "every frame was forwarded and applied";
    EXPECT_EQ(first.stack().ip().counters().resolutions, 12U);

    now_ = resolved_at + 120s;
    EXPECT_FALSE(second.stack().ip().resolve(aloe::testing::gateway_ip, now_).has_value())
        << "expired 120 s after the answer to its own request";
    EXPECT_EQ(second.stack().ip().counters().arp_requests_sent, 2U) << "so it asks again";
}

// The design, under "What a static stack no longer compiles": "`tcp::Stack` still refuses, at construction, a brick
// that can resolve no neighbour". So a `Runtime` over static stacks with an empty table refuses at construction, before
// any shard thread exists. The table is named, empty: the four arguments without it do not compile for a static stack.
TEST(TcpRuntimeStatic, ARuntimeOverAStaticStackWithAnEmptyTableIsRefused) {
    aloe::fabric::Fabric fabric;
    aloe::fabric::Port& port = fabric.add_port({.mac = aloe::testing::stack_mac, .queues = 2, .pool_size = 128});
    std::string message;
    try {
        const aloe::runtime::Runtime<aloe::fabric::Port, StaticStack> runtime{
            aloe::runtime::RuntimeConfig{},
            port,
            aloe::net::Ipv4Config{.address = aloe::testing::stack_ip, .prefix = 24},
            aloe::tcp::TcpConfig{},
            aloe::net::StaticNeighboursConfig{}
        };
    } catch (const std::invalid_argument& error) {
        message = error.what();
    }
    ASSERT_FALSE(message.empty()) << "the runtime was built";
    EXPECT_NE(message.find("StaticNeighbours"), std::string::npos) << message;
    for (std::uint16_t queue = 0; queue < port.queue_count(); ++queue) {
        EXPECT_EQ(port.counters(queue), aloe::device::QueueCounters{}) << "nothing was started, so nothing was sent";
    }
}
