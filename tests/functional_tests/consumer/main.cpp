#include <aloe/core>
#include <aloe/loop>
#include <aloe/net>
#include <aloe/runtime>
#include <chrono>
#include <concepts>

static_assert(std::same_as<aloe::core::Clock, aloe::core::TscClock> == EXPECT_TSC);
static_assert(std::same_as<aloe::net::Neighbours, aloe::net::StaticNeighbours> == EXPECT_STATIC_ARP);

int main() {
    // The constructor's symbol includes the clock type. This also checks the compiled library.
    aloe::loop::TimerWheel wheel{std::chrono::milliseconds{1}, aloe::core::TimePoint{}};
}
