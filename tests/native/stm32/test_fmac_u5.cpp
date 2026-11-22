#include "fmac_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::u575();
}

constexpr fmac_cases::rig u5{
    .firmware      = "rcc_ll",
    .ll_firmware   = "fmac_ll",
    .desc          = &desc,
    .hclk_hz       = 4'000'000,
    .write_request = 100,
    .read_request  = 99};
}

namespace fmac_cases
{
auto the_rig() -> rig const&
{
  return u5;
}
}
