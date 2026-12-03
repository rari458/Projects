// cpp/include/qe/ipc/shm_consumer.hpp
#pragma once

#include "qe/ipc/abi.hpp"
#include "qe/ipc/event_stream.hpp"

#include <cerrno>
#include <signal.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace qe::ipc
{

class ShmConsumer
{
public:
    ShmConsumer() = default;
    ShmConsumer(const ShmConsumer&) = delete;
    ShmConsumer& operator=(const ShmConsumer&) = delete;

    ShmConsumer(ShmConsumer&& other) noexcept
        : base_(other.base_),
          total_size_(other.total_size_),
          header_(other.header_),
          slots_(other.slots_),
          mask_(other.mask_),
          local_read_idx_(other.local_read_idx_),
          cached_write_idx_(other.cached_write_idx_),
          seen_eos_(other.seen_eos_)
    {
        other.base_ = nullptr;
        other.header_ = nullptr;
        other.slots_ = nullptr;
    }

    ShmConsumer& operator=(ShmConsumer&& other) noexcept
    {
        if (this != &other)
        {
            detach();
            base_ = other.base_;
            total_size_ = other.total_size_;
            header_ = other.header_;
            slots_ = other.slots_;
            mask_ = other.mask_;
            local_read_idx_ = other.local_read_idx_;
            cached_write_idx_ = other.cached_write_idx_;
            seen_eos_ = other.seen_eos_;
            other.base_ = nullptr;
            other.header_ = nullptr;
            other.slots_ = nullptr;
        }
        return *this;
    }

    ~ShmConsumer() noexcept { detach(); }

    void attach(const std::string& shm_name, std::chrono::milliseconds timeout = std::chrono::milliseconds(5000))
    {
        detach();
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        int fd = -1;
        while (true)
        {
            fd = ::shm_open(shm_name.c_str(), O_RDWR, 0);
            if (fd >= 0) break;
            if (std::chrono::steady_clock::now() >= deadline)
            {
                throw std::runtime_error("ShmConsumer: timeout waiting for shm_open: " + shm_name);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }

        // Wait until ftruncate exposes at least the 4 KiB header before mmap (prevents SIGBUS).
        struct stat st{};
        while (true)
        {
            if (::fstat(fd, &st) == 0 && st.st_size >= static_cast<off_t>(SHM_HEADER_SIZE)) break;
            if (std::chrono::steady_clock::now() >= deadline)
            {
                ::close(fd);
                throw std::runtime_error("ShmConsumer: timeout waiting for SHM header sizing");
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }

        void* preview = ::mmap(nullptr, SHM_HEADER_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (preview == MAP_FAILED)
        {
            ::close(fd);
            throw std::runtime_error("ShmConsumer: header mmap failed");
        }

        auto* preview_hdr = static_cast<ShmRingHeader*>(preview);
        while (preview_hdr->state.load(std::memory_order_acquire) == static_cast<uint32_t>(RingState::Uninit))
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                ::munmap(preview, SHM_HEADER_SIZE);
                ::close(fd);
                throw std::runtime_error("ShmConsumer: timeout waiting for RingState::Ready");
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }

        const uint64_t magic = preview_hdr->magic;
        const uint32_t abi_ver = preview_hdr->abi_version;
        const uint32_t elem_sz = preview_hdr->element_size;
        const uint64_t cap = preview_hdr->capacity;
        const uint32_t prod_pid = preview_hdr->producer_pid;
        ::munmap(preview, SHM_HEADER_SIZE);

        if (magic != SHM_MAGIC || abi_ver != ABI_VERSION || elem_sz != sizeof(MarketEvent) || cap < 2 || (cap & (cap - 1)) != 0)
        {
            ::close(fd);
            throw std::runtime_error("ShmConsumer: ABI/header validation failed");
        }

        if (prod_pid == 0U || (::kill(static_cast<pid_t>(prod_pid), 0) != 0 && errno == ESRCH))
        {
            ::close(fd);
            throw std::runtime_error("ShmConsumer: orphaned SHM ring (producer process is dead)");
        }

        const size_t full_size = SHM_HEADER_SIZE + static_cast<size_t>(cap) * sizeof(MarketEvent);
        if (::fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) != full_size)
        {
            ::close(fd);
            throw std::runtime_error("ShmConsumer: SHM file size mismatch");
        }

        void* mapped = ::mmap(nullptr, full_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
        ::close(fd);
        if (mapped == MAP_FAILED)
        {
            throw std::runtime_error("ShmConsumer: full mmap failed");
        }

        (void)::mlock(mapped, full_size); // Best-effort within RLIMIT_MEMLOCK.

        auto* hdr = static_cast<ShmRingHeader*>(mapped);
        uint32_t expected = 0;
        if (!hdr->consumer_attached.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
        {
            ::munmap(mapped, full_size);
            throw std::runtime_error("ShmConsumer: another consumer is already attached (SPSC violation)");
        }
        hdr->consumer_pid = static_cast<uint32_t>(::getpid());

        base_ = static_cast<uint8_t*>(mapped);
        total_size_ = full_size;
        header_ = hdr;
        slots_ = reinterpret_cast<const MarketEvent*>(base_ + SHM_HEADER_SIZE);
        mask_ = cap - 1;
        local_read_idx_ = hdr->read_idx.load(std::memory_order_acquire);
        cached_write_idx_ = hdr->write_idx.load(std::memory_order_acquire);
        seen_eos_ = false;
        idle_eof_checks_ = 0U;
    }

    [[nodiscard]] const MarketEvent* peek() noexcept
    {
        if (local_read_idx_ == cached_write_idx_)
        {
            cached_write_idx_ = header_->write_idx.load(std::memory_order_acquire);
            if (local_read_idx_ == cached_write_idx_) return nullptr;
        }
        return &slots_[local_read_idx_ & mask_];
    }

    void consume() noexcept
    {
        const MarketEvent& ev = slots_[local_read_idx_ & mask_];
        if (ev.event_type == static_cast<uint8_t>(EventType::EndOfStream)) seen_eos_ = true;

        ++local_read_idx_;
        header_->read_idx.store(local_read_idx_, std::memory_order_release);
        idle_eof_checks_ = 0U;
    }

    [[nodiscard]] bool try_pop(MarketEvent& out) noexcept
    {
        const MarketEvent* ptr = peek();
        if (ptr == nullptr) return false;
        out = *ptr;
        consume();
        return true;
    }

    [[nodiscard]] bool is_eof() noexcept
    {
        if (seen_eos_) return true;
        if (local_read_idx_ != cached_write_idx_) return false;
        if (header_->state.load(std::memory_order_acquire) == static_cast<uint32_t>(RingState::Closing))
        {
            return peek() == nullptr;
        }
        // Slow-path crash guard: detect SIGKILL/aborted producer without hot-path syscall overhead.
        if (++idle_eof_checks_ >= 65'536U) [[unlikely]]
        {
            idle_eof_checks_ = 0U;
            const uint32_t pid = header_->producer_pid;
            if (pid == 0U || (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH))
            {
                return peek() == nullptr;
            }
        }
        return false;
    }

    [[nodiscard]] const ShmRingHeader& header() const noexcept { return *header_; }

private:
    void detach() noexcept
    {
        if (header_ != nullptr)
        {
            header_->consumer_attached.store(0, std::memory_order_release);
        }
        if (base_ != nullptr)
        {
            ::munmap(base_, total_size_);
            base_ = nullptr;
            header_ = nullptr;
            slots_ = nullptr;
            total_size_ = 0;
        }
    }

    uint8_t* base_{nullptr};
    size_t total_size_{0};
    ShmRingHeader* header_{nullptr};
    const MarketEvent* slots_{nullptr};
    uint64_t mask_{0};
    uint64_t local_read_idx_{0};
    uint64_t cached_write_idx_{0};
    uint32_t idle_eof_checks_{0U};
    bool seen_eos_{false};
};

static_assert(EventStream<ShmConsumer>);

} // namespace qe::ipc
