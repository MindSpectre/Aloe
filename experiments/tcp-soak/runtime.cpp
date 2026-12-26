#include <algorithm>
#include <aloe/fabric>
#include <aloe/log>
#include <aloe/runtime>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <thread>
using namespace std::chrono_literals;
using namespace aloe;
using Time    = std::chrono::steady_clock;
using U       = std::uint64_t;
using Stack   = runtime::TcpStack<fabric::Port, tcp::NewReno, net::StaticNeighbours>;
using Runtime = runtime::Runtime<fabric::Port, Stack>;
constexpr wire::MacAddress sm{2, 0, 0, 0, 0, 1}, cm{2, 0, 0, 0, 0, 2};
constexpr wire::Ipv4Address si{10, 0, 0, 1}, ci{10, 0, 0, 2};
constexpr unsigned clients     = 8;
constexpr std::uint16_t queues = 2;
std::atomic<bool> ending{false};
std::atomic<unsigned> listening{0}, finished{0};
std::atomic<U> opened{0}, accepted{0}, done{0}, closed{0}, echoes{0}, served{0}, deadlines{0}, retries{0};
std::array<std::atomic<U>, queues> per_shard{};
std::array<std::atomic<U>, clients> per_client{};
[[noreturn]] void failure(const char* msg, int ln) noexcept {
    std::fprintf(stderr,
                 "FAIL line %d %s opened=%lu accepted=%lu finished=%u echoes=%lu served=%lu\n",
                 ln,
                 msg,
                 opened.load(),
                 accepted.load(),
                 finished.load(),
                 echoes.load(),
                 served.load());
    std::abort();
}
#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr))                                                                                                   \
            failure(#expr, __LINE__);                                                                                  \
    } while (false)

runtime::task<void> echo(Stack::StreamType stream, std::uint16_t idx) {
    auto reply = [idx](auto& h, std::span<const std::byte> bytes) noexcept -> std::size_t {
        auto sent = h.try_send(bytes.size(), [&](std::span<std::byte> out) noexcept {
            CHECK(out.size() == bytes.size());
            std::memcpy(out.data(), bytes.data(), bytes.size());
        });
        if (!sent) {
            ++retries;
            return 0;
        }
        per_shard[idx] += bytes.size();
        served         += bytes.size();
        return bytes.size();
    };
    auto result = co_await stream.receive_each(runtime::RetryWhenWritable{64}, reply);
    CHECK(result.has_value());
    auto end = co_await stream.close();
    CHECK(end.has_value());
    stream.release();
    ++done;
}
runtime::task<void> serve(Stack::StreamsType* streams,
                          runtime::Scheduler sched,
                          std::uint16_t idx,
                          const device::RssDescription* steering) {
    ++listening;
    for (;;) {
        auto incoming = co_await streams->accept(7);
        if (!incoming) {
            CHECK(ending.load());
            co_return;
        }
        const auto expected = device::queue_for(*steering,
                                                {.source           = ci,
                                                 .destination      = si,
                                                 .source_port      = incoming->remote().port,
                                                 .destination_port = 7,
                                                 .protocol         = wire::Ipv4Protocol::Tcp});
        CHECK(expected == idx);
        ++accepted;
        sched.spawn(echo(std::move(*incoming), idx));
    }
}
runtime::task<void> work(Stack::StreamsType* streams, runtime::Scheduler sched, unsigned id) {
    U seq = 0;
    while (!ending.load()) {
        auto out = co_await streams->connect({.address = si, .port = 7});
        CHECK(out.has_value());
        ++opened;
        for (unsigned round = 0; !ending.load() && (id < 2 || round < 512); ++round) {
            if ((seq & 63) == 0) {
                out->set_deadline(sched.now() + 15s);
                ++deadlines;
            }
            std::array<U, 8> data{seq, id, seq + id, ~seq, ~U{id}, seq * 17, seq * 31, seq * 37 + id};
            auto input = std::as_bytes(std::span{data});
            auto sent  = co_await out->send(input);
            CHECK(sent.has_value());
            std::size_t off = 0;
            while (off < input.size()) {
                const auto read = co_await out->read();
                CHECK(read && !read->empty());
                for (const auto b : *read) {
                    CHECK(off + b.size() <= input.size());
                    CHECK(std::ranges::equal(b, input.subspan(off, b.size())));
                    off += b.size();
                }
                out->consume(read->size_bytes());
            }
            if ((seq & 63) == 47)
                out->clear_deadline();
            ++seq;
            ++echoes;
            per_client[id] = seq;
        }
        out->clear_deadline();
        const auto end = co_await out->close();
        CHECK(end.has_value());
        out->release();
        ++closed;
    }
    ++finished;
}
int main(int argc, char** argv) {
    CHECK(argc == 3);
    auto duration = std::chrono::seconds{std::stoi(argv[1])};
    auto report   = std::chrono::seconds{std::stoi(argv[2])};
    log::Logging logger{log::LoggingConfig{.level = log::LogLevel::Warning}};
    fabric::Fabric network;
    auto& sp = network.add_port({.mac = sm, .queues = queues, .pool_size = 2048});
    auto& cp = network.add_port({.mac = cm, .pool_size = 2048});
    runtime::RuntimeConfig sched{
        .shard = {.idle = runtime::IdlePolicy::Yield, .yield_after = 10}
    };
    tcp::TcpConfig cfg{.connections = 256, .time_wait = 250ms};
    Runtime s{
        sched,
        sp,
        net::Ipv4Config{.address = si, .prefix = 24},
        cfg,
        net::StaticNeighboursConfig{.entries = {{.address = ci, .mac = cm}}}
    };
    Runtime c{
        sched,
        cp,
        net::Ipv4Config{.address = ci, .prefix = 24},
        cfg,
        net::StaticNeighboursConfig{.entries = {{.address = si, .mac = sm}}}
    };
    s.start();
    c.start();
    for (std::uint16_t i = 0; i < queues; i++)
        s.spawn(i, serve(&s.shard(i).stack().streams(), s.scheduler(i), i, &sp.steering()));
    auto start = Time::now(), last = start;
    while (listening < queues) {
        CHECK(Time::now() - start < 10s);
        std::this_thread::sleep_for(1ms);
    }
    for (unsigned i = 0; i < clients; i++)
        c.spawn(0, work(&c.shard(0).stack().streams(), c.scheduler(0), i));
    std::cout << "elapsed,final,exchanges,echo_bytes,rate,opened,closed,accepted,server_closed,shard0_bytes,shard1_"
                 "bytes,deadlines,credit_retries,min_per_client"
              << std::endl;
    U prev    = 0;
    auto emit = [&](bool final) {
        auto now = Time::now();
        U n      = echoes.load();
        U low    = n;
        for (auto& entry : per_client)
            low = std::min(low, entry.load());
        using Sec = std::chrono::duration<double>;
        std::cout << std::fixed << Sec(now - start).count() << ',' << final << ',' << n << ',' << n * 64 << ','
                  << static_cast<double>(n - prev) / Sec(now - last).count() << ',' << opened << ',' << closed << ','
                  << accepted << ',' << done << ',' << per_shard[0] << ',' << per_shard[1] << ',' << deadlines << ','
                  << retries << ',' << low << std::endl;
        last = now;
        prev = n;
    };
    auto advance = [&] {
        network.advance(core::Clock::now());
        std::this_thread::sleep_for(1ms);
    };
    std::array<U, clients> previous{};
    while (Time::now() - start < duration) {
        advance();
        if (Time::now() - last >= report && Time::now() + 100ms < start + duration) {
            for (unsigned i = 0; i < clients; i++) {
                CHECK(per_client[i] > previous[i]);
                previous[i] = per_client[i];
            }
            emit(false);
        }
    }
    ending = true;
    while (finished < clients || done != opened) {
        CHECK(Time::now() - start < duration + 20s);
        advance();
    }
    auto settled = Time::now();
    while (Time::now() - settled < 700ms)
        advance();
    c.stop();
    s.stop();
    c.join();
    s.join();
    CHECK(opened > 0 && done == opened && accepted == opened && closed == opened);
    CHECK(echoes > 0 && served == echoes * 64 && per_shard[0] > 0 && per_shard[1] > 0);
    for (auto* r : {&s, &c}) {
        for (std::uint16_t idx = 0; idx < (r == &s ? queues : 1); ++idx) {
            auto& shard = r->shard(idx);
            auto& tcp   = shard.stack().tcp();
            CHECK(tcp.slots_in_use() == 0 && tcp.pending_events() == 0);
            CHECK(tcp.nodes_available() == cfg.receive_pool && tcp.send_nodes_available() == cfg.send_pool);
            CHECK(tcp.reserved_nodes_available() == cfg.connections * cfg.receive_reserved);
            CHECK(tcp.counters().connections_timed_out == 0 && tcp.counters().connections_reset == 0);
            CHECK((r == &s ? sp : cp).loans_outstanding(idx) == 0);
            CHECK(shard.context().timers().pending() == 0);
        }
    }
    emit(true);
}
