"""Local Aloe workload supervisor. Requires a fresh output directory."""

import csv
import datetime
import json
import os
import re
import signal
import subprocess
import sys
import time
import traceback
from pathlib import Path

from report import render

root = Path(__file__).resolve().parent
out = root / sys.argv[1]
duration, period = map(int, sys.argv[2:4])
assert duration >= 15 and 1 <= period <= 30 and duration > period
out.mkdir(mode=0o700)
os.chdir(out)
start = time.monotonic()
stamp = lambda: datetime.datetime.now().astimezone().isoformat(timespec="seconds")
elapsed = lambda: round(time.monotonic() - start, 3)
env = dict(
    os.environ,
    ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0",
    UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1",
    TSAN_OPTIONS="halt_on_error=1:history_size=3",
)


def command(name, *args):
    return [str(root / "bin" / name), *map(str, args)]


cpus = sorted(os.sched_getaffinity(0))
if 0 not in cpus:
    raise SystemExit("The DPDK ring tests require logical CPU 0")


def cores(*indices):
    selected = [str(i) for i in indices if i in cpus]
    return ",".join(selected or list(map(str, cpus)))


others = cores(0, 4, 6, 10) if len(cpus) >= 11 else cores(*[i for i in cpus if i not in (1, 2, 3)])
lanes = {
    "direct": (cores(1), command("soak-release", "fast", duration, period, 73001, "sw")),
    "churn": (cores(2), command("soak-release", "churn", duration, period, 73002, "sw")),
    "asan": (cores(3), command("soak-asan", "churn", duration, period, 73003, "hw")),
    "runtime": (others, command("runtime-tsan", duration, period)),
}
suites = [
    "Unit.Runtime",
    "Unit.Runtime.Threads",
    "Integration.Tcp.Ring",
    "Integration.Runtime.Ring",
    "Unit.Loop",
    "Unit.Tcp",
    "direct-asan",
]
for key, (_, cmd) in lanes.items():
    assert Path(cmd[0]).is_file()


def write_json(file, obj):
    dest = Path(file)
    tmp = dest.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, indent=2) + "\n")
    tmp.replace(dest)


state = dict(
    revision=(root / "REVISION").read_text().strip(),
    start=stamp(),
    target_seconds=duration,
    interval=period,
    unit=os.environ.get("SOAK_UNIT", "manual"),
    target_end=(datetime.datetime.now().astimezone() + datetime.timedelta(seconds=duration)).isoformat(
        timespec="seconds"
    ),
    workloads=lanes,
    workers={},
    errors=[],
    suites=suites,
    sanitizers={k: v for k, v in env.items() if k in ("ASAN_OPTIONS", "UBSAN_OPTIONS", "TSAN_OPTIONS")},
)


def problem(msg):
    print(stamp(), msg, flush=True)
    state["errors"].append(dict(t=elapsed(), msg=msg))


def record():
    state.update(elapsed=elapsed(), updated=stamp())
    write_json("status.json", state)


def failstop(sig, frame):
    raise InterruptedError(f"signal {sig}")


signal.signal(signal.SIGTERM, failstop)
signal.signal(signal.SIGINT, failstop)


def procstat(pid):
    try:
        txt = Path(f"/proc/{pid}/status").read_text()
        rss, peak, threads = [
            int(re.search(r"^" + k + r":\s*(\d+)", txt, re.MULTILINE)[1])
            for k in ["VmRSS", "VmHWM", "Threads"]
        ]
        cpu = Path(f"/proc/{pid}/stat").read_text().split(") ")[1].split()
        return [rss, peak, threads, (int(cpu[11]) + int(cpu[12])) / os.sysconf("SC_CLK_TCK")]
    except (OSError, TypeError, IndexError):
        return None


def worker(key, cpus, cmd, dst):
    with open(dst, "wb") as stdout, open(key + ".err", "wb") as stderr:
        return subprocess.Popen(
            ["/usr/bin/taskset", "-c", cpus, *cmd], stdout=stdout, stderr=stderr, env=env
        )


def logsize(path):
    return Path(path).stat().st_size


def ok_end(key, rc):
    try:
        with open(key + ".csv") as f:
            end = list(csv.DictReader(f))[-1]
        if int(end["final"]) != 1 or float(end["elapsed"]) < duration or not int(end["exchanges"]):
            return False
        if int(end["closed"]) != int(end["opened"]) or int(end["opened"]) < 1:
            return False
        if key == "direct" and int(end["callbacks"]) != 2 * int(end["exchanges"]):
            return False
        if key != "runtime" and any(int(end[x]) != 0 for x in ("pending_timers", "slots", "loans")):
            return False
        if key in ("churn", "asan") and any(
            int(end[x]) == 0
            for x in ("drains", "recoveries", "zero_probes", "reorder", "loss", "timers_fired")
        ):
            return False
        return rc == 0 and logsize(key + ".err") == 0
    except (OSError, KeyError, IndexError, ValueError):
        return False


def terminate(p):
    if p is None or p.poll() != None:
        return
    p.terminate()
    try:
        p.wait(timeout=4)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()


ps = {}
seen = {}
progress = {}
tests = None
tag = ""
random_seed = ""
ts = 0.0
round_id = 0
next_round = 0
pos = 0
next_sample = 0
next_report = 0
mem = open("memory.csv", "w", buffering=1)
mw = csv.writer(mem)
mw.writerow(["elapsed", "worker", "rss_kib", "peak_kib", "threads", "cpu_seconds"])
tests_csv = open("checks.csv", "w", buffering=1)
cw = csv.writer(tests_csv)
cw.writerow(["elapsed", "round", "suite", "seed", "rc", "seconds", "cases", "passed", "log"])
state["result"] = "RUNNING"
record()
try:
    for name, (cpu, cmd) in lanes.items():
        ps[name] = worker(name, cpu, cmd, name + ".csv")
        state["workers"][name] = dict(pid=ps[name].pid, status="running")
        seen[name] = 0
        progress[name] = elapsed()
    record()
    while True:
        t = elapsed()
        for name, proc in ps.items():
            w = state["workers"][name]
            if w["status"] != "running":
                continue
            rc = proc.poll()
            if rc is None:
                size = logsize(name + ".csv")
                if size != seen[name]:
                    progress[name] = t
                    seen[name] = size
                if (
                    t > duration + 90
                    or t - progress[name] > max(90, period * 4)
                    or logsize(name + ".err") > 8 * 1024**2
                ):
                    problem(
                        name + " watchdog stopped worker after a stall, overrun, or excessive diagnostics"
                    )
                    terminate(proc)
                continue
            success = ok_end(name, rc)
            w.update(status="passed" if success else "failed", rc=rc, stopped_at=t)
            if not success:
                problem(f"{name} exit {rc} or missing final checks, see {name}.err and {name}.csv")
            record()
        if t >= next_sample:
            for name, proc in ps.items():
                if proc.poll() is None and (data := procstat(proc.pid)):
                    mw.writerow([t, name, *data])
            if tests and tests.poll() is None and (data := procstat(tests.pid)):
                mw.writerow([t, tag, *data])
            next_sample = t + min(period, 10)
            record()
        if tests is not None:
            if tests.poll() is None and (t - ts > 150 or logsize("current.log") > 8 * 1024**2):
                problem(tag + " exceeded the per-test limit")
                terminate(tests)
            rc = tests.poll()
            if rc is not None:
                output = Path("current.log").read_text(errors="replace")
                matches = re.findall(r"\[  PASSED  \] (\d+) test", output)
                cases = sum(map(int, matches))
                ok = rc == 0 and cases > 0
                if tag == "direct-asan":
                    cases = 1
                    ok = rc == 0 and re.search(r"^[0-9.]+,1,[1-9][0-9]*,", output, re.MULTILINE) is not None
                log = ""
                if not ok or round_id == 1:
                    log = f"{tag}-r{round_id}.log"
                    Path("current.log").replace(log)
                if not ok:
                    problem(f"{tag} cycle {round_id} failed with exit {rc}, see {log}")
                cw.writerow([t, round_id, tag, random_seed, rc, round(t - ts, 3), cases, int(ok), log])
                tests = None
        if (
            tests is None
            and t >= next_round
            and t < duration
            and (round_id == 0 or pos != 0 or t + 90 < duration)
        ):
            if pos == 0:
                round_id += 1
            tag = suites[pos]
            random_seed = 2711 + round_id
            cmd = command("Aloe.Tests." + tag, "--gtest_brief=1")
            if tag.startswith("Unit."):
                cmd.extend(["--gtest_shuffle", f"--gtest_random_seed={random_seed}"])
            elif tag == "direct-asan":
                cmd = command("soak-asan", "fast", 4, 2, random_seed, "hw")
            else:
                random_seed = ""
            with open("current.log", "wb") as log:
                tests = subprocess.Popen(
                    ["/usr/bin/taskset", "-c", others, *cmd], stdout=log, stderr=subprocess.STDOUT, env=env
                )
            ts = t
            pos = (pos + 1) % len(suites)
            if pos == 0:
                next_round = 120 * round_id
        if t >= next_report:
            render(out)
            next_report = t + min(60, max(5, period))
        if tests is None and all(w["status"] != "running" for w in state["workers"].values()):
            if t < duration:
                problem("All continuous jobs ended early")
            break
        time.sleep(0.3)
    with open("checks.csv") as f:
        seen_checks = list(csv.DictReader(f))
    if set(x["suite"] for x in seen_checks) != set(suites):
        problem("One or more supplementary suites never completed")
except BaseException as e:
    problem("Supervisor interrupted: " + repr(e))
    traceback.print_exc()
finally:
    for p in [*ps.values(), tests]:
        terminate(p)
    mem.close()
    tests_csv.close()
    state["result"] = "FAILED" if state["errors"] else "PASSED"
    state["ended"] = stamp()
    record()
    render(out)
    print(state["result"], state["ended"], flush=True)
sys.exit(0 if state["result"] == "PASSED" else 1)
