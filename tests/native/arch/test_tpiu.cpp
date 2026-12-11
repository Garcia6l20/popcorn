#include "arch_fixture.hpp"

#include "../../../native/src/core/machine_impl.hpp"
#include "cortex_m.hpp"

#include <popcorn/arch/armv8m/armv8m.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::address;
using popcorn::stop_reason;
using popcorn::testing::arch_fixture;
using popcorn::testing::m33_with;

constexpr address       tpiu    = 0xE004'0000;
constexpr address       cspsr   = tpiu + 0x004;
constexpr address       acpr    = tpiu + 0x010;
constexpr address       sppr    = tpiu + 0x0F0;
constexpr address       ffsr    = tpiu + 0x300;
constexpr address       ffcr    = tpiu + 0x304;
constexpr address       demcr   = 0xE000'EDFC;
constexpr std::uint32_t trcena  = 1u << 24;
constexpr address       pscr    = tpiu + 0x308;
constexpr address       devid   = tpiu + 0xFC8;
constexpr address       pidr3   = tpiu + 0xFEC;
constexpr address       lar     = tpiu + 0xFB0;
constexpr address       lsr     = tpiu + 0xFB4;
constexpr address       devtype = tpiu + 0xFCC;
constexpr address       pidr4   = tpiu + 0xFD0;
constexpr address       pidr0   = tpiu + 0xFE0;
constexpr address       pidr1   = tpiu + 0xFE4;
constexpr address       pidr2   = tpiu + 0xFE8;
constexpr address       cidr0   = tpiu + 0xFF0;

constexpr std::uint32_t key = 0xC5AC'CE55;

struct core_variant
{
  std::string_view cpu;
  std::string_view revision;
  std::string_view firmware;
  bool             v8m;
  bool             fpu;
  bool             fpu_double;
};

constexpr core_variant cm33{"CM33", "r0p1", "scs", true, true, false};
constexpr core_variant cm4{"CM4", "r0p1", "exceptions_m4", false, true, false};
constexpr core_variant cm3{"CM3", "r2p1", "exceptions_m3", false, false, false};
constexpr core_variant cm7{"CM7", "r1p2", "exceptions_m7", false, true, true};

auto description(core_variant const& v) -> popcorn::part_description
{
  return m33_with([&](popcorn::part_description& d) {
    d.core.cpu            = std::string{v.cpu};
    d.core.revision       = std::string{v.revision};
    d.core.fpu            = v.fpu;
    d.core.fpu_double     = v.fpu_double;
    d.core.nvic_prio_bits = 4;
    d.core.num_irqs       = 20;
  });
}

auto options(bool strict = false) -> core::machine_options
{
  core::machine_options out;
  out.strict_peripherals = strict;
  out.raz_wi             = {
      {.name = "TPIU", .start = tpiu, .size = 0x1000}
  };
  return out;
}

struct rig
{
  arch_fixture                  f;
  std::vector<core::log_record> logged;
  core::hook_handle             sink;

  explicit rig(core_variant const& v, bool strict = false, bool trace_enabled = true)
      : f{description(v), std::string{v.firmware}, options(strict)},
        sink{f.target->add_log_sink([this](core::log_record const& r) { logged.push_back(r); })}
  {
    if(trace_enabled)
    {
      host_write(demcr, trcena);
    }
  }

  [[nodiscard]] auto warnings() const -> std::size_t
  {
    return static_cast<std::size_t>(std::ranges::count_if(logged, [](core::log_record const& r) {
      return r.kind == core::log_kind::model_warning and r.peripheral == "TPIU";
    }));
  }

  [[nodiscard]] auto host(address at) const -> std::uint32_t
  {
    auto const value = f.target->mem().read(at, 4);
    REQUIRE(value.has_value());
    return *value;
  }

  void host_write(address at, std::uint32_t value) const
  {
    REQUIRE(f.target->mem().write(at, 4, value).has_value());
  }

  auto cpu(std::uint16_t insn, address at, std::uint32_t value, bool privileged) -> std::uint32_t
  {
    constexpr address code = 0x2008'0000;
    REQUIRE(f.target->mem().write(code, 2, insn));
    REQUIRE(f.target->mem().write(code + 2, 2, 0xbe01));
    f.set("r0", 0);
    f.set("r1", value);
    f.set("r3", at);
    f.set("control", privileged ? 0 : 1);
    f.set("pc", code | 1);
    auto const stopped = f.run_to_stop({.max_instructions = popcorn::icount{2}});
    f.set("control", 0);
    REQUIRE(stopped.reason == stop_reason::user);
    return static_cast<std::uint32_t>(f.reg("r0"));
  }

  auto load(address at, bool privileged = true) -> std::uint32_t
  {
    return cpu(0x6818, at, 0, privileged);
  }

  void store(address at, std::uint32_t value, bool privileged = true)
  {
    cpu(0x6019, at, value, privileged);
  }
};

auto name_of(core_variant const& v) -> std::string
{
  return std::string{v.cpu};
}
}

TEST_CASE(
    "the TPIU registers a manual lists read their reset values and ID rows per core, TPIU_LAR and "
    "TPIU_LSR read 0 to a privileged CPU and to a debugger")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    CHECK(r.host(cspsr) == 0x01);
    CHECK(r.host(acpr) == 0);
    CHECK(r.host(sppr) == 0x01);
    CHECK(r.host(ffsr) == 0x08);
    CHECK(r.host(ffcr) == 0x102);
    CHECK(r.host(lar) == 0);
    CHECK(r.host(lsr) == 0);
    CHECK(r.load(lar) == 0);
    CHECK(r.load(lsr) == 0);
    CHECK(r.host(pidr4) == 0x04);
    CHECK(r.host(pidr4 + 4) == 0);
    CHECK(r.host(pidr4 + 8) == 0);
    CHECK(r.host(pidr4 + 12) == 0);
    CHECK(r.host(pidr0) == (v->v8m ? 0x21u : 0xA1u));
    CHECK(r.host(pidr1) == (v->v8m ? 0xBDu : 0xB9u));
    CHECK(r.host(cidr0) == 0x0D);
    CHECK(r.host(cidr0 + 4) == 0x90);
    CHECK(r.host(cidr0 + 8) == 0x05);
    CHECK(r.host(cidr0 + 12) == 0xB1);
    if(v->v8m)
    {
      CHECK(r.host(tpiu) == 0xF);
      CHECK(r.host(devid) == 0xCA1);
      CHECK(r.host(devtype) == 0x11);
      CHECK(r.host(pidr2) == 0x0B);
      CHECK(r.host(pidr3) == 0);
      CHECK(r.host(pscr) == 0xA);
    }
    else
    {
      auto const m4 = v->cpu == "CM4";
      if(m4)
      {
        CHECK(r.host(devid) == 0xCA1);
        CHECK(r.host(devtype) == 0x11);
      }
      auto unserved = std::vector<address>{tpiu, pidr2, pidr3};
      if(not m4)
      {
        unserved.insert(unserved.end(), {devid, devtype});
      }
      for(auto const at : unserved)
      {
        CAPTURE(at);
        CHECK_THROWS_AS(std::ignore = r.f.target->mem().read(at, 4), popcorn::model_error);
      }
    }
    CHECK(r.warnings() == 0);
  }
}

TEST_CASE("an unlisted TPIU register keeps the read-as-zero handling")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    for(auto const at : {pscr, tpiu + 0xFA0, tpiu + 0xFA4, tpiu + 0xF00, tpiu + 0xEE8})
    {
      CAPTURE(at);
      if(at == pscr and v->v8m)
      {
        continue;
      }
      CHECK_THROWS_AS(std::ignore = r.f.target->mem().read(at, 4), popcorn::model_error);
      CHECK(r.load(at) == 0);
    }
    CHECK(r.warnings() == 1);
  }
}

TEST_CASE(
    "TPIU_ACPR keeps bits 12:0, TPIU_SPPR bits 1:0, TPIU_FFCR bit 1 and the read-as-one bit 8")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    r.host_write(acpr, 0xFFFF'FFFF);
    CHECK(r.host(acpr) == 0x1FFF);
    r.store(acpr, 0x2A);
    CHECK(r.load(acpr) == 0x2A);
    r.host_write(sppr, 0xFFFF'FFFF);
    CHECK(r.host(sppr) == 0x3);
    r.host_write(sppr, 0);
    CHECK(r.host(sppr) == 0);
    r.host_write(ffcr, 0);
    CHECK(r.host(ffcr) == 0x100);
    r.host_write(ffcr, 0x100);
    CHECK(r.host(ffcr) == 0x100);
    r.host_write(ffcr, 0xFFFF'FFFF);
    CHECK(r.host(ffcr) == 0x102);
    r.host_write(ffcr, 0x40);
    CHECK(r.host(ffcr) == 0x100);
    r.host_write(cspsr, 0xA5);
    CHECK(r.host(cspsr) == 0xA5);
    r.host_write(ffsr, 0);
    CHECK(r.host(ffsr) == 0x08);
    r.host_write(pidr0, 0);
    CHECK(r.host(pidr0) == (v->v8m ? 0x21u : 0xA1u));
    CHECK(r.warnings() == 0);
  }
}

TEST_CASE(
    "TPIU_LSR reads 0 to a privileged CPU after TPIU_LAR gets 0 or the key, measured on a "
    "Cortex-M4 of an STM32L476, and after any other value, on the Cortex-M33 and M3 and to a "
    "debugger, inferred, and register writes land after any TPIU_LAR write")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    CHECK(r.load(lsr) == 0);
    r.store(sppr, 0x2);
    CHECK(r.host(sppr) == 0x2);
    for(auto const word : {key, 0u, key ^ 1u, 0xFFFF'FFFFu})
    {
      CAPTURE(word);
      r.store(lar, word);
      CHECK(r.load(lsr) == 0);
      CHECK(r.load(lar) == 0);
      CHECK(r.host(lsr) == 0);
      r.host_write(lar, word);
      CHECK(r.load(lsr) == 0);
      CHECK(r.host(lsr) == 0);
      r.store(acpr, 0x7);
      CHECK(r.host(acpr) == 0x7);
      r.store(acpr, 0x1f);
      CHECK(r.load(acpr) == 0x1f);
    }
    r.host_write(lsr, 0xFFFF'FFFF);
    r.store(lsr, 0xFFFF'FFFF);
    CHECK(r.load(lsr) == 0);
    CHECK(r.warnings() == 0);
  }
}

TEST_CASE(
    "a byte or halfword access to a served TPIU register is not served, host and CPU, strict or "
    "not, and the query refuses an unaligned word")
{
  for(auto const strict : {false, true})
  {
    CAPTURE(strict);
    rig r{cm33, strict};
    CHECK(r.f.module->debug_block_serves(sppr, 4));
    CHECK_FALSE(r.f.module->debug_block_serves(sppr + 1, 4));
    CHECK_FALSE(r.f.module->debug_block_serves(sppr + 2, 4));
    for(auto const& [at, size] : std::initializer_list<std::pair<address, std::uint8_t>>{
            {sppr,     1},
            {sppr,     2},
            {sppr + 1, 1},
            {sppr + 2, 2}
    })
    {
      CAPTURE(at);
      CAPTURE(size);
      CHECK_FALSE(r.f.module->debug_block_serves(at, size));
      CHECK_THROWS_AS(std::ignore = r.f.target->mem().read(at, size), popcorn::model_error);
      CHECK_THROWS_AS(std::ignore = r.f.target->mem().write(at, size, 1), popcorn::model_error);
    }
    if(strict)
    {
      CHECK_THROWS_AS(std::ignore = r.cpu(0x8818, sppr, 0, true), popcorn::model_error);
      CHECK_THROWS_AS(std::ignore = r.cpu(0x7818, sppr, 0, true), popcorn::model_error);
    }
    else
    {
      CHECK(r.cpu(0x8818, sppr, 0, true) == 0);
      CHECK(r.cpu(0x7818, sppr, 0, true) == 0);
      CHECK(r.warnings() == 1);
    }
    CHECK(r.host(sppr) == 0x01);
    CHECK(r.load(sppr) == 0x01);
  }
}

TEST_CASE("an unprivileged CPU access to a TPIU register takes a BusFault and changes nothing")
{
  for(auto const strict : {false, true})
  {
    for(auto const write : {false, true})
    {
      CAPTURE(strict);
      CAPTURE(write);
      rig               r{cm33, strict};
      constexpr address code = 0x2008'0000;
      REQUIRE(r.f.target->mem().write(code, 2, write ? 0x6019 : 0x6818));
      REQUIRE(r.f.target->mem().write(code + 2, 2, 0xbe01));
      r.f.set("r1", 0x2);
      r.f.set("r3", sppr);
      r.f.set("control", 1);
      r.f.set("pc", code | 1);
      auto const stopped = r.f.run_to_stop({.max_instructions = popcorn::icount{2}});
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::bus);
      CHECK(stopped.fault->fault_address == sppr);
      CHECK(r.warnings() == 0);
      CHECK(r.host(sppr) == 0x01);
    }
  }
  rig r{cm33};
  CHECK(r.load(sppr, true) == 0x01);
}

TEST_CASE(
    "under strict_peripherals a privileged CPU access to a served TPIU register raises nothing")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig r{*v, true};
    r.store(sppr, 0x2);
    r.store(acpr, 0x10);
    r.store(ffcr, 0x100);
    r.store(lar, key);
    CHECK(r.load(sppr) == 0x2);
    CHECK(r.load(acpr) == 0x10);
    CHECK(r.load(ffcr) == 0x100);
    CHECK(r.load(lsr) == 0);
    if(v->v8m)
    {
      r.store(pscr, 0x13);
      CHECK(r.load(pscr) == 0x13);
      CHECK(r.warnings() == 0);
      continue;
    }
    CHECK_THROWS_AS(r.store(pscr, 1), popcorn::model_error);
    CHECK(r.warnings() == 1);
  }
}

TEST_CASE("a Cortex-M7 serves no TPIU register and keeps the read-as-zero handling")
{
  rig r{cm7};
  CHECK_FALSE(r.f.module->debug_block_serves(pidr0, 4));
  CHECK_THROWS_AS(std::ignore = r.f.target->mem().read(pidr0, 4), popcorn::model_error);
  CHECK(r.load(pidr0) == 0);
  CHECK(r.warnings() == 1);
}

TEST_CASE("the TPIU words survive save and load mid-activity and reset restores them")
{
  rig r{cm33};
  r.store(sppr, 0x2);
  r.store(acpr, 0x55);
  r.store(ffcr, 0);
  r.store(cspsr, 0x8);
  r.store(pscr, 0x15);
  r.store(lar, key);
  std::vector<std::byte> saved;
  r.f.module->save(saved);
  r.store(sppr, 0x1);
  r.store(acpr, 0);
  r.store(ffcr, 0x2);
  r.store(cspsr, 0x1);
  r.store(pscr, 0x2);
  r.store(lar, 0);
  r.f.module->load(saved);
  CHECK(r.host(sppr) == 0x2);
  CHECK(r.host(acpr) == 0x55);
  CHECK(r.host(ffcr) == 0x100);
  CHECK(r.host(cspsr) == 0x8);
  CHECK(r.host(pscr) == 0x15);
  r.f.target->reset();
  r.host_write(demcr, trcena);
  CHECK(r.host(pscr) == 0xA);
  CHECK(r.host(sppr) == 0x01);
  CHECK(r.host(acpr) == 0);
  CHECK(r.host(ffcr) == 0x102);
  CHECK(r.host(cspsr) == 0x01);
}

constexpr address       dwt_ctrl     = 0xE000'1000;
constexpr address       dwt_cyccnt   = 0xE000'1004;
constexpr address       dwt_comp0    = 0xE000'1020;
constexpr address       dwt_func0    = 0xE000'1028;
constexpr address       dwt_func1    = 0xE000'1038;
constexpr address       dwt_func2    = 0xE000'1048;
constexpr address       dwt_func3    = 0xE000'1058;
constexpr address       itm_ter      = 0xE000'0E00;
constexpr address       itm_tpr      = 0xE000'0E40;
constexpr address       itm_tcr      = 0xE000'0E80;
constexpr address       itm_lar      = 0xE000'0FB0;
constexpr address       itm_lsr      = 0xE000'0FB4;
constexpr std::uint32_t demcr_all    = 0x013F'0FF1;
constexpr std::uint32_t demcr_cold33 = 0x0100'0FF1;
constexpr std::uint32_t demcr_cold7  = 0x0100'07F1;

TEST_CASE(
    "with DEMCR.TRCENA clear every TPIU register reads 1 on a Cortex-M33, measured on an "
    "STM32U575, and 0 on a Cortex-M4 and M3, RM0351 48.17.9 and RM0038 30.17.9, and drops writes, "
    "ITM and DWT are not gated")
{
  for(auto const strict : {false, true})
  {
    for(auto const* const v : {&cm33, &cm4, &cm3})
    {
      CAPTURE(name_of(*v));
      CAPTURE(strict);
      auto const gated_word = v->v8m ? 1u : 0u;
      rig        r{*v, strict, false};
      CHECK(r.host(demcr) == 0);
      CHECK(r.host(pidr0) == gated_word);
      CHECK(r.host(cspsr) == gated_word);
      CHECK(r.host(sppr) == gated_word);
      CHECK(r.host(acpr) == gated_word);
      CHECK(r.host(ffcr) == gated_word);
      CHECK(r.host(lsr) == gated_word);
      CHECK(r.host(cidr0) == gated_word);
      if(v->v8m)
      {
        CHECK(r.host(pscr) == 1u);
        CHECK(r.host(tpiu) == 1u);
        CHECK(r.host(pidr2) == 1u);
      }
      if(v != &cm3)
      {
        CHECK(r.host(devid) == gated_word);
        CHECK(r.host(devtype) == gated_word);
      }
      CHECK(r.load(pidr0) == gated_word);
      CHECK(r.load(sppr) == gated_word);
      r.host_write(sppr, 0x2);
      r.store(acpr, 0x10);
      auto const reg = v->v8m ? pscr : sppr;
      r.store(reg, 0x15);
      r.host_write(itm_ter, 0xAA);
      r.host_write(dwt_comp0, 0x1234);
      CHECK(r.host(itm_ter) == 0xAA);
      CHECK(r.host(dwt_comp0) == 0x1234);
      r.host_write(demcr, trcena);
      CHECK(r.host(sppr) == 0x01);
      CHECK(r.host(acpr) == 0);
      CHECK(r.host(reg) == (v->v8m ? 0xAu : 0x1u));
      CHECK(r.host(pidr0) == (v->v8m ? 0x21u : 0xA1u));
      if(v != &cm3)
      {
        CHECK(r.host(devid) == 0xCA1u);
      }
      r.host_write(sppr, 0x3);
      r.host_write(demcr, 0);
      CHECK(r.host(sppr) == gated_word);
      r.host_write(demcr, trcena);
      CHECK(r.host(sppr) == 0x3);
      CHECK(r.warnings() == 0);
    }
  }
}

constexpr std::array warm_kinds{
    popcorn::reset_kind::software,        popcorn::reset_kind::watchdog,
    popcorn::reset_kind::window_watchdog, popcorn::reset_kind::pin,
    popcorn::reset_kind::low_power,       popcorn::reset_kind::option_load};

void dirty_debug_domain(rig& r)
{
  r.store(sppr, 0x2);
  r.store(acpr, 0x55);
  r.store(ffcr, 0);
  r.store(cspsr, 0x8);
  r.store(lar, key);
  r.host_write(demcr, demcr_all);
  r.host_write(itm_ter, 0xFF);
  r.host_write(itm_tpr, 0x3);
  r.host_write(itm_tcr, 0x0001'0015);
  r.store(itm_lar, 0);
  r.host_write(dwt_ctrl, 0x1);
  r.host_write(dwt_comp0, 0x2000'0000);
  r.host_write(dwt_func0, 0x0000'0015);
  r.host_write(dwt_func1, 0x0000'0ffa);
  r.host_write(dwt_func2, 0x0000'0033);
  r.host_write(dwt_func3, 0x0000'00fc);
}

TEST_CASE("the TPIU words survive a warm reset and clear on a power-on or brown-out reset")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    for(auto const kind : warm_kinds)
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig r{*v};
      dirty_debug_domain(r);
      r.f.target->reset(kind);
      CHECK(r.host(sppr) == 0x2);
      CHECK(r.host(acpr) == 0x55);
      CHECK(r.host(ffcr) == 0x100);
      CHECK(r.host(cspsr) == 0x8);
    }
    for(auto const kind : {popcorn::reset_kind::power_on, popcorn::reset_kind::brown_out})
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig r{*v};
      dirty_debug_domain(r);
      r.f.target->reset(kind);
      r.host_write(demcr, trcena);
      CHECK(r.host(sppr) == 0x1);
      CHECK(r.host(acpr) == 0);
    }
  }
}

TEST_CASE(
    "DEMCR keeps TRCENA and the vector catch bits over a warm reset and resets the DebugMonitor "
    "bits and SDME, DDI0553B D1.2.37 and DDI0403E C1.6.5, every bit clears on power-on")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    for(auto const kind : warm_kinds)
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig r{*v};
      r.host_write(demcr, demcr_all);
      r.f.target->reset(kind);
      CHECK(r.host(demcr) == (v->v8m ? demcr_cold33 : demcr_cold7));
      CHECK(r.load(sppr) == 0x1);
    }
    for(auto const kind : {popcorn::reset_kind::power_on, popcorn::reset_kind::brown_out})
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig r{*v};
      r.host_write(demcr, demcr_all);
      r.f.target->reset(kind);
      CHECK(r.host(demcr) == 0);
    }
  }
}

TEST_CASE(
    "ITM_TER, ITM_TPR and ITM_TCR keep their words over a warm reset and clear on power-on, "
    "DDI0553B D1.2.160 to D1.2.162 and DDI0403E C1.7")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    for(auto const kind : warm_kinds)
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig r{*v};
      dirty_debug_domain(r);
      r.f.target->reset(kind);
      CHECK(r.host(itm_ter) == 0xFF);
      CHECK(r.host(itm_tpr) == 0x3);
      CHECK(r.host(itm_tcr) == 0x0001'0015);
      CHECK(r.load(itm_lsr) == (v->v8m ? 0u : 3u));
    }
    for(auto const kind : {popcorn::reset_kind::power_on, popcorn::reset_kind::brown_out})
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig r{*v};
      dirty_debug_domain(r);
      r.f.target->reset(kind);
      CHECK(r.host(itm_ter) == 0);
      CHECK(r.host(itm_tpr) == 0);
      CHECK(r.host(itm_tcr) == 0);
      CHECK(r.load(itm_lsr) == (v->v8m ? 0u : 1u));
    }
  }
}

TEST_CASE(
    "on a Cortex-M33 DWT_CTRL, DWT_COMPn, DWT_FUNCTIONn and a stopped DWT_CYCCNT survive a "
    "warm reset, measured on an STM32U575, and clear on power-on, on a Cortex-M4 and M3 every DWT "
    "word resets, DDI0553B D1.2.58 and D1.2.64, DDI0403E C1.8.6")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    for(auto const kind : warm_kinds)
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig        r{*v};
      auto const ctrl_reset = r.host(dwt_ctrl);
      dirty_debug_domain(r);
      REQUIRE(r.host(dwt_ctrl) == (ctrl_reset | 1u));
      REQUIRE(r.load(sppr) == 0x2);
      r.host_write(dwt_ctrl, 0);
      r.host_write(dwt_cyccnt, 0x1234'5678);
      r.f.target->reset(kind);
      CHECK(r.host(dwt_ctrl) == ctrl_reset);
      CHECK(r.host(dwt_comp0) == (v->v8m ? 0x2000'0000u : 0u));
      CHECK(r.host(dwt_func0) == (v->v8m ? 0x15u : 0u));
      CHECK(r.host(dwt_func1) == (v->v8m ? 0xFFAu : 0u));
      CHECK(r.host(dwt_func2) == (v->v8m ? 0x33u : 0u));
      CHECK(r.host(dwt_func3) == (v->v8m ? 0xFCu : 0u));
      CHECK(r.host(dwt_cyccnt) == (v->v8m ? 0x1234'5678u : 0u));
      r.load(sppr);
      r.load(sppr);
      CHECK(r.host(dwt_cyccnt) == (v->v8m ? 0x1234'5678u : 0u));
    }
    for(auto const kind : {popcorn::reset_kind::power_on, popcorn::reset_kind::brown_out})
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig        r{*v};
      auto const ctrl_reset = r.host(dwt_ctrl);
      dirty_debug_domain(r);
      r.host_write(dwt_cyccnt, 0x1234'5678);
      r.f.target->reset(kind);
      CHECK(r.host(dwt_ctrl) == ctrl_reset);
      CHECK(r.host(dwt_comp0) == 0);
      CHECK(r.host(dwt_func0) == 0);
      CHECK(r.host(dwt_func1) == 0);
      CHECK(r.host(dwt_func2) == 0);
      CHECK(r.host(dwt_func3) == 0);
      CHECK(r.host(dwt_cyccnt) == 0);
    }
  }
}

TEST_CASE(
    "a Cortex-M33 DWT_CYCCNT that counts over a warm reset continues from its value and counts "
    "from the reset instant, inferred")
{
  rig r{cm33};
  r.host_write(dwt_ctrl, 1);
  r.host_write(dwt_cyccnt, 1000);
  r.load(sppr);
  r.load(sppr);
  auto const before = r.host(dwt_cyccnt);
  REQUIRE(before > 1000);
  r.f.target->reset(popcorn::reset_kind::software);
  CHECK((r.host(dwt_ctrl) & 1u) == 1u);
  auto const at_reset = r.host(dwt_cyccnt);
  CHECK(at_reset == before);
  r.load(sppr);
  r.load(sppr);
  auto const after = r.host(dwt_cyccnt);
  CHECK(after > at_reset);
  CHECK(after - at_reset < 20);
}

TEST_CASE("a Cortex-M4 and M3 counting DWT_CYCCNT restarts from 0 over a warm reset")
{
  for(auto const* const v : {&cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    r.host_write(dwt_ctrl, 1);
    r.host_write(dwt_cyccnt, 1000);
    r.load(sppr);
    r.f.target->reset(popcorn::reset_kind::software);
    CHECK(r.host(dwt_cyccnt) == 0);
  }
}

TEST_CASE("TPIU_PSCR reads 0xA, keeps 5 bits, survives a warm reset and clears on power-on")
{
  for(auto const kind : warm_kinds)
  {
    CAPTURE(kind);
    rig r{cm33};
    CHECK(r.host(pscr) == 0xA);
    r.store(pscr, 0xFFFF'FFFF);
    CHECK(r.load(pscr) == 0x1F);
    r.f.target->reset(kind);
    CHECK(r.host(pscr) == 0x1F);
  }
  for(auto const kind : {popcorn::reset_kind::power_on, popcorn::reset_kind::brown_out})
  {
    CAPTURE(kind);
    rig r{cm33};
    r.store(pscr, 0x1F);
    r.f.target->reset(kind);
    r.host_write(demcr, trcena);
    CHECK(r.host(pscr) == 0xA);
  }
}

TEST_CASE(
    "on a Cortex-M4 DWT_CTRL.CYCCNTENA survives a warm reset, measured on an STM32L476, and the "
    "other DWT words reset and CYCCNT counts from 0, on a Cortex-M3 every DWT word resets, both "
    "clear on power-on")
{
  for(auto const* const v : {&cm4, &cm3})
  {
    for(auto const kind : warm_kinds)
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig        r{*v};
      auto const ctrl_reset = r.host(dwt_ctrl);
      dirty_debug_domain(r);
      r.host_write(dwt_cyccnt, 0x1234'5678);
      r.f.target->reset(kind);
      CHECK(r.host(dwt_ctrl) == (v == &cm4 ? ctrl_reset | 1u : ctrl_reset));
      CHECK(r.host(dwt_comp0) == 0);
      CHECK(r.host(dwt_func0) == 0);
      CHECK(r.host(dwt_cyccnt) == 0);
      r.load(sppr);
      r.load(sppr);
      auto const counted = r.host(dwt_cyccnt);
      if(v == &cm4)
      {
        CHECK(counted > 0);
        CHECK(counted < 20);
      }
      else
      {
        CHECK(counted == 0);
      }
    }
    for(auto const kind : {popcorn::reset_kind::power_on, popcorn::reset_kind::brown_out})
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig        r{*v};
      auto const ctrl_reset = r.host(dwt_ctrl);
      dirty_debug_domain(r);
      r.f.target->reset(kind);
      CHECK(r.host(dwt_ctrl) == ctrl_reset);
      CHECK(r.host(dwt_cyccnt) == 0);
    }
  }
}

TEST_CASE(
    "on a Cortex-M4 ITM_LSR reads SLI and SLK, ITM_LAR with the key clears the lock and any other "
    "value sets it, a locked ITM drops ITM_TCR writes, measured on an STM32L476, and ITM_TER and "
    "ITM_TPR writes, inferred, an unprivileged ITM_LAR write changes nothing, the Cortex-M3 "
    "follows the Cortex-M4, inferred")
{
  for(auto const* const v : {&cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    CHECK(r.load(itm_lsr) == 0x1);
    r.store(itm_tcr, 0x0007'0006);
    r.store(itm_ter, 0xAA);
    r.store(itm_tpr, 0x3);
    r.store(itm_lar, key);
    CHECK(r.load(itm_lsr) == 0x1);
    r.store(itm_lar, 0x1234);
    CHECK(r.load(itm_lsr) == 0x3);
    r.store(itm_tcr, 0x0002'0002);
    r.store(itm_ter, 0x55);
    r.store(itm_tpr, 0);
    CHECK(r.host(itm_tcr) == 0x0007'0006);
    CHECK(r.host(itm_ter) == 0xAA);
    CHECK(r.host(itm_tpr) == 0x3);
    r.store(itm_lar, key, false);
    CHECK(r.load(itm_lsr) == 0x3);
    r.store(itm_lar, key);
    CHECK(r.load(itm_lsr) == 0x1);
    r.store(itm_tcr, 0x0002'0002);
    r.store(itm_ter, 0x55);
    r.store(itm_tpr, 0);
    CHECK(r.host(itm_tcr) == 0x0002'0002);
    CHECK(r.host(itm_ter) == 0x55);
    CHECK(r.host(itm_tpr) == 0);
    r.store(itm_lar, 0, false);
    CHECK(r.load(itm_lsr) == 0x1);
    r.store(itm_lar, 0);
    r.store(itm_tcr, 0x0007'0006);
    CHECK(r.host(itm_tcr) == 0x0002'0002);
  }
}

TEST_CASE("a Cortex-M33 ITM_LSR reads 0 whatever ITM_LAR is written and the ITM stays writable")
{
  rig r{cm33};
  CHECK(r.load(itm_lsr) == 0);
  r.store(itm_lar, 0x1234);
  CHECK(r.load(itm_lsr) == 0);
  r.store(itm_lar, key);
  CHECK(r.load(itm_lsr) == 0);
  r.store(itm_tcr, 0x0007'0006);
  r.store(itm_ter, 0xAA);
  r.store(itm_tpr, 0x3);
  r.store(itm_lar, 0x1234);
  r.store(itm_tcr, 0x0002'0002);
  r.store(itm_ter, 0x55);
  r.store(itm_tpr, 0);
  CHECK(r.host(itm_tcr) == 0x0002'0002);
  CHECK(r.host(itm_ter) == 0x55);
  CHECK(r.host(itm_tpr) == 0);
}

TEST_CASE(
    "a debugger reads ITM_LSR as 0 and its ITM_LAR write changes nothing, DDI0553B D1.2.149 and "
    "D1.2.150, and its ITM_TCR, ITM_TER and ITM_TPR writes land while the CPU's lock is set, "
    "inferred on every core")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    auto const locks = not v->v8m;
    rig        r{*v};
    r.host_write(itm_lar, 0x1234);
    CHECK(r.load(itm_lsr) == (locks ? 0x1u : 0u));
    CHECK(r.host(itm_lsr) == 0);
    r.store(itm_lar, 0x1234);
    CHECK(r.load(itm_lsr) == (locks ? 0x3u : 0u));
    CHECK(r.host(itm_lsr) == 0);
    r.host_write(itm_lar, key);
    CHECK(r.load(itm_lsr) == (locks ? 0x3u : 0u));
    r.host_write(itm_tcr, 0x0007'0006);
    r.host_write(itm_ter, 0xAA);
    r.host_write(itm_tpr, 0x3);
    CHECK(r.host(itm_tcr) == 0x0007'0006);
    CHECK(r.host(itm_ter) == 0xAA);
    CHECK(r.host(itm_tpr) == 0x3);
    r.store(itm_tcr, 0x0002'0002);
    r.store(itm_ter, 0x55);
    r.store(itm_tpr, 0);
    CHECK(r.host(itm_tcr) == (locks ? 0x0007'0006u : 0x0002'0002u));
    CHECK(r.host(itm_ter) == (locks ? 0xAAu : 0x55u));
    CHECK(r.host(itm_tpr) == (locks ? 0x3u : 0u));
    r.host_write(itm_lar, 0);
    r.store(itm_lar, key);
    CHECK(r.load(itm_lsr) == (locks ? 0x1u : 0u));
    r.host_write(itm_lar, 0x1234);
    CHECK(r.load(itm_lsr) == (locks ? 0x1u : 0u));
  }
}

TEST_CASE(
    "inferred: a bus master that is neither the CPU nor a debugger obeys and reads the ITM lock, "
    "silicon has no DMA route to the private peripheral bus")
{
  for(auto const* const v : {&cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    rig   r{*v};
    auto& services = core::machine_internals::services(*r.f.target);
    r.store(itm_lar, 0x1234);
    r.host_write(itm_tcr, 0x0007'0006);
    auto const dma = popcorn::bus_attrs{.by = popcorn::initiator::dma};
    CHECK(services.read(itm_lsr, 4, dma) == 0x3u);
    REQUIRE(services.write(itm_tcr, 4, 0x0002'0002, dma));
    CHECK(r.host(itm_tcr) == 0x0007'0006);
    REQUIRE(services.write(itm_lar, 4, key, dma));
    CHECK(r.load(itm_lsr) == 0x1);
    REQUIRE(services.write(itm_tcr, 4, 0x0002'0002, dma));
    CHECK(r.host(itm_tcr) == 0x0002'0002);
  }
}

TEST_CASE("the ITM lock survives save and load mid-activity and clears on a power-on reset")
{
  rig r{cm4};
  r.store(itm_tcr, 0x0007'0006);
  r.store(itm_lar, 0x1234);
  std::vector<std::byte> saved;
  r.f.module->save(saved);
  r.store(itm_lar, key);
  r.store(itm_tcr, 0x0002'0002);
  REQUIRE(r.load(itm_lsr) == 0x1);
  r.f.module->load(saved);
  CHECK(r.load(itm_lsr) == 0x3);
  CHECK(r.host(itm_tcr) == 0x0007'0006);
  r.store(itm_tcr, 0x0002'0002);
  CHECK(r.host(itm_tcr) == 0x0007'0006);
  r.f.target->reset();
  CHECK(r.load(itm_lsr) == 0x1);
}

TEST_CASE(
    "a Cortex-M33 DWT_CYCCNT that counts continues from its value over a reset the firmware "
    "requests with SYSRESETREQ and over a watchdog reset, inferred")
{
  core::machine_options options;
  options.on_reset_request = core::reset_request_policy::reset_and_continue;
  arch_fixture f{description(cm33), "scs", options};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  REQUIRE(f.target->mem().write(demcr, 4, trcena).has_value());
  REQUIRE(f.target->mem().write(dwt_ctrl, 4, 1).has_value());
  REQUIRE(f.target->mem().write(dwt_cyccnt, 4, 50'000).has_value());
  f.set("pc", popcorn::testing::sym("scs", "reset_req"));
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto const after_request = f.target->mem().read(dwt_cyccnt, 4);
  REQUIRE(after_request.has_value());
  CHECK(*after_request >= 50'000);
  CHECK(*after_request < 60'000);
  f.target->reset(popcorn::reset_kind::watchdog);
  auto const after_watchdog = f.target->mem().read(dwt_cyccnt, 4);
  REQUIRE(after_watchdog.has_value());
  CHECK(*after_watchdog >= *after_request);
  CHECK(*after_watchdog < *after_request + 1'000);
}

TEST_CASE(
    "a snapshot restored into a machine that was never reset keeps the debug domain over its "
    "first warm reset as the source machine does")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    for(auto const kind : warm_kinds)
    {
      CAPTURE(name_of(*v));
      CAPTURE(kind);
      rig source{*v};
      dirty_debug_domain(source);
      auto const taken = core::snapshot{
          core::decode_snapshot(core::encode_snapshot(source.f.target->snapshot().data()))};
      core::machine fresh{description(*v), popcorn::arch::armv8m::factory(), options()};
      fresh.load(popcorn::testing::elf(v->firmware));
      fresh.restore(taken);
      source.f.target->reset(kind);
      fresh.reset(kind);
      for(auto const at :
          {sppr, acpr, ffcr, cspsr, lsr, demcr, itm_ter, itm_tpr, itm_tcr, itm_lsr, dwt_ctrl,
           dwt_comp0, dwt_func0, dwt_func1, dwt_cyccnt})
      {
        CAPTURE(at);
        auto const mine   = source.f.target->mem().read(at, 4);
        auto const theirs = fresh.mem().read(at, 4);
        REQUIRE(mine.has_value());
        CHECK(theirs == mine);
      }
      CHECK(fresh.mem().read(sppr, 4) == 0x2u);
      CHECK(fresh.mem().read(demcr, 4) == (v->v8m ? demcr_cold33 : demcr_cold7));
      CHECK(fresh.snapshot().data().arch == source.f.target->snapshot().data().arch);
    }
  }
}

TEST_CASE("a first warm reset of a machine built with no reset leaves the TPIU at its reset values")
{
  for(auto const* const v : {&cm33, &cm4, &cm3})
  {
    CAPTURE(name_of(*v));
    core::machine fresh{description(*v), popcorn::arch::armv8m::factory(), options()};
    fresh.load(popcorn::testing::elf(v->firmware));
    fresh.reset(popcorn::reset_kind::software);
    REQUIRE(fresh.mem().write(demcr, 4, trcena).has_value());
    CHECK(fresh.mem().read(sppr, 4) == 0x1u);
    CHECK(fresh.mem().read(ffcr, 4) == 0x102u);
    CHECK(fresh.mem().read(cspsr, 4) == 0x1u);
    CHECK(fresh.mem().read(acpr, 4) == 0u);
  }
}

TEST_CASE(
    "a host block access over the TPIU serves whole words and refuses the first unserved byte")
{
  rig                       r{cm33};
  std::array<std::byte, 16> ids{};
  REQUIRE(r.f.target->mem().read_block(cidr0, ids).has_value());
  CHECK(std::to_integer<unsigned>(ids[0]) == 0x0D);
  CHECK(std::to_integer<unsigned>(ids[4]) == 0x90);
  CHECK(std::to_integer<unsigned>(ids[8]) == 0x05);
  CHECK(std::to_integer<unsigned>(ids[12]) == 0xB1);
  std::array<std::byte, 8> two{};
  try
  {
    std::ignore = r.f.target->mem().read_block(sppr, two);
    FAIL("no model_error");
  }
  catch(popcorn::model_error const& error)
  {
    CHECK(error.offset() == 0xF4);
  }
  CHECK_THROWS_AS(std::ignore = r.f.target->mem().write_block(sppr, two), popcorn::model_error);
  std::array<std::byte, 3> three{};
  CHECK_THROWS_AS(std::ignore = r.f.target->mem().read_block(cidr0, three), popcorn::model_error);
}
