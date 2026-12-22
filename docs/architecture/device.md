# Device Layer

The device layer is the bottom of the stack: it moves Ethernet frames between the protocols above
and whatever carries them, and it reports what that carrier can do. It is three modules: `device`
under `common/`, `ethdev` under `devices/`, where the production backends live, and the `fabric` under
[`fixtures/`](fixtures.md). Nothing above it links DPDK
unless it chooses the DPDK backend.

| Module   | Include                  | Target                    | Holds                                                                                                        |
|----------|--------------------------|---------------------------|--------------------------------------------------------------------------------------------------------------|
| `device` | `#include <aloe/device>` | `Aloe::Common::Device` | The `IsPacket` and `IsDevice` concepts, the packet metadata and receive-side scaling. Header-only, no DPDK.  |
| `fabric` | `#include <aloe/fabric>` | `Aloe::Fixtures::Fabric` | The in-memory backend: a broadcast domain of ports, the fixture for tests, simulation and demos. No DPDK.    |
| `ethdev` | `#include <aloe/ethdev>` | `Aloe::Devices::Ethdev` | The DPDK backend: one port of any driver. The only module that links `Aloe::Dpdk`.                           |

The layer exists because network cards differ in what they can do. It hides everything about the
card; the shard runtime receives packets and a capability report, and nothing else that is
card-specific. Steering and thread concurrency are not the device layer's job; the runtime verifies
them on top of it.

## Key types

### Concepts, in `device`

- **`aloe::device::IsPacket`** -- a move-only owning handle over one contiguous buffer laid out as headroom,
  data, tailroom. `data()` is a byte span; `prepend` and `append` grow into the room and return the
  new bytes, or nothing when the room is too small; `trim_front` and `trim_back` shrink. `rx()`
  gives the `RxMetadata` the device filled on receive, `tx()` and `set_tx()` the `TxMetadata` the
  device reads on transmit. A default-constructed or moved-from packet is `empty()`. Every backend
  gives a fresh packet `aloe::device::packet_headroom`, 128 bytes, of headroom. `lend()` returns a second
  handle over the same buffer for the device to transmit, and `lent()` is true while that handle is alive:
  the loan. A lent packet is read, never written; a device asked to fill checksums may complete them in the
  lent buffer; dropping the lender while lent frees the buffer once, when the handle goes. `lent()` is a
  poll.
- **`aloe::device::IsDevice`** -- one port with N queues, queue i for shard i. `allocate(queue)`,
  `receive(queue, out)` and `transmit(queue, in)` are the hot path and never throw.
  `capabilities()` reports what the device can do, `steering()` the receive-side scaling in effect,
  `counters(queue)` what happened. `mac()`, `mtu()` and `link_up()` describe the port.
  `reclaim(queue)` asks the driver to free transmitted packets it still holds and returns how many;
  `capabilities().tx_reclaim` says whether the driver has the call. A received packet is its receiver's
  alone: a backend that could deliver a shared buffer copies it first.
- **`aloe::device::Capabilities`** -- queue and MTU limits, whether the device hashes and steers, which
  checksum offloads it verifies on receive or fills on transmit, and `tx_reclaim`, whether `reclaim` does
  anything. Anything absent gets its software fallback in the stack above, never inside the device.
- **`aloe::device::RssDescription`**, **`aloe::device::FlowTuple`**, **`aloe::device::queue_for`** -- the steering rule.
  When `description.predictable(flow.protocol)` holds, `queue_for(description, flow)` predicts the queue
  the flow lands on. Otherwise its zero result is a fallback. `aloe::device::toeplitz_hash` is the hash cards compute.
- The addresses, protocol numbers and checksums a device speaks in -- `wire::MacAddress`,
  `wire::Ipv4Address`, `wire::Ipv4Protocol`, `wire::ipv4_pseudo_header_sum` -- come from the
  [wire](wire.md) module, which the device layer links. A `FlowTuple` carries the protocol as
  `std::optional`, absent for a fragment.

### Backends

- **`aloe::fabric::Fabric`** owns **`aloe::fabric::Port`**s on one broadcast domain. Unicast goes to
  the port with that MAC, the sender included; broadcast and multicast go to every other port. Unless a
  port's egress is impaired, there is no loss, reordering or delay. A port with several queues steers by
  RSS exactly as a card would. A port opened with `EmulatedOffloads::Checksums` fills checksums on
  transmit and verifies them on receive, so both the offload path and the software path of the stack run
  in CI. The port reads a frame with `wire`'s parsers, so a frame `wire`'s IPv4 parser rejects, one whose
  total length runs past its bytes for instance, is not IPv4 to the port: it lands on queue 0 with no hash
  and no verdict. A transmitted loan is held in the port's in-flight list under `PortConfig::loans`: `OnStep` (the
  default) finishes at `Fabric::advance` and is released by the queue's next transmit, receive or reclaim,
  with `reclaim` releasing at once; `Held` releases only on `return_loans`, the driver that will not let
  go. `loans_outstanding(queue)` counts what is still held. Impairment and the clock are on the
  [fixtures page](fixtures.md).
- **`aloe::ethdev::Eal`** starts DPDK once per process. **`aloe::ethdev::Port`** wraps one DPDK
  port. It configures the queues, the MTU, checksum offloads and receive-side scaling under Aloe's key
  when available. It skips transmit checksums on tap (see the loan below) and receive TCP and UDP
  checksums on `net_virtio` and `net_virtio_user`. Either receive offload lets the host deliver verified TCP
  segments with unfinished checksums. With both off, TCP can validate the bytes in software.
  A physical card, `net_tap`, `net_ring` and `net_null` are all just ports. A port claims its
  device through DPDK's ownership API, so a second `Port` on the same name fails without disturbing the
  first. The loan is the mbuf's reference count, raised by `lend` and read by `lent`; `reclaim` is
  `rte_eth_tx_done_cleanup`, probed once after the start, which the ring, null and tap drivers lack and
  the Intel drivers have. `receive` copies an mbuf that arrives shared, so the ring driver's loopback
  cannot move a lender's offsets; a card never delivers one.
- **`aloe::ethdev::register_thread()`** -- gives the calling thread a DPDK lcore id so per-lcore mempool
  caches work. The runtime's thread hook for DPDK ports.

## Usage

Everything above the device layer is written against the concepts and instantiated with a
backend. This moves a frame through a fabric port and back:

```cpp
#include <aloe/fabric>

template <aloe::device::IsDevice Device>
std::size_t echo(Device& device, std::span<const std::byte> frame) {
    auto packet = device.allocate(0);
    if (!packet) {
        return 0;
    }
    std::ranges::copy(frame, packet->append(frame.size())->begin());
    std::array<typename Device::Packet, 1> burst{std::move(*packet)};
    std::ignore = device.transmit(0, burst);   // to the port with the destination MAC
    return device.receive(0, burst);           // 1 if the frame was addressed to this port
}

int main() {
    aloe::fabric::Fabric fabric;
    aloe::fabric::Port& port = fabric.add_port({.mac = aloe::wire::MacAddress{0x02, 0, 0, 0, 0, 1}});
    // build a frame addressed to port.mac() ...
}
```

The same function runs unchanged over DPDK:

```cpp
#include <aloe/ethdev>

const std::vector<std::string> arguments = {"app", "--vdev=net_tap0,iface=aloe0"};
const aloe::ethdev::Eal eal{arguments};
aloe::ethdev::Port port{{.name = "net_tap0", .queues = 1}};
echo(port, frame);
```

Transmit checksum offload follows DPDK's convention on both backends: before asking the device to
fill the L4 checksum, write the IPv4 pseudo-header sum (`aloe::wire::ipv4_pseudo_header_sum`) into the
checksum field and zero into the IPv4 checksum field, then set `TxMetadata` with the header lengths
and the fills wanted. Ask only for what `capabilities()` offers.

A packet the caller keeps after sending is lent: the frame is complete and `set_tx` has run, the handle
goes to the device, and the caller asks the packet when the device is done with it:

```cpp
template <aloe::device::IsDevice Device>
bool send_and_keep(Device& device, typename Device::Packet& packet) {
    std::array<typename Device::Packet, 1> burst{packet.lend()};
    if (device.transmit(0, burst) == 0) {
        burst[0] = {};  // refused: dropping the handle returns the loan at once
        return false;
    }
    return true;
}

// later, before writing the packet again:
if (packet.lent()) {
    std::ignore = device.reclaim(0);  // frees finished transmits where the driver has the call
}
const bool back = !packet.lent();     // false: the device is still reading it
```

## Design notes

**One packet concept, one type per backend.** The fabric's packet is plain memory that ASan sees
every byte of. The ethdev handle holds one pointer to an `rte_mbuf`. Destruction and move assignment
check that pointer inline. An empty handle skips the out-of-line call into DPDK. A nonempty handle
drops its reference, and an outstanding loan keeps the buffer alive until the last owner releases it.
Runtime and protocol tests therefore contain no DPDK at all: they are small, start instantly, and ASan and TSan
see every byte and every handoff. The alternative, one mbuf-based packet everywhere with a DPDK
virtual device as the mock, was rejected because every test would start the EAL, which works once
per process, link 200 MB, and run with sanitizers blind inside DPDK, which is built without
instrumentation. The cost of the choice, two packet implementations, is paid by one conformance
suite (`tests/shared/device/device_conformance.hpp`) that runs against both backends.

**Steering is a pure function.** Inbound frames must reach the shard that owns the connection, and
outbound connections choose a local port so that the card's hash lands on the wanted shard. Both
backends therefore steer by the same rule, `queue_for`, over what the device reports is programmed:
a card may truncate the key or use its own table size, and `steering()` reflects the values read
back from it. Aloe's key starts with Microsoft's published default key, so the RSS verification
vectors apply, and an IPv4 4-tuple uses only the first 16 bytes of it, so a card that takes 40
bytes and one that takes 52 compute the same hash.

**The fabric is a fixture.** It exists for tests, simulation and demos and never carries production
traffic, which is why it lives in [`fixtures/`](fixtures.md) and not in `devices/`. Delivery takes a lock per receive queue and copies frames twice, on
transmit and on receive, so a packet pool is only ever touched by its queue's thread. Simplicity
wins over speed. Scripted impairment, loss, duplication, reordering and delay, sits on a port's egress;
see the [fixtures page](fixtures.md).

**Ethdev reports what is in effect.** A driver that cannot set the MTU keeps its own. With RSS
enabled, `steering()` starts with the configured hash types and replaces them with the types the
driver reports on readback. Ethdev requests Toeplitz when the driver advertises it. By default the driver
must explicitly report Toeplitz for Aloe to predict the queue. The build option
[`ASSUME_RSS_DEFAULT_ALGORITHM`](../guides/getting-started.md#options) defaults to `UNKNOWN`.
Set it to `TOEPLITZ` only if every port reporting `RTE_ETH_HASH_FUNCTION_DEFAULT` uses ordinary
Toeplitz. This assumption applies only to a successful readback reporting `DEFAULT`. An explicit
algorithm always takes precedence. Other algorithms, one-sided input fields and checksum hashing still
leave the key unavailable. Both modes require a usable key and a complete indirection table from the
driver. An unknown key has length zero and an unknown or incomplete table is empty. Either makes outbound placement
unavailable, including on queue 0. With RSS off, every flow reaches queue 0. Ethdev uses only
power-of-two table sizes because `queue_for` masks the hash, as cards do. Of the two
drivers the CI tests use, the ring driver has no RSS and sets no MTU, and the null driver implements
every RSS call. A port's MTU is at most what one mbuf of its pools carries.

**A narrower path.** Set `ethdev::PortConfig::mtu` to the smallest IPv4 MTU on the path. For example,
if a router reports a next-hop MTU of 1400, configure the port with `.mtu = 1400` and reconnect.
A [TCP connection](tcp.md) ends when it accepts a “fragmentation needed” report for an outstanding
segment. Read `connection.icmp_error()->mtu` before releasing it. A zero MTU means the reporter supplied
none. Aloe keeps the segment size fixed after the handshake and caches no MTU for the next connection.

**Bursts.** A single `receive` or `transmit` moves at most `aloe::ethdev::Port::max_burst`, 64
packets, the size of the pointer array it hands to DPDK. `transmit` never accepts more than
offered and leaves every packet past its count untouched, so a caller retries or drops them.
A frame shorter than an Ethernet header or longer than `mtu() + 14` is refused on both backends:
`transmit` counts it as accepted, frees it and counts it as oversized on the transmitting queue.

**The loan.** Full TCP resends lost data without copying it, so the stack keeps a packet after sending it
while the device may still be reading it. The loan is spelled on the packet, not as a ticket from the
device: the stack takes a handle from `lend()` and transmits it, keeps its own, and asks `lent()` when it
needs to know whether the device is done. To the shard queue's ring and the device's `transmit` the handle
is a packet like any other, so neither changes, and nothing above the device sees a reference count: the
words are lend, lent and back. Ethdev raises the mbuf's count, and the driver's free after transmission and
the lender's drop are both `rte_pktmbuf_free`, so the mbuf goes back to its pool exactly once, whichever
handle goes last. The fabric marks the block lent and keeps the transmitted handle in the queue's
in-flight list until its loan policy lets go; a lender dropped first orphans the block, and the handle
gives it back. Neither backend has an event for the return, because DPDK has none. The three drivers CI
runs on give a loan back at transmit or when the reader lets go: null and tap free the mbuf inside the
transmit call, and the ring hands the very mbuf to the receiver. Only a card holds a transmitted frame
long after it left, until a later burst or `reclaim` frees it, and on CI only the fabric's `Held` policy
models that. A device asked to fill checksums may complete them in the lent buffer, as the fabric does;
the size, the offsets and every other byte stay as lent. The tap driver would break that: DPDK 26.03's
`tap_write_mbufs` answers a requested checksum fill by copying the headers into a new segment and trimming
them off the original mbuf, which moves the lender's offsets. Ethdev therefore requests no transmit
checksum offload from `net_tap`, and the stack checksums in software there, as it does on the ring. TCP
lends from `commit`: it keeps each segment as sent, headers included, `net::Ipv4::send_frame` lends it once IP
has written its headers and the transmit metadata, and at a resend the stack asks `lent()`, calls `reclaim()`
and asks again before it defers, and copies the one segment only after a bound (see the [TCP page](tcp.md)).

**A shared mbuf is copied on receive.** The ring driver's loopback hands the receiver the very mbuf a
lender still holds, so a reader that trims the received packet would move the lender's offsets. In
`ethdev::Port::receive`, an mbuf whose reference count is above one is copied into a fresh mbuf of the
queue's pool (`rte_pktmbuf_copy`), the shared one is dropped, which leaves it with the lender alone, and
the caller gets the copy. A received packet is therefore its receiver's alone on every backend, and no
reader of the ring needs a discipline, the benchmark's peer included. A card never delivers a shared mbuf,
so on hardware the rule costs one load and one untaken branch per packet. When the pool has no mbuf for
the copy, the frame is dropped and counted in `QueueCounters::dropped`, which on ethdev counts nothing
else; receive-ring overruns stay per port, in `rte_eth_stats`.

**Fast-free stays off.** DPDK's `RTE_ETH_TX_OFFLOAD_MBUF_FAST_FREE` frees a transmitted mbuf straight to
its pool on the assumption that it has one reference, which a lent mbuf does not. Ethdev's transmit offload
mask holds checksum bits only, and a `static_assert` beside it refuses a mask that contains the fast-free
bit, whatever a driver offers. No CI driver advertises the offload, so the assertion and a read-back of the
configured transmit offloads in the null driver's test are the checks.
