#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <limits>

namespace qe::book
{

class BitsetIndex
{
public:
    static constexpr uint32_t NUM_TICKS = 65'536U;
    static constexpr uint32_t LEAF_WORDS = NUM_TICKS / 64U; // 1024 (8 KiB)
    static constexpr uint32_t MID_WORDS = LEAF_WORDS / 64U; // 16   (128 B)
    static constexpr uint32_t INVALID_TICK = std::numeric_limits<uint32_t>::max();

    inline void set(uint32_t tick) noexcept
    {
        const uint32_t l = tick >> 6;
        const uint32_t m = l >> 6;
        leaf_[l] |= (1ULL << (tick & 63U));
        mid_[m] |= (1ULL << (l & 63U));
        root_ |= (1ULL << m);
    }

    inline void clear(uint32_t tick) noexcept
    {
        const uint32_t l = tick >> 6;
        leaf_[l] &= ~(1ULL << (tick & 63U));
        if (leaf_[l] == 0ULL)
        {
            const uint32_t m = l >> 6;
            mid_[m] &= ~(1ULL << (l & 63U));
            if (mid_[m] == 0ULL)
            {
                root_ &= ~(1ULL << m);
            }
        }
    }

    [[nodiscard]] inline bool test(uint32_t tick) const noexcept
    {
        return (leaf_[tick >> 6] & (1ULL << (tick & 63U))) != 0ULL;
    }

    [[nodiscard]] inline bool empty() const noexcept { return root_ == 0ULL; }

    [[nodiscard]] inline uint32_t find_highest() const noexcept
    {
        if (root_ == 0ULL) [[unlikely]] return INVALID_TICK;
        const uint32_t m = 63U - static_cast<uint32_t>(std::countl_zero(root_));
        const uint32_t l = (m << 6) | (63U - static_cast<uint32_t>(std::countl_zero(mid_[m])));
        const uint32_t b = 63U - static_cast<uint32_t>(std::countl_zero(leaf_[l]));
        return (l << 6) | b;
    }

    [[nodiscard]] inline uint32_t find_lowest() const noexcept
    {
        if (root_ == 0ULL) [[unlikely]] return INVALID_TICK;
        const uint32_t m = static_cast<uint32_t>(std::countr_zero(root_));
        const uint32_t l = (m << 6) | static_cast<uint32_t>(std::countr_zero(mid_[m]));
        const uint32_t b = static_cast<uint32_t>(std::countr_zero(leaf_[l]));
        return (l << 6) | b;
    }

    [[nodiscard]] inline uint32_t find_next_lower(uint32_t tick) const noexcept
    {
        if (tick == 0U || root_ == 0ULL) return INVALID_TICK;

        const uint32_t l = tick >> 6;
        const uint32_t b = tick & 63U;
        const uint64_t low_leaf = leaf_[l] & ((1ULL << b) - 1ULL);
        if (low_leaf != 0ULL)
        {
            return (l << 6) | (63U - static_cast<uint32_t>(std::countl_zero(low_leaf)));
        }

        const uint32_t m = l >> 6;
        const uint32_t mb = l & 63U;
        const uint64_t low_mid = mid_[m] & ((1ULL << mb) - 1ULL);
        if (low_mid != 0ULL)
        {
            const uint32_t nl = (m << 6) | (63U - static_cast<uint32_t>(std::countl_zero(low_mid)));
            return (nl << 6) | (63U - static_cast<uint32_t>(std::countl_zero(leaf_[nl])));
        }

        const uint64_t low_root = root_ & ((1ULL << m) - 1ULL);
        if (low_root == 0ULL) return INVALID_TICK;

        const uint32_t nm = 63U - static_cast<uint32_t>(std::countl_zero(low_root));
        const uint32_t nl = (nm << 6) | (63U - static_cast<uint32_t>(std::countl_zero(mid_[nm])));
        return (nl << 6) | (63U - static_cast<uint32_t>(std::countl_zero(leaf_[nl])));
    }

    [[nodiscard]] inline uint32_t find_next_higher(uint32_t tick) const noexcept
    {
        if (tick >= NUM_TICKS - 1U || root_ == 0ULL) return INVALID_TICK;

        const uint32_t l = tick >> 6;
        const uint32_t b = tick & 63U;
        const uint64_t high_leaf = leaf_[l] & ((~1ULL) << b);
        if (high_leaf != 0ULL)
        {
            return (l << 6) | static_cast<uint32_t>(std::countr_zero(high_leaf));
        }

        const uint32_t m = l >> 6;
        const uint32_t mb = l & 63U;
        const uint64_t high_mid = mid_[m] & ((~1ULL) << mb);
        if (high_mid != 0ULL)
        {
            const uint32_t nl = (m << 6) | static_cast<uint32_t>(std::countr_zero(high_mid));
            return (nl << 6) | static_cast<uint32_t>(std::countr_zero(leaf_[nl]));
        }

        const uint64_t high_root = root_ & ((~1ULL) << m);
        if (high_root == 0ULL) return INVALID_TICK;

        const uint32_t nm = static_cast<uint32_t>(std::countr_zero(high_root));
        const uint32_t nl = (nm << 6) | static_cast<uint32_t>(std::countr_zero(mid_[nm]));
        return (nl << 6) | static_cast<uint32_t>(std::countr_zero(leaf_[nl]));
    }

    // O(occupied ticks) reset used on BOOK_CLEAR.
    template <typename Fn>
    void clear_all_with(Fn&& fn) noexcept
    {
        uint64_t r = root_;
        root_ = 0ULL;
        while (r != 0ULL)
        {
            const uint32_t m = static_cast<uint32_t>(std::countr_zero(r));
            r &= (r - 1ULL);

            uint64_t mw = mid_[m];
            mid_[m] = 0ULL;
            while (mw != 0ULL)
            {
                const uint32_t mb = static_cast<uint32_t>(std::countr_zero(mw));
                mw &= (mw - 1ULL);

                const uint32_t l = (m << 6) | mb;
                uint64_t lw = leaf_[l];
                leaf_[l] = 0ULL;
                while (lw != 0ULL)
                {
                    const uint32_t b = static_cast<uint32_t>(std::countr_zero(lw));
                    lw &= (lw - 1ULL);
                    fn((l << 6) | b);
                }
            }
        }
    }

private:
    uint64_t root_{0ULL};
    std::array<uint64_t, MID_WORDS> mid_{};
    std::array<uint64_t, LEAF_WORDS> leaf_{};
};

} // namespace qe::book
