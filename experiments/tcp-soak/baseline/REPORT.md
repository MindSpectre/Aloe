# Aloe overnight soak | FAILED

Revision `68a0348f8f87877292cc5f25ffe1e42b321242ad` on Ryzen 5 7600X. All traffic stays in memory.

Started 2026-12-26T17:18:14+03:00. Target finish 2026-12-27T01:18:14+03:00. Last update 2026-12-27T01:18:15+03:00. Elapsed 8.000 h.

**2 failures or interruptions recorded.**
- At 7751.4 seconds, churn exit 2 or missing final checks, see churn.err and churn.csv
- At 17207.9 seconds, asan exit 2 or missing final checks, see asan.err and asan.csv

## Continuous processes

| Workload | Status | Seconds | Echoes or sessions | Verified GiB | Opened | Closed | Drains |
|---|---|---:|---:|---:|---:|---:|---:|
| [direct](direct.csv) | passed | 28,800.0 | 33,240,586,240 | 1,981.293 | 1 | 1 | 1 |
| [churn](churn.csv) | failed | 7,740.4 | 117,582,393 | 2,744.918 | 117,582,393 | 117,582,393 | 8,251,396 |
| [asan](asan.csv) | failed | 17,203.8 | 15,728,580 | 367.178 | 15,728,580 | 15,728,580 | 1,103,760 |
| [runtime](runtime.csv) | passed | 28,800.7 | 781,592,352 | 46.587 | 1,143,187 | 1,143,187 | at exit |

Each verified GiB counts returned application bytes once. Direct and runtime count 64-byte round trips. Churn and asan count completed TCP sessions with varying payloads.

## Stability

| Workload | Early median /s | Late median /s | Change | Early RSS MiB | Late RSS MiB | Peak MiB | RSS slope MiB/h |
|---|---:|---:|---:|---:|---:|---:|---:|
| direct | 1,146,263.5 | 1,176,255.8 | +2.62% | 15.76 | 15.77 | 15.77 | +0.001 |
| churn | 15,426.6 | 15,106.5 | -2.07% | 15.71 | 15.72 | 15.92 | +0.016 |
| asan | 926.3 | 922.8 | -0.38% | 390.29 | 392.39 | 392.98 | +0.367 |
| runtime | 27,657.9 | 29,536.2 | +6.79% | 64.75 | 64.91 | 98.07 | +0.017 |

Early and late medians use up to 15 minutes at each end, excluding the first 5 minutes once 30 minutes have elapsed. RSS slope uses least squares after 5 minutes. Short runs have limited trend data. RSS includes allocator and sanitizer memory. See [process samples](memory.csv).

### Direct echo latency

Timed 129,846,040 of 33,240,586,240 exchanges. Every 256th exchange measures both stacks, application checks, two fabric steps and queue flushes under concurrent load. These times are separate from the published stack-only benchmarks.

| Interval percentile | Early median ns | Late median ns | Worst interval ns |
|---|---:|---:|---:|
| p50 | 870 | 850 | 880 |
| p99 | 1,640 | 1,490 | 1,760 |
| p99.9 | 2,490 | 2,180 | 3,680 |

![Throughput, memory and latency by elapsed time](trends.svg)

## Recovery and resource checks

| Counter | Release churn | ASan churn |
|---|---:|---:|
| loss | 107,414,870 | 14,360,813 |
| dup | 28,139,520 | 3,767,584 |
| reorder | 525,752,497 | 70,323,262 |
| rto_retx | 809,178 | 107,085 |
| fast_retx | 308,079,649 | 41,210,910 |
| recoveries | 227,573,304 | 30,435,439 |
| tail_probes | 152,711,387 | 20,430,761 |
| zero_probes | 18,593,186 | 2,486,879 |
| ooo_held | 1,616,641,760 | 216,235,249 |
| blocked | 10,730,582,031 | 1,435,161,801 |
| timers_fired | 515,390,759 | 68,938,917 |
| no_slot | 82 | 9 |
| no_node | 0 | 0 |
| pending_timers | 0 | 0 |
| slots | 0 | 0 |
| loans | 0 | 0 |

Churn reuses both stacks with 1, 8, 16 or 32 connections, varying messages from 1 to 131,071 bytes. Four of every five batches use loss, delay, jitter, duplication and reordering in both directions during data transfer. Some readers pause for 350 or 500 simulated milliseconds. The virtual clock advances in 1 ms steps and jumps past TIME_WAIT after close. The churn configuration uses a 2 s TIME_WAIT and a 12-segment receive cap.

Blocked counts include repeated send attempts. no_slot counts packets refused at the receive cap. no_node counts receive node shortages. The harness checks content and order, normal closes, unused send and receive nodes, reserves, slots, timers, events, TX queues and loans at each drain. It also acquires every fabric packet at the first drain and every 256 drains thereafter.

Under ThreadSanitizer, two server shards handled 25,006,546,432 and 25,015,364,096 bytes. Eight client tasks use one shard. Two keep their connections, six reconnect every 512 replies. The least active client completed 97,545,746 replies. There were 12,212,386 deadline settings and 0 credit retries. The server checks the selected queue, and the client compares every echoed byte.

## Repeated checks

| Suite | Invocations | Passed cases or trials | Failed invocations |
|---|---:|---:|---:|
| Unit.Runtime | 240 | 35,280 | 0 |
| Unit.Runtime.Threads | 240 | 1,680 | 0 |
| Integration.Tcp.Ring | 240 | 960 | 0 |
| Integration.Runtime.Ring | 240 | 240 | 0 |
| Unit.Loop | 240 | 3,600 | 0 |
| Unit.Tcp | 240 | 378,240 | 0 |
| direct-asan | 240 | 240 | 0 |

Each two-minute cycle runs the runtime, TCP and loop unit suites, DPDK virtual ring tests, and a short direct echo under emulated checksum offload. Runtime.Threads uses TSan. Other repeated checks use ASan, UBSan and leak detection. Unit test order varies by recorded seed. Virtual rings run without PCI devices or hugepages.

## Reproduction and scope

The [run manifest](status.json) records arguments, sanitizers, elapsed times and exit results. [Supplementary results](checks.csv) include seeds and log names. See [brick harness](../soak.cpp), [runtime harness](../runtime.cpp), and [supervisor](../run.py). A churn failure reports the batch number, accepted as an optional final argument to replay the impairment sequence from that batch. Live scheduling and initial TCP sequence numbers can differ.

The two brick programs use release and ASan/UBSan builds with software and emulated-offload checksums respectively. The sanitizer harness translation units use -O1 with the preset-instrumented libraries. The runtime uses live shard threads and TSan. This covers in-memory operation on one host. Physical NIC behavior, real-link timing and Linux netem comparisons remain separate.
