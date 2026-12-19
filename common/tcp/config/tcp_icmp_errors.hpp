#pragma once

#include <aloe/net>
#include <concepts>
#include <type_traits>

#include <tcp_config.hpp>

namespace aloe::tcp {

    /// Applied only to a validated ICMP report that matches an outstanding TCP transmission.
    /// End the connection even for a transient route failure, so the owner can fail over immediately.
    struct FailFastIcmpErrors {
        static constexpr bool enabled = true;
        [[nodiscard]] static constexpr bool terminates(State, const net::Ipv4Error&) noexcept {
            return true;
        }
    };

    /// Omit TCP quote tracking and handling. The ready-made runtime also omits collection and forwarding.
    struct IgnoreIcmpErrors {
        static constexpr bool enabled = false;
    };

    /// An enabled policy decides whether a matching report ends the connection. TCP owns the transition.
    template <typename P>
    concept IsIcmpErrorPolicy = requires { typename std::bool_constant<P::enabled>; } &&
                                (!P::enabled || requires(State state, const net::Ipv4Error& report) {
                                    { P::terminates(state, report) } noexcept -> std::same_as<bool>;
                                });

    /// The default follows the IP collection setting selected by DEFAULT_ICMP_ERROR_POLICY.
    using IcmpErrors = std::conditional_t<net::collect_icmp_errors_by_default, FailFastIcmpErrors, IgnoreIcmpErrors>;

    static_assert(IsIcmpErrorPolicy<FailFastIcmpErrors>);
    static_assert(IsIcmpErrorPolicy<IgnoreIcmpErrors>);

}  // namespace aloe::tcp
