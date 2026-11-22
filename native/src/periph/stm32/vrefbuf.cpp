#include "analog_peers.hpp"
#include "model_base.hpp"
#include "vrefbuf_rows.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace popcorn::periph::stm32
{
namespace
{
constexpr std::uint32_t ready_kind = 0;

struct vrefbuf_state
{
  std::uint64_t generation{};
  std::uint64_t ready_event{};
  std::uint32_t trim_written{};

  friend auto operator==(vrefbuf_state const&, vrefbuf_state const&) -> bool = default;
};

/**
 * @brief Voltage reference buffer of the STM32U5, RM0456 section 36, of the STM32H5, RM0481
 *        section 31, and of the STM32L4, RM0351 section 21. `CSR.ENVR` and `CSR.HIZ` select the
 *        mode, 00 off, 01 external reference, 10 internal reference, 11 hold. In the internal
 *        reference mode `CSR.VRR` rises `vrefbuf_variant::start_ps` after the write that enabled
 *        the buffer, the typical start-up time tSTART of the datasheet at a load capacitor of 1 to
 *        1.1 uF, inferred as the capacitor is a board property. A write that leaves the internal
 *        reference mode clears `VRR` and cancels the start-up, inferred. The hold mode keeps `VRR`
 *        at its last state and drops a start-up in progress, inferred. `CSR.VRS` selects the output
 *        voltage from `vrefbuf_variant::vrs_millivolts`, the model reports it through vref_source,
 *        which gives 0 while the buffer is off, not ready or in hold mode. A write of a reserved
 *        VRS code keeps the old VRS, logs once and raises `ModelError` under strict_peripherals
 *        with the old word restored, inferred: the manuals only call the codes reserved.
 *        `CCR.TRIM` is the model constant of the family at every reset. A VRS write on the
 *        STM32U5 and STM32H5 loads the TRIM of the new code, until a write to `CCR` stops the
 *        reload up to the next reset, inferred. Every reset kind and the RCC reset restore the
 *        description reset values, clear `VRR` and cancel the start-up. On the STM32L4 the RCC
 *        reset bit is `SYSCFGRST`, which also resets SYSCFG.
 *
 * @limits vrefbuf VREFBUF
 *
 * @group u5,h5,l4 unmodelled
 * - ADC and DAC conversions take the board supply as their reference, whatever VREFBUF drives.
 *   The model reports its level through vref_source.
 * - The load capacitor, the line and load regulation and the effects of ES0499 2.10.1 and ES0565
 *   2.8.1 are electrical and outside the model.
 *
 * @group u5,h5 deviation "Differs from RM0456 and RM0481"
 * - A `CSR.VRS` write with `ENVR` 1 is taken and loads the TRIM of the new code, where RM0456
 *   36.5.1 and RM0481 31.5.1 say the field is programmable only while `ENVR` is 0. Measured on an
 *   STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 *
 * @group u5,h5 note "Measured"
 * - `CCR.TRIM` reads 0x23 after reset. A VRS write loads 0x23, 0x25, 0x24 and 0x24 for the
 *   codes 0 to 3 on the STM32U5 and 0x23, 0x22 and 0x21 for the codes 0 to 2 on the STM32H5,
 *   with `ENVR` 0 or 1. Measured on an STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - VREF+ sits at the 3.3 V supply on both boards, so `VRR` was never observed to rise.
 *
 * @group u5,h5 rule "Inferred on the STM32U5 and STM32H5"
 * - `VRR` rises 240 us on the STM32U5, DS13086 Table 117 and DS13737 Table 115, and 500 us on the
 *   STM32H5, DS14121 Table 109 and DS14258 Table 108, after the write that enables the buffer,
 *   inferred. The typical tSTART at a load capacitor of 1 to 1.1 uF is taken, the capacitor is a
 *   board property.
 * - A write to `CCR` stops the TRIM reload of a VRS write up to the next reset, inferred from
 *   RM0456 36.4 and RM0481 31.4, not tested on a board.
 * - `VRR` reads 0 while `ENVR` is 0, a VRS write leaves `VRR` as it is, and hold mode drops a
 *   start-up in progress and starts it again when `HIZ` clears, inferred.
 * - A write of a reserved VRS code, 3 to 7 on the STM32H5 and 4 to 7 on the STM32U5, keeps the
 *   old VRS and logs one warning, inferred: RM0456 36.5.1 and RM0481 31.5.1 only list the codes as
 *   reserved and no board read-back exists.
 *
 * @group l4 rule "Inferred on the STM32L4"
 * - There is no L4 board result. The STM32L4 takes the rules of the STM32U5 and STM32H5 that
 *   RM0351 21 does not contradict, all inferred.
 * - A VRS write with `ENVR` 1 is taken, and `VRR` rises 500 us after the write that enables the
 *   buffer, tSTART of DS10198 and DS10199 at 1.1 uF, inferred.
 * - `CCR.TRIM` resets to 0x23, the value both measured parts reset to, and a VRS write loads no
 *   TRIM, RM0351 21.3 loads the calibration at reset only, inferred.
 */
class vrefbuf final : public dispatch_model<vrefbuf, vrefbuf_state>,
                      public bus_reset_listener,
                      public vref_source
{
public:
  vrefbuf(model_context& ctx, peripheral_desc const& desc, vrefbuf_variant const& variant);

  void               reset(register_file& regs, reset_kind kind) override;
  void               on_bus_reset() override;
  void               on_event(std::uint32_t kind, std::uint64_t payload) override;
  [[nodiscard]] auto buffer_millivolts() const -> std::uint32_t override;

  void control_written(std::uint32_t old, std::uint32_t now);
  void trim_changed(std::uint32_t old, std::uint32_t now);

private:
  void               restore_reset_values();
  void               start();
  void               cancel_start();
  [[nodiscard]] auto internal_reference(std::uint32_t word) const -> bool;
  [[nodiscard]] auto hold(std::uint32_t word) const -> bool;

  vrefbuf_variant variant_;
  register_file&  regs_;
  reg_ref         control_;
  field_ref       enable_;
  field_ref       hiz_;
  field_ref       ready_;
  field_ref       select_;
  field_ref       trim_;
  bool            reserved_logged_{};
};

constexpr std::array<write_entry<vrefbuf>, 2> vrefbuf_writes{
    {
     {"CSR", &vrefbuf::control_written},
     {"CCR", &vrefbuf::trim_changed},
     }
};

vrefbuf::vrefbuf(model_context& ctx, peripheral_desc const& desc, vrefbuf_variant const& variant)
    : dispatch_model{ctx, desc, "VREFBUF", vrefbuf_writes}, variant_{variant}, regs_{ctx.regs},
      control_{reg("CSR")}, enable_{field("CSR", "ENVR")}, hiz_{field("CSR", "HIZ")},
      ready_{field("CSR", "VRR")}, select_{field("CSR", "VRS")}, trim_{field("CCR", "TRIM")}
{
  if(select_.width != variant.vrs_width)
  {
    throw config_error(
        ctx.part.part, 0, std::format("peripherals.{}.registers.CSR.fields.VRS", desc.name),
        std::format(
            "the {} variant of the VREFBUF model needs a VRS field {} bits wide, the description "
            "has {}",
            ctx.part.part, variant.vrs_width, select_.width));
  }
}

auto vrefbuf::internal_reference(std::uint32_t word) const -> bool
{
  return enable_.of(word) != 0 and hiz_.of(word) == 0;
}

auto vrefbuf::hold(std::uint32_t word) const -> bool
{
  return enable_.of(word) != 0 and hiz_.of(word) != 0;
}

auto vrefbuf::buffer_millivolts() const -> std::uint32_t
{
  auto const word = regs_.peek(control_.offset);
  auto const code = select_.of(word);
  if(not internal_reference(word) or ready_.of(word) == 0 or code >= variant_.vrs_millivolts.size())
  {
    return 0;
  }
  return variant_.vrs_millivolts[code];
}

void vrefbuf::control_written(std::uint32_t old, std::uint32_t now)
{
  auto word = now;
  if(select_.of(word) >= variant_.vrs_millivolts.size())
  {
    auto const written = select_.of(word);
    word               = select_.with(word, select_.of(old));
    regs_.poke(control_.offset, ctx_.strict_peripherals ? old : word);
    warn_once_or_refuse(
        reserved_logged_, "CSR", control_.offset,
        std::format(
            "VRS written with the reserved value {}, the old VRS kept, {}", written,
            variant_.access_rule));
  }
  if(select_.of(word) != select_.of(old)
     and variant_.trim_reloads_on_vrs
     and state_.trim_written == 0)
  {
    update(regs_, trim_, variant_.trim_per_vrs[select_.of(word)]);
  }
  if(internal_reference(word))
  {
    if(not internal_reference(old) and ready_.of(word) == 0)
    {
      cancel_start();
      start();
    }
  }
  else
  {
    cancel_start();
    if(not hold(word))
    {
      regs_.poke(control_.offset, ready_.with(word, 0));
    }
  }
}

void vrefbuf::trim_changed(std::uint32_t, std::uint32_t)
{
  if(variant_.trim_reloads_on_vrs)
  {
    state_.trim_written = 1;
  }
}

void vrefbuf::start()
{
  auto const due = ctx_.clock.time().ps + variant_.start_ps;
  state_.ready_event =
      ctx_.events.schedule_at(vtime{due}, ready_kind, state_.generation, ctx_.clock) + 1;
}

void vrefbuf::cancel_start()
{
  if(auto const seq = std::exchange(state_.ready_event, 0); seq != 0)
  {
    ctx_.events.cancel(seq - 1);
  }
}

void vrefbuf::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if(kind != ready_kind or payload != state_.generation)
  {
    return;
  }
  state_.ready_event = 0;
  update(regs_, ready_, 1);
}

void vrefbuf::reset(register_file&, reset_kind)
{
  restore_reset_values();
}

void vrefbuf::on_bus_reset()
{
  restore_reset_values();
}

void vrefbuf::restore_reset_values()
{
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  cancel_start();
  auto const generation = state_.generation + 1;
  state_                = {};
  state_.generation     = generation;
  update(regs_, trim_, variant_.trim_reset);
}
}

auto vrefbuf_factory(vrefbuf_variant variant) -> model_factory
{
  return [variant](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<vrefbuf>(ctx, desc, variant);
  };
}

namespace
{
constexpr auto vrefbuf_instances = std::to_array<std::string_view>({"VREFBUF"});

constexpr auto vrefbuf_row_table = std::to_array<builtin>({
    row_of<^^vrefbuf_factory, ^^l4_vrefbuf>(
        {.ip              = "VREF",
         .ip_version_glob = "",
         .instance_globs  = vrefbuf_instances,
         .families        = family::l4}),
    row_of<^^vrefbuf_factory, ^^u5_vrefbuf>(
        {.ip = "VREFBUF", .ip_version_glob = "STM32U5_vrefbuf_*", .families = family::u5}),
    row_of<^^vrefbuf_factory, ^^h5_vrefbuf>(
        {.ip = "VREFBUF", .ip_version_glob = "STM32L55_vrefbuf_*", .families = family::h5}),
});
}

auto vrefbuf_rows() -> std::span<builtin const>
{
  return vrefbuf_row_table;
}
}
