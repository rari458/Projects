#include "qe/engine/latency_scheduler.hpp"
#include "qe/engine/stream_merger.hpp"
#include "qe/ipc/mmap_stream.hpp"
#include "qe/util/alloc_guard.hpp"

#include <array>
#include <cstdint>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace
{

using namespace qe::ipc;
using namespace qe::engine;
using namespace qe::util;

struct TempTapeFile
{
    std::string path;

    TempTapeFile(const char* tag, uint16_t exch_id, const std::vector<MarketEvent>& events)
    {
        path = "/tmp/qe_tape_" + std::string(tag) + "-" + std::to_string(::getpid()) + ".bin";
        TapeFileHeader hdr{};
        hdr.magic = TAPE_MAGIC;
        hdr.abi_version = ABI_VERSION;
        hdr.element_size = static_cast<uint32_t>(sizeof(MarketEvent));
        hdr.event_count = events.size();
        hdr.exchange_id = exch_id;
        hdr.feed_mode = static_cast<uint8_t>(FeedMode::L3Mbo);

        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        if (!events.empty())
        {
            ofs.write(reinterpret_cast<const char*>(events.data()), static_cast<std::streamsize>(events.size() * sizeof(MarketEvent)));
        }
    }

    ~TempTapeFile() { ::unlink(path.c_str()); }
};

MarketEvent make_ev(uint64_t exch_ts, uint64_t local_ts, uint64_t seq, uint16_t exch_id, EventType type = EventType::Add)
{
    MarketEvent ev{};
    ev.exchange_ts = exch_ts;
    ev.local_ts = local_ts;
    ev.seq_num = seq;
    ev.order_id = seq + 1ULL;
    ev.exchange_id = exch_id;
    ev.event_type = static_cast<uint8_t>(type);
    ev.side = static_cast<uint8_t>(Side::Bid);
    return ev;
}

TEST(EngineStreamsTest, MmapTapeAndDeterministicKWayReplayMerge)
{
    // Interleaved timestamps + intentional equal-timestamp tie (ts=200) across 3 exchanges.
    const std::vector<MarketEvent> v0 = {
        make_ev(100, 100, 1, 0),
        make_ev(200, 200, 2, 0),
        make_ev(500, 500, 3, 0),
        make_ev(0, 0, 4, 0, EventType::EndOfStream)
    };
    const std::vector<MarketEvent> v1 = {
        make_ev(150, 150, 1, 1),
        make_ev(200, 200, 2, 1),
        make_ev(300, 300, 3, 1)
    };
    const std::vector<MarketEvent> v2 = {
        make_ev(50, 50, 1, 2),
        make_ev(400, 400, 2, 2)
    };

    TempTapeFile f0("s0", 0, v0);
    TempTapeFile f1("s1", 1, v1);
    TempTapeFile f2("s2", 2, v2);

    MmapTapeStream s0;
    MmapTapeStream s1;
    MmapTapeStream s2;
    s0.open(f0.path);
    s1.open(f1.path);
    s2.open(f2.path);

    StreamMerger<MmapTapeStream, DeterministicReplayMergePolicy, 4U> merger;
    merger.add_stream(&s0);
    merger.add_stream(&s1);
    merger.add_stream(&s2);

    const std::array<uint64_t, 8> expected_ts = {50, 100, 150, 200, 200, 300, 400, 500};
    const std::array<size_t, 8> expected_stream = {2, 0, 1, 0, 1, 1, 2, 0};

    ScopedZeroAllocGuard guard(true);
    size_t idx = 0U;
    while (!merger.all_eof())
    {
        MarketEvent ev{};
        size_t sidx = 99U;
        if (merger.poll_next(ev, sidx))
        {
            ASSERT_LT(idx, expected_ts.size());
            EXPECT_EQ(ev.exchange_ts, expected_ts[idx]);
            EXPECT_EQ(sidx, expected_stream[idx]);
            ++idx;
        }
    }
    EXPECT_EQ(idx, expected_ts.size());
    EXPECT_EQ(guard.violations(), 0ULL);
}

TEST(EngineStreamsTest, LiveGreedyFairnessBurstCapPreventsStarvation)
{
    // Stream 0 has earlier local_ts for 10 events; Stream 1 has 1 event at local_ts=9999.
    // With BurstCap=4, Stream 1 MUST be served right after 4 consecutive Stream 0 events.
    std::vector<MarketEvent> v0;
    for (uint64_t i = 0; i < 10ULL; ++i) v0.push_back(make_ev(i, i + 10ULL, i + 1ULL, 0));
    const std::vector<MarketEvent> v1 = {make_ev(100, 9999, 1, 1)};

    TempTapeFile f0("live0", 0, v0);
    TempTapeFile f1("live1", 1, v1);

    MmapTapeStream s0;
    MmapTapeStream s1;
    s0.open(f0.path);
    s1.open(f1.path);

    StreamMerger<MmapTapeStream, LiveGreedyMergePolicy<4U>, 4U> merger;
    merger.add_stream(&s0);
    merger.add_stream(&s1);

    ScopedZeroAllocGuard guard(true);
    size_t step = 0U;
    size_t stream1_served_at = 999U;
    while (!merger.all_eof())
    {
        MarketEvent ev{};
        size_t sidx = 99U;
        if (merger.poll_next(ev, sidx))
        {
            if (sidx == 1U) stream1_served_at = step;
            ++step;
        }
    }
    EXPECT_EQ(step, 11U);
    EXPECT_EQ(stream1_served_at, 4U); // Served immediately when BurstCap=4 hit.
    EXPECT_EQ(guard.violations(), 0ULL);
}

TEST(LatencySchedulerTest, OutOfOrderLatenciesAndFifoTieBreakZeroAlloc)
{
    LatencyScheduler<32U> sched;

    ScopedZeroAllocGuard guard(true);
    // Out-of-order arrivals + equal arrival_ts=300 tie-break (order 20 before order 30).
    ASSERT_TRUE(sched.schedule(InFlightCommand{500, 0, 10, 0, 1, 1, 0, 0, 0, 0}));
    ASSERT_TRUE(sched.schedule(InFlightCommand{300, 0, 20, 0, 1, 1, 0, 0, 0, 0}));
    ASSERT_TRUE(sched.schedule(InFlightCommand{300, 0, 30, 0, 1, 1, 0, 0, 0, 0}));
    ASSERT_TRUE(sched.schedule(InFlightCommand{100, 0, 40, 0, 1, 1, 0, 0, 0, 0}));

    InFlightCommand cmd{};
    EXPECT_FALSE(sched.pop_due(99ULL, cmd));

    ASSERT_TRUE(sched.pop_due(100ULL, cmd));
    EXPECT_EQ(cmd.strat_order_id, 40ULL);

    ASSERT_TRUE(sched.pop_due(300ULL, cmd));
    EXPECT_EQ(cmd.strat_order_id, 20ULL);

    ASSERT_TRUE(sched.pop_due(300ULL, cmd));
    EXPECT_EQ(cmd.strat_order_id, 30ULL);

    EXPECT_FALSE(sched.pop_due(499ULL, cmd));
    ASSERT_TRUE(sched.pop_due(500ULL, cmd));
    EXPECT_EQ(cmd.strat_order_id, 10ULL);
    EXPECT_TRUE(sched.empty());
    EXPECT_EQ(guard.violations(), 0ULL);
}

} // namespace