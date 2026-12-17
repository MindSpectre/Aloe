#include <aloe/device>
#include <aloe/ethdev>
#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>
#include <rte_ethdev.h>

namespace {

    using aloe::ethdev::detail::describe_rss;
    using aloe::wire::Ipv4Protocol;

    constexpr aloe::device::Capabilities addresses{
        .rss = true, .rss_key_size = 40, .rss_table_size = 4, .rss_types = {.ipv4 = true}};

}  // namespace

TEST(EthdevRss, WithoutReadbackOnlyTheConfiguredHashTypesAreKnown) {
    const auto rss = describe_rss(addresses, 2, nullptr, {});
    EXPECT_TRUE(rss.enabled);
    EXPECT_EQ(rss.types, addresses.rss_types);
    EXPECT_EQ(rss.key_length, 0U);
    EXPECT_TRUE(rss.table.empty());
    EXPECT_FALSE(rss.predictable(Ipv4Protocol::Tcp));
}

TEST(EthdevRss, TheTableAloneDoesNotEstablishTheKey) {
    std::array<rte_eth_rss_reta_entry64, 1> groups{};
    groups[0].reta[0] = 1;
    const auto rss    = describe_rss(addresses, 2, nullptr, groups);
    EXPECT_EQ(rss.types, addresses.rss_types);
    EXPECT_EQ(rss.table, (std::vector<std::uint16_t>{1, 0, 0, 0}));
    EXPECT_EQ(rss.key_length, 0U);
    EXPECT_FALSE(rss.predictable(Ipv4Protocol::Tcp));
}

TEST(EthdevRss, TheKeyAloneDoesNotEstablishARoundRobinTable) {
    std::array<std::uint8_t, addresses.rss_key_size> key{};
    key[0] = 0x42;
    rte_eth_rss_conf hash{};
    hash.algorithm                = RTE_ETH_HASH_FUNCTION_TOEPLITZ;
    hash.rss_key                  = key.data();
    hash.rss_key_len              = addresses.rss_key_size;
    hash.rss_hf                   = RTE_ETH_RSS_IPV4;
    auto configured               = addresses;
    configured.rss_types.ipv4_tcp = true;
    const auto rss                = describe_rss(configured, 2, &hash, {});
    EXPECT_EQ(rss.types, addresses.rss_types) << "the driver reports fewer hash types than configured";
    EXPECT_EQ(rss.key_length, key.size());
    EXPECT_EQ(rss.key[0], std::byte{0x42});
    EXPECT_TRUE(rss.table.empty());
    EXPECT_FALSE(rss.predictable(Ipv4Protocol::Tcp));

    std::array<rte_eth_rss_reta_entry64, 1> groups{};
    groups[0].reta[3]  = 2;
    const auto partial = describe_rss(configured, 2, &hash, groups);
    EXPECT_TRUE(partial.table.empty()) << "one unread entry invalidates the table";
    EXPECT_FALSE(partial.predictable(Ipv4Protocol::Tcp));
}

TEST(EthdevRss, AShortKeyOrADifferentHashAlgorithmCannotPredictToeplitzSteering) {
    std::array<std::uint8_t, addresses.rss_key_size> key{};
    rte_eth_rss_conf hash{};
    hash.rss_key = key.data();
    hash.rss_hf  = RTE_ETH_RSS_IPV4;
    std::array<rte_eth_rss_reta_entry64, 1> groups{};
    hash.algorithm   = RTE_ETH_HASH_FUNCTION_TOEPLITZ;
    hash.rss_key_len = 8;
    EXPECT_FALSE(describe_rss(addresses, 2, &hash, groups).predictable(Ipv4Protocol::Tcp));
    hash.rss_key_len = addresses.rss_key_size;
    hash.algorithm   = RTE_ETH_HASH_FUNCTION_SIMPLE_XOR;
    EXPECT_FALSE(describe_rss(addresses, 2, &hash, groups).predictable(Ipv4Protocol::Tcp));
    hash.algorithm = RTE_ETH_HASH_FUNCTION_TOEPLITZ;
    EXPECT_TRUE(describe_rss(addresses, 2, &hash, groups).predictable(Ipv4Protocol::Tcp));
}

TEST(EthdevRss, DefaultRequiresOptInAndCompleteReadback) {
    auto configured               = addresses;
    configured.rss_types.ipv4_tcp = true;
    std::array<std::uint8_t, addresses.rss_key_size> key{};
    key[0] = 0x42;
    rte_eth_rss_conf hash{};
    hash.algorithm   = RTE_ETH_HASH_FUNCTION_DEFAULT;
    hash.rss_key     = key.data();
    hash.rss_key_len = addresses.rss_key_size;
    hash.rss_hf      = RTE_ETH_RSS_NONFRAG_IPV4_TCP;
    std::array<rte_eth_rss_reta_entry64, 1> groups{};
    groups[0].reta[1] = 1;
    const auto rss    = describe_rss(configured, 2, &hash, groups);
    EXPECT_EQ(rss.predictable(Ipv4Protocol::Tcp), ALOE_EXPECTED_RSS_HASHING_DEFAULT != 0);
    if constexpr (ALOE_EXPECTED_RSS_HASHING_DEFAULT != 0) {
        EXPECT_EQ(rss.key_length, key.size());
        EXPECT_EQ(rss.key[0], std::byte{0x42});
    }

    EXPECT_FALSE(describe_rss(configured, 2, &hash, {}).predictable(Ipv4Protocol::Tcp));
    hash.rss_key_len = 8;
    EXPECT_FALSE(describe_rss(configured, 2, &hash, groups).predictable(Ipv4Protocol::Tcp));
    hash.rss_key_len = addresses.rss_key_size;
    hash.rss_key     = nullptr;
    EXPECT_FALSE(describe_rss(configured, 2, &hash, groups).predictable(Ipv4Protocol::Tcp));
}

TEST(EthdevRss, UnsupportedInputFieldsPreventPredictionEvenWithAKeyAndTable) {
    auto configured               = addresses;
    configured.rss_types.ipv4_tcp = true;
    std::array<std::uint8_t, addresses.rss_key_size> key{};
    key[0] = 0x42;
    rte_eth_rss_conf hash{};
    hash.rss_key     = key.data();
    hash.rss_key_len = addresses.rss_key_size;
    hash.rss_hf      = RTE_ETH_RSS_NONFRAG_IPV4_TCP;
    std::array<rte_eth_rss_reta_entry64, 1> groups{};
    groups[0].reta[1]      = 1;
    groups[0].reta[3]      = 1;
    const auto predictable = [&] { return describe_rss(configured, 2, &hash, groups).predictable(Ipv4Protocol::Tcp); };

    hash.algorithm = RTE_ETH_HASH_FUNCTION_TOEPLITZ;
    ASSERT_TRUE(predictable());
    for (const auto algorithm : {RTE_ETH_HASH_FUNCTION_TOEPLITZ, RTE_ETH_HASH_FUNCTION_DEFAULT}) {
        hash.algorithm = algorithm;
        for (const auto field : {RTE_ETH_RSS_L3_SRC_ONLY,
                                 RTE_ETH_RSS_L3_DST_ONLY,
                                 RTE_ETH_RSS_L4_SRC_ONLY,
                                 RTE_ETH_RSS_L4_DST_ONLY,
                                 RTE_ETH_RSS_L4_CHKSUM,
                                 RTE_ETH_RSS_IPV4_CHKSUM}) {
            hash.rss_hf = RTE_ETH_RSS_IPV4 | RTE_ETH_RSS_NONFRAG_IPV4_TCP | field;
            EXPECT_FALSE(predictable()) << "the driver hashes different fields: " << field;
        }
    }
    hash.algorithm = RTE_ETH_HASH_FUNCTION_TOEPLITZ;
    hash.rss_hf    = RTE_ETH_RSS_NONFRAG_IPV4_TCP | RTE_ETH_RSS_L4_SRC_ONLY | RTE_ETH_RSS_L4_DST_ONLY;
    EXPECT_TRUE(predictable()) << "both selectors together include both ports";
}
