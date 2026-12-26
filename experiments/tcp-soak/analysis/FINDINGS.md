# Aloe soak findings for 26–27 December 2026

**Failed.** The supervisor ran from 17:18:14 to 01:18:15 Moscow time. Two of four continuous jobs completed eight hours. Both impaired connection workloads stopped early. The two failures have the same observable TCP flow-control stall. I would hold v1 sign-off until the stack can make progress in both cases with the original echo loop.

The tested revision was `68a0348f8f87877292cc5f25ffe1e42b321242ad`. The [generated report](../baseline/REPORT.md), [time series](../baseline/trends.svg), [worker exits](../baseline/status.json) and [service log](../baseline/service.txt) record the original run. All experiments below used local in-memory traffic.

## What finished

| Continuous workload | Wall time | Result |
|---|---:|---|
| Release direct echo | 8 h | 33,240,586,240 verified 64-byte round trips on one connection. Final close and resource checks passed. |
| TSan runtime | 8 h | 781,592,352 verified replies. 1,143,187 connections opened and closed. Both server shards handled traffic. |
| Release connection churn | 2 h 09 min 11 s | 117,749,697 sessions completed before the failing batch. Exit 2. |
| ASan and UBSan connection churn | 4 h 46 min 48 s | 15,731,610 sessions completed before the failing batch. Exit 2. |

The completed-session counts for the failed jobs come from the last lines of [churn.err](../baseline/churn.err) and [asan.err](../baseline/asan.err). The generated report uses the earlier 15-second checkpoints. The 15 flows that returned their full payloads in each failing batch are excluded from these completed-session counts.

All 1,680 [supplementary invocations](../baseline/checks.csv) passed over 240 cycles. This covers 420,000 GoogleTest case executions and 240 short ASan direct trials. The DPDK runs used virtual rings. The suite includes runtime deadline and cancellation cases. The continuous runtime recorded zero credit retries, so it provides no evidence about that branch under sustained pressure.

## Failure evidence

Both workers exited at the harness's [completion check](../soak.cpp) after 200,000 one-millisecond fabric steps. Neither log contains a sanitizer diagnostic. In each 16-flow batch, one 131,071-byte stream stopped progressing while the other 15 completed the data exchange. The last returned bytes still matched the expected input.

| Measurement | [Release](window-73002.txt) | [ASan case replayed in release](window-73003.txt) |
|---|---:|---:|
| Seed | 73002 | 73003 |
| Batch | 8,263,138 | 1,103,974 |
| Flow index | 13 | 1 |
| Last application progress in simulated time | 108 ms | 100 ms |
| Bytes accepted by the client's send operation | 110,772 | 85,070 |
| Bytes echoed and verified | 99,188 | 72,762 |
| Unread bytes at the server | 9,774 | 11,403 |
| Client-advertised receive space | 11,584 B | 11,584 B |
| Server's stored send window | 0 B | 0 B |
| Probe reply sequence relative to the last accepted window update | −1,810 B | −181 B |

### Why progress stopped

1. The client initially advertises zero receive space. The server stores that update and the sequence number it arrived with, called SND.WL1.
2. The client drains its replies and advertises 11,584 bytes of space again. Meanwhile the server's receive window has closed. [Pure ACK generation](../../../common/tcp/stack/detail/transmitter.hpp) limits the client ACK sequence to the right edge the server currently advertises. The observed ACK sequences are behind the earlier SND.WL1.
3. The server receives the updates. [SendSequence::update_window](../../../common/tcp/connection/detail/send_sequence.hpp) treats the lower sequence numbers as older window information. The ACK number is current, but the stored send window stays at zero. [ACK handling](../../../common/tcp/stack/detail/ack_processor.hpp) still counts the peer as answering probes.
4. The [echo loop](../soak.cpp) consumes an input prefix only after the server accepts it for sending. The server cannot send and leaves its input queued. Its receive window stays closed, which keeps the client from advancing. Timers and probes continue. Neither application makes progress.

This establishes the interaction responsible for these replays. The correct protocol change still needs review. An older sequence can also carry genuinely stale information, so simply accepting all window increases would need separate justification and tests.

### Controls

- Both failures [reproduced in 12 of 12 fresh release runs](rechecks.csv), with three repeats per seed and checksum mode. The failure needs neither hours of accumulated state nor sanitizer instrumentation.
- Extending the simulated limit to 30 minutes and removing further impairment after five simulated seconds left both streams stalled. See [first trace](restore-73002.txt) and [second trace](restore-73003.txt).
- With `ALOE_TEST_GENERAL_ACKS` enabled, the [first](general-73002.txt) and [second](general-73003.txt) traces matched the ordinary builds byte for byte. Bypassing the ordinary ACK shortcuts did not resolve the stall.
- In a diagnostic control I copied the queued input into an application buffer at 6.001 simulated seconds, consumed it, then sent it in order. Both batches completed and passed all drain checks, at [6.598 s](buffer-73002.txt) and [6.010 s](buffer-73003.txt) for the data phase. This changes the application contract and is only a control.

## Memory and timing

The direct process's early and late median RSS was 15.76 and 15.77 MiB. The TSan runtime's was 64.75 and 64.91 MiB. The ASan worker's median RSS rose from 390.29 to 392.39 MiB before it stopped. All recorded post-drain churn checkpoints had zero pending timers, slots and packet loans. The failed batches never reached their final drains. The results cannot establish a clean eight-hour leak check for churn.

The direct workload's interval median p50 moved from 870 to 850 ns and p99 from 1,640 to 1,490 ns. The later intervals ran with fewer concurrent workers. These timings include both endpoints, two fabric steps and application checks. They cannot be compared directly to the stack-only latency benchmarks.

## Next release check

Keep both cases as regression tests. Require correct payloads, normal closes and full resource return while the original application consumes only the bytes it has echoed. Cover stale reordered window advertisements as well as legitimate reopenings. After correcting the behavior, rerun the full soak with all four workers present for eight hours. Physical NIC validation is still separate.
