#include "../support/inert_model.hpp"
#include "die_temperature.hpp"
#include "stm32_fixture.hpp"
#include "trigger_signal.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::h573;
using popcorn::testing::sym;

constexpr std::uint32_t en        = 1u << 0;
constexpr std::uint32_t start     = 1u << 4;
constexpr std::uint32_t lse_clock = 1u << 20;
constexpr std::uint32_t quick     = 1u << 21;
constexpr std::uint32_t rdy       = 1u << 15;
constexpr std::uint32_t itef      = 1u << 0;
constexpr std::uint32_t iteen     = 1u << 0;
constexpr std::uint64_t cycle_ps  = 31'250;
constexpr std::uint64_t enable_ps = 3712 * cycle_ps;
constexpr std::uint64_t fall_ps   = 20 * cycle_ps;
constexpr std::uint32_t dts_irq   = 113;

auto smp_of(std::uint32_t value) -> std::uint32_t
{
  return value << 16;
}

auto divider_of(std::uint32_t value) -> std::uint32_t
{
  return value << 24;
}

class pulse_source final : public popcorn::testing::inert_model, public stm32::trigger_source
{
public:
  pulse_source(popcorn::periph::model_context& ctx, std::string signal)
      : out_{ctx.peers, std::move(signal)}
  {}

  void interest_changed() override
  {}

  [[nodiscard]] auto produces(std::string_view signal) const -> bool override
  {
    return signal == out_.signal();
  }

  [[nodiscard]] auto level(std::string_view) const -> std::optional<bool> override
  {
    return high_;
  }

  void drive(bool high, std::uint64_t at_ps)
  {
    high_ = high;
    out_.edge(high ? stm32::trigger_edge::rising : stm32::trigger_edge::falling, at_ps);
  }

private:
  stm32::trigger_output out_;
  bool                  high_{};
};

void drive_all_sources(core::machine_options& options)
{
  for(auto const& [peripheral, signal] : {
          std::pair{"LPTIM1", "lptim1_ch1"},
          std::pair{"LPTIM2", "lptim2_ch1"},
          std::pair{"LPTIM3", "lptim3_ch1"},
          std::pair{"EXTI",   "exti13"    },
  })
  {
    options.models.insert_or_assign(
        peripheral,
        [signal](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&)
            -> std::shared_ptr<popcorn::periph::model> {
          return std::make_shared<pulse_source>(ctx, signal);
        });
  }
}

void produce_nothing_on_lptim2(core::machine_options& options)
{
  options.models.insert_or_assign(
      "LPTIM2",
      [](popcorn::periph::model_context&,
         popcorn::peripheral_desc const&) -> std::shared_ptr<popcorn::periph::model> {
        return std::make_shared<popcorn::testing::inert_model>();
      });
}

struct bench
{
  std::unique_ptr<popcorn::testing::stm32_fixture> f;
  std::vector<core::log_record>                    logged;
  core::hook_handle                                sink;

  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;

  explicit bench(
      bool                                        strict  = false,
      double                                      celsius = 30.0,
      std::function<void(core::machine_options&)> tweak   = nullptr)
  {
    auto options = popcorn::testing::stm32_options();
    if(tweak)
    {
      tweak(options);
    }
    options.strict_peripherals = strict;
    stm32::board board;
    board.thermal.die_c   = celsius;
    options.hidden_models = stm32::hidden_models(board);
    f                     = std::make_unique<popcorn::testing::stm32_fixture>(
        h573(), "h573_rcc_ll", std::move(options));
    f->set("pc", sym("h573_rcc_ll", "idle"));
    sink = f->target->add_log_sink([this](core::log_record const& record) {
      if(record.kind == core::log_kind::model_warning and record.peripheral == "DTS")
      {
        logged.push_back(record);
      }
    });
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"APB1HENR", "DTSEN"}
    });
  }

  [[nodiscard]] auto at(std::string_view reg) const -> popcorn::address
  {
    auto const& desc  = f->target->peripheral("DTS").description();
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

  [[nodiscard]] auto now_ps() const -> std::uint64_t
  {
    return f->target->virtual_clock().time().ps;
  }

  void idle_to(std::uint64_t ps) const
  {
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{1'000'000'000}, .until_time = vtime{ps}}).reason
        == stop_reason::time);
  }

  void idle(std::uint64_t ps) const
  {
    idle_to(now_ps() + ps);
  }

  [[nodiscard]] static auto pclk_hz() -> std::uint64_t
  {
    return 32'000'000;
  }

  [[nodiscard]] auto dues() const -> std::vector<std::uint64_t>
  {
    auto const& units = f->target->description().peripherals;
    auto const  found =
        std::ranges::find(units, std::string_view{"DTS"}, &popcorn::peripheral_desc::name);
    REQUIRE(found != units.end());
    auto const                 owner = static_cast<std::uint32_t>(found - units.begin());
    std::vector<std::uint64_t> out;
    for(auto const& event : f->target->snapshot().data().events.pending)
    {
      if(event.id.owner == owner)
      {
        out.push_back(event.due_ps);
      }
    }
    std::ranges::sort(out);
    return out;
  }

  void celsius(double value) const
  {
    auto* const source = f->model_of<stm32::die_temperature_source>("ANALOG");
    REQUIRE(source != nullptr);
    source->set_celsius(value);
  }

  void lse_on() const
  {
    auto&             rcc   = f->target->peripheral("RCC");
    auto const* const found = popcorn::find_register(rcc.description(), "RCC_BDCR");
    REQUIRE(found != nullptr);
    auto const field =
        std::ranges::find(found->fields, std::string_view{"LSEON"}, &popcorn::field_desc::name);
    REQUIRE(field != found->fields.end());
    REQUIRE(f->target->model("RCC")
                ->on_write(
                    rcc, found->offset, 4, rcc.peek(found->offset),
                    rcc.peek(found->offset) | (1u << field->lsb), {.pc = 0, .now = icount{0}})
                .has_value());
    idle(1'000'000'000);
  }

  void enabled(std::uint32_t extra = 0) const
  {
    write("CFGR1", en | extra);
    idle(enable_ps + 1'000'000);
    REQUIRE((read("SR") & rdy) != 0);
  }

  void drive(std::string_view name, bool high) const
  {
    auto* const source = f->model_of<pulse_source>(name);
    REQUIRE(source != nullptr);
    source->drive(high, now_ps());
  }

  void pulse_reset() const
  {
    popcorn::testing::rcc_reset_pulse(*f, "RCC_APB1HRSTR", "DTSRST");
  }
};

auto ptat(double celsius) -> double
{
  return 724'000.0 + 2140.0 * (celsius - 30.0);
}

auto pclk_count(std::uint64_t hz, std::uint32_t smp, double celsius) -> std::uint32_t
{
  return static_cast<std::uint32_t>(std::floor(static_cast<double>(hz) * smp / ptat(celsius)));
}

auto lse_count(std::uint32_t smp, double celsius) -> std::uint32_t
{
  return static_cast<std::uint32_t>(std::floor(ptat(celsius) * smp / 32'768.0));
}
}

TEST_CASE("measured, board-checks 21 row 4: the factory registers read the H573 values")
{
  bench const b;
  CHECK(b.read("T0VALR1") == 0x1C48);
  CHECK(b.read("RAMPVALR") == 0x085C);
  CHECK(b.read("CFGR1") == 0);
  CHECK(b.read("SR") == 0);
  CHECK(b.read("DR") == 0);
}

TEST_CASE("a write to a factory register or to DR changes nothing, the factory write warns once")
{
  bench const b;
  b.write("T0VALR1", 0x1234);
  b.write("T0VALR1", 0x4321);
  b.write("RAMPVALR", 0x1);
  b.write("DR", 0xFFFF);
  CHECK(b.read("T0VALR1") == 0x1C48);
  CHECK(b.read("RAMPVALR") == 0x085C);
  CHECK(b.read("DR") == 0);
  CHECK(b.logged.size() == 1);
}

TEST_CASE("a write to a factory register raises under strict_peripherals and keeps the value")
{
  bench const b{true};
  CHECK_FALSE(b.try_write("T0VALR1", 0x1234));
  CHECK(b.read("T0VALR1") == 0x1C48);
}

TEST_CASE("TS1_RDY rises 116 us, the datasheet maximum, after TS1_EN")
{
  bench const b;
  b.write("CFGR1", en);
  auto const at = b.now_ps();
  CHECK(b.dues() == std::vector<std::uint64_t>{at + enable_ps});
  CHECK((b.read("SR") & rdy) == 0);
  b.idle_to(at + enable_ps - 1'000'000);
  CHECK((b.read("SR") & rdy) == 0);
  b.idle_to(at + enable_ps);
  CHECK((b.read("SR") & rdy) != 0);
}

TEST_CASE("TS1_EN cleared cancels the enable delay and clears TS1_RDY")
{
  bench const b;
  b.write("CFGR1", en);
  b.idle(enable_ps / 2);
  b.write("CFGR1", 0);
  CHECK(b.dues().empty());
  b.idle(enable_ps * 2);
  CHECK((b.read("SR") & rdy) == 0);
  b.enabled();
  b.write("CFGR1", 0);
  CHECK((b.read("SR") & rdy) == 0);
}

TEST_CASE(
    "measured, board-checks 27: PCLK mode DR follows the formula at every temperature and SMP_TIME")
{
  for(auto const celsius : {25.0, 30.0, 85.0, 130.0})
  {
    bench const b{false, celsius};
    for(std::uint32_t smp = 1; smp <= 15; ++smp)
    {
      CAPTURE(celsius);
      CAPTURE(smp);
      b.write("CFGR1", 0);
      b.enabled(smp_of(smp) | divider_of(64));
      b.write("CFGR1", en | start | smp_of(smp) | divider_of(64));
      b.idle(10'000'000'000);
      CHECK(b.read("DR") == pclk_count(b.pclk_hz(), smp, celsius));
      b.write("CFGR1", en | smp_of(smp) | divider_of(64));
    }
  }
}

TEST_CASE("TS1_SMP_TIME 0 and 1 both measure one period")
{
  bench const b;
  b.enabled(smp_of(0) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(0) | divider_of(64));
  b.idle(1'000'000'000);
  CHECK(b.read("DR") == pclk_count(b.pclk_hz(), 1, 30.0));
}

TEST_CASE("measured, board-checks 27: at 30 deg C, SMP_TIME 15 and divider 64 DR is 662, no warn")
{
  bench const b;
  REQUIRE(b.pclk_hz() == 32'000'000);
  b.enabled(smp_of(15) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(15) | divider_of(64));
  b.idle(1'000'000'000);
  CHECK(b.read("DR") == 662);
  CHECK(b.logged.empty());
}

TEST_CASE(
    "a DTS input at or above 1 MHz logs one warning, the count stays and strict does not raise")
{
  bench const b{true};
  b.enabled(smp_of(15) | divider_of(1));
  for(int run = 0; run < 2; ++run)
  {
    b.write("CFGR1", en | start | smp_of(15) | divider_of(1));
    b.idle(1'000'000'000);
    CHECK(b.read("DR") == 662);
    b.write("CFGR1", en | smp_of(15) | divider_of(1));
  }
  CHECK(b.logged.size() == 1);
}

TEST_CASE("the divider boundary at 32 MHz is 32 (1.0 MHz, warns) and 33 (0.97 MHz, no warning)")
{
  for(auto const& [divider, warns] : {
          std::pair{32u, true },
          std::pair{33u, false},
          std::pair{0u,  true }
  })
  {
    CAPTURE(divider);
    bench const b;
    b.enabled(smp_of(1) | divider_of(divider));
    b.write("CFGR1", en | start | smp_of(1) | divider_of(divider));
    b.idle(1'000'000'000);
    CHECK((b.logged.size() == 1) == warns);
  }
}

TEST_CASE(
    "measured, board-checks 22 row 13: the PCLK time to ITEF is the count plus the calibration")
{
  for(auto const& [divider, calibration] : {
          std::pair{1u,  320u },
          std::pair{64u, 9024u},
          std::pair{33u, 4741u}
  })
  {
    CAPTURE(divider);
    bench const b;
    b.write("ITENR", iteen);
    b.enabled(smp_of(1) | divider_of(divider));
    b.write("CFGR1", en | start | smp_of(1) | divider_of(divider));
    auto const at     = b.now_ps();
    auto const cycles = 44ull + calibration;
    auto const due    = at + cycles * 1'000'000'000'000ull / 32'000'000ull;
    auto const dues   = b.dues();
    REQUIRE(dues.size() == 2);
    CHECK(dues.back() == due);
    b.idle_to(due - 1'000'000);
    CHECK((b.read("SR") & itef) == 0);
    b.idle_to(due);
    CHECK((b.read("SR") & (itef | rdy)) == (itef | rdy));
  }
}

TEST_CASE("measured, board-checks 21 row 5: TS1_RDY falls 20 cycles after the start write")
{
  bench const b;
  b.enabled();
  b.write("CFGR1", en | start);
  auto const at = b.now_ps();
  CHECK((b.read("SR") & rdy) != 0);
  b.idle_to(at + fall_ps);
  CHECK((b.read("SR") & rdy) == 0);
}

TEST_CASE(
    "measured, board-checks 22 row 13: the LSE ITEF comes 46740 + 980 x SMP_TIME cycles after the "
    "start and RDY 7800 later")
{
  for(auto const smp : {1u, 8u, 14u})
  {
    CAPTURE(smp);
    bench const b;
    b.lse_on();
    b.write("ITENR", iteen);
    b.enabled(lse_clock | smp_of(smp));
    b.write("CFGR1", en | start | lse_clock | smp_of(smp));
    auto const at    = b.now_ps();
    auto const itef_ = at + (46'740 + 980ull * smp) * cycle_ps;
    CHECK(b.dues().back() == itef_ + 7800 * cycle_ps);
    b.idle_to(itef_ - 1'000'000);
    CHECK((b.read("SR") & itef) == 0);
    b.idle_to(itef_);
    CHECK((b.read("SR") & itef) != 0);
    CHECK((b.read("SR") & rdy) == 0);
    CHECK(b.read("DR") == lse_count(smp, 30.0));
    b.idle_to(itef_ + 7800 * cycle_ps);
    CHECK((b.read("SR") & rdy) != 0);
  }
}

TEST_CASE("measured, board-checks 21 row 5: LSE mode gives DR 22 at SMP_TIME 1 and 309 at 14")
{
  bench const b;
  b.lse_on();
  for(auto const& [smp, expected] : {
          std::pair{1u,  22u },
          std::pair{14u, 309u}
  })
  {
    b.write("CFGR1", 0);
    b.enabled(lse_clock | smp_of(smp));
    b.write("CFGR1", en | start | lse_clock | smp_of(smp));
    b.idle(100'000'000'000);
    CHECK(b.read("DR") == expected);
  }
}

TEST_CASE("inferred: a quick LSE measurement drops the fixed calibration time")
{
  bench const b;
  b.lse_on();
  b.enabled(lse_clock | quick | smp_of(4));
  b.write("CFGR1", en | start | lse_clock | quick | smp_of(4));
  auto const at = b.now_ps();
  CHECK(b.dues().front() == at + fall_ps);
  CHECK(b.dues()[1] == at + 4 * 980 * cycle_ps);
}

TEST_CASE("inferred: Q_MEAS_OPT has no effect in PCLK mode")
{
  bench const plain;
  plain.enabled(smp_of(2) | divider_of(64));
  plain.write("CFGR1", en | start | smp_of(2) | divider_of(64));
  auto const  plain_time = plain.dues().back() - plain.now_ps();
  bench const fast;
  fast.enabled(quick | smp_of(2) | divider_of(64));
  fast.write("CFGR1", en | start | quick | smp_of(2) | divider_of(64));
  CHECK(fast.dues().back() - fast.now_ps() == plain_time);
}

TEST_CASE("inferred: with the LSE off an LSE-mode measurement never ends and logs one warning")
{
  bench const b;
  b.write("ITENR", iteen);
  b.enabled(lse_clock | smp_of(1));
  b.write("CFGR1", en | start | lse_clock | smp_of(1));
  b.idle(1'000'000'000'000);
  CHECK((b.read("SR") & itef) == 0);
  CHECK((b.read("SR") & rdy) == 0);
  CHECK(b.logged.size() == 1);
}

TEST_CASE("TS1_ITEF sets only with TS1_ITEEN, ICIFR clears it and DTS_IRQn follows")
{
  bench const b;
  b.enabled(smp_of(1) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(1) | divider_of(64));
  b.idle(1'000'000'000);
  CHECK((b.read("SR") & itef) == 0);
  CHECK_FALSE(b.f->pending(dts_irq));
  b.write("CFGR1", en | smp_of(1) | divider_of(64));
  b.write("ITENR", iteen);
  b.write("CFGR1", en | start | smp_of(1) | divider_of(64));
  b.idle(1'000'000'000);
  CHECK((b.read("SR") & itef) != 0);
  CHECK(b.f->pending(dts_irq));
  b.write("ICIFR", 1);
  CHECK((b.read("SR") & itef) == 0);
  CHECK(b.read("ICIFR") == 0);
  REQUIRE(b.f->target->mem()
              .write(0xE000'E280 + 4 * (dts_irq / 32), 4, 1u << (dts_irq % 32))
              .has_value());
  CHECK_FALSE(b.f->pending(dts_irq));
}

TEST_CASE("TS1_START kept at 1 restarts the measurement when TS1_RDY rises")
{
  bench const b;
  b.enabled(smp_of(1) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(1) | divider_of(64));
  auto const first = b.dues().back();
  b.idle_to(first);
  CHECK(b.dues().size() == 2);
  b.write("CFGR1", en | smp_of(1) | divider_of(64));
  b.idle(1'000'000'000);
  CHECK(b.dues().empty());
}

TEST_CASE(
    "a start written before TS1_RDY waits for it and a second start while measuring is ignored")
{
  bench const b;
  b.write("CFGR1", en | start | smp_of(1) | divider_of(64));
  auto const at = b.now_ps();
  CHECK(b.dues() == std::vector<std::uint64_t>{at + enable_ps});
  b.idle_to(at + enable_ps);
  auto const dues = b.dues();
  REQUIRE(dues.size() == 2);
  b.write("CFGR1", en | start | smp_of(1) | divider_of(64) | (1u << 8));
  CHECK(b.dues() == dues);
}

TEST_CASE("a software start with TS1_INTRIG_SEL other than 0 starts nothing")
{
  bench const b;
  b.enabled(smp_of(1) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(1) | divider_of(64) | (1u << 8));
  b.idle(1'000'000'000);
  CHECK(b.dues().empty());
  CHECK(b.read("DR") == 0);
}

TEST_CASE("inferred: a temperature change after the start leaves the running measurement alone")
{
  bench const b;
  b.enabled(smp_of(15) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(15) | divider_of(64));
  b.celsius(130.0);
  b.idle_to(b.dues().back());
  CHECK(b.read("DR") == pclk_count(32'000'000, 15, 30.0));
  b.write("CFGR1", en | smp_of(15) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(15) | divider_of(64));
  b.idle(1'000'000'000);
  CHECK(b.read("DR") == pclk_count(32'000'000, 15, 130.0));
}

TEST_CASE("a CFGR1 change after the start leaves the running measurement alone")
{
  bench const b;
  b.enabled(smp_of(15) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(15) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(1) | divider_of(64));
  b.idle_to(b.dues().back());
  CHECK(b.read("DR") == pclk_count(32'000'000, 15, 30.0));
}

TEST_CASE(
    "an RCC DTSRST pulse during a measurement cancels it and an old due does not end a new one")
{
  bench const b;
  b.write("ITENR", iteen);
  b.enabled(smp_of(15) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(15) | divider_of(64));
  auto const first_end = b.dues().back();
  b.idle(1'000'000);
  b.pulse_reset();
  CHECK(b.dues().empty());
  CHECK(b.read("CFGR1") == 0);
  CHECK(b.read("SR") == 0);
  CHECK(b.read("T0VALR1") == 0x1C48);
  b.write("CFGR1", en);
  b.idle_to(first_end + 1'000'000);
  CHECK((b.read("SR") & itef) == 0);
}

TEST_CASE("a snapshot taken during a measurement restores it into a machine never reset")
{
  bench const b;
  b.write("ITENR", iteen);
  b.enabled(smp_of(15) | divider_of(64));
  b.write("CFGR1", en | start | smp_of(15) | divider_of(64));
  auto const bytes = core::encode_snapshot(b.f->target->snapshot().data());
  auto const due   = b.dues().back();

  stm32::board board;
  auto         options  = popcorn::testing::stm32_options();
  options.hidden_models = stm32::hidden_models(board);
  popcorn::testing::stm32_fixture fresh{
      popcorn::testing::no_reset, h573(), "h573_rcc_ll", std::move(options)};
  fresh.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  auto const run = [&](std::uint64_t ps) {
    REQUIRE(
        fresh.run_to_stop({.max_instructions = icount{1'000'000'000}, .until_time = vtime{ps}})
            .reason
        == stop_reason::time);
  };
  run(due);
  auto const word = fresh.target->mem().read(b.at("DR"), 4);
  REQUIRE(word.has_value());
  CHECK(*word == 662);
  auto const status = fresh.target->mem().read(b.at("SR"), 4);
  REQUIRE(status.has_value());
  CHECK((*status & itef) != 0);
}

namespace
{
constexpr std::uint32_t itleen     = 1u << 1;
constexpr std::uint32_t ithen      = 1u << 2;
constexpr std::uint32_t aiteen     = 1u << 4;
constexpr std::uint32_t aitlen     = 1u << 5;
constexpr std::uint32_t aithen     = 1u << 6;
constexpr std::uint32_t all_enable = 0x77;
constexpr std::uint32_t flag_mask  = 0x77;
constexpr std::uint32_t itlf       = 1u << 1;
constexpr std::uint32_t ithf       = 1u << 2;
constexpr std::uint32_t aitef      = 1u << 4;
constexpr std::uint32_t aitlf      = 1u << 5;
constexpr std::uint32_t aithf      = 1u << 6;
constexpr std::uint32_t pclk_cfg   = (4u << 16) | (64u << 24);
constexpr std::uint32_t lse_cfg    = lse_clock | (14u << 16);
constexpr double        board_c    = 33.4;
constexpr std::uint64_t pclk_idle  = 2'000'000'000;
constexpr std::uint64_t lse_idle   = 5'000'000'000;

auto sr_after(
    bench const&  b,
    std::uint32_t itr1,
    std::uint32_t enables,
    std::uint32_t cfg,
    std::uint64_t idle_ps) -> std::uint32_t
{
  b.write("ICIFR", flag_mask);
  b.write("ITR1", itr1);
  b.write("ITENR", enables);
  b.write("CFGR1", en | start | cfg);
  b.write("CFGR1", en | cfg);
  b.idle(idle_ps);
  return b.read("SR") & flag_mask;
}

auto thresholds(std::uint32_t high, std::uint32_t low) -> std::uint32_t
{
  return high << 16 | low;
}
}

TEST_CASE("measured, board-checks 22 row 15: the six ITR1 words at DR 175 give the board SR")
{
  bench const b{false, board_c};
  b.enabled(pclk_cfg);
  for(auto const& [itr1, expected] : {
          std::pair{0xFFFF0000u, 0x1u},
          std::pair{0x00000000u, 0x5u},
          std::pair{0xFFFFFFFFu, 0x3u},
          std::pair{0x00AA0000u, 0x5u},
          std::pair{0xFFFF00B4u, 0x3u},
          std::pair{0x00B400AAu, 0x1u},
  })
  {
    CAPTURE(itr1);
    CHECK(sr_after(b, itr1, all_enable, pclk_cfg, pclk_idle) == expected);
    CHECK(b.read("DR") == 175);
  }
}

TEST_CASE("measured, board-checks 22 row 15: the asynchronous flags stay clear in PCLK mode")
{
  bench const b{false, board_c};
  b.enabled(pclk_cfg);
  CHECK(sr_after(b, 0, all_enable, pclk_cfg, pclk_idle) == (itef | ithf));
}

TEST_CASE("inferred: equality at a threshold sets the flag and its neighbours decide, PCLK mode")
{
  bench const b{false, board_c};
  b.enabled(pclk_cfg);
  CHECK(sr_after(b, thresholds(175, 0), all_enable, pclk_cfg, pclk_idle) == (itef | ithf));
  CHECK(sr_after(b, thresholds(176, 0), all_enable, pclk_cfg, pclk_idle) == itef);
  CHECK(sr_after(b, thresholds(174, 0), all_enable, pclk_cfg, pclk_idle) == (itef | ithf));
  CHECK(sr_after(b, thresholds(0xFFFF, 175), all_enable, pclk_cfg, pclk_idle) == (itef | itlf));
  CHECK(sr_after(b, thresholds(0xFFFF, 174), all_enable, pclk_cfg, pclk_idle) == itef);
  CHECK(sr_after(b, thresholds(0xFFFF, 176), all_enable, pclk_cfg, pclk_idle) == (itef | itlf));
}

TEST_CASE("inferred: equality at a threshold sets the flag and its neighbours decide, LSE mode")
{
  bench const b;
  b.lse_on();
  b.enabled(lse_cfg);
  auto const count = lse_count(14, 30.0);
  REQUIRE(count == 309);
  auto const all = itef | aitef;
  CHECK(sr_after(b, thresholds(count, 0), all_enable, lse_cfg, lse_idle) == (all | ithf | aithf));
  CHECK(sr_after(b, thresholds(count + 1, 0), all_enable, lse_cfg, lse_idle) == all);
  CHECK(
      sr_after(b, thresholds(count - 1, 0), all_enable, lse_cfg, lse_idle) == (all | ithf | aithf));
  CHECK(
      sr_after(b, thresholds(0xFFFF, count), all_enable, lse_cfg, lse_idle)
      == (all | itlf | aitlf));
  CHECK(sr_after(b, thresholds(0xFFFF, count - 1), all_enable, lse_cfg, lse_idle) == all);
  CHECK(
      sr_after(b, thresholds(0xFFFF, count + 1), all_enable, lse_cfg, lse_idle)
      == (all | itlf | aitlf));
}

TEST_CASE("inferred: a higher temperature trips ITLF in PCLK mode and ITHF in LSE mode")
{
  bench const pclk;
  pclk.enabled(pclk_cfg);
  auto const cold = pclk_count(32'000'000, 4, 30.0);
  pclk.celsius(80.0);
  CHECK(sr_after(pclk, thresholds(cold, cold), all_enable, pclk_cfg, pclk_idle) == (itef | itlf));
  bench const lse;
  lse.lse_on();
  lse.enabled(lse_cfg);
  auto const low = lse_count(14, 30.0);
  lse.celsius(80.0);
  CHECK(
      sr_after(lse, thresholds(low, low), all_enable, lse_cfg, lse_idle)
      == (itef | aitef | ithf | aithf));
}

TEST_CASE("inferred: a flag sets only while its own enable is set")
{
  bench const b{false, board_c};
  b.enabled(pclk_cfg);
  CHECK(sr_after(b, 0, 1, pclk_cfg, pclk_idle) == itef);
  CHECK(sr_after(b, 0, ithen, pclk_cfg, pclk_idle) == ithf);
  CHECK(sr_after(b, 0xFFFFFFFF, itleen, pclk_cfg, pclk_idle) == itlf);
  CHECK(sr_after(b, 0xFFFFFFFF, ithen, pclk_cfg, pclk_idle) == 0);
  CHECK(sr_after(b, 0, 0, pclk_cfg, pclk_idle) == 0);
}

TEST_CASE("inferred: the asynchronous flags set in LSE mode with their own enables only")
{
  bench const b;
  b.lse_on();
  b.enabled(lse_cfg);
  CHECK(sr_after(b, 0, aiteen, lse_cfg, lse_idle) == aitef);
  CHECK(sr_after(b, 0, aithen, lse_cfg, lse_idle) == aithf);
  CHECK(sr_after(b, 0, aithen | ithen, lse_cfg, lse_idle) == (aithf | ithf));
  CHECK(sr_after(b, 0xFFFFFFFF, aithen, lse_cfg, lse_idle) == 0);
  CHECK(sr_after(b, 0, aitlen | aithen | aiteen, lse_cfg, lse_idle) == (aitef | aithf));
  CHECK(sr_after(b, 0xFFFFFFFF, aitlen, lse_cfg, lse_idle) == aitlf);
  CHECK(sr_after(b, 0, all_enable, lse_cfg, lse_idle) == (itef | ithf | aitef | aithf));
  b.write("ICIFR", flag_mask);
  CHECK(b.read("SR") % 0x80 == 0);
}

TEST_CASE("ICIFR clears only the flags it names and DTS_IRQn follows the synchronous flags")
{
  bench const b{false, board_c};
  b.enabled(pclk_cfg);
  CHECK(sr_after(b, thresholds(0xFFFF, 0xFFFF), all_enable, pclk_cfg, pclk_idle) == (itef | itlf));
  CHECK(b.f->pending(dts_irq));
  b.write("ICIFR", 1);
  CHECK((b.read("SR") & flag_mask) == itlf);
  CHECK(b.f->pending(dts_irq));
  b.write("ICIFR", itlf);
  CHECK((b.read("SR") & flag_mask) == 0);
  REQUIRE(b.f->target->mem()
              .write(0xE000'E280 + 4 * (dts_irq / 32), 4, 1u << (dts_irq % 32))
              .has_value());
  CHECK_FALSE(b.f->pending(dts_irq));
}

TEST_CASE("clearing the enable of a set flag lowers DTS_IRQn and setting it raises it again")
{
  auto const clear_pending = [](bench const& b) {
    REQUIRE(b.f->target->mem()
                .write(0xE000'E280 + 4 * (dts_irq / 32), 4, 1u << (dts_irq % 32))
                .has_value());
  };
  for(auto const& [itr1, enable, flag] : {
          std::tuple{0xFFFFFFFFu, itleen, itlf},
          std::tuple{0x00000000u, ithen,  ithf},
  })
  {
    CAPTURE(flag);
    bench const b{false, board_c};
    b.enabled(pclk_cfg);
    CHECK(sr_after(b, itr1, enable, pclk_cfg, pclk_idle) == flag);
    CHECK(b.f->pending(dts_irq));
    b.write("ITENR", 0);
    clear_pending(b);
    CHECK_FALSE(b.f->pending(dts_irq));
    b.write("ITENR", enable);
    CHECK(b.f->pending(dts_irq));
  }
}

TEST_CASE("the asynchronous flags alone leave DTS_IRQn low")
{
  bench const b;
  b.lse_on();
  b.enabled(lse_cfg);
  CHECK(sr_after(b, 0, aiteen | aithen, lse_cfg, lse_idle) == (aitef | aithf));
  CHECK_FALSE(b.f->pending(dts_irq));
}

TEST_CASE("an ITHF with only ITHEN set raises DTS_IRQn and a masked ITLF does not")
{
  bench const b{false, board_c};
  b.enabled(pclk_cfg);
  CHECK(sr_after(b, 0xFFFFFFFF, itleen, pclk_cfg, pclk_idle) == itlf);
  CHECK(b.f->pending(dts_irq));
  REQUIRE(b.f->target->mem()
              .write(0xE000'E280 + 4 * (dts_irq / 32), 4, 1u << (dts_irq % 32))
              .has_value());
  b.write("ICIFR", flag_mask);
  CHECK(sr_after(b, 0, ithen, pclk_cfg, pclk_idle) == ithf);
  CHECK(b.f->pending(dts_irq));
}

namespace
{
constexpr std::array<std::pair<std::uint32_t, std::string_view>, 4> sources{
    {
     {1, "LPTIM1"},
     {2, "LPTIM2"},
     {3, "LPTIM3"},
     {4, "EXTI"},
     }
};

auto select_of(std::uint32_t value) -> std::uint32_t
{
  return value << 8;
}

auto sources_bench(bool strict = false) -> std::unique_ptr<bench>
{
  return std::make_unique<bench>(strict, 30.0, drive_all_sources);
}
}

TEST_CASE("a rising edge of the selected source starts a measurement with TS1_RDY set")
{
  for(auto const& [selector, name] : sources)
  {
    CAPTURE(name);
    auto const b = sources_bench();
    b->write("ITENR", iteen);
    b->enabled(pclk_cfg | select_of(selector));
    REQUIRE(b->dues().empty());
    b->drive(name, true);
    CHECK(b->dues().size() == 2);
    b->idle(pclk_idle);
    CHECK(b->read("DR") == pclk_count(32'000'000, 4, 30.0));
    CHECK((b->read("SR") & itef) != 0);
    CHECK((b->read("SR") & rdy) != 0);
    b->drive(name, false);
    CHECK(b->dues().empty());
  }
}

TEST_CASE("a trigger edge that lies before now starts the measurement at the edge")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg | select_of(1));
  b->idle(1'000'000);
  auto const  at     = b->now_ps() - 100'000;
  auto* const source = b->f->model_of<pulse_source>("LPTIM1");
  REQUIRE(source != nullptr);
  source->drive(true, at);
  auto const dues = b->dues();
  REQUIRE(dues.size() == 2);
  CHECK(dues.front() == at + fall_ps);
}

TEST_CASE("an edge of a source the select does not name starts nothing")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg | select_of(1));
  b->drive("LPTIM2", true);
  b->drive("LPTIM3", true);
  b->drive("EXTI", true);
  CHECK(b->dues().empty());
}

TEST_CASE("an edge with TS1_RDY clear is dropped and the source staying high starts nothing later")
{
  auto const b = sources_bench();
  b->write("CFGR1", en | pclk_cfg | select_of(1));
  b->drive("LPTIM1", true);
  CHECK(b->dues().size() == 1);
  b->idle(enable_ps + 1'000'000);
  CHECK((b->read("SR") & rdy) != 0);
  CHECK(b->dues().empty());
  b->drive("LPTIM1", false);
  CHECK(b->dues().empty());
  b->drive("LPTIM1", true);
  CHECK(b->dues().size() == 2);
}

TEST_CASE("an edge while a measurement runs is ignored and a falling edge starts nothing")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg | select_of(4));
  b->drive("EXTI", true);
  b->idle(1'000'000);
  auto const dues = b->dues();
  b->drive("EXTI", false);
  b->drive("EXTI", true);
  CHECK(b->dues() == dues);
  b->idle(pclk_idle);
  b->drive("EXTI", false);
  CHECK(b->dues().empty());
}

TEST_CASE("inferred: selecting a source that is already high gives a rising edge")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg);
  b->drive("LPTIM1", true);
  CHECK(b->dues().empty());
  b->write("CFGR1", en | pclk_cfg | select_of(1));
  CHECK(b->dues().size() == 2);
  b->idle(pclk_idle);
  b->write("CFGR1", en | pclk_cfg | select_of(2));
  CHECK(b->dues().empty());
  b->write("CFGR1", en | pclk_cfg | select_of(1));
  CHECK(b->dues().size() == 2);
}

TEST_CASE("inferred: a hardware trigger needs no TS1_START and a software start does not follow it")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg | select_of(3));
  b->write("CFGR1", en | start | pclk_cfg | select_of(3));
  CHECK(b->dues().empty());
  b->drive("LPTIM3", true);
  CHECK(b->dues().size() == 2);
}

TEST_CASE("the real LPTIM and EXTI models produce the four trigger signals")
{
  bench const b;
  for(auto const& [selector, name] : sources)
  {
    CAPTURE(name);
    b.write("CFGR1", 0);
    b.write("CFGR1", en | pclk_cfg | select_of(selector));
  }
  CHECK(b.logged.empty());
}

TEST_CASE("a software EXTI13 event starts a measurement through the real EXTI")
{
  bench const b;
  b.enabled(pclk_cfg | select_of(4));
  auto const& exti  = b.f->target->peripheral("EXTI");
  auto const* found = popcorn::find_register(exti.description(), "EXTI_SWIER1");
  REQUIRE(found != nullptr);
  REQUIRE(
      b.f->target->mem().write(exti.description().base + found->offset, 4, 1u << 12).has_value());
  CHECK(b.dues().empty());
  REQUIRE(
      b.f->target->mem().write(exti.description().base + found->offset, 4, 1u << 13).has_value());
  CHECK(b.dues().size() == 2);
}

TEST_CASE("measured, board-checks 22 row 16: TS1_INTRIG_SEL 5 is refused with one warning")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg | select_of(5));
  CHECK(b->read("CFGR1") == (en | pclk_cfg | select_of(5)));
  REQUIRE(b->logged.size() == 1);
  CHECK(b->logged.front().message.find("1909 cycles") != std::string::npos);
  for(auto const& [selector, name] : sources)
  {
    b->drive(name, true);
    b->drive(name, false);
  }
  b->idle(pclk_idle);
  CHECK(b->dues().empty());
  CHECK(b->read("DR") == 0);
  b->write("CFGR1", en | pclk_cfg);
  b->write("CFGR1", en | pclk_cfg | select_of(5));
  CHECK(b->logged.size() == 1);
}

TEST_CASE("inferred: a reserved selector 6 to 15 is refused with one warning each")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg);
  for(std::uint32_t selector = 6; selector < 16; ++selector)
  {
    b->write("CFGR1", en | pclk_cfg | select_of(selector));
    b->drive("EXTI", true);
    b->drive("EXTI", false);
  }
  CHECK(b->logged.size() == 10);
  CHECK(b->dues().empty());
  b->write("CFGR1", en | pclk_cfg);
  b->write("CFGR1", en | pclk_cfg | select_of(9));
  CHECK(b->logged.size() == 10);
  CHECK(b->logged.front().message.find("reserved") != std::string::npos);
}

TEST_CASE("inferred: a source no model produces is refused with one warning")
{
  bench const b{false, 30.0, produce_nothing_on_lptim2};
  b.enabled(pclk_cfg | select_of(1));
  CHECK(b.logged.empty());
  b.write("CFGR1", en | pclk_cfg | select_of(2));
  REQUIRE(b.logged.size() == 1);
  CHECK(b.logged.front().message.find("lptim2_ch1") != std::string::npos);
  b.write("CFGR1", en | pclk_cfg | select_of(1));
  b.write("CFGR1", en | pclk_cfg | select_of(2));
  CHECK(b.logged.size() == 1);
}

TEST_CASE("under strict_peripherals a refused selector raises and keeps the old CFGR1")
{
  bench const b{true, 30.0, produce_nothing_on_lptim2};
  b.enabled(pclk_cfg | select_of(1));
  for(std::uint32_t selector : {2u, 5u, 6u, 15u})
  {
    CAPTURE(selector);
    CHECK_FALSE(b.try_write("CFGR1", en | pclk_cfg | select_of(selector)));
    CHECK(b.read("CFGR1") == (en | pclk_cfg | select_of(1)));
  }
}

TEST_CASE("a snapshot restored into a never-reset machine lets the real LPTIM1 start a measurement")
{
  constexpr std::uint32_t lptim_enable  = 1u << 0;
  constexpr std::uint32_t lptim_cntstrt = 1u << 2;
  constexpr std::uint32_t cc1e          = 1u << 1;
  constexpr std::uint32_t cmp1ok        = 1u << 3;
  constexpr std::uint32_t arrok         = 1u << 4;
  constexpr std::uint32_t dierok        = 1u << 24;
  constexpr std::uint64_t settle_ps     = 2'000'000;

  bench const b;
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"APB3ENR", "LPTIM1EN"}
  });
  b.enabled(pclk_cfg | select_of(1));
  auto const bytes = core::encode_snapshot(b.f->target->snapshot().data());

  stm32::board board;
  auto         options  = popcorn::testing::stm32_options();
  options.hidden_models = stm32::hidden_models(board);
  popcorn::testing::stm32_fixture fresh{
      popcorn::testing::no_reset, h573(), "h573_rcc_ll", std::move(options)};
  fresh.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  auto const base = fresh.target->peripheral("LPTIM1").description().base;
  auto const put  = [&](std::uint32_t offset, std::uint32_t value) {
    REQUIRE(fresh.target->mem().write(base + offset, 4, value).has_value());
  };
  auto const idle = [&] {
    auto const until = fresh.target->virtual_clock().time().ps + settle_ps;
    REQUIRE(
        fresh.run_to_stop({.max_instructions = icount{1'000'000'000}, .until_time = vtime{until}})
            .reason
        == stop_reason::time);
  };
  auto const owner = [&] {
    auto const& units = fresh.target->description().peripherals;
    return static_cast<std::uint32_t>(
        std::ranges::find(units, std::string_view{"DTS"}, &popcorn::peripheral_desc::name)
        - units.begin());
  }();
  auto const pending = [&] {
    return std::ranges::count_if(
        fresh.target->snapshot().data().events.pending,
        [&](auto const& event) { return event.id.owner == owner; });
  };
  put(0x0C, 0);
  put(0x10, lptim_enable);
  put(0x08, 0);
  idle();
  put(0x04, dierok);
  put(0x2C, cc1e);
  put(0x18, 5);
  idle();
  put(0x14, 2);
  idle();
  put(0x04, cmp1ok | arrok);
  REQUIRE(pending() == 0);
  put(0x10, lptim_enable | lptim_cntstrt);
  idle();
  CHECK(pending() >= 1);
}

TEST_CASE("a snapshot keeps the selected trigger and the sink listens after the restore")
{
  auto const b = sources_bench();
  b->enabled(pclk_cfg | select_of(2));
  auto const bytes = core::encode_snapshot(b->f->target->snapshot().data());

  stm32::board board;
  auto         options = popcorn::testing::stm32_options();
  drive_all_sources(options);
  options.hidden_models = stm32::hidden_models(board);
  popcorn::testing::stm32_fixture fresh{
      popcorn::testing::no_reset, h573(), "h573_rcc_ll", std::move(options)};
  fresh.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  auto* const lptim2 = fresh.model_of<pulse_source>("LPTIM2");
  auto* const lptim1 = fresh.model_of<pulse_source>("LPTIM1");
  REQUIRE(lptim2 != nullptr);
  REQUIRE(lptim1 != nullptr);
  auto const owner = [&] {
    auto const& units = fresh.target->description().peripherals;
    return static_cast<std::uint32_t>(
        std::ranges::find(units, std::string_view{"DTS"}, &popcorn::peripheral_desc::name)
        - units.begin());
  }();
  auto const pending = [&] {
    return std::ranges::count_if(
        fresh.target->snapshot().data().events.pending,
        [&](auto const& event) { return event.id.owner == owner; });
  };
  lptim1->drive(true, fresh.target->virtual_clock().time().ps);
  CHECK(pending() == 0);
  lptim2->drive(true, fresh.target->virtual_clock().time().ps);
  CHECK(pending() == 2);
}
