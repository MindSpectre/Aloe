#!/usr/bin/env python3
"""Score a complete release run against a fixed machine reference worth 100 points."""

import argparse
import json
import math
from pathlib import Path
import statistics
import sys

REFERENCE = Path(__file__).resolve().parents[1] / "docs/benchmarks/results/machine-v1.json"
GROUPS = {
    "Compute": ("integer",),
    "Copy": ("copy_64B", "copy_1448B"),
    "Lookup": ("chase_16KiB", "chase_512KiB", "chase_128MiB"),
    "Handoff": ("ping_pong",),
}


def load(path):
    report = json.loads(path.read_text(encoding="utf-8"))
    context = report["context"]
    if context["aloe_machine"] != "1" or context["build"] != "Release":
        raise ValueError(f"{path} needs a version 1 Release run")
    samples = {name: {} for names in GROUPS.values() for name in names}
    for row in report["benchmarks"]:
        if row.get("error_occurred") or row.get("skipped"):
            raise ValueError(f"{path} contains a failed benchmark")
        if row["run_type"] == "aggregate":
            continue
        name = row["run_name"].split("/")[0]
        if name not in samples or row["run_type"] != "iteration" or not row["run_name"].endswith("/real_time"):
            raise ValueError(f"{path} contains an unexpected benchmark {row['run_name']}")
        times = (row["real_time"], row["cpu_time"])
        if (row["time_unit"] != "ns" or row["iterations"] <= 0
                or any(type(t) not in (float, int) or not math.isfinite(t) or t <= 0 for t in times)):
            raise ValueError(f"{path} has invalid timings for {name}")
        index = row["repetition_index"]
        if index in samples[name]:
            raise ValueError(f"{path} repeats {name} sample {index}")
        samples[name][index] = times
    medians = {}
    for name, values in samples.items():
        if set(values) != set(range(7)):
            raise ValueError(f"{path} needs all seven repetitions of {name}")
        elapsed = [wall for wall, cpu in values.values()]
        medians[name] = statistics.median(elapsed)
        cv = statistics.stdev(elapsed) / statistics.mean(elapsed)
        off_cpu = statistics.median(1 - cpu / wall for wall, cpu in values.values())
        if off_cpu > 0.05:
            print(f"warning: {path} {name} spent {off_cpu:.1%} off CPU (median). Repeat on idle cores.", file=sys.stderr)
        if cv > 0.05:
            print(f"warning: {path} {name} varies by {cv:.1%} (CV). Repeat on idle cores.", file=sys.stderr)
    return context, medians


def describe(context):
    return ", ".join(context.get(k, "unknown") for k in ("cpu_model", "cpu_pair", "governor", "compiler"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", nargs="?", type=Path, default=REFERENCE)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    try:
        baseline, before = load(args.reference)
        candidate, after = load(args.candidate)
    except (OSError, ValueError, TypeError, KeyError, AttributeError, OverflowError) as error:
        parser.error(str(error))

    print("Reference  " + describe(baseline))
    print("Candidate  " + describe(candidate))
    if baseline.get("compiler") != candidate.get("compiler"):
        print("warning: different compilers can change the measured work", file=sys.stderr)
    print(f"\n{'Group':<10} {'Operation':<15} {'Ref ns/op':>11} {'Run ns/op':>11} {'Speed':>8} {'Score':>8}")
    groups = []
    for group, names in GROUPS.items():
        ratios = []
        for name in names:
            ratio = before[name] / after[name]
            ratios.append(ratio)
            print(f"{group:<10} {name:<15} {before[name]:11.3f} {after[name]:11.3f} {ratio:7.3f}x {100*ratio:8.1f}")
        groups.append(statistics.geometric_mean(ratios))
    print(f"\nOverall score {100 * statistics.geometric_mean(groups):.1f}  (reference 100)")
    print("Use individual ratios for matching operations. Measure end-to-end latency separately.")


if __name__ == "__main__":
    main()
