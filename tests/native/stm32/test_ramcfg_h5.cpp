#include "ramcfg_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::h573();
}
}

namespace ramcfg_cases
{
auto the_rig() -> rig_spec const&
{
  static rig_spec const spec{
      .firmware                = "h573_rcc_ll",
      .desc                    = &desc,
      .reset_reg               = "AHB1RSTR",
      .plain                   = {1},
      .ecc                     = {2, 3, 5},
      .ecc_names               = {"SRAM2", "SRAM3", "BKPSRAM"},
      .wait_states             = false,
      .address                 = 0x2004'0400,
      .sram1_start             = 0x2000'0000,
      .sram1_size              = 0x4'0000,
      .sram2_start             = 0x2004'0000,
      .sram3_start             = 0x2005'0000,
      .hclk_hz                 = 32'000'000,
      .option_reg              = "OPTSR2_CUR",
      .sram13_reset            = "SRAM13_RST",
      .erase_write_raises      = false,
      .storage_start           = 0x2009'0000,
      .sram3_plain             = false,
      .write_hangs_after_erase = true
  };
  return spec;
}
}

TEST_CASE("RM0481 6.6: the H5 MxCR has no WSC field, bits 18:16 read 0")
{
  ramcfg_cases::bench const b;
  b.write(1, "CR", 5u << 16);
  CHECK(b.read(1, "CR") == 0);
}

TEST_CASE("RM0481 6.6: SRAM4 does not exist, M4ERKEYR stays plain storage")
{
  ramcfg_cases::bench const b;
  b.write(4, "ERKEYR", 0xCA);
  CHECK(b.peek(4, "ERKEYR") == 0xCA);
}
