#pragma once

#include "astrax/types.hpp"

#include <cstdint>
#include <limits>
#include <vector>

namespace astrax {

inline constexpr std::uint32_t kNullNode = std::numeric_limits<std::uint32_t>::max();

// Cache-line-sized intrusive resting order node (exact 64 bytes).
struct alignas(64) OrderNode {
    OrderId order_id{};
    ClientOrderId client_id{};
    ParticipantId owner{};
    Price price{};
    Quantity orig_qty{};
    Quantity open_qty{};
    std::uint32_t price_index{0};
    std::uint32_t prev{kNullNode};
    std::uint32_t next{kNullNode};
    Side side{Side::Buy};
    bool active{false};
};

static_assert(sizeof(OrderNode) == 64, "OrderNode must fit in a single 64-byte cache line");

// Per-instrument fixed-capacity pre-allocated order slab pool.
// Zero heap allocations on allocate() / deallocate().
class OrderSlabPool {
public:
    explicit OrderSlabPool(std::uint32_t capacity = 0)
        : nodes_(capacity), capacity_(capacity) {}

    [[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::uint32_t live_count() const noexcept { return live_count_; }
    [[nodiscard]] bool full() const noexcept { return live_count_ >= capacity_; }

    // Allocates a slot index in O(1). Returns kNullNode if full.
    [[nodiscard]] std::uint32_t allocate() noexcept {
        std::uint32_t idx = kNullNode;
        if (free_head_ != kNullNode) {
            idx = free_head_;
            free_head_ = nodes_[idx].next;
        } else if (bump_next_ < capacity_) {
            idx = bump_next_++;
        } else {
            return kNullNode;
        }

        OrderNode& node = nodes_[idx];
        node.prev = kNullNode;
        node.next = kNullNode;
        node.active = true;
        ++live_count_;
        return idx;
    }

    void deallocate(std::uint32_t idx) noexcept {
        OrderNode& node = nodes_[idx];
        node.active = false;
        node.order_id = OrderId{0};
        node.prev = kNullNode;
        node.next = free_head_;
        free_head_ = idx;
        --live_count_;
    }

    [[nodiscard]] OrderNode& operator[](std::uint32_t idx) noexcept { return nodes_[idx]; }
    [[nodiscard]] const OrderNode& operator[](std::uint32_t idx) const noexcept {
        return nodes_[idx];
    }

    [[nodiscard]] bool check_invariants() const noexcept {
        if (live_count_ > capacity_ || bump_next_ > capacity_) {
            return false;
        }
        std::uint32_t active_seen = 0;
        for (std::uint32_t i = 0; i < bump_next_; ++i) {
            if (nodes_[i].active) {
                ++active_seen;
            }
        }
        if (active_seen != live_count_) {
            return false;
        }
        for (std::uint32_t i = bump_next_; i < capacity_; ++i) {
            if (nodes_[i].active) {
                return false;
            }
        }
        std::uint32_t free_seen = 0;
        std::uint32_t cur = free_head_;
        while (cur != kNullNode) {
            if (cur >= bump_next_ || nodes_[cur].active || free_seen > bump_next_) {
                return false;
            }
            ++free_seen;
            cur = nodes_[cur].next;
        }
        return (active_seen + free_seen) == bump_next_;
    }

private:
    std::vector<OrderNode> nodes_{};
    std::uint32_t capacity_{0};
    std::uint32_t bump_next_{0};
    std::uint32_t free_head_{kNullNode};
    std::uint32_t live_count_{0};
};

}  // namespace astrax
