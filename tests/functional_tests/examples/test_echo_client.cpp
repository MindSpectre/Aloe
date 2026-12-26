#include <aloe/runtime>
#include <atomic>
#include <expected>

#include <demo_network.hpp>
#include <gtest/gtest.h>
#include <tcp_echo_client.hpp>

namespace {
    aloe::runtime::task<demo::SessionResult> peer(demo::Stack::StreamsType& streams, const bool extra) {
        auto opened = co_await streams.accept(demo::peer.port);
        if (!opened) {
            co_return std::unexpected{opened.error()};
        }
        auto& stream = *opened;
        if (auto ready = co_await stream.wait_readable(echo_client::hello.size()); !ready) {
            co_return std::unexpected{ready.error()};
        }
        stream.consume(echo_client::hello.size());
        if (auto sent = co_await stream.send(demo::bytes(echo_client::hello)); !sent) {
            co_return std::unexpected{sent.error()};
        }

        // Force the suffix to arrive after the client has checked the entire greeting.
        const auto eof = co_await stream.read();
        if (!eof) {
            co_return std::unexpected{eof.error()};
        }
        EXPECT_TRUE(eof->empty());
        if (extra) {
            if (auto sent = co_await stream.send(demo::bytes("!")); !sent) {
                co_return std::unexpected{sent.error()};
            }
        }
        co_return co_await stream.close();
    }

    aloe::runtime::task<demo::SessionResult> client(demo::Stack::StreamsType& streams,
                                                    std::atomic<echo_client::Result>& result) {
        co_await echo_client::run(&streams, demo::peer, result);
        co_return demo::SessionResult{};
    }
}  // namespace

TEST(EchoClient, RequiresAnExactReplyThroughPeerFin) {
    for (const bool extra : {false, true}) {
        SCOPED_TRACE(extra);
        std::atomic<echo_client::Result> result{echo_client::Result::Pending};
        demo::Network network;
        demo::Host host{network.outbound, demo::client, demo::server};
        network.venue.spawn(peer(network.venue.streams(), extra));
        host.spawn(client(host.streams(), result));
        ASSERT_TRUE(network.run(host));
        EXPECT_EQ(result.load(), extra ? echo_client::Result::Failed : echo_client::Result::Echoed);
    }
}
