#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>

namespace qe::book
{

inline constexpr uint32_t NULL_IDX = 0U;

struct OrderNode
{
    uint64_t order_id{0};
    int64_t price{0};
    int64_t qty{0};
    uint32_t prev_idx{NULL_IDX};
    uint32_t next_idx{NULL_IDX};
    uint32_t tick_idx{0};
    uint8_t side{0};
    uint8_t is_synthetic{0};
    uint8_t _pad[2]{};
};

static_assert(sizeof(OrderNode) == 40);

class OrderPool
{
public:
    explicit OrderPool(uint32_t max_orders) : capacity_(max_orders)
    {
        if (max_orders == 0U)
        {
            throw std::invalid_argument("OrderPool: max_orders must be > 0");
        }
        nodes_ = std::make_unique<OrderNode[]>(static_cast<size_t>(max_orders) + 1U);
        reset();
    }

    void reset() noexcept
    {
        for (uint32_t i = 1U; i < capacity_; ++i) nodes_[i].next_idx = i + 1U;
        nodes_[capacity_].next_idx = NULL_IDX;
        free_head_ = 1U;
        active_count_ = 0U;
    }

    [[nodiscard]] inline uint32_t allocate() noexcept
    {
        const uint32_t idx = free_head_;
        if (idx == NULL_IDX) [[unlikely]] return NULL_IDX;
        free_head_ = nodes_[idx].next_idx;
        nodes_[idx].prev_idx = NULL_IDX;
        nodes_[idx].next_idx = NULL_IDX;
        ++active_count_;
        return idx;
    }

    inline void deallocate(uint32_t idx) noexcept
    {
        nodes_[idx].order_id = 0ULL;
        nodes_[idx].prev_idx = NULL_IDX;
        nodes_[idx].next_idx = free_head_;
        free_head_ = idx;
        --active_count_;
    }

    [[nodiscard]] inline OrderNode& get(uint32_t idx) noexcept { return nodes_[idx]; }
    [[nodiscard]] inline const OrderNode& get(uint32_t idx) const noexcept { return nodes_[idx]; }
    [[nodiscard]] uint32_t active_count() const noexcept { return active_count_; }
    [[nodiscard]] uint32_t capacity() const noexcept { return capacity_; }

private:
    std::unique_ptr<OrderNode[]> nodes_;
    uint32_t capacity_{0U};
    uint32_t free_head_{NULL_IDX};
    uint32_t active_count_{0U};
};

} // namespace qe::book
