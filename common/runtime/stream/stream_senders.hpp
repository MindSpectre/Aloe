#pragma once

#include <aloe/core>
#include <aloe/execution>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <type_traits>
#include <utility>

#include <scheduler.hpp>
#include <stream_handle.hpp>
#include <stream_policies.hpp>
#include <stream_wait.hpp>
#include <streams.hpp>

namespace aloe::runtime::detail {

    template <typename Stack, typename Receiver, typename Policy>
    struct WaitOperation;

    template <typename Policy, typename Stack>
    struct PolicyResult {
        using type = Policy::Result;
    };

    template <typename Stack>
    struct PolicyResult<ConnectPolicy, Stack> {
        using type = std::expected<Stream<Stack>, stream::Error>;
    };

    template <typename Stack>
    struct PolicyResult<AcceptPolicy, Stack> {
        using type = std::expected<Stream<Stack>, stream::Error>;
    };

    template <typename Policy>
    concept HandsOverConnection = std::same_as<Policy, ConnectPolicy> || std::same_as<Policy, AcceptPolicy>;

    /**
     * The operation state of every stream sender: the wait node, the receiver, the policy, and the
     * two stop callbacks, on the receiver's token (scope shutdown) and on the slot's token (cancel
     * and deadline). Allocates nothing; lives in the caller's frame; completes on the shard.
     */
    template <typename Stack, typename Receiver, typename Policy>
    struct WaitOperation final : StreamWait {
        using StackType = Stack;
        using Result    = PolicyResult<Policy, Stack>::type;
        using StopToken = execution::ex::stop_token_of_t<execution::ex::env_of_t<Receiver>>;

        struct OnStop {
            WaitOperation* self = nullptr;

            void operator()() noexcept {
                core::force_non_const(this);
                self->cancel();
            }
        };

        using ReceiverCallback = execution::ex::stop_callback_for_t<StopToken, OnStop>;
        using SlotCallback     = execution::ex::inplace_stop_callback<OnStop>;

        [[nodiscard]] static consteval Offer direct_offer() noexcept {
            if constexpr (requires { &Policy::template direct<WaitOperation>; }) {
                return &Policy::template direct<WaitOperation>;
            }
            return nullptr;
        }

        Streams<Stack>* owner = nullptr;
        std::uint64_t generation;
        Receiver receiver;
        Policy policy;
        std::optional<ReceiverCallback> receiver_callback{};
        std::optional<SlotCallback> slot_callback{};

        template <typename P>
        WaitOperation(Streams<Stack>* o,
                      Receiver r,
                      P&& p,
                      const std::uint32_t i,
                      const std::size_t n,
                      const std::uint64_t slot_generation) noexcept(std::is_nothrow_constructible_v<Policy, P&&>)
            : StreamWait{&WaitOperation::complete, &WaitOperation::drop, direct_offer()},
              owner{o},
              generation{slot_generation},
              receiver{std::move(r)},
              policy{std::forward<P>(p)} {
            kind      = Policy::kind;
            index     = i;
            threshold = n;
        }

        WaitOperation(const WaitOperation&)            = delete;
        WaitOperation& operator=(const WaitOperation&) = delete;
        WaitOperation(WaitOperation&&)                 = delete;
        WaitOperation& operator=(WaitOperation&&)      = delete;

        /// A started operation lives until it completes: the slot and the run queue point at it until then.
        ~WaitOperation() {
            assert((phase == Phase::Idle || phase == Phase::Completed) &&
                   "a stream operation destroyed before completing");
        }

        void start() & noexcept {
            assert(ShardContext::current() == &owner->context() && "a stream sender starts on its own shard");
            const StopToken token = execution::ex::get_stop_token(execution::ex::get_env(receiver));
            if (token.stop_requested()) {
                outcome = WaitOutcome{.stopped = true};
                finish();
                return;
            }
            if constexpr (!HandsOverConnection<Policy>) {
                // Release replaces the stop source. Check identity before reading a replacement's token or data.
                if (generation != owner->slot_generation(index) || owner->slot_token(index).stop_requested()) {
                    outcome = WaitOutcome{.stopped = true};
                    finish();
                    return;
                }
            }
            if (const std::optional<WaitOutcome> now = policy.begin(*this)) {
                outcome = *now;
                // An inline one-shot handler ran before callbacks were installed. Only
                // read the original slot's token while release has not unlinked this wait.
                if constexpr (Policy::kind == WaitKind::Readable) {
                    if (active && (token.stop_requested() || owner->slot_token(index).stop_requested())) {
                        cancel();
                    }
                }
                finish();
                return;
            }
            if constexpr (Policy::kind != WaitKind::Accept) {
                // A connect that landed on a slot cancelled and not released.
                if (owner->slot_token(index).stop_requested()) {
                    outcome = WaitOutcome{.stopped = true};
                    finish();
                    return;
                }
            }
            owner->park(*this);
            if constexpr (Policy::kind != WaitKind::Accept) {
                slot_callback.emplace(owner->slot_token(index), OnStop{this});
            }
            receiver_callback.emplace(token, OnStop{this});
            if constexpr (requires { policy.after_park(*this); }) {
                policy.after_park(*this);
            }
        }

        /// A queued accept may own a connection before the receiver takes it.
        /// Give it back before replacing its saved result. Connect abandons in finish.
        void cancel() noexcept {
            if constexpr (std::same_as<Policy, AcceptPolicy>) {
                policy.abandon(*this);
            }
            owner->stop(*this);
        }

        static void complete(loop::Work& work) noexcept {
            auto& self = static_cast<WaitOperation&>(work);
            if (self.owner->begin_resume(self) && !self.policy.resume(self)) {
                return;  // rearmed or queued for the next turn, with both callbacks retained
            }
            self.finish();
        }

        static void drop(StreamWait& wait) noexcept {
            auto& self = static_cast<WaitOperation&>(wait);
            self.receiver_callback.reset();
            self.slot_callback.reset();
        }

        void finish() noexcept {
            drop(*this);
            owner->retire(*this);
            if (outcome.stopped) {
                if constexpr (HandsOverConnection<Policy>) {
                    policy.abandon(*this);  // a stopped connect gives its pending connection back
                }
                execution::ex::set_stopped(std::move(receiver));
                return;
            }
            if constexpr (HandsOverConnection<Policy>) {
                if (outcome.error) {
                    // A refused or timed-out open: the slot goes back before the error is reported.
                    policy.abandon(*this);
                    execution::ex::set_value(std::move(receiver), Result{std::unexpected{*outcome.error}});
                } else {
                    execution::ex::set_value(std::move(receiver),
                                             Result{
                                                 Stream<Stack>{*owner, static_cast<std::uint32_t>(outcome.value)}
                    });
                }
            } else {
                execution::ex::set_value(std::move(receiver), Policy::result(*this));
            }
        }
    };

    /// Attributes of a stream sender: it completes on its shard, asynchronously when it parks, and inline from
    /// `start` when the level is already met or the operation is already stopped.
    struct StreamSenderAttributes {
        ShardContext* context = nullptr;

        template <typename Tag>
        [[nodiscard]] Scheduler query(execution::ex::get_completion_scheduler_t<Tag> /*tag*/) const noexcept {
            return Scheduler{*context};
        }

        template <typename Tag>
        [[nodiscard]] static constexpr auto query(execution::get_completion_behavior_t<Tag> /*tag*/) noexcept {
            return execution::completion_behavior::asynchronous_affine |
                   execution::completion_behavior::inline_completion;
        }
    };

    template <typename Stack, typename Policy>
    struct StreamSender {
        using sender_concept = execution::ex::sender_t;
        using Result         = PolicyResult<Policy, Stack>::type;
        using completion_signatures =
            execution::ex::completion_signatures<execution::ex::set_value_t(Result), execution::ex::set_stopped_t()>;

        Streams<Stack>* owner = nullptr;
        std::uint32_t index   = 0;
        std::size_t threshold = 0;
        Policy policy;
        // Bind at sender construction. Both connect and start can be delayed past release.
        // Accept and connect acquire their connection later and have no slot to snapshot.
        std::uint64_t generation = HandsOverConnection<Policy> || owner == nullptr ? 0 : owner->slot_generation(index);

        template <execution::ex::receiver Receiver>
        [[nodiscard]] auto connect(Receiver receiver) const& noexcept(std::is_nothrow_copy_constructible_v<Policy>)
            -> WaitOperation<Stack, Receiver, Policy>
            requires std::copy_constructible<Policy>
        {
            return WaitOperation<Stack, Receiver, Policy>{
                owner, std::move(receiver), policy, index, threshold, generation};
        }

        template <execution::ex::receiver Receiver>
        [[nodiscard]] auto connect(Receiver receiver) && noexcept -> WaitOperation<Stack, Receiver, Policy> {
            return WaitOperation<Stack, Receiver, Policy>{
                owner, std::move(receiver), std::move(policy), index, threshold, generation};
        }

        [[nodiscard]] StreamSenderAttributes get_env() const noexcept {
            return StreamSenderAttributes{&owner->context()};
        }
    };

}  // namespace aloe::runtime::detail
