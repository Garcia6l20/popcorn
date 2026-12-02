#include "ecc_code.hpp"

#include <doctest/doctest.h>

#include <bit>
#include <cstdint>
#include <random>
#include <set>

namespace ecc = popcorn::periph::stm32::ecc;

TEST_CASE(
    "measured: the SRAM ECC code gives each single data bit its column and the reference words "
    "their check bytes")
{
  for(std::uint32_t bit = 0; bit < 32; ++bit)
  {
    CAPTURE(bit);
    CHECK(ecc::code(std::uint32_t{1} << bit) == ecc::columns[bit]);
  }
  CHECK(ecc::code(0) == 0);
  CHECK(ecc::code(0xFFFF'FFFF) == 0x0C);
  CHECK(ecc::code(0x1234'5678) == 0x1A);
  CHECK(ecc::code(0x8765'4321) == 0x2F);
  CHECK(ecc::code(0x1234'5678 ^ 0x8765'4321) == 0x35);
}

TEST_CASE("measured: the columns are distinct, of odd weight and use 7 bits, as a Hsiao code's")
{
  std::set<std::uint8_t> seen;
  for(auto const column : ecc::columns)
  {
    CAPTURE(column);
    CHECK(std::popcount(column) % 2 == 1);
    CHECK(column < 0x80);
    CHECK(std::popcount(column) >= 3);
    CHECK(seen.insert(column).second);
  }
}

TEST_CASE("the code is linear over XOR")
{
  std::mt19937 random{2026'12'02};
  for(int pair = 0; pair < 1000; ++pair)
  {
    auto const a = static_cast<std::uint32_t>(random());
    auto const b = static_cast<std::uint32_t>(random());
    CAPTURE(a);
    CAPTURE(b);
    CHECK(ecc::code(a ^ b) == (ecc::code(a) ^ ecc::code(b)));
  }
}
