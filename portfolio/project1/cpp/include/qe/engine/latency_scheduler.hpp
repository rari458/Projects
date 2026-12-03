#pragma once

#include "qe/ipc/abi.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace qe::engine
{

enum class CommandType : uint8_t
{
    SubmitOrder = 0,
    CancelOrder = 1
};

struct InFlightCommand
{
    uint64_t arrival_ts{0ULL};
    uint64_t submit_seq{0ULL};
    uint64_t strat_order_id{0ULL};
    int64_t price{0};
    int64_t qty{0};
    uint32_t instrument_id{0U};
    uint8_t side{0U};
    uint8_t cmd_type{0U};
    uint8_t is_ioc{0U};
    uint8_t _pad{0U};
};

static_assert(sizeof(InFlightCommand) == 48);

template <size_t Capacity = 1024U>
class LatencyScheduler
{
public:
    static_assert(Capacity >= 2U);

    [[nodiscard]] inline bool schedule(InFlightCommand cmd) noexcept
    {
        if (size_ >= Capacity) [[unlikely]]
        {
            ++overflow_count_;
            return false;
        }
        cmd.submit_seq = ++next_seq_;
        size_t idx = size_++;
        heap_[idx] = cmd;
        sift_up(idx);
        return true;
    }

    [[nodiscard]] inline bool has_due(uint64_t current_ts) const noexcept
    {
        return size_ > 0U && heap_[0].arrival_ts <= current_ts;
    }

    [[nodiscard]] inline bool pop_due(uint64_t current_ts, InFlightCommand& out) noexcept
    {
        if (!has_due(current_ts)) return false;
        out = heap_[0];
        --size_;
        if (size_ > 0U) 
        {
            heap_[0] = heap_[size_];
            sift_down(0U);
        }
        return true;
    }

    void clear() noexcept { size_ = 0U; }

    [[nodiscard]] size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }
    [[nodiscard]] uint64_t overflow_count() const noexcept { return overflow_count_; }

private:
    static inline bool higher_priority(const InFlightCommand& a, const InFlightCommand& b) noexcept
    {
        return (a.arrival_ts < b.arrival_ts) || (a.arrival_ts == b.arrival_ts && a.submit_seq < b.submit_seq);
    }

    inline void sift_up(size_t idx) noexcept
    {
        while (idx > 0U)
        {
            const size_t parent = (idx - 1U) >> 1;
            if (!higher_priority(heap_[idx], heap_[parent])) break;
            std::swap(heap_[idx], heap_[parent]);
            idx = parent;
        }
    }

    inline void sift_down(size_t idx) noexcept
    {
        while (true)
        {
            const size_t left = (idx << 1) + 1U;
            if (left >= size_) break;
            const size_t right = left + 1U;
            size_t best = left;
            if (right < size_ && higher_priority(heap_[right], heap_[left])) best = right;
            if (!higher_priority(heap_[best], heap_[idx])) break;
            std::swap(heap_[idx], heap_[best]);
            idx = best;
        }
    }

    std::array<InFlightCommand, Capacity> heap_{};
    size_t size_{0U};
    uint64_t next_seq_{0ULL};
    uint64_t overflow_count_{0ULL};
};

} // namespace qe::engine