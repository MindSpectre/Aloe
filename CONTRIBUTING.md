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
Support performance claims with a complete [benchmark report](docs/benchmarks/)
covering the setup, results and limitations. Keep raw measurements and CSVs local.
Update the relevant architecture page or guide and any affected [design traces](docs/design/README.md).

Use a scoped commit subject such as `fix(tcp): reopen the window`. Start the
pull request title with an uppercase tag such as `[TCP]`, `[DOCS]`,
`[INFRASTRUCTURE]` or `[REFACTORING]`.

## Choose a target branch

Target `main` for development. For a backport, open a separate pull request against
the corresponding release branch under `releases/`. Link the original change and
explain how the fix preserves the [API and ABI contract](docs/architecture/contract.md)
for existing source and compiled clients.

The [PR workflow](.github/workflows/pr-testing.yaml) runs the `ci` preset for `main`
and `releases/*`. Its `build-and-test` job checks the current tree. Compatibility with
earlier releases needs separate evidence from an existing consumer.
