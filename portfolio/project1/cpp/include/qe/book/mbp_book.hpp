#pragma once

#include "qe/book/bitset_index.hpp"
#include "qe/book/book_types.hpp"
#include "qe/ipc/abi.hpp"
#include "qe/util/barrett_div.hpp"

#include <cstdint>
#include <memory>

namespace qe::book
{

class MbpBook
{
public:
    static constexpr uint32_t NUM_TICKS = BitsetIndex::NUM_TICKS;
    static constexpr uint32_t INVALID_TICK = BitsetIndex::INVALID_TICK;

    MbpBook(int64_t base_price, int64_t tick_size)
        : mapper_(base_price, tick_size, NUM_TICKS),
          bid_qty_(std::make_unique<int64_t[]>(NUM_TICKS)),
          ask_qty_(std::make_unique<int64_t[]>(NUM_TICKS))
    {
    }

    MbpLevelDelta update_level(qe::ipc::Side side, int64_t price, int64_t new_qty) noexcept
    {
        if (new_qty < 0 || (side != qe::ipc::Side::Bid && side != qe::ipc::Side::Ask)) [[unlikely]]
        {
            return {};
        }

        const uint32_t tick = mapper_.price_to_tick(price);
        if (tick == INVALID_TICK) [[unlikely]]
        {
            ++out_of_bounds_count_;
            return {};
        }

        const bool is_bid = (side == qe::ipc::Side::Bid);
        int64_t* qtys = is_bid ? bid_qty_.get() : ask_qty_.get();
        const int64_t old_qty = qtys[tick];
        qtys[tick] = new_qty;

        if (old_qty == 0 && new_qty > 0)
        {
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
        else if (old_qty > 0 && new_qty == 0)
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

        return MbpLevelDelta{true, tick, side, old_qty, new_qty};
    }

    // O(occupied levels) reset via bitset traversal.
    void clear() noexcept
    {
        bid_bits_.clear_all_with([&](uint32_t tick) noexcept { bid_qty_[tick] = 0; });
        ask_bits_.clear_all_with([&](uint32_t tick) noexcept { ask_qty_[tick] = 0; });
        best_bid_tick_ = INVALID_TICK;
        best_ask_tick_ = INVALID_TICK;
    }

    MbpLevelDelta apply_event(const qe::ipc::MarketEvent& ev) noexcept
    {
        const auto type = static_cast<qe::ipc::EventType>(ev.event_type);
        if (type == qe::ipc::EventType::BookClear)
        {
            clear();
            seq_.on_book_clear(ev.seq_num);
            return {};
        }

        seq_.on_event(ev.seq_num, ev.flags);
        if (type == qe::ipc::EventType::LevelUpdate)
        {
            return update_level(static_cast<qe::ipc::Side>(ev.side), ev.price, ev.qty);
        }
        return {};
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
        return best_bid_tick_ == INVALID_TICK ? 0 : bid_qty_[best_bid_tick_];
    }

    [[nodiscard]] int64_t best_ask_qty() const noexcept
    {
        return best_ask_tick_ == INVALID_TICK ? 0 : ask_qty_[best_ask_tick_];
    }

    [[nodiscard]] int64_t bid_qty_at(uint32_t tick) const noexcept
    {
        return tick < NUM_TICKS ? bid_qty_[tick] : 0;
    }

    [[nodiscard]] int64_t ask_qty_at(uint32_t tick) const noexcept
    {
        return tick < NUM_TICKS ? ask_qty_[tick] : 0;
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
            bid_sum += bid_qty_[b];
            b = bid_bits_.find_next_lower(b);
        }

        int64_t ask_sum = 0;
        uint32_t a = best_ask_tick_;
        for (uint32_t k = 0U; k < depth && a != INVALID_TICK; ++k)
        {
            ask_sum += ask_qty_[a];
            a = ask_bits_.find_next_higher(a);
        }

        const int64_t total = bid_sum + ask_sum;
        if (total == 0) return 0.0;
        return static_cast<double>(bid_sum - ask_sum) / static_cast<double>(total);
    }

    [[nodiscard]] bool is_synced() const noexcept { return seq_.is_synced(); }
    [[nodiscard]] uint64_t out_of_bounds_count() const noexcept { return out_of_bounds_count_; }
    [[nodiscard]] uint64_t gap_count() const noexcept { return seq_.gap_count(); }
    [[nodiscard]] const qe::util::FastTickMapper& mapper() const noexcept { return mapper_; }
    [[nodiscard]] const BitsetIndex& bid_bits() const noexcept { return bid_bits_; }
    [[nodiscard]] const BitsetIndex& ask_bits() const noexcept { return ask_bits_; }

private:
    qe::util::FastTickMapper mapper_;
    std::unique_ptr<int64_t[]> bid_qty_;
    std::unique_ptr<int64_t[]> ask_qty_;
    BitsetIndex bid_bits_;
    BitsetIndex ask_bits_;
    SequenceTracker seq_;

    uint32_t best_bid_tick_{INVALID_TICK};
    uint32_t best_ask_tick_{INVALID_TICK};
    uint64_t out_of_bounds_count_{0ULL};
};

static_assert(OrderBookView<MbpBook>);

} // namespace qe::book