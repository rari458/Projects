#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace qe::util
{

class LatencyHistogram
{
public:
    static constexpr uint64_t FINE_MAX_NS = 10'000ULL;
    static constexpr uint64_t MED_STEP_NS = 100ULL;
    static constexpr uint64_t MED_MAX_NS = 1'000'000ULL;
    static constexpr uint64_t COARSE_STEP_NS = 10'000ULL;
    static constexpr uint64_t COARSE_MAX_NS = 100'000'000ULL;

    static constexpr size_t FINE_BUCKETS = static_cast<size_t>(FINE_MAX_NS);
    static constexpr size_t MED_BUCKETS = static_cast<size_t>((MED_MAX_NS - FINE_MAX_NS) / MED_STEP_NS);
    static constexpr size_t COARSE_BUCKETS = static_cast<size_t>((COARSE_MAX_NS - MED_MAX_NS) / COARSE_STEP_NS);

    void clear() noexcept
    {
        fine_.fill(0);
        med_.fill(0);
        coarse_.fill(0);
        overflow_ = 0;
        count_ = 0;
        min_ns_ = std::numeric_limits<uint64_t>::max();
        max_ns_ = 0;
    }

    inline void record(uint64_t latency_ns) noexcept
    {
        ++count_;
        if (latency_ns < min_ns_) min_ns_ = latency_ns;
        if (latency_ns > max_ns_) max_ns_ = latency_ns;

        if (latency_ns < FINE_MAX_NS) [[likely]]
        {
            ++fine_[static_cast<size_t>(latency_ns)];
        }
        else if (latency_ns < MED_MAX_NS)
        {
            ++med_[static_cast<size_t>((latency_ns - FINE_MAX_NS) / MED_STEP_NS)];
        }
        else if (latency_ns < COARSE_MAX_NS)
        {
            ++coarse_[static_cast<size_t>((latency_ns - MED_MAX_NS) / COARSE_STEP_NS)];
        }
        else ++overflow_;
    }

    [[nodiscard]] uint64_t count() const noexcept { return count_; }
    [[nodiscard]] uint64_t min_ns() const noexcept { return count_ == 0 ? 0 : min_ns_; }
    [[nodiscard]] uint64_t max_ns() const noexcept { return max_ns_; }

    // p in [0.0, 1.0], e.g. 0.99 for p99, 0.9999 for p99.99.
    [[nodiscard]] uint64_t percentile(double p) const noexcept
    {
        if (count_ == 0) return 0;

        const double clamped = std::clamp(p, 0.0, 1.0);
        const uint64_t target = std::max<uint64_t>(1ULL, static_cast<uint64_t>(std::ceil(clamped * static_cast<double>(count_))));

        uint64_t seen = 0;
        for (size_t i = 0; i < FINE_BUCKETS; ++i)
        {
            seen += fine_[i];
            if (seen >= target) return static_cast<uint64_t>(i);
        }
        for (size_t i = 0; i < MED_BUCKETS; ++i)
        {
            seen += med_[i];
            if (seen >= target)
            {
                return std::min(max_ns_, FINE_MAX_NS + static_cast<uint64_t>(i + 1) * MED_STEP_NS);
            }
        }
        for (size_t i = 0; i < COARSE_BUCKETS; ++i)
        {
            seen += coarse_[i];
            if (seen >= target)
            {
                return std::min(max_ns_, MED_MAX_NS + static_cast<uint64_t>(i + 1) * COARSE_STEP_NS);
            }
        }
        return max_ns_;
    }

private:
    std::array<uint64_t, FINE_BUCKETS> fine_{};
    std::array<uint64_t, MED_BUCKETS> med_ {};
    std::array<uint64_t, COARSE_BUCKETS> coarse_{};
    uint64_t overflow_{0};
    uint64_t count_{0};
    uint64_t min_ns_{std::numeric_limits<uint64_t>::max()};
    uint64_t max_ns_{0};
};

} // namespace qe::util
