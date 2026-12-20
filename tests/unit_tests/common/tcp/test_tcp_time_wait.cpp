#include <aloe/core>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/stream>
#include <aloe/tcp>
#include <aloe/wire>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>
#include <tcp_fixture.hpp>
#include <tcp_sack_brick.hpp>

// TIME_WAIT (the life-cycle design, "TIME_WAIT"): the side that closes first enters it once the ACK of the peer's FIN
// has left, from FinWait2 on that FIN and from Closing on the ACK of our FIN; the side that closes second ends at
// Closed. The wait keeps the flow in the table for `time_wait`, 60 s by default, and handles a segment as Linux's
// `tcp_timewait_state_process` does: PAWS first; an empty segment or a RST exactly at RCV.NXT restarts the wait or ends
// it; a SYN without ACK that passed PAWS, above RCV.NXT or with a stamp strictly newer than TS.Recent, ends it and
// opens a new connection when the port has a listener, at the old SND.NXT + 65535 + 2 (RFC 6191); any other RST is
// dropped in silence; everything else is answered with <SEQ=SND.NXT><ACK=RCV.NXT>, through the limiter when it occupies
// no sequence space or carries a SYN, and restarts the wait when it carries an ACK or failed PAWS. An owned wait ends
// at Closed with no second event; a released one frees its slot, and at a full table the released wait that entered
// first gives its slot to a new connection. The IP brick's learned entry of the harness goes stale 60 s after the
// fixture seeds it, so a test that sends after that long would see an ARP refresh too: the tests that send after a wait
// ended set `time_wait` short.
namespace {

    using namespace std::chrono_literals;
    using aloe::fabric::EmulatedOffloads;
    using aloe::frames::ParsedFrame;
    using aloe::frames::TcpPeer;
    using aloe::stream::Events;
    using aloe::tcp::ConnectError;
    using aloe::tcp::State;
    using aloe::tcp::TcpCounters;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using aloe::wire::TcpSequence;

    /// One below `sequence`, wrapping.
    [[nodiscard]] TcpSequence one_below(const TcpSequence sequence) {
        return TcpSequence{sequence.value - 1U};
    }

    /// The brick over `Fixture`, with a connection taken through the close this side begins into TimeWait.
    template <typename Fixture>
    class TimeWaitBrick : public Fixture {
    protected:
        using Connection = Fixture::Connection;

        /**
         * A passive open from `peer` with `unread` bytes of the peer's held unread, then the close this side begins:
         * `shutdown_write()`, the peer's ACK of our FIN, every event so far drained, the peer's FIN, and the two frames
         * collected, our FIN and our ACK of the peer's FIN, which the peer sees. `PeerClosed` and `Closed` are left
         * pending. Null, with the failure added, when the connection did not reach TimeWait so.
         */
        [[nodiscard]] Connection* wait(TcpPeer& peer, const std::size_t unread = 0) {
            Connection* c = this->open_passive(peer);
            if (c == nullptr) {
                return nullptr;
            }
            if (unread > 0) {
                this->receive(peer.data(aloe::frames::pattern(unread)));
            }
            c->shutdown_write();
            const auto fin = this->collect();
            if (fin.size() != 1 || !fin[0].tcp->flags.has(TcpFlag::Fin)) {
                ADD_FAILURE() << "shutdown_write() sent no lone FIN: " << fin.size() << " frames";
                return nullptr;
            }
            this->receive(peer.ack(fin[0]));
            for (auto event = this->poll(); event.has_value(); event = this->poll()) {
                std::ignore = event;  // drained: Readable, Acked
            }
            this->receive(peer.fin());
            const auto ack = this->collect();
            if (ack.size() != 1 || ack[0].tcp->flags != TcpFlags{TcpFlag::Ack}) {
                ADD_FAILURE() << "the peer's FIN drew no lone ACK: " << ack.size() << " frames";
                return nullptr;
            }
            peer.see(ack[0]);
            if (c->state() != State::TimeWait || c->unread().size_bytes() != unread) {
                ADD_FAILURE() << "the close did not reach TimeWait with " << unread << " bytes unread";
                return nullptr;
            }
            return c;
        }

        /// The peer's FIN again, at the number it took.
        [[nodiscard]] static std::vector<std::byte> fin_again(const TcpPeer& peer) {
            return peer.segment({TcpFlag::Fin, TcpFlag::Ack}, {}, one_below(peer.snd_nxt()), peer.rcv_nxt());
        }

        [[nodiscard]] const TcpCounters& counters() const {
            return this->tcp_->counters();
        }
    };

    using TcpTimeWait         = TimeWaitBrick<aloe::testing::TcpFixture>;
    using TcpTimeWaitRefusing = TimeWaitBrick<aloe::testing::TcpRefusingFixture>;

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpTimeWait,
                             ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpTimeWaitRefusing,
                             ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

    /// `frame` is the wait's answer: a pure ACK at SND.NXT that acknowledges RCV.NXT.
    void expect_wait_ack(const ParsedFrame& frame, const TcpSequence snd_nxt, const TcpSequence rcv_nxt) {
        ASSERT_TRUE(frame.tcp.has_value());
        EXPECT_EQ(frame.tcp->flags, TcpFlags{TcpFlag::Ack});
        EXPECT_EQ(frame.tcp->sequence, snd_nxt) << "<SEQ=SND.NXT>";
        EXPECT_EQ(frame.tcp->acknowledgement, rcv_nxt) << "<ACK=RCV.NXT>";
    }

    /// `frame` is the SYN-ACK of a connection that took the four-tuple from a wait whose SND.NXT was `old_snd_nxt`:
    /// its initial sequence number the old SND.NXT + 65535 + 2, and it acknowledges the SYN, which ended at `syn_end`.
    void expect_reopening_syn_ack(const ParsedFrame& frame, const TcpSequence old_snd_nxt, const TcpSequence syn_end) {
        ASSERT_TRUE(frame.tcp.has_value());
        EXPECT_EQ(frame.tcp->flags, (TcpFlags{TcpFlag::Syn, TcpFlag::Ack}));
        EXPECT_EQ(frame.tcp->sequence, old_snd_nxt + 65537U) << "the old SND.NXT + 65535 + 2";
        EXPECT_EQ(frame.tcp->acknowledgement, syn_end) << "the SYN acknowledged";
    }

}  // namespace

// Entering the wait.

TEST_P(TcpTimeWait, TheCloserEntersTimeWait) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_TRUE(c->owned());
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->events, (Events{aloe::stream::Event::PeerClosed, aloe::stream::Event::Closed}))
        << "Closed once the last ACK left";
    EXPECT_FALSE(poll().has_value()) << "raised once";
    EXPECT_EQ(counters().connections_closed, 1U);
    EXPECT_EQ(counters().time_waits, 1U);
    EXPECT_EQ(wheel_.pending(), 1U) << "the wait's timer, and no other";
    EXPECT_EQ(tcp_->table_size(), 1U) << "the flow stays in the table";
    EXPECT_EQ(tcp_->slots_in_use(), 1U);
}

TEST_P(TcpTimeWait, ASimultaneousCloseEntersItOnTheAck) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.fin());  // crosses ours: it acknowledges nothing new
    EXPECT_EQ(c->state(), State::Closing);
    ASSERT_EQ(collect().size(), 1U) << "the ACK of the peer's FIN";
    EXPECT_EQ(counters().time_waits, 0U);
    receive(peer_.ack(fin[0]));
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_EQ(counters().time_waits, 1U);
    EXPECT_TRUE(collect().empty()) << "the ACK of our FIN draws nothing";
    EXPECT_EQ(tcp_->table_size(), 1U);
}

TEST_P(TcpTimeWait, TheSegmentThatCompletesTheCloseTakesNothingMore) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.fin());
    ASSERT_EQ(c->state(), State::Closing);
    ASSERT_EQ(collect().size(), 1U) << "the ACK of the peer's FIN";
    const TcpCounters counted = counters();
    // The ACK of our FIN, with bytes past the peer's FIN: the ACK step completes the close, and the segment ends there,
    // as Linux's `tcp_rcv_state_process` consumes it in CLOSING once `tcp_time_wait` ran.
    receive(peer_.segment(
        {TcpFlag::Psh, TcpFlag::Ack}, aloe::frames::pattern(10), peer_.snd_nxt(), fin[0].tcp->sequence + 1U));
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_TRUE(collect().empty()) << "the payload step did not run: no ACK of refused data";
    EXPECT_EQ(counters().dropped_unexpected, counted.dropped_unexpected);
    EXPECT_EQ(counters().dropped_time_wait, 0U) << "the segment was the connection's, not the wait's";
}

TEST_P(TcpTimeWait, AFinThatAcknowledgesOursEntersItInOneSegment) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    peer_.see(fin[0]);
    receive(peer_.fin());  // acknowledges our FIN and carries the peer's: FinWait1, FinWait2, TimeWait
    EXPECT_EQ(c->state(), State::TimeWait);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    EXPECT_EQ(counters().time_waits, 1U);
}

TEST_P(TcpTimeWait, TheSecondCloserDoesNot) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    receive(peer_.fin());
    ASSERT_EQ(c->state(), State::CloseWait);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    EXPECT_EQ(c->state(), State::Closed) << "LastAck ends at Closed, as RFC 9293 has it";
    EXPECT_EQ(counters().time_waits, 0U);
    EXPECT_EQ(counters().connections_closed, 1U);
    EXPECT_EQ(tcp_->table_size(), 0U);
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_P(TcpTimeWait, UnreadBytesStayReadableInTheWait) {
    auto* c = wait(peer_, 4);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->unread().size_bytes(), 4U);
    c->consume(4);
    EXPECT_TRUE(c->unread().empty());
    EXPECT_TRUE(collect().empty()) << "no window update in the wait";
    EXPECT_EQ(c->state(), State::TimeWait);
}

TEST_P(TcpTimeWait, CloseAndAbortDoNothingInTheWait) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(poll().has_value()) << "PeerClosed and Closed";
    const TcpCounters counted = counters();
    c->shutdown_write();
    c->abort();
    EXPECT_TRUE(collect().empty()) << "no FIN, no RST";
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_FALSE(poll().has_value()) << "no event";
    EXPECT_EQ(counters(), counted);
    EXPECT_EQ(wheel_.pending(), 1U) << "the wait runs on";
}

// A segment in the wait.

TEST_P(TcpTimeWait, AFinAgainIsAcknowledgedEveryTime) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    for (int time = 1; time <= 3; ++time) {
        advance(100ms);
        receive(fin_again(peer_));
        const auto frames = collect();
        ASSERT_EQ(frames.size(), 1U) << "the FIN again, time " << time;
        expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    }
    EXPECT_EQ(counters().acks_rate_limited, 0U) << "a FIN occupies sequence space: never limited";
    EXPECT_EQ(counters().challenge_acks_sent, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 3U);
    EXPECT_EQ(aloe::testing::drops(counters()), counters().dropped_time_wait) << "no other drop counter moved";
    EXPECT_EQ(c->state(), State::TimeWait);
}

TEST_P(TcpTimeWait, AFinAgainRestartsTheWait) {
    configure_tcp({.time_wait = 2s});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    advance(1500ms);
    receive(fin_again(peer_));
    ASSERT_EQ(collect().size(), 1U);
    advance(1500ms);
    EXPECT_EQ(c->state(), State::TimeWait) << "at 3 s: the FIN at 1.5 s moved the end to 3.5 s";
    advance(500ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 3.5 s";
}

TEST_P(TcpTimeWait, AnEmptySegmentAtRcvNxtRestartsItAndDrawsNothing) {
    configure_tcp({.time_wait = 2s});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    advance(1500ms);
    receive(peer_.ack());  // at RCV.NXT
    EXPECT_TRUE(collect().empty()) << "no answer";
    advance(1500ms);
    EXPECT_EQ(c->state(), State::TimeWait) << "at 3 s: restarted at 1.5 s";
    advance(500ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 3.5 s";
    EXPECT_EQ(counters().dropped_time_wait, 1U);
}

TEST_P(TcpTimeWait, DataDrawsTheAckAndIsNotTaken) {
    auto* c = wait(peer_, 4);
    ASSERT_NE(c, nullptr);
    receive(peer_.segment({TcpFlag::Psh, TcpFlag::Ack}, aloe::frames::pattern(10), peer_.snd_nxt(), peer_.rcv_nxt()));
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    EXPECT_EQ(c->unread().size_bytes(), 4U) << "unchanged";
    EXPECT_EQ(counters().resets_sent, 0U);
    EXPECT_EQ(c->state(), State::TimeWait);
}

TEST_P(TcpTimeWait, AnEmptySegmentOutOfPlaceIsAnsweredThroughTheLimiter) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    const auto out_of_place = [this] {
        return peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt() + 100U, peer_.rcv_nxt());
    };
    receive(out_of_place());
    EXPECT_EQ(collect().size(), 1U) << "the first is answered";
    advance(100ms);
    receive(out_of_place());
    EXPECT_TRUE(collect().empty()) << "the second, 100 ms later, is held back";
    advance(400ms);
    receive(out_of_place());
    EXPECT_EQ(collect().size(), 1U) << "the third, 500 ms after the first";
    EXPECT_EQ(counters().acks_rate_limited, 1U);
    EXPECT_EQ(counters().challenge_acks_sent, 0U) << "no challenge in the wait";
    EXPECT_EQ(c->state(), State::TimeWait);
}

TEST_P(TcpTimeWait, TheWaitStartsWithNoLimiterStamp) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    // A limited answer on the established connection: an empty segment past the offered edge, answered at 0 ms.
    receive(peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt() + 100000U, peer_.rcv_nxt()));
    ASSERT_EQ(collect().size(), 1U) << "the limited answer, which stamps the limiter";
    ASSERT_EQ(counters().acks_rate_limited, 0U);
    // The close this side began completes at 100 ms, within the 500 ms of that stamp.
    advance(100ms);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    receive(peer_.fin());
    ASSERT_EQ(collect().size(), 1U) << "the ACK of the peer's FIN";
    ASSERT_EQ(c->state(), State::TimeWait);
    // At 200 ms, an empty segment out of place in the wait: Linux's `tcp_time_wait` starts the wait with no stamp, so
    // its first limited answer goes, however recent the connection's last one.
    advance(100ms);
    const auto out_of_place = peer_.segment({TcpFlag::Ack}, {}, peer_.snd_nxt() + 100U, peer_.rcv_nxt());
    receive(out_of_place);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "the wait's first limited answer goes";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    EXPECT_EQ(counters().acks_rate_limited, 0U);
    receive(out_of_place);
    EXPECT_TRUE(collect().empty()) << "the second, right after, is held back";
    EXPECT_EQ(counters().acks_rate_limited, 1U);
}

TEST_P(TcpTimeWait, ARstAtRcvNxtEndsTheWait) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(poll().has_value()) << "PeerClosed and Closed";
    receive(peer_.rst());
    EXPECT_EQ(c->state(), State::Closed);
    EXPECT_FALSE(poll().has_value()) << "no second event";
    EXPECT_EQ(counters().time_wait_reset, 1U);
    EXPECT_EQ(counters().connections_reset, 0U);
    EXPECT_EQ(tcp_->table_size(), 0U);
    EXPECT_EQ(tcp_->slots_in_use(), 1U) << "the owner's until release";
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpTimeWait, ARstAnywhereElseDoesNothing) {
    configure_tcp({.time_wait = 2s});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    advance(1500ms);
    receive(peer_.segment({TcpFlag::Rst, TcpFlag::Ack}, {}, peer_.snd_nxt() + 1U, peer_.rcv_nxt()));
    receive(peer_.segment({TcpFlag::Rst, TcpFlag::Ack}, {}, one_below(peer_.snd_nxt()), peer_.rcv_nxt()));
    EXPECT_TRUE(collect().empty()) << "dropped in silence";
    EXPECT_EQ(counters().challenge_acks_sent, 0U);
    EXPECT_EQ(counters().time_wait_reset, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 2U);
    EXPECT_EQ(c->state(), State::TimeWait);
    advance(500ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 2 s: neither restarted the wait";
}

TEST_P(TcpTimeWait, ASegmentThatFailsPawsDrawsTheAckAndRestarts) {
    configure_tcp({.time_wait = 2s});
    peer_.set_timestamps(500);
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    advance(1500ms);
    peer_.set_timestamps(400);
    receive(peer_.ack());  // at RCV.NXT, which an empty segment that passed PAWS would restart in silence
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    const auto options = aloe::wire::TcpOptions::parse(aloe::frames::tcp_options_of(frames[0]));
    ASSERT_TRUE(options.has_value());
    EXPECT_EQ(options->timestamp_echo, 500U) << "TS.Recent did not move";
    EXPECT_EQ(counters().dropped_time_wait, 1U);
    EXPECT_EQ(aloe::testing::drops(counters()), counters().dropped_time_wait) << "not dropped_paws: the wait's own";
    advance(1500ms);
    EXPECT_EQ(c->state(), State::TimeWait) << "at 3 s: restarted at 1.5 s";
    advance(500ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 3.5 s";
}

TEST_P(TcpTimeWait, ARstThatFailsPawsDoesNothing) {
    peer_.set_timestamps(500);
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    advance(1s);
    peer_.set_timestamps(400);
    receive(peer_.rst());  // at RCV.NXT, its stamp older than TS.Recent, which is 1 s old
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_EQ(counters().time_wait_reset, 0U);
}

TEST_P(TcpTimeWait, ASynThatIsNotNewerDrawsTheAck) {
    configure_tcp({.time_wait = 2s});
    peer_.set_timestamps(500);
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(tcp_->listening(aloe::testing::tcp_listen_port)) << "the SYNs below find a listener";
    // At 0.5 s, from the peer's port to the listener, a SYN with a newer stamp, 501, and the ACK bit: no SYN with an
    // ACK opens a connection, so it is answered as any other segment, through the limiter, and restarts the wait, to
    // end at 2.5 s.
    advance(500ms);
    peer_.set_timestamps(501);
    receive(peer_.segment({TcpFlag::Syn, TcpFlag::Ack}, {}, peer_.snd_nxt(), peer_.rcv_nxt(), true));
    auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    // A SYN without ACK at RCV.NXT, not above it, with the old stamp, 500, TS.Recent itself: not newer, and not older,
    // so it passes PAWS and restarts nothing. At 0.6 s the limiter holds its answer back; at 1.0 s, 500 ms after the
    // first answer, it goes.
    peer_.set_timestamps(500);
    const auto syn = peer_.segment({TcpFlag::Syn}, {}, peer_.snd_nxt(), TcpSequence{}, true);
    advance(100ms);
    receive(syn);
    EXPECT_TRUE(collect().empty()) << "at 0.6 s: a SYN's answer goes through the limiter";
    EXPECT_EQ(counters().acks_rate_limited, 1U);
    advance(400ms);
    receive(syn);
    frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "at 1.0 s: one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(counters().dropped_syn_challenged, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 3U);
    advance(1400ms);
    EXPECT_EQ(c->state(), State::TimeWait) << "at 2.4 s";
    advance(100ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 2.5 s: restarted by the SYN with the ACK bit, by neither SYN without";
}

TEST_P(TcpTimeWait, WithoutTimestampsOnlyTheSequenceNumberCounts) {
    auto* c = wait(peer_);  // the peer offered no timestamps: the connection ran without them
    ASSERT_NE(c, nullptr);
    // A SYN at RCV.NXT that carries a timestamp option: the old connection has no TS.Recent to compare it with, so only
    // its sequence number counts, and that is not above RCV.NXT.
    peer_.set_timestamps(1000);
    receive(peer_.segment({TcpFlag::Syn}, {}, peer_.snd_nxt(), TcpSequence{}, true));
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 1U);
}

TEST_P(TcpTimeWait, ASynWithNoListenerDrawsTheAck) {
    configure_tcp({.time_wait = 2s});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    tcp_->unlisten(aloe::testing::tcp_listen_port);
    advance(1500ms);
    // One above RCV.NXT, which would open a connection had the port a listener: Linux answers it with the wait's ACK
    // (`tcp_v4_rcv`, TCP_TW_SYN with no listener) and does not restart the wait.
    receive(peer_.segment({TcpFlag::Syn}, {}, peer_.snd_nxt() + 1U, TcpSequence{}, true));
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK, not a SYN-ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 1U);
    EXPECT_EQ(tcp_->table_size(), 1U);
    advance(500ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 2 s: the SYN did not restart the wait";
}

TEST_P(TcpTimeWait, ASynWithNoListenerIsLimitedLikeAnyOther) {
    configure_tcp({.time_wait = 2s});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    tcp_->unlisten(aloe::testing::tcp_listen_port);
    // SYNs above RCV.NXT, each of which would open a connection had the port a listener. Where this departs from
    // Linux, whose `tcp_v4_rcv` answers each with no limit, the answers go through the limiter as every SYN's does
    // (the life-cycle design, "TIME_WAIT", step 4): at 1.0 s, held back at 1.1 s, and again at 1.5 s.
    const auto syn = [this](const std::uint32_t above) {
        return peer_.segment({TcpFlag::Syn}, {}, peer_.snd_nxt() + above, TcpSequence{}, true);
    };
    advance(1s);
    receive(syn(1));
    auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "at 1.0 s: one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    advance(100ms);
    receive(syn(2));
    EXPECT_TRUE(collect().empty()) << "at 1.1 s: held back";
    EXPECT_EQ(counters().acks_rate_limited, 1U);
    advance(400ms);
    receive(syn(3));
    frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "at 1.5 s, 500 ms after the first answer: one ACK";
    expect_wait_ack(frames[0], c->committed(), peer_.snd_nxt());
    EXPECT_EQ(counters().acks_rate_limited, 1U);
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 3U);
    EXPECT_EQ(c->state(), State::TimeWait);
    advance(400ms);
    EXPECT_EQ(c->state(), State::TimeWait) << "at 1.9 s";
    advance(100ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 2 s: none of the three restarted the wait";
}

TEST_P(TcpTimeWait, ASynThatFailsPawsOpensNothing) {
    configure_tcp({.time_wait = 2s});
    peer_.set_timestamps(500);
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence snd_nxt = c->committed();
    const std::uint32_t index = c->index();
    c->release();
    ASSERT_TRUE(tcp_->listening(aloe::testing::tcp_listen_port)) << "the SYN below finds a listener";
    // At 1.5 s, twice, a SYN above RCV.NXT, which would open a connection but for its stamp, 400, below TS.Recent, 500:
    // it fails PAWS, so it may be an old duplicate, and opens nothing. As any segment that fails PAWS it draws the
    // wait's ACK and restarts the wait, to end at 3.5 s; as a SYN its answer goes through the limiter, so the second
    // draws none.
    advance(1500ms);
    peer_.set_timestamps(400);
    const auto syn = peer_.segment({TcpFlag::Syn}, {}, peer_.snd_nxt() + 1U, TcpSequence{}, true);
    receive(syn);
    receive(syn);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK, not a SYN-ACK";
    expect_wait_ack(frames[0], snd_nxt, peer_.snd_nxt());
    const auto options = aloe::wire::TcpOptions::parse(aloe::frames::tcp_options_of(frames[0]));
    ASSERT_TRUE(options.has_value());
    EXPECT_EQ(options->timestamp_echo, 500U) << "TS.Recent did not move";
    EXPECT_EQ(counters().acks_rate_limited, 1U) << "the second SYN's answer held back";
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 2U);
    EXPECT_EQ(aloe::testing::drops(counters()), counters().dropped_time_wait) << "not dropped_paws: the wait's own";
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    advance(1500ms);
    EXPECT_TRUE(tcp_->in_use(index)) << "at 3 s: restarted at 1.5 s";
    advance(500ms);
    EXPECT_FALSE(tcp_->in_use(index)) << "free at 3.5 s";
}

TEST_P(TcpTimeWait, ASynWithRstIsDroppedInSilence) {
    configure_tcp({.time_wait = 2s});
    auto* c = wait(peer_);  // the peer offered no timestamps: past PAWS, the sequence number alone decides
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(tcp_->listening(aloe::testing::tcp_listen_port)) << "the SYN below finds a listener";
    // At 1.5 s, a SYN above RCV.NXT that also carries RST: no SYN that carries RST opens a connection, and as a RST
    // that is not at RCV.NXT it is dropped in silence and restarts nothing.
    advance(1500ms);
    receive(peer_.segment({TcpFlag::Syn, TcpFlag::Rst}, {}, peer_.snd_nxt() + 1U, TcpSequence{}, true));
    EXPECT_TRUE(collect().empty()) << "nothing sent";
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(counters().time_wait_reset, 0U);
    EXPECT_EQ(counters().dropped_time_wait, 1U);
    EXPECT_EQ(counters().resets_sent, 0U);
    advance(500ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 2 s: the wait was not restarted";
}

// A SYN that opens a new connection on the four-tuple (RFC 6191).

TEST_P(TcpTimeWait, ASynWithANewerTimestampOpensAnew) {
    peer_.set_timestamps(500);
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    const TcpSequence snd_nxt = c->committed();
    const std::uint32_t index = c->index();
    c->release();
    ASSERT_EQ(tcp_->released_in_time_wait(), 1U);
    advance(100ms);
    // The same port's next connection: its SYN below RCV.NXT, its stamp one above TS.Recent.
    TcpPeer fresh{aloe::testing::peer_spec(), TcpSequence{500U}};
    ASSERT_TRUE(fresh.iss().before(peer_.snd_nxt())) << "below RCV.NXT";
    fresh.set_timestamps(501);
    receive(fresh.syn());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "a SYN-ACK";
    expect_reopening_syn_ack(frames[0], snd_nxt, fresh.snd_nxt());
    EXPECT_EQ(counters().time_wait_reopened, 1U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(counters().dropped_time_wait, 0U) << "the one segment of the wait that is taken";
    EXPECT_EQ(aloe::testing::drops(counters()), 0U);
    EXPECT_EQ(tcp_->slots_in_use(), 1U);
    fresh.see(frames[0]);
    receive(fresh.ack());
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.accepted());
    EXPECT_EQ(event->connection->state(), State::Established);
    EXPECT_EQ(event->connection->index(), index) << "the released wait's slot, freed just before";
    EXPECT_EQ(tcp_->table_size(), 1U);
}

TEST_P(TcpTimeWait, ASynAboveRcvNxtOpensAnewWithoutTimestamps) {
    auto* c = wait(peer_);  // the peer offered no timestamps
    ASSERT_NE(c, nullptr);
    const TcpSequence snd_nxt = c->committed();
    c->release();
    ASSERT_EQ(tcp_->released_in_time_wait(), 1U);
    advance(100ms);
    TcpPeer fresh{aloe::testing::peer_spec(), peer_.snd_nxt() + 1U};  // one above RCV.NXT
    receive(fresh.syn());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "a SYN-ACK";
    expect_reopening_syn_ack(frames[0], snd_nxt, fresh.snd_nxt());
    EXPECT_EQ(counters().time_wait_reopened, 1U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(aloe::testing::drops(counters()), 0U);
    fresh.see(frames[0]);
    receive(fresh.ack());
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.accepted());
    EXPECT_EQ(event->connection->state(), State::Established);
}

TEST_P(TcpTimeWait, TheNewConnectionsTimestampsGoOnFromTheOld) {
    peer_.set_timestamps(500);
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(peer_.ts_seen().has_value()) << "the old connection's last TSval, on the ACK of the peer's FIN";
    const std::uint32_t old_value = *peer_.ts_seen();
    c->release();
    advance(100ms);
    TcpPeer fresh{aloe::testing::peer_spec(), TcpSequence{500U}};
    fresh.set_timestamps(501);
    receive(fresh.syn());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "a SYN-ACK";
    ASSERT_TRUE(aloe::testing::is_flags(frames[0], {TcpFlag::Syn, TcpFlag::Ack}));
    const auto options = aloe::wire::TcpOptions::parse(aloe::frames::tcp_options_of(frames[0]));
    ASSERT_TRUE(options.has_value());
    ASSERT_TRUE(options->timestamp_value.has_value());
    const auto ahead = static_cast<std::int32_t>(*options->timestamp_value - old_value);
    EXPECT_GE(ahead, 0) << "not below the last TSval the old connection sent";
    EXPECT_EQ(ahead, 100) << "the flow's offset: the clock's 100 ms since that TSval, and nothing else";
    EXPECT_EQ(options->timestamp_echo, 501U) << "the new SYN's stamp";
}

TEST_P(TcpTimeWait, AnOwnedWaitBecomesClosedAndKeepsItsBytes) {
    auto* c = wait(peer_, 4);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(poll().has_value()) << "PeerClosed and Closed";
    const TcpSequence snd_nxt = c->committed();
    TcpPeer fresh{aloe::testing::peer_spec(), peer_.snd_nxt() + 1U};
    receive(fresh.syn());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "a SYN-ACK";
    expect_reopening_syn_ack(frames[0], snd_nxt, fresh.snd_nxt());
    EXPECT_EQ(c->state(), State::Closed) << "the wait ended";
    EXPECT_TRUE(c->owned());
    EXPECT_EQ(c->unread().size_bytes(), 4U) << "the owner's until release";
    EXPECT_FALSE(poll().has_value()) << "no second event, and none for a connection not yet accepted";
    EXPECT_EQ(counters().time_wait_reopened, 1U);
    EXPECT_EQ(tcp_->slots_in_use(), 2U) << "the owner's slot and the new connection's";
    fresh.see(frames[0]);
    receive(fresh.ack());
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.accepted());
    auto* opened = event->connection;
    EXPECT_NE(opened->index(), c->index()) << "a slot the application owns is never handed over";
    EXPECT_FALSE(poll().has_value()) << "no second event for the old connection";
    c->release();
    EXPECT_TRUE(collect().empty()) << "no RST: the old connection was Closed";
    EXPECT_EQ(opened->state(), State::Established) << "the old handle's release left the new connection open";
    EXPECT_EQ(tcp_->table_size(), 1U) << "and its flow in the table";
    EXPECT_EQ(tcp_->slots_in_use(), 1U);
    receive(fresh.data(aloe::frames::pattern(3)));
    EXPECT_EQ(opened->unread().size_bytes(), 3U) << "the new connection takes its peer's data";
}

TEST_P(TcpTimeWait, AFullTableLeavesTheOwnedWaitInPlace) {
    configure_tcp({.connections = 1, .time_wait = 50ms});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(poll());
    advance(30ms);
    TcpPeer fresh{aloe::testing::peer_spec(), peer_.snd_nxt() + 1U};
    receive(fresh.syn());
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(counters().dropped_table_full, 1U);
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(c->state(), State::TimeWait);
    EXPECT_FALSE(poll());
    EXPECT_EQ(tcp_->table_size(), 1U);
    EXPECT_EQ(wheel_.pending(), 1U);
    advance(20ms);
    EXPECT_EQ(c->state(), State::Closed) << "admission failure did not restart the wait";
}

TEST_P(TcpTimeWait, ARefusedMssPreservesTheWaitUntilAdmission) {
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    for (const bool released : {false, true}) {
        SCOPED_TRACE(released);
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        auto* c = wait(peer);
        ASSERT_NE(c, nullptr);
        ASSERT_TRUE(poll());
        const auto index = c->index();
        const auto floor = c->committed();
        if (released) {
            c->release();
        }
        const auto reopened = counters().time_wait_reopened;
        TcpPeer bad{aloe::testing::peer_spec(peer_port), peer.snd_nxt() + 1U};
        bad.spec().mss = 40;
        receive(bad.syn());
        const auto refused = collect();
        ASSERT_EQ(refused.size(), 1U);
        EXPECT_EQ(refused[0].tcp->flags, (TcpFlags{TcpFlag::Rst, TcpFlag::Ack}));
        EXPECT_EQ(refused[0].tcp->acknowledgement, bad.snd_nxt());
        EXPECT_EQ(counters().time_wait_reopened, reopened);
        ASSERT_TRUE(tcp_->in_use(index));
        EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
        EXPECT_EQ(tcp_->released_in_time_wait(), released ? 1U : 0U);
        TcpPeer fresh{aloe::testing::peer_spec(peer_port), peer.snd_nxt() + 1U};
        receive(fresh.syn());
        const auto frames = collect();
        ASSERT_EQ(frames.size(), 1U);
        expect_reopening_syn_ack(frames[0], floor, fresh.snd_nxt());
        EXPECT_EQ(counters().time_wait_reopened, reopened + 1);
        fresh.see(frames[0]);
        receive(fresh.ack());
        const auto event = poll();
        ASSERT_TRUE(event && event->events.accepted());
        event->connection->release();
        std::ignore = collect();
        if (!released) {
            c->release();
        }
    }
    EXPECT_EQ(counters().handshakes_refused_mss, 2U);
}

TEST_P(TcpTimeWait, NoSendNodeKeepsTheReleasedWaitAndItsSequenceFloor) {
    configure_tcp({.connections = 2, .send_pool = 3});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    const auto floor = c->committed();
    c->release();
    TcpPeer other{aloe::testing::peer_spec(40001), TcpSequence{2000U}};
    auto* busy = open_passive(other);
    ASSERT_NE(busy, nullptr);
    ASSERT_EQ(busy->try_send(aloe::frames::pattern(1)), 1U);
    ASSERT_EQ(busy->try_send(aloe::frames::pattern(1)), 1U);
    ASSERT_EQ(collect().size(), 2U);
    ASSERT_EQ(tcp_->send_nodes_available(), 0U);
    TcpPeer fresh{aloe::testing::peer_spec(), peer_.snd_nxt() + 1U};
    const auto syn = fresh.syn();
    receive(syn);
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(counters().dropped_no_node, 1U);
    EXPECT_EQ(counters().time_wait_reopened, 0U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    busy->release();
    std::ignore = collect();
    receive(syn);
    const auto reply = collect();
    ASSERT_EQ(reply.size(), 1U);
    expect_reopening_syn_ack(reply[0], floor, fresh.snd_nxt());
    EXPECT_EQ(counters().time_wait_reopened, 1U);
}

// The end of the wait.

TEST_P(TcpTimeWait, TheWaitEndsAfterTimeWait) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(poll().has_value()) << "PeerClosed and Closed";
    advance(59900ms);
    EXPECT_EQ(c->state(), State::TimeWait) << "at 59.9 s";
    advance(100ms);
    EXPECT_EQ(c->state(), State::Closed) << "at 60 s";
    EXPECT_FALSE(poll().has_value()) << "no second event";
    EXPECT_EQ(tcp_->table_size(), 0U);
    EXPECT_EQ(tcp_->slots_in_use(), 1U) << "the owner's until release";
    EXPECT_EQ(wheel_.pending(), 0U);
    c->release();
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
}

TEST_P(TcpTimeWait, AReleasedWaitFreesItsSlot) {
    const std::size_t nodes = tcp_->reserved_nodes_available();
    auto* c                 = wait(peer_, 4);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(tcp_->reserved_nodes_available(), nodes - 1) << "the four bytes' packet";
    const std::uint32_t index = c->index();
    c->release();
    EXPECT_TRUE(collect().empty()) << "no RST, with bytes unread";
    EXPECT_EQ(counters().resets_sent, 0U);
    EXPECT_EQ(counters().release_resets_unread, 0U);
    EXPECT_EQ(counters().connections_released, 0U) << "the close was complete";
    EXPECT_EQ(tcp_->reserved_nodes_available(), nodes) << "back at once";
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    EXPECT_EQ(tcp_->pending_events(), 0U) << "PeerClosed and Closed went with the release";
    EXPECT_EQ(wheel_.pending(), 1U) << "the wait runs on";
    EXPECT_FALSE(tcp_->connection(index).owned());
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    advance(59900ms);
    EXPECT_TRUE(tcp_->in_use(index)) << "at 59.9 s";
    advance(100ms);
    EXPECT_FALSE(tcp_->in_use(index)) << "at 60 s";
    EXPECT_EQ(tcp_->slots_in_use(), 0U);
    EXPECT_EQ(tcp_->table_size(), 0U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U);
}

TEST_P(TcpTimeWait, AReleasedConnectionEntersTheWaitOnItsOwn) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    const std::uint32_t index = c->index();
    c->release();
    EXPECT_EQ(counters().connections_released, 1U);
    receive(peer_.ack(fin[0]));
    receive(peer_.fin());
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U) << "one ACK";
    expect_wait_ack(frames[0], fin[0].tcp->sequence + 1U, peer_.snd_nxt());
    EXPECT_EQ(tcp_->connection(index).state(), State::TimeWait);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    EXPECT_EQ(tcp_->pending_events(), 0U) << "no event";
    EXPECT_EQ(counters().time_waits, 1U);
    EXPECT_EQ(counters().connections_closed, 1U);
    EXPECT_EQ(wheel_.pending(), 1U) << "the wait's timer; the FIN-WAIT-2 timer ended with the peer's FIN";
    advance(59900ms);
    EXPECT_TRUE(tcp_->in_use(index)) << "at 59.9 s";
    advance(100ms);
    EXPECT_FALSE(tcp_->in_use(index)) << "free at 60 s";
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(tcp_->pending_events(), 0U);
}

// A full table.

TEST_P(TcpTimeWait, AFullTableTakesTheOldestReleasedWait) {
    configure_tcp({.connections = 2});
    TcpPeer a{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{5000U}};
    TcpPeer b{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 2), TcpSequence{6000U}};
    auto* first = wait(a);
    ASSERT_NE(first, nullptr);
    const std::uint32_t slot_a = first->index();
    first->release();
    auto* second = wait(b);
    ASSERT_NE(second, nullptr);
    const std::uint32_t slot_b = second->index();
    second->release();
    ASSERT_EQ(tcp_->released_in_time_wait(), 2U);
    ASSERT_EQ(tcp_->slots_in_use(), 2U) << "the table is full";

    TcpPeer third{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 3), TcpSequence{7000U}};
    auto* c = open_passive(third);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->index(), slot_a) << "A entered the wait first";
    EXPECT_EQ(counters().time_wait_taken, 1U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    EXPECT_EQ(tcp_->connection(slot_b).state(), State::TimeWait) << "B still waits";
    EXPECT_TRUE(tcp_->in_use(slot_b));

    TcpPeer fourth{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 4), TcpSequence{8000U}};
    auto* d = open_passive(fourth);
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->index(), slot_b);
    EXPECT_EQ(counters().time_wait_taken, 2U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(counters().dropped_table_full, 0U);
}

TEST_P(TcpTimeWait, ARestartedWaitKeepsItsPlaceInTheTakeOrder) {
    // A restart re-arms the wait's timer and leaves the connection where it is in the list a full table takes from, so
    // a peer that keeps restarting its wait cannot keep the slot from being taken.
    configure_tcp({.connections = 2});
    TcpPeer a{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{5000U}};
    TcpPeer b{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 2), TcpSequence{6000U}};
    auto* first = wait(a);
    ASSERT_NE(first, nullptr);
    const std::uint32_t slot_a = first->index();
    first->release();
    auto* second = wait(b);
    ASSERT_NE(second, nullptr);
    const std::uint32_t slot_b = second->index();
    second->release();
    ASSERT_EQ(tcp_->released_in_time_wait(), 2U);
    receive(fin_again(a));
    ASSERT_EQ(collect().size(), 1U) << "the ACK of A's FIN again, which restarted A's wait";
    ASSERT_EQ(counters().dropped_time_wait, 1U);

    TcpPeer third{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 3), TcpSequence{7000U}};
    auto* c = open_passive(third);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->index(), slot_a) << "A was handed to the stack first, and its restart did not move it";
    EXPECT_EQ(counters().time_wait_taken, 1U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U);
    EXPECT_EQ(tcp_->connection(slot_b).state(), State::TimeWait) << "B still waits";
    EXPECT_TRUE(tcp_->in_use(slot_b));
}

TEST_P(TcpTimeWait, ConnectTakesAReleasedWaitToo) {
    configure_tcp({.connections = 1});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    c->release();
    const auto connected =
        tcp_->connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port + 1}, now_);
    ASSERT_TRUE(connected.has_value());
    EXPECT_EQ((*connected)->state(), State::SynSent);
    EXPECT_EQ(counters().time_wait_taken, 1U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    const auto frames = collect();
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].tcp->flags, TcpFlags{TcpFlag::Syn});
}

TEST_P(TcpTimeWait, AnOwnedWaitIsNeverTaken) {
    configure_tcp({.connections = 1});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    TcpPeer other{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{5000U}};
    receive(other.syn());
    EXPECT_EQ(counters().dropped_table_full, 1U);
    EXPECT_TRUE(collect().empty()) << "no SYN-ACK";
    const auto connected =
        tcp_->connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port + 2}, now_);
    ASSERT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), ConnectError::TableFull);
    EXPECT_EQ(counters().time_wait_taken, 0U);
    EXPECT_EQ(c->state(), State::TimeWait) << "the wait untouched";
    EXPECT_TRUE(c->owned());
    EXPECT_EQ(wheel_.pending(), 1U);
    EXPECT_EQ(tcp_->table_size(), 1U);
}

// Ports for an active open.

TEST_P(TcpTimeWait, ConnectDuringTheWaitTakesTheNextPort) {
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    const std::uint16_t waiting_port = c->local().port;
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    receive(peer_.fin());
    ASSERT_EQ(collect().size(), 1U) << "the ACK of the peer's FIN";
    ASSERT_EQ(c->state(), State::TimeWait);
    c->release();
    const auto again =
        tcp_->connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}, now_);
    ASSERT_TRUE(again.has_value());
    EXPECT_NE((*again)->local().port, waiting_port) << "the four-tuple in the wait is skipped";
    EXPECT_EQ(tcp_->table_size(), 2U);
    EXPECT_EQ(tcp_->released_in_time_wait(), 1U) << "a free slot was there: nothing taken";
}

TEST_P(TcpTimeWait, ConnectWithEveryPortWaitingAnswersNoPortUntilTheWaitEnds) {
    constexpr std::uint16_t only = 50000;
    configure_tcp({.ephemeral_first = only, .ephemeral_last = only});
    auto* c = open_active(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->local().port, only);
    c->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    receive(peer_.fin());
    ASSERT_EQ(collect().size(), 1U) << "the ACK of the peer's FIN";
    c->release();
    const aloe::tcp::Endpoint peer{.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port};
    auto refused = tcp_->connect(peer, now_);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ConnectError::NoPort);
    advance(59900ms);
    refused = tcp_->connect(peer, now_);
    ASSERT_FALSE(refused.has_value()) << "at 59.9 s";
    EXPECT_EQ(refused.error(), ConnectError::NoPort);
    advance(100ms);
    const auto connected = tcp_->connect(peer, now_);
    ASSERT_TRUE(connected.has_value()) << "at 60 s the port is free";
    EXPECT_EQ((*connected)->local().port, only);
}

TEST_P(TcpTimeWait, ConnectOntoAClosedUnreleasedFlowWorks) {
    constexpr std::uint16_t only = 50000;
    configure_tcp({.ephemeral_first = only, .ephemeral_last = only});
    auto* old = open_active(peer_);
    ASSERT_NE(old, nullptr);
    receive(peer_.rst());
    ASSERT_EQ(old->state(), State::Closed);
    const auto reset = poll();
    ASSERT_TRUE(reset.has_value());
    EXPECT_TRUE(reset->events.reset());
    ASSERT_EQ(tcp_->table_size(), 0U) << "Closed left the flow table";
    const auto connected =
        tcp_->connect({.address = aloe::testing::harness_ip, .port = aloe::testing::tcp_peer_port}, now_);
    ASSERT_TRUE(connected.has_value()) << "the four-tuple of a Closed connection is free";
    auto* fresh = *connected;
    EXPECT_EQ(fresh->local().port, only) << "the same four-tuple";
    EXPECT_NE(fresh->index(), old->index());
    const auto syn = collect();
    ASSERT_EQ(syn.size(), 1U);
    old->release();
    EXPECT_EQ(tcp_->table_size(), 1U) << "the old handle's release left the new connection's flow in place";
    TcpPeer again{aloe::testing::peer_spec(), TcpSequence{9000U}};
    receive(again.syn_ack(syn[0]));
    EXPECT_EQ(fresh->state(), State::Established);
    const auto event = poll();
    ASSERT_TRUE(event.has_value());
    EXPECT_TRUE(event->events.connected());
    EXPECT_EQ(event->connection, fresh);
}

// The configuration.

TEST_P(TcpTimeWait, TheConfigurationRefusesABadTimeWait) {
    EXPECT_THROW(configure_tcp({.time_wait = 0ms}), std::invalid_argument) << "no switch turns the wait off";
    EXPECT_THROW(configure_tcp({.time_wait = -1s}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.time_wait = wheel_.resolution() / 2}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.time_wait = aloe::core::Duration::max() / 4 + aloe::core::Duration{1}}),
                 std::invalid_argument);
    EXPECT_NO_THROW(configure_tcp({.time_wait = wheel_.resolution()})) << "the resolution itself is allowed";
    EXPECT_NO_THROW(configure_tcp({}));
    ASSERT_NE(tcp_, nullptr);
    EXPECT_EQ(tcp_->config().time_wait, 60s) << "the default, Linux's TCP_TIMEWAIT_LEN";
}

// Edges.

TEST_P(TcpTimeWait, TheExactPositionHoldsAcrossTheTopOfTheSequenceSpace) {
    TcpPeer top{aloe::testing::peer_spec(), TcpSequence{0xFFFFFFFEU}};
    auto* c = wait(top);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(top.snd_nxt(), TcpSequence{0U}) << "the peer's FIN took 0xFFFFFFFF, so RCV.NXT is 0";
    ASSERT_TRUE(poll().has_value()) << "PeerClosed and Closed";
    receive(top.segment({TcpFlag::Rst, TcpFlag::Ack}, {}, TcpSequence{0xFFFFFFFFU}, top.rcv_nxt()));
    EXPECT_EQ(c->state(), State::TimeWait) << "one below RCV.NXT, across the wrap";
    EXPECT_EQ(counters().time_wait_reset, 0U);
    receive(top.rst());  // at 0
    EXPECT_EQ(c->state(), State::Closed);
    EXPECT_EQ(counters().time_wait_reset, 1U);
    EXPECT_TRUE(collect().empty());
}

TEST_P(TcpTimeWait, AThousandRestartsKeepOneTimerAndOnePlaceInTheList) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->release();
    for (int restart = 1; restart <= 1000; ++restart) {
        advance(10ms);
        receive(fin_again(peer_));
        ASSERT_EQ(collect().size(), 1U) << "the ACK of FIN " << restart;
        ASSERT_EQ(wheel_.pending(), 1U) << "after FIN " << restart;
        ASSERT_EQ(tcp_->released_in_time_wait(), 1U) << "after FIN " << restart;
    }
    EXPECT_EQ(counters().dropped_time_wait, 1000U);
    // The last FIN at 10 s: the wait ends at 70 s.
    advance(59990ms);
    EXPECT_TRUE(tcp_->in_use(index)) << "at 69.99 s";
    advance(10ms);
    EXPECT_FALSE(tcp_->in_use(index)) << "free 60 s after the last FIN";
    EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_P(TcpTimeWait, TheEndOfAWaitLeavesNothingBehind) {
    configure_tcp({.connections = 2, .time_wait = 2s});
    enum class Ending : std::uint8_t { Expiry, Reset, Take };
    struct Case {
        std::string_view name{};
        Ending ending = Ending::Expiry;
    };
    std::uint16_t peer_port = aloe::testing::tcp_peer_port;
    // The take last: it leaves the table full.
    for (const Case& run : {
             Case{.name = "expiry", .ending = Ending::Expiry},
             Case{.name = "a RST",  .ending = Ending::Reset },
             Case{.name = "a take", .ending = Ending::Take  },
    }) {
        SCOPED_TRACE(run.name);
        TcpPeer peer{aloe::testing::peer_spec(++peer_port), TcpSequence{5000U}};
        auto* c = wait(peer);
        ASSERT_NE(c, nullptr);
        const std::uint32_t index = c->index();
        c->release();
        ASSERT_EQ(tcp_->released_in_time_wait(), 1U);
        const std::size_t timers = wheel_.pending();
        switch (run.ending) {
            case Ending::Expiry:
                advance(2s);
                EXPECT_FALSE(tcp_->in_use(index));
                break;
            case Ending::Reset:
                receive(peer.rst());
                EXPECT_FALSE(tcp_->in_use(index));
                break;
            case Ending::Take: {
                // The other slot to an owned connection, so the table is full; a third peer's open takes the wait's
                // slot, and its handshake completes, which leaves it no timer.
                TcpPeer owner{aloe::testing::peer_spec(++peer_port), TcpSequence{6000U}};
                ASSERT_NE(open_passive(owner), nullptr);
                TcpPeer newcomer{aloe::testing::peer_spec(++peer_port), TcpSequence{7000U}};
                auto* taken = open_passive(newcomer);
                ASSERT_NE(taken, nullptr);
                EXPECT_EQ(taken->index(), index);
                break;
            }
        }
        EXPECT_EQ(wheel_.pending(), timers - 1);
        EXPECT_EQ(tcp_->released_in_time_wait(), 0U);
        EXPECT_EQ(tcp_->pending_events(), 0U);
        EXPECT_TRUE(collect().empty()) << "nothing at the next flush";
    }
}

TEST_P(TcpTimeWait, TheNextConnectionOnAFreedSlotStartsClean) {
    configure_tcp({.time_wait = 2s});
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->release();
    advance(2s);
    ASSERT_FALSE(tcp_->in_use(index)) << "the wait expired";
    TcpPeer next{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{9000U}};
    auto* fresh = open_passive(next);
    ASSERT_NE(fresh, nullptr);
    EXPECT_EQ(fresh->index(), index) << "the slot just freed is the next one taken";
    EXPECT_TRUE(fresh->owned());
    EXPECT_EQ(fresh->state(), State::Established);
    receive(next.fin());
    ASSERT_EQ(fresh->state(), State::CloseWait);
    fresh->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(next.ack(fin[0]));
    EXPECT_EQ(fresh->state(), State::Closed) << "the second closer";
    EXPECT_EQ(counters().time_waits, 1U) << "unchanged";
    EXPECT_EQ(wheel_.pending(), 0U);
}

TEST_P(TcpTimeWaitRefusing, AnAnswerInTheWaitTheDeviceRefusesGoesAtTheFlushOnce) {
    auto* c = wait(peer_);
    ASSERT_NE(c, nullptr);
    refuse();
    receive(fin_again(peer_));
    EXPECT_EQ(counters().send_refused, 1U);
    allow();
    const auto first = collect();
    ASSERT_EQ(first.size(), 1U) << "the ACK, at the first flush";
    expect_wait_ack(first[0], c->committed(), peer_.snd_nxt());
    EXPECT_TRUE(collect().empty()) << "none at the second";
    EXPECT_EQ(c->state(), State::TimeWait);
}
