# Neighbours as a compile-time choice: a static brick and a learning brick, with nothing of each other

Status: design, from the author's review of pull request #45 (`tcp/hardening`) on 2026-11-29, approved by the
author the same day as written, this design's calls and the delivery in #45 included. Checked against the branch
at 28e12db. It replaces the structure of the section "Neighbours: a
static table, and learning that is off by default" of `2026-11-28-hardening-design.md` and keeps that section's
rules about what a frame may teach. Private, like every file under `docs/superpowers/`.

## Amended on 2026-11-29, after the branch review

The branch (4876682 to 8f5418c) differs from the text below in these places; this section wins where they disagree.

- **"Two objects built with different defaults name different types and fail at link time"** (Approaches, the
  third) is true of functions and templates over the brick only. A consumer's own class that holds an
  `Ipv4<Device>` member, compiled under the other setting, is a silent layout mismatch. The net page says the
  narrower thing.
- **The option reaches Aloe's own targets only.** `add_compile_definitions` is directory-scoped, so a translation
  unit outside Aloe's tree sees no `ALOE_USE_STATIC_ARP` and gets the learning brick by default, the opposite of
  the documented default. `USE_TSC_CLOCK` has the same exposure, and the repository has no install or export. Not
  changed; for the author: an INTERFACE definition on the `Net` target, or a macro whose absence means static.
- **The test fixtures.** `TcpHarness` and `TcpFixture` became templates over the policy; `TcpHeldFixture` and
  `TcpRefusingFixture` stay classes over the learning brick, since no static suite uses them.
- **The verification's search for `static_arp`** uses a pattern that does not match the file name
  `ipv4_static_arp.hpp`, which this design's plan chose.
- **The tick path is not verified.** The machine had no hugepages reserved and no passwordless `sudo`, so the
  `tick_to_trade` rerun is owed.
- **The whole-branch review and its fix wave ran before the four-preset gates**, so the gates certify the final
  head: `debug`, `asan`, `tsan` and `gcc-debug` from a clean build, each with the 776 script runs.

## Amended on 2026-11-30

From the review of pull request #45, in the round of fixes committed after this design's branch.

- **`runtime::TcpStack` over a static brick takes its table.** The constructor without the policy's configuration
  exists only over a learning brick, so a static stack built from four arguments does not compile, where the text
  below gives it an empty table that `tcp::Stack` then refuses at run time. An empty table that is named is still
  refused at construction.
- **What a frame may teach a learned table changed**: a request for our address from another host on the subnet
  creates a provisional entry. `2026-11-28-hardening-design.md` carries it in its own section of this date.

## Why

The hardening gave the IP brick two ways of knowing a neighbour and put both in the same objects. `ArpCache` holds
the static array beside the learned table and tests `learning` in `lookup`, `kept_out` and `capacity`. The mix
shows in its results (`Lookup::permanent`, `Taught::Static`, `Taught::Conflict`, `Taught::Off`), in
`net::detail::Arp` (`from_static_neighbour`, `may_reach`), and in `Ipv4Config`, which carries seven ARP fields of
which a static brick needs one. A deployment may even run both at once, a static router beside learned peers.

The author's review, in the author's words: "we have overdone arp problem", and "Arp classes now store both
runtime and static time making spaghetti where we obviously can deliver separate approaches" at compile time.
The author wants a static build in which the learning code "compiles to dust and is replaced by static lookup
eliminating EVERY branch check", and sees a table read from a file at compile time through `#embed` as a later
step.

The reason is structure, not a measured cost. With a static hop the order path already makes no lookup, since each
connection builds its link header once. What a static brick still pays today is small and listed under "What a
static stack no longer compiles".

## Goals, non-goals, anti-goals

- **Goals.**
  - Two implementations of "who are my neighbours", each a class of its own with only its own state: a frozen
    table, or the learned table of the hardening.
  - The choice is made at compile time, per brick type. A brick of one mode contains no state, no member, no
    configuration field and no test that belongs to the other.
  - `tcp` and `runtime` follow the choice at compile time: over a static brick they compile no ARP poll, no
    template staleness and no forwarding of resolutions.
  - One CMake option picks which mode `net::Ipv4<Device>` means when the mode is not named, so code written over
    the common surface switches by reconfiguring, with no edit.
  - Both modes are built and tested in every preset.
- **Non-goals.**
  - A table known at compile time, from a `constexpr` array or `#embed`. This design leaves room for it as a
    third policy and does not build it. `wire::Ipv4Address::parse` and `wire::MacAddress::parse` are already
    `constexpr`, so nothing here blocks it.
  - Any change to the rules of the learned table (what a frame may change, no eviction, a slot given up after one
    request interval, the expiry) or to what the static brick does with an ARP frame. They stay as the hardening
    design states them.
  - Splitting `TcpConfig`, `TcpCounters`, `Ipv4Counters`, `net::SendError` or the stream's events by mode (see
    "What stays shared").
  - A generation per next hop, which the hardening design also left out.
- **Anti-goals.**
  - A build-wide switch that removes one mode from the build. Each preset would then be built twice, or one mode
    would go unverified.
  - A mode tested with `if constexpr` throughout `net`. That is the same mix, moved to compile time.
  - A brick that holds both tables. The mixed deployment, a static router with learned peers, goes, and the author
    accepted that.
  - Members that exist in a mode where they can do nothing: a `learn` that stores nothing, a `resolved()` that is
    always empty, a configuration field that is never read.
  - A change to the tick path that shows above run-to-run noise.

## Constraints

- The rules in `AGENTS.md` hold. Those that bear on this design: public headers define no macros (a header may
  read one the build sets, as `clock.hpp` reads `ALOE_USE_TSC_CLOCK`); one class, one place; a header whose names
  are all in `detail` sits in the `detail/` folder of the folder it belongs to; header basenames are unique across
  modules; `net` links neither `execution` nor `log`; every path after construction is `noexcept` and allocates
  nothing but packets.
- Templates point downward. The neighbour policy is a part of the brick, chosen by whoever builds the brick, as
  `CongestionControl` is a part of `tcp::Stack`. It is not a parameter for the brick's reader.
- GCC rejects a member alias that redeclares the name it reads (`-Werror=changes-meaning`), so the template
  parameter is spelled `NeighboursT`, as `DeviceT` is.
- The layouts of `Ipv4Config`, `Ipv4Prebuilt`, `ControlBlock` and the scenario harness change, so the `gcc-debug`
  run is taken from a clean build.
- Each commit builds and passes; the scenario scripts pass under both congestion policies, both checksum modes
  and, from the commit that adds them, both neighbour modes.

## Approaches

Three ways to make the choice at compile time were considered.

1. **A build-wide flag, `-DSTATIC_ARP`**, the author's first proposal: one binary, one mode, as `USE_TSC_CLOCK`
   picks `core::Clock`. Nothing is spelled at the use site. But the net fixture, the TCP fixture and the scenario
   harness all learn, seventeen test files name the mode themselves, and `tick_to_trade --arp-on-wire` and the
   examples' `--learn-arp` choose at run time. So each of the four presets is built twice or one mode is not
   verified locally, and a consumer whose flag differs from the library's gets a silent layout mismatch.
2. **A value parameter**, `Ipv4<Device, Arp::Static>`. Both modes live in every build, but each part of the brick
   then tests the value, which is the present mix with `if constexpr` for `if`.
3. **A policy type**, `Ipv4<Device, StaticNeighbours>` or `Ipv4<Device, LearnedNeighbours>`, as
   `tcp::Stack<Ip, CongestionControl>` takes `NewReno` or `NoCongestionControl`. The brick holds one neighbour
   part and calls it; the two parts are two classes in two files. A program that names only the static policy has
   no ARP request code in its binary. A CMake option still picks the default, so the flag's convenience stays.
   Two objects built with different defaults name different types and fail at link time.

**The author chose the third**, with the option for the default, on 2026-11-29.

A second choice followed: what happens to code written for one mode when it is compiled for the other.

- **A. Each mode has only its own surface.** The static brick has no `learn`, no `resolved()`, and its
  configuration is the table alone. A program that uses learning's calls stops compiling at those lines.
- **B. One surface for both.** One `Ipv4Config` with every field and every member in both modes, empty where they
  do not apply. Any program compiles either way, at the price of ignored fields and calls that do nothing.

**The author chose A.** It follows that the option switches, without an edit, only code that keeps to the common
surface: `tcp`, `runtime` and a program's loop. The lines that name neighbours differ by mode in any design, since
a static brick must be given a table and a learning one has none.

## The policy and the brick

`net::Ipv4` gains a second parameter:

```cpp
namespace aloe::net {
    struct StaticNeighbours;    // a table from the configuration, frozen
    struct LearnedNeighbours;   // resolved on the wire, kept until they expire

    using Neighbours = StaticNeighbours;   // LearnedNeighbours when the build sets USE_STATIC_ARP=OFF

    template <device::IsDevice DeviceT, IsNeighbours NeighboursT = Neighbours>
    class Ipv4;
}
```

A policy is a small struct that names, for its mode: the configuration type (`Config`), the neighbour part for a
device (today's `net::detail::Arp<Device>`, of which there are now two), the type that tells a built template's age
(`Validity`), and one constant, whether the brick learns. The concept `IsNeighbours` constrains the parameter, as
`IsCongestionControl` does for TCP's.

`Ipv4` exposes the constant as `Ipv4::learns_neighbours`. It is the only name through which `tcp` and `runtime`
see the mode.

**The rule that keeps the two apart.** Inside `net`, the mode is tested nowhere. `Ipv4`, `Output` and `Input`
hold a reference to the neighbour part and call members that both parts have. Where a step exists in one mode
only, the part offers a member that is empty in the other (the start of a burst, which clears the learning part's
reported list, is one). The members of `Ipv4` that belong to learning are constrained on the policy and do not
exist on a static brick; they are not bodies behind `if constexpr`.

What both parts do with an ARP frame before their tables are asked is written once, as functions both call:
parsing, the conflict with our own address, the refusal of a group sender MAC, and the reply to a request for our
address.

### The static brick

`Ipv4<Device, StaticNeighbours>`.

- **State.** The table: the address and MAC pairs of its configuration, built in the constructor and never
  changed. Nothing else: no learned table, no reported list, no generation, no request stamp.
- **Configuration.** `StaticNeighbours::Config` holds the entries and nothing else. The constructor refuses, with
  `std::invalid_argument`, what `Ipv4Config::static_arp` is refused for today: an address that is not another
  unicast host on the subnet, a zero or group MAC, an address listed twice, and a gateway with no entry. An empty
  table is accepted: an echo responder needs no neighbour.
- **Sending.** A next hop in the table resolves with its MAC; one outside it has no route. `next_hop` answers
  nothing for it, and `send` and `prebuild` fail `NoRoute`. `SendError::Unresolved` is never returned.
- **A built template never goes stale.** `StaticNeighbours::Validity` is an empty type, and the question "is this
  template stale" answers a constant no.
- **ARP frames.** As the hardening's learning-off mode: a request for our address is answered to the frame's
  sender MAC; no request is ever sent; no frame teaches anything; a frame whose sender address is in the table
  with another MAC is counted in `dropped_arp_static_conflict`; a reply from a table neighbour at its configured
  MAC is counted as received and as nothing else; a reply from an address outside the table is counted in
  `dropped_arp_unsolicited`.
- **Not there.** `learn`, `resolve`, `resolved()`, `apply_resolution`, `generation()`, and every setting of the
  learned table.

### The learning brick

`Ipv4<Device, LearnedNeighbours>`.

- **State.** The learned table of the hardening, with its three rules and its aging, the reported list and the
  generation. No static array.
- **Configuration.** `LearnedNeighbours::Config`: `capacity`, `reachable`, `expire`, `request_interval` and
  `report_unsolicited_replies`, with today's defaults (256, 60 s, 120 s, 1 s, off) and today's refusals. There is
  no switch for learning: the type is the switch.
- **Everything else as today with learning on**: `learn` seeds and creates, `resolve` pre-resolves, `resolved()`
  reports, `apply_resolution` takes a sibling's report, `send` fails `Unresolved` while a request is out or the
  table is full, and a template's `Validity` carries the stamp it is good until and the generation it was built at.
- **What leaves it.** `ArpCache` loses the static array, `find_static`, `is_static`, `kept_out`,
  `ArpCacheConfig::learning` and `Lookup::permanent`. `Taught` loses `Static`, `Conflict` and `Off`. `Arp` loses
  `from_static_neighbour`. A learning deployment that wants a neighbour known from the start seeds it with
  `learn`, and that entry ages like any other.

### The common surface

Both bricks have, unchanged: `process`, `received`, `allocate`, `send`, `prebuild`, `send_frame`, `next_hop`,
`resolves_neighbours`, `queue`, `address`, `prefix`, `gateway`, `mtu`, `max_l4_size`, `counters`.

`Ipv4Config` keeps `address`, `prefix`, `gateway`, `ttl` and `burst_capacity`, and loses its seven ARP fields. It
no longer holds a `std::vector`. The constructor takes the queue, the `Ipv4Config` and the policy's `Config`; a
brick can be built with no neighbour configuration, which gives an empty table or learning with the defaults.

`Ipv4Prebuilt` keeps the 34 bytes of headers and its `size`. What tells its age becomes a member of the policy's
`Validity` type, so a static brick's template is the headers alone. Whether `Ipv4Prebuilt` becomes a template or
the validity travels beside it is the builder's; the requirement is that a static stack stores no stamp and no
generation per connection.

The brick answers the staleness question itself: a member that takes a template's validity and the stamp, and
says whether to build again. TCP stops comparing the stamp and the generation by hand.

## What a static stack no longer compiles

`tcp::IsIp` requires the constant `learns_neighbours` and the staleness question, and drops `generation()`. Over a
brick whose constant is false:

- **The staleness of a connection's template** (`FrameTemplate::stale`, read in `SegmentWriter::refresh` before
  every send) reduces to "was it built". Today it is three compares per send.
- **The ARP poll** is not compiled: `arm_poll`, `on_arp_poll` and its case in the timer's dispatch, the test after
  a resend at an RTO (`transmitter.hpp:1494`), and the arming on `Unresolved` in `transmit_entry`
  (`transmitter.hpp:173`). The two tests of `TimerKind::ArpPoll` on the ACK path (`ack_processor.hpp:221` and
  `:501`) become a constant.
- **In the runtime**, `TcpStack` registers no ARP sink, sets no reporting switch and runs no forwarding loop
  after `process`; its two forwarding counters do not exist.

How TCP's parts spell this is the builder's, within one rule: `tcp` and `runtime` read the mode through
`learns_neighbours` alone, in as few places as the list above needs, and a predicate that both `Transmitter` and
`AckProcessor` use is written once.

`tcp::Stack` still refuses, at construction, a brick that can resolve no neighbour: a static brick with an empty
table. A learning brick always can. The message names the static table.

`runtime::TcpStack` gains the policy as a third parameter, defaulted to `net::Neighbours`, and its constructor
takes the policy's configuration. On a multi-queue device a learning stack sets `report_unsolicited_replies` and
forwards, as today.

## What stays shared

These are not split by mode. Each is this design's call, listed again under "Decisions".

- **`Ipv4Counters` stays one struct.** A counter a mode never moves reads zero, which is true. The static brick
  never moves `resolutions`, `arp_table_full`, `arp_requests_sent` and `send_unresolved`; the learning brick never
  moves `dropped_arp_static_conflict`. Splitting them would change every test and the benchmark's sanity check for
  no behaviour.
- **`net::SendError::Unresolved`, `stream::Event::Unresolved`, `stream::Error::Unresolved` and
  `TimerKind::ArpPoll` stay in their enums.** A static stack never produces them.
- **`TcpConfig::unresolved_retry` and `unresolved_polls` stay**, checked as today and read only over a learning
  brick. `ControlBlock::unresolved_polls` may stay too.
- **`runtime::ShardContext` keeps its ARP sink and `deliver_arp`.** It is not a template; a static stack leaves
  the sink unset, and an unset sink discards.

## The build option

`cmake/features.cmake` gains `USE_STATIC_ARP`, `ON` by default, beside `USE_TSC_CLOCK`. On, it adds the compile
definition `ALOE_USE_STATIC_ARP` for every target, and the header that declares the policies aliases
`net::Neighbours` from it.

Nothing in the repository depends on which way it is set. Every test, fixture, example and benchmark names its
policy, or is generic over it. So the option moves the alias and nothing else, and a build with it off passes the
same tests. One test checks that the alias follows the option, as `test_clock.cpp` checks the clock's.

No preset is added.

## Who changes

- **`net`.** The policies and the concept in a public header of their own. Two neighbour parts in
  `ipv4/stack/detail/`, replacing `ipv4_arp.hpp`. `ArpCache` as the learned table alone. The static table's
  validation leaves `Ipv4::validated` for the static part. `Output` and `Input` are parameterised by the part.
- **`tcp`.** The concept, `FrameTemplate`, `SegmentWriter::refresh`, and the poll's sites listed above.
- **`runtime`.** `TcpStack`, as above. `ShardContext`, `arp_forward.hpp` and the loop bricks do not change.
- **Test fixtures.** The net fixture and the TCP fixtures are classes today (`NetFixture`, `TcpHarness`,
  `TcpFixture`, `TcpHeldFixture`, `TcpRefusingFixture`). They become templates over the policy, and their present
  names stay as the learning instantiation with its seeds, so the suites written on them do not change. Two
  suites use the static instantiation: `test_net_static.cpp`, and `TcpHandshakeStatic` in
  `test_tcp_handshake.cpp`. `test_tcp_placement.cpp` and `test_tcp_send_queue.cpp` build learning bricks and
  pass the learning configuration.
- **The scenario harness.** `BasicHarness` takes the policy as a second parameter. The static harness names the
  peer in its table; the learning one seeds it, as today. `HarnessConfig::arp_lifetime` is read by the learning
  harness alone.
- **The benchmark.** `stack_ip_config` splits into the common configuration and one neighbour configuration per
  mode. The bricks level and the runtime level are instantiated for both policies, and `--arp-on-wire` picks the
  learning one at run time, with its lifetimes of 24 and 48 hours.
- **The examples.** `--static` and `--learn-arp` stay on the command lines and become exclusive: both together is
  a usage error. Each example's body is a function template over the policy, called for the one the command line
  asks for. `ping_responder`'s pre-resolution of the gateway and its printing of `resolved()` are in the learning
  instantiation alone.

`net::Ipv4<` is spelled in nineteen files outside `net`, and `Ipv4Config` in eighteen; the rest reach the brick
through a fixture's alias.

## Testing

- **The surface, at compile time.** Static assertions in a test: the static brick has no `learn`, `resolve`,
  `resolved`, `apply_resolution` or `generation`; its `Validity` is empty; `learns_neighbours` is false for it and
  true for the learning brick; both policies model `IsNeighbours`, and both bricks model `tcp::IsIp`.
- **The static brick**, on the fabric: the cases of `test_net_static.cpp` that describe it carry over (the first
  send resolves with no request, no request ever leaves, a reply teaches nothing, a request for our address is
  answered, a contradicting frame is counted, the route question knows the table, a bad table and a gateway
  without an entry are refused, a brick with an empty table answers an echo).
- **Cases that go**, because they test the mix: a storm of unresolved destinations that does not evict a static
  neighbour, a static gateway with learning on, `learn` answering `Off`, `Static` and `Conflict`, a forwarded
  resolution that cannot change a static entry (`NetArp.AppliedResolutionCannotChangeAStaticEntry`), and the
  cache tests of the static array and of `learning` off.
- **The learning brick**: the ARP, cache, send, prebuild and receive suites as they are, less the cases above.
- **TCP over the static brick.** Every scenario script runs in both neighbour modes: `ScriptTest` is registered
  per policy, per mode and per checksum mode, and a test's name gains `Static` or `Learned`. No script mentions
  ARP, so none changes. The scripts binary takes 0.9 s in `debug` and 3.4 s under `asan` today, measured on this
  machine, so twice the runs cost seconds. Beside the scripts, brick tests of what only the static stack does: a
  connect to a neighbour outside the table fails `NoRoute` and takes no slot; a SYN from outside the table is
  dropped as `dropped_no_route`; a stack over an empty table is refused; after any amount of time a segment still
  leaves with the first template.
- **The gtest suites of TCP stay on the learning brick**, where the poll, the staleness and `Unresolved` exist to
  be tested.
- **The runtime.** A static stack on a multi-queue fabric device: connections on every shard, and no forward. The
  learning stack's forwarding tests as they are.
- **The benchmark's tests** follow its configuration split; its integration tests run the static stack at both
  levels, as they do today with the venue's static entry.
- **The option.** The alias test above.

## Verification

- `debug`, `gcc-debug` from a clean build, `asan` and `tsan` build and pass; the format and include checks pass.
- `debug` configured once with `-DUSE_STATIC_ARP=OFF` builds and passes.
- No test of the mode is left in `net`: `arp_learning`, `static_arp`, `permanent`, `kept_out` and `Taught::Off`
  appear nowhere. Under `common/`, `learns_neighbours` is read only in `tcp` and `runtime`, at the sites this
  document lists. The gate stops at `common/`: a fixture, a test, the benchmark or an example that is generic
  over the policy may branch as it finds clearest.
- The tick path: `tick_to_trade` is rerun where the hardening's reruns were taken, at both levels, against the
  branch head before this change, and recorded on the benchmark's page. The gate is the hardening's: no
  difference above run-to-run noise at a 64-byte tick. If the machine cannot run it, the run is owed and the pull
  request says so.
- Owed to a machine with root, as before: the tap suites, which name the learning brick.

## Documentation

In the same change as the code:

- `docs/architecture/net.md`: the key types, the usage sample, the configuration tables (one for `Ipv4Config`,
  one per policy) and the design notes for ARP, which today describe one brick with a switch.
- `docs/architecture/tcp.md` and `runtime.md`: what a stack over a static brick does not have.
- `docs/architecture/overview.md`: the policy as a design decision, beside congestion control's.
- `docs/guides/getting-started.md`: the option, and the examples' command lines.
- `docs/benchmarks/tick-to-trade.md`: the rerun.
- `README.md`'s module table and `docs/roadmap.md`, where they describe ARP as a switch.
- `AGENTS.md`: the layout row for `net`, and the traps that name `arp_learning`, `static_arp`, `learn` answering
  `Off`, and `Ipv4Config` holding a vector.
- `2026-11-28-hardening-design.md` gains an "Amended on 2026-11-29" section at its top that points here.

## Delivery

On `tcp/hardening`, in pull request #45, as further commits; the title keeps "static ARP by default", which stays
true, and the description gains a paragraph. The review found the ARP half's structure wanting, and merging it
first would publish pages and an API that the next pull request rewrites. This is this design's proposal; the
author may prefer a pull request of its own stacked on #45.

The order, each a commit or a few, each green before the next. It is cut so that no commit needs a member the
anti-goals name: the static brick never has a `generation()` or an empty `resolved()`, even for one commit.

1. `net` and `tcp`, still one brick: a template's validity becomes a type of its own, the brick answers the
   staleness question and TCP asks it; `generation()` leaves `tcp::IsIp`. No behaviour changes.
2. The surface. `net`: the policies, the split configuration, `learns_neighbours`, the learning members
   constrained on the policy. Nothing else compiles without the rest, so the same commit carries it: every place
   that builds a brick names its policy (the learning brick where it set `arp_learning`, the static one where it
   gave only static entries); `runtime::TcpStack` takes the policy and has its sink, its switch and its forwards
   only over a learning brick; the benchmark's two levels and the examples build both bricks and choose at run
   time, since `test_levels.cpp` runs `arp_on_wire` at both levels. Beneath the surface the one mixed table still
   runs, driven by the policy, for this commit; and one leftover is allowed and removed by the next step: a
   static brick's template still carries the stamp and the generation, unread.
3. `net`: the two parts, `ArpCache` as the learned table alone, the static brick's empty validity. From here no
   test of the mode is left in `net`.
4. `tcp`: `learns_neighbours` in the concept, and the poll compiled only over a learning brick.
5. The scenario harness and the scripts in both modes.
6. The build option and its test.
7. The documentation, the benchmark's rerun, the gates.

Step 2 is wide because a configuration struct that splits changes every place that fills it; the plan cut the
surface from the parts beneath it (step 3) so that each is one reviewable change.

Presets as the author set them for the hardening: `debug` with the covering suites on each commit; `debug`, `asan`
and `tsan` at each task's last commit; `gcc-debug`, from a clean build, once at the end; the format and include
checks with every commit.

## Consequences for later steps

- **A table known at compile time** is a third policy whose part holds a `constexpr` array, built from a
  `constexpr` value or from a file through `#embed` and the `constexpr` parsers `wire` already has. Its refusals
  become compile errors, and `tcp::Stack`'s refusal of an empty table a `static_assert`.
- A transport added later (UDP) reads the mode through the same constant, if it needs it at all.

## Decisions

The author's, on 2026-11-29:

- The two ways of knowing a neighbour are separate implementations chosen at compile time, and a brick does not
  hold both.
- The choice is a type parameter of `Ipv4`, with a build option that picks the default.
- Each mode has only its own surface; code written for the other mode's calls does not compile.

This design's, listed for the author to overrule:

- The names: `StaticNeighbours`, `LearnedNeighbours`, `Neighbours`, `IsNeighbours`, `learns_neighbours`, and the
  option `USE_STATIC_ARP` with `ALOE_USE_STATIC_ARP`, after `USE_TSC_CLOCK`.
- The static table still comes from the configuration at construction; a compile-time table is a later policy.
- `tcp` and `runtime` follow the mode, so the poll, the staleness and the forwarding are not compiled over a
  static brick.
- A template's validity is the policy's type, empty for the static brick, so `ControlBlock` loses sixteen bytes
  there. The cheaper alternative keeps `Ipv4Prebuilt` as it is and leaves two fields unread in a static stack.
- `Ipv4Counters`, the error and event enums, `TcpConfig`'s two ARP settings and the shard context's sink are not
  split.
- A brick can be built with no neighbour configuration.
- The fixtures' existing aliases name the learning brick, and the TCP gtest suites stay on it; the static stack
  is covered by every script in both modes and by a few brick tests.
- The examples choose the mode on the command line, with `--static` and `--learn-arp` exclusive.
- In-repository code never relies on the default alias, so the option cannot break a test.
- Delivery in #45, in the order above; the order was recut after the review of this document showed the first
  one could not keep every commit green.
- The gate on `learns_neighbours` covers `common/` alone (from the same review).

The build's, each a ruling made while the plan ran, listed for the author to overrule:

- The work ran in place on `tcp/hardening`, with no linked worktree; this document and the plan were committed
  before the first task.
- The surface landed before the parts beneath it (the plan's cut), with a transitional header that lived for one
  commit.
- `LearnedArp::validity` keeps one table probe on a rebuild; reaching none would put the stamp into
  `ArpCache::Lookup` and change the cache tests' equality.
- `StaticArp::mac_of` is `const`.
- In `docs/benchmarks/tick-to-trade.md` the dated recorded runs keep their wording, old field names included.
- `runtime::TcpStack` reads the mode through `learns_neighbours` alone; its two overloads on the configuration
  types went in the fix wave. `tcp::IsIp` requires the constant to be a constant, and `Ipv4` asserts that its part's
  `Config` and `Validity` are the policy's.
- `tcp_echo_tasks`' comment said a SYN waits for ARP without a time-out; the connection ends `Unresolved` after
  about three seconds, and the comment now says so.
- Left as they are, each a possible follow-up: `StaticArp::find` is a linear search with no bound on the table;
  `ControlBlock::unresolved_polls` stays in a static stack; the examples' exclusive flags have no automated test;
  a learning brick asked to send to its own address looks it up; `LearnedNeighboursConfig` and `ArpCacheConfig`
  state the same four defaults twice.

## Left to the builder

- The file names, and the name and exact members of the neighbour parts, within "The rule that keeps the two
  apart".
- How a policy names its part for a device (a nested alias template, or another way).
- The seam between `Output` and the part: one call that gives a MAC or an error, or the route half and the lookup
  apart, as long as a send to a static hop searches the table once.
- Whether the frame handling both parts share is free functions or a small class.
- Whether `Ipv4Prebuilt` becomes a template or the validity travels beside it.
- How TCP's sites are written, and the name of the predicate the `Transmitter` and the `AckProcessor` share.
- The order and the defaults of the constructors' parameters.
- Whether `HarnessConfig::arp_lifetime` stays in the shared struct.
- Which existing tests change, found by building them.
- The wording of every public page.
