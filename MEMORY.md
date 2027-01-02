# Aloe engineering notes

Look up a symptom here when working in an unfamiliar area. Keep each finding near its topic,
explain the cause and give a way to check it. Replace stale entries when behavior changes.
Put API contracts in the [module docs](docs/architecture/) and reproducible regressions in tests.

## Builds and diagnostics

- Before raising the Quill pin, build `Aloe.Tests.Unit.Log`. Quill 14.1.0 rejects the
  explicit `log_statement<false>` in [the wrapper](common/log/log/log.hpp).
  Quill 13.0.0 accepts it. A header-only check must instantiate a log call to catch this.
- Clang 22.1.8 reports `-WTU-local-entity-exposure` when an exported inline function
  returns `stdexec::just(v) | stdexec::then(f)` with stdexec 2026-05-25#1.
  The same module interface compiles with 2026-11-02. GCC 16.2.1 can compile
  `#include <stdexec/execution.hpp>` with `-fmodules` on both versions. These
  small probes leave the full build and tooling untested with modules.
- An incremental GCC build has left stale objects after a shared struct changed layout.
  If scenario tests suddenly abort or report impossible packets after such a change, try
  `cmake --build --preset gcc-debug --clean-first` before diagnosing the protocol.
- GCC catches shadowing Clang misses, including a fixture's inherited `port` member.
  Qualify the right side of aliases that reuse a type name to avoid `-Wchanges-meaning`.
- [clang-tidy](.clang-tidy) omits `readability-static-accessed-through-instance` because it flags
  stdexec awaits. Strict downcast checking also flags intrusive `Work` and `Timer` callbacks.
  Keep suppressions narrow and explain intentional exceptions beside the code.
- When a method mutates owned state through a pointer, `core::force_non_const(this)` documents
  the mutation for clang-tidy. A non-owning handle can usually keep the method `const`.
- CMake wraps diagnostic text according to path length. Collapse whitespace before comparing configure output.
- Register `core` unit tests in [the parent CMake file](tests/unit_tests/common/CMakeLists.txt).
  Each core library has its own test binary.

## Clocks and runtime

- The [TSC clock](docs/architecture/core.md) needs invariant TSC and the kernel's `tsc` clocksource.
  Calibrate before spawning threads so a refusal can throw during setup. A first calibration
  inside `now()` can terminate the process. On an incompatible VM use `-DUSE_TSC_CLOCK=OFF`,
  as CI does. Test changes to the TSC path locally with it enabled.
- A [shard](docs/architecture/runtime.md) receives packets before running ready tasks. A queued
  SYN can beat the first `accept`. If traffic can arrive at startup, call `ensure_listener(port)`
  before `start()` or wait for all listeners before connecting.
- Await only the owning shard's senders and child tasks. Pass trivially copyable senders directly.
  `Work` contains an atomic and cannot move. Keep queued operation states at stable addresses.
- A runtime `send` borrows its input through completion. An error can follow a partial commit.
  Retrying the full buffer can duplicate bytes. See [stream semantics](docs/architecture/stream.md).
- Keep `log::Logging` alive through the last `Logger::flush()`. A flush waits for the backend.

## Fabric and device queues

- `ShardQueue::transmit` moves the packet only on success and tries to flush a full ring once.
  To force refusal, fill a one-slot ring against a device accepting zero packets, then send again.
  The [fabric](docs/architecture/fixtures.md) itself accepts every transmit.
- Call `Fabric::advance(now)` each tick for delayed frames and `OnStep` loans. The queue's next
  receive or transmit releases finished loans. Use `LoanReturn::Held` to keep a loan outstanding.
  Check `loans_outstanding(queue)` before port destruction, which silently releases loans.
- `Action::Reorder` holds until the next delivery or advance. With delay enabled, the held frame
  can arrive first. Script a longer `Delay` for the frame that should arrive second.
  For reproducible impairment use the fabric's seeded engine. Standard distributions vary by library.
- Unknown unicast MACs have no recipient. Inspect the retained segment to check its destination.
  An IPv4 frame the wire parser rejects reaches queue zero without a hash or checksum verdict.
  `tcp_frame` with `Checksums::Wrong` keeps the IPv4 checksum valid so TCP sees the error.

## Neighbours and scenarios

- Name the [neighbour policy](docs/architecture/net.md) explicitly in tests or exercise both.
  `USE_STATIC_ARP` selects the default. Static TCP needs a nonempty table, including any configured
  gateway. A learning fixture should check that seeding a new peer with `learn` returns `Created`.
- An ARP request for our address can create a provisional entry. Its first lookup triggers a refresh.
  Only a reply to this shard's request renews confirmation. Advancing time through TIME-WAIT
  can also age a learned entry and add an ARP request to the next burst.
- CTest lists one scenario binary. Filter individual [scripts](docs/architecture/scenario.md) with
  `--gtest_filter='Scenario.tcp/close/*'` on that binary. Use `?` for a hyphen in a filename
  because GoogleTest treats `-` as the start of exclusions.
- Each inbound script line drains and flushes separately. Test a single burst in the brick.
  To catch an early send, give the ACK that unlocks it a later timestamp. A script's `write`
  checks the count accepted immediately. Write the remainder after injecting the ACK.
- A script's outbound `TS val` and inbound `ecr` share the first timestamp the stack sent as their base.
  One script drives one four-tuple. A closing connection may still occupy it after `close(fd)`.

## TCP data and windows

- A read view iterates chunks. `size_bytes()` counts bytes. Keep the view an unsized forward
  range and discard it on `consume`, the next TCP `process` or release.
- Enable timestamps, window scaling and SACK on `frames::TcpPeer` before the handshake when needed.
  Read `payload_mss()` from the connection. At MTU 1500, timestamps reduce it from 1460 to 1448.
  Four SACK blocks and timestamps exceed the TCP option space.
- Script `win` and `stack_window()` are raw fields. Use `stack_window_bytes()` for scaled bytes.
  SYN windows are unscaled. Later rounding can push the advertised edge beyond `receive_budget()`.
  For a storage bound use the receive slots and MSS. A small fixture pool can run out before
  the default segment cap, so set the cap explicitly in tests of that limit.
- A send writer can run before a refusal. Consume only the prefix actually accepted for echo.
  Consuming early hides the backpressure exercised by the
  [window regressions](tests/integration_tests/soak/test_tcp_soak.cpp).
- To exercise the immediate ACK for two full segments, deliver both in the same `process` call.
  Sending an ACK at flush or on a reply resets the count. A zero-window probe can increment
  `dropped_out_of_window`. Repeated challenge ACKs share a per-connection rate limit.

## TCP timers and close

- A rearming timer fires once per wheel advance even when the step spans several deadlines.
  Advance one retry interval at a time. Set `rto_min` at least as high as the wheel resolution.
- Fixture handshakes often measure zero RTT. Give the handshake a nonzero round trip to test
  RACK's reordering window. The [RTT estimator](common/tcp/connection/detail/rtt_estimator.hpp)
  applies the floor inside `srtt + max(4 * rttvar, rto_min)` and caps the result at `rto_max`.
- With SACK a tail probe can precede the RTO. Raising `tail_probe_ack_delay` can move the probe
  to the RTO deadline. Leave SACK off to isolate the RTO. Without timestamps a retransmission's
  ACK gives no RTT sample, which can prevent a second probe.
- Have `TcpPeer` observe retransmissions with `see` before acknowledging them. An older echoed
  timestamp may trigger recovery undo. A lost segment awaiting retransmission blocks new writes.
  A partial ACK that leaves previously SACKed data at the head can trigger the reneging timer.
- Each established connection reserves a send node for FIN. Test data exhaustion by sending
  until refusal. After close, check `slots_in_use()` separately from `table_size()`. A closed
  connection can retain its slot after leaving the flow table.
- `release()` invalidates the handle. Save the index first to inspect stack-owned state.
  An active close can keep both flow and slot until TIME-WAIT expires. Keepalive, FIN-WAIT-2
  and TIME-WAIT reuse one timer node, so rearming it can mask a missing cancellation.

## DPDK and benchmarks

- Initialize EAL once per test process with `EalEnvironment`. A closed port needs a fresh
  virtual device. EAL pins the main thread and children inherit its affinity mask.
- `net_ring` loops each queue back to itself. Use cross-connected rings for two peers.
  Keep `RingPairConfig::name` within 15 characters to leave room for DPDK's prefixes and suffixes.
- Tap signals can interrupt `poll`. Retry `EINTR` against the original deadline. For per-segment
  netem impairment, set `gso_max_segs` to one before connecting and restore it afterward.
  Keep transmit checksum offload disabled on tap because the driver can alter lent mbuf offsets.
- The [tick-to-trade harness](docs/benchmarks/tick-to-trade.md) needs `-m 128` with `--no-huge`.
  An inline peer cannot resolve ARP while waiting for the stack to step. Use separate cores
  for `--arp-on-wire`. Long gaps between ticks can trigger a retransmission before the next ACK.
- A starved runtime thread can produce an extra bare ACK in `Aloe.Tests.Integration.Benchmarks.Levels`.
  If `pure_acks_seen` is one, compare with the base branch under similar load before drawing conclusions.
  DPDK's uninstrumented ring transfers can also obscure synchronization in a TSan benchmark build.
