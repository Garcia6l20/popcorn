#include "arch_fixture.hpp"

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/inert_model.hpp"
#include "../support/it_block.hpp"
#include "cortex_m.hpp"
#include "exceptions.hpp"
#include "frame.hpp"
#include "state.hpp"

#include <popcorn/core/machine.hpp>
#include <popcorn/core/trace.hpp>
#include <popcorn/periph/firewall.hpp>
#include <popcorn/periph/model.hpp>

#include <doctest/doctest.h>

#include <reflex/serde/bson.hpp>

#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <initializer_list>
#include <memory>
#include <random>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace armv8m = popcorn::arch::armv8m;
using armv8m::security;
using popcorn::address;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::arch::fault_policy;
using popcorn::testing::arch_fixture;
using popcorn::testing::m33_trustzone;
using popcorn::testing::trustzone_options;

constexpr address secure_code    = 0x2008'2000;
constexpr address secure_table   = 0x2008'1000;
constexpr address secure_handler = 0x2008'1800;
constexpr address ns_base        = 0x2008'4000;
constexpr address ns_table       = ns_base;
constexpr address ns_handler     = ns_base + 0x200;
constexpr address ns_code        = ns_base + 0x300;
constexpr address ns_stack       = ns_base + 0x800;
constexpr address unmapped       = 0x6000'0000;

constexpr address vtor   = 0xE000'ED08;
constexpr address aircr  = 0xE000'ED0C;
constexpr address iser0  = 0xE000'E100;
constexpr address ispr0  = 0xE000'E200;
constexpr address icpr0  = 0xE000'E280;
constexpr address icsr   = 0xE000'ED04;
constexpr address scr    = 0xE000'ED10;
constexpr address sfsr   = 0xE000'EDE4;
constexpr address sfar   = 0xE000'EDE8;
constexpr address shcsr  = 0xE000'ED24;
constexpr address cpacr  = 0xE000'ED88;
constexpr address fpccr  = 0xE000'EF34;
constexpr address itns0  = 0xE000'E380;
constexpr address cfsr   = 0xE000'ED28;
constexpr address hfsr   = 0xE000'ED2C;
constexpr address sau    = 0xE000'EDD0;
constexpr address sau_rn = 0xE000'EDD8;
constexpr address sau_rb = 0xE000'EDDC;
constexpr address sau_rl = 0xE000'EDE0;
constexpr address scs_ns = 0x0002'0000;

constexpr std::uint32_t bfhfnmins = 0x05FA'2000;
constexpr std::uint32_t pris      = 0x05FA'4000;
constexpr std::uint16_t bkpt      = 0xbe01;
constexpr std::uint16_t udf       = 0xde00;
constexpr std::uint16_t ldr_r1_r0 = 0x6801;
constexpr std::uint16_t str_r1_r0 = 0x6001;
constexpr std::uint16_t bx_lr     = 0x4770;
constexpr std::uint16_t nop       = 0xbf00;

constexpr std::uint32_t control_spsel   = 1u << 1;
constexpr std::uint32_t control_fpca    = 1u << 2;
constexpr std::uint32_t control_sfpa    = 1u << 3;
constexpr std::uint32_t fill            = 0xA5A5'A5A5;
constexpr std::uint32_t cpacr_cp10_cp11 = 0x00F0'0000;
constexpr std::uint32_t cpacr_cp10_priv = 0x0050'0000;
constexpr address       shpr1           = 0xE000'ED18;
constexpr address       ipr0            = 0xE000'E400;
constexpr std::uint32_t sfsr_invis      = 1u << 1;
constexpr std::uint32_t sfsr_inver      = 1u << 2;
constexpr std::uint32_t sfsr_auviol     = 1u << 3;
constexpr std::uint32_t sfsr_sfarvalid  = 1u << 6;
constexpr std::uint32_t usagefault_ena  = 1u << 18;
constexpr std::uint32_t securefault_ena = 1u << 19;
constexpr std::uint32_t ufsr_invpc      = 1u << 18;
constexpr std::uint32_t ufsr_stkof      = 1u << 20;
constexpr std::uint32_t hfsr_vecttbl    = 1u << 1;
constexpr std::uint32_t hfsr_forced     = 1u << 30;
constexpr std::uint32_t busfault_ena    = 1u << 17;
constexpr std::uint32_t bfsr_unstkerr   = 1u << 11;
constexpr std::uint32_t bfsr_stkerr     = 1u << 12;

auto booted(fault_policy policy = fault_policy::enter_handler, char const* firmware = "scs")
    -> arch_fixture
{
  auto options   = trustzone_options();
  options.faults = policy;
  arch_fixture f{m33_trustzone(), firmware, options};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  return f;
}

auto engine_of(arch_fixture const& f) -> uc_struct*
{
  return core::machine_internals::engine(*f.target);
}

auto engine_read(arch_fixture const& f, int id) -> std::uint32_t
{
  std::uint32_t value = 0;
  REQUIRE(uc_reg_read(engine_of(f), id, &value) == UC_ERR_OK);
  return value;
}

void engine_write(arch_fixture const& f, int id, std::uint32_t value)
{
  REQUIRE(uc_reg_write(engine_of(f), id, &value) == UC_ERR_OK);
}

void put(arch_fixture const& f, address at, std::initializer_list<std::uint16_t> halves)
{
  for(auto const half : halves)
  {
    REQUIRE(f.target->mem().write(at, 2, half));
    at += 2;
  }
}

void poke(arch_fixture const& f, address at, std::uint32_t value)
{
  REQUIRE(f.target->mem().write(at, 4, value));
}

auto saved(arch_fixture const& f) -> armv8m::state
{
  std::vector<std::byte> bytes;
  f.module->save(bytes);
  return reflex::serde::bson::deserializer{bytes}.load<armv8m::state>();
}

void seed(arch_fixture const& f, auto&& edit)
{
  auto state = saved(f);
  edit(state);
  std::vector<std::byte> edited;
  reflex::serde::bson::serializer{edited}.dump(state);
  f.module->load(edited);
}

void open_nonsecure_region(arch_fixture const& f)
{
  poke(f, sau_rn, 0);
  poke(f, sau_rb, ns_base);
  poke(f, sau_rl, (ns_base + 0x7e0) | 1u);
  poke(f, sau, 1);
}

void tables(arch_fixture const& f, std::uint32_t number)
{
  poke(f, vtor, secure_table);
  poke(f, vtor + scs_ns, ns_table);
  poke(f, secure_table + 4 * number, secure_handler | 1u);
  poke(f, ns_table + 4 * number, ns_handler | 1u);
  put(f, secure_handler, {bkpt});
  put(f, ns_handler, {bkpt});
}

auto run_secure(arch_fixture const& f, address entry, std::uint64_t bound) -> popcorn::stop
{
  f.set("pc", entry | 1u);
  return f.run_to_stop({.max_instructions = icount{bound}});
}

auto run_nonsecure(arch_fixture const& f, address entry, std::uint64_t bound) -> popcorn::stop
{
  engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
  engine_write(f, UC_ARM_REG_SECURE, 0);
  f.set("pc", entry | 1u);
  return f.run_to_stop({.max_instructions = icount{bound}});
}

auto resume(arch_fixture const& f, std::uint64_t bound) -> popcorn::stop
{
  return f.run_to_stop({.max_instructions = icount{bound}});
}

auto secure_now(arch_fixture const& f) -> bool
{
  return engine_read(f, UC_ARM_REG_SECURE) != 0;
}

auto irq_frames_since(arch_fixture const& f, std::size_t before)
    -> std::vector<std::tuple<std::uint8_t, std::uint16_t, std::uint32_t>>
{
  std::vector<std::tuple<std::uint8_t, std::uint16_t, std::uint32_t>> out;
  auto const records = f.target->trace().records();
  for(auto const& record : std::span{records}.subspan(before))
  {
    if(record.kind == core::trace_kind::irq)
    {
      out.emplace_back(record.flags, record.aux, record.payload[0]);
    }
  }
  return out;
}

void set_registers(arch_fixture const& f)
{
  for(int n = 0; n <= 12; ++n)
  {
    f.set(std::format("r{}", n), 0x100u + static_cast<std::uint32_t>(n));
  }
}

auto ipsr(arch_fixture const& f) -> std::uint32_t
{
  return static_cast<std::uint32_t>(f.reg("xpsr")) & 0x1ffu;
}

auto exceptions_with(std::uint32_t irqs) -> armv8m::exception_state
{
  auto const count = 16 + irqs;
  auto const words = (count + 31) / 32;
  return {
      .priority          = std::vector<std::uint8_t>(count, 0),
      .enabled           = std::vector<std::uint32_t>(words, 0),
      .pending           = std::vector<std::uint32_t>(words, 0),
      .active            = std::vector<std::uint32_t>(words, 0),
      .level             = std::vector<std::uint32_t>(words, 0),
      .targets_nonsecure = std::vector<std::uint32_t>(words, 0),
  };
}

constexpr armv8m::security_config tz{.trustzone = true};

auto with(armv8m::security_config config, auto&& edit) -> armv8m::security_config
{
  edit(config);
  return config;
}

auto secure_if(bool value) -> security
{
  return value ? security::secure : security::nonsecure;
}
}

TEST_CASE("exception_target follows ExceptionTargetsSecure(), B3.11 RJQMQ and RDXYK")
{
  auto exceptions = exceptions_with(8);
  for(auto const bf : {false, true})
  {
    for(auto const sdme : {false, true})
    {
      for(auto const itns : {false, true})
      {
        for(auto const origin : {security::secure, security::nonsecure})
        {
          CAPTURE(bf);
          CAPTURE(sdme);
          CAPTURE(itns);
          CAPTURE(origin == security::secure);
          armv8m::put_bit(exceptions.targets_nonsecure, 17, itns);
          auto const config = with(tz, [&](armv8m::security_config& c) {
            c.bfhfnmins = bf;
            c.sdme      = sdme;
          });
          auto const target = [&](std::uint32_t number) {
            return armv8m::exception_target(exceptions, config, number, origin);
          };
          CHECK(target(armv8m::exc_nmi) == secure_if(not bf));
          CHECK(target(armv8m::exc_hardfault) == secure_if(not bf or origin == security::secure));
          CHECK(target(armv8m::exc_memmanage) == origin);
          CHECK(target(armv8m::exc_busfault) == secure_if(not bf));
          CHECK(target(armv8m::exc_usagefault) == origin);
          CHECK(target(armv8m::exc_securefault) == security::secure);
          CHECK(target(armv8m::exc_svcall) == origin);
          CHECK(target(armv8m::exc_debugmon) == secure_if(sdme));
          CHECK(target(armv8m::exc_pendsv) == origin);
          CHECK(target(armv8m::exc_systick) == origin);
          CHECK(target(17) == secure_if(not itns));
          for(std::uint32_t number = armv8m::exc_nmi; number < 24; ++number)
          {
            CHECK(armv8m::exception_target(exceptions, {}, number, origin) == security::secure);
          }
        }
      }
    }
  }
}

TEST_CASE("exception_priority follows ExceptionPriority(), HardFault_S -3 with BFHFNMINS, B3.9")
{
  auto exceptions                                    = exceptions_with(8);
  exceptions.priority[armv8m::exc_systick]           = 0x48;
  exceptions.nonsecure_priority[armv8m::exc_systick] = 0x48;
  exceptions.priority[17]                            = 0x48;
  auto const bf  = with(tz, [](auto& c) { c.bfhfnmins = true; });
  auto const pri = [&](armv8m::security_config const& c, std::uint32_t n, security s, bool g) {
    return armv8m::exception_priority(exceptions, c, n, s, g);
  };
  CHECK(pri(tz, armv8m::exc_hardfault, security::secure, true) == -1);
  CHECK(pri(bf, armv8m::exc_hardfault, security::secure, true) == -3);
  CHECK(pri(bf, armv8m::exc_hardfault, security::nonsecure, true) == -1);
  CHECK(pri(tz, armv8m::exc_nmi, security::secure, true) == -2);
  CHECK(pri(bf, armv8m::exc_nmi, security::nonsecure, true) == -2);
  auto const grouped = with(tz, [](auto& c) {
    c.prigroup           = 5;
    c.prigroup_nonsecure = 4;
  });
  CHECK(pri(grouped, armv8m::exc_systick, security::secure, true) == 0x40);
  CHECK(pri(grouped, armv8m::exc_systick, security::nonsecure, true) == 0x40);
  CHECK(pri(grouped, armv8m::exc_systick, security::nonsecure, false) == 0x48);
  auto const restricted = with(grouped, [](auto& c) { c.pris = true; });
  CHECK(pri(restricted, armv8m::exc_systick, security::nonsecure, true) == 0xA0);
  CHECK(pri(restricted, armv8m::exc_systick, security::nonsecure, false) == 0xA4);
  CHECK(pri(restricted, armv8m::exc_systick, security::secure, true) == 0x40);
  CHECK(pri(restricted, 17, security::nonsecure, true) == 0xA0);
  CHECK(pri(restricted, armv8m::exc_hardfault, security::nonsecure, true) == -1);
}

TEST_CASE("execution_priority follows ExecutionPriority() lines 9-56 for both banks' masks")
{
  auto       exceptions = exceptions_with(8);
  auto const bf         = with(tz, [](auto& c) { c.bfhfnmins = true; });
  auto const restricted = with(tz, [](auto& c) { c.pris = true; });
  auto const run        = [&](armv8m::security_config const& c, armv8m::masks s, armv8m::masks ns) {
    return armv8m::execution_priority(exceptions, c, s, ns);
  };
  CHECK(run(tz, {}, {}) == 256);
  CHECK(run(tz, {.faultmask = true}, {}) == -1);
  CHECK(run(bf, {.faultmask = true}, {}) == -3);
  CHECK(run(tz, {}, {.faultmask = true}) == 0);
  CHECK(run(restricted, {}, {.faultmask = true}) == 0x80);
  CHECK(run(bf, {}, {.faultmask = true}) == -1);
  CHECK(run(tz, {}, {.primask = true}) == 0);
  CHECK(run(restricted, {}, {.primask = true}) == 0x80);
  CHECK(run(restricted, {.primask = true}, {}) == 0);
  CHECK(run(tz, {}, {.basepri = 0x40}) == 0x40);
  CHECK(run(restricted, {}, {.basepri = 0x40}) == 0xA0);
  CHECK(run(restricted, {.basepri = 0x90}, {.basepri = 0x40}) == 0x90);
  auto const ns_grouped = with(tz, [](auto& c) { c.prigroup_nonsecure = 5; });
  CHECK(run(ns_grouped, {}, {.basepri = 0x48}) == 0x40);
  exceptions.nonsecure_priority[armv8m::exc_pendsv] = 0x20;
  exceptions.nonsecure_active                       = 1u << armv8m::exc_pendsv;
  CHECK(run(tz, {}, {}) == 0x20);
  CHECK(run(restricted, {}, {}) == 0x90);
  CHECK(run({}, {}, {}) == 256);
  armv8m::put_bit(exceptions.active, armv8m::exc_hardfault, true);
  CHECK(run(bf, {}, {}) == -3);
  CHECK(run(tz, {}, {}) == -1);
  exceptions.active[0]        = 0;
  exceptions.nonsecure_active = 1u << armv8m::exc_hardfault;
  CHECK(run(bf, {}, {}) == -1);
}

TEST_CASE("without TrustZone the banked execution_priority equals the one-bank one")
{
  std::mt19937_64 random{0x0600'a001u};
  for(int round = 0; round < 2000; ++round)
  {
    auto exceptions = exceptions_with(40);
    for(auto& byte : exceptions.priority)
    {
      byte = static_cast<std::uint8_t>(random() & 0xf0u);
    }
    for(auto& word : exceptions.active)
    {
      word = static_cast<std::uint32_t>(random()) & static_cast<std::uint32_t>(random());
    }
    exceptions.nonsecure_active  = static_cast<std::uint32_t>(random());
    auto const          prigroup = static_cast<std::uint32_t>(random() % 8);
    armv8m::masks const held{
        .primask   = (random() & 7u) == 0,
        .basepri   = static_cast<std::uint8_t>((random() & 1u) != 0 ? random() & 0xf0u : 0u),
        .faultmask = (random() & 7u) == 0,
    };
    armv8m::masks const other{.primask = true, .basepri = 0x10, .faultmask = true};
    CAPTURE(round);
    CHECK(
        armv8m::execution_priority(exceptions, {.prigroup = prigroup}, held, other)
        == armv8m::execution_priority(exceptions, prigroup, held));
  }
}

TEST_CASE("execution_priority over active exceptions in every word equals a scan of each number")
{
  std::mt19937_64 random{0x1d1e'5b17u};
  for(int round = 0; round < 2000; ++round)
  {
    auto exceptions = exceptions_with(110);
    for(auto& byte : exceptions.priority)
    {
      byte = static_cast<std::uint8_t>(random() & 0xf0u);
    }
    for(auto& byte : exceptions.nonsecure_priority)
    {
      byte = static_cast<std::uint8_t>(random() & 0xf0u);
    }
    for(auto& word : exceptions.targets_nonsecure)
    {
      word = static_cast<std::uint32_t>(random());
    }
    auto const word_set = static_cast<std::size_t>(random() % exceptions.active.size());
    exceptions.active[word_set] =
        static_cast<std::uint32_t>(random()) & static_cast<std::uint32_t>(random());
    if((random() & 1u) != 0)
    {
      exceptions.active[random() % exceptions.active.size()] |=
          1u << static_cast<std::uint32_t>(random() % 32);
    }
    exceptions.nonsecure_active = static_cast<std::uint32_t>(random())
                                & static_cast<std::uint32_t>(random())
                                & static_cast<std::uint32_t>(random());
    auto const config           = with(tz, [&](auto& c) {
      c.trustzone          = (random() & 3u) != 0;
      c.bfhfnmins          = (random() & 1u) != 0;
      c.pris               = (random() & 1u) != 0;
      c.prigroup           = static_cast<std::uint32_t>(random() % 8);
      c.prigroup_nonsecure = static_cast<std::uint32_t>(random() % 8);
    });
    auto const count            = static_cast<std::uint32_t>(exceptions.priority.size());
    auto       one              = 256;
    auto       raw              = 256;
    for(std::uint32_t number = 1; number < count; ++number)
    {
      if(armv8m::test_bit(exceptions.active, number))
      {
        one = std::min(
            one, armv8m::group_priority(armv8m::priority_of(exceptions, number), config.prigroup));
        auto const state =
            armv8m::banked(number)
                ? security::secure
                : armv8m::exception_target(exceptions, config, number, security::secure);
        raw = std::min(raw, armv8m::exception_priority(exceptions, config, number, state, true));
      }
    }
    if(config.trustzone)
    {
      for(std::uint32_t number = 1; number < 16; ++number)
      {
        if(armv8m::banked(number) and ((exceptions.nonsecure_active >> number) & 1u) != 0)
        {
          raw = std::min(
              raw,
              armv8m::exception_priority(exceptions, config, number, security::nonsecure, true));
        }
      }
    }
    CAPTURE(round);
    CAPTURE(word_set);
    CHECK(armv8m::execution_priority(exceptions, config.prigroup, {}) == one);
    CHECK(armv8m::execution_priority(exceptions, config, {}, {}) == raw);
  }
}

TEST_CASE("execution_priority skips bit 0 and reads no word past a short active vector")
{
  auto exceptions        = exceptions_with(110);
  exceptions.priority[0] = 0;
  exceptions.active[0]   = 1;
  CHECK(armv8m::execution_priority(exceptions, 0, {}) == 256);
  CHECK(armv8m::execution_priority(exceptions, tz, {}, {}) == 256);
  exceptions.priority[32] = 0x20;
  exceptions.active[1]    = 1;
  CHECK(armv8m::execution_priority(exceptions, 0, {}) == 0x20);
  CHECK(armv8m::execution_priority(exceptions, tz, {}, {}) == 0x20);
  exceptions.priority[armv8m::exc_systick] = 0x60;
  exceptions.active                        = {1u << armv8m::exc_systick};
  CHECK(armv8m::execution_priority(exceptions, 0, {}) == 0x60);
  CHECK(armv8m::execution_priority(exceptions, tz, {}, {}) == 0x60);
}

TEST_CASE("without TrustZone EXC_RETURN keeps S, DCRS and ES set for the six entry cases")
{
  using armv8m::encode_exc_return;
  CHECK(encode_exc_return({.thread = true, .basic_frame = true}, {}) == 0xFFFFFFF9);
  CHECK(
      encode_exc_return({.thread = true, .process_stack = true, .basic_frame = true}, {})
      == 0xFFFFFFFD);
  CHECK(encode_exc_return({.basic_frame = true}, {}) == 0xFFFFFFF1);
  CHECK(encode_exc_return({.thread = true}, {}) == 0xFFFFFFE9);
  CHECK(encode_exc_return({.thread = true, .process_stack = true}, {}) == 0xFFFFFFED);
  CHECK(encode_exc_return({}, {}) == 0xFFFFFFE1);
  CHECK(
      encode_exc_return(
          {.thread = true, .basic_frame = true},
          {.secure_background = true, .secure_exception = false})
      == 0xFFFFFFF8);
  CHECK(
      armv8m::decode_exc_security(0xFFFFFFB8)
      == armv8m::exc_return_security{
          .secure_background = false, .default_callee = true, .secure_exception = false});
}

TEST_CASE("best_pending over both banks ranks by the target bank's priority, then number, B3.13")
{
  auto exceptions = exceptions_with(8);
  armv8m::put_bit(exceptions.enabled, 17, true);
  armv8m::put_bit(exceptions.pending, 17, true);
  exceptions.priority[17]                            = 0x20;
  exceptions.nonsecure_pending                       = 1u << armv8m::exc_systick;
  exceptions.nonsecure_priority[armv8m::exc_systick] = 0x10;
  CHECK(
      armv8m::best_pending(exceptions, tz)
      == armv8m::pending_exception{.number = armv8m::exc_systick, .state = security::nonsecure});
  auto const restricted = with(tz, [](auto& c) { c.pris = true; });
  CHECK(
      armv8m::best_pending(exceptions, restricted)
      == armv8m::pending_exception{.number = 17, .state = security::secure});
  armv8m::put_bit(exceptions.targets_nonsecure, 17, true);
  exceptions.priority[17] = 0x10;
  CHECK(armv8m::best_pending(exceptions, tz).number == armv8m::exc_systick);
  CHECK(
      armv8m::best_pending(exceptions, restricted)
      == armv8m::pending_exception{.number = armv8m::exc_systick, .state = security::nonsecure});
  exceptions.nonsecure_pending = 0;
  CHECK(
      armv8m::best_pending(exceptions, tz)
      == armv8m::pending_exception{.number = 17, .state = security::nonsecure});
  armv8m::put_bit(exceptions.pending, armv8m::exc_systick, true);
  exceptions.priority[armv8m::exc_systick]           = 0x10;
  exceptions.nonsecure_pending                       = 1u << armv8m::exc_systick;
  exceptions.nonsecure_priority[armv8m::exc_systick] = 0x10;
  CHECK(
      armv8m::best_pending(exceptions, tz)
      == armv8m::pending_exception{.number = armv8m::exc_systick, .state = security::secure});
  exceptions.nonsecure_pending                          = 1u << armv8m::exc_usagefault;
  exceptions.nonsecure_priority[armv8m::exc_usagefault] = 0x10;
  CHECK(
      armv8m::best_pending(exceptions, tz)
      == armv8m::pending_exception{.number = armv8m::exc_usagefault, .state = security::nonsecure});
  CHECK(
      armv8m::best_pending(exceptions, tz, true)
      == armv8m::pending_exception{.number = armv8m::exc_usagefault, .state = security::nonsecure});
  CHECK(armv8m::best_pending(exceptions, armv8m::security_config{}).number == armv8m::exc_systick);
  CHECK(armv8m::any_nonsecure_pending(exceptions));
  CHECK_FALSE(armv8m::any_nonsecure_pending(exceptions_with(8)));
}

TEST_CASE("a Non-secure IRQ at 0 does not preempt a Secure handler at 0x40 with PRIS, B3.13")
{
  auto f = booted();
  seed(f, [](armv8m::state& s) {
    armv8m::put_bit(s.exceptions.active, 17, true);
    s.exceptions.priority[17] = 0x40;
  });
  poke(f, itns0, 1u << 2);
  poke(f, iser0, 1u << 2);
  CHECK(f.module->would_preempt(18));
  poke(f, aircr, pris);
  CHECK_FALSE(f.module->would_preempt(18));
  poke(f, itns0, 0);
  CHECK(f.module->would_preempt(18));
}

TEST_CASE("FAULTMASK_S and an active HardFault_S hold the execution priority at -3 with BFHFNMINS")
{
  auto f = booted();
  engine_write(f, UC_ARM_REG_FAULTMASK_S, 1);
  REQUIRE(engine_read(f, UC_ARM_REG_FAULTMASK_S) == 1);
  CHECK(f.module->would_preempt(armv8m::exc_nmi));
  poke(f, aircr, bfhfnmins);
  CHECK_FALSE(f.module->would_preempt(armv8m::exc_nmi));
  engine_write(f, UC_ARM_REG_FAULTMASK_S, 0);
  CHECK(f.module->would_preempt(armv8m::exc_nmi));
  seed(f, [](armv8m::state& s) {
    armv8m::put_bit(s.exceptions.active, armv8m::exc_hardfault, true);
  });
  CHECK_FALSE(f.module->would_preempt(armv8m::exc_nmi));
  poke(f, aircr, 0x05FA'0000);
  CHECK(f.module->would_preempt(armv8m::exc_nmi));
}

namespace
{
constexpr std::uint16_t movs_r0_1        = 0x2001;
constexpr std::uint16_t msr_faultmask_hi = 0xf380;
constexpr std::uint16_t msr_faultmask_lo = 0x8813;
constexpr std::uint16_t ldr_r0_sp_24     = 0x9806;
constexpr std::uint16_t adds_r0_2        = 0x3002;
constexpr std::uint16_t str_r0_sp_24     = 0x9006;

void faultmask_handler(
    arch_fixture const& f,
    std::uint32_t       number,
    bool                skip  = true,
    bool                pause = false)
{
  poke(f, secure_table + 4 * number, secure_handler | 1u);
  address at = secure_handler;
  if(pause)
  {
    put(f, at, {bkpt});
    at += 2;
  }
  if(skip)
  {
    put(f, at,
        {movs_r0_1, msr_faultmask_hi, msr_faultmask_lo, ldr_r0_sp_24, adds_r0_2, str_r0_sp_24,
         bx_lr});
  }
  else
  {
    put(f, at, {movs_r0_1, msr_faultmask_hi, msr_faultmask_lo, bx_lr});
  }
}
}

TEST_CASE("a Secure HardFault return keeps FAULTMASK_S, DDI0553B DeActivate, with either BFHFNMINS")
{
  for(auto const aircr_value : {std::uint32_t{0x05FA'0000}, bfhfnmins})
  {
    CAPTURE(aircr_value);
    auto f = booted();
    poke(f, aircr, aircr_value);
    tables(f, armv8m::exc_hardfault);
    faultmask_handler(f, armv8m::exc_hardfault);
    put(f, secure_code, {udf, bkpt});
    engine_write(f, UC_ARM_REG_FAULTMASK_NS, 1);
    REQUIRE(run_secure(f, secure_code, 20).reason == stop_reason::user);
    CHECK(ipsr(f) == 0);
    CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_S) == 1);
    CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_NS) == 1);
  }
}

TEST_CASE("a Secure UsageFault return clears FAULTMASK_S, DDI0553B DeActivate for rawPri >= 0")
{
  auto f = booted();
  poke(f, shcsr, usagefault_ena);
  tables(f, armv8m::exc_usagefault);
  faultmask_handler(f, armv8m::exc_usagefault, true, true);
  put(f, secure_code, {udf, bkpt});
  REQUIRE(run_secure(f, secure_code, 40).reason == stop_reason::user);
  REQUIRE(ipsr(f) == armv8m::exc_usagefault);
  engine_write(f, UC_ARM_REG_FAULTMASK_NS, 1);
  REQUIRE(resume(f, 40).reason == stop_reason::user);
  CHECK(ipsr(f) == 0);
  CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_S) == 0);
  CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_NS) == 1);
}

TEST_CASE("a Non-secure UsageFault return clears FAULTMASK_NS and leaves FAULTMASK_S")
{
  auto f = booted();
  open_nonsecure_region(f);
  poke(f, shcsr + scs_ns, usagefault_ena);
  tables(f, armv8m::exc_usagefault);
  poke(f, vtor, ns_table);
  put(f, ns_handler,
      {bkpt, movs_r0_1, msr_faultmask_hi, msr_faultmask_lo, ldr_r0_sp_24, adds_r0_2, str_r0_sp_24,
       bx_lr});
  put(f, ns_code, {udf, bkpt});
  REQUIRE(run_nonsecure(f, ns_code, 8).reason == stop_reason::user);
  REQUIRE(ipsr(f) == armv8m::exc_usagefault);
  engine_write(f, UC_ARM_REG_FAULTMASK_S, 1);
  REQUIRE(resume(f, 40).reason == stop_reason::user);
  CHECK(ipsr(f) == 0);
  CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_NS) == 0);
  CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_S) == 1);
}

TEST_CASE(
    "a HardFault return that faults on unstacking keeps FAULTMASK_S, DeActivate before PopStack")
{
  auto f = booted();
  tables(f, armv8m::exc_hardfault);
  poke(f, secure_table + 4 * armv8m::exc_hardfault, secure_handler | 1u);
  put(f, secure_handler,
      {movs_r0_1, msr_faultmask_hi, msr_faultmask_lo, 0xf240, 0x0000, 0xf2c6, 0x0000, 0xf380,
       0x8808, bx_lr});
  put(f, secure_code, {udf, bkpt});
  auto const stopped = run_secure(f, secure_code, 60);
  REQUIRE(stopped.reason == stop_reason::fault);
  CHECK((f.word(cfsr) & bfsr_unstkerr) != 0);
  CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_S) == 1);
}

TEST_CASE("an NMI return keeps FAULTMASK_S")
{
  auto f = booted();
  tables(f, armv8m::exc_nmi);
  faultmask_handler(f, armv8m::exc_nmi, false);
  poke(f, icsr, 1u << 31);
  put(f, secure_code, {nop, nop, nop, bkpt});
  REQUIRE(run_secure(f, secure_code, 40).reason == stop_reason::user);
  CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_S) == 1);
}

TEST_CASE("a Secure UsageFault escalates to HardFault_S with BFHFNMINS=1, B3.11 RDXYK")
{
  auto f = booted();
  poke(f, aircr, bfhfnmins);
  tables(f, armv8m::exc_hardfault);
  put(f, secure_code, {udf});
  REQUIRE(run_secure(f, secure_code, 3).reason == stop_reason::user);
  CHECK(ipsr(f) == armv8m::exc_hardfault);
  auto const state = saved(f);
  CHECK(armv8m::test_bit(state.exceptions.active, armv8m::exc_hardfault));
  CHECK(state.exceptions.nonsecure_active == 0);
  CHECK((f.word(hfsr) >> 30 & 1u) == 1);
  CHECK((f.word(cfsr) >> 16 & 1u) == 1);
  CHECK_FALSE(f.module->would_preempt(armv8m::exc_nmi));
}

TEST_CASE("a Non-secure UsageFault escalates to HardFault_NS with BFHFNMINS=1, B3.11 RDXYK")
{
  auto f = booted();
  poke(f, aircr, bfhfnmins);
  open_nonsecure_region(f);
  tables(f, armv8m::exc_hardfault);
  poke(f, vtor, ns_table);
  put(f, ns_code, {udf});
  REQUIRE(run_nonsecure(f, ns_code, 3).reason == stop_reason::user);
  CHECK(ipsr(f) == armv8m::exc_hardfault);
  auto const state = saved(f);
  CHECK(state.exceptions.nonsecure_active == 1u << armv8m::exc_hardfault);
  CHECK_FALSE(armv8m::test_bit(state.exceptions.active, armv8m::exc_hardfault));
  CHECK((f.word(cfsr + scs_ns) >> 16 & 1u) == 1);
  CHECK((f.word(cfsr) >> 16 & 1u) == 0);
  CHECK((f.word(hfsr + scs_ns) >> 30 & 1u) == 1);
  CHECK(f.module->would_preempt(armv8m::exc_nmi));
}

TEST_CASE("a Secure BusFault with BFHFNMINS=1 targets Non-secure and escalates to HardFault_NS")
{
  auto f = booted();
  poke(f, aircr, bfhfnmins);
  open_nonsecure_region(f);
  tables(f, armv8m::exc_hardfault);
  put(f, secure_code, {ldr_r1_r0, bkpt});
  f.set("r0", unmapped);
  REQUIRE(run_secure(f, secure_code, 3).reason == stop_reason::user);
  CHECK(ipsr(f) == armv8m::exc_hardfault);
  auto const state = saved(f);
  CHECK(state.exceptions.nonsecure_active == 1u << armv8m::exc_hardfault);
  CHECK_FALSE(armv8m::test_bit(state.exceptions.active, armv8m::exc_hardfault));
  CHECK((f.word(cfsr) >> 9 & 1u) == 1);
  CHECK((f.word(hfsr) >> 30 & 1u) == 1);
}

TEST_CASE("a Non-secure PendSV returns to the Non-secure bank, EXC_RETURN.ES from bit 0, B3.22")
{
  auto f = booted();
  open_nonsecure_region(f);
  tables(f, armv8m::exc_pendsv);
  poke(f, vtor, ns_table);
  put(f, ns_handler, {bx_lr});
  put(f, ns_code, {bkpt});
  poke(f, icsr + scs_ns, 1u << 28);
  REQUIRE(saved(f).exceptions.nonsecure_pending == 1u << armv8m::exc_pendsv);
  REQUIRE(run_nonsecure(f, ns_code, 3).reason == stop_reason::user);
  CHECK(ipsr(f) == 0);
  CHECK(f.reg("pc") == ns_code + 2);
  auto const state = saved(f);
  CHECK(state.exceptions.nonsecure_active == 0);
  CHECK(state.exceptions.nonsecure_pending == 0);
}

TEST_CASE("the handler runs in the state each exception targets, B3.11 RJQMQ, from either state")
{
  struct row
  {
    char const*   name;
    std::uint32_t number;
    address       pend_at;
    std::uint32_t bit;
    bool          bfhfnmins;
    bool          nonsecure_target;
  };
  for(auto const& one : {
          row{"NMI",           armv8m::exc_nmi,        icsr,          1u << 31, false, false},
          row{"NMI BFHFNMINS", armv8m::exc_nmi,        icsr,          1u << 31, true,  true },
          row{"BusFault",      armv8m::exc_busfault,   0xE000'ED24,   1u << 14, false, false},
          row{"BusFault NS",   armv8m::exc_busfault,   0xE000'ED24,   1u << 14, true,  true },
          row{"SVCall_S",      armv8m::exc_svcall,     0xE000'ED24,   1u << 15, false, false},
          row{"SVCall_NS",     armv8m::exc_svcall,     0xE002'ED24,   1u << 15, false, true },
          row{"UsageFault_NS", armv8m::exc_usagefault, 0xE002'ED24,   1u << 12, false, true },
          row{"MemManage_S",   armv8m::exc_memmanage,  0xE000'ED24,   1u << 13, false, false},
          row{"PendSV_NS",     armv8m::exc_pendsv,     icsr + scs_ns, 1u << 28, false, true },
          row{"SysTick_S",     armv8m::exc_systick,    icsr,          1u << 26, false, false},
          row{"IRQ ITNS 0",    16,                     ispr0,         1u << 0,  false, false},
          row{"IRQ ITNS 1",    16,                     ispr0,         1u << 0,  false, true },
  })
  {
    for(auto const from_secure : {true, false})
    {
      CAPTURE(one.name);
      CAPTURE(from_secure);
      auto f = booted();
      if(one.bfhfnmins)
      {
        poke(f, aircr, bfhfnmins);
      }
      open_nonsecure_region(f);
      tables(f, one.number);
      poke(f, iser0, 1);
      if(one.number == 16 and one.nonsecure_target)
      {
        poke(f, itns0, 1);
      }
      put(f, secure_code, {bkpt});
      put(f, ns_code, {bkpt});
      poke(f, one.pend_at, one.bit);
      auto const stopped =
          from_secure ? run_secure(f, secure_code, 2) : run_nonsecure(f, ns_code, 2);
      REQUIRE(stopped.reason == stop_reason::user);
      CHECK(ipsr(f) == one.number);
      CHECK(secure_now(f) == not one.nonsecure_target);
      CHECK(f.reg("pc") == (one.nonsecure_target ? ns_handler : secure_handler) + 2);
    }
  }
}

TEST_CASE(
    "a Secure thread preempted by a Non-secure IRQ stacks the additional state context, B3.19 "
    "B3.20 PushCalleeStack")
{
  for(auto const fp : {false, true})
  {
    CAPTURE(fp);
    auto f = booted();
    open_nonsecure_region(f);
    tables(f, 16);
    put(f, ns_handler, {bkpt, bx_lr});
    put(f, secure_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    if(fp)
    {
      poke(f, cpacr, cpacr_cp10_cp11);
      engine_write(f, UC_ARM_REG_CONTROL_S, engine_read(f, UC_ARM_REG_CONTROL_S) | control_fpca);
    }
    set_registers(f);
    auto const msp  = engine_read(f, UC_ARM_REG_MSP_S);
    auto const size = fp ? 0x68u : 0x20u;
    REQUIRE((msp & 7u) == 0);
    auto const frame_at  = msp - size;
    auto const callee_at = frame_at - 0x28;
    poke(f, ispr0, 1);
    REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
    CHECK_FALSE(secure_now(f));
    CHECK(ipsr(f) == 16);
    CHECK(f.reg("lr") == (fp ? 0xFFFF'FFE8u : 0xFFFF'FFF8u));
    CHECK(engine_read(f, UC_ARM_REG_MSP_S) == callee_at);
    auto const callee = popcorn::testing::words_at(*f.target, callee_at, 10);
    CHECK(callee[0] == (fp ? 0xFEFA'125Au : 0xFEFA'125Bu));
    for(std::uint32_t n = 4; n <= 11; ++n)
    {
      CHECK(callee[n - 2] == 0x100u + n);
    }
    auto const frame = popcorn::testing::words_at(*f.target, frame_at, 8);
    CHECK(frame[0] == 0x100);
    CHECK(frame[4] == 0x10c);
    CHECK(frame[6] == secure_code);
    for(int n = 0; n <= 12; ++n)
    {
      CAPTURE(n);
      CHECK(f.reg(std::format("r{}", n)) == 0);
    }
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == 0);
    CHECK(f.reg("pc") == secure_code + 2);
    CHECK(engine_read(f, UC_ARM_REG_MSP_S) == msp);
    CHECK(((engine_read(f, UC_ARM_REG_CONTROL_S) & control_fpca) != 0) == fp);
    for(int n = 0; n <= 12; ++n)
    {
      CAPTURE(n);
      CHECK(f.reg(std::format("r{}", n)) == 0x100u + static_cast<std::uint32_t>(n));
    }
  }
}

TEST_CASE(
    "a corrupt integrity signature on return to Secure takes the SecureFault on the frame left "
    "in place, PopStack lines 26-36 and HandleExceptionTransitions lines 18-21 and 81-90")
{
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    CAPTURE(policy == fault_policy::stop);
    auto f = booted(policy);
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_securefault);
    poke(f, shcsr, securefault_ena);
    put(f, ns_handler, {bkpt, bx_lr});
    put(f, secure_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    poke(f, ispr0, 1);
    REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
    auto const callee_at = engine_read(f, UC_ARM_REG_MSP_S);
    poke(f, callee_at, 0xFEFA'125Au);
    auto const stopped = resume(f, 2);
    CHECK(f.word(sfsr) == sfsr_invis);
    CHECK(engine_read(f, UC_ARM_REG_MSP_S) == callee_at);
    if(policy == fault_policy::stop)
    {
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::secure);
      CHECK_FALSE(secure_now(f));
      CHECK(ipsr(f) == 16);
      CHECK(f.module->is_active(16));
      continue;
    }
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == armv8m::exc_securefault);
    CHECK(f.reg("pc") == secure_handler + 2);
    CHECK(f.reg("lr") == 0xFFFF'FFD9u);
    CHECK_FALSE(f.module->is_active(16));
  }
}

TEST_CASE(
    "a Non-secure handler returning with EXC_RETURN.ES set takes the Secure SecureFault, the "
    "handler deactivated and CONTROL_NS.SPSEL restored, ValidateExceptionReturn lines 17-38 and "
    "52-60")
{
  for(auto const enabled : {true, false})
  {
    CAPTURE(enabled);
    auto f = booted();
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_securefault);
    tables(f, armv8m::exc_hardfault);
    if(enabled)
    {
      poke(f, shcsr, securefault_ena);
    }
    put(f, secure_handler, {bkpt, bx_lr});
    put(f, ns_handler, {bkpt, bx_lr});
    put(f, ns_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    poke(f, ispr0, 1);
    constexpr address psp = ns_stack - 0x100;
    engine_write(f, UC_ARM_REG_PSP_NS, psp);
    engine_write(f, UC_ARM_REG_CONTROL_NS, control_spsel);
    auto const before = f.target->trace().records().size();
    REQUIRE(run_nonsecure(f, ns_code, 2).reason == stop_reason::user);
    REQUIRE(f.reg("lr") == 0xFFFF'FFBCu);
    f.set("lr", 0xFFFF'FFBDu);
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == (enabled ? armv8m::exc_securefault : armv8m::exc_hardfault));
    CHECK(f.word(sfsr) == sfsr_inver);
    CHECK(((f.word(hfsr) & hfsr_forced) != 0) != enabled);
    CHECK_FALSE(f.module->is_active(16));
    CHECK((engine_read(f, UC_ARM_REG_CONTROL_NS) & control_spsel) != 0);
    CHECK(engine_read(f, UC_ARM_REG_PSP_NS) == psp - 0x20);
    CHECK(f.reg("lr") == 0xFFFF'FFB9u);
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK_FALSE(secure_now(f));
    CHECK(ipsr(f) == 0);
    CHECK(f.reg("pc") == ns_code + 2);
    CHECK(engine_read(f, UC_ARM_REG_PSP_NS) == psp);
    auto const fault =
        static_cast<std::uint16_t>(enabled ? armv8m::exc_securefault : armv8m::exc_hardfault);
    CHECK(
        irq_frames_since(f, before)
        == std::vector<std::tuple<std::uint8_t, std::uint16_t, std::uint32_t>>{
            {1, 16,    psp - 0x20},
            {0, 16,    0         },
            {1, fault, 0         },
            {0, fault, psp - 0x20}
    });
  }
}

TEST_CASE(
    "an INVER return that cannot take a fault under FAULTMASK_S stops as hard with the handler "
    "still active, HandleExceptionTransitions lines 23-60")
{
  auto f = booted();
  open_nonsecure_region(f);
  tables(f, 16);
  put(f, ns_handler, {bkpt, bx_lr});
  put(f, ns_code, {bkpt});
  poke(f, shcsr, securefault_ena);
  poke(f, itns0, 1);
  poke(f, iser0, 1);
  poke(f, ispr0, 1);
  REQUIRE(run_nonsecure(f, ns_code, 2).reason == stop_reason::user);
  auto const msp = engine_read(f, UC_ARM_REG_MSP_NS);
  f.set("lr", 0xFFFF'FFB9u);
  engine_write(f, UC_ARM_REG_FAULTMASK_S, 1);
  auto const stopped = resume(f, 2);
  REQUIRE(stopped.reason == stop_reason::fault);
  CHECK(stopped.fault->kind == popcorn::fault_kind::hard);
  CHECK(f.word(sfsr) == sfsr_inver);
  CHECK_FALSE(secure_now(f));
  CHECK(ipsr(f) == 16);
  CHECK(f.module->is_active(16));
  CHECK(engine_read(f, UC_ARM_REG_FAULTMASK_S) == 1);
  CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == msp);
}

TEST_CASE("a Non-secure thread on PSP_NS preempted by a Secure IRQ, B3.19 and VTOR_S")
{
  auto f = booted();
  open_nonsecure_region(f);
  tables(f, 17);
  put(f, secure_handler, {bkpt, bx_lr});
  put(f, ns_code, {nop, bkpt});
  poke(f, iser0, 1u << 1);
  constexpr address psp = ns_stack - 0x100;
  engine_write(f, UC_ARM_REG_PSP_NS, psp);
  engine_write(f, UC_ARM_REG_CONTROL_NS, control_spsel);
  set_registers(f);
  poke(f, ispr0, 1u << 1);
  auto const before = f.target->trace().records().size();
  REQUIRE(run_nonsecure(f, ns_code, 2).reason == stop_reason::user);
  CHECK(secure_now(f));
  CHECK(ipsr(f) == 17);
  CHECK(f.reg("lr") == 0xFFFF'FFB9u);
  CHECK(engine_read(f, UC_ARM_REG_PSP_NS) == psp - 0x20);
  auto const frame = popcorn::testing::words_at(*f.target, psp - 0x20, 8);
  CHECK(frame[0] == 0x100);
  CHECK(frame[6] == ns_code);
  CHECK(f.reg("r0") == 0x100);
  REQUIRE(resume(f, 4).reason == stop_reason::user);
  CHECK_FALSE(secure_now(f));
  CHECK(ipsr(f) == 0);
  CHECK(f.reg("pc") == ns_code + 4);
  CHECK(engine_read(f, UC_ARM_REG_PSP_NS) == psp);
  CHECK((engine_read(f, UC_ARM_REG_CONTROL_NS) & control_spsel) != 0);
  CHECK(
      irq_frames_since(f, before)
      == std::vector<std::tuple<std::uint8_t, std::uint16_t, std::uint32_t>>{
          {1, 17, psp - 0x20},
          {0, 17, psp - 0x20}
  });
}

TEST_CASE(
    "a Secure thread on PSP_S preempted by a Non-secure IRQ traces the frame below the callee "
    "context at entry and exit, PushCalleeStack lines 8-17")
{
  auto f = booted();
  open_nonsecure_region(f);
  tables(f, 16);
  put(f, ns_handler, {bkpt, bx_lr});
  put(f, secure_code, {nop, bkpt});
  poke(f, itns0, 1);
  poke(f, iser0, 1);
  constexpr address psp = secure_code + 0x1100;
  engine_write(f, UC_ARM_REG_PSP_S, psp);
  engine_write(f, UC_ARM_REG_CONTROL_S, control_spsel);
  set_registers(f);
  poke(f, ispr0, 1);
  auto const before = f.target->trace().records().size();
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  CHECK_FALSE(secure_now(f));
  CHECK(ipsr(f) == 16);
  CHECK(f.reg("lr") == 0xFFFF'FFF8u);
  CHECK(engine_read(f, UC_ARM_REG_PSP_S) == psp - 0x48);
  CHECK(f.word(psp - 0x48) == 0xFEFA'125Bu);
  CHECK(f.word(psp - 0x20 + 0x18) == secure_code);
  REQUIRE(resume(f, 4).reason == stop_reason::user);
  CHECK(secure_now(f));
  CHECK(ipsr(f) == 0);
  CHECK(f.reg("pc") == secure_code + 4);
  CHECK(engine_read(f, UC_ARM_REG_PSP_S) == psp);
  CHECK(
      irq_frames_since(f, before)
      == std::vector<std::tuple<std::uint8_t, std::uint16_t, std::uint32_t>>{
          {1, 16, psp - 0x48},
          {0, 16, psp - 0x48}
  });
}

TEST_CASE(
    "a Non-secure stack in Secure memory takes the SecureFault before any store, or the higher "
    "IRQ first with the SecureFault pending, DerivedLateArrival lines 32-59")
{
  constexpr address secure_stack = secure_code + 0x1100;
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    for(auto const derived_first : {true, false})
    {
      CAPTURE(policy == fault_policy::stop);
      CAPTURE(derived_first);
      auto f = booted(policy);
      open_nonsecure_region(f);
      tables(f, 16);
      tables(f, armv8m::exc_securefault);
      poke(f, shcsr, securefault_ena);
      if(not derived_first)
      {
        poke(f, shpr1, 0x8000'0000u);
      }
      put(f, ns_code, {bkpt});
      for(address at = secure_stack - 0x40; at < secure_stack; at += 4)
      {
        poke(f, at, fill);
      }
      poke(f, itns0, 1);
      poke(f, iser0, 1);
      poke(f, ispr0, 1);
      engine_write(f, UC_ARM_REG_SECURE, 0);
      engine_write(f, UC_ARM_REG_MSP_NS, secure_stack);
      f.set("pc", ns_code | 1u);
      auto const stopped = resume(f, 2);
      CHECK(f.word(sfsr) == (sfsr_auviol | sfsr_sfarvalid));
      CHECK(f.word(sfar) == secure_stack - 0x20);
      for(address at = secure_stack - 0x40; at < secure_stack; at += 4)
      {
        CHECK(f.word(at) == fill);
      }
      if(policy == fault_policy::stop)
      {
        REQUIRE(stopped.reason == stop_reason::fault);
        CHECK(stopped.fault->kind == popcorn::fault_kind::secure);
        CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == secure_stack);
        continue;
      }
      REQUIRE(stopped.reason == stop_reason::user);
      CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == secure_stack - 0x20);
      CHECK(secure_now(f) == derived_first);
      CHECK(ipsr(f) == (derived_first ? armv8m::exc_securefault : 16u));
      CHECK(f.module->is_pending(derived_first ? 16 : armv8m::exc_securefault));
      CHECK(f.reg("lr") == (derived_first ? 0xFFFF'FFB9u : 0xFFFF'FFB8u));
    }
  }
}

TEST_CASE(
    "a Non-secure frame in Secure memory on return takes the SecureFault with SFAR, the frame "
    "left in place, ValidateAddress lines 75-80 for AccType_STACK")
{
  constexpr address secure_stack = secure_code + 0x1100;
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    CAPTURE(policy == fault_policy::stop);
    auto f = booted(policy);
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_securefault);
    poke(f, shcsr, securefault_ena);
    put(f, ns_handler, {bkpt, bx_lr});
    put(f, ns_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    poke(f, ispr0, 1);
    REQUIRE(run_nonsecure(f, ns_code, 2).reason == stop_reason::user);
    for(address at = secure_stack - 0x20; at < secure_stack; at += 4)
    {
      poke(f, at, fill);
    }
    engine_write(f, UC_ARM_REG_MSP_NS, secure_stack - 0x20);
    auto const stopped = resume(f, 2);
    CHECK(f.word(sfsr) == (sfsr_auviol | sfsr_sfarvalid));
    CHECK(f.word(sfar) == secure_stack - 0x20);
    CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == secure_stack - 0x20);
    for(address at = secure_stack - 0x20; at < secure_stack; at += 4)
    {
      CHECK(f.word(at) == fill);
    }
    if(policy == fault_policy::stop)
    {
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::secure);
      CHECK(ipsr(f) == 16);
      CHECK(f.module->is_active(16));
      continue;
    }
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == armv8m::exc_securefault);
    CHECK_FALSE(f.module->is_active(16));
  }
}

TEST_CASE(
    "MSPLIM_NS or PSPLIM_NS above the Non-secure frame takes the Non-secure UsageFault STKOF with "
    "the SP at the limit, or HardFault_S FORCED without USGFAULTENA_NS, and traces the limit as "
    "the frame of a process-stack thread, _SP() lines 23-39 and DerivedLateArrival lines 32-37")
{
  for(auto const process : {false, true})
  {
    for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
    {
      for(auto const enabled : {true, false})
      {
        CAPTURE(process);
        CAPTURE(policy == fault_policy::stop);
        CAPTURE(enabled);
        auto const top   = process ? ns_stack - 0x100 : ns_stack;
        auto const limit = top - 0x10;
        auto const sp_id = process ? UC_ARM_REG_PSP_NS : UC_ARM_REG_MSP_NS;
        auto       f     = booted(policy);
        open_nonsecure_region(f);
        tables(f, 16);
        tables(f, armv8m::exc_usagefault);
        tables(f, armv8m::exc_hardfault);
        if(enabled)
        {
          poke(f, shcsr + scs_ns, usagefault_ena);
        }
        put(f, secure_handler, {bkpt, bx_lr});
        put(f, ns_handler, {bkpt, bx_lr});
        put(f, ns_code, {bkpt});
        poke(f, itns0, 1);
        poke(f, iser0, 1);
        poke(f, ispr0, 1);
        if(process)
        {
          engine_write(f, UC_ARM_REG_PSP_NS, top);
          engine_write(f, UC_ARM_REG_PSP_S, secure_code + 0x1100);
          engine_write(f, UC_ARM_REG_CONTROL_NS, control_spsel);
        }
        engine_write(f, process ? UC_ARM_REG_PSPLIM_NS : UC_ARM_REG_MSPLIM_NS, limit);
        auto const before  = f.target->trace().records().size();
        auto const stopped = run_nonsecure(f, ns_code, 2);
        CHECK((f.word(cfsr + scs_ns) & ufsr_stkof) != 0);
        CHECK((f.word(cfsr) & ufsr_stkof) == 0);
        if(policy == fault_policy::stop)
        {
          REQUIRE(stopped.reason == stop_reason::fault);
          CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
          CHECK(engine_read(f, sp_id) == top);
          continue;
        }
        REQUIRE(stopped.reason == stop_reason::user);
        CHECK(engine_read(f, sp_id) == limit);
        CHECK(secure_now(f) != enabled);
        auto const fault = enabled ? armv8m::exc_usagefault : armv8m::exc_hardfault;
        CHECK(ipsr(f) == fault);
        CHECK(((f.word(hfsr) & hfsr_forced) != 0) != enabled);
        CHECK(f.module->is_pending(16));
        if(not process)
        {
          continue;
        }
        for(std::uint32_t n = 0; n < 8; ++n)
        {
          poke(f, limit + 4 * n, n == 6 ? ns_code : n == 7 ? 0x0100'0000u : 0u);
        }
        poke(f, icpr0, 1);
        REQUIRE(resume(f, 2).reason == stop_reason::user);
        CHECK_FALSE(secure_now(f));
        CHECK(ipsr(f) == 0);
        CHECK(engine_read(f, UC_ARM_REG_PSP_NS) == limit + 0x20);
        CHECK(
            irq_frames_since(f, before)
            == std::vector<std::tuple<std::uint8_t, std::uint16_t, std::uint32_t>>{
                {1, static_cast<std::uint16_t>(fault), limit},
                {0, static_cast<std::uint16_t>(fault), limit}
        });
      }
    }
  }
}

TEST_CASE(
    "a Secure handler returning with ES 0 takes the Secure UsageFault INVPC, or HardFault_S "
    "FORCED without USGFAULTENA_S, ValidateExceptionReturn lines 42-60")
{
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    for(auto const enabled : {true, false})
    {
      CAPTURE(policy == fault_policy::stop);
      CAPTURE(enabled);
      auto f = booted(policy);
      tables(f, 16);
      tables(f, armv8m::exc_usagefault);
      tables(f, armv8m::exc_hardfault);
      if(enabled)
      {
        poke(f, shcsr, usagefault_ena);
      }
      put(f, secure_handler, {bkpt, bx_lr});
      put(f, secure_code, {bkpt});
      poke(f, iser0, 1);
      poke(f, ispr0, 1);
      REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
      REQUIRE(ipsr(f) == 16);
      auto const msp = engine_read(f, UC_ARM_REG_MSP_S);
      f.set("lr", 0xFFFF'FFBCu);
      auto const stopped = resume(f, 2);
      CHECK((f.word(cfsr) & ufsr_invpc) != 0);
      CHECK((f.word(cfsr + scs_ns) & ufsr_invpc) == 0);
      CHECK(engine_read(f, UC_ARM_REG_MSP_S) == msp);
      if(policy == fault_policy::stop)
      {
        REQUIRE(stopped.reason == stop_reason::fault);
        CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
        CHECK(f.module->is_active(16));
        continue;
      }
      REQUIRE(stopped.reason == stop_reason::user);
      CHECK(secure_now(f));
      CHECK(ipsr(f) == (enabled ? armv8m::exc_usagefault : armv8m::exc_hardfault));
      CHECK(((f.word(hfsr) & hfsr_forced) != 0) != enabled);
    }
  }
}

TEST_CASE(
    "a forged stacked IPSR on return to a Secure thread takes the UsageFault of the Secure "
    "background on the frame left in place, PopStack lines 64-71")
{
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    for(auto const enabled : {true, false})
    {
      CAPTURE(policy == fault_policy::stop);
      CAPTURE(enabled);
      auto f = booted(policy);
      open_nonsecure_region(f);
      tables(f, 16);
      tables(f, armv8m::exc_usagefault);
      tables(f, armv8m::exc_hardfault);
      if(enabled)
      {
        poke(f, shcsr, usagefault_ena);
      }
      put(f, ns_handler, {bkpt, bx_lr});
      put(f, secure_code, {bkpt});
      poke(f, itns0, 1);
      poke(f, iser0, 1);
      poke(f, ispr0, 1);
      REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
      REQUIRE_FALSE(secure_now(f));
      auto const callee_at = engine_read(f, UC_ARM_REG_MSP_S);
      auto const frame_at  = callee_at + 0x28;
      poke(f, frame_at + 0x1c, f.word(frame_at + 0x1c) | 3u);
      auto const stopped = resume(f, 2);
      CHECK((f.word(cfsr) & ufsr_invpc) != 0);
      CHECK((f.word(cfsr + scs_ns) & ufsr_invpc) == 0);
      CHECK(engine_read(f, UC_ARM_REG_MSP_S) == callee_at);
      if(policy == fault_policy::stop)
      {
        REQUIRE(stopped.reason == stop_reason::fault);
        CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
        CHECK_FALSE(secure_now(f));
        CHECK(f.module->is_active(16));
        continue;
      }
      REQUIRE(stopped.reason == stop_reason::user);
      CHECK(secure_now(f));
      CHECK(ipsr(f) == (enabled ? armv8m::exc_usagefault : armv8m::exc_hardfault));
      CHECK(f.reg("lr") == 0xFFFF'FFD9u);
      CHECK_FALSE(f.module->is_active(16));
    }
  }
}

TEST_CASE(
    "a return fault tail-chains into a higher pending Non-secure IRQ, pushing the additional state "
    "context below the Secure frame, ExceptionTaken lines 20-27 and PushCalleeStack lines 8-17")
{
  auto f = booted();
  open_nonsecure_region(f);
  tables(f, 16);
  tables(f, 17);
  tables(f, armv8m::exc_usagefault);
  poke(f, shcsr, usagefault_ena);
  poke(f, shpr1, 0x0040'0000u);
  poke(f, ipr0, 0x20u);
  put(f, secure_handler, {bkpt, bx_lr});
  put(f, secure_code, {bkpt});
  poke(f, itns0, 1);
  poke(f, iser0, 3);
  poke(f, ispr0, 2);
  set_registers(f);
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  REQUIRE(ipsr(f) == 17);
  auto const frame_at = engine_read(f, UC_ARM_REG_MSP_S);
  poke(f, frame_at + 0x1c, f.word(frame_at + 0x1c) | 3u);
  poke(f, ispr0, 1);
  REQUIRE(f.module->is_pending(16));
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  CHECK_FALSE(secure_now(f));
  CHECK(ipsr(f) == 16);
  CHECK((f.word(cfsr) & ufsr_invpc) != 0);
  CHECK(f.module->is_pending(armv8m::exc_usagefault));
  CHECK_FALSE(f.module->is_active(17));
  CHECK(f.reg("lr") == 0xFFFF'FFF8u);
  CHECK(engine_read(f, UC_ARM_REG_MSP_S) == frame_at - 0x28);
  auto const callee = popcorn::testing::words_at(*f.target, frame_at - 0x28, 10);
  CHECK(callee[0] == 0xFEFA'125Bu);
  for(std::uint32_t n = 4; n <= 11; ++n)
  {
    CHECK(callee[n - 2] == 0x100u + n);
  }
}

TEST_CASE(
    "a Non-secure vector slot in Secure memory takes HardFault_S on the stacked frame, DCRS 0, "
    "and its return takes the IRQ again, ValidateAddress lines 63-69 and DerivedLateArrival "
    "lines 17-31")
{
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    CAPTURE(policy == fault_policy::stop);
    auto f = booted(policy);
    tables(f, 16);
    tables(f, armv8m::exc_hardfault);
    poke(f, vtor + scs_ns, secure_table);
    put(f, secure_handler, {bkpt, bx_lr});
    put(f, secure_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    poke(f, ispr0, 1);
    set_registers(f);
    auto const msp     = engine_read(f, UC_ARM_REG_MSP_S);
    auto const stopped = run_secure(f, secure_code, 2);
    CHECK((f.word(hfsr) & hfsr_vecttbl) != 0);
    CHECK((f.word(hfsr) & hfsr_forced) == 0);
    CHECK(secure_now(f));
    if(policy == fault_policy::stop)
    {
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::hard);
      CHECK(stopped.fault->fault_address == secure_table + 4 * 16);
      CHECK(ipsr(f) == 0);
      continue;
    }
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(ipsr(f) == armv8m::exc_hardfault);
    CHECK(f.module->is_pending(16));
    CHECK_FALSE(f.module->is_active(16));
    CHECK(engine_read(f, UC_ARM_REG_MSP_S) == msp - 0x48);
    CHECK(f.reg("lr") == 0xFFFF'FFD9u);
    for(int n = 0; n <= 12; ++n)
    {
      CAPTURE(n);
      CHECK(f.reg(std::format("r{}", n)) == 0);
    }
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK(ipsr(f) == armv8m::exc_hardfault);
    CHECK(f.word(sfsr) == 0);
    CHECK(engine_read(f, UC_ARM_REG_MSP_S) == msp - 0x48);
  }
}

TEST_CASE(
    "a failed vector read takes the HardFault of the state of the exception being fetched, "
    "HardFault_NS with BFHFNMINS 1, B3.11 RDXYK and DerivedLateArrival lines 17-31")
{
  for(auto const nonsecure_hardfault : {false, true})
  {
    CAPTURE(nonsecure_hardfault);
    auto f = booted();
    open_nonsecure_region(f);
    poke(f, sau_rn, 1);
    poke(f, sau_rb, unmapped);
    poke(f, sau_rl, (unmapped + 0x3e0) | 1u);
    tables(f, armv8m::exc_hardfault);
    poke(f, vtor + scs_ns, unmapped);
    if(nonsecure_hardfault)
    {
      poke(f, aircr, bfhfnmins);
    }
    put(f, secure_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    poke(f, ispr0, 1);
    auto const stopped = run_secure(f, secure_code, 2);
    CHECK((f.word(hfsr) & hfsr_vecttbl) != 0);
    if(nonsecure_hardfault)
    {
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::hard);
      CHECK(stopped.fault->fault_address == unmapped + 4 * armv8m::exc_hardfault);
      continue;
    }
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == armv8m::exc_hardfault);
    CHECK(f.module->is_pending(16));
  }
}

TEST_CASE(
    "a failed NMI vector read locks up as a hard stop at the NMI slot, DerivedLateArrival lines "
    "25-31")
{
  auto f = booted();
  tables(f, armv8m::exc_hardfault);
  poke(f, vtor, unmapped);
  put(f, secure_code, {bkpt});
  f.module->set_nmi_line(true);
  auto const stopped = run_secure(f, secure_code, 2);
  REQUIRE(stopped.reason == stop_reason::fault);
  CHECK(stopped.fault->kind == popcorn::fault_kind::hard);
  CHECK(stopped.fault->fault_address == unmapped + 4 * armv8m::exc_nmi);
  CHECK((f.word(hfsr) & hfsr_vecttbl) != 0);
  CHECK(ipsr(f) == 0);
}

TEST_CASE(
    "a Non-secure unaligned LDREX is a Non-secure UsageFault UNALIGNED, or HardFault_S FORCED "
    "without USGFAULTENA_NS, B3.11 RJQMQ and B3.27")
{
  for(auto const enabled : {true, false})
  {
    CAPTURE(enabled);
    auto f = booted();
    open_nonsecure_region(f);
    tables(f, armv8m::exc_usagefault);
    tables(f, armv8m::exc_hardfault);
    if(enabled)
    {
      poke(f, 0xE000'ED24 + scs_ns, 1u << 18);
    }
    put(f, ns_code, {0xe850, 0x1f00, bkpt});
    f.set("r0", ns_base + 0x601);
    REQUIRE(run_nonsecure(f, ns_code, 3).reason == stop_reason::user);
    CHECK(ipsr(f) == (enabled ? armv8m::exc_usagefault : armv8m::exc_hardfault));
    CHECK(secure_now(f) != enabled);
    CHECK(f.reg("pc") == (enabled ? ns_handler : secure_handler) + 2);
    CHECK((f.word(cfsr + scs_ns) >> 24 & 1u) == 1);
    CHECK((f.word(cfsr) >> 24 & 1u) == 0);
    CHECK((f.word(hfsr) >> 30 & 1u) == (enabled ? 0u : 1u));
  }
}

TEST_CASE("the NMI line runs the Non-secure NMI with BFHFNMINS=1 and pends again on return")
{
  auto f = booted();
  poke(f, aircr, bfhfnmins);
  open_nonsecure_region(f);
  tables(f, armv8m::exc_nmi);
  put(f, ns_handler, {bkpt, bx_lr});
  put(f, secure_code, {bkpt});
  f.module->set_nmi_line(true);
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  CHECK(ipsr(f) == armv8m::exc_nmi);
  CHECK_FALSE(secure_now(f));
  CHECK(armv8m::test_bit(saved(f).exceptions.active, armv8m::exc_nmi));
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  CHECK(ipsr(f) == armv8m::exc_nmi);
  CHECK_FALSE(secure_now(f));
  CHECK(f.reg("pc") == ns_handler + 2);
  f.module->set_nmi_line(false);
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  CHECK(ipsr(f) == 0);
  CHECK(secure_now(f));
  CHECK(f.reg("pc") == secure_code + 2);
  auto const state = saved(f).exceptions;
  CHECK_FALSE(armv8m::test_bit(state.active, armv8m::exc_nmi));
  CHECK(state.nonsecure_active == 0);
}

TEST_CASE("sleep-on-exit reads the SCR of the state returned to, B3.22 ExceptionReturn line 66")
{
  for(auto const nonsecure_scr : {true, false})
  {
    CAPTURE(nonsecure_scr);
    auto f = booted();
    open_nonsecure_region(f);
    tables(f, 16);
    put(f, ns_handler, {bx_lr});
    put(f, ns_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    poke(f, nonsecure_scr ? scr + scs_ns : scr, 1u << 1);
    poke(f, ispr0, 1);
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    engine_write(f, UC_ARM_REG_SECURE, 0);
    f.set("pc", ns_code | 1u);
    std::ignore = f.run({.max_instructions = icount{4}});
    CHECK(f.module->idle() == nonsecure_scr);
  }
}

namespace
{
constexpr std::uint32_t fpccr_ts        = 1u << 26;
constexpr std::uint32_t fpccr_s         = 1u << 2;
constexpr std::uint32_t fpccr_lspact    = 1u << 0;
constexpr address       nsacr           = 0xE000'ED8C;
constexpr std::uint32_t nsacr_cp10_cp11 = 0x0C00;
constexpr std::uint32_t sfsr_lserr      = 1u << 7;
constexpr std::uint32_t ufsr_nocp       = 1u << 19;

auto pattern(int n) -> std::uint32_t
{
  return 0x4100'0000u + static_cast<std::uint32_t>(n);
}

void load_s_registers(arch_fixture const& f)
{
  for(int n = 0; n < 32; ++n)
  {
    f.set(std::format("s{}", n), pattern(n));
  }
}

auto vmov_s_r0(int n) -> std::array<std::uint16_t, 2>
{
  return {
      static_cast<std::uint16_t>(0xee00u | static_cast<unsigned>(n >> 1)),
      static_cast<std::uint16_t>(0x0a10u | (static_cast<unsigned>(n & 1) << 7))};
}

void put_clobber(arch_fixture const& f, address at)
{
  for(int n = 0; n < 32; ++n)
  {
    auto const insn = vmov_s_r0(n);
    put(f, at + 4 * static_cast<address>(n), {insn[0], insn[1]});
  }
  put(f, at + 0x80, {bkpt, bx_lr});
}

constexpr std::uint16_t vmov_s0_r2  = 0xee00;
constexpr std::uint16_t vmov_s0_r2b = 0x2a10;
constexpr std::uint16_t sub_sp_0x88 = 0xb0a2;
constexpr std::uint16_t vlstm_sp    = 0xec2d;
constexpr std::uint16_t vlxxm_tail  = 0x0a00;
constexpr std::uint16_t blxns_r3    = 0x479c;
constexpr std::uint16_t vlldm_sp    = 0xec3d;

void fill_below(arch_fixture const& f, address top, std::uint32_t bytes)
{
  for(address at = top - bytes; at < top; at += 4)
  {
    poke(f, at, fill);
  }
}
}

TEST_CASE(
    "SHCSR_S.SECUREFAULTENA and SECUREFAULTPENDED are Secure-only under TrustZone, D1.2 SHCSR")
{
  auto f = booted();
  poke(f, shcsr, (1u << 19) | (1u << 20));
  CHECK((f.word(shcsr) & ((1u << 19) | (1u << 20))) == ((1u << 19) | (1u << 20)));
  CHECK((f.word(shcsr + scs_ns) & ((1u << 19) | (1u << 20))) == 0);
  CHECK(saved(f).scs.shcsr_enables == 1u << 19);
  CHECK(armv8m::test_bit(saved(f).exceptions.pending, armv8m::exc_securefault));
  poke(f, shcsr, 0);
  CHECK_FALSE(armv8m::test_bit(saved(f).exceptions.pending, armv8m::exc_securefault));
  arch_fixture plain{popcorn::testing::m33(), "scs", core::machine_options{}};
  REQUIRE(plain.run_to_stop().reason == stop_reason::user);
  poke(plain, shcsr, (1u << 19) | (1u << 20));
  CHECK((plain.word(shcsr) & ((1u << 19) | (1u << 20))) == 0);
}

TEST_CASE(
    "a VLSTM with LSPACT set in the bank FPCCR_S.S selects is a SecureFault LSERR, C2.4.368 "
    "lines 12-16, escalated to HardFault_S without SECUREFAULTENA, B3.12")
{
  for(auto const policy : {fault_policy::stop, fault_policy::enter_handler})
  {
    for(auto const enabled : {false, true})
    {
      CAPTURE(policy == fault_policy::stop);
      CAPTURE(enabled);
      auto f = booted(policy);
      poke(f, aircr, bfhfnmins);
      poke(f, cpacr, cpacr_cp10_cp11);
      tables(f, armv8m::exc_hardfault);
      tables(f, armv8m::exc_securefault);
      if(enabled)
      {
        poke(f, shcsr, 1u << 19);
      }
      put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, bkpt});
      REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
      engine_write(
          f, UC_ARM_REG_FPCCR_S, engine_read(f, UC_ARM_REG_FPCCR_S) | fpccr_s | fpccr_lspact);
      constexpr address after = secure_code + 0x10;
      put(f, after, {vlstm_sp, vlxxm_tail, bkpt});
      auto const stopped = run_secure(f, after, 2);
      CHECK((f.word(sfsr) & sfsr_lserr) != 0);
      if(policy == fault_policy::stop)
      {
        REQUIRE(stopped.reason == stop_reason::fault);
        CHECK(stopped.fault->kind == popcorn::fault_kind::secure);
        CHECK((stopped.fault->status & sfsr_lserr) != 0);
        continue;
      }
      REQUIRE(stopped.reason == stop_reason::user);
      CHECK(secure_now(f));
      CHECK(f.reg("pc") == secure_handler + 2);
      CHECK(ipsr(f) == (enabled ? armv8m::exc_securefault : armv8m::exc_hardfault));
      CHECK((f.word(hfsr) >> 30 & 1u) == (enabled ? 0u : 1u));
      CHECK(f.module->would_preempt(armv8m::exc_nmi) == enabled);
    }
  }
}

TEST_CASE(
    "VLSTM before a BLXNS saves S0-S15 and FPSCR, S16-S31 with FPCCR_S.TS, and clears them, "
    "VLLDM after FNC_RETURN restores them, C2.4.368, C2.4.367 and B3.19")
{
  for(auto const ts : {false, true})
  {
    CAPTURE(ts);
    auto f = booted();
    open_nonsecure_region(f);
    poke(f, cpacr, cpacr_cp10_cp11);
    poke(f, nsacr, nsacr_cp10_cp11);
    poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
    if(ts)
    {
      poke(f, fpccr, f.word(fpccr) | fpccr_ts);
    }
    auto const sp   = engine_read(f, UC_ARM_REG_MSP_S);
    auto const area = sp - 0x88;
    fill_below(f, sp, 0x88);
    put_clobber(f, ns_code);
    put(f, secure_code,
        {vmov_s0_r2, vmov_s0_r2b, sub_sp_0x88, vlstm_sp, vlxxm_tail, bkpt, blxns_r3, vlldm_sp,
         vlxxm_tail, bkpt});
    load_s_registers(f);
    f.set("r2", pattern(0));
    f.set("r3", ns_code);
    f.set("r0", 0xDEAD'0000);
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
    for(int n = 0; n < 32; ++n)
    {
      CAPTURE(n);
      CHECK(f.reg(std::format("s{}", n)) == (ts ? 0u : pattern(n)));
    }
    REQUIRE(resume(f, 40).reason == stop_reason::user);
    REQUIRE(f.reg("pc") == ns_code + 0x82);
    CHECK_FALSE(secure_now(f));
    auto const saved_area = popcorn::testing::words_at(*f.target, area, 0x88 / 4);
    for(int n = 0; n < 16; ++n)
    {
      CAPTURE(n);
      CHECK(saved_area[static_cast<std::size_t>(n)] == pattern(n));
    }
    for(int n = 0; n < 16; ++n)
    {
      CAPTURE(n);
      CHECK(saved_area[static_cast<std::size_t>(0x12 + n)] == (ts ? pattern(16 + n) : fill));
    }
    REQUIRE(resume(f, 6).reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(f.reg("pc") == secure_code + 20);
    for(int n = 0; n < 32; ++n)
    {
      CAPTURE(n);
      CHECK(f.reg(std::format("s{}", n)) == (n < 16 or ts ? pattern(n) : 0xDEAD'0000u));
    }
  }
}

TEST_CASE(
    "a hard-float cmse_nonsecure_call saves d8-d15 with VPUSH on the Secure stack only and "
    "restores them with VPOP after FNC_RETURN, B3.19 and C2.4.368")
{
  auto f = booted(fault_policy::enter_handler, "cmse");
  open_nonsecure_region(f);
  poke(f, cpacr, cpacr_cp10_cp11);
  poke(f, nsacr, nsacr_cp10_cp11);
  poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
  put_clobber(f, ns_code);
  fill_below(f, ns_stack, 0x100);
  engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
  poke(f, popcorn::testing::sym("cmse", "cmse_callee"), ns_code | 1u);
  load_s_registers(f);
  f.set("r0", 0xDEAD'0000);
  REQUIRE(
      run_secure(f, popcorn::testing::sym("cmse", "cmse_call") & ~1u, 80).reason
      == stop_reason::user);
  REQUIRE(f.reg("pc") == ns_code + 0x82);
  CHECK_FALSE(secure_now(f));
  auto const        msp_s   = armv8m::read_bank(engine_of(f), security::secure).msp;
  constexpr address ram_end = 0x200C'0000;
  REQUIRE(msp_s < ram_end);
  auto const stack = popcorn::testing::words_at(
      *f.target, msp_s, std::min<std::size_t>(0x40, (ram_end - msp_s) / 4));
  auto const found = std::ranges::search(
      stack, std::views::iota(16, 32) | std::views::transform([](int n) { return pattern(n); }));
  CHECK_FALSE(found.empty());
  auto const ns_words = popcorn::testing::words_at(*f.target, ns_stack - 0x100, 0x40);
  CHECK(std::ranges::all_of(ns_words, [](std::uint32_t word) { return word == fill; }));
  CHECK(f.reg("s16") == f.reg("r0"));
  REQUIRE(resume(f, 40).reason == stop_reason::user);
  CHECK(secure_now(f));
  CHECK(f.reg("pc") == (popcorn::testing::sym("cmse", "cmse_call") & ~1u) + 0x58);
  for(int n = 16; n < 32; ++n)
  {
    CAPTURE(n);
    CHECK(f.reg(std::format("s{}", n)) == pattern(n));
  }
}

TEST_CASE(
    "with CPACR_S CP10 0 a Secure VMOV and a VLSTM each take a Secure UsageFault NOCP at their pc "
    "and leave the frame untouched, IsCPEnabled() and C2.4.368 line 6")
{
  for(auto const vmov_granted : {false, true})
  {
    CAPTURE(vmov_granted);
    auto       f  = booted(fault_policy::stop);
    auto const sp = engine_read(f, UC_ARM_REG_MSP_S);
    fill_below(f, sp, 0x88);
    put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, bkpt, sub_sp_0x88, vlstm_sp, vlxxm_tail, bkpt});
    poke(f, cpacr, vmov_granted ? cpacr_cp10_cp11 : 0u);
    auto entry = secure_code;
    if(vmov_granted)
    {
      REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
      REQUIRE((engine_read(f, UC_ARM_REG_CONTROL_S) & control_fpca) != 0);
      poke(f, cpacr, 0);
      entry = secure_code + 6;
    }
    auto const stopped = run_secure(f, entry, 4);
    REQUIRE(stopped.reason == stop_reason::fault);
    CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
    CHECK(f.reg("pc") == (vmov_granted ? secure_code + 8 : secure_code));
    CHECK((f.word(cfsr) & ufsr_nocp) != 0);
    CHECK((f.word(cfsr + scs_ns) & ufsr_nocp) == 0);
    auto const area = popcorn::testing::words_at(*f.target, sp - 0x88, 0x88 / 4);
    CHECK(std::ranges::all_of(area, [](std::uint32_t word) { return word == fill; }));
  }
}

TEST_CASE(
    "a Secure FP background with FPCCR_S.TS stacks S16-S31 after the extended frame and clears "
    "the FP registers, PushStack lines 9-80")
{
  auto f = booted();
  open_nonsecure_region(f);
  tables(f, 16);
  put(f, ns_handler, {bkpt, bx_lr});
  put(f, secure_code, {bkpt});
  poke(f, itns0, 1);
  poke(f, iser0, 1);
  poke(f, cpacr, cpacr_cp10_cp11);
  poke(f, fpccr, f.word(fpccr) | fpccr_ts);
  engine_write(f, UC_ARM_REG_CONTROL_S, engine_read(f, UC_ARM_REG_CONTROL_S) | control_fpca);
  load_s_registers(f);
  auto const msp      = engine_read(f, UC_ARM_REG_MSP_S);
  auto const frame_at = msp - 0xA8;
  poke(f, ispr0, 1);
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  CHECK(engine_read(f, UC_ARM_REG_MSP_S) == frame_at - 0x28);
  auto const frame = popcorn::testing::words_at(*f.target, frame_at, 0xA8 / 4);
  for(int n = 0; n < 16; ++n)
  {
    CAPTURE(n);
    CHECK(frame[static_cast<std::size_t>(8 + n)] == pattern(n));
    CHECK(frame[static_cast<std::size_t>(26 + n)] == pattern(16 + n));
  }
  for(int n = 0; n < 32; ++n)
  {
    CAPTURE(n);
    CHECK(f.reg(std::format("s{}", n)) == 0);
  }
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  CHECK(f.reg("pc") == secure_code + 2);
  CHECK(engine_read(f, UC_ARM_REG_MSP_S) == msp);
  for(int n = 0; n < 32; ++n)
  {
    CAPTURE(n);
    CHECK(f.reg(std::format("s{}", n)) == pattern(n));
  }
}

TEST_CASE(
    "a Secure IRQ preempting a Non-secure handler records CONTROL_S.SPSEL in EXC_RETURN with "
    "Mode 0 and returns, ExceptionTaken lines 30-35")
{
  auto f = booted();
  open_nonsecure_region(f);
  tables(f, 16);
  poke(f, secure_table + 4 * 17, secure_handler | 1u);
  put(f, ns_handler, {bkpt, bx_lr});
  put(f, secure_handler, {bkpt, bx_lr});
  put(f, ns_code, {bkpt});
  poke(f, itns0, 1);
  poke(f, iser0, 3);
  poke(f, 0xE000'E400, 0x0000'0040);
  engine_write(f, UC_ARM_REG_CONTROL_S, engine_read(f, UC_ARM_REG_CONTROL_S) | control_spsel);
  poke(f, ispr0, 1);
  REQUIRE(run_nonsecure(f, ns_code, 2).reason == stop_reason::user);
  REQUIRE(ipsr(f) == 16);
  poke(f, ispr0, 2);
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  CHECK(ipsr(f) == 17);
  CHECK(secure_now(f));
  CHECK(f.reg("lr") == 0xFFFF'FFB5u);
  REQUIRE(resume(f, 4).reason == stop_reason::user);
  CHECK(ipsr(f) == 0);
  CHECK_FALSE(secure_now(f));
  CHECK(f.reg("pc") == ns_code + 2);
  CHECK((engine_read(f, UC_ARM_REG_CONTROL_S) & control_spsel) != 0);
}

TEST_CASE(
    "a Non-secure IRQ over Non-secure code with FPCA set and NSACR.CP10 0 stacks a basic frame "
    "and takes the derived UsageFault_S NOCP, no Secure FP register on the Non-secure stack, "
    "PushStack lines 15 and 52-54")
{
  constexpr std::uint32_t secret = 0x5EC0'0001;
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    CAPTURE(policy == fault_policy::stop);
    auto f = booted(policy);
    poke(f, cpacr, cpacr_cp10_cp11);
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_usagefault);
    poke(f, shcsr, usagefault_ena);
    put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, blxns_r3, bkpt});
    put(f, ns_code, {bkpt, 0xe7fe});
    fill_below(f, ns_stack, 0x80);
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    f.set("r2", secret);
    f.set("r3", ns_code);
    REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
    REQUIRE_FALSE(secure_now(f));
    REQUIRE((f.reg("control") & control_fpca) != 0);
    f.set("r2", 0);
    poke(f, ispr0, 1);
    auto const stopped = resume(f, 2);
    CHECK((f.word(cfsr) & ufsr_nocp) != 0);
    CHECK((f.word(cfsr + scs_ns) & ufsr_nocp) == 0);
    auto const stack = popcorn::testing::words_at(*f.target, ns_stack - 0x80, 0x20);
    CHECK(std::ranges::none_of(stack, [](std::uint32_t word) { return word == secret; }));
    CHECK(std::ranges::all_of(std::span{stack}.first(0x18), [](std::uint32_t word) {
      return word == fill;
    }));
    if(policy == fault_policy::stop)
    {
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
      CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == ns_stack);
      CHECK(std::ranges::all_of(stack, [](std::uint32_t word) { return word == fill; }));
      continue;
    }
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == armv8m::exc_usagefault);
    CHECK(f.module->is_pending(16));
    CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == ns_stack - 0x20);
    CHECK(stack[0x18 + 6] == ns_code + 2);
    CHECK(f.reg("lr") == 0xFFFF'FFA9u);
  }
}

TEST_CASE(
    "a Non-secure FP read of S0 with CPACR_NS.CP10 granted and NSACR.CP10 0 takes NOCP to "
    "UsageFault_S, at once from the Non-secure thread, escalated to HardFault_S in a handler that "
    "outranks the derived NOCP, and never sees the Secure value, B3.11 RDXYK and IsCPEnabled() "
    "lines 9-32")
{
  constexpr std::uint32_t secret     = 0x5EC0'0001;
  constexpr std::uint16_t vmov_r0_s0 = 0xee10;
  for(auto const in_handler : {true, false})
  {
    CAPTURE(in_handler);
    auto f = booted();
    poke(f, cpacr, cpacr_cp10_cp11);
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_usagefault);
    tables(f, armv8m::exc_hardfault);
    poke(f, shcsr, usagefault_ena);
    poke(f, shpr1, 0x0080'0000u);
    poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
    REQUIRE(f.word(nsacr) == 0);
    CHECK(f.word(cpacr + scs_ns) == cpacr_cp10_cp11);
    put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, blxns_r3, bkpt});
    if(in_handler)
    {
      put(f, ns_code, {bkpt, 0xe7fe});
    }
    else
    {
      put(f, ns_code, {vmov_r0_s0, 0x0a10, bkpt});
    }
    put(f, ns_handler, {vmov_r0_s0, 0x0a10, bkpt});
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    f.set("r2", secret);
    f.set("r3", ns_code);
    REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
    if(in_handler)
    {
      REQUIRE_FALSE(secure_now(f));
      f.set("r2", 0);
      poke(f, ispr0, 1);
      REQUIRE(resume(f, 4).reason == stop_reason::user);
    }
    CHECK(secure_now(f));
    CHECK(ipsr(f) == (in_handler ? armv8m::exc_hardfault : armv8m::exc_usagefault));
    CHECK(((f.word(hfsr) & hfsr_forced) != 0) == in_handler);
    CHECK((f.word(cfsr) & ufsr_nocp) != 0);
    CHECK((f.word(cfsr + scs_ns) & ufsr_nocp) == 0);
    CHECK(f.reg("r0") != secret);
    CHECK(f.module->is_active(16) == in_handler);
  }
}

TEST_CASE(
    "a Non-secure VMOV that CPACR_NS denies takes UsageFault_NS NOCP whatever NSACR holds, and "
    "one that only NSACR denies takes UsageFault_S, IsCPEnabled() lines 9-32 and "
    "CheckCPEnabled() lines 5-11")
{
  constexpr std::uint32_t one = 0x3F80'0000;
  enum class outcome : std::uint8_t
  {
    runs,
    nonsecure,
    secure
  };
  struct leg
  {
    std::uint32_t cpacr_ns;
    std::uint32_t nsacr_value;
    bool          unprivileged;
    outcome       expected;
  };
  for(auto const& one_leg : {
          leg{0,               0x0C00, false, outcome::nonsecure},
          leg{0,               0,      false, outcome::nonsecure},
          leg{cpacr_cp10_priv, 0x0C00, true,  outcome::nonsecure},
          leg{cpacr_cp10_priv, 0,      true,  outcome::nonsecure},
          leg{cpacr_cp10_priv, 0,      false, outcome::secure   },
          leg{cpacr_cp10_cp11, 0,      false, outcome::secure   },
          leg{cpacr_cp10_priv, 0x0C00, false, outcome::runs     },
  })
  {
    CAPTURE(one_leg.cpacr_ns);
    CAPTURE(one_leg.nsacr_value);
    CAPTURE(one_leg.unprivileged);
    auto f = booted();
    poke(f, cpacr, cpacr_cp10_cp11);
    open_nonsecure_region(f);
    tables(f, armv8m::exc_usagefault);
    poke(f, shcsr, usagefault_ena);
    poke(f, shcsr + scs_ns, usagefault_ena);
    poke(f, cpacr + scs_ns, one_leg.cpacr_ns);
    poke(f, nsacr, one_leg.nsacr_value);
    REQUIRE(f.word(cpacr + scs_ns) == one_leg.cpacr_ns);
    put(f, ns_code, {vmov_s0_r2, vmov_s0_r2b, bkpt});
    engine_write(f, UC_ARM_REG_CONTROL_NS, one_leg.unprivileged ? 1u : 0u);
    f.set("r2", one);
    f.set("s0", 0);
    REQUIRE(run_nonsecure(f, ns_code, 2).reason == stop_reason::user);
    if(one_leg.expected == outcome::runs)
    {
      CHECK(ipsr(f) == 0);
      CHECK(f.reg("pc") == ns_code + 6);
      CHECK(f.reg("s0") == one);
      CHECK((f.word(cfsr) & ufsr_nocp) == 0);
      CHECK((f.word(cfsr + scs_ns) & ufsr_nocp) == 0);
      continue;
    }
    auto const to_secure = one_leg.expected == outcome::secure;
    CHECK(ipsr(f) == armv8m::exc_usagefault);
    CHECK(secure_now(f) == to_secure);
    CHECK(((f.word(cfsr) & ufsr_nocp) != 0) == to_secure);
    CHECK(((f.word(cfsr + scs_ns) & ufsr_nocp) != 0) != to_secure);
    CHECK((f.word(hfsr) & hfsr_forced) == 0);
    CHECK(f.reg("s0") == 0);
  }
}

TEST_CASE(
    "a Secure write to CPACR_NS with NSACR.CP10 0 is stored, reads back from both states and "
    "grants Non-secure FP once NSACR is set, D1.2.14 CPACR and D1.2.181 NSACR")
{
  constexpr std::uint32_t one = 0x3F80'0000;
  auto                    f   = booted();
  open_nonsecure_region(f);
  REQUIRE(f.word(nsacr) == 0);
  poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
  CHECK(f.word(cpacr + scs_ns) == cpacr_cp10_cp11);
  poke(f, nsacr, nsacr_cp10_cp11);
  put(f, ns_code, {ldr_r1_r0, vmov_s0_r2, vmov_s0_r2b, bkpt});
  f.set("r0", cpacr);
  f.set("r1", 0);
  f.set("r2", one);
  f.set("s0", 0);
  REQUIRE(run_nonsecure(f, ns_code, 3).reason == stop_reason::user);
  CHECK(ipsr(f) == 0);
  CHECK(f.reg("pc") == ns_code + 8);
  CHECK(f.reg("r1") == cpacr_cp10_cp11);
  CHECK(f.reg("s0") == one);
}

TEST_CASE(
    "an IRQ over FP code whose CPACR denies CP10 allocates the extended frame, stacks and clears "
    "no FP register and takes the derived UsageFault NOCP of the background state, or stops "
    "under fault_policy::stop, PushStack lines 9-16 and 55-80")
{
  constexpr std::uint32_t secret = 0x5EC0'0001;
  struct leg
  {
    security     background;
    fault_policy policy;
    bool         unprivileged;
  };
  for(auto const& one_leg : {
          leg{security::nonsecure, fault_policy::enter_handler, false},
          leg{security::secure,    fault_policy::enter_handler, false},
          leg{security::nonsecure, fault_policy::stop,          false},
          leg{security::nonsecure, fault_policy::enter_handler, true },
  })
  {
    auto const nonsecure = one_leg.background == security::nonsecure;
    auto const stops     = one_leg.policy == fault_policy::stop;
    CAPTURE(nonsecure);
    CAPTURE(stops);
    CAPTURE(one_leg.unprivileged);
    auto f = booted(one_leg.policy);
    poke(f, cpacr, cpacr_cp10_cp11);
    poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
    poke(f, nsacr, nsacr_cp10_cp11);
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_usagefault);
    poke(f, shcsr, usagefault_ena);
    poke(f, shcsr + scs_ns, usagefault_ena);
    if(not nonsecure)
    {
      poke(f, fpccr, f.word(fpccr) | fpccr_ts);
    }
    put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, nonsecure ? blxns_r3 : bkpt, bkpt});
    put(f, ns_code, {bkpt, 0xe7fe});
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    f.set("r2", secret);
    f.set("r3", ns_code);
    REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
    REQUIRE(secure_now(f) != nonsecure);
    REQUIRE((f.reg("control") & control_fpca) != 0);
    load_s_registers(f);
    if(one_leg.unprivileged)
    {
      engine_write(f, UC_ARM_REG_CONTROL_NS, 1);
    }
    auto const sp_id = nonsecure ? UC_ARM_REG_MSP_NS : UC_ARM_REG_MSP_S;
    auto const top   = engine_read(f, sp_id);
    fill_below(f, top, 0x100);
    poke(f, nonsecure ? cpacr + scs_ns : cpacr, one_leg.unprivileged ? cpacr_cp10_priv : 0u);
    poke(f, ispr0, 1);
    auto const stopped = resume(f, 2);
    CHECK(((f.word(cfsr + scs_ns) & ufsr_nocp) != 0) == nonsecure);
    CHECK(((f.word(cfsr) & ufsr_nocp) != 0) != nonsecure);
    for(int n = 0; n < 32; ++n)
    {
      CAPTURE(n);
      CHECK(f.reg(std::format("s{}", n)) == pattern(n));
    }
    if(stops)
    {
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::usage);
      CHECK(engine_read(f, sp_id) == top);
      auto const area = popcorn::testing::words_at(*f.target, top - 0x100, 0x100 / 4);
      CHECK(std::ranges::all_of(area, [](std::uint32_t word) { return word == fill; }));
      continue;
    }
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(ipsr(f) == armv8m::exc_usagefault);
    CHECK(secure_now(f) != nonsecure);
    CHECK(f.module->is_pending(16));
    auto const size     = nonsecure ? 0x68u : 0xA8u;
    auto const frame_at = top - size;
    CHECK(engine_read(f, sp_id) == (nonsecure ? frame_at : frame_at - 0x28));
    CHECK((f.reg("lr") & (1u << 4)) == 0);
    auto const frame = popcorn::testing::words_at(*f.target, frame_at, size / 4);
    CHECK(frame[6] == (nonsecure ? ns_code + 2 : secure_code + 6));
    CHECK(std::ranges::all_of(std::span{frame}.subspan(8), [](std::uint32_t word) {
      return word == fill;
    }));
  }
}

TEST_CASE(
    "an exception return to an extended frame whose returning state's CPACR denies CP10 takes "
    "that state's UsageFault NOCP on the frame left in place, before the NSACR check, PopStack "
    "lines 109-112 and IsCPEnabled() lines 9-24")
{
  struct leg
  {
    security background;
    bool     clear_nsacr;
    bool     unprivileged;
  };
  for(auto const& one_leg : {
          leg{security::nonsecure, false, false},
          leg{security::nonsecure, true,  false},
          leg{security::secure,    false, false},
          leg{security::nonsecure, false, true },
  })
  {
    auto const nonsecure = one_leg.background == security::nonsecure;
    CAPTURE(nonsecure);
    CAPTURE(one_leg.clear_nsacr);
    CAPTURE(one_leg.unprivileged);
    auto f = booted();
    poke(f, cpacr, cpacr_cp10_cp11);
    poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
    poke(f, nsacr, nsacr_cp10_cp11);
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_usagefault);
    poke(f, shcsr, usagefault_ena);
    poke(f, shcsr + scs_ns, usagefault_ena);
    put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, nonsecure ? blxns_r3 : bkpt, bkpt});
    put(f, ns_code, {bkpt, 0xe7fe});
    put(f, ns_handler, {bkpt, bx_lr});
    put(f, secure_handler, {bkpt, bx_lr});
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, nonsecure ? 1u : 0u);
    poke(f, iser0, 1);
    f.set("r3", ns_code);
    REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
    REQUIRE(secure_now(f) != nonsecure);
    if(one_leg.unprivileged)
    {
      engine_write(f, UC_ARM_REG_CONTROL_NS, 1);
    }
    poke(f, ispr0, 1);
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    REQUIRE(ipsr(f) == 16);
    REQUIRE((f.reg("lr") & 1u << 4) == 0);
    auto const sp_id = nonsecure ? UC_ARM_REG_MSP_NS : UC_ARM_REG_MSP_S;
    auto const frame = engine_read(f, sp_id);
    poke(f, nonsecure ? cpacr + scs_ns : cpacr, one_leg.unprivileged ? cpacr_cp10_priv : 0u);
    if(one_leg.clear_nsacr)
    {
      poke(f, nsacr, 0);
    }
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK(ipsr(f) == armv8m::exc_usagefault);
    CHECK(secure_now(f) != nonsecure);
    CHECK(((f.word(cfsr + scs_ns) & ufsr_nocp) != 0) == nonsecure);
    CHECK(((f.word(cfsr) & ufsr_nocp) != 0) != nonsecure);
    CHECK((f.word(hfsr) & hfsr_forced) == 0);
    CHECK_FALSE(f.module->is_active(16));
    CHECK(engine_read(f, sp_id) == frame);
  }
}

TEST_CASE(
    "a bus error stacking a Non-secure frame takes the derived BusFault STKERR, or HardFault_S "
    "FORCED without BUSFAULTENA, PushStack lines 32-41 and DerivedLateArrival lines 32-37")
{
  constexpr address stack_top = unmapped + 0x200;
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    for(auto const enabled : {true, false})
    {
      CAPTURE(policy == fault_policy::stop);
      CAPTURE(enabled);
      auto f = booted(policy);
      open_nonsecure_region(f);
      poke(f, sau_rn, 1);
      poke(f, sau_rb, unmapped);
      poke(f, sau_rl, (unmapped + 0x3e0) | 1u);
      tables(f, 16);
      tables(f, armv8m::exc_busfault);
      tables(f, armv8m::exc_hardfault);
      if(enabled)
      {
        poke(f, shcsr, busfault_ena);
      }
      put(f, ns_code, {bkpt});
      poke(f, itns0, 1);
      poke(f, iser0, 1);
      poke(f, ispr0, 1);
      engine_write(f, UC_ARM_REG_SECURE, 0);
      engine_write(f, UC_ARM_REG_MSP_NS, stack_top);
      f.set("pc", ns_code | 1u);
      auto const stopped = resume(f, 2);
      CHECK((f.word(cfsr) & bfsr_stkerr) != 0);
      if(policy == fault_policy::stop)
      {
        REQUIRE(stopped.reason == stop_reason::fault);
        CHECK(stopped.fault->kind == popcorn::fault_kind::bus);
        CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == stack_top);
        continue;
      }
      REQUIRE(stopped.reason == stop_reason::user);
      CHECK(secure_now(f));
      CHECK(ipsr(f) == (enabled ? armv8m::exc_busfault : armv8m::exc_hardfault));
      CHECK(((f.word(hfsr) & hfsr_forced) != 0) != enabled);
      CHECK(f.module->is_pending(16));
      CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == stack_top - 0x20);
    }
  }
}

TEST_CASE(
    "a bus error unstacking a Non-secure frame takes the BusFault UNSTKERR on the frame left in "
    "place, PopStack lines 51-58 and HandleExceptionTransitions lines 18-21")
{
  constexpr address stack_top = unmapped + 0x200;
  for(auto const policy : {fault_policy::enter_handler, fault_policy::stop})
  {
    CAPTURE(policy == fault_policy::stop);
    auto f = booted(policy);
    open_nonsecure_region(f);
    poke(f, sau_rn, 1);
    poke(f, sau_rb, unmapped);
    poke(f, sau_rl, (unmapped + 0x3e0) | 1u);
    tables(f, 16);
    tables(f, armv8m::exc_busfault);
    poke(f, shcsr, busfault_ena);
    put(f, ns_handler, {bkpt, bx_lr});
    put(f, ns_code, {bkpt});
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    poke(f, ispr0, 1);
    REQUIRE(run_nonsecure(f, ns_code, 2).reason == stop_reason::user);
    engine_write(f, UC_ARM_REG_MSP_NS, stack_top - 0x20);
    auto const stopped = resume(f, 2);
    CHECK((f.word(cfsr) & bfsr_unstkerr) != 0);
    CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == stack_top - 0x20);
    if(policy == fault_policy::stop)
    {
      REQUIRE(stopped.reason == stop_reason::fault);
      CHECK(stopped.fault->kind == popcorn::fault_kind::bus);
      CHECK(ipsr(f) == 16);
      CHECK(f.module->is_active(16));
      continue;
    }
    REQUIRE(stopped.reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == armv8m::exc_busfault);
    CHECK_FALSE(f.module->is_active(16));
  }
}

namespace
{
constexpr address       sram_end     = 0x200C'0000;
constexpr std::uint32_t secure_fpscr = 0x0340'0000;

class read_denied final : public popcorn::testing::inert_model, public popcorn::periph::bus_firewall
{
public:
  read_denied(popcorn::periph::model_context& ctx, address denied) : denied_{denied}
  {
    ctx.install_firewall(*this);
  }

  auto check_peripheral(std::size_t, popcorn::bus_attrs, popcorn::arch::memory_op)
      -> popcorn::periph::bus_verdict override
  {
    return popcorn::periph::bus_verdict::allow;
  }
  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return true;
  }
  auto check_memory(address at, std::uint8_t, popcorn::bus_attrs, popcorn::arch::memory_op op)
      -> popcorn::periph::bus_verdict override
  {
    return op == popcorn::arch::memory_op::read and at == denied_
             ? popcorn::periph::bus_verdict::bus_error
             : popcorn::periph::bus_verdict::allow;
  }

private:
  address denied_;
};

auto booted_denying(address denied) -> arch_fixture
{
  auto options   = trustzone_options();
  options.faults = fault_policy::enter_handler;
  options.models.emplace(
      "UNMODELLED",
      [denied](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&)
          -> std::shared_ptr<popcorn::periph::model> {
        return std::make_shared<read_denied>(ctx, denied);
      });
  arch_fixture f{m33_trustzone(), "scs", std::move(options)};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  return f;
}

void secure_fp_background(arch_fixture const& f)
{
  poke(f, cpacr, cpacr_cp10_cp11);
  poke(f, nsacr, nsacr_cp10_cp11);
  poke(f, fpccr, f.word(fpccr) | fpccr_ts);
  engine_write(
      f, UC_ARM_REG_CONTROL_S, engine_read(f, UC_ARM_REG_CONTROL_S) | control_fpca | control_sfpa);
  load_s_registers(f);
  f.set("fpscr", secure_fpscr);
  REQUIRE(f.reg("fpscr") == secure_fpscr);
  set_registers(f);
  engine_write(f, UC_ARM_REG_APSR, 0xF800'0000u);
}

void check_fp_cleared(arch_fixture const& f)
{
  for(int n = 0; n < 32; ++n)
  {
    CAPTURE(n);
    CHECK(f.reg(std::format("s{}", n)) == 0);
  }
  CHECK(f.reg("fpscr") == 0);
}

void check_core_cleared(arch_fixture const& f)
{
  for(int n = 0; n <= 12; ++n)
  {
    CAPTURE(n);
    CHECK(f.reg(std::format("r{}", n)) == 0);
  }
  CHECK((f.reg("xpsr") & 0xF800'0000u) == 0);
  CHECK((engine_read(f, UC_ARM_REG_CONTROL_S) & (control_fpca | control_sfpa)) == 0);
}
}

TEST_CASE(
    "a bus error stacking a Secure FP frame for a Non-secure IRQ leaves the SP at the frame and "
    "clears the Secure FP registers, for BusFault_S and for the IRQ that outranks it, PushStack "
    "lines 78-80 and 95, ExceptionTaken lines 23-24")
{
  constexpr address msp      = sram_end + 0x10;
  constexpr address frame_at = msp - 0xA8;
  constexpr address lowest   = frame_at - 0x28;
  for(auto const derived_first : {true, false})
  {
    CAPTURE(derived_first);
    auto f = booted();
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_busfault);
    poke(f, shcsr, busfault_ena);
    if(not derived_first)
    {
      poke(f, shpr1, 0x0000'8000u);
    }
    put(f, ns_handler, {bkpt, bx_lr});
    put(f, secure_code, {bkpt});
    fill_below(f, ns_stack, 0x80);
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    secure_fp_background(f);
    engine_write(f, UC_ARM_REG_MSP_S, msp);
    poke(f, ispr0, 1);
    REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
    CHECK((f.word(cfsr) & bfsr_stkerr) != 0);
    CHECK((f.word(hfsr) & hfsr_forced) == 0);
    check_fp_cleared(f);
    CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == ns_stack);
    auto const ns_words = popcorn::testing::words_at(*f.target, ns_stack - 0x80, 0x20);
    CHECK(std::ranges::all_of(ns_words, [](std::uint32_t word) { return word == fill; }));
    if(derived_first)
    {
      CHECK(secure_now(f));
      CHECK(ipsr(f) == armv8m::exc_busfault);
      CHECK(f.module->is_pending(16));
      CHECK(engine_read(f, UC_ARM_REG_MSP_S) == frame_at);
      CHECK(f.reg("lr") == 0xFFFF'FFE9u);
      CHECK(f.word(frame_at + 0x18) == secure_code);
      continue;
    }
    CHECK_FALSE(secure_now(f));
    CHECK(ipsr(f) == 16);
    CHECK(f.module->is_pending(armv8m::exc_busfault));
    CHECK(engine_read(f, UC_ARM_REG_MSP_S) == lowest);
    CHECK(f.reg("lr") == 0xFFFF'FFE8u);
    check_core_cleared(f);
    CHECK(f.word(lowest) == 0xFEFA'125Au);
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK((f.word(cfsr) & bfsr_unstkerr) != 0);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == armv8m::exc_busfault);
    CHECK(engine_read(f, UC_ARM_REG_MSP_S) == lowest);
  }
}

TEST_CASE(
    "a failed Non-secure IRQ vector read over a Secure FP background enters HardFault_NS with "
    "BFHFNMINS 1 and the Secure registers cleared, B3.11 RDXYK and PushStack lines 78-80")
{
  auto f = booted_denying(ns_table + 4 * 16);
  open_nonsecure_region(f);
  tables(f, 16);
  tables(f, armv8m::exc_hardfault);
  poke(f, aircr, bfhfnmins);
  put(f, secure_code, {bkpt});
  fill_below(f, ns_stack, 0x80);
  engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
  poke(f, itns0, 1);
  poke(f, iser0, 1);
  secure_fp_background(f);
  auto const msp = engine_read(f, UC_ARM_REG_MSP_S);
  poke(f, ispr0, 1);
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  CHECK((f.word(hfsr) & hfsr_vecttbl) != 0);
  CHECK((f.word(hfsr) & hfsr_forced) == 0);
  CHECK_FALSE(secure_now(f));
  CHECK(ipsr(f) == armv8m::exc_hardfault);
  CHECK(f.reg("pc") == ns_handler + 2);
  CHECK(f.module->is_pending(16));
  CHECK(engine_read(f, UC_ARM_REG_MSP_S) == msp - 0xA8 - 0x28);
  CHECK(f.reg("lr") == 0xFFFF'FFE8u);
  check_core_cleared(f);
  check_fp_cleared(f);
  CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == ns_stack);
  auto const ns_words = popcorn::testing::words_at(*f.target, ns_stack - 0x80, 0x20);
  CHECK(std::ranges::all_of(ns_words, [](std::uint32_t word) { return word == fill; }));
}

TEST_CASE(
    "a return to Non-secure with FType 0 and NSACR.CP10 0 takes UsageFault_S NOCP on the frame "
    "left in place after the outranking IRQ of a derived NOCP, PopStack lines 109-112 and "
    "IsCPEnabled lines 20-24")
{
  constexpr std::uint32_t secret = 0x5EC0'0001;
  constexpr address       stack  = ns_stack - 0x100;
  auto                    f      = booted();
  poke(f, cpacr, cpacr_cp10_cp11);
  open_nonsecure_region(f);
  tables(f, 16);
  tables(f, armv8m::exc_usagefault);
  poke(f, shcsr, usagefault_ena);
  poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
  poke(f, shpr1, 0x0080'0000u);
  put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, blxns_r3, bkpt});
  put(f, ns_code, {bkpt, 0xe7fe});
  put(f, ns_handler, {bkpt, bx_lr});
  engine_write(f, UC_ARM_REG_MSP_NS, stack);
  poke(f, itns0, 1);
  poke(f, iser0, 1);
  f.set("r2", secret);
  f.set("r3", ns_code);
  REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
  REQUIRE_FALSE(secure_now(f));
  f.set("r2", 0);
  poke(f, ispr0, 1);
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  REQUIRE(ipsr(f) == 16);
  REQUIRE(f.module->is_pending(armv8m::exc_usagefault));
  REQUIRE(engine_read(f, UC_ARM_REG_MSP_NS) == stack - 0x20);
  REQUIRE((f.reg("lr") & 1u << 4) == 0);
  poke(f, cfsr, ufsr_nocp);
  REQUIRE((f.word(cfsr) & ufsr_nocp) == 0);
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  CHECK(secure_now(f));
  CHECK(ipsr(f) == armv8m::exc_usagefault);
  CHECK((f.word(hfsr) & hfsr_forced) == 0);
  CHECK((f.word(cfsr) & ufsr_nocp) != 0);
  CHECK((f.word(cfsr + scs_ns) & ufsr_nocp) == 0);
  CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == stack - 0x20);
  CHECK_FALSE(f.module->is_active(16));
  CHECK(f.reg("lr") == 0xFFFF'FFA9u);
  CHECK(f.reg("s0") == secret);
}

TEST_CASE(
    "a return to Non-secure from an extended frame after NSACR.CP10 is cleared takes UsageFault_S "
    "NOCP, or HardFault_S FORCED without USGFAULTENA_S, the frame left in place, PopStack lines "
    "109-112")
{
  for(auto const enabled : {true, false})
  {
    CAPTURE(enabled);
    auto f = booted();
    poke(f, cpacr, cpacr_cp10_cp11);
    open_nonsecure_region(f);
    tables(f, 16);
    tables(f, armv8m::exc_usagefault);
    tables(f, armv8m::exc_hardfault);
    if(enabled)
    {
      poke(f, shcsr, usagefault_ena);
    }
    poke(f, cpacr + scs_ns, cpacr_cp10_cp11);
    poke(f, nsacr, nsacr_cp10_cp11);
    put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, blxns_r3, bkpt});
    put(f, ns_code, {bkpt, 0xe7fe});
    put(f, ns_handler, {bkpt, bx_lr});
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    f.set("r3", ns_code);
    REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
    REQUIRE_FALSE(secure_now(f));
    poke(f, ispr0, 1);
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    REQUIRE(ipsr(f) == 16);
    REQUIRE(engine_read(f, UC_ARM_REG_MSP_NS) == ns_stack - 0x68);
    REQUIRE((f.reg("lr") & 1u << 4) == 0);
    poke(f, nsacr, 0);
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK(secure_now(f));
    CHECK(ipsr(f) == (enabled ? armv8m::exc_usagefault : armv8m::exc_hardfault));
    CHECK(((f.word(hfsr) & hfsr_forced) != 0) != enabled);
    CHECK((f.word(cfsr) & ufsr_nocp) != 0);
    CHECK((f.word(cfsr + scs_ns) & ufsr_nocp) == 0);
    CHECK(engine_read(f, UC_ARM_REG_MSP_NS) == ns_stack - 0x68);
    CHECK_FALSE(f.module->is_active(16));
  }
}

TEST_CASE(
    "a return fault of a level IRQ with its line high pends it again and traces its exit before "
    "the fault's entry, as a normal return does, HandleExceptionTransitions lines 18-21")
{
  auto f = booted();
  tables(f, 16);
  tables(f, armv8m::exc_usagefault);
  poke(f, shcsr, usagefault_ena);
  put(f, secure_handler, {bkpt, bx_lr});
  put(f, secure_code, {bkpt});
  poke(f, iser0, 1);
  f.module->set_irq_line(0, true);
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  REQUIRE(ipsr(f) == 16);
  REQUIRE_FALSE(f.module->is_pending(16));
  auto const frame_at = engine_read(f, UC_ARM_REG_MSP_S);
  poke(f, frame_at + 0x1c, f.word(frame_at + 0x1c) | 3u);
  auto const before = f.target->trace().records().size();
  REQUIRE(resume(f, 2).reason == stop_reason::user);
  CHECK(secure_now(f));
  CHECK(ipsr(f) == armv8m::exc_usagefault);
  CHECK((f.word(cfsr) & ufsr_invpc) != 0);
  CHECK_FALSE(f.module->is_active(16));
  CHECK(f.module->is_pending(16));
  auto const                                          records = f.target->trace().records();
  std::vector<std::pair<std::uint8_t, std::uint16_t>> irq;
  for(auto const& record : std::span{records}.subspan(before))
  {
    if(record.kind == core::trace_kind::irq)
    {
      irq.emplace_back(record.flags, record.aux);
    }
  }
  CHECK(
      irq
      == std::vector<std::pair<std::uint8_t, std::uint16_t>>{
          {0, 16                                                },
          {1, static_cast<std::uint16_t>(armv8m::exc_usagefault)}
  });
}

TEST_CASE(
    "a Non-secure entry with FPCA set and NSACR.CP10 0 that faults on its frame sets UFSR_S.NOCP "
    "and takes the frame's AUVIOL, STKERR or STKOF, PushStack lines 44-54 and 84-96")
{
  enum class frame_fault : std::uint8_t
  {
    auviol,
    stkerr,
    stkof
  };
  for(auto const kind : {frame_fault::auviol, frame_fault::stkerr, frame_fault::stkof})
  {
    CAPTURE(static_cast<int>(kind));
    auto f = booted();
    poke(f, cpacr, cpacr_cp10_cp11);
    open_nonsecure_region(f);
    poke(f, sau_rn, 1);
    poke(f, sau_rb, unmapped);
    poke(f, sau_rl, (unmapped + 0x3e0) | 1u);
    tables(f, 16);
    tables(f, armv8m::exc_securefault);
    tables(f, armv8m::exc_busfault);
    tables(f, armv8m::exc_usagefault);
    poke(f, shcsr, securefault_ena | busfault_ena | usagefault_ena);
    poke(f, shcsr + scs_ns, usagefault_ena);
    put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, blxns_r3, bkpt});
    put(f, ns_code, {bkpt, 0xe7fe});
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, 1);
    poke(f, iser0, 1);
    f.set("r3", ns_code);
    REQUIRE(run_secure(f, secure_code, 4).reason == stop_reason::user);
    REQUIRE_FALSE(secure_now(f));
    REQUIRE((f.reg("control") & control_fpca) != 0);
    switch(kind)
    {
      case frame_fault::auviol:
        engine_write(f, UC_ARM_REG_MSP_NS, secure_code + 0x800);
        break;
      case frame_fault::stkerr:
        engine_write(f, UC_ARM_REG_MSP_NS, unmapped + 0x200);
        break;
      case frame_fault::stkof:
        engine_write(f, UC_ARM_REG_MSPLIM_NS, ns_stack - 0x10);
        break;
    }
    poke(f, ispr0, 1);
    REQUIRE(resume(f, 2).reason == stop_reason::user);
    CHECK((f.word(cfsr) & ufsr_nocp) != 0);
    CHECK((f.word(cfsr + scs_ns) & ufsr_nocp) == 0);
    CHECK((f.word(hfsr) & hfsr_forced) == 0);
    CHECK(f.module->is_pending(16));
    switch(kind)
    {
      case frame_fault::auviol:
        CHECK((f.word(sfsr) & sfsr_auviol) != 0);
        CHECK(secure_now(f));
        CHECK(ipsr(f) == armv8m::exc_securefault);
        break;
      case frame_fault::stkerr:
        CHECK((f.word(cfsr) & bfsr_stkerr) != 0);
        CHECK(secure_now(f));
        CHECK(ipsr(f) == armv8m::exc_busfault);
        break;
      case frame_fault::stkof:
        CHECK((f.word(cfsr + scs_ns) & ufsr_stkof) != 0);
        CHECK_FALSE(secure_now(f));
        CHECK(ipsr(f) == armv8m::exc_usagefault);
        break;
    }
  }
}

TEST_CASE("a SecureFault that cannot preempt stops as hard with CFSR as status, SFSR kept apart")
{
  auto f = booted();
  poke(f, cpacr, cpacr_cp10_cp11);
  poke(f, shcsr, 1u << 19);
  put(f, secure_code, {vmov_s0_r2, vmov_s0_r2b, bkpt});
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  engine_write(f, UC_ARM_REG_FPCCR_S, engine_read(f, UC_ARM_REG_FPCCR_S) | fpccr_s | fpccr_lspact);
  engine_write(f, UC_ARM_REG_FAULTMASK_S, 1);
  constexpr address after = secure_code + 0x10;
  put(f, after, {vlstm_sp, vlxxm_tail, bkpt});
  auto const stopped = run_secure(f, after, 2);
  REQUIRE(stopped.reason == stop_reason::fault);
  CHECK(stopped.fault->kind == popcorn::fault_kind::hard);
  CHECK(stopped.fault->status == f.word(cfsr));
  CHECK((stopped.fault->status & sfsr_lserr) == 0);
  CHECK((f.word(sfsr) & sfsr_lserr) != 0);
}

namespace
{
enum class held_bank
{
  none,
  secure_active,
  nonsecure_active,
  both
};

struct deactivate_row
{
  char const*   title;
  bool          bfhfnmins;
  std::uint32_t number;
  held_bank     bank;
  bool          cleared_secure;
  bool          cleared_nonsecure;
};

auto deactivating(deactivate_row const& row, std::uint32_t returning, fault_policy policy)
    -> arch_fixture
{
  auto f = booted(policy);
  if(row.bfhfnmins)
  {
    poke(f, aircr, bfhfnmins);
  }
  tables(f, 16);
  tables(f, armv8m::exc_usagefault);
  poke(f, shcsr, usagefault_ena);
  poke(f, ipr0, 0x40);
  put(f, secure_handler, {bkpt, bx_lr});
  put(f, secure_code, {bkpt});
  poke(f, iser0, 1);
  poke(f, ispr0, 1);
  REQUIRE(run_secure(f, secure_code, 2).reason == stop_reason::user);
  REQUIRE(ipsr(f) == 16);
  seed(f, [&](armv8m::state& s) {
    armv8m::put_bit(s.exceptions.active, 17, true);
    s.exceptions.priority[17] = 0x40;
    if(row.bank == held_bank::secure_active or row.bank == held_bank::both)
    {
      armv8m::put_bit(s.exceptions.active, row.number, true);
    }
    if(row.bank == held_bank::nonsecure_active or row.bank == held_bank::both)
    {
      s.exceptions.nonsecure_active |= 1u << row.number;
    }
  });
  f.set("xpsr", (f.reg("xpsr") & ~std::uint64_t{0x1ff}) | returning);
  REQUIRE(ipsr(f) == returning);
  return f;
}

constexpr std::array deactivate_rows{
    deactivate_row{
                   "no negative priority active clears the returning bit",                     false, 0,                     held_bank::none,          false,
                   false                                                                                                                                           },
    deactivate_row{
                   "HardFault with BFHFNMINS 0, raw -1",                                       false, armv8m::exc_hardfault,
                   held_bank::secure_active,                                                                                                           true,  false},
    deactivate_row{
                   "NMI with BFHFNMINS 0, raw -2",                                             false, armv8m::exc_nmi,       held_bank::secure_active, true,
                   false                                                                                                                                           },
    deactivate_row{
                   "HardFault_S with BFHFNMINS 1, raw -3",                                     true,  armv8m::exc_hardfault,
                   held_bank::secure_active,                                                                                                           true,  false},
    deactivate_row{
                   "HardFault_NS with BFHFNMINS 1, raw -1",                                    true,  armv8m::exc_hardfault,
                   held_bank::nonsecure_active,                                                                                                        false, true },
    deactivate_row{
                   "HardFault_S over HardFault_NS with BFHFNMINS 1, raw -3 leaves the NS bit", true,
                   armv8m::exc_hardfault,                                                                                    held_bank::both,          true,  false},
    deactivate_row{
                   "NMI with BFHFNMINS 1, raw -2",                                             true,  armv8m::exc_nmi,       held_bank::secure_active, true,
                   false                                                                                                                                           },
};
}

TEST_CASE(
    "a banked return with a forged IPSR clears the active bit of the negative raw priority, "
    "DeActivate lines 10-19")
{
  for(auto const& row : deactivate_rows)
  {
    CAPTURE(std::string_view{row.title});
    auto f = deactivating(row, 17, fault_policy::enter_handler);
    REQUIRE(resume(f, 3).reason == stop_reason::user);
    auto const state = saved(f);
    auto const held  = row.number != 0;
    CHECK(armv8m::test_bit(state.exceptions.active, 16));
    CHECK(
        armv8m::test_bit(state.exceptions.active, row.number)
        == (held and row.bank != held_bank::nonsecure_active and not row.cleared_secure));
    CHECK(
        ((state.exceptions.nonsecure_active >> row.number) & 1u)
        == ((row.bank == held_bank::nonsecure_active or row.bank == held_bank::both)
            and not row.cleared_nonsecure));
    CHECK(armv8m::test_bit(state.exceptions.active, 17) == held);
  }
}

TEST_CASE(
    "a return fault from a forged IPSR clears the active bit of the negative raw priority, and "
    "the stop policy restores the active words")
{
  for(auto const& row : deactivate_rows)
  {
    if(row.number == 0)
    {
      continue;
    }
    CAPTURE(std::string_view{row.title});
    if(row.bank != held_bank::both)
    {
      auto f = deactivating(row, 27, fault_policy::enter_handler);
      REQUIRE(resume(f, 3).reason == stop_reason::user);
      REQUIRE(ipsr(f) == armv8m::exc_usagefault);
      auto const state = saved(f);
      CHECK((f.word(cfsr) & ufsr_invpc) != 0);
      CHECK(
          armv8m::test_bit(state.exceptions.active, row.number)
          == (row.bank != held_bank::nonsecure_active and not row.cleared_secure));
      CHECK(
          ((state.exceptions.nonsecure_active >> row.number) & 1u)
          == ((row.bank == held_bank::nonsecure_active or row.bank == held_bank::both)
              and not row.cleared_nonsecure));
    }
    {
      auto       f       = deactivating(row, 27, fault_policy::stop);
      auto const before  = saved(f).exceptions;
      auto const stopped = resume(f, 3);
      REQUIRE(stopped.reason == stop_reason::fault);
      auto const state = saved(f).exceptions;
      CHECK(state.active == before.active);
      CHECK(state.nonsecure_active == before.nonsecure_active);
    }
  }
}

TEST_CASE(
    "an unprivileged access to the system space takes a precise BusFault of the bank BFHFNMINS "
    "names, B8.2 RRTKK and D1.2")
{
  constexpr address       bfar    = 0xE000'ED38;
  constexpr std::uint32_t precise = (1u << 9) | (1u << 15);
  for(auto const bfhfnmins_set : {false, true})
  {
    for(auto const from_secure : {true, false})
    {
      for(auto const write : {false, true})
      {
        CAPTURE(bfhfnmins_set);
        CAPTURE(from_secure);
        CAPTURE(write);
        auto f = booted();
        open_nonsecure_region(f);
        if(bfhfnmins_set)
        {
          poke(f, aircr, bfhfnmins);
        }
        tables(f, armv8m::exc_busfault);
        poke(f, bfhfnmins_set ? shcsr + scs_ns : shcsr, busfault_ena);
        put(f, from_secure ? secure_code : ns_code, {write ? str_r1_r0 : ldr_r1_r0, bkpt});
        auto const target = write ? address{0xE000'E400} : address{0xE000'ED00};
        f.set("r0", target);
        f.set("r1", 0xff);
        if(from_secure)
        {
          engine_write(f, UC_ARM_REG_CONTROL_S, 1);
          REQUIRE(run_secure(f, secure_code, 3).reason == stop_reason::user);
        }
        else
        {
          engine_write(f, UC_ARM_REG_CONTROL_NS, 1);
          REQUIRE(run_nonsecure(f, ns_code, 3).reason == stop_reason::user);
        }
        CHECK(ipsr(f) == armv8m::exc_busfault);
        CHECK(secure_now(f) == not bfhfnmins_set);
        auto const bank = bfhfnmins_set ? scs_ns : 0;
        CHECK((f.word(cfsr + bank) & precise) == precise);
        CHECK(f.word(bfar + bank) == target);
        CHECK((f.word(hfsr + bank) & hfsr_forced) == 0);
        if(write)
        {
          CHECK(f.word(target) == 0);
        }
      }
    }
  }
}

TEST_CASE(
    "a Non-secure access to the SCS_NS alias is RAZ/WI when privileged and takes a precise "
    "BusFault when unprivileged, inferred")
{
  constexpr address       alias_cpuid = 0xE002'ED00;
  constexpr address       bfar        = 0xE000'ED38;
  constexpr std::uint32_t precise     = (1u << 9) | (1u << 15);
  for(auto const unprivileged : {false, true})
  {
    CAPTURE(unprivileged);
    auto f = booted();
    open_nonsecure_region(f);
    tables(f, armv8m::exc_busfault);
    poke(f, shcsr, busfault_ena);
    put(f, ns_code, {ldr_r1_r0, bkpt});
    f.set("r0", alias_cpuid);
    f.set("r1", 0xff);
    engine_write(f, UC_ARM_REG_CONTROL_NS, unprivileged ? 1 : 0);
    REQUIRE(run_nonsecure(f, ns_code, 3).reason == stop_reason::user);
    if(unprivileged)
    {
      CHECK(ipsr(f) == armv8m::exc_busfault);
      CHECK(secure_now(f));
      CHECK((f.word(cfsr) & precise) == precise);
      CHECK(f.word(bfar) == alias_cpuid);
    }
    else
    {
      CHECK(ipsr(f) == 0);
      CHECK(f.reg("r1") == 0);
    }
  }
}

TEST_CASE(
    "under TrustZone a stepped IT block takes a Secure and a Non-secure handler between steps")
{
  namespace it              = popcorn::testing::it_block;
  constexpr std::uint32_t n = 5;
  for(bool const nonsecure : {false, true})
  {
    CAPTURE(nonsecure);
    auto const make = [nonsecure] {
      auto f = booted();
      tables(f, 16 + n);
      put(f, secure_handler, {nop, nop, nop, bx_lr});
      put(f, ns_handler, {nop, nop, nop, bx_lr});
      open_nonsecure_region(f);
      engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
      poke(f, itns0, nonsecure ? 1u << n : 0u);
      poke(f, iser0, 1u << n);
      return f;
    };
    auto const pend = [](arch_fixture const& f) { poke(f, ispr0, 1u << n); };
    for(auto const& body : it::bodies())
    {
      for(auto const r1 : it::conditions)
      {
        CAPTURE(body.name);
        CAPTURE(r1);
        it::check_interrupts(
            make, pend, body.code, r1, nonsecure ? ns_handler : secure_handler, 4, not nonsecure);
      }
    }
  }
}

TEST_CASE("under TrustZone until stops at a Secure or Non-secure handler entered before any step")
{
  constexpr std::uint32_t n = 5;
  for(bool const nonsecure : {false, true})
  {
    CAPTURE(nonsecure);
    auto f = booted();
    tables(f, 16 + n);
    put(f, secure_handler, {nop, nop, nop, bx_lr});
    put(f, ns_handler, {nop, nop, nop, bx_lr});
    open_nonsecure_region(f);
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, nonsecure ? 1u << n : 0u);
    poke(f, iser0, 1u << n);
    put(f, secure_code, {nop, 0xe7fe});
    f.set("pc", secure_code | 1u);
    poke(f, ispr0, 1u << n);
    auto const handler = nonsecure ? ns_handler : secure_handler;
    auto const result  = f.run(
        {.max_instructions = icount{1000},
         .wall_budget      = std::chrono::seconds{10},
         .until            = handler,
         .leave_until      = true});
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::address);
    CHECK(result.stopped->where.pc == handler);
    CHECK(result.executed.value == 0);
  }
}

TEST_CASE("SEVONPEND of the SCR bank an IRQ targets, by NVIC_ITNS, decides the WFE wake")
{
  constexpr std::uint32_t n   = 5;
  constexpr std::uint16_t wfe = 0xbf20;
  constexpr std::uint32_t sev = 1u << 4;
  struct leg
  {
    bool nonsecure_target;
    bool secure_sevonpend;
    bool nonsecure_sevonpend;
    bool wakes;
  };
  for(auto const one : {
          leg{false, true,  false, true },
          leg{false, false, true,  false},
          leg{true,  false, true,  true },
          leg{true,  true,  false, false}
  })
  {
    CAPTURE(one.nonsecure_target);
    CAPTURE(one.secure_sevonpend);
    CAPTURE(one.nonsecure_sevonpend);
    auto f = booted();
    tables(f, 16 + n);
    open_nonsecure_region(f);
    engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
    poke(f, itns0, one.nonsecure_target ? 1u << n : 0u);
    poke(f, iser0, 1u << n);
    poke(f, scr, one.secure_sevonpend ? sev : 0u);
    poke(f, scr + scs_ns, one.nonsecure_sevonpend ? sev : 0u);
    put(f, secure_code, {wfe, wfe, nop, 0xe7fe});
    f.set("pc", secure_code | 1u);
    f.set("primask", 1);
    std::ignore = f.run({.max_instructions = icount{10}, .wall_budget = std::chrono::seconds{10}});
    REQUIRE(f.module->idle());
    poke(f, ispr0, 1u << n);
    auto const after = f.run(
        {.max_instructions = icount{10},
         .wall_budget      = std::chrono::seconds{10},
         .exact_idle_stop  = true});
    CHECK((after.executed.value > 0) == one.wakes);
  }
}

TEST_CASE("SEVONPEND of the SCR bank BusFault targets, by AIRCR.BFHFNMINS, decides the WFE wake")
{
  constexpr std::uint16_t wfe             = 0xbf20;
  constexpr std::uint32_t sev             = 1u << 4;
  constexpr std::uint32_t busfault_pended = 1u << 14;
  struct leg
  {
    bool nonsecure_target;
    bool secure_sevonpend;
    bool nonsecure_sevonpend;
    bool wakes;
  };
  for(auto const one : {
          leg{false, true,  false, true },
          leg{false, false, true,  false},
          leg{true,  false, true,  true },
          leg{true,  true,  false, false}
  })
  {
    CAPTURE(one.nonsecure_target);
    CAPTURE(one.secure_sevonpend);
    CAPTURE(one.nonsecure_sevonpend);
    auto f = booted();
    tables(f, armv8m::exc_busfault);
    poke(f, aircr, one.nonsecure_target ? bfhfnmins : 0x05FA'0000u);
    poke(f, scr, one.secure_sevonpend ? sev : 0u);
    poke(f, scr + scs_ns, one.nonsecure_sevonpend ? sev : 0u);
    put(f, secure_code, {wfe, wfe, nop, 0xe7fe});
    f.set("pc", secure_code | 1u);
    f.set("primask", 1);
    std::ignore = f.run({.max_instructions = icount{10}, .wall_budget = std::chrono::seconds{10}});
    REQUIRE(f.module->idle());
    poke(f, shcsr, busfault_pended);
    auto const after = f.run(
        {.max_instructions = icount{10},
         .wall_budget      = std::chrono::seconds{10},
         .exact_idle_stop  = true});
    CHECK((after.executed.value > 0) == one.wakes);
  }
}

TEST_CASE("SEVONPEND sets the event only for an exception going from inactive to pending")
{
  constexpr std::uint16_t wfe = 0xbf20;
  constexpr std::uint32_t sev = 1u << 4;
  SUBCASE("Secure IRQs, the active one pended again leaves the WFE in its handler asleep")
  {
    constexpr std::uint32_t n = 5;
    for(bool const same : {true, false})
    {
      CAPTURE(same);
      auto f = booted();
      tables(f, 16 + n);
      poke(f, secure_table + 4 * (16 + n + 1), secure_handler | 1u);
      put(f, secure_handler, {wfe, wfe, nop, 0xe7fe});
      poke(f, iser0, 3u << n);
      poke(f, scr, sev);
      put(f, secure_code, {nop, 0xe7fe});
      f.set("pc", secure_code | 1u);
      poke(f, ispr0, 1u << n);
      std::ignore =
          f.run({.max_instructions = icount{10}, .wall_budget = std::chrono::seconds{10}});
      REQUIRE(f.module->idle());
      REQUIRE(engine_read(f, UC_ARM_REG_IPSR) == 16 + n);
      poke(f, ispr0, 1u << (same ? n : n + 1));
      auto const after = f.run(
          {.max_instructions = icount{10},
           .wall_budget      = std::chrono::seconds{10},
           .exact_idle_stop  = true});
      CHECK((after.executed.value > 0) == not same);
    }
  }
  SUBCASE("Non-secure PendSV and SysTick, the active PendSV pended again")
  {
    constexpr std::uint32_t pendsvset = 1u << 28;
    constexpr std::uint32_t pendstset = 1u << 26;
    for(bool const same : {true, false})
    {
      CAPTURE(same);
      auto f = booted();
      tables(f, armv8m::exc_pendsv);
      poke(f, ns_table + 4 * armv8m::exc_systick, ns_handler | 1u);
      put(f, ns_handler, {wfe, wfe, nop, 0xe7fe});
      open_nonsecure_region(f);
      poke(f, scr + scs_ns, sev);
      put(f, ns_code, {nop, 0xe7fe});
      engine_write(f, UC_ARM_REG_MSP_NS, ns_stack);
      engine_write(f, UC_ARM_REG_SECURE, 0);
      f.set("pc", ns_code | 1u);
      poke(f, icsr + scs_ns, pendsvset);
      std::ignore =
          f.run({.max_instructions = icount{10}, .wall_budget = std::chrono::seconds{10}});
      REQUIRE(f.module->idle());
      REQUIRE(engine_read(f, UC_ARM_REG_IPSR) == armv8m::exc_pendsv);
      poke(f, icsr + scs_ns, same ? pendsvset : pendstset);
      auto const after = f.run(
          {.max_instructions = icount{10},
           .wall_budget      = std::chrono::seconds{10},
           .exact_idle_stop  = true});
      CHECK((after.executed.value > 0) == not same);
    }
  }
}
