# Runtime Module

The runtime module (`common/runtime/`) is the loop written for you: Aloe's second product, built only
from the [`loop`](loop.md) bricks. A shard owns one queue of a device and a context with the run queue, the
inbox, the timer wheel and a counting scope, and runs the tick that polls the queue, hands the burst to the
stack, fires due timers and runs ready work, all on one thread. The module also holds the scheduler that
gives senders a home on a shard, the shard-bound coroutine task, and the runtime that launches one shard per
device queue on its own pinned thread. Everything is reached through the umbrella `#include <aloe/runtime>`
(`export/aloe/runtime`), which includes `<aloe/loop>`, and targets link `Aloe::Common::Runtime`. It
depends on [`execution`](execution.md) for the execution facilities, on [`log`](log.md) for logging, on
[`core`](core.md) for the clock, on [`loop`](loop.md) for the bricks,
on [`device`](device.md) for the device concept, and on [`tcp`](tcp.md), [`stream`](stream.md) and
[`net`](net.md) for the connections its stream senders wait on. It never names DPDK.

Nothing here is required to use Aloe. A program that wants the loop under its own control writes it over
the bricks, as the [loop page](loop.md) shows, and keeps every line of protocol code. The runtime adds
threads, the drain protocol and senders for the code that waits, and pays for them per awaited event, never
per packet.

## Key types

### The context

- **`aloe::runtime::ShardContext`** -- everything of a shard that does not touch the device: the run queue,
  the inbox and the timer wheel from [`loop`](loop.md), the task scope, the tick stamp and the shard's
  counters. **`ShardCounters`** is the runtime's own struct: ticks, idle ticks, inbox, work, timer and task
  counts, and in `queue` the `loop::ShardQueueCounters` the shard's device queue writes.
  `run_once(now)` moves the inbox onto the run queue, delivers one batch of forwarded ICMP errors, advances
  the wheel to `now` and runs one chain of ready work. `set_now(now)` records the step's stamp before any stack
  callback and runs nothing. `request_stop()` sets the stop flag and stops the scope; `drained()` observes
  whether anything is left (stop requested, scope empty, all queues empty) and changes nothing.
  `try_finish()` is the loop's exit: false without a stop request, otherwise it rechecks `drained()` under
  the control lock and closes control admission in the same critical section. `siblings()` lists every
  other context of the runtime, bound before any thread starts and empty for a standalone shard.
  `ShardContext::current()` names the context the calling thread is running.
- **Control posts.** `post_control(work)` is the guarded way to hand a cold-path node to another shard:
  callable from any thread, it takes a mutex shared with ARP and ICMP forwarding and `try_finish`. True means the node
  was accepted and will run exactly once on the target; false means the target has closed admission and
  the node is still the caller's to free or reuse. A node is never posted to an inbox nobody will read.
  The ordinary `Inbox::push`, and so the scheduler's cross-shard `schedule()`, keeps its contract and takes
  no lock.
- **ARP forwards.** `post_arp(address, mac)` can run on any thread. It places a resolution in one of the
  destination's 64 preallocated slots and posts it to the inbox under the control lock. It reports whether the
  destination accepted the resolution, had all slots in use, or had closed admission. `set_arp_sink({object, learn})`
  registers the callback at setup and teardown. `deliver_arp(address, mac)` calls it on the owning thread with the
  current stamp. The sink takes `wire` values and a timestamp. A default sink discards deliveries.
- **`aloe::runtime::TaskScope`** -- the per-shard counting scope, shaped like the standard's
  `counting_scope`: `spawn`, `request_stop`, `join`, with no atomics because one thread uses it. With
  `TcpStack`, one task per connection runs in it. A spawned task's exception is logged and counted; it does not take the
  shard down.

### Scheduler and task

- **`aloe::runtime::Scheduler`** -- one pointer to a context, a value type, never type-erased. A stdexec
  scheduler with the timed shape added: `schedule()`, `schedule_after(duration)`, `schedule_at(time_point)`,
  `now()`. Same-shard `schedule()` pushes onto the run queue; from another thread it goes through the inbox.
  `spawn(sender)` starts work in the shard's scope. Not default-constructible, so a task started without a
  shard fails to compile.
- **`aloe::runtime::task<T>`** -- the C++26 coroutine task bound to a shard: `execution::task<T, ShardEnvironment>`,
  where the environment names `Scheduler` as the scheduler type. Awaiting a shard sender costs nothing beyond
  the sender itself: no reschedule, no allocation. A child task awaited by a parent inherits scheduler and
  stop token.

### Shard and runtime

- **`aloe::runtime::IsStack`** -- what sits above a shard: a type constructed from the context and a
  `loop::ShardQueue<Device>` with one function, `on_receive(span<Packet>)`, called on the shard thread with
  each burst. It moves out what it keeps; the shard frees the rest.
- **`aloe::runtime::Shard<Device, Stack>`** -- a context, a queue and the stack, with the tick. `step(now)`
  sets the stamp, receives a burst and hands it to `on_receive`, calls the stack's `on_tick(now)` if it has
  one, flushes the ring early, runs `run_once`, calls `on_flush(now)` if the stack has one, and flushes
  again. The two hooks are optional and detected independently; a stack with neither keeps the plain tick.
  `run()` ticks until `try_finish()` succeeds. `ShardConfig` sets the wheel resolution, burst and ring
  sizes, and the idle policy, `Spin` or `Yield`.
- **`aloe::runtime::Runtime<Device, Stack>`** -- one shard per device queue, each on its own thread with an
  optional CPU to pin to and a hook that runs first (`ethdev::register_thread` for DPDK). `start`, `stop`
  from any thread, `join`; `scheduler(i)` and `spawn(i, sender)` from any thread; `counters(i)`, a `ShardCounters`, after `join`.
  Every context's siblings are bound in the constructor, which also calls `core::calibrate_clock()`, so the
  TSC clock's calibration and any refusal happen there and not in a shard's first step. `stop` posts one owned stop node per shard through
  `post_control`; a shard that already finished rejects it and the runtime keeps the node. A thread whose
  hook fails never polls its device: it requests stop on its context, runs the control posts already
  accepted and closes admission before it reports the failure.
  Post work between `start` and `stop`: once a shard has drained nothing reads its inbox, and work posted then
  never runs. A `start` that throws leaves the runtime stopped and unusable; destroy it.

### Streams

- **`aloe::runtime::Streams<Stack>`** -- the runtime's side of a `tcp::Stack`, constructed over the stack and
  the shard's context with every slot allocated there: one wait slot per connection, and one listener record
  per listener of the stack's config, each with a backlog ring as long as the connection table. `wake(now)`
  drains the brick's `poll_event()` and, per flag, detaches the matching parked wait and pushes it onto the
  run queue. `accept(port)` and `connect(peer)` return senders that complete with a `Stream`;
  `connect(peer, deadline)` limits the open to the supplied absolute time.
  `abort(index)` aborts TCP and stops the connection's waits. `deadline(index, when)`
  and `clear_deadline(index)` manage one timer for that slot. See
  [deadlines and cancellation](#deadlines-and-cancellation). `release(index)` is the owner's
  last call, which stops every active wait and leaves the wait slot clean at once, and releases the brick's
  connection: the brick keeps one closed first until it ends, unless bytes are unread while its close is under way,
  and hands its index out again only once its own slot is free, so a released connection and a new one never share it.
  `unlisten(port)` ends a listener `Streams` created: a parked `accept` completes stopped, each
  backlog connection is released, which resets it, the record is free for another port, and a handshake still
  in flight is released when it completes. `tcp()` and `context()` reach what it was built over.
- **`aloe::runtime::Stream<Stack>`** -- a move-only owner of one connection. The synchronous members
  (`unread`, `consume`, `peer_closed`, `writable_bytes()`, `prepare`, `commit`, `try_send(n, writer)`, `committed`, `acknowledged`,
  `unacknowledged`, `events`, `state`, `local`, `remote`, `payload_mss`, `shutdown_write`) forward to the brick's connection. The
  senders include [`read()`](#borrowed-reads), `wait_readable(n)`, [`receive(handler)`](#direct-receive), [`receive_each(handler)`](#persistent-receive), `wait_writable(n)`, `wait_acked(sequence)`, `wait_closed()`,
  `send(bytes)` and `close()`.
  `abort()`, `set_deadline(when)`, `clear_deadline()` and `release()` go through the owner, and the destructor releases, so a task
  that returns for any reason lets its connection go. The release is the brick's (see the [TCP page](tcp.md)): a task
  that awaited `close()` leaves its connection in `TimeWait` until the wait ends, or `Closed` when the peer closed
  first or the close failed; one that called `shutdown_write()` and returned leaves a close under way, which the
  stack finishes with no RST, provided nothing is unread; one that returns with the connection still open, or with
  bytes unread while its close is under way, resets it and frees the slot at once; and one whose connection already
  ended frees the slot with nothing sent. A moved-from or released handle is inert.
- **`connection()` versus the senders.** `stream.connection().try_send(bytes)` returns the number of bytes
  accepted immediately. `co_await stream.send(bytes)` waits until all bytes are committed or the operation
  ends with an error or cancellation. `stream.shutdown_write()` initiates a half-close, and
  `co_await stream.close()` also waits for completion. `writable_bytes()` queries the available credit and
  `writable(n)` returns a sender. Only the underlying connection models `stream::IsStream`.
- **All lifecycle calls go through the owner.** A connection managed by `Streams` is cancelled, given a
  deadline and released through `Streams` or its handle, never through the brick directly, so the wait slot
  is cleaned in the same call that frees the connection.

### The ready-made TCP stack

- **`aloe::runtime::TcpStack<Device, CongestionControl = tcp::NewReno, NeighboursT = net::Neighbours, IcmpErrors = tcp::IcmpErrors, Mtu = tcp::FixedMtu>`** -- the IP
  brick, the TCP brick and the stream owner composed for one shard, with the tick glue; it models `IsStack` with both
  hooks. It is constructed by the shard from the context, the queue, a `net::Ipv4Config`, a `tcp::TcpConfig` and the
  neighbour policy's configuration, `NeighboursT::Config`, which a learning stack may leave out for the learned table's
  defaults and a static stack must name: without it the constructor does not compile, since an empty table is one the
  TCP brick refuses. It names its parts `Ip` (`net::Ipv4<Device, NeighboursT, IcmpErrors::enabled>`), `Tcp`
  (`tcp::Stack<Ip, CongestionControl, IcmpErrors, Mtu>`), `StreamsType` (`Streams<Tcp>`) and `StreamType` (`Stream<Tcp>`); `ip()`,
  `tcp()` and `streams()` reach them. Its constructor passes on what either brick's refuses with
  `std::invalid_argument`, the IP brick's configuration or the TCP brick's IP brick that can resolve no neighbour, a
  static one with an empty table, so `Runtime`'s constructor throws it before any thread starts. The congestion control
  passes through to the TCP brick unchanged: `TcpStack<Device, tcp::NoCongestionControl>` runs every shard without one
  (see the [TCP page](tcp.md#congestion-control)). The members are declared IP, TCP, Streams, so they are destroyed in
  the reverse order.
  **Over a learning brick** (`net::LearnedNeighbours`) it registers the ARP sink in its constructor and its destructor
  removes it before any member goes; on a device with more than one queue it copies the `net::LearnedNeighboursConfig`
  and sets `report_unsolicited_replies`. Queue 0 can then forward replies its siblings solicited and gratuitous ARP
  requests from local hosts even for addresses absent from its own table.
  `forwards_dropped()` counts the forwards that arrived while the destination's slots were all in use.
  `forwards_rejected()` counts the forwards that arrived after the destination closed admission.
  **Over a static brick** (`net::StaticNeighbours`) every shard knows its neighbours from its own table: the stack
  registers no ARP sink, forwards no ARP resolutions and has neither ARP counter. Both neighbour policies support either ICMP policy.
- **MTU.** The fifth template argument passes through to the TCP brick. Both ICMP policies use
  [`tcp::FixedMtu`](tcp.md#fixed-mtu), the only MTU policy in v1.
- **ICMP opt-out.** The fourth argument defaults to [`tcp::IcmpErrors`](tcp.md#icmp-errors).
  Configure `-DDEFAULT_ICMP_ERROR_POLICY=IGNORE` or supply `tcp::IgnoreIcmpErrors` to omit the IP error list,
  TCP correlation data, forwarding queue and rate limiter. The shard skips its pre-timer ICMP poll.
  There is no `icmp_forwards()` accessor in this mode. The shared context still has its registration
  fields and the general IP and TCP counter types retain their error counters. ICMP echo stays active.
  An explicit `tcp::FailFastIcmpErrors` enables both IPv4 collection and TCP handling in either build.
- **Its tick.** `on_receive(burst)` runs IP then TCP at the context's stamp. It routes `ip.errors()` and, on a
  learning brick, forwards `ip.resolved()`. `on_tick(now)` runs an empty TCP `process`, which publishes retry hints,
  then the wake pass. The context calls the stack again before timers when a sibling has forwarded errors.
  `on_flush(now)` runs the wake pass for events timers and tasks raised, then TCP's `flush`. A program that wants
  another composition writes its own `IsStack` over the same bricks.
- **ICMP forwarding.** A router's message can land on a different queue from the TCP flow it quotes. The stack
  asks `tcp.error_queue(error)` which queue owns the flow. A known owner receives the report directly.
  With incomplete RSS readback, the receiving shard checks its own table first. On a miss it tries each
  sibling at most once. Each attempt costs one of the source's 64 forwards per rolling second. If the
  allowance runs out, the next search starts with the first sibling skipped. The source does not retry
  the previous report. A forwarded report stays on that sibling. The owner calls `tcp.apply_error` with
  its own stamp. Each destination has 64 preallocated
  slots shared by all sources. Delivery is best effort under saturation. The sending stack's `icmp_forwards()`
  counts accepted posts in `forwarded`, attempts withheld by the source in `limited`, a full destination in `full`,
  closed admission in `closed` and a queue with no sibling in `missing`. Local errors spend none of the allowance.
- **ARP forwarding**, over learning bricks. After `process` reports a resolution in `ip.resolved()`, the stack
  attempts one forward to every sibling. The sibling's ARP sink calls `ip.apply_resolution(address, mac, now)` on its
  own thread. This can fill or update an existing entry and extends its life only when the resolution answers the
  sibling's own request. An accepted forward runs through the inbox in order with ordinary work and returns its slot
  after the callback. If a forward is dropped, the sibling uses its normal ARP retry to resolve the address.

## Usage

The whole of a stack that answers Ethernet frames, as `examples/ethernet_echo/ethernet_echo.cpp` has it:

```cpp
class EchoStack {
public:
    using Packet = aloe::ethdev::Packet;

    EchoStack(aloe::runtime::ShardContext& context, aloe::loop::ShardQueue<aloe::ethdev::Port>& queue) noexcept
        : queue_{&queue} {}

    void on_receive(std::span<Packet> burst) noexcept {
        for (Packet& packet : burst) {
            auto data = packet.data();
            std::swap_ranges(data.begin(), data.begin() + 6, data.begin() + 6);  // destination <-> source
            std::ignore = queue_->transmit(std::move(packet));
        }
    }

private:
    aloe::loop::ShardQueue<aloe::ethdev::Port>* queue_;
};

aloe::ethdev::Port port{{.name = "net_tap0", .queues = 4}};
aloe::runtime::Runtime<aloe::ethdev::Port, EchoStack> runtime{
    {.shard = {}, .threads = {}, .thread_hook = aloe::ethdev::register_thread}, port};
runtime.start();
```

Work on a shard is a task spawned through its scheduler. Timers are senders of that scheduler:

```cpp
aloe::runtime::task<void> heartbeat(aloe::runtime::Scheduler scheduler) {
    for (int beat = 0; beat < 10; ++beat) {
        co_await scheduler.schedule_after(std::chrono::milliseconds{100});
    }
}

runtime.spawn(0, heartbeat(runtime.scheduler(0)));  // from any thread: hops to shard 0 and spawns there
runtime.stop();                                     // every task parked on a timer completes stopped
runtime.join();
```

A TCP echo server over `TcpStack`, one task per connection, on every queue of a port, over static IP bricks that
know the router from their table:

```cpp
using Stack = aloe::runtime::TcpStack<aloe::ethdev::Port, aloe::tcp::NewReno, aloe::net::StaticNeighbours>;

aloe::runtime::task<void> echo(Stack::StreamType stream) {
    auto reply = [](auto& connection, std::span<const std::byte> bytes) noexcept {
        return connection.try_send(bytes);
    };
    if (co_await stream.receive_each(aloe::runtime::RetryWhenWritable{1}, reply)) {
        std::ignore = co_await stream.close();
    }
}

aloe::runtime::task<void> serve(Stack::StreamsType* streams, aloe::runtime::Scheduler scheduler) {
    while (auto stream = co_await streams->accept(7)) {
        scheduler.spawn(echo(std::move(*stream)));
    }
}

aloe::runtime::Runtime<aloe::ethdev::Port, Stack> runtime{
    {.shard = {}, .threads = {}, .thread_hook = aloe::ethdev::register_thread}, port,
    aloe::net::Ipv4Config{.address = {10, 0, 0, 2}, .prefix = 24, .gateway = aloe::wire::Ipv4Address{10, 0, 0, 1}},
    aloe::tcp::TcpConfig{},
    // the router, known without ARP: the gateway needs its entry
    aloe::net::StaticNeighboursConfig{.entries = {{.address = {10, 0, 0, 1}, .mac = router_mac}}}};
runtime.start();
for (std::uint16_t index = 0; index < runtime.shard_count(); ++index) {
    runtime.spawn(index, serve(&runtime.shard(index).stack().streams(), runtime.scheduler(index)));
}
```

`runtime.shard(index)` is read here before the shard has run anything that touches its streams; the task itself runs on
the shard. A task awaits only its own shard's senders.
The echo sends from the borrowed span while it is valid. TCP consumes the accepted prefix.
The [retrying reader](#automatic-retry) waits for credit and offers any suffix again.
The [complete example](../../examples/tcp_echo_tasks/tcp_echo_tasks.cpp) also includes a
[client](../../examples/tcp_echo_tasks/tcp_echo_client.hpp) that checks the greeting,
half-closes its write side and keeps reading through EOF to reject trailing bytes.

## Threading contract

Four rules make the data path lock-free; debug builds assert them.

1. Every member of a context, its scheduler's senders, its scope and its wheel runs on the owning thread,
   except `Inbox::push`, `post_control`, `post_arp` and `detail::IcmpInbox::post`. These allow cross-thread
   `schedule()`, `Runtime::stop`, `Runtime::spawn`, ARP forwarding and ICMP forwarding.
2. A stop token handed to an operation on a shard is requested on that shard. The scope's stop source
   satisfies this because `Runtime::stop` arrives through the inbox, posted with `post_control`.
3. Operations complete on the shard that owns them, so the receiver runs there too.
4. A shard task is affine to its shard. The task awaits every sender directly, with no reschedule, so it
   awaits only its own shard's senders and child tasks; another shard's `schedule()` is for operation
   states and `Runtime::spawn`. The scope asserts in debug builds that a task completes on the thread
   that spawned it.

## The tick and its hooks

A stack with the hooks sees one step in this order:

1. `set_now(now)`: every callback of the step reads the same stamp through the context.
2. Receive and `on_receive(burst)`.
3. `on_tick(now)`: drain the events packets raised, publish retry hints.
4. An early flush, so control segments and immediate ACKs leave before any task runs.
5. `run_once(now)` takes the inbox, applies up to 16 forwarded ICMP errors when enabled and wakes their waiters, advances
   due timers and runs one chain of ready work. Work queued while the chain runs waits for the next step.
6. `on_flush(now)`: drain the events timers and tasks raised, retry the resends that waited for their packet,
   emit the remaining ordinary ACKs.
7. The final flush.

Local receive runs first, so a local ACK can retire a quoted segment before a forwarded error is checked.
A terminal TCP result selected in either receive pass disarms the connect deadline before its completion is
queued. It wins even if the deadline is due in this step. Forwards arriving after the batch was taken or beyond
its budget wait for the next step. A deadline that already fired keeps its `DeadlineExceeded` result.

An event raised by a timer or a task in `run_once` is drained by `on_flush`, and the waiter it wakes
is pushed onto the run queue, so its completion runs on the next step, whether or not traffic arrives.

## Stream senders and wait slots

Each sender stores its concrete operation state in one wait node. The runtime allocates no callback
storage separately. A connection's slot holds one parked operation per kind (readable, writable,
acked, connected, closed), a list of active waits, a generation, an abort flag, the terminal error
once one is seen, and the deadline timer. A listener holds one parked accept. `send(bytes)` parks on the writable kind, so a
`send(bytes)` and a `writable(n)` do not wait on one connection at once, and `close()` and `closed()` share
the closed kind the same way. `receive(handler)`, `receive_each(handler)` and `readable(n)` share the readable slot.
Use one reader at a time, including while a completion is queued.

A sender created from a stream records the slot generation immediately. Moving the stream preserves
that generation. Releasing it advances the generation, even if TCP keeps the underlying connection
during close. If the sender or its connected operation starts later, it completes stopped inline
before touching the new connection or invoking a handler.
Once started, a wait uses the active list, including across repeated `receive_each` callbacks.
`accept` and `connect` have no slot to capture at sender construction.

A sender checks the level when it starts: data already unread, credit already open or a terminal state
already seen completes it inline, without parking and without a run-queue push. Otherwise it parks. `wake`
runs after each phase that may raise events, drains the events and, for each flag, takes the parked wait of
the matching kind, saves its outcome on the node and pushes it onto the run queue. The completion runs inside
`run_once`. A sender's attributes say so: it completes on its shard's scheduler, and it may complete inline
from `start`, so it answers `asynchronous_affine | inline_completion`, not the timer senders' plain
`asynchronous_affine`. A level read at start also covers a terminal event raised but not yet drained: a
`closed()` started right after a retransmit timer timed the connection out inside `run_once` reports
`TimedOut`, not a normal close. `close()` and `closed()` complete when `Closed` is raised, which a close this side began
raises as the connection enters `TimeWait`, so a task that awaits `close()` goes on at once while the wait runs on in
the brick, and a `closed()` started while the connection reads `TimeWait`, its `Closed` not yet drained, completes as a
normal close. No receiver is ever called from a wake pass, and processing a later burst
never consumes an event: the drained flags become outcomes saved on nodes, and the levels are read again when a wait starts.

An ICMP error that TCP accepts completes a pending `connect()` or an unsatisfied stream wait with
`stream::Error::Unreachable`. A retained stream exposes the report through `connection().icmp_error()` until
release. A failed connect releases its slot before completion, so the caller receives only the error.

### Deadlines and cancellation

The receiver's stop token cancels its own operation. A deadline belongs to a connection.
Handle expiry like other failures in `std::expected<T, stream::Error>`. A task awaiting
a stopped operation propagates the stop without running the error branch.

| Cause | Completion | TCP effect |
|---|---|---|
| Connect deadline | `unexpected(Error::DeadlineExceeded)` | Give up the open and release the pending slot. |
| Stream deadline | `unexpected(Error::DeadlineExceeded)` | Abort once, including when nobody is waiting. |
| TCP exhausts retries or its user timeout | `unexpected(Error::TimedOut)` | TCP ends the connection. |
| `stream.abort()` | Stopped | Abort TCP, leaving ownership with the handle. |
| Receiver stop, including scope shutdown | Stopped | Stop the operation. A pending open is abandoned. A retained stream stays open. |
| `stream.release()` | Stopped for outstanding waits | Invalidate the handle and apply TCP's release rules. |

`connect(peer, until)` checks the absolute deadline when the sender starts. A stamp
at or before the shard's current time fails inline without allocating a slot or sending
a SYN. The connect deadline ends as soon as the runtime selects a TCP result.
For a single budget across an entire exchange, reuse the same stamp explicitly.

```cpp
const auto until = scheduler.now() + std::chrono::seconds{5};
auto opened = co_await streams.connect(peer, until);
if (!opened) {
    co_return std::unexpected{opened.error()};
}
auto& stream = *opened;
stream.set_deadline(until);
```

`set_deadline` replaces the previous deadline. An already due stamp expires immediately.
`clear_deadline()` disarms a pending timer and leaves any waits in place. Neither
setting nor clearing a deadline revives an expired connection. A later sender on that
handle observes the same deadline error. After explicit abort, later senders complete
stopped. The older `cancel()` spelling forwards to `abort()`.

The shard processes receive before it advances timers. A selected terminal TCP outcome
such as reset or normal close disarms the timer. Data readiness alone leaves the timer
armed. Expiry can replace a queued read or send result before delivery. A direct handler
may already have consumed data or committed a reply. Neither expiry nor cancellation
undoes that work. Do not infer that a failed send committed zero bytes.

A parked wait registers one callback on its receiver's stop token. Abort and expiry
walk the slot's existing active list on the owning shard. A stopped wait stays stopped
when the deadline fires. Receiver stop or release can still stop an undelivered
completion. Each operation completes at most once.

### Wait lifecycle

The phase of a stream wait tells the shard what to do next. The slot's active list separately
tracks which waits still belong to that connection. A queued wait can outlive its slot.

| Phase | What happens next | On stop |
| --- | --- | --- |
| `Idle` | Start can finish immediately, run inline or park. | A pre-cancelled start finishes stopped. |
| `Parked` | A wake detaches the reader. A full direct offer can leave it parked. | Detach and queue one stopped completion. |
| `ResumeQueued` | The ready pass enters `Running` and calls the policy. | Switch to `CompletionQueued` in the same queue entry. |
| `Running` | Finish, park again or queue the next buffered chunk. | Finish stopped on the current call stack. |
| `CompletionQueued` | The ready pass delivers the saved outcome without resuming the policy. | Replace the outcome in place. |
| `Completed` | The receiver can destroy the operation. | No callbacks remain. |

These rules keep a slot safe to reuse.

- A parked wait occupies its slot's kind pointer and is linked on the slot's active list.
- A one-shot receive with buffered data joins the active list only for the inline handler.
  Release can unlink it there. It still completes inline and never occupies the parked pointer.
- A wake, or a stop request, detaches the parked pointer before queueing, so a second wake cannot queue it
  twice.
- A queued completion stays on the active list until it runs, so `release` can turn its saved outcome into
  stopped and unlink it.
- `release` disarms the timer, removes receiver callbacks, stops and unlinks active
  waits and clears the terminal error and abort flag before the slot can be reused.
- A queued completion that runs after release cannot act on a replacement connection.

A `connect` operation records the slot generation when TCP assigns it an index.
It owns the open until handover. To cancel a pending open, stop its receiver.
On failure or stop it releases the slot only if the generation still matches.
If an indexed release already returned the slot, the old completion leaves it alone.
An accept that was queued with a connection and then stopped
gives that connection back to the brick. A reset before `Connected` reports `Refused`; after it, `Reset`.

### Borrowed reads

`read()` returns a sender whose value is `std::expected<Stream::View, stream::Error>`.
It borrows the queued input using the existing read slot. There is no payload copy.
When the task resumes it sees the chunks currently available, including bytes that
arrived after the first wake. An empty successful view means that the peer has
finished sending and the queue is empty. If a FIN and a reset reach the same wake
pass, queued bytes come first. Once drained, both a parked reader and a new reader
see `Error::Reset`. This also applies to the retrying reader.

In a task returning `std::expected<void, aloe::stream::Error>`, check the result
before inspecting the view.

```cpp
for (;;) {
    const auto input = co_await stream.read();
    if (!input) {
        co_return std::unexpected{input.error()};
    }
    if (input->empty()) {
        break;
    }
    for (auto chunk : *input) {
        decoder.push(chunk);
    }
    stream.consume(input->size_bytes());
}
co_return co_await stream.close();
```

The view and its spans expire on consume, another TCP input pass or release.
Finish using them before suspending again. Consume explicitly. If the decoder
leaves a suffix, a new read can return that suffix immediately. A parser that
needs more bytes to progress can use `wait_readable(n)` for a larger threshold.
Use only one reader, including any handler operations.

The [HTTP example](../../examples/http_get/http_get.cpp) propagates a failed
operation to its caller with `std::unexpected`. The
[reconnect example](../../examples/reconnecting_client/reconnecting_client.cpp)
checks the reason to decide whether to retry. A stopped completion bypasses
the value channel. A task that returns an `unexpected` completes with a value,
so a caller using `spawn` must observe that result before the scope discards it.
The [demo host](../../examples/support/demo_network.hpp) uses `then` for this.

### Direct receive

Use `co_await stream.receive(handler)` when one contiguous span is enough to make progress. The
result is `std::expected<std::size_t, aloe::stream::Error>`. The value counts the bytes the handler
consumed, including zero. `readable(n)` remains the option for a threshold across several chunks.

```cpp
aloe::runtime::task<void> echo_one_connection(auto stream, aloe::runtime::Scheduler scheduler) {
    for (;;) {
        auto read = co_await stream.receive(
            [](auto& connection, std::span<const std::byte> bytes) noexcept {
                return connection.try_send(bytes);
            });
        if (!read) {
            if (read.error() == aloe::stream::Error::PeerClosed) {
                std::ignore = co_await stream.close();
            }
            co_return;
        }
        if (*read == 0) {
            if (!(co_await stream.writable(1))) {
                co_return;
            }
            co_await scheduler.schedule();  // allow a later step to reclaim buffers
        }
    }
}
```

The sender owns the handler, including a move-only handler connected as an rvalue. Each operation
offers at most one nonempty span. Return a `std::size_t` in `[0, bytes.size()]` from the nonthrowing
handler. The unconsumed suffix remains available to the next read. TCP segments need not coincide
with message boundaries. The callback can use the connection's immediate send operations. Never
retain the span or suspend the handler, call `consume` on these bytes, release the underlying brick
directly, reenter the loop or drive timers. The example copies the echoed bytes on transmit.
For a fixed-size reply, use [`connection.try_send(n, writer)`](tcp.md#sending-one-segment-in-place)
inside the handler. The stream also exposes this synchronous overload. Use `prepare` and `commit`
when the final length is known only after encoding.

- If bytes are already queued, the handler sees the first chunk and the operation completes inline
  from start. Returning zero keeps that chunk intact. Arrange progress before retrying.
- Otherwise the operation parks. `TcpStack::on_receive` calls `Streams::process` on the shard thread.
  While a receive is parked, this uses [direct TCP delivery](tcp.md#direct-application-delivery).
  A matching handler can process the packet and commit a reply before the shard's early flush.
  The operation queues the consumed count. The execution receiver and coroutine run later in
  `run_once`. The handler itself is synchronous application code, never a scheduler hop.
- The brick queues data that cannot be offered directly, including reassembly and data with FIN.
  The wake pass schedules the operation. Its handler then sees the first queued span on the run queue.
  After the first offer, later packets in the same burst queue until the coroutine reads again.
  Other connections' ordinary reads retain their threshold semantics.

A stop before an offer prevents the call. A stop requested inside a handler wins over its
return value, including a one-shot handler that runs inline before its callback is installed.
That inline read joins the active list and checks its receiver token on return while it
still belongs to the original slot.
A stop can also replace a queued result until completion. The consumed prefix and a committed
reply remain effective. As with other waits, use the stream handle for cancellation and release.
Releasing inside either receive handler stops the old read once, even if a new connect
immediately reuses the slot. Finish reading the borrowed bytes before release. The old
handler's count and any suffix cannot be applied to the new connection.
A custom composition should pass its TCP input to `streams.process(segments, now)` for direct offers,
then process errors and wake as usual. Using the original two-argument TCP process alone still
supports the sender through the queued path.

### Automatic retry

The experimental `receive_each(RetryWhenWritable{n}, handler)` takes a synchronous
nonthrowing handler returning a prefix length. A full count leaves the reader armed.
A short count means a write blocked. TCP keeps the suffix. The runtime waits for
`n` bytes of credit, yields one turn for packet reclamation and rearms the reader.
Use a positive threshold no larger than the connection's payload MSS. An incomplete
message needs its own framing state. Returning zero for missing input would keep
offering the same bytes.

This overload composes the existing persistent reader, credit wait and scheduler
in one child task. It captures the connection identity before starting. Reserve
both readable and writable waits for the operation. It completes with
`expected<void, stream::Error>` on EOF or error and propagates cancellation.
A full offer never resumes the child task. There is a [per-reader frame cost](../benchmarks/runtime-contract.md).

### Persistent receive

`co_await stream.receive_each(handler)` keeps one reader armed across fully consumed spans. Use
it when the handler can process several inputs without resuming its task. The handler has the
same borrowing and threading rules as [direct receive](#direct-receive). It returns a
`runtime::ReceiveAction` with the consumed byte count and an optional `again` flag.

```cpp
aloe::runtime::task<void> echo_connection(auto stream, aloe::runtime::Scheduler scheduler) {
    for (;;) {
        auto last = co_await stream.receive_each(
            [](auto& connection, std::span<const std::byte> bytes) noexcept {
                return aloe::runtime::ReceiveAction{.consumed = connection.try_send(bytes)};
            });
        if (!last) {
            if (last.error() == aloe::stream::Error::PeerClosed) {
                std::ignore = co_await stream.close();
            }
            co_return;
        }
        // The writer accepted only a prefix. Give buffers a chance to return before retrying.
        if (!(co_await stream.writable(1))) {
            co_return;
        }
        co_await scheduler.schedule();
    }
}
```

- With full consumption and `again` true (the default), a direct offer leaves the operation
  parked. More offers can arrive in this burst. No completion or new operation is needed.
- Set `again = false` to finish after consuming the entire span. Any short return, including
  zero, also finishes and leaves the suffix unread. The successful result counts bytes consumed
  from the **last** span. Keep any running total in the handler.
- The shard delivers buffered data one chunk per ready pass, including data present at start,
  reassembled packets and data with FIN. It checks for more buffered data before parking again.
  EOF after draining yields `PeerClosed`. A reset or other terminal error propagates through
  the same result type as `receive`.
- Stop and release use the ordinary stream wait rules. A handler may already have committed a
  reply when cancellation wins. Never keep the borrowed span or start another reader while
  this one is active.

## Design notes

**Built on the bricks, never beside them.** Every primitive the runtime drives is a `loop` type a
hand-written loop drives the same way, and the step is that loop with the stack call and `run_once` in it.
A capability lands in the bricks first, as a plain call or an event a caller drains, and the runtime wraps
it in a sender afterwards; the runtime never has a capability the bricks lack.

**A direct call, not a receive sender.** The layer above gets frames by one call from the loop, run to
completion, and transmits by one call into the queue. A receive sender completing with a burst would put an
operation state and stdexec on the per-frame path. Senders begin one layer up, at the connection, where a
parked operation is worth an operation state, and in phase 1 they park in wait slots the runtime keeps and
wake from the event list the TCP brick reports.

**A device-free context.** The scheduler points at a `ShardContext`, not at a `Shard<Device, Stack>`, so the
scheduler, the timer senders and the task are one concrete type for every backend, and tasks never carry a
device type in their signatures. The context is tested without a device, and time is a stamp the loop passes
in, so a test drives the wheel and the drain with any clock it likes.

**One wheel per shard, never a timer per operation.** Timers are intrusive nodes swept once per tick. TCP
arms and re-arms them on every segment, which is why arm and cancel are constant-time and allocation-free.

**The task environment.** stdexec's P3552 task takes its scheduler type from its environment. With the
default environment the scheduler is type-erased and every await may reschedule through it. `ShardEnvironment`
names the concrete `Scheduler`, whose senders say they complete where they start, so the task awaits them
directly. The switch applies to every awaited sender, which is why threading contract rule 4 exists. A test
pins the saving: a task awaiting a timer costs one wheel entry and no run-queue push.

**Admission closes once, with the drain check.** Control posts, ARP and ICMP forwarding and `try_finish`
share one mutex. A successful post before the final check leaves work for the shard to run. Once the check
closes admission, `post_control` leaves the node with the caller and both kinds of forwarding return `Closed`.
`drained()` stays a query. Pending ICMP errors keep the shard alive until every accepted batch has run, including
during the drain after a thread hook fails. One atomic flag skips the lock on an empty step. The owner copies a
batch out of the FIFO under the lock and applies it after releasing the lock.

**The destination owns its ARP forwarding slots.** Each slot carries an IP address and a MAC. It stays in use until
its sink callback returns, and the callback runs outside the control lock. Posting a forward uses the preallocated
node directly. Ordinary control posts use caller-owned nodes, so the stop can still be posted while every forward
slot is in use.

**Logging behind an alias.** Shards log only on cold paths, through [`log`](log.md)'s quill alias: a shard
starting and draining, a task failing, a hook or pin failing. Nothing logs inside a tick.
