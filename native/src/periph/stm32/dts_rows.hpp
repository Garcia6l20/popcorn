#pragma once

#include "row_of.hpp"

#include <popcorn/periph/stm32/board.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace popcorn::periph::stm32
{
/** @brief Differences between the DTS units the model rows serve. */
struct dts_variant
{
  /** @brief `T0VALR1.TS1_FMT0`, the PTAT frequency at T0 in hundreds of Hertz. */
  std::uint16_t fmt0 = 7240;
  /** @brief `T0VALR1.TS1_T0`, 0 meaning 30 degrees Celsius. */
  std::uint8_t t0 = 0;
  /** @brief `RAMPVALR.TS1_RAMP_COEFF`, the PTAT slope in Hertz per degree Celsius. */
  std::uint16_t ramp = 2140;
  /** @brief Time from `TS1_EN` to `TS1_RDY` in picoseconds. */
  std::uint64_t enable_ps = 116'000'000;
  /** @brief Time from the start write to the fall of `TS1_RDY` in picoseconds. */
  std::uint64_t rdy_fall_ps = 625'000;
  /** @brief LSE mode: fixed part of the time to `TS1_ITEF` in picoseconds. */
  std::uint64_t lse_fixed_ps = 1'460'625'000;
  /** @brief LSE mode: time to `TS1_ITEF` added per `TS1_SMP_TIME` step in picoseconds. */
  std::uint64_t lse_per_smp_ps = 30'625'000;
  /** @brief LSE mode: time from `TS1_ITEF` to `TS1_RDY` in picoseconds. */
  std::uint64_t lse_ready_ps = 243'750'000;
  /** @brief PCLK mode: cycles added to the count for `HSREF_CLK_DIV` 1 before `TS1_ITEF`. */
  std::uint32_t pclk_cal_d1 = 320;
  /** @brief PCLK mode: cycles added to the count for `HSREF_CLK_DIV` 64 before `TS1_ITEF`. */
  std::uint32_t pclk_cal_d64 = 9024;
  /** @brief Highest DTS input frequency, PCLK over `HSREF_CLK_DIV`, the calibration allows. */
  std::uint64_t input_max_hz = 1'000'000;
  /** @brief Trigger signals `TS1_INTRIG_SEL` 1 to 4 select, RM0481 Table 299. */
  std::array<std::string_view, 4> trigger_signals{
      "lptim1_ch1", "lptim2_ch1", "lptim3_ch1", "exti13"};
};

/** @brief STM32H5 DTS, RM0481 29, constants measured on an STM32H573IIKxQ. */
inline constexpr dts_variant h5_dts{};

/**
 * @brief Factory of the DTS model, RM0481 section 29.
 * @param variant What differs between the DTS of the family the row serves.
 */
[[nodiscard]] auto dts_factory(dts_variant variant) -> model_factory;

/** @brief The DTS model rows. */
[[nodiscard]] auto dts_rows() -> std::span<builtin const>;
}
