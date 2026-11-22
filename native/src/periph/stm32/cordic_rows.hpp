#pragma once

#include "row_of.hpp"

#include <span>

namespace popcorn::periph::stm32
{
/** @brief Factory of the CORDIC model, RM0456 chapter 25 and RM0481 chapter 20. */
[[nodiscard]] auto cordic_factory() -> model_factory;

/** @brief The CORDIC model row, the STM32U5 and STM32H5. */
[[nodiscard]] auto cordic_rows() -> std::span<builtin const>;
}
