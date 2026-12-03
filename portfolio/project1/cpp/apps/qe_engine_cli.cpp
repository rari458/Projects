#include "qe/book/mbo_book.hpp"
#include "qe/book/mbp_book.hpp"
#include "qe/engine/matching_engine.hpp"
#include "qe/engine/risk_ledger.hpp"
#include "qe/engine/stream_merger.hpp"
#include "qe/ipc/clock.hpp"
#include "qe/ipc/mmap_stream.hpp"
#include "qe/ipc/shm_consumer.hpp"
#include "qe/strategy/obi_market_maker.hpp"
#include "qe/util/cpu_affinity.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <emmintrin.h>
#include <immintrin.h>
#include <iostream>
#include <memory_resource>
#include <string>
#include <vector>

using namespace qe::book;
using namespace qe::engine;
using namespace qe::ipc;
using namespace qe::strategy;

namespace
{

template <typename BookT, typename StreamT, typename MergePolicy>
void run_pipeline(
    BookT& book,
    StreamMerger<StreamT, MergePolicy, 8U>& merger,
    uint64_t oe_latency_ns
)
{
    ObiStrategyConfig scfg{};
    scfg.entry_threshold = 0.25;
    scfg.cooldown_ns = 10'000ULL;
    scfg.passive_maker = true;
    ObiMarketMaker strat(scfg);

    RiskConfig rcfg{};
    rcfg.max_pnl_samples = 500'000U;
    rcfg.max_fills = 250'000U;
    RiskLedger ledger(rcfg);

    EngineConfig ecfg{};
    ecfg.oe_latency_ns = oe_latency_ns;
    ecfg.pnl_sample_stride = 64ULL;

    MatchingEngine<BookT, ObiMarketMaker> engine(book, strat, ledger, ecfg);

    const uint64_t t0 = monotonic_raw_ns();
    MarketEvent ev{};
    size_t sidx = 0U;
    while (!merger.all_eof())
    {
        if (merger.poll_next(ev, sidx))
        {
            engine.process_event(ev);
        }
        else 
        {
            // Pause ONLY after a full empty sweep across all N streams.
            _mm_pause();
        }
    }
    const uint64_t t1 = monotonic_raw_ns();

    const double elapsed_s = static_cast<double>(t1 - t0) / 1e9;
    const double mops = (elapsed_s > 0.0) ? (static_cast<double>(engine.events_processed()) / elapsed_s) / 1e6 : 0.0;
    const int64_t equity_scaled = (book.mid_price() > 0) ? ledger.mark_to_market_scaled(book.mid_price()) : ledger.cash_scaled();

    std::printf(
        "[ENGINE CLI] events=%llu elapsed=%.4fs rate=%.2f M msg/s | fills=%llu (M=%llu T=%llu) | pos_scaled=%lld | cash_scaled=%lld | equity_scaled=%lld\n",
        static_cast<unsigned long long>(engine.events_processed()),
        elapsed_s,
        mops,
        static_cast<unsigned long long>(ledger.total_fills()),
        static_cast<unsigned long long>(ledger.maker_fills()),
        static_cast<unsigned long long>(ledger.taker_fills()),
        static_cast<long long>(ledger.position()),
        static_cast<long long>(ledger.cash_scaled()),
        static_cast<long long>(equity_scaled)
    );
}

template <typename BookT>
int dispatch_source(
    BookT& book,
    const std::string& source,
    bool live_mode,
    const std::vector<std::string>& inputs,
    uint64_t oe_latency_ns
)
{
    if (inputs.empty() || inputs.size() > 8U)
    {
        std::cerr << "Provide 1..8 --tape or --shm inputs\n";
        return 2;
    }

    if (source == "mmap")
    {
        std::array<MmapTapeStream, 8U> streams;
        StreamMerger<MmapTapeStream, DeterministicReplayMergePolicy, 8U> merger;
        for (size_t i = 0; i < inputs.size(); ++i)
        {
            streams[i].open(inputs[i]);
            merger.add_stream(&streams[i]);
        }
        run_pipeline(book, merger, oe_latency_ns);
        return 0;
    }

    if (source == "shm")
    {
        std::array<ShmConsumer, 8U> streams;
        for (size_t i = 0; i < inputs.size(); ++i)
        {
            streams[i].attach(inputs[i], std::chrono::milliseconds(15'000));
        }
        if (live_mode)
        {
            StreamMerger<ShmConsumer, LiveGreedyMergePolicy<64U>, 8U> merger;
            for (size_t i = 0; i < inputs.size(); ++i) merger.add_stream(&streams[i]);
            run_pipeline(book, merger, oe_latency_ns);
        }
        else
        {
            StreamMerger<ShmConsumer, DeterministicReplayMergePolicy, 8U> merger;
            for (size_t i = 0; i < inputs.size(); ++i) merger.add_stream(&streams[i]);
            run_pipeline(book, merger, oe_latency_ns);
        }
        return 0;
    }

    std::cerr << "Unknown --source: " << source << '\n';
    return 2;
}

} // namespace

int main(int argc, char** argv)
{
    std::string source = "mmap";
    std::string mode = "l3";
    bool live_mode = false;
    uint64_t oe_latency_ns = 5'000ULL;
    int core_id = -1;
    std::vector<std::string> inputs;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--live")
        {
            live_mode = true;
        }
        else if (i + 1 < argc)
        {
            const std::string val = argv[++i];
            if (arg == "--source") source = val;
            else if (arg == "--mode") mode = val;
            else if (arg == "--tape" || arg == "--shm") inputs.push_back(val);
            else if (arg == "--latency-ns") oe_latency_ns = std::stoull(val);
            else if (arg == "--core") core_id = std::stoi(val);
            else
            {
                std::cerr << "Unknown flag: " << arg << '\n';
                return 2;
            }
        }
    }

    if (core_id >= 0)
    {
        qe::util::pin_thread_to_core(core_id);
    }

    constexpr int64_t TICK = 1'000'000LL; // $0.01
    constexpr int64_t BASE = 90'000LL * FIXED_POINT_SCALE;

    if (mode == "l3")
    {
        MboBook book(BASE, TICK, 262'144U);
        return dispatch_source(book, source, live_mode, inputs, oe_latency_ns);
    }
    if (mode == "l2")
    {
        MbpBook book(BASE, TICK);
        return dispatch_source(book, source, live_mode, inputs, oe_latency_ns);
    }

    std::cerr << "Unknown --mode: " << mode << '\n';
    return 2;
}
