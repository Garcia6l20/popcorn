#include "cordic_cases.hpp"

namespace
{
auto desc() -> popcorn::part_description const&
{
  return popcorn::testing::h573();
}

constexpr cordic_cases::rig h5{
    .firmware      = "h573_rcc_ll",
    .ll_firmware   = "h573_cordic_ll",
    .desc          = &desc,
    .hclk_hz       = 32'000'000,
    .write_request = 115,
    .read_request  = 114};
}

namespace cordic_cases
{
auto the_rig() -> rig const&
{
  return h5;
}
}
