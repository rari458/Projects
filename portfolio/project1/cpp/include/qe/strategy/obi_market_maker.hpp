#pragma once

#include "qe/book/book_types.hpp"
#include "qe/ipc/abi.hpp"

#include <cstdint>

namespace qe::strategy
{

struct ObiStrategyConfig
{
    uint32_t obi_depth{5U};
    double entry_threshold{0.30};
    int64_t order_qty{qe::ipc::FIXED_POINT_SCALE / 10}; // 0.10 units
    int64_t max_position{qe::ipc::FIXED_POINT_SCALE};   // 1.00 unit
    uint64_t cooldown_ns{1'000'000ULL};                 // 1ms between quote refreshes
    bool passive_maker{true};                           // true = join BBO limit; false = aggressive IOC
};

class ObiMarketMaker
{
public:
    explicit ObiMarketMaker(ObiStrategyConfig cfg = {}) noexcept : cfg_(cfg) {}

    template <qe::book::OrderBookView BookT, typename ContextT>
    inline void on_market_update(const BookT& book, const qe::ipc::MarketEvent& ev, ContextT& ctx) noexcept
    {
        if (ctx.kill_switched()) return;
        if (ev.exchange_ts < last_action_ts_ + cfg_.cooldown_ns) return;

        const double obi = book.order_book_imbalance(cfg_.obi_depth);
        const int64_t pos = ctx.position();

        if (obi >= cfg_.entry_threshold && pos + cfg_.order_qty <= cfg_.max_position)
        {
            const int64_t px = cfg_.passive_maker ? book.best_bid_price() : book.best_ask_price();
            if (px > 0)
            {
                (void)ctx.submit_order(ev.instrument_id, qe::ipc::Side::Bid, px, cfg_.order_qty, !cfg_.passive_maker);
                last_action_ts_ = ev.exchange_ts;
            }
        }
        else if (obi <= -cfg_.entry_threshold && pos - cfg_.order_qty >= -cfg_.max_position)
        {
            const int64_t px = cfg_.passive_maker ? book.best_ask_price() : book.best_bid_price();
            if (px > 0)
            {
                (void)ctx.submit_order(ev.instrument_id, qe::ipc::Side::Ask, px, cfg_.order_qty, !cfg_.passive_maker);
                last_action_ts_ = ev.exchange_ts;
            }
        }
    }

    inline void on_fill(int64_t /*price*/, int64_t /*qty*/, qe::ipc::Side /*side*/, bool /*is_maker*/) noexcept
    {
        ++fill_callbacks_;
    }

    [[nodiscard]] uint64_t fill_callbacks() const noexcept { return fill_callbacks_; }

private:
    ObiStrategyConfig cfg_{};
    uint64_t last_action_ts_{0ULL};
    uint64_t fill_callbacks_{0ULL};
};

} // namespace qe::strategy