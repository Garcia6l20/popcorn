#include "../support/inert_model.hpp"
#include "booster_clock.hpp"
#include "kernel_gate.hpp"
#include "lsi_source.hpp"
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
using popcorn::testing::stm32_fixture;
using popcorn::testing::u575;

constexpr std::uint64_t mhz = 1'000'000;

auto fixed_board() -> stm32::board const&
{
  static stm32::board const board{.rcc = {.fixed_core_clock = true}};
  return board;
}

class listener final : public popcorn::testing::inert_model,
                       public stm32::clock_listener,
                       public stm32::booster_clock_listener
{
public:
  explicit listener(periph::model_context& ctx) : context{ctx}
  {}

  periph::model_context& context;
  int                    changes{};
  int                    booster_changes{};

  [[nodiscard]] auto hz(std::string_view name) const -> std::uint64_t
  {
    return context.clock.hz(context.clock.domain(name));
  }

  void on_clock_change() override
  {
    ++changes;
  }

  void on_booster_input_change() override
  {
    ++booster_changes;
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

class write_counter final : public popcorn::testing::inert_model, public periph::bus_reset_listener
{
public:
  int resets{};
  int writes{};
  int held_writes{};

  void on_bus_reset() override
  {
    ++resets;
  }
  void on_held_write(std::uint32_t, periph::access_ctx) override
  {
    ++held_writes;
  }
  [[nodiscard]] auto claims() const -> std::vector<std::string> override
  {
    return {"POL"};
  }
  auto on_write(
      periph::register_file&,
      std::uint32_t,
      std::uint8_t,
      std::uint32_t,
      std::uint32_t,
      periph::access_ctx) -> std::expected<void, popcorn::bus_error> override
  {
    ++writes;
    return {};
  }
};

class kind_recorder final : public popcorn::testing::inert_model
{
public:
  std::vector<reset_kind> kinds;
  int                     writes{};

  [[nodiscard]] auto claims() const -> std::vector<std::string> override
  {
    return {"POL"};
  }
  void reset(periph::register_file&, reset_kind kind) override
  {
    kinds.push_back(kind);
  }
  auto on_write(
      periph::register_file&,
      std::uint32_t,
      std::uint8_t,
      std::uint32_t,
      std::uint32_t,
      periph::access_ctx) -> std::expected<void, popcorn::bus_error> override
  {
    ++writes;
    return {};
  }
};

struct reset_target
{
  std::string_view instance;
  std::string_view reg;
  std::string_view bit;
};

constexpr std::array<reset_target, 8> reset_targets{
    {
     {"CRC", "RCC_AHB1RSTR", "CRCRST"},
     {"HASH", "RCC_AHB2RSTR1", "HASHRST"},
     {"OCTOSPI1", "RCC_AHB2RSTR2", "OCTOSPI1RST"},
     {"ADC4", "RCC_AHB3RSTR", "ADC4RST"},
     {"TIM2", "RCC_APB1RSTR1", "TIM2RST"},
     {"I2C4", "RCC_APB1RSTR2", "I2C4RST"},
     {"TIM1", "RCC_APB2RSTR", "TIM1RST"},
     {"LPUART1", "RCC_APB3RSTR", "LPUART1RST"},
     }
};

struct probe_state
{
  friend auto operator==(probe_state const&, probe_state const&) -> bool = default;
};

class guarded_probe final : public stm32::dispatch_model<guarded_probe, probe_state>,
                            public periph::bus_reset_listener
{
public:
  guarded_probe(periph::model_context& ctx, popcorn::peripheral_desc const& desc);

  int guarded{};

  void reset(periph::register_file&, reset_kind) override
  {}
  void on_event(std::uint32_t, std::uint64_t) override
  {}
  void on_bus_reset() override
  {}
  void on_held_write(std::uint32_t offset, periph::access_ctx ctx) override
  {
    static_cast<void>(guard(offset & ~3u, ctx, true));
  }
  auto guard(std::uint32_t, periph::access_ctx const&, bool write) -> stm32::bus_guard
  {
    guarded += write ? 1 : 0;
    return {};
  }
};

constexpr std::array<stm32::write_entry<guarded_probe>, 1> guarded_writes{{{"POL", nullptr}}};

guarded_probe::guarded_probe(periph::model_context& ctx, popcorn::peripheral_desc const& desc)
    : dispatch_model{ctx, desc, "probe", guarded_writes}
{}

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

auto offset_of(std::string_view reg) -> std::uint32_t
{
  auto const& rcc = *std::ranges::find(
      u575().peripherals, std::string_view{"RCC"}, &popcorn::peripheral_desc::name);
  auto const found = popcorn::find_register(rcc, reg);
  REQUIRE(found != nullptr);
  return found->offset;
}

auto bit_of(std::string_view reg, std::string_view field) -> std::uint32_t
{
  auto const& rcc = *std::ranges::find(
      u575().peripherals, std::string_view{"RCC"}, &popcorn::peripheral_desc::name);
  auto const found = popcorn::find_register(rcc, reg);
  auto const bits  = std::ranges::find(found->fields, field, &popcorn::field_desc::name);
  REQUIRE(bits != found->fields.end());
  return std::uint32_t{1} << bits->lsb;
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

void idle_until(stm32_fixture const& f, std::chrono::nanoseconds from_now)
{
  auto const now     = f.target->virtual_clock().time();
  auto const stopped = f.run_to_stop(
      {.max_instructions = icount{1'000'000'000},
       .until_time       = vtime{now.ps + static_cast<std::uint64_t>(from_now.count()) * 1000}});
  REQUIRE(stopped.reason == stop_reason::time);
}

auto idle_fixture(core::machine_options options = with_listener()) -> stm32_fixture
{
  stm32_fixture f{u575(), "rcc_ll", std::move(options)};
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  return f;
}

void set_range(stm32_fixture const& f, std::uint32_t vos)
{
  auto const& desc  = f.target->peripheral("PWR").description();
  auto const* found = popcorn::find_register(desc, std::string_view{"PWR_VOSR"});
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

auto booted_log(core::machine_options options = with_listener()) -> std::vector<std::uint32_t>
{
  stm32_fixture f{u575(), "rcc_ll", std::move(options)};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  return f.log();
}
}

TEST_CASE("LL clock setup reaches 160 MHz on PLL1, every ready flag after its delay, SWS at once")
{
  stm32_fixture f{u575(), "rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto const log = f.log();
  REQUIRE(log.size() == 10);
  CHECK(log[0] == 0);
  CHECK(log[1] > 0);
  CHECK(log[1] <= 400);
  CHECK(log[2] == 0);
  for(std::size_t step = 3; step < 7; ++step)
  {
    CAPTURE(step);
    CHECK(log[step] > 0);
    CHECK(log[step] <= 16'000);
  }
  CHECK(log[7] == 160 * mhz);
  CHECK(log[8] == 160 * mhz);
  CHECK(log[9] == 160 * mhz);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  CHECK(f.target->virtual_clock().instruction_hz() == 160 * mhz);
  auto const& clocks = probe(f);
  CHECK(clocks.hz("sysclk") == 160 * mhz);
  CHECK(clocks.hz("hclk") == 160 * mhz);
  CHECK(clocks.hz("pclk2") == 160 * mhz);
  CHECK(clocks.hz("usart1") == 160 * mhz);
  CHECK(clocks.hz("usart2") == 0);
  CHECK(clocks.hz("hse") == 16 * mhz);
  CHECK(clocks.hz("lse") == 32'768);
  CHECK(clocks.hz("pll2_p") == 48 * mhz);
  CHECK(clocks.hz("pll3_p") == 24 * mhz);
  CHECK(clocks.hz("tim1") == 0);
  CHECK(booted_log() == log);
}

TEST_CASE("a fixed core clock keeps the instruction rate while the domains follow the tree")
{
  auto options   = popcorn::testing::stm32_options();
  options.models = stm32::factories(fixed_board(), u575());
  stm32_fixture f{u575(), "rcc_ll", with_listener(std::move(options))};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  CHECK(f.target->virtual_clock().instruction_hz() == 4 * mhz);
  CHECK(probe(f).hz("sysclk") == 160 * mhz);
}

TEST_CASE("the RCC factory copies its options: a board changed afterwards does not reach it")
{
  stm32::board board{.rcc = {.fixed_core_clock = true}};
  auto         options       = popcorn::testing::stm32_options();
  options.models             = stm32::factories(board, u575());
  board.rcc.fixed_core_clock = false;
  stm32_fixture f{u575(), "rcc_ll", with_listener(std::move(options))};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  CHECK(f.target->virtual_clock().instruction_hz() == 4 * mhz);
  CHECK(probe(f).hz("sysclk") == 160 * mhz);
}

TEST_CASE("machines built from factories outlive the board they were made from")
{
  auto options = popcorn::testing::stm32_options();
  {
    stm32::board const board{.rcc = {.fixed_core_clock = true}};
    options.models = stm32::factories(board, u575());
  }
  stm32_fixture f{u575(), "rcc_ll", with_listener(std::move(options))};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  CHECK(f.target->virtual_clock().instruction_hz() == 4 * mhz);
  CHECK(probe(f).hz("sysclk") == 160 * mhz);
}

TEST_CASE("every machine reset kind leaves its own flag in RCC_CSR, a peripheral reset none")
{
  template for(constexpr auto kind :
               std::define_static_array(std::meta::enumerators_of(^^popcorn::reset_kind)))
  {
    auto f = idle_fixture();
    if constexpr([:kind:] == reset_kind::peripheral)
    {
      auto const before = peek(f, "RCC_CSR");
      CHECK_THROWS_AS(f.target->reset([:kind:]), popcorn::config_error);
      popcorn::testing::rcc_reset_pulse(f, "RCC_AHB2RSTR1", "RNGRST");
      CHECK(peek(f, "RCC_CSR") == before);
      continue;
    }
    f.target->reset([:kind:]);
    CAPTURE(std::meta::identifier_of(kind));
    auto const csr    = peek(f, "RCC_CSR");
    auto const pin    = bit_of("RCC_CSR", "PINRSTF");
    auto const bor    = bit_of("RCC_CSR", "BORRSTF");
    auto       expect = std::uint32_t{};
    switch([:kind:])
    {
      case reset_kind::power_on:
      case reset_kind::brown_out:
        expect = bor | pin;
        break;
      case reset_kind::pin:
        expect = pin | bor;
        break;
      case reset_kind::software:
        expect = bit_of("RCC_CSR", "SFTRSTF") | bor | pin;
        break;
      case reset_kind::watchdog:
        expect = bit_of("RCC_CSR", "IWDGRSTF") | bor | pin;
        break;
      case reset_kind::window_watchdog:
        expect = bit_of("RCC_CSR", "WWDGRSTF") | bor | pin;
        break;
      case reset_kind::low_power:
        expect = bit_of("RCC_CSR", "LPWRRSTF") | bor | pin;
        break;
      case reset_kind::option_load:
        expect = bit_of("RCC_CSR", "OBLRSTF") | bor | pin;
        break;
      case reset_kind::peripheral:
        break;
    }
    CHECK((csr & 0xfe00'0000u) == expect);
    write(f, "RCC_CSR", csr | bit_of("RCC_CSR", "RMVF"));
    CHECK((peek(f, "RCC_CSR") & 0xff80'0000u) == 0);
    f.target->reset(reset_kind::software);
    CHECK(
        (peek(f, "RCC_CSR") & 0xfe00'0000u)
        == (bit_of("RCC_CSR", "SFTRSTF") | bit_of("RCC_CSR", "PINRSTF")));
  }
}

TEST_CASE(
    "every machine reset kind sets exactly its own flags of RCC_CSR after RMVF, the watchdog, "
    "window watchdog, low-power and option-load rows inferred")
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
      {reset_kind::option_load,     {"OBLRSTF", "PINRSTF"} },
  });
  constexpr auto names = std::to_array<std::string_view>(
      {"BORRSTF", "PINRSTF", "SFTRSTF", "IWDGRSTF", "WWDGRSTF", "LPWRRSTF", "OBLRSTF"});
  for(auto const& [kind, flags] : rows)
  {
    CAPTURE(static_cast<int>(kind));
    auto f = idle_fixture();
    write(f, "RCC_CSR", peek(f, "RCC_CSR") | bit_of("RCC_CSR", "RMVF"));
    f.target->reset(kind);
    for(auto const name : names)
    {
      CAPTURE(name);
      CHECK(f.field("RCC", "RCC_CSR", name) == (name == flags[0] or name == flags[1] ? 1 : 0));
    }
  }
}

TEST_CASE(
    "RM0456 11.3.2, measured on an STM32U575: a software reset sets SFTRSTF and PINRSTF, a pin "
    "reset keeps both")
{
  auto       f   = idle_fixture();
  auto const sft = bit_of("RCC_CSR", "SFTRSTF");
  auto const pin = bit_of("RCC_CSR", "PINRSTF");
  auto const rmv = bit_of("RCC_CSR", "RMVF");
  write(f, "RCC_CSR", peek(f, "RCC_CSR") | rmv);
  f.target->reset(reset_kind::software);
  CHECK((peek(f, "RCC_CSR") & 0xfe00'0000u) == (sft | pin));
  CHECK(f.field("RCC", "RCC_CSR", "BORRSTF") == 0);
  f.target->reset(reset_kind::pin);
  CHECK((peek(f, "RCC_CSR") & 0xfe00'0000u) == (sft | pin));
  write(f, "RCC_CSR", peek(f, "RCC_CSR") | rmv);
  CHECK((peek(f, "RCC_CSR") & 0xff80'0000u) == 0);
}

TEST_CASE("the RCC_CSR reset value holds the flags of the power_on row, BORRSTF and PINRSTF")
{
  auto f = idle_fixture();
  CHECK(f.field("RCC", "RCC_CSR", "BORRSTF") == 1);
  CHECK(f.field("RCC", "RCC_CSR", "PINRSTF") == 1);
}

TEST_CASE("HSE off then on inside the delay readies once, the stale event is ignored")
{
  auto f = idle_fixture();
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "HSEON"));
  idle_until(f, std::chrono::microseconds{60});
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "HSEON"));
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "HSEON"));
  idle_until(f, std::chrono::microseconds{50});
  CHECK(f.field("RCC", "RCC_CR", "HSERDY") == 0);
  idle_until(f, std::chrono::microseconds{60});
  CHECK(f.field("RCC", "RCC_CR", "HSERDY") == 1);
  CHECK(probe(f).hz("hse") == 16 * mhz);
}

TEST_CASE("the backup domain keeps LSE ready across every reset but power-on")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  idle_until(f, std::chrono::microseconds{110});
  REQUIRE(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  auto& clocks  = probe(f);
  auto  changes = clocks.changes;
  f.target->reset(reset_kind::software);
  CHECK(clocks.changes == changes);
  CHECK(f.field("RCC", "RCC_BDCR", "LSEON") == 1);
  CHECK(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  CHECK(clocks.hz("lse") == 32'768);
  f.target->reset(reset_kind::power_on);
  CHECK(peek(f, "RCC_BDCR") == 0);
  CHECK(clocks.hz("lse") == 0);
}

TEST_CASE("an LSE still starting at a system reset starts again and is ready after the delay")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  idle_until(f, std::chrono::microseconds{20});
  REQUIRE(f.field("RCC", "RCC_BDCR", "LSERDY") == 0);
  f.target->reset(reset_kind::software);
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  CHECK(f.field("RCC", "RCC_BDCR", "LSEON") == 1);
  CHECK(f.field("RCC", "RCC_BDCR", "LSERDY") == 0);
  idle_until(f, std::chrono::microseconds{110});
  CHECK(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  CHECK(probe(f).hz("lse") == 32'768);
}

TEST_CASE("a clock listener hears each published change once and never from reset")
{
  auto  f       = idle_fixture();
  auto& clocks  = probe(f);
  auto  changes = clocks.changes;
  auto  cfgr2   = peek(f, "RCC_CFGR2");
  write(f, "RCC_CFGR2", cfgr2 | (8u << 0));
  CHECK(clocks.changes == changes + 1);
  CHECK(clocks.hz("hclk") == 2 * mhz);
  write(f, "RCC_CFGR2", cfgr2 | (8u << 0));
  CHECK(clocks.changes == changes + 1);
  f.target->reset(reset_kind::pin);
  CHECK(clocks.changes == changes + 1);
  CHECK(clocks.hz("hclk") == 4 * mhz);
}

TEST_CASE("a snapshot taken while PLL1 locks restores to the same run, in place and serialized")
{
  stm32_fixture f{u575(), "rcc_ll", with_listener()};
  while(f.field("RCC", "RCC_CR", "PLL1ON") == 0)
  {
    REQUIRE_FALSE(f.run({.max_instructions = icount{8}}).stopped.has_value());
  }
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  auto const saved = f.target->snapshot();
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto const expected = f.log();
  f.target->restore(saved);
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  CHECK(f.log() == expected);

  auto const    bytes = core::encode_snapshot(saved.data());
  stm32_fixture other{u575(), "rcc_ll", with_listener()};
  other.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  REQUIRE(other.run_to_stop().reason == stop_reason::user);
  CHECK(other.log() == expected);
}

TEST_CASE("the RCC model state at the 160 MHz point saves the bytes captured before the template")
{
  constexpr auto expected = std::to_array<unsigned char>(
      {0x63, 0x01, 0x00, 0x00, 0x04, 0x67, 0x65, 0x6e, 0x65, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x6e,
       0x00, 0x8b, 0x00, 0x00, 0x00, 0x12, 0x30, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x31, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x00,
       0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x33, 0x00, 0x01, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x12, 0x34, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x12, 0x35, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x36, 0x00, 0x01,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x37, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x12, 0x38, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12,
       0x39, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x30, 0x00, 0x02,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x31, 0x00, 0x01, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x70, 0x65, 0x6e, 0x64, 0x69, 0x6e, 0x67, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x6c, 0x73, 0x69, 0x5f, 0x66, 0x6f, 0x72,
       0x63, 0x65, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x66, 0x72, 0x61, 0x63, 0x74, 0x69,
       0x6f, 0x6e, 0x00, 0x26, 0x00, 0x00, 0x00, 0x12, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x12, 0x31, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12,
       0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x68, 0x73, 0x69,
       0x5f, 0x64, 0x69, 0x76, 0x69, 0x64, 0x65, 0x72, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x10, 0x64, 0x69, 0x76, 0x69, 0x64, 0x65, 0x72, 0x5f, 0x63, 0x6c, 0x65, 0x61,
       0x72, 0x69, 0x6e, 0x67, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x64, 0x69, 0x76, 0x69, 0x64,
       0x65, 0x72, 0x5f, 0x73, 0x65, 0x74, 0x5f, 0x70, 0x73, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x12, 0x62, 0x6f, 0x6f, 0x73, 0x74, 0x65, 0x72, 0x5f, 0x68, 0x7a, 0x00,
       0x00, 0x09, 0x3d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x6e, 0x6f, 0x74, 0x65, 0x73, 0x00,
       0x05, 0x00, 0x00, 0x00, 0x00, 0x12, 0x6e, 0x65, 0x78, 0x74, 0x5f, 0x6e, 0x6f, 0x74, 0x65,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  stm32_fixture f{u575(), "rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  REQUIRE(probe(f).hz("sysclk") == 160 * mhz);
  std::vector<std::byte> bytes;
  f.target->model("RCC")->save(bytes);
  CHECK(std::ranges::equal(bytes, expected, {}, [](std::byte b) {
    return std::to_integer<unsigned char>(b);
  }));
}

TEST_CASE(
    "RM0456 10.5.4: the booster input is the PLL1 input divided by PLL1MBOOST, told on change")
{
  auto       f      = idle_fixture();
  auto&      rcc    = *f.model_of<stm32::booster_clock_source>("RCC");
  auto&      notice = probe(f);
  auto const select = [&](std::uint32_t source, std::uint32_t mboost) {
    write(
        f, "RCC_PLL1CFGR",
        source * bit_of("RCC_PLL1CFGR", "PLL1SRC") | mboost * bit_of("RCC_PLL1CFGR", "PLL1MBOOST"));
  };
  CHECK(rcc.booster_input_hz() == 0);
  CHECK(notice.booster_changes == 0);
  select(1, 0);
  CHECK(rcc.booster_input_hz() == 4 * mhz);
  CHECK(notice.booster_changes == 1);
  select(1, 1);
  CHECK(rcc.booster_input_hz() == 2 * mhz);
  CHECK(notice.booster_changes == 2);
  for(std::uint32_t code = 8; code < 16; ++code)
  {
    select(2, code);
    CHECK(rcc.booster_input_hz() == 0);
  }
  select(1, 15);
  CHECK(rcc.booster_input_hz() == 250'000);
  write(f, "RCC_PLL1DIVR", 0);
  CHECK(rcc.booster_input_hz() == 250'000);
  select(1, 15);
  select(0, 0);
  CHECK(rcc.booster_input_hz() == 0);
}

TEST_CASE(
    "RM0456 10.5.4: a selected oscillator that is not ready gives 0 until it is, no notice from "
    "reset")
{
  auto  f      = idle_fixture();
  auto& rcc    = *f.model_of<stm32::booster_clock_source>("RCC");
  auto& notice = probe(f);
  write(f, "RCC_PLL1CFGR", 3 * bit_of("RCC_PLL1CFGR", "PLL1SRC"));
  CHECK(rcc.booster_input_hz() == 0);
  CHECK(notice.booster_changes == 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "HSEON"));
  idle_until(f, std::chrono::milliseconds{5});
  CHECK(rcc.booster_input_hz() == 16 * mhz);
  CHECK(notice.booster_changes == 1);
}

TEST_CASE("timer domains run at twice their APB clock when the APB prescaler divides")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  write(f, "RCC_APB1ENR1", bit_of("RCC_APB1ENR1", "TIM2EN"));
  CHECK(clocks.hz("tim2") == 4 * mhz);
  CHECK(clocks.hz("tim1") == 0);
  write(f, "RCC_CFGR2", peek(f, "RCC_CFGR2") | (4u << 4));
  CHECK(clocks.hz("pclk1") == 2 * mhz);
  CHECK(clocks.hz("tim2") == 4 * mhz);
  write(f, "RCC_CFGR2", (peek(f, "RCC_CFGR2") & ~(7u << 4)) | (5u << 4));
  CHECK(clocks.hz("pclk1") == 1 * mhz);
  CHECK(clocks.hz("tim2") == 2 * mhz);
}

TEST_CASE("the wwdg domain is PCLK1 while WWDGEN is set and 0 otherwise")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  CHECK(clocks.hz("wwdg") == 0);
  write(f, "RCC_APB1ENR1", bit_of("RCC_APB1ENR1", "WWDGEN"));
  CHECK(clocks.hz("wwdg") == 4 * mhz);
  write(f, "RCC_CFGR2", peek(f, "RCC_CFGR2") | (4u << 4));
  CHECK(clocks.hz("wwdg") == 2 * mhz);
  write(f, "RCC_APB1ENR1", 0);
  CHECK(clocks.hz("wwdg") == 0);
}

TEST_CASE("PLL1 P, Q and R each divide the VCO by their own divider and follow their own enable")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  REQUIRE(clocks.hz("sysclk") == 4 * mhz);
  write(
      f, "RCC_PLL1CFGR",
      bit_of("RCC_PLL1CFGR", "PLL1SRC")
          | bit_of("RCC_PLL1CFGR", "PLL1PEN")
          | bit_of("RCC_PLL1CFGR", "PLL1QEN")
          | bit_of("RCC_PLL1CFGR", "PLL1REN"));
  write(
      f, "RCC_PLL1DIVR",
      7u * bit_of("RCC_PLL1DIVR", "PLL1N")
          | 1u * bit_of("RCC_PLL1DIVR", "PLL1P")
          | 3u * bit_of("RCC_PLL1DIVR", "PLL1Q")
          | 7u * bit_of("RCC_PLL1DIVR", "PLL1R"));
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_p") == 16 * mhz);
  CHECK(clocks.hz("pll1_q") == 8 * mhz);
  CHECK(clocks.hz("pll1_r") == 4 * mhz);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~bit_of("RCC_PLL1CFGR", "PLL1PEN"));
  CHECK(clocks.hz("pll1_p") == 0);
  CHECK(clocks.hz("pll1_q") == 8 * mhz);
  CHECK(clocks.hz("pll1_r") == 4 * mhz);
}

TEST_CASE("RM0456 11.4.6: PLL1ON loads PLL1FRACN under PLL1FRACEN, a running PLL1 on its 0 to 1")
{
  auto        f      = idle_fixture();
  auto const& clocks = probe(f);
  auto const  fracn  = [&](std::uint32_t value) {
    write(f, "RCC_PLL1FRACR", value * bit_of("RCC_PLL1FRACR", "PLL1FRACN"));
  };
  auto const fracen = [&](std::uint32_t value) {
    write(
        f, "RCC_PLL1CFGR",
        (peek(f, "RCC_PLL1CFGR") & ~bit_of("RCC_PLL1CFGR", "PLL1FRACEN"))
            | value * bit_of("RCC_PLL1CFGR", "PLL1FRACEN"));
  };
  write(f, "RCC_PLL1CFGR", bit_of("RCC_PLL1CFGR", "PLL1SRC") | bit_of("RCC_PLL1CFGR", "PLL1REN"));
  write(f, "RCC_PLL1DIVR", 7u * bit_of("RCC_PLL1DIVR", "PLL1N"));
  fracn(4096);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_r") == 32 * mhz);
  fracen(1);
  CHECK(clocks.hz("pll1_r") == 34 * mhz);
  fracn(0);
  CHECK(clocks.hz("pll1_r") == 34 * mhz);
  fracen(0);
  CHECK(clocks.hz("pll1_r") == 34 * mhz);
  fracn(2048);
  fracen(1);
  CHECK(clocks.hz("pll1_r") == 33 * mhz);
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "PLL1ON"));
  fracn(4096);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_r") == 34 * mhz);
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "PLL1ON"));
  fracen(0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(clocks.hz("pll1_r") == 32 * mhz);
}

TEST_CASE("USART1SEL picks the USART1 kernel clock between pclk2 and sysclk")
{
  auto  f      = idle_fixture();
  auto& clocks = probe(f);
  write(f, "RCC_APB2ENR", bit_of("RCC_APB2ENR", "USART1EN"));
  write(f, "RCC_CFGR2", peek(f, "RCC_CFGR2") | 4u * bit_of("RCC_CFGR2", "PPRE2"));
  REQUIRE(clocks.hz("sysclk") == 4 * mhz);
  REQUIRE(clocks.hz("pclk2") == 2 * mhz);
  CHECK(clocks.hz("usart1") == 2 * mhz);
  write(f, "RCC_CCIPR1", 1u * bit_of("RCC_CCIPR1", "USART1SEL"));
  CHECK(clocks.hz("usart1") == 4 * mhz);
}

TEST_CASE("a U575 RCC description without PPRE2 or PPRE3 is a config_error")
{
  for(auto const name : {"PPRE2", "PPRE3"})
  {
    CAPTURE(name);
    auto desc = u575();
    auto rcc  = std::ranges::find(
        desc.peripherals, std::string_view{"RCC"}, &popcorn::peripheral_desc::name);
    REQUIRE(rcc != desc.peripherals.end());
    auto removed = std::size_t{};
    for(auto& reg : rcc->registers)
    {
      removed += std::erase_if(
          reg.fields, [&](popcorn::field_desc const& bits) { return bits.name == name; });
    }
    REQUIRE(removed > 0);
    CHECK_THROWS_AS(
        stm32_fixture(std::move(desc), "rcc_ll", with_listener()), popcorn::config_error);
  }
}

TEST_CASE("the oscillator driving the system clock cannot be switched off, with no log record")
{
  auto                          f = idle_fixture();
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "MSISON"));
  CHECK(f.field("RCC", "RCC_CR", "MSISON") == 1);
  CHECK(f.field("RCC", "RCC_CR", "MSISRDY") == 1);
  CHECK(logged.empty());
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "MSIKON"));
  CHECK(f.field("RCC", "RCC_CR", "MSIKON") == 0);
  CHECK(f.field("RCC", "RCC_CR", "MSIKRDY") == 0);
  CHECK(probe(f).hz("msik") == 0);
}

TEST_CASE("RM0456 11.8.1: HSEON clears while HSE feeds a PLL1 that SYSCLK does not use")
{
  auto        f      = idle_fixture();
  auto const& clocks = probe(f);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "HSEON"));
  idle_until(f, std::chrono::microseconds{150});
  write(
      f, "RCC_PLL1CFGR",
      3u * bit_of("RCC_PLL1CFGR", "PLL1SRC")
          | bit_of("RCC_PLL1CFGR", "PLL1QEN")
          | 1u * bit_of("RCC_PLL1CFGR", "PLL1M"));
  write(f, "RCC_PLL1DIVR", 7u * bit_of("RCC_PLL1DIVR", "PLL1N") | bit_of("RCC_PLL1DIVR", "PLL1Q"));
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  REQUIRE(clocks.hz("pll1_q") > 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "HSEON"));
  CHECK(f.field("RCC", "RCC_CR", "HSEON") == 0);
  CHECK(f.field("RCC", "RCC_CR", "HSERDY") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  CHECK(clocks.hz("pll1_q") == 0);
}

TEST_CASE("PLL1 driving the system clock keeps its configuration, with no log record")
{
  stm32_fixture f{u575(), "rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~(bit_of("RCC_PLL1CFGR", "PLL1SRC") * 3u));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1SRC") == 1);
  write(f, "RCC_PLL1DIVR", 0);
  CHECK(f.field("RCC", "RCC_PLL1DIVR", "PLL1N") == 79);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~bit_of("RCC_PLL1CFGR", "PLL1REN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
  CHECK(probe(f).hz("sysclk") == 160 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == 160 * mhz);
  write(f, "RCC_CR", bit_of("RCC_CR", "MSISON"));
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 1);
  CHECK(logged.empty());
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  idle_until(f, std::chrono::microseconds{10});
}

TEST_CASE("a switch to a PLL1 output that is off keeps the core clock and warns once")
{
  auto                          f = idle_fixture();
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  set_range(f, 3);
  write(f, "RCC_PLL1CFGR", bit_of("RCC_PLL1CFGR", "PLL1SRC"));
  write(f, "RCC_PLL1DIVR", 31u * bit_of("RCC_PLL1DIVR", "PLL1N"));
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  REQUIRE(logged.empty());
  write(f, "RCC_CFGR1", 3u * bit_of("RCC_CFGR1", "SW"));
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  CHECK(probe(f).hz("sysclk") == 0);
  CHECK(f.target->virtual_clock().core_hz() == 4 * mhz);
  REQUIRE(logged.size() == 1);
  CHECK(logged.front().kind == core::log_kind::model_warning);
  CHECK(logged.front().peripheral == "RCC");
  CHECK(logged.front().reg == "RCC_CFGR1");
  CHECK(logged.front().message.contains("0 Hz"));
  write(f, "RCC_CFGR1", 0);
  write(f, "RCC_CFGR1", 3u * bit_of("RCC_CFGR1", "SW"));
  CHECK(logged.size() == 1);
}

TEST_CASE("RM0456 11.4.9: a switch to a source that is not ready happens at its ready event")
{
  auto f = idle_fixture();
  write(f, "RCC_CFGR1", bit_of("RCC_CFGR1", "SW"));
  idle_until(f, std::chrono::microseconds{150});
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "HSION"));
  idle_until(f, std::chrono::microseconds{99});
  CHECK(f.field("RCC", "RCC_CR", "HSIRDY") == 0);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 0);
  CHECK(probe(f).hz("sysclk") == 4 * mhz);
  idle_until(f, std::chrono::microseconds{2});
  CHECK(f.field("RCC", "RCC_CR", "HSIRDY") == 1);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 1);
  CHECK(probe(f).hz("sysclk") == 16 * mhz);
}

TEST_CASE("RM0456 11.4.9: SWS follows SW in the write that selects a ready source")
{
  auto f = idle_fixture();
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "HSION"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "HSIRDY") == 1);
  write(f, "RCC_CFGR1", bit_of("RCC_CFGR1", "SW"));
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 1);
  CHECK(probe(f).hz("sysclk") == 16 * mhz);
  CHECK(f.target->virtual_clock().core_hz() == 16 * mhz);
  write(f, "RCC_CFGR1", 0);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 0);
  CHECK(f.target->virtual_clock().core_hz() == 4 * mhz);
}

TEST_CASE("RM0456 11.4.9: the CMSIS SystemInit run after the LL setup leaves MSIS as SYSCLK")
{
  stm32_fixture f{u575(), "rcc_ll", with_listener()};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
  std::vector<std::string> warnings;
  auto const               sink = f.target->add_log_sink([&](core::log_record const& record) {
    if(record.kind == core::log_kind::model_warning)
    {
      warnings.push_back(record.message);
    }
  });
  f.set("pc", popcorn::testing::sym("rcc_ll", "SystemInit"));
  f.set("lr", popcorn::testing::sym("rcc_ll", "idle") | 1u);
  idle_until(f, std::chrono::microseconds{10});
  auto const pc   = f.target->regs().read(*f.target->regs().find("pc"));
  auto const idle = popcorn::testing::sym("rcc_ll", "idle");
  CHECK(pc >= idle);
  CHECK(pc < idle + 16);
  CHECK(f.field("RCC", "RCC_CFGR1", "SW") == 0);
  CHECK(f.field("RCC", "RCC_CFGR1", "SWS") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  CHECK(f.field("RCC", "RCC_CR", "HSEON") == 0);
  CHECK(probe(f).hz("sysclk") == 4 * mhz);
  CHECK(probe(f).hz("hclk") == 4 * mhz);
  CHECK(probe(f).hz("pll1_r") == 0);
  CHECK(f.target->virtual_clock().core_hz() == 4 * mhz);
  CHECK(warnings.empty());
}

TEST_CASE("RTCSEL locks once set and BDRST clears the backup domain until released")
{
  auto       f   = idle_fixture();
  auto const lse = bit_of("RCC_BDCR", "RTCSEL");
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | lse);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | 2u * lse);
  CHECK(f.field("RCC", "RCC_BDCR", "RTCSEL") == 1);
  write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | bit_of("RCC_BDCR", "BDRST"));
  CHECK(peek(f, "RCC_BDCR") == bit_of("RCC_BDCR", "BDRST"));
  write(f, "RCC_BDCR", 0);
  write(f, "RCC_BDCR", 2u * lse);
  CHECK(f.field("RCC", "RCC_BDCR", "RTCSEL") == 2);
}

TEST_CASE("RM0456 11.8.49: BDRST resets RCC_BDCR but LSCOSEL and LSCOEN, a power-on reset all")
{
  auto       f    = idle_fixture();
  auto const lsco = bit_of("RCC_BDCR", "LSCOSEL") | bit_of("RCC_BDCR", "LSCOEN");
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | lsco);
  f.target->reset(reset_kind::software);
  CHECK((peek(f, "RCC_BDCR") & lsco) == lsco);
  CHECK((peek(f, "RCC_BDCR") & bit_of("RCC_BDCR", "LSEON")) != 0);
  write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | bit_of("RCC_BDCR", "BDRST"));
  CHECK(peek(f, "RCC_BDCR") == (bit_of("RCC_BDCR", "BDRST") | lsco));
  write(f, "RCC_BDCR", lsco);
  CHECK(peek(f, "RCC_BDCR") == lsco);
  f.target->reset(reset_kind::power_on);
  CHECK((peek(f, "RCC_BDCR") & lsco) == 0);
}

using std::chrono::microseconds;

void enable_lpuart_on_lse(stm32_fixture const& f)
{
  write(f, "RCC_APB3ENR", bit_of("RCC_APB3ENR", "LPUART1EN"));
  write(f, "RCC_CCIPR3", 3u * bit_of("RCC_CCIPR3", "LPUART1SEL"));
}

auto lsesys_ready(stm32_fixture const& f) -> std::uint32_t
{
  return f.field("RCC", "RCC_BDCR", "LSESYSRDY");
}

auto event_due_at(stm32_fixture const& f, std::uint64_t due_ps) -> bool
{
  auto const snap = f.target->snapshot();
  return std::ranges::any_of(
      snap.data().events.pending, [due_ps](core::event const& e) { return e.due_ps == due_ps; });
}

constexpr std::uint64_t two_lse_periods_ps = 61'035'156;

TEST_CASE("RM0456 11.8.49: LSESYSRDY sets two LSE periods after LSESYSEN once LSERDY is set")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  idle_until(f, microseconds{110});
  REQUIRE(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  enable_lpuart_on_lse(f);
  CHECK(probe(f).hz("lpuart1") == 0);
  auto const written = f.target->virtual_clock().time().ps;
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  CHECK(lsesys_ready(f) == 0);
  CHECK(event_due_at(f, written + two_lse_periods_ps));
  idle_until(f, microseconds{60});
  CHECK(lsesys_ready(f) == 0);
  CHECK(probe(f).hz("lpuart1") == 0);
  idle_until(f, microseconds{2});
  CHECK(lsesys_ready(f) == 1);
  CHECK(probe(f).hz("lpuart1") == 32'768);
}

TEST_CASE("RM0456 11.8.1: MSIPLLEN stays 0 while LSERDY is 0 and clears when the LSE stops")
{
  auto       f   = idle_fixture();
  auto const pll = bit_of("RCC_CR", "MSIPLLEN");
  write(f, "RCC_CR", peek(f, "RCC_CR") | pll);
  CHECK(f.field("RCC", "RCC_CR", "MSIPLLEN") == 0);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  write(f, "RCC_CR", peek(f, "RCC_CR") | pll);
  CHECK(f.field("RCC", "RCC_CR", "MSIPLLEN") == 0);
  idle_until(f, microseconds{110});
  REQUIRE(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  write(f, "RCC_CR", peek(f, "RCC_CR") | pll);
  CHECK(f.field("RCC", "RCC_CR", "MSIPLLEN") == 1);
  write(f, "RCC_BDCR", 0);
  CHECK(f.field("RCC", "RCC_CR", "MSIPLLEN") == 0);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  idle_until(f, microseconds{110});
  write(f, "RCC_CR", peek(f, "RCC_CR") | pll);
  REQUIRE(f.field("RCC", "RCC_CR", "MSIPLLEN") == 1);
  write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | bit_of("RCC_BDCR", "BDRST"));
  CHECK(f.field("RCC", "RCC_CR", "MSIPLLEN") == 0);
}

TEST_CASE("RM0456 11.4.7: the RTC runs on the LSE without LSESYSEN, LPUART1 does not")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "RTCSEL"));
  write(
      f, "RCC_BDCR",
      bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "RTCSEL") | bit_of("RCC_BDCR", "RTCEN"));
  enable_lpuart_on_lse(f);
  idle_until(f, microseconds{300});
  REQUIRE(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  CHECK(probe(f).hz("lse") == 32'768);
  CHECK(probe(f).hz("rtc") == 32'768);
  CHECK(probe(f).hz("lpuart1") == 0);
  CHECK(lsesys_ready(f) == 0);
}

TEST_CASE("RM0456 11.4.7: every kernel clock mux that lists the LSE sees it only with LSESYSRDY")
{
  struct consumer
  {
    std::string_view instance;
    std::string_view enable_reg;
    std::string_view enable;
    std::string_view select_reg;
    std::string_view select;
    std::string_view domain;
  };
  constexpr std::array<consumer, 5> consumers{
      {
       {"USART1", "RCC_APB2ENR", "USART1EN", "RCC_CCIPR1", "USART1SEL", "usart1"},
       {"USART2", "RCC_APB1ENR1", "USART2EN", "RCC_CCIPR1", "USART2SEL", "usart2"},
       {"LPTIM2", "RCC_APB1ENR2", "LPTIM2EN", "RCC_CCIPR1", "LPTIM2SEL", "lptim2"},
       {"LPTIM1", "RCC_APB3ENR", "LPTIM1EN", "RCC_CCIPR3", "LPTIM1SEL", "lptim1"},
       {"LPUART1", "RCC_APB3ENR", "LPUART1EN", "RCC_CCIPR3", "LPUART1SEL", "lpuart1"},
       }
  };
  for(auto const& user : consumers)
  {
    CAPTURE(user.instance);
    auto f = idle_fixture();
    write(f, user.enable_reg, peek(f, user.enable_reg) | bit_of(user.enable_reg, user.enable));
    write(f, user.select_reg, peek(f, user.select_reg) | 3u * bit_of(user.select_reg, user.select));
    write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
    idle_until(f, microseconds{300});
    REQUIRE(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
    CHECK(probe(f).hz(user.domain) == 0);
    write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
    idle_until(f, microseconds{70});
    CHECK(probe(f).hz(user.domain) == 32'768);
  }
}

TEST_CASE("RM0456 11.8.49: LSESYSRDY is hardware set, a CPU write to it changes nothing")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSESYSRDY"));
  CHECK(lsesys_ready(f) == 0);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{200});
  REQUIRE(lsesys_ready(f) == 1);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  CHECK(lsesys_ready(f) == 1);
}

TEST_CASE("RM0456 11.8.49: LSESYSEN before LSERDY sets LSESYSRDY two periods after LSERDY")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{101});
  CHECK(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{59});
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{3});
  CHECK(lsesys_ready(f) == 1);
}

TEST_CASE("RM0456 11.8.49: clearing LSESYSEN clears LSESYSRDY and the LSE kernel clocks at once")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  enable_lpuart_on_lse(f);
  idle_until(f, microseconds{300});
  REQUIRE(lsesys_ready(f) == 1);
  REQUIRE(probe(f).hz("lpuart1") == 32'768);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  CHECK(lsesys_ready(f) == 0);
  CHECK(probe(f).hz("lpuart1") == 0);
  CHECK(probe(f).hz("lse") == 32'768);
}

TEST_CASE("RM0456 11.8.49: clearing LSEON clears LSERDY and LSESYSRDY, LSESYSEN stays")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{300});
  REQUIRE(lsesys_ready(f) == 1);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSESYSEN"));
  CHECK(f.field("RCC", "RCC_BDCR", "LSERDY") == 0);
  CHECK(lsesys_ready(f) == 0);
  CHECK(f.field("RCC", "RCC_BDCR", "LSESYSEN") == 1);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{101});
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{70});
  CHECK(lsesys_ready(f) == 1);
}

TEST_CASE("an LSESYSEN cleared and set again during the delay restarts the two periods")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  idle_until(f, microseconds{110});
  REQUIRE(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{30});
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{32});
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{30});
  CHECK(lsesys_ready(f) == 1);
}

TEST_CASE("RM0456 11.8.49: BDRST keeps LSESYSEN, LSESYSRDY follows the LSE it stops")
{
  auto       f   = idle_fixture();
  auto const sys = bit_of("RCC_BDCR", "LSESYSEN");
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | sys);
  idle_until(f, microseconds{300});
  REQUIRE(lsesys_ready(f) == 1);
  write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | bit_of("RCC_BDCR", "BDRST"));
  CHECK(peek(f, "RCC_BDCR") == (bit_of("RCC_BDCR", "BDRST") | sys));
  idle_until(f, microseconds{300});
  CHECK(peek(f, "RCC_BDCR") == (bit_of("RCC_BDCR", "BDRST") | sys));
  f.target->reset(reset_kind::power_on);
  CHECK(peek(f, "RCC_BDCR") == 0);
}

TEST_CASE(
    "RM0456 11.8.49: after BDRST is released LSEON brings LSESYSRDY back with the kept LSESYSEN")
{
  auto const sys = bit_of("RCC_BDCR", "LSESYSEN");
  auto const on  = bit_of("RCC_BDCR", "LSEON");
  for(bool const kept : {true, false})
  {
    CAPTURE(kept);
    auto f = idle_fixture();
    write(f, "RCC_BDCR", on | (kept ? sys : 0));
    idle_until(f, microseconds{300});
    write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | bit_of("RCC_BDCR", "BDRST"));
    write(f, "RCC_BDCR", peek(f, "RCC_BDCR") & ~bit_of("RCC_BDCR", "BDRST"));
    CHECK(f.field("RCC", "RCC_BDCR", "LSERDY") == 0);
    CHECK(f.field("RCC", "RCC_BDCR", "LSESYSEN") == (kept ? 1u : 0u));
    write(f, "RCC_BDCR", peek(f, "RCC_BDCR") | on);
    idle_until(f, microseconds{101});
    CHECK(f.field("RCC", "RCC_BDCR", "LSERDY") == 1);
    CHECK(lsesys_ready(f) == 0);
    idle_until(f, microseconds{59});
    CHECK(lsesys_ready(f) == 0);
    idle_until(f, microseconds{3});
    CHECK(lsesys_ready(f) == (kept ? 1u : 0u));
  }
}

TEST_CASE("a system reset keeps LSESYSEN and LSESYSRDY, one in the delay starts again")
{
  auto       f    = idle_fixture();
  auto const both = bit_of("RCC_BDCR", "LSESYSEN") | bit_of("RCC_BDCR", "LSEON");
  write(f, "RCC_BDCR", both);
  idle_until(f, microseconds{300});
  REQUIRE(lsesys_ready(f) == 1);
  f.target->reset(reset_kind::software);
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  CHECK(lsesys_ready(f) == 1);
  write(f, "RCC_BDCR", 0);
  write(f, "RCC_BDCR", both);
  idle_until(f, microseconds{200});
  REQUIRE(lsesys_ready(f) == 1);
  write(f, "RCC_BDCR", both & ~bit_of("RCC_BDCR", "LSESYSEN"));
  write(f, "RCC_BDCR", both);
  f.target->reset(reset_kind::software);
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{60});
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{2});
  CHECK(lsesys_ready(f) == 1);
}

TEST_CASE("a snapshot taken in the LSESYS delay restores to the same ready instant")
{
  auto f = idle_fixture();
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  idle_until(f, microseconds{110});
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{30});
  auto const saved = f.target->snapshot();
  idle_until(f, microseconds{100});
  REQUIRE(lsesys_ready(f) == 1);
  f.target->restore(saved);
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{30});
  CHECK(lsesys_ready(f) == 0);
  idle_until(f, microseconds{2});
  CHECK(lsesys_ready(f) == 1);
}

auto lsi_board(std::optional<std::uint64_t> hz) -> core::machine_options
{
  auto               options = popcorn::testing::stm32_options();
  stm32::board const board{.rcc = {.lsi_hz = hz}};
  options.models = stm32::factories(board, u575());
  return with_listener(std::move(options));
}

TEST_CASE("RccOptions lsi_hz sets the U5 LSI rate before LSIPREDIV, DS13086 Table 86 bounds it")
{
  auto set_lsi = [](std::optional<std::uint64_t> hz) {
    auto f = idle_fixture(lsi_board(hz));
    write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSION"));
    idle_until(f, microseconds{300});
    REQUIRE(f.field("RCC", "RCC_BDCR", "LSIRDY") == 1);
    return f;
  };
  CHECK(probe(set_lsi(std::nullopt)).hz("lsi") == 32'000);
  auto f = set_lsi(31'550);
  CHECK(probe(f).hz("lsi") == 31'550);
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSION") | bit_of("RCC_BDCR", "LSIPREDIV"));
  CHECK(probe(f).hz("lsi") == 31'550 / 128);
  for(auto const accepted : {30'400u, 33'600u})
  {
    CHECK_NOTHROW(stm32_fixture(u575(), "rcc_ll", lsi_board(accepted)));
  }
  CHECK_THROWS_WITH_AS(
      stm32_fixture(u575(), "rcc_ll", lsi_board(33601u)),
      doctest::Contains("from 30400 to 33600 Hz, not 33601 Hz"), popcorn::config_error);
  for(auto const refused : {30'399u, 33'601u, 0u})
  {
    CHECK_THROWS_AS(stm32_fixture(u575(), "rcc_ll", lsi_board(refused)), popcorn::config_error);
  }
}

auto lsco(stm32_fixture const& f) -> stm32::clock_output_port&
{
  auto* const port = dynamic_cast<stm32::clock_output_port*>(f.target->model("RCC"));
  REQUIRE(port != nullptr);
  return *port;
}

TEST_CASE("RM0456 11.4.22 LSCO: LSCOEN drives LSI or LSE onto PA2, the LSE only with LSESYSRDY")
{
  auto       f   = idle_fixture(lsi_board(31'550));
  auto const en  = bit_of("RCC_BDCR", "LSCOEN");
  auto const sel = bit_of("RCC_BDCR", "LSCOSEL");
  auto const on  = bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSION");
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 0);
  write(f, "RCC_BDCR", en);
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 0);
  write(f, "RCC_BDCR", en | on);
  idle_until(f, microseconds{300});
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 31'550);
  CHECK(lsco(f).clock_hz("GPIOA", 3) == 0);
  CHECK(lsco(f).clock_hz("GPIOB", 2) == 0);
  write(f, "RCC_BDCR", en | on | sel);
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 0);
  write(f, "RCC_BDCR", en | on | sel | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{70});
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 32'768);
  write(f, "RCC_BDCR", on | sel | bit_of("RCC_BDCR", "LSESYSEN"));
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 0);
  write(f, "RCC_BDCR", en | sel | bit_of("RCC_BDCR", "LSESYSEN"));
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 0);
}

TEST_CASE("a clock output watcher is called once per rate change at the change time, then removed")
{
  auto f = idle_fixture();
  struct call
  {
    std::uint64_t hz;
    std::uint64_t at;
  };
  std::vector<call> calls;
  auto              sub = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime at) { calls.push_back({hz, at.ps}); });
  auto other = lsco(f).watch_clock(
      "GPIOA", 3, [&](std::uint64_t, popcorn::vtime) { calls.push_back({1, 1}); });
  auto const en = bit_of("RCC_BDCR", "LSCOEN");
  auto const on = bit_of("RCC_BDCR", "LSION");
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{300});
  CHECK(calls.empty());
  auto const first = f.target->virtual_clock().time().ps;
  write(f, "RCC_BDCR", on | en);
  CHECK(calls.empty());
  write(f, "RCC_BDCR", on | en);
  idle_until(f, microseconds{10});
  REQUIRE(calls.size() == 1);
  CHECK(calls[0].hz == 32'000);
  CHECK(calls[0].at == first);
  auto const second = f.target->virtual_clock().time().ps;
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{10});
  REQUIRE(calls.size() == 2);
  CHECK(calls[1].hz == 0);
  CHECK(calls[1].at == second);
  sub.reset();
  write(f, "RCC_BDCR", on | en);
  idle_until(f, microseconds{10});
  CHECK(calls.size() == 2);
  CHECK(other.active() == false);
}

TEST_CASE("a clock output watcher added after a change is posted does not get that change")
{
  auto       f  = idle_fixture();
  auto const on = bit_of("RCC_BDCR", "LSION");
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{300});
  std::vector<std::uint64_t> early;
  std::vector<std::uint64_t> late;
  auto                       first = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime) { early.push_back(hz); });
  write(f, "RCC_BDCR", on | bit_of("RCC_BDCR", "LSCOEN"));
  auto second = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime) { late.push_back(hz); });
  idle_until(f, microseconds{10});
  CHECK(early == std::vector<std::uint64_t>{32'000});
  CHECK(late.empty());
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{10});
  CHECK(late == std::vector<std::uint64_t>{0});
}

TEST_CASE("a power-on reset drops a pending clock output call and calls with the new rate")
{
  auto       f  = idle_fixture();
  auto const en = bit_of("RCC_BDCR", "LSCOEN");
  auto const on = bit_of("RCC_BDCR", "LSION");
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{300});
  struct call
  {
    std::uint64_t hz;
    std::uint64_t at;
  };
  std::vector<call> calls;
  auto              sub = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime at) { calls.push_back({hz, at.ps}); });
  write(f, "RCC_BDCR", on | en);
  f.target->reset(reset_kind::power_on);
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 0);
  auto const reset_at = f.target->virtual_clock().time().ps;
  idle_until(f, microseconds{10});
  REQUIRE(calls.size() == 1);
  CHECK(calls[0].hz == 0);
  CHECK(calls[0].at == reset_at);
}

TEST_CASE("a reset leaves no pending clock output note in the RCC state")
{
  auto const en    = bit_of("RCC_BDCR", "LSCOEN");
  auto const on    = bit_of("RCC_BDCR", "LSION");
  auto       saved = [&](bool pending) {
    auto f = idle_fixture();
    write(f, "RCC_BDCR", on);
    idle_until(f, microseconds{300});
    auto sub = lsco(f).watch_clock("GPIOA", 2, [](std::uint64_t, popcorn::vtime) {});
    write(f, "RCC_BDCR", pending ? on | en : on);
    f.target->reset(reset_kind::software);
    std::vector<std::byte> bytes;
    f.target->model("RCC")->save(bytes);
    return bytes.size();
  };
  CHECK(saved(true) == saved(false));
}

TEST_CASE("a system reset calls the clock output watcher only when it changes the rate")
{
  auto                       f  = idle_fixture();
  auto const                 en = bit_of("RCC_BDCR", "LSCOEN");
  auto const                 on = bit_of("RCC_BDCR", "LSION");
  std::vector<std::uint64_t> calls;
  auto                       sub = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime) { calls.push_back(hz); });
  write(f, "RCC_BDCR", on | en);
  idle_until(f, microseconds{300});
  REQUIRE(calls == std::vector<std::uint64_t>{32'000});
  f.target->reset(reset_kind::software);
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  idle_until(f, microseconds{10});
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 32'000);
  CHECK(calls == std::vector<std::uint64_t>{32'000});
  write(f, "RCC_BDCR", en);
  auto* const forced = dynamic_cast<stm32::lsi_source*>(f.target->model("RCC"));
  REQUIRE(forced != nullptr);
  forced->force_lsi();
  idle_until(f, microseconds{300});
  REQUIRE(calls == std::vector<std::uint64_t>{32'000, 0, 32'000});
  f.target->reset(reset_kind::software);
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  idle_until(f, microseconds{10});
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 0);
  CHECK(calls == std::vector<std::uint64_t>{32'000, 0, 32'000, 0});
}

TEST_CASE("the U5 LSCO rate from the LSE changes at LSESYSRDY, one call at the ready instant")
{
  auto       f = idle_fixture();
  auto const base =
      bit_of("RCC_BDCR", "LSEON") | bit_of("RCC_BDCR", "LSCOEN") | bit_of("RCC_BDCR", "LSCOSEL");
  write(f, "RCC_BDCR", bit_of("RCC_BDCR", "LSEON"));
  idle_until(f, microseconds{300});
  struct call
  {
    std::uint64_t hz;
    std::uint64_t at;
  };
  std::vector<call> calls;
  auto              sub = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime at) { calls.push_back({hz, at.ps}); });
  auto const written = f.target->virtual_clock().time().ps;
  write(f, "RCC_BDCR", base | bit_of("RCC_BDCR", "LSESYSEN"));
  idle_until(f, microseconds{100});
  REQUIRE(calls.size() == 1);
  CHECK(calls[0].hz == 32'768);
  CHECK(calls[0].at >= written + two_lse_periods_ps);
  CHECK(calls[0].at < written + two_lse_periods_ps + 250'000);
}

TEST_CASE("a snapshot restores the clock output rate and a pending change call")
{
  auto       f  = idle_fixture();
  auto const en = bit_of("RCC_BDCR", "LSCOEN");
  auto const on = bit_of("RCC_BDCR", "LSION");
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{300});
  std::vector<std::uint64_t> early;
  auto                       first = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime) { early.push_back(hz); });
  write(f, "RCC_BDCR", on | en);
  auto const saved = f.target->snapshot();
  idle_until(f, microseconds{10});
  REQUIRE(early == std::vector<std::uint64_t>{32'000});
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{10});
  REQUIRE(lsco(f).clock_hz("GPIOA", 2) == 0);
  early.clear();
  f.target->restore(saved);
  CHECK(lsco(f).clock_hz("GPIOA", 2) == 32'000);
  std::vector<std::uint64_t> calls;
  auto                       sub = lsco(f).watch_clock(
      "GPIOA", 2, [&](std::uint64_t hz, popcorn::vtime) { calls.push_back(hz); });
  idle_until(f, microseconds{10});
  CHECK(calls.empty());
  CHECK(early == std::vector<std::uint64_t>{32'000});
  write(f, "RCC_BDCR", on);
  idle_until(f, microseconds{10});
  CHECK(calls == std::vector<std::uint64_t>{0});
}

TEST_CASE("a ready delay pending across a core clock change ends at its virtual time")
{
  auto f = idle_fixture();
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "HSION"));
  auto const start = f.target->virtual_clock().time().ps;
  idle_until(f, std::chrono::microseconds{10});
  write(
      f, "RCC_ICSCR1",
      (peek(f, "RCC_ICSCR1") & ~(0xFu << 28)) | (1u << 28) | bit_of("RCC_ICSCR1", "MSIRGSEL"));
  REQUIRE(f.target->virtual_clock().core_hz() == 24 * mhz);
  auto const stopped =
      f.run_to_stop({.max_instructions = icount{100'000'000}, .stop_when = [&] {
                       return (peek(f, "RCC_CR") & bit_of("RCC_CR", "HSIRDY")) != 0;
                     }});
  REQUIRE(stopped.reason == stop_reason::user);
  auto const took = f.target->virtual_clock().time().ps - start;
  CHECK(took >= 100 * mhz);
  CHECK(took < 100 * mhz + 1'000'000 / 24);
}

TEST_CASE("every U575 instance with an RCC reset bit resolves it, the renamed ones included")
{
  auto const& rcc = *std::ranges::find(
      u575().peripherals, std::string_view{"RCC"}, &popcorn::peripheral_desc::name);
  std::vector<std::string> unresolved;
  for(auto const& peripheral : u575().peripherals)
  {
    if(not peripheral.alias_of and not stm32::reset_bit_of(rcc, peripheral.name))
    {
      unresolved.push_back(peripheral.name);
    }
  }
  std::ranges::sort(unresolved);
  CHECK(unresolved == std::vector<std::string>{"DBGMCU",       "DCACHE",       "DLYBOS1",
                                               "DLYBOS2",      "DLYBSD1",      "DLYBSD2",
                                               "EXTI",         "FDCAN1_RAM",   "FLASH",
                                               "GTZC1_MPCBB1", "GTZC1_MPCBB2", "GTZC1_MPCBB3",
                                               "GTZC1_TZIC",   "GTZC1_TZSC",   "GTZC2_MPCBB4",
                                               "GTZC2_TZIC",   "GTZC2_TZSC",   "ICache",
                                               "IWDG",         "PWR",          "RCC",
                                               "RTC",          "TAMP",         "WWDG"});
  auto const described = [&](std::string_view field) {
    return std::ranges::any_of(rcc.registers, [&](popcorn::register_desc const& reg) {
      return reg.name.contains("RSTR")
         and std::ranges::contains(reg.fields, field, &popcorn::field_desc::name);
    });
  };
  auto renamed = std::size_t{};
  for(auto const& row : stm32::reset_bit_names)
  {
    auto const& [instance, field] = row;
    CAPTURE(instance);
    if(auto const first = std::ranges::find(
           stm32::reset_bit_names, instance, &std::pair<std::string_view, std::string_view>::first);
       &*first == &row)
    {
      CHECK(stm32::reset_bit_candidates(instance).front() == field);
    }
    auto const candidates = stm32::reset_bit_candidates(instance);
    auto const first_found =
        std::ranges::find_if(candidates, [&](std::string const& name) { return described(name); });
    if(not described(field) or *first_found != field)
    {
      continue;
    }
    ++renamed;
    auto const found = stm32::reset_bit_of(rcc, instance);
    REQUIRE(found.has_value());
    CHECK(found->field == field);
  }
  CHECK(renamed == 11);
  for(auto const& [instance, field] : {
          std::pair{"UCPD1",  "UCPD1RST" },
          std::pair{"FDCAN1", "FDCAN1RST"}
  })
  {
    CAPTURE(instance);
    auto const found = stm32::reset_bit_of(rcc, instance);
    REQUIRE(found.has_value());
    CHECK(found->field == field);
  }
  auto const rng = stm32::reset_bit_of(rcc, "RNG");
  REQUIRE(rng.has_value());
  CHECK(rng->reg == popcorn::find_register(rcc, "RCC_AHB2RSTR1")->name);
}

TEST_CASE("each RSTR register notifies its instance's model on a 0 to 1 write only")
{
  auto options = popcorn::testing::stm32_options();
  for(auto const& target : reset_targets)
  {
    options.models.insert_or_assign(
        std::string{target.instance},
        [](periph::model_context&, popcorn::peripheral_desc const&)
            -> std::shared_ptr<periph::model> { return std::make_shared<reset_counter>(); });
  }
  stm32_fixture const f{u575(), "rcc_ll", std::move(options)};
  auto const          counts = [&] {
    std::vector<int> out;
    for(auto const& target : reset_targets)
    {
      auto* const counter = f.model_of<reset_counter>(target.instance);
      REQUIRE(counter != nullptr);
      out.push_back(counter->resets);
    }
    return out;
  };
  for(std::size_t index = 0; index < reset_targets.size(); ++index)
  {
    auto const& target = reset_targets[index];
    CAPTURE(target.instance);
    auto const bit = bit_of(target.reg, target.bit);
    write(f, target.reg, bit);
    CHECK(peek(f, target.reg) == bit);
    write(f, target.reg, bit);
    write(f, target.reg, 0);
    CHECK(peek(f, target.reg) == 0);
    std::vector<int> expected(reset_targets.size(), 0);
    for(std::size_t done = 0; done <= index; ++done)
    {
      expected[done] = 1;
    }
    CHECK(counts() == expected);
  }
  write(f, "RCC_AHB2RSTR1", bit_of("RCC_AHB2RSTR1", "GPIOARST"));
  CHECK(peek(f, "RCC_AHB2RSTR1") == bit_of("RCC_AHB2RSTR1", "GPIOARST"));
  CHECK(counts() == std::vector<int>(reset_targets.size(), 1));
}

TEST_CASE("ADC12RST notifies both the ADC1 and the ADC12 models")
{
  auto options = popcorn::testing::stm32_options();
  for(auto const instance : {"ADC1", "ADC12"})
  {
    options.models.insert_or_assign(
        instance,
        [](periph::model_context&, popcorn::peripheral_desc const&)
            -> std::shared_ptr<periph::model> { return std::make_shared<reset_counter>(); });
  }
  stm32_fixture const f{u575(), "rcc_ll", std::move(options)};
  write(f, "RCC_AHB2RSTR1", bit_of("RCC_AHB2RSTR1", "ADC12RST"));
  for(auto const instance : {"ADC1", "ADC12"})
  {
    CAPTURE(instance);
    auto* const counter = f.model_of<reset_counter>(instance);
    REQUIRE(counter != nullptr);
    CHECK(counter->resets == 1);
  }
}

TEST_CASE("a guarded listener runs its bus guard on a write ignored while held in reset")
{
  auto options = popcorn::testing::stm32_options();
  options.models.insert_or_assign(
      "CRC",
      [](periph::model_context& ctx, popcorn::peripheral_desc const& desc)
          -> std::shared_ptr<periph::model> { return std::make_shared<guarded_probe>(ctx, desc); });
  stm32_fixture const f{u575(), "rcc_ll", std::move(options)};
  auto* const         probe = f.model_of<guarded_probe>("CRC");
  REQUIRE(probe != nullptr);
  auto const& desc = f.target->peripheral("CRC").description();
  auto const* pol  = popcorn::find_register(desc, "POL");
  REQUIRE(pol != nullptr);
  REQUIRE(f.target->mem().write(desc.base + pol->offset, 4, 0x1021).has_value());
  CHECK(probe->guarded == 1);
  write(f, "RCC_AHB1RSTR", bit_of("RCC_AHB1RSTR", "CRCRST"));
  REQUIRE(f.target->mem().write(desc.base + pol->offset, 4, 0x8005).has_value());
  CHECK(probe->guarded == 2);
  CHECK(f.target->peripheral("CRC").peek(pol->offset) == 0x1021);
}

TEST_CASE("RCC claims each RSTR register once, with and without TrustZone")
{
  for(bool const trustzone : {false, true})
  {
    CAPTURE(trustzone);
    auto options = popcorn::testing::stm32_options();
    if(trustzone)
    {
      REQUIRE(stm32::configure_option_bytes(u575(), {.tzen = true}, options).has_value());
    }
    stm32_fixture const f{u575(), "rcc_ll", std::move(options)};
    auto const          claims = f.target->model("RCC")->claims();
    for(auto const name : stm32::reset_registers)
    {
      CAPTURE(name);
      auto const* const found =
          popcorn::find_register(f.target->peripheral("RCC").description(), name);
      REQUIRE(found != nullptr);
      CHECK(std::ranges::count(claims, found->name) == 1);
    }
  }
}

TEST_CASE("an RCC reset returns a modelled register to its reset value and holds writes off")
{
  struct target
  {
    std::string_view instance;
    std::string_view reg;
    std::string_view reset_reg;
    std::string_view reset_bit;
    std::uint32_t    value;
    std::uint32_t    reset;
    bool             storage = false;
  };
  constexpr std::array<target, 18> targets{
      {
       {"CRC", "POL", "RCC_AHB1RSTR", "CRCRST", 0x1021, 0x04C1'1DB7},
       {"HASH", "IMR", "RCC_AHB2RSTR1", "HASHRST", 0x1, 0},
       {"SYSCFG", "SYSCFG_FPUIMR", "RCC_APB3RSTR", "SYSCFGRST", 0, 0x1F, true},
       {"SYSCFG", "SYSCFG_CSLCKR", "RCC_APB3RSTR", "SYSCFGRST", 0x1, 0x1, true},
       {"SYSCFG", "SYSCFG_CNSLCKR", "RCC_APB3RSTR", "SYSCFGRST", 0x1, 0x1, true},
       {"SYSCFG", "SYSCFG_CFGR2", "RCC_APB3RSTR", "SYSCFGRST", 0x1, 0x1, true},
       {"ADC1", "ADC_IER", "RCC_AHB2RSTR1", "ADC12RST", 0x1, 0},
       {"ADC1", "ADC_SMPR1", "RCC_AHB2RSTR1", "ADC12RST", 0x7, 0},
       {"GPDMA1", "GPDMA_PRIVCFGR", "RCC_AHB1RSTR", "GPDMA1RST", 0x1, 0},
       {"TIM2", "AF2", "RCC_APB1RSTR1", "TIM2RST", 0x0001'0000, 0},
       {"SAI1", "ACR2", "RCC_APB2RSTR", "SAI1RST", 0x1, 0},
       {"MDF1", "BSMX0CR", "RCC_AHB1RSTR", "MDF1RST", 0x1, 0},
       {"ADF1", "ADF_BSMX0CR", "RCC_AHB3RSTR", "ADF1RST", 0x1, 0},
       {"ADC12", "ADC12_CCR", "RCC_AHB2RSTR1", "ADC12RST", 0x0004'0000, 0},
       {"GPDMA1", "GPDMA_C0LLR", "RCC_AHB1RSTR", "GPDMA1RST", 0x4, 0},
       {"LPDMA1", "LPDMA_C0LLR", "RCC_AHB3RSTR", "LPDMA1RST", 0x4, 0},
       {"TIM2", "ARR", "RCC_APB1RSTR1", "TIM2RST", 0x100, 0xFFFF'FFFF},
       {"DMA2D", "FGMAR", "RCC_AHB1RSTR", "DMA2DRST", 0x2000'0040, 0},
       }
  };
  auto const f = idle_fixture();
  for(auto const& t : targets)
  {
    CAPTURE(t.instance);
    CAPTURE(t.reg);
    auto const& desc  = f.target->peripheral(t.instance).description();
    auto const* found = popcorn::find_register(desc, t.reg);
    REQUIRE(found != nullptr);
    auto const at    = desc.base + found->offset;
    auto&      regs  = f.target->peripheral(t.instance);
    auto const store = [&](std::uint32_t value) {
      if(t.storage)
      {
        regs.poke(found->offset, value);
        return;
      }
      REQUIRE(f.target->mem().write(at, 4, value).has_value());
    };
    auto const load = [&] {
      if(t.storage)
      {
        return regs.peek(found->offset);
      }
      auto const value = f.target->mem().read(at, 4);
      REQUIRE(value.has_value());
      return static_cast<std::uint32_t>(*value);
    };
    store(t.value);
    REQUIRE(load() == t.value);
    write(f, t.reset_reg, bit_of(t.reset_reg, t.reset_bit));
    CHECK(load() == t.reset);
    if(not t.storage)
    {
      store(t.value);
      CHECK(load() == t.reset);
    }
    write(f, t.reset_reg, 0);
    store(t.value);
    CHECK(load() == t.value);
  }
}

TEST_CASE("a part whose RCC lacks ADC12RST is a config_error naming that bit")
{
  auto       description = u575();
  auto const rcc         = std::ranges::find(
      description.peripherals, std::string{"RCC"}, &popcorn::peripheral_desc::name);
  REQUIRE(rcc != description.peripherals.end());
  auto const resets =
      std::ranges::find(rcc->registers, std::string{"AHB2RSTR1"}, &popcorn::register_desc::name);
  REQUIRE(resets != rcc->registers.end());
  REQUIRE(
      std::erase_if(
          resets->fields, [](popcorn::field_desc const& field) { return field.name == "ADC12RST"; })
      == 1);
  CHECK_THROWS_WITH_AS(
      (stm32_fixture{description, "rcc_ll"}),
      doctest::Contains("peripherals.RCC.registers.RCC_xxxRSTR.fields.ADC12RST"),
      popcorn::config_error);
}

TEST_CASE("the missing reset bit message names every reset bit name an instance may take")
{
  CHECK(stm32::reset_bit_choices("ADC1") == "ADC12RST or ADCRST or ADC1RST");
  CHECK(stm32::reset_bit_choices("ADC") == "ADC1RST or ADCRST");
  CHECK(stm32::reset_bit_choices("RNG") == "RNGRST");
  CHECK(stm32::reset_bit_choices("ADC12") == "ADC12RST");
}

TEST_CASE("TSCRST resets an unmodelled peripheral's storage and holds its writes")
{
  auto const  f    = idle_fixture();
  auto const& desc = f.target->peripheral("TSC").description();
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR", "TSCEN"}
  });
  auto const* control  = popcorn::find_register(desc, "CR");
  auto&       services = probe(f).context.services;
  REQUIRE(control != nullptr);
  auto const store = [&](std::uint32_t value, popcorn::initiator by = popcorn::initiator::cpu) {
    REQUIRE(services.write(desc.base + control->offset, 4, value, by).has_value());
  };
  auto const load = [&] { return f.target->peripheral("TSC").peek(control->offset); };
  store(0x10);
  REQUIRE(load() == 0x10);
  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "TSCRST", 1);
  CHECK(load() == 0);
  for(auto const by :
      {popcorn::initiator::cpu, popcorn::initiator::debugger, popcorn::initiator::dma})
  {
    CAPTURE(static_cast<int>(by));
    store(0x10, by);
    CHECK(load() == 0);
  }
  auto const read = services.read(desc.base + control->offset, 4, popcorn::initiator::cpu);
  REQUIRE(read.has_value());
  CHECK(*read == 0);
  f.target->peripheral("TSC").poke(control->offset, 0x5);
  services.hold_in_reset("TSC", true);
  CHECK(load() == 0x5);
  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "TSCRST", 0);
  store(0x10);
  CHECK(load() == 0x10);

  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "TSCRST", 1);
  f.target->peripheral("TSC").poke(control->offset, 0x5);
  auto const saved = f.target->snapshot();
  f.target->reset(reset_kind::software);
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR", "TSCEN"}
  });
  store(0x20);
  CHECK(load() == 0x20);
  f.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(load() == 0x5);
  store(0x30);
  CHECK(load() == 0x5);
}

TEST_CASE("an RCC whose reset register has another family's name binds it and resets its bits")
{
  auto       description = u575();
  auto const rcc         = std::ranges::find(
      description.peripherals, std::string{"RCC"}, &popcorn::peripheral_desc::name);
  REQUIRE(rcc != description.peripherals.end());
  auto const reg =
      std::ranges::find(rcc->registers, std::string{"APB1RSTR1"}, &popcorn::register_desc::name);
  REQUIRE(reg != rcc->registers.end());
  reg->name    = "APB1LRSTR";
  reg->aliases = std::vector<std::string>{"RCC_APB1LRSTR"};
  stm32_fixture const f{description, "rcc_ll"};
  f.set("pc", popcorn::testing::sym("rcc_ll", "idle"));
  auto const& tim2 = f.target->peripheral("TIM2").description();
  auto const* arr  = popcorn::find_register(tim2, "ARR");
  REQUIRE(arr != nullptr);
  REQUIRE(f.target->mem().write(tim2.base + arr->offset, 4, 0x100).has_value());
  REQUIRE(f.target->peripheral("TIM2").peek(arr->offset) == 0x100);
  popcorn::testing::rcc_reset_pulse(f, "RCC_APB1LRSTR", "TIM2RST");
  CHECK(f.target->peripheral("TIM2").peek(arr->offset) == 0xFFFF'FFFF);
}

TEST_CASE("a peripheral held in reset before the machine has its peripherals is a config_error")
{
  auto options = with_listener();
  options.models.insert_or_assign(
      "CORDIC",
      [](periph::model_context& ctx,
         popcorn::peripheral_desc const&) -> std::shared_ptr<periph::model> {
        ctx.services.hold_in_reset("LPTIM1", true);
        return std::make_shared<reset_counter>();
      });
  CHECK_THROWS_AS((stm32_fixture{u575(), "rcc_ll", std::move(options)}), popcorn::config_error);
}

TEST_CASE("a plain model held in reset gets on_held_write instead of on_write, once per write")
{
  auto options = popcorn::testing::stm32_options();
  options.models.insert_or_assign(
      "CRC",
      [](periph::model_context&, popcorn::peripheral_desc const&)
          -> std::shared_ptr<periph::model> { return std::make_shared<write_counter>(); });
  stm32_fixture const f{u575(), "rcc_ll", std::move(options)};
  auto* const         counter = f.model_of<write_counter>("CRC");
  REQUIRE(counter != nullptr);
  auto const& desc = f.target->peripheral("CRC").description();
  auto const* pol  = popcorn::find_register(desc, "POL");
  REQUIRE(pol != nullptr);
  auto const store = [&] {
    REQUIRE(f.target->mem().write(desc.base + pol->offset, 4, 0x1021).has_value());
  };
  store();
  REQUIRE(counter->writes == 1);
  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "CRCRST", 1);
  CHECK(counter->resets == 1);
  store();
  store();
  CHECK(counter->writes == 1);
  CHECK(counter->held_writes == 2);
  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "CRCRST", 1);
  CHECK(counter->resets == 1);
  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "CRCRST", 0);
  store();
  CHECK(counter->writes == 2);
}

TEST_CASE("a model that is no bus reset listener gets reset with the peripheral kind, writes held")
{
  auto options = popcorn::testing::stm32_options();
  options.models.insert_or_assign(
      "CRC",
      [](periph::model_context&, popcorn::peripheral_desc const&)
          -> std::shared_ptr<periph::model> { return std::make_shared<kind_recorder>(); });
  stm32_fixture const f{u575(), "rcc_ll", std::move(options)};
  auto* const         model = f.model_of<kind_recorder>("CRC");
  REQUIRE(model != nullptr);
  model->kinds.clear();
  auto const& desc = f.target->peripheral("CRC").description();
  auto const* pol  = popcorn::find_register(desc, "POL");
  REQUIRE(pol != nullptr);
  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "CRCRST", 1);
  CHECK(model->kinds == std::vector{reset_kind::peripheral});
  REQUIRE(f.target->mem().write(desc.base + pol->offset, 4, 0x1021).has_value());
  CHECK(model->writes == 0);
  popcorn::testing::rcc_reset_write(f, "RCC_AHB1RSTR", "CRCRST", 0);
  REQUIRE(f.target->mem().write(desc.base + pol->offset, 4, 0x1021).has_value());
  CHECK(model->writes == 1);
}

TEST_CASE("coverage classifies RCC_CIER as served, the model reads its enables")
{
  stm32_fixture f{u575(), "rcc_ll", popcorn::testing::stm32_options()};
  f.target->enable_coverage({}, true);
  constexpr popcorn::address stub = 0x2000'0200;
  REQUIRE(f.target->mem().write(stub, 4, 0xE7FE'6802).has_value());
  auto const& regs = f.target->peripheral("RCC");
  f.set(
      "r0",
      regs.description().base + popcorn::find_register(regs.description(), "RCC_CIER")->offset);
  f.set("pc", stub | 1u);
  auto const until = popcorn::vtime{f.target->virtual_clock().time().ps + 1'000'000};
  auto const result =
      f.target->run_slice({.max_instructions = popcorn::icount{1'000'000}, .until_time = until});
  REQUIRE(result.stopped.has_value());
  CHECK(f.target->coverage().unmodelled.empty());
}

namespace
{
void set_field(
    stm32_fixture const& f,
    std::string_view     reg,
    std::string_view     field,
    std::uint32_t        value)
{
  auto const& rcc = *std::ranges::find(
      u575().peripherals, std::string_view{"RCC"}, &popcorn::peripheral_desc::name);
  auto const* found = popcorn::find_register(rcc, reg);
  auto const  bits  = std::ranges::find(found->fields, field, &popcorn::field_desc::name);
  REQUIRE(bits != found->fields.end());
  auto const mask = ((std::uint32_t{1} << bits->width) - 1u) << bits->lsb;
  write(f, reg, (peek(f, reg) & ~mask) | ((value << bits->lsb) & mask));
}

struct pll_leg
{
  std::string_view title;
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
  write(f, "RCC_CR", bit_of("RCC_CR", "HSION") | bit_of("RCC_CR", "MSISON"));
  idle_until(f, std::chrono::microseconds{150});
  if(one.vos >= 0)
  {
    set_range(f, static_cast<std::uint32_t>(one.vos));
  }
  set_field(f, "RCC_PLL3CFGR", "PLL3SRC", 2);
  set_field(f, "RCC_PLL3CFGR", "PLL3M", one.m - 1);
  set_field(f, "RCC_PLL3DIVR", "PLL3N", one.n - 1);
  set_field(f, "RCC_PLL3DIVR", "PLL3P", one.p - 1);
  set_field(f, "RCC_PLL3CFGR", "PLL3PEN", one.output ? 1 : 0);
  REQUIRE(range_level(f) == (one.vos >= 0 ? 3u - static_cast<std::uint32_t>(one.vos) : 3u));
  auto&      regs   = f.target->peripheral("RCC");
  auto const cr     = peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL3ON");
  auto const offset = [&] {
    auto const* found = popcorn::find_register(regs.description(), std::string_view{"RCC_CR"});
    return found->offset;
  }();
  if(strict and one.warns)
  {
    CHECK_THROWS_AS(
        static_cast<void>(f.target->model("RCC")->on_write(
            regs, offset, 4, regs.peek(offset), cr, {.pc = 0, .now = icount{0}})),
        popcorn::model_error);
    CHECK(f.field("RCC", "RCC_CR", "PLL3ON") == 0);
    CHECK_THROWS_AS(
        static_cast<void>(f.target->mem().write(regs.description().base + offset, 4, cr)),
        popcorn::model_error);
    CHECK(f.field("RCC", "RCC_CR", "PLL3ON") == 0);
  }
  else
  {
    write(f, "RCC_CR", cr);
    idle_until(f, std::chrono::microseconds{150});
    CHECK(f.field("RCC", "RCC_CR", "PLL3RDY") == 1);
  }
  auto const limits = std::ranges::count_if(logged, [](core::log_record const& record) {
    return record.message.contains("outside its limits");
  });
  CHECK(limits == (one.warns ? 1 : 0));
  if(one.warns and not strict)
  {
    auto const named = std::format("at range {},", one.vos >= 0 ? 4 - one.vos : 4);
    CHECK(std::ranges::any_of(logged, [&](core::log_record const& record) {
      return record.message.contains(named);
    }));
  }
}
}

TEST_CASE(
    "RM0456 11.4.10 Table 115 and 11.4.6: a PLL enabled outside its limits warns once, the PLL "
    "still locks, inferred")
{
  constexpr std::array legs{
      pll_leg{"range 4 and a 192 MHz VCO",        -1, 1, 12, 3, false, true },
      pll_leg{"range 4 and a 512 MHz VCO",        -1, 1, 32, 3, false, true },
      pll_leg{"range 1 and a 544 MHz VCO",        3,  1, 34, 3, false, false},
      pll_leg{"range 1 and a 128 MHz VCO",        3,  1, 8,  3, false, false},
      pll_leg{"range 1 and a 96 MHz VCO",         3,  1, 6,  3, false, true },
      pll_leg{"range 3 and a 328 MHz VCO",        1,  4, 82, 8, false, false},
      pll_leg{"range 3 and a 400 MHz VCO",        1,  1, 25, 8, false, true },
      pll_leg{"range 2 and a 100 MHz P output",   2,  1, 25, 4, true,  false},
      pll_leg{"range 2 and a 120 MHz P output",   2,  1, 30, 4, true,  true },
      pll_leg{"range 3 and a 54 MHz P output",    1,  4, 82, 6, true,  false},
      pll_leg{"range 3 and an 82 MHz P output",   1,  4, 82, 4, true,  true },
      pll_leg{"range 1 and a 232 MHz P output",   3,  1, 29, 2, true,  true },
      pll_leg{"range 1 and a 154 MHz P output",   3,  1, 29, 3, true,  false},
      pll_leg{"range 1, P output off at 232 MHz", 3,  1, 29, 2, false, false},
      pll_leg{"range 1 and a 4 MHz reference",    3,  4, 32, 3, false, false},
      pll_leg{"range 1 and a 3.2 MHz reference",  3,  5, 40, 3, false, true },
      pll_leg{"range 1 and a 16 MHz reference",   3,  1, 8,  3, false, false},
  };
  for(auto const& one : legs)
  {
    run_leg(one, false);
    run_leg(one, true);
  }
}

TEST_CASE("a VOS write that lowers the range under a running PLL warns once at the new range")
{
  auto                          f = idle_fixture();
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  write(f, "RCC_CR", bit_of("RCC_CR", "HSION") | bit_of("RCC_CR", "MSISON"));
  idle_until(f, std::chrono::microseconds{150});
  set_range(f, 3);
  set_field(f, "RCC_PLL3CFGR", "PLL3SRC", 2);
  set_field(f, "RCC_PLL3CFGR", "PLL3M", 0);
  set_field(f, "RCC_PLL3DIVR", "PLL3N", 25);
  set_field(f, "RCC_PLL3DIVR", "PLL3P", 1);
  set_field(f, "RCC_PLL3CFGR", "PLL3PEN", 1);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL3ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL3RDY") == 1);
  auto const limits = [&] {
    return std::ranges::count_if(logged, [](core::log_record const& record) {
      return record.message.contains("outside its limits");
    });
  };
  CHECK(limits() == 0);
  set_range(f, 1);
  REQUIRE(range_level(f) == 2);
  CHECK(limits() == 1);
  set_range(f, 3);
  set_range(f, 1);
  CHECK(limits() == 1);
  CHECK(f.field("RCC", "RCC_CR", "PLL3RDY") == 1);
}

namespace
{
void write_vos(stm32_fixture const& f, std::uint32_t vos)
{
  auto&       regs  = f.target->peripheral("PWR");
  auto const* found = popcorn::find_register(regs.description(), std::string_view{"PWR_VOSR"});
  auto const  bits =
      std::ranges::find(found->fields, std::string_view{"VOS"}, &popcorn::field_desc::name);
  static_cast<void>(f.target->model("PWR")->on_write(
      regs, found->offset, 4, regs.peek(found->offset), vos << bits->lsb,
      {.pc = 0, .now = icount{0}}));
}

void configure_pll3(stm32_fixture const& f)
{
  set_field(f, "RCC_PLL3CFGR", "PLL3SRC", 2);
  set_field(f, "RCC_PLL3CFGR", "PLL3M", 0);
  set_field(f, "RCC_PLL3DIVR", "PLL3N", 25);
  set_field(f, "RCC_PLL3DIVR", "PLL3P", 1);
  set_field(f, "RCC_PLL3CFGR", "PLL3PEN", 1);
}

void enable_pll3(stm32_fixture const& f)
{
  auto&      regs = f.target->peripheral("RCC");
  auto const at   = offset_of("RCC_CR");
  static_cast<void>(f.target->model("RCC")->on_write(
      regs, at, 4, regs.peek(at), peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL3ON"),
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
  return f.field("PWR", "PWR_VOSR", "VOS");
}

auto strict_options(bool strict) -> core::machine_options
{
  auto options               = with_listener();
  options.strict_peripherals = strict;
  return options;
}

void start_hsi_and_msi(stm32_fixture const& f)
{
  write(f, "RCC_CR", bit_of("RCC_CR", "HSION") | bit_of("RCC_CR", "MSISON"));
  idle_until(f, std::chrono::microseconds{150});
}
}

TEST_CASE("a VOS write to a range that puts a running PLL outside its limits raises under strict")
{
  auto f = idle_fixture(strict_options(true));
  start_hsi_and_msi(f);
  set_range(f, 3);
  configure_pll3(f);
  enable_pll3(f);
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL3RDY") == 1);
  CHECK_THROWS_AS(write_vos(f, 1), popcorn::model_error);
  CHECK(vos_field(f) == 3);
  CHECK(f.field("PWR", "PWR_VOSR", "VOSRDY") == 1);
  CHECK(range_level(f) == 0);
  CHECK(f.model_of<stm32::voltage_range_source>("PWR")->target_level() == 0);
  idle_until(f, std::chrono::microseconds{200});
  CHECK(range_level(f) == 0);
  auto const& desc = f.target->peripheral("PWR").description();
  auto const* vosr = popcorn::find_register(desc, std::string_view{"PWR_VOSR"});
  auto const  field =
      std::ranges::find(vosr->fields, std::string_view{"VOS"}, &popcorn::field_desc::name);
  CHECK_NOTHROW(
      static_cast<void>(f.target->mem().write(desc.base + vosr->offset, 4, 1u << field->lsb)));
  CHECK(vos_field(f) == 1);
}

TEST_CASE(
    "a VOS write that puts a running PLL outside its limits warns once, the settle adds no "
    "second warning")
{
  auto                          f = idle_fixture(strict_options(false));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  start_hsi_and_msi(f);
  set_range(f, 3);
  configure_pll3(f);
  enable_pll3(f);
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(limit_warnings(logged) == 0);
  write_vos(f, 1);
  CHECK(limit_warnings(logged) == 1);
  CHECK(vos_field(f) == 1);
  idle_until(f, std::chrono::microseconds{200});
  REQUIRE(range_level(f) == 2);
  CHECK(limit_warnings(logged) == 1);
}

TEST_CASE("a PLL enabled between a VOS write to a lower range and its settle raises under strict")
{
  auto f = idle_fixture(strict_options(true));
  start_hsi_and_msi(f);
  set_range(f, 3);
  configure_pll3(f);
  write_vos(f, 1);
  REQUIRE(range_level(f) == 0);
  CHECK_THROWS_AS(enable_pll3(f), popcorn::model_error);
  CHECK(f.field("RCC", "RCC_CR", "PLL3ON") == 0);
  idle_until(f, std::chrono::microseconds{200});
  REQUIRE(range_level(f) == 2);
  CHECK_THROWS_AS(enable_pll3(f), popcorn::model_error);
}

TEST_CASE("a VOS write with the PLL off, or to a better range, raises nothing under strict")
{
  auto f = idle_fixture(strict_options(true));
  start_hsi_and_msi(f);
  set_range(f, 3);
  configure_pll3(f);
  CHECK_NOTHROW(write_vos(f, 1));
  idle_until(f, std::chrono::microseconds{200});
  CHECK(range_level(f) == 2);
  CHECK_THROWS_AS(enable_pll3(f), popcorn::model_error);
  CHECK_NOTHROW(write_vos(f, 3));
  idle_until(f, std::chrono::microseconds{200});
  CHECK(range_level(f) == 0);
  CHECK_NOTHROW(enable_pll3(f));
  idle_until(f, std::chrono::microseconds{150});
  CHECK(f.field("RCC", "RCC_CR", "PLL3RDY") == 1);
  CHECK_NOTHROW(write_vos(f, 3));
}

TEST_CASE(
    "a PLL enabled while a VOS write to a higher range is in flight is checked against the range "
    "still applied")
{
  auto f = idle_fixture(strict_options(true));
  start_hsi_and_msi(f);
  configure_pll3(f);
  write_vos(f, 3);
  REQUIRE(range_level(f) == 3);
  REQUIRE(f.model_of<stm32::voltage_range_source>("PWR")->target_level() == 0);
  CHECK_THROWS_AS(enable_pll3(f), popcorn::model_error);
  CHECK(f.field("RCC", "RCC_CR", "PLL3ON") == 0);
  idle_until(f, std::chrono::microseconds{200});
  REQUIRE(range_level(f) == 0);
  CHECK_NOTHROW(enable_pll3(f));
}

TEST_CASE("a refused strict VOS write leaves BOOSTEN at its old value")
{
  auto f = idle_fixture(strict_options(true));
  start_hsi_and_msi(f);
  set_range(f, 3);
  configure_pll3(f);
  enable_pll3(f);
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL3RDY") == 1);
  REQUIRE(f.field("PWR", "PWR_VOSR", "BOOSTEN") == 0);
  auto&       regs  = f.target->peripheral("PWR");
  auto const* vosr  = popcorn::find_register(regs.description(), std::string_view{"PWR_VOSR"});
  auto const  field = [&](std::string_view name) {
    return std::ranges::find(vosr->fields, name, &popcorn::field_desc::name)->lsb;
  };
  auto const word = (1u << field("VOS")) | (1u << field("BOOSTEN"));
  CHECK_THROWS_AS(
      static_cast<void>(f.target->model("PWR")->on_write(
          regs, vosr->offset, 4, regs.peek(vosr->offset), word, {.pc = 0, .now = icount{0}})),
      popcorn::model_error);
  CHECK(f.field("PWR", "PWR_VOSR", "BOOSTEN") == 0);
  CHECK(vos_field(f) == 3);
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
    std::uint32_t        n,
    divider_codes        codes,
    std::uint32_t        enables)
{
  auto const config    = std::format("RCC_PLL{}CFGR", pll);
  auto const dividers  = std::format("RCC_PLL{}DIVR", pll);
  auto       word      = bit_of(config, std::format("PLL{}SRC", pll));
  auto       divisions = (n - 1) * bit_of(dividers, std::format("PLL{}N", pll));
  for(std::size_t output = 0; output < output_letters.size(); ++output)
  {
    divisions |=
        codes.of(output) * bit_of(dividers, std::format("PLL{}{}", pll, output_letters[output]));
    if(enables >> output & 1u)
    {
      word |= bit_of(config, std::format("PLL{}{}EN", pll, output_letters[output]));
    }
  }
  write(f, config, word);
  write(f, dividers, divisions);
}

auto output_bits(unsigned pll, std::uint32_t outputs) -> std::uint32_t
{
  auto const config = std::format("RCC_PLL{}CFGR", pll);
  auto       bits   = std::uint32_t{};
  for(std::size_t output = 0; output < output_letters.size(); ++output)
  {
    if(outputs >> output & 1u)
    {
      bits |= bit_of(config, std::format("PLL{}{}EN", pll, output_letters[output]));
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
  configure_pll(f, one.pll, one.n, one.codes, one.enables);
  CHECK(logged.empty());
  auto const on      = std::format("PLL{}ON", one.pll);
  auto const ready   = std::format("PLL{}RDY", one.pll);
  auto const cr      = peek(f, "RCC_CR") | bit_of("RCC_CR", on);
  auto const refused = strict and (one.reserved or one.limits);
  auto const legal_n = refused ? 40u : one.n;
  write_refusing(f, "RCC_CR", cr, refused);
  if(refused)
  {
    CHECK(f.field("RCC", "RCC_CR", on) == 0);
    configure_pll(f, one.pll, legal_n, {.p = 1, .q = 1, .r = 1}, one.enables);
    write(f, "RCC_CR", cr);
  }
  idle_until(f, std::chrono::microseconds{150});
  CHECK(f.field("RCC", "RCC_CR", ready) == 1);
  CHECK(messages_with(logged, "reserved divider") == (one.reserved ? 1 : 0));
  CHECK(messages_with(logged, "outside its limits") == (one.limits ? 1 : 0));
  CHECK(logged.size() == (one.reserved or one.limits ? 1u : 0u));
  check_outputs(f, one.pll, 4 * mhz * legal_n, refused ? divider_codes{} : one.codes, one.enables);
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
  std::uint32_t    vos;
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
  set_range(f, one.vos);
  configure_pll(f, one.pll, one.n, one.codes, 0);
  auto const on     = std::format("PLL{}ON", one.pll);
  auto const ready  = std::format("PLL{}RDY", one.pll);
  auto const config = std::format("RCC_PLL{}CFGR", one.pll);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", on));
  if(one.ready_first)
  {
    idle_until(f, std::chrono::microseconds{150});
  }
  REQUIRE(f.field("RCC", "RCC_CR", ready) == (one.ready_first ? 1u : 0u));
  auto const before  = peek(f, config);
  auto const bits    = output_bits(one.pll, one.raised);
  auto const refused = strict and one.expect != verdict::accepted;
  write_refusing(f, config, before | bits, refused);
  CHECK(peek(f, config) == (refused ? before : (before | bits)));
  CHECK(f.field("RCC", "RCC_CR", on) == 1);
  idle_until(f, std::chrono::microseconds{150});
  CHECK(f.field("RCC", "RCC_CR", ready) == 1);
  CHECK(messages_with(logged, "reserved divider") == (one.expect == verdict::reserved ? 1 : 0));
  CHECK(messages_with(logged, "outside its limits") == (one.expect == verdict::limit ? 1 : 0));
  CHECK(logged.size() == (one.expect == verdict::accepted ? 0u : 1u));
  check_outputs(f, one.pll, 4 * mhz * one.n, one.codes, refused ? 0 : one.raised);
}
}

TEST_CASE(
    "RM0456 11.8.12: PLL1R takes the division by 1 and the even divisions, another one enabled "
    "at PLL1ON warns once and the PLL still locks")
{
  constexpr divider_codes none{};
  constexpr auto          ren = 4u;
  constexpr std::array    legs{
      early_leg{"PLL1R /1",                    1, 40, {1, 1, 0},   ren, false, false, false},
      early_leg{"PLL1R /2, the reset code",    1, 40, none,        ren, false, false, false},
      early_leg{"PLL1R /4",                    1, 40, {1, 1, 3},   ren, false, false, false},
      early_leg{"PLL1R /6",                    1, 40, {1, 1, 5},   ren, false, false, false},
      early_leg{"PLL1R /128",                  1, 40, {1, 1, 127}, ren, false, false, false},
      early_leg{"PLL1R /3",                    1, 40, {1, 1, 2},   ren, true,  false, false},
      early_leg{"PLL1R /5",                    1, 40, {1, 1, 4},   ren, true,  false, false},
      early_leg{"PLL1R /7",                    1, 40, {1, 1, 6},   ren, true,  false, false},
      early_leg{"PLL1R /127",                  1, 40, {1, 1, 126}, ren, true,  false, false},
      early_leg{"PLL1R /3 with PLL1REN clear", 1, 40, {1, 1, 2},   0,   false, false, false},
      early_leg{"PLL1P and PLL1Q /3",          1, 40, {2, 2, 1},   3,   false, false, false},
      early_leg{"PLL2R /3",                    2, 40, {1, 1, 2},   ren, false, false, false},
      early_leg{"PLL3R /3",                    3, 40, {1, 1, 2},   ren, false, false, false},
      early_leg{"PLL1R /3 and a 96 MHz VCO",   1, 24, {1, 1, 2},   ren, true,  true,  false},
      early_leg{"PLL1R /3 with no PWR model",  1, 40, {1, 1, 2},   ren, true,  false, true },
  };
  for(auto const& one : legs)
  {
    run_early(one, false);
    run_early(one, true);
  }
}

TEST_CASE("a PLL1 restarted with a reserved PLL1R divider warns once and runs at VCO / divider")
{
  auto                          f = idle_fixture(strict_options(false));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  set_range(f, 3);
  configure_pll(f, 1, 40, {1, 1, 2}, 4);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  CHECK(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  CHECK(messages_with(logged, "reserved divider") == 1);
  CHECK(probe(f).hz("pll1_r") == 160 * mhz / 3);
}

TEST_CASE("An output enable raised while the PLL runs is checked like the one at PLLxON")
{
  constexpr std::array legs{
      late_leg{"PLL1R /3 raised late",               1, 40,  {1, 1, 2}, 4, 3, verdict::reserved, true },
      late_leg{"PLL1R /1 raised late",               1, 40,  {1, 1, 0}, 4, 3, verdict::accepted, true },
      late_leg{"PLL1R /2 raised late",               1, 40,  {1, 1, 1}, 4, 3, verdict::accepted, true },
      late_leg{"PLL1R /4 raised late",               1, 40,  {1, 1, 3}, 4, 3, verdict::accepted, true },
      late_leg{"PLL1R /2 raised late over 208 MHz",  1, 105, {1, 1, 1}, 4, 3, verdict::limit,    true },
      late_leg{"PLL1P and PLL1Q /3 raised late",     1, 40,  {2, 2, 1}, 3, 3, verdict::accepted, true },
      late_leg{
               "PLL1P and PLL1R /3 raised together", 1, 40,  {1, 1, 2}, 5, 3, verdict::reserved, true },
      late_leg{"PLL2P /3 raised late",               2, 40,  {2, 1, 1}, 1, 3, verdict::accepted, true },
      late_leg{"PLL3R /3 raised late",               3, 40,  {1, 1, 2}, 4, 3, verdict::accepted, true },
      late_leg{"PLL2P /2 raised late, range 3",      2, 40,  {1, 1, 1}, 1, 1, verdict::limit,    true },
      late_leg{"PLL2P /4 raised late, range 3",      2, 40,  {3, 1, 1}, 1, 1, verdict::accepted, true },
      late_leg{"PLL1R /3 raised before PLL1RDY",     1, 40,  {1, 1, 2}, 4, 3, verdict::reserved, false},
  };
  for(auto const& one : legs)
  {
    run_late(one, false);
    run_late(one, true);
  }
}

TEST_CASE("a late output enable after the PLL warned at PLL1ON adds no warning")
{
  auto                          f = idle_fixture(strict_options(false));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  set_range(f, 3);
  configure_pll(f, 1, 24, {1, 1, 2}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(logged.size() == 1);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | bit_of("RCC_PLL1CFGR", "PLL1REN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
  CHECK(logged.size() == 1);
}

TEST_CASE("a strict refusal of a late output enable leaves the PLL usable")
{
  auto                          f = idle_fixture(strict_options(true));
  std::vector<core::log_record> logged;
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  set_range(f, 3);
  configure_pll(f, 1, 40, {1, 1, 2}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  auto const config = peek(f, "RCC_PLL1CFGR");
  write_refusing(f, "RCC_PLL1CFGR", config | bit_of("RCC_PLL1CFGR", "PLL1REN"), true);
  REQUIRE(peek(f, "RCC_PLL1CFGR") == config);
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  configure_pll(f, 1, 40, {1, 1, 1}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | bit_of("RCC_PLL1CFGR", "PLL1REN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
  CHECK(probe(f).hz("pll1_r") == 80 * mhz);
  CHECK(logged.size() == 1);
}

TEST_CASE("an output enable already set or cleared while the PLL runs is not checked again")
{
  auto f = idle_fixture(strict_options(true));
  set_range(f, 3);
  configure_pll(f, 1, 105, {1, 1, 1}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  auto const enable = bit_of("RCC_PLL1CFGR", "PLL1PEN");
  f.target->peripheral("RCC").poke(offset_of("RCC_PLL1CFGR"), peek(f, "RCC_PLL1CFGR") | enable);
  CHECK_NOTHROW(write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR")));
  CHECK_NOTHROW(write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") & ~enable));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 0);
  write_refusing(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | enable, true);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1PEN") == 0);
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
    configure_pll(f, 1, 40, {1, 1, 1}, 0);
    write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
    idle_until(f, std::chrono::microseconds{150});
    REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
    write(
        f, "RCC_PLL1CFGR",
        peek(f, "RCC_PLL1CFGR")
            | bit_of("RCC_PLL1CFGR", "PLL1REN")
            | 3u * bit_of("RCC_PLL1CFGR", "PLL1M"));
    CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
    CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1M") == 0);
    CHECK(logged.empty());
  }
}

TEST_CASE(
    "RM0456 11.8.9, measured on an STM32U575 in range 3: PLL1MBOOST keeps its value on a write "
    "while PLL1 is on and ready, and lands with PLL1 off")
{
  auto  f   = idle_fixture(strict_options(false));
  auto& rcc = *f.model_of<stm32::booster_clock_source>("RCC");
  set_range(f, 3);
  configure_pll(f, 1, 105, {1, 1, 1}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  auto const boost = bit_of("RCC_PLL1CFGR", "PLL1MBOOST");
  auto const input = rcc.booster_input_hz();
  REQUIRE(input == 4 * mhz);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | 3u * boost);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1MBOOST") == 0);
  CHECK(rcc.booster_input_hz() == input);
  write(
      f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | 3u * boost | bit_of("RCC_PLL1CFGR", "PLL1REN"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1MBOOST") == 0);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
  write(f, "RCC_CR", peek(f, "RCC_CR") & ~bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | 3u * boost);
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1MBOOST") == 3);
  CHECK(rcc.booster_input_hz() == 4 * mhz / 6);
}

TEST_CASE(
    "RM0456 11.8.9, inferred: PLL1MBOOST keeps its value on a write while PLL1 is ready with "
    "PLL1ON clear, a state only a poke reaches")
{
  auto f = idle_fixture(strict_options(false));
  set_range(f, 3);
  configure_pll(f, 1, 105, {1, 1, 1}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  auto& regs = f.target->peripheral("RCC");
  regs.poke(offset_of("RCC_CR"), peek(f, "RCC_CR") & ~bit_of("RCC_CR", "PLL1ON"));
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1ON") == 0);
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | 3u * bit_of("RCC_PLL1CFGR", "PLL1MBOOST"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1MBOOST") == 0);
  regs.poke(offset_of("RCC_CR"), peek(f, "RCC_CR") & ~bit_of("RCC_CR", "PLL1RDY"));
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | 3u * bit_of("RCC_PLL1CFGR", "PLL1MBOOST"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1MBOOST") == 3);
}

TEST_CASE(
    "RM0456 11.8.9, inferred: PLL1MBOOST keeps its value on a write between PLL1ON and PLL1RDY")
{
  auto f = idle_fixture(strict_options(false));
  set_range(f, 3);
  configure_pll(f, 1, 105, {1, 1, 1}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 0);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | 3u * bit_of("RCC_PLL1CFGR", "PLL1MBOOST"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1MBOOST") == 0);
}

TEST_CASE(
    "RM0456 11.8.9, measured on an STM32U575: PLL2SRC and PLL3SRC take a write while PLL1 runs")
{
  auto f = idle_fixture(strict_options(false));
  set_range(f, 3);
  configure_pll(f, 1, 105, {1, 1, 1}, 0);
  write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
  idle_until(f, std::chrono::microseconds{150});
  REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
  write(f, "RCC_PLL2CFGR", 2u * bit_of("RCC_PLL2CFGR", "PLL2SRC"));
  CHECK(f.field("RCC", "RCC_PLL2CFGR", "PLL2SRC") == 2);
  write(f, "RCC_PLL3CFGR", 3u * bit_of("RCC_PLL3CFGR", "PLL3SRC"));
  CHECK(f.field("RCC", "RCC_PLL3CFGR", "PLL3SRC") == 3);
  write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | 2u * bit_of("RCC_PLL1CFGR", "PLL1SRC"));
  CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1SRC") == 1);
}

TEST_CASE("a write to RCC_PLL1CFGR that only forces the SYSCLK enable raises no output check")
{
  for(auto const strict : {false, true})
  {
    CAPTURE(strict);
    auto                          f = idle_fixture(strict_options(strict));
    std::vector<core::log_record> logged;
    auto const                    sink =
        f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    set_range(f, 3);
    configure_pll(f, 1, 32, {1, 1, 6}, 0);
    write(f, "RCC_CR", peek(f, "RCC_CR") | bit_of("RCC_CR", "PLL1ON"));
    idle_until(f, std::chrono::microseconds{150});
    REQUIRE(f.field("RCC", "RCC_CR", "PLL1RDY") == 1);
    write(f, "RCC_CFGR1", 3u * bit_of("RCC_CFGR1", "SW"));
    REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 3);
    REQUIRE(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 0);
    auto const before = logged.size();
    CHECK_NOTHROW(
        write(f, "RCC_PLL1CFGR", peek(f, "RCC_PLL1CFGR") | bit_of("RCC_PLL1CFGR", "PLL1FRACEN")));
    CHECK(f.field("RCC", "RCC_PLL1CFGR", "PLL1REN") == 1);
    CHECK(messages_with(logged, "reserved divider") == 0);
    CHECK(logged.size() == before);
  }
}
