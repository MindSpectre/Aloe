# Aloe TCP preflight | PASSED

Revision `379712aac09a669a002ac49e8c27d7c3b0bb7e1b`. All traffic stays in memory.

Started 2026-12-27T02:35:38+03:00. Target finish 2026-12-27T02:36:38+03:00. Last update 2026-12-27T02:36:39+03:00. Elapsed 0.017 h.

All monitored workloads completed and the checks below passed. The sanitizer and resource checks cover the exercised paths. Memory trends and timing changes are observations for review.

## Continuous processes

| Workload | Status | Seconds | Echoes or sessions | Verified GiB | Opened | Closed | Drains |
|---|---|---:|---:|---:|---:|---:|---:|
| [direct](direct.csv) | passed | 60.0 | 17,059,840 | 1.017 | 1 | 1 | 1 |
| [churn](churn.csv) | passed | 60.0 | 347,440 | 8.111 | 347,440 | 347,440 | 24,383 |
| [asan](asan.csv) | passed | 60.0 | 24,063 | 0.562 | 24,063 | 24,063 | 1,690 |
| [runtime](runtime.csv) | passed | 60.7 | 794,250 | 0.047 | 1,099 | 1,099 | at exit |

Each verified GiB counts returned application bytes once. Direct and runtime count 64-byte round trips. Churn and asan count completed TCP sessions with varying payloads.

## Stability

| Workload | Early median /s | Late median /s | Change | Early RSS MiB | Late RSS MiB | Peak MiB | RSS slope MiB/h |
|---|---:|---:|---:|---:|---:|---:|---:|
| direct | 284,591.5 | 284,605.9 | +0.01% | 8.81 | 15.21 | 15.21 | — |
| churn | 5,770.1 | 5,834.4 | +1.12% | 7.88 | 15.76 | 15.81 | — |
| asan | 396.6 | 410.1 | +3.41% | 192.25 | 384.20 | 384.58 | — |
| runtime | 12,904.7 | 11,912.8 | -7.69% | 47.92 | 62.88 | 96.00 | — |

Early and late medians use up to 15 minutes at each end, excluding the first 5 minutes once 30 minutes have elapsed. RSS slope uses least squares after 5 minutes. Short runs have limited trend data. RSS includes allocator and sanitizer memory. See [process samples](memory.csv).

### Direct echo latency

Timed 66,640 of 17,059,840 exchanges. Every 256th exchange measures both stacks, application checks, two fabric steps and queue flushes under concurrent load. These times are separate from the published stack-only benchmarks.

| Interval percentile | Early median ns | Late median ns | Worst interval ns |
|---|---:|---:|---:|
| p50 | 1,815 | 1,805 | 1,830 |
| p99 | 2,165 | 2,140 | 2,210 |
| p99.9 | 8,085 | 1,417,490 | 2,827,081 |

![Throughput, memory and latency by elapsed time](trends.svg)

## Recovery and resource checks

| Counter | Release churn | ASan churn |
|---|---:|---:|
| loss | 315,821 | 21,609 |
| dup | 83,278 | 5,815 |
| reorder | 1,554,833 | 107,672 |
| rto_retx | 2,420 | 194 |
| fast_retx | 909,521 | 62,770 |
| recoveries | 671,636 | 46,258 |
| tail_probes | 451,149 | 31,055 |
| zero_probes | 55,088 | 3,759 |
| ooo_held | 4,778,667 | 330,277 |
| blocked | 31,750,476 | 2,184,765 |
| timers_fired | 1,523,185 | 105,050 |
| no_slot | 0 | 0 |
| no_node | 0 | 0 |
| pending_timers | 0 | 0 |
| slots | 0 | 0 |
| loans | 0 | 0 |

Churn reuses both stacks with 1, 8, 16 or 32 connections, varying messages from 1 to 131,071 bytes. Four of every five batches use loss, delay, jitter, duplication and reordering in both directions during data transfer. Some readers pause for 350 or 500 simulated milliseconds. The virtual clock advances in 1 ms steps and jumps past TIME_WAIT after close. The churn configuration uses a 2 s TIME_WAIT and a 12-segment receive cap.

Blocked counts include repeated send attempts. no_slot counts packets refused at the receive cap. no_node counts receive node shortages. The harness checks content and order, normal closes, unused send and receive nodes, reserves, slots, timers, events, TX queues and loans at each drain. It also acquires every fabric packet at the first drain and every 256 drains thereafter.

Under ThreadSanitizer, two server shards handled 25,151,360 and 25,680,640 bytes. Eight client tasks use one shard. Two keep their connections, six reconnect every 512 replies. The least active client completed 91,738 replies. There were 12,414 deadline settings and 0 credit retries. The server checks the selected queue, and the client compares every echoed byte.

## Repeated checks

| Suite | Invocations | Passed cases or trials | Failed invocations |
|---|---:|---:|---:|
| Unit.Runtime | 1 | 147 | 0 |
| Unit.Runtime.Threads | 1 | 7 | 0 |
| Integration.Tcp.Ring | 1 | 4 | 0 |
| Integration.Runtime.Ring | 1 | 1 | 0 |
| Unit.Loop | 1 | 15 | 0 |
| Unit.Tcp | 1 | 1,586 | 0 |
| direct-asan | 1 | 1 | 0 |

Each two-minute cycle runs the runtime, TCP and loop unit suites, DPDK virtual ring tests, and a short direct echo under emulated checksum offload. Runtime.Threads uses TSan. Other repeated checks use ASan, UBSan and leak detection. Unit test order varies by recorded seed. Virtual rings run without PCI devices or hugepages.

## Reproduction and scope

The [run manifest](status.json) records arguments, sanitizers, elapsed times and exit results. [Supplementary results](checks.csv) include seeds and log names. See [brick harness](../../soak.cpp), [runtime harness](../../runtime.cpp), and [supervisor](../../run.py). A churn failure reports the batch number, accepted as an optional final argument to replay the impairment sequence from that batch. Live scheduling and initial TCP sequence numbers can differ.

The two brick programs use release and ASan/UBSan builds with software and emulated-offload checksums respectively. The sanitizer harness translation units use -O1 with the preset-instrumented libraries. The runtime uses live shard threads and TSan. This covers in-memory operation on one host. Physical NIC behavior, real-link timing and Linux netem comparisons remain separate.
