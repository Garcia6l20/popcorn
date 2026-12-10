#include <popcorn/core/clock.hpp>
#include <popcorn/core/coverage.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/intercept.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/core/trace.hpp>

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/it_block.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "../support/test_model.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
namespace it   = popcorn::testing::it_block;
using popcorn::address;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::testing::m33;
using popcorn::testing::sym;
using popcorn::testing::test_model;

constexpr address       testdev       = 0x4001'0000;
constexpr address       unmapped      = 0x3000'0000;
constexpr address       region_end    = 0x200c'0000;
constexpr address       caller_at     = 0x2008'6900;
constexpr std::uint32_t irq_source    = 3;
constexpr std::uint64_t irq_handler_n = 4;

struct fixture : popcorn::testing::machine_fixture<>
{
  fixture() : popcorn::testing::machine_fixture<>{m33(), "irq", options()}
  {
    REQUIRE(run_to_stop().reason == stop_reason::user);
  }

  static auto options() -> core::machine_options
  {
    core::machine_options made;
    made.models.emplace("TESTDEV", popcorn::testing::test_model_factory());
    return made;
  }

  [[nodiscard]] auto model() const -> test_model&
  {
    return dynamic_cast<test_model&>(*target->model("TESTDEV"));
  }
};

auto make() -> fixture
{
  return fixture{};
}

auto prepared(std::span<std::uint16_t const> code, std::uint32_t r1 = 0) -> fixture
{
  fixture f;
  it::prepare(*f.target, code, r1);
  return f;
}

auto walk_of(std::span<std::uint16_t const> code, std::uint32_t r1 = 0) -> std::vector<it::state>
{
  auto f = prepared(code, r1);
  return it::walk(*f.target);
}

auto ran_to_end(core::machine& target) -> it::state
{
  return {
      .pc    = it::code_at + 16,
      .xpsr  = it::reg(target, "xpsr") & ~it::xpsr_it,
      .count = target.virtual_clock().now().value,
      .ps    = target.virtual_clock().time().ps,
      .r3    = it::data_start | 1u,
      .data  = it::data_start | 1u,
  };
}

auto run_until(fixture const& f, address at, std::chrono::milliseconds wall) -> core::slice_result
{
  return f.run({.max_instructions = icount{100'000}, .wall_budget = wall, .until = at});
}
}

TEST_CASE("stepping an IT block one instruction at a time matches a continuous run at each address")
{
  for(auto const& body : it::bodies())
  {
    for(auto const r1 : it::conditions)
    {
      CAPTURE(body.name);
      CAPTURE(r1);
      auto const states = it::check_walk(make, body.code, r1);
      CHECK(states.back().count - states.front().count == states.size() - 1);
    }
  }
  auto const eq = walk_of(it::bodies()[1].code, 0);
  auto const ne = walk_of(it::bodies()[1].code, 1);
  CHECK(eq.back().r3 == 3);
  CHECK(ne.back().r3 == 12);
  CHECK(eq.size() == 9);
  CHECK(walk_of(it::load_or_store().code, 0).back().data == it::data_start + 1);
  CHECK(walk_of(it::load_or_store().code, 0xffff'ffff).back().data == it::data_start);
}

TEST_CASE("a step over the end of an IT block ends in one slice")
{
  for(auto const r1 : it::conditions)
  {
    CAPTURE(r1);
    auto const states = walk_of(it::load_or_store().code, r1);
    auto       f      = prepared(it::load_or_store().code, r1);
    auto const n      = states.size() - 1;
    auto const result =
        f.run({.wall_budget = std::chrono::milliseconds{100}, .exact_instructions = icount{n}});
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::budget);
    CHECK(result.executed.value == n);
    CHECK(it::capture(*f.target) == states.back());
  }
}

TEST_CASE("an IT block that a page boundary splits steps as a continuous run")
{
  constexpr address page = 0x2008'5000;
  for(address const before : {4u, 6u, 8u, 10u})
  {
    for(auto const r1 : it::conditions)
    {
      CAPTURE(before);
      CAPTURE(r1);
      std::ignore = it::check_walk(make, it::load_or_store().code, r1, page - before);
    }
  }
}

TEST_CASE(
    "an intercept past a page split inside an IT block cannot return, a stop lands as unsplit")
{
  constexpr address page = 0x2008'5000;
  auto const        code = it::load_or_store().code;
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    auto const made = [&code, live](address start) {
      fixture f;
      core::machine_internals::set_budget_off(*f.target, live);
      it::prepare(*f.target, code, 0, start);
      return f;
    };
    auto const returns = [](core::intercept_call const&) {
      return core::intercept_result::returns(std::nullopt);
    };
    auto const stop_at = [&made](address start, address offset) {
      auto       f      = made(start);
      auto const from   = f.target->virtual_clock().now().value;
      auto const hook   = f.target->add_intercept(start + offset, [](core::intercept_call const&) {
        return core::intercept_result::stop(stop_reason::user);
      });
      auto const result = run_until(f, start + 16, std::chrono::milliseconds{1000});
      REQUIRE(result.stopped.has_value());
      CHECK(result.stopped->reason == stop_reason::user);
      return std::pair{
          it::reg(*f.target, "pc") - start, f.target->virtual_clock().now().value - from};
    };
    for(address const before : {4u, 6u})
    {
      for(address const offset : {6u, 10u})
      {
        CAPTURE(before);
        CAPTURE(offset);
        auto const start = page - before;
        {
          auto       f      = made(start);
          auto const budget = core::machine_internals::counters(*f.target).budget_runs;
          auto const hook   = f.target->add_intercept(start + offset, returns);
          CHECK_THROWS_AS(
              std::ignore = run_until(f, start + 16, std::chrono::milliseconds{1000}),
              popcorn::emulation_error);
          CHECK((core::machine_internals::counters(*f.target).budget_runs > budget) == not live);
        }
        CHECK(stop_at(start, offset) == stop_at(it::code_at, offset));
      }
    }
    for(address const start : {page - 4, page - 6, it::code_at})
    {
      CAPTURE(start);
      auto       f       = made(start);
      auto       visited = 0;
      auto const inside =
          f.target->add_intercept(start + 10, [&visited](core::intercept_call const&) {
            ++visited;
            return core::intercept_result::proceed();
          });
      auto const past   = f.target->add_intercept(start + 12, returns);
      auto const result = run_until(f, it::return_at + 2, std::chrono::milliseconds{1000});
      REQUIRE(result.stopped.has_value());
      CHECK(result.stopped->reason == stop_reason::address);
      CHECK(it::reg(*f.target, "pc") == it::return_at + 2);
      CHECK(visited == 1);
    }
    for(address const offset : {4u, 6u})
    {
      CAPTURE(offset);
      auto       f       = made(it::code_at);
      auto const resumed = run_until(f, it::code_at + 4, std::chrono::milliseconds{1000});
      REQUIRE(resumed.stopped.has_value());
      REQUIRE(resumed.stopped->reason == stop_reason::address);
      auto const hook = f.target->add_intercept(it::code_at + offset, returns);
      CHECK_THROWS_AS(
          std::ignore = run_until(f, it::code_at + 16, std::chrono::milliseconds{1000}),
          popcorn::emulation_error);
    }
  }
}

TEST_CASE("a pc write from an intercept inside an IT block raises, one past the block moves pc")
{
  constexpr address elsewhere = 0x2008'6900;
  auto const        writes_pc = [](core::intercept_call const& c) {
    it::set(c.target(), "pc", elsewhere | 1u);
    return core::intercept_result::proceed();
  };
  for(auto const offset : {6u, 10u})
  {
    CAPTURE(offset);
    auto f = prepared(it::load_or_store().code);
    it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
    auto const hook = f.target->add_intercept(it::code_at + offset, writes_pc);
    try
    {
      std::ignore = run_until(f, it::code_at + 16, std::chrono::milliseconds{1000});
      FAIL("the pc write inside the IT block did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains("IT block"));
      CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", it::code_at + offset)));
    }
    CHECK(it::capture(*f.target) == ran_to_end(*f.target));
  }
  auto f = prepared(it::load_or_store().code);
  it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
  auto const hook   = f.target->add_intercept(it::code_at + 12, writes_pc);
  auto const result = run_until(f, elsewhere + 2, std::chrono::milliseconds{1000});
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == stop_reason::address);
  CHECK(it::reg(*f.target, "pc") == elsewhere + 2);
}

TEST_CASE("an intercept that catches its refused pc write inside an IT block reads the site")
{
  constexpr address elsewhere = 0x2008'6900;
  constexpr address site      = it::code_at + 6;
  auto const        states    = walk_of(it::load_or_store().code);
  auto const        at_site   = std::ranges::find(states, site, &it::state::pc);
  REQUIRE(at_site != states.end());
  REQUIRE((at_site->xpsr & it::xpsr_it) != 0);
  auto f = prepared(it::load_or_store().code);
  it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
  std::optional<std::pair<std::uint32_t, std::uint32_t>> seen;
  auto const hook   = f.target->add_intercept(site, [&seen](core::intercept_call const& c) {
    try
    {
      it::set(c.target(), "pc", elsewhere | 1u);
    }
    catch(popcorn::emulation_error const&)
    {
      seen = std::pair{it::reg(c.target(), "pc"), it::reg(c.target(), "xpsr")};
    }
    return core::intercept_result::proceed();
  });
  auto const result = run_until(f, it::code_at + 16, std::chrono::milliseconds{1000});
  REQUIRE(seen);
  CHECK(seen->first == site);
  CHECK((seen->second & it::xpsr_it) == (at_site->xpsr & it::xpsr_it));
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == stop_reason::address);
  CHECK(it::capture(*f.target) == ran_to_end(*f.target));
}

TEST_CASE("a pc write from a watch on a load inside an IT block raises, the block runs to its end")
{
  constexpr address elsewhere = 0x2008'6900;
  auto              f         = prepared(it::load_or_store().code);
  it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
  auto* const target = f.target.get();
  auto const  watch =
      f.target->add_watch(it::data_at, 4, core::watch_kind::read, [target](core::watch_hit const&) {
        it::set(*target, "pc", elsewhere | 1u);
        return core::watch_action::resume;
      });
  try
  {
    std::ignore = run_until(f, it::code_at + 16, std::chrono::milliseconds{1000});
    FAIL("the pc write from the watch did not raise");
  }
  catch(popcorn::emulation_error const& error)
  {
    CHECK(std::string_view{error.what()}.contains("IT block"));
    CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", it::code_at + 4)));
  }
  CHECK(it::capture(*f.target) == ran_to_end(*f.target));
}

TEST_CASE("a pc write from a model callback on a store inside an IT block raises")
{
  constexpr address                      elsewhere  = 0x2008'6900;
  constexpr std::uint16_t                strpl_ctrl = 0x65d5;
  constexpr std::array<std::uint16_t, 7> code{it::cmp_r1,   it::ittt_pl, it::add_r3_1, strpl_ctrl,
                                              it::add_r3_2, it::nop,     it::b_self};
  auto const                             armed = [&](fixture& f) {
    it::prepare(*f.target, code, 0, it::code_at, testdev);
    it::set(*f.target, "r5", 0);
    it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
    f.model().write_probe = [target = f.target.get()] { it::set(*target, "pc", elsewhere | 1u); };
  };
  auto const raises = [](fixture const& f, address named) {
    try
    {
      std::ignore = run_until(f, it::code_at + 12, std::chrono::milliseconds{1000});
      FAIL("the pc write from the model callback did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains("IT block"));
      CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", named)));
    }
  };
  SUBCASE("with the exact pc a watch holds, the message names the store")
  {
    fixture f;
    armed(f);
    auto const watch =
        f.target->add_watch(it::data_at, 4, core::watch_kind::read, [](core::watch_hit const&) {
          return core::watch_action::resume;
        });
    raises(f, it::code_at + 6);
  }
  SUBCASE("in budget mode the message names the start of the translated block")
  {
    fixture f;
    armed(f);
    raises(f, it::code_at);
  }
  SUBCASE("in budget mode, a block resumed inside the IT block")
  {
    fixture f;
    armed(f);
    f.model().write_probe = nullptr;
    REQUIRE(run_until(f, it::code_at + 6, std::chrono::milliseconds{1000}).stopped.has_value());
    REQUIRE(it::reg(*f.target, "pc") == it::code_at + 6);
    f.model().write_probe = [target = f.target.get()] { it::set(*target, "pc", elsewhere | 1u); };
    raises(f, it::code_at + 6);
  }
  auto const moves = [](fixture const& f) {
    auto const result = run_until(f, elsewhere + 2, std::chrono::milliseconds{1000});
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::address);
    CHECK(it::reg(*f.target, "pc") == elsewhere + 2);
  };
  auto const watched = [](fixture const& f) {
    return f.target->add_watch(it::data_at, 4, core::watch_kind::read, [](core::watch_hit const&) {
      return core::watch_action::resume;
    });
  };
  SUBCASE("in budget mode a store in a block with no IT block moves pc")
  {
    fixture f;
    armed(f);
    it::put(*f.target, it::code_at, {strpl_ctrl, it::add_r3_2, it::b_self});
    moves(f);
  }
  constexpr std::uint16_t b_to_target = 0xe00e;
  constexpr address       target      = it::code_at + 0x20;
  auto const              literal     = [&](bool exact) {
    fixture f;
    armed(f);
    it::put(*f.target, it::code_at, {b_to_target});
    it::put(*f.target, target - 2, {0xbf8c, it::nop, strpl_ctrl, it::nop, it::b_self});
    auto const watch = exact ? std::optional{watched(f)} : std::nullopt;
    moves(f);
  };
  SUBCASE("in budget mode a literal halfword encoding IT right before a branch target")
  {
    literal(false);
  }
  SUBCASE("with the exact pc a literal halfword encoding IT right before a branch target")
  {
    literal(true);
  }
  SUBCASE("with the exact pc a watch holds, a store before the IT block of its block moves pc")
  {
    fixture f;
    armed(f);
    it::put(
        *f.target, it::code_at,
        {strpl_ctrl, it::cmp_r1, it::ittt_pl, it::add_r3_1, it::add_r3_1, it::add_r3_1, it::nop,
         it::b_self});
    auto const watch = watched(f);
    moves(f);
  }
  SUBCASE("with the exact pc a watch holds, a block resumed inside the IT block")
  {
    fixture f;
    armed(f);
    auto const watch      = watched(f);
    f.model().write_probe = nullptr;
    REQUIRE(run_until(f, it::code_at + 6, std::chrono::milliseconds{1000}).stopped.has_value());
    f.model().write_probe = [target = f.target.get()] { it::set(*target, "pc", elsewhere | 1u); };
    raises(f, it::code_at + 6);
  }
  SUBCASE("with the exact pc a watch holds, resumed at the last instruction of the IT block")
  {
    fixture f;
    armed(f);
    it::put(
        *f.target, it::code_at,
        {it::cmp_r1, it::ittt_pl, it::add_r3_1, it::add_r3_1, it::add_r3_1, strpl_ctrl,
         it::b_self});
    auto const watch      = watched(f);
    f.model().write_probe = nullptr;
    REQUIRE(run_until(f, it::code_at + 8, std::chrono::milliseconds{1000}).stopped.has_value());
    REQUIRE((it::reg(*f.target, "xpsr") & it::xpsr_it) != 0);
    f.model().write_probe = [target = f.target.get()] { it::set(*target, "pc", elsewhere | 1u); };
    moves(f);
  }
  SUBCASE("with the exact pc, a watch past the IT block after a store inside it moves pc")
  {
    fixture f;
    armed(f);
    it::put(
        *f.target, it::code_at,
        {it::cmp_r1, it::ittt_pl, it::add_r3_1, strpl_ctrl, it::add_r3_2, it::ldr_r3, it::b_self});
    f.model().write_probe = nullptr;
    auto const watch      = f.target->add_watch(
        it::data_at, 4, core::watch_kind::read, [target = f.target.get()](core::watch_hit const&) {
          it::set(*target, "pc", elsewhere | 1u);
          return core::watch_action::resume;
        });
    moves(f);
  }
  SUBCASE("in budget mode, a block that a page boundary starts at the fourth instruction")
  {
    constexpr address       page     = 0x2008'5000;
    constexpr std::uint16_t itttt_pl = 0xbf5f;
    fixture                 f;
    armed(f);
    it::put(
        *f.target, page - 16,
        {it::cmp_r1, itttt_pl, 0xea43, 0x0302, 0xea43, 0x0302, 0xea43, 0x0302, strpl_ctrl, it::nop,
         it::b_self});
    it::set(*f.target, "pc", (page - 16) | 1u);
    try
    {
      std::ignore = run_until(f, page + 4, std::chrono::milliseconds{1000});
      FAIL("the pc write from the model callback did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", page)));
    }
  }
  auto const after_ending = [&](std::uint16_t first, std::uint16_t second) {
    constexpr std::uint16_t itt_ne     = 0xbf1c;
    constexpr std::uint16_t strne_ctrl = 0x65d5;
    fixture                 f;
    armed(f);
    it::put(
        *f.target, it::code_at,
        {it::cmp_r1, itt_ne, first, second, strne_ctrl, it::nop, it::b_self});
    it::set(*f.target, "r1", 0x20);
    try
    {
      std::ignore = run_until(f, it::code_at + 12, std::chrono::milliseconds{1000});
      FAIL("the pc write from the model callback did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", it::code_at + 8)));
    }
  };
  SUBCASE("in budget mode, a block that an msr inside the IT block ends before the store")
  {
    after_ending(0xf381, 0x8811);
  }
  SUBCASE("in budget mode, a block that an isb inside the IT block ends before the store")
  {
    after_ending(0xf3bf, 0x8f6f);
  }
  SUBCASE("under step(1), a store before the IT block of its translated block moves pc")
  {
    fixture f;
    armed(f);
    it::put(
        *f.target, it::code_at,
        {strpl_ctrl, it::cmp_r1, it::ittt_pl, it::add_r3_1, it::add_r3_1, it::add_r3_1, it::nop,
         it::b_self});
    REQUIRE(it::step(*f.target).executed.value == 1);
    CHECK(it::reg(*f.target, "pc") == elsewhere);
  }
  SUBCASE("in budget mode, a block that a 32-bit store across a page boundary starts")
  {
    constexpr address       page   = 0x2008'5000;
    constexpr std::uint16_t itt_ne = 0xbf1c;
    fixture                 f;
    armed(f);
    it::put(
        *f.target, page - 8,
        {it::cmp_r1, itt_ne, it::add_r3_1, 0xf8c2, 0x505c, it::nop, it::b_self});
    it::set(*f.target, "r1", 1);
    it::set(*f.target, "pc", (page - 8) | 1u);
    try
    {
      std::ignore = run_until(f, page + 4, std::chrono::milliseconds{1000});
      FAIL("the pc write from the model callback did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", page - 2)));
    }
  }
  SUBCASE("in budget mode, a block an exception return resumes inside the IT block")
  {
    constexpr std::uint16_t itttt_pl = 0xbf5f;
    constexpr std::uint16_t strpl_go = 0x65d5;
    fixture                 f;
    armed(f);
    f.model().write_probe = nullptr;
    f.model().raise_on_go = true;
    it::put(
        *f.target, it::code_at,
        {it::cmp_r1, itttt_pl, it::add_r3_1, strpl_go, it::add_r3_2, strpl_ctrl, it::b_self});
    it::set(*f.target, "r5", 1);
    REQUIRE(it::step(*f.target, 5).executed.value == 5);
    REQUIRE(it::reg(*f.target, "pc") == sym("irq", "irq_handler") + 2);
    f.model().raise_on_go = false;
    f.model().write_probe = [target = f.target.get()] { it::set(*target, "pc", elsewhere | 1u); };
    try
    {
      std::ignore = run_until(f, it::code_at + 12, std::chrono::milliseconds{1000});
      FAIL("the pc write from the model callback did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", it::code_at + 8)));
    }
  }
}

TEST_CASE("a pc write from a return hook an exception return completes raises")
{
  constexpr address       elsewhere = 0x2008'6900;
  constexpr std::uint16_t str_go    = 0x65d5;
  fixture                 f;
  f.model().raise_on_go = true;
  it::prepare(
      *f.target, std::array<std::uint16_t, 4>{str_go, it::nop, it::nop, it::b_self}, 0, it::code_at,
      testdev);
  it::set(*f.target, "r5", 1);
  it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
  std::uint64_t returns = 0;
  auto const    hook    = f.target->add_return_hook(
      sym("irq", "irq_handler"), {}, popcorn::arch::value_kind::i32,
      [&returns, target = f.target.get()](core::returned_call const&) {
        ++returns;
        it::set(*target, "pc", elsewhere | 1u);
      });
  try
  {
    std::ignore = run_until(f, it::code_at + 6, std::chrono::milliseconds{1000});
    FAIL("the pc write from the return hook did not raise");
  }
  catch(popcorn::emulation_error const& error)
  {
    CHECK(std::string_view{error.what()}.contains("exception return"));
  }
  CHECK(returns == 1);
}

TEST_CASE("a pc write from a model event between engine runs inside an IT block leaves the block")
{
  constexpr address elsewhere = 0x2008'6900;
  struct seen
  {
    std::uint32_t pc{};
    std::uint32_t xpsr{};
  };
  auto const armed = [](fixture& f, std::uint64_t delay, std::optional<seen>& at) {
    it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
    it::set(*f.target, "primask", 1);
    f.model().go_delay    = delay;
    f.model().event_probe = [target = f.target.get(), &at] {
      it::set(*target, "pc", elsewhere | 1u);
      at = seen{.pc = it::reg(*target, "pc"), .xpsr = it::reg(*target, "xpsr")};
    };
    REQUIRE(f.target->mem().write(testdev + test_model::ctrl_offset, 4, 1));
  };
  SUBCASE("under step(1), at the instruction the event is due at")
  {
    auto                f = prepared(it::load_or_store().code);
    std::optional<seen> at;
    armed(f, 3, at);
    REQUIRE(it::step(*f.target, 2).executed.value == 2);
    REQUIRE(not at);
    REQUIRE(it::step(*f.target).executed.value == 1);
    REQUIRE(at);
    CHECK(at->pc == elsewhere);
    CHECK((at->xpsr & it::xpsr_it) == 0);
    CHECK(it::reg(*f.target, "pc") == elsewhere);
    REQUIRE(it::step(*f.target).executed.value == 1);
    CHECK(it::reg(*f.target, "pc") == elsewhere + 2);
    CHECK(it::reg(*f.target, "r3") == it::data_start + 1);
  }
  SUBCASE("at the start of a slice resumed inside the block")
  {
    auto f = prepared(it::load_or_store().code);
    REQUIRE(run_until(f, it::code_at + 6, std::chrono::milliseconds{1000}).stopped.has_value());
    REQUIRE((it::reg(*f.target, "xpsr") & it::xpsr_it) != 0);
    std::optional<seen> at;
    armed(f, 0, at);
    auto const result = run_until(f, elsewhere + 2, std::chrono::milliseconds{1000});
    REQUIRE(at);
    CHECK(at->pc == elsewhere);
    CHECK((at->xpsr & it::xpsr_it) == 0);
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::address);
    CHECK(it::reg(*f.target, "r3") == it::data_start + 1);
  }
}

TEST_CASE("a stepped isb or msr inside an IT block keeps the IT state for the else instruction")
{
  constexpr std::uint16_t ite_ne  = 0xbf14;
  constexpr std::uint16_t addeq_1 = 0x3301;
  for(auto const& [name, first, second] : {
          std::tuple{std::string_view{"isb"},         std::uint16_t{0xf3bf}, std::uint16_t{0x8f6f}},
          std::tuple{
                     std::string_view{"msr basepri"}, std::uint16_t{0xf380}, std::uint16_t{0x8811}}
  })
  {
    CAPTURE(name);
    auto f = prepared(
        std::array<std::uint16_t, 7>{
            it::cmp_r1, ite_ne, first, second, addeq_1, it::nop, it::b_self},
        1);
    it::set(*f.target, "r0", 0);
    for(int n = 0; n < 4; ++n)
    {
      REQUIRE(it::step(*f.target).executed.value == 1);
    }
    CHECK(it::reg(*f.target, "pc") == it::code_at + 10);
    CHECK(it::reg(*f.target, "r3") == 0);
  }
}

TEST_CASE("a pc write from a model access during exception stacking or unstacking raises")
{
  constexpr address elsewhere = 0x2008'6900;
  constexpr address frame_top = testdev + test_model::data_offset + 8;
  auto const        pending   = [](fixture& f) {
    it::put(*f.target, it::code_at, {it::nop, it::nop, it::nop, it::b_self});
    it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
    it::set(*f.target, "pc", it::code_at | 1u);
    it::set(*f.target, "sp", frame_top);
    it::set(*f.target, "r1", 0);
    it::set(*f.target, "r2", testdev);
    it::set(*f.target, "r3", it::code_at);
    f.model().raise_on_go = true;
    REQUIRE(f.target->mem().write(testdev + test_model::ctrl_offset, 4, 1));
  };
  auto const raises = [](fixture const& f, address until) {
    try
    {
      std::ignore = f.run(
          {.max_instructions = icount{100'000},
           .wall_budget      = std::chrono::seconds{1},
           .until            = until,
           .leave_until      = true});
      FAIL("the pc write from the model access did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains("exception entry or return sets pc"));
    }
  };
  auto const entered = [](fixture const& f, std::uint64_t count) {
    CHECK(it::reg(*f.target, "pc") == sym("irq", "irq_handler"));
    CHECK((it::reg(*f.target, "xpsr") & 0x1ffu) != 0);
    CHECK(f.target->virtual_clock().now().value == count);
  };
  auto const refused_entry = [&](address until) {
    fixture f;
    pending(f);
    f.model().write_probe = [target = f.target.get()] { it::set(*target, "pc", elsewhere | 1u); };
    auto const count      = f.target->virtual_clock().now().value;
    raises(f, until);
    entered(f, count);
  };
  SUBCASE("a store of the entry's stacking")
  {
    refused_entry(it::code_at + 6);
  }
  SUBCASE("a store of the entry's stacking, until at the handler")
  {
    refused_entry(sym("irq", "irq_handler"));
  }
  SUBCASE("a store of the entry's stacking that writes r0")
  {
    fixture f;
    pending(f);
    f.model().write_probe = [target = f.target.get()] { it::set(*target, "r0", 0x55); };
    auto const result = run_until(f, sym("irq", "irq_handler"), std::chrono::milliseconds{1000});
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::address);
    CHECK(it::reg(*f.target, "pc") == sym("irq", "irq_handler"));
  }
  SUBCASE("a load of the return's unstacking")
  {
    fixture f;
    pending(f);
    REQUIRE(it::step(*f.target).executed.value == 1);
    REQUIRE(it::reg(*f.target, "pc") == sym("irq", "irq_handler") + 2);
    REQUIRE((it::reg(*f.target, "xpsr") & 0x1ffu) != 0);
    REQUIRE(it::step(*f.target, 2).executed.value == 2);
    auto const count     = f.target->virtual_clock().now().value + 1;
    f.model().read_probe = [target = f.target.get()] { it::set(*target, "pc", elsewhere | 1u); };
    raises(f, it::code_at + 6);
    CHECK((it::reg(*f.target, "xpsr") & 0x1ffu) == 0);
    CHECK(it::reg(*f.target, "pc") == it::code_at);
    CHECK(it::reg(*f.target, "r3") == it::code_at);
    CHECK(f.target->virtual_clock().now().value == count);
  }
}

TEST_CASE("an IT block at the end of a region steps to the first unmapped address, then faults")
{
  constexpr std::array<std::uint16_t, 4> code{it::cmp_r1, 0xbf04, it::add_r3_1, it::add_r3_2};
  fixture                                stepped;
  it::prepare(*stepped.target, code, 0, region_end - 8);
  for(int n = 0; n < 4; ++n)
  {
    REQUIRE(it::step(*stepped.target).executed.value == 1);
  }
  auto const end = it::capture(*stepped.target);
  CHECK(end.pc == region_end);
  CHECK((end.xpsr & it::xpsr_it) == 0);
  CHECK(end.r3 == 3);
  fixture continuous;
  it::prepare(*continuous.target, code, 0, region_end - 8);
  auto const reached = it::until(*continuous.target, region_end);
  REQUIRE(reached.stopped.has_value());
  CHECK(reached.stopped->reason == stop_reason::address);
  CHECK(it::capture(*continuous.target) == end);
  auto const fetched = it::step(*stepped.target);
  REQUIRE(fetched.stopped.has_value());
  CHECK(fetched.stopped->reason == stop_reason::fault);
}

TEST_CASE("an interrupt pended at each boundary of a stepped IT block is taken there and returns")
{
  auto const handler = sym("irq", "irq_handler");
  auto const pend    = [](fixture const& f) { f.module->set_irq_line(irq_source, true); };
  for(auto const& body : it::bodies())
  {
    for(auto const r1 : it::conditions)
    {
      CAPTURE(body.name);
      CAPTURE(r1);
      it::check_interrupts(make, pend, body.code, r1, handler, irq_handler_n, true, testdev);
    }
  }
}

TEST_CASE("a store inside a stepped IT block that raises an interrupt enters it at the next one")
{
  constexpr std::uint16_t                strpl_go = 0x65d5;
  constexpr std::array<std::uint16_t, 7> code{it::cmp_r1,   it::ittt_pl, it::add_r3_1, strpl_go,
                                              it::add_r3_2, it::nop,     it::b_self};
  fixture                                quiet;
  it::prepare(*quiet.target, code, 0, it::code_at, testdev);
  it::set(*quiet.target, "r5", 0);
  auto const states = it::walk(*quiet.target);
  fixture    f;
  f.model().raise_on_go = true;
  it::prepare(*f.target, code, 0, it::code_at, testdev);
  it::set(*f.target, "r5", 1);
  for(int n = 0; n < 4; ++n)
  {
    REQUIRE(it::step(*f.target).executed.value == 1);
  }
  CHECK(it::capture(*f.target).pc == it::code_at + 8);
  REQUIRE(it::step(*f.target).executed.value == 1);
  CHECK(it::reg(*f.target, "pc") == sym("irq", "irq_handler") + 2);
  auto const [pc, xpsr] = it::stacked(*f.target);
  CHECK(pc == it::code_at + 8);
  CHECK((xpsr & it::xpsr_it) == (states[4].xpsr & it::xpsr_it));
  CHECK((xpsr & it::xpsr_it) != 0);
  CHECK(f.target->virtual_clock().now().value == states[0].count + 5);
  REQUIRE(it::step(*f.target, irq_handler_n - 1).executed.value == irq_handler_n - 1);
  CHECK(it::capture(*f.target).pc == states[4].pc);
  CHECK(it::capture(*f.target).xpsr == states[4].xpsr);
  REQUIRE(it::step(*f.target, states.size() - 5).executed.value == states.size() - 5);
  CHECK(it::capture(*f.target).pc == states.back().pc);
  CHECK(it::capture(*f.target).r3 == 3);
  CHECK(f.target->virtual_clock().now().value == states.back().count + irq_handler_n);
}

TEST_CASE("an event due inside a stepped IT block fires at its instruction")
{
  auto       f     = prepared(it::load_or_store().code);
  auto const start = f.target->virtual_clock().now().value;
  std::ignore      = f.module->attached_events().schedule(icount{start + 3}, 1, 7);
  REQUIRE(it::step(*f.target, 2).executed.value == 2);
  CHECK(f.module->event_log.empty());
  REQUIRE(it::step(*f.target).executed.value == 1);
  REQUIRE(f.module->event_log.size() == 1);
  CHECK(f.module->event_log[0].at.value == start + 3);
  CHECK(it::reg(*f.target, "pc") == it::code_at + 6);
}

TEST_CASE("a step that starts inside an IT block after a snapshot restore runs one instruction")
{
  auto f = prepared(it::load_or_store().code);
  REQUIRE(it::step(*f.target, 3).executed.value == 3);
  REQUIRE((it::reg(*f.target, "xpsr") & it::xpsr_it) != 0);
  auto const inside = f.target->snapshot();
  auto const rest   = it::walk(*f.target);
  f.target->restore(inside);
  CHECK(it::walk(*f.target) == rest);
  fixture other;
  other.target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(inside.data()))});
  CHECK(it::walk(*other.target) == rest);
}

TEST_CASE("exact_instructions with until inside the IT block stops at until")
{
  auto const states = walk_of(it::load_or_store().code);
  auto       f      = prepared(it::load_or_store().code);
  auto const result = f.run(
      {.wall_budget        = std::chrono::seconds{10},
       .until              = it::code_at + 10,
       .exact_instructions = icount{10}});
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == stop_reason::address);
  CHECK(it::capture(*f.target) == states[4]);
}

TEST_CASE("a fault inside a stepped IT block stops where the engine stops, the access counted")
{
  constexpr std::array<std::uint16_t, 6> store_first{it::cmp_r1,   it::itt_pl, it::str_r3,
                                                     it::add_r3_1, it::nop,    it::b_self};
  constexpr std::array<std::uint16_t, 6> store_last{it::cmp_r1, it::itt_pl, it::add_r3_1,
                                                    it::str_r3, it::nop,    it::b_self};
  constexpr std::array<std::uint16_t, 6> load_first{it::cmp_r1,   it::itt_pl, it::ldr_r3,
                                                    it::add_r3_1, it::nop,    it::b_self};
  constexpr address                      refused = testdev + test_model::data_offset;
  struct row
  {
    std::string_view                    name;
    std::array<std::uint16_t, 6> const& code;
    address                             r0;
    bool                                refuse;
    std::uint32_t                       pc_offset;
    std::size_t                         it_of;
    std::uint64_t                       executed;
  };
  std::array<row, 5> const rows{
      row{.name      = "unmapped store first",
          .code      = store_first,
          .r0        = unmapped,
          .refuse    = false,
          .pc_offset = 6,
          .it_of     = 3,
          .executed  = 1},
      row{.name      = "unmapped store last",
          .code      = store_last,
          .r0        = unmapped,
          .refuse    = false,
          .pc_offset = 6,
          .it_of     = 3,
          .executed  = 2},
      row{.name      = "refused store first",
          .code      = store_first,
          .r0        = refused,
          .refuse    = true,
          .pc_offset = 6,
          .it_of     = 3,
          .executed  = 1},
      row{.name      = "refused store last",
          .code      = store_last,
          .r0        = refused,
          .refuse    = true,
          .pc_offset = 8,
          .it_of     = 4,
          .executed  = 2},
      row{.name      = "unmapped load first",
          .code      = load_first,
          .r0        = unmapped,
          .refuse    = false,
          .pc_offset = 4,
          .it_of     = 2,
          .executed  = 1},
  };
  for(auto const& r : rows)
  {
    CAPTURE(r.name);
    auto const states     = walk_of(r.code);
    auto       f          = prepared(r.code);
    f.model().fail_writes = r.refuse;
    it::set(*f.target, "r0", r.r0);
    REQUIRE(it::step(*f.target, 2).executed.value == 2);
    auto const result = it::step(*f.target, 5);
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::fault);
    CHECK(result.executed.value == r.executed);
    CHECK(it::reg(*f.target, "pc") == it::code_at + r.pc_offset);
    CHECK((it::reg(*f.target, "xpsr") & it::xpsr_it) == (states[r.it_of].xpsr & it::xpsr_it));
  }
}

TEST_CASE("a watch that stops on a load inside a stepped IT block stops after the load")
{
  auto       f     = prepared(it::load_or_store().code);
  auto const start = f.target->virtual_clock().now().value;
  auto const watch =
      f.target->add_watch(it::data_at, 4, core::watch_kind::read, [](core::watch_hit const&) {
        return core::watch_action::stop;
      });
  auto const result = it::step(*f.target, 10);
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == stop_reason::watchpoint);
  CHECK(it::reg(*f.target, "pc") == it::code_at + 6);
  CHECK(f.target->virtual_clock().now().value == start + 3);
}

TEST_CASE("an intercept inside a stepped IT block runs when its instruction runs")
{
  auto const states = walk_of(it::load_or_store().code);
  auto const orr_at = it::code_at + 6;
  SUBCASE("step(1) calls it once, with the count of its own instruction")
  {
    auto                       f = prepared(it::load_or_store().code);
    std::vector<std::uint64_t> seen;
    auto const hook = f.target->add_intercept(orr_at, [&seen](core::intercept_call const& c) {
      seen.push_back(c.target().virtual_clock().now().value);
      return core::intercept_result::proceed();
    });
    CHECK(it::walk(*f.target) == states);
    CHECK(seen == std::vector<std::uint64_t>{states[4].count});
  }
  SUBCASE("an instruction its condition skips does not call it")
  {
    auto       f     = prepared(it::load_or_store().code, 0xffff'ffff);
    int        calls = 0;
    auto const hook  = f.target->add_intercept(orr_at, [&calls](core::intercept_call const&) {
      ++calls;
      return core::intercept_result::proceed();
    });
    std::ignore      = it::walk(*f.target);
    CHECK(calls == 0);
  }
  SUBCASE("a stop lands after its instruction")
  {
    auto       f      = prepared(it::load_or_store().code);
    auto const hook   = f.target->add_intercept(orr_at, [](core::intercept_call const&) {
      return core::intercept_result::stop(stop_reason::user);
    });
    auto const result = it::step(*f.target, 10);
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::user);
    CHECK(it::capture(*f.target) == states[4]);
  }
  SUBCASE("returns raises EmulationError")
  {
    auto       f    = prepared(it::load_or_store().code);
    auto const hook = f.target->add_intercept(orr_at, [](core::intercept_call const&) {
      return core::intercept_result::returns(std::nullopt);
    });
    CHECK_THROWS_AS(std::ignore = it::step(*f.target, 10), popcorn::emulation_error);
  }
}

TEST_CASE("a probe, an intercept and a return hook on an IT instruction hit once inside a step")
{
  constexpr std::array<std::uint16_t, 9>  through{it::cmp_r1, it::ittt_pl, it::ldr_r3,
                                                  0xea43,     0x0302,      it::str_r3,
                                                  it::bx_lr,  it::nop,     it::b_self};
  constexpr std::array<std::uint16_t, 10> branched{it::cmp_r1, 0xe000,    it::nop, it::ittt_pl,
                                                   it::ldr_r3, 0xea43,    0x0302,  it::str_r3,
                                                   it::bx_lr,  it::b_self};
  for(auto const& [code, it_at, steps] : {
          std::tuple{std::span<std::uint16_t const>{through},  it::code_at + 2, 8},
          std::tuple{std::span<std::uint16_t const>{branched}, it::code_at + 6, 9}
  })
  {
    CAPTURE(it_at);
    fixture f;
    it::prepare(*f.target, code, 0);
    auto       probe     = f.target->add_probe(it_at);
    int        calls     = 0;
    int        returns   = 0;
    auto const intercept = f.target->add_intercept(it_at, [&calls](core::intercept_call const&) {
      ++calls;
      return core::intercept_result::proceed();
    });
    auto const hook      = f.target->add_return_hook(
        it_at, {}, popcorn::arch::value_kind::i32,
        [&returns](core::returned_call const&) { ++returns; });
    REQUIRE(it::step(*f.target, steps).executed.value == static_cast<std::uint64_t>(steps));
    CHECK(it::reg(*f.target, "pc") == it::return_at + 2);
    CHECK(probe.hits->count() == 1);
    CHECK(calls == 1);
    CHECK(returns == 1);
  }
}

TEST_CASE("a return hook whose function returns to an IT instruction reports once across steps")
{
  constexpr address                      function_at = it::code_at + 0x40;
  constexpr std::array<std::uint16_t, 7> caller{0xf000,       0xf81e,  0xbf0c,    it::add_r3_1,
                                                it::add_r3_2, it::nop, it::b_self};
  constexpr std::uint64_t                steps = 8;
  for(bool const single : {false, true})
  {
    CAPTURE(single);
    auto f = prepared(caller);
    it::put(*f.target, function_at, {0x2007, it::bx_lr});
    std::vector<std::uint64_t> values;
    auto const                 hook = f.target->add_return_hook(
        function_at, {}, popcorn::arch::value_kind::i32,
        [&values](core::returned_call const& call) { values.push_back(call.value); });
    if(single)
    {
      for(std::uint64_t n = 0; n < steps; ++n)
      {
        REQUIRE(it::step(*f.target).executed.value == 1);
      }
    }
    else
    {
      REQUIRE(it::step(*f.target, steps).executed.value == steps);
    }
    CHECK(it::reg(*f.target, "pc") == it::code_at + 12);
    CHECK(it::reg(*f.target, "r3") == 2);
    CHECK(values == std::vector<std::uint64_t>{7});
  }
}

TEST_CASE("a pc write from a return hook at an IT instruction moves pc")
{
  constexpr address                      function_at = it::code_at + 0x40;
  constexpr address                      elsewhere   = 0x2008'6900;
  constexpr std::array<std::uint16_t, 7> caller{0xf000,       0xf81e,  0xbf0c,    it::add_r3_1,
                                                it::add_r3_2, it::nop, it::b_self};
  auto                                   f = prepared(caller);
  it::put(*f.target, function_at, {0x2007, it::bx_lr});
  it::put(*f.target, elsewhere, {it::add_r3_1, it::b_self});
  auto const hook = f.target->add_return_hook(
      function_at, {}, popcorn::arch::value_kind::i32,
      [target = f.target.get()](core::returned_call const&) {
        it::set(*target, "pc", elsewhere | 1u);
      });
  auto const result = run_until(f, elsewhere + 2, std::chrono::milliseconds{1000});
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == stop_reason::address);
  CHECK(it::reg(*f.target, "r3") == 1);
}

TEST_CASE("an intercept that returns at an IT instruction lets step(1) run one caller instruction")
{
  auto       f     = prepared(it::load_or_store().code);
  auto const start = f.target->virtual_clock().now().value;
  it::put(
      *f.target, caller_at,
      {it::add_r3_1, it::add_r3_1, it::add_r3_1, it::add_r3_1, it::add_r3_1, it::b_self});
  it::set(*f.target, "lr", caller_at | 1u);
  auto const hook = f.target->add_intercept(it::code_at + 2, [](core::intercept_call const&) {
    return core::intercept_result::returns(std::nullopt);
  });
  REQUIRE(it::step(*f.target).executed.value == 1);
  auto const result = it::step(*f.target);
  CHECK(result.executed.value == 1);
  CHECK(it::reg(*f.target, "pc") == caller_at + 2);
  CHECK(it::reg(*f.target, "r3") == 1);
  CHECK(f.target->virtual_clock().now().value == start + 2);
}

TEST_CASE(
    "an intercept that returns at a plain instruction lets step(1) run one caller instruction")
{
  auto       f     = prepared(it::load_or_store().code);
  auto const start = f.target->virtual_clock().now().value;
  it::put(
      *f.target, caller_at,
      {it::add_r3_1, it::add_r3_1, it::add_r3_1, it::add_r3_1, it::add_r3_1, it::b_self});
  it::set(*f.target, "lr", caller_at | 1u);
  auto const hook   = f.target->add_intercept(it::code_at, [](core::intercept_call const&) {
    return core::intercept_result::returns(std::nullopt);
  });
  auto const result = it::step(*f.target);
  CHECK(result.executed.value == 1);
  CHECK(it::reg(*f.target, "pc") == caller_at + 2);
  CHECK(it::reg(*f.target, "r3") == 1);
  CHECK(f.target->virtual_clock().now().value == start + 1);
  auto const three = it::step(*f.target, 3);
  CHECK(three.executed.value == 3);
  CHECK(it::reg(*f.target, "pc") == caller_at + 8);
  CHECK(it::reg(*f.target, "r3") == 4);
  CHECK(f.target->virtual_clock().now().value == start + 4);
}

TEST_CASE("after stepping an IT block a normal run counts, splits and covers as without the steps")
{
  constexpr std::array<std::uint16_t, 8> loop{0xbf1e,     it::ldr_r3, 0xea43, 0x0302,
                                              it::str_r3, 0x3c01,     0xd1f8, it::b_self};
  constexpr std::uint64_t                pass  = 6;
  auto const                             setup = [&] {
    auto f = prepared(loop);
    it::set(*f.target, "r4", 50);
    return f;
  };
  auto stepped = setup();
  for(std::uint64_t n = 0; n < pass; ++n)
  {
    REQUIRE(it::step(*stepped.target).executed.value == 1);
  }
  auto plain = setup();
  REQUIRE(
      plain.run({.wall_budget = std::chrono::seconds{10}, .budget_left = icount{pass}})
          .executed.value
      == pass);
  REQUIRE(it::capture(*stepped.target) == it::capture(*plain.target));
  for(auto const* f : {&stepped, &plain})
  {
    f->target->enable_coverage({
        {.name = "loop", .start = it::code_at, .size = 0x20}
    });
  }
  auto const runs_before = [](fixture const& f) {
    return core::machine_internals::counters(*f.target).engine_runs;
  };
  auto const stepped_runs = runs_before(stepped);
  auto const plain_runs   = runs_before(plain);
  auto const stepped_end  = run_until(stepped, it::code_at + 14, std::chrono::milliseconds{1000});
  auto const plain_end    = run_until(plain, it::code_at + 14, std::chrono::milliseconds{1000});
  REQUIRE(stepped_end.stopped.has_value());
  REQUIRE(plain_end.stopped.has_value());
  CHECK(stepped_end.stopped->reason == stop_reason::address);
  CHECK(stepped_end.executed == plain_end.executed);
  CHECK(it::capture(*stepped.target) == it::capture(*plain.target));
  CHECK(runs_before(stepped) - stepped_runs == runs_before(plain) - plain_runs);
  CHECK(stepped.target->coverage() == plain.target->coverage());
}

TEST_CASE("stepping onto an IT instruction records its block once, cut at the instruction after it")
{
  constexpr std::array<std::uint16_t, 10> branched{it::cmp_r1, 0xe000,    it::nop, it::ittt_pl,
                                                   it::ldr_r3, 0xea43,    0x0302,  it::str_r3,
                                                   it::nop,    it::b_self};
  constexpr address                       it_at = it::code_at + 6;
  auto                                    f     = prepared(branched);
  f.target->enable_coverage({
      {.name = "code", .start = it::code_at, .size = 0x20}
  });
  std::uint64_t recorded = 0;
  auto const    sink     = f.target->add_trace_sink(
      {core::trace_kind::block}, [&recorded](std::span<core::trace_record const> records) {
        for(auto const& record : records)
        {
          recorded += record.payload[0] == it_at ? 1u : 0u;
        }
      });
  REQUIRE(it::step(*f.target, 4).executed.value == 4);
  CHECK(it::reg(*f.target, "pc") == it::code_at + 10);
  auto const coverage = f.target->coverage();
  REQUIRE(coverage.blocks.size() == 1);
  CHECK(coverage.blocks[0].hits[(it_at - it::code_at) / 2] == 1);
  CHECK(recorded == 1);
  CHECK(
      std::ranges::contains(
          coverage.cuts, core::cut_counter{.start = it_at, .at = it_at + 2, .hits = 1}));
}
