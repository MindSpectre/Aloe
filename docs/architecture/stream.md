# Stream Module

The stream module (`common/stream/`) is the contract every stream-like connection models: TCP now, TLS
and WebSocket later. It holds no state and no code that runs a connection. It is the concepts a stream
satisfies, the event and error vocabulary, and one convenience helper that copies bytes through a stream.
Everything is reached through the umbrella `#include <aloe/stream>` (`export/aloe/stream`), and targets
link `Aloe::Common::Stream`. It depends on [`core`](core.md) only: no [`execution`](execution.md), no
[`log`](log.md), no DPDK.

## Key types

- **`aloe::stream::IsReadView<V>`** is a forward range of `std::span<const std::byte>` chunks
  borrowed from the layer. `size_bytes()` returns the total unread payload, `empty()` tests for
  zero bytes and `front()` returns the first chunk of a nonempty view. The range is unsized.
  For two chunks of three and five bytes, `view.size_bytes()` returns eight and
  `std::ranges::distance(view)` returns two.
- **`aloe::stream::IsStream<S>`** -- the zero-copy stream: `index()`, `events()`, `unread()` (an
  `IsReadView`), `consume(n)`, `peer_closed()`, `writable_bytes()`, `prepare(n)`, `commit(n)`, `shutdown_write()`,
  `abort()` and `release()`.
- **`aloe::stream::Event`** -- `Connected`, `Accepted`, `Readable`, `Writable`, `Acked`, `PeerClosed`,
  `Closed`, `Reset`, `TimedOut`, `NeighbourUnresolved`, `Unreachable`; each an edge, raised when its condition becomes true.
- **`aloe::stream::Events`** -- a set of `Event` with one query per member (`connected()`, `readable()`,
  ...), `terminal()`, `terminal_event()`, `has`, `any`, `raw`, `from_raw`, `operator|=` and `==`.
- **`aloe::stream::Error`** describes why an operation failed. Possible values are `Reset`, `TimedOut`,
  `NeighbourUnresolved`, `Unreachable`, `PeerClosed`, `Refused`, `AddressInUse`, `Unplaceable`, `TableFull`,
  `NoPort`, `NoRoute`, `Closed` and `DeadlineExceeded`. The runtime reports a local deadline as
  `DeadlineExceeded` and a TCP timeout as `TimedOut`.
- **`aloe::stream::try_send(stream, bytes)`** copies and commits one segment at a time and returns the
  number of bytes accepted immediately.

`NeighbourUnresolved` means the next hop never answered ARP and TCP exhausted its polling allowance.
An IP send can return `net::SendError::Unresolved` while resolution is still pending.
With `tcp::FailFastIcmpErrors`, `Unreachable` reports an ICMP error matched to a submitted,
outstanding TCP segment. A stack using `tcp::IgnoreIcmpErrors` never raises this event. The application can
copy `connection.icmp_error()` before release. A runtime connect that fails before handing over a stream
returns only the error. See [TCP error handling](tcp.md#icmp-errors).

## Usage

In a [TCP loop](tcp.md#usage), use `events.terminal()` to decide when to release a connection.
Use `events.terminal_event()` when the application also needs the reason. It returns
`std::optional<Event>`, empty when the snapshot contains no terminal flag.
`PeerClosed` alone leaves the local send direction open. A terminal event can arrive alongside
`Readable`, so consume any data the application needs before release.

The stack raises one terminal event per owned connection. If an application combines snapshots
with multiple terminal flags, `terminal_event()` checks for `Reset`, `TimedOut`, `NeighbourUnresolved`,
`Unreachable` and `Closed` in that order and returns the first match. Both queries leave every flag intact.

A decoder reads the view and consumes what it used:

```cpp
template <aloe::stream::IsStream S>
void decode(S& stream) {
    const auto unread = stream.unread();
    std::size_t used  = 0;
    for (const std::span<const std::byte> chunk : unread) {
        used += parse(chunk);  // the decoder's own parser; returns the bytes it used
    }
    stream.consume(used);  // the view is invalid from here
}
```

An encoder writes in place and commits what it wrote:

```cpp
template <aloe::stream::IsStream S>
bool encode(S& stream, const Message& message) {
    const auto room = stream.prepare(message.encoded_size());
    if (!room) {
        return false;  // no room now; wait for Writable
    }
    const std::size_t written = message.encode_into(*room);
    return stream.commit(written);  // false: not accepted, the caller still owns the bytes
}
```

For an existing buffer, pass a `std::span<const std::byte>` to `try_send`. It can accept all,
some or none of the bytes. Advance the span by the returned count and keep the remaining bytes
for the next `Writable` event.

```cpp
const auto accepted = aloe::stream::try_send(stream, pending);
pending = pending.subspan(accepted);
```

On a TCP connection, `connection.try_send(pending)` offers the same operation. The count measures
local commits. Use `connection.acknowledged()` to track what the peer has acknowledged.

For a single record of known length, TCP also provides [`try_send(count, writer)`](tcp.md#sending-one-segment-in-place).
It returns a boolean and commits either the entire record or zero bytes. The writer can run
before a refusal, so keep it free of side effects that a retry would duplicate.

## Design notes

- `unread()` is a view, invalidated by `consume` and by the next `process`. A chunk's bytes stay put until
  they are consumed or released.
- `writable_bytes()` reports the credit available for one segment. A packet allocation or transmit can
  still fail with credit available. `events.writable()` signals a credit increase or a chance to retry.
- `prepare(n)` returns at most `min(n, writable_bytes())` bytes. Keep only one preparation open at a time.
  The span remains valid across `shutdown_write()`, `abort()`, a reset or a timeout until the caller
  commits or releases it. `commit(0)` discards it. A failed commit also ends the preparation and accepts
  zero bytes. A temporary refusal raises a `Writable` retry hint. If the connection has stopped accepting
  writes, the caller gets no retry hint.
- Events are edges and state is level. `unread()`, `writable_bytes()` and `peer_closed()` are levels. Only
  `poll_event()` and `release()` clear flags.
- `try_send(bytes)` stops at the first empty `prepare` or refused `commit`. It never retries inline,
  retains no reference to the source buffer and never merges two calls into one segment.
- `shutdown_write()` ends local writes and leaves the stream readable. TCP queues a FIN after the
  committed bytes. The application can keep reading the peer's reply. `abort()` ends a live connection
  immediately.
- `release()` invalidates the handle and ends event delivery. After `shutdown_write()`, with nothing
  unread, the stack finishes the close. Releasing an open connection or discarding unread data during
  a pending close aborts it. TCP can keep a released connection in [TIME-WAIT](tcp.md).
- `Closed` is raised once, when both directions are done, or by `abort()`; on TCP a close this side began raises it as
  it enters `TimeWait`. `Reset` is the peer's RST, or an open that was refused: on TCP an active open whose SYN-ACK the
  stack refuses for the peer's MSS raises it too.
- `TimedOut` is the one event for a connection whose recovery ran out. On TCP that is the handshake's retries,
  the retransmits of data or the FIN, unanswered zero-window probes, unanswered keepalive probes, or the user timeout;
  TCP's counters tell them apart, the event does not. The runtime's senders report it as `Error::TimedOut`.
- Nothing in the contract blocks, allocates, logs or names a clock.

## In the runtime

The [runtime](runtime.md) wraps a TCP connection in `runtime::Stream<Stack>`, whose senders complete when the
event they wait for is raised, or inline from `start` when the level is already met, which is why their
attributes answer `asynchronous_affine | inline_completion`. Every value is a
`std::expected<T, Error>`. Application deadlines report `Error::DeadlineExceeded`.
Cancellation and scope shutdown complete a sender through the stopped channel.

The wrappers are written over `tcp::Stack` today: `Streams` owns the brick, and the handle exposes TCP's
state, endpoints, MSS and sequence numbers beside the contract's members, so a type that models only
`IsStream` cannot yet be waited on through them. The waiting itself reads only levels the contract defines.
Making the wrappers generic over the contract, with connect, accept and `acked` as TCP's extension, is the
first task of the TLS phase, when a second implementation exists to validate the boundary.

| Sender            | Value                         | Completes with                                                                 |
|-------------------|-------------------------------|--------------------------------------------------------------------------------|
| [`read()`](runtime.md#borrowed-reads) | `expected<View, Error>` | queued chunks borrowed until consume, the next TCP input pass or release. An empty view signals EOF. |
| [`receive_each(RetryWhenWritable{n}, handler)`](runtime.md#automatic-retry) | `expected<void, Error>` | success on EOF, with automatic retry after a short consumption, or a stream error |
| [`receive(handler)`](runtime.md#direct-receive) | `expected<size_t, Error>` | the consumed prefix length of one contiguous span, or a read error |
| [`receive_each(handler)`](runtime.md#persistent-receive) | `expected<size_t, Error>` | the count from the last offer when the reader stops, or a read error |
| `readable(n)`     | `expected<size_t, Error>`     | the unread byte count once at least `n` bytes are available, `PeerClosed` if the FIN comes first with fewer, or a terminal error |
| `writable(n)`     | `expected<size_t, Error>`     | the available credit once at least `n` bytes fit in one segment, or a terminal error. The threshold must fit the payload MSS. |
| `acked(sequence)` | `expected<void, Error>`       | success once `acknowledged()` reaches `sequence`; the terminal error otherwise   |
| `closed()`        | `expected<void, Error>`       | success on a normal close; `Reset`, `TimedOut`, `NeighbourUnresolved`, `Unreachable`                    |
| `send(bytes)`     | `expected<size_t, Error>`     | every byte committed, parking between segments; the terminal error otherwise    |
| `close()`         | `expected<void, Error>`       | initiate a half-close and wait for completion as in `closed()` |
| `accept(port)`    | `expected<Stream, Error>`     | the next accepted connection, taking the oldest queued one first. Listener setup can fail if the table is full or the port is already in use. |
| `connect(peer)`   | `expected<Stream, Error>`     | the established connection, `Refused` if reset before establishment, or a setup or transport error |
| `connect(peer, deadline)` | `expected<Stream, Error>` | the same, or `DeadlineExceeded` if the deadline wins. A successful open disarms the timer. |

The experimental readiness names are `wait_readable(n)`, `wait_writable(n)`,
`wait_acked(sequence)` and `wait_closed()`. The first two default to one byte.
The names in the table remain available. `set_deadline(when)` and `deadline(when)`
arm the same stream timer. `clear_deadline()` removes it. Expiry aborts TCP and
reports `DeadlineExceeded` to stream waits. Explicit `abort()` stops them.
See [ordering and ownership](runtime.md#deadlines-and-cancellation).

Use one reader per connection. The handlers and `read()` share the slot with `wait_readable(n)`.
Each handler borrows its span until it returns. TCP keeps any suffix for a queued read.
A connection-bound sender created before `release()` and started afterwards completes stopped,
even if a new connection already owns the slot.

If another listener owns the port, `accept` returns `AddressInUse`. A full listener table gives
`TableFull`. A failed `connect` can report `NoRoute`, `NoPort`, `Unplaceable` or `TableFull` during
setup and `Refused`, `TimedOut`, `NeighbourUnresolved` or `Unreachable` during the handshake.

`Streams::unlisten(port)` is a listener's end: a parked `accept(port)` completes stopped, every connection in
the backlog is released with a RST to its peer, and a later `accept(port)` listens afresh.

The handle's `send(bytes)` and `close()` return senders. Use `connection().try_send(bytes)` and
`shutdown_write()` for the synchronous operations. Only the underlying connection models `IsStream`.
