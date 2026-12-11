#include "arch_fixture.hpp"

#include "../../../native/src/core/machine_impl.hpp"
#include "cortex_m.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>

#include <doctest/doctest.h>

#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::address;
using popcorn::fault_kind;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::testing::arch_fixture;
using popcorn::testing::m33_trustzone;
using popcorn::testing::m33_with;
using popcorn::testing::sym;
using popcorn::testing::trustzone_options;
using popcorn::testing::words_at;

constexpr address code_at = 0x2008'0000;

constexpr std::uint16_t ldr_r0_r3  = 0x6818;
constexpr std::uint16_t str_r1_r3  = 0x6019;
constexpr std::uint16_t ldrh_r0_r3 = 0x8818;
constexpr std::uint16_t strh_r1_r3 = 0x8019;
constexpr std::uint16_t ldrb_r0_r3 = 0x7818;
constexpr std::uint16_t strb_r1_r3 = 0x7019;
constexpr std::uint16_t bkpt_1     = 0xbe01;

constexpr address       shcsr        = 0xE000'ED24;
constexpr address       ccr          = 0xE000'ED14;
constexpr address       cfsr         = 0xE000'ED28;
constexpr address       bfar         = 0xE000'ED38;
constexpr std::uint32_t busfault_ena = 1u << 17;
constexpr std::uint32_t usersetmpend = 1u << 1;
constexpr std::uint32_t bfhfnmign    = 1u << 8;
constexpr std::uint32_t precise_bfar = 0x0000'8200;
constexpr std::uint32_t hfsr_forced  = 0x4000'0000;
constexpr std::uint32_t sentinel     = 0xA5A5'A5A5;
constexpr address       sau_ctrl     = 0xE000'EDD0;
constexpr std::uint32_t sau_allns    = 1u << 1;
constexpr address       itm_stim0    = 0xE000'0000;
constexpr address       itm_stim31   = 0xE000'007C;
constexpr address       itm_atready  = 0xE000'0EF0;
constexpr address       itm_atvalid  = 0xE000'0EF8;
constexpr address       itm_itctrl   = 0xE000'0F00;
constexpr address       itm_devarch  = 0xE000'0FBC;
constexpr address       itm_devtype  = 0xE000'0FCC;
constexpr address       ccr_ns       = 0xE002'ED14;
constexpr address       stir_ns      = 0xE002'EF00;
constexpr address       itm_ter      = 0xE000'0E00;
constexpr address       itm_tpr      = 0xE000'0E40;
constexpr address       itm_tcr      = 0xE000'0E80;
constexpr address       itm_lar      = 0xE000'0FB0;
constexpr address       itm_lsr      = 0xE000'0FB4;
constexpr address       itm_pidr0    = 0xE000'0FE0;
constexpr address       stir         = 0xE000'EF00;
constexpr address       tpiu         = 0xE004'0000;
constexpr address       tpiu_sppr    = tpiu + 0x0F0;
constexpr address       demcr        = 0xE000'EDFC;
constexpr std::uint32_t trcena       = 1u << 24;

struct core_variant
{
  std::string_view cpu;
  std::string_view revision;
  std::string_view firmware;
  bool             v8m;
  bool             trustzone;
  bool             fpu;
};

constexpr core_variant cm33{"CM33", "r0p1", "scs", true, false, true};
constexpr core_variant cm33tz{"CM33", "r0p1", "scs", true, true, true};
constexpr core_variant cm4{"CM4", "r0p1", "exceptions_m4", false, false, true};
constexpr core_variant cm3{"CM3", "r2p1", "exceptions_m3", false, false, false};

constexpr core_variant cm33_handlers{"CM33", "r0p1", "faults", true, false, true};
constexpr core_variant cm4_handlers{"CM4", "r0p1", "faults_m4", false, false, true};

constexpr std::array all_cores{&cm33, &cm33tz, &cm4, &cm3};

auto description(core_variant const& v) -> popcorn::part_description
{
  auto const edit = [&](popcorn::part_description& d) {
    d.core.cpu            = std::string{v.cpu};
    d.core.revision       = std::string{v.revision};
    d.core.fpu            = v.fpu;
    d.core.nvic_prio_bits = 4;
    d.core.num_irqs       = 20;
  };
  if(v.trustzone)
  {
    auto d = m33_trustzone();
    edit(d);
    return d;
  }
  return m33_with(edit);
}

auto options(core_variant const& v, bool strict, bool enter_handler = false)
    -> core::machine_options
{
  auto out               = v.trustzone ? trustzone_options() : core::machine_options{};
  out.faults             = enter_handler ? popcorn::arch::fault_policy::enter_handler
                                         : popcorn::arch::fault_policy::stop;
  out.strict_peripherals = strict;
  if(v.trustzone)
  {
    out.idau.push_back({.start = 0xE000'0000, .end = 0xE004'0000, .nsc = false, .exempt = false});
    out.idau.push_back({.start = 0xE004'0000, .end = 0xE010'0000, .nsc = false, .exempt = true});
  }
  out.raz_wi = {
      {.name = "TPIU",          .start = 0xE004'0000, .size = 0x1000},
      {.name = "ETM",           .start = 0xE004'1000, .size = 0x1000},
      {.name = "CTI",           .start = 0xE004'2000, .size = 0x1000},
      {.name = "MCU_ROM_TABLE", .start = 0xE00F'E000, .size = 0x1000},
      {.name = "CPU_ROM_TABLE", .start = 0xE00F'F000, .size = 0x1000},
  };
  return out;
}

enum class who
{
  privileged,
  unprivileged,
};

struct rig
{
  core_variant const*           variant;
  arch_fixture                  f;
  std::vector<core::log_record> logged;
  core::hook_handle             sink;

  bool handlers{false};
  bool nonsecure_state{false};

  explicit rig(core_variant const& v, bool strict = false, bool enter_handler = false)
      : variant{&v}, f{description(v), std::string{v.firmware}, options(v, strict, enter_handler)},
        sink{f.target->add_log_sink([this](core::log_record const& r) { logged.push_back(r); })},
        handlers{enter_handler}
  {
    f.target->enable_coverage({}, true);
    if(handlers)
    {
      REQUIRE(f.run_to_stop().reason == stop_reason::user);
      f.set("pc", sym(v.firmware, "faults_setup"));
      REQUIRE(f.run_to_stop().reason == stop_reason::user);
    }
  }

  [[nodiscard]] auto handler_log() const -> std::vector<std::uint32_t>
  {
    return words_at(
        *f.target, sym(variant->firmware, "log_buf"), f.word(sym(variant->firmware, "log_len")));
  }

  void host_write(address at, std::uint32_t value) const
  {
    REQUIRE(f.target->mem().write(at, 4, value).has_value());
  }

  [[nodiscard]] auto host(address at) const -> std::uint32_t
  {
    auto const value = f.target->mem().read(at, 4);
    REQUIRE(value.has_value());
    return *value;
  }

  void enable_busfault() const
  {
    host_write(shcsr, host(shcsr) | busfault_ena);
  }

  [[nodiscard]] auto warnings() const -> std::size_t
  {
    return static_cast<std::size_t>(std::ranges::count_if(
        logged, [](core::log_record const& r) { return r.kind == core::log_kind::model_warning; }));
  }

  [[nodiscard]] auto hits() const -> std::size_t
  {
    return f.target->coverage().unmodelled.size();
  }

  auto access(std::uint16_t insn, address at, std::uint32_t value, who by) -> popcorn::stop
  {
    REQUIRE(f.target->mem().write(code_at, 2, insn));
    REQUIRE(f.target->mem().write(code_at + 2, 2, bkpt_1));
    f.set("r0", sentinel);
    f.set("r1", value);
    f.set("r3", at);
    auto* const engine    = core::machine_internals::engine(*f.target);
    auto const  nonsecure = variant->trustzone and by == who::unprivileged and nonsecure_state;
    if(nonsecure)
    {
      host_write(sau_ctrl, sau_allns);
      std::uint32_t control = 1;
      REQUIRE(uc_reg_write(engine, UC_ARM_REG_CONTROL_NS, &control) == UC_ERR_OK);
      std::uint32_t secure = 0;
      REQUIRE(uc_reg_write(engine, UC_ARM_REG_SECURE, &secure) == UC_ERR_OK);
    }
    else
    {
      f.set("control", by == who::unprivileged ? 1 : 0);
    }
    f.set("pc", code_at | 1);
    auto const stopped = f.run_to_stop({.max_instructions = icount{handlers ? 5000u : 3u}});
    if(nonsecure)
    {
      std::uint32_t secure = 1;
      REQUIRE(uc_reg_write(engine, UC_ARM_REG_SECURE, &secure) == UC_ERR_OK);
      std::uint32_t control = 0;
      REQUIRE(uc_reg_write(engine, UC_ARM_REG_CONTROL_NS, &control) == UC_ERR_OK);
      host_write(sau_ctrl, 0);
    }
    f.set("control", 0);
    return stopped;
  }

  auto load(address at, who by, std::uint16_t insn = ldr_r0_r3) -> popcorn::stop
  {
    return access(insn, at, 0, by);
  }

  auto store(address at, std::uint32_t value, who by, std::uint16_t insn = str_r1_r3)
      -> popcorn::stop
  {
    return access(insn, at, value, by);
  }
};

void check_precise_fault(rig const& r, popcorn::stop const& stopped, address at)
{
  REQUIRE(stopped.reason == stop_reason::fault);
  REQUIRE(stopped.fault.has_value());
  CHECK(stopped.fault->kind == fault_kind::bus);
  CHECK(stopped.fault->fault_address == at);
  CHECK((stopped.fault->status & precise_bfar) == precise_bfar);
  CHECK((r.host(cfsr) & precise_bfar) == precise_bfar);
  CHECK(r.host(bfar) == at);
}

void check_completed(popcorn::stop const& stopped)
{
  CHECK(stopped.reason == stop_reason::user);
}

void check_bus_fault(popcorn::stop const& stopped, address at)
{
  REQUIRE(stopped.reason == stop_reason::fault);
  REQUIRE(stopped.fault.has_value());
  CHECK(stopped.fault->kind == fault_kind::bus);
  CHECK(stopped.fault->fault_address == at);
}

struct row
{
  std::string_view title;
  address          at;
};

auto name_of(core_variant const& v) -> std::string
{
  return std::string{v.cpu} + (v.trustzone ? "+tz" : "");
}
}

TEST_CASE(
    "an unprivileged read and write to a register of the DWT, the FPB or the SCS takes a precise "
    "BusFault with the register unchanged, on every core, DDI0553B B8.2 RRTKK and DDI0403E B3.1")
{
  std::vector<row> const rows{
      {"NVIC_ISER0",       0xE000'E100},
      {"NVIC_IPR0",        0xE000'E400},
      {"SYST_CSR",         0xE000'E010},
      {"SCB_CPUID",        0xE000'ED00},
      {"SCB_VTOR",         0xE000'ED08},
      {"MPU_CTRL",         0xE000'ED94},
      {"DCB_DHCSR",        0xE000'EDF0},
      {"DCB_DEMCR",        demcr      },
      {"DWT_CTRL",         0xE000'1000},
      {"DWT_CYCCNT",       0xE000'1004},
      {"DWT offset 0xF00", 0xE000'1F00},
      {"FP_CTRL",          0xE000'2000},
      {"FPB offset 0xF00", 0xE000'2F00},
  };
  for(auto const* const v : all_cores)
  {
    for(auto const& one : rows)
    {
      for(auto const write : {false, true})
      {
        CAPTURE(name_of(*v));
        CAPTURE(one.title);
        CAPTURE(write);
        rig r{*v};
        r.enable_busfault();
        auto const before  = r.host(one.at);
        auto const stopped = write ? r.store(one.at, 0xFFFF'FFFF, who::unprivileged)
                                   : r.load(one.at, who::unprivileged);
        check_precise_fault(r, stopped, one.at);
        if(not write)
        {
          CHECK(r.f.reg("r0") == sentinel);
        }
        CHECK(r.host(one.at) == before);
        CHECK(r.warnings() == 0);
        CHECK(r.hits() == 0);
      }
    }
  }
}

TEST_CASE("an unprivileged access to the SAU takes a precise BusFault on the Cortex-M33")
{
  for(auto const* const v : {&cm33, &cm33tz})
  {
    for(auto const at : {address{0xE000'EDD0}, address{0xE000'EDD4}, address{0xE000'EDDC}})
    {
      for(auto const write : {false, true})
      {
        CAPTURE(name_of(*v));
        CAPTURE(at);
        CAPTURE(write);
        rig r{*v};
        r.enable_busfault();
        auto const before = r.host(at);
        auto const stopped =
            write ? r.store(at, 3, who::unprivileged) : r.load(at, who::unprivileged);
        check_precise_fault(r, stopped, at);
        CHECK(r.host(at) == before);
      }
    }
  }
}

TEST_CASE(
    "an unprivileged access to SCS_NS takes a precise BusFault with the register unchanged from "
    "Non-secure and from Secure state, inferred from the SCS rule")
{
  for(auto const nonsecure : {true, false})
  {
    for(auto const& one : std::vector<row>{
            {"NVIC_IPR0_NS", 0xE002'E400},
            {"SCB_CPUID_NS", 0xE002'ED00},
            {"SYST_CSR_NS",  0xE002'E010},
            {"MPU_CTRL_NS",  0xE002'ED94},
            {"DCB_DHCSR_NS", 0xE002'EDF0},
    })
    {
      for(auto const write : {false, true})
      {
        CAPTURE(nonsecure);
        CAPTURE(one.title);
        CAPTURE(write);
        rig r{cm33tz};
        r.enable_busfault();
        r.nonsecure_state  = nonsecure;
        auto const before  = r.host(one.at);
        auto const stopped = write ? r.store(one.at, 0xFFFF'FFFF, who::unprivileged)
                                   : r.load(one.at, who::unprivileged);
        check_bus_fault(stopped, one.at);
        CHECK(r.host(one.at) == before);
      }
    }
  }
  rig r{cm33tz};
  r.nonsecure_state = true;
  r.host_write(0xE002'E400, 0x20);
  check_completed(r.load(0xE002'E400, who::privileged));
}

TEST_CASE(
    "an unprivileged access to an ITM offset the core does not implement reads 0 and ignores a "
    "write with no fault, measured on an STM32U575 at three offsets and on an STM32L476 at seven "
    "unlisted offsets, inferred for the other cores, the integration and device registers only "
    "the Cortex-M33 implements included on the others")
{
  for(auto const* const v : all_cores)
  {
    std::vector<address> offsets{0xE000'0080, 0xE000'00A0, 0xE000'0100, 0xE000'03FC, 0xE000'0400,
                                 0xE000'0DFC, 0xE000'0E04, 0xE000'0E1C, 0xE000'0E20, 0xE000'0E44,
                                 0xE000'0FB8, 0xE000'0FC0, 0xE000'0FC4, 0xE000'0FC8};
    if(not v->v8m)
    {
      for(auto const at : {itm_atready, itm_atvalid, itm_itctrl, itm_devarch, itm_devtype})
      {
        offsets.push_back(at);
      }
    }
    for(auto const at : offsets)
    {
      for(auto const write : {false, true})
      {
        CAPTURE(name_of(*v));
        CAPTURE(at);
        CAPTURE(write);
        rig r{*v};
        r.enable_busfault();
        r.host_write(itm_ter, 0x0F);
        r.host_write(itm_tcr, 0x0105);
        auto const stopped =
            write ? r.store(at, 0xFFFF'FFFF, who::unprivileged) : r.load(at, who::unprivileged);
        check_completed(stopped);
        if(not write)
        {
          CHECK(r.f.reg("r0") == 0);
        }
        CHECK(r.host(cfsr) == 0);
        CHECK(r.host(itm_ter) == 0x0F);
        CHECK(r.host(itm_tcr) == 0x0105);
        CHECK(r.warnings() == 0);
        CHECK(r.hits() == 0);
      }
    }
  }
}

TEST_CASE(
    "an unprivileged access to the ITM permits reads of every register, a write to a stimulus "
    "port and a trace enable, and ignores a write to TPR, TCR and LAR, DDI0403E C1.7.1")
{
  for(auto const* const v : all_cores)
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    r.enable_busfault();
    r.host_write(itm_ter, 0x0F);
    r.host_write(itm_tcr, 0x0105);
    std::vector<address> readable{itm_stim0, itm_stim31, itm_ter,  itm_tpr,
                                  itm_tcr,   itm_lsr,    itm_pidr0};
    if(v->v8m)
    {
      for(auto const at : {itm_atready, itm_atvalid, itm_itctrl, itm_devarch, itm_devtype})
      {
        readable.push_back(at);
      }
    }
    for(auto const at : readable)
    {
      CAPTURE(at);
      check_completed(r.load(at, who::unprivileged));
    }
    check_completed(r.store(itm_stim0, 0x41, who::unprivileged));
    check_completed(r.store(itm_ter, 0xFFFF, who::unprivileged));
    CHECK(r.host(itm_ter) == 0xFFFF);
    check_completed(r.store(itm_tpr, 0xF, who::unprivileged));
    CHECK(r.host(itm_tpr) == 0);
    check_completed(r.store(itm_tcr, 0x1, who::unprivileged));
    CHECK(r.host(itm_tcr) == 0x0105);
    check_completed(r.store(itm_lar, 0xC5AC'CE55, who::unprivileged));
    check_completed(r.store(itm_stim0, 0, who::privileged));
    CHECK(r.host(cfsr) == 0);
  }
}

TEST_CASE(
    "on a Cortex-M33 an unprivileged write to INT_ATREADY, INT_ATVALID and ITM_ITCTRL is "
    "ignored, the M33 TRM Table 10-1 note discards an invalid user mode write")
{
  for(auto const* const v : {&cm33, &cm33tz})
  {
    for(auto const at : {itm_atready, itm_atvalid, itm_itctrl})
    {
      CAPTURE(name_of(*v));
      CAPTURE(at);
      rig r{*v};
      r.enable_busfault();
      auto const before = r.host(at);
      check_completed(r.store(at, 1, who::unprivileged));
      CHECK(r.host(at) == before);
      CHECK(r.host(cfsr) == 0);
    }
  }
}

TEST_CASE("ITM_TPR.PRIVMASK blocks an unprivileged write to the trace enables of its ports")
{
  for(auto const* const v : all_cores)
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    r.host_write(itm_ter, 0x0F);
    r.host_write(itm_tpr, 0x1);
    check_completed(r.store(itm_ter, 0xFFFF, who::unprivileged));
    CHECK(r.host(itm_ter) == 0xFF0F);
    r.host_write(itm_tpr, 0xF);
    r.host_write(itm_ter, 0);
    check_completed(r.store(itm_ter, 0xFFFF'FFFF, who::unprivileged));
    CHECK(r.host(itm_ter) == 0);
  }
}

TEST_CASE("an unprivileged write to STIR pends the interrupt with CCR.USERSETMPEND, else faults")
{
  for(auto const* const v : all_cores)
  {
    for(auto const allowed : {true, false})
    {
      CAPTURE(name_of(*v));
      CAPTURE(allowed);
      rig r{*v};
      r.enable_busfault();
      r.host_write(ccr, r.host(ccr) | (allowed ? usersetmpend : 0u));
      r.f.set("primask", 1);
      auto const stopped = r.store(stir, 0, who::unprivileged);
      if(allowed)
      {
        check_completed(stopped);
        CHECK(r.f.module->is_pending(16));
        check_precise_fault(r, r.load(0xE000'ED00, who::unprivileged), 0xE000'ED00);
        check_precise_fault(r, r.store(0xE000'E400, 1, who::unprivileged), 0xE000'E400);
      }
      else
      {
        check_precise_fault(r, stopped, stir);
        CHECK_FALSE(r.f.module->is_pending(16));
        check_precise_fault(r, r.load(stir, who::unprivileged), stir);
      }
    }
  }
}

TEST_CASE(
    "an unprivileged write to STIR_NS of a core without TrustZone takes the BusFault with "
    "USERSETMPEND 0 and 1 while STIR takes it with 1, measured on an STM32U575 with TZEN 0")
{
  for(auto const usersetmpend_bit : {false, true})
  {
    CAPTURE(usersetmpend_bit);
    rig r{cm33};
    r.enable_busfault();
    r.host_write(ccr, usersetmpend_bit ? r.host(ccr) | usersetmpend : r.host(ccr) & ~usersetmpend);
    r.f.set("primask", 1);
    check_precise_fault(r, r.store(stir_ns, 0, who::unprivileged), stir_ns);
    CHECK_FALSE(r.f.module->is_pending(16));
    auto const stopped = r.store(stir, 0, who::unprivileged);
    if(usersetmpend_bit)
    {
      check_completed(stopped);
      CHECK(r.f.module->is_pending(16));
    }
    else
    {
      check_precise_fault(r, stopped, stir);
    }
  }
}

TEST_CASE(
    "the SCS_NS alias is not mapped on a core without TrustZone, so no write sets its "
    "CCR.USERSETMPEND and STIR_NS stays refused to unprivileged code, inferred")
{
  rig r{cm33};
  r.enable_busfault();
  CHECK_FALSE(r.f.target->mem().write(ccr_ns, 4, usersetmpend).has_value());
  CHECK_FALSE(r.f.target->mem().read(ccr_ns, 4).has_value());
  check_precise_fault(r, r.store(stir_ns, 0, who::unprivileged), stir_ns);
}

TEST_CASE(
    "an unprivileged write to STIR takes CCR.USERSETMPEND of the bank of the access's security "
    "state, the Non-secure alias from Secure state reads the Non-secure bank, DDI0553B B8.2")
{
  for(auto const secure_bank : {true, false})
  {
    for(auto const nonsecure : {false, true})
    {
      for(auto const at : {stir, stir_ns})
      {
        CAPTURE(secure_bank);
        CAPTURE(nonsecure);
        CAPTURE(at);
        rig r{cm33tz};
        r.enable_busfault();
        r.host_write(ccr, secure_bank ? r.host(ccr) | usersetmpend : r.host(ccr) & ~usersetmpend);
        r.host_write(
            ccr_ns, secure_bank ? r.host(ccr_ns) & ~usersetmpend : r.host(ccr_ns) | usersetmpend);
        r.nonsecure_state  = nonsecure;
        auto const allowed = nonsecure ? (at == stir_ns or not secure_bank)
                                       : (at == stir ? secure_bank : not secure_bank);
        auto const stopped = r.store(at, 0, who::unprivileged);
        if(allowed)
        {
          check_completed(stopped);
        }
        else
        {
          check_bus_fault(stopped, at);
        }
      }
    }
  }
}

TEST_CASE(
    "an unprivileged Non-secure access to the external PPB takes a precise BusFault with no "
    "warning and no unmodelled hit, the IDAU exempts the block, DDI0403E B3.1")
{
  for(auto const& one : std::vector<row>{
          {"TPIU_SPPR",     tpiu_sppr  },
          {"ETM",           0xE004'1000},
          {"CPU ROM table", 0xE00F'F000}
  })
  {
    for(auto const write : {false, true})
    {
      CAPTURE(one.title);
      CAPTURE(write);
      rig r{cm33tz};
      r.enable_busfault();
      r.host_write(demcr, trcena);
      r.nonsecure_state = true;
      auto const before = r.host(tpiu_sppr);
      auto const stopped =
          write ? r.store(one.at, 3, who::unprivileged) : r.load(one.at, who::unprivileged);
      check_bus_fault(stopped, one.at);
      CHECK(r.host(tpiu_sppr) == before);
      CHECK(r.warnings() == 0);
      CHECK(r.hits() == 0);
    }
  }
}

TEST_CASE(
    "an unprivileged read and write to any external PPB block takes a precise BusFault with no "
    "warning, no unmodelled hit and no ModelError, whatever the register, DDI0403E B3.1")
{
  std::vector<row> const rows{
      {"TPIU_SSPSR",       tpiu        },
      {"TPIU_SPPR",        tpiu_sppr   },
      {"TPIU_PSCR",        tpiu + 0x308},
      {"TPIU_ITCTRL",      tpiu + 0xF00},
      {"TPIU_LAR",         tpiu + 0xFB0},
      {"TPIU_LSR",         tpiu + 0xFB4},
      {"TPIU_CIDR0",       tpiu + 0xFF0},
      {"TPIU unlisted",    tpiu + 0x800},
      {"ETM",              0xE004'1000 },
      {"ETM ID",           0xE004'1FD0 },
      {"CTI",              0xE004'2000 },
      {"CTI ID",           0xE004'2FF0 },
      {"MCU ROM table",    0xE00F'E000 },
      {"CPU ROM table",    0xE00F'F000 },
      {"CPU ROM table ID", 0xE00F'FFF0 },
  };
  for(auto const* const v : all_cores)
  {
    for(auto const strict : {false, true})
    {
      for(auto const& one : rows)
      {
        for(auto const write : {false, true})
        {
          CAPTURE(name_of(*v));
          CAPTURE(strict);
          CAPTURE(one.title);
          CAPTURE(write);
          rig r{*v, strict};
          r.enable_busfault();
          r.host_write(demcr, trcena);
          auto const before = r.host(tpiu_sppr);
          auto const stopped =
              write ? r.store(one.at, 3, who::unprivileged) : r.load(one.at, who::unprivileged);
          check_precise_fault(r, stopped, one.at);
          if(not write)
          {
            CHECK(r.f.reg("r0") == sentinel);
          }
          CHECK(r.host(tpiu_sppr) == before);
          CHECK(r.warnings() == 0);
          CHECK(r.hits() == 0);
        }
      }
    }
  }
}

TEST_CASE(
    "a byte and a halfword unprivileged access to an external PPB block take a precise BusFault")
{
  for(auto const* const v : all_cores)
  {
    for(auto const at : {tpiu_sppr, tpiu + 0xFF0, address{0xE004'1004}, address{0xE00F'F002}})
    {
      for(auto const insn : {ldrh_r0_r3, ldrb_r0_r3, strh_r1_r3, strb_r1_r3})
      {
        CAPTURE(name_of(*v));
        CAPTURE(at);
        CAPTURE(insn);
        rig r{*v};
        r.enable_busfault();
        auto const stopped = r.access(insn, at, 1, who::unprivileged);
        check_precise_fault(r, stopped, at);
        CHECK(r.warnings() == 0);
      }
    }
  }
}

TEST_CASE(
    "an unprivileged external PPB access enters the BusFault handler, or the HardFault handler "
    "with BusFault disabled, with CFSR and BFAR set, B8.2 RRTKK")
{
  for(auto const* const v : {&cm33_handlers, &cm4_handlers})
  {
    for(auto const at :
        {tpiu_sppr, address{0xE004'1000}, address{0xE004'2000}, address{0xE00F'F000}})
    {
      for(auto const write : {false, true})
      {
        for(auto const enabled : {true, false})
        {
          CAPTURE(name_of(*v));
          CAPTURE(at);
          CAPTURE(write);
          CAPTURE(enabled);
          rig r{*v, false, true};
          if(enabled)
          {
            r.enable_busfault();
          }
          auto const stopped =
              write ? r.store(at, 3, who::unprivileged) : r.load(at, who::unprivileged);
          REQUIRE(stopped.reason == stop_reason::user);
          auto const log = r.handler_log();
          REQUIRE(log.size() == 5);
          CHECK(log[0] == (enabled ? 0xC30u : 0xC10u));
          CHECK(log[1] == precise_bfar);
          CHECK(log[2] == at);
          CHECK(log[3] == (enabled ? 0u : hfsr_forced));
          CHECK((r.f.reg("xpsr") & 0x1ff) == (enabled ? 5u : 3u));
          CHECK(r.warnings() == 0);
          CHECK(r.hits() == 0);
        }
      }
    }
  }
}

TEST_CASE(
    "CCR.BFHFNMIGN with FAULTMASK set skips an unprivileged external PPB access and records it")
{
  for(auto const* const v : all_cores)
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    r.enable_busfault();
    r.host_write(ccr, r.host(ccr) | bfhfnmign);
    r.f.set("faultmask", 1);
    auto const stopped = r.load(tpiu_sppr, who::unprivileged);
    check_completed(stopped);
    CHECK(r.f.reg("r0") == sentinel);
    CHECK((r.host(cfsr) & precise_bfar) == precise_bfar);
    CHECK(r.host(bfar) == tpiu_sppr);
  }
}

TEST_CASE(
    "a privileged access to the external PPB is served as before, and an unprivileged access "
    "outside the PPB is unchanged")
{
  for(auto const* const v : all_cores)
  {
    CAPTURE(name_of(*v));
    {
      rig r{*v};
      r.enable_busfault();
      r.host_write(demcr, trcena);
      check_completed(r.load(tpiu_sppr, who::privileged));
      CHECK(r.f.reg("r0") == 0x01);
      check_completed(r.store(tpiu_sppr, 0x2, who::privileged));
      CHECK(r.host(tpiu_sppr) == 0x2);
      CHECK(r.warnings() == 0);
      check_completed(r.load(0xE004'1000, who::privileged));
      CHECK(r.f.reg("r0") == 0);
      CHECK(r.warnings() == 1);
      CHECK(r.hits() == 1);
      CHECK(r.host(cfsr) == 0);
    }
    {
      rig r{*v};
      r.enable_busfault();
      constexpr address sram = 0x2008'1000;
      r.host_write(sram, 0x1234'5678);
      check_completed(r.load(sram, who::unprivileged));
      CHECK(r.f.reg("r0") == 0x1234'5678);
      check_completed(r.store(sram, 0x9, who::unprivileged));
      CHECK(r.host(sram) == 0x9);
      CHECK(r.host(cfsr) == 0);
    }
  }
}

TEST_CASE(
    "under strict_peripherals a privileged access to an unserved external PPB register raises "
    "ModelError and the unprivileged one takes the BusFault instead")
{
  rig strict{cm33, true};
  strict.enable_busfault();
  CHECK_THROWS_AS(std::ignore = strict.load(0xE004'1000, who::privileged), popcorn::model_error);
  check_precise_fault(strict, strict.load(0xE004'1000, who::unprivileged), 0xE004'1000);
}

TEST_CASE("an unprivileged access to a gap of the external PPB takes a precise BusFault")
{
  for(auto const* const v : all_cores)
  {
    CAPTURE(name_of(*v));
    rig r{*v};
    r.enable_busfault();
    check_precise_fault(r, r.load(0xE004'3000, who::unprivileged), 0xE004'3000);
    check_precise_fault(r, r.store(0xE004'3000, 1, who::unprivileged), 0xE004'3000);
  }
}
