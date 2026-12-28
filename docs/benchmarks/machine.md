# Comparing machines

Run these seven microbenchmarks before a soak to see which operations differ between hosts.
They exercise one or two pinned cores. The binary links Google Benchmark and the system
thread library and runs without the Aloe stack, DPDK, a NIC, root or reserved hugepages.

## Run and compare

Use the same release binary on both Linux x86-64 hosts when possible. Otherwise use the same
source, compiler, optimization flags and libraries. Run on idle cores with the same power
policy and similar thermal conditions. Stop other benchmarks first.

```bash
cmake --preset release
cmake --build --preset release --target Aloe.Benchmarks.Machine
build/release/benchmarks/machine/machine --benchmark_out=build/machine.json --benchmark_out_format=json
python3 scripts/compare-machine.py build/machine.json
```

The last command uses the [version 1 reference](results/machine-v1.json). To make one of your
own hosts worth 100 points, keep its JSON and pass it first on every comparison.

```bash
python3 scripts/compare-machine.py host-a.json host-b.json
```

The benchmark picks the lowest allowed logical CPU and the next one on a different physical
core. Linux must expose the sibling lists in sysfs. Use `lscpu -e=CPU,CORE,SOCKET,NODE,MAXMHZ`
to choose a comparable pair. For example, prefix the binary with `taskset -c 2,3` to use
cores 2 and 3 if they are distinct. Match the kind of core used for the stack and the placement
of its peer. Moving across sockets, NUMA nodes or shared caches can change the handoff substantially.
The JSON records the pair, CPU model, compiler, kernel, governor and all seven samples per operation.

## What one operation means

| Group | Test | Timed work |
|---|---|---|
| Compute | `integer` | A chain of 32 dependent 64-bit multiply, rotate and XOR rounds |
| Copy | `copy_64B`, `copy_1448B` | One fixed-size copy between hot, 64-byte-aligned buffers |
| Lookup | `chase_16KiB`, `chase_512KiB`, `chase_128MiB` | One dependent pointer load in a shuffled cycle of 64-byte nodes |
| Handoff | `ping_pong` | One complete request and reply between two spinning cores using one atomic flag |

The lookup sizes are working sets. Whether each fits in cache depends on the host. Setup builds
one cycle with a fixed seed. Each batch traverses the entire cycle and counts one operation per load.
The copies measure sustained hot-buffer throughput expressed as time per copy. A handoff includes
both directions. Only the caller measures time, so the two CPUs need no synchronized clocks.

Google Benchmark warms up each test for 50 ms and calibrates an iteration count for at least
100 ms of work. The comparison takes the median of seven wall-time averages in ns/op.
These are batch measurements. They cannot give per-packet p99 or p99.9. Keep the individual
repetitions in the JSON. A filtered run, a dry run or a debug build cannot be scored.

The comparison warns when the sample standard deviation exceeds 5% of the mean or the median
fraction of elapsed time spent off CPU exceeds 5%. The latter uses the calling thread's CPU
time and cannot detect every interruption on its peer. Rerun noisy tests and check that the
relative ordering repeats across several complete runs. A quiet run can still be limited by
frequency scaling, a busy SMT sibling or shared memory bandwidth.

## Reading the score

Each row scores `100 × reference ns/op ÷ candidate ns/op`. Within each group the ratios are
combined by geometric mean. The overall score is 100 times the geometric mean of the four
group ratios. Each group therefore carries one quarter of the weight. Keep the same reference
and suite version when comparing scores.

A score of 300 versus 150 means twice the speed for the selected mix. A specific latency
prediction needs the fraction of the path that benefits. For example, if 600 ns of a 1,000 ns
path is serial CPU work and the compute ratio is 2×, holding everything else fixed gives
`600 / 2 + 400 = 700 ns`. The benchmark cannot determine that fraction. NIC, wire, queueing,
interrupts and scheduling can dominate real traffic. Verify the prediction with
[tick-to-trade](tick-to-trade.md) or the application itself.

## Version 1 reference, 28 December 2026

The [100-point run](results/machine-v1.json) used an AMD Ryzen AI 7 445 on logical CPUs 0 and 1,
Clang 22.1.8, Google Benchmark 1.9.5 and the release preset. SMT and frequency scaling were on.
The machine was lightly loaded after the builds finished. The JSON retains the trailing load
averages, which include earlier compilation. The hostname was removed.

| Operation | Reference median (ns/op) |
|---|---:|
| Integer chain | 48.270 |
| Hot copy, 64 B | 0.629 |
| Hot copy, 1,448 B | 6.396 |
| Lookup, 16 KiB | 0.864 |
| Lookup, 512 KiB | 3.445 |
| Lookup, 128 MiB | 120.496 |
| Cross-core round trip | 81.283 |

Of [three low-load runs](results/machine-v1-runs.csv) on CPUs 0 and 1, the second was the first to clear both warning thresholds. It became the reference.
The other two scored 99.8 and 96.2. The first had 5.8% variation in the 64-byte copy. The last
had a 96.179 ns handoff despite almost identical integer and lookup times. Treat a few points
of difference as inconclusive until the individual measurements repeat.

On the same machine, prefixing the command with `taskset -c 2,3` gave scores of 73.1 and 76.0.
The integer chain scored 72.1 and 72.2, while the 128 MiB lookup scored 89.4 and 89.1.
Both runs flagged the 64-byte copy at 17.7% variation. The different ratios illustrate why
core selection matters and why scaling all TCP timings by one number can mislead.
