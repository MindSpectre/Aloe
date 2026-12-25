# Wire Module

The wire module (`common/wire/`) is what Aloe knows about each protocol as values and formats: the
addresses, the header layouts, the protocol numbers and the checksums, grouped by protocol, with no packets,
no devices and no state. Everything about IPv4 sits under `wire/ipv4/`, everything about Ethernet under
`wire/ethernet/`, TCP under `wire/tcp/`, and IPv6 and UDP get a directory each when they arrive. It depends on nothing. Everything
is reached through the umbrella `#include <aloe/wire>` (`export/aloe/wire`), and targets link
`Aloe::Common::Wire`. The [device layer](device.md) speaks in its addresses; the [net](net.md) and [tcp](tcp.md)
bricks read and write its formats.

| Directory   | Target                  | Holds                                                                                    |
|-------------|-------------------------|------------------------------------------------------------------------------------------|
| `bytes/`, `checksum/` | `Aloe.Common.Wire.Bytes` | Big-endian loads and stores; the Internet checksum (RFC 1071).                 |
| `ethernet/` | `Aloe.Common.Wire.Ethernet` | `MacAddress`; `EthernetHeader`, `EtherType`.                                        |
| `ipv4/`     | `Aloe.Common.Wire.Ipv4` | `Ipv4Address` and its multicast MAC; `Ipv4Subnet`; `Ipv4Protocol`; `Ipv4Header`; the header checksum and the pseudo-header sum. |
| `arp/`      | `Aloe.Common.Wire.Arp`  | `ArpPacket`, `ArpOperation`, for Ethernet over IPv4.                                     |
| `icmp/`     | `Aloe.Common.Wire.Icmp` | `IcmpHeader`, `IcmpType`, `UnreachableCode`, `IcmpError`.                                |
| `tcp/`      | `Aloe.Common.Wire.Tcp`  | `TcpSequence`, `TcpFlag`, `TcpFlags`, `TcpHeader`, `TcpOptions`, `TcpSackBlock`.         |

## Key types

- **`aloe::wire::MacAddress`**, **`aloe::wire::Ipv4Address`** -- value types stored in transmission order,
  with parsing, formatting, and `load`/`store` over the bytes of a frame. An IPv4 address knows its special
  ranges (`is_unspecified`, `is_limited_broadcast`, `is_multicast`, `is_loopback`), and a group address maps
  to its Ethernet group address with `multicast_mac()` (RFC 1112).
- **`aloe::wire::Ipv4Subnet`** -- an address with its prefix: `mask()`, `contains()`, `network()`,
  `broadcast()`, and `has_broadcast()`, false for /31 and /32.
- **`aloe::wire::Ipv4Protocol`** -- the IPv4 protocol number as a type: `Icmp`, `Tcp`, `Udp` named, any other
  byte still representable.
- **The headers** -- `EthernetHeader`, `ArpPacket`, `Ipv4Header`, `IcmpHeader`, each with a static
  `parse(bytes)` returning `std::optional`, a const `write(out)`, and its length as `size`, all `constexpr`.
- **`aloe::wire::IcmpError`** reads a destination unreachable, time exceeded or parameter problem message.
  `IcmpHeader` carries the type and code. `UnreachableCode` names the sixteen destination unreachable codes.
  `IcmpError::parse(message)` returns the quoted IPv4 header in `original`, the first eight transport bytes
  in `prefix` and the next-hop MTU in `mtu`. Only fragmentation needed carries an MTU, and zero means
  the reporter supplied none. The caller checks the ICMP checksum.
- **`aloe::wire::TcpSequence`**, **`TcpFlag`**/**`TcpFlags`**, **`TcpHeader`**, **`TcpOptions`**, **`TcpSackBlock`** --
  `TcpSequence` is a sequence number with serial arithmetic (`a - b` is the wrapped signed distance, `before`, `after`);
  `TcpFlags` is the flag byte as a set; `TcpHeader` keeps the data offset in bytes and leaves the options to
  `TcpOptions`, which reads the MSS, the RFC 7323 timestamps and window scale, and SACK-permitted, records where a SACK
  option's blocks start and how many it holds, one to four, for `read_sack_block` to read in place, skips every other
  kind, and a SACK option of any other length too, as Linux does, and reports a malformed list, a wrong length for
  another kind it reads included, so the brick can drop the segment; `write_mss` and `write_timestamps` write the
  four-byte MSS option and the twelve-byte `nop, nop, TS` block, `write_window_scale` and `write_sack_permitted` the
  aligned four-byte blocks, `write_sack_permitted_timestamps` the twelve bytes Linux writes when it offers both, and
  `write_sack` the aligned SACK option of one to four `TcpSackBlock`s, each the sequence of a block's first byte and the
  one after its last.
  `TcpOptions::parse_aligned_timestamps` reads a complete twelve-byte `nop, nop, TS` list into
  a `TcpTimestampOption` with the timestamp value and echo. A miss leaves the entire list for
  `TcpOptions::parse`, which also handles timestamps alongside other options and checks lengths.
- **`aloe::wire::internet_checksum`** and friends -- the Internet checksum; in `ipv4/`, the IPv4 header
  checksum and the pseudo-header sum that transmit checksum offload starts from.
  At run time on little-endian targets, `checksum_add` copies each complete 16-bit word from the
  packet and swaps its bytes. This permits unaligned starts and lets the compiler vectorize the
  loop for the build target. Constant evaluation and other byte orders use the byte reader.
  The running sum stays unfolded. An odd final byte remains the high byte of a word.
- **`aloe::wire::load_be16`**, **`store_be16`**, and the 32-bit pair -- network byte order over spans.

## Usage

```cpp
#include <aloe/wire>

std::array<std::byte, aloe::wire::EthernetHeader::size> frame{};
const aloe::wire::EthernetHeader sent{.destination = aloe::wire::MacAddress::broadcast(),
                                      .source      = aloe::wire::MacAddress{0x02, 0, 0, 0, 0, 1},
                                      .ethertype   = std::to_underlying(aloe::wire::EtherType::Arp)};
sent.write(frame);
const std::optional<aloe::wire::EthernetHeader> received = aloe::wire::EthernetHeader::parse(frame);  // == sent
```

## Design notes

A format is a type that reads and writes itself: `parse` is a static constructor that checks the bytes and
returns nothing for a frame it cannot accept, so a failed parse never leaves a half-filled object, and the
result can be a `const` local or checked in a `static_assert`. Headers `parse` and `write`, because parsing
can fail; addresses `load` and `store`, because copying a fixed number of bytes cannot.

An ICMP quote may end well before the original IPv4 datagram did. `Ipv4Header::parse_prefix` requires
the entire header, including any options. The ordinary `parse` requires the entire datagram too.
`IcmpError::parse` checks that the eight bytes after the header fit both the original total length
and the quote. A nonzero RFC 4884 length bounds the quote in four-byte words so extension data cannot
supply missing bytes. The quoted header's checksum is left unchecked.

The module is grouped by protocol rather than by kind, so one protocol is one directory: a reader looking
for "what does Aloe know about IPv4" opens `wire/ipv4/`, and the address, the header and the checksum are
side by side. Each protocol is a sub-library, so a target can link only the ones it reads.

It holds no state and no packets, which is why it sits below the device layer: a device reports its MAC
and steers by IPv4 addresses, and neither needs a packet type to say so. Every function is `constexpr`
and `noexcept`; a short buffer is an `assert` in a `store` or `load` and a `std::nullopt` from a `parse`.
