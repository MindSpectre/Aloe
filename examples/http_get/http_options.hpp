#pragma once

#include <algorithm>
#include <aloe/net>
#include <aloe/tcp>
#include <aloe/wire>
#include <charconv>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace http {

    struct Options {
        std::string port;
        aloe::net::Ipv4Config local;
        aloe::tcp::Endpoint peer;
        std::string_view host;
        std::string_view path;
        std::vector<std::string> eal{"http_get"};
    };

    // DNS is outside the example. The numeric destination and HTTP Host are independent.
    [[nodiscard]] inline std::optional<Options> parse(const std::span<char*> argv) {
        if (argv.size() < 7 || std::string_view{argv[1]}.empty() ||
            (argv.size() > 7 && std::string_view{argv[7]} != "--")) {
            return std::nullopt;
        }
        const auto number = [](std::string_view text, auto& value) {
            const auto* end   = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, value);
            return result.ec == std::errc{} && result.ptr == end;
        };
        const auto token = [](std::string_view text) {
            return !text.empty() && std::ranges::all_of(text, [](char c) { return c > ' ' && c <= '~'; });
        };

        Options options;
        options.port = argv[1];
        const std::string_view cidr{argv[2]};
        const auto slash   = cidr.find('/');
        const auto address = aloe::wire::Ipv4Address::parse(cidr.substr(0, slash));
        if (!address || slash == std::string_view::npos || !number(cidr.substr(slash + 1), options.local.prefix) ||
            options.local.prefix > 32) {
            return std::nullopt;
        }
        options.local.address = *address;
        if (std::string_view{argv[3]} != "-") {
            options.local.gateway = aloe::wire::Ipv4Address::parse(argv[3]);
            if (!options.local.gateway) {
                return std::nullopt;
            }
        }
        const std::string_view remote{argv[4]};
        const auto colon = remote.find(':');
        const auto ip    = aloe::wire::Ipv4Address::parse(remote.substr(0, colon));
        options.host     = argv[5];
        options.path     = argv[6];
        if (!ip || colon == std::string_view::npos || !number(remote.substr(colon + 1), options.peer.port) ||
            options.peer.port == 0 || !token(options.host) || !token(options.path) || !options.path.starts_with('/')) {
            return std::nullopt;
        }
        options.peer.address = *ip;
        if (argv.size() > 7) {
            for (const auto* arg : argv.subspan(8)) {
                options.eal.emplace_back(arg);
            }
        }
        if (options.eal.size() == 1) {
            options.eal.emplace_back("--in-memory");
            options.eal.emplace_back("--no-telemetry");
        }
        return options;
    }
}  // namespace http
