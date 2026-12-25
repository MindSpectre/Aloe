// The same echo as tasks over the runtime and the ready-made TCP stack, on every queue of the port: one shard
// per queue, one task per connection. Compare with examples/tcp_echo for the loop it wraps.
//
//     tcp_echo_tasks <port> <address>/<prefix> [<gateway>] (--listen <port> | --connect <host>:<port>)
//                    [--static <address>=<mac>... | --learn-arp] [-- <EAL arguments...>]
//
//     sudo tcp_echo_tasks net_tap0 10.78.0.2/24 --listen 7 --learn-arp -- --vdev=net_tap0,iface=aloe0
//         then: ip addr add 10.78.0.1/24 dev aloe0 && ip link set aloe0 up && nc 10.78.0.2 7
//     sudo tcp_echo_tasks net_tap0 10.78.0.2/24 --connect 10.78.0.1:7 --learn-arp -- --vdev=net_tap0,iface=aloe0
//         with a kernel echo server and the interface set up as for tcp_echo: sends a line, prints the echo, closes.
//
// The neighbours are tcp_echo's: a static IP brick with `--static`'s entries, unless `--learn-arp` builds a learning
// one that resolves them on the wire, as the tap lines must; the two options exclude each other. The port opens with
// one queue, as `ethdev::PortConfig` does by default; a program that opens more gets a shard on each, and over learning
// bricks `runtime::TcpStack` then has the IP brick report unsolicited ARP replies so queue 0 can forward the answers
// to what its siblings asked for, while static bricks each know their neighbours from their own table and forward
// nothing. The client runs on shard 0, whose queue a card with steering off delivers to.

#include <algorithm>
#include <aloe/ethdev>
#include <aloe/net>
#include <aloe/runtime>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <atomic>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <pthread.h>

namespace {

    using Port = aloe::ethdev::Port;

    struct Arguments {
        std::string port;
        aloe::net::Ipv4Config ip;
        std::vector<aloe::net::ArpResolution> neighbours;  ///< `--static`'s entries, for the static brick.
        bool learn = false;                                ///< `--learn-arp`: the learning brick.
        std::optional<std::uint16_t> listen;
        std::optional<aloe::tcp::Endpoint> connect;
        std::vector<std::string> eal;
    };

    constexpr std::string_view usage = "usage: tcp_echo_tasks <port> <address>/<prefix> [<gateway>] "
                                       "(--listen <port> | --connect <host>:<port>) "
                                       "[--static <address>=<mac>... | --learn-arp] [-- <EAL arguments...>]\n"
                                       "       --static and --learn-arp exclude each other";

    // `parse_port`, `parse_static` and `parse` are tcp_echo's, with this program's name in the EAL arguments: each
    // example reads on its own.

    [[nodiscard]] std::optional<std::uint16_t> parse_port(const std::string_view text) {
        unsigned value = 0;
        if (std::from_chars(text.data(), text.data() + text.size(), value).ec != std::errc{} || value == 0 ||
            value > 65535) {
            return std::nullopt;
        }
        return static_cast<std::uint16_t>(value);
    }

    /// `--static`'s value, `<address>=<mac>`: a neighbour the brick knows without ARP.
    [[nodiscard]] std::optional<aloe::net::ArpResolution> parse_static(const std::string_view text) {
        const std::size_t equals = text.find('=');
        if (equals == std::string_view::npos) {
            return std::nullopt;
        }
        const auto address = aloe::wire::Ipv4Address::parse(text.substr(0, equals));
        const auto mac     = aloe::wire::MacAddress::parse(text.substr(equals + 1));
        if (!address || !mac) {
            return std::nullopt;
        }
        return aloe::net::ArpResolution{.address = *address, .mac = *mac};
    }

    /// The arguments in their order: the port and the address, a gateway when the next one is not an option, the role
    /// and its target, then `--static` or `--learn-arp` until `--`. Anything out of place, or both options, is a usage
    /// error.
    [[nodiscard]] std::optional<Arguments> parse(const std::span<char*> argv) {
        if (argv.size() < 3) {
            return std::nullopt;
        }
        Arguments arguments;
        arguments.port = argv[1];
        const std::string_view cidr{argv[2]};
        const std::size_t slash = cidr.find('/');
        if (slash == std::string_view::npos) {
            return std::nullopt;
        }
        const auto address = aloe::wire::Ipv4Address::parse(cidr.substr(0, slash));
        unsigned prefix    = 0;
        const auto length  = cidr.substr(slash + 1);
        if (!address || std::from_chars(length.data(), length.data() + length.size(), prefix).ec != std::errc{} ||
            prefix > 32) {
            return std::nullopt;
        }
        arguments.ip.address = *address;
        arguments.ip.prefix  = static_cast<std::uint8_t>(prefix);
        std::size_t next     = 3;
        if (next < argv.size() && !std::string_view{argv[next]}.starts_with("--")) {
            const auto gateway = aloe::wire::Ipv4Address::parse(argv[next]);
            if (!gateway) {
                return std::nullopt;
            }
            arguments.ip.gateway = *gateway;
            ++next;
        }
        if (next + 1 >= argv.size()) {
            return std::nullopt;
        }
        const std::string_view role{argv[next]};
        const std::string_view target{argv[next + 1]};
        if (role == "--listen") {
            arguments.listen = parse_port(target);
            if (!arguments.listen) {
                return std::nullopt;
            }
        } else if (role == "--connect") {
            const std::size_t colon = target.rfind(':');
            if (colon == std::string_view::npos) {
                return std::nullopt;
            }
            const auto host = aloe::wire::Ipv4Address::parse(target.substr(0, colon));
            const auto port = parse_port(target.substr(colon + 1));
            if (!host || !port) {
                return std::nullopt;
            }
            arguments.connect = aloe::tcp::Endpoint{.address = *host, .port = *port};
        } else {
            return std::nullopt;
        }
        next += 2;
        while (next < argv.size() && std::string_view{argv[next]} != "--") {
            const std::string_view option{argv[next]};
            if (option == "--static" && next + 1 < argv.size() && !arguments.learn) {
                const auto entry = parse_static(argv[next + 1]);
                if (!entry) {
                    return std::nullopt;
                }
                arguments.neighbours.push_back(*entry);
                next += 2;
            } else if (option == "--learn-arp" && !arguments.learn && arguments.neighbours.empty()) {
                arguments.learn = true;  // once, and never beside --static: either is a usage error
                ++next;
            } else {
                return std::nullopt;
            }
        }
        arguments.eal.emplace_back("tcp_echo_tasks");
        if (next < argv.size()) {
            if (std::string_view{argv[next]} != "--") {
                return std::nullopt;
            }
            for (char* argument : argv.subspan(next + 1)) {
                arguments.eal.emplace_back(argument);
            }
        }
        if (arguments.eal.size() == 1) {
            arguments.eal = {"tcp_echo_tasks", "--in-memory", "--no-telemetry"};
        }
        return arguments;
    }

    /// One connection: echo until the peer closes, then close. `send` is the copying convenience, and `chunk` must
    /// outlive it, so the consume comes after; prepare, copy, consume, commit would save the window update a flush
    /// sends per echoed segment.
    template <typename Stream>
    aloe::runtime::task<void> echo(Stream stream) {
        for (;;) {
            const auto readable = co_await stream.readable(1);
            if (!readable) {
                break;  // PeerClosed with nothing left, or Reset, or TimedOut
            }
            while (!stream.unread().empty()) {
                const auto chunk = stream.unread().front();
                if (!co_await stream.send(chunk)) {
                    co_return;
                }
                stream.consume(chunk.size());
            }
        }
        std::ignore = co_await stream.close();
    }

    /// Accepts on one shard's listener and spawns an echo per connection, until the shard stops.
    template <typename Streams>
    aloe::runtime::task<void>
    serve(Streams* streams, const aloe::runtime::Scheduler scheduler, const std::uint16_t port) {
        for (;;) {
            auto stream = co_await streams->accept(port);
            if (!stream) {
                break;
            }
            scheduler.spawn(echo(std::move(*stream)));
        }
    }

    constexpr std::string_view hello = "hello from aloe\n";

    enum class Result { Pending, Failed, Echoed };

    template <typename Streams>
    aloe::runtime::task<void> client(Streams* streams, const aloe::tcp::Endpoint peer, std::atomic<Result>& result) {
        const std::span<const std::byte> bytes = std::as_bytes(std::span{hello});
        auto stream                            = co_await streams->connect(peer);
        if (!stream) {
            std::println(stderr, "connect failed: stream error {}", static_cast<int>(stream.error()));
        } else if (co_await stream->send(bytes)) {
            std::size_t got = 0;
            while (got < bytes.size()) {
                const auto readable = co_await stream->readable(1);
                if (!readable) {
                    break;
                }
                for (const std::span<const std::byte> chunk : stream->unread()) {
                    if (chunk.size() > bytes.size() - got ||
                        !std::ranges::equal(chunk, bytes.subspan(got, chunk.size()))) {
                        result.store(Result::Failed);
                        co_return;
                    }
                    std::fwrite(chunk.data(), 1, chunk.size(), stdout);
                    got += chunk.size();
                }
                stream->consume(stream->unread().size_bytes());
            }
            const auto closed = co_await stream->close();
            if (closed && got == bytes.size()) {
                result.store(Result::Echoed);
                co_return;
            }
        }
        result.store(Result::Failed);
    }

    /// Blocks SIGINT and SIGTERM on this thread, before any other exists, so every shard inherits the mask and
    /// only `sigwait` sees them.
    [[nodiscard]] sigset_t block_termination_signals() {
        sigset_t signals{};
        sigemptyset(&signals);
        sigaddset(&signals, SIGINT);
        sigaddset(&signals, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
        return signals;
    }

    /// The echo over stacks whose IP brick's neighbours are `NeighboursT`, until interrupted or, for the client, until
    /// its session ends.
    template <aloe::net::IsNeighbours NeighboursT>
    [[nodiscard]] int run(const Arguments& arguments, Port& port, const sigset_t& signals) {
        using Stack   = aloe::runtime::TcpStack<Port, aloe::tcp::NewReno, NeighboursT>;
        using Runtime = aloe::runtime::Runtime<Port, Stack>;
        typename NeighboursT::Config neighbours{};
        if constexpr (!NeighboursT::learns) {
            neighbours.entries = arguments.neighbours;
        }
        // Every shard's bricks check what the arguments configured: a refusal is a usage error, the IP brick's of a
        // gateway its static table does not hold, or the TCP stack's of a static brick with no entry at all.
        std::optional<Runtime> built;
        try {
            built.emplace(
                aloe::runtime::RuntimeConfig{.shard = {}, .threads = {}, .thread_hook = aloe::ethdev::register_thread},
                port,
                arguments.ip,
                aloe::tcp::TcpConfig{},
                neighbours);
        } catch (const std::invalid_argument& error) {
            std::println(stderr, "{}\n{}", error.what(), usage);
            return EXIT_FAILURE;
        } catch (const std::system_error& error) {
            // Not a usage error: each TCP stack draws its ISN key from the kernel (getrandom), which may refuse.
            std::println(stderr, "{}", error.what());
            return EXIT_FAILURE;
        }
        Runtime& runtime = *built;
        // The task may still be running when a signal breaks the wait. Keep this alive through join().
        std::atomic<Result> result{Result::Pending};
        runtime.start();
        if (arguments.listen) {
            for (std::uint16_t index = 0; index < runtime.shard_count(); ++index) {
                runtime.spawn(
                    index, serve(&runtime.shard(index).stack().streams(), runtime.scheduler(index), *arguments.listen));
            }
            std::println("{} queues echoing on port {}; interrupt to stop", runtime.shard_count(), *arguments.listen);
            int signal = 0;
            sigwait(&signals, &signal);
        } else {
            runtime.spawn(0, client(&runtime.shard(0).stack().streams(), *arguments.connect, result));
            constexpr timespec poll_interval{.tv_sec = 0, .tv_nsec = 1'000'000};
            while (result.load() == Result::Pending && sigtimedwait(&signals, nullptr, &poll_interval) < 0) {
                // over a learning brick a next hop that never answers ARP ends the connect as NeighbourUnresolved after
                // `unresolved_polls` polls, about three seconds by default; an interrupt ends the wait sooner
            }
        }
        runtime.stop();
        runtime.join();
        std::fflush(stdout);
        for (std::uint16_t index = 0; index < runtime.shard_count(); ++index) {
            Stack& stack                           = runtime.shard(index).stack();
            const aloe::tcp::TcpCounters& counters = stack.tcp().counters();
            std::print("shard {}: {} accepted, {} opened, {} closed, {} reset, {} timed out, {} data segments, "
                       "{} pure ACKs, {} dropped without a connection, {} without a route",
                       index,
                       counters.connections_accepted,
                       counters.connections_opened,
                       counters.connections_closed,
                       counters.connections_reset,
                       counters.connections_timed_out,
                       counters.data_segments_sent,
                       counters.pure_acks_sent,
                       counters.dropped_no_connection,
                       counters.dropped_no_route);
            if constexpr (NeighboursT::learns) {
                std::print(
                    "; ARP forwards: {} dropped, {} rejected", stack.forwards_dropped(), stack.forwards_rejected());
            }
            std::println("");
        }
        if (arguments.connect && result.load() != Result::Echoed) {
            std::println(stderr, "echo failed");
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }

}  // namespace

int main(int argc, char** argv) {
    const auto arguments = parse(std::span<char*>{argv, static_cast<std::size_t>(argc)});
    if (!arguments) {
        std::println(stderr, "{}", usage);
        return EXIT_FAILURE;
    }
    const sigset_t signals = block_termination_signals();
    aloe::ethdev::Eal eal{arguments->eal};
    Port port{{.name = arguments->port}};
    return arguments->learn ? run<aloe::net::LearnedNeighbours>(*arguments, port, signals)
                            : run<aloe::net::StaticNeighbours>(*arguments, port, signals);
}
