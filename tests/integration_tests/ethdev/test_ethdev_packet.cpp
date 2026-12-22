#include <aloe/ethdev>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <eal_environment.hpp>
#include <gtest/gtest.h>
#include <rte_errno.h>
#include <rte_lcore.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>

namespace {

    /// A pool of the test's own, so the packet is tested without a port.
    class EthdevPacket : public testing::Test {
    protected:
        rte_mempool* pool_ = rte_pktmbuf_pool_create(
            "packet-test", 63, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE, static_cast<int>(rte_socket_id()));

        ~EthdevPacket() override {
            rte_mempool_free(pool_);
        }

        void SetUp() override {
            ASSERT_NE(pool_, nullptr) << rte_strerror(rte_errno);
        }

        aloe::ethdev::Packet allocate() {
            rte_mbuf* mbuf = rte_pktmbuf_alloc(pool_);
            EXPECT_NE(mbuf, nullptr);
            return aloe::ethdev::Packet{mbuf};
        }
    };

}  // namespace

TEST_F(EthdevPacket, WrapsOneMbufAndFreesItToItsPool) {
    const unsigned before       = rte_mempool_avail_count(pool_);
    aloe::ethdev::Packet packet = allocate();
    ASSERT_FALSE(packet.empty());
    EXPECT_EQ(rte_mempool_avail_count(pool_), before - 1);
    EXPECT_EQ(packet.headroom(), RTE_PKTMBUF_HEADROOM);
    EXPECT_EQ(packet.headroom(), aloe::device::packet_headroom);
    EXPECT_EQ(packet.tailroom(), RTE_MBUF_DEFAULT_DATAROOM);
    EXPECT_EQ(packet.get()->nb_segs, 1);

    aloe::ethdev::Packet moved{std::move(packet)};
    EXPECT_TRUE(packet.empty());  // NOLINT(bugprone-use-after-move): the moved-from state is the point
    EXPECT_EQ(rte_mempool_avail_count(pool_), before - 1) << "moving frees nothing";
    moved = aloe::ethdev::Packet{};
    EXPECT_EQ(rte_mempool_avail_count(pool_), before) << "assigning over a packet frees its mbuf";

    rte_mbuf* raw = allocate().release();
    ASSERT_NE(raw, nullptr);
    EXPECT_EQ(rte_mempool_avail_count(pool_), before - 1) << "a released mbuf is the caller's";
    {
        const aloe::ethdev::Packet adopted{raw};
        EXPECT_EQ(adopted.get(), raw);
    }
    EXPECT_EQ(rte_mempool_avail_count(pool_), before) << "and freed again once adopted and destroyed";
}

TEST_F(EthdevPacket, ReplacingALentPacketLeavesOnlyTheLoanOnItsOldBuffer) {
    const auto before = rte_mempool_avail_count(pool_);
    {
        auto owner       = allocate();
        auto loan        = owner.lend();
        auto replacement = allocate();
        auto* next       = replacement.get();
        owner            = std::move(replacement);
        EXPECT_EQ(owner.get(), next);
        EXPECT_EQ(rte_mbuf_refcnt_read(loan.get()), 1);
        EXPECT_EQ(rte_mempool_avail_count(pool_), before - 2);
        owner = aloe::ethdev::Packet{};
        EXPECT_EQ(rte_mempool_avail_count(pool_), before - 1);
        owner = std::move(loan);
        EXPECT_EQ(rte_mbuf_refcnt_read(owner.get()), 1);
    }
    EXPECT_EQ(rte_mempool_avail_count(pool_), before);
}

TEST_F(EthdevPacket, GrowsAndShrinksThroughTheMbuf) {
    aloe::ethdev::Packet packet = allocate();
    ASSERT_TRUE(packet.append(100).has_value());
    ASSERT_TRUE(packet.prepend(14).has_value());
    EXPECT_EQ(packet.size(), 114);
    EXPECT_EQ(packet.get()->data_len, 114);
    EXPECT_EQ(packet.get()->pkt_len, 114);
    EXPECT_EQ(packet.data().data(), rte_pktmbuf_mtod(packet.get(), std::byte*));
    EXPECT_FALSE(packet.prepend(200).has_value());
    EXPECT_FALSE(packet.append(4000).has_value());
    packet.trim_front(14);
    packet.trim_back(100);
    EXPECT_EQ(packet.size(), 0);
    EXPECT_EQ(packet.headroom(), aloe::device::packet_headroom);
}

TEST_F(EthdevPacket, ReadsReceiveMetadataFromTheOffloadFlags) {
    aloe::ethdev::Packet packet = allocate();
    EXPECT_EQ(packet.rx(), aloe::device::RxMetadata{});

    packet.get()->ol_flags = RTE_MBUF_F_RX_RSS_HASH | RTE_MBUF_F_RX_IP_CKSUM_GOOD | RTE_MBUF_F_RX_L4_CKSUM_BAD;
    packet.get()->hash.rss = 0x1234'5678;
    const aloe::device::RxMetadata rx = packet.rx();
    EXPECT_EQ(rx.rss_hash, 0x1234'5678U);
    EXPECT_EQ(rx.l3, aloe::device::ChecksumVerdict::Good);
    EXPECT_EQ(rx.l4, aloe::device::ChecksumVerdict::Bad);

    packet.get()->ol_flags = RTE_MBUF_F_RX_IP_CKSUM_NONE | RTE_MBUF_F_RX_L4_CKSUM_NONE;
    EXPECT_EQ(packet.rx().l3, aloe::device::ChecksumVerdict::Unknown) << "both bits set means not checked";
    EXPECT_EQ(packet.rx().l4, aloe::device::ChecksumVerdict::Unknown);
    EXPECT_FALSE(packet.rx().rss_hash.has_value());
}

TEST_F(EthdevPacket, WritesTransmitMetadataToTheOffloadFlags) {
    aloe::ethdev::Packet packet = allocate();
    const aloe::device::TxMetadata tcp{.l2_length          = 14,
                                       .l3_length          = 20,
                                       .fill_ipv4_checksum = true,
                                       .fill_l4_checksum   = aloe::device::L4Checksum::Tcp};
    packet.set_tx(tcp);
    EXPECT_EQ(packet.get()->l2_len, 14);
    EXPECT_EQ(packet.get()->l3_len, 20);
    EXPECT_EQ(packet.get()->ol_flags, RTE_MBUF_F_TX_IPV4 | RTE_MBUF_F_TX_IP_CKSUM | RTE_MBUF_F_TX_TCP_CKSUM);
    EXPECT_EQ(packet.tx(), tcp);

    packet.set_tx(
        aloe::device::TxMetadata{.l2_length = 14, .l3_length = 20, .fill_l4_checksum = aloe::device::L4Checksum::Udp});
    EXPECT_EQ(packet.get()->ol_flags, RTE_MBUF_F_TX_IPV4 | RTE_MBUF_F_TX_UDP_CKSUM);
    EXPECT_EQ(packet.tx().fill_l4_checksum, aloe::device::L4Checksum::Udp);
    EXPECT_FALSE(packet.tx().fill_ipv4_checksum);

    packet.set_tx(aloe::device::TxMetadata{});
    EXPECT_EQ(packet.get()->ol_flags, 0);
    EXPECT_EQ(packet.tx(), aloe::device::TxMetadata{});
}

TEST_F(EthdevPacket, EmptyPacketsHaveNoRoom) {
    aloe::ethdev::Packet packet;
    EXPECT_TRUE(packet.empty());
    EXPECT_EQ(packet.size(), 0);
    EXPECT_EQ(packet.headroom(), 0);
    EXPECT_EQ(packet.tailroom(), 0);
    EXPECT_FALSE(packet.prepend(1).has_value());
    EXPECT_FALSE(packet.append(1).has_value());
    EXPECT_EQ(packet.get(), nullptr);
    packet.set_tx(aloe::device::TxMetadata{.l2_length = 14});
    EXPECT_EQ(packet.tx(), aloe::device::TxMetadata{}) << "nothing to write to";
}

TEST_F(EthdevPacket, LendsASecondHandleOverTheSameMbuf) {
    const unsigned before       = rte_mempool_avail_count(pool_);
    aloe::ethdev::Packet packet = allocate();
    ASSERT_TRUE(packet.append(10).has_value());
    const aloe::device::TxMetadata tx{.l2_length = 14, .l3_length = 20};
    packet.set_tx(tx);
    EXPECT_FALSE(packet.lent());

    aloe::ethdev::Packet handle = packet.lend();
    EXPECT_TRUE(packet.lent());
    EXPECT_EQ(handle.get(), packet.get()) << "one mbuf, two handles";
    EXPECT_EQ(rte_mbuf_refcnt_read(packet.get()), 2);
    EXPECT_EQ(handle.size(), 10);
    EXPECT_EQ(handle.tx(), tx) << "the handle carries the transmit metadata as of the lend";
    EXPECT_EQ(rte_mempool_avail_count(pool_), before - 1);

    handle = aloe::ethdev::Packet{};
    EXPECT_FALSE(packet.lent()) << "back once the handle is gone";
    EXPECT_EQ(rte_mbuf_refcnt_read(packet.get()), 1);
    EXPECT_EQ(rte_mempool_avail_count(pool_), before - 1) << "dropping the handle frees nothing";
    EXPECT_EQ(packet.size(), 10);

    packet = aloe::ethdev::Packet{};
    EXPECT_EQ(rte_mempool_avail_count(pool_), before) << "the lender frees the mbuf when it is the last handle";
}

TEST_F(EthdevPacket, ADroppedLenderFreesWhenTheLastHandleGoes) {
    const unsigned before = rte_mempool_avail_count(pool_);
    aloe::ethdev::Packet handle;
    {
        aloe::ethdev::Packet packet = allocate();
        handle                      = packet.lend();
    }
    EXPECT_EQ(rte_mempool_avail_count(pool_), before - 1) << "the handle keeps the mbuf alive";
    EXPECT_EQ(rte_mbuf_refcnt_read(handle.get()), 1);
    handle = aloe::ethdev::Packet{};
    EXPECT_EQ(rte_mempool_avail_count(pool_), before) << "freed exactly once, by the last handle";
}

TEST_F(EthdevPacket, AHandleCanBeLentAgainOnceItIsBack) {
    aloe::ethdev::Packet packet = allocate();
    {
        const aloe::ethdev::Packet first = packet.lend();
        EXPECT_TRUE(packet.lent());
    }
    EXPECT_FALSE(packet.lent());
    const aloe::ethdev::Packet second = packet.lend();
    EXPECT_TRUE(packet.lent());
    EXPECT_EQ(rte_mbuf_refcnt_read(packet.get()), 2);
}
