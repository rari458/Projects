#include "qe/book/bitset_index.hpp"
#include "qe/book/flat_order_map.hpp"
#include "qe/book/order_pool.hpp"
#include "qe/util/alloc_guard.hpp"
#include "qe/util/barrett_div.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <unordered_map>
#include <vector>

namespace
{

using namespace qe::book;
using namespace qe::util;

TEST(AllocGuardTest, CatchesForbiddenAllocationAndPassesCleanScope)
{
    {
        ScopedZeroAllocGuard guard(/*abort_on_violation=*/false);
        int* p = new int(42);
        asm volatile("" : "+r"(p) : : "memory"); // Defeats C++14 N3664 allocation elision.
        EXPECT_EQ(guard.violations(), 1ULL);
        delete p;
    }

    {
        ScopedZeroAllocGuard guard(/*abort_on_violation=*/true);
        uint64_t acc = 0;
        for (uint64_t i = 0; i < 1000; ++i) acc += i;
        EXPECT_EQ(acc, 499500ULL);
        EXPECT_EQ(guard.violations(), 0ULL);
    }
}

TEST(BarrettDivTest, ExactTickMappingAcrossTickSizesAndNegativeBase)
{
    const std::vector<int64_t> tick_sizes = {1LL, 2LL, 3LL, 7LL, 10LL, 1'000'000LL, 50'000'000LL};
    for (int64_t ts: tick_sizes)
    {
        const int64_t base = -1000LL *ts; // Verifies negative spread pricing without UB.
        FastTickMapper mapper(base, ts, BitsetIndex::NUM_TICKS);

        ScopedZeroAllocGuard guard(true);
        EXPECT_EQ(mapper.price_to_tick(base - 1LL), FastTickMapper::INVALID_TICK);
        EXPECT_EQ(mapper.price_to_tick(base + static_cast<int64_t>(BitsetIndex::NUM_TICKS) * ts), FastTickMapper::INVALID_TICK);

        for (uint32_t t : {0U, 1U, 63U, 64U, 4095U, 4096U, 32768U, 65534U, 65535U})
        {
            const int64_t p = mapper.tick_to_price(t);
            EXPECT_EQ(mapper.price_to_tick(p), t);
            if (ts > 1LL)
            {
                EXPECT_EQ(mapper.price_to_tick(p + ts - 1LL), t);
            }
        }
    }
}

TEST(BitsetIndexTest, WordBoundariesNavigationAndSparseClear)
{
    BitsetIndex bs;
    const std::vector<uint32_t> ticks = {0U, 1U, 63U, 64U, 4095U, 4096U, 65534U, 65535U};

    ScopedZeroAllocGuard guard(true);
    EXPECT_TRUE(bs.empty());
    EXPECT_EQ(bs.find_highest(), BitsetIndex::INVALID_TICK);
    EXPECT_EQ(bs.find_lowest(), BitsetIndex::INVALID_TICK);

    for (uint32_t t : ticks) bs.set(t);
    EXPECT_EQ(bs.find_lowest(), 0U);
    EXPECT_EQ(bs.find_highest(), 65535U);

    // Walk ascending via find_next_higher
    uint32_t cur = bs.find_lowest();
    for (size_t i = 0; i < ticks.size(); ++i)
    {
        ASSERT_EQ(cur, ticks[i]);
        cur = bs.find_next_higher(cur);
    }
    EXPECT_EQ(cur, BitsetIndex::INVALID_TICK);

    // Walk descending via find_next_lower
    cur = bs.find_highest();
    for (size_t i = ticks.size(); i-- > 0;)
    {
        ASSERT_EQ(cur, ticks[i]);
        cur = bs.find_next_lower(cur);
    }
    EXPECT_EQ(cur, BitsetIndex::INVALID_TICK);

    // Clear endpoints and confirm next BBO updates in O(1)
    bs.clear(0U);
    bs.clear(65535U);
    EXPECT_EQ(bs.find_lowest(), 1U);
    EXPECT_EQ(bs.find_highest(), 65534U);
    
    uint32_t visited = 0U;
    bs.clear_all_with([&](uint32_t) noexcept { ++visited; });
    EXPECT_EQ(visited, 6U);
    EXPECT_TRUE(bs.empty());
}

TEST(OrderPoolTest, AllocateExhaustReuseZeroAlloc)
{
    OrderPool pool(4U);

    ScopedZeroAllocGuard guard(true);
    const uint32_t a = pool.allocate();
    const uint32_t b = pool.allocate();
    const uint32_t c = pool.allocate();
    const uint32_t d = pool.allocate();
    EXPECT_NE(a, NULL_IDX);
    EXPECT_EQ(pool.active_count(), 4U);
    EXPECT_EQ(pool.allocate(), NULL_IDX);

    pool.deallocate(b);
    EXPECT_EQ(pool.active_count(), 3U);
    EXPECT_EQ(pool.allocate(), b); // LIFO reuse for hot cache locality.
    EXPECT_EQ(pool.active_count(), 4U);

    pool.deallocate(a);
    pool.deallocate(c);
    pool.deallocate(d);
    pool.deallocate(b);
    EXPECT_EQ(pool.active_count(), 0U);
}

TEST(FlatOrderMapTest, MillionCycleChurnBackwardShiftIntegrity)
{
    // Small table (512 max -> 1024 slots) hammered with 1M add/cancel cycles to verify zero tombstones.
    constexpr size_t MAX_ACTIVE = 256U;
    FlatOrderMap map(512U);
    std::unordered_map<uint64_t, uint32_t> oracle;
    oracle.reserve(512U);

    // Pre-allocate active key tracking ring outside the zero-alloc scope.
    std::vector<uint64_t> active_keys;
    active_keys.reserve(MAX_ACTIVE);

    uint64_t next_id = 1ULL;
    uint64_t rng = 0xDEADBEEFCAFEBABEULL;
    auto next_rand = [&]() noexcept -> uint64_t
    {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 0x2545F4914F6CDD1DULL;
    };

    // First verify equivalence against std::unordered_map over 50k mixed ops.
    for (int step = 0; step < 50'000; ++step)
    {
        if (active_keys.size() < MAX_ACTIVE && (active_keys.empty() || (next_rand() & 1ULL) == 0ULL))
        {
            const uint64_t id = next_id++;
            const uint32_t val = static_cast<uint32_t>((id % 100'000ULL) + 1ULL);
            ASSERT_TRUE(map.insert(id, val));
            oracle.emplace(id, val);
            active_keys.push_back(id);
        }
        else
        {
            const size_t idx = static_cast<size_t>(next_rand() % active_keys.size());
            const uint64_t id = active_keys[idx];
            active_keys[idx] = active_keys.back();
            active_keys.pop_back();

            ASSERT_EQ(map.erase(id), oracle.at(id));
            oracle.erase(id);
            ASSERT_EQ(map.find(id), NULL_IDX);
        }
    }
    ASSERT_EQ(map.size(), oracle.size());
    for (const auto& [k, v] : oracle) ASSERT_EQ(map.find(k), v);

    // Now run 1,000,000 pure zero-alloc add/erase cycles.
    map.clear();
    active_keys.clear();
    {
        ScopedZeroAllocGuard guard(true);
        for (uint64_t step = 0; step < 1'000'000ULL; ++step)
        {
            if (active_keys.size() < MAX_ACTIVE)
            {
                const uint64_t id = next_id++;
                const uint32_t val = static_cast<uint32_t>((step & 0xFFFFU) + 1U);
                ASSERT_TRUE(map.insert(id, val));
                active_keys.push_back(id);
            }
            else
            {
                const size_t idx = static_cast<size_t>(next_rand() % active_keys.size());
                const uint64_t id = active_keys[idx];
                active_keys[idx] = active_keys.back();
                active_keys.pop_back();
                ASSERT_NE(map.erase(id), NULL_IDX);
            }
        }
        EXPECT_EQ(guard.violations(), 0ULL);
    }
}

} // namespace
