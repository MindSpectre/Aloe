#pragma once

#include <algorithm>
#include <aloe/core>
#include <aloe/net>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>

#include <shard_context.hpp>

namespace aloe::runtime {

    /// Cross-shard ICMP posts made by one shard, read on its thread or after shutdown.
    struct IcmpForwardCounts {
        std::uint64_t forwarded = 0;
        std::uint64_t limited   = 0;  ///< This source used its allowance in the preceding second.
        std::uint64_t full      = 0;  ///< All slots at the destination were in use.
        std::uint64_t closed    = 0;  ///< The destination had closed admission.
        std::uint64_t missing   = 0;  ///< No sibling serves that queue on a standalone shard.
    };

    namespace detail {

        /**
         * @brief A TCP shard's FIFO of errors received by siblings. Producers and the final drain check take the
         * destination's control lock. An empty step reads one flag. A busy step takes a snapshot under the lock and
         * runs TCP outside it, so further arrivals wait for the next step.
         */
        class IcmpInbox {
        public:
            static constexpr std::size_t capacity   = 64;
            static constexpr std::size_t batch_size = 16;

            enum class Result : std::uint8_t { Accepted, Full, Closed };

            IcmpInbox(ShardContext& context, const ShardContext::IcmpSink sink) noexcept
                : context_{context} {
                assert(context_.icmp_inbox_ == nullptr && sink.drain != nullptr);
                context_.icmp_inbox_ = this;
                context_.icmp_sink_  = sink;
            }

            IcmpInbox(const IcmpInbox&)            = delete;
            IcmpInbox& operator=(const IcmpInbox&) = delete;
            IcmpInbox(IcmpInbox&&)                 = delete;
            IcmpInbox& operator=(IcmpInbox&&)      = delete;

            ~IcmpInbox() {
                const std::lock_guard lock{context_.control_mutex_};
                context_.icmp_inbox_ = nullptr;
                context_.icmp_sink_  = {};
                context_.icmp_pending_.store(false, std::memory_order_relaxed);
            }

            [[nodiscard]] static Result post(ShardContext& target, const net::Ipv4Error& error) noexcept {
                const std::lock_guard lock{target.control_mutex_};
                if (target.control_closed_ || target.icmp_inbox_ == nullptr) {
                    return Result::Closed;
                }
                IcmpInbox& inbox = *target.icmp_inbox_;
                if (inbox.size_ == capacity) {
                    return Result::Full;
                }
                inbox.entries_[(inbox.head_ + inbox.size_) % capacity] = error;
                ++inbox.size_;
                target.icmp_pending_.store(true, std::memory_order_release);
                return Result::Accepted;
            }

            [[nodiscard]] std::span<const net::Ipv4Error> take(std::span<net::Ipv4Error, batch_size> batch) noexcept {
                const std::lock_guard lock{context_.control_mutex_};
                std::size_t count = 0;
                while (count < batch.size() && size_ != 0) {
                    batch[count++] = entries_[head_];
                    head_          = (head_ + 1) % capacity;
                    --size_;
                }
                context_.icmp_pending_.store(size_ != 0, std::memory_order_relaxed);
                return batch.first(count);
            }

        private:
            ShardContext& context_;
            std::array<net::Ipv4Error, capacity> entries_{};
            std::size_t head_ = 0;
            std::size_t size_ = 0;
        };

        /// One sliding window across all destinations. Count attempts, including a full or closed target, so a
        /// flood cannot keep taking another shard's lock while it is saturated.
        class IcmpForwarder {
        public:
            /// With no known owner, visit each sibling at most once. If the allowance runs out,
            /// start the next search at the first sibling skipped.
            void forward(const std::span<ShardContext* const> siblings,
                         const std::optional<std::uint16_t> destination,
                         const net::Ipv4Error& error,
                         const core::TimePoint now) noexcept {
                if (destination) {
                    const auto owner = std::ranges::find(siblings, *destination, &ShardContext::index);
                    if (owner == siblings.end()) {
                        ++counts_.missing;
                    } else if (!try_post(**owner, error, now)) {
                        ++counts_.limited;
                    }
                    return;
                }
                if (siblings.empty()) {
                    ++counts_.missing;
                    return;
                }
                for (std::size_t remaining = siblings.size(); remaining > 0; --remaining) {
                    if (next_sibling_ >= siblings.size()) {
                        next_sibling_ = 0;
                    }
                    if (!try_post(*siblings[next_sibling_], error, now)) {
                        counts_.limited += remaining;
                        return;
                    }
                    ++next_sibling_;
                }
            }

            [[nodiscard]] const IcmpForwardCounts& counts() const noexcept {
                return counts_;
            }

        private:
            /// False only when rate limited. Full and closed inboxes still spend an attempt.
            [[nodiscard]] bool
            try_post(ShardContext& sibling, const net::Ipv4Error& error, const core::TimePoint now) noexcept {
                if (used_ == attempts_.size() && now - attempts_[next_] < std::chrono::seconds{1}) {
                    return false;
                }
                attempts_[next_] = now;
                next_            = (next_ + 1) % attempts_.size();
                if (used_ < attempts_.size()) {
                    ++used_;
                }
                switch (IcmpInbox::post(sibling, error)) {
                    case IcmpInbox::Result::Accepted:
                        ++counts_.forwarded;
                        break;
                    case IcmpInbox::Result::Full:
                        ++counts_.full;
                        break;
                    case IcmpInbox::Result::Closed:
                        ++counts_.closed;
                        break;
                }
                return true;
            }

            std::array<core::TimePoint, 64> attempts_{};
            std::size_t next_         = 0;
            std::size_t used_         = 0;
            std::size_t next_sibling_ = 0;
            IcmpForwardCounts counts_{};
        };

    }  // namespace detail

}  // namespace aloe::runtime
