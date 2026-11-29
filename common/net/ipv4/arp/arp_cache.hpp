#pragma once

#include <aloe/core>
#include <aloe/wire>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace aloe::net {

    struct ArpCacheConfig {
        std::size_t capacity            = 256;  ///< The learned entries held at most: positive, and at most 2^30.
        /// A confirmed MAC is used without a refresh this long; at most a quarter of `core::Duration`.
        core::Duration reachable        = std::chrono::seconds{60};
        /// After this, the address is unresolved again; at most a quarter of `core::Duration`.
        core::Duration expire           = std::chrono::seconds{120};
        /// At most one request per entry per interval; at most a quarter of `core::Duration`.
        core::Duration request_interval = std::chrono::seconds{1};
    };

    namespace detail {

        /// The home slot of `address` in a learned table of `slots` slots, a power of two from 2 to 2^31: the high bits
        /// of a multiplicative hash by 2^32 / phi, odd, so every bit of the address moves them.
        [[nodiscard]] constexpr std::size_t arp_home_slot(const wire::Ipv4Address address,
                                                          const std::size_t slots) noexcept {
            constexpr std::uint32_t golden_ratio = 0x9e3779b1U;
            constexpr unsigned address_bits      = 32;
            const auto shift                     = address_bits - static_cast<unsigned>(std::countr_zero(slots));
            return static_cast<std::size_t>(static_cast<std::uint32_t>(address.to_uint32() * golden_ratio) >> shift);
        }

    }  // namespace detail

    /**
     * @brief The per-shard table of IPv4 address to MAC that a learning brick keeps: what is learned on the wire, aged
     * lazily against the stamp the caller passes.
     *
     * The table is fixed: open addressing with linear probing and backward-shift deletion, as
     * `tcp::FlowTable`, over the next power of two at or above twice `capacity` slots, so it is never more than half
     * full and any free slot serves any address. The brick's own `lookup` and the program's `seed` create an entry;
     * a frame calls `update`, which changes an entry the table holds and creates none, except a request for our own
     * address, which calls `admit`: that creates a provisional entry, one any new address may displace, so frames
     * cannot fill the table against the brick's own lookups. No address takes another's place otherwise: a new one
     * takes a free slot while fewer than `capacity` entries are held, and then only the slot of an incomplete one
     * whose last request is at least `request_interval` old, else of an expired entry, else of a provisional one. A
     * resolved entry that has not expired and is not provisional is never removed; with no such slot the table
     * refuses the address. One
     * thread uses a cache; nothing in it is synchronised, and nothing allocates after construction.
     *
     * An entry is incomplete (asked about, not answered) or reachable (confirmed at some stamp).
     * `lookup` returns the MAC while the confirmation is younger than `expire`, asks for a request
     * once it is `reachable` old, and asks for one for an incomplete or absent address, at most one
     * per `request_interval` per entry. Only an answer to such a request, or a `seed`, confirms an entry: a frame
     * nobody asked for may give a resolved entry another MAC, but never extends its life. A request stays outstanding
     * until a frame about its address comes, however late, so an entry whose own refresh request went unanswered can be
     * confirmed by a later frame, once per such request. A provisional entry is reachable and already stale, as Linux
     * creates a requester's entry NUD_STALE: its MAC serves at once, and its first lookup asks for the request whose
     * answer confirms it and makes it permanent like any other.
     */
    class ArpCache {
    public:
        struct Lookup {
            std::optional<wire::MacAddress> mac = std::nullopt;  ///< Present for a reachable or stale entry.
            bool send_request                   = false;         ///< A request is due now; its stamp has been recorded.
            bool full = false;  ///< The address is absent and the table had no slot to give it.

            friend constexpr bool operator==(const Lookup&, const Lookup&) noexcept = default;
        };

        /// What a frame's or the program's mapping did to the table.
        enum class Taught : std::uint8_t {
            Updated,  ///< An entry was filled, refreshed or given another MAC, or named with the MAC it has.
            Created,  ///< `seed` or `admit` made a new entry.
            Unknown,  ///< `update`: the table holds no entry for the address; nothing was stored.
            Full,     ///< `seed` or `admit`: no slot the address could take; nothing was stored.
        };

        /// Throws std::invalid_argument for a capacity that is zero or above 2^30, a non-positive duration, a duration
        /// above a quarter of `core::Duration`, or `reachable` not below `expire`.
        explicit ArpCache(const ArpCacheConfig& config);
        ArpCache(const ArpCache&)            = delete;
        ArpCache& operator=(const ArpCache&) = delete;
        ArpCache(ArpCache&&)                 = delete;
        ArpCache& operator=(ArpCache&&)      = delete;
        ~ArpCache()                          = default;

        /// The entry's MAC while it has one, and whether a request is due. Inserts an incomplete entry for an absent
        /// address, or answers `full` and asks for no request when the table has no slot for it.
        [[nodiscard]] Lookup lookup(wire::Ipv4Address address, core::TimePoint now) noexcept;
        /// A frame's mapping: fills, refreshes or changes the entry the table holds for `address`, and creates none. It
        /// confirms the entry at `now` only when it answers a request the brick has outstanding for the address, the
        /// incomplete entry's or a stale one's refresh; otherwise it gives a resolved entry another MAC, or changes
        /// nothing, and leaves its confirmation where it was.
        [[nodiscard]] Taught update(wire::Ipv4Address address, wire::MacAddress mac, core::TimePoint now) noexcept;
        /// The mapping of a request for our own address (RFC 826's merge, where we are the target): an entry the table
        /// holds is updated as by `update`; an absent address takes a slot as a lookup's would and becomes a
        /// provisional entry, reachable with `mac` and stale at `now`, which its first lookup refreshes and any new
        /// address at a full table may displace until an answer confirms it.
        [[nodiscard]] Taught admit(wire::Ipv4Address address, wire::MacAddress mac, core::TimePoint now) noexcept;
        /// The program's mapping: confirms the entry the table holds for `address` at `now` with `mac`, whatever it
        /// was, and creates the entry when the table does not hold it.
        [[nodiscard]] Taught seed(wire::Ipv4Address address, wire::MacAddress mac, core::TimePoint now) noexcept;
        /// Any entry for the address, incomplete or expired included.
        [[nodiscard]] bool contains(wire::Ipv4Address address) const noexcept;
        /// The confirmation stamp of a reachable entry, expired or not; nothing for an absent or incomplete one.
        [[nodiscard]] std::optional<core::TimePoint> confirmed(wire::Ipv4Address address) const noexcept;

        /// Starts at zero; moves by one whenever an entry's MAC changes or goes: an `update` or `seed` that fills an
        /// incomplete entry or gives an entry another MAC, a `lookup` that finds a reachable entry expired, and a new
        /// address that takes the slot of an expired reachable entry.
        [[nodiscard]] std::uint64_t generation() const noexcept {
            return generation_;
        }

        /// The entries held.
        [[nodiscard]] std::size_t size() const noexcept {
            return held_;
        }

        /// The entries the table holds at most.
        [[nodiscard]] std::size_t capacity() const noexcept {
            return config_.capacity;
        }

        [[nodiscard]] const ArpCacheConfig& config() const noexcept {
            return config_;
        }

    private:
        enum class State : std::uint8_t { Free, Incomplete, Reachable };

        struct Entry {
            wire::Ipv4Address address{};
            wire::MacAddress mac{};
            State state = State::Free;
            core::TimePoint confirmed{};  ///< Meaningful when reachable; the epoch otherwise.
            std::optional<core::TimePoint> requested = std::nullopt;  ///< The last request; none yet when absent.
            bool provisional = false;  ///< Made by `admit` and not confirmed since: its slot may be taken.
        };

        [[nodiscard]] std::size_t home(wire::Ipv4Address address) const noexcept;
        [[nodiscard]] const Entry* find(wire::Ipv4Address address) const noexcept;
        [[nodiscard]] Entry* find(wire::Ipv4Address address) noexcept;
        /// An incomplete entry for the absent `address`, in a free slot or in the slot of a reusable entry; nothing
        /// when the table is full and no entry is reusable.
        [[nodiscard]] Entry* insert(wire::Ipv4Address address, core::TimePoint now) noexcept;
        /// Empties `slot` and moves the entries behind it back along their probe chains, so no chain has a gap.
        void remove(std::size_t slot) noexcept;
        /// Incomplete, with no request younger than `request_interval`: no reply is coming, and its slot may be taken.
        [[nodiscard]] bool lapsed(const Entry& entry, core::TimePoint now) const noexcept;
        /// Reachable, and confirmed at least `expire` ago: its slot may be taken, and its MAC goes with it.
        [[nodiscard]] bool expired(const Entry& entry, core::TimePoint now) const noexcept;
        /// True, and records the stamp, when the entry's last request is absent or at least an interval old.
        [[nodiscard]] bool request_due(Entry& entry, core::TimePoint now) const noexcept;
        /// Sets the entry reachable at `now` with `mac`, moving the generation when its MAC appears or changes.
        void confirm(Entry& entry, wire::MacAddress mac, core::TimePoint now) noexcept;

        ArpCacheConfig config_;
        std::vector<Entry> slots_;  ///< Twice `capacity` rounded up to a power of two.
        std::size_t held_         = 0;
        std::uint64_t generation_ = 0;
    };

}  // namespace aloe::net
