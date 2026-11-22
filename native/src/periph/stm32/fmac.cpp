#include "dma_signal.hpp"
#include "fmac_engine.hpp"
#include "fmac_rows.hpp"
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
constexpr std::uint32_t x1_full_event = 0;
constexpr std::uint32_t y_empty_event = 1;
constexpr std::uint32_t filter_event  = 2;
constexpr std::size_t   event_kinds   = 3;
constexpr std::uint64_t ps_per_second = 1'000'000'000'000;
constexpr std::uint32_t flag_cycles   = 3;
constexpr std::size_t   memory_words  = 256;
constexpr std::uint32_t load_x1       = 1;
constexpr std::uint32_t load_x2       = 2;
constexpr std::uint32_t load_y        = 3;
constexpr std::uint32_t fir_function  = 8;
constexpr std::uint32_t iir_function  = 9;
constexpr std::uint32_t start_bit     = 1u << 31;
constexpr std::uint32_t reset_bit     = 1u << 16;
constexpr std::uint32_t sr_yempty     = 1u << 0;
constexpr std::uint32_t sr_x1full     = 1u << 1;
constexpr std::uint32_t sr_overflow   = 1u << 8;
constexpr std::uint32_t sr_underflow  = 1u << 9;

struct fmac_state
{
  std::array<std::int16_t, memory_words> memory{};
  std::uint64_t                          generation{};
  std::array<std::uint64_t, event_kinds> event{};
  std::uint32_t                          x1_write{};
  std::uint32_t                          x1_used{};
  std::uint32_t                          y_read{};
  std::uint32_t                          y_write{};
  std::uint32_t                          y_count{};
  std::uint32_t                          loading{};
  std::uint32_t                          load_total{};
  std::uint32_t                          load_done{};
  std::uint32_t                          filter{};
  std::uint32_t                          busy{};
  std::int32_t                           out_value{};
  std::uint32_t                          out_saturated{};
  std::uint32_t                          write_request{};
  std::uint32_t                          read_request{};

  friend auto operator==(fmac_state const&, fmac_state const&) -> bool = default;
};

/**
 * @brief Filter math accelerator of the STM32U5 and STM32H5, RM0456 chapter 26 and RM0481 chapter
 *        21, its local memory, buffers, registers, flags and lines. A 256 word local memory of 16
 *        bit samples holds the input buffer X1 and the output buffer Y, both circular, and the
 *        coefficient buffer X2. `PARAM.FUNC` 1, 2 and 3 with `START` load X1, X2 and Y from the
 *        next `PARAM.P`, `P` + `Q` and `P` values written to `FMAC_WDATA`, and `START` clears at
 *        the last one. A `FMAC_WDATA` write outside a function appends a sample to X1, a write with
 *        no free space sets `OVFL` and is dropped. A read of `FMAC_RDATA` takes the oldest sample
 *        of Y, with none it sets `UNFL` and returns the word at the read pointer. `X1FULL` is set
 *        while fewer than 2^`FULL_WM` spaces of X1 are free and `YEMPTY` while fewer than
 *        2^`EMPTY_WM` samples of Y are unread. `FMAC_IRQn` and the requests `fmac_write_dma` and
 *        `fmac_read_dma` follow the flags and `CR`. `FUNC` 8 and 9 with `START` run a FIR or an
 *        IIR: each `FMAC_WDATA` sample after the first P - 1 starts an output computed by
 *        `fmac_mac` on the newest P samples of X1, the coefficients of X2 and for an IIR the last
 *        Q outputs of Y. It is stored in Y 2 x (P + Q) `HCLK` cycles later, frees the oldest X1
 *        sample and sets `SAT` when the accumulator wrapped. The unit waits for an X1 sample and
 *        for a free Y space.
 *        `START` cleared lets the running output finish and stops.
 *
 * @limits fmac FMAC
 *
 * @group u5,h5 rule "Buffers and flags"
 * - `X1FULL` and `YEMPTY` rise 3 `HCLK` cycles after the buffer state that sets them, RM0456
 *   26.4.6. `X1FULL` clears at once, inferred. `YEMPTY` clears 3 cycles after the sample is stored,
 *   inferred from the latency of the filter. The flag delay is 3 cycles of the `HCLK` at the state
 *   change, a rate change after it does not move the flag, inferred.
 * - A buffer whose base plus size passes 256, or whose size is 0, is refused at its first use with
 *   one warning, ModelError under strict_peripherals, and the access does nothing, inferred.
 * - A write to a locked field, X1 or Y configuration, `PARAM` apart from `START`, the `X2` size, or
 *   `DMAWEN` and `DMAREN` while `START` is set, keeps the old value, logs one warning and raises
 *   ModelError under strict_peripherals, inferred.
 * - `CR.RESET` resets the pointers, the function, `SR` and `PARAM` and keeps the local memory and
 *   every other register. An RCC `FMACRST` and a system reset reset every register. Every reset
 *   keeps the whole local memory and the memory is 0 at the start of the machine, inferred, only
 *   an X2 coefficient is measured.
 * - A reserved `FUNC` with `START` clears `START` with one warning, inferred. A write to
 *   `FMAC_RDATA` or `FMAC_SR` is ignored and `FMAC_WDATA` reads 0, inferred.
 *
 * @group u5,h5 note "Measured"
 * - An X2 coefficient survives `CR.RESET`, `FMACRST` and a system reset, and the coefficient
 *   buffer configuration survives `CR.RESET`, measured on an STM32U575ZITxQ and an
 *   STM32H573IIKxQ, 2026-11-17.
 * - `PARAM.P` is the number of coefficients, a FIR with P 1 and an IIR with Q = P start. Measured
 *   on the same parts, 2026-11-17.
 *
 * @group u5,h5 deviation "Differs from the reference manual"
 * - The reference manual gives P = N + 1 in one section and P = N in another, the silicon agrees
 *   with P = N, the number of coefficients.
 * - The reference manual gives P from 2 and IIR Q from 1 to P - 1, silicon accepts P 1 and Q = P.
 *
 * @group u5,h5 rule "Filters"
 * - An output is stored `2 x (P + Q)` `HCLK` cycles after the `FMAC_WDATA` store that provides its
 *   newest sample, `Q` 0 for a FIR, and `YEMPTY` falls 3 cycles later. Measured on an
 *   STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17, FIR P 1 to 64 and IIR P = Q 1 to 16. A
 *   later output starts when the previous one ends, an output waits for a free Y space and
 *   starts at the read that frees it, inferred.
 * - The output is `sum(p >> 8) << R >> 7` with the 26-bit wrapping accumulator of `fmac_mac`,
 *   `CR.CLIPEN` saturating or wrapping the 16-bit result and `SR.SAT` set by the accumulator
 *   wrap only, sticky until `CR.RESET`. Measured as above, board-checks 21 row 10 and 22 row 17.
 * - The first output needs P samples in X1 and an IIR with no preloaded Y starts its feedback at
 *   `Y_BASE + Q`, RM0456 26.3.9. `START` cleared lets the running output finish, inferred.
 * - P 1 to 127 for a FIR and 1 to 64 for an IIR with Q 1 to 63, R 0 to 7, X1 of at least P words,
 *   X2 of P or P + Q and Y of 1 or Q, a `START` outside them clears `START` with one warning,
 *   inferred. P 1 and Q = P start on silicon, against the reference manual.
 * - A sample written with no free X1 space is dropped with `OVFL`, so a stalled filter keeps the
 *   samples it has.
 * - A rate change of the `HCLK` after an output has started does not move its end, inferred. A
 *   write that lands in the 3 cycles before `X1FULL` rises on an X1 with no free space sets `OVFL`
 *   and is dropped, which a stream of more samples than X1 holds through GPDMA reaches, inferred,
 *   silicon is not measured.
 *
 * @group u5,h5 unmodelled "Not modelled"
 * - A write to `FMAC_WDATA` during an initialization at the half-word offset 2 is ignored.
 * - The stall of a filter whose `X2_BASE` changes with `START` set is not timed.
 */
class fmac final : public dispatch_model<fmac, fmac_state>,
                   public bus_reset_listener,
                   public dma_requester,
                   public fmac_output_port
{
public:
  fmac(model_context& ctx, peripheral_desc const& desc);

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
  auto push_output(std::int16_t value) -> bool override;

  void x1_config_written(std::uint32_t old, std::uint32_t now);
  void x2_config_written(std::uint32_t old, std::uint32_t now);
  void y_config_written(std::uint32_t old, std::uint32_t now);
  void param_written(std::uint32_t old, std::uint32_t now);
  void control_written(std::uint32_t old, std::uint32_t now);
  void status_written(std::uint32_t old, std::uint32_t now);
  void data_written(std::uint32_t old, std::uint32_t now);
  void result_written(std::uint32_t old, std::uint32_t now);

private:
  void restore_reset_values();
  void unit_reset();
  void cancel_events();
  void settle();
  void update_flag(
      std::uint32_t kind,
      field_ref     flag,
      bool          wanted,
      bool          rise_delayed,
      bool          fall_delayed);
  void               refresh_outputs();
  void               write_sample(std::int16_t value);
  void               load_sample(std::int16_t value);
  void               finish_load();
  void               try_start();
  void               finish_output();
  [[nodiscard]] auto filter_refused(std::uint32_t function, std::uint32_t word) -> bool;
  void               locked(std::string_view reg, std::uint32_t offset, std::string_view what);
  [[nodiscard]] auto wanted_x1_full() const -> bool;
  [[nodiscard]] auto wanted_y_empty() const -> bool;
  [[nodiscard]] auto buffer_ok(std::uint32_t base, std::uint32_t size) -> bool;
  [[nodiscard]] auto take_sample() -> std::uint32_t;
  [[nodiscard]] auto narrow_refused(std::uint32_t offset, std::uint8_t size) -> bool;
  [[nodiscard]] auto x1_size() const -> std::uint32_t;
  [[nodiscard]] auto y_size() const -> std::uint32_t;

  register_file&     regs_;
  irq_line*          line_;
  core::clock_domain hclk_;
  reg_ref            x1_config_;
  reg_ref            x2_config_;
  reg_ref            y_config_;
  reg_ref            param_;
  reg_ref            control_;
  reg_ref            status_;
  reg_ref            data_in_;
  reg_ref            data_out_;
  field_ref          x1_base_;
  field_ref          x1_size_;
  field_ref          full_watermark_;
  field_ref          x2_base_;
  field_ref          x2_size_;
  field_ref          y_base_;
  field_ref          y_size_;
  field_ref          empty_watermark_;
  field_ref          function_;
  field_ref          count_p_;
  field_ref          count_q_;
  field_ref          count_r_;
  field_ref          clip_;
  field_ref          dma_write_;
  field_ref          dma_read_;
  field_ref          write_interrupt_;
  field_ref          read_interrupt_;
  field_ref          overflow_interrupt_;
  field_ref          underflow_interrupt_;
  field_ref          saturation_interrupt_;
  field_ref          x1_full_;
  field_ref          y_empty_;
  field_ref          overflow_;
  field_ref          underflow_;
  field_ref          saturation_;
  dma_signal         write_signal_;
  dma_signal         read_signal_;
  bool               lock_logged_{};
  bool               reserved_logged_{};
  bool               narrow_logged_{};
  bool               buffer_logged_{};
};

auto has_interrupt(model_context const& ctx) -> bool
{
  return std::ranges::contains(ctx.part.irqs, std::string_view{"FMAC_IRQn"}, &irq_desc::name);
}

constexpr std::array<write_entry<fmac>, 8> fmac_writes{
    {
     {"X1BUFCFG", &fmac::x1_config_written},
     {"X2BUFCFG", &fmac::x2_config_written},
     {"YBUFCFG", &fmac::y_config_written},
     {"PARAM", &fmac::param_written},
     {"CR", &fmac::control_written},
     {"SR", &fmac::status_written},
     {"WDATA", &fmac::data_written},
     {"RDATA", &fmac::result_written},
     }
};

fmac::fmac(model_context& ctx, peripheral_desc const& desc)
    : dispatch_model{ctx, desc, "FMAC", fmac_writes}, regs_{ctx.regs},
      line_{has_interrupt(ctx) ? &irq("FMAC_IRQn") : nullptr}, hclk_{ctx.clock.domain("hclk")},
      x1_config_{reg("X1BUFCFG")}, x2_config_{reg("X2BUFCFG")}, y_config_{reg("YBUFCFG")},
      param_{reg("PARAM")}, control_{reg("CR")}, status_{reg("SR")}, data_in_{reg("WDATA")},
      data_out_{reg("RDATA")}, x1_base_{field("X1BUFCFG", "X1_BASE")},
      x1_size_{field("X1BUFCFG", "X1_BUF_SIZE")}, full_watermark_{field("X1BUFCFG", "FULL_WM")},
      x2_base_{field("X2BUFCFG", "X2_BASE")}, x2_size_{field("X2BUFCFG", "X2_BUF_SIZE")},
      y_base_{field("YBUFCFG", "Y_BASE")}, y_size_{field("YBUFCFG", "Y_BUF_SIZE")},
      empty_watermark_{field("YBUFCFG", "EMPTY_WM")}, function_{field("PARAM", "FUNC")},
      count_p_{field("PARAM", "P")}, count_q_{field("PARAM", "Q")}, count_r_{field("PARAM", "R")},
      clip_{field("CR", "CLIPEN")}, dma_write_{field("CR", "DMAWEN")},
      dma_read_{field("CR", "DMAREN")}, write_interrupt_{field("CR", "WIEN")},
      read_interrupt_{field("CR", "RIEN")}, overflow_interrupt_{field("CR", "OVFLIEN")},
      underflow_interrupt_{field("CR", "UNFLIEN")}, saturation_interrupt_{field("CR", "SATIEN")},
      x1_full_{field("SR", "X1FULL")}, y_empty_{field("SR", "YEMPTY")},
      overflow_{field("SR", "OVFL")}, underflow_{field("SR", "UNFL")},
      saturation_{field("SR", "SAT")}, write_signal_{ctx.peers, "fmac_write_dma"},
      read_signal_{ctx.peers, "fmac_read_dma"}
{}

auto fmac::x1_size() const -> std::uint32_t
{
  return x1_size_.of(regs_.peek(x1_config_.offset));
}

auto fmac::y_size() const -> std::uint32_t
{
  return y_size_.of(regs_.peek(y_config_.offset));
}

auto fmac::buffer_ok(std::uint32_t base, std::uint32_t size) -> bool
{
  if(size != 0 and base + size <= memory_words)
  {
    return true;
  }
  warn_once_or_refuse(
      buffer_logged_, "X1BUFCFG", x1_config_.offset,
      std::format(
          "a buffer of base {} and size {} does not fit the 256 word local memory, the access "
          "does nothing",
          base, size));
  return false;
}

auto fmac::wanted_x1_full() const -> bool
{
  auto const size = x1_size();
  auto const used = std::min(state_.x1_used, size);
  auto const mark = std::uint32_t{1} << full_watermark_.of(regs_.peek(x1_config_.offset));
  return size != 0 and size - used < mark;
}

auto fmac::wanted_y_empty() const -> bool
{
  auto const mark = std::uint32_t{1} << empty_watermark_.of(regs_.peek(y_config_.offset));
  return state_.y_count < mark;
}

void fmac::cancel_events()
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

void fmac::update_flag(
    std::uint32_t kind,
    field_ref     flag,
    bool          wanted,
    bool          rise_delayed,
    bool          fall_delayed)
{
  auto const current = get(regs_, flag) != 0;
  auto&      seq     = state_.event[kind];
  if(wanted == current)
  {
    if(seq != 0)
    {
      ctx_.events.cancel(seq - 1);
      seq = 0;
    }
    return;
  }
  auto const hz = ctx_.clock.hz(hclk_);
  if(not(wanted ? rise_delayed : fall_delayed) or hz == 0)
  {
    if(seq != 0)
    {
      ctx_.events.cancel(seq - 1);
      seq = 0;
    }
    update(regs_, flag, wanted ? 1 : 0);
    return;
  }
  if(seq == 0)
  {
    auto const delay = (std::uint64_t{flag_cycles} * ps_per_second + hz - 1) / hz;
    seq              = ctx_.events.schedule_at(
                           vtime{ctx_.clock.time().ps + delay}, kind, state_.generation, ctx_.clock)
                     + 1;
  }
}

void fmac::settle()
{
  update_flag(x1_full_event, x1_full_, wanted_x1_full(), true, false);
  update_flag(y_empty_event, y_empty_, wanted_y_empty(), true, true);
  refresh_outputs();
}

void fmac::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if(payload != state_.generation or kind >= event_kinds)
  {
    return;
  }
  state_.event[kind] = 0;
  if(kind == filter_event)
  {
    finish_output();
    return;
  }
  if(kind == x1_full_event)
  {
    update(regs_, x1_full_, wanted_x1_full() ? 1 : 0);
  }
  else
  {
    update(regs_, y_empty_, wanted_y_empty() ? 1 : 0);
  }
  refresh_outputs();
}

void fmac::refresh_outputs()
{
  auto const cr = regs_.peek(control_.offset);
  auto const sr = regs_.peek(status_.offset);
  if(line_ != nullptr)
  {
    auto const raised = (write_interrupt_.of(cr) != 0 and (sr & sr_x1full) == 0)
                     or (read_interrupt_.of(cr) != 0 and (sr & sr_yempty) == 0)
                     or (overflow_interrupt_.of(cr) != 0 and overflow_.of(sr) != 0)
                     or (underflow_interrupt_.of(cr) != 0 and underflow_.of(sr) != 0)
                     or (saturation_interrupt_.of(cr) != 0 and saturation_.of(sr) != 0);
    if(raised)
    {
      line_->raise();
    }
    else
    {
      line_->lower();
    }
  }
  auto const want_write =
      static_cast<std::uint32_t>(dma_write_.of(cr) != 0 and (sr & sr_x1full) == 0);
  auto const want_read =
      static_cast<std::uint32_t>(dma_read_.of(cr) != 0 and (sr & sr_yempty) == 0);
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

void fmac::write_sample(std::int16_t value)
{
  auto const base = x1_base_.of(regs_.peek(x1_config_.offset));
  auto const size = x1_size();
  if(not buffer_ok(base, size))
  {
    return;
  }
  if(state_.x1_used >= size)
  {
    update(regs_, overflow_, 1);
    refresh_outputs();
    return;
  }
  state_.memory[(base + state_.x1_write % size) % memory_words] = value;
  state_.x1_write                                               = (state_.x1_write + 1) % size;
  ++state_.x1_used;
  settle();
  try_start();
}

auto fmac::push_output(std::int16_t value) -> bool
{
  auto const base = y_base_.of(regs_.peek(y_config_.offset));
  auto const size = y_size();
  if(not buffer_ok(base, size) or state_.y_count >= size)
  {
    return false;
  }
  state_.memory[(base + state_.y_write % size) % memory_words] = value;
  state_.y_write                                               = (state_.y_write + 1) % size;
  ++state_.y_count;
  settle();
  return true;
}

auto fmac::take_sample() -> std::uint32_t
{
  auto const base = y_base_.of(regs_.peek(y_config_.offset));
  auto const size = y_size();
  if(not buffer_ok(base, size))
  {
    return 0;
  }
  auto const at    = (base + state_.y_read % size) % memory_words;
  auto const value = static_cast<std::uint32_t>(static_cast<std::uint16_t>(state_.memory[at]));
  if(state_.y_count == 0)
  {
    update(regs_, underflow_, 1);
    refresh_outputs();
    return value;
  }
  state_.y_read = (state_.y_read + 1) % size;
  --state_.y_count;
  settle();
  try_start();
  return value;
}

void fmac::load_sample(std::int16_t value)
{
  auto const index = state_.load_done;
  switch(state_.loading)
  {
    case load_x1:
    {
      auto const size = std::max(x1_size(), 1u);
      state_.memory[(x1_base_.of(regs_.peek(x1_config_.offset)) + index % size) % memory_words] =
          value;
      break;
    }
    case load_x2:
      state_.memory[(x2_base_.of(regs_.peek(x2_config_.offset)) + index) % memory_words] = value;
      break;
    case load_y:
    {
      auto const size = std::max(y_size(), 1u);
      state_.memory[(y_base_.of(regs_.peek(y_config_.offset)) + index % size) % memory_words] =
          value;
      break;
    }
    default:
      return;
  }
  if(++state_.load_done >= state_.load_total)
  {
    finish_load();
  }
}

void fmac::finish_load()
{
  auto const total = state_.load_total;
  if(state_.loading == load_x1)
  {
    auto const size = std::max(x1_size(), 1u);
    state_.x1_write = total % size;
    state_.x1_used  = std::min(total, size);
  }
  else if(state_.loading == load_y)
  {
    auto const size = std::max(y_size(), 1u);
    state_.y_read   = total % size;
    state_.y_write  = total % size;
    state_.y_count  = 0;
  }
  state_.loading    = 0;
  state_.load_total = 0;
  state_.load_done  = 0;
  regs_.poke(param_.offset, regs_.peek(param_.offset) & ~start_bit);
  settle();
}

void fmac::try_start()
{
  if(state_.filter == 0 or state_.busy != 0)
  {
    return;
  }
  auto const word = regs_.peek(param_.offset);
  auto const p    = count_p_.of(word);
  auto const q    = state_.filter == iir_function ? count_q_.of(word) : 0u;
  auto const r    = count_r_.of(word);
  auto const x1b  = x1_base_.of(regs_.peek(x1_config_.offset));
  auto const x1n  = x1_size();
  auto const yb   = y_base_.of(regs_.peek(y_config_.offset));
  auto const yn   = y_size();
  if(state_.x1_used < p or x1n == 0 or yn == 0 or state_.y_count >= yn)
  {
    return;
  }
  auto const pending = state_.x1_used - (p - 1);
  if(pending == 0)
  {
    return;
  }
  auto const hz = ctx_.clock.hz(hclk_);
  if(hz == 0)
  {
    return;
  }
  auto const                    x2b = x2_base_.of(regs_.peek(x2_config_.offset));
  std::array<std::int16_t, 128> coefficients{};
  std::array<std::int16_t, 128> inputs{};
  std::array<std::int16_t, 64>  feedback{};
  std::array<std::int16_t, 64>  outputs{};
  auto const                    newest = (state_.x1_write + x1n - pending % x1n) % x1n;
  for(std::uint32_t k = 0; k < p; ++k)
  {
    coefficients[k] = state_.memory[(x2b + k) % memory_words];
    inputs[k]       = state_.memory[(x1b + (newest + x1n - k % x1n) % x1n) % memory_words];
  }
  for(std::uint32_t k = 0; k < q; ++k)
  {
    feedback[k] = state_.memory[(x2b + p + k) % memory_words];
    outputs[k]  = state_.memory[(yb + (state_.y_write + yn - (k + 1) % yn) % yn) % memory_words];
  }
  auto const result = fmac_mac(
      std::span{coefficients}.first(p), std::span{inputs}.first(p), std::span{feedback}.first(q),
      std::span{outputs}.first(q), r, clip_.of(regs_.peek(control_.offset)) != 0);
  state_.out_value     = result.value;
  state_.out_saturated = result.saturated ? 1 : 0;
  state_.busy          = 1;
  auto const delay     = (std::uint64_t{2} * (p + q) * ps_per_second + hz - 1) / hz;
  state_.event[filter_event] =
      ctx_.events.schedule_at(
          vtime{ctx_.clock.time().ps + delay}, filter_event, state_.generation, ctx_.clock)
      + 1;
}

void fmac::finish_output()
{
  state_.busy = 0;
  static_cast<void>(push_output(static_cast<std::int16_t>(state_.out_value)));
  if(state_.out_saturated != 0)
  {
    update(regs_, saturation_, 1);
  }
  if(state_.x1_used > 0)
  {
    --state_.x1_used;
  }
  settle();
  try_start();
}

auto fmac::filter_refused(std::uint32_t function, std::uint32_t word) -> bool
{
  auto const p       = count_p_.of(word);
  auto const q       = count_q_.of(word);
  auto const r       = count_r_.of(word);
  auto const x1n     = x1_size();
  auto const x2n     = x2_size_.of(regs_.peek(x2_config_.offset));
  auto const yn      = y_size();
  auto const iir     = function == iir_function;
  auto const p_ok    = p >= 1 and p <= (iir ? 64u : 127u);
  auto const q_ok    = not iir or (q >= 1 and q <= 63);
  auto const need_x2 = iir ? p + q : p;
  auto const need_y  = iir ? q : 1u;
  if(p_ok and q_ok and r <= 7 and x1n >= p and x2n >= need_x2 and yn >= need_y)
  {
    return false;
  }
  regs_.poke(param_.offset, word & ~start_bit);
  warn_once_or_refuse(
      reserved_logged_, "PARAM", param_.offset,
      std::format(
          "FUNC {} with P {}, Q {}, R {} and buffers X1 {}, X2 {}, Y {} is refused, START is "
          "cleared",
          function, p, q, r, x1n, x2n, yn));
  return true;
}

void fmac::locked(std::string_view reg, std::uint32_t offset, std::string_view what)
{
  warn_once_or_refuse(
      lock_logged_, reg, offset,
      std::format("{} cannot change while PARAM.START is set, the old value is kept", what));
}

void fmac::x1_config_written(std::uint32_t old, std::uint32_t)
{
  if(get(regs_, field("PARAM", "START")) != 0)
  {
    regs_.poke(x1_config_.offset, old);
    locked("X1BUFCFG", x1_config_.offset, "FMAC_X1BUFCFG");
    return;
  }
  settle();
}

void fmac::x2_config_written(std::uint32_t old, std::uint32_t now)
{
  if(get(regs_, field("PARAM", "START")) != 0 and x2_size_.of(now) != x2_size_.of(old))
  {
    regs_.poke(x2_config_.offset, (now & ~x2_size_.mask()) | (old & x2_size_.mask()));
    locked("X2BUFCFG", x2_config_.offset, "X2_BUF_SIZE");
  }
}

void fmac::y_config_written(std::uint32_t old, std::uint32_t)
{
  if(get(regs_, field("PARAM", "START")) != 0)
  {
    regs_.poke(y_config_.offset, old);
    locked("YBUFCFG", y_config_.offset, "FMAC_YBUFCFG");
    return;
  }
  settle();
}

void fmac::param_written(std::uint32_t old, std::uint32_t now)
{
  if((old & start_bit) != 0)
  {
    auto const kept = (old & ~start_bit) | (now & start_bit);
    regs_.poke(param_.offset, kept);
    if((now & ~start_bit) != (old & ~start_bit))
    {
      locked("PARAM", param_.offset, "PARAM.P, Q, R and FUNC");
    }
    if((now & start_bit) == 0)
    {
      state_.loading    = 0;
      state_.load_total = 0;
      state_.load_done  = 0;
      state_.filter     = 0;
    }
    return;
  }
  if((now & start_bit) == 0)
  {
    return;
  }
  auto const function = function_.of(now);
  auto const p        = count_p_.of(now);
  auto const q        = count_q_.of(now);
  if(function == load_x1 or function == load_x2 or function == load_y)
  {
    auto const total = function == load_x2 ? p + q : p;
    if(total == 0)
    {
      regs_.poke(param_.offset, now & ~start_bit);
      return;
    }
    state_.loading    = function;
    state_.load_total = total;
    state_.load_done  = 0;
    return;
  }
  if(function == fir_function or function == iir_function)
  {
    if(filter_refused(function, now))
    {
      return;
    }
    state_.filter = function;
    if(function == iir_function and state_.y_count == 0)
    {
      auto const size = std::max(y_size(), 1u);
      state_.y_read   = q % size;
      state_.y_write  = q % size;
    }
    try_start();
    return;
  }
  regs_.poke(param_.offset, now & ~start_bit);
  warn_once_or_refuse(
      reserved_logged_, "PARAM", param_.offset,
      std::format("FUNC {} is reserved, START is cleared and nothing starts", function));
}

void fmac::control_written(std::uint32_t old, std::uint32_t now)
{
  auto word       = now;
  auto lock_broke = false;
  if(get(regs_, field("PARAM", "START")) != 0)
  {
    auto const dma = dma_write_.mask() | dma_read_.mask();
    if((now & dma) != (old & dma))
    {
      word       = (now & ~dma) | (old & dma);
      lock_broke = true;
    }
  }
  regs_.poke(control_.offset, word & ~reset_bit);
  if((now & reset_bit) != 0)
  {
    unit_reset();
  }
  else
  {
    settle();
  }
  if(lock_broke)
  {
    locked("CR", control_.offset, "CR.DMAWEN and CR.DMAREN");
  }
}

void fmac::unit_reset()
{
  cancel_events();
  state_.x1_write   = 0;
  state_.x1_used    = 0;
  state_.y_read     = 0;
  state_.y_write    = 0;
  state_.y_count    = 0;
  state_.loading    = 0;
  state_.load_total = 0;
  state_.load_done  = 0;
  state_.filter     = 0;
  state_.busy       = 0;
  regs_.poke(status_.offset, describe("SR").reset);
  regs_.poke(param_.offset, 0);
  settle();
}

void fmac::status_written(std::uint32_t old, std::uint32_t)
{
  regs_.poke(status_.offset, old);
}

void fmac::result_written(std::uint32_t old, std::uint32_t)
{
  regs_.poke(data_out_.offset, old);
}

void fmac::data_written(std::uint32_t, std::uint32_t now)
{
  regs_.poke(data_in_.offset, 0);
  auto const sample = static_cast<std::int16_t>(now & 0xFFFFu);
  if(state_.loading != 0)
  {
    load_sample(sample);
    return;
  }
  write_sample(sample);
}

auto fmac::narrow_refused(std::uint32_t offset, std::uint8_t size) -> bool
{
  auto const word   = offset & ~3u;
  auto const halves = word == data_in_.offset or word == data_out_.offset;
  if(size == 4 or (size == 2 and halves))
  {
    return false;
  }
  warn_once_or_refuse(
      narrow_logged_, "SR", status_.offset,
      std::format("a {}-byte access to offset {:#x} is not allowed", size, offset));
  return true;
}

auto fmac::on_read(register_file& regs, std::uint32_t offset, std::uint8_t size, access_ctx access)
    -> std::expected<std::uint32_t, bus_error>
{
  auto const word = offset & ~3u;
  if(access.by == initiator::debugger)
  {
    if(word == data_out_.offset)
    {
      auto const base = y_base_.of(regs_.peek(y_config_.offset));
      auto const ysz  = std::max(y_size(), 1u);
      auto const at   = (base + state_.y_read % ysz) % memory_words;
      return read_lanes(
          static_cast<std::uint32_t>(static_cast<std::uint16_t>(state_.memory[at])), offset, size);
    }
    return dispatch_model::on_read(regs, offset, size, access);
  }
  if(narrow_refused(offset, size) or word != data_out_.offset)
  {
    return dispatch_model::on_read(regs, offset, size, access);
  }
  return read_lanes(take_sample(), offset, size);
}

auto fmac::on_write(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    std::uint32_t  old,
    std::uint32_t  value,
    access_ctx     access) -> std::expected<void, bus_error>
{
  if(narrow_refused(offset, size))
  {
    return {};
  }
  if((offset & ~3u) == data_in_.offset and size == 2 and (offset & 2u) != 0)
  {
    return {};
  }
  return dispatch_model::on_write(regs, offset, size, old, value, access);
}

void fmac::reset(register_file&, reset_kind)
{
  restore_reset_values();
}

void fmac::on_bus_reset()
{
  restore_reset_values();
}

void fmac::restore_reset_values()
{
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  cancel_events();
  auto const generation = state_.generation + 1;
  auto const memory     = state_.memory;
  auto const was_write  = state_.write_request;
  auto const was_read   = state_.read_request;
  state_                = {};
  state_.memory         = memory;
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

auto fmac_factory() -> model_factory
{
  return [](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<fmac>(ctx, desc);
  };
}

namespace
{
constexpr auto fmac_row_table = std::to_array<builtin>({
    row_of<^^fmac_factory>(
        {.ip = "FMAC", .ip_version_glob = "matrix1_v1_0_*", .families = family::u5 | family::h5}),
});
}

auto fmac_rows() -> std::span<builtin const>
{
  return fmac_row_table;
}
}
