#pragma once

#include <aloe/core>
#include <aloe/stream>
#include <aloe/tcp>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include <stream_policies.hpp>
#include <streams.hpp>

namespace aloe::runtime {

    namespace detail {
        template <typename Stack, typename Policy>
        struct StreamSender;
    }  // namespace detail

    /**
     * @brief A move-only owner of one connection: the synchronous stream members, the senders that
     * wait for its events, and `release` in the destructor so a task that returns for any reason
     * lets the connection go.
     *
     * The release is the brick's: a stream closed before it is dropped, with nothing unread while its close is
     * under way, is left to the stack, with no RST, and its slot is freed when the connection ends. A task that
     * awaited `close()` leaves its connection in TimeWait until the wait ends, whatever is unread, or Closed when the
     * peer closed first or the close failed; one that called `shutdown_write()` and returned leaves a close under
     * way, which the stack finishes, provided nothing is unread. A task that returns with the connection still open,
     * or with bytes unread during the close, resets it and frees the slot at once; one whose connection already
     * ended frees the slot with nothing sent.
     *
     * Use `connection().try_send(bytes)` for an immediate write and `shutdown_write()` for a synchronous
     * half-close. The handle's `send` and `close` return senders. A moved-from or released handle is inert.
     */
    template <typename Stack>
    class Stream {
    public:
        using ConnectionType = Stack::ConnectionType;
        using Sequence       = Stack::Sequence;
        using View           = ConnectionType::View;

        Stream() noexcept = default;

        Stream(Streams<Stack>& owner, const std::uint32_t slot) noexcept
            : owner_{&owner},
              index_{slot} {
            owner.own(slot);
        }

        Stream(Stream&& other) noexcept
            : owner_{std::exchange(other.owner_, nullptr)},
              index_{other.index_} {
        }

        Stream& operator=(Stream&& other) noexcept {
            if (this != &other) {
                release();
                owner_ = std::exchange(other.owner_, nullptr);
                index_ = other.index_;
            }
            return *this;
        }

        Stream(const Stream&)            = delete;
        Stream& operator=(const Stream&) = delete;

        ~Stream() {
            release();
        }

        [[nodiscard]] bool valid() const noexcept {
            return owner_ != nullptr;
        }
        [[nodiscard]] std::uint32_t index() const noexcept {
            return index_;
        }
        [[nodiscard]] ConnectionType& connection() noexcept {
            return owner_->tcp().connection(index_);
        }
        [[nodiscard]] const ConnectionType& connection() const noexcept {
            return owner_->tcp().connection(index_);
        }

        [[nodiscard]] View unread() const noexcept {
            return connection().unread();
        }
        void consume(const std::size_t count) noexcept {
            connection().consume(count);
        }
        [[nodiscard]] bool peer_closed() const noexcept {
            return connection().peer_closed();
        }
        [[nodiscard]] std::size_t writable_bytes() const noexcept {
            return connection().writable_bytes();
        }
        [[nodiscard]] std::optional<std::span<std::byte>> prepare(const std::size_t count) noexcept {
            return connection().prepare(count);
        }
        [[nodiscard]] bool commit(const std::size_t count) noexcept {
            return connection().commit(count);
        }
        /// Write one complete segment in place on this shard. The span expires on return from the writer.
        template <tcp::IsPayloadWriter Writer>
        [[nodiscard]] bool try_send(const std::size_t count, Writer&& write) noexcept {
            return connection().try_send(count, std::forward<Writer>(write));
        }
        [[nodiscard]] Sequence committed() const noexcept {
            return connection().committed();
        }
        [[nodiscard]] Sequence acknowledged() const noexcept {
            return connection().acknowledged();
        }
        [[nodiscard]] std::size_t unacknowledged() const noexcept {
            return connection().unacknowledged();
        }
        [[nodiscard]] stream::Events events() const noexcept {
            return connection().events();
        }
        [[nodiscard]] tcp::State state() const noexcept {
            return connection().state();
        }
        [[nodiscard]] tcp::Endpoint local() const noexcept {
            return connection().local();
        }
        [[nodiscard]] tcp::Endpoint remote() const noexcept {
            return connection().remote();
        }
        [[nodiscard]] std::uint16_t payload_mss() const noexcept {
            return connection().payload_mss();
        }
        /// Stop accepting writes and queue a FIN. The stream stays readable.
        void shutdown_write() noexcept {
            connection().shutdown_write();
        }

        /// `unread().size_bytes() >= count`, the bytes; `PeerClosed` with fewer; `Reset`, `TimedOut`,
        /// `NeighbourUnresolved`, `Unreachable`.
        [[nodiscard]] detail::StreamSender<Stack, detail::ReadablePolicy> readable(const std::size_t count) noexcept {
            return {owner_, index_, count, {}};
        }
        /// Run handler(connection, bytes) once on the next contiguous span. It may reply synchronously
        /// and returns the consumed prefix length. Only the count crosses the suspension point.
        /// Shares the read slot with readable(). The span expires when the handler returns.
        template <typename Handler>
            requires std::is_nothrow_invocable_v<std::decay_t<Handler>&, ConnectionType&, std::span<const std::byte>> &&
                     std::same_as<
                         std::invoke_result_t<std::decay_t<Handler>&, ConnectionType&, std::span<const std::byte>>,
                         std::size_t> &&
                     std::is_nothrow_move_constructible_v<std::decay_t<Handler>>
        [[nodiscard]] auto
        receive(Handler&& handler) noexcept(std::is_nothrow_constructible_v<std::decay_t<Handler>, Handler&&>) {
            using Policy = detail::ReceivePolicy<std::decay_t<Handler>>;
            return detail::StreamSender<Stack, Policy>{owner_, index_, 1, Policy{std::forward<Handler>(handler)}};
        }

        /// Stay armed across full spans until the handler stops or leaves a suffix. Returns the final
        /// offer's consumed count. Shares one read slot with receive() and readable().
        template <typename Handler>
            requires std::is_nothrow_invocable_v<std::decay_t<Handler>&, ConnectionType&, std::span<const std::byte>> &&
                     std::same_as<
                         std::invoke_result_t<std::decay_t<Handler>&, ConnectionType&, std::span<const std::byte>>,
                         ReceiveAction> &&
                     std::is_nothrow_move_constructible_v<std::decay_t<Handler>>
        [[nodiscard]] auto
        receive_each(Handler&& handler) noexcept(std::is_nothrow_constructible_v<std::decay_t<Handler>, Handler&&>) {
            using Policy = detail::ReceivePolicy<std::decay_t<Handler>, true>;
            return detail::StreamSender<Stack, Policy>{owner_, index_, 1, Policy{std::forward<Handler>(handler)}};
        }

        /// Wait for at least `count` bytes of credit. The threshold must fit in `payload_mss()`.
        [[nodiscard]] detail::StreamSender<Stack, detail::WritablePolicy> writable(const std::size_t count) noexcept {
            return {owner_, index_, count, {}};
        }
        /// `acknowledged()` reaches `sequence`.
        [[nodiscard]] detail::StreamSender<Stack, detail::AckedPolicy> acked(const Sequence sequence) noexcept {
            return {owner_, index_, sequence.value, {}};
        }
        /// A normal `Closed`; `Reset`, `TimedOut`, `NeighbourUnresolved`, `Unreachable`.
        [[nodiscard]] detail::StreamSender<Stack, detail::ClosedPolicy> closed() noexcept {
            return {owner_, index_, 0, {.close_first = false}};
        }
        /// Commits all of `bytes`, parking on writable between segments; `bytes` must outlive the operation.
        [[nodiscard]] detail::StreamSender<Stack, detail::SendPolicy>
        send(const std::span<const std::byte> bytes) noexcept {
            return {owner_, index_, 1, {.bytes = bytes}};
        }
        /// On start, call `shutdown_write()` and wait for `closed()`.
        [[nodiscard]] detail::StreamSender<Stack, detail::ClosedPolicy> close() noexcept {
            return {owner_, index_, 0, {.close_first = true}};
        }

        void cancel() noexcept {
            owner_->cancel(index_);
        }
        void deadline(const core::TimePoint when) noexcept {
            owner_->deadline(index_, when);
        }

        /// Releases the connection through the owner, as the destructor does: a stream closed first stays the stack's
        /// until the connection ends, unless bytes are unread while its close is still under way, which resets it.
        /// Idempotent; the handle is inert afterwards.
        void release() noexcept {
            if (owner_ != nullptr) {
                owner_->release(index_);
                owner_ = nullptr;
            }
        }

    private:
        Streams<Stack>* owner_ = nullptr;
        std::uint32_t index_   = 0;
    };

}  // namespace aloe::runtime
