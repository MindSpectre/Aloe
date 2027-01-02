# Tick-to-Trade Benchmark

The tick-to-trade benchmark (`benchmarks/tick_to_trade/`) is the baseline of phase 2 of the
[roadmap](../roadmap.md): the latency of the two critical paths the stack serves, through the bricks and through
the runtime, taken before any step of full TCP adds work to the hot path. It is a standalone binary,
`tick_to_trade`, built from the target `Aloe.Benchmarks.TickToTrade` over a static harness library in
`aloe::benchmarks`. It does not link Google Benchmark, because it records every message and reads its own
percentiles. It runs by hand, in `release`, on hugepages, with the stack and a scripted venue on two cores over
DPDK's ring driver. Its tests, under `tests/unit_tests/benchmarks/`, `tests/integration_tests/benchmarks/` and
`tests/functional_tests/benchmarks/`, need neither root nor hugepages, like every other test: the integration
tests start the EAL with `--no-huge`, and none of them pins a thread.

For the path from the initial profiles to direct delivery, see
[Established TCP performance](established-tcp.md). It separates the stock measurements on
this page from diagnostics with a shorter timing interval. It covers the early Linux and lwIP
controls and later comparisons with lwIP, Seastar and F-Stack.

## What it measures

Two rounds, one per deployment:

- **Tick-to-trade**, a feed handler's critical path. A market-data segment, the tick, arrives from the venue. The
  application reads it from `unread()`, folds over every byte of it as a decoder would, consumes it, and writes a
  128-byte order with `prepare` and `commit`. The clock starts when the venue transmits the tick, once its frame
  is in the mbuf, and stops when the order's packet is handed to the device.
- **The gateway round**, an order gateway's critical path. The application has an order in hand on the stack's
  own thread. The clock starts, the order is copied into `prepare(128)`, committed and flushed, and the clock
  stops at the device. The order is composed in place, with no producer core, since an order the thread can
  compose itself would only cross a core for the benchmark's sake. The venue answers each order with a bare ACK,
  and the next order starts only once the stack has processed it, outside the window: the round is a closed loop
  on one thread and measures the send path alone.

Each round runs at three levels:

- **The floor.** Nothing between the device and the application: take the raw frame, fold over its payload,
  write the order into a fresh packet from a pre-built frame, transmit. The floor computes no checksum and the
  venue checks none there.
- **Level 0.** The loop a program writes over the bricks, the loop of `examples/tcp_echo`: `Clock::now()`,
  `queue.receive`, `ip.process`, `tcp.process`, `tcp.process_errors`, `wheel.advance`, the event drain where the application runs,
  `tcp.flush`, `queue.flush`. This is the headline.
- **Level 1.** The same work as a runtime task: a `runtime::Runtime` over `runtime::TcpStack` with one shard,
  pinned to the stack's core and spinning when idle. The tick task loops on `co_await stream.readable(payload)`,
  the gateway task on `co_await stream.acked(committed)`, and the shard's flush transmits.

The application's work is the same at every level (`application_work.hpp`): an FNV-1a fold over every byte of
the tick, then an order that opens with the round number, in the same 8 little-endian bytes every tick opens
with, so the venue checks that order N answers tick N.

Every number is a distribution over the messages of one configuration: count, min, p50, p90, p99, p99.9 and max,
never a mean. A configuration is a round, a level, a topology and a tick payload; the default run measures
100 000 rounds of each after 10 000 of warm-up. The floor against level 0 is what the stack costs, and level 0
against level 1 what the runtime adds, each read per percentile, side by side.

The point is the comparison over time. Every step of phase 2 reruns the same commands on the same machine and
records its numbers beside the baseline's, as "Tracking regressions" below says, so a regression shows when it
lands rather than at deployment.

### The harness

**Two ports over cross-connected rings.** `RingPair` creates two single-producer single-consumer rings per queue,
1024 deep, `to_stack` and `to_peer`, and builds two ports over them with `rte_eth_from_rings`: the stack's port
receives on `to_stack` and transmits on `to_peer`, the venue's port the reverse. Both are wrapped in
`ethdev::Port` by name, so the stack side is the `Port` a card gets: real mbufs with headroom, software
checksums, bursts of 64. The `net_ring` virtual device is not used, because its queue loops its own transmit
back onto its receive.

**The venue.** `VenuePeer` is a `frames::TcpPeer` scripted on a thread of its own. It runs the handshake both
ways, as the deployments do: the stack listens in the tick round and connects in the gateway round. At levels 0
and 1 it checks every order's IPv4 and TCP checksums, its sequence number and its round number. Every frame it
sends is built outside the timed window, on its own core. It offers what a venue running Linux offers in its SYN
or SYN-ACK: RFC 7323 timestamps, which it echoes on every frame with a value that rises by one per frame,
SACK-permitted, and a window scale of 7. The stack's connection therefore uses SACK and scales its window by 3, and
the venue's script reads the stack's window in bytes, the field shifted by that scale.

**Mbufs are recycled, never freed across cores.** DPDK's per-thread mempool cache does not amortise a one-way
flow: with the 512-entry cache these pools get, a thread that only allocates refills it with a bulk dequeue of
513 mbufs every 512, and a thread that only frees flushes 768 at once every 768 (`rte_mempool_do_generic_get`
and `rte_mempool_do_generic_put`). Had the venue filled ticks from its own pool and freed the stack's orders, the
stack's core would have paid a ring operation inside the window on a third of a percent of rounds, which is
p99.9. So the venue writes every frame it sends into the mbuf the stack's last frame arrived in: the order comes
back as the next tick, or as the bare ACK, and the handshake's frames seed the first. The stack's core takes
from and returns to its own pool in balance, as a card's receive path does, and the venue's core touches no pool
on the measured path.

**The stamps.** `StampedDevice<Port>` forwards every call to the port and takes the stop stamp,
`TscClock::get_ticks()`, in the `transmit` the application armed for its critical frame; an unarmed transmit, a
pure ACK say, stamps nothing. It is the one stop point of all three levels, so they end at the same
instruction. The start stamp is the venue's in the tick round, taken once the tick is in the mbuf and just
before its transmit, and the application's in the gateway round, just before `prepare`. Stamps are raw ticks in
arrays allocated before the run, one slot per round and one writing thread per array. They are converted to
nanoseconds, stripped of the warm-up and sorted only after the run.

**Sanity.** A run fails with a message, and writes no result file, when:

- any drop, refusal or allocation-failure counter of the stack, TCP's, IP's or the shard's, or TCP's counts of
  retransmissions (timeout, fast, deferred and copied), zero-window probes and PAWS drops, is not zero at the end of a configuration; only the waits for ARP and IP's refusal of
  unsolicited ARP replies are allowed;
- any of TCP's receive-side counts, segments held out of order and released, ACKs sent with SACK blocks or a
  duplicate report, and ACKs the delay timer sent, is not zero: a clean ring never reorders, and the delayed ACK is
  off by default;
- any of TCP's loss-recovery counts is not zero: duplicate reports received, segments RACK marked lost and resends
  marked lost again, expiries of the reordering timer, ACKs that showed reordering, reneging, tail probes and their
  three verdicts (needless, a repaired loss, closed early by a second probe), and undos of either sign. Nothing is lost
  or reordered on a clean ring, and with one order in flight a probe waits until the retransmission timeout (see "The
  tail probe's allowance" below), so a probe is a round that stalled that long: a finding, not noise;
- the venue sees an order for another round or, at levels 0 and 1, one with a bad checksum or out of sequence;
- a round outlasts the deadline, one second or twice `--gap`, whichever is longer;
- a stamp pair is missing or inverted, checked per round and per breakdown leg, and the message names the round,
  the leg, the configuration and the two cores;
- the EAL refuses to start.

## How to run it

Build the `release` preset. The benchmark builds in every preset whose `DO_BENCHMARKS` is on, which leaves out
`ci` and `tsan`, but its numbers mean something only in `release`:

```bash
cmake --preset release
cmake --build --preset release --target Aloe.Benchmarks.TickToTrade
./build/release/benchmarks/tick_to_trade/tick_to_trade --help
```

The command line takes options first, then `--` and the EAL's arguments, which reach the EAL verbatim. Without
`--` the EAL gets `--in-memory --no-pci --no-telemetry -l <stack core>`, on hugepages. Arguments after `--`
replace that list whole, so a list of your own repeats what it still wants from it. An option that takes a value
refuses one that starts with `--`, so `--out --hop` stops with a message instead of writing a file named `--hop`.

### Hugepages

By default a run needs 64 free hugepages of 2 MB, 128 MB in all; `--hugepages N` changes the count. Before the
EAL starts, the binary reads `free_hugepages` under `/sys/kernel/mm/hugepages/hugepages-2048kB/`:

- With enough free pages it runs.
- Short of pages and running as root, it raises `nr_hugepages` by the shortfall and reads the count back,
  because the kernel reserves fewer pages than asked when memory is fragmented; if it came up short it puts the
  count back and refuses with the shortfall and the remedy (`/proc/sys/vm/compact_memory`, or fewer pages). At
  exit it writes back the count it found, which frees only pages nobody uses. `--keep-hugepages` leaves them
  reserved for the next run instead, since a reservation after hours of uptime can fail where one at boot does
  not; a crash leaves them reserved too, which is harmless.
- Short of pages and without root, it refuses before the EAL starts and prints both ways to get them:

```
hugepages: 0 free 2 MB hugepages, 64 needed, and only root may reserve them. Either run the benchmark under sudo, so it reserves 64 more for its own run and releases them after, or reserve them by hand first: echo 64 | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
```

The two ways, in full:

```bash
# the benchmark reserves the pages for its own run and releases them at exit
sudo ./build/release/benchmarks/tick_to_trade/tick_to_trade

# or reserve them by hand once, then run without root
echo 64 | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
./build/release/benchmarks/tick_to_trade/tick_to_trade
```

The unprivileged refusal above is verified. The two runs that reach the pages are still to be confirmed on the
author's machine. Under `sudo`, the output should open with `reserved 64 hugepages for this run`, and
`nr_hugepages` should read its old value again after the run. Without root, on pages reserved by hand, the run
should work: with `--in-memory` the EAL takes its pages through `memfd_create` rather than files under the
hugetlbfs mount, which needs no privilege. If it does not, `sudo` is the way. A reservation by hand does not
survive a reboot unless `vm.nr_hugepages` is set in a file under `/etc/sysctl.d/`.

The binary never falls back to `--no-huge` on its own. For a quick look without hugepages, pass it after `--`
with the rest of the default list and `-m 128`:

```bash
./build/release/benchmarks/tick_to_trade/tick_to_trade -- --in-memory --no-pci --no-telemetry --no-huge -m 128 -l 2
```

The run's two pools of 8192 mbufs do not fit the 64 MB the EAL takes without hugepages by default, hence
`-m 128`. The pools are that large because each level 1 configuration registers its shard thread as a DPDK
lcore that is never unregistered, and that lcore's mempool cache keeps up to 768 mbufs out of reach for the rest
of the run. A `--no-huge` run says `no hugepages` in the table's first line and `"no_huge": true` in its result
file. Its pages are 4 KB, so its numbers are no baseline.

### Cores

`--stack-core` (default 2) is the stack's core and, through the default `-l`, the EAL's main lcore: the floor and
level 0 run on the main thread, which the run pins there before the first configuration, and level 1 pins its
shard there. `--peer-core` (default 3) is the venue's, and the run refuses the stack's core for it. Choose two
physical cores whose SMT siblings are idle. `lscpu -e` lists every CPU with its `CORE`, and two CPUs with the same
`CORE` are siblings; on the author's Ryzen 5 7600X, CPU 2 pairs with 8 and CPU 3 with 9. An EAL list of your own after `--` keeps `-l` equal to
`--stack-core`. The run pins the main thread to `--stack-core` itself, so `-l` only decides where the EAL's own
threads start: the EAL puts its control threads on the allowed CPUs that `-l` does not list, which keeps them off
the stack's core only when `-l` names it.

`none` suits tests and nothing else. `--peer-core none` leaves the venue's thread and the hop's unpinned: a thread
spawned after the EAL starts inherits the main thread's affinity, so they widen their mask to every CPU, or they
would share the stack's core. `--stack-core none` does not unpin the stack: the default EAL list then says `-l 0`,
so the main thread, which runs the floor and level 0, is pinned to CPU 0, and level 1's shard thread inherits that
mask.

### The matrix

- `--round tick|gateway|both` and `--level floor|0|1|all` choose the rounds and the levels, by default every
  round and every level.
- `--payload` lists the tick payloads, from 8 to 1448 bytes, `64,256,1024,1448` by default. The gateway
  round's payload is the 128-byte order.
- `--rounds N` and `--warmup N` set the measured rounds and the discarded rounds before them, 100 000 and
  10 000 by default.
- `--gap NS` pauses that many nanoseconds between rounds, 0 by default. The deadlines grow with it. In the tick
  round the gap is bounded by the retransmission timeout, about 200 ms: the order waits through it for the next tick,
  the venue's only ACK of it, and a longer gap draws a tail probe of the order at the RTO's moment, which the venue
  refuses as out of sequence. The gateway round's gap has no such bound, since the venue acknowledges each order at
  once and the gap falls after that.
- `--topology cross|same|both`. `cross`, the default, puts the venue on its own core. `same` runs the venue
  inline on the stack's thread, strictly in turn with the stack, for the floor and level 0; level 1 is a
  `Runtime`, which owns its thread, so it has no same-core configuration, and `--level 1 --topology same` is
  refused for leaving nothing to run. `both` runs every cross-core configuration and every same-core one.
- `--breakdown` stamps the phases of level 0, as "Reading the table" below describes.
- `--hop` measures the bare cache-line hop between the two cores after the matrix.
- `--arp-on-wire` makes the stack resolve the venue by ARP, not from a static entry: it builds the learning IP brick
  (`net::LearnedNeighbours`), with lifetimes of 24 and 48 hours so that no refresh falls in a run. It is refused with
  `--topology same` or `both`: on one thread, the inline venue answers the stack's
  ARP request while it waits for the next handshake segment, but the stack cannot step to process the reply and
  send that segment while the venue waits.
- `--out FILE` names the result file.
- `--samples DIR` also writes every row's raw samples into `DIR`, one file per row named
  `<round>-<level>-<topology>-<payload>-<metric>.txt` (`hop-cross-core-0-hop.txt` for the hop), a comment line and
  then one value per measured round in nanoseconds, in round order. A headline run writes about 30 files of 100 000
  lines: material for a distribution or a time-series plot, not for committing.

### The baseline commands

```bash
sudo ./build/release/benchmarks/tick_to_trade/tick_to_trade --topology both --hop --out /tmp/baseline.json
sudo ./build/release/benchmarks/tick_to_trade/tick_to_trade --level 0 --breakdown --out /tmp/baseline-breakdown.json
```

The first is the headline. With the default cores, payloads and counts it is 25 configurations, 20 of
tick-to-trade (the floor and level 0 in both topologies and level 1 cross-core, four payloads each) and 5 of the
gateway round, then the hop. It runs without `--breakdown`, because the phase stamps cost level 0 time of their
own. The second carries the legs: level 0, cross-core, the four tick payloads and the gateway round, five
configurations with `--breakdown`. Each takes a few seconds.

### The result file

The result goes to `--out`, or to `tick-to-trade-<YYYYMMDD-HHMMSS>.json` beside the binary, in
`build/release/benchmarks/tick_to_trade/` for the `release` preset; the working directory takes it only when the
binary's own path cannot be read from `/proc/self/exe`. The binary checks that it can write the path before the
run and writes the file only after the whole run passed, so a failed run leaves no file behind and an earlier file
at the same path as it was. A write that fails at the end, on a full disk say, prints `cannot write` and removes
the partial file. Under `sudo` the file belongs
to root; `chown` it before committing it. Linux's `fs.protected_regular`, which systemd turns on by default,
keeps even root from reopening a file in `/tmp` that another user owns, so a second `sudo` run onto a file
already handed over stops with `cannot write`; give every run a new name.

The file is flat JSON, `"schema": 1`, one row per line:

- `machine`: the CPU model, the CPU count, the SMT state, the governor, the clocksource, the kernel and the free
  hugepages;
- `run`: the command line, the git revision and build type the binary was configured with, the UTC timestamp,
  the TSC frequency, the rounds, the warm-up, the gap, the two cores, and whether it ran without hugepages;
- `rows`: one per distribution, keyed by `round`, `level`, `topology`, `payload` and `metric`, with `count`,
  `min`, `p50`, `p90`, `p99`, `p999` and `max` in nanoseconds.

## Reading the table

The table opens with two lines, the machine and the run, then one block per round, level and topology, headed
like `== tick level0 cross-core ==`, with a line per payload and metric and the columns count, min, p50, p90,
p99, p99.9 and max, in nanoseconds. A `round` line is the distribution of stop minus start.

Percentiles are nearest-rank: percentile p is the sample of rank p times the count, rounded up, among the sorted
samples. Nothing is interpolated, so every number in the table is a latency some message saw. With 100 000
rounds, p99.9 is the 99 900th sample and a hundred rounds lie above it. Max is one round, and on a workstation
it is usually an interrupt.

The levels are read side by side, per percentile: the floor against level 0 is the stack's cost, and level 0
against level 1 the runtime's. They are never subtracted. The p99 rounds of two levels are different rounds, and
a difference of percentiles is not the percentile of a difference.

`--breakdown` adds a stamp at the end of each phase of a level 0 round and a line per leg between consecutive
stamps:

- `receive`: from the start to `queue.receive` returning the tick, the trip across the ring.
- `ip`: `ip.process`, the IPv4 header and its checksum.
- `tcp`: `tcp.process`, the connection lookup, the sequence checks and the TCP checksum over the whole payload.
  Across cores that checksum is the first read of the payload, so this leg also carries the payload's cache lines
  coming over from the venue's core.
- `application`: `wheel.advance`, the event drain and the application: the fold, `consume`, `prepare`, writing
  the order, and `commit`, which builds the segment's headers and checksums and queues it.
- `tcp-flush`: `tcp.flush`, which in a closed loop has no waiting ACK to send.
- `queue-flush`: `queue.flush` handing the queue's ring to the device, up to the stop stamp.

The gateway round has the last three legs only, because its window opens at the application. A stamp is an
`lfence` and an `rdtsc`, and it is not free: in a `--breakdown` run, level 0's `round` line carries five more
stamps in the tick round and two in the gateway round, which on the author's machine add about 40 ns and 20 ns
at p50. So level 0 against level 1 is read from the headline file, recorded without `--breakdown`, and the legs
from a second file, recorded with `--level 0 --breakdown`, whose `round` lines are not compared with the
headline's.

`--hop` adds a block `== hop - cross-core ==` with one line, metric `hop`: a cache-line ping-pong between the
stack's core and the venue's, `--warmup` plus `--rounds` round trips with the warm-up discarded, each halved. It
is the machine's one-way transfer between the two cores. Under `--topology both`, the cross-core floor against the
same-core floor is the same hop seen through the device. A frame that crosses cores is several cache lines, the
ring's index and slot, the mbuf's header and every line of the payload, so that difference is several hops and
grows with the payload.

## Known artefacts

- **Software checksums.** The ring driver offers no checksum offload, so `Ipv4::send` fills the IPv4 and TCP
  checksums in software and `tcp::Stack` verifies them in software: levels 0 and 1 carry a pass over every
  payload that a card would take off them. The floor computes none.
- **No card and no DMA.** The ring driver runs the code a card runs, minus the card. A frame reaches the stack's
  core through the caches from the venue's core, standing in for the card's DMA write; the PCIe trip, the card's
  own latency and its interrupt moderation are absent.
- **The ring port's zero MAC.** A port from `rte_eth_from_rings` has the MAC `00:00:00:00:00:00`. The venue
  addresses its frames to whatever `port.mac()` returns, and `Ipv4::process` accepts them.
- **The 1460 and 1448 rows.** 1460 bytes is a full segment at the MSS of 1460, and 1448 is what a full segment
  becomes once the timestamps option takes 12 bytes of it. The venue now offers timestamps, so a tick of 1460
  bytes would pass the Ethernet MTU and the sweep ends at 1448, the full-segment row; the 1460 rows of the
  recorded run below were taken before. The 1460 row carried no second-segment ACK: `tcp::Stack` resets its count of full segments whenever it sends
  an ACK, and every order carries one, so in a closed loop RFC 5681's ACK of every second full-sized segment
  never fires. The venue still skips pure ACKs when it matches an order to its tick, as a defence.
- **Level 1 is cross-core only.** `--topology same` covers the floor and level 0, because a `Runtime` owns its
  thread and cannot share it with the venue.
- **The tail probe's allowance.** Every stack the benchmark builds, at both levels and in both topologies, sets
  `TcpConfig::tail_probe_ack_delay` to 500 ms, the most it allows, where the default is 40 ms (`stack_tcp_config` in
  `level_bricks.hpp`). The venue acknowledges an order only with its next tick, where a real venue acknowledges at
  once or within its delayed ACK. With the default a lone order would be probed two round trips and 40 ms after it
  left, so any `--gap` above about 40 ms in the tick round would draw a probe the strict venue refuses. With 500 ms the
  probe of a lone order falls at the retransmission timeout's moment, and the tick round's `--gap` is bounded by the
  RTO, about 200 ms, as it was before the probe existed. The measured path is the same code either way: the probe's
  deadline is computed and the wheel armed once per order, and the diagnostics of the rerun of 2026-11-21 below
  measured the branch's head with either value within one 10 ns step: 500 ns at p50 both ways, 740 against 750 ns at
  p99.
- **Level 1's listener and its two yields.** Level 1 opens its listener through `Streams::ensure_listener`
  before the runtime starts, because the shard's first step receives the venue's SYN before the accepting task
  has run, and a SYN that finds no listener is reset. A public `Streams::listen` would be the proper door and is
  a later change. The tick task yields once after its last commit, so the last window excludes the stream's
  release, which sends a RST, and the wake-up of the waiting main thread. The gateway task yields once after
  connecting, so the handshake's ACK leaves alone, as the venue expects, before order 0.
- **The TSC across cores.** In the cross-core tick round the start is stamped on the venue's core and the stop on
  the stack's, so the subtraction relies on the TSC being synchronised across cores. Linux selects the `tsc`
  clocksource only after its cross-CPU check passes, and `core::TscClock` refuses any other clocksource. A run
  that sees an inverted cross-core pair fails and names the two cores; the same-core topology is the check.
- **The TSC's resolution.** On the author's Ryzen 5 7600X the TSC advances in steps of 47 ticks, 10 ns at its
  4.7 GHz, so every number there is a multiple of 10 ns except the hop, which halves its round trips. A leg of
  10 or 20 ns is at the clock's resolution, and a line can move by 10 ns from one run to the next with nothing
  changed.
- **SMT siblings and boost.** A workstation runs with SMT on, boost on and no isolated cores. A busy sibling
  shares its core's caches and execution units, and boost changes the core's clock with load and temperature
  while the TSC keeps its rate. Close browsers and IDE indexers before a recorded run, and choose cores whose
  siblings are idle.
- **The revision.** The `revision` in the table and the result file is the git revision at the last configure,
  not at the build. Reconfigure, `cmake --preset release`, before a recorded run.
- **The pool size.** Each level 1 configuration leaves a registered lcore whose mempool cache keeps about 512 to
  768 mbufs out of reach for the rest of the run, so the 8192-mbuf pools fit roughly a dozen level 1
  configurations, twice the default matrix's six; a longer `--payload` sweep would need a larger pool. A pool that
  runs dry fails the run through `tcp.allocation_failures`.
- **Two modes in the round time.** From 256 B up, the round time of level 0 and level 1 has two modes, about 140 ns
  apart at 256 and 1024 B and 210 ns at 1448 B, in both topologies, with a larger share cross-core; the floor has a
  smaller second mode. The slower mode arrives in bursts of hundreds to over a thousand consecutive rounds, and its
  share differs from run to run: over three runs a minute apart, level 1 at 1448 B spent a quarter, then six tenths,
  then nearly all of its rounds in the slower mode. A median that falls between the modes moves by a whole mode from
  one run to the next, so at 1024 B and above level 0 against level 1 is read at the minimum and at the tail, or over
  several runs, never from one run's p50. Cross-core the slower mode sits in the `receive` and `tcp` legs, the first
  touch of the frame's cache lines, while the application leg runs the same in both modes. The cause is not
  identified; the raw samples of a run, written with `--samples`, show it as a histogram and in round order.
- **The venue's pool sees a one-way flow.** Once the stack lends its orders until they are acknowledged, the venue's
  `ethdev::Port::receive` copies each order into the venue's pool and drops the shared handle, so the venue's core
  only allocates from its pool and the stack's core only frees to it. After its cache has filled, the stack's core
  returns 256 mbufs in bulk every 256 rounds, which lands inside the window when the tick's `consume` precedes the
  order's transmit. It is accepted: the stack's own pool stays balanced. The step 3 rerun is owed, so no number
  is recorded here yet.

## Results

The machine: an AMD Ryzen 5 7600X, 6 cores and 12 threads in one CCX, performance governor, boost on,
clocksource `tsc`, no isolated cores. The stack on core 2 and the venue on core 3, their SMT siblings 8 and 9
idle; 64 hugepages of 2 MB; the `release` preset.

The commands, from the repository root:

```bash
cmake --preset release && cmake --build --preset release --target Aloe.Benchmarks.TickToTrade
name="$(date -u +%Y-%m-%d)-$(git rev-parse --short HEAD)-$(hostname)"
sudo ./build/release/benchmarks/tick_to_trade/tick_to_trade --topology both --hop --out /tmp/baseline.json
sudo ./build/release/benchmarks/tick_to_trade/tick_to_trade --level 0 --breakdown --out /tmp/baseline-breakdown.json
sudo chown "$USER" /tmp/baseline.json /tmp/baseline-breakdown.json
mkdir -p docs/benchmarks/results
cp /tmp/baseline.json "docs/benchmarks/results/$name.json"
cp /tmp/baseline-breakdown.json "docs/benchmarks/results/$name-breakdown.json"
```

Then a second headline run, compared with the first as a check of the regression tooling:

```bash
sudo ./build/release/benchmarks/tick_to_trade/tick_to_trade --topology both --hop --out /tmp/again.json
./scripts/compare-benchmark.py "docs/benchmarks/results/$name.json" /tmp/again.json
```

The rerun's flags at p50 say whether the machine was quiet; the lines it flags there are noted beside the table.

A headline file is named `<date>-<revision>-<hostname>.json`, and the breakdown file of the same run
`<date>-<revision>-<hostname>-breakdown.json`: the UTC date of the run as `YYYY-MM-DD`, the short git revision the
binary was configured from, and the machine's host name. The files sort by date, and the host name keeps a
baseline from one machine from being read against another's. Further runs of the same day take a suffix after the
host name: `-run2`, `-run3` for repetitions of the headline, `-gap5us` for the matrix with `--gap 5000`, `-earlier`
for a run made before the recorded one.

### Recorded run: 2026-10-21, revision 993cdf3, host polaris

Run unprivileged on 64 pages reserved beforehand with
`echo 64 | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages`, with an IDE and a browser open, so not
on a quiet machine. The binary carried the `--samples` option on top of the revision, which touches no measured
path. The files under `results/`: `2026-10-21-993cdf3-polaris.json` is the headline, `-run2` and `-run3` two
repetitions within the same minute, `-breakdown` the level 0 legs in both topologies, `-gap5us` the headline matrix
with `--gap 5000`, and `-earlier` a default-matrix run three hours before, without the hop.

The headline, in nanoseconds:

| round   | level   | topology   | payload |  min |  p50 |  p90 |  p99 | p99.9 |   max |
|---------|---------|------------|--------:|-----:|-----:|-----:|-----:|------:|------:|
| tick    | floor   | cross-core |      64 |  179 |  229 |  249 |  289 |   449 |  8449 |
| tick    | floor   | cross-core |     256 |  329 |  399 |  449 |  489 |   799 |  8789 |
| tick    | floor   | cross-core |    1024 |  889 |  969 | 1019 | 1179 |  3049 | 22819 |
| tick    | floor   | cross-core |    1448 | 1199 | 1249 | 1319 | 1519 |  3479 | 18009 |
| tick    | floor   | cross-core |    1460 | 1209 | 1259 | 1329 | 1569 |  3469 | 15159 |
| tick    | floor   | same-core  |      64 |   89 |   99 |  119 |  149 |   209 |  4719 |
| tick    | floor   | same-core  |     256 |  229 |  239 |  279 |  339 |   479 |  6179 |
| tick    | floor   | same-core  |    1024 |  799 |  809 |  889 |  959 |  1919 |  5909 |
| tick    | floor   | same-core  |    1448 | 1109 | 1209 | 1249 | 1319 |  3729 | 20579 |
| tick    | floor   | same-core  |    1460 | 1119 | 1219 | 1259 | 1329 |  4409 | 21269 |
| tick    | level 0 | cross-core |      64 |  309 |  359 |  439 |  529 |   849 |  6169 |
| tick    | level 0 | cross-core |     256 |  479 |  579 |  719 |  809 |  1729 | 14399 |
| tick    | level 0 | cross-core |    1024 | 1139 | 1399 | 1559 | 1729 |  4329 | 17199 |
| tick    | level 0 | cross-core |    1448 | 1499 | 1669 | 1869 | 2079 |  4249 | 27559 |
| tick    | level 0 | cross-core |    1460 | 1529 | 1759 | 1979 | 2219 |  4719 | 16539 |
| tick    | level 0 | same-core  |      64 |  209 |  229 |  239 |  349 |   469 |  4249 |
| tick    | level 0 | same-core  |     256 |  369 |  389 |  399 |  599 |   799 |  4959 |
| tick    | level 0 | same-core  |    1024 | 1009 | 1039 | 1229 | 1349 |  3309 |  8369 |
| tick    | level 0 | same-core  |    1448 | 1359 | 1389 | 1609 | 1709 |  3979 | 13139 |
| tick    | level 0 | same-core  |    1460 | 1369 | 1389 | 1429 | 1689 |  3789 | 17529 |
| tick    | level 1 | cross-core |      64 |  349 |  379 |  409 |  569 |   829 | 10279 |
| tick    | level 1 | cross-core |     256 |  499 |  599 |  759 |  859 |  1719 |  8409 |
| tick    | level 1 | cross-core |    1024 | 1159 | 1439 | 1659 | 1799 |  4159 | 24759 |
| tick    | level 1 | cross-core |    1448 | 1519 | 1679 | 1879 | 2099 |  4049 | 22609 |
| tick    | level 1 | cross-core |    1460 | 1519 | 1689 | 1989 | 2119 |  4239 | 27779 |
| gateway | floor   | cross-core |     128 |   49 |   59 |   69 |   89 |   129 |  5019 |
| gateway | floor   | same-core  |     128 |   19 |   29 |   39 |   49 |    79 |  5299 |
| gateway | level 0 | cross-core |     128 |   99 |  109 |  109 |  169 |   199 |  7989 |
| gateway | level 0 | same-core  |     128 |   69 |   79 |   89 |  149 |   189 | 15789 |
| gateway | level 1 | cross-core |     128 |  109 |  119 |  119 |  189 |   239 |  3579 |
| hop     | -       | cross-core |       0 |   24 |   34 |   49 |   54 |    59 |  1879 |

The breakdown, cross-core, p50 per leg in nanoseconds; the `round` column is the breakdown run's own round, which
carries the stamps' cost:

| round   | payload | receive | ip | tcp | application | tcp-flush | queue-flush | round |
|---------|--------:|--------:|---:|----:|------------:|----------:|------------:|------:|
| tick    |      64 |      99 | 49 |  59 |         119 |         9 |          39 |   389 |
| tick    |     256 |     119 | 49 | 139 |         259 |         9 |          39 |   609 |
| tick    |    1024 |     109 | 49 | 269 |         819 |         9 |          39 |  1319 |
| tick    |    1448 |     129 | 49 | 349 |        1129 |         9 |          39 |  1719 |
| tick    |    1460 |     129 | 49 | 349 |        1139 |         9 |          39 |  1729 |
| gateway |     128 |       - |  - |   - |          69 |         9 |          39 |   129 |

The hop between cores 2 and 3: 34 ns at p50, 54 ns at p99.

What they say. At 64 B, cross-core, the stack costs 130 ns at p50 and 400 ns at p99.9 over the floor, and the
runtime 20 ns at p50 and nothing measurable at p99.9 over the bricks; in the gateway round the stack costs 50 ns at
p50 over the floor and the runtime 10 ns over the bricks. The hop is 34 ns one way, and the floor cross-core
against same-core at 64 B is 130 ns: a frame is several lines. From 1024 B up the application's fold over every
byte sets the scale, about 0.75 ns a byte, and the `tcp` leg's checksum is the second cost; the receive, IP and
flush legs do not grow with the payload.

The repetitions, p50 of the cross-core tick round in nanoseconds:

| level   | payload | run 1 | run 2 | run 3 | earlier |
|---------|--------:|------:|------:|------:|--------:|
| floor   |      64 |   229 |   229 |   229 |     199 |
| floor   |     256 |   399 |   379 |   379 |     349 |
| floor   |    1024 |   969 |   989 |   989 |     939 |
| floor   |    1448 |  1249 |  1249 |  1309 |    1229 |
| floor   |    1460 |  1259 |  1259 |  1259 |    1249 |
| level 0 |      64 |   359 |   349 |   339 |     359 |
| level 0 |     256 |   579 |   549 |   559 |     559 |
| level 0 |    1024 |  1399 |  1289 |  1389 |    1399 |
| level 0 |    1448 |  1669 |  1669 |  1669 |    1859 |
| level 0 |    1460 |  1759 |  1679 |  1679 |    1879 |
| level 1 |      64 |   379 |   389 |   389 |     379 |
| level 1 |     256 |   599 |   589 |   589 |     579 |
| level 1 |    1024 |  1439 |  1439 |  1449 |    1279 |
| level 1 |    1448 |  1679 |  1859 |  1899 |    1679 |
| level 1 |    1460 |  1689 |  1889 |  1909 |    1689 |

Level 0's median at 1448 B held at 1669 ns over three runs while level 1's moved from 1679 to 1899 ns, and the
earlier run had level 0 at 1859 ns against level 1 at 1679 ns: the two modes described under "Known artefacts",
not a change in the code, and the reason the level comparison from 1024 B up is read at the minimum and at the
tail. `compare-benchmark.py` flags six p50 lines between run 1 and run 2, every one of them a mode shift or the
same-core floor at 1448 and 1460 B. The gap run leaves every p50 at one of its two modes and raises the p99.9 of
most lines, the cross-core floor at 64 B from 449 to 1799 ns: five idle microseconds between rounds cost the tail.

### Rerun of step 5: 2026-11-21, loss recovery with SACK against `main`, host polaris

**The gate is not met.** The bar is no change beyond run-to-run noise, 10 to 20 ns, at p50 and p99 of the 64-byte
tick at level 0, cross-core. Step 5 moves that tick from 460 to 500 ns at p50, +40 ns, and from 670 to 740 ns at p99,
+70 ns (medians of three runs a side). Of the 40 ns at p50, 30 are in the `tcp` leg, which acknowledges the previous
order, and 10 in the application leg, which sends the next. Every level 0 and level 1 tick row moves by 40 to 60 ns at
p50, and the gateway round at levels 0 and 1 by 10 to 20 ns. No fix was attempted in this step. What was measured of
the cause, and what was not, is set out below.

**The runs.** Step 5 is the SACK scoreboard, RACK-TLP, one recovery with PRR, and the undo. It was measured against
`main` at the branch's base on the same machine and cores as the recorded run, kernel 7.2.15:

- Both sides were built with the `release` preset and `-DDO_BENCHMARKS=ON`: `main` at 1aeddb9 in a worktree, and the
  branch's head, 13cefd6, in place.
- The head carried this step's benchmark changes (the sanity counters and the probe's allowance above), which touch
  no stack code.
- The runs were unprivileged, on 64 free hugepages reserved beforehand, and not on a quiet machine: a browser, two
  IDEs and a chat client were open, and the CPUs were about 95 % idle.
- There were three rounds of runs. Each round ran a headline run of `main`, then one of the branch,
  `--topology both --hop`, then a breakdown run of each in the same order, `--level 0 --breakdown --topology both`.
  Each run took about three seconds.

Every row below is the median of its three runs. To compare the sides, a short script (not in the repository) wrote,
for each side, a result file whose every row holds the field-by-field median of that row over the three runs, with
the first run's `machine` and `run` sections kept. `compare-benchmark.py` then compared `main`'s file with the
branch's.

The files under `results/`:

- `2026-11-21-1aeddb9-polaris.json` and `2026-11-21-13cefd6-polaris.json` are the first headline run of each side,
  and `-run2` and `-run3` the next two;
- `-breakdown`, `-run2-breakdown` and `-run3-breakdown` are the breakdown runs that followed each.

The 64-byte tick at level 0, cross-core, in nanoseconds:

| side            | run 1 p50 | run 2 p50 | run 3 p50 | median p50 | run 1 p99 | run 2 p99 | run 3 p99 | median p99 |
|-----------------|----------:|----------:|----------:|-----------:|----------:|----------:|----------:|-----------:|
| `main`, 1aeddb9 |       460 |       470 |       460 |        460 |       670 |       680 |       670 |        670 |
| step 5, 13cefd6 |       500 |       500 |       500 |        500 |       740 |       780 |       730 |        740 |

Its legs, from the breakdown runs, medians of three:

| side            | receive | ip | tcp | application | tcp-flush | queue-flush | round | tcp p99 | application p99 |
|-----------------|--------:|---:|----:|------------:|----------:|------------:|------:|--------:|----------------:|
| `main`, 1aeddb9 |     120 | 50 | 110 |         170 |        10 |          40 |   500 |     170 |             270 |
| step 5, 13cefd6 |     120 | 50 | 140 |         180 |        10 |          40 |   540 |     250 |             310 |

In the breakdown runs the `tcp` leg moves by 30 to 40 ns at p50 at every payload and in both topologies. The receive,
ip, tcp-flush and queue-flush legs do not move at p50.

Every row of the headline, medians of three, in nanoseconds:

| round   | level   | topology   | payload | `main` p50 | step 5 p50 |  +/- | `main` p99 | step 5 p99 |  +/- |
|---------|---------|------------|--------:|-----------:|-----------:|-----:|-----------:|-----------:|-----:|
| tick    | floor   | cross-core |      64 |        230 |        240 |  +10 |        290 |        280 |  -10 |
| tick    | floor   | cross-core |     256 |        380 |        380 |    0 |        450 |        460 |  +10 |
| tick    | floor   | cross-core |    1024 |        980 |        970 |  -10 |       1180 |       1170 |  -10 |
| tick    | floor   | cross-core |    1448 |       1260 |       1270 |  +10 |       1550 |       1520 |  -30 |
| tick    | floor   | same-core  |      64 |        100 |        100 |    0 |        140 |        140 |    0 |
| tick    | floor   | same-core  |     256 |        240 |        250 |  +10 |        280 |        290 |  +10 |
| tick    | floor   | same-core  |    1024 |        810 |        820 |  +10 |        890 |        920 |  +30 |
| tick    | floor   | same-core  |    1448 |       1120 |       1120 |    0 |       1210 |       1210 |    0 |
| tick    | level 0 | cross-core |      64 |        460 |        500 |  +40 |        670 |        740 |  +70 |
| tick    | level 0 | cross-core |     256 |        630 |        680 |  +50 |        870 |        980 | +110 |
| tick    | level 0 | cross-core |    1024 |       1300 |       1340 |  +40 |       1640 |       1700 |  +60 |
| tick    | level 0 | cross-core |    1448 |       1660 |       1720 |  +60 |       2000 |       2120 | +120 |
| tick    | level 0 | same-core  |      64 |        320 |        380 |  +60 |        550 |        640 |  +90 |
| tick    | level 0 | same-core  |     256 |        480 |        530 |  +50 |        730 |        840 | +110 |
| tick    | level 0 | same-core  |    1024 |       1120 |       1170 |  +50 |       1460 |       1500 |  +40 |
| tick    | level 0 | same-core  |    1448 |       1480 |       1530 |  +50 |       1840 |       1920 |  +80 |
| tick    | level 1 | cross-core |      64 |        510 |        550 |  +40 |        750 |        880 | +130 |
| tick    | level 1 | cross-core |     256 |        670 |        730 |  +60 |        970 |       1040 |  +70 |
| tick    | level 1 | cross-core |    1024 |       1330 |       1380 |  +50 |       1700 |       1820 | +120 |
| tick    | level 1 | cross-core |    1448 |       1690 |       1750 |  +60 |       2100 |       2220 | +120 |
| gateway | floor   | cross-core |     128 |         70 |         60 |  -10 |         80 |         80 |    0 |
| gateway | floor   | same-core  |     128 |         30 |         30 |    0 |         50 |         50 |    0 |
| gateway | level 0 | cross-core |     128 |        150 |        160 |  +10 |        230 |        250 |  +20 |
| gateway | level 0 | same-core  |     128 |        110 |        120 |  +10 |        200 |        210 |  +10 |
| gateway | level 1 | cross-core |     128 |        160 |        180 |  +20 |        280 |        320 |  +40 |
| hop     | -       | cross-core |       0 |         34 |         34 |    0 |         60 |         54 |   -6 |

**The noise these files show.** `compare-benchmark.py` over a pair of runs of one binary flags 7 to 14 of the
headline's percentiles and 0 to 8 of the breakdown's (each of the three pairs of each side). Over the two sides'
medians it flags 26 and 46.

- The floor runs no stack code. It came out within one 10 ns step at p50 on every row, but its tails moved:
  same-core at 256 and 1024 B, p90 went from 240 to 270 and from 810 to 860 ns, and cross-core at 1448 B, p99 went
  from 1550 to 1520 ns. A move of 30 to 50 ns in one row's tail is within this machine's noise.
- The branch's own p99 of the 64-byte tick ran from 730 to 780 ns over its three runs, and `main`'s from 670 to
  680 ns.
- The p50 of that tick moved by at most one 10 ns step within either side: 460 to 470 ns and 500 ns.

**Where it comes from: what was measured.** The following runs were made the same day, on the 64-byte tick at
level 0, cross-core. They are diagnostics, and their files are not kept.

The command for each binary was the default cores and hugepages, plus:

- `--round tick --level 0 --payload 64`;
- then the same with `--breakdown`.

The binaries ran in turn, three rounds, in four sets. Each set included `main` and the head, which measured 450 to
460 ns and 500 ns at p50 in every set.

- **By commit.** The bisection built seven of the branch's commits, its feature commits, with the fix commits
  between them not built on their own. Medians of three, in nanoseconds:

  | build                                         | p50 | p99 | `tcp` leg p50 |
  |-----------------------------------------------|----:|----:|--------------:|
  | 1aeddb9, `main`                               | 460 | 650 |           110 |
  | fbbc164, the scoreboard                       | 460 | 650 |           120 |
  | e5da258, one recovery with PRR                | 460 | 680 |           120 |
  | 84ac785, growth only while the window limits  | 460 | 690 |           120 |
  | b763912, RACK                                 | 480 | 730 |           130 |
  | f1be798, the tail probe                       | 490 | 760 |           140 |
  | 1a47e39, the undo                             | 490 | 710 |           140 |
  | 13cefd6, the head                             | 500 | 740 |           140 |
  | 13cefd6 with this step's benchmark changes    | 500 | 750 |           140 |

  The p50 rises in 10 to 20 ns steps from RACK on, and the `tcp` leg from the scoreboard on. One binary's p99 moved by
  up to 60 ns between its runs, so the p99 column does not place the steps. On the measured path the last two rows
  differ only in the probe's allowance, 40 ms against 500 ms. They are within one 10 ns step of each other at p99
  and equal at p50.
- **The brief's four candidates.** Each build below is 13cefd6 with one edit, made for the measurement only and never
  committed. Medians of p50, in nanoseconds, against the head's 500:
  - *The arm of the probe's deadline at every data segment.* `Transmitter::arm_after_send` armed the RTO into an empty
    queue, as `main` does, instead of the probe: 490.
  - *RACK's update and the probe's branch on the ACK.* Only RACK's part was taken out, by three edits:
    - in `AckProcessor::acknowledge` the local `sack` was made false at run time (`block.sack.in_use() &&
      context_.now < core::TimePoint{}`), which skips, for each entry the ACK frees, RACK's advance and the test for
      reordering;
    - `rack.on_ack` was removed from `on_ack`, and detection never ran (`detecting = false`);
    - `rack.sample` was removed from `on_acknowledged`.

    The connection still used SACK everywhere else. This build measured 480 in each of two sets, 20 ns below the
    head: half of the p50 regression, and the whole of the bar. The probe's branch on the ACK (`on_probe_ack` behind
    `verdict_open()`, and `probe_schedulable` in `set_timer`) was **not isolated**.
  - *The two subtractions in `writable()`.* **Not isolated.**
  - *`WindowUse::on_send`.* The record in `commit`, with the comparison of `recovery.room(...)` with the MSS that feeds
    it, was removed: 500.

  Two edits outside the brief's list were measured too:
  - the undo's checks, with `try_undo` replaced by an empty `Undone`: 490;
  - `[[gnu::always_inline]]` on `AckProcessor::acknowledge`, `acknowledge_data` and `on_acknowledged`, on
    `Transmitter::acknowledge` and `RetransmissionQueue::acknowledge`, and on `NodePool::release_front`: 490 in each
    of two sets.

  **No build with several edits together was measured.** Two builds were meant to take all four out together, one of
  them also forcing the helpers inline. They carried none of the edits: the loop that built them handed the variant
  names to the patching script as one word, which matched no variant. Both are the head built again: their
  `on_acknowledged` and `arm_after_send` are the head's, and the two binaries are identical. They measured 500 ns
  three times; that says nothing about the edits together.

  **The attribution is unresolved.** The edits were measured one at a time. Each gave back one or two 10 ns steps,
  which is the clock's resolution, and whether those gains add up is unknown.
- **What grew.** The same-core run has the venue inline and nothing spinning: `--round tick --level 0 --payload 64
  --topology same --rounds 2000000 --warmup 10000`, under `perf record -e <event> -c <period>`. Counting the main
  thread's samples times the period, over 2 010 000 rounds, gives these per-round changes:
  - cycles: +187, from 1334 to 1521 (period 20011);
  - instructions: +151, from 1334 to 1485 (period 20011);
  - L1 data misses: +4.2, from 7.0 to 11.2 (`L1-dcache-load-misses`, period 1009);
  - loads blocked by an older store: +7.3, from 65.7 to 73.0 (`ls_bad_status2.stli_other`, period 1009);
  - branch misses: +0.3, from 1.0 to 1.3.

  The main thread also runs the venue, the setup and the sort of the samples after the run, which are the same code
  on both sides. `ControlBlock` grew from 704 to 944 bytes and a queue entry from 88 to 96 (`sizeof`, read from the
  binaries' debug information).

  A `cycles` profile of the same run, by symbol, puts most of the growth in four places: `AckProcessor::on_ack`,
  `AckProcessor::acknowledge`, the queue's `acknowledge`, and `NodePool::release_front`, which resets a freed entry by
  assigning a temporary. Smaller shares fall on `TimerWheel::arm` and `Transmitter::arm_after_send`. Inlining
  differs between the two builds, so a symbol's share is not like for like. About nine tenths of
  `AckProcessor::acknowledge`'s samples fall on the reload of the `Freed` result, just after the call to the queue's
  `acknowledge`, which is not inlined and has just written that result to the stack.

**Which builds the diagnostics ran.** Every diagnostic build of the head was made in the scratch worktree while it
was checked out at 13cefd6: its reflog shows that checkout from 07:10:46 to 07:22:17 local time, the span of those
builds. The result files of the head's bisection runs, and of the probe and window builds, record revision 1a47e39.
The revision is read at configure time (see "The revision" under "Known artefacts"), and no CMake file changed
between 1a47e39 and 13cefd6, so checking out 13cefd6 did not reconfigure. Their code is 13cefd6's: their
`on_acknowledged` carries f3ccdb4's floor of one tick on an echo's sample, as the head built in place does, and the
1a47e39 binary's does not. Those builds, the bisection's included, kept clang-tidy on. The RACK, undo and inline
builds and the two that carried no edit had it switched off in the worktree's top `CMakeLists.txt`, so that the edits
compiled. That reconfigured the worktree, so their files record 13cefd6. `-Werror` stayed on, and clang-tidy does not
change the code generated.

**What is left.** The regression stands at 40 ns at p50 and 70 ns at p99 and is recorded here; no fix was attempted
in this step. The diagnostics point at the general work every in-order ACK and send now carries, not at one step that
could be taken out. They do not divide it among the candidates. Two kinds of change could win it back, and both would
be measured against these files:

- **Local changes**, which leave the order of an acknowledgement's steps as it is:
  - pass the queue's `Freed`, and the `Cumulative` and `AckInfo` built from it, without a round trip through memory,
    built in place or with the helpers inlined; the inline build gave back one 10 ns step;
  - reset a freed entry field by field rather than by assigning a temporary;
  - keep the fields an ACK and a send touch together in `ControlBlock`.
- **A short path** for an in-order ACK on an open connection that finds nothing reported, lost or probed, which skips
  the steps with nothing to do. This changes the order in which an acknowledgement's steps run, which the design
  sets.

### Rerun after the tick path's cleanup: 2026-11-21, step 5 against `main`, host polaris

**The gate is still not met.** The bar is no change beyond run-to-run noise, 10 to 20 ns, at p50 and p99 of the
64-byte tick at level 0, cross-core. After the cleanup below, against `main` at the branch's base run alternately with
it, that tick is 490 ns at p50 against 450 ns, +40 ns, and 730 ns at p99 against 670 ns, +60 ns (medians of three runs
a side): 20 to 30 ns beyond the bar at p50 and 40 to 50 ns at p99. The `tcp` leg is 140 ns at p50 against 110 ns,
+30 ns, as in the first rerun. Against that rerun the branch's medians are one 10 ns step lower, 500 to 490 ns at p50
and 740 to 730 ns at p99, and `main`'s, the same code, came out 460 to 450 ns at p50 and 670 ns at p99 both times: the
gap is the same 40 ns at p50 and 10 ns narrower at p99. The three changes gave back no more than the clock's
resolution on the gated row.

**What changed.** A review of the whole branch named three pieces of work on the path without loss that the path does
not need, and the fix wave took them out in one commit, bbcd1dc, without changing the order of an acknowledgement's
steps:

- RACK's detection computed the reordering window before its walk on every ACK that advanced RACK, and wrote its two
  counters with zero; on an in-order ACK the walk stops at once, at an empty queue or at the head. The window is now
  computed only when an entry needs it, and the counters are written only when something was marked.
- An ACK that moved SND.UNA and left data in flight armed the wheel twice, the RTO as the cumulative part restarted it
  and the probe in the ACK's last step. The cumulative part now records the RTO's moment only, and the last step arms
  the wheel once. On this benchmark's loop the queue is empty after each ACK, so this one is off the measured path; it
  is on every burst's.
- `commit` read what is in flight and the congestion window three times, and `prepare` twice when the window held a
  send back. Each now reads them once and reuses them.

No test or script number moved, and a trace of every ACK's timer, every commit's records and every detection, expiry
and prepare over the TCP unit tests, the scripts and the scenario runner's tests was the same line for line before and
after. The measured head also carries the fix wave's correction of a tail probe that never left (513b4f1), which adds
the test of one flag to every ACK of new data.

**The runs.** The machine, cores and kernel of the first rerun:

- `main` at 1aeddb9 in its worktree and the head, bbcd1dc, in place, each reconfigured (`cmake --preset release
  -DDO_BENCHMARKS=ON`) so that its files record its revision, and built with the `release` preset.
- Unprivileged, on 64 free hugepages reserved beforehand; a browser, two IDEs and a chat client open, the CPUs about
  95 % idle, as before.
- Three rounds, each a headline run of `main`, then one of the head, `--topology both --hop`, then a breakdown run of
  each in the same order, `--level 0 --breakdown --topology both`. The twelve runs took under a minute.
- Medians as in the first rerun: for each side a file of the field-by-field median of every row over its three runs,
  compared with `compare-benchmark.py`.

The files under `results/`:

- `2026-11-21-bbcd1dc-polaris.json`, `-run2` and `-run3` are the head's headline runs, and `-breakdown`,
  `-run2-breakdown` and `-run3-breakdown` the breakdown runs that followed each;
- `2026-11-21-1aeddb9-polaris-run4.json`, `-run5` and `-run6`, with `-run4-breakdown`, `-run5-breakdown` and
  `-run6-breakdown`, are `main`'s runs of this rerun, each made just before the head's of its round. The comparison
  reads these, not the first rerun's `main` files.

The 64-byte tick at level 0, cross-core, in nanoseconds:

| side              | run 1 p50 | run 2 p50 | run 3 p50 | median p50 | run 1 p99 | run 2 p99 | run 3 p99 | median p99 |
|-------------------|----------:|----------:|----------:|-----------:|----------:|----------:|----------:|-----------:|
| `main`, 1aeddb9   |       450 |       450 |       460 |        450 |       670 |       640 |       680 |        670 |
| cleanup, bbcd1dc  |       490 |       490 |       490 |        490 |       730 |       720 |       740 |        730 |

Its legs, from the breakdown runs, medians of three:

| side              | receive | ip | tcp | application | tcp-flush | queue-flush | round | tcp p99 | application p99 |
|-------------------|--------:|---:|----:|------------:|----------:|------------:|------:|--------:|----------------:|
| `main`, 1aeddb9   |     120 | 50 | 110 |         170 |        10 |          40 |   510 |     160 |             270 |
| cleanup, bbcd1dc  |     110 | 50 | 140 |         180 |        10 |          40 |   530 |     230 |             280 |

The same tick and its `tcp` leg in both reruns, medians of three, in nanoseconds:

| side                         | p50, first | p50, now | p99, first | p99, now | `tcp` p50, first | `tcp` p50, now | `tcp` p99, first | `tcp` p99, now |
|------------------------------|-----------:|---------:|-----------:|---------:|-----------------:|---------------:|-----------------:|---------------:|
| `main`, 1aeddb9              |        460 |      450 |        670 |      670 |              110 |            110 |              170 |            160 |
| step 5, 13cefd6 then bbcd1dc |        500 |      490 |        740 |      730 |              140 |            140 |              250 |            230 |

Over the rest of the headline, every level 0 and level 1 tick row is 30 to 70 ns slower at p50 than `main`'s, where
the first rerun had 40 to 60, and the gateway round at levels 0 and 1 is 10 to 20 ns slower, as before. Between the two
reruns `main`'s medians moved by at most 10 ns at p50 on every level 0 and level 1 row, tick and gateway; the head's
tick rows at levels 0 and 1 are 10 to 30 ns lower at p50 on nine of the twelve, the same on two, and 10 ns higher on
one. Against `main` the gap narrowed by 10 or 20 ns on six of the eight cross-core tick rows and held on the other two;
on the four same-core rows it narrowed by 10 ns on one and widened by 10 or 20 ns on three. The floor, which runs no
stack code, differed between the two binaries by up to 40 ns at p50 on one row (cross-core at 1024 B, 990 against
950 ns). Nothing here is beyond this machine's run-to-run noise on a single row.

**What is left.** The regression stands at 40 ns at p50 and 60 ns at p99, recorded here. The work the review could name
as plainly unnecessary is gone, and the gated row moved by one 10 ns step. Where the remaining 40 ns goes is still not
known: the first rerun's diagnostics, on 13cefd6, stand (per round 151 more instructions, 4.2 more L1 data misses and
7.3 more loads blocked by an older store; `ControlBlock` from 704 to 944 bytes; taking RACK's per-ACK update out gave
back 20 ns at p50), and no build with several edits together has been measured, so how the cost divides among the
scoreboard, RACK, the probe and the undo is unresolved. The proposal stands: an optimization pass of its own, measured
against these files, with the two kinds of change set out under the first rerun, the local ones (the layout of
`ControlBlock`, `Freed` and what is built from it passed without a round trip through memory, a freed entry reset field
by field) and a short path for an in-order ACK, which changes the order of an acknowledgement's steps. The author
decides on both.

### Rerun of step 6's first part: 2026-11-28, the hardening against `main`, host polaris

**The bar is met at p50 and missed at p99 in the headline runs.** The bar is no change beyond run-to-run noise, 10 to
20 ns, at p50 and p99 of the 64-byte tick at level 0, cross-core. Against `main` at the branch point, 7dae733, run
alternately with it, that tick is 490 ns at p50 on both sides, and 770 ns at p99 against 720 ns, +50 ns (medians of
three runs a side). The breakdown runs that followed each headline run do not show it: their round is 520 against
540 ns at p50 and 830 ns on both sides at p99, and the `tcp` leg 140 ns at p50 on both sides and 240 against 250 ns at
p99; no leg moved by more than one 10 ns step. Neither do runs of the gated configuration alone, below. No fix was
attempted.

**What the step changes on the measured path.** The first checks add to an in-order segment the comparison that tells
a segment with no room from an in-order one, which the edge test already makes, and to an in-order ACK one addition,
the sum of SND.UNA's advances; the bound on an old ACK, the limiter and the challenge are read only for a segment that
fails a check, which the venue never sends. A send adds nothing, and an open hashes twelve bytes once. The venue's ARP
entry differs between the sides as each side runs: the branch knows the venue from a static entry with learning off,
`main` seeds a learned entry before the run with lifetimes of 24 and 48 hours, which never refreshes within a run
either, so the kind of entry is not what the comparison measures. The sanity check's lists gained the step's drop and
refusal counters, and every run left them at zero.

**The runs.** The machine and cores of the recorded run, kernel 7.3.4:

- Both sides were built with the `release` preset and `-DDO_BENCHMARKS=ON`, each configured afresh so that its files
  record its revision: `main` at 7dae733 in a worktree, and the branch's head, 72df4da, in place. The commits after
  72df4da change documentation only.
- The runs were unprivileged, on 64 free hugepages reserved beforehand, with a browser and the desktop open and the
  CPUs about 98 % idle.
- There were three rounds. Each ran a headline run of `main`, then one of the branch, `--topology both --hop`, then a
  breakdown run of each in the same order, `--level 0 --breakdown --topology both`. The twelve runs took 30 seconds.
- Medians as in step 5's reruns: for each side a file of the field-by-field median of every row over its three runs,
  compared with `compare-benchmark.py`.

The files under `results/`:

- `2026-11-28-7dae733-polaris.json`, `-run2` and `-run3` are `main`'s headline runs, and `-breakdown`,
  `-run2-breakdown` and `-run3-breakdown` the breakdown runs that followed each;
- `2026-11-28-72df4da-polaris.json`, `-run2` and `-run3`, with `-breakdown`, `-run2-breakdown` and `-run3-breakdown`,
  are the branch's, each made just after `main`'s of its round.

The 64-byte tick at level 0, cross-core, in nanoseconds:

| side                | run 1 p50 | run 2 p50 | run 3 p50 | median p50 | run 1 p99 | run 2 p99 | run 3 p99 | median p99 |
|---------------------|----------:|----------:|----------:|-----------:|----------:|----------:|----------:|-----------:|
| `main`, 7dae733     |       480 |       490 |       490 |        490 |       720 |       680 |       730 |        720 |
| hardening, 72df4da  |       490 |       480 |       490 |        490 |       770 |       700 |       830 |        770 |

Its legs, from the breakdown runs, medians of three:

| side                | receive | ip | tcp | application | tcp-flush | queue-flush | round | tcp p99 | application p99 |
|---------------------|--------:|---:|----:|------------:|----------:|------------:|------:|--------:|----------------:|
| `main`, 7dae733     |     120 | 50 | 140 |         180 |        10 |          40 |   540 |     250 |             320 |
| hardening, 72df4da  |     110 | 40 | 140 |         180 |        10 |          40 |   520 |     240 |             310 |

Every row of the headline, medians of three, in nanoseconds:

| round   | level   | topology   | payload | `main` p50 | branch p50 |  +/- | `main` p99 | branch p99 |  +/- |
|---------|---------|------------|--------:|-----------:|-----------:|-----:|-----------:|-----------:|-----:|
| tick    | floor   | cross-core |      64 |        230 |        230 |    0 |        270 |        290 |  +20 |
| tick    | floor   | cross-core |     256 |        390 |        380 |  -10 |        450 |        450 |    0 |
| tick    | floor   | cross-core |    1024 |        960 |        950 |  -10 |       1200 |       1160 |  -40 |
| tick    | floor   | cross-core |    1448 |       1260 |       1260 |    0 |       1590 |       1550 |  -40 |
| tick    | floor   | same-core  |      64 |        100 |        100 |    0 |        140 |        130 |  -10 |
| tick    | floor   | same-core  |     256 |        250 |        240 |  -10 |        290 |        280 |  -10 |
| tick    | floor   | same-core  |    1024 |        810 |        800 |  -10 |        880 |        870 |  -10 |
| tick    | floor   | same-core  |    1448 |       1120 |       1110 |  -10 |       1200 |       1220 |  +20 |
| tick    | level 0 | cross-core |      64 |        490 |        490 |    0 |        720 |        770 |  +50 |
| tick    | level 0 | cross-core |     256 |        660 |        650 |  -10 |        880 |        970 |  +90 |
| tick    | level 0 | cross-core |    1024 |       1360 |       1340 |  -20 |       1720 |       1810 |  +90 |
| tick    | level 0 | cross-core |    1448 |       1720 |       1720 |    0 |       2100 |       2220 | +120 |
| tick    | level 0 | same-core  |      64 |        380 |        380 |    0 |        650 |        660 |  +10 |
| tick    | level 0 | same-core  |     256 |        530 |        540 |  +10 |        800 |        860 |  +60 |
| tick    | level 0 | same-core  |    1024 |       1170 |       1180 |  +10 |       1500 |       1570 |  +70 |
| tick    | level 0 | same-core  |    1448 |       1520 |       1530 |  +10 |       1870 |       1990 | +120 |
| tick    | level 1 | cross-core |      64 |        530 |        540 |  +10 |        830 |        900 |  +70 |
| tick    | level 1 | cross-core |     256 |        710 |        750 |  +40 |        990 |       1200 | +210 |
| tick    | level 1 | cross-core |    1024 |       1370 |       1420 |  +50 |       1770 |       1990 | +220 |
| tick    | level 1 | cross-core |    1448 |       1760 |       1760 |    0 |       2310 |       2350 |  +40 |
| gateway | floor   | cross-core |     128 |         60 |         60 |    0 |         80 |         80 |    0 |
| gateway | floor   | same-core  |     128 |         30 |         30 |    0 |         50 |         50 |    0 |
| gateway | level 0 | cross-core |     128 |        150 |        160 |  +10 |        250 |        270 |  +20 |
| gateway | level 0 | same-core  |     128 |        120 |        130 |  +10 |        210 |        220 |  +10 |
| gateway | level 1 | cross-core |     128 |        170 |        170 |    0 |        290 |        290 |    0 |
| hop     | -       | cross-core |       0 |         34 |         34 |    0 |         54 |         54 |    0 |

**The noise these files show.** `compare-benchmark.py` over a pair of runs of one binary flags 8 to 16 of `main`'s
headline percentiles and 22 to 31 of the branch's, and 24 to 38 of either side's breakdown percentiles (each of the
three pairs of each side). Over the two sides' medians it flags 19 of the headline's and 19 of the breakdown's.

- The p50 of the gated tick moved by one 10 ns step within either side, 480 to 490 ns. Its p99 ran from 680 to 730 ns
  over `main`'s three runs and from 700 to 830 ns over the branch's.
- In the branch's first and third headline runs the tick rows at levels 0 and 1 have a raised p90: 590 and 670 ns at
  64 B, level 0, cross-core, where every run of `main` has 510 to 530 ns, and 950 and 930 ns at 256 B, level 1, where
  `main` has 740 to 760 ns. That is the slower of the two modes described under "Known artefacts" arriving in longer
  bursts. The branch's second run has no such rise, and its gated tick is 480 ns at p50 and 700 ns at p99, inside
  `main`'s range.
- At 256 and 1024 B level 1's p50 moved by 40 and 50 ns, rows where the two modes move a median by a whole mode.

**What else was measured.** Two more sets, the same day; their files are not kept.

- The same three rounds with the branch first in each: the gated tick at 500 against 490 ns at p50 and 720 against
  670 ns at p99, medians of three, with a raised p90 in one of the branch's three runs, 730 ns, and in none of
  `main`'s.
- `--round tick --level 0 --payload 64`, five runs a side alternating, then the same with `--breakdown`: 480 against
  490 ns at p50 and 750 ns on both sides at p99; with `--breakdown`, the round at 520 against 530 ns at p50 and 760
  against 770 ns at p99, and the `tcp` leg at 130 against 140 ns at p50 and 220 ns on both sides at p99.

**What is left.** At p50 the bar is met in every set. At p99 the headline runs give +50 ns in both orders, while the
breakdown runs and the runs of the gated configuration alone, which go through the same code, give none. Whether the
branch makes the slower mode's bursts more frequent inside the 25-configuration matrix, or these headline runs caught
more of them by chance, is not established, and the cause of the bursts is still not identified. The number stands as
recorded. The second rerun, below, did not reproduce it.

### Second rerun of step 6's first part: 2026-11-28, after the sum's type changed, host polaris

**The bar is met at p50 and at p99.** Against `main` at the branch point, 7dae733, run alternately with it as in the
first rerun, the 64-byte tick at level 0, cross-core, is 490 ns at p50 on both sides, and 720 ns at p99 against
740 ns, 20 ns lower (medians of three runs a side). The breakdown runs agree: their round is 540 against 550 ns at p50
and 760 against 780 ns at p99, and the `tcp` leg 140 against 150 ns at p50 and 220 against 230 ns at p99. The first
rerun's +50 ns at p99 did not recur.

**What changed between the two reruns.** A review of the whole branch found nothing on the tick's path at the
instruction level and named the control block's layout as the plausible cause: the sum of SND.UNA's advances, a
`std::uint64_t`, had taken `SendSequence` from 32 to 40 bytes and its alignment from 4 to 8. The sum is now
`bytes_acked`, a `std::uint32_t` that stops at the top of 32 bits, which leaves `SendSequence` at 36 bytes and an
alignment of 4. The control block did not change with it: the member after `SendSequence` is 8-byte aligned, so it and
every member behind it sit where they sat in the first rerun. Against `main` that is 8 bytes further along as far as
the SACK blocks, and 24 bytes for what stands behind the answer limiter that follows them, the two timers among it;
over the benchmark's DPDK port the block is 968 bytes in both reruns and 944 on `main`. On the tick's path the change
puts a saturating 32-bit addition where a 64-bit one was; the minimum in the bound on an old ACK is read only for an
ACK below SND.UNA. The other commits between 72df4da and the measured head, 8c5ee5b, change what the IP brick's seed
answers, the TCP stack's constructor, tests and comments, none of them on the tick's path.

**What this does and does not establish.** The first rerun's rise at p99 is not reproduced: here the gated tick's p99
runs from 710 to 760 ns over the branch's three runs and over `main`'s alike, and no run of either side has the raised
p90 that two of the branch's first three had; the gated row's p90 is 520 ns in all six. Since every member behind
`SendSequence` sits where it did in the first rerun, this set does not test the layout suspicion, and it does not show
that the change of type removed anything. It shows the branch at `main`'s p99 in a set where neither side caught the
slower mode's bursts on the gated row; it does not say why the first rerun's headline runs caught more of them on the
branch's side, and the cause of the bursts is still not identified.

**The runs.** The machine, cores and kernel of the first rerun:

- `main`'s binary is the first rerun's, built at 7dae733 and not rebuilt. The branch was configured afresh at its head,
  8c5ee5b (`cmake --preset release -DDO_BENCHMARKS=ON`), so that its files record its revision, and built with the
  `release` preset.
- The runs were unprivileged, on 64 free hugepages reserved beforehand, with a browser and the desktop open and the
  CPUs about 98 % idle.
- There were three rounds, in the first rerun's order: a headline run of `main`, then one of the branch,
  `--topology both --hop`, then a breakdown run of each in the same order, `--level 0 --breakdown --topology both`. The
  twelve runs took 30 seconds.
- Medians as in the first rerun: for each side a file of the field-by-field median of every row over its three runs,
  compared with `compare-benchmark.py`.

The files under `results/`:

- `2026-11-28-7dae733-polaris-run4.json`, `-run5` and `-run6`, with `-run4-breakdown`, `-run5-breakdown` and
  `-run6-breakdown`, are `main`'s runs of this rerun, each made just before the branch's of its round. The comparison
  reads these, not the first rerun's `main` files.
- `2026-11-28-8c5ee5b-polaris.json`, `-run2` and `-run3`, with `-breakdown`, `-run2-breakdown` and `-run3-breakdown`,
  are the branch's.

The 64-byte tick at level 0, cross-core, in nanoseconds:

| side                | run 1 p50 | run 2 p50 | run 3 p50 | median p50 | run 1 p99 | run 2 p99 | run 3 p99 | median p99 |
|---------------------|----------:|----------:|----------:|-----------:|----------:|----------:|----------:|-----------:|
| `main`, 7dae733     |       490 |       490 |       490 |        490 |       710 |       740 |       760 |        740 |
| hardening, 8c5ee5b  |       490 |       490 |       490 |        490 |       710 |       720 |       760 |        720 |

Its legs, from the breakdown runs, medians of three:

| side                | receive | ip | tcp | application | tcp-flush | queue-flush | round | tcp p99 | application p99 |
|---------------------|--------:|---:|----:|------------:|----------:|------------:|------:|--------:|----------------:|
| `main`, 7dae733     |     120 | 50 | 150 |         180 |        10 |          40 |   550 |     230 |             280 |
| hardening, 8c5ee5b  |     110 | 50 | 140 |         170 |        10 |          40 |   540 |     220 |             260 |

The same tick and its `tcp` leg in both reruns, medians of three, in nanoseconds:

| side                            | p50, first | p50, now | p99, first | p99, now | `tcp` p50, first | `tcp` p50, now | `tcp` p99, first | `tcp` p99, now |
|---------------------------------|-----------:|---------:|-----------:|---------:|-----------------:|---------------:|-----------------:|---------------:|
| `main`, 7dae733                 |        490 |      490 |        720 |      740 |              140 |            150 |              250 |            230 |
| hardening, 72df4da then 8c5ee5b |        490 |      490 |        770 |      720 |              140 |            140 |              240 |            220 |

Every row of the headline, medians of three, in nanoseconds:

| round   | level   | topology   | payload | `main` p50 | branch p50 |  +/- | `main` p99 | branch p99 |  +/- |
|---------|---------|------------|--------:|-----------:|-----------:|-----:|-----------:|-----------:|-----:|
| tick    | floor   | cross-core |      64 |        240 |        230 |  -10 |        280 |        280 |    0 |
| tick    | floor   | cross-core |     256 |        390 |        380 |  -10 |        450 |        440 |  -10 |
| tick    | floor   | cross-core |    1024 |        950 |        970 |  +20 |       1150 |       1180 |  +30 |
| tick    | floor   | cross-core |    1448 |       1250 |       1260 |  +10 |       1410 |       1500 |  +90 |
| tick    | floor   | same-core  |      64 |        100 |        110 |  +10 |        140 |        140 |    0 |
| tick    | floor   | same-core  |     256 |        240 |        250 |  +10 |        280 |        290 |  +10 |
| tick    | floor   | same-core  |    1024 |        810 |        810 |    0 |        870 |        870 |    0 |
| tick    | floor   | same-core  |    1448 |       1120 |       1120 |    0 |       1180 |       1200 |  +20 |
| tick    | level 0 | cross-core |      64 |        490 |        490 |    0 |        740 |        720 |  -20 |
| tick    | level 0 | cross-core |     256 |        660 |        660 |    0 |        920 |        930 |  +10 |
| tick    | level 0 | cross-core |    1024 |       1320 |       1320 |    0 |       1670 |       1670 |    0 |
| tick    | level 0 | cross-core |    1448 |       1680 |       1690 |  +10 |       2060 |       2080 |  +20 |
| tick    | level 0 | same-core  |      64 |        390 |        390 |    0 |        590 |        620 |  +30 |
| tick    | level 0 | same-core  |     256 |        540 |        550 |  +10 |        770 |        850 |  +80 |
| tick    | level 0 | same-core  |    1024 |       1180 |       1180 |    0 |       1490 |       1480 |  -10 |
| tick    | level 0 | same-core  |    1448 |       1530 |       1530 |    0 |       1900 |       1870 |  -30 |
| tick    | level 1 | cross-core |      64 |        540 |        550 |  +10 |        880 |        860 |  -20 |
| tick    | level 1 | cross-core |     256 |        720 |        720 |    0 |       1030 |       1050 |  +20 |
| tick    | level 1 | cross-core |    1024 |       1360 |       1370 |  +10 |       1730 |       1810 |  +80 |
| tick    | level 1 | cross-core |    1448 |       1720 |       1730 |  +10 |       2160 |       2210 |  +50 |
| gateway | floor   | cross-core |     128 |         60 |         60 |    0 |         80 |         80 |    0 |
| gateway | floor   | same-core  |     128 |         30 |         30 |    0 |         50 |         50 |    0 |
| gateway | level 0 | cross-core |     128 |        160 |        160 |    0 |        240 |        230 |  -10 |
| gateway | level 0 | same-core  |     128 |        120 |        130 |  +10 |        190 |        220 |  +30 |
| gateway | level 1 | cross-core |     128 |        180 |        180 |    0 |        260 |        270 |  +10 |
| hop     | -       | cross-core |       0 |         34 |         34 |    0 |         54 |         60 |   +6 |

**The noise these files show.** `compare-benchmark.py` over a pair of runs of one binary flags 3 to 9 of `main`'s
headline percentiles and 3 to 10 of the branch's, and 5 to 8 of `main`'s breakdown percentiles and 5 to 15 of the
branch's (each of the three pairs of each side), fewer than in the first rerun. Over the two sides' medians it flags 4
of the headline's and 1 of the breakdown's. No p50 of a level 0 or level 1 row moved by more than one 10 ns step. The
largest moves are at p99, +80 to +90 ns on three rows, one of them the floor's at 1448 B cross-core, which runs no stack
code.

### ICMP handling on 2026-12-14

The 64-byte level 0 cross-core tick took 509 ns at p50 and 769 ns at p99 with ICMP handling, compared
with 519 ns and 769 ns at the branch point. These are the medians of three runs per revision on polaris
with the release preset, cores 2 and 3, 64 reserved hugepages, 10,000 warm-up and 100,000 measured rounds
per configuration. The revisions alternated, starting with the base. Each cell below lists the three runs
in nanoseconds. The TCP leg comes from the separate breakdown runs.

| Revision | Tick p50 | Tick p99 | TCP leg p50 | TCP leg p99 |
|---|---|---|---|---|
| [33bbfe2](results/2026-12-14-33bbfe2-polaris.json) | 519, 519, 509 | 759, 789, 769 | 149, 149, 159 | 259, 249, 259 |
| [15fec4e](results/2026-12-14-15fec4e-polaris.json) | 509, 509, 509 | 769, 779, 769 | 139, 149, 139 | 249, 249, 249 |

In [results](results/), the second and third runs have `-run2` and `-run3` before the extension.
The corresponding breakdown files add `-breakdown`.

The full matrix flagged differences on individual runs. Three median p99 changes exceeded both 5% and
20 ns. To check whether they repeated, we ran five further alternating pairs with 30,000 warm-up and
300,000 measured rounds per configuration, using `--round gateway` and, separately,
`--round tick --level 0 --topology same --payload 64`. The table gives median p99 in nanoseconds.

| Configuration | Matrix base | Matrix ICMP | Focused base | Focused ICMP |
|---|---:|---:|---:|---:|
| Gateway level 0 | 249 | 279 | 259 | 259 |
| Gateway level 1 | 269 | 319 | 299 | 309 |
| Same-core 64-byte tick level 0 | 649 | 699 | 669 | 669 |

The larger differences did not recur in the focused runs. These tests measure the ordinary path over rings.
The [Linux TCP comparison](linux-tcp.md) measures throughput and round-trip latency under netem.

### Established TCP on 2026-12-25

The [stock comparison](established-tcp.md#the-shipped-benchmark) reruns the baseline commands
at `d94e35e` and `d1e243b` on CPUs 2 and 3. The 64-byte cross-core tick improved from 499 to
399 ns at p50 on the brick and from 554 to 439 ns on the runtime. The gateway round for a
128-byte order improved from 159 to 124 ns on the brick and from 179 to 139 ns on the runtime.
The measurements use queued delivery and the ordinary writer on both builds.

The [separate breakdown](results/2026-12-25-established/stock/comparison.csv) put the
64-byte brick's TCP stage at 149 and 89 ns and the application stage at 179 and 139 ns.
The extra clock reads change the interval. Use the headline files to compare total latency.

### Last-flow cache build comparison on 2026-12-24

[Results](results/2026-12-24-e9112b6-last-flow-opt-in.csv) compare `USE_TCP_LAST_FLOW_CACHE=OFF` (the new default)
and `ON` with the same sources based on `e9112b6`. In the instruction-counting build,
the enabled executable’s `.text` matched the earlier always-on build byte for byte.

On both the direct brick and the persistent runtime, enabling the cache saved 113
instructions to TX on one flow. It added 11 when switching every tick between 2, 16
or 256 flows. With 16 consecutive ticks on each of 16 flows it saved 114 at the median.
The file separates the first tick after a switch from the following 15 hits.

Each run used software DPDK rings, static neighbours, software checksums, one 64-byte
tick in flight and a 128-byte reply. After 16,384 warm-ups, each case measured 65,536
replies in each of three instruction runs and 131,072 in each of six separate timing runs
per build. The file reports medians of run percentiles and paired changes (ON minus OFF).
Timing uses one link layout per build on a shared host. When host load rose during the
fourth timing round, we excluded its ten runs and repeated the whole round after the
host was idle again.

### Reusing the last indexed flow on 2026-12-22

The [results](results/2026-12-22-b93f77f-last-flow.csv) compare `d9ad138` → `b93f77f` with the direct brick
and the persistent runtime. Each 64-byte tick acknowledges the preceding 128-byte order on that
connection. The peer rotates after the stated number of ticks. There is one request outstanding globally.

| Application | Flows | Ticks per flow | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|---:|
| Brick | 1 | 1 | 3,943 → 3,833 | 270 → 265 | 415 → 400 |
| Brick | 2 | 1 | 3,943 → 3,957 | 270 → 270 | 410 → 415 |
| Brick | 8 | 1 | 3,944 → 3,958 | 265 → 260 | 425 → 420 |
| Brick | 16 | 1 | 3,944 → 3,958 | 270 → 260 | 405 → 415 |
| Brick | 16 | 16 | 3,944 → 3,833 | 270 → 260 | 405 → 395 |
| Brick | 256 | 1 | 3,954 → 3,968 | 270 → 270 | 410 → 420 |
| Runtime | 1 | 1 | 4,135 → 4,025 | 290 → 280 | 440 → 430 |
| Runtime | 2 | 1 | 4,135 → 4,149 | 290 → 280 | 445 → 455 |
| Runtime | 8 | 1 | 4,148 → 4,162 | 290 → 280 | 445 → 450 |
| Runtime | 16 | 1 | 4,148 → 4,162 | 290 → 280 | 450 → 440 |
| Runtime | 16 | 16 | 4,148 → 4,037 | 290 → 280 | 450 → 430 |
| Runtime | 256 | 1 | 4,164 → 4,178 | 290 → 290 | 455 → 460 |

The receiver checks current membership and the full key before reusing the last slot. A single hot
connection saved 110 instructions to TX. Alternating two connections added 14 instructions. The original
out-of-line control saved 93 on a hit and added 27 on a miss. Inlining this lookup reduced both costs.
At 16 ticks per flow the first tick switches connections and the following 15 hit. The result file includes
the two groups separately. The instruction break-even estimate of 14 / (110 + 14) depends on this build.

The file labels the adopted control `base` and this candidate `fi`. Both use software DPDK rings,
static neighbours, software checksums, timestamps, SACK permission and window scaling. RX return
to TX acceptance is the main interval. Each cell is the median of three runs of 65,536 replies
for instructions or eight separate runs of 131,072 for time. Each run discards 16,384 warm-ups.
Times are quantized to about 10 ns on this shared Ryzen 5 7600X host.

### Timer polling and first sends on 2026-12-22

The [results](results/2026-12-22-34e8da6-timer.csv) compare `dd93d0a` (`base`) with `34e8da6` (`timer`).
The peer rotates through active connections after the stated burst of ticks. One tick elicits
one 128-byte order, with one request outstanding globally.

| Application | Flows | Burst | Tick bytes | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|---:|---:|
| Brick | 1 | 1 | 64 | 3,542 → 3,480 | 240 → 250 | 385 → 380 |
| Brick | 2 | 1 | 64 | 3,666 → 3,604 | 250 → 260 | 395 → 405 |
| Brick | 8 | 1 | 64 | 3,667 → 3,605 | 250 → 260 | 400 → 395 |
| Brick | 16 | 1 | 64 | 3,667 → 3,605 | 250 → 260 | 390 → 400 |
| Brick | 16 | 16 | 64 | 3,542 → 3,480 | 240 → 250 | 385 → 380 |
| Brick | 256 | 1 | 64 | 3,677 → 3,615 | 250 → 260 | 415 → 400 |
| Runtime | 1 | 1 | 64 | 3,734 → 3,709 | 280 → 280 | 425 → 425 |
| Runtime | 2 | 1 | 64 | 3,858 → 3,833 | 290 → 280 | 440 → 435 |
| Runtime | 8 | 1 | 64 | 3,871 → 3,846 | 285 → 280 | 450 → 440 |
| Runtime | 16 | 1 | 64 | 3,871 → 3,846 | 285 → 270 | 455 → 445 |
| Runtime | 16 | 16 | 64 | 3,746 → 3,721 | 280 → 270 | 445 → 420 |
| Runtime | 256 | 1 | 64 | 3,887 → 3,862 | 290 → 280 | 460 → 450 |

The wheel skips a poll inside the current tick when the due list is empty. Cancellation
unlinks a node immediately. TCP uses the first successful send to establish that a segment is
in flight. The timer still stops on a drained flight. Rearming still appends to the tail of the
selected slot. The runtime advances its wheel after TX, so the full step in the
file includes savings outside the TX interval.

The one-flow timer-only brick was 10 ns slower at p50 in this build. Across eight shuffled
link layouts with four blocks per layout, the paired median p50 change was zero for both
applications. Timer savings in instructions did not reliably predict median latency.

Each cell is the median of three run medians for instructions and eight separate run percentiles
for time. Runs measure 65,536 or 131,072 exchanges respectively after 16,384 warm-ups. RX return
to local TX acceptance on a software DPDK ring includes the application and software checksums.
The Ryzen 5 7600X ran the stack on CPU 2 and the peer on CPU 3. Timestamps, SACK permission,
scaling and static neighbours were enabled. Timing granularity is roughly 10 ns.

### Ordinary ACKs on 2026-12-21

On polaris we tried [#44](https://github.com/MindSpectre/Aloe/issues/44) separately. Advancing RACK
once per plain cumulative ACK reduced the instruction count more for eight orders than for one.
The stock 64-byte tick was 10 to 20 ns slower at p50 in each of six paired runs, so we dropped
the extra queue counter and the batched RACK advance. The retained experiment shortens ordinary
ACKs and the retirement of a single original segment. It keeps the existing per-entry RACK callback.

The [focused runs](results/2026-12-21-ack-polaris.csv) use the release preset, CPUs 2 and 3, hugepages,
10,000 warm-ups and 100,000 measured rounds. Order within each pair alternated. These are the
medians of the run percentiles in ns for the 64-byte cross-core tick at level 0, with four additional
pairs for the TCP leg from `--breakdown`.

| Build | Tick p50 | Tick p99 | TCP p50 | TCP p99 |
|---|---:|---:|---:|---:|
| d94e35e, six pairs | 485 | 760 | 140 | 250 |
| #44 alone | 500 | 750 | 160 | 260 |
| d94e35e, ten pairs | 490 | 735 | 150 | 245 |
| 6377719, ten pairs | 470 | 680 | 130 | 200 |

In the ten pairs the median within-pair p50 saving was 20 ns, with a lower p50 in
10 pairs. The p99 saving ranged from -30 to 150 ns.
The complete stock runs for [d94e35e](results/2026-12-21-d94e35e-polaris.json) and
[6377719](results/2026-12-21-6377719-polaris.json) have `-run2` and `-run3` siblings
and a `-breakdown` file per run.

[Instruction counts](results/2026-12-21-ack-polaris-instructions.csv) are from a separate single-flow
diagnostic with the application fold omitted. It reads one pinned user-mode perf event with RDPMC
around either ACK processing or the whole response from RX return through TX submission.
The following medians include counter overhead. The peer sends a 64-byte tick for each 128-byte
order and advances the ACK every one, two, four or eight orders.

| ACK interval | d94e35e | #44 alone | 6377719 |
|---|---:|---:|---:|
| 1 order covered | 1204 | 1185 | 941 |
| 2 orders covered | 1496 | 1429 | 1296 |
| 4 orders covered | 2080 | 1917 | 1880 |
| 8 orders covered | 3248 | 2893 | 3048 |
| Data with unchanged ACK and window, every fourth tick advances | 495 | 490 | 180 |
| Standalone ACK of one order, same core | 1209 | — | 941 |

The whole response with one order acknowledged per tick went from 5250 to
4987 instructions. The ring measurements include software checksums. Host scheduling
affects the tails, and the benchmark covers clean exchanges only.

The 64-byte tick also improved from 490 to 470 ns at p50 across the three full runs. Both
versions measured 700 ns at p99 in that series. The focused p99 improvement did not repeat.
On the same workload without the handoff or the application fold, an independent eight-run
comparison measured 350 ns at p50 for the base, 340 ns for the experiment and 240 ns for lwIP
2.2.1 with raw callbacks. The two stacks differ in timer behavior and buffer handling.

Two batched diagnostic attempts failed the strict sequence check and passed on repeat.
In a separate control, a 2 ms pause before tick 102 with ACKs every four orders caused both
versions to send a tail probe repeating order 101 in all five pairs. The original two attempts
had no probe trace, so their exact cause is unknown. The timing tables cover clean runs only.

### Software checksum vectorization on 2026-12-22

The [results](results/2026-12-22-61628a8-checksum.csv) compare `dd93d0a` (`base`) with `61628a8` (`checksum`).
The peer rotates through active connections after the stated burst of ticks. One tick elicits
one 128-byte order, with one request outstanding globally.

| Application | Flows | Burst | Tick bytes | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|---:|---:|
| Brick | 1 | 1 | 64 | 3,542 → 3,174 | 240 → 220 | 385 → 350 |
| Brick | 2 | 1 | 64 | 3,666 → 3,298 | 250 → 230 | 395 → 380 |
| Brick | 8 | 1 | 64 | 3,667 → 3,299 | 250 → 230 | 400 → 365 |
| Brick | 16 | 1 | 64 | 3,667 → 3,299 | 250 → 230 | 390 → 370 |
| Brick | 16 | 16 | 64 | 3,542 → 3,174 | 240 → 220 | 385 → 350 |
| Brick | 256 | 1 | 64 | 3,677 → 3,309 | 250 → 230 | 415 → 370 |
| Brick | 1 | 1 | 16 | 3,455 → 3,147 | 240 → 220 | 360 → 350 |
| Brick | 1 | 1 | 65 | 3,550 → 3,181 | 240 → 220 | 380 → 350 |
| Brick | 1 | 1 | 256 | 3,890 → 3,282 | 260 → 230 | 405 → 370 |
| Brick | 1 | 1 | 1448 | 6,095 → 4,005 | 390 → 260 | 595 → 425 |
| Runtime | 1 | 1 | 64 | 3,734 → 3,366 | 280 → 240 | 425 → 370 |
| Runtime | 2 | 1 | 64 | 3,858 → 3,490 | 290 → 250 | 440 → 395 |
| Runtime | 8 | 1 | 64 | 3,871 → 3,503 | 285 → 250 | 450 → 405 |
| Runtime | 16 | 1 | 64 | 3,871 → 3,503 | 285 → 250 | 455 → 400 |
| Runtime | 16 | 16 | 64 | 3,746 → 3,378 | 280 → 240 | 445 → 385 |
| Runtime | 256 | 1 | 64 | 3,887 → 3,519 | 290 → 260 | 460 → 415 |
| Runtime | 1 | 1 | 16 | 3,647 → 3,339 | 270 → 240 | 420 → 380 |
| Runtime | 1 | 1 | 65 | 3,742 → 3,373 | 280 → 240 | 415 → 375 |
| Runtime | 1 | 1 | 256 | 4,082 → 3,474 | 310 → 240 | 460 → 390 |
| Runtime | 1 | 1 | 1448 | 6,287 → 4,197 | 420 → 280 | 635 → 455 |

The checksum loop reads unaligned words with fixed-size copies and swaps the bytes on
little-endian targets. In this Clang build the compiler generated packed shuffles and additions.
The one-flow brick fell from 254 to 127 instructions in TCP checksum verification, and from
437 to 216 in TX checksum completion. The original byte reader handles constant evaluation
and other byte orders. The unfolded sum and odd trailing byte follow the same rules.

Across eight shuffled link layouts with four blocks per layout on one 64-byte flow, the
checksum loop improved p50 in 62 of 64 comparisons across the brick and runtime. This test
exercised software checksums. NIC checksum offload can remove that work.

Each cell is the median of three run medians for instructions and eight separate run percentiles
for time. Runs measure 65,536 or 131,072 exchanges respectively after 16,384 warm-ups. RX return
to local TX acceptance on a software DPDK ring includes the application and software checksums.
The Ryzen 5 7600X ran the stack on CPU 2 and the peer on CPU 3. Timestamps, SACK permission,
scaling and static neighbours were enabled. Timing granularity is roughly 10 ns.

### Direct receive delivery on 2026-12-21

A separate ring experiment on polaris at `fa4b1a7` compared the [direct callback](../architecture/tcp.md#direct-application-delivery)
with the two-argument receive loop in the same executable and with lwIP 2.2.1 using its raw callbacks.
The interval begins after the device returns a frame on CPU 2 and ends when TX accepts the response.
CPU 3 drives the venue. Each tick carries a round number and acknowledges the preceding order on its flow.
The application reads the number and writes a 128-byte order. This experiment omits the stock benchmark's
venue handoff and application fold. Its absolute latency belongs to this workload only.

The [matrix](results/2026-12-21-fa4b1a7-delivery.csv) below shows the median of 12 run medians
in ns, 131,072 measured ticks per run after at least 16,384 warm-ups. The input is 64 bytes.
There is one request in progress globally. The first four rows rotate after every response.
Two [controls](results/2026-12-21-fa4b1a7-controls.csv) with eight runs each separate connection
count from how often traffic changes connections.

| Established flows and access order | Queued | Direct | lwIP |
|---|---:|---:|---:|
| 1 | 340 | 320 | 270 |
| 16, cyclic | 320 | 300 | 280 |
| 256, cyclic | 320 | 295 | 710 |
| 4,096, cyclic | 330 | 310 | 9340 |
| 4,096, one active | 310 | 300 | 240 |
| 4,096, uniform random | 320 | 310 | 10855 |

Across six runs counting instructions separately, one flow retired 4,826 instructions per response
through the queue and 4,674 through the handler. The 24-byte receive node includes the 8-byte packet
handle. No payload copy is involved in queueing. Probes around insertion and consumption counted 97
and 170 instructions respectively, including packet release in the second interval. Direct delivery still
returns the packet, measured at 52 instructions. Each interval includes about seven instructions of
probe cost. The net 152-instruction saving comes from the two endpoints of the whole response.

The ordinary loop compiled alone against `4f2eec6` and `fa4b1a7` measured 4813
and 4826 instructions respectively, with p50 of 330 and
330 ns. In the matrix the callback improved the 64-byte single-flow median in all
12 pairs. Both paths measured 550 ns at p99. For a 1,448-byte input, p50 moved from 480 to 460 ns
and p99 from 785 to 815 ns. The [paired results](results/2026-12-21-fa4b1a7-pairs.csv)
also include 16 consecutive ticks per flow.

lwIP looks up an active connection in a list and moves each match to the front. Strict rotation through
thousands of connections is an especially costly order for that search. The comparison uses lwIP's
internal heap, a custom receive pbuf and copied output. All paths use software checksums, static
neighbors, timestamps, SACK permission and window scaling. The machine was shared. The results do
not measure physical NIC latency, simultaneous requests or throughput.

### ACK credit after a full drain on 2026-12-22

The [results](results/2026-12-22-7e039c4-ack-credit.csv) compare `39a1f81` → `7e039c4`. A tick carries 64 bytes and
acknowledges the previous 128-byte order on its connection. The venue rotates among established
connections, with one request outstanding globally. The application uses direct delivery and an
in-place writer. The runtime reader remains parked after each fully consumed tick.

| Application | Flows | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|
| Brick | 1 | 4,153 → 4,104 | 290 → 280 | 480 → 475 |
| Brick | 8 | 4,154 → 4,105 | 280 → 280 | 480 → 480 |
| Brick | 16 | 4,154 → 4,105 | 280 → 280 | 470 → 475 |
| Brick | 256 | 4,164 → 4,115 | 290 → 290 | 500 → 470 |
| Runtime | 1 | 4,345 → 4,296 | 300 → 300 | 510 → 505 |
| Runtime | 8 | 4,358 → 4,309 | 300 → 290 | 520 → 520 |
| Runtime | 16 | 4,358 → 4,309 | 290 → 290 | 520 → 510 |
| Runtime | 256 | 4,374 → 4,325 | 300 → 300 | 525 → 535 |

An independent control on the brick holds the acknowledgement number between full advances.
These rows measure just the tick carrying the advancing ACK. The file also includes the
intervening ticks and the full loop return.

| Orders acknowledged | Instructions | p50 ns | p99 ns |
|---:|---:|---:|---:|
| 1 | 4,160 → 4,111 | 290 → 280 | 470 → 465 |
| 2 | 4,388 → 4,339 | 300 → 300 | 510 → 505 |
| 4 | 4,772 → 4,723 | 350 → 350 | 570 → 585 |
| 8 | 5,540 → 5,491 | 430 → 420 | 670 → 675 |

The `cap` variant skips the second writable-credit calculation when the first already offered
one payload MSS. A smaller offer still needs both readings. The control is `base`.

The Ryzen 5 7600X runs the stack on CPU 2 and the venue on CPU 3 over DPDK software rings.
Intervals start at RX return and stop at device TX acceptance. Timing entries are medians of
eight run percentiles in the ordinary series and six in the control, 131,072 ticks per run.
Instruction counts are medians of four and three run medians, 65,536 ticks per run. Every run
discards 16,384 warm-ups. The timing resolution is about 10 ns. Measurements exclude physical
NIC latency and simultaneous load. Eight attempts across the cadence builds failed the strict
peer sequence check and were repeated. The tables cover completed runs. In a separate diagnostic
both the parent and the combined build reproduced the symptom when a tail probe repeated the
previous order. Those eight attempts did not record probes, so their precise cause is unknown.

### Empty packet cleanup on 2026-12-22

The [measurements](results/2026-12-22-31f4ceb-packet.csv) compare `8f0f7bb` → `31f4ceb`. This branch contains
only its own change. The direct brick and persistent runtime both encode in place. A venue on
CPU 3 sends one 64-byte tick at a time, rotating through established flows on CPU 2. TX ends
when the software ring accepts the 128-byte response. Step ends on loop return. Both start
after RX returns. The host is a Ryzen 5 7600X.

| Path | Flows | Instructions to TX | TX p50 ns | TX p99 ns | Step p50 ns | Faster / tied / slower at TX p50 |
|---|---:|---:|---:|---:|---:|---:|
| Brick | 1 | 4,455 → 4,221 | 320 → 300 | 510 → 500 | 330 → 320 | 7 / 0 / 1 |
| Brick | 16 | 4,456 → 4,222 | 300 → 300 | 515 → 490 | 310 → 310 | 4 / 3 / 1 |
| Brick | 256 | 4,466 → 4,232 | 290 → 300 | 530 → 500 | 310 → 310 | 0 / 3 / 5 |
| Brick | 4,096 | 4,466 → 4,232 | 290 → 290 | 595 → 575 | 300 → 300 | 1 / 7 / 0 |
| Runtime | 1 | 4,753 → 4,413 | 330 → 310 | 550 → 510 | 360 → 340 | 8 / 0 / 0 |
| Runtime | 16 | 4,766 → 4,426 | 330 → 310 | 550 → 500 | 350 → 330 | 8 / 0 / 0 |
| Runtime | 256 | 4,782 → 4,442 | 340 → 310 | 585 → 520 | 360 → 340 | 8 / 0 / 0 |
| Runtime | 4,096 | 4,782 → 4,442 | 350 → 330 | 835 → 750 | 375 → 350 | 8 / 0 / 0 |

The packet change leaves the null check at the call site and puts DPDK release behind a
non-inlined helper. A trace of one warmed brick exchange found 11 calls on empty handles in
the parent, plus one nonempty call. The candidate called the new helper only twice, for
nonempty handles. The compiler also changed inlining elsewhere, including the release of the
incoming buffer.

Each timing entry is the median of eight run percentiles with 131,072 measured ticks each.
Instruction medians use four separate runs of 65,536 ticks each. All runs discard 16,384
warm-up ticks. The timing step is about 10 ns. A reduction in instructions alone does not
establish lower latency. The ring pair cannot establish sustained concurrent throughput
or physical NIC latency.

### Single-operation send on 2026-12-21

At `a8749e6` the [in-place writer](../architecture/tcp.md#sending-one-segment-in-place)
encodes a 128-byte order in a single call. The adopted application at `e551c49` used
`prepare(128)`, filled the packet and called `commit(128)`. Both receive the 64-byte tick
directly. The runtime completes one receive and rearms it after each tick.

The [series](results/2026-12-21-a8749e6-send.csv) and [paired differences](results/2026-12-21-a8749e6-send-pairs.csv)
use one established tick at a time in round-robin order on DPDK software rings, on CPUs 2 and 3
of the Ryzen 5 7600X. The table reads baseline → candidate. Timing starts at RX return.
TX ends at device acceptance and step includes the remaining application and loop work.
Each timing entry is the median of ten run percentiles over 131,072 exchanges each. Instruction
counts are medians of five run medians over 65,536 exchanges each. Every run discards 16,384
warm-ups. Positive paired savings favor the candidate. A difference near 10 ns is about one
clock step. This workload excludes wire latency and measures one outstanding request globally.

| Application | Flows | TX p50 ns | TX p99 ns | Step p50 ns | Step p99 ns | Step instructions |
|---|---:|---:|---:|---:|---:|---:|
| Brick | 1 | 320 → 320 | 510 → 505 | 340 → 340 | 525 → 525 | 4,725 → 4,507 |
| Brick | 16 | 290 → 310 | 520 → 495 | 310 → 320 | 540 → 505 | 4,726 → 4,508 |
| Brick | 256 | 290 → 310 | 540 → 505 | 310 → 320 | 550 → 515 | 4,736 → 4,518 |
| Brick | 4,096 | 300 → 310 | 585 → 650 | 310 → 330 | 605 → 665 | 4,736 → 4,518 |
| Runtime | 1 | 360 → 350 | 580 → 560 | 400 → 400 | 680 → 660 | 5,750 → 5,532 |
| Runtime | 16 | 350 → 345 | 590 → 570 | 400 → 400 | 690 → 670 | 5,805 → 5,587 |
| Runtime | 256 | 360 → 350 | 590 → 580 | 410 → 410 | 690 → 680 | 5,827 → 5,609 |
| Runtime | 4,096 | 395 → 365 | 830 → 750 | 465 → 425 | 965 → 855 | 5,827 → 5,609 |

At 256 connections the writer removed 218 instructions in the brick
and 218 in the runtime over the entire step. The original two calls
on the changed implementation saved 14 instructions in the runtime.
This control matters because extracting the common helpers in an earlier trial added 57
instructions to the old path. The recorded implementation keeps the packet local and inlines the
shared helpers. The `base`, `split` and `send` rows denote the adopted implementation,
the old calls on the candidate, and the new writer respectively. The `lwip` rows use the
2.2.1 raw callback. Strict round-robin traffic is unfavorable to its active list.

The instruction count fell in every cell. Latency depended on the build. With separate
executables the brick step median rose from 310 to 320 ns at 256 flows and from 310 to
330 ns at 4,096. A [same-binary control](results/2026-12-21-a8749e6-send-layout.csv) chose between the two
calls in a single executable on this branch. It saved 195 instructions in both applications
and reduced the brick median from 320 to 300 ns and from 310 to 300 ns respectively, winning
eight of eight pairs at each size. Its runtime step median was unchanged at 256. This reversal
precludes a general brick latency claim. The control used eight timing and four counter pairs
per condition with the same sample sizes.

### Runtime direct receive on 2026-12-21

At `46fec15` the [receive sender](../architecture/runtime.md#direct-receive) can build a reply during
TCP input. A parked `readable(64)` wakes the task on the ready queue before it builds that reply.
The new handler can submit the same order at the earlier queue flush, then return the consumed count to
the task during `run_once`. A new receive parks for the next tick.

The [results](results/2026-12-21-46fec15-runtime.csv) come from one shard with one coroutine task per connection.
All sessions are established before warm-up. The venue offers a single 64-byte tick at a time,
rotating through the connections, and validates a 128-byte reply. Timing starts on CPU 2 when the
device returns the tick. We record when TX accepts the order and when the shard step returns.
The venue runs on CPU 3. These are medians of run percentiles in ns over ten blocks with
131,072 measured ticks each. The harness omits the venue handoff and the application fold.

| Flows | Readable TX p50 | Receive TX p50 | Readable TX p99 | Receive TX p99 | Readable step p50 | Receive step p50 |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 390 | 350 | 665 | 580 | 400 | 400 |
| 16 | 380 | 345 | 670 | 590 | 390 | 400 |
| 256 | 390 | 350 | 685 | 610 | 400 | 410 |
| 4,096 | 405 | 370 | 905 | 770 | 420 | 435 |

The [paired observations](results/2026-12-21-46fec15-runtime-paired.csv) show an earlier median reply in ten of ten
blocks at 256 flows and eight of ten at 4,096. At 256 flows, five separate instruction runs measured
5,754 to TX through `readable` and 5,039 through `receive`. Across the whole step they measured 5,831 and
5,827. Completion and rearming still cost work even when the response has already left.
The matrix includes both brick paths and the lwIP raw callback. The active list in lwIP favors repeated
traffic on a single connection. The results also include 16 successive exchanges per flow.

The [controls](results/2026-12-21-46fec15-runtime-controls.csv) compare the previous readable-only build at `28482ef`
with the same application at `46fec15`. Their single-flow TX medians were 390
and 390 ns. A lab-only variant left the read operation parked after every fully
consumed span. At 256 flows the one-shot sender took 420 ns per complete step and this
control took 370 ns. The control skips a coroutine completion per tick and cannot serve
tasks that need that completion. It is excluded from the runtime API. These measurements on
software DPDK rings do not measure simultaneous load, sustained throughput or physical NIC latency.

### Predicting established segments on 2026-12-22

The [results](results/2026-12-22-ce8ba3c-header-prediction.csv) compare `d9ad138` → `ce8ba3c` with the direct brick
and the persistent runtime. Each 64-byte tick acknowledges the preceding 128-byte order on that
connection. The peer rotates after the stated number of ticks. There is one request outstanding globally.

| Application | Flows | Ticks per flow | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|---:|
| Brick | 1 | 1 | 3,943 → 3,774 | 270 → 260 | 415 → 400 |
| Brick | 2 | 1 | 3,943 → 3,774 | 270 → 260 | 410 → 400 |
| Brick | 8 | 1 | 3,944 → 3,775 | 265 → 260 | 425 → 400 |
| Brick | 16 | 1 | 3,944 → 3,775 | 270 → 260 | 405 → 405 |
| Brick | 16 | 16 | 3,944 → 3,775 | 270 → 260 | 405 → 380 |
| Brick | 256 | 1 | 3,954 → 3,785 | 270 → 260 | 410 → 410 |
| Runtime | 1 | 1 | 4,135 → 3,966 | 290 → 280 | 440 → 435 |
| Runtime | 2 | 1 | 4,135 → 3,966 | 290 → 280 | 445 → 445 |
| Runtime | 8 | 1 | 4,148 → 3,979 | 290 → 280 | 445 → 440 |
| Runtime | 16 | 1 | 4,148 → 3,979 | 290 → 280 | 450 → 450 |
| Runtime | 16 | 16 | 4,148 → 3,979 | 290 → 280 | 450 → 435 |
| Runtime | 256 | 1 | 4,164 → 3,995 | 290 → 280 | 455 → 460 |

The aligned timestamp shortcut, the in-order sequence shortcut and passing the parsed segment by reference
saved 95, 62 and 10 instructions to TX in separate one-flow controls. Together the saving was 169.
The timestamp shortcut requires an exact twelve-byte list and the sequence shortcut requires an established
ACK or PSH+ACK starting at RCV.NXT that fits the advertised window. Checksum, PAWS and ACK checks still run.
The cases below measure predictable input. Other layouts, control flags, gaps and trimming retain the general
paths. Their cost can differ.

The file labels the adopted control `base` and this candidate `p`. Both use software DPDK rings,
static neighbours, software checksums, timestamps, SACK permission and window scaling. RX return
to TX acceptance is the main interval. Each cell is the median of three runs of 65,536 replies
for instructions or eight separate runs of 131,072 for time. Each run discards 16,384 warm-ups.
Times are quantized to about 10 ns on this shared Ryzen 5 7600X host.

### Runtime receive state machines on 2026-12-24

[Measurements](results/2026-12-24-1316c17-receive-fsm.csv) compare adopted `1316c17` with sibling candidates
`5cfbe76` (transition methods) and `0015184` (typed transition table).
Both distinguish a scheduled policy resume from a saved completion. An inline handler
that requests stop still consumes its prefix and now completes stopped. The operation
checks both tokens while it still belongs to the connection. The wait node remains 96 bytes.

For one established connection, each cell gives median instructions to TX acceptance /
through the full shard step, then p50 nanoseconds to TX / through the step.

| Read path | Adopted | Methods | Table |
|---|---:|---:|---:|
| Persistent direct | 3,344 / 3,561 · 240 / 250 | 3,344 / 3,561 · 240 / 250 | 3,345 / 3,562 · 230 / 250 |
| One-shot direct | 3,372 / 4,098 · 240 / 285 | 3,371 / 4,079 · 240 / 285 | 3,372 / 4,115 · 230 / 280 |
| Buffered one-shot | 4,340 / 4,417 · 290 / 300 | 4,350 / 4,427 · 280 / 295 | 4,382 / 4,459 · 290 / 300 |
| Readable only | 4,012 / 4,089 · 260 / 280 | 4,004 / 4,081 · 260 / 280 | 4,033 / 4,110 · 270 / 280 |

The persistent handler stays parked after a full direct offer. The one-shot direct
handler queues completion and rearms after TX. The buffered case first waits on
`readable(64)` so that `receive` visits an existing chunk inline. Readable only
waits for the same threshold and consumes the bytes itself.

The next table gives paired p50 changes in ns through the step across eight shuffled
link layouts. Each cell gives the median change at 1 / 2 / 16 / 256 connections against
the matching adopted build. A negative change is faster.

| Read path | Methods | Table |
|---|---:|---:|
| Persistent direct | 0 / 0 / 0 / 0 | +5 / 0 / 0 / 0 |
| One-shot direct | +5 / 0 / 0 / 0 | 0 / 0 / 0 / 0 |
| Buffered one-shot | 0 / 0 / 0 / 0 | 0 / -5 / -5 / +5 |
| Readable only | -10 / -5 / -10 / 0 | 0 / 0 / 0 / 0 |

The explicit methods keep the persistent path at the same instruction count in
all four cases. Through the full step they save 19 to 24 instructions on one-shot
direct reads and 8 to 13 on ordinary readable waits. The inline buffered path
adds 10. The table costs 36 more than methods for a one-shot direct read and
32 to 33 more for a buffered one. Most of the direct difference occurs after TX.

The table checks for ambiguous events at compile time and puts the legal edges
together. Methods put the slot and queue effects next to each decision and
avoid a 96-line rules header and its build entry. Neither variant changes the TCP
connection states or the public stream calls.

At 16 flows the original persistent build went from 220 to 240 ns before TX
with methods. The paired change was zero in six shuffled layouts and negative
in two. The one-flow direct one-shot p50 through the step had a paired median
of +5 ns with methods. Two layouts were faster, two tied and four were slower.
These measurements give no clear latency winner.

Keep the original outliers in the comparison. On layout 8104 a one-flow
buffered read took 480 ns through the step with methods at p50. Six additional
runs on that build gave 300 to 310 ns. At 256 flows the table added 105 ns
at the paired median of one-shot p99.9 changes. Three additional rounds across
all eight layouts gave −20 ns, ranging from −340 to +120 ns. Tail latency
varied too much to attribute that difference to the dispatch mechanism.
The 90 follow-up runs are separate from the main comparison.

Each original layout result is the median of three instruction runs of 65,536 replies
or six separate timing runs of 131,072. The layout check adds one timing run per seed.
Every run discards 16,384 warm-up replies. Cases rotate build order on a shared Ryzen
5 7600X using software DPDK rings, 64-byte ticks, one tick in flight, static neighbours,
software checksums, timestamps, SACK and window scaling. Time advances in roughly
10 ns increments here. The 16-flow case rotates after 16 exchanges on each flow.
The 2- and 256-flow cases rotate on every exchange.

### Retransmission queue retirement on 2026-12-23

[Measurements](results/2026-12-23-ceffff1-queue-retirement.csv) compare `6af38bf` with the shared
sample `f6e5b25` and cumulative accounting `ceffff1` on top. The independent delivery contract
`f6bb7d3` changes comments, documentation and tests. It preserves the existing counter behavior
after SACK reneging.

The shared sample cost two instructions on ordinary replies, including 3,113 to 3,115
on the one-flow brick and 3,342 to 3,344 in the runtime. A cumulative ACK of four orders
added six instructions and one of eight added 18. A pipelined advance saved two.
The second refactor left the sample branch's median instruction counts unchanged across
the separately measured cases.

In the original layout, one-flow p50 stayed at 220 ns on the brick and 230 ns in the runtime
with both changes. At 16 alternating brick connections it moved from 220 to 230 ns.
Cumulative ACKs of four and eight orders also took 10 ns longer in that build.

Across eight shuffled layouts, the paired p50 changes for the combined build were
zero on the one-flow brick, runtime and four-order pipeline. Cumulative advances of
four and eight orders each cost 10 ns at p50, with 15 and 18 slower pairs out of 24
respectively. Paired p99 for those advances was unchanged. The one-flow brick and
runtime each rose 10 ns at paired p99. Treat the cumulative cost as a trade-off when
deciding whether to keep the shared sample. The independent contract clarification
does not change executable behavior.

The first draft updated a sample in place and added 18 instructions on the one-flow brick.
Returning the folded sample by value left two extra instructions in the trace and kept the
retransmission rule inside `Freed::including`. Both release builds retained the original
control block size and the main benchmark's executable code size. A separate comparison
found identical queue traces across 9,659 events, including sample fields, observer order,
SACK, delivery and pool counts.

Each cell gives median instructions · p50 / p99 ns. Percentiles are medians of run percentiles.
The brick and persistent runtime use the indicated active connection count. Burst switches every
16 ticks. A second single-connection brick fixture checks queued segments, loss, SACK and delivery
totals after each step. Cumulative rows measure the tick that acknowledges a full group. Repeated
rows measure the unchanged ACKs in between. Pipeline rows acknowledge one order while others
remain outstanding. The separate rows avoid interpreting a mixed two-order median as one ACK path.

| Workload | Adopted | Sample | Both |
|---|---:|---:|---:|
| Brick 1 | 3,113 · 220 / 360 | 3,115 · 220 / 350 | 3,115 · 220 / 350 |
| Brick 2 | 3,237 · 220 / 365 | 3,239 · 230 / 355 | 3,239 · 225 / 370 |
| Brick 256 | 3,248 · 230 / 370 | 3,250 · 230 / 375 | 3,250 · 230 / 380 |
| Runtime 1 | 3,342 · 230 / 385 | 3,344 · 240 / 390 | 3,344 · 230 / 390 |
| Runtime 256 | 3,495 · 250 / 405 | 3,497 · 250 / 405 | 3,497 · 250 / 410 |
| Cumulative 2 | 3,438 · 240 / 400 | 3,438 · 245 / 405 | 3,438 · 245 / 405 |
| Cumulative 4 | 3,820 · 280 / 465 | 3,826 · 295 / 480 | 3,826 · 290 / 455 |
| Cumulative 8 | 4,584 · 360 / 560 | 4,602 · 370 / 560 | 4,602 · 370 / 570 |
| Repeated 4 | 2,726 · 190 / 310 | 2,726 · 190 / 320 | 2,726 · 190 / 305 |
| Pipeline 2 | 3,833 · 260 / 440 | 3,831 · 260 / 435 | 3,831 · 260 / 450 |
| Pipeline 4 | 3,837 · 260 / 435 | 3,835 · 260 / 435 | 3,835 · 260 / 440 |
| Pipeline 8 | 3,837 · 260 / 430 | 3,835 · 260 / 440 | 3,835 · 260 / 430 |

The fixture sends a 64-byte tick for a 128-byte order on two DPDK software rings.
Instructions and latency run from RX to local TX acceptance. Each process discarded 16,384 warm-ups.
Each main case used three blocks of 65,536 measured replies for instructions and six blocks of
131,072 for timing in all six build orders. The clock advances in roughly 10 ns increments.
The strict peer rejected 17 attempts when a tail probe retransmitted the preceding order. Those cases were rerun. The archive contains the rejected logs.
### Send timer and explicit timer requests on 2026-12-23

[Measurements](results/2026-12-23-c7d11db-send-timer.csv) compare the adopted baseline
`55b7af2`, the timer extraction `b78caff` and the explicit request `c7d11db` stacked on it.
The control block remained 1,144 bytes in these builds. The request and the previous
optional duration each occupied 16 bytes. Separate instrumented builds produced identical
sequences of 10,952 timer arms, cancellations and expiries across 992 scenarios and 464
TCP tests, including each active deadline and recorded RTO.

SendTimer added one instruction to each ordinary reply on both paths. TimerRequest added
none there. The cumulative and repeated ACKs showed the same pattern. At pipeline depths
two, four and eight, SendTimer added two instructions per reply and TimerRequest added
eight more, about 0.26% combined. Ordinary full drains bypass the timer request.

One-flow p50 stayed at 220 ns on the brick and 230 ns on the persistent runtime.
The pipeline p50 was 260 ns for the baseline and the combined build at each depth.
SendTimer alone measured 5 to 10 ns lower in that fixture. Tail latency varied in both
directions, including a runtime p99 change from 375 to 390 ns at 16 alternating connections.

Across eight shuffled link layouts, the median paired p50 change was zero in all
three comparisons on the one-flow brick, persistent runtime and four-order pipeline.
For both changes together relative to baseline, the median paired p99 change was
+15 ns on the brick, −15 ns on the runtime and zero in the pipeline. Track the brick's
tail in further trials. These measurements cover established traffic on software rings.

Each cell gives median instructions · p50 / p99 ns, using the median of run statistics.
Brick and runtime rows give active connection counts. The burst case switches after 16 ticks
on a connection. The remaining rows use a second fixture on one connection with checks on
outstanding and delivered bytes after each step. Cumulative ticks drain groups of orders.
Repeated ticks between them carry data with an unchanged ACK. Pipelined ticks advance one
order while the other orders stay in flight. The pipeline exercises general ACK processing
and the timer request on every measured step.

| Workload | Adopted | SendTimer | Both |
|---|---:|---:|---:|
| Brick 1 | 3,112 · 220 / 340 | 3,113 · 220 / 330 | 3,113 · 220 / 320 |
| Brick 2 | 3,236 · 230 / 360 | 3,237 · 230 / 355 | 3,237 · 225 / 340 |
| Brick 256 | 3,247 · 230 / 350 | 3,248 · 230 / 360 | 3,248 · 230 / 355 |
| Runtime 1 | 3,341 · 230 / 355 | 3,342 · 230 / 355 | 3,342 · 230 / 360 |
| Runtime 256 | 3,494 · 250 / 410 | 3,495 · 250 / 400 | 3,495 · 250 / 390 |
| Cumulative 4 | 3,819 · 280 / 460 | 3,820 · 280 / 425 | 3,820 · 280 / 460 |
| Repeated 4 | 2,725 · 190 / 300 | 2,726 · 190 / 280 | 2,726 · 190 / 310 |
| Pipeline 2 | 3,823 · 260 / 405 | 3,825 · 250 / 430 | 3,833 · 260 / 410 |
| Pipeline 4 | 3,827 · 260 / 430 | 3,829 · 255 / 415 | 3,837 · 260 / 425 |
| Pipeline 8 | 3,827 · 260 / 435 | 3,829 · 250 / 395 | 3,837 · 260 / 410 |

The direct brick and persistent runtime ran with software checksums on DPDK software rings.
A 64-byte tick elicited a 128-byte order. RX through local TX acceptance excludes physical NIC
time. The 19 cases ran in three builds. Every run discarded 16,384 warm-ups. Instructions use
three blocks of 65,536 replies per case. Timing uses six blocks of 131,072 with all six build
orders. The clock advances in roughly 10 ns steps.
A tail probe interrupted one run in the layout check. The peer rejected the repeated order. We retained the log and repeated the run.

### Aligned timestamp parsing on 2026-12-23

[Results](results/2026-12-23-510f500-timestamp-parsing.csv) compare `987afd2` with `510f500`.
The receiver delegates recognition of the common timestamp layout to `wire::TcpOptions`.

Across all 12 workloads, all three pairs of instruction counts had identical medians.
The executable code size also stayed the same in the counter and timing builds. Clang
scheduled the loads of the timestamp value and echo differently.

Times below run from RX to local TX acceptance on DPDK software rings. Each cell goes
from baseline to candidate. Each run discards 16,384 warm-ups. The table gives medians
of three runs of 65,536 exchanges for instructions and eight runs of 131,072 exchanges
for each timing percentile. One 64-byte tick elicits one 128-byte order. Burst is the
number of consecutive ticks on one connection before switching.

| Path | Flows | Burst | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|---:|
| Brick | 1 | 1 | 3,112 | 220 → 220 | 335 → 310 |
| Brick | 2 | 1 | 3,236 | 230 → 220 | 350 → 335 |
| Brick | 8 | 1 | 3,237 | 230 → 220 | 355 → 320 |
| Brick | 16 | 1 | 3,237 | 230 → 230 | 355 → 330 |
| Brick | 16 | 16 | 3,112 | 220 → 220 | 320 → 330 |
| Brick | 256 | 1 | 3,247 | 230 → 230 | 340 → 340 |
| Runtime | 1 | 1 | 3,341 | 235 → 230 | 355 → 365 |
| Runtime | 2 | 1 | 3,465 | 240 → 240 | 360 → 375 |
| Runtime | 8 | 1 | 3,478 | 240 → 240 | 380 → 365 |
| Runtime | 16 | 1 | 3,478 | 240 → 240 | 400 → 365 |
| Runtime | 16 | 16 | 3,353 | 230 → 220 | 360 → 345 |
| Runtime | 256 | 1 | 3,494 | 250 → 250 | 395 → 395 |

The p50 differences were at most one 10 ns clock tick. Tail latency varied in both directions.
The one-flow brick p99 moved from 335 to 310 ns, and the runtime p99 from 355 to 365 ns.
These runs support keeping the refactor on code quality grounds.

### Live ACK eligibility on 2026-12-23

[Instruction counts](results/2026-12-23-d35a4b6-ack-live-guard.csv) compare `9612b3c` with the live query
at `d35a4b6` and two other ways to read the same conditions at ACK entry. The mask here is
computed on demand on every check. The earlier cached mask used a separate experiment.

| Guard | Direct brick | Persistent runtime |
|---|---:|---:|
| Baseline (`base`) | 3,112 | 3,341 |
| Compute all blocker bits (`mask`) | 3,146 | 3,375 |
| Return the first blocking reason (`reason`) | 3,125 | 3,354 |
| Live boolean query (`live`) | 3,112 | 3,341 |

Each entry is the median number of user-mode instructions from RX to local TX acceptance.
Three runs per cell each discarded 16,384 warm-ups and measured 65,536 replies. One active
connection exchanged 64-byte ticks and 128-byte replies over DPDK software rings.

The live query and the baseline had byte-identical `.text` sections in both the counter and
timing builds on this host. This comparison measured instructions only.

### ACK processing refactor on 2026-12-23

[Results](results/2026-12-23-9aa96d7-ack-refactor.csv) compare `c54aec0` with `9aa96d7`.
The general and full-flight ACK procedures share the same processing order. Recovery decisions
live in `AckRecovery` for the duration of one ACK.

Median instructions to TX were unchanged across all 12 ordinary workloads, including 3,112
on the one-flow brick and 3,341 with the persistent runtime. Cumulative ACKs and repeated ACKs
also matched when measured separately. An ACK that left data outstanding used three fewer
instructions at each tested pipeline depth, with p50 steady at 260 ns.

The one-flow brick held at 220 ns. Runtime p50 moved from 240 to 230 ns in all eight pairs.
The two- and eight-flow brick medians moved from 230 to 220 ns. These shifts are one clock
tick and may depend on code placement. At eight flows the brick's p99 rose from 350 to 365 ns.
The case for this change is simpler maintenance with similar measured performance.

| Workload | Instructions | p50 ns | p99 ns | Paired p50 Δ ns | Faster / tied / slower |
|---|---:|---:|---:|---:|---:|
| Brick, 1 | 3,112 → 3,112 | 220 → 220 | 340 → 330 | 0 | 0 / 6 / 2 |
| Brick, 2 | 3,236 → 3,236 | 230 → 220 | 365 → 370 | -10 | 6 / 1 / 1 |
| Brick, 8 | 3,237 → 3,237 | 230 → 220 | 350 → 365 | -10 | 6 / 2 / 0 |
| Runtime, 1 | 3,341 → 3,341 | 240 → 230 | 385 → 370 | -10 | 8 / 0 / 0 |
| Cumulative, 2 | 3,437 → 3,437 | 240 → 240 | 410 → 410 | 0 | 3 / 4 / 1 |
| Cumulative, 4 | 3,819 → 3,819 | 280 → 280 | 470 → 475 | 0 | 2 / 4 / 2 |
| Cumulative, 8 | 4,583 → 4,583 | 360 → 360 | 560 → 560 | 0 | 2 / 4 / 2 |
| Pipeline, 2 | 3,826 → 3,823 | 260 → 260 | 430 → 430 | 0 | 0 / 8 / 0 |
| Pipeline, 4 | 3,830 → 3,827 | 260 → 260 | 435 → 420 | 0 | 0 / 8 / 0 |
| Pipeline, 8 | 3,830 → 3,827 | 260 → 260 | 430 → 435 | 0 | 0 / 8 / 0 |

The brick and persistent runtime exchanged a 64-byte tick and a 128-byte reply on software
DPDK rings. The interval starts after RX and ends when the device accepts the reply.
Each cell goes from baseline to refactor. Positive paired changes mean longer latency.
Timing uses the median of eight runs of 131,072 exchanges with roughly 10 ns resolution.
Instructions use three runs of 65,536. Both discard 16,384 warm-ups.

The first rows give the active connection count. A second fixture checks the queue after every
step on one connection. Cumulative rows measure the ACK covering the whole group. Pipeline
rows measure a one-order advance that leaves the rest outstanding. The CSV includes repeated
ACKs between groups and full-step measurements. For groups of two, the combined instruction
p50 falls on the slowest repeated tick. Complete pairs took a median of 6,162 instructions on
both builds. The peer rejected 7 attempts when tail probes retransmitted the previous order.
Those cases were rerun.

### Drained ACK recovery template on 2026-12-22

The [results](results/2026-12-22-adba4f6-ack-template.csv) compare the adopted `3f193c4` (`base`), the first drained-flight
candidate `99f1fa1` (`previous`) and `adba4f6` (`template`). The table shows the first candidate
and the template. The template selects `FlightStatus::Drained` on an ordinary full ACK and
inlines the round-trip sample helper. The other ACKs retain the general recovery checks.

| Application | Flows | Ticks per flow | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|---:|
| Brick | 1 | 1 | 3,556 → 3,542 | 245 → 260 | 410 → 400 |
| Brick | 2 | 1 | 3,680 → 3,666 | 255 → 270 | 435 → 410 |
| Brick | 8 | 1 | 3,681 → 3,667 | 250 → 260 | 440 → 425 |
| Brick | 16 | 1 | 3,681 → 3,667 | 250 → 260 | 430 → 420 |
| Brick | 16 | 16 | 3,556 → 3,542 | 250 → 260 | 420 → 405 |
| Brick | 256 | 1 | 3,691 → 3,677 | 260 → 270 | 445 → 435 |
| Runtime | 1 | 1 | 3,748 → 3,734 | 260 → 285 | 450 → 440 |
| Runtime | 2 | 1 | 3,872 → 3,858 | 280 → 290 | 480 → 465 |
| Runtime | 8 | 1 | 3,885 → 3,871 | 280 → 290 | 470 → 480 |
| Runtime | 16 | 1 | 3,885 → 3,871 | 270 → 290 | 465 → 460 |
| Runtime | 16 | 16 | 3,760 → 3,746 | 265 → 280 | 465 → 450 |
| Runtime | 256 | 1 | 3,901 → 3,887 | 290 → 290 | 490 → 490 |

The one-flow brick executed 592, 484 and 470 instructions respectively in the ACK procedure.
The template matched the earlier duplicated implementation byte for byte in the executable
code section of both Clang Release builds used here, one for counters and one for time.
The counter build grew by 1,472 code bytes over the first drained-flight candidate.

Each 64-byte tick acknowledged the preceding 128-byte order on its connection. The venue
rotated after the stated number of ticks with one request outstanding globally. Each cell
gives the median of three runs of 65,536 exchanges for instructions or eight separate runs of
131,072 for timing, after 16,384 warm-ups per run. The interval starts after RX and ends at
local TX acceptance. The Ryzen 5 7600X ran software DPDK rings with static neighbours, software
checksums, SACK permission, window scaling and timestamps. Timing granularity is about 10 ns.
In the main one-flow series the template had a higher p50 than the first candidate. A second
test relinked the same compiler objects with eight different section orders. The median of
the 32 paired p50 differences was zero in both applications. The instruction reduction is
repeatable. The effect on latency depends on the build and host conditions.

### ACK dispatch, retirement and delivery samples on 2026-12-22

The [results](results/2026-12-22-0d07209-ack-boundary.csv) compare `39a1f81` → `0d07209`. A tick carries 64 bytes and
acknowledges the previous 128-byte order on its connection. The venue rotates among established
connections, with one request outstanding globally. The application uses direct delivery and an
in-place writer. The runtime reader remains parked after each fully consumed tick.

| Application | Flows | Instructions | p50 ns | p99 ns |
|---|---:|---:|---:|---:|
| Brick | 1 | 4,153 → 3,985 | 290 → 280 | 480 → 455 |
| Brick | 8 | 4,154 → 3,986 | 280 → 270 | 480 → 460 |
| Brick | 16 | 4,154 → 3,986 | 280 → 270 | 470 → 460 |
| Brick | 256 | 4,164 → 3,996 | 290 → 280 | 500 → 475 |
| Runtime | 1 | 4,345 → 4,177 | 300 → 290 | 510 → 475 |
| Runtime | 8 | 4,358 → 4,190 | 300 → 290 | 520 → 495 |
| Runtime | 16 | 4,358 → 4,190 | 290 → 280 | 520 → 495 |
| Runtime | 256 | 4,374 → 4,206 | 300 → 295 | 525 → 530 |

An independent control on the brick holds the acknowledgement number between full advances.
These rows measure just the tick carrying the advancing ACK. The file also includes the
intervening ticks and the full loop return.

| Orders acknowledged | Instructions | p50 ns | p99 ns |
|---:|---:|---:|---:|
| 1 | 4,160 → 3,992 | 290 → 280 | 470 → 450 |
| 2 | 4,388 → 4,292 | 300 → 300 | 510 → 510 |
| 4 | 4,772 → 4,674 | 350 → 350 | 570 → 570 |
| 8 | 5,540 → 5,438 | 430 → 420 | 670 → 670 |

The `path` variant separates the general ACK path and range retirement and inlines the
ordinary retirement and sample construction. `bare` uses the same helper boundaries without
branch hints. `hint` adds just the hints to `base`. The credit change is a separate experiment.

The Ryzen 5 7600X runs the stack on CPU 2 and the venue on CPU 3 over DPDK software rings.
Intervals start at RX return and stop at device TX acceptance. Timing entries are medians of
eight run percentiles in the ordinary series and six in the control, 131,072 ticks per run.
Instruction counts are medians of four and three run medians, 65,536 ticks per run. Every run
discards 16,384 warm-ups. The timing resolution is about 10 ns. Measurements exclude physical
NIC latency and simultaneous load. Eight attempts across the cadence builds failed the strict
peer sequence check and were repeated. The tables cover completed runs. In a separate diagnostic
both the parent and the combined build reproduced the symptom when a tail probe repeated the
previous order. Those eight attempts did not record probes, so their precise cause is unknown.

### Retransmission node reuse on 2026-12-22

The [measurements](results/2026-12-22-d685869-node.csv) compare `8f0f7bb` → `d685869`. This branch contains
only its own change. The direct brick and persistent runtime both encode in place. A venue on
CPU 3 sends one 64-byte tick at a time, rotating through established flows on CPU 2. TX ends
when the software ring accepts the 128-byte response. Step ends on loop return. Both start
after RX returns. The host is a Ryzen 5 7600X.

| Path | Flows | Instructions to TX | TX p50 ns | TX p99 ns | Step p50 ns | Faster / tied / slower at TX p50 |
|---|---:|---:|---:|---:|---:|---:|
| Brick | 1 | 4,455 → 4,269 | 320 → 290 | 510 → 480 | 330 → 310 | 8 / 0 / 0 |
| Brick | 16 | 4,456 → 4,270 | 300 → 280 | 515 → 475 | 310 → 290 | 8 / 0 / 0 |
| Brick | 256 | 4,466 → 4,280 | 290 → 280 | 530 → 470 | 310 → 290 | 7 / 1 / 0 |
| Brick | 4,096 | 4,466 → 4,280 | 290 → 280 | 595 → 590 | 300 → 295 | 8 / 0 / 0 |
| Runtime | 1 | 4,753 → 4,567 | 330 → 310 | 550 → 510 | 360 → 340 | 8 / 0 / 0 |
| Runtime | 16 | 4,766 → 4,580 | 330 → 310 | 550 → 545 | 350 → 340 | 7 / 0 / 1 |
| Runtime | 256 | 4,782 → 4,596 | 340 → 320 | 585 → 535 | 360 → 350 | 8 / 0 / 0 |
| Runtime | 4,096 | 4,782 → 4,596 | 350 → 340 | 835 → 770 | 375 → 370 | 6 / 0 / 2 |

The queue acquires a blank node and initializes it before linking. Release destroys and
reconstructs the node at its original address. The `enqueue` and `recycle` controls isolate
these two changes. At one connection they saved 121 and 65 instructions respectively
in the brick. A warmed trace saw six empty packet resets in the candidate versus eleven in
the parent. The remaining resets overlap the sibling packet experiment.

Each timing entry is the median of eight run percentiles with 131,072 measured ticks each.
Instruction medians use four separate runs of 65,536 ticks each. All runs discard 16,384
warm-up ticks. The timing step is about 10 ns. A reduction in instructions alone does not
establish lower latency. The ring pair cannot establish sustained concurrent throughput
or physical NIC latency.

### Persistent receive on 2026-12-21

At `4fd9862` a [persistent reader](../architecture/runtime.md#persistent-receive)
remains parked between fully consumed offers. The baseline at `e551c49` uses one
`receive` per tick. Both use the same two-call send to encode a 128-byte order for a 64-byte tick.

The [series](results/2026-12-21-4fd9862-persistent.csv) and [paired differences](results/2026-12-21-4fd9862-persistent-pairs.csv)
use one established tick at a time in round-robin order on DPDK software rings, on CPUs 2 and 3
of the Ryzen 5 7600X. The table reads baseline → candidate. Timing starts at RX return.
TX ends at device acceptance and step includes the remaining application and loop work.
Each timing entry is the median of ten run percentiles over 131,072 exchanges each. Instruction
counts are medians of five run medians over 65,536 exchanges each. Every run discards 16,384
warm-ups. Positive paired savings favor the candidate. A difference near 10 ns is about one
clock step. This workload excludes wire latency and measures one outstanding request globally.

| Application | Flows | TX p50 ns | TX p99 ns | Step p50 ns | Step p99 ns | Step instructions |
|---|---:|---:|---:|---:|---:|---:|
| Runtime | 1 | 360 → 350 | 590 → 545 | 410 → 370 | 685 → 585 | 5,750 → 5,219 |
| Runtime | 16 | 350 → 340 | 600 → 570 | 400 → 360 | 700 → 610 | 5,805 → 5,232 |
| Runtime | 256 | 360 → 350 | 595 → 585 | 410 → 370 | 705 → 630 | 5,827 → 5,248 |
| Runtime | 4,096 | 360 → 360 | 705 → 705 | 420 → 390 | 820 → 740 | 5,827 → 5,248 |

At 256 connections the reader saved 42 instructions up to TX acceptance
and 579 over the whole step. The shard ran one accept completion per
connection and no further task completions during full consumption. The `base` and `each`
rows show the two readers. The `same` rows use the original one-shot reader on the candidate.
The `send` rows apply the independent single-send experiment to the baseline. A separate
`both` build applied both source patches in the measurement checkout. Its full-step count
at 256 connections was 5,033 against 5,827 on the baseline.
This combined result was measured separately and does not change either branch's parent.
The persistent reader reduced full-step p50 in all ten paired blocks at each flow count.
The combined trial reduced it from 410 to 360 ns at 256 connections and from 420 to 370 ns
at 4,096. At 256 its step p99 fell from 705 to 600 ns and its TX p50 from 360 to 340 ns.
Use the controls from this series when comparing the two experiments together.

## Tracking regressions

Every step of phase 2 reruns both baseline commands on the same machine and the same cores, and commits both
result files beside the baseline's under `docs/benchmarks/results/`. A step is gated on its headline file, compared
with the baseline's headline file; its breakdown file is compared with the baseline's breakdown file to see which
leg moved:

```bash
./scripts/compare-benchmark.py docs/benchmarks/results/<baseline>.json docs/benchmarks/results/<step>.json
./scripts/compare-benchmark.py docs/benchmarks/results/<baseline>-breakdown.json \
    docs/benchmarks/results/<step>-breakdown.json
```

The script, Python 3 with the standard library only, matches rows by round, level, topology, payload and
metric, and prints both files' percentiles with the change of each. By default it gates p50, p90 and p99: a change
in either direction beyond `--threshold` percent, 5 by default, and beyond `--min-ns` nanoseconds, 20 by default,
is marked with `!` and counted. The floor in nanoseconds is there because the TSC steps in 10 ns on the author's
machine: one step alone moves a 30 to 60 ns row, a short breakdown leg say, by 17 to 33 % between identical runs,
so a row may move by up to two steps unmarked. A zero baseline is flagged when the candidate is above the floor. p99.9
and max are printed without a mark, because they rest on a hundred rounds and on one; `--tails` gates them too. The
script exits 1 when a gated percentile moved or a baseline row is missing from the candidate, so a step can gate
on it. It prints both machines and builds and gates on neither, but a warning line says when the two files differ
in CPU, in build or in a row's count: a baseline is only read against a run of the same machine.

A same-machine rerun that flags lines at p50 means the machine was not quiet: note which lines rather than raising
the threshold. p99.9 is read by eye in the history table below, or gated with `--tails` when a step means to move
the tail. A change the step's added work does not explain gets a `perf record -g` session on the `release-perf`
preset, which keeps frame pointers, narrowed to the configuration that moved and run on hugepages like any other:

```bash
cmake --preset release-perf && cmake --build --preset release-perf --target Aloe.Benchmarks.TickToTrade
perf record -g -o /tmp/tick-to-trade.perf.data ./build/release-perf/benchmarks/tick_to_trade/tick_to_trade \
    --round tick --level 0 --payload 64 --out /tmp/tick-to-trade-perf.json
perf report -i /tmp/tick-to-trade.perf.data
```

Each step adds a line here, read from its headline file: the date, the revision, the step, and p50, p99 and p99.9
of level 0, cross-core, for the tick round at 64 bytes, then p50 and p99.9 for the gateway round. p99 is there
because the gate reads it.

| Date       | Revision | Step                                                          | Tick, 64 B, p50 | Tick, 64 B, p99 | Tick, 64 B, p99.9 | Gateway, p50 | Gateway, p99.9 |
|------------|----------|---------------------------------------------------------------|-----------------|-----------------|-------------------|--------------|----------------|
| pending    | pending  | 1. Baseline benchmark                                         | pending         | pending         | pending           | pending      | pending        |
| 2026-11-21 | 1aeddb9  | `main` at step 5's base, medians of 3                         | 460             | 670             | 1310              | 150          | 300            |
| 2026-11-21 | 13cefd6  | 5. Loss recovery with SACK, medians of 3: the gate is not met | 500 (+40)       | 740 (+70)       | 1300              | 160          | 320            |
| 2026-11-21 | 1aeddb9  | `main` at step 5's base, beside the cleanup, medians of 3     | 450             | 670             | 970               | 150          | 290            |
| 2026-11-21 | bbcd1dc  | 5. After the tick path's cleanup, medians of 3: not met       | 490 (+40)       | 730 (+60)       | 1250              | 160          | 320            |
| 2026-11-28 | 7dae733  | `main` at step 6's base, medians of 3                         | 490             | 720             | 1240              | 150          | 320            |
| 2026-11-28 | 72df4da  | 6. The hardening, medians of 3: p50 met, p99 not              | 490 (0)         | 770 (+50)       | 1310              | 160          | 410            |
| 2026-11-28 | 7dae733  | `main` at step 6's base, second rerun, medians of 3           | 490             | 740             | 1240              | 160          | 320            |
| 2026-11-28 | 8c5ee5b  | 6. The hardening, second rerun, medians of 3: met             | 490 (0)         | 720 (-20)       | 1240              | 160          | 310            |
| 2026-12-14 | 33bbfe2  | Base for ICMP handling, medians of 3                         | 519             | 769             | 1319              | 159          | 339            |
| 2026-12-14 | 15fec4e  | 6. ICMP handling, medians of 3                              | 509 (-10)       | 769 (0)         | 1309              | 159          | 349            |
 
Step 3 (reliable send) gates on the 64-byte tick at level 0, cross-core: p50 and p99 within 50 ns of a run of `main`
at the branch's merge base (`git worktree add ../aloe-base $(git merge-base main HEAD)`, built with the `release`
preset), taken on the same day and machine as the branch's run. The recorded baseline of 2026-10-21 is not the
comparison point, because it predates #24's copy of shared mbufs on receive. A delta over 50 ns at p50 or p99 is
investigated before the pull request, and the finding goes in this page either way. The step 3 rerun is owed: it
needs hugepages and root. Both result files go to `docs/benchmarks/results/<date>-<sha>-<host>.json`, one named
for the base revision and one for the branch's.

The receive side (out-of-order segments held as packets, SACK blocks, window scaling and the optional delayed ACK)
gates the same way, on a tighter bar: p50 and p99 of the 64-byte tick at level 0, cross-core, may move no more than
the run-to-run noise, 10 to 20 ns. Its rerun is owed too, since the machine it was built on had no hugepages and no
root to reserve them. It is made on one machine with the `release` preset and 64 hugepages: `main` at the branch's
base, 6a779fb, built in a worktree, and the branch's head, each with `-DDO_BENCHMARKS=ON`; three runs of each
alternating, base first, with the options of the recorded run above; compared by the medians of the three runs, p50
and p99, with the `tcp` leg of a `--breakdown` run beside them. A change beyond the bar is found and fixed before the
merge, or recorded on this page with its number and its reason; the six result files go under
`docs/benchmarks/results/`, named for their revisions. If the tick moves, the places to look first are what the receive
side added to it: the one question an in-order segment asks before it is held, whether anything is held above; the store
that forgets a pending duplicate SACK on every segment with payload; the load of whether SACK blocks are owed on every
send; the offer's compare against the silly-window threshold and the two shifts that write the scaled field; and the
doubling test in `consume`. The first fix to reach for is the one TLDK and Onload have: recognise an option block that
is exactly `nop, nop, TS` with one 32-bit compare and read its two values directly, in place of the walk over the
options every segment takes today.

Step 5 (loss recovery with SACK: the scoreboard, RACK-TLP, one recovery with PRR and the undo) gates the same way, on
the same bar, against `main` at its base, 1aeddb9. Its rerun was made on hugepages and is recorded under "Rerun of
step 5" above: the bar is not met, the 64-byte tick at level 0, cross-core, being 40 ns slower at p50 and 70 ns at p99.
What the diagnostics measured of its cause, what they did not isolate, and the changes that could win it back are
recorded there. The work a review then found plainly unnecessary on the tick path was taken out, and the rerun after
it, under "Rerun after the tick path's cleanup", still misses the bar: 40 ns slower at p50 and 60 ns at p99. Winning the
rest back is an optimization pass of its own.

Step 6's first part (the hardening: keyed initial sequence numbers, RFC 5961's checks and their limited answers, the
handshake's and the window's edge cases, and ARP from a static table by default) gates the same way, on the same bar,
against `main` at its base, 7dae733. Its first rerun is recorded under "Rerun of step 6's first part" above: the gated
tick's p50 is unchanged, 490 ns, and its p99 is 50 ns higher in the headline runs and level in the breakdown runs and in
runs of that configuration alone. The second, under "Second rerun of step 6's first part", met the bar at both: 490 ns
at p50 on both sides and 720 against 740 ns at p99. The step's later parts gate against `main` at the same base.

Step 6's second part (the life cycle: TIME_WAIT, the hand-over at `release()` with the FIN-WAIT-2 timer, and keepalive)
gates the same way, on the same bar, against `main` at the step's base, 7dae733. Its rerun is owed: the machine it was
built on had no hugepages reserved and no root to reserve them. It is made as the receive side's is above: one machine,
the `release` preset and 64 hugepages; `main` at 7dae733 built in a worktree and the branch's head, each with
`-DDO_BENCHMARKS=ON`; three runs of each alternating, base first; compared by the medians of the three, p50 and p99 of
the 64-byte tick at level 0, cross-core, with the `tcp` leg of a `--breakdown` run beside them; the result files under
`docs/benchmarks/results/`, named for their revisions, and the numbers on this page whether or not anything moved.
Beside them, in the same session, three runs of `main` at this part's branch point, 34132a4, tell this part's share
from the hardening's: the comparison with 7dae733 is the gate, and the one with 34132a4 only divides it. What
it measures is what the life cycle added to that tick: one store of keepalive's stamp at the ACK step, made whether
keepalive is on or off; one comparison of `owned` after the ACK step, which is false at once for a connection an
application holds; one comparison of `owned` in `Lifecycle::raise`, which every `Readable` and `Acked` passes through;
and the 24 bytes `Keepalive` adds to the control block after `timestamps`, which move the parts behind it. If p50 or
p99 moves beyond the bar, three changes are ready, tried one at a time and each recorded here. The first to try:
`Keepalive` keeps only its stamp, `heard_`, beside the timestamps, and its other two fields, `probed_` and `out_`, move
to the cold end of the block. Then the store guarded by a flag of the stack's context, set when keepalive is on, beside
`delay_acks`; and, in place of the comparison in `raise`, a released connection that raises its events while
`poll_event` skips and clears them, `pending_events()` then counting an upper bound.

## What comes next

The second part adds loads on the critical shard, venue responses landing inside the window, idle connections, a burst
ahead of the tick, a publishing stream and, under `--arp-on-wire`, where the venue is learned rather than static, ARP
refreshes, and `--isolate`, which moves them to a second shard on a core of its own. Loaded against clean is what
co-location costs the tail and isolated against clean what a second shard recovers; the remainder, less the hop, is the
most a shard spanning two cores could win, and those numbers decide whether one is built.
