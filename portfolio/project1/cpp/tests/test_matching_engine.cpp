#include "qe/book/mbo_book.hpp"
#include "qe/book/mbp_book.hpp"
#include "qe/engine/matching_engine.hpp"
#include "qe/engine/risk_ledger.hpp"
#include "qe/strategy/obi_market_maker.hpp"
#include "qe/util/alloc_guard.hpp"

#include <cstdint>
#include <gtest/gtest.h>

namespace
{

using namespace qe::book;
using namespace qe::engine;
using namespace qe::ipc;
using namespace qe::strategy;
using namespace qe::util;

constexpr int64_t TICK = 1'000'000LL; // $0.01
constexpr int64_t BASE = 90'000LL * FIXED_POINT_SCALE;

struct NoopStrategy
{
    template <OrderBookView BookT, typename CtxT>
    void on_market_update(const BookT&, const MarketEvent&, CtxT&) noexcept {}
    void on_fill(int64_t, int64_t, Side, bool) noexcept { ++fills; }
    uint64_t fills{0ULL};
};

MarketEvent make_ev(uint64_t ts, uint64_t seq, EventType type, Side side, uint64_t oid, int64_t tick_off, int64_t qty)
{
    MarketEvent ev{};
    ev.exchange_ts = ts;
    ev.seq_num = seq;
    ev.order_id = oid;
    ev.price = BASE + tick_off * TICK;
    ev.qty = qty;
    ev.instrument_id = 1U;
    ev.flags = EventFlags::END_OF_PACKET;
    ev.event_type = static_cast<uint8_t>(type);
    ev.side = static_cast<uint8_t>(side);
    return ev;
}

TEST(MatchingEngineTest, ZeroLookAheadBiasAndMultiLevelTakerSlippage)
{
    MboBook book(BASE, TICK, 1024U);
    NoopStrategy strat;
    RiskConfig rcfg{};
    rcfg.taker_fee_bps_x100 = 0; // Zero fee for exact slippage check.
    RiskLedger ledger(rcfg);
    EngineConfig ecfg{};
    ecfg.oe_latency_ns = 2'500ULL;
    MatchingEngine<MboBook, NoopStrategy> engine(book, strat, ledger, ecfg);

    ScopedZeroAllocGuard guard(true);

    // Ask ladder at t=1000: 1.0 @ tick 101, 2.0 @ tick 105.
    engine.process_event(make_ev(1000, 1, EventType::Add, Side::Bid, 1, 100, 5 * FIXED_POINT_SCALE));
    engine.process_event(make_ev(1000, 2, EventType::Add, Side::Ask, 2, 101, 1 * FIXED_POINT_SCALE));
    engine.process_event(make_ev(1000, 3, EventType::Add, Side::Ask, 3, 105, 2 * FIXED_POINT_SCALE));

    // Strategy sends IOC buy 3.0 up to tick 105 at t=1000 -> arrives at t=3500.
    ASSERT_NE(engine.schedule_manual_order(1000, 1U, Side::Bid, BASE + 105 * TICK, 3 * FIXED_POINT_SCALE, true), 0ULL);

    // At t=2000 (BEFORE arrival), ask at tick 101 is cancelled -> only tick 105 (2.0) remains!
    engine.process_event(make_ev(2000, 4, EventType::Cancel, Side::Ask, 2, 0, 0));
    EXPECT_EQ(ledger.total_fills(), 0ULL); // Must NOT have filled early (no look-ahead bias!).

    // At t=3500, command arrives and fills 2.0 @ tick 105 (1.0 unfilled IOC remainder expires).
    engine.process_event(make_ev(3500, 5, EventType::Heartbeat, Side::Unknown, 0, 0, 0));
    EXPECT_EQ(ledger.position(), 2 * FIXED_POINT_SCALE);
    EXPECT_EQ(ledger.total_fills(), 1ULL);
    EXPECT_EQ(ledger.fills_data()[0].price, BASE + 105 * TICK);
    EXPECT_EQ(ledger.cash_scaled(), -calc_notional_scaled(BASE + 105 * TICK, 2 * FIXED_POINT_SCALE));
    EXPECT_EQ(guard.violations(), 0ULL);
}

TEST(MatchingEngineTest, ExactL3FifoQueueAdvancementAndPartialMakerFill)
{
    MboBook book(BASE, TICK, 1024U);
    NoopStrategy strat;
    RiskLedger ledger;
    EngineConfig ecfg{};
    ecfg.oe_latency_ns = 100ULL;
    MatchingEngine<MboBook, NoopStrategy> engine(book, strat, ledger, ecfg);

    ScopedZeroAllocGuard guard(true);

    // Resting bid order 1 (qty=10) at tick 100, ask at tick 102.
    engine.process_event(make_ev(100, 1, EventType::Add, Side::Bid, 1, 100, 10 * FIXED_POINT_SCALE));
    engine.process_event(make_ev(100, 2, EventType::Add, Side::Ask, 2, 102, 10 * FIXED_POINT_SCALE));

    // Strategy submits passive bid qty=5 at tick 100 -> arrives at t=200 with qty_ahead=10.
    const uint64_t soid = engine.schedule_manual_order(100, 1U, Side::Bid, BASE + 100 * TICK, 5 * FIXED_POINT_SCALE, false);
    engine.process_event(make_ev(200, 3, EventType::Heartbeat, Side::Unknown, 0, 0, 0));
    const VirtualOrder* vo = engine.find_open_order(soid);
    ASSERT_NE(vo, nullptr);
    EXPECT_EQ(vo->qty_ahead, 10 * FIXED_POINT_SCALE);

    // Order 3 (qty=20) joins BEHIND us at tick 100, then cancels -> qty_ahead must NOT shrink.
    engine.process_event(make_ev(300, 4, EventType::Add, Side::Bid, 3, 100, 20 * FIXED_POINT_SCALE));
    engine.process_event(make_ev(400, 5, EventType::Cancel, Side::Bid, 3, 0, 0));
    EXPECT_EQ(vo->qty_ahead, 10 * FIXED_POINT_SCALE);

    // Order 1 (AHEAD of us) reduces from 10 -> 4 -> qty_ahead must drop from 10 -> 4.
    engine.process_event(make_ev(500, 6, EventType::Modify, Side::Bid, 1, 100, 4 * FIXED_POINT_SCALE));
    EXPECT_EQ(vo->qty_ahead, 4 * FIXED_POINT_SCALE);

    // Trade of 7 at tick 100 drains remaining 4 ahead + fills 3 of our 5 (leaving 2 resting).
    engine.process_event(make_ev(600, 7, EventType::Trade, Side::Bid, 0, 100, 7 * FIXED_POINT_SCALE));
    EXPECT_EQ(ledger.position(), 3 * FIXED_POINT_SCALE);
    EXPECT_EQ(ledger.maker_fills(), 1ULL);
    EXPECT_EQ(vo->qty_ahead, 0);
    EXPECT_EQ(vo->remaining_qty, 2 * FIXED_POINT_SCALE);
    EXPECT_EQ(guard.violations(), 0ULL);
}

TEST(MatchingEngineTest, L2MbpEndToEndWithObiStrategyZeroAlloc)
{
    MbpBook book(BASE, TICK);
    ObiStrategyConfig scfg{};
    scfg.entry_threshold = 0.25;
    scfg.cooldown_ns = 100ULL;
    scfg.passive_maker = false; // Aggressive IOC taker on OBI signal.
    ObiMarketMaker strat(scfg);

    RiskLedger ledger;
    EngineConfig ecfg{};
    ecfg.oe_latency_ns = 50ULL;
    ecfg.pnl_sample_stride = 1ULL;
    MatchingEngine<MbpBook, ObiMarketMaker> engine(book, strat, ledger, ecfg);

    ScopedZeroAllocGuard guard(true);

    // Heavy bid imbalance: Bid 90 @ tick 100, Ask 10 @ tick 101 -> OBI = +0.8 >= 0.25 -> triggers IOC Buy.
    engine.process_event(make_ev(100, 1, EventType::LevelUpdate, Side::Bid, 0, 100, 90 * FIXED_POINT_SCALE));
    engine.process_event(make_ev(100, 2, EventType::LevelUpdate, Side::Ask, 0, 101, 10 * FIXED_POINT_SCALE));
    engine.process_event(make_ev(200, 3, EventType::Heartbeat, Side::Unknown, 0, 0, 0));

    EXPECT_EQ(ledger.position(), scfg.order_qty);
    EXPECT_EQ(ledger.taker_fills(), 1ULL);
    EXPECT_GE(ledger.pnl_count(), 1U);
    EXPECT_EQ(guard.violations(), 0ULL);
}

} // namespace