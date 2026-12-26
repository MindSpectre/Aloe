#include <aloe/core>
#include <aloe/device>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/net>
#include <aloe/runtime>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <latch>
#include <optional>
#include <span>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>
#include <tcp_fixture.hpp>

namespace {

    using namespace std::chrono_literals;
    using aloe::stream::Error;
    using aloe::testing::harness_ip;
    using aloe::testing::harness_mac;
    using aloe::testing::stack_ip;
    using aloe::testing::stack_mac;
    using Stack = aloe::runtime::TcpStack<aloe::fabric::Port,
                                          aloe::tcp::NewReno,
                                          aloe::net::StaticNeighbours,
                                          aloe::tcp::FailFastIcmpErrors,
                                          aloe::tcp::FixedMtu>;
    static_assert(std::same_as<Stack::Tcp::MtuPolicy, aloe::tcp::FixedMtu>);
    static_assert(
        std::same_as<Stack::Tcp, aloe::tcp::Stack<Stack::Ip, aloe::tcp::NewReno, aloe::tcp::FailFastIcmpErrors>>);
    using Shard     = aloe::runtime::Shard<aloe::fabric::Port, Stack>;
    using Context   = aloe::runtime::ShardContext;
    using Inbox     = aloe::runtime::detail::IcmpInbox;
    using Frame     = std::vector<std::byte>;
    using TimePoint = aloe::core::TimePoint;

    constexpr TimePoint start{};
    constexpr auto deadline = start + 5ms;

    struct Outcome {
        std::optional<Error> connect_error{};
        std::optional<Error> read_error{};
        bool connected = false;
    };

    /// A successful open leaves one segment outstanding and a pending read.
    aloe::runtime::task<void> client(Stack::StreamsType& streams, Outcome& outcome) {
        auto stream = co_await streams.connect({.address = harness_ip, .port = aloe::testing::tcp_peer_port}, deadline);
        if (!stream) {
            outcome.connect_error = stream.error();
            co_return;
        }
        outcome.connected = true;
        const auto data   = aloe::frames::pattern(10);
        if (co_await stream->send(data)) {
            if (const auto read = co_await stream->readable(1); !read) {
                outcome.read_error = read.error();
            }
        }
    }

    /// Two queues, stepped separately. The TCP tuple belongs to queue 1. The ICMP reporter's address selects the
    /// queue that receives the quote, independently of the TCP tuple.
    class RuntimeIcmp : public ::testing::Test {
    protected:
        aloe::fabric::Fabric fabric_;
        aloe::fabric::Port& peer_ = fabric_.add_port({.mac = harness_mac, .pool_size = 128});
        aloe::fabric::Port& port_ = fabric_.add_port({.mac = stack_mac, .queues = 2, .pool_size = 128});
        const aloe::net::Ipv4Config ip_{.address = stack_ip, .prefix = 24};
        const aloe::net::StaticNeighboursConfig table_{.entries = {{.address = harness_ip, .mac = harness_mac}}};
        Outcome outcome_{};
        Shard source_{{}, port_, 0, start, ip_, aloe::tcp::TcpConfig{}, table_};
        Shard owner_{{}, port_, 1, start, ip_, aloe::tcp::TcpConfig{}, table_};

        void SetUp() override {
            source_.context().set_siblings(std::array{&owner_.context()});
            owner_.context().set_siblings(std::array{&source_.context()});
        }

        void TearDown() override {
            for (Shard* shard : {&source_, &owner_}) {
                const Context::Current current{shard->context()};
                shard->context().request_stop();
                for (int tick = 0; tick < 10 && !shard->context().try_finish(); ++tick) {
                    std::ignore = shard->step(shard->context().now() + 1ms);
                }
                EXPECT_TRUE(shard->context().drained());
            }
        }

        void connect() {
            const Context::Current current{owner_.context()};
            owner_.scheduler().spawn(client(owner_.stack().streams(), outcome_));
            std::ignore = owner_.step(start);
        }

        [[nodiscard]] Frame receive() {
            std::array<aloe::fabric::Packet, 1> packet;
            if (peer_.receive(0, packet) == 0) {
                return {};
            }
            const auto bytes = aloe::frames::bytes_of(packet[0]);
            return {bytes.begin(), bytes.end()};
        }

        void inject(const Frame& frame) {
            auto packet = peer_.allocate(0);
            ASSERT_TRUE(packet);
            ASSERT_TRUE(aloe::frames::fill(*packet, frame));
            std::array<aloe::fabric::Packet, 1> out{std::move(*packet)};
            ASSERT_EQ(peer_.transmit(0, out), 1U);
        }

        [[nodiscard]] Frame report(const Frame& quote, const std::uint16_t queue) const {
            for (unsigned host = 3; host < 255; ++host) {
                const aloe::wire::Ipv4Address router{10, 0, 0, static_cast<std::uint8_t>(host)};
                if (aloe::device::queue_for(
                        port_.steering(),
                        {.source = router, .destination = stack_ip, .protocol = aloe::wire::Ipv4Protocol::Icmp}) ==
                    queue) {
                    return aloe::frames::icmp_error_frame({.destination_mac = stack_mac,
                                                           .source_mac      = harness_mac,
                                                           .source          = router,
                                                           .destination     = stack_ip},
                                                          quote);
                }
            }
            ADD_FAILURE() << "no reporter steers to " << queue;
            return {};
        }

        /// Answer the SYN, then take the segment the client sends as soon as it wakes.
        [[nodiscard]] Frame data(aloe::frames::TcpPeer& remote) {
            connect();
            const auto syn = aloe::frames::parse_frame(receive()).value();
            inject(remote.syn_ack(syn));
            std::ignore = owner_.step(start + 1ms);
            EXPECT_TRUE(outcome_.connected);
            return receive();  // the ACK of the SYN-ACK rides on these data
        }
    };

}  // namespace

TEST(IcmpDefault, TheBricksAndRuntimeUseTheBuildChoice) {
    using Ip      = aloe::net::Ipv4<aloe::fabric::Port>;
    using Tcp     = aloe::tcp::Stack<Ip>;
    using Runtime = aloe::runtime::TcpStack<aloe::fabric::Port>;
    static_assert(std::same_as<Tcp, Runtime::Tcp>);
    static_assert(std::same_as<Tcp::IcmpPolicy, aloe::tcp::IcmpErrors>);
    static_assert(std::same_as<Tcp, aloe::tcp::Stack<Ip, aloe::tcp::NewReno>>);
    static_assert(std::same_as<Tcp::ConnectionType, aloe::tcp::Connection<Ip, aloe::tcp::NewReno>>);
    static_assert(std::same_as<Tcp::EventType, aloe::tcp::ConnectionEvent<Ip, aloe::tcp::NewReno>>);
    constexpr bool fail_fast = ALOE_EXPECTED_FAIL_FAST_ICMP != 0;
    EXPECT_EQ(Ip::collects_icmp_errors, fail_fast);
    EXPECT_EQ(Tcp::handles_icmp_errors, fail_fast);
    EXPECT_EQ(Runtime::handles_icmp_errors, fail_fast);
    EXPECT_EQ((std::same_as<Tcp::IcmpPolicy, aloe::tcp::FailFastIcmpErrors>), fail_fast);
    EXPECT_EQ((std::same_as<Tcp::IcmpPolicy, aloe::tcp::IgnoreIcmpErrors>), !fail_fast);
}

TEST_F(RuntimeIcmp, TheBuildChoiceControlsAMatchingReportForAnOutstandingSyn) {
    using DefaultStack = aloe::runtime::TcpStack<aloe::fabric::Port, aloe::tcp::NewReno, aloe::net::StaticNeighbours>;
    aloe::runtime::Shard<aloe::fabric::Port, DefaultStack> shard{
        {}, port_, 1, start, ip_, aloe::tcp::TcpConfig{}, table_};
    auto& tcp         = shard.stack().tcp();
    const auto opened = tcp.connect({.address = harness_ip, .port = aloe::testing::tcp_peer_port}, start);
    ASSERT_TRUE(opened);
    std::ignore    = shard.step(start);
    const auto syn = receive();
    ASSERT_FALSE(syn.empty());
    inject(report(syn, 1));
    ASSERT_TRUE(shard.step(start + 1ms));

    constexpr bool fail_fast = ALOE_EXPECTED_FAIL_FAST_ICMP != 0;
    EXPECT_EQ(shard.stack().ip().errors().size(), fail_fast ? 1U : 0U);
    EXPECT_EQ((*opened)->state(), fail_fast ? aloe::tcp::State::Closed : aloe::tcp::State::SynSent);
    EXPECT_EQ((*opened)->icmp_error().has_value(), fail_fast);
    (*opened)->release();
}

TEST_F(RuntimeIcmp, LocalErrorWinsOnTheConnectDeadlineStep) {
    connect();
    inject(report(receive(), 1));
    EXPECT_TRUE(owner_.step(deadline));
    EXPECT_EQ(outcome_.connect_error, Error::Unreachable);
    EXPECT_EQ(owner_.context().counters().timers_fired, 0U);
    EXPECT_EQ(owner_.stack().tcp().slots_in_use(), 0U);
    EXPECT_TRUE(receive().empty());
}

TEST_F(RuntimeIcmp, IgnoreOmitsReportCollectionAndForwardingButKeepsEchoAndTcp) {
    using SilentStack = aloe::runtime::
        TcpStack<aloe::fabric::Port, aloe::tcp::NewReno, aloe::net::StaticNeighbours, aloe::tcp::IgnoreIcmpErrors>;
    using SilentShard = aloe::runtime::Shard<aloe::fabric::Port, SilentStack>;
    static_assert(!SilentStack::Ip::collects_icmp_errors);
    static_assert(sizeof(SilentStack::Ip) < sizeof(Stack::Ip));
    static_assert(sizeof(SilentStack) < sizeof(Stack));
    SilentShard shard{{}, port_, 1, start, ip_, aloe::tcp::TcpConfig{}, table_};
    shard.context().set_siblings(std::array{&source_.context()});
    EXPECT_EQ(Inbox::post(shard.context(), {}), Inbox::Result::Closed);
    auto& tcp         = shard.stack().tcp();
    const auto opened = tcp.connect({.address = harness_ip, .port = aloe::testing::tcp_peer_port}, start);
    ASSERT_TRUE(opened);
    std::ignore    = shard.step(start);
    const auto syn = receive();
    ASSERT_FALSE(syn.empty());
    const auto error = report(syn, 1);
    inject(error);
    EXPECT_TRUE(shard.step(start + 1ms));
    EXPECT_TRUE(shard.stack().ip().errors().empty());
    EXPECT_EQ(shard.stack().ip().counters().icmp_errors, 0U);
    EXPECT_EQ(tcp.counters().icmp_errors, 0U);
    EXPECT_EQ((*opened)->state(), aloe::tcp::State::SynSent);
    EXPECT_TRUE(receive().empty());

    const auto router = aloe::frames::parse_frame(error)->ipv4->source;
    inject(aloe::frames::icmp_echo_frame(
        {.destination_mac = stack_mac, .source_mac = harness_mac, .source = router, .destination = stack_ip},
        aloe::frames::pattern(8)));
    EXPECT_TRUE(shard.step(start + 2ms));
    const auto reply = aloe::frames::parse_frame(receive());
    ASSERT_TRUE(reply && reply->icmp);
    EXPECT_EQ(reply->icmp->type, aloe::wire::IcmpType::EchoReply);
    (*opened)->release();
    shard.context().request_stop();
    EXPECT_TRUE(shard.context().try_finish());
}

TEST_F(RuntimeIcmp, ForwardedErrorWinsOnTheConnectDeadlineStep) {
    connect();
    inject(report(receive(), 0));
    EXPECT_TRUE(source_.step(start + 1ms));
    EXPECT_EQ(source_.stack().icmp_forwards().forwarded, 1U);
    EXPECT_EQ(source_.stack().tcp().counters().icmp_errors, 0U);
    EXPECT_FALSE(outcome_.connect_error);
    EXPECT_TRUE(owner_.step(deadline));
    EXPECT_EQ(outcome_.connect_error, Error::Unreachable);
    EXPECT_EQ(owner_.context().counters().timers_fired, 0U);
    EXPECT_EQ(owner_.stack().tcp().slots_in_use(), 0U);
    EXPECT_TRUE(receive().empty());
}

TEST_F(RuntimeIcmp, TheConnectDeadlineWinsWhenTheErrorWaitsForAnotherStep) {
    connect();
    for (std::size_t index = 0; index < Inbox::batch_size; ++index) {
        ASSERT_EQ(Inbox::post(owner_.context(), {}), Inbox::Result::Accepted);
    }
    inject(report(receive(), 0));
    EXPECT_TRUE(source_.step(start + 1ms));
    EXPECT_TRUE(owner_.step(deadline));
    EXPECT_EQ(owner_.stack().tcp().counters().icmp_errors, Inbox::batch_size);
    EXPECT_EQ(owner_.context().counters().tasks_stopped, 0U);
    EXPECT_EQ(owner_.stack().tcp().slots_in_use(), 0U);
    EXPECT_TRUE(owner_.step(deadline + 1ms));
    EXPECT_EQ(owner_.stack().tcp().counters().icmp_no_connection, Inbox::batch_size + 1);
    EXPECT_EQ(outcome_.connect_error, Error::DeadlineExceeded);
}

TEST_F(RuntimeIcmp, ForwardedErrorCompletesAPendingReadOnTheOwner) {
    aloe::frames::TcpPeer remote{aloe::testing::peer_spec(), aloe::wire::TcpSequence{1000}};
    const Frame segment = data(remote);
    ASSERT_FALSE(segment.empty());
    inject(report(segment, 0));
    EXPECT_TRUE(source_.step(start + 2ms));
    EXPECT_FALSE(outcome_.read_error);
    EXPECT_TRUE(owner_.step(start + 3ms));
    EXPECT_EQ(outcome_.read_error, Error::Unreachable);
    EXPECT_EQ(owner_.stack().tcp().slots_in_use(), 0U);
    EXPECT_EQ(owner_.stack().tcp().counters().icmp_ends, 1U);
}

TEST_F(RuntimeIcmp, LocalReceiveAcknowledgesDataBeforeTheForwardedError) {
    aloe::frames::TcpPeer remote{aloe::testing::peer_spec(), aloe::wire::TcpSequence{1000}};
    const Frame segment = data(remote);
    ASSERT_FALSE(segment.empty());
    inject(report(segment, 0));
    EXPECT_TRUE(source_.step(start + 2ms));
    inject(remote.ack(aloe::frames::parse_frame(segment).value()));
    EXPECT_TRUE(owner_.step(start + 3ms));
    EXPECT_EQ(owner_.stack().tcp().counters().icmp_not_outstanding, 1U);
    EXPECT_EQ(owner_.stack().tcp().slots_in_use(), 1U);
    EXPECT_FALSE(outcome_.read_error);
}

TEST_F(RuntimeIcmp, TheSourceLimitsEveryRollingSecondAndCountsFullAndClosedSeparately) {
    connect();
    const Frame error = report(receive(), 0);
    const auto burst  = [&](const int count, const TimePoint stamp) {
        for (int index = 0; index < count; ++index) {
            inject(error);
        }
        EXPECT_TRUE(source_.step(stamp));
    };
    const auto& counts = source_.stack().icmp_forwards();
    burst(32, start + 1ms);
    burst(32, start + 900ms);
    burst(1, start + 1s);
    EXPECT_EQ(counts.forwarded, 64U);
    EXPECT_EQ(counts.limited, 1U);
    burst(33, start + 1001ms);
    EXPECT_EQ(counts.full, 32U) << "only the first 32 attempts have aged out";
    EXPECT_EQ(counts.limited, 2U);
    EXPECT_TRUE(owner_.step(deadline));
    EXPECT_EQ(outcome_.connect_error, Error::Unreachable);
    owner_.context().request_stop();
    EXPECT_FALSE(owner_.context().try_finish());
    for (int tick = 1; tick <= 3; ++tick) {
        EXPECT_TRUE(owner_.step(deadline + tick * 1ms));
    }
    EXPECT_TRUE(owner_.context().try_finish());
    EXPECT_EQ(owner_.stack().tcp().counters().icmp_errors, 64U);
    burst(1, start + 2s);
    EXPECT_EQ(counts.closed, 1U);
}

TEST_F(RuntimeIcmp, ConcurrentSourcesShareOneDestinationBoundAndShutdownDrainsEveryAcceptedPost) {
    std::atomic<unsigned> accepted{0};
    std::atomic<unsigned> full{0};
    std::latch start_producers{4};
    std::array<std::jthread, 4> producers;
    for (auto& producer : producers) {
        producer = std::jthread{[&] {
            start_producers.arrive_and_wait();
            for (unsigned attempt = 0; attempt < 32; ++attempt) {
                const auto result = Inbox::post(owner_.context(), {});
                if (result == Inbox::Result::Accepted) {
                    ++accepted;
                } else if (result == Inbox::Result::Full) {
                    ++full;
                }
            }
        }};
    }
    for (auto& producer : producers) {
        producer.join();
    }
    EXPECT_EQ(accepted.load(), 64U);
    EXPECT_EQ(full.load(), 64U);
    owner_.context().request_stop();
    for (int tick = 1; tick <= 4; ++tick) {
        EXPECT_FALSE(owner_.context().try_finish());
        EXPECT_TRUE(owner_.step(start + tick * 1ms));
        EXPECT_EQ(owner_.stack().tcp().counters().icmp_errors, static_cast<unsigned>(tick) * Inbox::batch_size);
    }
    EXPECT_TRUE(owner_.context().try_finish());
    EXPECT_EQ(Inbox::post(owner_.context(), {}), Inbox::Result::Closed);
}

TEST_F(RuntimeIcmp, APassiveOpenGetsItsReportWithIncompleteRssReadback) {
    // The fabric still steers frames normally. Hide only the readback from the stacks.
    for (const bool missing_key : {false, true}) {
        SCOPED_TRACE(missing_key);
        using Device       = aloe::testing::TcpTestDevice;
        using WrappedStack = aloe::runtime::
            TcpStack<Device, aloe::tcp::NewReno, aloe::net::StaticNeighbours, aloe::tcp::FailFastIcmpErrors>;
        using WrappedShard = aloe::runtime::Shard<Device, WrappedStack>;
        Device device{port_};
        device.steering_override = port_.steering();
        if (missing_key) {
            device.steering_override->key_length = 0;
        } else {
            device.steering_override->table.clear();
        }
        WrappedShard source{{}, device, 0, start, ip_, aloe::tcp::TcpConfig{}, table_};
        WrappedShard owner{{}, device, 1, start, ip_, aloe::tcp::TcpConfig{}, table_};
        source.context().set_siblings(std::array{&owner.context()});
        owner.context().set_siblings(std::array{&source.context()});
        ASSERT_TRUE(owner.stack().tcp().listen(7));

        auto spec             = aloe::testing::peer_spec();
        spec.destination_port = 7;
        while (aloe::device::queue_for(port_.steering(),
                                       {.source           = harness_ip,
                                        .destination      = stack_ip,
                                        .source_port      = spec.source_port,
                                        .destination_port = 7,
                                        .protocol         = aloe::wire::Ipv4Protocol::Tcp}) != 1) {
            ASSERT_LT(spec.source_port, 40100U);
            ++spec.source_port;
        }
        aloe::frames::TcpPeer remote{spec, aloe::wire::TcpSequence{1000}};
        inject(remote.syn());
        ASSERT_TRUE(owner.step(start + 1ms));
        const auto syn_ack = receive();
        ASSERT_FALSE(syn_ack.empty());
        ASSERT_EQ(owner.stack().tcp().slots_in_use(), 1U);

        inject(report(syn_ack, 0));
        ASSERT_TRUE(source.step(start + 2ms));
        std::ignore = owner.step(start + 3ms);
        EXPECT_EQ(owner.stack().tcp().counters().icmp_ends, 1U);
        EXPECT_EQ(owner.stack().tcp().slots_in_use(), 0U);
        EXPECT_EQ(source.stack().icmp_forwards().forwarded, 1U);
        EXPECT_EQ(owner.stack().icmp_forwards().forwarded, 0U);
    }
}

TEST_F(RuntimeIcmp, AnUnknownOwnerSpendsOneForwardPerSibling) {
    aloe::runtime::detail::IcmpForwarder forwarder;
    const std::array targets{&source_.context(), &owner_.context()};
    for (int report_index = 0; report_index < 33; ++report_index) {
        forwarder.forward(targets, std::nullopt, {}, start);
    }
    EXPECT_EQ(forwarder.counts().forwarded, 64U);
    EXPECT_EQ(forwarder.counts().limited, 2U);
    EXPECT_EQ(forwarder.counts().full, 0U);
    EXPECT_EQ(forwarder.counts().missing, 0U);
}

TEST_F(RuntimeIcmp, AnUnknownOwnerSearchResumesAtTheFirstSkippedSibling) {
    aloe::runtime::detail::IcmpForwarder forwarder;
    // A closed inbox still costs one attempt. Leave the two live siblings on either side of the limit.
    std::deque<Context> closed;
    std::vector<Context*> targets;
    for (std::uint16_t index = 2; index < 65; ++index) {
        targets.push_back(&closed.emplace_back(aloe::runtime::ShardContextConfig{.index = index}, start));
    }
    targets.push_back(&source_.context());
    targets.push_back(&owner_.context());

    forwarder.forward(targets, std::nullopt, {}, start);
    EXPECT_EQ(forwarder.counts().closed, 63U);
    EXPECT_EQ(forwarder.counts().forwarded, 1U);
    EXPECT_EQ(forwarder.counts().limited, 1U);
    EXPECT_TRUE(source_.step(start));
    EXPECT_FALSE(owner_.step(start));

    forwarder.forward(targets, std::nullopt, {}, start + 500ms);
    EXPECT_EQ(forwarder.counts().limited, 66U);
    forwarder.forward(targets, std::nullopt, {}, start + 1s);
    EXPECT_TRUE(owner_.step(start + 1s));
    EXPECT_FALSE(source_.step(start + 1s));
    EXPECT_EQ(forwarder.counts().closed, 126U) << "the search wrapped to the beginning";
    EXPECT_EQ(forwarder.counts().forwarded, 2U);
    EXPECT_EQ(forwarder.counts().limited, 67U);
}
