#pragma once

#include <concepts>
#include <type_traits>

#include <ipv4_config.hpp>
#include <ipv4_prebuilt.hpp>

namespace aloe::net {

    /**
     * @brief Neighbours from the configuration, frozen: the policy of a brick that never learns.
     *
     * The brick resolves the entries of `StaticNeighboursConfig` with no frame, sends no ARP request, learns from no
     * frame, and answers a next hop outside its table with `NoRoute`.
     */
    struct StaticNeighbours {
        using Config   = StaticNeighboursConfig;
        using Validity = LearnedValidity;  ///< What tells a built template's age.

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

        static constexpr bool learns = true;
    };

    /// A neighbour policy of `Ipv4`: its configuration and its template's age, each default-initialisable, and
    /// whether the brick learns, known at compile time.
    template <typename N>
    concept IsNeighbours = requires {
        typename N::Config;
        typename N::Validity;
        typename std::bool_constant<N::learns>;
    } && std::default_initializable<typename N::Config> && std::default_initializable<typename N::Validity>;

    /// The policy a brick takes when its type names none.
    using Neighbours = StaticNeighbours;

    static_assert(IsNeighbours<StaticNeighbours>);
    static_assert(IsNeighbours<LearnedNeighbours>);

}  // namespace aloe::net
