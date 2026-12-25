#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/wire>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include <detail/node_pool.hpp>
#include <detail/sent_segment_pool.hpp>

namespace aloe::tcp::detail {

    /**
     * @brief A connection's retransmission queue: every segment that occupies sequence space, SYN, SYN-ACK, data or
     * FIN, oldest first, from its first transmission until an ACK covers it; what the ACKs delivered; and the
     * scoreboard on its entries.
     *
     * The entries are nodes of the shard's pool, passed in. Once the connection is synchronized one node is set aside
     * for its FIN (`reserve_fin`), so a close never finds the pool empty, as Linux's FIN takes memory its accounting
     * cannot refuse; the end of a connection that never closed gives it back (`drop`).
     *
     * The scoreboard is two marks on the entries, reported received by a SACK block and lost, and the totals the rest
     * reads: the bytes and the segments reported received, the bytes lost and not resent since, and the highest
     * sequence the peer acknowledged either way. The byte totals count what no cumulative ACK has covered of each
     * marked entry: all of it, but for the acknowledged front of a head acknowledged in part, which SND.NXT - SND.UNA
     * no longer counts either. Every mark is set and cleared here, and every change to an entry's length goes through
     * here and takes off only an acknowledged front, so the totals stay those sums. An entry reported received keeps
     * its packet and its place until a cumulative ACK frees it.
     *
     * A lost mark owes a resend, and the queue keeps where that resend stands, per entry: whether one was tried since
     * the mark was set, and whether it waits for a packet the device still holds, with the number of entries that
     * wait. A wait ends with the mark, when a resend leaves, a block reports the entry or a cumulative ACK frees it,
     * and a new mark starts untried, so neither outlives what it describes.
     */
    template <device::IsPacket Packet, bool TrackIcmp = true>
    class RetransmissionQueue {
    public:
        using Pool  = SentSegmentPool<Packet, TrackIcmp>;
        using Entry = SentSegment<Packet, TrackIcmp>;

        /// Whole entries freed from the head by one ACK. The newest entry supplies both
        /// delivered_at_send and app_limited from enqueue time, even after a retransmission.
        struct Freed {
            std::uint32_t length = 0;      ///< Sequence space freed.
            bool resent          = false;  ///< Some entry freed left other than exactly once: no sample from it (Karn).
            core::TimePoint sent{};        ///< The oldest entry freed: its last transmission.
            core::TimePoint newest_sent{};            ///< The newest entry freed: its last transmission.
            std::uint64_t delivered_at_send = 0;      ///< Delivery total when the newest freed entry was queued.
            bool app_limited                = false;  ///< The newest entry freed: its send left window unused.

            /// Fold whole entries in sequence order before returning their nodes to the pool.
            /// RTT sampling uses the oldest entry's last send and checks every transmission count.
            /// The delivery sample follows the last entry, including one reported by SACK.
            [[nodiscard]] Freed including(const Entry& entry) const noexcept {
                return Freed{.length            = length + entry.length,
                             .resent            = resent || entry.transmits != 1,
                             .sent              = length == 0 ? entry.sent : sent,
                             .newest_sent       = entry.sent,
                             .delivered_at_send = entry.delivered_at_send,
                             .app_limited       = entry.app_limited};
            }
        };

        /// What one block did to the entries.
        struct Reported {
            std::uint32_t bytes = 0;  ///< Sequence space newly marked received.
            bool reordering = false;  ///< It newly reported a never-resent entry below the highest already reported.
        };

        /// What the first block of a SACK option is (`duplicate_report`).
        enum class DuplicateReport : std::uint8_t {
            None,         ///< No duplicate report, or one longer than the largest window the peer offered.
            Disbelieved,  ///< A duplicate report, counted, that the count refuses: more reported than ever resent.
            Believed,     ///< A duplicate report, counted and believed.
        };

        [[nodiscard]] bool empty() const noexcept {
            return chain_.empty();
        }

        [[nodiscard]] std::uint32_t size() const noexcept {
            return chain_.count;
        }

        /// The oldest entry's node; `no_node` when empty.
        [[nodiscard]] std::uint32_t head() const noexcept {
            return chain_.head;
        }

        /// The newest entry's node; `no_node` when empty.
        [[nodiscard]] std::uint32_t tail() const noexcept {
            return chain_.tail;
        }

        /// The entry at `position`, 0 the head.
        [[nodiscard]] const Entry& at(const Pool& pool, const std::size_t position) const noexcept {
            assert(position < chain_.count && "past the tail of the retransmission queue");
            std::uint32_t index = chain_.head;
            for (std::size_t step = 0; step < position; ++step) {
                index = pool.node(index).next;
            }
            return pool.node(index);
        }

        /// A segment the peer can acknowledge is out: the head left at least once. A head that never left, held for the
        /// peer's window or the next hop, has nothing in flight; entries leave in order, so no later one left before
        /// it.
        [[nodiscard]] bool in_flight(const Pool& pool) const noexcept {
            return !chain_.empty() && pool.node(chain_.head).transmits > 0;
        }

        /// Fill the blank node in place before linking it. On exhaustion the initializer never runs.
        template <std::invocable<Entry&> Init>
        [[nodiscard]] std::optional<std::uint32_t> emplace(Pool& pool, Init&& init) noexcept {
            return link(pool, pool.acquire(), std::forward<Init>(init));
        }

        /// An existing entry can also carry a prepared frame and retransmission state.
        [[nodiscard]] std::optional<std::uint32_t> push(Pool& pool, Entry&& entry) noexcept {
            return emplace(pool, [&entry](Entry& node) noexcept { node = std::move(entry); });
        }

        /// The FIN spends the reservation. Only a FIN may use this slot when the shared pool is empty.
        template <std::invocable<Entry&> Init>
        [[nodiscard]] std::optional<std::uint32_t> emplace_fin(Pool& pool, Init&& init) noexcept {
            assert(fin_reserved_ && "a FIN without the node set aside for it");
            return link(pool,
                        std::exchange(fin_reserved_, false) ? pool.acquire_reserved() : pool.acquire(),
                        std::forward<Init>(init));
        }

        /// Sets a node aside for the FIN; false when none is free.
        [[nodiscard]] bool reserve_fin(Pool& pool) noexcept {
            fin_reserved_ = pool.reserve();
            return fin_reserved_;
        }

        /// Takes back the tail `push` just linked; `previous` is the tail before it. Its packet goes with it.
        void pop_back(Pool& pool, const std::uint32_t previous) noexcept {
            pool.release_back(chain_, previous);
        }

        /**
         * Frees every entry from the head that `ack` covers whole and returns what it freed; an entry covered in part
         * stays whole, trimmed only if it is resent. Each entry it reaches is reconciled first, so a copy that came
         * back leaves its range. `each(entry)` runs for every entry it frees that no block reported, before the free.
         * The totals lose what `ack` covers of the marked entries: the whole of those it frees, the front of one it
         * covers in part. What `ack` covers past `una`, less the SYN and FIN of the entries freed and less what blocks
         * already reported, counts as delivered, a part of an entry included. The packets of a freed entry go back now
         * or when the device returns them. Called before SND.UNA moves.
         */
        template <std::invocable<const Entry&> Each>
        [[nodiscard, gnu::always_inline]] Freed
        acknowledge(Pool& pool, const wire::TcpSequence ack, const wire::TcpSequence una, Each&& each) noexcept {
#if !defined(ALOE_TEST_GENERAL_ACKS)
            if (chain_.count == 1) [[likely]] {
                const Entry& front = pool.node(chain_.head);
                if (can_retire_single(front, ack, una)) [[likely]] {
                    each(front);
                    const Freed single = Freed{}.including(front);
                    record_ack(ack, front.payload);
                    pool.release_front(chain_);
                    return single;
                }
            }
#endif
            return acknowledge_range(pool, ack, una, each);
        }

        /// A transmission of `entry` left: stamped, and on the queue too when it carries payload. A resend, the second
        /// transmission or later, is counted for `duplicate_report`.
        void sent(Entry& entry, const core::TimePoint now) noexcept {
            entry.stamp(now);
            if (entry.resent()) {
                ++resent_segments_;
            }
            if (entry.payload > 0) {
                last_data_send_ = now;
            }
        }

        /**
         * Marks every entry `block` covers whole as received, and calls `each(entry)` for every entry newly marked,
         * before the mark. An entry covered in part is left alone, as Linux's `tcp_match_skb_to_sack` leaves a buffer
         * of one segment; so is one that never left, which the peer cannot hold. An entry marked received stops being
         * lost, and a resend of it that waited for its packet is moot. Its mark prevents further delivery
         * credit until the entry is freed or reneging clears the mark. The caller judged the block valid
         * (`AckProcessor`).
         */
        template <std::invocable<const Entry&> Each>
        [[nodiscard]] Reported report(Pool& pool, const wire::TcpSackBlock& block, Each&& each) noexcept {
            Reported reported{};
            const std::optional<wire::TcpSequence> highest = highest_reported();
            for (std::uint32_t index = chain_.head; index != no_node;) {
                Entry& entry = pool.node(index);
                index        = entry.next;
                if (!entry.first.before(block.end)) {
                    break;  // oldest first: no later entry starts inside the block
                }
                const wire::TcpSequence end = entry.first + entry.length;
                if (entry.reported || entry.transmits == 0 || entry.first.before(block.first) || end.after(block.end)) {
                    continue;
                }
                each(std::as_const(entry));
                // Linux's `tcp_sacktag_one`: an original that fills a hole below the highest reported was reordered.
                reported.reordering =
                    reported.reordering || (!entry.resent() && highest && entry.first.before(*highest));
                const std::uint32_t remaining = outstanding(entry, acknowledged_);
                if (std::exchange(entry.lost, false)) {
                    lost_bytes_ -= remaining;
                }
                if (std::exchange(entry.waiting, false)) {
                    --waiting_segments_;
                }
                entry.reported   = true;
                reported_edge_   = reported_segments_ == 0 ? end : later(reported_edge_, end);
                reported_bytes_ += remaining;
                ++reported_segments_;
                delivered_     += entry.payload;
                reported.bytes += remaining;
            }
            return reported;
        }

        /**
         * RFC 2883 as Linux reads it (`tcp_check_dsack`, `tcp_dsack_seen`): `first` is a duplicate report when it
         * starts below `ack`, or `second` contains it. None when it is not one, is reversed, or is longer than
         * `max_window`, Linux's first test; such a report is not counted. Every other report counts toward what the
         * peer reported, as `tcp_dsack_seen` counts it: one segment, or its length in segments of `mss` rounded up.
         * Then it is believed unless the peer has by now reported more duplicate segments than this queue ever resent,
         * Linux's second test. It reads the option alone, so it holds with nothing outstanding.
         */
        [[nodiscard]] DuplicateReport duplicate_report(const wire::TcpSackBlock& first,
                                                       const std::optional<wire::TcpSackBlock>& second,
                                                       const wire::TcpSequence ack,
                                                       const std::uint32_t max_window,
                                                       const std::uint16_t mss) noexcept {
            const bool contained = second && !first.first.before(second->first) && !first.end.after(second->end);
            if ((!first.first.before(ack) && !contained) || !first.first.before(first.end)) {
                return DuplicateReport::None;
            }
            const auto length = static_cast<std::uint32_t>(first.end - first.first);
            if (length > max_window) {
                return DuplicateReport::None;
            }
            duplicate_segments_ += length > mss && mss > 0 ? (length + mss - 1) / mss : 1;
            return duplicate_segments_ <= resent_segments_ ? DuplicateReport::Believed : DuplicateReport::Disbelieved;
        }

        /// `block` names, whole, a queued entry that was resent and is marked received.
        [[nodiscard]] bool names_reported_resend(const Pool& pool, const wire::TcpSackBlock& block) const noexcept {
            for (std::uint32_t index = chain_.head; index != no_node;) {
                const Entry& entry = pool.node(index);
                index              = entry.next;
                if (!entry.first.before(block.end)) {
                    return false;
                }
                if (entry.reported && entry.resent() && !entry.first.before(block.first) &&
                    !(entry.first + entry.length).after(block.end)) {
                    return true;
                }
            }
            return false;
        }

        /// Nothing for an entry reported or already lost. A new mark has had no resend tried, and a resend the last
        /// one owed is out no more.
        void mark_lost(Pool& pool, const std::uint32_t index) noexcept {
            Entry& entry = pool.node(index);
            if (entry.reported || entry.lost) {
                return;
            }
            entry.lost        = true;
            entry.tried       = false;
            entry.resend_out  = false;
            lost_bytes_      += outstanding(entry, acknowledged_);
        }

        /// A resend of it left: it is lost no more, and waits no more. When it was marked lost, the resend that left is
        /// the one the mark owed: it is out (`SentSegment::resend_out`), and an episode has resent the entry
        /// (`SentSegment::mark_resent`); a tail probe's, of an entry not marked, is neither.
        void clear_lost(Pool& pool, const std::uint32_t index) noexcept {
            if (Entry& entry = pool.node(index); std::exchange(entry.lost, false)) {
                lost_bytes_        -= outstanding(entry, acknowledged_);
                entry.resend_out    = true;
                entry.mark_resent   = true;
                entry.resend_first  = entry.transmitted_range().first;
            }
            clear_waiting(pool, index);
        }

        /// A resend of it is being tried: the first since it was marked lost is the one the resend pass counts.
        void mark_tried(Pool& pool, const std::uint32_t index) noexcept {
            core::force_non_static(this);
            pool.node(index).tried = true;
        }

        /// Its resend found the packet lent and waits for the flush.
        void mark_waiting(Pool& pool, const std::uint32_t index) noexcept {
            if (!std::exchange(pool.node(index).waiting, true)) {
                ++waiting_segments_;
            }
        }

        /// Its resend waits no more: the packet is back, or a copy goes in its place.
        void clear_waiting(Pool& pool, const std::uint32_t index) noexcept {
            if (std::exchange(pool.node(index).waiting, false)) {
                --waiting_segments_;
            }
        }

        /// Some entry's resend waits for its packet.
        [[nodiscard]] bool waiting() const noexcept {
            return waiting_segments_ > 0;
        }

        /// `SentSegment::reconcile` on the entry at `index`. A copy that came back first shrinks the entry to the
        /// copy's range, by a front a cumulative ACK had covered when the copy left; the totals count none of it.
        void reconcile(Pool& pool, const std::uint32_t index) noexcept {
            Entry& entry                                   = pool.node(index);
            [[maybe_unused]] const wire::TcpSequence first = entry.first;
            entry.reconcile();
            assert((entry.first == first || (acknowledged_ && !entry.first.after(*acknowledged_))) &&
                   "a copy starts at or below SND.UNA");
        }

        /// `SentSegment::trim_to` on the entry at `index`: the front `una` acknowledged goes, which the totals count
        /// none of.
        void trim_to(Pool& pool, const std::uint32_t index, const wire::TcpSequence una) noexcept {
            assert((acknowledged_ && !una.after(*acknowledged_)) && "only what a cumulative ACK covered is trimmed");
            pool.node(index).trim_to(una);
        }

        /// An undo: no entry is lost, and none waits to be resent.
        void clear_all_lost(Pool& pool) noexcept {
            for (std::uint32_t index = chain_.head; index != no_node; index = pool.node(index).next) {
                pool.node(index).lost    = false;
                pool.node(index).waiting = false;
            }
            lost_bytes_       = 0;
            waiting_segments_ = 0;
        }

        /// On reneging the highest sequence falls back to the cumulative ACK. Preserve delivery
        /// credit already counted, even though clearing the marks permits a later report to add it again.
        void clear_all_reported(Pool& pool) noexcept {
            for (std::uint32_t index = chain_.head; index != no_node; index = pool.node(index).next) {
                pool.node(index).reported = false;
            }
            reported_bytes_    = 0;
            reported_segments_ = 0;
        }

        /// The lowest entry marked lost; `no_node` when none, which costs no walk: every entry occupies sequence
        /// space, a SYN and a FIN one number each, and one covered whole by a cumulative ACK is freed, so a lost entry
        /// always counts at least one byte in `lost_bytes()` and the total is zero exactly when none is marked.
        [[nodiscard]] std::uint32_t first_lost(const Pool& pool) const noexcept {
            if (lost_bytes_ == 0) {
                return no_node;
            }
            for (std::uint32_t index = chain_.head; index != no_node; index = pool.node(index).next) {
                if (pool.node(index).lost) {
                    return index;
                }
            }
            assert(false && "the lost total counts an entry that is marked lost");
            return no_node;
        }

        /// The resends a lost mark owed that are out, their entries neither reported nor acknowledged: Linux's
        /// `retrans_out`. Walks the queue on a partial ACK that answered an original.
        [[nodiscard]] std::uint32_t resends_out(const Pool& pool) const noexcept {
            std::uint32_t out = 0;
            for (std::uint32_t index = chain_.head; index != no_node; index = pool.node(index).next) {
                if (const Entry& entry = pool.node(index); entry.resend_out && !entry.reported) {
                    ++out;
                }
            }
            return out;
        }

        /// Some entry neither reported nor acknowledged was resent by an episode, out or marked lost again since
        /// (`SentSegment::mark_resent`): Linux's `tcp_any_retrans_done`, which reads `retrans_out` and the head's
        /// `TCPCB_EVER_RETRANS`. A tail probe's second transmission alone is no episode's resend and counts for
        /// nothing. Walks the queue as an episode ends.
        [[nodiscard]] bool resent_unacknowledged(const Pool& pool) const noexcept {
            for (std::uint32_t index = chain_.head; index != no_node; index = pool.node(index).next) {
                if (const Entry& entry = pool.node(index); entry.mark_resent && !entry.reported) {
                    return true;
                }
            }
            return false;
        }

        /// The first entry whose resend waits for its packet with no lost mark that owes it: a tail probe's, since
        /// every other resend is of an entry marked lost. `no_node` when none, with no walk while no entry waits.
        [[nodiscard]] std::uint32_t first_waiting_unmarked(const Pool& pool) const noexcept {
            if (waiting_segments_ == 0) {
                return no_node;
            }
            for (std::uint32_t index = chain_.head; index != no_node; index = pool.node(index).next) {
                if (const Entry& entry = pool.node(index); entry.waiting && !entry.lost) {
                    return index;
                }
            }
            return no_node;
        }

        /// The newest entry that was transmitted: the tail, or the entry before a FIN that waits for the window.
        [[nodiscard]] std::uint32_t last_sent(const Pool& pool) const noexcept {
            std::uint32_t last = no_node;
            for (std::uint32_t index = chain_.head; index != no_node; index = pool.node(index).next) {
                if (pool.node(index).transmits > 0) {
                    last = index;
                }
            }
            return last;
        }

        [[nodiscard]] bool head_reported(const Pool& pool) const noexcept {
            return !chain_.empty() && pool.node(chain_.head).reported;
        }

        [[nodiscard]] std::uint32_t reported_bytes() const noexcept {
            return reported_bytes_;
        }

        [[nodiscard]] std::uint32_t reported_segments() const noexcept {
            return reported_segments_;
        }

        [[nodiscard]] std::uint32_t lost_bytes() const noexcept {
            return lost_bytes_;
        }

        /// The highest sequence the peer acknowledged either way; nothing before a report or an ACK. While no entry is
        /// reported received it is the last cumulative ACK, as Linux's `tcp_highest_sack_seq` falls back to SND.UNA.
        [[nodiscard]] std::optional<wire::TcpSequence> highest_reported() const noexcept {
            return reported_segments_ > 0 ? std::optional{reported_edge_} : acknowledged_;
        }

        /// What is in flight of `flight`: less what is reported received, less what is lost and not resent. The totals
        /// count nothing a cumulative ACK covered, so they never pass what `flight` counts of the marked entries; the
        /// floor at zero only guards a `flight` that is not SND.NXT - SND.UNA.
        [[nodiscard]] std::uint32_t in_flight_bytes(const std::uint32_t flight) const noexcept {
            const std::uint32_t out = reported_bytes_ + lost_bytes_;
            return flight > out ? flight - out : 0;
        }

        /// RFC 5681's idle test for a send into the empty queue: the last data left more than `rto` ago.
        [[nodiscard]] bool idle(const core::TimePoint now, const core::Duration rto) const noexcept {
            return chain_.empty() && last_data_send_ && now - *last_data_send_ > rto;
        }

        /// Count payload when a SACK block marks an entry or a cumulative ACK covers unmarked
        /// bytes, including a partial prefix. Clearing SACK marks on reneging allows outstanding
        /// bytes to count again. SYN and FIN consume sequence space but add no payload.
        [[nodiscard]] std::uint64_t delivered() const noexcept {
            return delivered_;
        }

        /// Every entry back to the pool: the node now, its packet and a copy out now or when the device returns them,
        /// each exactly once; the node set aside for a FIN that never came, any node's again; and the totals of the
        /// marks cleared.
        void drop(Pool& pool) noexcept {
            pool.release_all(chain_);
            if (std::exchange(fin_reserved_, false)) {
                pool.unreserve();
            }
            reported_bytes_    = 0;
            reported_segments_ = 0;
            lost_bytes_        = 0;
            waiting_segments_  = 0;
        }

    private:
        /// A full ACK of one original data segment has no marks to settle or copy to reconcile.
        [[nodiscard]] static bool
        can_retire_single(const Entry& front, const wire::TcpSequence ack, const wire::TcpSequence una) noexcept {
            return front.first == una && front.first + front.length == ack && front.length == front.payload &&
                   front.payload > 0 && front.transmits == 1 && !front.reported && !front.lost && !front.waiting &&
                   front.copy.empty();
        }

        /// Count the cumulative advance, including a partial prefix. Whole entries can span
        /// several ACKs. Exclude SYN and FIN sequence space and payload already covered by SACK.
        void record_ack(const wire::TcpSequence ack,
                        const std::uint32_t covered,
                        const std::uint32_t excluded = 0) noexcept {
            if (covered > excluded) {
                delivered_ += covered - excluded;
            }
            acknowledged_ = ack;
        }

        /// Marked, partially acknowledged or multiple entries need reconciliation and accounting.
        template <typename Each>
        [[nodiscard]] Freed
        acknowledge_range(Pool& pool, const wire::TcpSequence ack, const wire::TcpSequence una, Each& each) noexcept {
            Freed freed{};
            std::uint32_t control  = 0;  // the SYN and FIN sequence space of the entries freed
            std::uint32_t reported = 0;  // the payload `ack` covers of entries a block reported: delivered already
            while (!chain_.empty()) {
                reconcile(pool, chain_.head);
                Entry& entry                = pool.node(chain_.head);
                const wire::TcpSequence end = entry.first + entry.length;
                if (end.after(ack)) {
                    if ((entry.reported || entry.lost) && ack.after(entry.first)) {  // marked data, covered in part
                        const auto covered = static_cast<std::uint32_t>(ack - later(entry.first, una));
                        if (entry.reported) {
                            reported        += covered;
                            reported_bytes_ -= covered;
                        }
                        if (entry.lost) {
                            lost_bytes_ -= covered;
                        }
                    }
                    break;
                }
                const std::uint32_t remaining = outstanding(entry, una);
                if (entry.reported) {
                    reported        += remaining - (entry.length - entry.payload);
                    reported_bytes_ -= remaining;
                    --reported_segments_;
                } else {
                    each(std::as_const(entry));
                }
                if (entry.lost) {
                    lost_bytes_ -= remaining;
                }
                if (entry.waiting) {
                    --waiting_segments_;  // its resend is moot
                }
                freed    = freed.including(entry);
                control += entry.length - entry.payload;
                pool.release_front(chain_);
            }
            record_ack(ack, static_cast<std::uint32_t>(ack - una), control + reported);
            return freed;
        }

        /// The later of two sequence numbers, in serial arithmetic.
        [[nodiscard]] static wire::TcpSequence later(const wire::TcpSequence one,
                                                     const wire::TcpSequence other) noexcept {
            return one.after(other) ? one : other;
        }

        /// What of `entry` no cumulative ACK has covered, with `una` the last one: all of it, but for the acknowledged
        /// front of a head acknowledged in part.
        [[nodiscard]] static std::uint32_t outstanding(const Entry& entry,
                                                       const std::optional<wire::TcpSequence> una) noexcept {
            return una && una->after(entry.first) ? static_cast<std::uint32_t>(entry.first + entry.length - *una)
                                                  : entry.length;
        }

        template <std::invocable<Entry&> Init>
        [[nodiscard]] std::optional<std::uint32_t>
        link(Pool& pool, const std::optional<std::uint32_t> index, Init&& init) noexcept {
            if (!index) {
                return std::nullopt;
            }
            Entry& node = pool.node(*index);
            std::forward<Init>(init)(node);
            node.next = no_node;
            pool.push_back(chain_, *index);
            return index;
        }

        NodeChain chain_{};
        bool fin_reserved_       = false;  ///< A node of the pool is set aside for the FIN.
        std::uint64_t delivered_ = 0;
        std::optional<core::TimePoint> last_data_send_{};  ///< The last transmission with payload; nothing before one.
        // The scoreboard's totals: the sums over the marked entries of what no cumulative ACK covered.
        std::uint32_t reported_bytes_    = 0;
        std::uint32_t reported_segments_ = 0;
        std::uint32_t lost_bytes_        = 0;
        std::uint32_t waiting_segments_  = 0;  ///< Entries whose resend waits for its packet.
        wire::TcpSequence reported_edge_{};    ///< The end of the highest entry reported; meaningful while one is.
        std::optional<wire::TcpSequence> acknowledged_{};  ///< The last cumulative ACK; nothing before one.
        // The duplicate report's belief, Linux's `total_retrans` and `dsack_dups`.
        std::uint64_t resent_segments_    = 0;  ///< Transmissions after an entry's first, of every entry ever queued.
        std::uint64_t duplicate_segments_ = 0;  ///< Segments the peer reported as duplicates, within `max_window`.
    };

}  // namespace aloe::tcp::detail
