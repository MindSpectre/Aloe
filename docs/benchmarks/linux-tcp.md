# Aloe and Linux TCP on a virtual link

**Performance is still under investigation.**
On one established connection, changing the client's write size reversed the throughput
ranking. Delivering an extra copy of each packet to the host IP stack also affected
p99.9 latency. Both effects matter when interpreting this benchmark.

These runs used one Ryzen 5 7600X on 1–2 January 2027. They include the Linux client,
virtual interfaces and scheduling on that machine. Physical NIC performance, checksum
offload and hardware queue steering remain unmeasured. The
[in-memory tick benchmark](established-tcp.md) times a different operation.

## Shipping echo server

On [`5edb5db`](https://github.com/MindSpectre/Aloe/tree/5edb5db1ca7b621594bfa24e73c4e727080fb9c3),
the [brick echo](https://github.com/MindSpectre/Aloe/blob/5edb5db1ca7b621594bfa24e73c4e727080fb9c3/examples/tcp_echo/tcp_echo.cpp) used NewReno and the default 32 send
slots. The comparison server polled a Linux socket and echoed each chunk it received.
Linux sockets on both ends used CUBIC and `TCP_NODELAY`.

The client timed one 64-byte request at a time from the first send attempt through the
last reply byte. Each clean run measured 50,000 requests after 5,000 warm-ups. Delayed
runs measured 6,000 after 300. A separate bulk connection kept up to 185,344 bytes
outstanding, warmed up for 250 ms, offered data for two seconds and drained the replies.
Goodput counts verified payload once and includes the final drain.

| Impairment each way | Server | p50 RTT | p99 RTT | p99.9 RTT | Bulk Gbit/s |
|---|---|---:|---:|---:|---:|
| None | Aloe | 4.97 µs | 6.50 µs | 19.85 µs | 3.558 |
| None | Linux | 5.54 µs | 7.20 µs | 9.03 µs | 4.426 |
| 100 µs | Aloe | 215.81 µs | 228.24 µs | 232.07 µs | 1.564 |
| 100 µs | Linux | 216.24 µs | 228.83 µs | 232.85 µs | 4.119 |
| 100 µs + 0.1% loss | Aloe | 215.87 µs | 229.19 µs | 122.06 ms | 0.948 |
| 100 µs + 0.1% loss | Linux | 216.29 µs | 229.24 µs | 203.70 ms | 0.861 |

Each cell is the median of six runs. With loss, each server had 63 round trips above
1 ms out of 36,000. Of those, 30 Aloe replies took about 41 ms and 33 took over 200 ms.
All 63 Linux replies took over 200 ms. The reported 122.06 ms for Aloe falls between
the two groups because we took the median of six per-run percentiles.

In a separate test we applied the same delay both ways and loss only to replies.
Each server then had 30 stalls above 1 ms out of 36,000 requests. Their median
duration was 41.22 ms for Aloe and 206.00 ms for Linux.

**Send credit.** A separate Aloe build varied only `TcpConfig::send_segments` at runtime.
At 100 µs each way without loss, moving from 32 to 128 slots raised goodput from 1.577
to 3.805 Gbit/s. With 32 full segments of 1,448 bytes, even a 200 µs RTT limits one
flight per RTT to 1.85 Gbit/s. Both configurations used a shared pool of 2,048 entries.
No production defaults changed.

## How host processing affected p99.9

The unnumbered server interface also passed incoming packets to Linux IPv4 after DPDK's
AF_PACKET socket received them. To measure the cost of this second delivery, we
rotated three configurations on that private interface with the same Aloe binary.
Each measured 200,000 clean round trips after 10,000 warm-ups, six times.

| Host IPv4 handling | Median p50 | Median p99.9 | RTTs above 20 µs out of 1.2 million |
|---|---:|---:|---:|
| Unchanged | 4.99 µs | 23.58 µs | 1,245 |
| Pass through an ingress filter | 5.00 µs | 20.72 µs | 1,197 |
| Discard the host copy after AF_PACKET | 4.98 µs | 8.30 µs | 31 |

Aloe still received all 210,005 packets per latency run when the host IPv4 counter
fell to zero. Removing that extra work accounted for much of the tail on this path.
It also reduced bulk goodput from 3.553 to 3.426 Gbit/s versus the pass filter.
This control cannot predict the tail on a DPDK-owned NIC.

## Same application and byte budget

On [`860edc4`](https://github.com/MindSpectre/Aloe/tree/860edc452a574c2694357fdaba237158ba2f61a3)
we ran one echo loop with either a TCP brick or a nonblocking socket. The Linux
client and socket server used Reno. Aloe used NewReno with **256 send slots**.
The server ingress filter passed Linux traffic and discarded the extra host copy
for Aloe. Several settings changed together from the shipping test. Compare stacks
within each row.

The client filled its allowance before reading. Both servers could echo up to 32
complete records at once. The client sent either one 1,448-byte record per write or
32 records together. The outstanding payload limit stayed at 185,344 bytes.

| Impairment each way | Client write × depth | Aloe Gbit/s | Linux Gbit/s |
|---|---|---:|---:|
| None | 1,448 B × 128 | 3.087 | 2.610 |
| None | 46,336 B × 4 | 3.237 | 4.307 |
| 100 µs | 1,448 B × 128 | 2.606 | 2.268 |
| 100 µs | 46,336 B × 4 | 3.628 | 3.976 |
| 100 µs + 0.1% loss | 1,448 B × 128 | 1.524 | 1.624 |
| 100 µs + 0.1% loss | 46,336 B × 4 | 1.498 | 1.626 |

The clean-link ranking held in all six pairs at each write size. With large writes,
33.1% of Aloe's outgoing TCP segments carried no data, compared with 4.7% for Linux.
We counted complete replies in consecutive 10 ms intervals, pooling the six runs for
each server and excluding each run's last partial interval. The 5th to 95th percentile
range was 3.08–3.41 Gbit/s for Aloe and 4.19–4.41 Gbit/s for Linux. Intervals within
a run are correlated.

A separate loop echoed one record at a time. With one 64-byte request outstanding,
Aloe's p50 and p99.9 were 4.92 and 9.30 µs. Linux recorded 5.61 and 10.44 µs.
At depth one, the mean time between completions determines throughput. With many
requests in flight, work overlaps and both batching and send credit affect the rate.
A lower median RTT alone cannot predict bulk throughput.

We also replayed 65,536 full segments per run after 8,192 warm-ups. Six runs per path
used one segment at a time and another six sent groups of eight. When all eight
arrived before the application could reply, Aloe sent four standalone
ACKs per group on both TAP and the in-memory fabric. Linux sent one on TAP.
All three paths sent zero extra ACKs with a single segment. This shows a difference
in ACK timing. How much it costs under load is still [under investigation](https://github.com/MindSpectre/Aloe/issues/108).

## Reading the results

- Release builds used Clang 22.1.8, DPDK 26.03 and Linux 7.3.10. The two performance
  series predate the January FIN changes. No machine score adjustment was applied.
- The client and server polled on logical CPUs 3 and 2, separate physical cores.
  The veth pair joined private network namespaces. Aloe used a single AF_PACKET
  queue with `qdisc_bypass=0`. The link used static neighbours, MTU 1,500, MSS 1,448,
  timestamps, SACK and window scaling. TX checksum offload, TSO, GSO and GRO were
  off, with `gso_max_segs=1` so netem acted on individual segments.
- Both egress queues used netem with a 4,096-packet limit. Paired trials shared seeds
  and alternated server order. Different packet sequences can lose different segments.
- Each timing percentile uses nearest rank within a run. We report the median of six
  runs per configuration. For a pipelined transfer, divide the total number of returned
  payload bits by elapsed nanoseconds to get Gbit/s. Timing ends when a complete unit
  arrives, so the larger write measures a whole block.
- Each clean run in the write-size table measured 120,000 records of 1,448 bytes. The grouped client sent 3,750 blocks of 32 records. The byte budget
  was identical, but the client changed both send and receive granularity.
- These experiments used separate echo drivers. The standard tests and tick benchmark
  exercise different paths.

## Linux interoperability

On 2 January 2027, all 23 manual TAP cases passed with no skips on the
[FIN follow-up](https://github.com/MindSpectre/Aloe/pull/111) in debug on Linux 7.3.10.
The **Manual tests** section of the [getting started guide](../guides/getting-started.md)
shows how to run each suite in fresh user and network namespaces.

| Suite | Passed | Coverage |
|---|---:|---|
| Device, IP and runtime | 4 | Packet exchange, loan return, ping and runtime echo |
| TCP echo | 6 | Brick and runtime in both directions, stalled reader and keepalive |
| TCP loss | 4 | Echo with loss in both directions |
| TCP receive | 4 | SACK, window scaling, large windows, reordering and loss |
| TCP recovery | 3 | Tail loss, scattered loss and reordered frames |
| TCP ICMP | 2 | Rejected handshake and established data |

The two receive impairment cases recorded zero Linux retransmission timeouts.
Aloe repaired all 200 injected tail losses with probes. These are correctness checks
separate from the throughput measurements above.
