# V1 compatibility policy and public API review

**Only `release-v1` will guarantee full API and ABI compatibility.**
The branch is planned. The public interfaces it will cover are still under review.
There is no compatibility guarantee on `main` or any other branch, or across major versions.

## What compatibility means

Updates on `release-v1` must preserve both guarantees for every public interface in the
final contract.

- **API.** Existing v1 client source continues to build without changes and retains its
  documented behavior, including ownership, lifetimes and error handling.
- **ABI.** Already compiled v1 client code remains compatible with later v1 builds in the
  same supported build environment. Preserve public symbols, calling conventions and the size,
  alignment and layout of types that cross a binary boundary. A private field in a public
  type can affect that layout.

Aloe uses templates and inline functions. Code compiled into a client stays there until the
client is rebuilt. For a compatibility check, compile a consumer against the earlier release,
keep its object files and link and run them with the updated components. Separately, rebuild
the same source against the updated headers. Record the target, compiler, standard library,
dependencies and build options for both checks.

Maintenance will cover a limited number of recent releases. How many will receive fixes
is still undecided. The same compatibility guarantees apply to every update on `release-v1`.

## Questions from the client examples

Run the [client examples](../guides/client-examples.md) before deciding which operations
to freeze. These are review questions about the existing API.

| Application | What the code has to do today | Question for v1 |
|---|---|---|
| [Tick to order](../../examples/tick_to_order/tick_to_order.cpp) | A refused exact-size write leaves the suffix completing the tick unread. The persistent reader can wait for credit and yield on a short count. | Should a caller be able to distinguish credit, buffer and terminal failures on an immediate send? |
| [HTTP GET](../../examples/http_get/http_get.cpp) | The client computes one deadline, passes it to `connect`, then arms the returned stream with the same absolute time. A borrowed read reports EOF with an empty successful view. | Is it clear that a connect deadline ends at connection establishment and that buffered bytes precede EOF? |
| [Reconnect](../../examples/reconnecting_client/reconnecting_client.cpp) | The task retries `DeadlineExceeded` and `Refused`. Shutdown stops the task automatically. | Does the retry policy need to treat TCP timeouts differently from local deadlines? |

The [runtime experiment](../benchmarks/runtime-contract.md) compares explicit checks,
exceptions and two zero-copy receive styles. The new names, borrowed `read()` and
retrying reader are candidates for review before freezing this contract.

## Proposed public surface

Use the `<aloe/module>` umbrella headers and their CMake targets, such as `Aloe::Common::Tcp` and
`Aloe::Common::Runtime`. The following interfaces, their documented configuration fields,
result types and behavior are candidates. The rest of this page describes current behavior
to help review that list. Inclusion here does not freeze an interface.

| Area | Interfaces |
|---|---|
| [Time](core.md) and [wire formats](wire.md) | `core::Clock`, `TimePoint`, `Duration`, clock calibration, protocol values, codecs and checksums. |
| [Devices](device.md) | `device::IsPacket`, `IsDevice`, packet metadata, capabilities and steering. The DPDK backend provides `ethdev::Eal`, `Port`, `Packet` and `register_thread`. |
| [Loop](loop.md) and [IP](net.md) | `loop::ShardQueue`, `TimerWheel`, `Timer`, `Work`, `RunQueue`, `Inbox`, `net::Ipv4`, static and learned neighbours, datagrams, sends and error reports. |
| [Streams](stream.md) and [TCP](tcp.md) | `stream::IsReadView`, `IsStream`, events, errors and `try_send`, `tcp::Stack`, `Connection`, endpoints, states, `IsIp`, `IsCongestionControl`, `IsIcmpErrorPolicy`, `FailFastIcmpErrors`, `IgnoreIcmpErrors` and `FixedMtu`. |
| [Runtime](runtime.md) | `runtime::Runtime`, `Shard`, `ShardContext`, `IsStack`, `Scheduler`, `TaskScope`, `task`, `TcpStack`, `Streams`, `Stream` and their sender operations. |

## Applications that own the loop

One thread owns a queue, wheel, IP and TCP stack. Keep the device alive through the last packet and the
wheel through the last timer. Keep intrusive nodes alive while queued or armed. A refused queue transmit
leaves the packet with its caller. A lent packet stays read-only until the loan returns.

The [brick echo example](../../examples/tcp_echo/tcp_echo.cpp) uses one stamp per tick. Receive a burst,
pass it to IP, call TCP's `process` and `process_errors`, advance timers, drain `poll_event()`, then flush TCP
and the queue. IP's lists expire at the next IP `process`. With several queues, use `error_queue` to route
a copied report to its owner for `apply_error`. An empty prediction calls for a local lookup, then
bounded forwarding to siblings on a miss. The runtime handles this on a best-effort basis.

- Setup can throw. Nonblocking `listen` and `connect` report immediate failures through `std::expected`.
  A successful `connect` gives ownership immediately. Wait for `Connected` before writing. Passive ownership
  starts at `Accepted`. Event flags can accumulate. Recheck the current levels after polling.
- `unread().size_bytes()` counts unread bytes. Discard the borrowed view on `consume`, the next TCP `process` or
  release. Keep one `prepare` outstanding at most. Its span expires at `commit` or release. A zero commit
  discards it. A refused commit accepts no bytes. `try_send(bytes)` copies and returns the accepted byte count.
  TCP also supports [`try_send(count, writer)`](tcp.md#sending-one-segment-in-place) for an exact-size
  segment. The writer can run before a refusal. Use `acknowledged()` to track peer acknowledgement separately.
- An optional [handler passed to TCP `process`](tcp.md#direct-application-delivery) borrows one in-order
  span per offer. Return the consumed prefix length. Keep draining events for queued data and terminal reports.
- `shutdown_write()` ends sending and leaves reads open. `PeerClosed` leaves earlier bytes readable.
  `abort` ends the connection immediately.
  `release` invalidates the handle even if the stack keeps the slot to finish a close or TIME-WAIT.
  Releasing an open stream or discarding unread bytes during a pending close aborts it.

## Applications that use the runtime

The [task echo example](../../examples/tcp_echo_tasks/tcp_echo_tasks.cpp) uses the same TCP brick. Submit
work between `start` and `stop`, then `join`. Keep tasks, streams and their waits on the owning shard.
The move-only `Stream` releases on destruction. Use its owner for cancellation, deadlines and release.

`accept`, `connect`, `read`, `wait_readable`, `receive`, `receive_each`, `wait_writable(n)`,
`wait_acked`, `send`, `close` and `wait_closed` return senders. Review whether the shorter
`readable`, `writable`, `acked` and `closed` aliases should also be public in v1.
They can complete inline and deliver `std::expected<T, stream::Error>`. Park one wait
per kind and one accept per listener. `send` shares the writable wait and borrows its input through
completion. `send(bytes)` returns `std::expected<std::size_t, stream::Error>`.
Success reports the full committed byte count. A failure can follow a partial
commit, so retrying the whole buffer can duplicate data. `close()` returns
`std::expected<void, stream::Error>` and shares the closed wait.
The [receive handlers](runtime.md#direct-receive) share the readable wait. A fully consumed span can
leave `receive_each` armed. Releasing the owner stops active waits and invalidates unstarted
connection-bound senders. Cancellation preserves a committed reply and the consumed prefix.
The synchronous `shutdown_write()` initiates a half-close. The `close()` sender also waits for completion.

### Deadlines and cancellation

- `connect(peer, until)` limits the handshake. An already expired start sends no SYN.
  A selected TCP result ends this deadline. The established stream inherits no timer.
- `stream.set_deadline(until)` sets or replaces the one absolute stream deadline.
  `stream.clear_deadline()` disarms it. Expiry aborts TCP and reports
  `Error::DeadlineExceeded`. TCP's own timeouts report `Error::TimedOut`.
- `stream.abort()` stops waits and aborts TCP. The handle still owns the slot until
  release. A receiver stop cancels its own wait. Scope shutdown also uses the stopped channel.
- A selected terminal TCP result wins over a deadline still pending in the same step.
  Readiness alone can be superseded. Consumption and sent bytes remain committed.
  See [the ordering rules](runtime.md#deadlines-and-cancellation).

Independent deadlines on established-stream operations are deferred. In particular,
retrying a partially committed send needs a progress contract.

## Terminal outcomes

An occupied local port gives `AddressInUse` on accept. A refused active open gives `Refused` on connect.

The TCP brick selects ICMP handling at compile time with its third template argument. The runtime
accepts the same policy after the neighbour type. `DEFAULT_ICMP_ERROR_POLICY` selects the default
`tcp::IcmpErrors` alias and IPv4 error collection. Its values are `FAIL_FAST` (the default) and `IGNORE`.
With `tcp::IgnoreIcmpErrors`, ICMP errors raise no stream event and leave retransmission timers intact.
ICMP echo continues to work. See [policy selection](tcp.md#icmp-errors).

An owned connection ends with one terminal event, `Closed`, `Reset`, `TimedOut`, `NeighbourUnresolved` (ARP) or
`Unreachable` (ICMP). Use `events.terminal()` to detect any of these and `events.terminal_event()`
to get the reason. `PeerClosed` alone leaves the local send direction open.
With `tcp::FailFastIcmpErrors` a matching ICMP report ends the connection.
The fourth argument of `tcp::Stack` and fifth of `runtime::TcpStack` default to `tcp::FixedMtu`, the
only MTU policy in v1. A fragmentation-needed report follows the selected ICMP policy. Its MTU
is diagnostic only. TCP keeps the negotiated MSS and does not split the segment for retransmission.
Copy `icmp_error()` before release, through `connection()` on a retained runtime stream. When ICMP ends a runtime connect, the caller gets
`stream::Error::Unreachable` without the detailed report.

See the tests for [stream operations](../../tests/unit_tests/common/runtime/test_streams.cpp),
[release](../../tests/unit_tests/common/tcp/test_tcp_release.cpp), [ICMP correlation](../../tests/unit_tests/common/tcp/test_tcp_icmp.cpp)
and [cross-shard errors](../../tests/integration_tests/runtime/test_runtime_icmp.cpp).

## Proposed implementation details

Candidates for exclusion include internal headers, `detail` names, test hooks, fixture formats,
queue algorithms, exact retry timing and performance figures. Review concrete sender types and
counter layouts where public interfaces expose them. An implementation detail must still preserve
the ABI of any public type or function it affects.
