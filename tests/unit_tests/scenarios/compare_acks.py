"""Replay identical scenarios through the normal and reference TCP builds."""

from difflib import unified_diff
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def capture(executable, path):
    env = dict(os.environ, ALOE_COMPARE_ACKS="1")
    result = subprocess.run(
        [executable, "--gtest_brief=1", f"--gtest_output=json:{path}"],
        env=env, check=False,
    )
    if result.returncode:
        raise SystemExit(f"{executable} failed its scenario expectations")
    report = json.loads(path.read_text(encoding="utf-8"))
    cases = {}
    for suite in report["testsuites"]:
        for test in suite["testsuite"]:
            name = test["name"]
            if "snapshot" not in test:
                raise SystemExit(f"Missing capture for {name} from {executable}")
            cases[name] = json.loads(test["snapshot"])["lines"]
    if not cases or len(cases) != report["tests"]:
        raise SystemExit(f"Missing or duplicate scenario captures from {executable}")
    return cases


def compare(normal, reference):
    if normal.keys() != reference.keys():
        raise SystemExit(f"Different scenario sets: {normal.keys() ^ reference.keys()}")
    for name, lines in normal.items():
        other = reference[name]
        if len(lines) != len(other):
            raise SystemExit(f"{name} captured {len(lines)} steps instead of {len(other)}")
        for fast, general in zip(lines, other):
            if fast != general:
                diff = unified_diff(
                    json.dumps(general, indent=2).splitlines(),
                    json.dumps(fast, indent=2).splitlines(),
                    fromfile="general", tofile="normal", lineterm="",
                )
                raise SystemExit(f"{name}, line {fast['line']} differs\n" + "\n".join(diff))
    print(f"ACK paths agree on {len(normal)} scenarios and {sum(map(len, normal.values()))} steps")


if __name__ == "__main__":
    if Path(sys.argv[1]).samefile(sys.argv[2]):
        raise SystemExit("The reference must be a separate executable")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        compare(capture(sys.argv[1], root / "normal.json"),
                capture(sys.argv[2], root / "reference.json"))
