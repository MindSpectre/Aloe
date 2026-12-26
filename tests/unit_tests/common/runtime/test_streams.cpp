#include <algorithm>
#include <aloe/execution>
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
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>
#include <tcp_fixture.hpp>
#include <tcp_test_device.hpp>

// The senders over a real brick, with the context driven by hand: IP and TCP process, wake, run_once, wake, flush.
// No TcpStack yet; that composition arrives in Task 12.
namespace {

    using namespace std::chrono_literals;
    namespace ex = aloe::execution::ex;
    using aloe::runtime::ReceiveAction;
    using aloe::stream::Error;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpSequence;
    using Device    = aloe::testing::TcpTestDevice;
    using Ipv4      = aloe::net::Ipv4<Device, aloe::net::LearnedNeighbours, true>;
    using Tcp       = aloe::tcp::Stack<Ipv4, aloe::tcp::NewReno, aloe::tcp::FailFastIcmpErrors>;
    using Streams   = aloe::runtime::Streams<Tcp>;
    using Stream    = aloe::runtime::Stream<Tcp>;
    using TimePoint = aloe::core::TimePoint;
    using Bytes     = std::expected<std::size_t, Error>;  // an alias keeps the comma out of the gtest macros
    using Done      = std::expected<void, Error>;
    using Opened    = std::expected<Stream, Error>;

    constexpr TimePoint start{};

    /// Records one completion; the token lets a test stop the operation from the receiver's side.
    template <typename T>
    struct Recorder {
        using receiver_concept = ex::receiver_t;

        struct Env {
            ex::inplace_stop_token token;
            [[nodiscard]] ex::inplace_stop_token query(ex::get_stop_token_t) const noexcept {
                return token;
            }
        };

        std::optional<T>* value = nullptr;
        int* completions        = nullptr;
        bool* stopped           = nullptr;
        ex::inplace_stop_token token{};

        void set_value(T v) const noexcept {
            *value = std::move(v);
            ++*completions;
        }
        void set_stopped() const noexcept {
            *stopped = true;
            ++*completions;
        }
        [[nodiscard]] Env get_env() const noexcept {
            return Env{token};
        }
    };

    template <typename T>
    struct Slot {
        std::optional<T> value;
        int completions = 0;
        bool stopped    = false;
        ex::inplace_stop_source source;

        [[nodiscard]] Recorder<T> receiver() noexcept {
            return Recorder<T>{&value, &completions, &stopped, source.get_token()};
        }
    };

    class StreamsTest : public ::testing::Test {
    protected:
        aloe::fabric::Fabric fabric_;
        aloe::fabric::Port& harness_ =
            fabric_.add_port({.mac = aloe::testing::harness_mac, .pool_size = 256, .queue_depth = 4096});
        aloe::fabric::Port& port_ = fabric_.add_port({.mac = aloe::testing::stack_mac, .pool_size = 128});
        Device device_{port_};
        aloe::runtime::ShardContext context_{{.index = 0}, start};
        aloe::runtime::ShardContext::Current current_{context_};
        aloe::loop::ShardQueue<Device> queue_{device_, 0, 1, context_.counters().queue};
        Ipv4 ip_{queue_, aloe::testing::stack_config()};
        Tcp tcp_{ip_, context_.timers(), {}};
        Streams streams_{tcp_, context_};
        TimePoint now_                           = start;
        std::vector<aloe::fabric::Packet> burst_ = std::vector<aloe::fabric::Packet>(64);
        aloe::frames::TcpPeer peer_{aloe::testing::peer_spec(), TcpSequence{aloe::testing::tcp_peer_isn}};

        StreamsTest() {
            EXPECT_EQ(ip_.learn(aloe::testing::harness_ip, aloe::testing::harness_mac, now_),
                      aloe::net::ArpCache::Taught::Created)
                << "the harness's seed";
        }

        /// The receive half of a step: inject nothing or `frame`, process IP and TCP, then the first wake.
        void receive(const std::span<const std::byte> frame) {
            inject(frame);
            streams_.wake(now_);
        }

        /// `frame` through IP and TCP with no wake: the events it raises stay pending in the brick.
        void inject(const std::span<const std::byte> frame) {
            auto packet = harness_.allocate(0);
            ASSERT_TRUE(packet.has_value());
            ASSERT_TRUE(aloe::frames::fill(*packet, frame));
            std::array<aloe::fabric::Packet, 1> out{std::move(*packet)};
            ASSERT_EQ(harness_.transmit(0, out), 1U);
            const std::size_t received = queue_.receive(burst_);
            ip_.process(std::span<aloe::fabric::Packet>{burst_}.first(received), now_);
            streams_.process(ip_.received(aloe::wire::Ipv4Protocol::Tcp), now_);
            tcp_.process_errors(ip_.errors(), now_);
        }

        /// The rest of a step: tasks, the second wake, flush. Returns how many completions ran.
        std::size_t run_step() {
            now_ += 1ms;
            context_.set_now(now_);
            tcp_.process({}, now_);
            streams_.wake(now_);
            std::ignore                = queue_.flush();
            const std::uint64_t before = context_.counters().work_run;
            std::ignore                = context_.run_once(now_);
            streams_.wake(now_);
            tcp_.flush(now_);
            std::ignore = queue_.flush();
            return context_.counters().work_run - before;
        }

        [[nodiscard]] std::vector<aloe::frames::ParsedFrame> on_the_wire() {
            std::ignore = queue_.flush();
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

        /// A connection accepted through the senders, owned by the returned stream.
        [[nodiscard]] Stream accept_one(aloe::frames::TcpPeer& peer) {
            Slot<Opened> slot;
            auto operation = ex::connect(streams_.accept(aloe::testing::tcp_listen_port), slot.receiver());
            ex::start(operation);
            receive(peer.syn());
            auto frames = on_the_wire();
            if (frames.size() != 1) {
                ADD_FAILURE() << "expected the SYN-ACK";
                return {};
            }
            peer.see(frames[0]);
            receive(peer.ack());
            std::ignore = run_step();
            if (slot.completions != 1 || !slot.value || !*slot.value) {
                ADD_FAILURE() << "accept did not complete with a stream";
                return {};
            }
            return std::move(**slot.value);
        }

        enum class Delivery { Direct, Buffered, WithFin };
        enum class Reader { Once, Persistent };

        enum class Stop { Receiver, CancelStream };

        void stop_in_handler(const Stop stop) {
            std::uint16_t peer_port = 40001;
            for (const Reader reader : {Reader::Once, Reader::Persistent}) {
                for (const Delivery delivery : {Delivery::Direct, Delivery::Buffered, Delivery::WithFin}) {
                    SCOPED_TRACE(reader == Reader::Once ? "one-shot" : "persistent");
                    SCOPED_TRACE(delivery == Delivery::Direct     ? "direct"
                                 : delivery == Delivery::Buffered ? "buffered"
                                                                  : "with FIN");
                    aloe::frames::TcpPeer peer{aloe::testing::peer_spec(peer_port++), TcpSequence{2000U}};
                    Stream stream = accept_one(peer);
                    if (delivery == Delivery::Buffered) {
                        receive(peer.data(text("abc")));
                    }
                    Slot<Bytes> done;
                    unsigned calls = 0;
                    auto handler   = [&](auto&, const std::span<const std::byte> bytes) noexcept {
                        ++calls;
                        EXPECT_TRUE(std::ranges::equal(bytes, text("abc")));
                        if (stop == Stop::Receiver) {
                            done.source.request_stop();
                        } else {
                            stream.abort();
                        }
                        EXPECT_EQ(done.completions, 0);
                        return std::size_t{2};
                    };
                    auto exercise = [&](auto sender) {
                        auto op = ex::connect(std::move(sender), done.receiver());
                        ex::start(op);
                        if (delivery == Delivery::Direct) {
                            receive(peer.data(text("abc")));
                        } else if (delivery == Delivery::WithFin) {
                            receive(peer.segment(
                                {TcpFlag::Ack, TcpFlag::Fin}, text("abc"), peer.snd_nxt(), peer.rcv_nxt()));
                        }
                        const bool immediate = delivery == Delivery::Buffered && reader == Reader::Once;
                        EXPECT_EQ(done.completions, immediate ? 1 : 0);
                        EXPECT_EQ(run_step(), immediate ? 0U : 1U);
                        EXPECT_EQ(run_step(), 0U);
                    };
                    if (reader == Reader::Once) {
                        exercise(stream.receive(handler));
                    } else {
                        exercise(stream.receive_each([&](auto& c, const std::span<const std::byte> bytes) noexcept {
                            return ReceiveAction{.consumed = handler(c, bytes)};
                        }));
                    }
                    EXPECT_EQ(calls, 1U);
                    EXPECT_TRUE(done.stopped);
                    EXPECT_FALSE(done.value.has_value());
                    EXPECT_EQ(done.completions, 1);
                    ASSERT_EQ(stream.unread().size_bytes(), 1U);
                    EXPECT_TRUE(std::ranges::equal(stream.unread().front(), text("c")));
                    stream.release();
                    std::ignore = on_the_wire();
                }
            }
        }

        void release_and_reconnect(const Delivery delivery, const Reader reader, const std::size_t consumed) {
            Stream original      = accept_one(peer_);
            const auto index     = original.index();
            const auto available = tcp_.nodes_available();
            if (delivery == Delivery::Buffered) {
                receive(peer_.data(text("old")));
            }
            Slot<Opened> next;
            auto connect =
                ex::connect(streams_.connect({.address = aloe::testing::harness_ip, .port = 40001}), next.receiver());
            Slot<Bytes> done;
            auto replace = [&](auto&, const std::span<const std::byte> bytes) noexcept {
                EXPECT_EQ(bytes.size(), 3U);
                original.release();
                ex::start(connect);
                return consumed;
            };
            auto exercise = [&](auto sender) {
                auto op = ex::connect(std::move(sender), done.receiver());
                ex::start(op);
                if (delivery == Delivery::Direct) {
                    receive(peer_.data(text("old")));
                } else if (delivery == Delivery::WithFin) {
                    receive(peer_.segment({TcpFlag::Ack, TcpFlag::Fin}, text("old"), peer_.snd_nxt(), peer_.rcv_nxt()));
                }
                const bool immediate = delivery == Delivery::Buffered && reader == Reader::Once;
                EXPECT_EQ(done.completions, immediate ? 1 : 0);
                EXPECT_EQ(run_step(), immediate ? 0U : 1U);
            };
            if (reader == Reader::Once) {
                exercise(original.receive(replace));
            } else {
                exercise(original.receive_each([&](auto& c, std::span<const std::byte> bytes) noexcept {
                    return ReceiveAction{.consumed = replace(c, bytes)};
                }));
            }
            EXPECT_TRUE(done.stopped);
            EXPECT_EQ(done.completions, 1);
            EXPECT_EQ(tcp_.connection(index).state(), aloe::tcp::State::SynSent);
            EXPECT_TRUE(tcp_.connection(index).unread().empty());
            EXPECT_EQ(tcp_.nodes_available(), available);

            // The original completion must leave the replacement's handshake and data alone.
            const auto frames = on_the_wire();
            ASSERT_FALSE(frames.empty());
            ASSERT_TRUE(frames.back().tcp->flags.has(TcpFlag::Syn));
            aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
            receive(other.syn_ack(frames.back()));
            EXPECT_EQ(run_step(), 1U);
            ASSERT_TRUE(next.value && next.value->has_value());
            auto& fresh = **next.value;
            EXPECT_EQ(fresh.index(), index);
            receive(other.data(text("new")));
            ASSERT_EQ(fresh.unread().size_bytes(), 3U);
            EXPECT_TRUE(std::ranges::equal(fresh.unread().front(), text("new")));
            EXPECT_EQ(done.completions, 1);
        }

        [[nodiscard]] static std::vector<std::byte> text(const char* s) {
            std::vector<std::byte> out;
            for (; *s != '\0'; ++s) {
                out.push_back(static_cast<std::byte>(*s));
            }
            return out;
        }
    };

    // A stream sender completes on its shard, and may complete inline from start: affine, never "always async".
    using ReadableSender = decltype(std::declval<Stream&>().readable(1));
    using Behavior =
        decltype(ex::env_of_t<ReadableSender>::query(aloe::execution::get_completion_behavior_t<ex::set_value_t>{}));
    static_assert(aloe::execution::completion_behavior::is_affine(Behavior{}));
    static_assert(!aloe::execution::completion_behavior::is_always_asynchronous(Behavior{}));
    static_assert(std::same_as<Behavior,
                               decltype(aloe::execution::completion_behavior::asynchronous_affine |
                                        aloe::execution::completion_behavior::inline_completion)>);

}  // namespace

TEST_F(StreamsTest, ReceiveBorrowsOnceAndCompletesLaterWithoutAReceiveNode) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    const auto reserve = tcp_.reserved_nodes_available();
    Slot<Bytes> done;
    unsigned calls = 0;
    auto op        = ex::connect(stream.receive([&, id = std::make_unique<unsigned>(stream.index())](
                                                    auto& c, std::span<const std::byte> bytes) noexcept {
        EXPECT_EQ(c.index(), *id);
        EXPECT_EQ(tcp_.reserved_nodes_available(), reserve);
        EXPECT_TRUE(c.unread().empty());
        ++calls;
        return bytes.size();
    }),
                                 done.receiver());
    ex::start(op);
    inject(peer_.data(text("abc")));
    EXPECT_EQ(calls, 1U);
    EXPECT_TRUE(stream.unread().empty());
    EXPECT_EQ(done.completions, 0);
    inject(peer_.data(text("de")));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(stream.unread().size_bytes(), 2U);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(done.value, Bytes{3U});
    EXPECT_EQ(done.completions, 1);
    EXPECT_EQ(calls, 1U);
}

TEST_F(StreamsTest, ReceivePrefixLeavesTheSuffixAndQueuedReadsCompleteInline) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> first;
    auto a = ex::connect(stream.receive([](auto&, std::span<const std::byte>) noexcept { return std::size_t{2}; }),
                         first.receiver());
    ex::start(a);
    receive(peer_.data(text("abcde")));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(first.value, Bytes{2U});
    EXPECT_TRUE(std::ranges::equal(stream.unread().front(), text("cde")));
    Slot<Bytes> next;
    auto b = ex::connect(stream.receive([](auto&, std::span<const std::byte> bytes) noexcept { return bytes.size(); }),
                         next.receiver());
    ex::start(b);
    EXPECT_EQ(next.value, Bytes{3U});
    EXPECT_TRUE(stream.unread().empty());
    EXPECT_EQ(run_step(), 0U);
}

TEST_F(StreamsTest, DelayedStartAfterCancelAndSlotReuse) {
    auto original    = accept_one(peer_);
    const auto index = original.index();
    Slot<Bytes> done;
    unsigned calls{};
    auto op = ex::connect(original.receive([&](auto&, std::span<const std::byte> b) noexcept {
        ++calls;
        return b.size();
    }),
                          done.receiver());
    original.abort();
    original.release();
    std::ignore = on_the_wire();
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto next = accept_one(other);
    ASSERT_EQ(next.index(), index);
    receive(other.data(text("abc")));
    ex::start(op);
    EXPECT_EQ(done.completions, 1);
    EXPECT_EQ(run_step(), 0U);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(done.completions, 1);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(next.unread().size_bytes(), 3U);
}

TEST_F(StreamsTest, DelayedPersistentStartAfterReleaseAndSlotReuse) {
    auto original    = accept_one(peer_);
    const auto index = original.index();
    Slot<Bytes> done;
    unsigned calls{};
    auto read = original.receive_each([&](auto&, std::span<const std::byte> b) noexcept {
        ++calls;
        return ReceiveAction{.consumed = b.size(), .again = false};
    });
    original.release();
    std::ignore = on_the_wire();
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto next = accept_one(other);
    ASSERT_EQ(next.index(), index);
    auto op = ex::connect(read, done.receiver());
    ex::start(op);
    EXPECT_EQ(done.completions, 1);
    receive(other.data(text("abc")));
    EXPECT_EQ(run_step(), 0U);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(done.completions, 1);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(next.unread().size_bytes(), 3U);
}

TEST_F(StreamsTest, DelayedReadStopsAfterReleaseEvenBeforeReuse) {
    Stream original = accept_one(peer_);
    const auto read = original.readable(1);
    original.release();
    Slot<Bytes> done;
    auto op = ex::connect(read, done.receiver());
    ex::start(op);
    EXPECT_EQ(done.completions, 1);
    EXPECT_TRUE(done.stopped);
    done.source.request_stop();
    EXPECT_EQ(run_step(), 0U);
}

TEST_F(StreamsTest, DelayedSendAndCloseLeaveTheReplacementAlone) {
    Stream original  = accept_one(peer_);
    const auto index = original.index();
    const auto bytes = text("old");
    const auto send  = original.send(bytes);
    const auto close = original.close();
    original.release();
    std::ignore = on_the_wire();
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    Stream next = accept_one(other);
    ASSERT_EQ(next.index(), index);
    const auto committed = next.committed();
    Slot<Bytes> sent;
    Slot<Done> closed;
    auto write = ex::connect(send, sent.receiver());
    auto end   = ex::connect(close, closed.receiver());
    ex::start(write);
    ex::start(end);
    EXPECT_TRUE(sent.stopped);
    EXPECT_TRUE(closed.stopped);
    EXPECT_EQ(sent.completions, 1);
    EXPECT_EQ(closed.completions, 1);
    EXPECT_EQ(next.state(), aloe::tcp::State::Established);
    EXPECT_EQ(next.committed(), committed);
    closed.source.request_stop();
    EXPECT_EQ(run_step(), 0U);
    EXPECT_TRUE(on_the_wire().empty());
}

TEST_F(StreamsTest, DelayedReceiveFollowsAMovedOwner) {
    Stream original = accept_one(peer_);
    const auto read = original.receive([](auto&, std::span<const std::byte> bytes) noexcept { return bytes.size(); });
    Stream moved    = std::move(original);
    Slot<Bytes> done;
    auto op = ex::connect(read, done.receiver());
    ex::start(op);
    receive(peer_.data(text("abc")));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(done.value, Bytes{3U});
    EXPECT_FALSE(done.stopped);
    EXPECT_TRUE(moved.unread().empty());
}

TEST_F(StreamsTest, StoppedReceiveCannotClaimNewDataOrOutliveItsSlot) {
    Stream stream  = accept_one(peer_);
    unsigned calls = 0;
    auto count     = [&](auto&, std::span<const std::byte> bytes) noexcept {
        ++calls;
        return bytes.size();
    };
    Slot<Bytes> first;
    auto op = ex::connect(stream.receive(count), first.receiver());
    ex::start(op);
    first.source.request_stop();
    receive(peer_.data(text("x")));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(first.stopped);
    EXPECT_EQ(stream.unread().size_bytes(), 1U);
    stream.consume(1);
    Slot<Bytes> second;
    auto pending = ex::connect(stream.receive(count), second.receiver());
    ex::start(pending);
    stream.release();
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(second.stopped);
    EXPECT_EQ(second.completions, 1);
    EXPECT_EQ(calls, 0U);
}

TEST_F(StreamsTest, ReceiverStopDuringAnyReceiveKeepsThePrefixAndCompletesStopped) {
    stop_in_handler(Stop::Receiver);
}

TEST_F(StreamsTest, StreamCancelDuringAnyReceiveKeepsThePrefixAndCompletesStopped) {
    stop_in_handler(Stop::CancelStream);
}

TEST_F(StreamsTest, StopAfterDirectOfferReplacesTheResultWithoutInvokingTheHandlerAgain) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    unsigned calls = 0;
    auto op        = ex::connect(stream.receive([&](auto& c, std::span<const std::byte> bytes) noexcept {
        ++calls;
        EXPECT_EQ(c.try_send(bytes), bytes.size());
        return bytes.size();
    }),
                                 done.receiver());
    using Phase    = decltype(op)::Phase;
    ex::start(op);
    EXPECT_EQ(op.phase, Phase::Parked);
    receive(peer_.data(text("first")));
    EXPECT_EQ(op.phase, Phase::CompletionQueued);
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(done.completions, 0);
    done.source.request_stop();
    EXPECT_EQ(op.phase, Phase::CompletionQueued);
    receive(peer_.data(text("next")));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(op.phase, Phase::Completed);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(done.completions, 1);
    EXPECT_EQ(calls, 1U);
    ASSERT_EQ(stream.unread().size_bytes(), 4U);
    EXPECT_TRUE(std::ranges::equal(stream.unread().front(), text("next")));
    const auto frames = on_the_wire();
    ASSERT_FALSE(frames.empty());
    EXPECT_TRUE(std::ranges::equal(aloe::frames::tcp_payload(frames.front()), text("first")));
}

TEST_F(StreamsTest, StopBeforeQueuedBufferedVisitLeavesTheBacklogForTheNextReader) {
    Stream stream = accept_one(peer_);
    receive(peer_.data(text("abc")));
    Slot<Bytes> done;
    auto op     = ex::connect(stream.receive_each([](auto&, std::span<const std::byte>) noexcept {
        ADD_FAILURE() << "a queued stop must prevent the offer";
        return ReceiveAction{};
    }),
                              done.receiver());
    using Phase = decltype(op)::Phase;
    ex::start(op);
    EXPECT_EQ(op.phase, Phase::ResumeQueued);
    done.source.request_stop();
    EXPECT_EQ(op.phase, Phase::CompletionQueued);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(op.phase, Phase::Completed);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(done.completions, 1);
    ASSERT_EQ(stream.unread().size_bytes(), 3U);
    EXPECT_TRUE(std::ranges::equal(stream.unread().front(), text("abc")));
}

TEST_F(StreamsTest, StopFromInsideDirectHandlerDoesNotQueueTwice) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    auto op = ex::connect(stream.receive([&](auto&, std::span<const std::byte> bytes) noexcept {
        done.source.request_stop();
        return bytes.size();
    }),
                          done.receiver());
    ex::start(op);
    receive(peer_.data(text("abc")));
    EXPECT_EQ(done.completions, 0);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(done.completions, 1);
    EXPECT_TRUE(stream.unread().empty());
}

TEST_F(StreamsTest, ReceiveOnFinWaitsForQueuedDataThenReportsPeerClosed) {
    Stream stream  = accept_one(peer_);
    unsigned calls = 0;
    auto count     = [&](auto&, std::span<const std::byte> bytes) noexcept {
        ++calls;
        return bytes.size();
    };
    Slot<Bytes> done;
    auto op = ex::connect(stream.receive(count), done.receiver());
    ex::start(op);
    receive(peer_.segment({TcpFlag::Ack, TcpFlag::Fin}, text("bye"), peer_.snd_nxt(), peer_.rcv_nxt()));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(done.value, Bytes{3U});
    EXPECT_EQ(calls, 1U);
    EXPECT_TRUE(stream.unread().empty());
    Slot<Bytes> closed;
    auto eof = ex::connect(stream.receive(count), closed.receiver());
    ex::start(eof);
    EXPECT_EQ(closed.value, Bytes{std::unexpected{Error::PeerClosed}});
    EXPECT_EQ(calls, 1U);
}

TEST_F(StreamsTest, DeadlineFailsReceiveBeforeDelivery) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    auto op = ex::connect(stream.receive([](auto&, std::span<const std::byte> bytes) noexcept {
        ADD_FAILURE() << "deadline already expired";
        return bytes.size();
    }),
                          done.receiver());
    ex::start(op);
    stream.deadline(now_ + 1ms);
    std::ignore = run_step();
    std::ignore = run_step();
    EXPECT_EQ(done.value, Bytes{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(done.completions, 1);
}

TEST_F(StreamsTest, ReceiveAndReadableCanShareAShardWithoutStealingData) {
    Stream stream = accept_one(peer_);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    Stream queued = accept_one(other);
    Slot<Bytes> direct;
    Slot<Bytes> ready;
    unsigned calls = 0;
    auto op        = ex::connect(stream.receive([&](auto& c, std::span<const std::byte>) noexcept {
        EXPECT_EQ(c.index(), stream.index());
        ++calls;
        return std::size_t{0};
    }),
                                 direct.receiver());
    auto read      = ex::connect(queued.readable(4), ready.receiver());
    ex::start(op);
    ex::start(read);
    receive(other.data(text("ab")));
    EXPECT_EQ(run_step(), 0U);
    EXPECT_EQ(calls, 0U);
    receive(peer_.data(text("xy")));
    receive(other.data(text("cd")));
    EXPECT_EQ(run_step(), 2U);
    EXPECT_EQ(direct.value, Bytes{0U});
    EXPECT_EQ(ready.value, Bytes{4U});
    EXPECT_EQ(stream.unread().size_bytes(), 2U);
    EXPECT_EQ(queued.unread().size_bytes(), 4U);
    EXPECT_EQ(calls, 1U);
}

TEST_F(StreamsTest, ReleasedQueuedReceiveCannotTouchReusedSlot) {
    Stream stream    = accept_one(peer_);
    const auto index = stream.index();
    unsigned calls   = 0;
    Slot<Bytes> done;
    auto op = ex::connect(stream.receive([&](auto&, std::span<const std::byte> bytes) noexcept {
        ++calls;
        return bytes.size();
    }),
                          done.receiver());
    ex::start(op);
    receive(peer_.data(text("x")));
    stream.release();
    std::ignore = on_the_wire();
    aloe::frames::TcpPeer next{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    Stream fresh = accept_one(next);
    EXPECT_EQ(fresh.index(), index);
    EXPECT_EQ(calls, 1U);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(done.completions, 1);
    receive(next.data(text("abc")));
    EXPECT_EQ(fresh.unread().size_bytes(), 3U);
    EXPECT_EQ(calls, 1U);
}

TEST_F(StreamsTest, ReceiveResetCompletesWithoutCallingHandler) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    auto op = ex::connect(stream.receive([](auto&, std::span<const std::byte> bytes) noexcept {
        ADD_FAILURE() << "reset carried no data";
        return bytes.size();
    }),
                          done.receiver());
    ex::start(op);
    receive(peer_.rst());
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(done.value, Bytes{std::unexpected{Error::Reset}});
}

TEST_F(StreamsTest, StopDuringBufferedReceiveStillConsumesTheProcessedPrefix) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    auto op = ex::connect(stream.receive([&](auto&, std::span<const std::byte>) noexcept {
        done.source.request_stop();
        return std::size_t{2};
    }),
                          done.receiver());
    ex::start(op);
    receive(peer_.segment({TcpFlag::Ack, TcpFlag::Fin}, text("abc"), peer_.snd_nxt(), peer_.rcv_nxt()));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(done.completions, 1);
    EXPECT_EQ(stream.unread().size_bytes(), 1U);
}

TEST_F(StreamsTest, ReceiveEachStopsAtAFullBoundaryAndCompletesExactlyOnce) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    unsigned calls = 0;
    auto op        = ex::connect(
        stream.receive_each([&, left = std::make_unique<int>(3)](auto& c, std::span<const std::byte> bytes) noexcept {
            ++calls;
            EXPECT_TRUE(c.unread().empty());
            return ReceiveAction{.consumed = bytes.size(), .again = --*left != 0};
        }),
        done.receiver());
    ex::start(op);
    receive(peer_.data(text("a")));
    EXPECT_EQ(run_step(), 0U);
    receive(peer_.data(text("bc")));
    receive(peer_.data(text("def")));
    receive(peer_.data(text("next")));
    EXPECT_EQ(calls, 3U);
    EXPECT_EQ(done.completions, 0);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(done.value, Bytes{3U});
    EXPECT_EQ(done.completions, 1);
    EXPECT_TRUE(std::ranges::equal(stream.unread().front(), text("next")));
}

TEST_F(StreamsTest, ReceiveEachShortPrefixStopsEvenWhenAskedToContinue) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    auto op = ex::connect(
        stream.receive_each([](auto&, std::span<const std::byte>) noexcept { return ReceiveAction{.consumed = 2}; }),
        done.receiver());
    ex::start(op);
    receive(peer_.data(text("abcde")));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(done.value, Bytes{2U});
    EXPECT_TRUE(std::ranges::equal(stream.unread().front(), text("cde")));
    Slot<Bytes> paused;
    auto next =
        ex::connect(stream.receive_each([](auto&, std::span<const std::byte>) noexcept { return ReceiveAction{}; }),
                    paused.receiver());
    ex::start(next);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(paused.value, Bytes{0U});
    EXPECT_EQ(run_step(), 0U);
    EXPECT_EQ(stream.unread().size_bytes(), 3U);
}

TEST_F(StreamsTest, ReceiveEachDrainsOneBufferedChunkPerStepThenRearmsAndHandlesFin) {
    Stream stream = accept_one(peer_);
    receive(peer_.data(text("a")));
    receive(peer_.data(text("bc")));
    Slot<Bytes> done;
    std::vector<std::byte> seen;
    auto op     = ex::connect(stream.receive_each([&](auto&, std::span<const std::byte> bytes) noexcept {
        seen.append_range(bytes);
        return ReceiveAction{.consumed = bytes.size()};
    }),
                              done.receiver());
    using Phase = decltype(op)::Phase;
    ex::start(op);
    EXPECT_EQ(op.phase, Phase::ResumeQueued);
    EXPECT_TRUE(seen.empty());
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(std::ranges::equal(seen, text("a")));
    EXPECT_EQ(op.phase, Phase::ResumeQueued);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(std::ranges::equal(seen, text("abc")));
    EXPECT_EQ(op.phase, Phase::Parked);
    receive(peer_.data(text("d")));
    EXPECT_EQ(op.phase, Phase::Parked);
    EXPECT_EQ(run_step(), 0U);
    EXPECT_TRUE(std::ranges::equal(seen, text("abcd")));
    EXPECT_EQ(done.completions, 0);
    receive(peer_.segment({TcpFlag::Ack, TcpFlag::Fin}, text("ef"), peer_.snd_nxt(), peer_.rcv_nxt()));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(std::ranges::equal(seen, text("abcdef")));
    EXPECT_EQ(op.phase, Phase::Completed);
    EXPECT_EQ(done.value, Bytes{std::unexpected{Error::PeerClosed}});
    EXPECT_TRUE(stream.unread().empty());
}

TEST_F(StreamsTest, ReceiveEachHonoursStopFromDirectAndBufferedHandlers) {
    Stream stream = accept_one(peer_);
    for (const bool buffered : {false, true}) {
        Slot<Bytes> done;
        unsigned calls = 0;
        auto op        = ex::connect(stream.receive_each([&](auto&, std::span<const std::byte> bytes) noexcept {
            ++calls;
            done.source.request_stop();
            return ReceiveAction{.consumed = bytes.size()};
        }),
                                     done.receiver());
        if (buffered) {
            receive(peer_.data(text("xy")));
        }
        ex::start(op);
        if (!buffered) {
            receive(peer_.data(text("xy")));
        }
        EXPECT_EQ(run_step(), 1U);
        EXPECT_EQ(calls, 1U);
        EXPECT_TRUE(done.stopped);
        EXPECT_EQ(done.completions, 1);
        EXPECT_TRUE(stream.unread().empty());
    }
}

TEST_F(StreamsTest, ReceiveEachDropsQueuedWorkOnReleaseBeforeSlotReuse) {
    Stream stream    = accept_one(peer_);
    const auto index = stream.index();
    receive(peer_.data(text("a")));
    receive(peer_.data(text("b")));
    Slot<Bytes> done;
    unsigned calls = 0;
    auto op        = ex::connect(stream.receive_each([&](auto&, std::span<const std::byte> bytes) noexcept {
        ++calls;
        return ReceiveAction{.consumed = bytes.size()};
    }),
                                 done.receiver());
    ex::start(op);
    EXPECT_EQ(run_step(), 1U);
    stream.release();
    std::ignore = on_the_wire();
    aloe::frames::TcpPeer next{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    Stream fresh = accept_one(next);
    EXPECT_EQ(fresh.index(), index);
    EXPECT_TRUE(done.stopped);
    EXPECT_EQ(done.completions, 1);
    receive(next.data(text("xyz")));
    EXPECT_EQ(fresh.unread().size_bytes(), 3U);
    EXPECT_EQ(calls, 1U);
}

TEST_F(StreamsTest, BufferedHandlerCanReleaseBeforeANewConnectReusesTheSlot) {
    release_and_reconnect(Delivery::Buffered, Reader::Persistent, 3);
}

TEST_F(StreamsTest, OneShotBufferedReleaseAndReconnect) {
    release_and_reconnect(Delivery::Buffered, Reader::Once, 3);
}

TEST_F(StreamsTest, QueuedOneShotReleaseAndReconnect) {
    release_and_reconnect(Delivery::WithFin, Reader::Once, 3);
}

TEST_F(StreamsTest, DirectOneShotReleaseAndReconnect) {
    release_and_reconnect(Delivery::Direct, Reader::Once, 3);
}

TEST_F(StreamsTest, DirectPersistentReleaseAndReconnect) {
    release_and_reconnect(Delivery::Direct, Reader::Persistent, 3);
}

TEST_F(StreamsTest, DirectReleaseDoesNotQueueASuffixOnTheReplacement) {
    release_and_reconnect(Delivery::Direct, Reader::Persistent, 1);
}

TEST_F(StreamsTest, ZeroConsumptionOnReleaseLeavesTheReplacementClean) {
    release_and_reconnect(Delivery::Direct, Reader::Once, 0);
}

TEST_F(StreamsTest, ReceiveEachReportsResetWhileParked) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> done;
    auto op = ex::connect(stream.receive_each([](auto&, std::span<const std::byte> bytes) noexcept {
        return ReceiveAction{.consumed = bytes.size()};
    }),
                          done.receiver());
    ex::start(op);
    receive(peer_.data(text("xy")));
    receive(peer_.rst());
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(done.value, Bytes{std::unexpected{Error::Reset}});
}

TEST_F(StreamsTest, ImmediateStateBeforeParking) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    const std::uint64_t work_run = context_.counters().work_run;  // the accept's own completion ran already
    receive(peer_.data(text("abc")));
    Slot<Bytes> readable;
    auto operation = ex::connect(stream.readable(1), readable.receiver());
    ex::start(operation);
    EXPECT_EQ(readable.completions, 1) << "the level is met: no parking, no run_once";
    EXPECT_EQ(readable.value, Bytes{3U});
    EXPECT_EQ(context_.counters().work_run, work_run);
}

TEST_F(StreamsTest, ReadableCountsBytesAcrossChunks) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    auto operation = ex::connect(stream.readable(5), readable.receiver());
    ex::start(operation);
    receive(peer_.data(text("ab")));
    EXPECT_EQ(run_step(), 0U);
    receive(peer_.data(text("cdef")));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(readable.value, Bytes{6U});
    EXPECT_EQ(stream.unread().size_bytes(), 6U);
    stream.consume(1);
    EXPECT_EQ(stream.unread().size_bytes(), 5U);
    EXPECT_EQ(stream.unread().front().size(), 1U);
}

TEST_F(StreamsTest, EverySenderValueAndError) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    Slot<Bytes> writable;
    Slot<Done> acked;
    auto readable_op = ex::connect(stream.readable(2), readable.receiver());
    ex::start(readable_op);
    EXPECT_EQ(readable.completions, 0) << "parked";
    receive(peer_.data(text("ab")));
    EXPECT_EQ(readable.completions, 0) << "queued, not run: the wake pass never calls a receiver";
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(readable.value, Bytes{2U});
    std::ignore = on_the_wire();  // the ACK of "ab", sent at the step's flush

    const auto bytes = text("hello");
    Slot<Bytes> sent;
    auto send_op = ex::connect(stream.send(bytes), sent.receiver());
    ex::start(send_op);
    EXPECT_EQ(sent.value, Bytes{5U}) << "writable: completes at once";
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    const TcpSequence after = frames[0].tcp->sequence + 5U;
    auto acked_op           = ex::connect(stream.acked(after), acked.receiver());
    ex::start(acked_op);
    EXPECT_EQ(acked.completions, 0);
    peer_.see(frames[0]);
    receive(peer_.ack());
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(acked.value.has_value() && acked.value->has_value());

    auto writable_op = ex::connect(stream.writable(1), writable.receiver());
    ex::start(writable_op);
    EXPECT_EQ(writable.value, Bytes{1460U});

    Slot<Done> close;
    auto close_op = ex::connect(stream.close(), close.receiver());
    ex::start(close_op);
    frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_TRUE(frames[0].tcp->flags.has(TcpFlag::Fin));
    receive(peer_.ack(frames[0]));
    receive(peer_.fin());
    EXPECT_EQ(run_step(), 1U) << "close() completes when the connection closes";
    EXPECT_TRUE(close.value.has_value() && close.value->has_value());
    Slot<Done> closed;
    auto closed_op = ex::connect(stream.closed(), closed.receiver());
    ex::start(closed_op);
    EXPECT_EQ(closed.completions, 1) << "already closed: completes at once";
    EXPECT_TRUE(closed.value.has_value() && closed.value->has_value()) << "a normal close is not an error";
    stream.release();
    // The life-cycle design: "A connection enters it when the close that this side began is complete": released in
    // TimeWait, the connection holds its slot until the wait ends, and the release sends nothing.
    EXPECT_EQ(tcp_.slots_in_use(), 1U);
    EXPECT_EQ(tcp_.released_in_time_wait(), 1U);

    // closed() parked on its own: one Closed wait per slot, so close() and closed() never park together.
    std::ignore = on_the_wire();  // the ACK of the peer's FIN
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    Stream second = accept_one(other);
    ASSERT_TRUE(second.valid());
    Slot<Done> parked;
    auto parked_op = ex::connect(second.closed(), parked.receiver());
    ex::start(parked_op);
    EXPECT_EQ(parked.completions, 0) << "parked";
    second.shutdown_write();  // initiate the FIN while closed() waits
    frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_TRUE(frames[0].tcp->flags.has(TcpFlag::Fin));
    receive(other.ack(frames[0]));
    receive(other.fin());
    EXPECT_EQ(run_step(), 1U) << "closed() completes";
    EXPECT_TRUE(parked.value.has_value() && parked.value->has_value()) << "a normal close is not an error";
}

TEST_F(StreamsTest, InPlaceSendCommitsOneSegmentSynchronously) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    const auto bytes = aloe::frames::pattern(37);
    ASSERT_TRUE(stream.try_send(bytes.size(),
                                [&](std::span<std::byte> out) noexcept { std::ranges::copy(bytes, out.begin()); }));
    EXPECT_EQ(stream.unacknowledged(), 37U);
    const auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_TRUE(std::ranges::equal(aloe::frames::tcp_payload(frames.front()), bytes));
}

TEST_F(StreamsTest, UnreachableEndsPendingAndLaterWaits) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    auto read = ex::connect(stream.readable(1), readable.receiver());
    ex::start(read);
    ASSERT_EQ(stream.connection().try_send(aloe::frames::pattern(10)), 10U);
    const auto data = on_the_wire();
    ASSERT_EQ(data.size(), 1U);
    auto datagram = data[0].ipv4_header;
    datagram.append_range(data[0].l4);
    const auto frame = aloe::frames::ethernet_frame(
        aloe::testing::harness_mac, aloe::testing::stack_mac, aloe::frames::ethertype_ipv4, datagram);
    inject(aloe::frames::icmp_error_frame({.destination_mac = aloe::testing::stack_mac,
                                           .source_mac      = aloe::testing::harness_mac,
                                           .source          = aloe::testing::gateway_ip,
                                           .destination     = aloe::testing::stack_ip},
                                          frame));
    EXPECT_TRUE(stream.events().unreachable());
    Slot<Done> closed;
    auto close_op = ex::connect(stream.closed(), closed.receiver());
    ex::start(close_op);
    EXPECT_EQ(closed.value, Done{std::unexpected{Error::Unreachable}}) << "pending event, before wake";
    std::ignore = run_step();
    EXPECT_EQ(readable.value, Bytes{std::unexpected{Error::Unreachable}});
    ASSERT_TRUE(stream.connection().icmp_error());
    EXPECT_EQ(stream.connection().icmp_error()->reporter, aloe::testing::gateway_ip);
    Slot<Bytes> late;
    auto late_op = ex::connect(stream.writable(1), late.receiver());
    ex::start(late_op);
    EXPECT_EQ(late.value, Bytes{std::unexpected{Error::Unreachable}}) << "remembered after wake";
}

TEST_F(StreamsTest, ClosedSeesUndrainedTimeout) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    std::ignore = on_the_wire();
    stream.shutdown_write();  // a FIN the peer never acknowledges
    // The retransmission timer runs on the shard's wheel: the FIN goes again on the RTO, doubling up to rto_max, and
    // TimedOut follows data_retries resends, about 930 s in these one-second steps, inside run_once with no wake after.
    for (int second = 0; second < 1024 && stream.state() != aloe::tcp::State::Closed; ++second) {
        now_ += 1s;
        tcp_.process({}, now_);
        std::ignore = context_.run_once(now_);
        std::ignore = on_the_wire();
    }
    ASSERT_EQ(stream.state(), aloe::tcp::State::Closed);
    ASSERT_TRUE(stream.events().timed_out()) << "raised and not yet drained";
    Slot<Done> closed;
    auto closed_op = ex::connect(stream.closed(), closed.receiver());
    ex::start(closed_op);
    EXPECT_EQ(closed.completions, 1);
    EXPECT_EQ(closed.value, Done{std::unexpected{Error::TimedOut}}) << "a timeout, not a normal close";
}

TEST_F(StreamsTest, ClosedStartedWhileClosedIsPendingInTheWaitCompletes) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    std::ignore = on_the_wire();
    stream.shutdown_write();  // no Closed wait is parked
    const auto fin = on_the_wire();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    inject(peer_.fin());  // completes the close this side began, with no wake after it
    ASSERT_EQ(stream.state(), aloe::tcp::State::TimeWait);
    ASSERT_TRUE(stream.events().closed()) << "raised and not yet drained";
    Slot<Done> closed;
    auto closed_op = ex::connect(stream.closed(), closed.receiver());
    ex::start(closed_op);
    EXPECT_EQ(closed.completions, 1) << "completes at once, from the pending event";
    EXPECT_EQ(closed.value, Done{}) << "a normal close is not an error";
}

TEST_F(StreamsTest, ResetCompletesWaitersWithErrors) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    Slot<Done> closed;
    auto readable_op = ex::connect(stream.readable(1), readable.receiver());
    auto closed_op   = ex::connect(stream.closed(), closed.receiver());
    ex::start(readable_op);
    ex::start(closed_op);
    receive(peer_.rst());
    EXPECT_EQ(run_step(), 2U);
    EXPECT_EQ(readable.value, Bytes{std::unexpected{Error::Reset}});
    EXPECT_EQ(closed.value, Done{std::unexpected{Error::Reset}});
    Slot<Bytes> late;
    auto late_op = ex::connect(stream.writable(1), late.receiver());
    ex::start(late_op);
    EXPECT_EQ(late.value, Bytes{std::unexpected{Error::Reset}}) << "terminal state is remembered";
}

TEST_F(StreamsTest, ReleasedConnectCannotAbandonTheNextOpenInItsSlot) {
    Slot<Opened> first;
    auto old = ex::connect(streams_.connect({.address = aloe::testing::harness_ip, .port = 40001}), first.receiver());
    ex::start(old);
    const auto index = old.index;
    std::ignore      = on_the_wire();
    streams_.release(index);  // The old stopped completion is still on the ready queue.

    Slot<Opened> second;
    auto next =
        ex::connect(streams_.connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}),
                    second.receiver());
    ex::start(next);
    EXPECT_EQ(next.index, index);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(first.stopped);
    EXPECT_EQ(first.completions, 1);
    EXPECT_TRUE(tcp_.in_use(index));
    EXPECT_EQ(second.completions, 0);

    const auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    receive(peer_.syn_ack(frames.front()));
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(second.value && *second.value);
    EXPECT_EQ((**second.value).state(), aloe::tcp::State::Established);
}

TEST_F(StreamsTest, StoppedConnectStillReleasesAReusedSlotItOwns) {
    const auto peer = aloe::tcp::Endpoint{.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port};
    for (int attempt = 0; attempt < 2; ++attempt) {
        Slot<Opened> opened;
        auto op = ex::connect(streams_.connect(peer), opened.receiver());
        ex::start(op);
        EXPECT_EQ(tcp_.slots_in_use(), 1U);
        opened.source.request_stop();
        EXPECT_EQ(run_step(), 1U);
        EXPECT_TRUE(opened.stopped);
        EXPECT_EQ(tcp_.slots_in_use(), 0U);
    }
}

TEST_F(StreamsTest, ConnectValueAndErrors) {
    Slot<Opened> refused;
    Ipv4 bare{
        queue_, {.address = aloe::testing::stack_ip, .prefix = 24}
    };
    Tcp bare_tcp{bare, context_.timers(), {}};
    Streams bare_streams{bare_tcp, context_};
    auto bare_op = ex::connect(bare_streams.connect({.address = aloe::testing::far_ip, .port = 7}), refused.receiver());
    ex::start(bare_op);
    EXPECT_EQ(refused.completions, 1);
    ASSERT_TRUE(refused.value.has_value());
    EXPECT_EQ(refused.value->error(), Error::NoRoute);

    Slot<Opened> connected;
    auto op =
        ex::connect(streams_.connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}),
                    connected.receiver());
    ex::start(op);
    EXPECT_EQ(connected.completions, 0) << "parked on Connected";
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    receive(peer_.syn_ack(frames[0]));
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(connected.value.has_value() && connected.value->has_value());
    Stream stream = std::move(**connected.value);
    EXPECT_EQ(stream.state(), aloe::tcp::State::Established);
    EXPECT_EQ(on_the_wire().size(), 1U) << "the deferred handshake ACK left at the flush";

    Slot<Opened> reset;
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto reset_op =
        ex::connect(streams_.connect({.address = aloe::testing::harness_ip, .port = 40001}), reset.receiver());
    ex::start(reset_op);
    frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    other.see(frames[0]);
    receive(other.rst());
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(reset.value.has_value());
    EXPECT_EQ(reset.value->error(), Error::Refused) << "a reset before Connected is a refusal";
    // The life-cycle design: "`table_size()` falls at `Closed` instead of at `release()`".
    EXPECT_EQ(tcp_.slots_in_use(), 1U) << "the refused slot was released by the operation";
}

TEST_F(StreamsTest, AcceptedBacklogAndListenerErrors) {
    Slot<Opened> first;
    auto first_op = ex::connect(streams_.accept(aloe::testing::tcp_listen_port), first.receiver());
    ex::start(first_op);  // creates the listener
    std::vector<aloe::frames::TcpPeer> peers;
    for (std::uint16_t port = 40000; port < 40003; ++port) {
        peers.emplace_back(aloe::testing::peer_spec(port), TcpSequence{1000U});
    }
    for (auto& peer : peers) {
        receive(peer.syn());
        auto frames = on_the_wire();
        ASSERT_EQ(frames.size(), 1U);
        peer.see(frames[0]);
        receive(peer.ack());
    }
    EXPECT_EQ(run_step(), 1U) << "the parked accept took the first";
    ASSERT_TRUE(first.value.has_value() && first.value->has_value());
    EXPECT_EQ((**first.value).remote().port, 40000U);
    for (std::uint16_t port = 40001; port < 40003; ++port) {
        Slot<Opened> next;
        auto op = ex::connect(streams_.accept(aloe::testing::tcp_listen_port), next.receiver());
        ex::start(op);
        EXPECT_EQ(next.completions, 1) << "from the backlog, at once";
        ASSERT_TRUE(next.value.has_value() && next.value->has_value());
        EXPECT_EQ((**next.value).remote().port, port) << "in arrival order";
        (**next.value).release();
    }
    Tcp small{ip_, context_.timers(), {.listeners = 1}};
    Streams small_streams{small, context_};
    ASSERT_TRUE(small.listen(80).has_value());
    Slot<Opened> full;
    auto full_op = ex::connect(small_streams.accept(81), full.receiver());
    ex::start(full_op);
    ASSERT_TRUE(full.value.has_value());
    EXPECT_EQ(full.value->error(), Error::TableFull);
    Slot<Opened> in_use;
    auto in_use_op = ex::connect(small_streams.accept(80), in_use.receiver());
    ex::start(in_use_op);
    ASSERT_TRUE(in_use.value.has_value());
    EXPECT_EQ(in_use.value->error(), Error::AddressInUse) << "another listener already owns this port";
}

TEST_F(StreamsTest, ShutdownWriteStillAllowsThePeerToReply) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    EXPECT_EQ(stream.payload_mss(), 1460U);
    stream.shutdown_write();
    EXPECT_EQ(stream.writable_bytes(), 0U);
    const auto fin = on_the_wire();
    ASSERT_EQ(fin.size(), 1U);
    ASSERT_TRUE(fin.front().tcp);
    ASSERT_TRUE(fin.front().tcp->flags.has(TcpFlag::Fin));
    peer_.see(fin.front());

    Slot<Bytes> readable;
    auto op = ex::connect(stream.readable(2), readable.receiver());
    ex::start(op);
    receive(peer_.data(text("ok")));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(readable.value, Bytes{2U});
    EXPECT_EQ(stream.state(), aloe::tcp::State::FinWait2);
    stream.consume(2);
    receive(peer_.fin());
}

TEST_F(StreamsTest, PeerClosedBelowThresholdAndUnreadStaysReadable) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    auto op = ex::connect(stream.readable(10), readable.receiver());
    ex::start(op);
    receive(peer_.data(text("abc")));
    EXPECT_EQ(run_step(), 0U) << "three is below ten";
    receive(peer_.fin());
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(readable.value, Bytes{std::unexpected{Error::PeerClosed}});
    Slot<Bytes> smaller;
    auto smaller_op = ex::connect(stream.readable(3), smaller.receiver());
    ex::start(smaller_op);
    EXPECT_EQ(smaller.value, Bytes{3U}) << "what came before the FIN is readable";
}

TEST_F(StreamsTest, PositiveWritableThreshold) {
    peer_.spec().window = 40;
    Stream stream       = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    EXPECT_EQ(stream.writable_bytes(), 40U);
    Slot<Bytes> writable;
    auto op = ex::connect(stream.writable(100), writable.receiver());
    ex::start(op);
    EXPECT_EQ(writable.completions, 0) << "forty is below a hundred: parked";
    peer_.spec().window = 200;
    receive(peer_.ack());
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(writable.value, Bytes{200U});
}

TEST_F(StreamsTest, TwoDrainsQueueOnce) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    auto op = ex::connect(stream.readable(1), readable.receiver());
    ex::start(op);
    receive(peer_.data(text("x")));  // wake number one queued it
    streams_.wake(now_);             // wake number two finds nothing parked
    EXPECT_EQ(readable.completions, 0);
    EXPECT_EQ(run_step(), 1U) << "one node in the chain";
    EXPECT_EQ(readable.completions, 1);
}

TEST_F(StreamsTest, ReleaseQueuedCompletionThenReuseSlot) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    const std::uint32_t index = stream.index();
    Slot<Bytes> readable;
    auto op = ex::connect(stream.readable(1), readable.receiver());
    ex::start(op);
    receive(peer_.data(text("x")));  // queued with value 1
    stream.release();                // before the completion ran
    std::ignore = on_the_wire();     // the RST
    aloe::frames::TcpPeer next{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    Stream reused = accept_one(next);
    ASSERT_TRUE(reused.valid());
    EXPECT_EQ(reused.index(), index) << "the same slot";
    EXPECT_EQ(readable.completions, 1) << "the old completion ran during the accept's step";
    EXPECT_TRUE(readable.stopped) << "stopped, with its own saved state; the reused slot was never touched";
    EXPECT_FALSE(reused.connection().events().any());
    Slot<Bytes> fresh;
    auto fresh_op = ex::connect(reused.readable(1), fresh.receiver());
    ex::start(fresh_op);
    EXPECT_EQ(fresh.completions, 0) << "no stale wake reached the new connection";
    reused.release();  // a started operation outlives its completion: drain it before its state goes out of scope
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(fresh.stopped);
}

TEST_F(StreamsTest, CancelQueuedCompletionAndCancelParked) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    auto op = ex::connect(stream.readable(1), readable.receiver());
    ex::start(op);
    receive(peer_.data(text("x")));
    stream.abort();  // the completion is queued: its outcome becomes stopped, nothing is enqueued twice
    EXPECT_EQ(readable.completions, 0);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(readable.stopped);
    EXPECT_EQ(stream.state(), aloe::tcp::State::Closed) << "cancel aborts";
    EXPECT_TRUE(on_the_wire().back().tcp->flags.has(TcpFlag::Rst));
    Slot<Bytes> after;
    auto after_op = ex::connect(stream.writable(1), after.receiver());
    ex::start(after_op);
    EXPECT_TRUE(after.stopped) << "started after cancel: stopped at once";
}

TEST_F(StreamsTest, DeadlineFailsAllWaitersAndAbortsOnce) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    Slot<Done> acked;
    auto readable_op = ex::connect(stream.readable(1), readable.receiver());
    auto acked_op    = ex::connect(stream.acked(stream.committed() + 1U), acked.receiver());
    ex::start(readable_op);
    ex::start(acked_op);
    stream.deadline(now_ + 5ms);
    EXPECT_EQ(context_.timers().pending(), 1U) << "one timer per connection";
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(run_step(), 0U);
    }
    EXPECT_EQ(run_step(), 2U) << "the deadline fired inside run_once and both completions ran next";
    EXPECT_EQ(readable.value, Bytes{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(acked.value, Done{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
}

TEST_F(StreamsTest, DelayedConnectWithAnExpiredDeadlineNeverOpens) {
    const auto peer = aloe::tcp::Endpoint{.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port};
    const auto delayed = streams_.connect(peer, now_ + 1ms);
    std::ignore        = run_step();
    Slot<Opened> open;
    auto op = ex::connect(delayed, open.receiver());
    ex::start(op);
    EXPECT_EQ(open.completions, 1);
    EXPECT_TRUE(on_the_wire().empty()) << "a late start must not send a SYN";
    EXPECT_EQ(tcp_.slots_in_use(), 0U);
    EXPECT_EQ(context_.timers().pending(), 0U);
    std::ignore = run_step();
    ASSERT_TRUE(open.value && !*open.value);
    EXPECT_EQ(open.value->error(), Error::DeadlineExceeded);
}

TEST_F(StreamsTest, EstablishedResetWinsOnTheDeadlineStep) {
    Stream stream = accept_one(peer_);
    Slot<std::expected<Stream::View, Error>> read;
    auto op = ex::connect(stream.read(), read.receiver());
    ex::start(op);
    stream.set_deadline(now_ + 1ms);
    receive(peer_.rst());
    EXPECT_EQ(context_.timers().pending(), 0U);
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(read.value && !*read.value);
    EXPECT_EQ(read.value->error(), Error::Reset);
    EXPECT_EQ(read.completions, 1);
    EXPECT_EQ(tcp_.counters().resets_sent, 0U);
}

TEST_F(StreamsTest, DeadlineReplacesQueuedReadinessAndPersistsAfterAbortEvent) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> read;
    auto op = ex::connect(stream.wait_readable(), read.receiver());
    ex::start(op);
    stream.set_deadline(now_ + 1ms);
    receive(peer_.data(text("abc")));
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(read.value, Bytes{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(read.completions, 1);
    EXPECT_EQ(stream.state(), aloe::tcp::State::Closed);
    Slot<Done> closed;
    auto next = ex::connect(stream.wait_closed(), closed.receiver());
    ex::start(next);
    EXPECT_EQ(closed.value, Done{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(run_step(), 0U);
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
}

TEST_F(StreamsTest, DeadlineAfterDirectReplyDoesNotRepeatTheHandlerOrUndoTheSend) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> read;
    unsigned calls    = 0;
    const auto before = stream.committed();
    auto op           = ex::connect(stream.receive([&](auto& connection, std::span<const std::byte> bytes) noexcept {
        ++calls;
        return connection.try_send(bytes);
    }),
                                    read.receiver());
    ex::start(op);
    stream.set_deadline(now_ + 1ms);
    receive(peer_.data(text("abc")));
    EXPECT_EQ(stream.committed(), before + 3U);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(read.completions, 1);
    EXPECT_EQ(read.value, Bytes{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(tcp_.counters().data_segments_sent, 1U);
}

TEST_F(StreamsTest, DeadlineEndsAPartialSendWithoutRetryingItsCommittedPrefix) {
    peer_.spec().window = 40;
    Stream stream       = accept_one(peer_);
    stream.set_deadline(now_ + 1ms);
    const auto bytes  = aloe::frames::pattern(100);
    const auto before = stream.committed();
    Slot<Bytes> sent;
    auto op = ex::connect(stream.send(bytes), sent.receiver());
    ex::start(op);
    EXPECT_EQ(stream.committed(), before + 40U);
    EXPECT_EQ(sent.completions, 0);
    std::ignore = run_step();
    std::ignore = run_step();
    EXPECT_EQ(sent.value, Bytes{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(sent.completions, 1);
    EXPECT_EQ(tcp_.counters().data_segments_sent, 1U);
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
}

TEST_F(StreamsTest, ReceiverStopBeforeTheDeadlineIsStillStopped) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> read;
    auto op = ex::connect(stream.wait_readable(), read.receiver());
    ex::start(op);
    stream.set_deadline(now_ + 1ms);
    read.source.request_stop();
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(read.stopped);
    EXPECT_FALSE(read.value);
    EXPECT_EQ(read.completions, 1);
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
}

TEST_F(StreamsTest, DeadlineCanBeReplacedAndClearedWithoutCancellingTheRead) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> read;
    auto op = ex::connect(stream.wait_readable(), read.receiver());
    ex::start(op);
    stream.set_deadline(now_ + 1ms);
    stream.set_deadline(now_ + 3ms);
    EXPECT_EQ(context_.timers().pending(), 1U);
    EXPECT_EQ(run_step(), 0U);
    stream.clear_deadline();
    stream.clear_deadline();
    EXPECT_EQ(context_.timers().pending(), 0U);
    std::ignore = run_step();
    std::ignore = run_step();
    EXPECT_EQ(read.completions, 0);
    receive(peer_.data(text("abc")));
    std::ignore = run_step();
    EXPECT_EQ(read.value, Bytes{3U});
}

TEST_F(StreamsTest, DueDeadlineAbortsImmediatelyAndRejectsLaterSenders) {
    Stream stream    = accept_one(peer_);
    const auto bytes = text("abc");
    const auto send  = stream.send(bytes);
    stream.set_deadline(now_);
    EXPECT_EQ(stream.state(), aloe::tcp::State::Closed);
    stream.clear_deadline();
    stream.set_deadline(now_ + 1ms);
    EXPECT_EQ(context_.timers().pending(), 0U);
    Slot<Bytes> sent;
    auto op = ex::connect(send, sent.receiver());
    ex::start(op);
    EXPECT_EQ(sent.value, Bytes{std::unexpected{Error::DeadlineExceeded}});
    EXPECT_EQ(tcp_.counters().data_segments_sent, 0U);
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
}

TEST_F(StreamsTest, AbortDisarmsTheDeadlineAndStopsWaiters) {
    Stream stream = accept_one(peer_);
    Slot<Bytes> read;
    auto op = ex::connect(stream.wait_readable(), read.receiver());
    ex::start(op);
    stream.set_deadline(now_ + 1ms);
    stream.abort();
    stream.abort();
    EXPECT_EQ(context_.timers().pending(), 0U);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(read.stopped);
    EXPECT_FALSE(read.value);
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
}

TEST_F(StreamsTest, ReleaseAfterExpiryStopsQueuedWorkBeforeReuse) {
    Stream stream    = accept_one(peer_);
    const auto index = stream.index();
    Slot<Bytes> read;
    auto op = ex::connect(stream.wait_readable(), read.receiver());
    ex::start(op);
    stream.set_deadline(now_);
    stream.release();
    std::ignore = on_the_wire();
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(read.stopped);
    EXPECT_FALSE(read.value);
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto next = accept_one(other);
    ASSERT_EQ(next.index(), index);
    Slot<Bytes> ready;
    auto fresh = ex::connect(next.wait_writable(), ready.receiver());
    ex::start(fresh);
    EXPECT_TRUE(ready.value && ready.value->has_value());
    EXPECT_EQ(read.completions, 1);
}

TEST_F(StreamsTest, CloseSelectedOnTheDeadlineStepStaysSuccessful) {
    Stream stream = accept_one(peer_);
    Slot<Done> closed;
    auto op = ex::connect(stream.close(), closed.receiver());
    ex::start(op);
    const auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    stream.set_deadline(now_ + 1ms);
    receive(peer_.ack(frames.front()));
    receive(peer_.fin());
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(closed.value, Done{});
    EXPECT_EQ(tcp_.counters().resets_sent, 0U);
}

TEST_F(StreamsTest, DeadlineSetInsideAHandlerCompletesExactlyOnce) {
    for (const bool buffered : {false, true}) {
        for (const bool persistent : {false, true}) {
            auto peer   = aloe::frames::TcpPeer{aloe::testing::peer_spec(), TcpSequence{2000U}};
            auto stream = accept_one(peer);
            if (buffered) {
                receive(peer.data(text("before")));
            }
            Slot<Bytes> result;
            unsigned visits = 0;
            auto expire     = [&](auto&, std::span<const std::byte> bytes) noexcept {
                ++visits;
                stream.set_deadline(now_);
                return bytes.size();
            };
            auto start_read = [&](auto sender) {
                auto op = ex::connect(std::move(sender), result.receiver());
                ex::start(op);
                if (!buffered) {
                    receive(peer.data(text("during")));
                }
                std::ignore = run_step();
                std::ignore = run_step();
                EXPECT_EQ(result.value, Bytes{std::unexpected{Error::DeadlineExceeded}});
                EXPECT_EQ(result.completions, 1);
                EXPECT_EQ(visits, 1U);
            };
            if (persistent) {
                start_read(stream.receive_each([&](auto& c, std::span<const std::byte> bytes) noexcept {
                    return ReceiveAction{.consumed = expire(c, bytes)};
                }));
            } else {
                start_read(stream.receive(expire));
            }
            stream.release();
            std::ignore = on_the_wire();
        }
    }
}

TEST_F(StreamsTest, ReceiverStopDrainsParkedOperation) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    auto op = ex::connect(stream.readable(1), readable.receiver());
    ex::start(op);
    readable.source.request_stop();  // the scope's stop at shutdown looks like this
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(readable.stopped);
    EXPECT_EQ(stream.state(), aloe::tcp::State::Established) << "a receiver stop does not abort the connection";
    Slot<Bytes> already;
    Recorder<Bytes> receiver = already.receiver();
    already.source.request_stop();
    auto already_op = ex::connect(stream.readable(1), receiver);
    ex::start(already_op);
    EXPECT_TRUE(already.stopped) << "an already requested token completes stopped in start";
}

TEST_F(StreamsTest, ReceiverStopThenReleaseBeforeItRuns) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    Slot<Bytes> readable;
    auto op = ex::connect(stream.readable(1), readable.receiver());
    ex::start(op);
    readable.source.request_stop();  // queued stopped, still on the slot's active list until its completion
    stream.release();                // detaches the old operation before the slot is reused
    std::ignore = on_the_wire();     // the RST
    aloe::frames::TcpPeer next{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    Stream reused = accept_one(next);
    ASSERT_TRUE(reused.valid());
    EXPECT_EQ(readable.completions, 1);
    EXPECT_TRUE(readable.stopped);
    Slot<Bytes> fresh;
    auto fresh_op = ex::connect(reused.readable(1), fresh.receiver());
    ex::start(fresh_op);
    reused.abort();
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(fresh.stopped) << "abort reached only the replacement wait";
    EXPECT_EQ(fresh.completions, 1);
}

TEST_F(StreamsTest, MoveOwnerReleasesOnce) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    {
        Stream moved = std::move(stream);
        EXPECT_FALSE(stream.valid());  // NOLINT(bugprone-use-after-move): the moved-from handle is inert by contract
        EXPECT_TRUE(moved.valid());
        // The life-cycle design: "`table_size()` falls at `Closed` instead of at `release()`".
        EXPECT_EQ(tcp_.slots_in_use(), 1U);
    }
    EXPECT_EQ(tcp_.slots_in_use(), 0U) << "the owner's destructor released";
    stream.release();  // NOLINT(bugprone-use-after-move): inert: a no-op
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
}

TEST_F(StreamsTest, SendRefusalParksUntilRetryHint) {
    Stream stream = accept_one(peer_);
    ASSERT_TRUE(stream.valid());
    device_.refuse_transmit = true;
    auto filler             = port_.allocate(0);
    ASSERT_TRUE(filler.has_value());
    std::ignore      = queue_.transmit(std::move(*filler));  // the one-slot ring now holds a packet the device refuses
    const auto bytes = text("hello");
    Slot<Bytes> sent;
    auto op = ex::connect(stream.send(bytes), sent.receiver());
    ex::start(op);
    EXPECT_EQ(sent.completions, 0) << "refused: parked, although writable_bytes() is still positive";
    EXPECT_EQ(stream.writable_bytes(), 1460U);
    EXPECT_EQ(run_step(), 1U) << "the retry hint woke it, and the retry was refused again: parked again";
    EXPECT_EQ(sent.completions, 0);
    device_.refuse_transmit = false;
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(sent.value, Bytes{5U});
    const auto frames = on_the_wire();
    ASSERT_FALSE(frames.empty());
    EXPECT_EQ(aloe::frames::tcp_payload(frames.back()).size(), 5U);
}

TEST_F(StreamsTest, ConnectDeadlineExpiresAnUnansweredSyn) {
    Slot<Opened> opened;
    auto op = ex::connect(
        streams_.connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}, now_ + 5ms),
        opened.receiver());
    ex::start(op);
    EXPECT_EQ(opened.completions, 0) << "parked on Connected";
    EXPECT_EQ(on_the_wire().size(), 1U) << "the SYN";
    EXPECT_EQ(context_.timers().pending(), 2U) << "the SYN's retransmit timer and the deadline";
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(run_step(), 0U);
    }
    EXPECT_EQ(run_step(), 1U) << "the deadline fired inside run_once and the completion ran next";
    ASSERT_TRUE(opened.value && !*opened.value);
    EXPECT_EQ(opened.value->error(), Error::DeadlineExceeded);
    // The life-cycle design: "`table_size()` falls at `Closed` instead of at `release()`".
    EXPECT_EQ(tcp_.slots_in_use(), 0U) << "the half-open connection was released by the operation";
    EXPECT_TRUE(on_the_wire().empty()) << "a SYN-SENT abort sends no RST";
    EXPECT_EQ(context_.timers().pending(), 0U);
}

TEST_F(StreamsTest, ConnectRefusalWinsOnDeadlineStep) {
    Slot<Opened> opened;
    auto op = ex::connect(
        streams_.connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}, now_ + 5ms),
        opened.receiver());
    ex::start(op);
    const auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    ASSERT_TRUE(frames.front().tcp.has_value());
    ASSERT_TRUE(frames.front().tcp->flags.has(TcpFlag::Syn));
    peer_.see(frames.front());
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(run_step(), 0U);
    }

    inject(peer_.rst());  // the deadline step's first wake selects the refusal before timers run
    EXPECT_EQ(run_step(), 1U);
    EXPECT_EQ(opened.completions, 1);
    EXPECT_FALSE(opened.stopped);
    EXPECT_EQ(tcp_.slots_in_use(), 0U);
    EXPECT_EQ(context_.timers().pending(), 0U);
    ASSERT_TRUE(opened.value.has_value());
    ASSERT_FALSE(opened.value->has_value());
    EXPECT_EQ(opened.value->error(), Error::Refused);
}

TEST_F(StreamsTest, ConnectDeadlineDoesNotOutliveTheHandover) {
    Slot<Opened> connected;
    auto op = ex::connect(
        streams_.connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}, now_ + 1ms),
        connected.receiver());
    ex::start(op);
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U);
    inject(peer_.syn_ack(frames[0]));  // The deadline step selects Connected before advancing the wheel.
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(connected.value.has_value() && connected.value->has_value());
    Stream stream = std::move(**connected.value);
    EXPECT_EQ(context_.timers().pending(), 0U) << "the connect deadline went with the hand-over";
    for (int i = 0; i < 8; ++i) {
        std::ignore = run_step();
    }
    EXPECT_EQ(stream.state(), aloe::tcp::State::Established) << "past the old deadline, still open";
    EXPECT_EQ(tcp_.counters().resets_sent, 0U);
}

TEST_F(StreamsTest, ConnectToASilentNextHopIsUnresolved) {
    Slot<Opened> opened;
    auto op = ex::connect(streams_.connect({.address = aloe::testing::far_ip, .port = 7}), opened.receiver());
    ex::start(op);
    EXPECT_EQ(opened.completions, 0) << "the SYN waits for the gateway's MAC";
    std::size_t ran = 0;
    for (int step = 0; step < 3100 && ran == 0; ++step) {  // 300 polls at 10 ms, one step per millisecond
        ran = run_step();
    }
    EXPECT_EQ(ran, 1U);
    ASSERT_TRUE(opened.value.has_value());
    EXPECT_EQ(opened.value->error(), Error::NeighbourUnresolved);
    EXPECT_GE(now_ - start, 3000ms);
    // The life-cycle design: "`table_size()` falls at `Closed` instead of at `release()`".
    EXPECT_EQ(tcp_.slots_in_use(), 0U) << "released by the operation";
    EXPECT_EQ(tcp_.counters().connections_unresolved, 1U);
    EXPECT_EQ(context_.timers().pending(), 0U);
}

TEST_F(StreamsTest, UnlistenStopsTheParkedAcceptAndFreesThePort) {
    streams_.unlisten(aloe::testing::tcp_listen_port);  // nothing listens yet: a no-op
    Slot<Opened> parked;
    auto op = ex::connect(streams_.accept(aloe::testing::tcp_listen_port), parked.receiver());
    ex::start(op);
    EXPECT_TRUE(tcp_.listening(aloe::testing::tcp_listen_port));
    streams_.unlisten(aloe::testing::tcp_listen_port);
    EXPECT_FALSE(tcp_.listening(aloe::testing::tcp_listen_port)) << "the brick stopped listening at once";
    EXPECT_EQ(parked.completions, 0) << "the completion runs from the run queue, not inside unlisten";
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(parked.stopped);
    receive(peer_.syn());
    EXPECT_EQ(tcp_.counters().dropped_no_connection, 1U) << "a SYN to the port is answered with RST now";
    EXPECT_EQ(tcp_.table_size(), 0U);
    Slot<Opened> again;
    auto again_op = ex::connect(streams_.accept(aloe::testing::tcp_listen_port), again.receiver());
    ex::start(again_op);
    EXPECT_EQ(again.completions, 0) << "listening afresh, parked";
    EXPECT_TRUE(tcp_.listening(aloe::testing::tcp_listen_port));
    streams_.unlisten(aloe::testing::tcp_listen_port);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(again.stopped);
}

TEST_F(StreamsTest, UnlistenReleasesTheBacklogWithReset) {
    Slot<Opened> first;
    auto first_op = ex::connect(streams_.accept(aloe::testing::tcp_listen_port), first.receiver());
    ex::start(first_op);          // creates the listener
    first.source.request_stop();  // cancelled: the listener stays, so the handshakes below fill its backlog
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(first.stopped);
    std::vector<aloe::frames::TcpPeer> peers;
    for (std::uint16_t port = 40000; port < 40002; ++port) {
        peers.emplace_back(aloe::testing::peer_spec(port), TcpSequence{1000U});
    }
    for (auto& peer : peers) {
        receive(peer.syn());
        auto frames = on_the_wire();
        ASSERT_EQ(frames.size(), 1U);
        peer.see(frames[0]);
        receive(peer.ack());
    }
    // The life-cycle design: "`table_size()` falls at `Closed` instead of at `release()`".
    EXPECT_EQ(tcp_.slots_in_use(), 2U) << "accepted and taken by nobody: two slots held";
    streams_.unlisten(aloe::testing::tcp_listen_port);
    EXPECT_EQ(tcp_.slots_in_use(), 0U) << "the backlog went back to the brick";
    EXPECT_EQ(tcp_.counters().resets_sent, 2U) << "each peer learns its connection is gone";
    const auto frames = on_the_wire();
    EXPECT_EQ(std::ranges::count_if(
                  frames, [](const aloe::frames::ParsedFrame& f) { return f.tcp && f.tcp->flags.has(TcpFlag::Rst); }),
              2);
    EXPECT_EQ(run_step(), 0U) << "nothing was parked";
}

TEST_F(StreamsTest, UnlistenFreesTheListenerRecord) {
    Tcp small{ip_, context_.timers(), {.listeners = 1}};
    Streams small_streams{small, context_};
    Slot<Opened> seven;
    auto seven_op = ex::connect(small_streams.accept(7), seven.receiver());
    ex::start(seven_op);
    Slot<Opened> eight;
    auto eight_op = ex::connect(small_streams.accept(8), eight.receiver());
    ex::start(eight_op);
    ASSERT_TRUE(eight.value.has_value());
    EXPECT_EQ(eight.value->error(), Error::TableFull) << "one record, taken by port 7";
    small_streams.unlisten(7);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(seven.stopped);
    Slot<Opened> eight_again;
    auto eight_again_op = ex::connect(small_streams.accept(8), eight_again.receiver());
    ex::start(eight_again_op);
    EXPECT_EQ(eight_again.completions, 0) << "the record unlisten freed serves port 8";
    EXPECT_TRUE(small.listening(8));
    small_streams.unlisten(8);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(eight_again.stopped);
}

TEST_F(StreamsTest, HandshakeInFlightAtUnlistenIsReleasedOnArrival) {
    Slot<Opened> parked;
    auto op = ex::connect(streams_.accept(aloe::testing::tcp_listen_port), parked.receiver());
    ex::start(op);
    receive(peer_.syn());
    auto frames = on_the_wire();
    ASSERT_EQ(frames.size(), 1U) << "the SYN-ACK: a handshake in flight";
    // The life-cycle design: "`table_size()` falls at `Closed` instead of at `release()`".
    EXPECT_EQ(tcp_.slots_in_use(), 1U);
    streams_.unlisten(aloe::testing::tcp_listen_port);
    EXPECT_EQ(run_step(), 1U);
    EXPECT_TRUE(parked.stopped);
    EXPECT_EQ(tcp_.slots_in_use(), 1U) << "the brick keeps a handshake already in flight";
    peer_.see(frames[0]);
    receive(peer_.ack());  // Accepted is raised for a port nobody listens on any more
    EXPECT_EQ(tcp_.slots_in_use(), 0U) << "released on arrival";
    EXPECT_EQ(tcp_.counters().resets_sent, 1U);
    EXPECT_EQ(tcp_.counters().connections_accepted, 1U);
}

TEST_F(StreamsTest, ParkedAndFreshReadsAgreeWhenFinAndResetShareAWake) {
    using Batch = std::expected<Stream::View, Error>;
    auto stream = accept_one(peer_);
    Slot<Batch> parked;
    auto op = ex::connect(stream.read(), parked.receiver());
    ex::start(op);
    inject(peer_.fin());
    inject(peer_.rst());
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(parked.value && !*parked.value);
    EXPECT_EQ(parked.value->error(), Error::Reset);

    Slot<Batch> fresh;
    auto next = ex::connect(stream.read(), fresh.receiver());
    ex::start(next);
    ASSERT_TRUE(fresh.value && !*fresh.value);
    EXPECT_EQ(fresh.value->error(), Error::Reset);
}

TEST_F(StreamsTest, ReadDrainsDataBeforeResetWhenFinAndResetShareAWake) {
    using Batch = std::expected<Stream::View, Error>;
    auto stream = accept_one(peer_);
    Slot<Batch> read;
    auto op = ex::connect(stream.read(), read.receiver());
    ex::start(op);
    inject(peer_.data(text("last")));
    inject(peer_.fin());
    inject(peer_.rst());
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(read.value && *read.value);
    EXPECT_TRUE(std::ranges::equal((**read.value).front(), text("last")));
    stream.consume(4);

    Slot<Batch> after;
    auto next = ex::connect(stream.read(), after.receiver());
    ex::start(next);
    ASSERT_TRUE(after.value && !*after.value);
    EXPECT_EQ(after.value->error(), Error::Reset);
}

TEST_F(StreamsTest, RetryingReaderReportsResetWhenFinAndResetShareAWake) {
    auto stream = accept_one(peer_);
    std::optional<Done> outcome;
    auto watch = [](Stream& owner, std::optional<Done>& result) -> aloe::runtime::task<void> {
        result =
            co_await owner.receive_each(aloe::runtime::RetryWhenWritable{1},
                                        [](auto&, std::span<const std::byte> bytes) noexcept { return bytes.size(); });
    };
    aloe::runtime::Scheduler{context_}.spawn(watch(stream, outcome));
    inject(peer_.fin());
    inject(peer_.rst());
    std::ignore = run_step();
    EXPECT_EQ(outcome, Done{std::unexpected{Error::Reset}});
    EXPECT_TRUE(context_.scope().empty());
}

TEST_F(StreamsTest, ReadBorrowsTheQueuedSpansAndReturnsEmptyAfterTheLastBytes) {
    Stream stream = accept_one(peer_);
    using Batch   = std::expected<Stream::View, Error>;
    Slot<Batch> first;
    auto op = ex::connect(stream.read(), first.receiver());
    ex::start(op);
    receive(peer_.data(text("ab")));
    receive(peer_.segment({TcpFlag::Ack, TcpFlag::Fin}, text("c"), peer_.snd_nxt(), peer_.rcv_nxt()));
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(first.value && *first.value);
    EXPECT_EQ((**first.value).size_bytes(), 3U);
    EXPECT_EQ((**first.value).front().data(), stream.unread().front().data());
    stream.consume(2);
    Slot<Batch> tail;
    auto end = ex::connect(stream.read(), tail.receiver());
    ex::start(end);
    ASSERT_TRUE(tail.value && *tail.value);
    EXPECT_TRUE(std::ranges::equal((**tail.value).front(), text("c")));
    stream.consume(1);
    Slot<Batch> eof;
    auto last = ex::connect(stream.read(), eof.receiver());
    ex::start(last);
    ASSERT_TRUE(eof.value && *eof.value);
    EXPECT_TRUE((**eof.value).empty());
}

TEST_F(StreamsTest, ReadPreservesResetAndStoppedCompletions) {
    Stream stream = accept_one(peer_);
    using Batch   = std::expected<Stream::View, Error>;
    Slot<Batch> failed;
    auto op = ex::connect(stream.read(), failed.receiver());
    ex::start(op);
    receive(peer_.rst());
    EXPECT_EQ(run_step(), 1U);
    ASSERT_TRUE(failed.value && !*failed.value);
    EXPECT_EQ(failed.value->error(), Error::Reset);
    auto late = stream.read();
    stream.release();
    Slot<Batch> released;
    auto delayed = ex::connect(late, released.receiver());
    ex::start(delayed);
    EXPECT_TRUE(released.stopped);
    EXPECT_FALSE(released.value);
}

TEST_F(StreamsTest, PersistentRetryParksForCreditThenOffersOnlyTheUnreadSuffix) {
    peer_.spec().window = 40;
    Stream stream       = accept_one(peer_);
    unsigned visits     = 0;
    std::optional<Done> done;
    auto handler = [&](auto&, std::span<const std::byte> bytes) noexcept -> std::size_t {
        ++visits;
        if (visits == 1) {
            EXPECT_TRUE(std::ranges::equal(bytes, text("abc")));
            return 1;
        }
        EXPECT_TRUE(std::ranges::equal(bytes, text("bc")));
        return bytes.size();
    };
    auto record = [](auto operation, std::optional<Done>& result) -> aloe::runtime::task<void> {
        result = co_await std::move(operation);
    };
    aloe::runtime::Scheduler{context_}.spawn(
        record(stream.receive_each(aloe::runtime::RetryWhenWritable{100}, handler), done));
    receive(peer_.data(text("abc")));
    for (int i = 0; i < 4; ++i) {
        std::ignore = run_step();
    }
    EXPECT_EQ(visits, 1U);
    EXPECT_EQ(stream.unread().size_bytes(), 2U);
    peer_.spec().window = 200;
    receive(peer_.ack());
    for (int i = 0; i < 4; ++i) {
        std::ignore = run_step();
    }
    EXPECT_EQ(visits, 2U);
    EXPECT_TRUE(stream.unread().empty());
    receive(peer_.fin());
    std::ignore = run_step();
    ASSERT_TRUE(done.has_value());
    EXPECT_TRUE(done->has_value());
    EXPECT_TRUE(context_.scope().empty());
}

TEST_F(StreamsTest, PersistentRetryCannotFollowAReleasedOwnerAcrossTheYield) {
    Stream stream   = accept_one(peer_);
    unsigned visits = 0;
    auto handler    = [&, state = std::make_unique<int>(0)](auto&, std::span<const std::byte>) noexcept {
        ++*state;
        ++visits;
        return std::size_t{0};
    };
    aloe::runtime::Scheduler{context_}.spawn(
        stream.receive_each(aloe::runtime::RetryWhenWritable{1}, std::move(handler)));
    receive(peer_.data(text("abc")));
    std::ignore = run_step();
    EXPECT_EQ(visits, 1U);
    stream.release();
    for (int i = 0; i < 3; ++i) {
        std::ignore = run_step();
    }
    EXPECT_EQ(visits, 1U);
    EXPECT_EQ(context_.counters().tasks_stopped, 1U);
    EXPECT_TRUE(context_.scope().empty());
}

TEST_F(StreamsTest, DelayedRetryReaderDoesNotAttachToAnotherPeerInTheSameSlot) {
    Stream original  = accept_one(peer_);
    const auto index = original.index();
    unsigned calls   = 0;
    auto delayed     = original.receive_each(aloe::runtime::RetryWhenWritable{1},
                                             [&](auto&, std::span<const std::byte> bytes) noexcept {
                                             ++calls;
                                             return bytes.size();
                                             });
    original.release();
    std::ignore = on_the_wire();
    aloe::frames::TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto next = accept_one(other);
    ASSERT_EQ(next.index(), index);
    aloe::runtime::Scheduler{context_}.spawn(std::move(delayed));
    receive(other.data(text("abc")));
    std::ignore = run_step();
    EXPECT_EQ(next.unread().size_bytes(), 3U);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(context_.counters().tasks_stopped, 1U);
    next.release();
    std::ignore = run_step();
    EXPECT_TRUE(context_.scope().empty());
}

TEST_F(StreamsTest, PersistentRetrySurfacesResetWhileBlockedOnCredit) {
    peer_.spec().window = 40;
    Stream stream       = accept_one(peer_);
    std::optional<Done> outcome;
    auto watch = [](Stream& owner, std::optional<Done>& result) -> aloe::runtime::task<void> {
        result = co_await owner.receive_each(aloe::runtime::RetryWhenWritable{100},
                                             [](auto&, std::span<const std::byte>) noexcept { return std::size_t{0}; });
    };
    aloe::runtime::Scheduler{context_}.spawn(watch(stream, outcome));
    receive(peer_.data(text("abc")));
    std::ignore = run_step();
    EXPECT_FALSE(outcome.has_value());
    receive(peer_.rst());
    std::ignore = run_step();
    EXPECT_EQ(outcome, Done{std::unexpected{Error::Reset}});
    EXPECT_TRUE(context_.scope().empty());
}
