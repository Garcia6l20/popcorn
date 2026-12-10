#include <popcorn/arch/arch.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/host.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/member_link.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/core/system.hpp>
#include <popcorn/core/window_barrier.hpp>

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/inert_model.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"

#include <doctest/doctest.h>

#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::m33;
using popcorn::testing::sym;

constexpr std::int64_t us_ps = 1'000'000;
constexpr std::int64_t ms_ps = 1'000'000'000;

struct test_failure : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

std::atomic<int> counted_alive{0};

struct counted_failure : std::runtime_error
{
  counted_failure() : std::runtime_error{"counted"}
  {
    ++counted_alive;
  }

  counted_failure(counted_failure const& other) : std::runtime_error{other}
  {
    ++counted_alive;
  }

  auto operator=(counted_failure const&) -> counted_failure& = delete;

  ~counted_failure() override
  {
    --counted_alive;
  }
};

class throwing_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  static constexpr std::uint32_t throw_event = 9;
  static constexpr std::uint32_t reset_event = 10;

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    if(kind == throw_event)
    {
      throw test_failure("member event");
    }
    if(kind == reset_event)
    {
      attached_services().request_reset(popcorn::reset_kind::software);
      return;
    }
    test_arch::on_event(kind, payload);
  }
};

struct drained
{
  std::uint64_t window{};
  std::int64_t  barrier{};
  std::int64_t  next{};

  friend auto operator==(drained const&, drained const&) -> bool = default;
};

class fake_link final : public core::member_link
{
public:
  static constexpr std::size_t kept_drains = 8192;

  fake_link(std::size_t from, std::size_t to, std::int64_t latency)
      : from_{from}, to_{to}, latency_{latency}
  {}

  auto sender() const noexcept -> std::size_t override
  {
    return from_;
  }

  auto receiver() const noexcept -> std::size_t override
  {
    return to_;
  }

  auto latency() const noexcept -> core::sys_time override
  {
    return core::sys_time{latency_};
  }

  void enter_window(std::uint64_t window, core::time_map) override
  {
    entered = window;
  }

  void sender_reset(core::sys_time at) override
  {
    sender_resets.push_back(at.ps);
  }

  void receiver_reset(core::sys_time at) override
  {
    receiver_resets.push_back(at.ps);
  }

  auto drain(
      std::uint64_t         window,
      core::sys_time const& barrier,
      core::sys_time const& next,
      core::time_map) -> std::optional<core::link_fault> override
  {
    drained_on = std::this_thread::get_id();
    if(drains.size() < kept_drains)
    {
      drains.push_back({.window = window, .barrier = barrier.ps, .next = next.ps});
    }
    if(on_drain)
    {
      on_drain(barrier.ps);
    }
    if(barrier == next)
    {
      pause_drained = barrier.ps;
    }
    if(on_pause_drain and barrier == next)
    {
      on_pause_drain();
    }
    if(fault_at and not reported and *fault_at < barrier.ps)
    {
      reported = true;
      return core::link_fault{
          .at     = core::sys_time{*fault_at},
          .member = to_,
          .error  = std::make_exception_ptr(test_failure("link fault"))};
    }
    return std::nullopt;
  }

  auto quiet() const -> bool override
  {
    return not busy;
  }

  void release_through(core::sys_time at) override
  {
    released.push_back(at.ps);
    released_on = std::this_thread::get_id();
    if(on_drain)
    {
      on_drain(at.ps);
    }
  }

  void show_drained(core::sys_time at) override
  {
    shown_drained.push_back(at.ps);
  }

  void finish(core::sys_time at) override
  {
    finished.push_back(at.ps);
  }

  void save(std::vector<std::byte>& out) const override
  {
    out.push_back(state);
  }

  void load(std::span<std::byte const> in) override
  {
    if(fail_load or in.size() != 1)
    {
      throw popcorn::config_error("fake link", 0, "bytes", "one state byte");
    }
    state = in[0];
  }

  std::uint64_t                               entered{};
  std::vector<drained>                        drains;
  std::vector<std::int64_t>                   sender_resets;
  std::vector<std::int64_t>                   receiver_resets;
  std::optional<std::int64_t>                 fault_at{};
  std::move_only_function<void(std::int64_t)> on_drain{};
  std::move_only_function<void()>             on_pause_drain{};
  std::atomic<bool>                           busy{};
  std::byte                                   state{};
  bool                                        fail_load{};
  std::vector<std::int64_t>                   finished{};
  std::vector<std::int64_t>                   released{};
  std::vector<std::int64_t>                   shown_drained{};
  std::optional<std::int64_t>                 pause_drained{};
  std::thread::id                             released_on{};
  std::thread::id                             drained_on{};
  bool                                        reported{};

private:
  std::size_t  from_;
  std::size_t  to_;
  std::int64_t latency_;
};

template <typename Arch = popcorn::testing::test_arch>
auto member(
    std::string_view                                                  firmware,
    std::string_view                                                  entry,
    std::function_ref<void(popcorn::testing::machine_fixture<Arch>&)> prepare =
        [](popcorn::testing::machine_fixture<Arch>&) {}) -> core::member_ref
{
  popcorn::testing::machine_fixture<Arch> f{m33(), firmware, core::machine_options{}};
  f.set("pc", sym(firmware, entry));
  f.set("r0", 0);
  prepare(f);
  std::vector<std::unique_ptr<core::machine>> machines;
  machines.push_back(std::move(f.target));
  return {.on = std::make_shared<core::host>(std::move(machines)), .name = std::string{entry}};
}

struct variant
{
  std::string_view             name;
  std::int64_t                 lowered{};
  core::slice_bounds           bounds{};
  std::optional<std::uint32_t> seed{};
  bool                         one_cpu{};
};

auto variants() -> std::vector<variant>
{
  return {
      {.name = "q=l"},
      {.name = "q=l/3", .lowered = 3},
      {.name   = "997",
       .bounds = {.max_instructions = icount{997}, .wall_budget = std::chrono::microseconds{10}}},
      {.name    = "997 q=l/3",
       .lowered = 3,
       .bounds  = {.max_instructions = icount{997}, .wall_budget = std::chrono::microseconds{10}}},
      {.name = "sleeps 1", .seed = 1},
      {.name = "sleeps 2", .lowered = 3, .seed = 2},
      {.name = "one cpu", .one_cpu = true},
  };
}

class pinned
{
public:
  explicit pinned(bool on) : on_{on}
  {
    if(not on_)
    {
      return;
    }
    REQUIRE(sched_getaffinity(0, sizeof saved_, &saved_) == 0);
    cpu_set_t one;
    CPU_ZERO(&one);
    for(int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
    {
      if(CPU_ISSET(cpu, &saved_))
      {
        CPU_SET(cpu, &one);
        break;
      }
    }
    REQUIRE(sched_setaffinity(0, sizeof one, &one) == 0);
  }

  pinned(pinned const&)                    = delete;
  auto operator=(pinned const&) -> pinned& = delete;

  ~pinned()
  {
    if(on_)
    {
      sched_setaffinity(0, sizeof saved_, &saved_);
    }
  }

private:
  bool      on_;
  cpu_set_t saved_{};
};

template <typename Future> auto bounded_get(Future& pending)
{
  REQUIRE(pending.wait_for(std::chrono::seconds{20}));
  return pending.get();
}

struct rig
{
  std::vector<core::member_ref>              members;
  std::vector<std::shared_ptr<fake_link>>    links{};
  std::unique_ptr<core::system>              sys{};
  std::move_only_function<void(std::size_t)> arrival{};

  void build(variant const& how, std::int64_t latency = 20 * us_ps)
  {
    std::vector<std::shared_ptr<core::member_link>> wires;
    links.push_back(std::make_shared<fake_link>(0, 1, latency));
    if(how.lowered != 0)
    {
      links.push_back(std::make_shared<fake_link>(1, 0, latency / how.lowered));
    }
    for(auto const& link : links)
    {
      wires.push_back(link);
    }
    std::move_only_function<void(std::size_t)> hook;
    if(how.seed)
    {
      auto engines = std::make_shared<std::vector<std::mt19937>>();
      for(std::size_t index = 0; index < members.size(); ++index)
      {
        engines->emplace_back(*how.seed * 31 + index);
      }
      hook = [engines](std::size_t index) {
        std::uniform_int_distribution<int> pause{0, 50};
        std::this_thread::sleep_for(std::chrono::microseconds{pause((*engines)[index])});
      };
    }
    if(not hook and arrival)
    {
      hook = std::move(arrival);
    }
    sys = std::make_unique<core::system>(members, std::move(wires), how.bounds, std::move(hook));
    auto const                  held = sys->lock();
    std::vector<core::sys_time> offsets(members.size());
    sys->start(held, offsets);
  }

  auto run(std::optional<std::int64_t> until) -> core::pause
  {
    core::host_future<core::pause> pending;
    {
      auto const held = sys->lock();
      pending = sys->resume(held, until ? std::optional{core::sys_time{*until}} : std::nullopt);
    }
    return bounded_get(pending);
  }

  auto goal(std::size_t member, core::member_goal wanted) -> core::host_future<core::goal_reached>
  {
    auto const held = sys->lock();
    return sys->post_goal(held, member, std::move(wanted));
  }

  void release(std::size_t member, bool halt = true)
  {
    auto const held = sys->lock();
    sys->release(held, member, halt);
  }

  [[nodiscard]] auto now_of(std::size_t member) const -> std::int64_t
  {
    auto const held = sys->lock();
    return sys->time_of(held, member).ps;
  }

  [[nodiscard]] auto dump() const -> std::vector<std::uint64_t>
  {
    std::vector<std::uint64_t> out;
    auto const                 held = sys->lock();
    for(std::size_t index = 0; index < members.size(); ++index)
    {
      out.push_back(static_cast<std::uint64_t>(sys->time_of(held, index).ps));
      core::access(*members[index].on, 0, [&out](core::machine& m) {
        for(std::string_view const name :
            {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r12", "sp", "lr", "pc"})
        {
          out.push_back(m.regs().read(*m.regs().find(name)));
        }
        out.push_back(m.virtual_clock().now().value);
        out.push_back(m.pending_events());
      });
    }
    return out;
  }
};

auto sleeper_and_runner() -> std::vector<core::member_ref>
{
  return {member("idle", "idle_budget"), member("alu", "alu_entry")};
}

auto parked(core::member_ref const& one) -> bool
{
  auto const held = one.on->lock();
  return one.on->parked(held, 0);
}
}

TEST_CASE("a system TIME run leaves a sleeper exactly at T and a runner at its block past it")
{
  constexpr std::int64_t                    until = 1 * ms_ps + 3 * us_ps + 250'000;
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{
        .members = {member("idle", "idle_forever"), member("alu", "alu_entry")}
    };
    r.build(how);
    auto const stopped = r.run(until);
    CHECK(stopped.reason == core::pause_reason::system_time);
    {
      auto const held = r.sys->lock();
      CHECK(r.sys->time_of(held, 0).ps == until);
      auto const runner = r.sys->time_of(held, 1).ps;
      CHECK(runner >= until);
      CHECK(runner < until + 512 * 250'000);
      CHECK(stopped.at.ps == runner);
      CHECK(stopped.member == (runner > until ? 1 : 0));
    }
    CHECK(parked(r.members[0]));
    CHECK(parked(r.members[1]));
    auto const dump = r.dump();
    if(reference)
    {
      CHECK(dump == *reference);
    }
    else
    {
      reference = dump;
    }
  }
}

TEST_CASE("chunked system TIME runs equal one run to the last T")
{
  for(auto const& how : {variants()[0], variants()[3]})
  {
    CAPTURE(how.name);
    rig whole{.members = sleeper_and_runner()};
    whole.build(how);
    CHECK(whole.run(3 * ms_ps + 7 * us_ps).reason == core::pause_reason::system_time);
    rig chunked{.members = sleeper_and_runner()};
    chunked.build(how);
    CHECK(chunked.run(1 * ms_ps + 401'000).reason == core::pause_reason::system_time);
    CHECK(chunked.run(2 * ms_ps + 13 * us_ps).reason == core::pause_reason::system_time);
    CHECK(chunked.run(3 * ms_ps + 7 * us_ps).reason == core::pause_reason::system_time);
    CHECK(chunked.dump() == whole.dump());
  }
}

TEST_CASE("every receiver drains each window once, in order, at its barrier")
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[1]);
  auto const stopped = r.run(1 * ms_ps);
  REQUIRE(stopped.reason == core::pause_reason::system_time);
  auto const q = r.sys->quantum().ps;
  CHECK(q == 20 * us_ps / 3);
  for(auto const& link : r.links)
  {
    CAPTURE(link->receiver());
    REQUIRE(link->drains.size() == stopped.windows + 1);
    for(std::uint64_t window = 0; window < stopped.windows; ++window)
    {
      CHECK(
          link->drains[window]
          == drained{
              .window  = window,
              .barrier = static_cast<std::int64_t>(window + 1) * q,
              .next    = static_cast<std::int64_t>(window + 2) * q});
    }
    auto const& confirm = link->drains.back();
    CHECK(confirm.window == stopped.windows);
    CHECK(confirm.barrier == 1 * ms_ps);
    CHECK(confirm.next == 1 * ms_ps);
  }
  auto const held = r.sys->lock();
  CHECK(r.sys->pending_barrier(held).ps == static_cast<std::int64_t>(stopped.windows + 1) * q);
}

TEST_CASE("a member linked to itself drains its own wire each window, at its barrier")
{
  rig r{.members = sleeper_and_runner()};
  r.links.push_back(std::make_shared<fake_link>(1, 1, 20 * us_ps));
  r.links.push_back(std::make_shared<fake_link>(0, 1, 50 * us_ps));
  r.sys = std::make_unique<core::system>(
      r.members, std::vector<std::shared_ptr<core::member_link>>{r.links[0], r.links[1]});
  {
    auto const                        held = r.sys->lock();
    std::vector<core::sys_time> const offsets(2);
    r.sys->start(held, offsets);
  }
  auto const stopped = r.run(1 * ms_ps);
  REQUIRE(stopped.reason == core::pause_reason::system_time);
  auto const q = r.sys->quantum().ps;
  CHECK(q == 20 * us_ps);
  for(auto const& link : r.links)
  {
    CAPTURE(link->sender());
    REQUIRE(link->drains.size() == stopped.windows + 1);
    for(std::uint64_t window = 0; window < stopped.windows; ++window)
    {
      CHECK(
          link->drains[window]
          == drained{
              .window  = window,
              .barrier = static_cast<std::int64_t>(window + 1) * q,
              .next    = static_cast<std::int64_t>(window + 2) * q});
    }
    CHECK(link->drains.back().barrier == 1 * ms_ps);
  }
}

TEST_CASE("offsets set each member's system time and base, and a reset while paused keeps the time")
{
  rig r{.members = sleeper_and_runner()};
  r.links.push_back(std::make_shared<fake_link>(0, 1, 20 * us_ps));
  r.sys = std::make_unique<core::system>(
      r.members, std::vector<std::shared_ptr<core::member_link>>{r.links[0]});
  {
    auto const                        held = r.sys->lock();
    std::vector<core::sys_time> const offsets{core::sys_time{0}, core::sys_time{37 * us_ps}};
    r.sys->start(held, offsets);
    CHECK(r.sys->time_of(held, 1).ps == 37 * us_ps);
    CHECK(r.sys->base_of(1).ps == 37 * us_ps);
  }
  REQUIRE(r.run(500 * us_ps).reason == core::pause_reason::system_time);
  auto const held   = r.sys->lock();
  auto const before = r.sys->time_of(held, 0);
  CHECK(r.sys->base_of(0).ps == 0);
  r.sys->reset(held, 0, popcorn::reset_kind::software);
  CHECK(r.sys->time_of(held, 0) == before);
  CHECK(r.sys->base_of(0) == before);
  CHECK(r.links[0]->sender_resets == std::vector{before.ps});
  CHECK(r.links[0]->receiver_resets.empty());
}

TEST_CASE("a pause requested after its flight ended does not end the next flight")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
  };
  r.build(variants()[0]);
  REQUIRE(r.run(100 * us_ps).reason == core::pause_reason::system_time);
  r.sys->request_pause();
  CHECK(r.run(200 * us_ps).reason == core::pause_reason::system_time);
}

namespace
{
/**
 * @brief Opens a gate on scope exit, so a failing REQUIRE cannot leave a blocked hook behind.
 */
class gate_release
{
public:
  explicit gate_release(std::shared_ptr<std::atomic<bool>> gate) : gate_{std::move(gate)}
  {}
  gate_release(gate_release const&)                    = delete;
  auto operator=(gate_release const&) -> gate_release& = delete;

  ~gate_release()
  {
    open();
  }

  void open() const noexcept
  {
    gate_->store(true);
    gate_->notify_all();
  }

private:
  std::shared_ptr<std::atomic<bool>> gate_;
};
}

TEST_CASE("a pause requested right after resume ends that flight")
{
  auto const asked = std::make_shared<std::atomic<bool>>(false);
  rig        r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")},
      .arrival = [asked](std::size_t) { asked->wait(false); }
  };
  r.build(variants()[0]);
  core::host_future<core::pause> pending;
  gate_release const             release{asked};
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held, core::sys_time{10 * ms_ps});
  }
  r.sys->request_pause();
  release.open();
  CHECK(bounded_get(pending).reason == core::pause_reason::requested);
}

TEST_CASE("a reset done behind the system's back fails the next resume")
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[0]);
  REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
  core::access(*r.members[1].on, 0, [](core::machine& m) { m.reset(); });
  auto const held = r.sys->lock();
  CHECK_THROWS_AS(
      std::ignore = r.sys->resume(held, core::sys_time{400 * us_ps}), popcorn::emulation_error);
}

TEST_CASE("a member's event that throws pauses the system on that error at its time")
{
  std::optional<core::sys_time> reference;
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{
        .members = {
                    member("alu", "alu_entry"),
                    member<throwing_arch>(
                "idle", "idle_budget", [](popcorn::testing::machine_fixture<throwing_arch>& f) {
                  std::ignore = f.module->attached_events().schedule(
                      icount{1777}, throwing_arch::throw_event, 0);
                })}
    };
    r.build(how);
    auto const stopped = r.run(2 * ms_ps);
    REQUIRE(stopped.reason == core::pause_reason::error);
    CHECK(stopped.member == 1);
    CHECK_THROWS_AS(std::rethrow_exception(stopped.error), test_failure);
    CHECK(stopped.at.ps == 1777 * 250'000);
    CHECK(parked(r.members[0]));
    CHECK(parked(r.members[1]));
    if(reference)
    {
      CHECK(stopped.at == *reference);
    }
    reference       = stopped.at;
    auto const held = r.sys->lock();
    CHECK_THROWS_AS(std::ignore = r.sys->resume(held, core::sys_time{3 * ms_ps}), std::logic_error);
  }
}

TEST_CASE("a link fault only the pause's drain finds comes before the entry it precedes")
{
  for(auto const lowered : {std::int64_t{0}, std::int64_t{3}})
  {
    CAPTURE(lowered);
    rig r{.members = sleeper_and_runner()};
    r.build({.name = "fault", .lowered = lowered});
    r.links[0]->fault_at = 1 * ms_ps + 2 * us_ps;
    auto const stopped   = r.run(1 * ms_ps + 4 * us_ps);
    REQUIRE(stopped.reason == core::pause_reason::error);
    CHECK(stopped.at.ps == 1 * ms_ps + 2 * us_ps);
    CHECK(stopped.member == 1);
  }
}

TEST_CASE("faults found at different barriers are delivered by time, at any quantum")
{
  for(auto const lowered : {std::int64_t{0}, std::int64_t{3}})
  {
    CAPTURE(lowered);
    rig r{.members = sleeper_and_runner()};
    r.build({.name = "faults", .lowered = lowered});
    r.links[0]->fault_at = 300 * us_ps + 1;
    if(lowered != 0)
    {
      r.links[1]->fault_at = 300 * us_ps + 2;
    }
    auto const stopped = r.run(2 * ms_ps);
    REQUIRE(stopped.reason == core::pause_reason::error);
    CHECK(stopped.at.ps == 300 * us_ps + 1);
    CHECK(stopped.member == 1);
  }
}

TEST_CASE("halted members advance with their events and pause at the barrier on request")
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[0]);
  REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
  auto const                     before = r.dump();
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds{20});
  r.sys->request_pause();
  auto const stopped = bounded_get(pending);
  CHECK(stopped.reason == core::pause_reason::requested);
  CHECK(stopped.windows > 0);
  auto const held = r.sys->lock();
  CHECK(r.sys->time_of(held, 1) == stopped.at);
  CHECK(r.sys->pending_barrier(held) == stopped.at);
  core::access(*r.members[1].on, 0, [&](core::machine& m) {
    CHECK(m.core_held());
    CHECK(m.regs().read(*m.regs().find("pc")) == before[27]);
  });
}

TEST_CASE("a member's time and the pending barrier are refused while a resume is in flight")
{
  auto const asked = std::make_shared<std::atomic<bool>>(false);
  rig r{.members = sleeper_and_runner(), .arrival = [asked](std::size_t) { asked->wait(false); }};
  r.build(variants()[0]);
  CHECK(r.sys->hosts() == std::vector{r.members[0].on, r.members[1].on});
  core::host_future<core::pause> pending;
  gate_release const             release{asked};
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held, core::sys_time{10'000 * ms_ps});
    CHECK_THROWS_AS(std::ignore = r.sys->time_of(held, 0), popcorn::machine_running);
    CHECK_THROWS_AS(std::ignore = r.sys->pending_barrier(held), popcorn::machine_running);
  }
  CHECK(r.sys->base_of(0).ps == 0);
  CHECK(r.sys->base_of(1).ps == 0);
  r.sys->request_pause();
  release.open();
  auto const stopped = bounded_get(pending);
  CHECK(stopped.reason == core::pause_reason::requested);
  auto const held = r.sys->lock();
  CHECK(r.sys->time_of(held, 0) == stopped.at);
  CHECK(r.sys->pending_barrier(held) == stopped.at);
}

TEST_CASE("work timing counts every barrier round while measured and stays zero otherwise")
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[0]);
  auto const plain = r.run(200 * us_ps);
  REQUIRE(plain.reason == core::pause_reason::system_time);
  CHECK(plain.work.rounds == 0);
  CHECK(plain.work.serial.count() == 0);
  CHECK(plain.work.drains.count() == 0);
  {
    auto const held = r.sys->lock();
    r.sys->measure_work(held, true);
  }
  auto const timed = r.run(1 * ms_ps);
  REQUIRE(timed.reason == core::pause_reason::system_time);
  CHECK(timed.phase_b == 0);
  CHECK(timed.work.rounds == timed.windows + 2);
  CHECK(timed.work.ideal.count() > 0);
  CHECK(timed.work.serial > timed.work.ideal);
  CHECK(timed.work.serial <= 2 * timed.work.ideal);
  CHECK(timed.work.drains.count() > 0);
  CHECK(timed.work.drains < timed.work.serial);

  std::uint64_t phase_b = 0;
  for(int attempt = 0; attempt < 1000 and phase_b == 0; ++attempt)
  {
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
    r.sys->request_pause();
    auto const halted = bounded_get(pending);
    REQUIRE(halted.reason == core::pause_reason::requested);
    CHECK(halted.work.rounds == halted.windows + halted.phase_b + 2);
    phase_b = halted.phase_b;
  }
  CHECK(phase_b > 0);
  {
    auto const held = r.sys->lock();
    r.sys->measure_work(held, false);
  }
  auto const after = r.run(2 * ms_ps);
  REQUIRE(after.reason == core::pause_reason::system_time);
  CHECK(after.work.rounds == 0);
  CHECK(after.work.ideal.count() == 0);
  CHECK(after.work.drains.count() == 0);
}

TEST_CASE("close while members run and wait parks every member and ends the pause as closed")
{
  for(int round = 0; round < 50; ++round)
  {
    CAPTURE(round);
    rig r{
        .members = {
                    member("alu", "alu_entry"), member("alu", "alu_entry"), member("idle", "idle_budget")}
    };
    r.links.push_back(std::make_shared<fake_link>(0, 1, 20 * us_ps));
    r.sys = std::make_unique<core::system>(
        r.members, std::vector<std::shared_ptr<core::member_link>>{r.links[0]});
    core::host_future<core::pause> pending;
    {
      auto const                  held = r.sys->lock();
      std::vector<core::sys_time> offsets(3);
      r.sys->start(held, offsets);
      pending = r.sys->resume(held, core::sys_time{10'000 * ms_ps});
    }
    std::this_thread::sleep_for(std::chrono::microseconds{round * 37});
    r.sys->close();
    CHECK(bounded_get(pending).reason == core::pause_reason::closed);
    for(auto const& one : r.members)
    {
      CHECK(parked(one));
    }
    auto const held = r.sys->lock();
    CHECK_THROWS_AS(std::ignore = r.sys->resume(held), core::machine_closed);
  }
}

namespace
{
constexpr popcorn::address scratch_code = 0x2004'0000;
constexpr std::uint16_t    thumb_nop    = 0xbf00;
constexpr std::uint16_t    branch_self  = 0xe7fe;
constexpr std::uint32_t    logged_kind  = 1;

struct long_block
{
  popcorn::testing::test_arch* module{};
  core::machine*               target{};
  vtime                        start{};
};

auto long_block_member(long_block& made) -> core::member_ref
{
  return member<popcorn::testing::test_arch>(
      "calls", "spin_forever", [&made](popcorn::testing::machine_fixture<>& f) {
        std::vector<std::uint16_t> code(400, thumb_nop);
        code.push_back(branch_self);
        for(std::size_t index = 0; index < code.size(); ++index)
        {
          REQUIRE(f.target->mem().write(scratch_code + 2 * index, 2, code[index]));
        }
        f.set("pc", scratch_code);
        made.module    = f.module;
        made.target    = f.target.get();
        made.start     = f.target->virtual_clock().time();
        auto const now = f.target->virtual_clock().now().value;
        std::ignore    = f.module->attached_events().schedule(icount{now + 100}, logged_kind, 1);
        std::ignore    = f.module->attached_events().schedule(icount{now + 300}, logged_kind, 3);
      });
}
}

TEST_CASE("a lane event drained into a block held past the barrier fires in key order")
{
  constexpr std::int64_t arrival = 200 * 250'000;
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    long_block   made;
    rig          r{
        .members = {member("alu", "alu_entry"), long_block_member(made)}
    };
    r.build(how);
    r.links[0]->on_drain = [&made, posted = false](std::int64_t barrier) mutable {
      if(posted or barrier <= arrival - 20 * us_ps)
      {
        return;
      }
      posted      = true;
      std::ignore = made.module->attached_events().schedule_at(
          vtime{made.start.ps + static_cast<std::uint64_t>(arrival)}, logged_kind, 50, 1,
          made.target->virtual_clock());
    };
    REQUIRE(r.run(300 * us_ps).reason == core::pause_reason::system_time);
    std::vector<std::uint64_t> order;
    core::access(*r.members[1].on, 0, [&](core::machine&) {
      for(auto const& one : made.module->event_log)
      {
        order.push_back(one.payload);
      }
    });
    CHECK(order == std::vector<std::uint64_t>{1, 50, 3});
  }
}

TEST_CASE("a TIME run whose T lies in a block past several barriers dispatches up to T only")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const latency : {20 * us_ps, 200 * us_ps})
  {
    for(auto const& how : {variants()[0], variants()[1], variants()[2]})
    {
      CAPTURE(latency);
      CAPTURE(how.name);
      long_block made;
      rig        r{
          .members = {member("alu", "alu_entry"), long_block_member(made)}
      };
      r.build(how, latency);
      REQUIRE(r.run(60 * us_ps).reason == core::pause_reason::system_time);
      std::vector<std::uint64_t> order;
      core::access(*r.members[1].on, 0, [&](core::machine&) {
        for(auto const& one : made.module->event_log)
        {
          order.push_back(one.payload);
        }
      });
      CHECK(order == std::vector<std::uint64_t>{1});
      auto dump = r.dump();
      dump.insert(dump.end(), order.begin(), order.end());
      if(reference)
      {
        CHECK(dump == *reference);
      }
      reference = dump;
    }
  }
}

namespace
{
auto alu_counting(std::uint32_t loops) -> core::member_ref
{
  return member<popcorn::testing::test_arch>(
      "alu", "alu_entry", [loops](popcorn::testing::machine_fixture<>& f) { f.set("r0", loops); });
}

struct delivery
{
  int          reason{};
  std::size_t  member{};
  std::int64_t at{};

  friend auto operator==(delivery const&, delivery const&) -> bool = default;
};

auto delivered(core::pause const& one) -> delivery
{
  return {
      .reason = static_cast<int>(one.reason), .member = one.member.value_or(99), .at = one.at.ps};
}
}

TEST_CASE("goals to two addresses deliver each at its point, the released one halted after")
{
  std::optional<std::pair<std::vector<std::uint64_t>, std::vector<delivery>>> reference;
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{
        .members = {alu_counting(2000), alu_counting(6000)}
    };
    r.build(how);
    auto const            done = sym("alu", "alu_done");
    auto                  a    = r.goal(0, {.until = done});
    auto                  b    = r.goal(1, {.until = done});
    std::vector<delivery> order;
    auto const            first = r.run({});
    order.push_back(delivered(first));
    REQUIRE(first.reason == core::pause_reason::delivered);
    CHECK(first.member == 0);
    REQUIRE(a.done());
    CHECK(bounded_get(a).stopped.reason == stop_reason::address);
    CHECK(bounded_get(a).at == first.at);
    CHECK_FALSE(b.done());
    {
      auto const held = r.sys->lock();
      CHECK(r.sys->undecided(held) == std::vector<std::size_t>{0});
      CHECK_THROWS_AS(std::ignore = r.sys->resume(held), std::logic_error);
    }
    r.release(0);
    auto const second = r.run({});
    order.push_back(delivered(second));
    REQUIRE(second.member == 1);
    CHECK(bounded_get(b).stopped.reason == stop_reason::address);
    CHECK(r.now_of(0) == second.at.ps);
    r.release(1);
    {
      auto const held = r.sys->lock();
      r.sys->finish(held);
      CHECK_THROWS_AS(std::ignore = r.sys->resume(held), std::logic_error);
    }
    core::access(*r.members[0].on, 0, [](core::machine& m) { CHECK_FALSE(m.core_held()); });
    std::pair seen{r.dump(), order};
    if(reference)
    {
      CHECK(seen == *reference);
    }
    reference = seen;
  }
}

TEST_CASE("two goals resolved in one window deliver by time, then by member index")
{
  for(auto const& how : {variants()[0], variants()[1], variants()[4]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
    };
    r.build(how);
    auto       a     = r.goal(0, {.budget = icount{150}});
    auto       b     = r.goal(1, {.budget = icount{100}});
    auto const first = r.run({});
    CHECK(first.member == 1);
    r.release(1);
    auto const second = r.run({});
    CHECK(second.member == 0);
    CHECK(first.at < second.at);

    rig tie{
        .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
    };
    tie.build(how);
    auto       c     = tie.goal(0, {.budget = icount{100}});
    auto       d     = tie.goal(1, {.budget = icount{100}});
    auto const lower = tie.run({});
    CHECK(lower.member == 0);
    tie.release(0);
    auto const upper = tie.run({});
    CHECK(upper.member == 1);
    CHECK(upper.at == lower.at);
  }
}

TEST_CASE("a goal re-issued at its delivered point resolves before a later entry already found")
{
  std::optional<std::vector<delivery>> reference;
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{
        .members = {
                    member("alu", "alu_entry"), member("alu", "alu_entry"), member("alu", "alu_entry")}
    };
    r.links.push_back(std::make_shared<fake_link>(0, 1, 20 * us_ps / (how.lowered == 0 ? 1 : 3)));
    r.sys = std::make_unique<core::system>(
        r.members, std::vector<std::shared_ptr<core::member_link>>{r.links[0]}, how.bounds);
    {
      auto const                  held = r.sys->lock();
      std::vector<core::sys_time> offsets(3);
      r.sys->start(held, offsets);
    }
    auto                  a = r.goal(0, {.budget = icount{100}});
    auto                  b = r.goal(1, {.budget = icount{150}});
    auto                  c = r.goal(2, {.budget = icount{400}});
    std::vector<delivery> order;
    order.push_back(delivered(r.run({})));
    auto const executed = core::access(
        *r.members[0].on, 0, [](core::machine& m) { return m.virtual_clock().now().value; });
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    auto again = r.goal(0, {.budget = icount{20}});
    order.push_back(delivered(r.run({})));
    CHECK(
        core::access(
            *r.members[0].on, 0, [](core::machine& m) { return m.virtual_clock().now().value; })
        >= executed + 20);
    r.release(0);
    order.push_back(delivered(r.run({})));
    r.release(1);
    order.push_back(delivered(r.run({})));
    REQUIRE(order.size() == 4);
    CHECK(order[0].member == 0);
    CHECK(order[1].member == 0);
    CHECK(order[2].member == 1);
    CHECK(order[3].member == 2);
    CHECK(order[0].at < order[1].at);
    CHECK(order[1].at < order[2].at);
    if(reference)
    {
      CHECK(order == *reference);
    }
    reference = order;
  }
}

TEST_CASE("a system that fails to link a member leaves the members it linked free")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
  };
  core::host_future<core::goal_result> busy;
  {
    auto const held_host = r.members[1].on->lock();
    busy = r.members[1].on->run(held_host, 0, core::run_goal{.budget = icount{1'000'000'000'000}});
  }
  CHECK_THROWS_AS(r.build(variants()[0]), popcorn::machine_busy);
  r.members[1].on->cancel(0);
  CHECK_THROWS_AS(std::ignore = bounded_get(busy), core::operation_cancelled);
  core::host_future<core::goal_result> own;
  {
    auto const held_host = r.members[0].on->lock();
    own                  = r.members[0].on->run(held_host, 0, core::run_goal{.budget = icount{10}});
  }
  CHECK(bounded_get(own).stopped.reason == stop_reason::budget);
}

TEST_CASE("a system with no arrival hook runs the same windows as one with a counting hook")
{
  std::atomic<std::uint64_t> arrivals{0};
  rig                        plain{.members = sleeper_and_runner()};
  rig                        counted{
      .members = sleeper_and_runner(),
      .arrival = [&arrivals](std::size_t) { arrivals.fetch_add(1); },
  };
  plain.build(variants()[0]);
  counted.build(variants()[0]);
  auto const bare   = plain.run(1 * ms_ps);
  auto const hooked = counted.run(1 * ms_ps);
  CHECK(bare.reason == hooked.reason);
  CHECK(bare.at == hooked.at);
  CHECK(bare.windows == hooked.windows);
  CHECK(bare.windows > 0);
  CHECK(arrivals.load() >= 2 * hooked.windows);
}

auto holding_rig(std::atomic<bool>& held) -> rig
{
  return rig{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")},
      .arrival =
          [&held](std::size_t index) {
            if(index == 1)
            {
              held.store(true);
              held.notify_all();
            }
                  },
  };
}

auto close_holding(rig& r, std::atomic<bool> const& held) -> core::host_future<core::goal_reached>
{
  r.build(variants()[0]);
  auto                           endless = r.goal(0, {.budget = icount{1'000'000'000'000}});
  core::host_future<core::pause> pending;
  {
    auto const held_system = r.sys->lock();
    pending                = r.sys->resume(held_system, std::nullopt);
  }
  held.wait(false);
  r.sys->close();
  REQUIRE(bounded_get(pending).reason == core::pause_reason::closed);
  return endless;
}

TEST_CASE("a closed system releases its members before its closed pause is out")
{
  std::atomic<bool>                    held{};
  auto                                 r       = holding_rig(held);
  auto const                           endless = close_holding(r, held);
  core::host_future<core::goal_result> own;
  {
    auto const held_host = r.members[1].on->lock();
    own                  = r.members[1].on->run(held_host, 0, core::run_goal{.budget = icount{10}});
  }
  CHECK(bounded_get(own).stopped.reason == stop_reason::budget);
  core::access(*r.members[1].on, 0, [](core::machine& m) { CHECK_FALSE(m.core_held()); });
}

TEST_CASE("a member its closed system held takes a call before any run")
{
  std::atomic<bool>               held{};
  auto                            r         = holding_rig(held);
  auto const                      endless   = close_holding(r, held);
  auto&                           on        = *r.members[1].on;
  auto const                      held_host = on.lock();
  core::owner_scope const         owning{on, held_host};
  auto&                           target = on.member(held_host, 0);
  popcorn::arch::call_frame const frame{
      .entry           = sym("alu", "alu_entry"),
      .returns         = popcorn::arch::value_kind::i32,
      .abi             = popcorn::arch::float_abi::soft,
      .return_sentinel = 0x3000'0000};
  REQUIRE(target.core_held());
  CHECK_THROWS_AS(target.begin_call(frame), popcorn::machine_busy);
  on.give_back_core(held_host, 0);
  CHECK_FALSE(target.core_held());
  target.begin_call(frame);
  CHECK(target.in_call());
  std::ignore = target.end_call();
  CHECK_FALSE(target.core_held());
}

TEST_CASE("a lone goal posted while its closed system is destroyed reads no link unlocked")
{
  std::atomic<bool>                    held{};
  auto                                 r       = holding_rig(held);
  auto const                           endless = close_holding(r, held);
  auto&                                on      = *r.members[1].on;
  std::atomic<bool>                    inside{};
  std::atomic<bool>                    destroyed{};
  core::host_future<core::goal_result> own;
  std::jthread                         poster{[&] {
    auto const held_host = on.lock();
    own                  = on.run(
        held_host, 0, core::run_goal{.budget = icount{1'000'000'000'000}, .stop_when = [&] {
                                       if(not inside.exchange(true, std::memory_order_relaxed))
                                       {
                                         while(not destroyed.load(std::memory_order_relaxed))
                                         {
                                           std::this_thread::yield();
                                         }
                                       }
                                       return false;
                                     }});
  }};
  while(not inside.load(std::memory_order_relaxed))
  {
    std::this_thread::yield();
  }
  r.sys.reset();
  destroyed.store(true, std::memory_order_relaxed);
  poster.join();
  on.cancel(0);
  CHECK_THROWS_AS(std::ignore = bounded_get(own), core::operation_cancelled);
  core::access(on, 0, [](core::machine& m) { CHECK_FALSE(m.core_held()); });
}

TEST_CASE("a member goal arriving at its until address stops there with nothing executed")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    for(auto const arrive : {false, true})
    {
      CAPTURE(how.name);
      CAPTURE(arrive);
      long_block made;
      rig        r{
          .members = {member("alu", "alu_entry"), long_block_member(made)}
      };
      r.build(how);
      core::member_goal wanted{.until = scratch_code, .until_time = core::sys_time{50 * us_ps}};
      if(arrive)
      {
        wanted.arrive_at = {scratch_code};
      }
      auto goal = r.goal(1, std::move(wanted));
      REQUIRE(r.run({}).member == 1);
      auto const reached  = bounded_get(goal);
      auto const executed = [&] {
        auto const held = r.sys->lock();
        return r.sys->executed_of(held, 1).value;
      }();
      if(arrive)
      {
        CHECK(reached.stopped.reason == stop_reason::address);
        CHECK(executed == 0);
      }
      else
      {
        CHECK(reached.stopped.reason == stop_reason::time);
        CHECK(executed > 0);
      }
    }
  }
}

TEST_CASE("a member goal with several until addresses stops at the first one reached")
{
  constexpr popcorn::address near  = scratch_code + 2 * 100;
  constexpr popcorn::address far   = scratch_code + 2 * 300;
  auto const                 pc_of = [](rig& r) {
    return core::access(*r.members[1].on, 0, [](core::machine& m) {
      return static_cast<popcorn::address>(m.regs().read(*m.regs().find("pc")));
    });
  };
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    long_block made;
    rig        r{
        .members = {member("alu", "alu_entry"), long_block_member(made)}
    };
    r.build(how);
    auto const both = [&] {
      return core::member_goal{
          .until = far, .until_also = {near}, .until_time = core::sys_time{1 * ms_ps}};
    };
    auto first = r.goal(1, both());
    REQUIRE(r.run({}).member == 1);
    CHECK(bounded_get(first).stopped.reason == stop_reason::address);
    CHECK(pc_of(r) == near);
    auto second = r.goal(1, both());
    REQUIRE(r.run({}).member == 1);
    CHECK(bounded_get(second).stopped.reason == stop_reason::address);
    CHECK(pc_of(r) == far);
    auto const held = r.sys->lock();
    CHECK(r.sys->executed_of(held, 1).value == 300);
  }
}

TEST_CASE("a goal posted to a halted member while paused starts at the delivered point")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
    };
    r.build(how);
    auto       a     = r.goal(0, {.budget = icount{777}});
    auto const first = r.run({});
    REQUIRE(first.member == 0);
    CHECK(r.now_of(1) == first.at.ps);
    auto const before = core::access(
        *r.members[1].on, 0, [](core::machine& m) { return m.virtual_clock().now().value; });
    auto c = r.goal(1, {.budget = icount{10}});
    r.release(0);
    auto const second = r.run({});
    REQUIRE(second.member == 1);
    CHECK(bounded_get(c).stopped.reason == stop_reason::budget);
    CHECK(
        core::access(
            *r.members[1].on, 0, [](core::machine& m) { return m.virtual_clock().now().value; })
            - before
        < 20);
  }
}

TEST_CASE("goal stops past a barrier dispatch the lane event before them at any quantum")
{
  struct shape
  {
    std::string_view name;
    core::member_goal (*goal)();
    stop_reason reason;
  };
  std::vector<shape> const shapes{
      {"budget",  [] { return core::member_goal{.budget = icount{300}}; },                    stop_reason::budget},
      {"address", [] { return core::member_goal{.until = scratch_code + 2 * 400}; },
       stop_reason::address                                                                                      },
      {"time",    [] { return core::member_goal{.until_time = core::sys_time{60 * us_ps}}; },
       stop_reason::time                                                                                         },
  };
  constexpr std::int64_t arrival = 200 * 250'000;
  for(auto const& [name, wanted, reason] : shapes)
  {
    std::optional<std::vector<std::uint64_t>> reference;
    for(auto const latency : {20 * us_ps, 200 * us_ps})
    {
      for(auto const& how : {variants()[0], variants()[1]})
      {
        CAPTURE(name);
        CAPTURE(latency);
        CAPTURE(how.name);
        long_block made;
        rig        r{
            .members = {member("alu", "alu_entry"), long_block_member(made)}
        };
        r.build(how, latency);
        r.links[0]->on_drain = [&made, posted = false](std::int64_t barrier) mutable {
          if(posted or barrier <= arrival - 20 * us_ps)
          {
            return;
          }
          posted      = true;
          std::ignore = made.module->attached_events().schedule_at(
              vtime{made.start.ps + static_cast<std::uint64_t>(arrival)}, logged_kind, 50, 1,
              made.target->virtual_clock());
        };
        if(latency > 20 * us_ps)
        {
          std::ignore          = core::access(*r.members[1].on, 0, [&](core::machine&) {
            return made.module->attached_events().schedule_at(
                vtime{made.start.ps + static_cast<std::uint64_t>(arrival)}, logged_kind, 50, 1,
                made.target->virtual_clock());
          });
          r.links[0]->on_drain = {};
        }
        auto       goal    = r.goal(1, wanted());
        auto const stopped = r.run({});
        REQUIRE(stopped.member == 1);
        CHECK(bounded_get(goal).stopped.reason == reason);
        std::vector<std::uint64_t> order;
        core::access(*r.members[1].on, 0, [&](core::machine&) {
          for(auto const& one : made.module->event_log)
          {
            order.push_back(one.payload);
          }
        });
        order.push_back(static_cast<std::uint64_t>(stopped.at.ps));
        if(reference)
        {
          CHECK(order == *reference);
        }
        reference = order;
      }
    }
  }
}

TEST_CASE("a stamped write on a halted member lands exactly at its time during a peer's goal")
{
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{
        .members = {member("alu", "alu_entry"), member("idle", "idle_budget")}
    };
    r.build(how);
    auto       goal  = r.goal(0, {.budget = icount{4000}});
    auto const local = core::access(
        *r.members[1].on, 0, [](core::machine& m) { return m.virtual_clock().time().ps; });
    auto const               at = vtime{local + 333 * us_ps + 250'000};
    core::host_future<vtime> landed;
    {
      auto const held_host = r.members[1].on->lock();
      landed               = r.members[1].on->post(held_host, 0, [](core::machine&) {}, at);
    }
    REQUIRE(r.run({}).member == 0);
    CHECK(bounded_get(landed) == at);
  }
}

TEST_CASE("a stamped write on a sleeping goal member lands at its time, not at the barrier")
{
  for(auto const& how : {variants()[0], variants()[1], variants()[2]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {member("alu", "alu_entry"), member("idle", "idle_forever")}
    };
    r.build(how);
    auto       peer  = r.goal(0, {.budget = icount{4000}});
    auto       sleep = r.goal(1, {.until = popcorn::address{0x0800'0001}});
    auto const local = core::access(
        *r.members[1].on, 0, [](core::machine& m) { return m.virtual_clock().time().ps; });
    auto const               at = vtime{local + 333 * us_ps + 250'000};
    core::host_future<vtime> landed;
    {
      auto const held_host = r.members[1].on->lock();
      landed               = r.members[1].on->post(held_host, 0, [](core::machine&) {}, at);
    }
    REQUIRE(r.run({}).member == 0);
    CHECK(bounded_get(landed) == at);
  }
}

TEST_CASE("a stamp overshot by a block past the barrier sees every event up to that block's end")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const stamp_at : {std::int64_t{19 * us_ps}, std::int64_t{30 * us_ps}})
  {
    for(auto const latency : {20 * us_ps, 400 * us_ps})
    {
      for(auto const& how : {variants()[0], variants()[1]})
      {
        CAPTURE(stamp_at);
        CAPTURE(latency);
        CAPTURE(how.name);
        long_block made;
        rig        r{
            .members = {member("alu", "alu_entry"), long_block_member(made)}
        };
        r.build(how, latency);
        std::vector<std::uint64_t> seen;
        core::host_future<vtime>   landed;
        {
          auto const held_host = r.members[1].on->lock();
          landed               = r.members[1].on->post(
              held_host, 0,
              [&](core::machine&) {
                for(auto const& one : made.module->event_log)
                {
                  seen.push_back(one.payload);
                }
              },
              vtime{made.start.ps + static_cast<std::uint64_t>(stamp_at)});
        }
        REQUIRE(r.run(150 * us_ps).reason == core::pause_reason::system_time);
        CHECK(bounded_get(landed).ps >= made.start.ps + 100 * us_ps);
        CHECK(seen == std::vector<std::uint64_t>{1, 3});
        if(reference)
        {
          CHECK(seen == *reference);
        }
        reference = seen;
      }
    }
  }
}

TEST_CASE("a pause right after a held slice leaves a stamp to a plain run, after the held events")
{
  long_block made;
  rig        r{
      .members = {member("alu", "alu_entry"), long_block_member(made)}
  };
  r.build(variants()[0]);
  std::vector<std::uint64_t> seen;
  core::host_future<vtime>   landed;
  {
    auto const held_host = r.members[1].on->lock();
    landed               = r.members[1].on->post(
        held_host, 0,
        [&](core::machine& m) {
          MESSAGE(
              "body at ", m.virtual_clock().time().ps - made.start.ps, " pending ",
              m.pending_events(), " log ", made.module->event_log.size());
          for(auto const& one : made.module->event_log)
          {
            seen.push_back(one.payload);
          }
        },
        vtime{made.start.ps + 30 * us_ps});
  }
  REQUIRE(r.run(20 * us_ps).reason == core::pause_reason::system_time);
  CHECK_FALSE(landed.done());
  {
    auto const held = r.sys->lock();
    r.sys->finish(held);
  }
  r.sys.reset();
  core::host_future<core::goal_result> plain;
  {
    auto const held_host = r.members[1].on->lock();
    plain                = r.members[1].on->run(held_host, 0, {.budget = icount{1}});
  }
  std::ignore = bounded_get(plain);
  CHECK(bounded_get(landed).ps >= made.start.ps + 100 * us_ps);
  CHECK(seen == std::vector<std::uint64_t>{1, 3});
}

namespace
{
auto sleeper_with_event(std::uint64_t after) -> core::member_ref
{
  return member<popcorn::testing::test_arch>(
      "idle", "idle_forever", [after](popcorn::testing::machine_fixture<>& f) {
        auto const now = f.target->virtual_clock().now().value;
        std::ignore    = f.module->attached_events().schedule(icount{now + after}, logged_kind, 7);
      });
}
}

TEST_CASE("members asleep with nothing due pause as IDLE at the latest quiescent point")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{
        .members = {sleeper_with_event(400), sleeper_with_event(9000)}
    };
    r.build(how);
    auto       a       = r.goal(0, {.until = popcorn::address{0x0800'0001}});
    auto       b       = r.goal(1, {.until = popcorn::address{0x0800'0001}});
    auto const stopped = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::idle);
    CHECK(stopped.member == 1);
    CHECK(r.now_of(0) == stopped.at.ps);
    CHECK(r.now_of(1) == stopped.at.ps);
    CHECK(bounded_get(a).stopped.reason == stop_reason::idle);
    CHECK(bounded_get(b).stopped.reason == stop_reason::idle);
    CHECK(bounded_get(a).at == stopped.at);
    auto const start = core::access(
        *r.members[1].on, 0, [](core::machine& m) { return m.virtual_clock().time().ps; });
    CHECK(start == static_cast<std::uint64_t>(stopped.at.ps));
    {
      auto const held = r.sys->lock();
      CHECK(r.sys->undecided(held) == std::vector<std::size_t>{0, 1});
    }
    auto dump = r.dump();
    dump.push_back(static_cast<std::uint64_t>(stopped.at.ps));
    if(reference)
    {
      CHECK(dump == *reference);
    }
    reference = dump;
  }
}

TEST_CASE("a member waiting on a timer past the barrier is not idle")
{
  rig r{
      .members = {member("idle", "idle_entry"), sleeper_with_event(100)}
  };
  r.build(variants()[0]);
  REQUIRE(r.run(100 * us_ps).reason == core::pause_reason::system_time);
  auto                           timed = r.goal(0, {.until = popcorn::address{0x0800'0001}});
  auto                           other = r.goal(1, {.until = popcorn::address{0x0800'0001}});
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds{20});
  r.sys->request_pause();
  auto const stopped = bounded_get(pending);
  CHECK(stopped.reason == core::pause_reason::requested);
  CHECK(stopped.windows > 10);
  CHECK_FALSE(timed.done());
  CHECK_FALSE(other.done());
  auto const held = r.sys->lock();
  r.sys->withdraw(held, 0);
  CHECK_THROWS_AS(std::ignore = bounded_get(timed), core::operation_cancelled);
  CHECK_THROWS_AS(r.sys->withdraw(held, 0), std::logic_error);
  CHECK(r.sys->undecided(held).empty());
}

TEST_CASE("an IDLE pause resolves goals that are not open and keeps the open ones")
{
  rig r{
      .members = {sleeper_with_event(400), sleeper_with_event(900)}
  };
  r.build(variants()[0]);
  auto       closed_goal = r.goal(0, {.until = popcorn::address{0x0800'0001}});
  auto       open        = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
  auto const stopped     = r.run({});
  REQUIRE(stopped.reason == core::pause_reason::idle);
  CHECK(bounded_get(closed_goal).stopped.reason == stop_reason::idle);
  CHECK_FALSE(open.done());
  auto const held = r.sys->lock();
  CHECK(r.sys->undecided(held) == std::vector<std::size_t>{0});
}

namespace
{
constexpr std::int64_t parking_stop = 1 * ms_ps + 3 * us_ps + 250'000;

auto sleeper_clock(rig const& r, std::size_t member) -> std::int64_t
{
  return static_cast<std::int64_t>(core::access(
      *r.members[member].on, 0, [](core::machine& m) { return m.virtual_clock().time().ps; }));
}

auto parking_quanta() -> std::vector<variant>
{
  auto quanta = variants();
  quanta.push_back({.name = "q=l/7", .lowered = 7});
  return quanta;
}

auto sleeper_and_stopper() -> std::vector<core::member_ref>
{
  return {member("idle", "idle_forever"), member("alu", "alu_entry")};
}

struct park_wake
{
  std::shared_ptr<std::atomic<bool>>        armed = std::make_shared<std::atomic<bool>>(false);
  std::shared_ptr<std::atomic<int>>         woken = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<std::atomic<int>>         held  = std::make_shared<std::atomic<int>>(0);
  bool                                      timer{true};
  bool                                      throws{};
  bool                                      resets{};
  bool                                      hook_throws{};
  bool                                      lands{};
  std::shared_ptr<std::atomic<int>>         hook_threw = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<std::atomic<core::host*>> await_idle{};
};

constexpr int hook_throw_cap   = 1000;
constexpr int await_idle_polls = 10'000'000;

auto sleeper_woken_at_park(park_wake const& wake) -> core::member_ref
{
  popcorn::testing::machine_fixture<throwing_arch> f{m33(), "idle", core::machine_options{}};
  f.set("pc", sym("idle", "idle_forever"));
  f.set("r0", 0);
  auto* const                                 module = f.module;
  std::vector<std::unique_ptr<core::machine>> machines;
  machines.push_back(std::move(f.target));
  auto const       self = std::make_shared<std::atomic<core::host*>>(nullptr);
  core::host_hooks hooks{.boundary = [wake, self, module](core::member_id who) {
    if(wake.hook_throws and wake.armed->load() and wake.hook_threw->fetch_add(1) < hook_throw_cap)
    {
      throw test_failure("boundary hook");
    }
    if(not wake.armed->exchange(false))
    {
      return;
    }
    auto& target = self->load()->member_inline(who);
    wake.held->fetch_add(target.core_held() ? 1 : 0);
    if(wake.lands)
    {
      core::land_host_input(target);
    }
    auto started = true;
    if(wake.throws or wake.resets)
    {
      auto const now = target.virtual_clock().now().value;
      std::ignore    = module->attached_events().schedule(
          icount{now + 40}, wake.throws ? throwing_arch::throw_event : throwing_arch::reset_event,
          0);
    }
    if(wake.timer)
    {
      started = target.mem().write(0xE000'E014, 4, 40) and target.mem().write(0xE000'E010, 4, 1);
    }
    wake.woken->fetch_add(started ? 1 : 100);
    if(wake.await_idle)
    {
      auto* const other = wake.await_idle->load();
      auto        polls = 0;
      for(; polls < await_idle_polls; ++polls)
      {
        {
          auto const held = other->lock();
          if(not other->busy(held, 0))
          {
            break;
          }
        }
        std::this_thread::yield();
      }
      if(polls == await_idle_polls)
      {
        wake.woken->fetch_add(100);
      }
    }
  }};
  auto             on =
      std::make_shared<core::host>(std::move(machines), core::slice_bounds{}, std::move(hooks));
  self->store(on.get());
  return {.on = std::move(on), .name = "idle_forever"};
}
}

TEST_CASE("a member stop parks a sleeping running member at the stop's time, at any quantum")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : parking_quanta())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{.members = sleeper_and_stopper()};
    r.build(how);
    auto       sleeping = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 1);
    CHECK(stopped.at.ps >= parking_stop);
    CHECK(bounded_get(stopping).at == stopped.at);
    CHECK_FALSE(sleeping.done());
    CHECK(r.now_of(0) == stopped.at.ps);
    CHECK(sleeper_clock(r, 0) == stopped.at.ps);
    auto dump = r.dump();
    dump.push_back(static_cast<std::uint64_t>(stopped.at.ps));
    if(reference)
    {
      CHECK(dump == *reference);
    }
    else
    {
      reference = dump;
    }
  }
}

TEST_CASE("a sleeping member that ran past a member stop's time stays where it fell asleep")
{
  constexpr std::int64_t woken = 1 * ms_ps + 10 * us_ps;
  for(auto const& how : {variants()[0], variants()[2]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {sleeper_with_event(woken / 250'000), member("alu", "alu_entry")}
    };
    r.build(how);
    auto       sleeping = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 1);
    REQUIRE(stopped.at.ps < woken);
    CHECK(r.now_of(0) == woken);
    CHECK(sleeper_clock(r, 0) == woken);
    CHECK_FALSE(sleeping.done());
  }
}

TEST_CASE(
    "a sleeper's open goal is asked once when its core falls asleep, before a member stop's time")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake const wake;
    rig             r{
        .members = {sleeper_woken_at_park(wake), member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto const asked           = std::make_shared<std::atomic<int>>(0);
    auto       sleeping        = r.goal(
        0, {.until     = popcorn::address{0x0800'0001},
            .budget    = icount{100},
            .exact     = icount{100},
            .stop_when = [asked] { return ++*asked > 0; },
            .open      = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 0);
    CHECK(stopped.at.ps < parking_stop);
    auto const reached = bounded_get(sleeping);
    CHECK(reached.stopped.reason == stop_reason::user);
    CHECK(reached.at == stopped.at);
    CHECK(asked->load() == 1);
    CHECK_FALSE(stopping.done());
    CHECK(wake.woken->load() == 0);
    CHECK(r.now_of(0) == stopped.at.ps);
  }
}

TEST_CASE(
    "a sleeper's open goal is asked once at its fall, not again while it stays asleep across "
    "rounds")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake const wake;
    rig             r{
        .members = {sleeper_woken_at_park(wake), member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto const asked           = std::make_shared<std::atomic<int>>(0);
    auto       sleeping        = r.goal(
        0, {.until  = popcorn::address{0x0800'0001},
            .budget = icount{100},
            .exact  = icount{100},
            .stop_when =
                [asked] {
                  ++*asked;
                  return false;
                },
            .open = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 1);
    CHECK(bounded_get(stopping).at == stopped.at);
    CHECK_FALSE(sleeping.done());
    CHECK(asked->load() == 1);
  }
}

TEST_CASE("a second goal of a member that stays asleep is asked at once, after a parked round")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake const wake;
    rig             r{
        .members = {sleeper_woken_at_park(wake), member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto const asked           = std::make_shared<std::atomic<int>>(0);
    auto const goal_for        = [&asked] {
      return core::member_goal{
          .until     = popcorn::address{0x0800'0001},
          .budget    = icount{100},
          .exact     = icount{100},
          .stop_when = [asked] { return ++*asked > 0; },
          .open      = true};
    };
    auto       first     = r.goal(0, goal_for());
    auto       stop      = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const delivered = r.run({});
    REQUIRE(delivered.reason == core::pause_reason::delivered);
    CHECK(bounded_get(first).stopped.reason == stop_reason::user);
    CHECK(asked->load() == 1);
    r.release(0);
    auto       second = r.goal(0, goal_for());
    auto const next   = r.run({});
    REQUIRE(next.reason == core::pause_reason::delivered);
    CHECK(bounded_get(second).stopped.reason == stop_reason::user);
    CHECK(asked->load() == 2);
  }
}

TEST_CASE("an error a model event raises on a sleeper's way to a member stop's time lands there")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake wake;
    wake.timer  = false;
    wake.throws = true;
    rig r{
        .members = {sleeper_woken_at_park(wake), member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto       sleeping        = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping        = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped         = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 1);
    CHECK(wake.woken->load() == 1);
    CHECK(wake.held->load() == 0);
    CHECK_FALSE(sleeping.done());
    CHECK(r.now_of(0) == stopped.at.ps);
    auto       later = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
    auto const next  = r.run({});
    REQUIRE(next.reason == core::pause_reason::error);
    CHECK(next.member == 0);
    CHECK(next.at == stopped.at);
    CHECK_THROWS_AS(std::rethrow_exception(next.error), test_failure);
    CHECK_THROWS_AS(std::ignore = bounded_get(sleeping), test_failure);
  }
}

TEST_CASE("an event a raw boundary hook schedules during an IDLE move is taken at the pause point")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake const wake;
    rig             r{
        .members = {sleeper_woken_at_park(wake), sleeper_with_event(9000)}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto       sleeping        = r.goal(0, {.until = sym("idle", "tick_handler")});
    auto       other           = r.goal(1, {.until = popcorn::address{0x0800'0001}});
    auto const stopped         = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::idle);
    CHECK(wake.woken->load() == 1);
    CHECK(wake.held->load() == 0);
    CHECK(r.now_of(0) == stopped.at.ps);
    CHECK(
        core::access(
            *r.members[0].on, 0,
            [](core::machine& m) { return m.mem().read(sym("idle", "ticks"), 4).value_or(1); })
        == 0);
    CHECK(sleeping.done());
    auto again = std::move(sleeping);
    if(again.done())
    {
      CHECK(again.get().stopped.reason == stop_reason::idle);
      CHECK(again.get().at == stopped.at);
      again = r.goal(0, {.until = sym("idle", "tick_handler")});
    }
    r.release(1, true);
    auto const next = r.run(stopped.at.ps + 100 * us_ps);
    REQUIRE(next.reason == core::pause_reason::delivered);
    CHECK(next.member == 0);
    CHECK(next.at >= stopped.at);
    REQUIRE(again.done());
    CHECK(again.get().at == next.at);
    auto dump = r.dump();
    dump.push_back(static_cast<std::uint64_t>(stopped.at.ps));
    dump.push_back(static_cast<std::uint64_t>(next.at.ps));
    if(reference)
    {
      CHECK(dump == *reference);
    }
    else
    {
      reference = dump;
    }
  }
}

TEST_CASE("an error found on a sleeper's way to a member stop's time holds it there at resume")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake wake;
    wake.throws = true;
    rig r{
        .members = {sleeper_woken_at_park(wake), member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto       sleeping        = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping        = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped         = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 1);
    CHECK(wake.woken->load() == 1);
    CHECK(wake.held->load() == 0);
    auto const executed = [&r] {
      auto const held = r.sys->lock();
      return r.sys->executed_of(held, 0).value;
    };
    auto const before = executed();
    auto       later  = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
    auto const next   = r.run({});
    REQUIRE(next.reason == core::pause_reason::error);
    CHECK(next.member == 0);
    CHECK(next.at == stopped.at);
    CHECK(executed() == before);
    CHECK(
        core::access(
            *r.members[0].on, 0,
            [](core::machine& m) { return m.mem().read(sym("idle", "ticks"), 4).value_or(1); })
        == 0);
    CHECK(r.now_of(0) == stopped.at.ps);
    CHECK_THROWS_AS(std::ignore = bounded_get(sleeping), test_failure);
  }
}

TEST_CASE("a stop found on a sleeper's way to a member stop's time goes with the goal withdrawn")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake wake;
    wake.timer       = false;
    wake.resets      = true;
    auto sleeper     = sleeper_woken_at_park(wake);
    sleeper.on_reset = popcorn::core::reset_request_policy::stop;
    rig r{
        .members = {sleeper, member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto       sleeping        = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping        = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped         = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 1);
    CHECK(wake.woken->load() == 1);
    CHECK_FALSE(sleeping.done());
    {
      auto const held = r.sys->lock();
      r.sys->withdraw(held, 0);
    }
    CHECK_THROWS_AS(std::ignore = bounded_get(sleeping), core::operation_cancelled);
    auto       again = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       later = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
    auto const next  = r.run({});
    REQUIRE(next.reason == core::pause_reason::delivered);
    CHECK(next.member == 1);
    CHECK(next.at.ps >= 2 * parking_stop);
    CHECK_FALSE(again.done());
  }
}

TEST_CASE("a boundary hook that throws before a sleeper moves ends its move with one error")
{
  for(bool const idle : {false, true})
  {
    for(auto const& how : {variants()[0], variants()[1]})
    {
      CAPTURE(idle);
      CAPTURE(how.name);
      park_wake wake;
      wake.timer       = false;
      wake.hook_throws = true;
      rig r{
          .members = {
                      sleeper_woken_at_park(wake),
                      idle ? sleeper_with_event(9000) : member("alu", "alu_entry")}
      };
      r.build(how);
      r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
      auto       sleeping = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = not idle});
      auto       stopping = idle ? r.goal(1, {.until = popcorn::address{0x0800'0001}})
                                 : r.goal(1, {.until_time = core::sys_time{parking_stop}});
      auto const stopped  = r.run({});
      wake.armed->store(false);
      REQUIRE(stopped.reason == (idle ? core::pause_reason::idle : core::pause_reason::delivered));
      CHECK(wake.hook_threw->load() == 1);
      auto const executed = [&r] {
        auto const held = r.sys->lock();
        return r.sys->executed_of(held, 0).value;
      };
      auto const                                           before = executed();
      std::optional<core::host_future<core::goal_reached>> later;
      if(idle)
      {
        r.release(1, true);
      }
      else
      {
        later = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
      }
      auto const next = r.run(stopped.at.ps + 100 * us_ps);
      REQUIRE(next.reason == core::pause_reason::error);
      CHECK(next.member == 0);
      CHECK(next.at == stopped.at);
      CHECK(executed() == before);
      CHECK_THROWS_AS(std::rethrow_exception(next.error), test_failure);
      CHECK_THROWS_AS(std::ignore = bounded_get(sleeping), test_failure);
    }
  }
}

TEST_CASE("an error a model event raises during an IDLE move lands at the pause point")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake wake;
    wake.throws = true;
    rig r{
        .members = {sleeper_woken_at_park(wake), sleeper_with_event(9000)}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto       sleeping        = r.goal(0, {.until = popcorn::address{0x0800'0001}});
    auto       other           = r.goal(1, {.until = popcorn::address{0x0800'0001}});
    auto const stopped         = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::idle);
    CHECK(wake.woken->load() == 1);
    CHECK(wake.held->load() == 0);
    CHECK(r.now_of(0) == stopped.at.ps);
    auto const executed = [&r] {
      auto const held = r.sys->lock();
      return r.sys->executed_of(held, 0).value;
    };
    auto const before = executed();
    r.release(1, true);
    auto const next = r.run(stopped.at.ps + 100 * us_ps);
    REQUIRE(next.reason == core::pause_reason::error);
    CHECK(next.member == 0);
    CHECK(next.at == stopped.at);
    CHECK(executed() == before);
    CHECK(
        core::access(
            *r.members[0].on, 0,
            [](core::machine& m) { return m.mem().read(sym("idle", "ticks"), 4).value_or(1); })
        == 0);
    CHECK_THROWS_AS(std::rethrow_exception(next.error), test_failure);
    CHECK_THROWS_AS(std::ignore = bounded_get(sleeping), test_failure);
  }
}

TEST_CASE("an error from host input landed at a sleeper's park lands at the stop plus its delay")
{
  std::array<std::optional<std::int64_t>, 2> references{};
  for(auto const [timed, how] : std::views::cartesian_product(
          std::array{false, true}, std::array{variants()[0], variants()[1]}))
  {
    CAPTURE(timed);
    CAPTURE(how.name);
    park_wake wake;
    wake.timer  = false;
    wake.throws = true;
    wake.lands  = true;
    rig r{
        .members = {sleeper_woken_at_park(wake), member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto sleeping              = r.goal(
        0, {.until      = popcorn::address{0x0800'0001},
            .until_time = timed ? std::optional{core::sys_time{100 * parking_stop}} : std::nullopt,
            .open       = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(wake.woken->load() == 1);
    CHECK(r.now_of(0) == stopped.at.ps);
    auto       later = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
    auto const next  = r.run({});
    REQUIRE(next.reason == core::pause_reason::error);
    CHECK(next.member == 0);
    CHECK(next.at.ps >= stopped.at.ps + 39 * 250'000);
    CHECK(next.at.ps <= stopped.at.ps + 41 * 250'000);
    auto& reference = references[timed ? 1 : 0];
    if(reference)
    {
      CHECK(next.at.ps == *reference);
    }
    reference = next.at.ps;
    CHECK_THROWS_AS(std::ignore = bounded_get(sleeping), test_failure);
  }
}

TEST_CASE(
    "an error from host input landed during an IDLE move "
    "lands at the IDLE point plus its delay")
{
  std::optional<std::int64_t> reference;
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake wake;
    wake.timer  = false;
    wake.throws = true;
    wake.lands  = true;
    rig r{
        .members = {sleeper_woken_at_park(wake), sleeper_with_event(9000)}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto       sleeping        = r.goal(0, {.until = popcorn::address{0x0800'0001}});
    auto       other           = r.goal(1, {.until = popcorn::address{0x0800'0001}});
    auto const stopped         = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::idle);
    CHECK(wake.woken->load() == 1);
    CHECK(r.now_of(0) == stopped.at.ps);
    REQUIRE(sleeping.done());
    CHECK(sleeping.get().stopped.reason == stop_reason::idle);
    auto again = r.goal(0, {.until = popcorn::address{0x0800'0001}});
    r.release(1, true);
    auto const next = r.run(stopped.at.ps + 100 * us_ps);
    REQUIRE(next.reason == core::pause_reason::error);
    CHECK(next.member == 0);
    CHECK(next.at.ps >= stopped.at.ps + 39 * 250'000);
    CHECK(next.at.ps <= stopped.at.ps + 41 * 250'000);
    if(reference)
    {
      CHECK(next.at.ps == *reference);
    }
    reference = next.at.ps;
  }
}

TEST_CASE("a command that is not host input leaves the IDLE point of sleepers at every Q")
{
  std::optional<std::int64_t> reference;
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {sleeper_with_event(400), sleeper_with_event(900)}
    };
    r.build(how);
    r.links[0]->busy                 = true;
    auto                           a = r.goal(0, {.until = popcorn::address{0x0800'0001}});
    auto                           b = r.goal(1, {.until = popcorn::address{0x0800'0001}});
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    core::host_future<vtime> posted;
    {
      auto const held = r.members[0].on->lock();
      posted          = r.members[0].on->post(held, 0, [](core::machine&) {}, std::nullopt, false);
    }
    std::ignore        = bounded_get(posted);
    r.links[0]->busy   = false;
    auto const stopped = bounded_get(pending);
    REQUIRE(stopped.reason == core::pause_reason::idle);
    CHECK(stopped.at.ps < ms_ps);
    if(reference)
    {
      CHECK(stopped.at.ps == *reference);
    }
    reference = stopped.at.ps;
  }
}

TEST_CASE("a member stop, an IDLE pause and an error pause release each link through their point")
{
  {
    rig r{.members = sleeper_and_stopper()};
    r.build(variants()[1]);
    auto       sleeping = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    for(auto const& link : r.links)
    {
      CHECK(link->released == std::vector{stopped.at.ps});
      CHECK(link->shown_drained.empty());
    }
  }
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {sleeper_with_event(400), sleeper_with_event(9000)}
    };
    r.build(how);
    auto       a       = r.goal(0, {.until = popcorn::address{0x0800'0001}});
    auto       b       = r.goal(1, {.until = popcorn::address{0x0800'0001}});
    auto const stopped = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::idle);
    for(auto const& link : r.links)
    {
      CHECK(link->released == std::vector{stopped.at.ps});
      CHECK(link->shown_drained.empty());
    }
  }
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {
                    member("alu", "alu_entry"),
                    member<throwing_arch>(
                "idle", "idle_budget", [](popcorn::testing::machine_fixture<throwing_arch>& f) {
                  std::ignore = f.module->attached_events().schedule(
                      icount{1777}, throwing_arch::throw_event, 0);
                })}
    };
    r.build(how);
    auto const stopped = r.run(2 * ms_ps);
    REQUIRE(stopped.reason == core::pause_reason::error);
    for(auto const& link : r.links)
    {
      CHECK(link->released == std::vector{stopped.at.ps});
      CHECK(link->shown_drained.empty());
    }
  }
}

TEST_CASE("a TIME or requested pause shows each link through its earliest member, releasing none")
{
  {
    rig r{.members = sleeper_and_stopper()};
    r.build(variants()[0]);
    auto const stopped = r.run(parking_stop);
    REQUIRE(stopped.reason == core::pause_reason::system_time);
    CHECK(r.links[0]->released.empty());
    REQUIRE(r.links[0]->pause_drained.has_value());
    CHECK(r.links[0]->shown_drained == std::vector{*r.links[0]->pause_drained});
  }
  rig r{.members = sleeper_and_stopper()};
  r.build(variants()[0]);
  auto const drained   = std::make_shared<std::atomic<int>>(0);
  r.links[0]->on_drain = [drained](std::int64_t) { drained->fetch_add(1); };
  auto sleeping        = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
  auto running         = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held);
  }
  while(drained->load() < 50 and not pending.done())
  {
    std::this_thread::yield();
  }
  REQUIRE_FALSE(pending.done());
  r.sys->request_pause();
  auto const stopped = bounded_get(pending);
  REQUIRE(stopped.reason == core::pause_reason::requested);
  CHECK(r.now_of(0) + 10 * static_cast<std::int64_t>(us_ps) < stopped.at.ps);
  CHECK(r.links[0]->released.empty());
  REQUIRE(r.links[0]->pause_drained.has_value());
  CHECK(r.links[0]->shown_drained == std::vector{*r.links[0]->pause_drained});
}

TEST_CASE("a release runs once per pause, off the receiver's thread when the sender finishes last")
{
  for(auto const sender_last : {true, false})
  {
    CAPTURE(sender_last);
    std::size_t off_receiver = 0;
    std::size_t on_receiver  = 0;
    for(int round = 0; round < 4; ++round)
    {
      park_wake wake;
      wake.timer      = false;
      wake.await_idle = std::make_shared<std::atomic<core::host*>>(nullptr);
      auto runner     = member("alu", "alu_entry");
      wake.await_idle->store(runner.on.get());
      auto sleeper = sleeper_woken_at_park(wake);
      rig  r{
          .members = sender_last ? std::vector{sleeper, runner }
              : std::vector{runner,  sleeper}
      };
      r.build(variants()[0]);
      r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
      auto const sleeper_index   = sender_last ? std::size_t{0} : std::size_t{1};
      auto const runner_index    = 1 - sleeper_index;
      auto sleeping = r.goal(sleeper_index, {.until = popcorn::address{0x0800'0001}, .open = true});
      auto stopping = r.goal(runner_index, {.until_time = core::sys_time{parking_stop}});
      auto const stopped = r.run({});
      REQUIRE(stopped.reason == core::pause_reason::delivered);
      CHECK(wake.woken->load() == 1);
      CHECK(r.links[0]->released == std::vector{stopped.at.ps});
      CHECK(r.now_of(sleeper_index) == stopped.at.ps);
      if(r.links[0]->released_on == r.links[0]->drained_on)
      {
        ++on_receiver;
      }
      else
      {
        ++off_receiver;
      }
    }
    MESSAGE("sender_last " << sender_last << " off " << off_receiver << " on " << on_receiver);
    CHECK((sender_last ? off_receiver : on_receiver) > 0);
  }
}

TEST_CASE("input landing on a sleeper as it runs on to a member stop's time is taken from there")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    park_wake const wake;
    rig             r{
        .members = {sleeper_woken_at_park(wake), member("alu", "alu_entry")}
    };
    r.build(how);
    r.links[0]->on_pause_drain = [armed = wake.armed] { armed->store(true); };
    auto       sleeping        = r.goal(0, {.until = sym("idle", "tick_handler"), .open = true});
    auto       stopping        = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped         = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    CHECK(stopped.member == 1);
    CHECK(wake.woken->load() == 1);
    CHECK(wake.held->load() == 0);
    CHECK_FALSE(sleeping.done());
    CHECK(r.now_of(0) == stopped.at.ps);
    CHECK(sleeper_clock(r, 0) == stopped.at.ps);
    CHECK(
        core::access(
            *r.members[0].on, 0,
            [](core::machine& m) { return m.mem().read(sym("idle", "ticks"), 4).value_or(1); })
        == 0);
    auto       later = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
    auto const next  = r.run({});
    REQUIRE(next.reason == core::pause_reason::delivered);
    CHECK(next.member == 0);
    CHECK(next.at >= stopped.at);
    REQUIRE(sleeping.done());
    CHECK(bounded_get(sleeping).at == next.at);
  }
}

TEST_CASE("a member parked by a member stop resets at the stop's time")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{.members = sleeper_and_stopper()};
    r.build(how);
    auto       sleeping = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    {
      auto const held = r.sys->lock();
      r.sys->withdraw(held, 0);
      r.sys->reset(held, 0, popcorn::reset_kind::software);
      CHECK(r.sys->time_of(held, 0) == stopped.at);
      CHECK(r.sys->base_of(0) == stopped.at);
    }
    CHECK_THROWS_AS(std::ignore = bounded_get(sleeping), core::operation_cancelled);
    CHECK(r.links[0]->sender_resets == std::vector{stopped.at.ps});
    auto       later = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
    auto const next  = r.run({});
    REQUIRE(next.reason == core::pause_reason::delivered);
    CHECK(next.member == 1);
    CHECK(r.now_of(0) == next.at.ps);
    CHECK(r.sys->base_of(0) == stopped.at);
    auto dump = r.dump();
    dump.push_back(static_cast<std::uint64_t>(next.at.ps));
    if(reference)
    {
      CHECK(dump == *reference);
    }
    else
    {
      reference = dump;
    }
  }
}

TEST_CASE("a state saved after a member stop resumes as the run that kept going")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{.members = sleeper_and_stopper()};
    r.build(how);
    auto       sleeping = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       stopping = r.goal(1, {.until_time = core::sys_time{parking_stop}});
    auto const stopped  = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    {
      auto const held = r.sys->lock();
      r.sys->withdraw(held, 0);
      r.sys->release(held, 1, true);
    }
    std::vector<core::snapshot> saved;
    for(auto const& one : r.members)
    {
      saved.push_back(core::access(*one.on, 0, [](core::machine& m) { return m.snapshot(); }));
    }
    std::vector<std::byte> state;
    {
      auto const held = r.sys->lock();
      r.sys->save(held, state);
    }
    auto const onward = [&r] {
      auto       again = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
      auto       later = r.goal(1, {.until_time = core::sys_time{2 * parking_stop}});
      auto const next  = r.run({});
      REQUIRE(next.reason == core::pause_reason::delivered);
      CHECK(r.now_of(0) == next.at.ps);
      auto dump = r.dump();
      dump.push_back(static_cast<std::uint64_t>(next.at.ps));
      auto const held = r.sys->lock();
      r.sys->withdraw(held, 0);
      r.sys->release(held, 1, true);
      return dump;
    };
    auto const kept = onward();
    if(reference)
    {
      CHECK(kept == *reference);
    }
    else
    {
      reference = kept;
    }
    {
      auto const held = r.sys->lock();
      for(std::size_t index = 0; index < 2; ++index)
      {
        core::access(*r.members[index].on, 0, [&](core::machine& m) {
          m.restore(core::snapshot{saved[index].data()});
        });
      }
      r.sys->load(held, state);
      CHECK(r.sys->time_of(held, 0) == stopped.at);
    }
    CHECK(onward() == kept);
  }
}

TEST_CASE("an error in a halted member before a resolution found later in its window comes first")
{
  for(auto const& how : {variants()[0], variants()[1], variants()[2], variants()[4]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {
                    member("alu", "alu_entry"),
                    member<throwing_arch>(
                "idle", "idle_forever", [](popcorn::testing::machine_fixture<throwing_arch>& f) {
                  auto const now = f.target->virtual_clock().now().value;
                  std::ignore    = f.module->attached_events().schedule(
                      icount{now + 50}, throwing_arch::throw_event, 0);
                })}
    };
    r.build(how);
    auto       goal    = r.goal(0, {.budget = icount{70}});
    auto const stopped = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::error);
    CHECK(stopped.member == 1);
    CHECK(stopped.at.ps == 50 * 250'000);
    CHECK_THROWS_AS(std::ignore = bounded_get(goal), test_failure);
  }
}

TEST_CASE("a goal cap stops the goal at its start plus the cap as a TIME stop")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {member("alu", "alu_entry"), member("idle", "idle_forever")}
    };
    r.build(how);
    auto capped =
        r.goal(1, {.until = popcorn::address{0x0800'0001}, .cap = core::sys_time{77 * us_ps}});
    auto const stopped = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    auto const reached = capped.get();
    CHECK(reached.stopped.reason == stop_reason::time);
    CHECK(reached.stopped.detail == "goal cap");
    CHECK(reached.at.ps == 77 * us_ps);
  }
}

TEST_CASE("a reset request under the stop policy resolves the goal, reset_and_continue reboots")
{
  for(auto const policy :
      {popcorn::core::reset_request_policy::stop,
       popcorn::core::reset_request_policy::reset_and_continue})
  {
    CAPTURE(policy);
    auto resetting     = member("calls", "reset_now");
    resetting.on_reset = policy;
    rig r{
        .members = {member("alu", "alu_entry"), resetting}
    };
    r.build(variants()[0]);
    auto       goal    = r.goal(1, {.budget = icount{5000}});
    auto const stopped = r.run({});
    REQUIRE(stopped.reason == core::pause_reason::delivered);
    if(policy == popcorn::core::reset_request_policy::stop)
    {
      CHECK(bounded_get(goal).stopped.reason == stop_reason::reset_request);
    }
    else
    {
      CHECK(bounded_get(goal).stopped.reason == stop_reason::budget);
      CHECK(r.links[0]->receiver_resets.size() == 1);
    }
  }
}

TEST_CASE("base_of is read from another thread while a member resets mid-run")
{
  auto resetting     = member("calls", "reset_now");
  resetting.on_reset = popcorn::core::reset_request_policy::reset_and_continue;
  rig r{
      .members = {member("alu", "alu_entry"), resetting}
  };
  r.build(variants()[0]);
  auto const                 first  = r.sys->base_of(0).ps;
  auto const                 before = r.sys->base_of(1).ps;
  std::atomic<bool>          done{};
  std::vector<std::int64_t>  firsts{first};
  std::vector<std::int64_t>  seconds{before};
  std::atomic<std::uint64_t> reads{};
  std::jthread               reader{[&] {
    while(not done.load(std::memory_order_acquire))
    {
      reads.fetch_add(1, std::memory_order_release);
      if(auto const one = r.sys->base_of(0).ps; one != firsts.back())
      {
        firsts.push_back(one);
      }
      if(auto const one = r.sys->base_of(1).ps; one != seconds.back())
      {
        seconds.push_back(one);
      }
    }
  }};
  while(reads.load(std::memory_order_acquire) == 0)
  {
    std::this_thread::yield();
  }
  auto       goal    = r.goal(1, {.budget = icount{5000}});
  auto const stopped = r.run({});
  REQUIRE(stopped.reason == core::pause_reason::delivered);
  CHECK(bounded_get(goal).stopped.reason == stop_reason::budget);
  done.store(true, std::memory_order_release);
  reader.join();
  auto const after = r.sys->base_of(1).ps;
  CHECK(after != before);
  CHECK(r.links[0]->receiver_resets.size() == 1);
  CHECK(std::ranges::all_of(firsts, [&](std::int64_t one) { return one == first; }));
  CHECK(std::ranges::all_of(seconds, [&](std::int64_t one) {
    return one == before or one == after;
  }));
  r.sys->close();
}

TEST_CASE("close fails every pending goal with machine_closed")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
  };
  r.build(variants()[0]);
  auto                           a = r.goal(0, {.budget = icount{1'000'000'000}});
  auto                           b = r.goal(1, {.budget = icount{1'000'000'000}});
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  r.sys->close();
  CHECK(bounded_get(pending).reason == core::pause_reason::closed);
  CHECK_THROWS_AS(std::ignore = bounded_get(a), core::machine_closed);
  CHECK_THROWS_AS(std::ignore = bounded_get(b), core::machine_closed);
}

TEST_CASE("finish clears every hold and settles every link at the last pause point")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
  };
  r.build(variants()[0]);
  auto       a       = r.goal(0, {.budget = icount{300}});
  auto const stopped = r.run({});
  REQUIRE(stopped.member == 0);
  r.release(0);
  auto const held = r.sys->lock();
  r.sys->finish(held);
  CHECK(r.links[0]->finished == std::vector{stopped.at.ps});
  for(auto const& one : r.members)
  {
    core::access(*one.on, 0, [](core::machine& m) { CHECK_FALSE(m.core_held()); });
  }
  CHECK_THROWS_AS(std::ignore = r.sys->post_goal(held, 0, {}), std::logic_error);
}

TEST_CASE("a link with something left to deliver keeps the system from IDLE")
{
  rig r{
      .members = {sleeper_with_event(400), sleeper_with_event(900)}
  };
  r.build(variants()[0]);
  r.links[0]->busy                 = true;
  auto                           a = r.goal(0, {.until = popcorn::address{0x0800'0001}});
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  r.sys->request_pause();
  auto const refused = bounded_get(pending);
  CHECK(refused.reason == core::pause_reason::requested);
  CHECK(refused.windows > 0);
  CHECK_FALSE(a.done());
  r.links[0]->busy = false;
  CHECK(r.run({}).reason == core::pause_reason::idle);
  CHECK(bounded_get(a).stopped.reason == stop_reason::idle);
}

TEST_CASE("two stops in one window and in two windows give the same pause sequence")
{
  auto const counting = [](std::uint32_t loops) {
    return member<popcorn::testing::test_arch>(
        "branches", "branches",
        [loops](popcorn::testing::machine_fixture<>& f) { f.set("r0", loops); });
  };
  std::optional<std::vector<std::pair<int, std::int64_t>>> reference;
  for(auto const& how : {variants()[0], variants()[1], variants()[2], variants()[4]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {counting(2), counting(10)}
    };
    r.links.push_back(std::make_shared<fake_link>(0, 1, 20 * us_ps));
    if(how.lowered != 0)
    {
      r.links.push_back(std::make_shared<fake_link>(1, 0, 20 * us_ps / how.lowered));
    }
    std::vector<std::shared_ptr<core::member_link>> wires{r.links.begin(), r.links.end()};
    r.sys = std::make_unique<core::system>(r.members, std::move(wires), how.bounds);
    {
      auto const                        held = r.sys->lock();
      std::vector<core::sys_time> const offsets(2);
      r.sys->start(held, offsets);
    }
    std::vector<std::pair<int, std::int64_t>> order;
    for(int round = 0; round < 5; ++round)
    {
      auto const stopped = r.run(200 * us_ps);
      order.emplace_back(static_cast<int>(stopped.reason), stopped.at.ps);
      if(stopped.member)
      {
        CHECK(r.now_of(*stopped.member) == stopped.at.ps);
      }
      if(stopped.reason != core::pause_reason::delivered)
      {
        break;
      }
      r.release(*stopped.member);
      CHECK(stopped.stopped.reason == stop_reason::user);
    }
    REQUIRE(order.size() == 3);
    if(reference)
    {
      CHECK(order == *reference);
    }
    reference = order;
  }
}

TEST_CASE("a resume that cannot start a member parks the members it started")
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[0]);
  r.members[1].on->close();
  {
    auto const held = r.sys->lock();
    CHECK_THROWS_AS(std::ignore = r.sys->resume(held, core::sys_time{ms_ps}), core::machine_closed);
  }
  while(not parked(r.members[0]))
  {
    std::this_thread::yield();
  }
  auto const held = r.sys->lock();
  CHECK_THROWS_AS(std::ignore = r.sys->resume(held), core::machine_closed);
}

TEST_CASE("a resume its first member refuses completes the pause with no host mutex held")
{
  std::latch registered{1};
  rig        r{.members = sleeper_and_runner()};
  r.arrival = [&registered](std::size_t) { registered.wait(); };
  r.build(variants()[0]);
  core::host_future<core::pause> first;
  {
    auto const held = r.sys->lock();
    first           = r.sys->resume(held, core::sys_time{ms_ps});
  }
  std::atomic<bool> closed{false};
  std::latch        go{1};
  first.on_done([&r, &closed, &go]() noexcept {
    r.members[0].on->close();
    closed.store(true);
    closed.notify_all();
    go.wait();
    r.sys->request_pause();
  });
  registered.count_down();
  REQUIRE(first.wait_for(std::chrono::seconds{10}));
  closed.wait(false);
  std::jthread const opener{[&go] {
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    go.count_down();
  }};
  auto const         held = r.sys->lock();
  CHECK_THROWS_AS(std::ignore = r.sys->resume(held), core::machine_closed);
}

TEST_CASE("the system destructor returns after the last pause's callbacks released its error")
{
  std::latch        registered{1};
  std::atomic<bool> thrown{false};
  rig               r{.members = sleeper_and_runner()};
  r.arrival = [&registered, &thrown](std::size_t index) {
    if(index == 1)
    {
      registered.wait();
      if(not thrown.exchange(true))
      {
        throw counted_failure{};
      }
    }
  };
  r.build(variants()[0]);
  {
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held, core::sys_time{2 * ms_ps});
    }
    pending.on_done([]() noexcept { std::this_thread::sleep_for(std::chrono::milliseconds{200}); });
    registered.count_down();
    REQUIRE(pending.wait_for(std::chrono::seconds{10}));
    CHECK(bounded_get(pending).reason == core::pause_reason::error);
    CHECK(counted_alive.load() == 1);
  }
  r.sys.reset();
  CHECK(counted_alive.load() == 0);
}

TEST_CASE("the system destructor fails its contract on a host thread or under a host mutex")
{
  struct death
  {
    int         signal = 0;
    std::string said;
  };
  auto const dies = [](bool on_host_thread) {
    std::array<int, 2> said{};
    REQUIRE(pipe(said.data()) == 0);
    auto const child = fork();
    REQUIRE(child >= 0);
    if(child == 0)
    {
      close(said[0]);
      auto const quiet = open("/dev/null", O_WRONLY);
      dup2(quiet, STDOUT_FILENO);
      dup2(said[1], STDERR_FILENO);
      rlimit const no_core{};
      setrlimit(RLIMIT_CORE, &no_core);
      std::signal(SIGABRT, SIG_DFL);
      alarm(10);
      std::latch registered{1};
      rig        r{.members = sleeper_and_runner()};
      r.arrival = [&registered](std::size_t) { registered.wait(); };
      r.build(variants()[0]);
      if(on_host_thread)
      {
        core::host_future<core::pause> pending;
        {
          auto const held = r.sys->lock();
          pending         = r.sys->resume(held, core::sys_time{ms_ps});
        }
        pending.on_done([&r]() noexcept { r.sys.reset(); });
        registered.count_down();
        std::this_thread::sleep_for(std::chrono::seconds{20});
      }
      else
      {
        registered.count_down();
        auto const held_host = r.members[0].on->lock();
        r.sys.reset();
      }
      _exit(0);
    }
    close(said[1]);
    death                  out;
    std::array<char, 4096> chunk{};
    for(;;)
    {
      auto const got = read(said[0], chunk.data(), chunk.size());
      if(got <= 0)
      {
        break;
      }
      out.said.append(chunk.data(), static_cast<std::size_t>(got));
    }
    close(said[0]);
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFSIGNALED(status));
    out.signal = WTERMSIG(status);
    return out;
  };
  constexpr std::string_view host_thread = ": not detail::on_host_thread\n";
  constexpr std::string_view host_locks  = ": detail::host_locks_held == 0\n";
  auto const                 on_host     = dies(true);
  CHECK(on_host.signal == SIGABRT);
  CHECK(on_host.said.contains(host_thread));
  CHECK_FALSE(on_host.said.contains(host_locks));
  auto const under_lock = dies(false);
  CHECK(under_lock.signal == SIGABRT);
  CHECK(under_lock.said.contains(host_locks));
  CHECK_FALSE(under_lock.said.contains(host_thread));
}

namespace
{
void forked_child_with_a_held_host_mutex(bool closes)
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[0]);
  {
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held, core::sys_time{ms_ps});
    }
    REQUIRE(pending.wait_for(std::chrono::seconds{10}));
    CHECK(bounded_get(pending).reason == core::pause_reason::system_time);
  }
  std::latch   locked{1};
  std::latch   forked{1};
  std::jthread holder{[&] {
    auto const held = r.members[0].on->lock();
    locked.count_down();
    forked.wait();
  }};
  locked.wait();
  auto const child = fork();
  REQUIRE(child >= 0);
  if(child == 0)
  {
    alarm(5);
    if(closes)
    {
      r.sys->close();
    }
    r.sys.reset();
    _exit(0);
  }
  forked.count_down();
  holder.join();
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child);
  CHECK_FALSE(WIFSIGNALED(status));
  CHECK(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
}
}

TEST_CASE("a system destroyed in a forked child leaves the mutexes a parent thread held")
{
  forked_child_with_a_held_host_mutex(false);
}

TEST_CASE("a system closed in a forked child leaves the mutexes a parent thread held")
{
  forked_child_with_a_held_host_mutex(true);
}

TEST_CASE("a halted member whose next event lies past the barrier runs no slice per window")
{
  rig r{
      .members = {
                  member<popcorn::testing::test_arch>(
              "idle", "idle_forever",
                  [](popcorn::testing::machine_fixture<>& f) {
                auto const now = f.target->virtual_clock().now().value;
                std::ignore =
                    f.module->attached_events().schedule(icount{now + 1'000'000'000}, 1, 7);
              }),
                  member("alu", "alu_entry")}
  };
  r.build(variants()[0]);
  std::int64_t windows = 0;
  std::int64_t slices  = 0;
  std::int64_t pauses  = 0;
  while(windows < 100)
  {
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
    r.sys->request_pause();
    auto const stopped = bounded_get(pending);
    REQUIRE(stopped.reason == core::pause_reason::requested);
    windows += static_cast<std::int64_t>(stopped.windows);
    slices += static_cast<std::int64_t>(stopped.slices);
    ++pauses;
  }
  CHECK((slices - 4 * pauses) * 10 < windows);
}

TEST_CASE("a TIME run with every member released pauses at T or past it, naming no member")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
  };
  r.build(variants()[0]);
  for(std::size_t index = 0; index < 2; ++index)
  {
    auto goal = r.goal(index, {.budget = icount{100 + 50 * index}});
    REQUIRE(r.run({}).member == index);
    r.release(index);
  }
  auto const furthest = std::max(r.now_of(0), r.now_of(1));
  auto const behind   = r.run(us_ps);
  CHECK(behind.reason == core::pause_reason::system_time);
  CHECK_FALSE(behind.member.has_value());
  CHECK(behind.at.ps == furthest);
  auto const ahead = r.run(500 * us_ps);
  CHECK(ahead.reason == core::pause_reason::system_time);
  CHECK_FALSE(ahead.member.has_value());
  CHECK(ahead.at.ps == 500 * us_ps);
  CHECK(r.now_of(0) == 500 * us_ps);
  CHECK(r.now_of(1) == 500 * us_ps);
}

TEST_CASE("a tie found rounds apart is delivered by member index at any quantum")
{
  for(auto const& how : {variants()[0], variants()[1], variants()[2]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {
                    member("idle", "idle_forever"), member("idle", "idle_forever"),
                    member("alu", "alu_entry")}
    };
    r.links.push_back(std::make_shared<fake_link>(0, 1, 20 * us_ps));
    if(how.lowered != 0)
    {
      r.links.push_back(std::make_shared<fake_link>(1, 0, 20 * us_ps / how.lowered));
    }
    std::vector<std::shared_ptr<core::member_link>> wires{r.links.begin(), r.links.end()};
    r.sys = std::make_unique<core::system>(r.members, std::move(wires), how.bounds);
    {
      auto const                        held = r.sys->lock();
      std::vector<core::sys_time> const offsets(3);
      r.sys->start(held, offsets);
    }
    constexpr std::int64_t tie    = 15 * us_ps;
    auto                   first  = r.goal(0, {.until_time = core::sys_time{5 * us_ps}});
    auto                   other  = r.goal(1, {.until_time = core::sys_time{tie}});
    auto                   middle = r.goal(2, {.budget = icount{40}});
    std::vector<std::pair<std::size_t, std::int64_t>> order;
    auto const                                        f = r.run({});
    order.emplace_back(*f.member, f.at.ps);
    auto       again = r.goal(0, {.until_time = core::sys_time{tie}});
    auto const h     = r.run({});
    order.emplace_back(*h.member, h.at.ps);
    r.release(2);
    auto const t0 = r.run({});
    order.emplace_back(*t0.member, t0.at.ps);
    r.release(*t0.member);
    auto const t1 = r.run({});
    order.emplace_back(*t1.member, t1.at.ps);
    CHECK(
        order
        == std::vector<std::pair<std::size_t, std::int64_t>>{
            {0, 5 * us_ps},
            {2, h.at.ps  },
            {0, tie      },
            {1, tie      }
    });
    CHECK(h.at.ps > 5 * us_ps);
    CHECK(h.at.ps < tie);
  }
}

TEST_CASE("finish fails a goal still pending with operation_cancelled")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("idle", "idle_forever")}
  };
  r.build(variants()[0]);
  auto       a       = r.goal(0, {.budget = icount{300}});
  auto       pending = r.goal(1, {.until = popcorn::address{0x0800'0001}});
  auto const stopped = r.run({});
  REQUIRE(stopped.member == 0);
  r.release(0);
  {
    auto const held = r.sys->lock();
    r.sys->finish(held);
  }
  REQUIRE(pending.done());
  CHECK_THROWS_AS(std::ignore = bounded_get(pending), core::operation_cancelled);
}

namespace
{
auto tracked_sleeper(std::uint64_t after, popcorn::testing::test_arch*& module) -> core::member_ref
{
  return member<popcorn::testing::test_arch>(
      "idle", "idle_forever", [after, &module](popcorn::testing::machine_fixture<>& f) {
        auto const now = f.target->virtual_clock().now().value;
        std::ignore    = f.module->attached_events().schedule(icount{now + after}, logged_kind, 7);
        module         = f.module;
      });
}

auto both_asleep(rig const& r, core::host_future<core::pause> const& pending) -> bool
{
  for(;;)
  {
    if(pending.done())
    {
      return false;
    }
    if(std::ranges::all_of(r.members, [](core::member_ref const& one) {
         return one.on->state(0) == core::host_state::idle_wait;
       }))
    {
      return true;
    }
    std::this_thread::yield();
  }
}
}

TEST_CASE("open goals asleep on IDLE wait until a stamp wakes one member, then all resume")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : {variants()[0], variants()[1], variants()[2], variants()[6]})
  {
    CAPTURE(how.name);
    pinned const                 pin{how.one_cpu};
    popcorn::testing::test_arch* module = nullptr;
    rig                          r{
        .members = {sleeper_with_event(400), tracked_sleeper(900, module)}
    };
    r.build(how);
    auto       a     = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       b     = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto const start = core::access(
        *r.members[1].on, 0, [](core::machine& m) { return m.virtual_clock().now().value; });
    auto const local = core::access(
        *r.members[1].on, 0, [](core::machine& m) { return m.virtual_clock().time().ps; });
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held);
    }
    REQUIRE(both_asleep(r, pending));
    core::host_future<vtime> landed;
    {
      auto const held_host = r.members[1].on->lock();
      landed               = r.members[1].on->post(
          held_host, 0,
          [module](core::machine& m) {
            std::ignore = module->attached_events().schedule(
                icount{m.virtual_clock().now().value + 100}, logged_kind, 8);
          },
          vtime{local + 900 * 250'000 + 50 * us_ps});
    }
    std::ignore = bounded_get(landed);
    REQUIRE(both_asleep(r, pending));
    r.sys->request_pause();
    auto const stopped = bounded_get(pending);
    CHECK(stopped.reason == core::pause_reason::requested);
    CHECK_FALSE(a.done());
    CHECK_FALSE(b.done());
    auto const logged = core::access(*r.members[1].on, 0, [&](core::machine&) {
      return module->event_log.back().at.value - start;
    });
    CHECK(logged == 900 + 200 + 100);
    auto dump = r.dump();
    dump.push_back(bounded_get(landed).ps);
    dump.push_back(logged);
    if(reference)
    {
      CHECK(dump == *reference);
    }
    reference = dump;
  }
}

TEST_CASE("close and wake reach a system asleep on IDLE inside open goals")
{
  rig r{
      .members = {sleeper_with_event(400), sleeper_with_event(900)}
  };
  r.build(variants()[0]);
  auto a = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
  auto b = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held);
  }
  REQUIRE(both_asleep(r, pending));
  r.sys->wake();
  REQUIRE(both_asleep(r, pending));
  r.sys->close();
  CHECK(bounded_get(pending).reason == core::pause_reason::closed);
  CHECK_THROWS_AS(std::ignore = bounded_get(a), core::machine_closed);
  CHECK(parked(r.members[0]));
  CHECK(parked(r.members[1]));
}

TEST_CASE("an idle attempt hands frames at its earliest member, so a fault past it waits")
{
  for(auto const& how : {variants()[0], variants()[1]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {sleeper_with_event(400), sleeper_with_event(900)}
    };
    r.build(how);
    r.links[0]->fault_at = 222 * us_ps;
    auto const drained   = std::make_shared<std::atomic<std::int64_t>>(0);
    r.links[0]->on_drain = [drained](std::int64_t barrier) {
      drained->store(std::max(drained->load(), barrier));
    };
    auto a = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto b = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held);
    }
    REQUIRE(both_asleep(r, pending));
    CHECK(drained->load() < 222 * us_ps);
    r.sys->request_pause();
    CHECK(bounded_get(pending).reason == core::pause_reason::requested);
  }
}

TEST_CASE("a wake that lands between the sleep decision and the host's wait is not lost")
{
  auto const slices = [](bool hooked) {
    rig r{
        .members = {sleeper_with_event(400), sleeper_with_event(900)}
    };
    r.links.push_back(std::make_shared<fake_link>(0, 1, 20 * us_ps));
    std::atomic<bool>                          woken{false};
    core::system*                              owner = nullptr;
    std::move_only_function<void(std::size_t)> hook;
    if(hooked)
    {
      hook = [&woken, &owner](std::size_t) {
        if(not woken.exchange(true))
        {
          owner->wake();
        }
      };
    }
    r.sys = std::make_unique<core::system>(
        r.members, std::vector<std::shared_ptr<core::member_link>>{r.links[0]},
        core::slice_bounds{}, std::move_only_function<void(std::size_t)>{}, std::move(hook));
    owner = r.sys.get();
    {
      auto const                  held = r.sys->lock();
      std::vector<core::sys_time> offsets(2);
      r.sys->start(held, offsets);
    }
    auto a = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto b = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
    core::host_future<core::pause> pending;
    {
      auto const held = r.sys->lock();
      pending         = r.sys->resume(held);
    }
    REQUIRE(both_asleep(r, pending));
    r.sys->request_pause();
    auto const stopped = bounded_get(pending);
    REQUIRE(stopped.reason == core::pause_reason::requested);
    return stopped.slices;
  };
  auto const quiet = slices(false);
  CHECK(slices(true) > quiet);
}

TEST_CASE("an arrival hook that throws pauses the system on that error once")
{
  for(auto const& how : variants())
  {
    if(how.seed)
    {
      continue;
    }
    for(bool const with_goal : {false, true})
    {
      CAPTURE(how.name);
      CAPTURE(with_goal);
      pinned const             pin{how.one_cpu};
      std::atomic<std::size_t> thrown{0};
      rig                      r{.members = sleeper_and_runner()};
      r.arrival = [&thrown](std::size_t index) {
        if(index == 1)
        {
          ++thrown;
          throw test_failure("arrival hook");
        }
      };
      r.build(how);
      std::optional<core::host_future<core::goal_reached>> goal;
      if(with_goal)
      {
        goal = r.goal(1, {.budget = icount{1'000'000'000}});
      }
      auto const stopped = r.run(2 * ms_ps);
      REQUIRE(stopped.reason == core::pause_reason::error);
      CHECK(stopped.member == 1);
      CHECK_THROWS_AS(std::rethrow_exception(stopped.error), test_failure);
      CHECK(thrown.load() == 1);
      auto const quantum = how.lowered != 0 ? 20 * us_ps / how.lowered : 20 * us_ps;
      CHECK(stopped.at.ps >= quantum);
      CHECK(stopped.at.ps < 2 * quantum);
      {
        auto const held = r.sys->lock();
        CHECK(r.sys->time_of(held, 1) == stopped.at);
      }
      if(goal)
      {
        CHECK_THROWS_AS(std::ignore = goal->get(), test_failure);
      }
      CHECK(parked(r.members[0]));
      CHECK(parked(r.members[1]));
    }
  }
}

TEST_CASE("a sleep hook that throws pauses the system on that error once")
{
  rig r{
      .members = {sleeper_with_event(400), sleeper_with_event(900)}
  };
  r.links.push_back(std::make_shared<fake_link>(0, 1, 20 * us_ps));
  std::atomic<std::size_t> thrown{0};
  r.sys = std::make_unique<core::system>(
      r.members, std::vector<std::shared_ptr<core::member_link>>{r.links[0]}, core::slice_bounds{},
      std::move_only_function<void(std::size_t)>{}, [&thrown](std::size_t index) {
        if(index == 1)
        {
          ++thrown;
          throw test_failure("sleep hook");
        }
      });
  {
    auto const                  held = r.sys->lock();
    std::vector<core::sys_time> offsets(2);
    r.sys->start(held, offsets);
  }
  auto a = r.goal(0, {.until = popcorn::address{0x0800'0001}, .open = true});
  auto b = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held);
  }
  auto const stopped = bounded_get(pending);
  REQUIRE(stopped.reason == core::pause_reason::error);
  CHECK(stopped.member == 1);
  CHECK_THROWS_AS(std::rethrow_exception(stopped.error), test_failure);
  CHECK(thrown.load() == 1);
  CHECK_THROWS_AS(std::ignore = bounded_get(b), test_failure);
  CHECK(parked(r.members[0]));
  CHECK(parked(r.members[1]));
}

TEST_CASE("save refuses a pending goal and an undecided member")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
  };
  r.build(variants()[0]);
  std::vector<std::byte> out;
  auto                   goal = r.goal(0, {.budget = icount{100}});
  {
    auto const held = r.sys->lock();
    CHECK_THROWS_AS(r.sys->save(held, out), std::logic_error);
  }
  REQUIRE(r.run({}).member == 0);
  {
    auto const held = r.sys->lock();
    CHECK_THROWS_AS(r.sys->save(held, out), std::logic_error);
  }
  r.release(0);
  auto const held = r.sys->lock();
  r.sys->save(held, out);
  CHECK_FALSE(out.empty());
}

TEST_CASE("a system state of another format is refused with both formats named")
{
  rig r{
      .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
  };
  r.build(variants()[0]);
  std::vector<std::byte> state;
  auto const             held = r.sys->lock();
  r.sys->save(held, state);
  constexpr std::string_view key = "format";
  auto const                 at  = std::ranges::search(state, key, [](std::byte byte, char c) {
                    return std::to_integer<char>(byte) == c;
                                   }).begin();
  REQUIRE(at != state.end());
  auto const value = at + key.size() + 1;
  REQUIRE(std::to_integer<int>(*value) == 1);
  *value = std::byte{2};
  CHECK_THROWS_WITH_AS(
      r.sys->load(held, state),
      doctest::Contains("a state of format 2, this system loads format 1"), popcorn::config_error);
}

TEST_CASE("a reset decides a member held at its stop, which runs on the next system time resume")
{
  for(bool const released : {false, true})
  {
    CAPTURE(released);
    rig r{
        .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
    };
    r.build(variants()[0]);
    auto goal = r.goal(0, {.budget = icount{100}});
    REQUIRE(r.run({}).member == 0);
    if(released)
    {
      r.release(0);
    }
    std::vector<std::byte> out;
    {
      auto const held = r.sys->lock();
      r.sys->reset(held, 0, popcorn::reset_kind::software);
      CHECK(r.sys->undecided(held).empty());
      r.sys->save(held, out);
    }
    auto const before = [&r] {
      auto const held = r.sys->lock();
      return r.sys->executed_of(held, 0).value;
    }();
    REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
    auto const held = r.sys->lock();
    CHECK(r.sys->executed_of(held, 0).value > before);
  }
}

TEST_CASE("a release halts its member only when asked, and load restores which it did")
{
  for(bool const halt : {false, true})
  {
    CAPTURE(halt);
    rig r{
        .members = {member("alu", "alu_entry"), member("alu", "alu_entry")}
    };
    r.build(variants()[0]);
    auto const executed = [&r] {
      auto const held = r.sys->lock();
      return r.sys->executed_of(held, 0).value;
    };
    auto goal = r.goal(0, {.budget = icount{100}});
    {
      auto const held = r.sys->lock();
      CHECK_THROWS_AS(r.sys->release(held, 0, true), std::logic_error);
    }
    REQUIRE(r.run({}).member == 0);
    {
      auto const held = r.sys->lock();
      CHECK_THROWS_AS(r.sys->release(held, 1, false), std::logic_error);
    }
    r.release(0, halt);
    std::vector<core::snapshot> saved;
    for(auto const& one : r.members)
    {
      saved.push_back(core::access(*one.on, 0, [](core::machine& m) { return m.snapshot(); }));
    }
    std::vector<std::byte> state;
    {
      auto const held = r.sys->lock();
      r.sys->save(held, state);
    }
    auto const before = executed();
    REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
    CHECK((executed() > before) == not halt);
    if(halt)
    {
      auto again = r.goal(0, {.budget = icount{100}});
      REQUIRE(r.run({}).member == 0);
      r.release(0, false);
    }
    else
    {
      r.release(0, true);
    }
    auto const flipped = executed();
    REQUIRE(r.run(400 * us_ps).reason == core::pause_reason::system_time);
    CHECK((executed() > flipped) == halt);
    {
      auto const held = r.sys->lock();
      for(std::size_t index = 0; index < 2; ++index)
      {
        core::access(*r.members[index].on, 0, [&](core::machine& m) {
          m.restore(core::snapshot{saved[index].data()});
        });
      }
      r.sys->load(held, state);
    }
    auto const loaded = executed();
    REQUIRE(r.run(600 * us_ps).reason == core::pause_reason::system_time);
    CHECK((executed() > loaded) == not halt);
  }
}

TEST_CASE("executed counts what a core ran, not its sleep or halt, is saved and zeroed by a reset")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const& how : variants())
  {
    CAPTURE(how.name);
    pinned const pin{how.one_cpu};
    rig          r{
        .members = {member("idle", "idle_forever"), member("alu", "alu_entry")}
    };
    r.build(how);
    struct counts
    {
      std::uint64_t executed{};
      std::uint64_t now{};
      std::uint64_t system{};
    };
    auto const read = [&r](std::size_t index) {
      auto const held = r.sys->lock();
      return core::access(*r.members[index].on, 0, [&](core::machine& m) {
        return counts{
            .executed = m.executed().value,
            .now      = m.virtual_clock().now().value,
            .system   = r.sys->executed_of(held, index).value};
      });
    };
    REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
    auto const sleeper = read(0);
    auto const runner  = read(1);
    CHECK(sleeper.executed == sleeper.system);
    CHECK(sleeper.executed < sleeper.now / 4);
    CHECK(runner.executed == runner.system);
    CHECK(runner.executed > runner.now / 2);

    std::vector<core::snapshot> saved;
    for(auto const& one : r.members)
    {
      saved.push_back(core::access(*one.on, 0, [](core::machine& m) { return m.snapshot(); }));
    }
    std::vector<std::byte> state;
    {
      auto const held = r.sys->lock();
      r.sys->save(held, state);
    }
    auto goal = r.goal(1, {.budget = icount{100}});
    REQUIRE(r.run({}).member == 1);
    r.release(1, true);
    auto const halted = read(1);
    CHECK(halted.executed > runner.executed);
    REQUIRE(r.run(400 * us_ps).reason == core::pause_reason::system_time);
    auto const after = read(1);
    CHECK(after.executed == halted.executed);
    CHECK(after.now > halted.now);
    std::vector<std::uint64_t> seen{
        sleeper.executed, runner.executed, halted.executed, after.executed};
    if(reference)
    {
      CHECK(seen == *reference);
    }
    reference = seen;
    {
      auto const held = r.sys->lock();
      for(std::size_t index = 0; index < 2; ++index)
      {
        core::access(*r.members[index].on, 0, [&](core::machine& m) {
          m.restore(core::snapshot{saved[index].data()});
        });
      }
      r.sys->load(held, state);
    }
    CHECK(
        core::access(*r.members[1].on, 0, [](core::machine& m) { return m.executed().value; })
        == runner.executed);
    {
      auto const held = r.sys->lock();
      r.sys->reset(held, 1, popcorn::reset_kind::software);
    }
    CHECK(
        core::access(*r.members[1].on, 0, [](core::machine& m) { return m.executed().value; })
        == 0);
  }
}

TEST_CASE("a load after an error pause clears the error and the system resumes")
{
  rig r{
      .members = {
                  member("alu", "alu_entry"),
                  member<throwing_arch>(
              "idle", "idle_budget", [](popcorn::testing::machine_fixture<throwing_arch>& f) {
                std::ignore = f.module->attached_events().schedule(
                    icount{1777}, throwing_arch::throw_event, 0);
              })}
  };
  r.build(variants()[0]);
  REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
  std::vector<core::snapshot> saved;
  std::vector<std::byte>      state;
  for(auto const& one : r.members)
  {
    saved.push_back(core::access(*one.on, 0, [](core::machine& m) { return m.snapshot(); }));
  }
  {
    auto const held = r.sys->lock();
    r.sys->save(held, state);
  }
  auto const first = r.run(2 * ms_ps);
  REQUIRE(first.reason == core::pause_reason::error);
  {
    auto const held = r.sys->lock();
    CHECK_THROWS_AS(std::ignore = r.sys->resume(held, core::sys_time{3 * ms_ps}), std::logic_error);
    for(std::size_t index = 0; index < 2; ++index)
    {
      core::access(*r.members[index].on, 0, [&](core::machine& m) {
        m.restore(core::snapshot{saved[index].data()});
      });
    }
    r.sys->load(held, state);
    CHECK(r.sys->time_of(held, 1).ps == 200 * us_ps);
  }
  auto const again = r.run(2 * ms_ps);
  REQUIRE(again.reason == core::pause_reason::error);
  CHECK(again.at == first.at);
  CHECK(again.member == first.member);
}

TEST_CASE("a state check accepts what load accepts and changes nothing")
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[0]);
  REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
  r.links[0]->state = std::byte{7};
  std::vector<std::byte> earlier;
  {
    auto const held = r.sys->lock();
    r.sys->save(held, earlier);
  }
  REQUIRE(r.run(1 * ms_ps).reason == core::pause_reason::system_time);
  r.links[0]->state           = std::byte{9};
  auto const             held = r.sys->lock();
  std::vector<std::byte> now;
  r.sys->save(held, now);
  r.sys->check_state(held, earlier);
  std::vector<std::byte> after;
  r.sys->save(held, after);
  CHECK(after == now);
  std::vector<std::byte> const junk{std::byte{1}, std::byte{2}};
  CHECK_THROWS_AS(r.sys->check_state(held, junk), popcorn::config_error);
}

TEST_CASE("a load that fails on its second link leaves the system as it was")
{
  rig r{.members = sleeper_and_runner()};
  r.build(variants()[1]);
  REQUIRE(r.run(100 * us_ps).reason == core::pause_reason::system_time);
  r.links[0]->state = std::byte{1};
  r.links[1]->state = std::byte{2};
  std::vector<std::byte> saved;
  {
    auto const held = r.sys->lock();
    r.sys->save(held, saved);
  }
  REQUIRE(r.run(300 * us_ps).reason == core::pause_reason::system_time);
  r.links[0]->state     = std::byte{5};
  r.links[1]->fail_load = true;
  auto const held       = r.sys->lock();
  auto const barrier    = r.sys->pending_barrier(held);
  CHECK_THROWS_AS(r.sys->load(held, saved), popcorn::config_error);
  CHECK(r.links[0]->state == std::byte{5});
  CHECK(r.sys->pending_barrier(held) == barrier);
}

namespace
{
struct stamp_seen
{
  std::vector<std::uint64_t> log;
  std::int64_t               at{};
};

auto stamp_after_pause(bool reload) -> stamp_seen
{
  popcorn::testing::test_arch* module = nullptr;
  auto                         make   = [&module] {
    return member<popcorn::testing::test_arch>(
        "idle", "idle_forever", [&module](popcorn::testing::machine_fixture<>& f) {
          auto const now = f.target->virtual_clock().now().value;
          std::ignore    = f.module->attached_events().schedule(icount{now + 103}, logged_kind, 7);
          module         = f.module;
        });
  };
  rig r{
      .members = {member("alu", "alu_entry"), make()}
  };
  r.build(variants()[0]);
  auto       goal    = r.goal(0, {.budget = icount{100}});
  auto const stopped = r.run({});
  REQUIRE(stopped.member == 0);
  r.release(0);
  REQUIRE(r.now_of(1) == stopped.at.ps);
  if(reload)
  {
    std::vector<core::snapshot> saved;
    std::vector<std::byte>      state;
    for(auto const& one : r.members)
    {
      saved.push_back(core::access(*one.on, 0, [](core::machine& m) { return m.snapshot(); }));
    }
    {
      auto const held = r.sys->lock();
      r.sys->save(held, state);
    }
    rig fresh{
        .members = {member("alu", "alu_entry"), make()}
    };
    fresh.build(variants()[0]);
    for(std::size_t index = 0; index < 2; ++index)
    {
      core::access(*fresh.members[index].on, 0, [&](core::machine& m) {
        m.restore(core::snapshot{saved[index].data()});
      });
    }
    {
      auto const held = fresh.sys->lock();
      fresh.sys->load(held, state);
    }
    r = std::move(fresh);
  }
  auto*                      log = &module->event_log;
  std::vector<std::uint64_t> seen;
  core::host_future<vtime>   landed;
  {
    auto const held_host = r.members[1].on->lock();
    auto const now       = r.members[1].on->member(held_host, 0).virtual_clock().time();
    landed               = r.members[1].on->post(
        held_host, 0,
        [&seen, log](core::machine&) {
          for(auto const& one : *log)
          {
            seen.push_back(one.payload);
          }
        },
        vtime{now.ps});
  }
  if(not landed.done())
  {
    REQUIRE(r.run({}).reason == core::pause_reason::idle);
  }
  return {.log = seen, .at = static_cast<std::int64_t>(bounded_get(landed).ps)};
}
}

TEST_CASE("a stamp at a pause point with an event held there runs after it, through save and load")
{
  auto const plain    = stamp_after_pause(false);
  auto const reloaded = stamp_after_pause(true);
  CHECK(plain.log == std::vector<std::uint64_t>{7});
  CHECK(reloaded.log == plain.log);
  CHECK(reloaded.at == plain.at);
}

TEST_CASE("a lone machine stopped between two same-count events runs a stamp at its time at once")
{
  popcorn::testing::test_arch* module = nullptr;
  auto                         lone   = member<popcorn::testing::test_arch>(
      "idle", "idle_forever", [&module](popcorn::testing::machine_fixture<>& f) {
        auto const now = f.target->virtual_clock().now().value;
        std::ignore    = f.module->attached_events().schedule(icount{now + 50}, logged_kind, 1);
        std::ignore    = f.module->attached_events().schedule(icount{now + 50}, logged_kind, 2);
        module         = f.module;
      });
  core::host_future<core::goal_result> stopped;
  {
    auto const held = lone.on->lock();
    stopped =
        lone.on->run(held, 0, {.stop_when = [&module] { return not module->event_log.empty(); }});
  }
  REQUIRE(stopped.get().stopped.reason == stop_reason::user);
  auto const held = lone.on->lock();
  auto&      m    = lone.on->member(held, 0);
  REQUIRE(m.next_event());
  REQUIRE(*m.next_event() <= m.virtual_clock().now());
  auto const landed = lone.on->post(held, 0, [](core::machine&) {}, m.virtual_clock().time());
  CHECK(landed.done());
}

TEST_CASE("equal stamps on a linked member keep their order when the due event is cancelled")
{
  popcorn::testing::test_arch* module = nullptr;
  std::uint64_t                due_id = 0;
  auto                         make   = [&module, &due_id] {
    return member<popcorn::testing::test_arch>(
        "idle", "idle_forever", [&module, &due_id](popcorn::testing::machine_fixture<>& f) {
          auto const now = f.target->virtual_clock().now().value;
          due_id         = f.module->attached_events().schedule(icount{now + 103}, logged_kind, 7);
          module         = f.module;
        });
  };
  rig r{
      .members = {member("alu", "alu_entry"), make()}
  };
  r.build(variants()[0]);
  auto goal = r.goal(0, {.budget = icount{100}});
  REQUIRE(r.run({}).member == 0);
  r.release(0);
  std::vector<int>         order;
  core::host_future<vtime> first;
  core::host_future<vtime> second;
  {
    auto const held_host = r.members[1].on->lock();
    auto&      m         = r.members[1].on->member(held_host, 0);
    auto const now       = m.virtual_clock().time();
    first =
        r.members[1].on->post(held_host, 0, [&order](core::machine&) { order.push_back(1); }, now);
    CHECK_FALSE(first.done());
    module->attached_events().cancel(due_id);
    second =
        r.members[1].on->post(held_host, 0, [&order](core::machine&) { order.push_back(2); }, now);
  }
  CHECK_FALSE(second.done());
  REQUIRE(r.run({}).reason == core::pause_reason::idle);
  std::ignore = bounded_get(first);
  std::ignore = bounded_get(second);
  CHECK(order == std::vector<int>{1, 2});
}

namespace
{
auto lone_stamp_after(bool through_snapshot) -> std::vector<std::uint64_t>
{
  popcorn::testing::test_arch* module = nullptr;
  auto                         make   = [&module] {
    return member<popcorn::testing::test_arch>(
        "idle", "idle_forever", [&module](popcorn::testing::machine_fixture<>& f) {
          auto const now = f.target->virtual_clock().now().value;
          std::ignore    = f.module->attached_events().schedule(icount{now + 103}, logged_kind, 7);
          module         = f.module;
        });
  };
  rig r{
      .members = {member("alu", "alu_entry"), make()}
  };
  r.build(variants()[0]);
  auto goal = r.goal(0, {.budget = icount{100}});
  REQUIRE(r.run({}).member == 0);
  r.release(0);
  auto lone = r.members[1];
  if(through_snapshot)
  {
    auto const saved =
        core::access(*lone.on, 0, [](core::machine& m) { return m.snapshot().data(); });
    r.sys.reset();
    lone = make();
    core::access(*lone.on, 0, [&saved](core::machine& m) { m.restore(core::snapshot{saved}); });
  }
  else
  {
    r.sys.reset();
  }
  auto*                      log = &module->event_log;
  std::vector<std::uint64_t> seen;
  core::host_future<vtime>   landed;
  vtime                      at{};
  {
    auto const held = lone.on->lock();
    at              = lone.on->member(held, 0).virtual_clock().time();
    landed          = lone.on->post(
        held, 0,
        [&seen, log](core::machine&) {
          for(auto const& one : *log)
          {
            seen.push_back(one.payload);
          }
        },
        at);
  }
  core::host_future<core::goal_result> plain;
  {
    auto const held = lone.on->lock();
    plain           = lone.on->run(held, 0, {.until_time = vtime{at.ps + us_ps}});
  }
  std::ignore = bounded_get(plain);
  CHECK(bounded_get(landed) == at);
  return seen;
}
}

TEST_CASE("a stamp at a held point runs after the held event on a member left alone, saved or not")
{
  CHECK(lone_stamp_after(false) == std::vector<std::uint64_t>{7});
  CHECK(lone_stamp_after(true) == std::vector<std::uint64_t>{7});
}

TEST_CASE("a dispatch cut short after one held event keeps a stamp behind the next one")
{
  popcorn::testing::test_arch* module = nullptr;
  std::uint64_t                due    = 0;
  auto                         lone   = member<popcorn::testing::test_arch>(
      "idle", "idle_forever", [&module, &due](popcorn::testing::machine_fixture<>& f) {
        due         = f.target->virtual_clock().now().value + 50;
        std::ignore = f.module->attached_events().schedule(icount{due}, logged_kind, 1);
        std::ignore = f.module->attached_events().schedule(icount{due}, logged_kind, 2);
        module      = f.module;
      });
  std::vector<std::uint64_t> seen;
  core::host_future<vtime>   landed;
  {
    auto const held  = lone.on->lock();
    auto&      m     = lone.on->member(held, 0);
    auto const until = vtime{m.virtual_clock().time().ps + 50 * 250'000};
    REQUIRE(m.run_slice({.max_instructions = icount{1'000'000},
                         .until_time       = until,
                         .hold_from_until  = true,
                         .internal_stop    = true})
                .stopped);
    REQUIRE(m.virtual_clock().now().value == due);
    REQUIRE(module->event_log.empty());
    auto const cut = m.run_slice(
        {.max_instructions = icount{1'000'000}, .until_time = until, .stop_when = [&module] {
           return not module->event_log.empty();
         }});
    REQUIRE(cut.stopped);
    REQUIRE(cut.stopped->reason == stop_reason::user);
    REQUIRE(module->event_log.size() == 1);
    landed = lone.on->post(
        held, 0,
        [&seen, &module](core::machine&) {
          for(auto const& one : module->event_log)
          {
            seen.push_back(one.payload);
          }
        },
        m.virtual_clock().time());
    CHECK_FALSE(landed.done());
  }
  core::host_future<core::goal_result> plain;
  {
    auto const held = lone.on->lock();
    plain           = lone.on->run(held, 0, {.budget = icount{1}});
  }
  std::ignore = bounded_get(plain);
  std::ignore = bounded_get(landed);
  CHECK(seen == std::vector<std::uint64_t>{1, 2});
}

TEST_CASE_TEMPLATE(
    "a time compared under its lock is read through an instrumented operator",
    T,
    core::sys_time,
    vtime,
    icount)
{
  constexpr std::uint32_t stores = 20'000;
  std::mutex              guard;
  T                       shared{0U};
  std::latch              start{2};
  std::thread             writer{[&] {
    start.arrive_and_wait();
    for(std::uint32_t n = 1; n <= stores; ++n)
    {
      std::scoped_lock const held{guard};
      shared = T{n};
    }
  }};
  start.arrive_and_wait();
  std::uint32_t seen      = 0;
  std::uint32_t backwards = 0;
  while(seen < stores)
  {
    std::scoped_lock const held{guard};
    if(shared < T{seen})
    {
      ++backwards;
    }
    while(T{seen} < shared)
    {
      ++seen;
    }
  }
  writer.join();
  CHECK(backwards == 0);
  CHECK(seen == stores);
}

#if defined(__SANITIZE_THREAD__)
extern "C"
{
  void __sanitizer_set_report_path(char const* path);
  void __tsan_on_report(void* report);
}

namespace
{
std::atomic<std::uint32_t> tsan_reports{0};
}

extern "C" void __tsan_on_report(void*)
{
  tsan_reports.fetch_add(1, std::memory_order_relaxed);
}

TEST_CASE_TEMPLATE(
    "an unlocked time comparison racing a store is reported by TSAN",
    T,
    core::sys_time,
    vtime,
    icount)
{
  auto const child = fork();
  REQUIRE(child >= 0);
  if(child == 0)
  {
    __sanitizer_set_report_path("/dev/null");
    constexpr std::uint32_t stores = 20'000;
    T                       shared{0U};
    std::latch              start{2};
    std::thread             writer{[&] {
      start.arrive_and_wait();
      for(std::uint32_t n = 1; n <= stores; ++n)
      {
        shared = T{n};
      }
    }};
    start.arrive_and_wait();
    std::uint32_t backwards = 0;
    for(std::uint32_t n = 0; n < stores; ++n)
    {
      backwards += shared < T{n} ? 1U : 0U;
    }
    writer.join();
    std::ignore = backwards;
    _exit(tsan_reports.load() == 0 ? 0 : 66);
  }
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 66);
}
#endif

TEST_CASE(
    "a stamp between a halted member's exact and held time runs at the end of the window and "
    "leaves its exact count")
{
  auto const after = [](bool stamped) {
    rig r{
        .members = {member("alu", "alu_entry"), member("idle", "idle_forever")}
    };
    r.build(variants()[0]);
    REQUIRE(r.run(100 * us_ps).reason == core::pause_reason::system_time);
    auto&      on = *r.members[1].on;
    auto const n =
        core::access(on, 0, [](core::machine& m) { return m.virtual_clock().now().value; });
    core::host_future<vtime> stamp;
    auto                     ran_at = std::make_shared<std::uint64_t>();
    if(stamped)
    {
      auto const at   = core::access(on, 0, [](core::machine& m) {
        return vtime{m.virtual_clock().time().ps + 50 * 250'000};
      });
      auto const held = on.lock();
      stamp           = on.post(
          held, 0,
          [ran_at](core::machine& m) { *ran_at = core::machine_internals::exact_now(m).value; },
          at);
    }
    core::access(on, 0, [n](core::machine& m) {
      auto& driver = core::machine_internals::clock_driver(m);
      driver.jump_to(icount{n + 100});
      driver.retract(icount{60});
    });
    auto const read = [&on] {
      return core::access(on, 0, [](core::machine& m) {
        return std::pair{
            core::machine_internals::exact_now(m).value, m.virtual_clock().now().value};
      });
    };
    REQUIRE(r.run(100 * us_ps).reason == core::pause_reason::system_time);
    auto const at_pause = read();
    REQUIRE(r.run(200 * us_ps).reason == core::pause_reason::system_time);
    auto const later = read();
    if(stamped)
    {
      CHECK(bounded_get(stamp).ps == *ran_at * 250'000);
      CHECK(*ran_at == n + 100);
    }
    return std::pair{at_pause, later};
  };
  CHECK(after(true) == after(false));
}

namespace
{
using wall_time = std::chrono::steady_clock::time_point;

constexpr std::int64_t   pace_ps    = 10 * ms_ps;
constexpr std::uint32_t  tick_kind  = 11;
constexpr std::uint32_t  input_kind = 12;
constexpr std::uint32_t  post_kind  = 13;
constexpr std::uint64_t  tick_each  = 4'000;
constexpr core::sys_time paced_end{50 * ms_ps};

class ticking_arch final : public popcorn::testing::test_arch
{
public:
  using test_arch::test_arch;

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    test_arch::on_event(kind, payload);
    if(kind == tick_kind)
    {
      std::ignore = attached_events().schedule(
          icount{attached_clock().now().value + tick_each}, tick_kind, payload + 1);
    }
    if(kind == input_kind)
    {
      if(on_input)
      {
        on_input();
      }
      ++inputs;
    }
  }

  std::atomic<int>                inputs{0};
  std::move_only_function<void()> on_input{};
};

auto settles(std::function_ref<bool()> reached) -> bool
{
  auto const until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while(not reached())
  {
    if(std::chrono::steady_clock::now() > until)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::microseconds{100});
  }
  return true;
}

struct paced_rig
{
  std::atomic<std::int64_t>                          wall_ns{0};
  std::atomic<std::uint64_t>                         reads{0};
  std::atomic<std::int64_t>                          barrier{0};
  std::atomic<int>                                   sleeps{0};
  std::atomic<bool>                                  jammed{false};
  std::atomic<int>                                   throws{0};
  std::atomic<bool>                                  pokes{false};
  std::atomic<int>                                   pumped{0};
  std::atomic<std::size_t>                           poked{0};
  std::atomic<std::uint64_t>                         poked_due{0};
  std::atomic<bool>                                  post_only{false};
  std::atomic<std::int64_t>                          input_barrier{-1};
  std::array<int, 2>                                 boundaries{};
  std::atomic<std::uint64_t>                         split_from{~std::uint64_t{}};
  std::atomic<std::thread::id>                       closer{};
  std::atomic<bool>                                  crossed{false};
  std::atomic<bool>                                  arrived{false};
  bool                                               split_rechecks{};
  std::int64_t                                       split_by{};
  int                                                closer_reads{};
  std::array<int, 2>                                 input{-1, -1};
  std::int64_t                                       q;
  std::vector<ticking_arch*>                         modules{};
  rig                                                r{};
  std::vector<core::host_future<core::goal_reached>> goals{};
  core::host_future<core::pause>                     pending{};

  explicit paced_rig(std::int64_t latency, bool busy = false, bool ticking = true) : q{latency}
  {
    REQUIRE(::pipe2(input.data(), O_NONBLOCK | O_CLOEXEC) == 0);
    for(std::size_t index = 0; index < 2; ++index)
    {
      auto const                                      runs = busy and index == 0;
      popcorn::testing::machine_fixture<ticking_arch> f{
          m33(), runs ? "alu" : "idle", core::machine_options{}};
      f.set("pc", sym(runs ? "alu" : "idle", runs ? "alu_entry" : "idle_forever"));
      f.set("r0", 0);
      if(ticking)
      {
        std::ignore = f.module->attached_events().schedule(
            icount{f.target->virtual_clock().now().value + tick_each}, tick_kind, 0);
      }
      f.module->on_input = [this] { input_barrier.store(barrier.load()); };
      modules.push_back(f.module);
      std::vector<std::unique_ptr<core::machine>> machines;
      machines.push_back(std::move(f.target));
      r.members.push_back(
          {.on = std::make_shared<core::host>(
               std::move(machines), core::slice_bounds{},
               core::host_hooks{
                   .boundary =
                       [this, index](core::member_id) {
                         if(index == 0 and jammed.load())
                         {
                           ++throws;
                           throw test_failure("boundary");
                         }
                         auto const post = ++boundaries[index] % 2 == 0;
                         if(not pokes.load())
                         {
                           std::ignore = drain_input();
                         }
                         else if(
                             index == poked.load()
                             and (post or not post_only.load())
                             and drain_input())
                         {
                           core::land_host_input(r.members[index].on->member_inline(0));
                           auto&      module = *modules[index];
                           auto const due    = module.attached_clock().now().value + 1;
                           poked_due.store(due);
                           std::ignore =
                               module.attached_events().schedule(icount{due}, input_kind, 0);
                           ++pumped;
                         }
                       },
                   .wall_now = [this]() noexcept { return now(); }}),
           .name = runs ? "runner" : "sleeper"});
    }
    r.links.push_back(std::make_shared<fake_link>(0, 1, latency));
    r.links[0]->on_drain = [this](std::int64_t at) { barrier.store(std::max(barrier.load(), at)); };
    r.sys                = std::make_unique<core::system>(
        r.members, std::vector<std::shared_ptr<core::member_link>>{r.links[0]},
        core::slice_bounds{},
        [this](std::size_t) {
          if(crossed.load() and std::this_thread::get_id() != closer.load())
          {
            arrived.store(true);
          }
        },
        [this](std::size_t) { ++sleeps; },
        [this]() noexcept { return ++reads >= split_from.load() ? split_read() : now(); });
    auto const                  held = r.sys->lock();
    std::vector<core::sys_time> offsets(2);
    r.sys->start(held, offsets);
    for(std::size_t index = 0; index < 2; ++index)
    {
      goals.push_back(
          r.sys->post_goal(held, index, {.until = popcorn::address{0x0800'0001}, .open = true}));
    }
  }

  paced_rig(paced_rig const&)                    = delete;
  auto operator=(paced_rig const&) -> paced_rig& = delete;

  ~paced_rig()
  {
    r.sys.reset();
    ::close(input[0]);
    ::close(input[1]);
  }

  [[nodiscard]] auto now() const noexcept -> wall_time
  {
    return wall_time{std::chrono::nanoseconds{wall_ns.load()}};
  }

  auto split_read() noexcept -> wall_time
  {
    auto const      self = std::this_thread::get_id();
    std::thread::id none{};
    closer.compare_exchange_strong(none, self);
    if(closer.load() != self)
    {
      std::ignore = settles([this] { return crossed.load(); });
      return now();
    }
    auto const seen = now();
    if(not crossed.load() and ++closer_reads == (split_rechecks ? 1 : 2))
    {
      advance(split_by);
      crossed.store(true);
      if(split_rechecks)
      {
        std::ignore = settles([this] { return arrived.load(); });
      }
    }
    return seen;
  }

  auto drain_input() const -> bool
  {
    char byte{};
    auto read = false;
    while(::read(input[0], &byte, 1) == 1)
    {
      read = true;
    }
    return read;
  }

  void regoal(std::size_t index, core::member_goal wanted)
  {
    {
      auto const held = r.sys->lock();
      r.sys->withdraw(held, index);
    }
    goals.push_back(r.goal(index, std::move(wanted)));
  }

  [[nodiscard]] auto time_of(std::size_t index) const -> std::int64_t
  {
    auto const held = r.sys->lock();
    return r.sys->time_of(held, index).ps;
  }

  void resume(std::optional<core::sys_time> until = {}, bool paced = true)
  {
    auto const held = r.sys->lock();
    pending = r.sys->resume(held, until, paced ? std::optional{core::pacing{}} : std::nullopt);
  }

  [[nodiscard]] auto paced() const -> bool
  {
    auto const held = r.sys->lock();
    return r.sys->paced(held);
  }

  [[nodiscard]] auto settled() const -> bool
  {
    return settles([this] {
      return pending.done() or std::ranges::all_of(r.members, [](core::member_ref const& one) {
               return one.on->state(0) == core::host_state::pace_wait;
             });
    });
  }

  void advance(std::int64_t ps) noexcept
  {
    wall_ns.fetch_add(ps / 1'000);
  }

  void step(std::int64_t ps)
  {
    auto const before = reads.load();
    advance(ps);
    r.sys->wake();
    REQUIRE(settles([&] { return pending.done() or reads.load() >= before + 2; }));
    REQUIRE(settled());
  }

  void reaches(std::int64_t at)
  {
    REQUIRE(settles([&] { return barrier.load() >= at; }));
    REQUIRE(settled());
    CHECK(barrier.load() == at);
  }

  auto halt() -> core::pause
  {
    r.sys->request_pause();
    for(int tries = 0; tries < 100'000 and not pending.wait_for(std::chrono::milliseconds{1});
        ++tries)
    {
      advance(q);
      r.sys->wake();
    }
    return bounded_get(pending);
  }
};
}

TEST_CASE("a paced system on a frozen wall clock runs one window, an unpaced one runs on")
{
  paced_rig p{20 * us_ps};
  {
    auto const held = p.r.sys->lock();
    CHECK_THROWS_AS(
        std::ignore = p.r.sys->resume(held, {}, core::pacing{.slice = {}}), std::invalid_argument);
  }
  CHECK_FALSE(p.paced());
  p.resume();
  p.reaches(p.q);
  CHECK(p.paced());
  auto const stopped = p.halt();
  CHECK(stopped.reason == core::pause_reason::requested);
  CHECK(stopped.at.ps <= p.q + pace_ps + p.q);
  CHECK(stopped.windows <= static_cast<std::uint64_t>((pace_ps + p.q) / p.q));
  CHECK_FALSE(p.paced());
  p.resume({}, false);
  CHECK_FALSE(p.paced());
  REQUIRE(settles([&] { return p.barrier.load() > stopped.at.ps + pace_ps + p.q; }));
  p.r.sys->request_pause();
  CHECK(bounded_get(p.pending).reason == core::pause_reason::requested);
  CHECK(p.sleeps.load() == 0);
}

TEST_CASE("each slice of wall time moves a paced system's last barrier by one slice")
{
  for(auto const busy : {false, true})
  {
    CAPTURE(busy);
    paced_rig p{20 * us_ps, busy};
    p.resume();
    p.reaches(p.q);
    for(std::int64_t k = 1; k <= 10; ++k)
    {
      p.step(pace_ps);
      p.reaches(p.q + k * pace_ps);
    }
    CHECK(p.sleeps.load() == 0);
    CHECK(p.halt().reason == core::pause_reason::requested);
  }
}

TEST_CASE("a paced system with a quantum above the slice runs a window once the wall reaches it")
{
  paced_rig p{50 * ms_ps};
  p.resume();
  p.reaches(p.q);
  for(std::int64_t k = 1; k <= 12; ++k)
  {
    p.step(pace_ps);
    p.reaches(p.q * (1 + k * pace_ps / p.q));
  }
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("a paced system drops the wall time it lags beyond one slice")
{
  paced_rig p{20 * us_ps};
  p.resume();
  p.reaches(p.q);
  p.step(10 * pace_ps);
  p.reaches(2 * p.q + pace_ps);
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("a descriptor waking one paced member wakes the others to run the window the wall allows")
{
  paced_rig  p{20 * us_ps};
  auto const id = p.r.members[0].on->watch(0, p.input[0], [] { return false; });
  p.resume();
  p.reaches(p.q);
  p.advance(p.q);
  char const byte = 'x';
  REQUIRE(::write(p.input[1], &byte, 1) == 1);
  p.reaches(2 * p.q);
  p.r.members[0].on->unwatch(id);
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("a pause requested on a paced system is taken once the wall reaches the next barrier")
{
  paced_rig p{20 * us_ps};
  p.resume();
  p.reaches(p.q);
  auto const before = p.reads.load();
  p.r.sys->request_pause();
  REQUIRE(settles([&] { return p.reads.load() >= before + 4; }));
  REQUIRE(p.settled());
  p.advance(p.q);
  auto const stopped = bounded_get(p.pending);
  CHECK(stopped.reason == core::pause_reason::requested);
  CHECK(stopped.at.ps == 2 * p.q);
  p.advance(5 * pace_ps);
  p.resume();
  p.reaches(2 * p.q + pace_ps);
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("a paced member woken early wakes at the wall instant its barrier is allowed, once")
{
  paced_rig p{20 * us_ps + 500};
  p.resume();
  p.reaches(p.q);
  auto before = p.reads.load();
  p.r.sys->request_pause();
  REQUIRE(settles([&] { return p.reads.load() >= before + 4; }));
  REQUIRE(p.settled());
  before = p.reads.load();
  p.advance(p.q / 1'000 * 1'000);
  std::this_thread::sleep_for(std::chrono::milliseconds{30});
  CHECK(p.reads.load() == before);
  p.advance(1'000);
  auto const stopped = bounded_get(p.pending);
  CHECK(stopped.reason == core::pause_reason::requested);
  CHECK(stopped.at.ps == 2 * p.q);
  CHECK(p.reads.load() == before + 3);
}

TEST_CASE("a paced member whose early-wake pump throws on a readable descriptor fails once")
{
  paced_rig  p{20 * us_ps};
  auto const id = p.r.members[0].on->watch(0, p.input[0], [] { return false; });
  p.resume();
  p.reaches(p.q);
  p.jammed.store(true);
  char const byte = 'x';
  REQUIRE(::write(p.input[1], &byte, 1) == 1);
  REQUIRE(settles([&] { return p.throws.load() >= 1; }));
  std::this_thread::sleep_for(std::chrono::milliseconds{30});
  CHECK(p.throws.load() == 1);
  p.advance(p.q + pace_ps);
  p.r.sys->wake();
  auto const stopped = bounded_get(p.pending);
  CHECK(stopped.reason == core::pause_reason::error);
  CHECK(stopped.member == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds{30});
  CHECK(p.throws.load() == 1);
  p.r.members[0].on->unwatch(id);
}

TEST_CASE("a paced member the wall clock holds back sleeps until it allows one slice more")
{
  paced_rig p{20 * us_ps};
  p.resume();
  p.reaches(p.q);
  p.advance(pace_ps / 2);
  std::this_thread::sleep_for(std::chrono::milliseconds{30});
  CHECK(p.barrier.load() == p.q);
  p.advance(pace_ps / 2 + p.q);
  p.reaches(2 * p.q + pace_ps);
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("a paced resume after a load anchors the wall clock at the loaded pending barrier")
{
  std::vector<std::byte> state;
  core::sys_time         loaded{};
  {
    paced_rig ahead{20 * us_ps};
    ahead.resume(paced_end, false);
    REQUIRE(bounded_get(ahead.pending).reason == core::pause_reason::system_time);
    auto const held = ahead.r.sys->lock();
    ahead.r.sys->withdraw(held, 0);
    ahead.r.sys->withdraw(held, 1);
    ahead.r.sys->save(held, state);
    loaded = ahead.r.sys->pending_barrier(held);
  }
  paced_rig p{20 * us_ps};
  p.resume();
  p.reaches(p.q);
  REQUIRE(p.halt().reason == core::pause_reason::requested);
  {
    auto const held = p.r.sys->lock();
    p.r.sys->withdraw(held, 0);
    p.r.sys->withdraw(held, 1);
    p.r.sys->load(held, state);
  }
  for(std::size_t index = 0; index < 2; ++index)
  {
    p.goals.push_back(p.r.goal(index, {.until = popcorn::address{0x0800'0001}, .open = true}));
  }
  p.resume();
  p.reaches(loaded.ps);
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("paced system runs give the unpaced run's results at any quantum and wall schedule")
{
  std::optional<std::vector<std::uint64_t>> reference;
  for(auto const q : {20 * us_ps, ms_ps})
  {
    for(auto const step :
        {std::optional<std::int64_t>{}, std::optional{pace_ps / 3}, std::optional{2 * pace_ps}})
    {
      CAPTURE(q);
      CAPTURE(step.value_or(0));
      paced_rig p{q};
      p.resume(paced_end, step.has_value());
      while(step and not p.pending.done())
      {
        p.step(*step);
      }
      auto const stopped = bounded_get(p.pending);
      REQUIRE(stopped.reason == core::pause_reason::system_time);
      auto dump = p.r.dump();
      for(auto const* module : p.modules)
      {
        REQUIRE(module->event_log.size() == 49);
        for(auto const& [logged, at] : std::views::zip(module->event_log, module->event_times))
        {
          dump.insert(dump.end(), {logged.kind, logged.payload, logged.at.value, at.ps});
        }
      }
      if(reference)
      {
        CHECK(dump == *reference);
      }
      reference = dump;
    }
  }
}

TEST_CASE("a member that runs a window another member closed wakes it, at either read order")
{
  for(auto const rechecks : {true, false})
  {
    CAPTURE(rechecks);
    paced_rig p{50 * ms_ps};
    p.split_rechecks = rechecks;
    p.split_by       = p.q - pace_ps;
    p.resume();
    p.reaches(p.q);
    p.split_from.store(p.reads.load() + 4);
    p.advance(p.q + pace_ps);
    p.reaches(3 * p.q);
    CHECK(p.crossed.load());
    CHECK(p.halt().reason == core::pause_reason::requested);
  }
}

TEST_CASE("paced free runs give the unpaced free run's records at any quantum and wall schedule")
{
  for(auto const& [ticking, open] : {
          std::pair{true,  true },
          {false, true },
          {false, false}
  })
  {
    for(auto const q : {20 * us_ps, ms_ps})
    {
      std::optional<std::pair<std::vector<std::uint64_t>, std::vector<drained>>> reference;
      for(auto const step :
          {std::optional<std::int64_t>{}, std::optional{pace_ps / 3}, std::optional{2 * pace_ps}})
      {
        CAPTURE(ticking);
        CAPTURE(open);
        CAPTURE(q);
        CAPTURE(step.value_or(0));
        paced_rig p{q, false, ticking};
        p.r.links[0]->busy = not ticking;
        if(not open)
        {
          {
            auto const held = p.r.sys->lock();
            p.r.sys->withdraw(held, 0);
            p.r.sys->withdraw(held, 1);
          }
          p.goals.push_back(p.r.goal(0, {.until = popcorn::address{0x0800'0001}}));
          p.goals.push_back(p.r.goal(1, {.until = popcorn::address{0x0800'0001}}));
        }
        p.resume({}, step.has_value());
        if(step)
        {
          for(int steps = 0; steps < 100 and p.barrier.load() < paced_end.ps; ++steps)
          {
            p.step(*step);
          }
          REQUIRE(p.barrier.load() >= paced_end.ps);
          REQUIRE(p.halt().reason == core::pause_reason::requested);
        }
        else
        {
          REQUIRE(settles([&] { return p.barrier.load() >= paced_end.ps; }));
          p.r.sys->request_pause();
          REQUIRE(bounded_get(p.pending).reason == core::pause_reason::requested);
        }
        std::pair<std::vector<std::uint64_t>, std::vector<drained>> seen;
        for(auto const* module : p.modules)
        {
          for(auto const& [logged, at] : std::views::zip(module->event_log, module->event_times))
          {
            if(at.ps < static_cast<std::uint64_t>(paced_end.ps))
            {
              seen.first.insert(
                  seen.first.end(), {logged.kind, logged.payload, logged.at.value, at.ps});
            }
          }
        }
        CHECK(seen.first.size() == (ticking ? 2 * 49 * 4 : 0));
        std::ranges::copy_if(
            p.r.links[0]->drains, std::back_inserter(seen.second), [q](drained const& one) {
              return one.barrier != one.next
                 and one.window + 1 < static_cast<std::uint64_t>(paced_end.ps / q);
            });
        CHECK(seen.second.size() >= static_cast<std::size_t>(paced_end.ps / q - 1));
        if(reference)
        {
          CHECK(seen == *reference);
        }
        reference = seen;
      }
    }
  }
}

TEST_CASE("a paced member whose early sleep ends at its barrier wakes the members asleep longer")
{
  paced_rig  p{20 * us_ps};
  auto const id = p.r.members[0].on->watch(0, p.input[0], [] { return false; });
  p.resume();
  p.reaches(p.q);
  auto const before = p.reads.load();
  char const byte   = 'x';
  REQUIRE(::write(p.input[1], &byte, 1) == 1);
  REQUIRE(settles([&] { return p.reads.load() >= before + 2; }));
  REQUIRE(p.settled());
  p.advance(p.q);
  p.reaches(2 * p.q);
  p.r.members[0].on->unwatch(id);
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("a paced system with nothing due follows the wall clock, an unpaced one sleeps")
{
  paced_rig p{20 * us_ps, false, false};
  p.resume();
  p.reaches(p.q);
  for(std::int64_t k = 1; k <= 10; ++k)
  {
    p.step(pace_ps);
    p.reaches(p.q + k * pace_ps);
  }
  CHECK(p.sleeps.load() == 0);
  CHECK(p.halt().reason == core::pause_reason::requested);

  paced_rig unpaced{20 * us_ps, false, false};
  unpaced.resume({}, false);
  REQUIRE(settles([&] { return unpaced.sleeps.load() >= 2; }));
  auto const slept = unpaced.barrier.load();
  std::this_thread::sleep_for(std::chrono::milliseconds{30});
  CHECK(unpaced.barrier.load() == slept);
  CHECK(slept < pace_ps);
  unpaced.r.sys->request_pause();
  CHECK(bounded_get(unpaced.pending).reason == core::pause_reason::requested);
}

TEST_CASE("input to a paced member with nothing due is taken at its wall-equivalent system time")
{
  paced_rig  p{20 * us_ps, false, false};
  auto const id = p.r.members[0].on->watch(0, p.input[0], [] { return false; });
  p.pokes.store(true);
  p.resume();
  p.reaches(p.q);
  constexpr std::int64_t k = 5;
  for(std::int64_t step = 1; step <= k; ++step)
  {
    p.step(pace_ps);
  }
  p.reaches(p.q + k * pace_ps);
  char const byte = 'x';
  REQUIRE(::write(p.input[1], &byte, 1) == 1);
  REQUIRE(settles([&] { return p.pumped.load() == 1; }));
  REQUIRE(p.settled());
  p.step(pace_ps);
  REQUIRE(settles([&] { return p.modules[0]->inputs.load() == 1; }));
  p.r.members[0].on->unwatch(id);
  REQUIRE(p.halt().reason == core::pause_reason::requested);
  auto const& module = *p.modules[0];
  auto const  taken  = std::ranges::find(
      module.event_log, input_kind, &popcorn::testing::test_arch::logged_event::kind);
  REQUIRE(taken != module.event_log.end());
  auto const at = static_cast<std::int64_t>(
      module.event_times[static_cast<std::size_t>(taken - module.event_log.begin())].ps);
  auto const wall = p.q + k * pace_ps;
  CHECK(at >= wall - pace_ps - p.q);
  CHECK(at <= wall + pace_ps + p.q);
}

TEST_CASE("a stamp posted to a paced system with nothing due runs at its stamp")
{
  paced_rig  p{20 * us_ps, false, false};
  auto const at     = vtime{static_cast<std::uint64_t>(p.q + 3 * pace_ps + 7 * us_ps)};
  auto const ran_at = std::make_shared<std::atomic<std::uint64_t>>(0);
  p.resume();
  p.reaches(p.q);
  core::host_future<vtime> stamp;
  {
    auto const held = p.r.members[1].on->lock();
    stamp           = p.r.members[1].on->post(
        held, 0, [ran_at](core::machine& m) { ran_at->store(m.virtual_clock().time().ps); }, at);
  }
  for(int steps = 0; steps < 5 and ran_at->load() == 0; ++steps)
  {
    p.step(pace_ps);
  }
  CHECK(bounded_get(stamp) == at);
  CHECK(ran_at->load() == at.ps);
  CHECK(p.halt().reason == core::pause_reason::requested);
}

TEST_CASE("a pause requested on a paced system with nothing due is taken within one quantum")
{
  paced_rig p{20 * us_ps, false, false};
  p.resume();
  p.reaches(p.q);
  p.step(pace_ps);
  p.reaches(p.q + pace_ps);
  auto const before = p.reads.load();
  p.r.sys->request_pause();
  REQUIRE(settles([&] { return p.reads.load() >= before + 4; }));
  REQUIRE(p.settled());
  p.advance(p.q);
  auto const stopped = bounded_get(p.pending);
  CHECK(stopped.reason == core::pause_reason::requested);
  CHECK(stopped.at.ps == 2 * p.q + pace_ps);
  CHECK(p.sleeps.load() == 0);
}

TEST_CASE("members with nothing due and goals that are not open pause as IDLE, paced or not")
{
  for(auto const paced : {false, true})
  {
    CAPTURE(paced);
    paced_rig p{20 * us_ps, false, false};
    {
      auto const held = p.r.sys->lock();
      p.r.sys->withdraw(held, 0);
      p.r.sys->withdraw(held, 1);
    }
    auto a = p.r.goal(0, {.until = popcorn::address{0x0800'0001}});
    auto b = p.r.goal(1, {.until = popcorn::address{0x0800'0001}});
    p.resume({}, paced);
    auto const stopped = bounded_get(p.pending);
    CHECK(stopped.reason == core::pause_reason::idle);
    CHECK(bounded_get(a).stopped.reason == stop_reason::idle);
    CHECK(bounded_get(b).stopped.reason == stop_reason::idle);
    CHECK(p.sleeps.load() == 0);
  }
}

TEST_CASE("a member asleep in a paced window stands at a member stop's point, as unpaced")
{
  for(auto const q : {20 * us_ps, ms_ps})
  {
    std::optional<std::int64_t> reference;
    for(auto const paced : {false, true})
    {
      CAPTURE(q);
      CAPTURE(paced);
      paced_rig p{q, true, false};
      p.regoal(0, {.exact = icount{40'040}, .open = true});
      p.resume({}, paced);
      for(int steps = 0; paced and steps < 10 and not p.pending.done(); ++steps)
      {
        p.step(pace_ps);
      }
      auto const stopped = bounded_get(p.pending);
      REQUIRE(stopped.reason == core::pause_reason::delivered);
      CHECK(stopped.member == 0);
      CHECK(stopped.at.ps == std::int64_t{40'040} * 250 * 1'000);
      CHECK(p.time_of(1) == stopped.at.ps);
      if(reference)
      {
        CHECK(p.time_of(1) == *reference);
      }
      reference = p.time_of(1);
    }
  }
}

TEST_CASE("a post due just before a barrier reaches a member asleep in a paced window at its due")
{
  for(auto const [quiet, q] :
      std::views::cartesian_product(std::array{false, true}, std::array{20 * us_ps, 500 * us_ps}))
  {
    auto const at_barrier = quiet ? pace_ps + q : 2'500 * us_ps;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> reference;
    for(auto const paced : {false, true})
    {
      CAPTURE(quiet);
      CAPTURE(q);
      CAPTURE(paced);
      paced_rig         p{q, quiet, not quiet};
      std::atomic<bool> posted{false};
      auto const        due = icount{
          p.modules[1]
              ->attached_clock()
              .to_icount(vtime{static_cast<std::uint64_t>(at_barrier)})
              .value
          - 1};
      p.r.links[0]->on_drain = [&p, &posted, due, at_barrier](std::int64_t at) {
        p.barrier.store(std::max(p.barrier.load(), at));
        if(at == at_barrier and not posted.exchange(true))
        {
          std::ignore = p.modules[1]->attached_events().schedule(due, post_kind, 0);
        }
      };
      p.resume({}, paced);
      if(paced)
      {
        p.reaches(p.q);
        p.step(pace_ps);
        REQUIRE(p.halt().reason == core::pause_reason::requested);
      }
      else
      {
        REQUIRE(settles([&] { return p.barrier.load() >= at_barrier + ms_ps; }));
        p.r.sys->request_pause();
        REQUIRE(bounded_get(p.pending).reason == core::pause_reason::requested);
      }
      REQUIRE(posted.load());
      auto const& module = *p.modules[1];
      auto const  taken  = std::ranges::find(
          module.event_log, post_kind, &popcorn::testing::test_arch::logged_event::kind);
      REQUIRE(taken != module.event_log.end());
      auto const seen = std::pair{
          taken->at.value,
          module.event_times[static_cast<std::size_t>(taken - module.event_log.begin())].ps};
      CHECK(seen.first == due.value);
      if(reference)
      {
        CHECK(seen == *reference);
      }
      reference = seen;
    }
  }
}

TEST_CASE(
    "input to a paced member asleep in a timed open goal is taken at its wall-equivalent time")
{
  paced_rig p{20 * us_ps, false, false};
  p.regoal(
      0, {.until      = popcorn::address{0x0800'0001},
          .until_time = core::sys_time{p.q + 5 * pace_ps},
          .open       = true});
  auto const id = p.r.members[0].on->watch(0, p.input[0], [] { return false; });
  p.pokes.store(true);
  p.resume();
  p.reaches(p.q);
  constexpr std::int64_t k = 3;
  for(std::int64_t step = 1; step <= k; ++step)
  {
    p.step(pace_ps);
  }
  p.reaches(p.q + k * pace_ps);
  char const byte = 'x';
  REQUIRE(::write(p.input[1], &byte, 1) == 1);
  REQUIRE(settles([&] { return p.pumped.load() == 1; }));
  REQUIRE(p.settled());
  p.step(pace_ps);
  REQUIRE(settles([&] { return p.modules[0]->inputs.load() == 1; }));
  p.r.members[0].on->unwatch(id);
  REQUIRE(p.halt().reason == core::pause_reason::requested);
  auto const& module = *p.modules[0];
  auto const  taken  = std::ranges::find(
      module.event_log, input_kind, &popcorn::testing::test_arch::logged_event::kind);
  REQUIRE(taken != module.event_log.end());
  auto const at = static_cast<std::int64_t>(
      module.event_times[static_cast<std::size_t>(taken - module.event_log.begin())].ps);
  auto const wall = p.q + k * pace_ps;
  CHECK(at >= wall - pace_ps - p.q);
  CHECK(at <= wall + pace_ps + p.q);
}

TEST_CASE(
    "a stamp below the last completed barrier fails on a paced sleeper, "
    "one above runs at its time")
{
  for(auto const below : {false, true})
  {
    CAPTURE(below);
    paced_rig p{ms_ps, false, false};
    p.resume();
    p.reaches(p.q);
    p.step(pace_ps);
    p.reaches(p.q + pace_ps);
    p.step(pace_ps - p.q);
    p.reaches(2 * pace_ps);
    auto const at = vtime{
        static_cast<std::uint64_t>(below ? 2 * pace_ps - pace_ps / 2 : 2 * pace_ps + p.q / 2)};
    auto const               ran_at = std::make_shared<std::atomic<std::uint64_t>>(0);
    core::host_future<vtime> stamp;
    {
      auto const held = p.r.members[1].on->lock();
      stamp           = p.r.members[1].on->post(
          held, 0, [ran_at](core::machine& m) { ran_at->store(m.virtual_clock().time().ps); }, at);
    }
    REQUIRE(p.settled());
    p.step(pace_ps);
    if(below)
    {
      CHECK_THROWS_AS(std::ignore = bounded_get(stamp), std::invalid_argument);
      CHECK(ran_at->load() == 0);
    }
    else
    {
      CHECK(bounded_get(stamp) == at);
      CHECK(ran_at->load() == at.ps);
    }
    CHECK(p.halt().reason == core::pause_reason::requested);
  }
}

TEST_CASE("input to a quiet paced member mid-slice lands at the last completed barrier")
{
  paced_rig  p{20 * us_ps, false, false};
  auto const id = p.r.members[0].on->watch(0, p.input[0], [] { return false; });
  p.pokes.store(true);
  p.resume();
  p.reaches(p.q);
  for(int step = 0; step < 3; ++step)
  {
    p.step(pace_ps);
  }
  p.step(pace_ps / 2);
  auto const wall = p.q + 3 * pace_ps + pace_ps / 2;
  p.reaches(wall);
  char const byte = 'x';
  REQUIRE(::write(p.input[1], &byte, 1) == 1);
  REQUIRE(settles([&] { return p.pumped.load() == 1; }));
  REQUIRE(p.settled());
  p.step(pace_ps);
  REQUIRE(settles([&] { return p.modules[0]->inputs.load() == 1; }));
  p.r.members[0].on->unwatch(id);
  REQUIRE(p.halt().reason == core::pause_reason::requested);
  auto const& module = *p.modules[0];
  auto const  taken  = std::ranges::find(
      module.event_log, input_kind, &popcorn::testing::test_arch::logged_event::kind);
  REQUIRE(taken != module.event_log.end());
  auto const at = static_cast<std::int64_t>(
      module.event_times[static_cast<std::size_t>(taken - module.event_log.begin())].ps);
  CHECK(at >= wall);
  CHECK(at <= wall + p.q);
}

TEST_CASE("input to a member asleep beside a busy one lands at the last completed barrier")
{
  for(auto const [timed, paced, post] : std::views::cartesian_product(
          std::array{false, true}, std::array{false, true}, std::array{false, true}))
  {
    if(paced and post)
    {
      continue;
    }
    CAPTURE(timed);
    CAPTURE(paced);
    CAPTURE(post);
    paced_rig p{20 * us_ps, true, false};
    p.poked.store(1);
    p.post_only.store(post);
    if(timed)
    {
      p.regoal(
          1, {.until      = popcorn::address{0x0800'0001},
              .until_time = core::sys_time{500 * ms_ps},
              .open       = true});
    }
    auto const id = p.r.members[1].on->watch(0, p.input[0], [] { return false; });
    p.pokes.store(true);
    p.resume({}, paced);
    if(paced)
    {
      p.reaches(p.q);
      for(int step = 0; step < 3; ++step)
      {
        p.step(pace_ps);
      }
      p.reaches(p.q + 3 * pace_ps);
    }
    else
    {
      REQUIRE(settles([&] { return p.barrier.load() >= 2 * ms_ps; }));
    }
    auto const written_at = p.barrier.load();
    char const byte       = 'x';
    REQUIRE(::write(p.input[1], &byte, 1) == 1);
    REQUIRE(settles([&] { return p.pumped.load() == 1; }));
    if(paced)
    {
      REQUIRE(p.settled());
      p.step(pace_ps);
    }
    REQUIRE(settles([&] { return p.modules[1]->inputs.load() == 1; }));
    auto const taken_by = p.barrier.load();
    p.r.members[1].on->unwatch(id);
    REQUIRE(p.halt().reason == core::pause_reason::requested);
    auto const& module = *p.modules[1];
    auto const  taken  = std::ranges::find(
        module.event_log, input_kind, &popcorn::testing::test_arch::logged_event::kind);
    REQUIRE(taken != module.event_log.end());
    auto const at = static_cast<std::int64_t>(
        module.event_times[static_cast<std::size_t>(taken - module.event_log.begin())].ps);
    MESSAGE("barrier at write ", written_at, " ps, input taken at ", at, " ps");
    CHECK(taken->at.value == p.poked_due.load());
    CHECK(at >= written_at);
    CHECK(at <= taken_by + p.q);
    CHECK(p.input_barrier.load() <= at);
  }
}

TEST_CASE("input to a sleeper in the window of a member stop leaves it at the stop's point")
{
  paced_rig p{ms_ps, true, false};
  p.poked.store(1);
  p.regoal(0, {.exact = icount{44'040}, .open = true});
  auto const id = p.r.members[1].on->watch(0, p.input[0], [] { return false; });
  p.pokes.store(true);
  p.resume();
  p.reaches(p.q);
  p.step(pace_ps);
  p.reaches(p.q + pace_ps);
  char const byte = 'x';
  REQUIRE(::write(p.input[1], &byte, 1) == 1);
  REQUIRE(settles([&] { return p.pumped.load() == 1; }));
  REQUIRE(p.settled());
  p.step(pace_ps);
  auto const stopped = bounded_get(p.pending);
  p.r.members[1].on->unwatch(id);
  REQUIRE(stopped.reason == core::pause_reason::delivered);
  CHECK(stopped.member == 0);
  CHECK(stopped.at.ps == std::int64_t{44'040} * 250'000);
  CHECK(p.time_of(1) == stopped.at.ps);
  auto const& module = *p.modules[1];
  auto const  taken  = std::ranges::find(
      module.event_log, input_kind, &popcorn::testing::test_arch::logged_event::kind);
  REQUIRE(taken != module.event_log.end());
  CHECK(
      static_cast<std::int64_t>(
          module.event_times[static_cast<std::size_t>(taken - module.event_log.begin())].ps)
      >= p.q + pace_ps);
}

TEST_CASE("a body posted to a sleeping member beside a busy one runs at the last completed barrier")
{
  paced_rig p{20 * us_ps, true, false};
  p.resume({}, false);
  REQUIRE(settles([&] { return p.barrier.load() >= 2 * ms_ps; }));
  auto const               posted_at = p.barrier.load();
  auto const               ran_at    = std::make_shared<std::atomic<std::int64_t>>(-1);
  core::host_future<vtime> done;
  {
    auto const held = p.r.members[1].on->lock();
    done            = p.r.members[1].on->post(held, 0, [ran_at](core::machine& m) {
      ran_at->store(static_cast<std::int64_t>(m.virtual_clock().time().ps));
    });
  }
  std::ignore = bounded_get(done);
  p.r.sys->request_pause();
  REQUIRE(bounded_get(p.pending).reason == core::pause_reason::requested);
  MESSAGE("barrier at post ", posted_at, " ps, body ran at ", ran_at->load(), " ps");
  CHECK(ran_at->load() >= posted_at);
}

TEST_CASE("a stamp below the last completed barrier fails on a halted member with nothing due")
{
  paced_rig p{20 * us_ps, true, false};
  {
    auto const held = p.r.sys->lock();
    p.r.sys->withdraw(held, 1);
  }
  p.resume({}, false);
  REQUIRE(settles([&] { return p.barrier.load() >= 2 * ms_ps; }));
  auto const               written_at = p.barrier.load();
  auto const               ran        = std::make_shared<std::atomic<bool>>(false);
  core::host_future<vtime> stamp;
  {
    auto const held = p.r.members[1].on->lock();
    stamp           = p.r.members[1].on->post(
        held, 0, [ran](core::machine&) { ran->store(true); },
        vtime{static_cast<std::uint64_t>(written_at / 2)});
  }
  CHECK_THROWS_AS(std::ignore = bounded_get(stamp), std::invalid_argument);
  CHECK_FALSE(ran->load());
  p.r.sys->request_pause();
  REQUIRE(bounded_get(p.pending).reason == core::pause_reason::requested);
}

namespace
{
auto paused_sleeper(paced_rig& p) -> std::int64_t
{
  auto const past = p.barrier.load() + 2 * ms_ps;
  p.resume({}, false);
  REQUIRE(settles([&] { return p.barrier.load() >= past; }));
  p.r.sys->request_pause();
  REQUIRE(bounded_get(p.pending).reason == core::pause_reason::requested);
  auto const held = p.r.sys->lock();
  return p.r.sys->pending_barrier(held).ps;
}

auto clock_in(paced_rig& p, std::size_t member) -> std::int64_t
{
  auto const ran_at = std::make_shared<std::atomic<std::int64_t>>(-1);
  auto const held   = p.r.members[member].on->lock();
  auto       posted = p.r.members[member].on->post(held, 0, [ran_at](core::machine& m) {
    ran_at->store(static_cast<std::int64_t>(m.virtual_clock().time().ps));
  });
  std::ignore       = bounded_get(posted);
  return ran_at->load();
}
}

TEST_CASE(
    "a stamp below the paused window fails on a paused sleeper, one inside it runs at its time")
{
  paced_rig  p{20 * us_ps, true, false};
  auto const barrier = paused_sleeper(p);
  {
    auto const held = p.r.members[1].on->lock();
    CHECK_THROWS_AS(
        std::ignore = p.r.members[1].on->post(
            held, 0, [](core::machine&) {},
            vtime{static_cast<std::uint64_t>(barrier - 3 * p.q / 2)}),
        std::invalid_argument);
  }
  auto const               at     = vtime{static_cast<std::uint64_t>(barrier - p.q / 2)};
  auto const               ran_at = std::make_shared<std::atomic<std::uint64_t>>(0);
  core::host_future<vtime> stamp;
  {
    auto const held = p.r.members[1].on->lock();
    stamp           = p.r.members[1].on->post(
        held, 0, [ran_at](core::machine& m) { ran_at->store(m.virtual_clock().time().ps); }, at);
  }
  p.resume({}, false);
  CHECK(bounded_get(stamp) == at);
  CHECK(ran_at->load() == at.ps);
  p.r.sys->request_pause();
  CHECK(bounded_get(p.pending).reason == core::pause_reason::requested);
}

TEST_CASE("an unstamped command to a paused sleeper lands at the start of the paused window")
{
  paced_rig  p{20 * us_ps, true, false};
  auto const barrier = paused_sleeper(p);
  CHECK(clock_in(p, 1) == barrier - p.q);
}

TEST_CASE("a load sets the pause floor from the loaded pending barrier")
{
  paced_rig              p{20 * us_ps, true, false};
  auto const             first = paused_sleeper(p);
  std::vector<std::byte> state;
  {
    auto const held = p.r.sys->lock();
    for(std::size_t index = 0; index < 2; ++index)
    {
      p.r.sys->withdraw(held, index);
    }
    p.r.sys->save(held, state);
  }
  for(std::size_t index = 0; index < 2; ++index)
  {
    p.goals.push_back(p.r.goal(index, {.until = popcorn::address{0x0800'0001}, .open = true}));
  }
  auto const second = paused_sleeper(p);
  REQUIRE(second > first);
  {
    auto const held = p.r.sys->lock();
    for(std::size_t index = 0; index < 2; ++index)
    {
      p.r.sys->withdraw(held, index);
    }
    p.r.sys->load(held, state);
  }
  CHECK(clock_in(p, 1) == first - p.q);
}

TEST_CASE("a reset of a paused sleeper drops its pause floor")
{
  paced_rig p{20 * us_ps, true, false};
  std::ignore = paused_sleeper(p);
  {
    auto const held = p.r.sys->lock();
    p.r.sys->reset(held, 1, popcorn::reset_kind::software);
  }
  auto const before = core::access(*p.r.members[1].on, 0, [](core::machine& m) {
    return static_cast<std::int64_t>(m.virtual_clock().time().ps);
  });
  CHECK(clock_in(p, 1) == before);
}

TEST_CASE("a finished system leaves no pause floor on its members")
{
  paced_rig p{20 * us_ps, true, false};
  std::ignore       = paused_sleeper(p);
  auto const before = core::access(*p.r.members[1].on, 0, [](core::machine& m) {
    return static_cast<std::int64_t>(m.virtual_clock().time().ps);
  });
  {
    auto const held = p.r.sys->lock();
    for(std::size_t index = 0; index < 2; ++index)
    {
      p.r.sys->withdraw(held, index);
    }
    p.r.sys->finish(held);
  }
  CHECK(clock_in(p, 1) == before);
}

TEST_CASE("a system closed after an error pause leaves no pause floor on its members")
{
  paced_rig p{20 * us_ps, true, false};
  p.resume({}, false);
  REQUIRE(settles([&] { return p.barrier.load() >= 2 * ms_ps; }));
  p.jammed.store(true);
  REQUIRE(bounded_get(p.pending).reason == core::pause_reason::error);
  p.jammed.store(false);
  p.r.sys->close();
  auto const before = core::access(*p.r.members[1].on, 0, [](core::machine& m) {
    return static_cast<std::int64_t>(m.virtual_clock().time().ps);
  });
  {
    auto const held = p.r.members[1].on->lock();
    CHECK_NOTHROW(
        std::ignore = p.r.members[1].on->post(
            held, 0, [](core::machine&) {}, vtime{static_cast<std::uint64_t>(before)}));
  }
  CHECK(clock_in(p, 1) == before);
}

TEST_CASE("a system closed during a flight leaves no pause floor from its last pause")
{
  paced_rig p{20 * us_ps, true, false};
  std::ignore     = paused_sleeper(p);
  auto const past = p.barrier.load() + ms_ps;
  p.resume({}, false);
  REQUIRE(settles([&] { return p.barrier.load() >= past; }));
  p.r.sys->close();
  CHECK(bounded_get(p.pending).reason == core::pause_reason::closed);
  auto const before = core::access(*p.r.members[1].on, 0, [](core::machine& m) {
    return static_cast<std::int64_t>(m.virtual_clock().time().ps);
  });
  {
    auto const held = p.r.members[1].on->lock();
    CHECK_NOTHROW(
        std::ignore = p.r.members[1].on->post(
            held, 0, [](core::machine&) {}, vtime{static_cast<std::uint64_t>(before)}));
  }
}

TEST_CASE("a reset of a paused sleeper is dated at the start of the paused window")
{
  paced_rig  p{20 * us_ps, true, false};
  auto const barrier = paused_sleeper(p);
  {
    auto const held = p.r.sys->lock();
    p.r.sys->reset(held, 1, popcorn::reset_kind::software);
  }
  CHECK(p.time_of(1) == barrier - p.q);
}

TEST_CASE("a command and a watched byte reach a halted member with nothing due within a window")
{
  for(auto const pipe : {false, true})
  {
    CAPTURE(pipe);
    paced_rig p{20 * us_ps, true, false};
    {
      auto const held = p.r.sys->lock();
      p.r.sys->withdraw(held, 1);
    }
    p.poked.store(1);
    auto const id = p.r.members[1].on->watch(0, p.input[0], [] { return false; });
    p.pokes.store(pipe);
    p.resume({}, false);
    REQUIRE(settles([&] { return p.barrier.load() >= 2 * ms_ps; }));
    auto const written_at = p.barrier.load();
    if(pipe)
    {
      char const byte = 'x';
      REQUIRE(::write(p.input[1], &byte, 1) == 1);
      REQUIRE(settles([&] { return p.pumped.load() == 1; }));
    }
    else
    {
      core::host_future<vtime> posted;
      {
        auto const held = p.r.members[1].on->lock();
        posted          = p.r.members[1].on->post(held, 0, [&p](core::machine& m) {
          std::ignore = p.modules[1]->attached_events().schedule(
              icount{m.virtual_clock().now().value + 1}, input_kind, 0);
        });
      }
      REQUIRE(posted.wait_for(std::chrono::seconds{5}));
    }
    REQUIRE(settles([&] { return p.modules[1]->inputs.load() == 1; }));
    p.r.members[1].on->unwatch(id);
    p.r.sys->request_pause();
    REQUIRE(bounded_get(p.pending).reason == core::pause_reason::requested);
    auto const& module = *p.modules[1];
    auto const  taken  = std::ranges::find(
        module.event_log, input_kind, &popcorn::testing::test_arch::logged_event::kind);
    REQUIRE(taken != module.event_log.end());
    auto const at = static_cast<std::int64_t>(
        module.event_times[static_cast<std::size_t>(taken - module.event_log.begin())].ps);
    CHECK(at >= written_at);
  }
}

TEST_CASE("a close while a member serves mail at its park leaves it no pause floor")
{
  auto const hold    = std::make_shared<std::atomic<bool>>(false);
  auto const holding = std::make_shared<std::atomic<bool>>(false);
  auto const go      = std::make_shared<std::atomic<bool>>(false);
  auto const entered = std::make_shared<std::atomic<bool>>(false);
  auto const latch   = std::make_shared<std::atomic<bool>>(false);
  rig        r{.members = sleeper_and_runner(), .arrival = [hold, holding, go](std::size_t index) {
          if(index != 1 or not hold->exchange(false))
          {
            return;
          }
          holding->store(true);
          go->wait(false);
               }};
  r.build(variants()[0]);
  gate_release const             release_go{go};
  gate_release const             release_latch{latch};
  core::host_future<core::pause> pending;
  {
    auto const held = r.sys->lock();
    pending         = r.sys->resume(held, core::sys_time{10'000 * ms_ps});
  }
  hold->store(true);
  REQUIRE(settles([&] { return holding->load(); }));
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  r.sys->request_pause();
  core::host_future<vtime> posted;
  {
    auto const held = r.members[0].on->lock();
    posted          = r.members[0].on->post(held, 0, [entered, latch](core::machine&) {
      entered->store(true);
      latch->wait(false);
    });
  }
  release_go.open();
  REQUIRE(settles([&] { return entered->load(); }));
  r.sys->close();
  release_latch.open();
  std::ignore     = bounded_get(posted);
  std::ignore     = bounded_get(pending);
  auto const held = r.members[0].on->lock();
  CHECK_FALSE(r.members[0].on->pause_floor(held, 0).has_value());
}

namespace
{
class resetting_model final : public popcorn::testing::inert_model
{
public:
  explicit resetting_model(popcorn::periph::model_context& ctx) noexcept : context_{ctx}
  {}

  void arm(std::uint64_t after)
  {
    std::ignore = context_.events.schedule(icount{context_.clock.now().value + after}, 0, 0);
  }

  void on_event(std::uint32_t, std::uint64_t) override
  {
    context_.services.request_reset(popcorn::reset_kind::software);
  }

private:
  popcorn::periph::model_context& context_;
};

auto sleeper_reset_after(
    std::uint64_t                      after,
    std::shared_ptr<std::atomic<bool>> throw_after_reset = {}) -> core::member_ref
{
  core::machine_options options;
  options.models.emplace(
      "UNMODELLED",
      [](popcorn::periph::model_context& ctx,
         popcorn::peripheral_desc const&) -> std::shared_ptr<popcorn::periph::model> {
        return std::make_shared<resetting_model>(ctx);
      });
  popcorn::testing::machine_fixture<> f{m33(), "idle", std::move(options)};
  f.set("pc", sym("idle", "idle_forever"));
  f.set("r0", 0);
  dynamic_cast<resetting_model&>(*f.target->model("UNMODELLED")).arm(after);
  std::vector<std::unique_ptr<core::machine>> machines;
  machines.push_back(std::move(f.target));
  auto const       self = std::make_shared<std::atomic<core::host*>>(nullptr);
  core::host_hooks hooks;
  if(throw_after_reset)
  {
    hooks.boundary = [self, throw_after_reset](core::member_id who) {
      if(throw_after_reset->load() and self->load()->member_inline(who).resets() != 0)
      {
        throw test_failure("boundary hook");
      }
    };
  }
  auto made =
      std::make_shared<core::host>(std::move(machines), core::slice_bounds{}, std::move(hooks));
  self->store(made.get());
  return {.on = std::move(made), .name = "resetting"};
}

auto executed_by(rig const& r, std::size_t member) -> std::uint64_t
{
  auto const held = r.sys->lock();
  return r.sys->executed_of(held, member).value;
}

void rethrow_pause_error(core::pause const& paused)
{
  if(paused.error)
  {
    try
    {
      std::rethrow_exception(paused.error);
    }
    catch(std::exception const& error)
    {
      FAIL(std::string{error.what()});
    }
  }
}
}

TEST_CASE("a sleeping member's goal until the reset handler stops at a reset taken in its sleep")
{
  auto const                               reset_handler = sym("idle", "Reset_Handler");
  std::optional<std::vector<std::int64_t>> reference;
  for(auto const& how : {variants()[0], variants()[1], variants()[3]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {sleeper_reset_after(4000), sleeper_with_event(9000)}
    };
    r.build(how);
    auto first = r.goal(0, {.until_time = core::sys_time{100 * us_ps}});
    auto other = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
    REQUIRE(r.run({}).reason == core::pause_reason::delivered);
    REQUIRE(first.done());
    REQUIRE(first.get().stopped.reason == stop_reason::time);
    auto const before  = executed_by(r, 0);
    auto       arrival = r.goal(0, {.until = reset_handler});
    auto const paused  = r.run(10 * ms_ps);
    rethrow_pause_error(paused);
    REQUIRE(paused.reason == core::pause_reason::delivered);
    REQUIRE(arrival.done());
    auto const reached = arrival.get();
    CHECK(reached.stopped.reason == stop_reason::address);
    CHECK(reached.stopped.where.pc == reset_handler);
    CHECK(executed_by(r, 0) == before);
    std::vector<std::int64_t> seen{reached.at.ps, r.now_of(0)};
    auto                      again = r.goal(0, {.until = reset_handler});
    auto const                later = r.run(reached.at.ps + 1 * ms_ps);
    rethrow_pause_error(later);
    REQUIRE(again.done());
    auto const second = again.get();
    CHECK_FALSE(
        (second.stopped.reason == stop_reason::address
         and second.stopped.where.pc == reset_handler));
    CHECK(executed_by(r, 0) > before);
    if(reference)
    {
      CHECK(seen == *reference);
    }
    else
    {
      reference = seen;
    }
  }
}

TEST_CASE("a System slice that fails before it runs leaves no arrival counts to a later run")
{
  auto const throws = std::make_shared<std::atomic<bool>>(false);
  auto       made   = [&throws] {
    popcorn::testing::machine_fixture<> f{m33(), "alu", core::machine_options{}};
    f.set("pc", sym("alu", "alu_entry"));
    f.set("r0", 1'000'000);
    std::vector<std::unique_ptr<core::machine>> machines;
    machines.push_back(std::move(f.target));
    core::host_hooks hooks{.boundary = [throws](core::member_id) {
      if(throws->load())
      {
        throw test_failure("boundary hook");
      }
    }};
    return core::member_ref{
        .on = std::make_shared<core::host>(
            std::move(machines), core::slice_bounds{}, std::move(hooks)),
        .name = "throwing"};
  }();
  rig r{
      .members = {std::move(made), sleeper_with_event(9000)}
  };
  r.build(variants()[0]);
  auto const done_at = sym("alu", "alu_done");
  auto       first   = r.goal(0, {.until_time = core::sys_time{100 * us_ps}});
  auto       other   = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
  REQUIRE(r.run({}).reason == core::pause_reason::delivered);
  REQUIRE(first.done());
  throws->store(true);
  auto       never  = r.goal(0, {.until = done_at});
  auto const paused = r.run(10 * ms_ps);
  REQUIRE(paused.reason == core::pause_reason::error);
  CHECK_THROWS_AS(std::rethrow_exception(paused.error), test_failure);
  throws->store(false);
  auto const reset_handler = sym("alu", "Reset_Handler");
  auto const result        = core::access(*r.members[0].on, 0, [&](core::machine& m) {
    m.reset(popcorn::reset_kind::software);
    REQUIRE(m.regs().read(*m.regs().find("pc")) == reset_handler);
    return m.run_slice(
        {.max_instructions = icount{100},
         .wall_budget      = std::chrono::seconds{10},
         .until            = reset_handler,
         .leave_until      = true});
  });
  CHECK(result.executed.value > 0);
}

TEST_CASE("a member's goal until the instruction after its wfi stops at the wake, not at the sleep")
{
  auto const after_wfi = [] {
    popcorn::testing::machine_fixture<> scan{m33(), "idle", core::machine_options{}};
    auto const                          from = sym("idle", "idle_entry");
    std::optional<popcorn::address>     found;
    for(popcorn::address at = from; at < from + 2 * 64 and not found; at += 2)
    {
      if(scan.target->mem().read(at, 2) == 0xbf30)
      {
        found = at;
      }
    }
    REQUIRE(found.has_value());
    return *found + 2;
  }();
  std::optional<std::vector<std::int64_t>> reference;
  for(auto const& how : {variants()[0], variants()[1], variants()[3]})
  {
    CAPTURE(how.name);
    rig r{
        .members = {member("idle", "idle_entry"), sleeper_with_event(9000)}
    };
    r.build(how);
    auto       other   = r.goal(1, {.until = popcorn::address{0x0800'0001}, .open = true});
    auto       arrival = r.goal(0, {.until = after_wfi});
    auto const paused  = r.run(10 * ms_ps);
    rethrow_pause_error(paused);
    REQUIRE(paused.reason == core::pause_reason::delivered);
    REQUIRE(arrival.done());
    auto const reached = arrival.get();
    CHECK(reached.stopped.reason == stop_reason::address);
    CHECK(reached.stopped.where.pc == after_wfi);
    CHECK(reached.at.ps >= 4000 * 250'000);
    std::vector<std::int64_t> seen{reached.at.ps, r.now_of(0)};
    if(reference)
    {
      CHECK(seen == *reference);
    }
    else
    {
      reference = seen;
    }
  }
}
