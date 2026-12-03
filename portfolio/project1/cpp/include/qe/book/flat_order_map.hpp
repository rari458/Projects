#pragma once

#include "qe/book/order_pool.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <memory>
#include <stdexcept>

namespace qe::book
{

class FlatOrderMap
{
public:
    static constexpr uint64_t EMPTY_KEY = 0ULL;

    struct Slot
    {
        uint64_t key{EMPTY_KEY};
        uint32_t value{NULL_IDX};
        uint32_t _pad{0U};
    };

    static_assert(sizeof(Slot) == 16);

    // Allocates power-of-two table keeping load factor <= 0.5 at max_entries.
    explicit FlatOrderMap(size_t max_entries)
    {
        if (max_entries == 0U)
        {
            throw std::invalid_argument("FlatOrderMap: max_entries must be > 0");
        }
        capacity_ = std::bit_ceil(max_entries * 2U);
        mask_ = capacity_ - 1U;
        max_load_ = capacity_ - 1U;
        slots_ = std::make_unique<Slot[]>(capacity_);
    }

    void clear() noexcept
    {
        std::fill_n(slots_.get(), capacity_, Slot{});
        size_ = 0U;
    }

    [[nodiscard]] inline bool insert(uint64_t key, uint32_t value) noexcept
    {
        if (key == EMPTY_KEY || size_ >= max_load_) [[unlikely]] return false;

        size_t pos = hash_key(key) & mask_;
        while (true)
        {
            if (slots_[pos].key == EMPTY_KEY)
            {
                slots_[pos].key = key;
                slots_[pos].value = value;
                ++size_;
                return true;
            }
            if (slots_[pos].key == key) [[unlikely]] return false;
            pos = (pos + 1U) & mask_;
        }
    }

    [[nodiscard]] inline uint32_t find(uint64_t key) const noexcept
    {
        if (key == EMPTY_KEY) [[unlikely]] return NULL_IDX;

        size_t pos = hash_key(key) & mask_;
        while (true)
        {
            const uint64_t k = slots_[pos].key;
            if (k == key) return slots_[pos].value;
            if (k == EMPTY_KEY) return NULL_IDX;
            pos = (pos + 1U) & mask_;
        }
    }

    // Backward-shift deletion: zero tombstones ever, bounded probe distance across churn.
    [[nodiscard]] inline uint32_t erase(uint64_t key) noexcept
    {
        if (key == EMPTY_KEY) [[unlikely]] return NULL_IDX;

        size_t hole = hash_key(key) & mask_;
        while (true)
        {
            const uint64_t k = slots_[hole].key;
            if (k == EMPTY_KEY) return NULL_IDX;
            if (k == key) break;
            hole = (hole + 1U) & mask_;
        }

        const uint32_t removed_val = slots_[hole].value;
        size_t cur = (hole + 1U) & mask_;
        while (slots_[cur].key != EMPTY_KEY)
        {
            const size_t home = hash_key(slots_[cur].key) & mask_;
            const size_t dist_to_hole = (hole - home) & mask_;
            const size_t dist_to_cur = (cur - home) & mask_;
            if (dist_to_hole < dist_to_cur)
            {
                slots_[hole] = slots_[cur];
                hole = cur;
            }
            cur = (cur + 1U) & mask_;
        }

        slots_[hole].key = EMPTY_KEY;
        slots_[hole].value = NULL_IDX;
        --size_;
        return removed_val;
    }

    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] size_t capacity() const noexcept { return capacity_; }

private:
    static inline size_t hash_key(uint64_t k) noexcept
    {
        k ^= k >> 30;
        k *= 0xbf58476d1ce4e5b9ULL;
        k ^= k >> 27;
        k *= 0x94d049bb133111ebULL;
        k ^= k >> 31;
        return static_cast<size_t>(k);
    }

    std::unique_ptr<Slot[]> slots_;
    size_t capacity_{0U};
    size_t mask_{0U};
    size_t max_load_{0U};
    size_t size_{0U};
};

} // namespace qe::book
