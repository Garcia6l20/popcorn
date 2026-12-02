#pragma once

#include <popcorn/core/fwd.hpp>
#include <popcorn/core/services.hpp>
#include <popcorn/core/types.hpp>
#include <popcorn/export.hpp>

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <type_traits>

namespace popcorn::core
{
/** @brief Scalar the guest stores in memory: an integer or floating-point type of 1 to 8 bytes. */
template <typename T>
concept guest_scalar =
    (std::integral<T> or std::floating_point<T>) and (not std::same_as<T, bool>) and sizeof(T) <= 8;

/**
 * @brief Guest memory of a stopped machine, for test code and the Python facade. Every access goes
 * through the machine's bus as `initiator::debugger`, with the same semantics as
 * `machine_services::read` and its siblings: MMIO dispatch and watches see it, a model may treat a
 * debugger access as free of side effects. Bus errors are values.
 *
 * An access touching data no model serves throws model_error before any byte moves, whatever
 * machine_options::strict_peripherals says, and logs nothing: a register of a peripheral
 * without a model, named with its register, an offset of any peripheral no register covers,
 * with an empty register, and a machine_options::raz_wi range, named by the range with an empty
 * register. The arch module's and the models' own debugger accesses, through machine_services,
 * are not refused. Peripheral storage stays reachable without the bus, as the Python register
 * views' peek and poke do.
 *
 * A filtered view, `machine::mem(bool)`, makes each access a privileged DAP access of one
 * security state, DDI0553B.z B13.3.4 RWMRR. On a machine with TrustZone enabled the core's SAU
 * and IDAU attribute it first, `arch::debug_attrs`: a Non-secure access to a Secure or
 * Non-secure callable address fails with bus_error::denied, a Secure access to a Non-secure
 * address goes out Non-secure, and an exempt address keeps the requested state. The bus
 * firewalls then decide it as a CPU access with those attributes: a read they refuse reads 0, a
 * write they refuse is dropped, a bus_error verdict fails. A write to flash follows the rule of a
 * read there. No illegal access event is raised. Block accesses are split into the accesses of
 * `machine_services::read_block`, each attributed on its own. On a machine without TrustZone
 * the access keeps the requested security state and the bus firewalls models install decide it
 * as above. A filtered view sees a window as the CPU does: a closed window, or an address
 * outside its open extent, fails as unmapped, a floating window reads zero and drops stores, and
 * a window with loads or stores off refuses them. The unfiltered view reads and writes the
 * stored bytes of a window in every state. With no firewall installed and no window a filtered
 * view reads and writes as the unfiltered one.
 *
 * Valid while its machine lives. Every function throws machine_running while a slice runs,
 * except from a handler of that slice: handlers run while the core is paused at an instruction
 * boundary.
 */
class POPCORN_API memory_view
{
public:
  /**
   * @brief Creates the view of a machine, as `machine::mem()` does.
   * @param target Machine whose memory the view reads and writes.
   */
  explicit memory_view(machine& target) noexcept : machine_{&target}
  {}

  /**
   * @brief Creates a view whose accesses are filtered as DAP accesses of one security state,
   *        as `machine::mem(bool)` does. See the class.
   * @param target Machine whose memory the view reads and writes.
   * @param secure Whether the view requests Secure accesses.
   */
  memory_view(machine& target, bool secure) noexcept : machine_{&target}, secure_{secure}
  {}

  /** @brief Security state the view requests, empty for the unfiltered debugger view. */
  [[nodiscard]] auto security() const noexcept -> std::optional<bool>
  {
    return secure_;
  }

  /**
   * @brief Reads one naturally aligned access.
   * @param addr Guest address, aligned to @p size.
   * @param size Access size in bytes, 1, 2 or 4.
   * @return Value right-aligned to @p size, or why the bus refused the access.
   * @throws machine_running while a slice runs, outside its handlers.
   * @throws model_error for an access to data no model serves, see the class.
   */
  [[nodiscard]] auto read(address addr, std::uint8_t size) const
      -> std::expected<std::uint32_t, bus_error> pre(size == 1 or size == 2 or size == 4)
          pre(addr % size == 0);

  /**
   * @brief Writes one naturally aligned access.
   * @param addr Guest address, aligned to @p size.
   * @param size Access size in bytes, 1, 2 or 4.
   * @param value Value right-aligned to @p size.
   * @return Nothing, or why the bus refused the access.
   * @throws machine_running while a slice runs, outside its handlers.
   * @throws model_error for an access to data no model serves, see the class.
   */
  auto write(address addr, std::uint8_t size, std::uint32_t value) const
      -> std::expected<void, bus_error> pre(size == 1 or size == 2 or size == 4)
          pre(addr % size == 0) pre(fits_access(value, size));

  /**
   * @brief Reads a block of bytes, unaligned allowed, split as `machine_services::read_block`.
   * @param addr First guest address.
   * @param out Bytes read, in address order.
   * @return Nothing, or the failing access. The bytes of @p out before `at` are valid.
   * @throws machine_running while a slice runs, outside its handlers.
   * @throws model_error for an access to data no model serves, see the class.
   */
  auto read_block(address addr, std::span<std::byte> out) const
      -> std::expected<void, block_error> pre(fits_address_space(addr, out.size()));

  /**
   * @brief Writes a block of bytes, unaligned allowed, split as `machine_services::write_block`.
   * @param addr First guest address.
   * @param in Bytes to write, in address order.
   * @return Nothing, or the failing access. The bytes before `at` were written.
   * @throws machine_running while a slice runs, outside its handlers.
   * @throws model_error for an access to data no model serves, see the class.
   */
  auto write_block(address addr, std::span<std::byte const> in) const
      -> std::expected<void, block_error> pre(fits_address_space(addr, in.size()));

  /**
   * @brief Whether [@p addr, @p addr + @p size) lies inside one mapped memory region, RAM, flash,
   *        backup SRAM or a host-backed window, and not in a peripheral window. A window counts
   *        in every state, closed and floating included: a condition reads it through the
   *        unfiltered view, which sees the stored bytes. Regions are fixed at construction, so
   *        it holds for the machine's life and is safe while a slice runs.
   * @param addr First byte.
   * @param size Access size in bytes, 1 to 8.
   * @return True for plain memory, false for a peripheral window or an unmapped byte.
   */
  [[nodiscard]] auto is_plain_memory(address addr, std::uint8_t size) const noexcept
      -> bool pre(size >= 1 and size <= 8);

  /**
   * @brief Reads a little-endian scalar, as `m.mem.u32[addr]` does in Python.
   * @param addr First guest address, unaligned allowed.
   * @return The value, or the failing access.
   * @throws machine_running while a slice runs, outside its handlers.
   * @throws model_error for an access to data no model serves, see the class.
   */
  template <guest_scalar T>
  [[nodiscard]] auto load(address addr) const
      -> std::expected<T, block_error> pre(fits_address_space(addr, sizeof(T)))
  {
    std::array<std::byte, sizeof(T)> bytes{};
    return read_block(addr, bytes).transform([&bytes] {
      return from_little(std::bit_cast<T>(bytes));
    });
  }

  /**
   * @brief Writes a little-endian scalar.
   * @param addr First guest address, unaligned allowed.
   * @param value Value to write.
   * @return Nothing, or the failing access.
   * @throws machine_running while a slice runs, outside its handlers.
   * @throws model_error for an access to data no model serves, see the class.
   */
  template <guest_scalar T>
  auto store(address addr, T value) const
      -> std::expected<void, block_error> pre(fits_address_space(addr, sizeof(T)))
  {
    auto const bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(from_little(value));
    return write_block(addr, bytes);
  }

private:
  template <guest_scalar T> static constexpr auto from_little(T value) noexcept -> T
  {
    if constexpr(std::endian::native == std::endian::little or sizeof(T) == 1)
    {
      return value;
    }
    else if constexpr(std::integral<T>)
    {
      return std::byteswap(value);
    }
    else
    {
      using bits = std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>;
      return std::bit_cast<T>(std::byteswap(std::bit_cast<bits>(value)));
    }
  }

  [[nodiscard]] auto filtered() const noexcept -> bool;
  [[nodiscard]] auto filtered_attrs(address addr) const -> std::optional<bus_attrs>;
  [[nodiscard]] auto read_filtered(address addr, std::span<std::byte> out) const
      -> std::expected<void, block_error>;
  [[nodiscard]] auto write_filtered(address addr, std::span<std::byte const> in) const
      -> std::expected<void, block_error>;

  machine*            machine_;
  std::optional<bool> secure_;
};
}
