#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <harness.hpp>
#include <peer.hpp>
#include <runner.hpp>
#include <script.hpp>

namespace aloe::scenario {

    /// One entry of a connection's retransmission queue, its sequence numbers relative to the stack's ISN.
    struct CapturedEntry {
        std::uint32_t first = 0;
        std::uint32_t end   = 0;  ///< `first` plus the sequence space it holds, payload, SYN and FIN.
        bool reported       = false;
        bool lost           = false;
        bool lent           = false;  ///< Its packet is lent to the device.
    };

    /**
     * @brief One connection after one script line: what `tcp::Connection` and `tcp::Stack` expose for tests and
     * monitoring, under the names the design page uses (the JSON's, with `.` written `_`).
     *
     * Sequence numbers are relative to the stack's ISN and absent while it is unknown; durations are microseconds.
     */
    struct CapturedConnection {
        std::int64_t descriptor = 0;
        std::string state{};
        std::uint16_t mss              = 0;
        bool timestamps                = false;
        bool sack                      = false;
        bool window_scaling            = false;
        std::uint8_t window_shift      = 0;
        std::uint8_t peer_window_shift = 0;
        std::optional<std::uint32_t> snd_una{};
        std::optional<std::uint32_t> snd_nxt{};
        std::size_t unacknowledged   = 0;
        std::uint32_t in_flight      = 0;
        std::uint64_t delivered      = 0;
        std::size_t writable_bytes   = 0;
        std::size_t queued_segments  = 0;
        std::uint32_t reported_bytes = 0;
        std::uint32_t lost_bytes     = 0;
        std::uint32_t cwnd           = 0;
        std::optional<std::uint32_t> ssthresh{};  ///< Absent while unset, or when the policy has none.
        std::string recovery{};
        std::uint8_t duplicate_acks = 0;
        std::optional<std::int64_t> srtt{};  ///< Absent before the first sample.
        std::int64_t rto                    = 0;
        std::uint8_t retransmit_count       = 0;
        std::int64_t reordering_window      = 0;
        bool tail_probe_in_flight           = false;
        bool tail_probe_verdict_open        = false;
        bool probing                        = false;
        std::uint32_t rcv_wnd               = 0;
        std::uint32_t receive_budget        = 0;
        std::uint32_t out_of_order_segments = 0;
        std::size_t out_of_order_bytes      = 0;
        std::vector<CapturedEntry> queue{};
    };

    /// The state after one script line: the stack's pools and the connections the script holds descriptors for.
    struct CapturedLine {
        std::size_t line                 = 0;
        std::size_t nodes_available      = 0;
        std::size_t send_nodes_available = 0;
        std::size_t pending_timers       = 0;
        std::uint64_t rtt_samples        = 0;
        std::uint64_t reordering_seen    = 0;
        std::vector<CapturedConnection> connections{};
        std::vector<Unreachable> unreachable{};
    };

    /**
     * @brief The runner's observer that records the state after every script line.
     *
     * Reads only what the stack exposes for tests and monitoring. A passive open's connection appears from its
     * `accept`, when the script first holds a descriptor for it.
     */
    template <typename HarnessT>
    class BasicCapture {
    public:
        using Live = BasicRunner<HarnessT>::Live;

        explicit BasicCapture(HarnessT& harness) noexcept;

        /// Records the line: the runner calls it after each event has settled.
        void operator()(const Event& event,
                        std::span<const Live> live,
                        const Peer& peer,
                        std::span<const Unreachable> unreachable);

        [[nodiscard]] const std::vector<CapturedLine>& lines() const noexcept;

    private:
        HarnessT& harness_;
        std::vector<CapturedLine> lines_{};
    };

    using Capture                   = BasicCapture<Harness>;
    using NoCongestionCapture       = BasicCapture<NoCongestionHarness>;
    using StaticCapture             = BasicCapture<StaticHarness>;
    using StaticNoCongestionCapture = BasicCapture<StaticNoCongestionHarness>;

    extern template class BasicCapture<Harness>;
    extern template class BasicCapture<NoCongestionHarness>;
    extern template class BasicCapture<StaticHarness>;
    extern template class BasicCapture<StaticNoCongestionHarness>;

    /// The capture as one JSON document with no spaces: the script, the two policies it ran under, and one entry per
    /// line, under the names `docs/design/captured-keys.js` lists.
    [[nodiscard]] std::string to_json(std::string_view script,
                                      std::string_view congestion,
                                      std::string_view neighbours,
                                      std::span<const CapturedLine> lines);

}  // namespace aloe::scenario
