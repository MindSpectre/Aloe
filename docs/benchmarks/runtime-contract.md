# Runtime reads, errors and backpressure

In this experiment the sender still delivers a `std::expected`. The application can check
it, or call `.value()` and handle a terminal failure at the session boundary. On one
established connection the latter cost **one extra instruction per queued read** and
**zero extra instructions for a read followed by an awaited send**. Both paths had
the same median latency to transmit in those comparisons.

The [HTTP client](../../examples/http_get/http_get.cpp) and
[echo client](../../examples/tcp_echo_tasks/tcp_echo_tasks.cpp) now check results explicitly.
The [reconnecting client](../../examples/reconnecting_client/reconnecting_client.cpp)
inspects the error because the outcome determines whether to try again.

## Where the check runs

We built four variants of the same coroutine over the real stream waits.

- **Expected** checks the result after each await and returns on failure.
- **Value** calls `.value()` after the await. The coroutine catches
  `std::bad_expected_access<stream::Error>` at its outer boundary.
- **Then** unwraps with `.value()` in a `then` adapter. A throw reaches the coroutine
  through the sender's error channel.
- **Bare** changes the benchmark's selected size-returning operations to deliver the
  successful count directly and call `set_error` with an exception pointer on failure.
  This uses a private build of the runtime. It changes neither the bricks nor the
  default sender signatures in this branch.

The first number is the median instruction count through the end of the shard step.
The other two are p50 in nanoseconds to TX and to step completion. Each cell is
**instructions / TX / step**, for one established connection.

| Work per tick | Expected | Value | Then | Bare |
|---|---:|---:|---:|---:|
| Queued read, in-place reply | 4,365 / 240 / 270 | 4,366 / 240 / 270 | 4,380 / 240 / 270 | 4,355 / 240 / 270 |
| Queued read, awaited send | 4,949 / 290 / 310 | 4,949 / 290 / 310 | 4,975 / 290 / 310 | 4,925 / 280 / 310 |
| One-shot handler | 4,386 / 210 / 260 | 4,386 / 210 / 270 | 4,401 / 220 / 280 | 4,375 / 200 / 260 |
| Persistent handler | 3,840 / 200 / 230 | 3,840 / 200 / 230 | 3,840 / 200 / 225 | 3,840 / 200 / 230 |

A one-shot handler submits its reply during input. All four variants retired 3,622
instructions to TX. Checking the result and rearming the handler happened later in
that step. The persistent reader remained parked across all successful ticks, so its
completion policy saw no per-tick result. The bare sender saved 10 to 24 instructions
on the nonpersistent paths. One-shot timings also moved despite identical instruction
counts to TX. The clock advanced in roughly 10 ns steps and code placement varied.

## When a session ends

After warming 4,096 connections, we delivered one TCP reset to each. The table shows
the median of ten batch averages in nanoseconds per connection. Timing includes
building the peer frame, processing the reset, delivering the error and releasing the
stream. All connections had to report `Reset` and all slots had to be returned.
This measures a burst of terminal events. A single cold throw can have a different cost.

| Waiting reader | Expected | Value | Then | Bare |
|---|---:|---:|---:|---:|
| Queued | 362 | 990 | 1,441 | 961 |
| Persistent | 356 | 1,021 | 1,772 | 1,307 |

[Reset batches](results/2026-12-25-runtime-contract/reset.csv)

Returning an error is useful when disconnects are common. For the HTTP example,
the task can end on a reset. Normal EOF is part of the protocol, so `read()` delivers
an empty successful view after draining all buffered bytes. At the time of the experiment, cancellation and deadlines both
completed stopped. The [current runtime](../architecture/runtime.md#deadlines-and-cancellation)
reports application deadline expiry as a value. Throwing an exception cannot undo a send that already committed.

## Borrowed reads and automatic retry

We reran the controls in a second binary. Each row uses `.value()`. The last column
sums the coroutine frame allocation requests visible in the optimized timing binary.
It excludes the common 120-byte spawn operation and allocator overhead.

| One connection | Step instructions | TX p50 (ns) | Step p50 (ns) | Frame bytes |
|---|---:|---:|---:|---:|
| Wait for 64 bytes, then access the queue | 4,366 | 240 | 270 | 448 |
| Borrow input with `read()` | 4,378 | 250 | 270 | 480 |
| Persistent handler with explicit `ReceiveAction` | 3,840 | 200 | 230 | 432 |
| Persistent handler with automatic retry | 3,841 | 200 | 230 | 672 |

The borrowed view points at the same packet memory as `unread()`. It costs 12 more
instructions in this comparison and 14 with explicit checks. It waits for any data,
where the control asks for 64 bytes. Every measured tick arrived in one segment.
An application must still handle partial messages and release the consumed prefix
before another suspension. The HTTP client explicitly copies chunks into its response
string because it prints the response after the connection ends.

The [automatic retry operation](../architecture/runtime.md#automatic-retry) owns a child
task. Its two frames requested 176 and 496 bytes in this build. The additional 240
bytes per active reader amount to 960 KiB for 4,096 connections. A full offer costs one
extra instruction in this measurement. The timed workload never blocked a write.
The [tick example](../../examples/tick_to_order/tick_to_order.cpp) exercises a blocked
write separately, with the same four verified orders on each path.

[Frame sizes](results/2026-12-25-runtime-contract/frames.csv)

### Follow-up at 4,096 connections

The first 12 pairs with explicit checks showed a 215 ns median increase in step p99
for automatic retry. We repeated the comparison after all builds finished, alternating
the first reader in each pair. Each policy ran 24 pairs with 32,768 warm-ups and
131,072 measured replies per run.

| Error policy | Step p99, original / retry (ns) | Median paired change (ns) | Paired range (ns) | Retry slower |
|---|---:|---:|---:|---:|
| Explicit checks | 640 / 670 | +10 | −300 to +290 | 13 of 24 |
| `.value()` | 650 / 650 | −20 | −550 to +360 | 11 of 24 |

All four step p50 medians were 260 ns. The large initial tail increase did not
repeat consistently. The range is wide enough that a smaller tail cost remains
unresolved. The medians in each column need not subtract to the median of the
paired changes. [Follow-up runs](results/2026-12-25-runtime-contract/tail.csv)

## Measurement boundaries

The base is the client examples at `ef36222`. Both studies ran on CPU 2 of a shared
Ryzen 5 7600X with Clang 22, Release, `-O3 -march=native`, static neighbours, NewReno,
software checksums and the last-flow cache off. The in-memory peer negotiated window
scaling, no timestamps and no SACK. One 64-byte tick acknowledged the previous
128-byte order. At 256 and 4,096 connections the peer changed flows on every tick.
There was one outstanding request across the shard.

Timing began after the device prepared the input frame. TX ended on entry to the
virtual device's transmit function. The second stamp followed `Shard::step`. The
peer checked the complete order, sequence, ACK and checksums after that stamp.
Setup, handshake and teardown were outside both intervals. The clock and counter
builds used separate runs. These measurements exclude physical networking.
Compare rows within the same study, since the binaries and host load differ.

The [matrix](results/2026-12-25-runtime-contract/matrix.csv) contains the median
of 12 timing runs and four user-mode instruction runs per cell. Each run used
16,384 warm-ups and 65,536 measured replies. In `base` we rotated the four variants
through each order position. The change columns summarize within-block step p50
differences from explicit checks. In `proto` we randomized the eight cases within
each block. There the controls are the queued and persistent readers with the same
error policy. Positive changes mean more time. The shared host produced wide ranges
in some blocks. Changes below a clock step should be treated cautiously.

## Connection deadlines on 26 December 2026

The [runtime deadline change](../architecture/runtime.md#deadlines-and-cancellation)
uses the slot's existing list of active waits to stop or expire a whole connection.
A parked operation now registers only its receiver's stop callback. We reran the
in-memory fixture with explicit error checks against `a08eef2` to see what that
changed on successful ticks.

| Path | One connection, before / after | 256 rotating connections, before / after |
|---|---:|---:|
| Queued threshold wait | 4,366 / 4,241 | 4,438 / 4,285 |
| Borrowed read | 4,379 / 4,252 | 4,451 / 4,296 |
| Queued read and awaited send | 4,949 / 4,778 | 5,052 / 4,844 |
| One-shot handler | 4,386 / 4,268 | 4,471 / 4,322 |
| Persistent handler | 3,840 / 3,837 | 3,869 / 3,862 |
| Automatic retry | 3,841 / 3,838 | 3,870 / 3,863 |

Each cell gives median retired user-mode instructions through the end of the
shard step. We alternated the two builds over four runs of 32,768 replies after
8,192 warm-ups per case. We repeated each case with a 60-second deadline set once
per connection before the timed ticks. The median counts matched the unarmed
case in both binaries. These runs measure steady-state work only. They exclude
timer setup, expiry, abort and wall-clock latency.

The one-shot handler saved 118 instructions per step for one connection, with
only four saved before TX. A persistent reader stays armed across ordinary
ticks, so it already avoids repeating the callback registration.
[Counts to TX and through the full step](results/2026-12-26-deadlines.csv)
