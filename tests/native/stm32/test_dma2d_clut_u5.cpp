#include "../../../native/src/core/machine_impl.hpp"
#include "../../../native/src/periph/stm32/dma2d_engine.hpp"
#include "../../../native/src/periph/stm32/dma2d_rows.hpp"
#include "../../../native/src/periph/stm32/model_base.hpp"
#include "../support/inert_model.hpp"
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
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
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

constexpr std::uint32_t base = 0x4002'B000;

constexpr std::uint32_t cr      = 0x00;
constexpr std::uint32_t isr     = 0x04;
constexpr std::uint32_t ifcr    = 0x08;
constexpr std::uint32_t fgmar   = 0x0C;
constexpr std::uint32_t fgor    = 0x10;
constexpr std::uint32_t bgmar   = 0x14;
constexpr std::uint32_t bgor    = 0x18;
constexpr std::uint32_t fgpfccr = 0x1C;
constexpr std::uint32_t fgcolr  = 0x20;
constexpr std::uint32_t bgpfccr = 0x24;
constexpr std::uint32_t bgcolr  = 0x28;
constexpr std::uint32_t fgcmar  = 0x2C;
constexpr std::uint32_t bgcmar  = 0x30;
constexpr std::uint32_t opfccr  = 0x34;
constexpr std::uint32_t ocolr   = 0x38;
constexpr std::uint32_t omar    = 0x3C;
constexpr std::uint32_t oor     = 0x40;
constexpr std::uint32_t nlr     = 0x44;
constexpr std::uint32_t lwr     = 0x48;
constexpr std::uint32_t amtcr   = 0x4C;
constexpr std::uint32_t fgclut  = 0x400;
constexpr std::uint32_t bgclut  = 0x800;

constexpr std::uint32_t start      = 1u << 0;
constexpr std::uint32_t suspend    = 1u << 1;
constexpr std::uint32_t abort_bit  = 1u << 2;
constexpr std::uint32_t teif       = 1u << 0;
constexpr std::uint32_t tcif       = 1u << 1;
constexpr std::uint32_t twif       = 1u << 2;
constexpr std::uint32_t caeif      = 1u << 3;
constexpr std::uint32_t ctcif      = 1u << 4;
constexpr std::uint32_t ceif       = 1u << 5;
constexpr std::uint32_t done_flags = tcif | twif;
constexpr std::uint32_t all_flags  = 0x3F;
constexpr std::uint32_t clut_start = 1u << 5;
constexpr std::uint32_t clut_rgb   = 1u << 4;

constexpr std::uint32_t argb8888 = 0;
constexpr std::uint32_t rgb888   = 1;
constexpr std::uint32_t rgb565   = 2;
constexpr std::uint32_t l8       = 5;
constexpr std::uint32_t al44     = 6;
constexpr std::uint32_t al88     = 7;
constexpr std::uint32_t l4       = 8;

constexpr std::uint32_t mode_convert  = 1;
constexpr std::uint32_t mode_blend    = 2;
constexpr std::uint32_t mode_fill     = 3;
constexpr std::uint32_t mode_fixed_fg = 4;
constexpr std::uint32_t mode_fixed_bg = 5;
constexpr std::uint32_t replace       = 1;
constexpr std::uint32_t multiply      = 2;

constexpr std::uint64_t reset_hclk_hz = 4'000'000;
constexpr std::uint64_t ps_per_s      = 1'000'000'000'000;
constexpr std::uint32_t hclk_div2     = 0b1000;
constexpr std::uint32_t hclk_div4     = 0b1001;
constexpr std::uint32_t ram_at        = 0x2000'0000;
constexpr std::uint32_t ram_size      = 0x8000;
constexpr std::uint32_t sram_end      = 0x200C'0000;
constexpr std::uint32_t table_at      = 0x2000'1000;
constexpr std::uint32_t fg_at         = 0x2000'2000;
constexpr std::uint32_t bg_at         = 0x2000'3000;
constexpr std::uint32_t out_at        = 0x2000'4000;
constexpr std::uint32_t opaque_color  = 0x00FF'8040;
constexpr std::uint8_t  canary_byte   = 0xA5;

constexpr auto mode(std::uint32_t value) -> std::uint32_t
{
  return value << 16;
}

constexpr auto enable_of(std::uint32_t flag) -> std::uint32_t
{
  return flag << 8;
}

constexpr auto cycles_ps(std::uint64_t count, std::uint64_t hz) -> std::uint64_t
{
  return (count * ps_per_s + hz - 1) / hz;
}

constexpr auto marker(unsigned bank, std::uint32_t index) -> std::uint32_t
{
  return 0xC0DE'0000u | (bank << 12) | index;
}

constexpr auto bank_base(unsigned bank) -> std::uint32_t
{
  return bank == 0 ? fgclut : bgclut;
}

constexpr auto load_word(std::uint32_t entries, bool rgb) -> std::uint32_t
{
  return ((entries - 1) << 8) | (rgb ? clut_rgb : 0u) | clut_start;
}

constexpr auto load_cycles(std::uint32_t entries, bool rgb) -> std::uint64_t
{
  return rgb ? (std::uint64_t{entries} * 3 + 3) / 4 : entries;
}

constexpr auto table_address(bool rgb) -> std::uint32_t
{
  return table_at + (rgb ? 1u : 0u);
}

using clut_array = std::array<std::uint32_t, 256>;

const clut_array no_clut{};

auto options_of(bool strict) -> core::machine_options
{
  auto options               = popcorn::testing::stm32_options();
  options.strict_peripherals = strict;
  return options;
}

auto options_with(stm32::dma2d_variant variant) -> core::machine_options
{
  auto options = options_of(false);
  options.models.insert_or_assign("DMA2D", stm32::dma2d_factory(variant));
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

class clock_probe final : public popcorn::testing::inert_model
{
public:
  explicit clock_probe(popcorn::periph::model_context& ctx) : clock{&ctx.clock}
  {}

  core::clock* clock;
};

auto probe_options() -> core::machine_options
{
  auto options          = options_of(false);
  options.models["CRC"] = [](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&)
      -> std::shared_ptr<popcorn::periph::model> { return std::make_shared<clock_probe>(ctx); };
  return options;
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

  [[nodiscard]] auto
      cpu_read(std::uint32_t offset, std::uint8_t size, initiator by = initiator::cpu) const
  {
    return bus().read(base + offset, size, by);
  }

  void cpu_write(
      std::uint32_t offset,
      std::uint8_t  size,
      std::uint32_t value,
      initiator     by = initiator::cpu) const
  {
    auto const done = bus().write(base + offset, size, value, by);
    REQUIRE(done.has_value());
  }

  void clock() const
  {
    popcorn::testing::enable_clocks(
        *f.target, {
                       {"AHB1ENR", "DMA2DEN"}
    });
  }

  void pulse_reset() const
  {
    popcorn::testing::rcc_reset_pulse(f, "RCC_AHB1RSTR", "DMA2DRST");
  }

  void set_rcc(std::string_view reg, std::string_view name, std::uint32_t value) const
  {
    auto const& desc  = f.target->peripheral("RCC").description();
    auto const* found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    auto const bits = std::ranges::find(found->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != found->fields.end());
    auto const mask = ((std::uint32_t{1} << bits->width) - 1u) << bits->lsb;
    auto const at   = desc.base + found->offset;
    auto const old  = f.target->mem().read(at, 4);
    REQUIRE(old.has_value());
    REQUIRE(f.target->mem()
                .write(at, 4, (static_cast<std::uint32_t>(*old) & ~mask) | (value << bits->lsb))
                .has_value());
  }

  [[nodiscard]] auto line() const -> bool
  {
    auto const  saved  = f.target->snapshot();
    auto const& images = saved.data().peripherals;
    auto const  image =
        std::ranges::find(images, std::string{"DMA2D"}, &core::peripheral_image::peripheral);
    REQUIRE(image != images.end());
    REQUIRE(image->irq_levels.size() == 1);
    return image->irq_levels[0] != 0;
  }

  [[nodiscard]] auto clut(unsigned bank) const -> clut_array
  {
    clut_array out{};
    for(auto at = 0u; at < 256; ++at)
    {
      out[at] = read(bank_base(bank) + 4 * at);
    }
    return out;
  }

  void fill_clut(unsigned bank, clut_array const& words) const
  {
    for(auto at = 0u; at < 256; ++at)
    {
      write(bank_base(bank) + 4 * at, words[at]);
    }
  }

  void reset_cluts() const
  {
    pulse_reset();
    for(auto bank = 0u; bank < 2; ++bank)
    {
      clut_array words{};
      for(auto at = 0u; at < 256; ++at)
      {
        words[at] = marker(bank, at);
      }
      fill_clut(bank, words);
    }
  }

  stm32_fixture                 f;
  std::vector<core::log_record> logged;
  core::hook_handle             sink =
      f.target->add_log_sink([this](core::log_record const& record) { logged.push_back(record); });
};

auto table(std::uint32_t entries, bool rgb, unsigned phase) -> std::vector<std::byte>
{
  std::vector<std::byte> out(entries * (rgb ? 3u : 4u));
  for(auto at = 0uz; at < out.size(); ++at)
  {
    out[at] = static_cast<std::byte>((at * 37 + phase * 101 + 11) & 0xFF);
  }
  return out;
}

auto table_words(std::vector<std::byte> const& bytes, std::uint32_t entries, bool rgb)
    -> std::vector<std::uint32_t>
{
  auto const                 size = rgb ? 3u : 4u;
  std::vector<std::uint32_t> out;
  for(auto at = 0u; at < entries; ++at)
  {
    auto const lane = [&](unsigned byte) {
      return std::to_integer<std::uint32_t>(bytes[at * size + byte]);
    };
    out.push_back(lane(0) | (lane(1) << 8) | (lane(2) << 16) | ((rgb ? 0xFFu : lane(3)) << 24));
  }
  return out;
}

auto expected_clut(unsigned bank, std::vector<std::uint32_t> const& loaded) -> clut_array
{
  clut_array out{};
  for(auto at = 0u; at < 256; ++at)
  {
    out[at] = at < loaded.size() ? loaded[at] : marker(bank, at);
  }
  return out;
}

void begin_load(rig const& r, unsigned bank, std::uint32_t entries, bool rgb, std::uint32_t at = 0)
{
  r.write(bank == 0 ? fgcmar : bgcmar, at != 0 ? at : table_address(rgb));
  r.write(bank == 0 ? fgpfccr : bgpfccr, load_word(entries, rgb));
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

auto bytes_of(std::initializer_list<unsigned> values) -> std::vector<std::byte>
{
  std::vector<std::byte> out;
  for(auto const value : values)
  {
    out.push_back(static_cast<std::byte>(value));
  }
  return out;
}

struct input
{
  std::uint32_t cm      = argb8888;
  std::uint32_t am      = 0;
  std::uint32_t alpha   = 0;
  bool          rbs     = false;
  bool          ai      = false;
  std::uint32_t color   = 0;
  bool          ccm     = false;
  std::uint32_t address = 0;
};

struct scene
{
  std::uint32_t mode      = mode_convert;
  std::uint32_t pixels    = 16;
  std::uint32_t lines     = 3;
  std::uint32_t watermark = 1;
  input         fg        = {.address = fg_at};
  input         bg        = {.address = bg_at};
  std::uint32_t out_cm    = argb8888;
};

constexpr auto fetches_fg(std::uint32_t m) -> bool
{
  return m == mode_convert or m == mode_blend or m == mode_fixed_bg;
}

constexpr auto fetches_bg(std::uint32_t m) -> bool
{
  return m == mode_blend or m == mode_fixed_fg;
}

constexpr auto pfc_word(input const& l) -> std::uint32_t
{
  return (l.alpha << 24)
       | (l.rbs ? 1u << 21 : 0u)
       | (l.ai ? 1u << 20 : 0u)
       | (l.am << 16)
       | (l.ccm ? clut_rgb : 0u)
       | l.cm;
}

void program(rig const& r, scene const& s)
{
  r.write(cr, mode(s.mode));
  r.write(nlr, (s.pixels << 16) | s.lines);
  r.write(lwr, s.watermark);
  r.write(fgpfccr, pfc_word(s.fg));
  r.write(fgcolr, s.fg.color);
  r.write(fgmar, s.fg.address);
  r.write(fgor, 0);
  r.write(bgpfccr, pfc_word(s.bg));
  r.write(bgcolr, s.bg.color);
  r.write(bgmar, s.bg.address);
  r.write(bgor, 0);
  r.write(opfccr, s.out_cm);
  r.write(omar, out_at);
  r.write(oor, 0);
}

auto layer_of(input const& l, clut_array const& words) -> pix::layer
{
  return {
      .fmt         = static_cast<pix::in_format>(l.cm),
      .am          = static_cast<pix::alpha_mode>(l.am),
      .alpha       = static_cast<std::uint8_t>(l.alpha),
      .rbs         = l.rbs,
      .ai          = l.ai,
      .color       = l.color,
      .clut_rgb888 = l.ccm,
      .clut        = words};
}

auto bits_of(std::uint32_t cm) -> std::uint32_t
{
  return pix::bits_per_pixel(static_cast<pix::in_format>(cm));
}

auto fixed_of(input const& l) -> std::uint32_t
{
  auto const bytes =
      bytes_of({l.color & 0xFFu, (l.color >> 8) & 0xFFu, (l.color >> 16) & 0xFFu, 0xFFu});
  auto layer = layer_of(l, no_clut);
  layer.fmt  = pix::in_format::argb8888;
  std::uint32_t pixel{};
  pix::decode_line(layer, bytes, 0, std::span{&pixel, 1});
  return pixel;
}

auto source_line(
    std::vector<std::byte> const& ram,
    input const&                  l,
    clut_array const&             words,
    scene const&                  s,
    std::uint32_t                 line) -> std::vector<std::uint32_t>
{
  auto const                 size = (s.pixels * bits_of(l.cm) + 7) / 8;
  auto const                 at   = l.address + line * size - ram_at;
  std::vector<std::uint32_t> px(s.pixels);
  pix::decode_line(layer_of(l, words), std::span{ram}.subspan(at, size), 0, px);
  return px;
}

auto simulate(
    scene const&           s,
    std::vector<std::byte> ram,
    clut_array const&      fg_words,
    clut_array const&      bg_words) -> std::vector<std::byte>
{
  auto const out_bytes = s.pixels * pix::bits_per_pixel(static_cast<pix::out_format>(s.out_cm)) / 8;
  for(auto line = 0u; line < s.lines; ++line)
  {
    auto const fixed = [&](input const& l) {
      return std::vector<std::uint32_t>(s.pixels, fixed_of(l));
    };
    auto const fg = fetches_fg(s.mode) ? source_line(ram, s.fg, fg_words, s, line) : fixed(s.fg);
    std::vector<std::uint32_t> px = fg;
    if(s.mode != mode_convert)
    {
      auto const bg = fetches_bg(s.mode) ? source_line(ram, s.bg, bg_words, s, line) : fixed(s.bg);
      pix::blend_line(fg, bg, px);
    }
    std::vector<std::byte> encoded(out_bytes);
    pix::encode_line({.fmt = static_cast<pix::out_format>(s.out_cm)}, px, encoded);
    std::ranges::copy(encoded, ram.begin() + (out_at - ram_at) + line * out_bytes);
  }
  return ram;
}

auto initial_ram() -> std::vector<std::byte>
{
  std::vector<std::byte> ram(ram_size, std::byte{canary_byte});
  std::ranges::copy(pattern(0x400, 1), ram.begin() + (fg_at - ram_at));
  std::ranges::copy(pattern(0x400, 5), ram.begin() + (bg_at - ram_at));
  return ram;
}

struct bank_table
{
  std::uint32_t entries;
  bool          rgb;
};

void check_scene(
    rig const&        r,
    scene const&      s,
    bank_table const& fg_table,
    bank_table const& bg_table)
{
  r.reset_cluts();
  auto const fg_bytes = table(fg_table.entries, fg_table.rgb, 1);
  auto const bg_bytes = table(bg_table.entries, bg_table.rgb, 2);
  auto       ram      = initial_ram();
  std::ranges::copy(fg_bytes, ram.begin() + (table_at - ram_at));
  std::ranges::copy(bg_bytes, ram.begin() + (table_at + 0x400 - ram_at));
  r.put(ram_at, ram);
  r.write(fgcmar, table_at);
  r.write(fgpfccr, load_word(fg_table.entries, fg_table.rgb));
  r.finish();
  r.write(bgcmar, table_at + 0x400);
  r.write(bgpfccr, load_word(bg_table.entries, bg_table.rgb));
  r.finish();
  r.write(ifcr, all_flags);
  auto const fg_words = expected_clut(0, table_words(fg_bytes, fg_table.entries, fg_table.rgb));
  auto const bg_words = expected_clut(1, table_words(bg_bytes, bg_table.entries, bg_table.rgb));
  program(r, s);
  r.write(cr, mode(s.mode) | start);
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK((r.read(cr) & start) == 0);
  CHECK(r.dues().empty());
  CHECK(r.logged.empty());
  CHECK(r.bytes_at(ram_at, ram_size) == simulate(s, ram, fg_words, bg_words));
  CHECK(r.clut(0) == fg_words);
  CHECK(r.clut(1) == bg_words);
}

auto frame_words(std::uint32_t entries, bool rgb, unsigned phase) -> std::vector<std::uint32_t>
{
  return table_words(table(entries, rgb, phase), entries, rgb);
}
}

TEST_CASE("a CLUT loading stores CS + 1 entries of 4 or 3 bytes in its own bank and ends in CTCIF")
{
  rig const r;
  for(auto const rgb : {false, true})
  {
    for(auto const entries : {1u, 2u, 17u, 256u})
    {
      for(auto const bank : {0u, 1u})
      {
        CAPTURE(rgb);
        CAPTURE(entries);
        CAPTURE(bank);
        r.reset_cluts();
        auto const bytes = table(entries, rgb, 1);
        r.put(table_address(rgb), bytes);
        auto const first = r.f.now().ps;
        begin_load(r, bank, entries, rgb);
        auto const due = first + cycles_ps(load_cycles(entries, rgb), reset_hclk_hz);
        REQUIRE(r.dues() == std::vector<std::uint64_t>{due});
        r.run_to(due - cycles_ps(1, reset_hclk_hz));
        CHECK((r.read(bank == 0 ? fgpfccr : bgpfccr) & clut_start) != 0);
        CHECK(r.clut(bank) == expected_clut(bank, {}));
        CHECK(r.read(isr) == 0);
        r.run_to(due + cycles_ps(1, reset_hclk_hz));
        CHECK(r.read(isr) == ctcif);
        auto const word = r.read(bank == 0 ? fgpfccr : bgpfccr);
        CHECK(word == (((entries - 1) << 8) | (rgb ? clut_rgb : 0u)));
        auto const words = table_words(bytes, entries, rgb);
        CHECK(r.clut(bank) == expected_clut(bank, words));
        CHECK(r.clut(1 - bank) == expected_clut(1 - bank, {}));
        CHECK(r.read(bank_base(bank)) == words[0]);
        CHECK(r.dues().empty());
        CHECK(r.logged.empty());
      }
    }
  }
}

TEST_CASE("a 3-byte entry is blue first and stored with alpha 0xFF, inferred, a 4-byte entry as is")
{
  rig const r;
  r.reset_cluts();
  r.put(table_address(true), bytes_of({0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99}));
  begin_load(r, 0, 3, true);
  r.finish();
  CHECK(r.read(fgclut + 0) == 0xFF33'2211);
  CHECK(r.read(fgclut + 4) == 0xFF66'5544);
  CHECK(r.read(fgclut + 8) == 0xFF99'8877);
  CHECK(r.read(fgclut + 12) == marker(0, 3));
  r.put(table_address(false), bytes_of({0x01, 0x02, 0x03, 0x04, 0xF0, 0xF1, 0xF2, 0xF3}));
  begin_load(r, 1, 2, false);
  r.finish();
  CHECK(r.read(bgclut + 0) == 0x0403'0201);
  CHECK(r.read(bgclut + 4) == 0xF3F2'F1F0);
  CHECK(r.read(bgclut + 8) == marker(1, 2));
}

TEST_CASE("the loading time follows the variant constants and the dead time, inferred")
{
  rig const r{options_with({.cycles_per_word = 2, .line_overhead = 3, .start_latency = 5})};
  struct row
  {
    std::uint32_t entries;
    bool          rgb;
    std::uint32_t dead;
  };
  for(auto const& entry : {
          row{1,   false, 0},
          row{256, false, 0},
          row{5,   true,  0},
          row{256, true,  0},
          row{1,   false, 3},
          row{256, false, 3},
          row{5,   true,  3}
  })
  {
    CAPTURE(entry.entries);
    CAPTURE(entry.rgb);
    CAPTURE(entry.dead);
    r.reset_cluts();
    r.write(amtcr, entry.dead != 0 ? 1u | (entry.dead << 8) : 0u);
    auto const first = r.f.now().ps;
    begin_load(r, 0, entry.entries, entry.rgb);
    auto const words = load_cycles(entry.entries, entry.rgb);
    CHECK(
        r.dues()
        == std::vector<std::uint64_t>{
            first + cycles_ps(5 + words * (2 + entry.dead) + 3, reset_hclk_hz)});
    r.finish();
    CHECK(r.read(isr) == ctcif);
  }
}

TEST_CASE(
    "the loading cycles of 1 to 256 entries, 4 and 3 bytes, are the words of the table, inferred")
{
  rig const r;
  struct row
  {
    std::uint32_t entries;
    bool          rgb;
    std::uint64_t cycles;
  };
  for(auto const& entry : {
          row{1,   false, 1  },
          row{256, false, 256},
          row{1,   true,  1  },
          row{2,   true,  2  },
          row{3,   true,  3  },
          row{4,   true,  3  },
          row{5,   true,  4  },
          row{256, true,  192}
  })
  {
    CAPTURE(entry.entries);
    CAPTURE(entry.rgb);
    r.reset_cluts();
    auto const first = r.f.now().ps;
    begin_load(r, 0, entry.entries, entry.rgb);
    CHECK(r.dues() == std::vector<std::uint64_t>{first + cycles_ps(entry.cycles, reset_hclk_hz)});
    r.finish();
  }
}

TEST_CASE("an AHB prescaler change during a loading keeps the elapsed cycles, inferred")
{
  constexpr std::uint64_t half = reset_hclk_hz / 2;
  rig const               r;
  r.reset_cluts();
  r.put(table_at, table(256, false, 1));
  auto const first = r.f.now().ps;
  begin_load(r, 0, 256, false);
  r.run_cycles(first, 100);
  auto const slowed = r.f.now().ps;
  r.set_rcc("RCC_CFGR2", "HPRE", hclk_div2);
  REQUIRE(r.dues() == std::vector<std::uint64_t>{slowed + cycles_ps(156, half)});
  r.finish();
  CHECK(r.read(isr) == ctcif);
  CHECK(r.clut(0) == expected_clut(0, frame_words(256, false, 1)));
}

TEST_CASE("a loading started after an AHB prescaler change ends at the rate of its START, inferred")
{
  rig const r;
  r.put(table_at, table(256, false, 1));
  for(auto const& [prescaler, divider] : {
          std::pair{hclk_div2, 2u},
          std::pair{hclk_div4, 4u}
  })
  {
    CAPTURE(divider);
    r.reset_cluts();
    r.set_rcc("RCC_CFGR2", "HPRE", prescaler);
    auto const first = r.f.now().ps;
    begin_load(r, 0, 256, false);
    REQUIRE(
        r.dues() == std::vector<std::uint64_t>{first + cycles_ps(256, reset_hclk_hz / divider)});
    r.finish();
    CHECK(r.read(isr) == ctcif);
    r.write(ifcr, all_flags);
  }
}

TEST_CASE("CTCIE raises IRQ 118 when the loading ends and CTCIF clears through IFCR")
{
  rig const r;
  r.reset_cluts();
  r.write(cr, enable_of(ctcif));
  begin_load(r, 1, 4, false);
  CHECK_FALSE(r.line());
  r.finish();
  CHECK(r.read(isr) == ctcif);
  CHECK(r.line());
  r.write(ifcr, ctcif);
  CHECK_FALSE(r.line());
  r.write(cr, 0);
  begin_load(r, 0, 4, false);
  r.finish();
  CHECK(r.read(isr) == ctcif);
  CHECK_FALSE(r.line());
}

TEST_CASE("CS, CCM and both CMAR are held while a loading runs and free after it")
{
  rig const r;
  r.reset_cluts();
  begin_load(r, 0, 16, false);
  auto const word = r.read(fgpfccr);
  r.write(fgpfccr, load_word(256, true));
  CHECK(r.read(fgpfccr) == word);
  r.write(fgcmar, 0x2000'0040);
  r.write(bgcmar, 0x2000'0080);
  CHECK(r.read(fgcmar) == table_at);
  CHECK(r.read(bgcmar) == 0);
  r.finish();
  CHECK(r.read(isr) == ctcif);
  r.write(fgcmar, 0x2000'0040);
  r.write(fgpfccr, load_word(256, true) & ~clut_start);
  CHECK(r.read(fgcmar) == 0x2000'0040);
  CHECK(r.read(fgpfccr) == ((255u << 8) | clut_rgb));
}

TEST_CASE("a CLUT START that fails its check or meets a busy block loads nothing, inferred")
{
  rig const r;
  r.reset_cluts();
  r.put(table_at, table(8, false, 1));
  r.write(fgcmar, table_at + 2);
  r.write(fgpfccr, load_word(8, false));
  CHECK(r.read(isr) == ceif);
  CHECK((r.read(fgpfccr) & clut_start) == 0);
  CHECK(r.dues().empty());
  r.finish();
  CHECK(r.clut(0) == expected_clut(0, {}));
  r.write(ifcr, all_flags);

  r.write(ocolr, 0x1234'5678);
  r.write(nlr, (64u << 16) | 4);
  r.write(lwr, 1);
  r.write(omar, out_at);
  r.write(cr, mode(mode_fill) | start);
  auto const transfer = r.dues();
  REQUIRE(transfer.size() == 1);
  begin_load(r, 1, 8, false);
  CHECK((r.read(bgpfccr) & clut_start) == 0);
  CHECK(r.dues() == transfer);
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK(r.clut(1) == expected_clut(1, {}));
}

TEST_CASE(
    "a data START and a second CLUT START that meet a running loading leave it alone, inferred")
{
  rig const r;
  r.reset_cluts();
  r.put(table_at, table(256, false, 1));
  r.put(table_at + 0x400, table(256, false, 2));
  begin_load(r, 0, 256, false);
  auto const due = r.dues();
  REQUIRE(due.size() == 1);
  r.write(nlr, (4u << 16) | 1);
  r.write(omar, out_at);
  r.write(cr, mode(mode_fill) | start);
  CHECK((r.read(cr) & start) == 0);
  CHECK(r.dues() == due);
  r.write(bgcmar, table_at + 0x400);
  r.write(bgpfccr, load_word(256, false));
  CHECK((r.read(bgpfccr) & clut_start) == 0);
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  CHECK(r.dues() == due);
  CHECK(r.read(isr) == 0);
  r.finish();
  CHECK(r.read(isr) == ctcif);
  CHECK(r.clut(0) == expected_clut(0, frame_words(256, false, 1)));
  CHECK(r.clut(1) == expected_clut(1, {}));
}

TEST_CASE("L8, AL44, AL88 and L4 pixels read the entry of their layer's bank, by hand")
{
  rig const r;
  r.reset_cluts();
  r.write(fgclut + 4 * 3, 0xCC11'2233);
  r.write(fgclut + 4 * 0, 0x0A0B'0C0D);
  r.write(bgclut + 4 * 3, 0x5566'7788);
  auto const run = [&](scene const& s, std::vector<std::byte> const& source,
                       std::vector<std::byte> const& want) {
    r.write(ifcr, all_flags);
    r.put(fg_at, source);
    r.put(out_at, std::vector<std::byte>(want.size(), std::byte{canary_byte}));
    program(r, s);
    r.write(cr, mode(s.mode) | start);
    r.finish();
    CHECK(r.read(isr) == done_flags);
    CHECK(r.bytes_at(out_at, want.size()) == want);
  };
  run(
      {
          .pixels = 2, .lines = 1, .fg = {.cm = l8, .address = fg_at}
  },
      bytes_of({3, 0}), bytes_of({0x33, 0x22, 0x11, 0xCC, 0x0D, 0x0C, 0x0B, 0x0A}));
  run(
      {
          .pixels = 1, .lines = 1, .fg = {.cm = al88, .address = fg_at}
  },
      bytes_of({3, 0x77}), bytes_of({0x33, 0x22, 0x11, 0x77}));
  run(
      {
          .pixels = 2, .lines = 1, .fg = {.cm = al44, .address = fg_at}
  },
      bytes_of({0x93, 0x30}), bytes_of({0x33, 0x22, 0x11, 0x99, 0x0D, 0x0C, 0x0B, 0x33}));
  run(
      {
          .pixels = 2, .lines = 1, .fg = {.cm = l4, .address = fg_at}
  },
      bytes_of({0x30}), bytes_of({0x0D, 0x0C, 0x0B, 0x0A, 0x33, 0x22, 0x11, 0xCC}));
  r.put(bg_at, bytes_of({3}));
  run(
      {
          .mode   = mode_blend,
          .pixels = 1,
          .lines  = 1,
          .fg     = {.cm = argb8888, .address = fg_at},
          .bg     = {.cm = l8,       .address = bg_at}
  },
      bytes_of({0, 0, 0, 0}), bytes_of({0x88, 0x77, 0x66, 0x55}));
  CHECK(r.logged.empty());
}

TEST_CASE("each CLUT format converts through the CLUT it loaded to ARGB8888 and RGB565")
{
  rig const r;
  struct row
  {
    std::uint32_t cm;
    bank_table    clut;
  };
  for(auto const& entry : {
          row{l8,   {256, false}},
          row{al44, {16, true}  },
          row{al88, {256, true} },
          row{l4,   {16, false} }
  })
  {
    for(auto const out : {argb8888, rgb565})
    {
      CAPTURE(entry.cm);
      CAPTURE(out);
      check_scene(
          r,
          {
              .fg = {.cm = entry.cm, .ccm = entry.clut.rgb, .address = fg_at},
                .out_cm = out
      },
          entry.clut, {1, false});
    }
  }
}

TEST_CASE("an index above CS reads the entry as stored and a CPU-filled CLUT converts, inferred")
{
  rig const r;
  check_scene(
      r,
      {
          .pixels = 64, .lines = 4, .fg = {.cm = l8, .address = fg_at}
  },
      {17, false}, {1, false});
  check_scene(
      r,
      {
          .pixels = 64, .lines = 4, .fg = {.cm = al88, .ccm = true, .address = fg_at}
  },
      {3, true}, {1, false});

  r.reset_cluts();
  clut_array words{};
  for(auto at = 0u; at < 256; ++at)
  {
    words[at] = 0xFF00'0000u | (at * 0x010203u);
  }
  r.fill_clut(0, words);
  auto const ram = initial_ram();
  r.put(ram_at, ram);
  scene const s{
      .pixels = 64, .lines = 4, .fg = {.cm = l8, .address = fg_at},
              .out_cm = rgb565
  };
  program(r, s);
  r.write(cr, mode(s.mode) | start);
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK(r.bytes_at(ram_at, ram_size) == simulate(s, ram, words, {}));
}

TEST_CASE(
    "an L8 and an AL88 transfer after an RCC reset and a system reset read the retained CLUT "
    "words, measured on an STM32U575")
{
  for(auto const machine_reset : {false, true})
  {
    for(auto const format : {l8, al88})
    {
      CAPTURE(machine_reset);
      CAPTURE(format);
      rig const r;
      r.reset_cluts();
      clut_array words{};
      for(auto at = 0u; at < 256; ++at)
      {
        words[at] = marker(0, at);
      }
      if(machine_reset)
      {
        r.f.target->reset(popcorn::reset_kind::software);
        r.f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
      }
      else
      {
        r.pulse_reset();
      }
      auto const ram = initial_ram();
      r.put(ram_at, ram);
      scene const s{
          .pixels = 64, .lines = 4, .fg = {.cm = format, .address = fg_at},
                  .out_cm = rgb565
      };
      program(r, s);
      r.write(cr, mode(s.mode) | start);
      r.finish();
      CHECK(r.read(isr) == done_flags);
      CHECK(r.bytes_at(ram_at, ram_size) == simulate(s, ram, words, {}));
    }
  }
}

TEST_CASE("the foreground and the background use their own bank in every blend mode")
{
  rig const r;
  struct row
  {
    std::uint32_t mode;
    input         fg;
    input         bg;
    bank_table    fg_clut;
    bank_table    bg_clut;
  };
  for(auto const& entry : {
          row{mode_blend,
              {.cm = l8, .address = fg_at},
              {.cm = al44, .ccm = true, .address = bg_at},
              {256, false},
              {16, true}  },
          row{mode_blend,
              {.cm = al88, .address = fg_at},
              {.cm = l4, .address = bg_at},
              {256, false},
              {16, false} },
          row{mode_blend,
              {.cm = l4, .ccm = true, .address = fg_at},
              {.cm = l8, .ccm = true, .address = bg_at},
              {16, true},
              {256, true} },
          row{mode_fixed_fg,
              {.cm = argb8888, .am = replace, .alpha = 0x80, .color = opaque_color},
              {.cm = l8, .address = bg_at},
              {1, false},
              {256, false}},
          row{mode_fixed_bg,
              {.cm = al88, .address = fg_at},
              {.cm = argb8888, .color = opaque_color},
              {256, false},
              {1, false}  },
  })
  {
    CAPTURE(entry.mode);
    CAPTURE(entry.fg.cm);
    CAPTURE(entry.bg.cm);
    check_scene(
        r, {.mode = entry.mode, .fg = entry.fg, .bg = entry.bg, .out_cm = rgb565}, entry.fg_clut,
        entry.bg_clut);
  }
}

TEST_CASE("RBS, AI, AM and ALPHA apply to the CLUT entry at use and leave the stored words")
{
  rig const r;
  for(auto const rbs : {false, true})
  {
    for(auto const ai : {false, true})
    {
      for(auto const am : {0u, replace, multiply})
      {
        CAPTURE(rbs);
        CAPTURE(ai);
        CAPTURE(am);
        check_scene(
            r,
            {
                .fg =
                    {.cm = al88, .am = am, .alpha = 0x80, .rbs = rbs, .ai = ai, .address = fg_at}
        },
            {256, false}, {1, false});
      }
    }
  }
  check_scene(
      r,
      {
          .fg = {.cm = l8, .rbs = true, .ccm = true, .address = fg_at}
  },
      {256, true}, {1, false});
}

TEST_CASE(
    "an unreadable table ends in TEIF with the whole entries before the error stored, inferred")
{
  rig const r;
  struct row
  {
    bool          rgb;
    std::uint32_t at;
    std::uint32_t stored;
  };
  for(auto const bank : {0u, 1u})
  {
    for(auto const& entry : {
            row{false, sram_end - 12,    3},
            row{true,  sram_end - 10,    3},
            row{true,  sram_end - 9,     3},
            row{true,  sram_end - 11,    3},
            row{false, sram_end + 0x100, 0},
            row{true,  sram_end + 0x100, 0},
    })
    {
      CAPTURE(bank);
      CAPTURE(entry.rgb);
      CAPTURE(entry.at);
      r.reset_cluts();
      auto const bytes = table(5, entry.rgb, 3);
      if(entry.at < sram_end)
      {
        r.put(
            entry.at, std::vector<std::byte>(bytes.begin(), bytes.begin() + (sram_end - entry.at)));
      }
      begin_load(r, bank, 5, entry.rgb, entry.at);
      r.finish();
      CHECK(r.read(isr) == teif);
      CHECK((r.read(bank == 0 ? fgpfccr : bgpfccr) & clut_start) == 0);
      CHECK(r.dues().empty());
      auto const words = table_words(bytes, entry.stored, entry.rgb);
      CHECK(r.clut(bank) == expected_clut(bank, words));
      CHECK(r.clut(1 - bank) == expected_clut(1 - bank, {}));
    }
  }
}

TEST_CASE("a table that leaves the 32-bit space ends in TEIF and stores nothing, inferred")
{
  rig const r;
  for(auto const& [rgb, at] : {
          std::pair{false, 0xFFFF'FFF0u},
          std::pair{true,  0xFFFF'FFF9u}
  })
  {
    CAPTURE(rgb);
    r.reset_cluts();
    begin_load(r, 0, 5, rgb, at);
    r.finish();
    CHECK(r.read(isr) == teif);
    CHECK((r.read(fgpfccr) & clut_start) == 0);
    CHECK(r.clut(0) == expected_clut(0, {}));
    CHECK(r.dues().empty());
  }
}

TEST_CASE("a refused table read sets TEIF under CTCIE and raises the interrupt, no CTCIF")
{
  rig const r;
  r.reset_cluts();
  r.write(cr, enable_of(ctcif));
  begin_load(r, 0, 4, false, sram_end);
  r.finish();
  CHECK(r.read(isr) == teif);
  CHECK_FALSE(r.line());
  r.write(ifcr, all_flags);
  r.write(cr, enable_of(teif));
  begin_load(r, 0, 4, false, sram_end);
  r.finish();
  CHECK(r.line());
}

TEST_CASE("an access to the CLUT of a loading bank sets CAEIF, reads 0 and drops a write, inferred")
{
  for(auto const strict : {false, true})
  {
    for(auto const by : {initiator::cpu, initiator::dma})
    {
      for(auto const bank : {0u, 1u})
      {
        CAPTURE(strict);
        CAPTURE(by);
        CAPTURE(bank);
        rig const r{strict};
        r.clock();
        r.reset_cluts();
        r.put(table_at, table(256, false, 1));
        auto const own   = bank_base(bank);
        auto const other = bank_base(1 - bank);
        auto const first = r.f.now().ps;
        begin_load(r, bank, 256, false);
        r.run_cycles(first, 10);

        auto const value = r.cpu_read(own + 4 * 5, 4, by);
        REQUIRE(value.has_value());
        CHECK(*value == 0);
        CHECK(r.read(isr) == caeif);
        r.write(ifcr, caeif);
        r.cpu_write(own + 4 * 6, 4, 0x1234'5678, by);
        CHECK(r.read(own + 4 * 6) == marker(bank, 6));
        CHECK(r.read(isr) == caeif);
        r.write(ifcr, caeif);

        auto const free = r.cpu_read(other + 4 * 5, 4, by);
        REQUIRE(free.has_value());
        CHECK(*free == marker(1 - bank, 5));
        r.cpu_write(other + 4 * 7, 4, 0x1234'5678, by);
        CHECK(r.read(other + 4 * 7) == 0x1234'5678);
        CHECK(r.read(own + 4 * 5) == marker(bank, 5));
        CHECK(r.read(isr) == 0);

        r.finish();
        CHECK(r.read(isr) == ctcif);
        auto const served = r.cpu_read(own + 4 * 5, 4, by);
        REQUIRE(served.has_value());
        CHECK(*served == frame_words(256, false, 1)[5]);
        r.cpu_write(own + 4 * 6, 4, 0x8765'4321, by);
        CHECK(r.read(own + 4 * 6) == 0x8765'4321);
        CHECK(r.read(isr) == ctcif);
        CHECK(r.logged.empty());
      }
    }
  }
}

TEST_CASE(
    "an access to either CLUT during a transfer sets CAEIF, direct or indirect format, inferred")
{
  rig const r;
  r.clock();
  for(auto const indirect : {false, true})
  {
    for(auto const bank : {0u, 1u})
    {
      CAPTURE(indirect);
      CAPTURE(bank);
      r.reset_cluts();
      r.write(ifcr, all_flags);
      scene const s{
          .pixels = 64, .lines = 4, .fg = {.cm = l8, .address = fg_at}
      };
      if(indirect)
      {
        program(r, s);
      }
      else
      {
        r.write(ocolr, 0x1234'5678);
        r.write(nlr, (64u << 16) | 4);
        r.write(lwr, 1);
        r.write(opfccr, 0);
        r.write(omar, out_at);
        r.write(oor, 0);
      }
      auto const control = mode(indirect ? mode_convert : mode_fill);
      r.write(cr, control);
      auto const first = r.f.now().ps;
      r.write(cr, control | start);
      r.run_cycles(first, 5);
      auto const own   = bank_base(bank);
      auto const value = r.cpu_read(own + 4 * 9, 4);
      REQUIRE(value.has_value());
      CHECK(*value == 0);
      CHECK(r.read(isr) == caeif);
      r.write(ifcr, caeif);
      r.cpu_write(own + 4 * 9, 4, 0x1234'5678);
      CHECK(r.read(own + 4 * 9) == marker(bank, 9));
      CHECK(r.read(isr) == caeif);
      r.write(ifcr, caeif);
      CHECK(r.read(own + 4 * 9) == marker(bank, 9));
      CHECK(r.read(isr) == 0);
      r.finish();
      CHECK(r.read(isr) == done_flags);
      auto const served = r.cpu_read(own + 4 * 9, 4);
      REQUIRE(served.has_value());
      CHECK(*served == marker(bank, 9));
      r.cpu_write(own + 4 * 9, 4, 0x1234'5678);
      CHECK(r.read(own + 4 * 9) == 0x1234'5678);
      CHECK(r.read(isr) == done_flags);
    }
  }
}

TEST_CASE("CAEIE raises IRQ 118 on a conflicting access and a narrow one sets CAEIF too, inferred")
{
  rig const r;
  r.clock();
  r.reset_cluts();
  r.write(cr, enable_of(caeif));
  begin_load(r, 0, 256, false);
  CHECK_FALSE(r.line());
  auto const narrow = r.cpu_read(fgclut + 4, 1);
  REQUIRE(narrow.has_value());
  CHECK(*narrow == 0);
  CHECK(r.read(isr) == caeif);
  CHECK(r.line());
  CHECK(r.logged.size() == 1);
  r.write(ifcr, caeif);
  CHECK_FALSE(r.line());
  r.cpu_write(fgclut + 4, 2, 0x1234);
  CHECK(r.read(isr) == caeif);
  CHECK(r.logged.size() == 1);
  r.write(ifcr, caeif);
  r.write(cr, 0);
  r.cpu_write(bgclut + 4, 4, 0x1234);
  CHECK(r.read(isr) == 0);
}

TEST_CASE("the CLUT access of a debugger sets no CAEIF during a loading, inferred")
{
  rig const r;
  r.reset_cluts();
  begin_load(r, 0, 256, false);
  CHECK(r.read(fgclut + 8) == marker(0, 2));
  r.write(fgclut + 8, 0xABCD'EF01);
  CHECK(r.read(fgclut + 8) == 0xABCD'EF01);
  CHECK(r.read(isr) == 0);
}

TEST_CASE("ABORT of a loading stores the entries the elapsed cycles cover, no CTCIF, inferred")
{
  struct row
  {
    bool          rgb;
    std::uint64_t cycles;
    std::uint32_t stored;
  };
  for(auto const bank : {0u, 1u})
  {
    for(auto const& entry : {
            row{false, 0,   0  },
            row{false, 1,   1  },
            row{false, 100, 100},
            row{false, 255, 255},
            row{true,  3,   4  },
            row{true,  100, 133},
            row{true,  191, 254},
    })
    {
      CAPTURE(bank);
      CAPTURE(entry.rgb);
      CAPTURE(entry.cycles);
      rig const r;
      r.reset_cluts();
      r.put(table_address(entry.rgb), table(256, entry.rgb, 1));
      auto const first = r.f.now().ps;
      begin_load(r, bank, 256, entry.rgb);
      if(entry.cycles != 0)
      {
        r.run_cycles(first, entry.cycles);
      }
      r.write(cr, abort_bit);
      auto const words = table_words(table(256, entry.rgb, 1), entry.stored, entry.rgb);
      CHECK(r.clut(bank) == expected_clut(bank, words));
      CHECK(r.clut(1 - bank) == expected_clut(1 - bank, {}));
      CHECK(r.read(isr) == 0);
      CHECK(r.read(cr) == 0);
      CHECK((r.read(bank == 0 ? fgpfccr : bgpfccr) & clut_start) == 0);
      CHECK(r.dues().empty());
      r.finish();
      CHECK(r.clut(bank) == expected_clut(bank, words));
      CHECK(r.read(isr) == 0);
      CHECK(r.logged.empty());
    }
  }
}

TEST_CASE("SUSP freezes a loading, stores its prefix and the resume ends later, inferred")
{
  rig const r;
  r.reset_cluts();
  r.put(table_at, table(256, false, 1));
  auto const first = r.f.now().ps;
  begin_load(r, 0, 256, false);
  r.run_cycles(first, 100);
  auto const frozen = r.f.now().ps;
  r.write(cr, suspend);
  CHECK(r.read(cr) == suspend);
  CHECK(r.clut(0) == expected_clut(0, table_words(table(256, false, 1), 100, false)));
  CHECK(r.dues().empty());
  r.put(table_at, table(256, false, 5));
  r.run_to(frozen + cycles_ps(1000, reset_hclk_hz));
  CHECK(r.read(isr) == 0);
  auto const resumed = r.f.now().ps;
  r.write(cr, 0);
  REQUIRE(r.dues() == std::vector<std::uint64_t>{resumed + cycles_ps(156, reset_hclk_hz)});
  r.run_to(resumed + cycles_ps(50, reset_hclk_hz));
  auto const again = r.f.now().ps;
  r.write(cr, suspend);
  auto const middle = table_words(table(256, false, 5), 256, false);
  auto const kept   = table_words(table(256, false, 1), 100, false);
  auto       want   = kept;
  want.insert(want.end(), middle.begin() + 100, middle.begin() + 150);
  CHECK(r.clut(0) == expected_clut(0, want));
  r.run_to(again + cycles_ps(77, reset_hclk_hz));
  auto const last = r.f.now().ps;
  r.write(cr, 0);
  REQUIRE(r.dues() == std::vector<std::uint64_t>{last + cycles_ps(106, reset_hclk_hz)});
  auto const end = first + cycles_ps(256, reset_hclk_hz) + (resumed - frozen) + (last - again);
  r.run_to(end - cycles_ps(1, reset_hclk_hz));
  CHECK(r.read(isr) == 0);
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  r.run_to(end + cycles_ps(1, reset_hclk_hz));
  CHECK(r.read(isr) == ctcif);
  auto all = kept;
  all.insert(all.end(), middle.begin() + 100, middle.end());
  CHECK(r.clut(0) == expected_clut(0, all));
  CHECK(r.dues().empty());
}

TEST_CASE("ABORT of a suspended loading stores no more than the suspend did, inferred")
{
  rig const r;
  r.reset_cluts();
  r.put(table_at, table(256, false, 1));
  auto const first = r.f.now().ps;
  begin_load(r, 1, 256, false);
  r.run_cycles(first, 40);
  r.write(cr, suspend);
  r.run_to(r.f.now().ps + cycles_ps(500, reset_hclk_hz));
  r.write(cr, suspend | abort_bit);
  CHECK(r.read(cr) == 0);
  CHECK(r.read(isr) == 0);
  CHECK(r.dues().empty());
  CHECK((r.read(bgpfccr) & clut_start) == 0);
  CHECK(r.clut(1) == expected_clut(1, table_words(table(256, false, 1), 40, false)));
  r.finish();
  CHECK(r.clut(1) == expected_clut(1, table_words(table(256, false, 1), 40, false)));
}

TEST_CASE("an ABORT or a SUSP whose entries reach a refused address ends in TEIF, inferred")
{
  for(auto const control : {abort_bit, suspend})
  {
    CAPTURE(control);
    rig const r;
    r.reset_cluts();
    auto const at    = sram_end - 16;
    auto const bytes = table(8, false, 3);
    r.put(at, std::vector<std::byte>(bytes.begin(), bytes.begin() + 16));
    auto const first = r.f.now().ps;
    begin_load(r, 0, 8, false, at);
    r.run_cycles(first, 6);
    r.write(cr, control);
    CHECK(r.read(isr) == teif);
    CHECK(r.read(cr) == 0);
    CHECK((r.read(fgpfccr) & clut_start) == 0);
    CHECK(r.dues().empty());
    CHECK(r.clut(0) == expected_clut(0, table_words(bytes, 4, false)));
  }
}

TEST_CASE("ABORT or SUSP stored while idle abort or hold the next CLUT START, inferred")
{
  rig const r;
  r.reset_cluts();
  r.put(table_at, table(256, false, 1));
  r.write(cr, abort_bit);
  begin_load(r, 0, 256, false);
  CHECK(r.read(cr) == 0);
  CHECK((r.read(fgpfccr) & clut_start) == 0);
  CHECK(r.read(isr) == 0);
  CHECK(r.dues().empty());
  r.finish();
  CHECK(r.clut(0) == expected_clut(0, {}));

  r.write(cr, suspend);
  auto const first = r.f.now().ps;
  begin_load(r, 0, 256, false);
  CHECK(r.read(cr) == suspend);
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  CHECK(r.dues().empty());
  r.run_to(first + cycles_ps(500, reset_hclk_hz));
  CHECK(r.clut(0) == expected_clut(0, {}));
  auto const resumed = r.f.now().ps;
  r.write(cr, 0);
  CHECK(r.dues() == std::vector<std::uint64_t>{resumed + cycles_ps(256, reset_hclk_hz)});
  r.finish();
  CHECK(r.read(isr) == ctcif);
  CHECK(r.clut(0) == expected_clut(0, frame_words(256, false, 1)));
}

TEST_CASE("a data START refused while a loading is suspended clears SUSP and it resumes, inferred")
{
  rig const r;
  r.reset_cluts();
  r.put(table_at, table(256, false, 1));
  auto const first = r.f.now().ps;
  begin_load(r, 0, 256, false);
  r.run_cycles(first, 60);
  r.write(cr, suspend);
  REQUIRE(r.dues().empty());
  auto const now = r.f.now().ps;
  r.write(nlr, (4u << 16) | 1);
  r.write(omar, out_at);
  r.write(cr, mode(mode_fill) | start);
  CHECK(r.read(cr) == mode(mode_fill));
  CHECK(r.dues() == std::vector<std::uint64_t>{now + cycles_ps(196, reset_hclk_hz)});
  r.finish();
  CHECK(r.read(isr) == ctcif);
}

TEST_CASE("a machine reset and an RCC reset cancel a loading, a stale event acts on nothing")
{
  for(auto const machine_reset : {false, true})
  {
    CAPTURE(machine_reset);
    rig const r;
    r.reset_cluts();
    r.put(table_at, table(256, false, 1));
    auto const first = r.f.now().ps;
    begin_load(r, 0, 256, false);
    r.run_cycles(first, 2);
    if(machine_reset)
    {
      r.f.target->reset(popcorn::reset_kind::software);
      r.f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
    }
    else
    {
      r.pulse_reset();
    }
    CHECK((r.read(fgpfccr) & clut_start) == 0);
    CHECK(r.dues().empty() == machine_reset);
    CHECK(r.clut(0) == expected_clut(0, {}));
    CHECK(r.clut(1) == expected_clut(1, {}));
    auto const second = r.f.now().ps;
    begin_load(r, 0, 256, false);
    r.run_to(second + cycles_ps(255, reset_hclk_hz));
    CHECK((r.read(fgpfccr) & clut_start) != 0);
    CHECK(r.read(isr) == 0);
    r.finish();
    CHECK(r.read(isr) == ctcif);
    CHECK(r.clut(0) == expected_clut(0, frame_words(256, false, 1)));
  }
}

TEST_CASE("a CLUT START with the HCLK stopped waits and runs when the clock returns, inferred")
{
  for(auto const strict : {false, true})
  {
    CAPTURE(strict);
    auto options               = probe_options();
    options.strict_peripherals = strict;
    rig const   r{std::move(options)};
    auto* const probe = r.f.model_of<clock_probe>("CRC");
    REQUIRE(probe != nullptr);
    auto const  hclk     = probe->clock->domain("hclk");
    auto* const listener = dynamic_cast<stm32::clock_listener*>(r.f.target->model("DMA2D"));
    REQUIRE(listener != nullptr);
    r.put(table_at, table(4, false, 1));
    probe->clock->set_hz(hclk, 0);
    if(strict)
    {
      r.write(fgcmar, table_at);
      CHECK_THROWS_AS(r.write(fgpfccr, load_word(4, false)), popcorn::model_error);
      CHECK(r.read(fgpfccr) == 0);
      CHECK(r.dues().empty());
      continue;
    }
    begin_load(r, 0, 4, false);
    REQUIRE(r.logged.size() == 1);
    CHECK(r.logged[0].reg == "FGPFCCR");
    CHECK(r.dues().empty());
    r.run_to(r.f.now().ps + cycles_ps(500, reset_hclk_hz));
    CHECK((r.read(fgpfccr) & clut_start) != 0);
    auto const back = r.f.now().ps;
    probe->clock->set_hz(hclk, reset_hclk_hz);
    listener->on_clock_change();
    CHECK(r.dues() == std::vector<std::uint64_t>{back + cycles_ps(4, reset_hclk_hz)});
    r.finish();
    CHECK(r.read(isr) == ctcif);
    for(auto at = 0u; at < 4; ++at)
    {
      CHECK(r.read(fgclut + 4 * at) == frame_words(4, false, 1)[at]);
    }
  }
}

TEST_CASE("a snapshot of a running or suspended loading resumes into a fresh machine, inferred")
{
  rig const r;
  r.reset_cluts();
  r.put(table_at, table(256, false, 1));
  auto const first = r.f.now().ps;
  begin_load(r, 0, 256, false);
  r.run_cycles(first, 100);
  auto const running      = r.f.target->snapshot();
  auto const running_dues = r.dues();
  r.write(cr, suspend);
  auto const suspended = r.f.target->snapshot();

  auto const restored = [&](core::snapshot const& saved) {
    auto other = std::make_unique<stm32_fixture>(
        popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false));
    other->set("pc", popcorn::testing::sym("rcc_ll", "idle"));
    other->target->restore(
        core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
    return other;
  };
  auto const word = [](stm32_fixture const& f, std::uint32_t offset) {
    auto const value = f.target->mem().read(base + offset, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  };
  auto const all = frame_words(256, false, 1);

  auto const live = restored(running);
  CHECK(dues_of(*live) == running_dues);
  REQUIRE(dues_of(*live).size() == 1);
  live->run_for(2'000'000'000);
  CHECK(word(*live, isr) == ctcif);
  for(auto at = 0u; at < 256; ++at)
  {
    CHECK(word(*live, fgclut + 4 * at) == all[at]);
  }

  auto const held = restored(suspended);
  CHECK(dues_of(*held).empty());
  CHECK(word(*held, fgclut + 4 * 99) == all[99]);
  CHECK(word(*held, fgclut + 4 * 100) == marker(0, 100));
  REQUIRE(held->target->mem().write_block(table_at, table(256, false, 2)).has_value());
  auto const resumed = held->now().ps;
  REQUIRE(held->target->mem().write(base + cr, 4, 0).has_value());
  CHECK(dues_of(*held) == std::vector<std::uint64_t>{resumed + cycles_ps(156, reset_hclk_hz)});
  held->run_for(2'000'000'000);
  CHECK(word(*held, isr) == ctcif);
  auto const rewritten = frame_words(256, false, 2);
  for(auto at = 0u; at < 256; ++at)
  {
    CAPTURE(at);
    CHECK(word(*held, fgclut + 4 * at) == (at < 100 ? all[at] : rewritten[at]));
  }
}

namespace
{
constexpr popcorn::bus_attrs secure_priv{.by = initiator::cpu, .secure = true, .privileged = true};

auto field_in(std::string_view unit, std::string_view name)
    -> std::pair<std::uint32_t, std::uint32_t>
{
  for(auto const& peripheral : u575().peripherals)
  {
    if(peripheral.name != unit)
    {
      continue;
    }
    for(auto const& reg : peripheral.registers)
    {
      auto const found = std::ranges::find(reg.fields, name, &popcorn::field_desc::name);
      if(found != reg.fields.end())
      {
        return {peripheral.base + reg.offset, std::uint32_t{1} << found->lsb};
      }
    }
  }
  FAIL("no field " << name);
  return {};
}

auto register_in(std::string_view unit, std::string const& name) -> std::uint32_t
{
  auto const& units = u575().peripherals;
  auto const  found = std::ranges::find(units, unit, &popcorn::peripheral_desc::name);
  REQUIRE(found != units.end());
  auto const* const reg = popcorn::find_register(*found, name);
  REQUIRE(reg != nullptr);
  return found->base + reg->offset;
}

void secure_set(rig const& r, std::uint32_t at, std::uint32_t mask, bool on)
{
  auto const word = r.f.target->mem().read(at, 4);
  REQUIRE(word.has_value());
  auto const next = on ? (*word | mask) : (*word & ~mask);
  REQUIRE(r.bus().write(at, 4, next, secure_priv).has_value());
}

void set_block(rig const& r, std::uint32_t at, bool secure, bool privileged)
{
  auto const block = (at - 0x2000'0000) / 512;
  auto const mask  = std::uint32_t{1} << (block % 32);
  secure_set(r, register_in("GTZC1_MPCBB1", std::format("SECCFGR{}", block / 32)), mask, secure);
  secure_set(
      r, register_in("GTZC1_MPCBB1", std::format("PRIVCFGR{}", block / 32)), mask, privileged);
}

auto tz_options() -> core::machine_options
{
  auto options   = options_of(false);
  options.raz_wi = stm32::raz_wi_map(u575());
  REQUIRE(stm32::configure_option_bytes(u575(), {.tzen = true}, options).has_value());
  return options;
}
}

TEST_CASE("under TrustZone the table read carries DMA2DSEC and DMA2DPRIV of the master")
{
  rig const r{tz_options()};
  popcorn::testing::enable_clocks(
      *r.f.target, {
                       {"AHB1ENR", "GTZC1EN"},
                       {"AHB1ENR", "DMA2DEN"}
  });
  auto const [sec_at, sec_mask]    = field_in("GTZC1_TZSC", "DMA2DSEC");
  auto const [priv_at, priv_mask]  = field_in("GTZC1_TZSC", "DMA2DPRIV");
  auto const [flag_at, flag_mask]  = field_in("GTZC1_TZIC", "SRAM1F");
  auto const              clear_at = register_in("GTZC1_TZIC", "FCR4");
  constexpr std::uint32_t src      = 0x2000'1000;
  struct leg
  {
    bool dma_secure;
    bool dma_privileged;
    bool block_secure;
    bool block_privileged;
    bool read;
    bool event;
  };
  auto const data = table(4, false, 1);
  auto const want = table_words(data, 4, false);
  for(auto const& entry : {
          leg{false, false, true, true,  false, true },
          leg{true,  false, true, true,  false, false},
          leg{true,  true,  true, true,  true,  false},
          leg{true,  false, true, false, true,  false},
  })
  {
    CAPTURE(entry.dma_secure);
    CAPTURE(entry.dma_privileged);
    CAPTURE(entry.block_privileged);
    r.put(src, data);
    for(auto at = 0u; at < 4; ++at)
    {
      r.write(fgclut + 4 * at, 0xBAD0'0000u + at);
    }
    secure_set(r, sec_at, sec_mask, entry.dma_secure);
    secure_set(r, priv_at, priv_mask, entry.dma_privileged);
    set_block(r, src, entry.block_secure, entry.block_privileged);
    REQUIRE(r.bus().write(clear_at, 4, ~0u, secure_priv).has_value());
    r.write(ifcr, all_flags);
    r.write(fgcmar, src);
    r.write(fgpfccr, load_word(4, false));
    r.finish();
    CHECK(r.read(isr) == ctcif);
    auto const flag = r.f.target->mem().read(flag_at, 4);
    REQUIRE(flag.has_value());
    CHECK(((*flag & flag_mask) != 0) == entry.event);
    for(auto at = 0u; at < 4; ++at)
    {
      CHECK(r.read(fgclut + 4 * at) == (entry.read ? want[at] : 0u));
    }
  }
}
