# Established TCP measurement index

These are supporting data for [Established TCP performance](../../established-tcp.md).
The studies used the same Ryzen 5 7600X workstation with SMT enabled, a performance governor
and a TSC clock. The host was shared. A small difference in one build can disappear with
another link layout or a busier core. Unless marked otherwise, latency is in ns and a
reported percentile is the median of that percentile across runs.

## Stock DPDK benchmark

The [stock directory](stock) holds the actual JSON reports from 25 December 2026.
[Build and run the benchmark](../../tick-to-trade.md#the-baseline-commands) in Release with
static neighbours, the default ICMP policy and the last-flow cache off. The stack was on CPU 2
and the peer on CPU 3. We used 64 existing 2 MiB hugepages, no PCI device and no root privileges.
Each configuration had 10,000 warm-ups and 100,000 measured rounds.

Each of the four pairs contains the same command on `d94e35e` (base) and `d1e243b` (head).
We alternated which build went first. We completed the four headline pairs before running
the four breakdown pairs. `headline-<revision>-<pair>.json` uses `--topology both --hop`.
`breakdown-<revision>-<pair>.json` uses `--level 0 --breakdown` and extra timing sites.
The binary names in the command field identify the two builds of `tick_to_trade`.

In [comparison.csv](stock/comparison.csv), a row matches on series, round, level, topology,
payload and metric. For each percentile, `base` and `head` are medians of four run values.
`paired` is the median of four differences, head minus base. `low` and `high` are the
smallest and largest of those differences. For example, the two medians for the 64-byte
cross-core brick differ by −100 ns while the paired median is −105 ns. The project's
comparison tool flagged changes in both directions. Increases above its thresholds occurred
in the device floor and some instrumented stages. The 64-byte brick's receive stage had one
p99 increase from 159 to 189 ns. All runs are included.

## Starting point and diagnosis

The following controls used Aloe `5595ee2` before the optimization series. The local
diagnostic harnesses had different timestamp locations and application work. Their rows
cannot be substituted for stock benchmark results.

| Data | Interpretation |
|---|---|
| [Starting point](starting-point.csv) | `matrix/head` is the stock candidate. `window/rx` starts at RX return and still folds the payload. `window/minimal` reads the ID without the fold. Levels 0 and 1 are the brick and runtime. |
| [Linux and software ring](linux-and-ring.csv) | `veth-software` uses the Linux client's TX/RX software timestamps over a local virtual Ethernet pair. `veth-client` times the client call through receive in a separate series. `sleep` and `spin` are blocking and polling Linux reads. Aloe uses DPDK AF_PACKET. `ring` is the separate after-RX comparison with lwIP. |
| [lwIP ring study](lwip-ring.csv) | Single-flow RX return through accepted TX, static neighbours, checksums in software, timestamps, SACK permission and window scaling. `reuse` recycles buffers and `fresh` allocates new ones. `same` uses an inline peer and `cross` a second core. |
| [Separate ACK and checksum trials](lwip-controls.csv) | `ack` moves the ACK of the previous order ahead of the tick. `checksum` tests a checksum implementation. `med` is a paired saving, base minus trial. `abba` and `baab` separate the two orders of testing. |
| [ACK paths](ack-profile.csv) | Retired instructions from the outer ACK markers on the two-core fixture. `k` is the number of orders per advancing ACK. `hold` is a data tick repeating the ACK number. `all` mixes advancing and repeated ACKs. |
| [ACK stages](ack-stages.csv) | Finer markers within Aloe. `aloeoff` disables SACK. The combined measurement includes the intermediate markers, so it can exceed the outer ACK count. |

[Control block layout](block-layout.csv) is a later diagnostic at `d9ad138`. `l` reorders
fields, `p` predicts the established header, `f` caches the last flow and `i` inlines its lookup.
Letters combine for joint variants. `slot` is bytes per block and `line_positions` is the
number of 64-byte lines touched by explicit references in the trace. See the
[layout timings](../2026-12-22-b2393cb-hot-cold.csv) before interpreting the footprint.

[Receive fixes](receive-fixes.csv) compares `a797889` and `d1e243b` on DPDK software rings.
`direct` is the brick. The runtime rows use a persistent callback (`rtdirect`), one-shot
callback (`rtonce`), readable wait followed by an inline callback (`rtinline`), or just the
readable wait (`rtqueued`). `tx` ends at TX acceptance, `step` includes the rest of the
shard step and `tail` is the interval between them. Counts are medians of three runs of
65,536 measured replies per case. `delta` is fixed minus original.

## In-memory comparisons

The 25 December comparisons used Aloe `d1e243b`, Clang 22.1.8, Fedora 44, one pinned
shard on CPU 2, one scripted peer on the same thread and one outstanding request.
The peer used Aloe's frame builders, generated a 64-byte tick acknowledging the previous
128-byte reply, and checked each response's ports, sequence, ACK, payload and checksums.
Setup, frame preparation and verification were outside the interval. TX stops when the
virtual device receives the complete reply. For a multi-segment reply the last segment
determines the stop. No NIC or physical wire was involved.

The common profile used software checksums, warm neighbours, MSS 1,460, window scaling,
timestamps and SACK off, and Aloe's last-flow cache off. Window shifts and buffer ownership
differed. `flows` counts established connections and `burst` counts sequential exchanges before
moving to the next flow. Each process discarded 16,384 warm-ups and measured 65,536 replies,
except for the instrumented phase runs described below. Timing and instruction counts
came from separate executions. Instruction counts include marker overhead and cover the
measured thread in user mode. Each study rotated implementation order within blocks.

### Aloe and lwIP

- [API comparison](api-comparison.csv) and [paired changes](api-pairs.csv) used 11 timing
  and four instruction blocks in the `cost` series. `main` and `same` use identical
  readable/prepare/commit code on `d94e35e` and `d1e243b` respectively. `queued` replaces the
  writer. `persistent` also replaces the reader. `native` and `streams` are Seastar.
  `deferred` and `early` are a matched Seastar poll-order experiment. `four` and `gather`
  are the Aloe four-piece sends and `coalesce` sends four pieces through Seastar.
  `cycle` spans successive RX starts and includes the peer. `control` is a separate
  12-timing-block, four-counter-block run including the brick and lwIP. Paired differences
  are new minus old. `lower` counts blocks where the new value was lower.
- [Locality and options](lwip-locality.csv) used six timing and four instruction blocks.
  [lwIP 2.2.1](https://github.com/lwip-tcpip/lwip/tree/77dcd25a72509eb83f72b033d219b1d40cd8eb95)
  used `NO_SYS`, its raw callback and a static neighbour. `lwplus` and `brickplus` enable
  timestamps and SACK negotiation together. `switch` is the first tick after a flow change
  and `repeat` covers the following 15.

### Seastar

- [Reactor matrix](seastar-matrix.csv) and [phases](seastar-phases.csv) use
  [Seastar `7cbf032`](https://github.com/scylladb/seastar/tree/7cbf032d587ea37b9f4abb23e7635d6af2de88ec).
  Each reactor series includes fresh Aloe controls, 12 timing and four instruction runs.
  The application uses either a native TCP connection or stream reads, writes and flushes.
  The phase runs add application-entry and submission markers and use three runs of 32,768
  replies per metric. Each phase has its own median.
- [Seastar instruction trace](seastar-trace.csv) adds internal markers in a separate
  four-run study, with 4,096 warm-ups and 16,384 measured replies per run. Rows following
  `Queue refill and device handoff` are overlapping totals or subdivisions. The extra
  markers perturb the instruction count. Use the reactor matrix for headline figures.
- [Task quota](seastar-quota.csv) varies `--task-quota-ms` on epoll, eight runs per setting.
  The timer thread ran at normal priority. `median_gap_us` measures the spacing between
  responses lasting over four microseconds. A longer quota can affect fairness under load.

### F-Stack

- [Main matrix](fstack-matrix.csv) and [paired results](fstack-pairs.csv) use
  [F-Stack 2.0](https://github.com/F-Stack/f-stack/tree/52514377b89750ffc03a93f401c22d2d4f269d5f)
  with bundled DPDK 24.11.8, GCC 16.2.1 for the stack and the FreeBSD TCP implementation.
  Ten timing and four instruction runs include contemporaneous Aloe and Seastar Linux
  AIO controls. The adapter calls the Ethernet input function and stops at the virtual
  TX callback before DPDK conversion or batching. The timer advances before RX.
  `known` supplies the ready descriptor in advance. `epoll` is F-Stack's event API over
  kqueue. `zc` uses the mbuf APIs with kqueue. The send helper still copies output bytes.
- [Buffer controls](fstack-buffers.csv) use seven timing and four instruction runs.
  `zccopy`, `zcrecv` and `zc` select copying, borrowed input and both mbuf APIs in the same
  build. `zcknown` also supplies the descriptor. [Phase measurements](fstack-phases.csv)
  use three timing and four instruction runs of 32,768 replies with extra markers.
  Releasing the borrowed input is charged to the application stage.
- [Congestion policies](fstack-policies.csv) compare CUBIC and NewReno on the same binary,
  six timing and four counter runs. A separate accepted-socket readback confirmed both policy
  selections. The startup logs included two symbol-table notices before the timed work.

The CSV files are aggregate observations from experimental drivers. The stock executable
can regenerate the DPDK JSON series above. Reproducing the external comparisons requires
the corresponding adapters and pinned dependencies outside the normal build.
