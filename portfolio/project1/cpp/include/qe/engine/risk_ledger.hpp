#pragma once

#include "qe/ipc/abi.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>

namespace qe::engine
{

__extension__ using int128_t = __int128;

[[nodiscard]] inline int64_t calc_notional_scaled(int64_t price, int64_t qty) noexcept
{
    const int128_t prod = static_cast<int128_t>(price) * static_cast<int128_t>(qty);
    return static_cast<int64_t>(prod / static_cast<int128_t>(qe::ipc::FIXED_POINT_SCALE));
}

struct RiskConfig
{
    int64_t max_abs_position{10LL * qe::ipc::FIXED_POINT_SCALE};
    int64_t max_drawdown{50'000LL * qe::ipc::FIXED_POINT_SCALE};
    int64_t maker_fee_bps_x100{0};    // e.g. -100 = -1 bps rebate, +100 = +1 bps fee
    int64_t taker_fee_bps_x100{500};  // e.g. +500 = +5 bps taker fee
    size_t max_pnl_samples{1'000'000U};
    size_t max_fills{250'000U};
};

struct FillRecord
{
    uint64_t ts{0ULL};
    int64_t price{0};
    int64_t qty{0};
    int64_t fee{0};
    uint8_t side{0U};
    uint8_t is_maker{0U};
    uint8_t _pad[6]{};
};

static_assert(sizeof(FillRecord) == 40);

class RiskLedger
{
public:
    explicit RiskLedger(RiskConfig cfg = {})
        : cfg_(cfg),
          pnl_curve_(cfg.max_pnl_samples > 0U ? std::make_unique<double[]>(cfg.max_pnl_samples) : nullptr),
          pnl_ts_(cfg.max_pnl_samples > 0U ? std::make_unique<uint64_t[]>(cfg.max_pnl_samples) : nullptr),
          fills_(cfg.max_fills > 0U ? std::make_unique<FillRecord[]>(cfg.max_fills) : nullptr)
    {
    }

    [[nodiscard]] inline bool can_submit(qe::ipc::Side side, int64_t qty) noexcept
    {
        if (kill_switch_ || qty <= 0)
        {
            ++risk_reject_count_;
            return false;
        }
        const int64_t delta = (side == qe::ipc::Side::Bid) ? qty : -qty;
        const int64_t projected = position_ + delta;
        if (std::abs(projected) > cfg_.max_abs_position)
        {
            ++risk_reject_count_;
            return false;
        }
        return true;
    }

    inline void on_fill(uint64_t ts, qe::ipc::Side side, int64_t price, int64_t qty, bool is_maker) noexcept
    {
        const int64_t notional = calc_notional_scaled(price, qty);
        const int64_t fee_rate = is_maker ? cfg_.maker_fee_bps_x100 : cfg_.taker_fee_bps_x100;
        const int64_t fee = static_cast<int64_t>((static_cast<int128_t>(notional) * static_cast<int128_t>(fee_rate)) / 1'000'000);

        if (side == qe::ipc::Side::Bid)
        {
            position_ += qty;
            cash_ -= (notional + fee);
        }
        else
        {
            position_ -= qty;
            cash_ += (notional - fee);
        }

        total_fees_ += fee;
        ++total_fills_;
        if (is_maker) ++maker_fills_;
        else ++taker_fills_;

        if (fill_count_ < cfg_.max_fills)
        {
            fills_[fill_count_++] = FillRecord{ts, price, qty, fee, static_cast<uint8_t>(side), static_cast<uint8_t>(is_maker ? 1U : 0U), {}};
        }
    }

    [[nodiscard]] inline int64_t mark_to_market_scaled(int64_t mid_price) const noexcept
    {
        return cash_ + calc_notional_scaled(mid_price, position_);
    }

    inline void record_pnl(uint64_t ts, int64_t mid_price) noexcept
    {
        if (mid_price <= 0) return;
        const int64_t equity = mark_to_market_scaled(mid_price);
        if (equity > peak_equity_) peak_equity_ = equity;
        if (cfg_.max_drawdown > 0 && (peak_equity_ - equity) > cfg_.max_drawdown)
        {
            kill_switch_ = true;
        }

        if (pnl_count_ < cfg_.max_pnl_samples)
        {
            pnl_ts_[pnl_count_] = ts;
            pnl_curve_[pnl_count_] = static_cast<double>(equity) / static_cast<double>(qe::ipc::FIXED_POINT_SCALE);
            ++pnl_count_;
        }
    }

    [[nodiscard]] int64_t position() const noexcept { return position_; }
    [[nodiscard]] int64_t cash_scaled() const noexcept { return cash_; }
    [[nodiscard]] int64_t total_fees_scaled() const noexcept { return total_fees_; }
    [[nodiscard]] bool kill_switched() const noexcept { return kill_switch_; }
    [[nodiscard]] uint64_t total_fills() const noexcept { return total_fills_; }
    [[nodiscard]] uint64_t maker_fills() const noexcept { return maker_fills_; }
    [[nodiscard]] uint64_t taker_fills() const noexcept { return taker_fills_; }
    [[nodiscard]] uint64_t risk_reject_count() const noexcept { return risk_reject_count_; }

    // Raw buffer pointers exposed zero-copy to Python/NumPy in Phase 4.
    [[nodiscard]] const double* pnl_data() const noexcept { return pnl_curve_.get(); }
    [[nodiscard]] const uint64_t* pnl_ts_data() const noexcept { return pnl_ts_.get(); }
    [[nodiscard]] size_t pnl_count() const noexcept { return pnl_count_; }
    [[nodiscard]] const FillRecord* fills_data() const noexcept { return fills_.get(); }
    [[nodiscard]] size_t fill_count() const noexcept { return fill_count_; }


private:
    RiskConfig cfg_{};
    std::unique_ptr<double[]> pnl_curve_;
    std::unique_ptr<uint64_t[]> pnl_ts_;
    std::unique_ptr<FillRecord[]> fills_;

    int64_t position_{0};
    int64_t cash_{0};
    int64_t total_fees_{0};
    int64_t peak_equity_{0};
    uint64_t total_fills_{0ULL};
    uint64_t maker_fills_{0ULL};
    uint64_t taker_fills_{0ULL};
    uint64_t risk_reject_count_{0ULL};
    size_t pnl_count_{0U};
    size_t fill_count_{0U};
    bool kill_switch_{false};
};

} // namespace qe::engine