#include "../../../native/src/core/machine_impl.hpp"
#include "../../../native/src/periph/stm32/dma2d_engine.hpp"
#include "../../../native/src/periph/stm32/dma2d_rows.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/clock.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/builtin.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
namespace pix   = popcorn::periph::stm32::dma2d;
using popcorn::initiator;
using popcorn::testing::stm32_fixture;
using popcorn::testing::u575;
using popcorn::testing::u585;

constexpr std::uint32_t base = 0x4002'B000;

constexpr std::uint32_t cr      = 0x00;
constexpr std::uint32_t isr     = 0x04;
constexpr std::uint32_t fgmar   = 0x0C;
constexpr std::uint32_t fgor    = 0x10;
constexpr std::uint32_t bgmar   = 0x14;
constexpr std::uint32_t bgor    = 0x18;
constexpr std::uint32_t fgpfccr = 0x1C;
constexpr std::uint32_t fgcolr  = 0x20;
constexpr std::uint32_t bgpfccr = 0x24;
constexpr std::uint32_t bgcolr  = 0x28;
constexpr std::uint32_t opfccr  = 0x34;
constexpr std::uint32_t ocolr   = 0x38;
constexpr std::uint32_t omar    = 0x3C;
constexpr std::uint32_t oor     = 0x40;
constexpr std::uint32_t nlr     = 0x44;
constexpr std::uint32_t lwr     = 0x48;
constexpr std::uint32_t amtcr   = 0x4C;

constexpr std::uint32_t start       = 1u << 0;
constexpr std::uint32_t suspend     = 1u << 1;
constexpr std::uint32_t abort_bit   = 1u << 2;
constexpr std::uint32_t byte_offset = 1u << 6;
constexpr std::uint32_t teif        = 1u << 0;
constexpr std::uint32_t ceif        = 1u << 5;
constexpr std::uint32_t tcif        = 1u << 1;
constexpr std::uint32_t twif        = 1u << 2;
constexpr std::uint32_t done_flags  = tcif | twif;

constexpr std::uint32_t argb8888 = 0;
constexpr std::uint32_t rgb888   = 1;
constexpr std::uint32_t rgb565   = 2;
constexpr std::uint32_t argb1555 = 3;
constexpr std::uint32_t argb4444 = 4;
constexpr std::uint32_t l8       = 5;
constexpr std::uint32_t al44     = 6;
constexpr std::uint32_t al88     = 7;
constexpr std::uint32_t l4       = 8;
constexpr std::uint32_t a8       = 9;
constexpr std::uint32_t a4       = 10;

constexpr std::uint32_t mode_copy     = 0;
constexpr std::uint32_t mode_convert  = 1;
constexpr std::uint32_t mode_blend    = 2;
constexpr std::uint32_t mode_fixed_fg = 4;
constexpr std::uint32_t mode_fixed_bg = 5;
constexpr std::uint32_t replace       = 1;
constexpr std::uint32_t multiply      = 2;
constexpr std::uint64_t reset_hclk_hz = 4'000'000;
constexpr std::uint64_t ps_per_s      = 1'000'000'000'000;
constexpr std::uint8_t  canary_byte   = 0xA5;
constexpr std::uint32_t ram_at        = 0x2000'0000;
constexpr std::uint32_t ram_size      = 0x4000;
constexpr std::uint32_t fg_at         = 0x2000'0010;
constexpr std::uint32_t bg_at         = 0x2000'1010;
constexpr std::uint32_t out_at        = 0x2000'2010;
constexpr std::uint32_t source_span   = 0xFF0;
constexpr std::uint32_t opaque_color  = 0x00FF'8040;
constexpr std::array    direct_inputs = std::to_array<std::uint32_t>({0, 1, 2, 3, 4, 9, 10});
constexpr std::array    all_outputs   = std::to_array<std::uint32_t>({0, 1, 2, 3, 4});
constexpr std::array    clut_inputs   = std::to_array<std::uint32_t>({5, 6, 7, 8});

constexpr auto mode(std::uint32_t value) -> std::uint32_t
{
  return value << 16;
}

constexpr auto cycles_ps(std::uint64_t count, std::uint64_t hz) -> std::uint64_t
{
  return (count * ps_per_s + hz - 1) / hz;
}

constexpr auto quarters_ps(std::uint64_t quarters, std::uint64_t hz) -> std::uint64_t
{
  return (quarters * ps_per_s + 4 * hz - 1) / (4 * hz);
}

auto options_of(bool strict) -> core::machine_options
{
  auto options               = popcorn::testing::stm32_options();
  options.strict_peripherals = strict;
  return options;
}

auto dues_of(stm32_fixture const& f) -> std::vector<std::uint64_t>
{
  auto const& units = f.target->description().peripherals;
  auto const  found =
      std::ranges::find(units, std::string_view{"DMA2D"}, &popcorn::peripheral_desc::name);
  REQUIRE(found != units.end());
  auto const                 owner = static_cast<std::uint32_t>(found - units.begin());
  std::vector<std::uint64_t> out;
  for(auto const& event : f.target->snapshot().data().events.pending)
  {
    if(event.id.owner == owner)
    {
      out.push_back(event.due_ps);
    }
  }
  return out;
}

struct rig
{
  explicit rig(bool strict = false, popcorn::part_description const& part = u575())
      : f{part, "rcc_ll", options_of(strict)}
  {
    f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  }

  explicit rig(core::machine_options options, popcorn::part_description const& part = u575())
      : f{part, "rcc_ll", std::move(options)}
  {
    f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  }

  [[nodiscard]] auto bytes_at(std::uint32_t at, std::size_t count) const -> std::vector<std::byte>
  {
    std::vector<std::byte> out(count);
    REQUIRE(f.target->mem().read_block(at, out).has_value());
    return out;
  }

  void put(std::uint32_t at, std::vector<std::byte> const& bytes) const
  {
    REQUIRE(f.target->mem().write_block(at, bytes).has_value());
  }

  [[nodiscard]] auto dues() const -> std::vector<std::uint64_t>
  {
    return dues_of(f);
  }

  [[nodiscard]] auto bus() const -> core::machine_services&
  {
    return core::machine_internals::services(*f.target);
  }

  void run_to(std::uint64_t ps) const
  {
    REQUIRE(
        f.run_to_stop(
             {.max_instructions = popcorn::icount{100'000'000}, .until_time = popcorn::vtime{ps}})
            .reason
        == popcorn::stop_reason::time);
  }

  void run_cycles(std::uint64_t first, std::uint64_t cycles) const
  {
    run_to(first + cycles_ps(cycles, reset_hclk_hz));
  }

  void finish() const
  {
    f.run_for(2'000'000'000);
  }

  [[nodiscard]] auto read(std::uint32_t offset) const -> std::uint32_t
  {
    auto const value = f.target->mem().read(base + offset, 4);
    REQUIRE(value.has_value());
    return *value;
  }

  void write(std::uint32_t offset, std::uint32_t value) const
  {
    auto const done = f.target->mem().write(base + offset, 4, value);
    REQUIRE(done.has_value());
  }

  void pulse_reset() const
  {
    popcorn::testing::rcc_reset_pulse(f, "RCC_AHB1RSTR", "DMA2DRST");
  }

  stm32_fixture                 f;
  std::vector<core::log_record> logged;
  core::hook_handle             sink =
      f.target->add_log_sink([this](core::log_record const& record) { logged.push_back(record); });
};

struct input
{
  std::uint32_t cm      = argb8888;
  std::uint32_t am      = 0;
  std::uint32_t alpha   = 0;
  bool          rbs     = false;
  bool          ai      = false;
  std::uint32_t color   = 0;
  std::uint32_t address = 0;
  std::uint32_t offset  = 0;
};

struct scene
{
  std::uint32_t mode        = mode_blend;
  bool          bytes       = false;
  std::uint32_t pixels      = 7;
  std::uint32_t lines       = 5;
  std::uint32_t watermark   = 1;
  input         fg          = {.address = fg_at};
  input         bg          = {.address = bg_at};
  std::uint32_t out_cm      = argb8888;
  bool          out_rbs     = false;
  bool          out_ai      = false;
  bool          swap        = false;
  std::uint32_t out_address = out_at;
  std::uint32_t out_offset  = 0;
};

constexpr auto fetches_fg(std::uint32_t m) -> bool
{
  return m == mode_copy or m == mode_convert or m == mode_blend or m == mode_fixed_bg;
}

constexpr auto fetches_bg(std::uint32_t m) -> bool
{
  return m == mode_blend or m == mode_fixed_fg;
}

constexpr auto pfc_word(input const& l) -> std::uint32_t
{
  return (l.alpha << 24) | (l.rbs ? 1u << 21 : 0u) | (l.ai ? 1u << 20 : 0u) | (l.am << 16) | l.cm;
}

constexpr auto control_of(scene const& s) -> std::uint32_t
{
  return mode(s.mode) | (s.bytes ? byte_offset : 0u);
}

void program(rig const& r, scene const& s)
{
  r.write(cr, control_of(s));
  r.write(nlr, (s.pixels << 16) | s.lines);
  r.write(lwr, s.watermark);
  r.write(fgpfccr, pfc_word(s.fg));
  r.write(fgcolr, s.fg.color);
  r.write(fgmar, s.fg.address);
  r.write(fgor, s.fg.offset);
  r.write(bgpfccr, pfc_word(s.bg));
  r.write(bgcolr, s.bg.color);
  r.write(bgmar, s.bg.address);
  r.write(bgor, s.bg.offset);
  r.write(
      opfccr,
      (s.out_rbs ? 1u << 21 : 0u) | (s.out_ai ? 1u << 20 : 0u) | (s.swap ? 0x100u : 0u) | s.out_cm);
  r.write(omar, s.out_address);
  r.write(oor, s.out_offset);
}

void launch(rig const& r, scene const& s)
{
  program(r, s);
  r.write(cr, control_of(s) | start);
}

void expect_items(rig const& r, std::uint64_t first, std::span<std::uint64_t const> items)
{
  auto previous = std::uint64_t{0};
  auto index    = 0uz;
  for(auto const quarters : items)
  {
    CAPTURE(quarters);
    auto const due   = first + quarters_ps(quarters, reset_hclk_hz);
    auto const gap   = index == 0 ? 4 : quarters - previous;
    auto const taken = r.dues() != std::vector<std::uint64_t>{due};
    if(taken and gap < 4)
    {
      previous = quarters;
      ++index;
      continue;
    }
    REQUIRE(r.dues() == std::vector<std::uint64_t>{due});
    r.run_to(due);
    for(auto step = 0; step < 4 and r.dues() == std::vector<std::uint64_t>{due}; ++step)
    {
      r.run_to(r.f.now().ps + 1);
    }
    REQUIRE(r.dues() != std::vector<std::uint64_t>{due});
    previous = quarters;
    ++index;
  }
  CHECK(r.dues().empty());
}

auto pattern(std::size_t count, std::size_t phase) -> std::vector<std::byte>
{
  std::vector<std::byte> out(count);
  for(auto at = 0uz; at < count; ++at)
  {
    out[at] = static_cast<std::byte>(((at + phase) * 7 + 3 + phase * 41) & 0xFF);
  }
  return out;
}

auto initial_ram() -> std::vector<std::byte>
{
  std::vector<std::byte> ram(ram_size, std::byte{canary_byte});
  auto const             fg = pattern(source_span, 1);
  auto const             bg = pattern(source_span, 5);
  std::ranges::copy(fg, ram.begin() + (fg_at - ram_at));
  std::ranges::copy(bg, ram.begin() + (bg_at - ram_at));
  return ram;
}

auto swapped(std::vector<std::byte> bytes) -> std::vector<std::byte>
{
  for(auto at = 0uz; at + 1 < bytes.size(); at += 2)
  {
    std::swap(bytes[at], bytes[at + 1]);
  }
  return bytes;
}

auto bytes_of(std::initializer_list<unsigned> values) -> std::vector<std::byte>
{
  std::vector<std::byte> out;
  for(auto const value : values)
  {
    out.push_back(static_cast<std::byte>(value));
  }
  return out;
}

auto layer_of(input const& l) -> pix::layer
{
  return {
      .fmt   = static_cast<pix::in_format>(l.cm),
      .am    = static_cast<pix::alpha_mode>(l.am),
      .alpha = static_cast<std::uint8_t>(l.alpha),
      .rbs   = l.rbs,
      .ai    = l.ai,
      .color = l.color};
}

auto sink_of(scene const& s) -> pix::sink
{
  return {
      .fmt        = static_cast<pix::out_format>(s.out_cm),
      .rbs        = s.out_rbs,
      .ai         = s.out_ai,
      .swap_bytes = s.swap};
}

auto bits_of(std::uint32_t cm) -> std::uint32_t
{
  return pix::bits_per_pixel(static_cast<pix::in_format>(cm));
}

auto out_bits_of(scene const& s) -> std::uint32_t
{
  return pix::bits_per_pixel(static_cast<pix::out_format>(s.out_cm));
}

auto line_address(
    std::uint32_t address,
    std::uint32_t bits,
    scene const&  s,
    std::uint32_t offset,
    std::uint32_t line) -> std::uint32_t
{
  auto const row = (s.pixels * bits + 7) / 8;
  auto const gap = s.bytes ? offset : offset * bits / 8;
  return address + line * (row + gap);
}

auto fixed_of(input const& l) -> std::uint32_t
{
  auto const bytes =
      bytes_of({l.color & 0xFFu, (l.color >> 8) & 0xFFu, (l.color >> 16) & 0xFFu, 0xFFu});
  auto layer = layer_of(l);
  layer.fmt  = pix::in_format::argb8888;
  std::uint32_t pixel{};
  pix::decode_line(layer, bytes, 0, std::span{&pixel, 1});
  return pixel;
}

auto source_line(
    std::vector<std::byte> const& ram,
    input const&                  l,
    scene const&                  s,
    std::uint32_t                 line) -> std::vector<std::uint32_t>
{
  auto const                 bits = bits_of(l.cm);
  auto const                 at   = line_address(l.address, bits, s, l.offset, line) - ram_at;
  auto const                 size = (s.pixels * bits + 7) / 8;
  std::vector<std::uint32_t> px(s.pixels);
  pix::decode_line(layer_of(l), std::span{ram}.subspan(at, size), 0, px);
  return px;
}

auto line_pixels(std::vector<std::byte> const& ram, scene const& s, std::uint32_t line)
    -> std::vector<std::uint32_t>
{
  auto const fixed = [&](input const& l) {
    return std::vector<std::uint32_t>(s.pixels, fixed_of(l));
  };
  auto const fg = fetches_fg(s.mode) ? source_line(ram, s.fg, s, line) : fixed(s.fg);
  if(s.mode == mode_convert)
  {
    return fg;
  }
  auto const bg = fetches_bg(s.mode) ? source_line(ram, s.bg, s, line) : fixed(s.bg);
  std::vector<std::uint32_t> out(s.pixels);
  pix::blend_line(fg, bg, out);
  return out;
}

auto encoded_line(std::vector<std::uint32_t> const& px, scene const& s) -> std::vector<std::byte>
{
  std::vector<std::byte> out(s.pixels * out_bits_of(s) / 8);
  pix::encode_line(sink_of(s), px, out);
  return out;
}

void simulate(scene const& s, std::vector<std::byte>& ram)
{
  for(auto line = 0u; line < s.lines; ++line)
  {
    auto const out = encoded_line(line_pixels(ram, s, line), s);
    auto const at  = line_address(s.out_address, out_bits_of(s), s, s.out_offset, line) - ram_at;
    std::ranges::copy(out, ram.begin() + at);
  }
}

void simulate_whole(scene const& s, std::vector<std::byte>& ram)
{
  auto const source = ram;
  for(auto line = 0u; line < s.lines; ++line)
  {
    auto const out = encoded_line(line_pixels(source, s, line), s);
    auto const at  = line_address(s.out_address, out_bits_of(s), s, s.out_offset, line) - ram_at;
    std::ranges::copy(out, ram.begin() + at);
  }
}

auto prefix_image(
    std::vector<std::byte> const& before,
    scene const&                  s,
    std::uint32_t                 line,
    std::size_t                   bytes) -> std::vector<std::byte>
{
  auto full = before;
  simulate(s, full);
  auto out = before;
  for(auto k = 0u; k <= line and k < s.lines; ++k)
  {
    auto const at   = line_address(s.out_address, out_bits_of(s), s, s.out_offset, k) - ram_at;
    auto const size = k < line ? s.pixels * out_bits_of(s) / 8 : bytes;
    std::copy_n(full.begin() + at, size, out.begin() + at);
  }
  return out;
}

constexpr popcorn::bus_attrs secure_priv{.by = initiator::cpu, .secure = true, .privileged = true};

auto register_in(std::string_view unit, std::string const& name) -> std::uint32_t
{
  auto const& units = u575().peripherals;
  auto const  found = std::ranges::find(units, unit, &popcorn::peripheral_desc::name);
  REQUIRE(found != units.end());
  auto const* const reg = popcorn::find_register(*found, name);
  REQUIRE(reg != nullptr);
  return found->base + reg->offset;
}

auto tz_options() -> core::machine_options
{
  auto options   = options_of(false);
  options.raz_wi = stm32::raz_wi_map(u575());
  REQUIRE(stm32::configure_option_bytes(u575(), {.tzen = true}, options).has_value());
  return options;
}

void check_done(rig const& r)
{
  CHECK(r.read(isr) == done_flags);
  CHECK((r.read(cr) & start) == 0);
  CHECK(r.dues().empty());
  CHECK(r.logged.empty());
}

void check_scene(rig const& r, scene const& s)
{
  r.pulse_reset();
  auto ram = initial_ram();
  r.put(ram_at, ram);
  launch(r, s);
  r.finish();
  simulate(s, ram);
  check_done(r);
  CHECK(r.bytes_at(ram_at, ram_size) == ram);
}

void check_bytes(
    rig const&                    r,
    scene                         s,
    std::vector<std::byte> const& fg,
    std::vector<std::byte> const& bg,
    std::vector<std::byte> const& want)
{
  r.pulse_reset();
  s.fg.address  = fg_at;
  s.bg.address  = bg_at;
  s.out_address = out_at;
  std::vector<std::byte> canary(want.size(), std::byte{canary_byte});
  if(not fg.empty())
  {
    r.put(fg_at, fg);
  }
  if(not bg.empty())
  {
    r.put(bg_at, bg);
  }
  r.put(out_at, canary);
  launch(r, s);
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK(r.bytes_at(out_at, want.size()) == want);
}

auto at_alpha(std::uint32_t alpha, std::uint32_t rgb) -> std::vector<std::byte>
{
  return bytes_of({rgb & 0xFFu, (rgb >> 8) & 0xFFu, (rgb >> 16) & 0xFFu, alpha});
}

auto combined(std::vector<std::byte> a, std::vector<std::byte> const& b) -> std::vector<std::byte>
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}
}

TEST_CASE(
    "mode 1 converts every direct input format into every output format, offsets in their units")
{
  rig const r;
  for(auto const in : direct_inputs)
  {
    for(auto const out : all_outputs)
    {
      for(auto const in_bytes : {false, true})
      {
        CAPTURE(in);
        CAPTURE(out);
        CAPTURE(in_bytes);
        scene s{
            .mode   = mode_convert,
            .bytes  = in_bytes,
            .pixels = in == a4 ? 8u : 7u,
            .fg = {.cm = in, .color = opaque_color, .address = fg_at, .offset = in_bytes ? 3u : 2u},
            .out_cm     = out,
            .out_offset = in_bytes ? 6u : 5u
        };
        check_scene(r, s);
      }
    }
  }
}

TEST_CASE("mode 1 applies RBS, AI, AM and ALPHA of the input and RBS and AI of the output")
{
  rig const r;
  for(auto const in : {argb8888, rgb565, argb1555, a8})
  {
    for(auto const am : {0u, replace, multiply})
    {
      for(auto flags = 0u; flags < 16; ++flags)
      {
        CAPTURE(in);
        CAPTURE(am);
        CAPTURE(flags);
        scene s{
            .mode = mode_convert,
            .fg =
                {.cm      = in,
                     .am      = am,
                     .alpha   = 0x6B,
                     .rbs     = (flags & 1) != 0,
                     .ai      = (flags & 2) != 0,
                     .color   = opaque_color,
                     .address = fg_at},
            .out_cm  = in == rgb565 ? argb4444 : argb8888,
            .out_rbs = (flags & 4) != 0,
            .out_ai  = (flags & 8) != 0
        };
        check_scene(r, s);
      }
    }
  }
}

TEST_CASE("mode 1 writes the pixels RM0456 Table 164 gives, by hand")
{
  rig const  r;
  auto const pixel = at_alpha(0x11, 0x223344);
  check_bytes(
      r, {.mode = mode_convert, .pixels = 1, .lines = 1, .out_cm = rgb565}, pixel, {},
      bytes_of({0x88, 0x21}));
  check_bytes(
      r, {.mode = mode_convert, .pixels = 1, .lines = 1, .out_cm = argb4444}, pixel, {},
      bytes_of({0x34, 0x12}));
  check_bytes(
      r, {.mode = mode_convert, .pixels = 1, .lines = 1, .out_cm = rgb888}, pixel, {},
      bytes_of({0x44, 0x33, 0x22}));
  check_bytes(
      r, {.mode = mode_convert, .pixels = 1, .lines = 1, .out_cm = argb8888, .out_rbs = true},
      pixel, {}, bytes_of({0x22, 0x33, 0x44, 0x11}));
  check_bytes(
      r, {.mode = mode_convert, .pixels = 1, .lines = 1, .out_cm = argb8888, .out_ai = true}, pixel,
      {}, bytes_of({0x44, 0x33, 0x22, 0xEE}));
}

TEST_CASE("AM replaces or multiplies the alpha and AI inverts it, by hand, inferred product")
{
  rig const  r;
  auto const pixel = at_alpha(0x80, 0x102030);
  auto const run   = [&](input fg) {
    fg.address = fg_at;
    return scene{.mode = mode_convert, .pixels = 1, .lines = 1, .fg = fg};
  };
  check_bytes(r, run({.am = replace, .alpha = 0x40}), pixel, {}, at_alpha(0x40, 0x102030));
  check_bytes(r, run({.am = multiply, .alpha = 0x40}), pixel, {}, at_alpha(0x20, 0x102030));
  check_bytes(r, run({.ai = true}), pixel, {}, at_alpha(0x7F, 0x102030));
  check_bytes(r, run({.rbs = true}), pixel, {}, at_alpha(0x80, 0x302010));
  check_bytes(
      r, run({.am = replace, .alpha = 0x40, .ai = true}), pixel, {}, at_alpha(0xBF, 0x102030));
}

TEST_CASE("SB swaps the bytes two by two of the converted line, RGB565 and RGB888, Table 166")
{
  rig const  r;
  auto const first  = at_alpha(0x11, 0x223344);
  auto const second = at_alpha(0xFF, 0xAABBCC);
  auto const both   = combined(first, second);
  check_bytes(
      r, {.mode = mode_convert, .pixels = 2, .lines = 1, .out_cm = rgb565, .swap = true}, both, {},
      bytes_of({0x21, 0x88, 0xAD, 0xD9}));
  check_bytes(
      r, {.mode = mode_convert, .pixels = 2, .lines = 1, .out_cm = rgb565}, both, {},
      bytes_of({0x88, 0x21, 0xD9, 0xAD}));
  check_bytes(
      r, {.mode = mode_convert, .pixels = 2, .lines = 1, .out_cm = rgb888, .swap = true}, both, {},
      bytes_of({0x33, 0x44, 0xCC, 0x22, 0xAA, 0xBB}));
  for(auto const out : {rgb565, rgb888})
  {
    CAPTURE(out);
    check_scene(
        r, {
               .mode       = mode_convert,
               .pixels     = 6,
               .fg         = {.cm = rgb565, .address = fg_at},
               .out_cm     = out,
               .swap       = true,
               .out_offset = 2
    });
  }
}

TEST_CASE("mode 2 blends a foreground over a background of another format with mixed offsets")
{
  rig const r;
  struct row
  {
    std::uint32_t fg;
    std::uint32_t bg;
    std::uint32_t out;
  };
  for(auto const& entry : {
          row{argb8888, rgb565,   rgb565  },
          row{argb1555, argb4444, argb4444},
          row{rgb565,   argb8888, rgb888  },
          row{argb4444, argb1555, argb8888},
          row{a8,       rgb888,   argb1555},
  })
  {
    for(auto const in_bytes : {false, true})
    {
      CAPTURE(entry.fg);
      CAPTURE(entry.bg);
      CAPTURE(entry.out);
      CAPTURE(in_bytes);
      check_scene(
          r, {
                 .mode  = mode_blend,
                 .bytes = in_bytes,
                 .fg =
                     {.cm      = entry.fg,
                          .color   = opaque_color,
                          .address = fg_at,
                          .offset  = in_bytes ? 3u : 2u},
                 .bg         = {.cm = entry.bg, .address = bg_at, .offset = in_bytes ? 5u : 3u},
                 .out_cm     = entry.out,
                 .out_offset = in_bytes ? 7u : 4u
      });
    }
  }
}

TEST_CASE("mode 2 takes AM, ALPHA, RBS and AI of each layer on its own, inferred order")
{
  rig const r;
  for(auto const am : {0u, replace, multiply})
  {
    for(auto flags = 0u; flags < 16; ++flags)
    {
      CAPTURE(am);
      CAPTURE(flags);
      check_scene(
          r, {
                 .mode = mode_blend,
                 .fg =
                     {.cm      = argb4444,
                          .am      = am,
                          .alpha   = 0x90,
                          .rbs     = (flags & 1) != 0,
                          .ai      = (flags & 2) != 0,
                          .address = fg_at},
                 .bg =
                     {.cm      = argb1555,
                          .am      = replace,
                          .alpha   = 0xC4,
                          .rbs     = (flags & 4) != 0,
                          .ai      = (flags & 8) != 0,
                          .address = bg_at},
                 .out_cm = rgb565
      });
    }
  }
}

TEST_CASE(
    "mode 2 gives the output the blend equation of the six alpha pairs, by hand, the zero alpha "
    "pair 0x00FFFFFF measured on an STM32U575, inferred rounding")
{
  rig const r;
  struct pair
  {
    std::uint32_t fg;
    std::uint32_t bg;
    std::uint32_t alpha;
    std::uint32_t rgb;
  };
  for(auto const& entry : {
          pair{0,   0,   0x00, 0xFFFFFF},
          pair{0,   255, 0xFF, 0xABCDEF},
          pair{255, 0,   0xFF, 0x123456},
          pair{255, 255, 0xFF, 0x123456},
          pair{1,   254, 0xFF, 0xAACCEE},
          pair{254, 1,   0xFF, 0x123456},
  })
  {
    CAPTURE(entry.fg);
    CAPTURE(entry.bg);
    check_bytes(
        r, {.pixels = 1, .lines = 1}, at_alpha(entry.fg, 0x123456), at_alpha(entry.bg, 0xABCDEF),
        at_alpha(entry.alpha, entry.rgb));
  }
  check_bytes(
      r, {.pixels = 1, .lines = 1}, at_alpha(0x80, 0xFF0000), at_alpha(0xFF, 0x0000FF),
      bytes_of({0x7F, 0x00, 0x80, 0xFF}));
  check_bytes(
      r, {.pixels = 1, .lines = 1, .out_cm = rgb565}, at_alpha(0x80, 0xFF0000),
      at_alpha(0xFF, 0x0000FF), bytes_of({0x0F, 0x80}));
}

TEST_CASE("mode 4 blends a fixed foreground color over the background, mode 5 the mirror")
{
  rig const r;
  for(auto const fixed_fg : {true, false})
  {
    for(auto const am : {0u, replace, multiply})
    {
      for(auto flags = 0u; flags < 4; ++flags)
      {
        CAPTURE(fixed_fg);
        CAPTURE(am);
        CAPTURE(flags);
        input const fixed{
            .cm      = a8,
            .am      = am,
            .alpha   = 0x80,
            .rbs     = (flags & 1) != 0,
            .ai      = (flags & 2) != 0,
            .color   = opaque_color,
            .address = fixed_fg ? fg_at : bg_at};
        input const fetched{.cm = rgb565, .address = fixed_fg ? bg_at : fg_at};
        scene       s{
            .mode   = fixed_fg ? mode_fixed_fg : mode_fixed_bg,
            .fg     = fixed_fg ? fixed : fetched,
            .bg     = fixed_fg ? fetched : fixed,
            .out_cm = rgb565};
        check_scene(r, s);
        s.out_cm = argb8888;
        s.fg.cm  = fixed_fg ? s.fg.cm : argb4444;
        s.bg.cm  = fixed_fg ? argb1555 : s.bg.cm;
        check_scene(r, s);
      }
    }
  }
}

TEST_CASE("a fixed color with AM replace, an opaque alpha, RBS and AI blends as the equation gives")
{
  rig const  r;
  auto const fetched_opaque = at_alpha(0xFF, 0x0000FF);
  auto const fetched_half   = at_alpha(0x80, 0x0000FF);
  struct row
  {
    input                  fixed;
    std::vector<std::byte> fetched;
    std::vector<std::byte> want;
  };
  auto const fixed_color = [](input color) {
    color.cm    = a8;
    color.color = opaque_color;
    return color;
  };
  for(auto const& entry : {
          row{fixed_color({.am = replace, .alpha = 0x80}), fetched_opaque,
              bytes_of({0x9F, 0x40, 0x80, 0xFF})                                                             },
          row{fixed_color({}),                             fetched_opaque, bytes_of({0x40, 0x80, 0xFF, 0xFF})},
          row{fixed_color({.rbs = true}),                  fetched_opaque, bytes_of({0xFF, 0x80, 0x40, 0xFF})},
          row{fixed_color({.ai = true}),                   fetched_opaque, fetched_opaque                    },
  })
  {
    check_bytes(
        r,
        {
            .mode   = mode_fixed_fg,
            .pixels = 1,
            .lines  = 1,
            .fg     = entry.fixed,
            .bg     = {.cm = argb8888, .address = bg_at}
    },
        {}, entry.fetched, entry.want);
  }
  for(auto const& entry : {
          row{fixed_color({}),                             fetched_half, bytes_of({0x9F, 0x3F, 0x7F, 0xFF})},
          row{fixed_color({.rbs = true}),                  fetched_half, bytes_of({0xFF, 0x3F, 0x1F, 0xFF})},
          row{fixed_color({.ai = true}),                   fetched_half, fetched_half                      },
          row{fixed_color({.am = replace, .alpha = 0x80}), fetched_half,
              bytes_of({0xBF, 0x2A, 0x55, 0xC0})                                                           },
  })
  {
    check_bytes(
        r,
        {
            .mode   = mode_fixed_bg,
            .pixels = 1,
            .lines  = 1,
            .fg     = {.cm = argb8888, .address = fg_at},
            .bg     = entry.fixed
    },
        entry.fetched, {}, entry.want);
  }
}

TEST_CASE("the layer a fixed color mode does not fetch has no CM and is never read")
{
  rig const r;
  for(auto const cm : clut_inputs)
  {
    CAPTURE(cm);
    check_scene(
        r, {
               .mode   = mode_fixed_fg,
               .fg     = {.cm = cm, .color = opaque_color, .address = 0x200C'0100},
               .bg     = {.cm = rgb565, .address = bg_at},
               .out_cm = rgb565
    });
    check_scene(
        r, {
               .mode   = mode_fixed_bg,
               .fg     = {.cm = rgb565, .address = fg_at},
               .bg     = {.cm = cm, .color = opaque_color, .address = 0x200C'0100},
               .out_cm = rgb565
    });
    check_scene(
        r, {
               .mode   = mode_convert,
               .fg     = {.cm = rgb565, .address = fg_at      },
               .bg     = {.cm = cm,     .address = 0x200C'0100},
               .out_cm = rgb565
    });
  }
  r.pulse_reset();
  CHECK(r.logged.empty());
}

TEST_CASE(
    "a reserved AM on the fixed color layer of mode 4 or 5 is a configuration error, inferred")
{
  rig const r;
  for(auto const fixed_foreground : {true, false})
  {
    CAPTURE(fixed_foreground);
    scene s{
        .mode   = fixed_foreground ? mode_fixed_fg : mode_fixed_bg,
        .fg     = {.cm = rgb565, .address = fg_at},
        .bg     = {.cm = rgb565, .address = bg_at},
        .out_cm = rgb565
    };
    (fixed_foreground ? s.fg : s.bg) = {.cm = argb8888, .am = 3, .color = opaque_color};
    auto const before                = initial_ram();
    r.pulse_reset();
    r.put(ram_at, before);
    launch(r, s);
    CHECK(r.read(isr) == ceif);
    CHECK((r.read(cr) & start) == 0);
    CHECK(r.dues().empty());
    CHECK(r.bytes_at(ram_at, ram_size) == before);
    CHECK(r.logged.empty());
    (fixed_foreground ? s.fg : s.bg).am = replace;
    check_scene(r, s);
  }
  check_scene(
      r, {
             .mode   = mode_convert,
             .fg     = {.cm = rgb565, .address = fg_at},
             .bg     = {.cm = rgb565, .am = 3, .address = bg_at},
             .out_cm = rgb565
  });
}

TEST_CASE("a line stopped by SUSP reads the rest of its sources after the prefix, inferred")
{
  rig const r;
  for(auto const overlap : {false, true})
  {
    CAPTURE(overlap);
    scene const s{
        .mode        = mode_convert,
        .pixels      = 16,
        .lines       = 1,
        .fg          = {.cm = rgb565, .address = fg_at},
        .out_cm      = argb8888,
        .out_address = overlap ? fg_at : out_at
    };
    auto const before = initial_ram();
    r.pulse_reset();
    r.put(ram_at, before);
    auto const first = r.f.now().ps;
    launch(r, s);
    r.run_cycles(first, 8);
    r.write(cr, control_of(s) | suspend);
    r.write(cr, control_of(s));
    r.finish();
    check_done(r);
    auto whole = before;
    simulate(s, whole);
    auto want = whole;
    if(overlap)
    {
      auto const                 at = fg_at - ram_at;
      std::vector<std::uint32_t> pixels(16);
      pix::decode_line(layer_of(s.fg), std::span{before}.subspan(at, 32), 0, pixels);
      want = before;
      std::vector<std::byte> head(32);
      pix::encode_line(sink_of(s), std::span<std::uint32_t const>{pixels}.first(8), head);
      std::ranges::copy(head, want.begin() + at);
      std::vector<std::uint32_t> tail(8);
      pix::decode_line(layer_of(s.fg), std::span{want}.subspan(at + 16, 16), 0, tail);
      std::vector<std::byte> rest(32);
      pix::encode_line(sink_of(s), tail, rest);
      std::ranges::copy(rest, want.begin() + at + 32);
    }
    CHECK(r.bytes_at(ram_at, ram_size) == want);
    CHECK((want != whole) == overlap);
  }
}

TEST_CASE("an output in place of the background or the source is read before the line is written")
{
  rig const r;
  check_scene(
      r, {
             .mode        = mode_blend,
             .fg          = {.cm = argb8888, .address = fg_at },
             .bg          = {.cm = rgb565,   .address = out_at},
             .out_cm      = rgb565,
             .out_address = out_at
  });
  check_scene(
      r, {
             .mode        = mode_blend,
             .bytes       = true,
             .fg          = {.cm = argb4444, .address = out_at, .offset = 6},
             .bg          = {.cm = argb4444, .address = bg_at,  .offset = 2},
             .out_cm      = argb4444,
             .out_address = out_at,
             .out_offset  = 6
  });
  check_scene(
      r, {
             .mode        = mode_convert,
             .fg          = {.cm = argb8888, .rbs = true, .address = out_at},
             .out_cm      = argb8888,
             .out_address = out_at
  });
  check_scene(
      r,
      {
          .mode = mode_fixed_fg,
          .fg   = {.cm = a8, .am = replace, .alpha = 0x70, .color = opaque_color, .address = fg_at},
          .bg   = {.cm = argb8888, .address = out_at},
          .out_cm      = argb8888,
          .out_address = out_at
  });
}

TEST_CASE(
    "a shifted in-place conversion reads each line after the writes of the earlier lines, inferred")
{
  rig const   r;
  scene const s{
      .mode        = mode_convert,
      .pixels      = 8,
      .lines       = 3,
      .fg          = {.cm = rgb565, .rbs = true, .address = fg_at},
      .out_cm      = rgb565,
      .out_address = fg_at + 8
  };
  auto ram   = initial_ram();
  auto whole = ram;
  simulate_whole(s, whole);
  simulate(s, ram);
  REQUIRE(ram != whole);
  r.pulse_reset();
  r.put(ram_at, initial_ram());
  launch(r, s);
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(ram_at, ram_size) == ram);
}

TEST_CASE(
    "mode 0 ignores RBS, AI, AM, the output CM and SB, SB measured on an STM32U575 for RGB565")
{
  rig const  r;
  auto const data = pattern(64, 3);
  REQUIRE(swapped(data) != data);
  for(auto const swap : {false, true})
  {
    CAPTURE(swap);
    r.pulse_reset();
    r.put(fg_at, data);
    r.put(out_at, std::vector<std::byte>(64, std::byte{canary_byte}));
    scene s{
        .mode   = mode_copy,
        .pixels = 8,
        .lines  = 2,
        .fg =
            {.cm      = argb8888,
                 .am      = replace,
                 .alpha   = 0x40,
                 .rbs     = true,
                 .ai      = true,
                 .address = fg_at},
        .out_cm  = argb4444,
        .out_rbs = true,
        .out_ai  = true,
        .swap    = swap
    };
    launch(r, s);
    r.finish();
    check_done(r);
    CHECK(r.bytes_at(out_at, 64) == data);
  }
}

TEST_CASE(
    "the bursts of a transfer take the words of every fetched layer plus the output "
    "words, inferred")
{
  struct row
  {
    scene                      s;
    std::vector<std::uint64_t> items;
  };
  rig const r;
  for(auto const& entry : {
          row{{.mode   = mode_blend,
               .pixels = 16,
               .lines  = 3,
               .fg     = {.cm = argb8888, .address = fg_at},
               .bg     = {.cm = rgb565, .address = bg_at},
               .out_cm = rgb565},
              {168, 380, 388, 600, 608, 712}          },
          row{{.mode   = mode_fixed_fg,
               .pixels = 16,
               .lines  = 3,
               .fg     = {.cm = a8, .color = opaque_color, .address = fg_at},
               .bg     = {.cm = rgb565, .address = bg_at},
               .out_cm = rgb565},
              {56, 164, 268, 272, 376}                },
          row{{.mode   = mode_fixed_bg,
               .pixels = 8,
               .lines  = 2,
               .fg     = {.cm = rgb888, .address = fg_at},
               .bg     = {.cm = a8, .color = opaque_color, .address = bg_at},
               .out_cm = argb8888},
              {42, 136, 240}                          },
          row{{.mode   = mode_convert,
               .pixels = 16,
               .lines  = 4,
               .fg     = {.cm = rgb565, .address = fg_at},
               .out_cm = argb8888},
              {108, 268, 320, 428, 480, 588, 640, 692}},
          row{{.mode   = mode_convert,
               .pixels = 16,
               .lines  = 2,
               .fg     = {.cm = a4, .address = fg_at},
               .out_cm = rgb565},
              {14, 80, 184}                           },
          row{{.mode   = mode_blend,
               .pixels = 8,
               .lines  = 2,
               .fg     = {.cm = argb8888, .address = fg_at},
               .bg     = {.cm = argb8888, .address = bg_at},
               .out_cm = argb8888},
              {112, 276, 324, 380}                    },
  })
  {
    CAPTURE(entry.s.mode);
    r.pulse_reset();
    r.put(ram_at, initial_ram());
    auto const first = r.f.now().ps;
    launch(r, entry.s);
    expect_items(r, first, entry.items);
    check_done(r);
  }
}

TEST_CASE("the blend burst times follow the dead time of AMTCR and the variant burst constants")
{
  auto options = options_of(false);
  options.models.insert_or_assign("DMA2D", stm32::dma2d_factory({.burst = {.bus_latency = 60}}));
  rig const   r{std::move(options)};
  scene const s{
      .mode   = mode_blend,
      .pixels = 16,
      .lines  = 2,
      .fg     = {.cm = argb8888, .address = fg_at},
      .bg     = {.cm = rgb565,   .address = bg_at},
      .out_cm = rgb565
  };
  r.put(ram_at, initial_ram());
  r.write(amtcr, 1u | (3u << 8));
  auto const first = r.f.now().ps;
  launch(r, s);
  constexpr std::array<std::uint64_t, 4> items{456, 772, 1060, 1268};
  expect_items(r, first, items);
  check_done(r);
}

TEST_CASE("ABORT in a blend writes the bursts begun and nothing more, inferred")
{
  rig const   r;
  scene const s{
      .mode   = mode_blend,
      .pixels = 16,
      .lines  = 2,
      .fg     = {.cm = argb8888, .address = fg_at},
      .bg     = {.cm = rgb565,   .address = bg_at},
      .out_cm = rgb565
  };
  struct row
  {
    std::uint32_t cycles;
    std::uint32_t lines_written;
  };
  for(auto const& entry : {
          row{0,   0},
          row{1,   0},
          row{41,  0},
          row{42,  1},
          row{96,  1},
          row{97,  2},
          row{100, 2}
  })
  {
    auto const cycles = entry.cycles;
    CAPTURE(cycles);
    r.pulse_reset();
    auto const before = initial_ram();
    r.put(ram_at, before);
    auto const first = r.f.now().ps;
    launch(r, s);
    if(cycles != 0)
    {
      r.run_cycles(first, cycles);
    }
    r.write(cr, control_of(s) | abort_bit);
    auto const want = prefix_image(before, s, entry.lines_written, 0);
    CHECK(r.bytes_at(ram_at, ram_size) == want);
    CHECK(r.read(cr) == control_of(s));
    CHECK(r.read(isr) == (cycles >= 95 ? twif : 0u));
    CHECK(r.dues().empty());
    r.finish();
    CHECK(r.bytes_at(ram_at, ram_size) == want);
  }
}

TEST_CASE("a stop under SB writes the burst begun byte-wise and a resumed line is the whole line")
{
  rig const   r;
  scene const s{
      .mode   = mode_convert,
      .pixels = 8,
      .lines  = 1,
      .fg     = {.cm = argb8888, .address = fg_at},
      .out_cm = rgb888,
      .swap   = true
  };
  auto const before = initial_ram();
  for(auto const cycles : {17u, 18u, 19u, 20u})
  {
    CAPTURE(cycles);
    r.pulse_reset();
    r.put(ram_at, before);
    auto const first = r.f.now().ps;
    launch(r, s);
    r.run_cycles(first, cycles);
    r.write(cr, control_of(s) | abort_bit);
    CHECK(r.bytes_at(ram_at, ram_size) == prefix_image(before, s, 0, cycles >= 19 ? 24 : 0));
  }
  r.pulse_reset();
  r.put(ram_at, before);
  auto const first = r.f.now().ps;
  launch(r, s);
  r.run_cycles(first, 19);
  r.write(cr, control_of(s) | suspend);
  r.write(cr, control_of(s));
  r.finish();
  auto whole = before;
  simulate(s, whole);
  check_done(r);
  CHECK(r.bytes_at(ram_at, ram_size) == whole);
}

TEST_CASE("a resumed line over a 4-bit source continues at the odd nibble, inferred stop")
{
  rig const   r;
  scene const s{
      .mode   = mode_convert,
      .pixels = 32,
      .lines  = 1,
      .fg     = {.cm = a4, .color = opaque_color, .address = fg_at},
      .out_cm = rgb888
  };
  auto before = initial_ram();
  for(auto at = 0u; at < 16; ++at)
  {
    before[fg_at - ram_at + at] =
        static_cast<std::byte>(((2 * at + 1) | ((2 * at + 2) << 4)) & 0xFF);
  }
  r.pulse_reset();
  r.put(ram_at, before);
  auto const first = r.f.now().ps;
  launch(r, s);
  r.run_cycles(first, 18);
  r.write(cr, control_of(s) | suspend);
  CHECK(r.bytes_at(ram_at, ram_size) == prefix_image(before, s, 0, 64));
  r.write(cr, control_of(s));
  r.finish();
  auto whole = before;
  simulate(s, whole);
  check_done(r);
  CHECK(r.bytes_at(ram_at, ram_size) == whole);
}

TEST_CASE(
    "a blend whose background line is unreadable ends in TEIF and writes nothing of that line")
{
  rig const   r;
  auto const  before = initial_ram();
  scene const s{
      .mode   = mode_blend,
      .pixels = 8,
      .lines  = 3,
      .fg     = {.cm = argb8888, .address = fg_at      },
      .bg     = {.cm = rgb565,   .address = 0x200B'FFF8},
      .out_cm = rgb565
  };
  r.pulse_reset();
  r.put(ram_at, before);
  launch(r, s);
  r.finish();
  CHECK(r.read(isr) == teif);
  CHECK((r.read(cr) & start) == 0);
  CHECK(r.dues().empty());
  CHECK(r.bytes_at(ram_at, ram_size) == before);

  auto first_line       = s;
  first_line.lines      = 1;
  first_line.bg.address = bg_at;
  auto mirror           = before;
  simulate(first_line, mirror);
  auto const lead = std::vector<std::byte>(
      before.begin() + (bg_at - ram_at), before.begin() + (bg_at - ram_at) + 16);
  auto const next = pattern(8, 2);
  r.pulse_reset();
  r.put(ram_at, before);
  r.put(0x200B'FFE8, combined(lead, next));
  auto edge       = s;
  edge.bg.address = 0x200B'FFE8;
  launch(r, edge);
  r.finish();
  CHECK(r.read(isr) == (teif | twif));
  auto const out = r.bytes_at(ram_at, ram_size);
  CHECK(out == mirror);
}

TEST_CASE("a blend that leaves the 32-bit space ends in TEIF before any access")
{
  rig const  r;
  auto const before = initial_ram();
  r.pulse_reset();
  r.put(ram_at, before);
  launch(
      r, {
             .mode   = mode_blend,
             .pixels = 16,
             .lines  = 1,
             .fg     = {.cm = argb8888, .address = 0xFFFF'FFF0},
             .bg     = {.cm = rgb565,   .address = bg_at      },
             .out_cm = rgb565
  });
  r.finish();
  CHECK(r.read(isr) == teif);
  CHECK(r.dues().empty());
  CHECK(r.bytes_at(ram_at, ram_size) == before);
}

TEST_CASE("a snapshot taken between two lines of a blend resumes into a fresh machine")
{
  rig const   r;
  scene const s{
      .mode   = mode_blend,
      .pixels = 16,
      .lines  = 4,
      .fg     = {.cm = argb8888, .address = fg_at},
      .bg     = {.cm = rgb565,   .address = bg_at},
      .out_cm = rgb565
  };
  r.pulse_reset();
  auto ram = initial_ram();
  r.put(ram_at, ram);
  auto const first = r.f.now().ps;
  launch(r, s);
  r.run_cycles(first, 100);
  auto const saved = r.f.target->snapshot();

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(dues_of(other) == std::vector<std::uint64_t>{first + quarters_ps(600, reset_hclk_hz)});
  other.run_for(2'000'000'000);
  simulate(s, ram);
  std::vector<std::byte> out(ram_size);
  REQUIRE(other.target->mem().read_block(ram_at, out).has_value());
  CHECK(out == ram);
  auto const flags = other.target->mem().read(base + isr, 4);
  REQUIRE(flags.has_value());
  CHECK(*flags == done_flags);
}

namespace
{
void run_frame(
    rig const&       r,
    scene const&     s,
    std::string_view label,
    std::uint64_t    first_item,
    std::uint64_t    end)
{
  auto const row_pixels = s.pixels;
  auto const rows       = s.lines;
  r.put(s.bg.address, pattern(row_pixels * rows * 2, 9));
  r.put(s.fg.address, pattern(row_pixels * rows * 4, 3));
  std::vector<std::pair<std::uint32_t, std::vector<std::byte>>> expected;
  for(auto const line : {0u, 1u, rows / 2 - 1, rows - 2, rows - 1})
  {
    auto const fg_line = r.bytes_at(s.fg.address + line * row_pixels * 4, row_pixels * 4);
    auto const bg_line = r.bytes_at(s.bg.address + line * row_pixels * 2, row_pixels * 2);
    std::vector<std::uint32_t> fg(row_pixels);
    std::vector<std::uint32_t> bg(row_pixels);
    std::vector<std::uint32_t> mixed(row_pixels);
    pix::decode_line(layer_of(s.fg), fg_line, 0, fg);
    pix::decode_line(layer_of(s.bg), bg_line, 0, bg);
    pix::blend_line(fg, bg, mixed);
    expected.emplace_back(s.out_address + line * row_pixels * 2, encoded_line(mixed, s));
  }
  auto const first = r.f.now().ps;
  launch(r, s);
  REQUIRE(r.dues() == std::vector<std::uint64_t>{first + quarters_ps(first_item, reset_hclk_hz)});
  auto const begin = std::chrono::steady_clock::now();
  r.run_to(first + quarters_ps(end, reset_hclk_hz) - cycles_ps(1, reset_hclk_hz));
  CHECK(r.read(isr) == twif);
  CHECK((r.read(cr) & start) != 0);
  r.run_to(first + quarters_ps(end, reset_hclk_hz) + cycles_ps(1, reset_hclk_hz));
  auto const wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  MESSAGE(std::format("{}: {} quarter cycles, wall {:.0f} us", label, end, wall * 1e6));
  check_done(r);
  for(auto const& [at, bytes] : expected)
  {
    CAPTURE(at);
    CHECK(r.bytes_at(at, bytes.size()) == bytes);
  }
}

void open_every_sram_block(rig const& r)
{
  popcorn::testing::enable_clocks(
      *r.f.target, {
                       {"AHB1ENR", "GTZC1EN"},
                       {"AHB1ENR", "DMA2DEN"}
  });
  for(auto const* const unit : {"GTZC1_MPCBB1", "GTZC1_MPCBB2", "GTZC1_MPCBB3"})
  {
    for(auto word = 0u; word < 52; ++word)
    {
      for(auto const* const kind : {"SECCFGR", "PRIVCFGR"})
      {
        auto const at = register_in(unit, std::format("{}{}", kind, word));
        REQUIRE(r.bus().write(at, 4, 0, secure_priv).has_value());
      }
    }
  }
}
}

TEST_CASE("a full frame blend of 800x480 runs 480 lines in 24000 bursts, wall time recorded")
{
  rig const r{false, u585()};
  run_frame(
      r,
      {
          .mode        = mode_blend,
          .pixels      = 800,
          .lines       = 480,
          .fg          = {.cm = argb8888, .address = 0x0804'0000},
          .bg          = {.cm = rgb565,   .address = 0x2000'0000},
          .out_cm      = rgb565,
          .out_address = 0x2000'0000
  },
      "800x480 ARGB8888 over RGB565 into RGB565, firewall off", 10948, 5'280'052);
}

TEST_CASE("a half frame blend of 400x240 gives the same lines with the SRAM firewall filtering")
{
  scene const s{
      .mode        = mode_blend,
      .pixels      = 400,
      .lines       = 240,
      .fg          = {.cm = argb8888, .address = 0x2000'0000},
      .bg          = {.cm = rgb565,   .address = 0x2006'0000},
      .out_cm      = rgb565,
      .out_address = 0x2006'0000
  };
  {
    rig const r;
    run_frame(r, s, "400x240 ARGB8888 over RGB565 into RGB565, firewall off", 5448, 1'320'052);
  }
  rig const r{tz_options()};
  open_every_sram_block(r);
  run_frame(r, s, "400x240 ARGB8888 over RGB565 into RGB565, firewall on", 5448, 1'320'052);
}

TEST_CASE("with the reset LW 0 a format conversion and a blend never set TWIF")
{
  for(auto const mode : {mode_convert, mode_blend})
  {
    CAPTURE(mode);
    rig const r;
    r.put(ram_at, initial_ram());
    launch(r, {.mode = mode, .watermark = 0});
    r.finish();
    CHECK(r.read(isr) == tcif);
    CHECK((r.read(cr) & start) == 0);
    CHECK(r.dues().empty());
  }
}

TEST_CASE(
    "an output alpha of 0 gives 0x00FFFFFF in a mixed line of mode 2 and in mode 4 with AI, "
    "measured on an STM32U575")
{
  rig const  r;
  auto const foreground = combined(
      combined(at_alpha(0, 0x123456), at_alpha(0, 0x234567)),
      combined(at_alpha(0xFF, 0x345678), at_alpha(0xFF, 0x456789)));
  auto const background = combined(
      combined(at_alpha(0, 0x0A0B0C), at_alpha(0xFF, 0x1A1B1C)),
      combined(at_alpha(0, 0x2A2B2C), at_alpha(0xFF, 0x3A3B3C)));
  check_bytes(
      r, {.pixels = 4, .lines = 1}, foreground, background,
      combined(
          combined(at_alpha(0, 0xFFFFFF), at_alpha(0xFF, 0x1A1B1C)),
          combined(at_alpha(0xFF, 0x345678), at_alpha(0xFF, 0x456789))));
  check_bytes(
      r,
      {
          .mode   = mode_fixed_fg,
          .pixels = 2,
          .lines  = 1,
          .fg     = {.cm = a8, .ai = true, .color = opaque_color},
          .bg     = {.cm = argb8888, .address = bg_at}
  },
      {}, combined(at_alpha(0, 0x0A0B0C), at_alpha(0xFF, 0x1A1B1C)),
      combined(at_alpha(0, 0xFFFFFF), at_alpha(0xFF, 0x1A1B1C)));
}
