#pragma once

#include <aloe/core>
#include <aloe/stream>
#include <aloe/tcp>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <tuple>
#include <utility>

#include <stream_wait.hpp>

namespace aloe::runtime {

    /// A persistent handler consumes this prefix. Only a full span with again set keeps the reader armed.
    struct ReceiveAction {
        std::size_t consumed = 0;
        bool again           = true;
    };

    /// A short consumption means the handler needs this much send credit before another turn.
    struct RetryWhenWritable {
        std::size_t bytes = 1;
    };

    template <typename Stack>
    class Stream;

}  // namespace aloe::runtime

// The policies of the stream senders, one per kind of wait; the operation state that drives them is in
// stream_senders.hpp, and Streams builds its accept and connect senders from the last two.
namespace aloe::runtime::detail {

    template <typename Op>
    using Stack_of = Op::StackType;

    /// Both the wake pass and a wait started before that pass see the same terminal result.
    [[nodiscard]] constexpr std::optional<stream::Error> terminal_error(const stream::Events events) noexcept {
        const auto event = events.terminal_event();
        if (!event) {
            return std::nullopt;
        }
        switch (*event) {
            case stream::Event::Closed:
                return stream::Error::Closed;
            case stream::Event::Reset:
                return stream::Error::Reset;
            case stream::Event::TimedOut:
                return stream::Error::TimedOut;
            case stream::Event::NeighbourUnresolved:
                return stream::Error::NeighbourUnresolved;
            case stream::Event::Unreachable:
                return stream::Error::Unreachable;
            default:
                std::unreachable();  // terminal_event() excludes all progress events
        }
    }

    /**
     * The policies: what a sender checks when it starts, what it does when woken, and how it turns the
     * saved outcome into its value. `begin` returns an outcome to complete with at once, or nothing
     * to park. `resume` returns true when a woken operation completes, false when it parked again.
     */
    struct ReadablePolicy {
        using Result               = std::expected<std::size_t, stream::Error>;
        static constexpr auto kind = WaitKind::Readable;

        template <typename Op>
        [[nodiscard]] static std::optional<WaitOutcome> begin(Op& op) noexcept {
            const auto& c = op.owner->tcp().connection(op.index);
            if (const auto available = c.unread().size_bytes(); available >= op.threshold) {
                return WaitOutcome{.value = available};
            }
            if (const auto error = op.owner->terminal(op.index)) {
                return WaitOutcome{.error = *error == stream::Error::Closed ? stream::Error::PeerClosed : *error};
            }
            if (c.peer_closed()) {
                return WaitOutcome{.error = stream::Error::PeerClosed};
            }
            return std::nullopt;
        }

        template <typename Op>
        [[nodiscard]] static bool resume(Op&) noexcept {
            return true;
        }

        template <typename Op>
        [[nodiscard]] static Result result(const Op& op) noexcept {
            if (op.outcome.error) {
                return std::unexpected{*op.outcome.error};
            }
            return op.outcome.value;
        }
    };

    /// Build the borrowed view at completion, never while its wake is waiting in the ready queue.
    template <typename Stack>
    struct ReadPolicy : ReadablePolicy {
        using View   = Stack::ConnectionType::View;
        using Result = std::expected<View, stream::Error>;

        template <typename Op>
        [[nodiscard]] static Result result(const Op& op) noexcept {
            if (op.outcome.error == stream::Error::PeerClosed) {
                return View{};
            }
            if (op.outcome.error) {
                return std::unexpected{*op.outcome.error};
            }
            return op.owner->tcp().connection(op.index).unread();
        }
    };

    /// The handler lives in the operation, never in a connection. A direct offer consumes during TCP input.
    /// An already buffered chunk, including a reassembly result, is visited from start or from the run queue.
    template <typename Handler, bool Persistent = false>
    struct ReceivePolicy {
        using Result               = ReadablePolicy::Result;
        static constexpr auto kind = WaitKind::Readable;

        Handler handler;

        template <typename Op>
        [[nodiscard]] static std::optional<WaitOutcome> begin(Op& op) noexcept {
            if constexpr (!Persistent) {
                if (const auto now = ReadablePolicy::begin(op)) {
                    if (now->error) {
                        return now;
                    }
                    op.owner->begin_inline(op);
                    std::ignore = buffered(op);
                    return op.outcome;
                }
            }
            return std::nullopt;
        }

        /// Visit an existing backlog after installing the stop callback. A persistent operation can
        /// outlive this visit. Give the shard a chance to run other tasks between buffered chunks.
        template <typename Op>
            requires Persistent
        static void after_park(Op& op) noexcept {
            if (op.phase == StreamWait::Phase::Parked) {
                if (const auto now = ReadablePolicy::begin(op)) {
                    op.owner->queue(op, *now);
                }
            }
        }

        template <typename Op>
        [[nodiscard]] static bool resume(Op& op) noexcept {
            // Only a readable wake resumes here. The level can change before this turn.
            if (const auto now = ReadablePolicy::begin(op)) {
                if (now->error) {
                    op.outcome = *now;
                    return true;
                }
                if (!buffered(op)) {
                    return true;
                }
                if (const auto next = ReadablePolicy::begin(op)) {
                    if (next->error) {
                        op.outcome = *next;
                        return true;
                    }
                    op.owner->queue(op, *next);
                    return false;
                }
            }
            op.owner->park(op);
            return false;
        }

        template <typename Op>
        [[nodiscard]] static Result result(const Op& op) noexcept {
            return ReadablePolicy::result(op);
        }

        template <typename Op>
        static std::size_t direct(StreamWait& wait, const std::span<const std::byte> bytes) noexcept {
            auto& op          = static_cast<Op&>(wait);
            const auto action = visit(op, bytes);
            // Full persistent offers leave the wait parked without a queue push or phase write.
            if (!action.again) {
                op.owner->finish_direct(op, action.consumed);
            }
            return action.consumed;
        }

    private:
        template <typename Op>
        static ReceiveAction visit(Op& op, const std::span<const std::byte> bytes) noexcept {
            auto& c = op.owner->tcp().connection(op.index);
            ReceiveAction action;
            if constexpr (Persistent) {
                action = std::invoke(op.policy.handler, c, std::span{bytes});
            } else {
                action = {.consumed = std::invoke(op.policy.handler, c, std::span{bytes}), .again = false};
            }
            assert(action.consumed <= bytes.size() && "receive consumed more than offered");
            if (action.consumed != bytes.size()) {
                action.again = false;
                if (action.consumed > bytes.size()) {
                    action.consumed = 0;
                }
            }
            return action;
        }

        template <typename Op>
        static bool buffered(Op& op) noexcept {
            auto& c           = op.owner->tcp().connection(op.index);
            const auto action = visit(op, c.unread().front());
            // Release unlinks this wait even for an inline offer. A plain stop keeps it
            // linked, so the prefix still counts. Never consume on a replacement connection.
            if (!op.active || !c.owned()) {
                op.outcome = {.stopped = true};
                return false;
            }
            // A stop cannot undo a committed reply or the handler's consumption.
            if (action.consumed != 0) {
                c.consume(action.consumed);
            }
            op.outcome.value = action.consumed;
            return action.again && !op.outcome.stopped && !op.outcome.error;
        }
    };

    struct WritablePolicy {
        using Result               = std::expected<std::size_t, stream::Error>;
        static constexpr auto kind = WaitKind::Writable;

        template <typename Op>
        [[nodiscard]] static std::optional<WaitOutcome> begin(Op& op) noexcept {
            const auto& c = op.owner->tcp().connection(op.index);
            assert(op.threshold <= c.payload_mss() && "writable(n): n is at most the MSS");
            if (const auto error = op.owner->terminal(op.index)) {
                return WaitOutcome{.error = *error};
            }
            if (const auto available = c.writable_bytes(); available >= op.threshold) {
                return WaitOutcome{.value = available};
            }
            return std::nullopt;
        }

        template <typename Op>
        [[nodiscard]] static bool resume(Op&) noexcept {
            return true;
        }

        template <typename Op>
        [[nodiscard]] static Result result(const Op& op) noexcept {
            if (op.outcome.error) {
                return std::unexpected{*op.outcome.error};
            }
            return op.outcome.value;
        }
    };

    struct AckedPolicy {
        using Result               = std::expected<void, stream::Error>;
        static constexpr auto kind = WaitKind::Acked;

        template <typename Op>
        [[nodiscard]] static std::optional<WaitOutcome> begin(Op& op) noexcept {
            const auto& c  = op.owner->tcp().connection(op.index);
            using Sequence = Stack_of<Op>::Sequence;
            if (!c.acknowledged().before(Sequence{static_cast<std::uint32_t>(op.threshold)})) {
                return WaitOutcome{};
            }
            if (const auto error = op.owner->terminal(op.index)) {
                return WaitOutcome{.error = *error};
            }
            return std::nullopt;
        }

        template <typename Op>
        [[nodiscard]] static bool resume(Op&) noexcept {
            return true;
        }

        template <typename Op>
        [[nodiscard]] static Result result(const Op& op) noexcept {
            if (op.outcome.error) {
                return std::unexpected{*op.outcome.error};
            }
            return {};
        }
    };

    /// `closed()`, and `close()` when `close_first`: initiate a write shutdown, then wait.
    struct ClosedPolicy {
        using Result               = std::expected<void, stream::Error>;
        static constexpr auto kind = WaitKind::Closed;

        bool close_first = false;

        template <typename Op>
        [[nodiscard]] std::optional<WaitOutcome> begin(Op& op) const noexcept {
            auto& c = op.owner->tcp().connection(op.index);
            if (close_first) {
                c.shutdown_write();
            }
            // A timer can end the connection in run_once before the wake pass drains its flags.
            const auto terminal =
                op.owner->terminal(op.index).or_else([&c] noexcept { return terminal_error(c.events()); });
            if (!terminal) {
                return std::nullopt;
            }
            if (*terminal == stream::Error::Closed) {
                return WaitOutcome{};
            }
            return WaitOutcome{.error = *terminal};
        }

        template <typename Op>
        [[nodiscard]] static bool resume(Op&) noexcept {
            return true;
        }

        template <typename Op>
        [[nodiscard]] static Result result(const Op& op) noexcept {
            if (op.outcome.error) {
                return std::unexpected{*op.outcome.error};
            }
            return {};
        }
    };

    /// `send(bytes)`: commits what it can, parks on Writable for the rest, keeps the caller's span until done.
    struct SendPolicy {
        using Result               = std::expected<std::size_t, stream::Error>;
        static constexpr auto kind = WaitKind::Writable;

        std::span<const std::byte> bytes{};
        std::size_t accepted = 0;

        template <typename Op>
        [[nodiscard]] std::optional<WaitOutcome> begin(Op& op) noexcept {
            op.threshold = 1;
            return advance(op);
        }

        template <typename Op>
        [[nodiscard]] bool resume(Op& op) noexcept {
            if (op.outcome.stopped || op.outcome.error) {
                return true;
            }
            const std::optional<WaitOutcome> done = advance(op);
            if (!done) {
                op.owner->park(op);  // a refused retry, or more to send: park again with the same stop callback
                return false;
            }
            op.outcome = *done;
            return true;
        }

        template <typename Op>
        [[nodiscard]] std::optional<WaitOutcome> advance(Op& op) noexcept {
            auto& c = op.owner->tcp().connection(op.index);
            if (const auto error = op.owner->terminal(op.index)) {
                return WaitOutcome{.error = *error};
            }
            accepted += stream::try_send(c, bytes.subspan(accepted));
            if (accepted == bytes.size()) {
                return WaitOutcome{.value = accepted};
            }
            return std::nullopt;  // a refused prepare or commit, or no credit: wait for the hint, never retry inline
        }

        template <typename Op>
        [[nodiscard]] static Result result(const Op& op) noexcept {
            if (op.outcome.error) {
                return std::unexpected{*op.outcome.error};
            }
            return op.outcome.value;
        }
    };

    [[nodiscard]] constexpr stream::Error to_error(const tcp::ConnectError error) noexcept {
        switch (error) {
            case tcp::ConnectError::TableFull:
                return stream::Error::TableFull;
            case tcp::ConnectError::NoPort:
                return stream::Error::NoPort;
            case tcp::ConnectError::Unplaceable:
                return stream::Error::Unplaceable;
            default:
                return stream::Error::NoRoute;
        }
    }

    /// `connect(peer)`: opens on start and owns the pending connection until it hands it over.
    struct ConnectPolicy {
        template <typename Stack>
        using ResultFor            = std::expected<Stream<Stack>, stream::Error>;
        static constexpr auto kind = WaitKind::Connected;

        tcp::Endpoint peer{};
        std::optional<core::TimePoint> deadline{};  ///< Arms the slot's timer once the connection has a slot.
        bool opened = false;  ///< A SynSent connection this operation owns until it hands it over.

        template <typename Op>
        [[nodiscard]] std::optional<WaitOutcome> begin(Op& op) noexcept {
            const auto now = op.owner->context().now();
            if (deadline && *deadline <= now) {
                return WaitOutcome{.error = stream::Error::DeadlineExceeded};
            }
            const auto connected = op.owner->tcp().connect(peer, now);
            if (!connected) {
                return WaitOutcome{.error = to_error(connected.error())};
            }
            op.index      = (*connected)->index();
            op.generation = op.owner->slot_generation(op.index);
            opened        = true;
            if (deadline) {
                op.owner->deadline(op.index, *deadline);
            }
            return std::nullopt;
        }

        template <typename Op>
        [[nodiscard]] static bool resume(Op&) noexcept {
            return true;
        }

        /// A stopped or failed open releases the connection it still owns; a handed-over one is the stream's.
        template <typename Op>
        void abandon(Op& op) noexcept {
            // Indexed release can free and reuse the slot before this stopped completion runs.
            if (std::exchange(opened, false) && op.generation == op.owner->slot_generation(op.index)) {
                op.owner->release(op.index);
            }
        }
    };

    /// `accept(port)`: the listener's backlog first, else parks on the listener.
    struct AcceptPolicy {
        template <typename Stack>
        using ResultFor            = std::expected<Stream<Stack>, stream::Error>;
        static constexpr auto kind = WaitKind::Accept;

        std::uint16_t port = 0;

        template <typename Op>
        [[nodiscard]] std::optional<WaitOutcome> begin(Op& op) const noexcept {
            op.index = port;
            if (const auto listening = op.owner->ensure_listener(port); !listening) {
                return WaitOutcome{.error = listening.error()};
            }
            if (const auto ready = op.owner->take_backlog(port)) {
                return WaitOutcome{.value = *ready};
            }
            return std::nullopt;
        }

        template <typename Op>
        [[nodiscard]] static bool resume(Op&) noexcept {
            return true;
        }

        /// A connection taken from the backlog but never handed over goes back to the brick.
        template <typename Op>
        void abandon(Op& op) noexcept {
            core::force_non_static(this);
            if (op.phase == StreamWait::Phase::ResumeQueued && !op.outcome.error && !op.outcome.stopped) {
                op.owner->release(static_cast<std::uint32_t>(op.outcome.value));
            }
        }
    };

}  // namespace aloe::runtime::detail
