#include <algorithm>
#include <aloe/fabric>
#include <aloe/tcp>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace aloe;
using Clock = std::chrono::steady_clock;
using Bytes = std::span<const std::byte>;
using U     = std::uint64_t;
using Ip    = net::Ipv4<fabric::Port, net::StaticNeighbours>;
using Tcp   = tcp::Stack<Ip, tcp::NewReno>;
using Conn  = Tcp::ConnectionType;
constexpr wire::MacAddress smac{2, 0, 0, 0, 0, 10}, cmac{2, 0, 0, 0, 0, 11};
constexpr wire::Ipv4Address sip{10, 0, 0, 10}, cip{10, 0, 0, 11};
constexpr std::size_t nmax = 32;
U seed = 0, batch = 0, tick = 0, exchanges = 0, checked = 0, drains = 0, blocked = 0, callbacks = 0, first = 0;
[[noreturn]] void fail(const char* msg, int line) noexcept {
    std::cerr << "FAIL line=" << line << " check=" << msg << " seed=" << seed << " batch=" << batch << " tick=" << tick
              << " exchanges=" << exchanges << " checked=" << checked << std::endl;
    std::exit(2);
}
#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr))                                                                                                   \
            fail(#expr, __LINE__);                                                                                     \
    } while (false)

struct Side {
    fabric::Port& port;
    loop::ShardQueueCounters ctr{};
    loop::ShardQueue<fabric::Port> q;
    Ip ip;
    loop::TimerWheel wheel{1ms, core::TimePoint{}};
    Tcp tcp;
    std::array<fabric::Packet, 64> burst{};
    const std::size_t reserved;
    U timers = 0;
    Side(fabric::Port& p, bool server, const tcp::TcpConfig& cfg)
        : port(p),
          q{
              p, 0, 64, ctr
    },
          ip{q,
             {.address = server ? sip : cip, .prefix = 24},
             {.entries = {{.address = server ? cip : sip, .mac = server ? cmac : smac}}}},
          tcp{ip, wheel, cfg}, reserved(tcp.reserved_nodes_available()) {
    }
    template <class F>
    void receive(core::TimePoint now, F&& f) {
        auto n = q.receive(burst);
        ip.process(std::span{burst}.first(n), now);
        tcp.process(ip.received(wire::Ipv4Protocol::Tcp), now, f);
        tcp.process_errors(ip.errors(), now);
        timers += wheel.advance(now);
    }
    void flush(core::TimePoint now) {
        tcp.flush(now);
        std::ignore = q.flush();
    }
    void audit() {
        CHECK(tcp.slots_in_use() == 0 && tcp.table_size() == 0);
        CHECK(tcp.nodes_available() == tcp.config().receive_pool);
        CHECK(tcp.reserved_nodes_available() == reserved);
        CHECK(tcp.send_nodes_available() == tcp.config().send_pool);
        CHECK(tcp.pending_events() == 0 && wheel.pending() == 0 && q.pending() == 0);
        CHECK(port.loans_outstanding(0) == 0);
        CHECK(port.counters(0).dropped == 0 && port.counters(0).oversized == 0);
        CHECK(tcp.counters().dropped_bad_checksum == 0 && !tcp.counters().connections_timed_out);
        CHECK(tcp.counters().connections_reset == 0);
        // Occasionally prove the packet pool itself can be acquired in full.
        if (drains == 0 || drains % 256 == 0) {
            std::vector<fabric::Packet> pool;
            pool.reserve(port.config().pool_size);
            for (std::size_t i = 0; i < port.config().pool_size; i++) {
                auto p = port.allocate(0);
                CHECK(p.has_value());
                pool.push_back(std::move(*p));
            }
        }
    }
};
struct Flow {
    Conn* c          = nullptr;
    Conn* s          = nullptr;
    std::size_t sent = 0, read = 0, echo = 0, offset = 0, len = 0;
};
struct Run {
    bool fast;
    fabric::Fabric net;
    Side s, c;
    core::TimePoint now{};
    std::array<Flow, nmax> flows{};
    std::size_t count = 0;
    std::vector<std::byte> pattern;
    Clock::time_point start = Clock::now(), last = start;
    std::vector<U> samples;
    U last_count = 0;
    static tcp::TcpConfig config(bool once) {
        tcp::TcpConfig cfg{};
        cfg.connections = nmax;
        if (!once) {
            cfg.receive_segments = 12;
            cfg.receive_window   = 8 * 1448;
            cfg.delayed_ack      = 7ms;
            cfg.time_wait        = 2s;
            cfg.send_segments    = 12;
            cfg.ephemeral_last   = cfg.ephemeral_first + 127;
        }
        return cfg;
    }
    Run(bool once, fabric::EmulatedOffloads hw)
        : fast(once),
          s(net.add_port({.mac = smac, .pool_size = 2048, .queue_depth = 2048, .offloads = hw}), true, config(once)),
          c(net.add_port({.mac = cmac, .pool_size = 2048, .queue_depth = 2048, .offloads = hw}), false, config(once)),
          pattern(1 << 20) {
        U x = seed + 1;
        for (auto& v : pattern) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            v  = std::byte(x & 255);
        }
        CHECK(s.tcp.listen(7).has_value());
        samples.reserve(131072);
    }
    static std::size_t buffer(Conn&, Bytes) noexcept {
        return 0;
    }
    void step(core::Duration delta = 1ms) {
        now += delta;
        ++tick;
        net.advance(now);
    }
    void open(std::size_t n) {
        count = n;
        for (std::size_t i = 0; i < count; i++) {
            auto opened = c.tcp.connect({.address = sip, .port = 7}, now);
            CHECK(opened.has_value());
            flows[i] = Flow{.c = *opened};
        }
        c.flush(now);
        std::size_t accepted = 0, connected = 0;
        for (int k = 0; k < 30 && (accepted < n || connected < n); k++) {
            step();
            s.receive(now, buffer);
            while (auto e = s.tcp.poll_event()) {
                CHECK(!e->events.terminal());
                if (e->events.accepted()) {
                    auto it = std::find_if(flows.begin(), flows.begin() + static_cast<std::ptrdiff_t>(n), [&](auto& f) {
                        return f.c->local() == e->connection->remote();
                    });
                    CHECK(it != flows.begin() + static_cast<std::ptrdiff_t>(n) && !it->s);
                    it->s = e->connection;
                    accepted++;
                }
            }
            s.flush(now);
            c.receive(now, buffer);
            while (auto e = c.tcp.poll_event()) {
                CHECK(!e->events.terminal());
                connected += e->events.connected();
            }
            c.flush(now);
        }
        CHECK(accepted == n && connected == n);
        CHECK(c.tcp.slots_in_use() == n && s.tcp.slots_in_use() == n);
    }
    void close() {
        c.port.set_impairment({});
        s.port.set_impairment({});
        for (std::size_t i = 0; i < count; i++)
            flows[i].c->shutdown_write();
        c.flush(now);
        std::size_t done = 0;
        for (int k = 0; k < 20000 && done < 2 * count; k++) {
            step();
            for (auto* side : {&s, &c}) {
                side->receive(now, buffer);
                while (auto e = side->tcp.poll_event()) {
                    auto& h = *e->connection;
                    CHECK(h.unread().empty());
                    if (side == &s && h.state() == tcp::State::CloseWait)
                        h.shutdown_write();
                    if (e->events.terminal()) {
                        CHECK(e->events.closed());
                        h.release();
                        done++;
                    }
                }
                side->flush(now);
            }
        }
        CHECK(done == 2 * count);
        for (int k = 0; k < 12; k++) {
            step(k == 10 ? c.tcp.config().time_wait + 5ms : 1ms);
            for (auto* side : {&s, &c}) {
                side->receive(now, buffer);
                CHECK(!side->tcp.poll_event());
                side->flush(now);
            }
        }
        s.audit();
        c.audit();
        ++drains;
        CHECK(c.tcp.counters().connections_opened == s.tcp.counters().connections_accepted);
        CHECK(c.tcp.counters().connections_opened == c.tcp.counters().connections_closed);
        CHECK(c.tcp.counters().connections_opened == s.tcp.counters().connections_closed);
    }
    void one() {
        auto& f           = flows[0];
        const bool sample = (exchanges % 256) == 0;
        auto t            = sample ? Clock::now() : start;
        const auto offset = (exchanges * 83) % ((1U << 20) - 64);
        auto b            = std::span{pattern}.subspan(offset, 64);
        std::memcpy(b.data(), &exchanges, sizeof(exchanges));
        CHECK(f.c->try_send(b) == 64);
        c.flush(now);
        step();
        unsigned hits = 0;
        s.receive(now, [&](Conn& h, Bytes x) noexcept {
            CHECK(&h == f.s && std::ranges::equal(x, b));
            CHECK(h.try_send(x.size(), [&](std::span<std::byte> out) noexcept {
                CHECK(out.size() == x.size());
                std::memcpy(out.data(), x.data(), x.size());
            }));
            ++hits;
            ++callbacks;
            return x.size();
        });
        while (auto e = s.tcp.poll_event())
            CHECK(!e->events.terminal() && !e->events.readable());
        s.flush(now);
        step();
        c.receive(now, [&](Conn& h, Bytes x) noexcept {
            CHECK(&h == f.c && std::ranges::equal(x, b));
            ++hits;
            ++callbacks;
            return x.size();
        });
        while (auto e = c.tcp.poll_event())
            CHECK(!e->events.terminal() && !e->events.readable());
        c.flush(now);
        CHECK(hits == 2);
        if (sample)
            samples.push_back(
                static_cast<U>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()));
        ++exchanges;
        checked += 64;
    }
    void churn() {
        const auto mix = seed + batch * 0x9e3779b97f4a7c15ULL;
        open(std::array<std::size_t, 4>{1, 8, 16, 32}[batch % 4]);
        for (std::size_t i = 0; i < count; i++) {
            auto& f  = flows[i];
            f.offset = (mix + i * 63127) % 800000;
            f.len    = std::array<std::size_t, 9>{1, 64, 1447, 1448, 1449, 8192, 16384, 65539, 131071}[(batch + i) % 9];
        }
        if (batch % 5 != 0) {
            s.port.set_impairment(
                {.loss = .01, .duplicate = .003, .reorder = .05, .delay = 3ms, .jitter = 1ms, .seed = mix});
            c.port.set_impairment(
                {.loss = .02, .duplicate = .005, .reorder = .1, .delay = 3ms, .jitter = 1ms, .seed = mix + 1});
        }
        bool complete = false;
        for (std::size_t k = 0; k < 200000 && !complete; k++) {
            step();
            complete = true;
            s.receive(now, buffer);
            while (auto e = s.tcp.poll_event())
                CHECK(!e->events.terminal() && !e->events.peer_closed());
            for (std::size_t i = 0; i < count; i++) {
                auto& f = flows[i];
                if ((i + batch) % 4 == 0 && k < 350)
                    continue;
                while (!f.s->unread().empty()) {
                    Bytes b = f.s->unread().front();
                    CHECK(!b.empty() && f.read + b.size() <= f.sent);
                    CHECK(std::ranges::equal(b, Bytes{pattern}.subspan(f.offset + f.read, b.size())));
                    auto n = f.s->try_send(b);
                    if (!n) {
                        ++blocked;
                        break;
                    }
                    f.s->consume(n);
                    f.read += n;
                }
            }
            s.flush(now);
            c.receive(now, buffer);
            while (auto e = c.tcp.poll_event())
                CHECK(!e->events.terminal() && !e->events.peer_closed());
            for (std::size_t i = 0; i < count; i++) {
                auto& f = flows[i];
                if ((batch + i) % 7 != 3 || k >= 500) {
                    while (!f.c->unread().empty()) {
                        Bytes b = f.c->unread().front();
                        CHECK(!b.empty() && f.echo + b.size() <= f.read);
                        CHECK(std::ranges::equal(b, Bytes{pattern}.subspan(f.offset + f.echo, b.size())));
                        f.echo  += b.size();
                        checked += b.size();
                        f.c->consume(b.size());
                    }
                }
                while (f.sent < f.len) {
                    auto n = f.c->try_send(Bytes{pattern}.subspan(f.offset + f.sent, f.len - f.sent));
                    if (!n) {
                        ++blocked;
                        break;
                    }
                    f.sent += n;
                }
                if (f.echo != f.len)
                    complete = false;
            }
            c.flush(now);
        }
        if (!complete) {
            for (std::size_t i = 0; i < count; i++) {
                auto& f = flows[i];
                std::cerr << "flow " << i << " len=" << f.len << " sent=" << f.sent << " at_server=" << f.read
                          << " echo=" << f.echo << "\n";
            }
        }
        CHECK(complete);
        close();
        exchanges += count;
        ++batch;
    }
    void emit(bool final) {
        auto at = Clock::now();
        std::ranges::sort(samples);
        auto q = [&](std::size_t p) { return samples.empty() ? U{0} : samples[(samples.size() * p - 1) / 1000]; };
        auto a = c.port.impairment_counters(), b = s.port.impairment_counters();
        auto& x   = c.tcp.counters();
        auto& y   = s.tcp.counters();
        using Sec = std::chrono::duration<double>;
        std::cout << std::fixed << Sec(at - start).count() << ',' << final << ',' << exchanges << ',' << checked << ','
                  << drains << ',' << static_cast<double>(exchanges - last_count) / Sec(at - last).count() << ','
                  << samples.size() << ',' << q(500) << ',' << q(990) << ',' << q(999) << ',' << x.connections_opened
                  << ',' << x.connections_closed << ',' << callbacks << ',' << blocked << ',' << a.dropped + b.dropped
                  << ',' << a.duplicated + b.duplicated << ',' << a.reordered + b.reordered << ','
                  << x.retransmits + y.retransmits << ',' << x.fast_retransmits + y.fast_retransmits << ','
                  << x.recoveries + y.recoveries << ',' << x.tail_probes + y.tail_probes << ','
                  << x.zero_window_probes + y.zero_window_probes << ',' << x.out_of_order_held + y.out_of_order_held
                  << ',' << s.timers + c.timers << ',' << s.wheel.pending() + c.wheel.pending() << ','
                  << s.tcp.slots_in_use() + c.tcp.slots_in_use() << ','
                  << s.port.loans_outstanding(0) + c.port.loans_outstanding(0) << ',' << tick << ',' << batch << ','
                  << x.data_segments_sent + y.data_segments_sent << ',' << x.dropped_no_node + y.dropped_no_node << ','
                  << x.dropped_no_slot + y.dropped_no_slot << std::endl;
        samples.clear();
        last_count = exchanges;
        last       = at;
    }
};
int main(int argc, char** argv) {
    CHECK(argc == 6 || argc == 7);
    const bool single = std::string_view{argv[1]} == "replay";
    bool fast         = std::string_view{argv[1]} == "fast";
    int duration = std::stoi(argv[2]), interval = std::stoi(argv[3]);
    seed = std::stoull(argv[4]);
    if (argc == 7)
        first = batch = std::stoull(argv[6]);
    auto hw = std::string_view{argv[5]} == "hw" ? fabric::EmulatedOffloads::Checksums : fabric::EmulatedOffloads::None;
    Run r(fast, hw);
    std::cout << "elapsed,final,exchanges,echo_bytes,drains,rate,samples,p50_ns,p99_ns,p999_ns,opened,closed,callbacks,"
                 "blocked,loss,dup,reorder,rto_retx,fast_retx,recoveries,tail_probes,zero_probes,ooo_held,timers_fired,"
                 "pending_timers,slots,loans,steps,next_batch,segments,no_node,no_slot"
              << std::endl;
    if (fast)
        r.open(1);
    const auto end = r.start + std::chrono::seconds{duration};
    do {
        if (fast)
            for (int i = 0; i < 1024; i++)
                r.one();
        else
            r.churn();
        if (Clock::now() - r.last >= std::chrono::seconds{interval} && Clock::now() + 100ms < end)
            r.emit(false);
    } while (!single && Clock::now() < end);
    if (fast)
        r.close();
    CHECK(drains > 0 && exchanges > 0 && checked > 0);
    r.emit(true);
}
