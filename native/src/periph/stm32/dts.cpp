#include "die_temperature.hpp"
#include "dts_rows.hpp"
#include "model_base.hpp"

#include <popcorn/core/clock.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace popcorn::periph::stm32
{
namespace
{
constexpr std::uint32_t ready_after_enable = 0;
constexpr std::uint32_t ready_falls        = 1;
constexpr std::uint32_t measurement_ends   = 2;
constexpr std::uint32_t ready_after_end    = 3;
constexpr std::size_t   event_kinds        = 4;
constexpr std::uint64_t ps_per_second      = 1'000'000'000'000;
constexpr double        lse_hz_nominal     = 32'768.0;

struct dts_state
{
  std::uint64_t                          generation{};
  std::array<std::uint64_t, event_kinds> event{};
  std::uint32_t                          measuring{};
  std::uint32_t                          mfreq{};
  std::uint32_t                          lse_mode{};

  friend auto operator==(dts_state const&, dts_state const&) -> bool = default;
};

/**
 * @brief Digital temperature sensor of the STM32H5, RM0481 section 29. `TS1_EN` makes `TS1_RDY`
 *        rise after the wake-up time. A software start, `TS1_START` written 1 with `TS1_INTRIG_SEL`
 *        0 and `TS1_RDY` set, or waiting for it, measures the die temperature of the machine,
 *        `m.analog.temperature`, read at the start. The PTAT frequency is 100 x `FMT0` plus `RAMP`
 *        times the temperature above T0, in Hertz, and `DR.TS1_MFREQ` is the whole count of
 *        reference cycles of the selected clock, truncated, by the formulas of the `Formulas`
 *        group. `TS1_SMP_TIME` 0 and 1 mean 1. `TS1_RDY` falls shortly after the start and rises
 *        again with `TS1_ITEF` in PCLK mode or 7800 cycles later in LSE mode. `TS1_START` kept at 1
 *        restarts the measurement when `TS1_RDY` rises. `TS1_ITEF` sets at the end of a measurement
 *        only while `TS1_ITEEN` is set, `ICIFR` clears it, and `DTS_IRQn` is high while both are
 *        set. `T0VALR1` and `RAMPVALR` read the factory constants of the variant and `DR` is read
 *        only. A reset, the RCC `DTSRST` included, cancels the sequence. `CFGR1` values are read at
 *        the start, a later change leaves the running measurement alone. The hardware triggers, the
 *        thresholds and the asynchronous flags are not modelled and `OR` is plain storage.
 *
 * @limits dts DTS
 *
 * @group h5 rule "Formulas"
 * - `DR.TS1_MFREQ` is `F_PCLK x SMP / f_ptat` in PCLK mode and `f_ptat x SMP / F_LSE` in LSE mode,
 *   truncated, with `f_ptat` 100 x `FMT0` + `RAMP` x (T - 30 deg C) in Hertz, RM0481 29.3.7.
 *
 * @group h5 unmodelled
 * - A description without the `DTS_IRQn` number, one built with no CMSIS header, gets no interrupt
 *   line.
 * - The thresholds `ITR1`, the flags `TS1_ITLF`, `TS1_ITHF` and the asynchronous flags, and the
 *   hardware triggers `TS1_INTRIG_SEL` other than 0, which a software start does not follow.
 * - The Sleep and Stop modes where only the LSE runs, RM0481 29.3.4.
 *
 * @group h5 note "Measured"
 * - `T0VALR1` reads 0x1C48 and `RAMPVALR` 0x085C, and a LSE-mode measurement ends 46740 + 980 x
 *   SMP_TIME HCLK cycles at 32 MHz after the start, with `TS1_RDY` 7800 cycles later. The end
 *   moves by up to 34 cycles between runs, some runs raise `TS1_ITEF` one measurement late, and
 *   SMP_TIME 15 extrapolates the measured 1 to 14. Measured on an STM32H573IIKxQ, 2026-11-17.
 * - `DR` is an integer count and follows the formula to one count in both modes, 43 to 44 at
 *   SMP_TIME 1 and 657 to 659 at 15 in PCLK mode. Measured on an STM32H573IIKxQ, 2026-11-17.
 *
 * @group h5 deviation "Differs from the STM32H5 silicon"
 * - `TS1_RDY` rises 116 us after `TS1_EN`, the datasheet maximum. Silicon measured 83 to 224 us on
 *   an STM32H573IIKxQ, 2026-11-17, so a firmware fixed wait between 116 and 224 us passes here and
 *   can fail on silicon.
 * - `DR` carries no jitter: one count per temperature, silicon moves by one count between runs.
 * - In PCLK mode `TS1_RDY` rises with `TS1_ITEF`. On silicon it is erratic, medians of 900 to
 *   339000 cycles with ranges up to 2.6 million, unrelated to SMP_TIME, measured.
 * - Within the RM divider rule silicon reads 1 to 2 deg C above the LSE mode and the ADC, with a
 *   non-compliant `HSREF_CLK_DIV` up to 5.5 deg C above, measured on one STM32H573IIKxQ at one
 *   temperature. The model gives the RM count at the exact clock. A `HSREF_CLK_DIV` with
 *   `F_PCLK / HSREF_CLK_DIV` at or above 1 MHz logs one `model_warning` and does not raise under
 *   strict_peripherals.
 *
 * @group h5 rule "Inferred"
 * - The time to `TS1_ITEF` in PCLK mode is the count plus 320 cycles at `HSREF_CLK_DIV` 1 and 9024
 *   at 64, linear between, 0 meaning 1, inferred from the two measured values.
 * - `Q_MEAS_OPT` in LSE mode drops the fixed 46740 cycles of the time to `TS1_ITEF`, inferred,
 *   RM0481 29.3.9 gives no time. It has no effect in PCLK mode.
 * - `TS1_RDY` falls 625 ns after the start write in both modes, the 20 HCLK cycles measured in PCLK
 *   mode. In LSE mode the raw log shows 20 cycles in some runs and 949 to 980 in others, so 625 ns
 *   is inferred for it.
 * - A `HSREF_CLK_DIV` of 65 to 127 behaves as 64 in the time to `TS1_ITEF`, inferred.
 * - With `REFCLK_SEL` 1 and the LSE off the measurement never ends and one warning is logged,
 *   inferred, as the PCLK mode with its clock stopped.
 * - A temperature change after the start leaves the result alone, inferred.
 * - A write to `T0VALR1` or `RAMPVALR` is ignored with one warning and raises ModelError under
 *   strict_peripherals, inferred.
 * - `TS1_EN` cleared cancels the sequence and clears `TS1_RDY`, the flags stay, inferred.
 */
class dts final : public dispatch_model<dts, dts_state>, public bus_reset_listener
{
public:
  dts(model_context& ctx, peripheral_desc const& desc, dts_variant const& variant);

  void reset(register_file& regs, reset_kind kind) override;
  void on_bus_reset() override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  void load(std::span<std::byte const> in) override;

  void control_written(std::uint32_t old, std::uint32_t now);
  void enable_written(std::uint32_t old, std::uint32_t now);
  void clear_written(std::uint32_t old, std::uint32_t now);
  void data_written(std::uint32_t old, std::uint32_t now);
  void factory_written(std::uint32_t old, std::uint32_t now);
  void stored(std::uint32_t, std::uint32_t)
  {}

private:
  void               restore_reset_values();
  void               resolve_source();
  void               cancel_events();
  void               schedule(std::uint32_t kind, std::uint64_t ps);
  void               start_measurement();
  void               maybe_start();
  void               set_ready();
  void               refresh_line();
  [[nodiscard]] auto die_celsius() -> double;
  [[nodiscard]] auto ready() const -> bool;
  [[nodiscard]] auto calibration_cycles(std::uint32_t divider) const -> std::uint64_t;
  void               warn_once(bool& logged, std::string_view reg, std::string message);

  dts_variant             variant_;
  register_file&          regs_;
  irq_line*               line_;
  core::clock_domain      pclk_;
  core::clock_domain      lse_;
  reg_ref                 control_;
  reg_ref                 status_;
  reg_ref                 data_;
  reg_ref                 enable_regs_;
  reg_ref                 clear_;
  reg_ref                 zero_;
  reg_ref                 ramp_;
  field_ref               enabled_;
  field_ref               start_;
  field_ref               trigger_;
  field_ref               smp_;
  field_ref               refclk_;
  field_ref               quick_;
  field_ref               divider_;
  field_ref               rdy_;
  field_ref               itef_;
  field_ref               iteen_;
  field_ref               mfreq_;
  die_temperature_source* source_{};
  bool                    source_looked_{};
  bool                    factory_logged_{};
  bool                    divider_logged_{};
  bool                    stopped_logged_{};
  bool                    no_source_logged_{};
};

auto has_interrupt(model_context const& ctx) -> bool
{
  return std::ranges::contains(ctx.part.irqs, std::string_view{"DTS_IRQn"}, &irq_desc::name);
}

constexpr std::array<write_entry<dts>, 8> dts_writes{
    {
     {"CFGR1", &dts::control_written},
     {"T0VALR1", &dts::factory_written},
     {"RAMPVALR", &dts::factory_written},
     {"DR", &dts::data_written},
     {"SR", &dts::stored},
     {"ITENR", &dts::enable_written},
     {"ICIFR", &dts::clear_written},
     {"ITR1", &dts::stored},
     }
};

dts::dts(model_context& ctx, peripheral_desc const& desc, dts_variant const& variant)
    : dispatch_model{ctx, desc, "DTS", dts_writes}, variant_{variant}, regs_{ctx.regs},
      line_{has_interrupt(ctx) ? &irq("DTS_IRQn") : nullptr}, pclk_{ctx.clock.domain("pclk1")},
      lse_{ctx.clock.domain("lse")}, control_{reg("CFGR1")}, status_{reg("SR")}, data_{reg("DR")},
      enable_regs_{reg("ITENR")}, clear_{reg("ICIFR")}, zero_{reg("T0VALR1")},
      ramp_{reg("RAMPVALR")}, enabled_{field("CFGR1", "TS1_EN")},
      start_{field("CFGR1", "TS1_START")}, trigger_{field("CFGR1", "TS1_INTRIG_SEL")},
      smp_{field("CFGR1", "TS1_SMP_TIME")}, refclk_{field("CFGR1", "REFCLK_SEL")},
      quick_{field("CFGR1", "Q_MEAS_OPT")}, divider_{field("CFGR1", "HSREF_CLK_DIV")},
      rdy_{field("SR", "TS1_RDY")}, itef_{field("SR", "TS1_ITEF")},
      iteen_{field("ITENR", "TS1_ITEEN")}, mfreq_{field("DR", "TS1_MFREQ")}
{}

auto dts::ready() const -> bool
{
  return get(regs_, rdy_) != 0;
}

void dts::warn_once(bool& logged, std::string_view reg, std::string message)
{
  if(not std::exchange(logged, true))
  {
    warn(reg, std::move(message));
  }
}

void dts::resolve_source()
{
  if(not source_looked_ and not ctx_.peers.all().empty())
  {
    source_        = dynamic_cast<die_temperature_source*>(ctx_.peers.find("ANALOG"));
    source_looked_ = true;
  }
}

void dts::load(std::span<std::byte const> in)
{
  dispatch_model::load(in);
  resolve_source();
}

auto dts::die_celsius() -> double
{
  resolve_source();
  if(source_ == nullptr)
  {
    warn_once(
        no_source_logged_, "DR",
        "the machine has no die temperature source, the DTS measures 30 deg C");
    return 30.0;
  }
  return source_->celsius();
}

auto dts::calibration_cycles(std::uint32_t divider) const -> std::uint64_t
{
  auto const d    = std::clamp<std::uint32_t>(divider == 0 ? 1 : divider, 1, 64);
  auto const span = variant_.pclk_cal_d64 - variant_.pclk_cal_d1;
  return variant_.pclk_cal_d1 + (std::uint64_t{d - 1} * span + 31) / 63;
}

void dts::schedule(std::uint32_t kind, std::uint64_t ps)
{
  state_.event[kind] =
      ctx_.events.schedule_at(vtime{ctx_.clock.time().ps + ps}, kind, state_.generation, ctx_.clock)
      + 1;
}

void dts::cancel_events()
{
  for(auto& seq : state_.event)
  {
    if(seq != 0)
    {
      ctx_.events.cancel(seq - 1);
      seq = 0;
    }
  }
}

void dts::refresh_line()
{
  if(line_ == nullptr)
  {
    return;
  }
  if(get(regs_, itef_) != 0 and get(regs_, iteen_) != 0)
  {
    line_->raise();
  }
  else
  {
    line_->lower();
  }
}

void dts::maybe_start()
{
  auto const control = regs_.peek(control_.offset);
  if(enabled_.of(control) != 0
     and start_.of(control) != 0
     and trigger_.of(control) == 0
     and ready()
     and state_.measuring == 0)
  {
    start_measurement();
  }
}

void dts::set_ready()
{
  update(regs_, rdy_, 1);
  state_.measuring = 0;
  maybe_start();
}

void dts::start_measurement()
{
  auto const     control = regs_.peek(control_.offset);
  auto const     smp_raw = smp_.of(control);
  auto const     smp     = smp_raw == 0 ? 1u : smp_raw;
  auto const     lse     = refclk_.of(control) != 0;
  auto const     divider = divider_.of(control);
  constexpr auto t0      = 30.0;
  auto const     f_ptat =
      100.0 * variant_.fmt0 + static_cast<double>(variant_.ramp) * (die_celsius() - t0);
  state_.measuring          = 1;
  state_.lse_mode           = lse ? 1 : 0;
  std::uint64_t duration_ps = 0;
  double        count       = 0.0;
  bool          ends        = true;
  if(lse)
  {
    auto const hz = ctx_.clock.hz(lse_);
    count         = f_ptat * smp / lse_hz_nominal;
    if(hz == 0)
    {
      ends = false;
      warn_once(
          stopped_logged_, "CFGR1",
          "REFCLK_SEL selects the LSE and it is off, the measurement does not end");
    }
    auto const fixed = quick_.of(control) != 0 ? std::uint64_t{0} : variant_.lse_fixed_ps;
    duration_ps      = fixed + smp * variant_.lse_per_smp_ps;
  }
  else
  {
    auto const hz = ctx_.clock.hz(pclk_);
    count         = hz == 0 ? 0.0 : static_cast<double>(hz) * smp / f_ptat;
    if(hz == 0)
    {
      ends = false;
      warn_once(stopped_logged_, "CFGR1", "the DTS PCLK is stopped, the measurement does not end");
    }
    else
    {
      auto const input = hz / std::max<std::uint32_t>(divider, 1);
      if(input >= variant_.input_max_hz)
      {
        warn_once(
            divider_logged_, "CFGR1",
            std::format(
                "HSREF_CLK_DIV {} leaves the DTS input at {} Hz, RM0481 29.3.6 requires less than "
                "{} Hz for the calibration, silicon reads high",
                divider, input, variant_.input_max_hz));
      }
    }
  }
  auto const whole = static_cast<std::uint64_t>(std::floor(count));
  state_.mfreq     = static_cast<std::uint32_t>(whole);
  schedule(ready_falls, variant_.rdy_fall_ps);
  if(not ends)
  {
    return;
  }
  if(not lse)
  {
    auto const hz     = ctx_.clock.hz(pclk_);
    auto const cycles = whole + calibration_cycles(divider);
    duration_ps       = (cycles * ps_per_second + hz - 1) / hz;
  }
  schedule(measurement_ends, duration_ps);
  if(lse)
  {
    schedule(ready_after_end, duration_ps + variant_.lse_ready_ps);
  }
}

void dts::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if(payload != state_.generation or kind >= event_kinds)
  {
    return;
  }
  state_.event[kind] = 0;
  switch(kind)
  {
    case ready_after_enable:
      set_ready();
      break;
    case ready_falls:
      update(regs_, rdy_, 0);
      break;
    case measurement_ends:
    {
      update(regs_, mfreq_, state_.mfreq);
      if(get(regs_, iteen_) != 0)
      {
        update(regs_, itef_, 1);
        refresh_line();
      }
      if(state_.lse_mode == 0)
      {
        set_ready();
      }
      break;
    }
    case ready_after_end:
      set_ready();
      break;
    default:
      break;
  }
}

void dts::control_written(std::uint32_t old, std::uint32_t now)
{
  auto const was = enabled_.of(old) != 0;
  auto const is  = enabled_.of(now) != 0;
  if(is and not was)
  {
    schedule(ready_after_enable, variant_.enable_ps);
  }
  else if(was and not is)
  {
    cancel_events();
    state_.measuring = 0;
    update(regs_, rdy_, 0);
    return;
  }
  if(is)
  {
    maybe_start();
  }
}

void dts::enable_written(std::uint32_t, std::uint32_t)
{
  refresh_line();
}

void dts::clear_written(std::uint32_t, std::uint32_t now)
{
  auto status = regs_.peek(status_.offset);
  status &= ~(now & 0x77u);
  regs_.poke(status_.offset, status);
  regs_.poke(clear_.offset, 0);
  refresh_line();
}

void dts::data_written(std::uint32_t old, std::uint32_t)
{
  regs_.poke(data_.offset, old);
}

void dts::factory_written(std::uint32_t, std::uint32_t)
{
  regs_.poke(zero_.offset, static_cast<std::uint32_t>(variant_.fmt0 | (variant_.t0 << 16)));
  regs_.poke(ramp_.offset, variant_.ramp);
  warn_once_or_refuse(
      factory_logged_, "T0VALR1", zero_.offset,
      "a write to a factory calibration register is ignored");
}

void dts::reset(register_file&, reset_kind)
{
  restore_reset_values();
}

void dts::on_bus_reset()
{
  restore_reset_values();
}

void dts::restore_reset_values()
{
  resolve_source();
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  cancel_events();
  auto const generation = state_.generation + 1;
  state_                = {};
  state_.generation     = generation;
  regs_.poke(zero_.offset, static_cast<std::uint32_t>(variant_.fmt0 | (variant_.t0 << 16)));
  regs_.poke(ramp_.offset, variant_.ramp);
  if(line_ != nullptr)
  {
    line_->lower();
  }
}
}

auto dts_factory(dts_variant variant) -> model_factory
{
  return [variant](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<dts>(ctx, desc, variant);
  };
}

namespace
{
constexpr auto dts_row_table = std::to_array<builtin>({
    row_of<^^dts_factory, ^^h5_dts>(
        {.ip = "DTS", .ip_version_glob = "dts_v1_0_*", .families = family::h5}),
});
}

auto dts_rows() -> std::span<builtin const>
{
  return dts_row_table;
}
}
