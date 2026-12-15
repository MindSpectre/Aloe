#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/loop>
#include <aloe/wire>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <arp_cache.hpp>
#include <arp_resolution.hpp>
#include <detail/ipv4_arp_frames.hpp>
#include <detail/ipv4_routing.hpp>
#include <detail/ipv4_transmit.hpp>
#include <ipv4_config.hpp>
#include <ipv4_counters.hpp>
#include <ipv4_prebuilt.hpp>

namespace aloe::net::detail {

    /**
     * @brief The neighbours of a brick with `LearnedNeighbours`: the learned table, the requests it sends, the replies
     * it gives and takes, and the list of what the wire taught since the start of the burst.
     *
     * Private to the brick, as ARP is to a socket. It reaches the queue alone: a request or a reply leaves through
     * `transmit_built`, and the brick's other parts ask it for a MAC or hand it an ARP frame. A frame updates an entry
     * the table holds and creates none (`ArpCache::update`), except a request for our address from a host on our
     * subnet, which creates a provisional entry (`ArpCache::admit`) that the brick's own lookups may displace; a lookup
     * and the program's seed create one too, and a request for our address is answered in every case. With
     * `report_unsolicited_replies` the brick also reports replies to us and gratuitous requests for a sibling
     * that holds the mapping, even if its own table has no entry. A forwarded resolution updates existing entries.
     */
    template <device::IsDevice Device>
    class LearnedArp {
    public:
        using Packet   = Device::Packet;
        using Config   = LearnedNeighboursConfig;
        using Validity = LearnedValidity;

        /// `config` is the brick's, validated, and outlives this part. Throws std::invalid_argument for a table
        /// `ArpCache` refuses.
        LearnedArp(loop::ShardQueue<Device>& owner,
                   const Ipv4Config& config,
                   const Config& neighbours,
                   Ipv4Counters& counters)
            : queue_{
                  owner
        },
              config_{config},
              counters_{counters},
              cache_{ArpCacheConfig{.capacity         = neighbours.capacity,
                                    .reachable        = neighbours.reachable,
                                    .expire           = neighbours.expire,
                                    .request_interval = neighbours.request_interval}},
              report_unsolicited_replies_{neighbours.report_unsolicited_replies} {
            resolved_.reserve(config.burst_capacity);
        }

        /// The start of a burst: forgets the mappings reported since the last one; `process` calls it first.
        void begin_burst() noexcept {
            resolved_.clear();
        }

        /// An ARP frame for us: a request for our address is answered in its own packet, an entry the table holds
        /// takes the sender's mapping, and what the wire taught is reported.
        void receive(Packet& packet, const core::TimePoint now) noexcept {
            const std::optional<wire::ArpPacket> arp = accept_arp(packet.data(), config_.address, counters_);
            if (!arp) {
                return;
            }
            if (arp->operation == wire::ArpOperation::Request) {
                const bool plausible = plausible_sender(*arp);
                if (arp->target_ip != config_.address) {
                    // Someone else's business; `process` releases it. RFC 826's merge rule: an entry we hold is
                    // updated, a new one is never created from a request not meant for us.
                    if (plausible) {
                        update_sender(*arp, now);
                    }
                    return;
                }
                // A request for our address from a host on our subnet adds the sender, as RFC 826's merge does when we
                // are the target and Linux's `arp_process` does (`neigh_event_ns`, NUD_STALE), so the answer to what it
                // sends next, a SYN-ACK, needs no ARP exchange of ours. The entry is provisional (`ArpCache::admit`):
                // a new address of the brick's own may take its slot at a full table until our request confirms it, so
                // such frames cannot fill the table; a host off the subnet, which we never reach directly, adds
                // nothing, nor does a probe (RFC 5227), whose sender is zero.
                if (plausible) {
                    admit_sender(*arp, now);
                }
                answer_arp_request(queue_, packet, *arp, config_.address, counters_);
                return;
            }
            if (!cache_.contains(arp->sender_ip)) {
                // This shard never asked, and nothing on the segment fills its cache. A sibling shard may have: the
                // shards of a multi-queue device share our address and every ARP frame lands on queue 0, so with the
                // switch on a reply addressed to us is reported for the loop to forward, and still not stored. Linux's
                // `arp_process` drops it too unless `arp_accept` is set, and then creates the entry; Linux keeps one
                // table per device and has no sibling to tell.
                if (report_unsolicited_replies_ && arp->target_ip == config_.address && plausible_sender(*arp)) {
                    report(arp->sender_ip, arp->sender_mac);
                } else {
                    ++counters_.dropped_arp_unsolicited;
                }
                return;
            }
            if (plausible_sender(*arp)) {
                update_sender(*arp, now);
            }
        }

        /// ARP's half of the route question: whether a frame may go to the unicast `hop` at all. Any neighbour may be
        /// resolved on the wire.
        [[nodiscard]] static bool may_reach([[maybe_unused]] const wire::Ipv4Address hop) noexcept {
            return true;
        }

        /// The next hop's MAC from the table, with the request sent when the table asks for one; `Unresolved` while a
        /// request is on its way, or when the table is full, which is counted in `arp_table_full`.
        [[nodiscard]] std::expected<wire::MacAddress, SendError> mac_of(const wire::Ipv4Address hop,
                                                                        const core::TimePoint now) noexcept {
            const ArpCache::Lookup found = cache_.lookup(hop, now);
            if (found.send_request) {
                request_arp(hop, found.mac);
            }
            if (found.full) {
                ++counters_.arp_table_full;
            }
            if (!found.mac) {
                return std::unexpected{SendError::Unresolved};
            }
            return *found.mac;
        }

        /// Whether any unicast next hop can have a MAC: always, since any may be resolved on the wire.
        [[nodiscard]] static bool resolves_any() noexcept {
            return true;
        }

        /// The program's seed of the learned table, and what it did (`ArpCache::seed`): creates the entry when absent;
        /// a full table refuses it, counted. Appends nothing to `resolved()`.
        [[nodiscard]] ArpCache::Taught
        learn(const wire::Ipv4Address address, const wire::MacAddress mac, const core::TimePoint now) noexcept {
            const ArpCache::Taught taught = cache_.seed(address, mac, now);
            if (taught == ArpCache::Taught::Full) {
                ++counters_.arp_table_full;
            }
            return taught;
        }

        /// A resolution another shard reported, taken as a frame's mapping is (`ArpCache::update`): it fills, refreshes
        /// or changes the entry the table holds, extending its life only when it answers this brick's own request, and
        /// creates none. Reports and counts nothing: the shard whose queue received the frame did.
        void apply_resolution(const wire::Ipv4Address address,
                              const wire::MacAddress mac,
                              const core::TimePoint now) noexcept {
            std::ignore = cache_.update(address, mac, now);
        }

        /// The table's count of MAC changes (`ArpCache::generation`).
        [[nodiscard]] std::uint64_t generation() const noexcept {
            return cache_.generation();
        }

        /**
         * The age of a template built at `now` over `hop`, the generation as it stands now included: until the end of
         * the entry's reachable time while it is fresh, a request interval from `now` while it is stale, and
         * `core::TimePoint::max()` with no hop (a broadcast or multicast destination). One probe of the table, for the
         * entry's confirmation.
         */
        [[nodiscard]] Validity validity(const std::optional<wire::Ipv4Address> hop,
                                        const core::TimePoint now) const noexcept {
            Validity answer{.valid_until = core::TimePoint::max(), .generation = cache_.generation()};
            if (hop) {
                const ArpCacheConfig& table                    = cache_.config();
                const std::optional<core::TimePoint> confirmed = cache_.confirmed(*hop);
                const bool fresh   = confirmed.has_value() && now - *confirmed < table.reachable;
                answer.valid_until = fresh ? *confirmed + table.reachable : now + table.request_interval;
            }
            return answer;
        }

        /// Whether a template whose validity is `built` must be built again at `now`: past its stamp, or the generation
        /// moved.
        [[nodiscard]] bool stale(const Validity& built, const core::TimePoint now) const noexcept {
            return now >= built.valid_until || built.generation != cache_.generation();
        }

        /// The mappings reported since `begin_burst`: those frames gave entries the table holds, and with
        /// `report_unsolicited_replies` also replies to us and gratuitous requests about addresses it does not hold.
        [[nodiscard]] std::span<const ArpResolution> resolved() const noexcept {
            return resolved_;
        }

    private:
        /// False for a sender that cannot be a host: zero, multicast, the limited broadcast, or a group MAC.
        [[nodiscard]] static bool plausible_sender(const wire::ArpPacket& arp) noexcept {
            return !arp.sender_ip.is_unspecified() && !arp.sender_ip.is_multicast() &&
                   !arp.sender_ip.is_limited_broadcast() && !arp.sender_mac.is_multicast();
        }

        /// A gratuitous request from a plausible sender announces its own address on this link.
        [[nodiscard]] bool announcement(const wire::ArpPacket& arp) const noexcept {
            const wire::Ipv4Subnet subnet{config_.address, config_.prefix};
            return arp.operation == wire::ArpOperation::Request && arp.sender_ip == arp.target_ip &&
                   arp.sender_mac != wire::MacAddress{} && subnet.contains(arp.sender_ip) &&
                   is_unicast_host(arp.sender_ip, subnet);
        }

        /// Report a mapping the entry took, even the same MAC, so a sibling that asked hears the answer.
        /// Queue zero may have no entry for a gateway whose announcement a sibling needs after failover.
        void update_sender(const wire::ArpPacket& arp, const core::TimePoint now) noexcept {
            if (cache_.update(arp.sender_ip, arp.sender_mac, now) == ArpCache::Taught::Updated ||
                (report_unsolicited_replies_ && announcement(arp))) {
                report(arp.sender_ip, arp.sender_mac);
            }
        }

        /// The sender of a request for our address: added provisionally when it is another host on our subnet
        /// (`ArpCache::admit`), else taken as any frame's mapping (`update_sender`). A mapping stored is reported.
        void admit_sender(const wire::ArpPacket& arp, const core::TimePoint now) noexcept {
            const wire::Ipv4Subnet subnet{config_.address, config_.prefix};
            if (!subnet.contains(arp.sender_ip) || !is_unicast_host(arp.sender_ip, subnet) ||
                arp.sender_ip == config_.address) {
                update_sender(arp, now);
                return;
            }
            const ArpCache::Taught taught = cache_.admit(arp.sender_ip, arp.sender_mac, now);
            if (taught == ArpCache::Taught::Updated || taught == ArpCache::Taught::Created) {
                report(arp.sender_ip, arp.sender_mac);
            }
        }

        /// Appends the mapping to `resolved()` for the loop to forward, and counts it.
        void report(const wire::Ipv4Address address, const wire::MacAddress mac) noexcept {
            resolved_.push_back(ArpResolution{.address = address, .mac = mac});
            ++counters_.resolutions;
        }

        /// A request for `target`: broadcast for an unresolved entry, unicast to `known` for a stale one.
        void request_arp(const wire::Ipv4Address target, const std::optional<wire::MacAddress> known) noexcept {
            std::optional<Packet> packet = queue_.allocate();
            if (!packet) {
                ++counters_.transmit_refused;
                return;
            }
            const std::optional<std::span<std::byte>> room =
                packet->append(wire::EthernetHeader::size + wire::ArpPacket::size);
            if (!room) {
                ++counters_.transmit_refused;
                return;
            }
            wire::EthernetHeader{.destination = known.value_or(wire::MacAddress::broadcast()),
                                 .source      = queue_.mac(),
                                 .ethertype   = std::to_underlying(wire::EtherType::Arp)}
                .write(room->first(wire::EthernetHeader::size));
            wire::ArpPacket{.operation  = wire::ArpOperation::Request,
                            .sender_mac = queue_.mac(),
                            .sender_ip  = config_.address,
                            .target_mac = {},
                            .target_ip  = target}
                .write(room->subspan(wire::EthernetHeader::size));
            packet->set_tx(device::TxMetadata{});
            transmit_built(queue_, std::move(*packet), counters_.arp_requests_sent, counters_.transmit_refused);
        }

        loop::ShardQueue<Device>& queue_;
        const Ipv4Config& config_;
        Ipv4Counters& counters_;
        ArpCache cache_;
        bool report_unsolicited_replies_;  ///< `LearnedNeighboursConfig::report_unsolicited_replies`.
        std::vector<ArpResolution> resolved_;
    };

}  // namespace aloe::net::detail
