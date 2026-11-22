#pragma once

#include <popcorn/export.hpp>

#include <cstdint>
#include <string_view>

namespace popcorn::periph::stm32
{
/**
 * @brief The ECC error hook of the RAMCFG model as a test sees it, implemented by the built-in
 *        RAMCFG model of the STM32U5 and STM32H5. Reach it with
 *        `dynamic_cast<ecc_error_injector*>(machine.model("RAMCFG"))`. The hook stands for a read
 *        of an SRAM that has just detected an error with `ECCE` of the SRAM set: it sets the flags
 *        and latches the address as RM0456 6.6 and RM0481 6.6 describe, follows the gating of the
 *        interrupt enable registers, and changes no memory. While `ECCE` of the SRAM is clear a
 *        read returns the raw value, so the hook does nothing.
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

protected:
  /** @brief Destroys the interface, only through its model. */
  ~ecc_error_injector() = default;
};
}
