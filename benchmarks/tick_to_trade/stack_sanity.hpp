#pragma once

#include <aloe/loop>
#include <aloe/net>
#include <aloe/tcp>
#include <cstdint>
#include <format>
#include <string>

#include <run_state.hpp>

namespace aloe::benchmarks {

    /// Fails `state` when the stack dropped, refused or starved anything during the run, or held, reported, delayed,
    /// marked lost, probed or undid anything a clean ring never causes: a benchmark that measured garbage must say so
    /// instead of reporting it. Only the wait for ARP is allowed: `send_unresolved` on either brick, and
    /// `ip.dropped_arp_unsolicited`, which is the IP brick's rule rather than a loss.
    inline void check_stack_counters(RunState& state,
                                     const tcp::TcpCounters& tcp,
                                     const net::Ipv4Counters& ip,
                                     const loop::ShardQueueCounters& shard) {
        std::string problems;
        const auto expect_zero = [&problems](const std::uint64_t value, const char* name) {
            if (value != 0) {
                problems += std::format(" {}={}", name, value);
            }
        };
        expect_zero(tcp.icmp_errors, "tcp.icmp_errors");
        expect_zero(tcp.dropped_bad_slice, "tcp.dropped_bad_slice");
        expect_zero(tcp.dropped_bad_header, "tcp.dropped_bad_header");
        expect_zero(tcp.dropped_bad_checksum, "tcp.dropped_bad_checksum");
        expect_zero(tcp.dropped_no_connection, "tcp.dropped_no_connection");
        expect_zero(tcp.dropped_unexpected, "tcp.dropped_unexpected");
        expect_zero(tcp.dropped_duplicate, "tcp.dropped_duplicate");
        expect_zero(tcp.dropped_out_of_order, "tcp.dropped_out_of_order");
        expect_zero(tcp.dropped_out_of_window, "tcp.dropped_out_of_window");
        expect_zero(tcp.dropped_no_slot, "tcp.dropped_no_slot");
        expect_zero(tcp.dropped_no_node, "tcp.dropped_no_node");
        expect_zero(tcp.dropped_table_full, "tcp.dropped_table_full");
        expect_zero(tcp.dropped_no_route, "tcp.dropped_no_route");
        expect_zero(tcp.dropped_reset_challenged, "tcp.dropped_reset_challenged");
        expect_zero(tcp.dropped_syn_challenged, "tcp.dropped_syn_challenged");
        expect_zero(tcp.dropped_old_ack, "tcp.dropped_old_ack");
        expect_zero(tcp.dropped_time_wait, "tcp.dropped_time_wait");
        expect_zero(tcp.handshakes_refused_mss, "tcp.handshakes_refused_mss");
        expect_zero(tcp.send_refused, "tcp.send_refused");
        expect_zero(tcp.commits_refused, "tcp.commits_refused");
        expect_zero(tcp.allocation_failures, "tcp.allocation_failures");
        expect_zero(tcp.retransmits, "tcp.retransmits");
        expect_zero(tcp.arp_polls_exhausted, "tcp.arp_polls_exhausted");
        expect_zero(tcp.tx_stalls_timed_out, "tcp.tx_stalls_timed_out");
        expect_zero(tcp.tcp_retries_exhausted, "tcp.tcp_retries_exhausted");
        expect_zero(tcp.fast_retransmits, "tcp.fast_retransmits");
        expect_zero(tcp.retransmits_deferred, "tcp.retransmits_deferred");
        expect_zero(tcp.retransmits_copied, "tcp.retransmits_copied");
        expect_zero(tcp.zero_window_probes, "tcp.zero_window_probes");
        expect_zero(tcp.dropped_paws, "tcp.dropped_paws");
        expect_zero(tcp.out_of_order_held, "tcp.out_of_order_held");  // a clean ring never reorders
        expect_zero(tcp.out_of_order_released, "tcp.out_of_order_released");
        expect_zero(tcp.sack_acks_sent, "tcp.sack_acks_sent");
        expect_zero(tcp.duplicate_sacks_sent, "tcp.duplicate_sacks_sent");
        expect_zero(tcp.delayed_acks_sent, "tcp.delayed_acks_sent");
        expect_zero(tcp.duplicate_sacks_received, "tcp.duplicate_sacks_received");
        expect_zero(tcp.rack_marked, "tcp.rack_marked");
        expect_zero(tcp.lost_retransmits, "tcp.lost_retransmits");
        expect_zero(tcp.reorder_timeouts, "tcp.reorder_timeouts");
        expect_zero(tcp.reordering_seen, "tcp.reordering_seen");
        expect_zero(tcp.sack_reneging, "tcp.sack_reneging");
        // With one order in flight the probe waits until the retransmission timeout (`stack_tcp_config`): a probe is a
        // round that stalled for the RTO, a finding and not noise.
        expect_zero(tcp.tail_probes, "tcp.tail_probes");
        expect_zero(tcp.tail_probes_needless, "tcp.tail_probes_needless");
        expect_zero(tcp.tail_probe_recoveries, "tcp.tail_probe_recoveries");
        expect_zero(tcp.tail_probes_early, "tcp.tail_probes_early");
        expect_zero(tcp.undos_duplicate_sack, "tcp.undos_duplicate_sack");
        expect_zero(tcp.undos_original_ack, "tcp.undos_original_ack");
        expect_zero(ip.transmit_refused, "ip.transmit_refused");
        expect_zero(ip.dropped_short, "ip.dropped_short");
        expect_zero(ip.dropped_not_for_us, "ip.dropped_not_for_us");
        expect_zero(ip.dropped_ethertype, "ip.dropped_ethertype");
        expect_zero(ip.dropped_arp_malformed, "ip.dropped_arp_malformed");
        expect_zero(ip.dropped_arp_conflict, "ip.dropped_arp_conflict");
        expect_zero(ip.dropped_arp_static_conflict, "ip.dropped_arp_static_conflict");
        expect_zero(ip.arp_table_full, "ip.arp_table_full");
        expect_zero(ip.dropped_bad_header, "ip.dropped_bad_header");
        expect_zero(ip.dropped_bad_checksum, "ip.dropped_bad_checksum");
        expect_zero(ip.dropped_fragment, "ip.dropped_fragment");
        expect_zero(ip.dropped_protocol, "ip.dropped_protocol");
        expect_zero(ip.icmp_errors, "ip.icmp_errors");
        expect_zero(ip.dropped_icmp_error, "ip.dropped_icmp_error");
        expect_zero(ip.dropped_icmp, "ip.dropped_icmp");
        expect_zero(ip.dropped_martian, "ip.dropped_martian");
        expect_zero(ip.dropped_tcp_broadcast, "ip.dropped_tcp_broadcast");
        expect_zero(ip.send_no_route, "ip.send_no_route");
        expect_zero(ip.send_oversized, "ip.send_oversized");
        expect_zero(ip.send_refused, "ip.send_refused");
        expect_zero(shard.transmit_refused, "shard.transmit_refused");
        if (!problems.empty()) {
            state.fail("the stack's counters are not clean:" + problems);
        }
    }

}  // namespace aloe::benchmarks
