// Retry only the open. Once application bytes are committed, retrying the whole
// transaction could perform the same action twice.
#include <algorithm>
#include <aloe/execution>
#include <aloe/runtime>
#include <aloe/stream>
#include <chrono>
#include <cstdlib>
#include <expected>
#include <print>
#include <ranges>
#include <stdexcept>
#include <string_view>

#include <demo_network.hpp>

namespace {
    using namespace std::chrono_literals;

    constexpr std::string_view greeting = "welcome";

    aloe::runtime::task<demo::SessionResult> serve(demo::Stack::StreamsType& streams) {
        auto accepted = co_await streams.accept(demo::peer.port);
        if (!accepted) {
            co_return std::unexpected{accepted.error()};
        }
        auto& stream = *accepted;
        if (auto sent = co_await stream.send(demo::bytes(greeting)); !sent) {
            co_return std::unexpected{sent.error()};
        }
        co_return co_await stream.close();
    }

    aloe::runtime::task<demo::SessionResult> connect_with_retry(demo::Stack::StreamsType& streams,
                                                                const aloe::runtime::Scheduler scheduler) {
        constexpr int attempts = 3;
        for (int attempt = 1;; ++attempt) {
            // An expired deadline completes stopped. Convert it to an empty
            // optional here so the task can decide whether to try again.
            auto opened =
                co_await aloe::execution::ex::stopped_as_optional(streams.connect(demo::peer, scheduler.now() + 100ms));
            if (scheduler.context().stop_requested()) {
                co_return demo::SessionResult{};  // Shard shutdown also stops an outstanding connect.
            }
            if (opened && *opened) {
                auto& stream = **opened;
                stream.set_deadline(scheduler.now() + 1s);
                if (auto ready = co_await stream.wait_readable(greeting.size()); !ready) {
                    co_return std::unexpected{ready.error()};
                }
                if (!std::ranges::equal(stream.unread() | std::views::join, demo::bytes(greeting))) {
                    throw std::runtime_error{"wrong greeting"};
                }
                stream.consume(greeting.size());
                auto closed = co_await stream.close();
                if (closed) {
                    std::println("attempt {} received {}", attempt, greeting);
                }
                co_return closed;
            }
            if (opened && opened->error() != aloe::stream::Error::Refused) {
                co_return std::unexpected{opened->error()};
            }
            std::println("attempt {} {}", attempt, opened ? "refused" : "timed out");
            if (attempt == attempts) {
                co_return std::unexpected{opened ? opened->error() : aloe::stream::Error::TimedOut};
            }
            co_await scheduler.schedule_after(attempt * 50ms);
        }
    }
}  // namespace

int main(int argc, char** argv) {
    const bool outage = argc == 2 && std::string_view{argv[1]} == "--outage";
    if (argc != 1 && !outage) {
        std::println(stderr, "usage: reconnecting_client [--outage]");
        return EXIT_FAILURE;
    }
    demo::Network network;
    network.outbound.set_impairment({.script = [outage](const aloe::fabric::Egress& packet) {
        return aloe::fabric::Verdict{.action = outage || packet.index == 0 ? aloe::fabric::Action::Drop
                                                                           : aloe::fabric::Action::Deliver};
    }});
    demo::Host client{network.outbound, demo::client, demo::server};
    network.venue.spawn(serve(network.venue.streams()));
    client.spawn(connect_with_retry(client.streams(), client.scheduler()));
    return network.run(client) ? EXIT_SUCCESS : EXIT_FAILURE;
}
