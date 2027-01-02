# Getting Started

Aloe is developed and tested on Linux. Every preset but one builds with clang,
linked with mold, with ccache fronting the compiler. Both supported compilers,
clang and GCC, use libstdc++ as the standard library.

## Prerequisites

The Fedora 44 installer and CI image use the same build tools.

- Clang, clang-format and clang-tidy 22.1.8
- GCC 16.2.1, which also provides libstdc++ 16 for clang
- CMake 4.3.0 (the project requires 3.30.5 or newer)
- Ninja 1.13.2 (the generator every preset uses)
- ccache 4.12.3 (wired in as `CMAKE_CXX_COMPILER_LAUNCHER`/`CMAKE_C_COMPILER_LAUNCHER`)
- mold 2.40.4 (`CMAKE_EXE_LINKER_FLAGS`/`CMAKE_SHARED_LINKER_FLAGS` pass `-fuse-ld=mold`)
- Python 3 (the DPDK port builds with meson, which vcpkg provisions itself)
- git, curl, pkg-config, autoconf/automake/libtool, bison, flex, Perl with `IPC::Cmd`
  and `Time::Piece` for building ports

Run `./scripts/install-linux.sh --check` to verify your tools without installing
anything. The Fedora 44 path requests and verifies exact RPM builds for the compilers,
libstdc++, LLVM tools, CMake, Ninja, ccache and mold. If a pinned build leaves
the Fedora mirrors, use the published image or refresh the pins together.

Other dnf distributions, Debian/Ubuntu (apt) and Arch (pacman) use their native
package revisions. The installer checks Clang and LLVM tools 22, GCC 16, Ninja 1,
ccache 4, mold 2 and the CMake minimum. The presets use `/usr/bin/clang++` and
`/usr/bin/g++`. On Arch, start from a fully updated system. The script leaves
system upgrades to you.

For the reference environment, run `bash infrastructure/toolchain/build_toolchain.sh`
from the repository root. The Dockerfile pins the Fedora base by digest and runs
the same installer. CI selects an image by the contents of the Dockerfile, its
ignore file, the installer and `vcpkg.json`. To update the tools, check the RPM
versions in the installer against Fedora 44, rebuild the image and run the
`ci` preset. Other system packages follow the distribution's repositories.

## One-command setup

On a machine that has none of the above, the Linux script also works standalone. Piped
from curl it installs the dependencies, clones the repository into `./Aloe`, then
configures and builds the `debug` preset:

```bash
bash <(curl -fsSL https://raw.githubusercontent.com/MindSpectre/Aloe/main/scripts/install-linux.sh)
```

`--dir <path>` changes where it clones, `--preset <name>` builds something other than
`debug`, `--no-build` stops after configuring, and `--deps-only` installs the system
packages and nothing else. Run from inside an existing checkout the script installs the
dependencies and stops, leaving the configure to you.

## Use Aloe in a CMake project

Start in an empty application directory with the [prerequisites](#prerequisites)
installed. Clone Aloe and run its configure step once to provision the dependencies.
The `ci` preset skips the benchmark dependency. There is no need to build Aloe
separately.

```bash
git clone https://github.com/MindSpectre/Aloe.git Aloe
cmake -S Aloe --preset ci -DUSE_TESTS=OFF
```

Save this as `CMakeLists.txt` next to the `Aloe/` directory.

```cmake
cmake_minimum_required(VERSION 3.30.5)
project(Desk LANGUAGES CXX)

add_subdirectory(Aloe EXCLUDE_FROM_ALL)
add_executable(desk main.cpp)
set_property(TARGET desk PROPERTY CXX_SCAN_FOR_MODULES OFF)
target_link_libraries(desk PRIVATE Aloe::Common::Runtime Aloe::Devices::Ethdev)
```

Save this as `main.cpp`. The program links the runtime and DPDK backend and constructs
a timer wheel without opening a port. It runs as an ordinary user without hugepages.

```cpp
#include <aloe/core>
#include <aloe/ethdev>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/runtime>
#include <chrono>
#include <print>

int main() {
    aloe::loop::TimerWheel wheel{std::chrono::milliseconds{1}, aloe::core::TimePoint{}};
    std::println("Aloe {}. Static neighbours {}", aloe::core::version_string, !aloe::net::Neighbours::learns);
}
```

Configure and build the application from that same directory.

```bash
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$PWD/Aloe/build/ci/vcpkg_installed/x64-linux-clang"
cmake --build build
./build/desk
```

Expect the Aloe version and `Static neighbours true`. If the application already
provides compatible dependencies, use its existing search paths and skip the Aloe
configure step. The parent needs CMake to find stdexec and quill and pkg-config
to find a static DPDK build.

The application owns the build settings. The preset above only supplies dependencies.
Pass [options](#options) such as `-DUSE_TSC_CLOCK=OFF` on a VM or
`-DUSE_STATIC_ARP=OFF` for learned neighbours to the **application** configure command.
The linked targets propagate the choices and C++26 to dependent code. Leave module
scanning off on targets that include the runtime with GCC 16.

For a hand-written loop, link `Aloe::Common::Tcp` in place of `Aloe::Common::Runtime`.
For an in-memory device, replace `Aloe::Devices::Ethdev` with `Aloe::Fixtures::Fabric`
and include `<aloe/fabric>`. With `EXCLUDE_FROM_ALL` only the linked libraries build.
Aloe leaves the parent's Git hooks and developer tools alone and omits its own tests,
examples, benchmarks and documentation targets.

## vcpkg setup

The `builtin-baseline` in `vcpkg.json` selects a registry snapshot. The manifest
also pins DPDK, stdexec, GoogleTest, Quill and Google Benchmark with exact
overrides, including port revisions. The `ci` preset omits the optional
benchmark dependency.

The presets use `cmake/vcpkg-bootstrap.cmake`. It looks for a checkout in this order.

1. The path passed as `-DVCPKG_ROOT=<path>`.
2. The ignored `vcpkg/` directory in the repository.
3. The `VCPKG_ROOT` environment variable, set to `/opt/vcpkg` in the image.
4. A fresh clone into `vcpkg/` at the manifest baseline.

Docker and CMake both bootstrap vcpkg at the manifest baseline.
An existing checkout keeps its revision. If an older or shallow checkout lacks
the baseline or an overridden port, fetch the required history there or point
`VCPKG_ROOT` at a complete checkout. Use `cmake --fresh --preset debug` when
changing roots. The configure banner prints the selected path and revision.

For a fresh clone, `VCPKG_BOOTSTRAP_URL` selects the Git source and
`VCPKG_BOOTSTRAP_REF` overrides the tool revision. The manifest still controls
the ports. To upgrade dependencies, review the baseline and overrides together,
then check a clean configure with both `debug` and `ci`.

The first configure builds every port from source and is slow (DPDK alone takes a few
minutes); subsequent configures reuse the installed tree under
`build/<preset>/vcpkg_installed/` and vcpkg's binary cache.

## How DPDK is built and linked

- **Statically, with every driver.** Drivers register themselves from static
  constructors, so `cmake/dpdk.cmake` links the DPDK archives whole. Link against
  `Aloe::Dpdk` and never against DPDK's pkg-config data directly, or the drivers are
  dropped silently. The price is size: a debug executable that links `Aloe::Dpdk` is
  about 200 MB.
- **For the generic x86-64 baseline.** `triplets/x64-linux-clang.cmake` passes
  `-Dplatform=generic` to DPDK. A DPDK tuned to the machine that built it refuses to
  start on a different CPU model, which would break a shared binary cache. Translation
  units that link `Aloe::Dpdk` are compiled with the instruction-set flags DPDK reports.
- **With whatever optional system libraries are installed.** DPDK enables some features
  when it finds a development package on the machine, for example libelf. A binary cache
  built on such a machine then needs that package wherever it is restored.

## Configure and build

| Preset              | Use it for                                                                   |
|---------------------|------------------------------------------------------------------------------|
| `debug`             | Default day-to-day build: tests, benchmarks, examples                        |
| `release`           | Optimized build with the full feature set; the benchmark runs from here      |
| `ci`                | Release with tests and examples, without benchmarks, using the steady clock |
| `gcc-debug`         | Debug build of the project with GCC; clang-tidy does not run                 |
| `asan`              | Debug build instrumented with AddressSanitizer + UndefinedBehaviorSanitizer  |
| `tsan`              | Debug build instrumented with ThreadSanitizer; no benchmarks                 |
| `llvm-coverage`     | Debug build with clang source-based coverage (`llvm-profdata`/`llvm-cov`)    |
| `gcc-coverage`      | Debug build with gcov-style coverage (matches CLion's CTest coverage view)   |
| `release-lto`       | Release with link-time optimization                                          |
| `release-perf`      | Release codegen with frame pointers kept, for `perf record -g` profiling     |
| `release-instrprof` | Release build instrumented for LLVM profiling-guided hotspot analysis        |

Each preset has a matching build and test preset of the same name and configures into
`build/<preset>/`. The canonical sequence for the default `debug` preset:

```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

`ctest --preset <name> -L unit`, `-L integration` or `-L functional` restricts the run to
one label. The integration tests start DPDK with no hugepages, no PCI scan and one virtual
device, so they need neither root nor a network card. `Aloe.Tests.Integration.Tcp.Ring` is one:
the TCP brick over DPDK's ring driver on real mbufs, with a scripted peer at another address,
software checksums and no root, and a lost segment resent from the very mbuf it first left in.

`Aloe.Tests.Unit.Scenarios` runs the scenario scripts under `tests/scenarios/` against the TCP brick on
the fabric. It finds the scripts at run time and registers one test per script, per congestion-control policy
the script allows and per checksum mode of the fabric, `Scenario.tcp/<area>/<name>/<policy>/<mode>` with
`NewReno` or `NoCongestion` for the policy and `NoOffloads` or `Checksums` for the mode; as for every test
binary, CTest lists one entry. Run one area or one script with `--gtest_filter` on the binary; a `-` in a filter
starts the excluded patterns, so match a dash in a name with `?`:

```bash
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios --gtest_filter='Scenario.tcp/close/*'
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios --gtest_filter='Scenario.tcp/rto/fin?retransmitted*'
```

[docs/architecture/scenario.md](../architecture/scenario.md) describes the script language and how to
write a script.

The [three TCP clients](client-examples.md) run without a NIC or privileges.
After a full debug build, run `ctest --preset debug -R Functional.Examples` to check
the exchanges and failure paths. The latter use DPDK's null device for unresolved peers.

### TCP soak tests

`Aloe.Tests.Integration.Soak` runs in every test preset. It uses the in-memory fabric and needs
no NIC, hugepages or privileges. Run the short suite alone with `ctest --preset debug -L '^soak$'`.

The brick tests check a 64-byte echo on one connection and batches of up to 32 connections
with slow readers, loss, duplication, reordering and delay. Two fixed batches exercise window
reopening with both software checksums and emulated checksum offload. The server consumes
only the bytes it can echo, so a blocked reply can fill its receive window. Two more batches
check that the echo completes after a full receive queue refuses a segment. The runtime test
checks steering and replies across two server shards while six of eight clients reconnect.
The tests check the echoed bytes, graceful close and the return of slots, buffers, timers and loans.

To run the four sustained workloads, set `ALOE_SOAK_SECONDS` at configure time. This example
runs all four concurrently for eight hours each. Use a smaller value such as `30` for a trial.

```bash
cmake --preset release -DALOE_SOAK_SECONDS=28800
cmake --build --preset release --target Aloe.Tests.Integration.Soak
ctest --test-dir build/release -L '^soak-long$' --no-tests=error -j 4 -V
```

The timed entries carry the `manual` label, so the usual test presets still run only the short
suite. Select one with `-R 'Soak[.]Runtime$'`, for example. Use `asan` for `ChurnChecksums`
and `tsan` for `Runtime` to exercise the sanitizer builds. Churn reports the cumulative number
of segments refused at the per-connection receive limit. Impaired batches allow these drops
and still require every byte to come back in order. A failing batch prints its seed and batch
number. CMake remembers the duration per build directory.
Configure again with `-DALOE_SOAK_SECONDS=0` to remove the timed entries.

### Manual tests

Tests under `tests/manual_tests/` carry the label `manual` and need privileges or hardware.
Every test preset excludes that label, so they never run unasked; run the binary by hand. The
four there today drive DPDK's tap driver against the kernel and need `CAP_NET_ADMIN`:

```bash
cmake --build --preset debug
sudo ./build/debug/tests/manual_tests/ethdev/Aloe.Tests.Manual.Ethdev.Tap
sudo ./build/debug/tests/manual_tests/runtime/Aloe.Tests.Manual.Runtime.Tap
sudo ./build/debug/tests/manual_tests/net/Aloe.Tests.Manual.Net.Tap          # the kernel pings the IP base
sudo ./build/debug/tests/manual_tests/tcp/Aloe.Tests.Manual.Tcp.Tap          # the kernel talks TCP to the brick and the runtime
```

The net test gives the tap's kernel end an address itself and pings through the kernel's own stack, so it needs
`CAP_NET_RAW` as well. Its IP brick is a learning one, `net::LearnedNeighbours`, as the TCP suite's is.
`examples/ping_responder` is the same loop as a program you can `ping` from a shell.

The net and TCP suites both changed when ARP became static by default, and again when the neighbours became a policy
of the IP brick's type, and neither has run since: their runs,
`sudo ./build/debug/tests/manual_tests/net/Aloe.Tests.Manual.Net.Tap` and
`sudo ./build/debug/tests/manual_tests/tcp/Aloe.Tests.Manual.Tcp.Tap`, wait for a machine with root.

The TCP suite needs DPDK's tap driver, which every Aloe build links, and root. It creates the interface `aloe-tcp`, puts
the kernel at 10.78.0.1/24 and Aloe at 10.78.0.2/24, and gives the kernel end its address itself, as
`ip addr add 10.78.0.1/24 dev aloe-tcp` and `ip link set aloe-tcp up` would. Aloe's IP brick is a learning one,
since the tap's MAC is new on every run, and the fixture resolves the kernel's address once before any case connects, as
a deployment that learns resolves a peer it knows: a learning brick takes the kernel's MAC from the kernel's own request
only as a provisional entry it confirms with a request of its own. Port
7007 carries an echo in four scenarios: a kernel client against the brick and against the runtime, and the brick and the
runtime as clients of a kernel listener. `TcpTapLoss` repeats the four with 50 000 bytes under loss in both directions:
`tc qdisc replace dev aloe-tcp root netem loss 5%` makes the kernel lose 5% of what it sends the stack, and skips the
cases when `tc` or `sch_netem` is missing, while a wrapper device frees every tenth frame the stack sends; each case
needs at least one retransmission on the stack's side and a clean close, and prints how far the kernel's `RetransSegs`
rose, for information, since that counter is system-wide. A ninth case has a kernel client with an 8 KB receive buffer
stop reading until the brick has sent a zero-window probe, then read the echo and close: the connection must stay open
while the kernel's window is closed. `TcpTapReceive` points a kernel sender at the brick's receive side: the handshake
negotiates SACK and window scaling in both directions, a kernel sender fills a window past 65535 bytes, and 2 MB arrive
byte-exact under `netem delay 5ms reorder 25% 50%` with no retransmission timeout on the kernel's side and under
`netem loss 2%` with the stack sending SACK blocks and the kernel's timeouts at most a quarter of its retransmissions,
both read from the kernel's `TCP_INFO`. It caps the tap's `gso_max_segs` at 1 while netem is installed, so netem sees
single segments rather than 64 KB bursts, needs `ip` and `tc` with `sch_netem`, and runs alone, since the earlier
suites' loop threads keep part of the 1024-packet pool in their mempool caches:
`sudo ./build/debug/tests/manual_tests/tcp/Aloe.Tests.Manual.Tcp.Tap --gtest_filter='TcpTapReceive.*'`.
The two netem cases read `tcpi_total_rto`,
which Linux has from 6.7, and skip on an older kernel, so a run counts only on Linux 6.7 or later. The binary reads
`tcpi_total_rto`, `tcpi_snd_wnd` and `tcpi_bytes_acked` from glibc's `<netinet/tcp.h>`: glibc 2.43, the version Fedora
44 ships and so the toolchain image CI builds on, declares them, and an older glibc without them fails to compile it,
and since every preset builds the manual tests, fails the build. `TcpTapRecovery` makes the stack the sender: the kernel
connects, and the stack's frames go through a wrapper device that drops or reorders them as each case says. It checks
that a tail loss is repaired by a tail probe and never by the retransmission timeout, that one data segment in fifty
lost over 2 MB costs few timeouts against the resends and probes that repair the rest, and that a data segment swapped
with the next frame of its burst is waited for rather than resent, so the kernel sends few duplicate SACKs; the last
reads the system-wide `TCPDSACKOldSent` from `/proc/net/netstat` and wants an otherwise idle machine. Run these cases alone for the same reason.
`sudo ./build/debug/tests/manual_tests/tcp/Aloe.Tests.Manual.Tcp.Tap --gtest_filter='TcpTapRecovery.*'`. Without root
every case is skipped. To watch the traffic while it runs, `sudo tcpdump -ni aloe-tcp tcp` in another shell; the
interface goes away when the suite exits.

`TcpTapIcmp` needs `nft` and kernel support for ICMP rejection. Each case creates a temporary nftables table
matching only TCP from 10.78.0.2 to 10.78.0.1 port 7007 on `aloe-tcp` and removes it on teardown. A rejected
SYN and rejected data on an established connection must each yield `Unreachable` before a resend. Where user
namespaces are enabled, run these cases in a temporary network namespace.

```bash
unshare --user --map-root-user --net sh -c 'ip link set lo up && ./build/debug/tests/manual_tests/tcp/Aloe.Tests.Manual.Tcp.Tap --gtest_filter=TcpTapIcmp.*'
```

The client scenarios need the host firewall to let a SYN reach the kernel listener through the tap. Fedora's
firewalld puts a new interface in its default zone, which opens only TCP ports 1025-65535, so a kernel
listener on a lower port never sees Aloe's SYN, while connections the kernel opens pass as established
traffic. Hence the port above 1024; a stricter firewall needs the interface in a trusted zone, as
`sudo firewall-cmd --zone=trusted --add-interface=aloe-tcp` does while the suite runs.

`examples/tcp_echo` and `examples/tcp_echo_tasks` are the same echo as programs: the first a hand-written loop
over the bricks on one queue, the second tasks over the runtime on every queue the port opens. Both listen or
connect, run until interrupted or until the client's one exchange ends, and print their counters.
`examples/ping_responder` answers ARP and ping until interrupted:

```bash
sudo ./build/debug/examples/tcp_echo/Aloe.Examples.TcpEcho net_tap0 10.78.0.2/24 --listen 7 --learn-arp \
    -- --vdev=net_tap0,iface=aloe0
sudo ip addr add 10.78.0.1/24 dev aloe0 && sudo ip link set aloe0 up      # in another shell, once it runs
nc 10.78.0.2 7                                                            # type a line, get it back

sudo socat TCP-LISTEN:7007,reuseaddr,fork EXEC:cat &                     # a kernel echo server, listening first
sudo ./build/debug/examples/tcp_echo_tasks/Aloe.Examples.TcpEchoTasks net_tap0 10.78.0.2/24 --connect 10.78.0.1:7007 \
    --learn-arp -- --vdev=net_tap0,iface=aloe0
sudo ip addr add 10.78.0.1/24 dev aloe0 && sudo ip link set aloe0 up      # in another shell, once it runs

sudo ./build/debug/examples/ping_responder/Aloe.Examples.PingResponder net_tap0 10.77.0.2/24 --learn-arp \
    -- --vdev=net_tap0,iface=aloe0
sudo ip addr add 10.77.0.1/24 dev aloe0 && sudo ip link set aloe0 up && ping 10.77.0.2   # in another shell
```

The three take the port and `<address>/<prefix>`, then an optional gateway; the two echoes then take
`--listen <port>` or `--connect <host>:<port>`; and all three take either `--static <address>=<mac>`, as often as
needed, or `--learn-arp`, before `--` and the EAL's arguments:

```bash
ping_responder <port> <address>/<prefix> [<gateway>] [--static <address>=<mac>... | --learn-arp]
               [-- <EAL arguments...>]
tcp_echo <port> <address>/<prefix> [<gateway>] (--listen <port> | --connect <host>:<port>)
         [--static <address>=<mac>... | --learn-arp] [-- <EAL arguments...>]       # tcp_echo_tasks takes the same
```

The two options exclude each other, and both together is a usage error. The IP brick is a static one, which knows its
neighbours from the `--static` entries alone, unless `--learn-arp` builds a learning one, which resolves them on the
wire; a tap interface's MAC is new on every run, so every tap line above learns it. The tap interface exists only
while the program runs, so address it after the program has started. The client's SYN waits for ARP until the kernel
end answers, so the kernel's listener must already be there, on a port the host firewall opens (above 1024 under
Fedora's defaults). Add a gateway after the address to reach hosts off the subnet, with a `--static` entry for it or
with `--learn-arp`: a static brick refuses a gateway with no entry at start, and cannot reach a peer outside its
table. With neither a `--static` entry nor `--learn-arp` the two echoes refuse to start, since the TCP brick refuses
an IP brick that can resolve no neighbour; the ping responder starts either way and answers what it is asked. To run
on hardware, replace `net_tap0` and the `--vdev` argument with a card's PCI address and name the router:

```bash
sudo ./build/debug/examples/ping_responder/Aloe.Examples.PingResponder 0000:03:00.0 192.168.1.50/24 192.168.1.1 \
    --static 192.168.1.1=00:11:22:33:44:55 -- -l 0 --file-prefix ping
```

## Benchmarks and hugepages

To compare hardware before running a workload, build the
[machine benchmarks](../benchmarks/machine.md). They need two physical cores, no root,
no network card and no hugepage reservation. The comparison uses Python 3.

```bash
cmake --preset release
cmake --build --preset release --target Aloe.Benchmarks.Machine
build/release/benchmarks/machine/machine --benchmark_out=build/machine.json --benchmark_out_format=json
python3 scripts/compare-machine.py build/machine.json
```

`benchmarks/tick_to_trade/` builds `tick_to_trade`, the tick-to-trade benchmark that every step of phase 2 is
measured against. Every preset whose `DO_BENCHMARKS` is on builds it, which leaves out `ci` and `tsan`, but it
is run by hand, from `release`:

```bash
cmake --preset release
cmake --build --preset release --target Aloe.Benchmarks.TickToTrade
```

The tests run without hugepages; the benchmark runs on them, as a deployment does. It needs 64 free pages of
2 MB by default, and `--hugepages N` changes the count. There are two ways to have them. Under `sudo` the
benchmark reserves what is missing for its own run and releases it at exit; or reserve the pages by hand once,
after which it should run without root (the benchmark's page says what is verified):

```bash
sudo ./build/release/benchmarks/tick_to_trade/tick_to_trade

echo 64 | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
./build/release/benchmarks/tick_to_trade/tick_to_trade
```

Without root and without enough free pages, it refuses before DPDK starts and prints both commands.
`--keep-hugepages` keeps the pages a `sudo` run reserved for the next run instead of releasing them. No
reservation survives a reboot unless it is made persistent through `sysctl`, as
`echo 'vm.nr_hugepages = 64' | sudo tee /etc/sysctl.d/90-hugepages.conf` does. The benchmark never falls back
to running without hugepages on its own: `--no-huge` reaches DPDK only after `--`, and then needs `-m 128`.
[docs/benchmarks/tick-to-trade.md](../benchmarks/tick-to-trade.md) covers the cores, the options, how to read
the table, and the recorded results.

## Formatting, includes and the pre-commit hook

`.clang-format` decides how C++ is laid out. `./scripts/check-format.sh` checks every
`.cpp` and `.hpp` under `common/`, `devices/`, `l7/`, `fixtures/`, `tests/`, `examples/` and `benchmarks/`
against it and fails if any of them differs, and `clang-format -i <files>` fixes them.
`clang-format` comes with the toolchain that `scripts/install-linux.sh` installs.

`./scripts/check-includes.sh` checks every include against the rules in `CODESTYLE.md`
("Include Organization"): a `.cpp`'s own header in quotes, the same module's headers as
`<file.hpp>`, another module only through `<aloe/module>`. It prints each include that breaks
them with the spelling to use instead.

The repository ships a pre-commit hook, `.githooks/pre-commit`, that runs
`./scripts/check-format.sh --staged` and `./scripts/check-includes.sh --staged`. They check
the staged version of each staged C++ file, which is what the commit would record, and reject
the commit with the `clang-format -i` command to run or the includes to fix. A commit that stages no C++ is not checked, and the hook
never rewrites a file.

There is nothing to set up: configuring, which every build does first, sets
`core.hooksPath` to `.githooks` in the checkout, and the configure output says what it
did. It leaves alone a `core.hooksPath` that is already set, in the checkout or in your
global git configuration. In that case, enable the hook by hand:

```bash
git config core.hooksPath .githooks
```

`git commit --no-verify` skips the hook. CI does not: every pull request runs
`./scripts/check-format.sh` and `./scripts/check-includes.sh` on the whole tree, in the toolchain image, before it builds.

## The design page and its check

[`docs/design/`](../design/) holds a page, opened from disk, that maps the modules and traces the stack's main flows step
by step. Its check ties it to the code:

```bash
python3 scripts/check-design-traces.py                                   # cited functions, lanes, the map against CMake
python3 scripts/check-design-traces.py --build build/debug               # and every trace's state against a run
python3 scripts/check-design-traces.py --build build/debug --browser google-chrome   # and the page's self-test
```

The second form runs `scenario_capture`, built with the tests, on each trace's script. Neither the hook nor CI runs the
check; a change to a traced flow, to a function a trace cites or to a module's links runs it by hand. CI runs only the
check's own tests, `Aloe.Tests.Functional.Design.CheckTraces`, over trees they build.

## Options

Set options with `-D<NAME>=<VALUE>` on the configure command or override them per preset
in `CMakePresets.json`. Boolean options take `ON` or `OFF`. The stack options live in
`cmake/features.cmake`. The top-level build also loads `cmake/development.cmake`.

- `USE_TESTS` - build the GoogleTest suites under `tests/`
- `DO_BENCHMARKS` - build the benchmark binaries under `benchmarks/` and their tests
- `BUILD_EXAMPLES` - build the example apps under `examples/`
- `KEEP_FRAME_POINTERS` - keep frame pointers in Release builds so `perf` call graphs
  resolve; off by default because Release otherwise omits them
- `USE_TSC_CLOCK` - `core::Clock` reads the x86-64 time-stamp counter; ON by default. A program
  built with it refuses to start, with an exception that names this option, on a machine whose
  CPU has no invariant TSC or whose kernel clocksource is not `tsc`, which includes most virtual
  machines; configure such a machine with OFF to get `std::chrono::steady_clock`. The `ci` preset
  turns it off, and the tests that read the real TSC skip in such a build
- `USE_STATIC_ARP` - `net::Neighbours`, the neighbour policy `net::Ipv4<Device>` and `runtime::TcpStack` take when
  their type names none, is `net::StaticNeighbours`; ON by default. OFF makes it `net::LearnedNeighbours`. It moves
  that alias and nothing else: every test, fixture, example and the benchmark names its policy, so both bricks are
  built and tested either way, and a build with it off passes the same tests
- `USE_TCP_LAST_FLOW_CACHE` is OFF by default. If a shard often receives several consecutive
  segments for the same connection, configure with
  `cmake --preset release -DUSE_TCP_LAST_FLOW_CACHE=ON` and rebuild. This enables one cached
  flow per TCP receiver in both the brick and the runtime. Alternating connections pay for a
  cache check on every miss. [Compare the traffic patterns](../benchmarks/tick-to-trade.md#reusing-the-last-indexed-flow-on-2026-12-22)
  before enabling it. Set the option back to `OFF` and rebuild to remove the check and cached pointer.
- `DEFAULT_ICMP_ERROR_POLICY` accepts `FAIL_FAST` (the default) or `IGNORE`. Configure with
  `cmake --preset release -DDEFAULT_ICMP_ERROR_POLICY=IGNORE` and rebuild to omit ICMP error
  collection, TCP correlation and runtime forwarding in stacks that use the defaults. ICMP echo
  still works. Set the option back to `FAIL_FAST` and rebuild to end connections on matching reports.
  [Explicit policy arguments](../architecture/tcp.md#icmp-errors) override the build choice.
- `ASSUME_RSS_DEFAULT_ALGORITHM` accepts `UNKNOWN` (the default) or `TOEPLITZ`. With `UNKNOWN`,
  Aloe declines to predict the queue when a DPDK port reports `RTE_ETH_HASH_FUNCTION_DEFAULT`.
  Configure with `cmake --preset release -DASSUME_RSS_DEFAULT_ALGORITHM=TOEPLITZ` and rebuild only
  if every such port uses ordinary Toeplitz. A wrong assumption can send TCP replies to another shard.
  [Ethdev](../architecture/device.md) still checks the key, hash inputs and indirection table.
  Set the option back to `UNKNOWN` and rebuild to restore the default.
- `BUILD_DOCS` - generate the Doxygen API site (target `docs`); OFF by default so a normal
  build does not require Doxygen

## Building the docs

The Doxygen site is behind `BUILD_DOCS`, off by default so ordinary builds do not need
Doxygen installed:

```bash
cmake --preset debug -DBUILD_DOCS=ON
cmake --build build/debug --target docs
```

The generated site lands at `build/docs/html/index.html`; open it in a browser. The
`Doxyfile` (`docs/doxygen/Doxyfile`) indexes `README.md`, `docs/roadmap.md`, `docs/architecture`,
`docs/guides`, `docs/benchmarks`, `common` and `fixtures`, and uses the vendored doxygen-awesome-css
theme, so the architecture pages, the guides and the benchmark pages appear alongside the generated API
reference.
