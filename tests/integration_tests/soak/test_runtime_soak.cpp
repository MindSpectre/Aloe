#include <algorithm>
#include <aloe/core>
#include <aloe/device>
#include <aloe/fabric>
#include <aloe/net>
#include <aloe/runtime>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <span>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <logging_environment.hpp>
#include <net_fixture.hpp>
#include <soak.hpp>

namespace aloe::testing {
    namespace {

        using namespace std::chrono_literals;
        using Stack   = runtime::TcpStack<fabric::Port, tcp::NewReno, net::StaticNeighbours>;
        using Runtime = runtime::Runtime<fabric::Port, Stack>;

        const auto* const logging                = ::testing::AddGlobalTestEnvironment(new LoggingEnvironment{});
        constexpr std::uint16_t queues           = 2;
        constexpr std::size_t clients            = 8;
        constexpr std::size_t persistent_clients = 2;
        constexpr unsigned short_rounds          = 32;
        constexpr unsigned short_exchanges       = 2 * short_rounds;

        struct Traffic {
            std::atomic<bool> stopping{false};
            std::atomic<unsigned> listening{0};
            std::atomic<unsigned> finished{0};
            std::atomic<std::uint64_t> opened{0};
            std::atomic<std::uint64_t> accepted{0};
            std::atomic<std::uint64_t> served{0};
            std::array<std::atomic<std::uint64_t>, clients> exchanges{};
            // Each server shard owns one counter. Read them only after join.
            std::array<std::uint64_t, queues> bytes{};
            std::uint64_t closed = 0;

            runtime::task<void> echo(Stack::StreamType stream, const std::uint16_t shard) {
                auto reply = [&](auto& connection, std::span<const std::byte> input) noexcept -> std::size_t {
                    if (!try_echo(connection, input)) {
                        return 0;
                    }
                    bytes[shard] += input.size();
                    return input.size();
                };
                const auto result =
                    co_await stream.receive_each(runtime::RetryWhenWritable{sizeof(EchoMessage)}, reply);
                EXPECT_TRUE(result);
                const auto end = co_await stream.close();
                EXPECT_TRUE(end);
                stream.release();
                ++served;
            }

            runtime::task<void> listen(Stack::StreamsType& streams,
                                       runtime::Scheduler scheduler,
                                       const std::uint16_t shard,
                                       const device::RssDescription& steering) {
                ++listening;
                for (;;) {
                    auto stream = co_await streams.accept(7);
                    if (!stream) {
                        EXPECT_TRUE(stopping.load());
                        co_return;
                    }
                    const auto expected = device::queue_for(steering,
                                                            {.source           = harness_ip,
                                                             .destination      = stack_ip,
                                                             .source_port      = stream->remote().port,
                                                             .destination_port = 7,
                                                             .protocol         = wire::Ipv4Protocol::Tcp});
                    EXPECT_EQ(shard, expected);
                    ++accepted;
                    scheduler.spawn(echo(std::move(*stream), shard));
                }
            }

            runtime::task<void>
            client(Stack::StreamsType& streams, runtime::Scheduler scheduler, const std::size_t id, const bool timed) {
                std::uint64_t sequence = 0;
                const auto running     = [&] { return timed ? !stopping.load() : sequence < short_exchanges; };
                while (running()) {
                    auto stream = co_await streams.connect({.address = stack_ip, .port = 7});
                    if (!stream) {
                        ADD_FAILURE() << "connect failed for client " << id;
                        co_return;
                    }
                    ++opened;
                    // Two connections stay open while the other six repeatedly close and reconnect.
                    const unsigned rounds = timed ? 512 : short_rounds;
                    for (unsigned round = 0; running() && (id < persistent_clients || round < rounds); ++round) {
                        if (sequence % 64 == 0) {
                            stream->set_deadline(scheduler.now() + 15s);
                        }
                        const auto message = echo_message(id, sequence);
                        const auto payload = std::as_bytes(std::span{message});
                        if (!co_await stream->send(payload)) {
                            ADD_FAILURE() << "send failed for client " << id << " sequence " << sequence;
                            co_return;
                        }
                        std::size_t offset = 0;
                        while (offset < payload.size()) {
                            const auto read = co_await stream->read();
                            if (!read || read->empty()) {
                                ADD_FAILURE() << "short reply to client " << id << " sequence " << sequence;
                                co_return;
                            }
                            for (const auto chunk : *read) {
                                if (chunk.size() > payload.size() - offset ||
                                    !std::ranges::equal(chunk, payload.subspan(offset, chunk.size()))) {
                                    ADD_FAILURE() << "bad reply to client " << id << " sequence " << sequence
                                                  << " offset " << offset;
                                    co_return;
                                }
                                offset += chunk.size();
                            }
                            stream->consume(read->size_bytes());
                        }
                        if (sequence % 64 == 47) {
                            stream->clear_deadline();
                        }
                        exchanges[id] = ++sequence;
                    }
                    stream->clear_deadline();
                    const auto end = co_await stream->close();
                    EXPECT_TRUE(end);
                    stream->release();
                    ++closed;
                }
                ++finished;
            }
        };

        void check_shards(Runtime& runtime, const fabric::Port& port) {
            for (std::uint16_t i = 0; i < runtime.shard_count(); ++i) {
                SCOPED_TRACE(i);
                auto& shard = runtime.shard(i);
                expect_drained(shard.stack().tcp(), port, i);
                EXPECT_EQ(shard.stack().tcp().counters().dropped_no_slot, 0U);
                EXPECT_EQ(shard.context().timers().pending(), 0U);
                EXPECT_EQ(shard.context().counters().tasks_failed, 0U);
            }
        }

        TEST(RuntimeSoak, ShardedEcho) {
            const auto duration = soak_duration();
            Traffic traffic;
            fabric::Fabric fabric;
            auto& server_port = fabric.add_port({.mac = stack_mac, .queues = queues, .pool_size = 2048});
            auto& client_port = fabric.add_port({.mac = harness_mac, .pool_size = 2048});
            const runtime::RuntimeConfig config{
                .shard = {.idle = runtime::IdlePolicy::Yield, .yield_after = 10}
            };
            const tcp::TcpConfig tcp_config{.connections = 256, .time_wait = 250ms};
            Runtime server{
                config,
                server_port,
                net::Ipv4Config{.address = stack_ip, .prefix = 24},
                tcp_config,
                net::StaticNeighboursConfig{.entries = {{.address = harness_ip, .mac = harness_mac}}}
            };
            Runtime client{
                config,
                client_port,
                net::Ipv4Config{.address = harness_ip, .prefix = 24},
                tcp_config,
                net::StaticNeighboursConfig{.entries = {{.address = stack_ip, .mac = stack_mac}}}
            };
            server.start();
            client.start();
            for (std::uint16_t i = 0; i < queues; ++i) {
                server.spawn(
                    i,
                    traffic.listen(server.shard(i).stack().streams(), server.scheduler(i), i, server_port.steering()));
            }
            const auto ready = std::chrono::steady_clock::now() + 10s;
            while (traffic.listening < queues) {
                ASSERT_LT(std::chrono::steady_clock::now(), ready) << "waiting for listeners";
                std::this_thread::sleep_for(1ms);
            }
            for (std::size_t id = 0; id < clients; ++id) {
                client.spawn(0,
                             traffic.client(client.shard(0).stack().streams(), client.scheduler(0), id, duration > 0s));
            }

            const auto advance = [&] {
                fabric.advance(core::Clock::now());
                std::this_thread::sleep_for(1ms);
            };
            SoakTimer timer{duration};
            std::array<std::uint64_t, clients> previous{};
            while (timer.running()) {
                advance();
                ASSERT_FALSE(HasFailure());
                if (timer.report_due()) {
                    for (std::size_t id = 0; id < clients; ++id) {
                        const auto count = traffic.exchanges[id].load();
                        ASSERT_GT(count, previous[id]) << "no progress on client " << id;
                        previous[id] = count;
                    }
                    std::cout << "connections=" << traffic.opened << " slowest client=" << std::ranges::min(previous)
                              << " echoes" << std::endl;
                }
            }
            if (duration > 0s) {
                traffic.stopping = true;
            }
            const auto limit = std::chrono::steady_clock::now() + 20s;
            while (traffic.finished < clients || traffic.served != traffic.opened) {
                ASSERT_FALSE(HasFailure());
                ASSERT_LT(std::chrono::steady_clock::now(), limit) << "waiting for clients and servers to close";
                advance();
            }
            // Allow the final ACKs, TIME-WAIT and the last fabric loans to drain before stopping the shards.
            const auto settled = std::chrono::steady_clock::now() + tcp_config.time_wait + 100ms;
            while (std::chrono::steady_clock::now() < settled) {
                advance();
            }
            traffic.stopping = true;
            client.stop();
            server.stop();
            client.join();
            server.join();

            if (duration == 0s) {
                EXPECT_EQ(traffic.opened.load(), persistent_clients + (clients - persistent_clients) * 2);
            }
            EXPECT_EQ(traffic.opened.load(), traffic.accepted.load());
            EXPECT_EQ(traffic.opened.load(), traffic.served.load());
            EXPECT_EQ(traffic.opened.load(), traffic.closed);
            std::uint64_t total = 0;
            for (const auto& count : traffic.exchanges) {
                EXPECT_GT(count.load(), 0U);
                if (duration == 0s) {
                    EXPECT_EQ(count.load(), short_exchanges);
                }
                total += count.load();
            }
            EXPECT_GT(traffic.bytes[0], 0U);
            EXPECT_GT(traffic.bytes[1], 0U);
            EXPECT_EQ(traffic.bytes[0] + traffic.bytes[1], total * sizeof(EchoMessage));
            check_shards(server, server_port);
            check_shards(client, client_port);
        }

    }  // namespace
}  // namespace aloe::testing
