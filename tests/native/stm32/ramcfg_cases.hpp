#pragma once

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/inert_model.hpp"
#include "ecc_code.hpp"
#include "ecc_shadow.hpp"
#include "ramcfg_rows.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/ramcfg.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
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
  std::uint32_t            sram1_start;
  std::uint32_t            sram1_size;
  std::uint32_t            sram2_start;
  std::uint32_t            sram3_start;
  std::uint64_t            hclk_hz;
  std::string_view         option_reg;
  std::string_view         sram13_reset;
  bool                     erase_write_raises;
  std::uint32_t            storage_start;
  bool                     sram3_plain;
  bool                     write_hangs_after_erase;
};

auto the_rig() -> rig_spec const&;

inline auto
    with_option(part_description desc, std::string_view reg, std::string_view field, bool one)
        -> part_description
{
  auto const flash = std::ranges::find(
      desc.peripherals, std::string_view{"FLASH"}, &popcorn::peripheral_desc::name);
  REQUIRE(flash != desc.peripherals.end());
  auto const found = std::ranges::find(flash->registers, reg, &popcorn::register_desc::name);
  REQUIRE(found != flash->registers.end());
  auto const bits = std::ranges::find(found->fields, field, &popcorn::field_desc::name);
  REQUIRE(bits != found->fields.end());
  auto const mask = ((std::uint64_t{1} << bits->width) - 1) << bits->lsb;
  found->reset    = one ? (found->reset | mask) : (found->reset & ~mask);
  return desc;
}

class dma_probe final : public popcorn::testing::inert_model
{
public:
  explicit dma_probe(popcorn::periph::model_context& ctx) : ctx_{ctx}
  {}

  [[nodiscard]] auto services() const -> core::machine_services&
  {
    return ctx_.services;
  }

private:
  popcorn::periph::model_context& ctx_;
};

struct probe_tag
{};

class counting_member final : public popcorn::testing::inert_model,
                              public popcorn::periph::bus_firewall
{
public:
  explicit counting_member(popcorn::periph::model_context& ctx)
  {
    ctx.install_firewall(*this);
  }

  auto check_peripheral(std::size_t, popcorn::bus_attrs, popcorn::arch::memory_op)
      -> popcorn::periph::bus_verdict override
  {
    return popcorn::periph::bus_verdict::allow;
  }
  [[nodiscard]] auto filters_peripherals() const -> bool override
  {
    return false;
  }
  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return true;
  }
  auto check_memory(popcorn::address at, std::uint8_t, popcorn::bus_attrs, popcorn::arch::memory_op)
      -> popcorn::periph::bus_verdict override
  {
    calls.push_back(at);
    return popcorn::periph::bus_verdict::allow;
  }
  auto allowed_extent(popcorn::address, std::uint8_t, popcorn::bus_attrs, popcorn::arch::memory_op)
      -> popcorn::periph::memory_extent override
  {
    return {.first = 0, .last = ~popcorn::address{}};
  }

  [[nodiscard]] auto between(popcorn::address first, popcorn::address end) const -> std::size_t
  {
    return static_cast<std::size_t>(std::ranges::count_if(
        calls, [&](popcorn::address at) { return at >= first and at < end; }));
  }

  std::vector<popcorn::address> calls;
};

struct counting_tag
{};

struct bench
{
  dma_probe*       probe{};
  counting_member* counter{};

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
    settle();
  }

  explicit bench(popcorn::testing::no_reset_t) : spec{the_rig()}
  {
    f = std::make_unique<stm32_fixture>(
        popcorn::testing::no_reset, spec.desc(), spec.firmware, popcorn::testing::stm32_options());
    attach();
  }

  explicit bench(probe_tag) : spec{the_rig()}
  {
    auto options = popcorn::testing::stm32_options();
    options.models["CRC"] =
        [this](
            popcorn::periph::model_context& ctx,
            popcorn::peripheral_desc const&) -> std::shared_ptr<popcorn::periph::model> {
      auto made = std::make_shared<dma_probe>(ctx);
      probe     = made.get();
      return made;
    };
    f = std::make_unique<stm32_fixture>(spec.desc(), spec.firmware, std::move(options));
    REQUIRE(probe != nullptr);
    f->set("pc", sym(spec.firmware, "idle"));
    attach();
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"AHB1ENR", "RAMCFGEN"}
    });
    settle();
  }

  explicit bench(counting_tag) : spec{the_rig()}
  {
    auto options = popcorn::testing::stm32_options();
    options.hidden_models.emplace(
        "COUNTER",
        [this](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&)
            -> std::shared_ptr<popcorn::periph::model> {
          auto made = std::make_shared<counting_member>(ctx);
          counter   = made.get();
          return made;
        });
    f = std::make_unique<stm32_fixture>(spec.desc(), spec.firmware, std::move(options));
    REQUIRE(counter != nullptr);
    f->set("pc", sym(spec.firmware, "idle"));
    attach();
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"AHB1ENR", "RAMCFGEN"}
    });
    settle();
  }

  explicit bench(part_description desc) : spec{the_rig()}
  {
    f = std::make_unique<stm32_fixture>(
        std::move(desc), spec.firmware, popcorn::testing::stm32_options());
    f->set("pc", sym(spec.firmware, "idle"));
    attach();
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"AHB1ENR", "RAMCFGEN"}
    });
    settle();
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

  [[nodiscard]] auto events() const -> std::vector<std::uint64_t>
  {
    auto const& units = f->target->description().peripherals;
    auto const  found =
        std::ranges::find(units, std::string_view{"RAMCFG"}, &popcorn::peripheral_desc::name);
    REQUIRE(found != units.end());
    auto const                 owner = static_cast<std::uint32_t>(found - units.begin());
    std::vector<std::uint64_t> dues;
    for(auto const& event : f->target->snapshot().data().events.pending)
    {
      if(event.id.owner == owner)
      {
        dues.push_back(event.due_ps);
      }
    }
    return dues;
  }

  [[nodiscard]] auto first_due() const -> std::uint64_t
  {
    auto const dues = events();
    REQUIRE(not dues.empty());
    return dues.front();
  }

  [[nodiscard]] auto word(std::uint32_t at) const -> std::uint32_t
  {
    auto const value = f->target->mem().read(at, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void put(std::uint32_t at, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at, 4, value).has_value());
  }

  void fill(std::uint32_t start, std::uint32_t bytes, std::uint32_t value) const
  {
    for(std::uint32_t at = start; at < start + bytes; at += 0x1000)
    {
      put(at, value);
      put(at + 0xFFC, value);
    }
  }

  void erase(unsigned group) const
  {
    unlock_erase(group);
    write(group, "CR", sramer);
  }

  [[nodiscard]] static auto erase_ps(std::uint32_t bytes, std::uint64_t hz) -> std::uint64_t
  {
    return (std::uint64_t{bytes / 4} * 1'000'000'000'000u + hz - 1) / hz;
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

  void settle() const
  {
    idle_to(now_ps() + 1'000'000);
  }

  void reset(popcorn::reset_kind kind = popcorn::reset_kind::power_on) const
  {
    f->target->reset(kind);
    f->set("pc", sym(spec.firmware, "idle"));
    settle();
  }

  void pulse_reset() const
  {
    popcorn::testing::rcc_reset_pulse(*f, spec.reset_reg, "RAMCFGRST");
    settle();
  }

  [[nodiscard]] auto page(unsigned index) const -> std::uint32_t
  {
    return spec.sram2_start + index * 0x400u;
  }

  auto cpu(std::uint16_t insn, std::uint32_t to, std::uint32_t value, bool unprivileged = false)
      const -> popcorn::stop
  {
    constexpr std::uint32_t code = 0x2000'0100;
    REQUIRE(f->target->mem().write(code, 2, insn).has_value());
    REQUIRE(f->target->mem().write(code + 2, 2, 0xbe00).has_value());
    REQUIRE(f->target->mem().write(cfsr, 4, ~std::uint32_t{}).has_value());
    f->set("r0", to);
    f->set("r1", value);
    f->set("r2", 0x5555'5555);
    f->set("control", unprivileged ? 1 : 0);
    f->set("pc", code | 1u);
    auto const stopped = f->run_to_stop({.max_instructions = icount{3}});
    f->set("control", 0);
    f->set("pc", sym(spec.firmware, "idle"));
    return stopped;
  }

  [[nodiscard]] auto unit_reg(std::string_view unit, std::string_view reg) const -> std::uint32_t
  {
    auto const& desc  = f->target->peripheral(unit).description();
    auto const* found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    return desc.base + found->offset;
  }

  [[nodiscard]] auto gpdma_copy(
      std::uint32_t from,
      std::uint32_t to,
      std::uint32_t bytes,
      bool          source_increment = true) const -> std::uint32_t
  {
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"AHB1ENR", "GPDMA1EN"}
    });
    constexpr std::uint32_t clear_flags = 0x7f00;
    constexpr std::uint32_t word_source = 2u;
    constexpr std::uint32_t source_inc  = 1u << 3;
    constexpr std::uint32_t word_dest   = 2u << 16;
    constexpr std::uint32_t dest_inc    = 1u << 19;
    constexpr std::uint32_t software    = 1u << 9;
    put(unit_reg("GPDMA1", "GPDMA_C0FCR"), clear_flags);
    put(unit_reg("GPDMA1", "GPDMA_C0TR1"),
        word_source | (source_increment ? source_inc : 0u) | word_dest | dest_inc);
    put(unit_reg("GPDMA1", "GPDMA_C0TR2"), software);
    put(unit_reg("GPDMA1", "GPDMA_C0BR1"), bytes);
    put(unit_reg("GPDMA1", "GPDMA_C0SAR"), from);
    put(unit_reg("GPDMA1", "GPDMA_C0DAR"), to);
    put(unit_reg("GPDMA1", "GPDMA_C0CR"), 1u);
    auto status = word(unit_reg("GPDMA1", "GPDMA_C0SR"));
    for(int step = 0; step < 1000 and (status & (gpdma_tcf | gpdma_dtef)) == 0; ++step)
    {
      idle(1'000'000);
      status = word(unit_reg("GPDMA1", "GPDMA_C0SR"));
    }
    return status;
  }

  static constexpr std::uint32_t gpdma_tcf  = 1u << 8;
  static constexpr std::uint32_t gpdma_dtef = 1u << 10;

  auto second(std::uint16_t insn, std::uint32_t to, std::uint32_t value) const -> popcorn::stop
  {
    constexpr std::uint32_t code = 0x2000'0100;
    for(auto const [index, half] :
        std::views::enumerate(std::array<std::uint16_t, 4>{0x2301, insn, 0x2405, 0xbe00}))
    {
      REQUIRE(f->target->mem()
                  .write(code + 2 * static_cast<std::uint32_t>(index), 2, half)
                  .has_value());
    }
    f->set("r0", to);
    f->set("r1", value);
    f->set("r2", 0x5555'5555);
    f->set("r3", 0);
    f->set("r4", 0);
    f->set("pc", code | 1u);
    return f->run_to_stop({.max_instructions = icount{5}});
  }

  [[nodiscard]] auto reg(std::string_view name) const -> std::uint64_t
  {
    return f->target->regs().read(*f->target->regs().find(name));
  }

  [[nodiscard]] auto ramcfg_services() const -> core::machine_services&
  {
    return core::machine_internals::services(*f->target);
  }

  [[nodiscard]] auto ramcfg_firewall() const -> popcorn::periph::bus_firewall&
  {
    auto* const found = f->model_of<popcorn::periph::bus_firewall>("RAMCFG");
    REQUIRE(found != nullptr);
    return *found;
  }

  static constexpr std::uint32_t cfsr     = 0xE000'ED28;
  static constexpr std::uint32_t bfar     = 0xE000'ED38;
  static constexpr std::uint16_t str_word = 0x6001;
  static constexpr std::uint16_t str_half = 0x8001;
  static constexpr std::uint16_t str_byte = 0x7001;
  static constexpr std::uint16_t ldr_word = 0x6802;
  static constexpr std::uint32_t precise  = 0x8200;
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

TEST_CASE("a SRAMER write with the erase key locked is ignored")
{
  ramcfg_cases::bench const b;
  b.write(2, "CR", ramcfg_cases::sramer);
  CHECK(b.read(2, "CR") == 0);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.events().empty());
  b.write(1, "CR", ramcfg_cases::sramer);
  CHECK(b.read(1, "CR") == 0);
}

TEST_CASE("the erase keys unlock only in the order 0xCA then 0x53, a wrong key relocks")
{
  ramcfg_cases::bench const b;
  auto const&               spec = b.spec;
  struct attempt
  {
    std::vector<std::uint32_t> keys;
    bool                       unlocks;
  };
  for(auto const& [keys, unlocks] : {
          attempt{{0x53, 0xCA},       false},
          attempt{{0xCB, 0x53},       false},
          attempt{{0xCA, 0xCA, 0x53}, true },
          attempt{{0xCA, 0x00, 0x53}, false},
          attempt{{0xCA, 0x53, 0x00}, false},
          attempt{{0xCA, 0x53},       true }
  })
  {
    CAPTURE(keys.size());
    CAPTURE(unlocks);
    b.write(2, "ERKEYR", 0x00);
    for(auto const key : keys)
    {
      b.write(2, "ERKEYR", key);
    }
    b.write(2, "CR", ramcfg_cases::sramer);
    CHECK((b.read(2, "CR") == ramcfg_cases::sramer) == unlocks);
    if(unlocks)
    {
      b.idle_to(b.now_ps() + ramcfg_cases::bench::erase_ps(0x10000, spec.hclk_hz) + 1'000'000);
      CHECK(b.read(2, "CR") == 0);
    }
  }
}

TEST_CASE("an erase sets SRAMER and SRAMBUSY, zeroes the SRAM at once and ends after N cycles")
{
  ramcfg_cases::bench const b;
  auto const&               spec   = b.spec;
  auto const                length = ramcfg_cases::bench::erase_ps(0x10000, spec.hclk_hz);
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.put(spec.sram2_start - 4, 0x1111'1111);
  b.put(spec.sram2_start + 0x10000, 0x2222'2222);
  b.erase(2);
  auto const at = b.now_ps();
  CHECK(b.read(2, "CR") == ramcfg_cases::sramer);
  CHECK(b.read(2, "ISR") == 0x100);
  CHECK(b.events() == std::vector<std::uint64_t>{at + length});
  for(auto const offset : {0u, 0x100u, 0x8000u, 0xFFFCu})
  {
    CAPTURE(offset);
    CHECK(b.word(spec.sram2_start + offset) == 0);
  }
  CHECK(b.word(spec.sram2_start - 4) == 0x1111'1111);
  CHECK(b.word(spec.sram2_start + 0x10000) == 0x2222'2222);
  b.idle_to(at + length - 1'000'000);
  CHECK(b.read(2, "ISR") == 0x100);
  b.idle_to(at + length);
  CHECK(b.read(2, "CR") == 0);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.events().empty());
}

TEST_CASE("the erase takes one HCLK cycle per word at every HCLK, a second request changes nothing")
{
  ramcfg_cases::bench const b;
  b.erase(2);
  auto const first = b.events();
  REQUIRE(first.size() == 1);
  b.unlock_erase(2);
  b.write(2, "CR", ramcfg_cases::sramer);
  CHECK(b.events() == first);
  CHECK(b.read(2, "CR") == ramcfg_cases::sramer);
  b.idle_to(first.front());
  REQUIRE(b.read(2, "CR") == 0);
  auto const& rcc = b.f->target->peripheral("RCC").description();
  for(auto const& entry : rcc.registers)
  {
    auto const field =
        std::ranges::find(entry.fields, std::string_view{"HPRE"}, &popcorn::field_desc::name);
    if(field == entry.fields.end())
    {
      continue;
    }
    auto const old = b.f->target->mem().read(rcc.base + entry.offset, 4);
    REQUIRE(old.has_value());
    auto const word =
        static_cast<std::uint32_t>((*old & ~(0xFu << field->lsb)) | (8u << field->lsb));
    REQUIRE(b.f->target->mem().write(rcc.base + entry.offset, 4, word).has_value());
  }
  b.erase(2);
  auto const due = b.events();
  REQUIRE(due.size() == 1);
  CHECK(due.front() - b.now_ps() == 2 * ramcfg_cases::bench::erase_ps(0x10000, b.spec.hclk_hz));
}

TEST_CASE("a debugger write during the erase lands and survives, the rest of the SRAM reads 0")
{
  ramcfg_cases::bench const b;
  auto const&               spec = b.spec;
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.erase(2);
  b.idle_to(b.now_ps() + 1'000'000);
  REQUIRE(b.read(2, "ISR") == 0x100);
  b.put(spec.sram2_start + 0x100, 0x1234'5678);
  CHECK(b.word(spec.sram2_start + 0x100) == 0x1234'5678);
  CHECK(b.word(spec.sram2_start + 0xFC) == 0);
  CHECK(b.word(spec.sram2_start + 0x200) == 0);
  b.idle_to(b.first_due());
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.word(spec.sram2_start + 0x100) == 0x1234'5678);
}

TEST_CASE("measured, board-checks 21 row 12: a DMA write during the erase lands and is kept")
{
  ramcfg_cases::bench const b{ramcfg_cases::probe_tag{}};
  auto const&               spec = b.spec;
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.erase(2);
  b.idle_to(b.now_ps() + 1'000'000);
  REQUIRE(b.read(2, "ISR") == 0x100);
  for(std::uint32_t index = 0; index < 64; ++index)
  {
    REQUIRE(b.probe->services()
                .write(
                    spec.sram2_start + 0x100 + 4 * index, 4, 0xD0D0'0000 + index,
                    popcorn::initiator::dma)
                .has_value());
  }
  CHECK(b.word(spec.sram2_start + 0xFC) == 0);
  CHECK(b.word(spec.sram2_start + 0x200) == 0);
  for(std::uint32_t index : {0u, 31u, 63u})
  {
    CAPTURE(index);
    CHECK(b.word(spec.sram2_start + 0x100 + 4 * index) == 0xD0D0'0000 + index);
  }
  b.idle_to(b.first_due());
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.word(spec.sram2_start + 0x100) == 0xD0D0'0000);
  CHECK(b.word(spec.sram2_start + 0x1FC) == 0xD0D0'003F);
  CHECK(b.word(spec.sram2_start + 0xFC) == 0);
  CHECK(b.word(spec.sram2_start + 0x200) == 0);
}

TEST_CASE("the erase key relocks when the erase ends")
{
  ramcfg_cases::bench const b;
  b.erase(2);
  b.idle_to(b.first_due());
  REQUIRE(b.read(2, "CR") == 0);
  b.write(2, "CR", ramcfg_cases::sramer);
  CHECK(b.read(2, "CR") == 0);
  CHECK(b.events().empty());
}

TEST_CASE("an erase of one SRAM leaves the others, SRAM1 and SRAM3 sizes follow the line")
{
  ramcfg_cases::bench const b;
  auto const&               spec = b.spec;
  b.fill(spec.sram1_start, spec.sram1_size, 0xA5A5'A5A5);
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.fill(spec.sram3_start, 0x10000, 0xA5A5'A5A5);
  b.erase(1);
  CHECK(b.word(spec.sram1_start) == 0);
  CHECK(b.word(spec.sram1_start + spec.sram1_size - 4) == 0);
  CHECK(b.word(spec.sram2_start) == 0xA5A5'A5A5);
  b.idle_to(b.first_due());
  b.erase(3);
  CHECK(b.word(spec.sram3_start) == 0);
  CHECK(b.word(spec.sram3_start + 0xFFC) == 0);
  CHECK(b.word(spec.sram2_start + 0xFFC) == 0xA5A5'A5A5);
}

TEST_CASE("a BKPSRAM erase zeroes the whole backup SRAM and nothing around it")
{
  ramcfg_cases::bench const b;
  auto const&               desc = b.f->target->description();
  auto const                region =
      std::ranges::find(desc.regions, std::string_view{"BKPSRAM_NS"}, &popcorn::region_desc::name);
  REQUIRE(region != desc.regions.end());
  b.put(region->start, 0xA5A5'A5A5);
  b.put(region->start + region->size - 4, 0xA5A5'A5A5);
  b.erase(5);
  CHECK(b.word(region->start) == 0);
  CHECK(b.word(region->start + region->size - 4) == 0);
  CHECK(b.first_due() - b.now_ps() == ramcfg_cases::bench::erase_ps(region->size, b.spec.hclk_hz));
}

TEST_CASE("a reset during the erase cancels it and an old due does not end a new erase")
{
  ramcfg_cases::bench const b;
  auto const&               spec   = b.spec;
  auto const                length = ramcfg_cases::bench::erase_ps(0x10000, spec.hclk_hz);
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.erase(2);
  auto const first = b.now_ps();
  b.idle_to(first + length / 2);
  b.pulse_reset();
  CHECK(b.read(2, "CR") == 0);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.events().empty());
  CHECK(b.word(spec.sram2_start) == 0);
  b.erase(2);
  auto const second = b.now_ps();
  b.idle_to(first + length);
  CHECK(b.read(2, "ISR") == 0x100);
  b.idle_to(second + length);
  CHECK(b.read(2, "ISR") == 0);
}

TEST_CASE("a snapshot taken during the erase restores it, the end clears the flags and relocks")
{
  ramcfg_cases::bench const b;
  auto const&               spec   = b.spec;
  auto const                length = ramcfg_cases::bench::erase_ps(0x10000, spec.hclk_hz);
  b.erase(2);
  auto const at = b.now_ps();
  b.idle_to(at + length / 2);
  auto const bytes = b.encoded();

  ramcfg_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(
      ramcfg_cases::core::snapshot{ramcfg_cases::core::decode_snapshot(bytes)});
  CHECK(fresh.read(2, "ISR") == 0x100);
  CHECK(fresh.events() == std::vector<std::uint64_t>{at + length});
  fresh.write(2, "CR", ramcfg_cases::sramer);
  CHECK(fresh.events().size() == 1);
  fresh.idle_to(at + length);
  CHECK(fresh.read(2, "CR") == 0);
  CHECK(fresh.read(2, "ISR") == 0);
  fresh.write(2, "CR", ramcfg_cases::sramer);
  CHECK(fresh.read(2, "CR") == 0);
}

TEST_CASE("RM0456 7.9.2 and RM0481 7.11: ECCE is set after a reset by an ECC option bit of 0")
{
  auto const& spec = ramcfg_cases::the_rig();
  struct option
  {
    unsigned         group;
    std::string_view field;
  };
  for(auto const& [group, field] : {
          option{2, "SRAM2_ECC" },
          option{3, "SRAM3_ECC" },
          option{5, "BKPRAM_ECC"}
  })
  {
    CAPTURE(field);
    ramcfg_cases::bench const b{
        ramcfg_cases::with_option(spec.desc(), spec.option_reg, field, false)};
    for(auto const other : spec.ecc)
    {
      CAPTURE(other);
      CHECK(b.read(other, "CR") == (other == group ? ramcfg_cases::ecce : 0));
    }
    b.write(group, "CR", 0);
    CHECK(b.read(group, "CR") == ramcfg_cases::ecce);
    b.unlock_ecc(group);
    b.write(group, "CR", 0);
    CHECK(b.read(group, "CR") == 0);
    b.pulse_reset();
    CHECK(b.read(group, "CR") == ramcfg_cases::ecce);
    b.reset(popcorn::reset_kind::software);
    CHECK(b.read(group, "CR") == ramcfg_cases::ecce);
  }
}

TEST_CASE("the delivery option values erase no SRAM at a system reset and a loader image survives")
{
  ramcfg_cases::bench const b{ramcfg_cases::the_rig().desc()};
  auto const&               spec = b.spec;
  b.fill(spec.sram1_start, 0x2000, 0xA5A5'A5A5);
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.fill(spec.sram3_start, 0x2000, 0xA5A5'A5A5);
  b.reset();
  CHECK(b.word(spec.sram2_start) == 0xA5A5'A5A5);
  CHECK(b.word(spec.sram3_start) == 0xA5A5'A5A5);
  for(auto const kind :
      {popcorn::reset_kind::software, popcorn::reset_kind::pin, popcorn::reset_kind::watchdog})
  {
    b.reset(kind);
    CHECK(b.word(spec.sram1_start) == 0xA5A5'A5A5);
    CHECK(b.word(spec.sram2_start) == 0xA5A5'A5A5);
    CHECK(b.word(spec.sram3_start) == 0xA5A5'A5A5);
    CHECK(b.read(2, "ISR") == 0);
  }
}

TEST_CASE("inferred: SRAM2_RST 0 erases SRAM2 at a system reset and SRAMBUSY runs for N cycles")
{
  auto const&               spec = ramcfg_cases::the_rig();
  ramcfg_cases::bench const b{
      ramcfg_cases::with_option(spec.desc(), spec.option_reg, "SRAM2_RST", false)};
  b.fill(spec.sram1_start, 0x2000, 0xA5A5'A5A5);
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.reset();
  CHECK(b.word(spec.sram2_start) == 0xA5A5'A5A5);
  b.pulse_reset();
  CHECK(b.word(spec.sram2_start) == 0xA5A5'A5A5);
  b.reset(popcorn::reset_kind::software);
  b.f->set("pc", ramcfg_cases::sym(spec.firmware, "idle"));
  auto const at = b.now_ps();
  CHECK(b.word(spec.sram2_start) == 0);
  CHECK(b.word(spec.sram2_start + 0xFFC) == 0);
  CHECK(b.word(spec.sram1_start) == 0xA5A5'A5A5);
  CHECK(b.read(2, "ISR") == 0x100);
  CHECK(b.read(2, "CR") == 0);
  auto const due = b.events();
  REQUIRE(due.size() == 1);
  CHECK(due.front() > at);
  b.idle_to(due.front());
  CHECK(b.read(2, "ISR") == 0);
}

TEST_CASE("inferred: the SRAM1 and SRAM3 reset option erases both and leaves SRAM2 alone")
{
  auto const&               spec = ramcfg_cases::the_rig();
  ramcfg_cases::bench const b{
      ramcfg_cases::with_option(spec.desc(), spec.option_reg, spec.sram13_reset, false)};
  b.fill(spec.sram1_start, 0x2000, 0xA5A5'A5A5);
  b.fill(spec.sram2_start, 0x10000, 0xA5A5'A5A5);
  b.fill(spec.sram3_start, 0x10000, 0xA5A5'A5A5);
  b.reset(popcorn::reset_kind::software);
  CHECK(b.word(spec.sram1_start) == 0);
  CHECK(b.word(spec.sram3_start) == 0);
  CHECK(b.word(spec.sram2_start) == 0xA5A5'A5A5);
  CHECK(b.read(1, "ISR") == 0x100);
  CHECK(b.read(3, "ISR") == 0x100);
  CHECK(b.read(2, "ISR") == 0);
}

TEST_CASE("measured, board-checks 23 rows E1 and E2: an error sets its flag only with its IER bit")
{
  ramcfg_cases::bench const b;
  auto&                     hook = b.injector();
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  hook.raise_ecc_error("SRAM2", b.spec.address, false);
  hook.raise_ecc_error("SRAM2", b.spec.address, true);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.read(2, "SEAR") == 0);
  CHECK(b.read(2, "DEAR") == 0);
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
  b.reset();
  CHECK(b.peek(2, "WPR1") == 0);
  CHECK(b.peek(2, "WPR2") == 0);
}

TEST_CASE(
    "measured: a CPU write of every size to a write-protected SRAM2 page, privileged or not and of "
    "the value already there, is a precise BusFault at its address, a read and the pages around "
    "it are served")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  for(auto const index : {0u, 5u, 63u})
  {
    b.put(b.page(index), 0x1122'3344);
  }
  b.put(b.page(4), 0x4444'4444);
  b.put(b.page(6), 0x6666'6666);
  REQUIRE(b.cpu(bench::str_word, b.page(5) + 8, 0xdead'beef).reason == popcorn::stop_reason::user);
  CHECK(b.word(b.page(5) + 8) == 0xdead'beef);
  b.write(2, "WPR1", (1u << 5) | 1u);
  b.write(2, "WPR2", 1u << 31);
  struct leg
  {
    std::uint16_t insn;
    std::uint32_t at;
    std::uint32_t value;
    bool          unprivileged;
  };
  for(auto const one : {
          leg{bench::str_word, b.page(5),          0xdead'beef, false},
          leg{bench::str_half, b.page(5) + 0x3fe,  0xbeef,      false},
          leg{bench::str_byte, b.page(5) + 0x201,  0xef,        false},
          leg{bench::str_word, b.page(5),          0xdead'beef, true },
          leg{bench::str_word, b.page(5),          0x1122'3344, false},
          leg{bench::str_word, b.page(0),          0,           false},
          leg{bench::str_word, b.page(63) + 0x3fc, 0,           false},
  })
  {
    CAPTURE(one.at);
    CAPTURE(one.insn);
    CAPTURE(one.unprivileged);
    auto const before = b.word(one.at & ~3u);
    REQUIRE(
        b.cpu(one.insn, one.at, one.value, one.unprivileged).reason == popcorn::stop_reason::fault);
    CHECK(b.word(bench::cfsr) == bench::precise);
    CHECK(b.word(bench::bfar) == one.at);
    CHECK(b.word(one.at & ~3u) == before);
  }
  REQUIRE(b.cpu(bench::ldr_word, b.page(5), 0).reason == popcorn::stop_reason::user);
  CHECK(b.f->target->regs().read(*b.f->target->regs().find("r2")) == 0x1122'3344);
  REQUIRE(
      b.cpu(bench::str_word, b.page(4) + 0x3fc, 0x4040'4040).reason == popcorn::stop_reason::user);
  REQUIRE(b.cpu(bench::str_word, b.page(6), 0x6060'6060).reason == popcorn::stop_reason::user);
  CHECK(b.word(b.page(4) + 0x3fc) == 0x4040'4040);
  CHECK(b.word(b.page(6)) == 0x6060'6060);
  CHECK(b.logged.empty());
}

TEST_CASE(
    "measured: reset words protect nothing, and RAMCFGRST and a system reset lift the protection")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  for(unsigned index = 0; index < 64; index += 9)
  {
    CAPTURE(index);
    REQUIRE(b.cpu(bench::str_word, b.page(index), index).reason == popcorn::stop_reason::user);
    CHECK(b.word(b.page(index)) == index);
  }
  b.write(2, "WPR1", 1u << 5);
  REQUIRE(b.cpu(bench::str_word, b.page(5), 1).reason == popcorn::stop_reason::fault);
  b.pulse_reset();
  REQUIRE(b.cpu(bench::str_word, b.page(5), 2).reason == popcorn::stop_reason::user);
  CHECK(b.word(b.page(5)) == 2);
  b.write(2, "WPR2", 1u << 1);
  REQUIRE(b.cpu(bench::str_word, b.page(33), 3).reason == popcorn::stop_reason::fault);
  b.reset(popcorn::reset_kind::software);
  REQUIRE(b.cpu(bench::str_word, b.page(33), 4).reason == popcorn::stop_reason::user);
  CHECK(b.word(b.page(33)) == 4);
}

TEST_CASE(
    "a protection set after the engine cached the page as writable, by a bus write or a poke of "
    "either word, refuses the next write")
{
  using bench = ramcfg_cases::bench;
  struct leg
  {
    std::string_view reg;
    unsigned         page;
    bool             poke;
  };
  for(auto const one : {
          leg{"WPR1", 5,  false},
          leg{"WPR1", 5,  true },
          leg{"WPR2", 33, false},
          leg{"WPR2", 33, true },
  })
  {
    CAPTURE(one.reg);
    CAPTURE(one.poke);
    ramcfg_cases::bench const b;
    REQUIRE(b.cpu(bench::str_word, b.page(one.page), 1).reason == popcorn::stop_reason::user);
    auto const bit = 1u << (one.page % 32);
    if(one.poke)
    {
      auto const offset = b.at(2, one.reg) - b.base();
      b.f->target->peripheral("RAMCFG").poke(offset, bit);
      b.f->target->model("RAMCFG")->on_poked(offset);
    }
    else
    {
      REQUIRE(b.store(2, one.reg, bit).reason == popcorn::stop_reason::user);
    }
    REQUIRE(b.cpu(bench::str_word, b.page(one.page), 2).reason == popcorn::stop_reason::fault);
    CHECK(b.word(b.page(one.page)) == 1);
  }
}

TEST_CASE("a protected page restored from a snapshot into a fresh machine refuses the next write")
{
  using bench = ramcfg_cases::bench;
  std::vector<std::byte> saved;
  {
    ramcfg_cases::bench const b;
    b.write(2, "WPR1", 1u << 5);
    saved = b.encoded();
  }
  ramcfg_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  CHECK(fresh.peek(2, "WPR1") == 1u << 5);
  REQUIRE(fresh.cpu(bench::str_word, fresh.page(5), 7).reason == popcorn::stop_reason::fault);
  REQUIRE(fresh.cpu(bench::str_word, fresh.page(4), 7).reason == popcorn::stop_reason::user);
}

TEST_CASE(
    "measured: a DMA write to a protected page fails and leaves it, a DMA read is served, and "
    "strict_peripherals logs and raises nothing for it")
{
  for(bool const strict : {false, true})
  {
    CAPTURE(strict);
    ramcfg_cases::bench const b{strict};
    b.put(b.page(5), 0x1234'5678);
    b.write(2, "WPR1", 1u << 5);
    auto&          bus = b.ramcfg_services();
    constexpr auto dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
    CHECK_FALSE(bus.write(b.page(5), 4, 0x1111, dma).has_value());
    std::vector<std::byte> const block(16);
    CHECK_FALSE(bus.write_block(b.page(5) - 8, block, dma).has_value());
    CHECK(b.word(b.page(5)) == 0x1234'5678);
    CHECK(bus.read(b.page(5), 4, dma) == 0x1234'5678u);
    CHECK(bus.write(b.page(4), 4, 0x2222, dma).has_value());
    CHECK(b.logged.empty());
  }
}

TEST_CASE(
    "the RAMCFG write extent is the run of unprotected SRAM2 pages around the access, the read "
    "extent all of SRAM2, and outside SRAM2 the addresses up to it")
{
  ramcfg_cases::bench const b;
  b.write(2, "WPR1", (1u << 5) | (1u << 9));
  auto&          firewall = b.ramcfg_firewall();
  constexpr auto cpu      = popcorn::bus_attrs{.by = popcorn::initiator::cpu};
  using popcorn::arch::memory_op;
  using extent = popcorn::periph::memory_extent;
  CHECK(
      firewall.allowed_extent(b.page(7) + 4, 4, cpu, memory_op::write)
      == extent{.first = b.page(6), .last = b.page(9) - 1});
  CHECK(
      firewall.allowed_extent(b.page(2), 4, cpu, memory_op::write)
      == extent{.first = b.page(0), .last = b.page(5) - 1});
  CHECK(
      firewall.allowed_extent(b.page(20), 4, cpu, memory_op::write)
      == extent{.first = b.page(10), .last = b.page(64) - 1});
  CHECK(
      firewall.allowed_extent(b.page(5), 4, cpu, memory_op::read)
      == extent{.first = b.page(0), .last = b.page(64) - 1});
  auto const below = firewall.allowed_extent(b.spec.sram1_start, 4, cpu, memory_op::write);
  CHECK(below.first <= b.spec.sram1_start);
  CHECK(below.last == b.page(0) - 1);
  auto const above = firewall.allowed_extent(b.page(64), 4, cpu, memory_op::write);
  CHECK(above.first == b.page(64));
  CHECK(above.last >= b.page(64) + 0xfff);
}

TEST_CASE(
    "measured: an erase of SRAM2 zeroes its protected pages with no fault, which stay protected")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  for(auto const index : {4u, 5u, 6u})
  {
    b.put(b.page(index), 0xaaaa'0000 + index);
  }
  b.write(2, "WPR1", 1u << 5);
  b.erase(2);
  b.idle(bench::erase_ps(0x1'0000, b.spec.hclk_hz) + 1'000'000);
  CHECK(b.read(2, "ISR") == 0);
  for(auto const index : {4u, 5u, 6u})
  {
    CAPTURE(index);
    CHECK(b.word(b.page(index)) == 0);
  }
  REQUIRE(b.cpu(bench::str_word, b.page(5), 1).reason == popcorn::stop_reason::fault);
  REQUIRE(b.cpu(bench::str_word, b.page(4), 1).reason == popcorn::stop_reason::user);
}

TEST_CASE(
    "inferred: exception stacking into a write-protected SRAM2 page is a stacking BusFault and "
    "writes no word of the frame")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  for(std::uint32_t at = b.page(6) - 0x10; at < b.page(6) + 0x10; at += 4)
  {
    b.put(at, 0xa5a5'a5a5);
  }
  b.write(2, "WPR1", 1u << 5);
  b.f->set("msp", b.page(6) + 0x10);
  REQUIRE(b.cpu(0xdf00, 0, 0).reason == popcorn::stop_reason::fault);
  CHECK(b.word(bench::cfsr) == 0x1000);
  for(std::uint32_t at = b.page(6) - 0x10; at < b.page(6) + 0x10; at += 4)
  {
    CAPTURE(at);
    CHECK(b.word(at) == 0xa5a5'a5a5);
  }
}

TEST_CASE(
    "measured: a GPDMA copy into a protected page sets DTEF and leaves the page, its write grant "
    "stops at the page, and a copy from it completes")
{
  ramcfg_cases::bench const b;
  using bench                  = ramcfg_cases::bench;
  constexpr std::uint32_t from = 0x2000'2000;
  for(std::uint32_t i = 0; i < 8; ++i)
  {
    b.put(from + 4 * i, 0x1000'0000 + i);
  }
  b.put(b.page(5), 0x5555'5555);
  b.put(b.page(5) + 4, 0x5555'5556);
  b.write(2, "WPR1", 1u << 5);
  CHECK((b.gpdma_copy(from, b.page(5), 16) & bench::gpdma_dtef) != 0);
  CHECK(b.word(b.page(5)) == 0x5555'5555);
  CHECK((b.gpdma_copy(from, b.page(5) - 16, 32) & bench::gpdma_dtef) != 0);
  CHECK(b.word(b.page(5) - 4) == 0x1000'0003);
  CHECK(b.word(b.page(5)) == 0x5555'5555);
  CHECK(b.word(b.page(5) + 4) == 0x5555'5556);
  CHECK((b.gpdma_copy(from, b.page(4), 16) & bench::gpdma_tcf) != 0);
  CHECK(b.word(b.page(4) + 12) == 0x1000'0003);
  CHECK((b.gpdma_copy(b.page(5), from + 0x100, 8) & bench::gpdma_tcf) != 0);
  CHECK(b.word(from + 0x104) == 0x5555'5556);
  CHECK((b.gpdma_copy(from, from + 0x200, 64) & bench::gpdma_tcf) != 0);
  CHECK(b.word(from + 0x200 + 28) == 0x1000'0007);
}

TEST_CASE("a CPU write the protection refuses reports nothing to a watch on the word")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  b.write(2, "WPR1", 1u << 5);
  int        hits  = 0;
  auto const watch = b.f->target->add_watch(
      b.page(5), 4, popcorn::core::watch_kind::write, [&hits](popcorn::core::watch_hit const&) {
        ++hits;
        return popcorn::core::watch_action::resume;
      });
  REQUIRE(b.cpu(bench::str_word, b.page(5), 1).reason == popcorn::stop_reason::fault);
  CHECK(hits == 0);
  REQUIRE(b.cpu(bench::str_word, b.page(4), 1).reason == popcorn::stop_reason::user);
}

TEST_CASE(
    "inferred: an unaligned CPU word store from an unprotected page into a protected one is a "
    "precise BusFault, the bytes in the unprotected page land and the protected page is left")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  b.put(b.page(5) - 4, 0x4444'4444);
  b.put(b.page(5), 0x5555'5555);
  b.write(2, "WPR1", 1u << 5);
  REQUIRE(b.cpu(bench::str_word, b.page(5) - 2, 0x1122'3344).reason == popcorn::stop_reason::fault);
  CHECK((b.word(bench::cfsr) & 0x200u) != 0);
  CHECK(b.word(b.page(5)) == 0x5555'5555);
  CHECK(b.word(b.page(5) - 4) == 0x3344'4444);
}

TEST_CASE("the zeroing of an erase asks the firewalls once per word of a protected page")
{
  ramcfg_cases::bench const b{ramcfg_cases::counting_tag{}};
  using bench = ramcfg_cases::bench;
  b.write(2, "WPR1", 1u << 5);
  b.counter->calls.clear();
  b.erase(2);
  b.idle(bench::erase_ps(0x1'0000, b.spec.hclk_hz) + 1'000'000);
  CHECK(b.counter->between(b.page(5), b.page(6)) == 256);
  CHECK(b.counter->between(b.page(6), b.page(7)) <= 1);
}

TEST_CASE(
    "a DMA block write with the attributes of the erase after it still refuses the last word "
    "of a protected last page")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  b.write(2, "WPR2", 1u << 31);
  b.erase(2);
  b.idle(bench::erase_ps(0x1'0000, b.spec.hclk_hz) + 1'000'000);
  std::vector<std::byte> const word(4, std::byte{0x5a});
  CHECK_FALSE(
      b.ramcfg_services()
          .write_block(b.page(64) - 4, word, popcorn::bus_attrs{.by = popcorn::initiator::dma})
          .has_value());
  CHECK(b.word(b.page(64) - 4) == 0);
}

TEST_CASE("a GPDMA copy between two SRAM1 buffers asks the firewalls once per side")
{
  ramcfg_cases::bench const b{ramcfg_cases::counting_tag{}};
  using bench                  = ramcfg_cases::bench;
  constexpr std::uint32_t from = 0x2000'2000;
  constexpr std::uint32_t to   = 0x2000'3000;
  b.counter->calls.clear();
  auto const status = b.gpdma_copy(from, to, 16);
  CAPTURE(status);
  CHECK((status & bench::gpdma_tcf) != 0);
  CHECK(b.counter->between(from, from + 16) == 1);
  CHECK(b.counter->between(to, to + 16) == 1);
}

TEST_CASE(
    "measured: during a software erase a CPU store of every size into the SRAM raises model_error "
    "on the STM32U5 with or without strict_peripherals, lands on the STM32H5, a read gives 0 and a "
    "store after SRAMBUSY falls lands")
{
  using bench = ramcfg_cases::bench;
  for(bool const strict : {false, true})
  {
    for(auto const insn : {bench::str_word, bench::str_half, bench::str_byte})
    {
      CAPTURE(strict);
      CAPTURE(insn);
      bench const b{strict};
      auto const  at = b.page(6) + 0x20;
      b.erase(2);
      REQUIRE(b.read(2, "ISR") == 0x100);
      if(b.spec.erase_write_raises)
      {
        CHECK_THROWS_AS(std::ignore = b.second(insn, at, 0xdead'beef), popcorn::model_error);
        CHECK(b.reg("pc") == 0x2000'0104);
        CHECK(b.reg("r3") == 1);
        CHECK(b.reg("r4") == 0);
        CHECK(b.word(at) == 0);
        CHECK(b.logged.size() == 1);
      }
      else
      {
        REQUIRE(b.second(insn, at, 0xdead'beef).reason == popcorn::stop_reason::user);
        CHECK(b.word(at) != 0);
      }
      b.f->set("pc", popcorn::testing::sym(b.spec.firmware, "idle"));
      REQUIRE(b.second(bench::ldr_word, b.page(7), 0).reason == popcorn::stop_reason::user);
      CHECK(b.reg("r2") == 0);
      b.f->set("pc", popcorn::testing::sym(b.spec.firmware, "idle"));
      b.idle_to(b.first_due());
      REQUIRE(b.read(2, "ISR") == 0);
      REQUIRE(b.second(bench::str_word, at, 0x1234'5678).reason == popcorn::stop_reason::user);
      CHECK(b.word(at) == 0x1234'5678);
    }
  }
}

TEST_CASE(
    "measured: a store into a protected page of an SRAM during its software erase raises "
    "model_error on the STM32U5, the erase rule before the protection")
{
  ramcfg_cases::bench const b;
  using bench = ramcfg_cases::bench;
  if(not b.spec.erase_write_raises)
  {
    return;
  }
  b.write(2, "WPR1", 1u << 5);
  b.erase(2);
  CHECK_THROWS_AS(std::ignore = b.second(bench::str_word, b.page(5), 1), popcorn::model_error);
  CHECK(b.word(b.page(5)) == 0);
}

TEST_CASE(
    "measured: exception stacking into an SRAM during its software erase stops with model_error "
    "on the STM32U5 and writes no word of the frame")
{
  ramcfg_cases::bench const b;
  if(not b.spec.erase_write_raises)
  {
    return;
  }
  b.erase(2);
  for(std::uint32_t at = b.page(6) - 0x10; at < b.page(6) + 0x10; at += 4)
  {
    b.put(at, 0xa5a5'a5a5);
  }
  b.f->set("msp", b.page(6) + 0x10);
  CHECK_THROWS_AS(std::ignore = b.cpu(0xdf00, 0, 0), popcorn::model_error);
  for(std::uint32_t at = b.page(6) - 0x10; at < b.page(6) + 0x10; at += 4)
  {
    CAPTURE(at);
    CHECK(b.word(at) == 0xa5a5'a5a5);
  }
}

TEST_CASE(
    "a frame stacked from SRAM1 into SRAM2 during its software erase writes no word on the "
    "STM32U5, nor does a host call whose stack arguments straddle into it")
{
  using popcorn::arch::call_arg;
  using popcorn::arch::value_kind;
  ramcfg_cases::bench const b;
  if(not b.spec.erase_write_raises)
  {
    return;
  }
  auto const start = b.spec.sram2_start;
  b.erase(2);
  for(std::uint32_t at = start - 0x10; at < start + 0x10; at += 4)
  {
    b.put(at, 0xa5a5'a5a5);
  }
  auto const unchanged = [&] {
    for(std::uint32_t at = start - 0x10; at < start + 0x10; at += 4)
    {
      CAPTURE(at);
      CHECK(b.word(at) == 0xa5a5'a5a5);
    }
  };
  b.f->set("msp", start + 0x10);
  CHECK_THROWS_AS(std::ignore = b.cpu(0xdf00, 0, 0), popcorn::model_error);
  unchanged();
  std::vector<call_arg> args;
  for(std::uint32_t index = 0; index < 8; ++index)
  {
    args.push_back({.kind = value_kind::i32, .bits = 0x1000 + index});
  }
  popcorn::arch::call_frame frame{
      .entry           = popcorn::testing::sym(b.spec.firmware, "idle"),
      .args            = std::move(args),
      .returns         = value_kind::i32,
      .return_sentinel = 0x2000'0000,
      .stack           = start + 8};
  CHECK_THROWS_AS(b.f->target->begin_call(frame), popcorn::model_error);
  CHECK_FALSE(b.f->target->in_call());
  unchanged();
}

TEST_CASE(
    "a CPU block that straddles from SRAM1 into SRAM2 during its software erase writes no word on "
    "the STM32U5, also after a CPU block below it left a write grant over SRAM1")
{
  ramcfg_cases::bench const b;
  if(not b.spec.erase_write_raises)
  {
    return;
  }
  auto const                   start = b.spec.sram2_start;
  constexpr auto               cpu   = popcorn::bus_attrs{.by = popcorn::initiator::cpu};
  std::vector<std::byte> const block(32, std::byte{0x5a});
  b.erase(2);
  auto& bus = b.ramcfg_services();
  REQUIRE(bus.write_block(start - 0x40, block, cpu).has_value());
  CHECK(b.word(start - 0x40) == 0x5a5a'5a5a);
  for(std::uint32_t at = start - 0x10; at < start + 0x10; at += 4)
  {
    b.put(at, 0xa5a5'a5a5);
  }
  CHECK_THROWS_AS(std::ignore = bus.write_block(start - 0x10, block, cpu), popcorn::model_error);
  for(std::uint32_t at = start - 0x10; at < start + 0x10; at += 4)
  {
    CAPTURE(at);
    CHECK(b.word(at) == 0xa5a5'a5a5);
  }
}

TEST_CASE(
    "inferred: a CPU store into SRAM2 during the erase a system reset starts by its option bit "
    "lands, only the software erase raises")
{
  using bench      = ramcfg_cases::bench;
  auto const& spec = ramcfg_cases::the_rig();
  bench const b{ramcfg_cases::with_option(spec.desc(), spec.option_reg, "SRAM2_RST", false)};
  b.f->target->reset(popcorn::reset_kind::software);
  b.f->set("pc", popcorn::testing::sym(spec.firmware, "idle"));
  REQUIRE(b.second(bench::str_word, b.page(6), 0x77).reason == popcorn::stop_reason::user);
  REQUIRE(b.read(2, "ISR") == 0x100);
  CHECK(b.word(b.page(6)) == 0x77);
  CHECK(b.logged.empty());
}

TEST_CASE(
    "a poke of M2CR that sets or clears SRAMER arms or disarms the erase write rule as a "
    "bus write does")
{
  using bench     = ramcfg_cases::bench;
  auto const poke = [](bench const& b, std::uint32_t value) {
    auto const offset = b.at(2, "CR") - b.base();
    b.f->target->peripheral("RAMCFG").poke(offset, value);
    b.f->target->model("RAMCFG")->on_poked(offset);
  };
  {
    bench const b;
    REQUIRE(b.second(bench::str_word, b.page(6), 1).reason == popcorn::stop_reason::user);
    poke(b, ramcfg_cases::sramer);
    if(b.spec.erase_write_raises)
    {
      CHECK_THROWS_AS(std::ignore = b.second(bench::str_word, b.page(6), 2), popcorn::model_error);
      CHECK(b.word(b.page(6)) == 1);
    }
    else
    {
      REQUIRE(b.second(bench::str_word, b.page(6), 2).reason == popcorn::stop_reason::user);
    }
  }
  {
    bench const b;
    REQUIRE(b.second(bench::str_word, b.page(6), 1).reason == popcorn::stop_reason::user);
    b.erase(2);
    if(b.spec.erase_write_raises)
    {
      CHECK_THROWS_AS(std::ignore = b.second(bench::str_word, b.page(6), 2), popcorn::model_error);
    }
  }
  {
    bench const b;
    b.erase(2);
    poke(b, 0);
    REQUIRE(b.second(bench::str_word, b.page(6), 3).reason == popcorn::stop_reason::user);
    CHECK(b.word(b.page(6)) == 3);
  }
}

TEST_CASE(
    "during a software erase a CPU host block write raises on the STM32U5, and a DMA or filtered "
    "debugger write before a CPU store, or a DMA write during the erase before a store after it, "
    "lets no grant through")
{
  using bench                      = ramcfg_cases::bench;
  constexpr auto               dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  constexpr auto               cpu = popcorn::bus_attrs{.by = popcorn::initiator::cpu};
  std::vector<std::byte> const block(16, std::byte{0x5a});
  {
    bench const b;
    b.erase(2);
    auto& bus = b.ramcfg_services();
    if(b.spec.erase_write_raises)
    {
      CHECK_THROWS_AS(std::ignore = bus.write_block(b.page(6), block, cpu), popcorn::model_error);
      CHECK(b.word(b.page(6)) == 0);
      REQUIRE(bus.write_block(b.page(6) + 0x40, block, dma).has_value());
      CHECK_THROWS_AS(
          std::ignore = b.second(bench::str_word, b.page(6) + 0x44, 1), popcorn::model_error);
      REQUIRE(b.f->target->mem(true).write(b.page(6) + 0x80, 4, 7).has_value());
      CHECK_THROWS_AS(
          std::ignore = b.second(bench::str_word, b.page(6) + 0x80, 1), popcorn::model_error);
    }
    else
    {
      CHECK(bus.write_block(b.page(6), block, cpu).has_value());
    }
  }
  {
    bench const b;
    b.erase(2);
    REQUIRE(b.ramcfg_services().write_block(b.page(6), block, dma).has_value());
    b.idle_to(b.first_due());
    REQUIRE(b.second(bench::str_word, b.page(6) + 4, 0x99).reason == popcorn::stop_reason::user);
    CHECK(b.word(b.page(6) + 4) == 0x99);
  }
}

TEST_CASE("a snapshot taken during a software erase restored into a fresh machine keeps the rule")
{
  using bench = ramcfg_cases::bench;
  std::vector<std::byte> saved;
  {
    bench const b;
    b.erase(2);
    saved = b.encoded();
  }
  bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  if(fresh.spec.erase_write_raises)
  {
    CHECK_THROWS_AS(
        std::ignore = fresh.second(bench::str_word, fresh.page(6), 1), popcorn::model_error);
  }
  else
  {
    REQUIRE(fresh.second(bench::str_word, fresh.page(6), 1).reason == popcorn::stop_reason::user);
  }
}

namespace ramcfg_cases
{
inline auto shadow(bench const& b) -> stm32::ecc_shadow_probe const&
{
  auto const* const found = b.f->model_of<stm32::ecc_shadow_probe>("RAMCFG");
  REQUIRE(found != nullptr);
  return *found;
}

inline void clear_ecce(bench const& b, unsigned group)
{
  b.unlock_ecc(group);
  b.write(group, "CR", 0);
}
}

TEST_CASE(
    "measured: clearing ECCE takes one check byte per covered word from memory, the ECC code of "
    "each word, and setting ECCE drops them")
{
  ramcfg_cases::bench const b;
  auto const&               probe = ramcfg_cases::shadow(b);
  struct leg
  {
    unsigned      group;
    std::uint32_t start;
    std::size_t   words;
  };
  for(auto const one : {
          leg{2, b.spec.sram2_start, 0x1'0000 / 4},
          leg{3, b.spec.sram3_start, 0x4'0000 / 4},
  })
  {
    CAPTURE(one.group);
    CHECK(probe.check_bytes(one.group).empty());
    b.write(one.group, "CR", ramcfg_cases::ecce);
    CHECK(probe.check_bytes(one.group).empty());
    b.put(one.start, 0x1234'5678);
    b.put(one.start + 4 * (one.words - 1), 0xFFFF'FFFF);
    ramcfg_cases::clear_ecce(b, one.group);
    REQUIRE(b.read(one.group, "CR") == 0);
    auto const check = probe.check_bytes(one.group);
    REQUIRE(check.size() == one.words);
    CHECK(check[0] == 0x1A);
    CHECK(check[1] == 0);
    CHECK(check[one.words - 1] == 0x0C);
    b.put(one.start, 0x8765'4321);
    CHECK(probe.check_bytes(one.group)[0] == 0x1A);
    b.write(one.group, "CR", ramcfg_cases::ecce);
    CHECK(probe.check_bytes(one.group).empty());
  }
  b.write(5, "CR", ramcfg_cases::ecce);
  ramcfg_cases::clear_ecce(b, 5);
  auto const& units = b.f->target->description().regions;
  auto const  backup =
      std::ranges::find(units, std::string_view{"BKPSRAM_NS"}, &popcorn::region_desc::name);
  REQUIRE(backup != units.end());
  CHECK(probe.check_bytes(5).size() == backup->size / 4);
}

TEST_CASE("a live SRAM3 shadow of 64 Ki check bytes grows the snapshot by less than 70 KB")
{
  ramcfg_cases::bench const b;
  auto const                before = b.encoded().size();
  b.write(3, "CR", ramcfg_cases::ecce);
  ramcfg_cases::clear_ecce(b, 3);
  REQUIRE(ramcfg_cases::shadow(b).check_bytes(3).size() == 0x4'0000 / 4);
  CHECK(b.encoded().size() - before < 70'000);
}

TEST_CASE(
    "measured: a system reset that clears ECCE takes the check bytes from memory, and the reset "
    "erase of an erase option bit zeroes memory and a live shadow, inferred")
{
  {
    ramcfg_cases::bench const b;
    b.put(b.spec.sram2_start, 0x1234'5678);
    b.write(2, "CR", ramcfg_cases::ecce);
    b.reset(popcorn::reset_kind::software);
    REQUIRE(b.read(2, "CR") == 0);
    auto const check = ramcfg_cases::shadow(b).check_bytes(2);
    REQUIRE(check.size() == 0x1'0000 / 4);
    CHECK(check[0] == 0x1A);
  }
  auto const&               spec = ramcfg_cases::the_rig();
  ramcfg_cases::bench const b{
      ramcfg_cases::with_option(spec.desc(), spec.option_reg, "SRAM2_RST", false)};
  b.put(b.spec.sram2_start, 0x1234'5678);
  b.write(2, "CR", ramcfg_cases::ecce);
  ramcfg_cases::clear_ecce(b, 2);
  REQUIRE(ramcfg_cases::shadow(b).check_bytes(2).size() == 0x1'0000 / 4);
  REQUIRE(ramcfg_cases::shadow(b).check_bytes(2)[0] == 0x1A);
  b.reset(popcorn::reset_kind::software);
  CHECK(b.word(b.spec.sram2_start) == 0);
  auto const check = ramcfg_cases::shadow(b).check_bytes(2);
  REQUIRE(check.size() == 0x1'0000 / 4);
  CHECK(std::ranges::all_of(check, [](std::uint8_t byte) { return byte == 0; }));
}

TEST_CASE(
    "measured: a reset that clears ECCE takes the check bytes from memory, a reset with ECCE "
    "clear keeps them and memory, and an erase zeroes both")
{
  ramcfg_cases::bench const b;
  auto const&               probe = ramcfg_cases::shadow(b);
  auto const                start = b.spec.sram2_start;
  b.put(start, 0x1234'5678);
  b.write(2, "CR", ramcfg_cases::ecce);
  b.pulse_reset();
  REQUIRE(b.read(2, "CR") == 0);
  REQUIRE(probe.check_bytes(2).size() == 0x1'0000 / 4);
  CHECK(probe.check_bytes(2)[0] == 0x1A);
  CHECK(b.word(start) == 0x1234'5678);
  b.put(start, 0x8765'4321);
  b.pulse_reset();
  REQUIRE(probe.check_bytes(2).size() == 0x1'0000 / 4);
  CHECK(probe.check_bytes(2)[0] == 0x1A);
  CHECK(b.word(start) == 0x8765'4321);
  b.reset(popcorn::reset_kind::software);
  REQUIRE(probe.check_bytes(2).size() == 0x1'0000 / 4);
  CHECK(probe.check_bytes(2)[0] == 0x1A);
  b.erase(2);
  CHECK(b.word(start) == 0);
  CHECK(std::ranges::all_of(probe.check_bytes(2), [](std::uint8_t byte) { return byte == 0; }));
}

TEST_CASE("a snapshot with check bytes live restores them into a fresh machine")
{
  std::vector<std::byte>    saved;
  std::vector<std::uint8_t> before;
  {
    ramcfg_cases::bench const b;
    b.put(b.spec.sram2_start + 8, 0x1234'5678);
    b.write(2, "CR", ramcfg_cases::ecce);
    ramcfg_cases::clear_ecce(b, 2);
    auto const check = ramcfg_cases::shadow(b).check_bytes(2);
    before.assign(check.begin(), check.end());
    saved = b.encoded();
  }
  REQUIRE(before.size() == 0x1'0000 / 4);
  ramcfg_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  auto const check = ramcfg_cases::shadow(fresh).check_bytes(2);
  CHECK(std::vector<std::uint8_t>(check.begin(), check.end()) == before);
  CHECK(check[2] == 0x1A);
}

TEST_CASE("code in SRAM2 rewritten through the RAMCFG write path runs as the new code")
{
  ramcfg_cases::bench const b;
  auto const                code = b.spec.sram2_start + 0x100;
  auto const                run  = [&](std::array<std::uint16_t, 2> halves) {
    std::vector<std::byte> bytes;
    for(auto const half : halves)
    {
      bytes.push_back(static_cast<std::byte>(half & 0xffu));
      bytes.push_back(static_cast<std::byte>(half >> 8));
    }
    REQUIRE(popcorn::periph::stm32::write_through(b.ramcfg_services(), code, bytes));
    b.f->set("pc", code | 1u);
    REQUIRE(
        b.f->run_to_stop({.max_instructions = popcorn::icount{3}}).reason
        == popcorn::stop_reason::user);
    return b.reg("r0");
  };
  CHECK(run({0x2001, 0xbe00}) == 1);
  CHECK(run({0x2002, 0xbe00}) == 2);
}

namespace ramcfg_cases
{
inline void inject(
    bench const&  b,
    unsigned      group,
    std::uint32_t at,
    std::uint32_t written,
    std::uint32_t mask,
    std::uint32_t control = ecce)
{
  b.write(group, "CR", ecce);
  b.put(at, written);
  clear_ecce(b, group);
  b.put(at, written ^ mask);
  b.write(group, "CR", control);
}

inline auto kind_of(stm32::ecc::entry const& one) -> stm32::ecc::syndrome_kind
{
  return static_cast<stm32::ecc::syndrome_kind>(one.kind);
}
}

TEST_CASE(
    "measured: the reference manual procedure leaves a single error corrected and a double error "
    "raw in SRAM2, and clearing ECCE restores the raw word, reads it with no entry, and setting "
    "it again finds the error again")
{
  using popcorn::periph::stm32::ecc::syndrome_kind;
  using ramcfg_cases::kind_of;
  ramcfg_cases::bench const b;
  auto const&               probe = ramcfg_cases::shadow(b);
  auto const                at    = b.spec.sram2_start + 0x400;
  constexpr std::uint32_t   word  = 0x1234'5678;
  b.erase(2);
  b.idle_to(b.first_due());
  ramcfg_cases::inject(b, 2, at, word, 1);
  REQUIRE(probe.entries(2).size() == 1);
  CHECK(probe.entries(2)[0].word == 0x100);
  CHECK(probe.entries(2)[0].raw == (word ^ 1));
  CHECK(kind_of(probe.entries(2)[0]) == syndrome_kind::data_bit);
  CHECK(b.word(at) == word);
  CHECK(probe.check_bytes(2).empty());
  ramcfg_cases::clear_ecce(b, 2);
  CHECK(probe.entries(2).empty());
  CHECK(b.word(at) == (word ^ 1));
  REQUIRE(probe.check_bytes(2).size() == 0x1'0000 / 4);
  CHECK(probe.check_bytes(2)[0x100] == popcorn::periph::stm32::ecc::code(word));
  b.write(2, "CR", ramcfg_cases::ecce);
  REQUIRE(probe.entries(2).size() == 1);
  CHECK(b.word(at) == word);
  for(std::uint32_t const mask : {3u, 0x8000'0001u})
  {
    CAPTURE(mask);
    ramcfg_cases::clear_ecce(b, 2);
    b.put(at, word);
    b.write(2, "CR", ramcfg_cases::ecce);
    CHECK(probe.entries(2).empty());
    CHECK(b.word(at) == word);
    ramcfg_cases::inject(b, 2, at, word, mask);
    REQUIRE(probe.entries(2).size() == 1);
    CHECK(kind_of(probe.entries(2)[0]) == syndrome_kind::double_error);
    CHECK(b.word(at) == (word ^ mask));
  }
}

TEST_CASE(
    "measured: an error survives RAMCFGRST and a system reset, read corrected or raw once "
    "ECCE is set again, and an erase clears it with the word reading 0")
{
  using popcorn::periph::stm32::ecc::syndrome_kind;
  using ramcfg_cases::kind_of;
  ramcfg_cases::bench const b;
  auto const&               probe = ramcfg_cases::shadow(b);
  auto const                at    = b.spec.sram2_start + 0x800;
  ramcfg_cases::inject(b, 2, at, 0xcafe'f00d, 1u << 4);
  REQUIRE(probe.entries(2).size() == 1);
  b.pulse_reset();
  CHECK(probe.entries(2).empty());
  CHECK(b.word(at) == (0xcafe'f00d ^ (1u << 4)));
  b.write(2, "CR", ramcfg_cases::ecce);
  REQUIRE(probe.entries(2).size() == 1);
  CHECK(kind_of(probe.entries(2)[0]) == syndrome_kind::data_bit);
  CHECK(b.word(at) == 0xcafe'f00d);
  ramcfg_cases::clear_ecce(b, 2);
  b.put(at, 0xcafe'f00d ^ 0x30u);
  b.write(2, "CR", ramcfg_cases::ecce);
  REQUIRE(probe.entries(2).size() == 1);
  b.reset(popcorn::reset_kind::software);
  b.write(2, "CR", ramcfg_cases::ecce);
  REQUIRE(probe.entries(2).size() == 1);
  CHECK(kind_of(probe.entries(2)[0]) == syndrome_kind::double_error);
  CHECK(b.word(at) == (0xcafe'f00d ^ 0x30u));
  b.erase(2);
  CHECK(probe.entries(2).empty());
  CHECK(b.word(at) == 0);
}

TEST_CASE("a snapshot with an entry restores it into a fresh machine")
{
  std::vector<std::byte> saved;
  {
    ramcfg_cases::bench const b;
    ramcfg_cases::inject(b, 2, b.spec.sram2_start + 0x40, 0x1111'2222, 1u << 9);
    REQUIRE(ramcfg_cases::shadow(b).entries(2).size() == 1);
    saved = b.encoded();
  }
  ramcfg_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  auto const entries = ramcfg_cases::shadow(fresh).entries(2);
  REQUIRE(entries.size() == 1);
  CHECK(entries[0].word == 0x10);
  CHECK(entries[0].raw == (0x1111'2222 ^ (1u << 9)));
  CHECK(fresh.word(fresh.spec.sram2_start + 0x40) == 0x1111'2222);
}

TEST_CASE(
    "a data error in code in SRAM2 corrected when ECCE is set runs as the corrected code, and "
    "65536 errors over SRAM3 log one warning")
{
  ramcfg_cases::bench const b;
  auto const                code = b.spec.sram2_start + 0x200;
  b.write(2, "CR", ramcfg_cases::ecce);
  b.put(code, 0xbe00'2001);
  ramcfg_cases::clear_ecce(b, 2);
  b.f->set("pc", code | 1u);
  REQUIRE(
      b.f->run_to_stop({.max_instructions = popcorn::icount{3}}).reason
      == popcorn::stop_reason::user);
  REQUIRE(b.reg("r0") == 1);
  b.put(code, 0xbe00'2003);
  b.f->set("pc", code | 1u);
  REQUIRE(
      b.f->run_to_stop({.max_instructions = popcorn::icount{3}}).reason
      == popcorn::stop_reason::user);
  REQUIRE(b.reg("r0") == 3);
  b.write(2, "CR", ramcfg_cases::ecce);
  REQUIRE(ramcfg_cases::shadow(b).entries(2).size() == 1);
  b.f->set("pc", code | 1u);
  REQUIRE(
      b.f->run_to_stop({.max_instructions = popcorn::icount{3}}).reason
      == popcorn::stop_reason::user);
  CHECK(b.reg("r0") == 1);

  b.write(3, "CR", ramcfg_cases::ecce);
  ramcfg_cases::clear_ecce(b, 3);
  std::vector<std::byte> const ones(0x4'0000, std::byte{0x01});
  REQUIRE(b.f->target->mem().write_block(b.spec.sram3_start, ones).has_value());
  auto const before = b.logged.size();
  b.write(3, "CR", ramcfg_cases::ecce);
  CHECK(ramcfg_cases::shadow(b).entries(3).size() == 0x1'0000);
  CHECK(b.logged.size() == before + 1);
}

TEST_CASE(
    "ECCE set by a firmware store corrects a word the same block then loads, and translated code "
    "the correction rewrites runs as the corrected code after an ISB")
{
  ramcfg_cases::bench const b;
  auto const                code     = b.spec.sram2_start + 0x300;
  auto const                data     = b.spec.sram2_start + 0x340;
  auto const                put_code = [&](std::uint32_t tail) {
    b.put(code, 0x681a'6001);
    b.put(code + 4, 0x8f6f'f3bf);
    b.put(code + 8, tail);
  };
  b.write(2, "CR", ramcfg_cases::ecce);
  put_code(0xbe00'2001);
  b.put(data, 0x5a5a'0f0f);
  ramcfg_cases::clear_ecce(b, 2);
  b.put(code + 8, 0xbe00'2003);
  b.put(data, 0x5a5a'0f0f ^ (1u << 20));
  b.f->set("pc", (code + 8) | 1u);
  REQUIRE(
      b.f->run_to_stop({.max_instructions = popcorn::icount{3}}).reason
      == popcorn::stop_reason::user);
  REQUIRE(b.reg("r0") == 3);
  b.f->set("r0", b.at(2, "CR"));
  b.f->set("r1", ramcfg_cases::ecce);
  b.f->set("r2", 0);
  b.f->set("r3", data);
  b.f->set("pc", code | 1u);
  REQUIRE(
      b.f->run_to_stop({.max_instructions = popcorn::icount{6}}).reason
      == popcorn::stop_reason::user);
  CHECK(ramcfg_cases::shadow(b).entries(2).size() == 2);
  CHECK(b.reg("r2") == 0x5a5a'0f0f);
  CHECK(b.reg("r0") == 1);
}

TEST_CASE(
    "a host write over an error word at ECCE 1 stays when ECCE is cleared or a system reset "
    "clears it, takes its own check byte and leaves no error at the next ECCE set")
{
  using popcorn::periph::stm32::ecc::code;
  for(bool const by_reset : {false, true})
  {
    for(std::uint32_t const mask : {1u << 6, 3u << 6})
    {
      CAPTURE(by_reset);
      CAPTURE(mask);
      ramcfg_cases::bench const b;
      auto const&               probe = ramcfg_cases::shadow(b);
      auto const                at    = b.spec.sram2_start + 0x600;
      ramcfg_cases::inject(b, 2, at, 0x7654'3210, mask);
      REQUIRE(probe.entries(2).size() == 1);
      b.put(at, 0x0f0f'5a5a);
      if(by_reset)
      {
        b.reset(popcorn::reset_kind::software);
      }
      else
      {
        ramcfg_cases::clear_ecce(b, 2);
      }
      CHECK(b.word(at) == 0x0f0f'5a5a);
      REQUIRE(probe.check_bytes(2).size() == 0x1'0000 / 4);
      CHECK(probe.check_bytes(2)[0x180] == code(0x0f0f'5a5a));
      b.write(2, "CR", ramcfg_cases::ecce);
      CHECK(probe.entries(2).empty());
      CHECK(b.word(at) == 0x0f0f'5a5a);
    }
  }
}

TEST_CASE("65536 errors over SRAM3 grow the snapshot by less than 700 KB")
{
  ramcfg_cases::bench const b;
  b.write(3, "CR", ramcfg_cases::ecce);
  auto const before = b.encoded().size();
  ramcfg_cases::clear_ecce(b, 3);
  std::vector<std::byte> const ones(0x4'0000, std::byte{0x01});
  REQUIRE(b.f->target->mem().write_block(b.spec.sram3_start, ones).has_value());
  b.write(3, "CR", ramcfg_cases::ecce);
  REQUIRE(ramcfg_cases::shadow(b).entries(3).size() == 0x1'0000);
  CHECK(b.encoded().size() - before < 700'000);
}

TEST_CASE(
    "a load of an error word asks RAMCFG at every access and a store drops the error, the other "
    "pages of SRAM2 run unfiltered, and after clearing ECCE no page is filtered")
{
  ramcfg_cases::bench const b{ramcfg_cases::counting_tag{}};
  using bench       = ramcfg_cases::bench;
  auto const& probe = ramcfg_cases::shadow(b);
  auto const  at    = b.page(8) + 0x20;
  b.write(2, "CR", ramcfg_cases::ecce);
  b.put(at, 0x0bad'cafe);
  ramcfg_cases::clear_ecce(b, 2);
  b.put(at, 0x0bad'cafe ^ (1u << 3));
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  REQUIRE(b.store(2, "CR", ramcfg_cases::ecce).reason == popcorn::stop_reason::user);
  REQUIRE(probe.entries(2).size() == 1);
  b.counter->calls.clear();
  for(int pass = 0; pass < 2; ++pass)
  {
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.reg("r2") == 0x0bad'cafe);
    REQUIRE(b.cpu(bench::ldr_word, at + 4, 0).reason == popcorn::stop_reason::user);
  }
  CHECK(probe.entry_reads(2) == 2);
  CHECK(b.counter->between(at, at + 4) == 2);
  CHECK(b.counter->between(at + 4, at + 8) == 2);
  REQUIRE(b.cpu(bench::ldr_word, b.page(20), 0).reason == popcorn::stop_reason::user);
  CHECK(b.counter->between(b.page(20), b.page(21)) == 0);
  REQUIRE(b.cpu(bench::str_byte, at + 1, 0x77).reason == popcorn::stop_reason::user);
  CHECK(probe.entries(2).empty());
  CHECK(b.word(at) == 0x0bad'77fe);
  CHECK(probe.entry_reads(2) == 3);
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  CHECK(probe.entry_reads(2) == 3);
  ramcfg_cases::clear_ecce(b, 2);
  b.write(2, "CR", ramcfg_cases::ecce);
  CHECK(probe.entries(2).empty());

  ramcfg_cases::inject(b, 2, at, 0x0bad'cafe, 1u << 3);
  REQUIRE(probe.entries(2).size() == 1);
  ramcfg_cases::clear_ecce(b, 2);
  b.counter->calls.clear();
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  CHECK(b.reg("r2") == (0x0bad'cafe ^ (1u << 3)));
  CHECK(b.counter->between(b.page(8), b.page(9)) == 0);
  CHECK(probe.entry_reads(2) == 3);
}

TEST_CASE("an error word read after a poke of ECCE to 0 asks RAMCFG for nothing")
{
  ramcfg_cases::bench const b{ramcfg_cases::counting_tag{}};
  using bench       = ramcfg_cases::bench;
  auto const& probe = ramcfg_cases::shadow(b);
  auto const  at    = b.page(12) + 0x8;
  ramcfg_cases::inject(b, 2, at, 0x0123'4567, 1u << 17);
  REQUIRE(probe.entries(2).size() == 1);
  b.f->target->peripheral("RAMCFG").poke(b.at(2, "CR") - b.base(), 0);
  b.counter->calls.clear();
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  CHECK(probe.entry_reads(2) == 0);
  CHECK(b.counter->between(at, at + 4) == 0);
  constexpr auto         dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  std::vector<std::byte> block(16);
  REQUIRE(b.ramcfg_services().read_block(at - 4, block, dma));
  CHECK(probe.entry_reads(2) == 0);
}

TEST_CASE(
    "a GPDMA channel reading an error word with source increment off asks RAMCFG at every beat, "
    "again after a restart, and a DMA block read starting at it asks again")
{
  ramcfg_cases::bench const b;
  using bench                   = ramcfg_cases::bench;
  auto const&             probe = ramcfg_cases::shadow(b);
  auto const              at    = b.page(9) + 0x10;
  constexpr std::uint32_t to    = 0x2000'3000;
  ramcfg_cases::inject(b, 2, at, 0x1357'9bdf, 1u << 30);
  b.write(2, "IER", ramcfg_cases::seie);
  REQUIRE(probe.entries(2).size() == 1);
  CHECK((b.gpdma_copy(at, to, 64, false) & bench::gpdma_tcf) != 0);
  CHECK(probe.entry_reads(2) == 16);
  CHECK(b.word(to + 60) == 0x1357'9bdf);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
  b.write(2, "ICR", ramcfg_cases::sedc);
  CHECK((b.gpdma_copy(at, to, 64, false) & bench::gpdma_tcf) != 0);
  CHECK(probe.entry_reads(2) == 32);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
  constexpr auto         dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  std::vector<std::byte> block(16);
  auto&                  bus = b.ramcfg_services();
  REQUIRE(bus.read_block(at, block, dma));
  REQUIRE(bus.read_block(at, block, dma));
  CHECK(probe.entry_reads(2) == 34);
}

TEST_CASE(
    "a DMA grant taken below an error word stops before it: a GPDMA read across it, a block read "
    "after one that ended below it and a read through the Secure alias reach it, and a GPDMA "
    "write across it drops it")
{
  ramcfg_cases::bench const b;
  using bench                   = ramcfg_cases::bench;
  auto const&             probe = ramcfg_cases::shadow(b);
  auto const              at    = b.page(10) + 0x40;
  constexpr std::uint32_t to    = 0x2000'3000;
  ramcfg_cases::inject(b, 2, at, 0x2468'ace0, 1u << 12);
  REQUIRE(probe.entries(2).size() == 1);
  CHECK((b.gpdma_copy(at - 32, to, 64) & bench::gpdma_tcf) != 0);
  CHECK(probe.entry_reads(2) == 1);
  CHECK(b.word(to + 32) == 0x2468'ace0);
  constexpr auto         dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  std::vector<std::byte> block(16);
  auto&                  bus = b.ramcfg_services();
  REQUIRE(bus.read_block(at - 16, block, dma));
  CHECK(probe.entry_reads(2) == 1);
  REQUIRE(bus.read_block(at, block, dma));
  CHECK(probe.entry_reads(2) == 2);
  CHECK(bus.read(at + 0x1000'0000, 4, dma) == 0x2468'ace0u);
  CHECK(probe.entry_reads(2) == 3);
  b.put(to, 0x1111'1111);
  CHECK((b.gpdma_copy(to - 4, at - 4, 12) & bench::gpdma_tcf) != 0);
  CHECK(probe.entries(2).empty());
  CHECK(b.word(at) == 0x1111'1111);
}

TEST_CASE("65536 errors over SRAM3 cleared by one DMA block write leave no error, under 1 s")
{
#if defined(__SANITIZE_ADDRESS__) or defined(__SANITIZE_THREAD__)
  constexpr auto bound = std::chrono::seconds{10};
#else
  constexpr auto bound = std::chrono::seconds{1};
#endif
  ramcfg_cases::bench const b;
  auto const&               probe = ramcfg_cases::shadow(b);
  b.write(3, "CR", ramcfg_cases::ecce);
  ramcfg_cases::clear_ecce(b, 3);
  std::vector<std::byte> const ones(0x4'0000, std::byte{0x01});
  REQUIRE(b.f->target->mem().write_block(b.spec.sram3_start, ones).has_value());
  b.write(3, "CR", ramcfg_cases::ecce);
  REQUIRE(probe.entries(3).size() == 0x1'0000);
  std::vector<std::byte> const zeros(0x4'0000);
  auto const                   started = std::chrono::steady_clock::now();
  REQUIRE(
      b.ramcfg_services()
          .write_block(b.spec.sram3_start, zeros, popcorn::bus_attrs{.by = popcorn::initiator::dma})
          .has_value());
  CHECK(std::chrono::steady_clock::now() - started < bound);
  CHECK(probe.entries(3).empty());
  CHECK(b.word(b.spec.sram3_start + 0x3'fffc) == 0);
}

TEST_CASE(
    "inferred for a single error, RM0456 6.3.2 for a double one: a byte or halfword write over an "
    "error word reads the word before it drops the error, a word write does not")
{
  using bench = ramcfg_cases::bench;
  for(std::uint32_t const mask : {1u << 8, 3u << 8})
  {
    CAPTURE(mask);
    bench const b;
    auto const& probe = ramcfg_cases::shadow(b);
    auto const  at    = b.page(11) + 0x10;
    ramcfg_cases::inject(b, 2, at, 0x5555'aaaa, mask);
    ramcfg_cases::inject(b, 2, at + 4, 0x5555'aaaa, mask);
    REQUIRE(probe.entries(2).size() == 2);
    REQUIRE(b.cpu(bench::str_half, at + 2, 0x1234).reason == popcorn::stop_reason::user);
    CHECK(probe.entry_reads(2) == 1);
    REQUIRE(b.cpu(bench::str_word, at + 4, 0x1234).reason == popcorn::stop_reason::user);
    CHECK(probe.entry_reads(2) == 1);
    CHECK(probe.entries(2).empty());
  }
}

TEST_CASE(
    "a DMA block grant taken in the STM32U5 SRAM3 part without ECC stops at the ECC range, so a "
    "later DMA read of an SRAM3 error word is counted and a later DMA write drops it, and on the "
    "STM32H5 the same tail is the check byte block, refused")
{
  ramcfg_cases::bench const b;
  auto const&               probe = ramcfg_cases::shadow(b);
  auto const                at    = b.spec.sram3_start + 0x100;
  auto const                tail  = b.spec.sram3_start + 0x4'0000;
  ramcfg_cases::inject(b, 3, at, 0x0101'0101, 1u << 16);
  REQUIRE(probe.entries(3).size() == 1);
  constexpr auto         dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  std::vector<std::byte> block(16);
  auto&                  bus = b.ramcfg_services();
  CHECK(bus.read_block(tail, block, dma).has_value() == b.spec.sram3_plain);
  REQUIRE(bus.read_block(at, block, dma));
  CHECK(probe.entry_reads(3) == 1);
  std::vector<std::byte> const zeros(16);
  CHECK(bus.write_block(tail, zeros, dma).has_value() == b.spec.sram3_plain);
  REQUIRE(bus.write_block(at, zeros, dma).has_value());
  CHECK(probe.entries(3).empty());
}

TEST_CASE(
    "a snapshot with a dead and two live error records restores into a fresh machine that checks "
    "CPU and DMA reads of a live one, and saves the same RAMCFG bytes")
{
  using bench = ramcfg_cases::bench;
  std::vector<std::byte> saved;
  std::vector<std::byte> before;
  auto const             ramcfg_of = [](popcorn::core::snapshot const& taken) {
    auto const& parts = taken.data().models;
    auto const  found =
        std::ranges::find(parts, std::string_view{"RAMCFG"}, &popcorn::core::snapshot_part::owner);
    REQUIRE(found != parts.end());
    return found->data;
  };
  auto const at = 0x200u;
  {
    bench const b;
    auto const  first = b.spec.sram2_start + at;
    b.write(2, "CR", ramcfg_cases::ecce);
    for(std::uint32_t index = 0; index < 3; ++index)
    {
      b.put(first + 4 * index, 0x4444'0000 + index);
    }
    ramcfg_cases::clear_ecce(b, 2);
    for(std::uint32_t index = 0; index < 3; ++index)
    {
      b.put(first + 4 * index, (0x4444'0000 + index) ^ (1u << 20));
    }
    b.write(2, "CR", ramcfg_cases::ecce);
    REQUIRE(ramcfg_cases::shadow(b).entries(2).size() == 3);
    REQUIRE(b.cpu(bench::str_word, first + 8, 7).reason == popcorn::stop_reason::user);
    REQUIRE(ramcfg_cases::shadow(b).entries(2).size() == 2);
    saved  = b.encoded();
    before = ramcfg_of(b.f->target->snapshot());
  }
  bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  CHECK(ramcfg_of(fresh.f->target->snapshot()) == before);
  auto const& probe = ramcfg_cases::shadow(fresh);
  REQUIRE(probe.entries(2).size() == 2);
  auto const word = fresh.spec.sram2_start + at;
  REQUIRE(fresh.cpu(bench::ldr_word, word, 0).reason == popcorn::stop_reason::user);
  CHECK(fresh.reg("r2") == 0x4444'0000);
  constexpr auto dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  CHECK(fresh.ramcfg_services().read(word + 4, 4, dma) == 0x4444'0001u);
  CHECK(probe.entry_reads(2) == 2);
}

TEST_CASE(
    "measured: a read of an error word with its IER bit clear sets no flag and no address with ALE "
    "set, and returns the corrected or raw word")
{
  using bench = ramcfg_cases::bench;
  for(std::uint32_t const mask : {1u << 5, 5u << 5})
  {
    CAPTURE(mask);
    bench const b;
    auto const  at = b.page(4);
    ramcfg_cases::inject(b, 2, at, 0x1122'3344, mask, ramcfg_cases::ecce | ramcfg_cases::ale);
    REQUIRE(ramcfg_cases::shadow(b).entries(2).size() == 1);
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.reg("r2") == (mask == (1u << 5) ? 0x1122'3344u : 0x1122'3344u ^ mask));
    CHECK(b.read(2, "ISR") == 0);
    CHECK(b.read(2, "SEAR") == 0);
    CHECK(b.read(2, "DEAR") == 0);
    CHECK_FALSE(b.f->pending(ramcfg_cases::irq));
  }
}

TEST_CASE(
    "measured: a single error read with SEIE sets SEDC, SEAR to the absolute word address with "
    "ALE, returns the corrected word, sets SEDC again after ICR, and memory keeps the raw word")
{
  using bench = ramcfg_cases::bench;
  for(bool const latch : {true, false})
  {
    CAPTURE(latch);
    bench const b;
    auto const  at = b.spec.sram2_start + 8;
    ramcfg_cases::inject(
        b, 2, at, 0x0765'4321, 1u << 31, ramcfg_cases::ecce | (latch ? ramcfg_cases::ale : 0u));
    b.write(2, "IER", ramcfg_cases::seie);
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.reg("r2") == 0x0765'4321);
    CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
    CHECK(b.read(2, "SEAR") == (latch ? at : 0u));
    CHECK(b.read(2, "DEAR") == 0);
    CHECK(b.f->pending(ramcfg_cases::irq));
    b.write(2, "ICR", ramcfg_cases::sedc);
    CHECK(b.read(2, "ISR") == 0);
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
    ramcfg_cases::clear_ecce(b, 2);
    CHECK(b.word(at) == (0x0765'4321u ^ (1u << 31)));
  }
}

TEST_CASE(
    "measured: a double error read with DEIE sets DED and DEAR, returns the raw word with no "
    "BusFault, and pends RAMCFG_IRQn")
{
  using bench = ramcfg_cases::bench;
  for(bool const latch : {true, false})
  {
    CAPTURE(latch);
    bench const b;
    auto const  at = b.page(6) + 0xc;
    ramcfg_cases::inject(
        b, 2, at, 0xa5a5'0000, 0x11u, ramcfg_cases::ecce | (latch ? ramcfg_cases::ale : 0u));
    b.write(2, "IER", ramcfg_cases::deie);
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.reg("r2") == 0xa5a5'0011);
    CHECK(b.word(bench::cfsr) == 0);
    CHECK(b.read(2, "ISR") == ramcfg_cases::ded);
    CHECK(b.read(2, "DEAR") == (latch ? at : 0u));
    CHECK(b.read(2, "SEAR") == 0);
    CHECK(b.f->pending(ramcfg_cases::irq));
  }
}

TEST_CASE(
    "a double error read with ECCNMI and DEIE pends the NMI and not RAMCFG_IRQn, and CDED "
    "lowers the NMI line")
{
  ramcfg_cases::bench const b;
  auto const                at = b.page(6) + 0x20;
  ramcfg_cases::inject(b, 2, at, 0x0f0f'0f0f, 0x300u);
  b.write(2, "IER", ramcfg_cases::deie | ramcfg_cases::eccnmi);
  constexpr auto dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  CHECK(b.ramcfg_services().read(at, 4, dma) == (0x0f0f'0f0fu ^ 0x300u));
  CHECK(b.read(2, "ISR") == ramcfg_cases::ded);
  CHECK_FALSE(b.f->pending(ramcfg_cases::irq));
  CHECK((b.word(ramcfg_cases::icsr) & ramcfg_cases::nmipendset) != 0);
  auto const raised = b.f->target->snapshot();
  auto const before = std::ranges::find(
      raised.data().peripherals, std::string_view{"RAMCFG"},
      &popcorn::core::peripheral_image::peripheral);
  REQUIRE(before != raised.data().peripherals.end());
  CHECK(before->nmi_level != 0);
  b.write(2, "ICR", ramcfg_cases::ded);
  CHECK(b.read(2, "ISR") == 0);
  auto const saved = b.f->target->snapshot();
  auto const found = std::ranges::find(
      saved.data().peripherals, std::string_view{"RAMCFG"},
      &popcorn::core::peripheral_image::peripheral);
  REQUIRE(found != saved.data().peripherals.end());
  CHECK(found->nmi_level == 0);
}

TEST_CASE(
    "measured: a halfword write into a single error word flags nothing and merges with the "
    "corrected bytes, into a double error word sets DED and merges with the raw bytes, and both "
    "leave no error")
{
  using bench = ramcfg_cases::bench;
  for(std::uint32_t const mask : {1u, 3u})
  {
    CAPTURE(mask);
    bench const b;
    auto const& probe = ramcfg_cases::shadow(b);
    auto const  at    = b.page(7);
    ramcfg_cases::inject(b, 2, at, 0x1112'5678, mask, ramcfg_cases::ecce | ramcfg_cases::ale);
    b.write(2, "IER", ramcfg_cases::seie | ramcfg_cases::deie);
    REQUIRE(b.cpu(bench::str_half, at + 2, 0x00ab).reason == popcorn::stop_reason::user);
    auto const dual = mask == 3u;
    CHECK(b.read(2, "ISR") == (dual ? ramcfg_cases::ded : 0u));
    CHECK(b.read(2, "DEAR") == (dual ? at : 0u));
    CHECK(probe.entries(2).empty());
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.reg("r2") == (0x00ab'5678u ^ (dual ? mask : 0u)));
    CHECK(b.read(2, "SEAR") == 0);
  }
  bench const b;
  auto const  at = b.page(7) + 4;
  ramcfg_cases::inject(b, 2, at, 0x1112'5678, 3u);
  b.write(2, "IER", ramcfg_cases::deie);
  REQUIRE(b.cpu(bench::str_word, at, 0x4321).reason == popcorn::stop_reason::user);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(ramcfg_cases::shadow(b).entries(2).empty());
}

TEST_CASE(
    "inferred: a DMA read of an error word flags as a CPU read does, and through the Secure alias "
    "SEAR holds the address as issued")
{
  ramcfg_cases::bench const b;
  auto const                at = b.page(3) + 0x40;
  ramcfg_cases::inject(b, 2, at, 0x2222'1111, 1u << 9, ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie);
  constexpr auto dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  auto&          bus = b.ramcfg_services();
  CHECK(bus.read(at + 2, 2, dma) == 0x2222u);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
  CHECK(b.read(2, "SEAR") == at);
  b.write(2, "ICR", ramcfg_cases::sedc);
  CHECK(bus.read(at + 0x1000'0000, 4, dma) == 0x2222'1111u);
  CHECK(b.read(2, "SEAR") == at + 0x1000'0000);
}

TEST_CASE(
    "the test hook and a read of an error word share one flag: no second SEDC or SEAR, and the IER "
    "gate holds for both")
{
  using bench = ramcfg_cases::bench;
  bench const b;
  auto const  at = b.page(2);
  ramcfg_cases::inject(b, 2, at, 0x3333'4444, 1u << 2, ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie);
  b.injector().raise_ecc_error("SRAM2", at + 0x100, false);
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
  CHECK(b.read(2, "SEAR") == at + 0x100);
  b.write(2, "ICR", ramcfg_cases::sedc);
  b.write(2, "IER", 0);
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  b.injector().raise_ecc_error("SRAM2", at, false);
  CHECK(b.read(2, "ISR") == 0);
}

TEST_CASE(
    "measured: an RCC RAMCFGRST pulse clears the flags, addresses and ECCE, and keeps the error, "
    "found again when ECCE is set")
{
  using bench = ramcfg_cases::bench;
  bench const b;
  auto const  at = b.page(9);
  ramcfg_cases::inject(b, 2, at, 0x6666'7777, 1u << 1, ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie);
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  REQUIRE(b.read(2, "ISR") == ramcfg_cases::sedc);
  b.pulse_reset();
  CHECK(b.read(2, "ISR") == 0);
  CHECK(b.read(2, "SEAR") == 0);
  CHECK(b.read(2, "CR") == 0);
  CHECK(b.word(at) == (0x6666'7777u ^ (1u << 1)));
  b.write(2, "CR", ramcfg_cases::ecce);
  b.write(2, "IER", ramcfg_cases::seie);
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  CHECK(b.reg("r2") == 0x6666'7777);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
}

TEST_CASE(
    "a filtered debugger read of an error word reports it as a CPU read does and a filtered write "
    "drops it, the unfiltered view reports nothing")
{
  ramcfg_cases::bench const b;
  auto const&               probe = ramcfg_cases::shadow(b);
  auto const                at    = b.page(13) + 0x30;
  ramcfg_cases::inject(b, 2, at, 0x2468'1357, 1u << 11, ramcfg_cases::ecce | ramcfg_cases::ale);
  b.write(2, "IER", ramcfg_cases::seie);
  auto&          bus = b.ramcfg_services();
  constexpr auto filtered =
      popcorn::bus_attrs{.by = popcorn::initiator::debugger, .filtered = true};
  constexpr auto plain = popcorn::bus_attrs{.by = popcorn::initiator::debugger};
  CHECK(bus.read(at, 4, plain) == 0x2468'1357u);
  CHECK(b.read(2, "ISR") == 0);
  CHECK(bus.read(at, 4, filtered) == 0x2468'1357u);
  CHECK(b.read(2, "ISR") == ramcfg_cases::sedc);
  CHECK(b.read(2, "SEAR") == at);
  REQUIRE(bus.write(at, 4, 0x1111'2222, filtered).has_value());
  CHECK(probe.entries(2).empty());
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
  b.reset();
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

namespace ramcfg_cases
{
constexpr std::uint16_t ldr_byte      = 0x7802;
constexpr std::uint32_t storage_bytes = 0x1'0000;
constexpr std::uint64_t settle_cycles = 100'000;

inline auto settle_ps(std::uint64_t hz) -> std::uint64_t
{
  return (settle_cycles * 1'000'000'000'000u + hz - 1) / hz;
}

inline void erased_sram3(bench const& b)
{
  b.erase(3);
  b.idle_to(b.first_due());
  REQUIRE(b.read(3, "ISR") == 0);
}

inline auto hangs(bench const& b, std::uint32_t at, std::uint32_t value) -> bool
{
  popcorn::stop stopped{};
  try
  {
    stopped = b.second(bench::str_word, at, value);
  }
  catch(popcorn::model_error const&)
  {
    b.f->set("pc", sym(b.spec.firmware, "idle"));
    return true;
  }
  b.f->set("pc", sym(b.spec.firmware, "idle"));
  REQUIRE(stopped.reason == stop_reason::user);
  return false;
}
}

TEST_CASE("measured: with ECCE of SRAM3 clear its check byte block reads and writes as RAM")
{
  ramcfg_cases::bench const b;
  using bench      = ramcfg_cases::bench;
  auto const first = b.spec.storage_start;
  auto const last  = first + ramcfg_cases::storage_bytes - 4;
  for(auto const at : {first, last})
  {
    CAPTURE(at);
    REQUIRE(b.cpu(bench::str_word, at, 0x1234'5678).reason == popcorn::stop_reason::user);
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.reg("r2") == 0x1234'5678);
  }
}

TEST_CASE(
    "measured: with ECCE of SRAM3 set a CPU read or write of a byte or word at the first, a "
    "middle and the last word of its check byte block is a precise BusFault at its address, the "
    "word unchanged")
{
  ramcfg_cases::bench const b;
  using bench      = ramcfg_cases::bench;
  auto const first = b.spec.storage_start;
  for(auto const at : {first, first + 0x8000u, first + ramcfg_cases::storage_bytes - 4})
  {
    b.put(at, 0xa5a5'a5a5);
  }
  b.write(3, "CR", ramcfg_cases::ecce);
  struct leg
  {
    std::uint16_t insn;
    std::uint32_t at;
  };
  for(auto const one : {
          leg{bench::ldr_word,        first                                  },
          leg{bench::str_word,        first                                  },
          leg{ramcfg_cases::ldr_byte, first + 0x8001u                        },
          leg{bench::str_byte,        first + 0x8001u                        },
          leg{bench::ldr_word,        first + ramcfg_cases::storage_bytes - 4},
          leg{bench::str_word,        first + ramcfg_cases::storage_bytes - 4},
  })
  {
    CAPTURE(one.at);
    CAPTURE(one.insn);
    REQUIRE(b.cpu(one.insn, one.at, 0x1111'1111).reason == popcorn::stop_reason::fault);
    CHECK(b.word(bench::cfsr) == bench::precise);
    CHECK(b.word(bench::bfar) == one.at);
    CHECK(b.word(one.at & ~3u) == 0xa5a5'a5a5);
  }
  CHECK(b.logged.empty());
}

TEST_CASE(
    "inferred: with ECCE of SRAM3 set an instruction fetch from its check byte block is a "
    "BusFault, with ECCE clear the code there runs")
{
  ramcfg_cases::bench const b;
  auto const                at = b.spec.storage_start + 0x100;
  REQUIRE(b.f->target->mem().write(at, 2, 0xbe00).has_value());
  b.f->set("pc", at | 1u);
  REQUIRE(
      b.f->run_to_stop({.max_instructions = popcorn::icount{2}}).reason
      == popcorn::stop_reason::user);
  auto const run = [&] {
    REQUIRE(b.f->target->mem().write(at, 2, 0xbe00).has_value());
    b.f->set("pc", at | 1u);
    return b.f->run_to_stop({.max_instructions = popcorn::icount{2}}).reason;
  };
  b.write(3, "CR", ramcfg_cases::ecce);
  REQUIRE(run() == popcorn::stop_reason::fault);
  b.unlock_ecc(3);
  b.write(3, "CR", 0);
  REQUIRE(run() == popcorn::stop_reason::user);
  b.write(3, "CR", ramcfg_cases::ecce);
  REQUIRE(run() == popcorn::stop_reason::fault);
  b.f->set("pc", popcorn::testing::sym(b.spec.firmware, "idle"));
  b.pulse_reset();
  REQUIRE(run() == popcorn::stop_reason::user);
}

TEST_CASE(
    "measured: the word below the check byte block is RAM, outside the ECC range on the STM32U5 "
    "and the last ECC word on the STM32H5, and a word written there with ECCE clear becomes an "
    "error at the next ECCE set only on the STM32H5")
{
  ramcfg_cases::bench const b;
  using bench         = ramcfg_cases::bench;
  auto const below    = b.spec.storage_start - 4;
  auto const last_ecc = b.spec.sram3_start + 0x3'FFFC;
  b.write(3, "CR", ramcfg_cases::ecce);
  for(auto const at : {below, last_ecc})
  {
    CAPTURE(at);
    REQUIRE(b.cpu(bench::str_word, at, 0x0F0F'0F0F).reason == popcorn::stop_reason::user);
    REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
    CHECK(b.reg("r2") == 0x0F0F'0F0F);
  }
  ramcfg_cases::clear_ecce(b, 3);
  b.put(below, 0x0F0F'0F0E);
  b.put(last_ecc, 0x0F0F'0F0E);
  b.write(3, "CR", ramcfg_cases::ecce);
  std::vector<std::uint32_t> words;
  for(auto const& one : ramcfg_cases::shadow(b).entries(3))
  {
    words.push_back(one.word);
  }
  CHECK(words == std::vector<std::uint32_t>{0xFFFF});
  CHECK(b.word(last_ecc) == 0x0F0F'0F0F);
  CHECK(b.word(below) == (b.spec.sram3_plain ? 0x0F0F'0F0Eu : 0x0F0F'0F0Fu));
}

TEST_CASE(
    "measured: with ECCE of SRAM3 set a DMA read or write of its check byte block fails and a "
    "GPDMA copy into it sets DTEF, with ECCE clear the copy completes")
{
  ramcfg_cases::bench const b;
  auto const                block = b.spec.storage_start;
  constexpr auto            dma   = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  auto&                     bus   = b.ramcfg_services();
  b.put(b.spec.sram1_start + 0x1000, 0x5a5a'5a5a);
  b.put(block, 0x1111'1111);
  CHECK(
      (b.gpdma_copy(b.spec.sram1_start + 0x1000, block + 0x40, 4) & ramcfg_cases::bench::gpdma_tcf)
      != 0);
  CHECK(b.word(block + 0x40) == 0x5a5a'5a5a);
  b.write(3, "CR", ramcfg_cases::ecce);
  CHECK_FALSE(bus.read(block, 4, dma).has_value());
  CHECK_FALSE(bus.write(block, 4, 0x2222, dma).has_value());
  CHECK(
      (b.gpdma_copy(b.spec.sram1_start + 0x1000, block + 0x80, 4) & ramcfg_cases::bench::gpdma_dtef)
      != 0);
  CHECK(b.word(block) == 0x1111'1111);
  CHECK(b.word(block + 0x80) == 0);
  std::vector<std::byte> bytes(16);
  CHECK_FALSE(bus.read_block(block - 8, bytes, dma).has_value());
  CHECK(bus.read_block(block - 0x40, bytes, dma).has_value());
  CHECK_FALSE(bus.read_block(block, bytes, dma).has_value());
  CHECK(b.logged.empty());
}

TEST_CASE(
    "the DMA grant of an access below the check byte block stops before it while ECCE is set and "
    "spans it while ECCE is clear")
{
  ramcfg_cases::bench const b;
  auto&                     firewall = b.ramcfg_firewall();
  auto const                block    = b.spec.storage_start;
  constexpr auto            dma      = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  using popcorn::arch::memory_op;
  CHECK(firewall.allowed_extent(block + 4, 4, dma, memory_op::read).last >= block + 0xFFFF);
  b.write(3, "CR", ramcfg_cases::ecce);
  for(auto const op : {memory_op::read, memory_op::write})
  {
    CAPTURE(op);
    auto const below = firewall.allowed_extent(block - 4, 4, dma, op);
    CHECK(below.last == block - 1);
    auto const inside = firewall.allowed_extent(block + 4, 4, dma, op);
    CHECK(inside.first > inside.last);
    auto const above = firewall.allowed_extent(block + ramcfg_cases::storage_bytes, 4, dma, op);
    CHECK(above.first == block + ramcfg_cases::storage_bytes);
  }
}

TEST_CASE(
    "an ECCE change of SRAM3 by a bus write, a poke, the option bit at an RCC reset or a reset "
    "refreshes the check byte block verdict the engine cached")
{
  using bench = ramcfg_cases::bench;
  {
    bench const b;
    auto const  at = b.spec.storage_start;
    REQUIRE(b.cpu(bench::str_word, at, 1).reason == popcorn::stop_reason::user);
    REQUIRE(b.store(3, "CR", ramcfg_cases::ecce).reason == popcorn::stop_reason::user);
    REQUIRE(b.cpu(bench::str_word, at, 2).reason == popcorn::stop_reason::fault);
    b.unlock_ecc(3);
    REQUIRE(b.store(3, "CR", 0).reason == popcorn::stop_reason::user);
    REQUIRE(b.cpu(bench::str_word, at, 3).reason == popcorn::stop_reason::user);
    REQUIRE(b.store(3, "CR", ramcfg_cases::ecce).reason == popcorn::stop_reason::user);
    REQUIRE(b.cpu(bench::str_word, at, 4).reason == popcorn::stop_reason::fault);
    b.pulse_reset();
    REQUIRE(b.cpu(bench::str_word, at, 5).reason == popcorn::stop_reason::user);
    CHECK(b.word(at) == 5);
  }
  {
    bench const b;
    auto const  at = b.spec.storage_start;
    REQUIRE(b.cpu(bench::str_word, at, 1).reason == popcorn::stop_reason::user);
    auto const offset = b.at(3, "CR") - b.base();
    b.f->target->peripheral("RAMCFG").poke(offset, ramcfg_cases::ecce);
    b.f->target->model("RAMCFG")->on_poked(offset);
    REQUIRE(b.cpu(bench::str_word, at, 2).reason == popcorn::stop_reason::fault);
  }
  {
    auto const& spec = ramcfg_cases::the_rig();
    bench const b{ramcfg_cases::with_option(spec.desc(), spec.option_reg, "SRAM3_ECC", false)};
    auto const  at = b.spec.storage_start;
    REQUIRE(b.cpu(bench::str_word, at, 1).reason == popcorn::stop_reason::fault);
    b.unlock_ecc(3);
    REQUIRE(b.store(3, "CR", 0).reason == popcorn::stop_reason::user);
    REQUIRE(b.cpu(bench::str_word, at, 2).reason == popcorn::stop_reason::user);
    b.pulse_reset();
    REQUIRE(b.read(3, "CR") == ramcfg_cases::ecce);
    REQUIRE(b.cpu(bench::str_word, at, 3).reason == popcorn::stop_reason::fault);
    CHECK(b.word(at) == 2);
  }
}

TEST_CASE("an SRAMER erase with ECCE of SRAM3 set zeroes its check byte block too")
{
  ramcfg_cases::bench const b;
  auto const                at = b.spec.storage_start + 0x200;
  b.put(at, 0xa5a5'a5a5);
  b.write(3, "CR", ramcfg_cases::ecce);
  b.unlock_erase(3);
  b.write(3, "CR", ramcfg_cases::ecce | ramcfg_cases::sramer);
  CHECK(b.read(3, "CR") == (ramcfg_cases::ecce | ramcfg_cases::sramer));
  CHECK(b.word(at) == 0);
}

TEST_CASE("a check byte block verdict restored from a snapshot into a fresh machine refuses access")
{
  using bench = ramcfg_cases::bench;
  std::vector<std::byte> saved;
  {
    bench const b;
    b.write(3, "CR", ramcfg_cases::ecce);
    saved = b.encoded();
  }
  bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  REQUIRE(
      fresh.cpu(bench::str_word, fresh.spec.storage_start, 1).reason
      == popcorn::stop_reason::fault);
}

TEST_CASE(
    "an SRAM3 row whose ECC range and check byte block exceed the region, or whose check byte "
    "block holds fewer bytes than ECC words, fails to build")
{
  auto const& spec    = ramcfg_cases::the_rig();
  auto        variant = spec.write_hangs_after_erase ? popcorn::periph::stm32::h5_ramcfg
                                                     : popcorn::periph::stm32::u5_ramcfg;
  std::vector<popcorn::periph::stm32::ramcfg_sram> srams{
      variant.srams.begin(), variant.srams.end()};
  auto const sram3 =
      std::ranges::find(srams, std::size_t{3}, &popcorn::periph::stm32::ramcfg_sram::index);
  REQUIRE(sram3 != srams.end());
  sram3->storage_bytes     = 0x7'0000;
  variant.srams            = srams;
  auto options             = popcorn::testing::stm32_options();
  options.models["RAMCFG"] = popcorn::periph::stm32::ramcfg_factory(variant);
  CHECK_THROWS_WITH_AS(
      popcorn::testing::stm32_fixture(spec.desc(), spec.firmware, std::move(options)),
      doctest::Contains("check byte block of SRAM3"), popcorn::config_error);
  sram3->storage_bytes         = 0x8000;
  sram3->check_in_storage      = true;
  variant.srams                = srams;
  auto short_block             = popcorn::testing::stm32_options();
  short_block.models["RAMCFG"] = popcorn::periph::stm32::ramcfg_factory(variant);
  CHECK_THROWS_WITH_AS(
      popcorn::testing::stm32_fixture(spec.desc(), spec.firmware, std::move(short_block)),
      doctest::Contains("one byte per ECC word of SRAM3"), popcorn::config_error);
}

TEST_CASE(
    "measured on the STM32H5, inferred absent on the STM32U5: after a SRAMER erase of SRAM3 and "
    "an ECCE set, an immediate CPU write at offset 0 or 0x80 raises model_error after one "
    "warning with and without strict_peripherals and is not done")
{
  for(bool const strict : {false, true})
  {
    for(std::uint32_t const offset : {0u, 0x80u})
    {
      CAPTURE(strict);
      CAPTURE(offset);
      ramcfg_cases::bench const b{strict};
      auto const                at = b.spec.sram3_start + offset;
      ramcfg_cases::erased_sram3(b);
      b.write(3, "CR", ramcfg_cases::ecce);
      CHECK(ramcfg_cases::hangs(b, at, 0x1234'5678) == b.spec.write_hangs_after_erase);
      if(b.spec.write_hangs_after_erase)
      {
        CHECK(b.word(at) == 0);
        REQUIRE(b.logged.size() == 1);
        CHECK(b.logged.front().reg == "M3CR");
        CHECK(b.logged.front().message.find("SRAM3") != std::string::npos);
        CHECK(b.logged.front().message.find("erase") != std::string::npos);
      }
      else
      {
        CHECK(b.word(at) == 0x1234'5678);
        CHECK(b.logged.empty());
      }
    }
  }
}

TEST_CASE(
    "measured: with no erase first, or a CPU read of an SRAM3 register between, the write after "
    "the ECCE set lands, and inferred: a CPU read of another SRAM's register does too, a "
    "debugger read does not")
{
  using bench = ramcfg_cases::bench;
  {
    bench const b;
    b.write(3, "CR", ramcfg_cases::ecce);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  }
  for(auto const& [group, reg] : std::array<std::pair<unsigned, std::string_view>, 2>{
          {{3u, "ISR"}, {1u, "CR"}}
  })
  {
    CAPTURE(group);
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.write(3, "CR", ramcfg_cases::ecce);
    REQUIRE(b.cpu(bench::ldr_word, b.at(group, reg), 0).reason == popcorn::stop_reason::user);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
    CHECK(b.word(b.spec.sram3_start) == 1);
  }
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.write(3, "CR", ramcfg_cases::ecce);
    std::ignore = b.read(3, "ISR");
    CHECK(ramcfg_cases::hangs(b, b.spec.sram3_start, 1) == b.spec.write_hangs_after_erase);
  }
}

TEST_CASE(
    "inferred: the write after an SRAM3 erase and ECCE set lands once 100000 HCLK cycles passed "
    "from the erase end to the set or from the set to the write, and the window ends at its due")
{
  using bench    = ramcfg_cases::bench;
  auto const& sp = ramcfg_cases::the_rig();
  auto const  ps = ramcfg_cases::settle_ps(sp.hclk_hz);
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.idle(ps);
    b.write(3, "CR", ramcfg_cases::ecce);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  }
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.idle(ps - 1'000'000);
    b.write(3, "CR", ramcfg_cases::ecce);
    CHECK(ramcfg_cases::hangs(b, b.spec.sram3_start, 1) == b.spec.write_hangs_after_erase);
  }
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.write(3, "CR", ramcfg_cases::ecce);
    auto const set = b.now_ps();
    if(b.spec.write_hangs_after_erase)
    {
      CHECK(std::ranges::contains(b.events(), set + ps));
    }
    else
    {
      CHECK(b.events().empty());
    }
    b.idle_to(set + ps - 1'000'000);
    CHECK(ramcfg_cases::hangs(b, b.spec.sram3_start, 1) == b.spec.write_hangs_after_erase);
  }
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.write(3, "CR", ramcfg_cases::ecce);
    b.idle_to(b.now_ps() + ps);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  }
}

TEST_CASE(
    "inferred: the SRAM3 erase window of 100000 HCLK cycles follows the HCLK prescaler in force "
    "at the ECCE set")
{
  for(std::uint64_t const divide : {2u, 4u})
  {
    CAPTURE(divide);
    ramcfg_cases::bench const b;
    if(not b.spec.write_hangs_after_erase)
    {
      return;
    }
    ramcfg_cases::erased_sram3(b);
    b.put(b.unit_reg("RCC", "CFGR2"), divide == 2 ? 0x8u : 0x9u);
    b.write(3, "CR", ramcfg_cases::ecce);
    auto const set = b.now_ps();
    CHECK(
        std::ranges::contains(b.events(), set + ramcfg_cases::settle_ps(b.spec.hclk_hz / divide)));
    b.idle_to(set + ramcfg_cases::settle_ps(b.spec.hclk_hz / divide) - 1'000'000);
    CHECK(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  }
}

TEST_CASE(
    "inferred: during the SRAM3 erase window a DMA write and a debugger write land, an ECCE "
    "clear ends it so a set after the erase window opens none, and a CPU write past the ECC range "
    "or into SRAM2 lands")
{
  using bench        = ramcfg_cases::bench;
  constexpr auto dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.write(3, "CR", ramcfg_cases::ecce);
    REQUIRE(b.ramcfg_services().write(b.spec.sram3_start, 4, 7, dma).has_value());
    b.put(b.spec.sram3_start + 4, 8);
    CHECK(b.word(b.spec.sram3_start) == 7);
    CHECK(b.word(b.spec.sram3_start + 4) == 8);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram2_start, 1));
    CHECK(ramcfg_cases::hangs(b, b.spec.sram3_start + 8, 1) == b.spec.write_hangs_after_erase);
  }
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.write(3, "CR", ramcfg_cases::ecce);
    b.unlock_ecc(3);
    b.write(3, "CR", 0);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.storage_start - 4, 1));
  }
  {
    bench const b;
    auto const  ps = ramcfg_cases::settle_ps(b.spec.hclk_hz);
    ramcfg_cases::erased_sram3(b);
    auto const end = b.now_ps();
    b.idle_to(end + ps / 2);
    b.write(3, "CR", ramcfg_cases::ecce);
    b.unlock_ecc(3);
    b.write(3, "CR", 0);
    b.idle_to(end + ps + 1'000'000);
    b.write(3, "CR", ramcfg_cases::ecce);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
    CHECK(b.logged.empty());
  }
}

TEST_CASE(
    "a CPU block write into SRAM3 during the erase window raises on the STM32H5, also after a "
    "CPU block below it left a write grant")
{
  ramcfg_cases::bench const b;
  if(not b.spec.write_hangs_after_erase)
  {
    return;
  }
  constexpr auto               cpu = popcorn::bus_attrs{.by = popcorn::initiator::cpu};
  std::vector<std::byte> const block(32, std::byte{0x5a});
  auto&                        bus = b.ramcfg_services();
  ramcfg_cases::erased_sram3(b);
  b.write(3, "CR", ramcfg_cases::ecce);
  REQUIRE(bus.write_block(b.spec.sram3_start - 0x40, block, cpu).has_value());
  CHECK_THROWS_AS(
      std::ignore = bus.write_block(b.spec.sram3_start - 0x10, block, cpu), popcorn::model_error);
  CHECK(b.word(b.spec.sram3_start) == 0);
}

TEST_CASE(
    "inferred: after RAMCFGRST or a system reset an ECCE set inside the window from the erase "
    "end arms the rule again, one after it does not, and the option bit setting ECCE at a "
    "reset arms nothing")
{
  using bench    = ramcfg_cases::bench;
  auto const& sp = ramcfg_cases::the_rig();
  for(bool const pulse : {true, false})
  {
    CAPTURE(pulse);
    bench const b;
    ramcfg_cases::erased_sram3(b);
    if(pulse)
    {
      b.pulse_reset();
    }
    else
    {
      b.reset(popcorn::reset_kind::software);
    }
    b.write(3, "CR", ramcfg_cases::ecce);
    CHECK(ramcfg_cases::hangs(b, b.spec.sram3_start, 1) == b.spec.write_hangs_after_erase);
  }
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.pulse_reset();
    b.idle(ramcfg_cases::settle_ps(sp.hclk_hz));
    b.write(3, "CR", ramcfg_cases::ecce);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  }
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    auto const end = b.now_ps();
    b.reset(popcorn::reset_kind::power_on);
    REQUIRE(b.now_ps() < end);
    b.idle_to(end + 1'000'000);
    b.write(3, "CR", ramcfg_cases::ecce);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  }
  {
    bench const b{ramcfg_cases::with_option(sp.desc(), sp.option_reg, "SRAM3_ECC", false)};
    ramcfg_cases::erased_sram3(b);
    b.reset(popcorn::reset_kind::software);
    REQUIRE(b.read(3, "CR") == ramcfg_cases::ecce);
    CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  }
}

TEST_CASE("a snapshot taken inside the SRAM3 erase window restored into a fresh machine keeps it")
{
  using bench = ramcfg_cases::bench;
  std::vector<std::byte> saved;
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    b.write(3, "CR", ramcfg_cases::ecce);
    saved = b.encoded();
  }
  bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  CHECK(
      ramcfg_cases::hangs(fresh, fresh.spec.sram3_start, 1) == fresh.spec.write_hangs_after_erase);
  std::vector<std::byte> later;
  {
    bench const b;
    ramcfg_cases::erased_sram3(b);
    later = b.encoded();
  }
  bench const again{popcorn::testing::no_reset};
  again.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(later)});
  again.write(3, "CR", ramcfg_cases::ecce);
  CHECK(
      ramcfg_cases::hangs(again, again.spec.sram3_start, 1) == again.spec.write_hangs_after_erase);
}

TEST_CASE(
    "inferred: an erase of SRAM3 by its erase option bit at a system reset opens no window, the "
    "ECCE set and the write right after its end land")
{
  auto const&               sp = ramcfg_cases::the_rig();
  ramcfg_cases::bench const b{
      ramcfg_cases::with_option(sp.desc(), sp.option_reg, sp.sram13_reset, false)};
  b.f->target->reset(popcorn::reset_kind::software);
  b.f->set("pc", popcorn::testing::sym(sp.firmware, "idle"));
  auto const sram3_bytes = b.spec.storage_start + ramcfg_cases::storage_bytes - b.spec.sram3_start;
  auto const due         = b.now_ps() + ramcfg_cases::bench::erase_ps(sram3_bytes, b.spec.hclk_hz);
  b.idle_to(due - 1'000'000);
  REQUIRE(b.read(3, "ISR") != 0);
  REQUIRE(std::ranges::contains(b.events(), due));
  b.idle_to(due);
  REQUIRE(b.read(3, "ISR") == 0);
  b.write(3, "CR", ramcfg_cases::ecce);
  CHECK_FALSE(ramcfg_cases::hangs(b, b.spec.sram3_start, 1));
  CHECK(b.logged.empty());
}

namespace ramcfg_cases
{
constexpr std::array<std::uint8_t, 32> columns{
    0x43, 0x3d, 0x45, 0x3b, 0x49, 0x37, 0x4c, 0x32, 0x51, 0x2f, 0x54, 0x2a, 0x58, 0x26, 0x5d, 0x23,
    0x61, 0x1f, 0x64, 0x1a, 0x68, 0x16, 0x6d, 0x13, 0x70, 0x0e, 0x75, 0x0b, 0x79, 0x07, 0x7f, 0x0d};

inline auto block_byte(bench const& b, std::uint32_t index) -> std::uint8_t
{
  auto const value = b.f->target->mem().read(b.spec.storage_start + index, 1);
  REQUIRE(value.has_value());
  return static_cast<std::uint8_t>(*value);
}

inline auto check_byte(bench const& b, std::size_t index) -> std::uint8_t
{
  auto const check = shadow(b).check_bytes(3);
  REQUIRE(index < check.size());
  return check[index];
}

inline void set_block_byte(bench const& b, std::uint32_t index, std::uint8_t value)
{
  REQUIRE(b.f->target->mem().write(b.spec.storage_start + index, 1, value).has_value());
}
}

TEST_CASE(
    "measured on the STM32U5: clearing ECCE of SRAM3 writes the check byte of data word i at "
    "byte i of its block, the 32 single-bit columns and 0x0C for 0xFFFFFFFF, and inferred on the "
    "STM32H5: the block keeps its content")
{
  ramcfg_cases::bench const b;
  auto const                sram3 = b.spec.sram3_start;
  b.write(3, "CR", ramcfg_cases::ecce);
  for(std::uint32_t bit = 0; bit < 32; ++bit)
  {
    b.put(sram3 + 4 * bit, 1u << bit);
  }
  b.put(sram3 + 4 * 32, 0xFFFF'FFFF);
  b.put(b.spec.storage_start + 0x100, 0xA5A5'A5A5);
  ramcfg_cases::clear_ecce(b, 3);
  auto const check = ramcfg_cases::shadow(b).check_bytes(3);
  REQUIRE(check.size() == 0x4'0000 / 4);
  for(std::uint32_t bit = 0; bit < 32; ++bit)
  {
    CAPTURE(bit);
    CHECK(check[bit] == ramcfg_cases::columns[bit]);
    CHECK(
        ramcfg_cases::block_byte(b, bit)
        == (b.spec.sram3_plain ? ramcfg_cases::columns[bit] : std::uint8_t{0}));
  }
  CHECK(check[32] == 0x0C);
  CHECK(ramcfg_cases::block_byte(b, 32) == (b.spec.sram3_plain ? 0x0C : 0));
  CHECK(b.word(b.spec.storage_start + 0x100) == (b.spec.sram3_plain ? 0u : 0xA5A5'A5A5u));
}

TEST_CASE("measured on the STM32U5: SRAMER zeroes the SRAM3 check byte block")
{
  ramcfg_cases::bench const b;
  b.write(3, "CR", ramcfg_cases::ecce);
  b.put(b.spec.sram3_start, 0xFFFF'FFFF);
  ramcfg_cases::clear_ecce(b, 3);
  REQUIRE(ramcfg_cases::check_byte(b, 0) == 0x0C);
  b.erase(3);
  CHECK(ramcfg_cases::block_byte(b, 0) == 0);
  CHECK(std::ranges::all_of(ramcfg_cases::shadow(b).check_bytes(3), [](std::uint8_t byte) {
    return byte == 0;
  }));
}

TEST_CASE(
    "measured on the STM32U5: a check bit of data word 0 flipped in the block with ECCE clear "
    "reads back the correct word with SEDC after ECCE is set, and inferred on the STM32H5: the "
    "block holds none")
{
  ramcfg_cases::bench const b;
  using bench      = ramcfg_cases::bench;
  auto const sram3 = b.spec.sram3_start;
  b.write(3, "CR", ramcfg_cases::ecce);
  b.put(sram3, 0x1234'5678);
  ramcfg_cases::clear_ecce(b, 3);
  ramcfg_cases::set_block_byte(b, 0, ramcfg_cases::block_byte(b, 0) ^ 1u);
  b.write(3, "IER", ramcfg_cases::seie);
  b.write(3, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  REQUIRE(b.cpu(bench::ldr_word, sram3, 0).reason == popcorn::stop_reason::user);
  CHECK(b.reg("r2") == 0x1234'5678);
  if(b.spec.sram3_plain)
  {
    CHECK(b.read(3, "ISR") == ramcfg_cases::sedc);
    CHECK(b.read(3, "SEAR") == sram3);
  }
  else
  {
    CHECK(b.read(3, "ISR") == 0);
    CHECK(ramcfg_cases::shadow(b).entries(3).empty());
  }
}

TEST_CASE(
    "measured: data bit 31 of SRAM3 word 2 flipped with ECCE clear reads back corrected with "
    "SEAR the word's address after ECCE is set")
{
  ramcfg_cases::bench const b;
  using bench      = ramcfg_cases::bench;
  auto const sram3 = b.spec.sram3_start;
  b.write(3, "CR", ramcfg_cases::ecce);
  b.put(sram3 + 8, 0x0BAD'F00D);
  ramcfg_cases::clear_ecce(b, 3);
  b.put(sram3 + 8, 0x0BAD'F00D ^ (1u << 31));
  b.write(3, "IER", ramcfg_cases::seie);
  b.write(3, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  REQUIRE(b.cpu(bench::ldr_word, sram3 + 8, 0).reason == popcorn::stop_reason::user);
  CHECK(b.reg("r2") == 0x0BAD'F00D);
  CHECK(b.read(3, "ISR") == ramcfg_cases::sedc);
  CHECK(b.read(3, "SEAR") == sram3 + 8);
}

TEST_CASE(
    "inferred: on the STM32U5 setting ECCE of SRAM3 reads its block only after a clear wrote the "
    "check bytes there, a block written before that makes no error")
{
  ramcfg_cases::bench const b;
  ramcfg_cases::set_block_byte(b, 0, 0x55);
  b.put(b.spec.sram3_start, 1);
  b.write(3, "CR", ramcfg_cases::ecce);
  CHECK(ramcfg_cases::shadow(b).entries(3).empty());
  CHECK(b.word(b.spec.sram3_start) == 1);
}

TEST_CASE(
    "a system reset and RAMCFGRST that clear ECCE of SRAM3 write its check bytes into the "
    "STM32U5 block")
{
  for(bool const pulse : {false, true})
  {
    CAPTURE(pulse);
    ramcfg_cases::bench const b;
    b.write(3, "CR", ramcfg_cases::ecce);
    b.put(b.spec.sram3_start + 4, 0x1234'5678);
    if(pulse)
    {
      b.pulse_reset();
    }
    else
    {
      b.reset(popcorn::reset_kind::software);
    }
    REQUIRE(b.read(3, "CR") == 0);
    CHECK(ramcfg_cases::block_byte(b, 1) == (b.spec.sram3_plain ? 0x1A : 0));
    CHECK(ramcfg_cases::check_byte(b, 1) == 0x1A);
  }
}

TEST_CASE(
    "a snapshot taken with the SRAM3 check bytes in the STM32U5 block restores them into a fresh "
    "machine, where a block edit is an error at the next ECCE set")
{
  using bench = ramcfg_cases::bench;
  std::vector<std::byte> saved;
  {
    bench const b;
    b.write(3, "CR", ramcfg_cases::ecce);
    b.put(b.spec.sram3_start, 0x1234'5678);
    ramcfg_cases::clear_ecce(b, 3);
    saved = b.encoded();
  }
  bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  REQUIRE(ramcfg_cases::check_byte(fresh, 0) == 0x1A);
  if(fresh.spec.sram3_plain)
  {
    ramcfg_cases::set_block_byte(fresh, 0, 0x1A ^ 1u);
  }
  else
  {
    fresh.put(fresh.spec.sram3_start, 0x1234'5679);
  }
  fresh.write(3, "CR", ramcfg_cases::ecce);
  auto const errors = ramcfg_cases::shadow(fresh).entries(3);
  REQUIRE(errors.size() == 1);
  CHECK(errors.front().word == 0);
}

TEST_CASE(
    "a RAMCFGRST or system reset with ECCE of SRAM3 already clear keeps its check bytes in the "
    "STM32U5 block, where an edit is an error at the next ECCE set")
{
  for(bool const pulse : {false, true})
  {
    CAPTURE(pulse);
    ramcfg_cases::bench const b;
    b.write(3, "CR", ramcfg_cases::ecce);
    b.put(b.spec.sram3_start, 0x1234'5678);
    ramcfg_cases::clear_ecce(b, 3);
    if(pulse)
    {
      b.pulse_reset();
    }
    else
    {
      b.reset(popcorn::reset_kind::software);
    }
    if(b.spec.sram3_plain)
    {
      ramcfg_cases::set_block_byte(b, 0, 0x1A ^ 1u);
    }
    else
    {
      b.put(b.spec.sram3_start, 0x1234'5679);
    }
    b.write(3, "CR", ramcfg_cases::ecce);
    auto const errors = ramcfg_cases::shadow(b).entries(3);
    REQUIRE(errors.size() == 1);
    CHECK(errors.front().word == 0);
  }
}

namespace ramcfg_cases
{
struct read_outcome
{
  std::uint32_t value{};
  std::uint32_t status{};
  std::uint32_t single{};
  std::uint32_t dual{};

  friend auto operator==(read_outcome const&, read_outcome const&) -> bool = default;
};

inline auto cpu_read(bench const& b, unsigned group, std::uint32_t at) -> read_outcome
{
  b.write(group, "IER", seie | deie);
  REQUIRE(b.cpu(bench::ldr_word, at, 0).reason == popcorn::stop_reason::user);
  return {
      .value  = static_cast<std::uint32_t>(b.reg("r2")),
      .status = b.read(group, "ISR") & (sedc | ded),
      .single = b.read(group, "SEAR"),
      .dual   = b.read(group, "DEAR")};
}

inline void injected(
    bench const&  b,
    unsigned      group,
    std::uint32_t at,
    std::uint32_t written,
    std::uint32_t data_mask,
    std::uint8_t  check_mask = 0)
{
  b.write(group, "CR", ecce | ale);
  b.put(at, written);
  b.injector().inject_ecc_error(at, data_mask, check_mask);
}

inline auto state_bytes(bench const& b) -> std::size_t
{
  auto const data = b.f->target->snapshot().data();
  auto const found =
      std::ranges::find(data.models, std::string_view{"RAMCFG"}, &core::snapshot_part::owner);
  REQUIRE(found != data.models.end());
  return found->data.size();
}

inline auto bkpsram_start(bench const& b) -> std::uint32_t
{
  auto const& regions = b.f->target->description().regions;
  auto const  found =
      std::ranges::find(regions, std::string_view{"BKPSRAM_NS"}, &popcorn::region_desc::name);
  REQUIRE(found != regions.end());
  return static_cast<std::uint32_t>(found->start);
}
}

TEST_CASE(
    "the injection hook leaves the entry, the memory and the read outcome the reference manual "
    "procedure leaves, for single, miscorrected, raw, double and undetected data errors in "
    "SRAM2 and SRAM3")
{
  using ramcfg_cases::bench;
  constexpr std::uint32_t word = 0x1234'5678;
  for(unsigned const group : {2u, 3u})
  {
    for(std::uint32_t const mask : {1u, 1u << 17, 3u, 7u, 0xFu, 0x4000'0003u, 0x8000'0001u})
    {
      CAPTURE(group);
      CAPTURE(mask);
      bench const procedure;
      bench const hook;
      auto const  at =
          (group == 2 ? procedure.spec.sram2_start : procedure.spec.sram3_start) + 0x7FC;
      ramcfg_cases::inject(
          procedure, group, at, word, mask, ramcfg_cases::ecce | ramcfg_cases::ale);
      ramcfg_cases::injected(hook, group, at, word, mask);
      auto const made = ramcfg_cases::shadow(hook).entries(group);
      CHECK(made == ramcfg_cases::shadow(procedure).entries(group));
      CHECK(made.size() == (mask == 0xFu ? 0u : 1u));
      CHECK(hook.word(at) == procedure.word(at));
      CHECK(ramcfg_cases::shadow(hook).check_bytes(group).empty());
      CHECK(
          ramcfg_cases::cpu_read(hook, group, at) == ramcfg_cases::cpu_read(procedure, group, at));
      CHECK(hook.read(group, "SEAR") + hook.read(group, "DEAR") == (mask == 0xFu ? 0u : at));
    }
  }
}

TEST_CASE(
    "the injection hook flips check bits: one is a single error with the word raw, two or one "
    "with a data bit a double error, and a check mask equal to the data column makes no error "
    "with the flipped word in memory")
{
  using popcorn::periph::stm32::ecc::code;
  using popcorn::periph::stm32::ecc::syndrome_kind;
  constexpr std::uint32_t word = 0x0F0F'1234;
  struct leg
  {
    std::uint32_t data;
    std::uint8_t  check;
    syndrome_kind kind;
    std::uint32_t memory;
    std::uint32_t status;
  };
  for(auto const& [data, check, kind, memory, status] : {
          leg{0,        1,    syndrome_kind::single_raw,   word,              ramcfg_cases::sedc},
          leg{0,        0x40, syndrome_kind::single_raw,   word,              ramcfg_cases::sedc},
          leg{0,        3,    syndrome_kind::double_error, word,              ramcfg_cases::ded },
          leg{1,        1,    syndrome_kind::double_error, word ^ 1u,         ramcfg_cases::ded },
          leg{1,        0x43, syndrome_kind::none,         word ^ 1u,         0                 },
          leg{1u << 31, 0x0d, syndrome_kind::none,         word ^ (1u << 31), 0                 },
  })
  {
    CAPTURE(data);
    CAPTURE(check);
    ramcfg_cases::bench const b;
    auto const                at = b.spec.sram2_start + 0x1000;
    ramcfg_cases::injected(b, 2, at, word, data, check);
    auto const made = ramcfg_cases::shadow(b).entries(2);
    if(kind == syndrome_kind::none)
    {
      CHECK(made.empty());
    }
    else
    {
      REQUIRE(made.size() == 1);
      CHECK(made[0].word == 0x400);
      CHECK(made[0].raw == (word ^ data));
      CHECK(made[0].stored == static_cast<std::uint8_t>(code(word) ^ check));
      CHECK(ramcfg_cases::kind_of(made[0]) == kind);
    }
    CHECK(b.word(at) == memory);
    auto const read = ramcfg_cases::cpu_read(b, 2, at);
    CHECK(read.value == memory);
    CHECK(read.status == status);
  }
}

TEST_CASE(
    "a check bit injected into SRAM3 reaches its check byte at the next ECCE clear, in the "
    "STM32U5 block, and a block edit by the procedure leaves the same entry")
{
  using popcorn::periph::stm32::ecc::code;
  constexpr std::uint32_t   word = 0x1234'5678;
  ramcfg_cases::bench const b;
  auto const                at = b.spec.sram3_start + 4;
  ramcfg_cases::injected(b, 3, at, word, 0, 1);
  auto const made = ramcfg_cases::shadow(b).entries(3);
  REQUIRE(made.size() == 1);
  ramcfg_cases::clear_ecce(b, 3);
  CHECK(ramcfg_cases::check_byte(b, 1) == (code(word) ^ 1u));
  CHECK(ramcfg_cases::block_byte(b, 1) == (b.spec.sram3_plain ? (code(word) ^ 1u) : 0u));
  CHECK(b.word(at) == word);
  if(b.spec.sram3_plain)
  {
    ramcfg_cases::bench const procedure;
    procedure.write(3, "CR", ramcfg_cases::ecce);
    procedure.put(at, word);
    ramcfg_cases::clear_ecce(procedure, 3);
    ramcfg_cases::set_block_byte(procedure, 1, static_cast<std::uint8_t>(code(word) ^ 1u));
    procedure.write(3, "CR", ramcfg_cases::ecce);
    CHECK(ramcfg_cases::shadow(procedure).entries(3) == made);
  }
  b.write(3, "CR", ramcfg_cases::ecce);
  CHECK(ramcfg_cases::shadow(b).entries(3) == made);
}

TEST_CASE(
    "the injection hook takes a word through the Secure alias and a BKPSRAM word, and the read "
    "through the Non-secure address reports it")
{
  ramcfg_cases::bench const b;
  auto const                at = b.spec.sram2_start + 0x40;
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.put(at, 0x5555'aaaa);
  b.injector().inject_ecc_error(at + 0x1000'0000, 1u << 5, 0);
  auto const made = ramcfg_cases::shadow(b).entries(2);
  REQUIRE(made.size() == 1);
  CHECK(made[0].word == 0x10);
  auto const read = ramcfg_cases::cpu_read(b, 2, at);
  CHECK(read.value == 0x5555'aaaa);
  CHECK(read.status == ramcfg_cases::sedc);
  CHECK(read.single == at);

  auto const backup = ramcfg_cases::bkpsram_start(b);
  b.write(5, "CR", ramcfg_cases::ecce);
  b.put(backup + 8, 0x0101'0101);
  b.injector().inject_ecc_error(backup + 8, 3, 0);
  REQUIRE(ramcfg_cases::shadow(b).entries(5).size() == 1);
  CHECK(ramcfg_cases::shadow(b).entries(5)[0].word == 2);
  CHECK(b.word(backup + 8) == (0x0101'0101u ^ 3u));
}

TEST_CASE(
    "the injection hook refuses a word with ECCE clear or already in error with a model error, "
    "and an unaligned word, SRAM1, the SRAM3 part without ECC, its check byte block and a check "
    "mask above 7 bits with invalid_argument, each changing nothing")
{
  ramcfg_cases::bench const b;
  auto&                     hook  = b.injector();
  auto const&               probe = ramcfg_cases::shadow(b);
  auto const                at    = b.spec.sram2_start + 0x200;
  b.put(at, 0x1111'1111);
  try
  {
    hook.inject_ecc_error(at, 1, 0);
    FAIL("ECCE clear took the injection");
  }
  catch(popcorn::model_error const& error)
  {
    CHECK(error.reg() == "M2CR");
  }
  CHECK(b.word(at) == 0x1111'1111);
  b.write(2, "CR", ramcfg_cases::ecce);
  CHECK(probe.entries(2).empty());
  for(std::uint32_t const bad :
      {at + 1, at + 2, b.spec.sram1_start + 0x200, b.spec.sram3_start + 0x4'0000,
       b.spec.storage_start, b.spec.storage_start + 0xFFFC, std::uint32_t{0x0800'0000}})
  {
    CAPTURE(bad);
    CHECK_THROWS_AS(hook.inject_ecc_error(bad, 1, 0), std::invalid_argument);
  }
  b.write(3, "CR", ramcfg_cases::ecce);
  CHECK_THROWS_AS(hook.inject_ecc_error(b.spec.storage_start, 1, 0), std::invalid_argument);
  CHECK_THROWS_AS(hook.inject_ecc_error(at, 0, 0x80), std::invalid_argument);
  CHECK(probe.entries(2).empty());
  CHECK(probe.entries(3).empty());
  CHECK(b.word(at) == 0x1111'1111);
  hook.inject_ecc_error(at, 1, 0);
  try
  {
    hook.inject_ecc_error(at, 3, 0);
    FAIL("a word in error took a second injection");
  }
  catch(popcorn::model_error const& error)
  {
    CHECK(error.reg() == "M2ISR");
  }
  REQUIRE(probe.entries(2).size() == 1);
  CHECK(probe.entries(2)[0].raw == 0x1111'1110);
  CHECK(b.word(at) == 0x1111'1111);
  hook.inject_ecc_error(at + 4, 3, 0);
  CHECK(probe.entries(2).size() == 2);
}

TEST_CASE(
    "an injection into a word whose error a CPU write dropped makes a new error, which the next "
    "read reports and the next write drops")
{
  using ramcfg_cases::bench;
  bench const b;
  auto const& probe = ramcfg_cases::shadow(b);
  auto const  first = b.spec.sram2_start + 0x100;
  auto const  next  = first + 4;
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.put(first, 0x2222'2222);
  b.put(next, 0x3333'3333);
  b.injector().inject_ecc_error(first, 1, 0);
  b.injector().inject_ecc_error(next, 1, 0);
  REQUIRE(b.cpu(bench::str_word, next, 0x3333'3333).reason == popcorn::stop_reason::user);
  REQUIRE(probe.entries(2).size() == 1);
  b.injector().inject_ecc_error(next, 3, 0);
  REQUIRE(probe.entries(2).size() == 2);
  auto const read = ramcfg_cases::cpu_read(b, 2, next);
  CHECK(read.value == 0x3333'3330);
  CHECK(read.status == ramcfg_cases::ded);
  CHECK(read.dual == next);
  REQUIRE(b.cpu(bench::str_word, next, 0x4444'4444).reason == popcorn::stop_reason::user);
  REQUIRE(probe.entries(2).size() == 1);
  CHECK(probe.entries(2)[0].word == 0x40);
  REQUIRE(b.cpu(bench::str_word, first, 0x2222'2222).reason == popcorn::stop_reason::user);
  CHECK(probe.entries(2).empty());
}

TEST_CASE(
    "an injection into a page the CPU read before is reported by the next CPU read of the word")
{
  ramcfg_cases::bench const b;
  auto const                at = b.spec.sram2_start + 0x2400;
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.put(at, 0x7777'0000);
  auto const clean = ramcfg_cases::cpu_read(b, 2, at);
  REQUIRE(clean.status == 0);
  b.injector().inject_ecc_error(at, 3, 0);
  auto const read = ramcfg_cases::cpu_read(b, 2, at);
  CHECK(read.value == 0x7777'0003);
  CHECK(read.status == ramcfg_cases::ded);
  CHECK(read.dual == at);
}

TEST_CASE(
    "raise_ecc_error and an injected error on one word share one flag: a set DED blocks both, "
    "CDED lets the next read set it again")
{
  ramcfg_cases::bench const b;
  auto const                at = b.spec.sram2_start + 0x880;
  ramcfg_cases::injected(b, 2, at, 0x0ff0'0ff0, 3);
  b.write(2, "IER", ramcfg_cases::deie);
  b.injector().raise_ecc_error("SRAM2", at, true);
  CHECK(b.read(2, "ISR") == ramcfg_cases::ded);
  CHECK(b.read(2, "DEAR") == at);
  b.injector().raise_ecc_error("SRAM2", at + 4, true);
  CHECK(b.read(2, "DEAR") == at);
  auto read = ramcfg_cases::cpu_read(b, 2, at);
  CHECK(read.status == ramcfg_cases::ded);
  b.write(2, "ICR", ramcfg_cases::ded);
  CHECK(b.read(2, "ISR") == 0);
  read = ramcfg_cases::cpu_read(b, 2, at);
  CHECK(read.status == ramcfg_cases::ded);
  CHECK(read.dual == at);
  CHECK(ramcfg_cases::shadow(b).entries(2).size() == 1);
}

TEST_CASE("a snapshot with an injected error restores it into a fresh machine, read as injected")
{
  std::vector<std::byte>                          saved;
  ramcfg_cases::read_outcome                      expected;
  std::vector<popcorn::periph::stm32::ecc::entry> made;
  {
    ramcfg_cases::bench const b;
    auto const                at = b.spec.sram3_start + 0x100;
    ramcfg_cases::injected(b, 3, at, 0xabcd'0123, 1u << 12, 2);
    made = ramcfg_cases::shadow(b).entries(3);
    REQUIRE(made.size() == 1);
    b.write(3, "IER", ramcfg_cases::seie | ramcfg_cases::deie);
    saved    = b.encoded();
    expected = ramcfg_cases::cpu_read(b, 3, at);
  }
  ramcfg_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(popcorn::core::snapshot{popcorn::core::decode_snapshot(saved)});
  CHECK(ramcfg_cases::shadow(fresh).entries(3) == made);
  CHECK(expected.status == ramcfg_cases::ded);
  CHECK(ramcfg_cases::cpu_read(fresh, 3, fresh.spec.sram3_start + 0x100) == expected);
}

TEST_CASE(
    "1000 injections into a word a CPU write then clears leave the RAMCFG state no larger than "
    "after the first")
{
  using ramcfg_cases::bench;
  bench const b;
  auto const  kept = b.spec.sram2_start + 0x20;
  auto const  at   = kept + 4;
  b.write(2, "CR", ramcfg_cases::ecce);
  b.injector().inject_ecc_error(kept, 1, 0);
  b.injector().inject_ecc_error(at, 1, 0);
  REQUIRE(b.cpu(bench::str_word, at, 0).reason == popcorn::stop_reason::user);
  auto const size = ramcfg_cases::state_bytes(b);
  for(int pass = 0; pass < 1000; ++pass)
  {
    b.injector().inject_ecc_error(at, 1, 0);
    REQUIRE(b.cpu(bench::str_word, at, 0).reason == popcorn::stop_reason::user);
  }
  CHECK(ramcfg_cases::shadow(b).entries(2).size() == 1);
  CHECK(ramcfg_cases::state_bytes(b) <= size);
}

TEST_CASE(
    "a word whose double error a CPU write of the read value dropped reads clean after ECCE is "
    "cleared and set again, while the other error of the SRAM stays")
{
  using ramcfg_cases::bench;
  bench const b;
  auto const& probe  = ramcfg_cases::shadow(b);
  auto const  first  = b.spec.sram2_start + 0x500;
  auto const  second = b.spec.sram2_start + 0x900;
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  b.put(first, 0x1357'9bdf);
  b.put(second, 0x2468'ace0);
  b.injector().inject_ecc_error(first, 3, 0);
  b.injector().inject_ecc_error(second, 3, 0);
  auto const read = ramcfg_cases::cpu_read(b, 2, first);
  REQUIRE(read.status == ramcfg_cases::ded);
  REQUIRE(b.cpu(bench::str_word, first, read.value).reason == popcorn::stop_reason::user);
  REQUIRE(probe.entries(2).size() == 1);
  b.write(2, "ICR", ramcfg_cases::ded);
  ramcfg_cases::clear_ecce(b, 2);
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale);
  auto const left = probe.entries(2);
  REQUIRE(left.size() == 1);
  CHECK(left[0].word == 0x900 / 4);
  auto const again = ramcfg_cases::cpu_read(b, 2, first);
  CHECK(again.status == 0);
  CHECK(again.value == read.value);
}

TEST_CASE(
    "an injection while an SRAMER erase runs makes an error over the zeroed word that the erase "
    "end keeps and the next read reports")
{
  ramcfg_cases::bench const b;
  auto const                at = b.spec.sram2_start + 0x300;
  b.put(at, 0xffff'ffff);
  b.unlock_erase(2);
  b.write(2, "CR", ramcfg_cases::ecce | ramcfg_cases::ale | ramcfg_cases::sramer);
  REQUIRE((b.read(2, "ISR") & 0x100u) != 0);
  REQUIRE(b.word(at) == 0);
  b.injector().inject_ecc_error(at, 3, 0);
  b.idle_to(b.first_due());
  REQUIRE((b.read(2, "ISR") & 0x100u) == 0);
  REQUIRE(ramcfg_cases::shadow(b).entries(2).size() == 1);
  auto const read = ramcfg_cases::cpu_read(b, 2, at);
  CHECK(read.value == 3);
  CHECK(read.status == ramcfg_cases::ded);
  CHECK(read.dual == at);
}
