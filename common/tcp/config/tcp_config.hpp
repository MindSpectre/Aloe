#pragma once

#include <aloe/core>
#include <aloe/wire>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

#include <fixed_mtu.hpp>

namespace aloe::tcp {

    struct Endpoint {
        wire::Ipv4Address address{};
        std::uint16_t port = 0;

        friend constexpr bool operator==(const Endpoint&, const Endpoint&) noexcept = default;
    };

    /// A connection's RFC 9293 states; LISTEN is a port's (`Stack::listen`), not a connection's.
    enum class State : std::uint8_t {
        Closed,
        SynSent,
        SynReceived,
        Established,
        FinWait1,
        FinWait2,
        CloseWait,
        Closing,
        LastAck,
        TimeWait,  ///< After a close this side began, for `TcpConfig::time_wait`; appended, so no value moves.
    };

    /// Where a connection's loss recovery stands (`Connection::recovery_state`).
    enum class RecoveryState : std::uint8_t {
        Open,      ///< Nothing is known lost.
        Recovery,  ///< From the first entry marked lost to the ACK that covers what was sent by then.
        Loss,      ///< After an expiry of the retransmission timer, to the ACK that covers what was sent by then.
    };

    enum class ConnectError : std::uint8_t {
        TableFull,    ///< No free connection slot, or no retransmission-queue node for the SYN.
        NoPort,       ///< The ephemeral range has no free port that lands on this queue.
        Unplaceable,  ///< The reply queue is unknown, or fixed to a different queue.
        NoRoute,      ///< No next hop: off the subnet with no gateway, or outside a static IP brick's table.
    };

    enum class ListenError : std::uint8_t {
        InUse,      ///< Already listening on that port.
        TableFull,  ///< Every listener slot is taken.
    };

    /// The peer's MSS when its SYN carried no option: RFC 1122's default.
    inline constexpr std::uint16_t default_peer_mss = 536;

    /// The lowest `TcpConfig::min_peer_mss` allowed, and its default: Linux's TCP_MIN_SND_MSS, forty bytes of options
    /// and eight of data.
    inline constexpr std::uint16_t smallest_min_peer_mss = 48;

    struct TcpConfig {
        std::size_t connections      = 1024;  ///< Slots per shard.
        std::size_t listeners        = 8;
        /// Packets one connection may hold, in order and out of order together; the default window is half of what
        /// they hold at `payload_mss()`.
        std::size_t receive_segments = 512;
        std::uint32_t receive_window =
            0;  ///< The byte window when set, capped at what the slots hold; zero is half of what they hold.
        std::size_t receive_pool          = 2048;  ///< Shared nodes for in-order overflow and out-of-order packets.
        /// In-order nodes per connection slot, used before the shared pool. Zero shares all nodes.
        std::size_t receive_reserved      = 1;
        /// Hard cap on queued data segments per connection: the send cap. The FIN may take one entry beyond it.
        std::size_t send_segments         = 32;
        std::size_t send_pool             = 2048;   ///< Shared retransmission-queue nodes per shard.
        std::uint16_t ephemeral_first     = 32768;  ///< `connect`'s local ports, inclusive.
        std::uint16_t ephemeral_last      = 60999;
        core::Duration rto_initial        = std::chrono::seconds{1};  ///< The RTO before the first round-trip sample.
        core::Duration rto_min            = std::chrono::milliseconds{200};  ///< Linux's TCP_RTO_MIN.
        core::Duration rto_max            = std::chrono::seconds{120};       ///< Linux's TCP_RTO_MAX.
        std::uint8_t retries              = 5;  ///< SYN and SYN-ACK retransmits before TimedOut.
        /// Data and FIN retransmits since the last ACK of new data, or unanswered zero-window probes and resends into
        /// the peer's closed window since the last acceptable ACK, before TimedOut.
        std::uint8_t data_retries         = 15;
        /// Submitted RTO resends or probe timer expiries before a released connection is given up; the
        /// smaller of it and `data_retries` applies. Linux's tcp_orphan_retries, as a count.
        std::uint8_t released_retries     = 8;
        /// The least a released connection waits in FinWait2 for the peer's FIN; the wait is the larger of it and 3.5
        /// times the RTO. Linux's tcp_fin_timeout.
        core::Duration fin_wait2_timeout  = std::chrono::seconds{60};
        /// How long a connection stays in TimeWait after a close this side began. Linux's TCP_TIMEWAIT_LEN; RFC 9293
        /// says 2 MSL, four minutes.
        core::Duration time_wait          = std::chrono::seconds{60};
        /// Keepalive (RFC 1122 4.2.3.6, as Linux's `tcp_keepalive_timer` does it): the silence, since the last ACK not
        /// below SND.UNA that passed the ACK's checks or in-order data held, before the first probe; zero, the default,
        /// is off. Where this departs from RFC 1122 4.2.3.6: keepalive is switched for every connection of the stack,
        /// by the author's decision, where the application "MUST be able to turn them on or off for each TCP
        /// connection"; and it has no default of two hours, Linux's TCP_KEEPALIVE_TIME, a choice made when the life
        /// cycle was built: this field is the switch, and a deployment that turns keepalive on names its idle time.
        core::Duration keepalive_idle     = core::Duration::zero();
        core::Duration keepalive_interval = std::chrono::seconds{75};  ///< Between probes. Linux's TCP_KEEPALIVE_INTVL.
        /// Unanswered probes before the connection ends with a RST and TimedOut; with `user_timeout` set, that decides
        /// instead, as in Linux. Linux's TCP_KEEPALIVE_PROBES.
        std::uint8_t keepalive_probes     = 9;
        core::Duration user_timeout =
            core::Duration::zero();  ///< RFC 5482: unacknowledged this long ends the connection; zero is off.
        bool timestamps     = true;  ///< Offer and use RFC 7323 timestamps.
        bool sack           = true;  ///< Offer and use SACK-permitted: report what is held, and what arrived twice.
        bool window_scaling = true;  ///< Offer and use RFC 7323 window scaling.
        core::Duration delayed_ack = core::Duration::zero();  ///< How long an ACK for in-order data may wait; zero
                                                              ///< sends it at the flush of the same tick.
        core::Duration tail_probe_ack_delay =
            std::chrono::milliseconds{40};    ///< What a tail probe waits beyond two round trips when one segment is in
                                              ///< flight: the peer's delayed ACK. Linux uses its minimum RTO.
        std::uint8_t retransmit_defers  = 1;  ///< Deferred resends of one segment before the copy fallback.
        core::Duration unresolved_retry = std::chrono::milliseconds{10};  ///< Interval between ARP polls.
        std::uint16_t unresolved_polls = 300;  ///< Polls before NeighbourUnresolved: 3 s by default, Linux's ARP bound.
        core::Duration tx_retry        = std::chrono::milliseconds{1};  ///< Retry a queued send blocked locally.
        /// From the first TX stall, including later ARP waits. Also the grace period for a released final ACK.
        core::Duration tx_timeout      = std::chrono::seconds{1};

        /// The least time between two answers that go through the limiter, per connection (RFC 5961 section 7):
        /// challenge ACKs, and the ACK for a refused segment that occupies no sequence space or carries a SYN. Zero
        /// sends every one. Linux's `tcp_invalid_ratelimit`.
        core::Duration challenge_ack_interval = std::chrono::milliseconds{500};

        /// The least MSS a peer may have, stated in its SYN or SYN-ACK or, without the option, RFC 1122's 536
        /// (`default_peer_mss`): a handshake with a peer below it is refused, passive or active. Linux's
        /// `tcp_min_snd_mss`, which raises such an MSS to the floor instead. From 48 to the stack's own MSS.
        std::uint16_t min_peer_mss = smallest_min_peer_mss;

        /// Throws std::invalid_argument naming the first rule broken; `max_l4_size` is the IP brick's and `resolution`
        /// the timer wheel's. Returns the config, so a constructor validates it before sizing anything from it.
        [[nodiscard]] const TcpConfig& validate(const std::uint16_t max_l4_size,
                                                const core::Duration resolution) const {
            if (connections == 0 || listeners == 0 || receive_segments == 0 || receive_pool == 0) {
                throw std::invalid_argument{
                    "TcpConfig: connections, listeners, receive_segments and receive_pool must be positive"};
            }
            if (receive_reserved > receive_segments || receive_segments - receive_reserved > receive_pool) {
                throw std::invalid_argument{
                    "TcpConfig: receive_segments must be between receive_reserved and receive_reserved + receive_pool"};
            }
            // NodePool uses 32-bit indices. Check the total before multiplying by the number of slots.
            constexpr std::size_t max_nodes = std::numeric_limits<std::uint32_t>::max() - 1U;
            if (receive_pool > max_nodes || receive_reserved > (max_nodes - receive_pool) / connections) {
                throw std::invalid_argument{"TcpConfig: too many shared and reserved receive nodes"};
            }
            if (receive_window > (65535U << 14U)) {
                throw std::invalid_argument{"TcpConfig: receive_window must not exceed 65535 << 14"};
            }
            if (delayed_ack < core::Duration::zero() || delayed_ack > std::chrono::milliseconds{500} ||
                (delayed_ack > core::Duration::zero() && delayed_ack < resolution)) {
                throw std::invalid_argument{"TcpConfig: delayed_ack must be zero, or between the timer wheel's "
                                            "resolution and 500 ms"};
            }
            if (tail_probe_ack_delay < core::Duration::zero() ||
                tail_probe_ack_delay > std::chrono::milliseconds{500}) {
                throw std::invalid_argument{"TcpConfig: tail_probe_ack_delay must be between zero and 500 ms"};
            }
            if (send_segments == 0 || send_pool <= connections) {
                throw std::invalid_argument{
                    "TcpConfig: send_segments must be positive and send_pool must exceed connections"};
            }
            if (connections > (std::size_t{1} << 30U)) {
                throw std::invalid_argument{"TcpConfig: too many connections for a 32-bit index"};
            }
            if (ephemeral_first == 0 || ephemeral_first > ephemeral_last) {
                throw std::invalid_argument{"TcpConfig: the ephemeral range must be non-empty and exclude port 0"};
            }
            if (tx_retry <= core::Duration::zero() || tx_timeout <= core::Duration::zero() ||
                unresolved_retry <= core::Duration::zero() || tx_retry > core::Duration::max() / 4 ||
                tx_timeout > core::Duration::max() / 4 || unresolved_retry > core::Duration::max() / 4) {
                throw std::invalid_argument{"TcpConfig: tx_retry, tx_timeout and unresolved_retry must be positive and "
                                            "fit a quarter of core::Duration"};
            }
            if (rto_min <= core::Duration::zero() || rto_min < resolution) {
                throw std::invalid_argument{
                    "TcpConfig: rto_min must be positive and at least the timer wheel's resolution"};
            }
            if (rto_min > rto_initial || rto_initial > rto_max) {
                throw std::invalid_argument{"TcpConfig: rto_min <= rto_initial <= rto_max must hold"};
            }
            if (rto_max.count() > core::Duration::max().count() / 4) {
                throw std::invalid_argument{"TcpConfig: rto_max must fit a quarter of core::Duration"};
            }
            if (user_timeout < core::Duration::zero() || user_timeout > core::Duration::max() / 4) {
                throw std::invalid_argument{
                    "TcpConfig: user_timeout must not be negative and must fit a quarter of core::Duration"};
            }
            if (retries == 0 || data_retries == 0) {
                throw std::invalid_argument{"TcpConfig: retries and data_retries must be positive"};
            }
            // Not held against data_retries: the smaller applies, so lowering data_retries alone stays valid.
            if (released_retries == 0) {
                throw std::invalid_argument{"TcpConfig: released_retries must be positive"};
            }
            if (fin_wait2_timeout <= core::Duration::zero() || fin_wait2_timeout < resolution ||
                fin_wait2_timeout > core::Duration::max() / 4) {
                throw std::invalid_argument{"TcpConfig: fin_wait2_timeout must be positive, at least the timer wheel's "
                                            "resolution and fit a quarter of core::Duration"};
            }
            // No switch turns the wait off: zero is refused, as anything below the wheel's tick.
            if (time_wait <= core::Duration::zero() || time_wait < resolution ||
                time_wait > core::Duration::max() / 4) {
                throw std::invalid_argument{"TcpConfig: time_wait must be positive, at least the timer wheel's "
                                            "resolution and fit a quarter of core::Duration"};
            }
            // Zero is off; the interval and the count are checked whether keepalive is on or not.
            if (keepalive_idle < core::Duration::zero() ||
                (keepalive_idle > core::Duration::zero() && keepalive_idle < resolution) ||
                keepalive_idle > core::Duration::max() / 4) {
                throw std::invalid_argument{"TcpConfig: keepalive_idle must be zero, or at least the timer wheel's "
                                            "resolution and fit a quarter of core::Duration"};
            }
            if (keepalive_interval <= core::Duration::zero() || keepalive_interval < resolution ||
                keepalive_interval > core::Duration::max() / 4) {
                throw std::invalid_argument{"TcpConfig: keepalive_interval must be positive, at least the timer "
                                            "wheel's resolution and fit a quarter of core::Duration"};
            }
            if (keepalive_probes == 0) {
                throw std::invalid_argument{"TcpConfig: keepalive_probes must be positive"};
            }
            if (data_retries >= 63) {
                throw std::invalid_argument{"TcpConfig: data_retries must be below 63"};
            }
            if (unresolved_polls == 0) {
                throw std::invalid_argument{"TcpConfig: unresolved_polls must be positive"};
            }
            if (challenge_ack_interval < core::Duration::zero()) {
                throw std::invalid_argument{"TcpConfig: challenge_ack_interval must not be negative"};
            }
            // Bounds the longest handshake delay, rto_initial * 2^retries, and the whole schedule, rto_initial *
            // (2^(retries+1) - 1), to a quarter of core::Duration's range, so no deadline now + delay can overflow;
            // the doubling itself stops at rto_max.
            if (retries >= 63 || rto_initial.count() > (core::Duration::max().count() / 4) >> retries) {
                throw std::invalid_argument{"TcpConfig: rto_initial doubled retries times must fit core::Duration"};
            }
            const std::uint16_t local_mss = FixedMtu::advertised_mss(max_l4_size);
            if (local_mss == 0) {
                throw std::invalid_argument{"TcpConfig: the MTU leaves no room for a TCP segment"};
            }
            if (min_peer_mss < smallest_min_peer_mss || min_peer_mss > local_mss) {
                throw std::invalid_argument{"TcpConfig: min_peer_mss must be at least 48 and at most the stack's MSS"};
            }
            return *this;
        }
    };

}  // namespace aloe::tcp
