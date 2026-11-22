#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace popcorn::periph::stm32
{
/** @brief One filter output of the FMAC. */
struct fmac_mac_result
{
  /** @brief The output sample, q1.15. */
  std::int16_t value{};
  /** @brief Whether the 26-bit accumulator wrapped during the sum, the `SR.SAT` flag. */
  bool saturated{};
};

/**
 * @brief The multiply-accumulate of one FMAC output, RM0456 26.3.7, measured on an STM32U575 and an
 *        STM32H573 (board-checks 21 row 10 and 22 row 17). Each product of two q1.15 values has 30
 *        fractional bits and is truncated to the 22 of the accumulator by an arithmetic shift of 8
 *        before the add. The sum wraps modulo 2^26 and the wrap sets the saturation flag. The gain
 *        shifts the accumulator left by @p gain bits and the result is taken at 15 fractional bits
 *        by a shift of 7, then clipped to the q1.15 range or wrapped to its low 16 bits.
 * @param feed_forward Coefficients b0 to b(P-1), the first for the newest input.
 * @param inputs The newest P inputs, the newest first.
 * @param feedback Coefficients a1 to aQ, empty for a FIR.
 * @param outputs The last Q outputs, the newest first, empty for a FIR.
 * @param gain Left shift of the accumulator, 0 to 7.
 * @param clip Whether the 16-bit result saturates instead of wrapping.
 */
[[nodiscard]] constexpr auto fmac_mac(
    std::span<std::int16_t const> feed_forward,
    std::span<std::int16_t const> inputs,
    std::span<std::int16_t const> feedback,
    std::span<std::int16_t const> outputs,
    unsigned                      gain,
    bool                          clip) -> fmac_mac_result
{
  constexpr std::int64_t half  = std::int64_t{1} << 25;
  constexpr std::int64_t range = std::int64_t{1} << 26;
  fmac_mac_result        out{};
  std::int64_t           acc = 0;
  auto const             add = [&](std::int16_t coefficient, std::int16_t sample) {
    acc += (std::int64_t{coefficient} * sample) >> 8;
    if(acc >= half)
    {
      acc -= range;
      out.saturated = true;
    }
    else if(acc < -half)
    {
      acc += range;
      out.saturated = true;
    }
  };
  for(std::size_t k = 0; k < std::min(feed_forward.size(), inputs.size()); ++k)
  {
    add(feed_forward[k], inputs[k]);
  }
  for(std::size_t k = 0; k < std::min(feedback.size(), outputs.size()); ++k)
  {
    add(feedback[k], outputs[k]);
  }
  auto const shifted = (acc * (std::int64_t{1} << std::min(gain, 7u))) >> 7;
  out.value = clip
                ? static_cast<std::int16_t>(std::clamp<std::int64_t>(shifted, INT16_MIN, INT16_MAX))
                : static_cast<std::int16_t>(
                      static_cast<std::uint16_t>(static_cast<std::uint64_t>(shifted) & 0xFFFFu));
  return out;
}
}
