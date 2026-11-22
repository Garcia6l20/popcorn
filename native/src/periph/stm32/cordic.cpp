#include "cordic_engine.hpp"
#include "cordic_rows.hpp"
#include "dma_signal.hpp"
#include "model_base.hpp"

#include <popcorn/core/clock.hpp>

#include <algorithm>
#include <array>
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
constexpr std::uint32_t completion      = 0;
constexpr std::uint64_t ps_per_second   = 1'000'000'000'000;
constexpr std::uint32_t arg2_reset      = 0x7FFF'FFFFu;
constexpr std::uint32_t rrdy_bit        = 1u << 31;
constexpr std::uint32_t last_function   = 9;
constexpr std::uint32_t overhead_cycles = 3;

struct cordic_state
{
  std::uint64_t generation{};
  std::uint64_t event{};
  std::uint64_t done_ps{};
  std::int32_t  res1{};
  std::int32_t  res2{};
  std::int32_t  arg1{};
  std::int32_t  arg2{static_cast<std::int32_t>(arg2_reset)};
  std::uint32_t running{};
  std::uint32_t ready{};
  std::uint32_t reads_done{};
  std::uint32_t reads_needed{};
  std::uint32_t packed_result{};
  std::uint32_t args_written{};
  std::uint32_t pending{};
  std::uint32_t write_request{};
  std::uint32_t read_request{};

  friend auto operator==(cordic_state const&, cordic_state const&) -> bool = default;
};

/**
 * @brief CORDIC coprocessor of the STM32U5 and STM32H5, RM0456 chapter 25 and RM0481 chapter 20.
 *        `CORDIC_WDATA` takes the argument or arguments of `CORDIC_CSR.FUNC`, one 32-bit write
 *        each with `NARGS` 1, a packed pair with `ARGSIZE` 1, and when all are written and no
 *        calculation runs or waits to be read a calculation starts with the `CSR` of that moment.
 *        It ends `PRECISION` + 3 `HCLK` cycles later, `RRDY` rises, and `CORDIC_RDATA` reads
 *        `RES1`, then `RES2` with `NRES` 1, or both halves of one read with `RESSIZE` 1. The last
 *        read clears `RRDY` and starts a calculation that was pending. A write of the arguments
 *        while one is pending replaces it. `CSR` written during a calculation does not change
 *        it. `ARG2` keeps its last written value across `CSR` writes, `FUNC` changes included,
 *        until a reset, which sets 0x7FFFFFFF. `CORDIC_IRQn` is high while `IEN` and `RRDY` are
 *        set. `DMAWEN` raises `cordic_write_dma` while no operation is pending and `DMAREN`
 *        raises `cordic_read_dma` while `RRDY` is set, the levels follow the registers and the
 *        accesses of the channel. The arithmetic is the engine of `cordic_engine.hpp`.
 *
 * @limits cordic CORDIC
 *
 * @group u5,h5 rule "Calculation and results"
 * - A calculation ends `PRECISION` + 3 `HCLK` cycles after the write that completes its
 *   arguments, or after the previous result is read and the previous calculation has ended, at
 *   the `HCLK` of the launch. Measured on an STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17,
 *   for every function with `NARGS` 0 and the q1.31 format.
 * - A change of `HCLK` after the launch does not change the end of the calculation, a window of
 *   at most 18 cycles, inferred.
 * - With the `HCLK` stopped a launch queues no event: the calculation stays running, one warning is
 *   logged and `RRDY` never rises, inferred.
 * - A read of `CORDIC_RDATA` while a calculation runs returns the finished result at once, with
 *   no wait state, and the processor runs on. A pending calculation then starts at the end of
 *   the calculation it waited for.
 * - `FUNC` 10 to 15 and `PRECISION` 0 are reserved: the calculation ends in the usual time with
 *   0 as its results, one warning is logged and ModelError raised under strict_peripherals,
 *   inferred.
 * - An argument or scale outside the range of the function logs one warning and raises
 *   ModelError under strict_peripherals, the results are still those of the engine, inferred.
 *   The engine is described in its header.
 *
 * @group u5,h5 note "Measured"
 * - The arithmetic of the engine matches the silicon in error, not word for word: on the 960
 *   result words of the board the share equal to the silicon is cosine 32 of 120, sine 32 of 120,
 *   phase 12 of 120, modulus 12 of 120, arctangent 3 of 60, cosh 75 of 120, sinh 75 of 120,
 *   arctanh 25 of 60, ln 40 of 60 and sqrt 25 of 60, and the largest error per function and
 *   `PRECISION` stays within one bit of the silicon on the board's four arguments.
 * - `ARG2` keeps its last written value across `CSR` writes, a `FUNC` change included, until a
 *   reset. A `NARGS` 1 write after a reset reads 0x7FFFFFFF as its second argument. Measured on an
 *   STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - With `ARGSIZE` 1 one write carries both arguments and no `ARG2` default applies. Measured on
 *   an STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 *
 * @group u5,h5 deviation "Differs from the silicon"
 * - A read of `CORDIC_RDATA` during a calculation does not wait: the processor reads the finished
 *   result at once and its time does not advance by the wait states of the silicon.
 * - `ARG2` is not reset by a `FUNC` change, RM0456 25.3.6 says it retains its value as long as
 *   the function is not changed. Measured as above.
 * - The DMA request levels follow the register state. The premature acknowledge RM0456 25.3.9
 *   describes for an extraneous access is not modelled.
 *
 * @group u5,h5 rule "Forbidden accesses"
 * - A byte or halfword access to `CORDIC_CSR`, `CORDIC_WDATA` or `CORDIC_RDATA` is ignored: it
 *   logs one warning, raises ModelError under strict_peripherals, a write stores nothing and a
 *   read has no effect and returns the stored lanes, inferred.
 * - `RESSIZE` 1 with `NRES` 1 gives the packed single read and `ARGSIZE` 1 with `NARGS` 1 the
 *   packed single write, the reference manual calls both combinations invalid, inferred.
 * - A read of `CORDIC_RDATA` with no result and no calculation returns 0 with one warning and
 *   ModelError under strict_peripherals, inferred. A write to `CORDIC_RDATA` is ignored and
 *   `CORDIC_WDATA` reads 0, inferred. `RRDY` is read only.
 * - The latency with `NARGS` 1, in q1.15 and under another `HCLK` is `PRECISION` + 3 cycles of that
 *   `HCLK`, inferred.
 */
class cordic final : public dispatch_model<cordic, cordic_state>,
                     public bus_reset_listener,
                     public dma_requester
{
public:
  cordic(model_context& ctx, peripheral_desc const& desc);

  void reset(register_file& regs, reset_kind kind) override;
  void on_bus_reset() override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  auto on_read(register_file& regs, std::uint32_t offset, std::uint8_t size, access_ctx access)
      -> std::expected<std::uint32_t, bus_error> override;
  auto on_write(
      register_file& regs,
      std::uint32_t  offset,
      std::uint8_t   size,
      std::uint32_t  old,
      std::uint32_t  value,
      access_ctx     access) -> std::expected<void, bus_error> override;
  void transfer_completed(dma_controller const&, std::uint32_t) override
  {}

  void control_written(std::uint32_t old, std::uint32_t now);
  void data_written(std::uint32_t old, std::uint32_t now);
  void result_written(std::uint32_t old, std::uint32_t now);

private:
  void               restore_reset_values();
  void               cancel_event();
  void               finish_run();
  void               launch(std::uint64_t from);
  void               refresh_outputs();
  void               set_ready_bit(bool ready);
  [[nodiscard]] auto take_result() -> std::uint32_t;
  [[nodiscard]] auto narrow(std::uint32_t offset, std::uint8_t size) -> bool;
  void               argument_written(std::uint32_t value);
  [[nodiscard]] auto now_ps() const -> std::uint64_t;

  register_file&     regs_;
  irq_line*          line_;
  core::clock_domain hclk_;
  reg_ref            control_;
  reg_ref            data_in_;
  reg_ref            data_out_;
  field_ref          function_;
  field_ref          precision_;
  field_ref          scale_;
  field_ref          interrupt_;
  field_ref          read_dma_;
  field_ref          write_dma_;
  field_ref          two_results_;
  field_ref          two_arguments_;
  field_ref          packed_result_;
  field_ref          packed_arguments_;
  dma_signal         write_signal_;
  dma_signal         read_signal_;
  bool               narrow_logged_{};
  bool               extraneous_logged_{};
  bool               reserved_logged_{};
  bool               range_logged_{};
  bool               stopped_logged_{};
};

auto has_interrupt(model_context const& ctx) -> bool
{
  return std::ranges::contains(ctx.part.irqs, std::string_view{"CORDIC_IRQn"}, &irq_desc::name);
}

constexpr std::array<write_entry<cordic>, 3> cordic_writes{
    {
     {"CSR", &cordic::control_written},
     {"WDATA", &cordic::data_written},
     {"RDATA", &cordic::result_written},
     }
};

cordic::cordic(model_context& ctx, peripheral_desc const& desc)
    : dispatch_model{ctx, desc, "CORDIC", cordic_writes}, regs_{ctx.regs},
      line_{has_interrupt(ctx) ? &irq("CORDIC_IRQn") : nullptr}, hclk_{ctx.clock.domain("hclk")},
      control_{reg("CSR")}, data_in_{reg("WDATA")}, data_out_{reg("RDATA")},
      function_{field("CSR", "FUNC")}, precision_{field("CSR", "PRECISION")},
      scale_{field("CSR", "SCALE")}, interrupt_{field("CSR", "IEN")},
      read_dma_{field("CSR", "DMAREN")}, write_dma_{field("CSR", "DMAWEN")},
      two_results_{field("CSR", "NRES")}, two_arguments_{field("CSR", "NARGS")},
      packed_result_{field("CSR", "RESSIZE")}, packed_arguments_{field("CSR", "ARGSIZE")},
      write_signal_{ctx.peers, "cordic_write_dma"}, read_signal_{ctx.peers, "cordic_read_dma"}
{}

auto cordic::now_ps() const -> std::uint64_t
{
  return ctx_.clock.time().ps;
}

void cordic::cancel_event()
{
  if(state_.event != 0)
  {
    ctx_.events.cancel(state_.event - 1);
    state_.event = 0;
  }
}

void cordic::set_ready_bit(bool ready)
{
  auto const word = regs_.peek(control_.offset);
  regs_.poke(control_.offset, ready ? (word | rrdy_bit) : (word & ~rrdy_bit));
}

void cordic::refresh_outputs()
{
  auto const csr = regs_.peek(control_.offset);
  if(line_ != nullptr)
  {
    if(interrupt_.of(csr) != 0 and state_.ready != 0)
    {
      line_->raise();
    }
    else
    {
      line_->lower();
    }
  }
  auto const want_write =
      static_cast<std::uint32_t>(write_dma_.of(csr) != 0 and state_.pending == 0);
  auto const want_read = static_cast<std::uint32_t>(read_dma_.of(csr) != 0 and state_.ready != 0);
  if(want_write != state_.write_request)
  {
    state_.write_request = want_write;
    write_signal_.set(want_write != 0);
  }
  if(want_read != state_.read_request)
  {
    state_.read_request = want_read;
    read_signal_.set(want_read != 0);
  }
}

void cordic::finish_run()
{
  cancel_event();
  state_.running    = 0;
  state_.ready      = 1;
  state_.reads_done = 0;
  set_ready_bit(true);
  regs_.poke(data_out_.offset, static_cast<std::uint32_t>(state_.res1));
  refresh_outputs();
}

void cordic::launch(std::uint64_t from)
{
  auto const    csr        = regs_.peek(control_.offset);
  auto const    function   = function_.of(csr);
  auto const    precision  = precision_.of(csr);
  auto const    reserved   = function > last_function or precision == 0;
  auto const    packed_in  = packed_arguments_.of(csr) != 0;
  auto const    packed_out = packed_result_.of(csr) != 0;
  cordic_result result{};
  if(not reserved)
  {
    result = cordic_compute({
        .fn        = static_cast<cordic_function>(function),
        .precision = precision,
        .scale     = scale_.of(csr),
        .arg1      = state_.arg1,
        .arg2      = state_.arg2,
    });
  }
  static_cast<void>(packed_in);
  state_.res1          = packed_out ? cordic_to_q15(result.res1) : result.res1;
  state_.res2          = packed_out ? cordic_to_q15(result.res2) : result.res2;
  state_.packed_result = packed_out ? 1 : 0;
  state_.reads_needed  = packed_out ? 1 : (two_results_.of(csr) != 0 ? 2 : 1);
  state_.pending       = 0;
  state_.args_written  = 0;
  state_.running       = 1;
  auto const start     = std::max(from, state_.done_ps);
  auto const hz        = ctx_.clock.hz(hclk_);
  if(hz != 0)
  {
    auto const cycles = std::uint64_t{precision} + overhead_cycles;
    state_.done_ps    = start + (cycles * ps_per_second + hz - 1) / hz;
    state_.event =
        ctx_.events.schedule_at(vtime{state_.done_ps}, completion, state_.generation, ctx_.clock)
        + 1;
  }
  refresh_outputs();
  if(hz == 0)
  {
    warn_once_or_refuse(
        stopped_logged_, "CSR", control_.offset,
        "the HCLK is stopped, the calculation does not end");
  }
  if(reserved)
  {
    warn_once_or_refuse(
        reserved_logged_, "CSR", control_.offset,
        std::format(
            "FUNC {} with PRECISION {} is reserved, the calculation gives 0", function, precision));
  }
  else if(result.saturated)
  {
    warn_once_or_refuse(
        range_logged_, "WDATA", data_in_.offset,
        std::format(
            "FUNC {} with SCALE {} and these arguments is outside the range of the function",
            function, scale_.of(csr)));
  }
}

void cordic::argument_written(std::uint32_t value)
{
  auto const csr = regs_.peek(control_.offset);
  if(state_.pending != 0)
  {
    state_.pending      = 0;
    state_.args_written = 0;
  }
  bool complete = false;
  if(packed_arguments_.of(csr) != 0)
  {
    state_.arg1 = static_cast<std::int32_t>(value << 16);
    state_.arg2 = static_cast<std::int32_t>(value & 0xFFFF0000u);
    complete    = true;
  }
  else if(two_arguments_.of(csr) != 0)
  {
    if(state_.args_written == 0)
    {
      state_.arg1         = static_cast<std::int32_t>(value);
      state_.args_written = 1;
    }
    else
    {
      state_.arg2 = static_cast<std::int32_t>(value);
      complete    = true;
    }
  }
  else
  {
    state_.arg1 = static_cast<std::int32_t>(value);
    complete    = true;
  }
  if(not complete)
  {
    refresh_outputs();
    return;
  }
  state_.args_written = 0;
  if(state_.running == 0 and state_.ready == 0)
  {
    launch(now_ps());
  }
  else
  {
    state_.pending = 1;
    refresh_outputs();
  }
}

void cordic::data_written(std::uint32_t, std::uint32_t now)
{
  regs_.poke(data_in_.offset, 0);
  argument_written(now);
}

void cordic::result_written(std::uint32_t old, std::uint32_t)
{
  regs_.poke(data_out_.offset, old);
}

void cordic::control_written(std::uint32_t, std::uint32_t now)
{
  regs_.poke(control_.offset, state_.ready != 0 ? (now | rrdy_bit) : (now & ~rrdy_bit));
  refresh_outputs();
}

auto cordic::take_result() -> std::uint32_t
{
  if(state_.running != 0 and state_.event != 0)
  {
    finish_run();
  }
  if(state_.ready == 0)
  {
    warn_once_or_refuse(
        extraneous_logged_, "RDATA", data_out_.offset,
        "CORDIC_RDATA read with no result and no calculation, it reads 0");
    return 0;
  }
  auto const word =
      state_.packed_result != 0
          ? (static_cast<std::uint32_t>(state_.res1) & 0xFFFFu)
                | (static_cast<std::uint32_t>(state_.res2) << 16)
          : static_cast<std::uint32_t>(state_.reads_done == 0 ? state_.res1 : state_.res2);
  ++state_.reads_done;
  if(state_.reads_done >= state_.reads_needed)
  {
    state_.ready      = 0;
    state_.reads_done = 0;
    set_ready_bit(false);
    if(state_.pending != 0)
    {
      launch(now_ps());
    }
  }
  regs_.poke(data_out_.offset, word);
  refresh_outputs();
  return word;
}

auto cordic::narrow(std::uint32_t offset, std::uint8_t size) -> bool
{
  if(size == 4)
  {
    return false;
  }
  warn_once_or_refuse(
      narrow_logged_, "CSR", offset & ~3u,
      std::format(
          "a {}-byte access is forbidden, the CORDIC registers take 32-bit words only", size));
  return true;
}

auto cordic::on_read(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    access_ctx     access) -> std::expected<std::uint32_t, bus_error>
{
  if(access.by == initiator::debugger or narrow(offset, size) or (offset & ~3u) != data_out_.offset)
  {
    return dispatch_model::on_read(regs, offset, size, access);
  }
  return take_result();
}

auto cordic::on_write(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    std::uint32_t  old,
    std::uint32_t  value,
    access_ctx     access) -> std::expected<void, bus_error>
{
  if(narrow(offset, size))
  {
    return {};
  }
  return dispatch_model::on_write(regs, offset, size, old, value, access);
}

void cordic::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if(payload != state_.generation or kind != completion)
  {
    return;
  }
  state_.event = 0;
  finish_run();
}

void cordic::reset(register_file&, reset_kind)
{
  restore_reset_values();
}

void cordic::on_bus_reset()
{
  restore_reset_values();
}

void cordic::restore_reset_values()
{
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  cancel_event();
  auto const generation = state_.generation + 1;
  auto const was_write  = state_.write_request;
  auto const was_read   = state_.read_request;
  state_                = {};
  state_.generation     = generation;
  if(line_ != nullptr)
  {
    line_->lower();
  }
  if(was_write != 0)
  {
    write_signal_.set(false);
  }
  if(was_read != 0)
  {
    read_signal_.set(false);
  }
}
}

auto cordic_factory() -> model_factory
{
  return [](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<cordic>(ctx, desc);
  };
}

namespace
{
constexpr auto cordic_row_table = std::to_array<builtin>({
    row_of<^^cordic_factory>(
        {.ip = "CORDIC", .ip_version_glob = "cordic1_v1_0_*", .families = family::u5 | family::h5}),
});
}

auto cordic_rows() -> std::span<builtin const>
{
  return cordic_row_table;
}
}
