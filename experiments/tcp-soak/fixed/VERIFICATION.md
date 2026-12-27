# TCP window reopening verification · 27 December 2026

**Passed.** Both original stalls reproduced before the fix. Both completed under sustained load with the fix, with correct echo data, graceful closes, and full resource return. All times are Moscow time.

The [experiment](EXPERIMENT) at `602367b` includes [fix `379712a`](REVISION). The two trees match outside the experiment directory. The [binaries and scripts](harness.sha256) in the running 3 h 20 min soak matched the prepared build byte for byte. The additional checks included a [one-minute preflight](preflight602367b/REPORT.md) and a [fresh three-hour ASan/UBSan run](later/status.json) starting at batch 1,000,000.

## Original stalls

| Seed | Failing batch | Stalled flow before fix | Full batch echoed after fix | Continuous run that crossed it |
|---|---:|---|---:|---|
| 73002 | 8,263,138 | Flow 13 at 99,188 of 131,071 bytes | 448,295 bytes | Release from batch 0 |
| 73003 | 1,103,974 | Flow 1 at 72,762 of 131,071 bytes | 426,614 bytes | ASan/UBSan from batch 1,000,000 |

With the same echo loop, [all four pre-fix replays](replays/baseline.csv) on `e62af67` failed at the expected completion check. [All 12 fixed replays](replays/fixed.csv) closed all 16 connections and returned every resource. These covered release, ASan/UBSan and the general ACK path, each with software and emulated offload checksums. All ten window tests passed in both [Clang](debug-regressions.txt) and [GCC](gcc-debug-regressions.txt) debug builds.

## Continuous runs

The four standard workers and the extra sanitizer run starting at batch 600,000 ran from 02:21 to 05:41. The additional three-hour worker ran from 02:37 to 05:37. Each row is a separate process. ASan ranges overlap and the counts should stay separate. Batch numbers are inclusive.

| Workload | Duration | Completed batches | Verified exchanges or sessions | Closed connections | Zero-window probes |
|---|---|---:|---:|---:|---:|
| [Release direct echo](window-fix/direct.csv) | 3 h 20 min | — | 7,099,705,344 | 1 | — |
| [TSan runtime echo](window-fix/runtime.csv) | 3 h 20 min | — | 316,544,072 | 462,834 | — |
| [Release churn](window-fix/churn.csv) | 3 h 20 min | 0–10,389,519 | 148,050,660 | 148,050,660 | 23,410,113 |
| [ASan/UBSan churn](window-fix/asan.csv) | 3 h 20 min | 0–718,407 | 10,237,314 | 10,237,314 | 1,618,250 |
| [ASan/UBSan churn](offset.csv) | 3 h 20 min | 600,000–1,031,502 | 6,148,900 | 6,148,900 | 972,467 |
| [ASan/UBSan churn](later/asan.csv) | 3 h | 1,000,000–1,655,843 | 9,345,777 | 9,345,777 | 1,477,566 |

Every process exited successfully with empty diagnostic output. See the [standard worker exits](window-fix/status.json), [second ASan exit](offset-exit.json), and [third ASan exit](later/status.json). The harness checked payloads and resource return. At every churn checkpoint, connection counts and payload bytes matched the expected totals. No slots, timers or packet loans remained outstanding.

All [700 supplementary invocations](window-fix/checks.csv) passed across 100 cycles, covering 176,000 GoogleTest case executions and 100 additional short ASan echo trials. The [generated report](window-fix/REPORT.md) includes recovery counts, memory usage and timing.

## Scope

The tests used an in-memory fabric and virtual DPDK rings. The original eight-hour run remains a failed baseline. Continuous runtime credit retries were 0. The one-minute preflight shared CPUs with the longer run and overlapped its worst direct-echo p99.9 interval (2.825 ms). Treat the timings as observations under concurrent load.

The archive uses relative build paths and saves test logs as text files. The extra [ASan worker](offset.csv) ran `bin/soak-asan churn 12000 15 73003 hw 600000`. Its [CPU affinity](affinity.txt) changed during the run. See the [three-hour manifest](later/status.json) for the worker that reached the original ASan stall.
