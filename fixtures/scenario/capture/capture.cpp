#include "capture.hpp"

#include <aloe/core>
#include <aloe/wire>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <harness.hpp>
#include <peer.hpp>
#include <runner.hpp>
#include <scenario_names.hpp>
#include <script.hpp>

namespace aloe::scenario {

    namespace {

        /// A duration in whole microseconds.
        [[nodiscard]] std::int64_t microseconds(const core::Duration duration) noexcept {
            return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
        }

        /// `sequence` relative to `base`, wrapped as packetdrill writes it.
        [[nodiscard]] std::uint32_t relative(const wire::TcpSequence sequence, const wire::TcpSequence base) noexcept {
            return static_cast<std::uint32_t>(sequence - base);
        }

        /// Writes JSON with no spaces: objects, arrays, keys and scalars, with the commas between members.
        class JsonWriter {
        public:
            void open(const char bracket) {
                separate();
                text_ += bracket;
                first_.push_back(true);
            }

            void close(const char bracket) {
                text_ += bracket;
                first_.pop_back();
            }

            void key(const std::string_view name) {
                separate();
                quoted(name);
                text_      += ':';
                after_key_  = true;
            }

            void string(const std::string_view value) {
                separate();
                quoted(value);
            }

            template <std::integral T>
            void number(const T value) {
                separate();
                if constexpr (std::same_as<T, bool>) {
                    text_ += value ? "true" : "false";
                } else {
                    text_ += std::to_string(value);
                }
            }

            void null() {
                separate();
                text_ += "null";
            }

            template <std::integral T>
            void member(const std::string_view name, const T value) {
                key(name);
                number(value);
            }

            template <std::integral T>
            void member(const std::string_view name, const std::optional<T> value) {
                key(name);
                if (value) {
                    number(*value);
                } else {
                    null();
                }
            }

            void member(const std::string_view name, const std::string_view value) {
                key(name);
                string(value);
            }

            [[nodiscard]] std::string take() && {
                return std::move(text_);
            }

        private:
            /// The comma before every member of an object or array but the first; none right after a key.
            void separate() {
                if (after_key_) {
                    after_key_ = false;
                    return;
                }
                if (!first_.empty()) {
                    if (!first_.back()) {
                        text_ += ',';
                    }
                    first_.back() = false;
                }
            }

            void quoted(const std::string_view value) {
                text_ += '"';
                for (const char c : value) {
                    switch (c) {
                        case '"':
                            text_ += "\\\"";
                            break;
                        case '\\':
                            text_ += "\\\\";
                            break;
                        default:
                            if (static_cast<unsigned char>(c) < 0x20U) {
                                text_ += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
                            } else {
                                text_ += c;
                            }
                    }
                }
                text_ += '"';
            }

            std::string text_{};
            std::vector<bool> first_{};
            bool after_key_ = false;
        };

        void write_connection(JsonWriter& json, const CapturedConnection& connection) {
            json.open('{');
            json.member("descriptor", connection.descriptor);
            json.member("state", std::string_view{connection.state});
            json.member("mss", connection.mss);
            json.member("timestamps", connection.timestamps);
            json.member("sack", connection.sack);
            json.member("window_scaling", connection.window_scaling);
            json.member("window_shift", connection.window_shift);
            json.member("peer_window_shift", connection.peer_window_shift);
            json.member("snd.una", connection.snd_una);
            json.member("snd.nxt", connection.snd_nxt);
            json.member("unacknowledged", connection.unacknowledged);
            json.member("in_flight", connection.in_flight);
            json.member("delivered", connection.delivered);
            json.member("writable_bytes", connection.writable_bytes);
            json.member("queued_segments", connection.queued_segments);
            json.member("reported_bytes", connection.reported_bytes);
            json.member("lost_bytes", connection.lost_bytes);
            json.member("cwnd", connection.cwnd);
            json.member("ssthresh", connection.ssthresh);
            json.member("recovery", std::string_view{connection.recovery});
            json.member("duplicate_acks", connection.duplicate_acks);
            json.member("srtt", connection.srtt);
            json.member("rto", connection.rto);
            json.member("retransmit_count", connection.retransmit_count);
            json.member("reordering_window", connection.reordering_window);
            json.member("tail_probe_in_flight", connection.tail_probe_in_flight);
            json.member("tail_probe_verdict_open", connection.tail_probe_verdict_open);
            json.member("probing", connection.probing);
            json.member("rcv.wnd", connection.rcv_wnd);
            json.member("receive_budget", connection.receive_budget);
            json.member("out_of_order_segments", connection.out_of_order_segments);
            json.member("out_of_order_bytes", connection.out_of_order_bytes);
            json.key("queue");
            json.open('[');
            for (const CapturedEntry& entry : connection.queue) {
                json.open('{');
                json.member("range", std::string_view{std::format("{}:{}", entry.first, entry.end)});
                json.member("reported", entry.reported);
                json.member("lost", entry.lost);
                json.member("lent", entry.lent);
                json.close('}');
            }
            json.close(']');
            json.close('}');
        }

    }  // namespace

    template <typename HarnessT>
    BasicCapture<HarnessT>::BasicCapture(HarnessT& harness) noexcept
        : harness_{harness} {
    }

    template <typename HarnessT>
    void BasicCapture<HarnessT>::operator()(const Event& event,
                                            const std::span<const Live> live,
                                            const Peer& peer,
                                            const std::span<const Unreachable> unreachable) {
        auto& tcp = harness_.tcp();
        CapturedLine captured{.line                 = event.line,
                              .nodes_available      = tcp.nodes_available(),
                              .send_nodes_available = tcp.send_nodes_available(),
                              .pending_timers       = harness_.wheel().pending(),
                              .rtt_samples          = tcp.counters().rtt_samples,
                              .reordering_seen      = tcp.counters().reordering_seen};
        captured.unreachable.assign(unreachable.begin(), unreachable.end());
        const std::optional<wire::TcpSequence> isn = peer.stack_isn();
        for (const Live& bound : live) {
            const auto& connection = *bound.connection;
            CapturedConnection record{.descriptor           = bound.descriptor,
                                      .state                = std::string{state_name(connection.state())},
                                      .mss                  = connection.payload_mss(),
                                      .timestamps           = connection.timestamps(),
                                      .sack                 = connection.sack(),
                                      .window_scaling       = connection.window_scaling(),
                                      .window_shift         = connection.window_shift(),
                                      .peer_window_shift    = connection.peer_window_shift(),
                                      .unacknowledged       = connection.unacknowledged(),
                                      .in_flight            = connection.in_flight(),
                                      .delivered            = connection.delivered(),
                                      .writable_bytes       = connection.writable_bytes(),
                                      .queued_segments      = connection.queued_segments(),
                                      .reported_bytes       = connection.reported_bytes(),
                                      .lost_bytes           = connection.lost_bytes(),
                                      .cwnd                 = connection.congestion_window(),
                                      .recovery             = std::string{recovery_name(connection.recovery_state())},
                                      .duplicate_acks       = connection.duplicate_acks(),
                                      .rto                  = microseconds(connection.rto()),
                                      .retransmit_count     = connection.retransmit_count(),
                                      .reordering_window    = microseconds(connection.reordering_window()),
                                      .tail_probe_in_flight = connection.tail_probe_in_flight(),
                                      .tail_probe_verdict_open = connection.tail_probe_verdict_open(),
                                      .probing                 = connection.probing(),
                                      .rcv_wnd                 = connection.receive_window(),
                                      .receive_budget          = connection.receive_budget(),
                                      .out_of_order_segments   = connection.out_of_order_segments(),
                                      .out_of_order_bytes      = connection.out_of_order_bytes()};
            if (isn) {
                record.snd_una = relative(connection.acknowledged(), *isn);
                record.snd_nxt = relative(connection.committed(), *isn);
            }
            if constexpr (requires { connection.congestion_state().ssthresh; }) {
                const std::uint32_t ssthresh = connection.congestion_state().ssthresh;
                if (ssthresh < std::numeric_limits<std::uint32_t>::max()) {
                    record.ssthresh = ssthresh;
                }
            }
            if (const auto srtt = connection.srtt()) {
                record.srtt = microseconds(*srtt);
            }
            for (std::size_t position = 0; position < connection.queued_segments(); ++position) {
                const auto& entry         = tcp.sent_segment(connection, position);
                const std::uint32_t first = isn ? relative(entry.first, *isn) : entry.first.value;
                record.queue.push_back(CapturedEntry{.first    = first,
                                                     .end      = first + entry.length,
                                                     .reported = entry.reported,
                                                     .lost     = entry.lost,
                                                     .lent     = entry.packet.lent()});
            }
            captured.connections.push_back(std::move(record));
        }
        lines_.push_back(std::move(captured));
    }

    template <typename HarnessT>
    const std::vector<CapturedLine>& BasicCapture<HarnessT>::lines() const noexcept {
        return lines_;
    }

    std::string to_json(const std::string_view script,
                        const std::string_view congestion,
                        const std::string_view neighbours,
                        const std::span<const CapturedLine> lines) {
        JsonWriter json;
        json.open('{');
        json.member("script", script);
        json.member("congestion", congestion);
        json.member("neighbours", neighbours);
        json.key("lines");
        json.open('[');
        for (const CapturedLine& line : lines) {
            json.open('{');
            json.member("line", line.line);
            json.key("stack");
            json.open('{');
            json.member("nodes_available", line.nodes_available);
            json.member("send_nodes_available", line.send_nodes_available);
            json.member("pending_timers", line.pending_timers);
            json.member("rtt_samples", line.rtt_samples);
            json.member("reordering_seen", line.reordering_seen);
            json.close('}');
            json.key("connections");
            json.open('[');
            for (const CapturedConnection& connection : line.connections) {
                write_connection(json, connection);
            }
            json.close(']');
            if (!line.unreachable.empty()) {
                json.key("unreachable");
                json.open('[');
                for (const auto& [descriptor, error] : line.unreachable) {
                    json.open('{');
                    json.member("descriptor", descriptor);
                    json.member("type", std::to_underlying(error.type));
                    json.member("code", error.code);
                    json.member("mtu", error.mtu);
                    json.member("reporter", error.reporter.to_string());
                    json.close('}');
                }
                json.close(']');
            }
            json.close('}');
        }
        json.close(']');
        json.close('}');
        return std::move(json).take();
    }

    template class BasicCapture<Harness>;
    template class BasicCapture<NoCongestionHarness>;
    template class BasicCapture<StaticHarness>;
    template class BasicCapture<StaticNoCongestionHarness>;

}  // namespace aloe::scenario
