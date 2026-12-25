// A single plain HTTP request over a runtime stream. No arguments run the
// exchange locally. Supply a DPDK port and IPv4 configuration to go live.
#include <algorithm>
#include <aloe/ethdev>
#include <aloe/execution>
#include <aloe/net>
#include <aloe/runtime>
#include <aloe/stream>
#include <aloe/tcp>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <print>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <demo_network.hpp>
#include <http_options.hpp>

namespace {
    using namespace std::chrono_literals;

    // The request buffer lives through send(). The response outlives the stream
    // so output to a potentially slow terminal happens outside the shard.
    aloe::runtime::task<void> get(auto& streams,
                                  const aloe::runtime::Scheduler scheduler,
                                  const aloe::tcp::Endpoint peer,
                                  const std::string& request,
                                  std::string& reply) {
        const auto until = scheduler.now() + 5s;
        auto stream      = co_await streams.connect(peer, until);
        if (!stream) {
            using Error = aloe::stream::Error;
            switch (stream.error()) {
                case Error::NeighbourUnresolved:
                    throw std::runtime_error{"connect failed, neighbour unresolved (check the next hop)"};
                case Error::NoRoute:
                    throw std::runtime_error{"connect failed, no route"};
                case Error::Refused:
                    throw std::runtime_error{"connection refused"};
                default:
                    throw std::runtime_error{
                        std::format("connect failed (stream error {})", static_cast<int>(stream.error()))};
            }
        }
        stream->deadline(until);
        if (!(co_await stream->send(demo::bytes(request)))) {
            throw std::runtime_error{"request send failed"};
        }
        for (;;) {
            auto ready = co_await stream->readable(1);
            if (!ready) {
                if (ready.error() != aloe::stream::Error::PeerClosed) {
                    throw std::runtime_error{"response read failed"};
                }
                break;
            }
            // A TCP span may end anywhere, even in the middle of a header.
            for (const auto chunk : stream->unread()) {
                if (chunk.size() > 1024 * 1024 - reply.size()) {
                    throw std::runtime_error{"response exceeds 1 MiB"};
                }
                reply.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
            }
            stream->consume(stream->unread().size_bytes());
        }
        if (!(co_await stream->close())) {
            throw std::runtime_error{"TCP close failed"};
        }
    }

    // A local peer checks the request, then splits the reply in the middle of a header.
    aloe::runtime::task<void> serve(demo::Stack::StreamsType& streams) {
        constexpr std::string_view expected = "GET /quote HTTP/1.0\r\nHost: venue.test\r\nConnection: close\r\n\r\n";
        auto stream                         = co_await streams.accept(demo::peer.port);
        if (!stream || !(co_await stream->readable(expected.size()))) {
            throw std::runtime_error{"missing GET"};
        }
        if (!std::ranges::equal(stream->unread() | std::views::join, demo::bytes(expected))) {
            throw std::runtime_error{"unexpected request"};
        }
        stream->consume(expected.size());
        constexpr std::string_view body = "{\"symbol\":\"ALOE\",\"price\":10125}\n";
        const auto rest = std::format("Type: application/json\r\nContent-Length: {}\r\n\r\n{}", body.size(), body);
        if (!(co_await stream->send(demo::bytes("HTTP/1.0 200 OK\r\nContent-"))) ||
            !(co_await stream->acked(stream->committed())) || !(co_await stream->send(demo::bytes(rest))) ||
            !(co_await stream->close())) {
            throw std::runtime_error{"demo response failed"};
        }
    }

    bool fetch(const http::Options& options, const std::string& request, std::string& reply) {
        if (options.port.empty()) {
            demo::Network network;
            demo::Host client{network.outbound, demo::client, demo::server};
            network.venue.spawn(serve(network.venue.streams()));
            client.spawn(get(client.streams(), client.scheduler(), options.peer, request, reply));
            return network.run(client);
        }
        using Port  = aloe::ethdev::Port;
        using Stack = aloe::runtime::TcpStack<Port, aloe::tcp::NewReno, aloe::net::LearnedNeighbours>;
        aloe::ethdev::Eal eal{options.eal};
        Port port{{.name = options.port}};
        aloe::runtime::Runtime<Port, Stack> runtime{
            {.thread_hook = aloe::ethdev::register_thread}, port, options.local, aloe::tcp::TcpConfig{}};
        auto& streams = runtime.shard(0).stack().streams();
        runtime.start();
        const auto scheduler = runtime.scheduler(0);
        // Only the caller waits. The shard keeps receiving packets and running timers.
        return aloe::execution::ex::sync_wait(
                   aloe::execution::ex::starts_on(scheduler, get(streams, scheduler, options.peer, request, reply)))
            .has_value();
    }
}  // namespace

int main(int argc, char** argv) {
    try {
        http::Options options;
        if (argc == 1) {
            options.peer = demo::peer;
            options.host = "venue.test";
            options.path = "/quote";
        } else {
            auto parsed = http::parse(std::span{argv, static_cast<std::size_t>(argc)});
            if (!parsed) {
                std::println(stderr,
                             "usage: http_get [<device> <local-ip/prefix> <gateway|-> <server-ip:port> "
                             "<host> </path> [-- <EAL arguments...>]]");
                return EXIT_FAILURE;
            }
            options = std::move(*parsed);
        }
        const auto request =
            std::format("GET {} HTTP/1.0\r\nHost: {}\r\nConnection: close\r\n\r\n", options.path, options.host);
        std::string reply;
        if (!fetch(options, request, reply)) {
            std::println(stderr, "request stopped or demo failed");
            return EXIT_FAILURE;
        }
        if (!reply.starts_with("HTTP/") || !reply.contains("\r\n\r\n")) {
            std::println(stderr, "missing HTTP response headers");
            return EXIT_FAILURE;
        }
        if (std::fwrite(reply.data(), 1, reply.size(), stdout) != reply.size() || std::fflush(stdout) != 0) {
            std::println(stderr, "could not write response");
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::println(stderr, "{}", error.what());
        return EXIT_FAILURE;
    }
}
