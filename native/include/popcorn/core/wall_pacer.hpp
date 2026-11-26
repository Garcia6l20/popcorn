#pragma once

#include <chrono>
#include <cstdint>
#include <numeric>
#include <optional>
#include <tuple>

namespace popcorn::core
{
/** @brief Options of a free run paced against the wall clock. */
struct pacing
{
  /** @brief Emulated time a paced run executes per slice, and the most emulated time it keeps
   * owed to the wall clock: a lag beyond one slice is dropped. */
  std::chrono::nanoseconds slice{std::chrono::milliseconds{10}};
};

/**
 * @brief Plans an emulated position that follows the wall clock: every position it runs to is at
 *        or behind the one the wall clock allows. The anchor pairs a wall instant with a
 *        position, and the position the wall clock allows at a wall instant is the anchor's
 *        position plus the wall time elapsed since the anchor. The pacer reads no clock: every
 *        call takes the wall instant. Positions are picoseconds, and the arithmetic saturates at
 *        the bounds of std::int64_t.
 */
class wall_pacer
{
public:
  /** @brief A wall instant, on the clock the caller reads. */
  using time_point = std::chrono::steady_clock::time_point;

  /** @brief What the paced run does next. */
  struct decision
  {
    /** @brief Position the next slice runs to, empty when the run sleeps until @ref wake_at. */
    std::optional<std::int64_t> run_to_ps{};
    /** @brief Wall instant at which one slice of emulated time is allowed, set when
     * @ref run_to_ps is empty. */
    time_point wake_at{};
  };

  /** @brief A pacer with no anchor: the first plan() anchors. */
  explicit wall_pacer(pacing options) noexcept
      : slice_ps_{std::saturating_mul<std::int64_t>(options.slice.count(), ps_per_ns)}
  {}

  /** @brief Anchors at wall instant @p now and position @p position_ps. */
  void anchor(time_point now, std::int64_t position_ps) noexcept
  {
    wall0_    = now;
    base_     = position_ps;
    last_     = position_ps;
    anchored_ = true;
  }

  /** @brief Whether an anchor is set. */
  [[nodiscard]] auto anchored() const noexcept -> bool
  {
    return anchored_;
  }

  /** @brief The position the wall clock allows at @p now. */
  [[nodiscard]] auto allowed(time_point now) const noexcept -> std::int64_t pre(anchored())
  {
    auto const elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(now - wall0_).count();
    return std::saturating_add(base_, std::saturating_mul<std::int64_t>(elapsed, ps_per_ns));
  }

  /**
   * @brief Moves the anchor to @p now and @p position_ps plus one slice when the wall clock
   *        allows more than that at @p now: the lag beyond one slice is dropped.
   * @return The emulated time dropped in picoseconds, 0 when the lag is at most one slice.
   */
  auto drop_debt(time_point now, std::int64_t position_ps) noexcept -> std::int64_t pre(anchored())
  {
    auto const kept  = std::saturating_add(position_ps, slice_ps_);
    auto const ahead = allowed(now);
    if(ahead <= kept)
    {
      return 0;
    }
    wall0_ = now;
    base_  = kept;
    return std::saturating_sub(ahead, kept);
  }

  /**
   * @brief Decides the next step of a run standing at @p position_ps at wall instant @p now.
   *        Anchors there first when unanchored or when the position is below the last one seen,
   *        then drops the lag beyond one slice. The run executes up to the allowed position when
   *        it lags by a slice or more, or by any amount when @p woken. Otherwise it sleeps until
   *        the allowed position reaches one slice past @p position_ps.
   * @param woken Whether a request woke the run since its last slice.
   */
  auto plan(time_point now, std::int64_t position_ps, bool woken) noexcept -> decision
  {
    if(not anchored_ or position_ps < last_)
    {
      anchor(now, position_ps);
    }
    last_                = position_ps;
    std::ignore          = drop_debt(now, position_ps);
    auto const permitted = allowed(now);
    auto const lag       = std::saturating_sub(permitted, position_ps);
    if(lag >= slice_ps_ or (woken and lag > 0))
    {
      return {.run_to_ps = permitted};
    }
    return {.wake_at = at(std::saturating_add(position_ps, slice_ps_))};
  }

  /**
   * @brief The wall instant at which the allowed position reaches @p position_ps, rounded up to
   *        the clock's tick so the position is reached at that instant.
   */
  [[nodiscard]] auto at(std::int64_t position_ps) const noexcept -> time_point pre(anchored())
  {
    auto const ahead = std::saturating_sub(position_ps, base_);
    auto       ns    = ahead / ps_per_ns;
    if(ahead % ps_per_ns > 0)
    {
      ++ns;
    }
    return std::chrono::ceil<time_point::duration>(wall0_ + std::chrono::nanoseconds{ns});
  }

  /** @brief The slice in picoseconds. */
  [[nodiscard]] auto slice_ps() const noexcept -> std::int64_t
  {
    return slice_ps_;
  }

private:
  static constexpr std::int64_t ps_per_ns = 1'000;

  std::int64_t slice_ps_;
  time_point   wall0_{};
  std::int64_t base_{};
  std::int64_t last_{};
  bool         anchored_ = false;
};
}
