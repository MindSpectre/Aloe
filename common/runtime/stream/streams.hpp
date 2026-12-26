#pragma once

#include <aloe/core>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/stream>
#include <aloe/tcp>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <optional>
#include <span>
#include <vector>

#include <shard_context.hpp>
#include <stream_policies.hpp>
#include <stream_wait.hpp>

namespace aloe::runtime {

    template <typename Stack>
    class Stream;

    namespace detail {
        template <typename Stack, typename Policy>
        struct StreamSender;
    }  // namespace detail

    /**
     * @brief The runtime's side of a TCP stack: one wait slot per connection, one per listener,
     * and the wake pass that turns drained events into queued completions.
     *
     * Constructed over a `tcp::Stack` and the shard's context, with every slot and every listener's
     * backlog allocated here. `wake` drains `poll_event()` and, per flag, detaches the matching parked
     * wait and pushes it onto the run queue. Abort and deadline expiry interrupt the same active
     * waits, with stopped and DeadlineExceeded respectively. Neither invokes a receiver inline.
     * `release` stops every active wait, clears the slot and releases the brick's connection,
     * which the brick keeps until the connection ends when it was closed first, unless bytes are unread while its
     * close is still under way (`tcp::Connection::release`): the slot here is clean at once, and the brick hands the
     * index out again only once its own slot is free.
     * `unlisten` ends a listener: its parked accept completes stopped, its backlog is released, its record
     * freed.
     */
    template <typename Stack>
    class Streams {
        using Wait  = detail::StreamWait;
        using Phase = Wait::Phase;

    public:
        using ConnectionType = Stack::ConnectionType;
        using StreamType     = Stream<Stack>;
        using Sequence       = Stack::Sequence;

        Streams(Stack& stack, ShardContext& shard)
            : tcp_{stack},
              context_{shard} {
            for (std::uint32_t index = 0; index < stack.capacity(); ++index) {
                slots_.emplace_back(this, index);
            }
            listeners_.resize(stack.config().listeners);
            for (Listener& listener : listeners_) {
                listener.backlog.resize(stack.capacity());  // live connections are bounded by the table: never full
            }
        }

        Streams(const Streams&)            = delete;
        Streams& operator=(const Streams&) = delete;
        Streams(Streams&&)                 = delete;
        Streams& operator=(Streams&&)      = delete;

        ~Streams() {
            assert(direct_readers_ == 0 && "a direct reader outlived the shard");
            for (Slot& slot : slots_) {
                context_.timers().cancel(slot.deadline);
                assert(slot.active == nullptr && "a stream operation outlived the shard's scope");
            }
        }

        /// Process a receive batch on the owner shard. Only a parked receive can take a direct offer.
        /// The callback consumes on this stack frame, while completion still runs from the ready queue.
        void process(const std::span<net::Ipv4Datagram<typename Stack::Packet>> packets,
                     const core::TimePoint now) noexcept {
            if (direct_readers_ == 0) {
                tcp_.process(packets, now);
                return;
            }
            tcp_.process(packets, now, [this](ConnectionType& c, const std::span<const std::byte> bytes) noexcept {
                auto* wait = slots_[c.index()].waits[kind_index(detail::WaitKind::Readable)];
                if (wait == nullptr || wait->offer == nullptr) {
                    return std::size_t{0};
                }
                return wait->offer(*wait, bytes);
            });
        }

        /// Drains the brick's events; every completion goes onto the run queue, none runs here.
        void wake(core::TimePoint /*now*/) noexcept {
            while (const auto event = tcp_.poll_event()) {
                deliver(*event->connection, event->events);
            }
        }

        /// Stop the connection's waits and abort TCP. A receiver's stop token only stops its own wait.
        void abort(const std::uint32_t index) noexcept {
            Slot& slot = slots_[index];
            if (!slot.aborted) {
                slot.aborted = true;
                clear_deadline(index);
                interrupt_all(index, {.stopped = true});
            }
        }

        void cancel(const std::uint32_t index) noexcept {
            abort(index);
        }

        /// One absolute deadline per slot. Replacing it with an already due stamp expires it immediately.
        void deadline(const std::uint32_t index, const core::TimePoint when) noexcept {
            Slot& slot = slots_[index];
            if (slot.aborted || slot.terminal) {
                return;
            }
            if (when <= context_.now()) {
                clear_deadline(index);
                expire(index);
            } else {
                context_.timers().arm(slot.deadline, when);
            }
        }

        void clear_deadline(const std::uint32_t index) noexcept {
            context_.timers().cancel(slots_[index].deadline);
        }

        /// The owner's last call for a connection: every active wait is stopped and the slot here is clean at once.
        /// The brick's release (`tcp::Connection::release`) leaves a connection closed first to the stack, unless bytes
        /// are unread while its close is still under way, and the stack frees the brick's slot when the connection
        /// ends and only then hands the index out again, so a released connection and a new one never share it. Any
        /// other connection's slot is freed now.
        void release(const std::uint32_t index) noexcept {
            Slot& slot = slots_[index];
            ++slot.generation;  // Invalidate senders that have not started, even before the slot is reused.
            context_.timers().cancel(slot.deadline);
            while (detail::StreamWait* wait = slot.active) {
                unlink(slot, *wait);
                wait->drop_callbacks(*wait);
                stop(*wait);
            }
            slot.waits.fill(nullptr);
            slot.terminal.reset();
            slot.aborted = false;
            tcp_.connection(index).release();
        }

        /// The next accepted connection on `port`: from the backlog at once, else parked on the listener.
        [[nodiscard]] detail::StreamSender<Stack, detail::AcceptPolicy> accept(const std::uint16_t port) noexcept {
            return {this, port, 0, detail::AcceptPolicy{.port = port}};
        }
        /// Ends a listener this object created: its parked accept completes stopped, every connection in its backlog
        /// is released, which resets it, the brick stops listening, and the record is free for another port. A
        /// handshake still in flight completes and is released on arrival, as for any port nobody listens on.
        void unlisten(const std::uint16_t port) noexcept {
            Listener* listener = find_listener(port);
            if (listener == nullptr) {
                return;  // not ours: a port listened to outside Streams stays as it is
            }
            if (detail::StreamWait* wait = listener->accept) {
                queue(*wait, detail::WaitOutcome{.stopped = true});  // detaches it from the listener
            }
            while (const auto index = take_backlog(port)) {
                release(*index);
            }
            tcp_.unlisten(port);
            Listener& last = listeners_[--listener_count_];
            if (listener != &last) {
                std::swap(*listener, last);  // both records keep their backlog storage
            }
            last.port = 0;
        }
        /// A connection to `peer`: opened on start, handed over on Connected.
        [[nodiscard]] detail::StreamSender<Stack, detail::ConnectPolicy> connect(const tcp::Endpoint peer) noexcept {
            return {this, 0, 0, detail::ConnectPolicy{.peer = peer}};
        }
        /// Report DeadlineExceeded if the connect deadline wins. It ends at handover.
        [[nodiscard]] detail::StreamSender<Stack, detail::ConnectPolicy>
        connect(const tcp::Endpoint peer, const core::TimePoint deadline) noexcept {
            const detail::ConnectPolicy policy{.peer = peer, .deadline = deadline};
            return {this, 0, 0, policy};
        }

        [[nodiscard]] Stack& tcp() noexcept {
            return tcp_;
        }
        [[nodiscard]] ShardContext& context() noexcept {
            core::force_non_const(this);
            return context_;
        }

        // The operations' side: parking, queueing and the slot's state. Not for applications.

        /// An immediate receive needs release tracking but never takes the parked slot.
        void begin_inline(Wait& wait) noexcept {
            assert(wait.phase == Phase::Idle && wait.offer && !wait.active);
            link(slots_[wait.index], wait);
            wait.phase = Phase::Running;
        }

        void park(Wait& wait) noexcept {
            assert(wait.phase == Phase::Idle || wait.phase == Phase::Running);
            attach(wait);
            wait.phase = Phase::Parked;
        }

        /// A wake takes the parked slot. A persistent read can also queue its next
        /// buffered chunk while running, after the previous turn detached the slot.
        void queue(Wait& wait, const detail::WaitOutcome& outcome) noexcept {
            assert(wait.phase == Phase::Parked || wait.phase == Phase::Running);
            if (wait.phase == Phase::Parked) {
                detach(wait);
            }
            wait.outcome = outcome;
            wait.phase   = outcome.error || outcome.stopped ? Phase::CompletionQueued : Phase::ResumeQueued;
            context_.ready().push(wait);
        }

        /// A handler may have stopped, expired or released the connection during the offer.
        void finish_direct(Wait& wait, const std::size_t consumed) noexcept {
            if (wait.phase == Phase::CompletionQueued) {
                assert(wait.outcome.stopped || wait.outcome.error == stream::Error::DeadlineExceeded);
                return;
            }
            assert(wait.phase == Phase::Parked && wait.offer);
            detach(wait);
            wait.outcome = {.value = consumed};
            wait.phase   = Phase::CompletionQueued;
            context_.ready().push(wait);
        }

        void stop(Wait& wait) noexcept {
            interrupt(wait, {.stopped = true});
        }

        /// An unstarted sender has no active node. Check its identity before using the slot.
        [[nodiscard]] std::optional<detail::WaitOutcome> interruption(const std::uint32_t index,
                                                                      const std::uint64_t generation) const noexcept {
            const Slot& slot = slots_[index];
            if (slot.generation != generation || slot.aborted) {
                return detail::WaitOutcome{.stopped = true};
            }
            if (slot.terminal == stream::Error::DeadlineExceeded) {
                return detail::WaitOutcome{.error = stream::Error::DeadlineExceeded};
            }
            return std::nullopt;
        }

        [[nodiscard]] bool begin_resume(Wait& wait) noexcept {
            if (wait.phase == Phase::CompletionQueued) {
                return false;
            }
            assert(wait.phase == Phase::ResumeQueued);
            wait.phase = Phase::Running;
            return true;
        }

        void retire(Wait& wait) noexcept {
            assert(wait.phase == Phase::Idle || wait.phase == Phase::Running || wait.phase == Phase::CompletionQueued);
            if (wait.active) {
                unlink(slots_[wait.index], wait);
            }
            wait.phase = Phase::Completed;
        }

        [[nodiscard]] std::optional<stream::Error> terminal(const std::uint32_t index) const noexcept {
            return slots_[index].terminal;
        }

        [[nodiscard]] std::uint64_t slot_generation(const std::uint32_t index) const noexcept {
            return slots_[index].generation;
        }

        /// Reuse our listener or create one. A port held by another listener gives AddressInUse.
        [[nodiscard]] std::expected<void, stream::Error> ensure_listener(const std::uint16_t port) noexcept {
            if (find_listener(port) != nullptr) {
                return {};
            }
            if (listener_count_ == listeners_.size()) {
                return std::unexpected{stream::Error::TableFull};
            }
            const auto listened = tcp_.listen(port);
            if (!listened) {
                return std::unexpected{listened.error() == tcp::ListenError::TableFull ? stream::Error::TableFull
                                                                                       : stream::Error::AddressInUse};
            }
            Listener& listener = listeners_[listener_count_++];
            listener.port      = port;
            listener.head      = 0;
            listener.count     = 0;
            return {};
        }

        [[nodiscard]] std::optional<std::uint32_t> take_backlog(const std::uint16_t port) noexcept {
            Listener* listener = find_listener(port);
            if (listener == nullptr || listener->count == 0) {
                return std::nullopt;
            }
            const std::uint32_t index = listener->backlog[listener->head];
            listener->head            = (listener->head + 1) % listener->backlog.size();
            --listener->count;
            return index;
        }

    private:
        struct DeadlineTimer : loop::Timer {
            DeadlineTimer(Streams* streams, const std::uint32_t slot) noexcept
                : loop::Timer{&Streams::on_deadline},
                  owner{streams},
                  index{slot} {
            }

            Streams* owner      = nullptr;
            std::uint32_t index = 0;
        };

        struct Slot {
            Slot(Streams* owner, const std::uint32_t index) noexcept
                : deadline{owner, index} {
            }

            std::array<detail::StreamWait*, detail::slot_wait_kinds> waits{};
            detail::StreamWait* active = nullptr;  ///< Parked and queued waits, for release.
            bool aborted               = false;
            std::optional<stream::Error> terminal{};
            DeadlineTimer deadline;
            std::uint64_t generation = 0;  ///< Changes at release. Started waits use the active list.
        };

        struct Listener {
            std::uint16_t port         = 0;
            detail::StreamWait* accept = nullptr;
            std::vector<std::uint32_t> backlog{};  ///< A ring of accepted connections nobody has taken, in order.
            std::size_t head  = 0;
            std::size_t count = 0;
        };

        [[nodiscard]] static constexpr std::size_t kind_index(const detail::WaitKind kind) noexcept {
            return static_cast<std::size_t>(kind);
        }

        void attach(Wait& wait) noexcept {
            if (wait.kind == detail::WaitKind::Accept) {
                Listener* listener = find_listener(static_cast<std::uint16_t>(wait.index));
                assert(listener != nullptr && listener->accept == nullptr && "one accept per listener");
                listener->accept = &wait;
                return;
            }
            Slot& slot    = slots_[wait.index];
            Wait*& parked = slot.waits[kind_index(wait.kind)];
            assert(parked == nullptr && "one parked operation per kind per connection");
            if (wait.offer) {
                ++direct_readers_;
            }
            parked = &wait;
            if (!wait.active) {
                link(slot, wait);
            }
        }

        void detach(Wait& wait) noexcept {
            if (wait.kind == detail::WaitKind::Accept) {
                Listener* listener = find_listener(static_cast<std::uint16_t>(wait.index));
                assert(listener != nullptr && listener->accept == &wait);
                listener->accept = nullptr;
                return;
            }
            Wait*& parked = slots_[wait.index].waits[kind_index(wait.kind)];
            assert(parked == &wait);
            if (wait.offer) {
                assert(direct_readers_ != 0);
                --direct_readers_;
            }
            parked = nullptr;
        }

        static void on_deadline(loop::Timer& timer) noexcept {
            auto& self = static_cast<DeadlineTimer&>(timer);
            self.owner->expire(self.index);
        }

        void expire(const std::uint32_t index) noexcept {
            Slot& slot = slots_[index];
            // A TCP timer can have ended the connection before the next wake pass.
            if (slot.aborted || slot.terminal || detail::terminal_error(tcp_.connection(index).events())) {
                return;
            }
            slot.terminal = stream::Error::DeadlineExceeded;
            interrupt_all(index, {.error = *slot.terminal});
        }

        void interrupt_all(const std::uint32_t index, const detail::WaitOutcome reason) noexcept {
            // Detaching a parked wait never unlinks it. A receiver stop still wins over expiry.
            for (Wait* wait = slots_[index].active; wait != nullptr; wait = wait->next_active) {
                if (!wait->outcome.stopped) {
                    interrupt(*wait, reason);
                }
            }
            tcp_.connection(index).abort();
        }

        /// A running visit finishes on its current stack. Only a parked wait needs a new queue entry.
        void interrupt(Wait& wait, const detail::WaitOutcome reason) noexcept {
            switch (wait.phase) {
                case Phase::Parked:
                    queue(wait, reason);
                    return;
                case Phase::ResumeQueued:
                case Phase::CompletionQueued:
                    wait.phase   = Phase::CompletionQueued;
                    wait.outcome = reason;
                    return;
                case Phase::Running:
                    wait.outcome = reason;
                    return;
                case Phase::Idle:
                case Phase::Completed:
                    return;
            }
        }

        static void link(Slot& slot, detail::StreamWait& wait) noexcept {
            wait.prev_active = nullptr;
            wait.next_active = slot.active;
            if (slot.active != nullptr) {
                slot.active->prev_active = &wait;
            }
            slot.active = &wait;
            wait.active = true;
        }

        static void unlink(Slot& slot, detail::StreamWait& wait) noexcept {
            if (wait.prev_active != nullptr) {
                wait.prev_active->next_active = wait.next_active;
            } else {
                slot.active = wait.next_active;
            }
            if (wait.next_active != nullptr) {
                wait.next_active->prev_active = wait.prev_active;
            }
            wait.prev_active = nullptr;
            wait.next_active = nullptr;
            wait.active      = false;
        }

        [[nodiscard]] Listener* find_listener(const std::uint16_t port) noexcept {
            for (std::size_t index = 0; index < listener_count_; ++index) {
                if (listeners_[index].port == port) {
                    return &listeners_[index];
                }
            }
            return nullptr;
        }

        static void push_backlog(Listener& listener, const std::uint32_t index) noexcept {
            assert(listener.count < listener.backlog.size() && "more accepted connections than table slots");
            listener.backlog[(listener.head + listener.count) % listener.backlog.size()] = index;
            ++listener.count;
        }

        /// The outcome a terminal event gives a wait of `kind`: data still counts, a normal close satisfies closed().
        [[nodiscard]] static detail::WaitOutcome terminal_outcome(const detail::WaitKind kind,
                                                                  const stream::Error error,
                                                                  const ConnectionType& c,
                                                                  const std::size_t threshold) noexcept {
            switch (kind) {
                case detail::WaitKind::Readable:
                    if (const auto available = c.unread().size_bytes(); available >= threshold) {
                        return {.value = available};
                    }
                    return {.error = error == stream::Error::Closed ? stream::Error::PeerClosed : error};
                case detail::WaitKind::Acked:
                    if (!c.acknowledged().before(Sequence{static_cast<std::uint32_t>(threshold)})) {
                        return {};
                    }
                    return {.error = error};
                case detail::WaitKind::Connected:
                    return {.error = error == stream::Error::Reset ? stream::Error::Refused : error};
                case detail::WaitKind::Closed:
                    if (error == stream::Error::Closed) {
                        return {};
                    }
                    return {.error = error};
                default:
                    return {.error = error};
            }
        }

        void deliver(ConnectionType& c, const stream::Events events) noexcept {
            Slot& slot = slots_[c.index()];
            if (events.accepted()) {
                Listener* listener = find_listener(c.local().port);
                if (listener == nullptr) {
                    c.release();  // nobody will ever take it: not a listener of ours
                    return;
                }
                if (listener->accept != nullptr) {
                    queue(*listener->accept, {.value = c.index()});
                } else {
                    push_backlog(*listener, c.index());
                }
            }
            if (events.connected()) {
                context_.timers().cancel(slot.deadline);  // a connect deadline ends with the hand-over
                if (detail::StreamWait* wait = slot.waits[kind_index(detail::WaitKind::Connected)]) {
                    queue(*wait, {.value = c.index()});
                }
            }
            if (events.readable() || events.peer_closed()) {
                if (detail::StreamWait* wait = slot.waits[kind_index(detail::WaitKind::Readable)]) {
                    if (const auto available = c.unread().size_bytes(); available >= wait->threshold) {
                        queue(*wait, {.value = available});
                    } else if (c.peer_closed() && !events.terminal()) {
                        // A FIN and a later reset can share a wake. Leave terminal outcomes to the pass below.
                        queue(*wait, {.error = stream::Error::PeerClosed});
                    }
                }
            }
            if (events.writable()) {
                if (detail::StreamWait* wait = slot.waits[kind_index(detail::WaitKind::Writable)]) {
                    if (const auto available = c.writable_bytes(); available >= wait->threshold) {
                        queue(*wait, {.value = available});
                    }
                }
            }
            if (events.acked()) {
                if (detail::StreamWait* wait = slot.waits[kind_index(detail::WaitKind::Acked)]) {
                    if (!c.acknowledged().before(Sequence{static_cast<std::uint32_t>(wait->threshold)})) {
                        queue(*wait, {});
                    }
                }
            }
            if (const auto terminal = detail::terminal_error(events)) {
                clear_deadline(c.index());
                // The Closed event produced by our own abort must not hide the deadline.
                if (slot.terminal == stream::Error::DeadlineExceeded) {
                    return;
                }
                slot.terminal = terminal;
                for (std::size_t kind = 0; kind < detail::slot_wait_kinds; ++kind) {
                    if (detail::StreamWait* wait = slot.waits[kind]) {
                        queue(*wait,
                              terminal_outcome(static_cast<detail::WaitKind>(kind), *terminal, c, wait->threshold));
                    }
                }
            }
        }

        Stack& tcp_;
        ShardContext& context_;
        std::deque<Slot> slots_{};           ///< A slot holds a timer: immovable, so a deque.
        std::vector<Listener> listeners_{};  ///< Sized at construction; the first `listener_count_` are in use.
        std::size_t direct_readers_ = 0;
        std::size_t listener_count_ = 0;
    };

}  // namespace aloe::runtime
