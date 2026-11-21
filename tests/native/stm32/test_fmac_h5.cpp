#include "fmac_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::h573();
}

constexpr fmac_cases::rig h5{
    .firmware      = "h573_rcc_ll",
    .ll_firmware   = "h573_fmac_ll",
    .desc          = &desc,
    .hclk_hz       = 32'000'000,
    .write_request = 117,
    .read_request  = 116};
}

namespace fmac_cases
{
auto the_rig() -> rig const&
{
  return h5;
}
}
