#pragma once

#include "../periph/line_bus.hpp"
#include "../periph/register_layer.hpp"
#include "engine.hpp"
#include "firewall_chain.hpp"
#include "handler_scope.hpp"
#include "memory_map.hpp"
#include "page_hooks.hpp"

#include <popcorn/arch/arch.hpp>
#include <popcorn/core/coverage.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/trace.hpp>
#include <popcorn/periph/firewall.hpp>

#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <meta>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace popcorn::core
{
/** @brief Table behind every hook_handle of a machine. */
class hook_registry
{
public:
  /** @brief Whether a slice runs, so a handle refuses removal. */
  bool running = false;
  /** @brief Trace deliveries on the stack, during which removals wait like during a slice. */
  std::uint32_t delivering = 0;
  /** @brief Last id handed out. */
  std::uint64_t last_id = 0;
  /** @brief Log sinks by id, in registration order. */
  std::map<std::uint64_t, log_sink> log_sinks{};
  /** @brief Ids whose removal waits for the end of the running slice. */
  std::vector<std::uint64_t> pending_removal{};
  /** @brief Removes the engine side of a hook, set by the machine. */
  std::move_only_function<void(std::uint64_t)> remover{};

  /** @brief Removes a hook by id, at the end of the slice when one runs. */
  void remove(std::uint64_t id) noexcept
  {
    if(log_sinks.erase(id) != 0)
    {
      return;
    }
    if(running or delivering != 0)
    {
      pending_removal.push_back(id);
      return;
    }
    if(remover)
    {
      remover(id);
    }
  }

  /** @brief Removes the hooks whose removal waited for the slice end. */
  void drain() noexcept
  {
    for(auto const id : std::exchange(pending_removal, {}))
    {
      if(remover)
      {
        remover(id);
      }
    }
  }

  /** @brief Hands a record to every log sink, in registration order. The sinks are copied
   * first, so a sink may add or remove sinks. */
  void log(log_record const& record) const
  {
    auto sinks = log_sinks;
    for(auto& [id, sink] : sinks)
    {
      sink(record);
    }
  }
};

/** @brief Routes IRQ line levels of every peripheral to the arch module, wired-OR per source:
 * the source is active while any line on it is. */
class machine_lines final : public periph::line_bus
{
public:
  /** @brief Arch module receiving the levels, set before any line is built. */
  arch::arch* arch{};
  /** @brief Active lines per interrupt source. */
  std::vector<std::uint32_t> active{};
  /** @brief Active lines on periph::nmi_source. */
  std::uint32_t nmi_active{};

  void set_irq(std::uint32_t source, bool level) override
  {
    if(source == periph::nmi_source)
    {
      if(level)
      {
        if(nmi_active++ == 0)
        {
          arch->set_nmi_line(true);
        }
      }
      else if(nmi_active > 0 and --nmi_active == 0)
      {
        arch->set_nmi_line(false);
      }
      return;
    }
    if(source >= active.size())
    {
      active.resize(source + 1);
    }
    auto& count = active[source];
    if(level)
    {
      if(count++ == 0)
      {
        arch->set_irq_line(source, true);
      }
    }
    else if(count > 0 and --count == 0)
    {
      arch->set_irq_line(source, false);
    }
  }

  void set_dma(std::uint32_t, bool) override
  {}
};

/** @brief Peer directory of a machine, filled by attach_peripherals once every model exists. */
class machine_peers final : public periph::peer_directory
{
public:
  /**
   * @brief Fills the directory.
   * @param by_name Model per peripheral name, aliases included, sorted by name.
   * @param models Every model, in description order.
   */
  void fill(
      std::vector<std::pair<std::string_view, periph::model*>> by_name,
      std::vector<periph::model*>                              models) noexcept;

  [[nodiscard]] auto find(std::string_view peripheral) const noexcept -> periph::model* override;
  [[nodiscard]] auto all() const noexcept -> std::span<periph::model* const> override;

private:
  std::vector<std::pair<std::string_view, periph::model*>> by_name_{};
  std::vector<periph::model*>                              models_{};
};

/** @brief Per peripheral state of a machine: storage, compiled semantics, lines, model. */
struct machine::peripheral_slot
{
  /**
   * @brief Creates the storage and layout of a peripheral.
   * @param peripheral Description, which the machine keeps.
   * @param queue Event queue of the machine.
   * @param index Index of the peripheral in the description, the owner of its events.
   */
  peripheral_slot(peripheral_desc const& peripheral, scheduler& queue, std::uint32_t index)
      : desc{peripheral}, regs{peripheral}, layout{peripheral}, events{queue, index},
        claimed(layout.words(), 0)
  {}

  /** @brief Description of the peripheral. */
  peripheral_desc const& desc;
  /** @brief Storage. */
  periph::register_file regs;
  /** @brief Compiled semantics of the registers no model claims. */
  periph::register_layout layout;
  /** @brief Write-once locks. */
  periph::layer_state layer{};
  /** @brief IRQ lines, one per `irqs` entry, frozen before the context spans them. */
  std::vector<periph::irq_line> irqs{};
  /** @brief Line to the non-maskable interrupt, model_context::nmi. */
  periph::irq_line nmi{};
  /** @brief DMA request lines, none until the description names them. */
  std::vector<periph::dma_request> dma{};
  /** @brief The model's event port. */
  event_port events;
  /** @brief Context handed to the model factory. */
  std::optional<periph::model_context> context{};
  /** @brief Model serving the claimed registers, null when none. */
  std::shared_ptr<periph::model> model{};
  /** @brief Non-zero for each storage word the model claims. */
  std::vector<std::uint8_t> claimed;
  /** @brief Whether a bus reset holds the peripheral, machine_services::hold_in_reset(). */
  bool held_in_reset{};
  /** @brief Whether the bus clock is gated, machine_services::gate_bus_clock(). */
  bool clock_gated{};
  /** @brief Whether a gated access was logged, once per machine life. */
  bool gate_warned{};
  /** @brief Non-zero for each word whose unmodelled access was logged, once per machine life. */
  std::vector<std::uint8_t> logged = std::vector<std::uint8_t>(claimed.size(), 0);
  /** @brief Offsets without a register whose access was logged. */
  std::set<std::uint32_t> warned{};
  /** @brief Why a CPU access to each storage word is unmodelled, none for a served word. Set
   * once the model is attached, by classify_unmodelled(). */
  std::vector<unmodelled_reason> unmodelled_reasons{};
  /** @brief aux of an mmio record per rule index of the layout, less one. */
  std::vector<std::uint16_t> trace_ids{};
  /** @brief aux per byte offset of the words holding several registers, sorted by offset. */
  std::vector<std::pair<std::uint32_t, std::uint16_t>> byte_trace_ids{};

  /** @brief Fills unmodelled_reasons from the claims, the model's storage_only() answers and
   * the layout. */
  void classify_unmodelled()
  {
    unmodelled_reasons.assign(layout.words(), unmodelled_reason::none);
    for(auto const [word, reason] : std::views::enumerate(unmodelled_reasons))
    {
      auto const at = static_cast<std::uint32_t>(word);
      if(claimed[at] != 0)
      {
        reason =
            model->storage_only(at * 4) ? unmodelled_reason::storage_only : unmodelled_reason::none;
      }
      else if(layout.find(at) == nullptr)
      {
        reason = unmodelled_reason::no_register;
      }
      else
      {
        reason = model ? unmodelled_reason::unimplemented : unmodelled_reason::no_model;
      }
    }
  }

  /** @brief Resets the register layer for a reset of @p kind, leaving the unclaimed words the
   * model keeps over that kind, keeps_over_reset(). */
  void reset_layer(reset_kind kind)
  {
    std::vector<std::uint8_t> kept;
    if(auto const* const keeper = dynamic_cast<periph::layer_keeper const*>(model.get()))
    {
      for(std::uint32_t word = 0; word < layout.words(); ++word)
      {
        auto const* const rules = layout.find(word);
        if((claimed[word] == 0 or (rules != nullptr and rules->write_once != 0))
           and keeper->keeps_over_reset(word * 4, kind))
        {
          kept.resize(layout.words(), 0);
          kept[word] = 1;
        }
      }
    }
    periph::layer_reset(layout, regs, layer, claimed, kept);
  }

  /** @brief Why a CPU access to the word at @p word is unmodelled, no_register past the
   * layout. */
  [[nodiscard]] auto unmodelled_at(std::uint32_t word) const noexcept -> unmodelled_reason
  {
    return word < unmodelled_reasons.size() ? unmodelled_reasons[word]
                                            : unmodelled_reason::no_register;
  }

  /** @brief aux of an mmio record at byte @p offset, trace_id_overflow where no register lies. */
  [[nodiscard]] auto trace_id_at(std::uint32_t offset) const noexcept -> std::uint16_t
      pre(offset / 4 < layout.words())
  {
    if(not byte_trace_ids.empty()) [[unlikely]]
    {
      auto const found = std::ranges::lower_bound(
          byte_trace_ids, offset, {}, &std::pair<std::uint32_t, std::uint16_t>::first);
      if(found != byte_trace_ids.end() and found->first == offset)
      {
        return found->second;
      }
    }
    auto const rule = layout.rule_index(offset / 4);
    return rule == 0 ? trace_id_overflow : trace_ids[rule - 1];
  }
};

/** @brief Edge counters by `(from, to)`, open addressing over a power-of-two table. */
class flat_edge_table
{
public:
  /** @brief Adds one to the count of an edge. @p key is `from << 32 | to`. */
  [[gnu::always_inline]] inline void count(std::uint64_t key);

  /** @brief Edges with a non-zero count, ordered by from then to. */
  [[nodiscard]] auto edges() const -> std::vector<edge_counter>;

  /** @brief Drops every edge. */
  void clear() noexcept;

private:
  struct slot
  {
    std::uint64_t key{};
    std::uint64_t hits{};
  };

  static auto hash(std::uint64_t key) noexcept -> std::uint64_t
  {
    return key * 0x9e37'79b9'7f4a'7c15;
  }

  void grow();

  std::vector<slot> slots_{};
  std::size_t       used_ = 0;
};

void flat_edge_table::count(std::uint64_t key)
{
  if(2 * (used_ + 1) > slots_.size())
  {
    grow();
  }
  auto const mask = slots_.size() - 1;
  for(auto at = hash(key) >> 32 & mask;; at = (at + 1) & mask)
  {
    auto& held = slots_[at];
    if(held.hits == 0)
    {
      held = {.key = key, .hits = 1};
      ++used_;
      return;
    }
    if(held.key == key)
    {
      ++held.hits;
      return;
    }
  }
}

/**
 * @brief Counts of CPU accesses to unmodelled registers by `(pc, window, word, write)`, open
 *        addressing over a power-of-two table. The slot counted last is tried first, so a
 *        polling loop that repeats one access skips the hash.
 */
class unmodelled_table
{
public:
  /** @brief One counted access. */
  struct entry
  {
    /** @brief `pc << 32 | word`. */
    std::uint64_t at{};
    /** @brief `window << 1 | write`. */
    std::uint32_t where{};
    /** @brief Why the word is unmodelled. */
    unmodelled_reason reason{};
    /** @brief Times counted, 0 for a free slot. */
    std::uint64_t hits{};
  };

  /**
   * @brief Adds one to the count of an access.
   * @param pc Address of the accessing instruction.
   * @param window Window id, mmio_window::id or raz_window::id.
   * @param word Word index in the window's peripheral or range.
   * @param write Whether the access is a write.
   * @param reason Why the word is unmodelled, fixed per window and word.
   */
  [[gnu::always_inline]] inline void count(
      address           pc,
      std::uint32_t     window,
      std::uint32_t     word,
      bool              write,
      unmodelled_reason reason);

  /** @brief Accesses with a non-zero count, in slot order. */
  [[nodiscard]] auto entries() const -> std::vector<entry>;

  /** @brief Drops every access. */
  void clear() noexcept;

private:
  static auto hash(std::uint64_t at, std::uint32_t where) noexcept -> std::uint64_t
  {
    return (at ^ std::uint64_t{where} << 13) * 0x9e37'79b9'7f4a'7c15;
  }

  void grow();

  std::vector<entry> slots_{};
  std::size_t        used_ = 0;
  std::size_t        last_ = 0;
};

void unmodelled_table::count(
    address           pc,
    std::uint32_t     window,
    std::uint32_t     word,
    bool              write,
    unmodelled_reason reason)
{
  auto const at    = std::uint64_t{pc} << 32 | word;
  auto const where = window << 1 | std::uint32_t{write};
  if(last_ < slots_.size())
  {
    auto& cached = slots_[last_];
    if(cached.at == at and cached.where == where and cached.hits != 0)
    {
      ++cached.hits;
      return;
    }
  }
  if(2 * (used_ + 1) > slots_.size())
  {
    grow();
  }
  auto const mask = slots_.size() - 1;
  for(auto index = hash(at, where) >> 32 & mask;; index = (index + 1) & mask)
  {
    auto& held = slots_[index];
    if(held.hits == 0)
    {
      held  = {.at = at, .where = where, .reason = reason, .hits = 1};
      last_ = index;
      ++used_;
      return;
    }
    if(held.at == at and held.where == where)
    {
      ++held.hits;
      last_ = index;
      return;
    }
  }
}

/** @brief Largest instruction of the supported cores in bytes, the bound of every decode from
 * a block start: a block of n instructions spans at most n times this. */
inline constexpr address max_insn_bytes = 4;

inline auto gather_le(std::span<std::byte const> from) noexcept -> std::uint32_t
{
  std::uint32_t value = 0;
  for(auto const byte : from | std::views::reverse)
  {
    value = value << 8 | std::to_integer<std::uint32_t>(byte);
  }
  return value;
}

inline void scatter_le(std::span<std::byte> to, std::uint32_t value) noexcept
{
  for(auto& byte : to)
  {
    byte = static_cast<std::byte>(value & 0xff);
    value >>= 8;
  }
}

/** @brief Coverage counters of a machine, cumulative across restores. */
struct coverage_state
{
  /** @brief Block counters per range, in enable order. */
  std::vector<block_counters> blocks{};
  /** @brief Whether some ranges overlap, so a block may count in several. */
  bool overlapping = false;
  /** @brief Range the previous block fell in, searched first. */
  std::size_t last_range = 0;
  /** @brief Edge counters. */
  flat_edge_table edges{};
  /** @brief Start of the previous counted block, the high half of the next edge key. Kept in
   * 64 bits: a 32-bit spill of it reloaded as the 64-bit key fails store forwarding once per
   * block. */
  std::uint64_t previous{};
  /** @brief Whether previous starts an edge: false after a block outside every range or a
   * control transfer that is no branch. */
  bool has_previous = false;
  /** @brief Instructions of the block at previous while it may still be left before its end, 0
   * once the engine entered another block or the block fell outside every range. */
  std::uint32_t open_insns = 0;
  /** @brief Blocks left before their end, by block start then first instruction not run. */
  std::map<std::pair<address, address>, std::uint64_t> cuts{};

  /**
   * @brief Counts a block starting at @p addr and the edge that reached it.
   * @param addr Block start.
   * @param insns Instructions of the block, as the engine translated it.
   */
  [[gnu::always_inline]] inline void count(address addr, std::uint32_t insns);

  /**
   * @brief Closes the block counted last as execution leaves it: a cut at @p pc when @p pc is one
   *        of its instructions, which therefore did not run. Called after each engine run, which
   *        ends with the block it entered last, and where an intercept returns. The engine counts
   *        no instruction at an exit, so a block left at an exit after all its counted
   *        instructions is cut too, unless the last of them ends a block by itself.
   * @param core Arch decoding the block's instructions.
   * @param pc Next instruction to run.
   * @param at_exit Whether the engine stopped at @p pc because it is one of its exits.
   */
  void leave(arch::arch const& core, address pc, bool at_exit);

private:
  static auto holds(address_range const& range, address addr) noexcept -> bool
  {
    return range.start <= addr and std::uint64_t{addr} < std::uint64_t{range.start} + range.size;
  }

  static void bump(block_counters& counters, address addr) noexcept
  {
    auto& hits = counters.hits[(addr - counters.range.start) >> 1];
    if(hits != std::numeric_limits<std::uint32_t>::max())
    {
      ++hits;
    }
  }
};

void coverage_state::count(address addr, std::uint32_t insns)
{
  auto inside = false;
  if(last_range < blocks.size() and holds(blocks[last_range].range, addr) and not overlapping)
  {
    bump(blocks[last_range], addr);
    inside = true;
  }
  else
  {
    for(auto const& [index, counters] : std::views::enumerate(blocks))
    {
      if(holds(counters.range, addr))
      {
        bump(counters, addr);
        last_range = static_cast<std::size_t>(index);
        inside     = true;
        if(not overlapping)
        {
          break;
        }
      }
    }
  }
  if(not inside)
  {
    has_previous = false;
    open_insns   = 0;
    return;
  }
  if(has_previous)
  {
    edges.count(previous << 32 | addr);
  }
  previous     = addr;
  has_previous = true;
  open_insns   = insns;
}

/** @brief Loop tracking of spin detection, active while machine_options::spin_threshold is set.
 * One loop is tracked per exception depth, so a handler's loops never restart the tracking of
 * the loop it interrupted. */
struct spin_state
{
  /** @brief Bytes after a loop head in which blocks and MMIO reads belong to the loop. */
  static constexpr address loop_window = loop_window_bytes;
  /** @brief MMIO reads kept per iteration: past them the iteration is not comparable. */
  static constexpr std::size_t max_reads = 64;
  /** @brief Depths tracked apart, deeper nesting shares the last level. */
  static constexpr std::uint32_t max_levels = 32;

  /** @brief One MMIO read of an iteration. */
  struct mmio_read
  {
    /** @brief Guest address read. */
    address addr{};
    /** @brief Value read. */
    std::uint32_t value{};
    /** @brief Flat register id, trace_id_overflow when no register lies there. */
    std::uint16_t reg{};
    /** @brief Description index of the peripheral, the owner of its model's events. */
    std::uint32_t peripheral{};

    /** @brief Member-wise equality. */
    friend auto operator==(mmio_read const&, mmio_read const&) -> bool = default;
  };

  /** @brief The loop tracked at one exception depth. */
  struct loop_state
  {
    /** @brief Head of the loop being tracked, 0 before the first backward branch. */
    address head{};
    /** @brief Back-edge target inside the loop window, adopted as head after two back edges to
     * it that do not pass the head: an inner loop that took over. Cleared when the head
     * changes, so it counts only back edges taken under the current head. */
    address candidate{};
    /** @brief Consecutive back edges to candidate since the head was taken or last reached. */
    std::uint32_t candidate_hits = 0;
    /** @brief Highest block start of the current iteration inside the loop window. */
    address last{};
    /** @brief Registers at the end of the previous iteration, valid while known. */
    std::vector<std::uint64_t> registers{};
    /** @brief Whether registers holds the previous iteration's values. */
    bool known = false;
    /** @brief MMIO reads of the previous iteration, callees included. */
    std::vector<mmio_read> reads{};
    /** @brief MMIO reads of the current iteration. */
    std::vector<mmio_read> reading{};
    /** @brief Whether the current iteration stayed within max_reads. */
    bool comparable = true;
    /** @brief Consecutive iterations without progress. */
    std::uint32_t count = 0;
    /** @brief Whether this run of iterations already raised its spin stop. */
    bool reported = false;
    /** @brief Instruction count at the start of the last head arrival compared. */
    icount mark{};
    /** @brief Whether mark starts a pass with no exception entry since, so it can open a run. */
    bool mark_valid = false;
    /** @brief Whether a run of loop passes is open for loop reports. */
    bool run_open = false;
    /** @brief Instruction count at the start of the open run's first pass. */
    icount run_start{};
    /** @brief Passes counted since the open run started. */
    std::uint32_t run_passes = 0;
    /** @brief Head of the open run. */
    address run_head{};
    /** @brief Highest block start of the loop window at the open run's last counted pass. */
    address run_last{};

    /** @brief Restarts the count, the loop made progress or slept. */
    void progress() noexcept
    {
      count    = 0;
      reported = false;
    }

    /** @brief Forgets the loop, keeping the capacity of its buffers. */
    void clear() noexcept
    {
      head           = {};
      candidate      = {};
      candidate_hits = 0;
      last           = {};
      known          = false;
      comparable     = true;
      mark_valid     = false;
      run_open       = false;
      progress();
      reads.clear();
      reading.clear();
    }
  };

  /** @brief Engine ids of the core registers compared, pc excluded. */
  std::vector<int> register_ids{};
  /** @brief Positions in register_ids of sp, r0-r3 and lr, compared first. */
  std::vector<std::size_t> subset{};
  /** @brief Engine ids of the subset. */
  std::vector<int> subset_ids{};
  /** @brief Exceptions entered and not returned from since tracking began. */
  std::uint32_t depth = 0;
  /** @brief Start of the previous block, 0 after an engine restart or an exception. */
  address previous{};
  /** @brief Full register read of this iteration. */
  std::vector<std::uint64_t> scratch{};
  /** @brief Pointers into scratch for the batch read, built once. */
  std::vector<void*> pointers{};
  /** @brief Subset read of this iteration. */
  std::vector<std::uint64_t> subset_scratch{};
  /** @brief Pointers into subset_scratch, built once. */
  std::vector<void*> subset_pointers{};
  /** @brief Tracked loop per depth, grown on first use, never shrunk. */
  std::vector<loop_state> levels = std::vector<loop_state>(1);

  /** @brief The loop tracked at the current depth. */
  [[nodiscard]] auto loop() noexcept -> loop_state&
  {
    return levels[std::min(depth, max_levels - 1)];
  }

  /** @brief The loop tracked at the current depth. */
  [[nodiscard]] auto loop() const noexcept -> loop_state const&
  {
    return levels[std::min(depth, max_levels - 1)];
  }

  /** @brief An exception was entered: one level deeper, starting with no loop. */
  void enter()
  {
    ++depth;
    auto const level = std::min(depth, max_levels - 1);
    if(levels.size() <= level)
    {
      levels.resize(level + 1);
    }
    levels[level].clear();
  }

  /** @brief An exception returned: back to the interrupted loop, clamped at depth 0. */
  void leave() noexcept
  {
    if(depth != 0)
    {
      --depth;
    }
  }

  /** @brief Restarts the count of the loop at the current depth. */
  void progress() noexcept
  {
    loop().progress();
  }

  /** @brief Forgets the run and mark of every level, keeping the loops tracked. */
  void forget_runs() noexcept
  {
    for(auto& level : levels)
    {
      level.mark_valid = false;
      level.run_open   = false;
    }
  }

  /** @brief Forgets every tracked loop. */
  void clear() noexcept
  {
    depth    = 0;
    previous = {};
    for(auto& level : levels)
    {
      level.clear();
    }
  }
};

/** @brief Buffer bytes whose translated code must be removed at the next block boundary. */
struct stale_range
{
  /** @brief Buffer written. */
  host_buffer const* buffer{};
  /** @brief First written buffer offset. */
  std::size_t first{};
  /** @brief Buffer offset past the last written byte. */
  std::size_t last{};
};

/** @brief Why an engine run ended, as the hook that stopped it saw it. */
enum class engine_end : std::uint8_t
{
  /** @brief No hook stopped it: an exit address, or the engine returned on its own. */
  exit,
  /** @brief The block or step hook reached the deadline or the earliest event. */
  event,
  /** @brief A pending exception became deliverable, at a block or after a trap hook. */
  interrupt,
  /** @brief A write inside the engine into an executable buffer left stale code to remove: a
   * guest store, or a model's write from an engine callback. */
  store,
  /** @brief The stop bits, set by a request, a model or another thread, without stale code. */
  request,
  /** @brief The wall budget ran out. */
  wall,
  /** @brief A model asked for a precise exit after the access instruction. */
  precise,
  /** @brief The engine ended at a block start with nothing due, no stop and the wall budget
   * left: the budget reached its cap, or a request whose stop bit was already taken. The engine
   * run went on at once. */
  budget,
  /** @brief An engine error, a trap, a stopping intercept, until_thread, or a callback that
   * threw, whichever hook then stopped the engine. */
  other,
};

/** @brief Number of engine_end values. */
inline constexpr std::size_t engine_end_count = std::meta::enumerators_of(^^engine_end).size();

/** @brief Engine work counters of a machine, plain counts kept on the machine's own thread,
 * never saved in snapshots. */
struct run_counters
{
  /** @brief Exception entries, counted from the arch's entry trace record. */
  std::uint64_t entries{};
  /** @brief `uc_emu_start` calls. */
  std::uint64_t engine_runs{};
  /** @brief Guest stores the store hook of a multiply mapped executable buffer saw. */
  std::uint64_t guest_stores_hooked{};
  /** @brief Code ranges written inside the engine, removed later by a drain. */
  std::uint64_t removes_in_engine{};
  /** @brief Code ranges written between engine runs, removed at once. Restores are not
   * counted. */
  std::uint64_t removes_direct{};
  /** @brief Bytes of translated code removed by restore_memory, the changed pages of executable
   * buffers. */
  std::uint64_t restore_removed_bytes{};
  /** @brief `uc_ctl_remove_cache` calls of removes_in_engine. */
  std::uint64_t remove_calls_in_engine{};
  /** @brief `uc_ctl_remove_cache` calls of removes_direct. */
  std::uint64_t remove_calls_direct{};
  /** @brief Clock moves over a self-branch: by skip_self_branch, or by the engine's budget
   * through a self-branch block. */
  std::uint64_t self_branch_skips{};
  /** @brief Engine runs in budget mode, cap exits re-entered included. */
  std::uint64_t budget_runs{};
  /** @brief Engine runs by engine_end. */
  std::array<std::uint64_t, engine_end_count> ends{};

  /** @brief Engine runs that ended as @p why. */
  [[nodiscard]] auto ended(engine_end why) const noexcept -> std::uint64_t
  {
    return ends[std::to_underlying(why)];
  }
};

/** @brief Stop request recorded by machine_services::request_stop. */
struct requested_stop
{
  /** @brief Reason the run reports. */
  stop_reason reason{};
  /** @brief Text of the request. */
  std::string detail{};
};

/** @brief Unmapped or protected access recorded by the engine's memory event hook. */
struct unmapped_access
{
  /** @brief Address of the access. */
  address addr{};
  /** @brief Kind of the access. */
  arch::memory_op op{};
};

/** @brief Exception entries and resets a goal counts its arrivals at until from. */
struct arrival_counts
{
  /** @brief run_counters::entries. */
  std::uint64_t entries{};
  /** @brief Resets done. */
  std::uint64_t resets{};
};

/** @brief Caller context saved by machine::begin_call(). */
struct saved_call
{
  /** @brief Frame of the call. */
  arch::call_frame frame{};
  /** @brief Values of `arch::registers()`, in its order. */
  std::vector<std::uint64_t> registers{};
  /** @brief Bytes of `arch::save()`. */
  std::vector<std::byte> arch_state{};
  /** @brief Whether a slice of the call reached the return sentinel. */
  bool returned{};
  /** @brief Return frames in flight when the call began, those of the caller. */
  std::size_t frames{};
  /** @brief Caller's pending intercept resume point. */
  std::optional<std::pair<address, std::size_t>> resume_past{};
  /** @brief Caller's spin exception depth: a call stopped inside a handler must not leave the
   * depth one too high. */
  std::uint32_t spin_depth{};
  /** @brief Caller's loop at spin_depth, so a call does not restart the caller's spin count. */
  spin_state::loop_state paused_loop{};
};

/** @brief How a slice ends: with a stop, or empty when only a yield bound was reached. */
struct slice_end
{
  /** @brief Stop record, empty for a yield. */
  std::optional<stop> stopped{};
  /** @brief Whether the stop is the stop_when predicate's. */
  bool asked = false;
  /** @brief Whether the slice ended for slice_request::until_thread. */
  bool thread_ready = false;
  /** @brief Whether the slice ended at a point set by the wall clock or a host thread: the wall
   * budget, a host stop request or a mail post. The stop_when predicate is not asked there. */
  bool wall_dependent = false;
};

/** @brief Run state of a machine: slice bounds, deferred requests, hooks and exception slot. */
struct machine::run_state
{
  /** @brief spin_stop of a machine whose spin_threshold is 0. */
  static constexpr std::uint64_t no_spin_stop = std::uint64_t{1} << 32;

  /** @brief Blocks between two wall clock reads, reading it every block costs 20 ns. */
  static constexpr std::uint32_t wall_check_blocks = 256;

  /** @brief Writable window of an executable buffer with two or more windows of their own engine
   * memory, watched for guest stores: Unicorn invalidates translated code on a store only through
   * the engine memory the code was translated from. Windows mapped with `uc_mem_map_alias` share
   * their owner's, so a buffer whose other windows are all such aliases is not watched. */
  struct guest_window
  {
    /** @brief Run state recording the stores. */
    run_state* run{};
    /** @brief Buffer behind the window. */
    host_buffer const* buffer{};
    /** @brief Window watched. */
    buffer_window window{};
    /** @brief Write lease over the window. */
    page_lease lease{};
  };

  /** @brief One engine MMIO mapping of a peripheral window, its own or an alias's. */
  struct mmio_window
  {
    /** @brief Run state serving the accesses. */
    run_state* run{};
    /** @brief Slot of the peripheral the window reaches. */
    peripheral_slot* slot{};
    /** @brief Peripheral named by the window, the alias for an alias window. */
    peripheral_desc const* unit{};
    /** @brief Guest address of the window. */
    address base{};
    /** @brief Bytes the window serves from base: the peripheral size rounded up to the engine
     * page, or in a page shared with other windows, up to the next window's base or the end of
     * the shared pages. */
    std::uint32_t size{};
    /** @brief Whether the window is a secure alias window, a `SEC_` instance of the
     * peripheral it aliases. */
    bool secure_alias{};
    /** @brief Index in the description of the peripheral the window reaches, the aliased one
     * for an alias window. */
    std::size_t serving{};
    /** @brief Index in windows, the window id of unmodelled access counts. */
    std::uint32_t id{};
  };

  /** @brief An intercept added with machine::add_intercept(). */
  struct intercept_entry
  {
    /** @brief Handle id. */
    std::uint64_t id{};
    /** @brief Intercepted address. */
    address at{};
    /** @brief Handler. */
    intercept_handler handler{};
    /** @brief Every call or the first only. */
    intercept_mode mode{};
    /** @brief Whether a once intercept already fired. */
    bool spent{};
    /** @brief Calls handled so far. */
    std::uint64_t calls{};
  };

  /** @brief A return hook added with machine::add_return_hook(). */
  struct return_entry
  {
    /** @brief Handle id. */
    std::uint64_t id{};
    /** @brief Function entry. */
    address at{};
    /** @brief Argument kinds captured at entry. */
    std::vector<arch::value_kind> args{};
    /** @brief Return value kind. */
    arch::value_kind returns{};
    /** @brief Handler. */
    return_handler handler{};
    /** @brief Returns handled so far. */
    std::uint64_t calls{};
  };

  /** @brief A probe added with machine::add_probe(), held by its code site. */
  struct probe_entry
  {
    /** @brief Handle id. */
    std::uint64_t id{};
    /** @brief Arrivals counted, shared with the handle, so a probe left in its site after
     * removal still counts through a live object. */
    std::shared_ptr<probe_hits> hits{};
    /** @brief Security state an arrival must run in to count, empty for any. */
    std::optional<bool> secure{};
  };

  /** @brief A watch added with machine::add_watch(). */
  struct watch_entry
  {
    /** @brief Handle id. */
    std::uint64_t id{};
    /** @brief Run state serving the hits. */
    run_state* run{};
    /** @brief First watched address. */
    address at{};
    /** @brief Watched bytes. */
    std::uint32_t size{};
    /** @brief Accesses reported. */
    watch_kind kind{};
    /** @brief Handler. */
    watch_handler handler{};
    /** @brief Inclusive guest ranges reaching the watched bytes, every alias mapping included. */
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans{};
    /** @brief Leases over the RAM and flash spans, each starting 3 bytes lower, since Unicorn
     * matches a hook on the access start address only. */
    std::vector<page_lease> leases{};

    /** @brief Whether [@p addr, @p addr + @p size) overlaps a span. */
    [[nodiscard]] auto covers(address addr, std::uint8_t size) const noexcept -> bool
    {
      auto const last = std::uint64_t{addr} + size - 1;
      return std::ranges::any_of(
          spans, [&](auto const& span) { return addr <= span.second and span.first <= last; });
    }
  };

  /** @brief Engine read hook over one guest span of a watched engine page of a host buffer,
   * the region's own mapping or an alias. */
  struct controller_hook
  {
    /** @brief Run state serving the hits. */
    run_state* owner{};
    /** @brief Buffer holding the page. */
    host_buffer const* buffer{};
    /** @brief Region the span lies in, an alias included. */
    mapped_region const* region{};
    /** @brief Buffer offset of the span's first byte, less its guest address. */
    std::int64_t to_buffer{};
    /** @brief Lease over the span. */
    page_lease lease{};
  };

  /** @brief Hooks of one run of consecutive watched engine pages, one per guest span mapping it. */
  struct controller_page
  {
    /** @brief Last engine page of the run. */
    std::size_t last_page{};
    /** @brief The hooks. */
    std::vector<std::unique_ptr<controller_hook>> hooks{};
  };

  /** @brief Watched ranges of one host buffer whose spans overlap, each span starting
   * controller_lead bytes before its range, merged so that a load start lies in one run only.
   * Keyed by its first span offset. */
  struct controller_run
  {
    /** @brief Last offset of the run. */
    std::size_t last{};
    /** @brief Model reported to, the controller of the region the run's first range was named
     * in. */
    periph::model* controller{};
    /** @brief Watched ranges of the run, inclusive buffer offsets, sorted. */
    std::vector<std::pair<std::size_t, std::size_t>> ranges{};
    /** @brief Largest last offset of ranges up to each index. */
    std::vector<std::size_t> reach{};

    /** @brief Whether buffer offsets [@p from, @p to] overlap a range. */
    [[nodiscard]] auto overlaps(std::size_t from, std::size_t to) const noexcept -> bool
    {
      auto const after =
          std::ranges::upper_bound(ranges, to, {}, [](auto const& range) { return range.first; });
      return after != ranges.begin()
         and reach[static_cast<std::size_t>(after - ranges.begin()) - 1] >= from;
    }
  };

  /** @brief Bytes a controller span starts before its range: Unicorn matches a hook on the
   * access start only, and a load is at most 8 bytes. */
  static constexpr std::size_t controller_lead = 7;

  /** @brief One engine code hook serving every intercept, return hook and probe of an
   * address. */
  struct code_site
  {
    /** @brief Run state serving the calls. */
    run_state* run{};
    /** @brief Hooked address. */
    address at{};
    /** @brief Engine hook. */
    uc_hook hook{};
    /** @brief Intercepts and return hooks of the address, in add order. */
    std::vector<std::variant<intercept_entry*, return_entry*>> entries{};
    /** @brief Probes of the address, counted before the entries, outside their indices so
     * that resume_past never counts an arrival twice. */
    std::vector<probe_entry> probes{};
  };

  /** @brief dt stamping of one sink's record stream, as trace_ring::append() stamps the ring. */
  struct dt_stream
  {
    /** @brief Instruction count the next dt counts from. */
    icount last{};
    /** @brief Whether the time base moved, so the next record follows a time record. */
    bool rebased = false;

    /** @brief Appends @p record to @p out with its dt, after a time record when needed. */
    void stamp(trace_record record, icount now, std::vector<trace_record>& out);
  };

  /** @brief A sink added with machine::add_trace_sink(). */
  struct sink_entry
  {
    /** @brief Kinds delivered. */
    trace_kinds kinds{};
    /** @brief Receiver of the batches. */
    trace_sink sink{};
    /** @brief Code ranges whose records are delivered, empty for everywhere. */
    std::vector<address_range> ranges{};
    /** @brief Fewest passes of a reported loop run the sink asks for, 0 for none. */
    std::uint32_t loop_passes = 0;
    /** @brief Clock domains whose rates the sink receives. */
    std::vector<clock_domain> domains{};
    /** @brief Records not delivered yet. */
    std::vector<trace_record> batch{};
    /** @brief Buffer of the batch being delivered, swapped with batch at each delivery so
     * neither is reallocated. */
    std::vector<trace_record> spare{};
    /** @brief Whether the sink is being called, spare then holds the batch it reads. */
    bool delivering = false;
    /** @brief dt stamping of the sink's stream. */
    dt_stream stream{};
  };

  /** @brief Address lookup entry of the machine's symbol table. */
  struct symbol_entry
  {
    /** @brief First address. */
    address value{};
    /** @brief Address past the last byte covered: value plus size, or for a size-0 symbol the
     * next entry's address, bounded by the end of the memory region holding it. */
    std::uint64_t end{};
    /** @brief Index in the symbol table. */
    std::uint32_t index{};
  };

  /** @brief Function and object symbols of some images by address. */
  struct symbol_lookup
  {
    /** @brief Entries sorted by address. */
    std::vector<symbol_entry> entries{};
    /** @brief Largest end of entries up to each position, which bounds the scan back. */
    std::vector<std::uint64_t> max_end{};
  };

  /** @brief Records a sink collects before its batch is delivered. */
  static constexpr std::size_t sink_batch = 4096;

  /** @brief A call a return hook saw enter, waiting for its return. */
  struct return_frame
  {
    /** @brief Hook that saw the entry. */
    return_entry* entry{};
    /** @brief Address the call returns to. */
    address ret{};
    /** @brief Stack pointer at entry, the same at the return under AAPCS. */
    std::uint64_t sp{};
    /** @brief Argument bits captured at entry. */
    std::vector<std::uint64_t> args{};
    /** @brief Clock at entry. */
    icount entered{};
  };

  /** @brief Creates the run state of @p machine. */
  explicit run_state(machine& machine) noexcept : owner{machine}
  {}

  /** @brief Machine the state belongs to. */
  machine& owner;
  /** @brief Engine of the machine, set once it is open. */
  uc_struct* engine{};
  /** @brief Engine memory hooks of every lease below. Declared before them: it outlives them. */
  page_hook_refs page_hooks{};
  /** @brief Arch module of the machine, cached for the block hook, set by install_hooks(). */
  arch::arch* arch{};
  /** @brief Whether a slice runs. */
  bool running = false;
  /** @brief Whether a handler of the running slice is on the stack. */
  bool in_handler = false;
  /** @brief Caller context of the call in progress. */
  std::optional<saved_call> call{};
  /** @brief Resets done so far, which tells the loop a reset superseded an engine result. */
  std::uint64_t resets{};
  /** @brief counters.entries of the arrival baseline: the slice start, or arrival_from. */
  std::uint64_t entries_at_start{};
  /** @brief resets of the arrival baseline: the slice start, or arrival_from. */
  std::uint64_t resets_at_start{};
  /** @brief Whether the running slice started with the core asleep, sampled only when the slice
   * has an until address and leave_until: a wake with no exception entry arrives at until. */
  bool asleep_at_start{};
  /** @brief Counts when the goal the next slice serves was accepted, set by its host or its
   * system right before the slice and taken at its start, cleared when the planned slice fails
   * before it runs. Empty: the slice start. */
  std::optional<arrival_counts> arrival_from{};
  /** @brief resets, readable from any thread, see machine::reset_counter(). */
  std::shared_ptr<std::atomic<std::uint64_t>> reset_count =
      std::make_shared<std::atomic<std::uint64_t>>(0);
  /** @brief Whether a failed restore left the machine unusable. */
  bool invalid = false;
  /** @brief Owners of the stop bits. Each side clears only its own bit, so no clear erases a set
   * of the other side. */
  enum stop_bit : std::uint8_t
  {
    /** @brief Engine thread: a request, a failure or stale code is pending. */
    stop_internal = 1U << 0,
    /** @brief Any thread, through machine::interrupt(): end the slice at the next boundary. */
    stop_mail = 1U << 1,
  };
  /** @brief The bits the block hook tests. */
  std::atomic<std::uint8_t> stop_bits{};

  /**
   * @brief Sets the engine thread's bit, also from another thread through do_request_stop(), then
   *        asks the engine to end its run at the next block start. The store releases, pairing
   *        with clear_internal_stop(), so a clear that erases this set sees the request made
   *        before it.
   */
  void raise_stop() noexcept
  {
    stop_bits.fetch_or(stop_internal, std::memory_order_seq_cst);
    request_engine_exit();
  }

  /** @brief Keeps @p error as the slice's failure unless one is kept already, and ends the
   * slice once the exception entry or return in progress has finished. */
  void fail_after_exception(std::exception_ptr error) noexcept
  {
    if(not failure)
    {
      failure = std::move(error);
    }
    raise_stop();
  }

  /** @brief Clears the engine thread's bit, leaving a mail bit set. */
  void clear_internal_stop() noexcept
  {
    stop_bits.fetch_and(static_cast<std::uint8_t>(~stop_internal), std::memory_order_acq_rel);
  }

  /** @brief Whether either bit is set. */
  [[nodiscard]] auto stop_pending() const noexcept -> bool
  {
    return stop_bits.load(std::memory_order_relaxed) != 0;
  }

  /** @brief Clears the mail bit. @return Whether it was set. */
  auto take_mail() noexcept -> bool
  {
    return (stop_bits.fetch_and(static_cast<std::uint8_t>(~stop_mail), std::memory_order_relaxed)
            & stop_mail)
        != 0;
  }
  /** @brief Stop requested through machine_services, from any thread, under requested_mutex.
   * Kept across slices until a slice takes it. */
  std::optional<requested_stop> requested{};
  /** @brief Whether a stop was requested. */
  [[nodiscard]] auto stop_requested() const noexcept -> bool
  {
    return has_requested.load(std::memory_order_acquire);
  }

  /** @brief Takes the requested stop, under requested_mutex when there is one. */
  auto take_requested() -> std::optional<requested_stop>
  {
    if(not stop_requested())
    {
      return std::nullopt;
    }
    std::scoped_lock const lock{requested_mutex};
    has_requested.store(false, std::memory_order_relaxed);
    return std::exchange(requested, std::nullopt);
  }
  /** @brief What the armed loop event calls, machine::set_loop_handler(). */
  std::move_only_function<void(std::uint64_t)> loop_handler{};
  /** @brief Board time of the armed loop event, machine::arm_loop(). */
  std::optional<std::uint64_t> loop_armed_ps{};
  /** @brief Sequence number of the queue entry of the armed loop event. */
  std::uint64_t loop_seq{};
  /** @brief Reset requested through machine_services. */
  std::optional<reset_kind> reset_requested{};
  /** @brief Kind of the last RESET_REQUEST stop, until a reset or a restore,
   * machine::reset_pending(). */
  std::optional<reset_kind> reset_pending{};
  /** @brief Slice end requested through machine_services. */
  bool end_requested = false;
  /** @brief Stop an arch trap handler returned from inside the engine. */
  std::optional<arch::trap_result> trap{};
  /** @brief Access the engine refused, handled between engine runs. */
  std::optional<unmapped_access> unmapped{};
  /** @brief First bus error a model returned on a CPU access in the engine run, W5f. */
  std::optional<unmapped_access> bus_fault{};
  /** @brief Intercepts by handle id. */
  std::map<std::uint64_t, std::unique_ptr<intercept_entry>> intercepts{};
  /** @brief Return hooks by handle id. */
  std::map<std::uint64_t, std::unique_ptr<return_entry>> return_hooks{};
  /** @brief Probed address by handle id. */
  std::map<std::uint64_t, address> probes{};
  /** @brief Watches by handle id. */
  std::map<std::uint64_t, std::unique_ptr<watch_entry>> watches{};
  /** @brief Ranges watched by machine_services::watch_reads, by buffer and inclusive offsets,
   * with the controller model of the region each was named in. */
  std::map<std::tuple<host_buffer const*, std::size_t, std::size_t>, periph::model*>
      controller_ranges{};
  /** @brief Runs of controller_ranges, by buffer and first span offset. */
  std::map<std::pair<host_buffer const*, std::size_t>, controller_run> controller_runs{};
  /** @brief Hooked engine pages, every page a run's span touches in runs of consecutive pages, by
   * buffer and first page index. */
  std::map<std::pair<host_buffer const*, std::size_t>, controller_page> controller_pages{};
  /** @brief Engine page size in bytes, read on the first watch_reads(). */
  std::size_t controller_page_bytes{};
  /** @brief Trace sinks by handle id. */
  std::map<std::uint64_t, std::unique_ptr<sink_entry>> sinks{};
  /** @brief The sinks selecting each kind, by kind value, in handle id order. Rebuilt by
   * update_sink_hooks(). */
  std::array<std::vector<sink_entry*>, 32> sinks_of_kind{};

  /** @brief Whether an attached trace sink selects call records, whose symbol ids follow the
   * symbol index of when it was attached. */
  [[nodiscard]] auto traces_calls() const -> bool
  {
    return std::ranges::any_of(sinks | std::views::values, [](auto const& entry) {
      return entry->kinds.contains(trace_kind::call);
    });
  }
  /** @brief Address of the block the engine runs, the pc MMIO callbacks see without the exact
   * pc hook, read by mmio records instead of the engine register. */
  address block_pc{};
  /** @brief Instructions of that block, as the block hook counted them, also while stepping. */
  std::uint32_t block_size{};
  /** @brief Whether the MMIO write being served comes from the CPU through a window whose model
   * drives the core clock, so that pc is exact. */
  bool exact_write = false;
  /** @brief Whether a code-site handler or a return hook completed at its return block runs,
   * where pc and the IT state the arch reads are those of that instruction. */
  bool exact_hook = false;
  /** @brief Whether return hooks an exception return completes run: pc holds the exception
   * return value the arch reads next, so register_view::write refuses a pc write there. */
  bool exception_return = false;
  /** @brief Whether the arch enters or returns from an exception, stacking or unstacking
   * included: the entry or return sets pc next, so register_view::write refuses a pc write
   * there. */
  bool in_exception = false;
  /** @brief An instruction and whether it lies inside a Thumb IT block. */
  struct block_entry
  {
    /** @brief Address of the instruction. */
    address pc{};
    /** @brief Whether it lies inside an IT block. */
    bool in_it{};
  };
  /** @brief pc and IT state the exact pc hooks read at the last access they saw, synced there.
   * The MMIO callback that follows reads IT state 0. */
  std::optional<block_entry> exact_access{};

  /** @brief pc of the CPU access a callback serves: exact outside the engine, while stepping,
   * while the exact pc hook is held and for a write that exact_write marks, else block_pc, the
   * start of the block making the access. */
  [[nodiscard]] auto access_pc() const -> address
  {
    return not in_engine or stepping or exact_write or exact_pc.users() != 0 ? arch->pc()
                                                                             : block_pc;
  }
  /** @brief Bus attributes of the CPU access the MMIO callbacks serve, kept after it. */
  uc_mem_attrs access{};
  /** @brief Whether the firewall refused the CPU access being dispatched, until its MMIO
   * callback reads it or the host access that dispatched it returns. */
  bool firewall_refused = false;
  /** @brief Whether the last engine run ended at a block boundary through the block hook, so
   * the next run resumes the block the edge chain expects. */
  bool boundary_stop = false;
  /** @brief Whether arrive_emulated() in the running trap ended the run before the emulated
   * instruction, so on_interrupt stops the engine once the arch resumes. */
  bool arrival_stopped = false;
  /** @brief slice_request::until_thread of the running slice: an exception return to thread
   * mode ends the engine run. Cleared with the slice. */
  bool until_thread = false;
  /** @brief slice_request::until_return of the running slice. */
  std::optional<frame_return> until_return{};
  /** @brief until_return's ret, the one value the block hook compares, 0 for none. */
  address return_block{};
  /** @brief The until_return an exception return met in on_interrupt, the stop taken by
   * bound_reached once the core unstacked, again at each slice start of the same goal, as a
   * block-path return is found again, until the first slice of the next goal drops it. */
  std::optional<frame_return> returned_at{};
  /** @brief Whether an access in the engine run asked the engine to stop right after its
   * instruction, set by request_precise_exit() and taken by take_precise_exit(). */
  bool precise_exit = false;
  /** @brief Whether spin detection runs: a spin threshold or loop reports are on. */
  bool spin_on = false;
  /** @brief Fewest passes of a reported loop run, 0 while loop reports are off: the lowest
   * non-zero of requested_loop_reports and the sinks' loop_passes. */
  std::uint32_t loop_reports = 0;
  /** @brief Loop reports machine::set_loop_reports() asks for, 0 for none. */
  std::uint32_t requested_loop_reports = 0;
  /** @brief Identical passes that request a spin stop: machine_options::spin_threshold, or no
   * count when it is 0: one past the largest count, which a pass count never reaches. */
  std::uint64_t spin_stop = no_spin_stop;
  /** @brief Spin detection state. */
  spin_state spin{};
  /** @brief Events dispatched at one instruction count, beyond which the run stops: a handler
   * that reschedules itself at the same count would otherwise never let time pass. */
  static constexpr std::uint32_t max_events_per_instant = 65536;
  /** @brief Instruction count the events of instant_events were dispatched at. */
  icount instant{};
  /** @brief Events dispatched at instant, across slices. */
  std::uint32_t instant_events = 0;
  /** @brief Whether coverage is collected, tested by the block hook. */
  bool coverage_on = false;
  /** @brief Coverage counters. */
  coverage_state coverage{};
  /** @brief Whether CPU accesses to unmodelled registers are counted, with a reference on
   * exact_pc held. */
  bool record_unmodelled = false;
  /** @brief Counts of CPU accesses to unmodelled registers. */
  unmodelled_table unmodelled_hits{};
  /** @brief Whether some sink selects block records. */
  bool sinks_want_block = false;
  /** @brief Whether some sink selects sleep records. */
  bool sinks_want_sleep = false;
  /** @brief Whether some sink selects clock records. */
  bool sinks_want_clock = false;
  /** @brief Whether a reset moved the clock back and rebase_sinks() has not run yet: the models'
   * resets deliver no core or domain rate then, the rebase sends every rate. */
  bool rebase_pending = false;
  /** @brief Whether some sink selects cut records. */
  bool sinks_want_cut = false;
  /** @brief Whether loop reports are on and some sink selects loop records. */
  bool sinks_want_loop = false;
  /** @brief Instruction count where the core went to sleep and arch::idle_reason() then, while
   * it sleeps. Set by the slice loop, cleared at the wake, a reset and a restore. */
  std::optional<std::pair<icount, std::uint8_t>> asleep_since{};
  /** @brief Start of the block whose record went to the sinks last, while the engine may still
   * leave it before its end. */
  address open_record_pc{};
  /** @brief Instructions of that block, 0 once it is known complete. */
  std::uint32_t open_record_insns = 0;
  /** @brief Whether block records go to the trace ring. */
  bool ring_blocks = false;
  /** @brief sinks_want_block or ring_blocks, the one flag the block hook tests. */
  bool block_records = false;
  /** @brief Whether the mem record hooks and their exact pc reference are held. */
  bool sink_mem_active = false;
  /** @brief Memory hooks feeding mem records while some sink selects them. */
  std::vector<page_lease> sink_mem_hooks{};
  /** @brief Symbols of machine::observed_images(), concatenated in that order. */
  std::vector<popcorn::image::symbol const*> symbols{};
  /** @brief Symbols of the loaded images by address. */
  symbol_lookup symbol_index{};
  /** @brief Symbols of the symbols-only images by address, asked where the loaded ones give
   * none. */
  symbol_lookup extra_symbol_index{};
  /** @brief Code hook sites by address. */
  std::map<address, std::unique_ptr<code_site>> sites{};
  /** @brief Calls in flight, innermost last. */
  std::vector<return_frame> frames{};
  /** @brief Return address of the innermost frame, what the block hook compares. */
  address return_watch{};
  /** @brief Whether return_watch or until_return is armed, the one flag the block hook tests
   * before either compare. */
  bool block_watch = false;

  /** @brief Recomputes block_watch after return_watch or until_return changed. */
  void rewatch() noexcept
  {
    block_watch = return_watch != 0 or until_return.has_value();
  }
  /** @brief Site address a stop left pc on and index of the entry after the stopping one: the
   * site resumes there once when the run restarts at that address. */
  std::optional<std::pair<address, std::size_t>> resume_past{};
  /** @brief Engine MMIO windows, sorted by base. */
  std::vector<std::unique_ptr<mmio_window>> windows{};
  /** @brief Memory hook making MMIO pc exact while a consumer needs it. */
  exact_pc_hook exact_pc{};
  /** @brief Store hook over the windows of models that drive the core clock, installed for the
   * machine's life. */
  exact_pc_hook clock_pc{};
  /** @brief Clock value at which the block hook stops the engine. */
  icount deadline{};
  /** @brief Instructions executed in the slice. */
  icount executed{};
  /** @brief Instructions executed since reset, machine::executed(). */
  icount retired{};
  /** @brief Instructions the clock moved by idle jumps in the slice. */
  icount jumped{};
  /** @brief Count an idle jump of the slice ended at, 0 when none: the clock stands there
   * inside the cycle in progress until the core executes. */
  icount idle_arrival{};
  /** @brief Count an event of the slice was dispatched at, 0 when none: a model read the end of
   * that cycle, so the clock does not read inside it afterwards. */
  icount event_dispatched_at{};
  /** @brief Whether the stop_when of this slice was asked for the core's current fall into
   * idle, cleared when the core executes an instruction. */
  bool idle_asked = false;
  /** @brief Instructions of the earlier slices of one run that ended at a wall-dependent point
   * with stop_when set, counted against max_instructions of a slice that continues them. The
   * window runs from the first such slice's start, not from the last stop_when ask. */
  icount since_ask{};
  /** @brief Blocks left before the next wall clock read. */
  std::uint32_t wall_countdown = wall_check_blocks;
  /** @brief Wall time at which the slice ends. */
  std::chrono::steady_clock::time_point wall_deadline{};
  /** @brief Whether the wall budget ended the engine run. */
  bool wall_expired = false;
  /** @brief First exception a callback raised in the slice. */
  std::exception_ptr failure{};
  /** @brief Whether the core is held, machine::hold_core(). */
  bool core_held = false;
  /** @brief Count up to which a hold_from_until slice left events held, machine::held_through().
   */
  std::optional<icount> held_through{};
  /** @brief `description_digest()` of the machine's description, computed once. */
  std::string description_digest{};
  /** @brief Code written while the engine ran, removed at the next block boundary. */
  std::vector<stale_range> stale_code{};
  /** @brief Whether `uc_emu_start` is on the stack. */
  bool in_engine = false;
  /** @brief Whether the tail of exact_instructions is single-stepped. */
  bool stepping = false;
  /** @brief How the running engine run single-steps a Thumb IT block, none outside one. */
  enum class it_step : std::uint8_t
  {
    /** @brief No IT step: stepping goes instruction by instruction through the step hook. */
    none,
    /** @brief The IT instruction alone. */
    head,
    /** @brief One instruction inside the block, run or skipped by its condition. */
    inside,
  };
  /** @brief The IT step of the running engine run, set by arm_it_step(), none between runs. */
  it_step it = it_step::none;
  /** @brief Address of the instruction the IT step runs. */
  address it_pc{};
  /** @brief Address after it, added to the exit list for the run. */
  address it_next{};
  /** @brief Whether the block hook charged the block of the IT step. */
  bool it_charged = false;
  /** @brief Per-instruction hook while stepping. */
  uc_hook step_hook{};
  /** @brief Exit addresses set in the engine. */
  std::vector<address> exits{};
  /** @brief Windows watched for guest stores, fixed after construction. */
  std::vector<guest_window> guest_windows{};
  /** @brief Line bus of every peripheral's IRQ lines. */
  machine_lines lines{};
  /** @brief Peripheral names, aliases included, sorted, to the description index of the
   * peripheral serving them. */
  std::vector<std::pair<std::string_view, std::uint32_t>> peripheral_index{};
  /** @brief Descriptions of the hidden models, which their slots keep by reference. */
  std::deque<peripheral_desc> hidden_descs{};
  /** @brief Models of the machine for model contexts, empty until attach_peripherals ends. */
  machine_peers peers{};
  /** @brief Bus firewall the models installed, null when none: the one firewall, or chain when
   * they installed two or more. Set only while attach_peripherals runs. */
  periph::bus_firewall* firewall{};
  /** @brief The installed firewall whose filters_peripherals() is true when exactly one is,
   * chain when two or more are, null otherwise. The peripheral window paths ask it. firewall
   * also holds the pass-through of a data-view window, which they skip. */
  periph::bus_firewall* peripheral_firewall{};
  /** @brief Composition of the firewalls, built at the second install. */
  std::optional<firewall_chain> chain{};
  /** @brief Firewalls the models installed. */
  std::size_t firewalls_installed{};
  /** @brief Peripheral whose model attach_peripherals is building, the only time a firewall may
   * be installed, null otherwise. */
  peripheral_desc const* building{};
  /** @brief Clock gates set by models while attach_peripherals builds them, applied once every
   * peripheral is named. */
  std::vector<std::pair<std::string, bool>> early_gates{};
  /** @brief Whether the engine bus filter is installed by install_hooks, for a firewall that
   * filters memory or a window that declared `data_view`. */
  bool memory_filter{};
  /** @brief Whether the arch reset runs, before the models reset: its vector reads are not
   * filtered, since the firewall still holds the policy from before the reset. */
  bool resetting_arch{};
  /** @brief Engine page size in bytes, read when the memory filter is installed. */
  std::uint32_t filter_page_bytes{};
  /** @brief Generation of the memory policy, which memory_grant holders compare: bumped by
   * every memory_policy_changed, restore and reset. */
  std::uint64_t memory_generation{1};

  /** @brief The grant machine::do_read_block or machine::do_write_block kept from its last
   * block, with the attributes of that block. */
  struct block_grant
  {
    /** @brief Attributes of the block the grant was made for. */
    bus_attrs attrs{};
    /** @brief The grant. */
    memory_grant grant{};
  };
  /** @brief Block grants, the read one then the write one. */
  std::array<block_grant, 2> block_grants{};

  /** @brief A store of a CPU-initiator block the firewalls decided before any byte of the block
   * was written. */
  struct decided_store
  {
    /** @brief First address. */
    address at{};
    /** @brief Bytes. */
    std::uint8_t size{};
    /** @brief The verdict. */
    periph::bus_verdict verdict{};
  };
  /** @brief The stores machine::do_write_block decided for the CPU-initiator block it writes,
   * which check_memory() answers from, empty otherwise. */
  std::vector<decided_store> decided{};

  /**
   * @brief The grant a block access with @p attrs and @p op starts from: the one the last block
   *        of that operation kept, or none when it had other attributes.
   */
  [[nodiscard]] auto block_grant_for(bus_attrs attrs, arch::memory_op op) noexcept -> memory_grant&
  {
    auto& kept = block_grants[op == arch::memory_op::write ? 1 : 0];
    if(kept.attrs != attrs)
    {
      kept = {.attrs = attrs};
    }
    return kept.grant;
  }

  /** @brief Whether @p grant is current and holds every byte of the access. */
  [[nodiscard]] auto
      granted(memory_grant const& grant, address addr, std::uint8_t size) const noexcept -> bool
  {
    return grant.generation == memory_generation
       and addr >= grant.first
       and std::uint64_t{addr} + size - 1u <= grant.last;
  }

  /**
   * @brief A grant for an access check_memory() just allowed: the region, or the part of it the
   *        firewall's bus_firewall::allowed_extent gives when it filters the access. An extent
   *        that does not hold the access grants nothing, generation 0, so the next access asks
   *        check_memory() again.
   * @param region Region of the access.
   */
  [[nodiscard]] auto grant(
      region_desc const& region,
      address            addr,
      std::uint8_t       size,
      bus_attrs          attrs,
      arch::memory_op    op) -> memory_grant;

  /** @brief Installs the engine's bus filter when the firewall filters memory or a window
   * declared `data_view`, with callbacks that ask the load views only in the second case. */
  void install_memory_filter();

  /**
   * @brief Asks the firewall about a host memory access, when it filters memory and @p attrs
   *        is not an unfiltered debugger access.
   * @return The verdict, `allow` when nothing filters the access.
   */
  [[nodiscard]] auto
      check_memory(address addr, std::uint8_t size, bus_attrs attrs, arch::memory_op op)
          -> periph::bus_verdict;

  /** @brief What check_store() decides about a host store before it reaches memory. */
  enum class store_check : std::uint8_t
  {
    /** @brief The store goes on. */
    allow,
    /** @brief The firewall ignores the store. */
    read_zero_write_ignore,
    /** @brief The firewall refuses the store. */
    bus_error,
    /** @brief The window the store targets is closed or the store is outside its extent. */
    unmapped,
    /** @brief The window the store targets is floating, the store is dropped. */
    drop,
  };

  /**
   * @brief Decides a host store for the window state and the firewall, the state first as for a
   *        CPU store. Nothing is asked when no firewall filters host accesses.
   * @param region Region of the store.
   * @param addr First guest address.
   * @param size Bytes.
   * @param attrs Attributes of the store.
   */
  [[nodiscard]] auto
      check_store(mapped_region const& region, address addr, std::uint8_t size, bus_attrs attrs)
          -> store_check
  {
    static_assert(
        static_cast<std::uint8_t>(periph::bus_verdict::allow)
            == static_cast<std::uint8_t>(store_check::allow)
        and static_cast<std::uint8_t>(periph::bus_verdict::read_zero_write_ignore)
                == static_cast<std::uint8_t>(store_check::read_zero_write_ignore)
        and static_cast<std::uint8_t>(periph::bus_verdict::bus_error)
                == static_cast<std::uint8_t>(store_check::bus_error));
    if(not filters_host(attrs)) [[likely]]
    {
      return store_check::allow;
    }
    if(region.write_gated) [[unlikely]]
    {
      return check_store_window(region, addr, size, attrs);
    }
    return static_cast<store_check>(check_memory(addr, size, attrs, arch::memory_op::write));
  }

  /** @brief check_store() for a gated window on a machine whose firewall filters host accesses. */
  [[nodiscard, gnu::cold, gnu::noinline]] auto check_store_window(
      mapped_region const& region,
      address              addr,
      std::uint8_t         size,
      bus_attrs            attrs) -> store_check;

  /** @brief Whether host accesses with @p attrs go through check_memory one at a time: CPU
   * and DMA accesses, and filtered debugger accesses. */
  [[nodiscard]] auto filters_host(bus_attrs attrs) const noexcept -> bool
  {
    return memory_filter
       and not resetting_arch
       and (attrs.by != initiator::debugger or attrs.filtered);
  }

  /**
   * @brief Installs a bus firewall of the machine, after the ones installed already: the first
   *        becomes firewall, the second builds chain with both.
   * @param installed Firewall.
   * @throws model_error naming the peripheral being built when firewall_chain::capacity
   *         firewalls are installed already, and naming no peripheral outside
   *         attach_peripherals.
   */
  void install_firewall(periph::bus_firewall& installed);

  /**
   * @brief Attributes of an access as models and the firewall see them: not Secure on a machine
   *        without TrustZone, unchanged otherwise.
   * @param attrs Attributes the master gave.
   */
  [[nodiscard]] auto seen(bus_attrs attrs) const noexcept -> bus_attrs;

  /**
   * @brief Whether the arch makes an unprivileged CPU access to @p addr take a bus fault, the
   *        external private peripheral bus. Only an initiator::cpu access with `privileged`
   *        clear is refused, DMA, the debugger and the host never are.
   * @param by Initiator of the access.
   * @param attrs Attributes of the access.
   * @param addr Address of the access.
   */
  [[nodiscard]] auto
      refuses_unprivileged(initiator by, bus_attrs attrs, address addr) const noexcept -> bool;

  /**
   * @brief Context a model sees for an access.
   * @param attrs Attributes of the access, as seen() returns them.
   * @param via_secure_alias Whether the access came through a secure alias.
   */
  [[nodiscard]] auto context_of(bus_attrs attrs, bool via_secure_alias) const -> periph::access_ctx;

  /**
   * @brief Builds one slot per peripheral of the description, aliases excepted, its lines, its
   *        context and its model, in description order. A cross rule whose source register the
   *        model claims never runs in the register layer, which only sees unclaimed registers:
   *        the model owns it, whatever its target.
   * @throws config_error when an alias names no peripheral, when a model claims a register its
   *         peripheral does not have, or when a cross rule from an unclaimed register would
   *         write a register the model claims.
   */
  void attach_peripherals();

  /**
   * @brief Maps every peripheral window, aliases included, as engine MMIO: one map per window
   *        alone in its engine pages, one map per run of pages windows share.
   * @throws config_error when two peripherals overlap, when the first window of its pages does
   *         not start on an engine page, or when a window sharing a page is not word-aligned.
   */
  void map_peripherals();

  /** @brief Window holding [@p addr, @p addr + @p size), null when none. */
  [[nodiscard]] auto window_at(address addr, std::uint8_t size) const noexcept -> mmio_window*;

  /**
   * @brief Serves a read of a peripheral window: the model for a claimed register, the register
   *        layer otherwise.
   * @param window Window accessed.
   * @param offset Byte offset in the window, aligned to @p size.
   * @param size Access size in bytes, 1, 2 or 4.
   * @param attrs Bus master and attributes of the access, as the master gave them.
   * @return Value right-aligned to @p size, or the firewall's or the model's bus error for a DMA
   *         or debugger access. A CPU access records the error and reads 0.
   * @throws model_error on every unmodelled access under strict_peripherals.
   */
  auto dispatch_read(
      mmio_window const& window,
      std::uint32_t      offset,
      std::uint8_t       size,
      bus_attrs          attrs) -> std::expected<std::uint32_t, bus_error>;

  /**
   * @brief Serves a write of a peripheral window, as dispatch_read().
   * @throws model_error on every unmodelled access under strict_peripherals.
   */
  auto dispatch_write(
      mmio_window const& window,
      std::uint32_t      offset,
      std::uint8_t       size,
      std::uint32_t      value,
      bus_attrs          attrs) -> std::expected<void, bus_error>;

  /**
   * @brief Hands a store into a read-only region to the model of its controller, a 64-bit store
   *        as two 4-byte stores, low address first, the second skipped after a bus error. A
   *        store the model took is reported to the watches, after the model call, when another
   *        master made it or it reached a window. A CPU store into a region without a window
   *        reaches the watches through the engine's write hook, before the model call.
   * @param region Region holding every byte of the store, its controller set.
   * @param addr Address of the store.
   * @param size Store size in bytes, 1, 2, 4 or 8.
   * @param value Value stored, right-aligned to @p size.
   * @param attrs Bus master and attributes of the store, never the debugger.
   */
  auto dispatch_controller_write(
      mapped_region const& region,
      address              addr,
      std::uint8_t         size,
      std::uint64_t        value,
      bus_attrs attrs) -> std::expected<void, bus_error> pre(region.controller != nullptr)
      pre(attrs.by != initiator::debugger) pre(size == 1 or size == 2 or size == 4 or size == 8);

  /** @brief Lowers the engine deadline to the earliest event after a model call, and ends the
   * engine run when the call changed the instruction rate. */
  void after_model(std::uint64_t instruction_hz);

  /** @brief Instructions of the running block after the current one, charged to the clock but
   * not retired yet, 0 unless an exact CPU write to a clock-driving model is being served. */
  [[nodiscard]] auto charged_ahead() const -> std::uint64_t;

  /** @brief Asks the engine to stop right after the instruction being executed, so a pending
   * interrupt an access of that instruction made deliverable is taken before the next one. */
  void request_precise_exit();

  /** @brief Asks for a precise exit after a CPU access whose firewall call threw, from an engine
   * callback, so the run stops with the error before the next instruction. */
  [[gnu::cold, gnu::noinline]] void exit_after_failed_access() noexcept;

  /** @brief Serves a CPU access from an engine callback through @p access, then asks for a
   * precise exit when the access made a pending interrupt deliverable. */
  template <typename Access> auto raising_access(Access access) -> decltype(access());

  /** @brief Records the first model bus error of a CPU access in the engine run. */
  void record_bus_fault(address addr, arch::memory_op op) noexcept;

  /**
   * @brief Answers a CPU access a dispatch failed, from its engine MMIO callback: a firewall
   *        refusal refuses the engine access, which faults precisely at the instruction, any
   *        other bus error is recorded with record_bus_fault().
   * @param addr Address of the access.
   * @param op Kind of the access.
   */
  void cpu_bus_error(address addr, arch::memory_op op);

  /**
   * @brief Logs the first access to a register of a peripheral without model, once per machine
   *        life, restore included. An arch or model debugger access under strict_peripherals is
   *        neither logged nor refused.
   * @throws model_error under strict_peripherals, on every CPU or DMA access.
   */
  void note_unmodelled(mmio_window const& window, std::uint32_t offset, bool write, initiator by);

  /**
   * @brief Serves a CPU or DMA access to a peripheral whose bus clock is gated: logs the first
   *        one of the machine's life, then leaves a trace record and a watch hit as a
   *        firewall-ignored access does. A read gives 0, a write is lost.
   * @throws model_error under strict_peripherals, before the trace record.
   */
  void note_gated(
      mmio_window const& window,
      std::uint32_t      offset,
      std::uint8_t       size,
      std::uint32_t      value,
      bool               write,
      initiator          by);

  /**
   * @brief Counts a CPU access to the word @p word of @p window when the word is unmodelled,
   *        at the exact pc. Called only while record_unmodelled holds.
   */
  void count_unmodelled(mmio_window const& window, std::uint32_t word, bool write)
  {
    auto const reason = window.slot->unmodelled_at(word);
    if(reason != unmodelled_reason::none)
    {
      unmodelled_hits.count(arch->pc(), window.id, word, write, reason);
    }
  }

  /** @brief The counted unmodelled accesses, named, ordered as coverage_data::unmodelled. */
  [[nodiscard]] auto unmodelled_accesses() const -> std::vector<unmodelled_access>;
  [[nodiscard]] auto raz_name(std::size_t index) const -> std::string;

  /**
   * @brief Logs the first access to an offset without register, once per offset. An arch or
   *        model debugger access under strict_peripherals is neither logged nor refused.
   * @throws model_error under strict_peripherals, on every CPU or DMA access.
   */
  void warn_unregistered(mmio_window const& window, std::uint32_t offset, bool write, initiator by);

  /**
   * @brief Refuses a host view access, memory_view, to data no model serves: a register of a
   *        peripheral without a model, a claimed register its model calls storage only, an offset
   *        no register covers, a raz_wi range. Logs
   *        nothing. Scans up to the first byte outside every region, window and range, where the
   *        access itself fails.
   * @param addr First guest address of the access.
   * @param size Bytes of the access.
   * @throws model_error naming the peripheral, the register when there is one, and the offset,
   *         or the range with an empty register.
   */
  void refuse_unmodelled(address addr, std::size_t size) const;

  static auto on_mmio_read(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      uc_mem_attrs  attrs,
      void*         user) noexcept -> std::uint64_t;
  static void on_mmio_write(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      std::uint64_t value,
      uc_mem_attrs  attrs,
      void*         user) noexcept;

  /** @brief Engine pages several windows share, mapped once and dispatched by address. */
  struct mmio_page
  {
    /** @brief Run state serving the accesses. */
    run_state* run{};
    /** @brief Guest address of the first shared page. */
    address base{};
    /** @brief Windows in the pages, by base. */
    std::vector<mmio_window*> members{};

    /** @brief The window serving @p addr: the last one whose base is at or below it. */
    [[nodiscard]] auto member_at(address addr) const noexcept -> mmio_window&;
  };

  /** @brief Shared pages, each mapped once. */
  std::vector<std::unique_ptr<mmio_page>> shared_pages{};

  /** @brief A machine_options::raz_wi range, mapped as engine MMIO. */
  struct raz_window
  {
    /** @brief Run state serving the accesses. */
    run_state* run{};
    /** @brief The range. */
    address_range const* range{};
    /** @brief Whether its first access was logged. */
    bool warned{};
    /** @brief Window id of unmodelled access counts: windows.size() plus its index in
     * raz_windows. */
    std::uint32_t id{};
    /** @brief Peripheral whose model declared the window, empty for a raz_wi range. */
    std::string controller{};
  };

  /** @brief The machine_options::raz_wi windows, in option order. */
  std::vector<std::unique_ptr<raz_window>> raz_windows{};

  /** @brief A window a model declared: its guest range, backed by the host buffer of its region. */
  struct window_block final : device_window
  {
    /** @brief Run state of the machine owning the window. */
    run_state* run{};
    /** @brief The declaration. */
    window_request request{};
    /** @brief Name and range, which the floating registration of the window points to. */
    address_range range_{};
    /** @brief Region in machine::memory_ that holds the window's bytes. */
    mapped_region* region{};
    /** @brief Engine page size in bytes at declaration. */
    std::uint32_t page{};

    [[nodiscard]] auto name() const noexcept -> std::string_view override;
    [[nodiscard]] auto range() const noexcept -> address_range const& override;
    [[nodiscard]] auto bytes() noexcept -> std::span<std::byte> override;
    void               set_state(window_state const& next) override;
    [[nodiscard]] auto state() const noexcept -> window_state const& override;
    void               wrote(std::uint32_t offset, std::uint32_t size) override;
    void               watch_loads(std::uint32_t offset, std::uint32_t size, bool on) override;
    void set_load_view(std::uint32_t offset, std::uint32_t size, load_view view) override;
  };

  /** @brief The firewall of a machine whose only memory filter is a data-view window: it allows
   * every access, so the engine bus filter and the host checks run with a firewall always set. */
  struct window_view_firewall final : periph::bus_firewall
  {
    auto check_peripheral(std::size_t, bus_attrs, arch::memory_op) -> periph::bus_verdict override
    {
      return periph::bus_verdict::allow;
    }

    [[nodiscard]] auto filters_memory() const -> bool override
    {
      return true;
    }
  };

  /** @brief Installed by install_memory_filter() when a data-view window needs the filter and no
   * model installed a firewall. */
  window_view_firewall view_firewall{};

  /** @brief The declared windows, in declaration order. */
  std::vector<std::unique_ptr<window_block>> window_blocks{};
  /** @brief The floating registration of each window, parallel to window_blocks and never in
   * raz_windows. Its id is assigned by map_peripherals. */
  std::vector<std::unique_ptr<raz_window>> window_raz{};
  /** @brief What model_context::windows() returns, parallel to window_blocks. */
  std::vector<window_info> window_infos{};

  /**
   * @brief Declares a window for the model being built: a region in machine::memory_ mapped in
   *        the engine with no access, and its floating registration.
   * @throws model_error outside attach_peripherals, config_error as
   *         machine_services::declare_window documents.
   * @throws emulation_error when the engine refuses the mapping.
   */
  auto declare_window(window_request const& request) -> device_window&;

  /**
   * @brief Makes @p controller the controller of the windows declared from index @p first on.
   * @throws config_error keyed `windows[<name>]` when @p controller declared a window and is
   *         stateless, since only its load() reopens the window after a restore.
   */
  void adopt_windows(std::size_t first, periph::model* controller);

  /** @brief Unmaps and forgets the windows declared from index @p first on. */
  void drop_windows(std::size_t first);

  /** @brief Whether a window change waits for the next block boundary. */
  bool window_pending{};

  /**
   * @brief Takes @p next as the state of @p block. Applies it to the engine at once, or, when the
   *        engine runs and the guest pc is inside the window, at the next block boundary.
   * @throws emulation_error when the engine refuses a protection change.
   */
  void request_window_state(window_block& block, window_state const& next);

  /**
   * @brief Shows @p block's requested state in the engine: the old extent closed, the new one
   *        mapped with the permission bits, then one TLB flush.
   * @throws emulation_error when the engine refuses a protection change.
   */
  void apply_window(window_block& block);

  /** @brief Applies the window changes that waited for a block boundary. Outside the engine. */
  void apply_pending_windows();

  /**
   * @brief Closes every window and drops every load view, a change waiting for a block boundary
   *        included, as a restore leaves them for the owners' `load()`. Outside the engine. Goes
   *        on past a window the engine refuses.
   * @throws emulation_error the first refusal of the engine.
   */
  void close_windows();

  /** @brief A range of a window whose data loads a view other than `normal` answers. */
  struct load_view_span
  {
    /** @brief First guest address. */
    std::uint64_t first{};
    /** @brief End of the range. */
    std::uint64_t end{};
    /** @brief The view, `zero` or `notify`. */
    load_view view{load_view::zero};
    /** @brief The window holding the range. */
    window_block* block{};

    friend auto operator==(load_view_span const&, load_view_span const&) -> bool = default;
  };

  /** @brief Every load_view_span of the machine, sorted by first, disjoint, adjacent spans of one
   * window and view merged. */
  std::vector<load_view_span> load_views{};

  /** @brief The window whose owner's on_window_load runs, null otherwise. */
  window_block const* window_loading{};

  /**
   * @brief Sets @p view over [@p offset, @p offset + @p size) of @p block, then flushes the TLB
   *        when the spans changed. Strong guarantee: the engine never refuses the flush.
   */
  void set_load_view(window_block& block, std::uint32_t offset, std::uint32_t size, load_view view);

  /** @brief The lowest load_view_span overlapping [@p addr, @p addr + @p size), null when none. */
  [[nodiscard]] auto view_at(std::uint64_t addr, std::uint64_t size) const noexcept
      -> load_view_span const*;

  /** @brief UC_BUS_FILTER_DATA when a load_view_span overlaps the engine page at @p page. */
  [[nodiscard, gnu::cold, gnu::noinline]] auto view_page_bits(std::uint64_t page) const noexcept
      -> unsigned;

  /**
   * @brief The value a view gives a load of @p span: 0 for `zero`, the owner's on_window_load
   *        for `notify`, empty when the load reads the stored bytes.
   * @param attrs Attributes of the load, before seen().
   */
  auto viewed_value(load_view_span const& span, address addr, std::uint8_t size, bus_attrs attrs)
      -> std::optional<std::uint64_t>;

  /**
   * @brief A host load of an open window with a data view: the view's value, reported to the
   *        watches, or empty when the load reads the stored bytes.
   */
  [[gnu::cold, gnu::noinline]] auto view_load(address addr, std::uint8_t size, bus_attrs attrs)
      -> std::optional<std::uint32_t>;

  /**
   * @brief Whether a window holds every byte of an engine load and its mapping at the state the
   *        engine serves reads none of them: a window open without read, since window_unmaps_page
   *        keeps the filter off a closed or out-of-extent page. The engine then faults the load as
   *        unmapped before any firewall or view sees it, as the host paths do.
   */
  [[nodiscard, gnu::cold, gnu::noinline]] auto
      window_refuses_load(std::uint64_t addr, unsigned size) const noexcept -> bool;

  /**
   * @brief Whether the engine page at @p page lies in a window that maps none of it at the state
   *        the engine serves: closed or outside the extent. The engine then judges no access of
   *        the page through the firewall or a view, and faults each as unmapped.
   */
  [[nodiscard, gnu::cold, gnu::noinline]] auto window_unmaps_page(std::uint64_t page) const noexcept
      -> bool;

  /** @brief Attributes of a CPU store at @p addr that reached on_bad_access, which the engine
   * reports without them: the core's arch::arch::data_attrs, as seen() hands them on. */
  [[nodiscard]] auto store_attrs(address addr) const -> bus_attrs;

  /**
   * @brief The firewall's verdict on an unaligned CPU store to a window the engine maps without
   *        write. The engine judges an aligned store before its protection fault, an unaligned
   *        one only byte by byte after it, so on_bad_access asks here once for the whole store, as
   *        the host store paths do: only when the window is open at the state the engine serves
   *        and reaches the store. A read-zero verdict reports the store to the watches and the
   *        trace sinks. A firewall that throws drops the store with no report, keeps the error
   *        and stops the run after the instruction.
   * @return The verdict, `allow` for a closed or out-of-extent window, which stays unmapped.
   */
  [[nodiscard, gnu::cold, gnu::noinline]] auto window_store_verdict(
      mapped_region const& region,
      address              addr,
      std::uint8_t         size,
      std::uint32_t        value) noexcept -> periph::bus_verdict;

  /**
   * @brief A CPU load the engine bus filter sees: stores the view's value in @p value and reports
   *        it to the watches and the trace sinks when a view answers.
   * @return Whether a view answered.
   */
  [[gnu::cold, gnu::noinline]] auto engine_view_load(
      std::uint64_t  addr,
      unsigned       size,
      uc_mem_attrs   attrs,
      std::uint64_t* value) noexcept -> bool;

  /**
   * @brief Throws model_error naming @p what while an on_window_load call runs, whose engine
   *        caller reads the TLB entry the call would flush.
   */
  void refuse_in_window_load(std::string_view what) const;

  /** @brief A `bit_band` region of the description, its alias window mapped as engine MMIO. */
  struct bit_band_window
  {
    /** @brief Run state serving the accesses. */
    run_state* run{};
    /** @brief The region: the alias window and, as `physical`, the target base. */
    region_desc const* desc{};
  };

  /** @brief The `bit_band` regions' windows, in description order. */
  std::vector<std::unique_ptr<bit_band_window>> bit_band_windows{};

  /**
   * @brief Maps the alias window of every `bit_band` region as engine MMIO.
   * @return The windows, first and last address each, for the exact pc hook.
   * @throws emulation_error when the engine refuses a mapping.
   */
  auto map_bit_bands() -> std::vector<std::pair<std::uint64_t, std::uint64_t>>;

  /** @brief Alias images of the windows of models that drive the core clock, first and last
   * address each, for the clock store hook. */
  [[nodiscard]] auto bit_band_clock_ranges() const
      -> std::vector<std::pair<std::uint64_t, std::uint64_t>>;

  /** @brief The bit-band window holding [@p addr, @p addr + @p size), null when none. */
  [[nodiscard]] auto bit_band_at(address addr, std::uint8_t size) const noexcept
      -> bit_band_window const*;

  /**
   * @brief Reads the bit an alias access names: the target unit of the access size through
   *        machine::do_read with @p attrs, so watches, firewalls, models, the trace ring and
   *        coverage see an access at the target. Its read side effects run.
   * @return 0 or 1, or bus_error::unmapped for a DMA access, or the target read's error.
   */
  auto bit_band_read(bit_band_window const& band, address addr, std::uint8_t size, bus_attrs attrs)
      -> std::expected<std::uint32_t, bus_error>;

  /**
   * @brief Sets or clears the bit an alias access names from bit 0 of @p value: reads the target
   *        unit of the access size, then writes it back with the bit changed, both through the
   *        bus with @p attrs, inside one access at one instruction count. A write into memory
   *        holding translated code takes machine::do_write's path, which drops that code from
   *        the next block on.
   * @return bus_error::unmapped for a DMA access, or the first error of the read or the write.
   */
  auto bit_band_write(
      bit_band_window const& band,
      address                addr,
      std::uint8_t           size,
      std::uint32_t          value,
      bus_attrs              attrs) -> std::expected<void, bus_error>;

  static auto on_bit_band_read(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      uc_mem_attrs  attrs,
      void*         user) noexcept -> std::uint64_t;
  static void on_bit_band_write(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      std::uint64_t value,
      uc_mem_attrs  attrs,
      void*         user) noexcept;

  /**
   * @brief Maps every machine_options::raz_wi range as engine MMIO.
   * @return The ranges, first and last address each, for the exact pc hook.
   * @throws config_error keyed `raz_wi[i]` for a range machine_options::raz_wi refuses.
   * @throws emulation_error when the engine refuses a mapping.
   */
  auto map_raz_wi(std::uint32_t page) -> std::vector<std::pair<std::uint64_t, std::uint64_t>>;

  /**
   * @brief Logs the first access to @p window, once per machine life, restore included. A
   *        debugger access under strict_peripherals is neither logged nor refused.
   * @throws model_error naming the range under strict_peripherals, on every CPU or DMA access.
   */
  void note_raz(raz_window& window, std::uint32_t offset, bool write, initiator by);

  /**
   * @brief Counts and logs a load or store of a floating window like note_raz().
   * @param region The window's region.
   * @param addr First guest address.
   * @param write Whether the access is a store.
   * @param by Initiator.
   */
  [[gnu::cold, gnu::noinline]] void
      note_floating(mapped_region const& region, address addr, bool write, initiator by);

  /** @brief The machine_options::raz_wi window holding [@p addr, @p addr + @p size), null when
   * none. */
  [[nodiscard]] auto raz_at(address addr, std::uint8_t size) const noexcept -> raz_window*;

  static auto on_raz_read(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      uc_mem_attrs  attrs,
      void*         user) noexcept -> std::uint64_t;
  static void on_raz_write(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      std::uint64_t value,
      uc_mem_attrs  attrs,
      void*         user) noexcept;

  static auto on_shared_read(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      uc_mem_attrs  attrs,
      void*         user) noexcept -> std::uint64_t;
  static void on_shared_write(
      uc_struct*    engine,
      std::uint64_t offset,
      unsigned      size,
      std::uint64_t value,
      uc_mem_attrs  attrs,
      void*         user) noexcept;

  /**
   * @brief Adds an intercept or return hook to the code site of its address, creating the site
   *        and its engine hook, and removing the translated code there, on first use.
   * @throws emulation_error when the engine refuses the hook.
   */
  void add_to_site(address at, std::variant<intercept_entry*, return_entry*> entry);

  /**
   * @brief Adds a probe to the code site of its address, as add_to_site() does.
   * @throws emulation_error when the engine refuses the hook.
   */
  void add_probe_to_site(address at, probe_entry entry);

  /**
   * @brief The code site of @p at, created with its engine hook and the translated code there
   *        removed when it does not exist yet.
   * @throws emulation_error when the engine refuses the hook.
   */
  auto site_at(address at) -> code_site&;

  /** @brief How a visit of a code site ended: on to the instruction, returned by an intercept,
   * or stopped by one. */
  enum class site_visit : std::uint8_t
  {
    proceed,
    returned,
    stopped,
  };

  /**
   * @brief Runs the probes, intercepts and return hooks of @p site, arrived at @p addr, as its
   *        code hook does. An intercept return calls arch::return_to_caller() and leaves
   *        arch::return_interrupt() to the caller. A stop records the trap and the resume point.
   * @param site Site of @p addr.
   * @param addr Address reached.
   * @param in_block Whether a counted block holds @p addr, so a return closes its coverage.
   */
  auto visit_site(code_site& site, address addr, bool in_block) -> site_visit;

  /** @brief machine_services::emulated_instruction() during a run. */
  auto arrive_emulated(address at) -> emulated_arrival;

  /** @brief Whether the stepping hook ends the engine run before the instruction it sees at
   * instruction count @p now. */
  [[nodiscard]] auto step_ends(icount now) const noexcept -> bool
  {
    return stop_pending() or now >= deadline or now >= owner.scheduler_.earliest();
  }

  /**
   * @brief Whether the engine run would drop a pc write a handler makes now, because the
   *        instruction it serves lies inside a Thumb IT block, which the engine runs to its end.
   *        A code site, a return hook at its return block and a memory hook read the IT state
   *        of their instruction. An MMIO or bus filter callback reads IT state 0, which the
   *        engine keeps inside a translated block: with an exact pc it takes the state the
   *        exact pc hook recorded at the access, exact_access, while stepping the IT step
   *        tells. Without an exact pc any instruction of the translated block inside an IT
   *        block counts, and a block that starts inside one, by the IT state the engine
   *        translated it with. An access outside an MMIO or bus filter callback, such as the
   *        stacking of an exception entry, reads no start state: register_view::write refuses
   *        a pc write during an exception entry or return before it asks. The FNC_RETURN
   *        frame a BLXNS stores is no exception entry: a model access of it, with a Secure
   *        stack inside a modelled window, writes pc and the BLXNS then sets pc to its target,
   *        so the write is lost with no error.
   * @param at pc before the write.
   * @return Whether the engine drops the write.
   */
  [[nodiscard]] auto drops_pc_write(address at) const -> bool;
  /** @brief Whether the translated block making the access being served starts inside a Thumb
   * IT block, by the IT state the engine translated it with, false outside an access. */
  [[nodiscard]] auto block_starts_inside_it() const -> bool;
  /** @brief Whether the pc an MMIO callback reads is that of its access: while stepping, for a
   * write exact_write marks, or while the exact pc hook is held. */
  [[nodiscard]] auto pc_exact() const noexcept -> bool
  {
    return stepping or exact_write or exact_pc.users() != 0;
  }

  /** @brief Whether stepping reaches the IT instruction at @p at outside an IT step, so the
   * engine run ends before it and the next one runs it alone. */
  [[nodiscard]] auto before_it(address at) const -> bool
  {
    return stepping and it == it_step::none and arch->inside_it_block(at, at + 2);
  }

  /**
   * @brief The block hook while stepping: charges the one block of an IT step and ends the
   *        engine run at any other block start, and ends it before an IT instruction outside an
   *        IT step.
   * @return Whether the engine run ends before the block.
   */
  [[gnu::cold, gnu::noinline]] auto stepped_block(uc_struct* engine, icount now) noexcept -> bool;

  /** @brief Where a code site lies in the block charged at its entry. */
  struct site_tail
  {
    /** @brief Instructions of the block from the site on, the site included, that the clock was
     * charged for and the engine does not run when the site stops or returns. 0 for a site the
     * run cannot end at. */
    std::uint32_t tail{};
    /** @brief Whether the site lies inside a Thumb IT block, where the engine ends no run. */
    bool in_it{};
  };

  /**
   * @brief Where the site at @p addr lies in the current block. Empty for a single-stepped run and
   *        for an address no instruction of the block starts at: an emulated instruction, whose
   *        clock charge comes after its site, lies past the previous block or below its start. A
   *        site at the block start takes the whole block without decoding.
   * @param addr Address reached.
   */
  [[nodiscard]] auto block_tail(address addr) const -> site_tail;

  /** @brief Removes the engine side and the entry of a hook by handle id, between slices. */
  void remove_hook(std::uint64_t id) noexcept;

  /** @brief Floating-point convention of the loaded image holding @p at, soft when none. */
  [[nodiscard]] auto abi_at(address at) const -> arch::float_abi;

  /** @brief Stack pointer, the arch register named `sp`. */
  [[nodiscard]] auto stack_pointer() const -> std::uint64_t;

  /** @brief Reports every innermost return frame a block about to run at @p addr completes. */
  void on_return_block(address addr);

  /** @brief Reports every innermost return frame the engine exception @p intno completes, as
   * arch::interrupt_returns() tells, before the arch handles it. */
  void on_exception_return(std::uint32_t intno);

  /**
   * @brief Drops the frames the stack unwound past, then reports, innermost first, each frame
   *        at the current stack pointer whose return address @p returns accepts. When a handler
   *        throws, drops the frames still matching without reporting them, then rethrows.
   */
  void complete_returns(std::function_ref<bool(address) const> returns);

  /** @brief Pops frames the stack has unwound past and recomputes return_watch. */
  void refresh_return_watch() noexcept;

  /**
   * @brief Reports an access to every watch it hits, as the bus and MMIO dispatch see it. Debugger
   *        accesses never hit.
   */
  void note_watched(address addr, std::uint8_t size, std::uint32_t value, bool write, initiator by);

  /**
   * @brief Copies each saved region into its host buffer. Buffers mapped executable anywhere are
   *        compared page by page, only changed pages are copied, and the translated code over
   *        each run of changed pages is removed at every mapping of the buffer, W5g. A sparse
   *        image goes through restore_window().
   * @throws emulation_error when the engine refuses a removal or the kernel refuses to take a
   *         window's pages back.
   */
  void restore_memory(std::span<std::pair<mapped_region const*, memory_image const*> const> plan);

  /**
   * @brief Sets a window to its fill, then writes the pieces of @p image. Its translated code is
   *        left to close_windows(), which a restore runs next: closing a window mapped
   *        executable drops the code over its whole extent.
   * @param region The window.
   * @param image Sparse image of the window, checked against it.
   * @throws emulation_error when the kernel refuses to take the pages back.
   */
  void restore_window(mapped_region const& region, memory_image const& image);

  /** @brief Restores intercept and return hook counters, matched by address in add order.
   * Hooks without a saved state start over. */
  void restore_hook_state(
      std::span<intercept_state const>   saved_intercepts,
      std::span<return_hook_state const> saved_returns);

  /**
   * @brief Hands a record the machine produced to the ring, when @p ring, and to every sink
   *        selecting its kind whose ranges hold @p pc, stamped at the current count.
   */
  void emit(trace_record const& record, address pc, bool ring);

  /** @brief As emit(), stamped at @p now. */
  void emit_at(trace_record const& record, address pc, bool ring, icount now);

  /** @brief Ends a sleep latched in asleep_since: a sleep record to the sinks selecting it,
   * @p woke_by the exception whose entry woke the core, 0 for none. */
  void end_sleep(std::uint16_t woke_by);

  /** @brief A clock record with the core's instruction rate to the sinks selecting it.
   *
   * Skipped while a rebase is pending, which then sends the core rate itself. */
  void emit_clock();

  /** @brief Delivers a domain's rate to the sinks that asked for it, unless rebase_pending. */
  void emit_domain_clock(clock_domain domain);

  /** @brief Stamps the rates of an entry's domains into its batch at @p now. */
  void stamp_domain_clocks(sink_entry& entry, icount now);

  /**
   * @brief Closes the block whose record went out last as execution leaves it at @p pc: a cut
   *        record with the instructions that did not run when @p pc is inside it.
   */
  void leave_record(address pc);

  /**
   * @brief Stamps @p record at @p now into every sink selecting its kind, only those whose
   *        ranges hold @p pc when @p ranged. Defined in trace_feed.cpp and callable only there.
   */
  [[gnu::always_inline]] inline void
      deliver(trace_record const& record, address pc, bool ranged, icount now);

  /**
   * @brief Records an MMIO access: to the ring for a CPU access, to the sinks for any, with
   *        pc 0 for DMA and debugger accesses.
   */
  void trace_mmio(
      peripheral_slot const& slot,
      address                addr,
      std::uint32_t          offset,
      std::uint8_t           size,
      std::uint32_t          value,
      bool                   write,
      initiator              by);

  /**
   * @brief Records a CPU access of memory to the trace sinks that take `mem` records, as their
   *        engine hook does: for an access the bus filter served or a routed window store the
   *        owner took, which no hook reports. Does nothing while no sink takes `mem` records.
   * @param addr Guest address.
   * @param size Bytes.
   * @param value Value read or written.
   * @param write Whether the access is a store.
   */
  void trace_memory(address addr, std::uint8_t size, std::uint32_t value, bool write);

  /**
   * @brief Tracks loops at a block starting at @p addr: at a backward branch within 256 bytes,
   *        compares the finished iteration with the previous one, counts runs of identical
   *        passes for loop reports, and requests a spin stop after
   *        machine_options::spin_threshold iterations without progress, never at threshold 0.
   */
  void spin_block(address addr);

  /**
   * @brief At a head arrival compared by spin_block(), stamped at the start of the block: counts
   *        the pass into the open run, or opens a run when it counted a pass from a valid mark,
   *        or ends the open run when it counted none. Then marks the arrival.
   * @param counted Whether the arrival counted an identical pass.
   */
  void loop_head_reached(spin_state::loop_state& loop, bool counted);

  /**
   * @brief Closes the open run of @p loop, writing its loop record to the sinks selecting loop
   *        records when it holds at least loop_reports passes.
   * @param ender What ended the run.
   * @param exception Exception number for loop_ender::exception.
   * @param at Instruction count the record is stamped at.
   */
  void end_loop_run(
      spin_state::loop_state& loop,
      loop_ender              ender,
      std::uint32_t           exception,
      icount                  at);

  /** @brief The loop record of the open run of @p loop, ended by @p ender at @p at. */
  [[nodiscard]] static auto loop_record(
      spin_state::loop_state const& loop,
      loop_ender                    ender,
      std::uint32_t                 exception,
      icount                        at) -> trace_record;

  /**
   * @brief Closes the run open at the current exception depth, see end_loop_run(), stamped at
   *        the machine's instruction count.
   */
  void end_loop_run(loop_ender ender, std::uint32_t exception = 0);

  /** @brief Whether a pending event belongs to the model of a peripheral the loop polls. */
  [[nodiscard]] auto model_due() const -> bool;

  /** @brief Records a CPU MMIO read into the iteration of the loop tracked at the current
   * exception depth, callees included, at most spin_state::max_reads per iteration. */
  void spin_read(
      peripheral_slot const& slot,
      address                addr,
      std::uint32_t          offset,
      std::uint32_t          value);

  /** @brief Text naming the loop, its function and the MMIO register it polls. */
  [[nodiscard]] auto spin_detail() const -> std::string;

  /** @brief Records an intercepted call at @p at: pc, r0 and the called symbol's index. */
  void trace_call(address at);

  /** @brief Delivers a sink's batch. */
  void flush(sink_entry& entry);

  /** @brief Delivers every sink's batch. */
  void flush_sinks();

  /** @brief Moves every sink's time base to @p now, each gets a time record first. */
  void rebase_sinks(icount now) noexcept;

  /** @brief Installs or removes the hooks that feed the selected kinds, between slices. */
  void update_sink_hooks();
  /** @brief Sets loop_reports from the requests, ending the open run when they all went, and
   * starts or clears the spin detector with it. */
  void apply_loop_reports();

  /** @brief Delivers a full batch, its failure kept as the slice's failure inside the engine. */
  void flush_full(sink_entry& entry);

  /** @brief Stamps @p record into one sink at @p now, delivering the batch when it is full. */
  void deliver_to(sink_entry& entry, trace_record const& record, icount now);

  /** @brief Whether @p pc lies in one of @p ranges. */
  static auto in_block_ranges(std::span<address_range const> ranges, address pc) noexcept -> bool;

  /** @brief Takes @p entry out of sinks_of_kind. */
  void forget_sink(sink_entry const* entry) noexcept;

  /** @brief Removes a sink, delivering its batch first, its failure dropped. */
  void remove_sink(std::uint64_t id) noexcept;

  /** @brief Rebuilds the symbol table and its address indexes from the observed images. */
  void build_symbol_index();

  /** @brief Address index of @p images, whose symbols are appended to the symbol table. */
  [[nodiscard]] auto index_symbols(std::span<popcorn::image::image const> images) -> symbol_lookup;

  /** @brief Symbol index and offset of the symbol holding @p pc, empty when none does: the
   * loaded images first, then the symbols-only images. */
  [[nodiscard]] auto symbol_at(address pc) const noexcept
      -> std::optional<std::pair<std::uint32_t, std::uint32_t>>;

  /** @brief Location of @p pc: symbol and offset from the symbol index, file and line from the
   * last loaded image whose segments cover @p pc. */
  [[nodiscard]] auto locate(address pc) const -> location;

  static void on_sink_access(
      void*        user,
      address      addr,
      std::uint8_t size,
      hook_kind    kind,
      std::int64_t value) noexcept;

  /** @brief Guest ranges reaching [@p at, @p last] through every mapping of the same bytes. */
  [[nodiscard]] auto watch_spans(address at, std::uint64_t last) const
      -> std::vector<std::pair<std::uint64_t, std::uint64_t>>;

  /** @brief Calls a watch handler and records a deferred watchpoint stop when it asks. */
  void hit_watch(watch_entry& watch, watch_hit const& hit);

  /**
   * @brief Controller model of the run holding buffer offset @p first of @p buffer when one of
   *        its ranges overlaps [@p first, @p last], null otherwise.
   */
  [[nodiscard]] auto controller_read_hit(
      host_buffer const* buffer,
      std::size_t        first,
      std::size_t        last) const noexcept -> periph::model*;

  /**
   * @brief Reports a DMA load to the controller model watching its bytes, if any.
   * @param region Region holding every byte of the load.
   * @param addr Address loaded.
   * @param size Load size in bytes.
   * @param attrs Bus master and attributes of the load.
   */
  void note_controller_read(
      mapped_region const& region,
      address              addr,
      std::uint8_t         size,
      bus_attrs            attrs);

  /**
   * @brief Rebuilds the runs of @p buffer from controller_ranges, hooks every engine page a
   *        run touches that has no hooks yet, then removes the hooks of the pages no run
   *        touches. Nothing changes when a hook is refused. A run already held is kept when its
   *        pages equal the wanted ones, which holds because the mappings of a host buffer are
   *        fixed once the machine is built.
   * @throws emulation_error when the engine refuses a hook.
   */
  void sync_controller_runs(host_buffer const* buffer);

  /**
   * @brief Hooks engine page @p page of @p buffer, one hook per guest span mapping it.
   * @throws emulation_error when the engine refuses a hook, every hook of the page removed.
   */
  auto new_controller_page(host_buffer const& buffer, std::size_t first_page, std::size_t last_page)
      -> controller_page;

  /** @brief Removes the engine hooks of a page. */
  void drop_controller_hooks(controller_page& page) noexcept;

  /**
   * @brief Whether a run of @p buffer reaches buffer offsets [@p first, @p last].
   */
  [[nodiscard]] auto controller_block_hit(
      host_buffer const* buffer,
      std::size_t        first,
      std::size_t        last) const noexcept -> bool;

  static void
      on_code_site(uc_struct* engine, std::uint64_t addr, std::uint32_t size, void* user) noexcept;
  /** @brief Enters an engine callback of the run state @p run, a page_enter. */
  static void enter_page_hook(void* run) noexcept;
  /** @brief Leaves the engine entry enter_page_hook() made, a page_enter. */
  static void leave_page_hook(void* run) noexcept;
  static void on_watch_access(
      void*        user,
      address      addr,
      std::uint8_t size,
      hook_kind    kind,
      std::int64_t value) noexcept;
  static void on_controller_read(
      void*        user,
      address      addr,
      std::uint8_t size,
      hook_kind    kind,
      std::int64_t value) noexcept;

  /**
   * @brief Takes a reference on the exact pc hook, between slices only.
   * @throws emulation_error when the engine refuses the hook.
   */
  void acquire_exact_pc() pre(not in_engine)
  {
    exact_pc.acquire();
  }

  /** @brief Drops a reference on the exact pc hook, between slices only. */
  void release_exact_pc() noexcept pre(not in_engine)
  {
    exact_pc.release();
  }

  /**
   * @brief Slot serving a peripheral name.
   * @throws config_error when the description has no such peripheral.
   */
  [[nodiscard]] auto slot(std::string_view name) const -> peripheral_slot&;

  /** @brief Address the arch module's reset reads the vector table at. */
  address reset_vector{};
  /** @brief Context handed to arch::attach(), which the module may keep. */
  std::optional<arch::arch_context> arch_context{};

  /**
   * @brief Installs the block, trap and guest store hooks and enables exits, once, after
   *        arch::attach().
   * @throws emulation_error when the engine refuses a hook.
   */
  void install_hooks();

  /**
   * @brief Runs one slice, what machine::run_slice() does.
   * @param request Bounds and stop conditions.
   */
  auto run(slice_request const& request) -> slice_result;

  /**
   * @brief Records code bytes that changed: removed at once between engine runs, at the next
   *        block boundary from inside one.
   * @throws emulation_error when the engine refuses an immediate removal.
   */
  void code_changed(host_buffer const& buffer, std::size_t first, std::size_t last);

  /**
   * @brief Calls every periph::reset_listener's `before_reset` in description order, inside a
   *        handler scope, with the clock at the reset's time.
   * @throws Any exception a listener threw, before any later listener runs.
   */
  void notify_before_reset(reset_kind kind);

  /**
   * @brief Calls every periph::snapshot_listener's `before_snapshot` in description order,
   *        inside a handler scope.
   * @throws Any exception a listener threw, before any later listener runs.
   */
  void notify_before_snapshot();

  /**
   * @brief notify_before_reset(), then reset_notified(): a throw from a listener leaves the
   *        machine unreset.
   */
  void reset_machine(reset_kind kind);

  /**
   * @brief Resets the machine as @p kind in the W5a order, and drops the per-run state of the
   *        execution the reset discards: refused access, trap, stepping. The listeners were
   *        told already.
   */
  void reset_notified(reset_kind kind);

  /** @brief Queues the armed loop event for the current clock, at or after its last reset. */
  void post_loop();

  /**
   * @brief Calls every model's `power_cut()` in description order, inside a handler scope,
   *        going on past a throw.
   * @return The first exception a model threw, null when none did.
   */
  [[nodiscard]] auto power_cut_models() noexcept -> std::exception_ptr;

  /**
   * @brief Zeroes every RAM region without `physical`, its aliases with it, sets every window
   *        declared neither `derived` nor `retain` to its fill, and drops the translated code
   *        over them. The scratch region is kept.
   * @throws emulation_error when the engine refuses the removal of translated code.
   */
  void zero_ram();

  /** @brief Removes the translated code of every stale range, then clears the flag when nothing
   * else is pending. */
  void drain_stale_code();

  /** @brief Whether a request, trap, failure or refused access waits for the run loop. */
  [[nodiscard]] auto payload_pending() const noexcept -> bool;

  /**
   * @brief Runs a callback body, keeping the first exception in the slot and raising the flag.
   * @return The body's result, true when it threw.
   */
  template <typename F> auto guarded(F&& body) noexcept -> bool
  {
    try
    {
      return std::forward<F>(body)();
    }
    catch(...)
    {
      if(not failure)
      {
        failure = std::current_exception();
      }
      raise_stop();
      return true;
    }
  }

  /** @brief Why the block hook stops the engine at clock @p now, in the order its condition
   * tests, only once a stop is due. */
  [[nodiscard]] auto boundary_cause(icount now) const noexcept -> engine_end;

  /** @brief Reads the wall clock and restarts the countdown, off the block hook's hot path. */
  [[gnu::noinline]] auto wall_expired_now() noexcept -> bool;
  /** @brief Whether an event is due at or before the exact count, one dispatch_due drains now. */
  [[nodiscard]] auto instant_left() const noexcept -> bool;
  /** @brief Instructions counted against slice_request::max_instructions: the carried since_ask,
   * the executed and the jumped of this slice. */
  [[nodiscard]] auto count_progress() const noexcept -> icount;

  /** @brief Asks the arch whether a pending interrupt is deliverable, under the guard, off the
   * block hook's hot path. */
  [[gnu::noinline]] auto deliverable() noexcept -> bool;

  /** @brief Ends the engine run at the block starting at block_pc, before it runs, for
   * @p cause. Off the block hook's hot path. */
  [[gnu::noinline]] void stop_at_block(uc_struct* engine, engine_end cause) noexcept;

  /** @brief stop_at_block for the boundary_cause of clock @p now. Off the block hook's hot path,
   * so the hook keeps no register across a call. */
  [[gnu::noinline]] void stop_at_boundary(uc_struct* engine, icount now) noexcept;

  /** @brief Completes the watched returns at block_pc and stops the engine when the until
   * return is reached there. Off the block hook's hot path.
   * @return Whether the engine was stopped. */
  [[gnu::noinline]] auto watch_block(uc_struct* engine) noexcept -> bool;

  /** @brief spin_block for the block at block_pc, under the guard, off the hot path. */
  [[gnu::noinline]] void spin_at_block() noexcept;

  /** @brief When the block at block_pc is a self-branch the arch names and no per-block
   * observer is on, moves the clock from @p now to the deadline or the next event, whichever
   * comes first, and stops the engine before the block. The skipped iterations count as
   * executed, as if they had run. Off the hot path.
   * @param engine Engine the block hook runs in.
   * @param now Clock at the block hook.
   * @return Whether it skipped. */
  [[gnu::noinline]] auto skip_self_branch(uc_struct* engine, icount now) noexcept -> bool;

  /** @brief Counts the block at block_pc of block_size instructions into coverage, under the
   * guard, off the hot path. */
  [[gnu::noinline]] void count_block() noexcept;

  /** @brief Emits the block record of the block at block_pc, under the guard, off the hot
   * path. */
  [[gnu::noinline]] void record_block() noexcept;

  /** @brief The block record of record_block() for the ring, with a null @p entry, or for one
   * sink whose stream needs a time record first or whose batch is full. */
  [[gnu::noinline, gnu::cold]] void
      record_block_slow(sink_entry* entry, icount now, std::uint16_t aux) noexcept;

  /** @brief After a trap hook resumed: whether it left a deliverable exception pending, then
   * marked as a block-boundary stop so the loop enters the handler. A fetch abort forms no
   * block, so no block hook would ever see the pending exception.
   * @return Whether the caller must stop the engine. */
  auto stop_on_pending() -> bool;

  /** @brief Engine callbacks on the stack, entered through engine_entry or
   * machine_services::engine_callback. */
  std::uint32_t entry_depth = 0;

  /** @brief How the engine run in progress counts blocks. */
  enum class count_mode : std::uint8_t
  {
    /** @brief No engine run. */
    off,
    /** @brief The engine counts a budget in translated code, the block hook does not run. */
    budget,
    /** @brief The block hook runs at every block and charges it, as with no budget. */
    live,
  };

  /** @brief Largest budget armed at once: the wall budget is read at each such exit. */
  static constexpr std::int64_t default_budget_cap = 65536;

  /** @brief Budget state of the engine, null when the engine has no budget mode. */
  uc_tb_budget* tb_budget{};
  /** @brief Mode of the engine run in progress. */
  count_mode counting = count_mode::off;
  /** @brief Budget value at the last arm or sync, so the instructions run since are the
   * difference to the engine's budget. */
  std::int64_t armed{};
  /** @brief Largest budget armed at once, default_budget_cap outside tests. */
  std::int64_t budget_cap = default_budget_cap;
  /** @brief Whether every engine run uses the live block hook, for tests comparing both modes. */
  bool budget_off = false;

  /** @brief Whether the run needs the block hook at every block: a per-block observer, or a
   * pending exception the core cannot take yet, which an instruction may unmask with no
   * callback. */
  [[nodiscard]] auto wants_live() noexcept -> bool;

  /** @brief In budget mode, charges the clock with the instructions the engine counted since the
   * last arm or sync, and takes block_pc and block_size from the block the engine runs. */
  void sync_clock() noexcept;

  /** @brief In budget mode, arms the budget to the next deadline or event, capped, 0 when a stop
   * is pending or an exception is deliverable, or turns the block hook live for the rest of the
   * engine run when wants_live() holds. */
  void rearm() noexcept;

  /** @brief Arms the budget from the clock, the deadline, the events and the pending state. */
  void arm_budget() noexcept;

  /** @brief Turns the block hook live and the budget off for the rest of the engine run. */
  void go_live() noexcept;

  /** @brief Picks the mode of the next engine run and arms it, after clearing a request to end
   * the previous one. */
  void begin_engine_run() noexcept;

  /** @brief After an engine run, synced: whether it ended at a block start with nothing due, no
   * stop and the wall budget left, because the budget reached its cap or a request whose stop bit
   * was already taken ended it, so the run goes on. Any other block-start end is recorded as a
   * block hook stop would record it. */
  [[nodiscard]] auto at_block_start_exit() noexcept -> bool;

  /** @brief Records an engine run that ended at a block start at clock @p now as stop_at_block
   * does. */
  void stop_at_boundary_exit(icount now) noexcept;

  /** @brief Asks the engine to end its run at the next block start, from any thread, after the
   * caller set a stop bit with a seq_cst read-modify-write. begin_engine_run() clears the request,
   * then reads the stop bits seq_cst. The fork stores the request with release, so a request the
   * clear erases leaves a stop bit the read sees on x86-64 and AArch64, where the read-modify-write
   * orders before the store, and the next budget cap or block hook takes any bit it misses. */
  void request_engine_exit() noexcept
  {
    if(tb_budget != nullptr)
    {
      std::ignore = uc_ctl_request_exit(engine);
    }
  }

  /** @brief Enters an engine callback: the outermost one calls sync_clock(). */
  void enter_callback() noexcept
  {
    if(entry_depth++ == 0)
    {
      sync_clock();
    }
  }

  /** @brief Leaves an engine callback: the outermost one calls rearm(). */
  void leave_callback() noexcept
  {
    if(--entry_depth == 0)
    {
      rearm();
    }
  }

  /**
   * @brief Scope of one engine callback, between enter_callback() and leave_callback(). Every
   *        callback the run state registers with the engine but the block hook runs inside one,
   *        through entry_thunk. The arch module's own callbacks enter through
   *        machine_services::engine_callback.
   */
  class engine_entry
  {
  public:
    /** @brief Enters a callback of @p run. */
    explicit engine_entry(run_state& run) noexcept : run_{run}
    {
      run_.enter_callback();
    }
    engine_entry(engine_entry const&)                    = delete;
    auto operator=(engine_entry const&) -> engine_entry& = delete;
    ~engine_entry()
    {
      run_.leave_callback();
    }

  private:
    run_state& run_;
  };

  /** @brief Run state of the user data @p user an engine callback receives. */
  template <typename User> static auto entry_run(User& user) noexcept -> run_state&
  {
    if constexpr(std::same_as<User, run_state>)
    {
      return user;
    }
    else if constexpr(requires { user.owner; })
    {
      return *user.owner;
    }
    else
    {
      return *user.run;
    }
  }

  /** @brief Whether a callback serves a guest access through an engine MMIO window or the bus
   * filter, where the engine pc is not synced. */
  bool serving_access = false;

  /** @brief pc for a record or a log a callback makes with no pc of its own: access_pc() while
   * serving a guest access, the engine pc otherwise, which the engine syncs before code,
   * memory, interrupt and instruction hooks. */
  [[nodiscard]] auto callback_pc() const -> address
  {
    return serving_access ? access_pc() : arch->pc();
  }

  /** @brief Engine callback @p callback run inside an engine_entry of the run state its last
   * argument, a @p User, names, with serving_access set when @p access. */
  template <auto callback, typename User, bool access = false> struct entry_thunk;

  /** @brief entry_thunk of a callback taking @p Args, its user data last. */
  template <
      typename Result,
      typename... Args,
      Result (*callback)(Args...) noexcept,
      typename User,
      bool access>
  struct entry_thunk<callback, User, access>
  {
    /** @brief The callback the engine calls. */
    static auto call(Args... args) noexcept -> Result
    {
      auto* const        user = std::get<sizeof...(Args) - 1>(std::forward_as_tuple(args...));
      auto&              run  = entry_run(*static_cast<User*>(user));
      engine_entry const entry{run};
      if constexpr(access)
      {
        flag_scope const serving{run.serving_access, true};
        return callback(args...);
      }
      else
      {
        return callback(args...);
      }
    }
  };

  /** @brief Adds @p callback as an engine hook of @p type over [@p begin, @p end], inside an
   * engine_entry. */
  template <auto callback, typename User>
  auto add_engine_hook(
      uc_hook&      hook,
      int           type,
      User&         user,
      std::uint64_t begin,
      std::uint64_t end) noexcept -> uc_err
  {
    return uc_hook_add(
        engine, &hook, type, reinterpret_cast<void*>(&entry_thunk<callback, User>::call), &user,
        begin, end);
  }

  /** @brief Adds on_block as the engine block hook over the whole space, outside any
   * engine_entry: the hook charges each block to the clock itself, so it has nothing to sync or
   * re-arm, and an entry at every block costs 5 % more host instructions on a busy loop. */
  auto add_block_hook(uc_hook& hook) noexcept -> uc_err
  {
    return uc_hook_add(
        engine, &hook, UC_HOOK_BLOCK_ICOUNT, reinterpret_cast<void*>(&on_block), this, 1, 0);
  }

  /** @brief Maps [@p base, @p base + @p size) as engine MMIO served by @p read and @p write,
   * each inside an engine_entry, serving_access set. */
  template <auto read, auto write, typename User>
  auto map_engine_mmio(std::uint64_t base, std::uint64_t size, User& user) noexcept -> uc_err
  {
    return uc_mmio_map_attrs(
        engine, base, size, &entry_thunk<read, User, true>::call, &user,
        &entry_thunk<write, User, true>::call, &user);
  }

  /** @brief Installs @p page and @p access as the engine bus filter, each inside an
   * engine_entry, serving_access set. */
  template <auto page, auto access> auto install_bus_filter() noexcept -> uc_err
  {
    auto* const on_page   = &entry_thunk<page, run_state, true>::call;
    auto* const on_access = &entry_thunk<access, run_state, true>::call;
    return uc_ctl_bus_filter(engine, on_page, on_access, this);
  }

  static void
      on_block(uc_struct* engine, std::uint64_t addr, std::uint32_t size, void* user) noexcept;
  static void
      on_step(uc_struct* engine, std::uint64_t addr, std::uint32_t size, void* user) noexcept;
  static void on_interrupt(uc_struct* engine, std::uint32_t intno, void* user) noexcept;
  /** @brief The exact pc hooks' memory hook: records exact_access. */
  static void on_exact_access(
      uc_struct*    engine,
      uc_mem_type   type,
      std::uint64_t addr,
      int           size,
      std::int64_t  value,
      void*         user) noexcept;
  static auto on_invalid_insn(uc_struct* engine, void* user) noexcept -> bool;
  static auto on_bad_access(
      uc_struct*    engine,
      uc_mem_type   type,
      std::uint64_t addr,
      int           size,
      std::int64_t  value,
      void*         user) noexcept -> bool;
  static void on_guest_store(
      void*        user,
      address      addr,
      std::uint8_t size,
      hook_kind    kind,
      std::int64_t value) noexcept;
  /** @brief Which tests the engine bus filter callbacks run besides the firewall: the window
   * test on a machine with a window, the window and view tests on one with a data-view window.
   * Each callback is also instantiated per TrustZone setting: without TrustZone it hands the
   * firewall `secure` false, as seen() does. */
  enum class bus_filter_kind : std::uint8_t
  {
    plain,
    windowed,
    viewed,
  };
  template <bus_filter_kind kind, bool trustzone>
  static auto on_bus_page(
      uc_struct*    engine,
      std::uint64_t page,
      std::uint64_t addr,
      uc_mem_attrs  attrs,
      uc_mem_type   type,
      void*         user) noexcept -> unsigned;
  /** @brief Reports a CPU access the bus filter reads as zero to the watches and the trace sinks:
   * a load with 0, which it stores in @p value, a store with its value, at the pc the engine
   * syncs for it while a watch or a mem trace sink exists. */
  [[gnu::cold, gnu::noinline]] static void report_read_zero(
      uc_struct*     engine,
      run_state&     run,
      std::uint64_t  addr,
      unsigned       size,
      uc_mem_type    type,
      std::uint64_t* value) noexcept;
  /** @brief Bus filter access callback, inlined into its entry thunk, which the engine calls for
   * every data access of a filtered page: out of line it costs 28 host instructions more per
   * filtered store. An access whose firewall call throws reads 0 or drops its store with no
   * report, and the run stops with the error after the instruction. */
  template <bus_filter_kind kind, bool trustzone>
  [[gnu::always_inline]] static inline auto on_bus_access(
      uc_struct*     engine,
      std::uint64_t  addr,
      unsigned       size,
      uc_mem_attrs   attrs,
      uc_mem_type    type,
      std::uint64_t* value,
      void*          user) noexcept -> int;

  /** @brief Installs the bus filter callbacks of @p kind for a machine with or without
   * TrustZone. */
  template <bool trustzone> auto install_bus_filter(bus_filter_kind kind) noexcept -> uc_err
  {
    using enum bus_filter_kind;
    switch(kind)
    {
      case viewed:
        return install_bus_filter<
            &on_bus_page<viewed, trustzone>, &on_bus_access<viewed, trustzone>>();
      case windowed:
        return install_bus_filter<
            &on_bus_page<windowed, trustzone>, &on_bus_access<windowed, trustzone>>();
      case plain:
        return install_bus_filter<
            &on_bus_page<plain, trustzone>, &on_bus_access<plain, trustzone>>();
    }
    return UC_ERR_ARG;
  }

  void clear_slice() noexcept;
  void set_exits(std::vector<address> list);
  void update_stepping(slice_request const& request);
  /**
   * @brief When the instruction at pc is an IT instruction or lies inside an IT block, arms an
   *        engine run of that instruction alone: the address after it joins the exit list, pc
   *        leaves it, and the deadline is one instruction away. Called while stepping only.
   * @return Whether it armed an IT step.
   */
  [[gnu::noinline]] auto arm_it_step(slice_request const& request) -> bool;
  void                   remove_step_hook() noexcept;
  [[nodiscard]] auto     next_deadline(slice_request const& request) const -> icount;
  /**
   * @brief Takes what a model, a handler or another thread asked of the slice: a stop, a reset, a
   *        slice end or the mail bit of machine::interrupt(). Returns at once, after plain atomic
   *        loads, when none is set.
   * @details The quiet test reads the mail bit relaxed and the stop request with acquire. The loop
   *        runs it at the top of every turn, idle turns included. The mail bit is the atomic the
   *        block hook and begin_engine_run read, so after an engine exit on the mail the test
   *        sees it. A stop request is published before the `fetch_or` of raise_stop(), which the
   *        next turn's clear_internal_stop() reads with acquire, so the test at the top of that
   *        turn sees the request at the latest. drain_stale_code() clears the bit on every turn for
   *        this pairing.
   */
  [[nodiscard, gnu::always_inline]] auto handle_requests() -> std::optional<slice_end>
  {
    if((stop_bits.load(std::memory_order_relaxed) & stop_mail) == 0
       and not has_requested.load(std::memory_order_acquire)
       and not reset_requested
       and not end_requested)
    {
      return std::nullopt;
    }
    return handle_requests_pending();
  }
  /** @brief The body of handle_requests() once a request or the mail bit is set. */
  [[nodiscard]] auto handle_requests_pending() -> std::optional<slice_end>;
  [[nodiscard]] auto dispatch_due(slice_request const& request) -> std::optional<slice_end>;
  /** @brief Counts an event dispatched now, a spin stop naming its owner once the count at this
   * instant reaches max_events_per_instant. */
  [[nodiscard]] auto count_instant(event const& due) -> std::optional<slice_end>;
  /** @brief Evaluates the request's stop_when as a handler: views work, state changes throw
   * machine_running. */
  [[nodiscard]] auto asks_stop(slice_request const& request) -> bool;
  [[nodiscard]] auto idle_jump(slice_request const& request) -> std::optional<slice_end>;
  /** @brief Makes clock::time() read until_time of an exact_idle_stop request inside the cycle
   *         the count ends. Only when @p allowed, and a reading already below until_time only
   *         moves up unless the count was @p fresh from a jump. */
  void               read_inside_cycle(slice_request const& request, bool allowed, bool fresh);
  [[nodiscard]] auto exit_list(slice_request const& request) const -> std::vector<address>;
  [[nodiscard]] auto bound_reached(slice_request const& request) -> std::optional<slice_end>;
  /** @brief Whether @p pc is until or an address of until_also. */
  [[nodiscard]] static auto at_until(slice_request const& request, address pc) -> bool;
  /** @brief Whether the until address the pc stands on must not stop the slice yet: leave_until
   * is set, nothing executed, and the address is not in arrive_at. */
  [[nodiscard]] auto leaving_until(slice_request const& request) const -> bool;
  /** @brief Whether the slice arrived at the until address it stands on by an exception entry or
   * a reset since the arrival baseline, or by the wake of a core asleep at the slice start, while
   * the goal executed nothing, so the address stops it although leave_until would step off it. */
  [[nodiscard]] auto arrived_at_until(slice_request const& request) const -> bool
  {
    return (counters.entries != entries_at_start or resets != resets_at_start or asleep_at_start)
       and leaving_until(request)
       and not arch->idle();
  }
  /** @brief The address stop of an arrival at until, arrived_at_until(). */
  [[gnu::cold, gnu::noinline]] auto arrival() const -> slice_end;
  /** @brief Arms the engine to execute the block at the until address the pc stands on without
   * stopping on it: that address is out of the exits and the deadline is one instruction away, so
   * the next block entry ends the engine run, a branch to itself included, and no later hit of
   * until is skipped. */
  void               step_off_until(slice_request const& request);
  [[nodiscard]] auto trap_after(uc_err err) -> std::optional<slice_end>;
  [[nodiscard]] auto engine_run() -> uc_err;
  /** @brief After an engine run that requested a precise exit: when the engine took it inside
   * the running block, takes back the block's instructions after the one it completed, none
   * while stepping, where every instruction is charged as it runs. When it took it after the
   * block's last instruction, at a branch target, the block ran whole: no refund, and coverage
   * records no cut. When it took none, a fault or a trap ended the run: coverage keeps its cut. */
  void take_precise_exit();
  void rethrow_failure();
  void notify_core_hold(bool held);
  [[nodiscard]] auto
      make_stop(stop_reason reason, std::string detail, std::optional<fault_info> fault) const
      -> stop;
  [[nodiscard]] auto stop_from(arch::trap_result const& result) const -> slice_end;
  [[nodiscard]] auto finish(slice_request const& request, slice_end end) -> slice_result;

  /** @brief Guards requested. A leaf: nothing is taken under it. */
  mutable std::mutex requested_mutex;
  /** @brief Whether requested holds a stop, read without the mutex on the engine's hot path. */
  std::atomic<bool> has_requested{};
  /** @brief Why the engine run in progress was stopped, set by the hook that stopped it. */
  engine_end end_cause = engine_end::exit;
  /** @brief Engine work counters, last so they do not split the block hook's fields. */
  run_counters counters{};
};

/** @brief Read access to a machine's run state for native tests and benches. */
struct machine_internals
{
  /** @brief The run state of @p target. */
  [[nodiscard]] static auto run(machine& target) noexcept -> machine::run_state&
  {
    return *target.run_;
  }

  /** @brief The spin detection state of @p target. */
  [[nodiscard]] static auto spin(machine& target) noexcept -> spin_state&
  {
    return target.run_->spin;
  }

  /** @brief The engine work counters of @p target. */
  [[nodiscard]] static auto counters(machine const& target) noexcept -> run_counters const&
  {
    return target.run_->counters;
  }

  /** @brief The exception entries and resets of @p target so far, the arrival counts of a goal
   * that starts now. Parked machine or its own thread only. */
  [[nodiscard]] static auto arrival_counts(machine const& target) noexcept -> core::arrival_counts
  {
    return {.entries = target.run_->counters.entries, .resets = target.run_->resets};
  }

  /** @brief Makes the next slice of @p target count arrivals at until from @p from, the counts
   * of the goal it serves, so an entry or a reset in an earlier slice of the goal still stops
   * it. */
  static void arrive_from(machine& target, core::arrival_counts from) noexcept
  {
    target.run_->arrival_from = from;
  }

  /** @brief Drops the arrival counts set for a slice of @p target that will not run. */
  static void drop_arrival(machine& target) noexcept
  {
    target.run_->arrival_from.reset();
  }

  /** @brief Engine callbacks of @p target on the stack, entered through engine_entry or
   * machine_services::engine_callback. */
  [[nodiscard]] static auto entry_depth(machine const& target) noexcept -> std::uint32_t
  {
    return target.run_->entry_depth;
  }

  /** @brief Sets the largest budget @p target arms at once, at least 1. */
  static void set_budget_cap(machine& target, std::int64_t cap) noexcept pre(cap > 0)
  {
    target.run_->budget_cap = cap;
  }

  /** @brief Makes every engine run of @p target use the live block hook when @p off. */
  static void set_budget_off(machine& target, bool off) noexcept
  {
    target.run_->budget_off = off;
  }

  /** @brief The engine of @p target. */
  [[nodiscard]] static auto engine(machine const& target) noexcept -> uc_struct*
  {
    return target.engine_.get();
  }

  /** @brief Bus attributes of the last CPU access to a peripheral window of @p target. */
  [[nodiscard]] static auto access(machine const& target) noexcept -> uc_mem_attrs
  {
    return target.run_->access;
  }

  /** @brief The services of @p target, whose debugger accesses are the arch module's and the
   * models' own, not a host view's. */
  [[nodiscard]] static auto services(machine& target) noexcept -> machine_services&
  {
    return target;
  }

  /** @brief The clock driver of @p target, which a test uses to hold the clock as a precise exit
   * does. */
  [[nodiscard]] static auto clock_driver(machine& target) noexcept -> core::clock_driver&
  {
    return target.clock_driver_;
  }

  /** @brief Instructions @p target executed since reset, exact after a retract, the count
   * dispatch_due drains events to. */
  [[nodiscard]] static auto exact_now(machine const& target) noexcept -> icount
  {
    return target.clock_driver_.exact_now();
  }

  /** @brief Virtual time of exact_now(). */
  [[nodiscard]] static auto exact_time(machine const& target) -> vtime
  {
    return target.clock_driver_.exact_time();
  }

  /** @brief Clears the mail bit of @p target. @return Whether it was set. */
  static auto take_mail(machine& target) noexcept -> bool
  {
    return target.run_->take_mail();
  }

  /** @brief Whether @p target holds a stop, reset or slice-end request the next slice takes. */
  [[nodiscard]] static auto request_pending(machine const& target) noexcept -> bool
  {
    auto const& run = *target.run_;
    return run.stop_requested() or run.reset_requested.has_value() or run.end_requested;
  }

  /** @brief The arch module of @p target. */
  [[nodiscard]] static auto arch(machine const& target) noexcept -> arch::arch const&
  {
    return *target.arch_;
  }

  /** @brief Takes a reference on the exact pc memory hook of @p target, between slices. */
  static void acquire_exact_pc(machine& target)
  {
    target.run_->acquire_exact_pc();
  }

  /** @brief Whether the exact pc memory hook of @p target is installed. */
  [[nodiscard]] static auto exact_pc_installed(machine const& target) noexcept -> bool
  {
    return target.run_->exact_pc.installed();
  }

  /** @brief The bus firewall a model of @p target installed, the chain of two or more, or
   * null. */
  [[nodiscard]] static auto firewall(machine const& target) noexcept -> periph::bus_firewall*
  {
    return target.run_->firewall;
  }

  /** @brief The bus firewall the peripheral window paths of @p target ask, or null. */
  [[nodiscard]] static auto peripheral_firewall(machine const& target) noexcept
      -> periph::bus_firewall*
  {
    return target.run_->peripheral_firewall;
  }

  /** @brief Whether @p target composes its firewalls through a chain. */
  [[nodiscard]] static auto chained(machine const& target) noexcept -> bool
  {
    return target.run_->chain.has_value();
  }

  /** @brief Engine page size in bytes, 0 until the memory filter is installed. */
  [[nodiscard]] static auto filter_page_bytes(machine const& target) noexcept -> std::uint32_t
  {
    return target.run_->filter_page_bytes;
  }
};

/**
 * @brief Throws unless the machine is stopped.
 * @throws machine_running while a slice runs, handlers included.
 */
void require_stopped(machine const& target);

/**
 * @brief Reads @p registers through one batch.
 * @return Values in the order of @p registers.
 * @throws emulation_error when the engine refuses the read.
 */
auto read_registers(uc_struct* engine, std::span<arch::cpu_register const> registers)
    -> std::vector<std::uint64_t>;

/**
 * @brief Writes @p values to @p registers through one batch.
 * @throws emulation_error when the engine refuses the write.
 */
void write_registers(
    uc_struct*                          engine,
    std::span<arch::cpu_register const> registers,
    std::vector<std::uint64_t>          values) pre(values.size() == registers.size());

/**
 * @brief Power-on core clock of a machine.
 * @throws config_error when neither the options nor the description give one.
 */
auto core_clock_hz(part_description const& description, machine_options const& options)
    -> std::uint64_t;
}
