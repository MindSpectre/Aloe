# Aloe C++ style

Follow the nearest well-tested code for local idioms. Let [clang-format](.clang-format) handle layout
and [clang-tidy](.clang-tidy) catch mechanical errors. Review the decisions those tools cannot check.

## DRY and SOLID in Aloe

- **DRY.** Give each invariant one owner. If two paths must agree on a window calculation or
  validation rule, share that rule. Derive test expectations separately so a bug cannot make
  both sides agree. Similar syntax alone is a poor reason to introduce an abstraction.
- **Single responsibility.** Keep a state transition and the data it protects together.
  Split a class when unrelated changes keep touching it. Define its members in the class or
  its one source file. Avoid spreading a class across headers.
- **Open/closed.** When behavior varies, isolate the choice behind a small policy. Adding a
  congestion-control algorithm should leave packet parsing and connection lifetime alone.
- **Liskov substitution.** A concept checks which operations a type exposes. Use the shared
  conformance suite to verify that every backend honors the same ownership, failure and
  progress guarantees.
- **Interface segregation.** Require only the operations a caller uses. Keep optional capabilities
  separate so a static neighbour table need never implement ARP learning.
- **Dependency inversion.** Depend on the layer below through its concepts. Keep backend details
  in the backend and scheduling in the runtime. Prefer compile-time policies where calls must inline.

## Ownership, failure and performance

- Prefer values. Use `std::unique_ptr<T>` for owned heap storage, `T&` for a fixed non-null borrow,
  and `std::reference_wrapper<T>` if the borrower must stay assignable. Use `T*` for optional or
  late-bound links and pointer identity. Give stack state a single owner. Do not use `std::shared_ptr`.
- Make lifetime and invalidation clear for spans, callbacks, operation states and coroutines.
  Document who owns a packet after a refusal, when a loan ends and whether an operation can
  complete inline. Capture by reference only when the object outlives the work.
- Keep the packet path bounded. Preallocate storage, pass in the tick timestamp and keep locks
  and logging off the hot path.
  Measure changes that add work per packet with the relevant [benchmark](docs/benchmarks/).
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
