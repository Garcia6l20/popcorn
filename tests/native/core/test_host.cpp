#include <popcorn/core/errors.hpp>
#include <popcorn/core/host.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/trace.hpp>
#include <popcorn/core/wall_pacer.hpp>

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "../support/test_model.hpp"

#include <doctest/doctest.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <exception>
#include <functional>
#include <latch>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::address;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::m33;
using popcorn::testing::sym;
using namespace std::chrono_literals;

constexpr auto long_wall = std::chrono::seconds{60};

struct test_failure : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

class stop_at_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  static constexpr std::uint32_t stop_event = 7;

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    if(kind == stop_event)
    {
      attached_services().request_stop(stop_reason::user, "at");
      return;
    }
    test_arch::on_event(kind, payload);
  }
};

class ticking_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  static constexpr std::uint32_t tick_event = 9;
  static constexpr std::uint64_t period     = 1'000;
  static constexpr address       counter_at = 0x2001'0000;

  std::uint64_t ticks      = 0;
  std::uint64_t request_at = 0;

  void arm()
  {
    std::ignore = attached_events().schedule(icount{period}, tick_event, 0);
  }

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    if(kind == tick_event)
    {
      ++ticks;
      std::ignore = attached_services().write(
          counter_at, 4, static_cast<std::uint32_t>(ticks), popcorn::initiator::debugger);
      if(ticks == request_at)
      {
        attached_services().request_stop(stop_reason::user, "requested");
      }
      std::ignore =
          attached_events().schedule(icount{attached_clock().now().value + period}, tick_event, 0);
      return;
    }
    test_arch::on_event(kind, payload);
  }
};

class recording_arch final : public popcorn::testing::test_arch
{
public:
  recording_arch(popcorn::core_desc const& core, std::atomic<std::thread::id>* destroyed_on)
      : test_arch{core}, destroyed_on_{destroyed_on}
  {}

  recording_arch(recording_arch const&)                    = delete;
  auto operator=(recording_arch const&) -> recording_arch& = delete;

  ~recording_arch() override
  {
    destroyed_on_->store(std::this_thread::get_id());
  }

private:
  std::atomic<std::thread::id>* destroyed_on_;
};

class poking_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  core::machine* poke = nullptr;

  auto on_interrupt(std::uint32_t intno) -> popcorn::arch::trap_result override
  {
    if(poke != nullptr)
    {
      std::exchange(poke, nullptr)->interrupt();
    }
    return test_arch::on_interrupt(intno);
  }
};

class resetting_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  static constexpr std::uint32_t reset_event = 8;
  static constexpr std::uint32_t stall_event = 9;

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    if(kind == reset_event)
    {
      attached_services().request_reset(popcorn::reset_kind::software);
      return;
    }
    if(kind == stall_event)
    {
      stalled = true;
      while(not released)
      {
        std::this_thread::sleep_for(100us);
      }
      return;
    }
    test_arch::on_event(kind, payload);
  }

  void reset(address reset_vector) override
  {
    test_arch::reset(reset_vector);
    if(rearms > 0)
    {
      --rearms;
      std::ignore = attached_events().schedule(icount{rearm_after}, reset_event, 0);
    }
  }

  int               rearms{};
  std::uint64_t     rearm_after{};
  std::atomic<bool> stalled{false};
  std::atomic<bool> released{false};
};

constexpr std::uint64_t ps_per_instruction = 250'000;

auto at_instruction(std::uint64_t count) -> vtime
{
  return vtime{count * ps_per_instruction};
}

auto sram(core::machine& m) -> std::vector<std::byte>
{
  std::vector<std::byte> bytes(786'432);
  REQUIRE(m.mem().read_block(0x2000'0000, bytes).has_value());
  return bytes;
}

auto alu_entry_fixture(std::uint32_t loops) -> popcorn::testing::machine_fixture<>
{
  popcorn::testing::machine_fixture<> f{m33(), "alu", core::machine_options{}};
  f.set("r0", loops);
  return f;
}

auto alu(std::uint32_t loops) -> std::unique_ptr<core::machine>
{
  return std::move(alu_entry_fixture(loops).target);
}

auto idle_forever() -> std::unique_ptr<core::machine>
{
  popcorn::testing::machine_fixture<> f{m33(), "idle", core::machine_options{}};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  f.set("pc", sym("idle", "idle_forever"));
  return std::move(f.target);
}

auto one(std::unique_ptr<core::machine> member) -> std::vector<std::unique_ptr<core::machine>>
{
  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(std::move(member));
  return members;
}

struct hosted
{
  std::vector<core::hook_handle> hooks{};
  std::unique_ptr<core::host>    on{};

  explicit hosted(
      std::unique_ptr<core::machine> member,
      core::slice_bounds             bounds = {},
      core::host_hooks               calls  = {})
  {
    adopt(std::move(member), bounds, std::move(calls));
  }

  hosted() = default;

  void adopt(
      std::unique_ptr<core::machine> member,
      core::slice_bounds             bounds = {},
      core::host_hooks               calls  = {})
  {
    on = std::make_unique<core::host>(one(std::move(member)), bounds, std::move(calls));
  }

  auto run(core::run_goal goal) const -> core::host_future<core::goal_result>
  {
    auto held = on->lock();
    return on->run(held, 0, std::move(goal));
  }

  void start(std::optional<core::pacing> paced = {}) const
  {
    auto held = on->lock();
    on->start(held, 0, paced);
  }

  auto wait(core::waiter_spec spec) const -> core::waiter_handle
  {
    auto held = on->lock();
    return on->wait(held, 0, std::move(spec));
  }

  auto post(std::move_only_function<void(core::machine&)> body, std::optional<vtime> at = {}) const
      -> core::host_future<vtime>
  {
    auto held = on->lock();
    return on->post(held, 0, std::move(body), at);
  }

  auto reg(std::string_view name) const -> std::uint64_t
  {
    return core::access(
        *on, 0, [name](core::machine& m) { return m.regs().read(*m.regs().find(name)); });
  }

  auto now() const -> vtime
  {
    return core::access(*on, 0, [](core::machine& m) { return m.virtual_clock().time(); });
  }
};

auto settles(std::function_ref<bool()> reached, std::chrono::milliseconds limit = 5s) -> bool
{
  auto const until = std::chrono::steady_clock::now() + limit;
  while(not reached())
  {
    if(std::chrono::steady_clock::now() > until)
    {
      return false;
    }
    std::this_thread::sleep_for(100us);
  }
  return true;
}

auto drive(core::machine& m, core::run_goal const& goal, core::slice_bounds bounds)
    -> core::goal_result
{
  auto   remaining = goal.budget;
  auto   left      = goal.exact;
  icount executed{};
  for(;;)
  {
    auto const slice = m.run_slice({
        .max_instructions   = bounds.max_instructions,
        .wall_budget        = long_wall,
        .until              = goal.until,
        .budget_left        = remaining,
        .exact_instructions = left,
        .until_time         = goal.until_time,
        .leave_until        = executed.value == 0,
    });
    executed.value += slice.executed.value;
    if(slice.stopped)
    {
      return {.stopped = *slice.stopped, .executed = executed};
    }
    if(remaining)
    {
      remaining = icount{remaining->value - std::min(remaining->value, slice.executed.value)};
    }
    if(left)
    {
      left = icount{
          std::max<std::uint64_t>(left->value - std::min(left->value, slice.executed.value), 1)};
    }
  }
}

auto alu_regs(core::machine& m) -> std::vector<std::uint64_t>
{
  std::vector<std::uint64_t> values;
  for(auto const* name : {"r0", "r1", "r2", "r3", "pc"})
  {
    values.push_back(m.regs().read(*m.regs().find(name)));
  }
  return values;
}

auto thread_cpu(pthread_t thread) -> std::chrono::nanoseconds
{
  clockid_t clock{};
  REQUIRE(pthread_getcpuclockid(thread, &clock) == 0);
  timespec spent{};
  REQUIRE(clock_gettime(clock, &spent) == 0);
  return std::chrono::seconds{spent.tv_sec} + std::chrono::nanoseconds{spent.tv_nsec};
}

void require_error(std::exception_ptr const& error, auto check)
{
  REQUIRE(error);
  try
  {
    std::rethrow_exception(error);
  }
  catch(...)
  {
    check();
  }
}
}

TEST_CASE("parked access runs on the caller thread and starts no host thread")
{
  std::atomic<int> started{0};
  hosted           h{alu(10), {}, {.thread_started = [&started] { ++started; }}};
  auto const       pc = core::access(*h.on, 0, [](core::machine& m) {
    return std::pair{m.regs().pc(), std::this_thread::get_id()};
  });
  CHECK(pc.first == sym("alu", "alu_entry"));
  CHECK(pc.second == std::this_thread::get_id());
  auto const at = h.post([](core::machine& m) { m.regs().write(*m.regs().find("r0"), 5); });
  CHECK(at.done());
  CHECK(at.get() == vtime{0});
  CHECK(h.reg("r0") == 5);
  CHECK(h.on->state(0) == core::host_state::parked);
  CHECK(started == 0);
}

TEST_CASE("a goal to an address equals a run_slice loop on a twin machine")
{
  core::slice_bounds const bounds{.max_instructions = icount{10'000}};
  core::run_goal           goal{.until = sym("alu", "alu_done")};
  auto                     twin     = alu(100'000);
  auto const               expected = drive(*twin, goal, bounds);
  hosted                   h{alu(100'000), bounds};
  auto const               got = h.run(std::move(goal)).get();
  CHECK(got.stopped.reason == stop_reason::address);
  CHECK(got.stopped.reason == expected.stopped.reason);
  CHECK(got.stopped.instructions == expected.stopped.instructions);
  CHECK(got.stopped.time == expected.stopped.time);
  CHECK(got.stopped.where.pc == expected.stopped.where.pc);
  CHECK(got.executed == expected.executed);
  CHECK(h.on->state(0) == core::host_state::parked);
}

TEST_CASE("a budget carried across slices stops where one slice with the budget stops")
{
  auto       twin      = alu(1'000'000);
  auto const one_slice = twin->run_slice(
      {.max_instructions = icount{1'000'000},
       .wall_budget      = long_wall,
       .budget_left      = icount{10'000}});
  REQUIRE(one_slice.stopped.has_value());
  hosted     h{alu(1'000'000), {.max_instructions = icount{1000}}};
  auto const got = h.run({.budget = icount{10'000}}).get();
  CHECK(got.stopped.reason == stop_reason::budget);
  CHECK(got.stopped.instructions == one_slice.stopped->instructions);
  CHECK(got.executed == one_slice.executed);
}

TEST_CASE("an exact step of 7 executes 7 instructions")
{
  hosted     h{alu(1000)};
  auto const got = h.run({.exact = icount{7}}).get();
  CHECK(got.stopped.reason == stop_reason::budget);
  CHECK(got.executed == icount{7});
  CHECK(got.stopped.instructions == icount{7});
}

TEST_CASE("a goal of budget 0 stops at once and a goal at its until address leaves it")
{
  hosted     h{alu(1000)};
  auto const none = h.run({.budget = icount{0}}).get();
  CHECK(none.stopped.reason == stop_reason::budget);
  CHECK(none.executed == icount{0});
  auto const body  = sym("alu", "alu_body");
  auto const first = h.run({.until = body}).get();
  CHECK(first.stopped.where.pc == body);
  auto const again = h.run({.until = body}).get();
  CHECK(again.stopped.reason == stop_reason::address);
  CHECK(again.executed == icount{5});
}

TEST_CASE("read commands while running land at boundaries and leave the goal unchanged")
{
  constexpr std::uint32_t loops = 2'000'000;
  core::run_goal          goal{.until = sym("alu", "alu_done")};
  auto                    twin       = alu(loops);
  auto const              expected   = drive(*twin, goal, {});
  auto const              twin_regs  = alu_regs(*twin);
  auto const              twin_trace = twin->trace().records();

  hosted                                h{alu(loops)};
  auto const                            start = h.now();
  auto const                            done  = h.run(std::move(goal));
  std::vector<core::host_future<vtime>> reads;
  std::atomic<std::uint64_t>            seen{0};
  for(int i = 0; i < 1000; ++i)
  {
    reads.push_back(
        h.post([&seen](core::machine& m) { seen = m.regs().read(*m.regs().find("r2")); }));
  }
  auto const got     = done.get();
  auto       running = 0;
  for(auto const& read : reads)
  {
    auto const at = read.get();
    CHECK(at >= start);
    CHECK(at <= got.stopped.time);
    running += at < got.stopped.time ? 1 : 0;
  }
  MESSAGE("reads served while running: " << running);
  CHECK(running > 0);
  CHECK(got.stopped.reason == expected.stopped.reason);
  CHECK(got.stopped.instructions == expected.stopped.instructions);
  CHECK(got.executed == expected.executed);
  core::access(*h.on, 0, [&](core::machine& m) {
    CHECK(alu_regs(m) == twin_regs);
    CHECK(m.trace().records() == twin_trace);
  });
}

TEST_CASE("a command posted while running completes after the lock is dropped")
{
  hosted h{alu(0)};
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::running; }));
  core::host_future<vtime> read;
  {
    auto held = h.on->lock();
    CHECK_FALSE(h.on->parked(held, 0));
    read = h.on->post(held, 0, [](core::machine&) {});
  }
  CHECK(read.wait_for(5s));
  std::ignore = read.get();
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("probe counts recorded on the host thread are read from another thread")
{
  auto       member = alu(0);
  auto const probe  = member->add_probe(sym("alu", "alu_body") + 2);
  hosted     h{std::move(member)};
  h.start();
  CHECK(settles([&] { return probe.hits->first().has_value() && probe.hits->count() > 1'000; }));
  auto const first = probe.hits->first();
  REQUIRE(first.has_value());
  CHECK(first->ps > 0);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("halt from another thread parks a free run within 10 ms")
{
  hosted h{alu(0)};
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::running; }));
  std::this_thread::sleep_for(20ms);
  auto const before = std::chrono::steady_clock::now();
  auto const end    = h.on->halt(0);
  auto const took   = std::chrono::steady_clock::now() - before;
  CHECK_FALSE(end.has_value());
  CHECK(took < 10ms);
  CHECK(h.on->state(0) == core::host_state::parked);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("an idle free run sleeps and a posted command wakes it")
{
  std::atomic<pthread_t> thread{};
  hosted h{idle_forever(), {}, {.thread_started = [&thread] { thread = pthread_self(); }}};
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const spent_before = thread_cpu(thread);
  std::this_thread::sleep_for(200ms);
  auto const spent = thread_cpu(thread) - spent_before;
  MESSAGE("host thread CPU over 200 ms idle: " << spent.count() << " ns");
  CHECK(spent < 5ms);
  auto const read = h.post([](core::machine&) {});
  CHECK(read.wait_for(5s));
  CHECK(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a handler exception fails its goal with the same type and the next goal runs")
{
  auto   made       = alu(1000);
  auto   throw_once = std::make_shared<bool>(true);
  hosted h;
  h.hooks.push_back(
      made->add_intercept(sym("alu", "alu_body"), [throw_once](core::intercept_call const&) {
        if(std::exchange(*throw_once, false))
        {
          throw test_failure{"boom"};
        }
        return core::intercept_result::proceed();
      }));
  h.adopt(std::move(made));
  CHECK_THROWS_AS(h.run({.until = sym("alu", "alu_done")}).get(), test_failure);
  CHECK(h.on->state(0) == core::host_state::parked);
  auto const next = h.run({.until = sym("alu", "alu_done")}).get();
  CHECK(next.stopped.reason == stop_reason::address);
}

auto rethrows_as_test_failure(std::exception_ptr const& error) -> bool
{
  try
  {
    std::rethrow_exception(error);
  }
  catch(test_failure const&)
  {
    return true;
  }
  catch(...)
  {
    return false;
  }
}

TEST_CASE("a finish that throws after a failed goal chains both errors")
{
  auto   made = alu(1000);
  hosted h;
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [](core::intercept_call const&) -> core::intercept_result { throw test_failure{"run"}; }));
  h.adopt(std::move(made));
  auto const goal =
      h.run({.until = sym("alu", "alu_done"), .finish = [](core::machine&, popcorn::stop const*) {
               throw test_failure{"finish"};
             }});
  try
  {
    std::ignore = goal.get();
    FAIL("the goal did not fail");
  }
  catch(core::chained_error const& chained)
  {
    CHECK(rethrows_as_test_failure(chained.raised()));
    CHECK(rethrows_as_test_failure(chained.during()));
  }
}

TEST_CASE("a free run ended by a handler holds the end until halt")
{
  auto   made       = alu(1000);
  auto   throw_once = std::make_shared<std::atomic<bool>>(true);
  hosted h;
  h.hooks.push_back(
      made->add_intercept(sym("alu", "alu_done"), [throw_once](core::intercept_call const&) {
        if(throw_once->exchange(false))
        {
          throw test_failure{"held"};
        }
        return core::intercept_result::proceed();
      }));
  h.adopt(std::move(made));
  core::host_future<popcorn::stop> pending;
  {
    auto held = h.on->lock();
    h.on->start(held, 0);
    pending = h.on->wait(held, 0, {.ready = [] { return false; }}).future();
  }
  CHECK_THROWS_AS(pending.get(), test_failure);
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::parked; }));
  auto const later = h.wait({}).future();
  CHECK(later.done());
  CHECK_THROWS_AS(later.get(), test_failure);

  CHECK_THROWS_AS(
      core::access(*h.on, 0, [](core::machine&) { return 0; }), popcorn::machine_running);
  vtime      inside{};
  auto const direct = h.post([&inside](core::machine& m) { inside = m.virtual_clock().time(); });
  CHECK(direct.done());
  CHECK(direct.get() == inside);
  {
    auto held = h.on->lock();
    CHECK(h.on->busy(held, 0));
    CHECK(h.on->session_open(held, 0));
    CHECK(h.on->parked(held, 0));
    CHECK_THROWS_AS(h.on->start(held, 0), popcorn::machine_busy);
  }

  auto const end = h.on->halt(0);
  REQUIRE(end.has_value());
  require_error(std::get<std::exception_ptr>(*end), [] { CHECK_THROWS_AS(throw, test_failure); });
  CHECK(h.now() == inside);
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::running; }));
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a second goal while one runs throws machine_busy")
{
  hosted     h{alu(0)};
  auto const first = h.run({.until = sym("alu", "alu_done")});
  {
    auto held = h.on->lock();
    CHECK_THROWS_AS(std::ignore = h.on->run(held, 0, {}), popcorn::machine_busy);
  }
  h.on->cancel(0);
  CHECK_THROWS_AS(first.get(), core::operation_cancelled);
  CHECK(h.on->state(0) == core::host_state::parked);
}

TEST_CASE("sync access while running throws machine_running at once")
{
  hosted     h{alu(0)};
  auto const goal = h.run({.until = sym("alu", "alu_done")});
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::running; }));
  auto const before = std::chrono::steady_clock::now();
  CHECK_THROWS_AS(h.reg("r0"), popcorn::machine_running);
  CHECK(std::chrono::steady_clock::now() - before < 10ms);
  h.on->cancel(0);
  CHECK_THROWS_AS(goal.get(), core::operation_cancelled);
}

TEST_CASE("a hook that accesses its own host runs inline")
{
  auto                       made = alu(1000);
  hosted                     h;
  std::atomic<core::host*>   self{};
  std::atomic<std::uint64_t> pc{};
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&self, &pc](core::intercept_call const&) {
        pc = core::access(*self.load(), 0, [](core::machine& m) { return m.regs().pc(); });
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(std::move(made));
  self           = h.on.get();
  auto const got = h.run({.until = sym("alu", "alu_done")}).get();
  CHECK(got.stopped.reason == stop_reason::address);
  CHECK(pc == sym("alu", "alu_body"));
}

TEST_CASE("destruction while running, while idle and with a command in flight")
{
  SUBCASE("running")
  {
    hosted h{alu(0)};
    h.start();
    REQUIRE(settles([&] { return h.on->state(0) == core::host_state::running; }));
    h.on.reset();
  }
  SUBCASE("idle")
  {
    hosted h{idle_forever()};
    h.start();
    REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
    h.on.reset();
  }
  SUBCASE("command in flight")
  {
    auto                     made = alu(0);
    hosted                   h;
    std::atomic<core::host*> self{};
    std::latch               in_hook{1};
    std::latch               posted{1};
    h.hooks.push_back(made->add_intercept(
        sym("alu", "alu_body"),
        [&self, &in_hook, &posted](core::intercept_call const&) {
          in_hook.count_down();
          posted.wait();
          self.load()->close();
          return core::intercept_result::proceed();
        },
        core::intercept_mode::once));
    h.adopt(std::move(made));
    self            = h.on.get();
    auto const goal = h.run({});
    in_hook.wait();
    auto const read = h.post([](core::machine&) {});
    posted.count_down();
    CHECK_THROWS_AS(read.get(), core::machine_closed);
    CHECK_THROWS_AS(goal.get(), core::machine_closed);
    REQUIRE(settles([&] { return h.on->state(0) == core::host_state::stopping; }));
    h.on->close();
    h.on->close();
    CHECK_NOTHROW(std::ignore = h.reg("r0"));
    auto held = h.on->lock();
    CHECK_THROWS_AS(h.on->start(held, 0), core::machine_closed);
  }
}

struct blocking_hook
{
  std::latch        entered{1};
  std::atomic<bool> release{false};
  std::atomic<bool> stopped{false};
};

auto blocked_host(blocking_hook& blocking) -> hosted
{
  auto   made = alu(0);
  hosted h;
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&blocking](core::intercept_call const&) {
        blocking.entered.count_down();
        while(not blocking.release.load())
        {
          std::this_thread::sleep_for(1ms);
        }
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(std::move(made), {}, {.thread_stopping = [&blocking] { blocking.stopped = true; }});
  return h;
}

TEST_CASE("a finish that throws after a cancel chains it with the cancel")
{
  blocking_hook blocking;
  auto          made = alu(0);
  hosted        h;
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&blocking](core::intercept_call const&) {
        blocking.entered.count_down();
        while(not blocking.release.load())
        {
          std::this_thread::sleep_for(1ms);
        }
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(std::move(made));
  auto const goal =
      h.run({.budget = icount{10'000}, .finish = [](core::machine&, popcorn::stop const*) {
               throw test_failure{"finish"};
             }});
  blocking.entered.wait();
  auto const parks = h.on->request_cancel(0);
  REQUIRE(parks.has_value());
  blocking.release = true;
  h.on->wait_settled(0, {.finish = true, .with_host = true, .parks = *parks});
  REQUIRE(goal.done());
  try
  {
    std::ignore = goal.get();
    FAIL("the goal did not fail");
  }
  catch(core::chained_error const& chained)
  {
    CHECK(rethrows_as_test_failure(chained.raised()));
    CHECK_THROWS_AS(std::rethrow_exception(chained.during()), core::operation_cancelled);
  }
}

TEST_CASE("a halt after a separate goal check halts the goal, refuse_goal leaves it running")
{
  {
    blocking_hook blocking;
    auto          h = blocked_host(blocking);
    {
      auto held = h.on->lock();
      CHECK_FALSE(h.on->busy(held, 0));
    }
    auto const goal = h.run({.budget = icount{10'000}});
    blocking.entered.wait();
    auto const ticket = h.on->request_halt(0);
    blocking.release  = true;
    h.on->wait_settled(0, ticket);
    std::ignore = h.on->finish_halt(0, ticket);
    CHECK_THROWS_AS(goal.get(), core::operation_cancelled);
  }
  {
    blocking_hook blocking;
    auto          h = blocked_host(blocking);
    {
      auto held = h.on->lock();
      CHECK_FALSE(h.on->busy(held, 0));
    }
    auto const goal = h.run({.budget = icount{10'000}});
    blocking.entered.wait();
    CHECK_THROWS_AS(std::ignore = h.on->halt(0, true), popcorn::machine_busy);
    CHECK_FALSE(goal.done());
    blocking.release = true;
    CHECK(goal.get().stopped.reason == stop_reason::budget);
  }
}

TEST_CASE("an abandoned host fails its requests and returns at once while a hook blocks")
{
  blocking_hook blocking;
  auto          h    = blocked_host(blocking);
  auto const    goal = h.run({});
  blocking.entered.wait();
  auto const queued = h.post([](core::machine&) {});
  h.on->abandon_thread();
  CHECK(h.on->abandoned());
  CHECK_THROWS_AS(queued.get(), core::machine_closed);
  CHECK_THROWS_AS(h.post([](core::machine&) {}).get(), core::machine_closed);
  CHECK_FALSE(h.on->halt(0).has_value());
  h.on->cancel(0);
  h.on->close();
  CHECK_THROWS_AS(std::ignore = h.reg("r0"), core::machine_closed);
  CHECK_FALSE(goal.done());
  blocking.release = true;
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  REQUIRE(settles([&] { return blocking.stopped.load(); }));
  h.on.reset();
}

TEST_CASE("an abandon fails a waiter whose predicate the blocked thread runs, leaving it alone")
{
  hosted                             h{idle_forever()};
  std::latch                         entered{1};
  std::atomic<bool>                  release{false};
  std::atomic<bool>                  returned{false};
  auto                               sentinel = std::make_shared<int>();
  std::weak_ptr<int> const           watched  = sentinel;
  std::optional<core::waiter_handle> waiting;
  {
    auto held = h.on->lock();
    h.on->start(held, 0);
    waiting = h.on->wait(held, 0, {.ready = [sentinel, &entered, &release, &returned] {
                           entered.count_down();
                           while(not release.load())
                           {
                             std::this_thread::sleep_for(1ms);
                           }
                           CHECK(sentinel.use_count() >= 1);
                           returned = true;
                           return false;
                         }});
    sentinel.reset();
  }
  entered.wait();
  h.on->abandon_thread();
  CHECK_THROWS_AS(waiting->future().get(), core::machine_closed);
  CHECK_FALSE(watched.expired());
  release = true;
  REQUIRE(settles([&] { return returned.load(); }));
  waiting.reset();
  h.on.reset();
}

TEST_CASE("a wait on an abandoned host fails at once")
{
  blocking_hook blocking;
  auto          h = blocked_host(blocking);
  h.start();
  blocking.entered.wait();
  h.on->abandon_thread();
  auto const waiting = h.wait({.ready = [] { return false; }});
  CHECK(waiting.future().wait_for(2s));
  CHECK_THROWS_AS(std::ignore = waiting.future().get(), core::machine_closed);
  blocking.release = true;
  REQUIRE(settles([&] { return blocking.stopped.load(); }));
  h.on.reset();
}

TEST_CASE("a close waiting for a blocked hook leaves close_for and abandon_thread free")
{
  blocking_hook blocking;
  std::latch    closing{1};
  auto          made = alu(0);
  hosted        h;
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&blocking](core::intercept_call const&) {
        blocking.entered.count_down();
        while(not blocking.release.load())
        {
          std::this_thread::sleep_for(1ms);
        }
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  std::atomic<std::thread::id> closer_id{};
  h.adopt(
      std::move(made), {},
      {.thread_stopping = [&blocking] { blocking.stopped = true; },
       .before_block =
           [&] {
             if(std::this_thread::get_id() == closer_id.load())
             {
               closing.count_down();
             }
           }});
  auto const goal = h.run({});
  blocking.entered.wait();
  std::atomic<bool> closed{false};
  std::jthread      closer{[&] {
    closer_id = std::this_thread::get_id();
    h.on->close();
    CHECK(h.on->abandoned());
    closed = true;
  }};
  closing.wait();
  std::atomic<bool> gave_up{false};
  std::jthread      bounded{[&] {
    CHECK_FALSE(h.on->close_for(50ms));
    h.on->abandon_thread();
    gave_up = true;
  }};
  CHECK(settles([&] { return gave_up.load(); }, 2s));
  CHECK(h.on->abandoned());
  blocking.release = true;
  REQUIRE(settles([&] { return closed.load(); }));
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  REQUIRE(settles([&] { return blocking.stopped.load(); }));
  closer.join();
  bounded.join();
  h.on.reset();
}

TEST_CASE("a close from another host's thread does not wait for a join in progress")
{
  std::atomic<bool> other_closed{false};
  std::latch        stopping{1};
  hosted            joined{alu(0), {}, {.thread_stopping = [&] {
                  stopping.count_down();
                  std::ignore = settles([&] { return other_closed.load(); }, 2s);
                           }}};
  joined.start();
  std::jthread closer{[&] { joined.on->close(); }};
  stopping.wait();
  auto   made = alu(10);
  hosted other;
  other.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        joined.on->close();
        other_closed = true;
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  other.adopt(std::move(made));
  auto const goal = other.run({.until = sym("alu", "alu_done")});
  CHECK(settles([&] { return other_closed.load(); }, 1s));
  std::ignore = goal.get();
  closer.join();
}

TEST_CASE("a halt finished after a new goal started keeps that goal's cancel request")
{
  hosted h{alu(0)};
  h.start();
  auto const halting = h.on->request_halt(0);
  h.on->wait_settled(0, halting);
  auto const goal  = h.run({});
  auto const parks = h.on->request_cancel(0);
  REQUIRE(parks.has_value());
  std::ignore = h.on->finish_halt(0, halting);
  CHECK(h.on->wait_settled(0, {.finish = true, .with_host = true, .parks = *parks}, 5s));
  CHECK_THROWS_AS(std::ignore = goal.get(), core::operation_cancelled);
}

TEST_CASE("a halt finished after a new free run started leaves that free run open")
{
  hosted h{alu(0)};
  h.start();
  auto const halting = h.on->request_halt(0);
  h.on->wait_settled(0, halting);
  h.start();
  CHECK_FALSE(h.on->finish_halt(0, halting).has_value());
  {
    auto held = h.on->lock();
    CHECK(h.on->session_open(held, 0));
  }
  auto const again = h.on->request_halt(0);
  REQUIRE(again.finish);
  REQUIRE(h.on->wait_settled(0, again, 5s));
  std::ignore = h.on->finish_halt(0, again);
  CHECK(h.on->state(0) == core::host_state::parked);
  auto held = h.on->lock();
  CHECK_FALSE(h.on->session_open(held, 0));
}

TEST_CASE("an abandon after a close_for that timed out still gives the host up")
{
  blocking_hook blocking;
  auto          h    = blocked_host(blocking);
  auto const    goal = h.run({});
  blocking.entered.wait();
  CHECK_FALSE(h.on->close_for(50ms));
  CHECK_FALSE(h.on->abandoned());
  h.on->abandon_thread();
  CHECK(h.on->abandoned());
  CHECK_THROWS_AS(h.post([](core::machine&) {}).get(), core::machine_closed);
  CHECK_FALSE(h.on->halt(0).has_value());
  blocking.release = true;
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  REQUIRE(settles([&] { return blocking.stopped.load(); }));
  h.on.reset();
}

TEST_CASE("an abandoned thread's orphan expires once it left the engine, hooks then go")
{
  blocking_hook blocking;
  auto          made = alu(0);
  auto   other       = made->add_intercept(sym("alu", "alu_done"), [](core::intercept_call const&) {
    return core::intercept_result::proceed();
  });
  hosted h;
  h.hooks.push_back(std::move(other));
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&blocking](core::intercept_call const&) {
        blocking.entered.count_down();
        while(not blocking.release.load())
        {
          std::this_thread::sleep_for(1ms);
        }
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(std::move(made));
  auto const engine = h.on->member_owner(0);
  auto const goal   = h.run({});
  blocking.entered.wait();
  h.on->abandon_thread();
  auto const orphan = h.on->orphan();
  h.on.reset();
  CHECK_FALSE(orphan.expired());
  blocking.release = true;
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  REQUIRE(settles([&] { return orphan.expired(); }));
  h.hooks.clear();
  CHECK(engine.use_count() == 1);
}

TEST_CASE("a supersede on an abandoned host whose orphan left does nothing")
{
  blocking_hook blocking;
  auto          h    = blocked_host(blocking);
  auto const    goal = h.run({});
  blocking.entered.wait();
  h.on->abandon_thread();
  auto const orphan = h.on->orphan();
  blocking.release  = true;
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  REQUIRE(settles([&] { return orphan.expired(); }));
  auto held = h.on->lock();
  CHECK_THROWS_AS(std::ignore = h.on->member(held, 0), core::machine_closed);
  h.on->supersede(held, 0);
}

TEST_CASE(
    "the thread token is empty before the start, live while the thread runs and expired after "
    "close")
{
  hosted h{idle_forever()};
  CHECK(h.on->thread_token().expired());
  h.start();
  auto const token = h.on->thread_token();
  CHECK_FALSE(token.expired());
  h.on->close();
  CHECK(token.expired());
  CHECK(h.on->thread_token().expired());
}

TEST_CASE("a last share dropped where blocking is refused gives the running thread up")
{
  blocking_hook blocking;
  auto          made = alu(0);
  hosted        h;
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&blocking](core::intercept_call const&) {
        blocking.entered.count_down();
        while(not blocking.release.load())
        {
          std::this_thread::sleep_for(1ms);
        }
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(
      std::move(made), {},
      {.thread_stopping = [&blocking] { blocking.stopped = true; },
       .may_block       = [] { return false; }});
  auto const goal = h.run({});
  blocking.entered.wait();
  std::atomic<bool> dropped{false};
  std::jthread      dropper{[&] {
    h.on.reset();
    dropped = true;
  }};
  CHECK(settles([&] { return dropped.load(); }, 2s));
  blocking.release = true;
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  REQUIRE(settles([&] { return blocking.stopped.load(); }));
}

TEST_CASE("close_for gives up on a blocked hook, then closes once it returns")
{
  blocking_hook blocking;
  auto          h    = blocked_host(blocking);
  auto const    goal = h.run({});
  blocking.entered.wait();
  CHECK_FALSE(h.on->close_for(50ms));
  blocking.release = true;
  CHECK(h.on->close_for(5s));
  CHECK(blocking.stopped.load());
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  CHECK_NOTHROW(std::ignore = h.reg("r0"));
}

TEST_CASE("a split halt waits in steps and a halt ticket on a parked member closes at once")
{
  hosted h{idle_forever()};
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const ticket = h.on->request_halt(0);
  CHECK(ticket.finish);
  while(not h.on->wait_settled(0, ticket, 10ms))
  {
  }
  CHECK_FALSE(h.on->finish_halt(0, ticket).has_value());
  CHECK_FALSE(h.on->request_halt(0).finish);
  CHECK_FALSE(h.on->request_cancel(0).has_value());
}

TEST_CASE("interrupts from another thread do not move a requested stop")
{
  auto const schedule = [](popcorn::testing::machine_fixture<stop_at_arch>& f) {
    std::ignore =
        f.module->attached_events().schedule(icount{200'000}, stop_at_arch::stop_event, 0);
  };
  popcorn::testing::machine_fixture<stop_at_arch> reference{m33(), "alu", core::machine_options{}};
  reference.set("r0", 0);
  schedule(reference);
  hosted     quiet{std::move(reference.target)};
  auto const expected = quiet.run({}).get();
  REQUIRE(expected.stopped.reason == stop_reason::user);

  popcorn::testing::machine_fixture<stop_at_arch> stressed{m33(), "alu", core::machine_options{}};
  stressed.set("r0", 0);
  schedule(stressed);
  auto* const target = stressed.target.get();
  hosted      h{
      std::move(stressed.target),
      {.max_instructions = icount{1'000'000'000}, .wall_budget = long_wall}
  };
  auto const goal = h.run({});
  int        sent = 0;
  while(sent < 10'000 and not goal.done())
  {
    target->interrupt();
    ++sent;
    std::this_thread::yield();
  }
  auto const got = goal.get();
  MESSAGE("interrupts sent: " << sent);
  CHECK(got.stopped.reason == stop_reason::user);
  CHECK(got.stopped.instructions == expected.stopped.instructions);
  CHECK(got.stopped.where.pc == expected.stopped.where.pc);
  CHECK(got.executed == expected.executed);
}

TEST_CASE("interrupts from another thread leave a held member's run unchanged")
{
  struct ended
  {
    std::uint64_t              expiries;
    icount                     now;
    std::size_t                pending;
    std::vector<std::uint64_t> registers;
    int                        sent;
  };
  auto const held_run = [](bool stress) {
    popcorn::testing::machine_fixture<> f{m33(), "idle", core::machine_options{}};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    f.set("pc", sym("idle", "idle_entry"));
    REQUIRE(
        f.run_to_stop({.stop_when = [&f] { return f.module->timer_expiries == 1; }}).reason
        == stop_reason::user);
    f.target->hold_core(true);
    auto const* const module = f.module;
    auto* const       target = f.target.get();
    auto const until = vtime{target->virtual_clock().time().ps + 2000 * ps_per_instruction * 1000};
    hosted     h{
        std::move(f.target), {.max_instructions = icount{1'000'000'000}, .wall_budget = long_wall}
    };
    auto const goal = h.run({.until_time = until});
    int        sent = 0;
    while(stress and sent < 10'000 and not goal.done())
    {
      target->interrupt();
      ++sent;
      std::this_thread::yield();
    }
    auto const got = goal.get();
    REQUIRE(got.stopped.reason == stop_reason::time);
    return core::access(*h.on, 0, [&](core::machine& m) {
      std::vector<std::uint64_t> registers;
      for(auto const& reg : m.regs().list())
      {
        registers.push_back(m.regs().read(reg));
      }
      return ended{
          .expiries  = module->timer_expiries,
          .now       = m.virtual_clock().now(),
          .pending   = m.pending_events(),
          .registers = std::move(registers),
          .sent      = sent};
    });
  };
  auto const quiet    = held_run(false);
  auto const stressed = held_run(true);
  MESSAGE("interrupts sent: " << stressed.sent);
  CHECK(quiet.expiries > 1);
  CHECK(stressed.expiries == quiet.expiries);
  CHECK(stressed.now == quiet.now);
  CHECK(stressed.pending == quiet.pending);
  CHECK(stressed.registers == quiet.registers);
}

TEST_CASE("two members on one host each equal the same goal on its own host")
{
  auto const goal = [] { return core::run_goal{.until = sym("alu", "alu_done")}; };
  hosted     first{alu(30'000)};
  hosted     second{alu(70'000)};
  auto const a = first.run(goal()).get();
  auto const b = second.run(goal()).get();

  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(alu(30'000));
  members.push_back(alu(70'000));
  core::host shared{std::move(members)};
  CHECK(shared.members() == 2);
  core::host_future<core::goal_result> fa;
  core::host_future<core::goal_result> fb;
  {
    auto held = shared.lock();
    fa        = shared.run(held, 0, goal());
    fb        = shared.run(held, 1, goal());
  }
  auto const ga = fa.get();
  auto const gb = fb.get();
  CHECK(ga.stopped.instructions == a.stopped.instructions);
  CHECK(ga.executed == a.executed);
  CHECK(gb.stopped.instructions == b.stopped.instructions);
  CHECK(gb.executed == b.executed);
}

TEST_CASE("a turn copies no waiters of a free-running member that does not slice")
{
  std::optional<core::waiter_handle> waiting;
  std::atomic<long>                  most{0};
  auto                               driver = alu(70'000);
  auto const seen = driver->add_intercept(sym("alu", "alu_body"), [&](core::intercept_call const&) {
    most = std::max(most.load(), waiting->holders());
    return core::intercept_result::proceed();
  });
  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(std::move(driver));
  members.push_back(idle_forever());
  core::host shared{std::move(members)};
  {
    auto held = shared.lock();
    shared.start(held, 1);
    waiting = shared.wait(held, 1, {.ready = [] { return false; }});
  }
  REQUIRE(settles([&] { return shared.state(1) == core::host_state::idle_wait; }));
  core::host_future<core::goal_result> goal;
  {
    auto held = shared.lock();
    goal      = shared.run(held, 0, {.until = sym("alu", "alu_done")});
  }
  std::ignore = goal.get();
  CHECK(most.load() == 2);
  waiting.reset();
  std::ignore = shared.halt(1);
}

TEST_CASE("the host thread holds no mutex in hooks and continuations")
{
  auto                         made = alu(1000);
  hosted                       h;
  std::atomic<core::host*>     self{};
  std::atomic<bool>            hook_locked{false};
  std::atomic<bool>            continuation_locked{false};
  std::atomic<std::thread::id> host_thread{};
  std::atomic<std::thread::id> continuation_thread{};
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        hook_locked = self.load()->try_lock().owns_lock();
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(
      std::move(made), {}, {.thread_started = [&] { host_thread = std::this_thread::get_id(); }});
  self = h.on.get();
  core::host_future<core::goal_result> goal;
  {
    auto held = h.on->lock();
    goal      = h.on->run(held, 0, {.until = sym("alu", "alu_done")});
    goal.on_done([&] noexcept {
      continuation_locked = self.load()->try_lock().owns_lock();
      continuation_thread = std::this_thread::get_id();
    });
  }
  std::ignore = goal.get();
  REQUIRE(settles([&] { return continuation_thread.load() != std::thread::id{}; }));
  CHECK(hook_locked);
  CHECK(continuation_locked);
  CHECK(continuation_thread.load() == host_thread.load());
}

TEST_CASE("a hook inside a parked access owns the engine and keeps the mutex")
{
  auto                     made = alu(1000);
  hosted                   h;
  std::atomic<core::host*> self{};
  std::atomic<bool>        owned{false};
  std::atomic<bool>        other_locked{true};
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        owned = self.load()->owns_engine();
        std::thread{[&] { other_locked = self.load()->try_lock().owns_lock(); }}.join();
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(std::move(made));
  self = h.on.get();
  core::access(*h.on, 0, [](core::machine& m) {
    std::ignore = m.run_slice({.wall_budget = long_wall, .budget_left = icount{100}});
  });
  CHECK(owned);
  CHECK_FALSE(other_locked);
  CHECK_FALSE(h.on->owns_engine());
}

TEST_CASE("before_block runs for cancel, halt and close only, on the calling thread")
{
  std::atomic<int>             blocks{0};
  std::atomic<std::thread::id> blocked_on{};
  hosted                       h{alu(0), {}, {.before_block = [&] {
             ++blocks;
             blocked_on = std::this_thread::get_id();
                                 }}};
  auto                         goal = h.run({});
  {
    auto held   = h.on->lock();
    std::ignore = h.on->busy(held, 0);
    std::ignore = h.on->session_open(held, 0);
    std::ignore = h.on->post(held, 0, [](core::machine&) {});
  }
  CHECK(blocks == 0);
  h.on->cancel(0);
  CHECK(blocks == 1);
  h.start();
  std::ignore = h.wait({});
  CHECK(blocks == 1);
  std::ignore = h.on->halt(0);
  CHECK(blocks == 2);
  h.on->close();
  CHECK(blocks == 3);
  CHECK(blocked_on.load() == std::this_thread::get_id());
}

TEST_CASE("access to a second host from a parked section refuses a taken mutex at once")
{
  hosted      a{alu(10)};
  hosted      b{alu(10)};
  std::latch  b_held{1};
  std::latch  done{1};
  std::thread holder{[&] {
    auto held = b.on->lock();
    b_held.count_down();
    done.wait();
  }};
  b_held.wait();
  core::access(*a.on, 0, [&](core::machine&) {
    CHECK_THROWS_AS(
        core::access(*b.on, 0, [](core::machine&) { return 0; }), popcorn::machine_running);
    CHECK_THROWS_AS(b.on->halt(0), popcorn::machine_running);
    CHECK_THROWS_AS(b.on->cancel(0), popcorn::machine_running);
    CHECK_THROWS_AS(b.on->close(), popcorn::machine_running);
  });
  done.count_down();
  holder.join();
}

TEST_CASE("cancel, halt and close on a host thread only request")
{
  auto                     made = alu(0);
  hosted                   h;
  hosted                   other{alu(0)};
  std::atomic<core::host*> self{};
  std::atomic<bool>        returned{false};
  other.start();
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        self.load()->cancel(0);
        std::ignore = other.on->halt(0);
        returned    = true;
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(std::move(made));
  self = h.on.get();
  CHECK_THROWS_AS(h.run({}).get(), core::operation_cancelled);
  CHECK(returned);
  REQUIRE(other.on->wait_settled(0, {.finish = true, .with_host = true, .parks = 0}, 60s));
  CHECK(other.on->state(0) == core::host_state::parked);
  auto held = other.on->lock();
  CHECK_FALSE(other.on->session_open(held, 0));
}

TEST_CASE("a host destroyed on another host's thread takes the orphan path")
{
  std::atomic<std::thread::id> started_destroyed{};
  std::atomic<std::thread::id> fresh_destroyed{};
  std::atomic<std::thread::id> victim_thread{};
  std::atomic<std::thread::id> killer_thread{};

  popcorn::testing::machine_fixture<recording_arch> started{
      m33(), "alu", core::machine_options{}, &started_destroyed};
  started.set("r0", 0);
  auto victim = std::make_shared<hosted>(
      std::move(started.target), core::slice_bounds{},
      core::host_hooks{.thread_started = [&] { victim_thread = std::this_thread::get_id(); }});
  victim->start();
  REQUIRE(settles([&] { return victim->on->state(0) == core::host_state::running; }));

  popcorn::testing::machine_fixture<recording_arch> fresh_fixture{
      m33(), "alu", core::machine_options{}, &fresh_destroyed};
  auto fresh = std::make_shared<hosted>(std::move(fresh_fixture.target));

  auto   made = alu(1000);
  hosted killer;
  killer.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        killer_thread = std::this_thread::get_id();
        victim.reset();
        fresh.reset();
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  killer.adopt(std::move(made));
  CHECK(killer.run({.until = sym("alu", "alu_done")}).get().stopped.reason == stop_reason::address);
  CHECK(fresh_destroyed.load() == killer_thread.load());
  REQUIRE(settles([&] { return started_destroyed.load() != std::thread::id{}; }));
  CHECK(started_destroyed.load() == victim_thread.load());
}

TEST_CASE("a host destroyed while its dropper holds another host's mutex takes the orphan path")
{
  blocking_hook blocking;
  auto          victim = blocked_host(blocking);
  auto const    goal   = victim.run({});
  blocking.entered.wait();
  hosted            holder{alu(0)};
  std::atomic<int>  locks{-1};
  std::atomic<bool> dropped{false};
  {
    std::jthread dropper{[&] {
      auto held = holder.on->lock();
      locks     = core::detail::host_locks_held;
      victim.on.reset();
      dropped = true;
    }};
    CHECK(settles([&] { return dropped.load(); }, 2s));
    blocking.release = true;
  }
  CHECK(locks.load() == 1);
  CHECK_THROWS_AS(goal.get(), core::machine_closed);
  REQUIRE(settles([&] { return blocking.stopped.load(); }));
}

struct victim_hook
{
  std::shared_ptr<hosted> killer;
  std::shared_ptr<void>   gate;

  void operator()(core::member_id) const
  {}
};

TEST_CASE(
    "a running host's hook drops a host that holds it and the running host dies on its own thread")
{
  std::atomic<std::thread::id> killer_destroyed{};
  std::atomic<std::thread::id> killer_thread{};
  std::latch                   release{1};
  auto const                   unblock = [&] {
    if(not release.try_wait())
    {
      release.count_down();
    }
  };
  auto const guard = std::shared_ptr<void>(nullptr, [&](void*) { unblock(); });

  popcorn::testing::machine_fixture<recording_arch> killer_fixture{
      m33(), "alu", core::machine_options{}, &killer_destroyed};
  killer_fixture.set("r0", 1000);
  auto made   = std::move(killer_fixture.target);
  auto killer = std::make_shared<hosted>();

  auto             gate = std::shared_ptr<void>(nullptr, [&](void*) { release.wait(); });
  core::host_hooks hooks;
  hooks.boundary = victim_hook{killer, gate};
  auto victim    = std::make_shared<hosted>(idle_forever(), core::slice_bounds{}, std::move(hooks));
  gate.reset();
  victim->start();
  REQUIRE(settles([&] { return victim->on->state(0) == core::host_state::idle_wait; }));

  killer->hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        victim.reset();
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  killer->adopt(std::move(made), core::slice_bounds{}, core::host_hooks{.thread_started = [&] {
                  killer_thread = std::this_thread::get_id();
                }});

  auto const goal = killer->run({.until = sym("alu", "alu_done")});
  REQUIRE(goal.wait_for(5s));
  CHECK(goal.get().stopped.reason == stop_reason::address);
  CHECK(killer->on->state(0) == core::host_state::parked);
  killer->hooks.clear();
  killer.reset();
  unblock();
  REQUIRE(settles([&] { return killer_destroyed.load() != std::thread::id{}; }));
  CHECK(killer_destroyed.load() == killer_thread.load());
}

TEST_CASE("an orphaned host thread drops its hooks before thread_stopping")
{
  std::atomic<int> order{0};
  std::atomic<int> dropped_at{0};
  std::atomic<int> stopping_at{0};
  auto             dropped = std::shared_ptr<void>(nullptr, [&](void*) { dropped_at = ++order; });
  auto             victim  = std::make_shared<hosted>(
      alu(0), core::slice_bounds{},
      core::host_hooks{
          .thread_stopping = [&] { stopping_at = ++order; },
          .boundary        = [dropped](core::member_id) {}});
  dropped.reset();
  victim->start();
  REQUIRE(settles([&] { return victim->on->state(0) == core::host_state::running; }));
  auto   made = alu(1000);
  hosted killer;
  killer.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        victim.reset();
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  killer.adopt(std::move(made));
  CHECK(killer.run({.until = sym("alu", "alu_done")}).get().stopped.reason == stop_reason::address);
  REQUIRE(settles([&] { return stopping_at.load() != 0; }));
  CHECK(dropped_at.load() != 0);
  CHECK(dropped_at.load() < stopping_at.load());
}

TEST_CASE("close from two threads at once joins once")
{
  for(int round = 0; round < 50; ++round)
  {
    hosted h{alu(0)};
    h.start();
    std::latch  go{2};
    std::thread first{[&] {
      go.arrive_and_wait();
      h.on->close();
    }};
    std::thread second{[&] {
      go.arrive_and_wait();
      h.on->close();
    }};
    first.join();
    second.join();
    CHECK(h.on->state(0) == core::host_state::stopping);
  }
}

TEST_CASE("waiters resolve on readiness and on deadlines, a throwing predicate fails alone")
{
  hosted h{idle_forever()};
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const now      = h.wait({.deadline = vtime{0}}).future();
  auto const later_ps = vtime{5'000'000'000};
  auto       deadline = h.wait({.deadline = later_ps}).future();
  auto throwing = h.wait({.ready = []() -> bool { throw test_failure{"predicate"}; }}).future();
  auto never    = h.wait({.ready = [] { return false; }});
  auto ready    = h.wait({.ready = [] { return true; }}).future();
  CHECK(now.get().reason == stop_reason::time);
  CHECK(deadline.get().reason == stop_reason::time);
  CHECK(deadline.get().time == later_ps);
  CHECK_THROWS_AS(throwing.get(), test_failure);
  CHECK(ready.get().reason == stop_reason::user);
  CHECK_FALSE(never.future().done());
  never.drop();
  CHECK_THROWS_AS(never.future().get(), core::operation_cancelled);
  CHECK(h.on->state(0) != core::host_state::parked);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a free run calls a waiter's predicate once per slice, not per event")
{
  popcorn::testing::machine_fixture<ticking_arch> f{m33(), "alu", core::machine_options{}};
  f.set("r0", 0);
  f.module->arm();
  auto* const arch = f.module;
  hosted      h{
      std::move(f.target), {.max_instructions = icount{100'000}, .wall_budget = long_wall}
  };
  int calls = 0;
  h.start();
  auto const waiting = h.wait({
      .ready =
          [&calls] {
            ++calls;
            return false;
          },
      .deadline = at_instruction(1'000'000),
  });
  CHECK(waiting.future().get().reason == stop_reason::time);
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK(arch->ticks >= 900);
  CHECK(calls <= 12);
}

auto ticking() -> std::pair<std::unique_ptr<core::machine>, ticking_arch*>
{
  popcorn::testing::machine_fixture<ticking_arch> f{m33(), "alu", core::machine_options{}};
  f.set("r0", 0);
  f.module->arm();
  auto* const arch = f.module;
  return {std::move(f.target), arch};
}

auto counter_at_least(std::uint32_t count) -> core::condition
{
  return {
      .where    = ticking_arch::counter_at,
      .size     = 4,
      .bits     = 32,
      .encoding = core::condition::kind::unsigned_int,
      .compare  = core::condition::op::ge,
      .value    = count,
  };
}

constexpr core::slice_bounds huge_slices{
    .max_instructions = icount{1'000'000'000},
    .wall_budget      = long_wall,
};

template <std::size_t N>
auto start_waiting(hosted const& h, core::waiter_spec (&&specs)[N])
    -> std::vector<core::waiter_handle>
{
  auto held = h.on->lock();
  h.on->start(held, 0);
  std::vector<core::waiter_handle> handles;
  for(auto& spec : specs)
  {
    handles.push_back(h.on->wait(held, 0, std::move(spec)));
  }
  return handles;
}

TEST_CASE("a condition waiter fires at the event a parked goal stops at, with mask bit 0")
{
  auto [reference, unused] = ticking();
  auto* const parked       = reference.get();
  hosted      quiet{std::move(reference), huge_slices};
  auto const  expected =
      quiet
          .run(
              {.stop_when =
                   [parked] { return core::condition_holds(counter_at_least(50), *parked); }})
          .get();
  REQUIRE(expected.stopped.reason == stop_reason::user);

  auto [member, arch] = ticking();
  hosted     h{std::move(member), huge_slices};
  auto const handles = start_waiting(
      h,
      {
          {
           .deadline = at_instruction(10'000'000),
           .when = core::condition_set{.members = {counter_at_least(50), counter_at_least(60)}},
           }
  });
  auto const& waiting = handles.front();
  auto const  got     = waiting.future().get();
  CHECK(got.reason == stop_reason::user);
  CHECK(got.instructions == expected.stopped.instructions);
  CHECK(got.where.pc == expected.stopped.where.pc);
  CHECK(waiting.fired() == 1);
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK(arch->ticks >= 50);
}

auto counter_compared(core::condition::op compare, std::uint32_t count) -> core::condition
{
  auto made    = counter_at_least(count);
  made.compare = compare;
  return made;
}

TEST_CASE("a stop requested by the event a condition fires on ends the free run with it")
{
  auto [member, arch] = ticking();
  arch->request_at    = 50;
  hosted     h{std::move(member), huge_slices};
  auto const handles = start_waiting(
      h, {
             {.deadline = at_instruction(10'000'000),
              .when     = core::condition_set{.members = {counter_at_least(50)}}},
  });
  auto const got = handles.front().future().get();
  CHECK(got.reason == stop_reason::user);
  CHECK(got.detail == "requested");
  auto const end = h.on->halt(0);
  REQUIRE(end.has_value());
  auto const* const stopped = std::get_if<popcorn::stop>(&*end);
  REQUIRE(stopped != nullptr);
  CHECK(stopped->detail == "requested");
  CHECK(stopped->instructions == got.instructions);
  CHECK(arch->ticks == 50);
}

class burst_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  static constexpr std::uint32_t burst_event = 11;

  std::uint64_t burst = 256;

  void arm()
  {
    for(std::uint64_t index = 0; index < burst; ++index)
    {
      std::ignore = attached_events().schedule(icount{0}, burst_event, index);
    }
  }

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    if(kind == burst_event)
    {
      if(payload == burst - 1)
      {
        attached_services().request_stop(stop_reason::user, "last of the burst");
      }
      return;
    }
    test_arch::on_event(kind, payload);
  }
};

TEST_CASE("a stop an event requests at a wall expiry ends that slice")
{
  popcorn::testing::machine_fixture<burst_arch> f{m33(), "alu", core::machine_options{}};
  f.set("r0", 0);
  f.module->arm();
  auto const ended =
      f.target->run_slice({.max_instructions = icount{1'000'000}, .wall_budget = 1ns});
  REQUIRE(ended.stopped.has_value());
  CHECK(ended.stopped->reason == stop_reason::user);
  CHECK(ended.stopped->detail == "last of the burst");
  CHECK_FALSE(ended.asked);
}

TEST_CASE("a stop an event requests as it trips the per-instant event limit ends that slice")
{
  popcorn::testing::machine_fixture<burst_arch> f{m33(), "alu", core::machine_options{}};
  f.set("r0", 0);
  f.module->burst = 65'536;
  f.module->arm();
  core::slice_result ended;
  for(std::uint64_t slices = 0; not ended.stopped; ++slices)
  {
    REQUIRE(slices <= f.module->burst);
    ended = f.target->run_slice({.max_instructions = icount{1'000'000}, .wall_budget = long_wall});
    REQUIRE(ended.executed == icount{0});
  }
  CHECK(ended.stopped->reason == stop_reason::user);
  CHECK(ended.stopped->detail == "last of the burst");
  auto const next =
      f.target->run_slice({.max_instructions = icount{100}, .wall_budget = long_wall});
  CHECK_FALSE(next.stopped.has_value());
}

TEST_CASE("an any-set reports every member true at the event, an all-set fires when all hold")
{
  using enum core::condition::op;
  auto [member, arch] = ticking();
  hosted     h{std::move(member), huge_slices};
  auto const handles = start_waiting(
      h, {
             {
              .deadline = at_instruction(10'000'000),
              .when =
                     core::condition_set{
                         .combine = core::condition_set::mode::any,
                         .members =
                             {counter_compared(eq, 1'000), counter_compared(ge, 30),
                              counter_compared(gt, 29)},
                     }, },
             {
              .deadline = at_instruction(10'000'000),
              .when =
                     core::condition_set{
                         .combine = core::condition_set::mode::all,
                         .members =
                             {counter_compared(ge, 20), counter_compared(ge, 40),
                              counter_compared(lt, 1'000)},
                     }, },
  });
  auto const& any    = handles[0];
  auto const& all    = handles[1];
  auto const  first  = any.future().get();
  auto const  second = all.future().get();
  CHECK(first.reason == stop_reason::user);
  CHECK(any.fired() == 0b110);
  CHECK(second.reason == stop_reason::user);
  CHECK(all.fired() == 0b111);
  CHECK(second.instructions.value > first.instructions.value);
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK(arch->ticks >= 40);
}

TEST_CASE("a condition already true fires at the boundary its posting ends the slice at")
{
  auto [member, arch] = ticking();
  hosted h{std::move(member), huge_slices};
  h.start();
  auto const waiting = h.wait({
      .deadline = at_instruction(500'000'000),
      .when     = core::condition_set{.members = {counter_at_least(0)}},
  });
  auto const got     = waiting.future().get();
  CHECK(got.reason == stop_reason::user);
  CHECK(got.instructions.value < 100'000'000);
  CHECK(waiting.fired() == 1);
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK(arch->ticks < 100'000);
}

auto flag_from(core::machine* target, vtime from) -> core::host_hooks
{
  return {.boundary = [target, from](core::member_id) {
    if(target->virtual_clock().time() >= from)
    {
      std::ignore = target->mem().write(ticking_arch::counter_at, 4, 1);
    }
  }};
}

TEST_CASE("a condition made true at its deadline's boundary ends with time, as a parked goal")
{
  auto const deadline  = at_instruction(200'000);
  auto       reference = alu(1'000'000);
  auto*      parked    = reference.get();
  hosted     quiet{std::move(reference), huge_slices, flag_from(parked, deadline)};
  auto const expected =
      quiet
          .run({
              .until_time = deadline,
              .stop_when = [parked] { return core::condition_holds(counter_at_least(1), *parked); },
          })
          .get();
  REQUIRE(expected.stopped.reason == stop_reason::time);

  auto       member  = alu(1'000'000);
  auto*      running = member.get();
  hosted     h{std::move(member), huge_slices, flag_from(running, deadline)};
  auto const handles = start_waiting(
      h,
      {
          {.deadline = deadline, .when = core::condition_set{.members = {counter_at_least(1)}}}
  });
  auto const& waiting = handles.front();
  auto const  got     = waiting.future().get();
  CHECK(got.reason == stop_reason::time);
  CHECK(got.time == expected.stopped.time);
  CHECK(waiting.fired() == 0);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a free run ended after the boundary where a condition held reports no member fired")
{
  auto [member, arch] = ticking();
  auto* const target  = member.get();
  hosted      h{std::move(member), huge_slices, {.boundary = [target](core::member_id) {
             if(core::condition_holds(counter_at_least(5), *target))
             {
               throw test_failure{"after the slice"};
             }
                }}};
  auto const  handles = start_waiting(
      h, {
             {
              .deadline = at_instruction(10'000'000),
              .when     = core::condition_set{.members = {counter_at_least(5)}},
              }
  });
  auto const& waiting = handles.front();
  CHECK_THROWS_AS(waiting.future().get(), test_failure);
  CHECK(waiting.fired() == 0);
  auto const end = h.on->halt(0);
  REQUIRE(end.has_value());
  require_error(std::get<std::exception_ptr>(*end), [] { CHECK_THROWS_AS(throw, test_failure); });
}

struct storing
{
  std::unique_ptr<core::machine> target;
  core::watch_handle             watch;
};

auto storing_until_mail(std::uint32_t mail_at) -> storing
{
  popcorn::testing::machine_fixture<> f{m33(), "alu", core::machine_options{}};
  f.set("pc", sym("alu", "store_entry"));
  f.set("r0", 1'000'000);
  f.set("r2", ticking_arch::counter_at);
  auto* const target = f.target.get();
  auto        watch  = target->add_watch(
      ticking_arch::counter_at, 4, core::watch_kind::write,
      [target, mail_at](core::watch_hit const& hit) {
        if(hit.value == mail_at)
        {
          target->interrupt();
        }
        return core::watch_action::resume;
      });
  return {std::move(f.target), std::move(watch)};
}

TEST_CASE("mail landing in a slice's last block before its deadline ends it with time")
{
  constexpr std::uint32_t mailed    = 1'000;
  auto const              deadline  = at_instruction(2 + 5 * mailed);
  auto                    parked    = storing_until_mail(mailed);
  auto* const             reference = parked.target.get();
  hosted                  quiet{std::move(parked.target), huge_slices};
  auto const              expected =
      quiet
          .run({
              .until_time = deadline,
              .stop_when =
                  [reference] {
                    return core::condition_holds(counter_at_least(mailed), *reference);
                  },
          })
          .get();
  CHECK(expected.stopped.reason == stop_reason::time);

  auto       running = storing_until_mail(mailed);
  hosted     h{std::move(running.target), huge_slices};
  auto const handles = start_waiting(
      h, {
             {.deadline = deadline,
              .when     = core::condition_set{.members = {counter_at_least(mailed)}}}
  });
  auto const& waiting = handles.front();
  auto const  got     = waiting.future().get();
  CHECK(got.reason == stop_reason::time);
  CHECK(got.time == expected.stopped.time);
  CHECK(waiting.fired() == 0);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("plain memory is one mapped region, a condition elsewhere never holds")
{
  popcorn::testing::machine_fixture<> f{m33(), "alu", core::machine_options{}};
  auto                                tested = counter_at_least(0);
  tested.where                               = 0x6000'0000;
  CHECK_FALSE(core::condition_holds(tested, *f.target));
  CHECK_FALSE(f.target->mem().is_plain_memory(0x6000'0000, 4));
  CHECK_FALSE(f.target->mem().is_plain_memory(0x4001'0000, 4));
  CHECK(f.target->mem().is_plain_memory(0x2000'0000, 8));
  CHECK_FALSE(f.target->mem().is_plain_memory(0x200b'fffc, 8));
}

TEST_CASE("a goal's stop_when is asked at the same instruction count at any wall budget")
{
  auto const stopped_at = [](std::chrono::nanoseconds wall) {
    hosted h{
        alu(1'000'000), {.max_instructions = icount{10'000}, .wall_budget = wall}
    };
    std::uint64_t asks = 0;
    auto const    got  = h.run({.budget = icount{200'000},
                                .stop_when =
                                    [&asks] {
                                  ++asks;
                                  return true;
                                    }})
                             .get();
    CHECK(asks == 1);
    REQUIRE(got.stopped.reason == stop_reason::user);
    return got.stopped.instructions.value;
  };
  auto const exact = stopped_at(std::chrono::seconds{60});
  CHECK(exact >= 10'000);
  CHECK(exact < 10'016);
  CHECK(stopped_at(std::chrono::nanoseconds{1}) == exact);
}

TEST_CASE("a goal's stop_when is asked at the same instants at any wall budget across idle jumps")
{
  auto const asked_at = [](std::chrono::nanoseconds wall) {
    popcorn::testing::machine_fixture<> f{m33(), "idle", core::machine_options{}};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    f.set("pc", sym("idle", "idle_budget"));
    auto const  clock = &f.target->virtual_clock();
    auto const  end   = vtime{clock->time().ps + 500 * popcorn::ps_per_second / 1000};
    auto const* mach  = f.target.get();
    hosted      h{
        std::move(f.target), {.max_instructions = icount{1'000'000}, .wall_budget = wall}
    };
    std::vector<std::uint64_t> instants;
    auto const                 got = h.run({.until_time = end,
                                            .stop_when =
                                                [&instants, mach] {
                                  instants.push_back(mach->virtual_clock().now().value);
                                  return false;
                                                }})
                                         .get();
    CHECK(got.stopped.reason == stop_reason::time);
    return instants;
  };
  auto const exact = asked_at(std::chrono::seconds{60});
  CHECK(exact.size() > 10);
  CHECK(asked_at(std::chrono::nanoseconds{1}) == exact);
}

TEST_CASE("halt on a parked member returns at once and fails pending waiters")
{
  hosted h{alu(10)};
  CHECK_FALSE(h.on->halt(0).has_value());
  h.start();
  auto const pending = h.wait({.ready = [] { return false; }}).future();
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK_THROWS_AS(pending.get(), core::operation_cancelled);
}

TEST_CASE("an interrupt landing with a trap keeps the trap's stop")
{
  popcorn::testing::machine_fixture<poking_arch> f{m33(), "idle", core::machine_options{}};
  f.module->poke  = f.target.get();
  auto const stop = f.run_to_stop();
  CHECK(stop.reason == stop_reason::user);
  CHECK(f.module->poke == nullptr);
  auto const after = f.run({.max_instructions = icount{10}, .wall_budget = long_wall});
  CHECK(after.executed == icount{0});
}

TEST_CASE("halt from a host thread on a held end closes the session in place")
{
  auto                         made       = alu(1000);
  auto                         throw_once = std::make_shared<std::atomic<bool>>(true);
  std::atomic<int>             blocks{0};
  std::atomic<std::thread::id> blocked_on{};
  hosted                       victim;
  victim.hooks.push_back(
      made->add_intercept(sym("alu", "alu_done"), [throw_once](core::intercept_call const&) {
        if(throw_once->exchange(false))
        {
          throw test_failure{"held"};
        }
        return core::intercept_result::proceed();
      }));
  victim.adopt(std::move(made), {}, {.before_block = [&] {
                 ++blocks;
                 blocked_on = std::this_thread::get_id();
               }});
  victim.start();
  REQUIRE(settles([&] { return victim.on->state(0) == core::host_state::parked; }));

  auto                          driver = alu(1000);
  hosted                        killer;
  std::optional<core::held_end> end;
  std::atomic<std::thread::id>  killer_thread{};
  killer.hooks.push_back(driver->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        killer_thread = std::this_thread::get_id();
        end           = victim.on->halt(0);
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  killer.adopt(std::move(driver));
  std::ignore = killer.run({.until = sym("alu", "alu_done")}).get();
  REQUIRE(end.has_value());
  require_error(std::get<std::exception_ptr>(*end), [] { CHECK_THROWS_AS(throw, test_failure); });
  CHECK(blocks == 1);
  CHECK(blocked_on.load() == killer_thread.load());
  {
    auto held = victim.on->lock();
    CHECK_FALSE(victim.on->session_open(held, 0));
  }

  victim.start();
  auto const pending = victim.wait({.ready = [] { return false; }}).future();
  REQUIRE(settles([&] { return victim.on->state(0) == core::host_state::running; }));
  std::this_thread::sleep_for(20ms);
  CHECK_FALSE(pending.done());
  CHECK(victim.on->state(0) == core::host_state::running);
  CHECK_FALSE(victim.on->halt(0).has_value());
  CHECK_THROWS_AS(pending.get(), core::operation_cancelled);
}

TEST_CASE("an idle host destroyed on another host's thread destroys its machine on its own thread")
{
  for(int round = 0; round < 20; ++round)
  {
    std::atomic<std::thread::id>                      destroyed{};
    std::atomic<std::thread::id>                      victim_thread{};
    popcorn::testing::machine_fixture<recording_arch> f{
        m33(), "idle", core::machine_options{}, &destroyed};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    f.set("pc", sym("idle", "idle_forever"));
    auto victim = std::make_shared<hosted>(
        std::move(f.target), core::slice_bounds{},
        core::host_hooks{.thread_started = [&] { victim_thread = std::this_thread::get_id(); }});
    victim->start();
    REQUIRE(settles([&] { return victim->on->state(0) == core::host_state::idle_wait; }));

    auto   made = alu(1000);
    hosted killer;
    killer.hooks.push_back(made->add_intercept(
        sym("alu", "alu_body"),
        [&](core::intercept_call const&) {
          victim.reset();
          return core::intercept_result::proceed();
        },
        core::intercept_mode::once));
    killer.adopt(std::move(made));
    std::ignore = killer.run({.until = sym("alu", "alu_done")}).get();
    REQUIRE(settles([&] { return destroyed.load() != std::thread::id{}; }));
    CHECK(destroyed.load() == victim_thread.load());
  }
}

TEST_CASE("no-op stamps leave a goal's results unchanged")
{
  auto const goal    = [] { return core::run_goal{.budget = icount{2'000'000}}; };
  auto const observe = [](hosted const& h) {
    return core::access(*h.on, 0, [](core::machine& m) {
      return std::tuple{alu_regs(m), sram(m), m.trace().records()};
    });
  };
  hosted     plain{alu(0)};
  auto const expected       = plain.run(goal()).get();
  auto const expected_state = observe(plain);

  hosted                                h{alu(0)};
  std::vector<core::host_future<vtime>> stamps;
  for(std::uint64_t k = 1; k <= 10; ++k)
  {
    stamps.push_back(h.post([](core::machine&) {}, at_instruction(150'000 * k + 7)));
    CHECK_FALSE(stamps.back().done());
  }
  auto const got = h.run(goal()).get();
  CHECK(got.stopped.reason == expected.stopped.reason);
  CHECK(got.stopped.instructions == expected.stopped.instructions);
  CHECK(got.stopped.time == expected.stopped.time);
  CHECK(got.stopped.where.pc == expected.stopped.where.pc);
  CHECK(got.executed == expected.executed);
  auto const state = observe(h);
  CHECK(std::get<0>(state) == std::get<0>(expected_state));
  CHECK(std::get<1>(state) == std::get<1>(expected_state));
  CHECK(std::get<2>(state) == std::get<2>(expected_state));
  for(std::uint64_t k = 1; k <= 10; ++k)
  {
    auto const t = at_instruction(150'000 * k + 7);
    REQUIRE(stamps[k - 1].wait_for(5s));
    auto const at = stamps[k - 1].get();
    CHECK(at >= t);
    CHECK(at.ps < t.ps + 512 * ps_per_instruction);
  }
}

TEST_CASE("a stamp on an idle core applies exactly at its time")
{
  hosted     h{idle_forever()};
  auto const start = h.now();
  auto const t     = vtime{start.ps + 1'000'000'000};
  auto       seen  = std::make_shared<vtime>();
  auto const stamp = h.post([seen](core::machine& m) { *seen = m.virtual_clock().time(); }, t);
  CHECK_FALSE(stamp.done());
  auto const got = h.run({.until_time = vtime{start.ps + 2'000'000'000}}).get();
  CHECK(got.stopped.reason == stop_reason::time);
  CHECK(stamp.get() == t);
  CHECK(*seen == t);
}

TEST_CASE("a stamp posted to an idle free run applies exactly at its time")
{
  hosted     h{idle_forever()};
  auto const start = h.now();
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const t     = vtime{start.ps + 1'000'000'000};
  auto const stamp = h.post([](core::machine&) {}, t);
  CHECK(stamp.get() == t);
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK(h.now() == t);
}

TEST_CASE("a throwing stamp fails its own future and the next stamp at its time applies")
{
  hosted     h{idle_forever()};
  auto const start  = h.now();
  auto const t      = vtime{start.ps + 1'000'000'000};
  auto const thrown = h.post([](core::machine&) { throw test_failure{"stamp"}; }, t);
  auto const next   = h.post([](core::machine&) {}, t);
  auto const got    = h.run({.until_time = vtime{start.ps + 2'000'000'000}}).get();
  CHECK(got.stopped.reason == stop_reason::time);
  CHECK_THROWS_AS(std::ignore = thrown.get(), test_failure);
  CHECK(next.get() == t);
}

TEST_CASE("a throwing command mailed to a free run fails its own future and the next one runs")
{
  hosted     h{idle_forever()};
  auto const start = h.now();
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const [thrown, next] = [&h] {
    auto held = h.on->lock();
    return std::pair{
        h.on->post(held, 0, [](core::machine&) { throw test_failure{"mail"}; }),
        h.on->post(held, 0, [](core::machine&) {})};
  }();
  CHECK_THROWS_AS(std::ignore = thrown.get(), test_failure);
  CHECK(next.get() >= start);
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a stamp owns the engine, so access inside it runs inline")
{
  hosted     h{idle_forever()};
  auto const start = h.now();
  auto const t     = vtime{start.ps + 1'000'000'000};
  auto       seen  = std::make_shared<std::optional<vtime>>();
  auto const stamp = h.post([&h, seen](core::machine&) { *seen = h.now(); }, t);
  std::ignore      = h.run({.until_time = vtime{start.ps + 2'000'000'000}}).get();
  CHECK(stamp.get() == t);
  CHECK(*seen == t);
}

TEST_CASE("a command mailed to a free run owns the engine, so access inside it runs inline")
{
  hosted h{idle_forever()};
  auto   seen = std::make_shared<std::optional<vtime>>();
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const mailed = h.post([&h, seen](core::machine&) { *seen = h.now(); });
  auto const at     = mailed.get();
  CHECK(*seen == at);
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a stamp on a running core lands within one block of its time")
{
  hosted     h{alu(0)};
  auto const t     = at_instruction(1'000'003);
  auto       seen  = std::make_shared<vtime>();
  auto const stamp = h.post([seen](core::machine& m) { *seen = m.virtual_clock().time(); }, t);
  auto const goal  = h.run({.budget = icount{20'000'000}});
  auto       best  = std::make_shared<std::atomic<std::uint64_t>>(0);
  auto const quick = h.post([best](core::machine& m) { *best = m.virtual_clock().time().ps; });
  std::ignore      = goal.get();
  CHECK(stamp.get() == *seen);
  CHECK(*seen >= t);
  CHECK(seen->ps < t.ps + 512 * ps_per_instruction);
  CHECK(quick.get().ps == best->load());
}

TEST_CASE("a stamped stimulus posted at a random wall time gives the same final state")
{
  auto const once = [](std::chrono::microseconds delay) {
    hosted                   h{alu(0)};
    auto const               goal = h.run({.budget = icount{40'000'000}});
    core::host_future<vtime> stamp;
    std::thread              poster{[&] {
      std::this_thread::sleep_for(delay);
      stamp = h.post(
          [](core::machine& m) { m.regs().write(*m.regs().find("r1"), 7); },
          at_instruction(30'000'001));
    }};
    poster.join();
    auto const got = goal.get();
    auto const at  = stamp.get();
    return std::tuple{got.stopped.instructions, at, core::access(*h.on, 0, [](core::machine& m) {
                        return alu_regs(m);
                      })};
  };
  std::random_device                          seed;
  std::uniform_int_distribution<std::int64_t> jitter{0, 999};
  auto const                                  first = once(std::chrono::microseconds{jitter(seed)});
  for(std::int64_t spread = 1; spread < 5; ++spread)
  {
    auto const delay = std::chrono::microseconds{spread * 1000 + jitter(seed)};
    CHECK(once(delay) == first);
  }
}

TEST_CASE("a past stamp throws parked and fails running, an equal stamp applies at once")
{
  hosted h{alu(0)};
  std::ignore = h.run({.budget = icount{1000}}).get();
  CHECK_THROWS_AS(std::ignore = h.post([](core::machine&) {}, vtime{0}), std::invalid_argument);
  try
  {
    std::ignore = h.post([](core::machine&) {}, vtime{0});
  }
  catch(std::invalid_argument const& error)
  {
    MESSAGE(error.what());
    CHECK(std::string_view{error.what()}.starts_with("stamp 0.000000 ms is before machine time"));
  }
  auto const now   = h.now();
  auto const equal = h.post([](core::machine&) {}, now);
  CHECK(equal.done());
  CHECK(equal.get() == now);

  auto const goal = h.run({});
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::running; }));
  auto const late = h.post([](core::machine&) {}, vtime{0});
  CHECK_THROWS_AS(late.get(), std::invalid_argument);
  h.on->cancel(0);
  CHECK_THROWS_AS(goal.get(), core::operation_cancelled);
}

TEST_CASE("stamps apply in time order, equal stamps in posting order")
{
  hosted                                h{alu(0)};
  auto                                  order = std::make_shared<std::vector<int>>();
  std::vector<core::host_future<vtime>> stamps;
  auto const                            log = [order](int id) {
    return [order, id](core::machine&) { order->push_back(id); };
  };
  stamps.push_back(h.post(log(2), at_instruction(20'000)));
  stamps.push_back(h.post(log(1), at_instruction(10'000)));
  stamps.push_back(h.post(log(3), at_instruction(30'000)));
  stamps.push_back(h.post(log(4), at_instruction(30'000)));
  for(int k = 0; k < 100; ++k)
  {
    stamps.push_back(h.post(log(10 + k), at_instruction(40'000)));
  }
  std::ignore = h.run({.budget = icount{100'000}}).get();
  for(auto const& stamp : stamps)
  {
    CHECK(stamp.done());
  }
  std::vector<int> expected{1, 2, 3, 4};
  for(int k = 0; k < 100; ++k)
  {
    expected.push_back(10 + k);
  }
  CHECK(*order == expected);
}

TEST_CASE("a reset or a restore fails pending stamps")
{
  SUBCASE("parked reset")
  {
    hosted h{alu(0)};
    std::ignore      = h.run({.budget = icount{1000}}).get();
    auto const stamp = h.post([](core::machine&) {}, at_instruction(5000));
    core::access(*h.on, 0, [](core::machine& m) { m.reset(); });
    std::ignore = h.run({.budget = icount{10'000}}).get();
    CHECK_THROWS_AS(stamp.get(), core::operation_cancelled);
  }
  SUBCASE("parked restore")
  {
    hosted     h{alu(0)};
    auto const saved = core::access(*h.on, 0, [](core::machine& m) { return m.snapshot(); });
    auto const stamp = h.post([](core::machine&) {}, at_instruction(5000));
    core::access(*h.on, 0, [&saved](core::machine& m) { m.restore(saved); });
    auto const after = h.post([](core::machine&) {}, at_instruction(6000));
    CHECK_THROWS_AS(stamp.get(), core::operation_cancelled);
    std::ignore = h.run({.budget = icount{10'000}}).get();
    CHECK(after.done());
  }
  SUBCASE("parked reset of a held member")
  {
    hosted h{alu(0)};
    std::ignore = h.run({.budget = icount{1000}}).get();
    core::access(*h.on, 0, [](core::machine& m) { m.hold_core(true); });
    auto const stamp = h.post([](core::machine&) {}, at_instruction(5000));
    core::access(*h.on, 0, [](core::machine& m) { m.reset(); });
    std::ignore = h.run({.until_time = at_instruction(10'000)}).get();
    CHECK_THROWS_AS(stamp.get(), core::operation_cancelled);
    CHECK(core::access(*h.on, 0, [](core::machine& m) { return m.core_held(); }));
  }
  SUBCASE("model-requested reset during a run")
  {
    popcorn::testing::machine_fixture<resetting_arch> f{
        m33(), "alu",
        core::machine_options{.on_reset_request = core::reset_request_policy::reset_and_continue}};
    f.set("r0", 0);
    std::ignore =
        f.module->attached_events().schedule(icount{200'000}, resetting_arch::reset_event, 0);
    hosted     h{std::move(f.target)};
    auto const stamp = h.post([](core::machine&) {}, at_instruction(600'000));
    std::ignore      = h.run({.budget = icount{1'000'000}}).get();
    CHECK_THROWS_AS(stamp.get(), core::operation_cancelled);
  }
}

TEST_CASE("a parked reset fails no stamp posted after it once a run or a free run began")
{
  SUBCASE("goal")
  {
    hosted h{alu(0)};
    core::access(*h.on, 0, [](core::machine& m) { m.reset(); });
    auto const [goal, stamp] = [&h] {
      auto held  = h.on->lock();
      auto ran   = h.on->run(held, 0, {.budget = icount{10'000}});
      auto taken = h.on->post(held, 0, [](core::machine&) {}, at_instruction(5000));
      return std::pair{std::move(ran), std::move(taken)};
    }();
    std::ignore = goal.get();
    CHECK(stamp.get() >= at_instruction(5000));
  }
  SUBCASE("free run")
  {
    hosted h{alu(0)};
    core::access(*h.on, 0, [](core::machine& m) { m.reset(); });
    auto const stamp = [&h] {
      auto held = h.on->lock();
      h.on->start(held, 0);
      return h.on->post(held, 0, [](core::machine&) {}, at_instruction(5000));
    }();
    CHECK(stamp.get() >= at_instruction(5000));
    std::ignore = h.on->halt(0);
  }
}

TEST_CASE("withdraw removes a pending stamp and refuses one that ran")
{
  hosted     h{alu(0)};
  auto       ran   = std::make_shared<std::atomic<int>>(0);
  auto const stamp = h.post([ran](core::machine&) { ++*ran; }, at_instruction(5000));
  {
    auto held = h.on->lock();
    CHECK(h.on->withdraw(held, 0, stamp));
    CHECK_FALSE(h.on->withdraw(held, 0, stamp));
  }
  CHECK_THROWS_AS(stamp.get(), core::operation_cancelled);
  auto const kept = h.post([ran](core::machine&) { *ran += 10; }, at_instruction(6000));
  std::ignore     = h.run({.budget = icount{10'000}}).get();
  CHECK(*ran == 10);
  auto held = h.on->lock();
  CHECK_FALSE(h.on->withdraw(held, 0, kept));
}

TEST_CASE("a stamped read on a parked machine resolves when a goal reaches it")
{
  auto const once = [] {
    hosted     h{alu(0)};
    auto       value = std::make_shared<std::uint64_t>(0);
    auto const read  = h.post(
        [value](core::machine& m) { *value = m.regs().read(*m.regs().find("r2")); },
        at_instruction(500'003));
    CHECK_FALSE(read.done());
    std::ignore = h.run({.budget = icount{1'000'000}}).get();
    return std::pair{read.get(), *value};
  };
  auto const first = once();
  CHECK(first.second != 0);
  CHECK(first == once());
}

TEST_CASE("stamp edge cases: at zero, never due, during exact stepping")
{
  hosted     fresh{alu(0)};
  auto const zero = fresh.post([](core::machine&) {}, vtime{0});
  CHECK(zero.done());
  CHECK(zero.get() == vtime{0});
  auto const never =
      fresh.post([](core::machine&) {}, vtime{std::numeric_limits<std::uint64_t>::max()});
  std::ignore = fresh.run({.budget = icount{1000}}).get();
  CHECK_FALSE(never.done());
  fresh.on->close();
  CHECK_THROWS_AS(never.get(), core::machine_closed);

  hosted     stepping{alu(0)};
  auto const t     = at_instruction(500);
  auto const stamp = stepping.post([](core::machine&) {}, t);
  auto const got   = stepping.run({.exact = icount{1000}}).get();
  CHECK(got.executed == icount{1000});
  CHECK(stamp.get() >= t);
  CHECK(stamp.get().ps < t.ps + 512 * ps_per_instruction);
}

class instant_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  static constexpr std::uint32_t first_event  = 3;
  static constexpr std::uint32_t second_event = 4;
  static constexpr std::uint32_t poke_event   = 5;
  static constexpr address       marker_at    = 0x2001'0000;

  core::machine* target = nullptr;
  bool           pokes  = true;
  bool           armed  = false;
  std::uint32_t  firsts = 0;

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    if(kind == poke_event)
    {
      armed = pokes;
    }
    if(kind == first_event)
    {
      std::ignore = attached_services().write(marker_at, 4, ++firsts, popcorn::initiator::debugger);
    }
    test_arch::on_event(kind, payload);
  }

  auto deliver_pending() -> popcorn::arch::trap_result override
  {
    if(std::exchange(armed, false))
    {
      target->interrupt();
    }
    return test_arch::deliver_pending();
  }
};

constexpr std::uint64_t instant_count = 100'000;
constexpr std::uint64_t instant_lead  = 1'000;
constexpr auto          zero_wall     = core::slice_bounds{.wall_budget = 0ns};

struct instant_rig
{
  instant_arch*                                    arch{};
  std::shared_ptr<std::vector<core::trace_record>> stops{
      std::make_shared<std::vector<core::trace_record>>()};
  hosted h{};
};

auto instant_idle(
    std::vector<std::pair<std::uint64_t, std::uint32_t>> const& events,
    bool                                                        pokes  = true,
    core::slice_bounds                                          bounds = {}) -> instant_rig
{
  popcorn::testing::machine_fixture<instant_arch> f{m33(), "idle", core::machine_options{}};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  f.set("pc", sym("idle", "idle_forever"));
  REQUIRE(f.target->virtual_clock().time() < at_instruction(instant_count - 2 * instant_lead));
  f.module->target = f.target.get();
  f.module->pokes  = pokes;
  for(auto const& [count, kind] : events)
  {
    std::ignore = f.module->attached_events().schedule(icount{count}, kind, 0);
  }
  instant_rig rig;
  rig.arch = f.module;
  rig.h.hooks.push_back(f.target->add_trace_sink(
      {core::trace_kind::stop}, [stops = rig.stops](std::span<core::trace_record const> records) {
        stops->append_range(records);
      }));
  rig.h.adopt(std::move(f.target), bounds);
  return rig;
}

auto kinds_at(instant_arch const& arch, std::uint64_t count) -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> kinds;
  for(auto const& logged : arch.event_log)
  {
    if(logged.at == icount{count} and logged.kind != instant_arch::poke_event)
    {
      kinds.push_back(logged.kind);
    }
  }
  return kinds;
}

auto firsts_at(instant_arch const& arch, std::uint64_t count) -> std::size_t
{
  return static_cast<std::size_t>(
      std::ranges::count(kinds_at(arch, count), instant_arch::first_event));
}

auto mailed_instant(bool pokes) -> instant_rig
{
  return instant_idle(
      {
          {instant_count - instant_lead, instant_arch::poke_event },
          {instant_count,                instant_arch::first_event},
  },
      pokes);
}

auto crowded_instant(std::size_t events) -> instant_rig
{
  std::vector<std::pair<std::uint64_t, std::uint32_t>> crowd(
      events, {instant_count, instant_arch::first_event});
  return instant_idle(crowd, true, zero_wall);
}

auto stamp_seeing(instant_rig const& rig, std::shared_ptr<std::vector<std::uint32_t>> seen)
    -> core::host_future<vtime>
{
  return rig.h.post(
      [arch = rig.arch, seen](core::machine&) { *seen = kinds_at(*arch, instant_count); },
      at_instruction(instant_count));
}

TEST_CASE("a stamp runs after the events due at its boundary when mail ends the slice there")
{
  auto const t     = instant_count;
  auto const later = vtime{at_instruction(t).ps + 1'000'000'000};
  for(auto const pokes : {true, false})
  {
    for(auto const free : {false, true})
    {
      CAPTURE(pokes);
      CAPTURE(free);
      auto       rig   = mailed_instant(pokes);
      auto       seen  = std::make_shared<std::vector<std::uint32_t>>();
      auto const stamp = stamp_seeing(rig, seen);
      if(free)
      {
        rig.h.start();
        CHECK(stamp.get() == at_instruction(t));
        CHECK_FALSE(rig.h.on->halt(0).has_value());
      }
      else
      {
        auto const got = rig.h.run({.until_time = later}).get();
        CHECK(got.stopped.reason == stop_reason::time);
        CHECK(stamp.get() == at_instruction(t));
      }
      CHECK(*seen == std::vector{instant_arch::first_event});
    }
  }
}

TEST_CASE("a stamp runs after every event of its boundary when the wall ends a slice inside them")
{
  auto const t     = instant_count;
  auto const later = vtime{at_instruction(t).ps + 1'000'000'000};
  auto       rig   = crowded_instant(300);
  auto       seen  = std::make_shared<std::vector<std::uint32_t>>();
  auto const stamp = stamp_seeing(rig, seen);
  auto const got   = rig.h.run({.until_time = later}).get();
  CHECK(got.stopped.reason == stop_reason::time);
  CHECK(stamp.get() == at_instruction(t));
  CHECK(seen->size() == 300);
  CHECK(firsts_at(*rig.arch, t) == 300);
}

TEST_CASE("a goal stop between two events of a stamp's boundary leaves the stamp to the next run")
{
  auto const t     = instant_count;
  auto       rig   = instant_idle({
      {t, instant_arch::first_event },
      {t, instant_arch::second_event},
  });
  auto       seen  = std::make_shared<std::vector<std::uint32_t>>();
  auto const stamp = stamp_seeing(rig, seen);
  auto const got = rig.h.run({.stop_when = [arch = rig.arch] { return arch->firsts != 0; }}).get();
  CHECK(got.stopped.reason == stop_reason::user);
  CHECK(got.stopped.time == at_instruction(t));
  CHECK_FALSE(stamp.done());
  std::ignore = rig.h.run({.until_time = vtime{at_instruction(t).ps + 1'000'000'000}}).get();
  REQUIRE(stamp.done());
  CHECK(stamp.get() == at_instruction(t));
  CHECK(*seen == std::vector{instant_arch::first_event, instant_arch::second_event});
}

TEST_CASE(
    "a free-run condition met between two events of a stamp's boundary lets the stamp see both")
{
  auto const t       = instant_count;
  auto       rig     = instant_idle({
      {t, instant_arch::first_event },
      {t, instant_arch::second_event},
  });
  auto const earlier = rig.h.post([](core::machine&) {}, at_instruction(t - instant_lead));
  auto       seen    = std::make_shared<std::vector<std::uint32_t>>();
  auto const stamp   = stamp_seeing(rig, seen);
  auto const handles = start_waiting(
      rig.h, {
                 {.when =
                      core::condition_set{
                          .members = {{
                              .where    = instant_arch::marker_at,
                              .size     = 4,
                              .bits     = 32,
                              .encoding = core::condition::kind::unsigned_int,
                              .compare  = core::condition::op::ge,
                              .value    = 1,
                          }}}},
             });
  auto const& waiting = handles.front();
  auto const  got     = waiting.future().get();
  CHECK(earlier.get() == at_instruction(t - instant_lead));
  CHECK(got.reason == stop_reason::user);
  CHECK(got.time == at_instruction(t));
  CHECK(waiting.fired() == 1);
  CHECK(stamp.get() == at_instruction(t));
  CHECK_FALSE(rig.h.on->halt(0).has_value());
  CHECK(*seen == std::vector{instant_arch::first_event, instant_arch::second_event});
}

TEST_CASE("a goal's time stop comes after the events due at its time, mail or wall")
{
  auto const t = instant_count;
  for(auto const crowded : {false, true})
  {
    for(auto const stamped : {false, true})
    {
      CAPTURE(crowded);
      CAPTURE(stamped);
      auto const expected = crowded ? std::size_t{300} : std::size_t{1};
      auto       rig      = crowded ? crowded_instant(expected) : mailed_instant(true);
      auto       seen     = std::make_shared<std::vector<std::uint32_t>>();
      std::optional<core::host_future<vtime>> stamp;
      if(stamped)
      {
        stamp = stamp_seeing(rig, seen);
      }
      auto const got = rig.h.run({.until_time = at_instruction(t)}).get();
      CHECK(got.stopped.reason == stop_reason::time);
      CHECK(got.stopped.time == at_instruction(t));
      CHECK(firsts_at(*rig.arch, t) == expected);
      auto       quiet  = crowded ? instant_idle(
                                        std::vector<std::pair<std::uint64_t, std::uint32_t>>(
                                            expected, {t, instant_arch::first_event}))
                                  : mailed_instant(false);
      auto const parked = quiet.h.run({.until_time = at_instruction(t)}).get();
      CHECK(parked.stopped.reason == stop_reason::time);
      CHECK(rig.arch->event_log == quiet.arch->event_log);
      CHECK(rig.stops->size() == 1);
      CHECK(*rig.stops == *quiet.stops);
      CHECK(
          core::access(*rig.h.on, 0, [](core::machine& m) { return m.pending_events(); })
          == core::access(*quiet.h.on, 0, [](core::machine& m) { return m.pending_events(); }));
      if(stamp)
      {
        REQUIRE(stamp->done());
        CHECK(stamp->get() == at_instruction(t));
        CHECK(seen->size() == expected);
      }
    }
  }
}

TEST_CASE("a slice ended by mail at its time stops on time only when it holds the instant")
{
  auto const t = instant_count;
  for(auto const hold : {false, true})
  {
    CAPTURE(hold);
    popcorn::testing::machine_fixture<instant_arch> f{m33(), "idle", core::machine_options{}};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    f.set("pc", sym("idle", "idle_forever"));
    f.module->target = f.target.get();
    std::ignore =
        f.module->attached_events().schedule(icount{t - instant_lead}, instant_arch::poke_event, 0);
    std::ignore = f.module->attached_events().schedule(icount{t}, instant_arch::first_event, 0);
    auto const ended = f.target->run_slice(
        {.wall_budget = long_wall, .until_time = at_instruction(t), .hold_from_until = hold});
    CHECK(ended.stopped.has_value() == hold);
    CHECK(f.module->firsts == 0);
    CHECK(f.target->pending_events() == 1);
  }
}

TEST_CASE("a stamp deferred to its instant runs before any later event and adds no instructions")
{
  auto const t        = instant_count;
  auto const later    = vtime{at_instruction(t).ps + 1'000'000'000};
  auto const schedule = std::vector<std::pair<std::uint64_t, std::uint32_t>>{
      {t - instant_lead, instant_arch::poke_event  },
      {t,                instant_arch::first_event },
      {t + 1,            instant_arch::second_event},
  };
  auto       plain    = instant_idle(schedule);
  auto const expected = plain.h.run({.until_time = later}).get();
  auto       rig      = instant_idle(schedule);
  auto       seen     = std::make_shared<std::vector<std::uint32_t>>();
  auto const stamp    = rig.h.post(
      [arch = rig.arch, seen](core::machine&) {
        for(auto const& logged : arch->event_log)
        {
          if(logged.kind != instant_arch::poke_event)
          {
            seen->push_back(logged.kind);
          }
        }
      },
      at_instruction(t));
  auto const got = rig.h.run({.until_time = later}).get();
  CHECK(stamp.get() == at_instruction(t));
  CHECK(*seen == std::vector{instant_arch::first_event});
  CHECK(got.stopped.reason == expected.stopped.reason);
  CHECK(got.stopped.time == expected.stopped.time);
  CHECK(got.executed == expected.executed);
  CHECK(rig.arch->event_log == plain.arch->event_log);
}

TEST_CASE("a parked stamp at the machine's time queues behind a stamp a stop left pending there")
{
  auto const t     = instant_count;
  auto       rig   = instant_idle({
      {t, instant_arch::first_event },
      {t, instant_arch::second_event},
  });
  auto       order = std::make_shared<std::vector<int>>();
  auto const first =
      rig.h.post([order](core::machine&) { order->push_back(1); }, at_instruction(t));
  auto const got = rig.h.run({.stop_when = [arch = rig.arch] { return arch->firsts != 0; }}).get();
  REQUIRE(got.stopped.reason == stop_reason::user);
  REQUIRE(rig.h.now() == at_instruction(t));
  auto const second = rig.h.post([order](core::machine&) { order->push_back(2); }, rig.h.now());
  CHECK_FALSE(first.done());
  CHECK_FALSE(second.done());
  std::ignore = rig.h.run({.until_time = vtime{at_instruction(t).ps + 1'000'000'000}}).get();
  CHECK(first.get() == at_instruction(t));
  CHECK(second.get() == at_instruction(t));
  CHECK(*order == std::vector{1, 2});
}

TEST_CASE("a parked stamp at the machine's time runs at once after a stop between two events")
{
  auto const t   = instant_count;
  auto       rig = instant_idle({
      {t, instant_arch::first_event },
      {t, instant_arch::second_event},
  });
  auto const got = rig.h.run({.stop_when = [arch = rig.arch] { return arch->firsts != 0; }}).get();
  REQUIRE(got.stopped.reason == stop_reason::user);
  auto       seen  = std::make_shared<std::vector<std::uint32_t>>();
  auto const stamp = stamp_seeing(rig, seen);
  REQUIRE(stamp.done());
  CHECK(stamp.get() == at_instruction(t));
  CHECK(*seen == std::vector{instant_arch::first_event});
}

TEST_CASE("a no-op stamp at a stop between two events of its instant leaves the stop unchanged")
{
  auto const t   = instant_count;
  auto const run = [t](bool stamped) {
    auto rig = instant_idle({
        {t, instant_arch::first_event },
        {t, instant_arch::second_event},
    });
    if(stamped)
    {
      std::ignore = rig.h.post([](core::machine&) {}, at_instruction(t));
    }
    auto const got =
        rig.h.run({.stop_when = [arch = rig.arch] { return arch->firsts != 0; }}).get();
    auto const pending =
        core::access(*rig.h.on, 0, [](core::machine& m) { return m.pending_events(); });
    return std::tuple{got.stopped.reason, got.stopped.instructions, pending, rig.arch->event_log};
  };
  auto const without = run(false);
  CHECK(std::get<0>(without) == stop_reason::user);
  CHECK(std::get<2>(without) == 1);
  CHECK(run(true) == without);
}

TEST_CASE("a stamp below a held count runs when the exact count reaches it, not before")
{
  auto       rig   = instant_idle({});
  auto const n0    = rig.h.now().ps / ps_per_instruction;
  auto       seen  = std::make_shared<std::pair<std::uint64_t, std::size_t>>();
  auto const stamp = rig.h.post(
      [arch = rig.arch, seen](core::machine& m) {
        *seen = {core::machine_internals::exact_now(m).value, arch->event_log.size()};
      },
      at_instruction(n0 + 50));
  std::latch in_body{1};
  std::latch posted{1};
  auto const blocking = rig.h.post(
      [&in_body, &posted](core::machine&) {
        in_body.count_down();
        posted.wait();
      },
      at_instruction(n0 + 60));
  core::access(*rig.h.on, 0, [&rig, n0](core::machine& m) {
    auto& driver = core::machine_internals::clock_driver(m);
    driver.jump_to(icount{n0 + 100});
    driver.retract(icount{60});
    std::ignore =
        rig.arch->attached_events().schedule(m.virtual_clock().now(), instant_arch::first_event, 0);
  });
  REQUIRE(rig.h.now() == at_instruction(n0 + 100));
  auto       held_seen = std::make_shared<std::pair<std::uint64_t, std::size_t>>();
  auto const at_held   = rig.h.post(
      [arch = rig.arch, held_seen](core::machine& m) {
        *held_seen = {core::machine_internals::exact_now(m).value, arch->event_log.size()};
      },
      rig.h.now());
  CHECK_FALSE(stamp.done());
  CHECK_FALSE(at_held.done());
  CHECK(rig.h.post([](core::machine&) {}).get() == at_instruction(n0 + 100));
  CHECK_THROWS_AS(
      rig.h.post([](core::machine&) {}, at_instruction(n0 + 40)), std::invalid_argument);
  CHECK_THROWS_AS(
      rig.h.post([](core::machine&) {}, at_instruction(n0 + 99)), std::invalid_argument);
  auto const goal = rig.h.run({.until_time = at_instruction(n0 + 1000)});
  in_body.wait();
  auto const running = rig.h.post([](core::machine&) {}, at_instruction(n0 + 80));
  posted.count_down();
  auto const got = goal.get();
  CHECK(got.stopped.reason == stop_reason::time);
  CHECK(blocking.get() == at_instruction(n0 + 60));
  CHECK_THROWS_AS(running.get(), std::invalid_argument);
  CHECK(stamp.get() == at_instruction(n0 + 50));
  CHECK(*seen == std::pair<std::uint64_t, std::size_t>{n0 + 50, 0});
  CHECK(at_held.get() == at_instruction(n0 + 100));
  CHECK(*held_seen == std::pair<std::uint64_t, std::size_t>{n0 + 100, 1});
  REQUIRE(rig.arch->event_log.size() == 1);
  CHECK(rig.arch->event_log.front().at == icount{n0 + 100});
}

TEST_CASE("a parked stamp at the machine's time after a stop inside a cut block runs at once")
{
  core::machine_options options;
  options.models.emplace("TESTDEV", popcorn::testing::test_model_factory());
  popcorn::testing::machine_fixture<> f{m33(), "irq", std::move(options)};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  auto& model       = dynamic_cast<popcorn::testing::test_model&>(*f.target->model("TESTDEV"));
  model.raise_on_go = true;
  model.raise_on_ctrl_read = true;
  model.go_delay           = 1'000'000;
  f.set("pc", sym("irq", "store_raise"));
  f.set("r1", 1);
  f.set("r2", 0x4001'0000);
  f.set("r3", 0xaa);
  f.set("r8", 0x3000'0000);
  hosted     h{std::move(f.target)};
  auto const got = h.run({.until = sym("irq", "irq_handler")}).get();
  REQUIRE(got.stopped.reason == stop_reason::address);
  auto const [exact, held] = core::access(*h.on, 0, [](core::machine& m) {
    return std::pair{core::machine_internals::exact_time(m), m.virtual_clock().time()};
  });
  REQUIRE(held > exact);
  auto       seen  = std::make_shared<vtime>();
  auto const stamp = h.post([seen](core::machine& m) { *seen = m.virtual_clock().time(); }, held);
  REQUIRE(stamp.done());
  CHECK(stamp.get() == held);
  CHECK(*seen == held);
  CHECK_THROWS_AS(h.post([](core::machine&) {}, exact), std::invalid_argument);
}

TEST_CASE("a free-run waiter deadline completes after the events due at its time, mail or wall")
{
  auto const t = instant_count;
  for(auto const crowded : {false, true})
  {
    CAPTURE(crowded);
    auto const expected  = crowded ? std::size_t{300} : std::size_t{1};
    auto       rig       = crowded ? crowded_instant(expected) : mailed_instant(true);
    auto       ready_saw = std::make_shared<std::size_t>();
    auto const handles   = start_waiting(
        rig.h, {
                   {.ready =
                        [arch = rig.arch, ready_saw, expected] {
                          *ready_saw = firsts_at(*arch, instant_count);
                          return *ready_saw == expected;
                        }, .deadline = at_instruction(t)},
    });
    auto const got = handles.front().future().get();
    CHECK(got.time == at_instruction(t));
    CHECK(got.reason == stop_reason::user);
    CHECK(*ready_saw == expected);
    CHECK_FALSE(rig.h.on->halt(0).has_value());
    auto quiet  = crowded ? instant_idle(
                                std::vector<std::pair<std::uint64_t, std::uint32_t>>(
                                    expected, {t, instant_arch::first_event}))
                          : mailed_instant(false);
    std::ignore = quiet.h.run({.until_time = at_instruction(t)}).get();
    CHECK(firsts_at(*quiet.arch, t) == *ready_saw);
  }
}

TEST_CASE("a free-run waiter condition its deadline's instant makes true fires user, mail or wall")
{
  auto const t = instant_count;
  for(auto const crowded : {false, true})
  {
    CAPTURE(crowded);
    auto const expected = crowded ? std::size_t{300} : std::size_t{1};
    auto       rig      = crowded ? crowded_instant(expected) : mailed_instant(true);
    auto const handles  = start_waiting(
        rig.h, {
                   {.deadline = at_instruction(t),
                    .when =
                        core::condition_set{
                            .members = {{
                                .where    = instant_arch::marker_at,
                                .size     = 4,
                                .bits     = 32,
                                .encoding = core::condition::kind::unsigned_int,
                                .compare  = core::condition::op::ge,
                                .value    = 1,
                            }}}},
    });
    auto const& waiting = handles.front();
    auto const  got     = waiting.future().get();
    CHECK(got.reason == stop_reason::user);
    CHECK(got.time == at_instruction(t));
    CHECK(waiting.fired() == 1);
    CHECK_FALSE(rig.h.on->halt(0).has_value());
  }
}

TEST_CASE("a free-run waiter deadline below a held count expires once the exact count reaches it")
{
  auto       rig = instant_idle({});
  auto const n0  = rig.h.now().ps / ps_per_instruction;
  std::latch stored{1};
  auto       handle   = std::make_shared<std::optional<core::host_future<popcorn::stop>>>();
  auto       was_done = std::make_shared<bool>(true);
  auto const stamp    = rig.h.post(
      [&stored, handle, was_done](core::machine&) {
        stored.wait();
        *was_done = (*handle)->done();
      },
      at_instruction(n0 + 60));
  auto       done_early = std::make_shared<bool>(true);
  auto const early =
      rig.h.post([&stored](core::machine&) { stored.wait(); }, at_instruction(n0 + 45));
  auto const before = rig.h.post(
      [handle, done_early](core::machine&) { *done_early = (*handle)->done(); },
      at_instruction(n0 + 48));
  auto       done_after = std::make_shared<bool>(false);
  auto const after      = rig.h.post(
      [handle, done_after](core::machine&) { *done_after = (*handle)->done(); },
      at_instruction(n0 + 70));
  core::access(*rig.h.on, 0, [&rig, n0](core::machine& m) {
    auto& driver = core::machine_internals::clock_driver(m);
    driver.jump_to(icount{n0 + 100});
    driver.retract(icount{60});
    std::ignore =
        rig.arch->attached_events().schedule(m.virtual_clock().now(), instant_arch::first_event, 0);
  });
  auto const handles = start_waiting(rig.h, {{.deadline = at_instruction(n0 + 50)}});
  *handle            = handles.front().future();
  stored.count_down();
  auto const got = handles.front().future().get();
  CHECK(got.reason == stop_reason::time);
  CHECK(got.time == at_instruction(n0 + 100));
  CHECK(stamp.get() == at_instruction(n0 + 60));
  CHECK(after.get() == at_instruction(n0 + 70));
  CHECK(early.get() == at_instruction(n0 + 45));
  CHECK(before.get() == at_instruction(n0 + 48));
  CHECK_FALSE(*done_early);
  CHECK_FALSE(*was_done);
  CHECK(*done_after);
  CHECK_FALSE(rig.h.on->halt(0).has_value());
}

TEST_CASE("stamps posted while running are checked when the goal stops in that slice")
{
  auto                       made = alu(1000);
  hosted                     h;
  std::latch                 in_hook{1};
  std::latch                 posted{1};
  std::atomic<std::uint64_t> hook_ps{};
  auto* const                target = made.get();
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        hook_ps = target->virtual_clock().time().ps;
        in_hook.count_down();
        posted.wait();
        return core::intercept_result::stop(stop_reason::user);
      },
      core::intercept_mode::once));
  h.adopt(std::move(made));
  auto const goal = h.run({});
  in_hook.wait();
  auto const parks_at = vtime{hook_ps.load()};
  auto const past     = h.post([](core::machine&) {}, vtime{0});
  auto const equal    = h.post([](core::machine&) {}, parks_at);
  posted.count_down();
  auto const got = goal.get();
  CHECK(got.stopped.reason == stop_reason::user);
  CHECK(got.stopped.time == parks_at);
  REQUIRE(past.wait_for(5s));
  CHECK_THROWS_AS(past.get(), std::invalid_argument);
  REQUIRE(equal.wait_for(5s));
  CHECK(equal.get() == parks_at);
}

TEST_CASE("stamps posted while running are checked when a halt parks in the same turn")
{
  auto                     made = alu(0);
  hosted                   h;
  std::atomic<core::host*> self{};
  std::latch               in_hook{1};
  std::latch               posted{1};
  h.hooks.push_back(made->add_intercept(
      sym("alu", "alu_body"),
      [&](core::intercept_call const&) {
        in_hook.count_down();
        posted.wait();
        std::ignore = self.load()->halt(0);
        return core::intercept_result::proceed();
      },
      core::intercept_mode::once));
  h.adopt(std::move(made));
  self = h.on.get();
  h.start();
  in_hook.wait();
  auto const past = h.post([](core::machine&) {}, vtime{0});
  posted.count_down();
  REQUIRE(past.wait_for(5s));
  CHECK_THROWS_AS(past.get(), std::invalid_argument);
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::parked; }));
  auto held = h.on->lock();
  CHECK_FALSE(h.on->session_open(held, 0));
}

TEST_CASE("a single-slice goal yields where one run_slice under its bounds yields")
{
  auto       twin     = alu(1'000'000);
  auto const expected = twin->run_slice(
      {.max_instructions = icount{1000}, .wall_budget = long_wall, .leave_until = true});
  REQUIRE_FALSE(expected.stopped.has_value());
  hosted     h{alu(1'000'000)};
  auto const got =
      h.run({
                .once =
                    core::single_slice{
                                       .bounds      = {.max_instructions = icount{1000}, .wall_budget = long_wall},
                                       .leave_until = true}
  })
          .get();
  CHECK(got.yielded);
  CHECK(got.executed == expected.executed);
  CHECK(h.reg("pc") == twin->regs().pc());
  CHECK(h.on->state(0) == core::host_state::parked);
  auto held = h.on->lock();
  CHECK_FALSE(h.on->busy(held, 0));
}

TEST_CASE("a single-slice goal reports a stop inside its slice and honours leave_until")
{
  hosted     h{alu(1'000'000)};
  auto const stopped =
      h.run({.budget = icount{10},
             .once   = core::single_slice{.bounds = {.max_instructions = icount{1000}}}})
          .get();
  CHECK_FALSE(stopped.yielded);
  CHECK(stopped.stopped.reason == stop_reason::budget);
  CHECK(stopped.executed == stopped.stopped.instructions);
  auto const at      = sym("alu", "alu_body");
  auto const reached = h.run({.until = at}).get();
  REQUIRE(reached.stopped.reason == stop_reason::address);
  auto const kept = h.run({.until = at, .once = core::single_slice{.leave_until = false}}).get();
  CHECK_FALSE(kept.yielded);
  CHECK(kept.stopped.reason == stop_reason::address);
  CHECK(kept.executed == icount{0});
  auto const left = h.run({.until = at, .once = core::single_slice{.leave_until = true}}).get();
  CHECK(left.executed.value > 0);
}

TEST_CASE("a parked section whose body accesses the same host again runs it inline")
{
  hosted     h{alu(10)};
  auto const nested = core::access(*h.on, 0, [&h](core::machine& outer) {
    return core::access(*h.on, 0, [&outer](core::machine& inner) {
      return std::pair{&inner == &outer, std::this_thread::get_id()};
    });
  });
  CHECK(nested.first);
  CHECK(nested.second == std::this_thread::get_id());
  CHECK_FALSE(h.on->owns_engine());
}

TEST_CASE("a goal's finish runs on the host thread before its future completes, a cancel too")
{
  hosted                       h{alu(100'000)};
  std::atomic<std::thread::id> ran_on{};
  std::atomic<int>             stopped{-1};
  auto                         recorder = [&](core::machine&, popcorn::stop const* stop) {
    ran_on  = std::this_thread::get_id();
    stopped = stop == nullptr ? 0 : static_cast<int>(stop->reason);
  };
  auto const done = h.run({.until = sym("alu", "alu_done"), .finish = recorder}).get();
  CHECK(done.stopped.reason == stop_reason::address);
  CHECK(stopped == static_cast<int>(stop_reason::address));
  CHECK(ran_on.load() != std::this_thread::get_id());
  auto endless = h.run({.finish = recorder});
  REQUIRE(settles([&h] { return h.on->state(0) == core::host_state::running; }));
  h.on->cancel(0);
  REQUIRE(endless.wait_for(5s));
  CHECK(stopped == 0);
  auto failed = core::host_future<core::goal_result>{};
  failed      = h.run({.budget = icount{10}, .finish = [](core::machine&, popcorn::stop const*) {
                    throw test_failure("finish failed");
                       }});
  require_error(
      [&failed] {
        try
        {
          std::ignore = failed.get();
        }
        catch(...)
        {
          return std::current_exception();
        }
        return std::exception_ptr{};
      }(),
      [] { CHECK_THROWS_AS(throw, test_failure); });
  auto held = h.on->lock();
  CHECK_FALSE(h.on->busy(held, 0));
}

TEST_CASE("a free-run waiter's predicate is asked at the first slice end after a reset")
{
  constexpr std::uint64_t                           registered_at = 1'000'000;
  constexpr std::uint64_t                           reset_after   = 80'000;
  constexpr std::uint64_t                           waited        = 160'000;
  popcorn::testing::machine_fixture<resetting_arch> f{
      m33(), "alu",
      core::machine_options{.on_reset_request = core::reset_request_policy::reset_and_continue}};
  f.set("r0", 0);
  auto* const arch = f.module;
  hosted      h{std::move(f.target)};
  std::ignore           = h.run({.until_time = at_instruction(registered_at)}).get();
  auto* const    target = core::access(*h.on, 0, [&](core::machine& m) {
    std::ignore = arch->attached_events().schedule(
        icount{registered_at + reset_after}, resetting_arch::reset_event, 0);
    return &m;
  });
  auto const     before = core::access(*h.on, 0, [](core::machine& m) { return m.resets(); });
  constexpr auto none   = std::numeric_limits<std::uint64_t>::max();
  std::atomic<std::uint64_t>         first_ask{none};
  std::optional<core::waiter_handle> asked;
  std::optional<core::waiter_handle> fired;
  {
    auto held = h.on->lock();
    h.on->start(held, 0);
    asked.emplace(h.on->wait(held, 0, {.ready = [target, before, &first_ask] {
                               if(target->resets() == before + 1)
                               {
                                 auto expected = none;
                                 first_ask.compare_exchange_strong(
                                     expected, target->virtual_clock().time().ps);
                               }
                               return false;
                             }}));
    fired.emplace(h.on->wait(
        held, 0,
        {.ready = [target, before] { return target->resets() == before + 1; },
         .after = at_instruction(waited)}));
  }
  REQUIRE(settles([&] { return first_ask.load() != none; }));
  auto const ended = fired->future().get();
  asked->drop();
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK(first_ask.load() < at_instruction(registered_at).ps);
  CHECK(ended.reason == stop_reason::user);
  CHECK(ended.resets == before + 1);
  CHECK(fired->deadline() == at_instruction(waited));
}

enum class wait_form : std::uint8_t
{
  goal,
  after,
  condition,
  deadline,
  deadline_and_after,
};

struct reset_crossing
{
  popcorn::stop        ended;
  vtime                registered;
  std::uint64_t        resets_before{};
  std::optional<vtime> deadline;
};

constexpr std::uint64_t crossing_registered_at = 1'000'000;
constexpr std::uint64_t crossing_reset_after   = 80'000;
constexpr std::uint64_t crossing_rearm_after   = 30'000;
constexpr std::uint64_t crossing_waited        = 160'000;
constexpr std::uint64_t block_instructions     = 512;

auto never_holds() -> core::condition
{
  return {
      .where    = 0x2000'0100,
      .size     = 4,
      .bits     = 32,
      .encoding = core::condition::kind::unsigned_int,
      .compare  = core::condition::op::eq,
      .value    = 0x5a5a'a5a5,
  };
}

auto wait_across_resets(wait_form form, int resets) -> reset_crossing
{
  popcorn::testing::machine_fixture<resetting_arch> f{
      m33(), "alu",
      core::machine_options{.on_reset_request = core::reset_request_policy::reset_and_continue}};
  f.set("r0", 0);
  auto* const arch = f.module;
  hosted      h{std::move(f.target)};
  std::ignore = h.run({.until_time = at_instruction(crossing_registered_at)}).get();
  reset_crossing crossed{};
  core::access(*h.on, 0, [&](core::machine& m) {
    if(resets > 0)
    {
      arch->rearms      = resets - 1;
      arch->rearm_after = crossing_rearm_after;
      std::ignore       = arch->attached_events().schedule(
          icount{crossing_registered_at + crossing_reset_after}, resetting_arch::reset_event, 0);
    }
    crossed.registered    = m.virtual_clock().time();
    crossed.resets_before = m.resets();
  });
  auto const waited = at_instruction(crossing_waited);
  if(form == wait_form::goal)
  {
    crossed.ended = h.run({.until_time = vtime{crossed.registered.ps + waited.ps}, .after = waited})
                        .get()
                        .stopped;
    return crossed;
  }
  core::waiter_spec spec{};
  switch(form)
  {
    case wait_form::after:
      spec.after = waited;
      break;
    case wait_form::condition:
      spec.after = waited;
      spec.when  = core::condition_set{.members = {never_holds()}};
      break;
    case wait_form::deadline:
      spec.deadline = vtime{crossed.registered.ps + waited.ps};
      break;
    case wait_form::deadline_and_after:
      spec.deadline = vtime{crossed.registered.ps + waited.ps};
      spec.after    = at_instruction(crossing_rearm_after);
      break;
    case wait_form::goal:
      break;
  }
  auto const waiting = [&] {
    auto held = h.on->lock();
    h.on->start(held, 0);
    return h.on->wait(held, 0, std::move(spec));
  }();
  crossed.ended    = waiting.future().get();
  crossed.deadline = waiting.deadline();
  CHECK_FALSE(h.on->halt(0).has_value());
  return crossed;
}

auto ends_at(reset_crossing const& crossed, vtime due) -> bool
{
  return crossed.ended.time >= due
     and crossed.ended.time.ps < due.ps + block_instructions * ps_per_instruction;
}

TEST_CASE("a free-run waiter's after crossed by resets counts from the latest reset")
{
  auto const waited = at_instruction(crossing_waited);
  for(auto const resets : {0, 1, 2})
  {
    CAPTURE(resets);
    for(auto const form : {wait_form::after, wait_form::condition})
    {
      CAPTURE(static_cast<int>(form));
      auto const crossed = wait_across_resets(form, resets);
      auto const due     = resets == 0 ? vtime{crossed.registered.ps + waited.ps} : waited;
      CHECK(crossed.ended.reason == stop_reason::time);
      CHECK(crossed.ended.resets == crossed.resets_before + resets);
      CHECK(crossed.deadline == due);
      CHECK(ends_at(crossed, due));
    }
  }
}

TEST_CASE("a free-run waiter's after across resets ends where a goal of the same span ends")
{
  for(auto const resets : {0, 1, 2})
  {
    CAPTURE(resets);
    auto const parked = wait_across_resets(wait_form::goal, resets);
    CHECK(parked.ended.reason == stop_reason::time);
    CHECK(parked.ended.resets == parked.resets_before + resets);
    for(auto const form : {wait_form::after, wait_form::condition})
    {
      CAPTURE(static_cast<int>(form));
      auto const running = wait_across_resets(form, resets);
      CHECK(running.registered == parked.registered);
      CHECK(running.ended.reason == parked.ended.reason);
      CHECK(running.ended.resets == parked.ended.resets);
      CHECK(running.ended.time == parked.ended.time);
      CHECK(running.ended.instructions == parked.ended.instructions);
    }
  }
}

auto reset_by_mail(bool running) -> popcorn::stop
{
  popcorn::testing::machine_fixture<resetting_arch> f{m33(), "alu", core::machine_options{}};
  f.set("r0", 0);
  auto* const arch = f.module;
  hosted      h{std::move(f.target), huge_slices};
  std::ignore = h.run({.until_time = at_instruction(crossing_registered_at)}).get();
  auto const                         start  = h.now();
  auto const                         waited = at_instruction(crossing_waited);
  auto const                         before = core::access(*h.on, 0, [&](core::machine& m) {
    std::ignore = arch->attached_events().schedule(
        icount{crossing_registered_at + crossing_reset_after}, resetting_arch::stall_event, 0);
    return m.resets();
  });
  std::optional<core::waiter_handle> waiting;
  std::optional<core::host_future<core::goal_result>> goal;
  {
    auto held = h.on->lock();
    if(running)
    {
      h.on->start(held, 0);
      waiting.emplace(h.on->wait(held, 0, {.after = waited}));
    }
    else
    {
      goal.emplace(
          h.on->run(held, 0, {.until_time = vtime{start.ps + waited.ps}, .after = waited}));
    }
  }
  REQUIRE(settles([&] { return arch->stalled.load(); }));
  auto const reset = h.post([](core::machine& m) { m.reset(); });
  arch->released   = true;
  std::ignore      = reset.get();
  auto const ended = running ? waiting->future().get() : goal->get().stopped;
  if(running)
  {
    CHECK_FALSE(h.on->halt(0).has_value());
  }
  CHECK(ended.resets == before + 1);
  return ended;
}

TEST_CASE("a free-run waiter's after restarts at a reset a posted body makes between slices")
{
  auto const waited  = at_instruction(crossing_waited);
  auto const parked  = reset_by_mail(false);
  auto const running = reset_by_mail(true);
  CHECK(parked.reason == stop_reason::time);
  CHECK(running.reason == stop_reason::time);
  CHECK(parked.time >= waited);
  CHECK(parked.time.ps < waited.ps + block_instructions * ps_per_instruction);
  CHECK(running.time == parked.time);
  CHECK(running.instructions == parked.instructions);
}

TEST_CASE("a goal's after restarts at a reset served before its first slice")
{
  hosted h{alu(0), huge_slices};
  std::ignore        = h.run({.until_time = at_instruction(crossing_registered_at)}).get();
  auto const start   = h.now();
  auto const waited  = at_instruction(crossing_waited);
  auto const before  = core::access(*h.on, 0, [](core::machine& m) { return m.resets(); });
  auto [goal, reset] = [&] {
    auto held = h.on->lock();
    auto ran  = h.on->run(held, 0, {.until_time = vtime{start.ps + waited.ps}, .after = waited});
    auto made = h.on->post(held, 0, [](core::machine& m) { m.reset(); });
    return std::pair{std::move(ran), std::move(made)};
  }();
  std::ignore      = reset.get();
  auto const ended = goal.get().stopped;
  CHECK(ended.reason == stop_reason::time);
  CHECK(ended.resets == before + 1);
  CHECK(ended.time >= waited);
  CHECK(ended.time.ps < waited.ps + block_instructions * ps_per_instruction);
}

TEST_CASE("a free-run waiter's absolute deadline crossed by a reset holds in the new base")
{
  for(auto const form : {wait_form::deadline, wait_form::deadline_and_after})
  {
    CAPTURE(static_cast<int>(form));
    auto const crossed = wait_across_resets(form, 1);
    auto const due     = vtime{crossed.registered.ps + at_instruction(crossing_waited).ps};
    CHECK(crossed.ended.reason == stop_reason::time);
    CHECK(crossed.ended.resets == crossed.resets_before + 1);
    CHECK(crossed.deadline == due);
    CHECK(ends_at(crossed, due));
  }
}

TEST_CASE("a waiter's after counts from the boundary that registers it")
{
  hosted     h{idle_forever()};
  auto const before = h.now();
  h.start();
  auto const ended = h.wait({.after = vtime{1'000'000'000}}).future().get();
  CHECK(ended.reason == stop_reason::time);
  CHECK(ended.time.ps >= before.ps + 1'000'000'000);
  auto const fixed = h.wait({.deadline = ended.time, .after = vtime{5'000'000'000}}).future().get();
  CHECK(fixed.reason == stop_reason::time);
  CHECK(fixed.time == ended.time);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a waiter's after past the end of virtual time saturates and keeps waiting")
{
  constexpr auto forever = std::numeric_limits<std::uint64_t>::max();
  hosted         h{idle_forever()};
  h.start();
  auto const ended = h.wait({.after = vtime{1'000'000'000}}).future().get();
  REQUIRE(ended.reason == stop_reason::time);
  auto const room = forever - ended.time.ps;
  for(auto const after : {forever, room + 1, room})
  {
    auto waiting = h.wait({.after = vtime{after}});
    REQUIRE(settles([&] { return waiting.deadline().has_value(); }));
    CHECK(waiting.deadline()->ps == forever);
    CHECK_FALSE(waiting.future().done());
    waiting.drop();
    CHECK_THROWS_AS(waiting.future().get(), core::operation_cancelled);
  }
  auto small = h.wait({.after = vtime{2'000'000'000}}).future().get();
  CHECK(small.reason == stop_reason::time);
  CHECK(small.time.ps >= ended.time.ps + 2'000'000'000);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a waiter posted inside a slice counts its after from a block after the post")
{
  popcorn::testing::machine_fixture<ticking_arch> f{m33(), "alu", core::machine_options{}};
  f.set("r0", 0);
  f.module->arm();
  auto* const arch = f.module;
  hosted      h{
      std::move(f.target), {.max_instructions = icount{1'000'000'000}, .wall_budget = long_wall}
  };
  h.start();
  std::this_thread::sleep_for(5ms);
  auto const ended =
      h.wait({.ready = [] { return false; }, .after = at_instruction(1'000)}).future().get();
  CHECK(ended.reason == stop_reason::time);
  CHECK(ended.instructions.value < 100'000'000);
  CHECK_FALSE(h.on->halt(0).has_value());
  CHECK(arch->ticks < 100'000);
}

TEST_CASE("the boundary hook runs on the host thread as the engine owner around every slice")
{
  std::atomic<int>  calls{0};
  std::atomic<bool> owned{true};
  std::atomic<bool> elsewhere{true};
  auto const        test_thread = std::this_thread::get_id();
  hosted            h;
  h.adopt(
      alu(1'000'000), {.max_instructions = icount{10'000}, .wall_budget = long_wall},
      {.boundary = [&](core::member_id who) {
        ++calls;
        owned     = owned and who == 0 and h.on->owns_engine();
        elsewhere = elsewhere and std::this_thread::get_id() != test_thread;
      }});
  auto const done = h.run({.budget = icount{100'000}}).get();
  CHECK(done.stopped.reason == stop_reason::budget);
  CHECK(calls >= 2 * 10);
  CHECK(owned);
  CHECK(elsewhere);
}

namespace
{
struct pipe_pair
{
  int read_end  = -1;
  int write_end = -1;

  pipe_pair()
  {
    int fds[2]{};
    REQUIRE(::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0);
    read_end  = fds[0];
    write_end = fds[1];
  }

  pipe_pair(pipe_pair const&)                    = delete;
  auto operator=(pipe_pair const&) -> pipe_pair& = delete;

  ~pipe_pair()
  {
    ::close(read_end);
    ::close(write_end);
  }

  void put() const
  {
    char const byte = 'x';
    REQUIRE(::write(write_end, &byte, 1) == 1);
  }

  void take() const
  {
    char chunk[256];
    while(::read(read_end, chunk, sizeof chunk) > 0)
    {
    }
  }

  void fill() const
  {
    char const chunk[4096]{};
    while(::write(write_end, chunk, sizeof chunk) > 0)
    {
    }
  }
};
}

TEST_CASE("a watched descriptor wakes an idle free run, and not once the member parks")
{
  pipe_pair              input;
  std::atomic<int>       boundaries{0};
  std::atomic<pthread_t> thread{};
  hosted                 h{
      idle_forever(),
      {},
      {.thread_started = [&thread] { thread = pthread_self(); },
          .boundary =
           [&](core::member_id) {
             ++boundaries;
             input.take();
           }}
  };
  auto const id = h.on->watch(0, input.read_end, [] { return false; });
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const idle_spent = thread_cpu(thread);
  std::this_thread::sleep_for(100ms);
  auto const idle = thread_cpu(thread) - idle_spent;
  MESSAGE("host thread CPU over 100 ms idle with a watch: " << idle.count() << " ns");
  CHECK(idle < 5ms);
  auto const before = boundaries.load();
  auto const woken  = std::chrono::steady_clock::now();
  input.put();
  CHECK(settles([&] { return boundaries.load() > before; }, 10ms));
  MESSAGE(
      "wake to boundary: "
      << std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now() - woken)
             .count()
      << " us");
  CHECK(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  std::ignore = h.on->halt(0);
  input.put();
  auto const parked_spent = thread_cpu(thread);
  std::this_thread::sleep_for(100ms);
  auto const spent = thread_cpu(thread) - parked_spent;
  MESSAGE("host thread CPU over 100 ms parked with unread input: " << spent.count() << " ns");
  CHECK(spent < 5ms);
  h.on->unwatch(id);
}

TEST_CASE("a watch wakes for writing while it wants to")
{
  pipe_pair         output;
  std::atomic<int>  boundaries{0};
  std::atomic<bool> wants{true};
  hosted            h{idle_forever(), {}, {.boundary = [&](core::member_id) { ++boundaries; }}};
  output.fill();
  auto const id = h.on->watch(0, output.write_end, [&wants] { return wants.load(); });
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const full = boundaries.load();
  std::this_thread::sleep_for(20ms);
  CHECK(boundaries.load() == full);
  wants = false;
  output.take();
  CHECK(settles([&] { return boundaries.load() > full; }, 10ms));
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const writable = boundaries.load();
  std::this_thread::sleep_for(20ms);
  CHECK(boundaries.load() == writable);
  h.on->unwatch(id);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("an unwatched descriptor no longer wakes the host")
{
  pipe_pair        input;
  std::atomic<int> boundaries{0};
  hosted           h{idle_forever(), {}, {.boundary = [&](core::member_id) { ++boundaries; }}};
  auto const       id = h.on->watch(0, input.read_end, [] { return false; });
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  h.on->unwatch(id);
  h.on->unwatch(id);
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const before = boundaries.load();
  input.put();
  std::this_thread::sleep_for(20ms);
  CHECK(boundaries.load() == before);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a boundary hook throwing after a slice fails the goal or ends the free run with it")
{
  std::atomic<int> calls{0};
  auto const       after_first = [&calls](core::member_id) {
    if(++calls == 2)
    {
      throw test_failure{"after the slice"};
    }
  };
  hosted goal_host{
      alu(1'000'000),
      {.max_instructions = icount{10'000}, .wall_budget = long_wall},
      {.boundary = after_first}
  };
  CHECK_THROWS_AS(goal_host.run({.budget = icount{100'000}}).get(), test_failure);
  CHECK(goal_host.on->state(0) == core::host_state::parked);

  calls = 0;
  hosted free_host{
      alu(1'000'000),
      {.max_instructions = icount{10'000}, .wall_budget = long_wall},
      {.boundary = after_first}
  };
  free_host.start();
  REQUIRE(settles([&] {
    auto held = free_host.on->lock();
    return free_host.on->parked(held, 0);
  }));
  auto const end = free_host.on->halt(0);
  REQUIRE(end.has_value());
  require_error(std::get<std::exception_ptr>(*end), [] { CHECK_THROWS_AS(throw, test_failure); });
}

TEST_CASE("watched descriptors the host cannot poll still wake an idle free run, late")
{
  pipe_pair                   input;
  std::atomic<int>            boundaries{0};
  hosted                      h{idle_forever(), {}, {.boundary = [&](core::member_id) {
             ++boundaries;
             input.take();
                                }}};
  std::vector<core::watch_id> ids;
  for(int copy = 0; copy < 32; ++copy)
  {
    ids.push_back(h.on->watch(0, input.read_end, [] { return false; }));
  }
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  rlimit saved{};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved) == 0);
  rlimit lowered   = saved;
  lowered.rlim_cur = 16;
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &lowered) == 0);
  ids.push_back(h.on->watch(0, input.read_end, [] { return false; }));
  std::this_thread::sleep_for(30ms);
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto const before = boundaries.load();
  input.put();
  auto const woken = settles([&] { return boundaries.load() > before; }, 200ms);
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &saved) == 0);
  CHECK(woken);
  for(auto const id : ids)
  {
    h.on->unwatch(id);
  }
  CHECK_FALSE(h.on->halt(0).has_value());
}

void end_by_handler(hosted& h)
{
  auto made       = alu(1000);
  auto throw_once = std::make_shared<std::atomic<bool>>(true);
  h.hooks.push_back(
      made->add_intercept(sym("alu", "alu_done"), [throw_once](core::intercept_call const&) {
        if(throw_once->exchange(false))
        {
          throw test_failure{"held"};
        }
        return core::intercept_result::proceed();
      }));
  h.adopt(std::move(made));
}

auto parked_now(hosted const& h) -> bool
{
  auto held = h.on->lock();
  return h.on->parked(held, 0);
}

TEST_CASE("a waiter completed at creation by a held end keeps no predicate")
{
  hosted h;
  end_by_handler(h);
  h.start();
  REQUIRE(settles([&] { return parked_now(h); }));
  auto                     sentinel = std::make_shared<int>();
  std::weak_ptr<int> const watched  = sentinel;
  auto const               handle   = h.wait({.ready = [sentinel] { return false; }});
  sentinel.reset();
  CHECK(handle.future().done());
  CHECK(watched.expired());
  CHECK(h.on->halt(0).has_value());
}

TEST_CASE("a dropped waiter wakes an idle free run, which releases its predicate")
{
  std::atomic<int> boundaries{0};
  hosted h{idle_forever(), {}, {.boundary = [&boundaries](core::member_id) { ++boundaries; }}};
  h.start();
  REQUIRE(settles([&] { return h.on->state(0) == core::host_state::idle_wait; }));
  auto                     sentinel = std::make_shared<int>();
  std::weak_ptr<int> const watched  = sentinel;
  std::atomic<int>         checks{0};
  auto                     handle = h.wait({.ready = [sentinel, &checks] {
    ++checks;
    return false;
  }});
  sentinel.reset();
  REQUIRE(
      settles([&] { return checks.load() > 0 and h.on->state(0) == core::host_state::idle_wait; }));
  auto const before = checks.load();
  auto const sliced = boundaries.load();
  handle.drop();
  CHECK(settles([&] { return watched.expired(); }, 500ms));
  CHECK(h.on->state(0) == core::host_state::idle_wait);
  CHECK(checks.load() == before);
  CHECK(boundaries.load() == sliced);
  CHECK_FALSE(h.on->halt(0).has_value());
}

TEST_CASE("a predicate is released when the free run ends otherwise at a slice end")
{
  std::atomic<int> boundaries{0};
  hosted           h{
      alu(1'000'000),
      {.max_instructions = icount{10'000}, .wall_budget = long_wall},
      {.boundary = [&boundaries](core::member_id) {
        if(++boundaries == 4)
        {
          throw test_failure{"after the slice"};
        }
      }}
  };
  auto                     sentinel = std::make_shared<int>();
  std::weak_ptr<int> const watched  = sentinel;
  int                      calls    = 0;
  auto const               handle   = [&] {
    auto held = h.on->lock();
    h.on->start(held, 0);
    return h.on->wait(held, 0, {.ready = [sentinel, &calls]() -> bool {
                        ++calls;
                        return false;
                      }});
  }();
  sentinel.reset();
  CHECK_THROWS_AS(handle.future().get(), test_failure);
  REQUIRE(settles([&] { return parked_now(h); }));
  CHECK(calls == 1);
  CHECK(settles([&] { return watched.expired(); }, 500ms));
  auto const end = h.on->halt(0);
  REQUIRE(end.has_value());
  require_error(std::get<std::exception_ptr>(*end), [] { CHECK_THROWS_AS(throw, test_failure); });
}

TEST_CASE("halt after a free run ended by itself returns once the host released that turn")
{
  hosted h;
  end_by_handler(h);
  auto                             sentinel = std::make_shared<int>();
  std::weak_ptr<int> const         watched  = sentinel;
  std::atomic<bool>                stalled{false};
  std::atomic<bool>                resumed{false};
  core::host_future<popcorn::stop> pending;
  {
    auto held = h.on->lock();
    h.on->start(held, 0);
    pending = h.on->wait(held, 0, {.ready = [sentinel] { return false; }}).future();
    pending.on_done([&stalled, &resumed]() noexcept {
      stalled = true;
      std::this_thread::sleep_for(200ms);
      resumed = true;
    });
  }
  sentinel.reset();
  REQUIRE(settles([&] { return stalled.load(); }));
  auto const end = h.on->halt(0);
  CHECK(resumed);
  CHECK(watched.expired());
  REQUIRE(end.has_value());
  require_error(std::get<std::exception_ptr>(*end), [] { CHECK_THROWS_AS(throw, test_failure); });
}

TEST_CASE("a stop requested from another thread ends a free run with that stop")
{
  for(int round = 0; round < 20; ++round)
  {
    popcorn::testing::machine_fixture<stop_at_arch> f{m33(), "alu", core::machine_options{}};
    f.set("r0", 0);
    auto* const arch = f.module;
    hosted      h{std::move(f.target)};
    h.start();
    REQUIRE(settles([&] { return h.on->state(0) == core::host_state::running; }));
    arch->attached_services().request_stop(stop_reason::user, "from another thread");
    REQUIRE(settles([&] { return h.on->state(0) == core::host_state::parked; }));
    auto const end = h.on->halt(0);
    REQUIRE(end.has_value());
    auto const* const stopped = std::get_if<popcorn::stop>(&*end);
    REQUIRE(stopped != nullptr);
    CHECK(stopped->reason == stop_reason::user);
    CHECK(stopped->detail == "from another thread");
  }
}

TEST_CASE("a stop requested from another thread after a slice's last check stops the next slice")
{
  popcorn::testing::machine_fixture<stop_at_arch> f{m33(), "alu", core::machine_options{}};
  f.set("r0", 0);
  auto* const arch  = f.module;
  auto&       m     = *f.target;
  auto        armed = false;
  auto const  sink =
      m.add_trace_sink({core::trace_kind::block}, [&](std::span<core::trace_record const>) {
        if(std::exchange(armed, false))
        {
          std::thread{[arch] {
            arch->attached_services().request_stop(stop_reason::user, "late");
          }}.join();
        }
      });
  core::slice_request const bounded{.max_instructions = icount{100}, .wall_budget = long_wall};
  REQUIRE_FALSE(m.run_slice(bounded).stopped.has_value());
  armed            = true;
  auto const first = m.run_slice(bounded);
  CHECK_FALSE(armed);
  CHECK_FALSE(first.stopped.has_value());
  auto const second = m.run_slice(bounded);
  REQUIRE(second.stopped.has_value());
  CHECK(second.stopped->reason == stop_reason::user);
  CHECK(second.stopped->detail == "late");
  CHECK(second.executed == icount{0});
}

TEST_CASE("a wait that closes a cycle of host mutex holders is refused, the other one lands")
{
  hosted first{alu(0)};
  hosted second{alu(0)};
  first.on->name("first");
  second.on->name("second");
  std::latch   holding{1};
  std::latch   locked{1};
  std::latch   waiting{1};
  std::jthread other{[&] {
    auto held = first.on->lock();
    holding.count_down();
    locked.wait();
    auto const registered = second.on->register_wait();
    waiting.count_down();
    core::held_lock got;
    while(not got.owns_lock())
    {
      got = second.on->lock_for(10ms);
    }
  }};
  holding.wait();
  auto held = second.on->lock();
  locked.count_down();
  waiting.wait();
  try
  {
    std::ignore = first.on->register_wait();
    FAIL("the crossed wait was not refused");
  }
  catch(popcorn::machine_running const& refused)
  {
    std::string const said = refused.what();
    CHECK(said.find("first") != std::string::npos);
    CHECK(said.find("second") != std::string::npos);
  }
  held.unlock();
  other.join();
}

TEST_CASE("a goal releases its stop_when before its promise resolves")
{
  for(bool const failing : {false, true})
  {
    CAPTURE(failing);
    auto [member, unused]                      = ticking();
    auto                                 token = std::make_shared<int>(0);
    std::weak_ptr                        weak  = token;
    std::atomic<bool>                    armed{false};
    std::atomic<long>                    held_at_done{-1};
    hosted                               h{std::move(member)};
    core::host_future<core::goal_result> goal;
    {
      auto held = h.on->lock();
      goal      = h.on->run(held, 0, {.stop_when = [token = std::move(token), &armed, failing] {
                         if(armed.load() and failing)
                         {
                           throw std::runtime_error{"stop_when failed"};
                         }
                         return armed.load();
                            }});
      goal.on_done([&held_at_done, weak] noexcept { held_at_done = weak.use_count(); });
    }
    armed = true;
    if(failing)
    {
      CHECK_THROWS(std::ignore = goal.get());
    }
    else
    {
      CHECK(goal.get().stopped.reason == stop_reason::user);
    }
    REQUIRE(settles([&] { return held_at_done.load() >= 0; }));
    CHECK(held_at_done.load() == 0);
  }
}

TEST_CASE("a goal waiting for thread mode calls then_thread once, then runs on in its budget")
{
  for(bool const ready : {true, false})
  {
    CAPTURE(ready);
    auto [member, arch]  = ticking();
    arch->in_thread_mode = ready;
    hosted         h{std::move(member)};
    int            calls = 0;
    core::run_goal goal{.budget = icount{5'000}};
    goal.until_thread = true;
    goal.then_thread  = [&calls](core::machine&) { ++calls; };
    auto const result = h.run(std::move(goal)).get();
    CHECK(result.stopped.reason == stop_reason::budget);
    CHECK(result.executed.value >= 5'000);
    CHECK(calls == (ready ? 1 : 0));
  }
}

TEST_CASE("a then_thread that throws fails the goal and the member parks usable")
{
  auto [member, unused] = ticking();
  hosted         h{std::move(member)};
  core::run_goal goal{.budget = icount{5'000}};
  goal.until_thread = true;
  goal.then_thread  = [](core::machine&) { throw std::runtime_error{"then_thread failed"}; };
  CHECK_THROWS_WITH(std::ignore = h.run(std::move(goal)).get(), doctest::Contains("then_thread"));
  CHECK(h.run({.budget = icount{100}}).get().stopped.reason == stop_reason::budget);
}

namespace
{
class test_driver final : public core::member_driver
{
public:
  using planner = std::move_only_function<std::optional<
      core::slice_request>(test_driver&, core::machine&, core::member_driver::earliest_stamp)>;

  explicit test_driver(planner how) : how_{std::move(how)}
  {}

  auto plan(core::machine& target, earliest_stamp stamp)
      -> std::optional<core::slice_request> override
  {
    ++plans;
    if(aborted.load())
    {
      return std::nullopt;
    }
    return how_(*this, target, stamp);
  }

  void ran(core::machine& target, core::slice_result const& result) override
  {
    executed += result.executed.value;
    if(result.stopped)
    {
      ++stops;
    }
    if(on_ran)
    {
      on_ran(target, result);
    }
  }

  void failed(core::machine&, std::exception_ptr error) noexcept override
  {
    failures.push_back(std::move(error));
  }

  void abort() noexcept override
  {
    aborted.store(true);
    aborted.notify_all();
    gate.store(true);
    gate.notify_all();
  }

  [[nodiscard]] auto input_floor() const -> std::optional<vtime> override
  {
    return floor;
  }

  void block_once()
  {
    entered.store(true);
    entered.notify_all();
    gate.wait(false);
  }

  void release()
  {
    gate.store(true);
    gate.notify_all();
  }

  void wait_entered() const
  {
    entered.wait(false);
  }

  std::move_only_function<void(core::machine&, core::slice_result const&)> on_ran{};
  std::optional<vtime>                                                     floor{};
  std::atomic<bool>                                                        aborted{false};
  std::atomic<bool>                                                        entered{false};
  std::atomic<bool>                                                        gate{false};
  std::atomic<int>                                                         plans{0};
  std::uint64_t                                                            executed = 0;
  int                                                                      stops    = 0;
  std::vector<std::exception_ptr>                                          failures{};

private:
  planner how_;
};

auto slices_of(std::uint64_t instructions, int count) -> test_driver::planner
{
  return [instructions, count](
             test_driver& self, core::machine&,
             core::member_driver::earliest_stamp) -> std::optional<core::slice_request> {
    if(self.plans > count)
    {
      return std::nullopt;
    }
    return core::slice_request{
        .max_instructions = icount{instructions},
        .wall_budget      = long_wall,
    };
  };
}

auto driven(std::shared_ptr<test_driver> const& driver) -> core::run_goal
{
  return core::run_goal{.driver = driver};
}
}

TEST_CASE("a driver goal runs the slices its driver plans and yields when it plans none")
{
  auto       driver = std::make_shared<test_driver>(slices_of(997, 100));
  hosted     h{alu(0)};
  auto const got = h.run(driven(driver)).get();
  CHECK(got.yielded);
  CHECK(driver->plans == 101);
  CHECK(driver->stops == 0);
  CHECK(got.executed.value == driver->executed);
  CHECK(got.executed.value >= 99'700);
  CHECK(got.executed.value < 99'700 + 100 * 512);
  CHECK(h.on->state(0) == core::host_state::parked);
  auto const regs = core::access(*h.on, 0, alu_regs);

  hosted     plain{alu(0)};
  auto const reference = plain.run({.budget = got.executed}).get();
  CHECK(reference.stopped.reason == stop_reason::budget);
  CHECK(reference.executed == got.executed);
  CHECK(core::access(*plain.on, 0, alu_regs) == regs);
  std::weak_ptr<test_driver> const released = driver;
  driver.reset();
  CHECK(released.expired());
}

TEST_CASE(
    "land_host_input moves a sleeping member to its driver's floor, "
    "stopping at the next event or stamp")
{
  for(auto const leg : {0, 1, 2, 3, 4, 5})
  {
    CAPTURE(leg);
    popcorn::testing::machine_fixture<> f{m33(), "idle", core::machine_options{}};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    f.set("pc", sym("idle", "idle_forever"));
    auto* const module = f.module;
    auto const  start  = f.target->virtual_clock().time();
    auto const  until  = vtime{start.ps + 10'000'000'000};
    auto const  stamp  = vtime{start.ps + 500'000'000};
    auto        driver = std::make_shared<test_driver>(
        [until](test_driver& self, core::machine&, core::member_driver::earliest_stamp)
            -> std::optional<core::slice_request> {
          if(self.plans > 2)
          {
            return std::nullopt;
          }
          return core::slice_request{
              .wall_budget    = long_wall,
              .until_time     = until,
              .internal_stop  = true,
              .stop_quiescent = self.plans == 1};
        });
    driver->floor = vtime{start.ps + (leg == 2 ? 0 : 1'000'000'000)};
    std::optional<vtime>       after;
    std::optional<stop_reason> stopped;
    driver->on_ran = [&driver, &after,
                      &stopped](core::machine& target, core::slice_result const& result) {
      if(driver->plans == 2)
      {
        after   = target.virtual_clock().time();
        stopped = result.stopped ? std::optional{result.stopped->reason} : std::nullopt;
      }
    };
    std::optional<vtime>       before;
    std::optional<vtime>       landed;
    std::optional<std::size_t> dispatched;
    core::host*                on       = nullptr;
    auto const                 boundary = [&](core::member_id) {
      if(driver->plans != 2 or landed)
      {
        return;
      }
      auto& target = on->member_inline(0);
      before       = target.virtual_clock().time();
      if(leg == 1)
      {
        std::ignore = module->attached_events().schedule(
            icount{target.virtual_clock().now().value + 2'000}, 1, 1);
      }
      if(leg == 3)
      {
        target.interrupt();
      }
      if(leg == 4)
      {
        module->attached_services().request_stop(stop_reason::user, "pending");
      }
      core::land_host_input(target);
      landed     = target.virtual_clock().time();
      dispatched = module->event_log.size();
    };
    hosted                   h{std::move(f.target), {}, core::host_hooks{.boundary = boundary}};
    auto const               ran_at = std::make_shared<std::atomic<std::uint64_t>>(0);
    core::host_future<vtime> stamped;
    if(leg == 5)
    {
      auto const held = h.on->lock();
      stamped         = h.on->post(
          held, 0, [ran_at](core::machine& m) { ran_at->store(m.virtual_clock().time().ps); },
          stamp);
    }
    on = h.on.get();
    module->event_log.clear();
    CHECK(h.run(driven(driver)).get().yielded);
    REQUIRE(landed);
    CHECK(dispatched == 0);
    switch(leg)
    {
      case 0:
      case 3:
        CHECK(*landed == *driver->floor);
        break;
      case 1:
        CHECK(landed->ps == before->ps + 2'000 * ps_per_instruction);
        break;
      case 5:
        CHECK(*landed == stamp);
        CHECK(stamped.get() == stamp);
        CHECK(ran_at->load() == stamp.ps);
        break;
      default:
        CHECK(*landed == *before);
        break;
    }
    if(leg == 3)
    {
      CHECK(after == *driver->floor);
    }
    if(leg == 4)
    {
      CHECK(stopped == stop_reason::user);
    }
    CHECK(driver->failures.empty());
  }
}

TEST_CASE("a command that is host input lands a sleeping member, a bookkeeping command does not")
{
  for(auto const input : {false, true})
  {
    CAPTURE(input);
    popcorn::testing::machine_fixture<> f{m33(), "idle", core::machine_options{}};
    REQUIRE(f.run_to_stop().reason == stop_reason::user);
    f.set("pc", sym("idle", "idle_forever"));
    auto const start  = f.target->virtual_clock().time();
    auto const until  = vtime{start.ps + 10'000'000'000};
    auto       driver = std::make_shared<test_driver>(
        [until](test_driver& self, core::machine&, core::member_driver::earliest_stamp)
            -> std::optional<core::slice_request> {
          if(self.plans == 2)
          {
            self.block_once();
          }
          if(self.plans > 2)
          {
            return std::nullopt;
          }
          return core::slice_request{
              .wall_budget    = long_wall,
              .until_time     = until,
              .internal_stop  = true,
              .stop_quiescent = true};
        });
    driver->floor = vtime{start.ps + 1'000'000'000};
    hosted     h{std::move(f.target)};
    auto const goal = h.run(driven(driver));
    driver->wait_entered();
    auto const               ran_at = std::make_shared<std::atomic<std::uint64_t>>(0);
    core::host_future<vtime> posted;
    {
      auto const held = h.on->lock();
      posted          = h.on->post(
          held, 0, [ran_at](core::machine& m) { ran_at->store(m.virtual_clock().time().ps); },
          std::nullopt, input);
    }
    driver->release();
    std::ignore = posted.get();
    CHECK(goal.get().yielded);
    if(input)
    {
      CHECK(ran_at->load() == driver->floor->ps);
    }
    else
    {
      CHECK(ran_at->load() < driver->floor->ps);
    }
  }
}

TEST_CASE("a command posted while a driver blocks in plan runs at the next boundary")
{
  auto released = std::make_shared<std::atomic<bool>>(false);
  auto driver   = std::make_shared<test_driver>(
      [released](test_driver& self, core::machine&, core::member_driver::earliest_stamp)
          -> std::optional<core::slice_request> {
        if(self.plans == 1)
        {
          self.block_once();
          released->store(true);
        }
        if(self.plans > 3)
        {
          return std::nullopt;
        }
        return core::slice_request{.max_instructions = icount{1000}, .wall_budget = long_wall};
      });
  hosted     h{alu(0)};
  auto const goal = h.run(driven(driver));
  driver->wait_entered();
  auto       after   = std::make_shared<bool>(false);
  auto const command = h.post([released, after](core::machine&) { *after = released->load(); });
  CHECK_FALSE(command.wait_for(20ms));
  driver->release();
  std::ignore = command.get();
  CHECK(*after);
  CHECK(goal.get().yielded);
}

TEST_CASE("a stamp posted while a driver blocks in plan bounds the slice planned after the wait")
{
  for(auto const at : {std::uint64_t{50'003}, std::uint64_t{1'000'003}})
  {
    CAPTURE(at);
    auto const t       = at_instruction(at);
    auto       seen    = std::make_shared<std::optional<vtime>>();
    auto       seen_in = std::make_shared<int>(0);
    auto       driver  = std::make_shared<test_driver>(
        [seen, seen_in](
            test_driver& self, core::machine& m,
            core::member_driver::earliest_stamp earliest) -> std::optional<core::slice_request> {
          if(self.plans == 1)
          {
            self.block_once();
          }
          auto const stamp = earliest();
          if(stamp and not *seen)
          {
            *seen    = stamp;
            *seen_in = self.plans;
          }
          if(m.virtual_clock().now().value > 2'000'000)
          {
            return std::nullopt;
          }
          core::slice_request request{
              .max_instructions = icount{100'000},
              .wall_budget      = long_wall,
          };
          if(stamp)
          {
            request.until_time    = stamp;
            request.internal_stop = true;
          }
          return request;
        });
    hosted     h{alu(0)};
    auto const goal = h.run(driven(driver));
    driver->wait_entered();
    auto       landed = std::make_shared<vtime>();
    auto const stamp =
        h.post([landed](core::machine& m) { *landed = m.virtual_clock().time(); }, t);
    driver->release();
    CHECK(goal.get().yielded);
    REQUIRE(seen->has_value());
    CHECK(**seen == t);
    CHECK(*seen_in == 1);
    CHECK(stamp.get() == *landed);
    CHECK(*landed >= t);
    CHECK(landed->ps < t.ps + 512 * ps_per_instruction);
    CHECK(driver->stops == 0);
  }
}

TEST_CASE("a stamp posted after a driver read the earliest stamp lands where an earlier post does")
{
  auto const t           = at_instruction(50'003);
  auto const landing_for = [t](bool read_before_post) {
    auto driver = std::make_shared<test_driver>(
        [read_before_post](
            test_driver& self, core::machine& m,
            core::member_driver::earliest_stamp earliest) -> std::optional<core::slice_request> {
          std::optional<vtime> stamp;
          if(self.plans == 1 and read_before_post)
          {
            stamp = earliest();
            self.block_once();
          }
          else
          {
            if(self.plans == 1)
            {
              self.block_once();
            }
            stamp = earliest();
          }
          if(m.virtual_clock().now().value > 200'000)
          {
            return std::nullopt;
          }
          core::slice_request request{
              .max_instructions = icount{100'000},
              .wall_budget      = long_wall,
          };
          if(stamp)
          {
            request.until_time    = stamp;
            request.internal_stop = true;
          }
          return request;
        });
    hosted     h{alu(0)};
    auto const goal = h.run(driven(driver));
    driver->wait_entered();
    auto       landed = std::make_shared<vtime>();
    auto const stamp =
        h.post([landed](core::machine& m) { *landed = m.virtual_clock().time(); }, t);
    driver->release();
    CHECK(goal.get().yielded);
    CHECK(stamp.get() == *landed);
    CHECK(driver->stops == 0);
    return *landed;
  };
  auto const early = landing_for(false);
  auto const late  = landing_for(true);
  CHECK(early >= t);
  CHECK(early.ps < t.ps + 512 * ps_per_instruction);
  CHECK(late == early);
}

TEST_CASE("close aborts a driver blocked in plan and returns")
{
  auto driver = std::make_shared<test_driver>(
      [](test_driver& self, core::machine&,
         core::member_driver::earliest_stamp) -> std::optional<core::slice_request> {
        self.block_once();
        return core::slice_request{.max_instructions = icount{1000}, .wall_budget = long_wall};
      });
  hosted     h{alu(0)};
  auto const goal = h.run(driven(driver));
  driver->wait_entered();
  auto const start = std::chrono::steady_clock::now();
  CHECK(h.on->close_for(5s));
  CHECK(std::chrono::steady_clock::now() - start < 5s);
  CHECK(driver->aborted);
  REQUIRE(goal.wait_for(5s));
  auto const yielded_or_closed = [&goal] {
    try
    {
      return goal.get().yielded;
    }
    catch(core::machine_closed const&)
    {
      return true;
    }
  };
  CHECK(yielded_or_closed());
}

TEST_CASE("destroying a host on another thread aborts a driver blocked in plan")
{
  auto driver = std::make_shared<test_driver>(
      [](test_driver& self, core::machine&,
         core::member_driver::earliest_stamp) -> std::optional<core::slice_request> {
        self.block_once();
        return core::slice_request{.max_instructions = icount{1000}, .wall_budget = long_wall};
      });
  auto       h    = std::make_shared<hosted>(alu(0));
  auto const goal = h->run(driven(driver));
  driver->wait_entered();
  auto         gone = std::make_shared<std::atomic<bool>>(false);
  std::jthread destroying{[h = std::move(h), gone] mutable {
    h.reset();
    gone->store(true);
  }};
  CHECK(settles([&] { return gone->load(); }));
  CHECK(driver->aborted);
}

TEST_CASE("a linked member refuses plain runs and free runs and stays reachable parked")
{
  hosted h{alu(1000)};
  {
    auto held = h.on->lock();
    h.on->link(held, 0, true);
    CHECK_THROWS_AS(
        std::ignore = h.on->run(held, 0, {.budget = icount{10}}), popcorn::machine_busy);
    CHECK_THROWS_AS(h.on->start(held, 0), popcorn::machine_busy);
  }
  CHECK(h.reg("r0") == 1000);
  auto const posted = h.post([](core::machine& m) { m.regs().write(*m.regs().find("r1"), 7); });
  CHECK(posted.done());
  CHECK(h.reg("r1") == 7);
  auto const driver = std::make_shared<test_driver>(slices_of(100, 2));
  CHECK(h.run(driven(driver)).get().yielded);
  {
    auto held = h.on->lock();
    h.on->link(held, 0, false);
  }
  CHECK(h.run({.budget = icount{10}}).get().stopped.reason == stop_reason::budget);
}

TEST_CASE("link refuses a member that runs a free run or a goal")
{
  hosted h{alu(0)};
  h.start();
  {
    auto held = h.on->lock();
    CHECK_THROWS_AS(h.on->link(held, 0, true), popcorn::machine_busy);
    h.on->link(held, 0, false);
  }
  CHECK_FALSE(h.on->halt(0).has_value());
  auto const goal = h.run({.until = sym("alu", "alu_done")});
  {
    auto held = h.on->lock();
    CHECK_THROWS_AS(h.on->link(held, 0, true), popcorn::machine_busy);
  }
  h.on->cancel(0);
  {
    auto held = h.on->lock();
    h.on->link(held, 0, true);
  }
}

TEST_CASE("cancel and halt refuse a member that runs a driver goal")
{
  auto driver = std::make_shared<test_driver>(
      [](test_driver& self, core::machine&,
         core::member_driver::earliest_stamp) -> std::optional<core::slice_request> {
        if(self.plans == 1)
        {
          self.block_once();
        }
        return std::nullopt;
      });
  hosted     h{alu(0)};
  auto const goal = h.run(driven(driver));
  driver->wait_entered();
  CHECK_THROWS_AS(h.on->cancel(0), popcorn::machine_busy);
  CHECK_THROWS_AS(h.on->halt(0), popcorn::machine_busy);
  CHECK_THROWS_AS(std::ignore = h.on->request_cancel(0), popcorn::machine_busy);
  CHECK_THROWS_AS(std::ignore = h.on->request_halt(0), popcorn::machine_busy);
  driver->release();
  CHECK(goal.get().yielded);
}

TEST_CASE("a throw from plan, the slice or ran goes to failed and the driver goal goes on")
{
  for(auto const where : {"plan", "slice", "ran"})
  {
    CAPTURE(where);
    std::string_view const at{where};
    auto                   driver = std::make_shared<test_driver>(
        [at](test_driver& self, core::machine&, core::member_driver::earliest_stamp)
            -> std::optional<core::slice_request> {
          if(not self.failures.empty())
          {
            return std::nullopt;
          }
          if(at == "plan" and self.plans == 2)
          {
            throw test_failure("plan");
          }
          core::slice_request request{.max_instructions = icount{1000}, .wall_budget = long_wall};
          if(at == "slice")
          {
            request.stop_when = []() -> bool { throw test_failure("slice"); };
          }
          return request;
        });
    if(at == "ran")
    {
      driver->on_ran = [](core::machine&, core::slice_result const&) { throw test_failure("ran"); };
    }
    hosted     h{alu(0)};
    auto const goal = h.run(driven(driver));
    auto const done = goal.get();
    CHECK(done.yielded);
    REQUIRE(driver->failures.size() == 1);
    CHECK_THROWS_WITH_AS(std::rethrow_exception(driver->failures[0]), where, test_failure);
    CHECK(h.on->state(0) == core::host_state::parked);
    CHECK(h.run({.budget = icount{10}}).get().stopped.reason == stop_reason::budget);
  }
}

TEST_CASE("a future is the sole owner of its state once the producer and every copy are gone")
{
  auto producer = std::make_unique<core::detail::host_promise<int>>();
  auto future   = producer->future();
  CHECK_FALSE(future.sole_owner());
  producer->set(3);
  CHECK_FALSE(future.sole_owner());
  {
    auto const copy = future;
    producer.reset();
    CHECK_FALSE(future.sole_owner());
    CHECK_FALSE(copy.sole_owner());
  }
  CHECK(future.sole_owner());
  CHECK(future.get() == 3);
  CHECK_FALSE(core::host_future<int>{}.sole_owner());
}

namespace
{
using wall_time                 = core::wall_pacer::time_point;
constexpr auto         pace_s   = std::chrono::milliseconds{10};
constexpr std::int64_t slice_ps = 10'000'000'000;
constexpr auto         block_ps = std::uint64_t{64} * ps_per_instruction;

auto wall_at(std::chrono::nanoseconds since) -> wall_time
{
  return wall_time{std::chrono::seconds{1'000}} + since;
}

struct fake_wall
{
  std::atomic<std::int64_t> ns{wall_at({}).time_since_epoch().count()};
  std::atomic<int>          reads{0};

  auto hook() -> std::move_only_function<wall_time()>
  {
    return [this] {
      reads.fetch_add(1);
      return wall_time{std::chrono::nanoseconds{ns.load()}};
    };
  }

  void advance(std::chrono::nanoseconds by)
  {
    ns.fetch_add(by.count());
  }
};

auto board_of(hosted const& h) -> vtime
{
  vtime seen{};
  std::ignore = h.post([&seen](core::machine& m) { seen = m.virtual_clock().board_time(); }).get();
  return seen;
}

auto parked_board(hosted const& h) -> vtime
{
  return core::access(*h.on, 0, [](core::machine& m) { return m.virtual_clock().board_time(); });
}

auto stop_records(hosted const& h) -> std::ptrdiff_t
{
  return core::access(*h.on, 0, [](core::machine& m) {
    return std::ranges::count(
        m.trace().records(), core::trace_kind::stop, &core::trace_record::kind);
  });
}

auto pacing_waits(hosted const& h) -> bool
{
  return settles([&] { return h.on->state(0) == core::host_state::pace_wait; });
}

auto idle_ticking() -> std::unique_ptr<core::machine>
{
  popcorn::testing::machine_fixture<ticking_arch> f{m33(), "idle", core::machine_options{}};
  REQUIRE(f.run_to_stop().reason == stop_reason::user);
  f.set("pc", sym("idle", "idle_forever"));
  std::ignore = f.module->attached_events().schedule(
      icount{f.module->attached_clock().now().value + ticking_arch::period},
      ticking_arch::tick_event, 0);
  return std::move(f.target);
}

struct paced_rig
{
  fake_wall                  wall{};
  std::atomic<std::uint64_t> boundaries{0};
  hosted                     h{};

  explicit paced_rig(std::unique_ptr<core::machine> member)
  {
    h.adopt(
        std::move(member), {},
        {.boundary = [this](core::member_id) { ++boundaries; }, .wall_now = wall.hook()});
  }
};
}

TEST_CASE("a pacer's first plan anchors and sleeps one slice")
{
  core::wall_pacer pacer{{}};
  auto const       decided = pacer.plan(wall_at({}), 5'000, false);
  CHECK_FALSE(decided.run_to_ps.has_value());
  CHECK(decided.wake_at == wall_at(pace_s));
  CHECK(pacer.anchored());
}

TEST_CASE("a pacer runs to the wall position once a slice of wall time passed")
{
  core::wall_pacer pacer{{}};
  std::ignore        = pacer.plan(wall_at({}), 5'000, false);
  auto const decided = pacer.plan(wall_at(pace_s), 5'000, false);
  REQUIRE(decided.run_to_ps.has_value());
  CHECK(*decided.run_to_ps == 5'000 + slice_ps);
}

TEST_CASE("a pacer drops the lag beyond one slice")
{
  core::wall_pacer pacer{{}};
  std::ignore        = pacer.plan(wall_at({}), 5'000, false);
  auto const decided = pacer.plan(wall_at(3 * pace_s), 5'000, false);
  REQUIRE(decided.run_to_ps.has_value());
  CHECK(*decided.run_to_ps == 5'000 + slice_ps);
  CHECK(pacer.allowed(wall_at(3 * pace_s)) == 5'000 + slice_ps);
  core::wall_pacer other{{}};
  other.anchor(wall_at({}), 0);
  CHECK(other.drop_debt(wall_at(3 * pace_s), 0) == 2 * slice_ps);
  CHECK(other.drop_debt(wall_at(3 * pace_s), 0) == 0);
}

TEST_CASE("a woken pacer runs to the wall position at once and sleeps when it stands there")
{
  core::wall_pacer pacer{{}};
  std::ignore     = pacer.plan(wall_at({}), 0, false);
  auto const half = pacer.plan(wall_at(pace_s / 2), 0, true);
  REQUIRE(half.run_to_ps.has_value());
  CHECK(*half.run_to_ps == slice_ps / 2);
  auto const level = pacer.plan(wall_at(pace_s / 2), slice_ps / 2, true);
  CHECK_FALSE(level.run_to_ps.has_value());
  CHECK(level.wake_at == wall_at(pace_s + pace_s / 2));
  auto const asleep = pacer.plan(wall_at(pace_s / 2), 0, false);
  CHECK_FALSE(asleep.run_to_ps.has_value());
}

TEST_CASE("a pacer re-anchors at a position below the last one")
{
  core::wall_pacer pacer{{}};
  std::ignore        = pacer.plan(wall_at({}), 1'000'000, false);
  auto const decided = pacer.plan(wall_at(5 * pace_s), 500, false);
  CHECK_FALSE(decided.run_to_ps.has_value());
  CHECK(decided.wake_at == wall_at(6 * pace_s));
}

TEST_CASE("a pacer past the wall position sleeps until the wall reaches a slice past it")
{
  core::wall_pacer pacer{{}};
  std::ignore            = pacer.plan(wall_at({}), 0, false);
  constexpr auto over    = std::int64_t{3'000'000};
  auto const     decided = pacer.plan(wall_at(pace_s), slice_ps + over, true);
  CHECK_FALSE(decided.run_to_ps.has_value());
  CHECK(decided.wake_at == wall_at(2 * pace_s + std::chrono::nanoseconds{over / 1'000}));
}

TEST_CASE("a pacer's wall instant rounds up to the next nanosecond")
{
  core::wall_pacer pacer{{}};
  pacer.anchor(wall_at({}), 0);
  CHECK(pacer.at(slice_ps + 1) == wall_at(pace_s + std::chrono::nanoseconds{1}));
  CHECK(pacer.at(slice_ps + 999) == wall_at(pace_s + std::chrono::nanoseconds{1}));
  CHECK(pacer.at(slice_ps) == wall_at(pace_s));
  CHECK(pacer.at(-1) == wall_at({}));
  CHECK(pacer.at(-1'001) == wall_at(-std::chrono::nanoseconds{1}));
  core::wall_pacer odd{{}};
  std::ignore        = odd.plan(wall_at({}), 1, false);
  auto const decided = odd.plan(wall_at({}), slice_ps / 2 + 1, true);
  REQUIRE_FALSE(decided.run_to_ps.has_value());
  CHECK(decided.wake_at >= wall_at(pace_s + pace_s / 2));
  CHECK(odd.allowed(decided.wake_at) >= slice_ps / 2 + 1 + slice_ps);
}

TEST_CASE("a pacer saturates near the bounds of its picosecond positions")
{
  constexpr auto   most = std::numeric_limits<std::int64_t>::max();
  core::wall_pacer pacer{{}};
  std::ignore      = pacer.plan(wall_at({}), 0, false);
  auto const later = wall_at(std::chrono::hours{24 * 200});
  CHECK(pacer.allowed(later) == most);
  auto const decided = pacer.plan(later, 0, false);
  REQUIRE(decided.run_to_ps.has_value());
  CHECK(*decided.run_to_ps == slice_ps);
  core::wall_pacer high{{}};
  std::ignore      = high.plan(wall_at({}), most - 5, false);
  auto const again = high.plan(wall_at(2 * pace_s), most - 5, false);
  CHECK_FALSE(again.run_to_ps.has_value());
  CHECK(high.allowed(wall_at(2 * pace_s)) == most);
  CHECK(again.wake_at == wall_at(std::chrono::nanoseconds{1}));
  core::wall_pacer wide{{.slice = std::chrono::nanoseconds::max()}};
  CHECK(wide.slice_ps() == most);
}

TEST_CASE("a paced free run with a frozen wall clock stays within one slice of its start")
{
  paced_rig  rig{idle_ticking()};
  auto const start = parked_board(rig.h);
  rig.h.start(core::pacing{});
  REQUIRE(pacing_waits(rig.h));
  std::this_thread::sleep_for(50ms);
  CHECK(rig.h.on->state(0) == core::host_state::pace_wait);
  auto const reached = board_of(rig.h);
  CHECK(reached.ps <= start.ps + slice_ps);
  CHECK_FALSE(rig.h.on->halt(0).has_value());
}

TEST_CASE("an unpaced free run with a frozen wall clock runs past one slice")
{
  paced_rig  rig{idle_ticking()};
  auto const start = parked_board(rig.h);
  rig.h.start();
  CHECK(settles([&] { return board_of(rig.h).ps > start.ps + 2 * slice_ps; }));
  CHECK_FALSE(rig.h.on->halt(0).has_value());
}

TEST_CASE("a paced free run follows the wall clock half a slice at a time and never leads it")
{
  for(auto const busy : {false, true})
  {
    CAPTURE(busy);
    paced_rig  rig{busy ? alu(0) : idle_ticking()};
    auto const start        = parked_board(rig.h);
    auto const stops_before = stop_records(rig.h);
    rig.h.start(core::pacing{});
    REQUIRE(pacing_waits(rig.h));
    for(std::uint64_t k = 1; k <= 8; ++k)
    {
      CAPTURE(k);
      rig.wall.advance(pace_s / 2);
      rig.h.on->wake(0);
      auto const due = start.ps + k * static_cast<std::uint64_t>(slice_ps / 2);
      REQUIRE(settles([&] { return board_of(rig.h).ps >= due; }));
      REQUIRE(pacing_waits(rig.h));
      CHECK(board_of(rig.h).ps <= due + block_ps);
    }
    CHECK_FALSE(rig.h.on->halt(0).has_value());
    CHECK(stop_records(rig.h) == stops_before);
  }
}

TEST_CASE("a paced free run drops the wall time it lags by beyond one slice")
{
  paced_rig rig{idle_ticking()};
  rig.h.start(core::pacing{});
  REQUIRE(pacing_waits(rig.h));
  auto const before = board_of(rig.h);
  rig.wall.advance(10 * pace_s);
  rig.h.on->wake(0);
  REQUIRE(settles([&] { return board_of(rig.h).ps >= before.ps + slice_ps; }));
  REQUIRE(pacing_waits(rig.h));
  std::this_thread::sleep_for(20ms);
  CHECK(board_of(rig.h).ps <= before.ps + slice_ps + block_ps);
  CHECK_FALSE(rig.h.on->halt(0).has_value());
}

TEST_CASE("a paced free run with nothing due follows the wall clock, unpaced it idles")
{
  {
    paced_rig  rig{idle_forever()};
    auto const start = parked_board(rig.h);
    rig.h.start(core::pacing{});
    REQUIRE(pacing_waits(rig.h));
    for(std::uint64_t k = 1; k <= 3; ++k)
    {
      rig.wall.advance(pace_s);
      auto const due = start.ps + k * static_cast<std::uint64_t>(slice_ps);
      REQUIRE(settles([&] { return board_of(rig.h).ps >= due; }));
      CHECK(board_of(rig.h).ps <= due + block_ps);
    }
    CHECK_FALSE(rig.h.on->halt(0).has_value());
  }
  {
    paced_rig rig{idle_forever()};
    rig.h.start();
    REQUIRE(settles([&] { return rig.h.on->state(0) == core::host_state::idle_wait; }));
    auto const idle = board_of(rig.h);
    rig.wall.advance(10 * pace_s);
    REQUIRE(settles([&] { return rig.h.on->state(0) == core::host_state::idle_wait; }));
    CHECK(board_of(rig.h) == idle);
    CHECK_FALSE(rig.h.on->halt(0).has_value());
  }
}

namespace
{
auto resets_of(hosted const& h) -> std::uint64_t
{
  std::uint64_t seen = 0;
  std::ignore        = h.post([&seen](core::machine& m) { seen = m.resets(); }).get();
  return seen;
}

void paced_across_reset(std::unique_ptr<core::machine> member)
{
  paced_rig  rig{std::move(member)};
  auto const before = core::access(*rig.h.on, 0, [](core::machine& m) { return m.resets(); });
  auto const start  = parked_board(rig.h);
  rig.h.start(core::pacing{});
  REQUIRE(pacing_waits(rig.h));
  rig.wall.advance(pace_s);
  rig.h.on->wake(0);
  REQUIRE(settles([&] { return resets_of(rig.h) > before; }));
  REQUIRE(pacing_waits(rig.h));
  std::this_thread::sleep_for(50ms);
  CHECK(board_of(rig.h).ps <= start.ps + slice_ps + block_ps);
  CHECK_FALSE(rig.h.on->halt(0).has_value());
}

auto resetting() -> core::machine_options
{
  return core::machine_options{.on_reset_request = core::reset_request_policy::reset_and_continue};
}
}

TEST_CASE("a paced free run ends its slice at a reset an event requests and stays behind the wall")
{
  popcorn::testing::machine_fixture<resetting_arch> f{m33(), "alu", resetting()};
  f.set("r0", 0);
  std::ignore = f.module->attached_events().schedule(
      icount{static_cast<std::uint64_t>(slice_ps) * 4 / 5 / ps_per_instruction},
      resetting_arch::reset_event, 0);
  paced_across_reset(std::move(f.target));
}

TEST_CASE("a paced free run ends its slice at a reset a firmware store requests and stays behind")
{
  popcorn::testing::machine_fixture<> f{m33(), "alu", resetting()};
  f.set("r0", 0);
  auto const ran = f.run({
      .max_instructions = icount{100'000'000},
      .wall_budget      = long_wall,
      .until_time       = vtime{4 * static_cast<std::uint64_t>(slice_ps)},
  });
  REQUIRE(ran.stopped.has_value());
  REQUIRE(ran.stopped->reason == stop_reason::time);
  f.set("pc", sym("alu", "store_body"));
  f.set("r0", 1'000);
  f.set("r1", popcorn::testing::test_arch::reset_key);
  f.set("r2", popcorn::testing::test_arch::system_base + popcorn::testing::test_arch::reset_offset);
  paced_across_reset(std::move(f.target));
}

TEST_CASE("a paced member waiting for the wall clock serves a read and halts at once")
{
  paced_rig  rig{idle_ticking()};
  auto const start = parked_board(rig.h);
  rig.h.start(core::pacing{});
  REQUIRE(pacing_waits(rig.h));
  vtime      read{};
  auto const served =
      rig.h.post([&read](core::machine& m) { read = m.virtual_clock().board_time(); });
  CHECK(served.wait_for(5s));
  CHECK(read == start);
  REQUIRE(pacing_waits(rig.h));
  CHECK_FALSE(rig.h.on->halt(0).has_value());
  CHECK(rig.h.on->state(0) == core::host_state::parked);
}

TEST_CASE("an unpaced free run never waits for the wall clock")
{
  for(auto const busy : {false, true})
  {
    CAPTURE(busy);
    paced_rig rig{busy ? alu(0) : idle_ticking()};
    rig.h.start();
    auto paced = false;
    for(int read = 0; read < 2'000; ++read)
    {
      paced = paced or rig.h.on->state(0) == core::host_state::pace_wait;
      std::this_thread::sleep_for(10us);
    }
    CHECK_FALSE(paced);
    CHECK_FALSE(rig.h.on->halt(0).has_value());
  }
}

namespace
{
std::atomic<int> signals_taken{0};

extern "C" void count_signal(int)
{
  signals_taken.fetch_add(1, std::memory_order_relaxed);
}

struct signal_source
{
  struct sigaction  saved{};
  std::atomic<bool> firing{true};
  std::thread       source{};

  signal_source()
  {
    struct sigaction taken{};
    taken.sa_handler = count_signal;
    ::sigemptyset(&taken.sa_mask);
    REQUIRE(::sigaction(SIGUSR2, &taken, &saved) == 0);
  }

  signal_source(signal_source const&)                    = delete;
  auto operator=(signal_source const&) -> signal_source& = delete;

  void fire(pthread_t target)
  {
    source = std::thread{[this, target] {
      while(firing.load())
      {
        ::pthread_kill(target, SIGUSR2);
        std::this_thread::sleep_for(1ms);
      }
    }};
  }

  void stop()
  {
    firing.store(false);
    if(source.joinable())
    {
      source.join();
    }
  }

  ~signal_source()
  {
    stop();
    ::sigaction(SIGUSR2, &saved, nullptr);
  }
};
}

TEST_CASE("a paced member woken by its wall instant leaves its wait under a steady signal source")
{
  std::atomic<pthread_t>     host_thread{};
  fake_wall                  wall{};
  std::atomic<std::uint64_t> boundaries{0};
  hosted                     h;
  h.adopt(
      idle_forever(), {},
      {.thread_started = [&host_thread] { host_thread = pthread_self(); },
       .boundary       = [&boundaries](core::member_id) { ++boundaries; },
       .wall_now       = wall.hook()});
  signal_source signals;
  h.start(core::pacing{});
  REQUIRE(pacing_waits(h));
  signals.fire(host_thread.load());
  REQUIRE(settles([] { return signals_taken.load() > 20; }));
  auto const before = boundaries.load();
  wall.advance(pace_s + pace_s / 10);
  auto const left = settles([&] { return boundaries.load() > before; });
  signals.stop();
  CHECK(left);
  CHECK_FALSE(h.on->halt(0).has_value());
}

namespace
{
struct stamped_outcome
{
  std::vector<std::tuple<std::uint64_t, std::uint64_t, std::uint32_t>> stamps{};
  std::vector<core::trace_record>                                      ring{};
  std::vector<core::trace_record>                                      sunk{};
  std::uint64_t                                                        counter_at_end{};

  friend auto operator==(stamped_outcome const&, stamped_outcome const&) -> bool = default;
};

auto stamped_run(std::optional<std::chrono::nanoseconds> step) -> stamped_outcome
{
  constexpr std::uint64_t first = 1'000;
  constexpr std::uint64_t every = 37'003;
  constexpr int           count = 12;
  paced_rig               rig{idle_ticking()};
  auto                    outcome = std::make_shared<stamped_outcome>();
  auto                    sunk    = std::make_shared<std::vector<core::trace_record>>();
  auto const              origin =
      core::access(*rig.h.on, 0, [](core::machine& m) { return m.virtual_clock().time(); });
  auto const sink = core::access(*rig.h.on, 0, [&sunk](core::machine& m) {
    return m.add_trace_sink(
        core::trace_kinds::all(),
        [sunk](std::span<core::trace_record const> records) { sunk->append_range(records); });
  });
  std::vector<core::host_future<vtime>> posted;
  for(int k = 0; k < count; ++k)
  {
    auto const at =
        vtime{origin.ps + (first + every * static_cast<std::uint64_t>(k)) * ps_per_instruction};
    posted.push_back(rig.h.post(
        [outcome, k](core::machine& m) {
          auto const counter = *m.mem().read(ticking_arch::counter_at, 4);
          outcome->stamps.emplace_back(
              m.virtual_clock().time().ps, counter, static_cast<std::uint32_t>(k));
          std::ignore = m.mem().write(ticking_arch::counter_at + 4, 4, counter * 3 + 1);
        },
        at));
  }
  auto const end   = vtime{origin.ps + (first + every * count) * ps_per_instruction};
  auto const ended = rig.h.post(
      [outcome, sunk](core::machine& m) {
        outcome->counter_at_end = *m.mem().read(ticking_arch::counter_at + 4, 4);
        outcome->ring           = m.trace().records();
        outcome->sunk           = *sunk;
      },
      end);
  rig.h.start(step ? std::optional{core::pacing{}} : std::nullopt);
  if(step)
  {
    for(int turn = 0; turn < 100'000 and not ended.done(); ++turn)
    {
      rig.wall.advance(*step);
      rig.h.on->wake(0);
      std::ignore = settles(
          [&] { return ended.done() or rig.h.on->state(0) == core::host_state::pace_wait; });
    }
  }
  std::ignore = ended.get();
  for(auto const& stamp : posted)
  {
    std::ignore = stamp.get();
  }
  CHECK_FALSE(rig.h.on->halt(0).has_value());
  return *outcome;
}
}

TEST_CASE("a paced free run gives the stamped outputs of an unpaced one on any wall schedule")
{
  auto const unpaced = stamped_run(std::nullopt);
  auto const thirds  = stamped_run(pace_s / 3);
  auto const doubles = stamped_run(2 * pace_s);
  REQUIRE(unpaced.stamps.size() == 12);
  CHECK(unpaced.counter_at_end != 0);
  CHECK_FALSE(unpaced.sunk.empty());
  auto const stops = [](std::vector<core::trace_record> const& records) {
    return std::ranges::count(records, core::trace_kind::stop, &core::trace_record::kind);
  };
  CHECK(stops(thirds.ring) == stops(unpaced.ring));
  CHECK(stops(doubles.ring) == stops(unpaced.ring));
  CHECK(thirds.stamps == unpaced.stamps);
  CHECK(doubles.stamps == unpaced.stamps);
  CHECK(thirds.counter_at_end == unpaced.counter_at_end);
  CHECK(doubles.counter_at_end == unpaced.counter_at_end);
  CHECK(thirds.ring == unpaced.ring);
  CHECK(doubles.ring == unpaced.ring);
  CHECK(thirds.sunk == unpaced.sunk);
  CHECK(doubles.sunk == unpaced.sunk);
}

TEST_CASE("a goal's stop predicate holding from a reset on is asked at the next ask after it")
{
  for(auto const wall : {std::chrono::nanoseconds{1ms}, std::chrono::nanoseconds{long_wall}})
  {
    CAPTURE(wall.count());
    popcorn::testing::machine_fixture<resetting_arch> f{
        m33(), "alu",
        core::machine_options{.on_reset_request = core::reset_request_policy::reset_and_continue}};
    f.set("r0", 0);
    std::ignore =
        f.module->attached_events().schedule(icount{200'000}, resetting_arch::reset_event, 0);
    auto const  before = f.target->resets();
    auto* const target = f.target.get();
    hosted      h{std::move(f.target), {.wall_budget = wall}};
    auto const  got = h.run({
                                .until_time = at_instruction(50'000'000),
                                .stop_when = [target, before] { return target->resets() > before; },
                            })
                          .get();
    CHECK(got.stopped.reason == stop_reason::user);
    CHECK(got.stopped.resets == before + 1);
    CHECK(got.stopped.instructions == icount{799'998});
  }
}

namespace
{
struct waiter_outcome
{
  stop_reason    reason{};
  vtime          time{};
  vtime          deadline{};
  address        pc{};
  std::string    symbol{};
  std::uint32_t  offset{};
  std::ptrdiff_t time_records{};
};

auto time_stop_records(hosted const& h) -> std::ptrdiff_t
{
  return core::access(*h.on, 0, [](core::machine& m) {
    return std::ranges::count_if(m.trace().records(), [](core::trace_record const& record) {
      return record.kind == core::trace_kind::stop
         and record.aux == static_cast<std::uint16_t>(std::to_underlying(stop_reason::time));
    });
  });
}

auto waited(std::optional<std::chrono::nanoseconds> advance) -> waiter_outcome
{
  paced_rig  rig{idle_forever()};
  auto const before = time_stop_records(rig.h);
  rig.h.start(advance ? std::optional{core::pacing{}} : std::nullopt);
  if(advance)
  {
    REQUIRE(pacing_waits(rig.h));
  }
  auto const waiting = rig.h.wait({.after = vtime{static_cast<std::uint64_t>(slice_ps / 2)}});
  if(advance)
  {
    rig.wall.advance(*advance);
    rig.h.on->wake(0);
  }
  auto const ended = waiting.future().get();
  CHECK_FALSE(rig.h.on->halt(0).has_value());
  REQUIRE(waiting.deadline().has_value());
  return {
      .reason       = ended.reason,
      .time         = ended.time,
      .deadline     = *waiting.deadline(),
      .pc           = ended.where.pc,
      .symbol       = std::string{ended.where.symbol},
      .offset       = ended.where.offset,
      .time_records = time_stop_records(rig.h) - before,
  };
}
}

TEST_CASE("a paced waiter's deadline at or before the wall position stops as it does unpaced")
{
  auto const unpaced = waited(std::nullopt);
  REQUIRE(unpaced.reason == stop_reason::time);
  CHECK(unpaced.time_records == 1);
  CHECK_FALSE(unpaced.symbol.empty());
  for(auto const advance : {std::chrono::nanoseconds{pace_s}, std::chrono::nanoseconds{pace_s / 2}})
  {
    CAPTURE(advance.count());
    auto const paced = waited(advance);
    CHECK(paced.reason == stop_reason::time);
    CHECK(paced.time >= paced.deadline);
    CHECK(paced.time.ps < paced.deadline.ps + ps_per_instruction);
    CHECK(paced.time_records == unpaced.time_records);
    CHECK(paced.pc == unpaced.pc);
    CHECK(paced.symbol == unpaced.symbol);
    CHECK(paced.offset == unpaced.offset);
  }
}

TEST_CASE("a paced free run with a pacing slice of 0 or less is refused before it starts")
{
  paced_rig rig{idle_forever()};
  for(auto const slice : {std::chrono::nanoseconds{0}, std::chrono::nanoseconds{-1'000'000}})
  {
    CAPTURE(slice.count());
    CHECK_THROWS_AS(rig.h.start(core::pacing{.slice = slice}), std::invalid_argument);
    CHECK(rig.h.on->state(0) == core::host_state::parked);
    auto held = rig.h.on->lock();
    CHECK_FALSE(rig.h.on->busy(held, 0));
  }
  rig.h.start(core::pacing{});
  CHECK(pacing_waits(rig.h));
  CHECK_FALSE(rig.h.on->halt(0).has_value());
}

namespace
{
class ticking_resetting_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  static constexpr std::uint32_t tick_event = 11;
  static constexpr std::uint64_t period     = 1'000;
  static constexpr std::uint64_t reset_tick = 30;
  static constexpr address       counter_at = 0x2001'0000;

  std::uint64_t ticks = 0;
  bool          armed = false;

  void reset(address reset_vector) override
  {
    test_arch::reset(reset_vector);
    if(armed)
    {
      std::ignore = attached_events().schedule(icount{period}, tick_event, 0);
    }
  }

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    if(kind == tick_event)
    {
      ++ticks;
      std::ignore = attached_services().write(
          counter_at, 4, static_cast<std::uint32_t>(ticks), popcorn::initiator::debugger);
      if(ticks == reset_tick)
      {
        attached_services().request_reset(popcorn::reset_kind::software);
      }
      std::ignore =
          attached_events().schedule(icount{attached_clock().now().value + period}, tick_event, 0);
      return;
    }
    test_arch::on_event(kind, payload);
  }
};

struct reset_outcome
{
  stop_reason                     reason{};
  icount                          instructions{};
  vtime                           time{};
  std::uint64_t                   resets{};
  address                         pc{};
  vtime                           board{};
  std::uint32_t                   counter{};
  std::vector<core::trace_record> ring{};
  std::vector<core::trace_record> sunk{};

  friend auto operator==(reset_outcome const&, reset_outcome const&) -> bool = default;
};

auto reset_run(std::optional<std::chrono::nanoseconds> step) -> reset_outcome
{
  popcorn::testing::machine_fixture<ticking_resetting_arch> f{m33(), "alu", resetting()};
  f.set("r0", 0);
  f.module->armed   = true;
  auto* const arch  = f.module;
  auto const  start = f.target->virtual_clock().board_time();
  f.target->set_loop_handler(
      [arch](std::uint64_t) { arch->attached_services().request_stop(stop_reason::user, "end"); });
  f.target->arm_loop(start.ps + 3 * static_cast<std::uint64_t>(slice_ps));
  std::ignore = f.module->attached_events().schedule(
      icount{f.module->attached_clock().now().value + ticking_resetting_arch::period},
      ticking_resetting_arch::tick_event, 0);
  auto       sunk = std::make_shared<std::vector<core::trace_record>>();
  auto const sink = f.target->add_trace_sink(
      core::trace_kinds::all(),
      [sunk](std::span<core::trace_record const> records) { sunk->append_range(records); });
  paced_rig rig{std::move(f.target)};
  rig.h.start(step ? std::optional{core::pacing{}} : std::nullopt);
  std::chrono::nanoseconds elapsed{};
  for(int turn = 0; turn < 2'000 and rig.h.on->state(0) != core::host_state::parked; ++turn)
  {
    if(step)
    {
      rig.wall.advance(*step);
      elapsed += *step;
      rig.h.on->wake(0);
    }
    std::ignore = settles([&] {
      auto const state = rig.h.on->state(0);
      return state == core::host_state::parked or (step and state == core::host_state::pace_wait);
    });
    if(step and rig.h.on->state(0) == core::host_state::pace_wait)
    {
      CHECK(
          board_of(rig.h).ps
          <= start.ps + static_cast<std::uint64_t>(elapsed.count()) * 1'000 + block_ps);
    }
  }
  auto const end = rig.h.on->halt(0);
  REQUIRE(end.has_value());
  REQUIRE(std::holds_alternative<popcorn::stop>(*end));
  auto const& stopped = std::get<popcorn::stop>(*end);
  return core::access(*rig.h.on, 0, [&](core::machine& m) {
    return reset_outcome{
        .reason       = stopped.reason,
        .instructions = stopped.instructions,
        .time         = stopped.time,
        .resets       = stopped.resets,
        .pc           = stopped.where.pc,
        .board        = m.virtual_clock().board_time(),
        .counter      = *m.mem().read(ticking_resetting_arch::counter_at, 4),
        .ring         = m.trace().records(),
        .sunk         = *sunk,
    };
  });
}
}

TEST_CASE(
    "a paced free run across a reset gives the outputs of an unpaced one on any wall schedule")
{
  auto const unpaced = reset_run(std::nullopt);
  REQUIRE(unpaced.reason == stop_reason::user);
  CHECK(unpaced.resets >= 2);
  CHECK(unpaced.counter > ticking_resetting_arch::reset_tick);
  auto const thirds  = reset_run(pace_s / 3);
  auto const doubles = reset_run(2 * pace_s);
  for(auto const* paced : {&thirds, &doubles})
  {
    CHECK(paced->reason == unpaced.reason);
    CHECK(paced->instructions == unpaced.instructions);
    CHECK(paced->time == unpaced.time);
    CHECK(paced->resets == unpaced.resets);
    CHECK(paced->pc == unpaced.pc);
    CHECK(paced->board == unpaced.board);
    CHECK(paced->counter == unpaced.counter);
    CHECK(paced->ring == unpaced.ring);
    CHECK(paced->sunk == unpaced.sunk);
  }
}

namespace
{
class sleeping_driver final : public core::member_driver
{
public:
  sleeping_driver(fake_wall& wall, bool timed) : wall_{wall}, timed_{timed}
  {}

  auto plan(core::machine&, earliest_stamp) -> std::optional<core::slice_request> override
  {
    planned_early.store(std::exchange(early_, false));
    deadline_ = wall_time{std::chrono::nanoseconds{wall_.ns.load()}} + span;
    if(block_next.exchange(false))
    {
      entered.store(true);
      entered.notify_all();
      gate.wait(false);
    }
    reads_at_plan.store(wall_.reads.load());
    plans.fetch_add(1);
    plans.notify_all();
    return std::nullopt;
  }

  void ran(core::machine&, core::slice_result const&) override
  {}

  void failed(core::machine&, std::exception_ptr) noexcept override
  {
    failures.fetch_add(1);
  }

  void abort() noexcept override
  {
    aborted.store(true);
  }

  auto sleep_requested() noexcept -> bool override
  {
    return not aborted.load();
  }

  [[nodiscard]] auto sleep_deadline() const noexcept -> std::optional<wall_time> override
  {
    return timed_ ? std::optional{deadline_} : std::nullopt;
  }

  void woke_early() noexcept override
  {
    early_ = true;
    earlies.fetch_add(1);
  }

  void release()
  {
    gate.store(true);
    gate.notify_all();
  }

  auto settled_plans(int count) const -> bool
  {
    return settles([this, count] { return plans.load() >= count; });
  }

  std::atomic<int>  plans{0};
  std::atomic<int>  earlies{0};
  std::atomic<int>  failures{0};
  std::atomic<bool> planned_early{false};
  std::atomic<bool> aborted{false};
  std::atomic<bool> block_next{false};
  std::atomic<bool> entered{false};
  std::atomic<bool> gate{false};
  std::atomic<int>  reads_at_plan{0};

  std::chrono::nanoseconds span = pace_s;

private:
  fake_wall& wall_;
  bool       timed_;
  bool       early_ = false;
  wall_time  deadline_{};
};

struct sleeper_rig
{
  fake_wall                            wall{};
  pipe_pair                            input{};
  std::atomic<pthread_t>               host_thread{};
  std::atomic<int>                     pumped{0};
  std::atomic<bool>                    throw_once{false};
  hosted                               h{};
  std::shared_ptr<sleeping_driver>     driver;
  core::host_future<core::goal_result> goal{};

  explicit sleeper_rig(bool timed) : driver{std::make_shared<sleeping_driver>(wall, timed)}
  {
    h.adopt(
        idle_forever(), {},
        {.thread_started = [this] { host_thread = pthread_self(); },
         .boundary =
             [this](core::member_id) {
               input.take();
               ++pumped;
               if(throw_once.exchange(false))
               {
                 throw std::runtime_error{"boundary failed"};
               }
             },
         .wall_now = wall.hook()});
  }

  void begin()
  {
    goal = h.run(core::run_goal{.driver = driver});
    REQUIRE(driver->settled_plans(1));
  }

  auto sleeps_in(core::host_state state) const -> bool
  {
    return settles([this, state] { return h.on->state(0) == state; });
  }

  void end(int failures = 0)
  {
    driver->abort();
    h.on->wake(0);
    auto const got = goal.get();
    CHECK(got.yielded);
    CHECK(driver->failures.load() == failures);
  }
};
}

TEST_CASE("a driver sleeping to a deadline waits on the wall clock and plans again past it")
{
  sleeper_rig rig{true};
  rig.driver->span = 1000 * pace_s;
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  auto const planned = rig.driver->reads_at_plan.load();
  REQUIRE(settles([&] { return rig.wall.reads.load() > planned; }));
  rig.wall.advance(rig.driver->span + rig.driver->span / 10);
  rig.h.on->wake(0);
  REQUIRE(rig.driver->settled_plans(2));
  CHECK_FALSE(rig.driver->planned_early.load());
  CHECK(rig.driver->earlies.load() == 0);
  CHECK(rig.sleeps_in(core::host_state::pace_wait));
  CHECK(rig.driver->plans.load() == 2);
  rig.end();
}

TEST_CASE("a command before a driver's sleep deadline is served and plans again, woken early")
{
  sleeper_rig rig{true};
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  auto       served  = std::make_shared<std::atomic<bool>>(false);
  auto const command = rig.h.post([served](core::machine&) { served->store(true); });
  std::ignore        = command.get();
  CHECK(served->load());
  REQUIRE(rig.driver->settled_plans(2));
  CHECK(rig.driver->planned_early.load());
  CHECK(rig.driver->earlies.load() == 1);
  CHECK(rig.sleeps_in(core::host_state::pace_wait));
  rig.end();
}

TEST_CASE("a wake while a deadline driver plans is early only before the deadline it asks next")
{
  sleeper_rig rig{true};
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  rig.driver->block_next.store(true);
  rig.wall.advance(pace_s + pace_s / 10);
  rig.h.on->wake(0);
  rig.driver->entered.wait(false);
  CHECK_FALSE(rig.driver->planned_early.load());
  rig.h.on->wake(0);
  rig.driver->release();
  REQUIRE(rig.driver->settled_plans(3));
  CHECK(rig.driver->planned_early.load());
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));

  rig.driver->entered.store(false);
  rig.driver->gate.store(false);
  rig.driver->block_next.store(true);
  rig.wall.advance(pace_s + pace_s / 10);
  rig.h.on->wake(0);
  rig.driver->entered.wait(false);
  rig.wall.advance(2 * pace_s);
  rig.h.on->wake(0);
  rig.driver->release();
  REQUIRE(rig.driver->settled_plans(5));
  CHECK_FALSE(rig.driver->planned_early.load());
  CHECK(rig.sleeps_in(core::host_state::pace_wait));
  rig.end();
}

TEST_CASE("a watched descriptor ends a driver's deadline sleep early with no host wake")
{
  sleeper_rig rig{true};
  auto const  id = rig.h.on->watch(0, rig.input.read_end, [] { return false; });
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  rig.input.put();
  REQUIRE(rig.driver->settled_plans(2));
  rig.input.take();
  CHECK(rig.driver->earlies.load() >= 1);
  CHECK(rig.sleeps_in(core::host_state::pace_wait));
  rig.h.on->unwatch(id);
  rig.end();
}

TEST_CASE("a driver sleeping with no deadline waits idle until a wake")
{
  sleeper_rig rig{false};
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::idle_wait));
  rig.wall.advance(10 * pace_s);
  std::this_thread::sleep_for(3 * pace_s);
  CHECK(rig.driver->plans.load() == 1);
  CHECK(rig.h.on->state(0) == core::host_state::idle_wait);
  rig.h.on->wake(0);
  REQUIRE(rig.driver->settled_plans(2));
  CHECK(rig.driver->earlies.load() == 0);
  CHECK(rig.sleeps_in(core::host_state::idle_wait));
  rig.end();
}

TEST_CASE("an aborted driver ends its goal from a deadline sleep before the deadline")
{
  sleeper_rig rig{true};
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  rig.end();
  CHECK(rig.driver->plans.load() == 2);
  CHECK(rig.h.on->state(0) == core::host_state::parked);
}

TEST_CASE("a driver's deadline sleep ends at its instant under a steady signal source")
{
  sleeper_rig   rig{true};
  signal_source signals;
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  auto const taken = signals_taken.load();
  signals.fire(rig.host_thread.load());
  REQUIRE(settles([taken] { return signals_taken.load() > taken + 20; }));
  rig.wall.advance(pace_s + pace_s / 10);
  auto const planned = rig.driver->settled_plans(2);
  signals.stop();
  CHECK(planned);
  CHECK(rig.driver->earlies.load() == 0);
  rig.end();
}

TEST_CASE("a driver woken early by a descriptor that sleeps again pumps it once and stays asleep")
{
  sleeper_rig rig{true};
  auto const  id = rig.h.on->watch(0, rig.input.read_end, [] { return false; });
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  CHECK(rig.pumped.load() == 0);
  rig.input.put();
  REQUIRE(rig.driver->settled_plans(2));
  REQUIRE(settles([&] { return rig.pumped.load() == 1; }));
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  auto const plans = rig.driver->plans.load();
  std::this_thread::sleep_for(3 * pace_s);
  CHECK(rig.driver->plans.load() == plans);
  CHECK(rig.pumped.load() == 1);
  CHECK(rig.driver->earlies.load() == 1);
  rig.h.on->unwatch(id);
  rig.end();
}

TEST_CASE("a boundary hook throwing at an early-wake pump goes to the driver, which sleeps again")
{
  sleeper_rig rig{true};
  auto const  id = rig.h.on->watch(0, rig.input.read_end, [] { return false; });
  rig.begin();
  REQUIRE(rig.sleeps_in(core::host_state::pace_wait));
  rig.throw_once.store(true);
  rig.input.put();
  REQUIRE(settles([&] { return rig.driver->failures.load() == 1; }));
  REQUIRE(rig.driver->settled_plans(3));
  CHECK(rig.sleeps_in(core::host_state::pace_wait));
  CHECK(rig.pumped.load() == 1);
  rig.h.on->unwatch(id);
  rig.end(1);
}

TEST_CASE("a reset a stamped command applies between slices of a goal is an arrival at until")
{
  auto const reset_handler = sym("idle", "Reset_Handler");
  hosted     h{idle_forever()};
  auto const asleep = h.run({.until_time = vtime{h.now().ps + 100 * 1'000'000}}).get();
  REQUIRE(asleep.stopped.reason == stop_reason::time);
  auto const at      = vtime{h.now().ps + 200 * 1'000'000};
  auto       stamped = h.post([](core::machine& m) { m.reset(popcorn::reset_kind::software); }, at);
  auto const got =
      h.run({.until = reset_handler, .until_time = vtime{at.ps + 10'000'000'000}}).get();
  CHECK(got.stopped.reason == stop_reason::address);
  CHECK(got.stopped.where.pc == reset_handler);
  CHECK(got.executed == icount{0});
  CHECK(stamped.get() == at);
}
