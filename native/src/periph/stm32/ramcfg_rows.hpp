#pragma once

#include "row_of.hpp"

#include <popcorn/periph/stm32/board.hpp>

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

namespace popcorn::periph::stm32
{
/** @brief One SRAM of the RAMCFG register map, the registers `M<index>CR` and the ones after. */
struct ramcfg_sram
{
  /** @brief The x of `MxCR`, 1 to 5. */
  std::size_t index;
  /** @brief Name the test hook takes, as the reference manual spells the memory. */
  std::string_view name;
  /** @brief The SRAM has ECC: `ECCE`, `ALE`, `IER`, `SEAR`, `DEAR`, `ICR` and `ECCKEYR`. */
  bool ecc;
  /** @brief The SRAM has page write protection: `WPR1` and `WPR2`. */
  bool write_protect;
};

/** @brief Differences between the RAMCFG units the model rows serve. */
struct ramcfg_variant
{
  /** @brief The SRAMs the model serves, in register map order. */
  std::span<ramcfg_sram const> srams;
  /** @brief `MxCR` has the wait state field `WSC`. */
  bool wait_states = false;
  /** @brief Manual sections that state the register rules, named in the log records. */
  std::string_view access_rule;
};

inline constexpr std::array<ramcfg_sram, 5> u5_srams{
    {
     {1, "SRAM1", false, false},
     {2, "SRAM2", true, true},
     {3, "SRAM3", true, false},
     {4, "SRAM4", false, false},
     {5, "BKPSRAM", true, false},
     }
};
inline constexpr std::array<ramcfg_sram, 4> h5_srams{
    {
     {1, "SRAM1", false, false},
     {2, "SRAM2", true, true},
     {3, "SRAM3", true, false},
     {5, "BKPSRAM", true, false},
     }
};

/** @brief STM32U5 RAMCFG, RM0456 6.6, SRAM1 to SRAM4 and BKPSRAM. */
inline constexpr ramcfg_variant u5_ramcfg{
    .srams       = u5_srams,
    .wait_states = true,
    .access_rule = "RM0456 6.6"};
/** @brief STM32H5 RAMCFG, RM0481 6.6, SRAM1 to SRAM3 and BKPSRAM. */
inline constexpr ramcfg_variant h5_ramcfg{
    .srams       = h5_srams,
    .wait_states = false,
    .access_rule = "RM0481 6.6"};

/**
 * @brief Factory of the RAMCFG model, RM0456 section 6, RM0481 section 6.
 * @param variant What differs between the RAMCFG of the family the row serves.
 */
[[nodiscard]] auto ramcfg_factory(ramcfg_variant variant) -> model_factory;

/** @brief The RAMCFG model rows. */
[[nodiscard]] auto ramcfg_rows() -> std::span<builtin const>;
}
