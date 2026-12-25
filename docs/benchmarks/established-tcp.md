# Established TCP performance

**180 ns for the direct brick, 190 ns for the persistent runtime reader, 510 ns for
F-Stack kqueue and 530 ns for Seastar native** at p50 on one established connection.
Timing began when a prepared 64-byte tick entered the stack and ended when the complete
128-byte reply reached an in-memory device. Each tick acknowledged the previous reply. The
[stock DPDK benchmark](#the-shipped-benchmark) also times the handoff from the venue.
Neither test measures wire latency.

[Experiment ledger](experiments.md) · [DPDK benchmark](tick-to-trade.md) ·
[Measurement files and methods](results/2026-12-25-established/README.md)

## One-core comparison

We rotated all three stacks through ten timing runs on a Ryzen 5 7600X. The peer sent
one request at a time, changing connections after each reply in the rotating cases.
The application read the round ID and encoded the order. All Aloe rows used the in-place
writer on `d1e243b` with the last-flow cache off. All stacks used software checksums,
warm neighbours, an MSS of 1,460 and window scaling, with timestamps and SACK off.

Each latency cell gives **p50 / p99 in ns**. The last column counts instructions to TX
for one connection in four separate runs.

| Application | One flow | 256 rotating | 4,096 rotating | Instructions |
|---|---:|---:|---:|---:|
| Aloe direct brick | 180 / 290 | 190 / 320 | 200 / 365 | 3,375 |
| Aloe persistent | 190 / 320 | 210 / 390 | 230 / 435 | 3,589 |
| Aloe one-shot | 200 / 350 | 220 / 375 | 230 / 425 | 3,624 |
| Aloe readable with in-place writer | 240 / 395 | 250 / 485 | 260 / 440 | 4,239 |
| F-Stack, socket known in advance | 450 / 850 | 460 / 795 | 470 / 885 | 6,451 |
| F-Stack kqueue | 510 / 925 | 530 / 980 | 540 / 1,035 | 7,052 |
| F-Stack epoll | 520 / 965 | 530 / 980 | 550 / 1,035 | 7,194 |
| F-Stack kqueue with mbuf APIs | 500 / 910 | 520 / 930 | 540 / 1,030 | 7,000 |
| Seastar native connection | 530 / 890 | 540 / 950 | 610 / 1,045 | 6,990 |
| Seastar streams | 680 / 1,175 | 720 / 1,205 | 780 / 1,565 | 8,699 |

[Full matrix](results/2026-12-25-established/fstack-matrix.csv) ·
[Paired changes](results/2026-12-25-established/fstack-pairs.csv)

The persistent reader’s p50 was 320 ns lower than F-Stack kqueue’s in all ten
single-connection pairs. The direct brick and persistent reader were one clock step
apart (about 10 ns). The APIs, scheduling and buffer ownership differ. The F-Stack
timer stops before DPDK conversion and transmit batching.
In a [separate locality experiment](#lwip-and-flow-locality), lwIP led with one
connection and Aloe led when the peer rotated through 256 connections.

## How much changed inside Aloe?

We repeated the one-core workload in a separate series to isolate the runtime API choices.
The first two rows use the same application on both revisions. It waits for `readable(64)`,
consumes the input and uses `prepare` and `commit` to encode one order. The last two rows
change one application choice at a time.

| One connection, runtime | Instructions to TX | p50 ns | p99 ns |
|---|---:|---:|---:|
| `d94e35e`, queued read and prepare/commit | 5,478 | 320 | 560 |
| `d1e243b`, same application | 4,477 | 270 | 500 |
| `d1e243b`, queued read and in-place writer | 4,239 | 240 | 460 |
| `d1e243b`, persistent reader and in-place writer | 3,589 | 190 | 350 |

**Of the 130 ns reduction in runtime p50, 50 ns came with no application change.**
The in-place writer (`try_send`) saved another 30 ns. Switching from `readable` to
the persistent handler (`receive_each`) saved 50 ns.
Together the two API changes accounted for about 62% of the latency reduction in this
order of testing. The stack changes alone removed 1,001 of the 1,889 instructions saved.
The writer removed 238 and the reader 650. These are successive comparisons within the
runtime. They do not assign a cost to the direct brick.

In all 11 paired timing runs the same-API p50 fell by 50–60 ns. The full change saved
120–130 ns across those pairs.
These are [measurements from one series](results/2026-12-25-established/api-comparison.csv)
and [differences within its pairs](results/2026-12-25-established/api-pairs.csv).
Savings from independent experiments below overlap and use different binaries.

## The shipped benchmark

**Why does the brick measure 399 ns here and 180 ns above?** The stock clock starts
when the venue sends the tick, before the DPDK ring handoff. The application folds
every input byte, reads from the queue and sends with `prepare` and `commit`.
The peer negotiates timestamps and SACK. The one-core comparison starts with a prepared
frame at stack input, reads only the round ID and uses direct delivery for the brick.

The [same-core control](results/2026-12-25-established/stock/comparison.csv) keeps the
stock application and runs the venue inline on the stack thread. On `d1e243b` the
64-byte brick measured **269 ns inline and 399 ns across cores**. Changing the topology
alone moved the median by 130 ns. The remaining differences between the tests include
the device, clock placement, application work, TCP options and API.

Both stock revisions use the original queued interface, including `readable` on the
runtime. Before and after refer to `d94e35e` and `d1e243b` respectively. Each entry
gives p50 / p99 in ns.

| Cross-core tick | Brick before | Brick after | Runtime before | Runtime after |
|---|---:|---:|---:|---:|
| 64 bytes | 499 / 789 | 399 / 614 | 554 / 909 | 439 / 694 |
| 256 bytes | 684 / 1,024 | 549 / 814 | 734 / 1,104 | 589 / 844 |
| 1,024 bytes | 1,389 / 1,869 | 1,199 / 1,614 | 1,429 / 1,924 | 1,234 / 1,644 |
| 1,448 bytes | 1,734 / 2,234 | 1,519 / 1,924 | 1,779 / 2,294 | 1,549 / 1,989 |

All four pairs improved at p50 for each of these cases. For 64 bytes the paired brick
change ranged from −120 to −90 ns and the runtime change from −130 to −110 ns. The
64-byte device floor went from 239 to 234 ns at p50. Some device-floor and individual
stage percentiles moved in the other direction. The [stock reports](results/2026-12-25-established/stock)
include all four pairs, the gateway round, the same-core controls and a separate breakdown.

## Choose the clock before comparing stacks

| Question | Start and stop | What else is included |
|---|---|---|
| What does the shipped benchmark measure? | Venue sends tick → device accepts order | DPDK ring handoff, a fold over all input bytes, application and stack. The gateway round has a different start. |
| Where is Aloe spending instructions? | Device returns tick → device accepts order | The two-core ring diagnostics usually omit the fold. A second endpoint after the shard step captures deferred completion and rearming. |
| How do implementations compare on one core? | Prepared Ethernet frame enters the stack → complete reply reaches the virtual TX device | Software checksums, protocol processing, application delivery and scheduling up to TX. Input preparation, peer verification and post-TX cleanup are outside. |
| What does a Linux client observe? | Client software TX timestamp → client software RX timestamp | Both sides of a virtual link, including host scheduling and queueing. |

All comparisons here use established connections. Unless stated otherwise, one request is
outstanding across the entire shard. Rotating among 4,096 connections exercises the working
set. It does not test 4,096 requests in flight. The host was a shared Ryzen 5 7600X with SMT
enabled. The clock advances in roughly 10 ns steps. We measured latency and user-mode
instructions in separate runs.

## How we found the work

### 1. Separate the handoff, decoder and ACK

In the [initial Aloe study](results/2026-12-25-established/starting-point.csv) at `5595ee2`,
the one-flow brick took 499 ns at p50 for a cross-core tick. Moving the start to RX return
gave 389 ns. Reading just the round ID instead of folding all 64 bytes gave 359 ns. Those
controls changed the measurement window and workload. The product had not become faster.

We also tried a [Linux client over a virtual Ethernet pair](results/2026-12-25-established/linux-and-ring.csv).
For the minimal 64-byte request, client software timestamps gave 1,810 ns for Aloe's brick
through DPDK AF_PACKET, 3,140 ns for Linux with a polling read and 5,365 ns for a blocking
read. The different paths and wakeups made this a poor way to isolate TCP processing.

With the same [DPDK ring and recycled buffers](results/2026-12-25-established/lwip-ring.csv),
the brick took 350 ns and lwIP's raw callback 230 ns at p50. Each tick also acknowledged the
previous order. Sending that ACK separately [moved work outside the interval](results/2026-12-25-established/lwip-controls.csv).
We kept the ACK on the next tick and [counted the instructions](results/2026-12-25-established/ack-profile.csv).
An ACK covering one order took 1,204 instructions in Aloe versus 243 in lwIP. In a separate
[instrumented breakdown](results/2026-12-25-established/ack-stages.csv), freeing the prior
entry and advancing RACK was Aloe's largest measured ACK stage.

### 2. Optimize the common case and keep the general one

| Observation | Change retained | Check or limitation |
|---|---|---|
| One normal ACK often drains the entire flight. | [Retire a single eligible entry](tick-to-trade.md#ordinary-acks-on-2026-12-21) and [specialize drained recovery](tick-to-trade.md#drained-ack-recovery-template-on-2026-12-22). The first ACK change took 1,204 instructions down to 941. | Keep per-entry RACK advancement. The [batched alternative](https://github.com/MindSpectre/Aloe/issues/44) saved instructions on cumulative ACKs but slowed the 64-byte stock tick in six pairs. |
| State checks and recovery ordering were spreading across paths. | [Share the ACK procedure](tick-to-trade.md#ack-processing-refactor-on-2026-12-23), query [live eligibility](tick-to-trade.md#live-ack-eligibility-on-2026-12-23) and skip a [redundant credit check](tick-to-trade.md#ack-credit-after-a-full-drain-on-2026-12-22) at a full MSS. | A [cached mask](results/2026-12-23-9612b3c-ack-eligibility.csv) needed maintenance at multiple mutation sites. The credit bound depends on a fixed payload MSS. |
| Queueing an immediately consumed packet cost work even without copying its bytes. | [Borrow a span during input](tick-to-trade.md#direct-receive-delivery-on-2026-12-21). Save only an unread suffix. Expose [one-shot](tick-to-trade.md#runtime-direct-receive-on-2026-12-21) and [persistent](tick-to-trade.md#persistent-receive-on-2026-12-21) handlers. | Direct brick delivery saved 152 instructions to TX. Persistence saved 531 over a full runtime step in the one-flow experiment. Keep queued reads for backlog, reassembly and data with FIN. |
| A fixed-size reply was prepared and then checked again at commit. | [Encode one exact-size segment](tick-to-trade.md#single-operation-send-on-2026-12-21) through a synchronous writer. | Advance application state only after success. A device refusal can follow the writer call. |
| Even empty handles and fresh queue entries generated work. | [Separate empty packet cleanup](tick-to-trade.md#empty-packet-cleanup-on-2026-12-22) from DPDK release and [construct retransmission entries in place](tick-to-trade.md#retransmission-node-reuse-on-2026-12-22). | Ownership and refusal behavior stay explicit. The DPDK release saving belongs to the ring study. |
| Ordinary segments followed the full decode and lookup path. | [Predict in-order established traffic](tick-to-trade.md#predicting-established-segments-on-2026-12-22) and move [aligned timestamp decoding](tick-to-trade.md#aligned-timestamp-parsing-on-2026-12-23) into wire. | The general parser still receives the whole option list on a miss. The [last-flow cache](tick-to-trade.md#last-flow-cache-build-comparison-on-2026-12-24) is opt-in. |
| Timer polling and checksums both showed up in small replies. | [Skip unnecessary wheel work](tick-to-trade.md#timer-polling-and-first-sends-on-2026-12-22) and let the compiler [vectorize unaligned checksum loads](tick-to-trade.md#software-checksum-vectorization-on-2026-12-22). | Overdue timers still fire. The checksum gain depends on the target, compiler, size and offloads. |

### 3. Test the shortcuts against their failure cases

- The [reference build](../architecture/scenario.md#checking-ack-shortcuts) disables both
  ACK shortcuts. The comparison matched 992 scenario cases and 15,332 recorded steps.
  We also replayed the scenarios against the original stack with the same observer. This
  catches differences that two implementations sharing the same code can miss.
- [SendTimer and TimerRequest](tick-to-trade.md#send-timer-and-explicit-timer-requests-on-2026-12-23)
  separate the wheel node and saved timeout from the ACK's scheduling decision. Both paths
  [share retirement accounting](tick-to-trade.md#retransmission-queue-retirement-on-2026-12-23).
  An ACK can credit a prefix before a node retires. After SACK reneging the same bytes can
  receive credit again. Keep the four- and eight-order cumulative cases in regression runs.
- We kept [named transitions for stream waits](tick-to-trade.md#runtime-receive-state-machines-on-2026-12-24).
  A transition table compiled away much of the dispatch, but separated the rule from the
  effects on the queue and slot. The [final review fixes](experiments.md#last-receive-fixes-on-2026-12-24)
  bind a sender to its original connection even before start and account for a borrowed packet
  while advertising a one-slot receive window.
- [Reordering control-block fields](results/2026-12-22-b2393cb-hot-cold.csv) reduced the
  [number of cache lines touched](results/2026-12-25-established/block-layout.csv) from 16 to 14
  without a consistent latency improvement. We dropped the reorder. The last-flow cache
  saved 113 instructions for one repeated flow but added 11 when every tick switched flows
  in the later build. Configure with `-DUSE_TCP_LAST_FLOW_CACHE=ON` to try it on a local workload.

## What the other stacks taught us

### lwIP and flow locality

| p50 ns | One flow | 256 rotating every tick | 256 rotating every 16 ticks |
|---|---:|---:|---:|
| lwIP raw | 140 | 740 | 265 |
| Aloe brick | 185 | 190 | 180 |
| Aloe persistent | 190 | 220 | 200 |
| Seastar native | 530 | 550 | 530 |

lwIP won the single-flow case. Its active list moves the last match to the front.
With 16 consecutive exchanges per flow the first reply after switching took 770 ns
and later replies took 265 ns. The Aloe brick took 190 and 180 ns. With timestamps
and SACK negotiated the one-flow medians were 160 ns for lwIP and 190 ns for Aloe.
[Locality and option controls](results/2026-12-25-established/lwip-locality.csv)

### F-Stack and Seastar

We varied readiness and scheduling in the [one-core comparison](#one-core-comparison).
Giving F-Stack the ready socket in advance reduced the one-flow median from 510 to 450 ns.
The [buffer API comparison](results/2026-12-25-established/fstack-buffers.csv) saved 59
instructions with both mbuf APIs in the same build. Replacing CUBIC with NewReno saved
68 instructions. These controls explain only part of the difference. See the
[stage breakdown](results/2026-12-25-established/fstack-phases.csv) and
[policy comparison](results/2026-12-25-established/fstack-policies.csv).

Seastar's native send accepts buffers and builds the outgoing packet later. In the
[Linux AIO phase runs](results/2026-12-25-established/seastar-phases.csv), the median
instruction counts from application entry to submission and from submission to TX were
414 and 3,919 in Seastar versus 1,439 and 402 in Aloe persistent. Stopping at the send
call would miss much of Seastar's work. A separate early TX poll moved a matched
control's p50 from 520 to 410 ns, but the time from one RX start to the next increased
from 690 to 720 ns. That longer interval includes the synthetic peer.
[Detailed Seastar trace](results/2026-12-25-established/seastar-trace.csv)

The [reactor comparison](results/2026-12-25-established/seastar-matrix.csv) also changed the
tail. At one flow, native p99.9 was 6.60 µs with epoll and 2.25 µs with Linux AIO.
Changing only the [epoll task quota](results/2026-12-25-established/seastar-quota.csv) from
0.5 to 2 ms in a follow-up moved native p99.9 from 6.54 to 1.53 µs, with p50 near 500 ns.
Fairness under load remains an open question.

### When a message comes in pieces

Four consecutive 32-byte writes became four segments in Aloe and one in Seastar.
In Aloe, assembling all four pieces in one existing writer reduced the median from
490 to 200 ns and the instruction count from 9,232 to 3,534. The pieces were adjacent
in this test. Independently allocated buffers need a separate measurement before
introducing a gather API. [Packetization controls](results/2026-12-25-established/api-comparison.csv)

## Repeating the measurements

For the stock comparison, follow the [build and host setup](tick-to-trade.md#how-to-run-it)
and use the [two baseline commands](tick-to-trade.md#the-baseline-commands) on both revisions.
The result files preserve the build settings, CPU configuration and sample counts.
To inspect one matched pair from the repository root, run

```sh
results=docs/benchmarks/results/2026-12-25-established/stock
python3 scripts/compare-benchmark.py "$results/headline-d94e35e-1.json" "$results/headline-d1e243b-1.json"
```

The comparison command returns a nonzero status when percentiles cross its thresholds in
either direction. Check the sign of each flagged change. The
[paired summary](results/2026-12-25-established/stock/comparison.csv) distinguishes
the median per revision from the median of within-pair changes.

The cross-stack comparisons used separate experimental adapters. The
[results index](results/2026-12-25-established/README.md) records their revisions, timing
boundaries, sample counts and configuration. The shipped benchmark does not reproduce
those adapters. We inspected Onload but had no accelerated device path on this host.
Its example also uses UDP input. There is no Onload measurement in these tables.

## What remains open

The [congestion policy review](https://github.com/MindSpectre/Aloe/issues/90) precedes BBR.
It includes checking send credit after a custom policy reduces its window on idle restart.
[Dynamic MTU](https://github.com/MindSpectre/Aloe/issues/91) needs a
[new check of the credit bound](https://github.com/MindSpectre/Aloe/issues/92).
The four-piece result motivates [testing gather sends](https://github.com/MindSpectre/Aloe/issues/96)
with real serializers. The [shard fairness experiment](https://github.com/MindSpectre/Aloe/issues/99)
needs competing work on the same core.

The next deployment comparison needs the same endpoints on physical NICs. Separately,
test concurrent requests, throughput, loss recovery and unrelated work on the shard.
A single outstanding request cannot answer those questions.
