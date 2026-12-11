#include "dma2d_engine.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <vector>

namespace
{
namespace d2d = popcorn::periph::stm32::dma2d;
using d2d::alpha_mode;
using d2d::in_format;
using d2d::out_format;

auto bytes(std::initializer_list<unsigned> v) -> std::vector<std::byte>
{
  std::vector<std::byte> out;
  for(auto b : v)
  {
    out.push_back(static_cast<std::byte>(b));
  }
  return out;
}

auto as_ints(std::span<std::byte const> v) -> std::vector<unsigned>
{
  std::vector<unsigned> out;
  for(auto b : v)
  {
    out.push_back(std::to_integer<unsigned>(b));
  }
  return out;
}

using ints  = std::vector<unsigned>;
using words = std::vector<std::uint32_t>;

auto test_clut() -> std::array<std::uint32_t, 256>
{
  std::array<std::uint32_t, 256> c{};
  for(std::uint32_t i = 0; i < 256; ++i)
  {
    c[i] = ((0xFFu - i) << 24)
         | ((i ^ 0x5Au) << 16)
         | (((i * 7) & 0xFFu) << 8)
         | ((i * 13 + 1) & 0xFFu);
  }
  return c;
}

auto decode(d2d::layer const& l, std::vector<std::byte> const& src, unsigned first, std::size_t n)
    -> words
{
  words out(n, 0xDEADBEEFu);
  d2d::decode_line(l, src, first, out);
  return out;
}

auto layer_of(in_format f) -> d2d::layer
{
  d2d::layer l;
  l.fmt = f;
  return l;
}

auto replicate(std::uint32_t v, unsigned bits) -> std::uint32_t
{
  std::uint32_t r      = 0;
  unsigned      filled = 0;
  while(filled < 8)
  {
    r = (r << bits) | v;
    filled += bits;
  }
  return r >> (filled - 8);
}

auto b16(unsigned h) -> std::vector<std::byte>
{
  return bytes({h & 0xFFu, h >> 8});
}

TEST_CASE("dma2d engine: direct formats widen by copying the MSBs into the LSBs")
{
  auto const rgb565 = layer_of(in_format::rgb565);
  for(std::uint32_t v = 0; v < 32; ++v)
  {
    CHECK(decode(rgb565, b16(v << 11), 0, 1)[0] == (0xFF000000u | replicate(v, 5) << 16));
    CHECK(decode(rgb565, b16(v), 0, 1)[0] == (0xFF000000u | replicate(v, 5)));
  }
  for(std::uint32_t v = 0; v < 64; ++v)
  {
    CHECK(decode(rgb565, b16(v << 5), 0, 1)[0] == (0xFF000000u | replicate(v, 6) << 8));
  }
  auto const a1555 = layer_of(in_format::argb1555);
  CHECK(decode(a1555, b16(0x8000), 0, 1)[0] == 0xFF000000u);
  CHECK(decode(a1555, b16(0x0000), 0, 1)[0] == 0x00000000u);
  for(std::uint32_t v = 0; v < 32; ++v)
  {
    CHECK(decode(a1555, b16(v << 10), 0, 1)[0] == (replicate(v, 5) << 16));
    CHECK(decode(a1555, b16(v << 5), 0, 1)[0] == (replicate(v, 5) << 8));
    CHECK(decode(a1555, b16(v), 0, 1)[0] == replicate(v, 5));
  }
  auto const a4444 = layer_of(in_format::argb4444);
  for(std::uint32_t v = 0; v < 16; ++v)
  {
    CHECK(decode(a4444, b16(v << 12), 0, 1)[0] == (replicate(v, 4) << 24));
    CHECK(decode(a4444, b16(v << 8), 0, 1)[0] == (replicate(v, 4) << 16));
    CHECK(decode(a4444, b16(v << 4), 0, 1)[0] == (replicate(v, 4) << 8));
    CHECK(decode(a4444, b16(v), 0, 1)[0] == replicate(v, 4));
  }
  CHECK(decode(rgb565, b16(0x8410), 0, 1)[0] == 0xFF848284u);
}

TEST_CASE("dma2d engine: memory byte order of the direct formats")
{
  CHECK(
      decode(
          layer_of(in_format::argb8888), bytes({0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}), 0,
          2)
      == words{0x44332211u, 0x88776655u});
  CHECK(
      decode(layer_of(in_format::rgb888), bytes({1, 2, 3, 4, 5, 6}), 0, 2)
      == words{0xFF030201u, 0xFF060504u});
  CHECK(
      decode(layer_of(in_format::rgb565), bytes({0x00, 0xF8, 0xE0, 0x07, 0x1F, 0x00}), 0, 3)
      == words{0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu});
  CHECK(
      decode(layer_of(in_format::argb1555), bytes({0xE0, 0x83, 0xE0, 0x03}), 0, 2)
      == words{0xFF00FF00u, 0x0000FF00u});
  CHECK(decode(layer_of(in_format::argb4444), bytes({0x34, 0x12}), 0, 1) == words{0x11223344u});
}

TEST_CASE("dma2d engine: indexed formats read the CLUT, measured on an STM32U575")
{
  auto const clut = test_clut();
  auto       l    = layer_of(in_format::l8);
  l.clut          = clut;
  CHECK(decode(l, bytes({3, 1, 200}), 0, 3) == words{clut[3], clut[1], clut[200]});

  l.fmt = in_format::al44;
  CHECK(
      decode(l, bytes({0xA5, 0x0F}), 0, 2)
      == words{0xAA000000u | (clut[5] & 0xFFFFFFu), 0x00000000u | (clut[15] & 0xFFFFFFu)});

  l.fmt = in_format::al88;
  CHECK(
      decode(l, bytes({5, 0x80, 2, 0x10}), 0, 2)
      == words{0x80000000u | (clut[5] & 0xFFFFFFu), 0x10000000u | (clut[2] & 0xFFFFFFu)});

  l.fmt          = in_format::l4;
  auto const src = bytes({0x21, 0x43});
  CHECK(decode(l, src, 0, 4) == words{clut[1], clut[2], clut[3], clut[4]});
  CHECK(decode(l, src, 1, 3) == words{clut[2], clut[3], clut[4]});
  CHECK(decode(l, src, 2, 2) == words{clut[1], clut[2]});
  CHECK(decode(l, src, 3, 1) == words{clut[2]});
}

TEST_CASE("dma2d engine: a 24-bit CLUT entry is opaque, measured on an STM32U575")
{
  std::array<std::uint32_t, 256> clut{};
  clut[1]       = 0x7F102030u;
  auto l        = layer_of(in_format::l8);
  l.clut        = clut;
  l.clut_rgb888 = true;
  CHECK(decode(l, bytes({1}), 0, 1) == words{0xFF102030u});
  l.clut_rgb888 = false;
  CHECK(decode(l, bytes({1}), 0, 1) == words{0x7F102030u});
}

TEST_CASE(
    "dma2d engine: A8 and A4 take the color from the layer register, measured on an STM32U575")
{
  auto l  = layer_of(in_format::a8);
  l.color = 0xAB123456u;
  CHECK(decode(l, bytes({0x10, 0x80}), 0, 2) == words{0x10123456u, 0x80123456u});
  l.fmt          = in_format::a4;
  auto const src = bytes({0x21, 0x43});
  CHECK(decode(l, src, 0, 4) == words{0x11123456u, 0x22123456u, 0x33123456u, 0x44123456u});
  CHECK(decode(l, src, 1, 3) == words{0x22123456u, 0x33123456u, 0x44123456u});
}

TEST_CASE("dma2d engine: line_bytes and bits_per_pixel")
{
  CHECK(d2d::line_bytes(in_format::argb8888, 3) == 12);
  CHECK(d2d::line_bytes(in_format::rgb888, 3) == 9);
  CHECK(d2d::line_bytes(in_format::rgb565, 3) == 6);
  CHECK(d2d::line_bytes(in_format::al44, 3) == 3);
  CHECK(d2d::line_bytes(in_format::l4, 3) == 2);
  CHECK(d2d::line_bytes(in_format::a4, 4) == 2);
  CHECK(d2d::line_bytes(in_format::a4, 0) == 0);
  CHECK(d2d::bits_per_pixel(out_format::rgb888) == 24);
  CHECK(d2d::bits_per_pixel(out_format::argb4444) == 16);
}

TEST_CASE("dma2d engine: alpha modes with and without AI")
{
  auto const                        src = [](unsigned a) { return bytes({0x11, 0x22, 0x33, a}); };
  constexpr std::array<unsigned, 6> values{0, 1, 127, 128, 254, 255};
  for(auto pa : values)
  {
    for(auto k : values)
    {
      for(bool ai : {false, true})
      {
        auto l         = layer_of(in_format::argb8888);
        l.alpha        = static_cast<std::uint8_t>(k);
        l.ai           = ai;
        auto const a   = ai ? 255 - pa : pa;
        auto const kk  = ai ? 255 - k : k;
        auto const rgb = 0x00332211u;
        l.am           = alpha_mode::keep;
        CHECK(decode(l, src(pa), 0, 1)[0] == (static_cast<std::uint32_t>(a) << 24 | rgb));
        l.am = alpha_mode::replace;
        CHECK(decode(l, src(pa), 0, 1)[0] == (static_cast<std::uint32_t>(kk) << 24 | rgb));
        l.am = alpha_mode::multiply;
        CHECK(
            decode(l, src(pa), 0, 1)[0] == (static_cast<std::uint32_t>(a * kk / 255) << 24 | rgb));
      }
    }
  }
}

TEST_CASE("dma2d engine: AM multiply floors the product and AI inverts before it (inferred)")
{
  auto l  = layer_of(in_format::argb8888);
  l.am    = alpha_mode::multiply;
  l.alpha = 128;
  CHECK(decode(l, bytes({0, 0, 0, 127}), 0, 1)[0] == 63u << 24);
  CHECK(decode(l, bytes({0, 0, 0, 255}), 0, 1)[0] == 128u << 24);
  l.ai    = true;
  l.alpha = 0x10;
  CHECK(decode(l, bytes({0, 0, 0, 0x30}), 0, 1)[0] == 0xC2u << 24);
  l.am = alpha_mode::keep;
  CHECK(decode(l, bytes({0, 0, 0, 0x30}), 0, 1)[0] == 0xCFu << 24);
  l.am = alpha_mode::replace;
  CHECK(decode(l, bytes({0, 0, 0, 0x30}), 0, 1)[0] == 0xEFu << 24);
}

TEST_CASE("dma2d engine: AI inverts the opaque alpha of a format without alpha (inferred)")
{
  auto const clut = test_clut();
  for(bool ai : {false, true})
  {
    auto const want = ai ? 0x00u : 0xFFu;
    auto       l    = layer_of(in_format::rgb888);
    l.ai            = ai;
    CHECK(decode(l, bytes({1, 2, 3}), 0, 1)[0] == (want << 24 | 0x030201u));
    l.fmt = in_format::rgb565;
    CHECK(decode(l, b16(0xF800), 0, 1)[0] == (want << 24 | 0xFF0000u));
    l.fmt         = in_format::l8;
    l.clut        = clut;
    l.clut_rgb888 = true;
    CHECK(decode(l, bytes({9}), 0, 1)[0] == (want << 24 | (clut[9] & 0xFFFFFFu)));
    l.fmt = in_format::l4;
    CHECK(decode(l, bytes({0x09}), 0, 1)[0] == (want << 24 | (clut[9] & 0xFFFFFFu)));
    l.am    = alpha_mode::multiply;
    l.alpha = 0x80;
    CHECK(
        decode(l, bytes({0x09}), 0, 1)[0]
        == ((want * (ai ? 0x7Fu : 0x80u) / 255) << 24 | (clut[9] & 0xFFFFFFu)));
  }
}

TEST_CASE("dma2d engine: AM applies to the alpha of indexed and fixed-color formats")
{
  auto const clut  = test_clut();
  auto       l     = layer_of(in_format::l8);
  l.clut           = clut;
  l.am             = alpha_mode::multiply;
  l.alpha          = 128;
  auto const entry = clut[4];
  CHECK(
      decode(l, bytes({4}), 0, 1)[0]
      == ((((entry >> 24) * 128 / 255) << 24) | (entry & 0xFFFFFFu)));
  l.fmt   = in_format::a8;
  l.color = 0x112233u;
  CHECK(decode(l, bytes({255}), 0, 1)[0] == (128u << 24 | 0x112233u));
}

TEST_CASE("dma2d engine: RBS swaps R and B of pixels, CLUT entries and the fixed color")
{
  auto l = layer_of(in_format::argb8888);
  l.rbs  = true;
  CHECK(decode(l, bytes({0x11, 0x22, 0x33, 0x44}), 0, 1) == words{0x44112233u});

  l.fmt = in_format::rgb565;
  CHECK(decode(l, bytes({0x00, 0xF8}), 0, 1) == words{0xFF0000FFu});

  std::array<std::uint32_t, 256> clut{};
  clut[7] = 0x80102030u;
  clut[3] = 0x40AABBCCu;
  for(auto f : {in_format::l8, in_format::l4})
  {
    auto c = layer_of(f);
    c.rbs  = true;
    c.clut = clut;
    CHECK(decode(c, bytes({7}), 0, 1) == words{0x80302010u});
  }
  auto al = layer_of(in_format::al88);
  al.rbs  = true;
  al.clut = clut;
  CHECK(decode(al, bytes({7, 0x55}), 0, 1) == words{0x55302010u});
  al.fmt = in_format::al44;
  CHECK(decode(al, bytes({0x37}), 0, 1) == words{0x33302010u});

  auto fixed  = layer_of(in_format::a8);
  fixed.rbs   = true;
  fixed.color = 0x112233u;
  CHECK(decode(fixed, bytes({0x66}), 0, 1) == words{0x66332211u});
}

struct blend_row
{
  std::uint32_t fg, bg, want;
};

TEST_CASE("dma2d engine: blend hand table with floor division")
{
  constexpr std::array<blend_row, 23> rows{
      {
       {0x80FF0000u, 0xFF0000FFu, 0xFF80007Fu}, {0x80FF0000u, 0x800000FFu, 0xC0AA0055u},
       {0x40102030u, 0xC0A0B0C0u, 0xD0738393u}, {0x01FFFFFFu, 0x01000000u, 0x027F7F7Fu},
       {0xFE010203u, 0xFD0A0B0Cu, 0xFF010203u}, {0x7F7F7F7Fu, 0x80808080u, 0xC07F7F7Fu},
       {0x10203040u, 0x50607080u, 0x5B546474u}, {0xFF112233u, 0x80445566u, 0xFF112233u},
       {0x00112233u, 0x80445566u, 0x80445566u}, {0x80112233u, 0x00445566u, 0x80112233u},
       {0xFF112233u, 0xFF445566u, 0xFF112233u}, {0x33FF8000u, 0xCC0080FFu, 0xD73C80C2u},
       {0x99123456u, 0x6678ABCDu, 0xC2274D6Fu}, {0x01010101u, 0xFE0A141Eu, 0xFF09131Du},
       {0xC8FFFFFFu, 0xC8000000u, 0xF4D1D1D1u}, {0x64646464u, 0x64646464u, 0xA1646464u},
       {0x20F0E0D0u, 0xE0102030u, 0xE42F3A46u}, {0xAA55AA55u, 0x55AA55AAu, 0xC7619D61u},
       {0x0100FF00u, 0xFF00FF00u, 0xFF00FF00u}, {0x7F00FF80u, 0x7FFF0080u, 0xBF55A980u},
       {0x03FF0000u, 0x03FF0000u, 0x06FF0000u}, {0xFF000000u, 0xFF000000u, 0xFF000000u},
       {0xB0A1B2C3u, 0x4D5E6F70u, 0xC898A9B9u},
       }
  };
  for(auto const& r : rows)
  {
    CAPTURE(doctest::toString(r.fg));
    CAPTURE(doctest::toString(r.bg));
    CHECK(d2d::blend(r.fg, r.bg) == r.want);
  }
  CHECK(d2d::blend(0x01FFFFFFu, 0x01000000u) == 0x027F7F7Fu);
}

TEST_CASE(
    "dma2d engine: a foreground of alpha 0 over a background of alpha 0 gives 0x00FFFFFF, measured "
    "on an STM32U575")
{
  constexpr std::array<std::uint32_t, 4> values{0x00000000u, 0x00112233u, 0x00FFFFFFu, 0x00ABCDEFu};
  for(auto fg : values)
  {
    for(auto bg : values)
    {
      CHECK(d2d::blend(fg, bg) == 0x00FFFFFFu);
    }
  }
}

TEST_CASE("dma2d engine: blend over every alpha pair keeps channels in range")
{
  constexpr std::array<std::uint32_t, 8> values{0, 1, 0x55, 0x7F, 0x80, 0xAA, 0xFE, 0xFF};
  std::uint64_t                          bad       = 0;
  std::uint64_t                          checked   = 0;
  std::uint32_t                          first_bad = 0;
  for(std::uint32_t afg = 0; afg < 256; ++afg)
  {
    for(std::uint32_t abg = 0; abg < 256; ++abg)
    {
      auto const amult = afg * abg / 255;
      auto const aout  = afg + abg - amult;
      for(std::size_t fi = 0; fi < 8; ++fi)
      {
        for(std::size_t bi = 0; bi < 8; ++bi)
        {
          auto const fg =
              (afg << 24) | (values[fi] << 16) | (values[(fi + 1) % 8] << 8) | values[(fi + 2) % 8];
          auto const bg =
              (abg << 24) | (values[bi] << 16) | (values[(bi + 3) % 8] << 8) | values[(bi + 5) % 8];
          auto const out = d2d::blend(fg, bg);
          ++checked;
          if(aout == 0)
          {
            continue;
          }
          bad += (out >> 24) != aout;
          for(unsigned shift : {16u, 8u, 0u})
          {
            auto const cfg = (fg >> shift) & 0xFFu;
            auto const cbg = (bg >> shift) & 0xFFu;
            auto const num = static_cast<std::int64_t>(cfg * afg) + cbg * abg - cbg * amult;
            auto const c   = static_cast<std::int64_t>(
                d2d::detail::blend_channel(cfg, afg, cbg, abg, amult, aout));
            auto const ok = c <= 255
                         && c * aout <= num
                         && num < (c + 1) * aout
                         && ((out >> shift) & 0xFFu) == static_cast<std::uint32_t>(c);
            if(!ok && bad == 0)
            {
              first_bad = out;
            }
            bad += !ok;
          }
          if(afg == 255)
          {
            bad += out != fg;
          }
          if(afg == 0 && abg > 0)
          {
            bad += out != bg;
          }
        }
      }
    }
  }
  CAPTURE(first_bad);
  CHECK(checked == 256ull * 256 * 64);
  CHECK(bad == 0);
}

TEST_CASE("dma2d engine: blend_line applies blend per pixel")
{
  std::array<std::uint32_t, 3> fg{0x80FF0000u, 0x01FFFFFFu, 0};
  std::array<std::uint32_t, 3> bg{0xFF0000FFu, 0x01000000u, 0};
  std::array<std::uint32_t, 3> out{};
  d2d::blend_line(fg, bg, out);
  CHECK(out == std::array<std::uint32_t, 3>{0xFF80007Fu, 0x027F7F7Fu, 0x00FFFFFFu});
  std::array<std::uint32_t, 2> two{};
  d2d::blend_line(fg, bg, two);
  CHECK(two == std::array<std::uint32_t, 2>{0xFF80007Fu, 0x027F7F7Fu});
}

TEST_CASE("dma2d engine: output pixel layouts and narrowing (inferred)")
{
  constexpr std::array<std::uint32_t, 1> px{0xB3FF804Fu};
  auto const                             enc = [&](d2d::sink const& s, std::size_t n) {
    std::vector<std::byte> dst(n, std::byte{0xEE});
    d2d::encode_line(s, px, dst);
    return as_ints(dst);
  };
  CHECK(enc({out_format::argb8888, false, false, false}, 4) == ints{0x4F, 0x80, 0xFF, 0xB3});
  CHECK(enc({out_format::rgb888, false, false, false}, 3) == ints{0x4F, 0x80, 0xFF});
  CHECK(enc({out_format::rgb565, false, false, false}, 2) == ints{0x09, 0xFC});
  CHECK(enc({out_format::argb1555, false, false, false}, 2) == ints{0x09, 0xFE});
  CHECK(enc({out_format::argb4444, false, false, false}, 2) == ints{0x84, 0xBF});
}

TEST_CASE("dma2d engine: output RBS and AI")
{
  constexpr std::array<std::uint32_t, 1> px{0xB3FF804Fu};
  auto const                             enc = [&](d2d::sink const& s, std::size_t n) {
    std::vector<std::byte> dst(n);
    d2d::encode_line(s, px, dst);
    return as_ints(dst);
  };
  CHECK(enc({out_format::rgb888, true, false, false}, 3) == ints{0xFF, 0x80, 0x4F});
  CHECK(enc({out_format::argb8888, false, true, false}, 4) == ints{0x4F, 0x80, 0xFF, 0x4C});
  CHECK(enc({out_format::argb8888, true, true, false}, 4) == ints{0xFF, 0x80, 0x4F, 0x4C});
  CHECK(enc({out_format::argb1555, false, true, false}, 2) == ints{0x09, 0x7E});
  CHECK(enc({out_format::argb4444, false, true, false}, 2) == ints{0x84, 0x4F});
  CHECK(enc({out_format::rgb565, false, true, false}, 2) == ints{0x09, 0xFC});
  CHECK(enc({out_format::rgb565, true, false, false}, 2) == ints{0x1F, 0x4C});
}

TEST_CASE("dma2d engine: SB swaps bytes two by two after RBS")
{
  std::array<std::uint32_t, 4> px{};
  for(std::uint32_t k = 0; k < 4; ++k)
  {
    px[k] = 0xFF000000u | ((0x10 + k) << 16) | ((0x20 + k) << 8) | (0x30 + k);
  }
  std::vector<std::byte> dst(12);
  d2d::encode_line({out_format::rgb888, true, false, false}, px, dst);
  CHECK(
      as_ints(dst) == ints{0x10, 0x20, 0x30, 0x11, 0x21, 0x31, 0x12, 0x22, 0x32, 0x13, 0x23, 0x33});
  d2d::encode_line({out_format::rgb888, true, false, true}, px, dst);
  CHECK(
      as_ints(dst) == ints{0x20, 0x10, 0x11, 0x30, 0x31, 0x21, 0x22, 0x12, 0x13, 0x32, 0x33, 0x23});

  std::vector<std::byte> odd = bytes({1, 2, 3});
  d2d::swap_pairs(odd);
  CHECK(as_ints(odd) == ints{2, 1, 3});
  std::vector<std::byte> none;
  d2d::swap_pairs(none);
  CHECK(none.empty());
}

TEST_CASE("dma2d engine: SB pairs whole at a stop rounded to the stop granule (inferred)")
{
  std::array<std::uint32_t, 4> px{};
  for(std::uint32_t k = 0; k < 4; ++k)
  {
    px[k] = 0xFF000000u | ((0x10 + k) << 16) | ((0x20 + k) << 8) | (0x30 + k);
  }
  d2d::sink const sb{out_format::rgb888, true, false, true};
  CHECK(d2d::stop_granule(sb) == 2);
  CHECK(d2d::stop_granule({out_format::rgb888, true, false, false}) == 1);
  for(auto f :
      {out_format::argb8888, out_format::rgb565, out_format::argb1555, out_format::argb4444})
  {
    CHECK(d2d::stop_granule({f, false, false, true}) == 1);
  }

  std::vector<std::byte> whole(12);
  d2d::encode_line(sb, px, whole);
  for(std::size_t n = 0; n <= 4; ++n)
  {
    auto const split = n - n % d2d::stop_granule(sb);
    CAPTURE(n);
    std::vector<std::byte> dst(12);
    d2d::encode_line(sb, std::span{px}.first(split), std::span{dst}.first(3 * split));
    d2d::encode_line(sb, std::span{px}.subspan(split), std::span{dst}.subspan(3 * split));
    CHECK(as_ints(dst) == as_ints(whole));
  }

  std::vector<std::byte> fill_whole(12);
  d2d::fill_line(sb, 0x00AABBCCu, fill_whole);
  std::vector<std::byte> fill_split(12);
  d2d::fill_line(sb, 0x00AABBCCu, std::span{fill_split}.first(6));
  d2d::fill_line(sb, 0x00AABBCCu, std::span{fill_split}.subspan(6));
  CHECK(as_ints(fill_split) == as_ints(fill_whole));
}

TEST_CASE("dma2d engine: SB over an odd byte count throws and leaves dst untouched")
{
  std::array<std::uint32_t, 3> px{0xFF010203u, 0xFF040506u, 0xFF070809u};
  d2d::sink const              sb{out_format::rgb888, false, false, true};
  for(std::size_t n : {1u, 3u})
  {
    CAPTURE(n);
    std::vector<std::byte> dst(9, std::byte{0xEE});
    CHECK_THROWS_AS(
        d2d::encode_line(sb, std::span{px}.first(n), std::span{dst}.first(3 * n)),
        std::invalid_argument);
    CHECK_THROWS_AS(
        d2d::fill_line(sb, 0x00AABBCCu, std::span{dst}.first(3 * n)), std::invalid_argument);
    CHECK(as_ints(dst) == ints(9, 0xEE));
  }
  std::vector<std::byte> dst(9, std::byte{0xEE});
  CHECK_NOTHROW(d2d::encode_line({out_format::rgb888, false, false, false}, px, dst));
  CHECK_NOTHROW(d2d::fill_line({out_format::rgb888, false, false, false}, 0x00AABBCCu, dst));
}

TEST_CASE("dma2d engine: a reserved format throws instead of dividing by zero")
{
  auto const                   reserved = static_cast<out_format>(5);
  std::array<std::uint32_t, 1> px{0xFF010203u};
  std::vector<std::byte>       dst(8, std::byte{0xEE});
  CHECK_THROWS_AS(d2d::fill_line({reserved, false, false, false}, 0u, dst), std::invalid_argument);
  CHECK_THROWS_AS(
      d2d::encode_line({reserved, false, false, false}, px, dst), std::invalid_argument);
  CHECK_THROWS_AS(d2d::bits_per_pixel(reserved), std::invalid_argument);
  CHECK(as_ints(dst) == ints(8, 0xEE));

  auto const reserved_in = static_cast<in_format>(11);
  words      out(2, 0xDEADBEEFu);
  CHECK_THROWS_AS(d2d::bits_per_pixel(reserved_in), std::invalid_argument);
  CHECK_THROWS_AS(d2d::line_bytes(reserved_in, 2), std::invalid_argument);
  CHECK_THROWS_AS(
      d2d::decode_line(layer_of(reserved_in), bytes({1, 2, 3, 4, 5, 6, 7, 8}), 0, out),
      std::invalid_argument);
  CHECK(out == words{0xDEADBEEFu, 0xDEADBEEFu});
}

TEST_CASE("dma2d engine: fill_line repeats OCOLR in the output format")
{
  auto const fill = [](d2d::sink const& s, std::uint32_t c, std::size_t n) {
    std::vector<std::byte> dst(n, std::byte{0xEE});
    d2d::fill_line(s, c, dst);
    return as_ints(dst);
  };
  CHECK(
      fill({out_format::argb8888, false, false, false}, 0xB3FF8040u, 8)
      == ints{0x40, 0x80, 0xFF, 0xB3, 0x40, 0x80, 0xFF, 0xB3});
  CHECK(
      fill({out_format::rgb888, false, false, false}, 0xB3FF8040u, 6)
      == ints{0x40, 0x80, 0xFF, 0x40, 0x80, 0xFF});
  CHECK(
      fill({out_format::rgb565, false, false, false}, 0xFFFFFC09u, 4)
      == ints{0x09, 0xFC, 0x09, 0xFC});
  CHECK(fill({out_format::argb1555, false, false, false}, 0xFE09u, 2) == ints{0x09, 0xFE});
  CHECK(fill({out_format::argb4444, false, false, false}, 0xBF84u, 2) == ints{0x84, 0xBF});

  CHECK(
      fill({out_format::argb8888, true, true, false}, 0xB3FF8040u, 4)
      == ints{0xFF, 0x80, 0x40, 0x4C});
  CHECK(fill({out_format::rgb888, true, false, false}, 0xB3FF8040u, 3) == ints{0xFF, 0x80, 0x40});
  CHECK(fill({out_format::rgb565, true, false, false}, 0xFC09u, 2) == ints{0x1F, 0x4C});
  CHECK(fill({out_format::argb1555, true, false, false}, 0xFE09u, 2) == ints{0x1F, 0xA6});
  CHECK(fill({out_format::argb1555, true, true, false}, 0xFE09u, 2) == ints{0x1F, 0x26});
  CHECK(fill({out_format::argb4444, true, false, false}, 0xBF84u, 2) == ints{0x8F, 0xB4});
  CHECK(fill({out_format::argb4444, true, true, false}, 0xBF84u, 2) == ints{0x8F, 0x44});
  CHECK(fill({out_format::rgb565, false, false, true}, 0xFC09u, 4) == ints{0xFC, 0x09, 0xFC, 0x09});

  CHECK(
      fill({out_format::argb8888, false, false, false}, 0x01020304u, 7)
      == ints{0x04, 0x03, 0x02, 0x01, 0xEE, 0xEE, 0xEE});
}

TEST_CASE("dma2d engine: a partial line writes only the pixels asked for")
{
  std::array<std::uint32_t, 3> px{0xFF010203u, 0xFF040506u, 0xFF070809u};
  std::vector<std::byte>       dst(9, std::byte{0xEE});
  d2d::encode_line({out_format::rgb888, false, false, false}, std::span{px}.first(2), dst);
  CHECK(as_ints(dst) == ints{3, 2, 1, 6, 5, 4, 0xEE, 0xEE, 0xEE});

  auto  l = layer_of(in_format::rgb888);
  words out(3, 0xDEADBEEFu);
  d2d::decode_line(l, bytes({1, 2, 3, 4, 5, 6, 7, 8, 9}), 0, std::span{out}.first(2));
  CHECK(out == words{0xFF030201u, 0xFF060504u, 0xDEADBEEFu});
}

TEST_CASE("dma2d engine: a short buffer throws and leaves the output untouched")
{
  std::array<std::uint32_t, 2> px{0xFF010203u, 0xFF040506u};
  std::vector<std::byte>       dst(5, std::byte{0xEE});
  CHECK_THROWS_AS(
      d2d::encode_line({out_format::rgb888, false, false, false}, px, dst), std::length_error);
  CHECK(as_ints(dst) == ints{0xEE, 0xEE, 0xEE, 0xEE, 0xEE});

  words out(2, 0xDEADBEEFu);
  CHECK_THROWS_AS(
      d2d::decode_line(layer_of(in_format::rgb888), bytes({1, 2, 3, 4, 5}), 0, out),
      std::length_error);
  CHECK(out == words{0xDEADBEEFu, 0xDEADBEEFu});
  CHECK_THROWS_AS(
      d2d::decode_line(layer_of(in_format::l4), bytes({0x21}), 1, out), std::length_error);
  CHECK_NOTHROW(d2d::decode_line(layer_of(in_format::l4), bytes({0x21}), 0, out));
  CHECK_NOTHROW(d2d::decode_line(layer_of(in_format::l4), bytes({0x21, 0x43}), 1, out));

  out.assign(2, 0xDEADBEEFu);
  std::array<std::uint32_t, 1> shortline{};
  CHECK_THROWS_AS(d2d::blend_line(shortline, px, out), std::length_error);
  CHECK_THROWS_AS(d2d::blend_line(px, shortline, out), std::length_error);
  CHECK(out == words{0xDEADBEEFu, 0xDEADBEEFu});
}

TEST_CASE("dma2d engine: the rounding policy swaps one inferred rule at compile time")
{
  constexpr d2d::rounding nearest_am{.am_product_floor = false};
  constexpr d2d::rounding nearest_narrow{.narrow_truncates = false};
  constexpr d2d::rounding marked_zero{.zero_alpha_out = 0xDEADBEEFu};

  auto l  = layer_of(in_format::argb8888);
  l.am    = alpha_mode::multiply;
  l.alpha = 128;
  words out(1);
  d2d::decode_line<nearest_am>(l, bytes({0, 0, 0, 127}), 0, out);
  CHECK(out[0] == 64u << 24);
  d2d::decode_line(l, bytes({0, 0, 0, 127}), 0, out);
  CHECK(out[0] == 63u << 24);

  constexpr std::array<std::uint32_t, 1> px{0xB3FF804Fu};
  std::vector<std::byte>                 dst(2);
  d2d::encode_line<nearest_narrow>({out_format::rgb565, false, false, false}, px, dst);
  CHECK(as_ints(dst) == ints{0x0A, 0xFC});

  CHECK(d2d::blend<marked_zero>(0, 0) == 0xDEADBEEFu);
  CHECK(d2d::blend(0, 0) == 0x00FFFFFFu);
  CHECK(d2d::blend<marked_zero>(0x01000000u, 0x00000000u) == 0x01000000u);
}
}
