import csv
import json
import statistics as stats
import sys
from pathlib import Path

from trends import chart


def rows(path):
    if not path.exists():
        return []
    with path.open() as f:
        return [r for r in csv.DictReader(f) if None not in r.values()]


def render(out):
    x = json.loads((out / "status.json").read_text())
    mem = rows(out / "memory.csv")
    checks = rows(out / "checks.csv")
    series = {k: rows(out / (k + ".csv")) for k in x["workloads"]}
    lines = []
    add = lines.append
    fmt = lambda v: f"{int(v):,}"
    add("# Aloe overnight soak | " + x["result"])
    add("")
    add("Revision `" + x["revision"] + "`. All traffic stays in memory.")
    add("")
    add(
        f"Started {x['start']}. Target finish {x['target_end']}. Last update {x['updated']}. Elapsed {x['elapsed'] / 3600:.3f} h."
    )
    add("")
    if x["result"] == "RUNNING":
        add(
            "**In progress.** A final verdict requires normal shutdown, clean pool and timer checks, sanitizer exits and completion of every test group."
        )
    if x["errors"]:
        add(f"**{len(x['errors'])} failures or interruptions recorded.**")
        for error in x["errors"][:20]:
            add(f"- At {error['t']:.1f} seconds, {error['msg']}")
    if x["result"] == "PASSED":
        add(
            "All monitored workloads completed and the checks below passed. The sanitizer and resource checks cover the exercised paths. Memory trends and timing changes are observations for review."
        )
    add("")
    add("## Continuous processes")
    add("")
    add("| Workload | Status | Seconds | Echoes or sessions | Verified GiB | Opened | Closed | Drains |")
    add("|---|---|---:|---:|---:|---:|---:|---:|")
    notes = []
    for k, data in series.items():
        if not data:
            continue
        r = data[-1]
        add(
            f"| [{k}]({k}.csv) | {x['workers'][k]['status']} | {float(r['elapsed']):,.1f} | {fmt(r['exchanges'])} | {int(r['echo_bytes']) / 2**30:,.3f} | {fmt(r['opened'])} | {fmt(r['closed'])} | {fmt(r['drains']) if 'drains' in r else 'at exit'} |"
        )
    add("")
    add(
        "Each verified GiB counts returned application bytes once. Direct and runtime count 64-byte round trips. Churn and asan count completed TCP sessions with varying payloads."
    )
    add("")
    add("## Stability")
    add("")
    add(
        "| Workload | Early median /s | Late median /s | Change | Early RSS MiB | Late RSS MiB | Peak MiB | RSS slope MiB/h |"
    )
    add("|---|---:|---:|---:|---:|---:|---:|---:|")

    def periods(pairs):
        if not pairs:
            return None
        data = [p for p in pairs if p[0] >= 300] if x["elapsed"] >= 1800 else pairs
        if len(data) < 2:
            return None
        width = min(900, max(1, (data[-1][0] - data[0][0]) / 3))
        return (
            stats.median(v for t, v in data if t <= data[0][0] + width),
            stats.median(v for t, v in data if t >= data[-1][0] - width),
        )

    for k, data in series.items():
        resident = [(float(r["elapsed"]), int(r["rss_kib"]) / 1024) for r in mem if r["worker"] == k]
        samples = [(float(r["elapsed"]), float(r["rate"])) for r in data if r["final"] == "0"]
        speeds, rm = periods(samples), periods(resident)
        if speeds is None or rm is None:
            continue
        before, after = speeds
        diff = (after / before - 1) * 100 if before else 0
        fit = [(t / 3600, v) for t, v in resident if t >= 300]
        slope = stats.linear_regression(*zip(*fit)).slope if len(fit) > 30 else None
        slope_str = f"{slope:+.3f}" if slope is not None else "—"
        peak = max(int(r["peak_kib"]) / 1024 for r in mem if r["worker"] == k)
        add(
            f"| {k} | {before:,.1f} | {after:,.1f} | {diff:+.2f}% | {rm[0]:.2f} | {rm[1]:.2f} | {peak:.2f} | {slope_str} |"
        )
        if x["elapsed"] >= 1800:
            if diff < -10:
                notes.append(
                    f"{k} throughput fell {abs(diff):.1f}%. Check other machine activity and time series."
                )
            if rm[1] - rm[0] > 8:
                notes.append(
                    f"{k} median RSS grew by {rm[1] - rm[0]:.1f} MiB. Investigate allocator and sanitizer retention alongside pool counts."
                )
    add("")
    add(
        "Early and late medians use up to 15 minutes at each end, excluding the first 5 minutes once 30 minutes have elapsed. RSS slope uses least squares after 5 minutes. Short runs have limited trend data. RSS includes allocator and sanitizer memory. See [process samples](memory.csv)."
    )
    add("")
    direct = series["direct"]
    if direct:
        add("### Direct echo latency")
        add("")
        add(
            f"Timed {fmt(sum(int(r['samples']) for r in direct))} of {fmt(direct[-1]['exchanges'])} exchanges. Every 256th exchange measures both stacks, application checks, two fabric steps and queue flushes under concurrent load. These times are separate from the published stack-only benchmarks."
        )
        add("")
        add("| Interval percentile | Early median ns | Late median ns | Worst interval ns |")
        add("|---|---:|---:|---:|")
        for label, key in [("p50", "p50_ns"), ("p99", "p99_ns"), ("p99.9", "p999_ns")]:
            values = [
                (float(r["elapsed"]), int(r[key]))
                for r in direct
                if int(r["samples"]) and r["final"] == "0"
            ]
            pair = periods(values)
            if not pair:
                continue
            a, b = pair
            add(f"| {label} | {a:,.0f} | {b:,.0f} | {max(v for t, v in values):,} |")
            if x["elapsed"] >= 1800 and b > 1.2 * a:
                notes.append(
                    f"{label} interval median increased by {(b / a - 1) * 100:.1f}%. Inspect CPU contention before attributing the shift to TCP."
                )
    if notes:
        add("")
        add("### Observations to review")
        add("")
        for n in notes:
            add("- " + n)
    add("")
    if chart(out, series, mem, x["elapsed"]):
        add("![Throughput, memory and latency by elapsed time](trends.svg)")
        add("")
    add("## Recovery and resource checks")
    add("")
    add("| Counter | Release churn | ASan churn |")
    add("|---|---:|---:|")
    for key in (
        "loss",
        "dup",
        "reorder",
        "rto_retx",
        "fast_retx",
        "recoveries",
        "tail_probes",
        "zero_probes",
        "ooo_held",
        "blocked",
        "timers_fired",
        "no_slot",
        "no_node",
        "pending_timers",
        "slots",
        "loans",
    ):
        add(
            "| "
            + key
            + " | "
            + " | ".join(fmt(series[k][-1][key]) if series[k] else "—" for k in ["churn", "asan"])
            + " |"
        )
    add("")
    add(
        "Churn reuses both stacks with 1, 8, 16 or 32 connections, varying messages from 1 to 131,071 bytes. Four of every five batches use loss, delay, jitter, duplication and reordering in both directions during data transfer. Some readers pause for 350 or 500 simulated milliseconds. The virtual clock advances in 1 ms steps and jumps past TIME_WAIT after close. The churn configuration uses a 2 s TIME_WAIT and a 12-segment receive cap."
    )
    add("")
    add(
        "Blocked counts include repeated send attempts. no_slot counts packets refused at the receive cap. no_node counts receive node shortages. The harness checks content and order, normal closes, unused send and receive nodes, reserves, slots, timers, events, TX queues and loans at each drain. It also acquires every fabric packet at the first drain and every 256 drains thereafter."
    )
    add("")
    if series["runtime"]:
        r = series["runtime"][-1]
        add(
            f"Under ThreadSanitizer, two server shards handled {fmt(r['shard0_bytes'])} and {fmt(r['shard1_bytes'])} bytes. Eight client tasks use one shard. Two keep their connections, six reconnect every 512 replies. The least active client completed {fmt(r['min_per_client'])} replies. There were {fmt(r['deadlines'])} deadline settings and {fmt(r['credit_retries'])} credit retries. The server checks the selected queue, and the client compares every echoed byte."
        )
        add("")
    add("## Repeated checks")
    add("")
    add("| Suite | Invocations | Passed cases or trials | Failed invocations |")
    add("|---|---:|---:|---:|")
    for tag in x["suites"]:
        group = [r for r in checks if r["suite"] == tag]
        add(
            f"| {tag} | {len(group)} | {fmt(sum(int(r['cases']) for r in group if int(r['passed'])))} | {sum(r['passed'] == '0' for r in group)} |"
        )
    add("")
    add(
        "Each two-minute cycle runs the runtime, TCP and loop unit suites, DPDK virtual ring tests, and a short direct echo under emulated checksum offload. Runtime.Threads uses TSan. Other repeated checks use ASan, UBSan and leak detection. Unit test order varies by recorded seed. Virtual rings run without PCI devices or hugepages."
    )
    add("")
    add("## Reproduction and scope")
    add("")
    add(
        "The [run manifest](status.json) records arguments, sanitizers, elapsed times and exit results. [Supplementary results](checks.csv) include seeds and log names. See [brick harness](../soak.cpp), [runtime harness](../runtime.cpp), and [supervisor](../run.py). A churn failure reports the batch number, accepted as an optional final argument to replay the impairment sequence from that batch. Live scheduling and initial TCP sequence numbers can differ."
    )
    add("")
    add(
        "The two brick programs use release and ASan/UBSan builds with software and emulated-offload checksums respectively. The sanitizer harness translation units use -O1 with the preset-instrumented libraries. The runtime uses live shard threads and TSan. This covers in-memory operation on one host. Physical NIC behavior, real-link timing and Linux netem comparisons remain separate."
    )
    tmp = out / "REPORT.tmp"
    tmp.write_text("\n".join(lines) + "\n")
    tmp.replace(out / "REPORT.md")


if __name__ == "__main__":
    render(Path(sys.argv[1]))
