#pragma once

#include <aloe/device>
#include <aloe/wire>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ethdev_packet.hpp>

struct rte_mempool;
struct rte_eth_dev_info;
struct rte_eth_rss_conf;
struct rte_eth_rss_reta_entry64;

namespace aloe::ethdev {

    namespace detail {

        /// Only successful readbacks supply a hash configuration or table groups.
        [[nodiscard]] device::RssDescription describe_rss(const device::Capabilities& configured,
                                                          std::uint16_t queues,
                                                          const rte_eth_rss_conf* hash,
                                                          std::span<const rte_eth_rss_reta_entry64> groups);

    }  // namespace detail

    struct PortConfig {
        std::string name;  ///< As DPDK names it: `net_ring0`, `net_tap0`, `0000:03:00.0`.
        std::uint16_t queues      = 1;
        std::uint16_t mtu         = 1500;
        std::uint16_t descriptors = 1024;  ///< Per receive queue and per transmit queue.
        std::uint32_t pool_size   = 4096;  ///< Mbufs per queue.
    };

    /**
     * @brief One DPDK port with N queues. Models IsDevice.
     *
     * Construction looks the port up by name, configures it with the requested queues, the MTU,
     * the available checksum offloads (except tap transmit and Virtio L4 receive) and receive-side scaling
     * under Aloe's key when the driver has that, and starts it. It claims the device
     * through DPDK's ownership API first, so a second Port on the same name fails without touching it. A construction
     * that fails after that closes the port, and DPDK cannot reopen a closed port. Destruction stops and closes the
     * port and frees its pools. Every packet must be gone by then.
     */
    class Port {
    public:
        using Packet = ethdev::Packet;

        /// Packets a single receive or transmit call moves at most.
        static constexpr std::size_t max_burst = 64;

        explicit Port(const PortConfig& config);
        Port(const Port&)            = delete;
        Port& operator=(const Port&) = delete;
        Port(Port&&)                 = delete;
        Port& operator=(Port&&)      = delete;
        ~Port();

        [[nodiscard]] std::uint16_t queue_count() const noexcept {
            return queues_;
        }

        [[nodiscard]] wire::MacAddress mac() const noexcept {
            return mac_;
        }

        [[nodiscard]] std::uint16_t mtu() const noexcept {
            return mtu_;
        }

        [[nodiscard]] bool link_up() const noexcept;

        [[nodiscard]] const device::Capabilities& capabilities() const noexcept {
            return capabilities_;
        }

        [[nodiscard]] const device::RssDescription& steering() const noexcept {
            return steering_;
        }

        [[nodiscard]] std::optional<Packet> allocate(std::uint16_t queue) noexcept;
        [[nodiscard]] std::size_t receive(std::uint16_t queue, std::span<Packet> out) noexcept;
        [[nodiscard]] std::size_t transmit(std::uint16_t queue, std::span<Packet> in) noexcept;

        /// Asks the driver to free transmitted mbufs it still holds; how many it let go of. Zero, and nothing done,
        /// when `capabilities().tx_reclaim` is false: none of the ring, null and tap drivers implements it.
        [[nodiscard]] std::size_t reclaim(std::uint16_t queue) noexcept;

        /// Read from the queue's own thread. `dropped` counts only frames whose shared buffer found no mbuf to
        /// copy into; receive-ring overruns stay per port, in `rte_eth_stats`.
        [[nodiscard]] device::QueueCounters counters(std::uint16_t queue) const noexcept;

        [[nodiscard]] std::uint16_t port_id() const noexcept {
            return port_id_;
        }

        [[nodiscard]] std::string_view driver_name() const noexcept {
            return driver_;
        }

    private:
        void configure(const PortConfig& config, const rte_eth_dev_info& info);
        void program_rss(const rte_eth_dev_info& info);
        void teardown() noexcept;

        std::uint64_t owner_   = 0;
        std::uint16_t port_id_ = 0;
        std::uint16_t queues_  = 0;
        std::uint16_t mtu_     = 0;
        bool owned_            = false;
        bool started_          = false;
        wire::MacAddress mac_;
        std::string driver_;
        device::Capabilities capabilities_;
        device::RssDescription steering_;
        std::vector<rte_mempool*> pools_;
        std::vector<device::QueueCounters> counters_;
    };

    static_assert(device::IsDevice<Port>);

    namespace detail {

        [[nodiscard]] std::uint64_t receive_offloads_of(const rte_eth_dev_info& info) noexcept;
        [[nodiscard]] device::Capabilities capabilities_of(const rte_eth_dev_info& info) noexcept;

    }  // namespace detail

}  // namespace aloe::ethdev
