#include <algorithm>
#include <aloe/core>
#include <aloe/fabric>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <net_fixture.hpp>
#include <soak.hpp>

namespace aloe::testing {
    namespace {

        using namespace std::chrono_literals;
        using Bytes      = std::span<const std::byte>;
        using Ip         = net::Ipv4<fabric::Port, net::StaticNeighbours>;
        using Tcp        = tcp::Stack<Ip, tcp::NewReno>;
        using Connection = Tcp::ConnectionType;
        using fabric::EmulatedOffloads;

        constexpr std::array<std::size_t, 4> batch_sizes{1, 8, 16, 32};
        // Include the MSS with timestamps and one byte to either side of it.
        constexpr std::array<std::size_t, 9> lengths{1, 64, 1447, 1448, 1449, 8192, 16384, 65539, 131071};

        struct Peer {
            Peer(fabric::Port& device,
                 const wire::Ipv4Address local,
                 const wire::Ipv4Address remote,
                 const wire::MacAddress mac,
                 const tcp::TcpConfig& config)
                : port(device),
                  ip(queue, {.address = local, .prefix = 24}, {.entries = {{.address = remote, .mac = mac}}}),
                  stack{ip, wheel, config} {
            }

            fabric::Port& port;
            loop::ShardQueueCounters counters{};
            loop::ShardQueue<fabric::Port> queue{port, 0, 64, counters};
            Ip ip;
            loop::TimerWheel wheel{1ms, core::TimePoint{}};
            Tcp stack;
            std::array<fabric::Packet, 64> burst{};

            template <typename... Handler>
            void receive(const core::TimePoint now, Handler&&... handler) {
                const auto count = queue.receive(burst);
                ip.process(std::span{burst}.first(count), now);
                stack.process(ip.received(wire::Ipv4Protocol::Tcp), now, std::forward<Handler>(handler)...);
                stack.process_errors(ip.errors(), now);
                std::ignore = wheel.advance(now);
            }

            void flush(const core::TimePoint now) {
                stack.flush(now);
                std::ignore = queue.flush();
            }

            void check_drained(const bool check_pool) {
                expect_drained(stack, port, 0);
                EXPECT_EQ(wheel.pending(), 0U);
                EXPECT_EQ(queue.pending(), 0U);
                if (check_pool) {
                    // Keep every packet until we have acquired the entire pool.
                    std::vector<fabric::Packet> packets;
                    packets.reserve(port.config().pool_size);
                    while (packets.size() < port.config().pool_size) {
                        auto packet = port.allocate(0);
                        ASSERT_TRUE(packet) << "only " << packets.size() << " packets free";
                        packets.push_back(std::move(*packet));
                    }
                }
            }
        };

        struct Flow {
            Connection* client = nullptr;
            Connection* server = nullptr;
            Bytes payload{};
            std::size_t sent     = 0;
            std::size_t echoed   = 0;
            std::size_t received = 0;

            void serve() {
                while (!server->unread().empty()) {
                    const Bytes bytes = server->unread().front();
                    ASSERT_FALSE(bytes.empty());
                    ASSERT_LE(echoed + bytes.size(), sent);
                    ASSERT_TRUE(std::ranges::equal(bytes, payload.subspan(echoed, bytes.size())));
                    // Keep the suffix queued when the reply stalls. Consuming it early
                    // removes the backpressure that closes both receive windows.
                    const auto count = server->try_send(bytes);
                    if (count == 0) {
                        return;
                    }
                    server->consume(count);
                    echoed += count;
                }
            }

            void exchange(const bool read) {
                while (read && !client->unread().empty()) {
                    const Bytes bytes = client->unread().front();
                    ASSERT_FALSE(bytes.empty());
                    ASSERT_LE(received + bytes.size(), echoed);
                    ASSERT_TRUE(std::ranges::equal(bytes, payload.subspan(received, bytes.size())));
                    received += bytes.size();
                    client->consume(bytes.size());
                }
                while (sent < payload.size()) {
                    const auto count = client->try_send(payload.subspan(sent));
                    if (count == 0) {
                        return;
                    }
                    sent += count;
                }
            }
        };

        class EchoPair {
        public:
            EchoPair(const EmulatedOffloads mode, const tcp::TcpConfig& config)
                : server_{add_port(stack_mac, mode), stack_ip, harness_ip, harness_mac, config},
                  client_{add_port(harness_mac, mode), harness_ip, stack_ip, stack_mac, config} {
            }

            void listen() {
                ASSERT_TRUE(server_.stack.listen(7));
            }

            void direct(const std::chrono::seconds duration) {
                Flow flow{};
                ASSERT_NO_FATAL_FAILURE(open(std::span{&flow, 1}));
                SoakTimer timer{duration};
                std::uint64_t exchanges = 0;
                do {
                    for (int i = 0; i < 256; ++i) {
                        ASSERT_NO_FATAL_FAILURE(round_trip(flow, exchanges));
                        ++exchanges;
                    }
                    if (timer.report_due()) {
                        std::cout << "verified " << exchanges << " direct echoes" << std::endl;
                    }
                } while (timer.running());
                close(std::span{&flow, 1}, true);
                EXPECT_EQ(receive_limit_drops(), 0U);
            }

            [[nodiscard]] std::uint64_t receive_limit_drops() const noexcept {
                return server_.stack.counters().dropped_no_slot + client_.stack.counters().dropped_no_slot;
            }

            void expect_window_probe() const {
                EXPECT_GT(server_.stack.counters().zero_window_probes + client_.stack.counters().zero_window_probes,
                          0U);
            }

            void batch(const std::uint64_t number, const std::uint64_t seed, const Bytes pattern, const bool audit) {
                SCOPED_TRACE(::testing::Message() << "seed=" << seed << " batch=" << number);
                const auto mix = seed + number * 0x9e3779b97f4a7c15ULL;
                std::array<Flow, batch_sizes.back()> storage{};
                auto flows = std::span{storage}.first(batch_sizes[number % batch_sizes.size()]);
                ASSERT_NO_FATAL_FAILURE(open(flows));
                for (std::size_t i = 0; i < flows.size(); ++i) {
                    const auto offset = (mix + i * 63127) % 800000;
                    flows[i].payload  = pattern.subspan(offset, lengths[(number + i) % lengths.size()]);
                }

                // Reseed after the handshake so a batch can be replayed in isolation.
                const bool impaired = number % 5 != 0;
                const auto drops    = receive_limit_drops();
                if (impaired) {
                    server_.port.set_impairment(
                        {.loss = .01, .duplicate = .003, .reorder = .05, .delay = 3ms, .jitter = 1ms, .seed = mix});
                    client_.port.set_impairment(
                        {.loss = .02, .duplicate = .005, .reorder = .1, .delay = 3ms, .jitter = 1ms, .seed = mix + 1});
                }
                ASSERT_NO_FATAL_FAILURE(transfer(flows, number));
                close(flows, audit);
                // With reordering and slow readers a full receive queue can refuse a segment until retransmission.
                // The counters span batches, so check only new refusals on an unimpaired link.
                if (!impaired) {
                    EXPECT_EQ(receive_limit_drops(), drops);
                }
            }

        private:
            fabric::Fabric fabric_;
            Peer server_;
            Peer client_;
            core::TimePoint now_{};

            fabric::Port& add_port(const wire::MacAddress mac, const EmulatedOffloads mode) {
                return fabric_.add_port({.mac = mac, .pool_size = 2048, .queue_depth = 2048, .offloads = mode});
            }

            void advance(const core::Duration step = 1ms) {
                now_ += step;
                fabric_.advance(now_);
            }

            void open(const std::span<Flow> flows) {
                for (auto& flow : flows) {
                    auto opened = client_.stack.connect({.address = stack_ip, .port = 7}, now_);
                    ASSERT_TRUE(opened);
                    flow.client = *opened;
                }
                client_.flush(now_);
                std::size_t accepted  = 0;
                std::size_t connected = 0;
                const auto limit      = now_ + 30ms;
                while (now_ < limit && (accepted < flows.size() || connected < flows.size())) {
                    advance();
                    server_.receive(now_);
                    while (auto event = server_.stack.poll_event()) {
                        ASSERT_FALSE(event->events.terminal());
                        if (event->events.accepted()) {
                            const auto it = std::ranges::find_if(flows, [&](const Flow& flow) {
                                return flow.client->local() == event->connection->remote();
                            });
                            ASSERT_NE(it, flows.end());
                            ASSERT_EQ(it->server, nullptr);
                            it->server = event->connection;
                            ++accepted;
                        }
                    }
                    server_.flush(now_);
                    client_.receive(now_);
                    while (auto event = client_.stack.poll_event()) {
                        ASSERT_FALSE(event->events.terminal());
                        connected += event->events.connected();
                    }
                    client_.flush(now_);
                }
                ASSERT_EQ(accepted, flows.size());
                ASSERT_EQ(connected, flows.size());
                ASSERT_EQ(client_.stack.slots_in_use(), flows.size());
                ASSERT_EQ(server_.stack.slots_in_use(), flows.size());
            }

            static void drain_events(Peer& peer, const bool direct) {
                while (auto event = peer.stack.poll_event()) {
                    ASSERT_FALSE(event->events.terminal());
                    ASSERT_FALSE(event->events.peer_closed());
                    if (direct) {
                        ASSERT_FALSE(event->events.readable());
                    }
                }
            }

            void round_trip(const Flow& flow, const std::uint64_t sequence) {
                const auto message = echo_message(0, sequence);
                const auto payload = std::as_bytes(std::span{message});
                ASSERT_EQ(flow.client->try_send(payload), payload.size());
                client_.flush(now_);
                advance();
                unsigned replies = 0;
                server_.receive(now_, [&](Connection& stream, const Bytes bytes) noexcept {
                    EXPECT_EQ(&stream, flow.server);
                    EXPECT_TRUE(std::ranges::equal(bytes, payload));
                    EXPECT_TRUE(try_echo(stream, bytes));
                    ++replies;
                    return bytes.size();
                });
                ASSERT_EQ(replies, 1U);
                ASSERT_NO_FATAL_FAILURE(drain_events(server_, true));
                server_.flush(now_);
                advance();
                client_.receive(now_, [&](Connection& stream, const Bytes bytes) noexcept {
                    EXPECT_EQ(&stream, flow.client);
                    EXPECT_TRUE(std::ranges::equal(bytes, payload));
                    ++replies;
                    return bytes.size();
                });
                ASSERT_EQ(replies, 2U);
                ASSERT_NO_FATAL_FAILURE(drain_events(client_, true));
                client_.flush(now_);
                ASSERT_FALSE(::testing::Test::HasFailure()) << "exchange " << sequence;
            }

            void transfer(const std::span<Flow> flows, const std::uint64_t number) {
                const auto start = now_;
                while (now_ - start < 200s) {
                    const auto elapsed = now_ - start;
                    advance();
                    server_.receive(now_);
                    ASSERT_NO_FATAL_FAILURE(drain_events(server_, false));
                    for (std::size_t i = 0; i < flows.size(); ++i) {
                        if ((number + i) % 4 != 0 || elapsed >= 350ms) {
                            ASSERT_NO_FATAL_FAILURE(flows[i].serve()) << "server flow " << i;
                        }
                    }
                    server_.flush(now_);
                    client_.receive(now_);
                    ASSERT_NO_FATAL_FAILURE(drain_events(client_, false));
                    bool complete = true;
                    for (std::size_t i = 0; i < flows.size(); ++i) {
                        const bool read = (number + i) % 7 != 3 || elapsed >= 500ms;
                        ASSERT_NO_FATAL_FAILURE(flows[i].exchange(read)) << "client flow " << i;
                        complete &= flows[i].received == flows[i].payload.size();
                    }
                    client_.flush(now_);
                    if (complete) {
                        return;
                    }
                }
                for (std::size_t i = 0; i < flows.size(); ++i) {
                    const auto& flow = flows[i];
                    EXPECT_EQ(flow.received, flow.payload.size())
                        << "flow " << i << " sent=" << flow.sent << " echoed=" << flow.echoed;
                }
                FAIL() << "echo stalled after 200 seconds of fabric time";
            }

            void close(const std::span<Flow> flows, const bool check_pool) {
                client_.port.set_impairment({});
                server_.port.set_impairment({});
                for (auto& flow : flows) {
                    flow.client->shutdown_write();
                }
                client_.flush(now_);
                std::size_t closed = 0;
                const auto limit   = now_ + 20s;
                while (now_ < limit && closed < 2 * flows.size()) {
                    advance();
                    for (Peer* peer : {&server_, &client_}) {
                        peer->receive(now_);
                        while (auto event = peer->stack.poll_event()) {
                            auto& stream = *event->connection;
                            ASSERT_TRUE(stream.unread().empty());
                            if (peer == &server_ && stream.state() == tcp::State::CloseWait) {
                                stream.shutdown_write();
                            }
                            if (event->events.terminal()) {
                                ASSERT_TRUE(event->events.closed());
                                stream.release();
                                ++closed;
                            }
                        }
                        peer->flush(now_);
                    }
                }
                ASSERT_EQ(closed, 2 * flows.size());

                // Deliver late impaired packets, expire TIME-WAIT and reclaim the last loans.
                for (const auto step :
                     std::array<core::Duration, 3>{10ms, client_.stack.config().time_wait + 5ms, 1ms}) {
                    advance(step);
                    for (Peer* peer : {&server_, &client_}) {
                        peer->receive(now_);
                        ASSERT_FALSE(peer->stack.poll_event());
                        peer->flush(now_);
                    }
                }
                server_.check_drained(check_pool);
                client_.check_drained(check_pool);
                const auto opened = client_.stack.counters().connections_opened;
                EXPECT_EQ(server_.stack.counters().connections_accepted, opened);
                EXPECT_EQ(server_.stack.counters().connections_closed, opened);
                EXPECT_EQ(client_.stack.counters().connections_closed, opened);
            }
        };

        struct Replay {
            std::uint64_t batch;
            bool expect_receive_limit = false;
        };

        void churn(const EmulatedOffloads mode,
                   const std::uint64_t seed,
                   const std::optional<Replay> replay = std::nullopt) {
            tcp::TcpConfig config{.connections      = batch_sizes.back(),
                                  .receive_segments = 12,
                                  .receive_window   = 8 * 1448,
                                  .send_segments    = 12,
                                  .time_wait        = 2s,
                                  .delayed_ack      = 7ms};
            config.ephemeral_last = config.ephemeral_first + 127;
            EchoPair pair{mode, config};
            ASSERT_NO_FATAL_FAILURE(pair.listen());
            // Distinct bytes even for offsets a whole segment or a whole window apart.
            std::vector<std::byte> pattern(1 << 20);
            auto state = seed + 1;
            for (auto& value : pattern) {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                value  = static_cast<std::byte>(state & 255);
            }
            if (replay) {
                ASSERT_NO_FATAL_FAILURE(pair.batch(replay->batch, seed, pattern, true));
                if (replay->expect_receive_limit) {
                    EXPECT_GT(pair.receive_limit_drops(), 0U);
                } else {
                    pair.expect_window_probe();
                    EXPECT_EQ(pair.receive_limit_drops(), 0U);
                }
                return;
            }

            SoakTimer timer{soak_duration()};
            std::uint64_t count = 0;
            do {
                ASSERT_NO_FATAL_FAILURE(pair.batch(count, seed, pattern, count % 256 == 0));
                ASSERT_FALSE(::testing::Test::HasFailure());
                ++count;
                if (timer.report_due()) {
                    std::cout << "seed=" << seed << " next batch=" << count
                              << " receive limit drops=" << pair.receive_limit_drops() << std::endl;
                }
            } while (count < batch_sizes.size() || timer.running());
        }

        class WindowReopen : public ::testing::TestWithParam<EmulatedOffloads> {};
        INSTANTIATE_TEST_SUITE_P(Offloads,
                                 WindowReopen,
                                 ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                                 offloads_name);

        TEST_P(WindowReopen, BackpressuredEchoSeed73002) {
            churn(GetParam(), 73002, Replay{.batch = 8263138});
        }

        TEST_P(WindowReopen, BackpressuredEchoSeed73003) {
            churn(GetParam(), 73003, Replay{.batch = 1103974});
        }

        TEST(TcpSoak, RecoversAtReceiveLimit) {
            churn(EmulatedOffloads::None, 73002, Replay{.batch = 62186, .expect_receive_limit = true});
        }

        TEST(TcpSoak, RecoversAtReceiveLimitChecksums) {
            churn(EmulatedOffloads::Checksums, 73003, Replay{.batch = 67913, .expect_receive_limit = true});
        }

        TEST(TcpSoak, DirectEcho) {
            EchoPair pair{EmulatedOffloads::None, {.connections = batch_sizes.back()}};
            ASSERT_NO_FATAL_FAILURE(pair.listen());
            pair.direct(soak_duration());
        }

        TEST(TcpSoak, Churn) {
            churn(EmulatedOffloads::None, 73002);
        }

        TEST(TcpSoak, ChurnChecksums) {
            churn(EmulatedOffloads::Checksums, 73003);
        }

    }  // namespace
}  // namespace aloe::testing
