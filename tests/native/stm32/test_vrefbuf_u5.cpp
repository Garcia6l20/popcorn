#include "vrefbuf_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::u575();
}
}

namespace vrefbuf_cases
{
auto the_rig() -> rig_spec const&
{
  static rig_spec const spec{
      .family       = "u5",
      .firmware     = "rcc_ll",
      .desc         = &desc,
      .clock_reg    = "APB3ENR",
      .clock_field  = "VREFEN",
      .reset_reg    = "APB3RSTR",
      .reset_field  = "VREFRST",
      .vrs_shift    = 4,
      .vrs_codes    = 4,
      .vrs_slots    = 8,
      .start_ps     = 240'000'000,
      .reloads      = true,
      .trim_per_vrs = {0x23, 0x25, 0x24, 0x24},
      .millivolts   = {1500, 1800, 2048, 2500}
  };
  return spec;
}
}

TEST_CASE(
    "RM0456 36.5.1, board-checks measured on the U575: CSR 0x01 then VRS 1, 2, 3 reloads TRIM")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", 0x01);
  CHECK(b.trim() == 0x23);
  for(auto const& [csr, trim] : {
          std::pair{0x11u, 0x25u},
          {0x21u, 0x24u},
          {0x31u, 0x24u}
  })
  {
    CAPTURE(csr);
    b.write("CSR", csr);
    CHECK((b.read("CSR") & ~vrefbuf_cases::vrr) == csr);
    CHECK(b.trim() == trim);
  }
}

TEST_CASE(
    "RM0456 36.5.1: VRS codes 4 to 7 of bits 6:4 keep the old code, inferred, bit 2 is reserved")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", 0x4);
  CHECK(b.read("CSR") == 0x0);
  b.write("CSR", 0x40);
  CHECK(b.read("CSR") == 0x0);
}
