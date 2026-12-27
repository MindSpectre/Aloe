# Aloe TCP soak

**[The shorter follow-up passed](fixed/VERIFICATION.md).** Both original stalls reproduced before the fix and cleared under sustained load after it. See the [report](fixed/window-fix/REPORT.md) and [trends](fixed/window-fix/trends.svg).

This checkout includes the [fix and verification](fixed/README.md) as well as the original results. Use `fix/tcp-window-reopen` for code review or integration. Only this experiment branch carries the standalone drivers and collected evidence.

Start with [the findings](analysis/FINDINGS.md), [the overnight report](baseline/REPORT.md) and [the trends](baseline/trends.svg). The initial experiment commit is based on `422397d`, which has the same stack as the docs checkout used overnight. The two original failures reproduce in seconds. The separate `fix/tcp-window-reopen` branch contains the production change and deterministic unit tests.

## Replay from a Linux checkout

Use Aloe's normal Clang and Ninja prerequisites. Run from the repository root. This standalone driver uses the compile flags and static libraries of Aloe's existing build, without adding a production target. Only the release preset is needed for these four checks.

```sh
python3 experiments/tcp-soak/prepare.py --replay-only
for mode in sw hw; do
  build/tcp-soak/bin/soak-release replay 1 1 73002 "$mode" 8263138
  build/tcp-soak/bin/soak-release replay 1 1 73003 "$mode" 1103974
done
```

Each replay executes exactly one 16-connection batch. The two time arguments are placeholders in replay mode. Software checksums use `sw`. Emulated checksum offload uses `hw`. The original behavior exits 2 at the data-completion check. Success requires a verified echo, graceful close and full resource return. The final CSV row must show 16 closed connections and one drain. The expected byte totals are 448,295 and 426,614.

To compare a different checkout, pass `--repo /path/to/Aloe` to `prepare.py`. It places the drivers in that checkout's `build/tcp-soak` by default. Rebuild after changing the stack. The repo paths in the saved manifest were shortened to keep the archive portable. The logs refer to source lines in the original pre-formatting harness. The baseline numbers come from the original run.

## Longer run

The full driver uses Linux, Python 3.10 or newer, cmake, ninja, taskset and the standard release, asan and tsan presets. Building the first time can take a while. Leave enough space for three local builds. The virtual DPDK ring tests need logical CPU 0 in the allowed affinity mask. No physical interface, hugepages or root access is required.

```sh
python3 experiments/tcp-soak/prepare.py
cd build/tcp-soak
./launch.sh trial 120 10
# Use a new name for each run after reviewing the trial.
./launch.sh overnight 28800 15
```

The launcher takes a run name, wall duration and checkpoint period in seconds. It uses a transient user service, prevents sleep only while running and sets a 10 GiB memory cap. Stay logged in and keep the build tree. Alternatively use `python3 run.py trial 120 10` in the foreground without a service or sleep inhibitor. Review `trial/REPORT.md`, `trial/status.json`, `trial/checks.csv` and `trial.service.log` for a service run. Each driver has its own CSV and diagnostic stream. The supervisor lets independent workers finish even if a worker fails. Early termination cannot pass. The first cycle and failed checks retain their logs. Stop a service early with `systemctl --user stop aloe-soak-trial.service`.

The brick and runtime harnesses use the fabric. The churn workload deliberately consumes only the prefix it can echo. Keep that constraint for the regression. The runtime and DPDK tests run concurrently with the timed direct loop, so those figures describe long-run stability on this machine.
