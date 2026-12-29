"""Build the standalone soak drivers using Aloe's Linux Ninja presets."""

import argparse
import json
import shlex
import shutil
import subprocess
from pathlib import Path


def run(cmd, directory, **kwargs):
    return subprocess.run(cmd, cwd=directory, check=True, text=True, **kwargs)


def prepare(repo, output, preset, jobs):
    source = Path(__file__).resolve().parent
    build = repo / "build" / preset
    if not (build / "build.ninja").exists():
        run(["cmake", "--preset", preset], repo)
    unit = "Aloe.Tests.Unit."
    tests = {
        "asan": [
            unit + "Runtime",
            unit + "Loop",
            unit + "Tcp",
            "Aloe.Tests.Integration.Tcp.Ring",
            "Aloe.Tests.Integration.Runtime.Ring",
        ],
        "tsan": [unit + "Runtime.Threads"],
        "release": [],
    }[preset]
    threaded = preset == "tsan"
    target = unit + ("Runtime.Threads" if threaded else "Tcp")
    reference = "test_tcp_steering.cpp" if threaded else "test_tcp_two_stacks.cpp"
    driver = "runtime" if threaded else "soak"
    if tests:
        run(["cmake", "--build", "--preset", preset, "-j", str(jobs), "--target", *tests], repo)
    else:
        run(
            [
                "cmake",
                "--build",
                "--preset",
                preset,
                "-j",
                str(jobs),
                "--target",
                "Aloe.Common.Tcp.Table",
                "Aloe.Fixtures.Fabric.Fabric",
                "Aloe.Common.Net.Arp",
                "Aloe.Common.Loop.Timer",
                "Aloe.Common.Core.Clock",
                "Aloe.Common.Core.Random",
            ],
            repo,
        )
    binary_dir = output / "bin"
    binary_dir.mkdir(parents=True, exist_ok=True)
    for name in tests:
        query = run(["ninja", "-t", "query", name], build, capture_output=True).stdout
        # A previous layout can leave a second executable with this name in the build tree.
        (binary,) = (
            build / line.strip() for line in query.splitlines()
            if line.strip().startswith("tests/") and line.strip().endswith("/" + name)
        )
        print("Resolved", binary, flush=True)
        shutil.copy2(binary, binary_dir / name)

    # Take the same preprocessor definitions, include paths and instruments as the tests.
    units = json.loads((build / "compile_commands.json").read_text())
    flags = shlex.split(next(c["command"] for c in units if Path(c["file"]).name == reference))
    flags = flags[: flags.index("-o")]
    if preset != "release":
        flags.append("-O1")
    link = run(["ninja", "-t", "commands", target], build, capture_output=True).stdout.splitlines()[-1]
    libs = [x for x in shlex.split(link) if x.endswith(".a") and x.startswith(("fixtures/", "common/"))]
    if not libs:
        raise RuntimeError("No Aloe libraries found in the Ninja link command")
    cmd = flags + [
        str(source / (driver + ".cpp")),
        "-fuse-ld=mold",
        "-o",
        str(binary_dir / (driver + "-" + preset)),
        *libs,
    ]
    run(cmd, build)
    for item in ("soak.cpp", "runtime.cpp", "run.py", "report.py", "trends.py", "launch.sh"):
        shutil.copy2(source / item, output / item)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--out", type=Path)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--replay-only", action="store_true")
    args = parser.parse_args()
    repo = args.repo.resolve()
    out = args.out.resolve() if args.out else repo / "build" / "tcp-soak"
    for preset in ["release"] if args.replay_only else ["release", "asan", "tsan"]:
        prepare(repo, out, preset, args.jobs)
    revision = run(["git", "rev-parse", "HEAD"], repo, capture_output=True).stdout.strip()
    if run(
        ["git", "status", "--porcelain", "--", "common", "fixtures", "tests"], repo, capture_output=True
    ).stdout:
        revision += " (local edits)"
    (out / "REVISION").write_text(revision + "\n")
    print(f"Prepared {out} from {revision}")
