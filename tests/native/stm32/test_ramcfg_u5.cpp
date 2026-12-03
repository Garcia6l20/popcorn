#include "ramcfg_cases.hpp"
#include "ramcfg_rows.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::u575();
}
}

namespace ramcfg_cases
{
auto the_rig() -> rig_spec const&
{
  static rig_spec const spec{
      .firmware                = "rcc_ll",
      .desc                    = &desc,
      .reset_reg               = "AHB1RSTR",
      .plain                   = {1, 4},
      .ecc                     = {2, 3, 5},
      .ecc_names               = {"SRAM2", "SRAM3", "BKPSRAM"},
      .wait_states             = true,
      .address                 = 0x2003'0400,
      .sram1_start             = 0x2000'0000,
      .sram1_size              = 0x3'0000,
      .sram2_start             = 0x2003'0000,
      .sram3_start             = 0x2004'0000,
      .hclk_hz                 = 4'000'000,
      .option_reg              = "OPTR",
      .sram13_reset            = "SRAM1345_RST",
      .erase_write_raises      = true,
      .storage_start           = 0x200B'0000,
      .sram3_plain             = true,
      .write_hangs_after_erase = false
  };
  return spec;
}
}

TEST_CASE("RM0456 6.6.1: WSC of every MxCR stores three bits")
{
  ramcfg_cases::bench const b;
  for(auto const group : {1u, 2u, 3u, 4u, 5u})
  {
    CAPTURE(group);
    b.write(group, "CR", 5u << 16);
    CHECK(b.read(group, "CR") == (5u << 16));
  }
}

TEST_CASE("RM0456 6.6: the registers of SRAM5 are plain storage the model does not claim")
{
  ramcfg_cases::bench const b;
  b.write(6, "CR", 0x10001);
  CHECK(b.read(6, "CR") == 0x10001);
}

TEST_CASE("RM0456 Table 45: the RAMCFG row of each U5 line carries the SRAM1 size of the line")
{
  namespace stm32 = popcorn::periph::stm32;
  auto const rows = stm32::ramcfg_rows();
  for(auto const part : {"STM32U535CBTx", "STM32U545CETx", "STM32U575ZITxQ", "STM32U585ZITxQ"})
  {
    CAPTURE(part);
    auto const* const row = stm32::select_in(rows, "RAMCFG", "v1_0_Cube", part, "RAMCFG");
    REQUIRE(row != nullptr);
    CHECK(row->variant == "u5_ramcfg");
  }
  for(auto const part : {"STM32U595AIHx", "STM32U5A5AJHx", "STM32U5F7VJTx", "STM32U5G7VJTx"})
  {
    CAPTURE(part);
    auto const* const row = stm32::select_in(rows, "RAMCFG", "v1_0_Cube", part, "RAMCFG");
    REQUIRE(row != nullptr);
    CHECK(row->variant == "u59_ramcfg");
  }
  auto const* const h5 = stm32::select_in(rows, "RAMCFG", "v1_0_Cube", "STM32H573IIKxQ", "RAMCFG");
  REQUIRE(h5 != nullptr);
  CHECK(h5->variant == "h5_ramcfg");
}

TEST_CASE(
    "inferred: a DMA2D register-to-memory fill into a protected SRAM2 page ends in TEIF and leaves "
    "the page, the same fill into the page before it completes")
{
  ramcfg_cases::bench const b;
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"AHB1ENR", "DMA2DEN"}
  });
  auto const base = b.f->target->peripheral("DMA2D").description().base;
  b.put(b.page(5), 0x5555'5555);
  b.write(2, "WPR1", 1u << 5);
  auto const fill = [&](std::uint32_t to) {
    b.put(base + 0x08, 0x3f);
    b.put(base + 0x34, 0);
    b.put(base + 0x38, 0xa5a5'a5a5);
    b.put(base + 0x3c, to);
    b.put(base + 0x40, 0);
    b.put(base + 0x44, (4u << 16) | 1u);
    b.put(base + 0x00, (3u << 16) | 1u);
    b.idle(1'000'000'000);
    return b.word(base + 0x04);
  };
  CHECK((fill(b.page(5)) & 1u) != 0);
  CHECK(b.word(b.page(5)) == 0x5555'5555);
  CHECK((fill(b.page(4)) & 2u) != 0);
  CHECK(b.word(b.page(4)) == 0xa5a5'a5a5);
}

TEST_CASE(
    "inferred: the STM32U59x, U5Ax, U5Fx and U5Gx RAMCFG row stops a CPU write during a software "
    "erase as the measured STM32U575 does")
{
  namespace stm32 = popcorn::periph::stm32;
  CHECK(stm32::u59_ramcfg.cpu_write_during_erase == stm32::erase_write::hangs);
  CHECK(stm32::u5_ramcfg.cpu_write_during_erase == stm32::erase_write::hangs);
  CHECK(stm32::h5_ramcfg.cpu_write_during_erase == stm32::erase_write::survives);
}
