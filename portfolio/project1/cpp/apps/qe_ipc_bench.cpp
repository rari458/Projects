#include "qe/ipc/abi.hpp"
#include "qe/ipc/clock.hpp"
#include "qe/ipc/shm_consumer.hpp"
#include "qe/util/cpu_affinity.hpp"
#include "qe/util/hdr_histogram.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <immintrin.h>
#include <iostream>
#include <string>

using namespace qe::ipc;

namespace
{

int run_abi_check(ShmConsumer& cons)
{
    MarketEvent ev{};
    while (!cons.try_pop(ev))
    {
        if (cons.is_eof())
        {
            std::cerr << "[ABI FAIL] EOF before golden event\n";
            return 1;
        }
        _mm_pause();
    }

    bool ok = true;
    auto check = [&](const char* name, bool cond)
    {
        if (!cond)
        {
            std::cerr << "[ABI FAIL] Field mismatch: " << name << '\n';
            ok = false;
        }
    };

    check("exchange_ts", ev.exchange_ts == 0x1122334455667788ULL);
    check("local_ts", ev.local_ts == 0x0102030405060708ULL);
    check("seq_num", ev.seq_num == 0xAABBCCDDEEFF0011ULL);
    check("order_id", ev.order_id == 0x13579BDF2468ACE0ULL);
    check("price", ev.price == -9'123'456'789'012LL);
    check("qty", ev.qty == 123'456'789'000LL);
    check("instrument_id", ev.instrument_id == 0x00C0FFEEU);
    check("exchange_id", ev.exchange_id == 0x1234U);
    check("flags", ev.flags == (EventFlags::END_OF_PACKET | EventFlags::SNAPSHOT_END));
    check("event_type", ev.event_type == static_cast<uint8_t>(EventType::Modify));
    check("side", ev.side == static_cast<uint8_t>(Side::Ask));
    for (size_t k = 0; k < 6; ++k) check("_reserved", ev._reserved[k] == 0);

    // Drain EndOfStream cleanly.
    while (!cons.is_eof())
    {
        if (cons.peek() != nullptr) cons.consume();
        else _mm_pause();
    }

    if (ok) std::cout << "[ABI PASS] Rust <-> C++ 64B MarketEvent bit-exact match!\n";
    return ok ? 0 : 1;
}

int run_throughput(ShmConsumer& cons, uint64_t warmup, uint64_t count)
{
    uint64_t expected_seq = 0;
    uint64_t t_start = 0;
    uint64_t t_end = 0;
    uint64_t checksum = 0;

    while (true)
    {
        const MarketEvent* ev = cons.peek();
        if (ev == nullptr)
        {
            if (cons.is_eof()) break;
            _mm_pause();
            continue;
        }

        if (ev->event_type == static_cast<uint8_t>(EventType::EndOfStream))
        {
            cons.consume();
            break;
        }

        if (ev->seq_num != expected_seq)
        {
            std::cerr << "[THROUGHPUT FAIL] seq gap: expected=" << expected_seq
                      << " got=" << ev->seq_num << '\n';
            return 1;
        }

        if (expected_seq == warmup) t_start = monotonic_raw_ns();
        checksum ^= ev->order_id;
        cons.consume();
        ++expected_seq;

        if (expected_seq == warmup + count) t_end = monotonic_raw_ns();
    }

    if (expected_seq != warmup + count || t_end <= t_start)
    {
        std::cerr << "[THROUGH FAIL] received=" << expected_seq
                  << " expected=" << (warmup + count) << '\n';
        return 1;
    }

    const double elapsed_ns = static_cast<double>(t_end - t_start);
    const double elapsed_s = elapsed_ns / 1e9;
    const double mops = (static_cast<double>(count) / elapsed_s) / 1e6;
    const double gbps = (static_cast<double>(count) * 64.0 / elapsed_s) / 1e9;
    const double ns_per_msg = elapsed_ns / static_cast<double>(count);

    std::printf("[THROUGHPUT] events=%llu elapsed=%.3fs rate=%.2f M msg/s (%.2f GB/s, %.1f ns/msg) [chk=%llu]\n",
                static_cast<unsigned long long>(count),
                elapsed_s,
                mops,
                gbps,
                ns_per_msg,
                static_cast<unsigned long long>(checksum));
    return 0;
}

int run_latency(ShmConsumer& cons, uint64_t warmup, uint64_t count)
{
    qe::util::LatencyHistogram hist;
    uint64_t expected_seq = 0;
    uint64_t skew_count = 0;

    while (true)
    {
        const MarketEvent* ev = cons.peek();
        if (ev == nullptr)
        {
            if (cons.is_eof()) break;
            _mm_pause();
            continue;
        }

        const uint64_t recv_ts = monotonic_raw_ns();
        if (ev->event_type == static_cast<uint8_t>(EventType::EndOfStream))
        {
            cons.consume();
            break;
        }

        if (ev->seq_num != expected_seq)
        {
            std::cerr << "[LATENCY FAIL] seq gap: expected=" << expected_seq
                      << " got=" << ev->seq_num << '\n';
            return 1;
        }

        if (expected_seq >= warmup)
        {
            if (recv_ts >= ev->local_ts)
            {
                hist.record(recv_ts - ev->local_ts);
            }
            else
            {
                ++skew_count;
                hist.record(0);
            }
        }

        cons.consume();
        ++expected_seq;
    }

    if (hist.count() != count)
    {
        std::cerr << "[LATENCY FAIL] recorded=" << hist.count() << " expected=" << count << '\n';
        return 1;
    }

    std::printf("[LATENCY ns] samples=%llu skew=%llu | min=%llu p50=%llu p90=%llu p99=%llu p99.9=%llu p99.99=%llu max=%llu\n",
                static_cast<unsigned long long>(hist.count()),
                static_cast<unsigned long long>(skew_count),
                static_cast<unsigned long long>(hist.min_ns()),
                static_cast<unsigned long long>(hist.percentile(0.50)),
                static_cast<unsigned long long>(hist.percentile(0.90)),
                static_cast<unsigned long long>(hist.percentile(0.99)),
                static_cast<unsigned long long>(hist.percentile(0.999)),
                static_cast<unsigned long long>(hist.percentile(0.9999)),
                static_cast<unsigned long long>(hist.max_ns()));
    return 0;
}

} //namespace

int main(int argc, char** argv)
{
    std::string mode = "throughput";
    std::string shm_name = "/qe_ipc_bench";
    uint64_t warmup = 1'000'000;
    uint64_t count = 20'000'000;
    int core_id = 4;

    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string arg = argv[i];
        const std::string val = argv[i + 1];
        if (arg == "--mode") mode = val;
        else if (arg == "--shm") shm_name = val;
        else if (arg == "--warmup") warmup = std::stoull(val);
        else if (arg == "--count") count = std::stoull(val);
        else if (arg == "--core") core_id = std::stoi(val);
        else
        {
            std::cerr << "Unknown flag: " << arg << '\n';
            return 2;
        }
    }

    qe::util::pin_thread_to_core(core_id);

    ShmConsumer cons;
    cons.attach(shm_name, std::chrono::milliseconds(10'000));

    if (mode == "abi") return run_abi_check(cons);
    if (mode == "throughput") return run_throughput(cons, warmup, count);
    if (mode == "latency") return run_latency(cons, warmup,count);

    std::cerr << "Unknown mode: " << mode << '\n';
    return 2;
}
