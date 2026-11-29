# Neighbour Policies Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make "who are my neighbours" a compile-time policy of the IP brick, `net::Ipv4<Device, StaticNeighbours>` or `net::Ipv4<Device, LearnedNeighbours>`, so that a brick of one mode holds no state, member, configuration field or test of the other, and `tcp` and `runtime` compile no ARP poll, no template staleness and no forwarding over a static brick.

**Architecture:** A policy is a small struct that names its configuration, its neighbour part for a device, the type that tells a built template's age, and whether the brick learns. `Ipv4`, `Output` and `Input` hold one part and call members both parts have; the mode is tested nowhere inside `net`. `tcp` and `runtime` read it through one constant, `Ipv4::learns_neighbours`. The work lands in three cuts that are each green: the brick answers the staleness question (one brick still), then the surface with every place that builds a brick, then the two parts beneath it.

**Tech Stack:** C++26 on libstdc++, clang 22 and GCC 16, CMake and Ninja, GoogleTest, the existing vcpkg dependencies. No new dependency.

**Spec:** [Neighbours as a compile-time choice](../specs/2026-11-29-neighbour-policies-design.md). Read the spec, `AGENTS.md` and `codestyle.md` before implementation. Both documents live in the git-ignored `docs/superpowers/`; nothing tracked may link to them, and both are force-added to the branch. The spec's "Decisions" records who decided what; this plan's own choices are marked "plan's call" where the spec's "Left to the builder" left them open.

## Global Constraints

- "A brick that holds both tables" is forbidden. So is "a member that exists in a mode where it can do nothing: a `learn` that stores nothing, a `resolved()` that is always empty, a configuration field that is never read". The static brick never has `learn`, `resolve`, `resolved`, `apply_resolution` or `generation`, not even for one commit.
- "A mode tested with `if constexpr` throughout `net`" is forbidden. After Task 3 the mode is tested nowhere in `common/net`: the members of `Ipv4` that belong to learning are constrained on the policy, and a step that exists in one mode only is a member of the part that is empty in the other.
- Under `common/`, `learns_neighbours` is read only in `tcp` and `runtime`, at the sites Tasks 2 and 4 list. Outside `common/` (fixtures, tests, the benchmark, the examples) code generic over the policy may branch as it finds clearest.
- "A build-wide switch that removes one mode from the build" is forbidden. `USE_STATIC_ARP` moves the alias `net::Neighbours` and nothing else, and nothing in the repository relies on the alias: every test, fixture, example and benchmark names its policy or is generic over it.
- The values the spec fixes, verbatim: the learned table's defaults are `capacity` 256, `reachable` 60 s, `expire` 120 s, `request_interval` 1 s, `report_unsolicited_replies` off, with today's refusals; the benchmark's learning lifetimes stay 24 and 48 hours; `USE_STATIC_ARP` is `ON` by default and sets `ALOE_USE_STATIC_ARP`.
- No rule of the learned table changes, and nothing changes in what the static brick does with an ARP frame. A reply from a table neighbour at its configured MAC counts as received and nothing else; a reply from an address outside the table counts `dropped_arp_unsolicited`; a frame whose sender address is in the table with another MAC counts `dropped_arp_static_conflict`; a request for our address is answered in every case.
- `Ipv4Counters`, `net::SendError`, the stream's events, `TimerKind`, `TcpConfig` and `runtime::ShardContext` are not split by mode.
- Hot paths: every member reached after construction is `noexcept`, allocates nothing but packets, logs nothing, reads no clock. Constructors throw `std::invalid_argument`.
- An existing test that fails is derived again when it asserts something the spec changes (the mix of both tables, a message that names a removed field), and is a regression to fix in the code otherwise. No test is patched to pass without the sentence of the spec that changes it.
- Every test runs without root, hugepages or a card; the tap suites and the benchmark rerun are manual.
- `AGENTS.md` rules apply unchanged: `net` and `tcp` link neither `execution` nor `log`; one class in one place; a header whose names are all in `detail` sits in the `detail/` folder of the folder it belongs to; public headers define no macros (a header may read one the build sets, as `clock.hpp` does); header basenames are unique across modules; another module's names qualified with its namespace; tests take every module through its umbrella; clang-tidy clean inside the clang builds.
- `codestyle.md` applies: by-value parameters `const` in definitions and never in bodiless declarations; `[[nodiscard]]` on every value-returning function; a default member initialiser on every struct member; concepts over SFINAE.
- Presets, as the author set them for the hardening: `debug` with the suites that cover the change on each commit; `debug`, `asan` and `tsan` at each task's last commit; `gcc-debug`, from a clean build, once in Task 8; `./scripts/check-format.sh` and `./scripts/check-includes.sh` with every commit.
- Conventional commit subjects with the module as scope.

## Verified Beforehand

Nothing in this plan was built; the author asks for plans without a prototype. These facts were read from the code on `tcp/hardening` at 28e12db on 2026-11-29.

| Fact | Where it matters |
|---|---|
| `net::Ipv4Prebuilt` (`common/net/ipv4/stack/ipv4_prebuilt.hpp`) is a struct of `headers` (34 bytes), `valid_until` and `generation`, with `static constexpr size`. `Output::prebuild` (`ipv4_output.hpp:92-119`) fills the two fields from `arp_.confirmed(hop)`, `config_.arp_reachable`, `config_.arp_request_interval` and `arp_.generation()`, and sets `valid_until` to `core::TimePoint::max()` for a group or static hop. | Task 1 |
| TCP compares by hand: `FrameTemplate::stale(now, generation)` (`common/tcp/connection/detail/frame_template.hpp:20`) is `!built \|\| now >= headers.valid_until \|\| generation != headers.generation`, called once, from `SegmentWriter::refresh` (`segment_writer.hpp:189`) with `ip_.generation()`. `net::Ipv4Prebuilt::size` is named at `segment_writer.hpp:77`, `:91` and `tcp_stack.hpp:57`. `tcp::IsIp` (`tcp_fwd.hpp:28-49`) requires `generation()` and `prebuild` returning `std::expected<net::Ipv4Prebuilt, net::SendError>`. `ControlBlock` is already a template over `Ip`. | Task 1 |
| `Ipv4Config` (`ipv4_config.hpp`) has seven ARP fields: `static_arp`, `arp_learning`, `arp_capacity`, `arp_reachable`, `arp_expire`, `arp_request_interval`, `report_unsolicited_replies`. `net::detail::Arp` reads `config_.arp_learning` in `receive` and `may_reach`, and builds `ArpCache` from the fields in its constructor (`ipv4_arp.hpp:40-53`). `Ipv4::validated` checks the static table and the gateway's entry (`ipv4.hpp:267-285`); `resolves_neighbours()` reads both fields (`:175`). | Tasks 2, 3 |
| `net::Ipv4<` is spelled in nineteen files outside `net` and `Ipv4Config` in eighteen; the rest reach the brick through a fixture's alias. `grep -rnE 'Ipv4Config\|net::Ipv4<' tests fixtures examples benchmarks common/runtime common/tcp --include='*.cpp' --include='*.hpp'` lists them. | Task 2 |
| The test fixtures are classes: `NetFixture` (`tests/shared/net/net_fixture.hpp:109`, with `stack_config()` at `:35` setting `.arp_learning = true`), and `TcpHarness<Device, CongestionControl>`, `TcpFixture`, `TcpHeldFixture`, `TcpRefusingFixture` (`tests/shared/tcp/tcp_fixture.hpp:164, 340, 357, 380`). `TcpHarness` seeds `ip_.learn(harness_ip, harness_mac, now_)` and accepts `Created` or `Static` (`:187-190`). | Task 2 |
| The suites on a static configuration are `NetStatic` (`tests/unit_tests/common/net/test_net_static.cpp`, fifteen cases) and `TcpHandshakeStatic` (`test_tcp_handshake.cpp:155`, three cases at `:960`, `:977`, `:1000`). `test_tcp_placement.cpp` and `test_tcp_send_queue.cpp` build learning bricks. `TcpHandshake.AStackOverABrickThatResolvesNoNeighbourIsRefused` (`:1134`) asserts the refusal's message names `Ipv4Config::static_arp` and `arp_learning`. | Task 2 |
| The cases that test the mix: `NetStatic.AStormOfUnresolvedDestinationsDoesNotEvictAStaticNeighbour`, `WithLearningOffLearnDoesNothing`, `WithLearningOffTheReportingSwitchReportsNothing`, the learning-on rows of `NothingChangesTheStaticTable`, `ABadStaticTableIsRefused` and `ABrickThatResolvesNoNeighbourIsBuiltAndAnswersAnEcho`, the generation check in `NetStatic::TearDown`; `NetArp.AppliedResolutionCannotChangeAStaticEntry` (`test_net_arp.cpp:276`); `ArpCache.WithLearningOffTheTableIsNeverUsed` and `AStaticAddressIsNeitherSeededNorUpdated` (`test_net_arp_cache.cpp:341, 354`). | Tasks 2, 3 |
| `runtime::TcpStack<Device, CongestionControl>` (`common/runtime/stack/tcp_runtime_stack.hpp`) sets `report_unsolicited_replies` on a multi-queue device (`:27-33`), registers the ARP sink in its constructor and clears it in its destructor, forwards `ip_.resolved()` in `on_receive` (`:84-89`), and has `forwards_dropped()` and `forwards_rejected()`. `runtime::Runtime(config, device, stack_args...)` copies `stack_args` into every stack (`runtime.hpp:73`). `ShardContext::deliver_arp` discards on an unset sink. | Task 2 |
| The scenario harness is `BasicHarness<CongestionControl>` with explicit instantiations for `NewReno` and `NoCongestionControl` (`fixtures/scenario/run/harness.{hpp,cpp}`), and `BasicRunner<HarnessT>` likewise (`runner.{hpp,cpp}`); the aliases are `Harness`, `NoCongestionHarness`, `Runner`, `NoCongestionRunner`. `scenario_main.cpp` registers one test per script, per policy the script allows, per checksum mode. No script mentions ARP. There are 108 scripts. | Task 5 |
| The benchmark: `stack_ip_config(peer, arp_on_wire)` (`level_bricks.hpp:20`); `BricksLoop` is a class in the anonymous namespace of `level_bricks.cpp` over `net::Ipv4<Device>`; `level_runtime.cpp` names `runtime::TcpStack<Device>`; `run_bricks` and `run_runtime` take `bool arp_on_wire`, and `tests/integration_tests/benchmarks/test_levels.cpp` runs both values at both levels. `StackConfig.ArpNeverGoesStaleDuringARun` (`tests/unit_tests/benchmarks/test_stack_config.cpp:41`) reads the configuration's ARP fields. | Task 2 |
| The three examples keep `aloe::net::Ipv4Config` in their `Arguments` and parse `--static <address>=<mac>` and `--learn-arp` into it; `ping_responder` calls `ip.resolve(gateway)` and prints `ip.resolved()` (`ping_responder.cpp:169, 177`). | Task 2 |
| TCP's poll: `arm_poll` (`transmitter.hpp:1407`), armed in `transmit_entry` on `SendError::Unresolved` (`:173`); `on_arp_poll` (`:1603`), reached from `on_timer`'s switch (`:679`); the test after an RTO's resend (`:1494`); `TimerKind::ArpPoll` compared in `AckProcessor::update_probing` (`ack_processor.hpp:221`) and `send_unsent` (`:501`). | Task 4 |
| `USE_TSC_CLOCK` is an `option` in `cmake/features.cmake` that calls `add_compile_definitions(ALOE_USE_TSC_CLOCK)`; `clock.hpp` aliases `core::Clock` from it; `tests/unit_tests/common/CMakeLists.txt:36-39` hands the test `ALOE_EXPECTED_TSC_CLOCK=$<BOOL:${USE_TSC_CLOCK}>`, and `test_clock.cpp` compares. | Task 6 |
| The binaries under `build/` date from 2026-11-14 and are older than the branch: the scripts binary there fails 130 of 388 runs against today's scripts. The baseline needs a fresh build. | Read This First |

## Read This First

Baseline commands, on `tcp/hardening` at or after 28e12db:

```bash
cmake --preset debug -DDO_BENCHMARKS=ON && cmake --build --preset debug && ctest --preset debug   # note the count
./scripts/check-format.sh && ./scripts/check-includes.sh
./build/debug/tests/unit_tests/scenarios/Aloe.Tests.Unit.Scenarios        # note the count of script runs
```

**The policy** (Tasks 2 and 3):

```cpp
struct StaticNeighbours {
    using Config   = StaticNeighboursConfig;    // the entries
    using Validity = StaticValidity;            // empty                       (LearnedValidity until Task 3)
    template <device::IsDevice Device>
    using Part = detail::StaticArp<Device>;     //                             (added by Task 3)
    static constexpr bool learns = false;
};
struct LearnedNeighbours { /* LearnedNeighboursConfig, LearnedValidity, detail::LearnedArp<Device>, learns = true */ };
```

**What both parts answer** (Task 3), and nothing in `Ipv4`, `Output` or `Input` asks anything else of them:

```
begin_burst()            static: nothing                      learned: forgets the reported list
receive(packet, now)     an ARP frame for us; a request for our address is answered by both
may_reach(hop)           static: the table holds it           learned: always
mac_of(hop, now)         static: its MAC, or NoRoute          learned: its MAC, or Unresolved with the request sent
resolves_any()           static: the table is not empty       learned: always
validity(hop, now)       static: {}                           learned: the stamp it is good until, and the generation
stale(validity, now)     static: never                        learned: now >= valid_until or the generation moved
```

`validity`'s hop is absent for a broadcast or multicast destination, whose MAC no entry gives: the learned part then answers `core::TimePoint::max()` with the current generation, as today.

**Where the mode may be read under `common/`**:

```
net       the two policies' own `learns`, Ipv4::learns_neighbours, and the requires-clauses of Ipv4's learning members
runtime   TcpStack: the sink's registration and removal, the reporting switch, the forwarding loop, the two counters   Task 2
tcp       tcp::IsIp; the poll's arming, its handler and its dispatch; one predicate the ACK path and the RTO share      Task 4
```

**The order, and what is temporary.** Task 2 gives the brick its final surface while the implementation beneath is still the one mixed table, driven by the policy through `detail/ipv4_arp_settings.hpp`, a header that lives for one commit. For that one commit a static brick's template still carries `LearnedValidity`, unread. Task 3 replaces the implementation and removes both.

**Code-base traps for this change** (the rest are in `AGENTS.md`):

- The layouts of `Ipv4Config`, `Ipv4Prebuilt`, `ControlBlock` and the scenario harness change; `gcc-debug` is built with `--clean-first`.
- GCC rejects a member alias that redeclares a name the class already read (`-Werror=changes-meaning`). The template parameter is `NeighboursT`, and `Ipv4`'s member alias for it is `NeighbourPolicy`, not `Neighbours`.
- A class template that derives from a dependent base needs `this->` for the base's members; a test suite that derives from an alias of one instantiation does not.
- clang-tidy's `readability-convert-member-functions-to-static` fires on a member that ignores `this`. The static part's `begin_burst`, `stale` and `validity` are `static` members; the caller writes `arp_.stale(...)` either way.
- `Ipv4Config` no longer holds a `std::vector`, so `stack_ip_config` in `level_bricks.hpp` can be `noexcept` again; `StaticNeighboursConfig` holds one, so what returns it cannot be.
- A `-` in a gtest filter starts the excluded patterns; the new name component is `Static` or `Learned`, with no dash.
- A static brick refuses a gateway its table does not hold. `stack_config()` names a gateway, so it builds a static brick only together with an entry for `gateway_ip`; a static brick with no entries is built from `{.address = stack_ip, .prefix = 24}`.

## How to Execute and Review

Use superpowers:subagent-driven-development. One task at a time, in order; each ends with every listed test passing and a commit. The hardening plan records the author's instruction of 2026-11-21 that implementers and task reviewers run on Opus 5.5; it stands unless the author says otherwise.

Per task, a fresh reviewer checks:

1. **Spec conformance.** The task's interfaces match this plan's Interfaces blocks; the behaviour matches the spec sections the task cites; the values of "Global Constraints" appear verbatim.
2. **The anti-goals.** No member that does nothing in its mode; no field that is never read; no test of the mode in `net` after Task 3; `learns_neighbours` read only where "Read This First" allows.
3. **Owned state.** Each part holds only its own mode's state; `Ipv4`, `Output` and `Input` reach a part only through the members both have.
4. **Repository rules.** `AGENTS.md` Rules and `codestyle.md`, and the include rules.
5. **Tests.** Each test pins a behaviour that could regress; every existing test that changed or went has the spec's sentence for it in the commit message; the scripts binary passes in every mode and policy.
6. **Build.** `cmake --build --preset debug` is warning-free; both check scripts pass; `asan` and `tsan` pass at the task's last commit.

At the end, a whole-branch review against the spec's "Goals", "Anti-goals" and "Testing", then the gates of Task 8. Pushing the branch and editing pull request #45 wait for the author's go-ahead.

## Review Focus

Five conditions the spec implies that are most likely to bite, each with its pin in the task that owns the code:

1. **A hop outside the static table, on every path that could ask.** `send`, `prebuild`, `next_hop`, a SYN from a stranger, a reset to a stranger: `NoRoute` or silence, never `Unresolved`, no request, nothing armed. Pinned by `NoRequestIsEverSent` and the three `TcpHandshakeStatic` cases in Task 2.
2. **An empty table at every level.** The brick is built and answers an echo; `tcp::Stack` refuses it; a `Runtime` over static stacks refuses at construction with no thread started. Pinned by `ABrickBuiltWithNoNeighbourConfiguration`, `AStackOverABrickThatResolvesNoNeighbourIsRefused` and `ARuntimeOverAStaticStackWithAnEmptyTableIsRefused` in Task 2.
3. **A destination no table holds by design.** A broadcast or multicast `send` and `prebuild` on a static brick whose table names neither, and on a learning brick that has resolved nothing: the frame leaves to the group MAC with no request. Pinned by `AGroupDestinationNeedsNoNeighbour` in Task 2, which must still pass after Task 3.
4. **Both modes in one process.** A static stack and a learning stack on one fabric: the learner resolves the static one by ARP, which the static one answers and learns nothing from. Pinned by `AStaticStackAndALearningStackTalk` in Task 2.
5. **Several queues with no learning.** ARP frames land on queue 0 and nothing is forwarded, yet every shard reaches its neighbours from its own table. Pinned by `AStaticStackOnSeveralQueuesAcceptsOnEveryShard` in Task 2.

---

## File Structure

| File | Responsibility |
|---|---|
| `common/net/ipv4/stack/ipv4_neighbours.hpp` (new, public) | The two policies, `IsNeighbours`, and the default alias `Neighbours`. |
| `common/net/ipv4/stack/ipv4_config.hpp` | `Ipv4Config` without ARP fields; `StaticNeighboursConfig`, `LearnedNeighboursConfig`. |
| `common/net/ipv4/stack/ipv4_prebuilt.hpp` | `StaticValidity`, `LearnedValidity`, and `Ipv4Prebuilt<ValidityT>`. |
| `common/net/ipv4/stack/ipv4.hpp` | The façade over one part; the learning members constrained on the policy. |
| `common/net/ipv4/stack/detail/ipv4_static_arp.hpp` (new) | `detail::StaticArp<Device>`: the frozen table, its validation, what it does with a frame. |
| `common/net/ipv4/stack/detail/ipv4_learned_arp.hpp` (new) | `detail::LearnedArp<Device>`: the cache, the requests, the reported list. |
| `common/net/ipv4/stack/detail/ipv4_arp_frames.hpp` (new) | What both parts do with an ARP frame before their tables are asked, and the reply to a request for our address. |
| `common/net/ipv4/stack/detail/ipv4_arp.hpp` (deleted by Task 3), `ipv4_arp_settings.hpp` (new in Task 2, deleted by Task 3) | The mixed part, and how a policy's configuration drives it for one commit. |
| `common/net/ipv4/stack/detail/ipv4_output.hpp`, `ipv4_input.hpp`, `ipv4_routing.hpp` | Parameterised by the part; `is_unicast_host` beside `Routing`. |
| `common/net/ipv4/arp/arp_cache.{hpp,cpp}` | The learned table alone. |
| `common/net/CMakeLists.txt`, `common/net/export/aloe/net` | The file lists and the umbrella. |
| `common/tcp/stack/tcp_fwd.hpp`, `stack/detail/segment_writer.hpp`, `transmitter.hpp`, `ack_processor.hpp`, `connection/detail/frame_template.hpp`, `control_block.hpp`, `stack/tcp_stack.hpp` | The concept, the template, the poll's sites, the refusal's message. |
| `common/runtime/stack/tcp_runtime_stack.hpp` | The policy as a third parameter; sink, switch and forwards only when learning. |
| `fixtures/scenario/run/harness.{hpp,cpp}`, `runner.{hpp,cpp}` | The harness and the runner in both modes. |
| `tests/shared/net/net_fixture.hpp`, `tests/shared/tcp/tcp_fixture.hpp` | The fixtures as templates over the policy. |
| `tests/unit_tests/common/net/test_net_neighbours.cpp` (new) | The surface of each brick, at compile time and on the fabric; the default alias. |
| Every other test, the benchmark and the three examples that build a brick | Their policy, named. |
| `cmake/features.cmake` | `USE_STATIC_ARP`. |
| `docs/architecture/{net,tcp,runtime,overview,scenario}.md`, `docs/guides/getting-started.md`, `docs/benchmarks/tick-to-trade.md`, `docs/roadmap.md`, `README.md`, `AGENTS.md` | The documentation. |

The names this plan fixes (plan's calls where the spec left them open), used from the task that adds each:

| Name | Meaning | Task |
|---|---|---|
| `net::LearnedValidity`, `net::Ipv4Prebuilt<ValidityT>`, `Ipv4::Prebuilt` | A template's age as a type; the template over it; the brick's own. | 1 |
| `Ipv4::stale(prebuilt, now)` | Whether to build the template again. | 1 |
| `tcp::detail::FrameTemplate<Ip>` | A connection's template over the brick's `Prebuilt`. | 1 |
| `net::StaticNeighbours`, `net::LearnedNeighbours`, `net::Neighbours`, `net::IsNeighbours` | The policies, the default, the concept. | 2 |
| `net::StaticNeighboursConfig::entries`, `net::LearnedNeighboursConfig::{capacity, reachable, expire, request_interval, report_unsolicited_replies}` | The configurations. | 2 |
| `Ipv4::learns_neighbours`, `Ipv4::NeighbourPolicy` | The constant; the policy's alias. | 2 |
| `net::StaticValidity`, `detail::StaticArp`, `detail::LearnedArp`, `mac_of`, `begin_burst`, `resolves_any`, `validity`, `detail::is_unicast_host` | The parts and their members. | 3 |
| `Transmitter::awaiting_next_hop(block)` | The poll holds this connection's timer; a constant no over a static brick. | 4 |
| `scenario::StaticHarness`, `StaticNoCongestionHarness`, `StaticRunner`, `StaticNoCongestionRunner` | The static instantiations. | 5 |
| `USE_STATIC_ARP`, `ALOE_USE_STATIC_ARP`, `ALOE_EXPECTED_STATIC_ARP` | The option, its definition, the test's. | 6 |

---

## Task 1: The brick says when a built template is stale

Spec: "The common surface", its last two paragraphs; "Delivery", step 1. One brick still, and no behaviour changes.

**Files:**
- Modify: `common/net/ipv4/stack/ipv4_prebuilt.hpp`, `ipv4.hpp`, `common/net/ipv4/stack/detail/ipv4_arp.hpp`, `ipv4_output.hpp`, `common/tcp/stack/tcp_fwd.hpp`, `common/tcp/stack/tcp_stack.hpp`, `common/tcp/stack/detail/segment_writer.hpp`, `common/tcp/connection/detail/frame_template.hpp`, `control_block.hpp`
- Test: `tests/unit_tests/common/net/test_net_prebuild.cpp`, `test_net_static.cpp`

**Interfaces:**
- Produces, `ipv4_prebuilt.hpp`:

```cpp
/// What tells the age of a template built over a learned next hop.
struct LearnedValidity {
    core::TimePoint valid_until{};  ///< Build again at or after this stamp: the entry wants a refresh.
    std::uint64_t generation = 0;   ///< The brick's generation when built; build again when it moved.
    friend constexpr bool operator==(const LearnedValidity&, const LearnedValidity&) noexcept = default;
};

template <typename ValidityT>
struct Ipv4Prebuilt {
    static constexpr std::size_t size = wire::EthernetHeader::size + wire::Ipv4Header::size;  // 34
    std::array<std::byte, size> headers{};
    [[no_unique_address]] ValidityT validity{};
    friend constexpr bool operator==(const Ipv4Prebuilt&, const Ipv4Prebuilt&) noexcept = default;
};
```

- Produces, `Ipv4`: `using Prebuilt = Ipv4Prebuilt<LearnedValidity>;`, `prebuild` returning `std::expected<Prebuilt, SendError>`, and

```cpp
/// Whether a template this brick built must be built again before the next send.
[[nodiscard]] bool stale(const Prebuilt& prebuilt, core::TimePoint now) const noexcept;
```

- Produces, `detail::Arp`: `[[nodiscard]] LearnedValidity validity(std::optional<wire::Ipv4Address> hop, core::TimePoint now) const noexcept;` and `[[nodiscard]] bool stale(const LearnedValidity& validity, core::TimePoint now) const noexcept;`. `Output::prebuild` assigns the first and reads no ARP setting itself; `validity` answers `core::TimePoint::max()` for an absent hop and for a static one.
- Produces, `tcp::IsIp`: `typename Ip::Prebuilt;`, `{ ip.prebuild(address, protocol, now) } -> std::same_as<std::expected<typename Ip::Prebuilt, net::SendError>>;`, `{ const_ip.stale(prebuilt, now) } -> std::same_as<bool>;`, and no `generation()`.
- Produces, `tcp::detail::FrameTemplate<Ip>`: `typename Ip::Prebuilt headers{}; bool built = false;` and no `stale` member. `SegmentWriter::refresh` builds when `!frame.built || ip_.stale(frame.headers, now)`. TCP names `Ip::Prebuilt::size` where it named `net::Ipv4Prebuilt::size`.

- [ ] **Step 1: Write the failing tests**

`test_net_prebuild.cpp`:

| Test | Does | Expects |
|---|---|---|
| `PrebuildWritesBothHeadersWithThePerDatagramFieldsZero`, `PrebuildOffSubnetUsesTheGatewayAndStaleEntriesRebuildPerRequestInterval` (existing) | read `validity.valid_until` and `validity.generation` | the values they assert today |
| `TheBrickSaysWhenATemplateIsStale` (new) | seeds `harness_ip`, prebuilds at `now_`, then seeds it again at another MAC | `stale` is false at `now_` and at `now_ + 60s - 1ns`, true at `now_ + 60s`; after the second seed it is true at `now_` |
| `ATemplateToABroadcastGoesStaleOnlyWithTheGeneration` (new) | prebuilds to the subnet broadcast, then seeds any address | false at `now_ + 24h * 36500`; true once the generation moved |

`test_net_static.cpp`: `ATemplateOfAStaticHopNeverGoesStale` asserts `!ip_.stale(*prebuilt, now_ + 24h * 36500)` in place of the comparison with `core::TimePoint::max()`.

- [ ] **Step 2: Run them to see them fail**

Run: `cmake --build --preset debug`
Expected: FAIL to compile, no member `validity` and no member `stale`.

- [ ] **Step 3: Implement the validity type, the staleness question and TCP's use of it**

- [ ] **Step 4: Run everything**

Run: `cmake --build --preset debug && ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS. `ctest` lists one entry per binary, so its count is the baseline's; the net binary reports four more cases (two tests in two checksum modes). `TcpTemplate`'s three cases are unchanged.

- [ ] **Step 5: Commit**

```bash
git add common tests
git commit -m "refactor(net): the brick says when a built template is stale"
```

---

## Task 2: Neighbours as a policy: the surface, and every place that builds a brick

Spec: "The policy and the brick", "The static brick" and "The learning brick" (what each offers), "The common surface", "Who changes", "Testing"; "Delivery", step 2. The implementation beneath stays the mixed table for this commit.

**Files:**
- Create: `common/net/ipv4/stack/ipv4_neighbours.hpp`, `common/net/ipv4/stack/detail/ipv4_arp_settings.hpp`, `tests/unit_tests/common/net/test_net_neighbours.cpp`
- Modify: `common/net/ipv4/stack/ipv4_config.hpp`, `ipv4.hpp`, `detail/ipv4_arp.hpp`, `common/net/CMakeLists.txt`, `common/net/export/aloe/net`, `common/tcp/stack/tcp_stack.hpp`, `common/runtime/stack/tcp_runtime_stack.hpp`, `tests/shared/net/net_fixture.hpp`, `tests/shared/tcp/tcp_fixture.hpp`, `fixtures/scenario/run/harness.{hpp,cpp}`, `benchmarks/tick_to_trade/level_bricks.{hpp,cpp}`, `level_runtime.cpp`, `examples/{ping_responder,tcp_echo,tcp_echo_tasks}/*.cpp`, every test under `tests/` that the search in "Verified Beforehand" lists, `tests/unit_tests/common/net/CMakeLists.txt`
- Test: `test_net_neighbours.cpp`, `test_net_static.cpp`, `test_net_arp.cpp`, `tests/unit_tests/common/tcp/test_tcp_handshake.cpp`, `test_tcp_two_stacks.cpp`, `tests/unit_tests/common/runtime/test_tcp_runtime.cpp`, `test_tcp_steering.cpp`, `tests/unit_tests/benchmarks/test_stack_config.cpp`

**Interfaces:**
- Consumes: `LearnedValidity`, `Ipv4Prebuilt<ValidityT>`, `Ipv4::stale` from Task 1.
- Produces, `ipv4_config.hpp`: `Ipv4Config` keeps `address`, `prefix`, `gateway`, `ttl`, `burst_capacity` and nothing else, and

```cpp
struct StaticNeighboursConfig {
    std::vector<ArpResolution> entries{};  ///< Used without any ARP frame, and never changed by anything.
};

struct LearnedNeighboursConfig {
    std::size_t capacity            = 256;
    core::Duration reachable        = std::chrono::seconds{60};
    core::Duration expire           = std::chrono::seconds{120};
    core::Duration request_interval = std::chrono::seconds{1};
    bool report_unsolicited_replies = false;
};
```

- Produces, `ipv4_neighbours.hpp`: `StaticNeighbours` and `LearnedNeighbours` with `Config`, `Validity` (both `LearnedValidity` until Task 3) and `static constexpr bool learns`; `template <typename N> concept IsNeighbours`, which asks for the two types, default-initialisable, and the constant; `using Neighbours = StaticNeighbours;` (the option arrives in Task 6).
- Produces, `Ipv4`:

```cpp
template <device::IsDevice DeviceT, IsNeighbours NeighboursT = Neighbours>
class Ipv4 {
public:
    using NeighbourPolicy = NeighboursT;
    using Prebuilt        = Ipv4Prebuilt<typename NeighboursT::Validity>;
    static constexpr bool learns_neighbours = NeighboursT::learns;

    Ipv4(loop::ShardQueue<Device>& owner, const Ipv4Config& config, const typename NeighboursT::Config& neighbours = {});
    // resolved(), learn(), resolve(), apply_resolution(), generation(): each `requires NeighboursT::learns`
};
```

  The refusals keep their conditions; their messages name `StaticNeighbours::Config::entries` where they named `Ipv4Config::static_arp`. `ArpCache::Taught` keeps its values until Task 3.
- Produces, `detail/ipv4_arp_settings.hpp` (one commit's life): a struct of the cache's configuration, the static entries and the reporting switch, and two overloads `arp_settings(const StaticNeighboursConfig&)` and `arp_settings(const LearnedNeighboursConfig&)` that fill it with learning off and on. `detail::Arp` and `Ipv4::validated` read it where they read `Ipv4Config`'s fields.
- Produces, `tcp::Stack`: the refusal's message is `"tcp::Stack: the IP brick can resolve no neighbour: give net::StaticNeighbours its entries, or build the brick with net::LearnedNeighbours"`.
- Produces, `runtime::TcpStack`:

```cpp
template <device::IsDevice Device, typename CongestionControl = tcp::NewReno, net::IsNeighbours NeighboursT = net::Neighbours>
class TcpStack {
public:
    using Ip = net::Ipv4<Device, NeighboursT>;
    TcpStack(ShardContext& context, loop::ShardQueue<Device>& queue, const net::Ipv4Config& ip_config,
             const tcp::TcpConfig& tcp_config, const typename NeighboursT::Config& neighbours = {});
    // forwards_dropped(), forwards_rejected(): each `requires NeighboursT::learns`, and no data member behind them otherwise
};
```

  Over a learning brick it does what it does today, setting `report_unsolicited_replies` on a multi-queue device. Over a static one it registers no sink, sets nothing and runs no loop after `process`. The neighbour configuration is the last parameter everywhere it is taken, and defaulted (plan's call).
- Produces, the fixtures: `stack_config()` returns `{.address = stack_ip, .prefix = 24, .gateway = gateway_ip}`. `template <net::IsNeighbours NeighboursT> class BasicNetFixture`, with `NetFixture = BasicNetFixture<net::LearnedNeighbours>`; its constructor takes `(const net::Ipv4Config& = stack_config(), const typename NeighboursT::Config& = {})`. `TcpHarness<Device, CongestionControl = tcp::NewReno, NeighboursT = net::LearnedNeighbours>` takes the neighbour configuration last and seeds the harness only when its brick learns, expecting `Created`. `BasicTcpFixture<NeighboursT>` with `TcpFixture = BasicTcpFixture<net::LearnedNeighbours>`. `TcpHeldFixture` and `TcpRefusingFixture` stay classes over the learning brick; the second takes `(const net::Ipv4Config& = stack_config(), const net::LearnedNeighboursConfig& = {})` (plan's call: nothing static uses them).
- Produces, the scenario harness: `BasicHarness<CongestionControl>` names the learning brick and seeds the peer, as today. Its second parameter arrives in Task 5.
- Produces, the benchmark:

```cpp
[[nodiscard]] inline net::Ipv4Config stack_ip_config(const PeerConfig& peer) noexcept;      // the stack's address, /24
[[nodiscard]] inline net::StaticNeighboursConfig static_venue(const PeerConfig& peer);       // the venue's one entry
[[nodiscard]] inline net::LearnedNeighboursConfig learned_venue() noexcept;                  // reachable 24 h, expire 48 h
```

  `run_bricks` and `run_runtime` keep their signatures. Inside, the loop and the runtime's stack are templates over the policy, and `arp_on_wire` picks the learning instantiation.
- Produces, the examples: `Arguments` holds the common `Ipv4Config`, the static entries and whether to learn. `--static` and `--learn-arp` together are a usage error, and the usage strings say so. Each example's body is a function template over the policy, called for the one the command line asks for; `ping_responder`'s `resolve` of the gateway and its printing of `resolved()` are in the learning instantiation alone.

- [ ] **Step 1: Write the failing tests**

`test_net_neighbours.cpp`, with `StaticIp = net::Ipv4<fabric::Port, net::StaticNeighbours>` and `LearnedIp` likewise:

| Test | Does | Expects |
|---|---|---|
| static assertions at namespace scope | `requires` expressions over each brick | both policies model `net::IsNeighbours`; `!StaticIp::learns_neighbours`, `LearnedIp::learns_neighbours`; `StaticIp` has none of `learn`, `resolve`, `resolved`, `apply_resolution`, `generation`; `LearnedIp` has all five |
| `ABrickBuiltWithNoNeighbourConfiguration` | builds each brick from the queue and `{.address = stack_ip, .prefix = 24}` alone, sends to `harness_ip`, injects an echo request | static: `resolves_neighbours()` is false, the send is `NoRoute`, the echo is answered, `arp_requests_sent == 0`. learned: `resolves_neighbours()` is true, the send is `Unresolved`, one ARP request left |
| `AGroupDestinationNeedsNoNeighbour` | on each brick, `send` and `prebuild` to the subnet broadcast and to `224.0.0.1`, with no entry and no seed for either | frames leave to `ff:ff:ff:ff:ff:ff` and `01:00:5e:00:00:01`; `arp_requests_sent == 0`; `send_no_route == 0`; the static template is not stale a century later |

`test_net_static.cpp`, on `BasicNetFixture<net::StaticNeighbours>` with `{.entries = {{gateway_ip, gateway_mac}, {harness_ip, harness_mac}}}`:

| Test | Change |
|---|---|
| `AStaticNeighbourResolvesItsFirstSendWithNoRequest`, `AStaticNeighbourNeverAges`, `ATemplateOfAStaticHopNeverGoesStale`, `AFrameThatContradictsAStaticEntryIsCountedAndChangesNothing`, `AFrameThatAgreesWithAStaticEntryTeachesNothing`, `TheRouteQuestionKnowsTheStaticTable` | carried over; none reads `generation()` or `resolved()` |
| `WithLearningOffNoRequestIsEverSent`, `WithLearningOffAReplyTeachesNothing`, `WithLearningOffARequestForOurAddressIsAnswered` | renamed without `WithLearningOff`; the first drops its call of `resolve` and still expects `NoRoute` twice, `send_no_route == 2`, `send_unresolved == 0` |
| `NothingChangesTheStaticTable` | the three contradicting frames and lookups at both stamps; no `learn`, no learning-on half |
| `ABadStaticTableIsRefused` | renamed `ABadTableIsRefused`; its last row, accepted with learning on, goes |
| `ABrickThatResolvesNoNeighbourIsBuiltAndAnswersAnEcho` | goes: `ABrickBuiltWithNoNeighbourConfiguration` covers both halves |
| `AStormOfUnresolvedDestinationsDoesNotEvictAStaticNeighbour`, `WithLearningOffLearnDoesNothing`, `WithLearningOffTheReportingSwitchReportsNothing`, and the generation check in `TearDown` | go: they test the mix, or a member the static brick no longer has |

`test_net_arp.cpp`: `AppliedResolutionCannotChangeAStaticEntry` goes.

`test_tcp_handshake.cpp`:

| Test | Change |
|---|---|
| `TcpHandshakeStatic` | derives from `BasicTcpFixture<net::StaticNeighbours>` with the harness's entry; its three cases are unchanged |
| `AStackOverABrickThatResolvesNoNeighbourIsRefused` | builds a static brick with no entries; the message contains `StaticNeighbours` and `LearnedNeighbours` |
| `AStackOverABrickWithOneStaticNeighbourAndLearningOffIsBuilt` | renamed `AStackOverAStaticBrickWithOneNeighbourIsBuilt` |
| static assertion (new) | `tcp::IsIp` holds for the static and the learning brick over `fabric::Port` |

`test_tcp_two_stacks.cpp`:

| Test | Does | Expects |
|---|---|---|
| `AStaticStackAndALearningStackTalk` | a static server whose table names the client, a learning client with no seed; the client connects and echoes `message` bytes | the echo completes; the client sent one ARP request; the server sent none, answered one, and counts no conflict |

`test_tcp_runtime.cpp` and `test_tcp_steering.cpp`, with `StaticStack = runtime::TcpStack<fabric::Port, tcp::NewReno, net::StaticNeighbours>`:

| Test | Does | Expects |
|---|---|---|
| static assertion | `requires` over `StaticStack` | it has neither `forwards_dropped` nor `forwards_rejected` |
| `ARuntimeOverAStaticStackWithAnEmptyTableIsRefused` | constructs a `Runtime` over `StaticStack` with an `Ipv4Config` that names no gateway and with no neighbour configuration | `std::invalid_argument` naming `StaticNeighbours`; nothing was started |
| `AStaticStackOnSeveralQueuesAcceptsOnEveryShard` | `AllConnectionsStayOnTheirShard` with static stacks on both sides, each table naming the other | `done == connections`, `wrong == 0`; on every shard of both runtimes `arp_requests_sent == 0` and `resolutions == 0` |

`test_stack_config.cpp`: `ArpNeverGoesStaleDuringARun` asserts that `static_venue(peer).entries` is the venue's one entry, that `learned_venue().reachable >= 24h` and `expire > reachable`, and that `stack_ip_config(peer)` names the stack's address.

- [ ] **Step 2: Run them to see them fail**

Run: `cmake --build --preset debug`
Expected: FAIL to compile, `net::StaticNeighbours` undeclared.

- [ ] **Step 3: Implement the policies, the split configuration and the constrained members in `net`**

Build and run the net suite alone before going on: `cmake --build --preset debug --target Aloe.Tests.Unit.Net && ctest --preset debug -R 'Unit\.Net$'`.

- [ ] **Step 4: Name the policy wherever a brick is built**

Search with the command in "Verified Beforehand". A place that set `.arp_learning = true` names `net::LearnedNeighbours` and drops the field; its `arp_*` settings move to the learned configuration under their new names; its `learn` seeds stay. A place that gave only `static_arp` entries names `net::StaticNeighbours` and passes them as `entries`. The tap and ring suites name the learning brick. Then the fixtures, `runtime::TcpStack`, the scenario harness, the benchmark and the examples, as the Interfaces block states.

- [ ] **Step 5: Run everything**

Run: `cmake --build --preset debug && ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS. The scripts binary's count is the baseline's. Outside the tests this step names, no test changed but for its policy and its configuration.

- [ ] **Step 6: Commit**

```bash
git add common fixtures tests examples benchmarks
git commit -m "feat(net): neighbours as a policy of the IP brick, static or learned"
```

---

## Task 3: A static part and a learning part

Spec: "The rule that keeps the two apart", "The static brick", "The learning brick" ("What leaves it"); "Delivery", step 3. The surface does not move: every test of Task 2 passes unchanged.

**Files:**
- Create: `common/net/ipv4/stack/detail/ipv4_static_arp.hpp`, `ipv4_learned_arp.hpp`, `ipv4_arp_frames.hpp`
- Delete: `common/net/ipv4/stack/detail/ipv4_arp.hpp`, `ipv4_arp_settings.hpp`
- Modify: `common/net/ipv4/arp/arp_cache.{hpp,cpp}`, `common/net/ipv4/stack/ipv4.hpp`, `ipv4_neighbours.hpp`, `ipv4_prebuilt.hpp`, `detail/ipv4_output.hpp`, `ipv4_input.hpp`, `ipv4_routing.hpp`, `common/net/CMakeLists.txt`, `common/net/export/aloe/net`
- Test: `tests/unit_tests/common/net/test_net_neighbours.cpp`, `test_net_arp_cache.cpp`

**Interfaces:**
- Consumes: the surface of Task 2.
- Produces, `ipv4_prebuilt.hpp`: `struct StaticValidity { friend constexpr bool operator==(const StaticValidity&, const StaticValidity&) noexcept = default; };`. `StaticNeighbours::Validity` becomes it.
- Produces, both policies: `template <device::IsDevice Device> using Part = detail::StaticArp<Device>;` and `detail::LearnedArp<Device>`.
- Produces, both parts, with `Config` and `Validity` their policy's:

```cpp
Part(loop::ShardQueue<Device>& owner, const Ipv4Config& config, const Config& neighbours, Ipv4Counters& counters);
void begin_burst() noexcept;
void receive(Packet& packet, core::TimePoint now) noexcept;
[[nodiscard]] bool may_reach(wire::Ipv4Address hop) const noexcept;
[[nodiscard]] std::expected<wire::MacAddress, SendError> mac_of(wire::Ipv4Address hop, core::TimePoint now) noexcept;
[[nodiscard]] bool resolves_any() const noexcept;
[[nodiscard]] Validity validity(std::optional<wire::Ipv4Address> hop, core::TimePoint now) const noexcept;
[[nodiscard]] bool stale(const Validity& validity, core::TimePoint now) const noexcept;
```

  Their answers are the table in "Read This First". `StaticArp` validates its entries and the gateway's in its constructor, with the conditions `Ipv4::validated` has today. `LearnedArp` has, beside these, `learn`, `apply_resolution`, `resolved` and `generation`, as `detail::Arp` has them. `Ipv4::resolve` is `mac_of` with the error dropped.
- Produces, `detail/ipv4_arp_frames.hpp`, free functions both parts call (plan's call: functions, not a class): one that parses an ARP frame and applies the checks that ask no table (malformed, a sender that claims our address), counting each; one that turns a request for our address into its reply in the same packet and transmits it.
- Produces, `detail/ipv4_routing.hpp`: `[[nodiscard]] constexpr bool is_unicast_host(wire::Ipv4Address address, const wire::Ipv4Subnet& subnet) noexcept;`, which `Ipv4::validated` and `StaticArp` both use.
- Produces, `Output<Device, ArpT>` and `Input<Device, ArpT>`. `Output` asks the route, then `mac_of`, and counts `send_no_route` or `send_unresolved` by the error it was given, so a send to a static hop searches the table once.
- Produces, `ArpCache`: `ArpCacheConfig` without `learning`; `Lookup` without `permanent`; `Taught` with `Updated`, `Created`, `Unknown` and `Full`; a constructor that takes the configuration alone; no `is_static`.

- [ ] **Step 1: Write the failing tests**

`test_net_neighbours.cpp`, static assertions: `std::is_empty_v<net::StaticNeighbours::Validity>`; `sizeof(StaticIp::Prebuilt) == StaticIp::Prebuilt::size`; `sizeof(StaticIp::Prebuilt) < sizeof(LearnedIp::Prebuilt)`.

`test_net_arp_cache.cpp`: `WithLearningOffTheTableIsNeverUsed` and `AStaticAddressIsNeitherSeededNorUpdated` go; `ABadConfigThrows` loses its rows about learning off; the rest build the cache from its configuration alone.

- [ ] **Step 2: Run them to see them fail**

Run: `cmake --build --preset debug --target Aloe.Tests.Unit.Net`
Expected: FAIL to compile: the static brick's validity is not empty, and `ArpCache` still takes static entries.

- [ ] **Step 3: Implement the two parts, the shared frame handling and the learned-only cache; delete the mixed part and the settings header**

- [ ] **Step 4: Check that nothing in `net` tests the mode**

Run: `grep -rnE 'arp_learning|static_arp|permanent|kept_out|is_static|Taught::(Off|Static|Conflict)|if constexpr' common/net`
Expected: no line.

Run: `grep -rnE '::learns|bool learns|learns_neighbours' common/net`
Expected: the two policies' constants, the concept, the definition of `learns_neighbours`, and the requires-clauses of `Ipv4`'s five learning members.

- [ ] **Step 5: Run everything**

Run: `cmake --build --preset debug && ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS. Every test of Task 2 passes unchanged; `AGroupDestinationNeedsNoNeighbour` and `AStaticStackAndALearningStackTalk` among them.

- [ ] **Step 6: Commit**

```bash
git add -A common tests
git commit -m "refactor(net): a static part and a learning part, with nothing of each other"
```

---

## Task 4: TCP compiles the ARP poll only over a brick that learns

Spec: "What a static stack no longer compiles"; "Delivery", step 4.

No test fails before this task. A static stack already behaves this way, since its brick never answers `Unresolved` and its template is never stale. The task removes code from the static instantiation; its pin is that every suite still passes, and the reviewer reads the sites.

**Files:**
- Modify: `common/tcp/stack/tcp_fwd.hpp`, `common/tcp/stack/detail/transmitter.hpp`, `ack_processor.hpp`
- Test: `tests/unit_tests/common/tcp/test_tcp_handshake.cpp`

**Interfaces:**
- Consumes: `Ipv4::learns_neighbours` from Task 2.
- Produces, `tcp::IsIp`: `{ Ip::learns_neighbours } -> std::convertible_to<bool>;`.
- Produces, `Transmitter`:

```cpp
/// The ARP poll holds this connection's timer: its first send found no next hop. Never, over a brick that does not learn.
[[nodiscard]] bool awaiting_next_hop(const ControlBlock& block) const noexcept;
```

  `AckProcessor::update_probing`, `AckProcessor::send_unsent` and the test after an RTO's resend call it where they compare `timer_kind` with `TimerKind::ArpPoll`. Over a brick whose constant is false it is a constant no, `transmit_entry` does not arm the poll, and `arm_poll` and `on_arp_poll` are not instantiated; `on_timer`'s case for `TimerKind::ArpPoll` stays in the switch and cannot be reached.

- [ ] **Step 1: Write the test that pins the static stack's behaviour**

`test_tcp_handshake.cpp`, on `TcpHandshakeStatic`:

| Test | Does | Expects |
|---|---|---|
| `ASegmentLeavesWithTheFirstTemplateLongAfterALearnedEntryWouldExpire` | `open_passive(peer_)`, then ten minutes in steps of one second, then a write of 100 bytes | the segment leaves to `harness_mac`; `ip_.counters().arp_requests_sent == 0`; no timer was armed during the wait |

- [ ] **Step 2: Run it**

Run: `cmake --build --preset debug && ctest --preset debug -R 'Unit\.Tcp'`
Expected: PASS already; it guards the change.

- [ ] **Step 3: Add the constant to the concept, write the predicate, and compile the poll only when the brick learns**

- [ ] **Step 4: Check where the mode is read**

Run: `grep -rn 'learns_neighbours' common`
Expected: its definition in `net`; `tcp_fwd.hpp`; the `Transmitter`'s predicate, arming and handler; `tcp_runtime_stack.hpp`. No line in `ack_processor.hpp`.

- [ ] **Step 5: Run everything**

Run: `cmake --build --preset debug && ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS; the suites of the poll on the learning brick (`TcpRefusingNextHopGone` and the handshake's waits for ARP) unchanged.

- [ ] **Step 6: Commit**

```bash
git add common tests
git commit -m "feat(tcp): the ARP poll is compiled only over a brick that learns"
```

---

## Task 5: Every script runs over both bricks

Spec: "Who changes" (the scenario harness), "Testing" (TCP over the static brick); "Delivery", step 5.

**Files:**
- Modify: `fixtures/scenario/run/harness.{hpp,cpp}`, `runner.{hpp,cpp}`, `tests/unit_tests/scenarios/scenario_main.cpp`
- Test: `tests/unit_tests/fixtures/scenario/test_harness.cpp`

**Interfaces:**
- Produces: `template <typename CongestionControl, net::IsNeighbours NeighboursT> class BasicHarness`, with `Ip = net::Ipv4<fabric::Port, NeighboursT>`. The static harness names the peer in its table and seeds nothing; the learning one seeds it and reads `HarnessConfig::arp_lifetime`, as today.
- Produces: `Harness` and `NoCongestionHarness` stay the learning instantiations; `StaticHarness = BasicHarness<tcp::NewReno, net::StaticNeighbours>` and `StaticNoCongestionHarness`; `StaticRunner` and `StaticNoCongestionRunner` beside `Runner` and `NoCongestionRunner`; four explicit instantiations of each template.
- Produces, `scenario_main.cpp`: a script is registered per policy its `--congestion` line allows, per neighbour mode and per checksum mode, named `<path>/<policy>/<Static|Learned>/<NoOffloads|Checksums>`.

- [ ] **Step 1: Write the failing test**

`test_harness.cpp`:

| Test | Does | Expects |
|---|---|---|
| `TheStaticHarnessNamesThePeerInItsTable` | builds `StaticHarness`, listens, injects the peer's SYN, flushes | one SYN-ACK to `peer_mac`; `arp_requests_sent == 0`; `send_unresolved == 0` |

- [ ] **Step 2: Run it to see it fail**

Run: `cmake --build --preset debug`
Expected: FAIL to compile, `StaticHarness` undeclared.

- [ ] **Step 3: Implement the second parameter, the aliases, the instantiations and the registration**

- [ ] **Step 4: Run everything**

Run: `cmake --build --preset debug && ctest --preset debug`, the scripts binary, both check scripts, then `asan` and `tsan`.
Expected: PASS. The scripts binary runs twice the baseline's count, and no script changed.

- [ ] **Step 5: Commit**

```bash
git add fixtures tests
git commit -m "feat(scenario): every script runs over the static brick and the learning one"
```

---

## Task 6: The build option

Spec: "The build option"; "Delivery", step 6.

**Files:**
- Modify: `cmake/features.cmake`, `common/net/ipv4/stack/ipv4_neighbours.hpp`, `tests/unit_tests/common/net/CMakeLists.txt`
- Test: `tests/unit_tests/common/net/test_net_neighbours.cpp`

**Interfaces:**
- Produces: `option(USE_STATIC_ARP "net::Ipv4's default neighbour policy is the static table; OFF: learned on the wire" ON)`, which adds `ALOE_USE_STATIC_ARP` for every target, beside `USE_TSC_CLOCK`.
- Produces: `net::Neighbours` is `StaticNeighbours` when `ALOE_USE_STATIC_ARP` is defined and `LearnedNeighbours` otherwise.
- Produces: the net test target is given `ALOE_EXPECTED_STATIC_ARP=$<BOOL:${USE_STATIC_ARP}>`.

- [ ] **Step 1: Write the failing test**

| Test | Does | Expects |
|---|---|---|
| `TheDefaultIsTheOneTheBuildChose` | compares `net::Neighbours` with each policy | it is `StaticNeighbours` exactly when `ALOE_EXPECTED_STATIC_ARP != 0`, and `LearnedNeighbours` otherwise |

- [ ] **Step 2: Run it to see it fail**

Run: `cmake --build --preset debug --target Aloe.Tests.Unit.Net`
Expected: FAIL to compile, `ALOE_EXPECTED_STATIC_ARP` undeclared.

- [ ] **Step 3: Add the option, the alias and the test's definition**

- [ ] **Step 4: Check that nothing relies on the default**

Run: `cmake --preset debug -DDO_BENCHMARKS=ON -DUSE_STATIC_ARP=OFF && cmake --build --preset debug && ctest --preset debug`, and the scripts binary.
Expected: PASS with the same counts. A failure names code that used `net::Ipv4<Device>` or `runtime::TcpStack<Device>` without its policy: name the policy there.

Run: `cmake --preset debug -DDO_BENCHMARKS=ON -DUSE_STATIC_ARP=ON && cmake --build --preset debug && ctest --preset debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add cmake common tests
git commit -m "build: USE_STATIC_ARP picks the default neighbour policy"
```

---

## Task 7: Documentation

Spec: "Documentation".

**Files:**
- Modify: `docs/architecture/net.md`, `tcp.md`, `runtime.md`, `overview.md`, `scenario.md`, `docs/guides/getting-started.md`, `docs/roadmap.md`, `README.md`, `AGENTS.md`, `docs/superpowers/specs/2026-11-28-hardening-design.md`

- [ ] **Step 1: Rewrite the pages that describe one brick with a switch**

| Page | What changes |
|---|---|
| `net.md` | "Key types": the two policies, the default alias and the option. "Usage": a sample that names its policy. "Configuration": three tables, `Ipv4Config`, `StaticNeighbours::Config` and `LearnedNeighbours::Config`, with the defaults and refusals of "Global Constraints". "Design notes": why two parts and no shared table; the mixed deployment is gone, and a learning deployment that wants a neighbour from the start seeds it; which counters each brick never moves. |
| `tcp.md`, `runtime.md` | What a stack over a static brick does not have: the poll, a stale template, the sink and the forwards. `TcpStack`'s third parameter. The departures that named `arp_learning` name the policy. |
| `overview.md` | The neighbour policy as a design decision, beside congestion control's: a type parameter, and why not a build-wide flag. |
| `scenario.md` | Every script runs over both bricks; the name's new component. |
| `getting-started.md` | `USE_STATIC_ARP` in the list of options; the examples' command lines, with `--static` and `--learn-arp` exclusive. |
| `README.md`, `roadmap.md` | The lines that describe ARP as a switch. |
| `AGENTS.md` | The layout row for `net`. The traps that name `arp_learning`, `static_arp`, `learn` answering `Off` and `Ipv4Config` holding a vector are rewritten for the policies; a new trap for the member alias (`NeighbourPolicy`, not `Neighbours`), and one for a static brick built from `stack_config()` with no entry for the gateway. |
| `2026-11-28-hardening-design.md` | An "Amended on 2026-11-29" section at its top: the structure of its "Neighbours" section is replaced by the neighbour-policies design, and its rules stand. |

- [ ] **Step 2: Check the pages against the code**

Run: `grep -rnE 'arp_learning|static_arp|arp_capacity|arp_reachable|arp_expire|arp_request_interval' docs README.md AGENTS.md --include='*.md' | grep -v docs/superpowers`
Expected: no line.

- [ ] **Step 3: Commit**

```bash
git add docs README.md AGENTS.md
git add -f docs/superpowers/specs/2026-11-28-hardening-design.md
git commit -m "docs: neighbours as a compile-time policy of the IP brick"
```

---

## Task 8: The gates

Spec: "Verification"; "Delivery".

- [ ] **Step 1: The four presets and the checks**

Run: `cmake --build --preset debug && ctest --preset debug`; the same for `asan` and `tsan`; `cmake --build --preset gcc-debug --clean-first && ctest --preset gcc-debug`; `./scripts/check-format.sh && ./scripts/check-includes.sh`.
Expected: PASS everywhere. `Levels.RuntimeTickCrossCore` and `RuntimeTickFullSegment` fail about once in fifteen runs on a loaded machine with `pure_acks_seen` 1 (`AGENTS.md`); run the test again before suspecting the change.

- [ ] **Step 2: The greps of Tasks 3 and 4, once more, on the branch's head**

- [ ] **Step 3: The tick path**

Rerun `tick_to_trade` as "The baseline commands" of `docs/benchmarks/tick-to-trade.md` state, in `release` on hugepages, at both levels, against the branch at 28e12db. Record the run on that page under a heading of its own and commit the result file beside the others.
Expected: no difference above run-to-run noise at a 64-byte tick. If the machine cannot run it, the run is owed and the pull request says so.

```bash
git add docs
git commit -m "bench(tick-to-trade): rerun after the neighbour policies"
```

- [ ] **Step 4: The whole-branch review**

Against the spec's "Goals", "Anti-goals" and "Testing". Owed to a machine with root, as before: the tap suites, which name the learning brick.

- [ ] **Step 5: The pull request, on the author's go-ahead**

A paragraph for #45's description: neighbours are a policy of the brick; what a static stack no longer compiles; the option; that both modes run in every preset.

---

## Self-Review Notes

- **Spec coverage.** "The policy and the brick": Tasks 2 and 3. "The static brick", "The learning brick": Task 2 for what each offers, Task 3 for what each holds. "The common surface": Tasks 1 and 2. "What a static stack no longer compiles": Task 1 (staleness), Task 2 (the runtime), Task 4 (the poll). "What stays shared": Global Constraints. "The build option": Task 6. "Who changes": Task 2, and Task 5 for the harness's second mode. "Testing": each bullet has its table. "Verification": Task 8, with the greps in Tasks 3 and 4 and the option's run in Task 6. "Documentation": Task 7.
- **Where the plan departs from the spec's order.** The spec's step 2 carried the two parts in the same commit as the surface, and its step 3 made the validity the policy's type. Here the validity becomes a type in Task 1, the surface lands in Task 2 over the mixed table, and the parts and the static brick's empty validity land in Task 3. The spec allows a finer cut where it is green, and its two invariants hold: the static brick never has a learning member, and the one leftover, a static template that carries an unread stamp, lives for one commit. The spec's "Delivery" was edited to this order.
- **The fixtures.** The spec says the TCP fixtures become templates. `TcpHarness` and `TcpFixture` do; `TcpHeldFixture` and `TcpRefusingFixture` stay over the learning brick, since no static suite uses them.
- **Task 4 has no failing test first.** Stated in the task; nothing observable distinguishes code that is unreachable from code that is not compiled.
