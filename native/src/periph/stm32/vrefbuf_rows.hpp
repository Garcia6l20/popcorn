#pragma once

#include "row_of.hpp"

#include <popcorn/periph/stm32/board.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace popcorn::periph::stm32
{
inline constexpr std::array<std::uint16_t, 2> l4_vrs_millivolts{2048, 2500};
inline constexpr std::array<std::uint16_t, 4> u5_vrs_millivolts{1500, 1800, 2048, 2500};
inline constexpr std::array<std::uint16_t, 3> h5_vrs_millivolts{2500, 2048, 1800};
inline constexpr std::array<std::uint8_t, 4>  u5_trim_per_vrs{0x23, 0x25, 0x24, 0x24};
inline constexpr std::array<std::uint8_t, 3>  h5_trim_per_vrs{0x23, 0x22, 0x21};

/** @brief Differences between the VREFBUF peripherals the model rows serve. */
struct vrefbuf_variant
{
  /** @brief Width of the VRS field of `CSR`, which the description must agree with. */
  unsigned vrs_width = 3;
  /** @brief Output voltage in millivolts per VRS code. A code at or above the size is reserved. */
  std::span<std::uint16_t const> vrs_millivolts;
  /** @brief A VRS write loads `CCR.TRIM` from trim_per_vrs, until a write to `CCR`. */
  bool trim_reloads_on_vrs = true;
  /** @brief `CCR.TRIM` a VRS write loads, per VRS code. Empty without a reload. */
  std::span<std::uint8_t const> trim_per_vrs;
  /** @brief `CCR.TRIM` after a reset. */
  std::uint8_t trim_reset = 0x23;
  /** @brief Time from the buffer start to `VRR` 1, in picoseconds. */
  std::uint64_t start_ps = 0;
  /** @brief Manual sections that state the register rules, named in the log records. */
  std::string_view access_rule = "RM0456 36.5";
};

/** @brief STM32U5 VREFBUF, RM0456 36, start-up time tSTART of DS13086 and DS13737. */
inline constexpr vrefbuf_variant u5_vrefbuf{
    .vrs_width           = 3,
    .vrs_millivolts      = u5_vrs_millivolts,
    .trim_reloads_on_vrs = true,
    .trim_per_vrs        = u5_trim_per_vrs,
    .trim_reset          = 0x23,
    .start_ps            = 240'000'000,
    .access_rule         = "RM0456 36.5"};
/** @brief STM32H5 VREFBUF, RM0481 31, start-up time tSTART of DS14121 and DS14258. */
inline constexpr vrefbuf_variant h5_vrefbuf{
    .vrs_width           = 3,
    .vrs_millivolts      = h5_vrs_millivolts,
    .trim_reloads_on_vrs = true,
    .trim_per_vrs        = h5_trim_per_vrs,
    .trim_reset          = 0x23,
    .start_ps            = 500'000'000,
    .access_rule         = "RM0481 31.5"};
/** @brief STM32L4 VREFBUF, RM0351 21, start-up time tSTART of DS10198 and DS10199. */
inline constexpr vrefbuf_variant l4_vrefbuf{
    .vrs_width           = 1,
    .vrs_millivolts      = l4_vrs_millivolts,
    .trim_reloads_on_vrs = false,
    .trim_per_vrs        = {},
    .trim_reset          = 0x23,
    .start_ps            = 500'000'000,
    .access_rule         = "RM0351 21.4"};

/**
 * @brief Factory of the VREFBUF model, RM0456 section 36, RM0481 section 31, RM0351 section 21.
 * @param variant What differs between the VREFBUF of the family the row serves.
 */
[[nodiscard]] auto vrefbuf_factory(vrefbuf_variant variant) -> model_factory;

/** @brief The VREFBUF model rows. */
[[nodiscard]] auto vrefbuf_rows() -> std::span<builtin const>;
}
