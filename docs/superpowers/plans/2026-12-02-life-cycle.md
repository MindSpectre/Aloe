# Life Cycle Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build the second of four pull requests of roadmap phase 2, step 6 (GitHub issue #21): TIME_WAIT, a `release()` that hands a closing connection to the stack, the FIN-WAIT-2 timer for such a connection, the reset for a close that discards data, and keepalive, off by default.

**Architecture:** The four parts of `tcp::Stack` keep their roles and their one-way dependency. The `Lifecycle` owns the new state `TimeWait`, the released connection (the block with `owned` false again), a third wheel timer per block that serves keepalive, FIN-WAIT-2 or TIME_WAIT, one at a time, and the list of released connections in `TimeWait` that a full table takes from. The `Receiver` gets a case for `TimeWait` that follows Linux's `tcp_timewait_state_process` and one test for data on a released connection; the `Transmitter` caps a released connection's resends and sends the keepalive probe; a small part, `Keepalive`, holds the stamp and the count. A `Closed` connection leaves the flow table.

**Tech Stack:** C++26 on libstdc++, clang 22 and GCC 16, CMake and Ninja, GoogleTest, the existing vcpkg dependencies. No new dependency.

**Spec:** [Life cycle](../specs/2026-12-02-life-cycle-design.md). Read the spec, `AGENTS.md` and `codestyle.md` before implementation. Both documents live in the git-ignored `docs/superpowers/`; nothing tracked may link to them, and both are force-added on the branch in Task 9. The Linux source at 4405c18c95d2, the RFCs and the reading's report are in `.superpowers/sdd/2026-12-02-life-cycle/reference/` (`linux/`, `rfc/`, `linux-report.md`), git-ignored and local to this machine.

## Global Constraints

- "A RST sent because of `release()` on a connection that called `close()` and has nothing unread" is forbidden.
- "A released connection that raises an event, that holds a packet of the receive pool, or that is still in the table after the bounds of 'How long a released connection can last' have passed" is forbidden.
- "A slot that no path frees" is forbidden: every way a released connection ends is one of the five the spec lists, and each frees the slot.
- "A slot the application still owns taken for another connection" is forbidden. Only a released connection in `TimeWait` gives way at a full table.
- "A wheel timer armed or cancelled per segment for keepalive, or a clock read anywhere in `tcp`" is forbidden. The keepalive timer is armed at `Established` and by its own expiry, nowhere else.
- No switch turns TIME_WAIT off: `time_wait` of zero is refused.
- The values the spec fixes, verbatim: `time_wait` 60 s; `fin_wait2_timeout` 60 s, and the wait is `max(fin_wait2_timeout, 3.5 RTO)`; `released_retries` 8, refused when zero, and "the smaller of it and `data_retries` applies"; `keepalive_idle` zero, which is off; `keepalive_interval` 75 s; `keepalive_probes` 9; a SYN accepted in `TimeWait` opens with the initial sequence number "the old SND.NXT + 65535 + 2, or one when that is zero"; a refused keepalive probe is tried again after 500 ms (Linux's `TCP_RESOURCE_PROBE_INTERVAL`, the plan's choice where the spec leaves it open).
- The duration fields `time_wait`, `fin_wait2_timeout` and `keepalive_interval` are refused when "not positive, below the wheel's resolution, or above a quarter of `core::Duration`"; `keepalive_idle` when "negative, positive and below the wheel's resolution, or above a quarter of `core::Duration`"; `keepalive_probes` when zero.
- Unread is `unread().size() > 0`. What is held above a gap and the peer's FIN do not count.
- Hot paths: every member of `tcp::Stack` and `tcp::Connection` reached after construction is `noexcept`, allocates nothing but packets from IP's pool and nodes from the fixed pools, logs nothing, reads no clock.
- The tick path gains, for an in-order segment on an established connection: one store of the stamp for keepalive, one comparison of `owned` after the ACK step, and one comparison of `owned` in `Lifecycle::raise`. Nothing else. Each is measured by Task 9's rerun, and the fallback for each is named in its task.
- Every place where the brick does something other than an RFC's text or Linux carries a comment at the code that names the RFC section or the Linux function, and a line in the TCP page's note "Where the brick departs from the RFCs and from Linux", from the spec's "Where this departs".
- Scripts are Aloe's own, under `tests/scenarios/tcp/<area>/<name>.pkt`; each opens with a comment stating what it pins and where Linux differs. Every number in a script is derived from the rules under "Read This First", never pasted from a failing run. No script may need root.
- An existing test or script that fails is derived again when it asserts something the spec changes, and is a regression to fix in the code otherwise. No test is patched to pass without the sentence of the spec that changes it, in the commit message or beside the assertion.
- Every test runs without root, hugepages or a card; the tap suite and the benchmark rerun are manual.
- `AGENTS.md` rules apply unchanged: `tcp` links neither `execution` nor `log`; `core::TimePoint` and `core::Duration` for every stamp and interval; one class in one place; a header whose names are all in `detail` sits in the `detail/` folder of the folder it belongs to and is included as `<detail/name.hpp>`; a module never includes its own umbrella.
- `codestyle.md` applies: by-value parameters `const` in definitions and never in bodiless declarations; `[[nodiscard]]` on every value-returning function; a default member initialiser on every struct member; no integer literal suffixes beyond `U`.
- Presets, as the author set them: `debug` with the suites that cover the change on each commit; `debug`, `asan` and `tsan` at each task's last commit; `gcc-debug`, from a clean build, once in Task 9; `./scripts/check-format.sh` and `./scripts/check-includes.sh` with every commit.
- Conventional commit subjects with the module as scope: `feat(tcp)`, `fix(tcp)`, `feat(runtime)`, `feat(scenario)`, `test(tcp)`, `bench(tick-to-trade)`, `docs:`.

## Verified Beforehand

Nothing in this plan was built; the author asks for plans without a prototype. These facts were read from the code on `main` at 34132a4 on 2026-12-02, and from the Linux kernel at 4405c18c95d2 by a source survey whose cited lines are in `reference/linux-report.md`.

| Fact | Where it matters |
|---|---|
| `Lifecycle::release` (`lifecycle.hpp:277`) calls `abort` unless `Closed`, then `free_slot`; `abort` (`:265`) sends `Transmitter::send_reset` in every state but `SynSent`, calls `set_closed` and raises `Closed`. `free_slot` (`:319`) asserts `block.indexed` with the message `"release of a free slot"`, which `ReleaseTwiceIsRejected` matches by `EXPECT_DEBUG_DEATH`. | Tasks 1, 2 |
| `set_closed` (`:343`) sets `Closed`, disarms both timers, clears `unresolved_polls` and `finish_pending`, calls `transmitter_.forget` and `drop_queue`, releases the chain above a gap and drops the SACK blocks. It does not touch the flow table: only `free_slot` erases the key. | Task 1 |
| `Receiver::on_datagram` dispatches a found block by state (`receiver.hpp:127-138`): `Closed` counts `dropped_closed` and calls `reply_reset` unless the segment is a RST; `SynSent` goes to `receive_syn_sent`; every other state to `receive_synchronized`. A flow not found goes to `passive_open` when it is a SYN without ACK or RST to a listening port, else counts `dropped_no_connection` and is answered with the same `reply_reset`. | Tasks 1, 4, 5 |
| `dropped_closed` is named in `tcp_counters.hpp:85`, `receiver.hpp:129`, `tests/shared/tcp/tcp_sack_brick.hpp:20`, `test_tcp_close.cpp:471,476`, `tests/unit_tests/fixtures/scenario/test_runner.cpp:385`, `tests/unit_tests/benchmarks/test_stack_config.cpp:71`, `benchmarks/tick_to_trade/stack_sanity.hpp:31` and `docs/architecture/tcp.md:388`. | Task 1 |
| `Lifecycle::finish` (`:360`) is reached only through `maybe_finish` (`:163`), when `finish_pending` is set and no ACK is pending. `finish_pending` is set by `peer_closed` in `FinWait2` (`:223`), which leaves the state `FinWait2`, and by `fin_acknowledged` in `Closing` and `LastAck` (`:239`). So at `finish` the state is `FinWait2`, `Closing` or `LastAck`. | Tasks 2, 4 |
| `Lifecycle::raise` (`:144`) is the one function that raises an event; `discard_unowned` (`:368`) frees a `SynReceived` block nobody owns and asserts that state; `peer_reset`, `time_out` and `fail_unresolved` each call it first. `owned` is false from `accept_slot` until `accepted`, and true from `connect`. | Task 2 |
| `receive_synchronized` (`receiver.hpp:345-476`): step 5 calls `accept_ack`, then `block.timestamps.update`, then `receive_ack`, which returns `block.state != State::Closed` (`:644`); the payload and FIN steps follow. `receive_ack` in `SynReceived` calls `lifecycle_.accepted`, which sets `owned`, so past step 5 a block with `owned` false is a released one. | Tasks 2, 6 |
| `Transmitter::on_retransmit_timeout` (`transmitter.hpp:1469`): the user timeout first; at a closed window off the handshake `block.probe.unanswered(config.data_retries)` and `retransmit_count` untouched; else `retransmit_count >= (handshake ? retries : data_retries)` is `TimedOut`, then `++retransmit_count`. `on_probe_timeout` (`:1640`) calls `block.probe.expire(now, user_timeout, data_retries, rto_max)`. `retransmit_count` is cleared in two places: `Lifecycle::open` and `ack_processor.hpp:580`, the ACK of new data. | Task 2 |
| `Transmitter::send_probe` (`:1247`) sends `send_bare_ack(block, Sequence{block.send.una.value - 1}, Edge::Offer, /*pure=*/false)` and counts `zero_window_probes`. `send_reset` (`:530`) is RST and ACK at SND.NXT with the timestamps; `reply_reset(source, header, length)` (`:554`) builds RFC 793's reset from a segment, `<SEQ=SEG.ACK><CTL=RST>` when it carries an ACK. The wheel is the `Transmitter`'s private `wheel_`; the `Lifecycle` has no wheel. | Tasks 2, 3, 6 |
| `Receiver::answer_refused(block, segment)` (`receiver.hpp:972`) sends `ack_now(block, Edge::Restate)` for a segment that occupies sequence space and carries no SYN, and `answer_through_limiter` otherwise. `ack_now` (`:1010`) calls `send_pure_ack` then `lifecycle_.maybe_finish`, and queues the ACK for the flush when the device refused it. | Task 4 |
| `Timestamps::rejects(value, rst, now)` (`tcp_timestamps.hpp:73`) exempts every RST. `tcp_paws_reject` exempts a RST only when TS.Recent was set at least 60 s ago (`include_net_tcp.h:1979-1992`), and `tcp_timewait_state_process` uses it for every segment. | Task 4 |
| `ControlBlock` (`control_block.hpp`) has two `TimerNode`s, `timer` and `ack_timer`, built from two trampolines the `Stack` passes through `StackContext`'s constructor (`stack_context.hpp:34`, `tcp_stack.hpp:83-87`); four `Link`s for the intrusive lists; `clear()` asserts both timers unarmed and every link unlinked. `ConnectionList<C, Member>` (`connection_list.hpp`) has `push_back`, `remove` (a no-op when not linked), `pop_front`, `front`, `contains`, `size`. | Tasks 3, 4 |
| `ConnectionTable::take_slot` (`connection_table.hpp:48`) pops a free index, slot 0 first, and `free_slot` pushes one back, so a slot just freed is the next one taken. `place` (`:120`) skips a port whose flow `flows_.find` holds. | Tasks 1, 4 |
| `IsnGenerator::numbers(local, remote, now)` (`isn_generator.hpp:53`) returns the flow's sequence number and timestamp offset; `force(isn)` replaces the sequence number once. `Lifecycle::open` (`:397`) is its only caller. | Task 5 |
| `tcp::State` (`tcp_config.hpp:21`) ends at `LastAck`. `scenario::state_name` (`fixtures/scenario/run/scenario_names.cpp:9`) switches over every enumerator with no default. `runtime::detail::ClosedPolicy::begin` (`stream_policies.hpp:148`) and the tap suite (`test_tcp_tap.cpp:551,1153,1606`) test `state() == State::Closed`. | Tasks 4, 8 |
| The runner's `call_close` (`fixtures/scenario/run/runner.cpp:540`) calls the brick's `close()` and marks the binding `Closed`; `on_event` (`:330`) releases a connection at its first terminal event. The capture (`capture/capture.cpp:200`) records the connections the runner hands it as `Live{descriptor, connection}`. Option lines are parsed by `set_duration` and `set_count` in `script/parse_script.cpp:690-780` into `ScriptTcpOptions` (`script/script.hpp:109`) and applied in `run/harness.cpp:104-175`. | Tasks 2 to 6 |
| `TcpFixture` (`tests/shared/tcp/tcp_fixture.hpp`): `open_passive(peer)`, `open_passive(peer, round_trip)`, `open_active(peer)`, `receive(frame)`, `advance(duration)`, `collect()`, `collect_queued()`, `poll()`, `configure_tcp(config)`, `force_next_isn(isn)`, members `tcp_`, `wheel_`, `now_`, `peer_`. `TcpRefusingFixture` adds `refuse()` and `allow()`. `frames::TcpPeer` has `syn()`, `ack()`, `ack(frame)`, `data(bytes)`, `fin()`, `rst()`, `segment(flags, payload, sequence, acknowledgement)`, `see(frame)`, `snd_nxt()`, `rcv_nxt()`, `set_timestamps`, `set_sack_permitted`, `set_window`. | Every test |
| Linux: every rule this plan builds is quoted with its lines in `reference/linux-report.md`; the spec's "What Linux does, checked" cites the same lines. | Tasks 2 to 6 |

## Read This First

Baseline commands, on a checkout of `main` at or after 34132a4:

```bash
git switch -c tcp/life-cycle
cmake --preset debug && cmake --build --preset debug && ctest --preset debug      # note the count: the baseline
./scripts/check-format.sh && ./scripts/check-includes.sh
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios               # note the count of script runs
```

**What `release()` does**, by the state it finds (Task 2; the row for `TimeWait` in Task 4):

```
Closed                                      the slot is freed
TimeWait                                    hand over: no RST, the wait runs on, the slot is freed at its end
FinWait1, FinWait2, Closing, LastAck        nothing unread: hand over, no RST
                                            something unread: ++release_resets_unread, then as abort, the slot freed
SynSent, Established, CloseWait             as today: abort (no RST in SynSent), the slot freed
```

**Hand over** (`Lifecycle::hand_over`): `owned` false; the block's events cleared and the block off the event list; the open preparation dropped; both chains of held packets back to the pool and the SACK blocks dropped; `++connections_released` unless the state is `TimeWait`; a keepalive timer cancelled; in `FinWait2` the FIN-WAIT-2 timer armed (Task 3); in `TimeWait` the block joins the list of released waits (Task 4).

**How a released connection ends**, each in one place:

```
the close completes     LastAck: the ACK frees it. FinWait2 + the peer's FIN, Closing + the ACK: TimeWait (Task 4;
                        until then the slot is freed there). ++connections_closed in every case.
data arrives            past the ACK step: payload_length > 0, or a FIN with the segment above a gap:
                        reply_reset(source, header, length), ++released_reset_on_data, the slot freed        Task 2
the FIN never comes     the FIN-WAIT-2 timer: ++released_fin_wait2_timeouts, the slot freed, nothing sent    Task 3
the peer goes silent    retransmit_count reaches min(released_retries, data_retries), or the user timeout:
                        ++released_timed_out, the slot freed, nothing sent                                   Task 2
the peer resets it      a RST at an exact position: ++released_reset, the slot freed                         Task 2
```

**A segment in `TimeWait`** (`Receiver::receive_time_wait`, Tasks 4 and 5), with `next` RCV.NXT:

```
0  paws = block.timestamps.rejects_in_time_wait(ts_value, rst, now)
1  !paws && SEG.SEQ == next && (the segment is empty || RST):
       RST   -> end_wait(Reset)
       else  -> restart_wait; timestamps.update; no answer
2  SYN && !RST && !ACK && !paws && (SEG.SEQ after next || (timestamps in use && TSval strictly newer than TS.Recent))
   && a listener on the local port:
       isn = IsnGenerator::after(SND.NXT); end_wait(Reopened); passive_open(datagram, segment, isn)         Task 5
3  any other RST -> dropped, nothing sent
4  everything else: (ACK set || paws) -> restart_wait; then answer_refused(block, segment)
every segment but the one step 2 accepts: ++dropped_time_wait
```

**The end of a wait** (`Lifecycle::end_wait`): a released block is freed; an owned one becomes `Closed` through `set_closed`, with no event. `Expired` counts nothing, `Reset` counts `time_wait_reset`, `Reopened` `time_wait_reopened`, `Taken` `time_wait_taken`.

**A keepalive expiry** (`Keepalive::expire`, Task 6), in this order:

```
1  the retransmission queue is not empty        -> Wait, idle
2  now - heard < idle                           -> Wait, idle - (now - heard)
3  heard >= probed (an answer since the probe)  -> out = 0
4  user_timeout == 0 ? out >= limit
                     : now - heard >= user_timeout && out > 0   -> GiveUp
5  else                                         -> Probe, interval      (the caller calls probed(now) when it left)
```

**What the tests can count on.** A fixture's handshake has a round trip of zero, so the RTO is `rto_min`, 200 ms, doubling: a FIN goes again 200 ms and 600 ms after it left, and with a cap of 2 the connection is given up at 1.4 s. The FIN-WAIT-2 wait at that RTO is `max(fin_wait2_timeout, 700 ms)`. The wheel fires a timer once per `advance`, so a test of a schedule steps the clock by at most one interval per call. A `frames::TcpPeer` offers no timestamps until `set_timestamps(value)`, and echoes the stamp of the last frame it was told to `see`. Two empty segments the first checks refuse within 500 ms draw one answer.

**Code-base traps for this change** (the rest are in `AGENTS.md`):

- The layouts of `TcpConfig`, `TcpCounters` and `ControlBlock` change in almost every task; `gcc-debug` is built with `--clean-first` in Task 9, and a `gcc-debug` abort before then is first rebuilt clean.
- `State` gains an enumerator in Task 4, and `-Werror=switch` fails every `switch` over `State` without a default: `scenario_names.cpp` is one; find the rest by building.
- From Task 4 on, a test that closes first and then counts slots or flows steps the clock past `time_wait`, or sets `time_wait` short. `slots_in_use()` and `table_size()` are not the same number: a `Closed` connection that is not released holds a slot and no flow.
- A handle is invalid after `release()` by contract, but its memory is the stack's: a test reads a released connection through `tcp_->connection(index)`.
- `EXPECT_DEBUG_DEATH` matches the assertion's text; keep `"release of a free slot"` for a free slot.
- clang-tidy's `readability-convert-member-functions-to-static` fires on a member that ignores `this`; every new member here reads the context or the block.

## How to Execute and Review

One task at a time, in order; each ends with every listed test passing and a commit. Before writing a part the spec ties to Linux, read the Linux function the task names in the reference folder and stop if it does not say what the spec says.

Per task, a reviewer checks:

1. **Spec conformance.** The task's interfaces match this plan's Interfaces blocks exactly; the behaviour matches the spec sections the task cites; the values of "Global Constraints" appear verbatim; a departure from an RFC or from Linux is one the spec's "Where this departs" lists, with its comment in the code.
2. **The anti-goals.** No RST from `release()` after `close()` with nothing unread; no event, held packet or stale table entry of a released connection; every end frees the slot; no owned slot taken; no timer armed per segment; nothing logs, allocates beyond the pools or reads a clock.
3. **Owned state.** Each new field sits in the part that owns its concern with the operations on it; the `Receiver` gains procedure and no fields; the dependency between the four parts is as before.
4. **Repository rules.** `AGENTS.md` Rules and `codestyle.md`, and the include rules.
5. **Tests.** Each test pins a behaviour that could regress; none needs root, hugepages or a card; every existing test that changed has the spec's sentence that changes it in the commit message or beside the assertion; the scripts binary passes in every mode and policy; every number in a new or changed script is derived, and its header says how.
6. **Build.** `cmake --build --preset debug` is warning-free (clang-tidy runs inside it); both check scripts pass; `asan` and `tsan` pass at the task's last commit.

At the end, a whole-branch review against the spec's "Goals", "Anti-goals", "Where this departs" and "Testing", then the completion gates of Task 9. Pushing the branch, opening the pull request and commenting on #21 wait for the author's go-ahead.

## Review Focus

Five conditions the spec implies that are most likely to bite, each with its pin in the task that owns the code:

1. **A slot used again.** A slot freed by a released connection's end, by the end of a wait or by a take is the very next one handed out. The connection that gets it must start with no third timer armed, off the list of waits, with `owned` as its open sets it, no keepalive stamp or count of the old one, and its own events. Pinned by `TheNextConnectionOnAFreedSlotStartsClean` in Tasks 2, 4 and 6.
2. **An end in the middle of a call.** A released connection is freed inside `receive_synchronized` (the ACK in `LastAck`, the reset for data, a RST) or inside a timer, and the code that called goes on. Nothing may touch the block afterwards: no ACK left queued for the flush, no timer armed, no event pending, every node back in its pool. Pinned by `AnEndInsideASegmentLeavesNothingBehind` in Task 2 and `TheEndOfAWaitLeavesNothingBehind` in Task 4.
3. **The device refuses.** The RST for unread data, the RST for arriving data, the ACK that precedes `TimeWait`, an answer in `TimeWait` and a keepalive probe can each meet a refusing device. The slot must still be freed, the wait must still begin once the ACK has left, an answer must go at the flush once and not in a loop, and a refused probe must not count. Pinned on `TcpRefusingFixture` by `AResetTheDeviceRefusesStillFreesTheSlot` in Task 2, `AnAnswerInTheWaitTheDeviceRefusesGoesAtTheFlushOnce` in Task 4 and `ARefusedProbeIsNotCountedAndIsTriedAgain` in Task 6.
4. **Sequence space that wraps.** The exact position of a RST in `TimeWait`, the test "SEG.SEQ after RCV.NXT" for a SYN, the new initial sequence number across 2^32, and the probe at SND.UNA - 1 when SND.UNA is zero. Pinned by `TheExactPositionHoldsAcrossTheTopOfTheSequenceSpace` in Task 4, `TheNewNumberWrapsPastZeroToOne` in Task 5 and `TheProbeSitsOneBelowAnUnaOfZero` in Task 6.
5. **A wait or an idle period that is touched again and again.** A thousand restarts of one wait must leave one timer armed and the block once on the list; a connection that hears a segment every tick for an hour must arm no timer and send no probe. Pinned by `AThousandRestartsKeepOneTimerAndOnePlaceInTheList` in Task 4 and `SegmentsEveryTickForAnHourProbeNothing` in Task 6.

---

## File Structure

| File | Responsibility |
|---|---|
| `common/tcp/config/tcp_config.hpp` | `State::TimeWait`; the six settings and their validation. |
| `common/tcp/config/tcp_counters.hpp` | The thirteen counters; `dropped_closed` removed. |
| `common/tcp/connection/detail/keepalive.hpp` (new) | `Keepalive`: the stamp of the last segment heard, the count of probes, the verdict of an expiry. |
| `common/tcp/connection/detail/control_block.hpp` | `taken`; the third timer and what it is armed for; the link of the list of waits; the keepalive part. |
| `common/tcp/connection/detail/tcp_timestamps.hpp` | PAWS as TIME_WAIT applies it. |
| `common/tcp/connection/tcp_connection.hpp` | `owned()`; the comments on `close`, `abort` and `release`. |
| `common/tcp/stack/detail/lifecycle.hpp` | `release` by state; the released connection and its ends; `TimeWait` in and out; the third timer's expiry; the list of waits and the take; a `Closed` connection out of the flow table. |
| `common/tcp/stack/detail/receiver.hpp` | The case for `TimeWait`; the reset for data on a released connection; the stamp at the ACK step; the SYN handed on with its number. |
| `common/tcp/stack/detail/transmitter.hpp` | The cap of a released connection; the keepalive probe. |
| `common/tcp/stack/detail/isn_generator.hpp` | The number a SYN in `TimeWait` is given. |
| `common/tcp/stack/detail/stack_context.hpp`, `common/tcp/stack/detail/connection_table.hpp`, `common/tcp/stack/tcp_stack.hpp` | The third trampoline; slots in use; the accessors for tests and monitoring. |
| `common/tcp/CMakeLists.txt`, `common/tcp/export/aloe/tcp` | The new header, where headers are listed. |
| `common/stream/stream/stream_events.hpp` | Comments only. |
| `common/runtime/stream/stream_policies.hpp`, `stream_handle.hpp` | `TimeWait` read as closed; the comment on what the destructor leaves. |
| `fixtures/scenario/script/script.hpp`, `script/parse_script.cpp`, `run/harness.cpp`, `run/runner.{hpp,cpp}`, `run/scenario_names.cpp` | Six option lines; `close(fd)`; connections kept for the capture after `close(fd)`; the state's name. |
| `benchmarks/tick_to_trade/stack_sanity.hpp`, `tests/unit_tests/benchmarks/test_stack_config.cpp`, `tests/shared/tcp/tcp_sack_brick.hpp` | The drop counters they list. |
| `tests/unit_tests/common/tcp/test_tcp_{release,time_wait,keepalive}.cpp` (new), `tests/unit_tests/common/tcp/CMakeLists.txt` and the existing test files | The tests. |
| `tests/scenarios/tcp/close/*.pkt`, `tests/scenarios/tcp/keepalive/*.pkt` (new area) | The scripts. |
| `tests/manual_tests/tcp/test_tcp_tap.cpp` | A clean close read from the event; one keepalive case. |
| `docs/architecture/{tcp,stream,runtime,scenario}.md`, `docs/design/traces/close.js`, `docs/roadmap.md`, `README.md`, `docs/benchmarks/tick-to-trade.md`, `AGENTS.md` | The documentation. |

The names this plan fixes (plan's calls, but for the six settings, `TimeWait` and the option lines, which are the spec's), used from the task that adds each:

| Name | Meaning | Task |
|---|---|---|
| `ControlBlock::taken` | The slot is a connection's, from the open that took it to `free_slot`. | 1 |
| `Stack::slots_in_use()`, `Stack::in_use(index)` | Slots taken, owned or not; whether one slot is. | 1 |
| `TcpConfig::released_retries` | The cap of a released connection. | 2 |
| `Connection::owned()` | False once the stack holds the connection, and for a free slot. | 2 |
| `TcpCounters::connections_released` | Connections released before their close was complete. | 2 |
| `TcpCounters::release_resets_unread` | RSTs `release()` sent because bytes were unread on a closing connection. | 2 |
| `TcpCounters::released_reset_on_data`, `released_timed_out`, `released_reset` | Released connections ended by arriving data, by the cap or the user timeout, by the peer's RST. | 2 |
| `detail::LifeTimerKind`, `ControlBlock::life_timer`, `ControlBlock::life_kind` | The third timer and its use: `None`, `Keepalive`, `FinWait2`, `TimeWait`. | 3 |
| `TcpConfig::fin_wait2_timeout`, `TcpCounters::released_fin_wait2_timeouts` | The FIN-WAIT-2 timer and its expiries. | 3 |
| `State::TimeWait`, `TcpConfig::time_wait` | The state and its length. | 4 |
| `TcpCounters::time_waits`, `time_wait_reset`, `time_wait_taken`, `time_wait_reopened`, `dropped_time_wait` | Waits entered; ended by a RST, by a take, by a SYN that opened a new connection (counted from Task 5); segments that arrived in a wait. | 4 |
| `detail::WaitEnd` | `Expired`, `Reset`, `Reopened`, `Taken`. | 4 |
| `ControlBlock::wait_link`, `Stack::released_in_time_wait()` | The list of released waits and its size. | 4 |
| `TcpConfig::keepalive_idle`, `keepalive_interval`, `keepalive_probes` | Keepalive. | 6 |
| `TcpCounters::keepalive_probes_sent`, `connections_keepalive_timed_out` | Probes that left; of `connections_timed_out`, those keepalive ended. | 6 |
| `--tcp_released_retries`, `--tcp_fin_wait2_timeout_ms`, `--tcp_time_wait_ms`, `--tcp_keepalive_idle_ms`, `--tcp_keepalive_interval_ms`, `--tcp_keepalive_probes` | Scenario option lines. | 2, 3, 4, 6 |

---

## Task 1: `Closed` leaves the flow table

Spec: "`Closed` leaves the flow table".

**Files:**
- Modify: `common/tcp/connection/detail/control_block.hpp`, `common/tcp/stack/detail/lifecycle.hpp`, `common/tcp/stack/detail/receiver.hpp`, `common/tcp/stack/detail/connection_table.hpp`, `common/tcp/stack/tcp_stack.hpp`, `common/tcp/config/tcp_counters.hpp`, `benchmarks/tick_to_trade/stack_sanity.hpp`, `tests/shared/tcp/tcp_sack_brick.hpp`
- Test: `tests/unit_tests/common/tcp/test_tcp_close.cpp`, `tests/unit_tests/fixtures/scenario/test_runner.cpp`, `tests/unit_tests/benchmarks/test_stack_config.cpp`

**Interfaces:**
- Produces:

```cpp
// ControlBlock
bool taken = false;  ///< The slot is a connection's, from the open that took it to `free_slot`.

// ConnectionTable
/// Slots handed out and not yet given back.
[[nodiscard]] std::size_t slots_in_use() const noexcept;

// Stack, for tests and monitoring
[[nodiscard]] std::size_t slots_in_use() const noexcept;
[[nodiscard]] bool in_use(std::uint32_t index) const noexcept;  // that slot's `taken`
```

  `Lifecycle::set_closed` erases the block's key from the flow table and clears `indexed`. `free_slot` asserts `taken`, keeping the message `"release of a free slot"`, erases the key only when `indexed`, and `ControlBlock::clear` resets `taken`. `connect` and `accept_slot` set `taken` where they take the slot. The `Receiver`'s case for `State::Closed` goes: a block the table finds is never `Closed`, which an assertion states. `TcpCounters::dropped_closed` is removed everywhere "Verified Beforehand" lists it.

- [ ] **Step 1: Write the failing tests**

| Test | Does | Expects |
|---|---|---|
| `AClosedConnectionLeavesTheFlowTable` | one case each for a peer's RST, `abort()`, a timeout (`data_retries = 1`) and a close completed in `LastAck`; no `release()` | `table_size() == 0`, `slots_in_use() == 1`, `unread()` as it was |
| `ASegmentForAClosedConnectionIsResetAsForNoConnection` | after a peer's RST, the peer's data, then its RST | one RST out for the data, none for the RST; `dropped_no_connection == 2` |
| `ASynForAClosedConnectionsFlowOpensAnother` | a peer resets, then sends a SYN from the same port to the listener, the old handle not released | a SYN-ACK; after the handshake a second connection with another `index()`; the old one's unread bytes still readable; `release()` of the old one leaves the new one open |
| `ReleaseOfAClosedConnectionFreesItsSlot` | `abort()` then `release()` | `slots_in_use() == 0`, nothing sent by `release()` |

`ReceivedResetThenLateSegmentsGetRstAndRstGetsSilence` is derived again: `dropped_closed` becomes `dropped_no_connection`, by the spec's sentence "a segment for the four-tuple is treated as one for no connection". `ReleaseTwiceIsRejected` must pass unchanged.

- [ ] **Step 2: Run them to see them fail**

Run: `cmake --build --preset debug && ctest --preset debug -R Tcp`
Expected: FAIL to compile on `slots_in_use`, then `AClosedConnectionLeavesTheFlowTable` fails with `table_size() == 1`.

- [ ] **Step 3: Implement** the interfaces above.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS. An existing test that fails on `table_size()` right after `Closed` is derived again by the spec's sentence "`table_size()` falls at `Closed` instead of at `release()`".

- [ ] **Step 5: Commit**

```bash
git add common/tcp benchmarks tests
git commit -m "feat(tcp): a Closed connection leaves the flow table"
```

---

## Task 2: `release()` during a close, and the released connection

Spec: "Ownership: what `release()` means", "A released connection", "How long a released connection can last", "Fixtures and the scenario runner". Read `__tcp_close` (`net_ipv4_tcp.c:3168-3245`), the data check (`net_ipv4_tcp_input.c:7424-7432`, `7473-7505`) and `tcp_orphan_retries` with `tcp_write_timeout` (`net_ipv4_tcp_timer.c:150-164`, `271-297`, `563-568`) first.

**Files:**
- Modify: `common/tcp/stack/detail/lifecycle.hpp`, `common/tcp/stack/detail/receiver.hpp`, `common/tcp/stack/detail/transmitter.hpp`, `common/tcp/connection/tcp_connection.hpp`, `common/tcp/config/tcp_config.hpp`, `common/tcp/config/tcp_counters.hpp`, `fixtures/scenario/script/script.hpp`, `fixtures/scenario/script/parse_script.cpp`, `fixtures/scenario/run/harness.cpp`, `fixtures/scenario/run/runner.{hpp,cpp}`
- Create: `tests/unit_tests/common/tcp/test_tcp_release.cpp` (added to `tests/unit_tests/common/tcp/CMakeLists.txt`), `tests/scenarios/tcp/close/close-fd-finishes-without-a-reset.pkt`, `close-fd-with-unread-data-resets.pkt`, `data-after-close-fd-is-reset.pkt`
- Test: also `tests/unit_tests/fixtures/scenario/test_runner.cpp`, `test_parse_script.cpp`, `test_harness.cpp`

**Interfaces:**
- Consumes: `ControlBlock::taken`, `Stack::slots_in_use()`, `Stack::in_use(index)` from Task 1.
- Produces:

```cpp
// TcpConfig
/// Expiries of the retransmission timer or the probe timer before a released connection is given up; the smaller
/// of it and `data_retries` applies. Linux's tcp_orphan_retries, as a count.
std::uint8_t released_retries = 8;

// Connection, for tests and monitoring
[[nodiscard]] bool owned() const noexcept;

// Lifecycle
void release(ControlBlock& block) noexcept;        // by the table under "Read This First"
void released_data(ControlBlock& block) noexcept;  // ++released_reset_on_data, the slot freed
// private
void hand_over(ControlBlock& block) noexcept;
/// A connection nobody owns ends: a half-open one counted in `handshakes_failed`, a released one in `released`;
/// its slot is freed. False, and nothing done, for an owned connection. Replaces `discard_unowned`.
[[nodiscard]] bool end_unowned(ControlBlock& block, std::uint64_t TcpCounters::* released) noexcept;

// Transmitter
/// What `retransmit_count` is held against off the handshake: `data_retries`, or for a connection the stack
/// holds the smaller of it and `released_retries`.
[[nodiscard]] std::uint8_t data_retry_cap(const ControlBlock& block) const noexcept;
```

  The rest, each in the one place named:
  - `Lifecycle::raise` returns at once for a block that is not owned. This is the tick path's comparison; if Task 9's rerun shows it, the fallback is to let such a block raise and have `pop_event` skip and clear it, with `pending_events()` documented as an upper bound.
  - `Lifecycle::finish` counts `connections_closed`, then frees a released block and, for an owned one, does what it does today.
  - `peer_reset`, `time_out` and `fail_unresolved` call `end_unowned` with `released_reset`, `released_timed_out` and `released_timed_out`.
  - `Receiver::receive_synchronized`, after `receive_ack` returned true: `if (!block.owned)`, and the segment has `payload_length > 0` or carries a FIN with `sequenced == Sequenced::AboveGap`, then `transmitter_.reply_reset(datagram.source, segment.header, segment.length())`, `lifecycle_.released_data(block)` and return. A comment names RFC 1122 4.2.2.13 and `TCPAbortOnData`.
  - `Transmitter::on_retransmit_timeout`: the closed-window branch is taken only for an owned block; a released one goes through the ordinary branch at any window, against `data_retry_cap(block)`. `on_probe_timeout`: for a released block, `retransmit_count >= data_retry_cap(block)` is `TimedOut` before `probe.expire`, else `++retransmit_count`. A comment names `tcp_timer.c:563-568`.
  - An assertion in `release` for a block that is taken and not owned: `"release of a connection the stack holds"`; a release build ignores the call.
  - The runner's `call_close`: on a connection, `release()` alone when `unread().size() > 0`, else `close()` then `release()`; the descriptor is erased at once. The runner keeps `{descriptor, connection}` of each connection it closed this way and hands them to the capture with the live ones, dropping an entry when `in_use(index)` is false or when an event or a `connect` names that connection again.
  - `ScriptTcpOptions::released_retries` and `--tcp_released_retries`.

- [ ] **Step 1: Write the failing tests**

In `test_tcp_release.cpp`, on `TcpFixture` unless a row says otherwise. "Closing" below is reached by `close()` then the peer's FIN before its ACK; "LastAck" by the peer's FIN then `close()`.

| Test | Does | Expects |
|---|---|---|
| `ReleaseAfterCloseSendsNoReset` | for each of `FinWait1`, `FinWait2`, `Closing`, `LastAck`: nothing unread, `release()` | nothing sent, `resets_sent == 0`, `slots_in_use() == 1`, `connections_released == 1`, `connection(index).owned()` false |
| `ReleaseWithUnreadBytesResets` | the same four states with four bytes unread | one RST with ACK at SND.NXT, `release_resets_unread == 1`, `connections_released == 0`, `slots_in_use() == 0` |
| `WhatIsHeldAboveAGapIsNotUnread` | a peer with SACK; a segment above a gap held; `close()`, `release()` | no RST; `nodes_available()` back to its value before the segment |
| `AReleasedConnectionResendsItsFinAndCompletes` | released in `FinWait1`; 200 ms pass; the peer acknowledges the FIN and sends its own | the FIN again at 200 ms with its first number; one ACK at once for the peer's FIN; no RST; `connections_closed == 1`; `pending_events() == 0` throughout |
| `ReleaseDropsAPendingEvent` | `close()`, the peer's ACK raises `Acked`, not polled; `release()`; then the peer's FIN | `pending_events() == 0` after the release and after the FIN; `poll()` empty |
| `DataForAReleasedConnectionIsReset` | released in `FinWait1`, and again in `FinWait2`: payload at RCV.NXT; payload with a FIN; a bare FIN ten above RCV.NXT | each draws one frame with flags exactly RST and sequence equal to the segment's acknowledgement number; `released_reset_on_data` counts it; `slots_in_use() == 0` |
| `AnAckOrTheFinInOrderIsNotData` | released in `FinWait1`: a pure ACK below the FIN; then the FIN at RCV.NXT | no RST, the slot still taken after the ACK |
| `TheAckOfTheFinThatAlsoBringsDataResets` | released in `FinWait1`: one segment acknowledges the FIN and carries payload | a RST; the slot freed (`tcp_input.c:7424-7432`) |
| `AReleasedConnectionGetsReleasedRetries` | `released_retries = 2`; released in `FinWait1`; steps of 100 ms | the FIN again at 200 and 600 ms; at 1.4 s the slot is free, nothing was sent, `released_timed_out == 1`, `connections_timed_out == 0`, no event |
| `TheSmallerCapApplies` | `data_retries = 1`, `released_retries` at its default | one resend at 200 ms; freed at 600 ms |
| `AnAnsweredClosedWindowDoesNotKeepIt` | `released_retries = 2`; the peer's window zero; `close()` leaves the FIN waiting; `release()`; the peer answers every probe with window zero | freed at the third expiry; the same script without `release()` keeps the connection |
| `AnAckOfNewDataClearsTheCount` | `released_retries = 2`; one segment committed, `close()`, `release()`; one expiry; the peer acknowledges the data alone; two more expiries | freed only after the two that follow the ACK |
| `TheUserTimeoutFreesIt` | `user_timeout = 500 ms`; released in `FinWait1` | freed at 500 ms, `released_timed_out == 1`, nothing sent |
| `ARstAtRcvNxtFreesAReleasedConnection` | a RST at RCV.NXT; in a second case a RST one byte above it | the first: `released_reset == 1`, `connections_reset == 0`, the slot free; the second: a challenge ACK, the slot taken |
| `TheConfigurationRefusesZeroReleasedRetries` | `released_retries = 0`; and `data_retries = 1` with `released_retries` at 8 | `std::invalid_argument` for the first; the second is accepted |
| `ReleaseOfAReleasedConnectionIsRejected` | `close()`, `release()`, `release()` | `EXPECT_DEBUG_DEATH(..., "release of a connection the stack holds")`; `slots_in_use() == 1` |
| `AnEndInsideASegmentLeavesNothingBehind` | for each of: the ACK that frees a released `LastAck`, the reset for data, a RST at RCV.NXT | after the call: `wheel_.pending() == 0`, `pending_events() == 0`, `slots_in_use() == 0`, `nodes_available()` and `send_nodes_available()` at their values before the connection opened; the next `collect()` holds only the frame the row above expects; `advance(70 s)` sends nothing |
| `TheNextConnectionOnAFreedSlotStartsClean` | a released connection ends by the cap; a new peer opens | the new connection has the same `index()`, `owned()` true, `retransmit_count() == 0`, raises `Accepted` and `Readable` |
| `AResetTheDeviceRefusesStillFreesTheSlot` (`TcpRefusingFixture`) | `refuse()`; `release()` with a byte unread; and data arriving for a released connection | `slots_in_use() == 0` in both; no RST left; nothing is retried at the next flush |

`ReleaseOfAnOpenConnectionResetsAndFreesWithNoEvent` and `CloseInOtherStatesDoesNothing` in `test_tcp_close.cpp` must pass unchanged.

The runner, in `test_runner.cpp`: `close(fd)` on a connection with nothing unread sends a FIN and no RST and frees the number at once, so `accept(3, ..., ...) = 4` works on the next line; with bytes unread it sends a RST and no FIN; the capture still lists the connection under its old descriptor on the lines after `close(fd)` until its slot is free. `test_parse_script.cpp` and `test_harness.cpp`: `--tcp_released_retries=3` is parsed and reaches `TcpConfig`.

Scripts, each over a passive open with timestamps as the existing `close/` scripts are:

- `close-fd-finishes-without-a-reset.pkt`: `close(4)`; `> F.`; nothing from the peer; at `+0.2` the FIN again; the peer's ACK, then its FIN; `> .` at once.
- `close-fd-with-unread-data-resets.pkt`: five bytes in, not read; `close(4)`; `> R.` at SND.NXT and no FIN.
- `data-after-close-fd-is-reset.pkt`: `close(4)`; `> F.`; the peer's ACK; then five bytes from the peer at `+0.1`; `> R` with the sequence number of the segment's acknowledgement.

- [ ] **Step 2: Run them to see them fail**

Run: `ctest --preset debug -R 'Tcp|Scenario'`
Expected: FAIL: `ReleaseAfterCloseSendsNoReset` sees a RST.

- [ ] **Step 3: Implement** the interfaces above, the `Lifecycle` first, then the `Receiver`'s test, the `Transmitter`'s cap, the runner.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS. A script that fails because it calls `close(fd)` with bytes unread, or sends data after it, is derived again by the spec's sentence on the runner's `close(fd)`. Then `python3 scripts/check-design-traces.py --build build/debug`: if the close trace's captured values no longer match a run, correct those values here; its prose and steps are Task 9's.

- [ ] **Step 5: Commit**

```bash
git add common/tcp fixtures/scenario tests
git commit -m "feat(tcp): release() after close() leaves the close to the stack"
```

---

## Task 3: The third timer, and the FIN-WAIT-2 timer on it

Spec: "A released connection", end 3; "Parts, and where the state lives". Read `tcp_fin_time` (`include_net_tcp.h:1940-1950`) and the FIN_WAIT2 substate (`net_ipv4_tcp_minisocks.c:131-184`) first.

**Files:**
- Modify: `common/tcp/connection/detail/control_block.hpp`, `common/tcp/stack/detail/stack_context.hpp`, `common/tcp/stack/tcp_stack.hpp`, `common/tcp/stack/detail/lifecycle.hpp`, `common/tcp/config/tcp_config.hpp`, `common/tcp/config/tcp_counters.hpp`, `fixtures/scenario/script/script.hpp`, `fixtures/scenario/script/parse_script.cpp`, `fixtures/scenario/run/harness.cpp`
- Create: `tests/scenarios/tcp/close/fin-wait-2-times-out.pkt`
- Test: `tests/unit_tests/common/tcp/test_tcp_release.cpp`, `tests/unit_tests/fixtures/scenario/test_parse_script.cpp`

**Interfaces:**
- Consumes: `Lifecycle::hand_over`, `end_unowned` from Task 2.
- Produces:

```cpp
// control_block.hpp
/// What the connection's third timer, `life_timer`, is armed for; one use at a time.
enum class LifeTimerKind : std::uint8_t {
    None,       ///< Not armed.
    Keepalive,  ///< An owned connection past the handshake, with keepalive on.
    FinWait2,   ///< A released connection waits for the peer's FIN.
    TimeWait,   ///< The wait after a close this side began.
};

// ControlBlock: the constructor takes a third trampoline, after `fire_ack`
ControlBlock(Stack<Ip, CongestionControl>& owner, loop::Timer::Function fire, loop::Timer::Function fire_ack,
             loop::Timer::Function fire_life, std::uint32_t slot, std::uint16_t stack_mss) noexcept;
TimerNode life_timer;                             // at the cold end, after `ack_timer`
LifeTimerKind life_kind = LifeTimerKind::None;

// StackContext: the constructor takes `fire_life` after `fire_ack`; Stack passes &Stack::on_life_timer_fired
static void on_life_timer_fired(loop::Timer& timer) noexcept;   // Stack: block.stack.lifecycle_.on_life_timer(block)

// Lifecycle
Lifecycle(Context& context, Transmitter& transmitter, loop::TimerWheel& wheel);
void on_life_timer(ControlBlock& block) noexcept;   // by `life_kind`, which it clears first
void disarm_life(ControlBlock& block) noexcept;     // cancels, and sets `None`

// TcpConfig
/// The least a released connection waits in FinWait2 for the peer's FIN; the wait is the larger of it and 3.5
/// times the RTO. Linux's tcp_fin_timeout.
core::Duration fin_wait2_timeout = std::chrono::seconds{60};
```

  `hand_over` calls `disarm_life` first, whatever the timer was armed for. Then `hand_over` in `FinWait2`, and `fin_acknowledged` when it moves a released block from `FinWait1` to `FinWait2`, arm `life_timer` as `FinWait2` for `max(fin_wait2_timeout, rto * 7 / 2)` from the stack's stamp. The expiry counts `released_fin_wait2_timeouts` and frees the slot; nothing is sent. Nothing re-arms it. `free_slot`, `set_closed` and the `Stack`'s destructor call `disarm_life`; `ControlBlock::clear` asserts it unarmed and resets `life_kind`. `ScriptTcpOptions::fin_wait2_timeout` and `--tcp_fin_wait2_timeout_ms`.

- [ ] **Step 1: Write the failing tests**

| Test | Does | Expects |
|---|---|---|
| `AReleasedFinWait2IsFreedByItsTimer` | `fin_wait2_timeout = 2 s`; `close()`, the peer's ACK, `release()`; steps of 500 ms | the slot taken at 1.5 s, free at 2 s; nothing sent; `released_fin_wait2_timeouts == 1`; no event |
| `TheTimeRunsFromTheAckOfTheFin` | the same setting; `release()` in `FinWait1`; the peer's ACK 100 ms later, before the first expiry of the RTO, so the RTO is still 200 ms | the slot taken at 2 s, free at 2.1 s |
| `APureAckDoesNotExtendIt` | the same setting; a pure ACK from the peer every 500 ms | free at 2 s all the same |
| `TheWaitIsAtLeastThreeAndAHalfRtos` | `fin_wait2_timeout = 100 ms`; the RTO is 200 ms | the slot taken at 600 ms, free at 700 ms |
| `TheLateFinFindsNoConnection` | after the expiry, the peer's FIN | a RST with the sequence number of the FIN's acknowledgement; `dropped_no_connection == 1` |
| `ThePeersFinBeforeTheTimerCompletesTheClose` | the peer's FIN at 1 s | one ACK; `connections_closed == 1`; `wheel_.pending() == 0` once the slot is free |
| `AnOwnedFinWait2HasNoTimer` | `close()`, the peer's ACK, no release; one hour in steps of a minute | the state is `FinWait2`; `wheel_.pending() == 0` |
| `TheConfigurationRefusesABadFinWait2Timeout` | zero; negative; half the wheel's resolution; above a quarter of `core::Duration` | `std::invalid_argument` each |

Script `fin-wait-2-times-out.pkt`, with `--tcp_fin_wait2_timeout_ms=1000`: `close(4)`; `> F.`; the peer's ACK; nothing outbound through `+1.0`; the peer's FIN at `+1.5`; `> R` with the sequence number of that FIN's acknowledgement. Its header says the RTO is 200 ms, so 3.5 times it is 700 ms and the setting decides.

- [ ] **Step 2: Run them to see them fail**

Run: `ctest --preset debug -R 'Tcp|Scenario'`
Expected: FAIL: `AReleasedFinWait2IsFreedByItsTimer` finds the slot taken at 2 s.

- [ ] **Step 3: Implement** the interfaces above.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add common/tcp fixtures/scenario tests
git commit -m "feat(tcp): a third timer per connection, and the FIN-WAIT-2 timer of a released one"
```

---

## Task 4: TIME_WAIT

Spec: "TIME_WAIT", but its step 2, which is Task 5's; "The runtime", second bullet. Read `tcp_time_wait` (`net_ipv4_tcp_minisocks.c:333-394`), `tcp_timewait_state_process` (`:118-289`) and `tcp_paws_reject` (`include_net_tcp.h:1952-1992`) first.

**Files:**
- Modify: `common/tcp/config/tcp_config.hpp`, `common/tcp/config/tcp_counters.hpp`, `common/tcp/connection/detail/control_block.hpp`, `common/tcp/connection/detail/tcp_timestamps.hpp`, `common/tcp/stack/detail/lifecycle.hpp`, `common/tcp/stack/detail/receiver.hpp`, `common/tcp/stack/tcp_stack.hpp`, `common/tcp/connection/tcp_connection.hpp`, `common/runtime/stream/stream_policies.hpp`, `fixtures/scenario/run/scenario_names.cpp`, `fixtures/scenario/script/script.hpp`, `fixtures/scenario/script/parse_script.cpp`, `fixtures/scenario/run/harness.cpp`, `benchmarks/tick_to_trade/stack_sanity.hpp`, `tests/shared/tcp/tcp_sack_brick.hpp`
- Create: `tests/unit_tests/common/tcp/test_tcp_time_wait.cpp` (added to the CMake list), `tests/scenarios/tcp/close/time-wait-ends-on-a-reset.pkt`
- Test: also `tests/unit_tests/common/tcp/test_tcp_close.cpp`, `test_tcp_timestamps.cpp`, `tests/unit_tests/common/runtime/test_streams.cpp`, `tests/unit_tests/benchmarks/test_stack_config.cpp`, `tests/scenarios/tcp/close/local-close-then-remote-fin.pkt`

**Interfaces:**
- Consumes: `life_timer`, `LifeTimerKind::TimeWait`, `disarm_life` from Task 3; `hand_over`, `end_unowned` from Task 2; `taken` and the flow table's rule from Task 1.
- Produces:

```cpp
// tcp_config.hpp: appended after LastAck, so no existing value moves
enum class State : std::uint8_t { /* ... */ LastAck, TimeWait };
/// How long a connection stays in TimeWait after a close this side began. Linux's TCP_TIMEWAIT_LEN; RFC 9293
/// says 2 MSL, four minutes.
core::Duration time_wait = std::chrono::seconds{60};

// tcp_timestamps.hpp
/// PAWS as TIME_WAIT applies it (Linux's tcp_paws_reject): as `rejects`, but a RST is exempt only when TS.Recent
/// was set at least 60 seconds ago.
[[nodiscard]] bool rejects_in_time_wait(std::optional<std::uint32_t> value, bool rst,
                                        core::TimePoint now) const noexcept;

// lifecycle.hpp
/// Why a wait ends.
enum class WaitEnd : std::uint8_t { Expired, Reset, Reopened, Taken };
void restart_wait(ControlBlock& block) noexcept;             // the timer again for `time_wait` from the stamp
void end_wait(ControlBlock& block, WaitEnd end) noexcept;    // counted by `end`; released: freed; owned: Closed

// ControlBlock
Link<ControlBlock> wait_link{};   ///< On the list of released connections in TimeWait, in the order they joined.

// Stack, for tests and monitoring
[[nodiscard]] std::size_t released_in_time_wait() const noexcept;

// Receiver, private
void receive_time_wait(ControlBlock& block, Datagram& datagram, const Segment& segment) noexcept;
```

  The rest:
  - `Lifecycle::finish`: in `LastAck` as after Task 2. In `FinWait2` and `Closing`: count `connections_closed` and `time_waits`; state `TimeWait`; both other timers unarmed, the block off the ACK and retry lists, `finish_pending` cleared, which is what `set_closed` does without the state, the flow table and the third timer; `life_timer` armed as `TimeWait` for `time_wait`; an owned block raises `Closed`, a released one joins the list.
  - `Receiver::receive_ack` returns false once the state is `Closed` or `TimeWait`: the segment that completed the close has nothing left to do.
  - `release()` in `TimeWait`: `hand_over`, which there counts nothing, returns the in-order packets and puts the block on the list. `abort()` and `close()` do nothing in `TimeWait`.
  - `on_life_timer` for `TimeWait`: `end_wait(block, WaitEnd::Expired)`.
  - `connect` and `accept_slot`: when `take_slot` gives nothing and the list is not empty, `end_wait(*front, WaitEnd::Taken)` and `take_slot` again.
  - `Receiver::on_datagram` dispatches `State::TimeWait` to `receive_time_wait`, which implements steps 0, 1, 3 and 4 of "Read This First"; a SYN goes to step 4 until Task 5. No first check of a synchronized connection runs. Comments name `tcp_timewait_state_process` and, at steps 1, 3 and 4, the line of "Where this departs" each follows.
  - `ClosedPolicy::begin` treats `state() == State::TimeWait` as it treats `Closed`.
  - `scenario::state_name` returns `"TimeWait"`; `ScriptTcpOptions::time_wait` and `--tcp_time_wait_ms`. `dropped_time_wait` joins the benchmark's list of drops that must be zero, its test, and `aloe::testing::drops`.

- [ ] **Step 1: Write the failing tests**

In `test_tcp_time_wait.cpp`. `wait()` below is a local helper: a passive open, `close()`, the peer's ACK of the FIN, the peer's FIN, and the two frames collected.

| Test | Does | Expects |
|---|---|---|
| `TheCloserEntersTimeWait` | `wait()` | state `TimeWait`; events `PeerClosed` and `Closed`, once; `connections_closed == 1`, `time_waits == 1`; `wheel_.pending() == 1`; `table_size() == 1` |
| `ASimultaneousCloseEntersItOnTheAck` | `close()`, the peer's FIN, then the peer's ACK of ours | `Closing`, then `TimeWait` on the ACK |
| `AFinThatAcknowledgesOursEntersItInOneSegment` | `close()`, then one FIN that acknowledges ours | `TimeWait`; one ACK out |
| `TheSecondCloserDoesNot` | the peer's FIN, `close()`, the peer's ACK | `Closed`; `time_waits == 0`; `table_size() == 0` |
| `UnreadBytesStayReadableInTheWait` | four bytes in before `close()`, read after `wait()` | `unread().size() == 4`; `consume(4)` works |
| `CloseAndAbortDoNothingInTheWait` | `close()`, `abort()` in `TimeWait` | nothing sent, the state unchanged, no event |
| `AFinAgainIsAcknowledgedEveryTime` | the peer's FIN again three times, 100 ms apart | three ACKs at SND.NXT acknowledging RCV.NXT; `acks_rate_limited == 0`; `dropped_time_wait == 3` |
| `AFinAgainRestartsTheWait` | `time_wait = 2 s`; the FIN again at 1.5 s | the state is `TimeWait` at 3 s and `Closed` at 3.5 s |
| `AnEmptySegmentAtRcvNxtRestartsItAndDrawsNothing` | `time_wait = 2 s`; a pure ACK at RCV.NXT at 1.5 s | nothing sent; `TimeWait` at 3 s |
| `DataDrawsTheAckAndIsNotTaken` | payload at RCV.NXT | one ACK; `unread()` unchanged; no RST |
| `AnEmptySegmentOutOfPlaceIsAnsweredThroughTheLimiter` | two pure ACKs at RCV.NXT + 100, 100 ms apart; a third 500 ms after the first | two ACKs out; `acks_rate_limited == 1` |
| `ARstAtRcvNxtEndsTheWait` | owned: a RST at RCV.NXT | `Closed`, no second event, `time_wait_reset == 1`, `table_size() == 0`, `wheel_.pending() == 0` |
| `ARstAnywhereElseDoesNothing` | a RST at RCV.NXT + 1 and one at RCV.NXT - 1 | nothing sent, `challenge_acks_sent == 0`, `TimeWait`, the wait not restarted |
| `ASegmentThatFailsPawsDrawsTheAckAndRestarts` | a peer with timestamps; a pure ACK at RCV.NXT with a stamp older than TS.Recent | one ACK; the wait restarted |
| `ARstThatFailsPawsDoesNothing` | the same peer; a RST at RCV.NXT with an older stamp, within 60 s | `TimeWait` |
| `ASynDrawsTheAckUntilItMayOpen` | a SYN from the peer's port to the listener | one ACK through the limiter, `TimeWait`, the wait not restarted (Task 5 changes what a newer SYN does) |
| `TheWaitEndsAfterTimeWait` | owned, the default length | `TimeWait` at 59.9 s; `Closed` at 60 s, no event, `table_size() == 0`, `slots_in_use() == 1` |
| `AReleasedWaitFreesItsSlot` | `wait()`, `release()` with four bytes unread | no RST; `nodes_available()` back at once; `released_in_time_wait() == 1`; at 60 s `slots_in_use() == 0` |
| `AReleasedConnectionEntersTheWaitOnItsOwn` | `close()`, `release()`, the peer's ACK and FIN | one ACK; `released_in_time_wait() == 1`; no event; free at 60 s |
| `AFullTableTakesTheOldestReleasedWait` | `connections = 2`; two released waits, A before B; a third peer's SYN, then a fourth's | the third connection opens in A's slot, `time_wait_taken == 1`, B still waits; the fourth takes B's |
| `ConnectTakesAReleasedWaitToo` | `connections = 1`; one released wait; `connect` | a `SynSent` connection; `time_wait_taken == 1` |
| `AnOwnedWaitIsNeverTaken` | `connections = 1`; an owned wait; a new peer's SYN | `dropped_table_full == 1`; the wait untouched |
| `ConnectDuringTheWaitTakesTheNextPort` | an active open closed first and released; `connect` to the same peer | another local port; with `ephemeral_first == ephemeral_last`, `ConnectError::NoPort` until 60 s have passed |
| `TheConfigurationRefusesABadTimeWait` | zero; negative; half the wheel's resolution; above a quarter of `core::Duration` | `std::invalid_argument` each |
| `TheExactPositionHoldsAcrossTheTopOfTheSequenceSpace` | a peer whose FIN takes the number 0xFFFFFFFF, so RCV.NXT is 0; a RST at 0xFFFFFFFF, then one at 0 | the first does nothing; the second ends the wait |
| `AThousandRestartsKeepOneTimerAndOnePlaceInTheList` | a released wait; the peer's FIN again a thousand times, 10 ms apart | `wheel_.pending() == 1`, `released_in_time_wait() == 1` throughout; free 60 s after the last |
| `TheEndOfAWaitLeavesNothingBehind` | a released wait ended by expiry, by a RST and by a take, one case each | `wheel_.pending()` and `released_in_time_wait()` fall by one; `pending_events() == 0`; nothing at the next flush |
| `TheNextConnectionOnAFreedSlotStartsClean` | a wait expires; a new peer opens in the slot, closes second | the new connection ends `Closed` with `time_waits` unchanged and `wheel_.pending() == 0` |
| `AnAnswerInTheWaitTheDeviceRefusesGoesAtTheFlushOnce` (`TcpRefusingFixture`) | in `TimeWait`: `refuse()`, the FIN again, `allow()`, two flushes | one ACK at the first flush, none at the second |

In `test_tcp_timestamps.cpp`, a unit test of `rejects_in_time_wait`: an older stamp is rejected; a RST with an older stamp is rejected when TS.Recent is 59 s old and not when it is 60 s old; without the option nothing is rejected.

In `test_streams.cpp`: `ClosedStartedWhileClosedIsPendingInTheWaitCompletes`, the peer's FIN completes a close this side began, the event is not drained, and `closed()` started then completes with success.

Derived again in `test_tcp_close.cpp`, each by the spec's sentence "A connection enters it when the close that this side began is complete": `LocalFirst` and `Simultaneous` read `TimeWait` where they read `Closed`, and `table_size()` after `release()` is 1 until 60 s have passed; `AJoinThatReachesTheFinInFinWait2SendsOneAckAndCloses`; `FinalAckSurvivesRefusalAndClosedWaitsForIt` and `DuplicateFinAfterRefusedAckFinishesTheClose`, where `Closed` is still raised only once the ACK has left and the state then reads `TimeWait`. Task 2's `AReleasedConnectionResendsItsFinAndCompletes` gains `released_in_time_wait() == 1` and the free slot at 60 s.

Scripts: `local-close-then-remote-fin.pkt` loses its sentence "There is no TIME_WAIT in this phase" and gains, one second after the close completes, the peer's FIN again and `> .` again; its quiet five seconds stay. `time-wait-ends-on-a-reset.pkt`: the same close; a `R.` one above RCV.NXT, nothing out; a `R.` at RCV.NXT, nothing out; then the peer's FIN again at `+0.1`, answered with `R`, since the flow is gone.

- [ ] **Step 2: Run them to see them fail**

Run: `ctest --preset debug -R 'Tcp|Scenario|Streams'`
Expected: FAIL to compile on `State::TimeWait`, then `TheCloserEntersTimeWait` reads `Closed`.

- [ ] **Step 3: Implement** the interfaces above: the state and the setting, the entry in `finish`, the list and the take, `end_wait`, then `receive_time_wait`, then the runtime's and the fixtures' lines. All five counters are added here; `time_wait_reopened` stays at zero until Task 5.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS. Every other test that fails on a slot or a flow still held after a close this side began is derived again by stepping the clock past `time_wait`; the new two-stack cases and the tap suite are Task 8's. Then `python3 scripts/check-design-traces.py --build build/debug`, with the close trace's captured values corrected as in Task 2.

- [ ] **Step 5: Commit**

```bash
git add common/tcp common/runtime fixtures/scenario benchmarks tests
git commit -m "feat(tcp): TIME_WAIT for the side that closes first"
```

---

## Task 5: A SYN in TIME_WAIT

Spec: "TIME_WAIT", step 2 and "The end of the wait". Read `tcp_timewait_state_process`'s SYN test (`net_ipv4_tcp_minisocks.c:253-262`), its caller (`net_ipv4_tcp_ipv4.c:2313-2348`) and RFC 6191 section 2 first.

**Files:**
- Modify: `common/tcp/stack/detail/isn_generator.hpp`, `common/tcp/stack/detail/lifecycle.hpp`, `common/tcp/stack/detail/receiver.hpp`
- Test: `tests/unit_tests/common/tcp/test_tcp_time_wait.cpp`, `test_tcp_isn.cpp`; `tests/scenarios/tcp/close/time-wait-syn-opens-anew.pkt` if the runner can say it

**Interfaces:**
- Consumes: `receive_time_wait`, `end_wait`, `WaitEnd::Reopened` and the counter `time_wait_reopened` from Task 4.
- Produces:

```cpp
// IsnGenerator
/// The initial sequence number of a connection that takes a four-tuple from one in TimeWait: above everything the
/// old one sent, Linux's `tw_snd_nxt + 65535 + 2`, and one when that is zero.
[[nodiscard]] static constexpr wire::TcpSequence after(wire::TcpSequence snd_nxt) noexcept;
/// As before; a given `isn` replaces the flow's computed number, and a forced one still wins, once.
[[nodiscard]] Numbers numbers(Endpoint local, Endpoint remote, core::TimePoint now,
                              std::optional<wire::TcpSequence> isn = std::nullopt) noexcept;

// Lifecycle
[[nodiscard]] ControlBlock* accept_slot(Endpoint local, Endpoint remote, std::uint32_t base_hash,
                                        std::optional<Sequence> isn = std::nullopt) noexcept;

// Receiver, private
void passive_open(Datagram& datagram, const Segment& segment, std::optional<Sequence> isn = std::nullopt) noexcept;
```

  `receive_time_wait` gains step 2 of "Read This First". The number and the listener are read before `end_wait`, since `end_wait` may clear the block; `end_wait(block, WaitEnd::Reopened)` counts `time_wait_reopened`; then `passive_open(datagram, segment, isn)`, whatever it then decides. The timestamp offset is the flow's as always, so nothing is done for it. A comment names RFC 6191, RFC 1122 4.2.2.13 and Linux's RED-PEN note that the wait is not restored when the SYN proves old.

- [ ] **Step 1: Write the failing tests**

| Test | Does | Expects |
|---|---|---|
| `ASynWithANewerTimestampOpensAnew` | a peer with timestamps; a released wait; a SYN from the same port, sequence number below RCV.NXT, stamp one above TS.Recent | a SYN-ACK whose sequence number is the old SND.NXT + 65537 and which acknowledges the SYN; `time_wait_reopened == 1`; `released_in_time_wait() == 0`; after the peer's ACK, `Accepted` |
| `ASynAboveRcvNxtOpensAnewWithoutTimestamps` | a peer without timestamps; a SYN one above RCV.NXT | the same |
| `TheNewConnectionsTimestampsGoOnFromTheOld` | as the first row | the SYN-ACK's TSval is not below the last TSval the old connection sent |
| `ASynThatIsNotNewerDrawsTheAck` | a SYN with the old stamp and a sequence number at RCV.NXT; one with a newer stamp and the ACK bit | an ACK through the limiter each, 500 ms apart; `TimeWait`; the wait not restarted by the first |
| `WithoutTimestampsOnlyTheSequenceNumberCounts` | a peer without timestamps; a SYN at RCV.NXT carrying a timestamp option | the ACK; `TimeWait` |
| `ASynWithNoListenerDrawsTheAck` | `unlisten(port)` during the wait; a SYN that would qualify | the ACK; `TimeWait` |
| `AnOwnedWaitBecomesClosedAndKeepsItsBytes` | an owned wait with four bytes unread; a qualifying SYN | the old connection reads `Closed` with no second event and `unread().size() == 4`; the new one has another `index()`; `release()` of the old leaves the new open |
| `ARefusedOpenEndsTheWaitAllTheSame` | `connections = 1`; an owned wait; a qualifying SYN | `dropped_table_full == 1`; the old connection `Closed` |
| `TheNewNumberWrapsPastZeroToOne` (`test_tcp_isn.cpp`) | `IsnGenerator::after(TcpSequence{0xFFFEFFFFU})`, and of 1000 | `TcpSequence{1U}`; `TcpSequence{66537U}` |
| `AGivenNumberReplacesTheFlowsAndAForcedOneWins` (`test_tcp_isn.cpp`) | `numbers` with `isn`; again after `force` | the given number; then the forced one; the offset the flow's in both |

`ASynDrawsTheAckUntilItMayOpen` of Task 4 is renamed `ASynThatIsNotNewerDrawsTheAck` and kept as the row above.

The script: try `time-wait-syn-opens-anew.pkt`. A second connection's lines are relative to its own initial sequence number, which here is 65537 above the first's SND.NXT. If the runner's relative numbering cannot state that, write no script, and say so in the task's commit message and in `docs/architecture/scenario.md` in Task 9.

- [ ] **Step 2: Run them to see them fail**

Run: `ctest --preset debug -R Tcp`
Expected: FAIL: `ASynWithANewerTimestampOpensAnew` sees an ACK where it expects a SYN-ACK.

- [ ] **Step 3: Implement** the interfaces above.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add common/tcp tests
git commit -m "feat(tcp): a newer SYN opens a new connection in TIME_WAIT"
```

---

## Task 6: Keepalive

Spec: "Keepalive", "The tick path". Read `tcp_keepalive_timer` (`net_ipv4_tcp_timer.c:780-867`), `keepalive_time_elapsed` (`include_net_tcp.h:1931-1938`) and the two stamps' writes (`net_ipv4_tcp_input.c:1080`, `4421-4422`) first.

**Files:**
- Create: `common/tcp/connection/detail/keepalive.hpp`, `tests/unit_tests/common/tcp/test_tcp_keepalive.cpp` (added to the CMake list), `tests/scenarios/tcp/keepalive/probe-after-the-idle-time.pkt`, `an-answer-starts-the-count-again.pkt`, `unanswered-probes-end-it.pkt`
- Modify: `common/tcp/connection/detail/control_block.hpp`, `common/tcp/stack/detail/lifecycle.hpp`, `common/tcp/stack/detail/receiver.hpp`, `common/tcp/stack/detail/transmitter.hpp`, `common/tcp/config/tcp_config.hpp`, `common/tcp/config/tcp_counters.hpp`, `common/tcp/CMakeLists.txt` and `common/tcp/export/aloe/tcp` where headers are listed, `fixtures/scenario/script/script.hpp`, `fixtures/scenario/script/parse_script.cpp`, `fixtures/scenario/run/harness.cpp`
- Test: also `tests/unit_tests/fixtures/scenario/test_parse_script.cpp`

**Interfaces:**
- Consumes: `life_timer`, `LifeTimerKind::Keepalive`, `on_life_timer`, `disarm_life` from Task 3; `hand_over` from Task 2.
- Produces:

```cpp
// keepalive.hpp, namespace aloe::tcp::detail
/// Keepalive's state for one connection (RFC 1122 4.2.3.6; Linux's tcp_keepalive_timer): when a segment was last
/// heard, when a probe last left, and how many went unanswered.
class Keepalive {
public:
    /// How long a probe the device refused waits before it is tried again: Linux's TCP_RESOURCE_PROBE_INTERVAL.
    static constexpr core::Duration refused_retry = std::chrono::milliseconds{500};

    enum class Step : std::uint8_t { Wait, Probe, GiveUp };
    struct Expiry {
        Step step = Step::Wait;
        core::Duration after{};  ///< What to arm the timer for; unused for GiveUp.
    };

    /// Established: the handshake's last segment is the first one heard, and no probe is out.
    void start(core::TimePoint now) noexcept;
    /// A segment passed the ACK's checks. The one store keepalive adds to the receive path.
    void heard(core::TimePoint now) noexcept;
    /// The timer ran out; `queued` says the retransmission queue holds anything, sent or waiting.
    [[nodiscard]] Expiry expire(core::TimePoint now, bool queued, core::Duration idle, core::Duration interval,
                                std::uint8_t limit, core::Duration user_timeout) noexcept;
    /// The probe `expire` asked for left.
    void probed(core::TimePoint now) noexcept;
    /// Probes unanswered, as of the last expiry.
    [[nodiscard]] std::uint8_t out() const noexcept;
};

// ControlBlock: directly after `timestamps`, which the same step of the receive path writes
Keepalive keepalive{};

// TcpConfig
core::Duration keepalive_idle     = core::Duration::zero();    ///< Silence before the first probe; zero is off.
core::Duration keepalive_interval = std::chrono::seconds{75};  ///< Between probes.
std::uint8_t keepalive_probes     = 9;                         ///< Unanswered probes before the connection ends.

// Transmitter
/// A keepalive probe: the zero-window probe's segment, an empty ACK at SND.UNA - 1, counted in
/// `keepalive_probes_sent` and not in `zero_window_probes`.
[[nodiscard]] bool send_keepalive(ControlBlock& block) noexcept;
```

  The rest:
  - `Receiver::receive_synchronized` calls `block.keepalive.heard(context_.now)` once `accept_ack` passed, beside `block.timestamps.update`. The store is unconditional; if Task 9's rerun shows it, the fallback is a `bool keepalive` in `StackContext`, beside `delay_acks`, that guards it.
  - `Lifecycle::establish` calls `block.keepalive.start(context_.now)` and, with `keepalive_idle` positive, arms `life_timer` as `Keepalive` for `keepalive_idle`.
  - `on_life_timer` for `Keepalive` calls `expire(context_.now, !block.queue.empty(), ...)`: `Wait` arms for `after`; `Probe` calls `send_keepalive` and then `probed` and arms for `after`, or on a refusal arms for `Keepalive::refused_retry`; `GiveUp` sends `transmitter_.send_reset(block)`, counts `connections_timed_out` and `connections_keepalive_timed_out`, calls `set_closed` and raises `TimedOut`.
  - `hand_over`, the entry into `TimeWait` and `set_closed` end it, as Tasks 2 to 4 already cancel or replace the timer.
  - Validation by "Global Constraints". `ScriptTcpOptions::keepalive_idle`, `keepalive_interval`, `keepalive_probes` and their three option lines.

- [ ] **Step 1: Write the failing tests**

Unit tests of `Keepalive` alone, with `idle = 10 s`, `interval = 1 s`, `limit = 3` and `start` at t0:

| Test | Does | Expects |
|---|---|---|
| `SomethingQueuedWaitsAFullIdlePeriod` | `expire(t0 + 10 s, true, ...)` | `Wait`, 10 s |
| `LessThanIdleWaitsTheRemainder` | `heard(t0 + 4 s)`; `expire(t0 + 10 s, false, ...)` | `Wait`, 4 s |
| `IdleProbes` | `expire(t0 + 10 s, false, ...)` | `Probe`, 1 s; `out() == 0` until `probed` |
| `ThreeUnansweredGiveUpAtTheFourthExpiry` | three rounds of `expire` and `probed`, a second apart; a fourth `expire` | `Probe` three times; then `GiveUp` |
| `AnAnswerAtTheProbesOwnStampClearsTheCount` | `expire`, `probed(t)`, `heard(t)`; `expire(t + 10 s, false, ...)` | `Probe`; `out() == 0` before `probed` |
| `TheUserTimeoutReplacesTheCount` | `user_timeout = 12 s`: probes at 10 s and 11 s; `expire` at 12 s; and with `limit = 1`, `user_timeout = 30 s`, `expire` at 11 s | `GiveUp` at 12 s; `Probe` at 11 s in the second case |

Brick tests, with `configure_tcp({.keepalive_idle = 2 s, .keepalive_interval = 1 s, .keepalive_probes = 3})` unless a row says otherwise, time moved in steps of at most 500 ms:

| Test | Does | Expects |
|---|---|---|
| `OffNothingIsProbed` | the default configuration; one day in steps of an hour | nothing sent; `wheel_.pending() == 0` |
| `TheFirstProbeGoesAfterTheIdleTime` | silence | nothing before 2 s; at 2 s one frame: flags exactly ACK, empty, sequence SND.UNA - 1; `keepalive_probes_sent == 1`, `zero_window_probes == 0` |
| `ProbesFollowAtTheInterval` | silence | probes at 2, 3 and 4 s |
| `UnansweredProbesEndTheConnection` | silence | at 5 s a RST with ACK at SND.NXT, `TimedOut`, `connections_timed_out == 1`, `connections_keepalive_timed_out == 1`; `Closed` |
| `AnAnswerStartsTheIdleTimeAgain` | the peer acknowledges the first probe at 2.2 s | the next expiry, at 3 s, sends nothing; the next probe goes at 4.2 s, then at 5.2 and 6.2 s, and the end comes at 7.2 s |
| `ASegmentHeardPutsTheProbeOff` | the peer's data at 1.5 s | the first probe at 3.5 s |
| `NothingIsProbedWhileSomethingIsQueued` | a segment committed and never acknowledged, `data_retries` high | no keepalive probe; the RTO's resends only |
| `ItProbesInCloseWaitAndAnOwnedFinWait2` | the peer's FIN, no `close()`; and `close()` with the peer's ACK and no release | a probe at the idle time in both; the second ends with `TimedOut` when unanswered |
| `ItDoesNotProbeAReleasedConnectionOrAWait` | `close()`, the peer's ACK, `release()`; and a `TimeWait` | `keepalive_probes_sent == 0` in both |
| `WithAUserTimeoutLinuxsRuleEndsIt` | `user_timeout = 2500 ms` | probes at 2 s; the end at 3 s, `connections_keepalive_timed_out == 1` |
| `TheProbeSitsOneBelowAnUnaOfZero` | `force_next_isn(TcpSequence{0xFFFFFFFFU})` | the probe's sequence number is 0xFFFFFFFF |
| `SegmentsEveryTickForAnHourProbeNothing` | `keepalive_idle = 10 s`; the peer's pure ACK every second for an hour | `keepalive_probes_sent == 0`; `wheel_.pending() == 1` at every step |
| `ARefusedProbeIsNotCountedAndIsTriedAgain` (`TcpRefusingFixture`) | `refuse()` at the idle time; `allow()` 400 ms later | no probe at 2 s; one at 2.5 s; `keepalive_probes_sent == 1` |
| `TheNextConnectionOnAFreedSlotStartsClean` | a connection ended by keepalive, released; a new peer opens in the slot | its first probe is 2 s after its own handshake; three more are needed |
| `TheConfigurationRefusesBadKeepaliveSettings` | `keepalive_idle` negative, and half the wheel's resolution; `keepalive_interval` zero; `keepalive_probes` zero | `std::invalid_argument` each; `keepalive_idle` zero with any interval passes |

Scripts in the new area `keepalive/`, each with `--tcp_keepalive_idle_ms=1000 --tcp_keepalive_interval_ms=500 --tcp_keepalive_probes=2` and a header that derives its stamps from those three numbers; the probe's line is the zero-window probe's of `window/zero-window-is-probed.pkt`, one below SND.UNA:

- `probe-after-the-idle-time.pkt`: the handshake; at `+1.0` the probe; the peer's ACK; the next probe one second after that ACK.
- `an-answer-starts-the-count-again.pkt`: probes at `+1.0` and `+1.5`; the peer answers the second; two more probes go before anything ends.
- `unanswered-probes-end-it.pkt`: probes at `+1.0` and `+1.5`; at `+2.0` `> R.`, and a `read` that fails as timed out.

- [ ] **Step 2: Run them to see them fail**

Run: `ctest --preset debug -R 'Tcp|Scenario'`
Expected: FAIL to compile on `keepalive.hpp`, then `TheFirstProbeGoesAfterTheIdleTime` sees nothing at 2 s.

- [ ] **Step 3: Implement** `Keepalive` and its unit tests first, then the settings, the stamp, the timer's use and the probe.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add common/tcp fixtures/scenario tests
git commit -m "feat(tcp): keepalive, per stack and off by default"
```

---

## Task 7: The runtime and the stream's comments

Spec: "The runtime"; "Configuration, counters and what the application sees", last bullet.

**Files:**
- Modify: `common/runtime/stream/stream_handle.hpp`, `common/runtime/stream/streams.hpp` and any other runtime file that Step 3's search finds, `common/stream/stream/stream_events.hpp`, `common/tcp/connection/tcp_connection.hpp`
- Test: `tests/unit_tests/common/runtime/test_streams.cpp`, `test_tcp_runtime.cpp`

**Interfaces:**
- Consumes: `release()` of Task 2, `TimeWait` and `ClosedPolicy::begin` of Task 4, `slots_in_use()` of Task 1.
- Produces: no new name. The comments say what the code now means: on `Stream`'s destructor and `Streams::release`, that a stream closed first is left to the stack; on `stream::Event`, `Closed` "Both directions are done, or `abort()` was called", `Reset` "The peer sent RST, or an open was refused", `TimedOut` "A retransmission, a probe or keepalive ran out of tries, or the user timeout passed"; on `Connection::release`, the table of "Read This First" in two lines.

- [ ] **Step 1: Write the failing tests**

| Test | Does | Expects |
|---|---|---|
| `AHandleDestroyedAfterCloseLeavesTheSlotWaiting` | a task awaits `close()`, which the peer completes, and returns | no RST; `slots_in_use() == 1`; 60 s later `slots_in_use() == 0` |
| `ATaskThatReturnsAfterTheBricksCloseLeavesAReleasedConnection` | a task calls `connection().close()` and returns; the peer then acknowledges and sends its FIN | no RST; one ACK for the FIN; `connections_released == 1`; the slot free 60 s later |
| `ATaskThatReturnsWithoutClosingStillResets` | a task returns with the stream open | one RST, the slot free at once |
| `TheRuntimesSlotIsCleanForTheNextConnectionOnTheIndex` | after the first row's 60 s, a new peer opens and a task accepts it | the task's `readable(1)` completes with the new peer's byte and nothing of the old connection |

- [ ] **Step 2: Run them to see them fail**

Run: `ctest --preset debug -R 'Streams|Runtime'`
Expected: the first two may already pass after Tasks 2 and 4; a test that passes before any change here is kept as the pin of that behaviour, and the step's failure is whichever of the four does not.

- [ ] **Step 3: Check every test of the state in the runtime, the fixtures and the examples**

Run: `grep -rn "State::Closed\|State::" common/runtime fixtures examples benchmarks`
For each hit, decide by the spec's sentence "Code that tests `state() == State::Closed` to learn that a close completed reads the event instead, or accepts both", and change the ones that mean a completed close. Then write the comments.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, both check scripts, then `asan` and `tsan`.
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add common/runtime common/stream common/tcp tests
git commit -m "feat(runtime): a stream closed and dropped is left to the stack"
```

---

## Task 8: Two stacks, and the tap suite

Spec: "Testing", the two-stack and tap paragraphs.

**Files:**
- Modify: `tests/unit_tests/common/tcp/test_tcp_two_stacks.cpp`, `tests/integration_tests/tcp/test_tcp_ring.cpp` if Step 4 finds it failing, `tests/manual_tests/tcp/test_tcp_tap.cpp`

**Interfaces:**
- Consumes: everything of Tasks 1 to 6. Produces nothing.

- [ ] **Step 1: Write the failing tests**

| Test | Does | Expects |
|---|---|---|
| `TheFirstCloserWaitsAndBothSidesSeeAClose` (`TcpTwoStacks`) | the echo of `EchoAcrossMssAndClose`, the client closing first | the client `TimeWait`, the server `Closed`; both raised `Closed`; `resets_sent == 0` on both; after 60 s the client reads `Closed` |
| `ALostLastAckIsRepairedByTheWait` (`TcpTwoStacks`) | the same close with the client's ACK of the server's FIN dropped once by scripted impairment | the server's FIN comes again and is acknowledged; the server ends `Closed` with `connections_closed == 1` and `connections_reset == 0`; the client's `dropped_time_wait == 1` |
| `BothSidesReleasedAtOnceStillCloseCleanly` (`TcpTwoStacks`) | each side calls `close()` then `release()` before any step | no RST on either side; `connections_closed == 1` on both; both tables empty 60 s later |

- [ ] **Step 2: Run them to see them fail or pass**

Run: `ctest --preset debug -R Tcp`
Expected: `ALostLastAckIsRepairedByTheWait` is the case TIME_WAIT exists for; if it passes at once, check that it fails with `time_wait` handling removed locally (a RST reaches the server), then restore.

- [ ] **Step 3: The tap suite**

In `test_tcp_tap.cpp`: the three places that read a clean close as `state() == State::Closed` (`:551`, `:1153`, `:1606`) accept `TimeWait` as well; the suite's header comment says so. Add `KeepaliveIsAnsweredByTheKernel`: `keepalive_idle = 1 s`, `keepalive_interval = 1 s`, a kernel peer that sends nothing for five seconds; expect `keepalive_probes_sent >= 3`, the connection `Established`, `connections_keepalive_timed_out == 0`. It builds here and cannot be run here; it is owed to a machine with root.

- [ ] **Step 4: Run everything**

Run: `ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS; the manual binary builds.

- [ ] **Step 5: Commit**

```bash
git add tests
git commit -m "test(tcp): a close between two stacks through TIME_WAIT, and the tap suite's reading of a clean close"
```

---

## Task 9: Documentation, the benchmark, the gates

Spec: "Documentation", "The tick path", "Delivery", "Where this departs", "Consequences for later steps".

**Files:**
- Modify: `docs/architecture/{tcp,stream,runtime,scenario}.md`, `docs/design/traces/close.js`, `docs/roadmap.md`, `README.md`, `docs/benchmarks/tick-to-trade.md` and a result file under `docs/benchmarks/results/`, `AGENTS.md`

- [ ] **Step 1: The public pages**

- `tcp.md`: `State` with `TimeWait` and what `release()` does, in the key types; `TcpConfig`'s six settings and `TcpCounters`' thirteen counters, in the tables and the prose, with `dropped_closed` gone; the design notes "Ownership is logical state" and "The terminal ACK goes before `Closed`" as they now hold; a note for the released connection with its five ends and its bounds, and one for TIME_WAIT with the order of "Read This First"; keepalive; the counters' sentence about "an event of step 6" replaced by one that says the counters are the signal; "What is still left out" without TIME_WAIT; and in "Where the brick departs from the RFCs and from Linux" every line of the spec's "Where this departs", in the page's three groups.
- `stream.md`: `close`, `abort` and `release` as they now read; the events' causes. `runtime.md`: what a handle's destructor leaves behind, and that `closed()` completes on entering the wait.
- `scenario.md`: `close(fd)`; the limit on descriptor numbers and the one on unread data removed; the six option lines; a row per new script; and, if Task 5 wrote no script, why.
- `docs/design/traces/close.js`: capture `tests/scenarios/tcp/close/local-close-then-remote-fin.pkt` again and bring the trace through `TimeWait` to the FIN that comes again, by `docs/design/README.md`; add any cited function that is new.
- `roadmap.md`: step 6 says the life cycle has landed, that no event comes, and what remains; step 3's sentence about the counters loses "until step 6 adds an event for it". `README.md`: the status lines.
- `AGENTS.md`: the layout row's description of `tcp`, three wheel timers and the keepalive part among them; the traps this build taught, among them: a test that closes first and counts slots steps past `time_wait`; `slots_in_use()` against `table_size()`; a released connection is read through `connection(index)`.

No tracked file links into `docs/superpowers/`.

- [ ] **Step 2: The design page's check**

Run: `python3 scripts/check-design-traces.py --build build/debug`
Expected: PASS.

- [ ] **Step 3: The benchmark**

Build `release` with `-DDO_BENCHMARKS=ON` for the branch and for `main` at the branch point, as the benchmark page's "Tracking regressions" says. Run the 64-byte tick at level 0, cross-core, three runs per side, alternating, base first, on hugepages. Record the medians and the result files on the page, whether or not anything moved. If p50 or p99 moved beyond 20 ns, try the three fallbacks named in Tasks 2 and 6 one at a time and record what each gave. The machine had no hugepages reserved on 2026-12-02 and `sudo` needs a password: if that still holds, write the rerun down as owed on the page and in the roadmap, as the earlier steps did, and go on.

- [ ] **Step 4: The gates**

```bash
cmake --preset debug -DDO_BENCHMARKS=ON && cmake --build --preset debug && ctest --preset debug
cmake --preset gcc-debug && cmake --build --preset gcc-debug --clean-first && ctest --preset gcc-debug
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan
./scripts/check-format.sh && ./scripts/check-includes.sh
```

Expected: every preset passes. `Aloe.Tests.Integration.Benchmarks.Levels` is known to fail about once in fifteen runs on a loaded machine with `pure_acks_seen` 1 (the trap in `AGENTS.md`); run it again before suspecting the change. Owed to a machine with root and recorded as owed: the tap suite, `sudo ./build/debug/tests/manual_tests/tcp/Aloe.Tests.Manual.Tcp.Tap`.

- [ ] **Step 5: Commit, and stop before anything leaves the machine**

```bash
git add docs README.md AGENTS.md
git commit -m "docs: the life cycle, TIME_WAIT, keepalive and their departures"
git add -f docs/superpowers/specs/2026-12-02-life-cycle-design.md docs/superpowers/plans/2026-12-02-life-cycle.md
git commit -m "docs(tcp): add the life cycle spec and plan"
```

The pull request is titled `[TCP][STREAM][RUNTIME][FIXTURES] Life cycle: TIME_WAIT, release during a close, the FIN-WAIT-2 timer and keepalive`; it is the second of four under #21, and a comment on #21 says what landed of step 6 and what is owed. The push, the pull request and the comment wait for the author's go-ahead.

---

## Self-Review Notes

- **Spec coverage.** "`Closed` leaves the flow table": Task 1. "Ownership: what `release()` means", "A released connection" ends 1, 2, 4 and 5, "How long a released connection can last": Task 2; end 3: Task 3. "TIME_WAIT": Task 4, its step 2 Task 5. "Keepalive": Task 6. "The runtime": Tasks 4 and 7. "Fixtures and the scenario runner": `close(fd)` and the capture in Task 2, an option line with each setting, the state's name in Task 4. "Testing": the brick tests in the task that owns each rule, two stacks and the tap suite in Task 8. "Where this departs": comments in each task, the page in Task 9. "The tick path": the three additions named in "Global Constraints", measured in Task 9. "Documentation", "Delivery": Task 9.
- **Left out on purpose.** No event for the fast path, no table of its own for TIME_WAIT, no reuse of a waiting four-tuple by `connect`, no FIN-WAIT-2 timer for an owned connection, no per-connection keepalive switch, no cap on restarts of a wait (spec, "Non-goals" and "Decisions").
- **Beyond the spec's letter, each small.** `Timestamps::rejects_in_time_wait`, because the brick's `rejects` exempts every RST and the spec's test "a RST that fails it does nothing" needs Linux's rule; `Stack::slots_in_use`, `in_use`, `released_in_time_wait` and `Connection::owned`, so that tests and the capture can see what a released connection does; 500 ms for a refused probe.
- **Names.** `taken`, `hand_over`, `end_unowned`, `released_data`, `data_retry_cap`, `life_timer`, `life_kind`, `LifeTimerKind`, `on_life_timer`, `disarm_life`, `WaitEnd`, `restart_wait`, `end_wait`, `wait_link`, `receive_time_wait`, `rejects_in_time_wait`, `IsnGenerator::after`, `Keepalive::{start, heard, expire, probed, out}`, `send_keepalive` and the thirteen counters are used with one spelling throughout.
