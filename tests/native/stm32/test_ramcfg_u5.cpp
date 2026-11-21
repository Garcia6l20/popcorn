#include "ramcfg_cases.hpp"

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
      .firmware    = "rcc_ll",
      .desc        = &desc,
      .reset_reg   = "AHB1RSTR",
      .plain       = {1, 4},
      .ecc         = {2, 3, 5},
      .ecc_names   = {"SRAM2", "SRAM3", "BKPSRAM"},
      .wait_states = true,
      .address     = 0x2003'0400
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
