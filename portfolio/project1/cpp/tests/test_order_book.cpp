#include "qe/book/mbo_book.hpp"
#include "qe/book/mbp_book.hpp"
#include "qe/util/alloc_guard.hpp"

#include <cstdint>
#include <gtest/gtest.h>

namespace
{


using namespace qe::book;
using namespace qe::ipc;
using namespace qe::util;

constexpr int64_t TICK = 1'000'000LL; // $0.01 in 1e8 fixed-point
constexpr int64_t BASE = 90'000LL * FIXED_POINT_SCALE;

TEST(MboBookTest, FifoPriorityModifyRulesAndBboTransitions)
{
    MboBook book(BASE, TICK, 1024U);

    ScopedZeroAllocGuard guard(true);

    const int64_t p100 = BASE + 100LL * TICK;
    const int64_t p102 = BASE + 102LL * TICK;
    const int64_t p105 = BASE + 105LL * TICK;

    ASSERT_TRUE(book.add_order(1ULL, Side::Bid, p100, 10LL * FIXED_POINT_SCALE));
    ASSERT_TRUE(book.add_order(2ULL, Side::Bid, p100, 20LL * FIXED_POINT_SCALE));
    ASSERT_TRUE(book.add_order(3ULL, Side::Ask, p102, 5LL * FIXED_POINT_SCALE));
    ASSERT_TRUE(book.add_order(4ULL, Side::Ask, p105, 15LL * FIXED_POINT_SCALE));

    EXPECT_EQ(book.best_bid_tick(), 100U);
    EXPECT_EQ(book.best_ask_tick(), 102U);
    EXPECT_EQ(book.best_bid_qty(), 30LL * FIXED_POINT_SCALE);
    EXPECT_EQ(book.mid_price(), BASE + 101LL * TICK);

    // Qty reduction at same price preserves head priority (order 1 stays ahead of order 2).
    const MboModifyResult m1 = book.modify_order(1ULL, p100, 4LL * FIXED_POINT_SCALE);
    EXPECT_TRUE(m1.found);
    EXPECT_FALSE(m1.priority_lost);
    EXPECT_EQ(m1.removed_ahead_qty, 6LL * FIXED_POINT_SCALE);
    EXPECT_EQ(book.order_at(book.level_at(Side::Bid, 100U).head_idx).order_id, 1ULL);
    EXPECT_EQ(book.best_bid_qty(), 24LL * FIXED_POINT_SCALE);

    // Qty increase at same price for forfeits priority (order 1 moves behind order 2).
    const MboModifyResult m2 = book.modify_order(1ULL, p100, 12LL * FIXED_POINT_SCALE);
    EXPECT_TRUE(m2.found);
    EXPECT_TRUE(m2.priority_lost);
    EXPECT_EQ(m2.removed_ahead_qty, 4LL * FIXED_POINT_SCALE);
    EXPECT_EQ(book.order_at(book.level_at(Side::Bid, 100U).head_idx).order_id, 2ULL);
    EXPECT_EQ(book.order_at(book.level_at(Side::Bid, 100U).tail_idx).order_id, 1ULL);
    EXPECT_EQ(book.best_bid_qty(), 32LL * FIXED_POINT_SCALE);

    // Cancel best ask (tick 102) -> BBO jumps directly across empty gap to tick 105.
    const MboCancelResult c = book.cancel_order(3ULL);
    EXPECT_TRUE(c.found);
    EXPECT_EQ(book.best_ask_tick(), 105U);
    EXPECT_EQ(book.best_ask_qty(), 15LL * FIXED_POINT_SCALE);

    // OOB spoof bid ignored without affecting BBO; later cancel is a clean no-op.
    EXPECT_FALSE(book.add_order(999ULL, Side::Bid, BASE - TICK, FIXED_POINT_SCALE));
    EXPECT_EQ(book.out_of_bounds_count(), 1ULL);
    EXPECT_FALSE(book.cancel_order(999ULL).found);
    EXPECT_EQ(book.unknown_order_count(), 1ULL);

    EXPECT_EQ(guard.violations(), 0ULL);
}

TEST(MboBookTest, GapDetectionSelfHealingSnapshotAndImbalance)
{
    MboBook book(BASE, TICK, 1024U);

    ScopedZeroAllocGuard guard(true);

    auto make_mbo = [&](uint64_t seq, EventType type, Side side, uint64_t oid, int64_t tick_off, int64_t qty, uint16_t flags)
    {
        MarketEvent  ev{};
        ev.seq_num = seq;
        ev.order_id = oid;
        ev.price = BASE + tick_off * TICK;
        ev.qty = qty;
        ev.flags = flags;
        ev.side = static_cast<uint8_t>(side);
        ev.event_type = static_cast<uint8_t>(type);
        return ev;
    };

    book.apply_event(make_mbo(1ULL, EventType::Add, Side::Bid, 10ULL, 50, 30, EventFlags::END_OF_PACKET));
    book.apply_event(make_mbo(2ULL, EventType::Add, Side::Ask, 11ULL, 55, 10, EventFlags::END_OF_PACKET));
    EXPECT_TRUE(book.is_synced());
    EXPECT_DOUBLE_EQ(book.order_book_imbalance(5U), 0.5); // (30 - 10) / (30 + 10)

    // Sequence gap (2 -> 10) marks book unsynced.
    book.apply_event(make_mbo(10ULL, EventType::Add, Side::Bid, 12ULL, 49, 5, EventFlags::END_OF_PACKET));
    EXPECT_FALSE(book.is_synced());
    EXPECT_EQ(book.gap_count(), 1ULL);

    // Self-healing protocol: BookClear -> Snapshot entries -> SNAPSHOT_END.
    book.apply_event(make_mbo(11ULL, EventType::BookClear, Side::Unknown, 0ULL, 0, 0, EventFlags::SNAPSHOT_START));
    EXPECT_EQ(book.active_orders(), 0U);
    EXPECT_EQ(book.best_bid_tick(), MboBook::INVALID_TICK);
    EXPECT_FALSE(book.is_synced());

    book.apply_event(make_mbo(12ULL, EventType::Add, Side::Bid, 20ULL, 60, 100, EventFlags::NONE));
    book.apply_event(make_mbo(13ULL, EventType::Add, Side::Ask, 21ULL, 61, 100, EventFlags::SNAPSHOT_END));
    EXPECT_TRUE(book.is_synced());
    EXPECT_EQ(book.active_orders(), 2U);
    EXPECT_EQ(book.best_bid_tick(), 60U);
    EXPECT_EQ(book.best_ask_tick(), 61U);
    EXPECT_DOUBLE_EQ(book.order_book_imbalance(1U), 0.0);

    EXPECT_EQ(guard.violations(), 0ULL);
}

TEST(MbpBookTest, LevelUpdatesSparseImbalanceAndOverflowProofQueueDepletion)
{
    MbpBook book(BASE, TICK);

    ScopedZeroAllocGuard guard(true);

    const MbpLevelDelta d1 = book.update_level(Side::Bid, BASE + 1000LL * TICK, 50LL * FIXED_POINT_SCALE);
    const MbpLevelDelta d2 = book.update_level(Side::Bid, BASE + 200LL * TICK, 25LL * FIXED_POINT_SCALE);
    const MbpLevelDelta d3 = book.update_level(Side::Ask, BASE + 1005LL * TICK, 25LL * FIXED_POINT_SCALE);
    EXPECT_TRUE(d1.valid && d2.valid && d3.valid);

    EXPECT_EQ(book.best_bid_tick(), 1000U);
    EXPECT_EQ(book.best_ask_tick(), 1005U);
    // Top-2 OBI: (50 + 25 - 25) / (50 + 25 + 25) = 0.5
    EXPECT_DOUBLE_EQ(book.order_book_imbalance(2U), 0.5);

    // Zeroing best bid jumps directly across an 800-tick gap to tick 200.
    (void)book.update_level(Side::Bid, BASE + 1000LL * TICK, 0);
    EXPECT_EQ(book.best_bid_tick(), 200U);

    // OOB update ignored safely.
    EXPECT_FALSE(book.update_level(Side::Ask, BASE + 70'000LL * TICK, FIXED_POINT_SCALE).valid);
    EXPECT_EQ(book.out_of_bounds_count(), 1ULL);

    // Queue depletion models with large 1e8-scaled values (would overflow int64 without uint128).
    const int64_t old_lvl = 1000LL * FIXED_POINT_SCALE;  // 1e11
    const int64_t new_lvl = 600LL * FIXED_POINT_SCALE;   // 6e10 (delta = 4e10)
    const int64_t ahead = 500LL * FIXED_POINT_SCALE;     // 5e10

    EXPECT_EQ(update_l2_queue_ahead(ahead, old_lvl, new_lvl, QueueDepletionModel::Conservative), ahead);
    EXPECT_EQ(update_l2_queue_ahead(ahead, old_lvl, new_lvl, QueueDepletionModel::ProRata), 300LL * FIXED_POINT_SCALE);
    EXPECT_EQ(update_l2_queue_ahead(ahead, old_lvl, new_lvl, QueueDepletionModel::Optimistic), 100LL * FIXED_POINT_SCALE);

    book.clear();
    EXPECT_EQ(book.best_bid_tick(), MbpBook::INVALID_TICK);
    EXPECT_EQ(book.best_ask_tick(), MbpBook::INVALID_TICK);
    EXPECT_EQ(guard.violations(), 0ULL);
}

} // namespace