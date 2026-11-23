#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/window.hpp>
#include <popcorn/periph/model.hpp>

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "window_model.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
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
    "popcorn refuses set_state from the host thread of a running machine and takes it from a "
    "handler")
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
