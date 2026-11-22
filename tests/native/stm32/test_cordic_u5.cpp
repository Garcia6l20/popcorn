#include "cordic_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::u575();
}

constexpr cordic_cases::rig u5{
    .firmware      = "rcc_ll",
    .ll_firmware   = "cordic_ll",
    .desc          = &desc,
    .hclk_hz       = 4'000'000,
    .write_request = 102,
    .read_request  = 101};
}

namespace cordic_cases
{
auto the_rig() -> rig const&
{
  return u5;
}
}
