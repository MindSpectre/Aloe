# AGENTS.md

Guidance for coding agents, and for people, working in this repository.

Aloe is a C++26 userspace TCP/IP stack on DPDK for Linux. It is two products:
bricks, plain calls a program writes its own loop over, and a runtime built only
from the bricks that writes the loop for you and offers senders and receivers
(stdexec) for the code that waits. The repository holds the build skeleton, the
foundation (`core`, with `execution` and `log` beside it), the protocol formats
(`wire`), the device layer (the packet and device concepts and the DPDK backend `ethdev`), the
fixtures (`fabric`, an in-memory device backend, `frames`, for tests, and `scenario`, a runner for
packetdrill-style scripts), the loop bricks (`loop`), the shard runtime (`runtime`), the IP base
(`net`: Ethernet, ARP, IPv4 and ICMP echo, the first protocol brick, whose neighbours are a compile-time policy, a
static table by default or learned on the wire), the stream contract (`stream`) and TCP (`tcp`), reliable on the send
side and recovering from loss by RACK-TLP over the peer's SACK blocks, with PRR and the undo, holding what arrives
above a gap as packets on the receive side, with SACK, window scaling and an optional delayed ACK, hardened by keyed
initial sequence numbers and RFC 5961's checks, and with its senders in the runtime. The stack is built in phases:
shard runtime, minimal TCP, full TCP, TLS, HTTP/1.1 with WebSocket.

## Build and test

```bash
cmake --preset debug             # first run clones vcpkg and builds DPDK: about five minutes
cmake --build --preset debug
ctest --preset debug             # all tests
ctest --preset debug -L unit     # or: integration, functional
./scripts/check-format.sh        # every .cpp/.hpp against .clang-format
./scripts/check-includes.sh      # every include against the rules in codestyle.md
python3 scripts/check-design-traces.py --build build/debug   # the design page against the code, CMake and a run
```

- Every configure, build and test preset shares one name. The full list is in
  `CMakePresets.json` and `docs/guides/getting-started.md`.
- A change is done when `debug`, `gcc-debug`, `asan` and `tsan` all build and pass,
  and the format and include checks pass. PR CI builds the `ci` preset only, so the sanitizer
  and GCC runs are local. clang-tidy runs inside the clang builds and its
  warnings are errors, so a clean clang build is the lint check.
- A pre-commit hook (`.githooks/pre-commit`) runs `./scripts/check-format.sh --staged`
  and `./scripts/check-includes.sh --staged` on the staged C++ files. The first configure
  switches it on by setting `core.hooksPath`, unless one is already set. CI runs both
  scripts on every pull request, so `git commit --no-verify` does not get past it.
- Tests need no root, no hugepages and no network card. Keep it that way.
- `build/` and `vcpkg/` are generated and git-ignored.

## Layout

| Path                                                                       | Contents                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
|----------------------------------------------------------------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `common/<module>/`                                                         | Stack and foundation modules. `core` holds the small things every module links, with no dependencies (version, the clock, SipHash-2-4 and random bytes from the kernel, header-only helpers); `execution` is the one header that names stdexec and `log` the one that names quill, both linked on demand; `wire` (addresses, headers and checksums grouped by protocol: `ethernet/`, `ipv4/`, `arp/`, `icmp/`, `tcp/`; values only, no state); `device` (concepts, no DPDK), `loop` (the bricks: device queue, timer wheel, work node, run queue, inbox, counters; no stdexec, no DPDK), `runtime` (shards, scheduler, scope, task, runtime, the stream senders and the ready-made `TcpStack`; built on `loop`, no DPDK), `net` (the IP base: the `Ipv4<Device, NeighboursT>` brick over `wire`'s formats, whose neighbour policy, a type named in `ipv4_neighbours.hpp`, is `StaticNeighbours`, a table frozen at construction, or `LearnedNeighbours`, the `ArpCache`, a fixed learned table in which no frame but a request for our address creates an entry, a provisional one, and no confirmed entry is evicted, each with nothing of the other, and `Neighbours` the default that `USE_STATIC_ARP` picks; a façade over four `net::detail` parts in `ipv4/stack/detail/`, routing, the policy's neighbour part (`StaticArp` or `LearnedArp`), output and input, with `prebuild`, `stale` and `send_frame` for a transport that keeps its packets; built on `loop` and `device`, no `execution`, no `log`, no DPDK), `stream` (the zero-copy stream concepts, events and errors; header-only, links `core` only), `tcp` (the TCP brick `tcp::Stack<Ip, CongestionControl>` over `net`: a façade over four `tcp::detail` procedure classes in `stack/detail/`, the `Receiver`, the `AckProcessor`, the `Lifecycle` and the `Transmitter`, with the dependency running from the `Receiver` down to the `Transmitter` and never back, over one `ControlBlock` per connection and a `StackContext` per shard, the `Lifecycle` also holding the connection a `release()` during its close hands to the stack until it ends (`owned()` false) and the list of released connections in `TimeWait`, the state a close this side began ends in, whose oldest a full table takes; beneath them the connection table and flow table, the ISN generator (SipHash-2-4 of the flow under a key each stack draws, and for a SYN that ends a wait the old SND.NXT + 65537), the segment writer, and per connection the receive queue, the receive window (the budget, our scale and the offered edge), the reassembly queue (the packets held above a gap and a FIN remembered there), the SACK blocks (the four reported and the pending duplicate), the answer limiter (the stamp of the last challenge ACK or limited answer), the ACK policy (when the ACK of data goes, in order and above a gap: at once, at the flush or after the delay), the retransmission queue with the scoreboard on its entries (the marks reported and lost, and their totals), loss recovery (one machine of three states, open, recovery and loss, for peers with SACK and without, over the policy's state, with `recover`, the undo's record and PRR's `RateReduction`), RACK (`Rack`, with its reordering window), the tail loss probe (`TailProbe`), the window's use (`WindowUse`), the RTT estimator, the zero-window probe, the timestamps and the keepalive part (`Keepalive`: the stamp of the last segment heard, the last probe's and the probes unanswered), and three wheel timers, the delayed ACK's, the sends', whose kind is one of five: the RTO, the reordering timer, the tail probe, the zero-window probe and the ARP poll, and the life cycle's, armed for one use at a time: keepalive, the FIN-WAIT-2 timer of a released connection and the wait in `TimeWait`; the held-packet and retransmission-queue pools on one `NodePool`, and the congestion-control policies `NewReno` and `NoCongestionControl`; no `execution`, no `log`, no DPDK). |
| `devices/<module>/`                                                        | Production device backends, each a concrete implementation of `device`'s concepts: `ethdev` (the DPDK backend, the only module that links DPDK). Built on `common`; nothing in `common` or `fixtures` depends on them.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| `fixtures/<module>/`                                                       | What Aloe ships for testing code written over the bricks, kept apart from the stack: `fabric` (the in-memory device backend, with scripted impairment, loan policies and a clock step), `frames` (frame builders and a parser) and `scenario` (packetdrill-style scripts run against the TCP brick on the fabric: the parser, the runner and the harness, and the capture, which records each connection's state after every script line; no gtest). Built on `common`; nothing in `common` depends on them.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `l7/<module>/`                                                             | Layer-7 protocol modules built on a stream (HTTP/1.1, HTTP/2, HTTP/3, WebSocket, ...), each an independent unit built on `common`. None exist yet; the directory appears with the first.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| `<module>/export/aloe/<module>`                                            | Umbrella header, no extension. Consumers write `#include <aloe/<module>>`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| `tests/unit_tests/`, `tests/integration_tests/`, `tests/functional_tests/` | One CTest label each.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| `tests/manual_tests/`                                                      | Label `manual`: tests that need privileges or hardware. Every test preset excludes the label; run the binary by hand.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| `tests/scenarios/`                                                         | The scenario scripts, `tcp/<area>/<name>.pkt`, which `Aloe.Tests.Unit.Scenarios` finds at run time and runs over both neighbour policies of the IP brick and in both checksum modes of the fabric.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| `tests/shared/`                                                            | Helpers for Aloe's own test binaries: the unprivileged EAL arguments, the EAL as a gtest environment, the net and runtime fixtures, and the device conformance suite every backend runs.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| `cmake/`                                                                   | `vcpkg-bootstrap.cmake` (the toolchain file), `dpdk.cmake`, test and library helpers.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| `triplets/`                                                                | The vcpkg overlay triplet every port is built with.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| `examples/`                                                                | Living examples.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `benchmarks/`                                                              | `benchmarks/tick_to_trade/`: the baseline benchmark, a harness library and a binary in `aloe::benchmarks`, run by hand in `release` on hugepages; its tests live under `tests/*/benchmarks/` and need neither.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |

Targets are named `Aloe.<Group>.<Module>` with an `Aloe::<Group>::<Module>`
alias; the groups are `Common`, `Devices`, `Fixtures` and `Benchmarks` (`Aloe.Benchmarks.TickToTrade`, over the harness
library `Aloe::Benchmarks::Harness`). Register tests with `add_unit_test`, `add_integration_test`,
`add_functional_test` or `add_manual_test` from `cmake/tests.cmake`.

Every module's public headers sit on one flat include path, so header
basenames are unique across modules: `packet.hpp` is the concept,
`fabric_packet.hpp` and `ethdev_packet.hpp` are the backends' types.

## Rules

- **Execution facilities.** Write `aloe::execution::ex::` for senders, receivers
  and schedulers, `aloe::execution::task<T>` for coroutine tasks, and
  `aloe::execution::TaskEnvironment` for a task bound to a concrete scheduler.
  Only `common/execution/execution/execution.hpp` may name `stdexec::` or `exec::`.
- **Logging.** Only `common/log/log/log.hpp` may name `quill::`. Everything else
  takes a `log::Logger` from `log::logger(name)` and writes
  `log.info<"text {}">(value)`. Nothing logs on a hot path.
- **Time.** A stamp is `core::TimePoint`, an interval `core::Duration`, the clock
  `core::Clock`. A class does not declare its own clock aliases. `core::Clock` is the TSC
  clock unless the build sets `USE_TSC_CLOCK=OFF`, so a `std::chrono::steady_clock` stamp does
  not compile where the stack expects one. A program that reads `core::Clock` in its own loop
  calls `core::calibrate_clock()` during setup.
- **DPDK.** Link the target `Aloe::Dpdk` and nothing else. Linking DPDK's
  pkg-config data directly builds a program that starts with no drivers.
- **Dependencies.** Libraries come from `vcpkg.json` only: no system
  libraries, no fetched sources, no submodules. System packages are for build
  tools, installed by `scripts/install-linux.sh`.
- **No C++ modules.** `CMAKE_CXX_SCAN_FOR_MODULES` stays `OFF`; with it on,
  GCC 16 crashes inside stdexec.
- **Includes.** A `.cpp` includes its own header as `#include "name.hpp"`, the only quoted include;
  a header of the same module is `#include <file.hpp>`; anything from another module comes through
  its umbrella, `#include <aloe/module>`, never one of its headers, and a module never includes its own
  umbrella. A header whose names are all in `detail` sits in a `detail/` folder inside the folder it belongs to
  (`stack/detail/`, `connection/detail/`), never in one `detail/` folder for the whole module, and is included as
  `#include <detail/name.hpp>`. Tests, examples and the benchmark are not modules: they take every module through its
  umbrella. `./scripts/check-includes.sh` enforces this.
- **Members that refer to other objects.** `std::unique_ptr` for owned memory, `T&` for a link the constructor
  sets that is never null and never changes, `T*` only for one that can be null or is set later; no
  `std::shared_ptr`. The table is in `codestyle.md`.
- **Public headers define no macros.** Implementation details go in a nested
  `detail` namespace.
- **One class, one place.** A class's members are defined in its body, or in its
  one `.cpp`. One class's definitions are never spread over several headers, and
  no header is included after another's namespace closes to finish it; a class
  that outgrows its file is split into classes with responsibilities of their
  own, each in its own file.
- **Style.** `codestyle.md` covers what `.clang-format` does not: naming,
  namespaces, parameters, attributes, error handling, include order.
- **Namespaces.** Every module gets a namespace named after it: `aloe::core`,
  `aloe::execution`, `aloe::log`, `aloe::wire`, `aloe::device`, `aloe::fabric`, `aloe::frames`, `aloe::scenario`,
  `aloe::ethdev`, `aloe::loop`, `aloe::runtime`, `aloe::net`, `aloe::stream`, `aloe::tcp`; the benchmarks live in
  `aloe::benchmarks`. Nothing is declared directly in `aloe`. Another module's names are qualified with its
  namespace (`wire::MacAddress` inside `aloe::fabric`), never pulled in with
  `using namespace`. Test helpers live in `aloe::testing`.
- **stdexec and quill stay out of hot-path headers.** Only the runtime, the
  examples and the tests include `<aloe/execution>` or `<aloe/log>`; a device or
  protocol header takes helpers from `<aloe/core>` and the loop's bricks from
  `<aloe/loop>`. No module below the runtime links `Aloe::Common::Execution` or
  `Aloe::Common::Log`, so a brick cannot include either by accident.
- **Bricks before runtime.** A capability lands in `loop` or a protocol module
  first, as a plain call or an event the caller drains, and the runtime wraps it
  in a sender afterwards. The runtime never has a capability the bricks lack,
  and the docs and examples lead with the bricks.
- **Error handling.** `std::expected` on hot paths, exceptions on setup and
  cold paths.

## Traps already found

- clang-tidy reports `readability-static-accessed-through-instance` on every
  `co_await` in a stdexec task. The check is disabled in `.clang-tidy`; do not
  re-enable it.
- clang-tidy rejects `std::move` on a sender whose type is trivially copyable.
  Pass the sender expression directly.
- `stdexec::get_completion_behavior` is deprecated and fails under `-Werror`;
  alias the `exec::` spelling in core.
- A type with a `std::atomic` member is immovable; `Work` is one, so containers
  of operation states use `std::unique_ptr` or `std::deque`.
- clang-tidy's `cppcoreguidelines-pro-type-static-cast-downcast` fires on every
  `static_cast` from `Work&` or `Timer&` to the operation state. `.clang-tidy`
  sets the check's `StrictMode` to `false`, so it flags only polymorphic
  downcasts; do not re-enable strict mode.
- clang-tidy's `readability-make-member-function-const` fires on a member that
  only writes through a pointer member. Call `core::force_non_const(this)`
  first when the type owns what the pointer reaches (`ethdev::Packet`,
  `ShardQueue`); make the member `const` when the type is a non-owning handle
  (`log::Logger`).
- clang-tidy's `readability-convert-member-functions-to-static` fires on stdexec
  `query` members that never touch `this`. Make them `static`; stdexec calls
  `env.query(tag)` either way.
- clang-tidy's `cert-msc51-cpp` fires on a fixed random seed. A reproducible
  test keeps the seed with a one-line `NOLINT` and its reason.
- A local class cannot declare member templates, so a test sender with a
  templated `connect` goes in the anonymous namespace, not inside the test body.
- GCC's `-Wshadow` warns when a constructor parameter shadows a member function
  (`device` against `device()`). Rename the parameter, keep the member.
- Inside a class template, a call to a member template of a dependent object
  needs `.template`: `logger().template info<"...">(...)`.
- GCC rejects a member alias that redeclares the name it reads, `using Transmitter = Transmitter<Ip, CongestionControl>;`
  inside a class of the same namespace (`-Werror=changes-meaning`), which clang accepts. Qualify the right-hand
  side: `using Transmitter = detail::Transmitter<Ip, CongestionControl>;`, as the TCP parts do.
- For the same reason `net::Ipv4`'s template parameter is `NeighboursT` and its member alias for it is
  `NeighbourPolicy`, not `Neighbours`: inside `aloe::net` an alias named `Neighbours` would redeclare the default
  `net::Neighbours` the class already read. Code generic over a brick reads `Ip::NeighbourPolicy` or
  `Ip::learns_neighbours`.
- `log::Logger::flush` spins forever when no `Logging` is alive; quill waits for
  the backend to acknowledge the flush.
- A shard task awaits every sender directly, with no `affine` wrap; it awaits
  only its own shard's senders and child tasks (threading contract rule 4), and
  the scope asserts a completion arrives on the thread that first spawned.
- One process can start DPDK's EAL once. Keep all EAL checks of a test binary
  in one test, or fork, as `test_eal_concurrent.cpp` does. Tests of the DPDK
  backend start it in a gtest environment, `aloe::testing::EalEnvironment`.
- A closed DPDK port cannot be reopened. A test that constructs and destroys an
  `ethdev::Port` probes a fresh virtual device with `aloe::testing::probe_vdev`.
- The ring driver (`net_ring`) sets no MTU and has no RSS; the null driver
  (`net_null`) has both. Ethdev tolerates `-ENOTSUP` from either.
- `EXPECT_THROW(std::ignore = T{.a = 1, .b = 2}, E)` needs the expression in
  an extra pair of parentheses, or the macro splits it at the commas.
- DPDK is built for the generic x86-64 baseline (`-Dplatform=generic` in the
  triplet), so a cached build starts on any CPU. `cmake/dpdk.cmake` refuses a
  DPDK built with `-march=native`.
- CMake wraps long `message()` text at a width that depends on the paths in
  it. Tests that match configure output collapse whitespace first.
- Debug executables that link DPDK are about 200 MB, because every driver is
  linked whole.
- `loop::ShardQueue::transmit(Packet&&)` moves the packet only on success. Code that uses the packet
  after a refused transmit is right, and clang-tidy's `bugprone-use-after-move` flags it anyway; mark
  the lines `NOLINT(bugprone-use-after-move)` with that reason, as `net::Ipv4::send` does.
- The fabric never refuses a transmit and refuses frames shorter than an Ethernet header. A test that
  needs a refused send wraps the port in a device whose `transmit` returns 0; a test of a short frame
  builds the packet on the port's own pool and calls the brick directly.
- `ShardQueue::transmit` flushes once when its ring is full before it refuses, so a refusing device alone
  does not refuse the next send. A test that needs one gives the queue a one-slot ring, fills it with a
  packet the device will not take, then sends (`aloe::testing::TcpRefusingFixture::refuse`).
- clang-tidy's `modernize-make-unique` flags `new T[n]`, and `std::make_unique<T[]>` and
  `std::deque::emplace_back` construct through code that is not a friend, so a private constructor does not
  work. A type only one class may create takes a passkey instead: a public constructor whose parameter is a
  private tag type only that class names, as `tcp::Connection` (built by `tcp::Stack` in a `std::deque`,
  which never moves an element) and `fabric::Port` do.
- A member function of a class template that is declared but never defined fails only once something
  instantiates it, at link time. Define every function a template member reaches (`tcp::Stack::process`
  reaches the whole receive path) in the change that first instantiates it.
- `frames::Checksums::Wrong` corrupts both checksums in `ipv4_frame` but only the TCP checksum in
  `tcp_frame`: the IPv4 header stays right, so the segment reaches TCP and counts as a bad TCP checksum
  instead of being dropped by IP.
- A view whose member `size()` counts bytes, not elements, must specialise `std::ranges::disable_sized_range`,
  or `std::views::take`, `std::ranges::distance` and `std::ranges::to` trust the byte count as an element
  count and walk past the end. `stream::IsReadView` rejects any sized range, so a read view must have
  forward, not random-access, iterators.
- A `loop::TimerWheel` advanced once past several deadlines fires a re-arming timer once, not once per
  deadline it passed: the re-armed deadline is computed from the new stamp. A test of a retry schedule steps
  the clock, at most one retry interval per `advance`, and checks each deadline, or it sees one retry where a
  real loop sees several.
- DPDK's tap driver points an rt-signal at its queue descriptors, so every frame the kernel writes to the tap
  interrupts some thread of the process. The handler has `SA_RESTART`, which restarts `recv` and `send` but never
  `poll`: a test thread polling a kernel socket gets `EINTR` and must retry until its deadline, as
  `readable_by` in `test_tcp_tap.cpp` does.
- Fedora's firewalld puts the tap's kernel interface in its default zone, which opens only TCP ports 1025-65535.
  A kernel listener on a lower port never sees the stack's SYN, while connections the kernel opens pass as
  established traffic, so only the client direction fails. A tap test or example whose kernel end listens
  uses a port above 1024.
- A build with `USE_TSC_CLOCK=ON`, the default, refuses to start on a machine whose CPU has no invariant TSC or
  whose kernel clocksource is not `tsc`; most virtual machines fail the second check. CI's runners are such
  machines, so the `ci` preset turns the option off and the tests that read the real TSC skip there: a change
  to `TscClock` is verified by the local presets only. A developer on a VM configures with
  `-DUSE_TSC_CLOCK=OFF`.
- The first `TscClock::now()` in a process calibrates for 100 ms, and a refusal there terminates the program,
  since `now` cannot throw. Setup code calls `core::calibrate_clock()` first; a test that races threads on the
  clock calibrates before it starts them.
- A `net_ring` virtual device loops each queue's transmit back onto its own receive, so two parties cannot talk
  over one. Two ports built with `rte_eth_from_rings` over cross-connected rings can, as `benchmarks::RingPair`
  builds them; such a port has the MAC `00:00:00:00:00:00`, which `Ipv4::process` accepts like any other.
- `rte_eth_from_rings` registers its port as `net_ring_<name>` and fails with `ENAMETOOLONG` when that passes the
  28 characters DPDK allows a ring's name. `benchmarks::RingPair` appends `-s` and `-p` for its ports and
  `-to-stack-<queue>` for its rings, so a `RingPairConfig::name` stays within 15 characters.
- DPDK's per-thread mempool cache does not amortise a one-way flow: a thread that only allocates refills its
  cache in bulk each time it runs dry, and a thread that only frees flushes it each time it passes 1.5 times its
  size, a ring operation every few hundred mbufs. Mbufs that cross cores on a measured path go back the way they
  came (`benchmarks::VenuePeer` sends every frame in the mbuf the stack's last frame arrived in), so each core
  takes from and returns to its own pool in balance.
- `tcp::Stack` resets its count of full-sized segments whenever it sends a segment that carries an ACK, and
  `flush` sends the ACK a data segment queued, so the immediate ACK of every second full-sized segment (RFC 5681)
  fires only when two full segments reach one `process` call. A closed loop whose replies carry the ACK never
  sees it; a test that wants it delivers two full segments in one burst.
- The EAL pins the main thread to the main lcore of `-l`, and every thread created after it inherits that mask.
  A thread meant to run elsewhere pins itself, or widens its mask to every CPU as `benchmarks::widen_to_all_cpus`
  does; otherwise it shares the main lcore's core with whatever spins there.
- A stack whose peer runs inline on its thread cannot resolve ARP on the wire: the peer answers the request while
  it waits for the next handshake segment, but the stack sends that segment only after it processes the reply, and
  it cannot step while the peer waits. `tick_to_trade` refuses `--arp-on-wire` with `--topology same` or `both`.
- `tick_to_trade`'s two pools of 8192 mbufs do not fit the 64 MB the EAL takes under `--no-huge` by default: a
  run without hugepages passes `-m 128` after `--`, and the shared test EAL arguments carry `-m 128` for the same
  reason. The pools are that large because every level 1 configuration registers a DPDK lcore that is never
  unregistered, and its mempool cache keeps up to 768 mbufs out of reach.
- GCC 16 rejects `std::ranges::find` over a `std::vector<std::string>` with a string literal as the value, which
  clang accepts: the `std::ranges::equal_to` constraint between `std::string` and the literal is not satisfied.
  Compare with `std::ranges::any_of` and a lambda, as `benchmark_options.cpp` does.
- A runtime task's `accept` opens its listener when the task first runs, and a shard's step receives before it
  runs tasks, so a SYN already on the ring when the runtime starts finds no listener and is reset. Open the
  listener before `start()` with `Streams::ensure_listener(port)`, as the benchmark's level 1 does, until a
  public `Streams::listen` exists.
- Under the `tsan` preset with `-DDO_BENCHMARKS=ON`, the benchmark's integration tests report hundreds of data
  races, all on mbuf memory handed across `rte_ring` inside DPDK's archives, which are built without TSan
  instrumentation, so TSan never sees the ordering. They are uninformative, not defects; the harness's own shared
  state raises none.
- None of DPDK's ring, null and tap drivers returns a transmitted mbuf lazily: null and tap free it inside the
  transmit call, the ring hands the very mbuf to the receiver. A packet that stays lent after its frame left exists
  on CI only on a fabric port with `LoanReturn::Held`; `ethdev::Port::receive` copies a shared mbuf, so a lent
  packet never reaches a ring reader as itself.
- DPDK 26.03's tap driver answers a requested transmit checksum fill by copying the headers into a new segment
  and trimming them off the original mbuf (`tap_write_mbufs`), which would move a lent packet's offsets.
  `transmit_offloads_of` in `port.cpp` clears the checksum bits for `net_tap`, so a tap port reports no transmit
  checksum offload and the stack checksums in software there, as on the ring. Do not hand them back.
- `rte_eth_dev_conf_get` is an experimental DPDK symbol. A test that calls it defines `ALLOW_EXPERIMENTAL_API`
  before its first include, as `test_ethdev_null.cpp` does; a public header never does.
- A fabric with delayed frames or loans on `OnStep` ports needs `Fabric::advance(now)` from the test's loop, once
  per tick; nothing is delivered or finished without it. A loan never advanced or reclaimed stays out until the
  port is destroyed, which releases it silently, so the pool's assertion does not catch a missing `advance`: it
  shows as `lent()` staying true and `loans_outstanding(queue)` above zero.
- `std::uniform_real_distribution` gives different numbers on libstdc++ and libc++ for the same engine; the
  fabric's impairment turns the engine's raw bits into a double itself, and a test of its determinism must not use
  the distribution either.
- A test constant named `gamma` is ambiguous once `<cmath>` reaches the test through `<aloe/core>`: glibc declares
  a `gamma` function. The fabric tests name theirs `gamma_mac`.
- GCC rejects `for (const auto [a, b] : {std::pair{...}, ...})` under `-Werror=range-loop-construct`, since each
  element is copied; write `const auto& [a, b]`, as `scenario_main.cpp` does.
- Once `frames::TcpSpec` owns a `std::vector` (its raw `options`), clang-tidy's `modernize-pass-by-value` wants a
  constructor that keeps one to take it by value and move it, as `TcpPeer(TcpSpec spec, ...)` does, not as
  `const TcpSpec`.
- The scenario scripts binary registers its tests at run time; as for every test binary, `ctest` lists one entry; use
  `--gtest_filter='Scenario.tcp/<area>/*'` on the binary to run one area. A test's name is
  `<path>/<NewReno|NoCongestion>/<Static|Learned>/<NoOffloads|Checksums>`, so `--gtest_filter='Scenario.*/Static/*'`
  runs every script over the static brick. A `-` in a gtest filter starts the excluded patterns, so a script with a
  dash in its name is matched with `?`: `fin?retransmitted*`, not `fin-*`.
- After a change to the layout of a struct the scenario binaries compile in (`TcpConfig` once), an incremental
  `gcc-debug` build left stale objects: `Aloe.Tests.Unit.Scenario` and `Aloe.Tests.Unit.Scenarios` aborted (a RST
  for a SYN, then `free(): invalid size`) and passed after `cmake --build --preset gcc-debug --clean-first`. Rebuild
  clean before chasing such an abort. Loss recovery with SACK changed the layout of `SentSegment`, `ControlBlock`,
  `TcpConfig` and `TcpCounters` several times, the hardening those of `TcpConfig`, `TcpCounters`, `ControlBlock`,
  `Ipv4Config` and `Ipv4Counters`, the neighbour policies those of `Ipv4Config`, `Ipv4Prebuilt`, `ControlBlock` and
  the scenario harness, and the life cycle those of `TcpConfig`, `TcpCounters`, `ControlBlock` and `ScriptTcpOptions`;
  a branch that does the same takes its `gcc-debug` run clean.
- A script's `write` passes by its expected result, not its count: the brick has no send buffer, so a `write`
  accepts what the windows and the send cap allow at its stamp (`write(4, ..., 20000) = 9880` under NewReno's
  initial window) and the script writes the rest after the ACK it injects. A `write` that waited for a later
  line's ACK could never finish in a runner that runs every line in order.
- A script's outbound `TS val` is relative to the value of the first timestamped segment the stack sent, its SYN or
  SYN-ACK, and an inbound `ecr` is written relative to the same base, so a script echoes the `TS val` its outbound
  lines show; an outbound `ecr` and an inbound `TS val` are as written.
- The fabric delivers unicast by destination MAC, so a frame to a MAC no port owns lands nowhere. A test of a
  next-hop MAC the stack learned reads the frame through the kept packet (`tcp::Stack::sent_segment(c, 0).packet`),
  which the loan allows, rather than `collect()`ing it, as `test_tcp_template.cpp` does.
- `TcpConfig::rto_min` must be at least the timer wheel's resolution, or the `Stack` constructor throws: a test
  that sets a small `rto_min` builds a finer wheel too.
- With timestamps on, the default, a full segment carries 1448 bytes, not 1460: `payload_mss()` subtracts the 12-byte
  option, and a 1460-byte payload no longer fits a 1500-byte MTU. The benchmark's payload sweep ends at 1448 for
  that reason; a test of full-sized segments reads `payload_mss()` rather than the constant.
- A `frames::TcpPeer` offers no timestamps until `set_timestamps(value)`, so the stack's connection to it runs
  without them and its `payload_mss()` is the whole 1460; a test that expects timestamped segments sets them on the peer
  first.
- A connection whose peer falls silent after the handshake times out after about fifteen minutes under the
  defaults, 15 data resends backing off from 200 ms to `rto_max`, not phase 1's 63 seconds. A test that waits for
  `TimedOut` on data or a FIN sets `data_retries` or `user_timeout`, or steps the clock that far, as
  `ClosedSeesUndrainedTimeout` does in 1024 one-second steps.
- A script whose lines all carry `+0` cannot tell a segment sent early from one sent on time: an outbound line at
  the same stamp matches whichever segment is at the head. A script that asserts the stack waits for an ACK before
  it sends gives that ACK a later stamp, as `fin-waits-behind-a-full-window.pkt` injects it at `+0.1`, so an early
  send fails the line.
- `send_nodes_available()` on an open connection is one short of `send_pool`: Established sets a node aside for the
  FIN, which only the close may take. A test that empties the pool for data sends until a send is refused, as
  `CloseWithThePoolEmptySendsTheFinFromItsReservation` does, rather than counting to `send_pool`.
- A script's `win` is the raw 16-bit field, and the default budget depends on what the peer's SYN or SYN-ACK offers:
  65535 bytes to a peer that does not offer window scaling, 370688 with timestamps to one that does, stated in units of
  8. The SYN-ACK states 65535 either way, and the first ACK with nothing unread reads `46336` to a scaling peer and
  65535 less what is unread to the other. Derive a script's windows from what the peer's SYN or SYN-ACK offers, and read
  a scaling peer's view of the window through `frames::TcpPeer::stack_window_bytes()`, not `stack_window()`, which is
  the raw field.
- A `frames::TcpPeer` offers neither window scaling nor SACK-permitted until `set_window_scale(shift)` and
  `set_sack_permitted(true)`, so the stack's connection to it scales no window, its budget is at most 65535 and its ACKs
  carry no SACK blocks; a test of blocks sets SACK-permitted, and a test of a window past 65535 window scaling, on the
  peer before the handshake. `set_window(field)` keeps taking the raw field, which the stack shifts by the peer's scale.
- The fixtures' packet pools are smaller than the default cap of 512 slots: `TcpFixture`'s stack port holds 64
  packets and the scenario harness's 256. A test or script that reaches the cap pins it,
  `configure_tcp({.receive_segments = 4})` or `--tcp_receive_segments=4`, rather than growing a pool; and since the
  `Stack` constructor refuses a cap above `receive_pool`, a test that shrinks the pool pins `receive_segments` too.
- `tcp::Stack::max_receive_budget()` is the largest budget the configuration allows, counted in the stack's own MSS without
  timestamps: 373760 with the defaults, where a connection with timestamps offers 370688, half of 512 segments of
  `payload_mss()`. Between two Aloe stacks a full segment carries 1448 bytes; a test of what a connection offers reads
  `Connection::receive_budget()`, not `max_receive_budget()`.
- Each inbound script line is its own tick: the runner drains, flushes and collects after every one, so two inbound
  lines are never one `process` call. The answers to a burst above a gap on a connection that uses SACK, three at
  once and one at the flush, need the burst in one call, and so are a test of the brick, not a script.
- An answer at once to a segment above a gap is one of the three only when no in-order data was owed an ACK: one
  that also acknowledges in-order data moves the peer's `snd_una`, so `AckPolicy` leaves it uncounted. A burst
  whose first segment is in order, then five above a gap, is answered by four ACKs at once and one at the flush,
  as `AnAnswerThatAcknowledgesInOrderDataIsNotOneOfTheThree` checks.
- The offered edge creeps right: every segment that leaves after RCV.NXT moved rounds the scaled field up again, so the
  edge can stand ahead of the budget by more than a unit, and what is unread can pass the budget before the window
  closes. No test bounds the window or what is held by the budget; a test bounds what is held by what the slots hold,
  `receive_segments * payload_mss()`, as the tap window case does.
- The SYN-ACK's field is unscaled while every later field is scaled and rounded up, so an edge recorded from a scaled
  field can stand one unit ahead of the handshake's: 65535 restated to a peer at shift 3 is 8192 units, 65536 bytes. A
  handshake segment sent again states the old field and must not record an edge behind the one recorded, which
  `ReceiveWindow::handshake` keeps. A test of the handshake's window sends something between the two SYN-ACKs, as
  `syn-ack-again-after-a-restating-ack.pkt` sends a segment past the edge, or the second SYN-ACK only repeats the first.
- Linux's bare zero-window probe, a segment at RCV.NXT - 1, counts as `dropped_out_of_window`, and a tail it resends
  counts as `dropped_duplicate`. A test that stalls a kernel sender at a closed window asserts neither at zero.
- `TcpTapReceive`'s netem cases set the tap's `gso_max_segs` to 1 before the kernel socket connects and put it back
  after, for a reason worked out from how netem and GSO meet, not yet seen on a run: netem sees the kernel's skbs
  before software GSO splits them, close to 64 KB each at the tap's round trip, so a loss or reorder rate would apply
  per burst, and `loss 2%` over 2 MB could lose nothing at all; a socket takes the cap when it connects. A new netem
  case on the tap does the same, as the suite's header comment says.
- clang-tidy rejects a member stubbed out for a failing test run when the stub ignores `this`
  (`readability-convert-member-functions-to-static`), so the clang presets do not build it. Take such a run on
  `gcc-debug`, which runs no clang-tidy.
- The fabric reads a frame with `wire`'s parsers, so an IPv4 frame `wire` rejects, one whose total length runs past
  its bytes for instance, is not steered: it lands on queue 0 with no hash and no checksum verdict. A test of a
  malformed frame on a multi-queue port looks for it, and for the drop it is counted under, on shard 0.
- A fixture's handshake has a round trip of zero unless the test gives it one, and at zero RACK's reordering window is
  zero, so it marks at once, and a tail probe for several segments is due at the next tick of the wheel, a lone
  segment's 40 ms later. A test of RACK's wait or of the probe's opens with `open_passive(peer, round_trip)`, 10 ms in
  the existing tests, and a script stamps the third line of its handshake, the peer's ACK, at `+0.010`.
- A `frames::TcpPeer` that offers SACK-permitted, or a script's peer that offers `sackOK`, makes every unacknowledged
  tail a tail probe before the RTO: a lone segment goes again 40 ms after it left at a round trip of zero. A test or
  script about the RTO itself leaves the option off, as `rto/data-retransmitted-after-rto.pkt` does, or expects the
  probe first.
- Without timestamps the ACK of a segment sent twice gives no round-trip sample (Karn's rule), and a second tail probe
  needs a sample since the first, so the second of two lone segments lost in a row waits for the RTO. A test of the
  second probe gives its peer timestamps, as `tlp/two-lone-segments-lost-in-a-row.pkt` does.
- `tail_probe_ack_delay` at its maximum, 500 ms, does not turn the probe off: it moves a lone segment's probe to the
  RTO's moment, where it still goes as a probe, with no retry and no backoff. A test that wants no probe leaves
  SACK-permitted off.
- A `frames::TcpPeer` echoes the timestamp of the last frame it was told to `see`, the SYN-ACK's until then. An ACK that
  echoes a stamp older than an episode's first resend reads as answering the original, and the undo takes the
  reduction back (`undos_original_ack`): a test that is not about the undo has its peer `see` the resend before it
  acknowledges it.
- Four SACK blocks do not fit beside the timestamp option in forty bytes of options: the builder writes 12 + 36 = 48,
  two nops and the timestamps, then two nops, the SACK option's kind and length and four blocks of eight, and asserts
  on more than forty: a test that sends four blocks uses a peer without timestamps.
- The fabric's `Action::Reorder` holds a frame until the port's next frame is delivered or the next `Fabric::advance`,
  and a frame the impairment delays is not delivered when it is sent, so on a port with `delay` set the held frame goes
  at the next `advance`, with no delay of its own, ahead of the frames it was held behind. A test of a frame held
  behind the next on a path with a delay scripts that frame a longer `Delay`, as `test_tcp_two_stacks.cpp` does.
- `writable_bytes()` is zero while an entry is marked lost and not yet resent: resends go before new data. A test that writes
  right after a mark sees nothing accepted until the marked entries have left, and when they leave at the flush or at
  a timer, outside an ACK, `Writable` comes at the next `process`.
- An ACK that moves `acknowledged()` and leaves at the head an entry the peer had reported received is reneging: it arms
  the RTO short, at `max(srtt / 2, 10 ms)`, and does nothing else. A test that means an ordinary partial ACK
  acknowledges past every entry it had the peer report.
- The tap test's `LossyDevice` holds a frame behind its successor only within one `transmit` call; a frame with no
  successor in its call goes in order. A hold across calls would wait a whole loop step, about a round trip on the tap,
  which no reordering window covers, so `ReorderingWithinABurstIsSeenAndNotResent` bounds the holds it asked for,
  made or not.
- The benchmark's stacks set `tail_probe_ack_delay` to 500 ms (`stack_tcp_config` in `level_bricks.hpp`), because its
  venue acknowledges an order only with its next tick: with the default 40 ms any `--gap` above about 40 ms in the tick
  round draws a probe, and the strict venue refuses a resend. Even at 500 ms a `--gap` longer than the retransmission
  timeout, about 200 ms, draws a resend the venue refuses.
- After a timeout a flow that sends one small order at a time is left with one segment and one order of window, and
  after a recovery or a tail probe that repaired a loss with two segments: the window grows only while a send leaves
  less than a segment of it unused. A test of windows after a loss derives them from that rule, not from Linux's
  halving.
- `net::Ipv4<Device>` with no policy named takes `net::Neighbours`, which `USE_STATIC_ARP` picks, static by default.
  Nothing in the repository relies on it: a test, fixture, example or benchmark that builds a brick names its policy,
  `net::StaticNeighbours` or `net::LearnedNeighbours`, or is generic over it, so a build with the option off passes the
  same tests. A static brick resolves only its table's entries and sends no ARP request; a `tcp::Stack` over one with
  an empty table is refused at its own construction (the brick alone is built; `runtime::TcpStack` over a static brick
  does not compile without its table), and a SYN from a neighbour outside the table is dropped as `dropped_no_route`.
  A static brick has no `learn`, `resolve`, `resolved`, `apply_resolution` or `generation`, so a test that calls one
  names the learning policy. The net fixture's `NetFixture`, the TCP fixtures' `TcpFixture` and the scenario harness's
  `Harness` are the learning instantiations; the last two seed their peer with `learn`.
- A static brick refuses a gateway its table does not hold, and the net fixture's `stack_config()` names one,
  `gateway_ip`: a static brick built from it needs an entry for `gateway_ip` in its `StaticNeighboursConfig`, as
  `test_net_static.cpp`'s `static_table()` gives, and a static brick with no entries is built from
  `{.address = stack_ip, .prefix = 24}`.
- A learning brick's `learn` answers `Full`, and stores nothing, when the table has no slot for a new address, so a
  seed a test relies on checks that it answered `Created`, as the TCP fixture and the scenario harness do.
- `StaticNeighboursConfig` holds a `std::vector`, `entries`, so a function that returns one cannot be `noexcept` or
  `constexpr` (`static_venue` in `level_bricks.hpp` is neither, while `stack_ip_config` and `learned_venue` are
  `noexcept`), and clang-tidy's `modernize-pass-by-value` wants a constructor that keeps one to take it by value and
  move it. `Ipv4Config` holds none.
- Two empty or SYN-bearing segments the first checks refuse, or two challenges, within `challenge_ack_interval`, 500 ms,
  on one connection draw one answer, the second counted in `acks_rate_limited`; Linux's bare zero-window probe at
  RCV.NXT - 1 is such a segment. A test that wants both answers spaces them by 500 ms or sets `challenge_ack_interval`
  to zero and says why; refused data and a FIN sent again are answered every time.
- A RST resets only at RCV.NXT, at RCV.NXT - 1 after the peer's FIN, or, with SACK, at the end of the highest range
  held; anywhere else in the window it draws a challenge and counts `dropped_reset_challenged`. In SynReceived any RST
  in the window ends the half-open connection, as Linux's `tcp_check_req` does, and one whose ACK is not of the SYN-ACK
  is dropped in silence. A test of a reset sends
  it at the peer's `snd_nxt()`, as `frames::TcpPeer::rst()` does.
- An ACK below `SND.UNA - min(max_wnd, bytes_acked)` drops its whole segment, payload and FIN included, and draws a
  challenge (`dropped_old_ack`). The sum starts at zero at Established on a passive open, so right after its handshake
  every ACK below SND.UNA is too old; an active open counts the SYN, so there an ACK of the ISS is old and taken, and
  one below it too old. A test that injects data with an old ACK keeps it within what the peer has acknowledged since.
- Only an answer to the brick's own ARP request extends a learned entry's life: a frame nobody asked for, or a
  forwarded resolution on a shard that did not ask, can change the MAC of an entry the table holds, never its
  confirmation stamp, and creates no entry. A test that wants an entry made seeds it with `learn`; one that keeps it
  fresh has the brick look it up and answers the request.
- The one frame that creates a learned entry is a request for our address from another host on the subnet: the entry is
  provisional (`ArpCache::admit`), reachable and already stale, so the first lookup sends a unicast request, and at a
  full table any new address of the brick's own lookups may take its slot until that request is answered. A test that
  counts the brick's ARP requests expects that refresh after a neighbour asked first. The tap fixture still resolves the
  kernel's address before any case connects (`resolve_kernel`), so no case depends on the kernel asking first.
- Unit tests of `core` are registered in `tests/unit_tests/common/CMakeLists.txt`, one binary per library
  (`Aloe.Tests.Unit.Core.Hash`); there is no `tests/unit_tests/common/core/CMakeLists.txt`, while `tcp` and `net` have
  CMake files of their own.
- `Aloe.Tests.Integration.Benchmarks.Levels` fails about once in fifteen runs on a loaded machine, in
  `Levels.RuntimeTickCrossCore` or `RuntimeTickFullSegment` with `pure_acks_seen` 1 where 0 is expected: the
  runtime's tick round sends one bare ACK when the shard thread is starved. Under asan,
  side by side, it failed 11 times in 150 on `main` at 7dae733 and 14 on the hardening's branch; a change that leaves
  the runtime's tick alone does not cause it, so re-run the test before suspecting the change.
- A close this side began holds its slot and its flow in `TimeWait` for `time_wait`, 60 seconds, released or not. A test
  that closes first and then counts slots or flows steps the clock past `time_wait`, or sets it short.
- `slots_in_use()` and `table_size()` are not the same number: a `Closed` connection leaves the flow table at once and
  holds its slot until `release()`. A test that checks a release freed a slot reads `slots_in_use()` or
  `in_use(index)`; `table_size()` fell already at `Closed`.
- A released connection's handle is invalid by contract, but its memory is the stack's: a test reads a connection the
  stack holds through `tcp_->connection(index)`, with the index kept from before the release.
- A learned ARP entry is stale 60 seconds after its confirmation, so a test over the learning brick that steps the clock
  a minute, past a wait for one, finds a refresh request among the frames of its next `collect()`.
- A fixture's handshake gives a round-trip sample of zero, so a later sample of 100 ms leaves the RTO at 212.5 ms
  (srtt 12.5 ms, rttvar 25 ms), not 200 or 300 ms. A test that derives a timer from the RTO after a sample computes it
  as the estimator does, `srtt + max(4 rttvar, rto_min)` after RFC 6298's update of srtt and rttvar
  (`RttEstimator::sample`); RFC 6298's formula, `srtt + 4 rttvar` with `rto_min` as the floor of the whole, gives
  112.5 ms raised to 200.
- The third timer is one node with three uses, keepalive, the FIN-WAIT-2 timer and the wait. A test of the cancel of
  one use cannot release in `FinWait2`, where the FIN-WAIT-2 timer re-arms the same node and hides a missing cancel; it
  releases in `FinWait1`, as `AReleaseBeforeTheAckOfTheFinStopsKeepalive` does.
- The comment "No TCP options attached" in Linux's `tcp_send_active_reset` is stale: the RST goes through
  `tcp_transmit_skb`, whose `tcp_established_options` adds the timestamps, as Aloe's `abort` does. A script that states
  Linux's RST writes the option.
- `EXPECT_DEBUG_DEATH` on the release path matches one of three texts: "release of a free slot" for a release of a free
  slot, "release of a connection the stack holds" for a second release of a released connection, and "abort of a
  connection the stack holds" for an abort of one.
- In a script, an `accept` can follow a `close(fd)` that sent a FIN only once the closing connection ends, or once a SYN
  the wait takes as newer opens a new one: a script drives one four-tuple, and the closing connection holds it. A test
  that wants the freed number at once takes it with `socket`.
- A test body that declares a local named `port` fails under `gcc-debug` with `-Werror=shadow`, which clang does not
  raise there: the TCP fixtures' base holds a member `port`, the stack's fabric port. Name the local `peer_port`.

## Documentation

Public documentation follows one pattern; keep it current in the same change as the code.

- `docs/architecture/overview.md` describes the stack's design. Update it when a design decision changes.
- `docs/architecture/<module>.md` describes one module: what it is, key types, usage, design notes. A new
  module gets a page and a row in the README's module table.
- `docs/roadmap.md` lists the phases. Update it when a phase lands or its scope changes.
- `docs/guides/` holds task walkthroughs. Build and test changes go in `getting-started.md`.
- `docs/benchmarks/<name>.md` describes one benchmark and carries its recorded results; a result file is
  committed beside it under `docs/benchmarks/results/`.
- `docs/design/` holds the page that shows the stack under the hood, `index.html`, opened from disk: the module map
  and step-through traces of the main flows, each following a scenario script. A change to a traced flow, to a function
  a trace cites or to a module's links updates the page in the same change; `python3 scripts/check-design-traces.py
  --build build/debug` checks the cited functions, the map against CMake and every trace's state against a run of its
  script. `docs/design/README.md` says how to add a trace.

## Commits

Conventional commit subjects with the module as scope: `feat(core): ...`,
`build(dpdk): ...`, `fix(build): ...`, `docs: ...`, `ci: ...`.

## Pull requests

- Titles start with bracketed tags, then a short summary:
  `[DEVICE][FABRIC] Steer by RSS on multi-queue ports`.
  - Work on specific modules gets one tag per module, upper case, as many as
    the change touches: `[CORE]`, `[DEVICE]`, `[ETHDEV]`.
  - Work about the code base in general gets a general tag: `[REFACTORING]`
    for cross-cutting code changes, `[INFRASTRUCTURE]` for build, CI, hooks and
    tooling, `[DOCS]` for documentation only.
- Descriptions are short: what changed and why in a few lines, then how it was
  verified. Leave out what the diff already shows.
