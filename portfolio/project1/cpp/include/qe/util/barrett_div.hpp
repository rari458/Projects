#pragma once

#include <bit>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace qe::util
{

__extension__ using uint128_t = unsigned __int128;

class FastTickMapper
{
public:
    static constexpr uint32_t INVALID_TICK = std::numeric_limits<uint32_t>::max();

    FastTickMapper() = default;

    FastTickMapper(int64_t base_price, int64_t tick_size, uint32_t num_ticks)
        : base_price_(base_price), tick_size_(tick_size), num_ticks_(num_ticks)
    {
        if (tick_size <= 0 || num_ticks == 0)
        {
            throw std::invalid_argument("FastTickMapper: tick_size and num_ticks must be positive");
        }
        const uint64_t d = static_cast<uint64_t>(tick_size);
        if (d > (1ULL << 62))
        {
            throw std::invalid_argument("FastTickMapper: tick_size exceeds 2^62");
        }

        const uint128_t span = static_cast<uint128_t>(num_ticks) * static_cast<uint128_t>(d);
        if (span > static_cast<uint128_t>(std::numeric_limits<int64_t>::max()))
        {
            throw std::invalid_argument("FastTickMapper: grid span overflows int64_t");
        }
        span_ = static_cast<uint64_t>(span);

        const uint32_t k = (d == 1ULL) ? 0U : static_cast<uint32_t>(std::bit_width(d - 1ULL));
        shift_ = 63U + k;
        magic_ = static_cast<uint64_t>(((uint128_t{1} << shift_) + (d - 1ULL)) / d);
    }

    [[nodiscard]] inline uint32_t price_to_tick(int64_t price) const noexcept
    {
        if (price < base_price_) [[unlikely]] return INVALID_TICK;
        const uint64_t delta = static_cast<uint64_t>(price) - static_cast<uint64_t>(base_price_);
        if (delta >= span_) [[unlikely]] return INVALID_TICK;
        return static_cast<uint32_t>((static_cast<uint128_t>(delta) * magic_) >> shift_);
    }

    [[nodiscard]] inline int64_t tick_to_price(uint32_t tick) const noexcept
    {
        return base_price_ + static_cast<int64_t>(tick) * tick_size_;
    }

    [[nodiscard]] int64_t base_price() const noexcept { return base_price_; }
    [[nodiscard]] int64_t tick_size() const noexcept { return tick_size_; }
    [[nodiscard]] uint32_t num_ticks() const noexcept { return num_ticks_; }

private:
    int64_t base_price_{0};
    int64_t tick_size_{1};
    uint32_t num_ticks_{0};
    uint32_t shift_{63};
    uint64_t magic_{1ULL << 63};
    uint64_t span_{0};
};

} // namespace qe::util
