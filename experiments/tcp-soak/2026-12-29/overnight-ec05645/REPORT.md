# Aloe overnight soak | PASSED

Revision `ec056456801fa43a67221cfdca9429eddb6e2a7e`. All traffic stays in memory.

Started 2026-12-29T00:41:38+03:00. Target finish 2026-12-29T08:41:38+03:00. Last update 2026-12-29T08:41:39+03:00. Elapsed 8.000 h.

All monitored workloads completed and the checks below passed. The sanitizer and resource checks cover the exercised paths. Memory trends and timing changes are observations for review.

## Continuous processes

| Workload | Status | Seconds | Echoes or sessions | Verified GiB | Opened | Closed | Drains |
|---|---|---:|---:|---:|---:|---:|---:|
| [direct](direct.csv) | passed | 28,800.0 | 24,746,285,056 | 1,474.994 | 1 | 1 | 1 |
| [churn](churn.csv) | passed | 28,800.0 | 243,803,316 | 5,691.499 | 243,803,316 | 243,803,316 | 17,109,006 |
| [asan](asan.csv) | passed | 28,800.0 | 15,787,315 | 368.549 | 15,787,315 | 15,787,315 | 1,107,883 |
| [runtime](runtime.csv) | passed | 28,800.7 | 542,455,577 | 32.333 | 793,284 | 793,284 | at exit |

Each verified GiB counts returned application bytes once. Direct and runtime count 64-byte round trips. Churn and asan count completed TCP sessions with varying payloads.

## Stability

| Workload | Early median /s | Late median /s | Change | Early RSS MiB | Late RSS MiB | Peak MiB | RSS slope MiB/h |
|---|---:|---:|---:|---:|---:|---:|---:|
| direct | 865,781.9 | 858,556.8 | -0.83% | 15.51 | 15.51 | 15.51 | +0.000 |
| churn | 8,559.2 | 8,505.7 | -0.62% | 15.54 | 15.68 | 15.77 | +0.007 |
| asan | 556.8 | 545.5 | -2.03% | 389.63 | 392.02 | 392.62 | +0.220 |
| runtime | 19,261.0 | 18,550.4 | -3.69% | 64.57 | 65.29 | 99.14 | +0.050 |

Early and late medians use up to 15 minutes at each end, excluding the first 5 minutes once 30 minutes have elapsed. RSS slope uses least squares after 5 minutes. Short runs have limited trend data. RSS includes allocator and sanitizer memory. See [process samples](memory.csv).

### Direct echo latency

Timed 96,665,176 of 24,746,285,056 exchanges. Every 256th exchange measures both stacks, application checks, two fabric steps and queue flushes under concurrent load. These times are separate from the published stack-only benchmarks.

| Interval percentile | Early median ns | Late median ns | Worst interval ns |
|---|---:|---:|---:|
| p50 | 1,142 | 1,152 | 1,172 |
| p99 | 1,963 | 1,984 | 2,194 |
| p99.9 | 3,076 | 3,046 | 5,691 |

![Throughput, memory and latency by elapsed time](trends.svg)

## Recovery and resource checks

| Counter | Release churn | ASan churn |
|---|---:|---:|
| loss | 222,708,391 | 14,414,685 |
| dup | 58,350,849 | 3,781,718 |
| reorder | 1,090,104,438 | 70,586,268 |
| rto_retx | 1,675,588 | 107,508 |
| fast_retx | 638,791,655 | 41,364,961 |
| recoveries | 471,864,141 | 30,549,339 |
| tail_probes | 316,644,480 | 20,507,394 |
| zero_probes | 38,550,291 | 2,496,100 |
| ooo_held | 3,352,051,209 | 217,043,659 |
| blocked | 22,248,092,760 | 1,440,498,764 |
| timers_fired | 1,068,632,828 | 69,196,914 |
| no_slot | 182 | 9 |
| no_node | 0 | 0 |
| pending_timers | 0 | 0 |
| slots | 0 | 0 |
| loans | 0 | 0 |

Churn reuses both stacks with 1, 8, 16 or 32 connections, varying messages from 1 to 131,071 bytes. Four of every five batches use loss, delay, jitter, duplication and reordering in both directions during data transfer. Some readers pause for 350 or 500 simulated milliseconds. The virtual clock advances in 1 ms steps and jumps past TIME_WAIT after close. The churn configuration uses a 2 s TIME_WAIT and a 12-segment receive cap.

Blocked counts include repeated send attempts. no_slot counts packets refused at the receive cap. no_node counts receive node shortages. The harness checks content and order, normal closes, unused send and receive nodes, reserves, slots, timers, events, TX queues and loans at each drain. It also acquires every fabric packet at the first drain and every 256 drains thereafter.

Under ThreadSanitizer, two server shards handled 17,357,262,080 and 17,359,894,848 bytes. Eight client tasks use one shard. Two keep their connections, six reconnect every 512 replies. The least active client completed 67,687,380 replies. There were 8,475,874 deadline settings and 0 credit retries. The server checks the selected queue, and the client compares every echoed byte.

## Repeated checks

| Suite | Invocations | Passed cases or trials | Failed invocations |
|---|---:|---:|---:|
| Unit.Runtime | 240 | 35,280 | 0 |
| Unit.Runtime.Threads | 240 | 1,680 | 0 |
| Integration.Tcp.Ring | 240 | 960 | 0 |
| Integration.Runtime.Ring | 240 | 240 | 0 |
| Unit.Loop | 240 | 3,600 | 0 |
| Unit.Tcp | 240 | 380,640 | 0 |
| direct-asan | 240 | 240 | 0 |

Each two-minute cycle runs the runtime, TCP and loop unit suites, DPDK virtual ring tests, and a short direct echo under emulated checksum offload. Runtime.Threads uses TSan. Other repeated checks use ASan, UBSan and leak detection. Unit test order varies by recorded seed. Virtual rings run without PCI devices or hugepages.

## Reproduction and scope

The [run manifest](status.json) records arguments, sanitizers, elapsed times and exit results. [Supplementary results](checks.csv) include seeds and log names. See [brick harness](../../soak.cpp), [runtime harness](../../runtime.cpp), and [supervisor](../../run.py). A churn failure reports the batch number, accepted as an optional final argument to replay the impairment sequence from that batch. Live scheduling and initial TCP sequence numbers can differ.

The two brick programs use release and ASan/UBSan builds with software and emulated-offload checksums respectively. The sanitizer harness translation units use -O1 with the preset-instrumented libraries. The runtime uses live shard threads and TSan. This covers in-memory operation on one host. Physical NIC behavior, real-link timing and Linux netem comparisons remain separate.
