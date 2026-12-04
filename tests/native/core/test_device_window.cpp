#include <popcorn/core/errors.hpp>
#include <popcorn/core/host.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/core/window.hpp>
#include <popcorn/image/image.hpp>
#include <popcorn/periph/model.hpp>

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "window_model.hpp"

#include <doctest/doctest.h>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::testing::declaring;
using popcorn::testing::m33;
using popcorn::testing::window_declarer;

constexpr popcorn::address base = 0x6000'0000;

auto request(std::string name, popcorn::address start = base, std::uint32_t size = 0x1'0000)
    -> core::window_request
{
  return {.name = std::move(name), .start = start, .size = size};
}

auto build(core::machine_options options) -> std::unique_ptr<core::machine>
{
  return std::make_unique<core::machine>(
      m33(), popcorn::testing::test_arch_factory(), std::move(options));
}

auto build_declaring(
    std::vector<core::window_request> requests,
    window_declarer**                 made    = nullptr,
    core::machine_options             options = {}) -> std::unique_ptr<core::machine>
{
  options.models.emplace("TESTDEV", declaring(std::move(requests), made));
  return build(std::move(options));
}

auto refused_key(core::window_request const& declared, core::machine_options options = {})
    -> std::string
{
  try
  {
    [[maybe_unused]] auto const target = build_declaring({declared}, nullptr, std::move(options));
  }
  catch(popcorn::config_error const& error)
  {
    return error.key();
  }
  return {};
}

auto accepted(std::vector<core::window_request> requests, core::machine_options options = {})
    -> bool
{
  try
  {
    [[maybe_unused]] auto const target =
        build_declaring(std::move(requests), nullptr, std::move(options));
  }
  catch(popcorn::config_error const&)
  {
    return false;
  }
  return true;
}

auto refused_expected(core::window_request const& declared, core::machine_options options = {})
    -> std::string
{
  try
  {
    [[maybe_unused]] auto const target = build_declaring({declared}, nullptr, std::move(options));
  }
  catch(popcorn::config_error const& error)
  {
    return error.expected();
  }
  return {};
}
}

TEST_CASE("popcorn declares a window at attach, closed, with zero host bytes")
{
  window_declarer* made = nullptr;
  auto const target     = build_declaring({request("W0"), request("W1", base + 0x10'0000)}, &made);
  REQUIRE(made != nullptr);
  REQUIRE(made->windows.size() == 2);
  auto& window = *made->windows[0];
  CHECK(window.name() == "W0");
  CHECK(window.range() == popcorn::address_range{.name = "W0", .start = base, .size = 0x1'0000});
  CHECK(window.bytes().size() == 0x1'0000);
  CHECK(reinterpret_cast<std::uintptr_t>(window.bytes().data()) % 4096 == 0);
  CHECK(window.bytes().front() == std::byte{0});
  CHECK(window.bytes().back() == std::byte{0});
  CHECK(window.state().mode == core::window_mode::closed);
  CHECK(made->windows[1]->range().start == base + 0x10'0000);
}

TEST_CASE("popcorn lists windows in declaration order with the controller and the declaration")
{
  window_declarer* made   = nullptr;
  auto             target = build_declaring(
      {
          {.name   = "A",
           .start  = base,
           .size   = 0x1000,
           .store  = core::window_store::routed,
           .secure = true},
          request("B", base + 0x10'0000)
  },
      &made);
  auto const infos = made->context->windows();
  REQUIRE(infos.size() == 2);
  CHECK(infos[0].name == "A");
  CHECK(infos[0].controller == "TESTDEV");
  CHECK(infos[0].secure);
  CHECK(infos[0].store == core::window_store::routed);
  CHECK(infos[1].name == "B");
  CHECK_FALSE(infos[1].secure);
  auto& run = core::machine_internals::run(*target);
  CHECK(run.window_blocks[0]->region->controller == made);
}

TEST_CASE("popcorn lets the unfiltered host view read a declared window in any state")
{
  auto const target = build_declaring({request("W0")});
  CHECK(target->mem().read(base, 4).has_value());
}

TEST_CASE("popcorn refuses a window the engine page or the shape does not allow")
{
  CHECK(refused_key(request("W0", base, 0)) == "windows[W0]");
  CHECK(refused_key(request("W1", base + 4, 0x1000)) == "windows[W1]");
  CHECK(refused_key(request("W2", base, 0x1004)) == "windows[W2]");
  CHECK(refused_key(request("W3", 0xffff'f000, 0x2000)) == "windows[W3]");
  CHECK(refused_key({.name = "", .start = base, .size = 0x1000}) == "windows[]");
  CHECK(
      refused_key({.name = "W4", .start = base, .size = 0x1000, .derived = true, .retain = true})
      == "windows[W4]");
}

TEST_CASE("popcorn refuses a window named like a region, a peripheral or a hidden model")
{
  CHECK(refused_key(request("SRAM")) == "windows[SRAM]");
  CHECK(refused_key(request("TESTDEV")) == "windows[TESTDEV]");
  core::machine_options options;
  options.hidden_models.emplace(
      "HIDDEN",
      [](popcorn::periph::model_context&, popcorn::peripheral_desc const&)
          -> std::shared_ptr<popcorn::periph::model> { return nullptr; });
  CHECK(refused_key(request("HIDDEN"), std::move(options)) == "windows[HIDDEN]");
  core::machine_options scratch;
  scratch.scratch = popcorn::address_range{.name = "SCR", .start = 0x7000'0000, .size = 0x1000};
  CHECK(refused_key(request("SCR"), std::move(scratch)) == "windows[SCR]");
}

TEST_CASE("popcorn refuses a second window of the same name")
{
  auto const key = [] {
    try
    {
      [[maybe_unused]] auto const target =
          build_declaring({request("W0"), request("W0", base + 0x10'0000)});
    }
    catch(popcorn::config_error const& error)
    {
      return error.key();
    }
    return std::string{};
  }();
  CHECK(key == "windows[W0]");
}

TEST_CASE("popcorn refuses a window over a region, a peripheral, the scratch region or raz_wi")
{
  CHECK(refused_expected(request("W0", 0x2000'0000, 0x1000)) == "a range outside region SRAM");
  CHECK(
      refused_expected(request("W1", 0x4001'0000, 0x1000)) == "a range outside peripheral TESTDEV");
  core::machine_options scratch;
  scratch.scratch = popcorn::address_range{.name = "SCR", .start = 0x7000'0000, .size = 0x1000};
  CHECK(
      refused_expected(request("W2", 0x7000'0000, 0x1000), std::move(scratch))
      == "a range outside the scratch region");
  core::machine_options raz;
  raz.raz_wi = {
      {.name = "RAZ", .start = 0x7100'0000, .size = 0x1000}
  };
  CHECK(
      refused_expected(request("W3", 0x7100'0000, 0x1000), std::move(raz))
      == "a range outside raz_wi[0]");
}

TEST_CASE("popcorn refuses a window over another window")
{
  auto const expected = [] {
    try
    {
      [[maybe_unused]] auto const target =
          build_declaring({request("W0"), request("W1", base + 0x8000, 0x1'0000)});
    }
    catch(popcorn::config_error const& error)
    {
      return error.expected();
    }
    return std::string{};
  }();
  CHECK(expected == "a range outside window W0");
}

TEST_CASE("popcorn refuses a declaration once the machine has attached its models")
{
  window_declarer* made   = nullptr;
  auto const       target = build_declaring({request("W0")}, &made);
  CHECK_THROWS_AS(
      [[maybe_unused]] auto& late =
          made->context->declare_window(request("LATE", base + 0x10'0000)),
      popcorn::model_error);
  CHECK(made->context->windows().size() == 1);
}

TEST_CASE("popcorn drops the windows of a factory that returns no model")
{
  core::machine_options options;
  window_declarer*      made = nullptr;
  options.models.emplace("TESTDEV", declaring({request("W0")}, &made, false));
  auto const target = build(std::move(options));
  CHECK(made == nullptr);
  auto& run = core::machine_internals::run(*target);
  CHECK(run.window_blocks.empty());
  CHECK(run.window_raz.empty());
  CHECK(run.window_infos.empty());
  CHECK_FALSE(target->mem().read(base, 4).has_value());
  core::machine_options again;
  window_declarer*      kept = nullptr;
  again.models.emplace("TESTDEV", declaring({request("W0")}, &kept));
  auto const second = build(std::move(again));
  CHECK(second->mem().read(base, 4).has_value());
}

namespace
{
class stateless_declarer final : public popcorn::testing::inert_model
{
public:
  stateless_declarer(popcorn::periph::model_context& ctx, bool declares, bool stateless)
      : stateless_{stateless}
  {
    if(declares)
    {
      ctx.declare_window(request("W0"));
    }
  }

  [[nodiscard]] auto stateless() const -> bool override
  {
    return stateless_;
  }

private:
  bool stateless_{};
};

auto stateless_key(bool declares, bool stateless) -> std::string
{
  core::machine_options options;
  options.models.emplace(
      "TESTDEV", [=](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&) {
        return std::make_shared<stateless_declarer>(ctx, declares, stateless);
      });
  try
  {
    [[maybe_unused]] auto const target = build(std::move(options));
  }
  catch(popcorn::config_error const& error)
  {
    return error.key();
  }
  return {};
}
}

TEST_CASE("popcorn refuses a window declared by a stateless model, which a restore never reloads")
{
  CHECK(stateless_key(true, true) == "windows[W0]");
  CHECK(stateless_key(true, false).empty());
  CHECK(stateless_key(false, true).empty());
}

TEST_CASE("popcorn lets a hidden model declare a window after those of the description models")
{
  core::machine_options options;
  window_declarer*      described = nullptr;
  window_declarer*      hidden    = nullptr;
  options.models.emplace("TESTDEV", declaring({request("D0")}, &described));
  options.hidden_models.emplace("HIDDEN", declaring({request("H0", base + 0x10'0000)}, &hidden));
  auto const target = build(std::move(options));
  REQUIRE(hidden != nullptr);
  auto const infos = hidden->context->windows();
  REQUIRE(infos.size() == 2);
  CHECK(infos[0].name == "D0");
  CHECK(infos[0].controller == "TESTDEV");
  CHECK(infos[1].name == "H0");
  CHECK(infos[1].controller == "HIDDEN");
}

TEST_CASE("popcorn normalizes a floating state and refuses an extent off the page or the window")
{
  window_declarer* made   = nullptr;
  auto const       target = build_declaring({request("W0")}, &made);
  auto&            window = *made->windows[0];
  window.set_state(
      {.mode = core::window_mode::floating, .read = false, .write = false, .fetch = true});
  CHECK(window.state().mode == core::window_mode::floating);
  CHECK(window.state().read);
  CHECK(window.state().write);
  CHECK_FALSE(window.state().fetch);
  window.set_state({.mode = core::window_mode::open, .read = false, .write = false});
  window.set_state({.mode = core::window_mode::floating, .read = false, .write = false});
  CHECK(window.state().read);
  CHECK(window.state().write);
  window.set_state({.mode = core::window_mode::floating});
  CHECK_FALSE(window.state().fetch);
  window.set_state({.mode = core::window_mode::open, .first = 0x1000, .size = 0x2000});
  CHECK(window.state().first == 0x1000);
  CHECK_THROWS_AS(
      window.set_state({.mode = core::window_mode::open, .first = 4}), popcorn::config_error);
  CHECK_THROWS_AS(
      window.set_state({.mode = core::window_mode::open, .first = 0, .size = 0x2'0000}),
      popcorn::config_error);
  CHECK_THROWS_AS(
      window.set_state({.mode = core::window_mode::open, .first = 0xf000, .size = 0x2000}),
      popcorn::config_error);
  CHECK(window.state().first == 0x1000);
}

TEST_CASE("popcorn gives a window a floating registration under its name and a stable id")
{
  core::machine_options options;
  options.raz_wi = {
      {.name = "RAZ", .start = 0x7100'0000, .size = 0x1000}
  };
  window_declarer* made = nullptr;
  options.models.emplace(
      "TESTDEV", declaring({request("W0"), request("W1", base + 0x10'0000)}, &made));
  auto  target = build(std::move(options));
  auto& run    = core::machine_internals::run(*target);
  REQUIRE(run.window_raz.size() == 2);
  auto const peripherals = run.windows.size();
  CHECK(run.raz_windows.size() == 1);
  CHECK(run.raz_windows[0]->id == peripherals);
  CHECK(run.window_raz[0]->id == peripherals + 1);
  CHECK(run.window_raz[1]->id == peripherals + 2);
  CHECK(run.window_raz[1]->range->name == "W1");
  target->enable_coverage({}, true);
  run.note_raz(*run.window_raz[1], 8, false, popcorn::initiator::cpu);
  run.note_raz(*run.raz_windows[0], 8, false, popcorn::initiator::cpu);
  auto const unmodelled = target->coverage().unmodelled;
  REQUIRE(unmodelled.size() == 2);
  std::vector<std::string> names;
  for(auto const& access : unmodelled)
  {
    names.push_back(access.peripheral);
  }
  CHECK(std::ranges::contains(names, std::string{"W1"}));
  CHECK(std::ranges::contains(names, std::string{"RAZ"}));
}

TEST_CASE("popcorn gives a window a floating registration with no raz_wi entry")
{
  window_declarer* made   = nullptr;
  auto             target = build_declaring({request("W0")}, &made);
  auto&            run    = core::machine_internals::run(*target);
  CHECK(run.window_raz[0]->id == run.windows.size());
  target->enable_coverage({}, true);
  run.note_raz(*run.window_raz[0], 0, true, popcorn::initiator::cpu);
  REQUIRE(target->coverage().unmodelled.size() == 1);
  CHECK(target->coverage().unmodelled[0].peripheral == "W0");
}

TEST_CASE(
    "popcorn takes a window that touches another window, a region or a peripheral and refuses one "
    "page of overlap")
{
  CHECK(accepted({request("W0"), request("W1", base + 0x1'0000)}));
  CHECK_FALSE(accepted({request("W0"), request("W1", base + 0xf000)}));
  CHECK(accepted({request("W0", base + 0x1'0000), request("W1")}));
  CHECK_FALSE(accepted({request("W0", base + 0xf000), request("W1")}));
  CHECK(accepted({request("W0", 0x1fff'f000, 0x1000)}));
  CHECK_FALSE(accepted({request("W0", 0x1fff'e000, 0x3000)}));
  CHECK(accepted({request("W0", 0x200c'0000, 0x1000)}));
  CHECK_FALSE(accepted({request("W0", 0x200b'f000, 0x2000)}));
  CHECK_FALSE(accepted({request("W0", 0x1fff'0000, 0x20'0000)}));
  CHECK(accepted({request("W0", 0x4000'f000, 0x1000)}));
  CHECK_FALSE(accepted({request("W0", 0x4000'f000, 0x2000)}));
  CHECK(accepted({request("W0", 0xffff'f000, 0x1000)}));
  CHECK_FALSE(accepted({request("W0", 0xffff'f000, 0x2000)}));
  core::machine_options scratch;
  scratch.scratch = popcorn::address_range{.name = "SCR", .start = 0x7000'0000, .size = 0x1000};
  CHECK(accepted({request("W0", 0x7000'1000, 0x1000)}, scratch));
  CHECK(accepted({request("W0", 0x6fff'f000, 0x1000)}, scratch));
  CHECK_FALSE(accepted({request("W0", 0x6fff'f000, 0x2000)}, scratch));
  core::machine_options raz;
  raz.raz_wi = {
      {.name = "RAZ", .start = 0x7100'0000, .size = 0x1000}
  };
  CHECK(accepted({request("W0", 0x7100'1000, 0x1000)}, raz));
  CHECK(accepted({request("W0", 0x7100'0000 - 0x1000, 0x1000)}, raz));
  CHECK_FALSE(accepted({request("W0", 0x7100'0000 - 0x1000, 0x2000)}, raz));
}

TEST_CASE(
    "popcorn refuses set_state from the host thread of a running machine and "
    "takes it from a handler")
{
  window_declarer* made   = nullptr;
  auto             target = build_declaring({request("W0")}, &made);
  auto&            run    = core::machine_internals::run(*target);
  auto&            window = *made->windows[0];
  run.running             = true;
  CHECK_THROWS_AS(window.set_state({.mode = core::window_mode::open}), popcorn::machine_running);
  CHECK(window.state().mode == core::window_mode::closed);
  run.in_handler = true;
  CHECK_NOTHROW(window.set_state({.mode = core::window_mode::open}));
  CHECK(window.state().mode == core::window_mode::open);
  run.in_handler = false;
  run.running    = false;
}

namespace
{
using popcorn::testing::gating;
using popcorn::testing::window_gater;

constexpr popcorn::address sram_code = 0x2000'0400;
constexpr popcorn::address data_reg  = 0x4001'0058;

struct rig
{
  window_gater*                  gater = nullptr;
  std::unique_ptr<core::machine> target;

  explicit rig(
      std::vector<core::window_request> requests,
      bool                              live          = false,
      core::machine_options             options       = {},
      bool                              with_firewall = false,
      bool                              filtering     = false)
  {
    options.models.emplace(
        "TESTDEV", gating(std::move(requests), &gater, with_firewall, filtering));
    target = build(std::move(options));
    if(live)
    {
      core::machine_internals::set_budget_off(*target, true);
    }
  }

  auto window(std::size_t index = 0) -> core::device_window&
  {
    return *gater->windows[index];
  }

  auto gate(std::size_t index = 0) -> core::window_gate&
  {
    return *core::machine_internals::run(*target).window_blocks[index]->region->gate;
  }

  void put(popcorn::address at, std::initializer_list<std::uint8_t> code)
  {
    std::vector<std::byte> bytes;
    for(auto const byte : code)
    {
      bytes.push_back(static_cast<std::byte>(byte));
    }
    REQUIRE(target->mem().write_block(at, bytes));
  }

  void put16(popcorn::address at, std::vector<std::uint16_t> const& code)
  {
    std::vector<std::byte> bytes;
    for(auto const half : code)
    {
      bytes.push_back(static_cast<std::byte>(half & 0xffu));
      bytes.push_back(static_cast<std::byte>(half >> 8));
    }
    REQUIRE(target->mem().write_block(at, bytes));
  }

  void set(std::string_view name, std::uint64_t value)
  {
    auto const registers = target->regs();
    registers.write(*registers.find(name), value);
  }

  auto reg(std::string_view name) -> std::uint64_t
  {
    auto const registers = target->regs();
    return registers.read(*registers.find(name));
  }

  auto run_from(popcorn::address at) -> popcorn::stop
  {
    set("pc", at);
    auto const slice = target->run_slice({.wall_budget = std::chrono::seconds{5}});
    if(not slice.stopped)
    {
      return {};
    }
    return *slice.stopped;
  }

  auto run_to_stop(popcorn::address at) -> popcorn::stop
  {
    set("pc", at);
    for(int slices = 0; slices < 20; ++slices)
    {
      auto const slice = target->run_slice({.wall_budget = std::chrono::seconds{5}});
      if(slice.stopped)
      {
        return *slice.stopped;
      }
    }
    return {};
  }
};

auto open_exec() -> core::window_state
{
  return {.mode = core::window_mode::open};
}

constexpr auto exec_window = [](std::string name = "W0") {
  return core::window_request{
      .name = std::move(name), .start = base, .size = 0x1'0000, .executable = true};
};
}

TEST_CASE("popcorn runs code from an open executable window and faults on it once it is closed")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put(base, {0x01, 0x20, 0x00, 0xbe});
    f.window().set_state(open_exec());
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r0") == 1);
    f.window().set_state({});
    f.set("r0", 0);
    auto const closed = f.run_from(base);
    CHECK(closed.reason == popcorn::stop_reason::fault);
    CHECK(f.reg("r0") == 0);
    f.window().set_state(open_exec());
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.gate().applied_bits == unsigned{UC_PROT_ALL});
  }
}

TEST_CASE("popcorn keeps a warm TLB honest across open and closed cycles of a window")
{
  rig f{{exec_window()}};
  f.put(sram_code, {0x08, 0x68, 0x00, 0xbe});
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  auto const data = base + 0x8000;
  for(int cycle = 0; cycle < 6; ++cycle)
  {
    CAPTURE(cycle);
    f.window().set_state(open_exec());
    f.set("r1", data);
    f.set("r0", 0);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    f.window().set_state({});
    f.set("r1", data);
    CHECK(f.run_from(sram_code).reason != popcorn::stop_reason::user);
    CHECK(f.run_from(base).reason != popcorn::stop_reason::user);
  }
}

TEST_CASE("popcorn faults a fetch from a window with fetch off, loads fine, and honours the extent")
{
  rig f{{exec_window()}};
  f.put(sram_code, {0x08, 0x68, 0x00, 0xbe});
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  f.window().set_state({.mode = core::window_mode::open, .fetch = false});
  CHECK(f.run_from(base).reason != popcorn::stop_reason::user);
  f.set("r1", base + 0x10);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  f.window().set_state({.mode = core::window_mode::open, .first = 0x1000, .size = 0x2000});
  f.set("r1", base + 0x1000);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  f.set("r1", base + 0x2ffc);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  f.set("r1", base + 0xffc);
  CHECK(f.run_from(sram_code).reason != popcorn::stop_reason::user);
  f.set("r1", base + 0x3000);
  CHECK(f.run_from(sram_code).reason != popcorn::stop_reason::user);
  f.window().set_state({.mode = core::window_mode::open, .first = 0, .size = 0x1000});
  f.set("r1", base + 0x1000);
  CHECK(f.run_from(sram_code).reason != popcorn::stop_reason::user);
}

TEST_CASE("popcorn gives an open window without the executable declaration no EXEC bit")
{
  rig f{{request("W0")}};
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  f.window().set_state({.mode = core::window_mode::open, .fetch = true});
  CHECK((f.gate().applied_bits & UC_PROT_EXEC) == 0);
  CHECK((f.gate().applied_bits & UC_PROT_READ) != 0);
  CHECK(f.run_from(base).reason != popcorn::stop_reason::user);
}

TEST_CASE(
    "popcorn defers a close and reopen from the store of code in the window 200 times, "
    "in both run modes")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put(base, {0x08, 0x60, 0x01, 0x3a, 0xfc, 0xd1, 0x02, 0x20, 0x00, 0xbe});
    f.window().set_state(open_exec());
    bool pending_in_hook   = false;
    f.gater->on_data_write = [&](window_gater& model) {
      model.windows[0]->set_state({});
      model.windows[0]->set_state(open_exec());
      pending_in_hook = f.gate().pending.has_value();
    };
    f.set("r1", data_reg);
    f.set("r2", 200);
    auto const runs_before = core::machine_internals::counters(*f.target).engine_runs;
    auto const stop        = f.run_from(base);
    CHECK(stop.reason == popcorn::stop_reason::user);
    CHECK(f.reg("r0") == 2);
    CHECK(f.gater->data_writes == 200);
    CHECK(core::machine_internals::counters(*f.target).engine_runs - runs_before <= 202);
    CHECK(pending_in_hook);
    CHECK_FALSE(f.gate().pending.has_value());
    CHECK(f.gate().applied == core::window_mode::open);
  }
}

TEST_CASE(
    "popcorn applies a change at once when the guest pc is outside the window, in both run modes")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put(sram_code, {0x08, 0x60, 0x00, 0xbe});
    f.window().set_state(open_exec());
    core::window_mode applied = core::window_mode::open;
    bool              pending = true;
    f.gater->on_data_write    = [&](window_gater& model) {
      model.windows[0]->set_state({});
      applied = f.gate().applied;
      pending = f.gate().pending.has_value();
    };
    f.set("r1", data_reg);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(applied == core::window_mode::closed);
    CHECK_FALSE(pending);
    CHECK(f.gate().applied_bits == 0);
  }
}

TEST_CASE("popcorn takes a change between slices from the host at once")
{
  rig f{{exec_window()}};
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  f.window().set_state({});
  f.window().set_state(open_exec());
  CHECK(f.gate().applied == core::window_mode::open);
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
}

TEST_CASE("popcorn lets the last of two deferred changes win and costs one engine stop each")
{
  constexpr std::uint32_t changes = 2000;
  rig                     f{{exec_window()}};
  f.put(base, {0x08, 0x60, 0x01, 0x3a, 0xfc, 0xd1, 0x00, 0xbe});
  f.window().set_state(open_exec());
  bool flip              = false;
  f.gater->on_data_write = [&](window_gater& model) {
    flip = not flip;
    model.windows[0]->set_state({.mode = core::window_mode::open, .write = flip});
  };
  f.set("r1", data_reg);
  f.set("r2", changes);
  auto const runs_before = core::machine_internals::counters(*f.target).engine_runs;
  auto const begin       = std::chrono::steady_clock::now();
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  auto const elapsed = std::chrono::steady_clock::now() - begin;
  auto const runs    = core::machine_internals::counters(*f.target).engine_runs - runs_before;
  MESSAGE(
      "deferred changes ", changes, ", engine runs ", runs, ", ns per change ",
      std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / changes);
  CHECK(f.gater->data_writes == static_cast<int>(changes));
  CHECK(runs <= changes + 2);
  CHECK(f.gate().state.write == flip);
  CHECK_FALSE(f.gate().pending.has_value());
}

TEST_CASE("popcorn bumps the memory generation on every set_state")
{
  rig        f{{exec_window()}};
  auto&      run = core::machine_internals::run(*f.target);
  auto const g   = run.memory_generation;
  f.window().set_state(open_exec());
  CHECK(run.memory_generation == g + 1);
  f.window().set_state(open_exec());
  CHECK(run.memory_generation == g + 2);
}

TEST_CASE("popcorn serves a store to a window by its state for the host, DMA and the CPU")
{
  using popcorn::bus_error;
  using popcorn::initiator;
  auto& zero = base;
  SUBCASE("direct")
  {
    rig   f{{request("W0")}};
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.write(zero, 4, 0x1234, initiator::dma).error() == bus_error::unmapped);
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(services.write(zero, 4, 0x1234, initiator::dma).has_value());
    CHECK(services.read(zero, 4, initiator::dma).value() == 0x1234);
    f.window().set_state({.mode = core::window_mode::open, .write = false});
    auto const refused = services.write(zero, 4, 0x5678, initiator::dma);
    CHECK(refused.error() == bus_error::denied);
    CHECK(services.read(zero, 4, initiator::dma).value() == 0x1234);
    CHECK(f.target->mem().write(zero, 4, 0x9999).has_value());
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(services.write(zero, 4, 0x4321, initiator::dma).has_value());
  }
  SUBCASE("routed reaches the model only while open with writes on")
  {
    rig   f{{{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed}}};
    auto& services = core::machine_internals::services(*f.target);
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(services.write(zero, 4, 7, initiator::dma).has_value());
    CHECK(f.gater->memory_writes == 1);
    CHECK(f.gater->last_store == 7);
    f.window().set_state({.mode = core::window_mode::open, .write = false});
    CHECK(services.write(zero, 4, 8, initiator::dma).error() == bus_error::denied);
    f.window().set_state({});
    CHECK(services.write(zero, 4, 9, initiator::dma).error() == bus_error::unmapped);
    CHECK(f.gater->memory_writes == 1);
  }
  SUBCASE("a fault window refuses every store")
  {
    rig   f{{{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::fault}}};
    auto& services = core::machine_internals::services(*f.target);
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(services.write(zero, 4, 7, initiator::dma).error() == bus_error::denied);
    CHECK(f.gater->memory_writes == 0);
  }
}

TEST_CASE("popcorn serves a DMA block write to a routed window the same with and without a watch")
{
  using popcorn::bus_error;
  using popcorn::initiator;
  std::vector<std::byte> const bytes(16, std::byte{0x5a});
  auto const                   routed = [](bool data_view) {
    return core::window_request{
        .name      = "W0",
        .start     = base,
        .size      = 0x1'0000,
        .store     = core::window_store::routed,
        .data_view = data_view};
  };
  for(int const config : {0, 1, 2})
  {
    CAPTURE(config);
    rig f{{routed(config == 2)}};
    if(config == 2)
    {
      REQUIRE(core::machine_internals::run(*f.target).firewall != nullptr);
    }
    auto&                             services = core::machine_internals::services(*f.target);
    std::optional<core::watch_handle> watch;
    if(config == 1)
    {
      watch = f.target->add_watch(
          base + 0x8000, 4, core::watch_kind::access,
          [](core::watch_hit const&) { return core::watch_action::resume; });
    }
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(services.write_block(base, bytes, initiator::dma).has_value());
    CHECK(f.gater->memory_writes == 4);
    CHECK(f.gater->last_store == 0x5a5a5a5a);
    f.window().set_state({.mode = core::window_mode::open, .write = false});
    CHECK(services.write_block(base, bytes, initiator::dma).error().error == bus_error::denied);
    f.window().set_state({});
    CHECK(services.write_block(base, bytes, initiator::dma).error().error == bus_error::unmapped);
    CHECK(f.gater->memory_writes == 4);
  }
  rig fault{{{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::fault}}};
  auto& services = core::machine_internals::services(*fault.target);
  fault.window().set_state({.mode = core::window_mode::open});
  CHECK(services.write_block(base, bytes, initiator::dma).error().error == bus_error::denied);
  CHECK(fault.gater->memory_writes == 0);
}

TEST_CASE(
    "popcorn routes a CPU store to the model of an open routed window and to no model when closed")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{
        {{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed}},
        live};
    f.put(sram_code, {0x08, 0x60, 0x00, 0xbe});
    f.set("r1", base + 0x10);
    f.set("r0", 0x55);
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.gater->memory_writes == 1);
    CHECK(f.gater->last_store == 0x55);
    for(int attempt = 0; attempt < 3; ++attempt)
    {
      f.window().set_state({});
      CHECK(f.run_from(sram_code).reason != popcorn::stop_reason::user);
    }
    f.window().set_state({.mode = core::window_mode::open, .write = false});
    CHECK(f.run_from(sram_code).reason != popcorn::stop_reason::user);
    CHECK(f.gater->memory_writes == 1);
  }
}

TEST_CASE("popcorn installs the engine bus filter only for a window that declares a data view")
{
  rig   plain{{request("W0")}};
  auto& plain_run = core::machine_internals::run(*plain.target);
  CHECK_FALSE(plain_run.memory_filter);
  CHECK_FALSE(plain_run.filters_host({.by = popcorn::initiator::dma}));
  rig   viewed{{{.name = "V0", .start = base, .size = 0x1000, .data_view = true}}};
  auto& view_run = core::machine_internals::run(*viewed.target);
  CHECK(view_run.memory_filter);
  REQUIRE(view_run.firewall == &view_run.view_firewall);
  CHECK(view_run.peripheral_firewall == nullptr);
  CHECK(view_run.filters_host({.by = popcorn::initiator::dma}));
  CHECK_FALSE(view_run.filters_host({.by = popcorn::initiator::debugger}));
  auto& services = core::machine_internals::services(*viewed.target);
  CHECK(services.write(0x2000'0000, 4, 5, popcorn::initiator::dma).has_value());
  CHECK(services.read(0x2000'0000, 4, popcorn::initiator::dma).value() == 5);
}

TEST_CASE("popcorn asks a firewall that does not filter memory about a data-view window")
{
  rig   f{{{.name = "V0", .start = base, .size = 0x1000, .data_view = true}}, false, {}, true};
  auto& run = core::machine_internals::run(*f.target);
  REQUIRE(run.firewall == &f.gater->firewall);
  CHECK(run.peripheral_firewall == &f.gater->firewall);
  CHECK_FALSE(f.gater->firewall.filters_memory());
  CHECK(run.memory_filter);
  auto& services = core::machine_internals::services(*f.target);
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(services.write(base, 4, 0x77, popcorn::initiator::dma).has_value());
  CHECK(services.read(base, 4, popcorn::initiator::dma).value() == 0x77);
  CHECK(f.gater->firewall.memory_calls >= 2);
  rig   plain{{request("W0")}, false, {}, true};
  auto& plain_run = core::machine_internals::run(*plain.target);
  CHECK_FALSE(plain_run.memory_filter);
  plain.window().set_state({.mode = core::window_mode::open});
  CHECK(
      core::machine_internals::services(*plain.target)
          .write(base, 4, 1, popcorn::initiator::dma)
          .has_value());
  CHECK(plain.gater->firewall.memory_calls == 0);
  CHECK(plain.gater->firewall.page_calls == 0);
}

namespace
{
auto block_with_store(int store_at) -> std::vector<std::uint16_t>
{
  std::vector<std::uint16_t> code;
  for(int index = 0; index < 6; ++index)
  {
    code.push_back(index == store_at ? 0x6008 : 0x3401);
  }
  code.insert(code.end(), {0xe000, 0xbf00, 0xbe00});
  return code;
}
}

TEST_CASE(
    "popcorn applies a change from a store at each position of a block, in the window and outside")
{
  for(bool const live : {false, true})
  {
    for(int const store_at : {0, 2, 4, 5})
    {
      for(bool const inside : {true, false})
      {
        for(bool const reopen : {false, true})
        {
          CAPTURE(live);
          CAPTURE(store_at);
          CAPTURE(inside);
          CAPTURE(reopen);
          rig        f{{exec_window()}, live};
          auto const where = inside ? base : sram_code;
          f.put16(where, block_with_store(store_at));
          f.window().set_state(open_exec());
          bool pending_in_hook   = false;
          f.gater->on_data_write = [&](window_gater& model) {
            model.windows[0]->set_state({});
            if(reopen)
            {
              model.windows[0]->set_state(open_exec());
            }
            pending_in_hook = f.gate().pending.has_value();
          };
          f.set("r1", data_reg);
          f.set("r4", 0);
          auto const stop = f.run_from(where);
          CHECK(f.gater->data_writes == 1);
          CHECK(pending_in_hook == inside);
          CHECK(f.reg("r4") == (inside and not reopen ? store_at : 5));
          CHECK_FALSE(f.gate().pending.has_value());
          if(inside and not reopen)
          {
            CHECK(stop.reason == popcorn::stop_reason::fault);
            CHECK(f.gate().applied == core::window_mode::closed);
          }
          else
          {
            CHECK(stop.reason == popcorn::stop_reason::user);
            CHECK(
                f.gate().applied == (reopen ? core::window_mode::open : core::window_mode::closed));
          }
        }
      }
    }
  }
}

TEST_CASE(
    "popcorn applies at once a change from a block that starts before the window and ends in it")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    constexpr popcorn::address edge = 0x200c'0000;
    rig f{{{.name = "W0", .start = edge, .size = 0x1000, .executable = true}}, live};
    f.window().set_state(open_exec());
    f.put16(edge - 6, {0x3401, 0x3401, 0xf8c1, 0x0000});
    f.put16(edge + 2, {0xbe00});
    bool pending_in_hook   = true;
    f.gater->on_data_write = [&](window_gater& model) {
      model.windows[0]->set_state({});
      pending_in_hook = f.gate().pending.has_value();
    };
    f.set("r1", data_reg);
    f.set("r4", 0);
    auto const stop = f.run_from(edge - 6);
    CHECK_FALSE(pending_in_hook);
    CHECK(f.gate().applied == core::window_mode::closed);
    CHECK(f.reg("r4") == 2);
    CHECK(stop.reason == popcorn::stop_reason::fault);
    f.window().set_state(open_exec());
    f.gater->on_data_write = nullptr;
    f.set("r4", 0);
    CHECK(f.run_from(edge - 6).reason == popcorn::stop_reason::user);
  }
}

TEST_CASE("popcorn applies a change from a memory hook and from a timer event, in both run modes")
{
  for(bool const live : {false, true})
  {
    for(bool const reopen : {false, true})
    {
      CAPTURE(live);
      CAPTURE(reopen);
      SUBCASE("memory hook")
      {
        rig f{{exec_window()}, live};
        f.put16(base, {0x6808, 0x3401, 0x3401, 0x3401, 0xe000, 0xbf00, 0xbe00});
        f.window().set_state(open_exec());
        bool       pending_in_hook = false;
        auto const watch           = f.target->add_watch(
            base + 0x8000, 4, core::watch_kind::access, [&](core::watch_hit const&) {
              f.window().set_state({});
              if(reopen)
              {
                f.window().set_state(open_exec());
              }
              pending_in_hook = f.gate().pending.has_value();
              return core::watch_action::resume;
            });
        f.set("r1", base + 0x8000);
        f.set("r4", 0);
        auto const stop = f.run_from(base);
        CHECK(pending_in_hook);
        CHECK(f.reg("r4") == (reopen ? 3 : 0));
        CHECK(stop.reason == (reopen ? popcorn::stop_reason::user : popcorn::stop_reason::fault));
      }
      SUBCASE("timer event")
      {
        rig f{{exec_window()}, live};
        f.put16(base, {0x3401, 0x3a01, 0xd1fc, 0xbe00});
        f.window().set_state(open_exec());
        f.gater->on_timer = [&](window_gater& model) {
          model.windows[0]->set_state({});
          if(reopen)
          {
            model.windows[0]->set_state(open_exec());
          }
        };
        f.gater->arm(2'000'000);
        f.set("r4", 0);
        f.set("r2", 400'000);
        auto const stop = f.run_to_stop(base);
        CHECK(f.gater->events == 1);
        if(reopen)
        {
          CHECK(stop.reason == popcorn::stop_reason::user);
          CHECK(f.reg("r4") == 400'000);
        }
        else
        {
          CHECK(stop.reason == popcorn::stop_reason::fault);
          CHECK(f.reg("r4") < 400'000);
          CHECK(f.gate().applied == core::window_mode::closed);
        }
      }
    }
  }
}

TEST_CASE("popcorn refuses a store through a cached DMA grant once the state forbids it")
{
  using popcorn::bus_error;
  using popcorn::initiator;
  rig                f{{request("W0")}};
  auto&              services = core::machine_internals::services(*f.target);
  auto&              run      = core::machine_internals::run(*f.target);
  popcorn::bus_attrs attrs{.by = initiator::dma};
  core::memory_grant grant{};
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(services.write(base, 4, 1, attrs, grant).has_value());
  CHECK(run.granted(grant, base + 4, 4));
  CHECK(services.write(base + 4, 4, 2, attrs, grant).has_value());
  f.window().set_state({.mode = core::window_mode::open, .write = false});
  CHECK_FALSE(run.granted(grant, base + 8, 4));
  CHECK(services.write(base + 8, 4, 3, attrs, grant).error() == bus_error::denied);
  CHECK(services.read(base + 4, 4, attrs).value() == 2);
  CHECK(services.read(base + 8, 4, attrs).value() == 0);
  f.window().set_state({});
  CHECK(services.write(base + 8, 4, 3, attrs, grant).error() == bus_error::unmapped);
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(services.write(base + 8, 4, 3, attrs, grant).has_value());
  CHECK(services.read(base + 8, 4, attrs).value() == 3);
}

TEST_CASE("popcorn cycles a window through read-write, closed and read-only for loads and stores")
{
  rig f{{request("W0")}};
  f.put(sram_code, {0x08, 0x60, 0x08, 0x68, 0x00, 0xbe});
  auto const run = [&](core::window_state const& state, std::uint32_t expect_word, bool ok) {
    f.window().set_state(state);
    f.set("r1", base + 0x40);
    f.set("r0", 0x1234);
    f.set("r3", 0);
    auto const stop = f.run_from(sram_code);
    CHECK((stop.reason == popcorn::stop_reason::user) == ok);
    CHECK(f.target->mem().read(base + 0x40, 4).value() == expect_word);
  };
  for(int cycle = 0; cycle < 3; ++cycle)
  {
    CAPTURE(cycle);
    run({.mode = core::window_mode::open}, 0x1234, true);
    run({}, 0x1234, false);
    run({.mode = core::window_mode::open, .write = false}, 0x1234, false);
    CHECK(f.target->mem().write(base + 0x40, 4, 0).has_value());
  }
}

TEST_CASE("popcorn faults a load, a store and a fetch of a closed window as an unmapped address")
{
  rig                        f{{exec_window()}};
  constexpr popcorn::address unmapped = 0x6100'0000;
  struct leg
  {
    std::uint16_t code;
    char const*   name;
  };
  f.put16(sram_code, {0x6808, 0xbe00});
  f.put16(sram_code + 0x20, {0x6008, 0xbe00});
  auto const probe = [&](popcorn::address at, popcorn::address target) {
    f.set("r1", target);
    return f.run_from(at);
  };
  for(auto const at : {sram_code, sram_code + 0x20})
  {
    auto const closed = probe(at, base);
    auto const away   = probe(at, unmapped);
    CHECK(closed.reason == popcorn::stop_reason::fault);
    CHECK(closed.reason == away.reason);
    REQUIRE(closed.fault.has_value());
    REQUIRE(away.fault.has_value());
    CHECK(closed.fault->kind == away.fault->kind);
    CHECK(closed.fault->status == away.fault->status);
    CHECK(closed.fault->fault_address == base);
    CHECK(away.fault->fault_address == unmapped);
  }
  f.put16(base, {0xbe00});
  auto const fetch_closed = f.run_from(base);
  auto const fetch_away   = f.run_from(unmapped);
  CHECK(fetch_closed.reason == fetch_away.reason);
  REQUIRE(fetch_closed.fault.has_value());
  REQUIRE(fetch_away.fault.has_value());
  CHECK(fetch_closed.fault->kind == fetch_away.fault->kind);
  CHECK(fetch_closed.fault->status == fetch_away.fault->status);
}

TEST_CASE("popcorn leaves state and engine mapping equal and retires the code when an open fails")
{
  rig f{{exec_window()}};
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  auto&      block   = *core::machine_internals::run(*f.target).window_blocks[0];
  auto const size    = block.request.size;
  block.request.size = 0x2000'0000;
  CHECK_THROWS_AS(f.window().set_state(open_exec()), popcorn::emulation_error);
  block.request.size = size;
  CHECK(f.window().state().mode == core::window_mode::closed);
  CHECK(f.gate().applied == core::window_mode::closed);
  CHECK(f.gate().applied_size == 0);
  CHECK_FALSE(f.gate().pending.has_value());
  f.set("r0", 0);
  CHECK(f.run_from(base).reason == popcorn::stop_reason::fault);
  CHECK(f.reg("r0") == 0);
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 1);
}

TEST_CASE("popcorn retires translated code when fetch is switched off over an unchanged extent")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put(base, {0x01, 0x20, 0x00, 0xbe});
    f.window().set_state(open_exec());
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    f.window().set_state({.mode = core::window_mode::open, .fetch = false});
    f.set("r0", 0);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::fault);
    CHECK(f.reg("r0") == 0);
  }
}

TEST_CASE("popcorn lets a model event read memory and registers through the views")
{
  rig f{{exec_window()}};
  f.put(sram_code, {0x00, 0xbe});
  std::uint32_t seen = 0;
  std::uint64_t reg  = 0;
  bool          ok   = false;
  f.gater->on_timer  = [&](window_gater&) {
    auto const word = f.target->mem().read(sram_code, 2);
    auto const regs = f.target->regs();
    seen            = word.value_or(0);
    reg             = regs.read(*regs.find("r0"));
    ok              = word.has_value();
  };
  f.gater->arm(1'000'000);
  f.put16(sram_code, {0x3a01, 0xd1fd, 0xbe00});
  f.set("r0", 0x77);
  f.set("r2", 100'000);
  CHECK(f.run_to_stop(sram_code).reason == popcorn::stop_reason::user);
  CHECK(f.gater->events == 1);
  CHECK(ok);
  CHECK(seen == 0x3a01);
  CHECK(reg == 0x77);
}

TEST_CASE("popcorn applies every pending window when one apply fails")
{
  rig f{
      {exec_window("W0"), {.name = "W1", .start = base + 0x2'0000, .size = 0x1'0000}}
  };
  auto& run = core::machine_internals::run(*f.target);
  f.window(0).set_state(open_exec());
  f.window(1).set_state({});
  auto&      first   = *run.window_blocks[0];
  auto const size    = first.request.size;
  first.request.size = 0x2000'0000;
  f.gate(0).pending  = open_exec();
  f.gate(1).state    = open_exec();
  f.gate(1).pending  = open_exec();
  run.window_pending = true;
  CHECK_THROWS_AS(run.apply_pending_windows(), popcorn::emulation_error);
  first.request.size = size;
  CHECK_FALSE(run.window_pending);
  CHECK_FALSE(f.gate(0).pending.has_value());
  CHECK_FALSE(f.gate(1).pending.has_value());
  CHECK(f.gate(1).applied == core::window_mode::open);
}

namespace
{
constexpr popcorn::bus_attrs dma_attrs{.by = popcorn::initiator::dma};
constexpr popcorn::bus_attrs filtered_attrs{.by = popcorn::initiator::debugger, .filtered = true};
constexpr popcorn::bus_attrs raw_attrs{.by = popcorn::initiator::debugger};

auto block_of(core::machine& target, popcorn::address at, std::size_t size)
    -> std::expected<std::vector<std::byte>, popcorn::core::block_error>
{
  std::vector<std::byte> out(size);
  if(auto const done = target.mem().read_block(at, out); not done)
  {
    return std::unexpected(done.error());
  }
  return out;
}
}

TEST_CASE("popcorn serves a host load of a window by its state, the unfiltered debugger by none")
{
  using popcorn::bus_error;
  rig   f{{request("W0")}};
  auto& services = core::machine_internals::services(*f.target);
  CHECK(f.target->mem().write(base, 4, 0xaaaaaaaa).has_value());
  CHECK(f.target->mem().write(base + 0x1000, 4, 0xbbbbbbbb).has_value());
  std::vector<std::byte> dma_block(8);
  auto const             read_dma_block = [&] {
    return services.read_block(base, dma_block, popcorn::initiator::dma);
  };
  SUBCASE("open")
  {
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(services.read(base, 4, dma_attrs).value() == 0xaaaaaaaa);
    CHECK(services.read(base, 4, filtered_attrs).value() == 0xaaaaaaaa);
    CHECK(read_dma_block().has_value());
    CHECK(dma_block[0] == std::byte{0xaa});
    CHECK(f.target->mem(true).read(base, 4).value() == 0xaaaaaaaa);
    auto const cpu = block_of(*f.target, base, 0x1000);
    REQUIRE(cpu.has_value());
    std::vector<std::byte> dma_page(0x1000);
    CHECK(services.read_block(base, dma_page, popcorn::initiator::dma).has_value());
    CHECK(dma_page == *cpu);
  }
  SUBCASE("closed")
  {
    CHECK(services.read(base, 4, dma_attrs).error() == bus_error::unmapped);
    CHECK(services.read(base, 4, filtered_attrs).error() == bus_error::unmapped);
    CHECK(read_dma_block().error().error == bus_error::unmapped);
    CHECK(read_dma_block().error().at == base);
    CHECK(f.target->mem(true).read(base, 4).error() == bus_error::unmapped);
    CHECK(services.read(base, 4, raw_attrs).value() == 0xaaaaaaaa);
    CHECK(f.target->mem().read(base, 4).value() == 0xaaaaaaaa);
    CHECK(block_of(*f.target, base, 8).has_value());
  }
  SUBCASE("floating")
  {
    f.window().set_state({.mode = core::window_mode::floating});
    CHECK(services.read(base, 4, dma_attrs).value() == 0);
    CHECK(services.read(base, 4, filtered_attrs).value() == 0);
    CHECK(read_dma_block().has_value());
    CHECK(dma_block == std::vector<std::byte>(8));
    CHECK(f.target->mem(true).read(base, 4).value() == 0);
    CHECK(services.read(base, 4, raw_attrs).value() == 0xaaaaaaaa);
    CHECK(f.target->mem().read(base, 4).value() == 0xaaaaaaaa);
    auto const stored = block_of(*f.target, base, 4);
    REQUIRE(stored.has_value());
    CHECK((*stored)[0] == std::byte{0xaa});
  }
  SUBCASE("loads off and the extent")
  {
    f.window().set_state({.mode = core::window_mode::open, .read = false});
    CHECK(services.read(base, 4, dma_attrs).error() == bus_error::unmapped);
    CHECK(services.read(base, 4, raw_attrs).value() == 0xaaaaaaaa);
    f.window().set_state({.mode = core::window_mode::open, .first = 0x1000, .size = 0x1000});
    CHECK(services.read(base + 0x1000, 4, dma_attrs).value() == 0xbbbbbbbb);
    CHECK(services.read(base, 4, dma_attrs).error() == bus_error::unmapped);
    CHECK(services.read(base + 0x2000, 4, filtered_attrs).error() == bus_error::unmapped);
    std::vector<std::byte> across(0x800);
    CHECK(services.read_block(base + 0x1800, across, popcorn::initiator::dma).has_value());
    CHECK(
        services.read_block(base + 0x1c00, across, popcorn::initiator::dma).error().at
        == base + 0x2000);
    CHECK(services.read(base, 4, raw_attrs).value() == 0xaaaaaaaa);
  }
}

TEST_CASE("popcorn serves a host store to a window by its state, the unfiltered debugger by none")
{
  using popcorn::bus_error;
  rig                          f{{request("W0")}};
  auto&                        services = core::machine_internals::services(*f.target);
  std::vector<std::byte> const bytes(8, std::byte{0x11});
  SUBCASE("closed")
  {
    CHECK(services.write(base, 4, 7, dma_attrs).error() == bus_error::unmapped);
    CHECK(services.write(base, 4, 7, filtered_attrs).error() == bus_error::unmapped);
    CHECK(f.target->mem(true).write(base, 4, 7).error() == bus_error::unmapped);
    CHECK(services.write_block(base, bytes, popcorn::initiator::dma).error().at == base);
    CHECK(f.target->mem().read(base, 4).value() == 0);
    CHECK(f.target->mem().write(base, 4, 9).has_value());
    CHECK(f.target->mem().read(base, 4).value() == 9);
    CHECK(f.target->mem().write_block(base + 8, bytes).has_value());
    CHECK(f.target->mem().read(base + 8, 4).value() == 0x11111111);
  }
  SUBCASE("floating drops")
  {
    f.window().set_state({.mode = core::window_mode::floating});
    CHECK(services.write(base, 4, 7, dma_attrs).has_value());
    CHECK(services.write(base, 4, 7, filtered_attrs).has_value());
    CHECK(f.target->mem(true).write(base, 4, 7).has_value());
    CHECK(services.write_block(base, bytes, popcorn::initiator::dma).has_value());
    CHECK(f.target->mem().read(base, 4).value() == 0);
    CHECK(f.target->mem().read(base + 4, 4).value() == 0);
  }
  SUBCASE("extent")
  {
    f.window().set_state({.mode = core::window_mode::open, .first = 0x1000, .size = 0x1000});
    CHECK(services.write(base + 0x1000, 4, 5, dma_attrs).has_value());
    CHECK(services.write(base, 4, 5, dma_attrs).error() == bus_error::unmapped);
    CHECK(
        services.write_block(base + 0x1ffc, bytes, popcorn::initiator::dma).error().at
        == base + 0x2000);
  }
}

TEST_CASE("popcorn retires translated code when the unfiltered debugger rewrites a closed window")
{
  rig f{{exec_window()}};
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 1);
  f.window().set_state({});
  f.put(base, {0x02, 0x20, 0x00, 0xbe});
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 2);
}

TEST_CASE("popcorn retires translated code when the host rewrites an open executable window")
{
  using popcorn::initiator;
  for(int const leg : {0, 1, 2, 3})
  {
    CAPTURE(leg);
    rig f{{exec_window()}};
    f.put(base, {0x01, 0x20, 0x00, 0xbe});
    f.window().set_state(open_exec());
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r0") == 1);
    auto& services = core::machine_internals::services(*f.target);
    switch(leg)
    {
      case 0:
        f.put(base, {0x02, 0x20, 0x00, 0xbe});
        break;
      case 1:
        CHECK(services.write(base, 4, 0xbe00'2002, initiator::dma).has_value());
        break;
      case 2:
        CHECK(f.target->mem(true).write(base, 4, 0xbe00'2002).has_value());
        break;
      case 3:
      {
        std::vector<std::byte> const bytes{
            std::byte{0x02}, std::byte{0x20}, std::byte{0x00}, std::byte{0xbe}};
        CHECK(services.write_block(base, bytes, initiator::dma).has_value());
        break;
      }
    }
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r0") == 2);
  }
}

TEST_CASE(
    "popcorn serves a granted DMA load by the window state and refills the flags on a failed apply")
{
  using popcorn::bus_error;
  rig                f{{request("W0", base, 0x1'0000)}};
  auto&              services = core::machine_internals::services(*f.target);
  core::memory_grant grant{};
  CHECK(f.target->mem().write(base, 4, 0xcafe).has_value());
  CHECK(services.read(base, 4, dma_attrs, grant).error() == bus_error::unmapped);
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(services.read(base, 4, dma_attrs, grant).value() == 0xcafe);
  CHECK(services.read(base, 4, dma_attrs, grant).value() == 0xcafe);
  f.window().set_state({.mode = core::window_mode::floating});
  CHECK(services.read(base, 4, dma_attrs, grant).value() == 0);
  f.window().set_state({.mode = core::window_mode::open, .first = 0x1000, .size = 0x1000});
  CHECK(services.read(base, 4, dma_attrs, grant).error() == bus_error::unmapped);
  CHECK(services.read(base + 0x1000, 4, dma_attrs, grant).has_value());
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(services.read(base, 4, dma_attrs, grant).value() == 0xcafe);
  auto&      block   = *core::machine_internals::run(*f.target).window_blocks[0];
  auto const size    = block.request.size;
  block.request.size = 0x2000'0000;
  CHECK_THROWS_AS(
      f.window().set_state({.mode = core::window_mode::open}), popcorn::emulation_error);
  block.request.size = size;
  CHECK(f.window().state().mode == core::window_mode::closed);
  CHECK(services.read(base, 4, dma_attrs).error() == bus_error::unmapped);
  CHECK(services.read(base, 4, dma_attrs, grant).error() == bus_error::unmapped);
  CHECK(services.write(base, 4, 1, dma_attrs).error() == bus_error::unmapped);
  CHECK(services.read(base, 4, filtered_attrs).error() == bus_error::unmapped);
}

TEST_CASE("popcorn evaluates a condition over a window in every state from the stored bytes")
{
  rig f{{request("W0")}};
  CHECK(f.target->mem().write(base + 0x40, 4, 0x1234).has_value());
  core::condition const tested{
      .where    = base + 0x40,
      .size     = 4,
      .bits     = 32,
      .encoding = core::condition::kind::unsigned_int,
      .compare  = core::condition::op::eq,
      .value    = 0x1234,
  };
  CHECK(core::condition_holds(tested, *f.target));
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(core::condition_holds(tested, *f.target));
  f.window().set_state({.mode = core::window_mode::floating});
  CHECK(core::condition_holds(tested, *f.target));
  CHECK(f.target->mem().is_plain_memory(base + 0x40, 4));
}

TEST_CASE("popcorn asks the firewall about a window access and the window state first for a store")
{
  using popcorn::bus_error;
  rig   f{{{.name = "W0", .start = base, .size = 0x1'0000, .data_view = true}}, false, {}, true};
  auto& services       = core::machine_internals::services(*f.target);
  auto& firewall       = f.gater->firewall;
  firewall.deny_first  = base;
  firewall.deny_end    = base + 0x100;
  firewall.deny_reads  = true;
  firewall.deny_writes = true;
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(services.read(base, 4, dma_attrs).error() == bus_error::denied);
  CHECK(services.write(base, 4, 1, dma_attrs).error() == bus_error::denied);
  CHECK(services.read(base, 4, filtered_attrs).error() == bus_error::denied);
  CHECK(services.read(base + 0x200, 4, dma_attrs).has_value());
  CHECK(services.write(base + 0x200, 4, 1, dma_attrs).has_value());
  CHECK(f.target->mem().read(base, 4).has_value());
  f.window().set_state({});
  CHECK(services.write(base, 4, 1, dma_attrs).error() == bus_error::unmapped);
  firewall.verdict = popcorn::periph::bus_verdict::read_zero_write_ignore;
  CHECK(services.write(base, 4, 1, dma_attrs).error() == bus_error::unmapped);
  core::memory_grant grant{};
  auto const         granted_store = services.write(base, 4, 1, dma_attrs, grant);
  REQUIRE_FALSE(granted_store.has_value());
  CHECK(granted_store.error() == bus_error::unmapped);
  f.window().set_state({.mode = core::window_mode::floating});
  CHECK(services.write(base, 4, 1, dma_attrs).has_value());
  CHECK(f.target->mem().read(base, 4).value() == 0);
}

namespace
{
using memory_call = popcorn::testing::window_gater::counting_firewall::call;

void check_attrs(
    std::vector<memory_call> const& calls,
    popcorn::arch::memory_op        op,
    popcorn::initiator              by,
    bool                            privileged)
{
  auto const matching = std::ranges::count(calls, op, &memory_call::op);
  CHECK(matching > 0);
  for(auto const& call : calls)
  {
    if(call.op != op)
    {
      continue;
    }
    CAPTURE(call.at);
    CHECK(call.attrs.by == by);
    CHECK_FALSE(call.attrs.secure);
    CHECK(call.attrs.privileged == privileged);
  }
}
}

TEST_CASE(
    "popcorn gives the firewall the same secure and privileged for a CPU access through the "
    "engine filter, a CPU store through the protection fault, a DMA access and a filtered "
    "debugger access, and the window owner the same for a load of a watched range, on a "
    "machine without TrustZone")
{
  using popcorn::initiator;
  using popcorn::arch::memory_op;
  constexpr popcorn::address   sram_data = 0x2000'8040;
  constexpr popcorn::bus_attrs master{.by = initiator::dma, .secure = true, .privileged = false};
  constexpr popcorn::bus_attrs debugger{
      .by = initiator::debugger, .secure = true, .privileged = false, .filtered = true};
  for(bool const live : {false, true})
  {
    for(bool const unprivileged : {false, true})
    {
      CAPTURE(live);
      CAPTURE(unprivileged);
      rig f{
          {{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed}},
          live,
          {},
          true,
          true};
      auto& firewall     = f.gater->firewall;
      auto& services     = core::machine_internals::services(*f.target);
      firewall.page_from = sram_data & ~0xfffu;
      firewall.page      = {.filter_data = true};
      f.window().set_state({.mode = core::window_mode::open});
      f.put16(sram_code, {0x600a, 0xbe00});
      f.put16(sram_code + 0x20, {0x680a, 0xbe00});
      f.set("control", unprivileged ? 1 : 0);
      auto const cpu = [&](popcorn::address code, popcorn::address at) {
        firewall.page_attrs.clear();
        firewall.memory_attrs.clear();
        f.set("r1", at);
        f.set("r2", 0x1234'5678);
        CHECK(f.run_from(code).reason == popcorn::stop_reason::user);
      };
      cpu(sram_code, sram_data);
      check_attrs(firewall.page_attrs, memory_op::write, initiator::cpu, not unprivileged);
      check_attrs(firewall.memory_attrs, memory_op::write, initiator::cpu, not unprivileged);
      CHECK(f.target->mem().read(sram_data, 4).value() == 0x1234'5678);
      cpu(sram_code + 0x20, sram_data);
      check_attrs(firewall.memory_attrs, memory_op::read, initiator::cpu, not unprivileged);
      cpu(sram_code, base + 0x40);
      check_attrs(firewall.memory_attrs, memory_op::write, initiator::cpu, not unprivileged);
      REQUIRE(f.gater->memory_writes == 1);
      CHECK(f.gater->store_ctx.by == initiator::cpu);
      CHECK_FALSE(f.gater->store_ctx.secure);
      CHECK(f.gater->store_ctx.privileged == not unprivileged);
      if(unprivileged)
      {
        f.set("xpsr", 0x0100'0003);
        cpu(sram_code, base + 0x40);
        f.set("xpsr", 0x0100'0000);
        REQUIRE(f.gater->memory_writes == 2);
        CHECK(f.gater->store_ctx.privileged);
      }
      f.window().watch_loads(0x40, 0x10, true);
      cpu(sram_code + 0x20, base + 0x40);
      REQUIRE(f.gater->loads.size() == 1);
      CHECK(f.gater->load_ctx.by == initiator::cpu);
      CHECK_FALSE(f.gater->load_ctx.secure);
      CHECK(f.gater->load_ctx.privileged == not unprivileged);
      f.set("control", 0);

      firewall.memory_attrs.clear();
      CHECK(services.write(sram_data, 4, 1, master).has_value());
      CHECK(services.read(sram_data, 4, master).has_value());
      CHECK(services.write(base + 0x40, 4, 2, master).has_value());
      check_attrs(firewall.memory_attrs, memory_op::write, initiator::dma, false);
      check_attrs(firewall.memory_attrs, memory_op::read, initiator::dma, false);
      REQUIRE(f.gater->memory_writes == (unprivileged ? 3 : 2));
      CHECK_FALSE(f.gater->store_ctx.secure);
      CHECK_FALSE(f.gater->store_ctx.privileged);
      CHECK(services.read(base + 0x40, 4, master).has_value());
      REQUIRE(f.gater->loads.size() == 2);
      CHECK(f.gater->load_ctx.by == initiator::dma);
      CHECK_FALSE(f.gater->load_ctx.secure);
      CHECK_FALSE(f.gater->load_ctx.privileged);
      firewall.memory_attrs.clear();
      CHECK(services.read(sram_data, 4, debugger).has_value());
      check_attrs(firewall.memory_attrs, memory_op::read, initiator::debugger, false);
    }
  }
}

TEST_CASE("popcorn serves a host access across an open partial extent without the cold path")
{
  using popcorn::bus_error;
  rig   f{{request("W0", base, 0x10'0000)}};
  auto& services = core::machine_internals::services(*f.target);
  f.window().set_state({.mode = core::window_mode::open, .first = 0x1000, .size = 0x2000});
  std::vector<std::byte> const bytes(0x1000, std::byte{0x33});
  CHECK(services.write_block(base + 0x1000, bytes, popcorn::initiator::dma).has_value());
  CHECK(f.target->mem().read(base + 0x1ffc, 4).value() == 0x33333333);
  auto const crossing = services.write_block(base + 0x2800, bytes, popcorn::initiator::dma);
  REQUIRE_FALSE(crossing.has_value());
  CHECK(crossing.error().at == base + 0x3000);
  CHECK(f.target->mem().read(base + 0x2ffc, 4).value() == 0x33333333);
  CHECK(f.target->mem().read(base + 0x3000, 4).value() == 0);
  std::vector<std::byte> out(0x1000);
  CHECK(services.read_block(base + 0x1000, out, popcorn::initiator::dma).has_value());
  CHECK(out == bytes);
  auto const read_edge = services.read_block(base + 0x2800, out, popcorn::initiator::dma);
  REQUIRE_FALSE(read_edge.has_value());
  CHECK(read_edge.error().at == base + 0x3000);
}

TEST_CASE("popcorn splits a filtered block read at the edge of a window")
{
  constexpr popcorn::address edge = 0x200c'0000;
  rig                        f{{{.name = "W0", .start = edge, .size = 0x1000}}};
  CHECK(f.target->mem().write(edge, 4, 0xaabbccdd).has_value());
  std::vector<std::byte> out(8);
  auto const             closed = f.target->mem(true).read_block(edge - 4, out);
  REQUIRE_FALSE(closed.has_value());
  CHECK(closed.error().at == edge);
  CHECK(f.target->mem().read_block(edge - 4, out).has_value());
  f.window().set_state({.mode = core::window_mode::floating});
  CHECK(f.target->mem(true).read_block(edge - 4, out).has_value());
  CHECK(out[4] == std::byte{0});
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(f.target->mem(true).read_block(edge - 4, out).has_value());
  CHECK(out[4] == std::byte{0xdd});
}

TEST_CASE("popcorn faults a CPU store to a routed window outside its open extent")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{
        {{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed}},
        live};
    f.put(sram_code, {0x08, 0x60, 0x00, 0xbe});
    f.window().set_state({.mode = core::window_mode::open, .first = 0x1000, .size = 0x1000});
    f.set("r0", 0x55);
    f.set("r1", base + 0x1010);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.gater->memory_writes == 1);
    f.set("r1", base + 0x10);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::fault);
    CHECK(f.gater->memory_writes == 1);
  }
}

TEST_CASE("popcorn loads an image into a storage window and refuses a derived one")
{
  popcorn::image::image loaded;
  loaded.segments.push_back(
      {.name        = "xip",
       .start       = base + 0x100,
       .bytes       = std::vector<std::byte>(16, std::byte{0x5c}),
       .memory_size = 16,
       .executable  = true});
  loaded.symbols.push_back(
      {.name   = "xip_entry",
       .value  = base + 0x100,
       .size   = 16,
       .kind   = popcorn::image::symbol_kind::function,
       .global = true});
  SUBCASE("storage window")
  {
    rig f{{request("W0")}};
    CHECK_NOTHROW(f.target->load(loaded));
    CHECK(f.target->mem().read(base + 0x100, 4).value() == 0x5c5c5c5c);
    CHECK(f.target->locate(base + 0x104).symbol == "xip_entry");
    CHECK(f.target->locate(base + 0x104).offset == 4);
  }
  SUBCASE("derived window")
  {
    rig f{{{.name = "W0", .start = base, .size = 0x1'0000, .derived = true}}};
    try
    {
      f.target->load(loaded);
      FAIL("the load must throw");
    }
    catch(popcorn::image_error const& error)
    {
      CHECK(error.region().find("W0") != std::string::npos);
      CHECK(error.segment() == "xip");
    }
  }
  SUBCASE("a derived second segment leaves the first, in RAM, unwritten")
  {
    rig f{{{.name = "W0", .start = base, .size = 0x1'0000, .derived = true}}};
    REQUIRE(f.target->mem().write(sram_code + 0x100, 4, 0xa5a5a5a5).has_value());
    popcorn::image::image two;
    two.segments.push_back(
        {.name        = "ram",
         .start       = sram_code + 0x100,
         .bytes       = std::vector<std::byte>(16, std::byte{0x11}),
         .memory_size = 16});
    two.segments.push_back(
        {.name        = "xip",
         .start       = base + 0x100,
         .bytes       = std::vector<std::byte>(16, std::byte{0x5c}),
         .memory_size = 16});
    CHECK_THROWS_AS(f.target->load(two), popcorn::image_error);
    CHECK(f.target->mem().read(sram_code + 0x100, 4).value() == 0xa5a5a5a5);
  }
}

TEST_CASE("popcorn reports a load of a window to a watch and a trace sink")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{request("W0")}, live};
    CHECK(f.target->mem().write(base + 0x40, 4, 0x1234).has_value());
    f.put(sram_code, {0x08, 0x68, 0x00, 0xbe});
    std::vector<core::watch_hit> hits;
    auto const                   watch = f.target->add_watch(
        base + 0x40, 4, core::watch_kind::read, [&](core::watch_hit const& hit) {
          hits.push_back(hit);
          return core::watch_action::resume;
        });
    std::vector<popcorn::core::trace_record> records;
    auto const                               sink = f.target->add_trace_sink(
        {
            popcorn::core::trace_kind::mem
    },
        [&](std::span<popcorn::core::trace_record const> batch) {
          records.insert(records.end(), batch.begin(), batch.end());
        },
        {{.name = "code", .start = sram_code, .size = 0x20}});
    f.window().set_state({.mode = core::window_mode::open});
    f.set("r1", base + 0x40);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    REQUIRE(hits.size() == 1);
    CHECK(hits[0].addr == base + 0x40);
    CHECK(hits[0].value == 0x1234);
    auto const at_window = std::ranges::count_if(
        records, [&](auto const& record) { return record.payload[1] == base + 0x40; });
    REQUIRE(at_window == 1);
    auto const found = std::ranges::find_if(
        records, [&](auto const& record) { return record.payload[1] == base + 0x40; });
    CHECK(found->payload[2] == 0x1234);
  }
}

TEST_CASE(
    "popcorn arms a watch over a closed window, reports no faulted load and reports once open")
{
  rig f{{request("W0")}};
  f.put(sram_code, {0x08, 0x68, 0x00, 0xbe});
  int        hits = 0;
  auto const watch =
      f.target->add_watch(base + 0x40, 4, core::watch_kind::read, [&](core::watch_hit const&) {
        ++hits;
        return core::watch_action::resume;
      });
  std::size_t windowed = 0;
  auto const  sink     = f.target->add_trace_sink(
      {
          popcorn::core::trace_kind::mem
  },
      [&](std::span<popcorn::core::trace_record const> batch) {
        windowed += static_cast<std::size_t>(std::ranges::count_if(
            batch, [](auto const& record) { return record.payload[1] == base + 0x40; }));
      },
      {{.name = "code", .start = sram_code, .size = 0x20}});
  f.set("r1", base + 0x40);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::fault);
  CHECK(hits == 0);
  CHECK(windowed == 0);
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  CHECK(hits == 1);
  CHECK(windowed == 1);
}

TEST_CASE("popcorn reports a store of a window to a watch and a trace sink only when it completes")
{
  struct setup
  {
    char const*          name;
    core::window_request declared;
    core::window_state   state;
    popcorn::address     at;
    popcorn::stop_reason reason;
    std::size_t          reported;
    int                  stored;
  };
  using core::window_mode;
  auto const routed = core::window_request{
      .name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed};
  auto const refusing = core::window_request{
      .name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::fault};
  auto const cases = std::to_array<setup>({
      {"closed",                   request("W0"), {},                          base + 0x40, popcorn::stop_reason::fault, 0, 0},
      {"open, stores off",
       request("W0"),
       {.mode = window_mode::open, .write = false},
       base + 0x40,
       popcorn::stop_reason::fault,
       0,                                                                                                                   0},
      {"open, outside the extent",
       request("W0"),
       {.mode = window_mode::open, .first = 0x1000, .size = 0x1000},
       base + 0x40,
       popcorn::stop_reason::fault,
       0,                                                                                                                   0},
      {"open, direct",
       request("W0"),
       {.mode = window_mode::open},
       base + 0x40,
       popcorn::stop_reason::user,
       1,                                                                                                                   0},
      {"open, routed",
       routed,                                    {.mode = window_mode::open},
       base + 0x40,
       popcorn::stop_reason::user,
       1,                                                                                                                   1},
      {"open, fault store",
       refusing,                                  {.mode = window_mode::open},
       base + 0x40,
       popcorn::stop_reason::fault,
       0,                                                                                                                   0},
  });
  for(auto const& one : cases)
  {
    CAPTURE(one.name);
    rig f{{one.declared}};
    f.put(sram_code, {0x08, 0x60, 0x00, 0xbe});
    std::vector<core::watch_hit> hits;
    auto const                   watch = f.target->add_watch(
        base + 0x40, 4, core::watch_kind::write, [&](core::watch_hit const& hit) {
          hits.push_back(hit);
          return core::watch_action::resume;
        });
    std::vector<popcorn::core::trace_record> records;
    auto const                               sink = f.target->add_trace_sink(
        {
            popcorn::core::trace_kind::mem
    },
        [&](std::span<popcorn::core::trace_record const> batch) {
          records.insert(records.end(), batch.begin(), batch.end());
        },
        {{.name = "code", .start = sram_code, .size = 0x20}});
    f.window().set_state(one.state);
    f.set("r0", 0x55);
    f.set("r1", base + 0x40);
    CHECK(f.run_from(sram_code).reason == one.reason);
    auto const at_window = static_cast<std::size_t>(std::ranges::count_if(
        records, [&](auto const& record) { return record.payload[1] == base + 0x40; }));
    CHECK(hits.size() == one.reported);
    CHECK(at_window == one.reported);
    if(one.reported != 0)
    {
      CHECK(hits[0].value == 0x55);
    }
    CHECK(f.gater->memory_writes == one.stored);
  }
}

TEST_CASE(
    "popcorn reports a load by the state the engine serves while a change from inside the window "
    "waits for the next block")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put16(base, {0x6808, 0x6848, 0x3401, 0xe7fb});
    REQUIRE(f.target->mem().write(base + 0x8000, 4, 0x11).has_value());
    REQUIRE(f.target->mem().write(base + 0x8004, 4, 0x22).has_value());
    f.window().set_state(open_exec());
    std::vector<std::uint64_t> values;
    auto const                 watch = f.target->add_watch(
        base + 0x8000, 8, core::watch_kind::read, [&](core::watch_hit const& hit) {
          values.push_back(hit.value);
          if(values.size() == 1)
          {
            f.window().set_state({.mode = core::window_mode::open, .read = false});
          }
          return core::watch_action::resume;
        });
    f.set("r1", base + 0x8000);
    f.set("r0", 0);
    f.set("r4", 0);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::fault);
    CHECK(f.reg("r0") == 0x22);
    CHECK(f.reg("r4") == 1);
    CHECK(values == std::vector<std::uint64_t>{0x11, 0x22});
  }
}

TEST_CASE(
    "popcorn decides whether a store completes by the state the engine serves, a floating "
    "window by its design")
{
  rig  f{{request("W0")}};
  auto region = [&] { return core::machine_internals::run(*f.target).window_blocks[0]->region; };
  auto runs   = [&] { return region()->guest_store_runs(base + 0x40, 4); };
  f.window().set_state({.mode = core::window_mode::floating});
  CHECK(runs());
  f.window().set_state({});
  CHECK_FALSE(runs());
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(runs());
  f.gate().state = {.mode = core::window_mode::open, .write = false};
  CHECK_FALSE(runs());
  f.gate().applied_state = {.mode = core::window_mode::open};
  f.gate().pending       = f.gate().state;
  CHECK(runs());
  f.gate().applied_state = {.mode = core::window_mode::open, .write = false};
  f.gate().state         = {.mode = core::window_mode::open};
  CHECK_FALSE(runs());
  f.gate().pending.reset();
}

TEST_CASE(
    "popcorn routes a store of the code's own block by the state the engine serves while a change "
    "from inside the window waits")
{
  struct leg
  {
    char const*        name;
    core::window_state first;
    core::window_state then;
    int                stores;
    bool               faults;
  };
  auto const legs = std::to_array<leg>({
      {"stores switched off",
       {.mode = core::window_mode::open},
       {.mode = core::window_mode::open, .write = false},
       1, false},
      {"stores switched on",
       {.mode = core::window_mode::open, .write = false},
       {.mode = core::window_mode::open},
       0, true },
  });
  for(auto const& one : legs)
  {
    for(bool const live : {false, true})
    {
      CAPTURE(one.name);
      CAPTURE(live);
      rig f{
          {{.name       = "W0",
            .start      = base,
            .size       = 0x1'0000,
            .store      = core::window_store::routed,
            .executable = true}},
          live};
      f.put16(base, {0x6008, 0x6018, 0xbe00});
      f.window().set_state(one.first);
      std::vector<core::watch_hit> hits;
      auto const                   watch = f.target->add_watch(
          base + 0x2000, 4, core::watch_kind::write, [&](core::watch_hit const& hit) {
            hits.push_back(hit);
            return core::watch_action::resume;
          });
      f.gater->on_data_write = [&](window_gater& model) { model.windows[0]->set_state(one.then); };
      f.set("r0", 0x55);
      f.set("r1", data_reg);
      f.set("r3", base + 0x2000);
      auto const stopped = f.run_from(base);
      CHECK(
          stopped.reason
          == (one.faults ? popcorn::stop_reason::fault : popcorn::stop_reason::user));
      CHECK(f.gater->memory_writes == one.stores);
      CHECK(hits.size() == (one.faults ? 0u : 1u));
    }
  }
}

TEST_CASE("popcorn retires code the owner rewrote with wrote, and runs the old code without it")
{
  for(bool const live : {false, true})
  {
    for(bool const call : {true, false})
    {
      CAPTURE(live);
      CAPTURE(call);
      rig f{{exec_window()}, live};
      f.put16(base, {0x6008, 0x3401, 0x3a01, 0xd1fb, 0xbe00});
      f.window().set_state(open_exec());
      f.gater->on_data_write = [&](window_gater& model) {
        f.gater->on_data_write = {};
        auto const bytes       = model.windows[0]->bytes();
        bytes[2]               = std::byte{0x02};
        if(call)
        {
          model.windows[0]->wrote(2, 2);
        }
      };
      f.set("r1", data_reg);
      f.set("r2", 5);
      f.set("r4", 0);
      CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
      CHECK(f.reg("r4") == (call ? 9u : 5u));
    }
  }
}

TEST_CASE("popcorn retires translated code at once when wrote is called between runs")
{
  rig f{{exec_window()}};
  f.put16(base, {0x2001, 0xbe00});
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 1);
  f.window().bytes()[0] = std::byte{0x02};
  f.window().wrote(0, 2);
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 2);
  CHECK_THROWS_AS(f.window().wrote(0xfffe, 4), popcorn::config_error);
}

TEST_CASE("popcorn keeps the slice running when a non-executable window is rewritten")
{
  rig f{{request("W0")}};
  f.put16(sram_code, {0x6008, 0x3a01, 0xd1fc, 0xbe00});
  int calls              = 0;
  f.gater->on_data_write = [&](window_gater& model) {
    ++calls;
    model.windows[0]->wrote(0, 16);
  };
  f.set("r1", data_reg);
  f.set("r2", 528);
  auto const before = core::machine_internals::counters(*f.target).engine_runs;
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  CHECK(calls == 528);
  CHECK(core::machine_internals::counters(*f.target).engine_runs - before <= 2);
}

TEST_CASE("popcorn gives a routed window byte, halfword and word stores, with the initiator")
{
  using popcorn::initiator;
  rig f{{{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed}}};
  f.window().set_state({.mode = core::window_mode::open});
  f.put16(sram_code, {0x6008, 0x8008, 0x7008, 0xbe00});
  f.set("r0", 0x1234'5678);
  f.set("r1", base + 0x20);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  using store = window_gater::seen_store;
  CHECK(
      f.gater->stores
      == std::vector<store>{
          {base + 0x20, 4, 0x1234'5678, initiator::cpu},
          {base + 0x20, 2, 0x5678,      initiator::cpu},
          {base + 0x20, 1, 0x78,        initiator::cpu}
  });
  CHECK(f.target->mem().read(base + 0x20, 4).value() == 0);
  auto& services = core::machine_internals::services(*f.target);
  CHECK(services.write(base + 0x30, 4, 9, initiator::dma).has_value());
  CHECK(f.gater->stores.back() == store{base + 0x30, 4, 9, initiator::dma});
  f.gater->store_error = popcorn::bus_error::denied;
  CHECK(services.write(base + 0x30, 4, 9, initiator::dma).error() == popcorn::bus_error::denied);
  f.set("r1", base + 0x20);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::fault);
}

TEST_CASE("popcorn reports a load of a watched range once, before the load reads its bytes")
{
  using popcorn::initiator;
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{request("W0")}, live};
    f.window().set_state({.mode = core::window_mode::open});
    REQUIRE(f.target->mem().write(base + 0x44, 4, 0x1111).has_value());
    f.window().watch_loads(0x40, 0x10, true);
    f.window().watch_loads(0x40, 0x10, true);
    f.gater->on_load = [&](window_gater& model) {
      model.windows[0]->bytes()[0x44] = std::byte{0x99};
    };
    f.put(sram_code, {0x08, 0x68, 0x00, 0xbe});
    f.set("r1", base + 0x44);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r0") == 0x1199);
    CHECK(f.gater->loads.size() == 1);
    CHECK(f.gater->loads[0].addr == base + 0x44);
    CHECK(f.gater->loads[0].by == initiator::cpu);
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.read(base + 0x40, 4, initiator::dma).has_value());
    CHECK(f.gater->loads.size() == 2);
    CHECK(f.gater->loads[1].by == initiator::dma);
    CHECK(f.target->mem().read(base + 0x44, 4).has_value());
    CHECK(f.gater->loads.size() == 2);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.gater->loads.size() == 3);
    f.window().set_state({});
    f.set("r1", base + 0x44);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::fault);
    CHECK(f.gater->loads.size() == 3);
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.gater->loads.size() == 4);
    f.window().set_state({.mode = core::window_mode::floating});
    f.gater->loads.clear();
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.gater->loads.empty());
    f.window().watch_loads(0x40, 0x10, false);
    f.window().set_state({.mode = core::window_mode::open});
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.gater->loads.empty());
    CHECK(core::machine_internals::run(*f.target).page_hooks.leases() == 0);
  }
}

TEST_CASE("popcorn lets a model remove its load watch from inside the callback")
{
  rig f{{request("W0")}};
  f.window().set_state({.mode = core::window_mode::open});
  f.window().watch_loads(0x40, 0x10, true);
  f.gater->on_load = [&](window_gater& model) { model.windows[0]->watch_loads(0x40, 0x10, false); };
  f.put(sram_code, {0x08, 0x68, 0x00, 0xbe});
  f.set("r1", base + 0x44);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  CHECK(f.gater->loads.size() == 1);
  CHECK_THROWS_AS(f.window().watch_loads(0xffff, 4, true), popcorn::config_error);
}

TEST_CASE(
    "popcorn floats a window: zeros for the guest and DMA, bytes for the debugger, stores dropped")
{
  using popcorn::initiator;
  std::vector<core::log_record> logs;
  rig                           f{{request("W0")}};
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logs.push_back(record); });
  REQUIRE(f.target->mem().write(base + 0x40, 4, 0xaaaaaaaa).has_value());
  f.window().set_state({.mode = core::window_mode::floating});
  CHECK(f.gate().applied == core::window_mode::floating);
  f.put(sram_code, {0x08, 0x68, 0x00, 0xbe, 0x08, 0x60, 0x00, 0xbe});
  f.set("r1", base + 0x40);
  f.set("r0", 0x77);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 0);
  f.set("r0", 0x77);
  f.set("pc", sram_code + 4);
  CHECK(
      f.target->run_slice({.wall_budget = std::chrono::seconds{5}}).stopped->reason
      == popcorn::stop_reason::user);
  auto& services = core::machine_internals::services(*f.target);
  CHECK(services.read(base + 0x40, 4, initiator::dma).value() == 0);
  CHECK(services.write(base + 0x40, 4, 5, initiator::dma).has_value());
  CHECK(f.target->mem().read(base + 0x40, 4).value() == 0xaaaaaaaa);
  CHECK(
      std::ranges::count_if(
          logs,
          [](auto const& record) {
            return record.kind == core::log_kind::model_warning and record.peripheral == "W0";
          })
      == 1);
  CHECK(logs.front().message.contains("TESTDEV"));
  f.window().set_state({.mode = core::window_mode::open});
  f.set("r1", base + 0x40);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 0xaaaaaaaa);
  f.window().set_state({.mode = core::window_mode::floating});
  f.window().set_state({});
  CHECK(f.gate().applied == core::window_mode::closed);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::fault);
}

TEST_CASE("popcorn raises model_error on a floating window under strict_peripherals")
{
  core::machine_options options;
  options.strict_peripherals = true;
  rig f{{request("W0")}, false, std::move(options)};
  f.window().set_state({.mode = core::window_mode::floating});
  auto& services = core::machine_internals::services(*f.target);
  CHECK_THROWS_AS(
      std::ignore = services.read(base + 0x40, 4, popcorn::initiator::dma), popcorn::model_error);
}

TEST_CASE("popcorn records a refused store of a window as the fault of an unmapped store")
{
  constexpr popcorn::address unmapped = 0x6100'0000;
  struct setup
  {
    char const*          name;
    core::window_request declared;
    core::window_state   state;
  };
  auto const cases = std::to_array<setup>({
      {"open, stores off",         request("W0"),                                            {.mode = core::window_mode::open, .write = false}},
      {"open, fault store",
       {.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::fault},
       {.mode = core::window_mode::open}                                                                                                      },
      {"open, routed, stores off",
       {.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed},
       {.mode = core::window_mode::open, .write = false}                                                                                      },
  });
  for(auto const& one : cases)
  {
    CAPTURE(one.name);
    rig f{{one.declared}};
    f.put16(sram_code, {0x6008, 0xbe00});
    f.window().set_state(one.state);
    f.set("r1", unmapped);
    auto const away = f.run_from(sram_code);
    f.set("r1", base + 0x40);
    auto const refused = f.run_from(sram_code);
    CHECK(refused.reason == popcorn::stop_reason::fault);
    REQUIRE(refused.fault.has_value());
    REQUIRE(away.fault.has_value());
    CHECK(refused.fault->kind == away.fault->kind);
    CHECK(refused.fault->status == away.fault->status);
    CHECK(refused.fault->detail == away.fault->detail);
    CHECK(refused.fault->fault_address == base + 0x40);
    CHECK(f.gater->memory_writes == 0);
  }
}

TEST_CASE("popcorn stops at the address of a routed store its model refuses")
{
  rig f{{{.name = "W0", .start = base, .size = 0x1'0000, .store = core::window_store::routed}}};
  f.window().set_state({.mode = core::window_mode::open});
  f.gater->store_error = popcorn::bus_error::denied;
  f.put16(sram_code, {0x6008, 0xbe00});
  f.set("r1", base + 0x40);
  auto const stopped = f.run_from(sram_code);
  CHECK(stopped.reason == popcorn::stop_reason::fault);
  REQUIRE(stopped.fault.has_value());
  CHECK(stopped.fault->fault_address == base + 0x40);
  CHECK(f.gater->stores.size() == 1);
}

TEST_CASE("popcorn reports a load of every size to the owner before the load reads its bytes")
{
  struct size_case
  {
    std::uint16_t code;
    unsigned      size;
    std::uint32_t loaded;
  };
  for(auto const& one : {
          size_case{0x7808, 1, 0x99  },
          size_case{0x8808, 2, 0x1199},
          size_case{0x6808, 4, 0x1199}
  })
  {
    for(bool const live : {false, true})
    {
      CAPTURE(one.size);
      CAPTURE(live);
      rig f{{request("W0")}, live};
      f.window().set_state({.mode = core::window_mode::open});
      REQUIRE(f.target->mem().write(base + 0x44, 4, 0x1111).has_value());
      f.window().watch_loads(0x40, 0x10, true);
      f.gater->on_load = [&](window_gater& model) {
        model.windows[0]->bytes()[0x44] = std::byte{0x99};
      };
      f.put16(sram_code, {one.code, 0xbe00});
      f.set("r1", base + 0x44);
      CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
      CHECK(f.reg("r0") == one.loaded);
      REQUIRE(f.gater->loads.size() == 1);
      CHECK(f.gater->loads[0].size == one.size);
    }
  }
}

TEST_CASE(
    "popcorn loads and stores a floating window as zeros and drops, with no fault and one report")
{
  rig f{{request("W0")}};
  f.window().set_state({.mode = core::window_mode::floating});
  std::vector<core::watch_hit> hits;
  auto const                   watch = f.target->add_watch(
      base + 0x40, 4, core::watch_kind::access, [&](core::watch_hit const& hit) {
        hits.push_back(hit);
        return core::watch_action::resume;
      });
  std::vector<popcorn::core::trace_record> records;
  auto const                               sink = f.target->add_trace_sink(
      {
          popcorn::core::trace_kind::mem
  },
      [&](std::span<popcorn::core::trace_record const> batch) {
        records.insert(records.end(), batch.begin(), batch.end());
      },
      {{.name = "code", .start = sram_code, .size = 0x20}});
  f.put16(sram_code, {0x6808, 0x6008, 0xbe00});
  f.set("r0", 0x77);
  f.set("r1", base + 0x40);
  auto const stopped = f.run_from(sram_code);
  CHECK(stopped.reason == popcorn::stop_reason::user);
  CHECK_FALSE(stopped.fault.has_value());
  CHECK(f.reg("r0") == 0);
  auto const at_window = static_cast<std::size_t>(std::ranges::count_if(
      records, [](auto const& record) { return record.payload[1] == base + 0x40; }));
  REQUIRE(hits.size() == 2);
  CHECK_FALSE(hits[0].write);
  CHECK(hits[0].value == 0);
  CHECK(hits[1].write);
  CHECK(at_window == 2);
}

TEST_CASE(
    "popcorn counts a floating window under its own name whatever raz_wi ranges and windows exist")
{
  struct layout
  {
    char const*                         name;
    std::vector<popcorn::address_range> raz;
    std::vector<core::window_request>   windows;
    std::string                         floating;
  };
  auto const second =
      core::window_request{.name = "W1", .start = base + 0x10'0000, .size = 0x1'0000};
  auto const cases = std::to_array<layout>({
      {"no raz_wi",                                               {}, {request("W0")}, "W0"},
      {"two raz_wi",
       {{.name = "A", .start = 0x7000'0000, .size = 0x1000},
        {.name = "", .start = 0x7100'0000, .size = 0x1000}},
       {request("W0")},
       "W0"                                                                                },
      {"a window declared after two raz_wi, the second floating",
       {{.name = "A", .start = 0x7000'0000, .size = 0x1000},
        {.name = "A", .start = 0x7100'0000, .size = 0x1000}},
       {request("W0"), second},
       "W1"                                                                                },
  });
  for(auto const& one : cases)
  {
    CAPTURE(one.name);
    core::machine_options options;
    options.raz_wi = one.raz;
    rig f{one.windows, false, std::move(options)};
    f.target->enable_coverage(
        {
            {.name = "code", .start = sram_code, .size = 0x20}
    },
        true);
    auto const index = one.floating == "W0" ? std::size_t{0} : std::size_t{1};
    f.window(index).set_state({.mode = core::window_mode::floating});
    auto const at = one.floating == "W0" ? base : second.start;
    f.put16(sram_code, {0x6808, 0x6008, 0xbe00});
    f.set("r1", at + 0x40);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.read(at + 0x40, 4, popcorn::initiator::dma).has_value());
    CHECK(services.write(at + 0x44, 4, 1, popcorn::initiator::dma).has_value());
    auto const found = f.target->coverage().unmodelled;
    REQUIRE(found.size() == 2);
    for(auto const& access : found)
    {
      CHECK(access.peripheral == one.floating);
      CHECK(access.offset == 0x40);
      CHECK(access.reason == core::unmodelled_reason::raz_wi);
      CHECK(access.hits == 1);
    }
    CHECK(found[0].write != found[1].write);
  }
}

TEST_CASE(
    "popcorn floats a window under the PC at the store that made the change and "
    "faults on the next fetch")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put16(base, {0x6008, 0x3a01, 0xd1fc, 0xbe00});
    f.window().set_state(open_exec());
    int calls              = 0;
    f.gater->on_data_write = [&](window_gater& model) {
      if(++calls == 3)
      {
        model.windows[0]->set_state({.mode = core::window_mode::floating});
        CHECK(model.windows[0]->state().mode == core::window_mode::floating);
      }
    };
    f.set("r1", data_reg);
    f.set("r2", 10);
    auto const stopped = f.run_from(base);
    CHECK(stopped.reason == popcorn::stop_reason::fault);
    CHECK(calls == 3);
    CHECK(f.reg("r2") == 8);
    CHECK(f.gate().applied == core::window_mode::floating);
    REQUIRE(f.target->mem().write(base + 0x40, 4, 0xaaaa'aaaa).has_value());
    f.put16(sram_code, {0x6808, 0xbe00});
    f.set("r0", 0x77);
    f.set("r1", base + 0x40);
    auto const loaded = f.run_from(sram_code);
    CHECK(loaded.reason == popcorn::stop_reason::user);
    CHECK_FALSE(loaded.fault.has_value());
    CHECK(f.reg("r0") == 0);
  }
}

TEST_CASE(
    "popcorn leaves the machine reusable and writes one cut record when a close ends the "
    "slice mid block")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put16(base, {0x6008, 0xbf00, 0xbf00, 0xbf00, 0xbe00});
    f.window().set_state(open_exec());
    std::size_t cuts = 0;
    auto const  sink = f.target->add_trace_sink(
        {
            popcorn::core::trace_kind::block, popcorn::core::trace_kind::cut
    },
        [&](std::span<popcorn::core::trace_record const> batch) {
          cuts += static_cast<std::size_t>(std::ranges::count_if(batch, [](auto const& record) {
            return record.kind == popcorn::core::trace_kind::cut;
          }));
        },
        {{.name = "window", .start = base, .size = 0x20}});
    f.gater->on_data_write = [&](window_gater& model) { model.windows[0]->set_state({}); };
    f.set("r1", data_reg);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::fault);
    CHECK(cuts == 1);
    f.gater->on_data_write = {};
    f.window().set_state(open_exec());
    f.set("r2", 0);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  }
}

TEST_CASE("popcorn reports a watched load only when the state the engine serves lets it read")
{
  struct leg
  {
    char const*          name;
    core::window_state   state;
    bool                 reports;
    popcorn::stop_reason reason;
  };
  using core::window_mode;
  auto const legs = std::to_array<leg>({
      {"closed",         {},                                         false, popcorn::stop_reason::fault},
      {"outside extent",
       {.mode = window_mode::open, .first = 0x2000, .size = 0x1000},
       false,                                                               popcorn::stop_reason::fault},
      {"reads off",      {.mode = window_mode::open, .read = false}, false, popcorn::stop_reason::fault},
      {"floating",       {.mode = window_mode::floating},            false, popcorn::stop_reason::user },
      {"open",           {.mode = window_mode::open},                true,  popcorn::stop_reason::user },
  });
  for(auto const& one : legs)
  {
    for(bool const live : {false, true})
    {
      CAPTURE(one.name);
      CAPTURE(live);
      rig f{{request("W0")}, live};
      f.window().watch_loads(0x40, 0x10, true);
      f.window().set_state(one.state);
      f.put16(sram_code, {0x6808, 0xbe00});
      f.set("r1", base + 0x40);
      CHECK(f.run_from(sram_code).reason == one.reason);
      CHECK(f.gater->loads.size() == (one.reports ? 1u : 0u));
    }
  }
}

TEST_CASE("popcorn reports a watched load by the state the engine serves while a change waits")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{exec_window()}, live};
    f.put16(base, {0x6008, 0x6823, 0xbe00});
    f.window().set_state(open_exec());
    f.window().watch_loads(0x40, 0x10, true);
    f.gater->on_data_write = [&](window_gater& model) {
      model.windows[0]->set_state({.mode = core::window_mode::open, .read = false});
    };
    f.set("r1", data_reg);
    f.set("r4", base + 0x40);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.gater->loads.size() == 1);
  }
}

TEST_CASE("popcorn reports no load that crosses the end of a watched window")
{
  for(bool const adjacent : {false, true})
  {
    for(bool const live : {false, true})
    {
      CAPTURE(adjacent);
      CAPTURE(live);
      auto requests = std::vector<core::window_request>{request("W0")};
      if(adjacent)
      {
        requests.push_back(request("W1", base + 0x1'0000));
      }
      rig f{std::move(requests), live};
      f.window(0).set_state({.mode = core::window_mode::open});
      if(adjacent)
      {
        f.window(1).set_state({.mode = core::window_mode::open});
      }
      f.window(0).watch_loads(0xfff0, 0x10, true);
      f.put16(sram_code, {0x6808, 0xbe00});
      f.set("r1", base + 0xfffe);
      CHECK(
          f.run_from(sram_code).reason
          == (adjacent ? popcorn::stop_reason::user : popcorn::stop_reason::fault));
      CHECK(f.gater->loads.empty());
      f.set("r1", base + 0xfffc);
      CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
      CHECK(f.gater->loads.size() == 1);
    }
  }
}

TEST_CASE("popcorn reports a load that starts below a watched range and overlaps it")
{
  using popcorn::initiator;
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{request("W0")}, live};
    f.window().set_state({.mode = core::window_mode::open});
    f.window().watch_loads(0x40, 0x10, true);
    f.put16(sram_code, {0x6808, 0xbe00});
    f.set("r1", base + 0x3e);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    REQUIRE(f.gater->loads.size() == 1);
    CHECK(f.gater->loads[0].addr == base + 0x3e);
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.read(base + 0x3c, 4, initiator::dma).has_value());
    CHECK(services.read(base + 0x3e, 2, initiator::dma).has_value());
    CHECK(f.gater->loads.size() == 1);
    CHECK(services.read(base + 0x40, 2, initiator::dma).has_value());
    CHECK(f.gater->loads.size() == 2);
  }
}

TEST_CASE("popcorn hooks only the pages of a 4096-byte watched range in a 64 MB window")
{
  rig   f{{request("W0", base, 0x400'0000)}};
  auto& run = core::machine_internals::run(*f.target);
  f.window().set_state({.mode = core::window_mode::open});
  CHECK(f.target->controller_watch_hooks() == 0);
  f.window().watch_loads(0x100'0000, 0x1000, true);
  CHECK(f.target->controller_watch_hooks() == 1);
  auto const page = run.page_hooks.page_bytes();
  REQUIRE(run.controller_pages.size() == 1);
  auto const& [key, held] = *run.controller_pages.begin();
  CHECK(key.second == (0x100'0000 - 7) / page);
  CHECK(held.last_page == (0x100'0000 + 0xfff) / page);
}

TEST_CASE("popcorn leaves the other watches alone when a model removes its watch in the callback")
{
  rig f{{request("W0")}};
  f.window().set_state({.mode = core::window_mode::open});
  f.window().watch_loads(0x40, 0x10, true);
  f.window().watch_loads(0x800, 0x10, true);
  f.gater->on_load = [](window_gater& model) {
    if(model.loads.back().addr < base + 0x800)
    {
      model.windows[0]->watch_loads(0x40, 0x10, false);
    }
  };
  std::vector<core::watch_hit> hits;
  auto const                   watch =
      f.target->add_watch(base + 0x44, 4, core::watch_kind::read, [&](core::watch_hit const& hit) {
        hits.push_back(hit);
        return core::watch_action::resume;
      });
  f.put16(sram_code, {0x6808, 0x681a, 0xbe00});
  f.set("r1", base + 0x44);
  f.set("r3", base + 0x804);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  REQUIRE(f.gater->loads.size() == 3);
  CHECK(f.gater->loads[0].addr == base + 0x44);
  CHECK(f.gater->loads[1].addr == base + 0x804);
  CHECK(f.gater->loads[2].addr == base + 0x804);
  CHECK(hits.size() == 2);
}

TEST_CASE("popcorn counts two windows floating at the same time under their own names")
{
  rig f{
      {request("W0"), request("W1", base + 0x10'0000)}
  };
  f.target->enable_coverage(
      {
          {.name = "code", .start = sram_code, .size = 0x20}
  },
      true);
  f.window(0).set_state({.mode = core::window_mode::floating});
  f.window(1).set_state({.mode = core::window_mode::floating});
  f.put16(sram_code, {0x6808, 0x681a, 0xbe00});
  f.set("r1", base + 0x40);
  f.set("r3", base + 0x10'0080);
  CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
  auto found = f.target->coverage().unmodelled;
  REQUIRE(found.size() == 2);
  std::ranges::sort(found, {}, &core::unmodelled_access::peripheral);
  CHECK(found[0].peripheral == "W0");
  CHECK(found[0].offset == 0x40);
  CHECK(found[1].peripheral == "W1");
  CHECK(found[1].offset == 0x80);
  auto const& run = core::machine_internals::run(*f.target);
  CHECK(run.window_raz[0]->id != run.window_raz[1]->id);
}

TEST_CASE("popcorn refuses a load watch from the declaring model's factory with the window key")
{
  std::string key;
  auto        options = core::machine_options{};
  options.models.emplace(
      "TESTDEV", [&key](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&) {
        auto model = std::make_shared<window_declarer>(ctx, std::vector{request("W0")});
        try
        {
          model->windows[0]->watch_loads(0, 4, true);
        }
        catch(popcorn::config_error const& error)
        {
          key = error.key();
        }
        return model;
      });
  auto const target = build(std::move(options));
  CHECK(key == "windows[W0].watch_loads");
}

TEST_CASE("popcorn stops a CPU load of a floating window with model_error under strict_peripherals")
{
  core::machine_options options;
  options.strict_peripherals = true;
  rig f{{request("W0")}, false, std::move(options)};
  f.window().set_state({.mode = core::window_mode::floating});
  f.put16(sram_code, {0x6808, 0xbe00});
  f.set("r1", base + 0x40);
  CHECK_THROWS_AS(f.run_from(sram_code), popcorn::model_error);
}

namespace
{
auto view_window(std::string name = "V0") -> core::window_request
{
  return {
      .name       = std::move(name),
      .start      = base,
      .size       = 0x1'0000,
      .executable = true,
      .data_view  = true};
}
}

TEST_CASE("popcorn refuses a load view without data_view, outside the window or while it runs")
{
  rig f{
      {request("W0"),
       {.name = "V0", .start = base + 0x10'0000, .size = 0x1000, .data_view = true}}
  };
  auto&      run    = core::machine_internals::run(*f.target);
  auto const key_of = [](auto&& call) -> std::string {
    try
    {
      call();
    }
    catch(popcorn::config_error const& error)
    {
      return error.key();
    }
    return {};
  };
  CHECK(
      key_of([&] { f.window(0).set_load_view(0, 4, core::load_view::zero); })
      == "windows[W0].load_view");
  CHECK(
      key_of([&] { f.window(1).set_load_view(0, 0, core::load_view::zero); })
      == "windows[V0].load_view");
  CHECK(
      key_of([&] { f.window(1).set_load_view(0xffc, 8, core::load_view::zero); })
      == "windows[V0].load_view");
  CHECK(run.load_views.empty());
  f.window(1).set_state({.mode = core::window_mode::open});
  CHECK_FALSE(run.window_blocks[1]->region->read_gated);
  run.running = true;
  CHECK_THROWS_AS(f.window(1).set_load_view(0, 4, core::load_view::zero), popcorn::machine_running);
  CHECK(run.load_views.empty());
  run.in_handler = true;
  CHECK_NOTHROW(f.window(1).set_load_view(0, 4, core::load_view::zero));
  run.in_handler = false;
  run.running    = false;
  CHECK(run.load_views.size() == 1);
  CHECK(run.window_blocks[1]->region->read_gated);
  CHECK_FALSE(run.window_blocks[0]->region->gate->viewed);
}

TEST_CASE(
    "popcorn answers CPU, DMA and filtered debugger loads of a zero view with 0 and runs its code")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{view_window()}, live};
    f.put16(base, {0x2001, 0x680a, 0xbe00});
    REQUIRE(f.target->mem().write(base + 0x40, 4, 0xaaaa'aaaa).has_value());
    REQUIRE(f.target->mem().write(base + 0x1040, 4, 0xbbbb'bbbb).has_value());
    f.window().set_state(open_exec());
    f.window().set_load_view(0, 0x1000, core::load_view::zero);
    f.set("r1", base + 0x40);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r0") == 1);
    CHECK(f.reg("r2") == 0);
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0);
    CHECK(services.read(base + 0x40, 4, filtered_attrs).value() == 0);
    CHECK(f.target->mem(true).read(base + 0x40, 4).value() == 0);
    CHECK(services.read(base + 0x40, 4, raw_attrs).value() == 0xaaaa'aaaa);
    CHECK(f.target->mem().read(base + 0x40, 4).value() == 0xaaaa'aaaa);
    std::vector<std::byte> dma_block(8);
    CHECK(services.read_block(base + 0x40, dma_block, popcorn::initiator::dma).has_value());
    CHECK(dma_block == std::vector<std::byte>(8));
    CHECK(services.read(base + 0x1040, 4, dma_attrs).value() == 0xbbbb'bbbb);
    f.set("r1", base + 0x1040);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r2") == 0xbbbb'bbbb);
    CHECK(f.gater->viewed.empty());
    f.window().set_load_view(0, 0x1000, core::load_view::normal);
    f.set("r1", base + 0x40);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r2") == 0xaaaa'aaaa);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0xaaaa'aaaa);
    CHECK_FALSE(f.gate().viewed);
  }
}

TEST_CASE(
    "popcorn reports each watched word of a DMA or filtered debugger block read, with and without "
    "a bus filter installed")
{
  using popcorn::initiator;
  for(bool const filtered : {true, false})
  {
    CAPTURE(filtered);
    rig f{{filtered ? view_window() : exec_window()}};
    REQUIRE(core::machine_internals::run(*f.target).memory_filter == filtered);
    f.window().set_state({.mode = core::window_mode::open});
    f.window().watch_loads(0x40, 0x10, true);
    auto&                  services = core::machine_internals::services(*f.target);
    std::vector<std::byte> block(0x20);
    for(auto const attrs : {dma_attrs, filtered_attrs})
    {
      CAPTURE(attrs.by == initiator::dma);
      f.gater->loads.clear();
      REQUIRE(services.read_block(base + 0x38, block, attrs).has_value());
      REQUIRE(f.gater->loads.size() == 4);
      for(std::size_t i = 0; i < 4; ++i)
      {
        CHECK(f.gater->loads[i].addr == base + 0x40 + 4 * i);
        CHECK(f.gater->loads[i].by == attrs.by);
      }
    }
  }
}

TEST_CASE("popcorn applies a load view smaller than a page to its own bytes only")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{view_window()}, live};
    for(std::uint32_t word = 0; word < 4; ++word)
    {
      REQUIRE(
          f.target->mem().write(base + 0x3c + 4 * word, 4, 0x0a0a'0a0au * (word + 1)).has_value());
    }
    f.window().set_state(open_exec());
    f.window().set_load_view(0x40, 8, core::load_view::zero);
    f.put16(sram_code, {0x680a, 0x684b, 0x688c, 0x68cd, 0xbe00});
    f.set("r1", base + 0x3c);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r2") == 0x0a0a'0a0a);
    CHECK(f.reg("r3") == 0);
    CHECK(f.reg("r4") == 0);
    CHECK(f.reg("r5") == 0x2828'2828);
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.read(base + 0x3c, 4, dma_attrs).value() == 0x0a0a'0a0a);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0);
    CHECK(services.read(base + 0x47, 1, dma_attrs).value() == 0);
    CHECK(services.read(base + 0x48, 4, dma_attrs).value() == 0x2828'2828);
  }
}

TEST_CASE(
    "popcorn reports a CPU load a load view answers to a watch and a trace sink, with the view's "
    "value and the load's pc")
{
  for(bool const live : {false, true})
  {
    for(auto const view : {core::load_view::zero, core::load_view::notify})
    {
      CAPTURE(live);
      CAPTURE(static_cast<int>(view));
      rig f{{view_window()}, live};
      REQUIRE(f.target->mem().write(base + 0x40, 4, 0xcccc'cccc).has_value());
      f.window().set_state(open_exec());
      f.window().set_load_view(0x40, 4, view);
      f.gater->view_value                   = 0x5566'7788u;
      auto const                   expected = view == core::load_view::zero ? 0u : 0x5566'7788u;
      std::vector<core::watch_hit> hits;
      auto const                   watch = f.target->add_watch(
          base + 0x40, 4, core::watch_kind::read, [&hits](core::watch_hit const& hit) {
            hits.push_back(hit);
            return core::watch_action::resume;
          });
      std::vector<popcorn::core::trace_record> records;
      auto const                               sink = f.target->add_trace_sink(
          {
              popcorn::core::trace_kind::mem
      },
          [&records](std::span<popcorn::core::trace_record const> batch) {
            records.insert(records.end(), batch.begin(), batch.end());
          },
          {{.name = "code", .start = sram_code, .size = 0x20}});
      f.put16(sram_code, {0x2301, 0x2301, 0x680a, 0xbe00});
      f.set("r1", base + 0x40);
      CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == expected);
      REQUIRE(hits.size() == 1);
      CHECK(hits[0].value == expected);
      CHECK(hits[0].pc == sram_code + 4);
      auto const found = std::ranges::find_if(
          records, [&](auto const& record) { return record.payload[1] == base + 0x40; });
      REQUIRE(found != records.end());
      CHECK(found->payload[0] == sram_code + 4);
      CHECK(found->payload[2] == expected);
      CHECK(
          std::ranges::count_if(
              records, [&](auto const& record) { return record.payload[1] == base + 0x40; })
          == 1);
    }
  }
}

TEST_CASE("popcorn calls on_window_load once per load of a notify view and returns its value")
{
  using popcorn::initiator;
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{view_window()}, live};
    REQUIRE(f.target->mem().write(base + 0x40, 4, 0xcccc'cccc).has_value());
    f.window().set_state(open_exec());
    f.window().watch_loads(0x40, 4, true);
    f.window().set_load_view(0x40, 4, core::load_view::notify);
    f.gater->view_value = 0x1122'3344'5566'7788u;
    f.put16(sram_code, {0x780a, 0x880b, 0x680c, 0xbe00});
    f.set("r1", base + 0x40);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r2") == 0x88);
    CHECK(f.reg("r3") == 0x7788);
    CHECK(f.reg("r4") == 0x5566'7788);
    using seen = window_gater::seen_store;
    CHECK(
        f.gater->viewed
        == std::vector<seen>{
            {base + 0x40, 1, 0, initiator::cpu},
            {base + 0x40, 2, 0, initiator::cpu},
            {base + 0x40, 4, 0, initiator::cpu}
    });
    CHECK(f.gater->loads.empty());
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0x5566'7788);
    CHECK(f.target->mem(true).read(base + 0x40, 2).value() == 0x7788);
    CHECK(f.target->mem().read(base + 0x40, 4).value() == 0xcccc'cccc);
    REQUIRE(f.gater->viewed.size() == 5);
    CHECK(f.gater->viewed[3].by == initiator::dma);
    CHECK(f.gater->viewed[4].by == initiator::debugger);
    CHECK(f.gater->loads.empty());
    f.gater->view_value.reset();
    f.gater->viewed.clear();
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r4") == 0xcccc'cccc);
    CHECK(f.gater->viewed.size() == 3);
    CHECK(f.gater->loads.size() == 3);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0xcccc'cccc);
    CHECK(f.gater->viewed.size() == 4);
    CHECK(f.gater->loads.size() == 4);
  }
}

TEST_CASE("popcorn reports a load a view answers to a watch with the value the guest reads")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{view_window()}, live};
    REQUIRE(f.target->mem().write(base + 0x40, 4, 0xcccc'cccc).has_value());
    f.window().set_state(open_exec());
    f.window().set_load_view(0x40, 4, core::load_view::notify);
    f.gater->view_value = 0x77;
    std::vector<core::watch_hit> hits;
    auto const                   watch = f.target->add_watch(
        base + 0x40, 4, core::watch_kind::read, [&](core::watch_hit const& hit) {
          hits.push_back(hit);
          return core::watch_action::resume;
        });
    f.put16(sram_code, {0x680a, 0xbe00});
    f.set("r1", base + 0x40);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.reg("r2") == 0x77);
    auto& services = core::machine_internals::services(*f.target);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0x77);
    REQUIRE(hits.size() == 2);
    CHECK(hits[0].value == 0x77);
    CHECK(hits[1].value == 0x77);
  }
}

TEST_CASE("popcorn takes a load view change from inside a self-chained loop at the next load")
{
  struct leg
  {
    char const*     name;
    core::load_view first;
    std::uint64_t   sum;
  };
  for(auto const& one : {
          leg{"normal first", core::load_view::normal, 10},
          leg{"zero first",   core::load_view::zero,   5 }
  })
  {
    for(bool const live : {false, true})
    {
      CAPTURE(one.name);
      CAPTURE(live);
      rig f{{view_window()}, live};
      REQUIRE(f.target->mem().write(base + 0x40, 4, 5).has_value());
      f.window().set_state(open_exec());
      f.window().set_load_view(0x40, 4, one.first);
      auto view              = one.first;
      f.gater->on_data_write = [&](window_gater& model) {
        view = view == core::load_view::zero ? core::load_view::normal : core::load_view::zero;
        model.windows[0]->set_load_view(0x40, 4, view);
      };
      f.put16(sram_code, {0x6822, 0x6008, 0x189b, 0x3d01, 0xd1fa, 0xbe00});
      f.set("r1", data_reg);
      f.set("r3", 0);
      f.set("r4", base + 0x40);
      f.set("r5", 3);
      CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
      CHECK(f.gater->data_writes == 3);
      CHECK(f.reg("r3") == one.sum);
    }
  }
}

TEST_CASE("popcorn lets on_window_load end the slice and refuses a window or policy change in it")
{
  using popcorn::initiator;
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig f{{view_window()}, live};
    f.window().set_state(open_exec());
    f.window().set_load_view(0x40, 4, core::load_view::notify);
    f.put16(sram_code, {0x680a, 0x2307, 0xe000, 0xbf00, 0x2401, 0xbe00});
    auto const run = [&] {
      f.set("r1", base + 0x40);
      f.set("r3", 0);
      f.set("r4", 0);
      f.set("pc", sram_code);
      return f.target->run_slice({.wall_budget = std::chrono::seconds{5}});
    };
    SUBCASE("end_slice")
    {
      f.gater->on_view = [](window_gater& model, core::device_window&) {
        model.context->services.end_slice();
        return std::optional<std::uint64_t>{0x42};
      };
      auto const slice = run();
      CHECK_FALSE(slice.stopped.has_value());
      CHECK(f.reg("r2") == 0x42);
      CHECK(f.reg("r3") == 7);
      CHECK(f.reg("r4") == 0);
    }
    SUBCASE("end_after_instruction")
    {
      f.gater->on_view = [](window_gater& model, core::device_window&) {
        model.context->services.end_after_instruction();
        return std::optional<std::uint64_t>{0x43};
      };
      auto const slice = run();
      REQUIRE(slice.stopped.has_value());
      CHECK(slice.stopped->reason == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0x43);
      CHECK(f.reg("r4") == 1);
    }
    SUBCASE("changes")
    {
      using change           = void (*)(core::device_window&, window_gater&);
      auto const changes     = std::to_array<std::pair<char const*, change>>({
          {"set_state",             [](core::device_window& window, window_gater&) { window.set_state({}); }             },
          {"set_load_view",
           [](core::device_window& window,                          window_gater&) {
             window.set_load_view(0x40, 4, core::load_view::zero);
           }                                                                   },
          {"watch_loads",
           [](core::device_window& window,                          window_gater&) { window.watch_loads(0x40, 4, true); }},
          {"memory_policy_changed",
           [](core::device_window&,                                 window_gater& model) {
             model.context->services.memory_policy_changed();
           }                                                                          },
          {"watch_reads",
           [](core::device_window&,                                 window_gater& model) {
             model.context->services.watch_reads(base + 0x8000, 4, true);
           }                                                                          },
      });
      auto&      machine_run = core::machine_internals::run(*f.target);
      auto&      services    = core::machine_internals::services(*f.target);
      for(auto const& [name, call] : changes)
      {
        CAPTURE(name);
        f.gater->on_view = [&](window_gater& model, core::device_window& window) {
          call(window, model);
          return std::optional<std::uint64_t>{};
        };
        auto const generation = machine_run.memory_generation;
        REQUIRE(f.target->mem().write(base + 0x40, 4, 0xcccc'cccc).has_value());
        f.set("r2", 0x5a5a'5a5a);
        CHECK_THROWS_AS(run(), popcorn::model_error);
        CHECK(f.reg("r2") == 0);
        CHECK_THROWS_AS(
            std::ignore = services.read(base + 0x40, 4, initiator::dma), popcorn::model_error);
        CHECK(f.window().state().mode == core::window_mode::open);
        CHECK(machine_run.load_views.size() == 1);
        CHECK(machine_run.load_views[0].view == core::load_view::notify);
        CHECK(machine_run.page_hooks.leases() == 0);
        CHECK(machine_run.memory_generation == generation);
        CHECK(machine_run.window_loading == nullptr);
      }
      f.gater->on_view    = {};
      f.gater->view_value = 0x45;
      auto const slice    = run();
      REQUIRE(slice.stopped.has_value());
      CHECK(slice.stopped->reason == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0x45);
    }
  }
}

TEST_CASE("popcorn reaches a view through the two aligned loads of an unaligned CPU load")
{
  rig f{{view_window()}};
  f.window().set_state(open_exec());
  REQUIRE(f.target->mem().write(base + 0x44, 4, 0xdddd'dddd).has_value());
  f.put16(sram_code, {0x680a, 0xbe00});
  f.gater->view_value = 0x1122'3344;
  auto const load     = [&](popcorn::address at) {
    f.gater->viewed.clear();
    f.set("r1", at);
    f.set("r2", 0x5a5a'5a5a);
    REQUIRE(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    return f.reg("r2");
  };
  f.window().set_load_view(0x40, 4, core::load_view::notify);
  CHECK(load(base + 0x42) == 0xdddd'1122);
  REQUIRE(f.gater->viewed.size() == 1);
  CHECK(f.gater->viewed[0].addr == base + 0x40);
  CHECK(f.gater->viewed[0].size == 4);
  CHECK(load(base + 0x3e) == 0x3344'0000);
  REQUIRE(f.gater->viewed.size() == 1);
  CHECK(f.gater->viewed[0].addr == base + 0x40);
  f.window().set_load_view(0x44, 4, core::load_view::notify);
  CHECK(load(base + 0x42) == 0x3344'1122);
  REQUIRE(f.gater->viewed.size() == 2);
  CHECK(f.gater->viewed[0].addr == base + 0x40);
  CHECK(f.gater->viewed[1].addr == base + 0x44);
  f.window().set_load_view(0x44, 4, core::load_view::normal);
  f.window().set_load_view(0x40, 4, core::load_view::zero);
  CHECK(load(base + 0x42) == 0xdddd'0000);
  CHECK(f.gater->viewed.empty());
}

TEST_CASE("popcorn stores a CPU store to a zero or notify view range in the bytes, no call")
{
  for(auto const view : {core::load_view::zero, core::load_view::notify})
  {
    CAPTURE(view);
    rig f{{view_window()}};
    f.window().set_state(open_exec());
    f.window().set_load_view(0x40, 4, view);
    f.put16(sram_code, {0x600a, 0xbe00});
    f.set("r1", base + 0x40);
    f.set("r2", 0x1234'5678);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.target->mem().read(base + 0x40, 4).value() == 0x1234'5678);
    CHECK(f.gater->viewed.empty());
  }
}

TEST_CASE("popcorn keeps one span per run of a view over 1000 changes")
{
  rig   f{{view_window()}};
  auto& run = core::machine_internals::run(*f.target);
  f.window().set_load_view(0, 4, core::load_view::zero);
  f.window().set_load_view(4, 4, core::load_view::zero);
  CHECK(run.load_views.size() == 1);
  CHECK(run.load_views[0].end - run.load_views[0].first == 8);
  f.window().set_load_view(2, 2, core::load_view::notify);
  CHECK(run.load_views.size() == 3);
  std::size_t most = 0;
  for(std::uint32_t step = 0; step < 1000; ++step)
  {
    f.window().set_load_view(0x100 + (step * 52) % 0xfe00, 0x40, core::load_view::zero);
    most = std::max(most, run.load_views.size());
    f.window().set_load_view(0x100 + (step * 52) % 0xfe00, 0x40, core::load_view::normal);
    most = std::max(most, run.load_views.size());
  }
  CHECK(most == 4);
  CHECK(run.load_views.size() == 3);
  f.window().set_load_view(0, 0x1'0000, core::load_view::normal);
  CHECK(run.load_views.empty());
  CHECK_FALSE(f.gate().viewed);
}

TEST_CASE(
    "silicon asks the firewall before a load view, MPCWM1 before OTFDEC in RM0481 Figure 1, and "
    "popcorn keeps the firewall's page verdict")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig   f{{view_window()}, live, {}, true};
    auto& firewall     = f.gater->firewall;
    firewall.page_from = base;
    REQUIRE(f.target->mem().write(base + 0x40, 4, 0xaaaa'aaaa).has_value());
    REQUIRE(f.target->mem().write(base + 0x80, 4, 0xbbbb'bbbb).has_value());
    REQUIRE(f.target->mem().write(base + 0x1040, 4, 0xcccc'cccc).has_value());
    f.window().set_state(open_exec());
    f.window().set_load_view(0x40, 4, core::load_view::zero);
    f.put16(sram_code, {0x680a, 0xbe00});
    auto const load = [&](popcorn::address at) {
      f.set("r1", at);
      f.set("r2", 0xdead);
      return f.run_from(sram_code).reason;
    };
    SUBCASE("no data filter from the firewall")
    {
      CHECK(load(base + 0x40) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0);
      CHECK(load(base + 0x80) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0xbbbb'bbbb);
      CHECK(firewall.memory_calls == 2);
    }
    SUBCASE("a firewall refusal over the view")
    {
      firewall.page       = {.filter_data = true};
      firewall.deny_first = base;
      firewall.deny_end   = base + 0x100;
      firewall.deny_reads = true;
      CHECK(load(base + 0x40) == popcorn::stop_reason::fault);
      CHECK(load(base + 0x80) == popcorn::stop_reason::fault);
      CHECK(load(base + 0x1040) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0xcccc'cccc);
      auto& services = core::machine_internals::services(*f.target);
      CHECK(services.read(base + 0x40, 4, dma_attrs).error() == popcorn::bus_error::denied);
      CHECK(services.read(base + 0x80, 4, dma_attrs).error() == popcorn::bus_error::denied);
      core::memory_grant grant{};
      CHECK(services.read(base + 0x40, 4, dma_attrs, grant).error() == popcorn::bus_error::denied);
    }
    SUBCASE("a firewall read-zero over a notify view calls no owner")
    {
      firewall.page       = {.filter_data = true};
      firewall.deny_first = base;
      firewall.deny_end   = base + 0x100;
      firewall.deny_reads = true;
      firewall.verdict    = popcorn::periph::bus_verdict::read_zero_write_ignore;
      f.window().set_load_view(0x40, 4, core::load_view::notify);
      f.window().set_load_view(0x1040, 4, core::load_view::notify);
      f.gater->view_value = 0x77;
      auto& services      = core::machine_internals::services(*f.target);
      CHECK(load(base + 0x40) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0);
      CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0);
      CHECK(f.target->mem(true).read(base + 0x40, 4).value() == 0);
      CHECK(f.gater->viewed.empty());
      CHECK(load(base + 0x1040) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0x77);
      CHECK(services.read(base + 0x1040, 4, dma_attrs).value() == 0x77);
      CHECK(f.gater->viewed.size() == 2);
    }
    SUBCASE("a firewall fetch refusal on the view's page")
    {
      firewall.page = {.deny_fetch = true};
      f.put16(base, {0x2001, 0xbe00});
      CHECK(load(base + 0x40) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0);
      f.set("r0", 0);
      CHECK(f.run_from(base).reason == popcorn::stop_reason::fault);
      CHECK(f.reg("r0") == 0);
    }
  }
}

TEST_CASE(
    "popcorn faults a CPU load or store of a closed or out-of-extent window page and a load of an "
    "unreadable one under a firewall read-zero verdict, as a host access does")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig   f{{view_window()}, live, {}, true};
    auto& firewall       = f.gater->firewall;
    auto& services       = core::machine_internals::services(*f.target);
    firewall.page_from   = base;
    firewall.page        = {.filter_data = true};
    firewall.deny_first  = base;
    firewall.deny_end    = base + 0x1'0000;
    firewall.deny_reads  = true;
    firewall.deny_writes = true;
    firewall.verdict     = popcorn::periph::bus_verdict::read_zero_write_ignore;
    REQUIRE(f.target->mem().write(base + 0x40, 4, 0xaaaa'aaaa).has_value());
    REQUIRE(f.target->mem().write(base + 0x1040, 4, 0xaaaa'aaaa).has_value());
    f.put16(sram_code, {0x680a, 0xbe00});
    f.put16(sram_code + 0x10, {0x600a, 0xbe00});
    auto const load = [&](popcorn::address at) {
      f.set("r1", at);
      f.set("r2", 0xdead);
      return f.run_from(sram_code).reason;
    };
    auto const store = [&](popcorn::address at) {
      f.set("r1", at);
      f.set("r2", 0x1234'5678);
      return f.run_from(sram_code + 0x10).reason;
    };
    auto const stored = [&](popcorn::address at) { return f.target->mem().read(at, 4).value(); };
    SUBCASE("open: the firewall reads zero and drops the store")
    {
      f.window().set_state(open_exec());
      CHECK(load(base + 0x40) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0);
      CHECK(store(base + 0x40) == popcorn::stop_reason::user);
      CHECK(stored(base + 0x40) == 0xaaaa'aaaa);
      CHECK(firewall.memory_calls == 2);
    }
    SUBCASE("closed: unmapped, the firewall never asked")
    {
      CHECK(load(base + 0x40) == popcorn::stop_reason::fault);
      CHECK(store(base + 0x40) == popcorn::stop_reason::fault);
      CHECK(stored(base + 0x40) == 0xaaaa'aaaa);
      CHECK(firewall.memory_calls == 0);
      CHECK(services.read(base + 0x40, 4, dma_attrs).error() == popcorn::bus_error::unmapped);
    }
    SUBCASE("outside the extent: unmapped, inside it the firewall")
    {
      f.window().set_state({.mode = core::window_mode::open, .first = 0, .size = 0x1000});
      CHECK(load(base + 0x1040) == popcorn::stop_reason::fault);
      CHECK(store(base + 0x1040) == popcorn::stop_reason::fault);
      CHECK(stored(base + 0x1040) == 0xaaaa'aaaa);
      CHECK(firewall.memory_calls == 0);
      CHECK(services.read(base + 0x1040, 4, dma_attrs).error() == popcorn::bus_error::unmapped);
      CHECK(firewall.memory_calls == 0);
      CHECK(load(base + 0x40) == popcorn::stop_reason::user);
      CHECK(f.reg("r2") == 0);
      CHECK(firewall.memory_calls == 1);
    }
    SUBCASE("open without read: a load unmapped, a store to the firewall")
    {
      f.window().set_state({.mode = core::window_mode::open, .read = false});
      CHECK(load(base + 0x40) == popcorn::stop_reason::fault);
      CHECK(firewall.memory_calls == 0);
      CHECK(services.read(base + 0x40, 4, dma_attrs).error() == popcorn::bus_error::unmapped);
      CHECK(firewall.memory_calls == 0);
      CHECK(store(base + 0x40) == popcorn::stop_reason::user);
      CHECK(stored(base + 0x40) == 0xaaaa'aaaa);
      CHECK(firewall.memory_calls == 1);
    }
  }
}

namespace
{
enum class store_target : std::uint8_t
{
  sram,
  direct,
  routed,
  unwritable,
};

constexpr popcorn::address filtered_sram = 0x2000'8040;

struct store_rig
{
  rig                                      f;
  popcorn::address                         at;
  std::vector<core::watch_hit>             hits{};
  std::vector<popcorn::core::trace_record> records{};
  std::optional<core::hook_handle>         watch{};
  std::optional<core::hook_handle>         sink{};

  store_rig(store_target target, bool live, core::watch_action action = core::watch_action::resume)
      : f{{{.name       = "W0",
            .start      = base,
            .size       = 0x1'0000,
            .store      = target == store_target::routed ? core::window_store::routed
                                                         : core::window_store::direct,
            .executable = true}},
          live,
          {},
          true,
          true},
        at{target == store_target::sram ? filtered_sram : base + 0x40}
  {
    auto& firewall     = f.gater->firewall;
    firewall.page_from = filtered_sram & ~0xfffu;
    firewall.page      = {.filter_data = true};
    f.window().set_state(
        {.mode = core::window_mode::open, .write = target != store_target::unwritable});
    REQUIRE(f.target->mem().write(at, 4, 0xaaaa'aaaa).has_value());
    REQUIRE(f.target->mem().write(at + 4, 4, 0xbbbb'bbbb).has_value());
    watch = f.target->add_watch(
        at, 8, core::watch_kind::access, [this, action](core::watch_hit const& hit) {
          hits.push_back(hit);
          return action;
        });
    sink = f.target->add_trace_sink(
        {
            popcorn::core::trace_kind::mem
    },
        [this](std::span<popcorn::core::trace_record const> batch) {
          records.insert(records.end(), batch.begin(), batch.end());
        },
        {{.name = "code", .start = sram_code, .size = 0x40}});
  }

  void refuse(popcorn::address first, popcorn::address end, popcorn::periph::bus_verdict verdict)
  {
    auto& firewall       = f.gater->firewall;
    firewall.deny_first  = first;
    firewall.deny_end    = end;
    firewall.deny_reads  = true;
    firewall.deny_writes = true;
    firewall.verdict     = verdict;
  }

  auto store(std::uint16_t insn, popcorn::address to, std::uint32_t value, std::size_t lead = 0)
      -> popcorn::stop
  {
    std::vector<std::uint16_t> code(lead, 0x2301);
    code.push_back(insn);
    code.push_back(0xbe00);
    f.put16(sram_code, code);
    f.set("r1", to);
    f.set("r2", value);
    return f.run_from(sram_code);
  }

  [[nodiscard]] auto traced_pc(popcorn::address at, bool write) const
      -> std::optional<popcorn::address>
  {
    auto const found = std::ranges::find_if(records, [&](auto const& record) {
      return record.payload[1] == at
         and ((record.flags & popcorn::core::trace_write_flag) != 0) == write;
    });
    if(found == records.end())
    {
      return std::nullopt;
    }
    return static_cast<popcorn::address>(found->payload[0]);
  }

  [[nodiscard]] auto traced(popcorn::address from, bool write) const -> std::ptrdiff_t
  {
    return std::ranges::count_if(records, [&](auto const& record) {
      return record.payload[1] >= from
         and record.payload[1] < from + 8
         and ((record.flags & popcorn::core::trace_write_flag) != 0) == write;
    });
  }
};
}

TEST_CASE(
    "popcorn reports a CPU store to a watched word as a DMA store, once when allowed or read-zero, "
    "never when refused with a bus error or by the owner, on SRAM and every window kind")
{
  using popcorn::periph::bus_verdict;
  using enum store_target;
  struct leg
  {
    store_target target;
    bus_verdict  verdict;
    bool         owner_refuses{};
  };
  std::vector<leg> legs;
  for(auto const target : {sram, direct, routed, unwritable})
  {
    for(auto const verdict :
        {bus_verdict::allow, bus_verdict::read_zero_write_ignore, bus_verdict::bus_error})
    {
      legs.push_back({target, verdict});
    }
  }
  legs.push_back({routed, bus_verdict::allow, true});
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    for(auto const& one : legs)
    {
      for(std::size_t const lead : {0u, 2u})
      {
        CAPTURE(static_cast<int>(one.target));
        CAPTURE(one.verdict);
        CAPTURE(one.owner_refuses);
        CAPTURE(lead);
        store_rig r{one.target, live};
        auto&     firewall = r.f.gater->firewall;
        auto&     services = core::machine_internals::services(*r.f.target);
        r.refuse(r.at, r.at + 4, one.verdict);
        if(one.owner_refuses)
        {
          r.f.gater->store_error = popcorn::bus_error::denied;
        }
        auto const done     = one.verdict == bus_verdict::read_zero_write_ignore
                           or (one.verdict == bus_verdict::allow
                               and one.target != unwritable
                               and not one.owner_refuses);
        auto const reported = done;
        auto const lands =
            one.verdict == bus_verdict::allow and (one.target == sram or one.target == direct);
        auto const calls      = one.target == routed and one.verdict == bus_verdict::allow ? 1 : 0;
        firewall.memory_calls = 0;
        auto const cpu        = r.store(0x600a, r.at, 0x1234'5678, lead);
        auto const store_pc   = sram_code + 2 * lead;
        CHECK((cpu.reason == popcorn::stop_reason::user) == done);
        CHECK(firewall.memory_calls == 1);
        CHECK(r.f.gater->memory_writes == calls);
        CHECK(r.f.target->mem().read(r.at, 4).value() == (lands ? 0x1234'5678u : 0xaaaa'aaaau));
        REQUIRE(r.hits.size() == (reported ? 1u : 0u));
        if(reported)
        {
          CHECK(r.hits[0].value == 0x1234'5678);
          CHECK(r.hits[0].by == popcorn::initiator::cpu);
          CHECK(r.hits[0].pc == store_pc);
          CHECK(r.traced_pc(r.at, true) == store_pc);
        }
        CHECK(r.traced(r.at, true) == (reported ? 1 : 0));

        REQUIRE(r.f.target->mem().write(r.at, 4, 0xaaaa'aaaa).has_value());
        r.hits.clear();
        firewall.memory_calls    = 0;
        r.f.gater->memory_writes = 0;
        auto const dma           = services.write(r.at, 4, 0x1234'5678, dma_attrs);
        CHECK(dma.has_value() == done);
        CHECK(firewall.memory_calls == 1);
        CHECK(r.f.gater->memory_writes == calls);
        CHECK(r.f.target->mem().read(r.at, 4).value() == (lands ? 0x1234'5678u : 0xaaaa'aaaau));
        REQUIRE(r.hits.size() == (reported ? 1u : 0u));
        if(reported)
        {
          CHECK(r.hits[0].value == 0x1234'5678);
          CHECK(r.hits[0].by == popcorn::initiator::dma);
        }
      }
    }
  }
}

TEST_CASE(
    "popcorn takes the BusFault of a store the firewall refuses with a bus error under a "
    "stopping write watch, on SRAM and a routed window")
{
  for(bool const live : {false, true})
  {
    for(auto const target : {store_target::sram, store_target::routed})
    {
      CAPTURE(live);
      CAPTURE(static_cast<int>(target));
      store_rig r{target, live, core::watch_action::stop};
      r.refuse(r.at, r.at + 4, popcorn::periph::bus_verdict::bus_error);
      auto const stopped = r.store(0x600a, r.at, 0x1234'5678, 2);
      CHECK(stopped.reason == popcorn::stop_reason::fault);
      REQUIRE(stopped.fault.has_value());
      CHECK(stopped.where.pc == sram_code + 4);
      CHECK(r.hits.empty());
      CHECK(r.f.gater->memory_writes == 0);
      CHECK(r.f.target->mem().read(r.at, 4).value() == 0xaaaa'aaaa);
    }
  }
}

TEST_CASE(
    "popcorn traces a CPU load and store the firewall reads as zero, and none it refuses "
    "with a bus error")
{
  using popcorn::periph::bus_verdict;
  for(bool const live : {false, true})
  {
    for(auto const verdict : {bus_verdict::read_zero_write_ignore, bus_verdict::bus_error})
    {
      CAPTURE(live);
      CAPTURE(verdict);
      store_rig r{store_target::sram, live};
      r.refuse(r.at, r.at + 4, verdict);
      auto const zero = verdict == bus_verdict::read_zero_write_ignore;
      std::ignore     = r.store(0x600a, r.at, 0x1234'5678, 2);
      std::ignore     = r.store(0x680a, r.at, 0, 3);
      CHECK(r.traced(r.at, true) == (zero ? 1 : 0));
      CHECK(r.traced(r.at, false) == (zero ? 1 : 0));
      if(zero)
      {
        auto const load = std::ranges::find_if(r.records, [&](auto const& record) {
          return record.payload[1] == r.at
             and (record.flags & popcorn::core::trace_write_flag) == 0;
        });
        REQUIRE(load != r.records.end());
        CHECK(load->payload[2] == 0);
        auto const stored = std::ranges::find_if(r.records, [&](auto const& record) {
          return record.payload[1] == r.at
             and (record.flags & popcorn::core::trace_write_flag) != 0;
        });
        REQUIRE(stored != r.records.end());
        CHECK(stored->payload[2] == 0x1234'5678);
        CHECK(stored->payload[0] == sram_code + 4);
        CHECK(load->payload[0] == sram_code + 6);
      }
    }
  }
}

TEST_CASE(
    "popcorn reports the read-zero bytes of an unaligned CPU store one by one and no whole "
    "store, the whole store once when every byte is allowed")
{
  using popcorn::periph::bus_verdict;
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    store_rig r{store_target::sram, live};
    REQUIRE(r.store(0x600a, r.at + 2, 0x1122'3344).reason == popcorn::stop_reason::user);
    REQUIRE(r.hits.size() == 1);
    CHECK(r.hits[0].addr == r.at + 2);
    CHECK(r.hits[0].size == 4);
    CHECK(r.f.target->mem().read(r.at, 4).value() == 0x3344'aaaa);
    CHECK(r.f.target->mem().read(r.at + 4, 4).value() == 0xbbbb'1122);

    store_rig refused{store_target::sram, live};
    refused.refuse(refused.at + 3, refused.at + 4, bus_verdict::read_zero_write_ignore);
    REQUIRE(
        refused.store(0x600a, refused.at + 2, 0x1122'3344, 2).reason == popcorn::stop_reason::user);
    REQUIRE(refused.hits.size() == 1);
    CHECK(refused.hits[0].addr == refused.at + 3);
    CHECK(refused.hits[0].size == 1);
    CHECK(refused.hits[0].value == 0x33);
    CHECK(refused.hits[0].pc == sram_code + 4);
    CHECK(refused.traced_pc(refused.at + 3, true) == sram_code + 4);
    CHECK(refused.f.target->mem().read(refused.at, 4).value() == 0xaa44'aaaa);
    CHECK(refused.f.target->mem().read(refused.at + 4, 4).value() == 0xbbbb'1122);
  }
}

TEST_CASE(
    "popcorn reports a CPU store the firewall reads as zero with the pc of its own instruction "
    "late in its block, and a stopping watch on it stops after the block with the store dropped")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    store_rig r{store_target::sram, live, core::watch_action::stop};
    r.refuse(r.at, r.at + 4, popcorn::periph::bus_verdict::read_zero_write_ignore);
    auto const stopped = r.store(0x600a, r.at, 0x1234'5678, 2);
    CHECK(stopped.reason == popcorn::stop_reason::watchpoint);
    REQUIRE(r.hits.size() == 1);
    CHECK(r.hits[0].pc == sram_code + 4);
    CHECK(r.hits[0].value == 0x1234'5678);
    CHECK(stopped.detail.contains(std::format("{:#010x}", sram_code + 4)));
    CHECK(stopped.where.pc != sram_code + 4);
    CHECK(r.traced_pc(r.at, true) == sram_code + 4);
    CHECK(r.f.target->mem().read(r.at, 4).value() == 0xaaaa'aaaa);

    store_rig watched{store_target::sram, live};
    watched.sink.reset();
    watched.refuse(
        watched.at, watched.at + 4, popcorn::periph::bus_verdict::read_zero_write_ignore);
    CHECK(watched.store(0x600a, watched.at, 0x1234'5678, 2).reason == popcorn::stop_reason::user);
    REQUIRE(watched.hits.size() == 1);
    CHECK(watched.hits[0].pc == sram_code + 4);

    store_rig traced{store_target::sram, live};
    traced.watch.reset();
    traced.refuse(traced.at, traced.at + 4, popcorn::periph::bus_verdict::read_zero_write_ignore);
    CHECK(traced.store(0x600a, traced.at, 0x1234'5678, 2).reason == popcorn::stop_reason::user);
    CHECK(traced.hits.empty());
    CHECK(traced.traced_pc(traced.at, true) == sram_code + 4);
  }
}

TEST_CASE(
    "popcorn judges a CPU load or store crossing from an unfiltered page into a filtered one as "
    "one inside a filtered page: no report when a byte is refused with a bus error, only the "
    "read-zero parts")
{
  using popcorn::periph::bus_verdict;
  constexpr popcorn::address edge = 0x2000'9000;
  for(bool const live : {false, true})
  {
    for(auto const verdict : {bus_verdict::read_zero_write_ignore, bus_verdict::bus_error})
    {
      for(bool const write : {true, false})
      {
        CAPTURE(live);
        CAPTURE(verdict);
        CAPTURE(write);
        store_rig r{store_target::sram, live};
        r.f.gater->firewall.page_from = edge;
        r.refuse(edge, edge + 4, verdict);
        REQUIRE(r.f.target->mem().write(edge - 4, 4, 0xaaaa'aaaa).has_value());
        REQUIRE(r.f.target->mem().write(edge, 4, 0xbbbb'bbbb).has_value());
        std::vector<core::watch_hit> hits;
        auto const                   watch = r.f.target->add_watch(
            edge - 4, 8, core::watch_kind::access, [&hits](core::watch_hit const& hit) {
              hits.push_back(hit);
              return core::watch_action::resume;
            });
        auto const zero    = verdict == bus_verdict::read_zero_write_ignore;
        auto const stopped = r.store(write ? 0x600a : 0x680a, edge - 2, 0x1122'3344, 2);
        CHECK((stopped.reason == popcorn::stop_reason::user) == zero);
        if(not zero)
        {
          CHECK(hits.empty());
          CHECK(r.traced(edge - 4, write) == 0);
          continue;
        }
        if(write)
        {
          REQUIRE(hits.size() == 2);
          CHECK(hits[0].addr == edge);
          CHECK(hits[0].size == 1);
          CHECK(hits[0].value == 0x22);
          CHECK(hits[1].addr == edge + 1);
          CHECK(hits[1].value == 0x11);
          CHECK(hits[0].pc == sram_code + 4);
          CHECK(r.f.target->mem().read(edge - 4, 4).value() == 0x3344'aaaa);
          CHECK(r.f.target->mem().read(edge, 4).value() == 0xbbbb'bbbb);
        }
        else
        {
          REQUIRE(hits.size() == 1);
          CHECK(hits[0].addr == edge);
          CHECK(hits[0].size == 4);
          CHECK(hits[0].value == 0);
          CHECK(r.f.reg("r2") == 0x0000'aaaa);
        }
      }
    }
  }
}

TEST_CASE(
    "popcorn asks the firewall once about an unaligned CPU store to a routed window before the "
    "route, which takes the whole store")
{
  using popcorn::periph::bus_verdict;
  for(bool const live : {false, true})
  {
    for(auto const verdict :
        {bus_verdict::allow, bus_verdict::read_zero_write_ignore, bus_verdict::bus_error})
    {
      CAPTURE(live);
      CAPTURE(verdict);
      store_rig r{store_target::routed, live};
      auto&     firewall = r.f.gater->firewall;
      r.refuse(r.at, r.at + 8, verdict);
      auto const done       = verdict != bus_verdict::bus_error;
      firewall.memory_calls = 0;
      auto const cpu        = r.store(0x600a, r.at + 2, 0x1122'3344);
      CHECK((cpu.reason == popcorn::stop_reason::user) == done);
      CHECK(firewall.memory_calls == 1);
      REQUIRE(firewall.memory_attrs.size() >= 1);
      CHECK(firewall.memory_attrs.back().at == r.at + 2);
      auto const routed = verdict == bus_verdict::allow;
      REQUIRE(r.f.gater->stores.size() == (routed ? 1u : 0u));
      if(routed)
      {
        CHECK(r.f.gater->stores[0].addr == r.at + 2);
        CHECK(r.f.gater->stores[0].size == 4);
        CHECK(r.f.gater->stores[0].value == 0x1122'3344);
      }
      REQUIRE(r.hits.size() == (done ? 1u : 0u));
      if(done)
      {
        CHECK(r.hits[0].addr == r.at + 2);
        CHECK(r.hits[0].size == 4);
      }
      CHECK(r.traced(r.at, true) == (done ? 1 : 0));
    }
  }
}

TEST_CASE(
    "popcorn drops a CPU store and reads zero for a CPU load whose firewall throws, with no "
    "report, and stops with the error after that instruction, late in its block")
{
  struct leg
  {
    store_target     target;
    std::uint16_t    insn;
    popcorn::address offset;
  };
  for(bool const live : {false, true})
  {
    for(auto const one : {
            leg{store_target::sram,   0x600a, 0},
            leg{store_target::sram,   0x680a, 0},
            leg{store_target::routed, 0x600a, 2},
    })
    {
      CAPTURE(live);
      CAPTURE(static_cast<int>(one.target));
      CAPTURE(one.insn);
      store_rig r{one.target, live};
      r.refuse(r.at, r.at + 8, popcorn::periph::bus_verdict::allow);
      r.f.gater->firewall.throws = true;
      r.f.put16(sram_code, {0x2301, one.insn, 0x2055, 0xbe00});
      r.f.set("r0", 0x11);
      r.f.set("r1", r.at + one.offset);
      r.f.set("r2", 0x1122'3344);
      r.f.set("r3", 0);
      CHECK_THROWS_AS(r.f.run_from(sram_code), popcorn::model_error);
      CHECK(r.f.reg("pc") == sram_code + 4);
      CHECK(r.f.reg("r3") == 1);
      CHECK(r.f.reg("r0") == 0x11);
      CHECK(r.f.reg("r2") == (one.insn == 0x680a ? 0 : 0x1122'3344));
      CHECK(r.f.target->mem().read(r.at, 4).value() == 0xaaaa'aaaa);
      CHECK(r.f.target->mem().read(r.at + 4, 4).value() == 0xbbbb'bbbb);
      CHECK(r.hits.empty());
      CHECK(r.traced(r.at, true) == 0);
      CHECK(r.traced(r.at, false) == 0);
      r.f.gater->firewall.throws = false;
      CHECK(r.f.run_from(sram_code + 4).reason == popcorn::stop_reason::user);
      CHECK(r.f.reg("r0") == 0x55);
    }
  }
}

TEST_CASE("popcorn serves a view to a DMA read through a cached grant")
{
  rig   f{{view_window()}};
  auto& services = core::machine_internals::services(*f.target);
  REQUIRE(f.target->mem().write(base + 0x40, 4, 0xaaaa'aaaa).has_value());
  f.window().set_state(open_exec());
  core::memory_grant grant{};
  CHECK(services.read(base + 0x40, 4, dma_attrs, grant).value() == 0xaaaa'aaaa);
  REQUIRE(grant.generation != 0);
  f.window().set_load_view(0x40, 4, core::load_view::zero);
  CHECK(services.read(base + 0x40, 4, dma_attrs, grant).value() == 0);
  f.window().set_load_view(0x40, 4, core::load_view::normal);
  CHECK(services.read(base + 0x40, 4, dma_attrs, grant).value() == 0xaaaa'aaaa);
}

TEST_CASE("popcorn closes, reopens and defers a data-view window with a view as a plain one")
{
  SUBCASE("open and closed cycles with a warm TLB")
  {
    rig f{{view_window()}};
    f.put(sram_code, {0x08, 0x68, 0x00, 0xbe});
    f.put(base, {0x01, 0x20, 0x00, 0xbe});
    auto const data = base + 0x8000;
    REQUIRE(f.target->mem().write(data, 4, 0xaaaa'aaaa).has_value());
    f.window().set_load_view(0x8000, 4, core::load_view::zero);
    for(int cycle = 0; cycle < 6; ++cycle)
    {
      CAPTURE(cycle);
      f.window().set_state(open_exec());
      f.set("r1", data);
      f.set("r0", 0x77);
      CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
      CHECK(f.reg("r0") == 0);
      CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
      CHECK(f.reg("r0") == 1);
      f.window().set_state({});
      f.set("r1", data);
      CHECK(f.run_from(sram_code).reason != popcorn::stop_reason::user);
      CHECK(f.run_from(base).reason != popcorn::stop_reason::user);
    }
  }
  SUBCASE("a close and reopen from the store of code in the window")
  {
    for(bool const live : {false, true})
    {
      CAPTURE(live);
      rig f{{view_window()}, live};
      f.put(base, {0x08, 0x60, 0x01, 0x3a, 0xfc, 0xd1, 0x02, 0x20, 0x00, 0xbe});
      f.window().set_state(open_exec());
      f.window().set_load_view(0, 0x10, core::load_view::zero);
      f.gater->on_data_write = [&](window_gater& model) {
        model.windows[0]->set_state({});
        model.windows[0]->set_state(open_exec());
      };
      f.set("r1", data_reg);
      f.set("r2", 200);
      CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
      CHECK(f.reg("r0") == 2);
      CHECK(f.gater->data_writes == 200);
      CHECK_FALSE(f.gate().pending.has_value());
      CHECK(f.gate().applied == core::window_mode::open);
      auto& services = core::machine_internals::services(*f.target);
      CHECK(services.read(base, 4, dma_attrs).value() == 0);
    }
  }
}

namespace
{
auto resident_bytes() -> std::uint64_t
{
  std::ifstream statm{"/proc/self/statm"};
  std::uint64_t size  = 0;
  std::uint64_t pages = 0;
  statm >> size >> pages;
  return pages * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
}

auto engine_page(core::machine& target) -> std::uint32_t
{
  return core::machine_internals::run(target).window_blocks.front()->page;
}

auto image_of(core::snapshot const& saved, std::string_view name) -> core::memory_image const*
{
  auto const& memory = saved.data().memory;
  auto const  found  = std::ranges::find(memory, name, &core::memory_image::region);
  return found == memory.end() ? nullptr : &*found;
}

auto read_back(core::snapshot const& saved) -> core::snapshot
{
  return core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))};
}

auto restore_key(core::machine& target, core::snapshot const& saved) -> std::string
{
  try
  {
    target.restore(saved);
  }
  catch(popcorn::config_error const& error)
  {
    return error.key();
  }
  return {};
}

constexpr std::uint32_t big = 0x400'0000;
}

TEST_CASE("popcorn saves a storage window as the pages that differ from its fill, coalesced")
{
  rig        f{{request("W0", base, big)}};
  auto const page            = engine_page(*f.target);
  auto       bytes           = f.window().bytes();
  bytes[page + 3]            = std::byte{0x11};
  bytes[5 * page]            = std::byte{0x22};
  bytes[6 * page + page - 1] = std::byte{0x33};
  bytes[big - 1]             = std::byte{0x44};
  auto const        saved    = f.target->snapshot();
  auto const* const image    = image_of(saved, "W0");
  REQUIRE(image != nullptr);
  CHECK(image->sparse);
  CHECK(image->start == base);
  CHECK(image->size == big);
  CHECK(image->bytes.empty());
  REQUIRE(image->pieces.size() == 3);
  CHECK(image->pieces[0].offset == page);
  CHECK(image->pieces[0].bytes.size() == page);
  CHECK(image->pieces[0].bytes[3] == std::byte{0x11});
  CHECK(image->pieces[1].offset == 5 * page);
  CHECK(image->pieces[1].bytes.size() == 2 * page);
  CHECK(image->pieces[1].bytes[2 * page - 1] == std::byte{0x33});
  CHECK(image->pieces[2].offset == big - page);
  CHECK(image->pieces[2].bytes.back() == std::byte{0x44});
  CHECK(core::encode_snapshot(saved.data()) == core::encode_snapshot(f.target->snapshot().data()));
  for(auto const& region : saved.data().memory)
  {
    if(&region != image)
    {
      CHECK_FALSE(region.sparse);
      CHECK(region.size == region.bytes.size());
    }
  }
}

TEST_CASE("popcorn restores a storage window from its pages and leaves untouched pages lazy")
{
  rig        f{{request("W0", base, big)}};
  auto const page  = engine_page(*f.target);
  auto       bytes = f.window().bytes();
  bytes[page]      = std::byte{0x11};
  bytes[5 * page]  = std::byte{0x22};
  bytes[big - 1]   = std::byte{0x44};
  std::vector<std::byte> const expected(bytes.begin(), bytes.end());
  auto const                   saved = f.target->snapshot();

  auto const before = resident_bytes();
  std::ranges::fill_n(bytes.begin(), std::size_t{16} << 20, std::byte{0x5a});
  CHECK(resident_bytes() - before >= std::uint64_t{8} << 20);
  f.target->restore(saved);
  CHECK(std::ranges::equal(bytes, expected));
  auto const after = resident_bytes();
  MESSAGE("resident before ", before, ", after restore ", after);
  CHECK(after < before + (std::uint64_t{8} << 20));

  rig fresh{{request("W0", base, big)}};
  fresh.target->restore(read_back(saved));
  CHECK(std::ranges::equal(fresh.window().bytes(), expected));
}

TEST_CASE("popcorn saves no page of an untouched 0xFF window and restores its fill")
{
  rig        f{{{.name = "W0", .start = base, .size = 0x1'0000, .fill = std::uint8_t{0xff}}}};
  auto const page  = engine_page(*f.target);
  auto       bytes = f.window().bytes();
  auto const clean = f.target->snapshot();
  REQUIRE(image_of(clean, "W0") != nullptr);
  CHECK(image_of(clean, "W0")->pieces.empty());
  bytes[2 * page] = std::byte{0};
  auto const one  = f.target->snapshot();
  REQUIRE(image_of(one, "W0")->pieces.size() == 1);
  CHECK(image_of(one, "W0")->pieces[0].offset == 2 * page);
  std::ranges::fill(bytes, std::byte{0x12});
  f.target->restore(one);
  CHECK(bytes[2 * page] == std::byte{0});
  CHECK(std::ranges::count(bytes, std::byte{0xff}) == bytes.size() - 1);
  f.target->restore(clean);
  CHECK(std::ranges::count(bytes, std::byte{0xff}) == bytes.size());
}

TEST_CASE("popcorn runs the restored code of an executable storage window, not the translated one")
{
  rig f{{exec_window()}};
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  auto const saved = f.target->snapshot();
  f.put(base, {0x02, 0x20, 0x00, 0xbe});
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 2);
  f.target->restore(saved);
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 1);
}

TEST_CASE("popcorn saves no derived window and accepts a snapshot with or without one")
{
  rig f{
      {{.name = "D0", .start = base, .size = 0x1'0000, .derived = true},
       request("S0", base + big)}
  };
  f.window(0).bytes()[0] = std::byte{0x5d};
  auto const saved       = f.target->snapshot();
  CHECK(image_of(saved, "D0") == nullptr);
  CHECK(image_of(saved, "S0") != nullptr);
  f.window(0).bytes()[0] = std::byte{0x7e};
  f.target->restore(saved);
  CHECK(f.window(0).bytes()[0] == std::byte{0x7e});

  rig plain{{request("S0", base + big)}};
  plain.target->restore(read_back(saved));
  CHECK(read_back(plain.target->snapshot()).data().memory == saved.data().memory);
  rig derived{
      {{.name = "D0", .start = base, .size = 0x1'0000, .derived = true},
       request("S0", base + big)}
  };
  derived.target->restore(read_back(plain.target->snapshot()));
  CHECK(derived.window(0).bytes()[0] == std::byte{0});
}

TEST_CASE("popcorn refuses a window image of another size, shape or name and changes nothing")
{
  rig small{{request("W0", base, 0x1'0000)}};
  small.window().bytes()[0] = std::byte{0x11};
  auto const saved          = read_back(small.target->snapshot());

  rig large{{request("W0", base, 0x2'0000)}};
  large.window().set_state({.mode = core::window_mode::open});
  large.window().bytes()[0] = std::byte{0x99};
  CHECK(restore_key(*large.target, saved) == "memory.W0");
  CHECK(large.window().bytes()[0] == std::byte{0x99});
  CHECK(large.window().state().mode == core::window_mode::open);

  rig  same{{request("W0", base, 0x1'0000)}};
  auto page = engine_page(*same.target);
  auto with = [&](auto&& change) {
    auto data = saved.data();
    auto it   = std::ranges::find(data.memory, std::string_view{"W0"}, &core::memory_image::region);
    REQUIRE(it != data.memory.end());
    change(*it);
    return restore_key(*same.target, core::snapshot{std::move(data)});
  };
  CHECK(with([](core::memory_image&) {}).empty());
  CHECK(with([&](core::memory_image& image) { image.pieces[0].offset = 0x1'0000; }) == "memory.W0");
  CHECK(with([&](core::memory_image& image) { image.pieces[0].offset = 4; }) == "memory.W0");
  CHECK(
      with([&](core::memory_image& image) { image.pieces.push_back(image.pieces[0]); })
      == "memory.W0");
  CHECK(
      with([&](core::memory_image& image) { image.pieces[0].bytes.resize(page + 1); })
      == "memory.W0");
  CHECK(with([](core::memory_image& image) { image.sparse = false; }) == "memory.W0");
  CHECK(with([](core::memory_image& image) { image.bytes.resize(4); }) == "memory.W0");
  CHECK(with([](core::memory_image& image) { image.region = "W9"; }) == "memory.W0");
  auto extra = saved.data();
  extra.memory.push_back(*image_of(saved, "W0"));
  extra.memory.back().region = "W9";
  CHECK(restore_key(*same.target, core::snapshot{std::move(extra)}) == "memory.W9");

  rig none{{}};
  CHECK(restore_key(*none.target, saved) == "memory.W0");
  CHECK(restore_key(*same.target, read_back(none.target->snapshot())) == "memory.W0");
}

TEST_CASE("popcorn closes every window and drops every load view at a restore, for the owner")
{
  rig f{
      {view_window(), request("S0", base + big)}
  };
  f.window(0).set_state(open_exec());
  f.window(0).set_load_view(0, 0x10, core::load_view::zero);
  f.window(1).set_state({.mode = core::window_mode::floating});
  f.window(0).bytes()[0] = std::byte{0x42};
  auto const saved       = f.target->snapshot();
  auto&      run         = core::machine_internals::run(*f.target);
  f.target->restore(saved);
  CHECK(f.gater->restores == 1);
  for(std::size_t index : {0u, 1u})
  {
    CAPTURE(index);
    CHECK(f.window(index).state().mode == core::window_mode::closed);
    CHECK(f.gate(index).applied == core::window_mode::closed);
    CHECK(f.gate(index).applied_bits == 0);
    CHECK_FALSE(f.gate(index).viewed);
  }
  CHECK(run.load_views.empty());
  auto& services = core::machine_internals::services(*f.target);
  CHECK(services.read(base, 4, dma_attrs).error() == popcorn::bus_error::unmapped);
  CHECK(services.read(base + big, 4, dma_attrs).error() == popcorn::bus_error::unmapped);

  f.gater->on_restore = [](window_gater& model) { model.windows[0]->set_state(open_exec()); };
  f.target->restore(saved);
  CHECK(f.window(0).state().mode == core::window_mode::open);
  CHECK(services.read(base, 4, dma_attrs).value() == 0x42);

  auto const reassert = [](window_gater& model) {
    model.windows[0]->set_state(open_exec());
    model.windows[0]->set_load_view(0, 0x10, core::load_view::zero);
  };
  f.gater->on_restore = reassert;
  f.target->restore(saved);
  CHECK(run.load_views.size() == 1);
  CHECK(services.read(base, 4, dma_attrs).value() == 0);
  for(bool const owner_views : {false, true})
  {
    CAPTURE(owner_views);
    rig fresh{
        {view_window(), request("S0", base + big)}
    };
    if(owner_views)
    {
      fresh.gater->on_restore = reassert;
    }
    else
    {
      fresh.gater->on_restore = [](window_gater& model) {
        model.windows[0]->set_state(open_exec());
      };
    }
    fresh.target->restore(read_back(saved));
    auto& fresh_services = core::machine_internals::services(*fresh.target);
    CHECK(core::machine_internals::run(*fresh.target).load_views.size() == (owner_views ? 1u : 0u));
    CHECK(fresh_services.read(base, 4, dma_attrs).value() == (owner_views ? 0u : 0x42u));
  }
}

TEST_CASE("popcorn drops a window change waiting for a block boundary at a restore and a reset")
{
  for(bool const restore : {true, false})
  {
    CAPTURE(restore);
    rig f{{exec_window()}};
    f.put(base, {0x08, 0x60, 0x01, 0x20, 0x00, 0xbe});
    f.window().set_state(open_exec());
    f.gater->on_data_write = [&](window_gater& model) {
      model.windows[0]->set_state({});
      model.context->services.request_stop(popcorn::stop_reason::user, "pending");
    };
    f.set("r1", data_reg);
    f.set("r0", 0);
    CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
    auto& run = core::machine_internals::run(*f.target);
    REQUIRE(f.gate().pending.has_value());
    REQUIRE(run.window_pending);
    REQUIRE(f.gate().applied == core::window_mode::open);
    f.gater->on_data_write = {};
    if(restore)
    {
      auto const saved = f.target->snapshot();
      f.target->restore(saved);
      CHECK_FALSE(f.gate().pending.has_value());
      CHECK_FALSE(run.window_pending);
      CHECK(f.gate().applied == core::window_mode::closed);
      f.gater->on_restore = [](window_gater& model) { model.windows[0]->set_state(open_exec()); };
      f.target->restore(saved);
      CHECK_FALSE(run.window_pending);
      CHECK(f.gate().applied == core::window_mode::open);
      CHECK(f.run_from(base + 2).reason == popcorn::stop_reason::user);
      CHECK(f.reg("r0") == 1);
    }
    else
    {
      f.target->reset(popcorn::reset_kind::software);
      CHECK(f.gate().applied == core::window_mode::closed);
      CHECK(f.gate().applied_bits == 0);
    }
    CHECK_FALSE(f.gate().pending.has_value());
    CHECK_FALSE(run.window_pending);
  }
}

TEST_CASE("popcorn resumes code in a derived window its owner refills and reopens at a restore")
{
  constexpr auto loop   = std::array<std::uint16_t, 4>{0x3401, 0x3a01, 0xd1fc, 0xbe00};
  auto const     refill = [loop](window_gater& model) {
    auto& window = *model.windows[0];
    for(auto const [index, half] : std::views::enumerate(loop))
    {
      window.bytes()[static_cast<std::size_t>(index) * 2]     = std::byte(half & 0xffu);
      window.bytes()[static_cast<std::size_t>(index) * 2 + 1] = std::byte(half >> 8);
    }
    window.wrote(0, loop.size() * 2);
    window.set_state(open_exec());
  };
  auto const derived = core::window_request{
      .name = "D0", .start = base, .size = 0x1'0000, .executable = true, .derived = true};
  rig f{{derived}};
  refill(*f.gater);
  f.gater->on_restore = refill;
  f.set("r2", 100);
  f.set("r4", 0);
  f.set("pc", base);
  auto const partial = f.target->run_slice({.exact_instructions = popcorn::icount{30}});
  REQUIRE(partial.stopped.has_value());
  CHECK(partial.stopped->reason == popcorn::stop_reason::budget);
  CHECK(f.reg("r4") == 10);
  auto const saved = f.target->snapshot();
  CHECK(image_of(saved, "D0") == nullptr);

  auto const finish = [](rig& r) {
    auto const executed = r.target->executed();
    auto const pc       = r.reg("pc");
    CHECK(pc >= base);
    CHECK(pc < base + 8);
    auto const stop = r.run_to_stop(pc);
    CHECK(stop.reason == popcorn::stop_reason::user);
    CHECK(r.reg("r4") == 100);
    CHECK(r.reg("r2") == 0);
    auto const ran = r.target->executed().value - executed.value;
    CHECK(ran >= 3 * 90);
    CHECK(ran <= 3 * 90 + 1);
  };
  std::ranges::fill(f.window().bytes(), std::byte{0});
  f.window().set_state({});
  f.target->restore(saved);
  finish(f);

  rig fresh{{derived}};
  fresh.gater->on_restore = refill;
  fresh.target->restore(read_back(saved));
  finish(fresh);

  rig lazy{{derived}};
  lazy.target->restore(read_back(saved));
  CHECK(lazy.window().state().mode == core::window_mode::closed);
  CHECK(lazy.run_to_stop(lazy.reg("pc")).reason == popcorn::stop_reason::fault);
}

TEST_CASE("popcorn clears a storage window at a power cycle and keeps retained and derived ones")
{
  rig f{
      {request("S0", base, big),
       {.name = "R0", .start = base + big, .size = 0x1'0000, .retain = true},
       {.name = "D0", .start = base + big + 0x10'0000, .size = 0x1'0000, .derived = true},
       {.name  = "F0",
        .start = base + big + 0x20'0000,
        .size  = 0x1'0000,
        .fill  = std::uint8_t{0xff}}}
  };
  auto const before = resident_bytes();
  std::ranges::fill_n(f.window(0).bytes().begin(), std::size_t{16} << 20, std::byte{0x5a});
  for(std::size_t index : {1u, 2u, 3u})
  {
    f.window(index).bytes()[7] = std::byte{0x5a};
  }
  f.target->reset(popcorn::reset_kind::software);
  for(std::size_t index : {0u, 1u, 2u, 3u})
  {
    CHECK(f.window(index).bytes()[7] == std::byte{0x5a});
  }
  f.target->power_cycle();
  CHECK(std::ranges::count(f.window(0).bytes(), std::byte{0}) == big);
  CHECK(resident_bytes() < before + (std::uint64_t{8} << 20));
  CHECK(f.window(1).bytes()[7] == std::byte{0x5a});
  CHECK(f.window(2).bytes()[7] == std::byte{0x5a});
  CHECK(std::ranges::count(f.window(3).bytes(), std::byte{0xff}) == 0x1'0000);
}

TEST_CASE("popcorn retires translated code of a storage window a power cycle clears")
{
  rig f{{exec_window()}};
  f.put(base, {0x01, 0x20, 0x00, 0xbe});
  f.window().set_state(open_exec());
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 1);
  f.target->power_cycle();
  CHECK(f.window().state().mode == core::window_mode::open);
  auto bytes = f.window().bytes();
  bytes[0]   = std::byte{0x02};
  bytes[1]   = std::byte{0x20};
  bytes[3]   = std::byte{0xbe};
  CHECK(f.run_from(base).reason == popcorn::stop_reason::user);
  CHECK(f.reg("r0") == 2);
}

TEST_CASE(
    "popcorn lets a window owner set its gate and clear its view from reset() during an in-run "
    "reset under reset_and_continue")
{
  struct leg
  {
    std::string_view                             name;
    std::move_only_function<void(window_gater&)> on_reset;
    core::window_mode                            applied;
    std::size_t                                  views;
  };
  std::array<leg, 4> legs{
      {
       {"nothing", {}, core::window_mode::open, 1},
       {"open", [](window_gater& model) { model.windows[0]->set_state(open_exec()); },
           core::window_mode::open, 1},
       {"close", [](window_gater& model) { model.windows[0]->set_state({}); },
           core::window_mode::closed, 1},
       {"clear the view",
           [](window_gater& model) {
             model.windows[0]->set_load_view(0, 0x1'0000, core::load_view::normal);
           },
           core::window_mode::open, 0},
       }
  };
  for(auto& [name, on_reset, applied, views] : legs)
  {
    CAPTURE(name);
    rig f{
        {view_window()},
        false,
        core::machine_options{
         .on_reset_request = core::reset_request_policy::reset_and_continue,
         .vector_table     = sram_code + 0x100}
    };
    REQUIRE(f.target->mem().write(sram_code + 0x100, 4, 0x2000'8000).has_value());
    REQUIRE(f.target->mem().write(sram_code + 0x104, 4, (sram_code + 0x20) | 1u).has_value());
    f.put16(sram_code + 0x20, {0xbe00});
    f.window().set_state(open_exec());
    f.window().set_load_view(0x40, 4, core::load_view::zero);
    f.gater->on_data_write = [](window_gater& model) {
      model.context->services.request_reset(popcorn::reset_kind::software);
    };
    auto const resets = f.gater->resets;
    f.gater->on_reset = std::move(on_reset);
    f.put16(sram_code, {0x600a, 0xbe00});
    f.set("r1", data_reg);
    CHECK(f.run_from(sram_code).reason == popcorn::stop_reason::user);
    CHECK(f.gater->resets == resets + 1);
    CHECK(f.gate().applied == applied);
    CHECK(core::machine_internals::run(*f.target).load_views.size() == views);
  }
}

TEST_CASE(
    "popcorn keeps watched ranges across a restore in the same machine and not in a fresh one, "
    "and keeps a load view across a reset until the owner's reset clears it")
{
  SUBCASE("watched ranges")
  {
    rig f{{request("W0")}};
    f.window().set_state(open_exec());
    f.gater->on_restore = [](window_gater& model) {
      model.windows[0]->set_state(open_exec());
      model.windows[0]->watch_loads(0x40, 4, true);
    };
    f.window().watch_loads(0x40, 4, true);
    auto const saved = f.target->snapshot();
    f.window().watch_loads(0x80, 4, true);
    f.target->restore(saved);
    auto& services = core::machine_internals::services(*f.target);
    f.gater->loads.clear();
    REQUIRE(services.read(base + 0x40, 4, dma_attrs).has_value());
    REQUIRE(services.read(base + 0x80, 4, dma_attrs).has_value());
    CHECK(f.gater->loads.size() == 2);

    rig fresh{{request("W0")}};
    fresh.gater->on_restore = [](window_gater& model) {
      model.windows[0]->set_state(open_exec());
      model.windows[0]->watch_loads(0x40, 4, true);
    };
    fresh.target->restore(read_back(saved));
    auto& fresh_services = core::machine_internals::services(*fresh.target);
    REQUIRE(fresh_services.read(base + 0x40, 4, dma_attrs).has_value());
    REQUIRE(fresh_services.read(base + 0x80, 4, dma_attrs).has_value());
    REQUIRE(fresh.gater->loads.size() == 1);
    CHECK(fresh.gater->loads[0].addr == base + 0x40);
  }
  SUBCASE("a load view")
  {
    rig   f{{view_window()}};
    auto& services = core::machine_internals::services(*f.target);
    REQUIRE(f.target->mem().write(base + 0x40, 4, 0xaaaa'aaaa).has_value());
    f.window().set_state(open_exec());
    f.window().set_load_view(0x40, 4, core::load_view::zero);
    f.target->reset(popcorn::reset_kind::software);
    CHECK(f.window().state().mode == core::window_mode::open);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0);
    f.gater->on_reset = [](window_gater& model) {
      model.windows[0]->set_load_view(0, 0x1'0000, core::load_view::normal);
    };
    f.target->reset(popcorn::reset_kind::software);
    CHECK(services.read(base + 0x40, 4, dma_attrs).value() == 0xaaaa'aaaa);
  }
}
