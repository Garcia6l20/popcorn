#include "exti_rows.hpp"
#include "gtzc.hpp"
#include "model_base.hpp"
#include "trigger_signal.hpp"

#include <popcorn/periph/stm32/gpio.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace popcorn::periph::stm32
{
namespace
{
constexpr std::size_t gpio_lines = 16;

struct exti_u5h5_state
{
  friend auto operator==(exti_u5h5_state const&, exti_u5h5_state const&) -> bool = default;
};

/**
 * @brief EXTI of the STM32U5, RM0456 section 23, lines 0 to 15 from the GPIO ports. The port
 *        EXTI_EXTICRn selects feeds each line, EXTI_RTSR1 and EXTI_FTSR1 pick the edges that set
 *        EXTI_RPR1 and EXTI_FPR1, EXTI_SWIER1 sets EXTI_RPR1. Line n raises the IRQ the
 *        description names EXTIn_IRQn while it is pending and unmasked in EXTI_IMR1. Lines 16
 *        and above are storage only.
 *
 *        TrustZone, RM0456 23.5 and Table 191: a Non-secure access reads the bits of a line whose
 *        `EXTI_SECCFGR1` bit is set as 0 and cannot write them, in RTSR1, FTSR1, SWIER1, RPR1,
 *        FPR1, IMR1, EMR1 and the line's EXTICRm field, an unprivileged access those of a line
 *        whose `EXTI_PRIVCFGR1` bit is set. `EXTI_SECCFGR1` and `EXTI_PRIVCFGR1` read for every
 *        transaction. A SECx bit takes Secure writes, privileged when PRIVx is set, a PRIVx bit
 *        privileged writes, Secure when SECx is set, RM0456 23.6.6 and 23.6.7. A Non-secure write
 *        to `EXTI_SECCFGR1` is ignored with an illegal access event. `EXTI_LOCKR` is Secure, a
 *        Non-secure access is RAZ/WI with the event, and its set-only LOCK freezes both until a
 *        reset. A line's interrupt still reaches the NVIC line, whose target state is its
 *        NVIC_ITNS bit. Under TZEN=0 these registers are storage.
 *
 * @limits exti
 *
 * @group u5,h5 rule "Trigger signals"
 * - Every event of a line, a pin edge that sets `EXTI_RPR1` or `EXTI_FPR1` and a write of
 *   `EXTI_SWIER1`, gives a pulse on the trigger signal `exti<n>` of the line at that instant, 1 ps
 *   wide, which a model such as the DTS or an ADC takes as its hardware trigger, inferred. Only a
 *   `EXTI_SWIER1` write is measured, as a start of the DTS through `TS1_INTRIG_SEL` 4. The pulse
 *   waits for `EXTI_RTSR1` or `EXTI_FTSR1` on a pin edge and not for the line to be unmasked. If
 *   silicon carries the output of the line's mux, an edge reaches the consumer with no edge
 *   register set.
 * - The pulse has a rising and a falling edge 1 ps apart, so the polarity bits of an ADC do not
 *   distinguish the edges of an `exti` selection: `EXTEN` rising, falling and both start on the
 *   same event, inferred.
 * - The signal has no level, so a consumer that selects a line already active gets no edge,
 *   inferred.
 */
class exti_u5h5 final : public dispatch_model<exti_u5h5, exti_u5h5_state>,
                        public exti_input,
                        public trigger_source
{
public:
  exti_u5h5(model_context& ctx, peripheral_desc const& desc);

  void reset(register_file& regs, reset_kind kind) override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  void pin_changed(std::uint8_t port, std::uint8_t pin, bool level) override;
  void interest_changed() override
  {}
  [[nodiscard]] auto produces(std::string_view signal) const -> bool override;
  [[nodiscard]] auto level(std::string_view signal) const -> std::optional<bool> override;

  template <bool Falling> void pending_written(std::uint32_t old, std::uint32_t now);
  void                         software_written(std::uint32_t old, std::uint32_t now);
  void                         mask_written(std::uint32_t old, std::uint32_t now);
  void                         lock_written(std::uint32_t old, std::uint32_t now);
  [[nodiscard]] auto guard(std::uint32_t word, access_ctx const& ctx, bool write) -> bus_guard;

private:
  void               interrupts();
  [[nodiscard]] auto line_bits(std::uint32_t word, std::uint32_t lines) const -> std::uint32_t;

  register_file&                    regs_;
  std::array<field_ref, gpio_lines> rising_{};
  std::array<field_ref, gpio_lines> falling_{};
  std::array<field_ref, gpio_lines> rising_pending_{};
  std::array<field_ref, gpio_lines> falling_pending_{};
  std::array<field_ref, gpio_lines> software_{};
  std::array<field_ref, gpio_lines> unmasked_{};
  std::array<field_ref, gpio_lines> source_{};
  std::array<irq_line*, gpio_lines> lines_{};
  std::uint32_t                     secure_{};
  std::uint32_t                     privileged_{};
  std::uint32_t                     lock_{};
  field_ref                         locked_;
  std::array<std::uint32_t, 7>      per_line_{};
  std::array<std::uint32_t, 4>      selectors_{};
  std::optional<std::size_t>        unit_;
  illegal_event                     illegal_;
  std::vector<trigger_output>       out_;
};

constexpr std::array<write_entry<exti_u5h5>, 8> exti_u5h5_writes{
    {
     {"EXTI_SWIER1", &exti_u5h5::software_written},
     {"EXTI_RPR1", &exti_u5h5::pending_written<false>},
     {"EXTI_FPR1", &exti_u5h5::pending_written<true>},
     {"EXTI_EXTICR1", &exti_u5h5::mask_written},
     {"EXTI_EXTICR2", &exti_u5h5::mask_written},
     {"EXTI_EXTICR3", &exti_u5h5::mask_written},
     {"EXTI_EXTICR4", &exti_u5h5::mask_written},
     {"EXTI_IMR1", &exti_u5h5::mask_written},
     }
};

constexpr std::array<write_entry<exti_u5h5>, 6> exti_trustzone_writes{
    {
     {"EXTI_RTSR1", nullptr},
     {"EXTI_FTSR1", nullptr},
     {"EXTI_EMR1", nullptr},
     {"EXTI_SECCFGR1", nullptr},
     {"EXTI_PRIVCFGR1", nullptr},
     {"EXTI_LOCKR", &exti_u5h5::lock_written},
     }
};

exti_u5h5::exti_u5h5(model_context& ctx, peripheral_desc const& desc)
    : dispatch_model{ctx, desc, "EXTI", exti_u5h5_writes, exti_trustzone_writes}, regs_{ctx.regs},
      unit_{unit_named(ctx.part, desc.name)}
{
  if(ctx.trustzone)
  {
    secure_          = reg("EXTI_SECCFGR1").offset;
    privileged_      = reg("EXTI_PRIVCFGR1").offset;
    lock_            = reg("EXTI_LOCKR").offset;
    locked_          = field("EXTI_LOCKR", "LOCK");
    auto const names = std::to_array<std::string_view>(
        {"EXTI_RTSR1", "EXTI_FTSR1", "EXTI_SWIER1", "EXTI_RPR1", "EXTI_FPR1", "EXTI_IMR1",
         "EXTI_EMR1"});
    for(std::size_t at = 0; at < names.size(); ++at)
    {
      per_line_[at] = reg(names[at]).offset;
    }
    for(std::size_t m = 0; m < selectors_.size(); ++m)
    {
      selectors_[m] = reg("EXTI_EXTICR" + std::to_string(m + 1)).offset;
    }
  }
  for(std::size_t line = 0; line < gpio_lines; ++line)
  {
    out_.emplace_back(ctx.peers, "exti" + std::to_string(line));
    auto const n           = std::to_string(line);
    rising_[line]          = field("EXTI_RTSR1", "RT" + n);
    falling_[line]         = field("EXTI_FTSR1", "FT" + n);
    rising_pending_[line]  = field("EXTI_RPR1", "RPIF" + n);
    falling_pending_[line] = field("EXTI_FPR1", "FPIF" + n);
    software_[line]        = field("EXTI_SWIER1", "SWI" + n);
    unmasked_[line]        = field("EXTI_IMR1", "IM" + n);
    source_[line]          = field("EXTI_EXTICR" + std::to_string(line / 4 + 1), "EXTI" + n);
    lines_[line]           = &irq("EXTI" + n + "_IRQn");
  }
}

void exti_u5h5::reset(register_file& regs, reset_kind)
{
  for(auto const& name : claims())
  {
    regs.poke(reg(name).offset, describe(name).reset);
  }
  interrupts();
}

void exti_u5h5::on_event(std::uint32_t, std::uint64_t)
{}

void exti_u5h5::interrupts()
{
  for(std::size_t line = 0; line < gpio_lines; ++line)
  {
    auto const pending =
        get(regs_, rising_pending_[line]) != 0 or get(regs_, falling_pending_[line]) != 0;
    if(pending and get(regs_, unmasked_[line]) != 0)
    {
      lines_[line]->raise();
    }
    else
    {
      lines_[line]->lower();
    }
  }
}

void exti_u5h5::pin_changed(std::uint8_t port, std::uint8_t pin, bool level)
{
  if(pin >= gpio_lines or get(regs_, source_[pin]) != port)
  {
    return;
  }
  auto const event = level ? get(regs_, rising_[pin]) != 0 : get(regs_, falling_[pin]) != 0;
  if(event)
  {
    update(regs_, level ? rising_pending_[pin] : falling_pending_[pin], 1);
    out_[pin].pulse(ctx_.clock.time().ps, 1);
  }
  interrupts();
}

template <bool Falling> void exti_u5h5::pending_written(std::uint32_t old, std::uint32_t now)
{
  auto const& pending = Falling ? falling_pending_ : rising_pending_;
  regs_.poke(pending[0].offset, old & ~now);
  interrupts();
}

void exti_u5h5::software_written(std::uint32_t, std::uint32_t now)
{
  for(std::size_t line = 0; line < gpio_lines; ++line)
  {
    if(software_[line].of(now) != 0)
    {
      update(regs_, rising_pending_[line], 1);
      out_[line].pulse(ctx_.clock.time().ps, 1);
    }
  }
  regs_.poke(software_[0].offset, 0);
  interrupts();
}

auto exti_u5h5::produces(std::string_view signal) const -> bool
{
  return std::ranges::any_of(
      out_, [&](trigger_output const& out) { return out.signal() == signal; });
}

auto exti_u5h5::level(std::string_view) const -> std::optional<bool>
{
  return std::nullopt;
}

void exti_u5h5::mask_written(std::uint32_t, std::uint32_t)
{
  interrupts();
}

void exti_u5h5::lock_written(std::uint32_t old, std::uint32_t now)
{
  regs_.poke(lock_, old | now);
}

auto exti_u5h5::line_bits(std::uint32_t word, std::uint32_t lines) const -> std::uint32_t
{
  if(std::ranges::contains(per_line_, word))
  {
    return lines;
  }
  auto const selector = std::ranges::find(selectors_, word);
  if(selector == selectors_.end())
  {
    return 0;
  }
  auto const    first = static_cast<std::uint32_t>(selector - selectors_.begin()) * 4u;
  std::uint32_t bits  = 0;
  for(std::uint32_t k = 0; k < 4; ++k)
  {
    if((lines >> (first + k) & 1u) != 0)
    {
      bits |= 0xffu << (8u * k);
    }
  }
  return bits;
}

auto exti_u5h5::guard(std::uint32_t word, access_ctx const& ctx, bool write) -> bus_guard
{
  if(not ctx_.trustzone)
  {
    return {};
  }
  auto const secure     = regs_.peek(secure_);
  auto const privileged = regs_.peek(privileged_);
  auto const locked     = locked_.of(regs_.peek(lock_)) != 0;
  auto const all        = ~std::uint32_t{};
  if(word == lock_ or word == secure_)
  {
    if(not ctx.secure)
    {
      if(write and unit_)
      {
        illegal_.raise(ctx_.peers, *unit_, ctx.by);
      }
      return word == lock_ ? bus_guard::both(all) : bus_guard{.wi = all};
    }
    if(word == lock_)
    {
      return {};
    }
    return {.wi = locked ? all : ctx.privileged ? 0 : privileged};
  }
  if(word == privileged_)
  {
    return {.wi = locked or not ctx.privileged ? all : ctx.secure ? 0 : secure};
  }
  auto const lines = (ctx.secure ? 0 : secure) | (ctx.privileged ? 0 : privileged);
  return bus_guard::both(lines == 0 ? 0 : line_bits(word, lines));
}
}

auto exti_u5h5_factory() -> model_factory
{
  return [](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<exti_u5h5>(ctx, desc);
  };
}

namespace
{
constexpr auto exti_u5h5_row_table = std::to_array<builtin>({
    row_of<^^exti_u5h5_factory>(
        {.ip = "EXTI", .ip_version_glob = "", .families = family::u5 | family::h5}),
});
}

auto exti_u5h5_rows() -> std::span<builtin const>
{
  return exti_u5h5_row_table;
}
}
