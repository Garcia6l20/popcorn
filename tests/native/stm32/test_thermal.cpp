#include "die_temperature.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/stm32/board.hpp>

#include <doctest/doctest.h>

#include <cstdint>
#include <format>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::part_description;
using popcorn::reset_kind;
using popcorn::testing::stm32_fixture;

struct on_u575
{
  static auto part() -> part_description const&
  {
    return popcorn::testing::u575();
  }
  static constexpr std::string_view firmware = "rcc_ll";
};

struct on_h573
{
  static auto part() -> part_description const&
  {
    return popcorn::testing::h573();
  }
  static constexpr std::string_view firmware = "h573_rcc_ll";
};

struct on_l476
{
  static auto part() -> part_description const&
  {
    return popcorn::testing::l476rc();
  }
  static constexpr std::string_view firmware = "l476_l4_rcc_ll";
};

struct on_l152
{
  static auto part() -> part_description const&
  {
    return popcorn::testing::l152re();
  }
  static constexpr std::string_view firmware = "l152xe_l1_rcc_ll";
};

auto thermal_options(double celsius) -> core::machine_options
{
  auto         options = popcorn::testing::stm32_options();
  stm32::board board;
  board.thermal.die_c   = celsius;
  options.hidden_models = stm32::hidden_models(board);
  return options;
}

template <typename P> auto make(core::machine_options options = popcorn::testing::stm32_options())
{
  return std::make_unique<stm32_fixture>(P::part(), P::firmware, std::move(options));
}

auto source_of(stm32_fixture const& f) -> stm32::die_temperature_source&
{
  auto* const found = f.model_of<stm32::die_temperature_source>("ANALOG");
  REQUIRE(found != nullptr);
  return *found;
}

class recorder final : public stm32::die_temperature_listener
{
public:
  explicit recorder(stm32::die_temperature_source& source) : source_{source}
  {}

  void die_temperature_changing(double celsius) override
  {
    seen.push_back(celsius);
    before.push_back(source_.celsius());
  }

  std::vector<double> seen;
  std::vector<double> before;

private:
  stm32::die_temperature_source& source_;
};
}

TEST_CASE_TEMPLATE(
    "the die temperature source exists once per machine and starts at 30.0 degrees",
    P,
    on_u575,
    on_h573,
    on_l476,
    on_l152)
{
  auto const first  = make<P>();
  auto const second = make<P>();
  CHECK(source_of(*first).celsius() == 30.0);
  CHECK(&source_of(*first) != &source_of(*second));
  source_of(*first).set_celsius(85.5);
  CHECK(source_of(*first).celsius() == 85.5);
  CHECK(source_of(*second).celsius() == 30.0);
}

TEST_CASE_TEMPLATE(
    "the thermal option sets the initial die temperature, a power cycle returns to it and a reset "
    "keeps the value, inferred",
    P,
    on_u575,
    on_h573,
    on_l476,
    on_l152)
{
  auto const f = make<P>(thermal_options(-40.0));
  CHECK(source_of(*f).celsius() == -40.0);
  source_of(*f).set_celsius(105.0);
  f->target->reset(reset_kind::software);
  CHECK(source_of(*f).celsius() == 105.0);
  f->target->reset(reset_kind::pin);
  CHECK(source_of(*f).celsius() == 105.0);
  f->target->power_cycle();
  CHECK(source_of(*f).celsius() == -40.0);
}

TEST_CASE_TEMPLATE(
    "a temperature outside the range is refused before any change",
    P,
    on_u575,
    on_h573,
    on_l476,
    on_l152)
{
  auto const f = make<P>();
  source_of(*f).set_celsius(60.0);
  for(auto const bad : {-273.15, -300.0, 200.5, 1e9})
  {
    CAPTURE(bad);
    CHECK_THROWS_AS(source_of(*f).set_celsius(bad), popcorn::config_error);
    CHECK(source_of(*f).celsius() == 60.0);
  }
  source_of(*f).set_celsius(200.0);
  CHECK(source_of(*f).celsius() == 200.0);
  source_of(*f).set_celsius(-273.0);
  CHECK(source_of(*f).celsius() == -273.0);
}

TEST_CASE_TEMPLATE(
    "a listener is called once per change, before the value changes",
    P,
    on_u575,
    on_h573,
    on_l476,
    on_l152)
{
  auto const f = make<P>();
  recorder   listener{source_of(*f)};
  source_of(*f).add_listener(listener);
  source_of(*f).add_listener(listener);
  source_of(*f).set_celsius(50.0);
  source_of(*f).set_celsius(55.0);
  CHECK(listener.seen == std::vector<double>{50.0, 55.0});
  CHECK(listener.before == std::vector<double>{30.0, 50.0});
  CHECK_THROWS_AS(source_of(*f).set_celsius(500.0), popcorn::config_error);
  CHECK(listener.seen.size() == 2);
}

TEST_CASE_TEMPLATE(
    "a snapshot carries the die temperature into a machine never reset",
    P,
    on_u575,
    on_h573,
    on_l476,
    on_l152)
{
  auto const f = make<P>(thermal_options(20.0));
  source_of(*f).set_celsius(77.25);
  auto const bytes = core::encode_snapshot(f->target->snapshot().data());

  stm32_fixture fresh{popcorn::testing::no_reset, P::part(), P::firmware, thermal_options(20.0)};
  CHECK(source_of(fresh).celsius() == 20.0);
  fresh.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  CHECK(source_of(fresh).celsius() == 77.25);
}

TEST_CASE("a snapshot of the previous format is refused with the format error")
{
  auto const f    = make<on_u575>();
  auto       data = f->target->snapshot().data();
  data.format     = core::snapshot_format_version - 1;
  auto const text = std::format(
      "snapshot_format_version {}, bytes have {}", core::snapshot_format_version, data.format);
  CHECK_THROWS_WITH_AS(
      std::ignore = core::decode_snapshot(core::encode_snapshot(data)),
      doctest::Contains(text.c_str()), popcorn::config_error);
}
