#pragma once

#include "astrax/config.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace astrax {

// Three-level 64-ary occupancy bitmap covering up to 64^3 = 262,144 price levels:
//   - Top summary:    1 x uint64_t (64 bits)
//   - Middle summary: 64 x uint64_t (4,096 bits)
//   - Leaf words:     ceil(num_levels / 64) x uint64_t (up to 4,096 words = 32 KB)
// All queries and updates are O(1) worst-case with zero allocations after construction.
class OccupancyBitmap {
public:
    static constexpr std::uint32_t kInvalidIndex = std::numeric_limits<std::uint32_t>::max();

    explicit OccupancyBitmap(std::uint32_t num_levels = 0)
        : num_levels_(num_levels),
          leaf_((static_cast<std::size_t>(num_levels) + 63U) / 64U, 0ULL) {}

    [[nodiscard]] std::uint32_t capacity() const noexcept { return num_levels_; }
    [[nodiscard]] bool empty() const noexcept { return top_ == 0ULL; }

    [[nodiscard]] bool test(std::uint32_t idx) const noexcept {
        if (idx >= num_levels_) {
            return false;
        }
        const std::uint32_t lw = idx >> 6U;
        const std::uint32_t lb = idx & 63U;
        return (leaf_[lw] & (1ULL << lb)) != 0ULL;
    }

    void set(std::uint32_t idx) noexcept {
        const std::uint32_t lw = idx >> 6U;
        const std::uint32_t lb = idx & 63U;
        const std::uint32_t mw = lw >> 6U;
        const std::uint32_t mb = lw & 63U;

        leaf_[lw] |= (1ULL << lb);
        mid_[mw] |= (1ULL << mb);
        top_ |= (1ULL << mw);
    }

    void clear(std::uint32_t idx) noexcept {
        const std::uint32_t lw = idx >> 6U;
        const std::uint32_t lb = idx & 63U;
        leaf_[lw] &= ~(1ULL << lb);
        if (leaf_[lw] == 0ULL) {
            const std::uint32_t mw = lw >> 6U;
            const std::uint32_t mb = lw & 63U;
            mid_[mw] &= ~(1ULL << mb);
            if (mid_[mw] == 0ULL) {
                top_ &= ~(1ULL << mw);
            }
        }
    }

    // Smallest occupied index (best Ask). Returns kInvalidIndex if empty.
    [[nodiscard]] std::uint32_t find_min() const noexcept {
        if (top_ == 0ULL) {
            return kInvalidIndex;
        }
        const std::uint32_t mw = static_cast<std::uint32_t>(std::countr_zero(top_));
        const std::uint32_t mb = static_cast<std::uint32_t>(std::countr_zero(mid_[mw]));
        const std::uint32_t lw = (mw << 6U) | mb;
        const std::uint32_t lb = static_cast<std::uint32_t>(std::countr_zero(leaf_[lw]));
        return (lw << 6U) | lb;
    }

    // Largest occupied index (best Bid). Returns kInvalidIndex if empty.
    [[nodiscard]] std::uint32_t find_max() const noexcept {
        if (top_ == 0ULL) {
            return kInvalidIndex;
        }
        const std::uint32_t mw = 63U - static_cast<std::uint32_t>(std::countl_zero(top_));
        const std::uint32_t mb = 63U - static_cast<std::uint32_t>(std::countl_zero(mid_[mw]));
        const std::uint32_t lw = (mw << 6U) | mb;
        const std::uint32_t lb = 63U - static_cast<std::uint32_t>(std::countl_zero(leaf_[lw]));
        return (lw << 6U) | lb;
    }

    // Smallest occupied index strictly greater than idx. Returns kInvalidIndex if none.
    [[nodiscard]] std::uint32_t find_next_above(std::uint32_t idx) const noexcept {
        if (top_ == 0ULL || idx + 1U >= num_levels_) {
            return kInvalidIndex;
        }
        const std::uint32_t lw = idx >> 6U;
        const std::uint32_t lb = idx & 63U;

        if (lb < 63U) {
            const std::uint64_t masked = leaf_[lw] & (~0ULL << (lb + 1U));
            if (masked != 0ULL) {
                return (lw << 6U) | static_cast<std::uint32_t>(std::countr_zero(masked));
            }
        }

        const std::uint32_t mw = lw >> 6U;
        const std::uint32_t mb = lw & 63U;
        if (mb < 63U) {
            const std::uint64_t masked_mid = mid_[mw] & (~0ULL << (mb + 1U));
            if (masked_mid != 0ULL) {
                const std::uint32_t next_mb =
                    static_cast<std::uint32_t>(std::countr_zero(masked_mid));
                const std::uint32_t next_lw = (mw << 6U) | next_mb;
                const std::uint32_t next_lb =
                    static_cast<std::uint32_t>(std::countr_zero(leaf_[next_lw]));
                return (next_lw << 6U) | next_lb;
            }
        }

        if (mw < 63U) {
            const std::uint64_t masked_top = top_ & (~0ULL << (mw + 1U));
            if (masked_top != 0ULL) {
                const std::uint32_t next_mw =
                    static_cast<std::uint32_t>(std::countr_zero(masked_top));
                const std::uint32_t next_mb =
                    static_cast<std::uint32_t>(std::countr_zero(mid_[next_mw]));
                const std::uint32_t next_lw = (next_mw << 6U) | next_mb;
                const std::uint32_t next_lb =
                    static_cast<std::uint32_t>(std::countr_zero(leaf_[next_lw]));
                return (next_lw << 6U) | next_lb;
            }
        }

        return kInvalidIndex;
    }

    // Largest occupied index strictly less than idx. Returns kInvalidIndex if none.
    [[nodiscard]] std::uint32_t find_prev_below(std::uint32_t idx) const noexcept {
        if (top_ == 0ULL || idx == 0U) {
            return kInvalidIndex;
        }
        if (idx >= num_levels_) {
            return find_max();
        }
        const std::uint32_t lw = idx >> 6U;
        const std::uint32_t lb = idx & 63U;

        if (lb > 0U) {
            const std::uint64_t masked = leaf_[lw] & ((1ULL << lb) - 1ULL);
            if (masked != 0ULL) {
                return (lw << 6U) | (63U - static_cast<std::uint32_t>(std::countl_zero(masked)));
            }
        }

        const std::uint32_t mw = lw >> 6U;
        const std::uint32_t mb = lw & 63U;
        if (mb > 0U) {
            const std::uint64_t masked_mid = mid_[mw] & ((1ULL << mb) - 1ULL);
            if (masked_mid != 0ULL) {
                const std::uint32_t prev_mb =
                    63U - static_cast<std::uint32_t>(std::countl_zero(masked_mid));
                const std::uint32_t prev_lw = (mw << 6U) | prev_mb;
                const std::uint32_t prev_lb =
                    63U - static_cast<std::uint32_t>(std::countl_zero(leaf_[prev_lw]));
                return (prev_lw << 6U) | prev_lb;
            }
        }

        if (mw > 0U) {
            const std::uint64_t masked_top = top_ & ((1ULL << mw) - 1ULL);
            if (masked_top != 0ULL) {
                const std::uint32_t prev_mw =
                    63U - static_cast<std::uint32_t>(std::countl_zero(masked_top));
                const std::uint32_t prev_mb =
                    63U - static_cast<std::uint32_t>(std::countl_zero(mid_[prev_mw]));
                const std::uint32_t prev_lw = (prev_mw << 6U) | prev_mb;
                const std::uint32_t prev_lb =
                    63U - static_cast<std::uint32_t>(std::countl_zero(leaf_[prev_lw]));
                return (prev_lw << 6U) | prev_lb;
            }
        }

        return kInvalidIndex;
    }

    // Checks structural consistency between leaf, mid, and top summary words.
    [[nodiscard]] bool check_invariants() const noexcept {
        std::uint64_t expected_top = 0ULL;
        for (std::uint32_t mw = 0U; mw < 64U; ++mw) {
            std::uint64_t expected_mid = 0ULL;
            for (std::uint32_t mb = 0U; mb < 64U; ++mb) {
                const std::uint32_t lw = (mw << 6U) | mb;
                if (lw < leaf_.size() && leaf_[lw] != 0ULL) {
                    expected_mid |= (1ULL << mb);
                }
            }
            if (mid_[mw] != expected_mid) {
                return false;
            }
            if (expected_mid != 0ULL) {
                expected_top |= (1ULL << mw);
            }
        }
        return top_ == expected_top;
    }

private:
    std::uint32_t num_levels_{0};
    std::uint64_t top_{0ULL};
    std::array<std::uint64_t, 64> mid_{};
    std::vector<std::uint64_t> leaf_{};
};

}  // namespace astrax
