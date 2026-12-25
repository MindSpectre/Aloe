# TCP experiments

Start with [Established TCP performance](established-tcp.md) for the comparison and the
reasoning behind these changes. This ledger records the individual decisions.

Each candidate started at the last accepted baseline, tracked locally as `experiment/adopted`.
A rejected candidate left that baseline in place. When two candidates shared a parent,
we measured them together before claiming a combined gain. Branch names and short revisions
below identify the original experiments. The linked results stay here even when a branch is
retired or a pull request is squashed.

| Base | Change | Decision | Evidence |
|---|---|---|---|
| `d94e35e` | Ordinary ACKs and single-entry retirement, `6377719` | Kept in the baseline | [ACK measurements](tick-to-trade.md#ordinary-acks-on-2026-12-21) |
| `4f2eec6` | Direct delivery to a brick callback, `fa4b1a7` | Adopted on `experiment/direct-bricks` | [TCP](../architecture/tcp.md) |
| `28482ef` | Direct delivery to a one-shot receive sender, `46fec15` | Adopted on `experiment/direct-runtime` | [Runtime](../architecture/runtime.md#direct-receive) |
| `e551c49` | Single-operation send, `a8749e6` | Adopted from `experiment/single-send` | [Writer](../architecture/tcp.md#sending-one-segment-in-place) · [Measurements](tick-to-trade.md#single-operation-send-on-2026-12-21) |
| `e551c49` | Persistent receive, `4fd9862` | Adopted from `experiment/persistent-receive` | [Reader](../architecture/runtime.md#persistent-receive) · [Measurements](tick-to-trade.md#persistent-receive-on-2026-12-21) |
| `8f0f7bb` | Empty packet cleanup, `31f4ceb` | Adopted from `experiment/empty-packet` | [Measurements](tick-to-trade.md#empty-packet-cleanup-on-2026-12-22) |
| `8f0f7bb` | In-place retransmission nodes, `d685869` | Adopted from `experiment/retransmission-node` | [Measurements](tick-to-trade.md#retransmission-node-reuse-on-2026-12-22) |
| `39a1f81` | Skip surplus credit checks, `7e039c4` | Adopted with a caveat from `experiment/ack-credit` | [Credit](tick-to-trade.md#ack-credit-after-a-full-drain-on-2026-12-22) |
| `39a1f81` | Separate ordinary ACK handling, `0d07209` | Adopted from `experiment/ack-boundaries` | [Dispatch](tick-to-trade.md#ack-dispatch-retirement-and-delivery-samples-on-2026-12-22) |
| `d9ad138` | Established header prediction, `ce8ba3c` | Adopted from `experiment/header-prediction` | [Prediction](tick-to-trade.md#predicting-established-segments-on-2026-12-22) |
| `d9ad138` | Last-flow cache, `b93f77f` | Adopted as a [build option](#last-flow-cache-opt-in-on-2026-12-24) | [Locality](tick-to-trade.md#reusing-the-last-indexed-flow-on-2026-12-22) |
| `d9ad138` | Control block field order, `b2393cb` | Abandoned | [Layout comparison](results/2026-12-22-b2393cb-hot-cold.csv) |
| `3f193c4` | Drained-flight ACK with templated recovery and inlined RTT sampling, `adba4f6` | Adopted from `experiment/drained-ack-template` | [Measurements](tick-to-trade.md#drained-ack-recovery-template-on-2026-12-22) |
| `3f193c4` | First drained-flight candidate, `99f1fa1` | Superseded by the template | [First candidate](results/2026-12-22-99f1fa1-drained-ack.csv) |
| `dd93d0a` | Timer polling, cancellation and first sends, `34e8da6` | Adopted with a caveat from `experiment/timer` | [Timer](tick-to-trade.md#timer-polling-and-first-sends-on-2026-12-22) |
| `dd93d0a` | Vectorizable software checksum, `61628a8` | Adopted from `experiment/checksum` | [Checksum](tick-to-trade.md#software-checksum-vectorization-on-2026-12-22) |
| `3364b40` | Release and immediate reconnect in a receive callback, `2d1da59` | Adopted from `experiment/receive-lifetime` | [Lifetime](#receive-callback-lifetime-at-c773648) |
| `3364b40` | Compare optimized ACKs with general processing, `a400463` | Adopted from `experiment/ack-equivalence` | [Test](../architecture/scenario.md#checking-ack-shortcuts) |
| `c54aec0` | Shared ACK processing order and isolated recovery, `9aa96d7` | Adopted from `experiment/ack-refactor` | [Comparison](tick-to-trade.md#ack-processing-refactor-on-2026-12-23) |
| `9612b3c` | Live ACK eligibility, `d35a4b6` | Adopted from `experiment/ack-live-guard` | [Measurements](tick-to-trade.md#live-ack-eligibility-on-2026-12-23) |
| `987afd2` | Move aligned timestamp parsing into wire, `510f500` | Adopted from `experiment/timestamp-parsing` | [Measurements](tick-to-trade.md#aligned-timestamp-parsing-on-2026-12-23) |
| `55b7af2` | Encapsulate send timer state and deadlines, `b78caff` | Adopted from `experiment/send-timer` | [Measurements](tick-to-trade.md#send-timer-and-explicit-timer-requests-on-2026-12-23) |
| `b78caff` | Name ACK timer actions, `c7d11db` | Adopted from `experiment/timer-request` | [Comparison](tick-to-trade.md#send-timer-and-explicit-timer-requests-on-2026-12-23) |
| `6af38bf` | Single source for retirement samples, `f6e5b25` | Adopted with a caveat from `experiment/retirement-sample` | [Measurements](tick-to-trade.md#retransmission-queue-retirement-on-2026-12-23) |
| `f6e5b25` | Single-entry eligibility and cumulative delivery, `ceffff1` | Adopted from `experiment/retirement-accounting` | [Comparison](tick-to-trade.md#retransmission-queue-retirement-on-2026-12-23) |
| `6af38bf` | Clarify delivery after SACK reneging, `f6bb7d3` | Adopted from `experiment/delivery-contract` | [Verification](tick-to-trade.md#retransmission-queue-retirement-on-2026-12-23) |
| `1316c17` | Explicit stream wait transitions, `5cfbe76` | Adopted from `experiment/receive-methods` | [Comparison](tick-to-trade.md#runtime-receive-state-machines-on-2026-12-24) |
| `1316c17` | Typed stream wait transition table, `0015184` | Not adopted | [Comparison](tick-to-trade.md#runtime-receive-state-machines-on-2026-12-24) |
| `e9112b6` | Compile the last-flow cache only on request, `a797889` | Off by default | [Build comparison](tick-to-trade.md#last-flow-cache-build-comparison-on-2026-12-24) |
| `a797889` | Bind unstarted senders to their original connection, `921ab37` | Adopted | [Lifetime](#last-receive-fixes-on-2026-12-24) |
| `921ab37` | Count the borrowed slot in the advertised window, `d1e243b` | Adopted | [Combined cost](results/2026-12-25-established/receive-fixes.csv) |

## Last receive fixes on 2026-12-24

A wait only joins the active list when it starts. A previously created sender could start after
release and act on the next occupant of the slot. Senders now capture the slot generation
when constructed and check it before starting. A move preserves the generation. Releasing
the owner invalidates it. A persistent reader checks once when it starts.

A direct callback can send a reply before it returns its consumed count. With one receive slot,
a two-byte tick and an eight-byte window, a reply used to advertise six bytes even when the unread
suffix would occupy the only slot. TCP now advertises zero on that reply. Full consumption
allows the next flush to reopen the window. If a suffix remains, draining it frees the slot.

The [joint comparison](results/2026-12-25-established/receive-fixes.csv) against `a797889`
added eight instructions to TX on the direct brick and persistent runtime with one or 256
connections. The full one-shot step added 30 and 39 respectively. The buffered one-shot
case, which waits on `readable` before starting `receive`, added 62 and 81. The check for a
borrowed slot lives at ACK construction, where the window is advertised.

## Last-flow cache opt-in on 2026-12-24

The baseline through `e9112b6` always checked the last flow. New builds default to
`USE_TCP_LAST_FLOW_CACHE=OFF`. To reproduce the earlier cache-enabled configuration,
pass `-DUSE_TCP_LAST_FLOW_CACHE=ON` and rebuild. Record the setting alongside the
connection count and the number of consecutive packets per flow. Header prediction
remains enabled in [both builds](tick-to-trade.md#last-flow-cache-build-comparison-on-2026-12-24).

## Runtime stream waits adopted on 2026-12-24

Keep the six wait phases and named transition methods in `Streams` from `5cfbe76`.
Each method keeps the decision close to its effects on the slot and ready queue.
The typed table at `0015184` split those effects across rules and a separate dispatcher.

A stop can replace a queued resume with a stopped completion in the same queue entry.
An inline receive checks both stop tokens after the handler returns while the wait
still belongs to the original slot. The consumed prefix and any committed reply stand.

The [comparison](tick-to-trade.md#runtime-receive-state-machines-on-2026-12-24)
found unchanged instruction counts for persistent direct reads. A one-shot direct read
saved 19 to 24 instructions per full step and a buffered one-shot read added 10.
Latency varied across link layouts. The TCP connection lifecycle remains unchanged.

## Retransmission queue retirement adopted on 2026-12-24

Both paths build the retirement sample with `Freed::including` from `f6e5b25`.
The follow-up at `ceffff1` centralizes single-entry eligibility and cumulative delivery
accounting. Keep the cumulative advance separate from the length of the entries retired.
A partial ACK can credit payload before the queue frees an entry.

The delivery contract in `f6bb7d3` documents existing behavior. A SACK mark prevents
repeat credit while it stands. If reneging clears the mark, a later ACK or SACK can
credit outstanding bytes again. The regression test records 550 bytes of delivery
credit for a 500-byte stream after the sender retransmits a 50-byte suffix.

**Cumulative ACK caveat.** In the [comparison](tick-to-trade.md#retransmission-queue-retirement-on-2026-12-23)
at `b14b5bb`, the median paired p50 across eight shuffled layouts rose 10 ns for ACKs
covering four or eight orders. It stayed unchanged on the one-flow brick, the persistent
runtime and the four-order pipeline. Keep both cumulative cases in future comparisons.

## Send timer and explicit timer requests adopted on 2026-12-23

`SendTimer` at `b78caff` owns the existing wheel node, active kind and saved RTO.
Recording a new RTO leaves the armed deadline in place. `TimerRequest` at `c7d11db`
makes the final scheduling decision explicit. The transmitter applies the request
after window probing and any waiting FIN. Retry budgets remain with the pending head.

The [comparison](tick-to-trade.md#send-timer-and-explicit-timer-requests-on-2026-12-23)
at `aa434c4` recorded identical traces for all 10,952 send timer events. Both changes
together added one instruction per ordinary reply and ten for a pipelined advance.
Across eight shuffled layouts the median paired p50 change was zero. Track the
one-flow brick's paired p99 increase of 15 ns in subsequent comparisons.

## Aligned timestamp parsing adopted on 2026-12-23

The wire module owns the aligned timestamp layout in `510f500`. The receiver uses
`TcpOptions::parse_aligned_timestamps` only for a complete timestamp-only list.
On a miss it passes the entire list to the general parser so that SACK and other
options are preserved. Negotiation and PAWS remain in TCP.

The [measurements](tick-to-trade.md#aligned-timestamp-parsing-on-2026-12-23) at `d78c327`
show unchanged median instruction counts across all 12 workloads. The original receiver
and a control that always used the general parser both matched the adopted implementation
across 15,332 recorded scenario steps.

## Live ACK eligibility adopted on 2026-12-23

`ControlBlock::has_ack_blockers()` reads the connection at ACK entry. Keep all 13 checks
and the separate SACK check. The live query retains the standard credit calculation and
adds no per-connection state or refresh sites. The [alternative guards](results/2026-12-23-9612b3c-ack-eligibility.csv)
included simplifying the checks and caching reasons to take the general path.
The combined mask and credit shortcut saved 21 instructions on a one-flow brick,
but every state transition affecting eligibility would have to keep the cache current.
The [live guard](tick-to-trade.md#live-ack-eligibility-on-2026-12-23) avoided that obligation.

## ACK processing refactor adopted on 2026-12-23

The baseline includes `9aa96d7` and its [measurements](tick-to-trade.md#ack-processing-refactor-on-2026-12-23)
at `a937eb7`. General and drained ACKs share the order in `AckProcessor::process_ack`.
`AckRecovery` handles one ACK. `LossRecovery` keeps the connection's state between ACKs.

All 12 ordinary workloads retained their median instruction counts. The eight-flow brick's
p99 rose from 350 to 365 ns on software rings. Track that tail alongside the one-flow median
when changing ACK processing.

## Receive lifetime and ACK comparison adopted on 2026-12-23

The merge at `329daf4` includes both fixes to the receive lifetime and the
[comparison of ACK procedures](../architecture/scenario.md#checking-ack-shortcuts).
The combined tree matched the tested tree. Keep the reference executable confined to the tests.
Compare with the previous baseline too when a change touches code common to both procedures.

Across 12 established workloads, the combined build kept the same median instructions to TX as
`3364b40`. One active connection still took 3,112 instructions and 220 ns on the direct brick
and 3,341 and 240 ns on the persistent runtime. The direct brick's median with two or eight
alternating connections rose from 220 to 230 ns on the software rings. Track both workloads.

### Receive callback lifetime at `c773648`

A handler that releases its stream and immediately starts a connection can reuse the same
slot before the handler returns. Extra debug cases based on
`StreamsTest.BufferedHandlerCanReleaseBeforeANewConnectReusesTheSlot` reached assertions
in `ReceiveQueue::finish_offer` for both direct handlers and in `ReceiveQueue::consume` for
a buffered one-shot read completing inline. The queued controls passed. These cases used
the in-memory fabric and ran separately from the preset suites.

The adopted fix checks the outstanding offer on direct input and
tracks the original wait even when a one-shot buffered handler runs inline. Regression cases
exercise immediate slot reuse, completion exactly once, and delivery on the replacement.
The earlier baseline still requires deferring reconnect until completion.

## Timer and software checksum adopted on 2026-12-22

The baseline combines `26edd1c` and `1641272`. The [joint measurements](results/2026-12-22-dd93d0a-timer-checksum.csv)
use `base` for `dd93d0a`, `timer` and `checksum` for the siblings and `joint` for both. With one
active connection, a 64-byte tick and a 128-byte order, the direct brick went from 3,542 to
3,112 instructions through TX and the persistent runtime from 3,734 to 3,341. The corresponding
software-ring medians moved from 240 to 220 ns and 280 to 240 ns.

**Timer caveat.** The timer alone saved 62 instructions on the brick and 25 through TX on the
runtime (59 for the full step). The one-flow brick p50 rose from 240 to 250 ns in the original
build. Across eight shuffled layouts, adding the timer to either the baseline or the checksum
branch changed the paired median p50 by zero on both paths. Count the reduction in work.
Do not assume a latency gain. The wheel must still drain overdue timers on the next call,
cancel immediately and preserve same-tick firing order.

**Checksum scope.** The portable loop saved 368 instructions through TX on both paths.
Clang vectorized the unaligned word loads and byte swaps on this target. The result depends on
compiler, target, message size and how much work the NIC offloads. These measurements used
software checksums throughout. No architecture-specific helper or new CPU requirement was adopted.

**Benchmark caveat.** The combined debug suite initially saw an extra pure ACK in
`Levels.RuntimeTickFullSegment` and passed on rerun. The unchanged test passed 19/20 on
`dd93d0a` and 18/20 with both changes. Delaying task submission reproduced the symptom on
both builds. The exchange measurements wait for readiness before sending the first tick.

## Drained-flight recovery adopted on 2026-12-22

The baseline at `dd93d0a` included `c11aef3` and the adoption record.
The full-flight path selects `FlightStatus::Drained`. All other ACKs keep the general recovery
checks. The one-flow ACK used 470 instructions, down from 592 at `3f193c4`. The direct brick
used 3,542 instructions to TX and the persistent runtime 3,734. The paired p50 change from
the first candidate was zero across eight shuffled layouts on both paths.

## Header prediction and last-flow cache adopted on 2026-12-22

The merge at `3f193c4` combined `90bdc8f` and `696ea4d`. Both were enabled in that comparison.
The [combined results](results/2026-12-22-d9ad138-prediction-cache.csv) compare `d9ad138` (`base`),
prediction alone (`p`) and prediction with the inline cache (`pfi`). On one active connection the
direct brick went from 3,943 to 3,664 instructions to TX and the persistent runtime from 4,135 to
3,856. Median RX to TX time on the software ring moved from 270 to 260 ns and 290 to 280 ns respectively.

**Cache caveat.** A hit saved 110 instructions. Alternating two flows added 14 instructions per reply.
Compared with prediction alone, the cache left the one-flow brick median unchanged, cost a paired
median of 10 ns with two alternating flows and saved 10 ns at 16 flows with bursts of 2, 4, 8 or 16
ticks per flow. Keep both alternating and burst traffic in comparisons.

The field reorder reduced the traced footprint from 16 to 14 cache lines without a consistent
latency or L1 miss improvement. Keep the original control block layout.

## ACK credit and dispatch adopted on 2026-12-22

The merge at `d9ad138` combined `fcb0d77` and `4915695`. The one-flow direct brick used
3,943 instructions to TX, down from 4,153. The two changes overlap by seven instructions.
Median TX latency in the software ring moved from 290 to 270 ns for the brick and held at
300 ns for the persistent runtime.

**Credit caveat.** The shortcut assumes a full payload MSS is the most credit the application
can receive across this ACK. Recheck the bound if a future MTU policy can change the payload MSS
during ACK processing. Smaller offers still require both credit calculations.

## Packet and node baseline adopted on 2026-12-22

The merge at `39a1f81` combined `aed5b9c` and `aa5ed2e`. Both started at `8f0f7bb`.
In the previous combined trial, the direct brick used 4,153 instructions to TX for one active
connection, down from 4,455. The persistent runtime used 4,345, down from 4,753. The savings
overlap because an in-place queue entry also removes work on empty packet handles.

## In-place send and persistent receive adopted on 2026-12-22

Both branches started at `e551c49`. Their merge at `8f0f7bb` combined `28ead95` and `8763874`.

For fixed-size replies use `try_send(n, writer)` with the direct brick callback or the runtime's
`receive_each(handler)`. Keep `prepare` and `commit` for variable-length encoding and `receive`
for a task that needs a completion after each offer.

The [combined measurements](results/2026-12-21-4fd9862-persistent.csv) use variant `both`. At 256 established connections the full step took 5,033 instructions
and 360 ns at p50, down from 5,827 and 410 ns. TX acceptance took 340 ns at p50, down from
360 ns. These software-ring measurements used one outstanding request globally. For the brick,
the [single-binary control](results/2026-12-21-a8749e6-send-layout.csv) and separate builds
agreed on the instruction saving but differed on the direction of the latency change.
