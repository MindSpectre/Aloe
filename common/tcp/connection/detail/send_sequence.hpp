#pragma once

#include <algorithm>
#include <aloe/wire>
#include <cstdint>
#include <limits>

#include <tcp_config.hpp>

namespace aloe::tcp::detail {

    /**
     * @brief RFC 793's send sequence variables, and the peer's MSS and window scale: what the sender numbered and what
     * the peer's ACKs told it.
     */
    struct SendSequence {
        wire::TcpSequence iss{};        ///< ISS.
        wire::TcpSequence una{};        ///< SND.UNA: everything before it reached the peer.
        wire::TcpSequence nxt{};        ///< SND.NXT: the end of sequence space submitted to the TX ring.
        wire::TcpSequence committed{};  ///< The end of sequence space assigned to data, the SYN or the FIN.
        std::uint32_t wnd = 0;          ///< SND.WND: the peer's window, from `una`.
        wire::TcpSequence wl1{};        ///< SND.WL1: last window update's sequence, bounded on a probe below.
        wire::TcpSequence wl2{};        ///< SND.WL2: its acknowledgement.
        std::uint16_t peer_mss    = default_peer_mss;
        /// The peer's window scale, zero unless both ends offered the option; at most 14.
        std::uint8_t peer_shift   = 0;
        bool fin_queued           = false;  ///< The FIN took its number, `committed - 1`; its entry carries it.
        std::uint32_t max_wnd     = 0;      ///< The largest window the peer ever offered.
        /// The sum of SND.UNA's advances since the connection became Established, the SYN's byte included for an
        /// active open, Linux's `bytes_acked`, stopping at the top of 32 bits: only its minimum with `max_wnd`, which
        /// is below 2^30, is read, so nothing is lost.
        std::uint32_t bytes_acked = 0;

        /// RFC 5961 5.2's lower bound as Linux computes it: SND.UNA less the smaller of the largest window the peer
        /// ever offered and what it has acknowledged. An ACK before it is too old to be the peer's.
        [[nodiscard]] wire::TcpSequence ack_floor() const noexcept {
            // At most `max_wnd`, so the difference fits the sequence space.
            return wire::TcpSequence{una.value - std::min(max_wnd, bytes_acked)};
        }

        /// Adds an advance of SND.UNA to `bytes_acked`, saturating where Linux's 64-bit `bytes_acked` grows on: its
        /// `tcp_ack` reads only the sum's minimum with `max_window` too, so the two bounds agree.
        void count_acked(const std::uint32_t advance) noexcept {
            constexpr std::uint32_t largest = std::numeric_limits<std::uint32_t>::max();
            bytes_acked                     = advance > largest - bytes_acked ? largest : bytes_acked + advance;
        }

        /// Numbers the SYN: `iss` is unacknowledged and the SYN takes it.
        void open(const wire::TcpSequence isn) noexcept {
            iss       = isn;
            una       = isn;
            nxt       = isn;
            committed = isn + 1;
        }

        /// Handshakes take only an ACK of the SYN, after the SYN was submitted.
        [[nodiscard]] bool acknowledges_syn(const wire::TcpSequence ack) const noexcept {
            return ack == committed && ack == nxt;
        }

        /// A window field of a segment on a synchronized connection, in bytes.
        [[nodiscard]] std::uint32_t scaled(const std::uint16_t field) const noexcept {
            return std::uint32_t{field} << peer_shift;
        }

        /// The handshake's window: SND.WND from the peer's SYN or SYN-ACK, whose field is never scaled (RFC 7323),
        /// which also sets WL1 and WL2 and raises the largest window.
        void synchronize(const wire::TcpHeader& header) noexcept {
            wnd     = header.window;
            max_wnd = std::max(max_wnd, wnd);
            wl1     = header.sequence;
            wl2     = header.acknowledgement;
        }

        /// A probe just left. If we retracted our receive edge behind WL1, even the
        /// rightmost acceptable reply would look old. Let that reply match WL1,
        /// retaining WL2 and the usual ACK checks. The probe grants no credit.
        void on_window_probe(const wire::TcpSequence receive_edge) noexcept {
            if (wnd == 0 && wl1.after(receive_edge)) {
                wl1 = receive_edge;
            }
        }

        /// RFC 793's window update rule: a newer segment, or the same one with a newer acknowledgement. The field is
        /// scaled by the peer's shift; a window that grew past the largest raises it, as Linux's
        /// `tcp_ack_update_window` raises `max_window`.
        void update_window(const wire::TcpHeader& header) noexcept {
            if (wl1.before(header.sequence) || (wl1 == header.sequence && !wl2.after(header.acknowledgement))) {
                wnd     = scaled(header.window);
                max_wnd = std::max(max_wnd, wnd);
                wl1     = header.sequence;
                wl2     = header.acknowledgement;
            }
        }

        /// Sequence space submitted to TX and not cumulatively acknowledged.
        [[nodiscard]] std::uint32_t flight() const noexcept {
            return nxt.value - una.value;
        }

        /// RFC 9293's send window test, Linux's `tcp_snd_wnd_test`: the peer's window covers a segment ending at `end`.
        [[nodiscard]] bool covers(const wire::TcpSequence end) const noexcept {
            return !end.after(una + wnd);
        }
    };

}  // namespace aloe::tcp::detail
