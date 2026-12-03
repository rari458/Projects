#pragma once

#include "qe/book/book_types.hpp"
#include "qe/book/mbo_book.hpp"
#include "qe/book/mbp_book.hpp"
#include "qe/engine/latency_scheduler.hpp"
#include "qe/engine/risk_ledger.hpp"
#include "qe/ipc/abi.hpp"
#include "qe/strategy/strategy_concept.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace qe::engine
{

struct EngineConfig
{
    uint64_t md_latency_ns{0ULL};
    uint64_t oe_latency_ns{2'500'000ULL}; // Default 2.5 ms round-trip order entry latency
    uint64_t pnl_sample_stride{64ULL};
    qe::book::QueueDepletionModel l2_queue_model{qe::book::QueueDepletionModel::ProRata};
};

struct VirtualOrder
{
    uint64_t strat_order_id{0ULL};
    uint64_t anchor_seq{0ULL};
    int64_t price{0};
    int64_t remaining_qty{0};
    int64_t qty_ahead{0};
    uint32_t tick_idx{0U};
    uint8_t side{0U};
    bool active{false};
};

template <qe::book::OrderBookView BookT, typename StrategyT, size_t MaxOpenOrders = 64U>
class MatchingEngine
{
public:
    class OrderContext
    {
    public:
        OrderContext(MatchingEngine& engine, uint64_t decision_ts) noexcept
            : engine_(engine), decision_ts_(decision_ts)
        {
        }

        [[nodiscard]] uint64_t submit_order(
            uint32_t instrument_id,
            qe::ipc::Side side,
            int64_t price,
            int64_t qty,
            bool is_ioc = false
        ) noexcept
        {
            const uint64_t oid = ++engine_.next_strat_order_id_;
            InFlightCommand cmd{};
            cmd.arrival_ts = decision_ts_ + engine_.cfg_.md_latency_ns + engine_.cfg_.oe_latency_ns;
            cmd.strat_order_id = oid;
            cmd.price = price;
            cmd.qty = qty;
            cmd.instrument_id = instrument_id;
            cmd.side = static_cast<uint8_t>(side);
            cmd.cmd_type = static_cast<uint8_t>(CommandType::SubmitOrder);
            cmd.is_ioc = is_ioc ? 1U : 0U;
            return engine_.scheduler_.schedule(cmd) ? oid : 0ULL;
        }

        [[nodiscard]] bool cancel_order(uint64_t strat_order_id) noexcept
        {
            InFlightCommand cmd{};
            cmd.arrival_ts = decision_ts_ + engine_.cfg_.md_latency_ns + engine_.cfg_.oe_latency_ns;
            cmd.strat_order_id = strat_order_id;
            cmd.cmd_type = static_cast<uint8_t>(CommandType::CancelOrder);
            return engine_.scheduler_.schedule(cmd);
        }

        [[nodiscard]] int64_t position() const noexcept { return engine_.ledger_.position(); }
        [[nodiscard]] bool kill_switched() const noexcept { return engine_.ledger_.kill_switched(); }

    private:
        MatchingEngine& engine_;
        uint64_t decision_ts_;
    };

    static_assert(qe::strategy::TradingStrategy<StrategyT, BookT, OrderContext>);

    MatchingEngine(BookT& book, StrategyT& strategy, RiskLedger& ledger, EngineConfig cfg = {}) noexcept
        : book_(book), strategy_(strategy), ledger_(ledger), cfg_(cfg)
    {
    }

    // Processes one market event strictly causally (drains due strategy commands first).
    inline void process_event(const qe::ipc::MarketEvent& ev) noexcept
    {
        ++events_processed_;

        // 1. Drain all in-flight strategy commands that arrived at or before ev.exchange_ts.
        InFlightCommand cmd{};
        while (scheduler_.pop_due(ev.exchange_ts, cmd))
        {
            execute_command(cmd);
        }

        // 2. Apply market event to book & update resting synthetic queue positions / fills.
        apply_market_update(ev);

        // 3. Evaluate strategy only on synced, complete atomic packets with valid two-sided BBO.
        const bool is_eop = (ev.flags & qe::ipc::EventFlags::END_OF_PACKET) != 0U;
        if (is_eop && book_.is_synced() &&
            book_.best_bid_tick() != qe::book::BitsetIndex::INVALID_TICK &&
            book_.best_ask_tick() != qe::book::BitsetIndex::INVALID_TICK)
        {
            OrderContext ctx(*this, ev.exchange_ts);
            strategy_.on_market_update(book_, ev, ctx);

            if (cfg_.pnl_sample_stride > 0ULL && (events_processed_ % cfg_.pnl_sample_stride) == 0ULL)
            {
                ledger_.record_pnl(ev.exchange_ts, book_.mid_price());
            }
        } 
    }

    // Allows tests/callers to manually inject an order at decision_ts (e.g, causality tests).
    [[nodiscard]] uint64_t schedule_manual_order(
        uint64_t decision_ts,
        uint32_t instrument_id,
        qe::ipc::Side side,
        int64_t price,
        int64_t qty,
        bool is_ioc = false
    ) noexcept
    {
        OrderContext ctx(*this, decision_ts);
        return ctx.submit_order(instrument_id, side, price, qty, is_ioc);
    }

    [[nodiscard]] uint64_t events_processed() const noexcept { return events_processed_; }
    [[nodiscard]] size_t open_order_count() const noexcept
    {
        size_t n = 0U;
        for (const auto& vo : open_orders_)
        {
            if (vo.active) ++n;
        }
        return n;
    }

    [[nodiscard]] const VirtualOrder* find_open_order(uint64_t strat_order_id) const noexcept
    {
        for (const auto& vo : open_orders_)
        {
            if (vo.active && vo.strat_order_id == strat_order_id) return &vo;
        }
        return nullptr;
    }

private:
    inline void record_fill(uint64_t ts, qe::ipc::Side side, int64_t price, int64_t qty, bool is_maker) noexcept
    {
        ledger_.on_fill(ts, side, price, qty, is_maker);
        strategy_.on_fill(price, qty, side, is_maker);
        const int64_t mid = book_.mid_price();
        if (mid > 0) ledger_.record_pnl(ts, mid);
    }

    inline void execute_command(const InFlightCommand& cmd) noexcept
    {
        if (cmd.cmd_type == static_cast<uint8_t>(CommandType::CancelOrder))
        {
            for (auto& vo : open_orders_)
            {
                if (vo.active && vo.strat_order_id == cmd.strat_order_id)
                {
                    vo.active = false;
                    return;
                }
            }
            return;
        }

        const auto side = static_cast<qe::ipc::Side>(cmd.side);
        if (!ledger_.can_submit(side, cmd.qty)) return;

        int64_t remaining = cmd.qty;

        // Taker sweep against opposite resting book levels (exact multi-level slippage).
        if (side == qe::ipc::Side::Bid)
        {
            uint32_t ask_tick = book_.best_ask_tick();
            while (remaining > 0 && ask_tick != qe::book::BitsetIndex::INVALID_TICK)
            {
                const int64_t lvl_px = book_.mapper().tick_to_price(ask_tick);
                if (lvl_px > cmd.price) break;
                const int64_t avail = book_.ask_qty_at(ask_tick);
                if (avail > 0)
                {
                    const int64_t fill_qty = std::min(remaining, avail);
                    record_fill(cmd.arrival_ts, side, lvl_px, fill_qty, /*is_maker=*/false);
                    remaining -= fill_qty;
                }
                ask_tick = book_.ask_bits().find_next_higher(ask_tick);
            }
        }
        else if (side == qe::ipc::Side::Ask)
        {
            uint32_t bid_tick = book_.best_bid_tick();
            while (remaining > 0 && bid_tick != qe::book::BitsetIndex::INVALID_TICK)
            {
                const int64_t lvl_px = book_.mapper().tick_to_price(bid_tick);
                if (lvl_px < cmd.price) break;
                const int64_t avail = book_.bid_qty_at(bid_tick);
                if (avail > 0)
                {
                    const int64_t fill_qty = std::min(remaining, avail);
                    record_fill(cmd.arrival_ts, side, lvl_px, fill_qty, /*is_maker=*/false);
                    remaining -= fill_qty;
                }
                bid_tick = book_.bid_bits().find_next_lower(bid_tick);
            }
        }

        if (remaining <= 0 || cmd.is_ioc != 0U) return;

        // Park residual limit order at tail of its price level queue.
        const uint32_t tick = book_.mapper().price_to_tick(cmd.price);
        if (tick == qe::book::BitsetIndex::INVALID_TICK) return;

        for (auto& vo : open_orders_)
        {
            if (!vo.active)
            {
                vo.strat_order_id = cmd.strat_order_id;
                if constexpr (std::is_same_v<BookT, qe::book::MboBook>)
                {
                    vo.anchor_seq = book_.current_insert_seq();
                }
                else
                {
                    vo.anchor_seq = 0ULL;
                }
                vo.price = cmd.price;
                vo.remaining_qty = remaining;
                vo.qty_ahead = (side == qe::ipc::Side::Bid) ? book_.bid_qty_at(tick) : book_.ask_qty_at(tick);
                vo.tick_idx = tick;
                vo.side = cmd.side;
                vo.active = true;
                return;
            }
        }
    }

    inline void cancel_all_open_orders() noexcept
    {
        for (auto& vo : open_orders_) vo.active = false;
    }

    inline void check_price_through_fills(uint64_t ts) noexcept
    {
        const uint32_t best_bid = book_.best_bid_tick();
        const uint32_t best_ask = book_.best_ask_tick();

        for (auto& vo : open_orders_)
        {
            if (!vo.active) continue;
            const bool bid_crossed = (vo.side == static_cast<uint8_t>(qe::ipc::Side::Bid)) &&
                                     (best_ask != qe::book::BitsetIndex::INVALID_TICK && best_ask <= vo.tick_idx);
            const bool ask_crossed = (vo.side == static_cast<uint8_t>(qe::ipc::Side::Ask)) &&
                                     (best_bid != qe::book::BitsetIndex::INVALID_TICK && best_bid >= vo.tick_idx);

            if (bid_crossed || ask_crossed)
            {
                const int64_t fill_qty = vo.remaining_qty;
                vo.remaining_qty = 0;
                vo.active = false;
                record_fill(ts, static_cast<qe::ipc::Side>(vo.side), vo.price, fill_qty, /*is_maker=*/true);
            }
        }
    }

    inline void apply_trade_to_open_orders(uint64_t ts, int64_t trade_price, int64_t trade_qty) noexcept
    {
        if (trade_qty <= 0) return;
        const uint32_t trade_tick = book_.mapper().price_to_tick(trade_price);

        for (auto& vo : open_orders_)
        {
            if (!vo.active) continue;
            const bool is_bid = (vo.side == static_cast<uint8_t>(qe::ipc::Side::Bid));

            // Strictly through our limit price -> full maker fill guranteed.
            if ((is_bid && trade_price < vo.price) || (!is_bid && trade_price > vo.price))
            {
                const int64_t fill_qty = vo.remaining_qty;
                vo.remaining_qty = 0;
                vo.active = false;
                record_fill(ts, static_cast<qe::ipc::Side>(vo.side), vo.price, fill_qty, /*is_maker=*/true);
                continue;
            }

            // At our exact limit price -> FIFO drain qty_ahead first, then fill our order.
            if (trade_tick != qe::book::BitsetIndex::INVALID_TICK && trade_tick == vo.tick_idx)
            {
                if (trade_qty <= vo.qty_ahead)
                {
                    vo.qty_ahead -= trade_qty;
                }
                else
                {
                    const int64_t overflow = trade_qty - vo.qty_ahead;
                    vo.qty_ahead = 0;
                    const int64_t fill_qty = std::min(vo.remaining_qty, overflow);
                    vo.remaining_qty -= fill_qty;
                    if (vo.remaining_qty == 0) vo.active = false;
                    record_fill(ts, static_cast<qe::ipc::Side>(vo.side), vo.price, fill_qty, /*is_maker=*/true);
                }
            }
        }
    }

    inline void apply_market_update(const qe::ipc::MarketEvent& ev) noexcept
    {
        const auto type = static_cast<qe::ipc::EventType>(ev.event_type);

        if constexpr (std::is_same_v<BookT, qe::book::MboBook>)
        {
            book_.track_sequence(ev);
            const auto side = static_cast<qe::ipc::Side>(ev.side);
            switch(type)
            {
            case qe::ipc::EventType::BookClear:
                book_.clear();
                cancel_all_open_orders();
                break;
            case qe::ipc::EventType::Add:
                if (book_.add_order(ev.order_id, side, ev.price, ev.qty))
                {
                    check_price_through_fills(ev.exchange_ts);
                }
                break;
            case qe::ipc::EventType::Cancel:
            {
                const qe::book::MboCancelResult c = book_.cancel_order(ev.order_id);
                if (c.found)
                {
                    for (auto& vo : open_orders_)
                    {
                        if (vo.active && vo.side == static_cast<uint8_t>(c.side) &&
                            vo.tick_idx == c.tick && c.order_seq <= vo.anchor_seq)
                        {
                            vo.qty_ahead = std::max<int64_t>(0, vo.qty_ahead - c.cancelled_qty);
                        }
                    }
                }
                break;
            }
            case qe::ipc::EventType::Modify:
            {
                const qe::book::MboModifyResult m = book_.modify_order(ev.order_id, ev.price, ev.qty);
                if (m.found && m.removed_ahead_qty > 0)
                {
                    for (auto& vo : open_orders_)
                    {
                        if (vo.active && vo.side == static_cast<uint8_t>(m.side) &&
                            vo.tick_idx == m.old_tick && m.old_order_seq <= vo.anchor_seq)
                        {
                            vo.qty_ahead = std::max<int64_t>(0, vo.qty_ahead - m.removed_ahead_qty);
                        }
                    }
                }
                if (m.found) check_price_through_fills(ev.exchange_ts);
                break;
            }
            case qe::ipc::EventType::Trade:
                apply_trade_to_open_orders(ev.exchange_ts, ev.price, ev.qty);
                break;
            case qe::ipc::EventType::Heartbeat:
            case qe::ipc::EventType::LevelUpdate:
            case qe::ipc::EventType::EndOfStream:
                break;
            }
        }
        else if constexpr (std::is_same_v<BookT, qe::book::MbpBook>)
        {
            if (type == qe::ipc::EventType::BookClear)
            {
                (void)book_.apply_event(ev);
                cancel_all_open_orders();
                return;
            }
            const qe::book::MbpLevelDelta d = book_.apply_event(ev);
            if (type == qe::ipc::EventType::LevelUpdate && d.valid)
            {
                for (auto& vo : open_orders_)
                {
                    if (vo.active && vo.side == static_cast<uint8_t>(d.side) && vo.tick_idx == d.tick)
                    {
                        vo.qty_ahead = qe::book::update_l2_queue_ahead(
                            vo.qty_ahead, d.old_qty, d.new_qty, cfg_.l2_queue_model
                        );
                    }
                }
                check_price_through_fills(ev.exchange_ts);
            }
            else if (type == qe::ipc::EventType::Trade)
            {
                apply_trade_to_open_orders(ev.exchange_ts, ev.price, ev.qty);
            }
        }
    }

    BookT& book_;
    StrategyT& strategy_;
    RiskLedger& ledger_;
    EngineConfig cfg_{};
    LatencyScheduler<1024U> scheduler_{};
    std::array<VirtualOrder, MaxOpenOrders> open_orders_{};
    uint64_t next_strat_order_id_{0ULL};
    uint64_t events_processed_{0ULL};
};

} // namespace qe::engine