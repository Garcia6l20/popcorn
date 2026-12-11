#pragma once

#include "row_of.hpp"

#include <popcorn/periph/stm32/board.hpp>

#include <cstdint>
#include <span>
#include <string_view>

namespace popcorn::periph::stm32
{
/**
 * @brief Timing of the data transfers, in quarters of an HCLK cycle. The bus-bound constants,
 *        `blend_twif` and the register-to-memory constants of 16 and 32 bits per pixel are measured
 *        on an STM32U575 NUCLEO-U575ZI-Q at 4 MHz for the eight shapes of the timing measurement of
 *        2026-12-08. The `narrowing_*` constants are fits of that measurement. The width law of
 *        `fill_period_bits`, `fill_first_slope` and `fill_twif_slope` for any other width is
 *        inferred.
 *
 *        A transfer moves bursts of `burst_bytes` of output. A transfer of `N` bursts ends `latency
 *        + period * N` quarters after START, the burst `j` is in memory from `first + (j - 1) *
 *        interval`, and the watermark line `k` ends `twif` quarters after `latency + period * N_k`.
 *        The bus-bound modes, memory-to-memory, the PFC and the blends, take `bus_word` quarters
 *        per 32-bit word read or written and `bus_rebate` fewer per burst. A register-to-memory
 *        fill is not bus-bound and takes `fill_period_base + fill_period_bits / bits` quarters per
 *        burst of an output of `bits` per pixel.
 */
struct dma2d_burst_timing
{
  /** @brief Bytes of output one burst writes. */
  std::uint32_t burst_bytes = 32;
  /** @brief Quarters per 32-bit word of a bus-bound burst, 1.75 cycles. */
  std::uint32_t bus_word = 7;
  /** @brief Quarters a bus-bound burst takes less than its words, one cycle. */
  std::uint32_t bus_rebate = 4;
  /** @brief Quarters between START and the first burst of a bus-bound transfer ends, 13 cycles. */
  std::uint32_t bus_latency = 52;
  /** @brief Quarters of `bus_latency` for a PFC to an output narrower than its input, 19 cycles.
   *         A fit of three burst counts, residual 2 cycles. */
  std::uint32_t narrowing_latency = 76;
  /** @brief Quarters a PFC to a narrower output takes less per burst than `bus_rebate` gives, a
   *         fit. */
  std::uint32_t narrowing_rebate = 2;
  /** @brief Quarters at which the first burst of a memory-to-memory copy is in memory, 1.5
   *         cycles. */
  std::uint32_t copy_first = 6;
  /** @brief Quarters `TWIF` follows the end of its line in the PFC and blend modes, 27 cycles. */
  std::uint32_t blend_twif = 108;
  /** @brief Quarters `TWIF` follows its line in a PFC to a narrower output, 24 cycles. */
  std::uint32_t narrowing_twif = 96;
  /** @brief Quarters between START and the end of a register-to-memory transfer, beyond the
   *         bursts, 23 cycles. */
  std::uint32_t fill_latency = 92;
  /** @brief Quarters of the part of a register-to-memory burst that does not depend on the
   *         output width, 7 cycles. */
  std::uint32_t fill_period_base = 28;
  /** @brief Quarter bits of a register-to-memory burst: the part of its period that is this
   *         value divided by the bits per pixel. */
  std::uint32_t fill_period_bits = 896;
  /** @brief Quarters a register-to-memory burst interval is shorter than its period, one cycle. */
  std::uint32_t fill_rebate = 4;
  /** @brief Quarters the first register-to-memory burst is later for each 16 bits below 32 per
   *         pixel, 9.5 cycles at 16 bits and none at 32. */
  std::uint32_t fill_first_slope = 38;
  /** @brief Quarters `TWIF` of a register-to-memory transfer lags per 16 bits above 16 per pixel,
   *         8 cycles at 32 bits. */
  std::uint32_t fill_twif_slope = 32;
};

/** @brief Differences between the DMA2D units the model rows serve. */
struct dma2d_variant
{
  /** @brief Manual section that states the access sizes of the slave port, named in the log
   *         records. */
  std::string_view access_rule = "RM0456 19.2";
  /** @brief Manual section that describes the start of a transfer, named in the log records. */
  std::string_view transfer_rule = "RM0456 19.3.14";
  /** @brief Timing of the data transfers. */
  dma2d_burst_timing burst{};
  /** @brief HCLK cycles one 32-bit word of a CLUT table takes on the AHB master port. Inferred,
   *         RM0456 chapter 19 gives no cycle count. */
  std::uint32_t cycles_per_word = 1;
  /** @brief HCLK cycles added to a CLUT loading. Inferred. */
  std::uint32_t line_overhead = 0;
  /** @brief HCLK cycles between START and the first word of a CLUT table. Inferred. */
  std::uint32_t start_latency = 0;
};

/** @brief STM32U575 and STM32U585 DMA2D, RM0456 chapter 19. */
inline constexpr dma2d_variant u5_dma2d{};

/**
 * @brief Factory of the DMA2D model, RM0456 chapter 19.
 * @param variant What differs between the DMA2D of the lines the row serves.
 */
[[nodiscard]] auto dma2d_factory(dma2d_variant variant) -> model_factory;

/** @brief The DMA2D model rows. */
[[nodiscard]] auto dma2d_rows() -> std::span<builtin const>;
}
