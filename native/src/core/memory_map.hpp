#pragma once

#include <popcorn/core/description.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/window.hpp>
#include <popcorn/export.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <vector>

struct uc_struct;

namespace popcorn::periph
{
class model;
}

namespace popcorn::core
{
/** @brief Frees a page-aligned host allocation, an aligned `operator new[]` block or an anonymous
 * mapping. */
struct POPCORN_API buffer_free
{
  /** @brief Bytes of the mapping, read when @ref mapped is set. */
  std::size_t size{};
  /** @brief Whether the allocation is an anonymous mapping, unmapped with `munmap`. */
  bool mapped{};

  /** @brief Frees @p bytes. */
  void operator()(std::byte* bytes) const noexcept;
};

/** @brief Page-aligned host bytes with the deleter that matches how they were allocated. */
using host_bytes = std::unique_ptr<std::byte[], buffer_free>;

/**
 * @brief Allocates @p size zero bytes that cost no resident memory until touched, as long as the
 *        kernel does not charge the whole size to a commit limit: under
 *        `vm.overcommit_memory=2` the mapping fails when the limit refuses the size.
 * @param size Bytes, a multiple of the host page size.
 * @return An anonymous private mapping, `MAP_NORESERVE`, page aligned.
 * @throws emulation_error when the mapping fails, naming @p size.
 */
[[nodiscard]] POPCORN_API auto allocate_lazy(std::size_t size) -> host_bytes;

/**
 * @brief Returns the pages of a lazily allocated range to the kernel, so they read zero again.
 * @param bytes Buffer from `allocate_lazy`. An eager buffer is left unchanged.
 * @param offset First byte of the range, a multiple of the host page size.
 * @param size Bytes of the range, a multiple of the host page size.
 * @throws emulation_error when the range leaves the buffer or the kernel refuses it.
 */
POPCORN_API void release(host_bytes const& bytes, std::size_t offset, std::size_t size);

/** @brief Guest address range through which a host buffer is mapped. */
struct buffer_window
{
  /** @brief Guest address of the window's first byte. */
  address start{};
  /** @brief Buffer offset of the window's first byte. */
  std::size_t offset{};
  /** @brief Bytes in the window. */
  std::size_t size{};
  /** @brief Whether guest stores may go through the window. */
  bool writable{};
  /** @brief Whether the window is mapped with `uc_mem_map_alias` onto the buffer's owner, sharing
   * its engine memory, so code translated through it is code of the owner's window. */
  bool alias{};

  /** @brief Whether the window has engine memory of its own, `uc_mem_map_ptr`. */
  [[nodiscard]] auto separate() const noexcept -> bool
  {
    return not alias;
  }
};

/** @brief Host memory behind one region and every alias of it. The region and each partial alias
 * are mapped with `uc_mem_map_ptr`, an alias over the whole region with `uc_mem_map_alias`. */
struct host_buffer
{
  /** @brief Bytes, aligned to 4096. */
  host_bytes bytes;
  /** @brief Size in bytes. */
  std::size_t size{};
  /** @brief Whether any mapping of the buffer has execute access. */
  bool executable{};
  /** @brief Every guest window mapping the buffer, the region's own and each alias's. */
  std::vector<buffer_window> mappings;
};

/** @brief Target of one bit-band alias access. */
struct bit_band_bit
{
  /** @brief Address of the target unit, aligned to the access size. */
  address unit{};
  /** @brief Index of the bit in the unit. */
  unsigned bit{};
};

/**
 * @brief Target of the alias access at @p addr of @p bytes bytes into the `bit_band` region
 *        @p band: alias word `w` maps bit `w % 8` of target byte `w / 8`, so the unit is that
 *        byte rounded down to the access size and the bit counts from the unit's first byte.
 * @param band A `bit_band` region, `physical` set.
 * @param addr Alias address inside @p band.
 * @param bytes Access size, 1, 2 or 4.
 */
constexpr auto bit_band_target(region_desc const& band, address addr, std::uint8_t bytes) noexcept
    -> bit_band_bit
{
  auto const offset = addr - band.start;
  auto const byte   = offset >> 5;
  auto const unit   = byte & ~address{bytes - 1u};
  return {
      .unit = *band.physical + unit,
      .bit  = static_cast<unsigned>((byte - unit) * 8 + ((offset >> 2) & 7))};
}

/** @brief What a guest load of a window address sees. */
enum class load_outcome : std::uint8_t
{
  /** @brief The stored bytes. */
  pass,
  /** @brief Nothing: the load faults as an unmapped access. */
  unmapped,
  /** @brief Zero. */
  zero,
  /** @brief What a data view of the window gives, the stored bytes when none covers the load. */
  view,
};

/** @brief What the core keeps of a window beside its region. */
struct window_gate
{
  /**
   * @brief Whether the open extent holds every byte of an access.
   * @param window_size Bytes in the window.
   * @param offset Window offset of the access.
   * @param size Access size in bytes.
   */
  [[nodiscard]] auto
      reaches(std::uint64_t window_size, std::uint64_t offset, std::uint64_t size) const noexcept
      -> bool
  {
    return reaches(state, window_size, offset, size);
  }

  /**
   * @brief Whether the open extent of @p view holds every byte of an access.
   * @param view Window state.
   * @param window_size Bytes in the window.
   * @param offset Window offset of the access.
   * @param size Access size in bytes.
   */
  [[nodiscard]] static auto reaches(
      window_state const& view,
      std::uint64_t       window_size,
      std::uint64_t       offset,
      std::uint64_t       size) noexcept -> bool
  {
    auto const limit =
        view.size == ~std::uint32_t{} ? window_size - view.first : std::uint64_t{view.size};
    return offset >= view.first and offset + size <= std::uint64_t{view.first} + limit;
  }

  /**
   * @brief The state the engine mapping serves an access by: the applied one while a change
   *        waits for the next block boundary, the requested one otherwise.
   */
  [[nodiscard]] auto engine_view() const noexcept -> window_state const&
  {
    return pending ? applied_state : state;
  }

  /** @brief How guest stores to the open window are served. */
  window_store store{window_store::direct};
  /** @brief Whether the owner refills the bytes. */
  bool derived{};
  /** @brief Whether the bytes survive a power cycle. */
  bool retain{};
  /** @brief Whether a data view other than `normal` covers part of the window. */
  bool viewed{};
  /** @brief The state the model last requested. */
  window_state state{};
  /** @brief The state waiting for the next block boundary, when a request came from the engine
   * with the pc inside the window. */
  std::optional<window_state> pending{};
  /** @brief What the engine mapping shows: the mode, the extent and the permission bits. */
  window_mode applied{window_mode::closed};
  /** @brief The state the engine mapping shows, which state returns to when an apply fails. */
  window_state applied_state{};
  /** @brief Window offset of the applied extent. */
  std::uint32_t applied_first{};
  /** @brief Bytes of the applied extent, 0 while nothing is reachable. */
  std::uint32_t applied_size{};
  /** @brief `UC_PROT_*` bits of the applied extent. */
  std::uint32_t applied_bits{};
};

/** @brief One description region as mapped in the engine. */
struct machine::mapped_region
{
  /** @brief Mapped regions of a machine ordered by start address, for find(). The engine refuses
   * overlapping maps, so the ranges are disjoint. */
  struct region_index
  {
    /** @brief One region and its first guest address. */
    struct entry
    {
      std::uint64_t  start;
      mapped_region* region;
    };
    /** @brief Entries sorted by start. */
    std::vector<entry> sorted{};
  };

  /** @brief Region of the machine's description. */
  region_desc const* desc{};
  /** @brief Buffer holding the bytes, shared with every alias of the same memory. */
  std::shared_ptr<host_buffer> buffer;
  /** @brief Offset of the region's first byte within the buffer. */
  std::size_t offset{};
  /** @brief Region desc outside the description, the scratch region's, which desc points to. */
  std::unique_ptr<region_desc const> owned{};
  /** @brief Model of the peripheral the description names as the region's controller, null
   * without one or when that peripheral has no model. Set once every model is attached. */
  periph::model* controller{};
  /** @brief The window state of a region a model declared, empty for a description region. */
  std::optional<window_gate> gate{};
  /** @brief Whether CPU, DMA and filtered debugger loads must ask the window state: set for a
   * window unless it is open for loads over its whole extent with no data view. */
  bool read_gated{};
  /** @brief Whether CPU, DMA and filtered debugger stores must ask the window state: set for a
   * window unless it is open, `direct` and writable over its whole extent. */
  bool write_gated{};
  /** @brief Guest range [read_lo, read_hi) a CPU, DMA or filtered debugger load reaches while the
   * window is open for loads with no data view, empty otherwise. */
  std::uint64_t read_lo{};
  /** @brief End of the range read_lo starts. */
  std::uint64_t read_hi{};
  /** @brief Guest range [write_lo, write_hi) a CPU, DMA or filtered debugger store writes
   * directly, empty unless the window is open, `direct` and writable. */
  std::uint64_t write_lo{};
  /** @brief End of the range write_lo starts. */
  std::uint64_t write_hi{};
  /** @brief Index over every region of the machine, set by build() on the first region only,
   * which find() reads. */
  std::shared_ptr<region_index const> index{};

  /**
   * @brief Allocates a host buffer per region without `physical`, maps every region in the
   *        engine, aliases onto their target's buffer, then the scratch region as RAM,
   *        read-write, not executable. An alias over the whole of its target is mapped with
   *        `uc_mem_map_alias`, after every other region, so it shares the target's engine
   *        memory. A `bit_band` region has no entry: run_state maps its window as MMIO.
   * @param engine Engine to map into.
   * @param description Description whose regions are mapped, which must outlive the result.
   * @param scratch `machine_options::scratch`.
   * @return One entry per region other than `bit_band`, in description order, then the scratch
   *         region.
   * @throws config_error naming a region that is not page aligned, or whose `physical` does not
   *         fall inside another region, a `bit_band` region without `physical` or with content,
   *         or key `scratch` when the scratch region is empty, not
   *         page aligned, overlaps a region or a peripheral, or shares a region's name.
   * @throws emulation_error when the engine refuses a mapping.
   */
  static auto build(
      uc_struct*                          engine,
      part_description const&             description,
      std::optional<address_range> const& scratch) -> std::vector<std::unique_ptr<mapped_region>>;

  /**
   * @brief Unmapped entry for the scratch region, its desc owned.
   * @param description Description the region must stay clear of.
   * @param scratch `machine_options::scratch`.
   * @param page Engine page size in bytes.
   * @throws config_error with key `scratch`, as build() documents.
   */
  static auto scratch_region(
      part_description const& description,
      address_range const&    scratch,
      std::uint32_t           page) -> std::unique_ptr<mapped_region>;

  /**
   * @brief Rebuilds the region index of @p memory, which find() reads, after a region was added or
   *        removed.
   * @param memory Every region of the machine.
   */
  static void reindex(std::span<std::unique_ptr<mapped_region> const> memory);

  /**
   * @brief Region holding every byte of an access.
   * @param memory Mapped regions.
   * @param addr First guest address.
   * @param size Bytes, at least 1.
   * @return The region, null when no single region holds them all.
   */
  static auto
      find(std::span<std::unique_ptr<mapped_region> const> memory, address addr, std::size_t size)
          -> mapped_region*;

  /**
   * @brief Recomputes the gate flags and the direct ranges from the window state and
   *        gate->viewed. Every write of either calls it.
   */
  void refresh_gates() noexcept pre(gate.has_value());

  /**
   * @brief What a CPU, DMA or filtered debugger load of a window address sees, by the window's
   *        requested state.
   * @param addr First guest address.
   * @param size Bytes, at least 1.
   */
  [[nodiscard, gnu::cold]] auto window_load(address addr, std::size_t size) const noexcept
      -> load_outcome pre(gate.has_value() and contains(addr, size));

  /**
   * @brief The value a guest load of the region returns, as a watch or a trace sink reports it,
   *        by the state the engine mapping serves.
   * @param addr First guest address.
   * @param size Bytes, 1 to 4.
   * @return The value, empty when the load faults as an unmapped access.
   */
  [[nodiscard]] auto guest_load(address addr, std::uint8_t size) const noexcept
      -> std::optional<std::uint32_t> pre(contains(addr, size));

  /**
   * @brief Whether a guest load of the region reads the stored bytes, by the state the engine
   *        mapping serves: a closed or floating window reads none.
   * @param addr First guest address.
   * @param size Bytes, 1 to 8.
   */
  [[nodiscard]] auto reads_stored_bytes(address addr, std::uint8_t size) const noexcept
      -> bool pre(contains(addr, size));

  /**
   * @brief Whether a guest store to the region completes in its bytes, so the engine's write
   *        hooks report it to a watch or a trace sink, by the state the engine mapping serves. A
   *        store the window refuses or cannot reach faults and is not reported. A routed store is
   *        reported by the machine once the owner took it.
   * @param addr First guest address.
   * @param size Bytes, 1 to 4.
   */
  [[nodiscard]] auto guest_store_runs(address addr, std::uint8_t size) const noexcept
      -> bool pre(contains(addr, size));

  /** @brief Whether the region holds every byte of [@p addr, @p addr + @p size). */
  [[nodiscard]] auto contains(address addr, std::size_t size) const noexcept -> bool;

  /** @brief Bytes left in the region from @p addr. */
  [[nodiscard]] auto remaining(address addr) const noexcept -> std::size_t pre(contains(addr, 1));

  /** @brief Host byte behind guest address @p addr. */
  [[nodiscard]] auto host(address addr) const noexcept -> std::byte* pre(contains(addr, 1));

  /**
   * @brief Removes translated code over bytes the host wrote, at every address the buffer is
   *        mapped, when the buffer is executable: at once between engine runs, at the next block
   *        boundary from inside one. Unicorn only sees guest stores.
   * @param run Run state of the machine owning the region.
   * @param addr First written guest address.
   * @param size Bytes written.
   * @throws emulation_error when the engine refuses an immediate removal.
   */
  void host_wrote(run_state& run, address addr, std::size_t size) const pre(contains(addr, size));

  /**
   * @brief Sets every byte of a window to its fill. A lazy buffer returns its pages to the
   *        kernel, so they cost no resident memory again. Translated code is left to the caller.
   * @throws emulation_error when the kernel refuses to take the pages back.
   */
  void clear_to_fill() const pre(gate.has_value());
};

/**
 * @brief Host buffer of a window: zero and lazily committed when @p region has no non-zero fill,
 *        filled at once otherwise.
 * @param region Region of the window, ram.
 * @throws emulation_error when the host refuses the memory.
 */
auto allocate_window(region_desc const& region) -> std::shared_ptr<host_buffer>;

/**
 * @brief Removes translated code over buffer bytes [@p first, @p last) at every window with
 *        engine memory of its own mapping them. An alias window shares its owner's.
 * @return The engine removal calls made, one per such window overlapping the range.
 * @throws emulation_error when the engine refuses the removal.
 */
auto remove_translated(
    uc_struct*         engine,
    host_buffer const& buffer,
    std::size_t        first,
    std::size_t        last) -> std::size_t;
}
