#pragma once

#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/stm32/ramcfg.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ramcfg_cases
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::icount;
using popcorn::part_description;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::stm32_fixture;
using popcorn::testing::sym;

constexpr std::uint32_t ecce       = 1u << 0;
constexpr std::uint32_t ale        = 1u << 4;
constexpr std::uint32_t sramer     = 1u << 8;
constexpr std::uint32_t seie       = 1u << 0;
constexpr std::uint32_t deie       = 1u << 1;
constexpr std::uint32_t eccnmi     = 1u << 3;
constexpr std::uint32_t sedc       = 1u << 0;
constexpr std::uint32_t ded        = 1u << 1;
constexpr std::uint32_t irq        = 5;
constexpr std::uint32_t icsr       = 0xE000'ED04;
constexpr std::uint32_t nmipendset = 1u << 31;

struct rig_spec
{
  std::string_view firmware;
  auto (*desc)() -> part_description const&;
  std::string_view         reset_reg;
  std::vector<unsigned>    plain;
  std::vector<unsigned>    ecc;
  std::vector<std::string> ecc_names;
  bool                     wait_states;
  std::uint32_t            address;
};

auto the_rig() -> rig_spec const&;

struct bench
{
  rig_spec const&                spec;
  std::unique_ptr<stm32_fixture> f;
  std::vector<core::log_record>  logged;
  core::hook_handle              sink;

  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;

  explicit bench(bool strict = false) : spec{the_rig()}
  {
    auto options               = popcorn::testing::stm32_options();
    options.strict_peripherals = strict;
    f = std::make_unique<stm32_fixture>(spec.desc(), spec.firmware, std::move(options));
    f->set("pc", sym(spec.firmware, "idle"));
    attach();
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"AHB1ENR", "RAMCFGEN"}
    });
  }

  explicit bench(popcorn::testing::no_reset_t) : spec{the_rig()}
  {
    f = std::make_unique<stm32_fixture>(
        popcorn::testing::no_reset, spec.desc(), spec.firmware, popcorn::testing::stm32_options());
    attach();
  }

  void attach()
  {
    sink = f->target->add_log_sink([this](core::log_record const& record) {
      if(record.kind == core::log_kind::model_warning and record.peripheral == "RAMCFG")
      {
        logged.push_back(record);
      }
    });
  }

  [[nodiscard]] auto base() const -> popcorn::address
  {
    return f->target->peripheral("RAMCFG").description().base;
  }

  [[nodiscard]] auto name(unsigned group, std::string_view reg) const -> std::string
  {
    return "M" + std::to_string(group) + std::string{reg};
  }

  [[nodiscard]] auto at(unsigned group, std::string_view reg) const -> popcorn::address
  {
    auto const& desc  = f->target->peripheral("RAMCFG").description();
    auto const  found = popcorn::find_register(desc, name(group, reg));
    REQUIRE(found != nullptr);
    return desc.base + found->offset;
  }

  [[nodiscard]] auto read(unsigned group, std::string_view reg) const -> std::uint32_t
  {
    auto const value = f->target->mem().read(at(group, reg), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void write(unsigned group, std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at(group, reg), 4, value).has_value());
  }

  [[nodiscard]] auto try_write(unsigned group, std::string_view reg, std::uint32_t value) const
      -> bool
  {
    try
    {
      return f->target->mem().write(at(group, reg), 4, value).has_value();
    }
    catch(popcorn::model_error const&)
    {
      return false;
    }
  }

  [[nodiscard]] auto peek(unsigned group, std::string_view reg) const -> std::uint32_t
  {
    return f->target->peripheral("RAMCFG").peek(at(group, reg) - base());
  }

  auto store(unsigned group, std::string_view reg, std::uint32_t value) const -> popcorn::stop
  {
    constexpr std::uint32_t code = 0x2000'0100;
    REQUIRE(f->target->mem().write(code, 2, 0x6001).has_value());
    REQUIRE(f->target->mem().write(code + 2, 2, 0xbe00).has_value());
    f->set("r0", at(group, reg));
    f->set("r1", value);
    f->set("pc", code | 1u);
    return f->run_to_stop({.max_instructions = icount{4}});
  }

  void unlock_ecc(unsigned group) const
  {
    write(group, "ECCKEYR", 0xAE);
    write(group, "ECCKEYR", 0x75);
  }

  void unlock_erase(unsigned group) const
  {
    write(group, "ERKEYR", 0xCA);
    write(group, "ERKEYR", 0x53);
  }

  [[nodiscard]] auto injector() const -> stm32::ecc_error_injector&
  {
    auto* const found = f->model_of<stm32::ecc_error_injector>("RAMCFG");
    REQUIRE(found != nullptr);
    return *found;
  }

  void idle(std::uint64_t ps) const
  {
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{100'000'000},
                        .until_time       = vtime{f->target->virtual_clock().time().ps + ps}})
            .reason
        == stop_reason::time);
  }

  [[nodiscard]] auto encoded() const -> std::vector<std::byte>
  {
    return core::encode_snapshot(f->target->snapshot().data());
  }

  void pulse_reset() const
  {
    popcorn::testing::rcc_reset_pulse(*f, spec.reset_reg, "RAMCFGRST");
  }
};
}

TEST_CASE("RAMCFG registers of every SRAM reset to 0")
{
  ramcfg_cases::bench const b;
  for(auto const group : b.spec.ecc)
  {
    for(auto const reg : {"CR", "IER", "ISR", "SEAR", "DEAR", "ICR"})
    {
      CAPTURE(group);
      CAPTURE(reg);
      CHECK(b.read(group, reg) == 0);
    }
  }
  for(auto const group : b.spec.plain)
  {
    CHECK(b.read(group, "CR") == 0);
    CHECK(b.read(group, "ISR") == 0);
  }
  CHECK(b.peek(2, "WPR1") == 0);
  CHECK(b.peek(2, "WPR2") == 0);
}

TEST_CASE("measured, board-checks 21 row 12: M2CR, M2ISR and M2ERKEYR sit at 0x40, 0x48 and 0x68")
{
  ramcfg_cases::bench const b;
  CHECK(b.at(2, "CR") == b.base() + 0x40);
  CHECK(b.at(2, "ISR") == b.base() + 0x48);
  CHECK(b.at(2, "ERKEYR") == b.base() + 0x68);
  CHECK(b.base() == 0x4002'6000);
}

TEST_CASE("measured, board-checks 23 row E0: ECCE sets in software on the ECC SRAMs only")
{
  ramcfg_cases::bench const b;
  for(auto const group : b.spec.ecc)
  {
    CAPTURE(group);
    b.write(group, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
    CHECK(b.read(group, "CR") == (ramcfg_cases::ecce | ramcfg_cases::ale));
  }
  for(auto const group : b.spec.plain)
  {
    CAPTURE(group);
    b.write(group, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
    CHECK(b.read(group, "CR") == 0);
  }
}

TEST_CASE("ECCE clears only after the key sequence 0xAE then 0x75, inferred relock rules")
{
  ramcfg_cases::bench const b;
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == ramcfg_cases::ecce);
  b.write(2, "ECCKEYR", 0x75);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == ramcfg_cases::ecce);
  b.write(2, "ECCKEYR", 0xAE);
  b.write(2, "ECCKEYR", 0x11);
  b.write(2, "ECCKEYR", 0x75);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == ramcfg_cases::ecce);
  b.unlock_ecc(2);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == 0);
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(2, "ECCKEYR", 0x75);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == ramcfg_cases::ecce);
  b.unlock_ecc(2);
  b.write(2, "ECCKEYR", 0x00);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == ramcfg_cases::ecce);
}

TEST_CASE("inferred: the key registers read 0 and the ECC key of one SRAM does not unlock another")
{
  ramcfg_cases::bench const b;
  for(auto const group : b.spec.ecc)
  {
    CAPTURE(group);
    b.write(group, "ECCKEYR", 0xAE);
    CHECK(b.read(group, "ECCKEYR") == 0);
    CHECK(b.peek(group, "ECCKEYR") == 0);
    b.write(group, "ERKEYR", 0xCA);
    CHECK(b.read(group, "ERKEYR") == 0);
    CHECK(b.peek(group, "ERKEYR") == 0);
  }
  for(auto const group : b.spec.plain)
  {
    CAPTURE(group);
    b.write(group, "ERKEYR", 0xCA);
    CHECK(b.peek(group, "ERKEYR") == 0);
  }
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(3, "CR", ramcfg_cases::ecce);
  b.unlock_ecc(2);
  b.write(3, "CR", 0);
  CHECK(b.read(3, "CR") == ramcfg_cases::ecce);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == 0);
}

TEST_CASE("SRAMER with or without the erase key completes at once, SRAMBUSY reads 0")
{
  ramcfg_cases::bench const b;
  b.write(2, "CR", ramcfg_cases::sramer);
  CHECK(b.read(2, "CR") == 0);
  b.unlock_erase(2);
  b.write(2, "CR", ramcfg_cases::sramer);
  CHECK(b.read(2, "CR") == 0);
  CHECK(b.read(2, "ISR") == 0);
  b.write(1, "CR", ramcfg_cases::sramer);
  CHECK(b.read(1, "CR") == 0);
}

TEST_CASE("measured, board-checks 23 rows E1 and E2: an error sets its flag only with its IER bit")
{
  ramcfg_cases::bench const b;
  auto&                     hook = b.injector();
  hook.raise_ecc_error("SRAM2", b.spec.address, false);
  hook.raise_ecc_error("SRAM2", b.spec.address, true);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.read(2, "SEAR") == 0);
  CHECK(b.read(2, "DEAR") == 0);
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie);
  hook.raise_ecc_error("SRAM2", b.spec.address, true);
  CHECK(b.read(2, "ISR") == 0);
  hook.raise_ecc_error("SRAM2", b.spec.address, false);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
  CHECK(b.read(2, "ICR") == ramcfg_cases::sedc);
  CHECK(b.read(2, "SEAR") == b.spec.address);
  CHECK(b.read(2, "DEAR") == 0);
  b.write(2, "IER", ramcfg_cases::deie);
  hook.raise_ecc_error("SRAM2", b.spec.address + 4, true);
  CHECK(b.read(2, "ISR") == (ramcfg_cases::sedc | ramcfg_cases::ded));
  CHECK(b.read(2, "DEAR") == b.spec.address + 4);
}

TEST_CASE("SEAR and DEAR latch the address only with ALE set")
{
  ramcfg_cases::bench const b;
  auto&                     hook = b.injector();
  b.write(3, "CR", ramcfg_cases::ecce);
  b.write(3, "IER", ramcfg_cases::seie | ramcfg_cases::deie);
  hook.raise_ecc_error("SRAM3", b.spec.address, false);
  hook.raise_ecc_error("SRAM3", b.spec.address, true);
  CHECK(b.read(3, "ISR") == (ramcfg_cases::sedc | ramcfg_cases::ded));
  CHECK(b.read(3, "SEAR") == 0);
  CHECK(b.read(3, "DEAR") == 0);
}

TEST_CASE("measured, board-checks 23 row E14: with ECCE clear the hook changes nothing")
{
  ramcfg_cases::bench const b;
  auto&                     hook = b.injector();
  b.write(2, "CR", ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie | ramcfg_cases::deie | ramcfg_cases::eccnmi);
  hook.raise_ecc_error("SRAM2", b.spec.address, false);
  hook.raise_ecc_error("SRAM2", b.spec.address, true);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.read(2, "SEAR") == 0);
  CHECK(b.read(2, "DEAR") == 0);
  CHECK_FALSE(b.f->pending(ramcfg_cases::irq));
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  hook.raise_ecc_error("SRAM2", b.spec.address, false);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
}

TEST_CASE("the flag, address and clear registers ignore a CPU or host write")
{
  ramcfg_cases::bench const b;
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie | ramcfg_cases::deie);
  b.injector().raise_ecc_error("SRAM2", 0x1000, false);
  b.injector().raise_ecc_error("SRAM2", 0x2000, true);
  for(auto const reg : {"ISR", "SEAR", "DEAR"})
  {
    CAPTURE(reg);
    auto const before = b.read(2, reg);
    b.write(2, reg, 0xFFFF'FFFF);
    CHECK(b.read(2, reg) == before);
  }
  CHECK(b.read(2, "ISR") == (ramcfg_cases::sedc | ramcfg_cases::ded));
}

TEST_CASE("a snapshot taken with the maskable interrupt up restores the line, which CSEDC lowers")
{
  ramcfg_cases::bench const b;
  auto const                clear_pending = [](ramcfg_cases::bench const& m) {
    REQUIRE(m.f->target->mem().write(0xE000'E280, 4, 1u << ramcfg_cases::irq).has_value());
  };
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(2, "IER", ramcfg_cases::seie);
  b.injector().raise_ecc_error("SRAM2", 0, false);
  REQUIRE(b.f->pending(ramcfg_cases::irq));
  clear_pending(b);
  REQUIRE(b.f->pending(ramcfg_cases::irq));
  auto const bytes = b.encoded();

  ramcfg_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(
      ramcfg_cases::core::snapshot{ramcfg_cases::core::decode_snapshot(bytes)});
  clear_pending(fresh);
  CHECK(fresh.f->pending(ramcfg_cases::irq));
  fresh.write(2, "ICR", ramcfg_cases::sedc);
  clear_pending(fresh);
  CHECK_FALSE(fresh.f->pending(ramcfg_cases::irq));
}

TEST_CASE("a set SEDC blocks a further single error and a set DED a further double error")
{
  ramcfg_cases::bench const b;
  auto&                     hook = b.injector();
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie | ramcfg_cases::deie);
  hook.raise_ecc_error("SRAM2", 0x1000, false);
  hook.raise_ecc_error("SRAM2", 0x2000, false);
  CHECK(b.read(2, "SEAR") == 0x1000);
  hook.raise_ecc_error("SRAM2", 0x3000, true);
  hook.raise_ecc_error("SRAM2", 0x4000, true);
  CHECK(b.read(2, "DEAR") == 0x3000);
  b.write(2, "ICR", ramcfg_cases::sedc);
  CHECK(b.read(2, "ISR") == ramcfg_cases::ded);
  CHECK(b.read(2, "ICR") == ramcfg_cases::ded);
  hook.raise_ecc_error("SRAM2", 0x5000, false);
  CHECK(b.read(2, "SEAR") == 0x5000);
  b.write(2, "ICR", ramcfg_cases::ded);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
}

TEST_CASE("the hook refuses an SRAM without ECC and an unknown name")
{
  ramcfg_cases::bench const b;
  auto&                     hook = b.injector();
  CHECK_THROWS_AS(hook.raise_ecc_error("SRAM1", 0, false), popcorn::config_error);
  CHECK_THROWS_AS(hook.raise_ecc_error("SRAM9", 0, false), popcorn::config_error);
  for(auto const& name : b.spec.ecc_names)
  {
    CAPTURE(name);
    CHECK_NOTHROW(hook.raise_ecc_error(name, 0, false));
  }
}

TEST_CASE("the maskable interrupt follows SEIE and SEDC, DEIE and DED, and ECCNMI suppresses it")
{
  ramcfg_cases::bench const b;
  auto&                     hook = b.injector();
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(2, "IER", ramcfg_cases::seie);
  hook.raise_ecc_error("SRAM2", 0, true);
  CHECK_FALSE(b.f->pending(ramcfg_cases::irq));
  hook.raise_ecc_error("SRAM2", 0, false);
  CHECK(b.f->pending(ramcfg_cases::irq));
}

TEST_CASE("a double error with DEIE raises the maskable interrupt, with ECCNMI the NMI instead")
{
  ramcfg_cases::bench const maskable;
  maskable.write(2, "CR", ramcfg_cases::ecce);
  maskable.write(2, "IER", ramcfg_cases::deie);
  maskable.injector().raise_ecc_error("SRAM2", 0, true);
  CHECK(maskable.f->pending(ramcfg_cases::irq));

  ramcfg_cases::bench const nmi;
  nmi.write(2, "CR", ramcfg_cases::ecce);
  nmi.write(2, "IER", ramcfg_cases::deie | ramcfg_cases::eccnmi);
  nmi.injector().raise_ecc_error("SRAM2", 0, true);
  CHECK(nmi.read(2, "ISR") == ramcfg_cases::ded);
  CHECK_FALSE(nmi.f->pending(ramcfg_cases::irq));
  auto const word = nmi.f->target->mem().read(ramcfg_cases::icsr, 4);
  REQUIRE(word.has_value());
  CHECK((*word & ramcfg_cases::nmipendset) != 0);
}

TEST_CASE("ECCNMI alone sets DED and is cleared by a reset only, inferred")
{
  ramcfg_cases::bench const b;
  b.write(2, "IER", ramcfg_cases::eccnmi);
  b.write(2, "IER", 0);
  CHECK(b.read(2, "IER") == ramcfg_cases::eccnmi);
  b.write(2, "CR", ramcfg_cases::ecce);
  b.injector().raise_ecc_error("SRAM2", 0, true);
  CHECK(b.read(2, "ISR") == ramcfg_cases::ded);
  b.pulse_reset();
  CHECK(b.read(2, "IER") == 0);
  CHECK(b.read(2, "ISR") == 0);
}

TEST_CASE("measured, board-checks 23 row W5: WPR bits only set, no key, reset clears both words")
{
  ramcfg_cases::bench const b;
  REQUIRE(b.store(2, "WPR1", 1u << 5).reason == popcorn::stop_reason::user);
  CHECK(b.peek(2, "WPR1") == 0x20);
  REQUIRE(b.store(2, "WPR1", 0).reason == popcorn::stop_reason::user);
  CHECK(b.peek(2, "WPR1") == 0x20);
  REQUIRE(b.store(2, "WPR1", 1u << 7).reason == popcorn::stop_reason::user);
  CHECK(b.peek(2, "WPR1") == 0xA0);
  REQUIRE(b.store(2, "WPR2", 1u << 1).reason == popcorn::stop_reason::user);
  CHECK(b.peek(2, "WPR2") == 0x2);
  b.pulse_reset();
  CHECK(b.peek(2, "WPR1") == 0);
  CHECK(b.peek(2, "WPR2") == 0);
  REQUIRE(b.store(2, "WPR1", 1).reason == popcorn::stop_reason::user);
  REQUIRE(b.store(2, "WPR2", 1).reason == popcorn::stop_reason::user);
  b.f->target->reset();
  CHECK(b.peek(2, "WPR1") == 0);
  CHECK(b.peek(2, "WPR2") == 0);
}

TEST_CASE("a WPR write logs one warning per register, the protection is not enforced")
{
  ramcfg_cases::bench const b;
  REQUIRE(b.store(2, "WPR1", 1).reason == popcorn::stop_reason::user);
  REQUIRE(b.store(2, "WPR1", 2).reason == popcorn::stop_reason::user);
  CHECK(b.logged.size() == 1);
  REQUIRE(b.store(2, "WPR2", 1).reason == popcorn::stop_reason::user);
  CHECK(b.logged.size() == 2);
  auto const sram2 = b.spec.address & ~0xFFFu;
  REQUIRE(b.f->target->mem().write(sram2, 4, 0x1234'5678).has_value());
  CHECK(b.f->target->mem().read(sram2, 4).value() == 0x1234'5678);
}

TEST_CASE("under strict_peripherals a WPR write raises before it is stored")
{
  ramcfg_cases::bench const b{true};
  CHECK_THROWS_AS((void)b.store(2, "WPR1", 1), popcorn::model_error);
  CHECK(b.peek(2, "WPR1") == 0);
}

TEST_CASE("an RCC reset and a system reset clear CR, IER, the flags and the key locks")
{
  ramcfg_cases::bench const b;
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie);
  b.injector().raise_ecc_error("SRAM2", 0x40, false);
  b.unlock_ecc(2);
  b.pulse_reset();
  CHECK(b.read(2, "CR") == 0);
  CHECK(b.read(2, "IER") == 0);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.read(2, "SEAR") == 0);
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == ramcfg_cases::ecce);
  b.unlock_ecc(2);
  b.f->target->reset();
  CHECK(b.read(2, "CR") == 0);
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(2, "CR", 0);
  CHECK(b.read(2, "CR") == ramcfg_cases::ecce);
}

TEST_CASE("a snapshot keeps a half-entered key sequence, an open lock and the flags")
{
  ramcfg_cases::bench const b;
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(3, "CR", ramcfg_cases::ecce);
  b.write(2, "IER", ramcfg_cases::seie);
  b.injector().raise_ecc_error("SRAM2", 0x40, false);
  b.write(2, "ECCKEYR", 0xAE);
  b.unlock_ecc(3);
  auto const bytes = b.encoded();

  ramcfg_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(
      ramcfg_cases::core::snapshot{ramcfg_cases::core::decode_snapshot(bytes)});
  CHECK(fresh.read(2, "ISR") == ramcfg_cases::sedc);
  CHECK(fresh.read(2, "SEAR") == 0x40);
  fresh.write(2, "ECCKEYR", 0x75);
  fresh.write(2, "CR", 0);
  CHECK(fresh.read(2, "CR") == 0);
  fresh.write(3, "CR", 0);
  CHECK(fresh.read(3, "CR") == 0);
}
