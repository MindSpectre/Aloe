#pragma once

#include <algorithm>
#include <aloe/runtime>
#include <aloe/tcp>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <print>
#include <span>
#include <string_view>

namespace echo_client {

    inline constexpr std::string_view hello = "hello from aloe\n";

    enum class Result { Pending, Failed, Echoed };

    template <typename Streams>
    aloe::runtime::task<void> run(Streams* streams, const aloe::tcp::Endpoint peer, std::atomic<Result>& result) {
        const auto bytes = std::as_bytes(std::span{hello});
        auto opened      = co_await streams->connect(peer);
        if (!opened) {
            std::println(stderr, "connect failed: stream error {}", static_cast<int>(opened.error()));
            result.store(Result::Failed);
            co_return;
        }

        auto& stream = *opened;
        if (!(co_await stream.send(bytes))) {
            result.store(Result::Failed);
            co_return;
        }
        std::size_t got = 0;
        for (;;) {
            const auto input = co_await stream.read();
            if (!input) {
                result.store(Result::Failed);
                co_return;
            }
            if (input->empty()) {
                break;
            }
            for (const auto chunk : *input) {
                if (chunk.size() > bytes.size() - got || !std::ranges::equal(chunk, bytes.subspan(got, chunk.size()))) {
                    result.store(Result::Failed);
                    co_return;
                }
                std::fwrite(chunk.data(), 1, chunk.size(), stdout);
                got += chunk.size();
            }
            stream.consume(input->size_bytes());
            if (got == bytes.size()) {
                // The peer can still send after our FIN. Validate every byte through its EOF.
                stream.shutdown_write();
            }
        }
        const auto closed = co_await stream.close();
        result.store(closed && got == bytes.size() ? Result::Echoed : Result::Failed);
    }

}  // namespace echo_client
