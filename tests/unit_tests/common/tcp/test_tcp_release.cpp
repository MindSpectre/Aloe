#include <algorithm>
#include <aloe/core>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/net>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>
#include <tcp_fixture.hpp>

// `release()` during a close (the life-cycle design, "Ownership: what `release()` means" and "A released connection"):
// after `shutdown_write()`, in FinWait1, FinWait2, Closing or LastAck with nothing unread, the stack takes the
// connection and finishes the close, with no RST; with bytes unread `release()` resets, as Linux's `__tcp_close` does.
// A released connection raises no event and takes no payload; it ends when its close completes, when data arrives
// before the peer's FIN (a RST built from the segment; after the FIN data is refused, as on an owned connection), when
// its resends reach the smaller of `released_retries` and `data_retries` or the user timeout, when in FinWait2 the
// peer's FIN does not come within `max(fin_wait2_timeout, 3.5 RTO)`, when the final ACK grace expires or when the peer
// resets it. A fixture's handshake has a round trip of zero, so the RTO is `rto_min`, 200 ms, doubling, and the wheel
// fires a timer once per advance: time moves in steps of at most one interval of the schedule under test.
namespace {

    using namespace std::chrono_literals;
    using aloe::fabric::EmulatedOffloads;
    using aloe::frames::ParsedFrame;
    using aloe::frames::TcpPeer;
    using aloe::tcp::State;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using aloe::wire::TcpSequence;

    /// One of the four states a close passes through before it is complete, by name.
    struct Stage {
        std::string_view name{};
        State state = State::FinWait1;
    };

    constexpr std::array closing_stages{
        Stage{.name = "FinWait1", .state = State::FinWait1},
        Stage{.name = "FinWait2", .state = State::FinWait2},
        Stage{.name = "Closing",  .state = State::Closing },
        Stage{.name = "LastAck",  .state = State::LastAck },
    };

    [[nodiscard]] std::vector<std::byte> text(const char* s) {
        std::vector<std::byte> out;
        for (; *s != '\0'; ++s) {
            out.push_back(static_cast<std::byte>(*s));
        }
        return out;
    }

    /// `frame` is RFC 793's reset for a segment that carried an ACK: flags exactly RST, at `sequence`.
    void expect_reset_from_segment(const ParsedFrame& frame, const TcpSequence sequence) {
        ASSERT_TRUE(frame.tcp.has_value());
        EXPECT_EQ(frame.tcp->flags, TcpFlags{TcpFlag::Rst});
        EXPECT_EQ(frame.tcp->sequence, sequence) << "<SEQ=SEG.ACK>";
    }

    /// The brick over a fabric port, with connections taken into their close.
    class TcpRelease : public aloe::testing::TcpFixture {
    protected:
        /**
         * A passive open from `peer` with `unread` bytes of the peer's held unread, taken to `state`: FinWait1 by
         * `shutdown_write()`, FinWait2 by the peer's ACK of our FIN, Closing by the peer's FIN before that ACK, LastAck
         * by the peer's FIN and then `shutdown_write()`. Everything the stack sent is collected and every event
         * drained, so the test starts from silence; the peer saw our FIN only in FinWait2. Null, with the failure
         * added, otherwise.
         */
        [[nodiscard]] Connection* closing(TcpPeer& peer, const State state, const std::size_t unread = 0) {
            Connection* c = open_passive(peer);
            if (c == nullptr) {
                return nullptr;
            }
            if (unread > 0) {
                receive(peer.data(aloe::frames::pattern(unread)));
            }
            if (state == State::LastAck) {
                receive(peer.fin());
            }
            c->shutdown_write();
            const auto sent = collect();
            const auto fin  = std::ranges::find_if(
                sent, [](const ParsedFrame& frame) { return frame.tcp && frame.tcp->flags.has(TcpFlag::Fin); });
            if (fin == sent.end()) {
                ADD_FAILURE() << "shutdown_write() sent no FIN";
                return nullptr;
            }
            if (state == State::FinWait2) {
                receive(peer.ack(*fin));
            } else if (state == State::Closing) {
                receive(peer.fin());
            }
            std::ignore = collect();
            for (auto event = poll(); event.has_value(); event = poll()) {
                std::ignore = event;  // drained: the test starts with no event pending
            }
            if (c->state() != state || c->unread().size_bytes() != unread) {
                ADD_FAILURE() << "the close did not reach the state asked for, with " << unread << " bytes unread";
                return nullptr;
            }
            return c;
        }
    };

    using TcpReleaseRefusing = aloe::testing::TcpRefusingFixture;

    /// The brick over an ARP cache whose entries are stale after 50 ms and gone after 100 ms, with a peer that answers
    /// no ARP: a connection idle for longer finds no next hop for its FIN. Three polls bound the wait for one.
    class TcpReleaseNextHopGone : public aloe::testing::TcpFixture {
    protected:
        TcpReleaseNextHopGone()
            : aloe::testing::TcpFixture{aloe::testing::stack_config(), arp_expiring()} {
            configure_tcp({.unresolved_polls = 3});
        }

    private:
        [[nodiscard]] static aloe::net::LearnedNeighboursConfig arp_expiring() {
            return {.reachable = 50ms, .expire = 100ms};
        }
    };

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpRelease,
                             ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpReleaseRefusing,
                             ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpReleaseNextHopGone,
                             ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

}  // namespace

TEST_P(TcpRelease, ReleaseAfterCloseSendsNoReset) {
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    for (const Stage& stage : closing_stages) {
        SCOPED_TRACE(stage.name);
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        Connection* c = closing(peer, stage.state);
        ASSERT_NE(c, nullptr);
        const std::uint32_t index    = c->index();
        const std::size_t slots      = tcp_->slots_in_use();
        const std::uint64_t released = tcp_->counters().connections_released;
        c->release();
        EXPECT_TRUE(collect().empty()) << "nothing sent";
        EXPECT_EQ(tcp_->counters().resets_sent, 0U);
        EXPECT_EQ(tcp_->slots_in_use(), slots) << "the stack holds the slot until the close ends";
        EXPECT_TRUE(tcp_->in_use(index));
        EXPECT_EQ(tcp_->counters().connections_released, released + 1);
        EXPECT_FALSE(tcp_->connection(index).owned());
        EXPECT_EQ(tcp_->connection(index).state(), stage.state) << "the close goes on";
    }
}

TEST_P(TcpRelease, ReleaseWithUnreadBytesResets) {
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    for (const Stage& stage : closing_stages) {
        SCOPED_TRACE(stage.name);
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        Connection* c = closing(peer, stage.state, 4);
        ASSERT_NE(c, nullptr);
        const TcpSequence next     = c->committed();  // SND.NXT, past our FIN
        const std::uint64_t resets = tcp_->counters().release_resets_unread;
        c->release();
        const auto frames = collect();
        ASSERT_EQ(frames.size(), 1U) << "one RST";
        EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Rst, TcpFlag::Ack}));
        EXPECT_EQ(frames[0].tcp->sequence, next);
        EXPECT_EQ(tcp_->counters().release_resets_unread, resets + 1);
        EXPECT_EQ(tcp_->counters().connections_released, 0U);
        EXPECT_EQ(tcp_->slots_in_use(), 0U);
        EXPECT_EQ(tcp_->pending_events(), 0U);
    }
}

TEST_P(TcpRelease, WhatIsHeldAboveAGapIsNotUnread) {
    peer_.set_sack_permitted(true);
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const std::size_t nodes = tcp_->nodes_available();
    receive(peer_.segment(
        {TcpFlag::Psh, TcpFlag::Ack}, aloe::frames::pattern(100), peer_.snd_nxt() + 1000U, peer_.rcv_nxt()));
    ASSERT_EQ(c->out_of_order_segments(), 1U);
    ASSERT_EQ(tcp_->nodes_available(), nodes - 1);
    ASSERT_TRUE(c->unread().empty());
    std::ignore = collect();  // the ACK with its SACK block
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U) << "the FIN";
    c->release();
    EXPECT_TRUE(collect().empty()) << "no RST: what is held above a gap is not unread";
    EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    EXPECT_EQ(tcp_->counters().connections_released, 1U);
    EXPECT_EQ(tcp_->nodes_available(), nodes) << "the held packet went back to the pool";
}

TEST_P(TcpRelease, AReleasedConnectionResendsItsFinAndCompletes) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto first = collect();
    ASSERT_EQ(first.size(), 1U);
    ASSERT_TRUE(first[0].tcp->flags.has(TcpFlag::Fin));
    c->release();
    EXPECT_EQ(tcp_->pending_events(), 0U);
    advance(100ms);
    EXPECT_TRUE(collect().empty()) << "nothing at 100 ms";
    EXPECT_EQ(tcp_->pending_events(), 0U);
    advance(100ms);
    auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the FIN again at 200 ms";
    EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Fin, TcpFlag::Ack}));
    EXPECT_EQ(frames[0].tcp->sequence, first[0].tcp->sequence) << "the FIN keeps its number";
    EXPECT_EQ(tcp_->pending_events(), 0U);
    receive(peer_.ack(frames[0]));
    EXPECT_EQ(tcp_->pending_events(), 0U) << "no Acked";
    EXPECT_TRUE(collect().empty());
    receive(peer_.fin());
    frames = collect_queued();
    ASSERT_EQ(frames.size(), 1U) << "the ACK of the peer's FIN, at once";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    EXPECT_EQ(tcp_->counters().connections_closed, 1U);
    EXPECT_EQ(tcp_->pending_events(), 0U) << "no PeerClosed, no Closed";
    // The life-cycle design: "A connection enters it when the close that this side began is complete": the released
    // connection waits in TimeWait, and its slot is free once `time_wait`, 60 s, has passed.
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    EXPECT_EQ(tcp_->slots_in_use(), 1U);
    advance(59900ms);
    EXPECT_EQ(tcp_->slots_in_use(), 1U) << "at 59.9 s";
    advance(100ms);
    EXPECT_EQ(tcp_->slots_in_use(), 0U) << "free at 60 s";
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U);
}

TEST_P(TcpRelease, ReleaseDropsAPendingEvent) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    ASSERT_EQ(c->state(), State::FinWait2);
    ASSERT_EQ(tcp_->pending_events(), 1U) << "Acked, not polled";
    c->release();
    EXPECT_EQ(tcp_->pending_events(), 0U) << "gone with the release";
    receive(peer_.fin());
    EXPECT_EQ(tcp_->pending_events(), 0U) << "no PeerClosed, no Closed";
    EXPECT_FALSE(poll().has_value());
}

TEST_P(TcpRelease, DataForAReleasedConnectionIsReset) {
    enum class Data : std::uint8_t { Payload, PayloadWithFin, FinAboveRcvNxt };
    struct Case {
        std::string_view name{};
        State state = State::FinWait1;
        Data data   = Data::Payload;
    };
    std::uint16_t peer_port     = aloe::testing::tcp_peer_port;
    std::uint64_t reset_on_data = 0;
    for (const Case& run : {
             Case{.name = "payload at RCV.NXT in FinWait1",        .state = State::FinWait1, .data = Data::Payload       },
             Case{.name = "payload with a FIN in FinWait1",        .state = State::FinWait1, .data = Data::PayloadWithFin},
             Case{.name  = "a bare FIN above RCV.NXT in FinWait1",
                  .state = State::FinWait1,
                  .data  = Data::FinAboveRcvNxt                                                                          },
             Case{.name = "payload at RCV.NXT in FinWait2",        .state = State::FinWait2, .data = Data::Payload       },
             Case{.name = "payload with a FIN in FinWait2",        .state = State::FinWait2, .data = Data::PayloadWithFin},
             Case{.name  = "a bare FIN above RCV.NXT in FinWait2",
                  .state = State::FinWait2,
                  .data  = Data::FinAboveRcvNxt                                                                          },
    }) {
        SCOPED_TRACE(run.name);
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        Connection* c = closing(peer, run.state);
        ASSERT_NE(c, nullptr);
        c->release();
        const TcpSequence acknowledgement = peer.rcv_nxt();  // SND.UNA in FinWait1, SND.NXT in FinWait2
        switch (run.data) {
            case Data::Payload:
                receive(peer.segment(
                    {TcpFlag::Psh, TcpFlag::Ack}, aloe::frames::pattern(10), peer.snd_nxt(), acknowledgement));
                break;
            case Data::PayloadWithFin:
                receive(peer.segment({TcpFlag::Psh, TcpFlag::Ack, TcpFlag::Fin},
                                     aloe::frames::pattern(10),
                                     peer.snd_nxt(),
                                     acknowledgement));
                break;
            case Data::FinAboveRcvNxt:
                receive(peer.segment({TcpFlag::Fin, TcpFlag::Ack}, {}, peer.snd_nxt() + 10U, acknowledgement));
                break;
        }
        const auto frames = collect();
        ASSERT_EQ(frames.size(), 1U) << "one RST";
        expect_reset_from_segment(frames[0], acknowledgement);
        EXPECT_EQ(tcp_->counters().released_reset_on_data, ++reset_on_data);
        EXPECT_EQ(tcp_->slots_in_use(), 0U);
        EXPECT_EQ(tcp_->pending_events(), 0U);
    }
}

TEST_P(TcpRelease, DataAfterThePeersFinIsNotAReset) {
    // In Closing and LastAck the peer's FIN has arrived: payload past it is refused as on an owned connection, counted
    // in `dropped_unexpected` and acknowledged at once, and the close goes on.
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    for (const State state : {State::Closing, State::LastAck}) {
        SCOPED_TRACE(state == State::Closing ? "Closing" : "LastAck");
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        Connection* c = closing(peer, state);
        ASSERT_NE(c, nullptr);
        const std::uint32_t index         = c->index();
        const TcpSequence fin_end         = c->committed();
        const std::uint64_t unexpected    = tcp_->counters().dropped_unexpected;
        const std::uint64_t closed_before = tcp_->counters().connections_closed;
        c->release();
        receive(peer.segment({TcpFlag::Psh, TcpFlag::Ack}, aloe::frames::pattern(10), peer.snd_nxt(), peer.rcv_nxt()));
        const auto frames = collect();
        ASSERT_EQ(frames.size(), 1U) << "the ACK of the refused data";
        EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack}) << "no RST";
        EXPECT_EQ(tcp_->counters().released_reset_on_data, 0U);
        EXPECT_EQ(tcp_->counters().dropped_unexpected, unexpected + 1);
        EXPECT_TRUE(tcp_->in_use(index)) << "the slot is still taken";
        EXPECT_EQ(tcp_->connection(index).state(), state);
        receive(peer.segment({TcpFlag::Ack}, {}, peer.snd_nxt(), fin_end));  // the ACK of our FIN
        EXPECT_TRUE(collect().empty());
        // The life-cycle design: "A connection enters it when the close that this side began is complete": in Closing
        // the close was ours first, and the released connection waits, its slot held; LastAck ends with the slot free.
        if (state == State::Closing) {
            EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait) << "the close completed";
            EXPECT_TRUE(tcp_->in_use(index));
        } else {
            EXPECT_FALSE(tcp_->in_use(index)) << "the close completed";
        }
        EXPECT_EQ(tcp_->counters().connections_closed, closed_before + 1);
        EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    }
}

TEST_P(TcpRelease, AnAckOrTheFinInOrderIsNotData) {
    Connection* c = closing(peer_, State::FinWait1);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->release();
    receive(peer_.ack());  // acknowledges SND.UNA, below our FIN
    EXPECT_TRUE(collect().empty());
    EXPECT_TRUE(tcp_->in_use(index)) << "a pure ACK is not data";
    EXPECT_EQ(tcp_->connection(index).state(), State::FinWait1);
    receive(peer_.fin());  // at RCV.NXT, crossing ours
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the ACK of the peer's FIN";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    EXPECT_EQ(tcp_->counters().released_reset_on_data, 0U);
    EXPECT_TRUE(tcp_->in_use(index)) << "the FIN in order is not data";
    EXPECT_EQ(tcp_->connection(index).state(), State::Closing);
}

TEST_P(TcpRelease, TheAckOfTheFinThatAlsoBringsDataResets) {
    Connection* c = closing(peer_, State::FinWait1);
    ASSERT_NE(c, nullptr);
    const TcpSequence fin_acknowledged = c->committed();
    c->release();
    // Linux's tcp_rcv_state_process (tcp_input.c:7424-7432): the ACK of an orphan's FIN that carries data resets it.
    receive(peer_.segment({TcpFlag::Psh, TcpFlag::Ack}, aloe::frames::pattern(10), peer_.snd_nxt(), fin_acknowledged));
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one RST";
    expect_reset_from_segment(frames[0], fin_acknowledged);
    EXPECT_EQ(tcp_->counters().released_reset_on_data, 1U);
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
}

TEST_P(TcpRelease, AReleasedConnectionGetsReleasedRetries) {
    configure_tcp({.released_retries = 2});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto first = collect();
    ASSERT_EQ(first.size(), 1U);
    const std::uint32_t index = c->index();
    c->release();
    // The FIN again at 200 and 600 ms, the RTO doubling from 200 ms; the third expiry, at 1.4 s, finds the cap.
    for (std::int64_t step = 1; step < 14; ++step) {
        advance(100ms);
        const auto frames = collect();
        if (step == 2 || step == 6) {
            ASSERT_EQ(frames.size(), 1U) << "the FIN again at " << step * 100 << " ms";
            EXPECT_EQ(frames[0].tcp->flags, (TcpFlags{TcpFlag::Fin, TcpFlag::Ack}));
            EXPECT_EQ(frames[0].tcp->sequence, first[0].tcp->sequence);
        } else {
            EXPECT_TRUE(frames.empty()) << "nothing at " << step * 100 << " ms";
        }
        EXPECT_TRUE(tcp_->in_use(index)) << "still held at " << step * 100 << " ms";
        EXPECT_EQ(tcp_->pending_events(), 0U);
    }
    advance(100ms);
    EXPECT_TRUE(collect().empty()) << "nothing sent at the end";
    EXPECT_FALSE(tcp_->in_use(index));
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    EXPECT_EQ(tcp_->counters().released_timed_out, 1U);
    EXPECT_EQ(tcp_->counters().connections_timed_out, 0U);
    EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U);
    EXPECT_FALSE(poll().has_value());
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_P(TcpRelease, TheSmallerCapApplies) {
    configure_tcp({.data_retries = 1});
    ASSERT_EQ(tcp_->config().released_retries, 8U) << "at its default";
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U);
    const std::uint32_t index = c->index();
    c->release();
    // One resend at 200 ms; the expiry at 600 ms finds the smaller cap, data_retries' one.
    for (std::int64_t step = 1; step < 6; ++step) {
        advance(100ms);
        EXPECT_EQ(collect().size(), step == 2 ? 1U : 0U) << "at " << step * 100 << " ms";
        EXPECT_TRUE(tcp_->in_use(index)) << "still held at " << step * 100 << " ms";
    }
    advance(100ms);
    EXPECT_TRUE(collect().empty());
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at 600 ms";
    EXPECT_EQ(tcp_->counters().released_timed_out, 1U);
}

TEST_P(TcpRelease, AnAnsweredClosedWindowDoesNotKeepIt) {
    configure_tcp({.released_retries = 2});
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    for (const bool released : {true, false}) {
        SCOPED_TRACE(released ? "released" : "owned");
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        Connection* c = open_passive(peer);
        ASSERT_NE(c, nullptr);
        const std::uint32_t index = c->index();
        peer.set_window(0);
        receive(peer.ack());
        ASSERT_TRUE(c->probing()) << "a zero window with nothing in flight is probed";
        c->shutdown_write();
        ASSERT_TRUE(collect().empty()) << "the FIN waits for the window";
        if (released) {
            c->release();
        }
        // The probe timer runs out 200 ms, 400 ms and 800 ms apart, at 200 ms, 600 ms and 1.4 s, and each probe is
        // answered with the window still zero. A released connection's every expiry counts towards its cap, answered
        // or not, so the third finds two and ends it with nothing sent; an owned one sends its third probe and stays.
        for (std::int64_t step = 1; step <= 14; ++step) {
            advance(100ms);
            const auto frames = collect();
            if (step == 2 || step == 6 || (!released && step == 14)) {
                ASSERT_EQ(frames.size(), 1U) << "a probe at " << step * 100 << " ms";
                EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
                receive(peer.ack());  // answered, the window still zero
                EXPECT_TRUE(collect().empty());
            } else {
                EXPECT_TRUE(frames.empty()) << "nothing at " << step * 100 << " ms";
            }
            if (step < 14) {
                EXPECT_TRUE(tcp_->in_use(index)) << "held at " << step * 100 << " ms";
            }
        }
        if (released) {
            EXPECT_FALSE(tcp_->in_use(index)) << "freed at the third expiry";
            EXPECT_EQ(tcp_->counters().released_timed_out, 1U);
        } else {
            EXPECT_TRUE(tcp_->in_use(index)) << "an owned connection the peer answers is kept";
            EXPECT_EQ(c->state(), State::FinWait1);
            EXPECT_TRUE(c->probing());
            EXPECT_EQ(tcp_->counters().connections_timed_out, 0U);
            for (auto event = poll(); event.has_value(); event = poll()) {
                EXPECT_FALSE(event->events.timed_out());
            }
        }
    }
}

TEST_P(TcpRelease, ResendsIntoAnAnsweredClosedWindowDoNotKeepIt) {
    configure_tcp({.released_retries = 2});
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    for (const bool released : {true, false}) {
        SCOPED_TRACE(released ? "released" : "owned");
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        Connection* c = open_passive(peer);
        ASSERT_NE(c, nullptr);
        const std::uint32_t index = c->index();
        ASSERT_EQ(c->try_send(text("data")), 4U);
        c->shutdown_write();
        ASSERT_EQ(collect().size(), 2U) << "the data and the FIN";
        peer.set_window(0);
        receive(peer.ack());  // acknowledges nothing new and closes the window, with the data and the FIN in flight
        ASSERT_TRUE(collect().empty());
        ASSERT_FALSE(c->probing()) << "something is in flight: the RTO runs, not the probe";
        if (released) {
            c->release();
        }
        // The RTO runs out 200 ms, 400 ms and 800 ms apart, at 200 ms, 600 ms and 1.4 s. Each expiry marks the data and
        // the FIN lost (no SACK: every entry) and resends the head, the data; the peer answers with the window still
        // zero, so the FIN stays marked until the window opens. Each expiry clears the duplicate count.
        // A released connection's every
        // expiry counts towards its cap, answered or not, so the third finds two and ends it with nothing sent; an
        // owned one counts its expiries at a closed window with the zero-window probes, which every answer clears, so
        // it resends a third time and stays.
        for (std::int64_t step = 1; step <= 14; ++step) {
            advance(100ms);
            const auto frames = collect();
            if (step == 2 || step == 6 || (!released && step == 14)) {
                ASSERT_EQ(frames.size(), 1U) << "the data again at " << step * 100 << " ms";
                EXPECT_FALSE(frames[0].tcp->flags.has(TcpFlag::Fin));
                EXPECT_EQ(aloe::frames::tcp_payload(frames[0]).size(), 4U);
                receive(peer.ack());  // answered, the window still zero
                EXPECT_TRUE(collect().empty()) << "the closed window holds the FIN";
                EXPECT_EQ(tcp_->connection(index).lost_bytes(), 1U);
            } else {
                EXPECT_TRUE(frames.empty()) << "nothing at " << step * 100 << " ms";
            }
            if (step < 14) {
                EXPECT_TRUE(tcp_->in_use(index)) << "held at " << step * 100 << " ms";
            }
        }
        if (released) {
            EXPECT_FALSE(tcp_->in_use(index)) << "freed at the third expiry";
            EXPECT_EQ(tcp_->counters().released_timed_out, 1U);
        } else {
            EXPECT_TRUE(tcp_->in_use(index)) << "an owned connection the peer answers is kept";
            EXPECT_EQ(c->state(), State::FinWait1);
            EXPECT_EQ(tcp_->counters().connections_timed_out, 0U);
            for (auto event = poll(); event.has_value(); event = poll()) {
                EXPECT_FALSE(event->events.timed_out());
            }
        }
    }
}

TEST_P(TcpRelease, AnAckOfNewDataClearsTheCount) {
    configure_tcp({.released_retries = 2});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(text("data")), 4U);
    const TcpSequence data_end = c->committed();
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 2U) << "the data and the FIN";
    const std::uint32_t index = c->index();
    c->release();
    const auto& held = tcp_->connection(index);
    // The RTO at 200 ms resends the data, the head, and backs off to 400 ms. The peer acknowledges the data alone at
    // 300 ms: the count is cleared; the resent data gives no sample (Karn's rule: the peer sends no timestamps), so the
    // RTO stays 400 ms, and the FIN, marked lost by the expiry, goes again with the ACK, the RTO restarted from 300 ms.
    // The expiries at 700 ms and 1.5 s count one and two and resend it; the one at 3.1 s finds the cap.
    advance(100ms);
    EXPECT_TRUE(collect().empty());
    advance(100ms);
    auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the data again at 200 ms";
    EXPECT_FALSE(frames[0].tcp->flags.has(TcpFlag::Fin));
    EXPECT_EQ(held.retransmit_count(), 1U);
    advance(100ms);
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), data_end));
    EXPECT_EQ(held.retransmit_count(), 0U) << "an ACK of new data clears the count";
    frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the FIN, resent with the ACK";
    EXPECT_TRUE(frames[0].tcp->flags.has(TcpFlag::Fin));
    for (std::int64_t step = 4; step <= 30; ++step) {
        advance(100ms);
        frames = collect();
        if (step == 7 || step == 15) {
            ASSERT_EQ(frames.size(), 1U) << "the FIN again at " << step * 100 << " ms";
            EXPECT_TRUE(frames[0].tcp->flags.has(TcpFlag::Fin));
        } else {
            EXPECT_TRUE(frames.empty()) << "nothing at " << step * 100 << " ms";
        }
        EXPECT_TRUE(tcp_->in_use(index)) << "held at " << step * 100 << " ms";
    }
    EXPECT_EQ(held.retransmit_count(), 2U) << "two expiries since the ACK";
    advance(100ms);
    EXPECT_TRUE(collect().empty());
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at 3.1 s, the third expiry after the ACK";
    EXPECT_EQ(tcp_->counters().released_timed_out, 1U);
}

TEST_P(TcpRelease, TheUserTimeoutFreesIt) {
    configure_tcp({.user_timeout = 500ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U);
    const std::uint32_t index = c->index();
    c->release();
    // The FIN again at 200 ms; the RTO's next moment, 600 ms, is clamped to the user timeout's, 500 ms after the FIN
    // first left.
    for (std::int64_t step = 1; step < 5; ++step) {
        advance(100ms);
        EXPECT_EQ(collect().size(), step == 2 ? 1U : 0U) << "at " << step * 100 << " ms";
        EXPECT_TRUE(tcp_->in_use(index));
    }
    advance(100ms);
    EXPECT_TRUE(collect().empty()) << "nothing sent at the end";
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at 500 ms";
    EXPECT_EQ(tcp_->counters().released_timed_out, 1U);
    EXPECT_EQ(tcp_->counters().connections_timed_out, 0U);
    EXPECT_EQ(tcp_->counters().connections_user_timed_out, 0U);
}

TEST_P(TcpReleaseNextHopGone, AFinThatFindsNoNextHopEndsItWhenThePollsRunOut) {
    // The ordinary close of an idle connection over the learning brick, once the neighbour's entry has expired: the FIN
    // finds no next hop at `shutdown_write()` and waits for ARP on the poll, every `unresolved_retry`, 10 ms. The
    // release in FinWait1 hands it to the stack, and the third poll that finds no next hop gives it up: freed in
    // silence, counted in `released_timed_out`, as a released connection whose peer stopped answering.
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    advance(200ms);  // idle past the entry's expiry at 100 ms; nothing is armed
    ASSERT_TRUE(collect().empty());
    c->shutdown_write();
    const auto at_close = collect();
    ASSERT_EQ(at_close.size(), 1U);
    EXPECT_TRUE(at_close[0].arp.has_value()) << "an ARP request, and no FIN";
    ASSERT_EQ(c->state(), State::FinWait1);
    const std::uint32_t index = c->index();
    c->release();
    EXPECT_EQ(tcp_->counters().connections_released, 1U);
    for (std::int64_t poll_count = 1; poll_count < 3; ++poll_count) {
        advance(10ms);
        const auto frames = collect();
        EXPECT_TRUE(std::ranges::none_of(frames, [](const ParsedFrame& frame) { return frame.tcp.has_value(); }))
            << "no FIN at poll " << poll_count;
        EXPECT_TRUE(tcp_->in_use(index)) << "held after poll " << poll_count;
    }
    advance(10ms);
    EXPECT_TRUE(std::ranges::none_of(collect(), [](const ParsedFrame& frame) { return frame.tcp.has_value(); }))
        << "nothing sent at the end";
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at the third poll";
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    EXPECT_EQ(tcp_->table_size(), 0U);
    EXPECT_EQ(tcp_->counters().released_timed_out, 1U);
    EXPECT_EQ(tcp_->counters().connections_unresolved, 0U) << "counted for an owned connection only";
    EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U);
    EXPECT_FALSE(poll().has_value()) << "no event";
    EXPECT_EQ(wheel_.pending(), 0U) << "nothing left armed";
}

TEST_P(TcpRelease, AReleasedFinWait2IsFreedByItsTimer) {
    configure_tcp({.fin_wait2_timeout = 2s});
    Connection* c = closing(peer_, State::FinWait2);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->release();
    // The wait runs from the release for max(fin_wait2_timeout, 3.5 RTO): the RTO is 200 ms, so the setting decides.
    for (std::int64_t step = 1; step <= 3; ++step) {
        advance(500ms);
        EXPECT_TRUE(collect().empty()) << "nothing at " << step * 500 << " ms";
        EXPECT_TRUE(tcp_->in_use(index)) << "held at " << step * 500 << " ms";
    }
    advance(500ms);
    EXPECT_TRUE(collect().empty()) << "nothing sent at the end";
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at 2 s";
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    EXPECT_EQ(tcp_->counters().released_fin_wait2_timeouts, 1U);
    EXPECT_EQ(tcp_->counters().released_timed_out, 0U);
    EXPECT_EQ(tcp_->counters().connections_closed, 0U);
    EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U);
    EXPECT_FALSE(poll().has_value());
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_P(TcpRelease, TheTimeRunsFromTheAckOfTheFin) {
    configure_tcp({.fin_wait2_timeout = 2s});
    Connection* c = closing(peer_, State::FinWait1);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    const TcpSequence fin_end = c->committed();
    const auto& held          = tcp_->connection(index);
    c->release();
    // The peer acknowledges our FIN 100 ms after the release, before the RTO's first expiry at 200 ms, so nothing went
    // again; the ACK's sample of 100 ms leaves the RTO at 212.5 ms, 12.5 ms of srtt over the 200 ms floor, and 3.5
    // times it is below 2 s: the wait is 2 s from the ACK, to 2.1 s.
    advance(100ms);
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt(), fin_end));
    EXPECT_TRUE(collect().empty());
    ASSERT_EQ(held.state(), State::FinWait2);
    ASSERT_LT(held.rto() * 7 / 2, 2s) << "the setting decides";
    for (std::int64_t step = 2; step <= 20; ++step) {
        advance(100ms);
        EXPECT_TRUE(collect().empty()) << "nothing at " << step * 100 << " ms";
        EXPECT_TRUE(tcp_->in_use(index)) << "held at " << step * 100 << " ms";
    }
    advance(100ms);
    EXPECT_TRUE(collect().empty());
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at 2.1 s";
    EXPECT_EQ(tcp_->counters().released_fin_wait2_timeouts, 1U);
}

TEST_P(TcpRelease, APureAckDoesNotExtendIt) {
    configure_tcp({.fin_wait2_timeout = 2s});
    Connection* c = closing(peer_, State::FinWait2);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->release();
    // In FinWait2 nothing the peer sends but its FIN changes the timer: a pure ACK every 500 ms, the last at 1.5 s, and
    // the wait still ends 2 s after the release.
    for (std::int64_t step = 1; step <= 3; ++step) {
        advance(500ms);
        ASSERT_TRUE(tcp_->in_use(index)) << "held at " << step * 500 << " ms";
        receive(peer_.ack());
        EXPECT_TRUE(collect().empty()) << "a pure ACK draws nothing";
    }
    advance(500ms);
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at 2 s all the same";
    EXPECT_EQ(tcp_->counters().released_fin_wait2_timeouts, 1U);
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpRelease, TheWaitIsAtLeastThreeAndAHalfRtos) {
    configure_tcp({.fin_wait2_timeout = 100ms});
    Connection* c = closing(peer_, State::FinWait2);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    ASSERT_EQ(c->rto(), 200ms) << "rto_min: every sample was zero";
    c->release();
    // max(100 ms, 3.5 * 200 ms): 700 ms, as Linux's tcp_fin_time floors tcp_fin_timeout.
    for (std::int64_t step = 1; step <= 6; ++step) {
        advance(100ms);
        EXPECT_TRUE(tcp_->in_use(index)) << "held at " << step * 100 << " ms";
    }
    advance(100ms);
    EXPECT_FALSE(tcp_->in_use(index)) << "freed at 700 ms";
    EXPECT_EQ(tcp_->counters().released_fin_wait2_timeouts, 1U);
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpRelease, TheLateFinFindsNoConnection) {
    configure_tcp({.fin_wait2_timeout = 2s});
    Connection* c = closing(peer_, State::FinWait2);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    const TcpSequence fin_end = c->committed();
    c->release();
    for (int step = 0; step < 4; ++step) {
        advance(500ms);
    }
    ASSERT_FALSE(tcp_->in_use(index)) << "freed at 2 s";
    ASSERT_TRUE(collect().empty());
    receive(peer_.fin());  // acknowledges our FIN
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one RST";
    expect_reset_from_segment(frames[0], fin_end);
    EXPECT_EQ(tcp_->counters().dropped_no_connection, 1U);
    EXPECT_EQ(tcp_->counters().connections_closed, 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U);
}

TEST_P(TcpRelease, ThePeersFinBeforeTheTimerCompletesTheClose) {
    configure_tcp({.fin_wait2_timeout = 2s});
    Connection* c = closing(peer_, State::FinWait2);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->release();
    advance(500ms);
    advance(500ms);
    ASSERT_TRUE(tcp_->in_use(index));
    receive(peer_.fin());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the ACK of the peer's FIN";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(frames[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(tcp_->counters().connections_closed, 1U);
    // The life-cycle design: "A connection enters it when the close that this side began is complete": the third timer
    // runs for the wait now, the FIN-WAIT-2 timer gone, and the slot is free when the wait ends.
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_EQ(wheel_.pending(), 1U) << "the wait's timer alone";
    advance(60s);
    EXPECT_FALSE(tcp_->in_use(index));
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_EQ(tcp_->counters().released_fin_wait2_timeouts, 0U);
}

TEST_P(TcpRelease, AnOwnedFinWait2HasNoTimer) {
    Connection* c = closing(peer_, State::FinWait2);
    ASSERT_NE(c, nullptr);
    // Linux's held socket in FIN_WAIT2 has no timer (tcp_input.c:7414-7418): only a released connection waits on one.
    for (int minute = 1; minute <= 60; ++minute) {
        advance(1min);
        ASSERT_EQ(wheel_.pending(), 0U) << "nothing armed at minute " << minute;
    }
    EXPECT_EQ(c->state(), State::FinWait2);
    EXPECT_TRUE(c->owned());
    EXPECT_TRUE(collect().empty());
    EXPECT_FALSE(poll().has_value());
}

TEST_P(TcpRelease, TheConfigurationRefusesABadFinWait2Timeout) {
    EXPECT_THROW(configure_tcp({.fin_wait2_timeout = 0ms}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.fin_wait2_timeout = -1s}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.fin_wait2_timeout = wheel_.resolution() / 2}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.fin_wait2_timeout = aloe::core::Duration::max() / 4 + aloe::core::Duration{1}}),
                 std::invalid_argument);
    EXPECT_NO_THROW(configure_tcp({.fin_wait2_timeout = wheel_.resolution()})) << "the resolution itself is allowed";
    EXPECT_NO_THROW(configure_tcp({}));
    ASSERT_NE(tcp_, nullptr);
    EXPECT_EQ(tcp_->config().fin_wait2_timeout, 60s) << "the default";
}

TEST_P(TcpRelease, ARstAtRcvNxtFreesAReleasedConnection) {
    TcpPeer exact{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{5000U}};
    Connection* c = closing(exact, State::FinWait1);
    ASSERT_NE(c, nullptr);
    c->release();
    receive(exact.rst());  // at the peer's SND.NXT, our RCV.NXT
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(tcp_->counters().released_reset, 1U);
    EXPECT_EQ(tcp_->counters().connections_reset, 0U);
    EXPECT_EQ(tcp_->slots_in_use(), 0U);

    TcpPeer beside{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 2), TcpSequence{6000U}};
    c = closing(beside, State::FinWait1);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->release();
    receive(beside.segment({TcpFlag::Rst, TcpFlag::Ack}, {}, beside.snd_nxt() + 1U, beside.rcv_nxt()));
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "a challenge ACK";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(tcp_->counters().dropped_reset_challenged, 1U);
    EXPECT_EQ(tcp_->counters().released_reset, 1U);
    EXPECT_TRUE(tcp_->in_use(index));
}

TEST_P(TcpRelease, TheConfigurationRefusesZeroReleasedRetries) {
    EXPECT_THROW(configure_tcp({.released_retries = 0}), std::invalid_argument);
    EXPECT_NO_THROW(configure_tcp({.data_retries = 1})) << "a lower data_retries alone stays valid";
    ASSERT_NE(tcp_, nullptr);
    EXPECT_EQ(tcp_->config().released_retries, 8U);
}

TEST_P(TcpRelease, ReleaseOfAReleasedConnectionIsRejected) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U);
    c->release();
    // A debug build asserts in a forked child; a release build ignores the second call.
    EXPECT_DEBUG_DEATH(c->release(), "release of a connection the stack holds");
    EXPECT_EQ(tcp_->slots_in_use(), 1U);
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpRelease, AbortOfAReleasedConnectionIsRejected) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    const std::uint32_t index = c->index();
    c->release();
    // A debug build asserts in a forked child; a release build ignores the call, which would otherwise leave the slot
    // taken, unowned and Closed, with nothing to free it.
    EXPECT_DEBUG_DEATH(tcp_->connection(index).abort(), "abort of a connection the stack holds");
    EXPECT_TRUE(tcp_->in_use(index));
    EXPECT_EQ(tcp_->connection(index).state(), State::FinWait1);
    EXPECT_TRUE(collect().empty()) << "no RST";
    receive(peer_.ack(fin[0]));
    receive(peer_.fin());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the ACK of the peer's FIN";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(tcp_->counters().connections_closed, 1U) << "the close completed";
    EXPECT_EQ(tcp_->counters().resets_sent, 0U);
    // The life-cycle design: "A connection enters it when the close that this side began is complete": the slot is free
    // once the wait ends.
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    advance(60s);
    EXPECT_FALSE(tcp_->in_use(index));
}

TEST_P(TcpRelease, AnEndInsideASegmentLeavesNothingBehind) {
    enum class Ending : std::uint8_t { LastAckAcknowledged, ResetForData, ResetAtRcvNxt };
    struct Case {
        std::string_view name{};
        Ending ending = Ending::LastAckAcknowledged;
        State state   = State::LastAck;
        bool reset    = false;  ///< The one frame the end sends: the RST for the data.
    };
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    for (const Case& run : {
             Case{.name   = "the ACK of our FIN in LastAck",
                  .ending = Ending::LastAckAcknowledged,
                  .state  = State::LastAck,
                  .reset  = false                                                                                                     },
             Case{
                  .name = "the reset for data",              .ending = Ending::ResetForData,  .state = State::FinWait1, .reset = true },
             Case{
                  .name = "a RST at RCV.NXT",                .ending = Ending::ResetAtRcvNxt, .state = State::FinWait1, .reset = false},
    }) {
        SCOPED_TRACE(run.name);
        const std::size_t nodes      = tcp_->nodes_available();
        const std::size_t send_nodes = tcp_->send_nodes_available();
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        Connection* c = closing(peer, run.state);
        ASSERT_NE(c, nullptr);
        const TcpSequence committed = c->committed();
        c->release();
        switch (run.ending) {
            case Ending::LastAckAcknowledged:
                receive(peer.segment({TcpFlag::Ack}, {}, peer.snd_nxt(), committed));
                break;
            case Ending::ResetForData:
                receive(peer.data(aloe::frames::pattern(10)));
                break;
            case Ending::ResetAtRcvNxt:
                receive(peer.rst());
                break;
        }
        EXPECT_EQ(wheel_.pending(), 0U);
        EXPECT_EQ(tcp_->pending_events(), 0U);
        EXPECT_EQ(tcp_->slots_in_use(), 0U);
        EXPECT_EQ(tcp_->nodes_available(), nodes);
        EXPECT_EQ(tcp_->send_nodes_available(), send_nodes);
        const auto frames = collect();
        ASSERT_EQ(frames.size(), run.reset ? 1U : 0U);
        if (run.reset) {
            EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Rst});
        }
    }
    // Once for the three: a learned neighbour's entry ages over 70 s, and the next case's SYN-ACK would carry an ARP
    // refresh with it.
    advance(70s);
    EXPECT_TRUE(collect().empty()) << "nothing afterwards";
    EXPECT_EQ(tcp_->pending_events(), 0U);
}

TEST_P(TcpRelease, TheNextConnectionOnAFreedSlotStartsClean) {
    configure_tcp({.released_retries = 1});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U);
    const std::uint32_t index = c->index();
    c->release();
    // The FIN again at 200 ms; the expiry at 600 ms finds the cap of one.
    for (int step = 0; step < 6; ++step) {
        advance(100ms);
        std::ignore = collect();
    }
    ASSERT_FALSE(tcp_->in_use(index)) << "ended by the cap";
    ASSERT_EQ(tcp_->counters().released_timed_out, 1U);
    TcpPeer next{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{9000U}};
    receive(next.syn());
    const auto syn_ack = collect();
    ASSERT_EQ(syn_ack.size(), 1U);
    next.see(syn_ack[0]);
    receive(next.ack());
    const auto accepted = poll();
    ASSERT_TRUE(accepted.has_value());
    EXPECT_TRUE(accepted->events.accepted());
    Connection* fresh = accepted->connection;
    EXPECT_EQ(fresh->index(), index) << "the slot just freed is the next one taken";
    EXPECT_TRUE(fresh->owned());
    EXPECT_EQ(fresh->retransmit_count(), 0U);
    EXPECT_EQ(fresh->state(), State::Established);
    receive(next.data(text("new")));
    const auto readable = poll();
    ASSERT_TRUE(readable.has_value());
    EXPECT_EQ(readable->connection, fresh);
    EXPECT_TRUE(readable->events.readable());
    EXPECT_EQ(fresh->unread().size_bytes(), 3U);
}

TEST_P(TcpReleaseRefusing, DataAfterThePeersFinWhileItsAckWaitsIsNotAReset) {
    // The peer's FIN in FinWait2 whose ACK the device refused: the state stays FinWait2 until that ACK leaves, but the
    // FIN has arrived, so data past it is refused as on an owned connection, not reset.
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    ASSERT_EQ(c->state(), State::FinWait2);
    const std::uint32_t index = c->index();
    c->release();
    refuse();
    receive(peer_.fin());
    ASSERT_EQ(tcp_->connection(index).state(), State::FinWait2) << "the terminal ACK waits";
    ASSERT_TRUE(tcp_->connection(index).peer_closed());
    receive(peer_.data(text("late")));
    EXPECT_EQ(tcp_->counters().released_reset_on_data, 0U);
    EXPECT_EQ(tcp_->counters().dropped_unexpected, 1U);
    EXPECT_TRUE(tcp_->in_use(index));
    allow();
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the ACK the flush retried, and no RST";
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(tcp_->counters().connections_closed, 1U) << "that ACK completed the close";
    // The life-cycle design: "A connection enters it when the close that this side began is complete": the slot is free
    // once the wait ends.
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    advance(60s);
    EXPECT_FALSE(tcp_->in_use(index));
}

TEST_P(TcpReleaseRefusing, ABlockedFinalAckEntersReclaimableTimeWaitAtTheOriginalDeadline) {
    configure_tcp({.connections = 1, .tx_timeout = 10ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    ASSERT_EQ(c->state(), State::FinWait2);
    const auto index = c->index();
    c->release();
    ASSERT_EQ(wheel_.pending(), 1U) << "the FIN-WAIT-2 timer";

    advance(20ms);  // time waiting for the peer's FIN cannot consume the ACK grace period
    refuse();
    const auto peer_fin = peer_.fin();
    receive(peer_fin);
    EXPECT_EQ(wheel_.pending(), 1U) << "the final ACK timer replaces FIN-WAIT-2";
    for (int step = 0; step < 3; ++step) {
        advance(3ms);
        receive(peer_fin);  // another refused answer must not extend the grace period
        EXPECT_TRUE(collect().empty());
        ASSERT_EQ(tcp_->connection(index).state(), State::FinWait2);
        EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    }
    advance(1ms);
    ASSERT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    EXPECT_EQ(tcp_->counters().time_waits, 1U);
    EXPECT_EQ(tcp_->counters().connections_closed, 0U);
    EXPECT_EQ(tcp_->counters().released_final_ack_timeouts, 1U);
    EXPECT_EQ(tcp_->counters().released_fin_wait2_timeouts, 0U);
    EXPECT_EQ(tcp_->counters().released_timed_out, 0U);
    EXPECT_FALSE(poll());

    allow();
    EXPECT_TRUE(collect().empty()) << "the stale ACK left the flush list";
    receive(peer_fin);
    const auto ack = collect();
    ASSERT_EQ(ack.size(), 1U);
    EXPECT_EQ(ack[0].tcp->flags, TcpFlags{TcpFlag::Ack});
    EXPECT_EQ(ack[0].tcp->acknowledgement, peer_.snd_nxt());
    TcpPeer next{aloe::testing::peer_spec(40001), TcpSequence{5000U}};
    auto* replacement = open_passive(next);
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(replacement->index(), index);
    EXPECT_EQ(tcp_->counters().time_wait_taken, 1U);
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_P(TcpReleaseRefusing, ReleaseStartsTheGracePeriodForAnAlreadyBlockedFinalAck) {
    configure_tcp({.time_wait = 20ms, .tx_timeout = 5ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    const auto index = c->index();
    refuse();
    receive(peer_.fin());
    advance(10ms);
    ASSERT_EQ(c->state(), State::FinWait2);
    EXPECT_EQ(wheel_.pending(), 0U) << "the application still owns the connection";
    c->release();
    EXPECT_EQ(wheel_.pending(), 1U);
    advance(4ms);
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(tcp_->connection(index).state(), State::FinWait2);
    advance(1ms);
    ASSERT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_EQ(tcp_->counters().connections_closed, 0U);
    EXPECT_EQ(tcp_->counters().released_final_ack_timeouts, 1U);
    EXPECT_FALSE(poll());
    advance(20ms);
    EXPECT_FALSE(tcp_->in_use(index));
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_P(TcpReleaseRefusing, FlushCompletesTheCloseInsideTheGracePeriod) {
    configure_tcp({.time_wait = 20ms, .tx_timeout = 5ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    const auto index = c->index();
    c->release();
    refuse();
    receive(peer_.fin());
    advance(4ms);
    allow();
    const auto ack = collect();
    ASSERT_EQ(ack.size(), 1U);
    EXPECT_EQ(ack[0].tcp->acknowledgement, peer_.snd_nxt());
    EXPECT_EQ(tcp_->counters().connections_closed, 1U);
    EXPECT_EQ(tcp_->counters().released_final_ack_timeouts, 0U);
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_FALSE(poll());
    advance(19ms);
    ASSERT_TRUE(tcp_->in_use(index)) << "the original deadline gave way to TIME_WAIT";
    advance(1ms);
    EXPECT_FALSE(tcp_->in_use(index));
}

TEST_P(TcpReleaseRefusing, AResetCancelsTheGracePeriodBeforeSlotReuse) {
    configure_tcp({.connections = 1, .tx_timeout = 5ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    const auto index = c->index();
    c->release();
    refuse();
    receive(peer_.fin());
    ASSERT_EQ(wheel_.pending(), 1U);
    receive(peer_.rst());
    EXPECT_EQ(tcp_->counters().released_reset, 1U);
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_FALSE(tcp_->in_use(index));
    allow();
    EXPECT_TRUE(collect().empty());
    TcpPeer next{aloe::testing::peer_spec(40001), TcpSequence{5000U}};
    auto* replacement = open_passive(next);
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(replacement->index(), index);
    advance(5ms);
    EXPECT_EQ(replacement->state(), State::Established);
    EXPECT_EQ(tcp_->counters().released_final_ack_timeouts, 0U);
    EXPECT_FALSE(poll());
}

TEST_P(TcpReleaseRefusing, SimultaneousCloseWaitsForOurFinToBeAcknowledgedBeforeStartingGrace) {
    configure_tcp({.tx_timeout = 5ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    const auto index = c->index();
    c->release();
    refuse();
    receive(peer_.fin());  // crossed our FIN without acknowledging it
    advance(10ms);
    ASSERT_EQ(tcp_->connection(index).state(), State::Closing);
    receive(peer_.ack(fin[0]));
    advance(4ms);
    EXPECT_EQ(tcp_->connection(index).state(), State::Closing);
    advance(1ms);
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    EXPECT_EQ(tcp_->counters().connections_closed, 0U);
    EXPECT_EQ(tcp_->counters().released_final_ack_timeouts, 1U);
    EXPECT_FALSE(poll());
}

TEST_P(TcpReleaseRefusing, LastAckFreesTheSlotWhenTheFinalAckExpires) {
    configure_tcp({.tx_timeout = 5ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto peer_fin = peer_.fin();
    receive(peer_fin);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    ASSERT_EQ(c->state(), State::LastAck);
    const auto index = c->index();
    c->release();
    refuse();
    receive(peer_fin);  // the repeated FIN needs another ACK, which TX refuses
    advance(10ms);
    ASSERT_TRUE(tcp_->in_use(index)) << "our FIN is still outstanding";
    receive(peer_.ack(fin[0]));
    ASSERT_EQ(tcp_->connection(index).state(), State::LastAck);
    advance(4ms);
    EXPECT_TRUE(tcp_->in_use(index));
    advance(1ms);
    EXPECT_FALSE(tcp_->in_use(index));
    EXPECT_EQ(tcp_->table_size(), 0U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(tcp_->counters().connections_closed, 0U);
    EXPECT_EQ(tcp_->counters().released_final_ack_timeouts, 1U);
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_FALSE(poll());
    allow();
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpReleaseNextHopGone, FinalAckGraceAlsoBoundsAnUnresolvedNeighbour) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    const auto index = c->index();
    c->release();
    advance(200ms);  // the neighbour entry expires at 100 ms
    receive(peer_.fin());
    ASSERT_GT(tcp_->counters().send_unresolved, 0U);
    advance(999ms);
    EXPECT_EQ(tcp_->connection(index).state(), State::FinWait2);
    advance(1ms);
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_EQ(tcp_->counters().connections_closed, 0U);
    EXPECT_EQ(tcp_->counters().released_final_ack_timeouts, 1U);
    EXPECT_EQ(tcp_->counters().arp_polls_exhausted, 0U);
}

TEST_P(TcpReleaseRefusing, AResetTheDeviceRefusesStillFreesTheSlot) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.data(text("x")));
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U) << "the FIN, carrying the ACK of the byte";
    refuse();
    c->release();  // a byte unread: a RST, which the device refuses
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    allow();
    EXPECT_TRUE(collect().empty()) << "no RST left, nothing retried at the flush";

    aloe::frames::TcpPeer other{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{5000U}};
    c = open_passive(other);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U) << "the FIN";
    c->release();
    ASSERT_EQ(tcp_->slots_in_use(), 1U);
    refuse();
    receive(other.data(text("late")));  // data for a released connection: a RST, which the device refuses
    EXPECT_EQ(tcp_->counters().released_reset_on_data, 1U);
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    allow();
    EXPECT_TRUE(collect().empty()) << "no RST left, nothing retried at the flush";
}
