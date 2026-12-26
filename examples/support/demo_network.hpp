#pragma once

#include <aloe/core>
#include <aloe/execution>
#include <aloe/fabric>
#include <aloe/net>
#include <aloe/runtime>
#include <aloe/stream>
#include <aloe/tcp>
#include <chrono>
#include <cstdio>
#include <expected>
#include <print>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

// Two ordinary Aloe TCP endpoints, driven on this thread with a simulated clock.
// The applications see the same streams and connections they would on a NIC.
namespace demo {

    inline constexpr aloe::net::ArpResolution client{
        {192, 0, 2, 1},
        {2, 0, 0, 0, 0, 1}
    };
    inline constexpr aloe::net::ArpResolution server{
        {192, 0, 2, 2},
        {2, 0, 0, 0, 0, 2}
    };
    inline constexpr aloe::tcp::Endpoint peer{server.address, 8080};

    inline auto bytes(const std::string_view text) noexcept {
        return std::as_bytes(std::span{text});
    }

    using Stack         = aloe::runtime::TcpStack<aloe::fabric::Port, aloe::tcp::NewReno, aloe::net::StaticNeighbours>;
    using SessionResult = std::expected<void, aloe::stream::Error>;

    // Report a transport failure once, at the boundary of the example.
    inline bool check(const SessionResult& result) {
        if (result) {
            return true;
        }
        using Error = aloe::stream::Error;
        switch (result.error()) {
            case Error::NeighbourUnresolved:
                std::println(stderr, "neighbour unresolved (check the next hop)");
                break;
            case Error::NoRoute:
                std::println(stderr, "no route");
                break;
            case Error::Refused:
                std::println(stderr, "connection refused");
                break;
            case Error::TimedOut:
                std::println(stderr, "TCP timed out");
                break;
            case Error::DeadlineExceeded:
                std::println(stderr, "deadline exceeded");
                break;
            case Error::Reset:
                std::println(stderr, "connection reset");
                break;
            default:
                std::println(stderr, "stream error {}", static_cast<int>(result.error()));
        }
        return false;
    }

    class Host {
    public:
        Host(aloe::fabric::Port& port,
             const aloe::net::ArpResolution local,
             const aloe::net::ArpResolution remote,
             const aloe::tcp::TcpConfig& tcp = {})
            : shard_{{},
                     port,
                     0,
                     {},
                     aloe::net::Ipv4Config{.address = local.address},
                     tcp,
                     aloe::net::StaticNeighboursConfig{.entries = {remote}}} {
        }

        Host(const Host&)            = delete;
        Host& operator=(const Host&) = delete;
        Host(Host&&)                 = delete;
        Host& operator=(Host&&)      = delete;

        ~Host() {
            // Stop a parked accept too, e.g. when every connection attempt timed out.
            auto& context = shard_.context();
            const aloe::runtime::ShardContext::Current current{context};
            context.request_stop();
            while (!context.try_finish()) {
                std::ignore = shard_.step(context.now());
            }
        }

        void spawn(aloe::runtime::task<SessionResult> task) {
            const aloe::runtime::ShardContext::Current current{shard_.context()};
            // A returned unexpected still counts as a completed task in the scope.
            auto observe = [this](const SessionResult& result) {
                if (!check(result)) {
                    session_failed_ = true;
                }
            };
            shard_.scheduler().spawn(std::move(task) | aloe::execution::ex::then(observe));
        }

        auto& streams() noexcept {
            return shard_.stack().streams();
        }

        auto scheduler() noexcept {
            return shard_.scheduler();
        }

        void step(const aloe::core::TimePoint now) {
            std::ignore = shard_.step(now);
        }

        bool done() noexcept {
            return shard_.context().scope().empty();
        }

        [[nodiscard]] bool failed() const noexcept {
            const auto& counters = shard_.context().counters();
            return session_failed_ || counters.tasks_failed != 0 || counters.tasks_stopped != 0;
        }

    private:
        bool session_failed_ = false;
        aloe::runtime::Shard<aloe::fabric::Port, Stack> shard_;
    };

    struct Network {
        aloe::fabric::Fabric fabric;
        aloe::fabric::Port& outbound = fabric.add_port({.mac = client.mac});
        aloe::fabric::Port& inbound  = fabric.add_port({.mac = server.mac});
        Host venue{inbound, server, client};

        // A single step on each side also gives borrowed packets back to the fabric.
        bool run(auto& application) {
            for (int tick = 1; tick <= 5000; ++tick) {
                const auto now = aloe::core::TimePoint{} + std::chrono::milliseconds{tick};
                fabric.advance(now);
                venue.step(now);
                application.step(now);
                if (venue.failed() || application.failed()) {
                    return false;
                }
                if (venue.done() && application.done()) {
                    return true;
                }
            }
            std::println(stderr, "demo exceeded five seconds of simulated time");
            return false;
        }
    };

}  // namespace demo
