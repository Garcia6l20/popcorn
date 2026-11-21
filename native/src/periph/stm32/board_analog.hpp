#pragma once

#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/thermal.hpp>

namespace popcorn::periph::stm32
{
/**
 * @brief Factory of the hidden `ANALOG` model, the machine-level analog source of the board.
 * @param options Die temperature the source starts at and returns to after a power cycle.
 */
[[nodiscard]] auto board_analog_factory(thermal_options options) -> model_factory;
}
