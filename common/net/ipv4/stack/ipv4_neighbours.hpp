#pragma once

#include <aloe/device>
#include <concepts>
#include <type_traits>

#include <detail/ipv4_learned_arp.hpp>
#include <detail/ipv4_static_arp.hpp>
#include <ipv4_config.hpp>
#include <ipv4_prebuilt.hpp>

namespace aloe::net {

    /**
     * @brief Neighbours from the configuration, frozen: the policy of a brick that never learns.
     *
     * The brick resolves the entries of `StaticNeighboursConfig` with no frame, sends no ARP request, learns from no
     * frame, and answers a next hop outside its table with `NoRoute`. A template it builds never goes stale.
     */
    struct StaticNeighbours {
        using Config   = StaticNeighboursConfig;
        using Validity = StaticValidity;  ///< What tells a built template's age: nothing, it is empty.
        /// The brick's neighbour part over `Device`: the frozen table.
        template <device::IsDevice Device>
        using Part = detail::StaticArp<Device>;

        static constexpr bool learns = false;
    };

    /**
     * @brief Neighbours resolved on the wire and kept until they expire: the policy of a brick that learns.
     *
     * The brick asks for a next hop's MAC, fails `Unresolved` while the answer is on its way, and has the members a
     * learning deployment needs: `learn`, `resolve`, `resolved`, `apply_resolution` and `generation`.
     */
    struct LearnedNeighbours {
        using Config   = LearnedNeighboursConfig;
        using Validity = LearnedValidity;  ///< What tells a built template's age.
        /// The brick's neighbour part over `Device`: the learned table, its requests and what it reports.
        template <device::IsDevice Device>
        using Part = detail::LearnedArp<Device>;

        static constexpr bool learns = true;
    };

    /// A neighbour policy of `Ipv4`: its configuration and its template's age, each default-initialisable, and
    /// whether the brick learns, known at compile time. Its `Part`, which needs a device, is not checked here.
    template <typename N>
    concept IsNeighbours = requires {
        typename N::Config;
        typename N::Validity;
        typename std::bool_constant<N::learns>;
    } && std::default_initializable<typename N::Config> && std::default_initializable<typename N::Validity>;

#if defined(ALOE_USE_STATIC_ARP)
    /// The policy a brick takes when its type names none: `StaticNeighbours`, the default.
    using Neighbours = StaticNeighbours;
#else
    /// The policy a brick takes when its type names none: `LearnedNeighbours`, in a build with USE_STATIC_ARP=OFF.
    using Neighbours = LearnedNeighbours;
#endif

    static_assert(IsNeighbours<StaticNeighbours>);
    static_assert(IsNeighbours<LearnedNeighbours>);

}  // namespace aloe::net
