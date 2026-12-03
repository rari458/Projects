#pragma once

#include "qe/ipc/abi.hpp"
#include "qe/ipc/event_stream.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace qe::engine
{

struct MergedEvent
{
    const qe::ipc::MarketEvent* event{nullptr};
    size_t stream_idx{0};
};

struct DeterministicReplayMergePolicy
{
    template <qe::ipc::EventStream StreamT, size_t MaxStreams>
    [[nodiscard]] inline MergedEvent select(std::array<StreamT*, MaxStreams>& streams, size_t count) noexcept
    {
        size_t best_idx = MaxStreams;
        uint64_t best_ts = std::numeric_limits<uint64_t>::max();
        const qe::ipc::MarketEvent* best_ev = nullptr;

        for (size_t i = 0; i < count; ++i)
        {
            const qe::ipc::MarketEvent* ev = streams[i]->peek();
            if (ev == nullptr)
            {
                // Causal invariant: wait if any non-EOF stream might still emit an earlier timestamp.
                if (!streams[i]->is_eof()) return {};
                continue;
            }
            if (ev->exchange_ts < best_ts)
            {
                best_ts = ev->exchange_ts;
                best_idx = i;
                best_ev = ev;
            }
        }
        return (best_ev != nullptr) ? MergedEvent{best_ev, best_idx} : MergedEvent{};
    }
};

template <uint32_t BurstCap = 64U>
struct LiveGreedyMergePolicy
{
    static_assert(BurstCap >= 1U);

    template <qe::ipc::EventStream StreamT, size_t MaxStreams>
    [[nodiscard]] inline MergedEvent select(std::array<StreamT*, MaxStreams>& streams, size_t count) noexcept
    {
        size_t best_idx = MaxStreams;
        uint64_t best_ts = std::numeric_limits<uint64_t>::max();
        const qe::ipc::MarketEvent* best_ev = nullptr;

        size_t fallback_idx = MaxStreams;
        const qe::ipc::MarketEvent* fallback_ev = nullptr;

        const bool cap_reached = (consecutive_count_ >= BurstCap);
        
        for (size_t i = 0; i < count; ++i)
        {
            const qe::ipc::MarketEvent* ev = streams[i]->peek();
            if (ev == nullptr) continue;

            if (cap_reached && i == last_stream_idx_)
            {
                fallback_idx = i;
                fallback_ev = ev;
                continue;
            }

            if (ev->local_ts < best_ts)
            {
                best_ts = ev->local_ts;
                best_idx = i;
                best_ev = ev;
            }
        }

        if (best_ev == nullptr && fallback_ev != nullptr)
        {
            best_idx = fallback_idx;
            best_ev = fallback_ev;
        }

        if (best_ev == nullptr) return {};

        if (best_idx == last_stream_idx_)
        {
            ++consecutive_count_;
        }
        else
        {
            last_stream_idx_ = best_idx;
            consecutive_count_ = 1U;
        }
        return MergedEvent{best_ev, best_idx};
    }

private:
    size_t last_stream_idx_{std::numeric_limits<size_t>::max()};
    uint32_t consecutive_count_{0U};
};

template <qe::ipc::EventStream StreamT, typename MergePolicy, size_t MaxStreams = 8U>
class StreamMerger
{
public:
    void add_stream(StreamT* stream)
    {
        if (stream == nullptr || count_ >= MaxStreams)
        {
            throw std::invalid_argument("StreamMerger: null stream or MaxStreams exceeded");
        }
        streams_[count_++] = stream;
    }

    // Pops next merged event into `out` and returns true; returns false if none ready.
    [[nodiscard]] inline bool poll_next(qe::ipc::MarketEvent& out, size_t& out_stream_idx) noexcept
    {
        // Consume any EndOfStream sentinels before timestamp comparison.
        for (size_t i = 0; i < count_; ++i)
        {
            const qe::ipc::MarketEvent* ev = streams_[i]->peek();
            if (ev != nullptr && ev->event_type == static_cast<uint8_t>(qe::ipc::EventType::EndOfStream)) [[unlikely]]
            {
                streams_[i]->consume();
            }
        }

        const MergedEvent sel = policy_.select(streams_, count_);
        if (sel.event == nullptr) return false;
        
        out = *sel.event;
        out_stream_idx = sel.stream_idx;
        streams_[sel.stream_idx]->consume();
        return true;
    }

    [[nodiscard]] inline bool all_eof() noexcept
    {
        for (size_t i = 0; i < count_; ++i)
        {
            if (!streams_[i]->is_eof()) return false;
        }
        return true;
    }

    [[nodiscard]] size_t stream_count() const noexcept { return count_; }

private:
    std::array<StreamT*, MaxStreams> streams_{};
    size_t count_{0U};
    MergePolicy policy_{};
};

} // namespace qe::engine