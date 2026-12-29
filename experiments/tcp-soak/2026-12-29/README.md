# TCP soak on 29 December 2026

**Passed.** All four workers ran from 00:41:38 to 08:41:39 Moscow time, including shutdown.
The [tested revision](REVISION) was `ec05645`. Its source outside `experiments/tcp-soak`
matches [main at c33b050](https://github.com/MindSpectre/Aloe/commit/c33b0503093a882680d2303d95aa453f977a9830).
The test used an in-memory fabric on one host. The supplementary DPDK ring tests used
`--no-huge` and `--no-pci`. The host had zero reserved hugepages.

| Continuous worker | Seed | Former stall | Last completed batch | Sessions closed |
|---|---:|---:|---:|---:|
| [Release, software checksums](overnight-ec05645/churn.csv) | 73002 | 8,263,138 | 17,109,005 | 243,803,316 |
| [ASan/UBSan, emulated checksum offload](overnight-ec05645/asan.csv) | 73003 | 1,103,974 | 1,107,882 | 15,787,315 |

Both started at batch zero. The first checkpoint after each [former stall](milestones.txt)
has a larger `next_batch` and the expected session and byte totals. The direct worker
verified 24,746,285,056 echoes and the TSan runtime verified 542,455,577. All workers
exited successfully with empty diagnostic streams. Their shutdown checks found no
outstanding loans, occupied slots or pending timers.

- [Full report](overnight-ec05645/REPORT.md), [throughput, memory and latency](overnight-ec05645/trends.svg),
  [manifest and exits](overnight-ec05645/status.json) and [service result](overnight-ec05645.service.txt).
- [240 cycles](overnight-ec05645/checks.csv) passed all 1,680 invocations, comprising
  422,400 GoogleTest case executions and 240 short ASan echo trials.
- [Eight individual replays](replays/summary.csv) and the [two-minute preflight](trial-ec05645/REPORT.md)
  passed before the eight-hour run. Their totals are separate.
- [Independent audit](audit.txt) and [launch checksums](harness.sha256). The checksums include
  the local executables, which are omitted from this archive. The runtime recorded zero
  credit retries. Physical NIC paths and real network timing remain untested here.

## Verify the archive

Run these commands from this directory using Python 3.10 or newer with assertions enabled.

```sh
python3 audit.py trial-ec05645 120
python3 audit.py overnight-ec05645 28800
```

The audit checks session and byte totals at each churn checkpoint using the 36-batch
payload cycle. It also checks progress, final resources, worker exits and all seven suites
in every round. The [reproduction instructions](../README.md) describe live runs.
Use `replays.py` from a fresh prepared build directory to rerun the eight cases.

The preparation step selected executables from Ninja's target graph because stale binaries
from an earlier directory layout shared their names. The [preparation script](../prepare.py)
includes that change. The drivers and supervisor match the tested revision. The archive
shortens local paths, saves logs as text files, normalizes line endings and adjusts links.
The runtime unit suite deliberately exercises startup and task failures. Its first-round
log includes those diagnostics and the final GoogleTest pass count.
