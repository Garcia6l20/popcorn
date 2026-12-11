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
#include <popcorn/core/window.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/builtin.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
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
using popcorn::initiator;
using popcorn::testing::stm32_fixture;
using popcorn::testing::u575;
using popcorn::testing::u585;

constexpr std::uint32_t base     = 0x4002'B000;
constexpr std::uint32_t sec_base = 0x5002'B000;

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

constexpr std::uint32_t start       = 1u << 0;
constexpr std::uint32_t suspend     = 1u << 1;
constexpr std::uint32_t abort_bit   = 1u << 2;
constexpr std::uint32_t byte_offset = 1u << 6;
constexpr std::uint32_t ceif        = 1u << 5;
constexpr std::uint32_t teif        = 1u << 0;
constexpr std::uint32_t tcif        = 1u << 1;
constexpr std::uint32_t twif        = 1u << 2;
constexpr std::uint32_t ctcif       = 1u << 4;
constexpr std::uint32_t done_flags  = tcif | twif;
constexpr std::uint32_t clut_start  = 1u << 5;
constexpr std::uint32_t all_flags   = 0x3F;
constexpr std::uint32_t irq_number  = 118;

constexpr auto mode(std::uint32_t value) -> std::uint32_t
{
  return value << 16;
}

constexpr auto enable_of(std::uint32_t flag) -> std::uint32_t
{
  return flag << 8;
}

struct config
{
  std::uint32_t mode        = 0;
  std::uint32_t control     = 0;
  bool          bytes       = false;
  std::uint32_t pixels      = 8;
  std::uint32_t lines       = 2;
  std::uint32_t watermark   = 1;
  std::uint32_t fg_format   = 0;
  std::uint32_t fg_alpha    = 0;
  std::uint32_t fg_address  = 0x2000'0000;
  std::uint32_t fg_offset   = 0;
  std::uint32_t bg_format   = 0;
  std::uint32_t bg_alpha    = 0;
  std::uint32_t bg_address  = 0x2001'0000;
  std::uint32_t bg_offset   = 0;
  std::uint32_t out_format  = 0;
  std::uint32_t out_address = 0x2002'0000;
  std::uint32_t out_offset  = 0;
  bool          swap        = false;
  bool          out_rbs     = false;
  bool          out_ai      = false;
};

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

  void put_fill(std::uint32_t at, std::size_t count, std::uint8_t value) const
  {
    put(at, std::vector<std::byte>(count, std::byte{value}));
  }

  [[nodiscard]] auto dues() const -> std::vector<std::uint64_t>
  {
    return dues_of(f);
  }

  void run_to(std::uint64_t ps) const
  {
    REQUIRE(
        f.run_to_stop(
             {.max_instructions = popcorn::icount{100'000'000}, .until_time = popcorn::vtime{ps}})
            .reason
        == popcorn::stop_reason::time);
  }

  void finish() const
  {
    f.run_for(1'000'000'000);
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

  [[nodiscard]] auto bus() const -> core::machine_services&
  {
    return core::machine_internals::services(*f.target);
  }

  [[nodiscard]] auto regs() const -> popcorn::periph::register_file&
  {
    return f.target->peripheral("DMA2D");
  }

  [[nodiscard]] auto read(std::uint32_t offset, std::uint32_t from = base) const -> std::uint32_t
  {
    auto const value = f.target->mem().read(from + offset, 4);
    REQUIRE(value.has_value());
    return *value;
  }

  void write(std::uint32_t offset, std::uint32_t value, std::uint32_t from = base) const
  {
    auto const done = f.target->mem().write(from + offset, 4, value);
    REQUIRE(done.has_value());
  }

  [[nodiscard]] auto peek(std::uint32_t offset) const -> std::uint32_t
  {
    return regs().peek(offset);
  }

  void poke(std::uint32_t offset, std::uint32_t value) const
  {
    regs().poke(offset, value);
    f.target->model("DMA2D")->on_poked(offset & ~3u);
  }

  void clock() const
  {
    popcorn::testing::enable_clocks(
        *f.target, {
                       {"AHB1ENR", "DMA2DEN"}
    });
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

  void pulse_reset() const
  {
    popcorn::testing::rcc_reset_pulse(f, "RCC_AHB1RSTR", "DMA2DRST");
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

  void apply(config const& c) const
  {
    write(cr, c.control | mode(c.mode) | (c.bytes ? byte_offset : 0));
    write(nlr, (c.pixels << 16) | c.lines);
    write(lwr, c.watermark);
    write(fgpfccr, (c.fg_alpha << 16) | c.fg_format);
    write(fgmar, c.fg_address);
    write(fgor, c.fg_offset);
    write(bgpfccr, (c.bg_alpha << 16) | c.bg_format);
    write(bgmar, c.bg_address);
    write(bgor, c.bg_offset);
    write(
        opfccr, (c.out_rbs ? 1u << 21 : 0u)
                    | (c.out_ai ? 1u << 20 : 0u)
                    | (c.swap ? 0x100u : 0u)
                    | c.out_format);
    write(omar, c.out_address);
    write(oor, c.out_offset);
  }

  void launch(config const& c) const
  {
    apply(c);
    write(cr, c.control | mode(c.mode) | (c.bytes ? byte_offset : 0) | start);
  }

  stm32_fixture                 f;
  std::vector<core::log_record> logged;
  core::hook_handle             sink =
      f.target->add_log_sink([this](core::log_record const& record) { logged.push_back(record); });
};

constexpr std::array<std::uint32_t, 20> register_offsets{
    cr,     isr,    ifcr,   fgmar,  fgor,  bgmar, bgor, fgpfccr, fgcolr, bgpfccr,
    bgcolr, fgcmar, bgcmar, opfccr, ocolr, omar,  oor,  nlr,     lwr,    amtcr};

constexpr std::uint32_t no_mode     = 0;
constexpr std::uint32_t every_mode  = 0x3F;
constexpr std::uint32_t fg_modes    = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5);
constexpr std::uint32_t bg_modes    = (1u << 2) | (1u << 4);
constexpr std::uint32_t out_modes   = 0x3E;
constexpr std::uint32_t fg_am_modes = fg_modes | (1u << 4);
constexpr std::uint32_t bg_am_modes = bg_modes | (1u << 5);
constexpr std::uint32_t addr_modes  = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5);

struct condition
{
  std::string_view name;
  void (*apply)(config&);
  std::uint32_t modes;
};

auto conditions() -> std::vector<condition>
{
  std::vector<condition> list;
  auto const add = [&](std::string_view name, std::uint32_t modes, void (*apply)(config&)) {
    list.push_back({name, apply, modes});
  };
  add("NL is 0", every_mode, [](config& c) { c.lines = 0; });
  add("PL is 0", every_mode, [](config& c) { c.pixels = 0; });
  add("the foreground CM is 11", fg_modes, [](config& c) { c.fg_format = 11; });
  add("the foreground CM is 15", fg_modes, [](config& c) { c.fg_format = 15; });
  add("FGMAR is misaligned for ARGB8888", fg_modes, [](config& c) { c.fg_address += 2; });
  add("FGMAR is odd for RGB565", fg_modes, [](config& c) {
    c.fg_format = 2;
    c.fg_address += 1;
  });
  add("FGMAR is odd for RGB888, inferred byte alignment", no_mode, [](config& c) {
    c.fg_format = 1;
    c.fg_address += 1;
  });
  add("the foreground L4 has an odd PL", fg_modes, [](config& c) {
    c.fg_format = 8;
    c.pixels    = 7;
  });
  add("the foreground A4 has an odd PL", fg_modes, [](config& c) {
    c.fg_format = 10;
    c.pixels    = 7;
  });
  add("the foreground L4 has an odd LO in pixels", fg_modes, [](config& c) {
    c.fg_format = 8;
    c.fg_offset = 3;
  });
  add("the foreground L4 has an odd LO in bytes", no_mode, [](config& c) {
    c.fg_format = 8;
    c.fg_offset = 3;
    c.bytes     = true;
  });
  add("the foreground L4 LO bit 14 is ignored in pixels", no_mode, [](config& c) {
    c.fg_format = 8;
    c.fg_offset = 0x4000;
  });
  add("the foreground L4 LO bit 14 and an odd low part", fg_modes, [](config& c) {
    c.fg_format = 8;
    c.fg_offset = 0x4001;
  });
  add("the foreground AM is reserved, the fixed layer of mode 4 included", fg_am_modes,
      [](config& c) { c.fg_alpha = 3; });
  add("the background CM is 11", bg_modes, [](config& c) { c.bg_format = 11; });
  add("BGMAR is misaligned for ARGB8888", bg_modes, [](config& c) { c.bg_address += 2; });
  add("BGMAR is odd for ARGB4444", bg_modes, [](config& c) {
    c.bg_format = 4;
    c.bg_address += 1;
  });
  add("the background A4 has an odd PL", bg_modes, [](config& c) {
    c.bg_format = 10;
    c.pixels    = 7;
  });
  add("the background L4 has an odd LO in pixels", bg_modes, [](config& c) {
    c.bg_format = 8;
    c.bg_offset = 1;
  });
  add("the background AM is reserved, the fixed layer of mode 5 included", bg_am_modes,
      [](config& c) { c.bg_alpha = 3; });
  add("OPFCCR CM is 5", out_modes, [](config& c) { c.out_format = 5; });
  add("OPFCCR CM is 7", out_modes, [](config& c) { c.out_format = 7; });
  add("OMAR is misaligned for ARGB8888", addr_modes, [](config& c) { c.out_address += 2; });
  add("OMAR is odd for RGB565", addr_modes, [](config& c) {
    c.out_format = 2;
    c.out_address += 1;
  });
  add("OMAR is odd for RGB888, inferred byte alignment", no_mode, [](config& c) {
    c.out_format = 1;
    c.out_address += 1;
  });
  add("SB with an odd PL for RGB565", out_modes, [](config& c) {
    c.out_format = 2;
    c.pixels     = 7;
    c.swap       = true;
  });
  add("SB with an odd PL for RGB888", out_modes, [](config& c) {
    c.out_format = 1;
    c.fg_format  = 1;
    c.pixels     = 7;
    c.swap       = true;
  });
  add("SB with an odd OMAR", out_modes, [](config& c) {
    c.out_format = 1;
    c.fg_format  = 1;
    c.out_address += 1;
    c.swap = true;
  });
  add("SB with an odd OOR in bytes", out_modes, [](config& c) {
    c.out_format = 2;
    c.out_offset = 3;
    c.bytes      = true;
    c.swap       = true;
  });
  add("SB with an odd OOR in RGB888 pixels", out_modes, [](config& c) {
    c.out_format = 1;
    c.fg_format  = 1;
    c.out_offset = 1;
    c.swap       = true;
  });
  add("SB with an even PL, OMAR and OOR", no_mode, [](config& c) {
    c.out_format = 1;
    c.fg_format  = 1;
    c.out_offset = 2;
    c.swap       = true;
  });
  return list;
}

void expect_outcome(rig const& r, config const& c, bool error)
{
  r.pulse_reset();
  r.launch(c);
  if(error)
  {
    CHECK(r.read(isr) == ceif);
    CHECK((r.read(cr) & start) == 0);
  }
  else
  {
    CHECK(r.read(isr) == 0);
    CHECK((r.read(cr) & start) != 0);
  }
}
}

TEST_CASE("DMA2D registers and CLUT words read their reset values on both lines")
{
  for(auto const* const part : {&u575(), &u585()})
  {
    rig const r{false, *part};
    REQUIRE(r.f.model_of<popcorn::periph::model>("DMA2D") != nullptr);
    for(auto const offset : register_offsets)
    {
      CAPTURE(offset);
      CHECK(r.read(offset) == 0);
    }
    for(auto const offset : {fgclut, fgclut + 0x3FC, bgclut, bgclut + 0x3FC})
    {
      CAPTURE(offset);
      CHECK(r.read(offset) == 0);
    }
    CHECK(r.logged.empty());
  }
}

TEST_CASE("SEC_DMA2D reaches the same registers")
{
  rig const r;
  r.write(fgmar, 0x2000'0004, sec_base);
  CHECK(r.read(fgmar) == 0x2000'0004);
  r.write(bgclut + 8, 0xA1B2'C3D4, sec_base);
  CHECK(r.read(bgclut + 8) == 0xA1B2'C3D4);
}

TEST_CASE("a byte write to a register is merged into its word")
{
  rig const r;
  r.clock();
  r.cpu_write(fgmar, 4, 0x1122'3344);
  r.cpu_write(fgmar + 1, 1, 0xAB);
  CHECK(r.read(fgmar) == 0x1122'AB44);
  r.cpu_write(nlr + 2, 2, 0x0003);
  CHECK(r.read(nlr) == 0x0003'0000);
  CHECK(r.logged.empty());
}

TEST_CASE("IFCR clears the flag of its own bit only and reads 0")
{
  rig const r;
  for(auto bit = 0u; bit < 6; ++bit)
  {
    CAPTURE(bit);
    r.poke(isr, all_flags);
    r.write(ifcr, 1u << bit);
    CHECK(r.read(isr) == (all_flags & ~(1u << bit)));
    CHECK(r.read(ifcr) == 0);
  }
  r.poke(isr, all_flags);
  r.write(ifcr, 0);
  CHECK(r.read(isr) == all_flags);
  r.write(ifcr, 0xFFFF'FFC0);
  CHECK(r.read(isr) == all_flags);
  r.write(ifcr, all_flags);
  CHECK(r.read(isr) == 0);
}

TEST_CASE("a byte write of IFCR clears its flag through the cross rule")
{
  rig const r;
  r.poke(isr, all_flags);
  REQUIRE(r.f.target->mem().write(base + ifcr, 1, ceif).has_value());
  CHECK(r.read(isr) == (all_flags & ~ceif));
}

TEST_CASE("ISR ignores a write")
{
  rig const r;
  r.poke(isr, 0x15);
  r.write(isr, 0);
  CHECK(r.read(isr) == 0x15);
  r.write(isr, all_flags);
  CHECK(r.read(isr) == 0x15);
}

TEST_CASE("IRQ 118 is high while a flag and its enable are both set")
{
  rig const r;
  for(auto bit = 0u; bit < 6; ++bit)
  {
    CAPTURE(bit);
    auto const flag = 1u << bit;
    r.poke(isr, flag);
    CHECK_FALSE(r.line());
    r.write(cr, enable_of(flag));
    CHECK(r.line());
    r.write(cr, enable_of(all_flags & ~flag));
    CHECK_FALSE(r.line());
    r.write(cr, enable_of(flag));
    REQUIRE(r.line());
    r.write(ifcr, flag);
    CHECK_FALSE(r.line());
    r.poke(isr, flag);
    CHECK(r.line());
    r.write(cr, 0);
    CHECK_FALSE(r.line());
    r.poke(isr, 0);
  }
}

TEST_CASE("a raised DMA2D interrupt is pending at the NVIC")
{
  rig const r;
  REQUIRE_FALSE(r.f.pending(irq_number));
  r.write(cr, enable_of(ceif));
  r.poke(isr, ceif);
  CHECK(r.f.pending(irq_number));
}

TEST_CASE("a poke of the flags or the enables follows the line")
{
  rig const r;
  r.poke(cr, enable_of(1u << 4));
  r.poke(isr, 1u << 4);
  CHECK(r.line());
  r.poke(isr, 0);
  CHECK_FALSE(r.line());
}

TEST_CASE("START of CR is set by a written 1 and is not cleared by a written 0")
{
  rig const r;
  r.launch({.mode = 3, .out_format = 2});
  REQUIRE((r.read(cr) & start) != 0);
  r.write(cr, mode(3));
  CHECK((r.read(cr) & start) != 0);
  r.write(cr, mode(3) | start);
  CHECK((r.read(cr) & start) != 0);
}

TEST_CASE("ABORT is set by a written 1 and SUSP follows what is written")
{
  rig const r;
  r.write(cr, abort_bit | suspend);
  CHECK(r.read(cr) == (abort_bit | suspend));
  r.write(cr, abort_bit);
  CHECK(r.read(cr) == abort_bit);
  r.write(cr, 0);
  CHECK(r.read(cr) == abort_bit);
}

TEST_CASE(
    "CR.START locks the registers of the transfer, RBS and AI included, and leaves CS, CCM and "
    "AMTCR open, inferred")
{
  struct row
  {
    std::uint32_t reg;
    std::uint32_t value;
    std::uint32_t free;
    std::uint32_t held;
  };
  constexpr std::uint32_t       ones = 0xFFFF'FFFF;
  constexpr std::array<row, 18> table{
      {
       {cr, 0xFFFF'FFF8, 0x0007'3F40, 0x0000'3F01},
       {fgmar, ones, ones, 0},
       {fgor, ones, 0xFFFF, 0},
       {bgmar, ones, ones, 0},
       {bgor, ones, 0xFFFF, 0},
       {fgcolr, ones, 0x00FF'FFFF, 0},
       {bgcolr, ones, 0x00FF'FFFF, 0},
       {opfccr, ones, 0x0030'0107, 0},
       {ocolr, ones, ones, 0},
       {omar, ones, ones, 0},
       {oor, ones, 0xFFFF, 0},
       {nlr, ones, 0x3FFF'FFFF, 0},
       {lwr, ones, 0xFFFF, 0},
       {fgpfccr, 0xFFFF'FFDF, 0xFF33'FF1F, 0xFF10},
       {bgpfccr, 0xFFFF'FFDF, 0xFF33'FF1F, 0xFF10},
       {fgcmar, ones, ones, 0},
       {bgcmar, ones, ones, 0},
       {amtcr, ones, 0xFF01, 0xFF01},
       }
  };
  rig const r;
  for(auto const& entry : table)
  {
    CAPTURE(entry.reg);
    r.pulse_reset();
    r.write(entry.reg, entry.value);
    CHECK(r.peek(entry.reg) == entry.free);
    r.pulse_reset();
    r.poke(cr, start);
    r.write(entry.reg, entry.value);
    CHECK(r.peek(entry.reg) == entry.held);
  }
  CHECK(r.logged.empty());
}

TEST_CASE("a CLUT loading START locks CS and CCM of its own bank and OCOLR and both CMAR, inferred")
{
  rig const r;
  struct bank
  {
    std::uint32_t pfc;
    std::uint32_t cmar;
  };
  for(auto const& [loading, other] : {
          std::pair{bank{fgpfccr, fgcmar}, bank{bgpfccr, bgcmar}},
          std::pair{bank{bgpfccr, bgcmar}, bank{fgpfccr, fgcmar}}
  })
  {
    CAPTURE(loading.pfc);
    r.pulse_reset();
    r.poke(loading.pfc, clut_start);
    r.write(loading.pfc, 0xFFFF'FFDF);
    CHECK(r.peek(loading.pfc) == (0xFF33'000F | clut_start));
    r.write(loading.cmar, 0xFFFF'FFFF);
    CHECK(r.peek(loading.cmar) == 0);
    r.write(other.cmar, 0xFFFF'FFFF);
    CHECK(r.peek(other.cmar) == 0);
    r.write(ocolr, 0xFFFF'FFFF);
    CHECK(r.peek(ocolr) == 0);
    r.write(other.pfc, 0xFFFF'FFDF);
    CHECK(r.peek(other.pfc) == 0xFF33'FF1F);
    r.write(cr, mode(2));
    CHECK(r.peek(cr) == mode(2));
  }
}

TEST_CASE(
    "each configuration error of RM0456 19.3.13 sets CEIF in the modes that check it, inferred")
{
  rig const r;
  for(auto const& entry : conditions())
  {
    for(auto m = 0u; m < 6; ++m)
    {
      CAPTURE(entry.name);
      CAPTURE(m);
      config c{.mode = m};
      entry.apply(c);
      expect_outcome(r, c, ((entry.modes >> m) & 1u) != 0);
    }
  }
}

TEST_CASE("a MODE of 6 or 7 sets CEIF and clears START")
{
  rig const r;
  for(auto const m : {6u, 7u})
  {
    CAPTURE(m);
    expect_outcome(r, {.mode = m}, true);
  }
}

TEST_CASE("every mode takes a valid configuration")
{
  rig const r;
  for(auto m = 0u; m < 6; ++m)
  {
    CAPTURE(m);
    expect_outcome(r, {.mode = m}, false);
  }
}

TEST_CASE("every input format, output format and AM of RM0456 19.5 is accepted")
{
  rig const r;
  for(auto const m : {0u, 1u, 2u, 5u})
  {
    for(auto cm = 0u; cm <= 10; ++cm)
    {
      CAPTURE(m);
      CAPTURE(cm);
      expect_outcome(r, {.mode = m, .fg_format = cm}, false);
    }
    for(auto am = 0u; am <= 2; ++am)
    {
      CAPTURE(m);
      CAPTURE(am);
      expect_outcome(r, {.mode = m, .fg_alpha = am}, false);
    }
  }
  for(auto const m : {2u, 4u})
  {
    for(auto cm = 0u; cm <= 10; ++cm)
    {
      CAPTURE(m);
      CAPTURE(cm);
      expect_outcome(r, {.mode = m, .bg_format = cm}, false);
    }
    for(auto am = 0u; am <= 2; ++am)
    {
      CAPTURE(m);
      CAPTURE(am);
      expect_outcome(r, {.mode = m, .bg_alpha = am}, false);
    }
  }
  for(auto m = 1u; m < 6; ++m)
  {
    for(auto cm = 0u; cm <= 4; ++cm)
    {
      CAPTURE(m);
      CAPTURE(cm);
      expect_outcome(r, {.mode = m, .out_format = cm}, false);
    }
  }
}

TEST_CASE("an odd PL with SB gives CEIF and leaves memory untouched for RGB565 and RGB888")
{
  for(auto const format : {2u, 1u})
  {
    for(auto const m : {1u, 3u})
    {
      CAPTURE(format);
      CAPTURE(m);
      rig const                 r;
      constexpr std::uint32_t   out = 0x2002'0000;
      std::array<std::byte, 64> sentinel;
      sentinel.fill(std::byte{0xA5});
      REQUIRE(r.f.target->mem().write_block(out, sentinel).has_value());
      r.launch({.mode = m, .pixels = 7, .fg_format = format, .out_format = format, .swap = true});
      CHECK(r.read(isr) == ceif);
      CHECK((r.read(cr) & start) == 0);
      std::array<std::byte, 64> after{};
      REQUIRE(r.f.target->mem().read_block(out, after).has_value());
      CHECK(after == sentinel);
      CHECK(r.logged.empty());
    }
  }
}

TEST_CASE("a failing START clears ABORT and SUSP with START, inferred")
{
  rig const r;
  r.apply({.mode = 3, .lines = 0});
  r.write(cr, mode(3) | abort_bit | suspend | start);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == ceif);
}

TEST_CASE("a START of a mode that fetches a CLUT format runs and logs nothing")
{
  rig const r;
  r.launch({.mode = 1, .fg_format = 5, .out_format = 2});
  CHECK((r.read(cr) & start) != 0);
  CHECK(r.dues().size() == 1);
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK((r.read(cr) & start) == 0);
  CHECK(r.logged.empty());
}

TEST_CASE("under strict_peripherals a CLUT START and a START with a CLUT input raise nothing")
{
  rig const r{true};
  r.launch({.mode = 1, .fg_format = 5, .out_format = 2});
  r.finish();
  CHECK(r.read(isr) == done_flags);
  r.write(fgcmar, 0x2000'0000);
  r.write(fgpfccr, clut_start | 2);
  r.write(bgcmar, 0x2000'0000);
  r.write(bgpfccr, clut_start | 2);
  CHECK((r.read(bgpfccr) & clut_start) == 0);
  r.finish();
  CHECK(r.read(isr) == (done_flags | ctcif));
  CHECK(r.read(fgpfccr) == 2);
}

TEST_CASE("a failing START raises nothing under strict_peripherals")
{
  rig const r{true};
  r.launch({.mode = 3, .lines = 0});
  CHECK(r.read(isr) == ceif);
  r.write(fgcmar, 2);
  r.write(fgpfccr, clut_start);
  CHECK(r.read(fgpfccr) == 0);
}

TEST_CASE("CEIE raises IRQ 118 when a START fails and CEIF clears through IFCR")
{
  rig const r;
  r.launch({.mode = 3, .control = enable_of(ceif), .lines = 0});
  CHECK(r.line());
  r.write(ifcr, ceif);
  CHECK_FALSE(r.line());
  r.pulse_reset();
  r.launch({.mode = 3, .lines = 0});
  CHECK(r.read(isr) == ceif);
  CHECK_FALSE(r.line());
}

TEST_CASE("a CLUT loading START of either bank sets START, logs nothing and ends in CTCIF")
{
  rig const r;
  for(auto const& [pfc, cmar] : {
          std::pair{fgpfccr, fgcmar},
          std::pair{bgpfccr, bgcmar}
  })
  {
    CAPTURE(pfc);
    r.pulse_reset();
    r.write(cmar, 0x2000'0000);
    r.write(pfc, clut_start | 2);
    CHECK((r.read(pfc) & clut_start) != 0);
    CHECK(r.read(isr) == 0);
    CHECK(r.dues().size() == 1);
    r.finish();
    CHECK(r.read(isr) == ctcif);
    CHECK((r.read(pfc) & clut_start) == 0);
  }
  CHECK(r.logged.empty());
}

TEST_CASE("a START that meets a running block clears START and sets no flag, inferred")
{
  rig const r;
  r.apply({.mode = 3, .out_format = 2});
  r.poke(fgpfccr, clut_start);
  r.write(cr, mode(3) | suspend | start);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == 0);
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  r.write(cr, mode(3) | abort_bit | suspend | start);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == 0);

  r.pulse_reset();
  r.apply({.mode = 3, .out_format = 2});
  r.poke(cr, mode(3) | abort_bit | suspend | start);
  r.write(bgpfccr, clut_start);
  CHECK((r.read(bgpfccr) & clut_start) == 0);
  CHECK(r.read(cr) == (mode(3) | abort_bit | suspend | start));

  r.pulse_reset();
  r.poke(fgpfccr, clut_start);
  r.write(cr, abort_bit | suspend);
  r.write(bgpfccr, clut_start);
  CHECK((r.read(bgpfccr) & clut_start) == 0);
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  CHECK(r.read(cr) == (abort_bit | suspend));

  r.write(fgpfccr, clut_start);
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  CHECK(r.read(isr) == 0);
  CHECK(r.logged.empty());
}

TEST_CASE("a START refused as busy sets no flag whatever its configuration, inferred")
{
  rig const r;
  r.apply({.mode = 3, .lines = 0});
  r.poke(fgpfccr, clut_start);
  r.write(cr, mode(3) | abort_bit | suspend | start);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == 0);
  CHECK((r.read(fgpfccr) & clut_start) != 0);

  r.pulse_reset();
  r.write(fgcmar, 0x2000'0002);
  r.apply({.mode = 3, .out_format = 2});
  r.poke(cr, mode(3) | start);
  r.write(fgpfccr, clut_start);
  CHECK((r.read(fgpfccr) & clut_start) == 0);
  CHECK(r.read(cr) == (mode(3) | start));
  CHECK(r.read(isr) == 0);

  r.pulse_reset();
  r.write(bgcmar, 0x2000'0002);
  r.poke(fgpfccr, clut_start);
  r.write(bgpfccr, clut_start);
  CHECK((r.read(bgpfccr) & clut_start) == 0);
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  CHECK(r.read(isr) == 0);
  CHECK(r.logged.empty());
}

TEST_CASE("a CLUT START checks the CMAR against CCM and leaves ABORT and SUSP alone, inferred")
{
  rig const r;
  struct bank
  {
    std::uint32_t pfc;
    std::uint32_t cmar;
  };
  for(auto const& b : {
          bank{fgpfccr, fgcmar},
          bank{bgpfccr, bgcmar}
  })
  {
    CAPTURE(b.pfc);
    r.pulse_reset();
    r.write(cr, abort_bit | suspend);
    r.write(b.cmar, 0x2000'0002);
    r.write(b.pfc, clut_start);
    CHECK(r.read(isr) == ceif);
    CHECK((r.read(b.pfc) & clut_start) == 0);
    CHECK(r.read(cr) == (abort_bit | suspend));

    r.pulse_reset();
    r.write(b.cmar, 0x2000'0004);
    r.write(b.pfc, clut_start);
    CHECK(r.read(isr) == 0);
    CHECK((r.read(b.pfc) & clut_start) != 0);

    r.pulse_reset();
    r.write(b.cmar, 0x2000'0001);
    r.write(b.pfc, clut_start | 0x10);
    CHECK(r.read(isr) == 0);
    CHECK((r.read(b.pfc) & clut_start) != 0);
  }
  CHECK(r.logged.empty());
}

TEST_CASE("both CLUT banks hold 256 independent words")
{
  rig const r;
  for(auto const index : {0u, 1u, 100u, 255u})
  {
    r.write(fgclut + 4 * index, 0x1000'0000 + index);
    r.write(bgclut + 4 * index, 0x2000'0000 + index);
  }
  for(auto const index : {0u, 1u, 100u, 255u})
  {
    CAPTURE(index);
    CHECK(r.read(fgclut + 4 * index) == 0x1000'0000 + index);
    CHECK(r.read(bgclut + 4 * index) == 0x2000'0000 + index);
  }
  CHECK(r.read(fgclut + 8) == 0);
  CHECK(r.read(cr) == 0);
  CHECK(r.read(fgmar) == 0);
  CHECK(r.logged.empty());
}

TEST_CASE("the first CLUT word of each bank is the register of that name")
{
  rig const r;
  r.write(fgclut, 0xAABB'CCDD);
  r.write(bgclut, 0x1122'3344);
  CHECK(r.peek(fgclut) == 0xAABB'CCDD);
  CHECK(r.peek(bgclut) == 0x1122'3344);
  r.poke(fgclut, 0x0102'0304);
  r.poke(bgclut, 0x0A0B'0C0D);
  CHECK(r.read(fgclut) == 0x0102'0304);
  CHECK(r.read(bgclut) == 0x0A0B'0C0D);
}

TEST_CASE(
    "a byte or half-word CLUT access of the CPU or a DMA is ignored and logged once, inferred")
{
  rig const r;
  r.clock();
  r.write(fgclut + 4, 0xAABB'CCDD);
  for(auto const by : {initiator::cpu, initiator::dma})
  {
    CAPTURE(by);
    r.cpu_write(fgclut + 4, 1, 0x11, by);
    r.cpu_write(fgclut + 6, 2, 0x1122, by);
    r.cpu_write(bgclut + 4, 1, 0x33, by);
    CHECK(r.read(fgclut + 4) == 0xAABB'CCDD);
    CHECK(r.read(bgclut + 4) == 0);
    auto const lane = r.cpu_read(fgclut + 4, 1, by);
    REQUIRE(lane.has_value());
    CHECK(*lane == 0xDD);
    auto const half = r.cpu_read(fgclut + 6, 2, by);
    REQUIRE(half.has_value());
    CHECK(*half == 0xAABB);
  }
  CHECK(r.logged.size() == 1);
  r.cpu_write(fgclut + 4, 4, 0x5566'7788);
  CHECK(r.read(fgclut + 4) == 0x5566'7788);
  CHECK(r.logged.size() == 1);
}

TEST_CASE("a narrow CLUT access raises model_error under strict_peripherals, inferred")
{
  rig const r{true};
  r.clock();
  CHECK_THROWS_AS(r.cpu_write(bgclut + 4, 2, 0x1234), popcorn::model_error);
  CHECK_THROWS_AS(static_cast<void>(r.cpu_read(fgclut, 1)), popcorn::model_error);
  CHECK(r.read(bgclut + 4) == 0);
}

TEST_CASE("a debugger byte access to the CLUT merges into the word")
{
  rig const r;
  r.write(fgclut + 4, 0xAABB'CCDD);
  REQUIRE(r.f.target->mem().write(base + fgclut + 5, 1, 0x11).has_value());
  CHECK(r.read(fgclut + 4) == 0xAABB'11DD);
  auto const lane = r.f.target->mem().read(base + fgclut + 6, 2);
  REQUIRE(lane.has_value());
  CHECK(*lane == 0xAABB);
  CHECK(r.logged.empty());
}

TEST_CASE("a snapshot restores the registers and the CLUT into a machine that never reset")
{
  rig const r;
  r.write(fgclut + 8, 0xDEAD'BEEF);
  r.write(bgclut + 0x3FC, 0x0102'0304);
  r.write(fgclut, 0xFFFF'FFFF);
  r.write(fgmar, 0x2000'0040);
  r.write(cr, enable_of(1u << 4));
  r.poke(isr, 1u << 4);
  REQUIRE(r.line());
  auto const saved = r.f.target->snapshot();

  r.write(fgclut + 8, 0);
  r.write(bgclut + 0x3FC, 0);
  r.write(fgmar, 0);
  r.f.target->restore(saved);
  CHECK(r.read(fgclut + 8) == 0xDEAD'BEEF);
  CHECK(r.read(bgclut + 0x3FC) == 0x0102'0304);
  CHECK(r.read(fgmar) == 0x2000'0040);
  CHECK(r.line());

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  auto const word = [&](std::uint32_t offset) {
    auto const value = other.target->mem().read(base + offset, 4);
    REQUIRE(value.has_value());
    return *value;
  };
  CHECK(word(fgclut + 8) == 0xDEAD'BEEF);
  CHECK(word(bgclut + 0x3FC) == 0x0102'0304);
  CHECK(word(fgclut) == 0xFFFF'FFFF);
  CHECK(word(fgmar) == 0x2000'0040);
  other.target->mem().write(base + ifcr, 4, 1u << 4).value();
  CHECK(word(isr) == 0);
}

TEST_CASE(
    "an RCC reset keeps the CLUT words, measured on an STM32U575, and returns registers and flags "
    "to reset, a system reset of every kind does the same, inferred")
{
  auto const dirty = [](rig const& r) {
    r.write(fgclut, 0x0BAD'F00D);
    r.write(fgclut + 8, 0xDEAD'BEEF);
    r.write(bgclut, 0x1234'5678);
    r.write(fgmar, 0x2000'0040);
    r.write(oor, 0x30);
    r.write(cr, enable_of(1u << 4) | mode(2));
    r.poke(isr, 1u << 4);
    REQUIRE(r.line());
  };
  auto const clean = [](rig const& r, bool kept) {
    for(auto const offset : register_offsets)
    {
      CAPTURE(offset);
      CHECK(r.read(offset) == 0);
    }
    CHECK(r.read(fgclut) == (kept ? 0x0BAD'F00D : 0));
    CHECK(r.peek(fgclut) == (kept ? 0x0BAD'F00D : 0));
    CHECK(r.read(fgclut + 8) == (kept ? 0xDEAD'BEEF : 0));
    CHECK(r.read(bgclut) == (kept ? 0x1234'5678 : 0));
    CHECK(r.peek(bgclut) == (kept ? 0x1234'5678 : 0));
    CHECK_FALSE(r.line());
  };
  {
    rig const r;
    dirty(r);
    r.pulse_reset();
    clean(r, true);
  }
  for(auto const kind :
      {popcorn::reset_kind::software, popcorn::reset_kind::pin, popcorn::reset_kind::watchdog,
       popcorn::reset_kind::window_watchdog, popcorn::reset_kind::low_power,
       popcorn::reset_kind::option_load})
  {
    CAPTURE(static_cast<int>(kind));
    rig const r;
    dirty(r);
    r.f.target->reset(kind);
    clean(r, true);
  }
  for(auto const kind : {popcorn::reset_kind::power_on, popcorn::reset_kind::brown_out})
  {
    CAPTURE(static_cast<int>(kind));
    rig const r;
    dirty(r);
    r.f.target->reset(kind);
    clean(r, false);
  }
}

TEST_CASE(
    "a poked CLUT window word and a snapshot round trip survive an RCC reset and a system reset")
{
  rig const r;
  r.write(fgclut + 8, 0xDEAD'BEEF);
  r.poke(fgclut, 0x0BAD'0002);
  r.poke(bgclut, 0xCAFE'0001);
  r.pulse_reset();
  CHECK(r.read(fgclut) == 0x0BAD'0002);
  CHECK(r.peek(fgclut) == 0x0BAD'0002);
  CHECK(r.read(bgclut) == 0xCAFE'0001);
  CHECK(r.peek(bgclut) == 0xCAFE'0001);
  CHECK(r.read(fgclut + 8) == 0xDEAD'BEEF);
  r.f.target->reset(popcorn::reset_kind::software);
  CHECK(r.read(fgclut) == 0x0BAD'0002);
  CHECK(r.peek(fgclut) == 0x0BAD'0002);
  CHECK(r.read(bgclut) == 0xCAFE'0001);
  CHECK(r.peek(bgclut) == 0xCAFE'0001);
  auto const    saved = r.f.target->snapshot();
  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  other.target->reset(popcorn::reset_kind::software);
  auto const word = [&](std::uint32_t offset) {
    auto const value = other.target->mem().read(base + offset, 4);
    REQUIRE(value.has_value());
    return *value;
  };
  CHECK(word(fgclut) == 0x0BAD'0002);
  CHECK(word(bgclut) == 0xCAFE'0001);
  CHECK(word(fgclut + 8) == 0xDEAD'BEEF);
  CHECK(other.target->peripheral("DMA2D").peek(fgclut) == 0x0BAD'0002);
  CHECK(other.target->peripheral("DMA2D").peek(bgclut) == 0xCAFE'0001);
}

TEST_CASE("an RCC reset holds writes off while it lasts")
{
  rig const r;
  r.write(fgmar, 0x2000'0040);
  popcorn::testing::rcc_reset_write(r.f, "RCC_AHB1RSTR", "DMA2DRST", 1);
  CHECK(r.read(fgmar) == 0);
  r.write(fgmar, 0x2000'0080);
  r.write(fgclut + 4, 0x1234);
  CHECK(r.read(fgmar) == 0);
  popcorn::testing::rcc_reset_write(r.f, "RCC_AHB1RSTR", "DMA2DRST", 0);
  CHECK(r.read(fgclut + 4) == 0);
  r.write(fgmar, 0x2000'0080);
  CHECK(r.read(fgmar) == 0x2000'0080);
}

TEST_CASE("a CPU access is lost while DMA2DEN is clear and served once it is set")
{
  rig const r;
  REQUIRE(r.f.target->clock_gated("DMA2D"));
  r.cpu_write(fgmar, 4, 0x2000'0040);
  r.cpu_write(fgclut + 4, 4, 0x1234'5678);
  CHECK(r.read(fgmar) == 0);
  CHECK(r.read(fgclut + 4) == 0);
  auto const gated = r.cpu_read(fgmar, 4);
  REQUIRE(gated.has_value());
  CHECK(*gated == 0);
  r.clock();
  REQUIRE_FALSE(r.f.target->clock_gated("DMA2D"));
  r.cpu_write(fgmar, 4, 0x2000'0040);
  r.cpu_write(fgclut + 4, 4, 0x1234'5678);
  CHECK(r.read(fgmar) == 0x2000'0040);
  CHECK(r.read(fgclut + 4) == 0x1234'5678);
}

TEST_CASE("a description without the IFCR cross rules is a config_error")
{
  auto       description = u575();
  auto const unit        = std::ranges::find(
      description.peripherals, std::string{"DMA2D"}, &popcorn::peripheral_desc::name);
  REQUIRE(unit != description.peripherals.end());
  REQUIRE(
      std::erase_if(unit->cross_rules, [](auto const& rule) { return rule.reg == "IFCR"; }) == 6);
  CHECK_THROWS_AS((stm32_fixture{description, "rcc_ll"}), popcorn::config_error);
}

TEST_CASE("a part of a U5 line the row does not name has no DMA2D model")
{
  auto description = u575();
  description.part = "STM32U595AIIx";
  CHECK_THROWS_WITH_AS(
      (stm32_fixture{description, "rcc_ll"}), doctest::Contains("DMA2D"), popcorn::config_error);
}

namespace
{
constexpr std::uint8_t       canary_byte   = 0xA5;
constexpr std::uint32_t      margin        = 16;
constexpr std::uint32_t      source_at     = 0x2000'0010;
constexpr std::uint32_t      dest_at       = 0x2002'0010;
constexpr std::uint32_t      sram_end      = 0x200C'0000;
constexpr std::uint64_t      reset_hclk_hz = 4'000'000;
constexpr std::uint64_t      ps_per_s      = 1'000'000'000'000;
constexpr std::uint32_t      color         = 0xA1B2'C3D4;
constexpr popcorn::address   window_start  = 0x6000'0000;
constexpr popcorn::bus_attrs secure_priv{.by = initiator::cpu, .secure = true, .privileged = true};

constexpr auto cycles_ps(std::uint64_t count, std::uint64_t hz) -> std::uint64_t
{
  return (count * ps_per_s + hz - 1) / hz;
}

constexpr auto quarters_ps(std::uint64_t quarters, std::uint64_t hz) -> std::uint64_t
{
  return (quarters * ps_per_s + 4 * hz - 1) / (4 * hz);
}

void expect_items(
    rig const&                     r,
    std::uint64_t                  first,
    std::span<std::uint64_t const> items,
    std::uint64_t                  hz = reset_hclk_hz)
{
  auto previous = std::uint64_t{0};
  auto index    = 0uz;
  for(auto const quarters : items)
  {
    CAPTURE(quarters);
    auto const due   = first + quarters_ps(quarters, hz);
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

struct area
{
  std::uint32_t pixels;
  std::uint32_t lines;
};

constexpr std::array areas{
    area{1,  1 },
    area{7,  3 },
    area{16, 16},
    area{33, 5 }
};

auto pattern(std::size_t count) -> std::vector<std::byte>
{
  std::vector<std::byte> out(count);
  for(auto at = 0uz; at < count; ++at)
  {
    out[at] = static_cast<std::byte>((at * 7 + 3) & 0xFF);
  }
  return out;
}

auto lay_out(std::vector<std::vector<std::byte>> const& rows, std::size_t stride, std::size_t span)
    -> std::vector<std::byte>
{
  std::vector<std::byte> out(span + 2 * margin, std::byte{canary_byte});
  for(auto line = 0uz; line < rows.size(); ++line)
  {
    std::ranges::copy(
        rows[line], out.begin() + margin + static_cast<std::ptrdiff_t>(line * stride));
  }
  return out;
}

auto color_bytes(std::uint32_t word, std::size_t count) -> std::vector<std::byte>
{
  std::vector<std::byte> out;
  for(auto at = 0uz; at < count; ++at)
  {
    out.push_back(static_cast<std::byte>((word >> (8 * at)) & 0xFF));
  }
  return out;
}

auto repeated(std::vector<std::byte> const& pixel, std::uint32_t count) -> std::vector<std::byte>
{
  std::vector<std::byte> out;
  for(auto at = 0u; at < count; ++at)
  {
    out.insert(out.end(), pixel.begin(), pixel.end());
  }
  return out;
}

auto untouched(std::vector<std::byte> const& bytes) -> bool
{
  return std::ranges::all_of(bytes, [](std::byte b) { return b == std::byte{canary_byte}; });
}

auto options_with(stm32::dma2d_variant variant) -> core::machine_options
{
  auto options = options_of(false);
  options.models.insert_or_assign("DMA2D", stm32::dma2d_factory(variant));
  return options;
}

struct fill_case
{
  std::uint32_t code;
  std::size_t   bytes;
};

constexpr std::array fills{
    fill_case{0, 4},
    fill_case{1, 3},
    fill_case{2, 2}
};

struct copy_case
{
  std::uint32_t code;
  std::uint32_t bits;
};

constexpr std::array copies{
    copy_case{0, 32},
    copy_case{1, 24},
    copy_case{2, 16},
    copy_case{5, 8 },
    copy_case{8, 4 }
};

void check_done(rig const& r)
{
  CHECK(r.read(isr) == done_flags);
  CHECK((r.read(cr) & start) == 0);
  CHECK(r.dues().empty());
  CHECK(r.logged.empty());
}

void check_failed(rig const& r, std::uint32_t flags = teif)
{
  CHECK(r.read(isr) == flags);
  CHECK((r.read(cr) & start) == 0);
  CHECK(r.dues().empty());
}

class window_probe final : public popcorn::testing::inert_model
{
public:
  explicit window_probe(popcorn::periph::model_context& ctx)
      : window{&ctx.declare_window(
            {.name  = "WIN",
             .start = window_start,
             .size  = 0x1'0000,
             .store = core::window_store::routed})},
        clock{&ctx.clock}
  {}

  auto on_memory_write(
      popcorn::region_desc const&,
      popcorn::address            addr,
      std::uint8_t                size,
      std::uint32_t               value,
      popcorn::periph::access_ctx ctx) -> std::expected<void, popcorn::bus_error> override
  {
    stores.push_back({addr, size, value, ctx.by, ctx.secure, ctx.privileged});
    return {};
  }

  struct seen
  {
    popcorn::address   addr{};
    std::uint8_t       size{};
    std::uint32_t      value{};
    popcorn::initiator by{};
    bool               secure{};
    bool               privileged{};

    friend auto operator==(seen const&, seen const&) -> bool = default;
  };

  core::device_window* window;
  core::clock*         clock;
  std::vector<seen>    stores;
};

auto window_options() -> core::machine_options
{
  auto options          = options_of(false);
  options.models["CRC"] = [](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&)
      -> std::shared_ptr<popcorn::periph::model> { return std::make_shared<window_probe>(ctx); };
  return options;
}

auto probe_of(rig const& r) -> window_probe&
{
  auto* const found = r.f.model_of<window_probe>("CRC");
  REQUIRE(found != nullptr);
  return *found;
}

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

TEST_CASE("register-to-memory fills each line of the area, outside bytes stay, three formats")
{
  for(auto const& fmt : fills)
  {
    for(auto const& a : areas)
    {
      for(auto const in_bytes : {false, true})
      {
        CAPTURE(fmt.code);
        CAPTURE(a.pixels);
        CAPTURE(a.lines);
        CAPTURE(in_bytes);
        rig const  r;
        auto const offset = in_bytes ? 5u : 3u;
        auto const gap    = in_bytes ? 5u : 3u * fmt.bytes;
        auto const row    = a.pixels * fmt.bytes;
        auto const stride = row + gap;
        auto const span   = (a.lines - 1) * stride + row;
        r.put_fill(dest_at - margin, span + 2 * margin, canary_byte);
        r.write(ocolr, color);
        r.launch(
            {.mode        = 3,
             .bytes       = in_bytes,
             .pixels      = a.pixels,
             .lines       = a.lines,
             .out_format  = fmt.code,
             .out_address = dest_at,
             .out_offset  = offset});
        r.finish();
        check_done(r);
        std::vector<std::vector<std::byte>> rows(
            a.lines, repeated(color_bytes(color, fmt.bytes), a.pixels));
        CHECK(r.bytes_at(dest_at - margin, span + 2 * margin) == lay_out(rows, stride, span));
      }
    }
  }
}

TEST_CASE("LO[15:14] counts in bytes and is ignored in pixels, for the source and the output")
{
  auto const row   = 8u;
  auto const lines = 2u;
  for(auto const in_bytes : {false, true})
  {
    CAPTURE(in_bytes);
    rig const  r;
    auto const high = in_bytes ? 0x4000u : 0xC000u;
    auto const gap  = in_bytes ? 0x4000u + 6u : 6u;
    auto const data = pattern(row + gap + row);
    r.put(source_at, data);
    r.put_fill(dest_at, gap + 2 * row, canary_byte);
    r.launch(
        {.mode        = 0,
         .bytes       = in_bytes,
         .pixels      = 4,
         .lines       = lines,
         .fg_format   = 2,
         .fg_address  = source_at,
         .fg_offset   = high + (in_bytes ? 6u : 3u),
         .out_format  = 2,
         .out_address = dest_at,
         .out_offset  = high + (in_bytes ? 6u : 3u)});
    r.finish();
    check_done(r);
    for(auto line = 0u; line < lines; ++line)
    {
      CAPTURE(line);
      auto const first = data.begin() + line * (row + gap);
      CHECK(
          r.bytes_at(dest_at + line * (row + gap), row)
          == std::vector<std::byte>(first, first + row));
    }
  }
}

TEST_CASE("register-to-memory writes OCOLR as it stands with RBS and AI set, SB swaps, inferred")
{
  rig const r;
  r.put_fill(dest_at, 32, canary_byte);
  r.write(ocolr, color);
  r.launch({.mode = 3, .pixels = 4, .out_address = dest_at, .out_rbs = true, .out_ai = true});
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(dest_at, 16) == repeated(color_bytes(color, 4), 4));

  r.write(ifcr, all_flags);
  r.write(ocolr, 0xF001);
  r.launch({.mode = 3, .pixels = 2, .out_format = 2, .out_address = dest_at + 16, .out_rbs = true});
  r.finish();
  CHECK(r.bytes_at(dest_at + 16, 4) == repeated(color_bytes(0xF001, 2), 2));

  r.write(ifcr, all_flags);
  r.write(ocolr, color);
  r.launch({.mode = 3, .pixels = 2, .out_address = dest_at + 32, .swap = true});
  r.finish();
  CHECK(r.bytes_at(dest_at + 32, 8) == repeated(color_bytes(0xB2A1'D4C3, 4), 2));
  CHECK(r.read(isr) == done_flags);
}

TEST_CASE(
    "register-to-memory with RBS and AI set writes OCOLR unchanged in each of the five output "
    "formats, measured on an STM32U575")
{
  constexpr std::array<std::size_t, 5> bytes_per_pixel{4, 3, 2, 2, 2};
  for(auto const format : {0u, 1u, 2u, 3u, 4u})
  {
    CAPTURE(format);
    rig const  r;
    auto const size = 4 * bytes_per_pixel[format];
    r.write(ocolr, 0x80FF'4020);
    r.launch(
        {.mode        = 3,
         .pixels      = 4,
         .out_format  = format,
         .out_address = dest_at,
         .out_rbs     = true,
         .out_ai      = true});
    r.finish();
    auto const with_bits = r.bytes_at(dest_at, size);
    r.write(ifcr, all_flags);
    r.launch({.mode = 3, .pixels = 4, .out_format = format, .out_address = dest_at + 64});
    r.finish();
    CHECK(r.bytes_at(dest_at + 64, size) == with_bits);
    if(format == 0)
    {
      CHECK(with_bits == repeated(color_bytes(0x80FF'4020, 4), 4));
    }
  }
}

TEST_CASE("memory-to-memory copies the source bytes of each line, no conversion, five formats")
{
  for(auto const& fmt : copies)
  {
    for(auto const& base : areas)
    {
      for(auto const in_bytes : {false, true})
      {
        area const a{base.pixels + base.pixels % 2, base.lines};
        CAPTURE(fmt.code);
        CAPTURE(a.pixels);
        CAPTURE(a.lines);
        CAPTURE(in_bytes);
        rig const  r;
        auto const row     = a.pixels * fmt.bits / 8;
        auto const src_gap = in_bytes ? 3u : 2u * fmt.bits / 8;
        auto const dst_gap = in_bytes ? 7u : 4u * fmt.bits / 8;
        auto const src_len = (a.lines - 1) * (row + src_gap) + row;
        auto const dst_len = (a.lines - 1) * (row + dst_gap) + row;
        auto const data    = pattern(src_len);
        r.put(source_at, data);
        r.put_fill(dest_at - margin, dst_len + 2 * margin, canary_byte);
        r.launch(
            {.mode        = 0,
             .bytes       = in_bytes,
             .pixels      = a.pixels,
             .lines       = a.lines,
             .fg_format   = fmt.code,
             .fg_address  = source_at,
             .fg_offset   = in_bytes ? 3u : 2u,
             .out_format  = 2,
             .out_address = dest_at,
             .out_offset  = in_bytes ? 7u : 4u});
        r.finish();
        check_done(r);
        std::vector<std::vector<std::byte>> rows;
        for(auto line = 0u; line < a.lines; ++line)
        {
          auto const first = data.begin() + line * (row + src_gap);
          rows.emplace_back(first, first + row);
        }
        CHECK(
            r.bytes_at(dest_at - margin, dst_len + 2 * margin)
            == lay_out(rows, row + dst_gap, dst_len));
        CHECK(r.bytes_at(source_at, src_len) == data);
      }
    }
  }
}

TEST_CASE(
    "memory-to-memory with SB copies the bytes unswapped, measured on an STM32U575 for RGB565, "
    "inferred for the other formats")
{
  rig const  r;
  auto const data = pattern(64);
  r.put(source_at, data);
  r.launch(
      {.mode        = 0,
       .pixels      = 16,
       .lines       = 2,
       .fg_format   = 2,
       .fg_address  = source_at,
       .fg_offset   = 0,
       .out_address = dest_at,
       .out_offset  = 0,
       .swap        = true});
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(dest_at, 64) == data);
  CHECK(r.read(isr) == done_flags);
}

TEST_CASE("memory-to-memory with SB and an odd pixel count starts and sets no CEIF, inferred")
{
  rig const  r;
  auto const data = pattern(14);
  r.put(source_at, data);
  r.launch(
      {.mode        = 0,
       .pixels      = 7,
       .fg_format   = 2,
       .fg_address  = source_at,
       .out_format  = 2,
       .out_address = dest_at,
       .swap        = true});
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK(r.bytes_at(dest_at, 14) == std::vector<std::byte>(data.begin(), data.begin() + 14));
}

TEST_CASE("a 4-bit memory-to-memory transfer with an odd OOR in pixels is unsupported")
{
  rig const r;
  config    c{.mode = 0, .pixels = 4, .fg_format = 8, .out_offset = 3};
  r.launch(c);
  REQUIRE(r.logged.size() == 1);
  CHECK(r.logged[0].reg == "CR");
  CHECK((r.read(cr) & start) != 0);
  CHECK(r.dues().empty());
  r.pulse_reset();
  c.bytes = true;
  r.launch(c);
  CHECK_FALSE(r.dues().empty());
  r.pulse_reset();
  c.bytes      = false;
  c.out_offset = 2;
  r.launch(c);
  CHECK_FALSE(r.dues().empty());
  CHECK(r.logged.size() == 1);
}

TEST_CASE("under strict_peripherals an odd OOR of a 4-bit copy raises model_error and leaves CR")
{
  rig const r{true};
  config    c{.mode = 0, .pixels = 4, .fg_format = 8, .out_offset = 3};
  r.apply(c);
  CHECK_THROWS_AS(r.write(cr, mode(0) | start), popcorn::model_error);
  CHECK(r.read(cr) == mode(0));
  CHECK(r.read(oor) == 3);
  CHECK(r.dues().empty());
}

TEST_CASE(
    "a register-to-memory ARGB8888 transfer writes line k at its last burst, instants in quarters")
{
  constexpr std::array<std::uint64_t, 8> items{52, 156, 236, 260, 348, 364, 460, 540};
  rig const                              r;
  auto const                             first = r.f.now().ps;
  r.write(ocolr, color);
  r.put_fill(dest_at, 4 * 64, canary_byte);
  r.launch({.mode = 3, .pixels = 16, .lines = 4, .out_address = dest_at, .out_offset = 0});
  auto const line_done = [&](std::uint32_t lines) {
    return r.bytes_at(dest_at, 64 * lines) == repeated(color_bytes(color, 4), 16 * lines);
  };
  auto const written = std::array<std::uint32_t, 8>{1, 2, 2, 3, 3, 4, 4, 4};
  for(auto at = 0uz; at < items.size(); ++at)
  {
    CAPTURE(at);
    auto const due = first + quarters_ps(items[at], reset_hclk_hz);
    REQUIRE(r.dues() == std::vector<std::uint64_t>{due});
    r.run_to(due - cycles_ps(1, reset_hclk_hz));
    CHECK((r.read(cr) & start) != 0);
    if(written[at] > (at == 0 ? 0u : written[at - 1]))
    {
      CHECK_FALSE(line_done(written[at]));
    }
    r.run_to(due + cycles_ps(1, reset_hclk_hz));
    CHECK(line_done(written[at]));
    CHECK(untouched(r.bytes_at(dest_at + 64 * written[at], 64 * (4 - written[at]))));
  }
  check_done(r);
}

TEST_CASE("the variant sets the burst timing of a transfer, inferred")
{
  rig const r{
      options_with(
          {.burst = {
               .bus_word     = 8,
               .bus_rebate   = 2,
               .bus_latency  = 60,
               .copy_first   = 10,
               .fill_latency = 100}}
          )
  };
  struct row
  {
    config                     c;
    std::vector<std::uint64_t> items;
  };
  auto const rows = std::vector<row>({
      {{.mode = 3, .pixels = 8, .lines = 3, .out_address = dest_at},                          {0, 52, 104, 188, 244, 268}},
      {{.mode = 0, .pixels = 8, .lines = 2, .fg_address = source_at, .out_address = dest_at},
       {10, 136, 186, 312}                                                                                               },
  });
  for(auto const& entry : rows)
  {
    CAPTURE(entry.c.mode);
    r.pulse_reset();
    auto const first = r.f.now().ps;
    r.launch(entry.c);
    for(auto const q : entry.items)
    {
      CAPTURE(q);
      auto const due = first + quarters_ps(q, reset_hclk_hz);
      REQUIRE(r.dues() == std::vector<std::uint64_t>{due});
      r.run_to(due + cycles_ps(1, reset_hclk_hz));
    }
    CHECK(r.dues().empty());
    CHECK(r.read(isr) == done_flags);
  }
}

TEST_CASE("the end of a transfer follows the HCLK of its START, an AHB prescaler change included")
{
  rig const r;
  r.write(ocolr, color);
  auto const run = [&](std::uint64_t hz) {
    r.write(ifcr, all_flags);
    auto const first = r.f.now().ps;
    r.launch({.mode = 3, .pixels = 16, .lines = 2, .out_address = dest_at});
    REQUIRE(r.dues().size() == 1);
    CHECK(r.dues()[0] == first + quarters_ps(52, hz));
    r.run_to(first + quarters_ps(316, hz) - cycles_ps(1, hz));
    CHECK((r.read(cr) & start) != 0);
    r.run_to(first + quarters_ps(316, hz) + cycles_ps(1, hz));
    CHECK((r.read(cr) & start) == 0);
    CHECK(r.read(isr) == done_flags);
  };
  run(reset_hclk_hz);
  r.set_rcc("RCC_CFGR2", "HPRE", 0b1000);
  run(reset_hclk_hz / 2);
  r.set_rcc("RCC_CFGR2", "HPRE", 0b1001);
  run(reset_hclk_hz / 4);
  r.set_rcc("RCC_CFGR2", "HPRE", 0);
  run(reset_hclk_hz);
}

TEST_CASE(
    "every item is due exactly at a rate whose quarter cycle is not a whole number of picoseconds")
{
  constexpr std::uint64_t                 hz = 3'072'000;
  constexpr std::array<std::uint64_t, 10> items{52, 156, 236, 260, 348, 364, 460, 468, 572, 652};
  constexpr std::array<std::uint64_t, 10> literal{4'231'771,  12'695'313, 19'205'730, 21'158'855,
                                                  28'320'313, 29'622'396, 37'434'896, 38'085'938,
                                                  46'549'480, 53'059'896};
  rig const                               r;
  r.set_rcc("RCC_ICSCR1", "MSIRGSEL", 1);
  r.set_rcc("RCC_ICSCR1", "MSISRANGE", 8);
  r.write(ocolr, color);
  auto const first = r.f.now().ps;
  r.launch({.mode = 3, .pixels = 16, .lines = 5, .out_address = dest_at});
  for(auto at = 0uz; at < items.size(); ++at)
  {
    CAPTURE(at);
    auto const due = first + quarters_ps(items[at], hz);
    CHECK(due - first == literal[at]);
    REQUIRE(r.dues() == std::vector<std::uint64_t>{due});
    r.run_to(due + cycles_ps(1, hz));
  }
  check_done(r);
}

TEST_CASE("TCIE and TEIE raise IRQ 118 when the transfer ends and the flags clear it")
{
  rig const r;
  r.launch({.mode = 3, .control = enable_of(tcif), .out_address = dest_at});
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK(r.line());
  CHECK(r.f.pending(irq_number));
  r.write(ifcr, tcif);
  CHECK_FALSE(r.line());

  r.launch({.mode = 3, .out_address = dest_at});
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK_FALSE(r.line());
  r.write(ifcr, all_flags);

  r.launch({.mode = 3, .control = enable_of(teif), .out_address = sram_end});
  r.finish();
  CHECK(r.read(isr) == teif);
  CHECK(r.line());
  r.write(ifcr, teif);
  CHECK_FALSE(r.line());
  r.launch({.mode = 3, .control = enable_of(tcif), .out_address = sram_end});
  r.finish();
  CHECK(r.read(isr) == teif);
  CHECK_FALSE(r.line());
}

TEST_CASE("an unmapped destination line ends the transfer with TEIF, the bytes before it stay")
{
  rig const  r;
  auto const begin = sram_end - 256 - 12;
  REQUIRE_FALSE(r.f.target->mem().read(sram_end, 4).has_value());
  r.put_fill(begin, 256 + 12, canary_byte);
  r.write(ocolr, color);
  r.launch({.mode = 3, .pixels = 64, .lines = 4, .out_address = begin});
  r.finish();
  check_failed(r, teif | twif);
  auto const pixels = repeated(color_bytes(color, 4), 64);
  CHECK(r.bytes_at(begin, 256) == pixels);
  CHECK(r.bytes_at(begin + 256, 12) == std::vector<std::byte>(pixels.begin(), pixels.begin() + 12));
}

TEST_CASE("an unmapped source line ends the transfer with TEIF and writes nothing of that line")
{
  rig const  r;
  auto const begin = sram_end - 2 * 32 - 12;
  auto const data  = pattern(64 + 12);
  r.put(begin, data);
  r.put_fill(dest_at, 128, canary_byte);
  r.launch({.mode = 0, .pixels = 8, .lines = 4, .fg_address = begin, .out_address = dest_at});
  r.finish();
  check_failed(r, teif | twif);
  CHECK(r.bytes_at(dest_at, 64) == std::vector<std::byte>(data.begin(), data.begin() + 64));
  CHECK(untouched(r.bytes_at(dest_at + 64, 64)));
}

TEST_CASE("a line that leaves the 32-bit address space ends the transfer with TEIF")
{
  rig const r;
  r.launch({.mode = 3, .pixels = 8, .lines = 1, .out_address = 0xFFFF'FFF0});
  r.finish();
  check_failed(r);
  r.write(ifcr, all_flags);
  r.put(source_at, pattern(64));
  r.launch({.mode = 0, .pixels = 8, .lines = 1, .fg_address = 0xFFFF'FFF0, .out_address = dest_at});
  r.finish();
  check_failed(r);
}

TEST_CASE("a destination in a region a model controls is refused and ends in TEIF")
{
  rig const  r;
  auto const flash = r.bytes_at(0x0800'0000, 32);
  r.launch({.mode = 3, .pixels = 8, .lines = 1, .out_address = 0x0800'0000});
  r.finish();
  check_failed(r);
  CHECK(r.bytes_at(0x0800'0000, 32) == flash);
}

TEST_CASE("the destination written by a transfer retires translated code over it")
{
  rig const  r;
  auto const code = 0x2000'8000u;
  auto const run  = [&] {
    r.f.set("pc", code | 1u);
    REQUIRE(
        r.f.run_to_stop({.max_instructions = popcorn::icount{8}}).reason
        == popcorn::stop_reason::user);
    return r.f.target->regs().read(*r.f.target->regs().find("r0"));
  };
  REQUIRE(r.f.target->mem().write(code, 2, 0x2001));
  REQUIRE(r.f.target->mem().write(code + 2, 2, 0xBE00));
  REQUIRE(run() == 1);
  r.f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  r.write(ocolr, 0xBE00'2002);
  r.launch({.mode = 3, .pixels = 1, .lines = 1, .out_address = code});
  r.finish();
  CHECK(r.read(isr) == done_flags);
  CHECK(run() == 2);
}

TEST_CASE("a transfer stops at a line event when START is cleared by a poke, no flag")
{
  rig const r;
  r.write(ocolr, color);
  r.put_fill(dest_at, 128, canary_byte);
  r.launch({.mode = 3, .pixels = 16, .lines = 2, .out_address = dest_at});
  r.poke(cr, mode(3));
  r.finish();
  CHECK(untouched(r.bytes_at(dest_at, 128)));
  CHECK(r.read(isr) == 0);
  CHECK(r.dues().empty());
}

TEST_CASE("a machine reset and an RCC reset cancel the pending line, a stale event acts on nothing")
{
  for(auto const machine_reset : {false, true})
  {
    CAPTURE(machine_reset);
    rig const r;
    r.write(ocolr, color);
    auto const second = dest_at + 0x1000;
    r.put_fill(dest_at, 64, canary_byte);
    r.put_fill(second, 256, canary_byte);
    auto const first = r.f.now().ps;
    r.launch({.mode = 3, .pixels = 16, .lines = 1, .out_address = dest_at});
    r.run_to(first + cycles_ps(2, reset_hclk_hz));
    if(machine_reset)
    {
      r.f.target->reset(popcorn::reset_kind::software);
      r.f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
    }
    else
    {
      r.pulse_reset();
    }
    CHECK((r.read(cr) & start) == 0);
    CHECK(r.dues().empty() == machine_reset);
    r.write(ocolr, color);
    r.launch({.mode = 3, .pixels = 64, .lines = 1, .out_address = second});
    CHECK(r.dues().size() == (machine_reset ? 1u : 2u));
    r.run_to(first + cycles_ps(16 + 4, reset_hclk_hz));
    CHECK(untouched(r.bytes_at(dest_at, 64)));
    CHECK(untouched(r.bytes_at(second, 256)));
    CHECK((r.read(cr) & start) != 0);
    r.finish();
    CHECK(r.read(isr) == done_flags);
    CHECK(r.bytes_at(second, 256) == repeated(color_bytes(color, 4), 64));
    CHECK(untouched(r.bytes_at(dest_at, 64)));
  }
}

TEST_CASE(
    "a snapshot taken between two lines resumes into a fresh machine and ends at the same time")
{
  rig const r;
  r.write(ocolr, color);
  r.put_fill(dest_at, 8 * 64, canary_byte);
  r.run_to(r.f.now().ps + cycles_ps(7, reset_hclk_hz));
  auto const first = r.f.now().ps;
  r.launch({.mode = 3, .pixels = 16, .lines = 8, .out_address = dest_at});
  r.run_to(first + cycles_ps(62, reset_hclk_hz));
  auto const saved = r.f.target->snapshot();
  auto const due   = r.dues();
  REQUIRE(due == std::vector<std::uint64_t>{first + quarters_ps(260, reset_hclk_hz)});

  r.finish();
  auto const whole = r.bytes_at(dest_at, 8 * 64);
  REQUIRE(r.read(isr) == done_flags);

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  auto const read_back = [&](std::uint32_t at, std::size_t count) {
    std::vector<std::byte> out(count);
    REQUIRE(other.target->mem().read_block(at, out).has_value());
    return out;
  };
  CHECK(untouched(read_back(dest_at + 64 * 2, 64 * 6)));
  CHECK(
      read_back(dest_at, 64 * 2) == std::vector<std::byte>(whole.begin(), whole.begin() + 64 * 2));
  CHECK(dues_of(other) == due);
  auto const model_bytes = [](core::snapshot const& snap) {
    auto const& parts = snap.data().models;
    auto const  found = std::ranges::find(parts, std::string{"DMA2D"}, &core::snapshot_part::owner);
    REQUIRE(found != parts.end());
    return found->data;
  };
  CHECK(model_bytes(other.target->snapshot()) == model_bytes(saved));
  REQUIRE(other.target->mem()
              .write_block(dest_at, std::vector<std::byte>(64 * 2, std::byte{canary_byte}))
              .has_value());
  auto const status_of = [&] {
    auto const word = other.target->mem().read(base + isr, 4);
    REQUIRE(word.has_value());
    return *word;
  };
  auto const run_other = [&](std::uint64_t ps) {
    REQUIRE(
        other
            .run_to_stop(
                {.max_instructions = popcorn::icount{100'000'000},
                 .until_time       = popcorn::vtime{ps}})
            .reason
        == popcorn::stop_reason::time);
  };
  run_other(first + cycles_ps(246, reset_hclk_hz));
  CHECK(status_of() == twif);
  CHECK(dues_of(other) == std::vector<std::uint64_t>{first + quarters_ps(988, reset_hclk_hz)});
  CHECK(
      read_back(dest_at + 64 * 2, 64 * 6)
      == std::vector<std::byte>(whole.begin() + 64 * 2, whole.end()));
  run_other(first + cycles_ps(248, reset_hclk_hz));
  CHECK(untouched(read_back(dest_at, 64 * 2)));
  CHECK(
      read_back(dest_at + 64 * 2, 64 * 6)
      == std::vector<std::byte>(whole.begin() + 64 * 2, whole.end()));
  CHECK(status_of() == done_flags);
  CHECK(dues_of(other).empty());
}

TEST_CASE("a snapshot of a copy with a first burst after START resumes with the same instants")
{
  rig const r;
  r.put(source_at, pattern(256));
  r.put_fill(dest_at, 256, canary_byte);
  auto const first = r.f.now().ps;
  r.launch({.mode = 0, .pixels = 16, .lines = 4, .fg_address = source_at, .out_address = dest_at});
  r.run_to(first + cycles_ps(60, reset_hclk_hz));
  auto const saved = r.f.target->snapshot();
  auto const due   = r.dues();
  REQUIRE(due.size() == 1);

  r.finish();
  auto const whole = r.bytes_at(dest_at, 256);
  REQUIRE(r.read(isr) == done_flags);

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(dues_of(other) == due);
  auto const model_bytes = [](core::snapshot const& snap) {
    auto const& parts = snap.data().models;
    auto const  found = std::ranges::find(parts, std::string{"DMA2D"}, &core::snapshot_part::owner);
    REQUIRE(found != parts.end());
    return found->data;
  };
  CHECK(model_bytes(other.target->snapshot()) == model_bytes(saved));
  other.run_for(1'000'000'000);
  std::vector<std::byte> out(256);
  REQUIRE(other.target->mem().read_block(dest_at, out).has_value());
  CHECK(out == whole);
  CHECK(dues_of(other).empty());
}

TEST_CASE("a routed window destination gets one 4-byte store per word from the DMA master")
{
  rig const r{window_options()};
  auto&     probe = probe_of(r);
  probe.window->set_state({.mode = core::window_mode::open});
  r.write(ocolr, color);
  r.launch(
      {.mode = 3, .pixels = 4, .lines = 2, .out_address = window_start + 0x40, .out_offset = 4});
  r.finish();
  CHECK(r.read(isr) == done_flags);
  using seen = window_probe::seen;
  std::vector<seen> expected;
  for(auto line = 0u; line < 2; ++line)
  {
    for(auto word = 0u; word < 4; ++word)
    {
      expected.push_back(
          {window_start + 0x40 + line * 32 + word * 4, 4, color, initiator::dma, false, true});
    }
  }
  CHECK(probe.stores == expected);
}

TEST_CASE("a window that refuses or hides the store ends in TEIF, a floating one drops it")
{
  struct leg
  {
    core::window_state state;
    std::uint32_t      flags;
  };
  for(auto const& entry : {
          leg{{.mode = core::window_mode::open, .write = false}, teif      },
          leg{{.mode = core::window_mode::closed},               teif      },
          leg{{.mode = core::window_mode::floating},             done_flags}
  })
  {
    CAPTURE(static_cast<int>(entry.state.mode));
    rig const r{window_options()};
    auto&     probe = probe_of(r);
    probe.window->set_state(entry.state);
    r.launch({.mode = 3, .pixels = 4, .lines = 2, .out_address = window_start});
    r.finish();
    CHECK(r.read(isr) == entry.flags);
    CHECK((r.read(cr) & start) == 0);
    CHECK(probe.stores.empty());
  }
}

TEST_CASE("a stopped HCLK holds the START and logs once, strict_peripherals raises")
{
  for(auto const strict : {false, true})
  {
    CAPTURE(strict);
    auto options               = window_options();
    options.strict_peripherals = strict;
    rig const r{std::move(options)};
    auto&     probe = probe_of(r);
    probe.clock->set_hz(probe.clock->domain("hclk"), 0);
    if(strict)
    {
      r.apply({.mode = 3, .out_address = dest_at});
      CHECK_THROWS_AS(r.write(cr, mode(3) | start), popcorn::model_error);
      CHECK(r.read(cr) == mode(3));
    }
    else
    {
      r.launch({.mode = 3, .out_address = dest_at});
      REQUIRE(r.logged.size() == 1);
      CHECK(r.logged[0].reg == "CR");
      CHECK((r.read(cr) & start) != 0);
      r.pulse_reset();
      r.launch({.mode = 3, .out_address = dest_at});
      CHECK(r.logged.size() == 1);
    }
    CHECK(r.dues().empty());
  }
}

TEST_CASE("under TrustZone the DMA2D carries DMA2DSEC and DMA2DPRIV on its block accesses")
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
  constexpr std::uint32_t dst      = 0x2000'2000;
  struct leg
  {
    bool dma_secure;
    bool dma_privileged;
    bool src_privileged;
    bool src_secure;
    bool dst_secure;
    bool copied;
    bool dropped;
    bool event;
  };
  auto const data = pattern(16);
  for(auto const& entry : {
          leg{false, false, true,  true,  false, false, false, true },
          leg{true,  false, true,  true,  true,  false, false, false},
          leg{true,  true,  true,  true,  true,  true,  false, false},
          leg{true,  false, false, true,  true,  true,  false, false},
          leg{false, true,  false, false, true,  true,  true,  true },
  })
  {
    CAPTURE(entry.dma_secure);
    CAPTURE(entry.dma_privileged);
    CAPTURE(entry.src_privileged);
    CAPTURE(entry.dst_secure);
    r.put(src, data);
    r.put_fill(dst, 16, canary_byte);
    secure_set(r, sec_at, sec_mask, entry.dma_secure);
    secure_set(r, priv_at, priv_mask, entry.dma_privileged);
    set_block(r, src, entry.src_secure, entry.src_privileged);
    set_block(r, dst, entry.dst_secure, false);
    REQUIRE(r.bus().write(clear_at, 4, ~0u, secure_priv).has_value());
    r.write(ifcr, all_flags);
    r.launch({.mode = 0, .pixels = 4, .lines = 1, .fg_address = src, .out_address = dst});
    r.finish();
    CHECK(r.read(isr) == done_flags);
    auto const flag = r.f.target->mem().read(flag_at, 4);
    REQUIRE(flag.has_value());
    CHECK(((*flag & flag_mask) != 0) == entry.event);
    auto const out = r.bytes_at(dst, 16);
    if(entry.dropped)
    {
      CHECK(untouched(out));
    }
    else if(entry.copied)
    {
      CHECK(out == data);
    }
    else
    {
      CHECK(out == std::vector<std::byte>(16, std::byte{0}));
    }
  }
}

TEST_CASE("a START written after a poked-off START runs one chain, the old event acts on nothing")
{
  rig const               r;
  constexpr std::uint32_t second_color = 0x1122'3344;
  r.write(ocolr, color);
  r.put_fill(dest_at, 4 * 64, canary_byte);
  auto const first = r.f.now().ps;
  r.launch({.mode = 3, .pixels = 16, .lines = 4, .out_address = dest_at});
  r.run_to(first + cycles_ps(20, reset_hclk_hz));
  auto const restart = r.f.now().ps;
  REQUIRE(r.dues() == std::vector<std::uint64_t>{first + quarters_ps(156, reset_hclk_hz)});
  r.poke(cr, mode(3));
  r.write(ocolr, second_color);
  r.write(cr, mode(3) | start);
  CHECK(r.dues() == std::vector<std::uint64_t>{restart + quarters_ps(52, reset_hclk_hz)});
  r.run_to(first + cycles_ps(41, reset_hclk_hz));
  CHECK(r.bytes_at(dest_at, 64) == repeated(color_bytes(second_color, 4), 16));
  CHECK(untouched(r.bytes_at(dest_at + 64, 192)));
  CHECK(r.dues() == std::vector<std::uint64_t>{restart + quarters_ps(156, reset_hclk_hz)});
  r.run_to(restart + cycles_ps(134, reset_hclk_hz));
  CHECK((r.read(cr) & start) != 0);
  r.run_to(restart + cycles_ps(136, reset_hclk_hz));
  check_done(r);
  CHECK(r.bytes_at(dest_at, 4 * 64) == repeated(color_bytes(second_color, 4), 64));
}

TEST_CASE("an in-place copy reads each line after the writes of the earlier lines, inferred")
{
  rig const  r;
  auto const data = pattern(56);
  r.put(source_at, data);
  auto line_order = data;
  auto whole_read = data;
  for(auto line = 0uz; line < 3; ++line)
  {
    std::vector<std::byte> line_bytes(
        line_order.begin() + 16 * line, line_order.begin() + 16 * line + 16);
    std::ranges::copy(line_bytes, line_order.begin() + 16 * line + 8);
    std::copy_n(data.begin() + 16 * line, 16, whole_read.begin() + 16 * line + 8);
  }
  REQUIRE(line_order != whole_read);
  r.launch(
      {.mode        = 0,
       .pixels      = 8,
       .lines       = 3,
       .fg_format   = 2,
       .fg_address  = source_at,
       .out_address = source_at + 8});
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(source_at, 56) == line_order);
}

TEST_CASE("a copy from flash reads the image through the block path")
{
  rig const               r;
  constexpr std::uint32_t flash_at = 0x0800'0100;
  auto const              image    = r.bytes_at(flash_at, 64);
  REQUIRE_FALSE(untouched(image));
  REQUIRE(image != std::vector<std::byte>(64, std::byte{0}));
  r.put_fill(dest_at, 64, canary_byte);
  r.launch(
      {.mode        = 0,
       .pixels      = 8,
       .lines       = 4,
       .fg_format   = 2,
       .fg_address  = flash_at,
       .out_address = dest_at});
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(dest_at, 64) == image);
}

namespace
{
constexpr std::uint32_t hclk_div2 = 0b1000;
constexpr std::uint32_t hclk_div4 = 0b1001;

auto swapped(std::vector<std::byte> bytes) -> std::vector<std::byte>
{
  for(auto at = 0uz; at + 1 < bytes.size(); at += 2)
  {
    std::swap(bytes[at], bytes[at + 1]);
  }
  return bytes;
}

auto fill_image(std::uint32_t total, std::uint32_t done, std::size_t bytes = 4)
    -> std::vector<std::byte>
{
  std::vector<std::byte> out(total * bytes, std::byte{canary_byte});
  auto const             painted = repeated(color_bytes(color, bytes), done);
  std::ranges::copy(painted, out.begin());
  return out;
}

void run_cycles(rig const& r, std::uint64_t first, std::uint64_t cycles)
{
  r.run_to(first + cycles_ps(cycles, reset_hclk_hz));
  REQUIRE(r.f.now().ps == first + cycles_ps(cycles, reset_hclk_hz));
}

constexpr config fill_four{.mode = 3, .pixels = 16, .lines = 4, .out_address = dest_at};

auto prefilled(rig const& r, config const& c = fill_four) -> std::uint64_t
{
  r.write(ocolr, color);
  r.put_fill(dest_at, 4 * 64, canary_byte);
  auto const first = r.f.now().ps;
  r.launch(c);
  return first;
}

auto check_state(rig const& r, std::uint32_t flags) -> void
{
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == flags);
  CHECK(r.dues().empty());
}
}

namespace
{
struct shape_row
{
  std::string_view           name;
  config                     c;
  std::uint32_t              pixels;
  std::uint32_t              lines;
  std::vector<std::uint64_t> items;
};

struct abort_point
{
  std::uint32_t cycles;
  std::uint32_t bursts;
};

struct abort_row
{
  std::string_view         name;
  config                   c;
  std::uint32_t            pixels;
  std::uint32_t            lines;
  std::vector<abort_point> points;
};

auto written_bytes(rig const& r, std::size_t span) -> std::size_t
{
  auto const bytes = r.bytes_at(dest_at, span);
  auto       count = 0uz;
  while(count < span and bytes[count] != std::byte{canary_byte})
  {
    ++count;
  }
  return count;
}

auto shaped(config c, std::uint32_t pixels, std::uint32_t lines) -> config
{
  c.pixels      = pixels;
  c.lines       = lines;
  c.fg_address  = 0x2000'0000;
  c.bg_address  = 0x2001'0000;
  c.out_address = dest_at;
  return c;
}
}

TEST_CASE(
    "the eight shapes of the timing measurement end L + P N cycles after START and write by "
    "bursts, the PFC to RGB565 and the blend over ARGB8888 by a fit, inferred")
{
  auto const rows = std::vector<shape_row>({
      {"R2M ARGB8888 16x1",                         {.mode = 3, .out_format = 0}, 16, 1, {52, 204} },
      {"R2M ARGB8888 16x8",
       {.mode = 3, .out_format = 0},
       16,                                                                            8,
       {52, 156, 236, 260, 348, 364, 460, 468, 572, 572, 676, 684, 780, 796, 908, 988}             },
      {"R2M ARGB8888 64x4",
       {.mode = 3, .out_format = 0},
       64,                                                                            4,
       {364, 572, 780, 1020, 1196, 1468, 1612, 1884}                                               },
      {"R2M RGB565 16x1",                           {.mode = 3, .out_format = 2}, 16, 1, {38, 176} },
      {"R2M RGB565 16x8",
       {.mode = 3, .out_format = 2},
       16,                                                                            8,
       {38, 118, 176, 198, 260, 278, 344, 358, 428, 438, 512, 518, 596, 598, 680, 764}             },
      {"R2M RGB565 64x4",
       {.mode = 3, .out_format = 2},
       64,                                                                            4,
       {278, 428, 598, 764, 918, 1100, 1238, 1436}                                                 },
      {"M2M ARGB8888 16x1",                         {.mode = 0, .fg_format = 0},  16, 1, {114, 268}},
      {"M2M ARGB8888 16x8",
       {.mode = 0, .fg_format = 0},
       16,                                                                            8,
       {114, 268, 330, 484, 546, 700, 762, 916, 978, 1132, 1194, 1348, 1410, 1564, 1626, 1780}     },
      {"M2M ARGB8888 64x4",
       {.mode = 0, .fg_format = 0},
       64,                                                                            4,
       {762, 916, 1626, 1780, 2490, 2644, 3354, 3508}                                              },
      {"M2M RGB565 16x1",                           {.mode = 0, .fg_format = 2},  16, 1, {6, 160}  },
      {"M2M RGB565 16x8",
       {.mode = 0, .fg_format = 2},
       16,                                                                            8,
       {6, 114, 160, 222, 268, 330, 376, 438, 484, 546, 592, 654, 700, 762, 808, 916}              },
      {"M2M RGB565 64x4",
       {.mode = 0, .fg_format = 2},
       64,                                                                            4,
       {330, 484, 762, 916, 1194, 1348, 1626, 1780}                                                },
      {"PFC ARGB8888 to ARGB8888 16x1",
       {.mode = 1, .fg_format = 0, .out_format = 0},
       16,                                                                            1,
       {164, 268}                                                                                  },
      {"PFC ARGB8888 to ARGB8888 16x8",
       {.mode = 1, .fg_format = 0, .out_format = 0},
       16,                                                                            8,
       {164, 376, 380, 592, 596, 808, 812, 1024, 1028, 1240, 1244, 1456, 1460, 1672, 1676, 1780}   },
      {"PFC ARGB8888 to ARGB8888 64x4",
       {.mode = 1, .fg_format = 0, .out_format = 0},
       64,                                                                            4,
       {812, 1024, 1676, 1888, 2540, 2752, 3404, 3508}                                             },
      {"PFC ARGB8888 to RGB565 16x1",
       {.mode = 1, .fg_format = 0, .out_format = 2},
       16,                                                                            1,
       {112, 238}                                                                                  },
      {"PFC ARGB8888 to RGB565 16x8",
       {.mode = 1, .fg_format = 0, .out_format = 2},
       16,                                                                            8,
       {112, 276, 334, 440, 496, 604, 658, 768, 820, 932, 982, 1096, 1144, 1260, 1306, 1372}       },
      {"PFC ARGB8888 to RGB565 64x4",
       {.mode = 1, .fg_format = 0, .out_format = 2},
       64,                                                                            4,
       {604, 820, 1260, 1468, 1916, 2116, 2572, 2668}                                              },
      {"blend ARGB8888 over ARGB8888 16x1",
       {.mode = 2, .fg_format = 0, .bg_format = 0, .out_format = 0},
       16,                                                                            1,
       {276, 380}                                                                                  },
      {"blend ARGB8888 over ARGB8888 16x8",
       {.mode = 2, .fg_format = 0, .bg_format = 0, .out_format = 0},
       16,                                                                            8,
       {276, 488, 604, 816, 932, 1144, 1260, 1472, 1588, 1800, 1916, 2128, 2244, 2456, 2572, 2676} },
      {"blend ARGB8888 over ARGB8888 64x4",
       {.mode = 2, .fg_format = 0, .bg_format = 0, .out_format = 0},
       64,                                                                            4,
       {1260, 1472, 2572, 2784, 3884, 4096, 5196, 5300}                                            },
      {"blend ARGB8888 over RGB565 to RGB565 16x1",
       {.mode = 2, .fg_format = 0, .bg_format = 2, .out_format = 2},
       16,                                                                            1,
       {168, 272}                                                                                  },
      {"blend ARGB8888 over RGB565 to RGB565 16x8",
       {.mode = 2, .fg_format = 0, .bg_format = 2, .out_format = 2},
       16,                                                                            8,
       {168, 380, 388, 600, 608, 820, 828, 1040, 1048, 1260, 1268, 1480, 1488, 1700, 1708, 1812}   },
      {"blend ARGB8888 over RGB565 to RGB565 64x4",
       {.mode = 2, .fg_format = 0, .bg_format = 2, .out_format = 2},
       64,                                                                            4,
       {828, 1040, 1708, 1920, 2588, 2800, 3468, 3572}                                             },
  });
  for(auto const& row : rows)
  {
    CAPTURE(row.name);
    rig const r;
    r.write(ocolr, color);
    r.put_fill(dest_at, 1024, canary_byte);
    auto const first = r.f.now().ps;
    r.launch(shaped(row.c, row.pixels, row.lines));
    expect_items(r, first, row.items);
    CHECK(r.read(isr) == done_flags);
    CHECK((r.read(cr) & start) == 0);
  }
}

TEST_CASE(
    "a PFC to a narrower output of more than 64 bursts writes its last line before TCIF, inferred")
{
  rig const r;
  r.put_fill(dest_at, 2304, canary_byte);
  auto const first = r.f.now().ps;
  r.launch(shaped({.mode = 1, .fg_format = 0, .out_format = 2}, 128, 9));
  auto const items =
      std::vector<std::uint64_t>{1260, 1468, 2572, 2764, 3884, 4060,  5196,  5356,  6508,
                                 6652, 7820, 7948, 9132, 9244, 10444, 10540, 11740, 11740};
  expect_items(r, first, items);
  CHECK(r.read(isr) == done_flags);
  CHECK((r.read(cr) & start) == 0);
  CHECK(written_bytes(r, 2304) == 2304);
}

TEST_CASE(
    "ABORT writes the bursts whose start is before it, 32 bytes each, in the eight shapes of the "
    "timing measurement, the burst law a fit of the staircase, inferred")
{
  auto const rows = std::vector<abort_row>({
      {"R2M ARGB8888",
       {.mode = 3, .out_format = 0},
       128, 1,
       {{0, 1}, {12, 1}, {13, 2}, {38, 3}, {39, 4}, {194, 15}, {195, 16}, {246, 16}}            },
      {"R2M RGB565",
       {.mode = 3, .out_format = 2},
       128, 1,
       {{9, 0}, {10, 1}, {29, 1}, {30, 2}, {69, 3}, {70, 4}, {149, 7}, {150, 8}, {190, 8}}      },
      {"M2M ARGB8888",
       {.mode = 0, .fg_format = 0},
       128, 1,
       {{1, 0}, {2, 1}, {28, 1}, {29, 2}, {82, 3}, {83, 4}, {406, 15}, {407, 16}, {444, 16}}    },
      {"M2M RGB565",
       {.mode = 0, .fg_format = 2},
       128, 1,
       {{1, 0}, {2, 1}, {28, 1}, {29, 2}, {82, 3}, {83, 4}, {190, 7}, {191, 8}, {228, 8}}       },
      {"PFC ARGB8888 to ARGB8888",
       {.mode = 1, .fg_format = 0, .out_format = 0},
       128, 1,
       {{13, 0}, {14, 1}, {40, 1}, {41, 2}, {94, 3}, {95, 4}, {418, 15}, {419, 16}, {444, 16}}  },
      {"PFC ARGB8888 to RGB565",
       {.mode = 1, .fg_format = 0, .out_format = 2},
       128, 1,
       {{27, 0}, {28, 1}, {68, 1}, {69, 2}, {150, 3}, {151, 4}, {314, 7}, {315, 8}, {342, 8}}   },
      {"blend ARGB8888 over ARGB8888",
       {.mode = 2, .fg_format = 0, .bg_format = 0, .out_format = 0},
       128, 1,
       {{27, 0}, {28, 1}, {68, 1}, {69, 2}, {150, 3}, {151, 4}, {642, 15}, {643, 16}, {668, 16}}},
      {"blend ARGB8888 over RGB565 to RGB565",
       {.mode = 2, .fg_format = 0, .bg_format = 2, .out_format = 2},
       128, 1,
       {{41, 0}, {42, 1}, {96, 1}, {97, 2}, {206, 3}, {207, 4}, {426, 7}, {427, 8}, {452, 8}}   },
  });
  for(auto const& row : rows)
  {
    CAPTURE(row.name);
    rig const r;
    r.write(ocolr, color);
    for(auto const& point : row.points)
    {
      CAPTURE(point.cycles);
      r.pulse_reset();
      r.write(ocolr, color);
      r.put_fill(dest_at, 1024, canary_byte);
      auto const first = r.f.now().ps;
      r.launch(shaped(row.c, row.pixels, row.lines));
      if(point.cycles != 0)
      {
        run_cycles(r, first, point.cycles);
      }
      r.write(cr, mode(row.c.mode) | abort_bit);
      CHECK(written_bytes(r, 1024) == std::size_t{32} * point.bursts);
      CHECK((r.read(cr) & start) == 0);
      CHECK(r.dues().empty());
    }
  }
}

TEST_CASE(
    "SUSP then ABORT leaves the bytes of an ABORT at the same cycle and a resume completes the "
    "transfer, measured on a PFC line, inferred for this fill")
{
  for(auto const& point : {
          abort_point{13, 2},
          abort_point{39, 4}
  })
  {
    CAPTURE(point.cycles);
    for(auto const resume : {false, true})
    {
      CAPTURE(resume);
      rig const r;
      r.write(ocolr, color);
      r.put_fill(dest_at, 1024, canary_byte);
      auto const first = r.f.now().ps;
      r.launch({.mode = 3, .pixels = 128, .lines = 1, .out_address = dest_at});
      run_cycles(r, first, point.cycles);
      r.write(cr, mode(3) | suspend);
      CHECK(written_bytes(r, 1024) == std::size_t{32} * point.bursts);
      r.run_to(r.f.now().ps + cycles_ps(500, reset_hclk_hz));
      if(resume)
      {
        r.write(cr, mode(3));
        r.finish();
        CHECK(r.read(isr) == done_flags);
        CHECK(written_bytes(r, 1024) == 512);
      }
      else
      {
        r.write(cr, mode(3) | suspend | abort_bit);
        CHECK(written_bytes(r, 1024) == std::size_t{32} * point.bursts);
        CHECK((r.read(cr) & start) == 0);
      }
    }
  }
}

TEST_CASE(
    "a line that is not a whole number of 32 byte bursts counts its last burst whole, inferred")
{
  struct row
  {
    config                     c;
    std::vector<abort_point>   points;
    std::vector<std::uint64_t> items;
  };
  auto const rows = std::vector<row>({
      {{.mode = 3, .pixels = 20, .lines = 2, .out_address = dest_at},
       {{0, 1}, {13, 2}, {26, 3}, {39, 4}, {100, 6}},
       {104, 260, 292, 428}       },
      {{.mode = 3, .pixels = 5, .lines = 3, .out_address = dest_at},
       {{0, 1}, {13, 2}, {26, 3}},
       {0, 52, 104, 180, 236, 260}},
      {{.mode = 3, .pixels = 9, .lines = 2, .out_address = dest_at},
       {{0, 1}, {13, 2}, {26, 3}, {39, 4}},
       {52, 156, 236, 316}        },
  });
  for(auto const& entry : rows)
  {
    CAPTURE(entry.c.pixels);
    {
      rig const r;
      r.write(ocolr, color);
      r.put_fill(dest_at, 256, canary_byte);
      auto const first = r.f.now().ps;
      r.launch(entry.c);
      expect_items(r, first, entry.items);
      CHECK(r.read(isr) == done_flags);
    }
    for(auto const& point : entry.points)
    {
      CAPTURE(point.cycles);
      rig const r;
      r.write(ocolr, color);
      r.put_fill(dest_at, 256, canary_byte);
      auto const first = r.f.now().ps;
      r.launch(entry.c);
      if(point.cycles != 0)
      {
        run_cycles(r, first, point.cycles);
      }
      r.write(cr, mode(3) | abort_bit);
      auto const line_bytes = std::size_t{entry.c.pixels} * 4;
      auto const per_line   = (line_bytes + 31) / 32;
      auto const lines_done = point.bursts / per_line;
      auto const rest       = point.bursts % per_line;
      auto const want = lines_done * line_bytes + std::min(line_bytes, std::size_t{32} * rest);
      CHECK(written_bytes(r, 256) == std::min<std::size_t>(want, entry.c.lines * line_bytes));
    }
  }
}

TEST_CASE(
    "an ABORT at an HCLK cycle writes the bursts begun by that cycle and no later one, at a rate "
    "whose cycle is not a whole number of picoseconds")
{
  constexpr std::uint64_t hz = 3'072'000;
  struct row
  {
    std::uint32_t first_burst;
    std::uint32_t cycles;
    std::size_t   bytes;
  };
  for(auto const& entry : {
          row{5, 1, 0 },
          row{5, 2, 32},
          row{8, 1, 0 },
          row{8, 2, 32},
          row{9, 2, 0 },
          row{9, 3, 32}
  })
  {
    CAPTURE(entry.first_burst);
    CAPTURE(entry.cycles);
    rig const r{options_with({.burst = {.copy_first = entry.first_burst}})};
    r.set_rcc("RCC_ICSCR1", "MSIRGSEL", 1);
    r.set_rcc("RCC_ICSCR1", "MSISRANGE", 8);
    r.put(source_at, pattern(32));
    r.put_fill(dest_at, 64, canary_byte);
    auto const first = r.f.now().ps;
    r.launch({.mode = 0, .pixels = 8, .lines = 1, .fg_address = source_at, .out_address = dest_at});
    CHECK(r.dues() == std::vector<std::uint64_t>{first + quarters_ps(entry.first_burst, hz)});
    r.run_to(first + 1'000'000'000'000ull * entry.cycles / hz);
    r.write(cr, mode(0) | abort_bit);
    CHECK(written_bytes(r, 64) == entry.bytes);
  }
}

TEST_CASE(
    "an item due a quarter after an instruction boundary is not taken at that boundary, at a rate "
    "whose cycle is not a whole number of picoseconds")
{
  constexpr std::uint64_t hz = 3'072'000;
  for(auto offset = 0u; offset < 12; ++offset)
  {
    CAPTURE(offset);
    rig const r{
        options_with({.burst = {.bus_latency = 53, .copy_first = 158}}
        )
    };
    r.set_rcc("RCC_ICSCR1", "MSIRGSEL", 1);
    r.set_rcc("RCC_ICSCR1", "MSISRANGE", 8);
    r.run_to(r.f.now().ps + cycles_ps(offset, hz));
    r.put(source_at, pattern(32));
    r.put_fill(dest_at, 64, canary_byte);
    auto const first = r.f.now().ps;
    r.launch({.mode = 0, .pixels = 8, .lines = 1, .fg_address = source_at, .out_address = dest_at});
    REQUIRE(r.dues().size() == 1);
    r.run_to(first + 13'020'830);
    REQUIRE(r.f.now().ps <= first + 13'020'835);
    CHECK(r.read(isr) == 0);
    CHECK(r.dues() == std::vector<std::uint64_t>{first + quarters_ps(161, hz)});
    r.run_to(first + quarters_ps(161, hz) + cycles_ps(1, hz));
    CHECK(r.read(isr) == done_flags);
  }
}

TEST_CASE("RGB888 and ARGB1555 register-to-memory and L8 PFC follow the shape laws, inferred")
{
  struct row
  {
    std::string_view           name;
    config                     c;
    std::vector<std::uint64_t> items;
  };
  auto const rows = std::vector<row>({
      {"R2M RGB888",
       {.mode = 3, .pixels = 16, .lines = 3, .out_format = 1, .out_address = dest_at},
       {80, 202, 238, 324, 368, 482}},
      {"R2M ARGB1555",
       {.mode = 3, .pixels = 16, .lines = 2, .out_format = 3, .out_address = dest_at},
       {38, 118, 176, 260}          },
      {"PFC L8 to ARGB8888",
       {.mode = 1, .pixels = 16, .lines = 2, .fg_format = 5, .out_address = dest_at},
       {80, 212, 292, 316}          },
  });
  for(auto const& entry : rows)
  {
    CAPTURE(entry.name);
    rig const r;
    r.write(ocolr, color);
    auto const first = r.f.now().ps;
    r.launch(entry.c);
    expect_items(r, first, entry.items);
    CHECK((r.read(cr) & start) == 0);
  }
}

TEST_CASE(
    "SUSP freezes the elapsed cycles, writes the bursts begun and resume ends later, inferred")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 21);
  auto const frozen = r.f.now().ps;
  r.write(cr, mode(3) | suspend);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 16));
  CHECK(r.read(cr) == (mode(3) | start | suspend));
  CHECK(r.read(isr) == 0);
  CHECK(r.dues().empty());
  r.run_to(frozen + cycles_ps(1000, reset_hclk_hz));
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 16));
  CHECK(r.read(isr) == 0);

  auto const resumed = r.f.now().ps;
  r.write(cr, mode(3));
  CHECK(r.read(cr) == (mode(3) | start));
  REQUIRE(r.dues() == std::vector<std::uint64_t>{resumed + quarters_ps(72, reset_hclk_hz)});
  r.run_to(resumed + cycles_ps(6, reset_hclk_hz));
  auto const again = r.f.now().ps;
  r.write(cr, mode(3) | suspend);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 24));
  CHECK(r.dues().empty());
  r.run_to(again + cycles_ps(77, reset_hclk_hz));
  auto const last = r.f.now().ps;
  r.write(cr, mode(3));
  REQUIRE(r.dues() == std::vector<std::uint64_t>{last + quarters_ps(48, reset_hclk_hz)});

  auto const end = first + quarters_ps(540, reset_hclk_hz) + (resumed - frozen) + (last - again);
  r.run_to(end - cycles_ps(1, reset_hclk_hz));
  CHECK((r.read(cr) & start) != 0);
  CHECK(r.read(isr) == twif);
  r.run_to(end + cycles_ps(1, reset_hclk_hz));
  check_done(r);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 64));
}

TEST_CASE("ABORT writes the bursts begun and clears START, no TCIF, inferred")
{
  struct row
  {
    std::uint64_t cycles;
    std::uint32_t bursts;
  };
  for(auto const& entry : {
          row{0,  1},
          row{1,  1},
          row{12, 1},
          row{13, 2},
          row{25, 2},
          row{26, 3},
          row{38, 3},
          row{39, 4},
          row{63, 5}
  })
  {
    CAPTURE(entry.cycles);
    rig const  r;
    auto const first = prefilled(r);
    if(entry.cycles != 0)
    {
      run_cycles(r, first, entry.cycles);
    }
    r.write(cr, mode(3) | abort_bit);
    CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 8 * entry.bursts));
    check_state(r, entry.cycles >= 59 ? twif : 0);
    r.finish();
    CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 8 * entry.bursts));
    check_state(r, entry.cycles >= 59 ? twif : 0);
  }
}

TEST_CASE("ABORT of a suspended transfer works and writes no more than the suspend did, inferred")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 21);
  r.write(cr, mode(3) | suspend);
  r.run_to(r.f.now().ps + cycles_ps(500, reset_hclk_hz));
  r.write(cr, mode(3) | suspend | abort_bit);
  check_state(r, 0);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 16));
  r.finish();
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 16));
}

TEST_CASE("ABORT beats SUSP in one write and leaves the next transfer clean, inferred")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 20);
  r.write(cr, mode(3) | suspend | abort_bit);
  check_state(r, 0);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 16));
  r.write(ifcr, all_flags);
  r.put_fill(dest_at, 4 * 64, canary_byte);
  r.write(ocolr, color);
  r.launch(fill_four);
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 64));
}

TEST_CASE(
    "the stopped bursts are those that began, the first burst of RGB565 at 9.5 cycles, inferred")
{
  struct row
  {
    std::uint64_t cycles;
    std::uint32_t bursts;
  };
  rig const r;
  for(auto const& entry : {
          row{0,  0},
          row{9,  0},
          row{10, 1},
          row{29, 1},
          row{30, 2},
          row{50, 3}
  })
  {
    CAPTURE(entry.cycles);
    r.pulse_reset();
    r.write(ifcr, all_flags);
    auto const first = prefilled(
        r, {.mode = 3, .pixels = 16, .lines = 4, .out_format = 2, .out_address = dest_at});
    if(entry.cycles != 0)
    {
      run_cycles(r, first, entry.cycles);
    }
    r.write(cr, mode(3) | abort_bit);
    CHECK(r.bytes_at(dest_at, 4 * 32) == fill_image(64, 16 * entry.bursts, 2));
    check_state(r, entry.cycles >= 44 ? twif : 0);
  }
}

TEST_CASE(
    "a stop under SB writes a whole burst byte-wise, one that ends inside an RGB888 pixel "
    "included, a memory-to-memory stop is one whole burst, inferred")
{
  {
    rig const  r;
    auto const first = prefilled(
        r, {.mode        = 3,
            .pixels      = 16,
            .lines       = 1,
            .out_format  = 1,
            .out_address = dest_at,
            .swap        = true});
    run_cycles(r, first, 5);
    r.write(cr, mode(3) | abort_bit);
    auto const whole = swapped(repeated(color_bytes(color, 3), 16));
    auto       want  = std::vector<std::byte>(48, std::byte{canary_byte});
    std::copy_n(whole.begin(), 32, want.begin());
    CHECK(r.bytes_at(dest_at, 48) == want);
  }
  {
    rig const  r;
    auto const first = prefilled(
        r, {.mode        = 3,
            .pixels      = 16,
            .lines       = 1,
            .out_format  = 1,
            .out_address = dest_at,
            .swap        = true});
    run_cycles(r, first, 4);
    r.write(cr, mode(3) | abort_bit);
    CHECK(untouched(r.bytes_at(dest_at, 48)));
  }
  {
    rig const  r;
    auto const first = prefilled(
        r, {.mode        = 3,
            .pixels      = 16,
            .lines       = 1,
            .out_format  = 1,
            .out_address = dest_at,
            .swap        = true});
    run_cycles(r, first, 5);
    r.write(cr, mode(3) | suspend);
    auto const whole = swapped(repeated(color_bytes(color, 3), 16));
    auto       want  = std::vector<std::byte>(48, std::byte{canary_byte});
    std::copy_n(whole.begin(), 32, want.begin());
    CHECK(r.bytes_at(dest_at, 48) == want);
    r.write(cr, mode(3));
    r.finish();
    check_done(r);
    CHECK(r.bytes_at(dest_at, 48) == swapped(repeated(color_bytes(color, 3), 16)));
  }
  {
    rig const  r;
    auto const first = prefilled(
        r, {.mode        = 3,
            .pixels      = 32,
            .lines       = 1,
            .out_format  = 1,
            .out_address = dest_at,
            .swap        = true});
    run_cycles(r, first, 20);
    r.write(cr, mode(3) | suspend);
    auto const whole = swapped(repeated(color_bytes(color, 3), 32));
    auto       want  = std::vector<std::byte>(96, std::byte{canary_byte});
    std::copy_n(whole.begin(), 64, want.begin());
    CHECK(r.bytes_at(dest_at, 96) == want);
    r.write(cr, mode(3));
    r.finish();
    check_done(r);
    CHECK(r.bytes_at(dest_at, 96) == whole);
  }
  {
    rig const  r;
    auto const data = pattern(14);
    r.put(source_at, data);
    r.put_fill(dest_at, 16, canary_byte);
    auto const first = r.f.now().ps;
    r.launch(
        {.mode        = 0,
         .pixels      = 14,
         .lines       = 1,
         .fg_format   = 5,
         .fg_address  = source_at,
         .out_address = dest_at,
         .swap        = true});
    run_cycles(r, first, 3);
    r.write(cr, mode(0) | suspend);
    auto want = std::vector<std::byte>(16, std::byte{canary_byte});
    std::copy(data.begin(), data.end(), want.begin());
    CHECK(r.bytes_at(dest_at, 16) == want);
    r.write(cr, mode(0));
    r.finish();
    CHECK(r.bytes_at(dest_at, 16) == want);
  }
}

TEST_CASE("a stop of a 4-bit copy writes the whole bytes of the burst begun, inferred")
{
  auto const data = pattern(8);
  for(auto const cycles : {1u, 2u})
  {
    CAPTURE(cycles);
    rig const r;
    r.put(source_at, data);
    r.put_fill(dest_at, 8, canary_byte);
    auto const first = r.f.now().ps;
    r.launch(
        {.mode        = 0,
         .pixels      = 14,
         .lines       = 1,
         .fg_format   = 8,
         .fg_address  = source_at,
         .out_address = dest_at});
    run_cycles(r, first, cycles);
    r.write(cr, mode(0) | abort_bit);
    auto const written = r.bytes_at(dest_at, 8);
    if(cycles == 1)
    {
      CHECK(untouched(written));
    }
    else
    {
      CHECK(
          std::vector<std::byte>(written.begin(), written.begin() + 7)
          == std::vector<std::byte>(data.begin(), data.begin() + 7));
      CHECK(written[7] == std::byte{canary_byte});
    }
  }
}

TEST_CASE("ABORT or SUSP stored while idle abort or hold the next START, inferred")
{
  rig const r;
  r.put_fill(dest_at, 4 * 64, canary_byte);
  r.write(ocolr, color);
  r.apply(fill_four);
  r.write(cr, mode(3) | abort_bit);
  r.write(cr, mode(3) | abort_bit | start);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == 0);
  CHECK(r.dues().empty());
  CHECK(untouched(r.bytes_at(dest_at, 4 * 64)));
  CHECK(r.logged.empty());

  r.write(cr, mode(3) | suspend | abort_bit | start);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.dues().empty());

  r.write(cr, mode(3) | suspend);
  auto const first = r.f.now().ps;
  r.write(cr, mode(3) | suspend | start);
  CHECK(r.read(cr) == (mode(3) | suspend | start));
  CHECK(r.dues().empty());
  r.run_to(first + cycles_ps(300, reset_hclk_hz));
  CHECK(untouched(r.bytes_at(dest_at, 4 * 64)));
  CHECK(r.read(isr) == 0);
  auto const resumed = r.f.now().ps;
  r.write(cr, mode(3));
  CHECK(r.dues() == std::vector<std::uint64_t>{resumed + quarters_ps(52, reset_hclk_hz)});
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 64));
}

TEST_CASE("ABORT clears a START that stays set for an unsupported offset and logs nothing more")
{
  rig const r;
  r.launch({.mode = 0, .pixels = 4, .fg_format = 8, .out_address = dest_at, .out_offset = 3});
  REQUIRE((r.read(cr) & start) != 0);
  CHECK(r.logged.size() == 1);
  r.write(cr, mode(0) | abort_bit);
  CHECK(r.read(cr) == mode(0));
  CHECK(r.logged.size() == 1);
}

TEST_CASE(
    "the watermark sets TWIF with the line LW counted from 1, never for LW 0 or above NL, "
    "measured, the model sets it with the write of that line, the chip later")
{
  constexpr std::array<std::uint64_t, 5> twif_at{0, 236, 348, 460, 540};
  for(auto const mark : {0u, 1u, 3u, 4u, 5u, 65535u})
  {
    CAPTURE(mark);
    rig const  r;
    auto const first = prefilled(
        r, {.mode        = 3,
            .control     = enable_of(twif) | enable_of(tcif),
            .pixels      = 16,
            .lines       = 4,
            .watermark   = mark,
            .out_address = dest_at});
    if(mark >= 1 and mark <= 4)
    {
      auto const due = first + quarters_ps(twif_at[mark], reset_hclk_hz);
      r.run_to(due - cycles_ps(1, reset_hclk_hz));
      CHECK((r.read(isr) & twif) == 0);
      CHECK_FALSE(r.line());
      r.run_to(due + cycles_ps(1, reset_hclk_hz));
      CHECK((r.read(isr) & twif) != 0);
      CHECK(r.line());
      CHECK(r.f.pending(irq_number));
      r.write(ifcr, twif);
      CHECK(r.line() == (mark == 4));
    }
    r.finish();
    CHECK(r.read(isr) == tcif);
    CHECK((r.read(cr) & start) == 0);
  }
}

TEST_CASE("with the reset LW 0 a register-to-memory and a memory-to-memory transfer never set TWIF")
{
  rig const r;
  r.put(dest_at + 0x1000, pattern(4 * 64));
  r.write(ocolr, color);
  r.launch({.mode = 3, .pixels = 16, .lines = 4, .watermark = 0, .out_address = dest_at});
  r.finish();
  CHECK(r.read(isr) == tcif);
  r.write(ifcr, all_flags);
  r.launch(
      {.mode        = 0,
       .pixels      = 16,
       .lines       = 4,
       .watermark   = 0,
       .fg_address  = dest_at + 0x1000,
       .out_address = dest_at});
  r.finish();
  CHECK(r.read(isr) == tcif);
}

TEST_CASE("a line that fails to write does not set TWIF, inferred")
{
  rig const r;
  r.launch({.mode = 3, .pixels = 8, .lines = 2, .out_address = sram_end});
  r.finish();
  check_failed(r);
}

TEST_CASE("DT spaces every 32-bit access by 1 + DT cycles while EN is set, inferred")
{
  struct row
  {
    std::uint32_t enable;
    std::uint32_t dt;
    std::uint64_t first_burst;
    std::uint64_t end;
  };
  for(auto const& entry : {
          row{0, 0,   52,   316  },
          row{0, 7,   52,   316  },
          row{1, 0,   52,   316  },
          row{1, 1,   84,   444  },
          row{1, 2,   116,  572  },
          row{1, 7,   276,  1212 },
          row{1, 255, 8212, 32956}
  })
  {
    CAPTURE(entry.enable);
    CAPTURE(entry.dt);
    rig const r;
    r.write(amtcr, (entry.dt << 8) | entry.enable);
    auto const first = r.f.now().ps;
    r.write(ocolr, color);
    r.launch({.mode = 3, .pixels = 16, .lines = 2, .out_address = dest_at});
    REQUIRE(
        r.dues()
        == std::vector<std::uint64_t>{first + quarters_ps(entry.first_burst, reset_hclk_hz)});
    r.run_to(first + quarters_ps(entry.end, reset_hclk_hz) - cycles_ps(1, reset_hclk_hz));
    CHECK((r.read(cr) & start) != 0);
    r.run_to(first + quarters_ps(entry.end, reset_hclk_hz) + cycles_ps(1, reset_hclk_hz));
    CHECK((r.read(cr) & start) == 0);
  }
}

TEST_CASE(
    "DT adds a cycle per word read and written of every burst, the first burst waits for its "
    "reads, inferred")
{
  constexpr std::array<std::uint64_t, 4> items{102, 352, 402, 652};
  rig const                              r;
  auto const                             first = r.f.now().ps;
  r.write(amtcr, (3u << 8) | 1u);
  r.put(source_at, pattern(64));
  r.launch({.mode = 0, .pixels = 8, .lines = 2, .fg_address = source_at, .out_address = dest_at});
  expect_items(r, first, items);
}

TEST_CASE("a DT written while the transfer runs leaves the instants of the plan, inferred")
{
  constexpr std::array<std::uint64_t, 8> items{84, 252, 300, 420, 476, 588, 652, 796};
  rig const                              r;
  r.write(amtcr, (1u << 8) | 1u);
  auto const first = prefilled(r, {.mode = 3, .pixels = 16, .lines = 4, .out_address = dest_at});
  run_cycles(r, first, 10);
  r.write(amtcr, (3u << 8) | 1u);
  r.write(amtcr, 0);
  expect_items(r, first, items);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 64));
}

TEST_CASE("an HCLK change after START keeps the elapsed cycles and changes the rate, inferred")
{
  constexpr std::uint64_t half = reset_hclk_hz / 2;
  rig const               r;
  auto const first = prefilled(r, {.mode = 3, .pixels = 64, .lines = 2, .out_address = dest_at});
  r.put_fill(dest_at, 2 * 256, canary_byte);
  run_cycles(r, first, 8);
  auto const slowed = r.f.now().ps;
  r.set_rcc("RCC_CFGR2", "HPRE", hclk_div2);
  REQUIRE(r.dues() == std::vector<std::uint64_t>{slowed + quarters_ps(332, half)});
  r.run_to(slowed + cycles_ps(20, half));
  auto const fast = r.f.now().ps;
  CHECK(untouched(r.bytes_at(dest_at, 2 * 256)));
  r.set_rcc("RCC_CFGR2", "HPRE", 0);
  auto const first_end = fast + quarters_ps(252, reset_hclk_hz);
  REQUIRE(r.dues() == std::vector<std::uint64_t>{first_end});
  r.run_to(first_end - cycles_ps(1, reset_hclk_hz));
  CHECK(untouched(r.bytes_at(dest_at, 2 * 256)));
  r.run_to(first_end + cycles_ps(1, reset_hclk_hz));
  CHECK(r.bytes_at(dest_at, 2 * 256) == fill_image(128, 64));
  CHECK(r.dues() == std::vector<std::uint64_t>{first_end + quarters_ps(208, reset_hclk_hz)});
  r.set_rcc("RCC_CFGR2", "HPRE", hclk_div4);
  CHECK(r.dues().size() == 1);
  CHECK(r.dues()[0] > first_end + quarters_ps(208, reset_hclk_hz));
  r.finish();
  check_done(r);
}

TEST_CASE("an HCLK of 0 Hz holds the transfer and the cycles resume with the clock, inferred")
{
  rig const   r{window_options()};
  auto&       probe    = probe_of(r);
  auto const  hclk     = probe.clock->domain("hclk");
  auto* const listener = dynamic_cast<stm32::clock_listener*>(r.f.target->model("DMA2D"));
  REQUIRE(listener != nullptr);
  auto const first = prefilled(r, {.mode = 3, .pixels = 64, .lines = 2, .out_address = dest_at});
  run_cycles(r, first, 8);
  probe.clock->set_hz(hclk, 0);
  listener->on_clock_change();
  CHECK(r.dues().empty());
  CHECK((r.read(cr) & start) != 0);
  r.run_to(r.f.now().ps + cycles_ps(500, reset_hclk_hz));
  CHECK(untouched(r.bytes_at(dest_at, 4 * 64)));
  auto const back = r.f.now().ps;
  probe.clock->set_hz(hclk, reset_hclk_hz);
  listener->on_clock_change();
  CHECK(r.dues() == std::vector<std::uint64_t>{back + quarters_ps(332, reset_hclk_hz)});
  r.finish();
  check_done(r);
}

TEST_CASE("a START with the HCLK stopped waits and runs when the clock returns, inferred")
{
  rig const   r{window_options()};
  auto&       probe    = probe_of(r);
  auto const  hclk     = probe.clock->domain("hclk");
  auto* const listener = dynamic_cast<stm32::clock_listener*>(r.f.target->model("DMA2D"));
  REQUIRE(listener != nullptr);
  probe.clock->set_hz(hclk, 0);
  listener->on_clock_change();
  r.write(ocolr, color);
  r.put_fill(dest_at, 64, canary_byte);
  r.launch({.mode = 3, .pixels = 16, .lines = 1, .out_address = dest_at});
  CHECK(r.dues().empty());
  r.run_to(r.f.now().ps + cycles_ps(500, reset_hclk_hz));
  CHECK((r.read(cr) & start) != 0);
  auto const back = r.f.now().ps;
  probe.clock->set_hz(hclk, reset_hclk_hz);
  listener->on_clock_change();
  CHECK(r.dues() == std::vector<std::uint64_t>{back + quarters_ps(52, reset_hclk_hz)});
  r.finish();
  CHECK(r.bytes_at(dest_at, 64) == fill_image(16, 16));
}

TEST_CASE("a poke of SUSP in CR freezes and thaws the cycles like a write")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 4);
  r.poke(cr, mode(3) | start | suspend);
  CHECK(r.dues().empty());
  r.run_to(r.f.now().ps + cycles_ps(100, reset_hclk_hz));
  auto const back = r.f.now().ps;
  r.poke(cr, mode(3) | start);
  CHECK(r.dues() == std::vector<std::uint64_t>{back + quarters_ps(36, reset_hclk_hz)});
}

TEST_CASE("repeated SUSP and resume leave one pending line and no stale one")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 3);
  for(auto round = 0u; round < 1000; ++round)
  {
    r.write(cr, mode(3) | suspend);
    REQUIRE(r.dues().empty());
    r.write(cr, mode(3));
    REQUIRE(r.dues().size() == 1);
  }
  CHECK(r.dues() == std::vector<std::uint64_t>{first + quarters_ps(52, reset_hclk_hz)});
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 64));
}

TEST_CASE("a machine reset and an RCC reset drop a suspended transfer and its written pixels")
{
  for(auto const machine_reset : {false, true})
  {
    CAPTURE(machine_reset);
    rig const  r;
    auto const first = prefilled(r);
    run_cycles(r, first, 21);
    r.write(cr, mode(3) | suspend);
    if(machine_reset)
    {
      r.f.target->reset(popcorn::reset_kind::software);
      r.f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
    }
    else
    {
      r.pulse_reset();
    }
    CHECK(r.read(cr) == 0);
    CHECK(r.dues().empty());
    r.put_fill(dest_at, 4 * 64, canary_byte);
    r.set_rcc("RCC_CFGR2", "HPRE", hclk_div2);
    r.set_rcc("RCC_CFGR2", "HPRE", 0);
    CHECK(r.dues().empty());
    r.finish();
    CHECK(untouched(r.bytes_at(dest_at, 4 * 64)));
    r.write(ocolr, color);
    r.launch(fill_four);
    r.finish();
    check_done(r);
    CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 64));
  }
}

TEST_CASE("a snapshot of a suspended transfer resumes into a fresh machine, inferred")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 21);
  r.write(cr, mode(3) | suspend);
  auto const saved = r.f.target->snapshot();

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(dues_of(other).empty());
  auto const resumed = other.now().ps;
  REQUIRE(other.target->mem().write(base + cr, 4, mode(3)).has_value());
  CHECK(dues_of(other) == std::vector<std::uint64_t>{resumed + quarters_ps(72, reset_hclk_hz)});
  other.run_for(1'000'000'000);
  std::vector<std::byte> out(4 * 64);
  REQUIRE(other.target->mem().read_block(dest_at, out).has_value());
  CHECK(out == fill_image(64, 64));
}

TEST_CASE("a snapshot of a running transfer restores a pending line that SUSP withdraws")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 21);
  auto const saved = r.f.target->snapshot();

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  REQUIRE(dues_of(other).size() == 1);
  REQUIRE(other.target->mem().write(base + cr, 4, mode(3) | suspend).has_value());
  CHECK(dues_of(other).empty());
}

TEST_CASE("an ABORT or a SUSP whose burst reaches a refused address ends in TEIF, inferred")
{
  for(auto const aborting : {false, true})
  {
    CAPTURE(aborting);
    rig const  r;
    auto const begin = sram_end - 12;
    r.put_fill(begin, 12, canary_byte);
    r.write(ocolr, color);
    auto const first = r.f.now().ps;
    r.launch({.mode = 3, .pixels = 16, .lines = 2, .out_address = begin});
    run_cycles(r, first, 2);
    r.write(cr, mode(3) | (aborting ? abort_bit : suspend));
    CHECK(r.read(isr) == teif);
    CHECK(r.read(cr) == mode(3));
    CHECK(r.dues().empty());
    CHECK(r.bytes_at(begin, 12) == repeated(color_bytes(color, 4), 3));
  }
}

TEST_CASE("a resumed line reads and writes only the bytes after the stopped prefix, inferred")
{
  rig const  r;
  auto const data = pattern(68);
  r.put(source_at, data);
  auto const first = r.f.now().ps;
  r.launch(
      {.mode = 0, .pixels = 16, .lines = 1, .fg_address = source_at, .out_address = source_at + 4});
  run_cycles(r, first, 10);
  r.write(cr, mode(0) | suspend);
  r.write(cr, mode(0));
  r.finish();
  check_done(r);
  auto want = std::vector<std::byte>(data.begin(), data.begin() + 4);
  want.insert(want.end(), data.begin(), data.begin() + 32);
  want.insert(want.end(), data.begin() + 28, data.begin() + 32);
  want.insert(want.end(), data.begin() + 36, data.begin() + 64);
  CHECK(r.bytes_at(source_at, 68) == want);
}

TEST_CASE("an HCLK change while SUSP is set keeps the transfer frozen, inferred")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 21);
  r.write(cr, mode(3) | suspend);
  r.set_rcc("RCC_CFGR2", "HPRE", hclk_div2);
  r.run_to(r.f.now().ps + cycles_ps(50, reset_hclk_hz));
  CHECK(r.dues().empty());
  auto const resumed = r.f.now().ps;
  r.write(cr, mode(3));
  CHECK(r.dues() == std::vector<std::uint64_t>{resumed + quarters_ps(72, reset_hclk_hz / 2)});
  r.finish();
  check_done(r);
  CHECK(r.bytes_at(dest_at, 4 * 64) == fill_image(64, 64));
}

TEST_CASE(
    "an ABORT of a restored suspended transfer writes the prefix of the stored line, inferred")
{
  rig const  r;
  auto const first = prefilled(r);
  run_cycles(r, first, 21);
  r.write(cr, mode(3) | suspend);
  auto const saved = r.f.target->snapshot();

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  std::vector<std::byte> out(4 * 64);
  REQUIRE(other.target->mem().write(base + cr, 4, mode(3) | abort_bit).has_value());
  REQUIRE(other.target->mem().read_block(dest_at, out).has_value());
  CHECK(out == fill_image(64, 16));
}

TEST_CASE("a restored suspended overlapping copy resumes after the stored written prefix, inferred")
{
  rig const  r;
  auto const data = pattern(68);
  r.put(source_at, data);
  auto const first = r.f.now().ps;
  r.launch(
      {.mode = 0, .pixels = 16, .lines = 1, .fg_address = source_at, .out_address = source_at + 4});
  run_cycles(r, first, 10);
  r.write(cr, mode(0) | suspend);
  auto const saved = r.f.target->snapshot();

  stm32_fixture other{popcorn::testing::no_reset, u575(), "rcc_ll", options_of(false)};
  other.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  REQUIRE(other.target->mem().write(base + cr, 4, mode(0)).has_value());
  other.run_for(1'000'000'000);
  r.write(cr, mode(0));
  r.finish();
  std::vector<std::byte> restored(68);
  REQUIRE(other.target->mem().read_block(source_at, restored).has_value());
  CHECK(restored == r.bytes_at(source_at, 68));
}

namespace
{
namespace engine = stm32::dma2d;

constexpr std::string_view firmware_name    = "dma2d_ll";
constexpr std::uint32_t    area_width       = 32;
constexpr std::uint32_t    area_height      = 16;
constexpr std::uint32_t    fill_word        = 0x3A5C;
constexpr std::uint32_t    watermark_line   = 7;
constexpr std::uint32_t    fnv_basis        = 0x811C'9DC5;
constexpr std::uint32_t    fnv_prime        = 0x0100'0193;
constexpr std::uint32_t    fill_words       = area_width * area_height / 2;
constexpr std::uint32_t    abort_fill_lines = area_height / 2;

constexpr std::uint64_t fill_first_burst_end = 118;

constexpr auto fill_end(std::uint32_t lines) -> std::uint64_t
{
  return 92 + 84 * 2 * std::uint64_t{lines};
}

constexpr auto fill_watermark(std::uint32_t line) -> std::uint64_t
{
  return 92 + 84 * 2 * std::uint64_t{line};
}

auto fnv(std::span<std::byte const> bytes) -> std::uint32_t
{
  auto hash = fnv_basis;
  for(auto const byte : bytes)
  {
    hash = (hash ^ std::to_integer<std::uint32_t>(byte)) * fnv_prime;
  }
  return hash;
}

auto bytes_of(std::span<std::uint32_t const> words) -> std::vector<std::byte>
{
  std::vector<std::byte> out;
  for(auto const word : words)
  {
    for(auto lane = 0; lane < 4; ++lane)
    {
      out.push_back(static_cast<std::byte>((word >> (8 * lane)) & 0xFF));
    }
  }
  return out;
}

auto fill_expected(std::uint32_t lines) -> std::vector<std::byte>
{
  std::vector<std::byte> out(std::size_t{lines} * area_width * 2);
  engine::fill_line({.fmt = engine::out_format::rgb565}, fill_word, out);
  return out;
}

auto clut_expected() -> std::array<std::uint32_t, 256>
{
  std::array<std::uint32_t, 256> table{};
  for(auto i = 0u; i < 256; ++i)
  {
    table[i] = 0xFF00'0000u | (i << 16) | ((255u - i) << 8) | ((i * 7u) & 0xFFu);
  }
  return table;
}

struct firmware_rig
{
  firmware_rig() : f{u575(), firmware_name, options_of(false)}
  {
    REQUIRE(
        f.run_to_stop({.max_instructions = popcorn::icount{1'000'000},
                       .until            = popcorn::testing::sym(firmware_name, "main")})
            .reason
        == popcorn::stop_reason::address);
  }

  void enter(std::string_view entry) const
  {
    f.set("pc", popcorn::testing::sym(firmware_name, entry));
  }

  void run() const
  {
    auto const stopped = f.run_to_stop({.max_instructions = popcorn::icount{20'000'000}});
    CAPTURE(stopped.detail);
    REQUIRE(stopped.reason == popcorn::stop_reason::user);
  }

  [[nodiscard]] auto word(std::string_view name, std::uint32_t index = 0) const -> std::uint32_t
  {
    auto const value =
        f.target->mem().read(popcorn::testing::sym(firmware_name, name) + 4 * index, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  [[nodiscard]] auto area(std::string_view name, std::size_t count) const -> std::vector<std::byte>
  {
    std::vector<std::byte> out(count);
    REQUIRE(
        f.target->mem().read_block(popcorn::testing::sym(firmware_name, name), out).has_value());
    return out;
  }

  [[nodiscard]] auto register_word(std::uint32_t offset) const -> std::uint32_t
  {
    auto const value = f.target->mem().read(base + offset, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  [[nodiscard]] auto run_to_launch() const -> std::uint64_t
  {
    REQUIRE(
        f.run_to_stop({.max_instructions = popcorn::icount{1'000'000},
                       .until            = popcorn::testing::sym(firmware_name, "launched")})
            .reason
        == popcorn::stop_reason::address);
    auto const dues = dues_of(f);
    REQUIRE(dues.size() == 1);
    auto const started = dues[0] - quarters_ps(fill_first_burst_end, reset_hclk_hz);
    CHECK(started <= f.now().ps);
    CHECK(f.now().ps - started <= cycles_ps(2, reset_hclk_hz));
    return started;
  }

  [[nodiscard]] auto run_to_time(std::uint64_t at) const -> std::uint32_t
  {
    REQUIRE(
        f.run_to_stop(
             {.max_instructions = popcorn::icount{1'000'000}, .until_time = popcorn::vtime{at}})
            .reason
        == popcorn::stop_reason::time);
    return register_word(isr);
  }

  stm32_fixture f;
};
}

TEST_CASE(
    "the LL firmware fills, converts, blends, loads an L8 CLUT and converts through it to the "
    "bytes and checksums of the engine, TWIF clear at the reset LW 0")
{
  firmware_rig const r;
  r.enter("polled");
  r.run();
  CHECK(r.word("done") == 5);

  auto const fill = fill_expected(area_height);
  CHECK(r.area("fill565", fill.size()) == fill);
  CHECK(r.word("sums", 0) == fnv(fill));

  std::vector<std::byte> literal_fill(fill.size());
  for(auto i = 0u; i < literal_fill.size(); ++i)
  {
    literal_fill[i] = std::byte{i % 2 == 0 ? std::uint8_t{0x5C} : std::uint8_t{0x3A}};
  }
  CHECK(r.area("fill565", literal_fill.size()) == literal_fill);

  std::vector<std::byte> convert(std::size_t{area_width} * area_height * 4);
  for(auto line = 0u; line < area_height; ++line)
  {
    std::array<std::uint32_t, area_width> argb{};
    engine::decode_line(
        {.fmt = engine::in_format::rgb565},
        std::span{fill}.subspan(std::size_t{line} * area_width * 2, area_width * 2), 0, argb);
    engine::encode_line(
        {.fmt = engine::out_format::argb8888}, argb,
        std::span{convert}.subspan(std::size_t{line} * area_width * 4, area_width * 4));
  }
  CHECK(r.area("convert8888", convert.size()) == convert);
  CHECK(r.word("sums", 1) == fnv(convert));

  auto const             back = r.area("back565", fill.size());
  std::vector<std::byte> blended(fill.size());
  for(auto line = 0u; line < area_height; ++line)
  {
    std::array<std::uint32_t, area_width> foreground{};
    std::array<std::uint32_t, area_width> background{};
    std::array<std::uint32_t, area_width> mixed{};
    engine::decode_line(
        {.fmt = engine::in_format::argb8888, .am = engine::alpha_mode::multiply, .alpha = 0x80},
        std::span{convert}.subspan(std::size_t{line} * area_width * 4, area_width * 4), 0,
        foreground);
    engine::decode_line(
        {.fmt = engine::in_format::rgb565},
        std::span{back}.subspan(std::size_t{line} * area_width * 2, area_width * 2), 0, background);
    engine::blend_line(foreground, background, mixed);
    engine::encode_line(
        {.fmt = engine::out_format::rgb565}, mixed,
        std::span{blended}.subspan(std::size_t{line} * area_width * 2, area_width * 2));
  }
  CHECK(r.area("blend565", blended.size()) == blended);
  CHECK(r.word("sums", 2) == fnv(blended));

  auto const table = clut_expected();
  CHECK(r.word("sums", 3) == fnv(bytes_of(table)));
  CHECK(r.area("clut_readback", 1024) == bytes_of(table));

  auto const             l8 = r.area("l8_image", std::size_t{area_width} * area_height);
  std::vector<std::byte> indexed(std::size_t{area_width} * area_height * 4);
  for(auto line = 0u; line < area_height; ++line)
  {
    std::array<std::uint32_t, area_width> argb{};
    engine::decode_line(
        {.fmt = engine::in_format::l8, .clut = table},
        std::span{l8}.subspan(std::size_t{line} * area_width, area_width), 0, argb);
    engine::encode_line(
        {.fmt = engine::out_format::argb8888}, argb,
        std::span{indexed}.subspan(std::size_t{line} * area_width * 4, area_width * 4));
  }
  CHECK(r.area("l8_out", indexed.size()) == indexed);
  CHECK(r.word("sums", 4) == fnv(indexed));

  CHECK(r.word("flags", 0) == tcif);
  CHECK(r.word("flags", 1) == tcif);
  CHECK(r.word("flags", 2) == tcif);
  CHECK(r.word("flags", 3) == ctcif);
  CHECK(r.word("flags", 4) == tcif);
  CHECK(r.register_word(isr) == 0);
}

TEST_CASE("the polled fill of the LL firmware ends 23 + 21 N cycles after START, inferred")
{
  firmware_rig const r;
  r.enter("polled");
  auto const started = r.run_to_launch();
  auto const last    = started + quarters_ps(fill_end(area_height), reset_hclk_hz);
  CHECK(last - started == 173'750'000);
  (void)r.run_to_time(started + cycles_ps(690, reset_hclk_hz));
  CHECK(dues_of(r.f) == std::vector<std::uint64_t>{last});
  CHECK((r.run_to_time(last + cycles_ps(4, reset_hclk_hz)) & tcif) != 0);
  CHECK(dues_of(r.f).empty());
}

TEST_CASE(
    "the LL firmware takes TWIF with the line LW counted from 1 and the end of the fill as a "
    "second interrupt, the model's instant is the write of the line")
{
  firmware_rig const r;
  r.enter("interrupt");
  auto const started       = r.run_to_launch();
  auto const watermark     = started + quarters_ps(fill_watermark(watermark_line), reset_hclk_hz);
  auto const lines_written = [&] {
    auto const bytes = r.area("partial565", std::size_t{area_width} * 2 * area_height);
    auto       lines = 0u;
    for(auto line = 0u; line < area_height; ++line)
    {
      lines += bytes[std::size_t{line} * area_width * 2] != std::byte{0};
    }
    return lines;
  };
  CHECK((r.run_to_time(watermark - cycles_ps(1, reset_hclk_hz)) & twif) == 0);
  CHECK(lines_written() == watermark_line + 1);
  CHECK((r.run_to_time(watermark) & twif) != 0);
  CHECK(lines_written() == watermark_line + 1);
  r.run();
  CHECK(r.word("irq_count") == 2);
  CHECK(r.word("irq_flags", 0) == twif);
  CHECK(r.word("irq_flags", 1) == tcif);
  auto const fill = fill_expected(area_height);
  CHECK(r.word("irq_sum") == fnv(fill));
  CHECK(r.area("partial565", fill.size()) == fill);
  CHECK(r.register_word(isr) == 0);
}

TEST_CASE("the LL firmware suspends a fill, finds it frozen and resumes it to the full image")
{
  firmware_rig const r;
  r.enter("suspend_resume");
  r.run();
  auto const written = r.word("frozen_before");
  CHECK(written > 0);
  CHECK(written < fill_words);
  CHECK(r.word("frozen_after") == written);
  CHECK((r.word("frozen_control") & (start | suspend)) == (start | suspend));
  CHECK((r.word("frozen_flags") & tcif) == 0);
  CHECK(r.word("resumed_flags") == tcif);
  CHECK(r.word("resumed_sum") == fnv(fill_expected(area_height)));
  CHECK((r.register_word(cr) & (start | suspend)) == 0);
}

TEST_CASE("the LL firmware aborts a fill, finds START clear, and runs a second fill")
{
  firmware_rig const r;
  r.enter("abort_run");
  r.run();
  auto const written = r.word("abort_words");
  CHECK(written > 0);
  CHECK(written < fill_words);
  CHECK((r.word("abort_control") & (start | suspend | abort_bit)) == 0);
  CHECK((r.word("abort_flags") & tcif) == 0);
  CHECK(r.word("abort_sum") == fnv(fill_expected(abort_fill_lines)));
}
