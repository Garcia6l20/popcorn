#include "fmac_engine.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <vector>

namespace
{
using popcorn::periph::stm32::fmac_mac;
using popcorn::periph::stm32::fmac_mac_result;

constexpr std::array<std::int16_t, 1> one_coefficient{0x7FFF};
constexpr std::array<std::int16_t, 1> one_sample{0x7FFF};
constexpr std::array<std::int16_t, 0> none{};

constexpr auto
    fir(std::vector<std::int16_t> const& b,
        std::vector<std::int16_t> const& x,
        unsigned                         gain = 0,
        bool                             clip = false) -> fmac_mac_result
{
  return fmac_mac(b, x, none, none, gain, clip);
}

static_assert(fmac_mac(one_coefficient, one_sample, none, none, 0, false).value == 0x3FFF00 >> 7);
}

TEST_CASE(
    "measured, board-checks 21 row 11: an impulse of 0x4000 through the coefficient 0x4000 gives "
    "0x2000")
{
  auto const out = fir({0x4000}, {0x4000});
  CHECK(out.value == 0x2000);
  CHECK_FALSE(out.saturated);
}

TEST_CASE(
    "measured, board-checks 21 row 10: the product is truncated to 22 fractional bits before the "
    "add")
{
  CHECK(fir({1}, {0x7FFF}).value == 0);
  CHECK(
      fir({0x7FFF, 0x7FFF}, {0x7FFF, 0x7FFF}).value
      == static_cast<std::int16_t>((2 * 0x3FFF00) >> 7));
  CHECK(fir({-1}, {1}).value == -1);
  CHECK(fir({0x0040, 0x0040}, {0x0080, 0x0080}).value == 0);
}

TEST_CASE(
    "measured, board-checks 22 row 17: the gain R shifts the accumulator before the 7 bit shift")
{
  for(unsigned gain : {0u, 1u, 3u, 5u, 7u})
  {
    CAPTURE(gain);
    auto const accumulator = (0x0800 * 0x0800) >> 8;
    CHECK(fir({0x0800}, {0x0800}, gain).value == ((accumulator << gain) >> 7));
  }
}

TEST_CASE(
    "measured, board-checks 22 row 17: CLIPEN 0 wraps the output and CLIPEN 1 saturates it, "
    "neither sets SAT")
{
  auto const wrapped = fir({0x7FFF}, {0x7FFF}, 7, false);
  CHECK(wrapped.value == static_cast<std::int16_t>(0x3FFF00 & 0xFFFF));
  CHECK_FALSE(wrapped.saturated);
  auto const clipped = fir({0x7FFF}, {0x7FFF}, 7, true);
  CHECK(clipped.value == 0x7FFF);
  CHECK_FALSE(clipped.saturated);
  auto const negative = fir({0x7FFF}, {static_cast<std::int16_t>(0x8000)}, 7, true);
  CHECK(negative.value == static_cast<std::int16_t>(0x8000));
}

TEST_CASE(
    "measured, board-checks 22 row 17: 16 products of 0x7FFF wrap the 26-bit accumulator to 0xFFE0 "
    "and set SAT")
{
  std::vector<std::int16_t> b(16, 0x7FFF);
  std::vector<std::int16_t> x(16, 0x7FFF);
  for(auto const clip : {false, true})
  {
    CAPTURE(clip);
    auto const out = fir(b, x, 0, clip);
    CHECK(static_cast<std::uint16_t>(out.value) == 0xFFE0);
    CHECK(out.saturated);
  }
}

TEST_CASE("inferred: a partial sum that wraps and recovers sets SAT and leaves the right sum")
{
  std::vector<std::int16_t> b(9, 0x7FFF);
  std::vector<std::int16_t> x(9, 0x7FFF);
  b.push_back(static_cast<std::int16_t>(0x8000));
  x.push_back(0x7FFF);
  b.push_back(static_cast<std::int16_t>(0x8000));
  x.push_back(0x7FFF);
  auto const out = fir(b, x);
  CHECK(out.saturated);
  CHECK(out.value == static_cast<std::int16_t>((9 * 0x3FFF00 - 2 * 0x3FFF80) >> 7));
}

TEST_CASE("an IIR adds the feedback products of the stored outputs to the feed-forward sum")
{
  std::vector<std::int16_t> const b{0x4000};
  std::vector<std::int16_t> const x{0x4000};
  std::vector<std::int16_t> const a{0x2000, 0x1000};
  std::vector<std::int16_t> const y{0x4000, 0x2000};
  auto const                      out = fmac_mac(b, x, a, y, 0, false);
  CHECK(out.value == ((0x100000 + 0x80000 + 0x20000) >> 7));
}

TEST_CASE("the coefficient b0 multiplies the newest input and a1 the newest output")
{
  std::vector<std::int16_t> const b{0x4000, 0x0000};
  std::vector<std::int16_t> const x{0x2000, 0x4000};
  CHECK(fir(b, x).value == ((0x4000 * 0x2000) >> 8) >> 7);
  std::vector<std::int16_t> const a{0x4000, 0};
  std::vector<std::int16_t> const y{0x1000, 0x4000};
  CHECK(fmac_mac({}, {}, a, y, 0, false).value == ((0x4000 * 0x1000) >> 8) >> 7);
}
