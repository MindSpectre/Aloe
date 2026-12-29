# Eight-hour TCP soak · 29 December 2026

**Passed.** Both workers that stalled in the [original run][failure] started at batch zero and
passed the same failure points. All four workers ran for eight hours and shut down cleanly.
The run started at 00:41:38 and ended at 08:41:39 Moscow time. The [tested revision][tested]
used the stack from [`c33b050`][base], including the [window reopening fix][fix].

## Replaying the two stalls

In the original echo loop the server consumes only the bytes it can send back. An out-of-order
ACK could close the send window at a sequence number that later fell beyond the server's
receive window. When both windows closed, every reply to a probe looked stale. The fix lets
the server accept a current reply after a successful probe. The peer must still advertise space.

| Workload | Seed | Previously stalled batch | Last completed batch | Bytes verified in the replayed batch |
|---|---:|---:|---:|---:|
| Release, software checksums | 73002 | 8,263,138 | 17,109,005 | 448,295 |
| ASan/UBSan, emulated checksum offload | 73003 | 1,103,974 | 1,107,882 | 426,614 |

Before the soak, [eight individual replays](results/2026-12-29-tcp-soak/replays.csv)
covered both seeds in both builds and checksum modes. Each closed all 16 connections.
A [two-minute preflight][trial] also passed. The counts below exclude those checks.

## Continuous workloads

| Worker | Verified work | Connections closed | Change in median rate |
|---|---:|---:|---:|
| Release direct echo | 24,746,285,056 round trips | 1 | −0.83% |
| Release connection churn | 243,803,316 sessions | 243,803,316 | −0.62% |
| ASan/UBSan connection churn | 15,787,315 sessions | 15,787,315 | −2.03% |
| TSan runtime echo | 542,455,577 round trips | 793,284 | −3.69% |

The [worker results](results/2026-12-29-tcp-soak/workers.csv) count 64-byte echoes for direct
and runtime. The two churn workers opened 1, 8, 16 or 32 connections per batch and checked payloads
from 1 to 131,071 bytes. Four out of five batches introduced packet loss, duplication, delay,
jitter and reordering. Both workers also paused selected readers to exercise flow control.

The [independent audit][audit] checked the expected session and byte totals at every churn
checkpoint. All connections closed. No packet loans, occupied connection slots or pending
timers remained at shutdown. No sanitizer reported an error. All 240 cycles of the
[seven supplementary checks](results/2026-12-29-tcp-soak/checks.csv) passed, covering
422,400 GoogleTest case executions and 240 short ASan echo trials.

## Timing and scope

The table compares the first 15 minutes after a five-minute warm-up with the last 15 minutes
of periodic samples. Direct echo sampled every 256th exchange. The median interval p99 moved
from 1,963 ns to 1,984 ns. The worst interval p99.9 was 5,691 ns. These timings include both
endpoints, application checks and the in-memory fabric while the other workloads ran.

![Throughput, resident memory and direct echo latency over eight hours](results/2026-12-29-tcp-soak/trends.svg)

The continuous workers ran on one host using the fabric. The supplementary DPDK ring tests
used virtual devices with `--no-pci` and `--no-huge`. The host had zero reserved hugepages.
Physical NIC behavior and wire latency remain outside this test. The runtime recorded zero
credit retries, so the run provides no sustained coverage of that path.

## Reproduction and evidence

The [archive][archive] includes the [full report][report], manifests, raw checkpoints,
diagnostics and audit script. To verify the saved results from a clean checkout of the
[experiment branch][harness], run the following commands from the repository root.

```sh
cd experiments/tcp-soak/2026-12-29
python3 audit.py trial-ec05645 120
python3 audit.py overnight-ec05645 28800
```

The [driver instructions][harness] cover the two replays and the full eight-hour run.

[failure]: https://github.com/MindSpectre/Aloe/blob/bffd92ed41216c82c570ca7f5ae6d5467efc15bd/experiments/tcp-soak/analysis/FINDINGS.md
[tested]: https://github.com/MindSpectre/Aloe/commit/ec056456801fa43a67221cfdca9429eddb6e2a7e
[base]: https://github.com/MindSpectre/Aloe/commit/c33b0503093a882680d2303d95aa453f977a9830
[fix]: https://github.com/MindSpectre/Aloe/pull/103
[trial]: https://github.com/MindSpectre/Aloe/blob/bffd92ed41216c82c570ca7f5ae6d5467efc15bd/experiments/tcp-soak/2026-12-29/trial-ec05645/REPORT.md
[audit]: https://github.com/MindSpectre/Aloe/blob/bffd92ed41216c82c570ca7f5ae6d5467efc15bd/experiments/tcp-soak/2026-12-29/audit.txt
[archive]: https://github.com/MindSpectre/Aloe/tree/bffd92ed41216c82c570ca7f5ae6d5467efc15bd/experiments/tcp-soak/2026-12-29
[report]: https://github.com/MindSpectre/Aloe/blob/bffd92ed41216c82c570ca7f5ae6d5467efc15bd/experiments/tcp-soak/2026-12-29/overnight-ec05645/REPORT.md
[harness]: https://github.com/MindSpectre/Aloe/tree/bffd92ed41216c82c570ca7f5ae6d5467efc15bd/experiments/tcp-soak
