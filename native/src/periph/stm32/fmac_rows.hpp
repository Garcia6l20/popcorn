#pragma once

#include "row_of.hpp"

#include <cstdint>
#include <span>

namespace popcorn::periph::stm32
{
/**
 * @brief Output side of the FMAC, found by a test through the machine's peers. A filter pushes
 *        its results through it into the Y buffer.
 */
class fmac_output_port
{
public:
  /** @brief Creates the interface. */
  fmac_output_port() = default;
  /** @brief Not copyable. */
  fmac_output_port(fmac_output_port const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(fmac_output_port const&) -> fmac_output_port& = delete;
  /** @brief Not movable. */
  fmac_output_port(fmac_output_port&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(fmac_output_port&&) -> fmac_output_port& = delete;

  /**
   * @brief Stores one output sample in the Y buffer at the write pointer.
   * @param value Sample.
   * @return Whether it was stored, false when the Y buffer is full of unread samples or its
   *         configuration does not fit the local memory.
   */
  virtual auto push_output(std::int16_t value) -> bool = 0;

protected:
  /** @brief Destroys the interface, only through its model. */
  ~fmac_output_port() = default;
};

/** @brief Factory of the FMAC model, RM0456 chapter 26 and RM0481 chapter 21. */
[[nodiscard]] auto fmac_factory() -> model_factory;

/** @brief The FMAC model row, the STM32U5 and STM32H5. */
[[nodiscard]] auto fmac_rows() -> std::span<builtin const>;
}
