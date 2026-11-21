#pragma once

namespace popcorn::periph::stm32
{
/** @brief Lowest die temperature of the board source in degrees Celsius, exclusive: absolute
 *         zero. */
inline constexpr double die_c_floor = -273.15;
/** @brief Highest die temperature of the board source in degrees Celsius. */
inline constexpr double die_c_ceiling = 200.0;

/**
 * @brief Thermal configuration of the board: the die temperature the machine-level source
 *        starts at and returns to after a power cycle.
 */
struct thermal_options
{
  /** @brief Die temperature in degrees Celsius, above die_c_floor and at most die_c_ceiling.
   * 30.0 is the DTS reference temperature T0, RM0481 29.3.7. */
  double die_c = 30.0;
};
}
