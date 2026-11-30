#include "../../../native/src/core/machine_impl.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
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
};

auto options_of(bool strict) -> core::machine_options
{
  auto options               = popcorn::testing::stm32_options();
  options.strict_peripherals = strict;
  return options;
}

struct rig
{
  explicit rig(bool strict = false, popcorn::part_description const& part = u575())
      : f{part, "rcc_ll", options_of(strict)}
  {
    f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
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
    write(fgpfccr, (c.fg_alpha << 16) | c.fg_format);
    write(fgmar, c.fg_address);
    write(fgor, c.fg_offset);
    write(bgpfccr, (c.bg_alpha << 16) | c.bg_format);
    write(bgmar, c.bg_address);
    write(bgor, c.bg_offset);
    write(opfccr, (c.swap ? 0x100u : 0u) | c.out_format);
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

constexpr std::uint32_t no_mode    = 0;
constexpr std::uint32_t every_mode = 0x3F;
constexpr std::uint32_t fg_modes   = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5);
constexpr std::uint32_t bg_modes   = (1u << 2) | (1u << 4);
constexpr std::uint32_t out_modes  = 0x3E;
constexpr std::uint32_t addr_modes = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5);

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
  add("the foreground AM is reserved", fg_modes, [](config& c) { c.fg_alpha = 3; });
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
  add("the background AM is reserved", bg_modes, [](config& c) { c.bg_alpha = 3; });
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
  add("SB with an odd PL for RGB565", every_mode, [](config& c) {
    c.out_format = 2;
    c.pixels     = 7;
    c.swap       = true;
  });
  add("SB with an odd PL for RGB888", every_mode, [](config& c) {
    c.out_format = 1;
    c.fg_format  = 1;
    c.pixels     = 7;
    c.swap       = true;
  });
  add("SB with an odd OMAR", every_mode, [](config& c) {
    c.out_format = 1;
    c.fg_format  = 1;
    c.out_address += 1;
    c.swap = true;
  });
  add("SB with an odd OOR in bytes", every_mode, [](config& c) {
    c.out_format = 2;
    c.out_offset = 3;
    c.bytes      = true;
    c.swap       = true;
  });
  add("SB with an odd OOR in RGB888 pixels", every_mode, [](config& c) {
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
       {cr, 0xFFFF'FFFE, 0x0007'3F46, 0x0000'3F07},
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

TEST_CASE("a START no running block refuses warns once and leaves START set")
{
  rig const r;
  r.launch({.mode = 3, .out_format = 2});
  REQUIRE(r.logged.size() == 1);
  CHECK(r.logged[0].kind == core::log_kind::model_warning);
  CHECK(r.logged[0].peripheral == "DMA2D");
  CHECK(r.logged[0].reg == "CR");
  CHECK((r.read(cr) & start) != 0);
  CHECK(r.read(isr) == 0);
  r.pulse_reset();
  r.launch({.mode = 3, .out_format = 2});
  CHECK(r.logged.size() == 1);
}

TEST_CASE("under strict_peripherals a START raises model_error and leaves the old word")
{
  rig const r{true};
  r.apply({.mode = 3, .out_format = 2});
  CHECK_THROWS_AS(r.write(cr, mode(3) | start), popcorn::model_error);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == 0);
  CHECK_THROWS_AS(r.write(fgpfccr, clut_start | 2), popcorn::model_error);
  CHECK(r.read(fgpfccr) == 0);
  CHECK_THROWS_AS(r.write(bgpfccr, clut_start | 2), popcorn::model_error);
  CHECK(r.read(bgpfccr) == 0);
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

TEST_CASE("a CLUT loading START warns once for both banks and leaves START set")
{
  rig const r;
  r.write(fgpfccr, clut_start | 2);
  REQUIRE(r.logged.size() == 1);
  CHECK(r.logged[0].kind == core::log_kind::model_warning);
  CHECK(r.logged[0].peripheral == "DMA2D");
  CHECK(r.logged[0].reg == "FGPFCCR");
  CHECK((r.read(fgpfccr) & clut_start) != 0);
  CHECK(r.read(isr) == 0);
  r.pulse_reset();
  r.write(bgpfccr, clut_start | 2);
  CHECK(r.logged.size() == 1);
  CHECK((r.read(bgpfccr) & clut_start) != 0);
}

TEST_CASE("a START that meets a running block clears START and sets no flag, inferred")
{
  rig const r;
  r.apply({.mode = 3, .out_format = 2});
  r.poke(fgpfccr, clut_start);
  r.write(cr, mode(3) | abort_bit | suspend | start);
  CHECK(r.read(cr) == mode(3));
  CHECK(r.read(isr) == 0);
  CHECK((r.read(fgpfccr) & clut_start) != 0);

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
  CHECK(r.logged.size() == 1);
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
    "a machine reset and an RCC reset return registers and flags to reset and the CLUT to "
    "zero, inferred")
{
  auto const dirty = [](rig const& r) {
    r.write(fgclut + 8, 0xDEAD'BEEF);
    r.write(bgclut, 0x1234'5678);
    r.write(fgmar, 0x2000'0040);
    r.write(oor, 0x30);
    r.write(cr, enable_of(1u << 4) | mode(2));
    r.poke(isr, 1u << 4);
    REQUIRE(r.line());
  };
  auto const clean = [](rig const& r) {
    for(auto const offset : register_offsets)
    {
      CAPTURE(offset);
      CHECK(r.read(offset) == 0);
    }
    CHECK(r.read(fgclut + 8) == 0);
    CHECK(r.read(bgclut) == 0);
    CHECK(r.peek(bgclut) == 0);
    CHECK_FALSE(r.line());
  };
  {
    rig const r;
    dirty(r);
    r.pulse_reset();
    clean(r);
  }
  {
    rig const r;
    dirty(r);
    r.f.target->reset(popcorn::reset_kind::software);
    clean(r);
  }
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
