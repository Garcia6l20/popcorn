#pragma once

#include <popcorn/core/types.hpp>
#include <popcorn/export.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace popcorn::core
{
/** @brief How a guest store to an open window is served. */
enum class window_store : std::uint8_t
{
  /** @brief The store writes the window's host bytes. */
  direct,
  /** @brief The store goes to the declaring model. */
  routed,
  /** @brief The store faults. */
  fault,
};

/** @brief What the guest sees at a window's range. */
enum class window_mode : std::uint8_t
{
  /** @brief No CPU, DMA or filtered debugger access reaches the host bytes. The unfiltered
   * debugger and `machine::mem()` still do. */
  closed,
  /** @brief CPU, DMA and filtered debugger accesses reach the host bytes as the state's access
   * bits and extent allow. */
  open,
  /** @brief The range reads as zero and ignores writes, as a `raz_wi` range does, for the CPU,
   * DMA and the filtered debugger. */
  floating,
};

/** @brief What a data load of a range of a window declared with `data_view` returns. */
enum class load_view : std::uint8_t
{
  /** @brief The stored bytes. */
  normal,
  /** @brief Zero, with no bus error and no model call. */
  zero,
  /** @brief The value the declaring model's `on_window_load` returns, or the stored bytes when it
   * returns none. */
  notify,
};

/** @brief Declaration of a window, the guest range a model backs with host memory. */
struct window_request
{
  /** @brief Name, unique among windows, regions and peripherals of the machine. */
  std::string name{};
  /** @brief First guest address, a multiple of the engine page size. */
  address start{};
  /** @brief Size in bytes, a non-zero multiple of the engine page size. */
  std::uint32_t size{};
  /** @brief How guest stores to the open window are served. */
  window_store store{window_store::direct};
  /** @brief Whether the guest may execute code from the window. */
  bool executable{};
  /** @brief Whether the owner refills the bytes, so a snapshot skips them and a restore and a
   * power cycle leave them as they are. */
  bool derived{};
  /** @brief Whether the bytes survive a power cycle, which sets every window neither `retain` nor
   * `derived` to its fill. Not with `derived`. */
  bool retain{};
  /** @brief Whether the window is in the Secure address space. */
  bool secure{};
  /** @brief Whether the window's data loads go through the engine bus filter. A model declares it
   * only when the device can be put in a mode that needs it: it turns the host bulk paths of the
   * whole machine off. */
  bool data_view{};
  /** @brief Byte every address holds at construction. Without it the window reads zero and costs
   * no resident memory until touched. */
  std::optional<std::uint8_t> fill{};
};

/** @brief What a model asks of a window at run time. */
struct window_state
{
  /** @brief What the guest sees. */
  window_mode mode{window_mode::closed};
  /** @brief Whether the guest may load, in an open window. */
  bool read{true};
  /** @brief Whether the guest may store, in an open window. */
  bool write{true};
  /** @brief Whether the guest may fetch, in an open window. */
  bool fetch{true};
  /** @brief Window offset of the reachable extent, a multiple of the engine page size. */
  std::uint32_t first{};
  /** @brief Bytes of the reachable extent, a multiple of the engine page size, all ones for the
   * rest of the window. */
  std::uint32_t size{~std::uint32_t{}};
};

/** @brief Read-only description of a declared window. */
struct window_info
{
  /** @brief Name. */
  std::string name{};
  /** @brief First guest address. */
  address start{};
  /** @brief Size in bytes. */
  std::uint32_t size{};
  /** @brief Whether the window is in the Secure address space, as declared. */
  bool secure{};
  /** @brief Peripheral whose model declared the window. */
  std::string controller{};
  /** @brief How guest stores to the open window are served. */
  window_store store{window_store::direct};
};

/**
 * @brief A guest range backed by host memory, owned by the machine and declared by one model while
 *        the machine builds its models. It lives as long as the machine. A snapshot holds the
 *        bytes of a window not declared `derived`, never its state or load views: a restore
 *        closes every window and sets every view to `normal` before the owner's
 *        `periph::model::load`, which reopens it and, for a `derived` window, refills it. A
 *        restore keeps the watched ranges. A reset of any kind keeps the state, the load views
 *        and the watched ranges, and the owner's `periph::model::reset` sets them, also from an
 *        in-run reset under core::reset_request_policy::reset_and_continue. The declaring model
 *        is not stateless, so that a restore calls its `load`.
 */
class POPCORN_API device_window
{
public:
  /** @brief Name given at declaration. */
  [[nodiscard]] virtual auto name() const noexcept -> std::string_view = 0;

  /** @brief Guest range of the window, valid for the machine's life. */
  [[nodiscard]] virtual auto range() const noexcept -> address_range const& = 0;

  /** @brief Host bytes behind the window, one per guest byte, valid for the machine's life. */
  [[nodiscard]] virtual auto bytes() noexcept -> std::span<std::byte> = 0;

  /**
   * @brief Sets what the guest sees at the window. A `floating` state ignores the access bits and
   *        state() returns it with `read` and `write` set and `fetch` clear. state() returns the
   *        request at once. The engine applies it at once, except when the call comes from the
   *        engine's own callback while the guest pc is inside the window: the engine then applies
   *        it at the next translated block and the slice ends there.
   * @param state New state.
   * @throws config_error keyed `windows[<name>].state` when `first` or `size` is not a multiple
   *         of the engine page size or the extent leaves the window.
   * @throws emulation_error when the engine refuses a protection change.
   * @throws model_error when called from `on_window_load`.
   * @throws machine_running when called from the host thread of a running machine.
   */
  virtual void set_state(window_state const& state) = 0;

  /** @brief Current state, normalized as set_state() documents. */
  [[nodiscard]] virtual auto state() const noexcept -> window_state const& = 0;

  /**
   * @brief Tells the machine the owner changed the bytes of [@p offset, @p offset + @p size) of
   *        bytes(). Translated code over an executable window is retired: between runs at once,
   *        during a run at the next block boundary. A window without the `executable` declaration
   *        returns at once.
   * @param offset First changed byte, a window offset.
   * @param size Changed bytes.
   * @throws config_error keyed `windows[<name>].wrote` when the range leaves the window.
   */
  virtual void wrote(std::uint32_t offset, std::uint32_t size) = 0;

  /**
   * @brief Reports every CPU, DMA and filtered debugger load that overlaps [@p offset,
   *        @p offset + @p size) to the declaring model's `on_memory_read`, once per load and
   *        before the load reads its bytes, so the model may change them in the call. Fetches,
   *        vector reads, exception stacking and unfiltered debugger reads are not reported, nor
   *        is a load while the window is closed or floating, nor one that crosses an edge of the
   *        window, nor one a data view answers, see set_load_view(). Callable once the machine
   *        attached its models. The hooks cover whole engine pages: each load starting on a
   *        watched page takes the engine's slow path, and each slow path load of the machine
   *        walks the hooks at about 1 ns each. A gate change, a reset and a restore keep the
   *        watch, so an owner whose watched ranges differ from the snapshot's drops the others in
   *        its `periph::model::load`.
   * @param offset First watched byte, a window offset.
   * @param size Watched bytes, at least 1.
   * @param on Whether the range is watched. Watching a range twice and unwatching a range never
   *        watched do nothing.
   * @throws config_error keyed `windows[<name>].watch_loads` when the range leaves the window or
   *         the machine has not attached its models yet.
   * @throws emulation_error when the engine refuses a hook.
   * @throws model_error when called from `on_window_load`.
   */
  virtual void watch_loads(std::uint32_t offset, std::uint32_t size, bool on) = 0;

  /**
   * @brief Sets what CPU, DMA and filtered debugger data loads of [@p offset, @p offset +
   *        @p size) return while the window is open for loads, until the next call over the
   *        range. A load that overlaps a `zero` or `notify` range takes that range's view, a
   *        load over two takes the lower one's. A CPU load not aligned to its size reaches the
   *        view as the two size-aligned loads that cover it, each taking its own view, so its
   *        bytes outside every range keep their stored value. Fetches, the unfiltered debugger and
   *        `machine::mem()` keep reading the stored bytes, so the range still executes its code.
   *        The machine's bus firewall judges a load first: a load it refuses returns the
   *        firewall's result and never reaches the view, as MPCWM1 sits before OTFDEC in RM0481
   *        Figure 1. A load the view answers is not reported to `on_memory_read`. Each change
   *        flushes the engine's TLB, and every load of an engine page that holds a `zero` or
   *        `notify` range takes the engine's slow path through the bus filter. The view applies
   *        at once, also to the rest of the translated block of the call.
   * @param offset First byte, a window offset.
   * @param size Bytes, at least 1.
   * @param view The view.
   * @throws config_error keyed `windows[<name>].load_view` when the window was declared without
   *         `data_view` or the range is empty or leaves the window.
   * @throws model_error when called from `on_window_load`.
   * @throws machine_running when called from the host thread of a running machine.
   */
  virtual void set_load_view(std::uint32_t offset, std::uint32_t size, load_view view) = 0;

protected:
  /** @brief Destroys the window, only through the machine. */
  ~device_window() = default;
};
}
