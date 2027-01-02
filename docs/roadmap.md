# Roadmap

The direction of work, in order. Each phase ends with a condition that says when it is done. The design
these phases build towards is in [docs/architecture/overview.md](architecture/overview.md).

## V1 release status

The TCP client stack is implemented. [Phase 2](https://github.com/MindSpectre/Aloe/issues/21)
remains open for the public API review and physical NIC validation. No v1 release has been cut.

| Check | Status |
|---|---|
| Simulation and packetdrill-style scenarios | Passed in the [four local presets](https://github.com/MindSpectre/Aloe/pull/111), including both FIN and D-SACK fixes. |
| Sustained operation | The [eight-hour soak](benchmarks/tcp-soak.md) passed on 29 December 2026 with no outstanding loans, slots or timers. It predates the January FIN fixes. |
| Linux interoperability | All [23 TAP cases](benchmarks/linux-tcp.md) passed on 2 January 2027, including loss, reordering, recovery and ICMP. |
| Local performance comparison | [Accepted for v1](benchmarks/linux-tcp.md). Throughput depends on write size and loss. Tail latency and ACK traffic remain under investigation in [#108](https://github.com/MindSpectre/Aloe/issues/108). |
| Public API | Review the [candidate interfaces](architecture/v1-contract.md) against the [three clients](guides/client-examples.md) and record the final public surface. |
| Physical NICs | Pending. Check interoperability, checksum offload and queue steering on hardware. Measure throughput and round-trip latency against Linux on the same link. |

Only the planned `release-v1` branch will guarantee full API and ABI compatibility.
The number of recent releases receiving maintenance is undecided. Before release, record the
public contract, identify the candidate revision and verify it with the four local presets.

## 0. Runtime core

Done. The repository skeleton: toolchain, dependencies through vcpkg, the `Aloe::Dpdk` target, the
[`core`](architecture/core.md) module, smoke tests and CI. The [device layer](architecture/device.md): the
packet and device concepts, the in-memory fabric and the DPDK backend, with one conformance suite that runs
against both without root or hugepages. The [loop bricks](architecture/loop.md): the device queue with its
transmit ring, the timer wheel, the work node with the run queue and the cross-thread inbox, and the
counters, with no dependency on the asynchronous model. The [shard runtime](architecture/runtime.md) over
them: core launch, run loop, scheduler, timer sender, counting scope, task type, stop plumbing and logging.
Tasks and timers run on shards, work is submitted across shards, and an Ethernet echo runs on several shards
on both backends with every frame landing on the shard the hash selects, verified on the fabric under
ThreadSanitizer.

## 1. Minimal TCP

Ethernet, ARP with cache and gateway resolution, IPv4 without fragmentation and ICMP echo exist as the
[`net`](architecture/net.md) brick.

TCP has landed as the [`tcp`](architecture/tcp.md) brick: the handshake in both directions, in-order data
held as the received packets, FIN and RST, a fixed byte window and the MSS option, and control retransmission
of SYN, SYN-ACK and FIN on the shard's wheel. Receive, transmit and maintenance run on one owning thread per
connection, with their state ownership and the interactions between them recorded so a later design can
place them on two cores. A fixed connection table keyed by 4-tuple gives each connection a stable index;
inbound placement follows the card's RSS hash and outbound placement the choice of local port. ARP
resolutions are forwarded between shards.

The [stream](architecture/stream.md) contract every later layer reuses exists: `process` a burst,
`poll_event` to drain, `unread` and `consume` over the received packets, `prepare` and `commit` into the
packet that leaves, a convenience `try_send` that reports the bytes it accepted and never coalesces two sends into
one segment, and `flush`. The connection senders, accept, connect, readable, writable, acked, send, close and
closed, are a runtime layer written over the event list, after the bricks, with `runtime::TcpStack` as the
ready-made shard stack; the shard gained the per-tick hooks they need. `examples/tcp_echo` and
`examples/tcp_echo_tasks` are the echo in both products.

Phase 1 leaves out, on purpose: retransmission of data, storage of out-of-order segments, TIME_WAIT, and the
hardening a stack facing hostile peers needs (SYN cookies, RFC 6528 initial sequence numbers, RFC 5961
challenge ACKs, a keyed table hash, ARP-reply rate limiting). It makes no deployment or latency claim.

Placement by flow rules per connection waits for the device API it needs. The first benchmark opens phase 2
as its baseline. UDP with multicast group membership, which a feed handler consumes, is off the TCP, TLS and
WebSocket path this roadmap follows, and waits until after it.

Done. Both the hand-written brick loop and runtime tasks interoperate with Linux as client
and server over TAP. The simulation tests pass on a loss-free fabric within the original
resource limits of `receive_segments` segments per connection and a pool sized for the
connections holding data at once. Step 3 of phase 2 added reliable send after a drop.

## 2. Full TCP

The first deployment is a client: long-lived connections out to trading venues, many of them across the
internet behind TLS and WebSocket. That sets the order: loss recovery and receive latency before throughput,
and the hardening a client needs before the hardening a server needs. The RFCs are the specification; where
they leave a choice, Aloe does what Linux does, and Linux's packetdrill corpus is the reference for what Linux
does; the scenario scripts are Aloe's own. The steps, in order:

1. **Baseline benchmark.** Tick-to-trade and the gateway round through the bricks and through the runtime,
   against a floor of raw frames, on DPDK's ring driver with a scripted venue on a second core; per-message
   distributions, recorded in [docs/benchmarks/tick-to-trade.md](benchmarks/tick-to-trade.md) before any step
   adds work to the hot path. Every later step reruns it. The loads and the isolated round that inform the
   two-core shard follow in a second part. The benchmark exists, with a run recorded on hugepages on 2026-10-21,
   though not on a quiet machine, and the reruns of step 5 and of step 6's first part against `main`.
2. **Packet loan and test tools.** A packet the stack must keep after sending is lent to the device and comes
   back when the device is done with it: TCP sees ownership move and return, never a reference count. The
   DPDK backend implements the loan with the mbuf's reference count, the fabric by holding the packet. A
   packet still on loan is never rewritten: as in Linux and lwIP, a retransmit waits until the first copy has
   left the host. Scripted loss, duplication, reordering and delay in the fabric, and a runner for scenario
   scripts in packetdrill's syntax: Aloe's own scripts, with Linux's corpus as the reference for what Linux
   does. TCP's behaviour does not change in this step. Landed; step 3 lends from `commit`. See the
   [device layer](architecture/device.md), the [fixtures](architecture/fixtures.md) and the
   [scenario runner](architecture/scenario.md).
3. **Reliable send.** Every segment that occupies sequence space stays with its connection, as the packet it
   left in, lent to the device, until the peer acknowledges it, and is resent from that packet once the device
   has let go; a driver that will not let go costs a resend one deferred tick, then one counted copy. RTO
   estimation (RFC 6298, with Linux's 200 ms floor); timestamps for RTT measurement and PAWS (RFC 7323);
   zero-window probes; fast retransmit with limited transmit and NewReno's recovery (RFC 5681, RFC 3042,
   RFC 6582) behind a congestion-control policy that is a template parameter, `NewReno` or
   `NoCongestionControl`; and bounded recovery, a retransmit cap and a user timeout, both ending in `TimedOut`.
   Each connection keeps its link and network headers pre-built by the IP brick, so a send writes the TCP header
   behind them and posts. Leaving the fast path shows in the counters, `retransmits`, `fast_retransmits`,
   `retransmits_deferred`, `retransmits_copied`, `zero_window_probes` and `dropped_paws`: the counters are the
   signal, and no event is raised for it. The four `TcpTapLoss` cases passed against Linux.
   See the [TCP brick](architecture/tcp.md).
4. **Receive side.** A segment above a gap is held as the packet it arrived in, on a second chain under the connection's
   packet cap and the shard's pool, and joins the in-order chain by a change of links when the gap fills: nothing is
   copied, with or without loss, and at the cap the lower sequence wins. SACK blocks (RFC 2018) and duplicate SACK
   (RFC 2883) ride on pure ACKs. Window scaling (RFC 7323) with the smallest shift that states the window, over a budget
   of half of what `receive_segments` segments of the connection's MSS hold, 370688 bytes over 512 slots by default, and
   a field rounded up to the scale's unit. Only a queue full of in-order packets can retract the edge, advertising
   zero until a read makes room. Receiver-side silly window avoidance (RFC 1122) and Linux's
   doubling rule for a window update on a read; on a connection that uses SACK, the first three segments above a gap
   answered at once and the rest at the flush, and a delayed ACK, off by default.
   The Linux sender saw zero retransmission timeouts in both `TcpTapReceive` netem cases.
   Step 5 covers congestion-window growth on an application-limited flow. See the [TCP brick](architecture/tcp.md).
5. **Loss recovery with SACK.** Landed, and it misses its latency bar: on the tick-to-trade benchmark the 64-byte tick
   at level 0, cross-core, is 40 ns slower at p50, 450 to 490 ns, and 60 ns slower at p99, 670 to 730 ns, against `main`
   at the step's base, where the bar was no change beyond run-to-run noise, 10 to 20 ns. That is the rerun after the
   work a review found plainly unnecessary on the tick path was taken out; the first rerun had 40 and 70 ns, so the gap
   at p50 is unchanged, `main` having come out 10 ns lower too, and only the p99 gap narrowed, 70 to 60 ns. The rest is
   the general work every in-order ACK and send now carries, spread over the scoreboard, RACK, the tail probe and the
   undo; the diagnostics did not divide it among them, and winning it back is an optimization pass of its own (see
   [docs/benchmarks/tick-to-trade.md](benchmarks/tick-to-trade.md)). The sender reads the peer's SACK blocks into a
   scoreboard on the retransmission queue's entries and finds a loss by RACK-TLP (RFC 8985), what Linux runs by default:
   a segment is lost once one sent after it was delivered and a short reordering window has passed, a resend lost again
   is found the same way, and a silent tail is probed after about two round trips, a lone segment 40 ms later, a setting
   where Linux waits its minimum RTO, all ahead of the retransmission timer. A peer without SACK is read through
   duplicate ACKs, and what follows a loss is one recovery for both: the open, recovery and loss states, with two things
   beyond the step's first text, Proportional Rate Reduction (RFC 9937) for the window in recovery and an undo that
   gives back a reduction a needless resend caused, by duplicate SACK or by the echoed timestamp; and the congestion
   window grows only while it is in use, so a flow the application limits keeps ten segments until a loss and two after
   a recovery. Its one departure from RFC 8985 by the author's decision is a second tail probe once the first is
   acknowledged, so that two lone orders lost in a row are both probed where RFC 8985 and Linux leave the second to the
   RTO; the TCP page's [note on departures](architecture/tcp.md#where-the-brick-departs-from-the-rfcs-and-from-linux)
   lists it with the others. All three `TcpTapRecovery` cases passed against a Linux receiver.
   See the [TCP brick](architecture/tcp.md) and the later [established TCP results](benchmarks/established-tcp.md).
6. **Lifecycle and client hardening.** The stack handles the phase 1 edge cases.
   Initial sequence numbers and timestamp offsets come from SipHash-2-4 over the flow under a key each stack draws from
   the kernel (RFC 6528). The first checks of a segment follow RFC 5961 in Linux's order: a RST resets only at RCV.NXT
   and Linux's two other exact positions, a SYN on a synchronized connection is challenged, an ACK of what was never
   sent or was sent long ago is challenged and its segment dropped whole, and every such answer is limited per
   connection to one in 500 ms. The edge cases the phase 1 reviews left open are closed: a RST for a bad ACK in
   SYN-RECEIVED, a peer whose MSS is below a floor of 48 refused, the acknowledgement of a segment the window refuses
   read, a bare FIN taken at a closed window, and resends into the peer's closed window that no longer end a connection
   the peer still answers. In place of ARP-reply rate limiting, which would protect no entry in use, the IP brick knows
   its neighbours from a static table that nothing changes, and resolves nothing on the wire unless its type names the
   learning policy: the neighbours are a compile-time policy of the brick, static by default, and a static brick has
   none of the learning code, nor `tcp` and the runtime above it their ARP poll and forwarding; a learned table is
   fixed, no frame creates an entry in it but a request for our address, whose entry stays provisional until our own
   request confirms it, no confirmed address takes another's place, and every entry expires. On the
   tick-to-trade benchmark the 64-byte tick at level 0, cross-core, kept its p50 against `main` at the step's base,
   490 ns both, and in a second rerun its p99 too, 720 against 740 ns: the 50 ns at p99 the first rerun's headline runs
   gave did not recur, as its page records. The side that closes
   first waits in TIME_WAIT, a state of the connection's own slot, for 60 seconds, acknowledges a FIN that comes again,
   and lets a new connection take the same four-tuple only by RFC 6191's rule; a `release()` after `shutdown_write()` hands the
   connection to the stack, which finishes the close with no RST and frees the slot within a time the configuration
   fixes once the peer falls silent, the FIN-WAIT-2 timer among those bounds; a close that throws received data away
   says so with a RST, at `release()` and when data arrives after it; and keepalive (RFC 1122 4.2.3.6) is set per stack
   and off by default. No event comes for a connection that leaves the fast path: the code that serves it sees a loss
   only as lateness and waits, so the counters stay the signal. Linux answered the keepalive probes in the TAP suite.
   TCP also handles [ICMP errors](architecture/tcp.md#icmp-errors).
   The default `FailFastIcmpErrors` ends the connection on a match and reports the cause. `IgnoreIcmpErrors`
   omits this handling at compile time. Fragmentation needed exposes the reported MTU in fail-fast mode.
   The v1 [`FixedMtu` policy](architecture/tcp.md#fixed-mtu) leaves the negotiated MSS unchanged. Live
   resegmentation and path MTU caching are deferred. In the
   [local comparison](benchmarks/tick-to-trade.md#icmp-handling-on-2026-12-14), the level 0 cross-core
   64-byte tick held its p99 at 769 ns. The v1 checklist at the top of this page tracks the remaining work.

After v1, revisit ACK scheduling alongside CUBIC, pacing and the
[congestion control work for BBR](https://github.com/MindSpectre/Aloe/issues/90).
[Dynamic MTU](https://github.com/MindSpectre/Aloe/issues/91), SYN cookies and a keyed
flow-table hash also remain outside v1.

## 3. TLS

TLS 1.3 client and server over OpenSSL, bound to the Aloe stream so records move without copies. TLS is a
stream layer with the same shape as the layers below it: a brick with `process`, `events`, `try_send` and
`flush`, and senders over it in the runtime. Its first task makes the runtime's stream wrappers generic over
`stream::IsStream`, with `tls::Stream` as the second implementation that validates the boundary; until then
they are written over `tcp::Stack`. The record layer runs on the connection's core; NIC TLS offload through
DPDK's security API is the later option.

Done when TLS echo interoperates with the `openssl` command-line tools and a public HTTPS endpoint, with
handshake and per-record latency measured.

## 4. HTTP/1.1 and WebSocket

A minimal HTTP/1.1 client and server, enough for the upgrade handshake and plain requests. WebSocket per
RFC 6455 on both sides: masking, fragmentation, ping and pong, close handshake, and optional
permessage-deflate.

Done when the Autobahn test suite passes for client and server, and a sample holds a real public WebSocket
feed for hours.

## 5. Adoption

An Asio-shaped adapter over the runtime so Boost.Beast can run over Aloe for cross-checking, benchmarks
against the kernel stack, documentation and examples.

## Testing

Every phase adds tests at three levels.

1. **Simulated fabric.** Deterministic, no root, no hugepages; runs in CI.
2. **DPDK over TAP** against the Linux kernel stack, with real packet buffers. The
   [manual tests](guides/getting-started.md) use no hugepages and can run as
   root inside private user and network namespaces.
3. **Real network cards,** for performance and offload validation.

## Open questions

- Congestion control algorithms beyond NewReno and CUBIC, and TLS libraries beyond OpenSSL.
- When UDP with multicast returns, after the WebSocket phase or beside it.
- When IPv6 arrives.
- Whether libc++ becomes supported, and whether C++ modules are revisited at the v1 freeze.
- Whether DPDK is pinned to a long-term-support release instead of the version vcpkg ships.
- The two-core shard, one core per direction: designed in phase 1, measured against the single-core shard
  after phase 2.

Resolved in phase 1: errors are reported as `std::expected` in the value channel, and the stopped channel
carries cancellation only; abseil does not enter the project, since the connection table and the ARP cache
are fixed open-addressing tables of Aloe's own. Resolved before phase 2: the loop reads the TSC. `core::Clock`
is a calibrated TSC clock by default, and a build option selects `steady_clock` for machines that cannot trust
the TSC, CI's runners among them; see the [core page](architecture/core.md).
