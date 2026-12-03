#pragma once

#include <popcorn/export.hpp>

#include <cstdint>
#include <string_view>

namespace popcorn::periph::stm32
{
/**
 * @brief The ECC error hooks of the RAMCFG model as a test sees them, implemented by the built-in
 *        RAMCFG model of the STM32U5 and STM32H5. Reach them with
 *        `dynamic_cast<ecc_error_injector*>(machine.model("RAMCFG"))`. raise_ecc_error stands for
 *        a read of an SRAM that has just detected an error with `ECCE` of the SRAM set: it sets
 *        the flags and latches the address as RM0456 6.6 and RM0481 6.6 describe, follows the
 *        gating of the interrupt enable registers, and changes no memory. While `ECCE` of the SRAM
 *        is clear a read returns the raw value, so it does nothing. inject_ecc_error changes the
 *        memory and the check bits of a word, so that later reads find the error.
 */
class POPCORN_API ecc_error_injector
{
public:
  /** @brief Creates the interface. */
  ecc_error_injector() = default;
  /** @brief Not copyable. */
  ecc_error_injector(ecc_error_injector const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(ecc_error_injector const&) -> ecc_error_injector& = delete;
  /** @brief Not movable. */
  ecc_error_injector(ecc_error_injector&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(ecc_error_injector&&) -> ecc_error_injector& = delete;

  /**
   * @brief Reports an ECC error detected on a read.
   * @param sram SRAM name, `SRAM2`, `SRAM3` or `BKPSRAM`.
   * @param address Absolute bus address of the word, latched in `SEAR` or `DEAR` while `ALE` is
   *        set.
   * @param double_error True for a double error, false for a single error.
   * @throws config_error when the part has no SRAM of that name with ECC.
   */
  virtual void raise_ecc_error(std::string_view sram, std::uint32_t address, bool double_error) = 0;

  /**
   * @brief Makes the word at @p address hold an ECC error as the test procedure of RM0456 6.3.2
   *        and RM0481 6.3.2 leaves it. Memory takes the stored word XOR @p data_mask and the check
   *        byte the code of the stored word XOR @p check_mask, then the word is decoded as setting
   *        `ECCE` decodes it: a syndrome of 0 leaves the flipped word with no error, the column of
   *        a data bit a single error with the corrected word in memory, any other odd syndrome a
   *        single error with the word raw, and an even one a double error with the word raw. A
   *        later CPU or DMA read reports the error as it reports one the procedure left. Sets no
   *        flag itself.
   * @param address Absolute bus address of the word, through the Non-secure or the Secure alias.
   * @param data_mask Data bits to flip.
   * @param check_mask Check bits to flip, bits 0 to 6.
   * @throws std::invalid_argument when @p address is not an aligned word in the ECC range of an
   *         SRAM of the part, or @p check_mask has a bit above bit 6.
   * @throws model_error with model_error::reg `MxCR` when `ECCE` of that SRAM x is clear, or
   *         `MxISR` when the word already holds an error.
   */
  virtual void
      inject_ecc_error(std::uint32_t address, std::uint32_t data_mask, std::uint8_t check_mask) = 0;

protected:
  /** @brief Destroys the interface, only through its model. */
  ~ecc_error_injector() = default;
};
}
