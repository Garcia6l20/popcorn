#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>

#include <popcorn/core/description.hpp>
#include <popcorn/image/image.hpp>

#include "../support/test_arch.hpp"
#include "../support/test_model.hpp"
#include "window_model.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace core = popcorn::core;
namespace arch = popcorn::arch;
using popcorn::address;
using popcorn::icount;
using clock_type = std::chrono::steady_clock;

constexpr int           iterations    = 200;
constexpr address       unmapped_page = 0x3000'0000;
constexpr std::uint32_t sram_size     = 0xc'0000;

auto options() -> core::machine_options
{
  core::machine_options made;
  made.models.emplace("TESTDEV", popcorn::testing::test_model_factory());
  return made;
}

auto image() -> popcorn::image::image const&
{
  static auto const loaded = popcorn::image::load_elf(POPCORN_FW_SNAPSHOT);
  return loaded;
}

auto symbol(std::string_view name) -> address
{
  return image().lookup(name).value;
}

void dirty(core::machine& target, address at, std::uint32_t bytes)
{
  auto const result = target.call(
      {
          .entry = symbol("dirty") | 1,
          .args =
              {{.kind = arch::value_kind::i32, .bits = at},
                     {.kind = arch::value_kind::i32, .bits = bytes}},
          .abi             = arch::float_abi::soft,
          .return_sentinel = unmapped_page
  },
      icount{1'000'000});
  if(result.stopped.reason != popcorn::stop_reason::returned)
  {
    throw std::runtime_error{"dirty did not return"};
  }
}

void report(std::string const& name, std::vector<double> samples)
{
  std::ranges::sort(samples);
  auto const median = samples[samples.size() / 2];
  auto const p95    = samples[samples.size() * 95 / 100];
  std::println("{:<14} median {:8.1f} us  p95 {:8.1f} us", name, median, p95);
}

auto time_us(std::function_ref<void()> body) -> double
{
  auto const start = clock_type::now();
  body();
  return std::chrono::duration<double, std::micro>(clock_type::now() - start).count();
}

auto resident_mb() -> double
{
  std::ifstream statm{"/proc/self/statm"};
  std::uint64_t size  = 0;
  std::uint64_t pages = 0;
  statm >> size >> pages;
  return static_cast<double>(pages * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE)))
       / (1 << 20);
}

constexpr std::uint32_t window_size = 0x400'0000;
constexpr int           window_reps = 5;

void window_scenario(std::optional<std::uint8_t> fill, std::string_view touch)
{
  popcorn::testing::window_declarer* made = nullptr;
  std::vector<core::window_request>  requests;
  for(std::uint32_t index = 0; index < 4; ++index)
  {
    requests.push_back(
        {.name  = std::format("W{}", index),
         .start = 0x6000'0000 + index * window_size,
         .size  = window_size,
         .fill  = fill});
  }
  core::machine_options made_options;
  made_options.models.emplace("TESTDEV", popcorn::testing::declaring(std::move(requests), &made));
  core::machine target{
      popcorn::load_description(POPCORN_M33_DESC),
      [](popcorn::core_desc const& unit) -> std::unique_ptr<arch::arch> {
        return std::make_unique<popcorn::testing::test_arch>(unit);
      },
      std::move(made_options)};
  for(auto* const window : made->windows)
  {
    auto const bytes = window->bytes();
    auto const span  = touch == "full" ? bytes.size() : touch == "1mb" ? std::size_t{1} << 20 : 0;
    std::ranges::fill_n(bytes.begin(), span, std::byte{0x5a});
  }
  auto const          before = resident_mb();
  std::vector<double> saves;
  std::vector<double> restores;
  double              grown = 0;
  for(int round = 0; round < window_reps; ++round)
  {
    std::optional<core::snapshot> taken;
    saves.push_back(time_us([&] { taken.emplace(target.snapshot()); }));
    grown = std::max(grown, resident_mb() - before);
    restores.push_back(time_us([&] { target.restore(*taken); }));
  }
  std::ranges::sort(saves);
  std::ranges::sort(restores);
  std::println(
      "windows fill {:#04x} {:<9} save median {:9.1f} us  restore median {:9.1f} us  resident "
      "+{:.2f} MB",
      fill.value_or(0), touch, saves[saves.size() / 2], restores[restores.size() / 2], grown);
}
}

auto main(int argc, char** argv) -> int
{
  if(argc > 1 and std::string_view{argv[1]} == "--windows")
  {
    for(auto const fill : {std::optional<std::uint8_t>{}, std::optional<std::uint8_t>{0xff}})
    {
      for(auto const touch : {"untouched", "1mb", "full"})
      {
        window_scenario(fill, touch);
      }
    }
    return 0;
  }
  core::machine target{
      popcorn::load_description(POPCORN_M33_DESC),
      [](popcorn::core_desc const& unit) -> std::unique_ptr<arch::arch> {
        return std::make_unique<popcorn::testing::test_arch>(unit);
      },
      options()};
  target.load(image());
  target.reset();
  core::slice_request boot;
  boot.wall_budget = std::chrono::seconds{10};
  if(not target.run_slice(boot).stopped)
  {
    throw std::runtime_error{"the firmware did not reach its breakpoint"};
  }
  auto const scratch = symbol("scratch");
  auto const taken   = target.snapshot();
  auto const decoded = core::snapshot{core::decode_snapshot(core::encode_snapshot(taken.data()))};
  auto const flash_patch = symbol("work") & ~address{0xfff};

  std::vector<double> snapshots;
  for(int round = 0; round < iterations; ++round)
  {
    snapshots.push_back(time_us([&] { std::ignore = target.snapshot(); }));
  }
  report("snapshot", snapshots);

  auto const scenario = [&](std::string const& name, std::function_ref<void()> before,
                            core::snapshot const& from) {
    std::vector<double> samples;
    for(int round = 0; round < iterations; ++round)
    {
      before();
      samples.push_back(time_us([&] { target.restore(from); }));
    }
    report(name, samples);
  };
  scenario("clean", [] {}, taken);
  scenario("dirty-64k", [&] { dirty(target, scratch, 0x1'0000); }, taken);
  scenario("dirty-all", [&] { dirty(target, 0x2000'0000, sram_size - 0x1000); }, taken);
  scenario("serialized", [&] { dirty(target, 0x2000'0000, sram_size - 0x1000); }, decoded);
  scenario(
      "flash-patched",
      [&] {
        std::vector<std::byte> patch(0x1000, std::byte{0xbf});
        if(not target.mem().write_block(flash_patch, patch))
        {
          throw std::runtime_error{"flash patch refused"};
        }
      },
      taken);
  return 0;
}
