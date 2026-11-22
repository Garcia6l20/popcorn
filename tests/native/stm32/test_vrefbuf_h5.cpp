#include "vrefbuf_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::h573();
}
}

namespace vrefbuf_cases
{
auto the_rig() -> rig_spec const&
{
  static rig_spec const spec{
      .family       = "h5",
      .firmware     = "h573_rcc_ll",
      .desc         = &desc,
      .clock_reg    = "APB3ENR",
      .clock_field  = "VREFEN",
      .reset_reg    = "APB3RSTR",
      .reset_field  = "VREFRST",
      .vrs_shift    = 4,
      .vrs_codes    = 3,
      .vrs_slots    = 8,
      .start_ps     = 500'000'000,
      .reloads      = true,
      .trim_per_vrs = {0x23, 0x22, 0x21},
      .millivolts   = {2500, 2048, 1800}
  };
  return spec;
}
}

TEST_CASE("RM0481 31.5.1, board-checks measured on the H573: CSR 0x11, 0x21, 0x01 reload TRIM")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", 0x01);
  CHECK(b.trim() == 0x23);
  for(auto const& [csr, trim] : {
          std::pair{0x11u, 0x22u},
          {0x21u, 0x21u},
          {0x01u, 0x23u}
  })
  {
    CAPTURE(csr);
    b.write("CSR", csr);
    CHECK((b.read("CSR") & ~vrefbuf_cases::vrr) == csr);
    CHECK(b.trim() == trim);
  }
}

TEST_CASE("RM0481 31.5.1: VRS 3 is reserved on the H5, the old code is kept, inferred")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", 0x21);
  b.write("CSR", 0x31);
  CHECK((b.read("CSR") & ~vrefbuf_cases::vrr) == 0x21);
  CHECK(b.trim() == 0x21);
}
