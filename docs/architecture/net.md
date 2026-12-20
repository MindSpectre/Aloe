# Net Module

The net module (`common/net/`) handles IPv4, ARP and ICMP over one device queue. One object per shard
sits between the [loop](loop.md)'s `ShardQueue` and the transports. It answers ARP and ping, sorts incoming
IPv4 datagrams by transport and collects ICMP errors. To send a segment it finds the route, looks up the
next hop's MAC in a static table or through ARP, writes the headers and hands the frame to the queue.
For a transport that keeps its packets, it builds the headers once and finishes and lends each frame
built from them. Everything is reached through the umbrella
`#include <aloe/net>` (`export/aloe/net`), and targets link `Aloe::Common::Net`. It depends on
[`loop`](loop.md), [`device`](device.md), [`wire`](wire.md) and [`core`](core.md), and not on [`execution`](execution.md) or
[`log`](log.md): no header
here names the asynchronous model, logs, or reads a clock.

## Key types

- **`aloe::net::Ipv4<Device, NeighboursT = net::Neighbours, CollectIcmpErrors = collect_icmp_errors_by_default>`** -- the brick, over a device and a neighbour policy.
  Constructed from a `loop::ShardQueue<Device>&`, an `Ipv4Config` and the policy's configuration,
  `NeighboursT::Config`, which it validates; with no neighbour configuration a static brick has an empty table and a
  learning one the defaults. `process(burst, now)` consumes a burst: ARP and echo are answered,
  junk is dropped and counted, and the IPv4 datagrams for the transports are parsed into their lists. Every
  slot of the burst is empty afterwards. `received(protocol)` lists TCP or UDP datagrams and `errors()`
  lists ICMP errors for both protocols. The lists stay valid until the next `process`.
  `allocate()` gives a packet with room for both headers.
  `send(packet, request, now)` routes it, prepends the headers, fills the checksums and queues it, or
  returns a `SendError` and hands the packet back exactly as it was. For a transport that keeps its packets,
  `prebuild(destination, protocol, now)` returns the link and network headers to a destination as a `Prebuilt`, the
  brick's `Ipv4Prebuilt`, and `send_frame(packet, request, now)` finishes a frame built from them, lends the packet to
  the device and transmits the loan, leaving the packet with the caller; `stale(prebuilt, now)` says whether headers
  built earlier must be built again before the next frame. `learns_neighbours` is the policy's constant, true for a
  brick that resolves on the wire: the one name through which `tcp` and the runtime see the mode. Nothing here
  blocks, throws after construction, or allocates anything but packets after construction.
  **Transport access:** `Device` is the template parameter, `queue()` is the shard queue the brick was built
  over (its index, steering, ring and device), and `next_hop(destination)` answers the route question with no
  side effect: the destination on the subnet, the gateway off it, nothing with no gateway, and, on a static brick,
  nothing for a hop outside its table. `send` decides through the same call, and a transport asks it before
  committing resources, so a connect to an unroutable peer takes no slot. `resolves_neighbours()` says whether any
  unicast next hop can have a MAC: always on a learning brick, and on a static one when its table holds an entry; a
  `tcp::Stack` refuses a brick that answers false.
  **The learning brick's members**, which a static brick does not have: `resolved()`, the mappings ARP frames gave in
  the last `process`, a list valid until the next one; `resolve(next_hop, now)`, `learn(address, mac, now)` and
  `apply_resolution(address, mac, now)`, the ways into the learned table from outside: the first asks, the second is
  the program's seed, and the third takes a resolution another shard reported; and `generation()`, the learned table's
  count of MAC changes. `learn` answers what it did, an `ArpCache::Taught`: `Created` or `Updated` when it stored the
  mapping, and `Full` for a new address the table has no slot for.
  `LearnedNeighboursConfig::report_unsolicited_replies` (off by default) lets a shard report a reply addressed to
  us or a gratuitous request from a host on the subnet in `resolved()` even when it has no entry for the sender.
  The loop can then forward the mapping to a sibling that has the entry.
- **`aloe::net::StaticNeighbours`**, **`LearnedNeighbours`**, **`Neighbours`**, **`IsNeighbours`** -- the two
  neighbour policies, the default and the concept, in `ipv4_neighbours.hpp`. `StaticNeighbours` is a table from the
  configuration, frozen; `LearnedNeighbours` resolves on the wire and keeps what it learned until it expires. Each
  names its configuration (`Config`), what tells a built template's age (`Validity`), the brick's neighbour part for a
  device (`Part`) and whether the brick learns (`learns`). `Neighbours` is `StaticNeighbours`, or `LearnedNeighbours`
  in a build configured with `-DUSE_STATIC_ARP=OFF`, and is what `Ipv4<Device>` takes when its type names no policy.
- **`aloe::net::Ipv4Datagram<Packet>`** -- one received datagram for a transport: the whole frame as a packet
  the transport moves out to keep, the two addresses, the protocol, the header offsets, the L4 length from
  the IPv4 total length, and the device's L4 checksum verdict. `l4()` is the segment.
- **`aloe::net::Ipv4Error`** carries the ICMP type, code and next-hop MTU, the reporter's address,
  and the quoted destination, protocol, IPv4 identification, total length and first eight transport bytes.
  The brick copies those values
  and releases the packet. A loop can pass a copy to another queue.
- **`aloe::net::Ipv4Config`** -- what every brick is built with, whichever its neighbours: the address and prefix,
  an optional gateway, the TTL and the burst capacity the lists are sized to; see [Configuration](#configuration).
  **`StaticNeighboursConfig`** (`StaticNeighbours::Config`) is the static table's entries and nothing else;
  **`LearnedNeighboursConfig`** (`LearnedNeighbours::Config`) is the learned table's capacity and timings and the
  switch for reporting replies a sibling shard solicited. The same configurations go to every shard.
- **`aloe::net::SendRequest`**, **`SendError`** -- the destination, the protocol and which L4 checksum to
  fill; `NoRoute` (off the subnet with no gateway, or, on a static brick, a next hop outside its table),
  `Unresolved` (on a learning brick: a request is on its way, or the learned table is full), `Oversized` or
  `Refused`. A static brick never returns `Unresolved`.
- **`aloe::net::Ipv4Prebuilt<ValidityT>`**, **`StaticValidity`**, **`LearnedValidity`** -- the 34 bytes of an
  Ethernet and an IPv4 header to one destination, with the IPv4 total length, identification and checksum zero, and
  the policy's `Validity`, what tells their age, which the brick reads in `stale`. A static brick's is
  `StaticValidity`, empty, so its template is the headers alone; a learning brick's is `LearnedValidity`:
  `valid_until`, the stamp from which they should be built again, and `generation`, the learned table's generation
  when they were built. `Ipv4::Prebuilt` names the brick's own.
- **`aloe::net::ArpResolution`** -- an address and a MAC: an entry of the static table, and what a learning brick's
  `resolved()` reports for the loop to forward to the other shards.
- **`aloe::net::ArpCache`** -- the learning brick's per-shard table of IPv4 address to MAC: a fixed open-addressing
  table of learned entries, aged lazily against the stamp the caller passes: reachable, then stale with a background
  refresh, then expired. `lookup` creates an entry for an absent address, `update` takes a frame's mapping and
  creates none, `admit` takes a request for our address and creates a provisional entry, and `seed` takes the
  program's; `confirmed(address)` is a reachable entry's confirmation stamp, and
  `generation()` counts the changes to entries' MACs. A static brick has none.
- **`aloe::net::Ipv4Counters`** -- what happened, one counter per drop reason and per send error, among them
  `dropped_arp_static_conflict`, an ARP frame that contradicted a static brick's entry, and `arp_table_full`, a lookup
  or seed of a new address that found the learned table full. One struct for both bricks: a counter a brick never
  moves reads zero (see [the design notes](#design-notes)).
- **The wire formats** -- `EthernetHeader`, `ArpPacket`, `Ipv4Header`, `IcmpHeader` and the addresses
  are the [wire](wire.md) module's; the brick reads and writes them and holds none of its own.

## Usage

The hand-written loop that answers ARP and ping on one queue of a DPDK port, as
`examples/ping_responder/ping_responder.cpp` has it with `--learn-arp`. A tap interface's MAC is new on every run, so
the brick names the learning policy:

```cpp
#include <aloe/ethdev>
#include <aloe/loop>
#include <aloe/net>

using Ip = aloe::net::Ipv4<aloe::ethdev::Port, aloe::net::LearnedNeighbours>;

aloe::ethdev::Port port{{.name = "net_tap0", .queues = 1}};
aloe::loop::ShardQueueCounters counters;
aloe::loop::ShardQueue<aloe::ethdev::Port> queue{port, 0, 64, counters};
Ip ip{queue, {.address = {10, 77, 0, 2}, .prefix = 24, .gateway = {{10, 77, 0, 1}}}};  // the learned table's defaults
std::vector<aloe::ethdev::Packet> burst(64);

aloe::core::calibrate_clock();
std::ignore = ip.resolve(*ip.gateway(), aloe::core::Clock::now());  // ask for the router's MAC now
std::ignore = queue.flush();

while (running) {
    const auto now             = aloe::core::Clock::now();
    const std::size_t received = queue.receive(burst);
    ip.process(std::span{burst}.first(received), now);   // ARP and ping answered in here; nothing else to do yet
    std::ignore = queue.flush();
}
```

A deployment that knows its router builds a static brick instead, the default policy, and names the router in its
table, as the gateway requires: the brick then sends no ARP request and learns from no frame, answers only requests
for its own address, and a next hop outside the table is `NoRoute`. The loop is the same, less the `resolve`, which a
static brick does not have:

```cpp
using Ip = aloe::net::Ipv4<aloe::ethdev::Port, aloe::net::StaticNeighbours>;

Ip ip{queue,
      {.address = {192, 168, 1, 50}, .prefix = 24, .gateway = {{192, 168, 1, 1}}},
      {.entries = {{.address = {192, 168, 1, 1}, .mac = router_mac}}}};
```

On one queue the loop hands incoming segments to [TCP](tcp.md) first and ICMP errors second.
An acknowledgement in the same burst can therefore retire a quoted segment before TCP examines the report.

```cpp
aloe::tcp::Stack<Ip> tcp{ip, wheel, tcp_config};

ip.process(std::span{burst}.first(received), now);
tcp.process(ip.received(aloe::wire::Ipv4Protocol::Tcp), now);
tcp.process_errors(ip.errors(), now);
// udp.process(ip.received(aloe::wire::Ipv4Protocol::Udp), now);   // once UDP lands
```

With several queues, the outer addresses can steer an ICMP report to a different queue from the
connection. For each TCP error, use `tcp.error_queue(error)` to find the owner and have that shard
call `tcp.apply_error(error, now)`. An empty queue prediction means the owner is unknown. The
[runtime](runtime.md) checks the local table first and forwards a miss to siblings within its budget.

A transport sends by appending its segment to a packet from `allocate()`, with the checksum field zero,
and asking the brick to fill it:

```cpp
auto packet = ip.allocate();
// append the UDP header and payload to *packet ...
const auto sent = ip.send(std::move(*packet), {.destination = peer, .protocol = aloe::wire::Ipv4Protocol::Udp,
                                                .checksum = aloe::device::L4Checksum::Udp}, now);
if (!sent) {
    // sent.error(): NoRoute, Unresolved (learning: a request is out, retry later), Oversized, Refused. The packet is
    // yours again.
}
```

A transport that keeps its packets, as TCP keeps each segment until it is acknowledged, builds the headers
once and sends every frame built from them by reference:

```cpp
auto built = ip.prebuild(peer, aloe::wire::Ipv4Protocol::Tcp, now);
if (!built) {
    // NoRoute, or, on a learning brick, Unresolved (a request is out: retry later), as send fails.
}
// frame: a packet from allocate() holding built->headers, then the segment with its checksum field zero ...
const auto sent = ip.send_frame(frame, {.destination = peer, .protocol = aloe::wire::Ipv4Protocol::Tcp,
                                        .checksum = aloe::device::L4Checksum::Tcp}, now);
// Either way the packet is still yours: lent to the device on success, to be sent again once !frame.lent().
if (ip.stale(*built, now)) {
    built = ip.prebuild(peer, aloe::wire::Ipv4Protocol::Tcp, now);  // before the next frame
}
```

The holder asks the brick, never the template's fields: a static brick answers false at any stamp, and a learning one
compares the template's validity with the stamp and its table's generation.

## Configuration

The `Ipv4` constructor validates `Ipv4Config` and then the policy's configuration, and throws `std::invalid_argument`
for one it cannot run. Each brick reads its own policy's configuration and has no field of the other's.

`Ipv4Config`, for both bricks:

| Field                 | Default | Meaning                                                                          | Refused when                                                            |
|-----------------------|---------|----------------------------------------------------------------------------------|-------------------------------------------------------------------------|
| `address`, `prefix`   | -, 24   | The brick's address and its subnet.                                              | the address is not a unicast host on its subnet; the prefix is above 32 |
| `gateway`             | none    | The next hop off the subnet; without one an off-subnet destination is `NoRoute`. | off the subnet, or not another unicast host                             |
| `ttl`                 | 64      | The TTL of every datagram sent.                                                  | zero                                                                    |
| `burst_capacity`      | 64      | The most packets one `process` takes, which sizes the lists.                     | zero                                                                    |

`StaticNeighbours::Config`, `StaticNeighboursConfig`:

| Field     | Default | Meaning                                                                       | Refused when                                                                                                                                     |
|-----------|---------|-------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------|
| `entries` | empty   | The static table: neighbours used without any ARP frame, and never changed.   | an address that is not another unicast host on the subnet, a zero or group MAC, an address twice, or no entry for `Ipv4Config::gateway` when set |

An empty table is accepted: an echo responder needs no neighbour.

`LearnedNeighbours::Config`, `LearnedNeighboursConfig`:

| Field                        | Default | Meaning                                                                                                         | Refused when                                                                     |
|------------------------------|---------|-----------------------------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------|
| `capacity`                   | 256     | The learned entries held at most.                                                                               | zero, or above 2^30                                                              |
| `reachable`                  | 60 s    | A learned MAC is used this long after its confirmation with no refresh; after it, one refresh per interval.     | not positive, not below `expire`, or above a quarter of `core::Duration`'s range |
| `expire`                     | 120 s   | A learned address is unresolved again this long after its confirmation.                                         | above a quarter of `core::Duration`'s range                                      |
| `request_interval`           | 1 s     | At most one request per entry per interval; an entry asked about and never answered gives its slot up after it. | not positive, or above a quarter of `core::Duration`'s range                     |
| `report_unsolicited_replies` | false   | Report replies to us and gratuitous requests from local hosts even for addresses absent from the table.        | never                                                                            |

There is no switch for learning: the policy is the switch. No value of the timeouts disables the expiry: a learned
entry always ages out. The upper bounds keep every stamp the table computes from an entry's confirmation from
overflowing.

## Design notes

**IPv4 in a folder of its own.** The brick, its four parts and the ARP cache live under `ipv4/`, and a type that
is IPv4's alone says so in its name: `Ipv4Datagram`, `Ipv4Prebuilt`, `Ipv4Config`, `Ipv4Counters`. `SendRequest`
and `SendError` are what a transport is written against and carry no prefix. An IPv6 brick would sit beside
`ipv4/` in the same module.

**Four parts behind one façade.** `net::Ipv4` is the brick's public face and the owner of its config and counters; what it does is four classes in `net::detail`, each in its own header under `ipv4/stack/detail/`: `Routing` (the subnet, the gateway and the broadcast rules, as route questions with no side effect), the neighbour part the policy names, `StaticArp` or `LearnedArp` (the table and what it does with an ARP frame; it reaches the queue alone), `Output` (`send`, `prebuild`, `send_frame`, the headers and checksums in one place and the identification counter; it routes through `Routing` and resolves through the neighbour part) and `Input` (the frame sorted by ethertype, the IPv4 checks, delivery into one list per transport, the ICMP error list, the echo reply built in its own packet and framed by `Output`, as `send` frames a datagram once the hop is known). `Output` and `Input` are templates over the part. The dependency runs one way, input to output to the neighbour part, read off the includes. The counters are one struct every part writes through a reference, so a reader of `Ipv4Counters` sees the whole brick.

**Neighbours are a policy, and the two parts share no table.** How a next hop gets its MAC is a type parameter of
the brick, as the congestion control is of `tcp::Stack`: `Ipv4<Device, StaticNeighbours>` holds a frozen table and
`Ipv4<Device, LearnedNeighbours>` the learned one, each in a class of its own with only its own state. The brick
holds one part and calls the members both have: the start of a burst, an ARP frame, whether a hop may be reached,
its MAC, whether any hop can be resolved, a template's validity and whether it is stale. Where a step exists in one
mode only, the part of the other answers a constant: the static part's start of a burst does nothing and its
staleness is always no, and the learning part may reach any hop and can always resolve one. Nothing in `net` tests the
mode; the members of `Ipv4` that belong to learning, `resolved`, `resolve`, `learn`, `apply_resolution` and
`generation`, are constrained on the policy and do not exist on a static brick, so a program that calls one stops
compiling there rather than calling something that does nothing. What both parts do with an ARP frame before their
tables are asked is written once, in `ipv4_arp_frames.hpp`: the parse, the conflict with our own address, the refusal
of a request from a group sender MAC, and the reply to a request for our address. A program that names only the static
policy has no ARP request code in its binary.

One brick never holds both tables. A static router beside learned peers is not a deployment the brick supports: a
learning deployment that wants a neighbour known from the start seeds it with `learn`, and that entry ages like any
other, refreshed by the brick's own requests while it is in use.

The build option `USE_STATIC_ARP`, on by default, picks which policy `net::Neighbours`, the default parameter, names,
so code written over the common surface (`tcp`, the runtime, a program's loop) switches by reconfiguring. Nothing in
the repository relies on it: every test, fixture, example and the benchmark names its policy or is generic over it,
and both bricks are built and tested in every preset. Functions and templates over `Ipv4<Device>` compiled with
different settings name different types and fail at link time.

**The loop dispatches the lists.** The brick reserves room for `burst_capacity` datagrams per transport
and as many error values at construction. Each `process` clears the lists even when its burst is empty.
The caller chooses which transport reads each list.

**ICMP reports.** The third template parameter, `CollectIcmpErrors`, defaults to
`net::collect_icmp_errors_by_default`. The build sets it to true for `DEFAULT_ICMP_ERROR_POLICY=FAIL_FAST`
and false for `IGNORE`. Setting it to false omits the quote parser and report buffer for both TCP
and UDP. `errors()` then returns an empty span. Echo requests still receive replies.
The TCP runtime sets this parameter from its selected ICMP policy.

The brick checks the ICMP checksum in software. A destination unreachable, time
exceeded or parameter problem message must address our unicast IP. The [wire parser](wire.md) checks
the code and quote. The quoted datagram must carry our source IP, have fragment offset zero and name TCP or UDP.
The brick counts an accepted report in `icmp_errors` and a report that fails those checks in
`dropped_icmp_error`. A bad checksum counts as `dropped_bad_checksum`. Redirect and source quench
still count as `dropped_icmp`. Echo requests remain the only ICMP messages the brick answers.

The reporter can be a router or the destination itself. Its address is unauthenticated. IP leaves the
quoted ports and sequence number to the transport. TCP checks that the quote matches an outstanding
send before ending a connection. UDP errors are available in the same list.

**ARP is private to IP.** Nothing above the brick sees ARP, as nothing above a socket does. What leaks is the route
question and, on a learning brick, what startup and the multi-shard case need. On a static brick `next_hop` answers
nowhere for a neighbour outside the table, so `send` and `prebuild` fail `NoRoute` at once and a transport
takes no slot. On a learning brick `send` and `prebuild` fail `Unresolved` while a request is out or the learned table
is full, and the caller retries, which TCP's ARP poll and retransmission timer absorb; `resolved()` reports every
mapping a frame gave an entry the brick holds; `learn` seeds the learned table and reports nothing, so shards never
echo each other. ARP frames carry no IP header, so a card puts them on its default queue, queue 0 on both backends; the
loop that owns that queue forwards what its brick reports to the other shards. On a learning brick a request from
another host for a third party updates an entry we already hold and never creates one, so a router's gratuitous ARP
after a failover takes effect at once; a sender that cannot be a host (a zero, multicast or broadcast address) is
answered when it asks for our address and never learned, which keeps RFC 5227 probes working. On either brick a
request from a group MAC is dropped as martian instead, since the reply would go to a group.

**The static brick, the default.** `StaticNeighboursConfig::entries` lists address and MAC pairs. The table is built
once, in the constructor, and frozen for the life of the brick: no frame, no call and no timer adds to it, changes it
or removes from it. It is an array: a handful of addresses are compared in a row faster than any table is hashed, the
more so since the order path makes no lookup at all, each connection keeping its link header built. It is the default
because the first deployment is a trading system that knows its next hop, and a learned entry always expires, since a
table that only gains addresses can be filled by whoever supplies them. On a static brick:

- No ARP request is ever sent, and no frame teaches anything.
- A request for our own address is answered, to the frame's sender MAC: the router needs ours.
- A next hop in the table resolves with its MAC and no frame, at any stamp. `next_hop` answers nowhere for a
  destination whose next hop has no entry, so `send` and `prebuild` fail `NoRoute` at once, never `Unresolved`; TCP's
  `connect` returns `NoRoute` with no slot taken, and a SYN from such a neighbour is dropped unanswered. Nothing polls
  and nothing waits, and since the table cannot change, a connection that opened never meets `NoRoute` afterwards.
- A template never goes stale: its validity is empty and `stale` answers false, so a template is built once per
  connection.
- The constructor refuses a gateway with no entry: a start that fails instead of every connect failing.
- A brick with an empty table is still built, since an echo responder or a program that only receives needs
  no neighbour; it answers ARP and echo requests at the frame's source MAC, and `resolves_neighbours()` is false. A
  `tcp::Stack` over it is refused at construction, for the same reason as the gateway.
- An ARP frame whose sender address is in the table and whose sender MAC is the configured one teaches nothing and is
  reported nowhere; a reply from such a neighbour is counted as received and as nothing else. One whose sender MAC is
  another is counted in `dropped_arp_static_conflict`, and nothing else about it changes. Either way a request for our
  own address is still answered. A reply from an address outside the table is counted in `dropped_arp_unsolicited`.
- It never moves `resolutions`, `arp_table_full`, `arp_requests_sent` or `send_unresolved`, which read zero.

The operating rule: a static entry does not follow a MAC that changes, so it is pointed at the router's virtual MAC
(VRRP or HSRP), which survives a failover, and the conflict counter is what shows a router whose MAC changed.

**The learning brick.** It asks on the wire, keeps the answer and ages it, and has no static table. It never moves
`dropped_arp_static_conflict`. Its learned table follows three rules.

1. *An entry changes only through a frame about its own address.* A reply, or a request, whose sender is an address
   the table holds fills that entry in or gives it another MAC. It extends the entry's life only when it answers a
   request the brick itself has outstanding for that address, the incomplete entry's or a stale entry's refresh: a
   frame nobody asked for never extends a life. A request stays outstanding until a frame about its address comes,
   however late, so an entry whose own refresh request went unanswered can be confirmed by a later frame, once per such
   request. A frame about an address the table does not hold changes nothing and creates no entry, with one exception:
   a request for our address from another host on the subnet creates a *provisional* entry, reachable and already
   stale, as Linux creates the requester's entry NUD_STALE, so the answer to what that host sends next, a SYN-ACK,
   leaves at once, and its first lookup sends the request whose answer confirms the entry. The brick's own lookup,
   which a send, a `prebuild` or a `resolve` makes, and the program's `learn` create the other entries.
2. *No confirmed address ever takes another's place.* Any free slot serves any address, and a confirmed entry leaves
   the table only by expiring. While `capacity` entries are held, a new address may take the slot of an incomplete entry
   whose last request is at least `request_interval` old, or failing that of an expired entry, or failing that of a
   provisional one, which only a frame vouched for; with none it is refused: the lookup fails `Unresolved`, no request
   leaves, and `arp_table_full` counts it. No confirmed entry is evicted, so requests from forged addresses cannot fill
   the table against the brick's own lookups.
3. *A slot that never resolved is given up.* An entry that was asked about and never answered is not a mapping: once
   its last request is a `request_interval` old, another address may take its slot, so sends to addresses that
   do not exist cannot hold the table for the two minutes an expiry takes.

What learning gives and what it does not. The table is of a fixed size and only the brick's own sends fill it, so no
frame makes it grow or pushes a neighbour out. But a forged frame about an address the table holds is learned, as on
any host that uses ARP; and whoever can make the brick send to addresses on the subnet that do not exist (a SYN from a
forged source to a listener, any segment to a closed port) can keep its free slots busy with unresolved entries, so
that a new neighbour waits, and can make the brick refresh a stale entry it holds, which a forged frame then answers.
Resolved entries are not touched either way. A deployment that cannot accept that builds the static brick, the default.

**Aging without a timer.** The learned table keeps the stamp of each entry's last confirmation and compares it with
the stamp the caller passes. Fresh entries are used as they are; stale ones, `reachable` after their confirmation,
are still used while one unicast refresh goes out per interval, so a live flow never stalls on a refresh; expired ones,
`expire` after it, are unresolved again. No timer node, no wheel, and the brick's constructor takes the queue and
its configurations and nothing else. The table is open addressing with linear probing and backward-shift deletion, as
TCP's flow table, over the next power of two at or above twice `capacity` slots, so it is never more than half full. A
static brick has no such table.

**The echo reply never consults the cache.** It is built in the request's packet and goes back to the
frame's source MAC: the last hop, which is the right next hop back whether the pinger is on the subnet or
behind a router. That is what makes `ping` work on any shard without cross-shard ARP.

**A template knows when its next hop may have changed, and the brick says so.** `prebuild` routes and looks the next
hop up as `send` does, fails with `NoRoute`, or on a learning brick `Unresolved`, as `send` does, and records in the
template's validity what the brick needs to tell its age; a holder asks `stale(prebuilt, now)` before each frame and
never reads the validity itself. On a static brick the validity is empty, `stale` is a constant false, and the
template is its 34 bytes of headers alone: a connection stores no stamp and no generation. On a learning brick
`prebuild` also sends the ARP request when the table asks for one, and the validity says how long the headers hold:
`valid_until` is the entry's confirmation plus `reachable` while the entry is fresh, one `request_interval` from now
while it is stale and wants a refresh, and never for a broadcast or multicast destination; `generation` is the learned
table's `generation()` when they were built. That count of changes to a learned MAC moves by one when a frame, a
forwarded resolution or a `learn` fills an incomplete entry or gives an entry another MAC, when a lookup finds a
reachable entry expired, and when a new address takes the slot of an expired one. The brick keeps one generation, so a
change to any learned neighbour makes every template build again on its next send; a generation per hop would change
TCP's template and what it asks of the brick. A learning brick's `stale` is true when the stamp reaches `valid_until`
or the generation moved, two compares per frame, and the rebuild is the lookup `send` would have run, so a live flow
keeps its entry refreshed and follows a MAC that changed. `send_frame` takes the finished frame by reference: it
writes the total length, a fresh identification and the IPv4 checksum, fills the L4 checksum or writes the
pseudo-header sum and requests the offload, sets the transmit metadata, lends the packet and transmits the loan, so
the packet stays with the caller for a resend once `lent()` is false. A refused transmit drops the loan, puts the
per-datagram fields and the L4 checksum field back to zero and returns `Refused` with the frame as the caller built
it; a frame longer than the MTU is `Oversized`. `datagrams_sent` and `send_refused` count as they do for `send`, which
stays for ARP, ICMP and every caller that does not keep its packet.

**Checksums in one place.** `send`, `send_frame` and the echo reply share one function: the IPv4 header
checksum and, when asked, the L4 checksum, filled by the device when `capabilities()` offers it and in
software when not. A transport never computes a checksum and never learns the offload convention. The fabric
emulates the offload, so both paths run in CI.

**Every slot empty.** `process` moves a packet into a list, transmits it as a reply, or releases it, so a
hand-written loop resets nothing and the runtime's leftover sweep finds nothing. Datagrams whose source is a
multicast, limited-broadcast or loopback address, or our own address, are dropped and counted as martian, as
the kernel does at IP input; TCP never sees them. Broadcasts reach UDP, and never TCP: RFC 1122 makes TCP
unicast only, so a TCP segment to the limited or subnet broadcast is dropped and counted here rather than
left to every transport to check.

**A config that cannot be a host is refused.** The address must be a unicast host on its subnet: not zero,
multicast, loopback or 255.255.255.255, and not the subnet's network or broadcast address when the prefix is
30 or less (a /31 or /32 has neither). The gateway must be another such host on the same subnet. On a static brick an
entry's address must be another such host too, listed once, at a MAC that is neither zero nor a group address, and the
gateway must have an entry; the static part checks its table after `Ipv4` has checked `Ipv4Config`. A learning brick's
table is checked by `ArpCache`.

**Resolutions cross shards through the loop.** On a multi-queue device every shard has the same address, so on a
learning brick the gateway's reply to a request shard 2 sent arrives on queue 0, whose brick may never have asked.
Every shard's brick on such a device sets `report_unsolicited_replies`. `resolved()` reports every mapping a
frame gave an entry the shard holds, even a refresh with the same MAC. With the switch on it also reports replies
addressed to us and gratuitous ARP requests about addresses absent from its table, without storing them. A gratuitous
request announces the sender's own IP as the target. For an absent address the sender must be a unicast host on
our subnet with a nonzero unicast MAC. A gateway can thus announce its new MAC to queue 0 when only shard 2 holds
its mapping.

The loop that owns queue 0 forwards each resolution once to every other shard. Each calls
`apply_resolution(address, mac, now)` on its own thread. It updates an existing entry and extends its life only
when the mapping answers that shard's own outstanding request. It creates no entry and reports nothing back.
A static brick has no `resolved()` and nothing to forward: every shard knows its neighbours from its
own table, and the ARP frames that land on queue 0 teach nothing. The runtime's `TcpStack` over a learning brick does
all of this (see the [runtime page](runtime.md)); it sets the flag itself when its queue's device has more than one
queue. Each runtime destination has 64 preallocated forwarding slots and drops additional forwards while all of them
are in use. A hand-written multi-queue program sets the flag in the `LearnedNeighboursConfig` it gives every shard and
owns the channel. It can use one `loop::Inbox` per loop and a `loop::Work` node carrying the address and the MAC, pushed
to every other loop's inbox after each `process` that reported something and run there by a call to `apply_resolution`.
Each `resolved()` list is forwarded once, after the `process` that filled it.

**Where ARP departs from the RFCs and from Linux**, each with who decided it:

- **Nothing is resolved on the wire by default.** A host as RFC 1122 describes it resolves its neighbours with ARP;
  the brick does so only when its type names `net::LearnedNeighbours`, or when a build with `USE_STATIC_ARP` off makes
  that the default. By the author's decision.
- **A request for our address adds its sender only provisionally, and only a host on our subnet**, where RFC 826's
  algorithm adds the sender whenever we are the target and Linux's `arp_process` creates the entry at once
  (`neigh_event_ns`). The entry serves as Linux's stale one does, but until the brick's own request confirms it a new
  address may take its slot at a full table, so a frame that can create an entry cannot fill the table. Changed in the
  review of the hardening, which first had such a request teach nothing.
- **A full learned table refuses a new address and evicts no confirmed entry**, where Linux collects old entries to
  make room (`neigh_forced_gc`). By the author's decision.
- **A frame nobody asked for does not extend a learned entry's life**, which is Linux's rule too, since `arp_process`
  leaves such an entry stale; but the brick's test is whether it asked, not which frame answered, so it departs from
  Linux both ways: a unicast reply nobody asked for confirms nothing here, where Linux takes it as reachable, and while
  a request is outstanding a request or a broadcast reply confirms, which Linux leaves stale. A choice made when the
  brick was hardened, after a security check of the build.
- **A frame that contradicts a static entry is counted**, in `dropped_arp_static_conflict`; Linux leaves a permanent
  entry alone and counts nothing. As issue #23 asks.

Not built, where Linux has it: `locktime`, which keeps a valid entry's MAC for a second against a frame that names
another. It stops two hosts flapping a learned entry; it does not stop a forger, who sends again a second later. The
static table is the protection.

**Deferred.** Flow rules come with later placement work and multicast reception with UDP.
Fragments are dropped and counted, never reassembled. IPv4 options are accepted on receive, ignored, and never sent.
A table known at compile time, from a `constexpr` array or a file through `#embed`, would be a third policy and is
not built.
Nothing notices that a static neighbour died or changed its MAC: nothing probes a static entry, and the conflict
counter and the connections' own timeouts are what an operator sees. The ARP table stays Aloe's own fixed table;
abseil does not enter the project.
