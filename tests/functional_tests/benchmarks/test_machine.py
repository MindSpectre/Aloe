"""Check the comparison with controlled timings, independent of host speed."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

COMPARE = Path(__file__).resolve().parents[3] / "scripts" / "compare-machine.py"
CASES = ("integer", "copy_64B", "copy_1448B", "chase_16KiB", "chase_512KiB", "chase_128MiB", "ping_pong")
BINARY = sys.argv.pop(1) if len(sys.argv) > 1 and Path(sys.argv[1]).is_file() else None


@unittest.skipUnless(BINARY, "pass the machine executable to exercise the workloads")
class MachineWorkloads(unittest.TestCase):
    def test_all_operations_and_complete_lookup_cycles(self):
        result = subprocess.run([BINARY, "--benchmark_dry_run", "--benchmark_format=json"],
                                capture_output=True, text=True, timeout=60)
        if "allow two distinct physical cores" in result.stderr or "cannot read CPU topology" in result.stderr:
            self.skipTest(result.stderr)
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(report["context"]["aloe_machine"], "1")
        rows = {row["run_name"].split("/")[0]: row for row in report["benchmarks"]}
        self.assertEqual(set(rows), set(CASES))
        for row in rows.values():
            self.assertFalse(row.get("error_occurred"), row)
        for name, size in [("chase_16KiB", 16 * 1024), ("chase_512KiB", 512 * 1024),
                           ("chase_128MiB", 128 * 1024 * 1024)]:
            self.assertEqual(rows[name]["iterations"], size // 64, name)


def report(ns):
    return {
        "context": {"aloe_machine": "1", "build": "Release"},
        "benchmarks": [
            dict(run_type="iteration", run_name=name + "/real_time", time_unit="ns",
                 real_time=ns, cpu_time=ns, repetition_index=i, iterations=1000000)
            for name in CASES for i in range(7)
        ],
    }


class MachineComparison(unittest.TestCase):
    def compare(self, candidate, expected=0):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp) / "base.json"
            other = Path(tmp) / "other.json"
            base.write_text(json.dumps(report(100)))
            other.write_text(json.dumps(candidate))
            result = subprocess.run([sys.executable, COMPARE, base, other], capture_output=True, text=True)
            self.assertEqual(result.returncode, expected, result.stderr)
            return result.stdout + result.stderr

    def test_direction_and_scale(self):
        for ns, score in [(100, 100), (50, 200), (200, 50)]:
            self.assertIn(f"Overall score {score}.0", self.compare(report(ns)))

    def test_memory_sizes_share_one_quarter_of_the_weight(self):
        candidate = report(100)
        for row in candidate["benchmarks"]:
            if row["run_name"].startswith("chase"):
                row["real_time"] /= 16
        self.assertIn("Overall score 200.0", self.compare(candidate))

    def test_outlier_warns_without_moving_median(self):
        candidate = report(100)
        candidate["benchmarks"][0]["real_time"] *= 5
        output = self.compare(candidate)
        self.assertIn("Overall score 100.0", output)
        self.assertIn("warning", output)

    def test_consistent_preemption_is_visible_even_with_zero_variance(self):
        candidate = report(100)
        for row in candidate["benchmarks"]:
            row["cpu_time"] = 65
        self.assertIn("off CPU", self.compare(candidate))

    def test_incomplete_and_invalid_runs_are_rejected(self):
        for change in [dict(real_time=0), dict(real_time=float("nan")), dict(time_unit="ms"),
                       dict(error_occurred=True), dict(repetition_index=1), dict(run_name="other")]:
            candidate = report(100)
            candidate["benchmarks"][0].update(change)
            self.assertIn("error", self.compare(candidate, 2))
        candidate = report(100)
        candidate["benchmarks"] = candidate["benchmarks"][:-7]
        self.assertIn("ping_pong", self.compare(candidate, 2))

    def test_different_suite_or_debug_build_is_rejected(self):
        for change in [dict(aloe_machine="2"), dict(build="Debug")]:
            candidate = report(100)
            candidate["context"].update(change)
            self.assertIn("error", self.compare(candidate, 2))


if __name__ == "__main__":
    unittest.main()
