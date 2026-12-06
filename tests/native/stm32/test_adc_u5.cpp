#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/stm32/analog.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/gpio.hpp>
#include <popcorn/periph/stm32/supply.hpp>

#include <doctest/doctest.h>
#include <reflex/serde/bson.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <ranges>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::no_reset;
using popcorn::testing::no_reset_t;
using popcorn::testing::stm32_fixture;
using popcorn::testing::sym;
using popcorn::testing::u575;

constexpr std::uint32_t aden         = 1u << 0;
constexpr std::uint32_t addis        = 1u << 1;
constexpr std::uint32_t adstart      = 1u << 2;
constexpr std::uint32_t jadstart     = 1u << 3;
constexpr std::uint32_t adstp        = 1u << 4;
constexpr std::uint32_t advregen     = 1u << 28;
constexpr std::uint32_t deeppwd      = 1u << 29;
constexpr std::uint32_t adcal        = 1u << 31;
constexpr std::uint32_t vrefen       = 1u << 22;
constexpr std::uint32_t vsensesel    = 1u << 23;
constexpr std::uint32_t cont         = 1u << 13;
constexpr std::uint32_t vrefint_cal  = 6635;
constexpr std::uint32_t ts_cal1      = 4107;
constexpr std::uint64_t ns           = 1'000;
constexpr std::uint64_t us           = 1'000'000;
constexpr std::uint32_t all_channels = 0xF'FFFF;

auto options_with(
    stm32::supply_options            supply,
    popcorn::part_description const& description,
    bool                             strict,
    double                           cpi = 1.0) -> core::machine_options
{
  stm32::board board{};
  board.supply               = supply;
  auto options               = popcorn::testing::stm32_options();
  options.cpi                = cpi;
  options.models             = stm32::factories(board, description);
  options.strict_peripherals = strict;
  return options;
}

struct adc_fixture : stm32_fixture
{
  explicit adc_fixture(
      popcorn::part_description const& description = u575(),
      stm32::supply_options            supply      = {},
      bool                             clocked     = true,
      bool                             strict      = false,
      double                           cpi         = 1.0)
      : stm32_fixture{description, "rcc_ll", options_with(supply, description, strict, cpi)}
  {
    set("pc", sym("rcc_ll", "idle"));
    if(clocked)
    {
      hsi16();
      put("RCC", "RCC_AHB2ENR1", "ADC12EN", 1);
    }
    write("ADC1", "ADC_PCSEL", all_channels);
  }

  explicit adc_fixture(no_reset_t, popcorn::part_description const& description = u575())
      : stm32_fixture{no_reset, description, "rcc_ll", options_with({}, description, false)}
  {}

  [[nodiscard]] auto at(std::string_view peripheral, std::string_view reg) const -> popcorn::address
  {
    auto const& desc  = target->peripheral(peripheral).description();
    auto const  found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    return desc.base + found->offset;
  }

  void write(std::string_view peripheral, std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(target->mem().write(at(peripheral, reg), 4, value).has_value());
  }

  void
      put(std::string_view peripheral,
          std::string_view reg,
          std::string_view name,
          std::uint32_t    value) const
  {
    auto const& desc  = target->peripheral(peripheral).description();
    auto const  found = popcorn::find_register(desc, reg);
    auto const  bits  = std::ranges::find(found->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != found->fields.end());
    auto const mask    = ((std::uint64_t{1} << bits->width) - 1u) << bits->lsb;
    auto const address = at(peripheral, reg);
    auto const old     = target->mem().read(address, 4);
    REQUIRE(old.has_value());
    write(
        peripheral, reg,
        static_cast<std::uint32_t>((*old & ~mask) | ((std::uint64_t{value} << bits->lsb) & mask)));
  }

  [[nodiscard]] auto read(std::string_view reg) const -> std::uint32_t
  {
    auto const value = target->mem().read(at("ADC1", reg), 4);
    REQUIRE(value.has_value());
    return *value;
  }

  [[nodiscard]] auto cpu_read(std::string_view reg) const -> std::uint32_t
  {
    auto&      regs  = target->peripheral("ADC1");
    auto const at    = at_offset(reg);
    auto const value = target->model("ADC1")->on_read(
        regs, at, 4, {.pc = 0, .now = icount{0}, .by = popcorn::initiator::cpu});
    REQUIRE(value.has_value());
    return *value;
  }

  [[nodiscard]] auto at_offset(std::string_view reg) const -> std::uint32_t
  {
    auto const& desc  = target->peripheral("ADC1").description();
    auto const  found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    return found->offset;
  }

  [[nodiscard]] auto isr(std::string_view name) const -> std::uint32_t
  {
    return field("ADC1", "ADC_ISR", name);
  }

  [[nodiscard]] auto cr(std::string_view name) const -> std::uint32_t
  {
    return field("ADC1", "ADC_CR", name);
  }

  [[nodiscard]] auto port() const -> stm32::analog_port&
  {
    auto* const found = model_of<stm32::analog_port>("ADC1");
    REQUIRE(found != nullptr);
    return *found;
  }

  [[nodiscard]] auto now() const -> std::uint64_t
  {
    return target->virtual_clock().time().ps;
  }

  void run_until(std::uint64_t ps) const
  {
    REQUIRE(
        run_to_stop({.max_instructions = icount{1'000'000'000}, .until_time = vtime{ps}}).reason
        == stop_reason::time);
  }

  void settle() const
  {
    run_until(now() + 60 * us);
  }

  void hsi16() const
  {
    put("RCC", "RCC_CR", "HSION", 1);
    run_until(now() + 200 * us);
    REQUIRE(field("RCC", "RCC_CR", "HSIRDY") == 1);
    put("RCC", "RCC_CCIPR3", "ADCDACSEL", 4);
  }

  void pll2_at_72_mhz() const
  {
    write("RCC", "RCC_PLL2DIVR", (8u << 0) | (1u << 9) | (1u << 16) | (1u << 24));
    write("RCC", "RCC_PLL2CFGR", (2u << 0) | (3u << 2) | (1u << 18));
    put("RCC", "RCC_CR", "PLL2ON", 1);
    run_until(now() + 200 * us);
    REQUIRE(field("RCC", "RCC_CR", "PLL2RDY") == 1);
    put("RCC", "RCC_CCIPR3", "ADCDACSEL", 2);
  }

  void enable() const
  {
    write("ADC1", "ADC_CR", advregen);
    write("ADC1", "ADC_CR", advregen | aden);
  }

  void start(std::uint32_t channel) const
  {
    write("ADC1", "ADC_SQR1", channel << 6);
    write("ADC1", "ADC_CR", advregen | aden | adstart);
  }

  [[nodiscard]] auto convert(std::uint32_t channel) const -> std::uint32_t
  {
    write("ADC1", "ADC_SQR1", channel << 6);
    write("ADC1", "ADC_CR", advregen | adstart);
    settle();
    return cpu_read("ADC_DR");
  }
};

auto recorder(adc_fixture const& f, std::vector<core::log_record>& logged)
{
  return f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
}

auto clock_warnings(std::vector<core::log_record> const& logged) -> std::vector<core::log_record>
{
  std::vector<core::log_record> out;
  std::ranges::copy_if(logged, std::back_inserter(out), [](core::log_record const& record) {
    return record.message.contains("ADC clock");
  });
  return out;
}

struct old_adc_state
{};
}

TEST_CASE("ADC1 serves ADC_CR and ADC_DR, ADC12 serves ADC12_CCR")
{
  adc_fixture const f;
  REQUIRE(f.target->model("ADC1") != nullptr);
  REQUIRE(f.target->model("ADC12") != nullptr);
  CHECK(f.target->model("ADC4") != f.target->model("ADC1"));
  CHECK(f.read("ADC_CR") == deeppwd);
}

TEST_CASE("LDORDY follows ADVREGEN out of deep power-down")
{
  adc_fixture const f;
  f.write("ADC1", "ADC_CR", deeppwd | advregen);
  CHECK(f.isr("LDORDY") == 0);
  f.write("ADC1", "ADC_CR", advregen);
  CHECK(f.isr("LDORDY") == 1);
  f.write("ADC1", "ADC_CR", 0);
  CHECK(f.isr("LDORDY") == 0);
}

TEST_CASE("DEEPPWD clears ADVREGEN and with it LDORDY")
{
  adc_fixture const f;
  f.write("ADC1", "ADC_CR", advregen);
  REQUIRE(f.isr("LDORDY") == 1);
  f.write("ADC1", "ADC_CR", advregen | deeppwd);
  CHECK(f.cr("ADVREGEN") == 0);
  CHECK(f.cr("DEEPPWD") == 1);
  CHECK(f.isr("LDORDY") == 0);
}

TEST_CASE("ADCAL reads 0 right after it is written")
{
  adc_fixture const f;
  f.write("ADC1", "ADC_CR", advregen);
  f.write("ADC1", "ADC_CR", advregen | adcal);
  CHECK(f.cr("ADCAL") == 0);
  CHECK(f.cr("ADVREGEN") == 1);
}

TEST_CASE("ADEN sets ADRDY once the regulator is ready, not before")
{
  adc_fixture const f;
  f.write("ADC1", "ADC_CR", aden);
  CHECK(f.isr("ADRDY") == 0);
  f.write("ADC1", "ADC_CR", addis);
  f.enable();
  CHECK(f.isr("ADRDY") == 1);
  CHECK(f.cr("ADEN") == 1);
}

TEST_CASE("ADRDY sets on the ADEN edge only, a later ADC_CR write leaves it cleared")
{
  adc_fixture const f;
  f.enable();
  REQUIRE(f.isr("ADRDY") == 1);
  f.write("ADC1", "ADC_ISR", 1u);
  REQUIRE(f.isr("ADRDY") == 0);
  f.write("ADC1", "ADC_CR", advregen | aden);
  CHECK(f.isr("ADRDY") == 0);
}

TEST_CASE("a write of 0 to a set-only ADC_CR bit leaves it, ADDIS clears ADEN")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CR", advregen);
  CHECK(f.cr("ADEN") == 1);
  f.write("ADC1", "ADC_CR", advregen | addis);
  CHECK(f.cr("ADEN") == 0);
  CHECK(f.cr("ADDIS") == 0);
  CHECK(f.cr("ADVREGEN") == 1);
}

TEST_CASE("VREFINT and the temperature sensor read their factory codes once connected")
{
  adc_fixture const f;
  f.enable();
  CHECK(f.convert(0) == 0);
  CHECK(f.convert(19) == 0);
  f.write("ADC12", "ADC12_CCR", vrefen);
  CHECK(f.convert(0) == vrefint_cal);
  CHECK(f.convert(19) == 0);
  f.write("ADC12", "ADC12_CCR", vrefen | vsensesel);
  CHECK(f.convert(19) == ts_cal1);
  CHECK(f.convert(5) == 0);
  CHECK(f.convert(18) == 0);
}

TEST_CASE("an ADC2 beside ADC1 reads VREFINT on 0, the sensor on 19 and its input on 5")
{
  auto       description = u575();
  auto const adc1        = std::ranges::find(
      description.peripherals, std::string_view{"ADC1"}, &popcorn::peripheral_desc::name);
  REQUIRE(adc1 != description.peripherals.end());
  auto adc2 = *adc1;
  adc2.name = "ADC2";
  adc2.base = 0x4202'8100;
  description.irqs.push_back(
      popcorn::irq_desc{.number = adc2.irqs.front().number, .name = "ADC2_IRQn"});
  description.peripherals.push_back(std::move(adc2));
  adc_fixture const f{description};
  auto* const       port = f.model_of<stm32::analog_port>("ADC2");
  REQUIRE(port != nullptr);
  auto const convert = [&](std::uint32_t channel) {
    f.write("ADC2", "ADC_PCSEL", all_channels);
    f.write("ADC2", "ADC_SQR1", channel << 6);
    f.write("ADC2", "ADC_CR", advregen);
    f.write("ADC2", "ADC_CR", advregen | aden);
    f.write("ADC2", "ADC_CR", advregen | aden | adstart);
    f.settle();
    REQUIRE(f.field("ADC2", "ADC_ISR", "EOC") == 1);
    auto& regs  = f.target->peripheral("ADC2");
    auto  value = f.target->model("ADC2")->on_read(
        regs, popcorn::find_register(regs.description(), "ADC_DR")->offset, 4,
        {.pc = 0, .now = icount{0}, .by = popcorn::initiator::cpu});
    REQUIRE(value.has_value());
    return *value;
  };
  f.write("ADC12", "ADC12_CCR", vrefen | vsensesel);
  CHECK(convert(0) == vrefint_cal);
  CHECK(convert(19) == ts_cal1);
  port->drive(5, 1'500'000);
  CHECK(convert(5) == 8192);
  CHECK(f.port().input(5) == 1'500'000);
}

TEST_CASE("a conversion sets EOC and EOS and clears ADSTART at its end, reading ADC_DR clears EOC")
{
  adc_fixture const f;
  f.write("ADC12", "ADC12_CCR", vrefen);
  f.enable();
  f.write("ADC1", "ADC_CR", advregen | adstart);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.cr("ADSTART") == 1);
  f.settle();
  CHECK(f.isr("EOC") == 1);
  CHECK(f.isr("EOS") == 1);
  CHECK(f.cr("ADSTART") == 0);
  CHECK(f.read("ADC_DR") == vrefint_cal);
  CHECK(f.isr("EOC") == 1);
  CHECK(f.cpu_read("ADC_DR") == vrefint_cal);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.isr("EOS") == 1);
}

TEST_CASE(
    "an ADSTART write with ADEN 0 or ADDIS 1 is ignored and logs once, a model_error when "
    "strict")
{
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.write("ADC12", "ADC12_CCR", vrefen);
    f.write("ADC1", "ADC_CR", advregen | adstart);
    CHECK(f.cr("ADSTART") == 0);
    f.write("ADC1", "ADC_CR", advregen | aden | adstart);
    CHECK(f.cr("ADSTART") == 0);
    CHECK(f.cr("ADEN") == 1);
    f.settle();
    CHECK(f.isr("EOC") == 0);
    CHECK(f.read("ADC_DR") == 0);
    f.write("ADC1", "ADC_CR", advregen | aden | addis | adstart);
    CHECK(f.cr("ADSTART") == 0);
    CHECK(f.cr("ADEN") == 0);
    REQUIRE(logged.size() == 1);
    CHECK(logged[0].reg == "ADC_CR");
    CHECK(logged[0].message.contains("ADSTART"));
    f.enable();
    f.write("ADC1", "ADC_CR", advregen | aden | adstart);
    CHECK(f.cr("ADSTART") == 1);
    f.settle();
    CHECK(f.isr("EOC") == 1);
    CHECK(f.read("ADC_DR") == vrefint_cal);
    CHECK(logged.size() == 1);
  }
  adc_fixture const f{u575(), {}, true, true};
  CHECK_THROWS_AS(
      static_cast<void>(f.target->mem().write(f.at("ADC1", "ADC_CR"), 4, advregen | adstart)),
      popcorn::model_error);
  CHECK(f.cr("ADSTART") == 0);
}

TEST_CASE("ADSTP clears ADSTART and itself")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_SMPR1", 7u);
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  REQUIRE(f.cr("ADSTART") == 1);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  CHECK(f.cr("ADSTP") == 0);
  CHECK(f.cr("ADSTART") == 0);
  CHECK(f.cr("ADEN") == 1);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  CHECK(f.cr("ADSTP") == 0);
  CHECK(f.cr("ADSTART") == 0);
  CHECK(f.cr("ADEN") == 1);
}

TEST_CASE("RES drops two bits of the 14-bit code per step")
{
  adc_fixture const f;
  f.write("ADC12", "ADC12_CCR", vrefen);
  f.enable();
  for(std::uint32_t res = 0; res < 4; ++res)
  {
    CAPTURE(res);
    f.write("ADC1", "ADC_CFGR1", res << 2);
    CHECK(f.convert(0) == vrefint_cal >> (2 * res));
  }
}

TEST_CASE("JADSTART logs one warning and clears, continuous mode logs none")
{
  adc_fixture const             f;
  std::vector<core::log_record> logged;
  auto const                    sink = recorder(f, logged);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", cont);
  CHECK(f.convert(0) == 0);
  CHECK(f.convert(0) == 0);
  f.write("ADC1", "ADC_CR", advregen | aden | jadstart);
  f.write("ADC1", "ADC_CR", advregen | aden | jadstart);
  CHECK(f.cr("JADSTART") == 0);
  REQUIRE(logged.size() == 1);
  CHECK(logged[0].reg == "ADC_CR");
  CHECK(logged[0].message.contains("JADSTART"));
}

TEST_CASE("CONT, DISCEN and SQR1.L log nothing, SQ1 converts first")
{
  struct setting
  {
    std::string_view reg;
    std::uint32_t    value;
  };
  for(auto const [reg, value] : {
          setting{"ADC_CFGR1", cont    },
          setting{"ADC_CFGR1", 1u << 16},
          setting{"ADC_SQR1",  1u      },
  })
  {
    CAPTURE(reg);
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.write("ADC12", "ADC12_CCR", vrefen);
    f.enable();
    f.write("ADC1", reg, value);
    f.write("ADC1", "ADC_CR", advregen | adstart);
    f.settle();
    CHECK(f.read("ADC_DR") == vrefint_cal);
    CHECK(logged.empty());
  }
}

TEST_CASE("a machine reset puts ADC1 back in deep power-down with the regulator off")
{
  adc_fixture const f;
  f.enable();
  f.target->reset();
  CHECK(f.read("ADC_CR") == deeppwd);
  CHECK(f.isr("LDORDY") == 0);
  CHECK(f.isr("ADRDY") == 0);
}

TEST_CASE("without the factory words a machine builds, converting VREFINT is a config_error")
{
  auto description = u575();
  for(auto& region : description.regions)
  {
    if(region.content)
    {
      std::erase_if(*region.content, [&](popcorn::region_content const& piece) {
        return region.start + piece.offset == 0x0BFA'07A5
            or region.start + piece.offset == 0x0BFA'0710;
      });
    }
  }
  adc_fixture const f{description};
  f.enable();
  CHECK(f.convert(0) == 0);
  CHECK(f.convert(5) == 0);
  f.write("ADC12", "ADC12_CCR", vrefen | vsensesel);
  auto const start = [&] {
    static_cast<void>(f.target->mem().write(f.at("ADC1", "ADC_CR"), 4, advregen | adstart));
  };
  f.write("ADC1", "ADC_SQR1", 0u);
  CHECK_THROWS_AS(start(), popcorn::config_error);
  f.write("ADC1", "ADC_SQR1", 19u << 6);
  CHECK_THROWS_AS(start(), popcorn::config_error);
}

TEST_CASE("an external channel reads its input as V x 16384 / VDDA, floored and saturated")
{
  adc_fixture const f{u575(), {.vdda_mv = 3300}};
  CHECK(f.port().vdda_mv() == 3300);
  f.enable();
  CHECK(f.convert(5) == 0);
  f.port().drive(5, 1'650'000);
  CHECK(f.port().input(5) == 1'650'000);
  CHECK(f.convert(5) == 8192);
  f.write("ADC1", "ADC_CFGR1", 1u << 2);
  CHECK(f.convert(5) == 2048);
  f.write("ADC1", "ADC_CFGR1", 0);
  f.port().drive(5, 3'400'000);
  CHECK(f.convert(5) == 16383);
  f.port().drive(5, 0);
  CHECK(f.convert(5) == 0);
  f.port().drive(17, 1'000'000);
  CHECK(f.convert(17) == 4964);
  CHECK(f.convert(1) == 0);
}

TEST_CASE("only external channels 1 to 17 take an input")
{
  adc_fixture const f;
  for(std::uint8_t const channel : {0, 18, 19, 20})
  {
    CAPTURE(channel);
    CHECK_THROWS_AS(f.port().drive(channel, 1), popcorn::config_error);
    CHECK_THROWS_AS(static_cast<void>(f.port().input(channel)), popcorn::config_error);
  }
}

TEST_CASE("VDDA scales the factory codes of VREFINT and the temperature sensor")
{
  adc_fixture const f{u575(), {.vdda_mv = 3300}};
  f.write("ADC12", "ADC12_CCR", vrefen | vsensesel);
  f.enable();
  CHECK(f.convert(0) == 6031);
  CHECK(f.convert(19) == 3733);
}

TEST_CASE("a conversion ends N x (SMP + TSAR) ADC clock cycles after ADSTART")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  SUBCASE("814 cycles at 14 bits, 831 cycles at 16 MHz")
  {
    f.write("ADC1", "ADC_SMPR1", 7u << 15);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 51'937'500 - us);
    CHECK(f.isr("EOC") == 0);
    CHECK(f.read("ADC_DR") == 0);
    f.run_until(start + 51'937'500);
    CHECK(f.isr("EOC") == 1);
    CHECK(f.read("ADC_DR") == 5461);
  }
  SUBCASE("8x oversampling, 36 cycles at 12 bits, 408 cycles")
  {
    f.write("ADC1", "ADC_SMPR1", 4u << 15);
    f.write("ADC1", "ADC_CFGR1", 1u << 2);
    f.write("ADC1", "ADC_CFGR2", (7u << 16) | (3u << 5) | 1u);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 25'500'000 - us);
    CHECK(f.isr("EOC") == 0);
    f.run_until(start + 25'500'000);
    CHECK(f.isr("EOC") == 1);
    CHECK(f.read("ADC_DR") == 5461 >> 2);
  }
  SUBCASE("SMP 2 is 12 cycles, 29 cycles at 14 bits")
  {
    f.write("ADC1", "ADC_SMPR1", 2u << 15);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 29 * 62'500 - us);
    CHECK(f.isr("EOC") == 0);
    f.run_until(start + 29 * 62'500);
    CHECK(f.isr("EOC") == 1);
  }
  SUBCASE("SMP 6 is 391 cycles, 408 cycles at 14 bits")
  {
    f.write("ADC1", "ADC_SMPR1", 6u << 15);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 408 * 62'500 - us);
    CHECK(f.isr("EOC") == 0);
    f.run_until(start + 408 * 62'500);
    CHECK(f.isr("EOC") == 1);
  }
  SUBCASE("PRESC divides the ADC clock by 16")
  {
    f.write("ADC12", "ADC12_CCR", 7u << 18);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 16 * 1'375'000 - us);
    CHECK(f.isr("EOC") == 0);
    f.run_until(start + 16 * 1'375'000);
    CHECK(f.isr("EOC") == 1);
  }
}

TEST_CASE("the oversampler sums N codes and shifts the sum right, rounding to nearest")
{
  adc_fixture const f;
  f.enable();
  f.port().drive(5, 1'000'000);
  f.write("ADC1", "ADC_CFGR2", (7u << 16) | (3u << 5) | 1u);
  CHECK(f.convert(5) == 5461);
  f.write("ADC1", "ADC_CFGR2", (7u << 16) | 1u);
  CHECK(f.convert(5) == 8 * 5461);
  f.port().drive(5, 550);
  f.write("ADC1", "ADC_CFGR2", 1u);
  CHECK(f.convert(5) == 3);
  f.write("ADC1", "ADC_CFGR2", (1u << 16) | (1u << 5) | 1u);
  CHECK(f.convert(5) == 3);
  f.port().drive(5, 200);
  f.write("ADC1", "ADC_CFGR2", (2u << 16) | (1u << 5) | 1u);
  CHECK(f.convert(5) == 2);
}

TEST_CASE("ADSTP or ADDIS during a conversion drops it")
{
  for(auto const abort : {advregen | aden | adstp, advregen | addis})
  {
    CAPTURE(abort);
    adc_fixture const f;
    f.port().drive(5, 1'000'000);
    f.enable();
    f.write("ADC1", "ADC_SMPR1", 7u << 15);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 10 * us);
    f.write("ADC1", "ADC_CR", abort);
    CHECK(f.cr("ADSTART") == 0);
    f.run_until(start + 200 * us);
    CHECK(f.isr("EOC") == 0);
    CHECK(f.read("ADC_DR") == 0);
  }
}

TEST_CASE("without a kernel clock a conversion waits for one, logged once")
{
  adc_fixture const             f{u575(), {}, false};
  std::vector<core::log_record> logged;
  auto const                    sink = recorder(f, logged);
  f.hsi16();
  f.port().drive(5, 1'000'000);
  f.enable();
  f.start(5);
  f.run_until(f.now() + 200 * us);
  CHECK(f.isr("EOC") == 0);
  REQUIRE(logged.size() == 1);
  CHECK(logged[0].kind == core::log_kind::model_warning);
  CHECK(logged[0].peripheral == "ADC1");
  CHECK(logged[0].message.contains("no ADC kernel clock"));
  f.put("RCC", "RCC_AHB2ENR1", "ADC12EN", 1);
  auto const clocked = f.now();
  f.run_until(clocked + 1'375'000 - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(clocked + 1'375'000);
  CHECK(f.isr("EOC") == 1);
  CHECK(f.read("ADC_DR") == 5461);
  CHECK(logged.size() == 1);
}

TEST_CASE("a snapshot mid-conversion ends it at the same time with the same code")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_SMPR1", 7u << 15);
  auto const start = f.now();
  f.start(5);
  f.run_until(start + 20 * us);
  auto const saved = f.target->snapshot();
  f.port().drive(5, 2'000'000);
  f.run_until(start + 51'937'500);
  REQUIRE(f.isr("EOC") == 1);
  CHECK(f.read("ADC_DR") == 10922);

  auto const check = [&](adc_fixture const& g) {
    CHECK(g.port().input(5) == 1'000'000);
    CHECK(g.isr("EOC") == 0);
    g.run_until(start + 51'937'500 - us);
    CHECK(g.isr("EOC") == 0);
    g.run_until(start + 51'937'500);
    CHECK(g.isr("EOC") == 1);
    CHECK(g.read("ADC_DR") == 5461);
  };
  f.target->restore(saved);
  check(f);
  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  check(other);
}

TEST_CASE("the driven input is board state: a reset keeps it and drops the conversion")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_SMPR1", 7u << 15);
  f.start(5);
  f.run_until(f.now() + 10 * us);
  f.target->reset();
  f.set("pc", sym("rcc_ll", "idle"));
  CHECK(f.port().input(5) == 1'000'000);
  f.run_until(f.now() + 200 * us);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.read("ADC_DR") == 0);
}

TEST_CASE("each ADEN edge with the ADC clock outside 5 to 55 MHz logs a warning")
{
  SUBCASE("72 MHz, once per ADEN edge")
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.pll2_at_72_mhz();
    f.enable();
    auto warned = clock_warnings(logged);
    REQUIRE(warned.size() == 1);
    CHECK(warned[0].kind == core::log_kind::model_warning);
    CHECK(warned[0].peripheral == "ADC1");
    CHECK(warned[0].message.contains("72000000 Hz"));
    f.write("ADC1", "ADC_CR", advregen | aden);
    CHECK(clock_warnings(logged).size() == 1);
    f.write("ADC1", "ADC_CR", advregen | addis);
    f.enable();
    CHECK(clock_warnings(logged).size() == 2);
    f.port().drive(5, 1'000'000);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 22 * 1'000'000 / 72 + 1);
    CHECK(f.isr("EOC") == 1);
  }
  SUBCASE("72 MHz divided by 2, 16 MHz: none")
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.enable();
    f.write("ADC1", "ADC_CR", advregen | addis);
    f.pll2_at_72_mhz();
    f.write("ADC12", "ADC12_CCR", 1u << 18);
    f.enable();
    CHECK(clock_warnings(logged).empty());
  }
  SUBCASE("4 MHz HCLK: below 5 MHz")
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.put("RCC", "RCC_CCIPR3", "ADCDACSEL", 0);
    f.enable();
    auto const warned = clock_warnings(logged);
    REQUIRE(warned.size() == 1);
    CHECK(warned[0].message.contains("4000000 Hz"));
  }
  SUBCASE("no kernel clock: no range warning")
  {
    adc_fixture const             f{u575(), {}, false};
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.enable();
    CHECK(logged.empty());
  }
}

TEST_CASE("LSHIFT, gain compensation and a matching offset each log one warning")
{
  adc_fixture const             f;
  std::vector<core::log_record> logged;
  auto const                    sink = recorder(f, logged);
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_OFR1", (6u << 27) | 100u);
  CHECK(f.convert(5) == 5461);
  CHECK(logged.empty());
  f.write("ADC1", "ADC_OFR1", (5u << 27) | 100u);
  f.write("ADC1", "ADC_CFGR2", 1u << 28);
  f.write("ADC1", "ADC_GCOMP", 1u << 31);
  CHECK(f.convert(5) == 5461);
  CHECK(f.convert(5) == 5461);
  REQUIRE(logged.size() == 3);
  CHECK(logged[0].reg == "ADC_CFGR2");
  CHECK(logged[1].reg == "ADC_GCOMP");
  CHECK(logged[2].reg == "ADC_OFR1");
}

TEST_CASE("BULB, SMPTRIG, TROVS and the DIFSEL bit of a converted channel each log once on the U5")
{
  constexpr std::uint32_t trovs   = 1u << 9;
  constexpr std::uint32_t bulb    = 1u << 13;
  constexpr std::uint32_t smptrig = 1u << 15;
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.port().drive(5, 1'000'000);
    f.enable();
    f.write("ADC1", "ADC_DIFSEL", 1u << 6);
    CHECK(f.convert(5) == 5461);
    CHECK(logged.empty());
    f.write("ADC1", "ADC_CFGR2", bulb | smptrig | trovs);
    f.write("ADC1", "ADC_DIFSEL", 1u << 5);
    CHECK(f.convert(5) == 5461);
    CHECK(f.convert(5) == 5461);
    REQUIRE(logged.size() == 4);
    CHECK(logged[0].message.contains("BULB"));
    CHECK(logged[1].message.contains("SMPTRIG"));
    CHECK(logged[2].message.contains("TROVS"));
    CHECK(logged[3].reg == "ADC_DIFSEL");
  }
  struct setting
  {
    std::string_view reg;
    std::uint32_t    value;
  };
  for(auto const [name, value] : {
          setting{"ADC_CFGR2",  bulb   },
          setting{"ADC_CFGR2",  smptrig},
          setting{"ADC_CFGR2",  trovs  },
          setting{"ADC_DIFSEL", 1u << 5},
  })
  {
    CAPTURE(value);
    adc_fixture const f{u575(), {}, true, true};
    f.enable();
    f.write("ADC1", name, value);
    f.write("ADC1", "ADC_SQR1", 5u << 6);
    CHECK_THROWS_AS(
        static_cast<void>(
            f.target->mem().write(f.at("ADC1", "ADC_CR"), 4, advregen | aden | adstart)),
        popcorn::model_error);
  }
}

namespace
{
constexpr std::uint64_t slow_cycle_ps = 16 * us;
constexpr std::uint64_t slow_sample   = 22 * slow_cycle_ps;
constexpr std::uint64_t slow_window   = 5 * slow_cycle_ps;
constexpr std::uint32_t one_volt      = 5461;
constexpr std::uint32_t two_volts     = 10922;

auto slow_oversampling(adc_fixture const& f) -> std::uint64_t
{
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC12", "ADC12_CCR", 11u << 18);
  f.write("ADC1", "ADC_CFGR2", (7u << 16) | 1u);
  auto const start = f.now();
  f.start(5);
  return start;
}
}

TEST_CASE("each sample holds the input at the end of its own sampling window")
{
  SUBCASE("a drive between held samples 3 and 4 mixes 4 old and 4 new codes")
  {
    adc_fixture const f;
    auto const        start = slow_oversampling(f);
    f.run_until(start + 3 * slow_sample + slow_window + 50 * us);
    f.port().drive(5, 2'000'000);
    f.run_until(start + 8 * slow_sample - us);
    CHECK(f.isr("EOC") == 0);
    f.run_until(start + 8 * slow_sample);
    REQUIRE(f.isr("EOC") == 1);
    CHECK(f.read("ADC_DR") == 4 * one_volt + 4 * two_volts);
  }
  SUBCASE("a drive inside the sampling window of sample 3 counts for it")
  {
    adc_fixture const f;
    auto const        start = slow_oversampling(f);
    f.run_until(start + 3 * slow_sample + slow_window / 2);
    f.port().drive(5, 2'000'000);
    f.run_until(start + 8 * slow_sample);
    REQUIRE(f.isr("EOC") == 1);
    CHECK(f.read("ADC_DR") == 3 * one_volt + 5 * two_volts);
  }
}

TEST_CASE(
    "a board or chip drive of PA0 through GPIOA between held samples 3 and 4 mixes 4 old and 4 "
    "new codes, the EOC due at the eighth sample")
{
  for(auto const chip : {false, true})
  {
    CAPTURE(chip);
    adc_fixture const f;
    auto const        start = slow_oversampling(f);
    auto* const       gpioa = f.model_of<stm32::gpio_port>("GPIOA");
    REQUIRE(gpioa != nullptr);
    CHECK(gpioa->analog_drive(0) == std::optional<std::uint32_t>{1'000'000});
    f.run_until(start + 3 * slow_sample + slow_window + 50 * us);
    if(chip)
    {
      gpioa->drive_chip_analog(0, 2'000'000);
    }
    else
    {
      gpioa->drive_analog(0, 2'000'000);
    }
    auto const& units = f.target->description().peripherals;
    auto const  owner = static_cast<std::uint32_t>(
        std::ranges::find(units, std::string_view{"ADC1"}, &popcorn::peripheral_desc::name)
        - units.begin());
    auto const pending = f.target->snapshot().data().events.pending;
    CHECK(std::ranges::any_of(pending, [&](auto const& event) {
      return event.id.owner == owner and event.due_ps == start + 8 * slow_sample;
    }));
    f.run_until(start + 8 * slow_sample);
    REQUIRE(f.isr("EOC") == 1);
    CHECK(f.read("ADC_DR") == 4 * one_volt + 4 * two_volts);
  }
}

TEST_CASE("a snapshot keeps the samples held before it")
{
  adc_fixture const f;
  auto const        start = slow_oversampling(f);
  f.run_until(start + 3 * slow_sample + slow_window + 50 * us);
  f.port().drive(5, 2'000'000);
  auto const saved = f.target->snapshot();
  f.port().drive(5, 0);
  f.run_until(start + 8 * slow_sample);
  REQUIRE(f.isr("EOC") == 1);
  CHECK(f.read("ADC_DR") == 4 * one_volt);

  auto const check = [&](adc_fixture const& g) {
    CHECK(g.port().input(5) == 2'000'000);
    g.run_until(start + 8 * slow_sample);
    REQUIRE(g.isr("EOC") == 1);
    CHECK(g.read("ADC_DR") == 4 * one_volt + 4 * two_volts);
  };
  f.target->restore(saved);
  check(f);
  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  check(other);
}

TEST_CASE(
    "a snapshot restored into a machine never reset converts the pad level, a GPIOA drive "
    "between held samples 3 and 4 mixes 4 old and 4 new codes, the EOC due at the eighth sample")
{
  adc_fixture const f;
  auto const        start = slow_oversampling(f);
  f.run_until(start + 2 * slow_sample);
  auto const        saved = f.target->snapshot();
  adc_fixture const fresh{no_reset};
  fresh.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  auto* const gpioa = fresh.model_of<stm32::gpio_port>("GPIOA");
  REQUIRE(gpioa != nullptr);
  CHECK(gpioa->analog_drive(0) == std::optional<std::uint32_t>{1'000'000});
  fresh.run_until(start + 3 * slow_sample + slow_window + 50 * us);
  gpioa->drive_analog(0, 2'000'000);
  auto const& units = fresh.target->description().peripherals;
  auto const  owner = static_cast<std::uint32_t>(
      std::ranges::find(units, std::string_view{"ADC1"}, &popcorn::peripheral_desc::name)
      - units.begin());
  auto const pending = fresh.target->snapshot().data().events.pending;
  CHECK(std::ranges::any_of(pending, [&](auto const& event) {
    return event.id.owner == owner and event.due_ps == start + 8 * slow_sample;
  }));
  fresh.run_until(start + 8 * slow_sample);
  REQUIRE(fresh.isr("EOC") == 1);
  CHECK(fresh.read("ADC_DR") == 4 * one_volt + 4 * two_volts);
}

TEST_CASE("a reserved PRESC divides by 256 and logs once, a model_error when strict")
{
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.enable();
    f.write("ADC12", "ADC12_CCR", 12u << 18);
    auto const start = f.now();
    f.start(5);
    f.run_until(start + 256 * 1'375'000 - us);
    CHECK(f.isr("EOC") == 0);
    f.run_until(start + 256 * 1'375'000);
    CHECK(f.isr("EOC") == 1);
    REQUIRE(logged.size() == 1);
    CHECK(logged[0].peripheral == "ADC12");
    CHECK(logged[0].reg == "ADC12_CCR");
    CHECK(logged[0].message.contains("reserved"));
    f.write("ADC12", "ADC12_CCR", 15u << 18);
    f.start(5);
    f.run_until(f.now() + 256 * 1'375'000);
    CHECK(logged.size() == 1);
  }
  adc_fixture const f{u575(), {}, true, true};
  f.enable();
  f.write("ADC12", "ADC12_CCR", 12u << 18);
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  CHECK_THROWS_AS(
      static_cast<void>(
          f.target->mem().write(f.at("ADC1", "ADC_CR"), 4, advregen | aden | adstart)),
      popcorn::model_error);
}

namespace
{
auto with_dual_field() -> popcorn::part_description
{
  auto description = u575();
  auto unit        = std::ranges::find(
      description.peripherals, std::string_view{"ADC12"}, &popcorn::peripheral_desc::name);
  REQUIRE(unit != description.peripherals.end());
  auto const* const named = popcorn::find_register(*unit, "ADC12_CCR");
  REQUIRE(named != nullptr);
  auto ccr = std::ranges::find(unit->registers, named->name, &popcorn::register_desc::name);
  REQUIRE(ccr != unit->registers.end());
  REQUIRE(
      not std::ranges::contains(ccr->fields, std::string_view{"DUAL"}, &popcorn::field_desc::name));
  ccr->fields.push_back({.name = "DUAL", .lsb = 0, .width = 5});
  return description;
}
}

TEST_CASE(
    "a part without the DUAL field builds and takes CCR writes, one with it logs a DUAL write once")
{
  {
    adc_fixture const f;
    CHECK_NOTHROW(f.write("ADC12", "ADC12_CCR", 6u));
  }
  auto const                    dual = with_dual_field();
  adc_fixture const             f{dual};
  std::vector<core::log_record> logged;
  auto const                    sink = recorder(f, logged);
  f.write("ADC12", "ADC12_CCR", 0u);
  CHECK(logged.empty());
  f.write("ADC12", "ADC12_CCR", 6u);
  f.write("ADC12", "ADC12_CCR", 1u);
  REQUIRE(logged.size() == 1);
  CHECK(logged[0].peripheral == "ADC12");
  CHECK(logged[0].message.contains("DUAL"));
  adc_fixture const strict{dual, {}, true, true};
  CHECK_THROWS_AS(
      static_cast<void>(strict.target->mem().write(strict.at("ADC12", "ADC12_CCR"), 4, 6u)),
      popcorn::model_error);
}

namespace
{
constexpr std::uint32_t    res12          = 1u << 2;
constexpr std::uint32_t    ovrmod         = 1u << 12;
constexpr std::uint32_t    discen         = 1u << 16;
constexpr std::uint32_t    dmngt_oneshot  = 1u;
constexpr std::uint32_t    dmngt_mdf      = 2u;
constexpr std::uint32_t    dmngt_circular = 3u;
constexpr std::uint32_t    eosmp          = 1u << 1;
constexpr std::uint32_t    ovr            = 1u << 4;
constexpr std::uint32_t    eosmpie        = 1u << 1;
constexpr std::uint32_t    eosie          = 1u << 3;
constexpr std::uint32_t    ovrie          = 1u << 4;
constexpr std::uint64_t    adc_cycle_ps   = 62'500;
constexpr std::uint32_t    adc1_irq       = 37;
constexpr std::uint32_t    dma_enable     = 1u << 0;
constexpr std::uint32_t    dma_suspend    = 1u << 2;
constexpr std::uint32_t    dma_word_copy  = 0x400A'0002;
constexpr std::uint32_t    self_link      = 0x3801'0000;
constexpr popcorn::address buffer         = 0x2001'1000;
constexpr popcorn::address node_0         = 0x2001'2000;
constexpr popcorn::address node_1         = 0x2001'2020;

constexpr std::array<std::uint32_t, 10> scan_channels{2, 3, 4, 5, 6, 14, 15, 16, 19, 0};
constexpr std::array<std::uint64_t, 10> scan_eoc_cycles{408,  816,  1224, 1888,  2296,
                                                        2704, 3112, 3520, 10152, 16784};

[[nodiscard]] constexpr auto scan_input_uv(std::uint32_t channel, std::uint32_t round = 0)
    -> std::uint32_t
{
  return channel * 100'000 + round * 10'000;
}

[[nodiscard]] constexpr auto scan_code(std::size_t rank, std::uint32_t round = 0) -> std::uint32_t
{
  auto const channel = scan_channels[rank];
  if(channel == 19)
  {
    return ts_cal1 >> 2;
  }
  if(channel == 0)
  {
    return vrefint_cal >> 2;
  }
  return static_cast<std::uint32_t>(
             std::uint64_t{scan_input_uv(channel, round)} * 16384 / 3'000'000)
      >> 2;
}

[[nodiscard]] constexpr auto scan_eoc(std::size_t rank) -> std::uint64_t
{
  return scan_eoc_cycles[rank] * adc_cycle_ps;
}

constexpr std::uint64_t scan_ps = 16784 * adc_cycle_ps;

void drive_scan_inputs(adc_fixture const& f, std::uint32_t round = 0)
{
  for(auto const channel : scan_channels)
  {
    if(channel >= 1 and channel <= 17)
    {
      f.port().drive(static_cast<std::uint8_t>(channel), scan_input_uv(channel, round));
    }
  }
}

void downstream_scan(adc_fixture const& f, std::uint32_t cfgr1)
{
  drive_scan_inputs(f);
  f.write("ADC12", "ADC12_CCR", vrefen | vsensesel);
  f.enable();
  f.write(
      "ADC1", "ADC_SMPR1",
      (7u << 0) | (4u << 6) | (4u << 9) | (4u << 12) | (5u << 15) | (4u << 18));
  f.write("ADC1", "ADC_SMPR2", (4u << 12) | (4u << 15) | (4u << 18) | (7u << 27));
  f.write("ADC1", "ADC_SQR1", 9u | (2u << 6) | (3u << 12) | (4u << 18) | (5u << 24));
  f.write("ADC1", "ADC_SQR2", 6u | (14u << 6) | (15u << 12) | (16u << 18) | (19u << 24));
  f.write("ADC1", "ADC_SQR3", 0u);
  f.write("ADC1", "ADC_CFGR1", res12 | cfgr1);
  f.write("ADC1", "ADC_CFGR2", (7u << 16) | (3u << 5) | 1u);
}

auto start_scan(adc_fixture const& f) -> std::uint64_t
{
  auto const start = f.now();
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  return start;
}

auto pending(adc_fixture const& f) -> bool
{
  auto const word = f.target->mem().read(0xe000'e200u + 4 * (adc1_irq / 32), 4);
  REQUIRE(word.has_value());
  return (*word >> (adc1_irq % 32) & 1u) != 0;
}

void unpend(adc_fixture const& f)
{
  REQUIRE(f.target->mem().write(0xe000'e280u + 4 * (adc1_irq / 32), 4, 1u << (adc1_irq % 32)));
}

auto buffer_words(adc_fixture const& f, std::size_t count) -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  for(std::size_t index = 0; index < count; ++index)
  {
    auto const word = f.target->mem().read(buffer + 4 * index, 4);
    REQUIRE(word.has_value());
    out.push_back(static_cast<std::uint32_t>(*word));
  }
  return out;
}

void downstream_dma(adc_fixture const& f)
{
  auto const source = static_cast<std::uint32_t>(f.at("ADC1", "ADC_DR"));
  auto const place  = [&](popcorn::address at, std::initializer_list<std::uint32_t> words) {
    for(auto const [index, word] : std::views::enumerate(words))
    {
      REQUIRE(f.target->mem().write(at + 4 * static_cast<std::uint32_t>(index), 4, word));
    }
  };
  place(
      node_0, {dma_word_copy, 0x8000'0000, 40, source, static_cast<std::uint32_t>(buffer),
               self_link | (node_1 & 0xfffcu)});
  place(node_1, {40, source, static_cast<std::uint32_t>(buffer), self_link | (node_1 & 0xfffcu)});
  f.write("GPDMA1", "GPDMA_C1TR1", dma_word_copy);
  f.write("GPDMA1", "GPDMA_C1TR2", 0x4000'0000);
  f.write("GPDMA1", "GPDMA_C1BR1", 0);
  f.write("GPDMA1", "GPDMA_C1LBAR", node_0 & 0xffff'0000u);
  f.write("GPDMA1", "GPDMA_C1LLR", 0xF801'0000 | (node_0 & 0xfffcu));
  f.write("GPDMA1", "GPDMA_C1CR", dma_enable);
}

void single_dma(adc_fixture const& f, std::uint32_t bytes, std::uint32_t control = dma_enable)
{
  f.write("GPDMA1", "GPDMA_C1TR1", dma_word_copy);
  f.write("GPDMA1", "GPDMA_C1TR2", 0);
  f.write("GPDMA1", "GPDMA_C1BR1", bytes);
  f.write("GPDMA1", "GPDMA_C1SAR", static_cast<std::uint32_t>(f.at("ADC1", "ADC_DR")));
  f.write("GPDMA1", "GPDMA_C1DAR", static_cast<std::uint32_t>(buffer));
  f.write("GPDMA1", "GPDMA_C1LLR", 0);
  f.write("GPDMA1", "GPDMA_C1CR", control);
}

auto dma_flag(adc_fixture const& f, std::string_view name) -> std::uint32_t
{
  return f.field("GPDMA1", "GPDMA_C1SR", name);
}

void clear_dma_flags(adc_fixture const& f)
{
  f.write("GPDMA1", "GPDMA_C1FCR", (1u << 8) | (1u << 9));
}

auto scan_codes(std::size_t first, std::size_t count, std::uint32_t round = 0)
    -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  for(std::size_t rank = first; rank < first + count; ++rank)
  {
    out.push_back(scan_code(rank % scan_channels.size(), round));
  }
  return out;
}

struct step03_adc_state
{
  std::array<std::uint32_t, 20> input_uv{};
  std::uint32_t                 generation{};
  std::uint64_t                 start_ps{};
  std::uint64_t                 clock_hz{};
  std::uint32_t                 divider{};
  std::uint32_t                 held{};
  std::uint32_t                 sum{};
  bool                          converting{};
  bool                          waiting_clock{};
};

struct step04_adc_state
{
  std::array<std::uint32_t, 20> input_uv{};
  std::uint32_t                 generation{};
  std::uint64_t                 start_ps{};
  std::uint64_t                 clock_hz{};
  std::uint32_t                 divider{};
  std::uint32_t                 held{};
  std::uint32_t                 sum{};
  bool                          converting{};
  bool                          waiting_clock{};
  std::uint8_t                  rank{};
  std::uint8_t                  subgroup_left{};
  std::vector<std::uint32_t>    data;
  bool                          dma_stopped{};
};

struct step06_adc_edge
{
  bool          pending{};
  bool          falling{};
  bool          reposted{};
  std::uint8_t  selection{};
  std::uint32_t generation{};
  std::uint64_t ps{};
};

struct step06_adc_state
{
  std::uint32_t                  generation{};
  std::uint32_t                  ready_generation{};
  std::uint64_t                  start_ps{};
  std::uint64_t                  clock_hz{};
  std::uint32_t                  divider{};
  std::uint32_t                  held{};
  std::uint32_t                  sum{};
  bool                           converting{};
  bool                           waiting_clock{};
  std::uint8_t                   rank{};
  std::uint8_t                   subgroup_left{};
  std::vector<std::uint32_t>     data;
  bool                           dma_stopped{};
  std::uint8_t                   filter_count{};
  std::array<step06_adc_edge, 2> edges{};
  std::uint32_t                  edge_generation{};
  std::uint64_t                  end_ps{};
  std::uint64_t                  due_end_ps{};
  std::uint32_t                  sampling_hs{};
  std::uint32_t                  conversion_hs{};
  std::uint32_t                  due_count{};
  std::uint32_t                  ratio_count{};
};

auto live_state(adc_fixture const& f) -> step06_adc_state
{
  std::vector<std::byte> current;
  f.target->model("ADC1")->save(current);
  return reflex::serde::bson::deserializer{std::span<std::byte const>{current}}
      .load<step06_adc_state>();
}
}

TEST_CASE("the ten-rank scan ends each rank N x (SMP + TSAR) after the last, EOS with the tenth")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod);
  auto const start = start_scan(f);
  for(std::size_t rank = 0; rank < scan_channels.size(); ++rank)
  {
    CAPTURE(rank);
    f.run_until(start + scan_eoc(rank) - us);
    CHECK(f.isr("EOC") == 0);
    CHECK(f.isr("EOS") == 0);
    CHECK(f.cr("ADSTART") == 1);
    f.run_until(start + scan_eoc(rank));
    CHECK(f.isr("EOC") == 1);
    CHECK(f.isr("EOS") == (rank == 9 ? 1u : 0u));
    CHECK(f.cpu_read("ADC_DR") == scan_code(rank));
  }
  CHECK(f.cr("ADSTART") == 0);
  CHECK(scan_ps == 1'049 * us);
  f.run_until(start + 3 * scan_ps);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.isr("OVR") == 0);
}

TEST_CASE("CONT repeats the scan back to back, ADSTP stops it, the next ADSTART begins at rank 0")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | cont);
  auto const start = start_scan(f);
  f.run_until(start + scan_ps + scan_eoc(0));
  CHECK(f.isr("EOS") == 1);
  CHECK(f.cr("ADSTART") == 1);
  CHECK(f.read("ADC_DR") == scan_code(0));
  f.run_until(start + scan_ps + scan_eoc(3));
  CHECK(f.read("ADC_DR") == scan_code(3));
  f.run_until(start + scan_ps + scan_eoc(3) + 100 * adc_cycle_ps);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  CHECK(f.cr("ADSTART") == 0);
  static_cast<void>(f.cpu_read("ADC_DR"));
  f.write("ADC1", "ADC_ISR", ovr);
  f.run_until(f.now() + 2 * scan_ps);
  CHECK(f.isr("EOC") == 0);
  auto const again = start_scan(f);
  f.run_until(again + scan_eoc(0) - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(again + scan_eoc(0));
  CHECK(f.isr("EOC") == 1);
  CHECK(f.cpu_read("ADC_DR") == scan_code(0));
}

TEST_CASE(
    "DISCEN converts DISCNUM + 1 ranks per ADSTART, ADSTART clears at the subgroup's last EOC")
{
  adc_fixture const f;
  downstream_scan(f, discen | (2u << 17));
  std::vector<std::vector<std::uint32_t>> converted;
  for(std::size_t trigger = 0; trigger < 5; ++trigger)
  {
    CAPTURE(trigger);
    auto const start = start_scan(f);
    if(trigger == 0)
    {
      f.run_until(start + scan_eoc(0));
      CHECK(f.isr("EOC") == 1);
      CHECK(f.cr("ADSTART") == 1);
      f.run_until(start + scan_eoc(1));
      CHECK(f.cr("ADSTART") == 1);
      f.run_until(start + scan_eoc(2) - us);
      CHECK(f.cr("ADSTART") == 1);
      f.run_until(start + scan_eoc(2));
      CHECK(f.cr("ADSTART") == 0);
    }
    f.run_until(start + scan_ps);
    CHECK(f.cr("ADSTART") == 0);
    CHECK(f.isr("EOS") == (trigger == 3 ? 1u : 0u));
    f.write("ADC1", "ADC_ISR", 1u << 3);
    std::vector<std::uint32_t> results;
    while(f.isr("EOC") != 0)
    {
      results.push_back(f.cpu_read("ADC_DR"));
    }
    converted.push_back(results);
  }
  CHECK(
      converted
      == std::vector<std::vector<std::uint32_t>>{
          scan_codes(0, 3), scan_codes(3, 3), scan_codes(6, 3), scan_codes(9, 1),
          scan_codes(0, 3)});
}

TEST_CASE("OVRMOD 1 sets OVR at an EOC over an unread one, ADC_DR holds the latest")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(0));
  CHECK(f.isr("OVR") == 0);
  CHECK(f.read("ADC_DR") == scan_code(0));
  f.run_until(start + scan_eoc(1));
  CHECK(f.isr("OVR") == 1);
  CHECK(f.isr("EOC") == 1);
  CHECK(f.read("ADC_DR") == scan_code(1));
  f.run_until(start + scan_eoc(2));
  CHECK(f.read("ADC_DR") == scan_code(2));
  CHECK(f.cpu_read("ADC_DR") == scan_code(2));
  CHECK(f.isr("EOC") == 0);
}

TEST_CASE("OVRMOD 0 keeps eight results, discards while OVR stays set, lands again once cleared")
{
  adc_fixture const f;
  downstream_scan(f, cont);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(7));
  CHECK(f.isr("OVR") == 0);
  f.run_until(start + scan_eoc(8));
  CHECK(f.isr("OVR") == 1);
  CHECK(f.read("ADC_DR") == scan_code(0));
  CHECK(f.cpu_read("ADC_DR") == scan_code(0));
  CHECK(f.read("ADC_DR") == scan_code(1));
  f.run_until(start + scan_ps + scan_eoc(1));
  CHECK(f.isr("OVR") == 1);
  std::vector<std::uint32_t> drained;
  while(f.isr("EOC") != 0)
  {
    drained.push_back(f.cpu_read("ADC_DR"));
  }
  CHECK(drained == scan_codes(1, 7));
  f.write("ADC1", "ADC_ISR", ovr);
  f.run_until(start + scan_ps + scan_eoc(2));
  CHECK(f.isr("EOC") == 1);
  CHECK(f.isr("OVR") == 0);
  CHECK(f.cpu_read("ADC_DR") == scan_code(2));
}

TEST_CASE("EOSMP sets at the end of each sampling phase, again after a clear")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_SMPR1", 7u << 15);
  f.write("ADC1", "ADC_CFGR2", (1u << 16) | (1u << 5) | 1u);
  f.write("ADC1", "ADC_IER", eosmpie);
  auto const start = f.now();
  f.start(5);
  f.run_until(start + 814 * adc_cycle_ps - us);
  CHECK(f.isr("EOSMP") == 0);
  CHECK_FALSE(pending(f));
  f.run_until(start + 814 * adc_cycle_ps);
  CHECK(f.isr("EOSMP") == 1);
  CHECK(pending(f));
  f.run_until(start + 831 * adc_cycle_ps);
  f.write("ADC1", "ADC_ISR", eosmp);
  unpend(f);
  CHECK_FALSE(pending(f));
  f.run_until(start + (831 + 814) * adc_cycle_ps - us);
  CHECK(f.isr("EOSMP") == 0);
  f.run_until(start + (831 + 814) * adc_cycle_ps);
  CHECK(f.isr("EOSMP") == 1);
  CHECK(pending(f));
  f.run_until(start + 2 * 831 * adc_cycle_ps);
  CHECK(f.read("ADC_DR") == 5461);
}

TEST_CASE("ADC1_IRQn follows each enabled flag: OVRIE at the overrun, EOSIE at the end of scan")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod);
  f.write("ADC1", "ADC_IER", ovrie);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(0));
  CHECK_FALSE(pending(f));
  f.run_until(start + scan_eoc(1));
  CHECK(pending(f));
  f.write("ADC1", "ADC_ISR", ovr);
  unpend(f);
  f.run_until(f.now() + us);
  CHECK_FALSE(pending(f));
  f.write("ADC1", "ADC_IER", eosie);
  f.run_until(start + scan_eoc(9) - us);
  CHECK(f.isr("OVR") == 1);
  CHECK_FALSE(pending(f));
  f.run_until(start + scan_eoc(9));
  CHECK(pending(f));
  f.write("ADC1", "ADC_ISR", 1u << 3);
  unpend(f);
  f.run_until(f.now() + us);
  CHECK_FALSE(pending(f));
}

TEST_CASE("DMNGT 10 logs one warning, requests nothing, ADC_DR keeps the result")
{
  adc_fixture const             f;
  std::vector<core::log_record> logged;
  auto const                    sink = recorder(f, logged);
  downstream_scan(f, ovrmod | dmngt_mdf);
  single_dma(f, 8);
  auto const start = start_scan(f);
  f.run_until(start + scan_ps + 10 * us);
  CHECK(f.read("ADC_DR") == scan_code(9));
  CHECK(f.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 8);
  start_scan(f);
  f.run_until(f.now() + scan_ps + 10 * us);
  REQUIRE(logged.size() == 1);
  CHECK(logged[0].reg == "ADC_CFGR1");
  CHECK(logged[0].message.contains("DMNGT"));
}

TEST_CASE("DMNGT 11 feeds the downstream circular list: TC per scan, HT after five words")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_circular);
  downstream_dma(f);
  for(std::uint32_t round = 0; round < 3; ++round)
  {
    CAPTURE(round);
    drive_scan_inputs(f, round);
    auto const start = start_scan(f);
    f.run_until(start + scan_eoc(4) - us);
    CHECK(dma_flag(f, "HTF") == 0);
    f.run_until(start + scan_eoc(4) + 2 * us);
    CHECK(dma_flag(f, "HTF") == 1);
    CHECK(dma_flag(f, "TCF") == 0);
    f.run_until(start + scan_eoc(9) + 2 * us);
    CHECK(dma_flag(f, "TCF") == 1);
    CHECK(buffer_words(f, 10) == scan_codes(0, 10, round));
    CHECK(f.isr("OVR") == 0);
    CHECK(f.isr("EOC") == 0);
    clear_dma_flags(f);
  }
  CHECK(f.field("GPDMA1", "GPDMA_C1CR", "EN") == 1);
}

TEST_CASE("an overrun blocks the DMA requests until OVR is cleared, then the latest result moves")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_circular);
  single_dma(f, 40, dma_enable | dma_suspend);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(1));
  CHECK(f.isr("OVR") == 1);
  f.write("GPDMA1", "GPDMA_C1CR", dma_enable);
  f.run_until(f.now() + 5 * us);
  CHECK(f.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 40);
  f.write("ADC1", "ADC_ISR", ovr);
  f.run_until(f.now() + 5 * us);
  CHECK(f.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 36);
  CHECK(buffer_words(f, 2) == std::vector<std::uint32_t>{scan_code(1), 0});
  f.run_until(start + scan_eoc(2) + 2 * us);
  CHECK(buffer_words(f, 2) == scan_codes(1, 2));
}

TEST_CASE(
    "measured on an STM32U575ZITxQ: DMNGT 01 clears ADSTART at the last transfer, an ADSTP then an "
    "ADSTART 0 to 1 write re-arms")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_oneshot);
  single_dma(f, 20);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(4) + 2 * us);
  CHECK(dma_flag(f, "TCF") == 1);
  CHECK(f.field("GPDMA1", "GPDMA_C1CR", "EN") == 0);
  CHECK(
      buffer_words(f, 6)
      == std::vector<std::uint32_t>{
          scan_code(0), scan_code(1), scan_code(2), scan_code(3), scan_code(4), 0});
  f.run_until(start + 2 * scan_ps);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.isr("EOS") == 0);
  CHECK(f.cr("ADSTART") == 0);
  CHECK(f.read("ADC_DR") == scan_code(4));

  clear_dma_flags(f);
  f.write("GPDMA1", "GPDMA_C1BR1", 20);
  f.write("GPDMA1", "GPDMA_C1CR", dma_enable);
  f.write("ADC1", "ADC_CR", advregen | aden);
  f.run_until(f.now() + scan_ps);
  CHECK(f.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 20);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  f.run_until(f.now() + scan_ps);
  CHECK(f.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 20);
  auto const again = start_scan(f);
  f.run_until(again + scan_eoc(4) + 2 * us);
  CHECK(dma_flag(f, "TCF") == 1);
  auto const words = buffer_words(f, 11);
  CHECK(
      std::vector<std::uint32_t>(words.begin() + 5, words.end())
      == std::vector<std::uint32_t>{
          scan_code(0), scan_code(1), scan_code(2), scan_code(3), scan_code(4), 0});
}

TEST_CASE("a snapshot mid-scan with two results queued for the DMA resumes to the same buffer")
{
  adc_fixture const f;
  downstream_scan(f, dmngt_circular);
  downstream_dma(f);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(3) + 2 * us);
  f.write("GPDMA1", "GPDMA_C1CR", dma_enable | dma_suspend);
  f.run_until(start + scan_eoc(5) + 100 * adc_cycle_ps);
  CHECK(
      buffer_words(f, 6)
      == std::vector<std::uint32_t>{scan_code(0), scan_code(1), scan_code(2), scan_code(3), 0, 0});
  CHECK(f.isr("EOC") == 1);
  auto const saved = f.target->snapshot();

  auto const finish = [&](adc_fixture const& g) {
    g.write("GPDMA1", "GPDMA_C1CR", dma_enable);
    g.run_until(start + scan_eoc(9) + 2 * us);
    CHECK(buffer_words(g, 10) == scan_codes(0, 10));
    CHECK(g.isr("EOS") == 1);
    CHECK(g.isr("OVR") == 0);
    CHECK(g.field("GPDMA1", "GPDMA_C1SR", "TCF") == 1);
  };
  finish(f);
  f.target->restore(saved);
  finish(f);
  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  finish(other);
}

TEST_CASE("DISCEN with CONT converts as DISCEN alone and logs once, a model_error when strict")
{
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    downstream_scan(f, discen | cont | (1u << 17));
    for(std::size_t trigger = 0; trigger < 2; ++trigger)
    {
      CAPTURE(trigger);
      auto const start = start_scan(f);
      f.run_until(start + scan_ps);
      CHECK(f.cr("ADSTART") == 0);
      std::vector<std::uint32_t> results;
      while(f.isr("EOC") != 0)
      {
        results.push_back(f.cpu_read("ADC_DR"));
      }
      CHECK(results == scan_codes(2 * trigger, 2));
    }
    REQUIRE(logged.size() == 1);
    CHECK(logged[0].reg == "ADC_CFGR1");
    CHECK(logged[0].message.contains("DISCEN"));
  }
  adc_fixture const f{u575(), {}, true, true};
  downstream_scan(f, discen | cont);
  CHECK_THROWS_AS(
      static_cast<void>(
          f.target->mem().write(f.at("ADC1", "ADC_CR"), 4, advregen | aden | adstart)),
      popcorn::model_error);
  CHECK(f.cr("ADSTART") == 0);
}

namespace
{
constexpr std::uint64_t ms            = 1'000'000'000;
constexpr std::uint32_t exten_rising  = 1u << 10;
constexpr std::uint32_t exten_falling = 2u << 10;
constexpr std::uint32_t exten_both    = 3u << 10;
constexpr std::uint64_t tim15_period  = 500 * ms;
constexpr std::uint64_t tim15_clock   = 250'000;
constexpr std::uint64_t latency       = 3 * adc_cycle_ps;

[[nodiscard]] constexpr auto extsel(std::uint32_t selection) -> std::uint32_t
{
  return selection << 5;
}

auto tim15_trgo(
    adc_fixture const& f,
    std::uint32_t      prescaler = 124,
    std::uint32_t      reload    = 15'999,
    std::uint32_t      mode      = 2,
    bool               one_pulse = false) -> std::uint64_t
{
  f.put("RCC", "RCC_APB2ENR", "TIM15EN", 1);
  f.write("TIM15", "PSC", prescaler);
  f.write("TIM15", "ARR", reload);
  f.write("TIM15", "EGR", 1);
  f.write("TIM15", "SR", 0);
  f.put("TIM15", "CR2", "MMS", mode);
  f.put("TIM15", "CR1", "OPM", one_pulse ? 1u : 0u);
  auto const start = f.now();
  f.put("TIM15", "CR1", "CEN", 1);
  return start;
}

void read_scan(adc_fixture const& f, std::uint64_t edge)
{
  auto const update = edge + latency;
  f.run_until(update + scan_eoc(0) - us);
  CHECK(f.isr("EOC") == 0);
  for(std::size_t rank = 0; rank < scan_channels.size(); ++rank)
  {
    CAPTURE(rank);
    f.run_until(update + scan_eoc(rank));
    CHECK(f.isr("EOC") == 1);
    CHECK(f.isr("EOS") == (rank == 9 ? 1u : 0u));
    CHECK(f.cpu_read("ADC_DR") == scan_code(rank));
  }
  CHECK(f.cr("ADSTART") == 1);
  f.write("ADC1", "ADC_ISR", (1u << 3) | eosmp);
}
}

TEST_CASE("EXTSEL 14 starts the scan at each TIM15 update, ADSTART stays set")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | exten_rising | extsel(14));
  auto const start = tim15_trgo(f);
  static_cast<void>(start_scan(f));
  f.run_until(start + 10 * us);
  CHECK(f.cr("ADSTART") == 1);
  CHECK(f.isr("EOSMP") == 0);
  f.run_until(start + tim15_period - us);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.isr("EOSMP") == 0);
  for(std::uint64_t round = 1; round <= 5; ++round)
  {
    CAPTURE(round);
    read_scan(f, start + round * tim15_period);
  }
  f.run_until(start + 2'600 * ms);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.isr("EOS") == 0);
  CHECK(f.cr("ADSTART") == 1);
}

TEST_CASE(
    "RM0456 Table 307 inferred: each tim_oc selection starts the scan at its timer's CC event, the "
    "capture/compare event of the LL driver")
{
  struct leg
  {
    std::uint32_t    selection;
    std::string_view unit;
    std::string_view enable_register;
    std::string_view enable;
    std::string_view ccr;
  };
  for(auto const& [selection, unit, enable_register, enable, ccr] : {
          leg{0,  "TIM1", "RCC_APB2ENR",  "TIM1EN", "CCR1"},
          leg{1,  "TIM1", "RCC_APB2ENR",  "TIM1EN", "CCR2"},
          leg{2,  "TIM1", "RCC_APB2ENR",  "TIM1EN", "CCR3"},
          leg{3,  "TIM2", "RCC_APB1ENR1", "TIM2EN", "CCR2"},
          leg{5,  "TIM4", "RCC_APB1ENR1", "TIM4EN", "CCR4"},
          leg{15, "TIM3", "RCC_APB1ENR1", "TIM3EN", "CCR4"},
  })
  {
    CAPTURE(selection);
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    downstream_scan(f, ovrmod | exten_rising | extsel(selection));
    f.put("RCC", enable_register, enable, 1);
    f.write(unit, "PSC", 124);
    f.write(unit, "ARR", 15'999);
    f.write(unit, ccr, 8'000);
    f.write(unit, "EGR", 1);
    f.write(unit, "SR", 0);
    auto const start = f.now();
    f.put(unit, "CR1", "CEN", 1);
    static_cast<void>(start_scan(f));
    f.run_until(start + tim15_period / 2 - us);
    CHECK(f.isr("EOSMP") == 0);
    read_scan(f, start + tim15_period / 2);
    read_scan(f, start + 3 * tim15_period / 2);
    CHECK(logged.empty());
  }
}

TEST_CASE("a TIM15 update during a scan is ignored, the next one after it starts a scan")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | exten_rising | extsel(14));
  auto const start = tim15_trgo(f, 0, 399);
  static_cast<void>(start_scan(f));
  auto const first = start + 100 * us + latency;
  f.run_until(first + scan_ps);
  CHECK(f.isr("EOS") == 1);
  f.write("ADC1", "ADC_ISR", (1u << 3) | (1u << 2) | ovr);
  CHECK(f.cpu_read("ADC_DR") == scan_code(9));
  auto const second = start + 1'200 * us + latency;
  f.run_until(second + scan_eoc(0) - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(second + scan_eoc(0));
  CHECK(f.isr("EOC") == 1);
  CHECK(f.cpu_read("ADC_DR") == scan_code(0));
  f.run_until(second + scan_ps - us);
  CHECK(f.isr("EOS") == 0);
  f.run_until(second + scan_ps);
  CHECK(f.isr("EOS") == 1);
}

TEST_CASE("ADSTP stops the triggers: TIM15 schedules nothing at its next update")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | exten_rising | extsel(14));
  auto const idle  = f.target->pending_events();
  auto const start = tim15_trgo(f);
  static_cast<void>(start_scan(f));
  read_scan(f, start + tim15_period);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  CHECK(f.cr("ADSTART") == 0);
  f.run_until(start + 2 * tim15_period + scan_ps);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.isr("EOSMP") == 0);
  CHECK(f.field("TIM15", "SR", "UIF") == 1);
  CHECK(f.target->pending_events() == idle);
}

TEST_CASE(
    "EXTSEL 6 and 16 take exti11 and exti15, a SWIER1 write of the line starts a scan tLATR later "
    "and a write of another line starts nothing, inferred")
{
  for(auto const& [value, line] : {
          std::pair{6u,  11u},
          std::pair{16u, 15u}
  })
  {
    CAPTURE(value);
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    downstream_scan(f, ovrmod | exten_rising | extsel(value));
    static_cast<void>(start_scan(f));
    f.write("EXTI", "EXTI_SWIER1", 1u << (line - 1));
    f.run_until(f.now() + 2 * scan_ps);
    CHECK(f.isr("EOS") == 0);
    CHECK(f.cr("ADSTART") == 1);
    auto const edge = f.now();
    f.write("EXTI", "EXTI_SWIER1", 1u << line);
    f.run_until(edge + latency + scan_ps);
    CHECK(f.isr("EOS") == 1);
    CHECK(logged.empty());
  }
}

TEST_CASE(
    "inferred: EXTEN falling starts a scan on the same SWIER1 event as EXTEN rising, the exti "
    "pulse "
    "has both edges so the polarity bits do not tell them apart")
{
  for(auto const exten : {exten_rising, exten_falling})
  {
    CAPTURE(exten);
    adc_fixture const f;
    downstream_scan(f, ovrmod | exten | extsel(6));
    static_cast<void>(start_scan(f));
    auto const edge = f.now();
    f.write("EXTI", "EXTI_SWIER1", 1u << 11);
    f.run_until(edge + latency + scan_ps + us);
    CHECK(f.isr("EOS") == 1);
    CHECK(f.cr("ADSTART") == 1);
  }
}

TEST_CASE(
    "EXTSEL selecting a signal no model produces logs once per selection and converts nothing")
{
  struct selection
  {
    std::uint32_t    value;
    std::string_view signal;
  };
  for(auto const [value, signal] : {
          selection{10, "trigger tim1_trgo2"},
          selection{17, "reserved"          },
          selection{31, "reserved"          },
  })
  {
    CAPTURE(value);
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    REQUIRE(f.target->model("TIM1") != nullptr);
    downstream_scan(f, ovrmod | exten_rising | extsel(value));
    static_cast<void>(start_scan(f));
    f.write("ADC1", "ADC_CR", advregen | aden | adstp);
    static_cast<void>(start_scan(f));
    f.run_until(f.now() + 2 * scan_ps);
    CHECK(f.isr("EOC") == 0);
    CHECK(f.cr("ADSTART") == 1);
    REQUIRE(logged.size() == 1);
    CHECK(logged[0].peripheral == "ADC1");
    CHECK(logged[0].reg == "ADC_CFGR1");
    CHECK(logged[0].message.contains(signal));
  }
  adc_fixture const f{u575(), {}, true, true};
  downstream_scan(f, ovrmod | exten_rising | extsel(10));
  CHECK_THROWS_AS(
      static_cast<void>(
          f.target->mem().write(f.at("ADC1", "ADC_CR"), 4, advregen | aden | adstart)),
      popcorn::model_error);
}

TEST_CASE(
    "measured on an STM32U575ZITxQ: after a DMNGT 01 end a TIM15 trigger starts nothing and issues "
    "no request")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_oneshot | exten_rising | extsel(14));
  single_dma(f, 20);
  auto const start = tim15_trgo(f);
  static_cast<void>(start_scan(f));
  auto const update = start + tim15_period;
  f.run_until(update + scan_eoc(4) + 2 * us);
  CHECK(dma_flag(f, "TCF") == 1);
  CHECK(f.field("GPDMA1", "GPDMA_C1CR", "EN") == 0);
  CHECK(f.cr("ADSTART") == 0);
  clear_dma_flags(f);
  f.write("GPDMA1", "GPDMA_C1BR1", 20);
  f.write("GPDMA1", "GPDMA_C1CR", dma_enable);
  f.run_until(update + 2 * tim15_period + latency + scan_ps);
  CHECK(f.isr("EOS") == 0);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.isr("OVR") == 0);
  CHECK(f.read("ADC_DR") == scan_code(4));
  CHECK(f.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 20);
  CHECK(
      buffer_words(f, 6)
      == std::vector<std::uint32_t>{
          scan_code(0), scan_code(1), scan_code(2), scan_code(3), scan_code(4), 0});
}

TEST_CASE("measured on an STM32U575ZITxQ: CONT 1 after a DMNGT 01 end converts nothing")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_oneshot | cont);
  single_dma(f, 20);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(4) + 2 * us);
  REQUIRE(dma_flag(f, "TCF") == 1);
  CHECK(f.cr("ADSTART") == 0);
  clear_dma_flags(f);
  f.run_until(f.now() + 10 * scan_ps);
  CHECK(f.isr("EOC") == 0);
  CHECK(f.read("ADC_DR") == scan_code(4));
}

TEST_CASE("measured on an STM32U575ZITxQ: an ADC_CFGR1 write after a DMNGT 01 end does not re-arm")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_oneshot);
  single_dma(f, 20);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(4) + 2 * us);
  REQUIRE(dma_flag(f, "TCF") == 1);
  clear_dma_flags(f);
  f.write("GPDMA1", "GPDMA_C1BR1", 20);
  f.write("GPDMA1", "GPDMA_C1CR", dma_enable);
  f.write("ADC1", "ADC_CFGR1", ovrmod | dmngt_oneshot | res12);
  f.run_until(f.now() + 2 * scan_ps);
  CHECK(f.cr("ADSTART") == 0);
  CHECK(f.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 20);
  CHECK(f.read("ADC_DR") == scan_code(4));
}

TEST_CASE("an ADSTP after a DMNGT 01 end is no model_error under strict peripherals")
{
  adc_fixture const f{u575(), {}, true, true};
  downstream_scan(f, ovrmod | dmngt_oneshot);
  single_dma(f, 20);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(4) + 2 * us);
  REQUIRE(dma_flag(f, "TCF") == 1);
  REQUIRE(f.cr("ADSTART") == 0);
  CHECK_NOTHROW(f.write("ADC1", "ADC_CR", advregen | aden | adstp));
  f.run_until(f.now() + scan_ps);
  CHECK(f.cr("ADSTART") == 0);
}

TEST_CASE("a snapshot after a DMNGT 01 end restores ADSTART 0 and the re-arm")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_oneshot);
  single_dma(f, 20);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(4) + 2 * us);
  REQUIRE(dma_flag(f, "TCF") == 1);
  auto const saved = f.target->snapshot();
  auto const check = [&](adc_fixture const& g) {
    CHECK(g.cr("ADSTART") == 0);
    CHECK(g.read("ADC_DR") == scan_code(4));
    g.run_until(g.now() + 2 * scan_ps);
    CHECK(g.isr("EOC") == 0);
    auto const again = start_scan(g);
    g.run_until(again + scan_eoc(0) + us);
    CHECK(g.read("ADC_DR") == scan_code(0));
  };
  check(f);
  f.target->restore(saved);
  check(f);
  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  check(other);
}

TEST_CASE(
    "a snapshot after a DMNGT 01 end with results left in the FIFO keeps the request off, "
    "fresh or restored")
{
  adc_fixture const f;
  downstream_scan(f, dmngt_oneshot);
  single_dma(f, 8, dma_enable | dma_suspend);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(4) + 2 * us);
  f.write("GPDMA1", "GPDMA_C1CR", dma_enable);
  f.run_until(f.now() + 5 * us);
  REQUIRE(dma_flag(f, "TCF") == 1);
  REQUIRE(f.cr("ADSTART") == 0);
  REQUIRE(f.isr("EOC") == 1);
  CHECK(buffer_words(f, 3) == std::vector<std::uint32_t>{scan_code(0), scan_code(1), 0});
  auto const saved = f.target->snapshot();
  auto const check = [&](adc_fixture const& g) {
    clear_dma_flags(g);
    g.write("GPDMA1", "GPDMA_C1BR1", 8);
    g.write("GPDMA1", "GPDMA_C1CR", dma_enable);
    g.write("ADC1", "ADC_ISR", ovr);
    g.run_until(g.now() + 5 * us);
    CHECK(g.field("GPDMA1", "GPDMA_C1BR1", "BNDT") == 8);
    CHECK(g.read("ADC_DR") == scan_code(2));
  };
  check(f);
  f.target->restore(saved);
  check(f);
  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  check(other);
}

TEST_CASE("the DMNGT 01 end reached in single instruction slices gives the same stop")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_oneshot);
  single_dma(f, 20);
  auto const start = start_scan(f);
  auto const until = start + scan_eoc(4) + 2 * us;
  while(f.now() < until)
  {
    static_cast<void>(f.run({.max_instructions = icount{1}, .until_time = vtime{until}}));
  }
  CHECK(dma_flag(f, "TCF") == 1);
  CHECK(f.cr("ADSTART") == 0);
  CHECK(f.read("ADC_DR") == scan_code(4));
}

TEST_CASE("an ADSTART 0 to 1 write after a DMNGT 01 end ends the freeze of ADC_DR")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | dmngt_oneshot);
  single_dma(f, 20);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(4) + 2 * us);
  REQUIRE(dma_flag(f, "TCF") == 1);
  CHECK(f.read("ADC_DR") == scan_code(4));
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  f.run_until(f.now() + scan_ps);
  CHECK(f.read("ADC_DR") == scan_code(4));
  auto const again = start_scan(f);
  f.run_until(again + scan_eoc(0) + us);
  CHECK(f.read("ADC_DR") == scan_code(0));
}

TEST_CASE("a snapshot between two triggered scans resumes with the same scan in a fresh machine")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | exten_rising | extsel(14));
  auto const start = tim15_trgo(f);
  static_cast<void>(start_scan(f));
  read_scan(f, start + tim15_period);
  f.run_until(start + 750 * ms);
  auto const saved = f.target->snapshot();
  read_scan(f, start + 2 * tim15_period);

  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  read_scan(other, start + 2 * tim15_period);
  other.run_until(start + 2 * tim15_period + 2 * scan_ps);
  CHECK(other.isr("EOC") == 0);
}

TEST_CASE(
    "EXTEN picks the TRGO edges: a pulse falls one timer clock after it rises, MMS 001 is CEN")
{
  struct setting
  {
    std::uint32_t exten;
    std::uint32_t mode;
  };
  for(auto const [exten, mode] : {
          setting{exten_rising,  2},
          setting{exten_falling, 2},
          setting{exten_both,    2},
          setting{exten_rising,  1},
          setting{exten_falling, 1},
          setting{exten_both,    1},
  })
  {
    CAPTURE(exten);
    CAPTURE(mode);
    adc_fixture const f;
    downstream_scan(f, ovrmod | exten | extsel(14));
    f.put("RCC", "RCC_APB2ENR", "TIM15EN", 1);
    f.put("TIM15", "CR2", "MMS", mode);
    f.write("TIM15", "PSC", 124);
    f.write("TIM15", "ARR", 15'999);
    f.write("TIM15", "EGR", 1);
    f.write("TIM15", "SR", 0);
    static_cast<void>(start_scan(f));
    auto const start = f.now();
    f.write("TIM15", "CR1", mode == 1 ? 1u << 3 | 1u : 1u);
    std::vector<std::uint64_t> edges;
    if(mode == 2)
    {
      edges.push_back(start + tim15_period + (exten == exten_falling ? tim15_clock : 0));
    }
    else
    {
      if(exten != exten_falling)
      {
        edges.push_back(start);
      }
      if(exten != exten_rising)
      {
        edges.push_back(start + tim15_period);
      }
    }
    for(auto const edge : edges)
    {
      read_scan(f, edge);
    }
    f.run_until(start + 2 * tim15_period - us);
    CHECK(f.isr("EOC") == 0);
  }
}

TEST_CASE("a trigger starts the sequence tLATR later: 3, 7, 13 ADC clocks for PRESC 0 to 2")
{
  struct setting
  {
    std::uint32_t presc;
    std::uint64_t divider;
    std::uint64_t cycles;
  };
  for(auto const [presc, divider, cycles] : {
          setting{0, 1, 3 },
          setting{1, 2, 7 },
          setting{2, 4, 13},
          setting{3, 6, 19},
  })
  {
    CAPTURE(presc);
    adc_fixture const f;
    f.put("RCC", "RCC_CFGR1", "SW", 1);
    f.run_until(f.now() + 200 * us);
    REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 1);
    downstream_scan(f, ovrmod | exten_rising | extsel(14));
    f.write("ADC12", "ADC12_CCR", vrefen | vsensesel | (presc << 18));
    auto const start = tim15_trgo(f, 499);
    static_cast<void>(start_scan(f));
    auto const eoc = start + tim15_period + (cycles + scan_eoc_cycles[0]) * divider * adc_cycle_ps;
    f.run_until(eoc - adc_cycle_ps);
    CHECK(f.isr("EOC") == 0);
    f.run_until(eoc);
    CHECK(f.isr("EOC") == 1);
    CHECK(f.cpu_read("ADC_DR") == scan_code(0));
  }
}

TEST_CASE(
    "a U5 trigger one kernel cycle off the ADC clock grid at CKMODE 00 and PRESC /4 starts the "
    "sequence 13 ADC clocks later, with no wait for the next ADC clock edge")
{
  constexpr std::uint64_t divider = 4;
  constexpr std::uint64_t grid    = divider * adc_cycle_ps;
  adc_fixture const       f;
  f.put("RCC", "RCC_CFGR1", "SW", 1);
  f.run_until(f.now() + 200 * us);
  REQUIRE(f.field("RCC", "RCC_CFGR1", "SWS") == 1);
  downstream_scan(f, ovrmod | exten_rising | extsel(14));
  f.write("ADC12", "ADC12_CCR", vrefen | vsensesel | (2u << 18));
  f.run_until(f.now() + (grid + adc_cycle_ps - f.now() % grid) % grid);
  REQUIRE(f.now() % grid == adc_cycle_ps);
  auto const start = tim15_trgo(f, 499);
  static_cast<void>(start_scan(f));
  auto const trigger = start + tim15_period;
  REQUIRE(trigger % grid == adc_cycle_ps);
  auto const eoc = trigger + (13 + scan_eoc_cycles[0]) * divider * adc_cycle_ps;
  f.run_until(eoc - adc_cycle_ps);
  CHECK(f.isr("EOC") == 0);
  f.run_until(eoc);
  CHECK(f.isr("EOC") == 1);
  CHECK(f.cpu_read("ADC_DR") == scan_code(0));
}

TEST_CASE("DISCEN with DISCNUM 2 converts three ranks per TIM15 update, ADSTART stays set")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | discen | (2u << 17) | exten_rising | extsel(14));
  auto const start = tim15_trgo(f);
  static_cast<void>(start_scan(f));
  for(std::size_t group = 0; group < 3; ++group)
  {
    CAPTURE(group);
    auto const first  = 3 * group;
    auto const begin  = start + (group + 1) * tim15_period + latency;
    auto const before = first == 0 ? 0 : scan_eoc(first - 1);
    for(auto rank = first; rank < first + 3; ++rank)
    {
      CAPTURE(rank);
      auto const end = begin + scan_eoc(rank) - before;
      f.run_until(end - us);
      CHECK(f.isr("EOC") == 0);
      f.run_until(end);
      CHECK(f.isr("EOC") == 1);
      CHECK(f.cpu_read("ADC_DR") == scan_code(rank));
    }
    f.run_until(begin + tim15_period / 2);
    CHECK(f.isr("EOC") == 0);
    CHECK(f.isr("EOS") == 0);
    CHECK(f.cr("ADSTART") == 1);
  }
}

namespace
{
constexpr std::uint32_t awd1sgl         = 1u << 22;
constexpr std::uint32_t awd1en          = 1u << 23;
constexpr std::uint32_t awd1            = 1u << 7;
constexpr std::uint32_t awd2            = 1u << 8;
constexpr std::uint32_t awd3            = 1u << 9;
constexpr std::uint32_t awd3ie          = 1u << 9;
constexpr std::uint64_t res12_cycles    = 5 + 15;
constexpr std::uint64_t downstream_ovs  = 8 * (36 + 15);
constexpr std::uint32_t oversampled_8x3 = (7u << 16) | (3u << 5) | 1u;
constexpr std::uint64_t just_before     = 500 * ns;

[[nodiscard]] constexpr auto awd1ch(std::uint32_t channel) -> std::uint32_t
{
  return channel << 26;
}

[[nodiscard]] constexpr auto awdfilt1(std::uint32_t count) -> std::uint32_t
{
  return count << 29;
}

[[nodiscard]] constexpr auto uv_for_code14(std::uint32_t code, std::uint32_t vdda_mv = 3000)
    -> std::uint32_t
{
  return static_cast<std::uint32_t>((std::uint64_t{code} * vdda_mv * 1000 + 16383) / 16384);
}

constexpr auto out_of_window = uv_for_code14(4 * 2001);
constexpr auto in_window     = uv_for_code14(4 * 1000);

auto watchdog_flags(adc_fixture const& f) -> std::uint32_t
{
  return f.read("ADC_ISR") & (awd1 | awd2 | awd3);
}

auto watched(
    adc_fixture const& f,
    std::uint32_t      channel,
    std::uint32_t      microvolts,
    std::uint64_t      cycles = res12_cycles) -> std::uint32_t
{
  f.port().drive(static_cast<std::uint8_t>(channel), microvolts);
  auto const start = f.now();
  f.start(channel);
  f.run_until(start + cycles * adc_cycle_ps - just_before);
  CHECK(f.isr("EOC") == 0);
  CHECK(watchdog_flags(f) == 0);
  f.run_until(start + cycles * adc_cycle_ps);
  CHECK(f.isr("EOC") == 1);
  auto const flags = watchdog_flags(f);
  static_cast<void>(f.cpu_read("ADC_DR"));
  f.write("ADC1", "ADC_ISR", flags);
  return flags;
}

struct expected_flags
{
  std::uint32_t code;
  std::uint32_t flags;
};
}

TEST_CASE("AWD1 on one channel flags a result strictly outside LTR1 to HTR1 at its EOC, not before")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CFGR1", res12 | awd1en | awd1sgl | awd1ch(5));
  f.write("ADC1", "ADC_LTR1", 4000);
  f.write("ADC1", "ADC_HTR1", 8000);
  for(auto const [code, flags] : {
          expected_flags{999,  awd1},
          expected_flags{1000, 0   },
          expected_flags{2000, 0   },
          expected_flags{2001, awd1},
  })
  {
    CAPTURE(code);
    CHECK(watched(f, 5, uv_for_code14(4 * code)) == flags);
  }
  CHECK(watched(f, 6, out_of_window) == 0);
}

TEST_CASE("AWD1 on all channels flags the out-of-window rank of a scan at that rank's EOC")
{
  adc_fixture const f;
  f.enable();
  f.port().drive(4, in_window);
  f.port().drive(5, out_of_window);
  f.port().drive(6, in_window);
  f.write("ADC1", "ADC_CFGR1", res12 | awd1en);
  f.write("ADC1", "ADC_HTR1", 8000);
  f.write("ADC1", "ADC_SQR1", 2u | (4u << 6) | (5u << 12) | (6u << 18));
  auto const start = f.now();
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  f.run_until(start + res12_cycles * adc_cycle_ps);
  CHECK(f.isr("EOC") == 1);
  CHECK(watchdog_flags(f) == 0);
  f.run_until(start + 2 * res12_cycles * adc_cycle_ps - just_before);
  CHECK(watchdog_flags(f) == 0);
  f.run_until(start + 2 * res12_cycles * adc_cycle_ps);
  CHECK(watchdog_flags(f) == awd1);
  f.write("ADC1", "ADC_ISR", awd1);
  f.run_until(start + 3 * res12_cycles * adc_cycle_ps);
  CHECK(f.isr("EOS") == 1);
  CHECK(watchdog_flags(f) == 0);
}

TEST_CASE("AWD2 and AWD3 guard the channels of their masks only")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CFGR1", res12);
  f.write("ADC1", "ADC_AWD2CR", 0x24);
  f.write("ADC1", "ADC_HTR2", 4000);
  f.write("ADC1", "ADC_AWD3CR", 1u << 3);
  f.write("ADC1", "ADC_HTR3", 4000);
  CHECK(watched(f, 3, out_of_window) == awd3);
  CHECK(watched(f, 5, out_of_window) == awd2);
  CHECK(watched(f, 2, out_of_window) == awd2);
  CHECK(watched(f, 4, out_of_window) == 0);
  CHECK(watched(f, 5, in_window) == 0);
}

TEST_CASE("AWD3 the downstream way, 8x shift 3 at VDDA 3300, trips at 1499341 uV, then 1398632 uV")
{
  adc_fixture const f{u575(), {.vdda_mv = 3300}};
  f.enable();
  f.write("ADC1", "ADC_CFGR1", res12);
  f.write("ADC1", "ADC_CFGR2", oversampled_8x3);
  f.write("ADC1", "ADC_SMPR1", 4u << 9);
  f.write("ADC1", "ADC_AWD3CR", 1u << 3);
  f.write("ADC1", "ADC_LTR3", 0);
  f.write("ADC1", "ADC_HTR3", 7440);
  CHECK(watched(f, 3, 26'000, downstream_ovs) == 0);
  CHECK(watched(f, 3, 1'499'340, downstream_ovs) == 0);
  CHECK(watched(f, 3, 1'499'341, downstream_ovs) == awd3);
  f.write("ADC1", "ADC_LTR3", 6944);
  f.write("ADC1", "ADC_HTR3", 16384);
  CHECK(watched(f, 3, 2'720'000, downstream_ovs) == 0);
  CHECK(watched(f, 3, 1'398'633, downstream_ovs) == 0);
  CHECK(watched(f, 3, 1'398'632, downstream_ovs) == awd3);
  CHECK(watched(f, 3, 3'600'000, downstream_ovs) == 0);
}

TEST_CASE("the compared value is the result before alignment: RES 14 as is, RES 8 shifted by 6")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CFGR1", awd1en);
  f.write("ADC1", "ADC_HTR1", 8191);
  CHECK(watched(f, 5, uv_for_code14(8191), 22) == 0);
  CHECK(watched(f, 5, uv_for_code14(8192), 22) == awd1);
  f.write("ADC1", "ADC_CFGR1", awd1en | (3u << 2));
  f.write("ADC1", "ADC_HTR1", 100u << 6);
  CHECK(watched(f, 5, uv_for_code14(100u << 6), 16) == 0);
  CHECK(watched(f, 5, uv_for_code14(101u << 6), 16) == awd1);
}

TEST_CASE(
    "measured on an STM32U575ZITxQ, one rank: AWDFILT1 n flags from the n + 1-th consecutive "
    "out-of-window result, in-window restarts")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CFGR1", res12 | awd1en | awd1sgl | awd1ch(5));
  f.write("ADC1", "ADC_HTR1", awdfilt1(3) | 8000);
  for(int round = 0; round < 3; ++round)
  {
    CHECK(watched(f, 5, out_of_window) == 0);
  }
  CHECK(watched(f, 5, in_window) == 0);
  for(int round = 0; round < 3; ++round)
  {
    CHECK(watched(f, 5, out_of_window) == 0);
  }
  CHECK(watched(f, 5, out_of_window) == awd1);
  CHECK(watched(f, 5, out_of_window) == awd1);
  CHECK(watched(f, 5, in_window) == 0);
  CHECK(watched(f, 5, out_of_window) == 0);
}

TEST_CASE(
    "AWDFILT1 counts the guarded channel only, an unguarded in-window result of another sequence "
    "neither counts nor resets")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CFGR1", res12 | awd1en | awd1sgl | awd1ch(5));
  f.write("ADC1", "ADC_HTR1", awdfilt1(3) | 8000);
  for(int round = 0; round < 3; ++round)
  {
    CHECK(watched(f, 5, out_of_window) == 0);
  }
  CHECK(watched(f, 6, in_window) == 0);
  CHECK(watched(f, 5, out_of_window) == awd1);
}

TEST_CASE(
    "the model's deviation from an STM32U575ZITxQ at AWDFILT1 3: a two-rank scan, AWD1SGL rank 1 "
    "and an unguarded rank 2 both out of window, flags at the fourth sequence")
{
  for(auto const& [filter, first] : {
          std::pair{0u, 1},
          std::pair{3u, 4}
  })
  {
    CAPTURE(filter);
    adc_fixture const f{u575(), {}, true, true};
    downstream_scan(f, ovrmod | dmngt_circular | awd1en | awd1sgl | awd1ch(5));
    f.write("ADC1", "ADC_SQR1", 1u | (5u << 6) | (6u << 12));
    f.write("ADC1", "ADC_HTR1", awdfilt1(filter) | 2000);
    downstream_dma(f);
    std::optional<int> flagged;
    for(int sequence = 1; sequence <= 20; ++sequence)
    {
      CAPTURE(sequence);
      static_cast<void>(start_scan(f));
      f.run_until(f.now() + scan_eoc(4));
      REQUIRE(f.cr("ADSTART") == 0);
      REQUIRE(f.isr("EOS") == 1);
      f.write("ADC1", "ADC_ISR", 1u << 3);
      if(not flagged and f.isr("AWD1") == 1)
      {
        flagged = sequence;
      }
    }
    CHECK(flagged == first);
    CHECK(buffer_words(f, 2) == std::vector{scan_code(3), scan_code(4)});
  }
}

TEST_CASE("AWDFILT1 7 saturates its count at 8: every result from the eighth on flags, no wrap")
{
  adc_fixture const f;
  f.enable();
  f.port().drive(5, out_of_window);
  f.write("ADC1", "ADC_CFGR1", res12 | ovrmod | cont | awd1en);
  f.write("ADC1", "ADC_HTR1", awdfilt1(7) | 8000);
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  auto const start = f.now();
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  for(std::uint64_t result = 1; result <= 300; ++result)
  {
    CAPTURE(result);
    f.run_until(start + result * res12_cycles * adc_cycle_ps);
    REQUIRE(watchdog_flags(f) == (result >= 8 ? awd1 : 0u));
    f.write("ADC1", "ADC_ISR", awd1);
  }
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  CHECK(live_state(f).filter_count == 8);
}

TEST_CASE("under OVRMOD 0 a result the overrun discards still sets AWD3 at its EOC")
{
  adc_fixture const f;
  f.enable();
  f.port().drive(5, in_window);
  f.write("ADC1", "ADC_CFGR1", res12 | cont);
  f.write("ADC1", "ADC_AWD3CR", 1u << 5);
  f.write("ADC1", "ADC_HTR3", 8000);
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  auto const start = f.now();
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  f.run_until(start + 9 * res12_cycles * adc_cycle_ps);
  CHECK(f.isr("OVR") == 1);
  CHECK(watchdog_flags(f) == 0);
  f.port().drive(5, out_of_window);
  f.run_until(start + 10 * res12_cycles * adc_cycle_ps - just_before);
  CHECK(watchdog_flags(f) == 0);
  f.run_until(start + 10 * res12_cycles * adc_cycle_ps);
  CHECK(watchdog_flags(f) == awd3);
  CHECK(f.read("ADC_DR") == 1000);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  std::vector<std::uint32_t> results;
  while(f.isr("EOC") != 0)
  {
    results.push_back(f.cpu_read("ADC_DR"));
  }
  CHECK(results == std::vector<std::uint32_t>(8, 1000));
}

TEST_CASE("a changed input alone sets no watchdog flag")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CFGR1", res12 | awd1en);
  f.write("ADC1", "ADC_HTR1", 8000);
  f.write("ADC1", "ADC_AWD3CR", 1u << 5);
  f.write("ADC1", "ADC_HTR3", 8000);
  f.port().drive(5, out_of_window);
  f.run_until(f.now() + 100 * us);
  CHECK(watchdog_flags(f) == 0);
  CHECK(watched(f, 5, out_of_window) == (awd1 | awd3));
}

TEST_CASE("AWD3IE raises ADC1_IRQn with the AWD3 flag, writing AWD3 clears both")
{
  adc_fixture const f;
  f.enable();
  f.port().drive(5, out_of_window);
  f.write("ADC1", "ADC_CFGR1", res12);
  f.write("ADC1", "ADC_AWD3CR", 1u << 5);
  f.write("ADC1", "ADC_HTR3", 8000);
  f.write("ADC1", "ADC_IER", awd3ie);
  auto const start = f.now();
  f.start(5);
  f.run_until(start + res12_cycles * adc_cycle_ps - just_before);
  CHECK_FALSE(pending(f));
  f.run_until(start + res12_cycles * adc_cycle_ps);
  CHECK(f.isr("AWD3") == 1);
  CHECK(pending(f));
  f.write("ADC1", "ADC_ISR", awd3);
  unpend(f);
  f.run_until(f.now() + us);
  CHECK(f.isr("AWD3") == 0);
  CHECK_FALSE(pending(f));
}

TEST_CASE("a snapshot with two out-of-window results counted flags the third, in a fresh machine")
{
  adc_fixture const f;
  f.enable();
  f.write("ADC1", "ADC_CFGR1", res12 | awd1en);
  f.write("ADC1", "ADC_HTR1", awdfilt1(2) | 8000);
  CHECK(watched(f, 5, out_of_window) == 0);
  CHECK(watched(f, 5, out_of_window) == 0);
  REQUIRE(live_state(f).filter_count == 2);
  auto const saved = f.target->snapshot();
  CHECK(watched(f, 5, out_of_window) == awd1);
  f.target->restore(saved);
  CHECK(watched(f, 5, out_of_window) == awd1);
  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(live_state(other).filter_count == 2);
  CHECK(watched(other, 5, out_of_window) == awd1);
}

TEST_CASE(
    "measured on an STM32U575ZITxQ: AWD1 never gates the DMA of DMNGT 11, every result reaches the "
    "buffer, nothing is logged")
{
  struct window
  {
    std::uint32_t low;
    std::uint32_t high;
  };
  for(auto const filter : {0u, 3u})
  {
    for(auto const single : {false, true})
    {
      for(auto const [low, high] : {
              window{0,    16383},
              window{0,    0    },
              window{4095, 4095 }
      })
      {
        CAPTURE(filter);
        CAPTURE(single);
        CAPTURE(low);
        CAPTURE(high);
        auto const                    out = high < 16383 or low > 0;
        adc_fixture const             f{u575(), {}, true, true};
        std::vector<core::log_record> logged;
        auto const                    sink = recorder(f, logged);
        downstream_scan(
            f, ovrmod | cont | dmngt_circular | awd1en | (single ? awd1sgl | awd1ch(5) : 0u));
        f.write("ADC1", "ADC_LTR1", low);
        f.write("ADC1", "ADC_HTR1", awdfilt1(filter) | high);
        downstream_dma(f);
        auto const start = start_scan(f);
        for(std::uint32_t round = 0; round < 5; ++round)
        {
          CAPTURE(round);
          f.run_until(start + round * scan_ps);
          drive_scan_inputs(f, round);
          f.run_until(start + round * scan_ps + scan_eoc(9) + 2 * us);
          CHECK(buffer_words(f, 10) == scan_codes(0, 10, round));
        }
        CHECK(f.isr("AWD1") == (out ? 1u : 0u));
        CHECK(logged.empty());
      }
    }
  }
}

TEST_CASE(
    "measured on an STM32U575ZITxQ: AWD1 never gates the DMA of DMNGT 11 on one AWD1SGL rank, "
    "every result reaches the buffer")
{
  constexpr std::uint64_t conversion_cycles = scan_eoc_cycles[3] - scan_eoc_cycles[2];
  for(auto const filter : {0u, 3u})
  {
    for(auto const& [low, high] : {
            std::pair{0u,    4095u},
            std::pair{0u,    0u   },
            std::pair{4095u, 4095u}
    })
    {
      CAPTURE(filter);
      CAPTURE(low);
      CAPTURE(high);
      adc_fixture const             f{u575(), {}, true, true};
      std::vector<core::log_record> logged;
      auto const                    sink = recorder(f, logged);
      downstream_scan(f, ovrmod | cont | dmngt_circular | awd1en | awd1sgl | awd1ch(5));
      f.write("ADC1", "ADC_SQR1", 5u << 6);
      f.write("ADC1", "ADC_LTR1", low);
      f.write("ADC1", "ADC_HTR1", awdfilt1(filter) | high);
      downstream_dma(f);
      auto const start = start_scan(f);
      f.run_until(start + 20 * conversion_cycles * adc_cycle_ps);
      CHECK(buffer_words(f, 10) == std::vector<std::uint32_t>(10, scan_code(3)));
      CHECK(f.isr("AWD1") == (high == 0 or low > 0 ? 1u : 0u));
      CHECK(logged.empty());
    }
  }
}

TEST_CASE(
    "a channel converted with its PCSEL bit clear logs once and converts, a model_error when "
    "strict")
{
  {
    adc_fixture const             f;
    std::vector<core::log_record> logged;
    auto const                    sink = recorder(f, logged);
    f.enable();
    f.write("ADC1", "ADC_CFGR1", res12);
    f.write("ADC1", "ADC_PCSEL", all_channels & ~(1u << 5));
    CHECK(watched(f, 6, in_window) == 0);
    CHECK(logged.empty());
    CHECK(watched(f, 5, in_window) == 0);
    REQUIRE(logged.size() == 1);
    CHECK(logged[0].reg == "ADC_PCSEL");
    CHECK(logged[0].message.contains("channel 5"));
    f.port().drive(5, in_window);
    f.start(5);
    f.settle();
    CHECK(f.cpu_read("ADC_DR") == 1000);
    CHECK(logged.size() == 1);
  }
  adc_fixture const f{u575(), {}, true, true};
  f.enable();
  f.write("ADC1", "ADC_PCSEL", 0);
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  CHECK_THROWS_AS(
      static_cast<void>(
          f.target->mem().write(f.at("ADC1", "ADC_CR"), 4, advregen | aden | adstart)),
      popcorn::model_error);
  CHECK(f.cr("ADSTART") == 0);
}

TEST_CASE("an LPTIM1_CH1 pin never reaches the ADC trigger of that name, fresh or restored")
{
  auto const pin_high_converts = [](adc_fixture const& f) {
    auto* const port = f.model_of<stm32::gpio_port>("GPIOB");
    REQUIRE(port != nullptr);
    f.put("RCC", "RCC_AHB2ENR1", "GPIOBEN", 1);
    f.put("GPIOB", "GPIO_AFRL", "AFSEL2", 1);
    f.put("GPIOB", "GPIO_MODER", "MODE2", 2);
    port->drive(2, true);
    f.run_until(f.now() + 2 * scan_ps);
    return f.isr("EOC") != 0;
  };
  adc_fixture const fresh;
  downstream_scan(fresh, ovrmod | exten_rising | extsel(18));
  static_cast<void>(start_scan(fresh));
  auto const saved = fresh.target->snapshot();
  CHECK_FALSE(pin_high_converts(fresh));

  adc_fixture const restored;
  restored.target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK_FALSE(pin_high_converts(restored));
}

TEST_CASE(
    "ADC12RST mid-conversion drops the end event and the EOC line, the stale end does nothing")
{
  adc_fixture const f;
  f.write("ADC12", "ADC12_CCR", vrefen);
  f.enable();
  f.write("ADC1", "ADC_IER", 1u << 2);
  f.write("ADC1", "ADC_CR", advregen | adstart);
  f.settle();
  REQUIRE(f.isr("EOC") == 1);
  REQUIRE(pending(f));
  static_cast<void>(f.cpu_read("ADC_DR"));
  f.write("ADC1", "ADC_CR", advregen | adstart);
  REQUIRE(f.cr("ADSTART") == 1);
  unpend(f);
  rcc_reset_pulse(f, "RCC_AHB2RSTR1", "ADC12RST");
  CHECK(f.read("ADC_CR") == 0x2000'0000);
  CHECK(f.read("ADC_ISR") == 0);
  f.settle();
  CHECK(f.read("ADC_ISR") == 0);
  CHECK_FALSE(pending(f));
}

TEST_CASE("the ADC1 and ADC12 state mid-scan saves the bytes captured before the template")
{
  constexpr auto expected_adc = std::to_array<unsigned char>(
      {0x3c, 0x02, 0x00, 0x00, 0x12, 0x67, 0x65, 0x6e, 0x65, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x6e,
       0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x72, 0x65, 0x61, 0x64, 0x79,
       0x5f, 0x67, 0x65, 0x6e, 0x65, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x73, 0x74, 0x61, 0x72, 0x74, 0x5f, 0x70, 0x73, 0x00,
       0x20, 0x0e, 0x7b, 0x10, 0x00, 0x00, 0x00, 0x00, 0x12, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x5f,
       0x68, 0x7a, 0x00, 0x00, 0x24, 0xf4, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x64, 0x69, 0x76,
       0x69, 0x64, 0x65, 0x72, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x68,
       0x65, 0x6c, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x73, 0x75,
       0x6d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x63, 0x6f, 0x6e, 0x76,
       0x65, 0x72, 0x74, 0x69, 0x6e, 0x67, 0x00, 0x01, 0x08, 0x77, 0x61, 0x69, 0x74, 0x69, 0x6e,
       0x67, 0x5f, 0x63, 0x6c, 0x6f, 0x63, 0x6b, 0x00, 0x00, 0x10, 0x72, 0x61, 0x6e, 0x6b, 0x00,
       0x03, 0x00, 0x00, 0x00, 0x10, 0x73, 0x75, 0x62, 0x67, 0x72, 0x6f, 0x75, 0x70, 0x5f, 0x6c,
       0x65, 0x66, 0x74, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x64, 0x61, 0x74, 0x61, 0x00, 0x10,
       0x00, 0x00, 0x00, 0x12, 0x30, 0x00, 0x22, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x08, 0x64, 0x6d, 0x61, 0x5f, 0x73, 0x74, 0x6f, 0x70, 0x70, 0x65, 0x64, 0x00, 0x00, 0x10,
       0x66, 0x69, 0x6c, 0x74, 0x65, 0x72, 0x5f, 0x63, 0x6f, 0x75, 0x6e, 0x74, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x04, 0x65, 0x64, 0x67, 0x65, 0x73, 0x00, 0xb1, 0x00, 0x00, 0x00, 0x03, 0x30,
       0x00, 0x53, 0x00, 0x00, 0x00, 0x08, 0x70, 0x65, 0x6e, 0x64, 0x69, 0x6e, 0x67, 0x00, 0x00,
       0x08, 0x66, 0x61, 0x6c, 0x6c, 0x69, 0x6e, 0x67, 0x00, 0x00, 0x08, 0x72, 0x65, 0x70, 0x6f,
       0x73, 0x74, 0x65, 0x64, 0x00, 0x00, 0x10, 0x73, 0x65, 0x6c, 0x65, 0x63, 0x74, 0x69, 0x6f,
       0x6e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x67, 0x65, 0x6e, 0x65, 0x72, 0x61, 0x74, 0x69,
       0x6f, 0x6e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x70, 0x73, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x31, 0x00, 0x53, 0x00, 0x00,
       0x00, 0x08, 0x70, 0x65, 0x6e, 0x64, 0x69, 0x6e, 0x67, 0x00, 0x00, 0x08, 0x66, 0x61, 0x6c,
       0x6c, 0x69, 0x6e, 0x67, 0x00, 0x00, 0x08, 0x72, 0x65, 0x70, 0x6f, 0x73, 0x74, 0x65, 0x64,
       0x00, 0x00, 0x10, 0x73, 0x65, 0x6c, 0x65, 0x63, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x12, 0x67, 0x65, 0x6e, 0x65, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x70, 0x73, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x65, 0x64, 0x67, 0x65, 0x5f, 0x67, 0x65, 0x6e,
       0x65, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x65, 0x6e, 0x64, 0x5f, 0x70, 0x73, 0x00, 0x20, 0x0e, 0x7b, 0x10, 0x00, 0x00,
       0x00, 0x00, 0x12, 0x64, 0x75, 0x65, 0x5f, 0x65, 0x6e, 0x64, 0x5f, 0x70, 0x73, 0x00, 0x80,
       0x4b, 0xf4, 0x12, 0x00, 0x00, 0x00, 0x00, 0x12, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x69, 0x6e,
       0x67, 0x5f, 0x68, 0x73, 0x00, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x63,
       0x6f, 0x6e, 0x76, 0x65, 0x72, 0x73, 0x69, 0x6f, 0x6e, 0x5f, 0x68, 0x73, 0x00, 0xa6, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x64, 0x75, 0x65, 0x5f, 0x63, 0x6f, 0x75, 0x6e,
       0x74, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x72, 0x61, 0x74, 0x69,
       0x6f, 0x5f, 0x63, 0x6f, 0x75, 0x6e, 0x74, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00});
  constexpr auto    expected_common = std::to_array<unsigned char>({0x05, 0x00, 0x00, 0x00, 0x00});
  adc_fixture const f;
  downstream_scan(f, ovrmod);
  auto const start = start_scan(f);
  f.run_until(start + scan_eoc(2) + scan_ps / 100);
  std::vector<std::byte> adc_bytes;
  f.target->model("ADC1")->save(adc_bytes);
  std::vector<std::byte> common_bytes;
  f.target->model("ADC12")->save(common_bytes);
  CHECK(std::ranges::equal(adc_bytes, expected_adc, {}, [](std::byte b) {
    return std::to_integer<unsigned char>(b);
  }));
  CHECK(std::ranges::equal(common_bytes, expected_common, {}, [](std::byte b) {
    return std::to_integer<unsigned char>(b);
  }));
}

TEST_CASE("bonded_channels() is the description's mask, every external channel without one")
{
  auto       description = u575();
  auto const adc1        = std::ranges::find(
      description.peripherals, std::string_view{"ADC1"}, &popcorn::peripheral_desc::name);
  REQUIRE(adc1 != description.peripherals.end());
  {
    adc_fixture const f{description};
    REQUIRE(adc1->bonded_channels.has_value());
    CHECK(f.port().bonded_channels(stm32::analog_bank::a) == *adc1->bonded_channels);
    CHECK(
        f.port().bonded_channels(stm32::analog_bank::a)
        == f.port().external_channels(stm32::analog_bank::a));
  }
  adc1->bonded_channels = 0x0000'0060;
  {
    adc_fixture const f{description};
    CHECK(f.port().bonded_channels(stm32::analog_bank::a) == 0x0000'0060);
  }
  adc1->bonded_channels.reset();
  adc_fixture const f{description};
  CHECK(f.port().bonded_channels(stm32::analog_bank::a) == 0x0003'fffe);
}

TEST_CASE("a bonded_channels mask naming an internal channel throws config_error")
{
  auto       description = u575();
  auto const adc1        = std::ranges::find(
      description.peripherals, std::string_view{"ADC1"}, &popcorn::peripheral_desc::name);
  REQUIRE(adc1 != description.peripherals.end());
  adc1->bonded_channels = 0x0000'0001;
  CHECK_THROWS_AS(adc_fixture{description}, popcorn::config_error);
}

TEST_CASE(
    "the U575 ADCs have bank A only: bank B is a config_error, its masks 0, "
    "a bonded_channels_b mask throws")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  for(std::uint8_t channel : {0, 1, 5, 17})
  {
    CAPTURE(channel);
    CHECK_THROWS_AS(
        f.port().drive({channel, stm32::analog_bank::b}, 2'000'000), popcorn::config_error);
    CHECK_THROWS_AS(
        static_cast<void>(f.port().input({channel, stm32::analog_bank::b})), popcorn::config_error);
  }
  CHECK(f.port().input(5) == 1'000'000);
  CHECK(f.port().external_channels(stm32::analog_bank::b) == 0);
  CHECK(f.port().bonded_channels(stm32::analog_bank::b) == 0);

  auto       description = u575();
  auto const adc1        = std::ranges::find(
      description.peripherals, std::string_view{"ADC1"}, &popcorn::peripheral_desc::name);
  REQUIRE(adc1 != description.peripherals.end());
  CHECK_FALSE(adc1->bonded_channels_b.has_value());
  adc1->bonded_channels_b = 0;
  CHECK_NOTHROW(adc_fixture{description});
  adc1->bonded_channels_b = 0x0000'0002;
  CHECK_THROWS_AS(adc_fixture{description}, popcorn::config_error);
}

TEST_CASE(
    "a TIM1 CC1 trigger 1.75 us after the last, its conversion over at 1.5625 us, starts each "
    "time, the rise in one core cycle with the end, the fall given ahead of the machine time, U5")
{
  for(auto const edge : {exten_rising, exten_falling})
  {
    CAPTURE(edge);
    adc_fixture const f;
    f.port().drive(5, 1'000'000);
    f.enable();
    f.write("ADC1", "ADC_CFGR1", ovrmod | edge | extsel(0));
    f.write("ADC1", "ADC_SQR1", 5u << 6);
    f.write("ADC1", "ADC_CR", advregen | aden | adstart);
    f.put("RCC", "RCC_APB2ENR", "TIM1EN", 1);
    f.write("TIM1", "ARR", 6);
    f.write("TIM1", "CCR1", 1);
    f.write("TIM1", "EGR", 1);
    f.write("TIM1", "SR", 0);
    auto const from = f.now();
    f.put("TIM1", "CR1", "CEN", 1);
    constexpr std::uint64_t    tick = 250'000;
    std::vector<std::uint32_t> sampled;
    for(std::uint64_t k = 0; k < 20; ++k)
    {
      f.run_until(from + (1 + 7 * k + 4) * tick);
      sampled.push_back(f.isr("EOSMP"));
      f.write("ADC1", "ADC_ISR", eosmp);
      static_cast<void>(f.cpu_read("ADC_DR"));
    }
    CHECK(sampled == std::vector<std::uint32_t>(20, 1u));
  }
}

TEST_CASE(
    "a TIM1 CC1 falling edge 0.25 timer clock before the end of the previous conversion, given "
    "ahead of the machine time, is ignored as busy, the edge after the end starts, U5")
{
  for(auto const cpi : {1.0, 4.0})
    for(std::uint32_t const ccr : {1u, 2u, 3u, 4u})
    {
      CAPTURE(cpi);
      CAPTURE(ccr);
      adc_fixture const f{u575(), {}, true, false, cpi};
      f.port().drive(5, 1'000'000);
      f.enable();
      f.write("ADC1", "ADC_CFGR1", ovrmod | exten_falling | extsel(0));
      f.write("ADC1", "ADC_SQR1", 5u << 6);
      f.write("ADC1", "ADC_CR", advregen | aden | adstart);
      f.put("RCC", "RCC_APB2ENR", "TIM1EN", 1);
      f.write("TIM1", "ARR", 5);
      f.write("TIM1", "CCR1", ccr);
      f.write("TIM1", "EGR", 1);
      f.write("TIM1", "SR", 0);
      auto const from = f.now();
      f.put("TIM1", "CR1", "CEN", 1);
      constexpr std::uint64_t    tick = 250'000;
      std::vector<std::uint32_t> sampled;
      std::vector<std::uint32_t> second;
      for(std::uint64_t k = 0; k < 20; ++k)
      {
        f.run_until(from + (ccr + 12 * k + 4) * tick);
        sampled.push_back(f.isr("EOSMP"));
        f.write("ADC1", "ADC_ISR", eosmp);
        static_cast<void>(f.cpu_read("ADC_DR"));
        f.run_until(from + (ccr + 12 * k + 10) * tick);
        second.push_back(f.isr("EOSMP"));
      }
      CHECK(sampled == std::vector<std::uint32_t>(20, 1u));
      CHECK(second == std::vector<std::uint32_t>(20, 0u));
    }
}

TEST_CASE(
    "a falling edge pending ahead of the machine time survives a snapshot, starts nothing after "
    "ADSTP, ADC12RST drops it, U5")
{
  auto const pend = [](adc_fixture const& f) {
    f.port().drive(5, 1'000'000);
    f.enable();
    f.write("ADC1", "ADC_CFGR1", ovrmod | exten_falling | extsel(0));
    f.write("ADC1", "ADC_SQR1", 5u << 6);
    f.write("ADC1", "ADC_CR", advregen | aden | adstart);
    f.put("RCC", "RCC_CFGR2", "PPRE2", 5);
    f.put("RCC", "RCC_APB2ENR", "TIM1EN", 1);
    f.write("TIM1", "ARR", 6);
    f.write("TIM1", "CCR1", 1);
    f.write("TIM1", "EGR", 1);
    f.write("TIM1", "SR", 0);
    auto const from = f.now();
    f.put("TIM1", "CR1", "CEN", 1);
    return from;
  };
  constexpr std::uint64_t tick = 500'000;
  adc_fixture const       f;
  auto const              from = pend(f);
  f.run_until(from + tick + tick / 2);
  auto const saved  = f.target->snapshot();
  auto const starts = [&](adc_fixture const& g) {
    CHECK(g.isr("EOSMP") == 0);
    g.run_until(from + 4 * tick);
    CHECK(g.isr("EOSMP") == 1);
  };
  starts(f);
  f.target->restore(saved);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  f.run_until(from + 4 * tick);
  CHECK(f.isr("EOSMP") == 0);
  adc_fixture const other;
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  starts(other);

  f.target->restore(saved);
  rcc_reset_pulse(f, "RCC_AHB2RSTR1", "ADC12RST");
  f.write("ADC1", "ADC_CFGR1", ovrmod | exten_falling | extsel(0));
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  f.enable();
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  f.run_until(from + 4 * tick);
  CHECK(f.isr("EOSMP") == 0);
}

namespace
{
constexpr std::uint64_t slow_tick = 2'000'000;

auto slow_tim1(adc_fixture const& f, std::uint32_t reload) -> std::uint64_t
{
  f.put("RCC", "RCC_CFGR2", "PPRE2", 7);
  f.put("RCC", "RCC_APB2ENR", "TIM1EN", 1);
  f.write("TIM1", "ARR", reload);
  f.write("TIM1", "CCR1", 1);
  f.write("TIM1", "EGR", 1);
  f.write("TIM1", "SR", 0);
  return f.now();
}
}

TEST_CASE(
    "a falling edge pending ahead of the machine time starts nothing once EXTEN detects rising "
    "edges only, U5")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", ovrmod | exten_falling | extsel(0));
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  auto const from = slow_tim1(f, 9);
  f.put("TIM1", "CR1", "CEN", 1);
  f.run_until(from + slow_tick + slow_tick / 2);
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  f.write("ADC1", "ADC_CFGR1", ovrmod | exten_rising | extsel(0));
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  f.run_until(from + 3 * slow_tick);
  CHECK(f.isr("EOSMP") == 0);
}

TEST_CASE(
    "a falling edge whose ADC1 two-rank sequence ends in the same core cycle, its end posted "
    "after the edge, starts the next sequence each time, U5")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.port().drive(6, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_SMPR1", 3u << 15);
  f.write("ADC1", "ADC_CFGR1", ovrmod | exten_falling | extsel(0));
  f.write("ADC1", "ADC_SQR1", 1u | (5u << 6) | (6u << 12));
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  auto const from = slow_tim1(f, 1);
  f.put("TIM1", "CR1", "CEN", 1);
  std::vector<std::uint32_t> sampled;
  for(std::uint64_t k = 0; k < 20; ++k)
  {
    f.run_until(from + (2 + 2 * k) * slow_tick + 1'750'000);
    sampled.push_back(f.isr("EOSMP"));
    f.run_until(from + (2 + 2 * k) * slow_tick + 3'000'000);
    f.write("ADC1", "ADC_ISR", eosmp);
    while(f.isr("EOC") != 0)
    {
      static_cast<void>(f.cpu_read("ADC_DR"));
    }
  }
  CHECK(sampled == std::vector<std::uint32_t>(20, 1u));
}

TEST_CASE(
    "two CC1G falling edges 1.75 us apart, both ahead of the machine time, each start a "
    "conversion, U5")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", ovrmod | exten_falling | extsel(0));
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  static_cast<void>(slow_tim1(f, 99));
  auto const first = f.now();
  f.write("TIM1", "EGR", 1u << 1);
  f.run_until(first + 1'750'000);
  auto const second = f.now();
  f.write("TIM1", "EGR", 1u << 1);
  f.run_until(first + slow_tick + us);
  CHECK(f.isr("EOSMP") == 1);
  f.write("ADC1", "ADC_ISR", eosmp);
  static_cast<void>(f.cpu_read("ADC_DR"));
  f.run_until(second + slow_tick + us);
  CHECK(f.isr("EOSMP") == 1);
}

namespace
{
constexpr std::uint64_t tim1_tick = 250'000;

auto tim1_flagged(adc_fixture const& f) -> std::uint64_t
{
  f.put("RCC", "RCC_APB2ENR", "TIM1EN", 1);
  f.write("TIM1", "ARR", 99);
  f.write("TIM1", "CCR1", 30);
  f.write("TIM1", "EGR", 1);
  f.write("TIM1", "SR", 0);
  auto const from = f.now();
  f.put("TIM1", "CR1", "CEN", 1);
  f.run_until(from + 105 * tim1_tick);
  f.write("TIM1", "SR", ~1u);
  return from;
}

auto tim1_due(adc_fixture const& f) -> std::optional<std::int64_t>
{
  if(popcorn::testing::saved_integer(*f.target, "TIM1", "scheduled") == 0)
  {
    return std::nullopt;
  }
  return popcorn::testing::saved_integer(*f.target, "TIM1", "due_ps");
}

void listening_to_tim1_cc1(adc_fixture const& f)
{
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", ovrmod | exten_rising | extsel(0));
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
}
}

TEST_CASE(
    "TIM1 schedules its flagged CC1 match from the ADSTART write that makes ADC1 listen to "
    "tim1_cc1 and only its wrap after ADSTP, U5")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", ovrmod | exten_rising | extsel(0));
  f.write("ADC1", "ADC_SQR1", 5u << 6);
  auto const from = tim1_flagged(f);
  CHECK(tim1_due(f) == static_cast<std::int64_t>(from + 200 * tim1_tick));
  f.write("ADC1", "ADC_CR", advregen | aden | adstart);
  CHECK(tim1_due(f) == static_cast<std::int64_t>(from + 130 * tim1_tick));
  f.write("ADC1", "ADC_CR", advregen | aden | adstp);
  CHECK(tim1_due(f) == static_cast<std::int64_t>(from + 200 * tim1_tick));
}

TEST_CASE(
    "a snapshot of ADC1 listening to tim1_cc1, restored into a machine whose TIM1 ran with no "
    "listener, converts at the next CC1 match, U5")
{
  adc_fixture const a;
  listening_to_tim1_cc1(a);
  auto const from = tim1_flagged(a);
  a.write("ADC1", "ADC_ISR", eosmp);
  static_cast<void>(a.cpu_read("ADC_DR"));
  REQUIRE(a.isr("EOSMP") == 0);
  auto const        saved = a.target->snapshot();
  adc_fixture const b;
  static_cast<void>(tim1_flagged(b));
  CHECK(tim1_due(b) != tim1_due(a));
  b.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  b.run_until(from + 130 * tim1_tick + us);
  CHECK(b.isr("EOSMP") == 1);
}

TEST_CASE(
    "after a machine reset of ADC1 listening to tim1_cc1, TIM1 run again with CC1IF set "
    "schedules only its wrap, U5")
{
  adc_fixture const f;
  listening_to_tim1_cc1(f);
  auto const first = tim1_flagged(f);
  REQUIRE(tim1_due(f) == static_cast<std::int64_t>(first + 130 * tim1_tick));
  f.target->reset(popcorn::reset_kind::software);
  auto const from = tim1_flagged(f);
  CHECK(tim1_due(f) == static_cast<std::int64_t>(from + 200 * tim1_tick));
}

TEST_CASE(
    "a TIM1 CC1 match that the next update's ARR or CCR1 preload makes reachable converts with "
    "UIF left set and no TIM1 access after the write, U5")
{
  for(bool const arr_leg : {true, false})
  {
    CAPTURE(arr_leg);
    adc_fixture const f;
    listening_to_tim1_cc1(f);
    f.put("RCC", "RCC_APB2ENR", "TIM1EN", 1);
    f.write("TIM1", "CR1", arr_leg ? 0x80u : 0u);
    f.write("TIM1", "TIM1_CCMR1_ALTERNATE1", arr_leg ? 0u : 1u << 3);
    f.write("TIM1", "ARR", arr_leg ? 20u : 99u);
    f.write("TIM1", "CCR1", arr_leg ? 30u : 150u);
    f.write("TIM1", "EGR", 1);
    f.write("TIM1", "SR", 0);
    auto const from = f.now();
    f.write("TIM1", "CR1", arr_leg ? 0x81u : 1u);
    f.run_until(from + (arr_leg ? 25u : 110u) * tim1_tick);
    REQUIRE(f.isr("EOSMP") == 0);
    f.write("TIM1", arr_leg ? "ARR" : "CCR1", arr_leg ? 99u : 30u);
    auto const update = arr_leg ? 42u : 200u;
    CHECK(tim1_due(f) == static_cast<std::int64_t>(from + update * tim1_tick));
    f.run_until(from + (update + 30) * tim1_tick + us);
    CHECK(f.isr("EOSMP") == 1);
  }
}

TEST_CASE(
    "the U575 ADC1 pad table holds every external channel, one missing throws config_error naming "
    "it, no table attaches, its drive and input throw naming channel_pins and IN5 converts 0")
{
  auto       description = u575();
  auto const adc1        = std::ranges::find(
      description.peripherals, std::string_view{"ADC1"}, &popcorn::peripheral_desc::name);
  REQUIRE(adc1 != description.peripherals.end());
  REQUIRE(adc1->channel_pins.has_value());
  CHECK_NOTHROW(adc_fixture{description});
  std::erase_if(
      *adc1->channel_pins, [](popcorn::adc_pad_desc const& pad) { return pad.channel == 5; });
  CHECK_THROWS_WITH_AS(
      adc_fixture{description}, doctest::Contains("channel_pins.5"), popcorn::config_error);
  adc1->channel_pins.reset();
  CHECK_NOTHROW(adc_fixture{description});
  adc_fixture const bare{description};
  CHECK_THROWS_WITH_AS(
      bare.port().drive(5, 1'000'000), doctest::Contains("channel_pins.5"), popcorn::config_error);
  CHECK_THROWS_WITH_AS(
      static_cast<void>(bare.port().input(5)), doctest::Contains("channel_pins.5"),
      popcorn::config_error);
  bare.enable();
  bare.start(5);
  bare.settle();
  CHECK(bare.read("ADC_DR") == 0);
}

TEST_CASE(
    "a TIM1 CC1 edge just under the conversion length after the last is ignored as busy, the "
    "next one starts, rising or falling, U5")
{
  struct leg
  {
    std::uint32_t reload;
    std::uint32_t conversions;
  };
  for(auto const& [reload, conversions] : std::array{
          leg{5, 10},
          leg{4, 12}
  })
  {
    for(auto const edge : {exten_rising, exten_falling})
    {
      CAPTURE(reload);
      CAPTURE(edge);
      adc_fixture const f;
      f.port().drive(5, 1'000'000);
      f.enable();
      f.write("ADC1", "ADC_CFGR1", ovrmod | edge | extsel(0));
      f.write("ADC1", "ADC_SQR1", 5u << 6);
      f.write("ADC1", "ADC_CR", advregen | aden | adstart);
      f.put("RCC", "RCC_APB2ENR", "TIM1EN", 1);
      f.write("TIM1", "ARR", reload);
      f.write("TIM1", "CCR1", 1);
      f.write("TIM1", "EGR", 1);
      f.write("TIM1", "SR", 0);
      auto const from = f.now();
      f.put("TIM1", "CR1", "CEN", 1);
      constexpr std::uint64_t tick    = 250'000;
      std::uint32_t           started = 0;
      for(std::uint64_t k = 0; k < 120; ++k)
      {
        f.run_until(from + (k + 1) * tick);
        if(f.isr("EOC") != 0)
        {
          ++started;
          static_cast<void>(f.cpu_read("ADC_DR"));
        }
      }
      CHECK(started == conversions);
    }
  }
}

TEST_CASE(
    "a machine reset forgets the end of the last conversion, an early TIM15 trigger converts, U5")
{
  adc_fixture const f;
  downstream_scan(f, ovrmod | exten_rising | extsel(14));
  static_cast<void>(tim15_trgo(f, 0, 3'999));
  static_cast<void>(start_scan(f));
  f.run_until(f.now() + 6 * ms);
  REQUIRE(f.isr("EOS") == 1);
  f.target->reset();
  f.set("pc", sym("rcc_ll", "idle"));
  f.hsi16();
  f.put("RCC", "RCC_AHB2ENR1", "ADC12EN", 1);
  f.write("ADC1", "ADC_PCSEL", all_channels);
  downstream_scan(f, ovrmod | exten_rising | extsel(14));
  auto const start = tim15_trgo(f, 0, 3'999);
  static_cast<void>(start_scan(f));
  REQUIRE(start + ms + latency + scan_ps < 5 * ms);
  f.run_until(start + ms + latency + scan_ps);
  CHECK(f.isr("EOS") == 1);
}

TEST_CASE("an SMPR write during a conversion leaves the end of the running conversion")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", cont | ovrmod);
  f.write("ADC1", "ADC_SMPR1", 7u << 15);
  auto const start = f.now();
  f.start(5);
  f.run_until(start + 20 * us);
  f.write("ADC1", "ADC_SMPR1", 2u << 15);
  f.run_until(start + 831 * adc_cycle_ps - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(start + 831 * adc_cycle_ps);
  CHECK(f.isr("EOC") == 1);
  static_cast<void>(f.cpu_read("ADC_DR"));
  CHECK(f.isr("EOC") == 0);
  f.run_until(start + (831 + 29) * adc_cycle_ps - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(start + (831 + 29) * adc_cycle_ps);
  CHECK(f.isr("EOC") == 1);
}

TEST_CASE("an SMPR write during oversampling leaves the sample times of the running conversion")
{
  adc_fixture const f;
  auto const        start = slow_oversampling(f);
  f.run_until(start + 2 * slow_sample);
  f.write("ADC1", "ADC_SMPR1", 2u << 15);
  f.run_until(start + 3 * slow_sample + slow_window + 50 * us);
  f.port().drive(5, 2'000'000);
  f.run_until(start + 8 * slow_sample - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(start + 8 * slow_sample);
  REQUIRE(f.isr("EOC") == 1);
  CHECK(f.read("ADC_DR") == 4 * one_volt + 4 * two_volts);
}

namespace
{
struct continuous_timing
{
  std::uint64_t first;
  std::uint64_t period;
};

auto continuous_timing_of(std::uint32_t smpr, std::uint32_t cfgr) -> continuous_timing
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", cfgr);
  f.write("ADC1", "ADC_SMPR1", smpr);
  auto const start = f.now();
  f.start(5);
  auto const wait = [&] {
    for(std::uint64_t at = f.now() + adc_cycle_ps / 2;; at += adc_cycle_ps / 2)
    {
      f.run_until(at);
      if(f.isr("EOC") == 1)
      {
        return at;
      }
    }
  };
  auto const first = wait();
  static_cast<void>(f.cpu_read("ADC_DR"));
  auto const second = wait();
  return {first - start, second - first};
}
}

TEST_CASE("a RES write during a conversion leaves the end of the running conversion")
{
  constexpr std::uint32_t res12 = 1u << 3;
  auto const              old   = continuous_timing_of(7u << 15, cont | ovrmod);
  auto const              fresh = continuous_timing_of(7u << 15, cont | ovrmod | res12);
  REQUIRE(fresh.period < old.period);
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", cont | ovrmod);
  f.write("ADC1", "ADC_SMPR1", 7u << 15);
  auto const start = f.now();
  f.start(5);
  f.run_until(start + 20 * us);
  f.write("ADC1", "ADC_CFGR1", cont | ovrmod | res12);
  f.run_until(start + old.first - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(start + old.first);
  REQUIRE(f.isr("EOC") == 1);
  static_cast<void>(f.cpu_read("ADC_DR"));
  f.run_until(start + old.first + fresh.period - adc_cycle_ps);
  CHECK(f.isr("EOC") == 0);
  f.run_until(start + old.first + fresh.period);
  CHECK(f.isr("EOC") == 1);
}

TEST_CASE(
    "a snapshot taken after an SMPR write during a conversion keeps its end and its next start")
{
  adc_fixture const f;
  f.port().drive(5, 1'000'000);
  f.enable();
  f.write("ADC1", "ADC_CFGR1", cont | ovrmod);
  f.write("ADC1", "ADC_SMPR1", 7u << 15);
  auto const start = f.now();
  f.start(5);
  f.run_until(start + 20 * us);
  f.write("ADC1", "ADC_SMPR1", 2u << 15);
  auto const        saved = f.target->snapshot();
  adc_fixture const g;
  g.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(live_state(g).due_end_ps == start + 831 * adc_cycle_ps);
  CHECK(live_state(g).conversion_hs == live_state(f).conversion_hs);
  CHECK(live_state(g).sampling_hs == live_state(f).sampling_hs);
  CHECK(live_state(g).sampling_hs != 0);
  CHECK(live_state(g).due_count == 1);
  CHECK(live_state(g).ratio_count == 1);
  g.run_until(start + 831 * adc_cycle_ps - us);
  CHECK(g.isr("EOC") == 0);
  g.run_until(start + 831 * adc_cycle_ps);
  REQUIRE(g.isr("EOC") == 1);
  static_cast<void>(g.cpu_read("ADC_DR"));
  g.run_until(start + (831 + 29) * adc_cycle_ps - us);
  CHECK(g.isr("EOC") == 0);
  g.run_until(start + (831 + 29) * adc_cycle_ps);
  CHECK(g.isr("EOC") == 1);
}

TEST_CASE("an OVSR write during oversampling leaves the sample count of the running conversion")
{
  adc_fixture const f;
  auto const        start = slow_oversampling(f);
  f.run_until(start + 2 * slow_sample);
  f.write("ADC1", "ADC_CFGR2", (3u << 16) | 1u);
  f.run_until(start + 5 * slow_sample + slow_window + 50 * us);
  f.port().drive(5, 2'000'000);
  f.run_until(start + 8 * slow_sample - us);
  CHECK(f.isr("EOC") == 0);
  f.run_until(start + 8 * slow_sample);
  REQUIRE(f.isr("EOC") == 1);
  CHECK(f.read("ADC_DR") == 6 * one_volt + 2 * two_volts);
}
