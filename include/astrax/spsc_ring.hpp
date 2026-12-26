#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace astrax {

inline void cpu_relax() noexcept {
#if defined(__aarch64__) || defined(__arm64__)
    asm volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Cache-line-separated lock-free Single-Producer Single-Consumer (SPSC) bounded ring buffer.
// Uses power-of-two capacity and cached remote indices to minimize cross-core cache-line
// invalidation on the steady-state hot path.
template <class T>
class SpscRing {
    static_assert(std::is_trivially_copyable_v<T>,
                  "SpscRing element type must be trivially copyable");

public:
    explicit SpscRing(std::size_t requested_capacity) {
        std::size_t cap = 2U;
        while (cap < requested_capacity) {
            cap <<= 1U;
        }
        capacity_ = cap;
        mask_ = cap - 1U;
        slots_.resize(cap);
    }

    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

    // Non-blocking push (producer thread only). Returns false if full.
    [[nodiscard]] bool try_push(const T& item) noexcept {
        const std::uint64_t h = prod_.head.load(std::memory_order_relaxed);
        if ((h - prod_.cached_tail) >= capacity_) {
            prod_.cached_tail = cons_.tail.load(std::memory_order_acquire);
            if ((h - prod_.cached_tail) >= capacity_) {
                return false;
            }
        }
        slots_[static_cast<std::size_t>(h & mask_)] = item;
        prod_.head.store(h + 1U, std::memory_order_release);
        return true;
    }

    // Backpressure blocking push (producer thread only). Never drops item.
    // Returns number of backpressure spin/yield stalls incurred (0 on fast path).
    std::uint64_t push_blocking(const T& item) noexcept {
        if (try_push(item)) {
            return 0ULL;
        }
        std::uint64_t stalls = 0ULL;
        while (!try_push(item)) {
            ++stalls;
            if ((stalls & 63ULL) == 0ULL) {
                std::this_thread::yield();
            } else {
                cpu_relax();
            }
        }
        return stalls;
    }

    // Non-blocking pop (consumer thread only). Returns false if empty.
    [[nodiscard]] bool try_pop(T& out) noexcept {
        const std::uint64_t t = cons_.tail.load(std::memory_order_relaxed);
        if (t == cons_.cached_head) {
            cons_.cached_head = prod_.head.load(std::memory_order_acquire);
            if (t == cons_.cached_head) {
                return false;
            }
        }
        out = slots_[static_cast<std::size_t>(t & mask_)];
        cons_.tail.store(t + 1U, std::memory_order_release);
        return true;
    }

    // Approximate emptiness check (exact when producer is quiesced).
    [[nodiscard]] bool empty() const noexcept {
        return cons_.tail.load(std::memory_order_acquire) ==
               prod_.head.load(std::memory_order_acquire);
    }

private:
    struct alignas(64) ProducerState {
        std::atomic<std::uint64_t> head{0};
        std::uint64_t cached_tail{0};
    };

    struct alignas(64) ConsumerState {
        std::atomic<std::uint64_t> tail{0};
        std::uint64_t cached_head{0};
    };

    std::size_t capacity_{0};
    std::uint64_t mask_{0};
    std::vector<T> slots_{};
    ProducerState prod_{};
    ConsumerState cons_{};
};

}  // namespace astrax
