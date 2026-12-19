#include "shard_context.hpp"

#include <atomic>
#include <cstddef>
#include <mutex>
#include <span>

namespace aloe::runtime {

    namespace {

        thread_local ShardContext* current_context = nullptr;

    }  // namespace

    ShardContext::ShardContext(const ShardContextConfig& config, const core::TimePoint start)
        : index_{config.index},
          logger_{log::logger("aloe.runtime")},
          now_{start},
          timers_{config.timer_resolution, start},
          scope_{logger_, config.index, counters_} {
        for (ArpForwardWork& slot : arp_forwards_) {
            slot.target       = this;
            slot.next_free    = free_arp_forward_;
            free_arp_forward_ = &slot;
        }
    }

    ShardContext* ShardContext::current() noexcept {
        return current_context;
    }

    ShardContext::Current::Current(ShardContext& context) noexcept
        : previous_{current_context} {
        current_context = &context;
    }

    ShardContext::Current::~Current() {
        current_context = previous_;
    }

    template <bool PollIcmp>
    bool ShardContext::run_once(const core::TimePoint now) noexcept {
        const Current current{*this};
        now_      = now;
        bool busy = false;
        for (loop::Work* work = inbox_.pop(); work != nullptr; work = inbox_.pop()) {
            ready_.push(*work);
            ++counters_.inbox_received;
            busy = true;
        }
        if constexpr (PollIcmp) {
            if (icmp_pending_.load(std::memory_order_acquire)) {
                icmp_sink_.drain(icmp_sink_.object, now);
                busy = true;
            }
        }
        const std::size_t fired  = timers_.advance(now);
        counters_.timers_fired  += fired;
        const std::size_t ran    = loop::RunQueue::run_chain(ready_.take());
        counters_.work_run      += ran;
        return busy || fired > 0 || ran > 0;
    }

    template bool ShardContext::run_once<true>(core::TimePoint) noexcept;
    template bool ShardContext::run_once<false>(core::TimePoint) noexcept;

    void ShardContext::request_stop() noexcept {
        stopping_ = true;
        scope_.request_stop();
    }

    void ShardContext::set_siblings(const std::span<ShardContext* const> siblings) {
        siblings_.assign(siblings.begin(), siblings.end());
    }

    bool ShardContext::post_control(loop::Work& work) noexcept {
        const std::lock_guard lock{control_mutex_};
        if (control_closed_) {
            return false;
        }
        inbox_.push(work);
        return true;
    }

    ShardContext::ArpPostResult ShardContext::post_arp(const wire::Ipv4Address address,
                                                       const wire::MacAddress mac) noexcept {
        const std::lock_guard lock{control_mutex_};
        if (control_closed_) {
            return ArpPostResult::Closed;
        }
        if (free_arp_forward_ == nullptr) {
            return ArpPostResult::Full;
        }
        ArpForwardWork& slot = *free_arp_forward_;
        free_arp_forward_    = slot.next_free;
        slot.address         = address;
        slot.mac             = mac;
        inbox_.push(slot);
        return ArpPostResult::Accepted;
    }

    bool ShardContext::try_finish() noexcept {
        if (!stopping_) {
            return false;
        }
        const std::lock_guard lock{control_mutex_};
        if (!drained()) {
            return false;
        }
        control_closed_ = true;
        return true;
    }

    ShardContext::ArpForwardWork::ArpForwardWork() noexcept
        : Work{&ArpForwardWork::deliver} {
    }

    void ShardContext::ArpForwardWork::deliver(loop::Work& work) noexcept {
        auto& slot            = static_cast<ArpForwardWork&>(work);
        ShardContext& context = *slot.target;
        context.deliver_arp(slot.address, slot.mac);
        const std::lock_guard lock{context.control_mutex_};
        slot.next_free            = context.free_arp_forward_;
        context.free_arp_forward_ = &slot;
    }

    void ShardContext::deliver_arp(const wire::Ipv4Address address, const wire::MacAddress mac) noexcept {
        if (arp_sink_.learn != nullptr) {
            arp_sink_.learn(arp_sink_.object, address, mac, now_);
        }
    }

}  // namespace aloe::runtime
