# Aloe overnight soak | PASSED

Revision `ec056456801fa43a67221cfdca9429eddb6e2a7e`. All traffic stays in memory.

Started 2026-12-29T00:39:19+03:00. Target finish 2026-12-29T00:41:19+03:00. Last update 2026-12-29T00:41:20+03:00. Elapsed 0.034 h.

All monitored workloads completed and the checks below passed. The sanitizer and resource checks cover the exercised paths. Memory trends and timing changes are observations for review.

## Continuous processes

| Workload | Status | Seconds | Echoes or sessions | Verified GiB | Opened | Closed | Drains |
|---|---|---:|---:|---:|---:|---:|---:|
| [direct](direct.csv) | passed | 120.0 | 115,276,800 | 6.871 | 1 | 1 | 1 |
| [churn](churn.csv) | passed | 120.0 | 1,013,656 | 23.663 | 1,013,656 | 1,013,656 | 71,135 |
| [asan](asan.csv) | passed | 120.0 | 66,747 | 1.558 | 66,747 | 66,747 | 4,684 |
| [runtime](runtime.csv) | passed | 120.7 | 2,376,235 | 0.142 | 3,480 | 3,480 | at exit |

Each verified GiB counts returned application bytes once. Direct and runtime count 64-byte round trips. Churn and asan count completed TCP sessions with varying payloads.

## Stability

| Workload | Early median /s | Late median /s | Change | Early RSS MiB | Late RSS MiB | Peak MiB | RSS slope MiB/h |
|---|---:|---:|---:|---:|---:|---:|---:|
| direct | 972,697.1 | 952,615.8 | -2.06% | 15.56 | 15.56 | 15.56 | — |
| churn | 8,569.9 | 8,277.2 | -3.41% | 15.60 | 15.60 | 15.65 | — |
| asan | 560.1 | 551.5 | -1.53% | 383.84 | 385.94 | 386.51 | — |
| runtime | 19,523.7 | 19,802.3 | +1.43% | 63.25 | 64.19 | 97.80 | — |

Early and late medians use up to 15 minutes at each end, excluding the first 5 minutes once 30 minutes have elapsed. RSS slope uses least squares after 5 minutes. Short runs have limited trend data. RSS includes allocator and sanitizer memory. See [process samples](memory.csv).

### Direct echo latency

Timed 450,300 of 115,276,800 exchanges. Every 256th exchange measures both stacks, application checks, two fabric steps and queue flushes under concurrent load. These times are separate from the published stack-only benchmarks.

| Interval percentile | Early median ns | Late median ns | Worst interval ns |
|---|---:|---:|---:|
| p50 | 1,007 | 1,036 | 1,051 |
| p99 | 1,768 | 1,793 | 1,833 |
| p99.9 | 2,284 | 2,439 | 2,815 |

![Throughput, memory and latency by elapsed time](trends.svg)

## Recovery and resource checks

| Counter | Release churn | ASan churn |
|---|---:|---:|
| loss | 924,344 | 60,433 |
| dup | 242,946 | 16,054 |
| reorder | 4,533,394 | 298,399 |
| rto_retx | 7,061 | 462 |
| fast_retx | 2,656,729 | 174,817 |
| recoveries | 1,962,748 | 128,886 |
| tail_probes | 1,316,417 | 86,395 |
| zero_probes | 160,699 | 10,460 |
| ooo_held | 13,938,075 | 916,230 |
| blocked | 92,614,974 | 6,062,269 |
| timers_fired | 4,445,282 | 291,785 |
| no_slot | 2 | 0 |
| no_node | 0 | 0 |
| pending_timers | 0 | 0 |
| slots | 0 | 0 |
| loans | 0 | 0 |

Churn reuses both stacks with 1, 8, 16 or 32 connections, varying messages from 1 to 131,071 bytes. Four of every five batches use loss, delay, jitter, duplication and reordering in both directions during data transfer. Some readers pause for 350 or 500 simulated milliseconds. The virtual clock advances in 1 ms steps and jumps past TIME_WAIT after close. The churn configuration uses a 2 s TIME_WAIT and a 12-segment receive cap.

Blocked counts include repeated send attempts. no_slot counts packets refused at the receive cap. no_node counts receive node shortages. The harness checks content and order, normal closes, unused send and receive nodes, reserves, slots, timers, events, TX queues and loans at each drain. It also acquires every fabric packet at the first drain and every 256 drains thereafter.

Under ThreadSanitizer, two server shards handled 76,060,352 and 76,018,688 bytes. Eight client tasks use one shard. Two keep their connections, six reconnect every 512 replies. The least active client completed 296,051 replies. There were 37,133 deadline settings and 0 credit retries. The server checks the selected queue, and the client compares every echoed byte.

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
