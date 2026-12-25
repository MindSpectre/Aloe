#pragma once

#include <aloe/core>
#include <aloe/device>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/stream>
#include <aloe/wire>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>

#include <congestion_control.hpp>
#include <detail/ack_processor.hpp>
#include <detail/control_block.hpp>
#include <detail/error_processor.hpp>
#include <detail/lifecycle.hpp>
#include <detail/receiver.hpp>
#include <detail/sent_segment_pool.hpp>
#include <detail/stack_context.hpp>
#include <detail/transmitter.hpp>
#include <fixed_mtu.hpp>
#include <read_view.hpp>
#include <tcp_config.hpp>
#include <tcp_connection.hpp>
#include <tcp_counters.hpp>
#include <tcp_fwd.hpp>
#include <tcp_icmp_errors.hpp>

namespace aloe::tcp {

    /**
     * @brief The minimal TCP brick: one per shard, over the IP brick and the shard's wheel.
     *
     * Call `process` for TCP segments, then `process_errors` for IP's ICMP reports. Use `poll_event` to
     * drain notifications, the connections' non-blocking operations to handle them and `flush` for queued
     * resends and ACKs. Every segment that occupies sequence space stays in its connection's retransmission
     * queue until an ACK covers it. The stack keeps the stamp of the last `process`, `apply_error`, `flush`
     * or `connect` for everything a connection does in between. Everything is allocated at construction.
     * Nothing here logs, blocks or names a clock.
     *
     * The stack is a façade over five parts in `tcp::detail`. The Transmitter owns the send side and its
     * timers. The Lifecycle owns the connection table and changes connection state. The AckProcessor handles
     * incoming acknowledgements. The Receiver processes TCP datagrams and `consume` and calls those three.
     * The ErrorProcessor routes reports, checks quotes with the Transmitter and hands matches to the Lifecycle.
     * The Lifecycle and the AckProcessor call the Transmitter, which depends on none of the others.
     *
     * They share the `detail::StackContext` (the IP brick, the pool, the counters, the stamp) and work on
     * the connections' `detail::ControlBlock`s, which the `Connection` handles name.
     */
    template <typename IpT, typename CongestionControl, typename IcmpErrors, typename Mtu>
    class Stack {
    public:
        using Ip                                  = IpT;
        using Policy                              = CongestionControl;
        using IcmpPolicy                          = IcmpErrors;
        using MtuPolicy                           = Mtu;
        static constexpr bool handles_icmp_errors = IcmpErrors::enabled;

    private:
        static_assert(std::same_as<Mtu, FixedMtu>, "tcp::Stack currently supports tcp::FixedMtu only");
        static_assert(IsIcmpErrorPolicy<IcmpErrors>, "tcp::Stack needs an ICMP error policy");
        static_assert(IsIp<Ip>, "tcp::Stack needs net::Ipv4<Device, Neighbours>, or an IP brick with the same members");
        static_assert(IsCongestionControl<CongestionControl>,
                      "tcp::Stack needs a congestion control: a State and the reset, window, target and on_* hooks");
        static_assert(Ip::Prebuilt::size + wire::TcpHeader::max_size <= device::packet_headroom,
                      "every frame's headers, with any option block, fit in front of the payload of a packet from "
                      "allocate()");
        // The connection and its view are templates over the IP brick: checked here, where they first have one.
        static_assert(stream::IsStream<Connection<Ip, CongestionControl, IcmpErrors, Mtu>>);
        static_assert(stream::IsReadView<ReadView<typename Ip::Packet>>);

    public:
        using Device         = Ip::Device;
        using Packet         = Ip::Packet;
        using ConnectionType = Connection<Ip, CongestionControl, IcmpErrors, Mtu>;
        using EventType      = ConnectionEvent<Ip, CongestionControl, IcmpErrors, Mtu>;
        using Sequence       = wire::TcpSequence;

        /// Validates and throws std::invalid_argument, for the config and for an IP brick that can resolve no
        /// neighbour; draws the key of its initial sequence numbers, and throws std::system_error when the kernel gives
        /// no random bytes; allocates everything; sends nothing.
        Stack(Ip& ip, loop::TimerWheel& wheel, const TcpConfig& config)
            : context_{ip,
                       config.validate(ip.max_l4_size(), wheel.resolution()),
                       *this,
                       &Stack::on_timer_fired,
                       &Stack::on_ack_timer_fired,
                       &Stack::on_life_timer_fired},
              transmitter_{context_, wheel},
              lifecycle_{context_, transmitter_, wheel},
              acks_{context_, transmitter_},
              receiver_{context_, lifecycle_, acks_, transmitter_} {
            if (!ip.resolves_neighbours()) {
                // Every SYN would be dropped unanswered as dropped_no_route and every connect would return NoRoute: a
                // start that fails instead, as the IP brick refuses a gateway it could not reach.
                throw std::invalid_argument{
                    "tcp::Stack: the IP brick can resolve no neighbour: give net::StaticNeighbours "
                    "its entries, or build the brick with net::LearnedNeighbours"};
            }
            for (ControlBlock& block : context_.blocks) {
                connections_.emplace_back(typename ConnectionType::PrivateTag{}, block);
            }
        }

        Stack(const Stack&)            = delete;
        Stack& operator=(const Stack&) = delete;
        Stack(Stack&&)                 = delete;
        Stack& operator=(Stack&&)      = delete;
        /// Cancels every timer, returns every held packet and drops every queued one, which goes back to its pool
        /// now or when the device returns it; the IP brick and the wheel outlive it.
        ~Stack() {
            for (ControlBlock& block : context_.blocks) {
                transmitter_.disarm(block);
                transmitter_.disarm_ack(block);
                lifecycle_.disarm_life(block);
                block.prepared.reset();
                block.receive.release(context_.pool);
                block.reassembly.release(context_.pool);
                transmitter_.drop_queue(block);
            }
        }

        /// Records the stamp, publishes deferred retry hints, then processes each datagram. Every packet is moved
        /// out or released. An empty span is valid.
        void process(const std::span<net::Ipv4Datagram<Packet>> segments, const core::TimePoint now) noexcept {
            process_batch<std::nullptr_t>(segments, now, nullptr);
        }

        /// Offer new in-order data once the opening event is drained and no older data waits. The handler
        /// borrows the span until it returns. Return a consumed prefix length in [0, bytes.size()]. Any suffix
        /// becomes unread and raises Readable. Return the count even when sending a reply through the handle.
        /// Do not call process, flush, advance the wheel or consume the offered bytes through the handle inside
        /// the handler. Drain events as usual, including Readable for queued data, reassembly and FIN.
        template <typename Handler>
            requires std::is_nothrow_invocable_v<Handler&, ConnectionType&, std::span<const std::byte>> &&
                     std::same_as<std::invoke_result_t<Handler&, ConnectionType&, std::span<const std::byte>>,
                                  std::size_t>
        void process(const std::span<net::Ipv4Datagram<Packet>> segments,
                     const core::TimePoint now,
                     Handler&& handler) noexcept {
            process_batch(segments, now, std::addressof(handler));
        }

        /// The queue of the quoted flow, or no prediction when RSS readback is incomplete.
        [[nodiscard]] std::optional<std::uint16_t> error_queue(const net::Ipv4Error& error) const noexcept {
            if constexpr (handles_icmp_errors) {
                return errors_.queue(error);
            } else {
                return context_.ip.queue().index();
            }
        }
        /// Apply one report after local receive. Returns whether this shard owns the quoted TCP flow.
        bool apply_error(const net::Ipv4Error& error, const core::TimePoint now) noexcept {
            if constexpr (handles_icmp_errors) {
                context_.now = now;
                return errors_.apply(error);
            } else {
                return false;
            }
        }
        /// A single-queue loop can hand the complete error list to TCP.
        void process_errors(const std::span<const net::Ipv4Error> errors, const core::TimePoint now) noexcept {
            if constexpr (handles_icmp_errors) {
                for (const auto& error : errors) {
                    const auto owner = error_queue(error);
                    if (!owner || *owner == context_.ip.queue().index()) {
                        apply_error(error, now);
                    } else {
                        ++context_.counters.icmp_wrong_queue;
                    }
                }
            }
        }

        /// Removes one pending notification and returns its snapshot; nothing when none is pending.
        [[nodiscard]] std::optional<EventType> poll_event() noexcept {
            ControlBlock* block = lifecycle_.pop_event();
            if (block == nullptr) {
                return std::nullopt;
            }
            const stream::Events snapshot = block->events;
            block->events                 = {};
            return EventType{.connection = &connections_[block->index], .events = snapshot};
        }

        /// Retries the resends that found their packet lent, which leave once it is back or go by the busy rule, then
        /// sends the ordinary ACKs and window updates that waited, one pure ACK per connection.
        void flush(const core::TimePoint now) noexcept {
            context_.now = now;
            transmitter_.flush_deferred();
            for (ControlBlock* block = transmitter_.ack_front(); block != nullptr;) {
                ControlBlock* next = Transmitter::ack_next(*block);  // a successful send unlinks the block
                if (transmitter_.send_pure_ack(*block)) {
                    lifecycle_.maybe_finish(*block);
                }
                block = next;
            }
        }

        [[nodiscard]] std::expected<void, ListenError> listen(const std::uint16_t port) noexcept {
            return lifecycle_.listen(port);
        }

        /// Connections already open stay open.
        void unlisten(const std::uint16_t port) noexcept {
            lifecycle_.unlisten(port);
        }

        /// A SynSent connection the caller owns; its SYN is queued, or waits for ARP on the timer.
        [[nodiscard]] std::expected<ConnectionType*, ConnectError> connect(const Endpoint peer,
                                                                           const core::TimePoint now) noexcept {
            context_.now                                            = now;
            const std::expected<ControlBlock*, ConnectError> opened = lifecycle_.connect(peer);
            if (!opened) {
                return std::unexpected{opened.error()};
            }
            return &connections_[(*opened)->index];
        }

        [[nodiscard]] ConnectionType& connection(const std::uint32_t index) noexcept {
            return connections_[index];
        }
        [[nodiscard]] const ConnectionType& connection(const std::uint32_t index) const noexcept {
            return connections_[index];
        }
        [[nodiscard]] std::size_t capacity() const noexcept {
            return connections_.size();
        }
        /// The MSS we advertise on SYN and SYN-ACK, before accounting for TCP options on data.
        [[nodiscard]] std::uint16_t advertised_mss() const noexcept {
            return context_.advertised_mss;
        }
        /// The largest budget the configuration allows, under the stack's window shift; a connection's own is
        /// `Connection::receive_budget()`.
        [[nodiscard]] std::uint32_t max_receive_budget() const noexcept {
            return context_.largest_budget;
        }
        [[nodiscard]] const TcpCounters& counters() const noexcept {
            return context_.counters;
        }
        [[nodiscard]] const TcpConfig& config() const noexcept {
            return context_.config;
        }
        [[nodiscard]] bool listening(const std::uint16_t port) const noexcept {
            return lifecycle_.listening(port);
        }
        [[nodiscard]] std::size_t pending_events() const noexcept {
            return lifecycle_.pending_events();
        }
        [[nodiscard]] core::TimePoint now() const noexcept {
            return context_.now;
        }
        /// Free shared receive nodes, excluding the in-order reserve for each connection.
        [[nodiscard]] std::size_t nodes_available() const noexcept {
            return context_.pool.available();
        }
        /// Unused in-order reservations across all slots, including slots without an open connection.
        [[nodiscard]] std::size_t reserved_nodes_available() const noexcept {
            return context_.pool.reserved();
        }
        [[nodiscard]] std::size_t table_size() const noexcept {
            return lifecycle_.table_size();
        }
        /// For tests and monitoring: the slots taken, owned or not. A Closed connection holds its slot until
        /// `release()` and is no longer in the flow table, so this can exceed `table_size()`; one in TimeWait holds
        /// both until its wait ends, released or not.
        [[nodiscard]] std::size_t slots_in_use() const noexcept {
            return lifecycle_.slots_in_use();
        }
        /// For tests and monitoring: the connections released and waiting in TimeWait, whose slots a full table takes,
        /// the oldest first.
        [[nodiscard]] std::size_t released_in_time_wait() const noexcept {
            return lifecycle_.released_in_time_wait();
        }
        /// For tests and monitoring: whether the slot `index` is a connection's, from the open that took it until it
        /// is freed.
        [[nodiscard]] bool in_use(const std::uint32_t index) const noexcept {
            return context_.blocks[index].taken;
        }
        /// For tests and monitoring: the entry at `position` of the connection's retransmission queue, 0 the head.
        [[nodiscard]] const detail::SentSegment<Packet, handles_icmp_errors>&
        sent_segment(const ConnectionType& conn, const std::size_t position) const noexcept {
            return transmitter_.sent_segment(conn.block_, position);
        }
        [[nodiscard]] std::size_t send_nodes_available() const noexcept {
            return transmitter_.nodes_available();
        }

        /// For tests: the next connection opened takes this initial sequence number instead of its flow's.
        void force_next_isn(const wire::TcpSequence isn) noexcept {
            lifecycle_.force_next_isn(isn);
        }

        /// For tests: the connection's RFC 6582 `recover` takes this value, as if an episode had recorded it.
        void force_recover(ConnectionType& conn, const wire::TcpSequence recover) noexcept {
            core::force_non_static(this);
            conn.block_.recovery.force_recover(recover);
        }

    private:
        friend class Connection<Ip, CongestionControl, IcmpErrors, Mtu>;

        using ControlBlock = detail::ControlBlock<Stack>;
        using Datagram     = net::Ipv4Datagram<Packet>;
        using Transmitter  = detail::Transmitter<Stack>;

        template <typename Handler>
        void process_batch(const std::span<Datagram> segments, const core::TimePoint now, Handler* handler) noexcept {
            context_.now = now;
            for (ControlBlock* block = transmitter_.pop_retry(); block != nullptr; block = transmitter_.pop_retry()) {
                // The deferred retry hint, at most one per marked connection.
                lifecycle_.raise(*block, stream::Event::Writable);
            }
            for (Datagram& datagram : segments) {
                if (datagram.packet.empty()) {
                    continue;
                }
                receiver_.on_datagram(datagram, handler);
                if (!datagram.packet.empty()) {
                    datagram.packet = Packet{};  // not held: back to the pool now, not at IP's next process
                }
            }
        }

        /// The wheel's callback: the node's block, then the Lifecycle's timer handling.
        static void on_timer_fired(loop::Timer& timer) noexcept {
            ControlBlock& block = static_cast<ControlBlock::TimerNode&>(timer).block;
            block.stack.lifecycle_.on_timer(block);
        }

        /// The delayed ACK's callback: the pure ACK goes, and Closed follows it when the close only waited for it, as
        /// in `flush`; a refused one waits on the ACK list for `flush`.
        static void on_ack_timer_fired(loop::Timer& timer) noexcept {
            ControlBlock& block = static_cast<ControlBlock::TimerNode&>(timer).block;
            if (block.stack.transmitter_.send_delayed_ack(block)) {
                block.stack.lifecycle_.maybe_finish(block);
            }
        }

        /// The third timer's callback: the Lifecycle's, by what the timer was armed for.
        static void on_life_timer_fired(loop::Timer& timer) noexcept {
            ControlBlock& block = static_cast<ControlBlock::TimerNode&>(timer).block;
            block.stack.lifecycle_.on_life_timer(block);
        }

        // The handle's verbs: the Receiver's consume, the Transmitter's send side and what it holds as in flight, and
        // the Lifecycle's shutdown_write, abort and release.
        [[nodiscard]] ConnectionType::View unread(const ControlBlock& block) noexcept {
            return block.receive.view(context_.pool);
        }
        void consume(ControlBlock& block, const std::size_t count) noexcept {
            receiver_.consume(block, count);
        }
        [[nodiscard]] std::size_t writable_bytes(const ControlBlock& block) const noexcept {
            return transmitter_.writable_bytes(block);
        }
        [[nodiscard]] std::uint32_t in_flight(const ControlBlock& block) const noexcept {
            return transmitter_.in_flight_bytes(block);
        }
        [[nodiscard]] std::optional<std::span<std::byte>> prepare(ControlBlock& block,
                                                                  const std::size_t count) noexcept {
            return transmitter_.prepare(block, count);
        }
        template <typename Writer>
        [[nodiscard]] bool try_send(ControlBlock& block, const std::size_t count, Writer& write) noexcept {
            return transmitter_.try_send(block, count, write);
        }
        [[nodiscard]] bool commit(ControlBlock& block, const std::size_t count) noexcept {
            return transmitter_.commit(block, count);
        }
        void shutdown_write(ControlBlock& block) noexcept {
            lifecycle_.shutdown_write(block);
        }
        void abort(ControlBlock& block) noexcept {
            lifecycle_.abort(block);
        }
        void release(ControlBlock& block) noexcept {
            lifecycle_.release(block);
        }

        detail::StackContext<Stack> context_;
        detail::Transmitter<Stack> transmitter_;
        detail::Lifecycle<Stack> lifecycle_;
        detail::AckProcessor<Stack> acks_;
        detail::Receiver<Stack> receiver_;
        struct NoErrorProcessor {
            NoErrorProcessor(detail::StackContext<Stack>&, detail::Lifecycle<Stack>&, Transmitter&) noexcept {
            }
        };
        [[no_unique_address]] std::conditional_t<handles_icmp_errors, detail::ErrorProcessor<Stack>, NoErrorProcessor>
            errors_{context_, lifecycle_, transmitter_};
        std::deque<ConnectionType> connections_ = {};
    };

}  // namespace aloe::tcp
