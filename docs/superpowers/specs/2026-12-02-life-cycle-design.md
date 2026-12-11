# Life cycle: TIME_WAIT, `release()` during a close, the FIN-WAIT-2 timer and keepalive

Status: design, from the brainstorm of 2026-12-02, for the second of four pull requests under issue #21 (phase 2,
step 6 of `docs/roadmap.md`). The premises were checked against the code on `main` at 34132a4, and what Linux does
was read from its source at commit 4405c18c95d2d0f99f6c581ef0ee8591a1aa6ccd on 2026-12-02, the commit the hardening
design read; where a premise failed, this document says so. Private, like every file under `docs/superpowers/`; the
public summary is the TCP page, the stream page and the roadmap once the work lands.

## Goal

A connection's end is the part of the brick that is still phase 1's. The last ACK of a close takes the connection
straight to `Closed`, so when that ACK is lost the peer's FIN, sent again, is answered with a RST and the peer's
application reads an error at the end of a clean session. `release()` resets anything that is not yet `Closed`, so
a program that has said everything it had to say must still hold the connection until the peer has answered. A
half-closed connection whose peer never sends its FIN waits for ever. And a session that is idle for hours has no
way to learn that its peer is gone.

This pull request closes those:

- TIME_WAIT: the side that closed first keeps the connection for a minute, acknowledges a FIN that comes again, and
  lets a new connection take the same four-tuple only by the rule of RFC 6191;
- `release()` after `close()` hands the connection to the stack, which finishes the close on its own and frees the
  slot, in bounded time once the peer falls silent;
- the FIN-WAIT-2 timer, for a connection the application let go of;
- the reset for a close that throws data away (RFC 1122 4.2.2.13, RFC 2525 2.17);
- keepalive (RFC 1122 4.2.3.6), configured per stack and off by default.

What the application sees is one new state, `TimeWait`, a `release()` that no longer resets after a `close()`,
configuration fields and counters. There is no new event and no new sender.

## The four pull requests of step 6

| PR | Contents |
|---|---|
| 1. Hardening and edge cases | Landed as #45 and #46. |
| 2. Life cycle | This document. |
| 3. ICMP and path MTU | A list of ICMP errors out of `net`, destination unreachable ending a connect, a shrunken MSS and the split of kept segments. |
| 4. Phase close | The comparison against Linux under netem, the soak run, the owed root runs, the documentation; then the author's release and branch. |

The hardening design listed one more item for this pull request, "the event for a connection that leaves the fast
path". The author dropped it on 2026-12-02; see "Non-goals".

## Goals, non-goals, anti-goals

Goals:

- A close whose last ACK was lost still ends cleanly on both sides: the peer's FIN, sent again, is acknowledged for
  as long as TIME_WAIT lasts, every time.
- A program may `release()` a connection as soon as it has called `close()` and read what it wanted. The stack sends
  no RST for that, finishes the close, and frees the slot. A released connection whose peer falls silent, at any
  point, is freed within a time the configuration fixes; what a peer that keeps answering can stretch, and by how
  much, is stated under "How long a released connection can last".
- For `time_wait` after a close that this side began, no segment of the old connection is taken for a new one on
  the same four-tuple, and a new connection on it is accepted only when its SYN is provably newer.
- A close that discards received data says so to the peer with a RST, at `release()` and when data arrives
  afterwards.
- With keepalive switched on, a connection that has been silent for `keepalive_idle` is probed, and one whose peer
  answers no probe is reset and ended with `TimedOut`.
- The RFCs are the specification; where they leave a choice, Aloe does what Linux does at the commit named above,
  and each place where this design does something else is listed under "Where this departs".
- The tick path stays as it is. With keepalive off, an in-order segment and an in-order ACK do nothing more than
  today; with it on, a segment stores one stamp. The tick-to-trade benchmark on the finished branch shows no change
  against `main` at the branch point beyond run-to-run noise, 10 to 20 ns on the 64-byte tick at level 0,
  cross-core.

Non-goals, each with where it belongs:

- The event for a connection that leaves the fast path. Dropped by the author: in a hand-written loop the code that
  serves a connection sees a loss only as lateness, `Readable` when the gap fills and `Acked` when the resend is
  acknowledged, and it waits; nothing would read the event. The stack's counters stay the signal, and
  `recovery_state()`, `retransmit_count()` and `probing()` answer for one connection. The roadmap and the TCP page
  stop promising the event.
- ICMP and path MTU: PR 3. The comparison under netem, the soak run and the owed root runs: PR 4.
- A small table of its own for TIME_WAIT, as Linux's `inet_timewait_sock`. The wait lives in the connection's
  ordinary slot; a client holds few connections. A server whose churn fills the table is after phase 2.
- Reusing a four-tuple in TIME_WAIT for an active open (Linux's `tcp_tw_reuse`, which is loopback only by
  default). `connect` skips such a port, as it skips any taken one.
- A FIN-WAIT-2 timer for a connection its owner still holds. Linux has none either: an owner that half-closed and
  still reads keeps its connection as long as it likes, and keepalive is what ends one whose peer vanished.
- A per-connection keepalive switch, `SO_LINGER`, and Linux's `linger2`.
- A limit on the number of released connections, Linux's `tcp_max_orphans`. The table bounds them, and each ends
  by a timer.
- Returning to TIME_WAIT when a SYN accepted in it proves an old duplicate (RFC 1122 4.2.2.13, rule 2). Linux
  does not either, and says so in its source.
- SYN cookies and a keyed flow-table hash: after phase 2, as the roadmap says.

Anti-goals, which would make this a failure even if it built and passed:

- A RST sent because of `release()` on a connection that called `close()` and has nothing unread.
- A released connection that raises an event, that holds a packet of the receive pool, or that is still in the
  table after the bounds of "How long a released connection can last" have passed.
- A slot that no path frees. Every way a released connection can end is listed under "A released connection", and
  each ends in the slot freed.
- A slot the application still owns taken for another connection.
- A wheel timer armed or cancelled per segment for keepalive, or a clock read anywhere in `tcp`.
- A switch that turns TIME_WAIT off. Its length is a setting; zero is refused.
- A regression of the benchmark's 64-byte tick that is merged without a number and a reason beside it.

## What the issue and the earlier designs assumed, checked

Against `main` at 34132a4:

- **"There is no TIME_WAIT: the slot is the owner's until `release`"** (the TCP page). True. `Lifecycle::finish`
  sets `Closed` once the last ACK is queued (`lifecycle.hpp:360`), and a segment for a `Closed` connection that is
  not yet released is answered with a RST and counted in `dropped_closed` (`receiver.hpp:128`). After `release()`
  there is no connection, and the answer is the same RST. So a FIN that comes again is always reset.
- **`release()` resets a connection that is not `Closed`.** True: `Lifecycle::release` calls `abort` first
  (`lifecycle.hpp:277`), and `abort` sends a RST in every state but `SynSent`.
- **#21, "TIME_WAIT. The client closes first, so it holds it; reconnecting from the same port must stay
  correct."** An active open never chooses its port: `ConnectionTable::place` walks the ephemeral range and skips
  a port whose flow is in the table (`connection_table.hpp:146`). A flow in TIME_WAIT is in the table, so the
  reconnect takes the next port and nothing more is needed. The same four-tuple comes back only from the peer's
  side, as a SYN to a listener, which is RFC 6191's case.
- **#21, "A FIN-WAIT-2 timer, so a half-closed connection whose peer never sends its FIN is freed."** `FinWait2`
  has no timer today (`Lifecycle::fin_acknowledged`). Linux has one only for a socket the application closed; a
  held socket stays in FIN_WAIT2 until keepalive, if it is on, gives it up. This design does the same.
- **The hardening design, "a SYN in TIME_WAIT is the one synchronized state where a SYN may open a new
  connection, and the keyed sequence numbers are what let it be accepted".** Half right. The new connection's
  timestamps continue the old one's because the offset is a keyed hash of the flow, which is what RFC 6191's test
  needs. Its initial sequence number is not the generator's: Linux sets it above the old connection's SND.NXT, and
  so does this design.
- **The hardening design, "its keepalive probe is an empty segment at SND.UNA - 1".** True of Linux, and it is the
  very segment `Transmitter::send_probe` writes for a zero window (`transmitter.hpp:1247`).
- **The scenario page, "`close` on an established connection sends a FIN even with unread data. The reset Linux
  sends in that case is a question for the lifecycle step".** Answered here: the reset is `release()`'s, and the
  runner's `close` becomes Linux's.
- **The roadmap's step 3 and the TCP page, "until step 6 adds an event for it".** The event is dropped; both
  sentences change.
- **Found while checking: a `Closed` connection that is not released keeps its four-tuple.** A SYN for it is
  reset until the owner calls `release()`, however long ago the connection ended. See "`Closed` leaves the flow
  table".

## What Linux does, checked

Read by an agent on 2026-12-02 from the source at 4405c18c95d2, every line cited below quoted in its report, and
the citations this design leans on most read again by hand. The files are in
`.superpowers/sdd/2026-12-02-life-cycle/reference/linux/`, each named by its kernel path with the slashes replaced,
beside the RFCs in `reference/rfc/` and the report, `reference/linux-report.md`. The plan reads the cited lines
again before it writes each part.

- **`close(2)`.** With received data unread, a RST and nothing else, in every state but CLOSE and LISTEN
  (`tcp.c:3168-3200`); a queued FIN and what is held out of order do not count as unread. Otherwise a FIN, after
  whatever is still unsent, and the socket is marked dead, an orphan, and goes on resending (`3233-3245`). A socket
  already in CLOSE sends nothing. The RST is RST|ACK at SND.NXT with no options (`tcp_output.c:3923-3933`).
- **`shutdown(SHUT_WR)`.** A FIN from ESTABLISHED and CLOSE_WAIT; the socket stays readable and is not an orphan
  (`tcp.c:3075-3097`). A held socket whose FIN was acknowledged stays in FIN_WAIT2 with no timer
  (`tcp_input.c:7414-7418`).
- **The moves.** The peer's FIN in FIN_WAIT2, and the ACK of our FIN in CLOSING, enter TIME_WAIT
  (`tcp_input.c:4997`, `7455`). The ACK of our FIN in LAST_ACK ends the connection with no TIME_WAIT (`7460-7465`).
- **TIME_WAIT is not a state of the socket.** A small object takes the four-tuple and the socket goes to CLOSE in
  the same call, also when the application still holds it (`tcp_minisocks.c:333-394`). It keeps RCV.NXT, SND.NXT,
  the window as it stood, the timestamp state and the limiter's stamp, and no SND.UNA. It lasts
  `TCP_TIMEWAIT_LEN`, 60 seconds, a constant and not a sysctl (`tcp.h:140`), where RFC 9293 says twice the maximum
  segment lifetime, four minutes. When none can be allocated the connection has no TIME_WAIT at all and nothing is
  sent.
- **An orphan in FIN_WAIT2** becomes such an object too, in a substate of that name, for
  `max(tcp_fin_timeout, 3.5 RTO)`, 60 seconds by default (`tcp.h:1940-1950`, `tcp_input.c:7447`). It expires in
  silence. In it a pure ACK is dropped and does not extend the wait; a bare FIN at RCV.NXT is acknowledged and
  starts the real TIME_WAIT; data, or data with a FIN, is answered with a RST and ends it; so does a SYN; any RST
  inside the window ends it, with no exact position and no challenge (`tcp_minisocks.c:131-184`).
- **Data for a socket the application closed.** In FIN_WAIT1 and FIN_WAIT2, a segment that occupies sequence
  space and whose last data byte lies beyond RCV.NXT, a FIN above RCV.NXT included, resets the connection; a pure
  ACK and the FIN at RCV.NXT do not (`tcp_input.c:7473-7505`, and `7424-7432` for the segment that acknowledges
  the FIN). The RST is built from the segment, `<SEQ=SEG.ACK><CTL=RST>` (`tcp_ipv4.c:758-764`).
- **A segment in TIME_WAIT** (`tcp_timewait_state_process`, `tcp_minisocks.c:118-289`). PAWS first, when the old
  connection used timestamps. Then, in this order: an empty segment exactly at RCV.NXT that passed PAWS restarts
  the wait and draws no answer; a RST exactly at RCV.NXT ends the wait, unless `tcp_rfc1337` is set, which it is
  not by default; a SYN without ACK that passed PAWS and whose sequence number is above RCV.NXT, or whose timestamp
  is strictly newer than the last one seen, opens a new connection when a listener exists, with the initial
  sequence number SND.NXT + 65535 + 2, and the wait is destroyed before the new handshake starts; any other RST is
  dropped in silence; every other segment is answered with `<SEQ=SND.NXT><ACK=RCV.NXT>`, through the limiter of
  500 ms when it occupies no sequence space or carries a SYN, so a FIN that comes again is answered every time,
  and restarts the wait when it carries an ACK or failed PAWS. The acknowledgement number is never read, and RFC
  5961's challenge is never sent. A SYN that qualifies with no listener is answered with that ACK too
  (`tcp_ipv4.c:2313-2348`).
- **An active open onto a four-tuple in TIME_WAIT** reuses it only under `tcp_tw_reuse`, whose default allows
  loopback alone (`tcp_ipv4.c:118-200`, `3470`); otherwise the port search moves on.
- **An orphan's resends** end sooner than a held socket's: the model time of 8 backed-off retries, 102.2 seconds
  from a 200 ms RTO, where a held socket has 15; and at once when the RTO has reached its maximum
  (`tcp_timer.c:150-164`, `271-297`). No RST is sent at that end. An orphan at the peer's closed window is not
  exempt as a held socket is: "we cannot allow such beasts to hang infinitely" (`tcp_timer.c:563-568`).
- **Keepalive** (`tcp_keepalive_timer`, `tcp_timer.c:780-867`). Off until the application sets it per socket; two
  hours idle, 75 seconds between probes, 9 probes (`tcp.h:178-180`). Idle is the time since something was last
  received: the smaller of the time since the last data segment and since the last ACK that `tcp_ack` accepted
  (`tcp.h:1931-1938`, `tcp_input.c:4421-4422`). One timer per socket, which at its expiry computes the idle time
  and re-arms for the remainder, so nothing is armed per segment. It never probes while anything is in flight or
  unsent, and re-arms a full idle period instead. The probe is `tcp_xmit_probe_skb`'s, an empty ACK at
  SND.UNA - 1, the zero-window probe's segment (`tcp_output.c:4610-4616`). Any accepted ACK zeroes the count. At
  an expiry with `keepalive_probes` probes unanswered a RST is sent and the socket gets ETIMEDOUT; with
  `TCP_USER_TIMEOUT` set the count is not used, and the socket is given up at the first expiry where the idle time
  has reached the user timeout and one probe has gone. It runs in every state but CLOSE, SYN_SENT and LISTEN, a
  held FIN_WAIT2 among them.

The RFCs' own words, where this design reads them: RFC 9293 3.6 (MUST-13, TIME-WAIT for 2 MSL) and 3.10.7.4;
RFC 1122 4.2.2.13 (the reset for a close with data pending, and the two rules for a SYN in TIME-WAIT) and 4.2.3.6
(keepalive: off by default, switchable per connection, an idle of two hours or more by default, no single probe
decides); RFC 6191 (the SYN's timestamp against the last one seen); RFC 1337 (ignore a RST in TIME-WAIT).

## Approaches

**Who holds a connection through TIME_WAIT** was the first question, and the author's answer decides the rest.

1. *The stack takes it back*, Linux's orphan. `Closed` is raised as today, when both FINs are done, and
   `release()` after `close()` leaves the connection to the stack. The cost is a slot that stays taken for up to a
   minute after the application let go.
2. *The application holds it.* `Closed` comes only after the wait and an earlier `release()` resets as today.
   Ownership stays as it is, but a task that awaits `close()` waits a minute, and a program that releases early
   undoes TIME_WAIT.

The author chose the first.

**How it is built** had two candidates.

- **A. In the grain of the four parts.** The `Lifecycle` owns the new state, the mark of a released connection and
  one more wheel timer in the block; the `Receiver` gets a case for `TimeWait` in its dispatch by state and one
  check for data on a released connection; the `Transmitter` sends the keepalive probe with the code that probes a
  zero window; a small per-connection part holds keepalive's stamp and count. The `Receiver` and the `Lifecycle`
  grow, and every block carries a third timer node.
- **B. A fifth part for a connection nobody serves**, as Linux keeps `tcp_minisocks.c` apart from `tcp_input.c`.
  The receive path would hold no case for TIME_WAIT or for a released connection. But a released connection in
  `FinWait1` still needs the whole receive and ACK path for its resends and the peer's FIN, so only TIME_WAIT's few
  dozen lines would move, and keepalive belongs to live connections. The hardening turned down a fifth part for
  work of the same size.

The author chose A. Three more were considered and dropped:

- *New kinds on the send timer instead of a third timer.* The send timer is free in `TimeWait` and `FinWait2`, but
  keepalive's timer must stay armed across sends to keep off the tick path, so it needs a node of its own anyway,
  and that would be two mechanisms where one does.
- *One list per shard with a single timer for every wait.* It saves a timer node at the cold end of each block
  and costs a list kept in order of deadline, which is the wheel's job.
- *A small table for TIME_WAIT*, set aside when the author agreed to the ordinary slot.

## Constraints

- Nothing in `tcp` reads a clock. Time is the stamp of the last `process`, `flush` or `connect`.
- `tcp` links neither `execution` nor `log`. Every new path is `noexcept` and allocates nothing after
  construction but packets; construction may throw `std::invalid_argument` for a bad configuration.
- The dependency between the four parts does not change: the `Receiver` calls the other three, the `Lifecycle`
  and the `AckProcessor` call the `Transmitter` and not each other, and the `Transmitter` calls none.
- Each commit builds and passes on the presets the delivery section names, and the scenario scripts pass under
  both congestion policies, both neighbour policies and both checksum modes.
- Every place where the brick does something other than the RFC's text or Linux is written into the TCP page's
  note "Where the brick departs from the RFCs and from Linux" in the same change, with a comment at the code.
- The layout of `TcpConfig`, `TcpCounters` and `ControlBlock` changes, so the `gcc-debug` run is taken from a
  clean build (the trap in `AGENTS.md`).

## Ownership: what `release()` means

`release()` stays the owner's last call: the handle is invalid after it, and no event for that connection is
raised or delivered again. What it does to the connection now depends on where the close stands.

| State at `release()` | Unread bytes | What happens |
|---|---|---|
| `Closed` | any | The slot is freed, as today. |
| `TimeWait` | any | The stack takes the connection; the wait runs on and frees the slot. No RST. |
| `FinWait1`, `FinWait2`, `Closing`, `LastAck` | none | The stack takes the connection and finishes the close. No RST. |
| `FinWait1`, `FinWait2`, `Closing`, `LastAck` | some | A RST, as `abort` sends it, and the slot is freed. |
| `Established`, `CloseWait` | any | As today: a RST and the slot is freed. |
| `SynSent` | | As today: no RST, the slot is freed. |

Unread is `unread().size() > 0`: in-order payload the application did not `consume`. What is held above a gap and
the peer's FIN do not count, as in Linux. In `TimeWait` and `Closed` the protocol is over and unread bytes reset
nothing; Linux's socket is in CLOSE by then.

So the rule a program follows: `close()` when it has nothing more to send, read what it wants, `release()` when it
wants nothing more. If it releases with bytes still unread, or without having called `close()`, the peer gets a RST,
which is the truth: something was thrown away.

`close()` is unchanged: it acts in `Established` and `CloseWait` and does nothing elsewhere, `TimeWait` included.
`abort()` is unchanged, except that in `TimeWait` it does nothing, since nothing of the connection is left to take
back.

## A released connection

A connection the stack took at `release()` before its close was complete. It is the same block in the same slot,
with `owned` false again, and it goes on as a full connection: its FIN and whatever data is unacknowledged are
resent by RACK, the tail probe and the RTO, a FIN that waits behind the peer's window leaves when the window
opens, zero-window probes go, and every segment meets the first checks of a synchronized connection, RFC 5961's
among them.

At `release()`: its pending events are cleared and it leaves the event list; an open preparation is dropped; the
packets it holds, in order (none, by the rule above) and above a gap, go back to the pool, and its SACK blocks with
them; keepalive stops.

After it, the connection raises no event, takes no payload, and ends in one of these ways, each counted, each
freeing the slot:

1. **The close completes.** In `LastAck` the ACK of our FIN frees the slot. In `FinWait2` the peer's FIN, and in
   `Closing` the ACK of our FIN, start TIME_WAIT, which frees it at its expiry.
2. **Data arrives.** A segment that passed the first checks and carries payload beyond RCV.NXT, or a FIN above
   RCV.NXT, is answered with `<SEQ=SEG.ACK><CTL=RST>`, RFC 793's reset built from the segment, and the slot is
   freed. A pure ACK and the FIN at RCV.NXT are not data. This is RFC 1122 4.2.2.13's second half, and Linux's
   `TCPAbortOnData`.
3. **The peer never sends its FIN.** In `FinWait2` the FIN-WAIT-2 timer runs from the later of the release and
   the ACK of our FIN, for `max(fin_wait2_timeout, 3.5 RTO)`, 60 seconds by default. A pure ACK does not extend
   it. Its expiry frees the slot and sends nothing; a FIN that comes later finds no connection and is reset.
4. **The peer stops answering.** The resends of a released connection are capped by the smaller of
   `released_retries`, 8 by default, and `data_retries`, 15, which alone caps an owned one. The cap is held
   against the count `data_retries` is held against today, `retransmit_count`, the expiries since the last ACK of
   new data. At the peer's closed window every expiry counts towards it, answered or not, where an owned
   connection that the peer still answers is kept. The user timeout applies as before. At the cap the slot is
   freed and nothing is sent.
5. **The peer resets it**, at one of the exact positions.

A released connection is never `Established` or `CloseWait`: `release()` in those states aborts.

### How long a released connection can last

Found by the review of this document, which read the first draft's promise of a bound "whatever the peer does"
against the rules above. The bound is Linux's, and it is this:

- **A peer that falls silent** frees the slot within a time the configuration fixes: the cap on resends, then
  nothing; or the FIN-WAIT-2 timer; or `time_wait`.
- **A peer that keeps acknowledging new data** clears the count of expiries each time, as it does for an owned
  connection. It can stretch the close only for as long as the data queued before the release lasts: nothing is
  queued after it, so at most `send_segments` segments and the FIN.
- **A peer at a closed window** stretches nothing: every expiry counts.
- **In `FinWait2`** nothing the peer sends but its FIN changes the timer.
- **In `TimeWait`** the wait is restarted by the segments "TIME_WAIT" lists, without limit, as in Linux, whose
  rule reads neither the sequence nor the acknowledgement number there. A peer, or anyone who can send to the
  four-tuple, can so keep a released slot waiting. What bounds the harm is the take at a full table: such a slot
  is the first to go when a new connection needs one, and `connect` passes over its port. No cap on restarts is
  built.

So a leak, for a test and for the soak run of PR 4, is a released connection still in the table after these bounds
with a peer that sent nothing to stretch them.

## TIME_WAIT

**The state.** `State` gains `TimeWait`. A connection enters it when the close that this side began is complete:
in `FinWait2` when the peer's FIN arrived in order, and in `Closing` when our FIN is acknowledged. A FIN that also
acknowledges ours in `FinWait1` passes through `FinWait2` on the same segment. `LastAck` does not enter it: the
side that closed second ends at `Closed`, as RFC 9293 has it.

The moment is the one `Closed` has today: once the ACK of the peer's FIN has left (`finish_pending` and
`Lifecycle::maybe_finish`). At that moment, for a connection that is still owned, `Closed` is raised, once, and
`connections_closed` counts it; the state reads `TimeWait`; the send timer and the delayed ACK's timer are
unarmed, the retransmission queue is empty and nothing is held above a gap; the in-order packets stay readable
until `release()`. The wait's timer is armed for `time_wait`, 60 seconds by default.

What the wait keeps is what the block already holds: the four-tuple and its entry in the flow table, SND.NXT,
RCV.NXT, the edge as last offered, the timestamp state and the limiter's stamp.

**A segment in `TimeWait`** is handled by a case of its own in the `Receiver`'s dispatch, which follows Linux's
`tcp_timewait_state_process` step by step and none of the first checks of a synchronized connection:

0. PAWS, when the connection uses timestamps; the result is remembered, not acted on yet.
1. A segment that passed PAWS, at exactly RCV.NXT, that is empty or a RST. A RST ends the wait. Anything else
   restarts the wait, moves TS.Recent, and draws no answer.
2. A SYN with neither RST nor ACK that passed PAWS, whose sequence number is above RCV.NXT or, on a connection
   that uses timestamps, whose timestamp is strictly newer than TS.Recent, when a listener is open on the local
   port. The wait ends, and the SYN is then taken as any SYN to that listener is, with one difference: the new
   connection's initial sequence number is the old SND.NXT + 65535 + 2, or one when that is zero. Its timestamp
   offset is the flow's, from the keyed hash, so its timestamps go on from the old connection's. Should the
   passive open then refuse the SYN, for the table, the route or the peer's MSS, the wait is over all the same.
3. Any other RST is dropped in silence.
4. Every other segment, a FIN that comes again, data, an ACK out of place, a SYN that did not qualify or found
   no listener: it restarts the wait when it carries an ACK or failed PAWS, and it is answered with
   `<SEQ=SND.NXT><ACK=RCV.NXT><CTL=ACK>`, the edge and the timestamps as any pure ACK states them. The answer
   goes through the limiter when the segment occupies no sequence space or carries a SYN, as every such answer
   does since the hardening; a FIN that comes again occupies sequence space and is answered every time.

The acknowledgement number is not read and no challenge ACK is sent. Every segment that arrives in `TimeWait`
moves one drop counter of its own, but the SYN that step 2 accepts.

**The end of the wait**, by the timer, by step 1's RST or by step 2's SYN: a released connection's slot is freed;
an owned connection becomes `Closed` and leaves the flow table, with no second event, and its slot stays the
owner's until `release()`.

**At a full table.** When `connect` or a passive open finds no free slot, it takes the slot of the released
connection that has been in `TimeWait` longest, if there is one, and counts it. A connection the application
still owns is never taken. With none to take, the open fails as today.

**`connect`** needs no change: a four-tuple in `TimeWait` is in the flow table and `place` moves on to the next
port. With every port of the range in use or waiting it answers `NoPort`.

## `Closed` leaves the flow table

A change to an existing rule, this design's call. Today a connection that reached `Closed` keeps its entry in the
flow table until `release()`, and every segment for its four-tuple is reset in the meantime, a SYN to an open
listener included. With TIME_WAIT that rule would stretch the wait for as long as the application held the
handle, and a SYN accepted under RFC 6191 would have nowhere to go while it did.

So a connection leaves the flow table when it becomes `Closed`, by every path: the end of the wait, the ACK in
`LastAck`, a reset, a timeout, `abort`. The slot, its unread bytes and its accessors stay the owner's until
`release()`, which now only frees it. A segment for the four-tuple is treated as one for no connection: the same
RST as today, counted in `dropped_no_connection`, and a SYN to a listener opens a new connection in a slot of its
own. `dropped_closed` goes, since nothing can count there. `table_size()` falls at `Closed` instead of at
`release()`.

## Keepalive

**Configuration.** Three fields of `TcpConfig`, for every connection of the stack: `keepalive_idle`, zero by
default, which is off; `keepalive_interval`, 75 seconds; `keepalive_probes`, 9.

**Where it runs.** On a connection the application owns, from `Established` until `TimeWait`, `Closed` or
`release()`. In the states where our FIN is unacknowledged the retransmission queue is never empty, so in effect
it probes in `Established`, `CloseWait` and `FinWait2`; the last is what ends a half-closed connection whose peer
vanished.

**The stamp.** Each connection keeps the stamp of the last segment that passed the ACK's checks, step 5 of
`Receiver::receive_synchronized`, set first when the handshake completes. That is Linux's pair of stamps in one,
since every segment on a synchronized connection carries an ACK.

**The timer**, armed once at `Established` for `keepalive_idle` and after that only by its own expiry. At an
expiry, in Linux's order:

1. The retransmission queue holds anything, sent or still waiting to leave, a FIN held behind the peer's closed
   window or for ARP included: arm for `keepalive_idle` again and return. That is Linux's "in flight or unsent",
   not the brick's `in_flight`, which a waiting entry is not; the retransmission timer or the zero-window probes
   are at work, and they end such a connection, with no RST.
2. Less than `keepalive_idle` has passed since the stamp: arm for the remainder and return.
3. The stamp is later than the last probe: the count of unanswered probes is zero.
4. Give up when `user_timeout` is zero and the count has reached `keepalive_probes`, or when `user_timeout` is
   set, the idle time has reached it and one probe has gone: a RST as `abort` sends it, `TimedOut`, counted.
5. Otherwise send the probe, an empty ACK at SND.UNA - 1 from the code that writes the zero-window probe, count
   it, and arm for `keepalive_interval`. A probe the device refused is not counted and is tried again sooner.

A connection at the peer's closed window with nothing in flight is being probed for the window already. The two do
not interfere: the answers to those probes move the stamp, and a peer that answers none is given up by the
zero-window rule.

## Where this departs

From an RFC's text, each following Linux:

- **TIME_WAIT lasts 60 seconds** by default, where RFC 9293 says 2 MSL, four minutes (MUST-13).
- **A RST exactly at RCV.NXT ends the wait**, where RFC 1337 recommends ignoring every RST in TIME-WAIT.
- **A RST anywhere else in the window is dropped in silence**, and no acknowledgement number is checked in
  `TimeWait`, where RFC 9293 3.10.7.4 applies RFC 5961's challenge there too.
- **A SYN that does not qualify is answered with an ACK**, where RFC 6191 says to drop it in silence; and a
  connection that did not use timestamps gets the sequence test alone.
- **The wait is restarted by more than a FIN that comes again**: by an empty segment at RCV.NXT, and by any other
  segment that carries an ACK or fails PAWS.
- **The new connection's initial sequence number is SND.NXT + 65535 + 2**, not the generator's; RFC 1122 asks
  only that it be larger than any the old connection used.

From an RFC's text, by this design:

- **Keepalive is switched per stack, not per connection** (RFC 1122 4.2.3.6: "the application MUST be able to
  turn them on or off for each TCP connection"). The author approved per stack before this sentence was read;
  it is listed under "Decisions" for the author to confirm.
- **`keepalive_idle` has no default of two hours** (the same section): the field is the switch, and a deployment
  that turns keepalive on names its idle time.

Where Aloe does not do what Linux does:

- **`TimeWait` is a state of the connection's own slot**, and an owner sees it through `state()`. Linux's socket
  reads CLOSE at once and a separate object waits.
- **`release()` without `close()` resets.** Linux's `close(2)` on an established socket with nothing unread sends
  a FIN. Aloe's two calls, `close()` then `release()`, are that; `release()` alone is the abort it has always
  been.
- **A released connection in `FinWait2` keeps the first checks of a synchronized connection.** Linux's object in
  its FIN_WAIT2 substate ends on any RST inside the window and answers a SYN with a RST; here a RST resets only
  at an exact position and a SYN is challenged, as on every other connection.
- **A released connection's cap is a count of expiries**, `released_retries`, where Linux compares the time since
  the first transmission with a model of 8 retries and gives up at once when the RTO is at its maximum.
- **At a full table the oldest released connection in `TimeWait` gives way.** Linux instead gives a closing
  connection no TIME_WAIT once `tcp_max_tw_buckets` are in use.

## Configuration, counters and what the application sees

`TcpConfig`, validated in `validate`:

| Field | Default | Meaning | Refused when |
|---|---|---|---|
| `time_wait` | 60 s | How long a connection stays in `TimeWait`. | not positive, below the wheel's resolution, or above a quarter of `core::Duration` |
| `fin_wait2_timeout` | 60 s | The least a released connection waits in `FinWait2` for the peer's FIN. | the same |
| `released_retries` | 8 | Expiries of the retransmission timer or the probe timer before a released connection is given up; the smaller of it and `data_retries` applies. | zero |
| `keepalive_idle` | zero | Silence before the first probe; zero is off. | negative, positive and below the wheel's resolution, or above a quarter of `core::Duration` |
| `keepalive_interval` | 75 s | Between probes. | not positive, below the wheel's resolution, or above a quarter of `core::Duration` |
| `keepalive_probes` | 9 | Unanswered probes before the connection is given up. | zero |

Counters. The names are the builder's to settle; what each counts is fixed here, and each dropped segment still
moves exactly one drop counter.

- Connections that entered `TimeWait`; waits ended by a SYN that opened a new connection, by a RST, and by a new
  open at a full table.
- Segments that arrived in `TimeWait` and were not such a SYN.
- Connections released before their close was complete; of those, the ones ended by data that arrived, by the
  FIN-WAIT-2 timer, and by the cap on resends.
- RSTs sent by `release()` for unread data.
- Keepalive probes sent; connections keepalive gave up.
- `connections_closed` counts a close completed by either side, owned or released. `dropped_closed` goes.

Scenario option lines: `--tcp_time_wait_ms`, `--tcp_fin_wait2_timeout_ms`, `--tcp_released_retries`,
`--tcp_keepalive_idle_ms`, `--tcp_keepalive_interval_ms` and `--tcp_keepalive_probes`.

What the application sees:

- `release()` after `close()` no longer resets, and a slot is not free the moment it is released.
- `state()` can read `TimeWait` after `Closed` was raised. Code that tests `state() == State::Closed` to learn
  that a close completed reads the event instead, or accepts both.
- A `Closed` connection no longer answers for its four-tuple.
- `TimedOut` gains a cause, keepalive. No event is added, and an open refused for the peer's MSS keeps `Reset`.
  The comments on `stream::Event` are brought up to date: `TimedOut` is no longer "a control retransmit ran out of
  tries" alone, and `Reset` covers the refused open.

## Parts, and where the state lives

- `tcp::detail::Lifecycle`: the state `TimeWait` and every move into and out of it; `release()` by the table
  above; the released connection's ends; the third timer and what its expiry does in each of its three uses; the
  list of released connections in `TimeWait`, in the order they entered, and the take at a full table; a
  connection out of the flow table at `Closed`. `discard_unowned`, which frees a passive open nobody took, becomes
  the one place a connection without an owner ends, half-open or released.
- `tcp::detail::Receiver`: the case for `TimeWait` in the dispatch by state, in place of the case for `Closed`;
  the reset of a released connection that data arrives for; the stamp for keepalive at the ACK step. It still owns
  no state.
- `tcp::detail::Transmitter`: the cap a released connection's expiries are held to, in the retransmission
  timeout and the probe timeout; the keepalive probe beside `send_probe`, counted apart. The wait's ACK is a pure
  ACK it already writes.
- `ControlBlock`: a third `TimerNode` at the cold end, with what it is armed for; the link of the list above; a
  small part for keepalive, the stamp and the count of probes, beside `ZeroWindowProbe`. `owned` is what marks a
  released connection, false again after `release()`. `indexed` no longer says that a slot is taken, since a
  `Closed` connection is out of the table and still held; how a slot says so is the builder's.
- `tcp::detail::IsnGenerator`: the initial sequence number a SYN in `TimeWait` is given, beside `force`, which
  stays for tests.
- `tcp::Stack`: a third trampoline for the third timer.
- `TcpConfig`, `TcpCounters`, `State`: as above. `stream`: comments only; `IsStream` does not change.

The dependency directions do not change and no part is added.

## The tick path

What an in-order data segment on an established connection does more than today: with keepalive on, one store of
the stack's stamp into the block, at the ACK step, into memory that step already touches. With keepalive off, at
most one comparison that is false on that path; whether the store is made unconditionally instead is the builder's,
by the benchmark. The dispatch by state has as many cases as today, `TimeWait` in the place of `Closed`.

What must not land there: the test for a released connection. A released connection is never `Established`, so
the reset for data sits behind a test of the state that an established connection already makes, or one that is
false for it. And a released connection must raise no event without `Lifecycle::raise` paying for it on every
`Readable` and `Acked`; how is the builder's, and if a comparison is the answer it is one, false on that path, and
measured.

An in-order ACK and a send do nothing more. No wheel timer is armed or cancelled for keepalive but at
`Established` and at its own expiry.

The benchmark is rerun as every step reruns it: the 64-byte tick at level 0, cross-core, three alternating runs
per side on hugepages, the branch against `main` at the branch point, recorded on
`docs/benchmarks/tick-to-trade.md` whether or not anything moved. The machine this design was written on has no
hugepages reserved; the rerun needs them reserved by the author.

## The runtime

No sender is added: keepalive is configuration, and nothing here is awaited that could not be before.

- `Stream`'s destructor still calls `Streams::release`, which calls the brick's. The code does not change and its
  meaning does: a task that awaited `close()` and returned leaves a connection in `TimeWait`, and a task that
  called the brick's `close()` and returned without waiting leaves a released connection that the stack finishes.
  A task that returns without closing resets, as today.
- `close()` and `closed()` complete at `Closed`, which is now raised on entering `TimeWait`. `ClosedPolicy::begin`
  reads `state() == State::Closed` to find a terminal event that is raised and not yet drained
  (`stream_policies.hpp:148`); it must take `TimeWait` the same way. Every other test of `State::Closed` in the
  runtime is checked likewise.
- `cancel` aborts, as today. The runtime's slot for an index is clean after `release`; the brick hands that index
  out again only once its own slot is free, so a released connection and a new one never share it.

## Fixtures and the scenario runner

- The runner's `close(fd)` becomes Linux's `close(2)`: with bytes unread, `release()` alone, which resets;
  otherwise `close()` and then `release()`. The descriptor's number is free at once, which removes one of the
  page's limits. `shutdown(fd, SHUT_WR)` stays the brick's `close()`. The runner still releases a connection at
  its first terminal event.
- The six option lines above.
- The capture records a connection's state for as long as its slot is taken, released or not, so that a script's
  lines after `close(fd)` still show `FinWait1`, `TimeWait` and the freed slot.
- A script of the SYN in `TimeWait` needs the second connection's numbers relative to an initial sequence number
  that is 65537 above the first's SND.NXT. If the runner's relative numbering cannot say that, the case is a
  brick test alone.
- `frames::TcpPeer` already builds every segment these tests inject.

## Testing

Brick tests, on the fabric, one behaviour each:

- `release()`: in each of `FinWait1`, `FinWait2`, `Closing` and `LastAck` with nothing unread no RST leaves and
  the slot is still taken; with a byte unread a RST leaves and the slot is free; in `Established`, `CloseWait` and
  `SynSent` as today; in `TimeWait` no RST with or without unread bytes; in `Closed` the slot is free; twice is
  rejected as today.
- A released connection: its FIN is resent at the RTO and the close completes when the peer answers; no event is
  raised after the release, and one that was pending is gone; the packets it held are back in the pool; payload
  at RCV.NXT, payload with a FIN, and a bare FIN above RCV.NXT each draw `<SEQ=SEG.ACK><CTL=RST>` and free the
  slot; a pure ACK and the FIN at RCV.NXT do not; `released_retries` expiries free it with nothing sent, and
  expiries at a closed window that the peer answers count too; an ACK of new data clears the count, and the
  connection still ends once what was queued is acknowledged or the peer falls silent; with `data_retries` below
  `released_retries` the smaller applies; the user timeout frees it; a RST at RCV.NXT frees it and one beside it
  is challenged.
- The FIN-WAIT-2 timer: a released connection in `FinWait2` is freed after `fin_wait2_timeout` with nothing sent;
  released in `FinWait1`, the time runs from the ACK of its FIN; a pure ACK does not extend it; with a long RTO
  the wait is 3.5 times the RTO; an owned connection in `FinWait2` is still there after an hour.
- Entering `TimeWait`: from `FinWait2` on the peer's FIN, from `Closing` on the ACK, from `FinWait1` on a FIN that
  acknowledges ours; not from `LastAck`; `Closed` is raised once, when the ACK of the FIN has left, also when the
  device refused it first; unread bytes stay readable; `close()` and `abort()` do nothing in it.
- In `TimeWait`: a FIN again is acknowledged every time and restarts the wait; an empty segment at RCV.NXT
  restarts it and draws nothing; data draws the ACK; an empty segment out of place draws one ACK per interval of
  the limiter; a RST at RCV.NXT ends the wait and one anywhere else does nothing and draws nothing; a segment that
  fails PAWS draws the ACK and restarts the wait, and a RST that fails it does nothing.
- A SYN in `TimeWait`: with a newer timestamp, and with a sequence number above RCV.NXT, it opens a new connection
  whose initial sequence number is the old SND.NXT + 65537 and whose timestamps go on from the old ones; with
  neither it draws the ACK and the wait goes on, not restarted; with an ACK bit it is not a new open; with no
  listener it draws the ACK; on a connection without timestamps the sequence test alone decides. The old
  connection, released, is freed; owned, it reads `Closed`, keeps its unread bytes and is freed by `release()`.
- The end of the wait: after `time_wait` a released connection's slot is free and an owned one reads `Closed`
  with no second event.
- A full table: `connect` and a SYN to a listener each take the released connection longest in `TimeWait`; an
  owned one is never taken; with none the open fails as today; a released connection whose wait a peer keeps
  restarting is taken like any other.
- `connect` during the wait takes the next port, and with a range of one port answers `NoPort` until the wait is
  over.
- `Closed` out of the table: after a reset, a timeout, an abort and a close completed in `LastAck`, a segment for
  the four-tuple is reset as for no connection and counted there; a SYN to a listener opens a new connection in
  another slot while the old one's bytes are still readable.
- Keepalive: off, no probe in a day of silence; on, the first probe `keepalive_idle` after the last segment
  heard, empty, at SND.UNA - 1, then one each `keepalive_interval`; a segment heard between two probes puts the
  next one a full idle period after it and zeroes the count; `keepalive_probes` unanswered end the connection
  with a RST and `TimedOut` one interval after the last; nothing is probed while data is in flight; it probes in
  `CloseWait` and in an owned `FinWait2`, and not on a released connection, in `TimeWait` or before `Established`;
  with `user_timeout` set the connection ends by Linux's rule; a refused probe is not counted.
- The configuration's bounds, each field.

The runtime, in its own suite: `close()` completes when the close does; a handle destroyed after it leaves the
slot waiting and the slot is free a minute later; a task that returns after the brick's `close()` leaves a
connection that completes without a RST; `closed()` started while `Closed` is pending in `TimeWait` completes.

Two stacks on the fabric: a close between two Aloe stacks ends with the first closer in `TimeWait` and both sides
`Closed` raised; with the last ACK dropped by scripted impairment, the FIN comes again, is acknowledged, and
neither side sees a reset, which is the case TIME_WAIT exists for.

Scenario scripts, one per rule a peer can see, in `close/` and a new area `keepalive/`: the close this side
begins, with a FIN again acknowledged again; `close(fd)` with the FIN resent and no RST; `close(fd)` with unread
data reset; data after `close(fd)` reset; the FIN-WAIT-2 timer and the late FIN reset; a RST that ends the wait;
the SYN in the wait, if the runner can say it; a probe after the idle time, the answer that resets the count, and
the probes that end the connection.

Existing tests and scripts that assert what changes are derived again, not patched to pass: every assertion that
a slot is free, or `table_size()` lower, right after a close this side began; every assertion on `dropped_closed`
(`test_tcp_close.cpp`, `test_runner.cpp`, the benchmark's sanity list and its configuration test); every
`state() == State::Closed` after a close this side began, the tap suite's among them; the comments and the quiet
five seconds of `close/local-close-then-remote-fin.pkt`; a script that numbers a descriptor around one still
closing. The plan lists them from a run of the suite with the change in.

The tap suite: its checks of a clean close are brought up to date, and one case is added, keepalive answered by
the kernel with `keepalive_idle` at one second. Neither can be run here; they are owed to a machine with root,
with the earlier ones.

## Documentation

- `docs/architecture/tcp.md`: `State` with `TimeWait` and the handle's `release()` in the key types; the
  configuration and counter tables; the design notes "Ownership is logical state" and "The terminal ACK goes
  before `Closed`", and a note of its own for the released connection and for TIME_WAIT; the counters' sentence
  about an event of step 6; "What is still left out" without TIME_WAIT; the departures note.
- `docs/architecture/stream.md`: what `close`, `abort` and `release` mean, and the events' causes.
  `docs/architecture/runtime.md`: what a handle's destructor now leaves behind.
- `docs/architecture/scenario.md`: `close(fd)`, the limits it removes, the option lines and the new scripts'
  rows.
- `docs/design/`: the close trace follows the script through `TimeWait`, and
  `scripts/check-design-traces.py --build build/debug` passes.
- `docs/roadmap.md`: step 6 says the life cycle has landed and that no event comes, and step 3's sentence about
  the counters loses "until step 6". `README.md`: the status lines.
- `docs/benchmarks/tick-to-trade.md`: the rerun.
- `AGENTS.md`: the layout row's description of `tcp`, three wheel timers and the new part among them, and
  whatever trap the build finds; one is known already, that a test which closes first and then counts slots steps
  the clock past `time_wait`.

No public page links into `docs/superpowers/`.

## Delivery

Branch `tcp/life-cycle` off `main`. One pull request, titled
`[TCP][STREAM][RUNTIME][FIXTURES] Life cycle: TIME_WAIT, release during a close, the FIN-WAIT-2 timer and
keepalive`, the second of four under #21, with a comment on #21 that says what landed and what is owed. This
document and the plan are force-added on the branch, as for every step.

The order, each a commit or a few, each green before the next:

1. `Closed` leaves the flow table.
2. `release()` during a close: the released connection, its silence, its reset for unread and for arriving data,
   its cap on resends; the runner's `close(fd)`.
3. The third timer, and the FIN-WAIT-2 timer on it.
4. TIME_WAIT: the state, the moves into it, the segment rules, its end, the take at a full table.
5. The SYN in TIME_WAIT.
6. Keepalive.
7. The runtime and the examples.
8. The scripts, the two-stack tests, the tap suite's changes.
9. The documentation, the design page's trace, the benchmark's rerun, the gates and the pull request.

Presets, as the author set them for step 5: `debug` with the covering suites on each commit; `debug`, `asan` and
`tsan` at each task's last commit; `gcc-debug`, from a clean build, once at the end; the format and include checks
with every commit. Owed to a machine with root: the tap suite. Owed to hugepages: the benchmark's rerun.

## Consequences for later steps

- **PR 3** meets released connections and connections in `TimeWait`: an ICMP error for one ends nothing the
  application can hear of, and Linux shortens an orphan's retries once a soft error is recorded
  (`tcp_orphan_retries`), which that design decides on. A shrunken MSS splits a released connection's kept
  segments like any other's.
- **PR 4**'s soak run should open and close connections for longer than `time_wait` at a rate that fills the
  table, since a leaked slot or a wrong take shows only there. Its owed tap runs now include this step's. Its
  documentation pass corrects the roadmap, the README and #21, which still promise an API freeze where the author
  decided on a release and a branch with no promise.
- **TLS** inherits the meaning of `release()` after `close()`: a `tls::Stream` that sent its close_notify and is
  released leaves the TCP close to the stack.
- **After phase 2**, a server whose closes fill the table gets the small table for TIME_WAIT that this design set
  aside, and SYN cookies meet the SYN in TIME_WAIT, which Linux admits past its SYN queue's limits.
- **#14**, the question of the intrusive connection list, has one more user.

## Decisions made in the brainstorm

The author's:

- The three pull requests that remain are taken in order, one design each, the life cycle first.
- The stack takes a connection back at `release()` after `close()`. `Closed` is raised as today, when both FINs
  are done. `release()` without `close()`, or with unread data, resets. A slot that stays taken for up to a minute
  is accepted.
- No event for a connection that leaves the fast path: "who serves it waits for the lost segment".
- Approach A, in the four parts.
- Approved as this design proposed them: `TimeWait` as a state in the ordinary slot, 60 seconds as a setting, held
  only by the side that closed first; a SYN that may open anew and a RST at the exact position that ends it; the
  FIN-WAIT-2 timer for a released connection only; a released connection that raises no events and is reset when
  data arrives; at a full table the oldest `TimeWait` slot taken; `connect` skipping a port in the wait; the
  runner's `close(fd)`; keepalive per stack by three settings, off by default, ending in a RST and `TimedOut`,
  with the stamp and the lazy timer; no new event, and `Reset` kept for the open refused for the peer's MSS.

This design's, listed for the author to overrule:

- `Closed` leaves the flow table, and `dropped_closed` goes.
- Keepalive stays per stack although RFC 1122 asks for a switch per connection, which was read after the author
  approved per stack. A `Connection` call that turns it off or on for one connection would be a small addition.
- In `TimeWait` the segment rules are Linux's function as it stands: no challenge ACK, no check of the
  acknowledgement number, and a RST anywhere but RCV.NXT ignored.
- A released connection in `FinWait2` keeps RFC 5961's checks, where Linux's are looser.
- `released_retries` is 8 and a count, cleared as `data_retries`' count is; at a closed window every expiry
  counts; the smaller of the two caps applies, and neither is refused for the other, so that a configuration which
  lowers `data_retries` alone, as a dozen existing tests and scripts do, stays valid.
- A released connection's bound is Linux's, as "How long a released connection can last" states it: nothing caps
  the restarts of TIME_WAIT but the take at a full table. A hard cap would need a deadline of its own in the
  block; say so if it is wanted.
- Keepalive holds back while the retransmission queue holds anything, sent or waiting, which is Linux's test.
- The FIN-WAIT-2 wait has Linux's floor of 3.5 times the RTO.
- An owner sees `TimeWait` through `state()`; `abort()` and `close()` do nothing in it, and `release()` in it
  never resets.
- A SYN accepted while the owner still holds the old connection turns the old one `Closed`.
- With `user_timeout` set, keepalive gives up by Linux's rule and not by its count.
- Only a released connection in `TimeWait` gives way at a full table, and nothing else limits released
  connections.
- The runner keeps releasing at a terminal event; only `close(fd)` changes.
- Tests: brick tests, runtime tests, two-stack tests and scripts; the tap suite updated and one case added,
  unrun here.

The build's, each a ruling made while the plan ran, listed for the author to overrule. Where one of them and the
text above disagree, the ruling is what was built:

- **The reset for arriving data applies only before the peer's FIN**, in `FinWait1` and `FinWait2`. "A released
  connection", end 2, says it of every released connection; Linux's `TCPAbortOnData` is stated for those two states,
  and in `Closing` and `LastAck` data past the peer's FIN is dropped and acknowledged as on an owned connection.
- **The peer's FIN ends the FIN-WAIT-2 wait.** The timer is cancelled when the FIN arrives and is not armed for a
  connection released after it, so a connection whose own ACK the device still refuses is not ended as a FIN-WAIT-2
  timeout. Such a connection waits for the flush that sends the ACK, as an owned one does.
- **The wait starts with no limiter stamp.** "TIME_WAIT" says the wait keeps the limiter's stamp; that misread
  Linux, whose `tcp_time_wait` zeroes it (`tw_last_oow_ack_time = 0`). The stamp is cleared on entering `TimeWait`.
- **Linux's RST carries the timestamps.** "What Linux does, checked" says the RST of `close(2)` has no options, from
  a stale comment in `tcp_send_active_reset`; it goes through `tcp_transmit_skb`, whose `tcp_established_options`
  adds the timestamp option. Nothing was built from the wrong sentence; three script headers that repeated it were
  corrected.
- **Five departures the list above misses**, each commented at the code and on the TCP page: a released connection
  drops what it held above a gap and its SACK blocks, where Linux's orphan keeps its out-of-order queue; in
  `TimeWait` a RST is held to PAWS unless TS.Recent is 60 seconds old, as `tcp_paws_reject` does, where RFC 7323 5.2
  exempts every RST; a SYN in the wait that would open and finds no listener is answered through the limiter, where
  Linux answers each; a keepalive probe the pool could not supply is not counted, where Linux counts it; and the
  FIN-WAIT-2 wait is one timer, where Linux above 60 seconds splits it between its keepalive timer and a timewait
  sock.
- **Keepalive's small print.** The count of unanswered probes stops at 255, where Linux's wraps;
  `keepalive_interval` of zero is refused also with keepalive off; a connection keepalive gives up under a user
  timeout counts in `connections_keepalive_timed_out` and not in `connections_user_timed_out`.
- **Existing checks of a free slot read `slots_in_use()`.** Once a `Closed` connection left the flow table,
  `table_size() == 0` after a `release()` showed nothing; about twenty assertions were switched.
- **3.5 times the RTO is `rto * 3 + rto / 2`**, the same value without an overflow at a large `rto_max`.
- **The runner's `accept` cannot follow a `close(fd)` that sends a FIN** on the same four-tuple, which the closing
  connection still holds; the runner's test takes the freed number with `socket` instead.
- **The SYN in the wait has its script**, `close/time-wait-syn-opens-anew.pkt`: the runner numbers a second
  connection's lines from the first one's initial sequence number.
- **The tap case of keepalive sets `keepalive_probes` to 3**, so that it fails when the kernel does not answer.
- **The benchmark's gate is against the step's base.** "The tick path" says the rerun compares the branch with `main` at
  the branch point; the benchmark page already said that step 6's later parts gate against `main` at the step's base,
  7dae733, and that rule stands. A run of `main` at this part's branch point, 34132a4, is taken beside it to tell this
  part's share.
- **A keepalive probe that finds no next hop counts as unanswered.** "Keepalive", step 5, says a probe the device
  refused is not counted; that stands for the pool and the device, with the retry after the smaller of 500 ms and the
  interval. Over a learning brick a next hop that stopped answering ARP made every probe unresolved, and keepalive
  could never end the connection, which is the case it exists for; Linux counts a probe it hands to an unresolved
  neighbour. One limit is left and is on the TCP page: while every probe is refused by the pool or the device,
  keepalive does not end the connection. A rule that refusals which outlast one interval count as one unanswered
  probe would close it; it is not built.
- **The list of waits is in the order connections were handed to the stack**, not by time spent in `TimeWait`.
  "TIME_WAIT" says a full table takes the released connection "that has been in `TimeWait` longest"; a connection
  that entered the wait first and was released later is behind one released earlier. A restart does not move a
  connection in the list.
- **Keepalive's stamp skips an old ACK.** "Keepalive" says the stamp is that of the last segment that passed the ACK's
  checks, and calls it Linux's pair of stamps in one; an old ACK inside the bound passes those checks, while Linux's
  `tcp_ack` jumps to `old_ack` before it writes `rcv_tstamp`, so a replayed old ACK kept a dead connection open. The
  stamp moves for an ACK not below SND.UNA, at step 5, and for in-order data held, where `tcp_event_data_recv` writes
  `lrcvtime`; data above a gap moves it only once it is joined.
- **The runner forgets a closed descriptor once a new connection takes its slot.** "Fixtures and the scenario runner"
  lists a connection `close(fd)` handed to the stack until its slot is free; a SYN that ends the wait frees the slot
  and a passive open takes it at once, in `SynReceived`, which raises no event before `Accepted`. The runner drops the
  descriptor's entry when its slot is free or holds a connection in `SynReceived`, a state the stack never holds a
  released connection in.
- **Only the flush bounds a released connection whose last ACK is refused.** "How long a released connection can
  last" says a peer that falls silent frees the slot within a time the configuration fixes; that does not hold when IP
  or the device refuses the ACK the close completes on, in `FinWait2` after the peer's FIN or in `Closing` and
  `LastAck` after the ACK of ours. The ruling that the peer's FIN ends the FIN-WAIT-2 wait stands: such a connection
  waits for the flush, as an owned one does, with no timer, off the list of waits. The code and the TCP page say so,
  and the TCP page lists it as a departure from Linux, which sends that ACK once and moves on. Entering `TimeWait` at
  once, whose answers would carry the ACK to the peer's next FIN as Linux's timewait sock does, would close it; it is
  not built.

## Left to the builder

- Every name not fixed above: the counters, the third timer and its uses, the keepalive part, the list.
  `TimeWait`, the six configuration fields and the option lines are fixed.
- Where keepalive's stamp sits in the block, and whether it is stored with keepalive off.
- How a released connection stays silent without a cost in `Lifecycle::raise`.
- How a slot says it is taken once `indexed` does not, so that a second `release()` is still caught.
- Whether the case for `TimeWait` is one function or shares helpers with the first checks; it must not go through
  them.
- How soon a refused keepalive probe is tried again; Linux waits half a second.
- Whether the SYN in `TimeWait` can be a script.
- Which existing tests and scripts change, found by running them.
- The wording of every public page.
