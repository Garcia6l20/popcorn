#pragma once

#include <popcorn/core/services.hpp>

#include <cstddef>
#include <span>

namespace popcorn::periph::stm32
{
/**
 * @brief Writes @p bytes at @p at as the RAMCFG model changes SRAM content: through the
 *        unfiltered debugger path, which drops translated code over the range, so code the
 *        firmware runs from the range sees the new bytes.
 * @return Whether every byte was written.
 */
[[nodiscard]] inline auto
    write_through(core::machine_services& services, address at, std::span<std::byte const> bytes)
        -> bool
{
  return services.write_block(at, bytes, initiator::debugger).has_value();
}
}
