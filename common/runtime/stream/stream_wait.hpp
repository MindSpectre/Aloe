#pragma once

#include <aloe/loop>
#include <aloe/stream>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace aloe::runtime::detail {

    /// The kinds of wait a connection slot parks, one of each at most.
    enum class WaitKind : std::uint8_t { Readable, Writable, Acked, Connected, Closed, Accept };

    inline constexpr std::size_t slot_wait_kinds = 5;  ///< Accept parks on a listener, not a slot.

    /// What a wait completes with, saved on the node by the wake pass; the operation turns it into its value.
    struct WaitOutcome {
        std::optional<stream::Error> error{};
        std::size_t value = 0;  ///< Bytes, or the index of a connection to hand over.
        bool stopped      = false;
    };

    /// A stream operation is caller-owned. Phase describes what runs next. Active
    /// membership separately tells release which waits still belong to the slot.
    struct StreamWait : loop::Work {
        enum class Phase : std::uint8_t {
            Idle,
            Parked,            ///< Installed in the slot or listener. Direct offers run while parked.
            ResumeQueued,      ///< The ready pass must recheck the level or retry the operation.
            Running,           ///< Inline buffered visit or executing a queued resume.
            CompletionQueued,  ///< Only the final outcome remains. Stop can still replace it.
            Completed,
        };
        using Drop = void (*)(StreamWait&) noexcept;

        using Offer = std::size_t (*)(StreamWait&, std::span<const std::byte>) noexcept;

        StreamWait(const loop::Work::Function complete, const Drop drop, const Offer direct) noexcept
            : loop::Work{complete},
              drop_callbacks{drop},
              offer{direct} {
        }

        Phase phase           = Phase::Idle;
        WaitKind kind         = WaitKind::Readable;
        std::uint32_t index   = 0;  ///< The connection slot; for Accept, the listener's port.
        std::size_t threshold = 0;  ///< Bytes for Readable and Writable, the sequence value for Acked.
        WaitOutcome outcome{};
        Drop drop_callbacks = nullptr;
        const Offer offer;  ///< A capability of the operation, fixed even during detachment.
        StreamWait* next_active = nullptr;
        StreamWait* prev_active = nullptr;
        bool active             = false;  ///< On a slot's active list.
    };

}  // namespace aloe::runtime::detail
