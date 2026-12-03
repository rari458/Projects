#pragma once

#include "qe/ipc/abi.hpp"
#include "qe/ipc/event_stream.hpp"

#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace qe::ipc
{

inline constexpr uint64_t TAPE_MAGIC = 0x51455F5441504531ULL; // "QE_TAPE1"

struct alignas(CACHE_LINE_SIZE) TapeFileHeader
{
    uint64_t magic;
    uint32_t abi_version;
    uint32_t element_size;
    uint64_t event_count;
    uint16_t exchange_id;
    uint8_t feed_mode;
    uint8_t _pad0[5];
    uint8_t _reserved[32];
};

static_assert(sizeof(TapeFileHeader) == 64);
static_assert(alignof(TapeFileHeader) == 64);
static_assert(std::is_standard_layout_v<TapeFileHeader>);

class MmapTapeStream
{
public:
    MmapTapeStream() = default;
    MmapTapeStream(const MmapTapeStream&) = delete;
    MmapTapeStream& operator = (const MmapTapeStream&) = delete;

    MmapTapeStream(MmapTapeStream&& other) noexcept
        : base_(other.base_),
          file_size_(other.file_size_),
          header_(other.header_),
          events_(other.events_),
          event_count_(other.event_count_),
          cursor_(other.cursor_),
          seen_eos_(other.seen_eos_)
    {
        other.base_ = nullptr;
        other.file_size_ = 0;
        other.header_ = nullptr;
        other.events_ = nullptr;
        other.event_count_ = 0;
    }

    MmapTapeStream& operator = (MmapTapeStream&& other) noexcept
    {
        if (this != &other)
        {
            close();
            base_ = other.base_;
            file_size_ = other.file_size_;
            header_ = other.header_;
            events_ = other.events_;
            event_count_ = other.event_count_;
            cursor_ = other.cursor_;
            seen_eos_ = other.seen_eos_;
            other.base_ = nullptr;
            other.file_size_ = 0;
            other.header_ = nullptr;
            other.events_ = nullptr;
            other.event_count_ = 0;
        }
        return *this;
    }

    ~MmapTapeStream() noexcept { close(); }

    void open(const std::string& path)
    {
        close();
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0)
        {
            throw std::runtime_error("MmapTapeStream: failed to open " + path);
        }

        struct stat st{};
        if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(TapeFileHeader)))
        {
            ::close(fd);
            throw std::runtime_error("MmapTapeStream: invalid or truncated tape file: " + path);
        }

        const size_t fsize = static_cast<size_t>(st.st_size);
        void* mapped = ::mmap(nullptr, fsize, PROT_READ, MAP_PRIVATE | MAP_POPULATE, fd, 0);
        ::close(fd);
        if (mapped == MAP_FAILED)
        {
            throw std::runtime_error("MmapTapeStream: mmap failed for " + path);
        }

        (void)::madvise(mapped, fsize, MADV_SEQUENTIAL);

        const auto* hdr = static_cast<const TapeFileHeader*>(mapped);
        if (hdr->magic != TAPE_MAGIC || hdr->abi_version != ABI_VERSION || hdr->element_size != sizeof(MarketEvent))
        {
            ::munmap(mapped, fsize);
            throw std::runtime_error("MmapTapeStream: tape header ABI validation failed");
        }

        const uint64_t max_events = (std::numeric_limits<size_t>::max() - sizeof(TapeFileHeader)) / sizeof(MarketEvent);
        if (hdr->event_count > max_events)
        {
            ::munmap(mapped, fsize);
            throw std::runtime_error("MmapTapeStream: event_count overflow");
        }

        const size_t expected_size = sizeof(TapeFileHeader) + static_cast<size_t>(hdr->event_count) * sizeof(MarketEvent);
        if (fsize != expected_size)
        {
            ::munmap(mapped, fsize);
            throw std::runtime_error("MmapTapeStream: file size mismatch vs header event_count");
        }

        base_ = static_cast<const uint8_t*>(mapped);
        file_size_ = fsize;
        header_ = hdr;
        event_count_ = hdr->event_count;
        events_ = (event_count_ > 0ULL) ? reinterpret_cast<const MarketEvent*>(base_ + sizeof(TapeFileHeader)) : nullptr;
        cursor_ = 0ULL;
        seen_eos_ = (event_count_ == 0ULL);
    }

    void close() noexcept
    {
        if (base_ != nullptr)
        {
            ::munmap(const_cast<uint8_t*>(base_), file_size_);
            base_ = nullptr;
            file_size_ = 0;
            header_ = nullptr;
            events_ = nullptr;
            event_count_ = 0;
            cursor_ = 0;
            seen_eos_ = true;
        }
    }

    [[nodiscard]] const MarketEvent* peek() noexcept
    {
        if (seen_eos_ || cursor_ >= event_count_) return nullptr;
        return &events_[cursor_];
    }

    void consume() noexcept
    {
        if (events_[cursor_].event_type == static_cast<uint8_t>(EventType::EndOfStream))
        {
            seen_eos_ = true;
        }
        ++cursor_;
    }

    [[nodiscard]] bool is_eof() noexcept { return seen_eos_ || cursor_ >= event_count_; }

    void rewind() noexcept
    {
        cursor_ = 0ULL;
        seen_eos_ = (event_count_ == 0ULL);
    }

    [[nodiscard]] const TapeFileHeader& header() const noexcept { return *header_; }
    [[nodiscard]] uint64_t event_count() const noexcept { return event_count_; }

private:
    const uint8_t* base_{nullptr};
    size_t file_size_{0};
    const TapeFileHeader* header_{nullptr};
    const MarketEvent* events_{nullptr};
    uint64_t event_count_{0ULL};
    uint64_t cursor_{0ULL};
    bool seen_eos_{true};
};

static_assert(EventStream<MmapTapeStream>);

} // namespace qe::ipc