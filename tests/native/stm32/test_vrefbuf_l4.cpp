#include "vrefbuf_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::l476rc();
}
}

namespace vrefbuf_cases
{
auto the_rig() -> rig_spec const&
{
  static rig_spec const spec{
      .family       = "l4",
      .firmware     = "l476_l4_rcc_ll",
      .desc         = &desc,
      .clock_reg    = "APB2ENR",
      .clock_field  = "SYSCFGEN",
      .reset_reg    = "APB2RSTR",
      .reset_field  = "SYSCFGRST",
      .vrs_shift    = 2,
      .vrs_codes    = 2,
      .vrs_slots    = 2,
      .start_ps     = 500'000'000,
      .reloads      = false,
      .trim_per_vrs = {},
      .millivolts   = {2048, 2500}
  };
  return spec;
}
}

TEST_CASE("RM0351 21.4.1: VRS is bit 2 and VRR bit 3 of VREFBUF_CSR, inferred TRIM reset 0x23")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", 0x4);
  CHECK(b.read("CSR") == 0x4);
  b.write("CSR", 0x5);
  CHECK(b.read("CSR") == 0x5);
  b.idle_to(b.now_ps() + b.spec.start_ps);
  CHECK(b.read("CSR") == 0xD);
  CHECK(b.trim() == 0x23);
}

TEST_CASE("RM0351 21.3, inferred: a VRS write loads no TRIM and a CCR write stays")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", 0x4);
  CHECK(b.trim() == 0x23);
  b.write("CCR", 0x2A);
  b.write("CSR", 0x0);
  CHECK(b.trim() == 0x2A);
}

TEST_CASE("RM0351 6.4.10: SYSCFGRST resets VREFBUF, the SYSCFG model keeps its own reset")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", 0x1);
  b.write("CCR", 0x2A);
  auto const syscfg = b.f->target->peripheral("SYSCFG").description().base;
  REQUIRE(b.f->target->mem().write(syscfg + 0x08, 4, 0x1234'0000).has_value());
  b.pulse_reset();
  CHECK(b.read("CSR") == 0x2);
  CHECK(b.trim() == 0x23);
  CHECK(b.events().empty());
}
