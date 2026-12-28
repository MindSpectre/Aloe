#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include <benchmark/benchmark.h>
#include <machine_info.hpp>
#include <sched.h>
#include <thread_pinning.hpp>

namespace aloe::benchmarks {

    namespace {

        [[nodiscard]] std::string cpu_file(const unsigned cpu, const std::string& file) {
            std::ifstream input{"/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/" + file};
            std::string value;
            return std::getline(input, value) ? value : "unknown";
        }

        // Respect taskset and cpusets. SMT siblings share a physical core and would measure a different handoff.
        [[nodiscard]] std::pair<unsigned, unsigned> select_cores() {
            cpu_set_t allowed;
            if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
                throw std::system_error{errno, std::generic_category(), "sched_getaffinity"};
            }
            unsigned first = CPU_SETSIZE;
            std::string siblings;
            for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
                if (!CPU_ISSET(cpu, &allowed)) {
                    continue;
                }
                const auto group = cpu_file(cpu, "topology/thread_siblings_list");
                if (group == "unknown") {
                    throw std::runtime_error{"cannot read CPU topology from sysfs"};
                }
                if (first == CPU_SETSIZE) {
                    first    = cpu;
                    siblings = group;
                } else if (group != siblings) {
                    return {first, cpu};
                }
            }
            throw std::runtime_error{"allow two distinct physical cores in the CPU affinity mask"};
        }

        // Each round depends on the last. One operation is the full chain of 32 rounds.
        void integer(benchmark::State& state) {
            std::uint64_t value = 1;
            for (auto _ : state) {
                for (unsigned i = 0; i < 32; ++i) {
                    value = std::rotl(value * 0x9e3779b185ebca87ULL, 17) ^ value;
                }
                benchmark::DoNotOptimize(value);
            }
        }

        template <std::size_t Size>
        void hot_copy(benchmark::State& state) {
            alignas(64) std::array<std::byte, Size> source{};
            alignas(64) std::array<std::byte, Size> destination{};
            benchmark::DoNotOptimize(source.data());
            benchmark::DoNotOptimize(destination.data());
            for (auto _ : state) {
                std::memcpy(destination.data(), source.data(), Size);
                benchmark::ClobberMemory();
            }
        }

        struct alignas(64) Node {
            Node* next = nullptr;
        };
        static_assert(sizeof(Node) == 64);

        // Insert every node after a randomly chosen predecessor. This gives one cycle covering the entire allocation.
        template <std::size_t Bytes>
        void chase(benchmark::State& state) {
            constexpr auto count   = Bytes / sizeof(Node);
            static const auto ring = [] {
                auto nodes = std::make_unique<Node[]>(count);
                std::mt19937 generator{42};  // NOLINT(cert-msc51-cpp): every machine traverses the same cycle
                nodes[0].next = &nodes[0];
                for (std::size_t i = 1; i < count; ++i) {
                    auto& predecessor = nodes[generator() % i];
                    nodes[i].next     = predecessor.next;
                    predecessor.next  = &nodes[i];
                }
                return nodes;
            }();
            auto* current = ring.get();
            // Charge one operation per load, but never stop partway through the working set.
            while (state.KeepRunningBatch(count)) {
                for (std::size_t i = 0; i < count; ++i) {
                    current = current->next;
                }
                benchmark::DoNotOptimize(current);
            }
        }

        // One timed operation transfers a single cache line to the peer and back. Thread startup and pinning
        // finish before the first iteration. Only the caller times the exchange.
        void ping_pong(benchmark::State& state, const unsigned peer) {
            enum class Turn { Starting, Caller, Peer, Stop, Failed };
            alignas(64) std::atomic<Turn> turn{Turn::Starting};
            std::jthread worker{[&turn, peer] {
                try {
                    pin_current_thread(peer);
                } catch (const std::system_error&) {
                    turn.store(Turn::Failed, std::memory_order_release);
                    return;
                }
                turn.store(Turn::Caller, std::memory_order_release);
                for (;;) {
                    const auto next = turn.load(std::memory_order_acquire);
                    if (next == Turn::Stop) {
                        return;
                    }
                    if (next == Turn::Peer) {
                        turn.store(Turn::Caller, std::memory_order_release);
                    }
                }
            }};
            while (turn.load(std::memory_order_acquire) == Turn::Starting) {}
            if (turn.load(std::memory_order_acquire) == Turn::Failed) {
                state.SkipWithError("could not pin the peer");
                return;
            }
            for (auto _ : state) {
                turn.store(Turn::Peer, std::memory_order_release);
                while (turn.load(std::memory_order_acquire) != Turn::Caller) {}
            }
            turn.store(Turn::Stop, std::memory_order_release);
        }

    }  // namespace

    void register_machine() {
        const auto [cpu, peer] = select_cores();
        pin_current_thread(cpu);
        const auto machine = probe_machine();
        benchmark::AddCustomContext("aloe_machine", "1");
        benchmark::AddCustomContext("build", ALOE_MACHINE_BUILD);
        benchmark::AddCustomContext("compiler", ALOE_MACHINE_COMPILER);
        benchmark::AddCustomContext("cpu_model", machine.cpu);
        benchmark::AddCustomContext("cpu_pair", std::to_string(cpu) + "/" + std::to_string(peer));
        benchmark::AddCustomContext("governor", cpu_file(cpu, "cpufreq/scaling_governor"));
        benchmark::AddCustomContext("kernel", machine.kernel);
        benchmark::AddCustomContext("smt", machine.smt);
        benchmark::AddCustomContext("clocksource", machine.clocksource);

        for (auto* test : {benchmark::RegisterBenchmark("integer", integer),
                           benchmark::RegisterBenchmark("copy_64B", hot_copy<64>),
                           benchmark::RegisterBenchmark("copy_1448B", hot_copy<1448>),
                           benchmark::RegisterBenchmark("chase_16KiB", chase<16 * 1024>),
                           benchmark::RegisterBenchmark("chase_512KiB", chase<512 * 1024>),
                           benchmark::RegisterBenchmark("chase_128MiB", chase<128 * 1024 * 1024>),
                           benchmark::RegisterBenchmark("ping_pong", ping_pong, peer)}) {
            test->UseRealTime()->MinWarmUpTime(0.05)->MinTime(0.1)->Repetitions(7)->DisplayAggregatesOnly();
        }
    }

}  // namespace aloe::benchmarks

int main(int argc, char** argv) {
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
        return 1;
    }
    try {
        aloe::benchmarks::register_machine();
        benchmark::RunSpecifiedBenchmarks();
        benchmark::Shutdown();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
