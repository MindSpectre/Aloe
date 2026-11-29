#pragma once

#include <algorithm>
#include <aloe/core>
#include <aloe/device>
#include <aloe/loop>
#include <aloe/wire>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include <arp_resolution.hpp>
#include <detail/ipv4_arp_frames.hpp>
#include <detail/ipv4_routing.hpp>
#include <ipv4_config.hpp>
#include <ipv4_counters.hpp>
#include <ipv4_prebuilt.hpp>

namespace aloe::net::detail {

    /**
     * @brief The neighbours of a brick with `StaticNeighbours`: the table of its configuration, frozen, and what it
     * does with an ARP frame.
     *
     * Private to the brick, as `LearnedArp` is to a learning one. A next hop in the table resolves with its MAC and no
     * frame; one outside it has no route. No request ever leaves and no frame teaches anything: a request for our
     * address is answered to the frame's sender MAC, a frame whose sender address the table holds at another MAC is
     * counted as a conflict, a reply from a table neighbour at its MAC is counted as received and nothing else, and a
     * reply from an address outside the table is counted as unsolicited. A template built over the table never goes
     * stale, so its `Validity` is empty.
     */
    template <device::IsDevice Device>
    class StaticArp {
    public:
        using Packet   = Device::Packet;
        using Config   = StaticNeighboursConfig;
        using Validity = StaticValidity;

        /// `config` is the brick's, validated, and outlives this part. Throws std::invalid_argument for an entry whose
        /// address is not another unicast host on the subnet, whose MAC is zero or a group's, or that lists an address
        /// twice, and for a gateway the table does not hold. An empty table is accepted.
        StaticArp(loop::ShardQueue<Device>& owner,
                  const Ipv4Config& config,
                  const Config& neighbours,
                  Ipv4Counters& counters)
            : queue_{owner},
              config_{config},
              counters_{counters},
              entries_{validated(config, neighbours.entries)} {
        }

        /// The start of a burst: nothing to forget, since no frame is reported.
        static void begin_burst() noexcept {
        }

        /// An ARP frame for us: a request for our address is answered in its own packet, and nothing is learned.
        void receive(Packet& packet, [[maybe_unused]] const core::TimePoint now) noexcept {
            const std::optional<wire::ArpPacket> arp = accept_arp(packet.data(), config_.address, counters_);
            if (!arp) {
                return;
            }
            const bool known = from_table(*arp);
            if (arp->operation == wire::ArpOperation::Request) {
                if (arp->target_ip == config_.address) {
                    answer_arp_request(queue_, packet, *arp, config_.address, counters_);
                }
                return;  // a request for someone else is their business; `process` releases it
            }
            if (!known) {
                ++counters_.dropped_arp_unsolicited;  // nobody asked: this brick sends no request
            }
        }

        /// ARP's half of the route question: whether a frame may go to the unicast `hop` at all. Only a neighbour the
        /// table holds.
        [[nodiscard]] bool may_reach(const wire::Ipv4Address hop) const noexcept {
            return find(hop) != nullptr;
        }

        /// The next hop's MAC from the table, or `NoRoute` for a hop it does not hold. Nothing is resolved on the wire:
        /// where this departs from RFC 1122 2.3.2, whose host resolves its neighbours with ARP.
        [[nodiscard]] std::expected<wire::MacAddress, SendError>
        mac_of(const wire::Ipv4Address hop, [[maybe_unused]] const core::TimePoint now) const noexcept {
            const ArpResolution* const entry = find(hop);
            if (entry == nullptr) {
                return std::unexpected{SendError::NoRoute};
            }
            return entry->mac;
        }

        /// Whether any unicast next hop can have a MAC: the table is not empty.
        [[nodiscard]] bool resolves_any() const noexcept {
            return !entries_.empty();
        }

        /// The age of a template built over the table, or to a group: none to tell.
        [[nodiscard]] static Validity validity([[maybe_unused]] const std::optional<wire::Ipv4Address> hop,
                                               [[maybe_unused]] const core::TimePoint now) noexcept {
            return {};
        }

        /// Whether a template must be built again: never, since the table never changes.
        [[nodiscard]] static bool stale([[maybe_unused]] const Validity& built,
                                        [[maybe_unused]] const core::TimePoint now) noexcept {
            return false;
        }

    private:
        /// `entries` checked against `config`, which is valid, and copied for the part to keep.
        [[nodiscard]] static std::vector<ArpResolution> validated(const Ipv4Config& config,
                                                                  const std::vector<ArpResolution>& entries) {
            const wire::Ipv4Subnet subnet{config.address, config.prefix};
            const std::span<const ArpResolution> table{entries};
            for (std::size_t index = 0; index < table.size(); ++index) {
                const auto& [address, mac] = table[index];
                if (!subnet.contains(address) || !is_unicast_host(address, subnet) || address == config.address) {
                    throw std::invalid_argument{
                        "StaticNeighbours::Config::entries: every address must be another unicast host on the subnet"};
                }
                if (mac == wire::MacAddress{} || mac.is_multicast()) {
                    throw std::invalid_argument{
                        "StaticNeighbours::Config::entries: every MAC must be unicast and not zero"};
                }
                const std::span<const ArpResolution> earlier = table.first(index);
                if (std::ranges::find(earlier, address, &ArpResolution::address) != earlier.end()) {
                    throw std::invalid_argument{"StaticNeighbours::Config::entries lists an address twice"};
                }
            }
            if (config.gateway.has_value() &&
                std::ranges::find(table, *config.gateway, &ArpResolution::address) == table.end()) {
                throw std::invalid_argument{"Ipv4Config::gateway needs an entry in StaticNeighbours::Config::entries"};
            }
            return entries;
        }

        /// The table's entry for `address`, or nothing.
        [[nodiscard]] const ArpResolution* find(const wire::Ipv4Address address) const noexcept {
            const auto found = std::ranges::find(entries_, address, &ArpResolution::address);
            return found != entries_.end() ? &*found : nullptr;
        }

        /**
         * Whether the frame's sender address is in the table, so the frame is a neighbour's. A sender MAC other than
         * the configured one is counted as a conflict and changes nothing else: the entry stays as configured, and a
         * request for our address is still answered. Where this departs from Linux, whose `arp_process` hands such a
         * frame to
         * `__neigh_update`, which refuses to change a NUD_PERMANENT entry and counts nothing: the counter is what shows
         * a router whose MAC changed (#23).
         */
        [[nodiscard]] bool from_table(const wire::ArpPacket& arp) noexcept {
            const ArpResolution* const entry = find(arp.sender_ip);
            if (entry == nullptr) {
                return false;
            }
            if (entry->mac != arp.sender_mac) {
                ++counters_.dropped_arp_static_conflict;
            }
            return true;
        }

        loop::ShardQueue<Device>& queue_;
        const Ipv4Config& config_;
        Ipv4Counters& counters_;
        /// Filled at construction and never changed after: searched in a row, since a handful of addresses are compared
        /// faster than any table is hashed.
        std::vector<ArpResolution> entries_;
    };

}  // namespace aloe::net::detail
