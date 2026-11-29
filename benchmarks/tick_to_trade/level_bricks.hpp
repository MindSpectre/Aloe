#pragma once

#include <aloe/ethdev>
#include <aloe/net>
#include <aloe/tcp>
#include <chrono>

#include <run_state.hpp>
#include <stamped_device.hpp>
#include <venue_peer.hpp>

namespace aloe::benchmarks {

    /// The IP brick's configuration at every level, whichever its neighbours: the stack's address, on a /24.
    [[nodiscard]] inline net::Ipv4Config stack_ip_config(const PeerConfig& peer) noexcept {
        return {.address = peer.stack_ip, .prefix = 24};
    }

    /// The static brick's neighbours, without `--arp-on-wire`: the venue's one entry, so nothing is resolved and
    /// nothing ages.
    [[nodiscard]] inline net::StaticNeighboursConfig static_venue(const PeerConfig& peer) {
        return {.entries = {{.address = peer.peer_ip, .mac = peer.peer_mac}}};
    }

    /// The learning brick's table, with `--arp-on-wire`: the venue is resolved on the wire, into an entry that outlives
    /// any run, so no refresh request lands on the hot path.
    [[nodiscard]] inline net::LearnedNeighboursConfig learned_venue() noexcept {
        return {.reachable = std::chrono::hours{24}, .expire = std::chrono::hours{48}};
    }

    /// The venue's neighbour configuration for a brick of `NeighboursT`: `static_venue` or `learned_venue`.
    template <net::IsNeighbours NeighboursT>
    [[nodiscard]] typename NeighboursT::Config venue_neighbours(const PeerConfig& peer) {
        if constexpr (NeighboursT::learns) {
            return learned_venue();
        } else {
            return static_venue(peer);
        }
    }

    /**
     * TCP's configuration at every level: the defaults, with a tail probe that waits 500 ms beyond two round trips for
     * a lone segment, the most `TcpConfig` allows, where the default waits 40 ms. The venue acknowledges an order only
     * with its next tick, where a real venue acknowledges at once or within its delayed ACK; with the default, a tick
     * round's gap above about 40 ms would draw a probe of the order, which the strict venue refuses. With 500 ms the
     * probe of a lone order falls at the retransmission timeout's moment, about 200 ms, so the tick round's `--gap` is
     * bounded by the RTO, as it was before the probe existed. The measured path runs the same code either way: the
     * probe's deadline is computed and the wheel armed once per order.
     */
    [[nodiscard]] inline tcp::TcpConfig stack_tcp_config() noexcept {
        return {.tail_probe_ack_delay = std::chrono::milliseconds{500}};
    }

    /**
     * @brief Level 0: the hand-written loop over the bricks, `examples/tcp_echo`'s loop with the application in the
     * event drain.
     *
     * Tick round: the stack listens, the peer opens; on Readable with the whole tick unread, fold it, consume it,
     * prepare, write the order, arm, commit; `tcp.flush` and `queue.flush` carry it out. Gateway round: the stack
     * connects; from the step after Connected, so the handshake's ACK leaves alone, and after each order is
     * acknowledged and the gap has passed, stamp the start, prepare, write, arm, commit. `--breakdown` stamps the
     * phases of the tick round (`Phase`); the gateway round records the Application and TcpFlush phases only. Runs on
     * the calling thread until every round is stamped or `state` stops, then checks the counters. With `inline_peer`
     * the peer's side runs inline between steps (same-core); ARP on the wire needs the peer on its own thread, since
     * the peer answers a request only while it waits for a frame. The IP brick is a static one naming the venue, or,
     * with `arp_on_wire`, a learning one.
     */
    void run_bricks(RunState& state,
                    StampedDevice<ethdev::Port>& device,
                    const PeerConfig& peer_config,
                    bool arp_on_wire,
                    VenuePeer* inline_peer);

}  // namespace aloe::benchmarks
