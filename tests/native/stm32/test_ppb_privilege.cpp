#include "../support/inert_model.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/arch/armv8m/armv8m.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/builtin.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
namespace stm32  = popcorn::periph::stm32;
using popcorn::address;
using popcorn::bus_attrs;
using popcorn::icount;
using popcorn::initiator;

constexpr address       code_at      = 0x2000'0100;
constexpr address       cfsr         = 0xE000'ED28;
constexpr address       bfar         = 0xE000'ED38;
constexpr address       shcsr        = 0xE000'ED24;
constexpr std::uint32_t busfault_ena = 1u << 17;
constexpr std::uint32_t precise_bfar = 0x0000'8200;
constexpr std::uint16_t ldr_r0_r3    = 0x6818;
constexpr std::uint16_t str_r1_r3    = 0x6019;
constexpr std::uint16_t bkpt_1       = 0xbe01;
constexpr std::uint32_t sentinel     = 0xA5A5'A5A5;

class probe final : public popcorn::testing::inert_model
{
public:
  explicit probe(periph::model_context& ctx) : ctx_{ctx}
  {}

  auto on_read(periph::register_file&, std::uint32_t, std::uint8_t, periph::access_ctx)
      -> std::expected<std::uint32_t, popcorn::bus_error> override
  {
    return 0;
  }

  [[nodiscard]] auto services() const -> core::machine_services&
  {
    return ctx_.services;
  }

private:
  periph::model_context& ctx_;
};

struct part_case
{
  std::string_view                 name;
  popcorn::part_description const* desc;
  std::string_view                 host;
  address                          dbgmcu;
  bool                             dbgmcu_in_ppb;
};

auto unit_base(popcorn::part_description const& desc, std::string_view name) -> address
{
  auto const found = std::ranges::find(desc.peripherals, name, &popcorn::peripheral_desc::name);
  REQUIRE(found != desc.peripherals.end());
  return found->base;
}

auto h563() -> popcorn::part_description const&
{
  static auto const desc = popcorn::testing::description_from("POPCORN_H5_1M_DESC");
  return desc;
}

auto parts() -> std::vector<part_case>
{
  return {
      {"STM32U575", &popcorn::testing::u575(),   "LPGPIO1", 0xE004'4000, true },
      {"STM32H573", &popcorn::testing::h573(),   "OTFDEC1", 0x4402'4000, false},
      {"STM32H563", &h563(),                     "CRC",     0x4402'4000, false},
      {"STM32L476", &popcorn::testing::l476rc(), "CRC",     0xE004'2000, true },
      {"STM32L152", &popcorn::testing::l152re(), "CRC",     0xE004'2000, true },
  };
}

struct rig
{
  std::unique_ptr<core::machine> target;
  probe*                         bus{};
  part_case                      part;

  explicit rig(part_case const& on, bool strict = false) : part{on}
  {
    stm32::register_builtin_models();
    auto options               = popcorn::testing::stm32_options();
    options.faults             = popcorn::arch::fault_policy::stop;
    options.strict_peripherals = strict;
    options.raz_wi             = stm32::raz_wi_map(*on.desc);
    options.models.insert_or_assign(
        std::string{on.host}, [this](periph::model_context& ctx, popcorn::peripheral_desc const&) {
          auto made = std::make_shared<probe>(ctx);
          bus       = made.get();
          return made;
        });
    target = std::make_unique<core::machine>(*on.desc, popcorn::arch::armv8m::factory(), options);
    target->reset();
    host_write(shcsr, host(shcsr) | busfault_ena);
  }

  [[nodiscard]] auto host(address at) const -> std::uint32_t
  {
    auto const value = target->mem().read(at, 4);
    REQUIRE(value.has_value());
    return *value;
  }

  void host_write(address at, std::uint32_t value) const
  {
    REQUIRE(target->mem().write(at, 4, value).has_value());
  }

  void set(std::string_view name, std::uint64_t value) const
  {
    target->regs().write(*target->regs().find(name), value);
  }

  [[nodiscard]] auto get(std::string_view name) const -> std::uint64_t
  {
    return target->regs().read(*target->regs().find(name));
  }

  auto access(std::uint16_t insn, address at, std::uint32_t value, bool privileged)
      -> std::optional<popcorn::stop>
  {
    REQUIRE(target->mem().write(code_at, 2, insn));
    REQUIRE(target->mem().write(code_at + 2, 2, bkpt_1));
    set("r0", sentinel);
    set("r1", value);
    set("r3", at);
    set("control", privileged ? 0 : 1);
    set("xpsr", 0x0100'0000);
    set("pc", code_at | 1u);
    auto const run = target->run_slice({.max_instructions = icount{3}});
    set("control", 0);
    return run.stopped;
  }

  auto load(address at, bool privileged) -> std::optional<popcorn::stop>
  {
    return access(ldr_r0_r3, at, 0, privileged);
  }

  auto store(address at, std::uint32_t value, bool privileged) -> std::optional<popcorn::stop>
  {
    return access(str_r1_r3, at, value, privileged);
  }
};

void check_precise_fault(rig const& r, std::optional<popcorn::stop> const& stopped, address at)
{
  REQUIRE(stopped.has_value());
  REQUIRE(stopped->reason == popcorn::stop_reason::fault);
  REQUIRE(stopped->fault.has_value());
  CAPTURE(stopped->fault->status);
  CAPTURE(stopped->fault->detail);
  CHECK(stopped->fault->kind == popcorn::fault_kind::bus);
  CHECK(stopped->fault->fault_address == at);
  CHECK((stopped->fault->status & precise_bfar) == precise_bfar);
  CHECK((r.host(cfsr) & precise_bfar) == precise_bfar);
  CHECK(r.host(bfar) == at);
}

void check_completed(std::optional<popcorn::stop> const& stopped)
{
  REQUIRE(stopped.has_value());
  CHECK(stopped->reason == popcorn::stop_reason::user);
}
}

TEST_CASE(
    "an unprivileged CPU access to every external PPB block of each family takes a precise "
    "BusFault: TPIU, ETM, CTI, the ROM tables and DBGMCU where it sits in the PPB, "
    "RM0456 75.5, RM0481 66.5, RM0351 48.6.4, RM0038 30.6")
{
  for(auto const& part : parts())
  {
    auto const blocks = stm32::raz_wi_map(*part.desc);
    REQUIRE_FALSE(blocks.empty());
    for(auto const& block : blocks)
    {
      for(auto const offset : {0x000u, 0x004u, 0x0F0u, 0x308u, 0xF00u, 0xFB0u, 0xFB4u, 0xFFCu})
      {
        for(auto const write : {false, true})
        {
          auto const at = block.start + offset;
          CAPTURE(part.name);
          CAPTURE(block.name);
          CAPTURE(offset);
          CAPTURE(write);
          rig        r{part};
          auto const stopped = write ? r.store(at, 3, false) : r.load(at, false);
          check_precise_fault(r, stopped, at);
          if(not write)
          {
            CHECK(r.get("r0") == sentinel);
          }
        }
      }
    }
  }
}

TEST_CASE(
    "an unprivileged CPU access to the DBGMCU takes a precise BusFault where it sits in the PPB "
    "and completes where it does not, the register unchanged, inferred")
{
  for(auto const& part : parts())
  {
    CAPTURE(part.name);
    REQUIRE(unit_base(*part.desc, "DBGMCU") == part.dbgmcu);
    for(auto const offset : {0x0u, 0x4u, 0x8u})
    {
      for(auto const write : {false, true})
      {
        CAPTURE(offset);
        CAPTURE(write);
        rig        r{part};
        auto const at      = part.dbgmcu + offset;
        auto const before  = r.host(at);
        auto const stopped = write ? r.store(at, 0x6, false) : r.load(at, false);
        if(part.dbgmcu_in_ppb)
        {
          check_precise_fault(r, stopped, at);
          CHECK(r.host(at) == before);
        }
        else
        {
          check_completed(stopped);
          CHECK((r.host(cfsr) & precise_bfar) == 0);
        }
      }
    }
  }
}

TEST_CASE(
    "a privileged CPU access to the DBGMCU, the debugger blocks and a peripheral outside the PPB "
    "behaves as before, and an unprivileged access outside the PPB is unchanged")
{
  for(auto const& part : parts())
  {
    CAPTURE(part.name);
    rig        r{part};
    auto const idcode = r.host(part.dbgmcu);
    check_completed(r.load(part.dbgmcu, true));
    CHECK(r.get("r0") == idcode);
    check_completed(r.store(part.dbgmcu + 4, 0x6, true));
    CHECK(r.host(part.dbgmcu + 4) == 0x6);
    for(auto const& block : stm32::raz_wi_map(*part.desc))
    {
      CAPTURE(block.name);
      auto const at = block.start + 0x004;
      check_completed(r.load(at, true));
      CHECK((r.host(cfsr) & precise_bfar) == 0);
    }
    auto const host_base = unit_base(*part.desc, part.host);
    check_completed(r.load(host_base, false));
    CHECK((r.host(cfsr) & precise_bfar) == 0);
    check_completed(r.load(0x2000'1000, false));
    CHECK((r.host(cfsr) & precise_bfar) == 0);
  }
}

TEST_CASE(
    "a machine service access to an external PPB block is refused for an unprivileged CPU "
    "initiator, and DMA, the debugger and a privileged CPU are served as before")
{
  for(auto const& part : parts())
  {
    CAPTURE(part.name);
    rig r{part};
    REQUIRE(r.bus != nullptr);
    auto&      services = r.bus->services();
    auto const blocks   = stm32::raz_wi_map(*part.desc);
    for(auto const& block : blocks)
    {
      CAPTURE(block.name);
      auto const at = block.start + 0x30c;
      auto const unprivileged =
          services.read(at, 4, bus_attrs{.by = initiator::cpu, .privileged = false});
      REQUIRE_FALSE(unprivileged.has_value());
      CHECK(unprivileged.error() == popcorn::bus_error::denied);
      auto const written =
          services.write(at, 4, 1, bus_attrs{.by = initiator::cpu, .privileged = false});
      REQUIRE_FALSE(written.has_value());
      CHECK(written.error() == popcorn::bus_error::denied);
      CHECK(services.read(at, 4, bus_attrs{.by = initiator::cpu, .privileged = true}) == 0u);
      CHECK(services.read(at, 4, bus_attrs{.by = initiator::debugger}) == 0u);
      CHECK(services.read(at, 4, bus_attrs{.by = initiator::dma, .privileged = false}) == 0u);
      CHECK(services.write(at, 4, 1, bus_attrs{.by = initiator::dma, .privileged = false})
                .has_value());
    }
    auto const idcode = r.host(part.dbgmcu);
    auto const cpu =
        services.read(part.dbgmcu, 4, bus_attrs{.by = initiator::cpu, .privileged = false});
    if(part.dbgmcu_in_ppb)
    {
      REQUIRE_FALSE(cpu.has_value());
      CHECK(cpu.error() == popcorn::bus_error::denied);
    }
    else
    {
      CHECK(cpu == idcode);
    }
    CHECK(
        services.read(part.dbgmcu, 4, bus_attrs{.by = initiator::cpu, .privileged = true})
        == idcode);
    CHECK(
        services.read(part.dbgmcu, 4, bus_attrs{.by = initiator::dma, .privileged = false})
        == idcode);
    CHECK(services.read(part.dbgmcu, 4, bus_attrs{.by = initiator::debugger}) == idcode);
  }
}

TEST_CASE(
    "under strict_peripherals an unprivileged access to an external PPB block takes the BusFault "
    "and no ModelError, and the privileged access to an unserved register still raises")
{
  for(auto const& part : parts())
  {
    CAPTURE(part.name);
    rig        r{part, true};
    auto const at = stm32::raz_wi_map(*part.desc).at(1).start;
    check_precise_fault(r, r.load(at, false), at);
    check_precise_fault(r, r.store(at, 1, false), at);
    CHECK_THROWS_AS(std::ignore = r.load(at, true), popcorn::model_error);
  }
}
