# Working on Aloe

Aloe is a C++26 userspace TCP/IP stack on DPDK for Linux. Applications can drive the protocol
bricks directly or use the shard runtime built on them. Start with the affected module
and its tests. The [architecture overview](docs/architecture/overview.md) explains how they fit.

- For C++ changes, follow [CODESTYLE.md](CODESTYLE.md) and the surrounding code.
- For known pitfalls, look up the relevant section of [MEMORY.md](MEMORY.md).
  Keep reusable findings there and working notes local.

## Boundaries

- Implement capabilities in the bricks first. The runtime wraps their calls and events
  with senders. Lead with the brick API in examples and documentation.
- Keep one writer per shard. Pass the tick's `core::TimePoint` into protocol code and use
  `core::Duration` for intervals. Call `core::calibrate_clock()` at setup before reading `core::Clock`.
- `common/` stays independent of `fixtures/` and `devices/`. Both build on `common/`.
  Only the `ethdev` backend depends on DPDK. Link DPDK through `Aloe::Dpdk`.
- Add library dependencies only through [vcpkg.json](vcpkg.json). Install build tools through
  [scripts/install-linux.sh](scripts/install-linux.sh). Keep `CMAKE_CXX_SCAN_FOR_MODULES` off.
  Leave generated `build/` and `vcpkg/` out of Git.
- Name library targets `Aloe.<Group>.<Module>` with an `Aloe::<Group>::<Module>` alias.
  Register tests with the matching helper in [cmake/tests.cmake](cmake/tests.cmake).

## Verification

Use the same preset for configure, build and test. Run all three steps for `debug`,
`gcc-debug`, `asan` and `tsan`. Clang builds enforce clang-tidy. PR CI runs only `ci`.

```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
./scripts/check-format.sh
./scripts/check-includes.sh
python3 scripts/check-design-traces.py --build build/debug
```

Use `-L unit`, `-L integration` or `-L functional` with CTest for a focused run.
Default tests must run without root, hugepages or a NIC. Presets exclude `manual` tests.
See [getting started](docs/guides/getting-started.md) for prerequisites, presets and opt-in runs.

## Documentation and review

- Update the affected [architecture page](docs/architecture/) with the code. Give a new module
  a page and a row in the [README](README.md). Keep phase changes in the [roadmap](docs/roadmap.md).
- Put walkthroughs in [guides](docs/guides/) and build and test changes in the getting-started guide.
  Publish complete benchmark reports in [benchmarks](docs/benchmarks/). Keep new raw results and CSVs
  local in the ignored `results/` directory under it.
- Update the [design page](docs/design/README.md) when module links, traced flows or cited functions change.
- Use conventional commit subjects with a module scope where applicable, such as `fix(tcp): reopen the window`.
  Begin PR titles with uppercase module tags or `[DOCS]`, `[INFRASTRUCTURE]` or `[REFACTORING]`.
  Describe the change, why it matters and how it was verified.
