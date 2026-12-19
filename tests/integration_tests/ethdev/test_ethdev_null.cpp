// rte_eth_dev_conf_get is not yet part of DPDK's stable ABI; this test reads the configuration back.
#define ALLOW_EXPERIMENTAL_API
#include <aloe/ethdev>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <tuple>

#include <eal_environment.hpp>
#include <gtest/gtest.h>
#include <rte_ethdev.h>

TEST(EthdevNull, ReportsCapabilitiesAndRoundRobinSteering) {
    const aloe::ethdev::Port port{
        {.name = aloe::testing::probe_vdev("net_null"), .queues = 4, .pool_size = 256}
    };
    EXPECT_EQ(port.driver_name(), "net_null");
    EXPECT_EQ(port.queue_count(), 4);
    EXPECT_EQ(port.mtu(), 1500);
    EXPECT_TRUE(port.link_up());

    const aloe::device::Capabilities& capabilities = port.capabilities();
    EXPECT_TRUE(capabilities.rss);
    EXPECT_EQ(capabilities.rss_key_size, 40);
    EXPECT_EQ(capabilities.rss_table_size, 128);
    EXPECT_EQ(capabilities.rss_types, (aloe::device::RssHashTypes{.ipv4 = true, .ipv4_tcp = true, .ipv4_udp = true}));
    EXPECT_FALSE(capabilities.rx_ipv4_checksum);
    EXPECT_FALSE(capabilities.tx_ipv4_checksum);

    const aloe::device::RssDescription& steering = port.steering();
    EXPECT_TRUE(steering.enabled);
    // The null driver returns the configured bytes but leaves the algorithm unspecified.
    std::array<std::uint8_t, 40> key{};
    rte_eth_rss_conf hash{};
    hash.rss_key     = key.data();
    hash.rss_key_len = key.size();
    ASSERT_EQ(rte_eth_dev_rss_hash_conf_get(port.port_id(), &hash), 0);
    for (std::size_t index = 0; index < key.size(); ++index) {
        EXPECT_EQ(std::byte{key[index]}, aloe::device::aloe_rss_key[index]) << "key byte " << index;
    }
    EXPECT_EQ(hash.algorithm, RTE_ETH_HASH_FUNCTION_DEFAULT);
    EXPECT_EQ(steering.key_length, ALOE_EXPECTED_DEFAULT_TOEPLITZ ? key.size() : 0U);
    EXPECT_EQ(steering.predictable(aloe::wire::Ipv4Protocol::Tcp), ALOE_EXPECTED_DEFAULT_TOEPLITZ != 0);
    EXPECT_EQ(steering.types, capabilities.rss_types);
    ASSERT_EQ(steering.table.size(), 128);
    for (std::size_t index = 0; index < steering.table.size(); ++index) {
        EXPECT_EQ(steering.table[index], index % 4) << "table entry " << index;
    }
}

TEST(EthdevNull, ASingleQueuePortDoesNotSteer) {
    const aloe::ethdev::Port port{
        {.name = aloe::testing::probe_vdev("net_null"), .queues = 1, .pool_size = 256}
    };
    EXPECT_TRUE(port.capabilities().rss) << "the driver could";
    EXPECT_FALSE(port.steering().enabled) << "but one queue has nothing to steer between";
}

TEST(EthdevNull, ReceivesGeneratedFramesAndTransmitsIntoTheVoid) {
    aloe::ethdev::Port port{
        {.name = aloe::testing::probe_vdev("net_null"), .queues = 1, .pool_size = 256}
    };
    std::array<aloe::ethdev::Packet, 8> burst;
    const std::size_t received = port.receive(0, burst);
    EXPECT_EQ(received, 8) << "the null driver generates a frame per slot";
    for (std::size_t index = 0; index < received; ++index) {
        EXPECT_EQ(burst[index].size(), 64) << "the driver's default frame size";
        EXPECT_EQ(burst[index].headroom(), aloe::device::packet_headroom);
    }
    EXPECT_EQ(port.transmit(0, std::span{burst}.first(received)), received);
    for (std::size_t index = 0; index < received; ++index) {
        EXPECT_TRUE(burst[index].empty());
    }
    EXPECT_EQ(port.counters(0).received, received);
    EXPECT_EQ(port.counters(0).transmitted, received);
}

TEST(EthdevNull, RefusesWhatTheDriverCannotDo) {
    EXPECT_THROW((std::ignore = aloe::ethdev::Port{{.name = "net_nothing0"}}), aloe::ethdev::EthdevError);
    EXPECT_THROW((std::ignore =
                      aloe::ethdev::Port{
                          {.name = aloe::testing::probe_vdev("net_null"), .queues = 0}
    }),
                 aloe::ethdev::EthdevError);
    EXPECT_THROW((std::ignore =
                      aloe::ethdev::Port{
                          {.name = aloe::testing::probe_vdev("net_null"), .queues = 65535}
    }),
                 aloe::ethdev::EthdevError)
        << "more queues than the driver has";
}

TEST(EthdevNull, APortIsTakenOnce) {
    const std::string name = aloe::testing::probe_vdev("net_null");
    const aloe::ethdev::Port first{
        {.name = name, .queues = 1, .pool_size = 256}
    };
    EXPECT_THROW((std::ignore =
                      aloe::ethdev::Port{
                          {.name = name, .queues = 1, .pool_size = 256}
    }),
                 aloe::ethdev::EthdevError)
        << "a port is taken once";
    EXPECT_THROW((std::ignore =
                      aloe::ethdev::Port{
                          {.name = name, .queues = 65535}
    }),
                 aloe::ethdev::EthdevError)
        << "even a request that fails before configuring leaves the port alone";
    EXPECT_TRUE(first.link_up()) << "the first port is unharmed";
}

TEST(EthdevNull, TheNullDriverReturnsALoanAtTransmit) {
    aloe::ethdev::Port port{
        {.name = aloe::testing::probe_vdev("net_null"), .queues = 1, .pool_size = 256}
    };
    auto lender = port.allocate(0);
    ASSERT_TRUE(lender.has_value());
    ASSERT_TRUE(lender->append(60).has_value());
    std::array<aloe::ethdev::Packet, 1> burst{lender->lend()};
    EXPECT_TRUE(lender->lent());
    ASSERT_EQ(port.transmit(0, burst), 1);
    EXPECT_FALSE(lender->lent()) << "eth_null_tx frees the burst inside the call";
    EXPECT_FALSE(port.capabilities().tx_reclaim);
    EXPECT_EQ(port.reclaim(0), 0);
}

TEST(EthdevNull, FastFreeStaysOff) {
    const aloe::ethdev::Port port{
        {.name = aloe::testing::probe_vdev("net_null"), .queues = 1, .pool_size = 256}
    };
    rte_eth_conf conf{};
    ASSERT_EQ(rte_eth_dev_conf_get(port.port_id(), &conf), 0);
    EXPECT_EQ(conf.txmode.offloads & RTE_ETH_TX_OFFLOAD_MBUF_FAST_FREE, 0U)
        << "fast-free assumes one reference per transmitted mbuf; a lent packet has two";
}

TEST(EthdevOffloads, NeitherVirtioDriverNegotiatesGuestChecksums) {
    constexpr std::uint64_t tcp = RTE_ETH_RX_OFFLOAD_TCP_CKSUM;
    constexpr std::uint64_t udp = RTE_ETH_RX_OFFLOAD_UDP_CKSUM;
    for (const auto* driver : {"net_virtio", "net_virtio_user"}) {
        for (const auto offered : {tcp, udp, tcp | udp}) {
            rte_eth_dev_info info{};
            info.driver_name     = driver;
            info.rx_offload_capa = RTE_ETH_RX_OFFLOAD_IPV4_CKSUM | offered;
            info.tx_offload_capa = RTE_ETH_TX_OFFLOAD_TCP_CKSUM | RTE_ETH_TX_OFFLOAD_UDP_CKSUM;
            EXPECT_EQ(aloe::ethdev::detail::receive_offloads_of(info), RTE_ETH_RX_OFFLOAD_IPV4_CKSUM)
                << driver << " offered " << offered;
            const auto capabilities = aloe::ethdev::detail::capabilities_of(info);
            EXPECT_FALSE(capabilities.rx_l4_checksum);
            EXPECT_TRUE(capabilities.rx_ipv4_checksum);
            EXPECT_TRUE(capabilities.tx_l4_checksum);
        }
    }
}

TEST(EthdevOffloads, OtherDriversKeepTheirReceiveChecksums) {
    rte_eth_dev_info info{};
    info.driver_name     = "net_ice";
    info.rx_offload_capa = RTE_ETH_RX_OFFLOAD_TCP_CKSUM | RTE_ETH_RX_OFFLOAD_UDP_CKSUM;
    EXPECT_EQ(aloe::ethdev::detail::receive_offloads_of(info), info.rx_offload_capa);
    EXPECT_TRUE(aloe::ethdev::detail::capabilities_of(info).rx_l4_checksum);
}
