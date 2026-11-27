#include <popcorn/core/host.hpp>
#include <popcorn/core/machine.hpp>

#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "pty.hpp"

#include <doctest/doctest.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace
{
namespace core = popcorn::core;
namespace pty  = popcorn::bind::detail;
using namespace std::chrono_literals;

struct counting_link final : pty::pty_link
{
  std::atomic<std::uint64_t>* received;

  explicit counting_link(std::atomic<std::uint64_t>& count) : received{&count}
  {}

  void send(std::span<std::uint8_t const> bytes) override
  {
    *received += bytes.size();
  }

  void drain(std::vector<std::uint8_t>& out) override
  {
    out.push_back('y');
  }
};

auto idle_forever() -> std::unique_ptr<core::machine>
{
  popcorn::testing::machine_fixture<> f{popcorn::testing::m33(), "idle", core::machine_options{}};
  REQUIRE(f.run_to_stop().reason == popcorn::stop_reason::user);
  f.set("pc", popcorn::testing::sym("idle", "idle_forever"));
  return std::move(f.target);
}

auto settles(std::function_ref<bool()> reached) -> bool
{
  auto const until = std::chrono::steady_clock::now() + 5s;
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
}

TEST_CASE("bridges opened and closed while a free run pumps them deliver their input")
{
  auto                                        ptys = std::make_shared<pty::pty_bridges>();
  std::atomic<std::uint64_t>                  received{0};
  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(idle_forever());
  core::host on{std::move(members), {}, {.boundary = [weak = std::weak_ptr{ptys}](core::member_id) {
                  if(auto const alive = weak.lock())
                  {
                    std::ignore = pty::pump_all(*alive);
                  }
                }}};
  {
    auto held = on.lock();
    on.start(held, 0);
  }
  for(int round = 0; round < 50; ++round)
  {
    auto bridge =
        std::make_shared<pty::pty_bridge>("USART1", std::make_unique<counting_link>(received));
    {
      std::unique_lock lock{ptys->mutex};
      pty::add_bridge(*ptys, lock, bridge);
    }
    auto const watched = on.watch(0, bridge->master(), [wants = bridge->wants_write_flag()] {
      return wants->load(std::memory_order_relaxed);
    });
    auto const client  = ::open(bridge->path().c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
    REQUIRE(client >= 0);
    auto const before = received.load();
    REQUIRE(::write(client, "x", 1) == 1);
    CHECK(settles([&] { return received.load() > before; }));
    ::close(client);
    on.unwatch(watched);
    std::shared_ptr<pty::pty_bridge> closing;
    {
      std::unique_lock lock{ptys->mutex};
      closing = pty::remove_bridge(*ptys, lock, bridge.get());
    }
    CHECK(closing == bridge);
  }
  CHECK_FALSE(on.halt(0).has_value());
}

namespace
{
struct flooding_link final : pty::pty_link
{
  int drains = 0;

  void send(std::span<std::uint8_t const>) override
  {}

  void drain(std::vector<std::uint8_t>& out) override
  {
    if(++drains == 2)
    {
      out.resize(out.size() + (128 * 1024), 'z');
    }
  }
};

struct refused : std::runtime_error
{
  using std::runtime_error::runtime_error;
};
}

TEST_CASE("a log sink throwing on the overflow warning ends the free run or fails the goal")
{
  for(auto const goal : {false, true})
  {
    CAPTURE(goal);
    auto ptys   = std::make_shared<pty::pty_bridges>();
    auto bridge = std::make_shared<pty::pty_bridge>("USART1", std::make_unique<flooding_link>());
    {
      std::unique_lock lock{ptys->mutex};
      pty::add_bridge(*ptys, lock, bridge);
    }
    auto                     engine = idle_forever();
    std::vector<std::string> logged;
    auto const               sink = engine->add_log_sink([&logged](core::log_record const& record) {
      logged.push_back(record.peripheral + "|" + record.message);
      throw refused{"sink refused"};
    });
    auto&                    target = *engine;
    std::vector<std::unique_ptr<core::machine>> members;
    members.push_back(std::move(engine));
    core::host on{std::move(members), {}, {.boundary = [&ptys, &target](core::member_id) {
                    pty::pump_and_log(*ptys, target);
                  }}};
    if(goal)
    {
      auto held    = on.lock();
      auto running = on.run(held, 0, {.until_time = popcorn::vtime{1'000'000'000}});
      held.unlock();
      CHECK_THROWS_AS(running.get(), refused);
    }
    else
    {
      {
        auto held = on.lock();
        on.start(held, 0);
      }
      REQUIRE(settles([&] { return on.state(0) == core::host_state::parked; }));
      auto const end = on.halt(0);
      REQUIRE(end.has_value());
      CHECK_THROWS_AS(std::rethrow_exception(std::get<std::exception_ptr>(*end)), refused);
    }
    REQUIRE(logged.size() == 1);
    CHECK(logged.front().starts_with("USART1|USART1: no host tool reads " + bridge->path()));
  }
}

TEST_CASE("a failed poll logs one warning per watched member and still wakes it")
{
  std::array<int, 2> first{};
  std::array<int, 2> second{};
  REQUIRE(::pipe2(first.data(), O_CLOEXEC) == 0);
  REQUIRE(::pipe2(second.data(), O_CLOEXEC) == 0);
  std::mutex                 logging;
  std::vector<std::string>   logged;
  std::atomic<std::uint64_t> boundaries{0};
  auto                       engine = idle_forever();
  auto const                 sink   = engine->add_log_sink([&](core::log_record const& record) {
    std::scoped_lock const lock{logging};
    logged.push_back(record.message);
  });
  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(std::move(engine));
  core::host on{
      std::move(members), {}, {.boundary = [&boundaries](core::member_id) { ++boundaries; }}};
  {
    auto held = on.lock();
    on.start(held, 0);
  }
  REQUIRE(settles([&] { return on.state(0) == core::host_state::idle_wait; }));
  rlimit saved{};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved) == 0);
  rlimit lowered   = saved;
  lowered.rlim_cur = 2;
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &lowered) == 0);
  auto const one         = on.watch(0, first[0], [] { return false; });
  auto const two         = on.watch(0, second[0], [] { return false; });
  auto const logged_once = settles([&] {
    std::scoped_lock const lock{logging};
    return not logged.empty();
  });
  auto const before      = boundaries.load();
  REQUIRE(::write(first[1], "x", 1) == 1);
  auto const woken = settles([&] { return boundaries.load() > before + 2; });
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &saved) == 0);
  CHECK(logged_once);
  CHECK(woken);
  {
    std::scoped_lock const lock{logging};
    REQUIRE(logged.size() == 1);
    CHECK(logged.front() == "poll failed with EINVAL, pty input may be late by up to 10 ms");
  }
  on.unwatch(one);
  on.unwatch(two);
  std::ignore = on.halt(0);
  for(auto const fd : {first[0], first[1], second[0], second[1]})
  {
    ::close(fd);
  }
}

namespace
{
struct session_counting_link final : pty::pty_link
{
  std::atomic<int>* opened;
  std::atomic<int>* closed;

  session_counting_link(std::atomic<int>& opens, std::atomic<int>& closes)
      : opened{&opens}, closed{&closes}
  {}

  void send(std::span<std::uint8_t const>) override
  {}

  void drain(std::vector<std::uint8_t>&) override
  {}

  [[nodiscard]] auto wants_sessions() const -> bool override
  {
    return true;
  }

  void host_opened() override
  {
    ++*opened;
  }

  void host_closed() override
  {
    ++*closed;
  }
};
}

TEST_CASE("a tool's open and close wake a member sleeping idle through the watcher's eventfd")
{
  auto             ptys = std::make_shared<pty::pty_bridges>();
  std::atomic<int> opened{0};
  std::atomic<int> closed{0};
  auto             bridge = std::make_shared<pty::pty_bridge>(
      "OTG_FS", std::make_unique<session_counting_link>(opened, closed));
  REQUIRE(bridge->watching());
  REQUIRE(bridge->clients_watch() >= 0);
  CHECK(
      std::filesystem::read_symlink(std::format("/proc/self/fd/{}", bridge->clients_watch()))
      == "anon_inode:[eventfd]");
  {
    std::unique_lock lock{ptys->mutex};
    pty::add_bridge(*ptys, lock, bridge);
  }
  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(idle_forever());
  core::host on{std::move(members), {}, {.boundary = [weak = std::weak_ptr{ptys}](core::member_id) {
                  if(auto const alive = weak.lock())
                  {
                    std::ignore = pty::pump_all(*alive);
                  }
                }}};
  auto const watched = on.watch(0, bridge->clients_watch(), [] { return false; });
  {
    auto held = on.lock();
    on.start(held, 0);
  }
  REQUIRE(settles([&] { return on.state(0) == core::host_state::idle_wait; }));

  auto const client = ::open(bridge->path().c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  REQUIRE(client >= 0);
  CHECK(settles([&] { return opened.load() == 1; }));
  ::close(client);
  CHECK(settles([&] { return closed.load() == 1; }));

  on.unwatch(watched);
  std::ignore = on.halt(0);
  std::unique_lock lock{ptys->mutex};
  std::ignore = pty::remove_bridge(*ptys, lock, bridge.get());
}

TEST_CASE("pty input wakes a paced member waiting for the wall clock up to the wall position")
{
  constexpr std::uint64_t    half_slice_ps = 5'000'000'000;
  constexpr std::uint64_t    period_ps     = 250'000;
  auto                       ptys          = std::make_shared<pty::pty_bridges>();
  std::atomic<std::uint64_t> received{0};
  auto                       bridge =
      std::make_shared<pty::pty_bridge>("USART1", std::make_unique<counting_link>(received));
  {
    std::unique_lock lock{ptys->mutex};
    pty::add_bridge(*ptys, lock, bridge);
  }
  std::atomic<std::int64_t>                   wall_ns{1'000'000'000'000};
  std::atomic<int>                            pumped{0};
  auto                                        engine = idle_forever();
  auto const                                  start  = engine->virtual_clock().board_time();
  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(std::move(engine));
  core::host on{
      std::move(members),
      {},
      {.boundary =
           [weak = std::weak_ptr{ptys}, &pumped](core::member_id) {
             if(auto const alive = weak.lock())
             {
               std::ignore = pty::pump_all(*alive);
             }
             ++pumped;
           }, .wall_now =
           [&wall_ns] {
             return std::chrono::steady_clock::time_point{std::chrono::nanoseconds{wall_ns.load()}};
           }}
  };
  auto const watched = on.watch(0, bridge->master(), [wants = bridge->wants_write_flag()] {
    return wants->load(std::memory_order_relaxed);
  });
  {
    auto held = on.lock();
    on.start(held, 0, core::pacing{});
  }
  REQUIRE(
      settles([&] { return on.state(0) == core::host_state::pace_wait and pumped.load() == 1; }));
  wall_ns.fetch_add(5'000'000);
  auto const client = ::open(bridge->path().c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  REQUIRE(client >= 0);
  REQUIRE(::write(client, "x", 1) == 1);
  CHECK(settles([&] { return received.load() > 0; }));
  REQUIRE(settles([&] { return on.state(0) == core::host_state::pace_wait; }));
  popcorn::vtime reached{};
  {
    auto held   = on.lock();
    auto posted = on.post(
        held, 0, [&reached](core::machine& m) { reached = m.virtual_clock().board_time(); });
    held.unlock();
    std::ignore = posted.get();
  }
  CHECK(reached.ps >= start.ps + half_slice_ps);
  CHECK(reached.ps <= start.ps + half_slice_ps + period_ps);
  REQUIRE(::write(client, "z", 1) == 1);
  CHECK(settles([&] { return received.load() == 2; }));
  CHECK(settles([&] { return on.state(0) == core::host_state::pace_wait; }));
  ::close(client);
  on.unwatch(watched);
  std::ignore = on.halt(0);
  std::unique_lock lock{ptys->mutex};
  std::ignore = pty::remove_bridge(*ptys, lock, bridge.get());
}

TEST_CASE("pump_all lands before it delivers a bridge's input")
{
  pty::pty_bridges           ptys;
  std::atomic<std::uint64_t> received{0};
  auto                       bridge =
      std::make_shared<pty::pty_bridge>("USART1", std::make_unique<counting_link>(received));
  {
    std::unique_lock lock{ptys.mutex};
    pty::add_bridge(ptys, lock, bridge);
  }
  auto                         landed = 0;
  std::optional<std::uint64_t> before_landing;
  auto const                   landing = [&] {
    ++landed;
    if(not before_landing)
    {
      before_landing = received.load();
    }
  };
  auto const client = ::open(bridge->path().c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  REQUIRE(client >= 0);
  REQUIRE(::write(client, "x", 1) == 1);
  CHECK(settles([&] {
    std::ignore = pty::pump_all(ptys, landing);
    return received.load() > 0;
  }));
  CHECK(landed >= 1);
  CHECK(before_landing == std::uint64_t{0});
  ::close(client);
  std::unique_lock lock{ptys.mutex};
  CHECK(pty::remove_bridge(ptys, lock, bridge.get()) == bridge);
}

namespace
{
class floor_driver final : public core::member_driver
{
public:
  floor_driver(popcorn::vtime floor, popcorn::vtime until, std::atomic<bool> const& done)
      : floor_{floor}, until_{until}, done_{done}
  {}

  auto plan(core::machine&, earliest_stamp) -> std::optional<core::slice_request> override
  {
    if(done_.load() or aborted_.load() or std::chrono::steady_clock::now() > deadline_)
    {
      return std::nullopt;
    }
    return core::slice_request{
        .wall_budget    = std::chrono::seconds{60},
        .until_time     = until_,
        .internal_stop  = true,
        .stop_quiescent = true};
  }

  void ran(core::machine&, core::slice_result const&) override
  {}

  void failed(core::machine&, std::exception_ptr) noexcept override
  {
    failures.fetch_add(1);
  }

  void abort() noexcept override
  {
    aborted_.store(true);
  }

  [[nodiscard]] auto input_floor() const -> std::optional<popcorn::vtime> override
  {
    return floor_;
  }

  std::atomic<int> failures{0};

private:
  popcorn::vtime                        floor_;
  popcorn::vtime                        until_;
  std::atomic<bool> const&              done_;
  std::atomic<bool>                     aborted_{false};
  std::chrono::steady_clock::time_point deadline_ = std::chrono::steady_clock::now() + 5s;
};

struct clocked_link final : pty::pty_link
{
  core::machine*                 engine;
  std::optional<popcorn::vtime>* at;
  std::atomic<bool>*             done;

  clocked_link(core::machine& on, std::optional<popcorn::vtime>& seen, std::atomic<bool>& got)
      : engine{&on}, at{&seen}, done{&got}
  {}

  void send(std::span<std::uint8_t const>) override
  {
    if(not *at)
    {
      *at = engine->virtual_clock().time();
      done->store(true);
    }
  }

  void drain(std::vector<std::uint8_t>&) override
  {}
};
}

TEST_CASE("pump_and_log lands a sleeping member at its driver's floor before the bytes")
{
  auto                          member = idle_forever();
  auto&                         engine = *member;
  auto const                    start  = engine.virtual_clock().time();
  auto const                    floor  = popcorn::vtime{start.ps + 1'000'000'000};
  auto const                    ptys   = std::make_shared<pty::pty_bridges>();
  std::optional<popcorn::vtime> at;
  std::atomic<bool>             got{false};
  auto const                    bridge =
      std::make_shared<pty::pty_bridge>("USART1", std::make_unique<clocked_link>(engine, at, got));
  {
    std::unique_lock lock{ptys->mutex};
    pty::add_bridge(*ptys, lock, bridge);
  }
  auto const client = ::open(bridge->path().c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
  REQUIRE(client >= 0);
  REQUIRE(::write(client, "x", 1) == 1);
  std::vector<std::unique_ptr<core::machine>> members;
  members.push_back(std::move(member));
  core::host on{
      std::move(members), {}, {.boundary = [weak = std::weak_ptr{ptys}, &engine](core::member_id) {
        if(auto const alive = weak.lock())
        {
          pty::pump_and_log(*alive, engine);
        }
      }}};
  auto const driver =
      std::make_shared<floor_driver>(floor, popcorn::vtime{start.ps + 10'000'000'000}, got);
  core::host_future<core::goal_result> goal;
  {
    auto held = on.lock();
    goal      = on.run(held, 0, core::run_goal{.driver = driver});
  }
  CHECK(goal.get().yielded);
  REQUIRE(at);
  CHECK(*at == floor);
  CHECK(driver->failures.load() == 0);
  ::close(client);
  std::unique_lock lock{ptys->mutex};
  CHECK(pty::remove_bridge(*ptys, lock, bridge.get()) == bridge);
}
