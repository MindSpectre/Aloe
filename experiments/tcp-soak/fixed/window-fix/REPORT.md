# Aloe TCP soak | PASSED

Revision `379712aac09a669a002ac49e8c27d7c3b0bb7e1b`. All traffic stays in memory.

Started 2026-12-27T02:21:43+03:00. Target finish 2026-12-27T05:41:43+03:00. Last update 2026-12-27T05:41:44+03:00. Elapsed 3.334 h.

All monitored workloads completed and the checks below passed. The sanitizer and resource checks cover the exercised paths. Memory trends and timing changes are observations for review.

## Continuous processes

| Workload | Status | Seconds | Echoes or sessions | Verified GiB | Opened | Closed | Drains |
|---|---|---:|---:|---:|---:|---:|---:|
| [direct](direct.csv) | passed | 12,000.0 | 7,099,705,344 | 423.175 | 1 | 1 | 1 |
| [churn](churn.csv) | passed | 12,000.0 | 148,050,660 | 3,456.188 | 148,050,660 | 148,050,660 | 10,389,520 |
| [asan](asan.csv) | passed | 12,000.0 | 10,237,314 | 238.986 | 10,237,314 | 10,237,314 | 718,408 |
| [runtime](runtime.csv) | passed | 12,000.7 | 316,544,072 | 18.867 | 462,834 | 462,834 | at exit |

Each verified GiB counts returned application bytes once. Direct and runtime count 64-byte round trips. Churn and asan count completed TCP sessions with varying payloads.

## Stability

| Workload | Early median /s | Late median /s | Change | Early RSS MiB | Late RSS MiB | Peak MiB | RSS slope MiB/h |
|---|---:|---:|---:|---:|---:|---:|---:|
| direct | 577,835.5 | 583,803.4 | +1.03% | 15.61 | 15.61 | 15.61 | +0.000 |
| churn | 12,456.0 | 12,400.9 | -0.44% | 15.76 | 15.78 | 15.97 | +0.013 |
| asan | 872.7 | 861.4 | -1.29% | 390.31 | 391.97 | 392.39 | +0.527 |
| runtime | 26,968.1 | 26,983.6 | +0.06% | 64.83 | 65.08 | 96.68 | +0.098 |

Early and late medians use up to 15 minutes at each end, excluding the first 5 minutes once 30 minutes have elapsed. RSS slope uses least squares after 5 minutes. Short runs have limited trend data. RSS includes allocator and sanitizer memory. See [process samples](memory.csv).

### Direct echo latency

Timed 27,733,224 of 7,099,705,344 exchanges. Every 256th exchange measures both stacks, application checks, two fabric steps and queue flushes under concurrent load. These times are separate from the published stack-only benchmarks.

| Interval percentile | Early median ns | Late median ns | Worst interval ns |
|---|---:|---:|---:|
| p50 | 1,790 | 1,770 | 1,820 |
| p99 | 2,040 | 2,020 | 2,110 |
| p99.9 | 5,990 | 5,940 | 2,824,831 |

![Throughput, memory and latency by elapsed time](trends.svg)

## Recovery and resource checks

| Counter | Release churn | ASan churn |
|---|---:|---:|
| loss | 135,229,542 | 9,344,439 |
| dup | 35,434,040 | 2,452,398 |
| reorder | 661,989,742 | 45,777,284 |
| rto_retx | 1,018,244 | 69,800 |
| fast_retx | 387,909,304 | 26,824,869 |
| recoveries | 286,538,044 | 19,808,817 |
| tail_probes | 192,278,840 | 13,296,195 |
| zero_probes | 23,410,113 | 1,618,250 |
| ooo_held | 2,035,554,381 | 140,745,752 |
| blocked | 13,510,332,317 | 933,967,584 |
| timers_fired | 648,920,922 | 44,870,326 |
| no_slot | 106 | 7 |
| no_node | 0 | 0 |
| pending_timers | 0 | 0 |
| slots | 0 | 0 |
| loans | 0 | 0 |

Churn reuses both stacks with 1, 8, 16 or 32 connections, varying messages from 1 to 131,071 bytes. Four of every five batches use loss, delay, jitter, duplication and reordering in both directions during data transfer. Some readers pause for 350 or 500 simulated milliseconds. The virtual clock advances in 1 ms steps and jumps past TIME_WAIT after close. The churn configuration uses a 2 s TIME_WAIT and a 12-segment receive cap.

Blocked counts include repeated send attempts. no_slot counts packets refused at the receive cap. no_node counts receive node shortages. The harness checks content and order, normal closes, unused send and receive nodes, reserves, slots, timers, events, TX queues and loans at each drain. It also acquires every fabric packet at the first drain and every 256 drains thereafter.

Under ThreadSanitizer, two server shards handled 10,127,787,456 and 10,131,033,152 bytes. Eight client tasks use one shard. Two keep their connections, six reconnect every 512 replies. The least active client completed 39,490,911 replies. There were 4,946,006 deadline settings and 0 credit retries. The server checks the selected queue, and the client compares every echoed byte.

## Repeated checks

| Suite | Invocations | Passed cases or trials | Failed invocations |
|---|---:|---:|---:|
| Unit.Runtime | 100 | 14,700 | 0 |
| Unit.Runtime.Threads | 100 | 700 | 0 |
| Integration.Tcp.Ring | 100 | 400 | 0 |
| Integration.Runtime.Ring | 100 | 100 | 0 |
| Unit.Loop | 100 | 1,500 | 0 |
| Unit.Tcp | 100 | 158,600 | 0 |
| direct-asan | 100 | 100 | 0 |

Each two-minute cycle runs the runtime, TCP and loop unit suites, DPDK virtual ring tests, and a short direct echo under emulated checksum offload. Runtime.Threads uses TSan. Other repeated checks use ASan, UBSan and leak detection. Unit test order varies by recorded seed. Virtual rings run without PCI devices or hugepages.

## Reproduction and scope

The [run manifest](status.json) records arguments, sanitizers, elapsed times and exit results. [Supplementary results](checks.csv) include seeds and log names. See [brick harness](../../soak.cpp), [runtime harness](../../runtime.cpp), and [supervisor](../../run.py). A churn failure reports the batch number, accepted as an optional final argument to replay the impairment sequence from that batch. Live scheduling and initial TCP sequence numbers can differ.

The two brick programs use release and ASan/UBSan builds with software and emulated-offload checksums respectively. The sanitizer harness translation units use -O1 with the preset-instrumented libraries. The runtime uses live shard threads and TSan. This covers in-memory operation on one host. Physical NIC behavior, real-link timing and Linux netem comparisons remain separate.
