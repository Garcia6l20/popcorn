#pragma once

#include "ecc_code.hpp"
#include "family_names.hpp"
#include "row_of.hpp"

#include <popcorn/periph/stm32/board.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace popcorn::periph::stm32
{
/** @brief What a CPU write into the ECC range of an SRAM does right after `ECCE` was set
 *         following its erase. */
enum class ecc_enable_after_erase : std::uint8_t
{
  /** @brief It lands. */
  none,
  /** @brief Silicon hangs the core and the debug port, the model raises model_error. */
  cpu_write_hangs,
};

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
  /** @brief Description region of the Non-secure alias the SRAM sits in. */
  std::string_view region;
  /** @brief Offset of the SRAM in that region. */
  std::uint32_t offset;
  /** @brief Size of the SRAM in bytes, 0 for the rest of the region. An SRAM that starts past
   *         the end of the region has no memory on the part. */
  std::uint32_t size;
  /** @brief FLASH option field that enables the ECC check at 0, empty without ECC. */
  field_name ecc_option;
  /** @brief FLASH option field that erases the SRAM at a system reset at 0, empty when no option
   *         erases it. */
  field_name reset_option;
  /** @brief Bytes from the start of the SRAM that ECC covers, 0 for all of it. */
  std::uint32_t ecc_bytes = 0;
  /** @brief Bytes at the end of the SRAM that hold its check bytes, a BusFault for every access
   *         while `ECCE` is set, 0 for none. */
  std::uint32_t storage_bytes = 0;
  /** @brief The check byte block holds the check byte of data word i at byte i while `ECCE` is
   *         clear, as the firmware reads and writes it. */
  bool check_in_storage = false;
  /** @brief A CPU write into the ECC range right after `ECCE` was set following an erase. */
  ecc_enable_after_erase after_erase = ecc_enable_after_erase::none;
};

/** @brief What a CPU write into an SRAM does while its software erase runs. */
enum class erase_write : std::uint8_t
{
  /** @brief It lands. */
  survives,
  /** @brief Silicon hangs the core and the debug port, the model raises model_error. */
  hangs,
};

/** @brief Test view of the RAMCFG check-byte shadow. */
class ecc_shadow_probe
{
public:
  /**
   * @brief The words RAMCFG holds as ECC errors for an SRAM, by word index, empty while its `ECCE`
   *        is clear.
   * @param group The x of `MxCR`.
   */
  [[nodiscard]] virtual auto entries(std::size_t group) const -> std::vector<ecc::entry> = 0;

  /**
   * @brief How many reads of an entry word RAMCFG has seen for an SRAM since the model was built,
   *        one per entry word an access covers.
   * @param group The x of `MxCR`.
   */
  [[nodiscard]] virtual auto entry_reads(std::size_t group) const -> std::uint64_t = 0;

  /**
   * @brief The check bytes RAMCFG holds for an SRAM, one per data word, read from its check byte
   *        block where the SRAM keeps them there, empty while its `ECCE` is set or before it was
   *        ever cleared.
   * @param group The x of `MxCR`.
   */
  [[nodiscard]] virtual auto check_bytes(std::size_t group) const -> std::vector<std::uint8_t> = 0;

protected:
  ~ecc_shadow_probe() = default;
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
  /** @brief A CPU write into an SRAM during its software erase. */
  erase_write cpu_write_during_erase = erase_write::survives;
  /** @brief HCLK cycles after an erase end and after an `ECCE` set during which a CPU write of
   *         an SRAM with ecc_enable_after_erase::cpu_write_hangs hangs. */
  std::uint32_t settle_cycles = 0;
};

inline constexpr std::array<ramcfg_sram, 5> u5_srams{
    {
     {1, "SRAM1", false, false, "SRAM_NS", 0x0'0000, 0x3'0000, {}, {"OPTR", "SRAM1345_RST"}},
     {2,
         "SRAM2",
         true,
         true,
         "SRAM_NS",
         0x3'0000,
         0x1'0000,
         {"OPTR", "SRAM2_ECC"},
         {"OPTR", "SRAM2_RST"}},
     {3,
         "SRAM3",
         true,
         false,
         "SRAM_NS",
         0x4'0000,
         0,
         {"OPTR", "SRAM3_ECC"},
         {"OPTR", "SRAM1345_RST"},
         0x4'0000,
         0x1'0000,
         true},
     {4, "SRAM4", false, false, "SRAM_SRD_NS", 0, 0, {}, {"OPTR", "SRAM1345_RST"}},
     {5, "BKPSRAM", true, false, "BKPSRAM_NS", 0, 0, {"OPTR", "BKPRAM_ECC"}, {}},
     }
};
inline constexpr std::array<ramcfg_sram, 5> u59_srams{
    {
     {1, "SRAM1", false, false, "SRAM_NS", 0x0'0000, 0xC'0000, {}, {"OPTR", "SRAM1345_RST"}},
     {2,
         "SRAM2",
         true,
         true,
         "SRAM_NS",
         0xC'0000,
         0x1'0000,
         {"OPTR", "SRAM2_ECC"},
         {"OPTR", "SRAM2_RST"}},
     {3,
         "SRAM3",
         true,
         false,
         "SRAM_NS",
         0xD'0000,
         0xD'0000,
         {"OPTR", "SRAM3_ECC"},
         {"OPTR", "SRAM1345_RST"},
         0x4'0000},
     {4, "SRAM4", false, false, "SRAM_SRD_NS", 0, 0, {}, {"OPTR", "SRAM1345_RST"}},
     {5, "BKPSRAM", true, false, "BKPSRAM_NS", 0, 0, {"OPTR", "BKPRAM_ECC"}, {}},
     }
};
inline constexpr std::array<ramcfg_sram, 4> h5_srams{
    {
     {1, "SRAM1", false, false, "SRAM_NS", 0, 0x4'0000, {}, {"OPTSR2_CUR", "SRAM13_RST"}},
     {2,
         "SRAM2",
         true,
         true,
         "SRAM_NS",
         0x4'0000,
         0x1'0000,
         {"OPTSR2_CUR", "SRAM2_ECC"},
         {"OPTSR2_CUR", "SRAM2_RST"}},
     {3,
         "SRAM3",
         true,
         false,
         "SRAM_NS",
         0x5'0000,
         0,
         {"OPTSR2_CUR", "SRAM3_ECC"},
         {"OPTSR2_CUR", "SRAM13_RST"},
         0x4'0000,
         0x1'0000,
         false,
         ecc_enable_after_erase::cpu_write_hangs},
     {5, "BKPSRAM", true, false, "BKPSRAM_NS", 0, 0, {"OPTSR2_CUR", "BKPRAM_ECC"}, {}},
     }
};

/** @brief STM32U535, U545, U575 and U585 RAMCFG, RM0456 6.6, SRAM1 192 KB, SRAM2 64 KB, SRAM3
 *         512 KB on the U575 and U585 only, SRAM4 and BKPSRAM (Table 45). */
inline constexpr ramcfg_variant u5_ramcfg{
    .srams                  = u5_srams,
    .wait_states            = true,
    .access_rule            = "RM0456 6.6",
    .cpu_write_during_erase = erase_write::hangs};
/** @brief STM32U59x, U5Ax, U5Fx and U5Gx RAMCFG, RM0456 6.6, SRAM1 768 KB, SRAM2 64 KB, SRAM3
 *         832 KB, SRAM4 and BKPSRAM (Table 45). SRAM5 and SRAM6 are not served. */
inline constexpr ramcfg_variant u59_ramcfg{
    .srams                  = u59_srams,
    .wait_states            = true,
    .access_rule            = "RM0456 6.6",
    .cpu_write_during_erase = erase_write::hangs};
/** @brief STM32H5 RAMCFG, RM0481 6.6, SRAM1 256 KB, SRAM2 64 KB, SRAM3 320 KB and BKPSRAM
 *         (Table 42). */
inline constexpr ramcfg_variant h5_ramcfg{
    .srams         = h5_srams,
    .wait_states   = false,
    .access_rule   = "RM0481 6.6",
    .settle_cycles = 100'000};

/**
 * @brief Factory of the RAMCFG model, RM0456 section 6, RM0481 section 6.
 * @param variant What differs between the RAMCFG of the family the row serves.
 */
[[nodiscard]] auto ramcfg_factory(ramcfg_variant variant) -> model_factory;

/** @brief The RAMCFG model rows. */
[[nodiscard]] auto ramcfg_rows() -> std::span<builtin const>;
}
