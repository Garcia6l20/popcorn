#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>

namespace popcorn::periph::stm32::dma2d
{
/** @brief Input pixel format, valued as `DMA2D_xxPFCCR.CM[3:0]` (RM0456 Table 158). */
enum class in_format : std::uint8_t
{
  argb8888,
  rgb888,
  rgb565,
  argb1555,
  argb4444,
  l8,
  al44,
  al88,
  l4,
  a8,
  a4,
};

/** @brief Output pixel format, valued as `DMA2D_OPFCCR.CM[2:0]` (RM0456 Table 163). */
enum class out_format : std::uint8_t
{
  argb8888,
  rgb888,
  rgb565,
  argb1555,
  argb4444,
};

/** @brief Alpha mode, valued as `DMA2D_xxPFCCR.AM[1:0]` (RM0456 Table 160). */
enum class alpha_mode : std::uint8_t
{
  keep,
  replace,
  multiply,
};

/**
 * @brief Rules the reference manual does not state, one named constant each.
 *
 * The defaults are inferred. Each member is a compile-time choice of the line kernels.
 */
struct rounding
{
  /** @brief `AM` = multiply product `alpha * ALPHA / 255` floors, otherwise rounds to nearest. */
  bool am_product_floor{true};
  /** @brief Narrowing of an 8-bit channel drops the low bits, otherwise rounds to nearest. */
  bool narrow_truncates{true};
  /**
   * @brief Pixel the blender produces when the output alpha is zero, measured on an STM32U575 for
   *        a foreground of alpha 0 over a background of alpha 0 and for mode 4 with `AI`.
   */
  std::uint32_t zero_alpha_out{0x00FFFFFF};
};

/** @brief A CLUT that holds 256 zero entries, the default of a layer with a direct format. */
inline constexpr std::array<std::uint32_t, 256> empty_clut{};

/**
 * @brief One input layer, the content of `DMA2D_FGPFCCR` or `DMA2D_BGPFCCR`, the matching
 * `DMA2D_FGCOLR` or `DMA2D_BGCOLR` and the CLUT of that layer.
 */
struct layer
{
  /** @brief `CM`. */
  in_format fmt{in_format::argb8888};
  /** @brief `AM`. */
  alpha_mode am{alpha_mode::keep};
  /** @brief `ALPHA`. */
  std::uint8_t alpha{};
  /** @brief `RBS`, swaps R and B of the pixel, the CLUT entry and `color`. */
  bool rbs{};
  /** @brief `AI`, inverts the pixel alpha and `alpha`. */
  bool ai{};
  /** @brief `xxCOLR`, `0x00RRGGBB`, the color of an A4 or A8 pixel. */
  std::uint32_t color{};
  /** @brief `CCM`, the CLUT entries hold 24-bit RGB888 in the low bits. */
  bool clut_rgb888{};
  /** @brief CLUT words, `0xAARRGGBB` or `0x00RRGGBB`. */
  std::span<std::uint32_t const, 256> clut{empty_clut};
};

/** @brief Output stage, the content of `DMA2D_OPFCCR`. */
struct sink
{
  /** @brief `CM`. */
  out_format fmt{out_format::argb8888};
  /** @brief `RBS`. */
  bool rbs{};
  /** @brief `AI`. */
  bool ai{};
  /** @brief `SB`, bytes swapped two by two in the written line (RM0456 Table 166). */
  bool swap_bytes{};
};

/**
 * @brief Pixel count a stopped line is rounded down to, so every written span pairs whole for `SB`.
 *
 * `SB` pairs bytes from the start of the line. An RGB888 pixel is 3 bytes, so a span of an odd
 * pixel count ends inside a pair. A stop at an abort or suspend point writes a multiple of this
 * count of pixels. Inferred, RM0456 does not describe `SB` at a stop.
 */
constexpr auto stop_granule(sink const& s) -> unsigned
{
  return (s.fmt == out_format::rgb888 && s.swap_bytes) ? 2u : 1u;
}

/**
 * @brief Bits one pixel of @p f takes in memory.
 * @throws std::invalid_argument for a value outside 0 to 10, the reserved `CM` codes.
 */
constexpr auto bits_per_pixel(in_format f) -> unsigned
{
  switch(f)
  {
    case in_format::argb8888:
      return 32;
    case in_format::rgb888:
      return 24;
    case in_format::rgb565:
    case in_format::argb1555:
    case in_format::argb4444:
    case in_format::al88:
      return 16;
    case in_format::l8:
    case in_format::al44:
    case in_format::a8:
      return 8;
    case in_format::l4:
    case in_format::a4:
      return 4;
  }
  throw std::invalid_argument{"dma2d: input format outside 0 to 10"};
}

/**
 * @brief Bits one pixel of @p f takes in memory.
 * @throws std::invalid_argument for a value outside 0 to 4, the reserved `CM` codes.
 */
constexpr auto bits_per_pixel(out_format f) -> unsigned
{
  switch(f)
  {
    case out_format::argb8888:
      return 32;
    case out_format::rgb888:
      return 24;
    case out_format::rgb565:
    case out_format::argb1555:
    case out_format::argb4444:
      return 16;
  }
  throw std::invalid_argument{"dma2d: output format outside 0 to 4"};
}

/**
 * @brief Bytes @p pixels pixels of @p f take, rounded up to a whole byte.
 * @throws std::invalid_argument for a value of @p f outside 0 to 10.
 */
constexpr auto line_bytes(in_format f, unsigned pixels) -> std::size_t
{
  return (static_cast<std::size_t>(pixels) * bits_per_pixel(f) + 7) / 8;
}

namespace detail
{
constexpr auto expand1(std::uint32_t v) -> std::uint32_t
{
  return v != 0 ? 0xFFu : 0u;
}

constexpr auto expand4(std::uint32_t v) -> std::uint32_t
{
  return (v << 4) | v;
}

constexpr auto expand5(std::uint32_t v) -> std::uint32_t
{
  return (v << 3) | (v >> 2);
}

constexpr auto expand6(std::uint32_t v) -> std::uint32_t
{
  return (v << 2) | (v >> 4);
}

constexpr auto pack(std::uint32_t a, std::uint32_t r, std::uint32_t g, std::uint32_t b)
    -> std::uint32_t
{
  return (a << 24) | (r << 16) | (g << 8) | b;
}

constexpr auto swap_rb(std::uint32_t px) -> std::uint32_t
{
  return (px & 0xFF00FF00u) | ((px >> 16) & 0xFFu) | ((px & 0xFFu) << 16);
}

template <rounding R> constexpr auto narrow(std::uint32_t v, unsigned bits) -> std::uint32_t
{
  if constexpr(R.narrow_truncates)
  {
    return v >> (8 - bits);
  }
  else
  {
    auto const top = (1u << bits) - 1;
    return (v * top + 127) / 255;
  }
}

template <rounding R>
constexpr auto alpha_product(std::uint32_t a, std::uint32_t k) -> std::uint32_t
{
  if constexpr(R.am_product_floor)
  {
    return a * k / 255;
  }
  else
  {
    return (a * k + 127) / 255;
  }
}

constexpr auto clut_entry(layer const& l, unsigned index) -> std::uint32_t
{
  auto const e = l.clut[index];
  return l.clut_rgb888 ? (0xFF000000u | (e & 0xFFFFFFu)) : e;
}

constexpr auto nibble(std::span<std::byte const> src, unsigned parity, std::size_t i)
    -> std::uint32_t
{
  auto const n = parity + i;
  auto const b = std::to_integer<std::uint32_t>(src[n / 2]);
  return (n % 2 == 0) ? (b & 0xFu) : (b >> 4);
}

constexpr auto half(std::span<std::byte const> src, std::size_t i) -> std::uint32_t
{
  return std::to_integer<std::uint32_t>(src[2 * i])
       | (std::to_integer<std::uint32_t>(src[2 * i + 1]) << 8);
}

constexpr auto fetch(layer const& l, std::span<std::byte const> src, unsigned parity, std::size_t i)
    -> std::uint32_t
{
  auto const byte  = [&](std::size_t at) { return std::to_integer<std::uint32_t>(src[at]); };
  auto const fixed = [&](std::uint32_t a) { return (a << 24) | (l.color & 0xFFFFFFu); };
  switch(l.fmt)
  {
    case in_format::argb8888:
      return pack(byte(4 * i + 3), byte(4 * i + 2), byte(4 * i + 1), byte(4 * i));
    case in_format::rgb888:
      return pack(0xFF, byte(3 * i + 2), byte(3 * i + 1), byte(3 * i));
    case in_format::rgb565:
    {
      auto const h = half(src, i);
      return pack(0xFF, expand5(h >> 11), expand6((h >> 5) & 0x3Fu), expand5(h & 0x1Fu));
    }
    case in_format::argb1555:
    {
      auto const h = half(src, i);
      return pack(
          expand1(h >> 15), expand5((h >> 10) & 0x1Fu), expand5((h >> 5) & 0x1Fu),
          expand5(h & 0x1Fu));
    }
    case in_format::argb4444:
    {
      auto const h = half(src, i);
      return pack(
          expand4(h >> 12), expand4((h >> 8) & 0xFu), expand4((h >> 4) & 0xFu), expand4(h & 0xFu));
    }
    case in_format::l8:
      return clut_entry(l, byte(i));
    case in_format::al44:
    {
      auto const b = byte(i);
      return (expand4(b >> 4) << 24) | (clut_entry(l, b & 0xFu) & 0xFFFFFFu);
    }
    case in_format::al88:
      return (byte(2 * i + 1) << 24) | (clut_entry(l, byte(2 * i)) & 0xFFFFFFu);
    case in_format::l4:
      return clut_entry(l, nibble(src, parity, i));
    case in_format::a8:
      return fixed(byte(i));
    case in_format::a4:
      return fixed(expand4(nibble(src, parity, i)));
  }
  return 0;
}

template <rounding R> constexpr auto apply_alpha(layer const& l, std::uint32_t px) -> std::uint32_t
{
  auto a = px >> 24;
  auto k = static_cast<std::uint32_t>(l.alpha);
  if(l.ai)
  {
    a = 255 - a;
    k = 255 - k;
  }
  switch(l.am)
  {
    case alpha_mode::keep:
      break;
    case alpha_mode::replace:
      a = k;
      break;
    case alpha_mode::multiply:
      a = alpha_product<R>(a, k);
      break;
  }
  return (a << 24) | (px & 0xFFFFFFu);
}

constexpr auto blend_channel(
    std::uint32_t cfg,
    std::uint32_t afg,
    std::uint32_t cbg,
    std::uint32_t abg,
    std::uint32_t amult,
    std::uint32_t aout) -> std::uint32_t
{
  return (cfg * afg + cbg * abg - cbg * amult) / aout;
}

constexpr auto word_bytes(out_format f) -> std::size_t
{
  return bits_per_pixel(f) / 8;
}

inline void check_size(std::size_t have, std::size_t need, char const* what)
{
  if(have < need)
  {
    throw std::length_error{what};
  }
}

inline void check_swap_span(bool swap_bytes, std::size_t byte_count)
{
  if(swap_bytes && byte_count % 2 != 0)
  {
    throw std::invalid_argument{"dma2d: SB over an odd byte count, round the stop to stop_granule"};
  }
}

inline void put16(std::span<std::byte> dst, std::size_t i, std::uint32_t v)
{
  dst[2 * i]     = static_cast<std::byte>(v & 0xFFu);
  dst[2 * i + 1] = static_cast<std::byte>((v >> 8) & 0xFFu);
}
}

/**
 * @brief Converts pixels of @p l to `0xAARRGGBB`, the order of the PFC of RM0456 19.3.5.
 *
 * `argb.size()` pixels are produced. @p src starts at the byte that holds the first pixel, for the
 * 4-bit formats @p first_pixel selects the nibble through its parity. The steps are: look up or
 * expand, `RBS`, then `AI` on the pixel alpha and `ALPHA`, then `AM`.
 *
 * Inferred: the order of those steps and `AI` also inverting the opaque alpha of a 24-bit CLUT
 * entry. Measured on an STM32U575: `AI` inverting the opaque alpha of a format without an alpha
 * channel, the alpha of an AL44 or AL88 pixel coming from the pixel with RGB from the CLUT, the
 * AL44 CLUT index being the `L` nibble, and the 4-bit alpha of A4 and AL44 widening by
 * replication.
 * @throws std::length_error when @p src is shorter than the pixels need, @p argb is untouched.
 * @throws std::invalid_argument for a value of `l.fmt` outside 0 to 10, @p argb is untouched.
 */
template <rounding R = rounding{}>
void decode_line(
    layer const&               l,
    std::span<std::byte const> src,
    unsigned                   first_pixel,
    std::span<std::uint32_t>   argb)
{
  auto const parity = first_pixel % 2;
  auto const n      = argb.size();
  auto const need =
      bits_per_pixel(l.fmt) == 4 ? (parity + n + 1) / 2 : (n * bits_per_pixel(l.fmt) + 7) / 8;
  detail::check_size(src.size(), need, "dma2d decode_line: source line too short");
  for(std::size_t i = 0; i < n; ++i)
  {
    auto px = detail::fetch(l, src, parity, i);
    if(l.rbs)
    {
      px = detail::swap_rb(px);
    }
    argb[i] = detail::apply_alpha<R>(l, px);
  }
}

/**
 * @brief Blends @p fg over @p bg as RM0456 19.3.7, both `0xAARRGGBB`.
 *
 * Both divisions floor. The pixel is `R.zero_alpha_out` when the output alpha is zero.
 */
template <rounding R = rounding{}>
constexpr auto blend(std::uint32_t fg, std::uint32_t bg) -> std::uint32_t
{
  auto const afg   = fg >> 24;
  auto const abg   = bg >> 24;
  auto const amult = afg * abg / 255;
  auto const aout  = afg + abg - amult;
  if(aout == 0)
  {
    return R.zero_alpha_out;
  }
  auto const ch = [&](unsigned shift) {
    return detail::blend_channel(
        (fg >> shift) & 0xFFu, afg, (bg >> shift) & 0xFFu, abg, amult, aout);
  };
  return detail::pack(aout, ch(16), ch(8), ch(0));
}

/**
 * @brief Blends `out.size()` pixels.
 * @throws std::length_error when @p fg or @p bg has fewer than `out.size()` pixels.
 */
template <rounding R = rounding{}>
void blend_line(
    std::span<std::uint32_t const> fg,
    std::span<std::uint32_t const> bg,
    std::span<std::uint32_t>       out)
{
  detail::check_size(fg.size(), out.size(), "dma2d blend_line: foreground line too short");
  detail::check_size(bg.size(), out.size(), "dma2d blend_line: background line too short");
  for(std::size_t i = 0; i < out.size(); ++i)
  {
    out[i] = blend<R>(fg[i], bg[i]);
  }
}

/** @brief Swaps the bytes of @p dst two by two, RM0456 Table 166. An odd last byte stays. */
inline void swap_pairs(std::span<std::byte> dst)
{
  for(std::size_t i = 0; i + 1 < dst.size(); i += 2)
  {
    std::swap(dst[i], dst[i + 1]);
  }
}

/**
 * @brief Writes `argb.size()` pixels in the output format of @p s, RM0456 Table 164.
 *
 * `RBS` and `AI` apply first, then the channels narrow, then `SB` swaps the bytes written.
 * Bytes of @p dst past the pixels stay. Inferred: narrowing truncates, the 1-bit alpha of ARGB1555
 * is the top bit of the alpha.
 * @throws std::length_error when @p dst is shorter than the pixels need, @p dst is untouched.
 * @throws std::invalid_argument when `SB` is set and the pixels take an odd byte count, @p dst is
 * untouched. A whole line with an odd `PL` under `SB` is a configuration error, RM0456 19.3.10 and
 * 19.3.13. A partial line rounds its pixel count to stop_granule().
 */
template <rounding R = rounding{}>
void encode_line(sink const& s, std::span<std::uint32_t const> argb, std::span<std::byte> dst)
{
  auto const bytes = detail::word_bytes(s.fmt);
  auto const need  = argb.size() * bytes;
  detail::check_size(dst.size(), need, "dma2d encode_line: destination line too short");
  detail::check_swap_span(s.swap_bytes, need);
  for(std::size_t i = 0; i < argb.size(); ++i)
  {
    auto px = argb[i];
    if(s.rbs)
    {
      px = detail::swap_rb(px);
    }
    if(s.ai)
    {
      px ^= 0xFF000000u;
    }
    auto const a = px >> 24;
    auto const r = (px >> 16) & 0xFFu;
    auto const g = (px >> 8) & 0xFFu;
    auto const b = px & 0xFFu;
    switch(s.fmt)
    {
      case out_format::argb8888:
        dst[4 * i]     = static_cast<std::byte>(b);
        dst[4 * i + 1] = static_cast<std::byte>(g);
        dst[4 * i + 2] = static_cast<std::byte>(r);
        dst[4 * i + 3] = static_cast<std::byte>(a);
        break;
      case out_format::rgb888:
        dst[3 * i]     = static_cast<std::byte>(b);
        dst[3 * i + 1] = static_cast<std::byte>(g);
        dst[3 * i + 2] = static_cast<std::byte>(r);
        break;
      case out_format::rgb565:
        detail::put16(
            dst, i,
            (detail::narrow<R>(r, 5) << 11)
                | (detail::narrow<R>(g, 6) << 5)
                | detail::narrow<R>(b, 5));
        break;
      case out_format::argb1555:
        detail::put16(
            dst, i,
            (detail::narrow<R>(a, 1) << 15)
                | (detail::narrow<R>(r, 5) << 10)
                | (detail::narrow<R>(g, 5) << 5)
                | detail::narrow<R>(b, 5));
        break;
      case out_format::argb4444:
        detail::put16(
            dst, i,
            (detail::narrow<R>(a, 4) << 12)
                | (detail::narrow<R>(r, 4) << 8)
                | (detail::narrow<R>(g, 4) << 4)
                | detail::narrow<R>(b, 4));
        break;
    }
  }
  if(s.swap_bytes)
  {
    swap_pairs(dst.first(need));
  }
}

/**
 * @brief Fills @p dst with whole pixels of the `DMA2D_OCOLR` word @p ocolr in the output format.
 *
 * @p ocolr is laid out as the format: `0xAARRGGBB`, `0xRRGGBB`, or a 16-bit pixel in the low half.
 * `RBS` swaps its R and B fields, `AI` inverts its alpha bits, `SB` swaps the bytes written. The
 * DMA2D register-to-memory transfer passes `RBS` and `AI` false, the chip writes `OCOLR` as it
 * stands, measured on an STM32U575.
 * A trailing partial pixel of @p dst stays.
 * @throws std::invalid_argument when `SB` is set and the whole pixels take an odd byte count,
 * @p dst is untouched. A whole line with an odd `PL` under `SB` is a configuration error, RM0456
 * 19.3.10 and 19.3.13. A partial line rounds its pixel count to stop_granule().
 */
inline void fill_line(sink const& s, std::uint32_t ocolr, std::span<std::byte> dst)
{
  std::uint32_t w = ocolr;
  switch(s.fmt)
  {
    case out_format::argb8888:
      w = s.rbs ? detail::swap_rb(w) : w;
      w ^= s.ai ? 0xFF000000u : 0u;
      break;
    case out_format::rgb888:
      w &= 0xFFFFFFu;
      w = s.rbs ? detail::swap_rb(w) : w;
      break;
    case out_format::rgb565:
      w &= 0xFFFFu;
      w = s.rbs ? ((w & 0x07E0u) | (w >> 11) | ((w & 0x1Fu) << 11)) : w;
      break;
    case out_format::argb1555:
      w &= 0xFFFFu;
      w = s.rbs ? ((w & 0x83E0u) | ((w >> 10) & 0x1Fu) | ((w & 0x1Fu) << 10)) : w;
      w ^= s.ai ? 0x8000u : 0u;
      break;
    case out_format::argb4444:
      w &= 0xFFFFu;
      w = s.rbs ? ((w & 0xF0F0u) | ((w >> 8) & 0xFu) | ((w & 0xFu) << 8)) : w;
      w ^= s.ai ? 0xF000u : 0u;
      break;
  }
  auto const bytes = detail::word_bytes(s.fmt);
  auto const count = dst.size() / bytes;
  detail::check_swap_span(s.swap_bytes, count * bytes);
  for(std::size_t i = 0; i < count; ++i)
  {
    for(std::size_t k = 0; k < bytes; ++k)
    {
      dst[i * bytes + k] = static_cast<std::byte>((w >> (8 * k)) & 0xFFu);
    }
  }
  if(s.swap_bytes)
  {
    swap_pairs(dst.first(count * bytes));
  }
}
}
