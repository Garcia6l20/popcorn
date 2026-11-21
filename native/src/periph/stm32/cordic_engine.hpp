#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace popcorn::periph::stm32
{
/** @brief CORDIC function, valued as the `CORDIC_CSR.FUNC` codes of RM0456 25.4.1. */
enum class cordic_function : std::uint8_t
{
  cosine,
  sine,
  phase,
  modulus,
  arctangent,
  cosh,
  sinh,
  arctanh,
  ln,
  sqrt,
};

/** @brief Operands of one calculation, q1.31 or q1.15 sign-extended in the low half. */
struct cordic_input
{
  /** @brief Function. */
  cordic_function fn{};
  /** @brief `CORDIC_CSR.PRECISION`, 1 to 15, four iterations per unit. */
  unsigned precision{};
  /** @brief `CORDIC_CSR.SCALE`. */
  unsigned scale{};
  /** @brief `CORDIC_WDATA` first argument. */
  std::int32_t arg1{};
  /** @brief `CORDIC_WDATA` second argument, used by cosine, sine, phase and modulus. */
  std::int32_t arg2{};
};

/** @brief Result of one calculation, in the format of the arguments. */
struct cordic_result
{
  /** @brief First result. */
  std::int32_t res1{};
  /** @brief Second result, 0 for a function with one result. */
  std::int32_t res2{};
  /**
   * @brief An input or a scale outside the range RM0456 25.3.2 gives, or a result that does not
   *        fit and was clamped.
   */
  bool saturated{};
};

/**
 * @brief Pure arithmetic of the CORDIC, RM0456 chapter 25 and RM0481 chapter 20.
 *
 *        The engine is a 24-bit datapath, q1.23, with 4 iterations per PRECISION unit, as the
 *        silicon results of the STM32U575 and STM32H573 show: every result has its low 8 bits
 *        clear and the error stops falling near 2^-19 to 2^-20 from PRECISION 5 or 6. The
 *        circular functions rotate or vector with a fixed gain compensation, the hyperbolic
 *        functions repeat the iterations 4, 13 and 40 and compensate the gain of the iterations
 *        run, ln, arctanh and sqrt vector hyperbolically. The residual of a hyperbolic vectoring
 *        enters the sqrt result squared, which gives the 2 bits per iteration Table 209 shows.
 *        Above PRECISION 6 the result is bounded by the datapath and the table carries no row.
 *        Reaching the silicon bit for bit is not claimed, only its error per function and
 *        PRECISION.
 */
namespace cordic_detail
{
using u128 = unsigned __int128;
using i128 = __int128;

inline constexpr unsigned wide     = 23;
inline constexpr unsigned angle_r  = 24;
inline constexpr unsigned angle_v  = 22;
inline constexpr unsigned lift     = 31 - wide;
inline constexpr unsigned frac     = 62;
inline constexpr unsigned max_iter = 60;

constexpr auto isqrt(u128 value) -> std::uint64_t
{
  u128 result = 0;
  u128 bit    = u128{1} << 126;
  while(bit > value)
  {
    bit >>= 2;
  }
  while(bit != 0)
  {
    if(value >= result + bit)
    {
      value -= result + bit;
      result = (result >> 1) + bit;
    }
    else
    {
      result >>= 1;
    }
    bit >>= 2;
  }
  return static_cast<std::uint64_t>(result);
}

inline constexpr std::uint64_t pi_62 = 14488038916154245684ULL;

constexpr auto series(unsigned i, bool hyperbolic) -> std::uint64_t
{
  auto const x   = std::uint64_t{1} << (frac - i);
  auto const x2  = static_cast<std::uint64_t>((u128{x} * x) >> frac);
  u128       sum = 0;
  u128       pow = x;
  for(unsigned k = 0; pow != 0; ++k)
  {
    auto const term = pow / (2 * k + 1);
    if(hyperbolic or k % 2 == 0)
    {
      sum += term;
    }
    else
    {
      sum -= term;
    }
    pow = (pow * x2) >> frac;
  }
  return static_cast<std::uint64_t>(sum);
}

constexpr auto atan_units(unsigned i, unsigned bits) -> std::int64_t
{
  auto const radians = i == 0 ? pi_62 / 4 : series(i, false);
  auto const numer   = (u128{radians} << bits) * 2 + pi_62;
  return static_cast<std::int64_t>(numer / (u128{pi_62} * 2));
}

constexpr auto atanh_units(unsigned i) -> std::int64_t
{
  auto const radians = series(i, true);
  return static_cast<std::int64_t>(
      (radians + (std::uint64_t{1} << (frac - wide - 1))) >> (frac - wide));
}

constexpr auto hyperbolic_index(std::size_t step) -> unsigned
{
  unsigned    index = 1;
  std::size_t at    = 0;
  while(true)
  {
    if(at == step)
    {
      return index;
    }
    ++at;
    if(index == 4 or index == 13 or index == 40)
    {
      if(at == step)
      {
        return index;
      }
      ++at;
    }
    ++index;
  }
}

template <std::size_t N, typename F> constexpr auto make_table(F&& f)
{
  std::array<std::int64_t, N> out{};
  for(std::size_t i = 0; i < N; ++i)
  {
    out[i] = f(i);
  }
  return out;
}

inline constexpr auto circular_rotation_table = make_table<max_iter>(
    [](std::size_t i) { return atan_units(static_cast<unsigned>(i), angle_r); });
inline constexpr auto circular_vectoring_table = make_table<max_iter>(
    [](std::size_t i) { return atan_units(static_cast<unsigned>(i), angle_v); });
inline constexpr auto hyperbolic_table =
    make_table<max_iter>([](std::size_t i) { return atanh_units(hyperbolic_index(i)); });

constexpr auto inverse_gain(u128 gain_squared) -> std::uint64_t
{
  auto const inverse = (u128{1} << (2 * frac)) / gain_squared;
  return isqrt(inverse << frac);
}

constexpr auto circular_inverse_gain() -> std::uint64_t
{
  u128 k2 = u128{1} << frac;
  for(unsigned i = 0; i < 32; ++i)
  {
    k2 += (k2 >> (2 * i));
  }
  return inverse_gain(k2);
}

inline constexpr std::uint64_t circular_inverse = circular_inverse_gain();

inline constexpr auto hyperbolic_inverse = [] {
  std::array<std::uint64_t, max_iter + 1> out{};
  u128                                    k2 = u128{1} << frac;
  out[0]                                     = std::uint64_t{1} << frac;
  for(std::size_t n = 1; n <= max_iter; ++n)
  {
    auto const i = hyperbolic_index(n - 1);
    k2 -= (k2 >> (2 * i));
    out[n] = inverse_gain(k2);
  }
  return out;
}();

constexpr auto clamp32(std::int64_t value) -> std::int32_t
{
  return static_cast<std::int32_t>(std::clamp<std::int64_t>(value, INT32_MIN, INT32_MAX));
}

constexpr auto wrap32(std::int64_t value) -> std::int32_t
{
  return static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::uint64_t>(value)));
}

constexpr auto rotate(std::int32_t angle, std::int32_t modulus, unsigned steps)
    -> std::pair<std::int64_t, std::int64_t>
{
  auto x =
      static_cast<std::int64_t>((i128{modulus} * circular_inverse) / (i128{1} << (frac + lift)));
  std::int64_t           y    = 0;
  auto                   z    = static_cast<std::int64_t>(angle >> (31 - angle_r));
  constexpr std::int64_t half = std::int64_t{1} << (angle_r - 1);
  constexpr std::int64_t turn = std::int64_t{1} << angle_r;
  if(z > half)
  {
    z -= turn;
    x = -x;
    y = -y;
  }
  else if(z < -half)
  {
    z += turn;
    x = -x;
    y = -y;
  }
  for(unsigned i = 0; i < steps; ++i)
  {
    auto const a = circular_rotation_table[i];
    if(z >= 0)
    {
      auto const nx = x - (y >> i);
      y             = y + (x >> i);
      x             = nx;
      z -= a;
    }
    else
    {
      auto const nx = x + (y >> i);
      y             = y - (x >> i);
      x             = nx;
      z += a;
    }
  }
  return {x, y};
}

constexpr auto vector(std::int64_t x, std::int64_t y, unsigned steps)
    -> std::pair<std::int64_t, std::int64_t>
{
  std::int64_t z = 0;
  if(x < 0)
  {
    x = -x;
    y = -y;
    z = y <= 0 ? std::int64_t{1} << angle_v : -(std::int64_t{1} << angle_v);
  }
  for(unsigned i = 0; i < steps; ++i)
  {
    auto const a = circular_vectoring_table[i];
    if(y >= 0)
    {
      auto const nx = x + (y >> i);
      y             = y - (x >> i);
      x             = nx;
      z += a;
    }
    else
    {
      auto const nx = x - (y >> i);
      y             = y + (x >> i);
      x             = nx;
      z -= a;
    }
  }
  return {x, z << (wide - angle_v)};
}

constexpr auto hyperbolic_rotation(std::int64_t z, unsigned steps, unsigned scale)
    -> std::pair<std::int64_t, std::int64_t>
{
  auto         x = static_cast<std::int64_t>(hyperbolic_inverse[steps] >> (frac - wide + scale));
  std::int64_t y = 0;
  for(unsigned s = 0; s < steps; ++s)
  {
    auto const i = hyperbolic_index(s);
    auto const a = hyperbolic_table[s];
    if(z >= 0)
    {
      auto const nx = x + (y >> i);
      y             = y + (x >> i);
      x             = nx;
      z -= a;
    }
    else
    {
      auto const nx = x - (y >> i);
      y             = y - (x >> i);
      x             = nx;
      z += a;
    }
  }
  return {x, y};
}

constexpr auto hyperbolic_vectoring(std::int64_t x, std::int64_t y, unsigned steps)
    -> std::pair<std::int64_t, std::int64_t>
{
  std::int64_t z = 0;
  for(unsigned s = 0; s < steps; ++s)
  {
    auto const i = hyperbolic_index(s);
    auto const a = hyperbolic_table[s];
    if(y >= 0)
    {
      auto const nx = x - (y >> i);
      y             = y - (x >> i);
      x             = nx;
      z += a;
    }
    else
    {
      auto const nx = x + (y >> i);
      y             = y + (x >> i);
      x             = nx;
      z -= a;
    }
  }
  return {x, z};
}

constexpr auto in_range(std::int64_t value, double low, double high) -> bool
{
  auto const real = static_cast<double>(value) / 2147483648.0;
  return real >= low and real <= high;
}

/** @brief ARG1 window of a SCALE, RM0456 Tables 206 and 208: the lower edge is in, the upper edge
 *         is in only when the table prints it with a closed bracket. */
struct window
{
  double low;
  double high;
  bool   closed;
};

constexpr auto in_window(std::int64_t value, window const& at) -> bool
{
  auto const real = static_cast<double>(value) / 2147483648.0;
  return real >= at.low and (at.closed ? real <= at.high : real < at.high);
}

inline constexpr std::array<window, 5> ln_windows{
    {{0.0, 0.0, false},
     {0.0535, 0.5, false},
     {0.25, 0.75, false},
     {0.375, 0.875, false},
     {0.4375, 0.584, false}}
};
inline constexpr std::array<window, 3> sqrt_windows{
    {{0.027, 0.75, false}, {0.375, 0.875, false}, {0.4375, 0.585, true}}
};

constexpr auto compute_q31(cordic_input const& in) -> cordic_result
{
  auto const    steps = 4 * std::clamp(in.precision, 1u, 15u);
  auto const    scale = in.scale;
  cordic_result out{};
  auto const    lifted1 = static_cast<std::int64_t>(in.arg1 >> lift);
  auto const    lifted2 = static_cast<std::int64_t>(in.arg2 >> lift);
  auto const    shift   = [](std::int64_t value) { return value * (std::int64_t{1} << lift); };
  switch(in.fn)
  {
    case cordic_function::cosine:
    case cordic_function::sine:
    {
      auto const [x, y] = rotate(in.arg1, in.arg2, steps);
      auto const first  = in.fn == cordic_function::cosine ? x : y;
      auto const second = in.fn == cordic_function::cosine ? y : x;
      out.res1          = clamp32(shift(first));
      out.res2          = clamp32(shift(second));
      out.saturated =
          scale != 0 or in.arg2 < 0 or shift(first) != out.res1 or shift(second) != out.res2;
      break;
    }
    case cordic_function::phase:
    case cordic_function::modulus:
    {
      auto const [x, z] = vector(lifted1, lifted2, steps);
      auto const full =
          static_cast<std::int64_t>((i128{x} * circular_inverse) >> frac) * (1 << lift);
      auto const angle = wrap32(shift(z));
      auto const mod   = clamp32(full);
      out.res1         = in.fn == cordic_function::phase ? angle : mod;
      out.res2         = in.fn == cordic_function::phase ? mod : angle;
      out.saturated    = scale != 0 or full > INT32_MAX;
      break;
    }
    case cordic_function::arctangent:
    {
      auto const unit   = std::int64_t{1} << (wide - std::min(scale, 7u));
      auto const [x, z] = vector(unit, lifted1, steps);
      out.res1          = clamp32(shift(z >> std::min(scale, 7u)));
      out.saturated     = scale > 7;
      break;
    }
    case cordic_function::cosh:
    case cordic_function::sinh:
    {
      auto const sc     = std::min(scale, 7u);
      auto const [x, y] = hyperbolic_rotation(lifted1 << sc, steps, sc);
      auto const first  = in.fn == cordic_function::cosh ? x : y;
      auto const second = in.fn == cordic_function::cosh ? y : x;
      out.res1          = clamp32(shift(first));
      out.res2          = clamp32(shift(second));
      out.saturated =
          scale != 1 or not in_range(static_cast<std::int64_t>(in.arg1) << sc, -1.118, 1.118);
      break;
    }
    case cordic_function::arctanh:
    {
      auto const sc     = std::min(scale, 7u);
      auto const unit   = std::int64_t{1} << (wide - sc);
      auto const [x, z] = hyperbolic_vectoring(unit, lifted1, steps);
      out.res1          = clamp32(shift(z >> sc));
      out.saturated =
          scale != 1 or not in_range(static_cast<std::int64_t>(in.arg1) << sc, -0.806, 0.806);
      break;
    }
    case cordic_function::ln:
    {
      auto const sc     = std::min(scale, 7u);
      auto const unit   = std::int64_t{1} << (wide - sc);
      auto const [x, z] = hyperbolic_vectoring(lifted1 + unit, lifted1 - unit, steps);
      out.res1          = clamp32(shift(z >> sc));
      out.saturated     = scale < 1 or scale > 4 or not in_window(in.arg1, ln_windows[scale]);
      break;
    }
    case cordic_function::sqrt:
    {
      auto const sc     = std::min(scale, 7u);
      auto const unit   = (std::int64_t{1} << (wide - 2)) >> sc;
      auto const [x, z] = hyperbolic_vectoring(lifted1 + unit, lifted1 - unit, steps);
      auto const root   = static_cast<std::int64_t>((i128{x} * hyperbolic_inverse[steps]) >> frac);
      out.res1          = clamp32(shift(root));
      out.saturated     = scale > 2 or not in_window(in.arg1, sqrt_windows[scale]);
      break;
    }
  }
  return out;
}

constexpr auto round_q15(std::int32_t q31) -> std::int32_t
{
  return static_cast<std::int32_t>(
      std::clamp<std::int64_t>((std::int64_t{q31} + 0x8000) >> 16, INT16_MIN, INT16_MAX));
}
}

/**
 * @brief Computes one CORDIC operation.
 * @param in Function, PRECISION, SCALE and the operands.
 * @param q15 Operands and results are q1.15 held in the low 16 bits, sign-extended. The engine
 *            runs on the operands shifted to q1.31 and rounds each result to nearest. The rounding
 *            is measured at PRECISION 15 for five functions, board-checks 21 row 7, and inferred
 *            for the others and for the other PRECISION values.
 * @return The results, with `saturated` set for an input or scale the reference manual gives no
 *         result for: the ARG1 window of the SCALE in RM0456 Tables 206 and 208 for ln and sqrt,
 *         the ranges of Tables 205 and 207 for the others. The engine still computes with the
 *         fixed convention of its datapath, inferred.
 */
[[nodiscard]] constexpr auto cordic_compute(cordic_input in, bool q15 = false) -> cordic_result
{
  if(q15)
  {
    in.arg1 = static_cast<std::int32_t>(static_cast<std::uint32_t>(in.arg1) << 16);
    in.arg2 = static_cast<std::int32_t>(static_cast<std::uint32_t>(in.arg2) << 16);
  }
  auto out = cordic_detail::compute_q31(in);
  if(q15)
  {
    out.res1 = cordic_detail::round_q15(out.res1);
    out.res2 = cordic_detail::round_q15(out.res2);
  }
  return out;
}

/**
 * @brief Rounds a q1.31 result to q1.15, to nearest, saturating at the top of the range.
 * @param q31 Result in q1.31.
 * @return The q1.15 value, sign-extended.
 */
[[nodiscard]] constexpr auto cordic_to_q15(std::int32_t q31) -> std::int32_t
{
  return cordic_detail::round_q15(q31);
}

/**
 * @brief Cycles from the last `CORDIC_WDATA` write to a ready `CORDIC_RDATA`, PRECISION + 3,
 *        measured for every function on an STM32U575 and an STM32H573.
 * @param precision `CORDIC_CSR.PRECISION`.
 */
[[nodiscard]] constexpr auto cordic_cycles(unsigned precision) -> unsigned
{
  return precision + 3;
}
}
