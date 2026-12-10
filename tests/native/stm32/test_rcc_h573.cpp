#include "../support/inert_model.hpp"
#include "h573_secure_rig.hpp"
#include "kernel_gate.hpp"
#include "model_base.hpp"
#include "rcc_resets.hpp"
#include "stm32_fixture.hpp"
#include "voltage_range.hpp"

#include <popcorn/core/clock.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/clock_output.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <memory>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
namespace stm32  = popcorn::periph::stm32;
using popcorn::icount;
using popcorn::reset_kind;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::h573;
using popcorn::testing::stm32_fixture;

constexpr std::uint64_t mhz = 1'000'000;

class listener final : public popcorn::testing::inert_model
{
public:
  explicit listener(periph::model_context& ctx) : context{ctx}
  {}

  periph::model_context& context;

  [[nodiscard]] auto hz(std::string_view name) const -> std::uint64_t
  {
    return context.clock.hz(context.clock.domain(name));
  }
};

class reset_counter final : public popcorn::testing::inert_model, public periph::bus_reset_listener
{
public:
  int resets{};

  void on_bus_reset() override
  {
    ++resets;
  }
};

auto with_listener(core::machine_options options = popcorn::testing::stm32_options())
    -> core::machine_options
{
  options.models.insert_or_assign(
      "CORDIC",
      [](periph::model_context& ctx, popcorn::peripheral_desc const&)
          -> std::shared_ptr<periph::model> { return std::make_shared<listener>(ctx); });
  return options;
}

auto probe(stm32_fixture const& f) -> listener&
{
  auto* const found = f.model_of<listener>("CORDIC");
  REQUIRE(found != nullptr);
  return *found;
}

auto rcc_of(popcorn::part_description const& part) -> popcorn::peripheral_desc const&
{
  auto const found =
      std::ranges::find(part.peripherals, std::string_view{"RCC"}, &popcorn::peripheral_desc::name);
  REQUIRE(found != part.peripherals.end());
  return *found;
}

auto lsb_of(std::string_view reg, std::string_view field) -> std::uint32_t
{
  auto const* const found = popcorn::find_register(rcc_of(h573()), reg);
  REQUIRE(found != nullptr);
  auto const bits = std::ranges::find(found->fields, field, &popcorn::field_desc::name);
  REQUIRE(bits != found->fields.end());
  return std::uint32_t{1} << bits->lsb;
}

auto offset_of(std::string_view reg) -> std::uint32_t
{
  auto const* const found = popcorn::find_register(rcc_of(h573()), reg);
  REQUIRE(found != nullptr);
  return found->offset;
}

void write(stm32_fixture const& f, std::string_view reg, std::uint32_t value)
{
  auto&      regs = f.target->peripheral("RCC");
  auto const at   = offset_of(reg);
  REQUIRE(f.target->model("RCC")
              ->on_write(regs, at, 4, regs.peek(at), value, {.pc = 0, .now = icount{0}})
              .has_value());
}

auto peek(stm32_fixture const& f, std::string_view reg) -> std::uint32_t
{
  return f.target->peripheral("RCC").peek(offset_of(reg));
}

void set(stm32_fixture const& f, std::string_view reg, std::string_view field, std::uint32_t value)
{
  auto const  lsb = lsb_of(reg, field);
  auto const* bit = popcorn::find_register(rcc_of(h573()), reg);
  auto const  it  = std::ranges::find(bit->fields, field, &popcorn::field_desc::name);
  auto const  mask =
      it->width >= 32 ? ~std::uint32_t{} : ((std::uint32_t{1} << it->width) - 1u) * lsb;
  write(f, reg, (peek(f, reg) & ~mask) | (value * lsb));
}

void idle_until(stm32_fixture const& f, std::chrono::nanoseconds from_now)
{
  auto const now     = f.target->virtual_clock().time();
  auto const stopped = f.run_to_stop(
      {.max_instructions = icount{1'000'000'000},
       .until_time       = vtime{now.ps + static_cast<std::uint64_t>(from_now.count()) * 1000}});
  REQUIRE(stopped.reason == stop_reason::time);
}

void idle_to(stm32_fixture const& f, std::uint64_t at_ps)
{
  auto const stopped =
      f.run_to_stop({.max_instructions = icount{1'000'000'000}, .until_time = vtime{at_ps}});
  REQUIRE(stopped.reason == stop_reason::time);
  REQUIRE(f.target->virtual_clock().time().ps == at_ps);
}

auto idle_fixture(core::machine_options options = with_listener()) -> stm32_fixture
{
  stm32_fixture f{h573(), "h573_rcc_ll", std::move(options)};
  f.set("pc", popcorn::testing::sym("h573_rcc_ll", "idle"));
  return f;
}

void pll1_from(stm32_fixture const& f, std::uint32_t src, std::uint32_t m, std::uint32_t n)
{
  set(f, "RCC_PLL1CFGR", "PLL1SRC", src);
  set(f, "RCC_PLL1CFGR", "DIVM1", m);
  set(f, "RCC_PLL1DIVR", "PLL1N", n - 1);
}

constexpr auto delay = std::chrono::microseconds{150};
}

TEST_CASE("RM0481 11.8: the bootloader clock sequence reaches 250 MHz on PLL1 P, Q and R off")
{
  stm32_fixture f{h573(), "h573_rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto const log = f.log();
  REQUIRE(log.size() == 11);
  CHECK(log[0] > 0);
  CHECK(log[1] == 0);
  CHECK(log[2] == 0);
  CHECK(log[3] == 0);
  CHECK(log[4] > 0);
  CHECK(log[5] == 0);
  CHECK(log[6] > 0);
  CHECK(log[7] == 250 * mhz);
  CHECK(log[8] == 250 * mhz);
  CHECK(log[9] == 250 * mhz);
  CHECK(log[10] == 250 * mhz);
  auto const& clocks = probe(f);
  for(auto const name : {"sysclk", "hclk", "pclk1", "pclk2", "pclk3", "pll1_p"})
  {
    CAPTURE(name);
    CHECK(clocks.hz(name) == 250 * mhz);
  }
  CHECK(clocks.hz("pll1_q") == 0);
  CHECK(clocks.hz("pll1_r") == 0);
  CHECK(clocks.hz("hsi") == 32 * mhz);
  CHECK(clocks.hz("hsi48") == 48 * mhz);
  CHECK(clocks.hz("usb") == 48 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == 250 * mhz);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
}

TEST_CASE("RM0481 11.8.5: SYSCLK takes the PLL1 P output while R runs at its own rate")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  pll1_from(f, 1, 1, 8);
  set(f, "RCC_PLL1DIVR", "PLL1P", 1);
  set(f, "RCC_PLL1DIVR", "PLL1R", 3);
  write(
      f, "RCC_PLL1CFGR",
      peek(f, "RCC_PLL1CFGR")
          | lsb_of("RCC_PLL1CFGR", "PLL1PEN")
          | lsb_of("RCC_PLL1CFGR", "PLL1REN"));
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_p") == 128 * mhz);
  CHECK(clocks.hz("pll1_r") == 64 * mhz);
  set(f, "RCC_CFGR1", "SW", 3);
  idle_until(f, delay);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  CHECK(clocks.hz("sysclk") == 128 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == 128 * mhz);
}

TEST_CASE(
    "H573 board: PLL1PEN, PLL1QEN and PLL1REN take writes while PLL1 runs, both ways, the other "
    "PLL1 fields hold, RM0481 11.8.7 holds all of them, PLL2's take them too")
{
  auto        f      = idle_fixture();
  auto const& clocks = probe(f);
  pll1_from(f, 1, 4, 8);
  set(f, "RCC_PLL1CFGR", "PLL1QEN", 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
  set(f, "RCC_PLL1CFGR", "PLL1QEN", 0);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 0);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_p") > 0);
  CHECK(clocks.hz("pll1_q") == 0);
  set(f, "RCC_PLL1CFGR", "PLL1REN", 1);
  set(f, "RCC_PLL1CFGR", "PLL1QEN", 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 1);
  CHECK(clocks.hz("pll1_q") > 0);
  CHECK(clocks.hz("pll1_r") > 0);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 0);
  set(f, "RCC_PLL1CFGR", "PLL1QEN", 0);
  set(f, "RCC_PLL1CFGR", "PLL1REN", 0);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 0);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 0);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 0);
  CHECK(clocks.hz("pll1_p") == 0);
  CHECK(clocks.hz("pll1_q") == 0);
  CHECK(clocks.hz("pll1_r") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  set(f, "RCC_PLL1CFGR", "DIVM1", 5);
  set(f, "RCC_PLL1CFGR", "PLL1SRC", 2);
  set(f, "RCC_PLL1DIVR", "PLL1N", 20);
  set(f, "RCC_PLL1DIVR", "PLL1P", 4);
  set(f, "RCC_PLL1DIVR", "PLL1Q", 4);
  set(f, "RCC_PLL1DIVR", "PLL1R", 4);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "DIVM1") == 4);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1SRC") == 1);
  CHECK(f.field("RCC", "RCC_PLL1DIVR", "PLL1N") == 7);
  CHECK(f.field("RCC", "RCC_PLL1DIVR", "PLL1P") == 1);
  CHECK(f.field("RCC", "RCC_PLL1DIVR", "PLL1Q") == 1);
  CHECK(f.field("RCC", "RCC_PLL1DIVR", "PLL1R") == 1);
  set(f, "RCC_CR", "PLL1ON", 0);
  set(f, "RCC_PLL1CFGR", "PLL1REN", 1);
  set(f, "RCC_PLL1CFGR", "PLL1QEN", 0);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 0);

  set(f, "RCC_PLL2CFGR", "PLL2SRC", 1);
  set(f, "RCC_PLL2CFGR", "DIVM2", 4);
  set(f, "RCC_PLL2DIVR", "PLL2N", 7);
  set(f, "RCC_CR", "PLL2ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL2RDY") == 1);
  set(f, "RCC_PLL2CFGR", "PLL2QEN", 1);
  CHECK(f.field("RCC", "RCC_PLL2CFGR", "PLL2QEN") == 1);
  CHECK(clocks.hz("pll2_q") > 0);
  set(f, "RCC_PLL2CFGR", "PLL2QEN", 0);
  CHECK(clocks.hz("pll2_q") == 0);
}

TEST_CASE("H573 board: PLL1ON loads PLL1FRACN under PLL1FRACEN in either write order")
{
  struct leg
  {
    std::string_view name;
    bool             fracen_first;
    std::uint32_t    fracen;
    std::uint64_t    sysclk;
  };
  for(auto const& [name, fracen_first, fracen, sysclk] : std::to_array<leg>({
          {"FRACEN then FRACN", true,  1, 250 * mhz},
          {"FRACN then FRACEN", false, 1, 250 * mhz},
          {"FRACEN 0",          false, 0, 248 * mhz},
  }))
  {
    CAPTURE(name);
    auto        f      = idle_fixture();
    auto const& clocks = probe(f);
    pll1_from(f, 1, 2, 31);
    set(f, "RCC_PLL1DIVR", "PLL1P", 1);
    set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
    if(fracen_first)
    {
      set(f, "RCC_PLL1CFGR", "PLL1FRACEN", fracen);
    }
    set(f, "RCC_PLL1FRACR", "PLL1FRACN", 2048);
    if(not fracen_first)
    {
      set(f, "RCC_PLL1CFGR", "PLL1FRACEN", fracen);
    }
    set(f, "RCC_CR", "PLL1ON", 1);
    idle_until(f, delay);
    REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
    CHECK(clocks.hz("pll1_p") == sysclk);
  }
}

TEST_CASE("RM0481 11.4.5: a running PLL1 takes a new PLL1FRACN on a PLL1FRACEN 0 to 1 write")
{
  auto        f      = idle_fixture();
  auto const& clocks = probe(f);
  pll1_from(f, 1, 2, 31);
  set(f, "RCC_PLL1DIVR", "PLL1P", 1);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
  set(f, "RCC_PLL1CFGR", "PLL1FRACEN", 1);
  set(f, "RCC_PLL1FRACR", "PLL1FRACN", 2048);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(clocks.hz("pll1_p") == 250 * mhz);
  set(f, "RCC_PLL1FRACR", "PLL1FRACN", 4096);
  CHECK(clocks.hz("pll1_p") == 250 * mhz);
  set(f, "RCC_PLL1CFGR", "PLL1FRACEN", 0);
  CHECK(clocks.hz("pll1_p") == 250 * mhz);
  set(f, "RCC_PLL1CFGR", "PLL1FRACEN", 1);
  CHECK(clocks.hz("pll1_p") == 252 * mhz);
}

TEST_CASE("a restored PLL1 keeps its loaded fraction over a different PLL1FRACN")
{
  auto f = idle_fixture();
  probe(f);
  pll1_from(f, 1, 2, 31);
  set(f, "RCC_PLL1DIVR", "PLL1P", 1);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
  set(f, "RCC_PLL1CFGR", "PLL1FRACEN", 1);
  set(f, "RCC_PLL1FRACR", "PLL1FRACN", 2048);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  set(f, "RCC_PLL1FRACR", "PLL1FRACN", 4096);
  auto const bytes = core::encode_snapshot(f.target->snapshot().data());

  auto        other  = idle_fixture();
  auto const& clocks = probe(other);
  other.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  CHECK(clocks.hz("pll1_p") == 250 * mhz);
  write(other, "RCC_PLL1FRACR", peek(other, "RCC_PLL1FRACR"));
  CHECK(clocks.hz("pll1_p") == 250 * mhz);
  set(other, "RCC_PLL1CFGR", "PLL1FRACEN", 0);
  set(other, "RCC_PLL1CFGR", "PLL1FRACEN", 1);
  CHECK(clocks.hz("pll1_p") == 252 * mhz);
}

TEST_CASE("RM0481 11.8.7: PLL1SRC 10 takes CSI, DIVM1 0 keeps PLL1RDY clear")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  set(f, "RCC_CR", "CSION", 1);
  idle_until(f, delay);
  REQUIRE(clocks.hz("csi") == 4 * mhz);
  pll1_from(f, 2, 1, 8);
  set(f, "RCC_PLL1DIVR", "PLL1Q", 1);
  set(f, "RCC_PLL1CFGR", "PLL1QEN", 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_q") == 16 * mhz);
  set(f, "RCC_CR", "PLL1ON", 0);
  set(f, "RCC_PLL1CFGR", "DIVM1", 0);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  CHECK(clocks.hz("pll1_q") == 0);
  set(f, "RCC_CR", "PLL1ON", 0);
  set(f, "RCC_PLL1CFGR", "DIVM1", 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_q") == 16 * mhz);
}

namespace
{
constexpr std::uint64_t ps_per_s = 1'000'000'000'000;

struct hsidiv_leg
{
  std::uint32_t from;
  std::uint32_t to;
  std::uint64_t clear;
  std::uint64_t set;
};

constexpr auto hsidiv_legs = std::to_array<hsidiv_leg>({
    {0, 1, 4, 11},
    {0, 2, 4, 7 },
    {0, 3, 4, 8 },
    {1, 2, 3, 6 },
    {1, 3, 3, 6 },
    {1, 0, 3, 16},
    {2, 1, 2, 8 },
    {2, 0, 2, 14},
    {2, 3, 2, 5 },
    {3, 0, 2, 8 },
    {3, 1, 2, 5 },
    {3, 2, 2, 3 },
});

constexpr auto hsi_of(std::uint32_t divider) -> std::uint64_t
{
  return (64 * mhz) >> divider;
}

constexpr auto cycle_of(std::uint32_t divider) -> std::uint64_t
{
  return ps_per_s / hsi_of(divider);
}

constexpr auto set_after(hsidiv_leg const& leg) -> std::uint64_t
{
  return leg.clear * cycle_of(leg.from) + (leg.set - leg.clear) * cycle_of(leg.to);
}

auto after_divider(std::uint32_t from) -> popcorn::testing::stm32_fixture
{
  auto f = idle_fixture();
  if(from != 1)
  {
    set(f, "RCC_CR", "HSIDIV", from);
    idle_until(f, std::chrono::microseconds{2});
  }
  return f;
}
}

TEST_CASE(
    "H573 board: HSIDIVF clears and sets at the measured HSI cycles, the HSI takes the new rate "
    "at the clear")
{
  for(auto const& leg : hsidiv_legs)
  {
    CAPTURE(leg.from);
    CAPTURE(leg.to);
    auto  f      = after_divider(leg.from);
    auto& clocks = probe(f);
    REQUIRE(clocks.hz("hsi") == hsi_of(leg.from));
    REQUIRE(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
    auto const written = f.target->virtual_clock().time().ps;
    set(f, "RCC_CR", "HSIDIV", leg.to);
    CHECK(f.field("RCC", "RCC_CR", "HSIDIV") == leg.to);
    CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
    CHECK(clocks.hz("hsi") == hsi_of(leg.from));
    auto const clear_at = written + leg.clear * cycle_of(leg.from);
    idle_to(f, clear_at - cycle_of(leg.from));
    CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
    CHECK(clocks.hz("hsi") == hsi_of(leg.from));
    idle_to(f, clear_at);
    CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
    CHECK(clocks.hz("hsi") == hsi_of(leg.to));
    CHECK(f.target->virtual_clock().core_hz() == hsi_of(leg.to));
    auto const set_at = written + set_after(leg);
    idle_to(f, set_at - cycle_of(leg.to));
    CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
    CHECK(clocks.hz("hsi") == hsi_of(leg.to));
    idle_to(f, set_at);
    CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
    CHECK(clocks.hz("hsi") == hsi_of(leg.to));
    CHECK(f.target->virtual_clock().core_hz() == hsi_of(leg.to));
    write(f, "RCC_CR", peek(f, "RCC_CR") & ~lsb_of("RCC_CR", "HSIDIVF"));
    CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  }
}

TEST_CASE(
    "HAL_RCC_OscConfig's HSIDIVF load reads 1 24 instructions after the HSIDIV store as on an "
    "H573 board, and at 13 instructions 0 only for /2 and /4 to /1")
{
  for(auto const& leg : hsidiv_legs)
  {
    for(auto const instructions : {std::uint64_t{24}, std::uint64_t{13}, leg.set - 1, leg.set})
    {
      CAPTURE(leg.from);
      CAPTURE(leg.to);
      CAPTURE(instructions);
      auto       f       = after_divider(leg.from);
      auto const written = f.target->virtual_clock().time().ps;
      set(f, "RCC_CR", "HSIDIV", leg.to);
      auto const read_at =
          written + leg.clear * cycle_of(leg.from) + (instructions - leg.clear) * cycle_of(leg.to);
      REQUIRE(
          f.run_to_stop({.max_instructions = icount{1'000}, .until_time = vtime{read_at}}).reason
          == stop_reason::time);
      CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == (instructions >= leg.set ? 1u : 0u));
    }
  }
}

TEST_CASE(
    "HSIDIVF counts HSI cycles with the core on PLL1 from the HSE, inferred: /1 to /2 clears 4 HSI "
    "cycles after the store")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  set(f, "RCC_CR", "HSIDIV", 0);
  idle_until(f, std::chrono::microseconds{2});
  set(f, "RCC_CR", "HSEON", 1);
  idle_until(f, std::chrono::microseconds{200});
  REQUIRE(f.field("RCC", "RCC_CR", "HSERDY") == 1);
  pll1_from(f, 3, 5, 50);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  set(f, "RCC_CFGR1", "SW", 3);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  auto const core_hz = f.target->virtual_clock().core_hz();
  REQUIRE(core_hz > 64 * mhz);
  REQUIRE(clocks.hz("hsi") == 64 * mhz);
  auto const written = f.target->virtual_clock().time().ps;
  set(f, "RCC_CR", "HSIDIV", 1);
  auto const instruction = 1'000'000'000'000 / core_hz;
  idle_to(f, written + 4 * instruction);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  CHECK(clocks.hz("hsi") == 64 * mhz);
  idle_to(f, written + 6 * instruction);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  CHECK(clocks.hz("hsi") == 32 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == core_hz);
  idle_to(f, written + 21 * instruction);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  idle_to(f, written + 25 * instruction);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
}

TEST_CASE("an HSIDIV write between the clear and the set counts its cycles at the new rate")
{
  auto       f       = idle_fixture();
  auto&      clocks  = probe(f);
  auto const written = f.target->virtual_clock().time().ps;
  set(f, "RCC_CR", "HSIDIV", 0);
  idle_to(f, written + 3 * cycle_of(1) + 3 * cycle_of(0));
  REQUIRE(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  REQUIRE(clocks.hz("hsi") == 64 * mhz);
  auto const again = f.target->virtual_clock().time().ps;
  set(f, "RCC_CR", "HSIDIV", 1);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  idle_to(f, again + 3 * cycle_of(0));
  CHECK(clocks.hz("hsi") == 64 * mhz);
  idle_to(f, again + 4 * cycle_of(0));
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  CHECK(clocks.hz("hsi") == 32 * mhz);
  idle_to(f, again + 4 * cycle_of(0) + 6 * cycle_of(1));
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  idle_to(f, again + 4 * cycle_of(0) + 7 * cycle_of(1));
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  CHECK(clocks.hz("hsi") == 32 * mhz);
}

TEST_CASE("H573 board: HSIDIV changes while HSI feeds an enabled PLL1 off SYSCLK, holds on it")
{
  for(auto const sw : {0u, 1u, 3u})
  {
    CAPTURE(sw);
    auto  f      = idle_fixture();
    auto& clocks = probe(f);
    set(f, "RCC_CR", "CSION", 1);
    pll1_from(f, 1, 4, 32);
    set(f, "RCC_PLL1DIVR", "PLL1P", 3);
    set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
    set(f, "RCC_CR", "PLL1ON", 1);
    idle_until(f, delay);
    REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
    set(f, "RCC_CFGR1", "SW", sw);
    REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == sw);
    set(f, "RCC_CR", "HSIDIV", 0);
    idle_until(f, delay);
    if(sw == 3)
    {
      CHECK(f.field("RCC", "RCC_CR", "HSIDIV") == 1);
      CHECK(clocks.hz("hsi") == 32 * mhz);
      CHECK(clocks.hz("pll1_p") == 64 * mhz);
    }
    else
    {
      CHECK(f.field("RCC", "RCC_CR", "HSIDIV") == 0);
      CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
      CHECK(clocks.hz("hsi") == 64 * mhz);
      CHECK(clocks.hz("pll1_p") == 128 * mhz);
    }
    CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  }
}

TEST_CASE("a snapshot taken while HSIDIVF is clear restores the new rate and the pending set")
{
  auto       f       = idle_fixture();
  auto&      clocks  = probe(f);
  auto const written = f.target->virtual_clock().time().ps;
  auto const set_at  = 3 * cycle_of(1) + 13 * cycle_of(0);
  set(f, "RCC_CR", "HSIDIV", 0);
  REQUIRE(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  auto const before_clear = f.target->snapshot();
  idle_to(f, written + 4 * cycle_of(1));
  REQUIRE(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  REQUIRE(clocks.hz("hsi") == 64 * mhz);
  auto const saved = f.target->snapshot();
  idle_to(f, written + set_at + 4 * cycle_of(0));
  REQUIRE(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  f.target->restore(saved);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  CHECK(clocks.hz("hsi") == 64 * mhz);
  idle_to(f, written + set_at - cycle_of(0));
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  write(f, "RCC_PLL1FRACR", peek(f, "RCC_PLL1FRACR"));
  CHECK(clocks.hz("hsi") == 64 * mhz);
  idle_to(f, written + set_at);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  CHECK(clocks.hz("hsi") == 64 * mhz);
  f.target->restore(before_clear);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  CHECK(clocks.hz("hsi") == 32 * mhz);
  idle_to(f, written + 3 * cycle_of(1));
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 0);
  CHECK(clocks.hz("hsi") == 64 * mhz);
  idle_to(f, written + set_at);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
}

TEST_CASE("RM0481 11.8.4: the wwdg domain is PCLK1 while WWDGEN is set and 0 otherwise")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  CHECK(clocks.hz("wwdg") == 0);
  set(f, "RCC_APB1LENR", "WWDGEN", 1);
  CHECK(clocks.hz("wwdg") == 32 * mhz);
  set(f, "RCC_CFGR2", "PPRE1", 6);
  CHECK(clocks.hz("wwdg") == 4 * mhz);
  set(f, "RCC_APB1LENR", "WWDGEN", 0);
  CHECK(clocks.hz("wwdg") == 0);
}

TEST_CASE("RM0481 11.8.5 TIMPRE: timer clocks at 1, 2 or 4 times the APB clock")
{
  struct row
  {
    std::uint32_t ppre1;
    std::uint32_t timpre;
    std::uint64_t pclk1;
    std::uint64_t tim2;
  };
  constexpr std::array<row, 5> rows{
      {
       {6, 0, 4 * mhz, 8 * mhz},
       {6, 1, 4 * mhz, 16 * mhz},
       {5, 1, 8 * mhz, 16 * mhz},
       {0, 0, 32 * mhz, 32 * mhz},
       {0, 1, 32 * mhz, 64 * mhz},
       }
  };
  for(auto const& [ppre1, timpre, pclk1, tim2] : rows)
  {
    CAPTURE(ppre1);
    CAPTURE(timpre);
    auto  f      = idle_fixture();
    auto& clocks = probe(f);
    set(f, "RCC_APB1LENR", "TIM2EN", 1);
    set(f, "RCC_APB2ENR", "TIM1EN", 1);
    set(f, "RCC_CFGR2", "PPRE1", ppre1);
    set(f, "RCC_CFGR1", "TIMPRE", timpre);
    CHECK(clocks.hz("pclk1") == pclk1);
    CHECK(clocks.hz("tim2") == tim2);
    CHECK(clocks.hz("tim1") == (timpre == 0 ? 32 * mhz : 64 * mhz));
  }
}

TEST_CASE("RM0481 11.8.5: SW is read through SW[1:0], 0b101 switches to CSI and SWS reads 1")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  set(f, "RCC_CR", "CSION", 1);
  idle_until(f, delay);
  set(f, "RCC_CFGR1", "SW", 5);
  idle_until(f, delay);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 1);
  CHECK(clocks.hz("sysclk") == 4 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == 4 * mhz);
  idle_until(f, 3 * delay);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 1);
  CHECK(f.target->snapshot().data().events.pending.empty());
}

TEST_CASE("RM0481 11.8.42: the lpuart domain follows LPUART1SEL and LPUART1EN")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  CHECK(clocks.hz("lpuart") == 0);
  set(f, "RCC_APB3ENR", "LPUART1EN", 1);
  CHECK(clocks.hz("lpuart") == 32 * mhz);
  set(f, "RCC_CR", "CSION", 1);
  idle_until(f, delay);
  set(f, "RCC_CCIPR3", "LPUART1SEL", 4);
  CHECK(clocks.hz("lpuart") == 4 * mhz);
}

TEST_CASE("RM0481 11.8.40 to 11.8.44: UART9, SPI4, SPI5, SAI1 and USB kernel clocks")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  set(f, "RCC_CFGR2", "PPRE1", 4);
  set(f, "RCC_CFGR2", "PPRE2", 5);
  set(f, "RCC_CFGR2", "PPRE3", 6);
  set(f, "RCC_APB1HENR", "UART9EN", 1);
  set(f, "RCC_APB2ENR", "SPI4EN", 1);
  set(f, "RCC_APB3ENR", "SPI5EN", 1);
  set(f, "RCC_APB2ENR", "SAI1EN", 1);
  set(f, "RCC_APB2ENR", "USBFSEN", 1);
  CHECK(clocks.hz("uart9") == 16 * mhz);
  CHECK(clocks.hz("spi4") == 8 * mhz);
  CHECK(clocks.hz("spi5") == 4 * mhz);
  CHECK(clocks.hz("sai1") == 0);
  CHECK(clocks.hz("usb") == 0);
  set(f, "RCC_CCIPR1", "UART9SEL", 3);
  CHECK(clocks.hz("uart9") == 32 * mhz);
  set(f, "RCC_CCIPR5", "SAI1SEL", 4);
  CHECK(clocks.hz("per") == 32 * mhz);
  CHECK(clocks.hz("sai1") == 32 * mhz);
  set(f, "RCC_CR", "HSI48ON", 1);
  set(f, "RCC_CCIPR4", "USBFSSEL", 3);
  CHECK(clocks.hz("usb") == 0);
  idle_until(f, delay);
  CHECK(clocks.hz("usb") == 48 * mhz);
}

TEST_CASE("RM0481 11.4.11 LSCO: LSCOEN drives LSI or LSE onto PB2, DS14121 and DS14258 pin tables")
{
  auto        f   = idle_fixture();
  auto* const out = dynamic_cast<stm32::clock_output_port*>(f.target->model("RCC"));
  REQUIRE(out != nullptr);
  set(f, "RCC_BDCR", "LSCOEN", 1);
  CHECK(out->clock_hz("GPIOB", 2) == 0);
  set(f, "RCC_BDCR", "LSION", 1);
  set(f, "RCC_BDCR", "LSEON", 1);
  idle_until(f, delay);
  CHECK(out->clock_hz("GPIOB", 2) == 32'000);
  CHECK(out->clock_hz("GPIOA", 2) == 0);
  CHECK(out->clock_hz("GPIOB", 3) == 0);
  set(f, "RCC_BDCR", "LSCOSEL", 1);
  CHECK(out->clock_hz("GPIOB", 2) == 32'768);
  set(f, "RCC_BDCR", "LSCOEN", 0);
  CHECK(out->clock_hz("GPIOB", 2) == 0);
}

TEST_CASE("RccOptions lsi_hz sets the H5 LSI rate, DS14121 Table 48 bounds it")
{
  auto board = [](std::optional<std::uint64_t> hz) {
    auto options   = popcorn::testing::stm32_options();
    options.models = stm32::factories(stm32::board{.rcc = {.lsi_hz = hz}}, h573());
    return with_listener(std::move(options));
  };
  auto f = idle_fixture(board(31'550));
  set(f, "RCC_BDCR", "LSION", 1);
  idle_until(f, delay);
  CHECK(probe(f).hz("lsi") == 31'550);
  for(auto const accepted : {29'400u, 33'600u})
  {
    CHECK_NOTHROW(stm32_fixture(h573(), "h573_rcc_ll", board(accepted)));
  }
  CHECK_THROWS_WITH_AS(
      stm32_fixture(h573(), "h573_rcc_ll", board(33601u)),
      doctest::Contains("from 29400 to 33600 Hz, not 33601 Hz"), popcorn::config_error);
  for(auto const refused : {29'399u, 33'601u, 0u})
  {
    CHECK_THROWS_AS(stm32_fixture(h573(), "h573_rcc_ll", board(refused)), popcorn::config_error);
  }
}

TEST_CASE("RM0481 11.8.45: LSI and the RTC clock from LSI, or from HSE over RTCPRE")
{
  SUBCASE("LSI")
  {
    auto  f      = idle_fixture();
    auto& clocks = probe(f);
    set(f, "RCC_BDCR", "LSION", 1);
    idle_until(f, delay);
    CHECK(clocks.hz("lsi") == 32'000);
    write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | 2u * lsb_of("RCC_BDCR", "RTCSEL"));
    CHECK(clocks.hz("rtc") == 0);
    set(f, "RCC_BDCR", "RTCEN", 1);
    CHECK(clocks.hz("rtc") == 32'000);
  }
  SUBCASE("HSE over RTCPRE")
  {
    auto  f      = idle_fixture();
    auto& clocks = probe(f);
    set(f, "RCC_CR", "HSEON", 1);
    idle_until(f, delay);
    write(f, "RCC_BDCR", 3u * lsb_of("RCC_BDCR", "RTCSEL") | lsb_of("RCC_BDCR", "RTCEN"));
    CHECK(clocks.hz("rtc") == 0);
    set(f, "RCC_CFGR1", "RTCPRE", 1);
    CHECK(clocks.hz("rtc") == 0);
    set(f, "RCC_CFGR1", "RTCPRE", 16);
    CHECK(clocks.hz("rtc") == 1 * mhz);
  }
}

TEST_CASE("RM0481 11.3.3: VSWRST clears the backup domain until released")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", lsb_of("RCC_BDCR", "LSEON") | lsb_of("RCC_BDCR", "RTCSEL"));
  write(f, "RCC_BDCR", lsb_of("RCC_BDCR", "LSEON") | 2u * lsb_of("RCC_BDCR", "RTCSEL"));
  CHECK(f.field("RCC", "RCC_BDCR", "RTCSEL") == 1);
  write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | lsb_of("RCC_BDCR", "VSWRST"));
  CHECK(peek(f, "RCC_BDCR") == lsb_of("RCC_BDCR", "VSWRST"));
  write(f, "RCC_BDCR", 0);
  write(f, "RCC_BDCR", 2u * lsb_of("RCC_BDCR", "RTCSEL"));
  CHECK(f.field("RCC", "RCC_BDCR", "RTCSEL") == 2);
}

TEST_CASE("RM0481 11.8.46: every reset kind leaves its own RCC_RSR flag, RMVF clears them")
{
  template for(constexpr auto kind :
               std::define_static_array(std::meta::enumerators_of(^^popcorn::reset_kind)))
  {
    if constexpr([:kind:] != reset_kind::peripheral)
    {
      CAPTURE(std::meta::identifier_of(kind));
      auto f = idle_fixture();
      f.target->reset([:kind:]);
      auto const pin    = lsb_of("RCC_RSR", "PINRSTF");
      auto const bor    = lsb_of("RCC_RSR", "BORRSTF");
      auto const always = pin | bor;
      auto       expect = always;
      switch([:kind:])
      {
        case reset_kind::software:
          expect |= lsb_of("RCC_RSR", "SFTRSTF");
          break;
        case reset_kind::watchdog:
          expect |= lsb_of("RCC_RSR", "IWDGRSTF");
          break;
        case reset_kind::window_watchdog:
          expect |= lsb_of("RCC_RSR", "WWDGRSTF");
          break;
        case reset_kind::low_power:
          expect |= lsb_of("RCC_RSR", "LPWRRSTF");
          break;
        default:
          break;
      }
      CHECK((peek(f, "RCC_RSR") & 0xfc00'0000u) == expect);
      write(f, "RCC_RSR", peek(f, "RCC_RSR") | lsb_of("RCC_RSR", "RMVF"));
      CHECK(peek(f, "RCC_RSR") == 0);
      f.target->reset(reset_kind::software);
      CHECK(peek(f, "RCC_RSR") == (lsb_of("RCC_RSR", "SFTRSTF") | lsb_of("RCC_RSR", "PINRSTF")));
    }
  }
}

TEST_CASE("RM0481 11.8.46: every machine reset kind sets exactly its own RCC_RSR flags after RMVF")
{
  struct row
  {
    reset_kind                      kind;
    std::array<std::string_view, 2> flags;
  };
  constexpr auto rows  = std::to_array<row>({
      {reset_kind::power_on,        {"BORRSTF", "PINRSTF"} },
      {reset_kind::brown_out,       {"BORRSTF", "PINRSTF"} },
      {reset_kind::pin,             {"PINRSTF", {}}        },
      {reset_kind::software,        {"SFTRSTF", "PINRSTF"} },
      {reset_kind::watchdog,        {"IWDGRSTF", "PINRSTF"}},
      {reset_kind::window_watchdog, {"WWDGRSTF", "PINRSTF"}},
      {reset_kind::low_power,       {"LPWRRSTF", "PINRSTF"}},
      {reset_kind::option_load,     {}                     },
  });
  constexpr auto names = std::to_array<std::string_view>(
      {"BORRSTF", "PINRSTF", "SFTRSTF", "IWDGRSTF", "WWDGRSTF", "LPWRRSTF"});
  for(auto const& [kind, flags] : rows)
  {
    CAPTURE(static_cast<int>(kind));
    auto f = idle_fixture();
    write(f, "RCC_RSR", peek(f, "RCC_RSR") | lsb_of("RCC_RSR", "RMVF"));
    f.target->reset(kind);
    for(auto const name : names)
    {
      CAPTURE(name);
      CHECK(f.field("RCC", "RCC_RSR", name) == (name == flags[0] or name == flags[1] ? 1 : 0));
    }
  }
}

TEST_CASE(
    "RM0481 11.8.46: the RCC_RSR reset value holds the flags of the power_on row, BORRSTF and "
    "PINRSTF")
{
  auto f = idle_fixture();
  CHECK(f.field("RCC", "RCC_RSR", "BORRSTF") == 1);
  CHECK(f.field("RCC", "RCC_RSR", "PINRSTF") == 1);
}

TEST_CASE(
    "RM0481 Table 118, measured on an STM32H573: a software reset sets SFTRSTF and PINRSTF, a pin "
    "reset keeps both")
{
  auto       f   = idle_fixture();
  auto const sft = lsb_of("RCC_RSR", "SFTRSTF");
  auto const pin = lsb_of("RCC_RSR", "PINRSTF");
  auto const rmv = lsb_of("RCC_RSR", "RMVF");
  write(f, "RCC_RSR", peek(f, "RCC_RSR") | rmv);
  f.target->reset(reset_kind::software);
  CHECK(peek(f, "RCC_RSR") == (sft | pin));
  CHECK(f.field("RCC", "RCC_RSR", "BORRSTF") == 0);
  f.target->reset(reset_kind::pin);
  CHECK(peek(f, "RCC_RSR") == (sft | pin));
  write(f, "RCC_RSR", peek(f, "RCC_RSR") | rmv);
  CHECK(peek(f, "RCC_RSR") == 0);
}

TEST_CASE("RM0481 11.8.1: the oscillator driving SYSCLK stays on, with no log record")
{
  auto                          f = idle_fixture();
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~lsb_of("RCC_CR", "HSION"));
  CHECK(f.field("RCC", "RCC_CR", "HSION") == 1);
  CHECK(f.field("RCC", "RCC_CR", "HSIRDY") == 1);
  CHECK(probe(f).hz("sysclk") == 32 * mhz);
  CHECK(logged.empty());
}

TEST_CASE("RM0481 11.8.1: the oscillator feeding an enabled PLL1 stays on while SYSCLK runs apart")
{
  struct leg
  {
    std::string_view on;
    std::uint32_t    pll_source;
    std::uint32_t    sw;
    std::uint32_t    m;
    std::uint32_t    n;
  };
  for(auto const& [on, pll_source, sw, m, n] : std::to_array<leg>({
          {"HSEON", 3, 0, 1, 10},
          {"HSION", 1, 1, 4, 20},
          {"CSION", 2, 0, 1, 40},
  }))
  {
    CAPTURE(on);
    auto                          f = idle_fixture();
    std::vector<core::log_record> logged;
    auto const                    sink =
        f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    auto const& clocks = probe(f);
    set(f, "RCC_CR", "CSION", 1);
    set(f, "RCC_CR", on, 1);
    idle_until(f, delay);
    set(f, "RCC_CFGR1", "SW", sw);
    REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == sw);
    pll1_from(f, pll_source, m, n);
    set(f, "RCC_PLL1DIVR", "PLL1Q", 1);
    set(f, "RCC_PLL1CFGR", "PLL1QEN", 1);
    set(f, "RCC_CR", "PLL1ON", 1);
    idle_until(f, delay);
    REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
    auto const rate = clocks.hz("pll1_q");
    REQUIRE(rate > 0);
    set(f, "RCC_CR", on, 0);
    CHECK(f.field("RCC", "RCC_CR", on) == 1);
    idle_until(f, delay);
    CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
    CHECK(clocks.hz("pll1_q") == rate);
    CHECK(logged.empty());
  }
}

TEST_CASE("RM0481 11.8.1: one RCC_CR write clears HSEON and PLL1ON of a PLL1 off SYSCLK")
{
  auto        f      = idle_fixture();
  auto const& clocks = probe(f);
  set(f, "RCC_CR", "HSEON", 1);
  idle_until(f, delay);
  pll1_from(f, 3, 1, 8);
  set(f, "RCC_PLL1CFGR", "PLL1QEN", 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~(lsb_of("RCC_CR", "HSEON") | lsb_of("RCC_CR", "PLL1ON")));
  CHECK(f.field("RCC", "RCC_CR", "HSEON") == 0);
  CHECK(f.field("RCC", "RCC_CR", "HSERDY") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  CHECK(clocks.hz("pll1_q") == 0);
}

TEST_CASE("RM0481 11.8.1: PLL1 driving SYSCLK holds its configuration, with no log record")
{
  stm32_fixture f{h573(), "h573_rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  auto const divider = peek(f, "RCC_PLL1DIVR");
  write(f, "RCC_CR", lsb_of("RCC_CR", "HSION"));
  write(
      f, "RCC_PLL1CFGR",
      peek(f, "RCC_PLL1CFGR")
          & ~(3u * lsb_of("RCC_PLL1CFGR", "PLL1SRC") | 63u * lsb_of("RCC_PLL1CFGR", "DIVM1")));
  write(f, "RCC_PLL1DIVR", 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1SRC") == 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "DIVM1") == 2);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 1);
  CHECK(peek(f, "RCC_PLL1DIVR") == divider);
  CHECK(f.target->virtual_clock().core_hz() == 250 * mhz);
  CHECK(logged.empty());
  f.set("pc", popcorn::testing::sym("h573_rcc_ll", "idle"));
  idle_until(f, std::chrono::microseconds{10});
}

TEST_CASE("RM0481 11.8.5: a switch to a PLL1 P output that is off keeps the core clock, warns once")
{
  auto                          f = idle_fixture();
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  pll1_from(f, 1, 4, 32);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  REQUIRE(logged.empty());
  set(f, "RCC_CFGR1", "SW", 3);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  CHECK(probe(f).hz("sysclk") == 0);
  CHECK(f.target->virtual_clock().core_hz() == 32 * mhz);
  REQUIRE(logged.size() == 1);
  CHECK(logged.front().kind == core::log_kind::model_warning);
  CHECK(logged.front().reg == "RCC_CFGR1");
  CHECK(logged.front().message.contains("0 Hz"));
}

TEST_CASE("every H573 instance with an RCC reset bit resolves it, the renamed ones included")
{
  auto const&              rcc = rcc_of(h573());
  std::vector<std::string> unresolved;
  for(auto const& peripheral : h573().peripherals)
  {
    if(not peripheral.alias_of and not stm32::reset_bit_of(rcc, peripheral.name))
    {
      unresolved.push_back(peripheral.name);
    }
  }
  std::ranges::sort(unresolved);
  CHECK(unresolved == std::vector<std::string>{"DBGMCU",       "DCACHE",       "DLYBOS1",
                                               "DLYBSD1",      "DLYBSD2",      "EXTI",
                                               "FLASH",        "GTZC1_MPCBB1", "GTZC1_MPCBB2",
                                               "GTZC1_MPCBB3", "GTZC1_TZIC",   "GTZC1_TZSC",
                                               "ICACHE",       "IWDG",         "PWR",
                                               "RCC",          "RTC",          "SBS",
                                               "TAMP",         "WWDG"});
  for(auto const& [instance, field] : std::to_array<std::pair<std::string_view, std::string_view>>({
          {"ADC1",    "ADC12RST"   },
          {"ADC2",    "ADC12RST"   },
          {"ADCC",    "ADC12RST"   },
          {"USB",     "USBFSRST"   },
          {"DAC",     "DAC12RST"   },
          {"FDCAN1",  "FDCAN12RST" },
          {"FDCAN2",  "FDCAN12RST" },
          {"OCTOSPI", "OCTOSPI1RST"},
          {"UCPD1",   "UCPDRST"    },
          {"I3C",     "I3C1RST"    },
          {"LPUART",  "LPUART1RST" }
  }))
  {
    CAPTURE(instance);
    auto const found = stm32::reset_bit_of(rcc, instance);
    REQUIRE(found.has_value());
    CHECK(found->field == field);
  }
}

TEST_CASE("each of the seven H573 RSTR registers notifies its own instance's model")
{
  struct target
  {
    std::string_view instance;
    std::string_view reg;
    std::string_view bit;
  };
  constexpr std::array<target, 7> targets{
      {
       {"CRC", "RCC_AHB1RSTR", "CRCRST"},
       {"GPIOA", "RCC_AHB2RSTR", "GPIOARST"},
       {"OCTOSPI", "RCC_AHB4RSTR", "OCTOSPI1RST"},
       {"TIM2", "RCC_APB1LRSTR", "TIM2RST"},
       {"UART9", "RCC_APB1HRSTR", "UART9RST"},
       {"TIM1", "RCC_APB2RSTR", "TIM1RST"},
       {"I2C3", "RCC_APB3RSTR", "I2C3RST"},
       }
  };
  auto options = popcorn::testing::stm32_options();
  for(auto const& entry : targets)
  {
    options.models.insert_or_assign(
        std::string{entry.instance},
        [](periph::model_context&, popcorn::peripheral_desc const&)
            -> std::shared_ptr<periph::model> { return std::make_shared<reset_counter>(); });
  }
  stm32_fixture f{h573(), "h573_rcc_ll", std::move(options)};
  for(auto const& entry : targets)
  {
    CAPTURE(entry.instance);
    popcorn::testing::rcc_reset_pulse(f, entry.reg, entry.bit);
    for(auto const& other : targets)
    {
      CAPTURE(other.instance);
      auto const* const counter = f.model_of<reset_counter>(other.instance);
      REQUIRE(counter != nullptr);
      auto const done = &other - targets.data() <= &entry - targets.data();
      CHECK(counter->resets == (done ? 1 : 0));
    }
  }
}

TEST_CASE("RM0481 11.8.44: the H573 RNG runs on its kernel clock and pauses without it")
{
  auto        f         = idle_fixture();
  auto const& rng       = f.target->peripheral("RNG");
  auto const  base      = rng.description().base;
  auto const  rng_write = [&](std::uint32_t offset, std::uint32_t value) {
    REQUIRE(f.target->mem().write(base + offset, 4, value).has_value());
  };
  constexpr std::uint32_t cr    = 0x00;
  constexpr std::uint32_t sr    = 0x04;
  constexpr std::uint32_t rngen = 1u << 2;
  constexpr std::uint32_t drdy  = 1u << 0;
  set(f, "RCC_CR", "HSI48ON", 1);
  idle_until(f, delay);
  set(f, "RCC_AHB2ENR", "RNGEN", 1);
  SUBCASE("HSI48 selected: words come")
  {
    rng_write(cr, rng.peek(cr) | rngen);
    idle_until(f, std::chrono::milliseconds{2});
    CHECK((rng.peek(sr) & drdy) != 0);
    popcorn::testing::rcc_reset_pulse(f, "RCC_AHB2RSTR", "RNGRST");
    CHECK(rng.peek(cr) == 0x0080'0d00);
    CHECK(rng.peek(sr) == 0);
  }
  SUBCASE("LSE selected and stopped: no word")
  {
    set(f, "RCC_CCIPR5", "RNGSEL", 2);
    rng_write(cr, rng.peek(cr) | rngen);
    idle_until(f, std::chrono::milliseconds{2});
    CHECK((rng.peek(sr) & drdy) == 0);
  }
  SUBCASE("RNGEN of AHB2ENR clear: no word")
  {
    set(f, "RCC_AHB2ENR", "RNGEN", 0);
    rng_write(cr, rng.peek(cr) | rngen);
    idle_until(f, std::chrono::milliseconds{2});
    CHECK((rng.peek(sr) & drdy) == 0);
  }
}

TEST_CASE("coverage classifies RCC_CIER as served, the model reads its enables")
{
  auto f = idle_fixture();
  f.target->enable_coverage({}, true);
  constexpr popcorn::address stub = 0x2000'0200;
  REQUIRE(f.target->mem().write(stub, 4, 0xE7FE'6802).has_value());
  auto const& desc = rcc_of(h573());
  f.set("r0", desc.base + offset_of("RCC_CIER"));
  f.set("pc", stub | 1u);
  idle_until(f, std::chrono::microseconds{1});
  CHECK(f.target->coverage().unmodelled.empty());
}

TEST_CASE(
    "RM0481 11.5.1 Table 122: each RCC_SECCFGR bit makes its RCC fields RAZ/WI to Non-secure "
    "accesses, open while the bit is clear")
{
  struct row
  {
    std::string_view bit;
    std::string_view reg;
    std::string_view field;
  };
  for(auto const& one : std::initializer_list<row>{
          {"HSISEC",      "RCC_HSICFGR",  "HSITRIM"   },
          {"HSESEC",      "RCC_CIER",     "HSERDYIE"  },
          {"CSISEC",      "RCC_CSICFGR",  "CSITRIM"   },
          {"LSISEC",      "RCC_CIER",     "LSIRDYIE"  },
          {"LSESEC",      "RCC_CIER",     "LSERDYIE"  },
          {"SYSCLKSEC",   "RCC_CFGR1",    "MCO1PRE"   },
          {"SYSCLKSEC",   "RCC_CCIPR4",   "SYSTICKSEL"},
          {"PRESCSEC",    "RCC_CFGR1",    "TIMPRE"    },
          {"PRESCSEC",    "RCC_CFGR2",    "PPRE3"     },
          {"PLL1SEC",     "RCC_PLL1CFGR", "DIVM1"     },
          {"PLL2SEC",     "RCC_PLL2DIVR", "PLL2N"     },
          {"PLL3SEC",     "RCC_PLL3CFGR", "PLL3VCOSEL"},
          {"HSI48SEC",    "RCC_CIER",     "HSI48RDYIE"},
          {"CKPERSELSEC", "RCC_CCIPR5",   "CKPERSEL"  },
  })
  {
    std::string const name = std::string{one.bit} + " " + std::string{one.field};
    CAPTURE(name);
    for(auto const secured : {false, true})
    {
      CAPTURE(secured);
      popcorn::testing::h573_secure_rig const r{"h573_rcc_ll"};
      auto const                              bits = r.bit("RCC", one.reg, one.field);
      auto const                              mask = r.bit("RCC", "RCC_SECCFGR", one.bit);
      r.write("RCC", "RCC_SECCFGR", secured ? mask : 0, true);
      auto const stored = r.peek("RCC", one.reg);
      r.write("RCC", one.reg, stored ^ bits, false);
      CHECK((r.peek("RCC", one.reg) & bits) == ((secured ? stored : stored ^ bits) & bits));
      CHECK((r.read("RCC", one.reg, false) & bits) == (secured ? 0 : (stored ^ bits) & bits));
    }
  }
}

TEST_CASE(
    "RM0481 11.5.1: a peripheral the TZSC secures has its RCC enable, sleep enable and kernel "
    "clock bits RAZ/WI to Non-secure accesses, under its SVD bit name")
{
  struct row
  {
    std::string_view sec_reg;
    std::string_view sec;
    std::string_view reg;
    std::string_view field;
  };
  for(auto const& one : std::initializer_list<row>{
          {"SECCFGR2", "LPUART1SEC",  "RCC_APB3ENR",    "LPUART1EN"  },
          {"SECCFGR2", "LPUART1SEC",  "RCC_APB3LPENR",  "LPUART1LPEN"},
          {"SECCFGR2", "LPUART1SEC",  "RCC_CCIPR3",     "LPUART1SEL" },
          {"SECCFGR3", "ADC12SEC",    "RCC_AHB2ENR",    "ADC12EN"    },
          {"SECCFGR3", "ADC12SEC",    "RCC_CCIPR5",     "ADCDACSEL"  },
          {"SECCFGR2", "UCPDSEC",     "RCC_APB1HENR",   "UCPDEN"     },
          {"SECCFGR2", "USBSEC",      "RCC_APB2LPENR",  "USBFSLPEN"  },
          {"SECCFGR1", "UART12SEC",   "RCC_CCIPR2",     "USART12SEL" },
          {"SECCFGR1", "I3C1SEC",     "RCC_APB1LLPENR", "I3C1LPEN"   },
          {"SECCFGR3", "OCTOSPI1SEC", "RCC_AHB4ENR",    "OCTOSPI1EN" },
  })
  {
    std::string const name{one.field};
    CAPTURE(name);
    popcorn::testing::h573_secure_rig const r{"h573_rcc_ll"};
    auto const                              bits = r.bit("RCC", one.reg, one.field);
    r.write("GTZC1_TZSC", one.sec_reg, r.bit("GTZC1_TZSC", one.sec_reg, one.sec), true);
    auto const stored = r.peek("RCC", one.reg);
    r.write("RCC", one.reg, stored ^ bits, false);
    CHECK((r.peek("RCC", one.reg) & bits) == (stored & bits));
    CHECK((r.read("RCC", one.reg, false) & bits) == 0);
    r.write("RCC", one.reg, stored ^ bits, true);
    CHECK((r.peek("RCC", one.reg) & bits) == ((stored ^ bits) & bits));
  }
}

TEST_CASE(
    "RM0481 11.5.1: ADCDACSEL, TIMICSEL and the FDCAN12 bits are Secure while any peripheral they "
    "serve is")
{
  struct row
  {
    std::string_view sec_reg;
    std::string_view sec;
    std::string_view reg;
    std::string_view field;
  };
  for(auto const& one : std::initializer_list<row>{
          {"SECCFGR1", "DAC1SEC",   "RCC_CCIPR5",   "ADCDACSEL" },
          {"SECCFGR3", "ADC12SEC",  "RCC_CCIPR5",   "ADCDACSEL" },
          {"SECCFGR2", "FDCAN2SEC", "RCC_CCIPR5",   "FDCAN12SEL"},
          {"SECCFGR1", "TIM12SEC",  "RCC_CCIPR1",   "TIMICSEL"  },
          {"SECCFGR2", "TIM15SEC",  "RCC_CCIPR1",   "TIMICSEL"  },
          {"SECCFGR1", "LPTIM2SEC", "RCC_CCIPR1",   "TIMICSEL"  },
          {"SECCFGR2", "FDCAN2SEC", "RCC_APB1HENR", "FDCAN12EN" },
          {"SECCFGR2", "FDCAN1SEC", "RCC_APB1HENR", "FDCAN12EN" },
  })
  {
    std::string const name = std::string{one.sec} + " " + std::string{one.field};
    CAPTURE(name);
    for(auto const secured : {false, true})
    {
      CAPTURE(secured);
      popcorn::testing::h573_secure_rig const r{"h573_rcc_ll"};
      auto const                              bits = r.bit("RCC", one.reg, one.field);
      r.write(
          "GTZC1_TZSC", one.sec_reg, secured ? r.bit("GTZC1_TZSC", one.sec_reg, one.sec) : 0, true);
      auto const stored = r.peek("RCC", one.reg);
      r.write("RCC", one.reg, stored ^ bits, false);
      CHECK((r.peek("RCC", one.reg) & bits) == ((secured ? stored : stored ^ bits) & bits));
    }
  }
}

TEST_CASE(
    "RM0481 11.5.1 and 7.11 FLASH_SECCR.INV: FLITFEN and FLITFLPEN follow the FLASH security "
    "state")
{
  popcorn::testing::h573_secure_rig const r{"h573_rcc_ll"};
  struct bit_of
  {
    std::string_view reg;
    std::uint32_t    bits;
  };
  auto const enables = std::to_array<bit_of>({
      {"RCC_AHB1ENR",   r.bit("RCC", "RCC_AHB1ENR",   "FLITFEN")  },
      {"RCC_AHB1LPENR", r.bit("RCC", "RCC_AHB1LPENR", "FLITFLPEN")},
  });
  for(auto const& [reg, bits] : enables)
  {
    std::string const name{reg};
    CAPTURE(name);
    REQUIRE((r.peek("RCC", reg) & bits) == bits);
    r.write("RCC", reg, r.peek("RCC", reg) & ~bits, false);
    CHECK((r.peek("RCC", reg) & bits) == bits);
    CHECK((r.read("RCC", reg, false) & bits) == 0);
  }
  r.write("FLASH", "SECKEYR", 0x4567'0123, true);
  r.write("FLASH", "SECKEYR", 0xcdef'89ab, true);
  auto const inv = r.bit("FLASH", "SECCR", "INV");
  r.write("FLASH", "SECCR", inv, true);
  REQUIRE((r.peek("FLASH", "SECCR") & inv) == inv);
  for(auto const& [reg, bits] : enables)
  {
    std::string const name{reg};
    CAPTURE(name);
    CHECK((r.read("RCC", reg, false) & bits) == bits);
    r.write("RCC", reg, r.peek("RCC", reg) & ~bits, false);
    CHECK((r.peek("RCC", reg) & bits) == 0);
  }
}

TEST_CASE("RM0481: RCC_PRIVCFGR needs a privileged access and its SPRIV bit a Secure one")
{
  popcorn::testing::h573_secure_rig const r;
  using popcorn::bus_attrs;
  using popcorn::initiator;
  constexpr bus_attrs secure_priv{.by = initiator::cpu, .secure = true, .privileged = true};
  constexpr bus_attrs nonsecure_priv{.by = initiator::cpu, .secure = false, .privileged = true};
  constexpr bus_attrs nonsecure_unpriv{.by = initiator::cpu, .secure = false, .privileged = false};
  r.write_as("RCC", "RCC_PRIVCFGR", 0x3, nonsecure_unpriv);
  CHECK(r.peek("RCC", "RCC_PRIVCFGR") == 0);
  r.write_as("RCC", "RCC_PRIVCFGR", 0x3, nonsecure_priv);
  CHECK(r.peek("RCC", "RCC_PRIVCFGR") == 0x2);
  r.write_as("RCC", "RCC_PRIVCFGR", 0x3, secure_priv);
  CHECK(r.peek("RCC", "RCC_PRIVCFGR") == 0x3);
}

TEST_CASE("RM0481: RCC_SECCFGR is privileged with SPRIV, a Non-secure write raises RCCF")
{
  popcorn::testing::h573_secure_rig const r;
  using popcorn::bus_attrs;
  using popcorn::initiator;
  constexpr bus_attrs secure_priv{.by = initiator::cpu, .secure = true, .privileged = true};
  constexpr bus_attrs secure_unpriv{.by = initiator::cpu, .secure = true, .privileged = false};
  constexpr bus_attrs nonsecure_priv{.by = initiator::cpu, .secure = false, .privileged = true};
  auto const          bits = std::uint32_t{1};
  CHECK(r.read_as("RCC", "RCC_SECCFGR", nonsecure_priv) == 0);
  CHECK_FALSE(r.illegal_flag("RCCF"));
  r.write_as("RCC", "RCC_SECCFGR", bits, secure_unpriv);
  CHECK(r.peek("RCC", "RCC_SECCFGR") == bits);
  r.write_as("RCC", "RCC_SECCFGR", 0, secure_unpriv);
  r.write_as("RCC", "RCC_PRIVCFGR", 0x1, secure_priv);
  r.write_as("RCC", "RCC_SECCFGR", bits, secure_unpriv);
  CHECK(r.peek("RCC", "RCC_SECCFGR") == 0);
  CHECK_FALSE(r.illegal_flag("RCCF"));
  r.write_as("RCC", "RCC_SECCFGR", bits, nonsecure_priv);
  CHECK(r.peek("RCC", "RCC_SECCFGR") == 0);
  CHECK(r.illegal_flag("RCCF"));
}

TEST_CASE("an H573 description without RCC_CR.HSEEXT builds at TZEN=0 and throws at TZEN=1")
{
  auto desc = h573();
  auto rcc =
      std::ranges::find(desc.peripherals, std::string_view{"RCC"}, &popcorn::peripheral_desc::name);
  REQUIRE(rcc != desc.peripherals.end());
  auto cr =
      std::ranges::find(rcc->registers, std::string_view{"CR"}, &popcorn::register_desc::name);
  REQUIRE(cr != rcc->registers.end());
  REQUIRE(
      std::erase_if(cr->fields, [](popcorn::field_desc const& f) { return f.name == "HSEEXT"; })
      == 1);
  stm32::register_builtin_models();
  CHECK_NOTHROW(
      core::machine(desc, popcorn::arch::armv8m::factory(), popcorn::testing::stm32_options()));
  CHECK_THROWS_AS(
      core::machine(
          desc, popcorn::arch::armv8m::factory(),
          popcorn::testing::h573_secure_rig::options({.tzen = true})),
      popcorn::config_error);
}

TEST_CASE(
    "RM0481 11.5.1: a Secure RTC function makes RTCPRE, RTCEN and RTCSEL RAZ/WI to Non-secure "
    "accesses, VSWRST takes the write")
{
  popcorn::testing::h573_secure_rig const r{"h573_rcc_ll"};
  r.write("PWR", "PWR_DBPCR", 1, false);
  auto const rtcpre = r.bit("RCC", "RCC_CFGR1", "RTCPRE");
  auto const backup = r.bit("RCC", "RCC_BDCR", "RTCEN") | r.bit("RCC", "RCC_BDCR", "RTCSEL");
  r.write("RTC", "SECCFGR", r.bit("RTC", "SECCFGR", "SEC"), true);
  r.write("RCC", "RCC_CFGR1", rtcpre, false);
  CHECK((r.peek("RCC", "RCC_CFGR1") & rtcpre) == 0);
  r.write("RCC", "RCC_BDCR", backup, false);
  CHECK((r.peek("RCC", "RCC_BDCR") & backup) == 0);
  r.write("RCC", "RCC_CFGR1", rtcpre, true);
  CHECK((r.read("RCC", "RCC_CFGR1", false) & rtcpre) == 0);
  CHECK((r.read("RCC", "RCC_CFGR1", true) & rtcpre) == rtcpre);
  auto const vswrst = r.bit("RCC", "RCC_BDCR", "VSWRST");
  r.write("RCC", "RCC_BDCR", vswrst, false);
  CHECK((r.peek("RCC", "RCC_BDCR") & vswrst) == vswrst);
}

TEST_CASE("RM0481 11.4.8: the CMSIS SystemInit run after the bootloader leaves HSI as SYSCLK")
{
  stm32_fixture f{h573(), "h573_rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  std::vector<std::string> warnings;
  auto const               sink = f.target->add_log_sink([&](core::log_record const& record) {
    if(record.kind == core::log_kind::model_warning)
    {
      warnings.push_back(record.message);
    }
  });
  f.set("pc", popcorn::testing::sym("h573_rcc_ll", "SystemInit"));
  f.set("lr", popcorn::testing::sym("h573_rcc_ll", "idle") | 1u);
  idle_until(f, std::chrono::microseconds{10});
  auto const pc   = f.target->regs().read(*f.target->regs().find("pc"));
  auto const idle = popcorn::testing::sym("h573_rcc_ll", "idle");
  CHECK(pc >= idle);
  CHECK(pc < idle + 16);
  CHECK(f.field("RCC", "RCC_CFGR1", "SW") == 0);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIV") == 1);
  CHECK(probe(f).hz("sysclk") == 32 * mhz);
  CHECK(probe(f).hz("hclk") == 32 * mhz);
  CHECK(probe(f).hz("pll1_p") == 0);
  CHECK(f.target->virtual_clock().core_hz() == 32 * mhz);
  CHECK(warnings.empty());
}

TEST_CASE("H573 board: the SystemInit that clears HSIDIV keeps it until PLL1 stops driving SYSCLK")
{
  stm32_fixture f{h573(), "h573_rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  std::vector<std::string> warnings;
  auto const               sink   = f.target->add_log_sink([&](core::log_record const& record) {
    if(record.kind == core::log_kind::model_warning)
    {
      warnings.push_back(record.message);
    }
  });
  auto const&              clocks = probe(f);
  auto const               bit    = [](std::string_view field) { return lsb_of("RCC_CR", field); };
  write(f, "RCC_CR", bit("HSION"));
  CHECK(f.field("RCC", "RCC_CR", "HSIDIV") == 1);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 1);
  CHECK(clocks.hz("hclk") == 250 * mhz);
  write(f, "RCC_CFGR1", 0);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 0);
  CHECK(clocks.hz("hclk") == 32 * mhz);
  write(f, "RCC_CFGR2", 0);
  CHECK(clocks.hz("hclk") == 32 * mhz);
  write(
      f, "RCC_CR",
      peek(f, "RCC_CR")
          & ~(bit("HSEON")
              | bit("HSECSSON")
              | bit("HSEBYP")
              | bit("HSEEXT")
              | 3u * bit("HSIDIV")
              | bit("HSIKERON")
              | bit("CSION")
              | bit("CSIKERON")
              | bit("HSI48ON")
              | bit("PLL1ON")
              | bit("PLL2ON")
              | bit("PLL3ON")));
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  CHECK(f.field("RCC", "RCC_CR", "HSIDIV") == 0);
  CHECK(clocks.hz("hclk") == 32 * mhz);
  write(f, "RCC_PLL1CFGR", 0);
  write(f, "RCC_PLL1DIVR", 0x01010280u);
  write(f, "RCC_PLL1FRACR", 0);
  CHECK(clocks.hz("pll1_p") == 0);
  f.set("pc", popcorn::testing::sym("h573_rcc_ll", "idle"));
  idle_until(f, std::chrono::microseconds{2});
  CHECK(f.field("RCC", "RCC_CR", "HSIDIVF") == 1);
  CHECK(clocks.hz("hclk") == 64 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == 64 * mhz);
  CHECK(warnings.empty());
}

namespace
{
void set_range(stm32_fixture const& f, std::uint32_t vos)
{
  auto const& desc  = f.target->peripheral("PWR").description();
  auto const* found = popcorn::find_register(desc, std::string_view{"PWR_VOSCR"});
  auto const  bits =
      std::ranges::find(found->fields, std::string_view{"VOS"}, &popcorn::field_desc::name);
  REQUIRE(f.target->mem().write(desc.base + found->offset, 4, vos << bits->lsb).has_value());
  idle_until(f, std::chrono::microseconds{100});
}

auto range_level(stm32_fixture const& f) -> std::uint32_t
{
  auto* const source = f.model_of<stm32::voltage_range_source>("PWR");
  REQUIRE(source != nullptr);
  return source->active_level();
}

struct pll_leg
{
  std::string_view title;
  std::uint32_t    vcosel;
  std::int32_t     vos;
  std::uint32_t    m;
  std::uint32_t    n;
  std::uint32_t    p;
  bool             output;
  bool             warns;
};

void run_leg(pll_leg const& one, bool strict)
{
  CAPTURE(one.title);
  auto options                    = with_listener();
  options.strict_peripherals      = strict;
  auto                          f = idle_fixture(std::move(options));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  if(one.vos >= 0)
  {
    set_range(f, static_cast<std::uint32_t>(one.vos));
  }
  REQUIRE(range_level(f) == (one.vos >= 0 ? 3u - static_cast<std::uint32_t>(one.vos) : 3u));
  set(f, "RCC_PLL1CFGR", "PLL1SRC", 1);
  set(f, "RCC_PLL1CFGR", "PLL1VCOSEL", one.vcosel);
  set(f, "RCC_PLL1CFGR", "DIVM1", one.m);
  set(f, "RCC_PLL1DIVR", "PLL1N", one.n - 1);
  set(f, "RCC_PLL1DIVR", "PLL1P", one.p - 1);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", one.output ? 1 : 0);
  auto&      regs = f.target->peripheral("RCC");
  auto const at   = offset_of("RCC_CR");
  auto const cr   = peek(f, "RCC_CR") | lsb_of("RCC_CR", "PLL1ON");
  if(strict and one.warns)
  {
    CHECK_THROWS_AS(
        static_cast<void>(f.target->model("RCC")->on_write(
            regs, at, 4, regs.peek(at), cr, {.pc = 0, .now = icount{0}})),
        popcorn::model_error);
    CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
    CHECK_THROWS_AS(
        static_cast<void>(f.target->mem().write(regs.description().base + at, 4, cr)),
        popcorn::model_error);
    CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  }
  else
  {
    write(f, "RCC_CR", cr);
    idle_until(f, delay);
    CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  }
  auto const limits = std::ranges::count_if(logged, [](core::log_record const& record) {
    return record.message.contains("outside its limits");
  });
  CHECK(limits == (one.warns ? 1 : 0));
  if(one.warns and not strict)
  {
    auto const named = std::format("at VOS{},", one.vos >= 0 ? 3 - one.vos : 3);
    CHECK(std::ranges::any_of(logged, [&](core::log_record const& record) {
      return record.message.contains(named);
    }));
  }
}
}

TEST_CASE(
    "The H5 datasheet PLL characteristics, inferred: a PLL enabled outside the limits of its "
    "PLLxVCOSEL table warns once, the PLL still locks")
{
  constexpr std::array legs{
      pll_leg{"wide, VOS3, a 320 MHz VCO",        0, -1, 4,  40,  3, false, false},
      pll_leg{"wide, a 128 MHz VCO",              0, -1, 4,  16,  3, false, false},
      pll_leg{"wide, a 120 MHz VCO",              0, -1, 4,  15,  3, false, true },
      pll_leg{"wide, a 560 MHz VCO",              0, -1, 4,  70,  3, false, false},
      pll_leg{"wide, a 576 MHz VCO",              0, -1, 2,  36,  3, false, true },
      pll_leg{"wide, a 16 MHz reference",         0, -1, 2,  20,  3, false, false},
      pll_leg{"wide, a 1 MHz reference",          0, -1, 32, 150, 3, false, true },
      pll_leg{"wide, VOS3, a 200 MHz P output",   0, -1, 4,  50,  2, true,  true },
      pll_leg{"wide, VOS3, a 100 MHz P output",   0, -1, 4,  50,  4, true,  false},
      pll_leg{"wide, VOS0, a 200 MHz P output",   0, 3,  4,  50,  2, true,  false},
      pll_leg{"wide, VOS2, a 140 MHz P output",   0, 1,  4,  70,  4, true,  false},
      pll_leg{"wide, VOS2, a 160 MHz P output",   0, 1,  4,  40,  2, true,  true },
      pll_leg{"wide, VOS1, a 200 MHz P output",   0, 2,  4,  50,  2, true,  false},
      pll_leg{"wide, VOS1, a 220 MHz P output",   0, 2,  4,  55,  2, true,  true },
      pll_leg{"wide, VOS0, a 256 MHz P output",   0, 3,  4,  64,  2, true,  true },
      pll_leg{"medium, a 200 MHz VCO",            1, -1, 16, 100, 3, false, false},
      pll_leg{"medium, a 420 MHz VCO",            1, -1, 16, 210, 3, false, false},
      pll_leg{"medium, a 450 MHz VCO",            1, -1, 16, 225, 3, false, true },
      pll_leg{"wide, the same 450 MHz VCO",       0, -1, 16, 225, 3, false, false},
      pll_leg{"medium, a 4 MHz reference",        1, -1, 8,  40,  3, false, true },
      pll_leg{"medium, VOS3, a 100 MHz P output", 1, -1, 16, 100, 2, true,  true },
      pll_leg{"medium, VOS3, a 50 MHz P output",  1, -1, 16, 100, 4, true,  false},
  };
  for(auto const& one : legs)
  {
    run_leg(one, false);
    run_leg(one, true);
  }
}

TEST_CASE("a VOS write that lowers the range under a running PLL1 warns once at the new range")
{
  auto                          f = idle_fixture();
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  set_range(f, 3);
  set(f, "RCC_PLL1CFGR", "PLL1SRC", 1);
  set(f, "RCC_PLL1CFGR", "DIVM1", 4);
  set(f, "RCC_PLL1DIVR", "PLL1N", 49);
  set(f, "RCC_PLL1DIVR", "PLL1P", 1);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  auto const limits = [&] {
    return std::ranges::count_if(logged, [](core::log_record const& record) {
      return record.message.contains("outside its limits");
    });
  };
  CHECK(limits() == 0);
  set_range(f, 0);
  REQUIRE(range_level(f) == 3);
  CHECK(limits() == 1);
  set_range(f, 3);
  set_range(f, 0);
  CHECK(limits() == 1);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
}

namespace
{
void write_vos(stm32_fixture const& f, std::uint32_t vos)
{
  auto&       regs  = f.target->peripheral("PWR");
  auto const* found = popcorn::find_register(regs.description(), std::string_view{"PWR_VOSCR"});
  auto const  bits =
      std::ranges::find(found->fields, std::string_view{"VOS"}, &popcorn::field_desc::name);
  static_cast<void>(f.target->model("PWR")->on_write(
      regs, found->offset, 4, regs.peek(found->offset), vos << bits->lsb,
      {.pc = 0, .now = icount{0}}));
}

void configure_pll1(stm32_fixture const& f, std::uint32_t p)
{
  set(f, "RCC_PLL1CFGR", "PLL1SRC", 1);
  set(f, "RCC_PLL1CFGR", "PLL1VCOSEL", 0);
  set(f, "RCC_PLL1CFGR", "DIVM1", 4);
  set(f, "RCC_PLL1DIVR", "PLL1N", 49);
  set(f, "RCC_PLL1DIVR", "PLL1P", p - 1);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
}

void enable_pll1(stm32_fixture const& f)
{
  auto&      regs = f.target->peripheral("RCC");
  auto const at   = offset_of("RCC_CR");
  static_cast<void>(f.target->model("RCC")->on_write(
      regs, at, 4, regs.peek(at), peek(f, "RCC_CR") | lsb_of("RCC_CR", "PLL1ON"),
      {.pc = 0, .now = icount{0}}));
}

auto limit_warnings(std::vector<core::log_record> const& logged) -> std::ptrdiff_t
{
  return std::ranges::count_if(logged, [](core::log_record const& record) {
    return record.message.contains("outside its limits");
  });
}

auto vos_field(stm32_fixture const& f) -> std::uint32_t
{
  return f.field("PWR", "PWR_VOSCR", "VOS");
}

auto strict_options(bool strict) -> core::machine_options
{
  auto options               = with_listener();
  options.strict_peripherals = strict;
  return options;
}
}

TEST_CASE("H5 VOS3 to VOS0 under a running PLL1 raises nothing, VOS0 to VOS3 raises under strict")
{
  auto f = idle_fixture(strict_options(true));
  configure_pll1(f, 4);
  enable_pll1(f);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK_NOTHROW(write_vos(f, 3));
  idle_until(f, std::chrono::microseconds{100});
  REQUIRE(range_level(f) == 0);
  set(f, "RCC_CR", "PLL1ON", 0);
  idle_until(f, delay);
  configure_pll1(f, 2);
  enable_pll1(f);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK_THROWS_AS(write_vos(f, 0), popcorn::model_error);
  CHECK(vos_field(f) == 3);
  CHECK(f.model_of<stm32::voltage_range_source>("PWR")->target_level() == 0);
  idle_until(f, std::chrono::microseconds{100});
  CHECK(range_level(f) == 0);
}

TEST_CASE("H5 VOS write to a range that puts a running PLL1 outside its limits warns once")
{
  auto                          f = idle_fixture(strict_options(false));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  set_range(f, 3);
  configure_pll1(f, 2);
  enable_pll1(f);
  idle_until(f, delay);
  REQUIRE(limit_warnings(logged) == 0);
  write_vos(f, 0);
  CHECK(limit_warnings(logged) == 1);
  idle_until(f, std::chrono::microseconds{100});
  REQUIRE(range_level(f) == 3);
  CHECK(limit_warnings(logged) == 1);
}

TEST_CASE("H5 PLL1 enabled during the VOS0 to VOS3 steps raises under strict")
{
  auto f = idle_fixture(strict_options(true));
  set_range(f, 3);
  configure_pll1(f, 2);
  write_vos(f, 0);
  idle_until(f, std::chrono::microseconds{15});
  REQUIRE(range_level(f) == 0);
  CHECK_THROWS_AS(enable_pll1(f), popcorn::model_error);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  idle_until(f, std::chrono::microseconds{100});
  REQUIRE(range_level(f) == 3);
  CHECK_THROWS_AS(enable_pll1(f), popcorn::model_error);
}

TEST_CASE(
    "H5 PLL1 enabled while a VOS write to a higher range is in flight is checked against the "
    "range still applied")
{
  auto f = idle_fixture(strict_options(true));
  configure_pll1(f, 2);
  write_vos(f, 3);
  idle_until(f, std::chrono::microseconds{15});
  REQUIRE(range_level(f) == 3);
  REQUIRE(f.model_of<stm32::voltage_range_source>("PWR")->target_level() == 0);
  CHECK_THROWS_AS(enable_pll1(f), popcorn::model_error);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  idle_until(f, std::chrono::microseconds{100});
  REQUIRE(range_level(f) == 0);
  CHECK_NOTHROW(enable_pll1(f));
}

TEST_CASE("RM0481 11.8: the DTS follows DTSEN and DTSRST resets its registers")
{
  auto       f   = idle_fixture();
  auto const cfg = f.target->peripheral("DTS").description().base;
  CHECK(f.target->clock_gated("DTS"));
  set(f, "RCC_APB1HENR", "DTSEN", 1);
  CHECK_FALSE(f.target->clock_gated("DTS"));
  REQUIRE(f.target->mem().write(cfg, 4, 0x0001'0010).has_value());
  CHECK(f.target->mem().read(cfg, 4).value() == 0x0001'0010);
  popcorn::testing::rcc_reset_pulse(f, "RCC_APB1HRSTR", "DTSRST");
  CHECK(f.target->mem().read(cfg, 4).value() == 0);
  CHECK(f.target->mem().read(cfg + 0x08, 4).value() == 0x1C48);
  set(f, "RCC_APB1HENR", "DTSEN", 0);
  CHECK(f.target->clock_gated("DTS"));
}

namespace
{
constexpr std::array<char, 3> output_letters{'P', 'Q', 'R'};

struct divider_codes
{
  std::uint32_t p{1};
  std::uint32_t q{1};
  std::uint32_t r{1};

  [[nodiscard]] auto of(std::size_t output) const -> std::uint32_t
  {
    return output == 0 ? p : output == 1 ? q : r;
  }
};

auto messages_with(std::vector<core::log_record> const& logged, std::string_view text)
    -> std::ptrdiff_t
{
  return std::ranges::count_if(
      logged, [&](core::log_record const& record) { return record.message.contains(text); });
}

void configure_pll(
    stm32_fixture const& f,
    unsigned             pll,
    std::uint32_t        vcosel,
    std::uint32_t        m,
    std::uint32_t        n,
    divider_codes        codes,
    std::uint32_t        enables)
{
  auto const config   = std::format("RCC_PLL{}CFGR", pll);
  auto const dividers = std::format("RCC_PLL{}DIVR", pll);
  set(f, config, std::format("PLL{}SRC", pll), 1);
  set(f, config, std::format("PLL{}VCOSEL", pll), vcosel);
  set(f, config, std::format("DIVM{}", pll), m);
  set(f, dividers, std::format("PLL{}N", pll), n - 1);
  for(std::size_t output = 0; output < output_letters.size(); ++output)
  {
    set(f, dividers, std::format("PLL{}{}", pll, output_letters[output]), codes.of(output));
    set(f, config, std::format("PLL{}{}EN", pll, output_letters[output]), enables >> output & 1u);
  }
}

auto output_bits(unsigned pll, std::uint32_t outputs) -> std::uint32_t
{
  auto const config = std::format("RCC_PLL{}CFGR", pll);
  auto       bits   = std::uint32_t{};
  for(std::size_t output = 0; output < output_letters.size(); ++output)
  {
    if(outputs >> output & 1u)
    {
      bits |= lsb_of(config, std::format("PLL{}{}EN", pll, output_letters[output]));
    }
  }
  return bits;
}

void write_refusing(stm32_fixture const& f, std::string_view reg, std::uint32_t value, bool refused)
{
  if(not refused)
  {
    write(f, reg, value);
    return;
  }
  auto&      regs = f.target->peripheral("RCC");
  auto const at   = offset_of(reg);
  CHECK_THROWS_AS(
      static_cast<void>(f.target->model("RCC")->on_write(
          regs, at, 4, regs.peek(at), value, {.pc = 0, .now = icount{0}})),
      popcorn::model_error);
  CHECK_THROWS_AS(
      static_cast<void>(f.target->mem().write(regs.description().base + at, 4, value)),
      popcorn::model_error);
}

void check_outputs(
    stm32_fixture const& f,
    unsigned             pll,
    std::uint64_t        vco,
    divider_codes        codes,
    std::uint32_t        running)
{
  for(std::size_t output = 0; output < output_letters.size(); ++output)
  {
    auto const name = std::format("pll{}_{}", pll, static_cast<char>(output_letters[output] + 32));
    CAPTURE(name);
    CHECK(probe(f).hz(name) == (running >> output & 1u ? vco / (codes.of(output) + 1) : 0));
  }
}

struct early_leg
{
  std::string_view title;
  unsigned         pll;
  std::uint32_t    vcosel;
  std::uint32_t    m;
  std::uint32_t    n;
  divider_codes    codes;
  std::uint32_t    enables;
  bool             reserved;
  bool             limits;
  bool             without_pwr;
};

void run_early(early_leg const& one, bool strict)
{
  CAPTURE(one.title);
  CAPTURE(strict);
  auto options = strict_options(strict);
  if(one.without_pwr)
  {
    options.models.insert_or_assign(
        "PWR",
        [](periph::model_context& ctx, popcorn::peripheral_desc const&)
            -> std::shared_ptr<periph::model> { return std::make_shared<listener>(ctx); });
  }
  auto                          f = idle_fixture(std::move(options));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  if(not one.without_pwr)
  {
    set_range(f, 3);
  }
  configure_pll(f, one.pll, one.vcosel, one.m, one.n, one.codes, one.enables);
  CHECK(logged.empty());
  auto const on      = std::format("PLL{}ON", one.pll);
  auto const ready   = std::format("PLL{}RDY", one.pll);
  auto const cr      = peek(f, "RCC_CR") | lsb_of("RCC_CR", on);
  auto const refused = strict and (one.reserved or one.limits);
  auto const legal_n = refused and one.limits ? 25u : one.n;
  write_refusing(f, "RCC_CR", cr, refused);
  if(refused)
  {
    CHECK(f.field("RCC", "RCC_CR", on) == 0);
    configure_pll(f, one.pll, one.vcosel, one.m, legal_n, {.p = 1, .q = 1, .r = 1}, one.enables);
    write(f, "RCC_CR", cr);
  }
  idle_until(f, delay);
  CHECK(f.field("RCC", "RCC_CR", ready) == 1);
  CHECK(messages_with(logged, "reserved divider") == (one.reserved ? 1 : 0));
  CHECK(messages_with(logged, "outside its limits") == (one.limits ? 1 : 0));
  CHECK(logged.size() == (one.reserved or one.limits ? 1u : 0u));
  check_outputs(
      f, one.pll, 32 * mhz / one.m * legal_n, refused ? divider_codes{} : one.codes, one.enables);
}

enum class verdict
{
  accepted,
  reserved,
  limit,
};

struct late_leg
{
  std::string_view title;
  unsigned         pll;
  std::uint32_t    n;
  divider_codes    codes;
  std::uint32_t    raised;
  std::int32_t     vos;
  verdict          expect;
  bool             ready_first;
};

void run_late(late_leg const& one, bool strict)
{
  CAPTURE(one.title);
  CAPTURE(strict);
  auto                          f = idle_fixture(strict_options(strict));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  if(one.vos >= 0)
  {
    set_range(f, static_cast<std::uint32_t>(one.vos));
  }
  configure_pll(f, one.pll, 0, 4, one.n, one.codes, 0);
  auto const on     = std::format("PLL{}ON", one.pll);
  auto const ready  = std::format("PLL{}RDY", one.pll);
  auto const config = std::format("RCC_PLL{}CFGR", one.pll);
  write(f, "RCC_CR", peek(f, "RCC_CR") | lsb_of("RCC_CR", on));
  if(one.ready_first)
  {
    idle_until(f, delay);
  }
  REQUIRE(f.field("RCC", "RCC_CR", ready) == (one.ready_first ? 1u : 0u));
  auto const before  = peek(f, config);
  auto const bits    = output_bits(one.pll, one.raised);
  auto const refused = strict and one.expect != verdict::accepted;
  write_refusing(f, config, before | bits, refused);
  CHECK(peek(f, config) == (refused ? before : (before | bits)));
  CHECK(f.field("RCC", "RCC_CR", on) == 1);
  idle_until(f, delay);
  CHECK(f.field("RCC", "RCC_CR", ready) == 1);
  CHECK(messages_with(logged, "reserved divider") == (one.expect == verdict::reserved ? 1 : 0));
  CHECK(messages_with(logged, "outside its limits") == (one.expect == verdict::limit ? 1 : 0));
  CHECK(logged.size() == (one.expect == verdict::accepted ? 0u : 1u));
  check_outputs(f, one.pll, 8 * mhz * one.n, one.codes, refused ? 0 : one.raised);
}
}

TEST_CASE(
    "RM0481 11.8.10: PLL1P takes the even divisions only, another one enabled at PLL1ON warns "
    "once and the PLL still locks")
{
  constexpr auto       pen = 1u;
  constexpr std::array legs{
      early_leg{"PLL1P /2",                    1, 0, 4,  25,  {1, 1, 1},   pen, false, false, false},
      early_leg{"PLL1P /4",                    1, 0, 4,  25,  {3, 1, 1},   pen, false, false, false},
      early_leg{"PLL1P /128",                  1, 0, 4,  25,  {127, 1, 1}, pen, false, false, false},
      early_leg{"PLL1P /1",                    1, 0, 4,  25,  {0, 1, 1},   pen, true,  false, false},
      early_leg{"PLL1P /3",                    1, 0, 4,  25,  {2, 1, 1},   pen, true,  false, false},
      early_leg{"PLL1P /5",                    1, 0, 4,  25,  {4, 1, 1},   pen, true,  false, false},
      early_leg{"PLL1P /127",                  1, 0, 4,  25,  {126, 1, 1}, pen, true,  false, false},
      early_leg{"PLL1P /1 with PLL1PEN clear", 1, 0, 4,  25,  {0, 1, 1},   0,   false, false, false},
      early_leg{"PLL1Q and PLL1R /3",          1, 0, 4,  25,  {1, 2, 2},   6,   false, false, false},
      early_leg{"PLL1P /3, medium VCO range",  1, 1, 16, 100, {2, 1, 1},   pen, true,  false, false},
      early_leg{"PLL1P /1 and a 120 MHz VCO",  1, 0, 4,  15,  {0, 1, 1},   pen, true,  true,  false},
      early_leg{"PLL2P /1",                    2, 0, 4,  25,  {0, 1, 1},   pen, false, false, false},
      early_leg{"PLL2P /3",                    2, 0, 4,  25,  {2, 1, 1},   pen, false, false, false},
      early_leg{"PLL3P /1",                    3, 0, 4,  25,  {0, 1, 1},   pen, false, false, false},
      early_leg{"PLL3P /3",                    3, 0, 4,  25,  {2, 1, 1},   pen, false, false, false},
      early_leg{"PLL1P /3 with no PWR model",  1, 0, 4,  25,  {2, 1, 1},   pen, true,  false, true },
  };
  for(auto const& one : legs)
  {
    run_early(one, false);
    run_early(one, true);
  }
}

TEST_CASE(
    "RM0481 11.8.7: an output enable raised while the PLL runs is checked like the one at PLLxON, "
    "H573 board for PLL1")
{
  constexpr std::array legs{
      late_leg{"PLL1PEN raised late, P /2",               1, 25, {1, 1, 1}, 1, 3,  verdict::accepted, true },
      late_leg{"PLL1PEN raised late, P /1",               1, 25, {0, 1, 1}, 1, 3,  verdict::reserved, true },
      late_leg{"PLL1PEN raised late, P /3",               1, 25, {2, 1, 1}, 1, 3,  verdict::reserved, true },
      late_leg{
               "PLL1PEN raised before PLL1RDY, P /1",     1, 25, {0, 1, 1}, 1, 3,  verdict::reserved, false},
      late_leg{
               "PLL1QEN and PLL1REN raised late, /3",     1, 25, {1, 2, 2}, 6, 3,  verdict::accepted, true },
      late_leg{"PLL1PEN and PLL1QEN raised, P /3",        1, 25, {2, 1, 1}, 3, 3,  verdict::reserved, true },
      late_leg{"PLL2P raised late, P /1",                 2, 25, {0, 1, 1}, 1, 3,  verdict::accepted, true },
      late_leg{"PLL3P raised late, P /1",                 3, 25, {0, 1, 1}, 1, 3,  verdict::accepted, true },
      late_leg{
               "PLL2Q raised late above 100 MHz, VOS3",   2, 25, {1, 0, 1}, 2, -1, verdict::limit,    true },
      late_leg{
               "PLL2Q raised late at 50 MHz, VOS3",       2, 25, {1, 3, 1}, 2, -1, verdict::accepted, true },
      late_leg{
               "PLL1QEN raised late above 100 MHz, VOS3", 1, 25, {1, 0, 1}, 2, -1, verdict::limit,    true },
      late_leg{
               "PLL1REN raised late at 50 MHz, VOS3",     1, 25, {1, 1, 3}, 4, -1, verdict::accepted, true },
  };
  for(auto const& one : legs)
  {
    run_late(one, false);
    run_late(one, true);
  }
}

TEST_CASE("an H5 PLL1 restarted with a reserved PLL1P divider warns once and runs at VCO / divider")
{
  auto                          f = idle_fixture(strict_options(false));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  set_range(f, 3);
  configure_pll(f, 1, 0, 4, 25, {2, 1, 1}, 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  set(f, "RCC_CR", "PLL1ON", 0);
  idle_until(f, delay);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(messages_with(logged, "reserved divider") == 1);
  CHECK(probe(f).hz("pll1_p") == 200 * mhz / 3);
}

TEST_CASE("a strict refusal of a late PLL1PEN leaves PLL1 usable, the PLL1 fields stay held")
{
  auto f = idle_fixture(strict_options(true));
  set_range(f, 3);
  configure_pll(f, 1, 0, 4, 25, {0, 1, 1}, 0);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  auto const config = peek(f, "RCC_PLL1CFGR");
  write_refusing(f, "RCC_PLL1CFGR", config | lsb_of("RCC_PLL1CFGR", "PLL1PEN"), true);
  REQUIRE(peek(f, "RCC_PLL1CFGR") == config);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 1);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  set(f, "RCC_PLL1DIVR", "PLL1P", 1);
  CHECK(f.field("RCC", "RCC_PLL1DIVR", "PLL1P") == 0);
  write_refusing(f, "RCC_PLL1CFGR", config | lsb_of("RCC_PLL1CFGR", "PLL1PEN"), true);
  set(f, "RCC_CR", "PLL1ON", 0);
  idle_until(f, delay);
  set(f, "RCC_PLL1DIVR", "PLL1P", 1);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  set(f, "RCC_PLL1CFGR", "PLL1PEN", 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 1);
  CHECK(probe(f).hz("pll1_p") == 100 * mhz);
}

TEST_CASE("an output enable raised with a held field changed is checked with the held field")
{
  for(auto const strict : {false, true})
  {
    CAPTURE(strict);
    auto                          f = idle_fixture(strict_options(strict));
    std::vector<core::log_record> logged;
    auto const                    sink =
        f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    set_range(f, 3);
    configure_pll(f, 1, 0, 4, 25, {1, 1, 1}, 0);
    set(f, "RCC_CR", "PLL1ON", 1);
    idle_until(f, delay);
    REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
    write(
        f, "RCC_PLL1CFGR",
        peek(f, "RCC_PLL1CFGR")
            | lsb_of("RCC_PLL1CFGR", "PLL1PEN")
            | 32u * lsb_of("RCC_PLL1CFGR", "DIVM1"));
    CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 1);
    CHECK(f.field("RCC", "RCC_PLL1CFGR", "DIVM1") == 4);
    CHECK(logged.empty());
  }
}

TEST_CASE("an H5 output enable already set or cleared while the PLL runs is not checked again")
{
  auto f = idle_fixture(strict_options(true));
  set_range(f, 3);
  configure_pll(f, 1, 0, 4, 25, {0, 1, 1}, 0);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  auto const enable = lsb_of("RCC_PLL1CFGR", "PLL1PEN");
  f.target->peripheral("RCC").poke(offset_of("RCC_PLL1CFGR"), peek(f, "RCC_PLL1CFGR") | enable);
  CHECK_NOTHROW(write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR")));
  CHECK_NOTHROW(write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~enable));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 0);
  write_refusing(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | enable, true);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 0);
}

namespace
{
auto booted_on_pll1(core::machine_options options) -> stm32_fixture
{
  stm32_fixture f{h573(), "h573_rcc_ll", std::move(options)};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  REQUIRE(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 1);
  REQUIRE(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 0);
  f.set("pc", popcorn::testing::sym("h573_rcc_ll", "idle"));
  return f;
}
}

TEST_CASE(
    "RM0481 11.8.7, measured on an STM32H573I-DK: PLLxVCOSEL keeps its value on a write while PLLx "
    "is on and ready, on PLL1, PLL2 and PLL3")
{
  for(unsigned pll = 1; pll <= 3; ++pll)
  {
    CAPTURE(pll);
    auto                          f = idle_fixture(strict_options(false));
    std::vector<core::log_record> logged;
    auto const                    sink =
        f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    auto const config = std::format("RCC_PLL{}CFGR", pll);
    auto const vcosel = std::format("PLL{}VCOSEL", pll);
    auto const enable = std::format("PLL{}PEN", pll);
    set_range(f, 3);
    configure_pll(f, pll, 0, 16, 225, {.p = 7, .q = 7, .r = 7}, 0);
    set(f, "RCC_CR", std::format("PLL{}ON", pll), 1);
    idle_until(f, delay);
    REQUIRE(f.field("RCC", "RCC_CR", std::format("PLL{}RDY", pll)) == 1);
    set(f, config, vcosel, 1);
    CHECK(f.field("RCC", config, vcosel) == 0);
    write(f, config, peek(f, config) | lsb_of(config, vcosel) | lsb_of(config, enable));
    CHECK(f.field("RCC", config, vcosel) == 0);
    CHECK(f.field("RCC", config, enable) == 1);
    CHECK(messages_with(logged, "outside its limits") == 0);
    auto& regs = f.target->peripheral("RCC");
    regs.poke(offset_of(config), peek(f, config) | lsb_of(config, vcosel));
    CHECK(f.field("RCC", config, vcosel) == 1);
  }
}

TEST_CASE(
    "RM0481 11.8.7, inferred: PLLxVCOSEL keeps its value while PLLx is ready with PLLxON clear, a "
    "poke state, and takes it with its own limits table once the PLL is off")
{
  for(unsigned pll = 1; pll <= 3; ++pll)
  {
    CAPTURE(pll);
    auto                          f = idle_fixture(strict_options(false));
    std::vector<core::log_record> logged;
    auto const                    sink =
        f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    auto const config = std::format("RCC_PLL{}CFGR", pll);
    auto const vcosel = std::format("PLL{}VCOSEL", pll);
    auto const on     = std::format("PLL{}ON", pll);
    auto const ready  = std::format("PLL{}RDY", pll);
    set_range(f, 3);
    configure_pll(f, pll, 0, 16, 225, {.p = 7, .q = 7, .r = 7}, 0);
    set(f, "RCC_CR", on, 1);
    idle_until(f, delay);
    REQUIRE(f.field("RCC", "RCC_CR", ready) == 1);
    auto& regs = f.target->peripheral("RCC");
    regs.poke(offset_of("RCC_CR"), peek(f, "RCC_CR") & ~lsb_of("RCC_CR", on));
    REQUIRE(f.field("RCC", "RCC_CR", on) == 0);
    REQUIRE(f.field("RCC", "RCC_CR", ready) == 1);
    set(f, config, vcosel, 1);
    CHECK(f.field("RCC", config, vcosel) == 0);
    regs.poke(offset_of("RCC_CR"), peek(f, "RCC_CR") & ~lsb_of("RCC_CR", ready));
    set(f, config, vcosel, 1);
    CHECK(f.field("RCC", config, vcosel) == 1);
    CHECK(messages_with(logged, "outside its limits") == 0);
    set(f, "RCC_CR", on, 1);
    idle_until(f, delay);
    CHECK(f.field("RCC", "RCC_CR", ready) == 1);
    CHECK(messages_with(logged, "outside its limits") == 1);
  }
}

TEST_CASE(
    "RM0481 11.8.7, inferred: PLLxVCOSEL keeps its value on a write while PLLxON is set and "
    "PLLxRDY is not")
{
  for(unsigned pll = 1; pll <= 3; ++pll)
  {
    CAPTURE(pll);
    auto f = idle_fixture(strict_options(false));
    set_range(f, 3);
    configure_pll(f, pll, 0, 16, 225, {.p = 7, .q = 7, .r = 7}, 0);
    auto const config = std::format("RCC_PLL{}CFGR", pll);
    auto const vcosel = std::format("PLL{}VCOSEL", pll);
    set(f, "RCC_CR", std::format("PLL{}ON", pll), 1);
    REQUIRE(f.field("RCC", "RCC_CR", std::format("PLL{}RDY", pll)) == 0);
    set(f, config, vcosel, 1);
    CHECK(f.field("RCC", config, vcosel) == 0);
  }
}

TEST_CASE(
    "RM0481 11.8.7, measured on an STM32H573I-DK: the PLLySRC of an off PLL takes a write while "
    "another PLL runs, the own PLLxSRC held inferred")
{
  auto f = idle_fixture(strict_options(false));
  set_range(f, 3);
  configure_pll(f, 1, 0, 16, 225, {.p = 7, .q = 7, .r = 7}, 0);
  set(f, "RCC_CR", "PLL1ON", 1);
  idle_until(f, delay);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  set(f, "RCC_PLL2CFGR", "PLL2SRC", 2);
  CHECK(f.field("RCC", "RCC_PLL2CFGR", "PLL2SRC") == 2);
  set(f, "RCC_PLL3CFGR", "PLL3SRC", 3);
  CHECK(f.field("RCC", "RCC_PLL3CFGR", "PLL3SRC") == 3);
  set(f, "RCC_PLL1CFGR", "PLL1SRC", 2);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1SRC") == 1);
}

TEST_CASE("ES0565 2.2.27 H573: a PLL1PEN clear while PLL1P is SYSCLK lands with one warning")
{
  auto                          f = booted_on_pll1(with_listener());
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~lsb_of("RCC_PLL1CFGR", "PLL1PEN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 0);
  REQUIRE(logged.size() == 1);
  CHECK(logged.front().kind == core::log_kind::model_warning);
  CHECK(logged.front().message.contains("PLL1PEN"));
  CHECK(logged.front().message.contains("ES0565 2.2.27"));
  CHECK(probe(f).hz("sysclk") == 0);
  CHECK(f.target->virtual_clock().core_hz() == 250 * mhz);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  auto const before = f.target->virtual_clock().time().ps;
  idle_until(f, std::chrono::microseconds{10});
  CHECK(f.target->virtual_clock().time().ps > before);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~lsb_of("RCC_PLL1CFGR", "PLL1PEN"));
  write(f, "RCC_CFGR1", 3u * lsb_of("RCC_CFGR1", "SW"));
  CHECK(logged.size() == 1);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | lsb_of("RCC_PLL1CFGR", "PLL1PEN"));
  CHECK(probe(f).hz("sysclk") == 250 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == 250 * mhz);
  CHECK(logged.size() == 1);
}

TEST_CASE("ES0565 2.2.27 H573, strict: a PLL1PEN clear while PLL1P is SYSCLK raises, word kept")
{
  auto                          f = booted_on_pll1(strict_options(true));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  auto const word   = (peek(f, "RCC_PLL1CFGR") & ~lsb_of("RCC_PLL1CFGR", "PLL1PEN"))
                    | lsb_of("RCC_PLL1CFGR", "PLL1QEN");
  auto const before = peek(f, "RCC_PLL1CFGR");
  write_refusing(f, "RCC_PLL1CFGR", word, true);
  CHECK(peek(f, "RCC_PLL1CFGR") == before);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 1);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 0);
  CHECK(probe(f).hz("sysclk") == 250 * mhz);
  CHECK(probe(f).hz("pll1_q") == 0);
  CHECK(f.target->virtual_clock().core_hz() == 250 * mhz);
  CHECK(logged.size() == 1);
}

TEST_CASE(
    "ES0565 2.2.27 H573 board: PLL1QEN takes both writes while PLL1P is SYSCLK, no log record")
{
  auto                          f = booted_on_pll1(with_listener());
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | lsb_of("RCC_PLL1CFGR", "PLL1QEN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 1);
  CHECK(probe(f).hz("pll1_q") > 0);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~lsb_of("RCC_PLL1CFGR", "PLL1QEN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1QEN") == 0);
  CHECK(probe(f).hz("pll1_q") == 0);
  CHECK(probe(f).hz("sysclk") == 250 * mhz);
  CHECK(logged.empty());
}

TEST_CASE("ES0565 2.2.27 H573: a PLL1PEN clear with SYSCLK off PLL1P lands with no log record")
{
  auto                          f = booted_on_pll1(with_listener());
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  write(f, "RCC_CFGR1", 0);
  idle_until(f, std::chrono::microseconds{10});
  REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") != 3);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~lsb_of("RCC_PLL1CFGR", "PLL1PEN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 0);
  CHECK(probe(f).hz("pll1_p") == 0);
  CHECK(logged.empty());
}
