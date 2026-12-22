#pragma once

#include <algorithm>
#include <aloe/device>
#include <aloe/wire>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include <detail/held_segment_pool.hpp>
#include <detail/node_pool.hpp>
#include <read_view.hpp>

namespace aloe::tcp::detail {

    /**
     * @brief A connection's receive side: RCV.NXT and the payload it holds for the application, chained on the shard's
     * pool of held segments.
     *
     * The pool is the stack's and is passed in; the queue holds the chain. Once the peer's FIN is in, `closed()` and
     * nothing more is accepted. The offered edge is the `ReceiveWindow`'s.
     */
    template <device::IsPacket Packet>
    class ReceiveQueue {
    public:
        using Pool = HeldSegmentPool<Packet>;

        /// The peer's ISN is in: RCV.NXT follows it.
        void open(const wire::TcpSequence next, const std::uint32_t reserved) noexcept {
            next_     = next;
            reserved_ = reserved;
        }

        /// RCV.NXT.
        [[nodiscard]] wire::TcpSequence next() const noexcept {
            return next_;
        }

        [[nodiscard]] std::size_t unread() const noexcept {
            return unread_;
        }

        /// Held packets. A borrowed offer is still owned by the input datagram.
        [[nodiscard]] std::uint32_t segments() const noexcept {
            return chain_.count;
        }

        /// The peer's FIN is in: its sequence space ended.
        [[nodiscard]] bool closed() const noexcept {
            return closed_;
        }

        /// The unconsumed queued payloads, in order. A callback sees its offer only through its span.
        [[nodiscard]] ReadView<Packet> view(Pool& pool) const noexcept {
            // A callback's borrowed span is not a second readable copy.
            return chain_.empty() ? ReadView<Packet>{} : ReadView<Packet>{pool, chain_.head, unread_};
        }

        /// An offer must have room to keep its suffix even if the handler takes nothing. The shard processes
        /// one datagram at a time, so another receive cannot spend this capacity during the callback.
        [[nodiscard]] bool can_offer(const Pool& pool) const noexcept {
            return unread_ == 0 && (reserved_ != 0 || pool.available() != 0);
        }

        /// Only a borrowed offer charges bytes without holding a packet. Release clears
        /// that charge, and another offer cannot start until the callback returns.
        [[nodiscard]] bool has_offer() const noexcept {
            return unread_ != 0 && chain_.empty();
        }

        /// Account for a complete segment while the caller still owns its packet.
        void begin_offer(const std::uint16_t length) noexcept {
            assert(chain_.empty() && unread_ == 0);
            next_   = next_ + length;
            unread_ = length;
        }

        void
        finish_offer(Pool& pool, Packet& packet, const std::uint32_t offset, const std::uint16_t consumed) noexcept {
            assert(chain_.empty() && consumed <= unread_);
            unread_ -= consumed;
            if (unread_ != 0) {
                [[maybe_unused]] const bool held =
                    store(pool, packet, offset + consumed, static_cast<std::uint16_t>(unread_));
                assert(held && "can_offer checked the space for the suffix");
            }
        }

        /**
         * Holds `length` payload bytes at `offset` of `packet`, in order: RCV.NXT moves past them. False, with the
         * packet still the caller's, when both the connection's reserve and the shared pool are exhausted.
         * Reservations count packets, independent of their indices. The first `reserved_` in-order packets use
         * the reserve, and only the excess draws on shared capacity.
         */
        [[nodiscard]] bool
        hold(Pool& pool, Packet& packet, const std::uint32_t offset, const std::uint16_t length) noexcept {
            if (!store(pool, packet, offset, length)) {
                return false;
            }
            next_    = next_ + length;
            unread_ += length;
            return true;
        }

        /// A run of held nodes that now follows RCV.NXT joins the tail, in order: RCV.NXT and the unread count move
        /// past its `bytes`. The nodes stay taken; `run` is left empty.
        void append(Pool& pool, NodeChain& run, const std::uint32_t bytes) noexcept {
            // Reassembly used shared nodes. Charge the part that now fits in our reserve to it instead.
            if (chain_.count < reserved_) {
                pool.unreserve(std::min(run.count, reserved_ - chain_.count));
            }
            pool.splice_back(chain_, run);
            next_    = next_ + bytes;
            unread_ += bytes;
        }

        /// The peer's FIN, in order: it takes one number, and the peer's sequence space ends with it.
        void take_fin() noexcept {
            next_   = next_ + 1;
            closed_ = true;
        }

        /// Advances the front by `count` bytes, at most `unread()`, freeing packets as they empty.
        void consume(Pool& pool, const std::size_t count) noexcept {
            assert((count == 0 || !chain_.empty()) && count <= unread_ && "consume past unread()");
            std::size_t remaining = count;
            while (remaining > 0) {
                HeldSegment<Packet>& node  = pool.node(chain_.head);
                const std::size_t taken    = std::min<std::size_t>(remaining, node.length);
                node.offset               += static_cast<std::uint32_t>(taken);
                node.length                = static_cast<std::uint16_t>(node.length - taken);
                remaining                 -= taken;
                unread_                   -= taken;
                if (node.length == 0) {
                    pool.release_front(chain_);
                    if (chain_.count < reserved_) {
                        restore_reserve(pool, 1);
                    }
                }
            }
        }

        /// Every held packet back to the pool.
        void release(Pool& pool) noexcept {
            const auto used = std::min(chain_.count, reserved_);
            pool.release_all(chain_);
            restore_reserve(pool, used);
            unread_ = 0;
        }

    private:
        [[nodiscard]] bool
        store(Pool& pool, Packet& packet, const std::uint32_t offset, const std::uint16_t length) noexcept {
            const std::optional<std::uint32_t> index =
                chain_.count < reserved_ ? pool.acquire_reserved() : pool.acquire();
            if (!index) {
                return false;
            }
            HeldSegment<Packet>& node = pool.node(*index);
            node.packet               = std::move(packet);
            node.offset               = offset;
            node.length               = length;
            pool.push_back(chain_, *index);
            return true;
        }

        static void restore_reserve(Pool& pool, const std::uint32_t count) noexcept {
            [[maybe_unused]] const bool restored = pool.reserve(count);
            assert(restored && "the reserved receive nodes just came back");
        }

        wire::TcpSequence next_{};    ///< RCV.NXT.
        std::uint32_t reserved_ = 0;  ///< This slot's in-order allowance.
        std::size_t unread_     = 0;
        NodeChain chain_{};
        bool closed_ = false;
    };

}  // namespace aloe::tcp::detail
