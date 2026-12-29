#pragma once

#include <algorithm>
#include <aloe/fabric>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>

#include <gtest/gtest.h>

namespace aloe::testing {

    /// CTest supplies a positive duration only for the manual runs.
    [[nodiscard]] inline std::chrono::seconds soak_duration() {
        const char* value = std::getenv("ALOE_SOAK_SECONDS");
        return std::chrono::seconds{value ? std::stoi(value) : 0};
    }

    /// Wall time is independent of the fabric clock, which can skip TIME-WAIT in a single step.
    class SoakTimer {
    public:
        explicit SoakTimer(const std::chrono::seconds duration)
            : end_{std::chrono::steady_clock::now() + duration} {
        }

        [[nodiscard]] bool running() const noexcept {
            return std::chrono::steady_clock::now() < end_;
        }

        [[nodiscard]] bool report_due() noexcept {
            const auto now = std::chrono::steady_clock::now();
            if (now < next_) {
                return false;
            }
            next_ = now + interval;
            return true;
        }

    private:
        static constexpr auto interval = std::chrono::seconds{15};
        const std::chrono::steady_clock::time_point end_;
        std::chrono::steady_clock::time_point next_ = std::chrono::steady_clock::now() + interval;
    };

    using EchoMessage = std::array<std::uint64_t, 8>;

    /// Tag every request so a stale reply or a reply from another client fails the comparison.
    [[nodiscard]] inline EchoMessage echo_message(const std::uint64_t id, const std::uint64_t sequence) noexcept {
        return {sequence, id, sequence + id, ~sequence, ~id, sequence * 17, sequence * 31, sequence * 37 + id};
    }

    template <typename Connection>
    [[nodiscard]] bool try_echo(Connection& stream, const std::span<const std::byte> input) noexcept {
        return stream.try_send(input.size(), [&](std::span<std::byte> output) noexcept {
            ASSERT_EQ(output.size(), input.size());
            std::ranges::copy(input, output.begin());
        });
    }

    template <typename Tcp>
    void expect_drained(const Tcp& stack, const fabric::Port& port, const std::uint16_t queue) {
        EXPECT_EQ(stack.slots_in_use(), 0U);
        EXPECT_EQ(stack.table_size(), 0U);
        EXPECT_EQ(stack.pending_events(), 0U);
        EXPECT_EQ(stack.nodes_available(), stack.config().receive_pool);
        EXPECT_EQ(stack.reserved_nodes_available(), stack.config().connections * stack.config().receive_reserved);
        EXPECT_EQ(stack.send_nodes_available(), stack.config().send_pool);
        EXPECT_EQ(stack.counters().connections_reset, 0U);
        EXPECT_EQ(stack.counters().connections_timed_out, 0U);
        EXPECT_EQ(stack.counters().dropped_bad_checksum, 0U);
        EXPECT_EQ(stack.counters().dropped_no_slot, 0U);
        EXPECT_EQ(stack.counters().dropped_no_node, 0U);
        EXPECT_EQ(port.loans_outstanding(queue), 0U);
        EXPECT_EQ(port.counters(queue).dropped, 0U);
        EXPECT_EQ(port.counters(queue).oversized, 0U);
    }

}  // namespace aloe::testing
