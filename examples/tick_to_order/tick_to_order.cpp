// The same four ticks through a brick, a queued reader and a persistent reader.
// These are correctness examples. The clock advances by hand.
#include <algorithm>
#include <aloe/fabric>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/runtime>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <print>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>

#include <demo_network.hpp>

namespace {
    constexpr std::size_t tick_size  = 64;
    constexpr std::size_t order_size = 128;
    using Bytes                      = std::span<const std::byte>;

    // A tick begins with its ID. The toy order repeats that ID in every byte.
    // Keep only the ID and framing position between calls, never the borrowed span.
    struct Trader {
        std::byte id{};
        std::size_t partial = 0;
        int orders          = 0;
        int retries         = 0;

        std::size_t consume(auto& connection, Bytes bytes) noexcept {
            const auto offered = bytes.size();
            while (!bytes.empty()) {
                if (partial == 0) {
                    id = bytes.front();
                }
                const auto take = std::min(tick_size - partial, bytes.size());
                if (partial + take == tick_size) {
                    const bool sent = connection.try_send(
                        order_size, [this](std::span<std::byte> out) noexcept { std::ranges::fill(out, id); });
                    if (!sent) {
                        // Leave the part completing this tick unread. The writer may have run.
                        ++retries;
                        break;
                    }
                    ++orders;
                    partial = 0;
                } else {
                    partial += take;
                }
                bytes = bytes.subspan(take);
            }
            return offered - bytes.size();
        }
    };

    // One outstanding order makes the fourth tick wait for the ACK of the third.
    constexpr aloe::tcp::TcpConfig capacity{.connections = 4, .send_segments = 1};

    class Brick {
        using Ip  = aloe::net::Ipv4<aloe::fabric::Port, aloe::net::StaticNeighbours>;
        using Tcp = aloe::tcp::Stack<Ip>;

    public:
        Brick(aloe::fabric::Port& port, Trader& trader)
            : trader_{trader},
              queue_{port, 0, 64, counters_} {
            if (!tcp_.connect(demo::peer, {})) {
                throw std::runtime_error{"connect failed"};
            }
        }

        void step(const aloe::core::TimePoint now) {
            std::array<aloe::fabric::Packet, 16> burst;
            const auto count = queue_.receive(burst);
            ip_.process(std::span{burst}.first(count), now);
            tcp_.process(ip_.received(aloe::wire::Ipv4Protocol::Tcp),
                         now,
                         [this](auto& connection, Bytes bytes) noexcept { return trader_.consume(connection, bytes); });
            tcp_.process_errors(ip_.errors(), now);
            std::ignore = wheel_.advance(now);

            // Direct delivery can leave a suffix. Handle it here just like reassembled data.
            while (const auto event = tcp_.poll_event()) {
                auto& connection = *event->connection;
                if (event->events.terminal()) {
                    closed_ = event->events.closed();
                    failed_ = !closed_;
                    connection.release();
                    continue;
                }
                while (!connection.unread().empty() && connection.writable_bytes() >= order_size) {
                    const auto chunk   = connection.unread().front();
                    const auto used    = trader_.consume(connection, chunk);
                    const bool blocked = used < chunk.size();
                    connection.consume(used);
                    if (blocked) {
                        break;
                    }
                }
                if (connection.peer_closed() && connection.unread().empty()) {
                    connection.shutdown_write();
                }
            }
            tcp_.flush(now);
            std::ignore = queue_.flush();
        }

        [[nodiscard]] bool done() const noexcept {
            return closed_;
        }
        [[nodiscard]] bool failed() const noexcept {
            return failed_;
        }

    private:
        Trader& trader_;
        aloe::loop::ShardQueueCounters counters_;
        aloe::loop::ShardQueue<aloe::fabric::Port> queue_;
        aloe::loop::TimerWheel wheel_{std::chrono::milliseconds{1}, {}};
        Ip ip_{queue_, {.address = demo::client.address}, {.entries = {demo::server}}};
        Tcp tcp_{ip_, wheel_, capacity};
        bool closed_ = false;
        bool failed_ = false;
    };

    enum class Mode { Brick, Queued, Persistent };

    aloe::runtime::task<void> trade(demo::Host& client, Trader& trader, const Mode mode) {
        auto stream = co_await client.streams().connect(demo::peer);
        if (!stream) {
            throw std::runtime_error{"connect failed"};
        }
        for (;;) {
            if (mode == Mode::Persistent) {
                auto last = co_await stream->receive_each([&trader](auto& connection, Bytes bytes) noexcept {
                    return aloe::runtime::ReceiveAction{.consumed = trader.consume(connection, bytes)};
                });
                if (!last) {
                    if (last.error() != aloe::stream::Error::PeerClosed) {
                        throw std::runtime_error{"receive failed"};
                    }
                    break;
                }
                // Full offers keep the handler armed. A short return brings us here.
            } else {
                auto ready = co_await stream->readable(1);
                if (!ready) {
                    if (ready.error() != aloe::stream::Error::PeerClosed) {
                        throw std::runtime_error{"read failed"};
                    }
                    break;
                }
                const auto bytes    = stream->unread().front();
                const auto used     = trader.consume(*stream, bytes);
                const bool complete = used == bytes.size();
                stream->consume(used);
                if (complete) {
                    continue;
                }
            }
            if (!(co_await stream->writable(order_size))) {
                throw std::runtime_error{"send credit unavailable"};
            }
            co_await client.scheduler().schedule();
        }
        if (!(co_await stream->close())) {
            throw std::runtime_error{"close failed"};
        }
    }

    aloe::runtime::task<void> feed(demo::Stack::StreamsType& streams) {
        auto stream = co_await streams.accept(demo::peer.port);
        if (!stream) {
            throw std::runtime_error{"accept failed"};
        }
        std::array<std::byte, 4 * tick_size> ticks{};
        for (std::size_t i = 0; i < ticks.size(); ++i) {
            ticks[i] = static_cast<std::byte>(1 + i / tick_size);
        }
        // Split tick 2 across separate TCP segments and send ticks 3 and 4 together.
        struct Write {
            Bytes data;
            std::size_t expected_orders;
        };
        constexpr std::size_t split = 7;
        const Bytes input{ticks};
        const std::array writes{
            Write{input.first(tick_size), 1},
            Write{input.subspan(tick_size, split), 0},
            Write{input.subspan(tick_size + split, tick_size - split), 1},
            Write{input.last(2 * tick_size), 2}
        };
        std::size_t verified = 0;
        for (const auto& [part, orders] : writes) {
            if (!(co_await stream->send(part))) {
                throw std::runtime_error{"feed send failed"};
            }
            if (orders == 0) {
                if (!(co_await stream->acked(stream->committed()))) {
                    throw std::runtime_error{"split tick was not acknowledged"};
                }
                continue;
            }
            const auto expected = orders * order_size;
            if (!(co_await stream->readable(expected))) {
                throw std::runtime_error{"missing order"};
            }
            for (const auto chunk : stream->unread()) {
                for (const auto byte : chunk) {
                    if (byte != static_cast<std::byte>(1 + verified / order_size)) {
                        throw std::runtime_error{"wrong order ID"};
                    }
                    ++verified;
                }
            }
            stream->consume(stream->unread().size_bytes());
        }
        if (verified != 4 * order_size || !(co_await stream->close())) {
            throw std::runtime_error{"incomplete exchange"};
        }
    }

    bool run(const Mode mode, const std::string_view name) {
        demo::Network network;
        Trader trader;
        network.venue.spawn(feed(network.venue.streams()));
        if (mode == Mode::Brick) {
            Brick client{network.outbound, trader};
            if (!network.run(client)) {
                return false;
            }
        } else {
            demo::Host client{network.outbound, demo::client, demo::server, capacity};
            client.spawn(trade(client, trader, mode));
            if (!network.run(client)) {
                return false;
            }
        }
        std::println("{}  4 ticks, {} verified orders, {} retry", name, trader.orders, trader.retries);
        return trader.orders == 4 && trader.partial == 0;
    }
}  // namespace

int main() {
    return run(Mode::Brick, "brick") && run(Mode::Queued, "queued") && run(Mode::Persistent, "persistent")
               ? EXIT_SUCCESS
               : EXIT_FAILURE;
}
