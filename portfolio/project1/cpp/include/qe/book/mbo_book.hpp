#pragma once

#include "qe/book/bitset_index.hpp"
#include "qe/book/book_types.hpp"
#include "qe/book/flat_order_map.hpp"
#include "qe/book/order_pool.hpp"
#include "qe/ipc/abi.hpp"
#include "qe/util/barrett_div.hpp"

#include <cstdint>
#include <memory>

namespace qe::book
{

struct MboLevel
{
    int64_t total_qty{0};
    uint32_t head_idx{NULL_IDX};
    uint32_t tail_idx{NULL_IDX};
    uint32_t order_count{0U};
    uint32_t _pad{0U};
};

static_assert(sizeof(MboLevel) == 24);

class MboBook
{
public:
    static constexpr uint32_t NUM_TICKS = BitsetIndex::NUM_TICKS;
    static constexpr uint32_t INVALID_TICK = BitsetIndex::INVALID_TICK;

    MboBook(int64_t base_price, int64_t tick_size, uint32_t max_orders = 131'072U)
        : mapper_(base_price, tick_size, NUM_TICKS),
          bid_levels_(std::make_unique<MboLevel[]>(NUM_TICKS)),
          ask_levels_(std::make_unique<MboLevel[]>(NUM_TICKS)),
          pool_(max_orders),
          map_(max_orders),
          order_seq_(std::make_unique<uint64_t[]>(static_cast<size_t>(max_orders) + 1U))
    {
    }

    [[nodiscard]] bool add_order(uint64_t order_id, qe::ipc::Side side, int64_t price, int64_t qty) noexcept
    {
        if (order_id == 0ULL || qty <= 0 || (side != qe::ipc::Side::Bid && side != qe::ipc::Side::Ask)) [[unlikely]]
        {
            return false;
        }

        const uint32_t tick = mapper_.price_to_tick(price);
        if (tick == INVALID_TICK) [[unlikely]]
        {
            ++out_of_bounds_count_;
            return false;
        }

        const uint32_t idx = pool_.allocate();
        if (idx == NULL_IDX) [[unlikely]]
        {
            ++pool_exhausted_count_;
            return false;
        }

        if (!map_.insert(order_id, idx)) [[unlikely]]
        {
            pool_.deallocate(idx);
            ++duplicate_order_count_;
            return false;
        }

        OrderNode& node = pool_.get(idx);
        node.order_id = order_id;
        node.price = price;
        node.qty = qty;
        node.tick_idx = tick;
        node.side = static_cast<uint8_t>(side);
        node.is_synthetic = 0U;
        order_seq_[idx] = ++next_insert_seq_;

        append_to_level(side, tick, idx, qty);
        return true;
    }

    MboCancelResult cancel_order(uint64_t order_id) noexcept
    {
        const uint32_t idx = map_.erase(order_id);
        if (idx == NULL_IDX) [[unlikely]]
        {
            ++unknown_order_count_;
            return {};
        }

        const OrderNode& node = pool_.get(idx);
        const MboCancelResult res{
            true,
            node.tick_idx,
            static_cast<qe::ipc::Side>(node.side),
            node.qty,
            order_seq_[idx]
        };

        remove_from_level(res.side, res.tick, idx, res.cancelled_qty);
        pool_.deallocate(idx);
        return res;
    }

    MboModifyResult modify_order(uint64_t order_id, int64_t new_price, int64_t new_qty) noexcept
    {
        if (new_qty <= 0) 
        {
            const MboCancelResult c = cancel_order(order_id);
            return MboModifyResult{c.found, true, c.tick, INVALID_TICK, c.side, c.cancelled_qty, c.order_seq};
        }

        const uint32_t idx = map_.find(order_id);
        if (idx == NULL_IDX) [[unlikely]]
        {
            ++unknown_order_count_;
            return {};
        }

        const uint32_t new_tick = mapper_.price_to_tick(new_price);
        if (new_tick == INVALID_TICK) [[unlikely]]
        {
            ++out_of_bounds_count_;
            const MboCancelResult c = cancel_order(order_id);
            return MboModifyResult{c.found, true, c.tick, INVALID_TICK, c.side, c.cancelled_qty, c.order_seq};
        }

        OrderNode& node = pool_.get(idx);
        const auto side = static_cast<qe::ipc::Side>(node.side);
        const uint32_t old_tick = node.tick_idx;
        const int64_t old_qty = node.qty;
        const uint64_t old_seq = order_seq_[idx];

        // Same price & qty reduction: preserve FIFO queue priority.
        if (new_tick == old_tick && new_qty <= old_qty)
        {
            const int64_t delta = old_qty - new_qty;
            node.qty = new_qty;
            node.price = new_price;
            MboLevel& level = (side == qe::ipc::Side::Bid) ? bid_levels_[old_tick] : ask_levels_[old_tick];
            level.total_qty -= delta;
            return MboModifyResult{true, false, old_tick, new_tick, side, delta, old_seq};
        }

        // Price change or qty increase: forfeit FIFO queu priority.
        remove_from_level(side, old_tick, idx, old_qty);
        node.price = new_price;
        node.qty = new_qty;
        node.tick_idx = new_tick;
        order_seq_[idx] = ++next_insert_seq_;
        append_to_level(side, new_tick, idx, new_qty);

        return MboModifyResult{true, true, old_tick, new_tick, side, old_qty, old_seq};
    }

    // O(active orders) clear via hierarchical bitset traversal.
    void clear() noexcept
    {
        auto clear_level = [&](MboLevel& level) noexcept
        {
            uint32_t cur = level.head_idx;
            while (cur != NULL_IDX)
            {
                const OrderNode& node = pool_.get(cur);
                const uint32_t next = node.next_idx;
                (void)map_.erase(node.order_id);
                pool_.deallocate(cur);
                cur = next;
            }
            level = MboLevel{};
        };

        bid_bits_.clear_all_with([&](uint32_t tick) noexcept { clear_level(bid_levels_[tick]); });
        ask_bits_.clear_all_with([&](uint32_t tick) noexcept { clear_level(ask_levels_[tick]); });
        best_bid_tick_ = INVALID_TICK;
        best_ask_tick_ = INVALID_TICK;
    }

    void apply_event(const qe::ipc::MarketEvent& ev) noexcept
    {
        const auto type = static_cast<qe::ipc::EventType>(ev.event_type);
        if (type == qe::ipc::EventType::BookClear)
        {
            clear();
            seq_.on_book_clear(ev.seq_num);
            return;
        }

        seq_.on_event(ev.seq_num, ev.flags);
        const auto side = static_cast<qe::ipc::Side>(ev.side);

        switch (type)
        {
        case qe::ipc::EventType::Add:
            (void)add_order(ev.order_id, side, ev.price, ev.qty);
            break;
        case qe::ipc::EventType::Modify:
            (void)modify_order(ev.order_id, ev.price, ev.qty);
            break;
        case qe::ipc::EventType::Cancel:
            (void)cancel_order(ev.order_id);
            break;
        case qe::ipc::EventType::Trade:
        case qe::ipc::EventType::Heartbeat:
        case qe::ipc::EventType::EndOfStream:
        case qe::ipc::EventType::LevelUpdate:
        case qe::ipc::EventType::BookClear:
            break;
        }
    }

    void track_sequence(const qe::ipc::MarketEvent& ev) noexcept
    {
        if (static_cast<qe::ipc::EventType>(ev.event_type) == qe::ipc::EventType::BookClear)
        {
            seq_.on_book_clear(ev.seq_num);
        }
        else
        {
            seq_.on_event(ev.seq_num, ev.flags);
        }
    }

    [[nodiscard]] uint32_t best_bid_tick() const noexcept { return best_bid_tick_; }
    [[nodiscard]] uint32_t best_ask_tick() const noexcept { return best_ask_tick_; }

    [[nodiscard]] int64_t best_bid_price() const noexcept
    {
        return best_bid_tick_ == INVALID_TICK ? 0 : mapper_.tick_to_price(best_bid_tick_);
    }

    [[nodiscard]] int64_t best_ask_price() const noexcept
    {
        return best_ask_tick_ == INVALID_TICK ? 0 : mapper_.tick_to_price(best_ask_tick_);
    }

    [[nodiscard]] int64_t best_bid_qty() const noexcept
    {
        return best_bid_tick_ == INVALID_TICK ? 0 : bid_levels_[best_bid_tick_].total_qty;
    }

    [[nodiscard]] int64_t best_ask_qty() const noexcept
    {
        return best_ask_tick_ == INVALID_TICK ? 0 : ask_levels_[best_ask_tick_].total_qty;
    }

    [[nodiscard]] int64_t bid_qty_at(uint32_t tick) const noexcept
    {
        return tick < NUM_TICKS ? bid_levels_[tick].total_qty : 0;
    }

    [[nodiscard]] int64_t ask_qty_at(uint32_t tick) const noexcept
    {
        return tick < NUM_TICKS ? ask_levels_[tick].total_qty : 0;
    }

    [[nodiscard]] int64_t mid_price() const noexcept
    {
        if (best_bid_tick_ == INVALID_TICK || best_ask_tick_ == INVALID_TICK) return 0;
        const int64_t bid = mapper_.tick_to_price(best_bid_tick_);
        const int64_t ask = mapper_.tick_to_price(best_ask_tick_);
        return bid + (ask - bid) / 2;
    }

    [[nodiscard]] double order_book_imbalance(uint32_t depth) const noexcept
    {
        int64_t bid_sum = 0;
        uint32_t b = best_bid_tick_;
        for (uint32_t k = 0U; k < depth && b != INVALID_TICK; ++k)
        {
            bid_sum += bid_levels_[b].total_qty;
            b = bid_bits_.find_next_lower(b);
        }

        int64_t ask_sum = 0;
        uint32_t a = best_ask_tick_;
        for (uint32_t k = 0U; k < depth && a != INVALID_TICK; ++k)
        {
            ask_sum += ask_levels_[a].total_qty;
            a = ask_bits_.find_next_higher(a);
        }

        const int64_t total = bid_sum + ask_sum;
        if (total == 0) return 0.0;
        return static_cast<double>(bid_sum - ask_sum) / static_cast<double>(total);
    }

    [[nodiscard]] bool is_synced() const noexcept { return seq_.is_synced(); }
    [[nodiscard]] uint64_t current_insert_seq() const noexcept { return next_insert_seq_; }
    [[nodiscard]] uint32_t active_orders() const noexcept { return pool_.active_count(); }
    [[nodiscard]] uint64_t out_of_bounds_count() const noexcept { return out_of_bounds_count_; }
    [[nodiscard]] uint64_t unknown_order_count() const noexcept { return unknown_order_count_; }
    [[nodiscard]] uint64_t gap_count() const noexcept { return seq_.gap_count(); }
    [[nodiscard]] const qe::util::FastTickMapper& mapper() const noexcept { return mapper_; }
    [[nodiscard]] const BitsetIndex& bid_bits() const noexcept { return bid_bits_; }
    [[nodiscard]] const BitsetIndex& ask_bits() const noexcept { return ask_bits_; }

    // Diagnositc/test helper for inspecting exact FIFO ordering at a tick.
    [[nodiscard]] const MboLevel& level_at(qe::ipc::Side side, uint32_t tick) const noexcept
    {
        return (side == qe::ipc::Side::Bid) ? bid_levels_[tick] : ask_levels_[tick];
    }

    [[nodiscard]] const OrderNode& order_at(uint32_t pool_idx) const noexcept { return pool_.get(pool_idx); }

private:
    inline void append_to_level(qe::ipc::Side side, uint32_t tick, uint32_t idx, int64_t qty) noexcept
    {
        const bool is_bid = (side == qe::ipc::Side::Bid);
        MboLevel& level = is_bid ? bid_levels_[tick] : ask_levels_[tick];
        OrderNode& node = pool_.get(idx);

        node.prev_idx = level.tail_idx;
        node.next_idx = NULL_IDX;
        if (level.tail_idx != NULL_IDX)
        {
            pool_.get(level.tail_idx).next_idx = idx;
        }
        else
        {
            level.head_idx = idx;
            if (is_bid)
            {
                bid_bits_.set(tick);
                if (best_bid_tick_ == INVALID_TICK || tick > best_bid_tick_) best_bid_tick_ = tick;
            }
            else
            {
                ask_bits_.set(tick);
                if (best_ask_tick_ == INVALID_TICK || tick < best_ask_tick_) best_ask_tick_ = tick;
            }
        }
        level.tail_idx = idx;
        level.total_qty += qty;
        ++level.order_count;
    }

    inline void remove_from_level(qe::ipc::Side side, uint32_t tick, uint32_t idx, int64_t qty) noexcept
    {
        const bool is_bid = (side == qe::ipc::Side::Bid);
        MboLevel& level = is_bid ? bid_levels_[tick] : ask_levels_[tick];
        OrderNode& node = pool_.get(idx);

        if (node.prev_idx != NULL_IDX) pool_.get(node.prev_idx).next_idx = node.next_idx;
        else level.head_idx = node.next_idx;

        if (node.next_idx != NULL_IDX) pool_.get(node.next_idx).prev_idx = node.prev_idx;
        else level.tail_idx = node.prev_idx;

        node.prev_idx = NULL_IDX;
        node.next_idx = NULL_IDX;
        level.total_qty -= qty;
        --level.order_count;

        if (level.order_count == 0U)
        {
            if (is_bid)
            {
                bid_bits_.clear(tick);
                if (tick == best_bid_tick_) best_bid_tick_ = bid_bits_.find_highest();
            }
            else
            {
                ask_bits_.clear(tick);
                if (tick == best_ask_tick_) best_ask_tick_ = ask_bits_.find_lowest();
            }
        }
    }

    qe::util::FastTickMapper mapper_;
    std::unique_ptr<MboLevel[]> bid_levels_;
    std::unique_ptr<MboLevel[]> ask_levels_;
    BitsetIndex bid_bits_;
    BitsetIndex ask_bits_;
    OrderPool pool_;
    FlatOrderMap map_;
    std::unique_ptr<uint64_t[]> order_seq_;
    SequenceTracker seq_;

    uint32_t best_bid_tick_{INVALID_TICK};
    uint32_t best_ask_tick_{INVALID_TICK};
    uint64_t next_insert_seq_{0ULL};
    uint64_t out_of_bounds_count_{0ULL};
    uint64_t unknown_order_count_{0ULL};
    uint64_t duplicate_order_count_{0ULL};
    uint64_t pool_exhausted_count_{0ULL};
};

static_assert(OrderBookView<MboBook>);

} // namespace qe::book