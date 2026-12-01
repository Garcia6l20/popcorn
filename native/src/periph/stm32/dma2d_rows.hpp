#pragma once

#include "row_of.hpp"

#include <popcorn/periph/stm32/board.hpp>

#include <cstdint>
#include <span>
#include <string_view>

namespace popcorn::periph::stm32
{
/** @brief Differences between the DMA2D units the model rows serve. */
struct dma2d_variant
{
  /** @brief Manual section that states the access sizes of the slave port, named in the log
   *         records. */
  std::string_view access_rule = "RM0456 19.2";
  /** @brief Manual section that describes the start of a transfer, named in the log records. */
  std::string_view transfer_rule = "RM0456 19.3.14";
  /** @brief HCLK cycles one 32-bit word of a line or of a CLUT table takes on the AHB master
   *         port, fetched layers and output serialised. Inferred, RM0456 chapter 19 gives no
   *         cycle count. */
  std::uint32_t cycles_per_word = 1;
  /** @brief HCLK cycles added to every line and to a CLUT loading. Inferred. */
  std::uint32_t line_overhead = 0;
  /** @brief HCLK cycles between START and the first line, or the first word of a CLUT table.
   *         Inferred. */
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
