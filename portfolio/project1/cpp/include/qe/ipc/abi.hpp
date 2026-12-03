#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace qe::ipc
{

inline constexpr uint64_t SHM_MAGIC = 0x51455F52494E4731ULL; // "QE_RING1"
inline constexpr uint32_t ABI_VERSION = 1;
inline constexpr size_t CACHE_LINE_SIZE = 64;
inline constexpr size_t ISOLATION_STRIDE = 128;
inline constexpr size_t SHM_HEADER_SIZE = 4096;
inline constexpr int64_t FIXED_POINT_SCALE = 100'000'000LL; // 1e8

enum class EventType : uint8_t
{
    Heartbeat = 0,
    Add = 1,
    Modify = 2,
    Cancel = 3,
    Trade = 4,
    LevelUpdate = 5,
    BookClear = 6,
    EndOfStream = 7
};

enum class Side : uint8_t
{
    Bid = 0,
    Ask = 1,
    Unknown = 2
};

enum class FeedMode : uint8_t
{
    L2Mbp = 0,
    L3Mbo = 1
};

enum class RingState : uint32_t
{
    Uninit = 0,
    Ready = 1,
    Closing = 2,
    Error = 3
};

namespace EventFlags
{
inline constexpr uint16_t NONE = 0x0000;
inline constexpr uint16_t END_OF_PACKET = 0x0001;
inline constexpr uint16_t SNAPSHOT_START = 0x0002;
inline constexpr uint16_t SNAPSHOT_END = 0x0004;
inline constexpr uint16_t OVERFLOW_RECOVERY = 0x0008;
} // namespace EventFlags

struct alignas(CACHE_LINE_SIZE) MarketEvent
{
    uint64_t exchange_ts;
    uint64_t local_ts;
    uint64_t seq_num;
    uint64_t order_id;
    int64_t price;
    int64_t qty;
    uint32_t instrument_id;
    uint16_t exchange_id;
    uint16_t flags;
    uint8_t event_type;
    uint8_t side;
    uint8_t _reserved[6];
};

static_assert(sizeof(MarketEvent) == 64);
static_assert(alignof(MarketEvent) == 64);
static_assert(std::is_trivially_copyable_v<MarketEvent>);
static_assert(std::is_standard_layout_v<MarketEvent>);
static_assert(offsetof(MarketEvent, exchange_ts) == 0);
static_assert(offsetof(MarketEvent, local_ts) == 8);
static_assert(offsetof(MarketEvent, seq_num) == 16);
static_assert(offsetof(MarketEvent, order_id) == 24);
static_assert(offsetof(MarketEvent, price) == 32);
static_assert(offsetof(MarketEvent, qty) == 40);
static_assert(offsetof(MarketEvent, instrument_id) == 48);
static_assert(offsetof(MarketEvent, exchange_id) == 52);
static_assert(offsetof(MarketEvent, flags) == 54);
static_assert(offsetof(MarketEvent, event_type) == 56);
static_assert(offsetof(MarketEvent, side) == 57);

static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint64_t>) == 8);
static_assert(sizeof(std::atomic<uint32_t>) == 4);

struct alignas(SHM_HEADER_SIZE) ShmRingHeader
{
    // Block 0 (0x000..0x07F): Immutable metadata & startup state
    uint64_t magic;
    uint32_t abi_version;
    uint32_t element_size;
    uint64_t capacity;
    uint64_t mask;
    uint16_t exchange_id;
    uint8_t feed_mode;
    uint8_t is_replay;
    uint32_t producer_pid;
    std::atomic<uint32_t> state;
    uint8_t _pad_meta[84];

    // Block 1 (0x080..0x0FF): Producer-owned hot cache line
    std::atomic<uint64_t> write_idx;
    std::atomic<uint64_t> last_heartbeat_ns;
    std::atomic<uint64_t> dropped_events;
    uint8_t _pad_producer[104];

    // Block 2 (0x100..0x17F): Consumer-owned hot cache line
    std::atomic<uint64_t> read_idx;
    std::atomic<uint32_t> consumer_attached;
    uint32_t consumer_pid;
    uint8_t _pad_consumer[112];

    // Block 3 (0x180..0xFFF): Reserved to page boundary
    uint8_t _reserved[3712];
};

static_assert(sizeof(ShmRingHeader) == SHM_HEADER_SIZE);
static_assert(alignof(ShmRingHeader) == SHM_HEADER_SIZE);
static_assert(std::is_standard_layout_v<ShmRingHeader>);
static_assert(offsetof(ShmRingHeader, state) == 40);
static_assert(offsetof(ShmRingHeader, write_idx) == 128);
static_assert(offsetof(ShmRingHeader, read_idx) == 256);

} // namespace qe::ipc
