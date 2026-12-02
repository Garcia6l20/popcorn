#pragma once

#include <popcorn/periph/firewall.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace popcorn::core
{
/**
 * @brief The bus firewall of a machine whose models installed two or more, built at the second
 *        install. It asks its members in install order, which is description order with hidden
 *        models after and which a model configured through machine_options::models or a plugin
 *        can change.
 *
 *        check_peripheral() asks the members whose filters_peripherals() was true when they
 *        joined, check_memory() every member, and the first verdict that is not
 *        periph::bus_verdict::allow wins without asking the later ones. memory_page() asks every
 *        member and filters what any member filters, with the smallest fetch window among the
 *        members that set periph::page_verdict::fetch_each. allowed_extent() is the
 *        intersection of the members' extents. The chain holds its members by address, the
 *        machine's models own them.
 */
class firewall_chain final : public periph::bus_firewall
{
public:
  /** @brief Members a machine holds at most. */
  static constexpr std::size_t capacity = 4;

  /**
   * @brief Creates the chain with the firewall installed first.
   * @param first The first member.
   * @param peripherals What its filters_peripherals() answered when it was installed.
   */
  firewall_chain(periph::bus_firewall& first, bool peripherals);

  /**
   * @brief Appends @p member after the others.
   * @param member Firewall to append.
   * @return False when the chain holds capacity members already, and @p member is not added.
   */
  [[nodiscard]] auto add(periph::bus_firewall& member) -> bool;

  /** @brief The members, in install order. */
  [[nodiscard]] auto members() const noexcept -> std::span<periph::bus_firewall* const>;

  /**
   * @brief The member to ask about peripheral accesses: the one whose filters_peripherals() is
   *        true when exactly one is, the chain when two or more are, null when none is.
   */
  [[nodiscard]] auto peripheral_firewall() noexcept -> periph::bus_firewall*;

  [[nodiscard]] auto check_peripheral(std::size_t unit, bus_attrs attrs, arch::memory_op op)
      -> periph::bus_verdict override;
  [[nodiscard]] auto filters_peripherals() const -> bool override;
  [[nodiscard]] auto filters_memory() const -> bool override;
  [[nodiscard]] auto
      memory_page(address page, std::uint32_t size, address at, bus_attrs attrs, arch::memory_op op)
          -> periph::page_verdict override;
  [[nodiscard]] auto
      check_memory(address at, std::uint8_t size, bus_attrs attrs, arch::memory_op op)
          -> periph::bus_verdict override;
  [[nodiscard]] auto
      allowed_extent(address at, std::uint8_t size, bus_attrs attrs, arch::memory_op op)
          -> periph::memory_extent override;

private:
  std::array<periph::bus_firewall*, capacity> members_{};
  std::array<bool, capacity>                  peripherals_{};
  std::size_t                                 count_{};
  std::size_t                                 peripheral_count_{};
};
}
