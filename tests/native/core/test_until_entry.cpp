#include <popcorn/core/clock.hpp>
#include <popcorn/core/intercept.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/periph/model.hpp>

#include "../support/inert_model.hpp"
#include "../support/it_block.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "../support/test_model.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace it     = popcorn::testing::it_block;
namespace periph = popcorn::periph;
using popcorn::address;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::testing::m33;
using popcorn::testing::sym;
using popcorn::testing::test_model;

constexpr address       testdev    = 0x4001'0000;
constexpr std::uint32_t irq_source = 3;

class resetting_model final : public popcorn::testing::inert_model
{
public:
  explicit resetting_model(periph::model_context& ctx) noexcept : context_{ctx}
  {}

  void arm(std::uint64_t after)
  {
    std::ignore = context_.events.schedule(icount{context_.clock.now().value + after}, 0, 0);
  }

  void on_event(std::uint32_t, std::uint64_t) override
  {
    reset_now();
    if(end_slice)
    {
      context_.services.end_slice();
    }
  }

  bool end_slice{};

  void reset_now()
  {
    context_.services.request_reset(popcorn::reset_kind::software);
  }

private:
  periph::model_context& context_;
};

struct fixture : popcorn::testing::machine_fixture<>
{
  explicit fixture(bool reset_and_continue = false)
      : popcorn::testing::machine_fixture<>{m33(), "irq", options(reset_and_continue)}
  {
    REQUIRE(run_to_stop().reason == stop_reason::user);
    it::put(*target, it::code_at, {0xbf30, it::b_self});
    it::put(*target, it::code_at + 0x10, {it::nop, 0xe7fd});
    set("r2", testdev);
  }

  static auto options(bool reset_and_continue) -> core::machine_options
  {
    core::machine_options made;
    made.models.emplace("TESTDEV", popcorn::testing::test_model_factory());
    made.models.emplace(
        "UNMODELLED",
        [](periph::model_context& ctx, popcorn::peripheral_desc const&)
            -> std::shared_ptr<periph::model> { return std::make_shared<resetting_model>(ctx); });
    if(reset_and_continue)
    {
      made.on_reset_request = core::reset_request_policy::reset_and_continue;
    }
    return made;
  }

  [[nodiscard]] auto handler() const -> address
  {
    return sym("irq", "irq_handler");
  }

  [[nodiscard]] auto now() const -> std::uint64_t
  {
    return target->virtual_clock().now().value;
  }

  void asleep() const
  {
    set("pc", it::code_at | 1u);
    std::ignore = run({.max_instructions = icount{10}, .wall_budget = std::chrono::seconds{10}});
    REQUIRE(module->idle());
  }

  void awake() const
  {
    set("pc", (it::code_at + 0x10) | 1u);
  }

  void go(std::uint64_t delay) const
  {
    dynamic_cast<test_model&>(*target->model("TESTDEV")).go_delay = delay;
    REQUIRE(target->mem().write(testdev + test_model::ctrl_offset, 4, 1u));
  }

  auto until(core::slice_request request, std::chrono::nanoseconds wall = std::chrono::seconds{10})
      const -> std::pair<std::optional<popcorn::stop>, std::uint64_t>
  {
    request.wall_budget      = wall;
    request.max_instructions = icount{10'000};
    std::uint64_t executed   = 0;
    slices                   = 0;
    for(int slice = 0; slice < 100'000; ++slice)
    {
      request.leave_until     = executed == 0;
      request.continues_count = slice != 0;
      ++slices;
      auto const result = run(request);
      executed += result.executed.value;
      if(result.stopped)
      {
        return {result.stopped, executed};
      }
    }
    return {std::nullopt, executed};
  }

  mutable int slices{};
};
}

TEST_CASE("until at a handler stops at its entry before the first instruction, awake or asleep")
{
  SUBCASE("awake, the interrupt pended before the run")
  {
    fixture f;
    f.awake();
    f.module->set_irq_line(irq_source, true);
    auto const [stopped, executed] = f.until({.until = f.handler()});
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == f.handler());
    CHECK(executed == 0);
    f.module->set_irq_line(irq_source, true);
    auto const [again, ran] = f.until({.until = f.handler()});
    REQUIRE(again.has_value());
    CHECK(again->reason == stop_reason::address);
    CHECK(ran == 4);
  }
  SUBCASE("asleep, woken by the model's interrupt")
  {
    fixture f;
    f.asleep();
    auto const start = f.now();
    f.go(100);
    auto const [stopped, executed] = f.until({.until = f.handler()});
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == f.handler());
    CHECK(executed == 0);
    CHECK(f.now() == start + 100);
  }
  SUBCASE("asleep, the handler in until_also")
  {
    fixture f;
    f.asleep();
    f.go(100);
    auto const [stopped, executed] =
        f.until({.until = it::code_at + 0x10, .until_also = {f.handler()}});
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == f.handler());
    CHECK(executed == 0);
  }
  SUBCASE("asleep, the handler in arrive_at too")
  {
    fixture f;
    f.asleep();
    f.go(100);
    auto const [stopped, executed] = f.until({.until = f.handler(), .arrive_at = {f.handler()}});
    REQUIRE(stopped.has_value());
    CHECK(stopped->where.pc == f.handler());
    CHECK(executed == 0);
  }
}

TEST_CASE("a run that starts on until with nothing pending still leaves it")
{
  fixture f;
  f.awake();
  auto const [stopped, executed] = f.until({.until = it::code_at + 0x10});
  REQUIRE(stopped.has_value());
  CHECK(stopped->reason == stop_reason::address);
  CHECK(executed == 2);
}

TEST_CASE("until at X from X stops there when an intercepted handler returns before X runs")
{
  for(auto const wall :
      {std::chrono::nanoseconds{std::chrono::seconds{10}}, std::chrono::nanoseconds{100}})
  {
    CAPTURE(wall.count());
    fixture    f;
    auto const hook = f.target->add_intercept(f.handler(), [](core::intercept_call const&) {
      return core::intercept_result::returns(std::nullopt);
    });
    f.awake();
    f.module->set_irq_line(irq_source, true);
    auto const [stopped, executed] = f.until({.until = it::code_at + 0x10}, wall);
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == it::code_at + 0x10);
    CHECK(executed == 0);
  }
}

TEST_CASE("until at the reset handler stops at a reset taken before the first instruction")
{
  auto const reset_handler = sym("irq", "Reset_Handler");
  SUBCASE(
      "a reset from an event while asleep, with and without a time bound and a short wall slice")
  {
    for(auto const& [timed, wall] : {
            std::pair{false, std::chrono::nanoseconds{std::chrono::seconds{10}}},
            std::pair{true,  std::chrono::nanoseconds{std::chrono::seconds{10}}},
            std::pair{true,  std::chrono::nanoseconds{100}                     }
    })
    {
      CAPTURE(timed);
      CAPTURE(wall.count());
      fixture f{true};
      f.asleep();
      dynamic_cast<resetting_model&>(*f.target->model("UNMODELLED")).arm(50);
      core::slice_request request{.until = reset_handler};
      if(timed)
      {
        request.until_time =
            popcorn::vtime{f.target->virtual_clock().time().ps + 1'000'000'000'000};
      }
      auto const [stopped, executed] = f.until(std::move(request), wall);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == reset_handler);
      CHECK(executed == 0);
    }
  }
  SUBCASE("a reset an intercept requests at the first instruction, with a time bound")
  {
    fixture    f{true};
    auto const hook =
        f.target->add_intercept(it::code_at + 0x10, [](core::intercept_call const& c) {
          dynamic_cast<resetting_model&>(*c.target().model("UNMODELLED")).reset_now();
          return core::intercept_result::stop(stop_reason::user);
        });
    f.awake();
    auto const [stopped, executed] = f.until(
        {.until      = reset_handler,
         .until_time = popcorn::vtime{f.target->virtual_clock().time().ps + 1'000'000'000'000}});
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == reset_handler);
    CHECK(executed == 0);
  }
}

TEST_CASE("an arrival stops the slice when an end of slice or a mail comes in the same turn")
{
  auto const reset_handler = sym("irq", "Reset_Handler");
  SUBCASE("a reset from an event that also ends the slice, while asleep")
  {
    fixture f{true};
    f.asleep();
    auto& model     = dynamic_cast<resetting_model&>(*f.target->model("UNMODELLED"));
    model.end_slice = true;
    model.arm(50);
    auto const [stopped, executed] = f.until({.until = reset_handler});
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == reset_handler);
    CHECK(executed == 0);
  }
  SUBCASE("an intercepted handler that posts a mail and returns to X")
  {
    fixture    f;
    auto const hook = f.target->add_intercept(f.handler(), [](core::intercept_call const& c) {
      c.target().interrupt();
      return core::intercept_result::returns(std::nullopt);
    });
    f.awake();
    f.module->set_irq_line(irq_source, true);
    auto const [stopped, executed] = f.until({.until = it::code_at + 0x10});
    REQUIRE(stopped.has_value());
    CHECK(stopped->reason == stop_reason::address);
    CHECK(stopped->where.pc == it::code_at + 0x10);
    CHECK(executed == 0);
  }
}

TEST_CASE("until at the reset handler stops at a reset taken while the core is held, no time bound")
{
  auto const reset_handler = sym("irq", "Reset_Handler");
  fixture    f{true};
  f.asleep();
  f.target->hold_core(true);
  dynamic_cast<resetting_model&>(*f.target->model("UNMODELLED")).arm(50);
  auto const [stopped, executed] = f.until({.until = reset_handler});
  REQUIRE(stopped.has_value());
  CHECK(stopped->reason == stop_reason::address);
  CHECK(stopped->where.pc == reset_handler);
  CHECK(executed == 0);
}

TEST_CASE("until at the instruction after a wfi stops at the wake, not as the core falls asleep")
{
  constexpr address after = it::code_at + 2;
  for(auto const wall :
      {std::chrono::nanoseconds{std::chrono::seconds{10}}, std::chrono::nanoseconds{100}})
  {
    CAPTURE(wall.count());
    SUBCASE("awake before the wfi, masked wake")
    {
      fixture f;
      f.set("pc", it::code_at | 1u);
      f.set("primask", 1);
      auto const start = f.now();
      f.go(100);
      auto const [stopped, executed] = f.until({.until = after}, wall);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == after);
      CHECK(executed == 1);
      CHECK(f.now() == start + 100);
    }
    SUBCASE("awake before the wfi, the handler runs and returns there")
    {
      fixture f;
      f.set("pc", it::code_at | 1u);
      auto const start = f.now();
      f.go(100);
      auto const [stopped, executed] = f.until({.until = after}, wall);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == after);
      CHECK(executed == 5);
      CHECK(f.now() == start + 104);
    }
    SUBCASE("asleep at the start, masked wake")
    {
      fixture f;
      f.asleep();
      f.set("primask", 1);
      auto const start = f.now();
      f.go(100);
      auto const [stopped, executed] = f.until({.until = after}, wall);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == after);
      CHECK(executed == 0);
      CHECK(f.now() == start + 100);
    }
    SUBCASE("asleep across several slices, masked wake")
    {
      fixture f;
      f.asleep();
      f.set("primask", 1);
      auto const start = f.now();
      f.go(25'000);
      auto const [stopped, executed] = f.until({.until = after}, wall);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == after);
      CHECK(executed == 0);
      CHECK(f.now() == start + 25'000);
      MESSAGE("slices while asleep: ", f.slices);
      CHECK(f.slices > 1);
    }
    SUBCASE("asleep at the start, the handler returns there")
    {
      fixture f;
      f.asleep();
      auto const start = f.now();
      f.go(100);
      auto const [stopped, executed] = f.until({.until = after}, wall);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == after);
      CHECK(executed == 4);
      CHECK(f.now() == start + 104);
    }
    SUBCASE("a step over the wfi with a masked line pending, then until")
    {
      fixture f;
      f.set("pc", it::code_at | 1u);
      f.set("primask", 1);
      f.module->set_irq_line(irq_source, true);
      REQUIRE(
          f.run({.wall_budget = std::chrono::seconds{10}, .exact_instructions = icount{1}})
              .executed.value
          == 1);
      auto const [stopped, executed] = f.until({.until = after}, wall);
      REQUIRE(stopped.has_value());
      CHECK(stopped->reason == stop_reason::address);
      CHECK(stopped->where.pc == after);
      CHECK(executed == 0);
    }
    SUBCASE("no wake source: IDLE, or TIME with a time bound")
    {
      fixture f;
      f.set("pc", it::code_at | 1u);
      auto const idle = f.run(
          {.max_instructions = icount{10'000},
           .wall_budget      = wall,
           .until            = after,
           .exact_idle_stop  = true});
      REQUIRE(idle.stopped.has_value());
      CHECK(idle.stopped->reason == stop_reason::idle);
      auto const timed = f.until(
          {.until      = after,
           .until_time = popcorn::vtime{f.target->virtual_clock().time().ps + 1'000'000'000}},
          wall);
      REQUIRE(timed.first.has_value());
      CHECK(timed.first->reason == stop_reason::time);
    }
  }
}
