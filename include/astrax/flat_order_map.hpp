#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace astrax {

// Fixed-capacity, zero-allocation linear-probing open-addressed hash table
// using Knuth backward-shift deletion (ZERO tombstones).
// Precondition: valid keys are strictly non-zero (key == 0 marks empty slots).
// Pre-allocated to power-of-two capacity >= 2 * max_entries (load factor <= 0.50).
class FlatUint64Map {
public:
    static constexpr std::uint32_t kNotFound = std::numeric_limits<std::uint32_t>::max();

    explicit FlatUint64Map(std::size_t max_entries = 0) {
        const std::size_t min_slots = (max_entries == 0) ? 8U : (max_entries * 2U);
        std::size_t cap = 8U;
        while (cap < min_slots) {
            cap <<= 1U;
        }
        slots_.assign(cap, Slot{0ULL, 0U});
        mask_ = cap - 1U;
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t bucket_capacity() const noexcept { return slots_.size(); }

    [[nodiscard]] std::uint32_t find(std::uint64_t key) const noexcept {
        if (key == 0ULL) {
            return kNotFound;
        }
        std::size_t pos = hash_key(key) & mask_;
        while (true) {
            const Slot& s = slots_[pos];
            if (s.key == key) {
                return s.value;
            }
            if (s.key == 0ULL) {
                return kNotFound;
            }
            pos = (pos + 1U) & mask_;
        }
    }

    // Inserts (key, value). Precondition: key != 0, key not already present,
    // and size_ < max_entries (so at least one empty slot is guaranteed).
    void insert(std::uint64_t key, std::uint32_t value) noexcept {
        std::size_t pos = hash_key(key) & mask_;
        while (slots_[pos].key != 0ULL) {
            if (slots_[pos].key == key) {
                slots_[pos].value = value;
                return;
            }
            pos = (pos + 1U) & mask_;
        }
        slots_[pos] = Slot{key, value};
        ++size_;
    }

    // Erases key using backward-shift deletion (no tombstones). Returns true if erased.
    bool erase(std::uint64_t key) noexcept {
        if (key == 0ULL) {
            return false;
        }
        std::size_t pos = hash_key(key) & mask_;
        while (slots_[pos].key != key) {
            if (slots_[pos].key == 0ULL) {
                return false;
            }
            pos = (pos + 1U) & mask_;
        }

        std::size_t hole = pos;
        std::size_t cur = (hole + 1U) & mask_;
        while (slots_[cur].key != 0ULL) {
            const std::size_t ideal = hash_key(slots_[cur].key) & mask_;
            if (((hole - ideal) & mask_) < ((cur - ideal) & mask_)) {
                slots_[hole] = slots_[cur];
                hole = cur;
            }
            cur = (cur + 1U) & mask_;
        }
        slots_[hole] = Slot{0ULL, 0U};
        --size_;
        return true;
    }

    [[nodiscard]] bool check_invariants() const noexcept {
        std::size_t counted = 0;
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            const std::uint64_t k = slots_[i].key;
            if (k == 0ULL) {
                continue;
            }
            ++counted;
            // Verify lookup from ideal position reaches slot i without encountering an empty slot.
            std::size_t probe = hash_key(k) & mask_;
            while (probe != i) {
                if (slots_[probe].key == 0ULL) {
                    return false;
                }
                probe = (probe + 1U) & mask_;
            }
        }
        return counted == size_;
    }

private:
    struct Slot {
        std::uint64_t key{0ULL};
        std::uint32_t value{0U};
    };
    static_assert(sizeof(Slot) == 16);

    // SplitMix64 avalanche finalizer: breaks up sequential monotonic OrderIds cleanly.
    [[nodiscard]] static constexpr std::size_t hash_key(std::uint64_t x) noexcept {
        x ^= x >> 30U;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27U;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31U;
        return static_cast<std::size_t>(x);
    }

    std::vector<Slot> slots_{};
    std::size_t mask_{0};
    std::size_t size_{0};
};

}  // namespace astrax
