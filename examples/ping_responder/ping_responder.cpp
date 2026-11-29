// Answers ARP and ping on one queue of a DPDK port with a hand-written loop over the bricks, until interrupted.
//
//     ping_responder <port> <address>/<prefix> [<gateway>] [--static <address>=<mac>... | --learn-arp]
//                    [-- <EAL arguments...>]
//
//     sudo ping_responder net_tap0 10.77.0.2/24 --learn-arp -- --vdev=net_tap0,iface=aloe0
//         then, in another shell: ip addr add 10.77.0.1/24 dev aloe0 && ip link set aloe0 up && ping 10.77.0.2
//     ping_responder 0000:03:00.0 192.168.1.50/24 192.168.1.1 --static 192.168.1.1=00:11:22:33:44:55
//         -- -l 0 --file-prefix ping    # a real card, its router known from the static table
//
// No runtime and no thread but this one: the loop is the one docs/architecture/net.md leads with. The brick is a
// static one, which knows its neighbours from `--static` alone and needs an entry for a gateway, unless `--learn-arp`
// builds a learning one, which resolves them on the wire, as a tap interface, whose MAC is new on every run, needs.
// The two options exclude each other. With a gateway given the learning brick asks for its MAC at start, so the first
// off-subnet send would find it, and prints what the wire resolved.

#include <aloe/core>
#include <aloe/ethdev>
#include <aloe/net>
#include <aloe/wire>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

namespace {

    std::atomic<bool> interrupted{false};
    static_assert(std::atomic<bool>::is_always_lock_free, "a signal handler may only touch a lock-free atomic");

    void on_signal(int /*signal*/) {
        interrupted.store(true);
    }

    struct Arguments {
        std::string port;
        aloe::net::Ipv4Config config;
        std::vector<aloe::net::ArpResolution> neighbours;  ///< `--static`'s entries, for the static brick.
        bool learn = false;                                ///< `--learn-arp`: the learning brick.
        std::vector<std::string> eal;
    };

    constexpr std::string_view usage = "usage: ping_responder <port> <address>/<prefix> [<gateway>] "
                                       "[--static <address>=<mac>... | --learn-arp] [-- <EAL arguments...>]\n"
                                       "       --static and --learn-arp exclude each other";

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

    /// The arguments in their order: the port and the address, a gateway when the next one is not an option, then
    /// `--static` or `--learn-arp` until `--`. Anything out of place, or both options, is a usage error.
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
        arguments.config.address = *address;
        arguments.config.prefix  = static_cast<std::uint8_t>(prefix);

        std::size_t next = 3;
        if (next < argv.size() && !std::string_view{argv[next]}.starts_with("--")) {
            const auto gateway = aloe::wire::Ipv4Address::parse(argv[next]);
            if (!gateway) {
                return std::nullopt;
            }
            arguments.config.gateway = *gateway;
            ++next;
        }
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
        arguments.eal.emplace_back("ping_responder");
        if (next < argv.size()) {
            if (std::string_view{argv[next]} != "--") {
                return std::nullopt;
            }
            for (char* argument : argv.subspan(next + 1)) {
                arguments.eal.emplace_back(argument);
            }
        }
        if (arguments.eal.size() == 1) {
            arguments.eal = {"ping_responder", "--in-memory", "--no-telemetry"};
        }
        return arguments;
    }

    /**
     * The loop over a brick whose neighbours are `NeighboursT`, until interrupted. A refusal of the brick, a gateway
     * the static table does not hold for instance, is a usage error.
     */
    template <aloe::net::IsNeighbours NeighboursT>
    [[nodiscard]] int respond(const Arguments& arguments, aloe::ethdev::Port& port) {
        typename NeighboursT::Config neighbours{};
        if constexpr (!NeighboursT::learns) {
            neighbours.entries = arguments.neighbours;
        }
        aloe::loop::ShardQueueCounters counters;
        aloe::loop::ShardQueue<aloe::ethdev::Port> queue{port, 0, 64, counters};
        std::optional<aloe::net::Ipv4<aloe::ethdev::Port, NeighboursT>> brick;
        try {
            brick.emplace(queue, arguments.config, neighbours);
        } catch (const std::invalid_argument& error) {
            std::println(stderr, "{}\n{}", error.what(), usage);
            return EXIT_FAILURE;
        }
        aloe::net::Ipv4<aloe::ethdev::Port, NeighboursT>& ip = *brick;
        std::vector<aloe::ethdev::Packet> burst(64);
        std::println("{} ({}) MAC {}: answering ARP and ping for {}/{}; interrupt to stop",
                     arguments.port,
                     port.driver_name(),
                     port.mac(),
                     ip.address(),
                     ip.prefix());
        if constexpr (NeighboursT::learns) {
            if (ip.gateway()) {
                std::ignore = ip.resolve(*ip.gateway(), aloe::core::Clock::now());  // the request leaves now
                std::ignore = queue.flush();
            }
        }

        while (!interrupted.load()) {
            const auto now             = aloe::core::Clock::now();
            const std::size_t received = queue.receive(burst);
            ip.process(std::span{burst}.first(received), now);
            if constexpr (NeighboursT::learns) {
                for (const auto& [address, mac] : ip.resolved()) {  // a few lines a minute, never per packet
                    std::println("resolved {} at {}", address, mac);
                }
            }
            std::ignore = queue.flush();
        }
        queue.discard();

        const aloe::net::Ipv4Counters& c = ip.counters();
        // A frame that contradicts a static entry is how a router whose MAC changed shows: it is counted on its own.
        std::println("{} frames: {} ARP requests answered, {} echoes answered, {} resolutions; dropped: {} not for us, "
                     "{} other ethertypes, {} bad checksums, {} contradicting a static entry, {} other",
                     c.frames,
                     c.arp_replies_sent,
                     c.echo_replies_sent,
                     c.resolutions,
                     c.dropped_not_for_us,
                     c.dropped_ethertype,
                     c.dropped_bad_checksum,
                     c.dropped_arp_static_conflict,
                     c.dropped_short + c.dropped_arp_malformed + c.dropped_arp_conflict + c.dropped_arp_unsolicited +
                         c.dropped_bad_header + c.dropped_fragment + c.dropped_protocol + c.dropped_icmp +
                         c.dropped_martian + c.dropped_tcp_broadcast);
        return EXIT_SUCCESS;
    }

}  // namespace

int main(int argc, char** argv) {
    const auto arguments = parse(std::span<char*>{argv, static_cast<std::size_t>(argc)});
    if (!arguments) {
        std::println(stderr, "{}", usage);
        return EXIT_FAILURE;
    }
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    aloe::core::calibrate_clock();  // the TSC clock's 100 ms of calibration, or its refusal, before anything starts

    aloe::ethdev::Eal eal{arguments->eal};
    aloe::ethdev::Port port{
        {.name = arguments->port, .queues = 1}
    };
    return arguments->learn ? respond<aloe::net::LearnedNeighbours>(*arguments, port)
                            : respond<aloe::net::StaticNeighbours>(*arguments, port);
}
