#include "cordic_board_data.hpp"
#include "cordic_engine.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <string_view>
#include <tuple>
#include <utility>

namespace
{
namespace stm32 = popcorn::periph::stm32;
namespace cd    = popcorn::periph::stm32::cordic_detail;
using popcorn::testing::cordic_board_cases;
using stm32::cordic_compute;
using stm32::cordic_function;
using stm32::cordic_input;

constexpr double q31 = 2147483648.0;

static_assert(cd::circular_rotation_table[0] == (std::int64_t{1} << 22));
static_assert(cd::circular_vectoring_table[0] == (std::int64_t{1} << 20));
static_assert(cd::hyperbolic_table[0] == 4607914);
static_assert(cd::hyperbolic_index(0) == 1);
static_assert(cd::hyperbolic_index(3) == 4);
static_assert(cd::hyperbolic_index(4) == 4);
static_assert(cd::hyperbolic_index(5) == 5);
static_assert(cd::hyperbolic_index(13) == 13);
static_assert(cd::hyperbolic_index(14) == 13);
static_assert(cd::hyperbolic_index(15) == 14);
static_assert(
    std::abs(static_cast<double>(cd::circular_inverse) / 0x1p62 - 0.6072529350088813) < 1e-15);
static_assert(
    std::abs(static_cast<double>(cd::hyperbolic_inverse[60]) / 0x1p62 - 1.207497067763072) < 1e-15);
static_assert(
    std::abs(static_cast<double>(cd::hyperbolic_inverse[4]) / 0x1p62 - 1.2043517133368051) < 1e-15);
static_assert(stm32::cordic_cycles(1) == 4);
static_assert(stm32::cordic_cycles(15) == 18);

constexpr std::array<std::array<int, 15>, 10> silicon_log2{
    {
     {28, 23, 19, 15, 12, 11, 11, 11, 11, 12, 12, 13, 13, 13, 13},
     {28, 23, 19, 15, 12, 11, 11, 11, 11, 12, 12, 13, 13, 13, 13},
     {26, 22, 18, 14, 10, 11, 12, 12, 12, 13, 13, 13, 13, 13, 13},
     {26, 22, 18, 14, 10, 11, 12, 12, 12, 13, 13, 13, 13, 13, 13},
     {26, 22, 18, 14, 10, 9, 10, 10, 10, 10, 10, 10, 10, 10, 10},
     {26, 23, 19, 16, 12, 10, 10, 11, 12, 12, 12, 13, 13, 13, 13},
     {26, 23, 19, 16, 12, 10, 10, 11, 12, 12, 12, 13, 13, 13, 13},
     {27, 23, 19, 15, 12, 11, 10, 10, 10, 10, 10, 10, 10, 10, 10},
     {26, 23, 19, 16, 12, 10, 10, 10, 10, 10, 10, 10, 10, 10, 10},
     {23, 16, 10, 11, 11, 11, 12, 12, 13, 13, 13, 13, 13, 14, 14},
     }
};

constexpr auto signed32(std::uint32_t value) -> std::int32_t
{
  return std::bit_cast<std::int32_t>(value);
}

auto q31_of(std::int32_t value) -> double
{
  return static_cast<double>(value) / q31;
}

auto reference(cordic_input const& in) -> std::pair<double, double>
{
  auto const pi = std::numbers::pi;
  auto const x  = q31_of(in.arg1);
  auto const y  = q31_of(in.arg2);
  auto const k  = std::ldexp(1.0, static_cast<int>(in.scale));
  switch(in.fn)
  {
    case cordic_function::cosine:
      return {y * std::cos(pi * x), y * std::sin(pi * x)};
    case cordic_function::sine:
      return {y * std::sin(pi * x), y * std::cos(pi * x)};
    case cordic_function::phase:
      return {std::atan2(y, x) / pi, std::hypot(x, y)};
    case cordic_function::modulus:
      return {std::hypot(x, y), std::atan2(y, x) / pi};
    case cordic_function::arctangent:
      return {std::atan(x * k) / pi / k, 0.0};
    case cordic_function::cosh:
      return {std::cosh(x * k) / k, std::sinh(x * k) / k};
    case cordic_function::sinh:
      return {std::sinh(x * k) / k, std::cosh(x * k) / k};
    case cordic_function::arctanh:
      return {std::atanh(x * k) / k, 0.0};
    case cordic_function::ln:
      return {std::log(x * k) / (2 * k), 0.0};
    case cordic_function::sqrt:
      return {std::sqrt(x * k) / k, 0.0};
  }
  return {};
}

auto lsb_error(cordic_input const& in, bool second) -> double
{
  auto const out   = cordic_compute(in);
  auto const want  = reference(in);
  auto const got   = second ? out.res2 : out.res1;
  auto const ideal = (second ? want.second : want.first) * q31;
  auto const miss  = std::abs(got - ideal);
  auto const angle = (in.fn == cordic_function::phase and not second)
                  or (in.fn == cordic_function::modulus and second);
  return angle ? std::min(miss, 2.0 * q31 - miss) : miss;
}

auto two_results(cordic_function fn) -> bool
{
  return fn != cordic_function::arctangent
     and fn != cordic_function::arctanh
     and fn != cordic_function::ln
     and fn != cordic_function::sqrt;
}

auto log2_of(double lsb) -> int
{
  return static_cast<int>(std::lround(std::log2(std::max(lsb, 1.0))));
}

auto board_input(popcorn::testing::cordic_board_case const& c, unsigned precision) -> cordic_input
{
  return {
      .fn        = static_cast<cordic_function>(c.function),
      .precision = precision,
      .scale     = c.scale,
      .arg1      = signed32(c.arg1),
      .arg2      = signed32(c.arg2)};
}

struct lcg
{
  std::uint64_t state{0x9E3779B97F4A7C15ULL};

  auto next() -> double
  {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<double>(state >> 11) / 9007199254740992.0;
  }

  auto between(double low, double high) -> double
  {
    return low + (high - low) * next();
  }
};

auto to_q31(double value) -> std::int32_t
{
  return static_cast<std::int32_t>(
      std::clamp(std::llround(value * q31), -2147483648LL, 2147483647LL));
}

constexpr std::array<double, 7> table_209_circular{0.0,     0x1p-3,  0x1p-7, 0x1p-11,
                                                   0x1p-15, 0x1p-18, 0x1p-19};
constexpr std::array<double, 7> table_209_hyperbolic{0.0,     0x1p-2,  0x1p-6, 0x1p-10,
                                                     0x1p-13, 0x1p-17, 0x1p-18};
constexpr std::array<double, 4> table_209_sqrt{0.0, 0x1p-7, 0x1p-14, 0x1p-19};
constexpr double                footnote_rounding = 0x1p-20;
}

TEST_CASE(
    "measured, board-checks 21 row 6: the engine error per function and PRECISION is within one "
    "bit of the silicon on the board's arguments")
{
  std::cout << "function precision: engine log2 error, silicon log2 error\n";
  for(std::size_t function = 0; function < 10; ++function)
  {
    for(unsigned precision = 1; precision <= 15; ++precision)
    {
      double worst = 0.0;
      for(auto const& c : cordic_board_cases)
      {
        if(c.function != function)
        {
          continue;
        }
        auto const in = board_input(c, precision);
        worst         = std::max(worst, lsb_error(in, false));
        if(two_results(in.fn))
        {
          worst = std::max(worst, lsb_error(in, true));
        }
      }
      auto const ours    = log2_of(worst);
      auto const silicon = silicon_log2[function][precision - 1];
      CAPTURE(function);
      CAPTURE(precision);
      CHECK(std::abs(ours - silicon) <= 1);
      std::cout << function << " " << precision << ": " << ours << " " << silicon << "\n";
    }
  }
}

TEST_CASE(
    "goal: the bit-exact words against the raw silicon, printed per function, floors are a ratchet")
{
  constexpr std::array<std::size_t, 10> floors{32, 32, 12, 12, 3, 75, 75, 25, 40, 25};
  std::array<std::size_t, 10>           hits{};
  std::array<std::size_t, 10>           total{};
  for(auto const& c : cordic_board_cases)
  {
    for(unsigned precision = 1; precision <= 15; ++precision)
    {
      auto const in  = board_input(c, precision);
      auto const out = cordic_compute(in);
      hits[c.function] += std::bit_cast<std::uint32_t>(out.res1) == c.result[precision - 1][0];
      ++total[c.function];
      if(two_results(in.fn))
      {
        hits[c.function] += std::bit_cast<std::uint32_t>(out.res2) == c.result[precision - 1][1];
        ++total[c.function];
      }
    }
  }
  std::size_t sum = 0;
  for(std::size_t function = 0; function < 10; ++function)
  {
    std::cout
        << "function "
        << function
        << " bit-exact words: "
        << hits[function]
        << " of "
        << total[function]
        << "\n";
    CAPTURE(function);
    CHECK(hits[function] >= floors[function]);
    sum += total[function];
  }
  CHECK(sum == 960);
}

TEST_CASE("every result keeps its low 8 bits clear, the datapath is 24 bits wide")
{
  for(auto const& c : cordic_board_cases)
  {
    for(unsigned precision = 1; precision <= 15; ++precision)
    {
      auto const out = cordic_compute(board_input(c, precision));
      CHECK((static_cast<std::uint32_t>(out.res1) & 0xFFu) == 0);
      CHECK((static_cast<std::uint32_t>(out.res2) & 0xFFu) == 0);
    }
  }
}

namespace
{
struct bounds
{
  double circular;
  double hyperbolic;
  double root;
};

void sweep(unsigned precision, bounds const& bound, bool with_root)
{
  lcg           rng;
  constexpr int points = 4096;
  auto const    check  = [&](cordic_input in, bool second, double limit, std::string_view name) {
    auto const error = lsb_error(in, second) / q31;
    CAPTURE(name);
    CAPTURE(precision);
    CAPTURE(in.scale);
    CAPTURE(in.arg1);
    CAPTURE(in.arg2);
    CHECK(error <= limit);
  };
  auto const both = [&](cordic_input in, double limit, std::string_view name) {
    check(in, false, limit, name);
    check(in, true, limit, name);
  };
  auto const root = [&](unsigned n, double low, double high, double arg) {
    if(with_root)
    {
      static_cast<void>(low);
      static_cast<void>(high);
      check({cordic_function::sqrt, precision, n, to_q31(arg), 0}, false, bound.root, "sqrt");
    }
  };
  for(int i = 0; i < points; ++i)
  {
    auto const angle = rng.between(-1.0, 0.9999);
    auto const m     = rng.between(0.5, 0.95);
    for(auto fn : {cordic_function::cosine, cordic_function::sine})
    {
      both({fn, precision, 0, to_q31(angle), to_q31(m)}, bound.circular, "cos sin");
    }
    auto const radius = rng.between(0.3, 0.9);
    auto const theta  = rng.between(-3.14, 3.14);
    for(auto fn : {cordic_function::phase, cordic_function::modulus})
    {
      both(
          {fn, precision, 0, to_q31(radius * std::cos(theta)), to_q31(radius * std::sin(theta))},
          bound.circular, "phase modulus");
    }
    check(
        {cordic_function::arctangent, precision, 0, to_q31(rng.between(-0.99, 0.99)), 0}, false,
        bound.circular, "arctan");
    auto const h = rng.between(-1.1, 1.1);
    for(auto fn : {cordic_function::cosh, cordic_function::sinh})
    {
      both({fn, precision, 1, to_q31(h / 2), 0}, bound.hyperbolic, "cosh sinh");
    }
    check(
        {cordic_function::arctanh, precision, 1, to_q31(rng.between(-0.8, 0.8) / 2), 0}, false,
        bound.hyperbolic, "arctanh");
    auto const n_ln = static_cast<unsigned>(rng.between(1.0, 4.999));
    auto const lo   = stm32::cordic_detail::ln_windows[n_ln].low;
    auto const hi   = stm32::cordic_detail::ln_windows[n_ln].high;
    check(
        {cordic_function::ln, precision, n_ln, to_q31(rng.between(lo + 0.001, hi - 0.001)), 0},
        false, bound.hyperbolic, "ln");
    auto const n_root = static_cast<unsigned>(rng.between(0.0, 2.999));
    auto const rlo    = stm32::cordic_detail::sqrt_windows[n_root].low;
    auto const rhi    = stm32::cordic_detail::sqrt_windows[n_root].high;
    root(n_root, rlo, rhi, rng.between(rlo + 0.001, rhi - 0.001));
  }
  for(auto angle : {INT32_MIN, INT32_MAX, 0})
  {
    for(auto m : {INT32_MAX, to_q31(0.5), 0})
    {
      for(auto fn : {cordic_function::cosine, cordic_function::sine})
      {
        both({fn, precision, 0, angle, m}, bound.circular, "cos sin corner");
      }
    }
  }
  for(auto const& [x, y] : {
          std::pair{0.0,  0.9 },
          std::pair{0.0,  -0.9},
          std::pair{0.9,  0.0 },
          std::pair{-0.9, 0.0 },
          std::pair{0.7,  0.7 },
          std::pair{-0.7, -0.7}
  })
  {
    for(auto fn : {cordic_function::phase, cordic_function::modulus})
    {
      both({fn, precision, 0, to_q31(x), to_q31(y)}, bound.circular, "phase modulus corner");
    }
  }
  for(auto h : {-0.55, 0.55})
  {
    for(auto fn : {cordic_function::cosh, cordic_function::sinh})
    {
      both({fn, precision, 1, to_q31(h), 0}, bound.hyperbolic, "cosh sinh corner");
    }
  }
  for(unsigned n = 1; n <= 4; ++n)
  {
    for(auto const edge : {0, 1})
    {
      auto const arg = (edge == 0 ? stm32::cordic_detail::ln_windows[n].low
                                  : stm32::cordic_detail::ln_windows[n].high)
                     + (edge == 0 ? 0.001 : -0.001);
      check(
          {cordic_function::ln, precision, n, to_q31(arg), 0}, false, bound.hyperbolic,
          "ln corner");
    }
  }
  for(unsigned n = 0; n <= 2; ++n)
  {
    for(auto const edge : {0, 1})
    {
      auto const arg = (edge == 0 ? stm32::cordic_detail::sqrt_windows[n].low
                                  : stm32::cordic_detail::sqrt_windows[n].high)
                     + (edge == 0 ? 0.001 : -0.001);
      root(n, 0, 0, arg);
    }
  }
}
}

TEST_CASE("Table 209: a sweep with corners stays under the printed bound plus the rounding term")
{
  for(unsigned precision = 1; precision <= 6; ++precision)
  {
    sweep(
        precision,
        {table_209_circular[precision] + footnote_rounding,
         table_209_hyperbolic[precision] + footnote_rounding,
         precision <= 3 ? table_209_sqrt[precision] + footnote_rounding : 0.0},
        precision <= 3);
  }
}

TEST_CASE("inferred: above PRECISION 6 the sweep stays under the silicon floor plus one bit")
{
  constexpr double floor_plus_one = 0x1p-16;
  for(unsigned precision = 7; precision <= 15; ++precision)
  {
    sweep(precision, {floor_plus_one, floor_plus_one, floor_plus_one}, true);
  }
}

TEST_CASE("Table 209 p = 1: the engine error sits above a tenth of the bound, not a double engine")
{
  for(std::size_t function = 0; function < 10; ++function)
  {
    auto const bound = function == 9                   ? table_209_sqrt[1]
                     : function >= 5 and function <= 8 ? table_209_hyperbolic[1]
                                                       : table_209_circular[1];
    double     worst = 0.0;
    for(auto const& c : cordic_board_cases)
    {
      if(c.function == function)
      {
        auto const in = board_input(c, 1);
        worst         = std::max(worst, lsb_error(in, false));
        if(two_results(in.fn))
        {
          worst = std::max(worst, lsb_error(in, true));
        }
      }
    }
    CAPTURE(function);
    CHECK(worst / q31 > bound / 10);
  }
}

TEST_CASE("phase and modulus saturate at 1 and values close to pi may wrap to minus pi")
{
  auto const big = cordic_compute({cordic_function::modulus, 6, 0, to_q31(0.9), to_q31(0.9)});
  CHECK(big.res1 == INT32_MAX);
  CHECK(big.saturated);
  auto const phase = cordic_compute({cordic_function::phase, 6, 0, to_q31(0.9), to_q31(0.9)});
  CHECK(phase.res2 == INT32_MAX);
  CHECK(std::abs(q31_of(phase.res1) - 0.25) < 1e-4);
  auto const near_pi = cordic_compute({cordic_function::phase, 6, 0, to_q31(-0.5), 0});
  CHECK(std::abs(std::abs(q31_of(near_pi.res1)) - 1.0) < 1e-4);
  std::size_t wrapped = 0;
  for(std::int32_t y = 0; y < (1 << 22); y += 1 << 8)
  {
    auto const out = cordic_compute({cordic_function::phase, 6, 0, to_q31(-0.5), y});
    if(out.res1 < 0)
    {
      ++wrapped;
      CHECK(std::abs(q31_of(out.res1) + 1.0) < 1e-4);
    }
  }
  CHECK(wrapped > 0);
  auto const inside = cordic_compute({cordic_function::phase, 6, 0, to_q31(0.3), to_q31(0.4)});
  CHECK_FALSE(inside.saturated);
}

TEST_CASE(
    "RM0456 Tables 206 and 208: ln and sqrt flag an ARG1 outside the window of their SCALE, "
    "inferred beyond it")
{
  for(unsigned n = 1; n <= 4; ++n)
  {
    auto const low  = stm32::cordic_detail::ln_windows[n].low;
    auto const high = stm32::cordic_detail::ln_windows[n].high;
    CAPTURE(n);
    CHECK_FALSE(cordic_compute({cordic_function::ln, 6, n, to_q31(low + 0.005), 0}).saturated);
    CHECK_FALSE(cordic_compute({cordic_function::ln, 6, n, to_q31(high - 0.005), 0}).saturated);
    CHECK(cordic_compute({cordic_function::ln, 6, n, to_q31(low - 0.005), 0}).saturated);
    CHECK(cordic_compute({cordic_function::ln, 6, n, to_q31(high + 0.005), 0}).saturated);
  }
  for(unsigned n = 0; n <= 2; ++n)
  {
    auto const low  = stm32::cordic_detail::sqrt_windows[n].low;
    auto const high = stm32::cordic_detail::sqrt_windows[n].high;
    CAPTURE(n);
    CHECK_FALSE(cordic_compute({cordic_function::sqrt, 6, n, to_q31(low + 0.005), 0}).saturated);
    CHECK_FALSE(cordic_compute({cordic_function::sqrt, 6, n, to_q31(high - 0.005), 0}).saturated);
    CHECK(cordic_compute({cordic_function::sqrt, 6, n, to_q31(low - 0.005), 0}).saturated);
    CHECK(cordic_compute({cordic_function::sqrt, 6, n, to_q31(high + 0.005), 0}).saturated);
  }
  for(auto const& [function, n, edge, flagged] : {
          std::tuple{cordic_function::ln,   1u, 0.5,    true },
          std::tuple{cordic_function::ln,   2u, 0.75,   true },
          std::tuple{cordic_function::ln,   3u, 0.875,  true },
          std::tuple{cordic_function::ln,   2u, 0.25,   false},
          std::tuple{cordic_function::ln,   3u, 0.375,  false},
          std::tuple{cordic_function::ln,   4u, 0.4375, false},
          std::tuple{cordic_function::sqrt, 0u, 0.75,   true },
          std::tuple{cordic_function::sqrt, 1u, 0.875,  true },
          std::tuple{cordic_function::sqrt, 1u, 0.375,  false},
          std::tuple{cordic_function::sqrt, 2u, 0.4375, false},
  })
  {
    CAPTURE(static_cast<int>(function));
    CAPTURE(n);
    CAPTURE(edge);
    CHECK(cordic_compute({function, 6, n, to_q31(edge), 0}).saturated == flagged);
  }
  CHECK(cordic_compute({cordic_function::ln, 6, 4, to_q31(0.1), 0}).saturated);
  CHECK(cordic_compute({cordic_function::sqrt, 6, 0, to_q31(0.8), 0}).saturated);
  CHECK(cordic_compute({cordic_function::ln, 6, 0, to_q31(0.3), 0}).saturated);
  CHECK(cordic_compute({cordic_function::ln, 6, 5, to_q31(0.5), 0}).saturated);
  CHECK(cordic_compute({cordic_function::sqrt, 6, 3, to_q31(0.5), 0}).saturated);
  CHECK(cordic_compute({cordic_function::cosine, 6, 1, 0, to_q31(0.5)}).saturated);
  CHECK(cordic_compute({cordic_function::cosh, 6, 0, to_q31(0.1), 0}).saturated);
  CHECK(cordic_compute({cordic_function::arctanh, 6, 1, to_q31(0.45), 0}).saturated);
  CHECK(cordic_compute({cordic_function::arctangent, 6, 8, to_q31(0.1), 0}).saturated);
  for(auto const& c : cordic_board_cases)
  {
    CHECK_FALSE(cordic_compute(board_input(c, 6)).saturated);
  }
}

TEST_CASE("cos 0 saturates at 1 minus 2^-31 and sin of half pi is the modulus")
{
  auto const out = cordic_compute({cordic_function::cosine, 6, 0, 0, INT32_MAX});
  CHECK(std::abs(out.res1 - INT32_MAX) < (1 << 12));
  CHECK(std::abs(out.res2) < (1 << 12));
  auto const half = cordic_compute({cordic_function::sine, 6, 0, to_q31(0.5), to_q31(0.8)});
  CHECK(std::abs(q31_of(half.res1) - 0.8) < 1e-4);
}

namespace
{
auto q15_matches_rounded_q31(
    cordic_function fn,
    unsigned        precision,
    unsigned        scale,
    double          low,
    double          high)
{
  lcg rng;
  for(int i = 0; i < 256; ++i)
  {
    auto const   a1 = static_cast<std::int16_t>(to_q31(rng.between(low, high)) >> 16);
    auto const   a2 = static_cast<std::int16_t>(to_q31(rng.between(0.3, 0.9)) >> 16);
    cordic_input narrow{fn, precision, scale, a1, a2};
    cordic_input wide{
        fn, precision, scale, static_cast<std::int32_t>(a1) * 65536,
        static_cast<std::int32_t>(a2) * 65536};
    auto const small   = cordic_compute(narrow, true);
    auto const large   = cordic_compute(wide);
    auto const rounded = [](std::int32_t v) {
      return static_cast<std::int32_t>(
          std::clamp<std::int64_t>((std::int64_t{v} + 0x8000) >> 16, -32768, 32767));
    };
    CHECK(small.res1 == rounded(large.res1));
    CHECK(small.res2 == rounded(large.res2));
  }
}
}

TEST_CASE(
    "measured, board-checks 21 row 7, PRECISION 15: a q1.15 result of five functions is the q1.31 "
    "result rounded to nearest")
{
  for(auto fn :
      {cordic_function::cosine, cordic_function::sine, cordic_function::phase,
       cordic_function::modulus, cordic_function::arctangent})
  {
    q15_matches_rounded_q31(fn, 15, 0, -0.9, 0.9);
  }
}

TEST_CASE("inferred: the q1.15 rounding holds for hyperbolic, ln, sqrt and PRECISION 1, 3, 6, 9")
{
  for(unsigned precision : {1u, 3u, 6u, 9u})
  {
    for(auto fn : {cordic_function::cosine, cordic_function::phase, cordic_function::arctangent})
    {
      q15_matches_rounded_q31(fn, precision, 0, -0.9, 0.9);
    }
    for(auto fn : {cordic_function::cosh, cordic_function::sinh, cordic_function::arctanh})
    {
      q15_matches_rounded_q31(fn, precision, 1, -0.4, 0.4);
    }
    q15_matches_rounded_q31(cordic_function::ln, precision, 2, 0.3, 0.7);
    q15_matches_rounded_q31(cordic_function::sqrt, precision, 0, 0.03, 0.7);
  }
}

TEST_CASE("a q1.15 result at the top of the range saturates instead of wrapping")
{
  auto const out = cordic_compute({cordic_function::modulus, 6, 0, 0x7FFF, 0x7FFF}, true);
  CHECK(out.res1 == 32767);
  CHECK(out.saturated);
}
