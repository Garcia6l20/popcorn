#include "arch_fixture.hpp"

#include "../support/it_block.hpp"

#include "cortex_m.hpp"
#include "state.hpp"

#include <popcorn/arch/armv8m/armv8m.hpp>
#include <popcorn/core/clock.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/intercept.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>

#include <doctest/doctest.h>

#include <reflex/serde/bson.hpp>

#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace arch   = popcorn::arch;
namespace armv8m = popcorn::arch::armv8m;
using arch::call_arg;
using arch::float_abi;
using arch::value_kind;
using popcorn::address;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::arch_fixture;
using popcorn::testing::m33;
using popcorn::testing::m33_with;
using popcorn::testing::sym;
using popcorn::testing::words_at;

struct core_variant
{
  std::string_view cpu;
  std::string_view revision;
  bool             fpu;
  bool             fpu_double;
  std::string_view suffix;
};

constexpr std::uint32_t psp_marker = 0x5059'0000;

constexpr core_variant cm4{"CM4", "r0p1", true, false, "_m4"};
constexpr core_variant cm7{"CM7", "r1p2", true, true, "_m7"};
constexpr core_variant cm3{"CM3", "r2p1", false, false, "_m3"};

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

auto name_of(std::string_view firmware, core_variant const& v) -> std::string
{
  return std::string{firmware} + std::string{v.suffix};
}

auto booted(std::string_view firmware, core_variant const& v, core::machine_options options = {})
    -> arch_fixture
{
  arch_fixture f{description(v), name_of(firmware, v), std::move(options)};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  return f;
}

auto run_to(arch_fixture const& f, address entry) -> popcorn::stop
{
  f.set("pc", entry);
  return f.run_to_stop();
}

auto log_of(arch_fixture const& f, std::string_view firmware) -> std::vector<std::uint32_t>
{
  return words_at(*f.target, sym(firmware, "log_buf"), f.word(sym(firmware, "log_len")));
}

auto saved_special(arch_fixture const& f) -> armv8m::special_registers
{
  std::vector<std::byte> bytes;
  f.module->save(bytes);
  return reflex::serde::bson::deserializer{bytes}.load<armv8m::state>().special;
}

auto register_values(arch_fixture const& f) -> std::vector<std::uint64_t>
{
  std::vector<std::uint64_t> out;
  for(auto const& reg : f.module->registers())
  {
    out.push_back(f.reg(reg.name));
  }
  return out;
}

auto exceptions_log(core_variant const* v) -> std::vector<std::uint32_t>
{
  auto const firmware = v == nullptr ? std::string{"exceptions"} : name_of("exceptions", *v);
  auto desc = v == nullptr ? m33_with([](popcorn::part_description& d) { d.core.num_irqs = 20; })
                           : description(*v);
  arch_fixture f{std::move(desc), firmware, {}};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto const hook =
      f.target->add_intercept(sym(firmware, "it_irq_label"), [](core::intercept_call const& c) {
        std::ignore = c.target().mem().write(0xE000'E200, 4, 1u << 10);
        return core::intercept_result::proceed();
      });
  REQUIRE(run_to(f, sym(firmware, "exceptions_run")).reason == stop_reason::user);
  CHECK_FALSE(f.module->pending());
  auto log = log_of(f, firmware);
  auto top = sym(firmware, "psp_stack_top");
  for(auto& word : log)
  {
    if(word == top - 0x20)
    {
      word = psp_marker;
    }
  }
  return log;
}
}

TEST_CASE("CM4 opens a Thumb engine on the M4 model without MCLASS, CPUIDs by part and revision")
{
  auto const made = armv8m::factory()(description(cm4).core);
  CHECK(
      made->engine()
      == arch::engine_spec{
          .arch = UC_ARCH_ARM, .mode = UC_MODE_THUMB, .cpu_model = UC_CPU_ARM_CORTEX_M4});
  for(auto const& [v, cpuid] : {
          std::pair{cm4, 0x410F'C241u},
          std::pair{cm7, 0x411F'C272u},
          std::pair{cm3, 0x412F'C231u}
  })
  {
    CAPTURE(v.cpu);
    auto f = booted("exceptions", v);
    CHECK(f.target->mem().read(0xE000'ED00, 4) == cpuid);
  }
}

TEST_CASE("ID_PFR1 reads 0x200 on M4, M7 and M3, which have no TrustZone")
{
  for(auto const& v : {cm4, cm7, cm3})
  {
    CAPTURE(v.cpu);
    auto f = booted("exceptions", v);
    CHECK(f.target->mem().read(0xE000'ED44, 4) == 0x0000'0200u);
  }
}

TEST_CASE("the exception firmware logs the same sequence on M4 and M7, and without FP on M3")
{
  auto const reference = exceptions_log(nullptr);
  REQUIRE(reference.size() == 38);
  REQUIRE(std::ranges::count(reference, psp_marker) == 1);
  CHECK(exceptions_log(&cm4) == reference);
  CHECK(exceptions_log(&cm7) == reference);
  auto without_fp = reference;
  std::erase_if(without_fp, [](std::uint32_t word) { return (word & 0xF00u) == 0x700u; });
  CHECK(exceptions_log(&cm3) == without_fp);
}

TEST_CASE("M4 and M3 entry stacks the frame and return restores every register, PSP included")
{
  struct probe_case
  {
    std::string_view entry;
    std::uint32_t    lr;
    std::uint32_t    frame;
    bool             process;
    std::uint32_t    control;
    bool             fp;
  };
  std::vector<probe_case> const cases{
      {"regs_thread_msp",        0xFFFFFFF9, 0x20, false, 0, false},
      {"regs_thread_msp_fp",     0xFFFFFFE9, 0x68, false, 0, true },
      {"regs_thread_psp",        0xFFFFFFFD, 0x20, true,  0, false},
      {"regs_thread_psp_fp",     0xFFFFFFED, 0x68, true,  0, true },
      {"regs_nested",            0xFFFFFFF1, 0x20, false, 0, false},
      {"regs_nested_fp",         0xFFFFFFE1, 0x68, false, 0, true },
      {"regs_thread_psp_unpriv", 0xFFFFFFFD, 0x20, true,  1, false},
      {"regs_misaligned",        0xFFFFFFF9, 0x24, false, 0, false},
  };
  for(auto const& v : {cm4, cm3})
    for(auto const& probe : cases)
    {
      if(probe.fp and not v.fpu)
      {
        continue;
      }
      CAPTURE(v.cpu);
      CAPTURE(probe.entry);
      auto const firmware = name_of("exceptions", v);
      auto       f        = booted("exceptions", v);
      REQUIRE(run_to(f, sym(firmware, "probe_setup")).reason == stop_reason::user);
      REQUIRE(run_to(f, sym(firmware, probe.entry)).reason == stop_reason::user);
      auto const before  = register_values(f);
      auto const special = saved_special(f);
      auto const control = f.reg("control");
      auto const xpsr    = f.reg("xpsr");
      auto const used    = probe.process ? special.psp : special.msp;
      REQUIRE(f.target->mem().write(0xE000'E200, 4, 1u << 11));
      REQUIRE(f.run_to_stop().reason == stop_reason::user);
      CHECK(f.reg("lr") == probe.lr);
      CHECK(f.reg("control") == probe.control);
      auto const inside = saved_special(f);
      auto const frame  = probe.process ? inside.psp : inside.msp;
      CHECK(frame == used - probe.frame);
      auto const words = words_at(*f.target, frame, probe.frame / 4);
      CHECK(words[6] == before[14]);
      CHECK((words[7] & ~0x200u) == xpsr);
      CHECK((words[7] & (1u << 20)) == 0);
      REQUIRE(f.run_to_stop().reason == stop_reason::user);
      auto after = register_values(f);
      CHECK(after[14] == before[14] + 2);
      after[14] = before[14];
      if(not probe.fp)
      {
        after.resize(23);
      }
      auto const expected =
          probe.fp ? before : std::vector<std::uint64_t>(before.begin(), before.begin() + 23);
      CHECK(after == expected);
      CHECK(f.reg("control") == control);
      CHECK(saved_special(f) == special);
      if(probe.process)
      {
        CHECK(f.reg("psp") == special.psp);
        CHECK(f.reg("sp") == special.psp);
      }
    }
}

TEST_CASE("M4 with CCR.STKALIGN clear stacks at SP - 0x20 without the alignment bit")
{
  auto       f        = booted("exceptions", cm4);
  auto const firmware = name_of("exceptions", cm4);
  REQUIRE(run_to(f, sym(firmware, "probe_setup")).reason == stop_reason::user);
  REQUIRE(f.target->mem().read(0xE000'ED14, 4) == 0x200u);
  REQUIRE(f.target->mem().write(0xE000'ED14, 4, 0));
  REQUIRE(run_to(f, sym(firmware, "regs_misaligned")).reason == stop_reason::user);
  auto const s = saved_special(f).msp;
  REQUIRE(s % 8 == 4);
  REQUIRE(f.target->mem().write(0xE000'E200, 4, 1u << 11));
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto const frame = saved_special(f).msp;
  CHECK(frame == s - 0x20);
  CHECK((words_at(*f.target, frame, 8)[7] & 0x200u) == 0);
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  CHECK(saved_special(f).msp == s);
}

TEST_CASE("M4 faults enter their handlers, and a Thread return to the reset LR is a MemManage")
{
  auto const firmware = name_of("faults", cm4);
  struct row
  {
    std::string_view entry;
    std::uint32_t    code;
    std::uint32_t    cfsr;
    std::uint32_t    hfsr;
  };
  std::vector<row> const rows{
      {"udf",                0xC40, 0x00010000, 0         },
      {"udf_forced",         0xC10, 0x00010000, 0x40000000},
      {"unmapped_read",      0xC30, 0x00008200, 0         },
      {"unmapped_write",     0xC30, 0x00008200, 0         },
      {"unmapped_fetch",     0xC30, 0x00000100, 0         },
      {"flash_write",        0xC30, 0x00008200, 0         },
      {"return_to_reset_lr", 0xC20, 0x00000001, 0         },
  };
  core::machine_options enter;
  enter.faults = arch::fault_policy::enter_handler;
  for(auto const& one : rows)
  {
    CAPTURE(one.entry);
    auto f = booted("faults", cm4, enter);
    REQUIRE(run_to(f, sym(firmware, "faults_setup")).reason == stop_reason::user);
    REQUIRE(run_to(f, sym(firmware, one.entry)).reason == stop_reason::user);
    auto const log = log_of(f, firmware);
    REQUIRE(log.size() == 5);
    CHECK(log[0] == one.code);
    CHECK(log[1] == one.cfsr);
    CHECK(log[3] == one.hfsr);
  }
  auto f = booted("faults", cm4);
  REQUIRE(run_to(f, sym(firmware, "faults_setup")).reason == stop_reason::user);
  auto const stopped = run_to(f, sym(firmware, "return_to_reset_lr"));
  REQUIRE(stopped.reason == stop_reason::fault);
  CHECK(stopped.fault->kind == popcorn::fault_kind::mem_manage);
  CHECK(stopped.fault->status == 0x00000001);
}

TEST_CASE(
    "M4 clears the active bit of the returning IPSR, so a HardFault return with a forged IPSR "
    "leaves HardFault active, DDI0403E ExceptionReturn")
{
  auto const            firmware = name_of("faults", cm4);
  core::machine_options enter;
  enter.faults = arch::fault_policy::enter_handler;
  auto f       = booted("faults", cm4, enter);
  REQUIRE(run_to(f, sym(firmware, "faults_setup")).reason == stop_reason::user);
  REQUIRE(run_to(f, sym(firmware, "udf_forced")).reason == stop_reason::user);
  REQUIRE((f.reg("xpsr") & 0x1ff) == armv8m::exc_hardfault);
  REQUIRE(f.module->is_active(armv8m::exc_hardfault));
  auto const             stacked_pc = sym(firmware, "udf_forced_at") & ~address{1};
  auto const             sp         = f.reg("sp");
  std::optional<address> slot;
  for(address at = sp; at < sp + 80 and not slot; at += 4)
  {
    auto const word = f.target->mem().read(at, 4);
    if(word and *word == stacked_pc)
    {
      slot = at;
    }
  }
  REQUIRE(slot.has_value());
  REQUIRE(f.target->mem().write(*slot, 4, sym(firmware, "faults_setup") | 1u));
  f.set("xpsr", (f.reg("xpsr") & ~std::uint64_t{0x1ff}) | (16 + 11));
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  CHECK((f.reg("xpsr") & 0x1ff) == 0);
  CHECK(f.module->is_active(armv8m::exc_hardfault));
}

TEST_CASE(
    "a handler setting FAULTMASK keeps it past a HardFault return on v8-M and loses it on v7-M, "
    "and every core loses it past a configurable fault return, DDI0553B DeActivate")
{
  struct row
  {
    bool             v8;
    std::string_view entry;
    std::uint32_t    faultmask;
  };
  core::machine_options enter;
  enter.faults = arch::fault_policy::enter_handler;
  for(auto const& one : {
          row{false, "udf_forced", 0},
          row{false, "udf",        0},
          row{true,  "udf_forced", 1},
          row{true,  "udf",        0},
  })
  {
    CAPTURE(one.v8);
    CAPTURE(one.entry);
    auto const   suffix = one.v8 ? std::string_view{} : cm4.suffix;
    auto const   name   = std::string{"faults"} + std::string{suffix};
    arch_fixture f{one.v8 ? m33() : description(cm4), name, enter};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    REQUIRE(run_to(f, sym(name, "faults_setup")).reason == stop_reason::user);
    REQUIRE(run_to(f, sym(name, one.entry)).reason == stop_reason::user);
    auto const             stacked_pc = sym(name, std::string{one.entry} + "_at") & ~address{1};
    auto const             sp         = f.reg("sp");
    std::optional<address> slot;
    for(address at = sp; at < sp + 80 and not slot; at += 4)
    {
      auto const word = f.target->mem().read(at, 4);
      if(word and *word == stacked_pc)
      {
        slot = at;
      }
    }
    REQUIRE(slot.has_value());
    REQUIRE(f.target->mem().write(*slot, 4, sym(name, "faults_setup") | 1u));
    f.set("faultmask", 1);
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    CHECK((f.reg("xpsr") & 0x1ff) == 0);
    CHECK(f.reg("faultmask") == one.faultmask);
  }
}

TEST_CASE(
    "model differs from silicon: a FAULTMASK write at execution priority -1 or higher takes "
    "effect, silicon ignores it, measured on an STM32U575ZITxQ for a HardFault handler, and a "
    "configurable fault handler takes it")
{
  enum class where
  {
    hardfault,
    nmi,
    usagefault,
  };
  struct row
  {
    bool             v8;
    where            handler;
    std::string_view write;
    bool             debugger_set;
    std::uint32_t    inside;
    std::uint32_t    after;
    std::string_view silicon;
  };
  core::machine_options enter;
  enter.faults = arch::fault_policy::enter_handler;
  for(auto const& one : {
          row{true,  where::hardfault,  "mask_cpsid",  false, 1, 1,
              "silicon reads 0 inside, measured on an STM32U575ZITxQ"                                 },
          row{true,  where::hardfault,  "mask_msr",    false, 1, 1, "silicon reads 0 inside, DDI0553B"},
          row{true,  where::nmi,        "mask_cpsid",  false, 1, 1, "silicon reads 0 inside, DDI0553B"},
          row{true,  where::nmi,        "mask_msr",    false, 1, 1, "silicon reads 0 inside, DDI0553B"},
          row{true,  where::usagefault, "mask_cpsid",  false, 1, 0,
              "silicon reads 1 inside and 0 after the return, measured on an STM32U575ZITxQ"          },
          row{true,  where::usagefault, "mask_msr",    false, 1, 0,
              "silicon reads 1 inside and 0 after the return, DDI0553B"                               },
          row{true,  where::hardfault,  "mask_common", true,  1, 1,
              "silicon reads 1 inside and 1 after the return, measured on an STM32U575ZITxQ"          },
          row{false, where::hardfault,  "mask_cpsid",  false, 1, 0,
              "silicon reads 0 inside, DDI0403E"                                                      },
          row{false, where::hardfault,  "mask_msr",    false, 1, 0, "silicon reads 0 inside, DDI0403E"},
          row{false, where::nmi,        "mask_cpsid",  false, 1, 1, "silicon reads 0 inside, DDI0403E"},
          row{false, where::nmi,        "mask_msr",    false, 1, 1, "silicon reads 0 inside, DDI0403E"},
          row{false, where::usagefault, "mask_cpsid",  false, 1, 0,
              "silicon reads 1 inside and 0 after the return, DDI0403E"                               },
          row{false, where::usagefault, "mask_msr",    false, 1, 0,
              "silicon reads 1 inside and 0 after the return, DDI0403E"                               },
          row{false, where::hardfault,  "mask_common", true,  1, 0,
              "silicon reads 1 inside and 0 after the return, DDI0403E"                               },
  })
  {
    CAPTURE(one.v8);
    CAPTURE(static_cast<int>(one.handler));
    CAPTURE(one.write);
    CAPTURE(one.debugger_set);
    INFO(one.silicon);
    auto const   suffix = one.v8 ? std::string_view{} : cm4.suffix;
    auto const   name   = std::string{"faults"} + std::string{suffix};
    arch_fixture f{one.v8 ? m33() : description(cm4), name, enter};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    REQUIRE(run_to(f, sym(name, "faults_setup")).reason == stop_reason::user);
    auto const vtor = f.word(0xE000'ED08);
    auto const slot = static_cast<address>(
        vtor
        + 4
              * (one.handler == where::nmi         ? 2u
                 : one.handler == where::hardfault ? 3u
                                                   : 6u));
    REQUIRE(f.target->mem().write(slot, 4, sym(name, one.write) | 1u));
    std::optional<core::intercept_handle> hook;
    if(one.debugger_set)
    {
      hook =
          f.target->add_intercept(sym(name, "mask_common"), [](core::intercept_call const& call) {
            auto regs = call.target().regs();
            regs.write(*regs.find("faultmask"), 1);
            return core::intercept_result::proceed();
          });
    }
    auto const entry   = one.handler == where::nmi       ? "mask_nmi_run"
                       : one.handler == where::hardfault ? "udf_forced"
                                                         : "udf";
    auto const stopped = run_to(f, sym(name, entry));
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(f.word(sym(name, "mask_inside")) == one.inside);
    CHECK(f.word(sym(name, "mask_after")) == one.after);
    CHECK(f.reg("faultmask") == one.after);
  }
}

TEST_CASE(
    "M4 takes a precise BusFault on an unprivileged PPB access and lets an unprivileged ITM_TER "
    "read through, DDI0403E B3.1.1 and C1.7")
{
  auto const            firmware = name_of("faults", cm4);
  core::machine_options enter;
  enter.faults = arch::fault_policy::enter_handler;
  struct row
  {
    std::uint16_t instruction;
    address       at;
    bool          faults;
  };
  for(auto const& one : {
          row{0x6818, 0xE000'ED00, true },
          row{0x6019, 0xE000'E400, true },
          row{0x6818, 0xE000'0E00, false},
  })
  {
    CAPTURE(one.at);
    auto f = booted("faults", cm4, enter);
    REQUIRE(run_to(f, sym(firmware, "faults_setup")).reason == stop_reason::user);
    REQUIRE(f.target->mem().write(0xE000'ED24, 4, 1u << 17));
    REQUIRE(f.target->mem().write(0x2008'0000, 2, one.instruction));
    REQUIRE(f.target->mem().write(0x2008'0002, 2, 0xbe01));
    f.set("r1", 0xff);
    f.set("r3", one.at);
    f.set("control", 1);
    f.set("pc", 0x2008'0001);
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    auto const log = log_of(f, firmware);
    CHECK((log.size() == 5) == one.faults);
    if(one.faults)
    {
      CHECK(log[0] == 0xC30);
      CHECK(log[1] == 0x00008200);
      CHECK(log[2] == one.at);
    }
  }
}

TEST_CASE("M4 runs the SVC and PendSV logs, and SysTick ticks 1000 times a virtual second")
{
  auto const svc = name_of("svc", cm4);
  struct row
  {
    std::string_view           entry;
    std::vector<std::uint32_t> expected;
  };
  std::vector<row> const rows{
      {"svc_basic",        {0x805, 0x8FF}       },
      {"svc_handler_mode", {0x300, 0x807, 0x301}},
      {"pendsv_basic",     {0xE00, 0xE14, 0xE01}},
      {"pendsv_tail",      {0xE11, 0xE14, 0xE02}},
      {"nmi_run",          {0xE1D, 0xE04}       },
      {"stir_run",         {0xE13, 0xE05}       },
  };
  for(auto const& one : rows)
  {
    CAPTURE(one.entry);
    auto f = booted("svc", cm4);
    REQUIRE(run_to(f, sym(svc, "svc_setup")).reason == stop_reason::user);
    REQUIRE(run_to(f, sym(svc, one.entry)).reason == stop_reason::user);
    CHECK(log_of(f, svc) == one.expected);
  }
  {
    auto f = booted("svc", cm4);
    REQUIRE(run_to(f, sym(svc, "svc_setup")).reason == stop_reason::user);
    REQUIRE(run_to(f, sym(svc, "switch_run")).reason == stop_reason::user);
    CHECK(log_of(f, svc).size() == 10);
    CHECK(f.word(sym(svc, "b_fp_seen")) == 0x44000000);
  }

  auto const timers = name_of("timers", cm4);
  auto       f      = booted("timers", cm4);
  REQUIRE(run_to(f, sym(timers, "timers_setup")).reason == stop_reason::user);
  auto const stopped = run_to(f, sym(timers, "tick_phase"));
  REQUIRE(stopped.reason == stop_reason::user);
  auto const  e      = stopped.instructions.value - (3999 - f.reg("r0") + 1);
  auto const  target = e + 1000 * 4000 + 2000;
  auto const& clock  = f.target->virtual_clock();
  auto const  at     = vtime{clock.time().ps + (target - clock.now().value) * 250'000};
  auto const  result = f.run(
      {.max_instructions = icount{400'000'000},
       .wall_budget      = std::chrono::seconds{60},
       .until_time       = at});
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == stop_reason::time);
  CHECK(f.word(sym(timers, "ticks")) == 1000);
}

TEST_CASE("M4 calls follow AAPCS-VFP")
{
  auto const abi  = name_of("abi", cm4);
  auto       f    = booted("abi", cm4);
  auto const call = [&](std::string_view name, std::vector<call_arg> args, value_kind returns) {
    arch::call_frame one{
        .entry           = sym(abi, name),
        .args            = std::move(args),
        .returns         = returns,
        .abi             = float_abi::hard_double,
        .return_sentinel = 0x3000'0000};
    auto const r = f.target->call(one, icount{1'000'000});
    REQUIRE(r.stopped.reason == stop_reason::returned);
    return r.value;
  };
  auto const f32 = [](float v) {
    return call_arg{.kind = value_kind::f32, .bits = std::bit_cast<std::uint32_t>(v)};
  };
  auto const f64 = [](double v) {
    return call_arg{.kind = value_kind::f64, .bits = std::bit_cast<std::uint64_t>(v)};
  };
  auto const i32 = [](std::int32_t v) {
    return call_arg{.kind = value_kind::i32, .bits = static_cast<std::uint32_t>(v)};
  };
  auto const i64 = [](std::int64_t v) {
    return call_arg{.kind = value_kind::i64, .bits = static_cast<std::uint64_t>(v)};
  };
  CHECK(call("add", {i32(2), i32(3)}, value_kind::i32) == 5);
  CHECK(call("fadd", {f32(1.5f), f32(2.25f)}, value_kind::f32) == 0x40700000);
  CHECK(call("dmul", {f64(1.5), f64(-2.0)}, value_kind::f64) == 0xC008000000000000);
  CHECK(call("backfill", {f32(1.0f), f64(2.0), f32(3.0f)}, value_kind::f32) == 0x42F60000);
  CHECK(
      call("mixed", {i32(1), f64(2.0), i32(3), f32(4.0f), i64(5)}, value_kind::f64)
      == std::bit_cast<std::uint64_t>(54321.0));
}

TEST_CASE("the M4 MPU is PMSAv7: RBAR with VALID selects the region")
{
  auto f = booted("exceptions", cm4);
  REQUIRE(f.target->mem().write(0xE000'ED9C, 4, 0x2000'1013));
  CHECK(f.target->mem().read(0xE000'ED98, 4) == 3u);
  CHECK(f.target->mem().read(0xE000'ED9C, 4) == 0x2000'1003u);
  REQUIRE(f.target->mem().write(0xE000'EDA0, 4, 0x0306'0027));
  CHECK(f.target->mem().read(0xE000'EDA8, 4) == 0x0306'0027u);
  CHECK(f.target->mem().read(0xE000'EDC0, 4) == 0u);
}

TEST_CASE("on M33 a serialized snapshot carries MSPLIM and PSPLIM")
{
  arch_fixture f{m33(), "exceptions", {}};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto special   = saved_special(f);
  special.msplim = 0x2000'0100;
  special.psplim = 0x2000'0200;
  std::vector<std::byte> bytes;
  f.module->save(bytes);
  auto state    = reflex::serde::bson::deserializer{bytes}.load<armv8m::state>();
  state.special = special;
  std::vector<std::byte> edited;
  reflex::serde::bson::serializer{edited}.dump(state);
  f.module->load(edited);
  CHECK(saved_special(f).msplim == 0x2000'0100);
  CHECK(saved_special(f).psplim == 0x2000'0200);
  auto const   bytes2 = core::encode_snapshot(f.target->snapshot().data());
  arch_fixture other{m33(), "exceptions", {}};
  REQUIRE(other.run_to_stop().reason == stop_reason::user);
  CHECK(saved_special(other).psplim == 0);
  other.target->restore(core::snapshot{core::decode_snapshot(bytes2)});
  CHECK(saved_special(other).msplim == 0x2000'0100);
  CHECK(saved_special(other).psplim == 0x2000'0200);
}

TEST_CASE("M4 refuses the ARMv8-M EXC_RETURN 0xFFFFFFBC with INVPC, and ignores msr msplim")
{
  auto const firmware = name_of("faults", cm4);
  {
    auto f = booted("faults", cm4);
    REQUIRE(run_to(f, sym(firmware, "faults_setup")).reason == stop_reason::user);
    auto const stopped = run_to(f, sym(firmware, "bad_exc_return_v8"));
    REQUIRE(stopped.reason == stop_reason::fault);
    CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
    CHECK((stopped.fault->status & 0x0004'0000) != 0);
  }
  {
    auto f = booted("faults", cm4);
    REQUIRE(run_to(f, sym(firmware, "faults_setup")).reason == stop_reason::user);
    CHECK(run_to(f, sym(firmware, "stack_limit")).reason == stop_reason::user);
  }
}

TEST_CASE("ID registers, MVFR, CPACR and the M7 cache bits follow the profile")
{
  {
    auto f = booted("exceptions", cm4);
    CHECK(f.target->mem().read(0xE000'ED60, 4) == 0x0114'1110u);
    CHECK(f.target->mem().read(0xE000'ED7C, 4) == 0u);
    CHECK(f.target->mem().read(0xE000'EF40, 4) == 0x1011'0021u);
    CHECK(f.target->mem().read(0xE000'EF48, 4) == 0u);
    REQUIRE(f.target->mem().write(0xE000'ED14, 4, 0x0007'0200));
    CHECK(f.target->mem().read(0xE000'ED14, 4) == 0x0000'0200u);
  }
  {
    auto f = booted("exceptions", cm7);
    CHECK(f.target->mem().read(0xE000'ED60, 4) == 0x0110'1110u);
    CHECK(f.target->mem().read(0xE000'EF40, 4) == 0x1011'0221u);
    CHECK(f.target->mem().read(0xE000'EF44, 4) == 0x1200'0011u);
    CHECK(f.target->mem().read(0xE000'EF48, 4) == 0x0000'0040u);
    REQUIRE(f.target->mem().write(0xE000'ED14, 4, 0x0007'0200));
    CHECK(f.target->mem().read(0xE000'ED14, 4) == 0x0007'0200u);
  }
  {
    auto f = booted("exceptions", cm3);
    CHECK(f.target->mem().read(0xE000'EF40, 4) == 0u);
    REQUIRE(f.target->mem().write(0xE000'ED88, 4, 0x00F0'0000));
    CHECK(f.target->mem().read(0xE000'ED88, 4) == 0u);
  }
  {
    auto f = booted("exceptions", cm4);
    REQUIRE(f.target->mem().write(0xE000'ED88, 4, 0x00F0'0000));
    CHECK(f.target->mem().read(0xE000'ED88, 4) == 0x00F0'0000u);
  }
}

namespace
{
constexpr address       fp_code_at  = 0x2008'0000;
constexpr address       fp_cpacr_at = 0xE000'ED88;
constexpr std::uint32_t fp_full     = 0x00F0'0000;
constexpr std::uint32_t fp_one      = 0x3F80'0000;

auto fp_booted(std::string_view variant) -> arch_fixture
{
  if(variant == "CM4")
  {
    return booted("faults", cm4);
  }
  arch_fixture booted_m33{m33(), "faults", {}};
  REQUIRE(booted_m33.run_to_stop().reason == stop_reason::user);
  return booted_m33;
}

void put_halves(arch_fixture const& f, std::initializer_list<std::uint16_t> halves)
{
  auto at = fp_code_at;
  for(auto const half : halves)
  {
    REQUIRE(f.target->mem().write(at, 2, half));
    at += 2;
  }
}

auto run_vmov(arch_fixture const& f) -> popcorn::stop
{
  put_halves(f, {0xee00, 0x2a10, 0xbe01});
  f.set("r2", fp_one);
  f.set("s0", 0);
  f.set("pc", fp_code_at | 1u);
  return f.run_to_stop({.max_instructions = icount{2}});
}
}

TEST_CASE("a VMOV with CPACR CP10 and CP11 at 0 is a UsageFault NOCP on CM4 and CM33, B3.2.20")
{
  constexpr address       cfsr_at   = 0xE000'ED28;
  constexpr std::uint32_t ufsr_nocp = 1u << 19;
  for(auto const* const variant : {"CM33", "CM4"})
  {
    for(auto const cpacr : {0u, fp_full})
    {
      std::string const core{variant};
      CAPTURE(core);
      CAPTURE(cpacr);
      auto f = fp_booted(variant);
      REQUIRE(f.target->mem().write(fp_cpacr_at, 4, cpacr));
      REQUIRE(f.word(fp_cpacr_at) == cpacr);
      REQUIRE(f.target->mem().write(cfsr_at, 4, 0xFFFF'FFFF));
      auto const stopped = run_vmov(f);
      if(cpacr == 0)
      {
        REQUIRE(stopped.reason == stop_reason::fault);
        REQUIRE(stopped.fault.has_value());
        CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
        CHECK(stopped.fault->fault_address == fp_code_at);
        CHECK(stopped.fault->status == ufsr_nocp);
        CHECK(f.word(cfsr_at) == ufsr_nocp);
        CHECK(f.reg("s0") == 0);
      }
      else
      {
        CHECK(stopped.reason == stop_reason::user);
        CHECK(f.word(cfsr_at) == 0);
        CHECK(f.reg("s0") == fp_one);
      }
    }
  }
}

TEST_CASE(
    "an IRQ over FP code and the return to its extended frame stop with UsageFault NOCP when CPACR "
    "denies CP10, on CM4 and CM33, DDI0403E PushStack, PopStack and CheckVFPEnabled")
{
  constexpr address       cfsr_at   = 0xE000'ED28;
  constexpr address       ispr0     = 0xE000'E200;
  constexpr std::uint32_t ufsr_nocp = 1u << 19;
  constexpr std::uint32_t fill      = 0xA5A5'A5A5;
  for(auto const* const variant : {"CM4", "CM33"})
  {
    for(auto const on_return : {false, true})
    {
      std::string const core{variant};
      CAPTURE(core);
      CAPTURE(on_return);
      auto const   cm4_core = core == "CM4";
      auto const   firmware = cm4_core ? name_of("exceptions", cm4) : std::string{"exceptions"};
      arch_fixture f{
          cm4_core ? description(cm4)
                   : m33_with([](popcorn::part_description& d) { d.core.num_irqs = 20; }),
          firmware,
          {}};
      REQUIRE(f.run_to_stop().reason == stop_reason::user);
      REQUIRE(run_to(f, sym(firmware, "probe_setup")).reason == stop_reason::user);
      REQUIRE(run_to(f, sym(firmware, "regs_thread_msp_fp")).reason == stop_reason::user);
      REQUIRE((f.reg("control") & 4u) != 0);
      auto const msp = saved_special(f).msp;
      for(address at = msp - 0x68; at < msp; at += 4)
      {
        REQUIRE(f.target->mem().write(at, 4, fill));
      }
      REQUIRE(f.target->mem().write(cfsr_at, 4, 0xFFFF'FFFF));
      REQUIRE(f.target->mem().write(ispr0, 4, 1u << 11));
      if(on_return)
      {
        REQUIRE(f.run_to_stop().reason == stop_reason::user);
        REQUIRE(saved_special(f).ipsr == 16 + 11);
        REQUIRE((f.reg("lr") & (1u << 4)) == 0);
        put_halves(f, {0x4770});
        f.set("pc", fp_code_at | 1u);
      }
      REQUIRE(f.target->mem().write(fp_cpacr_at, 4, 0));
      auto const at_stop = saved_special(f);
      auto const stopped = f.run_to_stop();
      REQUIRE(stopped.reason == stop_reason::fault);
      REQUIRE(stopped.fault.has_value());
      CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
      CHECK(stopped.fault->status == ufsr_nocp);
      CHECK(f.word(cfsr_at) == ufsr_nocp);
      auto const after = saved_special(f);
      CHECK(after.ipsr == at_stop.ipsr);
      CHECK(after.msp == at_stop.msp);
      if(not on_return)
      {
        CHECK(after.ipsr == 0);
        CHECK(after.msp == msp);
        auto const area = words_at(*f.target, msp - 0x68, 0x68 / 4);
        CHECK(std::ranges::all_of(area, [](std::uint32_t word) { return word == fill; }));
      }
    }
  }
}

TEST_CASE("a firmware CPACR store grants CP10 and CP11 to the next instruction of its block")
{
  for(auto const* const variant : {"CM33", "CM4"})
  {
    std::string const core{variant};
    CAPTURE(core);
    auto f = fp_booted(variant);
    REQUIRE(f.target->mem().write(fp_cpacr_at, 4, 0));
    put_halves(f, {0x6001, 0xee00, 0x2a10, 0xbe01});
    f.set("r0", fp_cpacr_at);
    f.set("r1", fp_full);
    f.set("r2", fp_one);
    f.set("s0", 0);
    f.set("pc", fp_code_at | 1u);
    CHECK(f.run_to_stop({.max_instructions = icount{3}}).reason == stop_reason::user);
    CHECK(f.reg("s0") == fp_one);
  }
}

TEST_CASE("a snapshot restore, a decoded snapshot and a reset give the engine their CPACR")
{
  for(auto const* const variant : {"CM33", "CM4"})
  {
    std::string const core{variant};
    CAPTURE(core);
    auto f = fp_booted(variant);
    REQUIRE(f.target->mem().write(fp_cpacr_at, 4, 0));
    auto const denied = f.target->snapshot();
    REQUIRE(f.target->mem().write(fp_cpacr_at, 4, fp_full));
    auto const granted = f.target->snapshot();
    f.target->restore(denied);
    CHECK(f.word(fp_cpacr_at) == 0);
    CHECK(run_vmov(f).reason == stop_reason::fault);
    f.target->restore(granted);
    CHECK(f.word(fp_cpacr_at) == fp_full);
    CHECK(run_vmov(f).reason == stop_reason::user);
    CHECK(f.reg("s0") == fp_one);
    f.target->reset();
    CHECK(f.word(fp_cpacr_at) == 0);
    CHECK(run_vmov(f).reason == stop_reason::fault);
    f.target->restore(granted);
    f.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(denied.data()))});
    CHECK(f.word(fp_cpacr_at) == 0);
    CHECK(run_vmov(f).reason == stop_reason::fault);
  }
}

TEST_CASE("an unaligned LDREX on CM33 and CM4 is a UsageFault UNALIGNED at the pc, no BFAR, B3.27")
{
  constexpr address       code_at        = 0x2008'0000;
  constexpr address       at             = 0x2008'1001;
  constexpr std::uint32_t bfar_set       = 1u << 15;
  constexpr std::uint32_t ufsr_unaligned = 1u << 24;
  constexpr address       cfsr_at        = 0xE000'ED28;
  for(auto const* const variant : {"CM33", "CM4"})
  {
    CAPTURE(variant);
    auto f = std::string_view{variant} == "CM4" ? booted("faults", cm4) : [] {
      arch_fixture booted_m33{m33(), "faults", {}};
      REQUIRE(booted_m33.run_to_stop().reason == stop_reason::user);
      return booted_m33;
    }();
    for(auto const& [offset, half] : {
            std::pair{0u, 0xe850u},
            {2u, 0x1f00u},
            {4u, 0xbe01u}
    })
    {
      REQUIRE(f.target->mem().write(code_at + offset, 2, half));
    }
    f.set("r0", at);
    f.set("r1", 0x77);
    f.set("pc", code_at | 1u);
    auto const stopped = f.run_to_stop({.max_instructions = icount{2}});
    REQUIRE(stopped.reason == stop_reason::fault);
    REQUIRE(stopped.fault.has_value());
    CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
    CHECK(stopped.fault->fault_address == code_at);
    CHECK(stopped.fault->status == ufsr_unaligned);
    CHECK((stopped.fault->status & bfar_set) == 0);
    CHECK(f.word(cfsr_at) == ufsr_unaligned);
    CHECK(f.reg("r1") == 0x77);
  }
}

TEST_CASE("under enter_handler an unaligned LDREX takes the UsageFault, or HardFault FORCED, B3.27")
{
  constexpr address       code_at        = 0x2008'0000;
  constexpr address       at             = 0x2008'1001;
  constexpr std::uint32_t ufsr_unaligned = 1u << 24;
  constexpr std::uint32_t bfarvalid      = 1u << 15;
  constexpr std::uint32_t usgfaultena    = 1u << 18;
  constexpr std::uint32_t busfaultena    = 1u << 17;
  constexpr std::uint32_t hfsr_forced    = 1u << 30;
  constexpr address       shcsr_at       = 0xE000'ED24;
  constexpr address       cfsr_at        = 0xE000'ED28;
  constexpr address       hfsr_at        = 0xE000'ED2C;
  core::machine_options   enter;
  enter.faults = arch::fault_policy::enter_handler;
  for(auto const* const variant : {"CM33", "CM4"})
  {
    for(auto const usage_enabled : {true, false})
    {
      std::string const core{variant};
      CAPTURE(core);
      CAPTURE(usage_enabled);
      auto f = std::string_view{variant} == "CM4" ? booted("faults", cm4, enter) : [&] {
        arch_fixture booted_m33{m33(), "faults", enter};
        REQUIRE(booted_m33.run_to_stop().reason == stop_reason::user);
        return booted_m33;
      }();
      for(auto const& [offset, half] : {
              std::pair{0u, 0xe850u},
              {2u, 0x1f00u},
              {4u, 0xbe01u}
      })
      {
        REQUIRE(f.target->mem().write(code_at + offset, 2, half));
      }
      REQUIRE(f.target->mem().write(shcsr_at, 4, usage_enabled ? usgfaultena : busfaultena));
      REQUIRE(f.target->mem().write(cfsr_at, 4, 0xffff'ffff));
      REQUIRE(f.target->mem().write(hfsr_at, 4, 0xffff'ffff));
      f.set("r0", at);
      f.set("r1", 0x77);
      f.set("pc", code_at | 1u);
      auto const msp = static_cast<address>(f.reg("msp"));
      std::ignore    = f.run({.max_instructions = icount{1}});
      std::ignore    = f.run({.max_instructions = icount{1}});
      CHECK((f.reg("xpsr") & 0x1ff) == (usage_enabled ? 6u : 3u));
      CHECK(f.reg("msp") <= msp - 0x20);
      CHECK(f.word(msp - 0x20 + 0x18) == code_at);
      CHECK(f.word(cfsr_at) == ufsr_unaligned);
      CHECK((f.word(cfsr_at) & bfarvalid) == 0);
      CHECK(((f.word(hfsr_at) & hfsr_forced) != 0) == not usage_enabled);
      CHECK(f.reg("r1") == 0x77);
    }
  }
}

namespace
{
namespace it = popcorn::testing::it_block;

constexpr address       it_table     = 0x2008'2000;
constexpr address       it_handler   = 0x2008'2400;
constexpr std::uint32_t it_irq       = 5;
constexpr std::uint64_t it_handler_n = 4;

auto it_machine(core_variant const* v, core::machine_options options = {}) -> arch_fixture
{
  auto f = v == nullptr ? [&options] {
    arch_fixture m33_booted{
        m33_with([](popcorn::part_description& d) { d.core.num_irqs = 20; }), "exceptions",
        std::move(options)};
    REQUIRE(m33_booted.run_to_stop().reason == stop_reason::user);
    return m33_booted;
  }()
                        : booted("exceptions", *v, std::move(options));
  for(std::uint32_t entry = 1; entry < 16 + 20; ++entry)
  {
    REQUIRE(f.target->mem().write(it_table + 4 * entry, 4, it_handler | 1u));
  }
  it::put(*f.target, it_handler, {it::nop, it::nop, it::nop, it::bx_lr});
  REQUIRE(f.target->mem().write(0xE000'ED08, 4, it_table));
  REQUIRE(f.target->mem().write(0xE000'E100, 4, 1u << it_irq));
  f.set("primask", 0);
  return f;
}
}

TEST_CASE("M33, M4 and M3 step IT blocks one instruction at a time and take interrupts between")
{
  auto const pend = [](arch_fixture const& f) {
    REQUIRE(f.target->mem().write(0xE000'E200, 4, 1u << it_irq));
  };
  for(auto const* const v : {static_cast<core_variant const*>(nullptr), &cm4, &cm3})
  {
    CAPTURE((v == nullptr ? std::string_view{"CM33"} : v->cpu));
    auto const make = [v] { return it_machine(v); };
    for(auto const& body : it::bodies())
    {
      for(auto const r1 : it::conditions)
      {
        CAPTURE(body.name);
        CAPTURE(r1);
        std::ignore = it::check_walk(make, body.code, r1);
        it::check_interrupts(make, pend, body.code, r1, it_handler, it_handler_n, true);
      }
    }
  }
}

TEST_CASE("an NVIC pend store inside a stepped IT block enters the handler at the next instruction")
{
  constexpr std::array<std::uint16_t, 7> code{it::cmp_r1,   it::ittt_pl, it::add_r3_1, 0x6015,
                                              it::add_r3_2, it::nop,     it::b_self};
  auto                                   quiet = it_machine(nullptr);
  it::prepare(*quiet.target, code, 0, it::code_at, 0xE000'E200);
  auto const states = it::walk(*quiet.target);
  auto       f      = it_machine(nullptr);
  it::prepare(*f.target, code, 0, it::code_at, 0xE000'E200);
  f.set("r5", 1u << it_irq);
  REQUIRE(it::step(*f.target, 4).executed.value == 4);
  CHECK(it::reg(*f.target, "pc") == it::code_at + 8);
  REQUIRE(it::step(*f.target).executed.value == 1);
  CHECK(it::reg(*f.target, "pc") == it_handler + 2);
  auto const [pc, xpsr] = it::stacked(*f.target);
  CHECK(pc == it::code_at + 8);
  CHECK((xpsr & it::xpsr_it) == (states[4].xpsr & it::xpsr_it));
  REQUIRE(it::step(*f.target, it_handler_n - 1 + 3).executed.value == it_handler_n + 2);
  CHECK(it::capture(*f.target).pc == states.back().pc);
  CHECK(it::capture(*f.target).r3 == 3);
  CHECK(f.target->virtual_clock().now().value == states.back().count + it_handler_n);
}

TEST_CASE("on M33 an intercept past a page split inside an IT block cannot return")
{
  constexpr address page = 0x2008'5000;
  for(address const before : {4u, 6u})
  {
    CAPTURE(before);
    auto       f     = it_machine(nullptr);
    auto const start = page - before;
    it::prepare(*f.target, it::load_or_store().code, 0, start);
    auto const hook = f.target->add_intercept(start + 6, [](core::intercept_call const&) {
      return core::intercept_result::returns(std::nullopt);
    });
    CHECK_THROWS_AS(
        std::ignore = f.run(
            {.max_instructions = icount{100},
             .wall_budget      = std::chrono::seconds{10},
             .until            = start + 16}),
        popcorn::emulation_error);
  }
}

TEST_CASE("a pc write at a stop inside an IT block leaves the block, the same pc keeps it")
{
  constexpr address       elsewhere      = 0x2008'6900;
  constexpr std::uint16_t cmp_r1_r1      = 0x4289;
  constexpr std::uint16_t beq_skip       = 0xd000;
  auto const              stopped_inside = [](std::uint32_t r1) {
    auto f = it_machine(nullptr);
    it::prepare(*f.target, it::load_or_store().code, r1);
    it::put(
        *f.target, elsewhere,
        {cmp_r1_r1, beq_skip, it::add_r3_1, it::add_r3_2, it::add_r3_2, it::b_self});
    auto const stop = f.run(
        {.max_instructions = icount{100},
         .wall_budget      = std::chrono::seconds{10},
         .until            = it::code_at + 4});
    REQUIRE(stop.stopped.has_value());
    REQUIRE(stop.stopped->reason == stop_reason::address);
    REQUIRE((it::reg(*f.target, "xpsr") & it::xpsr_it) == 0x0400'5c00);
    return f;
  };
  SUBCASE("another pc runs unconditionally, a conditional branch included")
  {
    auto f = stopped_inside(0xffff'ffff);
    it::set(*f.target, "pc", elsewhere | 1u);
    CHECK((it::reg(*f.target, "xpsr") & it::xpsr_it) == 0);
    auto const ran = f.run(
        {.max_instructions = icount{100},
         .wall_budget      = std::chrono::seconds{10},
         .until            = elsewhere + 10});
    REQUIRE(ran.stopped.has_value());
    CHECK(ran.stopped->reason == stop_reason::address);
    CHECK(ran.executed.value == 4);
    CHECK(it::reg(*f.target, "r3") == 4);
  }
  SUBCASE("the same pc keeps the block")
  {
    auto f = stopped_inside(0xffff'ffff);
    it::set(*f.target, "pc", it::code_at + 4);
    CHECK((it::reg(*f.target, "xpsr") & it::xpsr_it) == 0x0400'5c00);
    it::set(*f.target, "pc", (it::code_at + 4) | 1u);
    CHECK((it::reg(*f.target, "xpsr") & it::xpsr_it) == 0x0400'5c00);
    auto const ran = f.run(
        {.max_instructions = icount{100},
         .wall_budget      = std::chrono::seconds{10},
         .until            = it::code_at + 16});
    REQUIRE(ran.stopped.has_value());
    CHECK(ran.executed.value == 5);
    CHECK(it::reg(*f.target, "r3") == 0);
    CHECK(f.target->mem().read(it::data_at, 4) == it::data_start);
  }
  SUBCASE("a call made at the stop keeps the block")
  {
    auto f = stopped_inside(0xffff'ffff);
    it::put(*f.target, elsewhere + 0x40, {it::nop, it::bx_lr});
    arch::call_frame frame{.entry = elsewhere + 0x40, .return_sentinel = 0x3000'0000};
    REQUIRE(f.target->call(frame, icount{100}).stopped.reason == stop_reason::returned);
    CHECK(it::reg(*f.target, "pc") == it::code_at + 4);
    CHECK((it::reg(*f.target, "xpsr") & it::xpsr_it) == 0x0400'5c00);
    auto const ran = f.run(
        {.max_instructions = icount{100},
         .wall_budget      = std::chrono::seconds{10},
         .until            = it::code_at + 16});
    REQUIRE(ran.stopped.has_value());
    CHECK(ran.executed.value == 5);
    CHECK(it::reg(*f.target, "r3") == 0);
    CHECK(f.target->mem().read(it::data_at, 4) == it::data_start);
  }
  SUBCASE("a pc write from an intercept inside the block raises")
  {
    auto       f    = stopped_inside(0);
    auto const hook = f.target->add_intercept(it::code_at + 6, [](core::intercept_call const& c) {
      it::set(c.target(), "pc", elsewhere | 1u);
      return core::intercept_result::proceed();
    });
    CHECK_THROWS_AS(
        std::ignore = f.run(
            {.max_instructions = icount{100},
             .wall_budget      = std::chrono::seconds{10},
             .until            = it::code_at + 16}),
        popcorn::emulation_error);
  }
  SUBCASE("pc then xPSR enters a block by hand")
  {
    auto f = stopped_inside(0);
    it::set(*f.target, "pc", it::code_at + 10);
    it::set(*f.target, "xpsr", it::xpsr_thumb | 0x8000'0000 | 0x5800);
    CHECK((it::reg(*f.target, "xpsr") & it::xpsr_it) == 0x5800);
    it::set(*f.target, "r3", 0x55);
    auto const ran = f.run(
        {.max_instructions = icount{100},
         .wall_budget      = std::chrono::seconds{10},
         .until            = it::code_at + 16});
    REQUIRE(ran.stopped.has_value());
    CHECK(f.target->mem().read(it::data_at, 4) == it::data_start);
  }
}

TEST_CASE("until at the first address past a region stops a run started at its last instruction")
{
  constexpr address region_end = 0x200c'0000;
  for(bool const mpu : {false, true})
  {
    CAPTURE(mpu);
    auto f = it_machine(nullptr);
    it::put(*f.target, region_end - 2, {it::nop});
    if(mpu)
    {
      REQUIRE(f.target->mem().write(0xE000'ED98, 4, 0));
      REQUIRE(f.target->mem().write(0xE000'EDC0, 4, 0x44));
      REQUIRE(f.target->mem().write(0xE000'ED9C, 4, 0x2000'0000u | (1u << 1)));
      REQUIRE(f.target->mem().write(0xE000'EDA0, 4, (region_end - 32) | 1u));
      REQUIRE(f.target->mem().write(0xE000'ED94, 4, 0b101));
    }
    f.set("pc", (region_end - 2) | 1u);
    auto const result = f.run(
        {.max_instructions = icount{10},
         .wall_budget      = std::chrono::seconds{10},
         .until            = region_end});
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::address);
    CHECK(result.executed.value == 1);
    CHECK(f.reg("pc") == region_end);
  }
}

TEST_CASE(
    "an intercept that returns from a step started with an ICI value in EPSR acts as without it")
{
  constexpr address caller_at = 0x2008'6900;
  auto const        stepped   = [](std::uint32_t xpsr) {
    auto f = it_machine(nullptr);
    it::prepare(*f.target, it::load_or_store().code, 0);
    it::put(*f.target, caller_at, {it::add_r3_1, it::add_r3_1, it::b_self});
    it::set(*f.target, "lr", caller_at | 1u);
    it::set(*f.target, "xpsr", xpsr);
    REQUIRE((it::reg(*f.target, "xpsr") & it::xpsr_it) == (xpsr & it::xpsr_it));
    auto const hook  = f.target->add_intercept(it::code_at, [](core::intercept_call const&) {
      return core::intercept_result::returns(std::nullopt);
    });
    auto const start = f.target->virtual_clock().now().value;
    std::vector<std::tuple<std::uint64_t, address, std::uint32_t, std::uint64_t>> ends;
    for(int n = 0; n < 2; ++n)
    {
      auto const result = it::step(*f.target);
      ends.emplace_back(
          result.executed.value, it::reg(*f.target, "pc"), it::reg(*f.target, "r3"),
          f.target->virtual_clock().now().value - start);
    }
    return ends;
  };
  auto const plain = stepped(it::xpsr_thumb);
  auto const ici   = stepped(0x0100'f000);
  REQUIRE(plain.size() == 2);
  CHECK(
      plain[0] == std::tuple{std::uint64_t{1}, caller_at + 2, std::uint32_t{1}, std::uint64_t{1}});
  CHECK(
      plain[1] == std::tuple{std::uint64_t{1}, caller_at + 4, std::uint32_t{2}, std::uint64_t{2}});
  CHECK(ici == plain);
}

namespace
{
auto run_until_entry(arch_fixture const& f, address at)
    -> std::pair<std::optional<popcorn::stop>, std::uint64_t>
{
  std::uint64_t executed = 0;
  for(int slice = 0; slice < 1000; ++slice)
  {
    auto const result = f.run(
        {.max_instructions = icount{10'000},
         .wall_budget      = std::chrono::seconds{10},
         .until            = at,
         .leave_until      = true});
    executed += result.executed.value;
    if(result.stopped)
    {
      return {result.stopped, executed};
    }
  }
  return {std::nullopt, executed};
}

void pend_irq(arch_fixture const& f, std::uint32_t irq)
{
  REQUIRE(f.target->mem().write(0xE000'E100, 4, (1u << it_irq) | (1u << (it_irq + 1))));
  REQUIRE(f.target->mem().write(0xE000'E200, 4, 1u << irq));
}
}

TEST_CASE("M33, M4 and M3 stop at a handler entered before the first instruction, awake or asleep")
{
  for(auto const* const v : {static_cast<core_variant const*>(nullptr), &cm4, &cm3})
  {
    CAPTURE((v == nullptr ? std::string_view{"CM33"} : v->cpu));
    for(bool const asleep : {false, true})
    {
      CAPTURE(asleep);
      auto f = it_machine(v);
      it::put(*f.target, it::code_at, {0xbf30, it::b_self});
      f.set("pc", it::code_at | 1u);
      if(asleep)
      {
        std::ignore =
            f.run({.max_instructions = icount{10}, .wall_budget = std::chrono::seconds{10}});
        REQUIRE(f.module->idle());
      }
      pend_irq(f, it_irq);
      auto const [stopped, executed] = run_until_entry(f, it_handler);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == it_handler);
      CHECK(executed == 0);
    }
  }
}

TEST_CASE("M33 stops at a handler entered from WFE, from sleep on exit and from a fetch fault")
{
  auto const stops_at_entry = [](arch_fixture const& f) {
    auto const [stopped, executed] = run_until_entry(f, it_handler);
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == it_handler);
    CHECK(executed == 0);
  };
  SUBCASE("WFE")
  {
    auto f = it_machine(nullptr);
    it::put(*f.target, it::code_at, {0xbf20, 0xbf20, it::b_self});
    f.set("pc", it::code_at | 1u);
    std::ignore = f.run({.max_instructions = icount{10}, .wall_budget = std::chrono::seconds{10}});
    REQUIRE(f.module->idle());
    pend_irq(f, it_irq);
    stops_at_entry(f);
  }
  SUBCASE("sleep on exit")
  {
    auto f = it_machine(nullptr);
    it::put(*f.target, it::code_at, {it::nop, it::b_self});
    f.set("pc", it::code_at | 1u);
    REQUIRE(f.target->mem().write(0xE000'ED10, 4, 1u << 1));
    pend_irq(f, it_irq);
    std::ignore = f.run({.max_instructions = icount{20}, .wall_budget = std::chrono::seconds{10}});
    REQUIRE(f.module->idle());
    pend_irq(f, it_irq);
    stops_at_entry(f);
  }
  SUBCASE("fetch fault at the first instruction")
  {
    core::machine_options enter;
    enter.faults = arch::fault_policy::enter_handler;
    auto f       = it_machine(nullptr, std::move(enter));
    f.set("pc", 0x3000'0000u | 1u);
    stops_at_entry(f);
  }
}

TEST_CASE("a second interrupt sharing the handler preempts at the stop and stops there again")
{
  for(auto const* const v : {static_cast<core_variant const*>(nullptr), &cm4, &cm3})
  {
    CAPTURE((v == nullptr ? std::string_view{"CM33"} : v->cpu));
    SUBCASE("until")
    {
      auto f = it_machine(v);
      REQUIRE(f.target->mem().write(0xE000'E404, 4, 0x0000'8000u));
      it::put(*f.target, it::code_at, {it::nop, it::b_self});
      f.set("pc", it::code_at | 1u);
      pend_irq(f, it_irq);
      REQUIRE(run_until_entry(f, it_handler).second == 0);
      pend_irq(f, it_irq + 1);
      auto const [stopped, executed] = run_until_entry(f, it_handler);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(executed == 0);
      CHECK((f.reg("xpsr") & 0x1ffu) == 16 + it_irq + 1);
    }
    SUBCASE("an intercept that stops")
    {
      auto f = it_machine(v);
      REQUIRE(f.target->mem().write(0xE000'E404, 4, 0x0000'8000u));
      it::put(*f.target, it::code_at, {it::nop, it::b_self});
      f.set("pc", it::code_at | 1u);
      int        calls = 0;
      auto const hook  = f.target->add_intercept(it_handler, [&calls](core::intercept_call const&) {
        ++calls;
        return core::intercept_result::stop(stop_reason::user);
      });
      pend_irq(f, it_irq);
      REQUIRE(f.run_to_stop({.max_instructions = icount{100}}).reason == stop_reason::user);
      pend_irq(f, it_irq + 1);
      CHECK(f.run_to_stop({.max_instructions = icount{100}}).reason == stop_reason::user);
      CHECK(calls == 2);
      CHECK((f.reg("xpsr") & 0x1ffu) == 16 + it_irq + 1);
    }
  }
}

TEST_CASE(
    "on M33 until after a wfe or at a sleep-on-exit return stops at the wake, not at the sleep")
{
  constexpr std::uint16_t wfe     = 0xbf20;
  constexpr address       scr     = 0xE000'ED10;
  auto const              run_one = [](arch_fixture const& f, address until, bool leave,
                                       std::optional<popcorn::vtime> bound = {}) {
    return f.run(
        {.max_instructions = icount{10'000},
         .wall_budget      = std::chrono::seconds{10},
         .until            = until,
         .until_time       = bound,
         .exact_idle_stop  = true,
         .leave_until      = leave});
  };
  auto const masked_wake = [&run_one](arch_fixture const& f, address until) {
    f.set("primask", 1);
    pend_irq(f, it_irq);
    CHECK(f.module->idle());
    auto const woken = run_one(f, until, true);
    REQUIRE(woken.stopped.has_value());
    CHECK(woken.stopped->reason == stop_reason::address);
    CHECK(woken.stopped->where.pc == until);
    CHECK(woken.executed.value == 0);
    CHECK_FALSE(f.module->idle());
  };
  SUBCASE("asleep in a wfi, a masked interrupt pended at the stop wakes it there")
  {
    auto f = it_machine(nullptr);
    it::put(*f.target, it::code_at, {0xbf30, it::nop, it::b_self});
    f.set("pc", it::code_at | 1u);
    f.set("primask", 1);
    auto const asleep = run_one(f, it::code_at + 2, false);
    REQUIRE(asleep.stopped.has_value());
    CHECK(asleep.stopped->reason == stop_reason::idle);
    masked_wake(f, it::code_at + 2);
  }
  SUBCASE("asleep in a wfe, a masked interrupt pended under SEVONPEND wakes it there")
  {
    auto f = it_machine(nullptr);
    it::put(*f.target, it::code_at, {wfe, it::nop, it::b_self});
    f.set("pc", it::code_at | 1u);
    f.set("primask", 1);
    REQUIRE(f.target->mem().write(scr, 4, 1u << 4));
    auto const asleep = run_one(f, it::code_at + 2, false);
    REQUIRE(asleep.stopped.has_value());
    CHECK(asleep.stopped->reason == stop_reason::idle);
    masked_wake(f, it::code_at + 2);
  }
  SUBCASE("asleep in a wfe, the event of a masked SysTick under SEVONPEND wakes it there")
  {
    auto f = it_machine(nullptr);
    it::put(*f.target, it::code_at, {wfe, it::nop, it::b_self});
    f.set("pc", it::code_at | 1u);
    f.set("primask", 1);
    REQUIRE(f.target->mem().write(scr, 4, 1u << 4));
    REQUIRE(f.target->mem().write(0xE000'E014, 4, 999));
    REQUIRE(f.target->mem().write(0xE000'E018, 4, 0));
    REQUIRE(f.target->mem().write(0xE000'E010, 4, 7));
    REQUIRE(it::step(*f.target).executed.value == 1);
    REQUIRE(f.module->idle());
    auto const woken = run_one(f, it::code_at + 2, true);
    REQUIRE(woken.stopped.has_value());
    CHECK(woken.stopped->reason == stop_reason::address);
    CHECK(woken.executed.value == 0);
    CHECK_FALSE(f.module->idle());
  }
  SUBCASE("a step over a wfi with a masked interrupt pending sleeps, until after it arrives")
  {
    auto f = it_machine(nullptr);
    it::put(*f.target, it::code_at, {0xbf30, it::nop, it::b_self});
    f.set("pc", it::code_at | 1u);
    f.set("primask", 1);
    pend_irq(f, it_irq);
    REQUIRE(it::step(*f.target).executed.value == 1);
    CHECK(f.module->idle());
    auto const woken = run_one(f, it::code_at + 2, true);
    REQUIRE(woken.stopped.has_value());
    CHECK(woken.stopped->reason == stop_reason::address);
    CHECK(woken.executed.value == 0);
  }
  SUBCASE(
      "sleep on exit after an intercepted handler returns: no stop asleep, a masked wake arrives")
  {
    for(bool const intercepted : {false, true})
    {
      CAPTURE(intercepted);
      auto f = it_machine(nullptr);
      it::put(*f.target, it::code_at, {it::nop, it::nop, it::b_self});
      f.set("pc", (it::code_at + 2) | 1u);
      REQUIRE(f.target->mem().write(scr, 4, 1u << 1));
      std::optional<core::hook_handle> hook;
      if(intercepted)
      {
        hook = f.target->add_intercept(it_handler, [](core::intercept_call const&) {
          return core::intercept_result::returns(std::nullopt);
        });
      }
      pend_irq(f, it_irq);
      auto const bound    = f.target->virtual_clock().time().ps + 1'000'000'000;
      auto const returned = run_one(f, it::code_at + 2, true, popcorn::vtime{bound});
      REQUIRE(returned.stopped.has_value());
      CHECK(returned.stopped->reason == stop_reason::time);
      CHECK(f.module->idle());
      CHECK(returned.executed.value == (intercepted ? 0 : it_handler_n));
      masked_wake(f, it::code_at + 2);
    }
  }
  SUBCASE("asleep in a wfe, the handler of the waking interrupt returns there")
  {
    auto f = it_machine(nullptr);
    it::put(*f.target, it::code_at, {wfe, wfe, it::nop, it::b_self});
    f.set("pc", it::code_at | 1u);
    auto const asleep = run_one(f, it::code_at + 4, false);
    REQUIRE(asleep.stopped.has_value());
    CHECK(asleep.stopped->reason == stop_reason::idle);
    REQUIRE(f.module->idle());
    pend_irq(f, it_irq);
    auto const woken = run_one(f, it::code_at + 4, true);
    REQUIRE(woken.stopped.has_value());
    CHECK(woken.stopped->reason == stop_reason::address);
    CHECK(woken.stopped->where.pc == it::code_at + 4);
    CHECK(woken.executed.value >= it_handler_n);
  }
}
