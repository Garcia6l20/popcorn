#pragma once

#include "analog_peers.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vrefbuf_cases
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::icount;
using popcorn::part_description;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::stm32_fixture;
using popcorn::testing::sym;

constexpr std::uint32_t envr            = 1u << 0;
constexpr std::uint32_t hiz             = 1u << 1;
constexpr std::uint32_t vrr             = 1u << 3;
constexpr std::uint64_t one_instruction = 1'000'000;

struct rig_spec
{
  std::string_view family;
  std::string_view firmware;
  auto (*desc)() -> part_description const&;
  std::string_view           clock_reg;
  std::string_view           clock_field;
  std::string_view           reset_reg;
  std::string_view           reset_field;
  std::uint32_t              vrs_shift;
  std::uint32_t              vrs_codes;
  std::uint32_t              vrs_slots;
  std::uint64_t              start_ps;
  bool                       reloads;
  std::vector<std::uint32_t> trim_per_vrs;
  std::vector<std::uint32_t> millivolts;
};

auto the_rig() -> rig_spec const&;

struct bench
{
  rig_spec const&                spec;
  std::unique_ptr<stm32_fixture> f;
  std::vector<core::log_record>  logged;
  core::hook_handle              sink;

  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;

  explicit bench(bool strict = false) : spec{the_rig()}
  {
    auto options               = popcorn::testing::stm32_options();
    options.strict_peripherals = strict;
    f = std::make_unique<stm32_fixture>(spec.desc(), spec.firmware, std::move(options));
    f->set("pc", sym(spec.firmware, "idle"));
    attach();
    popcorn::testing::enable_clocks(
        *f->target, {
                        {spec.clock_reg, spec.clock_field}
    });
  }

  explicit bench(popcorn::testing::no_reset_t) : spec{the_rig()}
  {
    f = std::make_unique<stm32_fixture>(
        popcorn::testing::no_reset, spec.desc(), spec.firmware, popcorn::testing::stm32_options());
    attach();
  }

  void attach()
  {
    sink = f->target->add_log_sink([this](core::log_record const& record) {
      if(record.kind == core::log_kind::model_warning)
      {
        logged.push_back(record);
      }
    });
  }

  [[nodiscard]] auto at(std::string_view reg) const -> popcorn::address
  {
    auto const& desc  = f->target->peripheral("VREFBUF").description();
    auto const  found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    return desc.base + found->offset;
  }

  [[nodiscard]] auto read(std::string_view reg) const -> std::uint32_t
  {
    auto const value = f->target->mem().read(at(reg), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void write(std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at(reg), 4, value).has_value());
  }

  [[nodiscard]] auto try_write(std::string_view reg, std::uint32_t value) const -> bool
  {
    try
    {
      return f->target->mem().write(at(reg), 4, value).has_value();
    }
    catch(popcorn::model_error const&)
    {
      return false;
    }
  }

  [[nodiscard]] auto trim() const -> std::uint32_t
  {
    return read("CCR");
  }

  [[nodiscard]] auto vrs(std::uint32_t code) const -> std::uint32_t
  {
    return code << spec.vrs_shift;
  }

  [[nodiscard]] auto now_ps() const -> std::uint64_t
  {
    return f->target->virtual_clock().time().ps;
  }

  void idle_to(std::uint64_t ps) const
  {
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{100'000'000}, .until_time = vtime{ps}}).reason
        == stop_reason::time);
  }

  [[nodiscard]] auto events() const -> std::vector<std::uint64_t>
  {
    auto const& units = f->target->description().peripherals;
    auto const  found =
        std::ranges::find(units, std::string_view{"VREFBUF"}, &popcorn::peripheral_desc::name);
    REQUIRE(found != units.end());
    auto const                 owner = static_cast<std::uint32_t>(found - units.begin());
    std::vector<std::uint64_t> dues;
    for(auto const& event : f->target->snapshot().data().events.pending)
    {
      if(event.id.owner == owner)
      {
        dues.push_back(event.due_ps);
      }
    }
    return dues;
  }

  [[nodiscard]] auto warnings() const -> std::ptrdiff_t
  {
    return std::ranges::count_if(
        logged, [](core::log_record const& record) { return record.peripheral == "VREFBUF"; });
  }

  [[nodiscard]] auto source() const -> stm32::vref_source&
  {
    auto* const found = f->model_of<stm32::vref_source>("VREFBUF");
    REQUIRE(found != nullptr);
    return *found;
  }

  [[nodiscard]] auto encoded() const -> std::vector<std::byte>
  {
    return core::encode_snapshot(f->target->snapshot().data());
  }

  void pulse_reset() const
  {
    popcorn::testing::rcc_reset_pulse(*f, spec.reset_reg, spec.reset_field);
  }

  void start_at(std::uint32_t code = 0) const
  {
    write("CSR", envr | vrs(code));
  }
};
}

TEST_CASE("VREFBUF resets to ENVR 0, HIZ 1, VRR 0, VRS 0 and TRIM 0x23")
{
  vrefbuf_cases::bench const b;
  CHECK(b.read("CSR") == 0x2);
  CHECK(b.trim() == 0x23);
  CHECK(b.events().empty());
}

TEST_CASE("VREFBUF reads as gated while its RCC clock enable is clear")
{
  auto const&                  spec    = vrefbuf_cases::the_rig();
  auto                         options = popcorn::testing::stm32_options();
  vrefbuf_cases::stm32_fixture f{spec.desc(), spec.firmware, std::move(options)};
  CHECK(f.target->clock_gated("VREFBUF"));
  popcorn::testing::enable_clocks(
      *f.target, {
                     {spec.clock_reg, spec.clock_field}
  });
  CHECK_FALSE(f.target->clock_gated("VREFBUF"));
}

TEST_CASE("VRR rises at the due start_ps after the ENVR write and not an instruction before")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr);
  auto const at = b.now_ps();
  CHECK(b.read("CSR") == 0x1);
  CHECK(b.events() == std::vector<std::uint64_t>{at + b.spec.start_ps});
  b.idle_to(at + b.spec.start_ps - vrefbuf_cases::one_instruction);
  CHECK((b.read("CSR") & vrefbuf_cases::vrr) == 0);
  b.idle_to(at + b.spec.start_ps);
  CHECK(b.read("CSR") == (0x1 | vrefbuf_cases::vrr));
  CHECK(b.events().empty());
}

TEST_CASE("a write to the read-only VRR bit changes nothing")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr | vrefbuf_cases::vrr);
  CHECK(b.read("CSR") == 0x1);
}

TEST_CASE("ENVR 0 clears VRR and cancels the start-up still pending, inferred")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr);
  auto const at = b.now_ps();
  b.idle_to(at + b.spec.start_ps / 2);
  b.write("CSR", 0);
  CHECK(b.events().empty());
  b.idle_to(at + 2 * b.spec.start_ps);
  CHECK(b.read("CSR") == 0);
  b.write("CSR", vrefbuf_cases::envr);
  b.idle_to(b.now_ps() + b.spec.start_ps);
  CHECK(b.read("CSR") == (0x1 | vrefbuf_cases::vrr));
  b.write("CSR", 0);
  CHECK(b.read("CSR") == 0);
  CHECK(b.source().buffer_millivolts() == 0);
}

TEST_CASE("hold mode, ENVR 1 with HIZ 1, keeps VRR at its last state, inferred")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr | vrefbuf_cases::hiz);
  CHECK(b.events().empty());
  b.idle_to(b.now_ps() + 2 * b.spec.start_ps);
  CHECK(b.read("CSR") == (vrefbuf_cases::envr | vrefbuf_cases::hiz));
  b.write("CSR", vrefbuf_cases::envr);
  b.idle_to(b.now_ps() + b.spec.start_ps);
  REQUIRE(b.read("CSR") == (0x1 | vrefbuf_cases::vrr));
  b.write("CSR", vrefbuf_cases::envr | vrefbuf_cases::hiz);
  CHECK(b.read("CSR") == (0x3 | vrefbuf_cases::vrr));
  CHECK(b.events().empty());
  b.write("CSR", vrefbuf_cases::envr);
  CHECK(b.read("CSR") == (0x1 | vrefbuf_cases::vrr));
  CHECK(b.events().empty());
}

TEST_CASE("hold mode entered during the start-up drops it and the exit starts it again, inferred")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr);
  auto const at = b.now_ps();
  b.idle_to(at + b.spec.start_ps / 2);
  b.write("CSR", vrefbuf_cases::envr | vrefbuf_cases::hiz);
  CHECK(b.events().empty());
  b.idle_to(at + 2 * b.spec.start_ps);
  CHECK((b.read("CSR") & vrefbuf_cases::vrr) == 0);
  b.write("CSR", vrefbuf_cases::envr);
  auto const again = b.now_ps();
  CHECK(b.events() == std::vector<std::uint64_t>{again + b.spec.start_ps});
}

TEST_CASE(
    "every VRS code of the family is taken and read back, a reserved one is refused, inferred")
{
  vrefbuf_cases::bench const b;
  for(std::uint32_t code = 0; code < b.spec.vrs_slots; ++code)
  {
    CAPTURE(code);
    b.write("CSR", vrefbuf_cases::hiz | b.vrs(code));
    if(code < b.spec.vrs_codes)
    {
      CHECK(b.read("CSR") == (0x2 | b.vrs(code)));
      continue;
    }
    CHECK(b.read("CSR") == (0x2 | b.vrs(b.spec.vrs_codes - 1)));
  }
}

TEST_CASE("a reserved VRS code keeps the old VRS and logs one warning, inferred")
{
  auto const& spec = vrefbuf_cases::the_rig();
  if(spec.vrs_codes == spec.vrs_slots)
  {
    return;
  }
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::hiz | b.vrs(1));
  for(auto code = spec.vrs_codes; code < spec.vrs_slots; ++code)
  {
    CAPTURE(code);
    b.write("CSR", vrefbuf_cases::envr | vrefbuf_cases::hiz | b.vrs(code));
    CHECK(b.read("CSR") == (0x3 | b.vrs(1)));
    CHECK(b.warnings() == 1);
  }
}

TEST_CASE(
    "a reserved VRS code raises under strict_peripherals and leaves the old CSR word, inferred")
{
  auto const& spec = vrefbuf_cases::the_rig();
  if(spec.vrs_codes == spec.vrs_slots)
  {
    return;
  }
  vrefbuf_cases::bench const b{true};
  b.write("CSR", vrefbuf_cases::hiz | b.vrs(1));
  for(auto code = spec.vrs_codes; code < spec.vrs_slots; ++code)
  {
    CAPTURE(code);
    CHECK_FALSE(b.try_write("CSR", vrefbuf_cases::envr | vrefbuf_cases::hiz | b.vrs(code)));
    CHECK(b.read("CSR") == (0x2 | b.vrs(1)));
    CHECK(b.events().empty());
  }
}

TEST_CASE("a VRS write with ENVR 1 is taken and keeps VRR, as measured on silicon")
{
  vrefbuf_cases::bench const b;
  b.start_at();
  b.idle_to(b.now_ps() + b.spec.start_ps);
  REQUIRE(b.read("CSR") == (0x1 | vrefbuf_cases::vrr));
  for(std::uint32_t code = 1; code < b.spec.vrs_codes; ++code)
  {
    CAPTURE(code);
    b.start_at(code);
    CHECK(b.read("CSR") == (0x1 | vrefbuf_cases::vrr | b.vrs(code)));
    CHECK(b.events().empty());
  }
}

TEST_CASE("TRIM follows the VRS code on a write with ENVR 0 or 1 on the families that reload it")
{
  vrefbuf_cases::bench const b;
  auto const&                spec = b.spec;
  for(auto const enabled : {0u, vrefbuf_cases::envr})
  {
    for(std::uint32_t code = 0; code < spec.vrs_codes; ++code)
    {
      CAPTURE(enabled);
      CAPTURE(code);
      b.write("CSR", enabled | vrefbuf_cases::hiz | b.vrs(spec.vrs_codes - 1 - code));
      b.write("CSR", enabled | vrefbuf_cases::hiz | b.vrs(code));
      CHECK(b.trim() == (spec.reloads ? spec.trim_per_vrs[code] : 0x23));
    }
  }
}

TEST_CASE("a write to CCR keeps its TRIM through VRS writes up to the next reset")
{
  vrefbuf_cases::bench const b;
  auto const&                spec = b.spec;
  b.write("CCR", 0x11);
  CHECK(b.trim() == 0x11);
  for(std::uint32_t code = 0; code < spec.vrs_codes; ++code)
  {
    CAPTURE(code);
    b.write("CSR", b.vrs(code));
    CHECK(b.trim() == 0x11);
  }
  b.pulse_reset();
  CHECK(b.trim() == 0x23);
  if(spec.reloads)
  {
    b.write("CSR", b.vrs(1));
    CHECK(b.trim() == spec.trim_per_vrs[1]);
  }
  b.write("CCR", 0xFFFF'FFFF);
  CHECK(b.trim() == 0x3F);
}

TEST_CASE("an RCC reset during the start-up restores the registers and the old due does nothing")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr | b.vrs(1));
  b.write("CCR", 0x05);
  auto const at = b.now_ps();
  b.idle_to(at + b.spec.start_ps / 2);
  b.pulse_reset();
  CHECK(b.read("CSR") == 0x2);
  CHECK(b.trim() == 0x23);
  CHECK(b.events().empty());
  b.write("CSR", vrefbuf_cases::envr);
  auto const again = b.now_ps();
  b.idle_to(at + b.spec.start_ps);
  CHECK((b.read("CSR") & vrefbuf_cases::vrr) == 0);
  b.idle_to(again + b.spec.start_ps);
  CHECK(b.read("CSR") == (0x1 | vrefbuf_cases::vrr));
}

TEST_CASE("an RCC reset after VRR rose clears VRR")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr);
  b.idle_to(b.now_ps() + b.spec.start_ps);
  REQUIRE(b.read("CSR") == (0x1 | vrefbuf_cases::vrr));
  b.pulse_reset();
  CHECK(b.read("CSR") == 0x2);
}

TEST_CASE("a snapshot taken during the start-up restores into a machine never reset")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr | b.vrs(1));
  auto const at = b.now_ps();
  b.idle_to(at + b.spec.start_ps / 2);
  auto const bytes = b.encoded();

  vrefbuf_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(
      vrefbuf_cases::core::snapshot{vrefbuf_cases::core::decode_snapshot(bytes)});
  CHECK(fresh.read("CSR") == (0x1 | fresh.vrs(1)));
  CHECK(fresh.events() == std::vector<std::uint64_t>{at + fresh.spec.start_ps});
  fresh.idle_to(at + fresh.spec.start_ps - vrefbuf_cases::one_instruction);
  CHECK((fresh.read("CSR") & vrefbuf_cases::vrr) == 0);
  fresh.idle_to(at + fresh.spec.start_ps);
  CHECK(fresh.read("CSR") == (0x1 | vrefbuf_cases::vrr | fresh.vrs(1)));
}

TEST_CASE("a start-up restored from a snapshot is cancelled by ENVR 0 and by an RCC reset")
{
  vrefbuf_cases::bench const b;
  b.write("CSR", vrefbuf_cases::envr);
  auto const at = b.now_ps();
  b.idle_to(at + b.spec.start_ps / 2);
  auto const bytes = b.encoded();

  SUBCASE("ENVR 0")
  {
    vrefbuf_cases::bench const fresh{popcorn::testing::no_reset};
    fresh.f->target->restore(
        vrefbuf_cases::core::snapshot{vrefbuf_cases::core::decode_snapshot(bytes)});
    REQUIRE(fresh.events().size() == 1);
    fresh.write("CSR", 0);
    CHECK(fresh.events().empty());
    fresh.idle_to(at + 2 * fresh.spec.start_ps);
    CHECK(fresh.read("CSR") == 0);
  }
  SUBCASE("RCC reset")
  {
    vrefbuf_cases::bench const fresh{popcorn::testing::no_reset};
    fresh.f->target->restore(
        vrefbuf_cases::core::snapshot{vrefbuf_cases::core::decode_snapshot(bytes)});
    REQUIRE(fresh.events().size() == 1);
    fresh.pulse_reset();
    CHECK(fresh.events().empty());
    fresh.idle_to(at + 2 * fresh.spec.start_ps);
    CHECK(fresh.read("CSR") == 0x2);
  }
}

TEST_CASE("a snapshot taken after a CCR write keeps the TRIM reload stopped")
{
  vrefbuf_cases::bench const b;
  b.write("CCR", 0x11);
  auto const bytes = b.encoded();

  vrefbuf_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(
      vrefbuf_cases::core::snapshot{vrefbuf_cases::core::decode_snapshot(bytes)});
  fresh.write("CSR", fresh.vrs(1));
  CHECK(fresh.trim() == 0x11);
}

TEST_CASE("a snapshot taken before any CCR write keeps the TRIM reload running")
{
  vrefbuf_cases::bench const b;
  auto const&                spec  = b.spec;
  auto const                 bytes = b.encoded();

  vrefbuf_cases::bench const fresh{popcorn::testing::no_reset};
  fresh.f->target->restore(
      vrefbuf_cases::core::snapshot{vrefbuf_cases::core::decode_snapshot(bytes)});
  fresh.write("CSR", fresh.vrs(1));
  CHECK(fresh.trim() == (spec.reloads ? spec.trim_per_vrs[1] : 0x23));
}

TEST_CASE("the buffer drives the voltage of its VRS code once VRR is up and 0 before")
{
  vrefbuf_cases::bench const b;
  auto const&                spec = b.spec;
  CHECK(b.source().buffer_millivolts() == 0);
  for(std::uint32_t code = 0; code < spec.vrs_codes; ++code)
  {
    CAPTURE(code);
    b.write("CSR", 0);
    b.start_at(code);
    CHECK(b.source().buffer_millivolts() == 0);
    b.idle_to(b.now_ps() + spec.start_ps);
    CHECK(b.source().buffer_millivolts() == spec.millivolts[code]);
  }
  b.write("CSR", vrefbuf_cases::envr | vrefbuf_cases::hiz);
  CHECK(b.source().buffer_millivolts() == 0);
}
