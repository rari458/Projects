#include "qe/engine/matching_engine.hpp"
#include <future>
#include <iterator>
#include <sys/types.h>
#include "qe/engine/risk_ledger.hpp"
#include "qe/engine/stream_merger.hpp"
#include "qe/ipc/clock.hpp"
#include "qe/ipc/mmap_stream.hpp"
#include "qe/ipc/shm_consumer.hpp"
#include "qe/strategy/obi_market_maker.hpp"
#include "qe/util/cpu_affinity.hpp"

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <immintrin.h>
#include <memory>
#include <stdexcept>
#include <string>

namespace py = pybind11;

namespace
{

using qe::book::MboBook;
using qe::book::MbpBook;
using qe::engine::DeterministicReplayMergePolicy;
using qe::engine::EngineConfig;
using qe::engine::FillRecord;
using qe::engine::LiveGreedyMergePolicy;
using qe::engine::MatchingEngine;
using qe::engine::RiskConfig;
using qe::engine::RiskLedger;
using qe::engine::StreamMerger;
using qe::ipc::FIXED_POINT_SCALE;
using qe::ipc::MarketEvent;
using qe::ipc::MmapTapeStream;
using qe::ipc::monotonic_raw_ns;
using qe::ipc::ShmConsumer;
using qe::strategy::ObiMarketMaker;
using qe::strategy::ObiStrategyConfig;

[[nodiscard]] int64_t scale_fp(double value)
{
    if (!std::isfinite(value))
    {
        throw std::invalid_argument("Fixed-point parameter must be finite");
    }
    return static_cast<int64_t>(std::llround(value * static_cast<double>(FIXED_POINT_SCALE)));
}

template <typename T>
[[nodiscard]] py::array_t<T> make_readonly_view(
    const std::shared_ptr<RiskLedger>& owner,
    const T* ptr,
    size_t count
)
{
    static const T empty_sentinel{};
    const T* data_ptr = (count > 0U && ptr != nullptr) ? ptr : &empty_sentinel;

    auto* holder = new std::shared_ptr<RiskLedger>(owner);
    py::capsule base(holder, [](void* raw) noexcept {
        delete static_cast<std::shared_ptr<RiskLedger>*>(raw);
    });

    py::array_t<T> arr(
        {static_cast<py::ssize_t>(count)},
        {static_cast<py::ssize_t>(sizeof(T))},
        data_ptr,
        base
    );
    arr.attr("setflags")(py::arg("write") = false);
    return arr;
}

class BacktestResult
{
public:
    BacktestResult(
        std::shared_ptr<RiskLedger> ledger,
        uint64_t events_processed,
        uint64_t elapsed_ns,
        int64_t final_mid_price
    ) noexcept
        : ledger_(std::move(ledger)),
          events_processed_(events_processed),
          elapsed_ns_(elapsed_ns),
          final_mid_price_(final_mid_price)
    {
    }

    [[nodiscard]] py::array_t<double> get_pnl_array() const
    {
        return make_readonly_view<double>(ledger_, ledger_->pnl_data(), ledger_->pnl_count());
    }

    [[nodiscard]] py::array_t<uint64_t> get_pnl_timestamps() const
    {
        return make_readonly_view<uint64_t>(ledger_, ledger_->pnl_ts_data(), ledger_->pnl_count());
    }

    [[nodiscard]] py::array_t<FillRecord> get_fills_array() const
    {
        return make_readonly_view<FillRecord>(ledger_, ledger_->fills_data(), ledger_->fill_count());
    }

    [[nodiscard]] uint64_t events_processed() const noexcept { return events_processed_; }
    [[nodiscard]] uint64_t elapsed_ns() const noexcept { return elapsed_ns_; }
    [[nodiscard]] double throughput_mops() const noexcept
    {
        if (elapsed_ns_ == 0ULL) return 0.0;
        const double elapsed_s = static_cast<double>(elapsed_ns_) / 1e9;
        return (static_cast<double>(events_processed_) / elapsed_s) / 1e6;
    }

    [[nodiscard]] uint64_t total_fills() const noexcept { return ledger_->total_fills(); }
    [[nodiscard]] uint64_t maker_fills() const noexcept { return ledger_->maker_fills(); }
    [[nodiscard]] uint64_t taker_fills() const noexcept { return ledger_->taker_fills(); }
    [[nodiscard]] uint64_t risk_reject_count() const noexcept { return ledger_->risk_reject_count(); }
    [[nodiscard]] bool kill_switched() const noexcept { return ledger_->kill_switched(); }

    [[nodiscard]] int64_t position_scaled() const noexcept { return ledger_->position(); }
    [[nodiscard]] int64_t cash_scaled() const noexcept { return ledger_->cash_scaled(); }
    [[nodiscard]] int64_t equity_scaled() const noexcept
    {
        return (final_mid_price_ > 0) ? ledger_->mark_to_market_scaled(final_mid_price_) : ledger_->cash_scaled();
    }

    [[nodiscard]] double position() const noexcept
    {
        return static_cast<double>(ledger_->position()) / static_cast<double>(FIXED_POINT_SCALE);
    }

    [[nodiscard]] double final_equity() const noexcept
    {
        return static_cast<double>(equity_scaled()) / static_cast<double>(FIXED_POINT_SCALE);
    }

private:
    std::shared_ptr<RiskLedger> ledger_;
    uint64_t events_processed_{0ULL};
    uint64_t elapsed_ns_{0ULL};
    int64_t final_mid_price_{0};
};

class HybridEnvironment
{
public:
    HybridEnvironment(
        std::string shared_mem_name,
        std::string latency_model,
        double latency_ms,
        std::string tape_path,
        std::string mode,
        double base_price,
        double tick_size,
        double entry_threshold,
        uint64_t cooldown_ns,
        bool passive_maker,
        uint64_t pnl_sample_stride,
        size_t max_pnl_samples,
        size_t max_fills,
        uint64_t max_events,
        int pin_core,
        bool live_mode,
        int timeout_ms
    )
        : shared_mem_name_(std::move(shared_mem_name)),
          tape_path_(std::move(tape_path)),
          mode_(std::move(mode)),
          base_price_scaled_(scale_fp(base_price)),
          tick_size_scaled_(scale_fp(tick_size)),
          entry_threshold_(entry_threshold),
          cooldown_ns_(cooldown_ns),
          passive_maker_(passive_maker),
          pnl_sample_stride_(pnl_sample_stride),
          max_pnl_samples_(max_pnl_samples),
          max_fills_(max_fills),
          max_events_(max_events),
          pin_core_(pin_core),
          live_mode_(live_mode),
          timeout_ms_(timeout_ms)
    {
        const bool has_shm = !shared_mem_name_.empty();
        const bool has_tape = !tape_path_.empty();
        if (has_shm == has_tape)
        {
            throw std::invalid_argument("Provide exactly one of shared_mem_name or tape_path");
        }
        if (mode_ != "l3" && mode_ != "l2")
        {
            throw std::invalid_argument("mode must be 'l3' or 'l2'");
        }
        if (tick_size_scaled_ <= 0)
        {
            throw std::invalid_argument("tick_size must be > 0");
        }
        if (latency_ms < 0.0 || !std::isfinite(latency_ms))
        {
            throw std::invalid_argument("latency_ms must be finite and >= 0");
        }
        if (latency_model == "constant")
        {
            oe_latency_ns_ = static_cast<uint64_t>(std::llround(latency_ms * 1e6));
        }
        else if (latency_model == "zero")
        {
            oe_latency_ns_ = 0ULL;
        }
        else
        {
            throw std::invalid_argument("Unsupported latency_model (expected 'constant' or 'zero')");
        }
    }

    [[nodiscard]] BacktestResult run() const
    {
        py::gil_scoped_release release;

        if (pin_core_ >= 0)
        {
            qe::util::pin_thread_to_core(pin_core_);
        }

        if (mode_ == "l3")
        {
            MboBook book(base_price_scaled_, tick_size_scaled_, 262'144U);
            return run_with_book(book);
        }
        MbpBook book(base_price_scaled_, tick_size_scaled_);
        return run_with_book(book);
    }

private:
    template <typename BookT, typename StreamT, typename MergePolicy>
    [[nodiscard]] BacktestResult execute_loop(
        BookT& book,
        StreamMerger<StreamT, MergePolicy, 1U>& merger
    ) const
    {
        ObiStrategyConfig scfg{};
        scfg.entry_threshold = entry_threshold_;
        scfg.cooldown_ns = cooldown_ns_;
        scfg.passive_maker = passive_maker_;
        ObiMarketMaker strat(scfg);

        RiskConfig rcfg{};
        rcfg.max_pnl_samples = max_pnl_samples_;
        rcfg.max_fills = max_fills_;
        auto ledger = std::make_shared<RiskLedger>(rcfg);

        EngineConfig ecfg{};
        ecfg.oe_latency_ns = oe_latency_ns_;
        ecfg.pnl_sample_stride = pnl_sample_stride_;

        MatchingEngine<BookT, ObiMarketMaker> engine(book, strat, *ledger, ecfg);

        const uint64_t t0 = monotonic_raw_ns();
        MarketEvent ev{};
        size_t sidx = 0U;
        uint32_t empty_spins = 0U;
        while (!merger.all_eof())
        {
            if (max_events_ > 0ULL && engine.events_processed() >= max_events_)
            {
                break;
            }
            if (merger.poll_next(ev, sidx))
            {
                empty_spins = 0U;
                engine.process_event(ev);
            }
            else
            {
                if (++empty_spins >= 65'536U) [[unlikely]]
                {
                    empty_spins = 0U;
                    py::gil_scoped_acquire gil;
                    if (PyErr_CheckSignals() != 0)
                    {
                        throw py::error_already_set();
                    }
                }
                _mm_pause();
            }
        }
        const uint64_t t1 = monotonic_raw_ns();

        return BacktestResult(
            std::move(ledger),
            engine.events_processed(),
            t1 - t0,
            book.mid_price()
        );
    }

    template <typename BookT>
    [[nodiscard]] BacktestResult run_with_book(BookT& book) const
    {
        if (!tape_path_.empty())
        {
            MmapTapeStream stream;
            stream.open(tape_path_);
            StreamMerger<MmapTapeStream, DeterministicReplayMergePolicy, 1U> merger;
            merger.add_stream(&stream);
            return execute_loop(book, merger);
        }

        ShmConsumer stream;
        stream.attach(shared_mem_name_, std::chrono::milliseconds(timeout_ms_));
        if (live_mode_)
        {
            StreamMerger<ShmConsumer, LiveGreedyMergePolicy<64U>, 1U> merger;
            merger.add_stream(&stream);
            return execute_loop(book, merger);
        }
        StreamMerger<ShmConsumer, DeterministicReplayMergePolicy, 1U> merger;
        merger.add_stream(&stream);
        return execute_loop(book, merger);
    }

    std::string shared_mem_name_;
    std::string tape_path_;
    std::string mode_;
    int64_t base_price_scaled_{0};
    int64_t tick_size_scaled_{0};
    double entry_threshold_{0.25};
    uint64_t cooldown_ns_{10'000ULL};
    bool passive_maker_{true};
    uint64_t oe_latency_ns_{5'000ULL};
    uint64_t pnl_sample_stride_{64ULL};
    size_t max_pnl_samples_{500'000U};
    size_t max_fills_{250'000U};
    uint64_t max_events_{0ULL};
    int pin_core_{-1};
    bool live_mode_{false};
    int timeout_ms_{15'000};
};

} // namespace

PYBIND11_MODULE(core_engine, m)
{
    m.doc() = "Zero-copy C++ 20 matching engine bindings for quantitative research";
    m.attr("FIXED_POINT_SCALE") = FIXED_POINT_SCALE;

    PYBIND11_NUMPY_DTYPE(FillRecord, ts, price, qty, fee, side, is_maker);

    py::class_<BacktestResult>(m, "BacktestResult")
        .def("get_pnl_array", &BacktestResult::get_pnl_array)
        .def("get_pnl_timestamps", &BacktestResult::get_pnl_timestamps)
        .def("get_fills_array", &BacktestResult::get_fills_array)
        .def_property_readonly("events_processed", &BacktestResult::events_processed)
        .def_property_readonly("elapsed_ns", &BacktestResult::elapsed_ns)
        .def_property_readonly("throughput_mops", &BacktestResult::throughput_mops)
        .def_property_readonly("total_fills", &BacktestResult::total_fills)
        .def_property_readonly("maker_fills", &BacktestResult::maker_fills)
        .def_property_readonly("taker_fills", &BacktestResult::taker_fills)
        .def_property_readonly("risk_reject_count", &BacktestResult::risk_reject_count)
        .def_property_readonly("kill_switched", &BacktestResult::kill_switched)
        .def_property_readonly("position_scaled", &BacktestResult::position_scaled)
        .def_property_readonly("cash_scaled", &BacktestResult::cash_scaled)
        .def_property_readonly("equity_scaled", &BacktestResult::equity_scaled)
        .def_property_readonly("position", &BacktestResult::position)
        .def_property_readonly("final_equity", &BacktestResult::final_equity);

    py::class_<HybridEnvironment>(m, "HybridEnvironment")
        .def(
            py::init<
                std::string,
                std::string,
                double,
                std::string,
                std::string,
                double,
                double,
                double,
                uint64_t,
                bool,
                uint64_t,
                size_t,
                size_t,
                uint64_t,
                int,
                bool,
                int>(),
            py::arg("shared_mem_name") = "",
            py::arg("latency_model") = "constant",
            py::arg("latency_ms") = 0.005,
            py::arg("tape_path") = "",
            py::arg("mode") = "l3",
            py::arg("base_price") = 90'000.0,
            py::arg("tick_size") = 0.01,
            py::arg("entry_threshold") = 0.25,
            py::arg("cooldown_ns") = 10'000ULL,
            py::arg("passive_maker") = true,
            py::arg("pnl_sample_stride") = 64ULL,
            py::arg("max_pnl_samples") = 500'000U,
            py::arg("max_fills") = 250'000U,
            py::arg("max_events") = 0ULL,
            py::arg("pin_core") = -1,
            py::arg("live_mode") = false,
            py::arg("timeout_ms") = 15'000
        )
        .def("run", &HybridEnvironment::run);
}
