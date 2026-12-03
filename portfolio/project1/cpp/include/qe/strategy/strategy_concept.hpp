#pragma once

#include "qe/book/book_types.hpp"
#include "qe/ipc/abi.hpp"

#include <concepts>
#include <cstdint>

namespace qe::strategy
{

template <typename S, typename BookT, typename ContextT>
concept TradingStrategy = qe::book::OrderBookView<BookT> && requires(
    S& strat, const BookT& book, const qe::ipc::MarketEvent& ev, ContextT& ctx
)
{
    { strat.on_market_update(book, ev, ctx) } noexcept -> std::same_as<void>;
    { strat.on_fill(int64_t{}, int64_t{}, qe::ipc::Side{}, bool{}) } noexcept -> std::same_as<void>;
};

} // namespace qe::strategy