#include "qe/book/mbo_book.hpp"
#include "qe/engine/matching_engine.hpp"
#include "qe/engine/risk_ledger.hpp"
#include "qe/ipc/clock.hpp"
#include "qe/strategy/obi_market_maker.hpp"
#include "qe/util/alloc_guard.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace qe::book;
using namespace qe::engine;
using namespace qe::ipc;
using namespace qe::strategy;
using namespace qe::util;

namespace
{

__attribute__((noinline)) void run_hot_loop(
    MatchingEngine<MboBook, ObiMarketMaker>& engine,
    const MarketEvent* events, size_t count
) noexcept
{
    ScopedZeroAllocGuard guard(/*abort_on_violation=*/true);
    for (size_t i = 0; i < count; ++i)
    {
        engine.process_event(events[i]);
    }
}

} // namespace

int main(int argc, char** argv)
{
    size_t num_events = 200'000U;
    if (argc >= 2) num_events = static_cast<size_t>(std::strtoull(argv[1], nullptr, 10));

    constexpr int64_t TICK = 1'000'000LL; // $0.01
    constexpr int64_t BASE = 90'000LL * FIXED_POINT_SCALE;

    // 1. Pre-allocate synthetic L3 market stream (strictly outside hot loop).
    std::vector<MarketEvent> tape;
    tape.reserve(num_events);

    uint64_t rng = 0x123456789ABCDEF0ULL;
    auto next_rand = [&]() -> uint64_t
    {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 0x2545F4914F6CDD1DULL;
    };

    uint64_t next_oid = 1ULL;
    uint64_t live_min_oid = 1ULL;
    int64_t mid_tick = 32'768LL;

    for (size_t i = 0; i < num_events; ++i)
    {
        MarketEvent ev{};
        ev.exchange_ts = 1'700'000'000'000'000'000ULL + static_cast<uint64_t>(i) * 500ULL;
        ev.seq_num = static_cast<uint64_t>(i) + 1ULL;
        ev.instrument_id = 1U;
        ev.exchange_id = 1U;
        ev.flags = EventFlags::END_OF_PACKET;

        const uint64_t r = next_rand();
        if (i < 500U || (r % 10U) < 5U)
        {
            const bool is_bid = (r & 16ULL) != 0ULL;
            const int64_t offset = static_cast<int64_t>((r >> 8) % 20ULL) + 1LL;
            ev.event_type = static_cast<uint8_t>(EventType::Add);
            ev.side = static_cast<uint8_t>(is_bid ? Side::Bid : Side::Ask);
            ev.order_id = next_oid++;
            ev.price = BASE + (is_bid ? (mid_tick - offset) : (mid_tick + offset)) * TICK;
            ev.qty = static_cast<int64_t>(((r >> 16) % 5ULL) + 1ULL) * (FIXED_POINT_SCALE / 10);
        }
        else if ((r % 10U) < 8U && live_min_oid < next_oid)
        {
            ev.event_type = static_cast<uint8_t>(EventType::Cancel);
            ev.order_id = live_min_oid++;
        }
        else
        {
            const bool is_bid = (r & 32ULL) != 0ULL;
            ev.event_type = static_cast<uint8_t>(EventType::Trade);
            ev.side = static_cast<uint8_t>(is_bid ? Side::Bid : Side::Ask);
            ev.price = BASE + (is_bid ? (mid_tick - 1LL) : (mid_tick + 1LL)) * TICK;
            ev.qty = FIXED_POINT_SCALE / 5;
            mid_tick += ((r & 64ULL) != 0ULL) ? 1LL : -1LL;
            if (mid_tick < 1000LL) mid_tick = 1000LL;
            if (mid_tick > 64'000LL) mid_tick = 64'000LL;
        }
        tape.push_back(ev);
    }

    // 2. Pre-allocate Engine, Book, Strategy, and Telemetry (strictly outside hot loop).
    MboBook book(BASE, TICK, 262'144U);
    ObiStrategyConfig scfg{};
    scfg.entry_threshold = 0.25;
    scfg.cooldown_ns = 10'000ULL;
    scfg.passive_maker = true;
    ObiMarketMaker strategy(scfg);

    RiskConfig rcfg{};
    rcfg.max_pnl_samples = num_events;
    rcfg.max_fills = num_events;
    RiskLedger ledger(rcfg);

    EngineConfig ecfg{};
    ecfg.oe_latency_ns = 5'000ULL;
    ecfg.pnl_sample_stride = 64ULL;
    MatchingEngine<MboBook, ObiMarketMaker> engine(book, strategy, ledger, ecfg);

    // 3. Hot path (policied by ScopedZeroAllocGuard + visible as distinct DHAT frame).
    const uint64_t t0 = monotonic_raw_ns();
    run_hot_loop(engine, tape.data(), tape.size());
    const uint64_t t1 = monotonic_raw_ns();

    const double elapsed_s = static_cast<double>(t1 - t0) / 1e9;
    const double mops = (static_cast<double>(num_events) / elapsed_s) / 1e6;

    std::printf(
        "[ENGINE HARNESS] events=%zu elapsed=%.4fs rate=%.2f M msg/s | fills=%llu (maker=%llu taker=%llu) | pos=%.4f | pnl_samples=%zu | hot_allocs=0\n",
        num_events,
        elapsed_s,
        mops,
        static_cast<unsigned long long>(ledger.total_fills()),
        static_cast<unsigned long long>(ledger.maker_fills()),
        static_cast<unsigned long long>(ledger.taker_fills()),
        static_cast<double>(ledger.position()) / static_cast<double>(FIXED_POINT_SCALE),
        ledger.pnl_count()
    );
    return 0;
}