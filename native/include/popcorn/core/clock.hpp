#pragma once

/**
 * @file
 * @brief The virtual clock of a machine and the driver that advances it.
 */

#include <popcorn/core/divisor.hpp>
#include <popcorn/core/fwd.hpp>
#include <popcorn/core/types.hpp>
#include <popcorn/export.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace popcorn::core
{
/** @brief Handle of a named clock domain, such as an APB bus, resolved once by name. */
struct clock_domain
{
  /** @brief Index of the domain within its clock, stable across restores. */
  std::uint32_t index;

  /** @brief Member-wise equality. */
  friend auto operator==(clock_domain const&, clock_domain const&) -> bool = default;
};

/**
 * @brief Plain-data state of a clock, what a snapshot saves and restores.
 */
struct clock_state
{
  /** @brief Instructions executed since reset. */
  icount now{};
  /** @brief Instruction count of the last rate change. */
  icount epoch_icount{};
  /** @brief Virtual time of the last rate change. */
  vtime epoch_time{};
  /** @brief Virtual time in picoseconds run before the last reset, summed over every reset since
   * the last power-on reset. */
  std::uint64_t before_reset_ps{};
  /** @brief Virtual time in picoseconds run before the last reset, summed over every reset of
   * any kind since the machine was built or its snapshot taken. */
  std::uint64_t board_base_ps{};
  /** @brief Core clock frequency in Hz. */
  std::uint64_t core_hz{};
  /** @brief Core cycles per instruction. */
  double cpi{1.0};
  /** @brief Clock domain names, the index is the clock_domain handle. */
  std::vector<std::string> domain_names;
  /** @brief Clock domain frequencies in Hz, 0 while unset, same indices as domain_names. */
  std::vector<std::uint64_t> domain_hz;
  /** @brief Instruction count clock::now() holds at after clock_driver::retract, 0 when nothing
   * is held: cleared once execution passes both held values. */
  icount held{};
  /** @brief Virtual time clock::time() holds at after clock_driver::retract, 0 when nothing is
   * held. */
  vtime held_time{};
  /** @brief Instruction count at which clock::time() reads idle_time, below the time of that
   * count, 0 when nothing is set: clock_driver::read_exactly sets it, the first change of the
   * count clears it. */
  icount idle_count{};
  /** @brief Virtual time clock::time() reads at idle_count. */
  vtime idle_time{};

  /** @brief Member-wise equality. */
  friend auto operator==(clock_state const&, clock_state const&) -> bool = default;
};

/**
 * @brief Virtual clock of a machine. Time is counted in executed instructions. Virtual time is
 *        piecewise linear: each rate change starts an epoch, and time within an epoch is
 *        vtime_from_instructions() of the instructions since its start. Never reads wall time.
 *        Neither copyable nor movable: models and the clock_driver hold references to it.
 */
class POPCORN_API clock
{
public:
  /**
   * @brief Creates a clock at instruction 0 and time 0.
   * @param core_hz Core clock frequency in Hz.
   * @param cpi Core cycles per instruction, at least one instruction per second must result.
   */
  explicit clock(std::uint64_t core_hz, double cpi = 1.0) pre(core_hz > 0) pre(cpi > 0.0)
      pre(static_cast<double>(core_hz) / cpi >= 1.0);

  /** @brief Not copyable. */
  clock(clock const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(clock const&) -> clock& = delete;
  /** @brief Not movable. */
  clock(clock&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(clock&&) -> clock& = delete;
  /** @brief Destroys the clock. */
  ~clock();

  /**
   * @brief Instructions executed since reset, exact to the translated block: the block hook
   *        advances the clock once per block, so the clock is the instruction counter. A block
   *        the engine leaves before its end by an exception or a fault counts its full length:
   *        deterministic, not exact. A code site that returns or stops, and the callback of an
   *        intercept, read the count of the site's own instruction, equal to an `until` stop
   *        there. A site inside a Thumb IT block counts the block's full length in a normal run,
   *        and its own instruction included in a run that single-steps for exact_instructions.
   *        Instructions single-stepped for exact_instructions count one by one, an instruction
   *        an IT condition skips included.
   *
   * The one exception is a block cut right after an access that made an interrupt deliverable:
   * the run loop takes back the instructions it did not run, see clock_driver::retract. now()
   * never goes back for that: it holds at the largest value it reached until execution passes
   * it, so a model never reads a count below one it already read.
   */
  [[nodiscard]] auto now() const noexcept -> icount
  {
    return std::max(state_.now, state_.held);
  }

  /** @brief Core clock frequency in Hz. */
  [[nodiscard]] auto core_hz() const noexcept -> std::uint64_t
  {
    return state_.core_hz;
  }

  /** @brief Core cycles per instruction. */
  [[nodiscard]] auto cpi() const noexcept -> double
  {
    return state_.cpi;
  }

  /**
   * @brief Instructions executed per virtual second: core_hz() / cpi(), rounded to the nearest
   *        Hz. Equal to core_hz() at a cpi of 1.0.
   */
  [[nodiscard]] auto instruction_hz() const noexcept -> std::uint64_t
  {
    return instruction_hz_;
  }

  /**
   * @brief Virtual time since reset: the time of the current epoch's start plus
   *        vtime_from_instructions() of the instructions executed since, at instruction_hz().
   *        After a clock_driver::retract() it stays at the value it had until the exact time
   *        passes it, through any rate change in between.
   */
  [[nodiscard]] auto time() const -> vtime
  {
    if(state_.idle_count.value != 0 and state_.now == state_.idle_count) [[unlikely]]
    {
      return state_.idle_time;
    }
    return std::max(time_at(state_.now), state_.held_time);
  }

  /** @brief Virtual time of the current epoch's start, the last rate change. */
  [[nodiscard]] auto epoch_time() const noexcept -> vtime
  {
    return state_.epoch_time;
  }

  /**
   * @brief Virtual time since the last power-on reset: time() plus the time run before every
   *        other kind of reset since. What a backup-domain device such as an RTC keeps counting
   *        through a system reset.
   */
  [[nodiscard]] auto since_power_on() const -> vtime
  {
    return vtime{state_.before_reset_ps + time().ps};
  }

  /**
   * @brief Board time: time() plus the time run before every reset of any kind, power-on
   *        included. What host-scheduled board state, such as a pending pin edge, counts in, so
   *        it keeps its instant through every reset kind.
   */
  [[nodiscard]] auto board_time() const -> vtime
  {
    return vtime{state_.board_base_ps + time().ps};
  }

  /**
   * @brief Instruction count at which a virtual time is reached at the current rate, rounded up
   *        through icount_from_vtime(), so an event scheduled for @p at never fires before it.
   *        A deadline that must hold across rate changes is scheduled with
   *        event_port::schedule_at, not converted here.
   * @param at Virtual time since reset, not before the current epoch's start.
   */
  [[nodiscard]] auto to_icount(vtime at) const -> icount pre(at.ps >= state_.epoch_time.ps)
  {
    return icount{
        state_.epoch_icount.value
        + icount_from_vtime(vtime{at.ps - state_.epoch_time.ps}, instruction_hz()).value};
  }

  /**
   * @brief Changes the core clock frequency from now on, starting a new epoch at now(), exact to
   *        the block in which firmware made the change.
   *
   * Pending deadline::time events move to the instruction count of their virtual time at the
   * new rate, deadline::instructions events keep theirs.
   * @param hz Frequency in Hz, at least one instruction per second must result.
   */
  void set_core_hz(std::uint64_t hz) pre(hz > 0) pre(static_cast<double>(hz) / cpi() >= 1.0);

  /**
   * @brief Changes the cycles per instruction from now on, starting a new epoch at now().
   *        Pending deadline::time events move to the instruction count of their virtual time
   *        at the new rate, deadline::instructions events keep theirs.
   * @param cpi Core cycles per instruction, at least one instruction per second must result.
   */
  void set_cpi(double cpi) pre(cpi > 0.0) pre(static_cast<double>(core_hz()) / cpi >= 1.0);

  /**
   * @brief Resolves a clock domain by name, creating it unset when absent. Called once when a
   *        model attaches, the handle then serves the hot path and stays valid across restores.
   * @param name Domain name, such as `apb1` or `pclk2`.
   */
  [[nodiscard]] auto domain(std::string_view name) -> clock_domain;

  /**
   * @brief Finds a clock domain by name without creating it.
   * @param name Domain name.
   * @return Its handle, empty when no model resolved the name.
   */
  [[nodiscard]] auto find_domain(std::string_view name) const -> std::optional<clock_domain>;

  /**
   * @brief Current frequency of a clock domain.
   * @param domain Handle from domain().
   * @return Frequency in Hz. 0 for a stopped clock: a domain nothing has set yet, a gated
   *         peripheral clock or a source that is off. A caller that divides by it checks for 0
   *         first. The core clock is not a domain, see core_hz(), and is never 0.
   */
  [[nodiscard]] auto hz(clock_domain domain) const -> std::uint64_t
      pre(domain.index < state_.domain_hz.size())
  {
    return state_.domain_hz[domain.index];
  }

  /**
   * @brief Sets the frequency of a clock domain, as the RCC model does when firmware reprograms
   *        the clock tree.
   * @param domain Handle from domain().
   * @param hz Frequency in Hz, 0 for a stopped clock: a gated peripheral clock or a source that
   *        is off. The core clock is set through set_core_hz(), which keeps it above 0.
   *        A change of the rate calls the hook of clock_driver::on_domain_rate_change().
   */
  void set_hz(clock_domain domain, std::uint64_t hz) pre(domain.index < state_.domain_hz.size());

private:
  friend class clock_driver;

  void start_epoch();

  void refresh_rate();

  [[nodiscard]] auto time_at(icount count) const -> vtime
      pre(count.value >= state_.epoch_icount.value)
  {
    return vtime{
        state_.epoch_time.ps
        + instruction_div_.quotient(
            ps_per_second_wide * (count.value - state_.epoch_icount.value))};
  }

  void clear_idle() noexcept
  {
    state_.idle_count = {};
    state_.idle_time  = {};
  }

  void release_passed_hold()
  {
    if(state_.now >= state_.held and time_at(state_.now) >= state_.held_time)
    {
      state_.held      = {};
      state_.held_time = {};
    }
  }

  clock_state                                 state_;
  std::uint64_t                               instruction_hz_{};
  divisor                                     instruction_div_;
  std::move_only_function<void()>             on_epoch_;
  std::move_only_function<std::uint64_t()>    charged_ahead_;
  std::move_only_function<void(clock_domain)> on_domain_;
};

/**
 * @brief Moves a clock forward and saves or restores it for the run loop. Owned by the machine
 *        and never given to models, which only read time and set frequencies through clock.
 */
class POPCORN_API clock_driver
{
public:
  /**
   * @brief Creates a driver for a clock.
   * @param driven Clock to drive, must outlive the driver.
   */
  explicit clock_driver(clock& driven) noexcept : clock_{driven}
  {}

  /**
   * @brief Adds the instructions of one translated block. Called by the block hook for every
   *        block, not once per slice, so now() is exact to the block for models and rate changes.
   * @param executed Instructions in the block, as the block hook counts them.
   */
  void advance(icount executed)
  {
    clock_.state_.now.value += executed.value;
    clock_.clear_idle();
    if(clock_.state_.held.value != 0) [[unlikely]]
    {
      clock_.release_passed_hold();
    }
  }

  /**
   * @brief Takes back instructions advance() charged for a block the engine left early, never
   *        past the start of the current epoch. clock::now() and clock::time() keep returning
   *        the values they reached before until execution passes them. The held values are part
   *        of clock_state, so a snapshot keeps them.
   *
   * A rate change inside the hold starts its epoch at the exact count. time() stays at the
   * held time until the exact time reaches it and then follows the new epoch, and now() stays at
   * the held count. A time-keyed event already overdue at scheduling, and an event a model
   * schedules at now(), key to the held now(): they fire once execution reaches it, not at the
   * exact count.
   * @param unrun Instructions charged but not run.
   */
  void retract(icount unrun)
  {
    clock_.clear_idle();
    clock_.state_.held      = clock_.now();
    clock_.state_.held_time = clock_.time();
    auto& now               = clock_.state_.now.value;
    now -= std::min(unrun.value, now - clock_.state_.epoch_icount.value);
  }

  /**
   * @brief Takes back instructions advance() charged for the rest of the block a code site
   *        stands in, at most down to the start of the current epoch, so the site reads the
   *        clock of its own instruction. Unlike retract(), nothing is held: clock::now() and
   *        clock::time() read the lower value, except where a hold from a retract() keeps them
   *        higher. The site pairs it with advance() of the returned amount when the run goes
   *        on through the block.
   * @param ahead Instructions charged for the block from the site on.
   * @return Instructions taken back, below @p ahead only when the epoch start is nearer.
   */
  auto rewind(icount ahead) -> icount
  {
    auto&      now   = clock_.state_.now.value;
    auto const taken = std::min(ahead.value, now - clock_.state_.epoch_icount.value);
    now -= taken;
    clock_.clear_idle();
    return icount{taken};
  }

  /**
   * @brief Instructions executed since reset, exact after a retract(), where clock::now() holds
   *        at the value it reached. Budgets and deadlines count with it.
   */
  [[nodiscard]] auto exact_now() const noexcept -> icount
  {
    return clock_.state_.now;
  }

  /** @brief Virtual time of exact_now(), where clock::time() holds after a retract(). */
  [[nodiscard]] auto exact_time() const -> vtime
  {
    return clock_.time_at(clock_.state_.now);
  }

  /**
   * @brief Virtual time of an instruction count of the current epoch, at the current rate.
   * @param count Instruction count, raised to the epoch's start when below it.
   */
  [[nodiscard]] auto time_at(icount count) const -> vtime
  {
    return clock_.time_at(std::max(count, clock_.state_.epoch_icount));
  }

  /**
   * @brief Moves time to a deadline while the core idles, as a tickless WFI does.
   * @param deadline Instruction count to move to, not before now.
   */
  void jump_to(icount deadline) pre(deadline.value >= clock_.state_.now.value)
  {
    if(deadline != clock_.state_.now)
    {
      clock_.clear_idle();
    }
    clock_.state_.now = deadline;
    if(clock_.state_.held.value != 0)
    {
      clock_.release_passed_hold();
    }
  }

  /**
   * @brief Makes clock::time() read @p at while the count stays where it is, below the time of
   *        that count: a core that idles stands at a time inside the cycle in progress. The
   *        count and the cycle grid are unchanged, so the next instruction ends at the grid time
   *        after the count and every event keeps its instruction count. Does nothing while a
   *        retract() holds the clock.
   * @param at Virtual time to read, above the time of the preceding count and not above the
   *        time of the current one.
   */
  void read_exactly(vtime at) pre(at.ps <= clock_.time_at(clock_.state_.now).ps)
      pre(clock_.state_.now.value <= clock_.state_.epoch_icount.value
          or at.ps > clock_.time_at(icount{clock_.state_.now.value - 1}).ps);

  /** @brief Makes clock::time() read the end of the cycle in progress again, undoing
   *         read_exactly(). */
  void read_cycle_end() noexcept
  {
    clock_.clear_idle();
  }

  /** @brief Whether clock::time() reads inside the cycle in progress, set by read_exactly() and
   *         kept until the count changes. */
  [[nodiscard]] auto reads_inside_cycle() const noexcept -> bool
  {
    return clock_.state_.idle_count.value != 0 and clock_.state_.idle_count == clock_.state_.now;
  }

  /** @brief Copy of the clock state, for a snapshot. */
  [[nodiscard]] auto state() const -> clock_state
  {
    return clock_.state_;
  }

  /**
   * @brief Restores a snapshot's clock state. Domain handles stay valid: the snapshot's domain
   *        names and the clock's must agree index by index on their common prefix. A domain the
   *        clock resolved after the snapshot keeps its index and restarts unset, at 0 Hz, as a
   *        fresh replay would have it. A domain only the snapshot has is added at its index.
   * @param saved State from state().
   */
  void restore(clock_state const& saved) pre(saved.domain_names.size() == saved.domain_hz.size());

  /**
   * @brief Installs the function the clock calls after every rate change, once the new epoch
   *        has started. The machine re-keys its time-keyed events there.
   * @param hook Called with no argument, empty to remove.
   */
  void on_rate_change(std::move_only_function<void()> hook);

  /**
   * @brief Installs the function a rate change asks for the instructions already charged to the
   *        clock but not retired yet, those after the current one in a translated block charged
   *        whole. The new epoch starts before them, so they run at the new rate: after a change
   *        to a faster rate, clock::time() reads up to the count times the difference of the old
   *        and the new period lower than before it, except while a clock_driver::retract() holds
   *        it and the exact time has not passed the held time.
   * @param ahead Returns the count, 0 when none or unknown, empty to remove.
   */
  void on_charged_ahead(std::move_only_function<std::uint64_t()> ahead);

  /**
   * @brief Installs the function clock::set_hz() calls after it changed a domain's rate. A
   *        restore() changes rates without calling it.
   * @param hook Called with the domain, empty to remove.
   */
  void on_domain_rate_change(std::move_only_function<void(clock_domain)> hook);

private:
  clock& clock_;
};
}
