# Aloe C++ style

Choose the simplest design that meets today's requirements and performance goals. Keep changes
focused and leave unrelated refactoring for a separate change. Follow nearby code for idioms
and use [clang-format](.clang-format) and [clang-tidy](.clang-tidy) for mechanical checks.

## Performance and maintainability

**When both implementations are correct, prefer the faster one even if it is less elegant.**
The more complexity it adds, the larger the measured gain must be to justify it.

Compare repeated runs of the relevant [benchmark](docs/benchmarks/) on the same machine and
workload. Check tail latency as well as the median. If the difference is within run-to-run
noise, choose the simpler code.

Weigh the cost against the latency budget and how often the path runs. For example, an extra
10 ns per tick can be worth paying if a rewrite makes TCP state transitions substantially
easier to verify and maintain. Record the measurements and the trade-off in the PR.

## DRY and SOLID in Aloe

An abstraction should protect an invariant, simplify callers or make behavior easier to test.

- **DRY.** Share a rule when a fix must apply everywhere. Keep similar functions separate when
  they can evolve independently. Reconsider sharing when a third copy appears. Derive test
  expectations separately so a bug cannot make both sides agree.
- **Single responsibility.** Keep a state transition and the data it protects together.
  Split a class when unrelated changes keep touching it. Define its members in the class or
  its one source file. Avoid spreading a class across headers.
- **Open/closed.** Introduce a policy when callers need different behavior. Adding a congestion
  control algorithm should leave packet parsing and connection lifetime alone.
- **Liskov substitution.** A concept checks which operations a type exposes. Use the shared
  conformance suite to verify that every backend honors the same ownership, failure and
  progress guarantees.
- **Interface segregation.** Require only the operations a caller uses. Keep optional capabilities
  separate so a static neighbour table need never implement ARP learning.
- **Dependency inversion.** Use concepts at module boundaries and concrete types where they
  suffice. Keep backend details in the backend and scheduling in the runtime. Prefer compile-time
  policies where calls must inline.

## Ownership and failure

- Prefer values. Use `std::unique_ptr<T>` for owned heap storage, `T&` for a fixed non-null borrow,
  and `std::reference_wrapper<T>` if the borrower must stay assignable. Use `T*` for optional or
  late-bound links and pointer identity. Give stack state a single owner. Do not use `std::shared_ptr`.
- Make lifetime and invalidation clear for spans, callbacks, operation states and coroutines.
  Document who owns a packet after a refusal, when a loan ends and whether an operation can
  complete inline. Capture by reference only when the object outlives the work.
- Keep the packet path bounded. Preallocate storage, pass in the tick timestamp and keep locks
  and logging off the hot path. Measure changes that add work per packet.
- Use `std::expected<T, E>` for fallible hot-path operations and exceptions for setup and cold paths.
  Preserve partial progress and distinguish retryable failures from terminal ones. Use `noexcept`
  only when the entire call chain supports it. Reserve `std::unreachable()` for proven invariants.
- Use `[[nodiscard]]` on queries, factories and results a caller must handle. Validate external
  inputs at the boundary. Assert internal invariants and test failure paths as well as success.

## Modules and interfaces

- Use `aloe::<module>`, `aloe::testing` for test helpers and `aloe::benchmarks` for benchmarks.
  Declare nothing directly in `aloe`. Qualify other modules' names.
  Put implementation details in the module's `detail` namespace.
- Prefer concepts to SFINAE. Check a concrete type's conformance with `static_assert` in its header,
  or at the first real instantiation for templates. Keep negative cases and fakes in tests.
- Access senders, receivers and schedulers through `execution::ex`, tasks through `execution::task<T>`
  and scheduler bindings through `execution::TaskEnvironment`. Only
  [execution.hpp](common/execution/execution/execution.hpp) names `stdexec::` or `exec::`.
  Use `log::logger(name)` and `log::Logger`. Only [log.hpp](common/log/log/log.hpp) names `quill::`.
- Keep execution and logging out of brick and device headers. Public headers define no macros.
  Isolate platform checks in the implementation, with a fallback at the same boundary.
  Use `ALOE_*` for build flags and `ALOE_<MODULE>_*` for private macros.

## Include Organization

- Start headers with `#pragma once`. Include dependencies at the top without cycles.
  A module's extensionless `export/aloe/<module>` umbrella lists its public headers.
- A source file includes its matching header first as `"name.hpp"`. Only this include uses quotes.
- Within a module use `<name.hpp>`. Keep basenames unique across modules. A detail-only header
  lives under its owner's `detail/` directory and is included as `<detail/name.hpp>`.
- Cross module boundaries through `<aloe/module>`. A module never includes its own umbrella.
  Tests, examples and benchmarks use umbrellas and include their own helpers by basename.
  [check-includes.sh](scripts/check-includes.sh) enforces these rules.

## Local conventions

- Use `PascalCase` for types, template type parameters and enum values, `snake_case` for
  functions, variables and files, and a trailing `_` for private data members.
  Use `Is*` for type concepts and `Has*` for capabilities.
- Prefer brace initialization, explicit single-argument constructors and `constexpr` where possible.
  Use `consteval` only when evaluation must happen at compile time.
- In definitions mark read-only value parameters `const`. Omit top-level `const` in declarations,
  on values moved into storage and on writable spans. Use `std::span<const T>` for read-only elements.
- Document public contracts with Doxygen. Explain a surprising constraint, protocol deviation
  or trade-off where it matters. Keep syntax examples in working code and [guides](docs/guides/).
