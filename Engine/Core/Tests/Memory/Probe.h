#pragma once

#include <cstddef>

namespace MemoryProbe
{
// An odd byte count distinguishes the original request from rounded capacity.
inline constexpr std::size_t Bytes = 521;
inline constexpr std::size_t Alignment = 128;
} // namespace MemoryProbe
