# Scenario Module

The scenario module (`fixtures/scenario/`) runs scenario scripts in packetdrill's syntax against the TCP brick:
`tcp::Stack` over `net::Ipv4<fabric::Port, NeighboursT>`, of either neighbour policy, on the [fabric](fixtures.md),
with no root, no hugepages and no network card. A script injects the peer's segments at given times, asserts what the
stack sends and when, and drives the application side with socket calls the runner binds to the brick's verbs.
Everything is reached through the umbrella `#include <aloe/scenario>` (`export/aloe/scenario`), and targets link
`Aloe::Fixtures::Scenario`. It depends on [`tcp`](tcp.md), [`net`](net.md), [`loop`](loop.md), the `fabric` and
`frames` [fixtures](fixtures.md), [`wire`](wire.md) and [`core`](core.md), and contains no gtest: it reports results
as values.

The scripts are Aloe's own. Linux's packetdrill corpus is the reference for what Linux does, read and never
copied: packetdrill's scripts and the kernel's in-tree ones are GPL-2.0, and Aloe is BSD-3-Clause. A script is
written from the RFCs and from what Aloe does, and its opening comment says where Linux would differ.

## Key types

- **`aloe::scenario::Script`**, **`parse_script(text)`**, **`ParseError`** -- the parsed model: the events in
  order, each with its `TimeSpec`, its 1-based source `line` and a `PacketLine`, `IcmpLine` or `CallLine`; the
  script's `tolerance` when it sets one; the `TcpConfig` fields its `--tcp_*` lines set (`ScriptTcpOptions`);
  and the policies it runs under (`CongestionChoice`: `NewReno`, `None` or `Both`). `parse_script` returns
  `std::expected<Script, ParseError>`; a `ParseError` carries the line, the column and what was wrong.
- **`aloe::scenario::Harness`**, **`HarnessConfig`** -- a fabric with the stack's port and the peer's port, and the
  bricks over queue 0 of the stack's port, `ShardQueue`, `Ipv4`, `TimerWheel` and `tcp::Stack`, with the peer's MAC
  known to the IP brick before any frame: over `net::StaticNeighbours` the peer is the one entry of its table, over
  `net::LearnedNeighbours` it is seeded into the learned table. The defaults put the stack at 10.0.0.2 with port 8080
  for `bind` and the peer at 10.0.0.1 with port 40000 and the initial sequence number 1000000; they give the fabric no
  checksum offloads (`offloads` picks `EmulatedOffloads::None` or `Checksums`), the wheel a resolution of one
  millisecond, TCP its default `TcpConfig`, which `configured(config, script)` overrides with the script's `--tcp_*`
  lines, and the learned entry a lifetime of an hour (`arp_lifetime` is `LearnedNeighboursConfig::reachable` and
  `expire` is twice it; the static harness does not read it). `inject`, `step`, `flush` and `collect` are the parts
  the runner composes; a `Collected` is one frame the peer's port received, parsed, with a verdict on each checksum
  the stack wrote.
- **`aloe::scenario::Runner`**, **`RunnerConfig`**, **`Failure`**, **`format(failure, path)`** -- `Harness` and
  `Runner` run the brick under `tcp::NewReno` over a learning IP brick; `NoCongestionHarness` and `NoCongestionRunner`
  are the same classes over `tcp::NoCongestionControl`; `StaticHarness`, `StaticNoCongestionHarness`, `StaticRunner`
  and `StaticNoCongestionRunner` are the four over a static IP brick (`BasicHarness<CongestionControl, NeighboursT>`
  and `BasicRunner<HarnessT>` are the templates). The scripts binary registers each script once per policy its
  `--congestion` line allows, once per neighbour policy and once per checksum mode, as
  `<path>/<NewReno|NoCongestion>/<Static|Learned>/<NoOffloads|Checksums>`. `Runner{harness, script, config}.run()`
  executes the script once and returns `std::expected<void, Failure>`. `RunnerConfig` holds the `tolerance`, one
  millisecond unless the script's `--tolerance_usecs` says otherwise, and `any_bound`, how long a `*` line waits, 120
  seconds. A `Failure` is the script line and a message in the script's notation; `format` writes it as
  `path:line: message`.
- **`Runner::Observer`** receives four arguments after each successful event settles. Register it with
  `runner.observe(observer)` before `run()`. The runner passes the event, a span of `Live` connections in
  descriptor order, the `Peer` and a span of `Unreachable` reports for that event. Both spans are valid
  only during the callback. A connection handed to the stack by `close` keeps its former descriptor in
  the live list until the stack frees its slot.
- **`aloe::scenario::Capture`**, **`CapturedLine`**, **`CapturedConnection`**, **`CapturedEntry`**,
  **`to_json(script, congestion, neighbours, lines)`** -- an observer that records each connection's state after every
  line, for the [design page](../design/); `StaticCapture` and the other two are the same class over the other
  harnesses (`BasicCapture<HarnessT>`). See [Capturing the state](#capturing-the-state).
- **`aloe::scenario::Peer`**, **`ObservedSegment`** -- the other end's sequence bookkeeping. `observe` turns a
  frame the stack sent into an `ObservedSegment` in the script's relative numbers, fixing the stack's initial
  sequence number and its port from the first segment it sends with SYN set, its SYN or SYN-ACK; `sequence` and
  `acknowledgement` map a script's inbound relative numbers to absolute ones. `outbound_sack_base()` is the
  peer's initial sequence number, the base of sack blocks in segments the stack sends; `inbound_sack_base()` is
  the stack's, or zero until it is known, the base of sack blocks a script injects. `observe` also fixes the
  stack's timestamp base, `stack_timestamp_base()`, the value of the first segment the stack sends with the
  option, and writes every outbound `TS val` relative to it; `inbound_timestamp_base()` is that base, or zero
  until it is known, which an inbound line's `ecr` is relative to. `ObservedSegment` lives in `script.hpp`,
  beside the packet line it is matched against.
- **`aloe::scenario::match(line, seen, sack_base)`** -- nothing when the segment satisfies the line, else the
  first difference: `flags differ`, `sequence differs`, `ack differs`, `window differs`, `urgent differs` or
  `options differ`.
- **The notation** -- `describe(line, sack_base)` and `describe(segment, sack_base)` write a packet line or a
  segment the stack sent as a script would, `> S. 0:0(0) ack 1 win 65535 <mss 1460,nop,nop,TS val 0 ecr 100>`;
  `encode_options(options, sack_base, timestamp_echo_base)` and `describe_options` turn an option list into
  header bytes and back; `format_time` writes a stamp as seconds since the script's start, `+0.010000`.

## Usage

Aloe's scripts run through one test binary, but the module needs no gtest. A test of any framework parses a
script, builds a harness and runs it:

```cpp
#include <aloe/scenario>

const auto script = aloe::scenario::parse_script(text);
if (!script) {
    std::println("{}:{}: {}", path, script.error().line, script.error().message);
    return false;
}
aloe::scenario::Harness harness{aloe::scenario::HarnessConfig{.offloads = aloe::fabric::EmulatedOffloads::Checksums}};
aloe::scenario::Runner runner{harness, *script};
if (const auto result = runner.run(); !result) {
    std::println("{}", aloe::scenario::format(result.error(), path));
    return false;
}
return true;
```

A harness and a runner serve one script; the next script gets fresh ones.

## The script language

The runner accepts this subset of packetdrill's syntax and fails a script at parse time, naming the line and
the column, for anything outside it:

- **Comments and blank lines.** `//` to the end of the line, inside a quoted string too.
- **Option lines** before the first event, each at most once: `--tolerance_usecs=n`; `--tcp_rto_min_ms`,
  `--tcp_rto_max_ms`, `--tcp_rto_initial_ms`, `--tcp_user_timeout_ms`, `--tcp_fin_wait2_timeout_ms`,
  `--tcp_time_wait_ms`, `--tcp_keepalive_idle_ms`, `--tcp_keepalive_interval_ms` (milliseconds), `--tcp_retries`,
  `--tcp_data_retries`, `--tcp_released_retries`, `--tcp_keepalive_probes`, `--tcp_retransmit_defers` (0 to 255),
  `--tcp_send_segments`, `--tcp_timestamps=0|1`, `--tcp_receive_segments`, `--tcp_receive_window`, `--tcp_sack=0|1`,
  `--tcp_window_scaling=0|1`, `--tcp_delayed_ack_ms`, `--tcp_tail_probe_ack_delay_ms`, `--tcp_challenge_ack_interval_ms`
  and `--tcp_min_peer_mss`, which set the harness's `TcpConfig` for that script (`configured(config, script)` applies
  them); and `--congestion=newreno|none|both`, the policies the script runs under (`both` when absent). Any other name
  is a parse error, and so is an option line after the first event, so the dialect grows deliberately.
- **Backtick lines** are a parse error: the runner has no shell, and what a corpus script sets that way is the
  harness's configuration.
- **Event times.** `+t` after the previous event, `t` since the script's start, a window `t1~t2` or `+a~+b`, and
  `*` for any time, with `t` an integer or a decimal number of seconds.
- **TCP packet lines.** `<` for what the peer injects, `>` for what the stack must send. Flags from the letters `S`,
  `F`, `R`, `P` and `U`, with `.` for ACK alone or as a suffix (`S.`, `P.`, `F.`, `R.`) and `-` for none; then
  `first:last(length)`, where `last - first` must equal `length`; then `ack n`, `win n` and `urg n`, each at most
  once; then an option list in angle brackets, comma-separated, of `mss n`, `nop`, `eol`, `sackOK`, `wscale n`,
  `sack a:b c:d` and `TS val v ecr e` in any order, or `<...>` for any options. A sack option's blocks are
  separated by spaces, as in packetdrill, since a comma starts the next option: `<sack 1001:2001 3001:4001,nop,nop>`.
- **ICMP lines.** The peer can inject an error quoting a TCP segment sent by the stack. For example,
  `+0 < icmp unreachable frag_needed mtu 1200 [1:1449(1448)]` reports a 1200-byte next-hop MTU. The
  bracketed range follows the TCP length rule above and defaults to `[0:0(0)]`. Its first number uses
  the same base as an inbound `ack`. The runner quotes the IPv4 header and first eight TCP bytes of the
  latest observed transmission with that start and payload length. For an unsent range it builds a
  synthetic quote. The peer reports from its own address.
  The type is `unreachable`, `time_exceeded`, `parameter_problem`, `source_quench` or `redirect`. Only
  `unreachable` takes an optional code word, defaulting to `net_unreachable`. Only `frag_needed` accepts
  `mtu N`. Outbound ICMP, `id`, raw and UDP quotes and numeric type or code names are parse errors.
- **Call lines.** `name(arguments) = result`, with an errno word after a `-1` and an optional `(text)` after
  that, as `= -1 EINPROGRESS (Operation now in progress)`. Arguments are integers, `...`, bare words
  (`SOCK_STREAM`, `IPPROTO_TCP`, `SO_REUSEADDR`, `O_RDWR|O_NONBLOCK`), a bracketed value (`[1]`) or a quoted
  string. The parser keeps calls generic; the runner decides which names it binds.

IPv4 header information in parentheses or brackets, `udp`, `gre` and `mpls` lines, unknown flag letters
and unknown TCP options are parse errors too, and so is anything left on a line after what it should hold.

## The binding to the brick

A script is written from the stack's side, as packetdrill's are: `>` is what the stack sends, `<` what the peer
injects, and the calls are the application. The runner keeps its own table of descriptors, numbered as the script
numbers them, and binds the calls to the brick's verbs. A call it does not bind fails the script with its name
and line, never silently:

| Call                                                                     | Binding                                                                                                                                                                                      |
|--------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `socket(..., SOCK_STREAM, IPPROTO_TCP) = n`                              | Opens descriptor `n`, bound to nothing yet. A negative `n` or one in use fails.                                                                                                              |
| `setsockopt(n, SOL_SOCKET, SO_REUSEADDR, [1], 4) = 0`, and `TCP_NODELAY` | Accepted and ignored: Aloe reuses ports and has no Nagle. Any other option fails as `unbound call setsockopt(<option>)`.                                                                     |
| `fcntl(n, F_SETFL, O_RDWR\|O_NONBLOCK) = 0`                              | Accepted and ignored: every verb is non-blocking.                                                                                                                                            |
| `bind(n, ..., ...) = 0`                                                  | Binds `n` to the harness's `stack_port`.                                                                                                                                                     |
| `listen(n, backlog) = 0`                                                 | `tcp.listen(port)` on a bound socket, which becomes a listener. A `ListenError` fails with its name.                                                                                         |
| `accept(n, ..., ...) = m`                                                | Takes the oldest connection the stack raised `Accepted` for and makes it descriptor `m`. With none pending the call is unsatisfied.                                                          |
| `connect(n, ..., ...) = 0`, or `= -1 EINPROGRESS (...)`                  | `tcp.connect` to the harness's peer at the call's stamp; `n` becomes the connection. A `ConnectError` fails with its name.                                                                   |
| `write(n, ..., count) = m`, `send(n, ..., count, 0) = m`                 | `prepare` and `commit` while `prepare` allows, up to `count` bytes filled with `frames::pattern`. Passes when the bytes accepted equal `m`, which may be fewer than `count`.                 |
| `read(n, ..., count) = m`, `recv(n, ..., count, 0) = m`                  | `m > 0` needs `min(unread, count) == m` and consumes `m` bytes; `m == 0` needs the peer's FIN with nothing unread; `-1` needs its errno word's condition. Nothing unread yet is unsatisfied. |
| `close(n) = 0`                                                           | On a listener, `unlisten`. On a connection, Linux's `close(2)`: with bytes unread `release()` alone, a RST; else `shutdown_write()` then `release()`, the stack ending it. `n` is free at once.       |
| `shutdown(n, SHUT_WR) = 0`                                               | `shutdown_write()` on the connection, which stays readable.                                                                                                                                           |
| anything else                                                            | Fails as `unbound call <name>`: `getsockopt`, `poll`, `epoll_*`, `ioctl`, `sendfile` and the rest.                                                                                           |

The errno words a `read` or `recv` of `-1` may expect: `EAGAIN` (a live connection, nothing unread, the peer
open), `ETIMEDOUT` (the connection ended `TimedOut`), `ECONNRESET` (`Reset` after it was established),
`ECONNREFUSED` (`Reset` before it was, a RST answering our SYN) and `EHOSTUNREACH` (`NeighbourUnresolved`).
For `Unreachable` the runner saves the report before releasing the slot. A `time_exceeded` report gives
`EHOSTUNREACH`, a `parameter_problem` gives `EPROTO`, and `unreachable` follows Linux's code mapping.

| Destination unreachable code word | errno |
|---|---|
| `net_unreachable`, `net_unknown`, `net_prohibited`, `net_unreachable_for_tos` | `ENETUNREACH` |
| `host_unreachable`, `host_prohibited`, `host_unreachable_for_tos`, `packet_filtered`, `precedence_violation`, `precedence_cutoff` | `EHOSTUNREACH` |
| `protocol_unreachable` | `ENOPROTOOPT` |
| `port_unreachable` | `ECONNREFUSED` |
| `frag_needed` | `EMSGSIZE` |
| `source_route_failed` | `EOPNOTSUPP` |
| `host_unknown` | `EHOSTDOWN` |
| `source_host_isolated` | `ENONET` |

These errors end the connection only when the quote identifies the start of a submitted SYN, SYN-ACK,
data segment or FIN still outstanding. TCP ignores quotes of pure ACKs, bare probes and SACKed segments.
Source quench and redirect are ignored. An accepted `frag_needed` ends the connection with the reported
MTU available for diagnosis. The stack never splits the segment or retries it at a smaller size.

Any other errno word fails as `unbound errno <word>`. A `read` that asks for data of a connection that has ended fails with the
event that ended it. An unsatisfied `accept`, `read` or `recv` fails as `<name>: not satisfied:` and what it found
at the descriptor: the unread count, whether the peer closed and the state, or the event that ended it.

The peer's side follows from the harness. Inbound lines become frames from the peer's MAC, address and port to
the stack's `stack_port`, or to the stack's ephemeral port once its SYN has been seen, with a window of 65535
when the line writes none and a payload of `frames::pattern`. The peer's initial sequence number is not zero, so
a stack that assumed zero would fail. Inbound sequence numbers are relative to it, and inbound acknowledgements
to the stack's initial sequence number, read from its SYN or SYN-ACK. Outbound numbers are checked the other way
round. Before the stack's number is known, an inbound acknowledgement and an outbound sequence number are taken
as written, which is why a script that sees no handshake writes absolute numbers. A second connection on the same
four-tuple, opened by a SYN the wait in `TimeWait` takes, keeps the first one's bases: its numbers are relative to the
first connection's initial sequence numbers, so its SYN-ACK, at the old SND.NXT + 65537, reads `65539` after a close at
2, as `close/time-wait-syn-opens-anew` writes it. An inbound line must write its options rather than `<...>`, as
whole 32-bit words (`pad with nop`), and cannot carry `urg`, which the frame builder has no field for. ARP never
appears in a script: the peer's MAC is known before it starts, from the static table or from a learned entry with a
lifetime of an hour, beyond the `*` bound and the longest retry schedule.

Timestamps are relative too, to the value of the first segment the stack sent with the option, its SYN or
SYN-ACK. An outbound `TS val` is matched less that base, so the SYN shows `TS val 0` and a segment sent 200 ms
later `TS val 200`, exact on the virtual clock; an outbound `ecr` is matched as written, the value of the inbound
line it echoes. An inbound `TS val` is injected as written, and an inbound `ecr` is written relative to the same
base, zero until the stack has sent one, which the runner adds back, so a script echoes the stack's `TS val` as
its outbound lines show it.

## Time and matching

**The clock is virtual.** It starts at the epoch and moves only as the script asks, one wheel resolution at a
time. One step is: `now += resolution`, `fabric.advance`, a receive pass through IP and TCP at the new stamp over
whatever the fabric delivered to the stack's port (usually nothing), `tcp.process_errors(ip.errors(), now)`,
`wheel.advance`, a drain of the stack's
events (which binds them to the descriptors and releases a connection whose terminal event arrived),
`tcp.flush`, `queue.flush`, and then every frame the peer's port received joins the runner's queue of sent
segments, stamped with `now`.

**Inbound lines and calls act at their nominal time,** with no tolerance: the runner steps up to that stamp,
injects or calls, then drains, flushes and collects at the same stamp, so a `+0 >` line right after one is
checked against what that action produced. A call runs after the step's process, wheel advance and drain, so a
call written at a timer's nominal time finds the timer's event. An `accept`, `read` or `recv` written with a
window is retried once per step until its result holds or the window closes, which is how a script waits for an
event without knowing its exact tick; every other call runs once, at the window's start.

**An outbound line takes the head of the queue.** The runner steps until the queue is not empty or the line's
window has closed, then matches the head against the line and checks that its stamp lies in the window, widened
by the tolerance on both sides. A relative time counts from the previous event's actual time: for an outbound
line, the stamp of the segment it matched; for the others, the stamp of the action. A `*` line's window runs
from the script's start to `now` plus `any_bound`, so a segment that was already waiting is never early for it.

**Segments wait in order, as in packetdrill.** The queue keeps what the stack sent with its stamps, and outbound
lines take segments in order across the inbound lines and calls between them, so the three segments of one
`write` can be acknowledged one by one. A segment the script did not expect is caught in one of three places:
at the next outbound line, whose head it is and does not match; by its stamp, outside the window of the line it
would have matched; or at the end of the script, where a queue that is not empty fails it.

**Matching.** An outbound line matches a segment when every field it states agrees: the flags exactly; the
relative range and the length; `ack`, `win` and `urg` when written; the option list byte for byte when written,
any options for `<...>`, and no options when none is written. Ports and addresses are not matched, as
packetdrill does not match them. The IPv4 and TCP checksums of every segment the stack sends are verified
whatever the line says, and every script runs in both checksum modes of the fabric, so a script that passes has
checked the software path and the offload path.

A failure names the line, what was expected and what the stack sent, both in the script's notation, with stamps
in seconds since the start and the window as written, before the tolerance:

```
tests/scenarios/tcp/close/remote-fin-then-local-close.pkt:13: expected "> F. 1:1(0) ack 2 win 65534 <nop,nop,TS val 0 ecr 100>" at +0.000000; the stack sent "> . 1:1(0) ack 2 win 65534 <nop,nop,TS val 0 ecr 100>" at +0.000000: flags differ
```

A mismatch says so first: `early:`, `late:`, `missing:`, `unexpected:` or `bad checksum:`. A call failure (`unbound call ...`, `read: not satisfied: ...`) names the call instead.

## Limits

What the runner does not model yet, which a script author needs to know:

- The runner releases a connection at its first terminal event, `Closed`, `Reset`, `TimedOut`, `NeighbourUnresolved` or `Unreachable`, so
  whatever was unread is gone after it. After a `shutdown`, the peer's data and its FIN complete the close, which
  raises `Closed` as the connection enters `TimeWait`, and a later `read` fails where Linux would return the data.
- `close(n)` frees the number `n` at once, but the connection it handed to the stack keeps its four-tuple until it
  ends, and a script drives one four-tuple: no second connection can be accepted while the close is under way, and
  after a close the stack began only the end of the wait, or a SYN the wait takes as newer, frees it, as in
  `close/time-wait-syn-opens-anew`.
- When a SYN the wait takes opens a new connection in the slot the closed one held, the capture lists the new one under
  the closed one's descriptor until the `Accepted` that names it.
- `close` in SynSent frees the connection and sends nothing, since `release()` sends no RST there; closing a listener
  leaves the connections it had accepted and `accept` had not taken where they are.
- Each inbound line is its own tick: the runner drains, flushes and collects after every one, so two inbound lines are
  never one `process` call. What a real loop sees from a burst in one call, such as the three ACKs at once and the one
  at the flush that answer four segments above a gap, is a test of the brick, not a script.
- The runner does not advance the clock after the script's last line, so a script that asserts the stack stays
  silent for a while needs a later line to take the clock there.
- `send` and `recv` flags must be `0`, `shutdown` takes only `SHUT_WR`, and `setsockopt` binds only
  `SO_REUSEADDR` and `TCP_NODELAY`.
- An inbound option list must fit TCP's 40 bytes; the runner does not check that yet, and the frame builder's
  assertion is what stops a longer one.
- A script drives one four-tuple: the peer takes the stack's initial sequence number, its port and its timestamp
  base from the first SYN or SYN-ACK the stack sends, and numbers a second connection on that four-tuple from them
  too.
- A `write` cannot wait. The brick has no send buffer, so a `write` accepts what the windows and the send cap
  allow at its stamp, the script says how much with its result, and it writes the rest after the ACK it injects;
  a `write` that waited for a later line's ACK could never finish in a runner that runs every line in order.
- The busy rule's deferral and copy cannot be scripted: they need a port that holds its loans and a
  `return_loans` between lines. They are unit tests over a fabric port with `LoanReturn::Held`.

## Writing and running a script

A script lives under `tests/scenarios/tcp/<area>/<name>.pkt`. It starts with a comment saying what it asserts
and, where Linux would behave differently today, how. It writes `win` on outbound lines where the value is known,
since a field a line leaves out is not checked. Nothing else registers it: the scripts binary finds every `.pkt`
under `tests/scenarios/` at run time and registers one test per policy its `--congestion` line allows, per neighbour
policy of the IP brick and per checksum mode of the fabric, named
`Scenario.tcp/<area>/<name>/<NewReno|NoCongestion>/<Static|Learned>/<NoOffloads|Checksums>`: eight for a script that
names no congestion policy, four for one that names one. CTest lists one entry, the binary, as it does for every test
binary; a gtest filter selects an area, a script or a policy:

```bash
cmake --build --preset debug --target Aloe.Tests.Unit.Scenarios
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios --gtest_filter='Scenario.tcp/close/*'
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios --gtest_filter='Scenario.tcp/rto/fin?retransmitted*'
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios --gtest_filter='Scenario.*/NoCongestion/*'
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios --gtest_filter='Scenario.*/Static/*'
```

In a filter, `-` starts the patterns to exclude, so a name with a dash in it is matched with `?` in its place. A
failing script prints `path:line: message` with both segments in the script's notation, as above.

## Checking ACK shortcuts

`Aloe.Tests.Unit.AckEquivalence` runs every script in its permitted congestion, neighbour and
checksum modes. One executable uses normal TCP. A separate test build of the same runner
defines `ALOE_TEST_GENERAL_ACKS` to send every ACK through the general procedure and every
retirement through the range loop. The production targets have no runtime switch.

Both runs must first satisfy the script. The test then compares captured state after every
line, including congestion and recovery, outstanding data, writable credit, pending timer
count, RTT samples and pool availability. A mismatch names the script, configuration, line
and changed fields. The comparison complements tests for event delivery and timer deadlines,
which are not fully described by a capture.

```bash
cmake --build --preset debug --target Aloe.Tests.Unit.Scenarios Aloe.Tests.Unit.AckReference
ctest --preset debug -R AckEquivalence --output-on-failure
```

## Capturing the state

A script checks what the stack sends; the capture records what the stack holds. `scenario_capture`, built beside the
scripts binary, runs one script over the brick and prints, as one JSON document, the state after every script line:

```bash
cmake --build --preset debug --target Aloe.Tests.Unit.ScenarioCapture
./build/debug/tests/unit_tests/scenarios/scenario_capture tests/scenarios/tcp/rto/data-retransmitted-after-rto.pkt
./build/debug/tests/unit_tests/scenarios/scenario_capture <script> --congestion none --neighbours learned
```

It runs NewReno when the script's `--congestion` line allows it, over the static brick, with no checksum offloads; a
script that fails prints the runner's `path:line: message` on standard error, nothing on standard output, and exits 1.
The document names the script and the two policies, then holds one entry per script line, in order: `line`, the
script's source line; `stack`, the shard's free shared receive nodes and retransmission-queue nodes (`nodes_available`,
`send_nodes_available`) with the timer count (`pending_timers`), RTT sample count (`rtt_samples`)
and ACKs showing reordering (`reordering_seen`), and `connections`, one object per connection the script holds a descriptor for, in
descriptor order. A passive open's connection appears from its `accept`, and one `close(n)` handed to the stack keeps
its place under `n` for as long as its slot is taken, so the lines after the `close` show it in `FinWait1`, in
`TimeWait` and gone once its slot is free, or once a new connection takes the slot: a SYN that ends the wait opens one
there at once, in `SynReceived`, which appears under no number until its `accept`.

On the line where an ICMP error ends a descriptor's connection, the capture includes an `unreachable` array
of reports. Each holds the `descriptor`, numeric `type` and `code`, `mtu` (zero if absent) and dotted-decimal
`reporter`. The connection itself has already left `connections`. Ignored reports leave no entry.

A connection's keys are what `tcp::Connection` and `tcp::Stack` expose for tests and monitoring, and nothing more:
`state`, `mss`, the options (`timestamps`, `sack`, `window_scaling`, `window_shift`, `peer_window_shift`), `snd.una`
and `snd.nxt` (`acknowledged()` and `committed()`, relative to the stack's ISN as the script writes them, null until
the peer has seen it), `unacknowledged`, `in_flight`, `delivered`, `writable_bytes`, `queued_segments`, `reported_bytes`, `lost_bytes`,
`cwnd`, `ssthresh` (null while unset, or under a policy without one), `recovery`, `duplicate_acks`, `srtt` (null before
a sample), `rto`, `retransmit_count`, `reordering_window`, `tail_probe_in_flight`, `tail_probe_verdict_open`,
`probing`, `rcv.wnd` (`receive_window()`), `receive_budget`, `out_of_order_segments`, `out_of_order_bytes`, and
`queue`, one row per retransmission-queue entry: its relative `range`, `reported`, `lost` and whether its packet is
`lent`. Durations are microseconds. The keys are the ones `docs/design/captured-keys.js` lists, and the design page's
check runs the capture to compare its traces with a real run.

## The scripts

Each script asserts the TCP of today: a SYN with `<mss 1460,sackOK,TS val 0 ecr 0,nop,wscale 3>`; a SYN-ACK that answers
what the script's SYN offered, `<mss 1460,nop,nop,TS val 0 ecr ...>` to the MSS and the timestamps alone, which most
scripts offer; `<nop,nop,TS ...>` on every later segment of a connection that negotiated timestamps, followed on a pure
ACK by `nop,nop,sack ...` while blocks are held or a duplicate is owed; windows from a budget of half of what 512 slots
of `payload_mss()` hold, or as many as a script's `--tcp_receive_segments` names, 65535 bytes to a peer that does not scale and
370688 in units of 8 to one that does; the SYN's schedule of 1, 3, 7, 15 and 31 seconds after the first send with
`TimedOut` at 63; data and the FIN resent on the measured RTO, from 200 ms after a handshake with no round trip; on a
connection whose peer offers `sackOK`, the peer's blocks read, RACK's marks and a tail probe of the last segment sent,
two smoothed round trips after a send and 40 ms more for a lone segment, ahead of the RTO; NewReno's windows, with the
rate reduction in recovery, where a script names it; a challenge ACK, the connection's pure ACK with the edge restated,
for a RST inside the window at no exact position, a SYN past SynReceived and an ACK of unsent data or older than the
bound, at most one every 500 ms per connection, a limit the ACK for an empty segment refused shares; a close the stack
began ending in `TimeWait` for 60 seconds, where a FIN that comes again is acknowledged again; `close(n)` as Linux's
`close(2)`, which leaves the close to the stack or, with bytes unread, resets; no delayed ACK unless a script sets
`--tcp_delayed_ack_ms`; and no keepalive unless it sets `--tcp_keepalive_idle_ms`. A script that names no policy runs
under both. Its opening comment says what it pins, with the arithmetic behind every number.

A script shows a wait, RACK's or the probe's, only when its handshake has a round trip. At a round trip of zero, two
round trips are zero and so is a quarter of the shortest: a probe for several segments is due at the next tick and RACK
marks at once, and a lone segment is probed 40 ms after it left, well before the RTO, whenever its peer offers
`sackOK`. The scripts about RACK, the probe and the undo stamp the third line of their handshake, the peer's ACK of the
SYN-ACK, at `+0.010`, which gives a round trip of 10 ms, an RTO of 210 ms and, where it is not zero, a reordering
window of 2.5 ms; a script about the RTO itself keeps a peer without `sackOK`, or shows the probe first.

The limiter is tested by stamps, since a script whose lines all carry `+0` cannot tell an answer held back from one
sent early. The scripts about it send three unacceptable segments at 0, 100 and 500 ms and expect answers at 0 and
500 ms: an answer at 100 ms, which the limiter should hold back, would stand where the last line expects its own and
fail as early. A script that needs every answer sets `--tcp_challenge_ack_interval_ms=0` and says why in its opening
comment.

| Script                                                           | What it pins                                                                                                                                         |
|------------------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------|
| `handshake/passive-open`                                         | Listen, a SYN without SACK or scaling in, SYN-ACK out with `<mss 1460,nop,nop,TS val 0 ecr 100>` and `win 65535`, ACK in, `accept`.                  |
| `handshake/active-open`                                          | `connect` returns `EINPROGRESS`, SYN out with `<mss 1460,sackOK,TS val 0 ecr 0,nop,wscale 3>`, SYN-ACK in with neither, ACK out at the flush.        |
| `handshake/active-open-offers-sack-and-window-scale`             | A SYN-ACK with `sackOK` and `wscale`: both in use, and the first ACK states the budget, 370688 bytes, in units of 8: `win 46336`.                    |
| `handshake/passive-open-negotiates-sack-and-window-scale`        | A SYN that offers both is answered with both in Linux's layout; the SYN-ACK's field is unscaled, the first ACK's scaled by 3.                        |
| `handshake/options-without-timestamps`                           | `--tcp_timestamps=0`: 12 bytes of options, the MSS then `nop,nop,sackOK,nop,wscale 3`; budget 373760, `win 46595` with 1000 bytes unread.            |
| `handshake/sack-and-window-scale-off-by-config`                  | `--tcp_sack=0`, `--tcp_window_scaling=0`: the SYN-ACK carries neither; our window is at most 65535, the peer's field of 512 is 512 bytes.            |
| `handshake/syn-retransmitted-on-schedule`                        | No answer: the SYN again 1, 3, 7, 15 and 31 seconds after the first, each with the clock's value then, and `read` reports `ETIMEDOUT` at 63.         |
| `handshake/syn-ack-retransmitted-on-schedule`                    | The passive side's backoff: the SYN-ACK again 1, 2 and 4 seconds apart, then the late ACK, echoing the last, completes the handshake.                |
| `handshake/syn-ack-again-after-a-restating-ack`                  | A segment past the edge in SynReceived is answered with `win 8192`; the SYN-ACK again, after a SYN 500 ms later or its timer, states 65535.          |
| `handshake/syn-to-closed-port-is-reset`                          | No listener: `R.` with sequence 0, acknowledging the SYN.                                                                                            |
| `handshake/stray-ack-in-listen-is-reset`                         | An ACK to a listening port with no connection: `R` at its acknowledgement number.                                                                    |
| `handshake/bad-ack-in-syn-received-is-reset`                     | An ACK of 5 in SynReceived draws `R` at 5, not limited; the half-open slot stays, and the right ACK then completes the handshake.                    |
| `handshake/rst-in-syn-received-ends-the-half-open-connection`    | A RST at 101 in SynReceived frees the half-open slot in silence, with no challenge; the handshake's ACK then draws `R`.                              |
| `handshake/duplicate-syn-is-answered-through-the-limit`          | The peer's SYN again at 0, 100 and 500 ms draws the SYN-ACK again at 0 and 500 ms, through the limiter, and not at 100 ms.                           |
| `handshake/syn-on-established-is-challenged`                     | SYNs in the window at 0 and 100 ms and past the edge at 500 ms: challenges at 0 and 500 ms; the connection goes on and takes data.                   |
| `handshake/syn-below-the-mss-floor-is-refused`                   | A SYN with `mss 47` takes no slot and draws `R.`; one with `mss 48` opens, and a `write` of 72 leaves as two segments of 36.                         |
| `handshake/syn-ack-below-the-mss-floor-refuses-the-open`         | `--tcp_min_peer_mss=600`: a SYN-ACK without the option, 536 assumed, draws `R` at 1, and `read` reports `ECONNREFUSED`.                              |
| `handshake/syn-payload-is-not-acknowledged`                      | A SYN with ten bytes: the SYN-ACK acknowledges 1 alone; the bytes sent again after the handshake are taken, `ack 11 win 65525`.                      |
| `icmp/connect-net-unreachable`                                   | A network error quoting the active SYN ends the connect with `ENETUNREACH`.                                                                          |
| `icmp/connect-host-unreachable`                                  | A host error quoting the SYN ends the connect with `EHOSTUNREACH`.                                                                                   |
| `icmp/connect-port-unreachable`                                  | A port error quoting the SYN ends the connect with `ECONNREFUSED`.                                                                                   |
| `icmp/connect-net-prohibited`                                    | Network access denied while connecting gives `ENETUNREACH`.                                                                                          |
| `icmp/host-unreachable-ends-data`                                | An error for outstanding data triggers a reset and `EHOSTUNREACH`.                                                                                   |
| `icmp/fragmentation-needed`                                      | A reported MTU of 1200 ends the connection with `EMSGSIZE`, a reset and no smaller resend.                                                           |
| `icmp/time-exceeded-ends-data`                                   | An expired TTL on data triggers a reset and `EHOSTUNREACH`.                                                                                          |
| `icmp/parameter-problem-ends-data`                               | A parameter problem on data triggers a reset and `EPROTO`.                                                                                           |
| `icmp/invalid-quotes-are-ignored`                                | A sequence outside the flight, inside a segment, at SND.NXT or already acknowledged leaves the connection open.                                      |
| `icmp/sacked-data-is-ignored`                                    | A SACK report disqualifies a quote even before the cumulative ACK.                                                                                   |
| `icmp/pure-ack-and-keepalive-are-ignored`                        | Quotes of a pure ACK and a bare probe leave an idle connection usable.                                                                               |
| `icmp/redirect-and-source-quench-are-ignored`                    | Neither message ends the connection even with an otherwise matching quote.                                                                           |
| `icmp/syn-ack-error-frees-half-open`                             | The SYN-ACK error frees the half-open slot in silence. The late handshake ACK draws a reset.                                                         |
| `icmp/unsent-fin-is-ignored`                                     | A FIN blocked by the peer window cannot be quoted successfully. The FIN leaves when the window opens.                                                |
| `icmp/fin-error-ends-released-close`                             | The report for a submitted FIN triggers a reset and frees the released flow.                                                                         |
| `icmp/time-wait-ignores-errors`                                  | A report for a previous FIN leaves TIME-WAIT in place. The peer’s repeated FIN still draws an ACK.                                                   |
| `data/inbound-data-is-acked-at-flush`                            | `--tcp_receive_segments=4`: data in, ACK at `+0` with the window less what is unread; a `read` sends an update only if it doubles it.                |
| `data/write-segments-by-peer-mss`                                | The peer's SYN carried `mss 1000`: a `write` of 2500 leaves as three `P.` of 988, 988 and 524, the MSS less the timestamp option.                    |
| `data/duplicate-is-acked-at-once`                                | A segment that arrives twice is answered at once with the same acknowledgement, and `read` sees its bytes once.                                      |
| `reassembly/gap-filled-delivers-the-run`                         | A segment above a gap is held and answered at once with the window restated; the one that fills the gap delivers both, acked at once.                |
| `reassembly/overlap-is-trimmed`                                  | Two held segments overlap in part: the held bytes win, the second is kept from the first one's end, and the run reads 2500 bytes.                    |
| `reassembly/covering-segment-replaces-a-held-one`                | A segment above a gap that covers a held one from its first byte replaces it; the gap filled, the run reads 2000 bytes.                              |
| `reassembly/fin-above-a-gap`                                     | A FIN above a gap is remembered: the duplicate ACK stays at the gap, and the FIN is acknowledged only once the gap fills.                            |
| `reassembly/cap-drops-the-highest`                               | `--tcp_receive_segments=4`: the lower sequence wins at the cap; a new highest is dropped, a lower one or in-order data takes its node.               |
| `reassembly/fin-on-duplicate-data-is-remembered`                 | Held data again with a FIN attached: the FIN is remembered, its number joins the block, and the filled gap takes run and FIN at once.                |
| `reassembly/fin-below-held-data-is-acked-once`                   | `--tcp_receive_segments=3`: the peer's FIN on in-order data below held data is answered by one ACK, of the FIN, with no block.                       |
| `sack/held-segment-is-reported`                                  | A segment above a gap is answered with its SACK block after the timestamps; the one that fills the gap is acked at once with no block.               |
| `sack/newest-block-first`                                        | Three segments above the gap: each ACK lists the block just changed first, then the others, most recently changed first.                             |
| `sack/three-blocks-with-timestamps`                              | Four ranges held: three blocks fit beside the timestamps, so the oldest is left out; the fourth segment is answered by the flush.                    |
| `sack/four-blocks-without-timestamps`                            | `--tcp_timestamps=0`: four blocks fit, all that are kept, in 36 bytes of options.                                                                    |
| `sack/fourth-segment-above-a-gap-is-acked-at-the-flush`          | The first three segments above a gap are answered at once with the edge restated; the fourth by the flush, whose ACK moves it.                       |
| `sack/blocks-leave-as-the-gap-fills`                             | Two gaps filled one at a time: each join drops the block RCV.NXT passed, and the last ACK carries no block.                                          |
| `sack/duplicate-below-rcv-nxt`                                   | A segment already acknowledged arrives again: dropped, and answered at once with its range as a duplicate SACK.                                      |
| `sack/duplicate-prefix`                                          | An in-order segment with 500 old bytes: the prefix is reported as a duplicate SACK on the ACK at the flush, not at once.                             |
| `sack/duplicate-of-held-data`                                    | Held data arrives again: dropped, and reported as a duplicate SACK followed by the block that holds it.                                              |
| `sack/overlapped-held-data-is-reported-at-the-join`              | An in-order segment runs 200 bytes into held data: the join reports the overlap as a duplicate SACK on the ACK it sends.                             |
| `sack/syn-ack-again-reports-no-duplicate`                        | The peer's SYN-ACK again after the handshake: a challenge ACK with the edge restated and no SACK option; a SYN is not payload.                       |
| `sack/peer-sack-blocks-are-read`                                 | `--congestion=newreno`: each report lowers what is in flight and lets a segment out; at three reported RACK's window is zero and the head goes.      |
| `sack/blocks-a-correct-peer-never-sends`                         | `--tcp_timestamps=0`: blocks past SND.NXT, reversed, at SND.UNA and over half a segment mark nothing; the tail probe goes at 30 ms.                  |
| `sack/reneging-is-met-with-a-short-timer`                        | The peer acknowledges up to a segment it had reported: the RTO is armed at max(srtt / 2, 10 ms), clears the marks and resends the head.              |
| `ack/delayed-ack-waits-for-the-deadline`                         | `--tcp_delayed_ack_ms=40`: the ACK of one in-order segment leaves 40 ms after it.                                                                    |
| `ack/delayed-ack-two-full-segments-at-once`                      | `--tcp_delayed_ack_ms=40`: two full segments' worth of bytes, two of 1448 or four of 724, is acknowledged at once.                                   |
| `ack/delayed-ack-rides-a-write`                                  | `--tcp_delayed_ack_ms=40`: a `write` before the deadline carries the ACK, and no pure ACK follows.                                                   |
| `ack/delayed-ack-not-above-a-gap`                                | `--tcp_delayed_ack_ms=40`: a segment above a gap, and the one that fills it, are still answered at once.                                             |
| `ack/ack-of-unsent-data-is-challenged`                           | Data acknowledging 2, past SND.NXT, at 0, 100 and 500 ms: dropped whole and challenged at 0 and 500 ms; sent again with ACK 1, taken.                |
| `ack/ack-older-than-what-was-acknowledged-is-challenged`         | SND.UNA 1001 after 1000 bytes acknowledged: data acknowledging 1, at the bound, is taken; data acknowledging 0, below it, is challenged.             |
| `close/local-close-then-remote-fin`                              | `close(4)`, FIN out, ACK in, the peer's FIN in, ACK out at once: `TimeWait`; the FIN again a second later is acknowledged again.                     |
| `close/remote-fin-then-local-close`                              | The peer's FIN in, ACK out at `+0`, `read` returns 0, `close`, FIN out, ACK in; a later segment is reset.                                            |
| `close/close-at-zero-window-holds-fin`                           | `close` at a zero window: no FIN, a probe at +0.2, the answer opens the window and the FIN leaves at once; the peer's ACK and FIN end it.            |
| `close/fin-waits-behind-a-full-window`                           | `close` with data filling the window: the FIN waits, unsent, until the ACK of the data, 100 ms later, makes room, then leaves at once.               |
| `close/close-fd-finishes-without-a-reset`                        | `close(4)` with nothing unread hands the connection to the stack: the FIN again at +0.2, then the peer's ACK and FIN; no RST.                        |
| `close/close-fd-with-unread-data-resets`                         | Five bytes unread: `close(4)` is `release()` alone, `R.` at SND.NXT with the timestamps and no FIN.                                                  |
| `close/data-after-close-fd-is-reset`                             | Released, then in `FinWait2`: five bytes from the peer 100 ms later draw `R` at 2, built from the segment, and free the slot.                        |
| `close/fin-wait-2-times-out`                                     | `--tcp_fin_wait2_timeout_ms=1000`: released, then in `FinWait2`, freed at +1.0 with nothing sent; the FIN at +1.5 draws `R` at 2.                    |
| `close/time-wait-ends-on-a-reset`                                | In `TimeWait` `R.` at 3 is dropped in silence and the FIN again still acknowledged; `R.` at 2 ends the wait, and the next FIN draws `R`.             |
| `close/time-wait-syn-opens-anew`                                 | A SYN at 0 with a newer stamp ends the wait: the SYN-ACK at the old SND.NXT + 65537, 65539, its TS val going on; `accept` = 5.                       |
| `keepalive/probe-after-the-idle-time`                            | `--tcp_keepalive_idle_ms=1000`, interval 500 ms, two probes: a probe at +1.0, one below SND.UNA; answered at once, the next 1.0 s after it.          |
| `keepalive/an-answer-starts-the-count-again`                     | As above: the answer to the second probe starts the count again, two more go, and at 3.5 s `R.` and `ETIMEDOUT`.                                     |
| `keepalive/unanswered-probes-end-it`                             | As above, no answer: probes at 1.0 and 1.5 s, and the expiry at 2.0 s sends `R.` at SND.NXT; `read` reports `ETIMEDOUT`.                             |
| `reset/rst-in-established`                                       | `R.` in, without timestamps: `read` fails with `ECONNRESET`, the slot is released, and a later segment is answered with `R`.                         |
| `reset/rst-to-syn-is-refused`                                    | `connect`, SYN out, `R.` in: `read` reports `ECONNREFUSED`.                                                                                          |
| `reset/rst-inside-the-window-is-challenged`                      | `R` at 101 draws a challenge, `ack 1 win 65535`; the `R` at 1 that answers it ends the connection, and `read` reports `ECONNRESET`.                  |
| `reset/rst-one-back-after-the-fin-resets`                        | `R` at RCV.NXT - 1 is dropped in silence before the peer's FIN and resets after it, at the FIN's own number.                                         |
| `reset/rst-at-the-end-of-held-data-resets`                       | With SACK, `R` inside the held range 1001:2001 is challenged, the challenge reporting the block; `R` at its end, 2001, resets.                       |
| `reset/challenges-are-limited`                                   | RSTs in the window at 0, 100 and 500 ms: challenges at 0 and 500 ms, and none at 100 ms, within 500 ms of the first.                                 |
| `rto/data-retransmitted-after-rto`                               | One segment never acknowledged: resent at the RTO, 200 ms after a zero round trip, then at twice that; the ACK of the resend ends it.                |
| `rto/backoff-ends-in-timeout`                                    | `--tcp_data_retries=3`: resends at +0.2, +0.4 and +0.8, and the fourth expiry, 1.6 s later, ends it; `read` reports `ETIMEDOUT`.                     |
| `rto/karn-skips-a-retransmitted-sample`                          | `--tcp_timestamps=0`: the ACK of a resend gives no sample, so the next resend waits the backed-off 400 ms; a new ACK resets the RTO.                 |
| `rto/echo-sample-ends-the-backoff`                               | The Karn script with timestamps: the ACK of a resend echoes it, a sample of one tick, so the backoff ends and the next resend comes at +0.201.       |
| `rto/partial-ack-resends-the-tail`                               | A partial ACK, then the timeout: the resend carries only the unacknowledged bytes.                                                                   |
| `rto/fin-retransmitted-on-rto`                                   | The FIN unacknowledged: again at +0.2 and +0.4 on the measured RTO, then the peer's ACK leaves the connection in FIN-WAIT-2, silent.                 |
| `rto/user-timeout-aborts-at-the-deadline`                        | `--tcp_user_timeout_ms=500`: a resend at +0.2, the next expiry clamped from +0.6 to +0.5, where the connection ends without a resend.                |
| `rto/resends-into-a-zero-window-keep-the-connection`             | `--tcp_data_retries=3`: five resends into a closed window, each answered, keep the connection; the window opens and the next `write` leaves.         |
| `timestamp/timestamps-off-without-the-option`                    | A SYN without the option: the SYN-ACK offers the MSS alone, no segment carries the option, and a segment holds the whole MSS.                        |
| `timestamp/timestamps-off-by-config`                             | `--tcp_timestamps=0`: a SYN that offers timestamps is answered with the MSS alone, and no segment carries the option.                                |
| `timestamp/paws-drops-an-old-timestamp`                          | A segment with an older value is acknowledged at once and its bytes are never read; the same bytes with a fresh value are taken.                     |
| `timestamp/segment-without-timestamp-is-accepted`                | A segment without the option on a timestamped connection is taken, acknowledged and read, as Linux takes it.                                         |
| `window/zero-window-is-probed`                                   | The window closes with nothing in flight: probes, pure ACKs at `snd_una - 1`, at +0.2, then +0.4 and +0.8 after the one before.                      |
| `window/window-opens-ends-probing`                               | The answer to the first probe opens the window: no probe for two seconds, and the next `write` leaves at once.                                       |
| `window/probes-unanswered-time-out`                              | `--tcp_data_retries=3`: three probes without an answer, and the fourth expiry ends the connection; `read` reports `ETIMEDOUT`.                       |
| `window/send-cap-blocks-until-acked`                             | `--tcp_send_segments=2`: `write(4, ..., 3000) = 1976`, two segments; their ACK frees both entries and the next `write` leaves.                       |
| `window/peer-without-window-scale-gets-65535`                    | A peer that offers `sackOK` and no scaling: the SYN-ACK carries no `wscale`, and the window counts bytes, at most 65535.                             |
| `window/scaled-peer-window-passes-65535`                         | `--congestion=none`, `--tcp_send_segments=64`: the peer's 1024 under scale 7 is 131072 bytes; a `write` of 80000 leaves whole.                       |
| `window/shift-above-14-is-used-as-14`                            | `--congestion=none`: a peer's scale of 15 is used as 14, so its field of 1 lets a `write` of 20000 accept 16384.                                     |
| `window/ack-of-a-segment-refused-at-a-zero-window-is-read`       | `--tcp_receive_segments=4`: data at a zero window has its ACK read, freeing our 1000 bytes, and its payload refused with an ACK at once.             |
| `window/bare-fin-at-a-zero-window-is-taken`                      | `--tcp_receive_segments=4`: a bare FIN at a zero window is taken and acknowledged with `win 0`; `read` returns 0 after the 2896 bytes.               |
| `recovery/fast-retransmit-on-three-dupacks`                      | `--congestion=newreno`, no SACK: ten segments, the first lost; the third duplicate marks it, and the rate reduction's first step resends it at once. |
| `recovery/limited-transmit-sends-two`                            | `--congestion=newreno`: each of the first two duplicates takes a segment out of what is in flight and lets one out; the third resends the head.      |
| `recovery/no-second-fast-retransmit-after-rto`                   | `--congestion=newreno`: after a timeout three duplicates short of `recover` begin nothing and free nothing; the ACK of the head lets the second out. |
| `recovery/partial-ack-resends-the-next-hole`                     | Five segments, the first two lost, no SACK: the ACK of the resent head is short of `recover` and marks the next head, resent at once.                |
| `recovery/full-ack-ends-recovery`                                | `--congestion=newreno`: the full ACK leaves the window at the target, 2470; from there a window of ACKs adds one segment.                            |
| `recovery/prr-spreads-the-reduction`                             | `--congestion=newreno`, no SACK or timestamps: about half a segment per duplicate above the target, the conservative bound below it.                 |
| `congestion/initial-window-is-ten`                               | `--congestion=newreno`: `write(4, ..., 20000) = 9880`, ten segments of 988; after the first ACK the next `write` accepts two.                        |
| `congestion/slow-start-doubles-per-round`                        | `--congestion=newreno`: ten segments acknowledged one by one double the window, and the next `write` accepts twenty.                                 |
| `congestion/congestion-avoidance-adds-one`                       | `--congestion=newreno`: past the threshold, a window of acknowledged bytes adds one segment: two, then three.                                        |
| `congestion/timeout-restarts-at-one`                             | `--congestion=newreno`: a timeout marks all three and restarts at one segment; the first ACK's slow start lets the two others out.                   |
| `congestion/idle-restarts-the-window`                            | `--congestion=newreno`: a `write` 300 ms after the last ACK, past the RTO with nothing in flight, restarts at ten segments.                          |
| `congestion/no-congestion-control-sends-the-window`              | `--congestion=none`, `--tcp_send_segments=64`: a `write` of forty segments leaves at once.                                                           |
| `congestion/application-limited-flow-keeps-its-window`           | `--congestion=newreno`: twenty writes of 100 bytes, each acknowledged, grow nothing; a `write` of 20000 still sends 14480.                           |
| `congestion/no-congestion-control-resends-what-a-timeout-marked` | `--congestion=none`: a timeout marks three segments and resends the head; the next ACK of any kind sends the other two at once.                      |
| `rack/a-loss-in-the-middle-waits-a-quarter-round-trip`           | One later segment reported at a 10 ms round trip: the hole waits 2.5 ms, 3 on the wheel, for the reordering timer, then goes again.                  |
| `rack/three-reported-segments-mark-at-once`                      | Three later segments reported and no reordering seen: the window is zero, and the hole is resent on that ACK.                                        |
| `rack/a-late-segment-is-not-resent`                              | The hole arrives a millisecond after a later segment is reported, before the reordering timer: nothing is resent.                                    |
| `rack/a-lost-resend-is-resent-again`                             | The resend is lost too: the next report marks it again by its resend's stamp, and it goes again under the same episode.                              |
| `rack/a-timeout-marks-what-is-old`                               | The RTO marks the head and what was sent at least RACK's round trip ago; two segments 5 ms old are left to RACK.                                     |
| `tlp/a-lone-segment-is-probed`                                   | A lone segment at a 10 ms round trip goes again 2 * 10 + 40 = 60 ms after it left, as a tail probe, well before the RTO.                             |
| `tlp/the-tail-of-a-burst-is-probed`                              | Three segments unacknowledged: the last alone is probed two round trips after they left, with no allowance.                                          |
| `tlp/allowance-of-zero`                                          | `--tcp_tail_probe_ack_delay_ms=0`: a lone segment is probed two round trips after it left, 20 ms.                                                    |
| `tlp/the-probe-never-waits-past-the-rto`                         | `--tcp_tail_probe_ack_delay_ms=500`: the probe goes at the RTO's moment, 220 ms, and the RTO runs from it, not backed off.                           |
| `tlp/a-needless-probe-leaves-the-window`                         | `--congestion=newreno`: the peer reports the probe as a duplicate: needless, and the window stays 14480.                                             |
| `tlp/a-plain-duplicate-ack-closes-the-probe`                     | `--congestion=newreno`: a plain duplicate ACK with no SACK option closes the probe as needless; the window stays 14480.                              |
| `tlp/a-probe-that-repaired-a-loss-cuts-the-window`               | `--congestion=newreno`: the first ACK past the probe's end with no duplicate report cuts the window once, to 2896.                                   |
| `tlp/no-second-probe-while-one-is-in-flight`                     | A probe falls due while the first's end is unacknowledged: none goes, and the RTO resends the head at 280 ms.                                        |
| `tlp/two-lone-segments-lost-in-a-row`                            | `--congestion=newreno`: the second lost order is probed once the first probe is acknowledged; RFC 8985 and Linux wait for the RTO.                   |
| `undo/a-duplicate-report-gives-the-window-back`                  | `--congestion=newreno`: the original arrives after its resend and is reported as a duplicate; the window goes from 2896 back to 14480.               |
| `undo/a-needless-timeout-is-undone-by-the-echo`                  | `--congestion=newreno`, no SACK: the ACK after a timeout echoes the original's stamp; the loss state is undone and the window restored.              |

Where Linux differs today, the script's comment says how: Linux delays the ACK of in-order data and of a FIN by default,
by up to 40 ms, where Aloe's delay is off unless configured; sizes its window from its own receive buffer, so its window
numbers are not a script's; on a connection that uses SACK, answers the segments above a gap after the third on a timer
of at most a millisecond, where Aloe answers them at the flush; retries a SYN six times; in its reno sets the target on
a loss to half its window, where Aloe halves the flight, and runs the rate reduction in whole segments; adds its minimum
RTO, 200 ms, to a lone segment's tail probe, which puts the probe at the RTO's moment, where Aloe adds 40 ms; adds 2 ms
to the probe for several segments and to RACK's reordering timer, where Aloe adds nothing beyond the wheel's tick; sends
no second tail probe while the first one's verdict is open, so the second of two lone segments lost in a row waits for
its RTO, where Aloe probes it once the first probe is acknowledged; probes a zero window only while it holds unsent
data; raises a peer's MSS below its floor where Aloe refuses the open; drops whole a segment refused for the window, its
ACK with it, where Aloe reads the ACK; bounds its resends into a closed window by time where Aloe counts them; and
switches keepalive per socket and, once it is on, waits two hours before the first probe, where Aloe's is set for the
whole stack and its idle time has no default. The
TCP page's [note on departures](tcp.md#where-the-brick-departs-from-the-rfcs-and-from-linux) lists where the brick
departs from the RFCs and from Linux.

## Design notes

**A fixture module, not a test helper.** The runner is for anyone testing a loop over the TCP brick, not only
Aloe's own test binaries, so it lives in `fixtures/` beside the fabric and frames, under its own namespace, and
contains no gtest: it returns values, and a `Failure` a person reads without a debugger. Aloe's scripts binary
is the thin gtest wrapper. `tests/shared/` keeps what only Aloe's binaries need.

**The runner's clock is virtual and steps at the wheel's resolution.** Nothing in a run reads a real clock, so a
script is deterministic, its 63 seconds of retries take milliseconds, and it runs the same under every sanitizer.
The clock steps by the wheel's resolution because the stack's timers fire at that resolution and no finer: a
script that needs finer timing asks for timing the stack does not have. The default tolerance is 1 ms, the wheel's default resolution;
a script's `--tolerance_usecs` overrides it.

**Unbound calls fail loudly.** A call the runner does not bind, an option or errno word it does not know, flags
on a `send`, an inbound field the frame builder cannot write, or syntax outside the subset fails the script with
its line. A script that passes has therefore run every line it contains; nothing is skipped, and nothing is
taken as close enough.

**Strict matching.** An outbound line checks every field it writes and the checksums it does not, an unexpected
segment fails the script wherever it lands, and every script runs in both checksum modes. A script cannot pass
by asserting nothing.

**The policy is an axis, as the checksum mode is.** A script that asserts nothing about the congestion window runs under
`NewReno` and `NoCongestionControl` alike, so what the stack keeps under every policy, the RTO, timestamps, zero-window
probes, RACK, the tail probe, fast retransmit and the `recover` guard, is pinned under both; a script that asserts a
window names its policy. The harness and the runner are templates over the policy, so both runs drive the same code but
the policy's. The IP brick's neighbour policy is a third axis: no script mentions ARP, so every script runs over the
static brick and the learning one, and what TCP compiles only over a learning brick, the ARP poll and the staleness of
a connection's template, is absent from one run and present in the other with the same segments expected.

**A partial write is the brick's answer.** Packetdrill's scripts lean on the kernel's send buffer, which takes a
whole `write` and sends it as the window opens. The brick has none: `prepare` offers what the windows and the
send cap allow and nothing beyond, and `Writable` says when there is more, so a script that writes again after
the ACK shows what a caller of `prepare` and `commit` sees.
