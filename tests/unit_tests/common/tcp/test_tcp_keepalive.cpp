#include <algorithm>
#include <aloe/core>
#include <aloe/fabric>
#include <aloe/frames>
#include <aloe/tcp>
#include <aloe/wire>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tcp_fixture.hpp>

// Keepalive (RFC 1122 4.2.3.6, as Linux's `tcp_keepalive_timer` does it; the life-cycle design, "Keepalive"): the stamp
// of the last ACK not below SND.UNA or in-order data held, the count of probes unanswered, and the verdict of an expiry
// (`Keepalive`); then the brick: one timer per connection, armed at Established and by its own expiry only, which waits
// while the retransmission queue holds anything, probes with the zero-window probe's segment once the connection has
// been silent for `keepalive_idle`, and gives up with a RST and `TimedOut` after `keepalive_probes` unanswered, or by
// Linux's rule under a user timeout. The brick's stack waits 2 s of silence, probes each second and gives up after
// three unanswered: probes at 2, 3 and 4 s, the end at 5 s. The fixture's handshake takes no time, at the epoch, and
// the clock moves in steps of 100 ms, so each timer fires at its deadline and every stamp below is from the epoch.
namespace {

    using namespace std::chrono_literals;
    using aloe::core::Duration;
    using aloe::core::TimePoint;
    using aloe::fabric::EmulatedOffloads;
    using aloe::frames::ParsedFrame;
    using aloe::frames::TcpPeer;
    using aloe::tcp::State;
    using aloe::tcp::TcpConfig;
    using aloe::tcp::TcpCounters;
    using aloe::wire::TcpFlag;
    using aloe::wire::TcpFlags;
    using aloe::wire::TcpSequence;
    using Keepalive = aloe::tcp::detail::Keepalive;
    using Step      = Keepalive::Step;

    // The part alone: an idle time of 10 s, a probe each second, three unanswered.
    constexpr Duration idle            = 10s;
    constexpr Duration interval        = 1s;
    constexpr std::uint8_t limit       = 3;
    constexpr Duration no_user_timeout = Duration::zero();
    constexpr TimePoint t0             = TimePoint{} + 100s;

    /// A frame the stack sent, and when: since the fixture's epoch.
    struct Sent {
        Duration at{};
        ParsedFrame frame{};
    };

    /// When each frame left, in milliseconds since the epoch.
    [[nodiscard]] std::vector<std::int64_t> stamps(const std::vector<Sent>& sent) {
        std::vector<std::int64_t> out;
        out.reserve(sent.size());
        for (const Sent& item : sent) {
            out.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(item.at).count());
        }
        return out;
    }

    /// `frame` is a keepalive probe: exactly ACK, empty, at SND.UNA - 1, acknowledging RCV.NXT.
    void expect_probe(const ParsedFrame& frame, const TcpSequence una, const TcpSequence rcv_nxt) {
        ASSERT_TRUE(frame.tcp.has_value());
        EXPECT_EQ(frame.tcp->flags, TcpFlags{TcpFlag::Ack}) << "exactly ACK";
        EXPECT_TRUE(aloe::frames::tcp_payload(frame).empty()) << "empty";
        EXPECT_EQ(frame.tcp->sequence, TcpSequence{una.value - 1U}) << "SND.UNA - 1";
        EXPECT_EQ(frame.tcp->acknowledgement, rcv_nxt);
    }

    /// `frame` is abort's RST: RST and ACK at SND.NXT, acknowledging RCV.NXT.
    void expect_reset(const ParsedFrame& frame, const TcpSequence snd_nxt, const TcpSequence rcv_nxt) {
        ASSERT_TRUE(frame.tcp.has_value());
        EXPECT_EQ(frame.tcp->flags, (TcpFlags{TcpFlag::Rst, TcpFlag::Ack}));
        EXPECT_EQ(frame.tcp->sequence, snd_nxt) << "SND.NXT";
        EXPECT_EQ(frame.tcp->acknowledgement, rcv_nxt);
    }

    /// The brick over `Fixture`, with keepalive on and a clock moved in steps of 100 ms.
    template <typename Fixture>
    class KeepaliveBrick : public Fixture {
    protected:
        using Connection = Fixture::Connection;

        static constexpr Duration step = 100ms;

        /// 2 s of silence, then a probe each second; three unanswered end the connection.
        [[nodiscard]] static TcpConfig keepalive_config() {
            return {.keepalive_idle = 2s, .keepalive_interval = 1s, .keepalive_probes = 3};
        }

        /// The stack under `keepalive_config()` and a passive open from the fixture's peer, at the epoch.
        [[nodiscard]] Connection* open() {
            this->configure_tcp(keepalive_config());
            return this->open_passive(this->peer_);
        }

        [[nodiscard]] Duration elapsed() const {
            return this->now_ - TimePoint{};
        }

        /// `c` sends `count` bytes, which the peer sees and acknowledges at once: SND.UNA moves by `count`, and the sum
        /// of its advances with it, so an ACK up to `count` below it is old and inside the bound.
        void acknowledge_data(Connection& c, const std::size_t count) {
            ASSERT_EQ(c.try_send(aloe::frames::pattern(count)), count);
            for (const ParsedFrame& frame : this->collect()) {
                this->peer_.see(frame);
            }
            this->receive(this->peer_.ack());
            ASSERT_EQ(c.unacknowledged(), 0U);
        }

        /// The peer's segment at `sequence` with `payload`, acknowledging 50 below SND.UNA: an old ACK inside the
        /// bound after `acknowledge_data(c, 100)`. The peer's state is unchanged.
        [[nodiscard]] std::vector<std::byte>
        with_old_ack(const Connection& c, const TcpSequence sequence, const std::vector<std::byte>& payload) const {
            const TcpFlags flags = payload.empty() ? TcpFlags{TcpFlag::Ack} : TcpFlags{TcpFlag::Psh, TcpFlag::Ack};
            return this->peer_.segment(flags, payload, sequence, TcpSequence{c.acknowledged().value - 50U});
        }

        /// The clock moved to `until`, since the epoch, in steps of 100 ms, and every frame the stack sent, collected
        /// after each step, with that step's stamp.
        [[nodiscard]] std::vector<Sent> run_until(const Duration until) {
            std::vector<Sent> sent;
            while (elapsed() < until) {
                this->advance(std::min(step, until - elapsed()));
                for (ParsedFrame& frame : this->collect()) {
                    sent.push_back({.at = elapsed(), .frame = std::move(frame)});
                }
            }
            return sent;
        }

        /// The frames of `sent` to `peer`'s port.
        [[nodiscard]] static std::vector<Sent> to(const std::vector<Sent>& sent, const TcpPeer& peer) {
            std::vector<Sent> out;
            for (const Sent& item : sent) {
                if (item.frame.tcp && item.frame.tcp->destination_port == peer.spec().source_port) {
                    out.push_back(item);
                }
            }
            return out;
        }

        /// The next event is `TimedOut` for `c`, and no other is pending.
        void expect_timed_out(const Connection* c) {
            const auto event = this->poll();
            ASSERT_TRUE(event.has_value());
            EXPECT_EQ(event->connection, c);
            EXPECT_TRUE(event->events.timed_out());
            EXPECT_FALSE(this->poll().has_value());
        }

        [[nodiscard]] const TcpCounters& counters() const {
            return this->tcp_->counters();
        }
    };

    using TcpKeepaliveBrick    = KeepaliveBrick<aloe::testing::TcpFixture>;
    using TcpKeepaliveRefusing = KeepaliveBrick<aloe::testing::TcpRefusingFixture>;

    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpKeepaliveBrick,
                             ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);
    INSTANTIATE_TEST_SUITE_P(Offloads,
                             TcpKeepaliveRefusing,
                             ::testing::Values(EmulatedOffloads::None, EmulatedOffloads::Checksums),
                             aloe::testing::offloads_name);

}  // namespace

// The part alone.

TEST(TcpKeepalive, SomethingQueuedWaitsAFullIdlePeriod) {
    Keepalive keepalive;
    keepalive.start(t0);
    const Keepalive::Expiry expiry = keepalive.expire(t0 + 10s, true, idle, interval, limit, no_user_timeout);
    EXPECT_EQ(expiry.step, Step::Wait) << "silent for the idle time, but something is queued";
    EXPECT_EQ(expiry.after, idle);
}

TEST(TcpKeepalive, LessThanIdleWaitsTheRemainder) {
    Keepalive keepalive;
    keepalive.start(t0);
    keepalive.heard(t0 + 4s);
    const Keepalive::Expiry expiry = keepalive.expire(t0 + 10s, false, idle, interval, limit, no_user_timeout);
    EXPECT_EQ(expiry.step, Step::Wait);
    EXPECT_EQ(expiry.after, 4s) << "10 s from the segment heard at 4 s";
}

TEST(TcpKeepalive, IdleProbes) {
    Keepalive keepalive;
    keepalive.start(t0);
    const Keepalive::Expiry expiry = keepalive.expire(t0 + 10s, false, idle, interval, limit, no_user_timeout);
    EXPECT_EQ(expiry.step, Step::Probe);
    EXPECT_EQ(expiry.after, interval);
    EXPECT_EQ(keepalive.out(), 0U) << "counted only once the probe left";
    keepalive.probed(t0 + 10s);
    EXPECT_EQ(keepalive.out(), 1U);
}

TEST(TcpKeepalive, ThreeUnansweredGiveUpAtTheFourthExpiry) {
    Keepalive keepalive;
    keepalive.start(t0);
    for (int round = 0; round < 3; ++round) {
        const TimePoint now = t0 + 10s + round * 1s;
        EXPECT_EQ(keepalive.expire(now, false, idle, interval, limit, no_user_timeout).step, Step::Probe) << round;
        keepalive.probed(now);
    }
    EXPECT_EQ(keepalive.out(), 3U);
    EXPECT_EQ(keepalive.expire(t0 + 13s, false, idle, interval, limit, no_user_timeout).step, Step::GiveUp);
}

TEST(TcpKeepalive, AnAnswerAtTheProbesOwnStampClearsTheCount) {
    Keepalive keepalive;
    keepalive.start(t0);
    const TimePoint t = t0 + 10s;
    ASSERT_EQ(keepalive.expire(t, false, idle, interval, limit, no_user_timeout).step, Step::Probe);
    keepalive.probed(t);
    ASSERT_EQ(keepalive.out(), 1U);
    keepalive.heard(t);  // the answer, at the probe's own stamp
    EXPECT_EQ(keepalive.expire(t + 10s, false, idle, interval, limit, no_user_timeout).step, Step::Probe);
    EXPECT_EQ(keepalive.out(), 0U) << "an answer not older than the probe clears the count";
}

TEST(TcpKeepalive, TheUserTimeoutReplacesTheCount) {
    // Linux's rule: the connection ends at the first expiry where the silence reached the user timeout and a probe
    // went.
    {
        Keepalive keepalive;
        keepalive.start(t0);
        for (const Duration at : {10s, 11s}) {
            ASSERT_EQ(keepalive.expire(t0 + at, false, idle, interval, limit, 12s).step, Step::Probe);
            keepalive.probed(t0 + at);
        }
        EXPECT_EQ(keepalive.expire(t0 + 12s, false, idle, interval, limit, 12s).step, Step::GiveUp)
            << "two of three unanswered, the silence at the user timeout";
    }
    {
        Keepalive keepalive;
        keepalive.start(t0);
        ASSERT_EQ(keepalive.expire(t0 + 10s, false, idle, interval, 1, 30s).step, Step::Probe);
        keepalive.probed(t0 + 10s);
        EXPECT_EQ(keepalive.expire(t0 + 11s, false, idle, interval, 1, 30s).step, Step::Probe)
            << "the count reached its limit, the silence not the user timeout";
    }
    {
        Keepalive keepalive;
        keepalive.start(t0);
        EXPECT_EQ(keepalive.expire(t0 + 10s, false, idle, interval, limit, 5s).step, Step::Probe)
            << "past the user timeout, but no probe went yet";
        keepalive.probed(t0 + 10s);
        EXPECT_EQ(keepalive.expire(t0 + 11s, false, idle, interval, limit, 5s).step, Step::GiveUp);
    }
}

// The brick.

TEST_P(TcpKeepaliveBrick, OffNothingIsProbed) {
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(wheel_.pending(), 0U) << "nothing armed at Established";
    for (int hour = 1; hour <= 24; ++hour) {
        advance(1h);
        EXPECT_TRUE(collect().empty()) << hour;
        EXPECT_EQ(wheel_.pending(), 0U) << hour;
    }
    EXPECT_EQ(c->state(), State::Established);
    EXPECT_EQ(counters().keepalive_probes_sent, 0U);
}

TEST_P(TcpKeepaliveBrick, TheFirstProbeGoesAfterTheIdleTime) {
    auto* c = open();
    ASSERT_NE(c, nullptr);
    EXPECT_TRUE(run_until(1900ms).empty()) << "nothing before the idle time";
    const auto sent = run_until(2s);
    ASSERT_EQ(sent.size(), 1U);
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt());
    EXPECT_EQ(counters().keepalive_probes_sent, 1U);
    EXPECT_EQ(counters().zero_window_probes, 0U) << "counted apart";
    EXPECT_EQ(c->state(), State::Established);
}

TEST_P(TcpKeepaliveBrick, ProbesFollowAtTheInterval) {
    auto* c = open();
    ASSERT_NE(c, nullptr);
    const auto sent = run_until(4500ms);
    EXPECT_EQ(stamps(sent), (std::vector<std::int64_t>{2000, 3000, 4000}));
    for (const Sent& item : sent) {
        expect_probe(item.frame, c->acknowledged(), peer_.snd_nxt());
    }
    EXPECT_EQ(counters().keepalive_probes_sent, 3U);
    EXPECT_EQ(c->state(), State::Established);
}

TEST_P(TcpKeepaliveBrick, UnansweredProbesEndTheConnection) {
    auto* c = open();
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(stamps(run_until(4900ms)), (std::vector<std::int64_t>{2000, 3000, 4000}));
    EXPECT_FALSE(poll().has_value()) << "three unanswered, and the next expiry not yet";
    const auto end = run_until(5s);
    ASSERT_EQ(end.size(), 1U) << "the fourth expiry";
    expect_reset(end[0].frame, c->committed(), peer_.snd_nxt());
    expect_timed_out(c);
    EXPECT_EQ(c->state(), State::Closed);
    EXPECT_EQ(counters().connections_timed_out, 1U);
    EXPECT_EQ(counters().connections_keepalive_timed_out, 1U);
    EXPECT_EQ(counters().keepalive_probes_sent, 3U);
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_TRUE(run_until(10s).empty()) << "nothing after the end";
}

TEST_P(TcpKeepaliveBrick, AnAnswerStartsTheIdleTimeAgain) {
    auto* c = open();
    ASSERT_NE(c, nullptr);
    const auto first = run_until(2s);
    ASSERT_EQ(stamps(first), (std::vector<std::int64_t>{2000}));
    ASSERT_TRUE(run_until(2200ms).empty());
    receive(peer_.ack(first[0].frame));  // the peer answers the probe at 2.2 s
    EXPECT_TRUE(collect().empty()) << "the answer draws nothing";
    // The expiry at 3 s finds 800 ms of silence and waits the rest: the next probe 2 s after the answer, and the count
    // starts again, three more before the end.
    const auto sent = run_until(7500ms);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{4200, 5200, 6200, 7200}));
    for (std::size_t index = 0; index < 3; ++index) {
        expect_probe(sent[index].frame, c->acknowledged(), peer_.snd_nxt());
    }
    expect_reset(sent[3].frame, c->committed(), peer_.snd_nxt());
    expect_timed_out(c);
    EXPECT_EQ(counters().keepalive_probes_sent, 4U);
}

TEST_P(TcpKeepaliveBrick, ASegmentHeardPutsTheProbeOff) {
    auto* c = open();
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(run_until(1500ms).empty());
    receive(peer_.data(aloe::frames::pattern(10)));  // at 1.5 s
    ASSERT_EQ(collect().size(), 1U) << "the data's ACK";
    const auto sent = run_until(3600ms);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{3500})) << "2 s after the data, none at the idle time";
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt());
}

TEST_P(TcpKeepaliveBrick, AnOldAckDoesNotPutTheProbeOff) {
    // An old ACK inside the bound passes the ACK's checks, but Linux's `tcp_ack` jumps to `old_ack` before it writes
    // `rcv_tstamp`, and without data no `lrcvtime` moves: replayed, it would keep a dead connection open.
    auto* c = open();
    ASSERT_NE(c, nullptr);
    ASSERT_NO_FATAL_FAILURE(acknowledge_data(*c, 100));  // at the epoch
    ASSERT_TRUE(run_until(1500ms).empty());
    receive(with_old_ack(*c, peer_.snd_nxt(), {}));  // at 1.5 s
    EXPECT_TRUE(collect().empty()) << "an old ACK draws nothing";
    EXPECT_EQ(counters().dropped_old_ack, 0U) << "inside the bound";
    const auto sent = run_until(2100ms);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{2000})) << "2 s after the ACK of the data";
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt());
}

TEST_P(TcpKeepaliveBrick, InOrderDataWithAnOldAckPutsTheProbeOff) {
    // In-order data held moves the stamp whatever its ACK, as Linux's `tcp_event_data_recv` writes `lrcvtime`.
    auto* c = open();
    ASSERT_NE(c, nullptr);
    ASSERT_NO_FATAL_FAILURE(acknowledge_data(*c, 100));
    ASSERT_TRUE(run_until(1500ms).empty());
    receive(with_old_ack(*c, peer_.snd_nxt(), aloe::frames::pattern(10)));  // at 1.5 s
    ASSERT_EQ(c->unread().size_bytes(), 10U) << "taken";
    ASSERT_EQ(collect().size(), 1U) << "the data's ACK";
    const auto sent = run_until(3600ms);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{3500})) << "2 s after the data, none at the idle time";
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt() + 10U);
}

TEST_P(TcpKeepaliveBrick, DataAboveAGapDoesNotPutTheProbeOffAndTheDataThatFillsItDoes) {
    // Linux's out-of-order queue writes no `lrcvtime`, and the data that fills the gap is in-order data held: both with
    // an old ACK, so only the data can move the stamp.
    auto* c = open();
    ASSERT_NE(c, nullptr);
    ASSERT_NO_FATAL_FAILURE(acknowledge_data(*c, 100));
    ASSERT_TRUE(run_until(1500ms).empty());
    const TcpSequence next = peer_.snd_nxt();
    receive(with_old_ack(*c, next + 10U, aloe::frames::pattern(10)));  // above a gap, at 1.5 s
    ASSERT_EQ(collect().size(), 1U) << "the answer above a gap";
    const auto first = run_until(2s);
    ASSERT_EQ(stamps(first), (std::vector<std::int64_t>{2000})) << "2 s after the ACK of the data";
    expect_probe(first[0].frame, c->acknowledged(), next);
    ASSERT_TRUE(run_until(2500ms).empty());
    receive(with_old_ack(*c, next, aloe::frames::pattern(10)));  // the gap filled, at 2.5 s
    ASSERT_EQ(c->unread().size_bytes(), 20U) << "joined";
    ASSERT_EQ(collect().size(), 1U) << "the ACK of the run";
    // The expiry at 3 s finds 500 ms of silence and waits the rest: the next probe 2 s after the data that filled it.
    const auto second = run_until(4600ms);
    ASSERT_EQ(stamps(second), (std::vector<std::int64_t>{4500}));
    expect_probe(second[0].frame, c->acknowledged(), next + 20U);
}

TEST_P(TcpKeepaliveBrick, NothingIsProbedWhileSomethingIsQueued) {
    configure_tcp({.data_retries = 15, .keepalive_idle = 2s, .keepalive_interval = 1s, .keepalive_probes = 3});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->try_send(aloe::frames::pattern(100)), 100U);
    const auto data = collect();
    ASSERT_EQ(data.size(), 1U);
    // Never acknowledged: the RTO's resends at 200 ms, doubling from rto_min, and nothing else.
    const auto sent = run_until(20s);
    EXPECT_EQ(stamps(sent), (std::vector<std::int64_t>{200, 600, 1400, 3000, 6200, 12600}));
    for (const Sent& item : sent) {
        ASSERT_TRUE(item.frame.tcp.has_value());
        EXPECT_EQ(item.frame.tcp->sequence, c->acknowledged()) << "the head again";
        EXPECT_EQ(aloe::frames::tcp_payload(item.frame).size(), 100U);
    }
    EXPECT_EQ(counters().keepalive_probes_sent, 0U);
    EXPECT_EQ(wheel_.pending(), 2U) << "the RTO and keepalive's timer, which waits";
    EXPECT_EQ(c->state(), State::Established);
}

TEST_P(TcpKeepaliveBrick, ItProbesInCloseWaitAndAnOwnedFinWait2) {
    configure_tcp(keepalive_config());
    TcpPeer other{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{9000U}};
    auto* waiting = open_passive(peer_);
    ASSERT_NE(waiting, nullptr);
    auto* closing = open_passive(other);
    ASSERT_NE(closing, nullptr);
    receive(peer_.fin());
    ASSERT_EQ(waiting->state(), State::CloseWait);
    ASSERT_EQ(collect().size(), 1U) << "the FIN's ACK";
    closing->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(other.ack(fin[0]));
    ASSERT_EQ(closing->state(), State::FinWait2);
    for (auto event = poll(); event.has_value(); event = poll()) {
        std::ignore = event;  // drained: PeerClosed, Acked
    }
    const auto sent       = run_until(5s);
    const auto to_waiting = to(sent, peer_);
    const auto to_closing = to(sent, other);
    ASSERT_EQ(stamps(to_waiting), (std::vector<std::int64_t>{2000, 3000, 4000, 5000})) << "in CloseWait";
    ASSERT_EQ(stamps(to_closing), (std::vector<std::int64_t>{2000, 3000, 4000, 5000})) << "in an owned FinWait2";
    for (std::size_t index = 0; index < 3; ++index) {
        expect_probe(to_waiting[index].frame, waiting->acknowledged(), peer_.snd_nxt());
        expect_probe(to_closing[index].frame, closing->acknowledged(), other.snd_nxt());
    }
    expect_reset(to_waiting[3].frame, waiting->committed(), peer_.snd_nxt());
    expect_reset(to_closing[3].frame, closing->committed(), other.snd_nxt());
    std::vector<const Connection*> timed_out;
    for (auto event = poll(); event.has_value(); event = poll()) {
        EXPECT_TRUE(event->events.timed_out());
        timed_out.push_back(event->connection);
    }
    EXPECT_EQ(timed_out.size(), 2U);
    EXPECT_NE(std::ranges::find(timed_out, closing), timed_out.end()) << "the half-closed one ends when unanswered";
    EXPECT_EQ(closing->state(), State::Closed);
    EXPECT_EQ(waiting->state(), State::Closed);
    EXPECT_EQ(counters().connections_keepalive_timed_out, 2U);
}

TEST_P(TcpKeepaliveBrick, ItDoesNotProbeAReleasedConnectionOrAWait) {
    configure_tcp(keepalive_config());
    TcpPeer other{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{9000U}};
    auto* released = open_passive(peer_);
    ASSERT_NE(released, nullptr);
    auto* waiting = open_passive(other);
    ASSERT_NE(waiting, nullptr);
    const std::uint32_t index = released->index();
    released->shutdown_write();
    const auto fin = collect();
    ASSERT_EQ(fin.size(), 1U);
    receive(peer_.ack(fin[0]));
    ASSERT_EQ(released->state(), State::FinWait2);
    released->release();
    waiting->shutdown_write();
    const auto other_fin = collect();
    ASSERT_EQ(other_fin.size(), 1U);
    receive(other.ack(other_fin[0]));
    receive(other.fin());
    ASSERT_EQ(collect().size(), 1U) << "the ACK of the peer's FIN";
    ASSERT_EQ(waiting->state(), State::TimeWait);
    EXPECT_EQ(wheel_.pending(), 2U) << "the FIN-WAIT-2 timer and the wait's, neither keepalive's";
    EXPECT_TRUE(run_until(10s).empty());
    EXPECT_EQ(counters().keepalive_probes_sent, 0U);
    EXPECT_EQ(tcp_->connection(index).state(), State::FinWait2) << "still waiting for the peer's FIN";
    EXPECT_EQ(waiting->state(), State::TimeWait);
}

TEST_P(TcpKeepaliveBrick, AReleaseBeforeTheAckOfTheFinStopsKeepalive) {
    // Released in FinWait1, nothing takes the third timer over, as the FIN-WAIT-2 timer and the wait do above: the
    // release itself stops keepalive's (`hand_over`), and only the FIN's resends follow, at the RTO, doubling.
    auto* c = open();
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    c->shutdown_write();
    ASSERT_EQ(collect().size(), 1U) << "the FIN";
    c->release();
    ASSERT_EQ(tcp_->connection(index).state(), State::FinWait1);
    EXPECT_EQ(wheel_.pending(), 1U) << "the RTO's timer alone";
    const auto sent = run_until(4s);
    EXPECT_EQ(stamps(sent), (std::vector<std::int64_t>{200, 600, 1400, 3000}));
    for (const Sent& item : sent) {
        ASSERT_TRUE(item.frame.tcp.has_value());
        EXPECT_EQ(item.frame.tcp->flags, (TcpFlags{TcpFlag::Fin, TcpFlag::Ack}));
        EXPECT_EQ(item.frame.tcp->sequence, tcp_->connection(index).acknowledged()) << "the FIN again, at SND.UNA";
    }
    EXPECT_EQ(counters().keepalive_probes_sent, 0U);
    EXPECT_EQ(wheel_.pending(), 1U);
}

TEST_P(TcpKeepaliveBrick, ItDoesNotProbeBeforeEstablished) {
    configure_tcp(keepalive_config());
    ASSERT_TRUE(tcp_->listen(aloe::testing::tcp_listen_port).has_value());
    receive(peer_.syn());
    ASSERT_EQ(collect().size(), 1U) << "the SYN-ACK";
    // The handshake's ACK never comes: the SYN-ACK again after rto_initial, 1 s, then 2 s later, and nothing else.
    const auto sent = run_until(4500ms);
    EXPECT_EQ(stamps(sent), (std::vector<std::int64_t>{1000, 3000}));
    for (const Sent& item : sent) {
        EXPECT_TRUE(aloe::testing::is_flags(item.frame, {TcpFlag::Syn, TcpFlag::Ack}));
    }
    EXPECT_EQ(counters().keepalive_probes_sent, 0U);
}

TEST_P(TcpKeepaliveBrick, WithAUserTimeoutLinuxsRuleEndsIt) {
    configure_tcp({.keepalive_idle = 2s, .keepalive_interval = 1s, .keepalive_probes = 3, .user_timeout = 2500ms});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    // At 3 s the silence passed the user timeout and one probe went: the end, though the count is one of three.
    const auto sent = run_until(5s);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{2000, 3000}));
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt());
    expect_reset(sent[1].frame, c->committed(), peer_.snd_nxt());
    expect_timed_out(c);
    EXPECT_EQ(counters().connections_timed_out, 1U);
    EXPECT_EQ(counters().connections_keepalive_timed_out, 1U);
    EXPECT_EQ(counters().keepalive_probes_sent, 1U);
}

TEST_P(TcpKeepaliveBrick, TheProbeSitsOneBelowAnUnaOfZero) {
    configure_tcp(keepalive_config());
    force_next_isn(TcpSequence{0xFFFFFFFFU});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->acknowledged(), TcpSequence{0U}) << "the SYN-ACK took the ISS, 0xFFFFFFFF";
    const auto sent = run_until(2s);
    ASSERT_EQ(sent.size(), 1U);
    ASSERT_TRUE(sent[0].frame.tcp.has_value());
    EXPECT_EQ(sent[0].frame.tcp->sequence, TcpSequence{0xFFFFFFFFU}) << "wrapped";
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt());
}

TEST_P(TcpKeepaliveBrick, SegmentsEveryTickForAnHourProbeNothing) {
    configure_tcp({.keepalive_idle = 10s, .keepalive_interval = 1s, .keepalive_probes = 3});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(wheel_.pending(), 1U) << "keepalive's timer, armed at Established";
    const std::size_t fired = timers_fired_;
    for (int second = 1; second <= 3600; ++second) {
        advance(1s);
        receive(peer_.ack());
        ASSERT_EQ(wheel_.pending(), 1U) << "at " << second << " s: one timer, keepalive's, and no other";
    }
    // The timer is not pushed out by the segments: it fires, and each expiry waits the rest of the idle time. The
    // wheel fires before each second's segment, so the expiry at 10 s finds the segment heard at 9 s and waits 9 s
    // more, and so on: an expiry every 9 s from 10 s, 399 in the hour. A timer re-armed per segment would fire none.
    EXPECT_EQ(timers_fired_ - fired, 399U);
    EXPECT_TRUE(collect().empty());
    EXPECT_EQ(counters().keepalive_probes_sent, 0U);
    EXPECT_EQ(c->state(), State::Established);
}

TEST_P(TcpKeepaliveRefusing, ARefusedProbeIsNotCountedAndIsTriedAgain) {
    auto* c = open();
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(run_until(1900ms).empty());
    refuse();
    EXPECT_TRUE(run_until(2s).empty()) << "the probe at the idle time is refused";
    EXPECT_EQ(counters().keepalive_probes_sent, 0U) << "and not counted";
    EXPECT_EQ(counters().send_refused, 1U) << "it was tried";
    EXPECT_TRUE(run_until(2400ms).empty());
    allow();
    // Tried again 500 ms after the refusal; the refused one was not unanswered, so three probes go before the end.
    const auto sent = run_until(6s);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{2500, 3500, 4500, 5500}));
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt());
    expect_reset(sent[3].frame, c->committed(), peer_.snd_nxt());
    EXPECT_EQ(counters().keepalive_probes_sent, 3U);
}

TEST_P(TcpKeepaliveRefusing, ARefusedProbeIsTriedAgainAfterAShorterInterval) {
    configure_tcp({.keepalive_idle = 2s, .keepalive_interval = 200ms, .keepalive_probes = 3});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    ASSERT_TRUE(run_until(1900ms).empty());
    refuse();
    EXPECT_TRUE(run_until(2100ms).empty()) << "the probe at the idle time is refused";
    EXPECT_EQ(counters().keepalive_probes_sent, 0U) << "and not counted";
    EXPECT_EQ(counters().send_refused, 1U) << "it was tried";
    allow();
    // Tried again after the interval, 200 ms, which is shorter than 500 ms; then two more at the interval, and the end.
    const auto sent = run_until(3s);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{2200, 2400, 2600, 2800}));
    expect_probe(sent[0].frame, c->acknowledged(), peer_.snd_nxt());
    expect_reset(sent[3].frame, c->committed(), peer_.snd_nxt());
    EXPECT_EQ(counters().keepalive_probes_sent, 3U);
}

TEST_P(TcpKeepaliveBrick, AProbeThatFindsNoNextHopCountsAsUnanswered) {
    // The harness's learned entry, confirmed when the fixture seeded it at the epoch, expires at 120 s, and the peer
    // answers no ARP: from 150 s on every probe finds no next hop and draws only an ARP request. Each counts as an
    // unanswered probe, as Linux counts one it hands to an unresolved neighbour, so the probes at 150, 151 and 152 s
    // end the connection at 153 s, where the RST finds no next hop either. None of them left, and none is counted in
    // `keepalive_probes_sent`.
    configure_tcp({.keepalive_idle = 150s, .keepalive_interval = 1s, .keepalive_probes = 3});
    auto* c = open_passive(peer_);
    ASSERT_NE(c, nullptr);
    const auto has_tcp = [](const Sent& item) { return item.frame.tcp.has_value(); };
    EXPECT_TRUE(run_until(149900ms).empty()) << "nothing before the idle time";
    const auto at_idle = run_until(150s);
    ASSERT_FALSE(at_idle.empty()) << "an ARP request at 150 s";
    ASSERT_TRUE(at_idle[0].frame.arp.has_value());
    EXPECT_EQ(at_idle[0].frame.arp->operation, aloe::wire::ArpOperation::Request);
    EXPECT_EQ(at_idle[0].frame.arp->target_ip, aloe::testing::harness_ip);
    EXPECT_TRUE(std::ranges::none_of(at_idle, has_tcp)) << "no probe leaves";
    EXPECT_GT(counters().send_unresolved, 0U);
    for (const Duration at : {151s, 152s}) {
        EXPECT_TRUE(std::ranges::none_of(run_until(at), has_tcp)) << "at " << at.count();
        EXPECT_EQ(c->state(), State::Established) << "at " << at.count();
        EXPECT_FALSE(poll().has_value()) << "at " << at.count();
    }
    EXPECT_TRUE(std::ranges::none_of(run_until(153s), has_tcp)) << "the RST cannot leave";
    EXPECT_EQ(c->state(), State::Closed) << "three unanswered at 153 s";
    expect_timed_out(c);
    EXPECT_EQ(counters().connections_timed_out, 1U);
    EXPECT_EQ(counters().connections_keepalive_timed_out, 1U);
    EXPECT_EQ(counters().keepalive_probes_sent, 0U);
    EXPECT_EQ(wheel_.pending(), 0U);
    EXPECT_TRUE(std::ranges::none_of(run_until(160s), has_tcp));
    EXPECT_EQ(c->state(), State::Closed) << "at 160 s";
}

TEST_P(TcpKeepaliveBrick, TheNextConnectionOnAFreedSlotStartsClean) {
    auto* c = open();
    ASSERT_NE(c, nullptr);
    const std::uint32_t index = c->index();
    ASSERT_EQ(stamps(run_until(5s)), (std::vector<std::int64_t>{2000, 3000, 4000, 5000}));
    expect_timed_out(c);
    c->release();
    ASSERT_FALSE(tcp_->in_use(index));
    ASSERT_TRUE(run_until(5300ms).empty());
    TcpPeer next{aloe::testing::peer_spec(aloe::testing::tcp_peer_port + 1), TcpSequence{9000U}};
    auto* fresh = open_passive(next);  // at 5.3 s
    ASSERT_NE(fresh, nullptr);
    EXPECT_EQ(fresh->index(), index) << "the slot just freed is the next one taken";
    // Its own stamp and a count from zero: the first probe 2 s after its handshake, and three before the end.
    const auto sent = run_until(10500ms);
    ASSERT_EQ(stamps(sent), (std::vector<std::int64_t>{7300, 8300, 9300, 10300}));
    for (std::size_t index_sent = 0; index_sent < 3; ++index_sent) {
        expect_probe(sent[index_sent].frame, fresh->acknowledged(), next.snd_nxt());
    }
    expect_reset(sent[3].frame, fresh->committed(), next.snd_nxt());
    expect_timed_out(fresh);
}

// The configuration.

TEST_P(TcpKeepaliveBrick, TheConfigurationRefusesBadKeepaliveSettings) {
    const Duration quarter = Duration::max() / 4;
    EXPECT_THROW(configure_tcp({.keepalive_idle = -1s}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.keepalive_idle = wheel_.resolution() / 2}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.keepalive_idle = quarter + Duration{1}}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.keepalive_interval = 0ms}), std::invalid_argument) << "with keepalive off too";
    EXPECT_THROW(configure_tcp({.keepalive_interval = wheel_.resolution() / 2}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.keepalive_interval = quarter + Duration{1}}), std::invalid_argument);
    EXPECT_THROW(configure_tcp({.keepalive_probes = 0}), std::invalid_argument);
    EXPECT_NO_THROW(configure_tcp({.keepalive_idle = 0ms, .keepalive_interval = wheel_.resolution()})) << "off";
    EXPECT_NO_THROW(configure_tcp({.keepalive_idle = 0ms, .keepalive_interval = quarter})) << "off";
    EXPECT_NO_THROW(configure_tcp({.keepalive_idle = wheel_.resolution()})) << "the resolution itself is allowed";
    EXPECT_NO_THROW(configure_tcp({.keepalive_idle = quarter}));
    EXPECT_NO_THROW(configure_tcp({}));
    ASSERT_NE(tcp_, nullptr);
}
