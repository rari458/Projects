#pragma once

#include "qe/book/bitset_index.hpp"
#include "qe/ipc/abi.hpp"
#include "qe/util/barrett_div.hpp"

#include <algorithm>
#include <concepts>
#include <cstdint>

namespace qe::book
{

struct MboCancelResult
{
    bool found{false};
    uint32_t tick{BitsetIndex::INVALID_TICK};
    qe::ipc::Side side{qe::ipc::Side::Unknown};
    int64_t cancelled_qty{0};
    uint64_t order_seq{0};
};

struct MboModifyResult
{
    bool found{false};
    bool priority_lost{false};
    uint32_t old_tick{BitsetIndex::INVALID_TICK};
    uint32_t new_tick{BitsetIndex::INVALID_TICK};
    qe::ipc::Side side{qe::ipc::Side::Unknown};
    int64_t removed_ahead_qty{0};
    uint64_t old_order_seq{0};
};

struct MbpLevelDelta
{
    bool valid{false};
    uint32_t tick{BitsetIndex::INVALID_TICK};
    qe::ipc::Side side{qe::ipc::Side::Unknown};
    int64_t old_qty{0};
    int64_t new_qty{0};
};

enum class QueueDepletionModel : uint8_t
{
    Conservative = 0, // Cancels some strictly from behind us first.
    ProRata = 1,      // Cancels reduce qty_ahead proportionally.
    Optimistic = 2    // Cancels come from the front of the queue first.
};

[[nodiscard]] inline int64_t update_l2_queue_ahead(
    int64_t qty_ahead,
    int64_t old_level_qty,
    int64_t new_level_qty,
    QueueDepletionModel model) noexcept
{
    if (qty_ahead <= 0 || new_level_qty <= 0) return 0;
    if (new_level_qty >= old_level_qty || old_level_qty <= 0) return qty_ahead;

    const int64_t delta = old_level_qty - new_level_qty;
    int64_t next_ahead = qty_ahead;

    switch (model)
    {
    case QueueDepletionModel::Conservative:
        next_ahead = std::min(qty_ahead, new_level_qty);
        break;
    case QueueDepletionModel::ProRata:
    {
        // 128-bit intermediate prevents overflow on 1e8-scaled fixed-point quantities.
        const qe::util::uint128_t num = static_cast<qe::util::uint128_t>(delta) * static_cast<qe::util::uint128_t>(qty_ahead);
        const int64_t reduction = static_cast<int64_t>(num / static_cast<qe::util::uint128_t>(old_level_qty));
        next_ahead = std::min(qty_ahead - reduction, new_level_qty);
        break;
    }
    case QueueDepletionModel::Optimistic:
        next_ahead = std::max<int64_t>(0, qty_ahead - delta);
        break;
    }

    return std::max<int64_t>(0, std::min(next_ahead, new_level_qty));
}

class SequenceTracker
{
public:
    inline void on_book_clear(uint64_t seq_num) noexcept
    {
        in_snapshot_ = true;
        is_synced_ = false;
        if (seq_num != 0ULL) last_seq_ = seq_num;
    }

    inline void on_event(uint64_t seq_num, uint16_t flags) noexcept
    {
        if ((flags & qe::ipc::EventFlags::SNAPSHOT_START) != 0U)
        {
            in_snapshot_ = true;
            is_synced_ = false;
            if (seq_num != 0ULL) last_seq_ = seq_num;
        }
        else if (seq_num != 0ULL)
        {
            if (!in_snapshot_ && last_seq_ != 0ULL && seq_num != last_seq_ && seq_num != last_seq_ + 1ULL)
            {
                ++gap_count_;
                is_synced_ = false;
            }
            last_seq_ = seq_num;
        }

        if ((flags & qe::ipc::EventFlags::SNAPSHOT_END) != 0U)
        {
            in_snapshot_ = false;
            is_synced_ = true;
        }
    }

    [[nodiscard]] bool is_synced() const noexcept { return is_synced_; }
    [[nodiscard]] bool in_snapshot() const noexcept { return in_snapshot_; }
    [[nodiscard]] uint64_t last_seq() const noexcept { return last_seq_; }
    [[nodiscard]] uint64_t gap_count() const noexcept { return gap_count_; }

private:
    uint64_t last_seq_{0ULL};
    uint64_t gap_count_{0ULL};
    bool is_synced_{true};
    bool in_snapshot_{false};
};

template <typename T>
concept OrderBookView = requires(const T& book, uint32_t tick, uint32_t depth)
{
    { book.best_bid_tick() } noexcept -> std::same_as<uint32_t>;
    { book.best_ask_tick() } noexcept -> std::same_as<uint32_t>;
    { book.best_bid_price() } noexcept -> std::same_as<int64_t>;
    { book.best_ask_price() } noexcept -> std::same_as<int64_t>;
    { book.best_bid_qty() } noexcept -> std::same_as<int64_t>;
    { book.best_ask_qty() } noexcept -> std::same_as<int64_t>;
    { book.bid_qty_at(tick) } noexcept -> std::same_as<int64_t>;
    { book.ask_qty_at(tick) } noexcept -> std::same_as<int64_t>;
    { book.mid_price() } noexcept -> std::same_as<int64_t>;
    { book.order_book_imbalance(depth) } noexcept -> std::same_as<double>;
    { book.is_synced() } noexcept -> std::same_as<bool>;
};

} // namespace qe::book