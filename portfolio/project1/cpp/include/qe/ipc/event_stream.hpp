// cpp/include/qe/ipc/event_stream.hpp
#pragma once

#include "qe/ipc/abi.hpp"
#include <concepts>

namespace qe::ipc
{

template <typename T>
concept EventStream = requires(T& stream)
{
    { stream.peek() } noexcept -> std::same_as<const MarketEvent*>;
    { stream.consume() } noexcept -> std::same_as<void>;
    { stream.is_eof() } noexcept -> std::same_as<bool>;
};

} // namespace qe::ipc
