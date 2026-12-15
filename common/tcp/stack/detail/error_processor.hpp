#pragma once

#include <aloe/device>
#include <aloe/net>
#include <aloe/wire>
#include <cstdint>
#include <optional>
#include <span>

#include <detail/lifecycle.hpp>
#include <detail/stack_context.hpp>
#include <detail/transmitter.hpp>
#include <flow_table.hpp>
#include <tcp_config.hpp>

namespace aloe::tcp::detail {
    /// ICMP quotes the outbound direction. Reconstruct the tuple of a reply for RSS and the flow table.
    template <typename Ip, typename CongestionControl>
    class ErrorProcessor {
    public:
        using Context = StackContext<Ip, CongestionControl>;
        ErrorProcessor(Context& context,
                       Lifecycle<Ip, CongestionControl>& life,
                       Transmitter<Ip, CongestionControl>& transmitter) noexcept
            : context_{context},
              life_{life},
              transmitter_{transmitter} {
        }

        [[nodiscard]] std::optional<std::uint16_t> queue(const net::Ipv4Error& error) const noexcept {
            const auto& input = context_.ip.queue();
            if (error.protocol != wire::Ipv4Protocol::Tcp || input.queue_count() == 1) {
                return input.index();
            }
            if (!input.steering().predictable(error.protocol)) {
                return std::nullopt;
            }
            return device::queue_for(input.steering(), reply(error));
        }

        /// True when this shard owns the flow, including a stale quote for it.
        [[nodiscard]] bool apply(const net::Ipv4Error& error) const noexcept {
            if (error.protocol != wire::Ipv4Protocol::Tcp) {
                return false;
            }
            auto& counters = context_.counters;
            ++counters.icmp_errors;
            const auto flow   = reply(error);
            const auto& table = life_.table();
            const auto hash   = table.base_hash(context_.ip.queue().steering(), flow, std::nullopt);
            const auto index  = table.find(
                FlowKey{.remote = flow.source, .remote_port = flow.source_port, .local_port = flow.destination_port},
                hash);
            if (!index) {
                ++counters.icmp_no_connection;
                return false;
            }
            auto& block = context_.blocks[*index];
            if (block.state == State::TimeWait) {
                ++counters.icmp_time_wait;
                return true;
            }
            const wire::TcpSequence sequence{wire::load_be32(std::span{error.prefix}.subspan(4))};
            if (!transmitter_.submitted(block, sequence, error)) {
                ++counters.icmp_not_outstanding;
                return true;
            }
            life_.unreachable(block, error);
            return true;
        }

    private:
        [[nodiscard]] device::FlowTuple reply(const net::Ipv4Error& error) const noexcept {
            const auto prefix = std::span{error.prefix};
            return {.source           = error.destination,
                    .destination      = context_.ip.address(),
                    .source_port      = wire::load_be16(prefix.subspan(2, 2)),
                    .destination_port = wire::load_be16(prefix.first(2)),
                    .protocol         = wire::Ipv4Protocol::Tcp};
        }
        Context& context_;
        Lifecycle<Ip, CongestionControl>& life_;
        Transmitter<Ip, CongestionControl>& transmitter_;
    };
}  // namespace aloe::tcp::detail
