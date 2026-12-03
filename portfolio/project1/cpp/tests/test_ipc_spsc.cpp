#include "qe/ipc/abi.hpp"
#include "qe/ipc/clock.hpp"
#include "qe/ipc/event_stream.hpp"
#include "qe/ipc/shm_consumer.hpp"
#include "qe/util/cpu_affinity.hpp"
#include "qe/util/hdr_histogram.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <immintrin.h>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace
{

using namespace qe::ipc;

std::string unique_shm_name(const char* tag)
{
    static std::atomic<uint64_t> counter{0};
    return "/qe_test_" + std::string(tag) + "_" + std::to_string(::getpid()) + "_" + 
           std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

// Minimal C++-side producer used soley to exercise ShmConsumer in unit tests.
class TestShmProducer
{
public:
    TestShmProducer(std::string name, uint64_t capacity)
        : name_(std::move(name)), capacity_(capacity), mask_(capacity - 1)
    {
        total_size_ = SHM_HEADER_SIZE + static_cast<size_t>(capacity) * sizeof(MarketEvent);
        ::shm_unlink(name_.c_str());

        const int fd = ::shm_open(name_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) throw std::runtime_error("TestShmProducer: shm_open failed");
        if (::ftruncate(fd, static_cast<off_t>(total_size_)) != 0)
        {
            ::close(fd);
            ::shm_unlink(name_.c_str());
            throw std::runtime_error("TestShmProducer: ftruncate failed");
        }

        void* raw = ::mmap(nullptr, total_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (raw == MAP_FAILED)
        {
            ::shm_unlink(name_.c_str());
            throw std::runtime_error("TestShmProducer: mmap failed");
        }

        std::memset(raw, 0, total_size_);
        base_ = static_cast<uint8_t*>(raw);
        header_ = static_cast<ShmRingHeader*>(raw);
        slots_ = reinterpret_cast<MarketEvent*>(base_ + SHM_HEADER_SIZE);

        header_->magic = SHM_MAGIC;
        header_->abi_version = ABI_VERSION;
        header_->element_size = static_cast<uint32_t>(sizeof(MarketEvent));
        header_->capacity = capacity_;
        header_->mask = mask_;
        header_->exchange_id = 1;
        header_->feed_mode = static_cast<uint8_t>(FeedMode::L3Mbo);
        header_->is_replay = 1;
        header_->producer_pid = static_cast<uint32_t>(::getpid());
        header_->last_heartbeat_ns.store(monotonic_raw_ns(), std::memory_order_relaxed);
        header_->state.store(static_cast<uint32_t>(RingState::Ready), std::memory_order_release);
    }

    ~TestShmProducer()
    {
        close_ring();
        if (base_ != nullptr) ::munmap(base_, total_size_);
        ::shm_unlink(name_.c_str());
    }

    void push_spin(const MarketEvent& ev) noexcept
    {
        while (local_write_idx_ - cached_read_idx_ >= capacity_)
        {
            cached_read_idx_ = header_->read_idx.load(std::memory_order_acquire);
            if (local_write_idx_ - cached_read_idx_ >= capacity_) _mm_pause();
        }
        slots_[local_write_idx_ & mask_] = ev;
        ++local_write_idx_;
        header_->write_idx.store(local_write_idx_, std::memory_order_release);
    }

    void close_ring() noexcept
    {
        if (header_ != nullptr)
        {
            header_->state.store(static_cast<uint32_t>(RingState::Closing), std::memory_order_release);
        }
    }

    const std::string& name() const noexcept { return name_; }

private:
    std::string name_;
    uint64_t capacity_{0};
    uint64_t mask_{0};
    size_t total_size_{0};
    uint8_t* base_{nullptr};
    ShmRingHeader* header_{nullptr};
    MarketEvent* slots_{nullptr};
    uint64_t local_write_idx_{0};
    uint64_t cached_read_idx_{0};
};

MarketEvent make_event(uint64_t seq, EventType type = EventType::Add) noexcept
{
    MarketEvent ev{};
    ev.exchange_ts = 1'700'000'000'000'000'000ULL + seq * 100ULL;
    ev.local_ts = monotonic_raw_ns();
    ev.seq_num = seq;
    ev.order_id = 10'000ULL + seq;
    ev.price = 90'000LL * FIXED_POINT_SCALE + static_cast<int64_t>(seq % 1000ULL);
    ev.qty = 2LL * FIXED_POINT_SCALE + static_cast<int64_t>(seq % 50ULL);
    ev.instrument_id = 1;
    ev.exchange_id = 1;
    ev.flags = EventFlags::END_OF_PACKET;
    ev.event_type = static_cast<uint8_t>(type);
    ev.side = static_cast<uint8_t>(seq % 2 == 0 ? Side::Bid : Side::Ask);
    return ev;
}

TEST(IpcSpscTest, SingleConsumerEnforcement)
{
    TestShmProducer prod(unique_shm_name("single_consumer"), 64);

    {
        ShmConsumer c1;
        c1.attach(prod.name());
        ShmConsumer c2;
        EXPECT_THROW(c2.attach(prod.name()), std::runtime_error);
    }

    // Re-attaching after first consumer detaches must succeed.
    ShmConsumer c3;
    EXPECT_NO_THROW(c3.attach(prod.name()));
}

TEST(IpcSpscTest, DrainsBufferedEventBeforeClosingEof)
{
    TestShmProducer prod(unique_shm_name("drain_eof"), 256);
    ShmConsumer cons;
    cons.attach(prod.name());

    constexpr uint64_t COUNT = 100;
    for (uint64_t i = 0; i < COUNT; ++i) prod.push_spin(make_event(i));
    prod.close_ring();

    uint64_t received = 0;
    while (!cons.is_eof())
    {
        MarketEvent ev{};
        if (cons.try_pop(ev))
        {
            EXPECT_EQ(ev.seq_num, received);
            ++received;
        }
    }
    EXPECT_EQ(received, COUNT);
    EXPECT_TRUE(cons.is_eof());
}

TEST(IpcSpscTest, WraparoundTortureAndIntegrity)
{
    // Small ring forces ~2,000 wraparounds and constant full/empty boundary pressure.
    constexpr uint64_t RING_CAP = 256;
    constexpr uint64_t TOTAL_EVENTS = 500'000;

    TestShmProducer prod(unique_shm_name("wraparound"), RING_CAP);
    ShmConsumer cons;
    cons.attach(prod.name());

    std::thread producer_thread([&]()
    {
        for (uint64_t i = 0; i < TOTAL_EVENTS; ++i)
        {
            prod.push_spin(make_event(i));
        }
        prod.push_spin(make_event(TOTAL_EVENTS, EventType::EndOfStream));
        prod.close_ring();
    });

    uint64_t expected_seq = 0;
    while (!cons.is_eof())
    {
        const MarketEvent* ev = cons.peek();
        if (ev == nullptr)
        {
            _mm_pause();
            continue;
        }

        ASSERT_EQ(ev->seq_num, expected_seq);
        ASSERT_EQ(ev->order_id, 10'000ULL + expected_seq);
        ASSERT_EQ(ev->price, 90'000LL * FIXED_POINT_SCALE + static_cast<int64_t>(expected_seq % 1000ULL));

        const bool is_eos = (ev->event_type == static_cast<uint8_t>(EventType::EndOfStream));
        cons.consume();
        if (is_eos) break;
        ++expected_seq;
    }

    producer_thread.join();
    EXPECT_EQ(expected_seq, TOTAL_EVENTS);
    EXPECT_TRUE(cons.is_eof());
}

TEST(UtilTest, LatenctHistogramPercentilesAndClockMonotonic)
{
    const uint64_t t0 = monotonic_raw_ns();
    const uint64_t t1 = monotonic_raw_ns();
    EXPECT_GE(t1, t0);

    qe::util::LatencyHistogram hist;
    for (uint64_t i = 1; i <= 1000; ++i) hist.record(i);

    EXPECT_EQ(hist.count(), 1000ULL);
    EXPECT_EQ(hist.min_ns(), 1ULL);
    EXPECT_EQ(hist.max_ns(), 1000ULL);
    EXPECT_EQ(hist.percentile(0.50), 500ULL);
    EXPECT_EQ(hist.percentile(0.99), 990ULL);
    EXPECT_EQ(hist.percentile(0.999), 999ULL);

    // Medium tier sample (25 us)
    hist.record(25'000ULL);
    EXPECT_EQ(hist.max_ns(), 25'000ULL);
    EXPECT_EQ(hist.percentile(1.0), 25'000ULL);
}

} // namespace
