#pragma once

#include <aloe/wire>
#include <array>
#include <cstddef>
#include <cstdint>

namespace aloe::tcp::detail {

    /**
     * @brief The resends still to be reported as duplicates for one undo. The ranges outlive the packets a cumulative
     * ACK frees. Each transmission takes one place, even when the same bytes went out again.
     *
     * Eight ranges occupy 64 bytes. Once the record overflows, it can no longer prove the whole episode spurious.
     * That rules out undo by duplicate reports for this episode, leaving the timestamp check independent.
     */
    class ResendRanges {
    public:
        static constexpr std::size_t capacity = 8;

        constexpr void add(const wire::TcpSackBlock range) noexcept {
            if (size_ == capacity) {
                overflow_ = true;
                return;
            }
            ranges_[size_++] = range;
            recorded_        = true;
        }

        /// One report answers for one matching transmission. A partial or ambiguous report leaves the reduction in
        /// place. Equality of both sequence numbers also works for a range that crosses zero.
        constexpr void report(const wire::TcpSackBlock range) noexcept {
            for (std::size_t index = 0; index < size_; ++index) {
                if (ranges_[index] == range) {
                    ranges_[index] = ranges_[--size_];
                    return;
                }
            }
        }

        [[nodiscard]] constexpr bool all_reported() const noexcept {
            return recorded_ && !overflow_ && size_ == 0;
        }

    private:
        std::array<wire::TcpSackBlock, capacity> ranges_{};
        std::uint8_t size_ = 0;
        bool recorded_     = false;
        bool overflow_     = false;
    };

}  // namespace aloe::tcp::detail
