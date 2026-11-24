#pragma once

#include <popcorn/core/types.hpp>

#include <unicorn/unicorn.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace popcorn::core
{
/** @brief Kind of memory access a lease reports, a bit mask. */
enum class hook_kind : std::uint8_t
{
  /** @brief Loads. */
  read = 1,
  /** @brief Stores. */
  write = 2,
};

/** @brief Both kinds of @p a and @p b. */
[[nodiscard]] constexpr auto operator|(hook_kind a, hook_kind b) noexcept -> hook_kind
{
  return static_cast<hook_kind>(std::to_underlying(a) | std::to_underlying(b));
}

/** @brief Whether @p set holds the kind @p bit. */
[[nodiscard]] constexpr auto has_kind(hook_kind set, hook_kind bit) noexcept -> bool
{
  return (std::to_underlying(set) & std::to_underlying(bit)) != 0;
}

/**
 * @brief Callback of a lease.
 * @param user The pointer given to acquire().
 * @param addr First address of the access.
 * @param size Bytes of the access.
 * @param kind The kind of the access, read or write, never both.
 * @param value The stored value of a write, 0 for a read.
 */
using page_callback = void (*)(
    void*        user,
    address      addr,
    std::uint8_t size,
    hook_kind    kind,
    std::int64_t value) noexcept;

/** @brief Enters or leaves an engine callback of the run state @p run names. */
using page_enter = void (*)(void* run) noexcept;

class page_hook_refs;

/** @brief One reference on the engine hooks over a guest range. Releases on destruction. */
class page_lease
{
public:
  /** @brief An empty lease. */
  page_lease() = default;
  /** @brief Takes @p other's reference. */
  page_lease(page_lease&& other) noexcept
      : refs_{std::exchange(other.refs_, nullptr)}, id_{other.id_}
  {}
  /** @brief Releases the reference held, then takes @p other's. */
  auto operator=(page_lease&& other) noexcept -> page_lease&
  {
    if(this != &other)
    {
      release();
      refs_ = std::exchange(other.refs_, nullptr);
      id_   = other.id_;
    }
    return *this;
  }
  /** @brief Not copyable. */
  page_lease(page_lease const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(page_lease const&) -> page_lease& = delete;
  /** @brief Releases the reference. */
  ~page_lease()
  {
    release();
  }

  /** @brief Releases the reference, a no-op on an empty lease. */
  void release() noexcept;

  /** @brief Whether the lease holds a reference. */
  [[nodiscard]] explicit operator bool() const noexcept
  {
    return refs_ != nullptr;
  }

private:
  friend class page_hook_refs;
  page_hook_refs* refs_{};
  std::uint64_t   id_{};
};

/**
 * @brief The engine memory hooks of one machine, shared by every user of a guest range.
 *
 * Counts leases per engine page and per kind. One engine hook per kind covers each maximal run of
 * consecutive pages with a non-zero count, so two leases over a page cost one callback walk, and
 * the TLB is flushed once per acquire or release that moves a page between 0 and 1 leases.
 * Machine thread only. Declare it before every member that holds a lease: it deletes its engine
 * hooks on destruction and expects no live lease.
 */
class page_hook_refs
{
public:
  /** @brief Not yet bound to an engine. */
  page_hook_refs() = default;
  /** @brief Not copyable. */
  page_hook_refs(page_hook_refs const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(page_hook_refs const&) -> page_hook_refs& = delete;
  /** @brief Deletes the engine hooks. Every lease must be released. */
  ~page_hook_refs();

  /**
   * @brief Binds the helper to an open engine.
   * @param engine The engine, which outlives the helper.
   * @param run The run state @p enter and @p leave are called with.
   * @param enter Called before every callback the helper serves.
   * @param leave Called after it.
   */
  void attach(uc_struct* engine, void* run, page_enter enter, page_enter leave);

  /**
   * @brief Reports the accesses of kinds @p kinds that start in [@p first - @p lead, @p last] to
   *        @p fn, until the lease is released.
   *
   * The hooks cover whole engine pages, so @p fn may run for an address of the lease's pages
   * outside its range only when the range lies beside it: the dispatch tests the start address
   * against [@p first - @p lead, @p last] itself. A callback that acquires gets the new lease
   * armed at once, called from the next access. A callback that releases is applied after the
   * dispatch.
   * @param first First address of the range.
   * @param last Last address of the range, at least @p first.
   * @param kinds Kinds reported.
   * @param fn Callback.
   * @param user Its first argument.
   * @param lead Bytes below @p first an access may start and still be reported, 3 covers a
   *        store of 4 bytes starting below the range.
   * @throws emulation_error when the engine refuses a hook, no count or hook changed.
   * @throws std::bad_alloc when the tables or the candidate buffer of the dispatch cannot grow,
   *         nothing changed.
   */
  [[nodiscard]] auto acquire(
      address       first,
      address       last,
      hook_kind     kinds,
      page_callback fn,
      void*         user,
      std::uint8_t  lead = 3) -> page_lease;

  /** @brief Engine hooks of @p kind. */
  [[nodiscard]] auto engine_hooks(hook_kind kind) const noexcept -> std::size_t;

  /** @brief Identity of the engine read hook covering the first page of @p lease, 0 when none. */
  [[nodiscard]] auto hook_of(page_lease const& lease) const noexcept -> std::uint64_t;

  /** @brief Forgets the access whose duplicate report the helper still skips, at the end of an
   * engine run. */
  void forget_access() noexcept
  {
    skip_.armed = false;
  }

  /** @brief Candidates the dispatch of an access holding more than a few leases collects without
   * allocating, never below the lease count once that is above 8. */
  [[nodiscard]] auto candidate_capacity() const noexcept -> std::size_t
  {
    return spill_.capacity();
  }

  /** @brief Leases held. */
  [[nodiscard]] auto leases() const noexcept -> std::size_t
  {
    return records_.size();
  }

  /** @brief TLB flushes done. */
  [[nodiscard]] auto flushes() const noexcept -> std::uint64_t
  {
    return flushes_;
  }

  /** @brief Engine page size in bytes. */
  [[nodiscard]] auto page_bytes() const noexcept -> std::uint64_t
  {
    return page_bytes_;
  }

private:
  friend class page_lease;

  struct record
  {
    std::uint64_t id{};
    address       low{};
    address       last{};
    hook_kind     kinds{};
    page_callback fn{};
    void*         user{};
    bool          live{true};
  };

  struct span_entry
  {
    address low{};
    address last{};
    record* held{};
  };

  struct engine_hook
  {
    page_hook_refs* refs{};
    std::size_t     index{};
    std::uint64_t   serial{};
    uc_hook         id{};
    std::uint64_t   first_page{};
    std::uint64_t   last_page{};
    record*         only{};
    std::uint32_t   covering{};
  };

  struct change
  {
    std::map<std::uint64_t, std::unique_ptr<engine_hook>> fresh{};
    std::vector<std::uint64_t>                            stale{};
  };

  struct skipped
  {
    std::uint64_t addr{};
    int           size{};
    std::size_t   index{};
    std::uint64_t serial{};
    bool          armed{};
  };

  static constexpr std::size_t kinds_count       = 2;
  static constexpr std::size_t inline_candidates = 8;

  [[nodiscard]] static constexpr auto index_of(hook_kind kind) noexcept -> std::size_t
  {
    return kind == hook_kind::read ? 0 : 1;
  }

  static void on_engine_access(
      uc_struct*    engine,
      uc_mem_type   type,
      std::uint64_t addr,
      int           size,
      std::int64_t  value,
      void*         user) noexcept;

  void dispatch(
      engine_hook const& hook,
      uc_mem_type        type,
      std::uint64_t      addr,
      int                size,
      std::int64_t       value) noexcept;
  void refresh_single(std::size_t index) noexcept;
  void release_id(std::uint64_t id) noexcept;
  void unrecord(std::uint64_t id) noexcept;
  void apply_deferred() noexcept;
  void count_pages(record const& entry, int delta, std::array<bool, kinds_count>& crossed);
  auto prepare(std::size_t index) -> change;
  void commit(std::size_t index, change& made) noexcept;
  void discard(change& made) noexcept;
  void flush() noexcept;

  uc_struct*                                                                     engine_{};
  void*                                                                          run_{};
  page_enter                                                                     enter_{};
  page_enter                                                                     leave_{};
  std::uint64_t                                                                  page_bytes_{};
  std::uint64_t                                                                  next_id_{};
  std::uint64_t                                                                  hook_serial_{};
  std::uint64_t                                                                  flushes_{};
  std::uint32_t                                                                  dispatching_{};
  std::uint64_t                                                                  reach_{};
  skipped                                                                        skip_{};
  std::map<std::uint64_t, record>                                                records_{};
  std::array<std::vector<span_entry>, kinds_count>                               by_low_{};
  std::array<std::map<std::uint64_t, std::uint32_t>, kinds_count>                counts_{};
  std::array<std::map<std::uint64_t, std::unique_ptr<engine_hook>>, kinds_count> hooks_{};
  std::vector<std::uint64_t>                                                     deferred_{};
  std::vector<record*>                                                           spill_{};
};
}
