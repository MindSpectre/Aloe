#pragma once

#include <aloe/core>
#include <chrono>
#include <cstdint>
#include <limits>

namespace aloe::tcp::detail {

    /**
     * @brief Keepalive's state for one connection (RFC 1122 4.2.3.6; Linux's `tcp_keepalive_timer`): when a segment was
     * last heard, when the last probe went, and how many went unanswered.
     *
     * The stamp is Linux's pair of stamps in one, whose later one `keepalive_time_elapsed` reads: the last ACK that
     * passed the ACK's checks and is not below SND.UNA (`rcv_tstamp`, which `tcp_ack` writes past its jump to
     * `old_ack`) and the last in-order data held (`lrcvtime`, which `tcp_event_data_recv` writes). An old ACK inside
     * the bound moves neither. Storing it is the one thing keepalive adds to the receive path; the timer that reads it
     * is armed at Established and then only by its own expiry, never per segment. Linux's `tcp_ack` clears the count at
     * every ACK not below SND.UNA; here the next expiry clears it when the stamp is not older than the last probe,
     * which is the same count at the only moment it is read, but for in-order data with an old ACK, which moves the
     * stamp and not Linux's count: a peer that sends data is there.
     */
    class Keepalive {
    public:
        /// How long a probe the pool or the device refused waits before it is tried again, when the interval is not
        /// shorter: Linux's TCP_RESOURCE_PROBE_INTERVAL.
        static constexpr core::Duration refused_retry = std::chrono::milliseconds{500};

        /// What an expiry of the timer calls for.
        enum class Step : std::uint8_t {
            Wait,    ///< Not yet: arm for `after`.
            Probe,   ///< Send a probe, then arm for `after`, the interval.
            GiveUp,  ///< The peer is gone: the connection ends.
        };

        struct Expiry {
            Step step = Step::Wait;
            core::Duration after{};  ///< What to arm the timer for; unused for GiveUp.
        };

        /// Established: the handshake's last segment is the first one heard, and no probe is out.
        void start(const core::TimePoint now) noexcept {
            heard_  = now;
            probed_ = now;
            out_    = 0;
        }

        /// An ACK not below SND.UNA passed the ACK's checks, or in-order data was held. The store keepalive adds to the
        /// receive path.
        void heard(const core::TimePoint now) noexcept {
            heard_ = now;
        }

        /**
         * The timer ran out; `queued` says the retransmission queue holds anything, sent or waiting. In Linux's order
         * (`tcp_keepalive_timer`, tcp_timer.c:821-855): with anything queued the retransmission timer or the
         * zero-window probes are at work, so wait a whole idle period again; silent for less than `idle`, wait for the
         * rest; a segment heard since the last probe answered it, and the count is zero; then give up when `limit`
         * probes went unanswered or, with `user_timeout` set, in its place, when the silence reached it and a probe
         * went; else probe, and wait the interval.
         */
        [[nodiscard]] Expiry expire(const core::TimePoint now,
                                    const bool queued,
                                    const core::Duration idle,
                                    const core::Duration interval,
                                    const std::uint8_t limit,
                                    const core::Duration user_timeout) noexcept {
            if (queued) {
                return {.step = Step::Wait, .after = idle};
            }
            const core::Duration silent = now - heard_;
            if (silent < idle) {
                return {.step = Step::Wait, .after = idle - silent};
            }
            if (heard_ >= probed_) {
                out_ = 0;  // an answer at the probe's own stamp counts as one
            }
            const bool gone =
                user_timeout > core::Duration::zero() ? silent >= user_timeout && out_ > 0 : out_ >= limit;
            if (gone) {
                return {.step = Step::GiveUp};
            }
            return {.step = Step::Probe, .after = interval};
        }

        /// The probe `expire` asked for went: it left, or it found no next hop, and either way it is unanswered until
        /// a segment is heard. The count saturates: under a user timeout the limit does not stop the probes, and a
        /// count that wrapped to zero would read as no probe out. Where this departs from Linux, whose
        /// `__u8 icsk_probes_out` `tcp_keepalive_timer` increments with no bound, so that it wraps after 255.
        void probed(const core::TimePoint now) noexcept {
            probed_ = now;
            if (out_ < std::numeric_limits<std::uint8_t>::max()) {
                ++out_;
            }
        }

        /// Probes unanswered, as of the last expiry.
        [[nodiscard]] std::uint8_t out() const noexcept {
            return out_;
        }

    private:
        core::TimePoint heard_{};   ///< The last ACK not below SND.UNA that passed the checks, or in-order data held.
        core::TimePoint probed_{};  ///< The last probe that went; at the start, the handshake's stamp.
        std::uint8_t out_ = 0;      ///< Probes unanswered, as of the last expiry and the probes that went since.
    };

}  // namespace aloe::tcp::detail
