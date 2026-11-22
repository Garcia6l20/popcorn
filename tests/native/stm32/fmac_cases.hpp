#pragma once

#include "fmac_engine.hpp"
#include "fmac_rows.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/stm32/board.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fmac_cases
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::address;
using popcorn::icount;
using popcorn::part_description;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::stm32_fixture;
using popcorn::testing::sym;

constexpr std::uint64_t ps_per_s  = 1'000'000'000'000;
constexpr std::uint32_t yempty    = 1u << 0;
constexpr std::uint32_t x1full    = 1u << 1;
constexpr std::uint32_t ovfl      = 1u << 8;
constexpr std::uint32_t unfl      = 1u << 9;
constexpr std::uint32_t rien      = 1u << 0;
constexpr std::uint32_t wien      = 1u << 1;
constexpr std::uint32_t ovflien   = 1u << 2;
constexpr std::uint32_t unflien   = 1u << 3;
constexpr std::uint32_t dmaren    = 1u << 8;
constexpr std::uint32_t dmawen    = 1u << 9;
constexpr std::uint32_t reset_bit = 1u << 16;
constexpr std::uint32_t start     = 1u << 31;
constexpr std::uint64_t samples   = 0x2000'8000;
constexpr std::uint64_t results   = 0x2000'9000;

constexpr auto x1_config(std::uint32_t base, std::uint32_t size, std::uint32_t watermark = 0)
    -> std::uint32_t
{
  return base | (size << 8) | (watermark << 24);
}

constexpr auto y_config(std::uint32_t base, std::uint32_t size, std::uint32_t watermark = 0)
    -> std::uint32_t
{
  return base | (size << 8) | (watermark << 24);
}

constexpr auto param_of(
    std::uint32_t function,
    std::uint32_t p,
    std::uint32_t q  = 0,
    std::uint32_t r  = 0,
    bool          go = true) -> std::uint32_t
{
  return p | (q << 8) | (r << 16) | (function << 24) | (go ? start : 0u);
}

constexpr auto cycles(std::uint64_t count, std::uint64_t hz) -> std::uint64_t
{
  return (count * ps_per_s + hz - 1) / hz;
}

struct rig
{
  std::string_view firmware;
  std::string_view ll_firmware;
  auto (*desc)() -> part_description const&;
  std::uint64_t hclk_hz;
  std::uint32_t write_request;
  std::uint32_t read_request;
};

auto the_rig() -> rig const&;

struct bench
{
  rig const&                     r;
  std::unique_ptr<stm32_fixture> f;
  std::vector<core::log_record>  logged;
  core::hook_handle              sink;

  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;

  explicit bench(rig const& which, bool strict = false) : r{which}
  {
    auto options               = popcorn::testing::stm32_options();
    options.strict_peripherals = strict;
    f = std::make_unique<stm32_fixture>(which.desc(), which.firmware, std::move(options));
    f->set("pc", sym(r.firmware, "idle"));
    sink = f->target->add_log_sink([this](core::log_record const& record) {
      if(record.kind == core::log_kind::model_warning and record.peripheral == "FMAC")
      {
        logged.push_back(record);
      }
    });
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"RCC_AHB1ENR", "FMACEN"}
    });
  }

  [[nodiscard]] auto at(std::string_view peripheral, std::string_view reg) const -> address
  {
    auto const& desc  = f->target->peripheral(peripheral).description();
    auto const  found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    return desc.base + found->offset;
  }

  [[nodiscard]] auto read(std::string_view reg) const -> std::uint32_t
  {
    auto const value = f->target->mem().read(at("FMAC", reg), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void write(std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at("FMAC", reg), 4, value).has_value());
  }

  [[nodiscard]] auto try_write(std::string_view reg, std::uint32_t value) const -> bool
  {
    try
    {
      return f->target->mem().write(at("FMAC", reg), 4, value).has_value();
    }
    catch(popcorn::model_error const&)
    {
      return false;
    }
  }

  void push(std::uint32_t value) const
  {
    write("WDATA", value & 0xFFFFu);
  }

  void push_half(std::uint32_t value) const
  {
    auto&      regs = f->target->peripheral("FMAC");
    auto const done =
        f->target->model("FMAC")->on_write(regs, 0x18, 2, 0, value, {.pc = 0, .now = icount{0}});
    REQUIRE(done.has_value());
  }

  [[nodiscard]] auto pop(std::uint8_t size = 4) const -> std::uint32_t
  {
    auto&      regs  = f->target->peripheral("FMAC");
    auto const value = f->target->model("FMAC")->on_read(
        regs, 0x1C, size, {.pc = 0, .now = icount{0}, .by = popcorn::initiator::cpu});
    REQUIRE(value.has_value());
    return *value;
  }

  [[nodiscard]] auto pop_narrow(std::uint32_t offset, std::uint8_t size) const -> std::uint32_t
  {
    auto&      regs  = f->target->peripheral("FMAC");
    auto const value = f->target->model("FMAC")->on_read(
        regs, offset, size, {.pc = 0, .now = icount{0}, .by = popcorn::initiator::cpu});
    REQUIRE(value.has_value());
    return *value;
  }

  void write_narrow(std::uint32_t offset, std::uint8_t size, std::uint32_t value) const
  {
    auto&      regs = f->target->peripheral("FMAC");
    auto const old  = regs.peek(offset & ~3u);
    auto const done = f->target->model("FMAC")->on_write(
        regs, offset, size, old, value, {.pc = 0, .now = icount{0}});
    REQUIRE(done.has_value());
  }

  [[nodiscard]] auto output() const -> stm32::fmac_output_port&
  {
    auto* const port = f->model_of<stm32::fmac_output_port>("FMAC");
    REQUIRE(port != nullptr);
    return *port;
  }

  [[nodiscard]] auto peek(std::uint32_t where) const -> std::uint32_t
  {
    auto const config = read("YBUFCFG");
    write("YBUFCFG", y_config(where, 1));
    auto const word = pop();
    write("YBUFCFG", config);
    return word;
  }

  void set_rcc(std::string_view reg, std::string_view name, std::uint32_t value) const
  {
    auto const& desc  = f->target->peripheral("RCC").description();
    auto const* found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    auto const bits = std::ranges::find(found->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != found->fields.end());
    auto const mask = ((std::uint32_t{1} << bits->width) - 1u) << bits->lsb;
    auto const at   = desc.base + found->offset;
    auto const old  = f->target->mem().read(at, 4);
    REQUIRE(old.has_value());
    REQUIRE(f->target->mem()
                .write(at, 4, (static_cast<std::uint32_t>(*old) & ~mask) | (value << bits->lsb))
                .has_value());
  }

  [[nodiscard]] auto now_ps() const -> std::uint64_t
  {
    return f->target->virtual_clock().time().ps;
  }

  void idle_to(std::uint64_t ps) const
  {
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{100'000'000}, .until_time = vtime{ps}}).reason
        == stop_reason::time);
  }

  [[nodiscard]] auto cycle_ps(std::uint64_t count) const -> std::uint64_t
  {
    return cycles(count, r.hclk_hz);
  }

  [[nodiscard]] auto dues() const -> std::vector<std::uint64_t>
  {
    auto const& units = f->target->description().peripherals;
    auto const  found =
        std::ranges::find(units, std::string_view{"FMAC"}, &popcorn::peripheral_desc::name);
    REQUIRE(found != units.end());
    auto const                 owner = static_cast<std::uint32_t>(found - units.begin());
    std::vector<std::uint64_t> out;
    for(auto const& event : f->target->snapshot().data().events.pending)
    {
      if(event.id.owner == owner)
      {
        out.push_back(event.due_ps);
      }
    }
    std::ranges::sort(out);
    return out;
  }

  [[nodiscard]] auto first_due() const -> std::uint64_t
  {
    auto const all = dues();
    REQUIRE_FALSE(all.empty());
    return all.front();
  }

  [[nodiscard]] auto irq_number() const -> std::uint32_t
  {
    auto const& irqs = f->target->description().irqs;
    auto const  one  = std::ranges::find(irqs, std::string{"FMAC_IRQn"}, &popcorn::irq_desc::name);
    REQUIRE(one != irqs.end());
    return one->number;
  }

  [[nodiscard]] auto irq_pending() const -> bool
  {
    return f->pending(irq_number());
  }

  void clear_irq() const
  {
    auto const number = irq_number();
    REQUIRE(f->target->mem()
                .write(0xE000'E280u + 4 * (number / 32), 4, 1u << (number % 32))
                .has_value());
  }

  void write_of(std::string_view peripheral, std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at(peripheral, reg), 4, value).has_value());
  }

  [[nodiscard]] auto read_of(std::string_view peripheral, std::string_view reg) const
      -> std::uint32_t
  {
    auto const value = f->target->mem().read(at(peripheral, reg), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void put_half(std::uint64_t where, std::uint16_t value) const
  {
    REQUIRE(f->target->mem().write(where, 2, value).has_value());
  }

  [[nodiscard]] auto half(std::uint64_t where) const -> std::uint16_t
  {
    auto const value = f->target->mem().read(where, 2);
    REQUIRE(value.has_value());
    return static_cast<std::uint16_t>(*value);
  }

  void dma_channel(
      std::size_t   index,
      std::uint32_t transfer1,
      std::uint32_t transfer2,
      std::uint32_t bytes,
      std::uint64_t source,
      std::uint64_t destination) const
  {
    auto const prefix = std::format("GPDMA_C{}", index);
    write_of("GPDMA1", prefix + "TR1", transfer1);
    write_of("GPDMA1", prefix + "TR2", transfer2);
    write_of("GPDMA1", prefix + "BR1", bytes);
    write_of("GPDMA1", prefix + "SAR", static_cast<std::uint32_t>(source));
    write_of("GPDMA1", prefix + "DAR", static_cast<std::uint32_t>(destination));
    write_of("GPDMA1", prefix + "LLR", 0);
    write_of("GPDMA1", prefix + "FCR", (1u << 8) | (1u << 9));
    write_of("GPDMA1", prefix + "CR", 1u);
  }

  [[nodiscard]] auto dma_left(std::size_t index) const -> std::uint32_t
  {
    return read_of("GPDMA1", std::format("GPDMA_C{}BR1", index)) & 0xFFFF;
  }
};

TEST_CASE("RM0456 26.4 and RM0481 21.4: the registers reset to SR 1 and everything else 0")
{
  bench const b{the_rig()};
  CHECK(b.read("SR") == yempty);
  for(auto const* name : {"X1BUFCFG", "X2BUFCFG", "YBUFCFG", "PARAM", "CR", "WDATA"})
  {
    CAPTURE(name);
    CHECK(b.read(name) == 0);
  }
  CHECK(b.dues().empty());
  CHECK_FALSE(b.irq_pending());
}

TEST_CASE("RM0456 26.3.5: FUNC 1 loads P samples into X1 and START clears with the last one")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(16, 8));
  b.write("PARAM", param_of(1, 5));
  CHECK((b.read("PARAM") & start) != 0);
  for(std::uint32_t i = 0; i < 5; ++i)
  {
    CHECK((b.read("PARAM") & start) != 0);
    b.push(0x100 + i);
  }
  CHECK((b.read("PARAM") & start) == 0);
  for(std::uint32_t i = 0; i < 5; ++i)
  {
    CAPTURE(i);
    CHECK(b.peek(16 + i) == 0x100 + i);
  }
  b.push(0x777);
  CHECK(b.peek(16 + 5) == 0x777);
}

TEST_CASE("RM0456 26.3.5: FUNC 1 wraps inside the X1 buffer and leaves the write pointer at N")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(32, 4));
  b.write("PARAM", param_of(1, 6));
  for(std::uint32_t i = 0; i < 6; ++i)
  {
    b.push(0x200 + i);
  }
  CHECK(b.peek(32) == 0x204);
  CHECK(b.peek(33) == 0x205);
  CHECK(b.peek(34) == 0x202);
  CHECK(b.peek(35) == 0x203);
}

TEST_CASE("RM0456 26.3.5: FUNC 2 loads P + Q coefficients at X2_BASE")
{
  bench const b{the_rig()};
  b.write("X2BUFCFG", 64 | (8 << 8));
  b.write("PARAM", param_of(2, 2, 3));
  for(std::uint32_t i = 0; i < 5; ++i)
  {
    b.push(0x1000 * (i + 1));
  }
  CHECK((b.read("PARAM") & start) == 0);
  for(std::uint32_t i = 0; i < 5; ++i)
  {
    CAPTURE(i);
    CHECK(b.peek(64 + i) == 0x1000 * (i + 1));
  }
}

TEST_CASE("RM0456 26.3.5: FUNC 3 loads Y and leaves the read pointer at Y_BASE + N")
{
  bench const b{the_rig()};
  b.write("YBUFCFG", y_config(96, 8));
  b.write("PARAM", param_of(3, 3));
  for(std::uint32_t i = 0; i < 3; ++i)
  {
    b.push(0x300 + i);
  }
  CHECK((b.read("PARAM") & start) == 0);
  CHECK(b.output().push_output(0x55));
  b.idle_to(b.now_ps() + b.cycle_ps(10));
  CHECK((b.read("SR") & yempty) == 0);
  CHECK(b.pop() == 0x55);
  CHECK(b.peek(96) == 0x300);
}

TEST_CASE(
    "RM0456 26.4.6: X1FULL rises exactly 3 HCLK cycles after the last free space is filled and "
    "falls at once")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 4));
  for(std::uint32_t i = 0; i < 3; ++i)
  {
    b.push(i);
  }
  CHECK((b.read("SR") & x1full) == 0);
  CHECK(b.dues().empty());
  auto const begin = b.now_ps();
  b.push(3);
  REQUIRE(b.dues().size() == 1);
  CHECK(b.first_due() == begin + b.cycle_ps(3));
  CHECK((b.read("SR") & x1full) == 0);
  b.idle_to(b.first_due() + b.cycle_ps(1));
  CHECK((b.read("SR") & x1full) != 0);
  b.write("CR", reset_bit);
  CHECK((b.read("SR") & x1full) == 0);
}

TEST_CASE(
    "the 3 cycle flag delay is counted at the HCLK of the state change, an AHB prescaler change "
    "before it gives the new delay")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 1));
  auto const first = b.now_ps();
  b.push(1);
  CHECK(b.first_due() == first + b.cycle_ps(3));
  b.idle_to(b.first_due() + b.cycle_ps(1));
  b.write("CR", reset_bit);
  b.set_rcc("RCC_CFGR2", "HPRE", 0b1000);
  auto const hz     = the_rig().hclk_hz / 2;
  auto const second = b.now_ps();
  b.push(1);
  CHECK(b.first_due() == second + cycles(3, hz));
  b.idle_to(b.first_due() + b.cycle_ps(2));
  b.write("YBUFCFG", y_config(8, 2));
  auto const third = b.now_ps();
  CHECK(b.output().push_output(5));
  CHECK(b.first_due() == third + cycles(3, hz));
}

TEST_CASE(
    "inferred: a FUNC 1 load of fewer samples than X1 holds frees space and X1FULL falls at once")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 2));
  b.push(1);
  b.push(2);
  b.idle_to(b.now_ps() + b.cycle_ps(6));
  CHECK((b.read("SR") & x1full) != 0);
  b.write("PARAM", param_of(1, 1));
  b.push(9);
  CHECK((b.read("SR") & x1full) == 0);
  CHECK(b.dues().empty());
}

TEST_CASE("RM0456 26.3.3: FULL_WM sets the free-space threshold to 2^FULL_WM")
{
  for(std::uint32_t watermark = 0; watermark < 4; ++watermark)
  {
    CAPTURE(watermark);
    bench const b{the_rig()};
    b.write("X1BUFCFG", x1_config(0, 16, watermark));
    auto const threshold = 1u << watermark;
    for(std::uint32_t i = 0; i < 16 - threshold; ++i)
    {
      b.push(i);
    }
    b.idle_to(b.now_ps() + b.cycle_ps(6));
    CHECK((b.read("SR") & x1full) == 0);
    b.push(0x55);
    b.idle_to(b.now_ps() + b.cycle_ps(6));
    CHECK((b.read("SR") & x1full) != 0);
  }
}

TEST_CASE("RM0456 26.3.3: a write to a full X1 sets OVFL, is dropped and leaves the pointer")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(8, 2));
  b.push(0x11);
  b.push(0x22);
  CHECK((b.read("SR") & ovfl) == 0);
  b.push(0x33);
  CHECK((b.read("SR") & ovfl) != 0);
  CHECK(b.peek(8) == 0x11);
  CHECK(b.peek(9) == 0x22);
  b.write("CR", reset_bit);
  CHECK((b.read("SR") & ovfl) == 0);
}

TEST_CASE("RM0456 26.3.4: YEMPTY falls and rises 3 cycles after the output and the read")
{
  bench const b{the_rig()};
  b.write("YBUFCFG", y_config(0, 4));
  auto const begin = b.now_ps();
  CHECK(b.output().push_output(0x42));
  REQUIRE(b.dues().size() == 1);
  CHECK(b.first_due() == begin + b.cycle_ps(3));
  CHECK((b.read("SR") & yempty) != 0);
  b.idle_to(b.first_due() + b.cycle_ps(1));
  CHECK((b.read("SR") & yempty) == 0);
  auto const read_at = b.now_ps();
  CHECK(b.pop() == 0x42);
  REQUIRE(b.dues().size() == 1);
  CHECK(b.first_due() == read_at + b.cycle_ps(3));
  b.idle_to(b.first_due() + b.cycle_ps(1));
  CHECK((b.read("SR") & yempty) != 0);
}

TEST_CASE("RM0456 26.3.4: EMPTY_WM sets the unread-sample threshold to 2^EMPTY_WM")
{
  bench const b{the_rig()};
  b.write("YBUFCFG", y_config(0, 8, 2));
  for(std::uint32_t i = 0; i < 3; ++i)
  {
    CHECK(b.output().push_output(i));
  }
  b.idle_to(b.now_ps() + b.cycle_ps(6));
  CHECK((b.read("SR") & yempty) != 0);
  CHECK(b.output().push_output(3));
  b.idle_to(b.now_ps() + b.cycle_ps(6));
  CHECK((b.read("SR") & yempty) == 0);
}

TEST_CASE(
    "RM0456 26.3.4: a read of an empty Y sets UNFL, returns the word at the pointer and stays")
{
  bench const b{the_rig()};
  b.write("YBUFCFG", y_config(0, 4));
  CHECK(b.output().push_output(0x10));
  CHECK(b.output().push_output(0x20));
  b.idle_to(b.now_ps() + b.cycle_ps(6));
  CHECK(b.pop() == 0x10);
  CHECK(b.pop() == 0x20);
  CHECK((b.read("SR") & unfl) == 0);
  CHECK(b.pop() == 0);
  CHECK((b.read("SR") & unfl) != 0);
  CHECK(b.output().push_output(0x30));
  CHECK(b.pop() == 0x30);
}

TEST_CASE("RM0456 26.3.4: a full Y stalls the output and an unread sample is kept")
{
  bench const b{the_rig()};
  b.write("YBUFCFG", y_config(0, 2));
  CHECK(b.output().push_output(1));
  CHECK(b.output().push_output(2));
  CHECK_FALSE(b.output().push_output(3));
  CHECK(b.pop() == 1);
  CHECK(b.output().push_output(3));
  CHECK(b.pop() == 2);
  CHECK(b.pop() == 3);
}

TEST_CASE("RM0456 26.4.5: PARAM, X1 and Y configuration and the DMA enables are locked while START")
{
  bench const b{the_rig(), true};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(32, 8));
  b.write("X2BUFCFG", 64 | (8 << 8));
  b.write("PARAM", param_of(1, 5));
  CHECK_FALSE(b.try_write("X1BUFCFG", x1_config(0, 4)));
  CHECK(b.read("X1BUFCFG") == x1_config(0, 8));
  CHECK_FALSE(b.try_write("YBUFCFG", y_config(32, 4)));
  CHECK(b.read("YBUFCFG") == y_config(32, 8));
  CHECK_FALSE(b.try_write("PARAM", param_of(1, 6)));
  CHECK(b.read("PARAM") == param_of(1, 5));
  CHECK_FALSE(b.try_write("CR", dmawen));
  CHECK((b.read("CR") & dmawen) == 0);
  CHECK_FALSE(b.try_write("X2BUFCFG", 64 | (4 << 8)));
  CHECK(b.read("X2BUFCFG") == (64 | (8 << 8)));
  CHECK(b.try_write("X2BUFCFG", 70 | (8 << 8)));
  CHECK(b.read("X2BUFCFG") == (70 | (8 << 8)));
}

TEST_CASE("inferred: a locked write logs one warning, a write of START 0 stops the function")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("PARAM", param_of(1, 5));
  b.write("X1BUFCFG", x1_config(0, 4));
  b.write("X1BUFCFG", x1_config(0, 2));
  CHECK(b.logged.size() == 1);
  b.write("PARAM", param_of(1, 5, 0, 0, false));
  CHECK((b.read("PARAM") & start) == 0);
  b.write("X1BUFCFG", x1_config(0, 4));
  CHECK(b.read("X1BUFCFG") == x1_config(0, 4));
}

TEST_CASE(
    "RM0456 26.4.4: CR.RESET clears the pointers, SR and PARAM and keeps the memory and registers")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 4));
  b.write("X2BUFCFG", 64 | (4 << 8));
  b.write("CR", wien | rien);
  b.write("PARAM", param_of(2, 4));
  for(std::uint32_t i = 0; i < 4; ++i)
  {
    b.push(0x4000);
  }
  b.write("PARAM", param_of(1, 5));
  b.push(1);
  b.write("CR", wien | rien | reset_bit);
  CHECK(b.read("SR") == yempty);
  CHECK(b.read("PARAM") == 0);
  CHECK(b.read("CR") == (wien | rien));
  CHECK(b.read("X2BUFCFG") == (64 | (4 << 8)));
  CHECK(b.peek(64) == 0x4000);
  b.push(0x77);
  CHECK(b.peek(0) == 0x77);
}

TEST_CASE(
    "measured, board-checks 21 row 11: the local memory survives CR.RESET and an FMACRST pulse, "
    "the registers do not survive FMACRST")
{
  bench const b{the_rig()};
  b.write("X2BUFCFG", 16 | (4 << 8));
  b.write("PARAM", param_of(2, 4));
  for(std::uint32_t const coefficient : {0x1000u, 0x2000u, 0x3000u, 0x4000u})
  {
    b.push(coefficient);
  }
  b.write("CR", reset_bit);
  CHECK(b.read("X2BUFCFG") == (16 | (4 << 8)));
  CHECK(b.peek(19) == 0x4000);
  popcorn::testing::rcc_reset_pulse(*b.f, "RCC_AHB1RSTR", "FMACRST");
  CHECK(b.read("X2BUFCFG") == 0);
  CHECK(b.peek(16) == 0x1000);
  CHECK(b.peek(19) == 0x4000);
}

TEST_CASE(
    "measured, board-checks 21 row 11: a system reset resets every FMAC register and keeps the "
    "local memory")
{
  bench const b{the_rig()};
  b.write("X2BUFCFG", 16 | (4 << 8));
  b.write("PARAM", param_of(2, 4));
  for(std::uint32_t const coefficient : {0x1000u, 0x2000u, 0x3000u, 0x4000u})
  {
    b.push(coefficient);
  }
  b.write("CR", wien);
  b.f->target->reset(popcorn::reset_kind::software);
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "FMACEN"}
  });
  CHECK(b.read("X2BUFCFG") == 0);
  CHECK(b.read("CR") == 0);
  CHECK(b.peek(16) == 0x1000);
  CHECK(b.peek(19) == 0x4000);
}

TEST_CASE("WIEN holds FMAC_IRQn while X1FULL is low, RIEN while YEMPTY is low")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 2));
  b.write("YBUFCFG", y_config(8, 4));
  b.write("CR", wien);
  CHECK(b.irq_pending());
  b.clear_irq();
  b.push(1);
  b.push(2);
  b.idle_to(b.now_ps() + b.cycle_ps(6));
  b.clear_irq();
  CHECK_FALSE(b.irq_pending());
  b.write("CR", rien);
  b.clear_irq();
  CHECK_FALSE(b.irq_pending());
  CHECK(b.output().push_output(5));
  b.idle_to(b.now_ps() + b.cycle_ps(6));
  CHECK(b.irq_pending());
}

TEST_CASE("OVFLIEN and UNFLIEN hold FMAC_IRQn with their flags, a reset releases it")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 1));
  b.write("YBUFCFG", y_config(8, 2));
  b.write("CR", ovflien | unflien);
  b.clear_irq();
  CHECK_FALSE(b.irq_pending());
  b.push(1);
  CHECK_FALSE(b.irq_pending());
  b.push(2);
  CHECK(b.irq_pending());
  b.clear_irq();
  CHECK(b.irq_pending());
  b.write("CR", ovflien | unflien | reset_bit);
  b.clear_irq();
  CHECK_FALSE(b.irq_pending());
  b.write("X1BUFCFG", x1_config(0, 1));
  static_cast<void>(b.pop());
  CHECK(b.irq_pending());
  b.write("CR", ovflien | unflien | reset_bit);
  b.clear_irq();
  CHECK_FALSE(b.irq_pending());
}

TEST_CASE("a CR.RESET during the 3 cycle delay drops the flag change")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 1));
  b.push(1);
  REQUIRE(b.dues().size() == 1);
  b.write("CR", reset_bit);
  CHECK(b.dues().empty());
  b.idle_to(b.now_ps() + b.cycle_ps(10));
  CHECK((b.read("SR") & x1full) == 0);
}

TEST_CASE("a snapshot taken during the 3 cycle delay ends it on time in a never-reset machine")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 1));
  b.push(1);
  auto const    due     = b.first_due();
  auto const    bytes   = core::encode_snapshot(b.f->target->snapshot().data());
  auto          options = popcorn::testing::stm32_options();
  stm32_fixture fresh{
      popcorn::testing::no_reset, the_rig().desc(), the_rig().firmware, std::move(options)};
  fresh.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  REQUIRE(
      fresh
          .run_to_stop(
              {.max_instructions = icount{100'000'000}, .until_time = vtime{due + 1'000'000}})
          .reason
      == stop_reason::time);
  auto&      regs  = fresh.target->peripheral("FMAC");
  auto const found = popcorn::find_register(regs.description(), "SR");
  CHECK((regs.peek(found->offset) & x1full) != 0);
}

TEST_CASE("a byte access to CR logs one warning, a halfword write to WDATA is a sample")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 4));
  b.write("YBUFCFG", y_config(8, 4));
  b.write_narrow(0x10, 1, 0x3);
  CHECK(b.read("CR") == 0);
  CHECK(b.logged.size() == 1);
  b.push_half(0xABCD);
  CHECK(b.peek(0) == 0xABCD);
  CHECK(b.pop(2) == 0);
  CHECK(b.logged.size() == 1);
  b.write("CR", 0);
}

TEST_CASE("under strict_peripherals a byte read of SR raises")
{
  bench const b{the_rig(), true};
  CHECK_THROWS_AS(static_cast<void>(b.pop_narrow(0x14, 1)), popcorn::model_error);
}

TEST_CASE("inferred: a reserved FUNC clears START with one warning, a filter FUNC keeps it")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("X2BUFCFG", 64 | (8 << 8));
  b.write("YBUFCFG", y_config(32, 8));
  b.write("PARAM", param_of(5, 2));
  CHECK((b.read("PARAM") & start) == 0);
  b.write("PARAM", param_of(0, 2));
  CHECK(b.logged.size() == 1);
  b.write("PARAM", param_of(8, 2, 0, 0));
  CHECK((b.read("PARAM") & start) != 0);
  CHECK(b.logged.size() == 1);
  b.write("PARAM", param_of(8, 2, 0, 0, false));
  b.write("PARAM", param_of(9, 2, 1, 0));
  CHECK((b.read("PARAM") & start) != 0);
  CHECK(b.logged.size() == 1);
}

TEST_CASE("inferred: a buffer that does not fit the local memory is refused at its first use")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(250, 16));
  b.push(1);
  CHECK(b.logged.size() == 1);
  b.write("X1BUFCFG", x1_config(0, 0));
  b.push(1);
  CHECK(b.logged.size() == 1);
  CHECK((b.read("SR") & ovfl) == 0);
}

TEST_CASE("a write to SR or RDATA changes nothing and WDATA reads 0")
{
  bench const b{the_rig()};
  b.write("SR", 0xFFFF'FFFF);
  b.write("RDATA", 0x1234);
  b.write("WDATA", 0);
  CHECK(b.read("SR") == yempty);
  CHECK(b.read("WDATA") == 0);
}

TEST_CASE("RM0456 26.3.7: DMAWEN moves a buffer into X1 through the write request")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  b.write("X1BUFCFG", x1_config(40, 16));
  b.write("CR", dmawen);
  for(std::uint32_t i = 0; i < 8; ++i)
  {
    b.put_half(samples + 2 * i, static_cast<std::uint16_t>(0x500 + i));
  }
  b.dma_channel(
      0, 0x10009, the_rig().write_request | (1u << 10), 16, samples, b.at("FMAC", "WDATA"));
  b.idle_to(b.now_ps() + b.cycle_ps(400));
  CHECK(b.dma_left(0) == 0);
  for(std::uint32_t i = 0; i < 8; ++i)
  {
    CAPTURE(i);
    CHECK(b.peek(40 + i) == 0x500 + i);
  }
}

TEST_CASE("RM0456 26.3.7: DMAREN moves the Y samples to memory through the read request")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  b.write("YBUFCFG", y_config(0, 8));
  b.write("CR", dmaren);
  for(std::uint32_t i = 0; i < 4; ++i)
  {
    b.put_half(results + 2 * i, 0xDEAD);
  }
  b.dma_channel(1, 0x90001, the_rig().read_request, 8, b.at("FMAC", "RDATA"), results);
  for(std::uint32_t i = 0; i < 4; ++i)
  {
    CHECK(b.output().push_output(static_cast<std::int16_t>(0x600 + i)));
    b.idle_to(b.now_ps() + b.cycle_ps(100));
  }
  CHECK(b.dma_left(1) == 0);
  for(std::uint32_t i = 0; i < 4; ++i)
  {
    CAPTURE(i);
    CHECK(b.half(results + 2 * i) == 0x600 + i);
  }
}

TEST_CASE("DMAWEN 0 and DMAREN 0 raise no request: channels set up on both signals move nothing")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(16, 4));
  b.put_half(samples, 0x1111);
  b.put_half(results, 0xDEAD);
  b.dma_channel(
      0, 0x10009, the_rig().write_request | (1u << 10), 2, samples, b.at("FMAC", "WDATA"));
  b.dma_channel(1, 0x90001, the_rig().read_request, 2, b.at("FMAC", "RDATA"), results);
  CHECK(b.output().push_output(7));
  b.idle_to(b.now_ps() + b.cycle_ps(100));
  CHECK(b.dma_left(0) == 2);
  CHECK(b.dma_left(1) == 2);
  CHECK(b.half(results) == 0xDEAD);
}

namespace filter
{
using stm32::fmac_mac;

inline void load_x2(
    bench const&                     b,
    std::uint32_t                    base,
    std::vector<std::int16_t> const& coefficients,
    std::uint32_t                    feedback = 0)
{
  b.write("X2BUFCFG", base | (static_cast<std::uint32_t>(coefficients.size()) << 8));
  b.write(
      "PARAM", param_of(2, static_cast<std::uint32_t>(coefficients.size()) - feedback, feedback));
  for(auto const c : coefficients)
  {
    b.push(static_cast<std::uint16_t>(c));
  }
}

inline auto fir_outputs(
    std::vector<std::int16_t> const& b,
    std::vector<std::int16_t> const& samples,
    unsigned                         gain,
    bool                             clip) -> std::vector<std::int16_t>
{
  std::vector<std::int16_t> out;
  for(std::size_t n = b.size() - 1; n < samples.size(); ++n)
  {
    std::vector<std::int16_t> window;
    for(std::size_t k = 0; k < b.size(); ++k)
    {
      window.push_back(samples[n - k]);
    }
    out.push_back(fmac_mac(b, window, {}, {}, gain, clip).value);
  }
  return out;
}

inline auto iir_outputs(
    std::vector<std::int16_t> const& b,
    std::vector<std::int16_t> const& a,
    std::vector<std::int16_t> const& samples,
    std::vector<std::int16_t>        history,
    unsigned                         gain) -> std::vector<std::int16_t>
{
  std::vector<std::int16_t> out;
  for(std::size_t n = b.size() - 1; n < samples.size(); ++n)
  {
    std::vector<std::int16_t> window;
    for(std::size_t k = 0; k < b.size(); ++k)
    {
      window.push_back(samples[n - k]);
    }
    std::vector<std::int16_t> recent;
    for(std::size_t k = 0; k < a.size(); ++k)
    {
      recent.push_back(history[history.size() - 1 - k]);
    }
    auto const value = fmac_mac(b, window, a, recent, gain, false).value;
    out.push_back(value);
    history.push_back(value);
  }
  return out;
}
}

TEST_CASE(
    "measured, board-checks 21 row 10: a FIR output is stored 2 x P HCLK cycles after the Pth "
    "sample and YEMPTY falls 3 cycles later, for P 1, 2, 4 and 8")
{
  for(std::uint32_t p : {1u, 2u, 4u, 8u})
  {
    CAPTURE(p);
    bench const               b{the_rig()};
    std::vector<std::int16_t> coefficients;
    for(std::uint32_t k = 0; k < p; ++k)
    {
      coefficients.push_back(static_cast<std::int16_t>(0x1000 + 0x100 * k));
    }
    b.write("X1BUFCFG", x1_config(0, 16));
    b.write("YBUFCFG", y_config(32, 8));
    filter::load_x2(b, 64, coefficients);
    b.write("PARAM", param_of(8, p, 0, 1));
    for(std::uint32_t k = 0; k + 1 < p; ++k)
    {
      b.push(0x2000);
      CHECK(b.dues().empty());
    }
    auto const begin = b.now_ps();
    b.push(0x2000);
    REQUIRE(b.dues().size() == 1);
    CHECK(b.first_due() == begin + b.cycle_ps(2 * p));
    CHECK((b.read("SR") & yempty) != 0);
    b.idle_to(b.first_due() + b.cycle_ps(1));
    REQUIRE(b.dues().size() == 1);
    CHECK(b.first_due() == begin + b.cycle_ps(2 * p + 3));
    b.idle_to(b.first_due() + b.cycle_ps(1));
    CHECK((b.read("SR") & yempty) == 0);
  }
}

TEST_CASE(
    "the output latency is counted at the HCLK of the starting write: an AHB prescaler change "
    "between two outputs of a running FIR gives the new latency")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(16, 8));
  filter::load_x2(b, 32, {0x1000, 0x2000});
  b.write("PARAM", param_of(8, 2, 0, 0));
  b.push(0x1000);
  auto const first = b.now_ps();
  b.push(0x2000);
  CHECK(b.first_due() == first + b.cycle_ps(4));
  b.idle_to(b.first_due() + b.cycle_ps(6));
  b.set_rcc("RCC_CFGR2", "HPRE", 0b1000);
  auto const hz     = the_rig().hclk_hz / 2;
  auto const second = b.now_ps();
  b.push(0x3000);
  CHECK(b.first_due() == second + cycles(4, hz));
}

TEST_CASE(
    "measured, board-checks 21 row 10: an IIR output is stored 2 x (P + Q) HCLK cycles after the "
    "Pth sample, for P = Q = 1 and 4")
{
  for(std::uint32_t p : {1u, 4u})
  {
    CAPTURE(p);
    bench const b{the_rig()};
    b.write("X1BUFCFG", x1_config(0, 16));
    b.write("YBUFCFG", y_config(32, 16));
    b.write("PARAM", param_of(3, p));
    for(std::uint32_t k = 0; k < p; ++k)
    {
      b.push(0);
    }
    filter::load_x2(b, 64, std::vector<std::int16_t>(2 * p, 0x0400), p);
    b.write("PARAM", param_of(9, p, p, 0));
    for(std::uint32_t k = 0; k + 1 < p; ++k)
    {
      b.push(0x1000);
    }
    auto const begin = b.now_ps();
    b.push(0x1000);
    REQUIRE(b.dues().size() == 1);
    CHECK(b.first_due() == begin + b.cycle_ps(2 * (p + p)));
  }
}

TEST_CASE(
    "RM0456 26.3.11 Figure 117: P 4, X1 of 6, Y of 2, thresholds 1, X1 preloaded with 4 samples, "
    "the outputs come in order, X1FULL and the read interrupt follow the buffers")
{
  bench const                     b{the_rig()};
  std::vector<std::int16_t> const taps{0x1000, 0x2000, 0x3000, 0x0400};
  std::vector<std::int16_t> const samples{0x0800, 0x1000, 0x1800, 0x2000,
                                          0x2800, 0x3000, 0x3800, 0x0400};
  b.write("X1BUFCFG", x1_config(0, 6));
  b.write("YBUFCFG", y_config(16, 2));
  filter::load_x2(b, 32, taps);
  b.write("PARAM", param_of(1, 4));
  for(std::size_t k = 0; k < 4; ++k)
  {
    b.push(static_cast<std::uint16_t>(samples[k]));
  }
  b.write("CR", rien);
  b.write("PARAM", param_of(8, 4, 0, 0));
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  CHECK((b.read("SR") & yempty) == 0);
  CHECK(b.irq_pending());
  b.push(static_cast<std::uint16_t>(samples[4]));
  b.push(static_cast<std::uint16_t>(samples[5]));
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  b.push(static_cast<std::uint16_t>(samples[6]));
  b.push(static_cast<std::uint16_t>(samples[7]));
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  CHECK((b.read("SR") & x1full) != 0);
  auto const want = filter::fir_outputs(taps, samples, 0, false);
  for(std::size_t k = 0; k < want.size(); ++k)
  {
    CAPTURE(k);
    CHECK(static_cast<std::int16_t>(b.pop()) == want[k]);
    b.idle_to(b.now_ps() + b.cycle_ps(40));
  }
  CHECK((b.read("SR") & (ovfl | unfl)) == 0);
}

TEST_CASE("a FIR gives the outputs of fmac_mac on the sliding window, for the gains 0, 2 and 5")
{
  for(std::uint32_t gain : {0u, 2u, 5u})
  {
    CAPTURE(gain);
    bench const                     b{the_rig()};
    std::vector<std::int16_t> const coefficients{0x1000, -0x2000, 0x3000, 0x0400};
    std::vector<std::int16_t>       samples;
    for(int i = 0; i < 10; ++i)
    {
      samples.push_back(static_cast<std::int16_t>(0x0800 * (i + 1) - 0x1000 * (i % 3)));
    }
    b.write("X1BUFCFG", x1_config(0, 8));
    b.write("YBUFCFG", y_config(16, 16));
    filter::load_x2(b, 40, coefficients);
    b.write("PARAM", param_of(8, 4, 0, gain));
    auto const want = filter::fir_outputs(coefficients, samples, gain, false);
    for(auto const sample : samples)
    {
      b.push(static_cast<std::uint16_t>(sample));
      b.idle_to(b.now_ps() + b.cycle_ps(20));
    }
    for(auto const value : want)
    {
      CHECK(static_cast<std::int16_t>(b.pop()) == value);
    }
    b.idle_to(b.now_ps() + b.cycle_ps(10));
    CHECK((b.read("SR") & yempty) != 0);
  }
}

TEST_CASE(
    "measured, board-checks 21 row 11: a FIR on the X2 coefficient 0x4000 gives 0x2000 for an "
    "impulse of 0x4000 after CR.RESET, an FMACRST pulse and a system reset")
{
  for(int kind = 0; kind < 3; ++kind)
  {
    CAPTURE(kind);
    bench const b{the_rig()};
    filter::load_x2(b, 16, {0x1000, 0x2000, 0x3000, 0x4000});
    if(kind == 0)
    {
      b.write("CR", reset_bit);
    }
    else if(kind == 1)
    {
      popcorn::testing::rcc_reset_pulse(*b.f, "RCC_AHB1RSTR", "FMACRST");
    }
    else
    {
      b.f->target->reset(popcorn::reset_kind::software);
      popcorn::testing::enable_clocks(
          *b.f->target, {
                            {"RCC_AHB1ENR", "FMACEN"}
      });
    }
    b.write("X1BUFCFG", x1_config(0, 8));
    b.write("X2BUFCFG", 16 | (4 << 8));
    b.write("YBUFCFG", y_config(32, 4));
    b.write("PARAM", param_of(8, 4, 0, 0));
    b.push(0x4000);
    b.push(0);
    b.push(0);
    b.push(0);
    b.idle_to(b.now_ps() + b.cycle_ps(30));
    CHECK(b.pop() == 0x2000);
  }
}

TEST_CASE(
    "an IIR starts its feedback at Y_BASE + Q and gives the outputs of fmac_mac with the stored "
    "outputs")
{
  bench const                     b{the_rig()};
  std::vector<std::int16_t> const feed_forward{0x2000, 0x1000};
  std::vector<std::int16_t> const feedback{0x1000, 0x0800};
  std::vector<std::int16_t>       samples;
  for(int i = 0; i < 8; ++i)
  {
    samples.push_back(static_cast<std::int16_t>(0x1000 + 0x300 * i));
  }
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(48, 12));
  b.write("PARAM", param_of(3, 2));
  b.push(0x0100);
  b.push(0x0200);
  filter::load_x2(b, 80, {0x2000, 0x1000, 0x1000, 0x0800}, 2);
  b.write("PARAM", param_of(9, 2, 2, 1));
  auto const want = filter::iir_outputs(feed_forward, feedback, samples, {0x0100, 0x0200}, 1);
  for(auto const sample : samples)
  {
    b.push(static_cast<std::uint16_t>(sample));
    b.idle_to(b.now_ps() + b.cycle_ps(30));
  }
  for(auto const value : want)
  {
    CHECK(static_cast<std::int16_t>(b.pop()) == value);
  }
  b.write("PARAM", param_of(9, 2, 2, 1, false));
  CHECK(b.peek(48 + 2) == static_cast<std::uint16_t>(want[0]));
}

TEST_CASE(
    "measured, board-checks 21 row 9: an IIR with Q = P and a FIR with P = 1 start, the first "
    "output comes after exactly P samples")
{
  for(std::uint32_t p : {1u, 2u})
  {
    CAPTURE(p);
    bench const b{the_rig()};
    b.write("X1BUFCFG", x1_config(0, 8));
    b.write("YBUFCFG", y_config(16, 8));
    std::vector<std::int16_t> coefficients(2 * p, 0x0400);
    filter::load_x2(b, 32, coefficients, p);
    b.write("PARAM", param_of(9, p, p, 0));
    for(std::uint32_t k = 0; k + 1 < p; ++k)
    {
      b.push(0x1000);
      CHECK(b.dues().empty());
    }
    b.push(0x1000);
    CHECK(b.dues().size() == 1);
  }
}

TEST_CASE("a filter waits for X1 samples, no OVFL or UNFL, and an output waits for a free Y space")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(16, 1));
  filter::load_x2(b, 32, {0x4000, 0x0000});
  b.write("PARAM", param_of(8, 2, 0, 0));
  b.push(1);
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  CHECK(b.dues().empty());
  b.push(0x1000);
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  b.push(0x2000);
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  CHECK(b.dues().empty());
  CHECK((b.read("SR") & yempty) == 0);
  auto const at = b.now_ps();
  CHECK(static_cast<std::int16_t>(b.pop()) == 0x0800);
  REQUIRE(b.dues().size() >= 1);
  CHECK(b.dues().front() == at + b.cycle_ps(3));
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  CHECK(static_cast<std::int16_t>(b.pop()) == 0x1000);
  CHECK((b.read("SR") & (ovfl | unfl)) == 0);
}

TEST_CASE(
    "an overflow while the filter is stalled drops the sample and later outputs use the kept ones")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 5));
  b.write("YBUFCFG", y_config(16, 1));
  filter::load_x2(b, 32, {0x4000, 0x2000});
  b.write("PARAM", param_of(8, 2, 0, 0));
  std::vector<std::int16_t> accepted;
  for(std::int16_t sample : {0x1000, 0x2000, 0x3000, 0x0400, 0x0800, 0x0C00, 0x0100})
  {
    b.push(static_cast<std::uint16_t>(sample));
    b.idle_to(b.now_ps() + b.cycle_ps(40));
  }
  CHECK((b.read("SR") & ovfl) != 0);
  std::vector<std::int16_t> const kept{0x1000, 0x2000, 0x3000, 0x0400, 0x0800};
  auto const                      want = filter::fir_outputs({0x4000, 0x2000}, kept, 0, false);
  for(auto const value : want)
  {
    CHECK(static_cast<std::int16_t>(b.pop()) == value);
    b.idle_to(b.now_ps() + b.cycle_ps(40));
  }
}

TEST_CASE(
    "measured, board-checks 22 row 17: an accumulator overflow sets SAT, sticky until CR.RESET, "
    "and CLIPEN saturates or wraps the output")
{
  for(bool clip : {false, true})
  {
    CAPTURE(clip);
    bench const b{the_rig()};
    b.write("X1BUFCFG", x1_config(0, 20));
    b.write("YBUFCFG", y_config(32, 8));
    std::vector<std::int16_t> const coefficients(16, 0x7FFF);
    filter::load_x2(b, 64, coefficients);
    b.write("CR", clip ? (1u << 15) : 0u);
    b.write("PARAM", param_of(8, 16, 0, 0));
    for(int i = 0; i < 16; ++i)
    {
      b.push(0x7FFF);
    }
    b.idle_to(b.now_ps() + b.cycle_ps(80));
    CHECK((b.read("SR") & (1u << 10)) != 0);
    CHECK(static_cast<std::uint16_t>(b.pop()) == 0xFFE0);
    CHECK((b.read("SR") & (1u << 10)) != 0);
    for(int i = 0; i < 9; ++i)
    {
      b.push(0);
      b.idle_to(b.now_ps() + b.cycle_ps(80));
      static_cast<void>(b.pop());
    }
    CHECK((b.read("SR") & (1u << 10)) != 0);
    b.write("CR", reset_bit | (clip ? (1u << 15) : 0u));
    CHECK((b.read("SR") & (1u << 10)) == 0);
  }
}

TEST_CASE("CLIPEN saturates an out-of-range output and CLIPEN 0 wraps it, neither sets SAT")
{
  for(bool clip : {false, true})
  {
    CAPTURE(clip);
    bench const b{the_rig()};
    b.write("X1BUFCFG", x1_config(0, 4));
    b.write("YBUFCFG", y_config(16, 4));
    filter::load_x2(b, 32, {0x7FFF});
    b.write("CR", clip ? (1u << 15) : 0u);
    b.write("PARAM", param_of(8, 1, 0, 7));
    b.push(0x7FFF);
    b.idle_to(b.now_ps() + b.cycle_ps(20));
    CHECK(static_cast<std::uint16_t>(b.pop()) == (clip ? 0x7FFFu : 0xFF00u));
    CHECK((b.read("SR") & (1u << 10)) == 0);
  }
}

TEST_CASE(
    "inferred: START cleared during an output lets it finish and stops, a later sample starts "
    "nothing")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(16, 4));
  filter::load_x2(b, 32, {0x4000, 0x0000, 0x0000, 0x0000});
  b.write("PARAM", param_of(8, 4, 0, 0));
  for(int i = 0; i < 4; ++i)
  {
    b.push(0x2000);
  }
  CHECK(b.dues().size() == 1);
  b.write("PARAM", param_of(8, 4, 0, 0, false));
  b.idle_to(b.now_ps() + b.cycle_ps(30));
  CHECK(static_cast<std::int16_t>(b.pop()) == 0x1000);
  b.push(0x2000);
  b.idle_to(b.now_ps() + b.cycle_ps(30));
  CHECK((b.read("SR") & yempty) != 0);
}

TEST_CASE("a CR.RESET during an output drops it: no output arrives, SAT and the filter are cleared")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(16, 4));
  filter::load_x2(b, 32, {0x4000, 0x0000});
  b.write("PARAM", param_of(8, 2, 0, 0));
  b.push(0x1000);
  b.push(0x1000);
  CHECK(b.dues().size() == 1);
  b.write("CR", reset_bit);
  CHECK(b.dues().empty());
  b.idle_to(b.now_ps() + b.cycle_ps(40));
  CHECK((b.read("SR") & yempty) != 0);
  CHECK(b.read("PARAM") == 0);
}

TEST_CASE("a snapshot taken during an output ends it on time in a never-reset machine")
{
  bench const b{the_rig()};
  b.write("X1BUFCFG", x1_config(0, 8));
  b.write("YBUFCFG", y_config(16, 4));
  filter::load_x2(b, 32, {0x4000, 0x0000});
  b.write("PARAM", param_of(8, 2, 0, 0));
  b.push(0x1000);
  b.push(0x1000);
  auto const    due     = b.first_due();
  auto const    bytes   = core::encode_snapshot(b.f->target->snapshot().data());
  auto          options = popcorn::testing::stm32_options();
  stm32_fixture fresh{
      popcorn::testing::no_reset, the_rig().desc(), the_rig().firmware, std::move(options)};
  fresh.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  REQUIRE(
      fresh
          .run_to_stop(
              {.max_instructions = icount{100'000'000}, .until_time = vtime{due + b.cycle_ps(8)}})
          .reason
      == stop_reason::time);
  auto&      regs  = fresh.target->peripheral("FMAC");
  auto const found = popcorn::find_register(regs.description(), "SR");
  CHECK((regs.peek(found->offset) & yempty) == 0);
}

TEST_CASE(
    "inferred: a filter START with parameters outside the ranges or buffers is refused and START "
    "clears")
{
  struct leg
  {
    std::uint32_t function;
    std::uint32_t p;
    std::uint32_t q;
    std::uint32_t r;
    std::uint32_t x1;
  };
  for(auto const& [function, p, q, r, x1] : {
          leg{8, 0,   0, 0, 8  },
          leg{8, 128, 0, 0, 255},
          leg{9, 2,   0, 0, 8  },
          leg{9, 65,  1, 0, 255},
          leg{8, 2,   0, 8, 8  },
          leg{8, 4,   0, 0, 2  },
  })
  {
    CAPTURE(function);
    CAPTURE(p);
    bench const b{the_rig()};
    b.write("X1BUFCFG", x1_config(0, x1));
    b.write("X2BUFCFG", 64 | (64 << 8));
    b.write("YBUFCFG", y_config(128, 64));
    b.write("PARAM", param_of(function, p, q, r));
    CHECK((b.read("PARAM") & start) == 0);
    CHECK(b.logged.size() == 1);
  }
}

TEST_CASE("under strict_peripherals a refused filter START raises and START stays clear")
{
  bench const b{the_rig(), true};
  b.write("X1BUFCFG", x1_config(0, 8));
  CHECK_FALSE(b.try_write("PARAM", param_of(8, 0, 0, 0)));
  CHECK((b.read("PARAM") & start) == 0);
}

TEST_CASE(
    "the LL firmware runs a FIR through the polled, interrupt and DMA paths and an IIR polled, and "
    "every output equals fmac_mac")
{
  for(auto const entry : {"fir_polled", "fir_interrupt", "fir_dma", "iir_polled"})
  {
    CAPTURE(entry);
    auto const&   r = the_rig();
    stm32_fixture f{r.desc(), r.ll_firmware, popcorn::testing::stm32_options()};
    REQUIRE(
        f.run_to_stop({.max_instructions = icount{1'000'000}, .until = sym(r.ll_firmware, "main")})
            .reason
        == stop_reason::address);
    f.set("pc", sym(r.ll_firmware, entry));
    auto const stopped = f.run_to_stop({.max_instructions = icount{50'000'000}});
    CAPTURE(stopped.detail);
    REQUIRE(stopped.reason == stop_reason::user);
    auto const half = [&](std::string_view symbol, std::size_t index) {
      auto const value = f.target->mem().read(sym(r.ll_firmware, symbol) + 2 * index, 2);
      REQUIRE(value.has_value());
      return static_cast<std::int16_t>(*value);
    };
    auto const words = f.target->mem().read(sym(r.ll_firmware, "done"), 4);
    REQUIRE(words.has_value());
    std::vector<std::int16_t> input;
    for(std::size_t k = 0; k < 32; ++k)
    {
      input.push_back(half("samples", k));
    }
    std::vector<std::int16_t> want;
    if(std::string_view{entry} == "iir_polled")
    {
      want = filter::iir_outputs(
          {half("feed_forward", 0), half("feed_forward", 1)},
          {half("feedback", 0), half("feedback", 1)}, input,
          {half("history", 0), half("history", 1)}, 1);
    }
    else
    {
      std::vector<std::int16_t> taps;
      for(std::size_t k = 0; k < 4; ++k)
      {
        taps.push_back(half("coefficients", k));
      }
      want = filter::fir_outputs(taps, input, 2, false);
    }
    CHECK(*words == want.size());
    for(std::size_t k = 0; k < want.size(); ++k)
    {
      CAPTURE(k);
      CHECK(half("outputs", k) == want[k]);
    }
  }
}
}
