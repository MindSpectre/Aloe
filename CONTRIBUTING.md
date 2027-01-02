# Contributing to Aloe

Start with the [Linux setup](docs/guides/getting-started.md), then find the
[module](docs/architecture/overview.md) and the tests closest to your change.
Follow [CODESTYLE.md](CODESTYLE.md) for C++ and [AGENTS.md](AGENTS.md) for the
project layout and review conventions.

## Test a change

For a bug fix, add a test that reproduces the failure. Prefer the in-memory
[packet fixtures](docs/architecture/fixtures.md) so the default suite runs
without root privileges, hugepages or a network card.

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug --output-on-failure
```

Repeat with `gcc-debug`, `asan` and `tsan`, using the same preset for all three
commands. Run the repository checks before opening a pull request.

```sh
./scripts/check-format.sh
./scripts/check-includes.sh
python3 scripts/check-design-traces.py --build build/debug
```

## Open a pull request

Keep the change focused. Explain what changed, why and how you verified it.
Include measurements for performance claims. Update the relevant architecture
page or guide and any affected [design traces](docs/design/README.md).

Use a scoped commit subject such as `fix(tcp): reopen the window`. Start the
pull request title with an uppercase tag such as `[TCP]`, `[DOCS]`,
`[INFRASTRUCTURE]` or `[REFACTORING]`.

## Choose a target branch

Target `main` for development. Once `release-v1` exists, send compatible v1 fixes there
in a separate pull request. Identify the original change when backporting a fix. Describe
the effect on existing source and compiled clients using the
[v1 compatibility policy](docs/architecture/v1-contract.md). Keep breaking changes off
`release-v1`.

The [PR workflow](.github/workflows/pr-testing.yaml) runs the `ci` preset for both targets.
Its `build-and-test` job checks the current tree. Compatibility with earlier releases
needs separate evidence from an existing consumer.
