# TCP Module

The tcp module (`common/tcp/`) is the TCP brick: one `tcp::Stack` per shard, over that shard's
[`net`](net.md) IPv4 brick and its [loop](loop.md)'s timer wheel. It opens connections in both directions,
carries data both ways without copying it, holds what arrives above a gap as the packets it arrived in and
reports it with SACK blocks, scales its window, closes with FIN and RST, keeps every segment it sends, as the
packet it left in, until the peer acknowledges it, and recovers from a loss by what the peer's SACK blocks report
and by time, RACK-TLP: phase 1 of the [roadmap](../roadmap.md), and steps 3 to 5 of phase 2, reliable send, the
receive side and loss recovery with SACK. The first part of step 6 hardens it against a peer off the path: initial
sequence numbers no observer can predict, and RFC 5961's checks, under which a forged RST, SYN or old ACK moves counters
and nothing else. The second gives a connection its end: the side that closes first waits in TIME_WAIT, a `release()`
after `shutdown_write()` leaves the rest of the close to the stack, and keepalive, off by default, ends a connection whose peer
is gone. With `FailFastIcmpErrors`, matching ICMP reports end a connection with `Unreachable`. Each tick calls `process` for TCP segments
and `process_errors` for the IPv4 error list, then uses
`poll_event` to drain notifications, the connections' own non-blocking operations, and `flush` for the resends and
ACKs that waited. Every connection is a [stream](stream.md): the contract TLS and WebSocket
reuse later. Everything is reached through the umbrella `#include <aloe/tcp>` (`export/aloe/tcp`), and targets
link `Aloe::Common::Tcp`. It depends on [`net`](net.md), [`stream`](stream.md), [`loop`](loop.md),
[`device`](device.md), [`wire`](wire.md) and [`core`](core.md), and not on [`execution`](execution.md),
[`log`](log.md) or DPDK: nothing here names the asynchronous model, logs, reads a clock or blocks.

## Key types

- **`aloe::tcp::Stack<Ip, CongestionControl = NewReno, IcmpErrorsT = tcp::IcmpErrors, Mtu = FixedMtu>`** -- the brick, templated on the IP brick below it
  (`net::Ipv4<Device, NeighboursT>`, of either neighbour policy) with [congestion control](#congestion-control)
  and policies for [ICMP errors](#icmp-errors) and [MTU](#fixed-mtu). Constructed from the IP brick, a `loop::TimerWheel&` and a `TcpConfig`, which it
  validates (throwing `std::invalid_argument`); it refuses the same way an IP brick that can resolve no neighbour, a
  static brick with an empty table, whose message says to give `net::StaticNeighbours` its entries or build the brick
  with `net::LearnedNeighbours`. Every slot, node and list is allocated there
  and never again, and the key of its initial sequence numbers is drawn there from the kernel (throwing
  `std::system_error` when the kernel gives no random bytes). `process(segments, now)` takes
  `ip.received(Ipv4Protocol::Tcp)` and leaves every packet moved out or released; `poll_event()` removes one pending
  notification; `flush(now)` retries the resends that waited for their packet, a tail probe's among them, and sends the
  ordinary ACKs that waited. `listen(port)` and `unlisten(port)` manage listeners; `connect(peer, now)` returns a
  `SynSent` connection the caller owns, or a `ConnectError`; the slot is the caller's even while its SYN waits for ARP.
  `connection(index)` is the handle of any slot. `counters()`, `pending_events()`, `table_size()` (the flows in the
  table), `slots_in_use()` (the slots taken, owned or not: a `Closed` connection holds its slot until `release()`, and
  no flow), `in_use(index)` (whether one slot is taken), `released_in_time_wait()` (the released connections waiting in
  `TimeWait`), `nodes_available()` (free shared receive nodes), `reserved_nodes_available()` (unused in-order
  reservations across all slots), `send_nodes_available()`, `max_receive_budget()`, the largest receive budget the
  configuration allows, counted in the stack's own MSS without timestamps (373760 bytes with the defaults, where a
  timestamped connection's is 370688), and `sent_segment(connection, position)`, one entry of a connection's
  retransmission queue with its scoreboard marks, `reported` and `lost`, are for tests and monitoring;
  `force_next_isn(isn)` and `force_recover(connection, recover)` are for tests. The stack keeps the stamp of the last
  `process`, `flush` or `connect` and uses it for everything a connection does in between. It names its types
  `ConnectionType` and `EventType` for handles and events, `Policy` for congestion control,
  `IcmpPolicy` for ICMP errors and `MtuPolicy` for segment sizing. Connection and event types use the same defaults.
- **`aloe::tcp::Connection<Ip, CongestionControl, IcmpErrors, Mtu>`** -- one connection, a slot of its stack with a stable `index()` and
  address until `release`. It models `stream::IsStream`: `unread()` and `consume(n)` on the receive side; `writable_bytes()`,
  `prepare(n)`, `commit(n)`, [`try_send(n, writer)`](#sending-one-segment-in-place) and the copying helper `try_send(bytes)` on the transmit side; `shutdown_write()`, `abort()` and
  `release()`. `shutdown_write()` queues a FIN in `Established` and `CloseWait` and does nothing elsewhere. `abort()` closes the
  connection at once, with a RST in every state but `SynSent`, and does nothing in `Closed` and `TimeWait`. `release()`
  is the owner's last call, after which the handle is invalid and no event for the connection is raised again: in
  `FinWait1`, `FinWait2`, `Closing` or `LastAck` with nothing unread, and in `TimeWait`, the stack takes the connection,
  sends no RST and frees the slot when the connection ends; anywhere else it frees the slot at once, after `abort()`'s
  RST unless the connection is `Closed` or in `SynSent` (see "Ownership is logical state" under
  [design notes](#design-notes)). TCP adds `state()`, `local()`, `remote()`, `payload_mss()`, `timestamps()`, `sack()`,
  `window_scaling()`, `committed()`, `acknowledged()` and `unacknowledged()`. For tests and monitoring it reports
  whether an application holds it, `owned()`, false before `Accepted` and once `release()` handed it to the stack, and
  the receive side:
  `receive_budget()` (the budget the handshake settled), `receive_window()` (the bytes on offer from RCV.NXT to the edge
  already offered), `window_shift()` and `peer_window_shift()` (both scales, zero without scaling), and
  `out_of_order_segments()` and `out_of_order_bytes()` (what is held above a gap, outside `unread()`); and the send
  side: `queued_segments()` (the retransmission queue's length), `delivered()` (payload bytes credited by ACKs
  and SACK, including repeat credit after reneging), `in_flight()` (what the
  congestion window is held against: submitted sequence space less what the peer acknowledged or reported received
  and less what is marked lost and not resent since), `reported_bytes()` and `lost_bytes()` (those two totals of the
  scoreboard), `srtt()` and
  `rto()` (the estimator, the backoff included), `retransmit_count()` (RTO retries submitted since the last ACK of
  new data, with the closed-window exception below), `congestion_window()` (the policy's window, and in
  recovery the rate reduction's on its way down to the policy's target) and `congestion_state()` (the policy's state),
  `recovery_state()` and `in_recovery()`, `duplicate_acks()` (since `acknowledged()` last moved; in recovery an ACK of
  new data does not clear the count, and without SACK it takes off the duplicates its advance accounts for),
  `reordering_window()` (RACK's, as the connection stands), `tail_probe_in_flight()` and `tail_probe_verdict_open()`
  (the tail loss probe's two facts), and `probing()` (zero-window probes running).
- **`aloe::tcp::ConnectionEvent<Ip, CongestionControl, IcmpErrors, Mtu>`** -- what `poll_event` returns: the connection and the
  `stream::Events` taken from it. The flags are edges; `poll_event` and `release` are the only things that
  clear them.
- **`aloe::tcp::ReadView<Packet>`** -- `unread()`: a forward range of `std::span<const std::byte>`, one span
  per held packet's unconsumed payload, over the packets themselves. `size_bytes()` returns the total
  unread byte count in constant time. `consume` and the next `process` invalidate the view.
- **`aloe::tcp::TcpConfig`** -- slots per shard (`connections`), `listeners`, the per-connection packet cap
  `receive_segments`, in order and above a gap together, which also sizes the default byte window, the byte
  window `receive_window` when one is set, the in-order allowance `receive_reserved` per slot and the shard's
  shared `receive_pool` of held-packet nodes, the send cap `send_segments` and the shard's `send_pool` of
  retransmission-queue nodes, the ephemeral port range, the
  retransmission timer's `rto_initial`, `rto_min` and `rto_max`, the caps `retries` and `data_retries`, the life
  cycle's `released_retries`, `fin_wait2_timeout` and `time_wait`, keepalive's `keepalive_idle`, `keepalive_interval`
  and `keepalive_probes`, the `user_timeout`, the options `timestamps`, `sack` and `window_scaling`, the `delayed_ack`,
  the tail loss probe's `tail_probe_ack_delay`, `retransmit_defers`, the ARP wait's `unresolved_retry` and
  `unresolved_polls`, the local send settings `tx_retry` and `tx_timeout`, the limiter's `challenge_ack_interval`
  and the floor under the peer's MSS, `min_peer_mss`.
- **`aloe::tcp::TcpCounters`** -- monotonic, one per drop reason and one per send failure: what was sent by
  kind and resent by cause, challenge ACKs and the answers the limiter held back, recoveries, duplicate ACKs and
  round-trip samples, segments held above a gap and released for room, ACKs that carried SACK blocks or a duplicate
  SACK, sent and received, ACKs the delay timer sent, what RACK marked, reordering seen, reneging, tail probes and their
  verdicts, undos by their sign, keepalive's probes, connections opened, accepted, closed, reset and timed out, those
  keepalive gave up, handshakes refused for the peer's MSS and SYNs whose payload was discarded, connections released
  during their close and how each ended, the RSTs a release sent for unread bytes, waits in `TimeWait` and how each
  ended, every reason a segment was dropped, and `send_refused`,
  `send_unresolved`, `commits_refused` and `allocation_failures`.
- **`aloe::tcp::RecoveryState`** -- where a connection's loss recovery stands: `Open`, nothing known lost;
  `Recovery`, from the first entry marked lost to the ACK that covers what was sent by then; `Loss`, from an expiry
  of the retransmission timer to the same.
- **`aloe::tcp::IsCongestionControl`**, **`AckInfo`**, **`NewReno`**, **`NoCongestionControl`** -- the policy
  concept, with the hooks `on_congestion`, `target` and `on_undo` for a recovery whose window the connection
  regulates, what an ACK of new data tells it, whether the window was in use among it, and its two models; see
  [below](#congestion-control).
- **`aloe::tcp::IsIp`** -- what the brick asks of the IP layer: `allocate`, `send`, `address`, `max_l4_size`,
  `next_hop`, `resolves_neighbours` and `queue`; for the frame template the type `Prebuilt`, `prebuild`, `stale` and
  `send_frame`; and the constant `learns_neighbours` (see the [net page](net.md)). `net::Ipv4<Device, NeighboursT>`
  models it under either policy. The brick reads the mode through `learns_neighbours` alone: over a brick whose
  constant is false the ARP poll is not compiled.
- **`aloe::tcp::FlowTable`** -- the fixed open-addressing index from a `FlowKey` (remote address, remote
  port, local port) to a slot: linear probing, backward-shift deletion, at most half full, no allocation
  after construction.
- **`aloe::tcp::State`** -- the RFC 793 states the brick has: `Closed`, `SynSent`, `SynReceived`,
  `Established`, `FinWait1`, `FinWait2`, `CloseWait`, `Closing`, `LastAck` and `TimeWait`, the last appended so that no
  value moved. A close this side began raises `Closed` as it enters `TimeWait`, and `state()` reads `TimeWait` until the
  wait ends and `Closed` after it, so code that learns of a completed close from `state() == State::Closed` reads the
  event instead, or takes both.
- **`aloe::tcp::ConnectError`** -- `TableFull` (no slot, or no retransmission-queue node for the SYN),
  `NoPort`, `Unplaceable`, `NoRoute` (no next hop: off the subnet with no gateway, or, over a static IP brick, a
  neighbour outside its table). **`aloe::tcp::ListenError`** -- `InUse`, `TableFull`.
  **`aloe::tcp::Endpoint`** -- an address and a port.

## Usage

An echo server, a hand-written loop over one queue. One tick receives, lets the stack process, advances the
wheel, drains the events, then flushes the stack and the queue. This is the loop the two-brick test runs over
two fabric ports and `examples/tcp_echo` runs over a DPDK port:

```cpp
using Clock = aloe::core::Clock;
using Ip    = aloe::net::Ipv4<aloe::fabric::Port, aloe::net::LearnedNeighbours>;  // answer any host on the subnet
using Tcp   = aloe::tcp::Stack<Ip>;

aloe::loop::ShardQueueCounters counters;
aloe::loop::ShardQueue<aloe::fabric::Port> queue{port, 0, 64, counters};
Ip ip{queue, {.address = {10, 0, 0, 10}, .prefix = 24}};
aloe::loop::TimerWheel wheel{std::chrono::milliseconds{1}, Clock::now()};
Tcp tcp{ip, wheel, {}};
std::vector<aloe::fabric::Packet> burst(64);

std::ignore = tcp.listen(7);
while (running) {
    const auto now             = Clock::now();
    const std::size_t received = queue.receive(burst);
    ip.process(std::span{burst}.first(received), now);
    tcp.process(ip.received(aloe::wire::Ipv4Protocol::Tcp), now);
    tcp.process_errors(ip.errors(), now);
    std::ignore = wheel.advance(now);  // timer events join the receive events before the drain

    while (const auto event = tcp.poll_event()) {
        Tcp::ConnectionType& c = *event->connection;
        if (event->events.readable() || event->events.writable()) {
            echo(c);
        }
        if (c.peer_closed() && c.unread().empty() && c.state() == aloe::tcp::State::CloseWait) {
            c.shutdown_write();
        }
        if (event->events.terminal()) {
            c.release();
        }
    }
    tcp.flush(now);
    std::ignore = queue.flush();
}
```

The IP brick resolves nothing on the wire unless its type says so. An echo server that answers whoever connects from
the subnet builds it with `net::LearnedNeighbours`, as above; a client of venues it knows builds a static brick, the
default policy, and names its next hops in `net::StaticNeighboursConfig::entries`, the brick's third argument, and
then a SYN from a neighbour outside that table is dropped as `dropped_no_route` and a `connect` to one returns
`NoRoute` (see the [net page](net.md)). A static brick with an empty table can reach nobody, and the `Stack`
constructor refuses it. Over a static brick the stack compiles no ARP poll, and a connection's frame template is built
once and never goes stale.

The drain is explicit: nothing calls back into the program, and the program decides what to do with each
connection and in which order. A client is the same loop with `tcp.connect(peer, Clock::now())` before it
and a send on `Connected`. The echo is the one place a byte is copied, because an echo is defined as sending
back what came in; the copy goes straight from the received packet into the packet that leaves:

```cpp
void echo(Tcp::ConnectionType& c) {
    while (!c.unread().empty()) {
        const std::span<const std::byte> chunk = c.unread().front();
        const auto out                         = c.prepare(chunk.size());
        if (!out) {
            return;  // no room now: resume on Writable
        }
        std::ranges::copy(chunk.first(out->size()), out->begin());
        if (!c.commit(out->size())) {
            return;  // refused: the bytes are still unread, retry on the Writable hint
        }
        c.consume(out->size());
    }
}
```

Consuming after the commit keeps the bytes if the commit is refused; the consume then frees the window after the segment
has left, which costs a window update at the flush when it at least doubles the window on offer. An application that
produces its own messages has nothing to copy: it encodes straight into the span `prepare` returns and commits what it
wrote. For an existing buffer, `try_send(bytes)` copies as much as the connection accepts now.
Keep `bytes.subspan(accepted)` for the next write, where `accepted` is the returned byte count.

A program over a multi-queue device runs one such loop per queue, each with its own IP brick, TCP brick and
wheel. Every queue shares one address, so over learning bricks the ARP reply to a request one loop sent can arrive on
another queue: each loop sets `net::LearnedNeighboursConfig::report_unsolicited_replies` and hands what `ip.resolved()`
reports to the other loops' `ip.apply_resolution`, as the [net page](net.md) describes. Static bricks have nothing to
forward: each knows its neighbours from its own table.

### Sending one segment in place

When the encoded length is known, `try_send(count, writer)` checks credit once and lets a
synchronous writer fill one packet. The same call is available on a runtime stream and on the
connection passed to a receive handler. For example, this sends one eight-byte record.

```cpp
bool send_record(auto& connection, std::uint64_t id) noexcept {
    return connection.try_send(8, [id](std::span<std::byte> out) noexcept {
        for (unsigned i = 0; i < 8; ++i) {
            out[i] = static_cast<std::byte>((id >> (8 * i)) & 0xffU);
        }
    });
}
```

- A size of zero or above `payload_mss()`, insufficient credit, an open preparation or failure to
  allocate a packet returns false without calling the writer. An existing preparation stays open.
- The writer must be nonthrowing and return void. Fill all `count` bytes. Do not keep the span,
  suspend, drive the stack or change connection state inside the writer. Its only job is encoding.
- True means TCP accepted all the bytes. False leaves the sequence available for a retry. A device
  refusal or an exhausted send queue can occur **after** encoding. Advance application state only
  on success. Wait for credit or the retry hint when appropriate. A record larger than the MSS
  needs segmentation by the application or the copying helper. The peer may also advertise less
  than the record size indefinitely. Allow smaller writes if progress requires it.

The existing `prepare` and `commit` pair still supports a shorter final encoding and a delay between
the two calls. The commit checks the current windows again. Both paths share the same retransmission
entry, idle restart, loss recovery, window accounting and refusal handling.

### Direct application delivery

The two-argument `process` keeps the queue and event interface. An application that owns the loop can
pass a third argument to handle new in-order bytes immediately. In the loop above, replace the TCP
receive call with this one and keep the event drain, including `echo(c)` on `Readable` or `Writable`.

```cpp
tcp.process(ip.received(aloe::wire::Ipv4Protocol::Tcp), now,
            [](Tcp::ConnectionType& c, std::span<const std::byte> bytes) noexcept -> std::size_t {
                return c.try_send(bytes);
            });
```

This handler echoes the prefix it can send. The return value counts bytes the application consumed.
The span refers to the received packet and expires when the handler returns. A TCP segment may contain
a partial message or several messages. Parse the stream accordingly. Each offered span starts after all
previously consumed data, and the stack may call the handler several times in one burst.

- Return `bytes.size()` to consume everything. TCP returns the packet without taking a receive node
  or raising a new `Readable` event. An ACK of earlier data can still raise `Acked` or `Writable`.
- Return a smaller count, including zero, to leave a suffix. TCP moves the packet handle into the
  receive queue, stores the remaining offset and length and raises `Readable`. The next payload joins
  the queue until the application drains it. The handler does not see the same bytes a second time.
- The offer requires an owned, established connection whose opening event has been drained, no
  unread or reassembly backlog, no FIN on this segment and capacity to keep a possible suffix.
  The other cases follow the ordinary receive rules. Keep polling events, including close and error
  notifications. The runtime uses queued delivery for `readable(n)` and supports one direct offer
  through [`stream.receive(handler)`](runtime.md#direct-receive).

The callback runs synchronously on the shard and must be nonthrowing. It can send a reply on the
connection. While the callback runs, TCP charges the offered bytes and one packet slot against
the receive window. The slot covers a possible unread suffix without taking a receive node.
With `receive_segments = 1`, a reply from the callback therefore advertises zero even when
the byte budget has room. Consuming the whole span frees the slot and lets the next flush
reopen the window. A retained suffix keeps the slot until the application drains it.
The borrowed span is separate from `c.unread()`. Do not pass its length to `c.consume()`. Do not
reenter packet processing, flush the stack, advance timers or retain the span. Release invalidates
the handle and the offer immediately. A new connect can reuse the slot before the callback
returns. Only a live offer charges unread bytes without a queued packet, so TCP can discard
the old result without touching the replacement's receive window or raising an event on it.

### As tasks

The [runtime](runtime.md) writes this loop for you. `runtime::TcpStack` composes the IP brick,
TCP brick and stream owner for each shard. Its third argument selects the neighbours and its fourth
selects ICMP handling. The fifth selects the [MTU policy](#fixed-mtu), which defaults to `tcp::FixedMtu`.
A task per connection awaits the senders on the [stream page](stream.md).

```cpp
using Stack = aloe::runtime::TcpStack<aloe::ethdev::Port, aloe::tcp::NewReno, aloe::net::LearnedNeighbours>;

aloe::runtime::task<void> echo(Stack::StreamType stream) {
    auto reply = [](auto& connection, std::span<const std::byte> bytes) noexcept {
        return connection.try_send(bytes);
    };
    if (co_await stream.receive_each(aloe::runtime::RetryWhenWritable{1}, reply)) {
        std::ignore = co_await stream.close();
    }
}

aloe::runtime::task<void> serve(Stack::StreamsType* streams, aloe::runtime::Scheduler scheduler) {
    for (;;) {
        auto stream = co_await streams->accept(7);
        if (!stream) {
            break;
        }
        scheduler.spawn(echo(std::move(*stream)));
    }
}
```

The task is the loop's echo with the waiting written as `co_await`: the brick, the drain and the flush are the
same calls, made by the shard's step.

### The examples

`examples/tcp_echo` is the hand-written loop on one queue of a DPDK port; `examples/tcp_echo_tasks` is the
same echo as tasks over `Runtime` and `TcpStack` on every queue the port opens. Both take the same arguments,
listen or connect, and print their counters when they stop:

```bash
tcp_echo <port> <address>/<prefix> [<gateway>] (--listen <port> | --connect <host>:<port>)
         [--static <address>=<mac>... | --learn-arp] [-- <EAL arguments...>]

sudo ./build/debug/examples/tcp_echo/Aloe.Examples.TcpEcho net_tap0 10.78.0.2/24 --listen 7 --learn-arp \
    -- --vdev=net_tap0,iface=aloe0
ip addr add 10.78.0.1/24 dev aloe0 && ip link set aloe0 up && nc 10.78.0.2 7     # in another shell, as root

sudo ./build/debug/examples/tcp_echo_tasks/Aloe.Examples.TcpEchoTasks net_tap0 10.78.0.2/24 --connect 10.78.0.1:7007 \
    --learn-arp -- --vdev=net_tap0,iface=aloe0                # against a kernel echo server on port 7007
```

The IP brick is a static one, which knows its neighbours from the `--static` entries alone, unless `--learn-arp`
builds a learning one, which resolves them on the wire; the two options exclude each other. A tap interface's MAC is
new on every run, so the tap lines learn it; on a card whose router is known, a gateway takes a `--static` entry for
it, and a static brick refuses a gateway with no entry at start. The
client sends one line, prints its echo and closes; the server echoes until interrupted. The kernel's
listener needs a port the host firewall opens: Fedora's firewalld opens only 1025-65535 on a new interface
and can reject the SYN with an ICMP error. A matching report ends the connect with `Unreachable`.

## Fixed MTU

`tcp::FixedMtu` is the default and only supported fourth argument of `tcp::Stack`.
`stack.advertised_mss()` is the MSS sent on SYN and SYN-ACK, computed from the IP payload limit
less the fixed TCP header. After the handshake, `connection.payload_mss()` is the smaller of the
two MSS values less the timestamp option when negotiated. With an IPv4 MTU of 1500, a peer MSS
of at least 1460 and timestamps, the stack advertises 1460 and each segment carries up to 1448
data bytes. `connection.writable_bytes()` can be smaller as the windows and send queue fill.

`stack.max_receive_budget()` gives the configured upper bound. Read `connection.receive_budget()`
for the budget that the handshake settled on this connection.

A fragmentation-needed report never changes these limits. With `FailFastIcmpErrors` a matched report
ends the connection with `Unreachable`. The owner can read the reported MTU, which may be zero, before
release. With `IgnoreIcmpErrors`, ordinary retransmission and timeout rules continue. Neither mode
splits retained packets or caches a smaller MTU for the next connection. Check the path and configure
an appropriate port MTU before reconnecting.

## ICMP errors

The [CMake option](../guides/getting-started.md#options) `DEFAULT_ICMP_ERROR_POLICY` selects the
`tcp::IcmpErrors` alias. `FAIL_FAST` (the default) selects `FailFastIcmpErrors`, and `IGNORE` selects
`IgnoreIcmpErrors`. The same choice drives IPv4 collection and the defaults for `tcp::Stack`,
`tcp::Connection`, `tcp::ConnectionEvent` and `runtime::TcpStack`. Both policies remain available in one build.

When composing the bricks, enable collection explicitly on IPv4 as well as selecting fail-fast on TCP
to override an `IGNORE` build. The runtime sets both from its fourth template argument.

```cpp
using ReportingIp = aloe::net::Ipv4<Device, aloe::net::StaticNeighbours, true>;
using Tcp = aloe::tcp::Stack<ReportingIp, aloe::tcp::NewReno,
                             aloe::tcp::FailFastIcmpErrors, aloe::tcp::FixedMtu>;
using QuietIp = aloe::net::Ipv4<Device, aloe::net::StaticNeighbours, false>;
using QuietTcp = aloe::tcp::Stack<QuietIp, aloe::tcp::NewReno,
                                  aloe::tcp::IgnoreIcmpErrors, aloe::tcp::FixedMtu>;
```

`IgnoreIcmpErrors` omits TCP's per-send correlation fields, per-connection report and error processor.
`process_errors` does nothing, `apply_error` returns false and `icmp_error()` stays empty. TCP timeouts
and retransmissions still apply. The separate IPv4 switch in the example removes collection for all
transports while retaining ICMP echo. Leave collection enabled to serve other transports.

A custom `IsIcmpErrorPolicy` provides a compile-time boolean `enabled`. An enabled policy supplies
`static bool terminates(State, const net::Ipv4Error&) noexcept`. TCP calls it only after matching a
report. Returning false leaves the connection and its timers alone. The following behavior describes
`FailFastIcmpErrors`, which returns true for every match.

Run `tcp.process_errors(ip.errors(), now)` after the local segment pass, before advancing timers. On several
queues, route the validated values from `Ipv4::errors()` by `tcp.error_queue(error)` and call
`tcp.apply_error(error, now)` on the owner. When the RSS description cannot predict the owner,
`error_queue` returns `std::nullopt`. Try the local table with `apply_error`. It returns true if the flow
exists here, including when the quote is stale. On a miss, the [runtime](runtime.md) tries the sibling
queues within its forwarding budget. A UDP quote has no effect on TCP.

`tcp::detail::ErrorProcessor` reverses the quoted tuple to find the queue and the connection. It ignores
TIME_WAIT. The quoted number must be a submitted segment start in the outstanding sequence interval
`[SND.UNA, SND.NXT)`. The IPv4 identification and total length must match the last successful submission
of that entry. A delayed quote of a pure ACK can share the next segment's sequence, and even a FIN's
length. The identification distinguishes those datagrams until the 16-bit counter wraps. A successful
resend or copy replaces the recorded values. A failed attempt leaves them intact. Reports for an earlier
transmission or with a rewritten identification may therefore be ignored. ICMP does not authenticate
the reporter. TCP also ignores ACKed bytes, SACK-reported entries, unsent controls and interior bytes.

| Matching state | Result |
|---|---|
| Active handshake | End the connect with `Unreachable` and send no reset. |
| Passive half-open | Free the slot silently and count a failed handshake. |
| Established or closing, owned | Try a reset, enter `Closed` and raise only `Unreachable` as the terminal event. Earlier unread data stays available. |
| Closing, released | Try a reset and free the slot without an application event. |

Copy the optional `Connection::icmp_error()` before `release()` to retain the reporter, type, code and
next-hop MTU. A runtime connect that fails before handover returns `stream::Error::Unreachable`.
The connection fails promptly even for reports that TCP typically treats as soft errors. This deliberately
departs from [RFC 9293 §3.9.2.2](https://www.rfc-editor.org/rfc/rfc9293.html#section-3.9.2.2).

`icmp_errors` counts TCP reports applied on a shard. `icmp_wrong_queue` counts reports skipped by the
single-queue helper. `icmp_no_connection`, `icmp_time_wait` and `icmp_not_outstanding` distinguish ignored
reports. `icmp_ends` counts accepted errors, with `icmp_fragmentation_needed` and `released_unreachable`
counting the corresponding subsets.

## Congestion control

The congestion control is a template parameter, the second of `tcp::Stack` and of `runtime::TcpStack`,
constrained by `IsCongestionControl`. A model is a stateless struct: a per-connection `State` the connection
embeds, default-constructible and trivially copyable, and static hooks the stack calls, so there is no virtual
call and no allocation, and a model whose hooks are empty leaves no code behind. The policy answers one
question, how much may be in flight, and is told what happened; the stack keeps every mechanic that is the
same under any policy, from the retransmission queue and its scoreboard to RACK, the tail loss probe, the
recovery states, the window in recovery, the undo, the `recover` guard, the retries and the user timeout (see the
notes from "Loss recovery" on, under [design notes](#design-notes)).

| Hook                                | Called                                                                                                                                         |
|-------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------|
| `reset(state, mss)`                 | When the connection reaches `Established`: the initial window.                                                                                 |
| `window(state)`                     | By `writable_bytes()` and the resend pass: the congestion window in bytes; in recovery the rate reduction's is used, unless the target is unbounded. |
| `on_ack(state, info)`               | On an ACK of new data, open or in the loss state; never in recovery. `info` says whether the window was in use.                                |
| `on_congestion(state, flight, mss)` | A loss was found, or a timeout is due a new reduction: the policy sets its target.                                                             |
| `target(state)`                     | By the rate reduction: the target, RFC 5681's `ssthresh`; the largest value when unbounded.                                                    |
| `on_recovery_end(state)`            | Recovery ended without an undo, or a tail probe repaired a loss: the window becomes the target.                                                |
| `on_timeout(state, in_flight, mss)` | At every expiry of the retransmission timer after the handshake: the window restarts at `in_flight` plus one segment.                          |
| `on_idle(state, mss)`               | On a commit into an empty queue more than an RTO after the last data left.                                                                     |
| `on_undo(state, prior)`             | A reduction was needless: `prior` is the state copied as the episode began.                                                                    |

The policy sets a target when a loss is found; the way from its window down to that target, while the loss is
repaired, is the connection's: Proportional Rate Reduction (RFC 9937), which hands the window back at the target with
`on_recovery_end`. A policy whose target is the largest 32-bit value has nothing to reduce: the rate reduction does not
run for it and its window stands through recovery, as Linux leaves the window alone when the threshold is infinite
(`tcp_end_cwnd_reduction`). That is `NoCongestionControl`, and it is the door a policy that owns its window in recovery,
BBR, will use. The connection copies the policy's `State` as an episode begins, which is why it must be trivially
copyable, and hands the copy back through `on_undo` when the episode's reduction turns out to have been needless.

`AckInfo::acked` gives the advance of the cumulative ACK in sequence space. `AckInfo` also records the flight
before the ACK, the MSS, the round-trip sample when one was taken and the stamp. `window_limited` and
`largest_flight` record how the connection used its window in this round
(see "The window grows only while it is used" under [design notes](#design-notes)).

For delivery-rate estimation, `AckInfo::delivered` is the connection's `delivered()` total after this ACK.
When the ACK frees whole entries, `sent` is the newest freed entry's last transmission time.
`delivered_at_send` and `app_limited` come from when that entry was queued and survive retransmission.
An advance that frees no whole entry leaves those three sample fields at their defaults. PRR accounts for
delivery within a recovery episode separately from this connection-wide total.

- **`NewReno`**, the default: RFC 5681's slow start and congestion avoidance, while the window is in use, and RFC 6928's
  initial window, `min(10 mss, max(2 mss, 14600))`, Linux's `TCP_INIT_CWND`, with an unbounded initial target. Below the
  target an ACK grows the window by the bytes it covers, at most a segment; at or above it the acknowledged bytes are
  counted and each window of them adds a segment; neither happens on an ACK that finds the window was not in use. On
  congestion the target is `max(flight / 2, 2 mss)`, RFC 5681's, where Linux's reno halves the window, and the window is
  left to the rate reduction; the end of recovery sets the window to the target; a timeout restarts the window at what
  is in flight after the timeout's marking plus one segment, one segment when everything was marked; a send after an
  idle RTO restarts at `min(IW, cwnd)`, RFC 5681's restart window, and keeps the target, where Linux's
  `tcp_cwnd_restart` first raises it to at least three quarters of the window; an undo restores the larger of each pair,
  the window it has and the one it had, the target it has and the one it had, as Linux's `tcp_undo_cwnd_reduction` and
  `tcp_reno_undo_cwnd` do. Linux's reno runs the same rate reduction, counted in packets, dividing by the window it had
  where RFC 9937 divides by the flight recorded, and toward its own target, half the window, so its windows in recovery
  differ from Aloe's.
- **`NoCongestionControl`**: the window and the target are the largest 32-bit value and every hook is empty, so the
  peer's window is the only limit. Recovery still happens, RACK, the tail probe, the duplicate count, the RTO, the
  retries and the user timeout; what goes is the reaction to loss as a congestion signal: no rate reduction, an undo
  that restores nothing, and what is marked lost goes again as soon as it is marked. After a timeout the next ACK, of
  any kind, sends every entry the timeout marked at once. It is for private cross-connects, and it is as tested as
  `NewReno`: every scenario script that names no policy runs under both.

A program picks one by naming it; the default is `NewReno`:

```cpp
using Tcp      = aloe::tcp::Stack<Ip>;                                   // NewReno
using CrossTcp = aloe::tcp::Stack<Ip, aloe::tcp::NoCongestionControl>;  // the peer's window only
using Stack    = aloe::runtime::TcpStack<aloe::ethdev::Port, aloe::tcp::NoCongestionControl>;  // default neighbours
```

## Counters

`TcpCounters`, one per stack, monotonic, read on the owning thread or after it has stopped. Every drop and every send
failure increments exactly one counter. The counters are the signal that a connection left the fast path, and no event
says so: the code that serves a connection sees a loss only as lateness, `Readable` when the gap fills and `Acked` when
the resend is acknowledged, and `recovery_state()`, `retransmit_count()` and `probing()` answer for one connection. One
that never leaves it moves none of `retransmits`, `fast_retransmits`, `recoveries`,
`retransmits_deferred`, `retransmits_copied`, `tail_probes`, `reorder_timeouts`, `zero_window_probes` and
`dropped_paws`; one whose incoming segments each arrive once and in order moves none of `out_of_order_held`,
`out_of_order_released`, `sack_acks_sent` and `duplicate_sacks_sent`; and one whose own segments each arrive once and in
order moves none of `sack_acks_received`, `duplicate_sacks_received`, `rack_marked`, `reordering_seen` and the undos. A
tail probe can go with nothing lost, when the peer's ACK takes longer than the probe's wait, two round trips and, for a
lone segment, the allowance: `tail_probes_needless` counts those it learns of.

An RTO resend counts in `retransmits` once TX accepts it, even if a local retry or a flush completes it.
Other entries marked lost count in `fast_retransmits` at the first attempt per mark. The three budget counters
include owned connections, half-open passive connections and connections released during close. They identify
the cause even when the connection ends without an application event.

| Group       | Counter                           | Counts                                                                                                                                                                                                          |
|-------------|-----------------------------------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Segments    | `segments_received`               | Segments handed to `process`.                                                                                                                                                                                   |
|             | `data_segments_sent`              | Committed data segments queued.                                                                                                                                                                                 |
|             | `pure_acks_sent`                  | ACKs without data, from `flush`, the immediate-ACK exceptions, the challenges and the delay timer; probes are counted apart.                                                                                    |
|             | `control_segments_sent`           | SYN, SYN-ACK and FIN transmissions: first sends, resends and copies alike.                                                                                                                                      |
|             | `resets_sent`                     | RSTs sent on abort, release, keepalive failure or a rejected segment, including an unacceptable non-RST ACK in either handshake state.                                                                          |
|             | `challenge_acks_sent`             | Challenge ACKs the limiter let go (RFC 5961): sent at once, or left for the flush when the device refused them. Each is also one of `pure_acks_sent` once it leaves.                                            |
|             | `acks_rate_limited`               | Answers the limiter held back: challenge ACKs, ACKs for a refused segment that occupies no sequence space or carries a SYN, and the SYN-ACK again for the peer's SYN again in `SynReceived`.                    |
|             | `window_updates`                  | Segments that extended the advertised right edge; a restating ACK too, when rounding its field up moved it.                                                                                                     |
|             | `window_retractions`              | Segments that moved the right edge back to RCV.NXT because every packet slot held in-order data.                                                                                                                |
|             | `out_of_order_held`               | Segments held above a gap.                                                                                                                                                                                      |
|             | `out_of_order_released`           | Held out-of-order segments released to make room for a lower sequence.                                                                                                                                          |
|             | `sack_acks_sent`                  | Pure ACKs that carried SACK blocks.                                                                                                                                                                             |
|             | `duplicate_sacks_sent`            | Of them, those whose first block reported data that arrived twice.                                                                                                                                              |
|             | `delayed_acks_sent`               | Of `pure_acks_sent`, the ACKs the delay timer sent.                                                                                                                                                             |
| Resends     | `retransmits`                     | RTO resends accepted by TX, including deferred resends. A first transmission never counts.                                                                                                                      |
|             | `tcp_retries_exhausted`           | Connections that exhausted the TCP retry cap or the unanswered zero-window probe budget.                                                                                                                        |
|             | `tx_stalls_timed_out`             | Connections that reached the TX stall deadline, including during a subsequent ARP wait.                                                                                                                         |
|             | `arp_polls_exhausted`             | Connections that exhausted the ARP poll budget for a queued send.                                                                                                                                               |
|             | `fast_retransmits`                | Resends of entries marked lost, in recovery and in the loss state: one per entry per mark, at its first try, whether it left, waited or was refused. The expiry's own resend of the head is `retransmits`'.     |
|             | `recoveries`                      | Episodes of recovery entered, by RACK on an ACK or at the reordering timer, or by duplicate ACKs, from the loss state too; a timeout's loss state is not one.                                                   |
|             | `retransmits_deferred`            | Resends that found their packet still lent after a reclaim and waited for the next flush: one per deferral, and one per tick while a segment's packet and its copy are both lent.                               |
|             | `retransmits_copied`              | Resends sent as a copy, after `retransmit_defers` deferrals.                                                                                                                                                    |
|             | `tail_probes`                     | Tail loss probes sent (RFC 8985 7.3), each counted when its resend leaves: one the busy rule holds counts at the flush that sends it, and one that never leaves counts nothing.                                 |
|             | `tail_probes_needless`            | Probes found needless: both copies arrived, as a duplicate report of the probe or a plain duplicate ACK showed.                                                                                                 |
|             | `tail_probe_recoveries`           | Losses a probe repaired: the window cut to the target once, nothing resent, no episode. Counts `tail_probes_early` too.                                                                                         |
|             | `tail_probes_early`               | Of them, verdicts a second probe closed as a loss before an ACK said which: how often the departure from RFC 8985 7.3 and 7.4.2 was used.                                                                       |
|             | `zero_window_probes`              | Zero-window probes sent.                                                                                                                                                                                        |
|             | `keepalive_probes_sent`           | Keepalive probes that left, the zero-window probe's segment; one the pool or the device refused is counted neither here nor in `zero_window_probes`.                                                            |
|             | `duplicate_acks`                  | Duplicate ACKs received, by RFC 5681's definition.                                                                                                                                                              |
|             | `rtt_samples`                     | Round-trip samples taken, the handshake's included.                                                                                                                                                             |
| Loss        | `sack_acks_received`              | ACKs received whose SACK option was read: on a connection that uses SACK, from an ACK that passed the bound on old ACKs.                                                                                        |
|             | `duplicate_sacks_received`        | Of them, those whose first block was a believed duplicate report.                                                                                                                                               |
|             | `rack_marked`                     | Segments RACK marked lost.                                                                                                                                                                                      |
|             | `lost_retransmits`                | Of them, resends marked lost again.                                                                                                                                                                             |
|             | `reorder_timeouts`                | Expiries of the reordering timer.                                                                                                                                                                               |
|             | `reordering_seen`                 | ACKs that showed reordering.                                                                                                                                                                                    |
|             | `sack_reneging`                   | Expiries of the retransmission timer that found the head reported received: the peer reneged, and every received mark was cleared.                                                                              |
|             | `undos_duplicate_sack`            | Reductions taken back because every resend of the episode was reported as a duplicate.                                                                                                                          |
|             | `undos_original_ack`              | Reductions taken back because an ACK that moved `acknowledged()` answered an original: its echo is older than the episode's first resend, or nothing of the episode had been resent.                            |
| Connections | `connections_opened`              | Active opens that reached `Established`.                                                                                                                                                                        |
|             | `connections_accepted`            | Passive opens handed to the application by `Accepted`.                                                                                                                                                          |
|             | `connections_closed`              | Normal closes, both FINs acknowledged, of a connection the application owns or one it released.                                                                                                                 |
|             | `connections_reset`               | RSTs received on a connection the application owns; an active open refused for the peer's MSS is not one.                                                                                                       |
|             | `connections_timed_out`           | Owned connections ended by a local TX stall, TCP retries, probes, user timeout or keepalive.                                                                                                                    |
|             | `connections_user_timed_out`      | Of `connections_timed_out`, those the user timeout ended at an expiry of the send timer; keepalive's end under a user timeout is not one.                                                                       |
|             | `connections_keepalive_timed_out` | Of `connections_timed_out`, those keepalive gave up, each with a RST: `keepalive_probes` unanswered, or the user timeout in their place.                                                                        |
|             | `connections_unresolved`          | Owned connections whose next hop never answered ARP within `unresolved_polls` polls; over a learning IP brick only.                                                                                             |
|             | `handshakes_failed`               | Passive opens nobody owned yet that were reset, ended by a SYN at a new number, timed out or, over a learning IP brick, never resolved, freed silently.                                                         |
|             | `handshakes_refused_mss`          | Handshakes refused because the peer's MSS, stated or assumed, was below `min_peer_mss`: a SYN to a listener that took no slot, or an active open whose SYN-ACK drew a RST.                                      |
|             | `syn_payload_discarded`           | SYNs a listener took a slot for that carried payload, neither held nor acknowledged: the peer sends it again. A SYN refused before it takes a slot counts under its refusal alone.                              |
| Life cycle  | `connections_released`            | Connections handed to the stack during close with no unread data. Each ends in `connections_closed` or one of the five `released_*` counters.                                                                   |
|             | `release_resets_unread`           | RSTs `release()` sent, or tried to send, because bytes were unread on a connection whose close was under way (RFC 1122 4.2.2.13, RFC 2525 2.17). Not counted in `connections_released`.                         |
|             | `released_reset_on_data`          | Released connections ended by data that arrived before the peer's FIN, each answered with RFC 793's reset (Linux's `TCPAbortOnData`).                                                                           |
|             | `released_fin_wait2_timeouts`     | Released connections the FIN-WAIT-2 timer ended: the peer's FIN did not come within `max(fin_wait2_timeout, 3.5 RTO)`. Nothing was sent.                                                                        |
|             | `released_final_ack_timeouts`     | Released closes that reached the final ACK deadline. The slot enters `TimeWait` or is freed in `LastAck`. These expiries are counted separately from `connections_closed`.                                      |
|             | `released_timed_out`              | Released connections given up with nothing sent: by `released_retries`, or `data_retries` when smaller, by the user timeout, or by a next hop that never answered ARP. Not in `connections_timed_out`.          |
|             | `released_reset`                  | Released connections ended by the peer's RST. Not counted in `connections_reset`.                                                                                                                               |
|             | `time_waits`                      | Entries into `TimeWait`, including released active and simultaneous closes whose final ACK grace period expired.                                                                                                |
|             | `time_wait_reset`                 | Waits ended by the peer's RST exactly at RCV.NXT.                                                                                                                                                               |
|             | `time_wait_taken`                 | Released waits whose slot a new connection took at a full table, the oldest first.                                                                                                                              |
|             | `time_wait_reopened`              | Waits ended by a SYN that opened a new connection on the same four-tuple (RFC 6191).                                                                                                                            |
| Drops       | `dropped_bad_slice`               | The TCP segment described by the IPv4 datagram extends past the end of the packet.                                                                                                                              |
|             | `dropped_bad_header`              | Unparseable headers and malformed option lists.                                                                                                                                                                 |
|             | `dropped_bad_checksum`            | A `Bad` verdict, or an `Unknown` one that failed the software check.                                                                                                                                            |
|             | `dropped_no_connection`           | No connection, a `Closed` one's four-tuple included, and no listener; answered with RST unless it was one or its source has no next hop.                                                                        |
|             | `dropped_unexpected`              | Valid segments the state does not admit: a stray answer in `SynSent`, a bad ACK in `SynReceived`, an ACK of unsent data, no ACK flag, data after the peer's FIN or past one remembered.                         |
|             | `dropped_duplicate`               | Data entirely before `rcv_nxt`, or above a gap where held data covers every byte.                                                                                                                               |
|             | `dropped_out_of_order`            | Data above a gap with no room for it: at the cap or with the pool empty, and above every segment held out of order.                                                                                             |
|             | `dropped_out_of_window`           | Segments outside the window, and data at `rcv_nxt` at a zero window, whose ACK was read first.                                                                                                                  |
|             | `dropped_no_slot`                 | Data for a connection already holding `receive_segments` packets.                                                                                                                                               |
|             | `dropped_no_node`                 | In-order data when both the reserve and shared pool are exhausted and no held packet can give way. Also SYNs to a listener when the SYN-ACK has no send node.                                                   |
|             | `dropped_table_full`              | SYNs to a listener with no free connection slot.                                                                                                                                                                |
|             | `dropped_no_route`                | SYNs to a listener whose source has no next hop: off the subnet with no gateway, or, over a static IP brick, outside its table. No slot is taken and nothing is sent.                                           |
|             | `dropped_paws`                    | Segments whose timestamp is older than `TS.Recent`, never kept: answered at once, through the limiter when empty or a SYN; a SYN past `SynReceived` counts as challenged instead.                               |
|             | `dropped_reset_challenged`        | RSTs inside the window at none of the positions that reset (RFC 5961 3.2); each challenged.                                                                                                                     |
|             | `dropped_syn_challenged`          | SYNs on a connection past `SynReceived` (RFC 5961 4.2), wherever their sequence number lay and whether or not they passed PAWS; each challenged.                                                                |
|             | `dropped_old_ack`                 | Segments whose ACK was below `snd_una - min(max_wnd, bytes_acked)` (RFC 5961 5.2), dropped whole, payload and FIN included, and challenged.                                                                     |
|             | `dropped_time_wait`               | Segments for a connection in `TimeWait`, each handled by the wait's own rules, answered, restarting or ending it, or ignored, and none taken; a SYN that opened a new connection is not one.                    |
| Send        | `send_refused`                    | Segments IP, the queue or a pool refused, a FIN that found no queue node included; the numbers stay as they were.                                                                                               |
|             | `send_unresolved`                 | Segments that waited for ARP, a rebuild of the frame template that found no next hop included; over a learning IP brick only.                                                                                   |
|             | `commits_refused`                 | Commits after the connection left `Established` and `CloseWait`, or whose count the windows no longer cover; the prepared packet is dropped.                                                                    |
|             | `allocation_failures`             | `prepare` calls the packet pool could not serve and commits that found no queue node, both with a retry hint, and copies the packet pool could not serve.                                                       |

The runtime's `TcpStack` over a learning IP brick adds two counters of its own, `forwards_dropped()` and
`forwards_rejected()`, for ARP forwards between shards (see the [runtime page](runtime.md)); over a static one it has
neither.

## Configuration

`TcpConfig` is validated by the `Stack` constructor, which throws `std::invalid_argument` for a config it
cannot run, and for an IP brick that can resolve no neighbour. Every shard gets the same config.

| Field                               | Default      | Meaning                                                                                                                                                              | Rejected when                                                                                                         |
|-------------------------------------|--------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------|-----------------------------------------------------------------------------------------------------------------------|
| `connections`                       | 1024         | Connection slots per shard; the flow table has at least twice as many buckets.                                                                                       | zero, or more than 2^30                                                                                               |
| `listeners`                         | 8            | Listening ports per shard.                                                                                                                                           | zero                                                                                                                  |
| `receive_segments`                  | 512          | Packets one connection may hold, in order and out of order together; half of what they hold at `payload_mss()` is the default window.                                        | zero, or above `receive_reserved + receive_pool`                                                                      |
| `receive_window`                    | 0            | The byte window when set, capped at what the slots hold; zero is half of what they hold.                                                                             | above 65535 shifted by 14                                                                                             |
| `receive_pool`                      | 2048         | Shared nodes for in-order overflow and packets held above gaps.                                                                                                      | zero, or `receive_pool + connections * receive_reserved` above 2^32 - 2                                               |
| `receive_reserved`                  | 1            | Nodes per connection slot for in-order data, used first. Zero shares all receive nodes.                                                                              | above `receive_segments`                                                                                              |
| `send_segments`                     | 32           | Data segments one connection may keep in its retransmission queue: the send cap. The FIN's entry, set aside at Established, is beyond it.                            | zero                                                                                                                  |
| `send_pool`                         | 2048         | Retransmission-queue nodes shared by every connection of the shard; each synchronized connection has one set aside for its FIN.                                      | at most `connections`                                                                                                 |
| `ephemeral_first`, `ephemeral_last` | 32768, 60999 | `connect`'s local ports, inclusive.                                                                                                                                  | empty, or containing port 0                                                                                           |
| `rto_initial`                       | 1 s          | The RTO before the first round-trip sample, Linux's `TCP_TIMEOUT_INIT`; the SYN and SYN-ACK back off from it.                                                        | not positive, outside `rto_min..rto_max`, or too large to double `retries` times within a quarter of `core::Duration` |
| `rto_min`                           | 200 ms       | The floor of the RTO's deviation term, so the RTO is at least `srtt + rto_min`; Linux's `TCP_RTO_MIN`.                                                               | not positive, or below the wheel's resolution                                                                         |
| `rto_max`                           | 120 s        | The RTO's ceiling, where the backoff stops; Linux's `TCP_RTO_MAX`.                                                                                                   | above a quarter of `core::Duration`'s range                                                                           |
| `retries`                           | 5            | Timer-driven resends of the SYN or SYN-ACK before `TimedOut`.                                                                                                        | zero, or 63 and more                                                                                                  |
| `data_retries`                      | 15           | Timer-driven resends of data and the FIN, and unanswered zero-window probes and resends into a closed window, before `TimedOut`; Linux's `tcp_retries2`.             | zero, or 63 and more                                                                                                  |
| `released_retries`                  | 8            | Submitted RTO resends and zero-window probe expiries after release. The smaller of this and `data_retries` applies.                                                  | zero                                                                                                                  |
| `fin_wait2_timeout`                 | 60 s         | The least a released connection waits in `FinWait2` for the peer's FIN; the wait is the larger of it and 3.5 RTOs. Linux's `tcp_fin_timeout`.                        | not positive, below the wheel's resolution, or above a quarter of `core::Duration`'s range                            |
| `time_wait`                         | 60 s         | How long a connection stays in `TimeWait` after a close this side began, from its entry or last restart; Linux's `TCP_TIMEWAIT_LEN`. Nothing turns it off.           | not positive, below the wheel's resolution, or above a quarter of `core::Duration`'s range                            |
| `keepalive_idle`                    | 0 (off)      | The silence, since the last ACK not below SND.UNA or in-order data held, before the first keepalive probe; zero is off.                                              | negative, positive and below the wheel's resolution, or above a quarter of `core::Duration`'s range                   |
| `keepalive_interval`                | 75 s         | Between keepalive probes; Linux's `TCP_KEEPALIVE_INTVL`. Checked with keepalive off too.                                                                             | not positive, below the wheel's resolution, or above a quarter of `core::Duration`'s range                            |
| `keepalive_probes`                  | 9            | Unanswered probes before keepalive ends the connection with a RST and `TimedOut`; with `user_timeout` set, the timeout decides instead.                              | zero                                                                                                                  |
| `user_timeout`                      | 0 (off)      | RFC 5482's bound: a synchronized connection whose oldest unacknowledged segment was first sent, or whose first unanswered probe went, this long ago ends `TimedOut`. | negative, or above a quarter of `core::Duration`'s range                                                              |
| `timestamps`                        | true         | Offer and use RFC 7323 timestamps.                                                                                                                                   | never                                                                                                                 |
| `sack`                              | true         | Offer and use SACK-permitted: report what is held and what arrived twice, read the peer's blocks for RACK and the tail probe; off, duplicate ACKs and the timer.     | never                                                                                                                 |
| `window_scaling`                    | true         | Offer and use RFC 7323 window scaling.                                                                                                                               | never                                                                                                                 |
| `delayed_ack`                       | 0 (off)      | How long an ACK for in-order data may wait, at most 500 ms; zero sends it at the flush of the same tick.                                                             | negative, above 500 ms, or set below the wheel's resolution                                                           |
| `tail_probe_ack_delay`              | 40 ms        | What a tail probe waits beyond two round trips when exactly one segment is in flight, for the peer's delayed ACK; Linux's 200 ms, below.                             | negative, or above 500 ms                                                                                             |
| `retransmit_defers`                 | 1            | Deferred resends of one segment before the copy; zero copies at once.                                                                                                | never                                                                                                                 |
| `unresolved_retry`                  | 10 ms        | Interval between ARP polls for a queued control segment or RTO resend on a learning brick.                                                                           | not positive or above a quarter of `core::Duration`                                                                   |
| `unresolved_polls`                  | 300          | Unsuccessful ARP polls per pending send before `NeighbourUnresolved`. The default allows 3 s of uninterrupted polling.                                                        | zero                                                                                                                  |
| `tx_retry`                          | 1 ms         | Retry interval for local TX refusal, allocation failure or a packet still on loan.                                                                                   | not positive or above a quarter of `core::Duration`                                                                   |
| `tx_timeout`                        | 1 s          | Maximum wait from a queued send's first local TX stall. Also the grace period for a released connection that only owes its final ACK.                                | not positive or above a quarter of `core::Duration`                                                                   |
| `challenge_ack_interval`            | 500 ms       | The least time between two answers through the limiter, per connection; zero sends every one. Linux's `tcp_invalid_ratelimit`.                                       | negative                                                                                                              |
| `min_peer_mss`                      | 48           | The least MSS a peer may have, its option's value or 536 without one: below it a handshake is refused, passive or active.                                            | below 48, or above the stack's MSS                                                                                    |

The constructor also refuses an MTU that leaves no room for a TCP header. The bounds on `rto_initial`, `rto_max`,
`user_timeout` and the life cycle's four durations keep every deadline within a quarter of `core::Duration`'s range but
one: the FIN-WAIT-2 wait, `max(fin_wait2_timeout, 3.5 RTO)`, can reach 3.5 times `rto_max`, seven eighths of the range,
computed so that it does not overflow and armed from a stamp of `core::Clock` far below the eighth left. So no
arithmetic on the timer path can overflow, and `rto_min` below the wheel's resolution would ask for a timer finer than
the wheel fires; `delayed_ack`, `fin_wait2_timeout`, `time_wait`, `keepalive_idle` and `keepalive_interval` have the
same floor. `released_retries` is not held against `data_retries`, since the smaller applies, so a configuration
that lowers `data_retries` alone stays valid.

Size the device's packet pool for the receive descriptors, up to `receive_pool + connections * receive_reserved`
held packets, `send_pool` kept packets and the copies out beside them, the transmit ring, what the card holds
and the open preparations. TCP allocates its node storage separately at construction. With the defaults a
connection offers 370688 bytes over 512 slots, half of 512 segments of 1448 bytes, to a peer that scales
its window and sends timestamps (373760 without
timestamps, 65535 to a peer that does not scale). A window the configuration derives beyond what the largest shift,
14, can state is capped there.

`tail_probe_ack_delay` departs from Linux by default. RFC 8985 lets a sender wait longer before it probes a lone
segment, for the peer's delayed ACK, and leaves the amount open; Linux, Onload and VPP add their minimum RTO, 200 ms, so
a lone segment's probe fires at the moment the RTO would have, which saves the backoff and the window but not the time.
An order is usually a lone segment, so Aloe adds 40 ms, Linux's shortest delayed ACK, as FreeBSD's RACK stack does: a
lost lone order goes again two round trips and 40 ms after it left. The smoothed round trip is measured from the peer's
own ACKs, so a peer that always delays is already allowed for. A peer that delays its ACK longer draws a needless probe,
one duplicate segment, which its TCP drops by sequence number and reports, and which `tail_probes_needless` counts; its
application never sees the order twice. A deployment whose peer answers every segment at once sets zero. One whose peer
acknowledges only with its next message, as the tick-to-trade benchmark's venue does, sets up to 500 ms: that does not
turn the probe off, it puts a lone segment's probe at the RTO's moment, as Linux's 200 ms does, where it still saves the
backoff.

## Design notes

**One class per concern.** `tcp::Stack` is the brick's façade. It maps connection state to public handles and
delegates the work to five procedure classes in `tcp::detail`, each in its own
header in a `detail/` folder, over one `detail::ControlBlock` per connection, RFC 9293's transmission control block as a
struct with one part per concern, and one `detail::StackContext` per shard, what every part reads: the IP brick, the
config, the held-segment pool, the counters and the stamp. The `Receiver` is what a datagram does to a connection: the
checksum and lookup, the handshake, the first checks of a synchronized connection in Linux's order with their challenge
ACKs and the limiter's decision, the hold of a segment above a gap and the join when the gap fills, what gives way at
the packet cap, and `consume`. The `Receiver` owns no state.

The `AckProcessor` accounts for delivery, applies the peer's
window and tells the `Receiver` what moved. It delegates loss handling to `AckRecovery` for the
duration of one ACK. The connection's `LossRecovery` retains the episode and congestion state.
The `ErrorProcessor` routes ICMP reports, checks the quoted segment
against the `Transmitter`'s record of successful sends and passes a match to the `Lifecycle`.
The `Lifecycle` owns the connection table, the ISN generator, the event
list and the list of released connections in `TimeWait`: slots in and out, every change of a connection's state from
the open to `Closed`, through `TimeWait` after a close this side began, `shutdown_write`, `abort` and `release`, the connection
`release` hands to the stack and every way it ends, and each connection's third timer, armed for keepalive, the
FIN-WAIT-2 timer, the final ACK grace period or TIME_WAIT. Only the `Lifecycle` writes the state. The `Receiver`
reports a handshake answer, the peer's FIN or RST, an ACK of our FIN or data for a released connection. The
`Transmitter` reports when a send budget runs out. It owns the segment writer, the send pool and
the ACK, retry and deferred lists: every segment that leaves, the retransmission queue's entries, the resend of any
entry with the busy rule and the copy and the resend pass over those marked lost, what is in flight and the window it
is held to, the pure ACKs with the SACK option, probes,
keepalive's among them, and resets, the scaled window every segment states and the edge it records, `writable_bytes`,
`prepare`, `commit`, and the send timer and the delayed ACK's, the choice and arming of the send timer's kind and what
each expiry marks and sends, the tail probe among them, and the cap a released connection's expiries are held to; an
expiry that gives the connection up is returned as a verdict for the `Lifecycle` to carry out.

The `Receiver` calls the `AckProcessor`, `Lifecycle` and `Transmitter`. The `AckProcessor`,
its `AckRecovery` helper and the `Lifecycle` can each call the `Transmitter`. Calls run in
one direction. An immediate ACK, a resend or a SYN-ACK goes out directly.
An ordinary ACK may wait for `flush` or its delay, a retry hint for the next `process`, and a resend
of a lent packet for the next `flush`.

One shard thread handles both receive and transmit for a connection and owns its control block.
Each shard has a `ConnectionTable`, `SegmentWriter`, `IsnGenerator` and one `NodePool` each for
held packets and retransmission-queue entries. Each connection has its own `ReceiveQueue`, `ReceiveWindow`, `ReassemblyQueue`, `AckPolicy`, `SendSequence`,
`RetransmissionQueue`, `LossRecovery` (over the policy's state, holding `RateReduction`), `RttEstimator`, `Rack`,
`TailProbe`, `ZeroWindowProbe`, `Keepalive`, `Timestamps`, `WindowUse`, `SackBlocks` and `AnswerLimiter`, and three
wheel timers, one for the sends, one for the delayed ACK and one for the life cycle, armed for one use at a time:
keepalive, FIN-WAIT-2, the final ACK grace period or TIME_WAIT. On the receive side, `ReceiveQueue`
keeps RCV.NXT, the in-order chain, the unread count and whether the peer's FIN is in; `ReassemblyQueue` the chain above
a gap and the number of a FIN that arrived above it; `SackBlocks` whether SACK is in use, the four blocks in the order
they are reported and the pending duplicate; `ReceiveWindow` the budget, our scale and the edge already offered; and
`AckPolicy` when the ACK of data goes, in order and above a gap: at once, at the `flush` or after the delay, with the
count of answers above a gap; and `AnswerLimiter` the stamp of the last answer that went through the limiter.
`Keepalive` keeps the stamp of the last ACK not below SND.UNA or in-order data held, that of the last probe and the
count of probes unanswered. On the send side, `SendSequence` keeps SND.UNA, SND.NXT, the committed sequence, the
peer's window with its scale, the largest window it offered, and the sum of SND.UNA's advances since `Established`,
which the bound on an old ACK reads; `RetransmissionQueue` the entries and the scoreboard on them, the two marks,
reported and lost, with their totals
and what the ACKs delivered; `LossRecovery` the recovery state, open, recovery or loss, `recover`, the duplicate count
for a peer without SACK, the policy's state and the undo's record; `RateReduction` the rate reduction's counts, what the
ACKs of an episode delivered and what it sent, the flight on entry and the window in recovery; `Rack` RACK's segment and
round trip, the minimum round trip, whether reordering was seen and the reordering window's multiplier and its
persistence; `TailProbe` whether a probe is in flight, its range, whether its verdict is open and whether a
round-trip sample was taken since; and `WindowUse` whether the window limited a send of the round and the most in flight
in it. The parts an in-order segment and an in-order ACK touch sit together at the front of the block, `Keepalive`
beside the timestamps, which the same step writes, the window's use, the blocks, the limiter's stamp and the delayed
ACK's timer behind them, and the third timer and the link of the list of waits at the cold end. The folders:
`connection/` the handle and its read view, with the control block and the connection's parts in `connection/detail/`;
`stack/` the façade and the forward header, with the five procedure classes, the context, the connection table, the ISN
generator and the segment writer in `stack/detail/`; `pool/detail/` the node pools; `config/` the configuration and
counters; `congestion/` the policies; `table/` the flow table. A header whose names are all in `tcp::detail` sits in the
`detail/` folder of the folder it belongs to and is included as `<detail/name.hpp>`.

**Zero-copy both ways.** A received segment's packet is held as it arrived and `unread()` points into it; `consume`
advances through it and returns each packet to the pool once it is empty. A segment above a gap is held the same way, on
a second chain, and joins the first by a change of links when the gap fills; an overlap is trimmed by moving an offset
and a length. A sent segment is written by the application into a fresh packet from IP; `commit` writes the frame's
headers into its headroom, keeps the packet in the connection's retransmission queue and lends it to the device, and a
resend sends the same packet again. The data path holds no stream buffer and no copy the application did not write
itself; the one copy the brick makes is the busy rule's fallback, below, and it is counted.

**The queue fills each send node in place.** The pool gives the queue a blank slot before the
transmitter moves the packet. If the shared pool is full, the caller still has the packet. The FIN
uses its reserved slot. Releasing a node destroys both packet handles and constructs a blank node in
the same storage before returning it to the free list. A device loan can outlive the node. No copy
range, scoreboard mark, delivery sample or ICMP submission record survives reuse.

The [ACK equivalence test](scenario.md#checking-ack-shortcuts) compares the ordinary dispatcher
and single-entry retirement against the general procedures after each scenario step. A new
ACK side effect must agree on both paths or exclude that case from the shortcuts.

**ACK processing order.** The handshake uses cumulative accounting alone. On synchronized
connections, data repeating SND.UNA and the same window can take the short path described
below. Other ACKs go through `AckProcessor::process_ack`. Its general and drained instantiations
share the order below. The compiler removes work that the ordinary full-flight guard rules out.

1. Snapshot writable credit, recovery state, reported bytes and the highest reported sequence
   before applying SACK. Read the blocks, distinguish a probe's duplicate report from one
   for recovery, and classify a repeat against the old window.
2. Retire the cumulative prefix. The presence of `Progress::info` means SND.UNA moved.
   A repeat without payload, SYN or FIN counts as a duplicate when data is in flight.
3. Update RACK using the reordering history from before this ACK. Only then record any
   reordering that this ACK revealed and settle an open tail probe verdict.
4. Apply a current ACK's window so retransmissions respect the new limit. An older ACK
   may still report data through SACK. It cannot update the window or answer a zero-window probe.
5. On an ordinary drain, deliver the sample to the congestion policy directly. Otherwise
   `AckRecovery::on_ack` handles reneging, undo, episode exit, detection, PRR and resends.
   An undo that must wait for another resend still steps PRR and restarts the RTO.
   Detection after an episode exit uses the reopened state and can start another episode.
6. Reconcile zero-window probing and a waiting FIN before setting the final send timer.
   `AckRecovery` returns a `TimerRequest` for this step. `Preserve` leaves the timer as it stands,
   including a short RTO for reneging. `Reschedule` chooses a tail probe or the recorded RTO
   when appropriate. `Reorder` carries RACK's positive wait. A pending local retry takes
   precedence over either scheduling request. The ordinary full drain skips this step.
   Report credit growth only after those changes.

**Queue retirement.** `RetransmissionQueue::can_retire_single` recognizes an exact ACK of
a single unmarked original data segment. Other ACKs use `acknowledge_range` to reconcile
copies and account for any marks. Both paths call `record_ack` once, using the advance of
SND.UNA less control bytes and payload already covered by SACK. For a 100-byte entry,
an ACK of the first 40 bytes adds 40 to the delivery total and frees nothing. The next
ACK can free all 100 bytes while adding only the remaining 60.

Both paths call `Freed::including` before releasing a whole entry. The oldest entry supplies
its last transmission time for RTT sampling. If any entry was retransmitted, the estimator
must rely on an eligible timestamp echo instead. The last entry in sequence order supplies
the transmission time and delivery metadata for congestion control, even if SACK already
reported it. A partial prefix can advance SND.UNA without retiring a whole entry.

The compiler can inline the single-entry checks and delivery sample construction into their
callers. The branch hints favor one outstanding order with in-order replies. They have no role
in deciding which ACKs are accepted. One advancing ACK still produces one congestion-control
sample. The per-entry observer runs for each newly acknowledged entry that a SACK block had
not reported. A cumulative ACK can call it several times, so the queue borrows it as an lvalue.

**Every segment that occupies sequence space is kept.** SYN, SYN-ACK, data and FIN each take an entry in the
connection's retransmission queue, a FIFO on nodes of the shard's `send_pool`: the packet with the whole frame
as it last left, the first sequence number and the length, the flags, the stamps of the first and the last
transmission, the transmission count, the scoreboard's two marks, reported received and lost, with where the resend
a lost mark owes stands, and the delivered count and the application-limited mark a rate estimator reads later. The
life of a data segment:

```
prepare(n)          a fresh packet; the application writes the payload into it
commit(n)           the headers go in front of the payload; the packet joins the queue; IP lends it to the
                    device; the send timer is armed: the tail probe from now when one may be scheduled
                    (SACK in use, recovery open, nothing reported), else the RTO if the queue was empty
device done         lent() turns false at the device's pace; the stack never waits for it
a block covers it   marked reported; the entry keeps its packet and its place in the queue
ACK covers it       the entry is freed; the packet goes back to the pool, now or when the device returns it
ACK covers a front  acknowledged() moves; the entry stays whole, trimmed only if it is resent
marked lost         by RACK, by the third duplicate ACK or a partial ACK without SACK, or by the RTO's expiry;
                    resent from its packet once the device has let go (below), lowest sequence first
the tail is silent  the last segment sent goes again as the tail probe, ahead of the RTO
retries run out     TimedOut; or earlier, at the user timeout's deadline
release / abort     every entry is dropped; a lent packet is freed when the device returns it. A release
                    after shutdown_write() with nothing unread keeps them, and the stack resends them (below)
```

On an established connection, `AckProcessor::on_ack` takes two shortcuts after the receiver's sequence
and ACK checks. Data repeating SND.UNA with the same window cannot change send credit. It still updates
the window ordering stamps so that an older advertisement cannot supersede it. A bare ACK at SND.UNA
still goes through duplicate classification. An ACK advancing to SND.NXT drains the flight. It supplies
the usual delivery and RTT samples, records reordering, updates RACK and congestion control and reports
credit changes. With no reported entries, the previous SND.UNA is the highest sequence acknowledged
so far. An entry that a previous ACK covered only in part can still start below that boundary.
After retirement, `Rack::on_flight_acked` ends any reordering round because its end was an earlier
or equal SND.NXT. The queue is empty, so it clears the pending detection flag directly. The latest
segment, RTT history and reordering window persist into the next flight.

Only this ordinary full-flight path selects `LossRecovery::on_ack<FlightStatus::Drained>`.
The sender is in Open with no undo pending. SND.NXT covers every outstanding recovery point,
so the guard can slide to ACK minus two immediately. Debug assertions check these assumptions.
All other calls default to `FlightStatus::General`, which checks the state and preserves the
guard when an early undo left it ahead of the ACK. Both paths clear the duplicate count and
deliver the same congestion-control sample exactly once. The RTT helper is inlined and still
applies the usual sampling and timer rules.

For both shortcuts, `AckProcessor` checks that the connection is established, the incoming window
is nonzero and the ACK carries no SACK blocks. `ControlBlock::has_ack_blockers()` reads the previous
send window, recovery and undo state, tail probe, RACK, scoreboard, queued FIN and send timer
directly at ACK entry. A timer expiry or a deferred send can change these between packets.
Reading them here keeps the decision current without a cached flag to refresh.

The queue can also retire a single fully covered original data segment directly
when it has no copy or outstanding marks. This still runs the delivery callback and returns the packet
through the normal pool.

A cumulative ACK frees every entry it covers from the head and stops at the first it does not, as Linux's
`tcp_clean_rtx_queue` does; an entry covered in part is trimmed when it is resent, as `__tcp_retransmit_skb`
trims, so the common case, a partial ACK followed by the full one, never touches the packet. An entry a SACK block
reported stays, with its packet, until a cumulative ACK frees it: a receiver may discard what it reported (RFC 2018),
and Aloe's own does when it needs room for a lower sequence, so the packet may be needed again; and nothing is ever
unlinked from the middle of the queue.

`delivered()` counts payload as a SACK block marks a whole entry or a cumulative ACK advances over unmarked
bytes, even part of an entry. While a SACK mark stands, neither a repeated report nor a cumulative ACK
adds those bytes again. SYN and FIN add nothing. Reneging can make the same bytes count again.

The MSS is fixed at the handshake, so no kept segment is ever larger than what may be sent.
A reported MTU reduction ends the session. Pure ACKs, window updates
and zero-window probes occupy no sequence space: they leave in fresh packets through the same path and are
forgotten. A commit the queue or the device refuses takes no entry: the bytes are not accepted and a retry hint
follows. A connection keeps at most `send_segments` data entries, the send cap: `writable_bytes()` is zero while it is
at the cap, and the ACK that frees an entry raises `Writable`. The FIN is the stack's own and may take one entry
beyond the cap. After a terminal event, `Closed`, `Reset`, `TimedOut`, `NeighbourUnresolved` or `Unreachable`, nothing is resent: the
queue is dropped at once, each packet back now or when the device returns it, exactly once either way.

**One frame template per connection.** The connection keeps the link and network headers `Ipv4::prebuild` built
at its first send, the brick's `Prebuilt`: the Ethernet header with the next hop's MAC, the IPv4 header with the
per-datagram fields zero, and, over a learning IP brick, the stamp they stop being valid at and the learned table's
generation when they were built; over a static brick nothing more, since its template never goes stale. A send, first or
repeated, copies them in front of the segment, writes the TCP header and its options, and hands the frame to
`Ipv4::send_frame`, which writes the total length, a fresh identification and the checksums or requests their
offload, lends the packet and transmits the loan; the packet stays the connection's. There is one send function
for every segment of a connection, the handshake's included, so a resend does to the headers exactly what the
first send did, and a checksum a device completed inside a lent buffer is computed again, never trusted. The TCP
header is written whole each time rather than patched, which costs the same and keeps one path. Before every send
the connection asks the IP brick whether its headers are stale (`Ipv4::stale`) and never compares their fields itself.
Over a static brick the answer is a constant no, and the headers are built once. Over a learning brick they are
rebuilt when the stamp reaches their validity, the ARP entry's confirmation plus `LearnedNeighboursConfig::reachable`
or, while the entry is stale, one `request_interval` from the rebuild, or when the learned table's generation moved:
one compare each per send. The rebuild runs the lookup `Ipv4::send` runs, so a refresh request goes when one is due,
and a rebuild that finds the next hop unresolved fails the send, counted as `send_unresolved`. Only RSTs leave through
the plain `Ipv4::send`: the reply to a segment with no connection has no template, and `abort`'s RST is not kept.

**A resend waits for its packet, then copies.** A lent packet is read, never written. A resend of any entry, the
head at the RTO's expiry, an entry marked lost, or the segment a tail probe sends again, takes the first step that
applies. Back from the device: when `acknowledged()` passed the entry's first byte, which only the head can need, the
acknowledged front is trimmed, by moving the headers forward over it, and the entry goes out as above. Still lent: the
device is asked to reclaim (`ShardQueue::reclaim()`), and when that frees nothing the busy rule applies, as Linux skips
a resend whose previous copy is still in a host queue (`skb_still_in_host_queue`): nothing goes now, the connection
waits on a deferred list while any of its entries waits, `retransmits_deferred` counts one, and the next `flush` tries
again. After `retransmit_defers` deferrals, one by default, the stack copies the unacknowledged part of the segment,
read from the lent packet, into a fresh packet, sends the copy as a second lent packet and counts
`retransmits_copied`. The entry then holds two packets until one is back, keeps whichever is back first and drops the
other. With the default a driver without reclaim costs a resend one tick; a deployment that would rather copy at once
sets the bound to zero. An RTO resend backs off only once TX accepts it. None of the drivers CI runs on holds a
transmitted mbuf once its frame has gone (see the [device layer](device.md)), so on CI the deferral and the copy are
reached only on a fabric port with `Held` loans, in unit tests.

The ordinary resend pass leaves a marked segment pending until the peer's advertised window covers its end.
The RTO can still send the head as a zero-window probe. An ACK that keeps the window closed releases no
ordinary resends. A later update can let them go immediately.

The resend pass, Linux's `tcp_xmit_retransmit_queue`, sends the entries marked lost, lowest sequence first, each through
that resend, and stops when the congestion window allows no more (RFC 8985 9.3 holds a resend to the window as it holds
new data), or at the first that cannot leave; with nothing marked it returns without a walk. It runs on every ACK but
one that shows reneging and a partial ACK the undo holds back, at the `flush` for a connection whose resend waits, and
at the reordering timer. A resend that leaves clears the entry's lost mark, so the entry counts as in flight again,
counts against the rate reduction in recovery, and counts among the episode's resends for the undo; a tail probe's
resend clears and counts none of these. When the entry that left is the head, the RTO is armed from now, as Linux
re-arms it on resending the head, so that the timer an earlier send armed does not fire before the resend's ACK can
return; a pending reordering timer stays, and only the RTO's moment moves.

**Resends go before new data.** While any entry is marked lost and not yet resent, `writable_bytes()` is zero. Such an entry
is not in flight, so its share of the window would otherwise be offered to new data, which would then hold the window
against the resend, at the flush when its packet comes back or at the next ACK; Linux too runs its resends before it
sends new data. A sender that writes right after a loss is found therefore sees nothing accepted until the marked
entries have left. When the last of them leaves outside an ACK, at the flush or at a timer, `Writable` is raised at the
next `process`, as for a refused commit's hint; when it leaves on an ACK, that ACK raises it.

**One send timer per connection.** `detail::SendTimer` owns the intrusive wheel node,
the kind currently armed and the recorded retransmission deadline. The transmitter
selects the job and handles its expiry. The six jobs are retransmission, RACK reordering,
a tail probe, a zero-window probe, a local TX retry and an ARP poll. The delayed ACK
and the lifecycle keep their own wheel nodes.

An ACK can move the RTO while a reordering timer remains armed. `record_rto` changes
only the saved deadline. `arm_rto` uses that deadline, and `rto_armed` checks both kind
and deadline. Arming a tail probe or a reordering timer caps its deadline at the saved
RTO and keeps the requested kind even on a tie. A zero-window probe follows its own
schedule. The wheel unlinks an expired node before calling back. `take_expiry` consumes
the kind before the transmitter can arm that node again.

Local retry state belongs to the pending head. Firing a retry keeps its original
TX deadline and ARP poll count. Successfully submitting the head, retiring it by ACK
or withdrawing the resend ends the wait. Reusing a connection slot resets the saved
RTO after cancellation and retains the wheel callback.

**The retransmission timer.** RFC 6298's estimator with Linux's floor. Before the first sample the RTO is
`rto_initial`, one second. The first sample sets `srtt = R` and `rttvar = R / 2`, each later one
`rttvar = 3/4 rttvar + 1/4 |srtt - R|` then `srtt = 7/8 srtt + 1/8 R`, and `RTO = srtt + max(4 rttvar, rto_min)`,
capped at `rto_max`: Linux's floor in place of the RFC's one second, without the per-round-trip maximum of the
deviation Linux also keeps, so after a sample Aloe's RTO can differ slightly from Linux's. The first sample comes
from the handshake. Karn's rule is applied as Linux's `tcp_clean_rtx_queue` applies it: an ACK gives a sample
from the oldest entry it freed, measured from that entry's last transmission, only when no entry it freed was
sent more than once; otherwise, on a connection with timestamps, the sample comes from the echo the ACK carries,
which names the transmission it answers (`tcp_ack_update_rtt`); an echo of the tick the ACK arrives in counts one
tick, 1 ms, as Linux's `tcp_rtt_tsopt_us` counts it. A valid sample ends any backoff.

The connection has one wheel timer for its sends, beside the delayed ACK's, and a kind that says what it does when it
fires. RFC 8985 (8) expects exactly that: the reordering timer, the tail probe, the RTO and the zero-window probe are
never needed at once, "one timer with an additional state variable", and Linux keeps one pending kind for the same
four. Aloe uses that same timer for two local waits. Only one of the six kinds is armed at a time.

| Kind              | Armed when                                                                                                                                                                            | Deadline                                                                                                                                                     | When it fires                                                                                                                  |
|-------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------------------------------|
| Tail probe        | Data was sent, or an ACK moved `acknowledged()` and left data out, on a connection that uses SACK, open, with nothing reported received; not while a reordering timer waits           | Two smoothed round trips from now, `rto_initial` before a sample, plus `tail_probe_ack_delay` for exactly one segment in flight; never past the RTO's moment | The last segment sent goes again, when no probe is in flight and a sample was taken since the last; then the RTO from now      |
| Reordering        | RACK left entries waiting whose time has not passed, in any state                                                                                                                     | The longest wait left, never past the RTO's moment                                                                                                           | Detection again; what it marks begins recovery or goes on under the open one, and is resent; then the RTO at the moment it had |
| RTO               | Something is in flight and neither kind above applies: in the handshake, without SACK, after a probe, in recovery or the loss state while RACK has nothing waiting; short on reneging | The current RTO, bounded by the user timeout                                                                                                                 | Mark loss once and try the head. A submitted retry doubles the RTO and restarts it from submission.                            |
| Zero-window probe | The peer's window is zero with nothing in flight                                                                                                                                      | One RTO, then doubling up to `rto_max`                                                                                                                       | A probe at `acknowledged() - 1`                                                                                                |
| ARP poll          | A queued first send or an RTO resend needs a next hop on a learning brick.                                                                                                            | After `unresolved_retry`, bounded by active TX and user deadlines.                                                                                           | Retry the head. After `unresolved_polls` unsuccessful polls, end as `NeighbourUnresolved`.                                              |
| TX retry          | A queued first send or an RTO resend needs a packet, its loan back or room in the TX ring.                                                                                            | After `tx_retry`, bounded by the TX and user deadlines.                                                                                                      | Retry the same head or end as `TimedOut` at the deadline.                                                                      |

The connection keeps the moment its RTO would fire, set wherever the RTO is armed from now: a send into an empty queue,
an ACK that moves `acknowledged()` while anything is still in flight, a resend of the head, a tail probe. The tail probe
and the reordering timer never pass that moment, and when either gives way, to an ACK or after its expiry, the RTO takes
the moment it had, not a fresh one; a probe due exactly then is still a probe. A data segment sent while others are
unacknowledged schedules the probe again from now, so a second order sent while the first is out costs an arm of the
wheel of its own; a lone order arms once and its ACK cancels once. An RTO expiry starts one loss response.
When TX accepts the resend, it spends one retry and doubles the RTO up to `rto_max`. An ACK that advances
`acknowledged()` clears the retry count. An expiry of the tail probe or of the reordering timer is no retry: neither moves the retry
count or the backoff, and neither counts against `data_retries`. The SYN and SYN-ACK are on the same timer and keep
phase 1's schedule, which was an initial RTO of one second doubling: with the defaults they go again 1, 3, 7, 15 and 31
seconds after the first send and the connection times out at 63. Data and the FIN back off from the measured RTO, from
200 ms after a handshake on a short path. Two of the RFCs' rules for a lost SYN or SYN-ACK are departed from, where
Linux keeps both in its own form. The connection starts with the full initial window, where RFC 5681 §3.1 asks for one
segment after a lost SYN or SYN-ACK; Linux cuts it to one after more than one handshake retransmission
(`tcp_init_transfer`). And when the handshake gave no round-trip sample, which after a resend only a connection without
timestamps lacks, the RTO stays where the handshake's backoff left it, where RFC 6298 §5.7 asks for 3 seconds, as
Linux's `TCP_TIMEOUT_FALLBACK` in `tcp_init_metrics` gives.

**Recovery is bounded.** `retries` caps the timer-driven resends of the SYN and SYN-ACK, `data_retries` those of
data and the FIN at an open window, 15 by default as Linux's `tcp_retries2`, and the expiries at a closed window that
go unanswered, as the note on zero-window probes says. Running out ends an owned connection with `TimedOut`, and
frees in silence a passive open nobody owns yet and a connection released during its close, whose cap is the smaller of
`released_retries` and `data_retries` (see the note on the released connection). With the defaults a peer that falls
silent after the handshake is given up after about fifteen minutes, the backoff from 200 ms reaching `rto_max`; a tail
probe before the first expiry takes no retry and backs nothing off, so it adds only its own wait to that. The user
timeout (RFC 5482, Linux's `TCP_USER_TIMEOUT`), off by default, is the bound an application sets instead: when the timer
fires and the oldest unacknowledged segment was first sent at least `user_timeout` ago, the connection ends with
`TimedOut` whatever the retry count, and the timer is never armed later than that first transmission plus the timeout,
so the connection ends at the configured instant rather than at the next backoff (`tcp_clamp_rto_to_user_timeout`). Such
an end counts `connections_timed_out` and `connections_user_timed_out`. The tail probe and the reordering timer never
pass the RTO's moment, so the user timeout bounds them through it: an expiry of either at the user timeout's moment ends
the connection there and sends nothing. The user timeout bounds the synchronized states and zero-window probing, not the
handshake, which `retries` bounds; the runtime's `connect(peer, deadline)` gives a caller a shorter bound there. Linux's
`TCP_USER_TIMEOUT` differs in three ways (`tcp_write_timeout`): it counts from the first retransmission
(`retrans_stamp`), not the first transmission, so it ends a connection about one RTO later and only after a resend; with
the timeout set it ignores `tcp_retries2`, where Aloe ends at whichever of `data_retries` and the timeout comes first;
and since Linux 5.4 it bounds the handshake too, once the retry count has not ended it.

**One pending send, three budgets.** The queue head can be a SYN, SYN-ACK or FIN awaiting its first send, or
a segment the RTO marked for retransmission. A FIN behind outstanding data leaves the timer to that data.
An application data commit that fails still returns its packet and gives the caller a retry hint.

- On a learning brick, an unresolved next hop starts polling every `unresolved_retry` (10 ms). Each poll that
  still finds no mapping spends one of `unresolved_polls` (300). Exhaustion ends the connection as `NeighbourUnresolved`.
  A static brick has no ARP wait.
- The first TX refusal, allocation failure or outstanding loan starts `tx_timeout` (1 s). The timer retries every
  `tx_retry` (1 ms). A loan can also return at a flush. The TX deadline stays fixed across later ARP waits, and
  switching to TX preserves the ARP poll count. At the deadline the connection ends as `TimedOut`.
- Successful submission clears both local budgets. A first send starts the network timer without a retry.
  A pending RTO resend spends one TCP retry on submission, subject to the zero-window rule below. An ACK
  covering the head cancels its pending resend. An ARP reply alone never clears the TCP retry streak.

The wheel rounds waits up to its resolution. The user timeout for outstanding data bounds both local waits
and wins at a tie. A passive handshake or released connection ends silently on exhaustion. A final pure ACK
still follows the separate close policy below.

**A source with no next hop is not answered.** A SYN to a listener whose source has no next hop, one from off the
subnet with no gateway, or, over a static IP brick, from a neighbour outside its table, is dropped before it takes a
slot and counted in `dropped_no_route`: no SYN-ACK could reach it, and the slot would wait out the whole retry
schedule. The same question is asked before a reset is sent to a segment's source; with no next hop nothing is sent
and nothing more is counted, the segment having been counted under its own drop reason.

**Timestamps and PAWS.** RFC 7323 timestamps are on by default and negotiated per connection: offered in the SYN,
answered in the SYN-ACK only when the peer's SYN offered them, and on when both carried the option. Every later segment
of a connection that negotiated them carries `nop, nop, TS`, 12 bytes, the alignment Linux uses; the SYN and SYN-ACK
carry it beside the other options, in the layout the note on the handshake's options gives. The value is the
milliseconds of the stack's stamp plus an offset from the keyed hash of the connection's flow (see the next note), so
one flow keeps one offset, and its timestamps stay monotonic across its connections, for as long as the stack lives. The
echo is `TS.Recent`, kept by RFC 7323's rule: a segment replaces it when its value is not older and it starts at or
before `Last.ACK.sent`, the acknowledgement the connection last sent, which the connection tracks as Linux tracks
`rcv_wup`, and only once it has passed every check up to the bounds on its ACK, as Linux's `tcp_ack` replaces
`ts_recent` after its tests for an ACK too old and of unsent data: a forged segment inside the window that could set
`TS.Recent` would make PAWS refuse the real peer. PAWS runs before the sequence check, as in Linux's
`tcp_validate_incoming`: a segment other than a RST whose value is older than `TS.Recent`, in the option's signed 32-bit
arithmetic, is dropped, answered at once and counted as `dropped_paws`, unless `TS.Recent` is older than 24 days; the
answer goes through the limiter when the segment occupies no sequence space or carries a SYN, and a SYN that fails PAWS
past `SynReceived` is challenged and counted as a SYN (see the note on the first checks). A segment without the option
on a connection that negotiated it is accepted, as Linux accepts it, where RFC 7323 would have it dropped. `payload_mss()` is
the payload a segment carries, the negotiated MSS less the option, 1448 at an MSS of 1460, while the SYN's MSS option
keeps the full value as RFC 6691 prescribes: with timestamps a 1460-byte payload no longer fits a 1500-byte MTU.

**Initial sequence numbers from a keyed hash.** A connection's initial sequence number and its timestamp offset come
from one SipHash-2-4 (`core::siphash24`) of its flow, the local address, the remote address, the local port and the
remote port, twelve bytes, under a 128-bit key the `Stack` draws from the kernel (`core::random_bytes`) at
construction: RFC 6528's function, and the hash Linux's `secure_tcp_seq_and_ts_off` computes. The sequence number is
the hash's low 32 bits plus the stamp's nanoseconds since the clock's epoch shifted right by six, Linux's unit of 64
ns, modulo 2^32; the offset is the high 32 bits. So one flow opened again later starts further on by the time that
passed, two flows that differ in any field start at unrelated numbers, and an observer off the path cannot predict
either number of a connection from any number of others it opens or watches. Nothing reads the key back: no accessor,
no counter and no log line, and a stack cannot be given one; `force_next_isn` replaces the next sequence number alone,
for tests. The clock term is the stack's stamp, since the brick reads no clock, and the cost is twelve bytes hashed
once per open. One connection takes another number: the one a SYN opens on a four-tuple in `TimeWait` starts at the old
connection's SND.NXT + 65535 + 2 (see the note on TIME_WAIT), while its timestamp offset is still the flow's, so its
timestamps go on from the old connection's. The key is per stack, so per shard: a flow lands on one shard while the
card's steering stays as it is.

**Predicting an in-order segment.** The receiver asks `wire::TcpOptions::parse_aligned_timestamps`
for the value and echo on an aligned timestamp-only list. Other nonempty lists, including a timestamp
followed by SACK, go through the full wire parser. TCP still decides how to use the timestamps.
On an established connection an ACK, with or without PSH and no other flags, that starts at
RCV.NXT and fits the offered window goes straight to the in-order case. The checksum, PAWS,
ACK validation, reassembly and receive budget checks still apply. A gap, overlap, control flag
or segment beyond the edge takes the full sequence check. The receiver passes its local segment
by reference so the sequence check can trim that same object.

**The first checks of a segment, in Linux's order.** A segment on a synchronized connection meets its checks in the
order of Linux's `tcp_validate_incoming` followed by `tcp_ack`, which is RFC 5961's, and each may end it.

0. In `SynReceived` only, an ACK that does not acknowledge the SYN-ACK is dropped as `dropped_unexpected` and, on any
   segment but a RST, answered with `<SEQ=SEG.ACK><CTL=RST>` (RFC 9293 3.5.2); a RST with such an ACK goes in silence.
   The half-open connection stays as it was and its SYN-ACK's timer runs on, as Linux's `tcp_check_req` hands such a
   segment back to the listener before it checks the window, and the listener discards a RST.
1. PAWS, as the note above says.
2. The sequence check uses RCV.NXT and the last edge sent, including a zero window at the packet cap.
   There are four outcomes. *Refused*: entirely before RCV.NXT,
   starting past the edge, or above a gap with payload that ends past the edge. A RST here is dropped in silence,
   except at RCV.NXT - 1 after the peer's FIN. A SYN past `SynReceived` is challenged; in `SynReceived` the peer's SYN
   again draws the SYN-ACK again and any other SYN an ACK, both through the limiter. Anything else is counted and
   answered with an ACK that restates the edge. *In order*, which also takes an empty segment exactly at the edge,
   where a peer that filled the window above a hole sends its ACKs and its RST from, and a bare FIN at RCV.NXT while
   the window is zero, which a stalled reader then learns of from `PeerClosed`; a segment at RCV.NXT whose payload
   ends past the edge is in order too, its payload cut at the edge with the FIN behind it, and what the window covers is
   taken and acknowledged at once. *Above a gap*. *No room*: the segment's first new byte is at RCV.NXT, after the old
   prefix is trimmed, and the window is zero; it goes on like an in-order segment and its payload is refused at the
   payload's check below. A FIN's own number is never held against the edge, since it takes no slot, so a FIN may also
   stand one past it.
3. RST. A RST resets the connection at RCV.NXT; at RCV.NXT - 1 in `CloseWait`, `Closing` or `LastAck`, whatever the
   sequence check said, since macOS sends its RST with the number of the FIN before it; and, on a connection that uses
   SACK, at the end of the highest range held above a gap, a remembered FIN's number included, which is where a peer
   whose segments below that range were lost resets from, its SND.NXT. Any other RST that passed the sequence check is
   counted in `dropped_reset_challenged` and challenged. In `SynReceived` any RST that passed the sequence check resets,
   as Linux's `tcp_check_req` takes every in-window RST to `embryonic_reset`, so a stray one does not hold the slot
   through the SYN-ACK's retries; a reset there frees the half-open slot in silence, counted in `handshakes_failed`.
4. SYN. Past `SynReceived` a SYN is counted in `dropped_syn_challenged` and challenged, wherever its sequence number
   lies and whether or not it passed PAWS: a SYN never ends a synchronized connection. In `SynReceived` a SYN at a new
   number ends the half-open connection, answered with RFC 793's reset for a segment with no connection and counted in
   `handshakes_failed`, as Linux's request does; a SYN with ACK at the first SYN's number that carries payload or a FIN
   loses its SYN to the trim and goes on as the handshake's ACK, as `tcp_check_req` and RFC 9293 3.10.7.4 take it.
5. ACK. A segment without the flag is dropped. With SND.UNA as the segment finds it, an ACK above SND.NXT, of what
   was never sent, is counted in `dropped_unexpected`, and one below `SND.UNA - min(max_wnd, bytes_acked)` in
   `dropped_old_ack` (RFC 5961 5.2, in the form of Linux's `tcp_ack`); either drops the whole segment, payload and FIN
   included, and is challenged. `max_wnd` is the largest window the peer offered, and `bytes_acked` the sum of
   SND.UNA's advances since `Established`, where it is set to zero on a passive open, so there until the peer has
   acknowledged something every ACK below SND.UNA is too old. An active open counts the SYN's byte, as Linux's
   `tcp_rcv_synsent_state_process` does, so the peer's data that acknowledges only the ISS, sent before it saw our
   handshake ACK, is old rather than too old and taken. The bound is read only for an ACK below SND.UNA. A
   forged data or FIN segment is therefore refused unless its acknowledgement also falls in that range, and a segment
   above a gap is held only once its ACK passed, so the end of what is held, where a RST resets, is never set by one
   whose ACK failed. Anything else goes on to the acknowledgement's steps (see "Loss recovery" below).
6. Payload. A *no room* segment, at a zero window, its ACK read, has its payload refused: counted in
   `dropped_out_of_window` and answered at once with the edge restated. A FIN behind it is not taken.
7. FIN. A segment with accepted in-order data and a FIN gets one cumulative ACK covering both, in line
   with [RFC 5681 §4.2](https://www.rfc-editor.org/rfc/rfc5681.html#section-4.2). On a clean stream the receiver
   advances RCV.NXT past the FIN before answering. If the payload reaches the immediate ACK threshold or our
   close is underway, the ACK goes at once. Otherwise it can ride on a reply until the same tick's `flush`.
   The ACK advertises any window update due. With SACK negotiated, the next pure ACK reports a
   duplicate prefix even when the new bytes fall short of the immediate ACK threshold. The receiver
   keeps the D-SACK through a refused send if the entire range lies below the FIN. If a reply
   carries the cumulative ACK, `flush` still sends the D-SACK on a pure ACK. The receiver clears
   the blocks for data discarded above the FIN.

**The challenge ACK and the limiter.** A challenge is the connection's pure ACK with the edge restated. It carries
the pure ACK sequence, RCV.NXT, the window, the timestamps and whatever SACK blocks it holds, counted in `challenge_acks_sent`. A real peer
that restarted answers it with a RST at our acknowledgement number, RCV.NXT, which resets the connection at step 3; a
forger off the path never sees it. Between two Aloe stacks, an abort whose RST leaves from an SND.NXT ahead of what the
peer has, after a loss, is challenged the same way and resets the connection one round trip later. Each challenge goes
through one limiter per connection, a stamp and `challenge_ack_interval`, 500 ms by default, Linux's
`tcp_invalid_ratelimit`: an answer leaves when none went through the limiter within the interval, and stamps it;
otherwise `acks_rate_limited` counts it. The ACK for a segment the sequence check or PAWS refused goes through it too
when that segment occupies no sequence space or carries a SYN, which is Linux's test, and so does the SYN-ACK sent again
for the peer's SYN again in `SynReceived`. The ACK for a refused segment with payload or a FIN never does: a duplicate,
data past the edge, data with no slot or no node, a FIN sent again because our ACK of it was lost. Nor do an ordinary
ACK, a window update or any RST, each of which answers one segment and is no larger than it. The stamp is shared, as
Linux's is, so a challenge holds back the answer to an empty segment out of the window and the other way round; a
slot's next connection starts with none, and so does a wait in `TimeWait`, and a setting of zero sends every answer. An
answer the device refuses waits for the flush, as any immediate ACK does, and the stamp stands. Two things follow. A
Linux peer's zero-window probes and keepalives are empty segments at RCV.NXT - 1, so they are answered at most twice a
second, as Linux answers its own. And Aloe's own probes back off from one RTO, so against an Aloe peer with the defaults
the second probe, 400 ms after the first, goes unanswered and every later one is answered: the count of unanswered
probes never passes one.

**Zero-window probes, with or without data.** When an acceptable ACK leaves the peer's window at zero with
nothing in flight, in `Established` or `CloseWait`, the connection probes: the first probe after one RTO, then at
doubling intervals up to `rto_max`. A probe is Linux's `tcp_xmit_probe_skb`: a pure ACK at `acknowledged() - 1`,
with the window and the timestamps every segment carries, which takes no entry; the peer, finding it outside its
window, answers with its current window. An ACK that opens the window ends probing and raises `Writable`. Every
acceptable ACK clears the count of unanswered probes and the stamp of the first one; `data_retries` unanswered
probes, or the user timeout since the first unanswered one, end the connection with `TimedOut`. A peer that
answers every probe keeps the connection open however long its window stays closed, as RFC 9293 requires; with a
user timeout set, the deadline its clamp armed stays armed across answers, so an answering peer is still probed
at least once per timeout. Here Aloe departs from Linux knowingly: Linux probes only while it holds unsent data
behind the window (`tcp_probe_timer` returns without a send head), because its socket buffer tells it the
application wants to send. Aloe holds no unsent data, so it probes while the window is zero whether or not the
application has data, which RFC 9293 allows and which costs an idle connection one segment per doubled RTO, at
most one every `rto_max`. The probe shares the connection's timer for its sends.

With data in flight the same rule holds, since RFC 9293's MUST-37 (RFC 1122 4.2.2.17) keeps a connection open while
the peer keeps answering with a zero window. An expiry of the retransmission timer on a synchronized connection that
finds the peer's window zero counts with the unanswered probes. Each acceptable ACK clears that count.
The RTO backs off on submission and the TCP retry streak stays unchanged when the window opens. So such a connection ends
`TimedOut` after `data_retries` expiries in a row with no acceptable ACK between them, or at the user timeout, checked
first as always. Linux's `tcp_retransmit_timer` too stops counting these resends, "our retransmits become zero
probes", and bounds them by time instead, 240 seconds since the last ACK it accepted and since the resends began; the
count is used here so that one rule covers a closed window with data in flight and without.

**A FIN waits for the window.** `shutdown_write` gives its FIN a sequence number and an entry at once but transmits it
only when the peer's window covers it, Linux's `tcp_snd_wnd_test`: a Linux peer drops a FIN that arrives inside
its zero window and answers with a duplicate ACK, after which only the RTO would resend it. A FIN the window does
not cover, at a zero window or behind data that fills it, waits in the queue unsent; with nothing in flight the
probes go on, in `FinWait1` or `LastAck` too, and the ACK that opens the window, or frees the data in front,
sends the FIN at once and starts its RTO. The congestion window does not gate a FIN, as it does not in Linux. The
peer's ACKs meanwhile are no duplicates, since nothing is in flight to be a duplicate of.

**Keepalive, per stack and off by default.** RFC 1122 4.2.3.6, as Linux's `tcp_keepalive_timer` does it.
`keepalive_idle` is the switch: zero, the default, is off, and a positive value is the silence before the first probe,
with `keepalive_interval`, 75 s, between probes and `keepalive_probes`, 9, unanswered before the end. It runs on a
connection its owner holds, from `Established` until `TimeWait`, `Closed` or `release()`; while our FIN is
unacknowledged the retransmission queue is never empty, so in effect it probes in `Established`, `CloseWait` and an
owned `FinWait2`, the last being what ends a half-closed connection whose peer vanished. The connection keeps one
stamp for Linux's two: an ACK that passed the ACK's checks and is not below SND.UNA moves it, where `tcp_ack` writes
`rcv_tstamp`, and in-order data held moves it, where `tcp_event_data_recv` writes `lrcvtime`. An old ACK inside the
bound moves neither, as Linux's `tcp_ack` jumps to `old_ack` before its write, so a replayed old ACK keeps no dead
connection open. A store on the receive path, made whether keepalive is on or off, and no timer touched. The third
timer is armed at `Established` for `keepalive_idle` and after that only by its own expiry, which, in Linux's order:

1. arms a full idle period again while the retransmission queue holds anything, sent or waiting to leave, a FIN held
   behind the peer's closed window included: the retransmission timer or the zero-window probes are at work, and they
   end such a connection;
2. arms for the rest when less than `keepalive_idle` has passed since the stamp;
3. counts no probe unanswered when the stamp is not older than the last probe;
4. gives the connection up when `keepalive_probes` probes went unanswered or, with `user_timeout` set, in their place,
   when the silence has reached the timeout and a probe went: abort's RST, `TimedOut`, counted in
   `connections_timed_out` and `connections_keepalive_timed_out`;
5. otherwise sends a probe, the zero-window probe's segment, an empty ACK at `acknowledged() - 1`, counted in
   `keepalive_probes_sent`, and arms for `keepalive_interval`.

A probe that finds no next hop, over a learning IP brick whose entry for it expired and whose ARP request goes
unanswered, counts as unanswered as one that left does, and the timer is armed for `keepalive_interval`; it is not
counted in `keepalive_probes_sent`, since it did not leave. Linux counts it too, handing it to the unresolved
neighbour's queue (`tcp_write_wakeup` returning 0), so a next hop that stopped answering ARP ends the connection after
`keepalive_probes`. A probe the pool or the device refused is not counted as unanswered and goes again after the smaller
of 500 ms, Linux's `TCP_RESOURCE_PROBE_INTERVAL`, and `keepalive_interval`. So while every probe is refused by the pool
or the device, keepalive does not end the connection. Linux clears its count at every ACK it accepts; the stamps
compared at the next expiry give the same count at the only moment it is read. A connection at the peer's closed window
with nothing queued is probed for the window already, and the two do not interfere: the answers to those probes move
the stamp, and a peer that answers none is given up by the zero-window rule or by keepalive's, whichever runs out
first.

**Loss recovery.** The sender learns of a loss from what the peer reports and from time, as Linux does by default. On a
connection that uses SACK it reads the peer's blocks into a scoreboard on the retransmission queue and marks a segment
lost once a segment sent after it was delivered and a short reordering window has passed (RACK, RFC 8985), and it
probes a silent tail by sending the last segment again after about two round trips, ahead of the timer (the tail loss
probe, the same RFC). On a connection that does not use SACK it counts duplicate ACKs (RFC 5681, RFC 6582). On both,
the retransmission timer is the last resort. What follows a loss is one machine for every connection: three states,
the window in recovery by Proportional Rate Reduction (RFC 9937), resends from the kept packets, lowest sequence
first, and an undo when a resend turns out to have been needless. The policy is told that congestion happened and
sets its target; the rest is the stack's, the same under every policy. An acceptable ACK on a synchronized connection
runs these steps in order, the order of Linux's `tcp_ack` and `tcp_fastretrans_alert`, each as far as it applies:

1. its SACK blocks into the scoreboard, a duplicate report recognised first; an ACK below `acknowledged()` is read too,
   its window left alone, since one below the bound on old ACKs never gets this far (see the first checks above);
2. the cumulative part: the entries it covers freed from the head, `acknowledged()` moved, the round-trip sample;
3. RACK's state, from the entries the blocks and the cumulative part newly report, and whether reordering showed;
4. what the ACK says of a tail probe whose verdict is open, then the accepted peer window update before any resend;
5. reneging: an ACK that leaves at the head an entry the peer had reported received arms the RTO short, at
   `max(srtt / 2, 10 ms)` (Linux's `tcp_check_sack_reneging`), and does nothing more until step 10;
6. the undo's checks, which may end the episode the ACK found, before anything more is marked;
7. the end of an episode the ACK covers;
8. detection: RACK's on a connection that uses SACK, the duplicate count's on one that does not;
9. the recovery state, which begins, goes on or ends, with the window in recovery; then the resend pass, as far as
   both windows allow, unless the undo held back a partial ACK;
10. the zero-window probes and the FIN that waited for the window;
11. after an ACK that ran detection or moved `acknowledged()`, the send timer: the reordering timer, the tail probe or
    the RTO, at the moment the cumulative part recorded. The wheel is armed here, and before only for a resend of the
    head or for a FIN that waited for the window and that step 10 sends, armed as every first send is. Any other ACK
    leaves the timer as it was.

**The scoreboard is two marks on the retransmission queue.** Each entry can be marked reported received, by a SACK
block, and lost, which owes a resend; the queue keeps the totals, the bytes and the segments reported, the bytes lost
and not resent since, and the highest sequence the peer acknowledged either way, so nothing walks the entries to count
them. A block marks an entry only when it covers the entry whole: one that covers part of an entry marks nothing, as
Linux leaves a buffer of one segment (`tcp_match_skb_to_sack`) and Onload leaves its packets. Part covers are rare,
since the entries are the segments as they left, and their cost is bounded: the entry may be resent needlessly, and
the peer's duplicate report undoes the reduction. A block touches the entries only when it is valid by Linux's
`tcp_is_sackblock_valid`: it starts before it ends, ends at or before SND.NXT and starts above the ACK, where
`acknowledged()` is about to be, or above `acknowledged()` for an older ACK; a block that fails is ignored and the
others are applied, lowest first. A duplicate report (RFC 2883) is recognised first, from the option alone, as Linux's
`tcp_check_dsack` and `tcp_dsack_seen` recognise it: the first block, when it starts below the ACK or the second block
contains it, and is no longer than the largest window the peer offered. It is believed unless the peer has by then
reported more duplicate segments than the connection ever resent; a believed one marks nothing received, and what it
does is the probe's, the undo's and RACK's, below. A SACK option whose length is
not two plus eight bytes per block, one to four of them, is ignored and the segment kept, as Linux's
`tcp_parse_options` does, where a bad length of any other option drops the segment.

What is in flight, the number the congestion window is held against, is SND.NXT - SND.UNA less the bytes reported
received and less the bytes marked lost and not resent since: RFC 9937's estimate for a sender that detects by RACK,
Linux's `tcp_packets_in_flight` in bytes, and `in_flight()`. A resend clears its entry's lost mark, so the entry counts
as in flight again. Without SACK nothing is reported, and one segment per duplicate ACK stands in for it: the duplicates
counted since `acknowledged()` last moved, which in recovery an ACK of new data does not clear but takes the segments
its advance covers off (`tcp_remove_reno_sacks`), capped so that the holes, at least one segment, stay counted, as Linux
emulates the blocks (`tcp_add_reno_sack`, `tcp_limit_reno_sacked`); after a timeout a duplicate stands for nothing.
`writable_bytes()` holds the congestion window against what is in flight and the peer's window against the sequence space
outstanding. That is where RFC 3042's limited transmit comes from: a report, or a duplicate ACK, lowers what is in
flight and lets new data out, with no separate allowance and no cap of two segments, as in Linux (`tcp_cwnd_test`); the
recovery that begins at the third report or duplicate is what bounds it.

A SACKed entry keeps its packet and its place until a cumulative ACK frees it. If an advancing ACK leaves
a reported entry at the head, the peer may have discarded data it previously reported. Aloe arms a short
RTO. If the head is still marked when the timer fires, Aloe counts one `sack_reneging` event, clears all
received marks and marks all outstanding transmissions lost (Linux's `tcp_timeout_mark_lost`). Clearing the
marks preserves prior delivery credit. A later ACK or SACK can therefore credit still-outstanding bytes again.

For example, send five 100-byte segments, with offsets starting at zero. A SACK of `[100, 200)` raises
`delivered()` to 100. ACK 150 adds only the first 100 bytes, leaving 50 marked bytes outstanding.
On reneging the sender clears the marks and resends those 50 bytes. The total stays at 200.
ACK 500 then adds 350, bringing the total to 550 for a 500-byte stream. The counter measures
delivery reports at the sender. It cannot tell how many bytes the receiving application read.

**RACK marks by time.** On a connection that uses SACK, each entry an ACK newly reports, by a block or by the
cumulative part, updates RACK: its round trip is taken, and it becomes RACK's segment, the most recently sent one the
peer acknowledged either way, when it was sent later, by stamp and then by sequence, since the segments of one tick
share a stamp. An entry that was resent is skipped when the ACK cannot be for the resend: its round trip is below the
minimum round trip, or, for a cumulative ACK, the echo is older than the resend. An entry neither reported nor already
lost is then lost once it was sent before RACK's segment and `sent + RACK's round trip + the reordering window` has
passed; an entry whose time has not passed yet sets the reordering timer, for the longest wait left, so one expiry
settles them all (`rack_marked`, `reorder_timeouts`). An entry already resent is judged by its resend's stamp, so a
resend that is lost again is found by the next report and resent under the same episode, counted in
`lost_retransmits`, where it used to wait for the timer. The walk over the queue ends at the first entry that was never
resent and was not sent before RACK's segment, so an in-order ACK with nothing reported or resent pays one comparison
at the head.

The reordering window, `reordering_window()`, is zero while reordering was never seen and the connection is in recovery
or the loss state or has three segments or more reported received: with no evidence of reordering, RACK is as quick as
three duplicates were. Otherwise it is a quarter of the minimum round trip, kept over two windows of five minutes, times
a multiplier, and never more than the smoothed round trip; zero before any round trip is known. Reordering is seen
(`reordering_seen`) when a block newly reports a never-resent entry below the highest sequence already reported, when
the cumulative ACK fills such a hole with a never-resent entry, when a partial ACK in recovery answers an original by
its echo, and when a duplicate report names a resent entry a block had reported. The multiplier starts at one and grows
by one in a round trip that brought a believed duplicate report once reordering was seen, but not for a tail probe's; it
persists for 16 recoveries, its count dropping at the end of each episode, recovery or loss state, that was not undone
and rising at each undo by duplicate report, and at zero it is one again. These are Linux's `tcp_rack_reo_wnd` and
`tcp_rack_update_reo_wnd`, with RFC 8985's constants.

What reordering costs. Reordering shallower than three segments and shorter than a quarter of the minimum round trip
costs nothing: the late segment's ACK arrives before the reordering timer and cancels it. Deeper reordering on a
connection that has seen none causes one needless resend, since three segments reported make the window zero, and the
echo of the late original's ACK undoes the reduction it caused. When more data was outstanding above the late segment,
that ACK is a partial ACK and records reordering, so from then on RACK waits a quarter of the minimum round trip before
it marks. When the late segment ended an isolated flight, with nothing sent after it, the ACK that answers it ends
recovery and records nothing, as Linux's `tcp_try_undo_recovery` records nothing there: each such reordering costs one
needless resend, undone, and RACK's window stays zero for the next.

**Arming after a first send.** A successful first transmission proves there is a segment in
flight. When it was the sole entry in the queue, the sender also knows to include the lone
segment allowance in the probe delay. After an ACK the sender checks the queue again, since
an unsent FIN can sit behind the last transmitted entry.

**The tail loss probe resends a silent tail.** On a connection that uses SACK, open and with nothing reported received,
a data segment sent and an ACK that moves `acknowledged()` and leaves data out each schedule the probe: two smoothed
round trips from that moment, `rto_initial` before any sample, plus `tail_probe_ack_delay`, 40 ms by default, when
exactly one segment is in flight, for the peer's delayed ACK; never later than the RTO's moment, and a probe due then is
still a probe. The wheel rounds the deadline up to its tick, the only floor. When the timer fires, the probe goes if
none is in flight and a round-trip sample was taken since the last one (RFC 8985 7.3): the last segment sent goes again
whole, through the resend of an entry, so the busy rule and the copy apply to it. It is a tail probe (`tail_probes`) and
nothing else: it takes no retry, backs nothing off, clears no mark, starts no episode and is not one of an episode's
resends. The RTO runs from the probe; when none went, the RTO keeps its moment. A probe is one once its resend leaves,
and not before. When the device still holds its packet, the busy rule holds the resend and the probe is pending: not in
flight, no verdict, counted nowhere, no other scheduled, and the RTO keeps its moment. It becomes a probe when the flush
sends it, in place or as a copy, counted then and with the RTO from then; when its wait ends otherwise, an ACK freeing
its entry, a block reporting it, the send refused, or a recovery or a timeout beginning, it never was one.

RFC 8985 keeps one variable, `TLP.end_seq`, for two facts that the connection keeps apart (`tail_probe_in_flight()`,
`tail_probe_verdict_open()`): the probe is in flight until a cumulative ACK reaches its end, and its verdict is open
until it is known whether it was needless or repaired a loss. An ACK that lands exactly on the probe's end may answer
the original or the probe, so the verdict usually outlives the flight. An ACK at or past the probe's end settles it
(RFC 8985 7.4, Linux's `tcp_process_tlp_ack`): a duplicate report of at most one segment that ends at the probe's end,
believed or not, as Linux reads it, says both copies arrived, and so does a plain duplicate ACK with no SACK option,
so the probe was needless (`tail_probes_needless`); an ACK past the probe's end with no such report says it repaired a
loss: the policy is told of one loss and its window becomes its target at once, the cut a fast recovery would make,
with nothing resent, no state entered and no undo kept (`tail_probe_recoveries`). When the probe's ACK reports the
tail received while earlier segments are still missing, RACK marks them, since the probe was sent after them: the
probe has turned a silent flight into an ordinary recovery. A recovery or a timeout that begins forgets the probe.

Two lone orders lost one after the other are both probed: where RFC 8985's procedure and Linux send no probe while the
first's verdict is open, so that the second order waits for the RTO, Aloe sends the second probe once the first's end is
acknowledged and a round-trip sample was taken since, and closes the first verdict as a loss repaired
(`tail_probes_early`), when the second probe leaves. That is its one departure from RFC 8985 by the author's decision,
set out with what it keeps and what it needs, timestamps among them, in the
[note on departures](#where-the-brick-departs-from-the-rfcs-and-from-linux).

**One recovery, three states.** The connection is open, in recovery or in the loss state (`recovery_state()`).

- *Entering recovery.* The first entry marked lost while open begins it: by RACK, on an ACK or at the reordering
  timer; without SACK, by the third duplicate ACK whose acknowledgement covers more than `recover`, RFC 6582's guard
  against a second fast retransmit for what a timeout already resent. On entry the connection records `recover`, the
  last sequence sent, opens the undo with a copy of the policy's state, tells the policy of the congestion, which sets
  its target from the flight less what was sent beyond its window (RFC 5681 3.2 leaves out what limited transmit
  sent), and starts the rate reduction; `recoveries` counts it.
- *In recovery.* Each ACK runs the undo's checks, then detection, then a step of the rate reduction, then the resend
  pass. Without SACK, a partial ACK, one that moves `acknowledged()` short of `recover`, marks the new head lost, as
  RFC 6582 has it and Linux's `tcp_newreno_mark_lost` does. A resend found lost again is resent under the same episode
  and reduces nothing further. New data leaves as far as the window in recovery exceeds what is in flight, after the
  resends. No ACK reaches the policy's `on_ack` in recovery, the one that ends it included.
- *Leaving recovery.* At the ACK that covers `recover`: the window becomes the policy's target, the rate reduction's
  last step, unless the episode was undone. An entry marked lost that this ACK does not cover begins the next episode
  on the same ACK.
- *The timeout.* After checking the user timeout and retry cap, the RTO requests one resend of the head.
  Local retries finish that request without repeating the loss response. With SACK, the timeout marks the head
  and unreported entries last sent at least one RACK round trip ago. RACK handles later entries. On reneging
  or without SACK, the timeout marks everything. The connection enters the loss state, records `recover` and forgets
  a probe that was out. The policy's target is set again only when this window was not reduced already: the
  connection was open, or the last episode's `recover` is covered, or this is the loss state's first expiry since an
  ACK of new data. Its window restarts at what is in flight after the marking plus one segment, which is one segment
  when everything was marked.
- *The loss state.* Each ACK of new data reaches the policy, which grows its window by slow start while the window is
  in use; the entries the timeout marked leave by the resend pass, lowest first, as that window allows; RACK keeps
  marking, and a resend it finds lost again moves the connection to recovery with a new target, as Linux does. No tail
  probe is scheduled. The state ends at the ACK that covers `recover`, or by an undo. A reordering timer that marks
  something outside recovery begins recovery there, from the loss state too.

Every ACK that moves `acknowledged()` while anything is in flight re-arms the RTO from now, RFC 6582's Slow-but-Steady
variant, as Linux re-arms it. While open, every ACK of new data slides `recover` to just below `acknowledged()`: the
guard compares in serial arithmetic, which would read a `recover` left more than 2^31 behind as ahead and refuse every
recovery after 2 GiB without loss. An episode that ends at exactly the ACK that covers `recover` leaves it in place, so
on a connection without SACK duplicates at that acknowledgement begin no recovery until an ACK of new data moves
`acknowledged()` above it (RFC 6582): a loss right there is repaired by the timer.

**The window in recovery is RFC 9937's rate reduction, in bytes.** With SACK, what an ACK delivered is its advance of
`acknowledged()` plus the change in bytes reported received. Without SACK it is one segment for a duplicate ACK, and
for an ACK that moves `acknowledged()` in recovery the advance less one segment per duplicate counted before it, and at
least the segment that filled the hole, never more than the episode may still see delivered (RecoverFS, the flight
recorded on entry). While what is in flight is above the target, sending follows the proportional part, the target's
share of what was delivered, divided by RecoverFS and rounded up; at or below it, the conservative bound, what was
delivered and not yet sent, plus a segment on an ACK that moved `acknowledged()` and marked nothing new lost (the RFC's
SafeACK), never past the target. The first step of an episode always allows a segment, so the first resend leaves at
once. The window, `congestion_window()`, is what is in flight plus what the step allows, and resends and new data
both count against it and into what the episode sent. Because it counts bytes, the rate reduction lets out part of a
segment where a stack that counts packets lets out one segment every second ACK: `writable_bytes()` in recovery can offer
less than `payload_mss()`, and a sender that writes only whole messages waits for room for one. A policy whose target is
unbounded, `NoCongestionControl`, has no rate reduction: what is marked lost goes again as soon as it is marked.

**The undo gives a needless reduction back.** When a recovery or timeout sets a target, it records `acknowledged()`,
the policy's state, the stamp of the first resend and the ranges still to be reported as duplicates. Those include
earlier resends still out and a tail probe still in flight. Two signs say the reduction was needless.

The first sign is a duplicate report for every resend (`tcp_try_undo_dsack`). Each believed D-SACK must match both
ends of one range in the record. It removes that transmission alone, so a repeated report can count twice only if
the same bytes were resent twice. A copy that omitted an acknowledged prefix leaves only its suffix in the record.
The record survives a cumulative ACK freeing the packets and the end of the episode, since reports can arrive late.
A new reduction, including one for a loss repaired by a tail probe, supersedes it. An idle restart also retires it,
as does advancing half the sequence space from its start, before those numbers can recur. The record holds up to
eight unreported ranges per connection (`ResendRanges`). Overflow rules out this sign for the episode.

The second sign is an ACK that moves `acknowledged()` and answers an original. It echoes a
timestamp older than the episode's first resend, or nothing of the episode has been resent yet, which the busy rule
makes possible (`tcp_packet_delayed`); that sign is read on a partial ACK in recovery, on the ACK that ends recovery,
and on an ACK in the loss state, where it recognises a needless timeout. An undo hands the policy its state from the
start (`on_undo`; NewReno takes the larger of each pair), at most once per episode, and is counted by its sign
(`undos_duplicate_sack`, `undos_original_ack`). On a partial ACK it records reordering for RACK at once, and waits while
a resend of the episode is still out, that ACK marking and resending nothing more; then every lost mark is cleared and
the connection is open. On the ACK that ends recovery the connection is open with its window restored in place of the
target. In the loss state every lost mark and the retry count are cleared and the connection is open, and the policy
then hears the ACK from the window restored, as Linux's `tcp_cong_control` grows after the undo. By duplicate
report in recovery the episode ends there and the marks stay. After an undo RACK looks at the queue again, so a real
loss behind a reordering starts a new episode. The timestamp clock ticks in milliseconds, so an original and its resend
sent in the same millisecond cannot be told apart and no undo follows: that errs on the side of the reduction. Without
timestamps only the duplicate reports, and an ACK before any resend of the episode left, undo.

**The window grows only while it is used.** NewReno grows its window on an ACK of new data only when the window limited
what was sent (Linux's `tcp_is_cwnd_limited`, which `tcp_reno_cong_avoid` asks first): when a send of the round left
less than a segment of the window or was held back by it, or, in slow start, when the window is less than twice the
most in flight in the round. `WindowUse` keeps that record at each send of new data, Linux's `tcp_cwnd_validate` in
bytes, and `AckInfo` passes it to the policy; a resend leaves it as it is. As before, a send into a queue that has been
empty for longer than an RTO tells the policy of the idle period first, RFC 5681's restart after idle, which Linux
enables by default. A venue client that sends an order at a time keeps its initial window, ten segments, for good, and
at the default `send_segments` of 32 a burst of small orders fits it many times over.

What such a client must know is what a loss leaves. A recovery, at its end, and a tail probe that repaired a loss set
the window to the target, RFC 5681's half of the flight and at least two segments: with an order or two in flight, two
segments. A timeout restarts the window at one segment, and slow start grows it only while a send leaves less than a
segment of it unused, so with one small order at a time it settles at one segment and one order: 1548 bytes for orders
of 100. From there the window grows only when a burst leaves less than a segment of it unused, which small orders sent
one at a time never do. Linux, which halves the window, would leave five of the ten after a recovery. So a client that
sends an order at a time keeps ten segments until its first loss and two, or after a timeout little more than one,
after it, and a burst larger than that then takes more than one round trip. A deployment that cannot accept that runs
`NoCongestionControl` on a private path it owns, or writes a policy of its own.

**What an in-order ACK and a send cost.** On a connection with SACK, an ACK of an order
frees its entry, advances RACK and feeds the round-trip sample to RACK's minimum and to the
probe. An ordinary ACK that covers the whole flight cancels the timer and skips the loss
detection and resend passes. If data remains in flight, detection on an ordered flight of
original segments stops at the head without computing the reordering window. The sender
sets the next timer once, with the RTO bounding the probe deadline. In both cases, the
policy receives the delivery sample. The send of an order makes two
subtractions more in `writable_bytes()`, reads what is in flight and the congestion window once for its check, its entry and
the window's use, records that use, computes the probe's deadline and arms the wheel for it in place of the RTO, with
the RTO's moment kept beside it. No entry is walked, no block read, no state entered, nothing copied. It is not free,
and it misses the bar of 10 to 20 ns set for the step: on the [tick-to-trade benchmark](../benchmarks/tick-to-trade.md),
against `main` at this step's base, the 64-byte tick at level 0, cross-core, is 40 ns slower at p50, 450 to 490 ns, and
60 ns at p99, 670 to 730 ns, 30 of the 40 in the `tcp` leg that acknowledges the previous order. That is after the work
a review found plainly unnecessary here was taken out: against the first rerun the gap is the same 40 ns at p50, `main`
having come out 10 ns lower too, 460 to 450 ns, and 10 ns narrower at p99, 70 to 60 ns. The benchmark page records both
reruns, what the diagnostics measured of the cause and what they did not isolate, and the changes that could win the
rest back.

The first checks add little to that path: an in-order segment makes the comparison that tells *no room* from in order,
which the edge test already makes, and its RST and SYN tests are flag tests; an in-order ACK adds one addition, to the
sum of SND.UNA's advances, since the bound on an old ACK is read only for an ACK below SND.UNA; a send adds nothing; and
the limiter is read only by the answers to a segment that failed a check. Measured against `main` at its base, the
64-byte tick at level 0, cross-core, is 490 ns at p50 on both sides and 720 against 740 ns at p99, the `tcp` leg 220
against 230 ns at p99. A first rerun's headline runs had given 770 against 720 ns at p99, which neither its breakdown
runs nor a second rerun reproduced. The benchmark page records both.

The life cycle adds three things to that path. Every segment that passes the ACK step, an in-order data segment and an
in-order ACK alike, pays two: one store of keepalive's stamp, into the part beside the timestamps that step already
writes, made whether keepalive is on or off, and one comparison of `owned` after the step, which is false at once for a
connection an application holds. Each `Readable` and `Acked` pays the third, one comparison of `owned` in the function
that raises every event. The dispatch by state tests two states before the synchronized path, `SynSent` and
`TimeWait`, and none for `Closed`, since a `Closed` connection is not in the flow table; no wheel timer is armed or
cancelled for keepalive but at `Established` and at its own expiry. A send adds nothing: the `Transmitter` reads `owned`
only on its timer paths. The benchmark's rerun for these is owed, as its page says.

**FIN reservations leave room for data.** Each connection holds at most one SYN, SYN-ACK or FIN node or a
reservation for its eventual FIN. The stack requires `send_pool > connections` so even with all slots occupied
and idle, at least one node remains available for payload. Outstanding data can still fill that headroom.

**A silent peer holds what the caps allow.** A peer that never acknowledges keeps a connection's entries, and
their packets, until `data_retries` or the user timeout ends the connection. `send_segments` bounds what one
connection holds and `send_pool` what the shard's connections hold together. When the pool is empty a `connect`
fails `TableFull`, a SYN to a listener is dropped as `dropped_no_node`, and a commit is refused with a retry hint
and counted in `allocation_failures`; a `shutdown_write` is never short of a node, since Established set one aside for its
FIN, as Linux's FIN takes memory its accounting cannot refuse. So `send_pool / (send_segments + 1)` stalled
connections, 62 with the defaults, can hold the whole of a shard's pool, and with the user timeout off each holds
its share for about fifteen minutes, the
`data_retries` backoff, while the shard's other connections can send no data and open none. A program that talks
to peers it does not trust sets `user_timeout`, which bounds that hold to the timeout, or sizes `send_pool` for the
connections it expects to stall.

**An unacceptable ACK during an active open.** In `SynSent`, an ACK that does not acknowledge the submitted
SYN draws a reset at the incoming ACK number unless it already carries RST (RFC 9293 §3.10.7.3). Either way
the attempt stays pending with its original timer.

**The handshake's options.** Window scaling (RFC 7323) and SACK-permitted (RFC 2018) are negotiated as the timestamps
are: with `window_scaling` and `sack` on, the defaults, every SYN offers both, a SYN-ACK answers each option the peer's
SYN offered, and each is in use only when both ends sent it. A resent SYN or SYN-ACK carries the same options; an offer
never answered, or an active open that ends before the answer, negotiated nothing. The block is Linux's
(`tcp_options_write`), so a capture or a script reads as a Linux one does: the MSS; then the timestamps as
`nop, nop, TS`, with `sackOK` taking the place of the two `nop`s when SACK is offered, or `nop, nop, sackOK` without
timestamps; then `nop, wscale`. That is 20 bytes with every option and 12 without timestamps. The peer's window scale
and SACK-permitted are read from a SYN or SYN-ACK only, as its MSS is, and a wrong length makes the option list
malformed, as a wrong MSS length does; a peer's shift above 14 is used as 14, as RFC 7323 requires. The SACK blocks the
peer sends are read on every ACK of a connection that uses SACK (see the scoreboard above); a SACK option whose length
is wrong is skipped and the segment kept, as Linux's `tcp_parse_options` skips it.

**A floor under the peer's MSS.** The peer's MSS is the value of its option, or RFC 1122's 536 when its SYN or SYN-ACK
carries none, and a handshake with a peer whose MSS is below `min_peer_mss`, 48 by default, a stated zero included, is
refused. On a passive open the SYN takes no slot and is answered with RFC 793's reset for a segment with no connection.
On an active open the SYN-ACK is answered with `<SEQ=SEG.ACK><CTL=RST>`, the connection is closed and `Reset` is
raised, so a hand-written loop and the runtime's `connect`, which reports `Refused`, see an open that was refused; it is
not counted in `connections_reset`, which counts RSTs received. Both count in `handshakes_refused_mss`, and the
constructor refuses a floor below 48 or above the stack's own MSS. Linux raises such an MSS to its floor,
`tcp_min_snd_mss`, and goes on, which sends the peer segments larger than it said it accepts (RFC 9293's MUST-16) and
leaves a venue that states a broken MSS running on segments nobody notices are tiny; refusing fails the open at once
with a counter that names the cause. With the floor at its default the smallest `payload_mss()` a connection can have is 36
bytes with timestamps and 48 without. This leaves room for data even at the minimum MSS.

**The payload of a SYN** to a listener is neither held nor acknowledged, as in Linux without Fast Open: the SYN-ACK
acknowledges the SYN's number alone and the peer sends the payload again after the handshake. `syn_payload_discarded`
counts such SYNs once the listener took a slot for them; one refused before that counts under its refusal alone.

**A budget per connection, counted in `payload_mss()`.** The receive window is a byte window over a budget fixed once the
handshake has settled the peer's MSS and the options: half of what `receive_segments` segments of the
connection's `payload_mss()` hold, or `receive_window` when set, never more than the slots hold, and never more than the
field states, 65535 shifted by our scale to a peer that accepted scaling and 65535 to one that did not. With the
defaults that is 512 * 1448 / 2 = 370688 bytes with timestamps and 373760 without. Both opens compute it only
after the peer's MSS is stored and the connection has left `SynSent`, because `payload_mss()` reads both. The half is
the margin for what real streams carry: a short segment takes a whole slot, and every message that ends with a
push ends with one, so a stream of full-sized segments closes the window with half the slots still free, and the
slots outlast the window for any stream whose segments average half a full one or more. The same `payload_mss()` is the
full-sized segment wherever the receive side asks, so a peer with a small MSS is acknowledged every second
segment too.

**The offer grows by full segments.** A segment that carries an ACK normally offers the edge
`rcv_nxt + (budget - unread)`, with `unread` the in-order bytes. What is held above a gap sits between RCV.NXT
and the edge and changes nothing. The offer grows only while a packet slot is free across both chains and the
new edge lies at least `min(budget / 2, payload_mss())` beyond the previous one. This is RFC 1122's rule against silly
windows (4.2.3.3). A read queues a window update of its own only when the window it could
offer is at least twice the one on offer, Linux's rule in `__tcp_cleanup_rbuf`: that covers a window that had
closed or nearly closed, and leaves every other movement of the edge to the segments that leave anyway, so a
small read costs nothing.

**The scale is the smallest that states the budget, and the field rounds up.** Our scale is one shift per stack,
computed at construction: the smallest, at most 14, under which the 16-bit field states the largest budget the
configuration allows, counted in the stack's MSS without timestamps. With the defaults that budget is 373760, the shift
3 and the unit 8 bytes. With `window_scaling` on, every SYN offers it, a zero shift included, since offering is also
what lets the peer scale its own window, and a SYN-ACK answers with it only when the peer's SYN offered it. The field of
a SYN or SYN-ACK is never scaled: a SYN, written before the connection has a budget, states the stack's largest budget
or 65535, whichever is smaller, and a SYN-ACK the connection's budget or 65535. The first segment with an ACK after the
handshake makes the first offer from the connection's budget, scaled: 370688 >> 3 = 46336 with the defaults. Under a
small cap or against a small MSS that can be less than the handshake's field said, which no data has relied on yet. The
field is the distance from RCV.NXT to the edge shifted right by the scale and rounded up to the unit, as Linux's
`tcp_select_window` and `__tcp_select_window` round, and the connection records the edge the peer reconstructs from the
field. Rounding can only move the edge right. It can do so with nothing
consumed: each segment that leaves after RCV.NXT moved rounds again from the new RCV.NXT and can add up to a unit less a
byte, so over many segments the edge can stand ahead of the budget by more than a unit, and a stream of segments no
larger than the unit, each acknowledged alone, never closes the byte window. Linux's edge creeps the same way. It is
harmless because the budget is not the memory limit, the packet cap is, and RCV.NXT moves only while a slot is free; it
is why the shift is the smallest that states the budget. Rounding one computed edge down each time instead would move
the reconstructed edge left by up to a unit.

**A held payload stays inside its packet.** Before parsing TCP, the receiver checks that the whole segment fits in
the packet. A mismatch counts as `dropped_bad_slice` and the receiver drops the datagram without acknowledging it.
The payload length fits in 16 bits. Its offset from the start of the frame needs 32 bits because a 65535-byte IPv4
datagram follows a 14-byte Ethernet header. A partial read or an overlap trim can move the first unread byte past
offset 65535. Both operations narrow the original range without copying the payload.

**A segment above a gap is held as the packet it arrived in.** A segment whose payload or FIN starts above RCV.NXT
inside the window goes on through the first checks. A RST on it is challenged unless it stands at one of the positions
that reset, and a SYN is challenged; its ACK field must pass the bound on old ACKs, and then it and the window are
processed like any other, so a hole in one direction does not stall the other. Its payload goes on a second chain of the
shard's held-segment nodes, the reassembly queue, sorted by sequence, each node the packet with the offset, length and
first sequence of what is kept, counted in `out_of_order_held`. Three rules keep the ranges disjoint without a copy, the
first two Linux's (`tcp_data_queue_ofo`): a newcomer that held data covers entirely is a duplicate, dropped and counted
in `dropped_duplicate`; a held node the newcomer covers entirely is released and the newcomer takes its place; where the
two overlap in part the held bytes win, and the newcomer loses its front up to the end of the node before it and its
tail from the start of the node after it, by moving its offset, its length and its first sequence. A segment at or past
the end of the chain's last node, the run after a loss, is appended without a walk, as Linux keeps `ooo_last_skb`; any
other placement walks from the head, a walk bounded by `receive_segments`, and no tree is built. An in-order segment
asks one question before it is held, whether anything is held above, and a clean stream never takes the branch. When
something is, the run that now follows RCV.NXT joins the in-order chain by a change of links: a node RCV.NXT passed
entirely is released, one it passed in part loses its front, and every node that starts at RCV.NXT moves to the tail of
the in-order chain, RCV.NXT and `unread()` with it. `Readable` covers the whole run, and the ACK goes at once. The join
takes no node and moves no packet, so it cannot fail. Until then `unread()` shows nothing of what is held above;
`out_of_order_segments()` and `out_of_order_bytes()` report it. A pure ACK above RCV.NXT, which the peer sends for as
long as a hole is open, is processed and never answered: an answer would hand the peer duplicate ACKs for segments it
never sent.

**A FIN above a gap is one number.** A FIN on a segment above the gap, or a bare one, is remembered as the sequence it
occupies, as TLDK represents it, rather than kept with a packet, as Linux keeps it with its buffer (`tcp_ofo_queue`). It
is remembered once every byte below it is held, newly or already, so a FIN on a segment whose payload duplicates held
data counts too. The join stops at the FIN, taking only the bytes below it from a segment that straddles it.
When RCV.NXT reaches the FIN, the receiver accounts for the gap fill, takes the FIN and releases anything
still held above it. It makes one immediate ACK attempt for both the data and the FIN. If TX refuses,
the ACK stays queued for `flush` even when our close is underway. Data whose payload ends past a
remembered FIN, in order or above the gap, is refused as data after the peer's FIN is (`dropped_unexpected`); a FIN
above the remembered one is refused the same way, and a FIN below it replaces it, the replaced number leaving the SACK
blocks. An in-order segment that carries data and the peer's FIN while something is held above does not join: its FIN
step releases what is held, so no hole is reported filled, and its ACK goes as an in-order FIN's does, at the `flush` in
`Established`. That ACK is the segment's only one: none leaves for its data before the FIN step has dropped the blocks.

**The packet cap can close the window.** A connection holds at most `receive_segments` packets across both
chains. A stalled reader can fill every slot with short packets while the byte window still has room. When
every slot holds in-order data, the next ACK advertises zero, including a piggybacked ACK or an immediate answer
to a refused segment. Even the ACK of the last packet can stop the peer before a drop. This is the only case
where Aloe retracts the edge. RFC 9293 discourages shrinking the window and requires senders to cope with it.
Linux also advertises zero on a receive allocation failure (`ICSK_ACK_NOMEM` in `tcp_select_window`).

Only a successful send records the new edge at RCV.NXT and counts a retraction in `window_retractions`.
Subsequent probes see zero. A packet already in flight can still be lost, counted in `dropped_no_slot` before
the ACK leaves or `dropped_out_of_window` afterwards. Once `consume` frees a slot and the byte threshold above
is met, the ordinary window update reopens the window at the next flush or on an outgoing segment. The
application sees the usual `Readable` event and can inspect `receive_window()`. There is no new event.

**Reopening after both windows close.** A peer can announce a zero window in an ACK that arrives ahead of
its data. Aloe remembers that ACK's sequence in SND.WL1 to order later window updates. If the missing data
fills our packet slots, the receive edge can retreat behind SND.WL1. No acceptable reply could then reach
the sequence needed to reopen the peer's window. An application that consumes input only as it sends the
echo would wait indefinitely.

When a zero-window probe actually leaves, Aloe bounds SND.WL1 by the receive edge advertised on that
probe. This applies to a bare probe and to a retransmission probing a closed window. The adjustment is
local to probing and only applies when the saved sequence is beyond the edge. It leaves SND.WL2 and
the send window alone. The peer must still supply a current ACK and advertise space before a write can
proceed. A refused transmission leaves the ordering unchanged. See the
[window tests](../../tests/unit_tests/common/tcp/test_tcp_window.cpp) for both probe paths and sequence wrap.

While a packet above a gap can give way, the window stays open for the missing data. Running out of shared nodes
alone also leaves the edge intact. Another connection may return those nodes, with no read on this one to
trigger a window update. Refusals still count in `dropped_no_node` or, above a gap, `dropped_out_of_order`.

**Keep the packets intact.** In the [two-stack test](../../tests/unit_tests/common/tcp/test_tcp_two_stacks.cpp)
`AStalledReaderStopsAShortSegmentFloodAndRestartsItWithoutATimeout`, two fabric ports run with TCP defaults
and 64-byte payloads like the tick-to-trade benchmark. The client sends batches of 32 every 2 ms of simulated
time. Reading every batch saw no retractions in 512 packets. With the loop still running but the reader
stalled, the next 512 filled the slots in 32 ms with 32768 bytes unread. During another 300 ms the client
sent one probe. One exchange after the read it could send again. No data was dropped and no RTO fired.

For comparison, a local experiment on the same 332 ms stall packed adjacent packets whenever the queue
reached 512. Each pass walked from the head, appending the next packet's whole payload whenever it fit in
the current packet's tailroom (2048-byte fabric buffers). This accepted all 339968 bytes in 355 packets,
at the cost of 12 walks and 317248 payload bytes copied on the shard. Both checksum modes gave the same
counts. This synthetic run measures buffering during a stall. The frequency of stalls in production depends
on the reader. Copying let the sender queue more data while the reader made no progress. With a single
exchange needed to restart the sender, Aloe keeps the zero-copy receive path and applies backpressure.
For a feed of short segments, increase `receive_segments` under the
same `receive_window` to buffer more packets.

**Progress when other readers stall.** Each connection slot has `receive_reserved` nodes for in-order data.
The first packets in the readable queue use that allowance. Further packets borrow from `receive_pool`.
Packets held above a gap always use shared nodes, leaving the reserve available to fill the gap. Both chains
count toward `receive_segments`. A connection that drains its queue can keep receiving up to its allowance
even when other connections hold every shared node. Setting the allowance to zero gives up that guarantee.

The shard uses one fixed array and a free list. Reservations are counts. Joining a run of packets charges as
many as fit to the connection's unused allowance and frees the same amount of shared capacity. Consuming a
whole packet returns shared capacity first. A partial read keeps the node until the last byte is consumed.
Releasing a connection returns all its nodes. These changes move no payload.

For example, `TcpConfig{.receive_reserved = 32}` protects 32 in-order packets per slot, with 2048 shared
nodes and the same 512-packet cap per connection. With 1024 slots the shard allocates 34816 nodes. At 24 bytes
per ethdev node on x86-64 that is 816 KiB of metadata. The default allowance of one costs 72 KiB in total.
The device must still supply the packet buffers.

**At the cap the lower sequence wins.** When the connection reaches its cap or has no eligible node left, an
incoming segment can take the node of the highest segment held above a gap if it starts below that segment.
Linux's `tcp_prune_ofo_queue` likewise prunes from the highest sequence
down and never below the incoming segment. One node goes for one segment, where Linux frees an eighth of its
buffer: Aloe's unit is the packet, and a second release would give up data nothing asked for. A newcomer that
needs no fresh node costs nothing: a duplicate of held data is dropped, and one that replaces a node it covers
takes that node's slot. The release is counted in `out_of_order_released`, forgets a remembered FIN, which the
peer resends, and cuts the released node's SACK block back in the same step, so no later ACK reports what is
gone; its end is remembered as a refused segment's is, so in-order data is acknowledged at once until RCV.NXT
reaches what the peer was told had arrived. A segment above the gap that would itself be the highest is dropped,
counted in `dropped_out_of_order`, and its end remembered the same way; an in-order segment with nothing held
above is dropped as on a clean stream. A terminal event (`Closed`, `Reset`, `TimedOut`, `NeighbourUnresolved`, `Unreachable`) returns the
out-of-order packets at once, since nothing can fill the gap any more.

**SACK blocks ride on pure ACKs only.** A connection that negotiated SACK keeps up to four blocks, Linux's
`TCP_NUM_SACKS`, in RFC 2018's order: the block that holds the segment just received first, then the others, most
recently changed first. A new segment above the gap extends the block it touches, merges blocks it joins or starts a
block at the front, and the oldest falls off past four; blocks at or below RCV.NXT go when it moves (`tcp_sack_remove`).
A release from the middle of a block ends the block at the release: it may under-report what is held, and never reports
what is not. A remembered FIN's number is part of the block that ends at it, or a block of its own for a bare FIN, as
Linux's blocks cover a held buffer's FIN; without it a Linux sender would take the segment that carried the FIN for not
yet received and send it again. Every pure ACK the connection sends while it holds a block or owes a duplicate SACK
carries the option after the timestamps, `nop, nop, sack` and eight bytes per block: three blocks fit beside the
timestamps and four without (`tcp_established_options`). A data segment never carries blocks, and neither does a probe
or a RST. A connection's data segments have one header size, so a kept packet is rewritten in place on a resend and a
prepared payload sits at a fixed offset; an option that grew the header would move the payload. Linux carries blocks on
data segments too and shrinks the payload for them (`tcp_current_mss`); Onload and lwIP keep them to pure ACKs, as Aloe
does. For the same reason a data segment that leaves does not cancel an ACK that owes blocks or a duplicate: that ACK
goes as a pure ACK at the next `flush`. Every segment above a gap is answered within its tick, so the peer learns of
each change of the blocks in the tick it happens. Only an ACK that reports builds the option, so an ordinary ACK pays
nothing for it.

**Duplicate SACK.** RFC 2883, which Linux sends by default; `sack` turns both on. The first block of the next pure
ACK reports payload that arrived twice, and the regular blocks follow it. There are four sources: a segment
refused as a duplicate or by PAWS whose payload starts before RCV.NXT, its payload up to RCV.NXT, with the ACK at once
(`tcp_send_dupack`); the old prefix of an in-order segment, from its first byte of payload to the RCV.NXT it met, with
the ACK at its ordinary time (`tcp_data_queue`); a segment, or the part of one, already held above the gap, followed by
the block that holds it, with the ACK timed as for any segment above a gap (`tcp_data_queue_ofo`); and at the
join, the part of a held node that RCV.NXT had already passed, with the ACK the join sends (`tcp_ofo_queue`). A SYN's
or a FIN's number is not payload and is never reported as a duplicate, so a SYN-ACK the peer sends again after the
handshake is answered with no block, and a RST reports nothing; Linux's `tcp_send_dupack` counts an old FIN's number
in its range. One duplicate is pending at a time: a second range extends it when the two touch and is dropped otherwise,
as `tcp_dsack_extend` does. It is forgotten once an ACK carried it, or when the next segment with payload arrives, as
Linux clears it on entry to `tcp_data_queue`. A Linux sender uses the report to undo a retransmission that reordering
made spurious, as Aloe's own sender does (see the undo above), which keeps a venue's stream fast on a path that
reorders.

**An ACK raises Writable only when credit grows.** For an ordinary ACK that drains the flight,
the stack compares the previous credit with the payload MSS already recorded in the delivery
sample. With a full segment available before the ACK, credit was at its ceiling. Otherwise the
stack checks the new credit after updating both windows. A partial offer can grow even if it
was already positive. The ACK still updates recovery, timers and delivery statistics in either case.

**The peer's window comes from current acknowledgements.** `writable_bytes()` is the MSS, within what the two windows allow
beyond what is out: the peer's window less `unacknowledged()`, and the congestion window less `in_flight()`; it is zero
at the send cap and while an entry is marked lost and not yet resent. The peer's window is updated by RFC 793's rule, a
newer sequence or the same one with a newer acknowledgement, and only from a segment whose acknowledgement is at or past
`snd_una`, so a stale or forged acknowledgement cannot rewrite it. `commit` checks the credit again, because the peer
may have retracted its right edge, or a loss shrunk the congestion window, since the prepare; RFC 1122 asks the sender
to cope with a retracted edge by not sending into it. The window field of every segment on a synchronized connection is
shifted left by the peer's scale before anything reads it, the window update, the duplicate-ACK test, zero-window
probing and `writable_bytes()`; the field of a SYN or SYN-ACK is taken as it is, and so is that of a SYN-ACK that carries
data, since the peer's shift is stored only once the SYN-ACK has been processed. A peer that did not offer scaling has a
shift of zero. `snd_wnd` was already 32 bits wide, so a window past 65535 lets `writable_bytes()` and the congestion window
decide.

**ACKs wait, with exceptions.** With `delayed_ack` zero, the default, an ordinary acknowledgement of in-order data
is queued and sent by `flush`, unless a segment carrying an ACK leaves first, so a request answered in the same
tick costs one segment. It goes at once for every second full-sized segment, a full-sized segment being the
connection's `payload_mss()`, the smaller of the two MSS less the timestamp option on a connection that carries it. A venue
that left Nagle on would stall behind a delayed ACK, and a client that answers ticks within the tick gains nothing
from one, which is why the delay is off by default. With `delayed_ack` set, at most 500 ms, the ACK of in-order
data waits instead on the connection's second wheel timer, counted from the first segment it covers and never
extended, until a segment carrying an ACK leaves, which cancels the timer, or two full-sized segments' worth of
bytes is unacknowledged, counted in bytes so that a stream of short segments is acknowledged as often as one of
full segments. Linux acknowledges once more than its estimate of the peer's segment size is unacknowledged
(`__tcp_ack_snd_check`), which follows short segments more closely still, and adapts its delay; Aloe's delay is one
fixed duration. The timer is armed only while a delayed ACK is pending, and never with the delay off. When it
fires the pure ACK goes at once, counted in `delayed_acks_sent` as well as `pure_acks_sent`; a refused one waits on
the ACK list for the `flush`. Only the ACK of in-order data is delayed: the handshake's ACK, a FIN's and a window
update stay where they were. A data segment that ends the delay while blocks or a duplicate SACK are owed leaves
the connection queued for the `flush`, which sends them on a pure ACK.

In both modes an ACK goes at once, before the next segment is processed: for a segment refused with an answer (a
duplicate below RCV.NXT, a segment out of window, with no room or older than `TS.Recent`, data after the peer's FIN or
past one remembered above a gap, a second FIN, a segment refused at the cap or for want of a node), through the limiter
when that segment occupies no sequence space or carries a SYN, while a segment without ACK is dropped unanswered; as a
challenge, through the limiter, for a segment the first checks challenge; for a segment above a gap, every one on a
connection without SACK and the first three since RCV.NXT last moved on a connection with it; for in-order data while
anything is held above it, and until RCV.NXT reaches the end of a segment above a gap that was refused or released for
room, except that such data on a segment with the peer's FIN is acknowledged by the FIN's ACK alone; and for a FIN the
connection is closing on. A refused immediate ACK stays queued for the next `flush`.

On a connection that uses SACK, three duplicates start the peer's fast retransmit and the blocks carry everything
else, so from the fourth segment above a gap on, until RCV.NXT moves, the answer is owed to the `flush` of the same
tick: one pure ACK per connection, with the blocks as they then stand. In-order progress resets the quota,
including progress through a joined run. This also covers a full sequence wrap between gaps. A burst of thirty segments behind one loss
costs four ACKs, not thirty, and the peer still learns everything within the tick. Linux sends three and batches
the rest on a timer of at most a millisecond (`__tcp_ack_snd_check`); the `flush` is the boundary a polling stack
already has. An answer that also acknowledges in-order data not yet acknowledged goes at once and is not one of
the three: it moves the peer's `snd_una`, so the peer does not count it as a duplicate, and three true duplicates
follow it. Linux counts it; Aloe departs because a sender that counts duplicates even with SACK, as Onload's does,
needs three true ones. On a connection without SACK every segment above a gap is answered at once, as Linux answers
them (`__tcp_ack_snd_check` sends at once when SACK is off): such a sender reads the duplicates themselves, the
third starting fast retransmit and each one, whether it inflates the window by a segment (RFC 5681 3.2) or, as Aloe's
and Linux's do, takes a segment out of what it counts in flight, letting it send new data while it recovers.

Except when the packet cap closes the window, the ACK sent at once for a segment above a gap, a duplicate
or any refused segment restates the edge already offered, whatever `consume` has freed since. RFC 5681 counts
an ACK as a duplicate only when its window equals the last one's, and Onload freezes the edge the same way.
The ACK owed to the `flush` is an ordinary
one and may move the edge. A restating ACK that leaves never puts a connection on the ACK list. When the connection was
already queued for the flush and its ordinary offer would move the edge, it stays queued and the flush sends that
update; otherwise the restating ACK does the queued ACK's work and nothing more leaves, so the peer is not handed an
identical ACK it would count. Like any segment that carries an ACK, a restating ACK also cancels a pending delayed ACK.
An ACK at once that the device refuses is retried by the `flush` as an ordinary ACK, which may move the edge, and the
count of three is taken when the answer is decided, not when it leaves: under device back-pressure a sender that counts
duplicates can see fewer than three.

**Ownership is logical state.** A passive open belongs to the stack until the handshake completes and `Accepted` hands
it to the application; one that fails before then is freed silently. A connection from `connect` is the caller's at
once. From `prepare` to `commit` (with any count, zero discards) or `release`, the prepared packet is the application's:
a `shutdown_write`, `abort`, received RST or time-out in between leaves the span writable, and the commit that follows drops the
packet, returns false, counts `commits_refused` and raises no retry hint, since the events already say why. A commit the
windows no longer cover raises a retry hint. Prepare again for the available credit. After
a terminal event, TCP drops the retransmission queue and returns the segments held above a gap to
the pool, and the in-order held segments stay readable until `release`, the owner's last call. The connection leaves the
flow table when it becomes `Closed`, by whatever path, so a segment for its four-tuple is one for no connection, reset
as such and counted in `dropped_no_connection`, and a SYN to a listener opens a new connection in a slot of its own
while the owner still holds this one: `table_size()` falls when the connection becomes `Closed`, and `slots_in_use()`
when its slot is freed.

What `release` does depends on where the close stands. Unread is what `unread()` holds; what is held above a gap and the
peer's FIN do not count, as in Linux.

| State at `release()`                         | Unread bytes | What happens                                                                            |
|----------------------------------------------|--------------|-----------------------------------------------------------------------------------------|
| `Closed`                                     | any          | The slot is freed.                                                                      |
| `TimeWait`                                   | any          | The stack takes the connection; the wait runs on and frees the slot at its end. No RST. |
| `FinWait1`, `FinWait2`, `Closing`, `LastAck` | none         | The stack takes the connection and finishes the close (the next notes). No RST.         |
| `FinWait1`, `FinWait2`, `Closing`, `LastAck` | some         | A RST, as `abort` sends it, counted in `release_resets_unread`, and the slot is freed.  |
| `Established`, `CloseWait`                   | any          | A RST, as `abort` sends it, and the slot is freed.                                      |
| `SynSent`                                    | any          | The slot is freed, with no RST, as `abort` sends none there.                            |

So a program calls `shutdown_write()` when it has nothing more to send, reads what it wants, and calls `release()` when it wants
nothing more. One that releases with bytes still unread while its close is under way, or on a connection still open
with no `shutdown_write()`, resets the connection, which is the truth: something was thrown away (RFC 1122 4.2.2.13, RFC 2525
2.17; Linux's `__tcp_close`). Whichever row applies, the handle is invalid after `release()`, and no event for the
connection is raised or delivered again.

**Optional last-flow cache.** By default the receiver looks up each segment in the flow table.
With `-DUSE_TCP_LAST_FLOW_CACHE=ON`, each receiver remembers a pointer to the last slot it found.
Storage stays fixed for the shard's lifetime. The slot must still be indexed and its current
remote address and both ports must match. On a hit the receiver uses the slot's stored base
hash, including when a SYN replaces a connection in TIME-WAIT. A miss takes the normal hash
and table lookup. Only a successful lookup replaces the pointer. Closing a connection clears
membership even when its owner keeps the handle. The option changes the receiver layout, so
rebuild all users of the stack together. Header prediction works with either setting.

**The table hashes on its own; placement chooses ports.** The flow table mixes a base hash into its own
bucket hash. When the card hashes IPv4 TCP tuples and its steering is predictable the base hash is the
card's RSS hash. Otherwise the table hashes the key in software. A connection must live on the shard whose
queue receives its segments. Inbound, the card has already chosen. When RSS is on and the key, table or a
hash type covering TCP is missing, `connect` returns `Unplaceable` on every queue, including queue 0.
With predictable steering, `connect` walks the ephemeral
range and takes the first free port whose replies the card's hash steers back to this queue. When the card
hashes addresses only, or steering is off, the port cannot change the queue: `connect` succeeds on the queue
the addresses select (queue 0 with steering off) and returns `Unplaceable` on every other, rather than open a
connection whose replies go elsewhere. With steering off that is every queue but 0, even with a free port:
every reply lands on queue 0. A port whose flow is in the table, a connection's in `TimeWait` among them, is skipped,
and with every port of the range in use or waiting `connect` answers `NoPort`.

**The terminal ACK goes before `Closed`.** If the last ACK of a close cannot reach the TX ring, the connection
keeps its state and `flush` retries the ACK. TX can also accept an ACK prompted by a duplicate FIN. On success
`connections_closed` counts the close. An owned connection raises `Closed` once. It has no final ACK deadline.
The first FIN closes the receive stream even while the connection stays in `FinWait2`. A second FIN cannot
advance RCV.NXT or raise `PeerClosed` again. A retransmission of the original FIN still draws an ACK.

**After release the final ACK has a deadline.** The life-cycle timer starts a one-shot grace period of
`tx_timeout` (1 s by default) once the connection is released, the peer's FIN is in, our FIN is acknowledged
and the final ACK still waits for TX. If the refusal happened while the application owned the connection,
the full interval starts at `release()`. If the peer closes later, the interval starts when only the ACK remains.
Another refused send, a retransmitted FIN or a missing neighbour cannot extend it.

If TX recovers in time, the close completes normally. On expiry the stack drops the pending ACK, increments
`released_final_ack_timeouts` and raises no event. In `FinWait2` and `Closing` it enters `TimeWait`, where a
retransmitted FIN can still draw an ACK and a full table can reclaim the slot. In `LastAck` the stack frees
the slot immediately. Neither expiry counts as a successful close.

**A queued control segment has a number before it goes.** `committed()` includes sequence space assigned to a
SYN or FIN, and `unacknowledged()` measures from SND.UNA to that committed edge. SND.NXT advances on successful
submission to the TX ring. The ACK ceiling, the bounds for ordinary SACK blocks, flight accounting and the
sequence on a RST use the submitted edge. A SYN waiting for ARP or a FIN waiting for the peer's window
leaves that edge where it was.

A pure ACK uses SND.NXT unless the peer has retracted its window behind data already sent. In that case
the ACK uses the peer's right edge, SND.UNA + SND.WND. At a zero window this is exactly the sequence the
peer expects. The peer can acknowledge replies while its reader stalls. SND.NXT and the flight stay intact.

**A released connection finishes its close.** A connection `release()` handed to the stack during its close is the same
block in the same slot, `owned()` false again, and it goes on as a full connection: its FIN and whatever data is
unacknowledged are resent by RACK, the tail probe and the RTO, a FIN that waits behind the peer's window leaves when the
window opens, zero-window probes go, and every segment meets the first checks of a synchronized connection, RFC 5961's
among them. At the release its pending events are cleared and it leaves the event list, an open preparation is
dropped, what it holds above a gap goes back to the pool with its SACK blocks, nothing being unread in order, and
keepalive stops; `connections_released` counts it. After it the connection raises no event and holds no packet of the
receive pool. Its handle is invalid by contract, so a test or a monitor reads it through `Stack::connection(index)`, and
`slots_in_use()` counts its slot. There are seven outcomes, each counted separately.

1. *The close completes*, counted in `connections_closed`. Once both FINs are acknowledged, `LastAck` frees the
   slot, while `FinWait2` and `Closing` enter TIME_WAIT.
2. *Data arrives before the peer's FIN*, in `FinWait1` or `FinWait2`: a segment past the ACK step that carries payload,
   or a FIN above RCV.NXT, is answered with `<SEQ=SEG.ACK><CTL=RST>`, RFC 793's reset built from the segment, and
   counted in `released_reset_on_data` (RFC 1122 4.2.2.13; Linux's `TCPAbortOnData`). The state is the one the ACK step
   left, so the segment that acknowledges our FIN and brings data resets too. A pure ACK and the FIN at RCV.NXT are not
   data, and once the peer's FIN has arrived, data past it is dropped and acknowledged as on an owned connection.
3. *The peer's FIN never comes.* In `FinWait2` the FIN-WAIT-2 timer runs from the later of the release and the ACK of
   our FIN, for `max(fin_wait2_timeout, 3.5 RTO)`, 60 seconds by default, Linux's `tcp_fin_time`. Nothing the peer
   sends but its FIN changes it. Expiry frees the slot and sends nothing, counted in `released_fin_wait2_timeouts`.
   A FIN that comes later finds no connection and is reset.
4. *The peer stops answering.* The smaller of `released_retries`, 8, and `data_retries`, 15, bounds submitted RTO
   resends and probe expiries since the last ACK of new data. At the peer's closed window each submitted resend
   and each probe expiry counts towards the cap, answered or not, where an owned
   connection the peer still answers is kept, as Linux keeps no orphan there (`tcp_retransmit_timer`). The user timeout
   applies as it does to an owned connection, and so do the ARP polls of a FIN whose next hop never answers,
   `unresolved_polls` of them. The slot is freed and nothing is sent, counted in `released_timed_out`.
5. *The peer resets it*, at one of the exact positions, counted in `released_reset`.
6. *The final ACK remains blocked* through `tx_timeout`, counted in `released_final_ack_timeouts`. The final ACK
   rule above determines whether to free the slot or enter TIME_WAIT.
7. *An ICMP error matches an outstanding transmission*. The connection ends silently and the slot is freed,
   counted in `released_unreachable`.

The retry cap, local send budgets, FIN-WAIT-2 timer and final ACK deadline bound the close. Each ACK of new
data clears the retry count. Nothing is queued after release, so at most `send_segments` data segments and the
FIN can extend the close. A closed window remains subject to the cap. In `TimeWait`, incoming segments can
restart the wait as described below. A full table can still take the oldest released wait.

**TIME_WAIT for the side that closes first.** An active close reaches `TimeWait` after both FINs are acknowledged
or the released connection's final ACK grace period expires. The last incoming segment can be the peer's FIN in
`FinWait2` or an ACK of our FIN in `Closing`. A FIN that also acknowledges ours in `FinWait1` passes through
`FinWait2` on the same segment. The side that closed second ends at `Closed` from `LastAck`, as RFC 9293 specifies.
`time_waits` counts the entry, an owned connection raises `Closed` once, and
the third timer is armed for `time_wait`, 60 seconds by default, Linux's `TCP_TIMEWAIT_LEN`. The protocol is over as at
`Closed`: the send timer and the delayed ACK's are unarmed, the retransmission queue is empty, nothing is held above a
gap, and the in-order packets stay readable until `release()`. The wait keeps what the block holds, the four-tuple and
its entry in the flow table, SND.NXT, RCV.NXT, the edge last offered and the timestamps; the limiter starts with no
stamp, as Linux's `tcp_time_wait` starts its timewait sock, so the wait's first limited answer always goes. The wait is
a state of the connection's own slot, and its owner sees it through `state()`.

A segment in `TimeWait` meets none of the first checks of a synchronized connection. It is taken step by step as
Linux's `tcp_timewait_state_process` takes it:

0. PAWS, when the connection uses timestamps, a RST held to it too unless TS.Recent was set at least 60 seconds ago; the
   verdict is remembered, not acted on yet.
1. A segment that passed PAWS, exactly at RCV.NXT, empty or a RST: a RST ends the wait, counted in `time_wait_reset`;
   anything else restarts the wait, moves TS.Recent and draws no answer.
2. A SYN with neither RST nor ACK that passed PAWS, whose sequence number is above RCV.NXT or, on a connection that uses
   timestamps, whose value is strictly newer than TS.Recent, may reopen the tuple at a listener (RFC 6191).
   The route, peer MSS, send node and slot must all pass admission first. A released wait can supply its own
   slot. An owned wait needs a separate slot for the new connection. Refusal leaves the old flow and deadline
   intact. On admission `time_wait_reopened` counts one and the new initial sequence number is the old SND.NXT
   plus 65537, or one if that sum wraps to zero.
3. Any other RST is dropped in silence.
4. Everything else, a FIN that comes again, data, an ACK out of place, a SYN that is not newer or found no listener,
   restarts the wait when it carries an ACK or failed PAWS, and is answered with `<SEQ=SND.NXT><ACK=RCV.NXT><CTL=ACK>`,
   the edge restated and the timestamps as any pure ACK states them: at once when it occupies sequence space, so a FIN
   that comes again is acknowledged every time, and through the limiter when it occupies none or carries a SYN.

The acknowledgement number is never read and no challenge ACK is sent; every segment but the SYN that step 2 takes
counts in `dropped_time_wait`. The wait ends by its timer, by step 1's RST or by step 2's SYN: a released connection's
slot is freed, and an owned connection becomes `Closed` and leaves the flow table with no second event, its slot and
its unread bytes the owner's until `release()`. In `TimeWait` `shutdown_write()` and `abort()` do nothing, and `release()` hands
the wait to the stack with no RST, whatever is unread. A wait holds its slot: when `connect` or a passive open finds no
free slot, it takes the slot of the released wait that has been the stack's longest, whose wait ends, counted in
`time_wait_taken`. The released waits are listed in the order they were handed to the stack in `TimeWait`, not by the
time each has spent there: a connection released during its close joins the list when it enters the wait, one released
in the wait at its release, and a restart does not move it, so one that entered the wait first and was released later
stands behind one that entered later and was released earlier. A connection the application still owns is never taken,
and with no released wait the open fails, `connect` with `TableFull` and a SYN to a listener dropped as
`dropped_table_full`; `released_in_time_wait()` counts the waits a full table can take.

**Hot paths are bounded.** Every operation after construction is `noexcept` and allocates nothing but packets
from IP's pool and nodes from the stack's two fixed pools. Events go through one function; the event, ACK, retry
and deferred-resend lists and the list of waits are intrusive in the connection, so raising, queueing and draining are
constant time.

**Compared with others.** Linux copies between socket buffers and user memory at both ends, and runs the stack in
the kernel behind system calls; its retransmit queue keeps each sent buffer and transmits a clone of it.
Seastar's native stack is also shard per core over DPDK, but owns the loop and exposes connections through
futures. TLDK, fd.io's DPDK TCP library, is the closest in shape: a library the application drives from its own
loop. Aloe keeps the received packets as the read buffer, lets the application write into the packet that leaves,
keeps that packet itself, lent, as the retransmission queue's entry, and leaves the loop to the program or to the
runtime written over the same bricks.

**What is still left out, and why.** Four parts of Linux loss recovery remain outside Aloe.
The [local netem comparison](../benchmarks/linux-tcp.md) measured bulk transfers under loss.
It did not isolate the effect of these mechanisms.
F-RTO (RFC 5682): a needless timeout is recognised by the echoed timestamp instead, on a connection that uses
timestamps, the default, as FreeBSD and VPP recognise it, and nobody but Linux ships F-RTO. Splitting an entry that a
SACK block covers in part: such a block marks nothing, the entries being the segments as they left, so part covers are
rare; a lent packet cannot be split in place, so a split would need a copy; and the cost of not splitting is bounded, a
needless resend that the peer reports and the undo gives back. Shrinking a window the application left unused (RFC 2861,
Linux's `tcp_cwnd_application_limited`): the restart after an idle RTO covers the idle case, and the rest is throughput
tuning for a bulk sender; the window no longer grows while unused in the first place. The fourth is Linux's habit of
recording the old target for the undo as at least three quarters of the old window (`tcp_current_ssthresh`), which is
not copied: the undo gives the policy back its state as the episode began, and `NewReno` takes the larger of the window
it has and the one it had, and of the two targets. Not built and not planned: receive-window auto-tuning, since the
window is what the configuration says from the handshake on; and Linux's timer for compressing the ACKs of out-of-order
arrivals and its adaptive delayed ACK, since the `flush` of the tick does the first job and the delay is one fixed
duration. Aloe closes the window at the packet cap instead of copying small held segments into fewer packets
as Linux's `tcp_collapse` does under memory pressure. The life cycle leaves out, on purpose:
a table of its own for TIME_WAIT, as Linux's `inet_timewait_sock`, since the wait lives in the connection's slot and a
client holds few connections, so a server whose closes fill the table is after phase 2; reusing a four-tuple in
`TimeWait` for `connect`, Linux's `tcp_tw_reuse`, which Linux allows on loopback alone by default; a FIN-WAIT-2 timer
for a connection its owner still holds, which Linux does not have either, keepalive being what ends one whose peer
vanished; a switch of keepalive per connection; `SO_LINGER` and Linux's `linger2`; a limit on released connections,
Linux's `tcp_max_orphans`, since the table bounds them and each ends by a timer; and a cap on the restarts of a wait. An
empty segment between the last ACK sent and RCV.NXT, an ACK the network delivered after the data that followed it, is
refused as out of the window and its answer limited, where Linux accepts it by testing against `rcv_wup`. The brick
makes no deployment or latency claim yet: the [tick-to-trade benchmark](../benchmarks/tick-to-trade.md) has a recorded
baseline; its reruns for loss recovery with SACK found the 64-byte tick 40 ns slower at p50 than before it, after the
cleanup of the tick path too, as the note on what an in-order ACK and a send cost says, and winning that back is work of
its own; its reruns for the first checks found the p50 unchanged, and the p99 too in the second, where the first's 50 ns
at p99 in its headline runs did not recur; its reruns with reliable send, with the receive side alone and with the life
cycle are owed, as its page says.

**What hardening is left.** The brick is hardened against a peer off the path: its initial sequence numbers and
timestamp offsets cannot be predicted, a RST resets only at an exact position, a SYN never ends a synchronized
connection, a forged data or FIN segment needs an acknowledgement inside a bounded range, and the answers all this
draws are limited per connection. Two defences of a server are not built. It has no SYN cookies, so a SYN flood fills
the fixed table until the half-open connections time out; and the flow table's software hash is unkeyed, so chosen
4-tuples can lengthen a probe, bounded by the fixed table. Both come after phase 2, since the first deployment is a
client, and the keyed hash will take `core`'s SipHash with a key drawn the same way. The limit on challenge ACKs is per
connection only: Linux has one across connections too, per network namespace, and ships it switched off. What the IP
brick trusts of ARP is the [net page](net.md)'s.

## Where the brick departs from the RFCs and from Linux

The RFCs are the specification, and where they leave a choice Aloe does what Linux does. Loss recovery, the first checks
of a segment and the life cycle depart from that in the places below; the other parts' departures are in their design
notes above (the handshake's window and RTO in the note on the retransmission timer, the user timeout's count, PAWS,
zero-window probing, the answers above a gap), and ARP's are on the [net page](net.md).

Departures decided against an RFC's text, each with who decided it (where Aloe follows Linux against the letter of an
RFC is a group of its own below):

- **The initial sequence number's clock counts 64 ns from the stack's own stamp** (RFC 6528 3, a timer of 4
  microseconds), a choice made when the brick was hardened: Linux's unit, which wraps the sequence space every 275
  seconds, taken from the stack's stamp because the brick reads no clock of its own.
- **A second tail probe before the first's verdict is known** (RFC 8985 7.3, `TLP_send_probe`, and 7.4.2), by the
  author's decision. RFC 8985's procedure sends no probe while `TLP.end_seq` is set, and Linux's `tcp_send_loss_probe`
  returns while `tlp_high_seq` is. A probe that rescued a lost lone order is acknowledged exactly at its end, which
  leaves its verdict open until a later segment is acknowledged; if that later segment is a second order and is lost
  too, the RFC and Linux give it no probe and it waits for the RTO, 200 ms and more. Aloe, when the probe's timer fires
  with the earlier probe's end acknowledged and its verdict open, closes that verdict as a loss repaired, with the cut
  the next ACK past its end would have brought, and sends the new probe, whose end and verdict replace the old. It keeps
  the limit 7.3 states, "no other previous loss probe still in flight", so that the sender has at most one segment in
  flight beyond the congestion window: a probe whose end is acknowledged is not in flight. It keeps 7.3's other
  condition too, a round-trip sample since the last probe, so it needs timestamps: the rescued order's ACK gives that
  sample only through its echo, and without timestamps the second order waits for the RTO as under the RFC. What changes
  is the moment of one congestion response, at the second probe instead of the ACK after it, and one more probe on the
  wire; a first probe that was in fact needless, whose duplicate report was lost or is late, is cut for as a loss, as
  the RFC's procedure would also cut it at the next ACK past its end. `tail_probes_early` counts each use, and
  `tail_probe_recoveries` counts it among the repaired losses.
- **Without SACK, what is in flight and what an ACK delivered follow Linux's emulation** (RFC 9937 6.2; Linux's
  `tcp_add_reno_sack`, `tcp_remove_reno_sacks`, `tcp_limit_reno_sacked`), by the author's decision. The RFC says a
  sender without SACK MUST subtract one segment per duplicate ACK of the whole episode from what is in flight, at most
  RecoverFS, and count an advance as delivering the change in SND.UNA less one segment per preceding duplicate. After a
  partial ACK that count subtracts again what the advance already took out of the flight, so it under-reads what is in
  flight, and what the next advance delivered, by the segments between the holes. Aloe takes the duplicates an advance
  covers out of the count, and counts the advance as delivering at least the segment that filled the hole, as Linux
  does, in bytes.
- **`recover` starts one below the initial sequence number** (RFC 6582 3.2), a choice made while building the brick.
  RFC 6582 starts it at the initial sequence number itself, and under its own test, `ack - 1 > recover`, the loss of a
  connection's first data segment would then never be admitted to recovery; one below admits it, as Linux admits it.
- **Keepalive is switched per stack, not per connection** (RFC 1122 4.2.3.6: "the application MUST be able to turn
  them on or off for each TCP connection"), by the author's decision: `keepalive_idle` applies to every connection of
  the stack, where Linux switches it per socket (`SO_KEEPALIVE`). A call on `Connection` that turned it on or off for
  one connection would be a small addition.
- **`keepalive_idle` has no default of two hours** (RFC 1122 4.2.3.6, Linux's `TCP_KEEPALIVE_TIME`), a choice made when
  the life cycle was built: the field is the switch, zero is off, and a deployment that turns keepalive on names its
  idle time.

Where an RFC leaves the choice and Aloe does not do what Linux does:

- **The lone segment's allowance is a setting**, `tail_probe_ack_delay`, 40 ms by default (RFC 8985 7.2, "MAY inflate
  the PTO"); Linux adds its minimum RTO, 200 ms (`tcp_schedule_loss_probe`), which puts a lone segment's probe at the
  RTO's moment. Before the first round-trip sample the allowance is added too, where the RFC's `TLP_calc_PTO` and Linux
  take the initial wait alone; no probe goes before a sample, so that wait only says when the timer gives way to the
  RTO.
- **No floor under the probe's wait or the reordering timer** beyond the wheel's tick; Linux adds 2 ms
  (`TCP_TIMEOUT_MIN_US`) to the probe for a flight of several and to `tcp_rack_mark_lost`'s wait.
- **A probe never carries new data** (RFC 8985 7.3: the sender "SHOULD transmit a previously unsent data segment, if one
  exists"): none exists, since the brick has no send buffer. A probe whose packet the device still holds is deferred and
  then copied, as every resend is; Linux skips it (`skb_still_in_host_queue`). One whose entry an ACK frees, a block
  reports, or a recovery or a timeout finds still held, or whose send is refused, was never a probe: pending until it
  leaves, it is counted, in flight and given a verdict only then.
- **A send does not replace a pending reordering timer**: the entries RACK left waiting keep their wait, which a send
  cannot settle; Linux's `tcp_schedule_loss_probe` replaces whatever timer is pending.
- **After an expiry of the probe's timer that sent no probe, the RTO keeps the moment it was last armed for**; Linux
  arms what is left of it counted from the head's last transmission (`tcp_rearm_rto`, `tcp_rto_delta_us`).
- **An expiry of the tail probe or of the reordering timer that falls on the user timeout's moment ends the
  connection**, and sends nothing; Linux reads the user timeout only at the RTO (`tcp_retransmit_timer`,
  `tcp_write_timeout`), so it sends the probe or the resend and times out at the RTO's expiry after it.
- **A reordering expiry in recovery lets one segment out**: the window in recovery becomes what is in flight plus a
  segment, so an expiry that marks the episode's next loss lets its resend go without waiting for an ACK; Linux's
  `tcp_rack_reo_timeout` steps nothing in recovery.
- **The ACK that shows reneging takes no step of the policy or of the rate reduction**; Linux returns from
  `tcp_fastretrans_alert` the same way and then still runs `tcp_cong_control`.
- **The policy hears no ACK in recovery, neither the one that ends it nor one whose undo ends it**; Linux's
  `tcp_cong_control` grows on either, its state being open by then. And **it hears the ACK that ends the loss state
  even when a new recovery begins on it**, and grows before the new episode sets its target, where Linux, finding the
  state in recovery, grows nothing.
- **An undo in the loss state opens a connection without SACK at once**, with `recover`, which the undo leaves where the
  episode set it, as the guard against duplicates its needless resends draw; Linux's `tcp_try_undo_loss` holds it in the
  loss state until the episode's data is acknowledged (`tcp_is_non_sack_preventing_reopen`).
- **In the loss state a duplicate ACK stands for nothing on a connection without SACK**; Linux counts it once new data
  was sent after the timeout, which its F-RTO sends (`tcp_process_loss`).
- **A duplicate report of the highest reported entry, when it was resent, counts as reordering**; Linux's
  `tcp_check_sack_reordering` counts one only below the highest sequence reported.
- **The undo records each resend's range** once it has left. Linux's `tcp_retransmit_skb` counts the attempt, even
  one the busy rule defers. A duplicate report must match a recorded range exactly. Linux counts the segments the
  report covers. A tail probe counts while in flight, where `tcp_init_undo` counts it while its verdict is open.
  The probe's own duplicate report settles an open verdict without counting towards undo of an earlier reduction.
- **The rule on growth records the most in flight in the round**, `in_flight()`; Linux's `tcp_cwnd_validate` records
  everything outstanding, reported segments included (`packets_out`).
- **A round-trip sample is taken from the echo of a partial ACK that frees no whole entry**; Linux takes none there,
  since `tcp_clean_rtx_queue` sets no `FLAG_DATA_ACKED` for it, so an RTO after such an ACK can fall a tick away from
  Linux's.
- **RACK's minimum round trip is kept over two windows of 300 s**, coarser than Linux's filter over three estimates
  (`minmax_running_min`), and takes every sample as it is, where Linux's `tcp_update_rtt_min` passes over one a delayed
  ACK may have stretched; RFC 8985 leaves the filter open.
- **Under `NoCongestionControl` nothing holds back what a timeout marked**: the window is unbounded, so the next ACK of
  any kind after the expiry sends every marked entry at once. Linux has no such policy: its window after a timeout is
  one segment whatever the congestion control.
- **A peer whose MSS is below the floor is refused**, by the author's decision, which keeps the roadmap's text: Linux
  raises such an MSS to `tcp_min_snd_mss` and goes on (`__tcp_mtu_to_mss`), sending segments larger than the peer said
  it accepts. The note on the floor says what each open does.
- **Resends into the peer's zero window are bounded by a count of unanswered expiries**, `data_retries` in a row with no
  acceptable ACK between them, a choice made when the brick was hardened (RFC 9293's MUST-37 asks only that the
  connection stay open while the peer answers); Linux bounds them by time, 240 seconds since the last ACK it accepted
  and since the resends began (`tcp_rtx_probe0_timed_out`).
- **The RST position at the end of what is held reads the highest range held**, a choice made when the brick was
  hardened: Linux reads the up-to-four blocks it is reporting (`tcp_validate_incoming`), so with more than four ranges
  held the two can differ. A peer resets from its SND.NXT, which is the end of the highest range held whether or not
  that range was among the blocks last reported.
- **The key of the initial sequence numbers is drawn once per stack**, so once per shard and process, a choice made
  when the brick was hardened; Linux draws its `net_secret` once per boot. A flow keeps one shard, and so one key, while
  the card's steering stays as it is.
- **`TimeWait` is a state of the connection's own slot**, by the author's decision, which its owner reads through
  `state()`; Linux's socket reads CLOSE at once and a separate timewait sock keeps the four-tuple (`tcp_time_wait`).
- **`release()` without `shutdown_write()` resets**, by the author's decision: Linux's `close(2)` on an established socket with
  nothing unread sends a FIN. Aloe's two calls, `shutdown_write()` then `release()`, are that, and `release()` alone on an
  established connection aborts it, with `abort()`'s RST, and frees the slot at once.
- **At a full table the released wait that has been the stack's longest gives way**, by the author's decision; Linux
  instead skips TIME_WAIT altogether for a closing connection once `tcp_max_tw_buckets` are in use (`inet_twsk_alloc`).
- **A released connection in `FinWait2` keeps the first checks of a synchronized connection**, a choice made when the
  life cycle was built: Linux's timewait sock of substate FIN_WAIT2 ends on any RST inside the window and answers a SYN
  with a RST (`tcp_timewait_state_process`); here a RST resets only at an exact position and a SYN is challenged, as on
  every other connection.
- **A released connection's cap counts submitted RTO resends and probe expiries** (`released_retries`).
  Linux compares the time since the first transmission with a model of `tcp_orphan_retries` retries, 102.2
  seconds from a 200 ms RTO, and gives up at once when the RTO has reached its maximum (`retransmits_timed_out`).
- **A released connection drops what it held above a gap, and its SACK blocks**; Linux's orphan keeps its out-of-order
  queue, since `__tcp_close` frees only `sk_receive_queue`. No SACK block is reported after the release, and a RST at
  the end of what was held is challenged like any other inside the window.
- **A released connection retries its final ACK for up to `tx_timeout`.** Linux sends it once and moves on.
  During the grace period the connection retains its slot. After an active close, TIME_WAIT can answer a
  retransmitted FIN even if the original ACK never left.
- **The FIN-WAIT-2 wait is one timer of `max(fin_wait2_timeout, 3.5 RTO)`**; Linux, with `tcp_fin_timeout` above 60
  seconds, splits it between its keepalive timer and a timewait sock (`tcp_keepalive_timer`). At 60 seconds and below
  the two agree.
- **A SYN in `TimeWait` that would open a connection but finds no listener is answered through the limiter**, as the
  wait answers every SYN; Linux's `tcp_v4_rcv` answers each one through `tcp_v4_timewait_ack`, since the `TCP_TW_SYN`
  case returns before the limit is read.
- **A keepalive probe the pool could not supply is not counted as unanswered** and goes again after the smaller of
  500 ms and `keepalive_interval`, as one the device refused does; Linux does that for the device's refusal only, after
  500 ms, its interval being whole seconds, and counts a probe it could not allocate as sent (`tcp_write_wakeup`
  returning -1). So while every probe is refused by the pool or the device, keepalive does not end the connection. A
  probe that finds no next hop counts as unanswered, as in Linux, which hands it to the unresolved neighbour's queue.
  And **the count of unanswered probes stops at 255**, where Linux's `icsk_probes_out` wraps.

Where an RFC is definite and Linux differs, Aloe follows the RFC:

- **The rate reduction's proportional part divides by the flight recorded on entry** (RFC 9937 6.2, RecoverFS); Linux's
  `tcp_cwnd_reduction` divides by the window it had.
- **The target on congestion is half of the flight** (RFC 5681 3.1, equation 4), at least two segments; Linux's reno
  halves the window (`tcp_reno_ssthresh`). This is what leaves an application-limited flow two segments after a
  recovery or a repaired probe.
- **The flight that target is computed from at the start of a recovery leaves out what was sent beyond the policy's
  window** (RFC 5681 3.2: data sent by limited transmit "MUST NOT be included"); Linux halves its window instead.
- **A connection without SACK guards the entry to recovery by `recover`** (RFC 6582 3.2): the third duplicate begins
  recovery only when `ack - 1 > recover`, to the byte; Linux holds its recovery state until something above its mark is
  acknowledged, to the same end. Where `recover` starts is in the first group above.
- **A plain duplicate ACK closes a probe's verdict as needless only when it carries no SACK option** (RFC 8985 7.4.2,
  "a DupAck without any SACK option"); Linux's test is that no block newly reported data, so a duplicate that repeats
  old blocks closes the verdict there and leaves it open here. Neither needs data in flight, as RFC 5681's duplicate
  ACK does: a lone segment's probe leaves nothing in flight once its end is acknowledged.
- **The acknowledgement of a segment the window refuses is read** (RFC 9293 3.10.7.4: "special allowance should be made
  to accept valid ACKs, URGs, and RSTs"), the roadmap's item: the *no room* outcome of the first checks. Linux drops
  such a segment whole, its acknowledgement with it, unless its receive queue is empty (`tcp_sequence`), so a peer that
  sends into a closed window while it acknowledges what it got leaves Linux's retransmission timer to fire for segments
  it has.
- **Payload at RCV.NXT that runs past the edge is cut there and the rest taken** (RFC 9293 3.10.7.4: "the part of the
  segment that lies outside the window" is trimmed off), with the FIN behind it, and acknowledged at once; Linux queues
  such a segment whole when its memory allows, and Aloe's slots and its creeping edge make the cut the safer answer.
- **A RST below RCV.NXT is dropped in silence** (RFC 5961 3.2), a choice made when the brick was hardened; Linux, whose
  left edge is the last ACK it sent (`rcv_wup`), challenges one between that and RCV.NXT.
- **A pure ACK below RCV.NXT that fails PAWS is answered, through the limiter** (RFC 7323 5.3: send an acknowledgement
  and drop the segment), a choice made when the brick was hardened; Linux's `tcp_disordered_ack_check` drops it in
  silence.

Where Aloe follows Linux against the letter of RFC 8985:

- **The timeout marks with a reordering window of zero**: the head, and every other entry sent at least RACK's round
  trip ago (`tcp_timeout_mark_lost`); RFC 8985 6.3's `RACK_mark_losses_on_RTO` adds the reordering window.
- **RACK's round trip is that of the last entry in the ACK's walk**, which goes in sequence order, as Linux calls
  `tcp_rack_advance`; the RFC takes the entries in the order they were sent, so its round trip is the most recently
  sent one's.
- **The reordering window grows on a duplicate report only once reordering was seen** (Linux's `tcp_dsack_seen`); the
  RFC's pseudocode grows it on any.
- **Reordering is recorded at an undo by the echo only on a partial ACK** (`tcp_try_undo_partial`), not at the ACK that
  ends recovery (`tcp_try_undo_recovery`); the note on RACK above says what that costs an isolated flight.

Where Aloe follows Linux against the letter of RFC 5961 and RFC 9293, each a choice made when the brick was hardened:

- **A RST resets at two positions besides RCV.NXT** (RFC 5961 3.2): RCV.NXT - 1 in `CloseWait`, `Closing` or `LastAck`,
  since macOS resets with its FIN's number, and, on a connection that uses SACK, the end of the highest range held above
  a gap, where a peer whose earlier segments were lost resets from (`tcp_validate_incoming`, `tcp_reset_check`). Both
  are exact numbers, and the second is set only by a segment whose ACK passed the bound on old ACKs.
- **The throttle is one answer per interval per connection** (RFC 5961 7, a count per window of seconds in its
  example): one stamp shared by every limited answer, and 500 ms (`__tcp_oow_rate_limited`, `tcp_invalid_ratelimit`).
- **An empty segment exactly at the offered edge is acceptable** (RFC 9293 3.10.7.4, whose test stops below it): a peer
  that filled the window above a hole sends its ACKs and its RST from there (`tcp_sequence`).
- **In `SynReceived` any RST in the window resets** (RFC 5961 3.2, which asks for the exact position in every state but
  SYN-SENT): a stray RST would otherwise hold the half-open slot through the SYN-ACK's retries (`tcp_check_req`,
  `embryonic_reset`); one whose ACK is not of the SYN-ACK is dropped in silence, as Linux's listener drops it.
- **A FIN's number is not held against the offered edge** (RFC 9293 3.10.7.4, which holds every number against the
  window and accepts nothing that occupies sequence space at a zero window): a FIN may stand one past the edge, and a
  bare FIN at RCV.NXT is taken at a zero window, for stacks that resend one forever there (`tcp_sequence`,
  `tcp_data_queue`).

Where Aloe follows Linux against the letter of an RFC in `TimeWait`, each a choice made when the life cycle was built,
`TimeWait`'s segment rules being Linux's `tcp_timewait_state_process` as it stands:

- **TIME_WAIT lasts 60 seconds** by default, `time_wait` (RFC 9293 3.6, MUST-13: 2 MSL, four minutes); Linux's
  `TCP_TIMEWAIT_LEN`, a constant.
- **A RST exactly at RCV.NXT ends the wait** (RFC 1337 recommends ignoring every RST in TIME-WAIT); Linux's
  `tcp_rfc1337` is off by default.
- **A RST anywhere else in the window is dropped in silence, and no acknowledgement number is read** (RFC 9293
  3.10.7.4 applies RFC 5961's challenge in TIME-WAIT too); Linux checks a RST's position, as here, but sends no
  challenge and reads no acknowledgement number.
- **A RST is held to PAWS unless TS.Recent was set at least 60 seconds ago** (RFC 7323 5.2: a RST "MUST NOT be
  subjected to the PAWS check"), as Linux's `tcp_paws_reject` holds it, so an old RST cannot end the wait.
- **A SYN that is not newer is answered with an ACK** (RFC 6191 drops it in silence), as Linux answers it; and **on a
  connection that did not use timestamps the sequence number alone decides**, where RFC 6191 honours any SYN whose new
  connection would use them.
- **The wait is restarted by more than a FIN that comes again** (RFC 9293 restarts it for that alone): by an empty
  segment at RCV.NXT, and by any other segment that carries an ACK or fails PAWS, as Linux restarts it.
- **The new connection's initial sequence number is the old SND.NXT + 65535 + 2**, not the generator's (RFC 1122
  4.2.2.13 asks only that it be larger than any the old connection used), Linux's `tw_snd_nxt + 65535 + 2`.
- **A SYN taken in the wait does not return the connection to TIME-WAIT should it prove an old duplicate** (RFC 1122
  4.2.2.13, rule 2); Linux does not either, and says so in its source.

And where the RFCs say nothing, one rule of Linux's: **a round-trip sample from a timestamp echo of zero ticks counts
as one tick, 1 ms** (`tcp_rtt_tsopt_us`). The clock cannot tell a round trip under a millisecond from none, and a zero
through RACK's minimum would hold the reordering window at zero for five minutes on the fastest paths.

Not built, where Linux has them: F-RTO (RFC 5682), shrinking a window the application left unused (RFC 2861), and
recording the old target for the undo as at least three quarters of the old window (`tcp_current_ssthresh`); the note on
what is left out says why the first two wait, and what the undo restores in place of the third.
