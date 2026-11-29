#pragma once

namespace aloe::tcp::detail {

    /**
     * @brief A connection's link and network headers from `Ipv4::prebuild`, and whether they were ever built.
     *
     * When built headers stop being valid is the IP brick's to say (`Ipv4::stale`), from what the headers carry. The
     * TCP header is not part of it: it is written per segment by `TcpHeader::write`, which costs the same as a copy and
     * a patch and keeps one path for every segment kind; the option block per kind is the stack's.
     */
    template <typename Ip>
    struct FrameTemplate {
        typename Ip::Prebuilt headers{};
        bool built = false;  ///< `headers` came from `prebuild`; until then there is nothing to send them from.
    };

}  // namespace aloe::tcp::detail
