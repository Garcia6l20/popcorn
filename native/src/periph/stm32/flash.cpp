#include "ecc_nmi_mask.hpp"
#include "family_names.hpp"
#include "flash_rows.hpp"
#include "gtzc.hpp"
#include "hsi16_source.hpp"
#include "memory_alias.hpp"
#include "model_base.hpp"
#include "read_protection.hpp"
#include "temporal_isolation.hpp"
#include "voltage_range.hpp"

#include <popcorn/core/types.hpp>
#include <popcorn/periph/firewall.hpp>
#include <popcorn/periph/stm32/board.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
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

namespace popcorn::periph::stm32
{
namespace
{
constexpr std::uint32_t key1            = 0x4567'0123;
constexpr std::uint32_t key2            = 0xcdef'89ab;
constexpr std::uint32_t option_key1     = 0x0819'2a3b;
constexpr std::uint32_t option_key2     = 0x4c5d'6e7f;
constexpr std::uint32_t power_down_key1 = 0x0415'2637;
constexpr std::uint32_t power_down_key2 = 0xfafb'fcfd;
constexpr std::uint32_t buffer_words    = 32;
constexpr std::uint32_t otp_half_words  = 1024;
constexpr std::uint32_t operation_end   = 0;
constexpr std::uint32_t row_timeout     = 1;

enum class operation : std::uint8_t
{
  none,
  program,
  page_erase,
  bank_erase,
  mass_erase,
  otp_program,
};

struct held_store
{
  std::uint32_t addr{};
  std::uint8_t  size{};
  std::uint32_t value{};
  std::uint32_t control{};
  bool          dma{};
  std::uint8_t  attrs{};

  friend auto operator==(held_store const&, held_store const&) -> bool = default;
};

struct flash_state
{
  bool                                    first_key{};
  bool                                    locked_up{};
  bool                                    option_first_key{};
  bool                                    option_locked_up{};
  std::array<std::uint32_t, buffer_words> buffer{};
  std::uint32_t                           filled{};
  bool                                    burst{};
  std::uint32_t                           buffer_addr{};
  std::uint8_t                            running{};
  std::uint32_t                           target{};
  std::uint32_t                           length{};
  std::uint32_t                           generation{};
  std::vector<held_store>                 held{};
  std::uint64_t                           due_ps{};
  std::vector<std::uint32_t>              torn{};
  std::vector<std::uint32_t>              wrp{};
  std::vector<std::uint32_t>              wrp_active{};
  std::vector<std::uint32_t>              otp_programmed{};
  std::vector<std::uint32_t>              otp_bad{};
  std::uint32_t                           otp_lock{};

  friend auto operator==(flash_state const&, flash_state const&) -> bool = default;
};

constexpr std::uint8_t held_secure     = 1;
constexpr std::uint8_t held_privileged = 2;

struct secure_flash_state
{
  bool first_key{};
  bool locked_up{};
  bool buffer_secure{};
  bool running_secure{};

  friend auto operator==(secure_flash_state const&, secure_flash_state const&) -> bool = default;
};

struct trustzone_flash_state
{
  flash_state        flash{};
  secure_flash_state secure{};

  friend auto operator==(trustzone_flash_state const&, trustzone_flash_state const&)
      -> bool = default;
};

struct extension_flash_state
{
  bool          power_down_first_key{};
  bool          power_down_unlocked{};
  bool          row_open{};
  std::uint32_t row_base{};
  std::uint32_t row_last{};
  std::uint32_t row_done{};
  std::uint32_t fast_generation{};
  std::uint32_t banks_erased{};

  friend auto operator==(extension_flash_state const&, extension_flash_state const&)
      -> bool = default;
};

struct extended_flash_state
{
  flash_state           flash{};
  extension_flash_state extension{};

  friend auto operator==(extended_flash_state const&, extended_flash_state const&)
      -> bool = default;
};

enum class set_role : std::uint8_t
{
  lock,
  program,
  start,
  end,
  end_irq,
  busy,
  buffer_open,
  page_erase,
  page,
  bank_select,
  bank1_erase,
  bank2_erase,
  burst,
  sector_erase,
  sector,
  bank_erase,
  mass_erase,
  force_write,
  error_irq,
  operation_error,
  program_error,
  protection_error,
  alignment_error,
  size_error,
  sequence_error,
  strobe_error,
  inconsistency_error,
  protection_irq,
  sequence_irq,
  strobe_irq,
  inconsistency_irq,
  fast_program,
  miss_error,
  fast_error,
  read_error,
  read_irq,
};

constexpr std::array<named_field<set_role>, 36> u5_set_fields{
    {
     {set_role::lock, {"CR", "LOCK"}},
     {set_role::program, {"CR", "PG"}},
     {set_role::start, {"CR", "STRT"}},
     {set_role::end, {"SR", "EOP"}},
     {set_role::end_irq, {"CR", "EOPIE"}},
     {set_role::busy, {"SR", "BSY"}},
     {set_role::buffer_open, {"SR", "WDW"}},
     {set_role::page_erase, {"CR", "PER"}},
     {set_role::page, {"CR", "PNB"}},
     {set_role::bank_select, {"CR", "BKER"}},
     {set_role::bank1_erase, {"CR", "MER1"}},
     {set_role::bank2_erase, {"CR", "MER2"}},
     {set_role::burst, {"CR", "BWR"}},
     {set_role::sector_erase, {}},
     {set_role::sector, {}},
     {set_role::bank_erase, {}},
     {set_role::mass_erase, {}},
     {set_role::force_write, {}},
     {set_role::error_irq, {"CR", "ERRIE"}},
     {set_role::operation_error, {"SR", "OPERR"}},
     {set_role::program_error, {"SR", "PROGERR"}},
     {set_role::protection_error, {"SR", "WRPERR"}},
     {set_role::alignment_error, {"SR", "PGAERR"}},
     {set_role::size_error, {"SR", "SIZERR"}},
     {set_role::sequence_error, {"SR", "PGSERR"}},
     {set_role::strobe_error, {}},
     {set_role::inconsistency_error, {}},
     {set_role::protection_irq, {}},
     {set_role::sequence_irq, {}},
     {set_role::strobe_irq, {}},
     {set_role::inconsistency_irq, {}},
     {set_role::fast_program, {}},
     {set_role::miss_error, {}},
     {set_role::fast_error, {}},
     {set_role::read_error, {}},
     {set_role::read_irq, {}},
     }
};

constexpr std::array<named_field<set_role>, 36> h5_set_fields{
    {
     {set_role::lock, {"CR", "LOCK"}},
     {set_role::program, {"CR", "PG"}},
     {set_role::start, {"CR", "STRT"}},
     {set_role::end, {"SR", "EOP"}},
     {set_role::end_irq, {"CR", "EOPIE"}},
     {set_role::busy, {"SR", "BSY"}},
     {set_role::buffer_open, {"SR", "WBNE"}},
     {set_role::page_erase, {}},
     {set_role::page, {}},
     {set_role::bank_select, {"CR", "BKSEL"}},
     {set_role::bank1_erase, {}},
     {set_role::bank2_erase, {}},
     {set_role::burst, {}},
     {set_role::sector_erase, {"CR", "SER"}},
     {set_role::sector, {"CR", "SNB"}},
     {set_role::bank_erase, {"CR", "BER"}},
     {set_role::mass_erase, {"CR", "MER"}},
     {set_role::force_write, {"CR", "FW"}},
     {set_role::error_irq, {}},
     {set_role::operation_error, {}},
     {set_role::program_error, {}},
     {set_role::protection_error, {"SR", "WRPERR"}},
     {set_role::alignment_error, {}},
     {set_role::size_error, {}},
     {set_role::sequence_error, {"SR", "PGSERR"}},
     {set_role::strobe_error, {"SR", "STRBERR"}},
     {set_role::inconsistency_error, {"SR", "INCERR"}},
     {set_role::protection_irq, {"CR", "WRPERRIE"}},
     {set_role::sequence_irq, {"CR", "PGSERRIE"}},
     {set_role::strobe_irq, {"CR", "STRBERRIE"}},
     {set_role::inconsistency_irq, {"CR", "INCERRIE"}},
     {set_role::fast_program, {}},
     {set_role::miss_error, {}},
     {set_role::fast_error, {}},
     {set_role::read_error, {}},
     {set_role::read_irq, {}},
     }
};

enum class unit_role : std::uint8_t
{
  latency,
  programming_delay,
  low_power_read,
  ecc_detect,
  ecc_correct,
  ecc_bank,
  ecc_address,
  invert,
  hide_bank1,
  hide_bank2,
  hide_extension1,
  hide_extension2,
  option_lock,
  option_start,
  option_load,
  option_error,
  option_error_irq,
  option_swap,
  power_down,
  ecc_otp,
  ecc_data,
};

constexpr std::array<named_field<unit_role>, 21> u5_unit_fields{
    {
     {unit_role::latency, {"FLASH_ACR", "LATENCY"}},
     {unit_role::programming_delay, {}},
     {unit_role::low_power_read, {"FLASH_ACR", "LPM"}},
     {unit_role::ecc_detect, {"FLASH_ECCR", "ECCD"}},
     {unit_role::ecc_correct, {"FLASH_ECCR", "ECCC"}},
     {unit_role::ecc_bank, {"FLASH_ECCR", "BK_ECC"}},
     {unit_role::ecc_address, {"FLASH_ECCR", "ADDR_ECC"}},
     {unit_role::invert, {"FLASH_SECCR", "INV"}},
     {unit_role::hide_bank1, {"FLASH_SECHDPCR", "HDP1_ACCDIS"}},
     {unit_role::hide_bank2, {"FLASH_SECHDPCR", "HDP2_ACCDIS"}},
     {unit_role::hide_extension1, {}},
     {unit_role::hide_extension2, {}},
     {unit_role::option_lock, {"FLASH_NSCR", "OPTLOCK"}},
     {unit_role::option_start, {"FLASH_NSCR", "OPTSTRT"}},
     {unit_role::option_load, {"FLASH_NSCR", "OBL_LAUNCH"}},
     {unit_role::option_error, {"FLASH_NSSR", "OPTWERR"}},
     {unit_role::option_error_irq, {}},
     {unit_role::option_swap, {}},
     {unit_role::power_down, {}},
     {unit_role::ecc_otp, {}},
     {unit_role::ecc_data, {}},
     }
};

constexpr std::array<named_field<unit_role>, 21> h5_unit_fields{
    {
     {unit_role::latency, {"FLASH_ACR", "LATENCY"}},
     {unit_role::programming_delay, {"FLASH_ACR", "WRHIGHFREQ"}},
     {unit_role::low_power_read, {}},
     {unit_role::ecc_detect, {"FLASH_ECCDETR", "ECCD"}},
     {unit_role::ecc_correct, {"FLASH_ECCCORR", "ECCC"}},
     {unit_role::ecc_bank, {"FLASH_ECCDETR", "BK_ECC"}},
     {unit_role::ecc_address, {"FLASH_ECCDETR", "ADDR_ECC"}},
     {unit_role::invert, {"FLASH_SECCR", "INV"}},
     {unit_role::hide_bank1, {}},
     {unit_role::hide_bank2, {}},
     {unit_role::hide_extension1, {"FLASH_HDPEXTR", "HDP1_EXT"}},
     {unit_role::hide_extension2, {"FLASH_HDPEXTR", "HDP2_EXT"}},
     {unit_role::option_lock, {"FLASH_OPTCR", "OPTLOCK"}},
     {unit_role::option_start, {"FLASH_OPTCR", "OPTSTRT"}},
     {unit_role::option_load, {}},
     {unit_role::option_error, {"FLASH_NSSR", "OPTCHANGEERR"}},
     {unit_role::option_error_irq, {"FLASH_NSCR", "OPTCHANGEERRIE"}},
     {unit_role::option_swap, {"FLASH_OPTCR", "SWAP_BANK"}},
     {unit_role::power_down, {}},
     {unit_role::ecc_otp, {"FLASH_ECCDETR", "OTP_ECC"}},
     {unit_role::ecc_data, {"FLASH_ECCDR", "DATA_ECC"}},
     }
};

enum class privilege_role : std::uint8_t
{
  nonsecure,
  secure,
};

constexpr std::array<named_field<privilege_role>, 2> u5_privilege_fields{
    {
     {privilege_role::nonsecure, {"FLASH_PRIVCFGR", "NSPRIV"}},
     {privilege_role::secure, {"FLASH_PRIVCFGR", "SPRIV"}},
     }
};

constexpr std::array<set_role, 9> error_roles{
    set_role::program_error,       set_role::size_error,     set_role::alignment_error,
    set_role::protection_error,    set_role::sequence_error, set_role::strobe_error,
    set_role::inconsistency_error, set_role::miss_error,     set_role::fast_error,
};

/** @brief An error flag and the enable that raises the FLASH interrupt while it is set. */
struct error_enable
{
  /** @brief Error flag role. */
  set_role flag{};
  /** @brief Interrupt enable role. */
  set_role enable{};
};

/**
 * @brief Register a role names in @p table, found by role, empty when the family lacks it.
 * @param table Name table of one family.
 * @param role Role to find.
 */
template <typename Role>
consteval auto register_of(std::span<named_field<Role> const> table, Role role) -> std::string_view
{
  auto const found = std::ranges::find(table, role, &named_field<Role>::role);
  return found == table.end() ? std::string_view{} : found->name.reg;
}

/**
 * @brief Whether every named role of a register set table lives in its `CR` or its `SR`.
 * @param table Set role names of one family.
 */
consteval auto names_control_or_status(std::span<named_field<set_role> const> table) -> bool
{
  return std::ranges::all_of(table, [](named_field<set_role> const& entry) {
    return entry.name.reg.empty() or entry.name.reg == "CR" or entry.name.reg == "SR";
  });
}

constexpr std::size_t pages_per_block_register = 32;

/** @brief What decides whether a page lies in a closed HDP area. */
struct hide_inputs
{
  /** @brief Watermark option word of the page's bank. */
  std::uint32_t watermark{};
  /** @brief HDP option word of the page's bank. */
  std::uint32_t area{};
  /** @brief Access disable bit of the bank, set. */
  bool access_disabled{};
  /** @brief Extension of the bank's HDP area in pages. */
  std::uint32_t extension{};
  /** @brief Temporal isolation level HDPL. */
  std::uint8_t level{};
  /** @brief Page in its bank. */
  std::uint32_t page{};
  /** @brief Mask of a page number field. */
  std::uint32_t top{};
};

/**
 * @brief The memory filter of a flash's closed HDP sectors and privileged sectors on a machine
 *        without TrustZone, installed by the flash model. A load of a closed sector, or an
 *        unprivileged load of a privileged sector, reads zero, and such a fetch is a BusFault.
 *        A store reaches the flash model, which refuses it. Every other memory access and every
 *        peripheral access passes.
 */
class page_filter final : public bus_firewall
{
public:
  page_filter(
      secure_page_controller const&     pages,
      std::span<region_desc const>      regions,
      std::string_view                  controller,
      std::uint32_t                     sector,
      std::span<std::string_view const> skipped)
      : pages_{pages}, sector_{sector}
  {
    for(auto const& region : regions)
    {
      if(region.controller == controller and not std::ranges::contains(skipped, region.name))
      {
        windows_.push_back({.start = region.start, .size = region.size});
      }
    }
  }

  [[nodiscard]] auto check_peripheral(std::size_t, bus_attrs, arch::memory_op)
      -> bus_verdict override
  {
    return bus_verdict::allow;
  }

  [[nodiscard]] auto filters_peripherals() const -> bool override
  {
    return false;
  }

  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return true;
  }

  [[nodiscard]] auto
      memory_page(address page, std::uint32_t size, address at, bus_attrs attrs, arch::memory_op op)
          -> page_verdict override
  {
    if(window_at(at) == nullptr)
    {
      return {};
    }
    page_verdict verdict;
    auto const   step   = std::min(sector_, size);
    auto const   denied = refused(at, attrs);
    for(auto part = page; part - page < size; part += step)
    {
      auto const closed   = refused(part, attrs);
      verdict.filter_data = verdict.filter_data or closed;
      verdict.fetch_each  = verdict.fetch_each or closed != denied;
    }
    verdict.deny_fetch = denied;
    if(verdict.fetch_each and op == arch::memory_op::fetch)
    {
      verdict.fetch_window_shift = static_cast<std::uint8_t>(std::countr_zero(step));
    }
    return verdict;
  }

  [[nodiscard]] auto check_memory(address at, std::uint8_t, bus_attrs attrs, arch::memory_op op)
      -> bus_verdict override
  {
    if(op == arch::memory_op::write and attrs.by != initiator::debugger)
    {
      return bus_verdict::allow;
    }
    return refused(at, attrs) ? bus_verdict::read_zero_write_ignore : bus_verdict::allow;
  }

  [[nodiscard]] auto allowed_extent(address at, std::uint8_t, bus_attrs attrs, arch::memory_op op)
      -> memory_extent override
  {
    auto const* const found = window_at(at);
    if(found == nullptr)
    {
      return gap_extent(windows_, at);
    }
    auto const window_last = static_cast<address>(found->start + (found->size - 1u));
    if(op == arch::memory_op::write and attrs.by != initiator::debugger)
    {
      return {.first = found->start, .last = window_last};
    }
    auto const unit = std::uint64_t{at} - ((at - found->start) % sector_);
    return {
        .first = static_cast<address>(std::max<std::uint64_t>(found->start, unit)),
        .last  = static_cast<address>(std::min<std::uint64_t>(window_last, unit + sector_ - 1u))};
  }

private:
  struct window
  {
    address       start{};
    std::uint32_t size{};
  };

  [[nodiscard]] auto window_at(address at) const -> window const*
  {
    auto const found = std::ranges::find_if(
        windows_, [at](window const& w) { return at >= w.start and at - w.start < w.size; });
    return found != windows_.end() ? &*found : nullptr;
  }

  [[nodiscard]] auto refused(address at, bus_attrs attrs) const -> bool
  {
    if(window_at(at) == nullptr)
    {
      return false;
    }
    auto const rule = pages_.page_rule(at).value_or(page_policy{});
    return rule.hidden or (rule.privileged and not attrs.privileged);
  }

  secure_page_controller const& pages_;
  std::uint32_t                 sector_;
  std::vector<window>           windows_;
};

/**
 * @brief The read protection of the STM32L4 FLASH interface, installed by its model, RM0351
 *        3.5.1, Table 15 and 3.5.2. At level 1 a DAP access, a filtered debugger access, to the
 *        flash main memory, the OTP area or a read protected region such as SRAM2 is a bus
 *        error. At level 2 the debug port is off and every DAP access is a bus error. A CPU,
 *        DMA or DAP load of a PCROP area reads 0 and calls the read protection hook, a DAP
 *        store to it is dropped, a fetch from it runs. CPU and DMA stores reach the FLASH
 *        model, unfiltered debugger accesses pass. An access through a memory alias, the main
 *        flash at 0 of RM0351 2.6.1, follows the rules of the address it reaches, inferred.
 */
class read_protection_filter final : public bus_firewall
{
public:
  read_protection_filter(
      std::vector<memory_extent>                     windows,
      std::vector<memory_alias>                      aliases,
      std::vector<memory_extent> const&              pcrop,
      std::move_only_function<std::uint32_t() const> level,
      std::move_only_function<void()>                read_protected)
      : windows_{std::move(windows)}, aliases_{std::move(aliases)}, pcrop_{pcrop},
        level_{std::move(level)}, read_protected_{std::move(read_protected)}
  {}

  [[nodiscard]] auto check_peripheral(std::size_t, bus_attrs attrs, arch::memory_op)
      -> bus_verdict override
  {
    return dap(attrs) and level_() == 2 ? bus_verdict::bus_error : bus_verdict::allow;
  }

  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return true;
  }

  [[nodiscard]] auto
      memory_page(address page, std::uint32_t size, address, bus_attrs, arch::memory_op)
          -> page_verdict override
  {
    auto const first = physical_of(aliases_, page);
    return {.filter_data = std::ranges::any_of(pcrop_, [&](memory_extent const& area) {
              return area.first < std::uint64_t{first} + size and area.last >= first;
            })};
  }

  [[nodiscard]] auto check_memory(address seen, std::uint8_t, bus_attrs attrs, arch::memory_op op)
      -> bus_verdict override
  {
    auto const at = physical_of(aliases_, seen);
    if(not dap(attrs))
    {
      return op == arch::memory_op::read ? pcrop_read(at) : bus_verdict::allow;
    }
    auto const level = level_();
    auto const locked =
        level == 2
        or (level == 1 and std::ranges::any_of(windows_, [at](memory_extent const& window) {
              return at >= window.first and at <= window.last;
            }));
    if(locked)
    {
      return bus_verdict::bus_error;
    }
    if(op == arch::memory_op::write)
    {
      return in_pcrop(at) ? bus_verdict::read_zero_write_ignore : bus_verdict::allow;
    }
    return pcrop_read(at);
  }

  [[nodiscard]] auto
      allowed_extent(address seen, std::uint8_t size, bus_attrs attrs, arch::memory_op op)
          -> memory_extent override
  {
    if(dap(attrs))
    {
      return {.first = seen, .last = static_cast<address>(seen + (size - 1u))};
    }
    memory_extent extent{.first = 0, .last = ~address{}};
    if(op == arch::memory_op::write)
    {
      return extent;
    }
    auto const at = physical_of(aliases_, seen);
    for(auto const& area : pcrop_)
    {
      extent = outside(extent, at, area);
    }
    return seen_extent(aliases_, seen, extent);
  }

private:
  [[nodiscard]] static auto dap(bus_attrs attrs) -> bool
  {
    return attrs.by == initiator::debugger and attrs.filtered;
  }

  [[nodiscard]] auto in_pcrop(address at) const -> bool
  {
    return std::ranges::any_of(
        pcrop_, [at](memory_extent const& area) { return at >= area.first and at <= area.last; });
  }

  [[nodiscard]] auto pcrop_read(address at) -> bus_verdict
  {
    if(not in_pcrop(at))
    {
      return bus_verdict::allow;
    }
    read_protected_();
    return bus_verdict::read_zero_write_ignore;
  }

  std::vector<memory_extent>                     windows_;
  std::vector<memory_alias>                      aliases_;
  std::vector<memory_extent> const&              pcrop_;
  std::move_only_function<std::uint32_t() const> level_;
  std::move_only_function<void()>                read_protected_;
};

void drive(irq_line& line, bool level)
{
  if(level)
  {
    line.raise();
  }
  else
  {
    line.lower();
  }
}

auto all_of_byte(std::span<std::byte const> bytes, std::byte value) -> bool
{
  return std::ranges::all_of(bytes, [value](std::byte b) { return b == value; });
}

auto physical(region_desc const& region, address addr) -> std::uint32_t
{
  return region.physical ? static_cast<std::uint32_t>(*region.physical + (addr - region.start))
                         : static_cast<std::uint32_t>(addr);
}

struct bank_geometry
{
  std::uint32_t base{};
  std::uint32_t size{};
};

/** @brief Encoded option registers, in the order of the traits' option_registers, and the
 *         programmed words of @p W wrp_registers. */
template <std::size_t N, std::size_t W = 0> struct option_words
{
  /** @brief One word per option register. */
  std::array<std::uint32_t, N> words{};
  /** @brief Programmed and loaded word of each wrp_registers entry, when @p W is not 0. */
  std::array<std::uint32_t, W> wrp{};
  /** @brief Boot address the option bytes select. */
  address boot{};
  /** @brief Bank 1 and bank 2 addresses swapped. */
  bool swapped{};
};

/** @brief A write protection register firmware programs and the register that reads it back. */
struct wrp_names
{
  /** @brief Register OPTSTRT programs from. */
  std::string_view program;
  /** @brief Register that reads the loaded protection. */
  std::string_view active;
};

constexpr std::uint32_t wrp_unlock = 1u << 31;

constexpr std::uint32_t optr_production        = 0x1fef'f8aa;
constexpr std::uint32_t optr_tzen              = 1u << 31;
constexpr std::uint32_t optr_dualbank          = 1u << 21;
constexpr std::uint32_t optr_swap_bank         = 1u << 20;
constexpr std::uint32_t nsbootadd1_production  = 0x0bf9'007f;
constexpr std::uint32_t secure_boot_default    = 0x0c00'0000;
constexpr std::uint32_t nonsecure_boot_default = 0x0800'0000;
constexpr std::uint32_t boot_granule           = 128;
constexpr std::uint32_t nsboot_reserved        = 0x7f;
constexpr std::uint32_t secboot_reserved       = 0x7c;
constexpr std::uint32_t secwm_r1_reserved      = 0xff00'ff00;
constexpr std::uint32_t secwm_r2_reserved      = 0x7f00'7f00;
constexpr std::uint32_t hdp_enable             = 1u << 31;

constexpr std::uint64_t mhz = 1'000'000;

constexpr std::array<std::array<std::uint64_t, 5>, 4> normal_read_max_mhz{
    {
     {32, 64, 96, 128, 160},
     {30, 60, 90, 110, 0},
     {24, 48, 55, 0, 0},
     {12, 25, 0, 0, 0},
     }
};

constexpr std::array<std::uint64_t, 3> low_power_range4_max_mhz{8, 16, 25};

auto first_wait_states(std::span<std::uint64_t const> max_mhz, std::uint64_t hclk)
    -> std::optional<std::uint32_t>
{
  for(std::uint32_t ws = 0; ws < max_mhz.size() and max_mhz[ws] != 0; ++ws)
  {
    if(hclk <= max_mhz[ws] * mhz)
    {
      return ws;
    }
  }
  return std::nullopt;
}

/**
 * @brief Wait states RM0456 7.3.3 asks for, Table 54 with LPM clear, Table 55 with LPM set.
 * @param hclk HCLK in Hz.
 * @param range Voltage range, 1 to 4.
 * @param low_power FLASH_ACR.LPM.
 * @return The least LATENCY, empty when HCLK is above the maximum of the range.
 */
auto required_wait_states(std::uint64_t hclk, std::uint32_t range, bool low_power)
    -> std::optional<std::uint32_t>
{
  if(low_power and range == 4)
  {
    return first_wait_states(low_power_range4_max_mhz, hclk);
  }
  auto const normal = first_wait_states(normal_read_max_mhz[range - 1], hclk);
  if(not low_power or not normal)
  {
    return normal;
  }
  auto const tens   = (hclk + 10 * mhz - 1) / (10 * mhz);
  auto const needed = static_cast<std::uint32_t>(tens > 0 ? tens - 1 : 0);
  return std::max(*normal, needed);
}

/** @brief Registers of one FLASH register set. */
struct set_names
{
  /** @brief Key register. */
  std::string_view key;
  /** @brief Control register, the `CR` of the set roles. */
  std::string_view control;
  /** @brief Status register, the `SR` of the set roles. */
  std::string_view status;
  /** @brief Register whose bits clear the status flags through the description's cross rules,
   * empty when the status register clears by writing 1. */
  std::string_view clear{};
};

/** @brief Erase a control register word asks for, before any range check. */
struct erase_command
{
  /** @brief Page, bank or mass erase. */
  operation op{};
  /** @brief Bank of a page or bank erase. */
  std::uint32_t bank{};
  /** @brief Page in its bank of a page erase. */
  std::uint32_t page{};
};

/** @brief How a family programs its OTP area. */
enum class otp_program : std::uint8_t
{
  none,
  once,
  half_word
};

/** @brief STM32U5 FLASH traits, RM0456 section 7, each capability tied to its roles. */
struct u5_flash
{
  /** @brief A quad-word of the OTP area programs once, RM0456 7.3.7 and Table 71. */
  static constexpr otp_program otp_kind = otp_program::once;
  /** @brief The OTP area, RM0456 7.3.1 Table 51. */
  static constexpr memory_extent otp_area{.first = 0x0bfa'0000, .last = 0x0bfa'01ff};
  /** @brief The OTP region the stores route to the OTP rules, one description page. */
  static constexpr memory_extent otp_window{.first = 0x0bfa'0000, .last = 0x0bfa'03ff};
  /** @brief Regions that hold the OTP area, outside the page geometry of the flash. */
  static constexpr std::array<std::string_view, 2> otp_regions{"OTP_NS", "OTP_S"};
  /** @brief A Secure store to the OTP area raises the FLASHIE event, RM0456 Table 71. */
  static constexpr bool otp_secure_event = true;
  /** @brief BWR collects a burst of 8 quad-words, RM0456 7.3.7. */
  static constexpr bool burst_write = true;
  /** @brief FW forces a partly filled write buffer out. */
  static constexpr bool force_write = false;
  /** @brief PER, PNB, MER1 and MER2 select the erase, RM0456 7.3.6. */
  static constexpr bool erase_by_page = true;
  /** @brief OPERR with ERRIE summarizes every error, RM0456 7.3.9. */
  static constexpr bool summary_error = true;
  /** @brief OBL_LAUNCH requests an option byte loader reset, RM0456 7.4.2. */
  static constexpr bool option_load = true;
  /** @brief Each error flag has its own interrupt enable. */
  static constexpr bool per_error_irq = false;
  /** @brief EOP sets at the end of every operation, EOPIE clear too. */
  static constexpr bool end_flag_always = false;
  /** @brief PG or STRT keeps HSI16 on through the RCC model, RM0456 7.3.1. */
  static constexpr bool holds_hsi16 = true;
  /** @brief The option key sequence needs FLASH_NSCR.LOCK clear, RM0456 7.4.2. */
  static constexpr bool option_key_needs_unlock = true;
  /** @brief A completed OPTSTRT loads the programmed protection at once. */
  static constexpr bool option_reload_on_start = false;
  /** @brief No option byte area in memory holds the wrp_registers words. */
  static constexpr std::array<std::uint32_t, 0> option_area{};
  /** @brief No RDP debug lock and no regression erase. */
  static constexpr bool read_protection = false;
  /** @brief Two banks on every flash size. */
  static constexpr std::uint32_t single_bank_max = 0;
  /** @brief No DUALBANK option bit. */
  static constexpr std::uint32_t dual_bank_bit = 0;
  /** @brief The Secure hide protection area lies in a Secure watermark area, RM0456 7.5.3, so
   *         only a TrustZone machine closes it. */
  static constexpr bool hide_without_trustzone = false;
  /** @brief FLASH_PRIVyBBRx gates unprivileged accesses with TZEN = 0 too, RM0456 3.6.3, Table 73
   *         note 1, Table 74 note 1 and Table 77. */
  static constexpr bool privilege_without_trustzone = true;
  /** @brief Clearing ECCD also clears the address and bank it recorded. */
  static constexpr bool ecc_record_clears = false;
  /** @brief A program over a line that reads all zeros sets PROGERR, RM0456 7.3.9. */
  static constexpr bool zeroed_line_refused = true;
  /** @brief No fast programming row. */
  static constexpr std::uint32_t row_bytes = 0;
  /** @brief No fast programming row. */
  static constexpr std::chrono::nanoseconds row_program{};
  /** @brief Control field the out-of-range page warning names. */
  static constexpr std::string_view page_field = "PNB";
  /** @brief Register of the option key sequence, RM0456 7.9.4. */
  static constexpr std::string_view option_key_register = "FLASH_OPTKEYR";
  /** @brief No power-down key register. */
  static constexpr std::string_view power_down_key_register{};
  /** @brief No clock rule at OBL_LAUNCH. */
  static constexpr std::string_view option_load_clock{};
  /** @brief No clock rule at OBL_LAUNCH. */
  static constexpr std::uint64_t option_load_clock_max = 0;
  /** @brief Datasheet times of an empty flash_options field. */
  static constexpr flash_timing timing = u5_flash_timing;
  /** @brief Error flags with their own interrupt enable. */
  static constexpr std::span<error_enable const> error_enables{};
  /** @brief Bytes of one program, a quad-word, RM0456 7.3.7. */
  static constexpr std::uint32_t program_bytes = 16;
  /** @brief Bytes of the write buffer, a burst of 8 quad-words. */
  static constexpr std::uint32_t buffer_bytes = 8 * program_bytes;
  /** @brief Bytes of an erase page, RM0456 7.3.6. */
  static constexpr std::uint32_t page_bytes = 8 * 1024;
  /** @brief Section the latency warnings cite. */
  static constexpr std::string_view latency_section = "RM0456 7.3.3";
  /** @brief Register sets, the Non-secure one first, then the Secure one. */
  static constexpr std::array<set_names, 2> set_registers{
      {
       {"FLASH_NSKEYR", "FLASH_NSCR", "FLASH_NSSR"},
       {"FLASH_SECKEYR", "FLASH_SECCR", "FLASH_SECSR"},
       }
  };
  /** @brief Role names of each register set. */
  static constexpr std::span<named_field<set_role> const> set_fields = u5_set_fields;
  /** @brief Role names of the fields outside the register sets. */
  static constexpr std::span<named_field<unit_role> const> unit_fields = u5_unit_fields;
  /** @brief Role names of the TrustZone privilege fields. */
  static constexpr std::span<named_field<privilege_role> const> privilege_fields =
      u5_privilege_fields;
  /** @brief Option registers loaded from flash_options::option_bytes, in option_words order. */
  static constexpr std::array<std::string_view, 8> option_registers{
      "FLASH_OPTR",     "FLASH_NSBOOTADD0R", "FLASH_NSBOOTADD1R", "FLASH_SECBOOTADD0R",
      "FLASH_SECWM1R1", "FLASH_SECWM1R2",    "FLASH_SECWM2R1",    "FLASH_SECWM2R2",
  };
  /** @brief Option registers that read zero and ignore writes with TZEN = 0, RM0456 7.5.1. */
  static constexpr std::array<std::string_view, 5> secure_option_registers{
      "FLASH_SECBOOTADD0R", "FLASH_SECWM1R1", "FLASH_SECWM1R2", "FLASH_SECWM2R1", "FLASH_SECWM2R2",
  };
  /** @brief Registers firmware writes for OPTSTRT besides option_registers. */
  static constexpr std::array<std::string_view, 0> option_staging_registers{};
  /** @brief No OTP block lock registers. */
  static constexpr std::array<std::string_view, 0> otp_lock_registers{};
  /** @brief Write protection registers, bank 1 area A and B, then bank 2. */
  static constexpr std::array<wrp_names, 4> wrp_registers{
      {
       {"FLASH_WRP1AR", "FLASH_WRP1AR"},
       {"FLASH_WRP1BR", "FLASH_WRP1BR"},
       {"FLASH_WRP2AR", "FLASH_WRP2AR"},
       {"FLASH_WRP2BR", "FLASH_WRP2BR"},
       }
  };
  /** @brief Registers the dropped-option warning names as the ones OPTSTRT programs. */
  static constexpr std::string_view wrp_text = "FLASH_WRPxyR";
  /** @brief Block-based security registers of bank 1, then bank 2, RM0456 7.9.30. */
  static constexpr std::array<std::string_view, 16> secure_block_registers{
      "FLASH_SEC1BBR1", "FLASH_SEC1BBR2", "FLASH_SEC1BBR3", "FLASH_SEC1BBR4",
      "FLASH_SEC1BBR5", "FLASH_SEC1BBR6", "FLASH_SEC1BBR7", "FLASH_SEC1BBR8",
      "FLASH_SEC2BBR1", "FLASH_SEC2BBR2", "FLASH_SEC2BBR3", "FLASH_SEC2BBR4",
      "FLASH_SEC2BBR5", "FLASH_SEC2BBR6", "FLASH_SEC2BBR7", "FLASH_SEC2BBR8",
  };
  /** @brief Block-based privilege registers of bank 1, then bank 2, RM0456 7.9.32. */
  static constexpr std::array<std::string_view, 16> privileged_block_registers{
      "FLASH_PRIV1BBR1", "FLASH_PRIV1BBR2", "FLASH_PRIV1BBR3", "FLASH_PRIV1BBR4",
      "FLASH_PRIV1BBR5", "FLASH_PRIV1BBR6", "FLASH_PRIV1BBR7", "FLASH_PRIV1BBR8",
      "FLASH_PRIV2BBR1", "FLASH_PRIV2BBR2", "FLASH_PRIV2BBR3", "FLASH_PRIV2BBR4",
      "FLASH_PRIV2BBR5", "FLASH_PRIV2BBR6", "FLASH_PRIV2BBR7", "FLASH_PRIV2BBR8",
  };
  /** @brief Block registers of one bank, 32 pages each. */
  static constexpr std::size_t block_registers_per_bank = 8;
  /** @brief Index in option_registers of the watermark word of bank 1 and bank 2. */
  static constexpr std::array<std::size_t, 2> watermark_words{4, 6};
  /** @brief Index in option_registers of the HDP word of bank 1 and bank 2. */
  static constexpr std::array<std::size_t, 2> hide_words{5, 7};

  /**
   * @brief Whether a page lies in the closed HDP area of its bank, RM0456 7.5.3: HDPxEN and
   *        HDPx_ACCDIS set, from SECWMx_PSTRT to HDPx_PEND.
   * @param in Option words, bits and page of the bank.
   */
  [[nodiscard]] static constexpr auto hidden(hide_inputs const& in) -> bool
  {
    auto const start = in.watermark & in.top;
    return (in.area & hdp_enable) != 0
       and in.access_disabled
       and start <= in.page
       and in.page <= (in.area >> 16 & in.top);
  }

  /**
   * @brief Highest page number of a SECWM, HDP or WRP field, RM0456 7.9.17.
   * @param variant Field widths of the part.
   */
  [[nodiscard]] static constexpr auto watermark_top(flash_variant variant) -> std::uint32_t
  {
    return (1u << variant.watermark_bits) - 1;
  }

  /**
   * @brief Bits of an option register a firmware write is compared on, the fields of the part.
   * @param name Register name.
   * @param variant Field widths of the part.
   */
  [[nodiscard]] static auto option_mask(std::string_view name, flash_variant variant)
      -> std::uint32_t
  {
    auto const top = watermark_top(variant);
    if(name == "FLASH_SECWM1R1" or name == "FLASH_SECWM2R1")
    {
      return top | top << 16;
    }
    if(name == "FLASH_SECWM1R2" or name == "FLASH_SECWM2R2")
    {
      return hdp_enable | top << 16;
    }
    if(name == "FLASH_NSBOOTADD0R" or name == "FLASH_NSBOOTADD1R")
    {
      return ~nsboot_reserved;
    }
    if(name == "FLASH_SECBOOTADD0R")
    {
      return ~secboot_reserved;
    }
    return ~0u;
  }

  /**
   * @brief Production value of a write protection register: PSTRT at the field maximum, PEND 0.
   * @param variant Field widths of the part.
   */
  [[nodiscard]] static auto wrp_production(flash_variant variant, std::size_t) -> std::uint32_t
  {
    return ~(watermark_top(variant) << 16);
  }

  /**
   * @brief A written write protection word as the register stores it, other bits read 1.
   * @param word Written word.
   * @param variant Field widths of the part.
   */
  [[nodiscard]] static auto wrp_normal(std::uint32_t word, flash_variant variant, std::size_t)
      -> std::uint32_t
  {
    auto const top    = watermark_top(variant);
    auto const fields = wrp_unlock | top << 16 | top;
    return (word & fields) | ~fields;
  }

  /**
   * @brief Whether OPTSTRT refuses a change: a programmed word with UNLOCK 0 cannot change.
   * @param programmed Programmed word.
   * @param requested Requested word.
   */
  [[nodiscard]] static constexpr auto wrp_refused(std::uint32_t programmed, std::uint32_t requested)
      -> bool
  {
    return requested != programmed and (programmed & wrp_unlock) == 0;
  }

  /**
   * @brief Whether the loaded protection covers a page: PSTRT <= page <= PEND of area A or B.
   * @param words Loaded words, wrp_registers order.
   * @param bank Bank of the page, 0 or 1, following SWAP_BANK.
   * @param page Page in its bank.
   * @param variant Field widths of the part.
   */
  [[nodiscard]] static auto wrp_covers(
      std::span<std::uint32_t const> words,
      std::uint32_t                  bank,
      std::uint32_t                  page,
      flash_variant                  variant) -> bool
  {
    auto const top = watermark_top(variant);
    return std::ranges::any_of(words.subspan(bank * 2, 2), [&](std::uint32_t word) {
      return (word & top) <= page and page <= (word >> 16 & top);
    });
  }

  /**
   * @brief Least LATENCY RM0456 Tables 54 and 55 ask for, see required_wait_states.
   * @param hclk HCLK in Hz.
   * @param range Voltage range, 1 to 4.
   * @param low_power FLASH_ACR.LPM.
   * @return The least LATENCY, empty when HCLK is above the maximum of the range.
   */
  [[nodiscard]] static auto wait_states(std::uint64_t hclk, std::uint32_t range, bool low_power)
      -> std::optional<std::uint32_t>
  {
    return required_wait_states(hclk, range, low_power);
  }

  /**
   * @brief The STM32U5 has no programming delay field.
   * @return Empty.
   */
  [[nodiscard]] static auto programming_delay(std::uint64_t, std::uint32_t)
      -> std::optional<std::uint32_t>
  {
    return std::nullopt;
  }

  /**
   * @brief FLASH_ECCR.ADDR_ECC of a failing quad-word, its byte offset in its bank.
   * @param line Physical address of the quad-word.
   * @param bank_base Physical address of its bank.
   */
  [[nodiscard]] static constexpr auto ecc_address(std::uint32_t line, std::uint32_t bank_base)
      -> std::uint32_t
  {
    return line - bank_base;
  }

  /**
   * @brief FLASH_ECCR.ADDR_ECC of a failing quad-word of the OTP area, its byte offset in it.
   * @param offset Byte offset of the quad-word from the start of the OTP area.
   */
  [[nodiscard]] static constexpr auto otp_ecc_address(std::uint32_t offset) -> std::uint32_t
  {
    return offset;
  }

  /**
   * @brief Whether a control word selects an erase: PER, MER1 or MER2, RM0456 7.3.6.
   * @param field Value of a set role in the control word.
   */
  template <typename Field> [[nodiscard]] static auto erase_selected(Field const& field) -> bool
  {
    return field(set_role::page_erase) != 0
        or field(set_role::bank1_erase) != 0
        or field(set_role::bank2_erase) != 0;
  }

  /**
   * @brief Whether a control word selects a page and a bank erase at once, RM0456 7.3.9.
   * @param field Value of a set role in the control word.
   */
  template <typename Field> [[nodiscard]] static auto erase_conflict(Field const& field) -> bool
  {
    return field(set_role::page_erase) != 0
       and (field(set_role::bank1_erase) != 0 or field(set_role::bank2_erase) != 0);
  }

  /**
   * @brief Erase a control word asks for, RM0456 7.3.6: PER with PNB and BKER, else MER1 or
   *        MER2 alone a bank, else both banks.
   * @param field Value of a set role in the control word.
   */
  template <typename Field>
  [[nodiscard]] static auto decode_erase(Field const& field) -> erase_command
  {
    if(field(set_role::page_erase) != 0)
    {
      return {
          .op   = operation::page_erase,
          .bank = field(set_role::bank_select),
          .page = field(set_role::page)};
    }
    if(field(set_role::bank1_erase) == 0 or field(set_role::bank2_erase) == 0)
    {
      return {.op = operation::bank_erase, .bank = field(set_role::bank1_erase) != 0 ? 0u : 1u};
    }
    return {.op = operation::mass_erase};
  }

  /**
   * @brief Encodes option bytes into the U5 option registers, after the checks of the class
   *        documentation.
   * @param variant Field widths of the part.
   * @param flash_size Size of the flash, both banks.
   * @param wanted Option bytes to encode.
   * @return The register values and the boot address, or the first refusal in field order.
   */
  [[nodiscard]] static auto
      encode_options(flash_variant variant, std::uint32_t flash_size, option_bytes const& wanted)
          -> std::expected<option_words<option_registers.size()>, option_refusal>;
};

static_assert(names_every_role(u5_set_fields));
static_assert(names_every_role(u5_unit_fields));
static_assert(names_every_role(u5_privilege_fields));
static_assert(flag_matches_roles(u5_set_fields, u5_flash::burst_write, {set_role::burst}));
static_assert(flag_matches_roles(
    u5_set_fields,
    u5_flash::row_bytes != 0,
    {set_role::fast_program, set_role::miss_error, set_role::fast_error}));
static_assert(flag_matches_roles(
    u5_set_fields,
    u5_flash::force_write,
    {set_role::force_write, set_role::strobe_error, set_role::inconsistency_error}));
static_assert(flag_matches_roles(
    u5_set_fields,
    not u5_flash::force_write,
    {set_role::size_error, set_role::alignment_error, set_role::program_error}));
static_assert(flag_matches_roles(
    u5_set_fields,
    u5_flash::erase_by_page,
    {set_role::page_erase, set_role::page, set_role::bank1_erase, set_role::bank2_erase}));
static_assert(flag_matches_roles(
    u5_set_fields,
    not u5_flash::erase_by_page,
    {set_role::sector_erase, set_role::sector, set_role::bank_erase, set_role::mass_erase}));
static_assert(flag_matches_roles(
    u5_set_fields,
    u5_flash::summary_error,
    {set_role::operation_error, set_role::error_irq}));
static_assert(flag_matches_roles(u5_unit_fields, u5_flash::option_load, {unit_role::option_load}));
static_assert(flag_matches_roles(
    u5_set_fields,
    u5_flash::per_error_irq,
    {set_role::protection_irq, set_role::sequence_irq, set_role::strobe_irq,
     set_role::inconsistency_irq}));

constexpr std::array<std::array<std::uint64_t, 6>, 4> vos_read_max_mhz{
    {
     {42, 84, 126, 168, 210, 250},
     {34, 68, 102, 136, 170, 200},
     {30, 60, 90, 120, 150, 0},
     {20, 40, 60, 80, 100, 0},
     }
};

constexpr std::array<error_enable, 4> h5_error_enables{
    {
     {.flag = set_role::protection_error, .enable = set_role::protection_irq},
     {.flag = set_role::sequence_error, .enable = set_role::sequence_irq},
     {.flag = set_role::strobe_error, .enable = set_role::strobe_irq},
     {.flag = set_role::inconsistency_error, .enable = set_role::inconsistency_irq},
     }
};

constexpr std::uint32_t optsr_production  = 0x2d30'edf8;
constexpr std::uint32_t optsr_swap_bank   = 1u << 31;
constexpr std::uint32_t optsr2_production = 0x0000'017c;
constexpr std::uint32_t tzen_enabled      = 0xb4;
constexpr std::uint32_t tzen_disabled     = 0xc3;
constexpr std::uint32_t boot_unlocked     = 0xc3;
constexpr std::uint32_t h5_boot_granule   = 256;
constexpr std::uint32_t sector_top        = 0x7f;

/** @brief STM32H5 FLASH traits, RM0481 section 7, each capability tied to its roles. */
struct h5_flash
{
  /** @brief A 16-bit half-word of the OTP area programs per store, RM0481 7.3.9. */
  static constexpr otp_program otp_kind = otp_program::half_word;
  /** @brief The OTP area, RM0481 7.3.4 Table 49. */
  static constexpr memory_extent otp_area{.first = 0x08ff'f000, .last = 0x08ff'f7ff};
  /** @brief The OTP stores route to the OTP rules over the whole area. */
  static constexpr memory_extent otp_window = otp_area;
  /** @brief Regions that hold the OTP area, outside the page geometry of the flash. */
  static constexpr std::array<std::string_view, 1> otp_regions{"OTP_NS"};
  /** @brief A Secure store to the OTP area attempts the ILAFM event, RM0481 Table 81. */
  static constexpr bool otp_secure_event = true;
  /** @brief No burst programming, RM0481 7.3.5. */
  static constexpr bool burst_write = false;
  /** @brief FW forces a partly filled write buffer out, RM0481 7.11.11. */
  static constexpr bool force_write = true;
  /** @brief SER, SNB, BER and MER select the erase, RM0481 7.3.6. */
  static constexpr bool erase_by_page = false;
  /** @brief No summary error flag, RM0481 7.9. */
  static constexpr bool summary_error = false;
  /** @brief No option byte loader reset, RM0481 7.4.2. */
  static constexpr bool option_load = false;
  /** @brief Each error flag has its own interrupt enable, RM0481 7.11.11. */
  static constexpr bool per_error_irq = true;
  /** @brief EOP sets at the end of every operation, RM0481 7.11.9. */
  static constexpr bool end_flag_always = true;
  /** @brief No oscillator is held for flash operations, RM0481 7.3.12. */
  static constexpr bool holds_hsi16 = false;
  /** @brief The option key sequence works with FLASH_NSCR locked, RM0481 7.6.7. */
  static constexpr bool option_key_needs_unlock = false;
  /** @brief A completed OPTSTRT reloads the _CUR registers, RM0481 7.4.3. */
  static constexpr bool option_reload_on_start = true;
  /** @brief No option byte area in memory holds the wrp_registers words. */
  static constexpr std::array<std::uint32_t, 0> option_area{};
  /** @brief No RDP debug lock and no regression erase. */
  static constexpr bool read_protection = false;
  /** @brief Two banks on every flash size. */
  static constexpr std::uint32_t single_bank_max = 0;
  /** @brief No DUALBANK option bit. */
  static constexpr std::uint32_t dual_bank_bit = 0;
  /** @brief HDPL closes the HDP areas with TZ_STATE 0xC3 too, RM0481 7.6.2 and Table 63, and
   *         Table 72 note 1. */
  static constexpr bool hide_without_trustzone = true;
  /** @brief FLASH_PRIVBBxRy gates unprivileged accesses with TZ_STATE 0xC3 too, RM0481 3.7.2,
   *         Tables 66, 67 and 69. */
  static constexpr bool privilege_without_trustzone = true;
  /** @brief Clearing ECCD clears FLASH_ECCDETR, RM0481 7.9.10. */
  static constexpr bool ecc_record_clears = true;
  /** @brief A flash word is written byte by byte with no PROGERR, RM0481 7.3.5. */
  static constexpr bool zeroed_line_refused = false;
  /** @brief No fast programming row. */
  static constexpr std::uint32_t row_bytes = 0;
  /** @brief No fast programming row. */
  static constexpr std::chrono::nanoseconds row_program{};
  /** @brief Control field the out-of-range sector warning names. */
  static constexpr std::string_view page_field = "SNB";
  /** @brief Register of the option key sequence, RM0481 7.11.4. */
  static constexpr std::string_view option_key_register = "FLASH_OPTKEYR";
  /** @brief No power-down key register. */
  static constexpr std::string_view power_down_key_register{};
  /** @brief No clock rule at OBL_LAUNCH. */
  static constexpr std::string_view option_load_clock{};
  /** @brief No clock rule at OBL_LAUNCH. */
  static constexpr std::uint64_t option_load_clock_max = 0;
  /** @brief Datasheet times of an empty flash_options field. */
  static constexpr flash_timing timing = h5_flash_timing;
  /** @brief Error flags with their own interrupt enable, RM0481 7.11.11 bits 17 to 20. */
  static constexpr std::span<error_enable const> error_enables = h5_error_enables;
  /** @brief Bytes of one program, a 128-bit flash word, RM0481 7.3.5. */
  static constexpr std::uint32_t program_bytes = 16;
  /** @brief Bytes of the write buffer, one flash word. */
  static constexpr std::uint32_t buffer_bytes = program_bytes;
  /** @brief Bytes of an erase sector, RM0481 7.3.3. */
  static constexpr std::uint32_t page_bytes = 8 * 1024;
  /** @brief Section the latency warnings cite. */
  static constexpr std::string_view latency_section = "RM0481 Table 48";
  /** @brief Register sets, the Non-secure one first, then the Secure one. */
  static constexpr std::array<set_names, 2> set_registers{
      {
       {"FLASH_NSKEYR", "FLASH_NSCR", "FLASH_NSSR", "FLASH_NSCCR"},
       {"FLASH_SECKEYR", "FLASH_SECCR", "FLASH_SECSR", "FLASH_SECCCR"},
       }
  };
  /** @brief Role names of each register set. */
  static constexpr std::span<named_field<set_role> const> set_fields = h5_set_fields;
  /** @brief Role names of the fields outside the register sets. */
  static constexpr std::span<named_field<unit_role> const> unit_fields = h5_unit_fields;
  /** @brief Role names of the TrustZone privilege fields. */
  static constexpr std::span<named_field<privilege_role> const> privilege_fields =
      u5_privilege_fields;
  /** @brief Option registers loaded from flash_options::option_bytes, in option_words order. */
  static constexpr std::array<std::string_view, 8> option_registers{
      "FLASH_OPTSR_CUR",   "FLASH_OPTSR2_CUR",  "FLASH_NSBOOTR_CUR", "FLASH_SECBOOTR_CUR",
      "FLASH_SECWM1R_CUR", "FLASH_SECWM2R_CUR", "FLASH_HDP1R_CUR",   "FLASH_HDP2R_CUR",
  };
  /** @brief Secure option registers, RAZ/WI with TZEN = 0xC3, RM0481 7.6.1 and 7.11.27. */
  static constexpr std::array<std::string_view, 4> secure_option_registers{
      "FLASH_SECBOOTR_CUR",
      "FLASH_BOOTR_PRG",
      "FLASH_SECWM1R_PRG",
      "FLASH_SECWM2R_PRG",
  };
  /** @brief FLASH_OTPBLR_PRG and FLASH_OTPBLR_CUR, the OTP block lock, RM0481 7.11.29 and 7.11.30.
   */
  static constexpr std::array<std::string_view, 2> otp_lock_registers{
      "FLASH_OTPBLR_PRG", "FLASH_OTPBLR_CUR"};
  /** @brief _PRG registers firmware writes for OPTSTRT, RM0481 7.4.3. */
  static constexpr std::array<std::string_view, 8> option_staging_registers{
      "FLASH_OPTSR_PRG",   "FLASH_OPTSR2_PRG",  "FLASH_NSBOOTR_PRG", "FLASH_BOOTR_PRG",
      "FLASH_SECWM1R_PRG", "FLASH_SECWM2R_PRG", "FLASH_HDP1R_PRG",   "FLASH_HDP2R_PRG",
  };
  /** @brief Write protection registers of bank 1 and bank 2, RM0481 7.11.35 to 7.11.49. */
  static constexpr std::array<wrp_names, 2> wrp_registers{
      {
       {"FLASH_WRP1R_PRG", "FLASH_WRP1R_CUR"},
       {"FLASH_WRP2R_PRG", "FLASH_WRP2R_CUR"},
       }
  };
  /** @brief Registers the dropped-option warning names as the ones OPTSTRT programs. */
  static constexpr std::string_view wrp_text = "FLASH_WRPxR_PRG";
  /** @brief Block-based security registers of bank 1, then bank 2, RM0481 7.11.29. */
  static constexpr std::array<std::string_view, 8> secure_block_registers{
      "FLASH_SECBB1R1", "FLASH_SECBB1R2", "FLASH_SECBB1R3", "FLASH_SECBB1R4",
      "FLASH_SECBB2R1", "FLASH_SECBB2R2", "FLASH_SECBB2R3", "FLASH_SECBB2R4",
  };
  /** @brief Block-based privilege registers of bank 1, then bank 2, RM0481 7.11.30. */
  static constexpr std::array<std::string_view, 8> privileged_block_registers{
      "FLASH_PRIVBB1R1", "FLASH_PRIVBB1R2", "FLASH_PRIVBB1R3", "FLASH_PRIVBB1R4",
      "FLASH_PRIVBB2R1", "FLASH_PRIVBB2R2", "FLASH_PRIVBB2R3", "FLASH_PRIVBB2R4",
  };
  /** @brief Block registers of one bank, 32 sectors each, 128 sectors per bank. */
  static constexpr std::size_t block_registers_per_bank = 4;
  /** @brief Index in option_registers of FLASH_SECWM1R_CUR and FLASH_SECWM2R_CUR. */
  static constexpr std::array<std::size_t, 2> watermark_words{4, 5};
  /** @brief Index in option_registers of FLASH_HDP1R_CUR and FLASH_HDP2R_CUR. */
  static constexpr std::array<std::size_t, 2> hide_words{6, 7};

  /**
   * @brief Whether a sector lies in the closed HDP area of its bank, RM0481 7.6.2 and Table 63:
   *        none at HDPL 1 or below, HDPx_STRT to HDPx_END at HDPL 2, and at HDPL 3 the lower of
   *        HDPx_STRT and HDPx_END to HDPx_END plus HDPx_EXT, when HDPx_END is not below
   *        HDPx_STRT or HDPx_EXT is above 0.
   * @param in Option words, extension, level and sector of the bank.
   */
  [[nodiscard]] static constexpr auto hidden(hide_inputs const& in) -> bool
  {
    auto const start = in.area & in.top;
    auto const end   = in.area >> 16 & in.top;
    if(in.level == 2)
    {
      return start <= in.page and in.page <= end;
    }
    if(in.level < 2 or (end < start and in.extension == 0))
    {
      return false;
    }
    return std::min(start, end) <= in.page and in.page <= end + in.extension;
  }

  /**
   * @brief Highest sector number of a SECWM or HDP field, RM0481 7.11.33.
   */
  [[nodiscard]] static constexpr auto watermark_top(flash_variant) -> std::uint32_t
  {
    return sector_top;
  }

  /** @brief Bits of an option register a firmware write is compared on: all of them. */
  [[nodiscard]] static constexpr auto option_mask(std::string_view, flash_variant) -> std::uint32_t
  {
    return ~0u;
  }

  /** @brief Delivery value of a WRPSG register, no group protected, RM0481 Table 55. */
  [[nodiscard]] static constexpr auto wrp_production(flash_variant, std::size_t) -> std::uint32_t
  {
    return ~0u;
  }

  /** @brief A written WRPSG word, all 32 bits stored. */
  [[nodiscard]] static constexpr auto wrp_normal(std::uint32_t word, flash_variant, std::size_t)
      -> std::uint32_t
  {
    return word;
  }

  /** @brief WRPSG bits change in either direction, RM0481 7.4.7 lists no rule for them. */
  [[nodiscard]] static constexpr auto wrp_refused(std::uint32_t, std::uint32_t) -> bool
  {
    return false;
  }

  /**
   * @brief Whether the loaded protection covers a sector: its WRPSG group bit is 0, bit N for
   *        sectors 4N to 4N+3, RM0481 7.11.35.
   * @param words Loaded words, bank 1 then bank 2.
   * @param bank Bank of the sector, 0 or 1.
   * @param page Sector in its bank.
   */
  [[nodiscard]] static auto wrp_covers(
      std::span<std::uint32_t const> words,
      std::uint32_t                  bank,
      std::uint32_t                  page,
      flash_variant) -> bool
  {
    return (words[bank] >> (page / 4) & 1u) == 0;
  }

  /**
   * @brief Least LATENCY RM0481 Table 48 asks for, the VOS level of D6 as the column.
   * @param hclk HCLK in Hz.
   * @param range VOS level plus 1, 1 for VOS0 to 4 for VOS3.
   * @return The least LATENCY, empty when HCLK is above the maximum of the level.
   */
  [[nodiscard]] static auto wait_states(std::uint64_t hclk, std::uint32_t range, bool)
      -> std::optional<std::uint32_t>
  {
    return first_wait_states(vos_read_max_mhz[range - 1], hclk);
  }

  /**
   * @brief Least FLASH_ACR.WRHIGHFREQ RM0481 Table 48 asks for: 0 up to 1 wait state, 1 for 2 and
   *        3, 2 for 4 and 5.
   * @param hclk HCLK in Hz.
   * @param range VOS level plus 1, 1 for VOS0 to 4 for VOS3.
   * @return The least WRHIGHFREQ, empty when HCLK is above the maximum of the level.
   */
  [[nodiscard]] static auto programming_delay(std::uint64_t hclk, std::uint32_t range)
      -> std::optional<std::uint32_t>
  {
    return first_wait_states(vos_read_max_mhz[range - 1], hclk).transform([](std::uint32_t ws) {
      return ws / 2;
    });
  }

  /**
   * @brief FLASH_ECCDETR.ADDR_ECC of a failing half-word of the OTP area, RM0481 Table 88: 16-byte
   *        units counted from the 8-KB RO and OTP sector, 0x700 to 0x77F, inferred.
   * @param offset Byte offset of the half-word from the start of the OTP area.
   */
  [[nodiscard]] static constexpr auto otp_ecc_address(std::uint32_t offset) -> std::uint32_t
  {
    return 0x700 + offset / 16;
  }

  /**
   * @brief FLASH_ECCDETR.ADDR_ECC of a failing flash word, its 128-bit word index in its bank,
   *        0x0000 to 0xFFFF for a 1-Mbyte bank, RM0481 Table 88.
   * @param line Physical address of the flash word.
   * @param bank_base Physical address of its bank.
   */
  [[nodiscard]] static constexpr auto ecc_address(std::uint32_t line, std::uint32_t bank_base)
      -> std::uint32_t
  {
    return (line - bank_base) / program_bytes;
  }

  /**
   * @brief Whether a control word selects an erase: SER, BER or MER, RM0481 7.3.6.
   * @param field Value of a set role in the control word.
   */
  template <typename Field> [[nodiscard]] static auto erase_selected(Field const& field) -> bool
  {
    return field(set_role::sector_erase) != 0
        or field(set_role::bank_erase) != 0
        or field(set_role::mass_erase) != 0;
  }

  /**
   * @brief Whether a control word selects more than one of SER, BER and MER, RM0481 7.9.4.
   * @param field Value of a set role in the control word.
   */
  template <typename Field> [[nodiscard]] static auto erase_conflict(Field const& field) -> bool
  {
    return (field(set_role::sector_erase) != 0 ? 1 : 0)
             + (field(set_role::bank_erase) != 0 ? 1 : 0)
             + (field(set_role::mass_erase) != 0 ? 1 : 0)
         > 1;
  }

  /**
   * @brief Erase a control word asks for, RM0481 7.3.6: SER the sector SNB of the physical
   *        bank BKSEL, BER the bank BKSEL, MER both banks.
   * @param field Value of a set role in the control word.
   */
  template <typename Field>
  [[nodiscard]] static auto decode_erase(Field const& field) -> erase_command
  {
    if(field(set_role::sector_erase) != 0)
    {
      return {
          .op   = operation::page_erase,
          .bank = field(set_role::bank_select),
          .page = field(set_role::sector)};
    }
    if(field(set_role::bank_erase) != 0)
    {
      return {.op = operation::bank_erase, .bank = field(set_role::bank_select)};
    }
    return {.op = operation::mass_erase};
  }

  /**
   * @brief Encodes option bytes into the H5 _CUR option registers, RM0481 7.4 and 7.11.
   * @param flash_size Size of the flash, both banks.
   * @param wanted Option bytes to encode.
   * @return The register values and the boot address, or the first refusal in field order.
   */
  [[nodiscard]] static auto
      encode_options(flash_variant, std::uint32_t flash_size, option_bytes const& wanted)
          -> std::expected<option_words<option_registers.size()>, option_refusal>;
};

static_assert(names_every_role(h5_set_fields));
static_assert(names_every_role(h5_unit_fields));
static_assert(flag_matches_roles(h5_set_fields, h5_flash::burst_write, {set_role::burst}));
static_assert(flag_matches_roles(
    h5_set_fields,
    h5_flash::row_bytes != 0,
    {set_role::fast_program, set_role::miss_error, set_role::fast_error}));
static_assert(flag_matches_roles(
    h5_set_fields,
    h5_flash::force_write,
    {set_role::force_write, set_role::strobe_error, set_role::inconsistency_error}));
static_assert(flag_matches_roles(
    h5_set_fields,
    not h5_flash::force_write,
    {set_role::size_error, set_role::alignment_error, set_role::program_error}));
static_assert(flag_matches_roles(
    h5_set_fields,
    h5_flash::erase_by_page,
    {set_role::page_erase, set_role::page, set_role::bank1_erase, set_role::bank2_erase}));
static_assert(flag_matches_roles(
    h5_set_fields,
    not h5_flash::erase_by_page,
    {set_role::sector_erase, set_role::sector, set_role::bank_erase, set_role::mass_erase}));
static_assert(flag_matches_roles(
    h5_set_fields,
    h5_flash::summary_error,
    {set_role::operation_error, set_role::error_irq}));
static_assert(flag_matches_roles(h5_unit_fields, h5_flash::option_load, {unit_role::option_load}));
static_assert(flag_matches_roles(
    h5_set_fields,
    h5_flash::per_error_irq,
    {set_role::protection_irq, set_role::sequence_irq, set_role::strobe_irq,
     set_role::inconsistency_irq}));

constexpr std::array<named_field<set_role>, 36> l4_set_fields{
    {
     {set_role::lock, {"CR", "LOCK"}},
     {set_role::program, {"CR", "PG"}},
     {set_role::start, {"CR", "STRT"}},
     {set_role::end, {"SR", "EOP"}},
     {set_role::end_irq, {"CR", "EOPIE"}},
     {set_role::busy, {"SR", "BSY"}},
     {set_role::buffer_open, {}},
     {set_role::page_erase, {"CR", "PER"}},
     {set_role::page, {"CR", "PNB"}},
     {set_role::bank_select, {"CR", "BKER"}},
     {set_role::bank1_erase, {"CR", "MER1"}},
     {set_role::bank2_erase, {"CR", "MER2"}},
     {set_role::burst, {}},
     {set_role::sector_erase, {}},
     {set_role::sector, {}},
     {set_role::bank_erase, {}},
     {set_role::mass_erase, {}},
     {set_role::force_write, {}},
     {set_role::error_irq, {"CR", "ERRIE"}},
     {set_role::operation_error, {"SR", "OPERR"}},
     {set_role::program_error, {"SR", "PROGERR"}},
     {set_role::protection_error, {"SR", "WRPERR"}},
     {set_role::alignment_error, {"SR", "PGAERR"}},
     {set_role::size_error, {"SR", "SIZERR"}},
     {set_role::sequence_error, {"SR", "PGSERR"}},
     {set_role::strobe_error, {}},
     {set_role::inconsistency_error, {}},
     {set_role::protection_irq, {}},
     {set_role::sequence_irq, {}},
     {set_role::strobe_irq, {}},
     {set_role::inconsistency_irq, {}},
     {set_role::fast_program, {"CR", "FSTPG"}},
     {set_role::miss_error, {"SR", "MISERR"}},
     {set_role::fast_error, {"SR", "FASTERR"}},
     {set_role::read_error, {"SR", "RDERR"}},
     {set_role::read_irq, {"CR", "RDERRIE"}},
     }
};

constexpr std::array<named_field<unit_role>, 21> l4_unit_fields{
    {
     {unit_role::latency, {"ACR", "LATENCY"}},
     {unit_role::programming_delay, {}},
     {unit_role::low_power_read, {}},
     {unit_role::ecc_detect, {"ECCR", "ECCD"}},
     {unit_role::ecc_correct, {"ECCR", "ECCC"}},
     {unit_role::ecc_bank, {"ECCR", "BK_ECC"}},
     {unit_role::ecc_address, {"ECCR", "ADDR_ECC"}},
     {unit_role::invert, {}},
     {unit_role::hide_bank1, {}},
     {unit_role::hide_bank2, {}},
     {unit_role::hide_extension1, {}},
     {unit_role::hide_extension2, {}},
     {unit_role::option_lock, {"CR", "OPTLOCK"}},
     {unit_role::option_start, {"CR", "OPTSTRT"}},
     {unit_role::option_load, {"CR", "OBL_LAUNCH"}},
     {unit_role::option_error, {}},
     {unit_role::option_error_irq, {}},
     {unit_role::option_swap, {}},
     {unit_role::power_down, {"ACR", "RUN_PD"}},
     {unit_role::ecc_otp, {}},
     {unit_role::ecc_data, {}},
     }
};

/** @brief RDERR with RDERRIE raises FLASH_IRQn, RM0351 3.6 Table 16. */
constexpr std::array<error_enable, 1> l4_error_enables{
    {{set_role::read_error, set_role::read_irq}}};

/** @brief Highest HCLK of each LATENCY in voltage range 1 and range 2, RM0351 3.3.3 Table 11. */
constexpr std::array<std::array<std::uint64_t, 5>, 2> l4_read_max_mhz{
    {
     {16, 32, 48, 64, 80},
     {6, 12, 18, 26, 26},
     }
};

/** @brief Typical STM32L476 times, DS10198 Rev 11 Table 63: tprog of a double word, tERASE of a
 *         2-Kbyte page, tME for one or two banks. */
constexpr flash_timing l4_flash_timing{
    .quad_word_program = std::chrono::nanoseconds{81'690},
    .burst_program     = {},
    .page_erase        = std::chrono::nanoseconds{22'020'000},
    .bank_erase        = std::chrono::nanoseconds{22'130'000},
    .mass_erase        = std::chrono::nanoseconds{22'130'000},
};

/** @brief STM32L47x/L48x FLASH traits, RM0351 section 3: one register set, no TrustZone, no
 *         block registers. */
struct l4_flash
{
  /** @brief A double word of the OTP area programs once, RM0351 3.3.1. */
  static constexpr otp_program otp_kind = otp_program::once;
  /** @brief The OTP lies in the information block region, not in a region of its own. */
  static constexpr std::array<std::string_view, 0> otp_regions{};
  /** @brief No TrustZone, no Secure store event. */
  static constexpr bool otp_secure_event = false;
  /** @brief No burst programming, RM0351 3.3.7. */
  static constexpr bool burst_write = false;
  /** @brief A double word launches on its second word, no force write. */
  static constexpr bool force_write = false;
  /** @brief PER, PNB, BKER, MER1 and MER2 select the erase, RM0351 3.3.6. */
  static constexpr bool erase_by_page = true;
  /** @brief OPERR with ERRIE summarizes every error, RM0351 3.7.5. */
  static constexpr bool summary_error = true;
  /** @brief OBL_LAUNCH forces the option byte loading, RM0351 3.7.6. */
  static constexpr bool option_load = true;
  /** @brief ERRIE raises the interrupt through OPERR, no per-error enable. */
  static constexpr bool per_error_irq = false;
  /** @brief EOP sets only with EOPIE, RM0351 3.7.5. */
  static constexpr bool end_flag_always = false;
  /** @brief PG and STRT enable HSI16, RM0351 3.3.6 and 3.3.7. */
  static constexpr bool holds_hsi16 = true;
  /** @brief The option key sequence needs FLASH_CR.LOCK clear, RM0351 3.4.2. */
  static constexpr bool option_key_needs_unlock = true;
  /** @brief OPTSTRT programs, OBL_LAUNCH loads. */
  static constexpr bool option_reload_on_start = false;
  /** @brief Address of the double word that holds each wrp_registers word and its complement in
   *         the information block, RM0351 3.4.1 Table 13. */
  static constexpr std::array<std::uint32_t, 9> option_area{
      0x1fff'7800, 0x1fff'7808, 0x1fff'7810, 0x1fff'7818, 0x1fff'7820,
      0x1fff'f808, 0x1fff'f810, 0x1fff'f818, 0x1fff'f820,
  };
  /** @brief RDP locks DAP accesses and its level 1 to level 0 regression erases, RM0351 3.5.1. */
  static constexpr bool read_protection = true;
  /** @brief Largest flash that FLASH_OPTR.DUALBANK 0 makes one bank, RM0351 3.7.8. */
  static constexpr std::uint32_t single_bank_max = 512 * 1024;
  /** @brief FLASH_OPTR.DUALBANK, RM0351 3.7.8. */
  static constexpr std::uint32_t dual_bank_bit = 1u << 21;
  /** @brief The OTP area, RM0351 3.3.1 Table 10. */
  static constexpr memory_extent otp_area{.first = 0x1fff'7000, .last = 0x1fff'73ff};
  /** @brief The stores the OTP rules govern, the OTP area alone: the option bytes of the
   *         information block lie past it. */
  static constexpr memory_extent otp_window = otp_area;
  /** @brief Regions RDP level 1 locks besides the flash main memory and the OTP area, RM0351
   *         3.5.1. */
  static constexpr std::array<std::string_view, 1> read_protected_regions{"SRAM2"};
  /** @brief wrp_registers indices of PCROP1SR, PCROP1ER, PCROP2SR and PCROP2ER. */
  static constexpr std::array<std::size_t, 4> pcrop_words{1, 2, 5, 6};

  /**
   * @brief Read protection level of an FLASH_OPTR word, RM0351 3.5.1 Table 14: RDP 0xAA level
   *        0, 0xCC level 2, any other value level 1.
   */
  [[nodiscard]] static constexpr auto protection_level(std::uint32_t optr) -> std::uint32_t
  {
    auto const rdp = optr & 0xffu;
    return rdp == 0xaa ? 0 : rdp == 0xcc ? 2 : 1;
  }

  /**
   * @brief Whether a level 1 to level 0 regression keeps the PCROP areas: PCROP_RDP,
   *        FLASH_PCROP1ER bit 31, clear, RM0351 3.5.1 and 3.7.10.
   * @param words Loaded words, wrp_registers order.
   */
  [[nodiscard]] static constexpr auto pcrop_kept(std::span<std::uint32_t const> words) -> bool
  {
    return (words[2] >> 31) == 0;
  }

  /**
   * @brief PCROP area of a bank, RM0351 3.5.2: from PCROPx_STRT x 8 to (PCROPx_END + 1) x 8
   *        excluded, offsets in the bank. An END below STRT defines no area, inferred.
   * @param words Loaded words, wrp_registers order.
   * @param bank Bank, 0 or 1.
   * @return First and last byte offset, empty for no area.
   */
  [[nodiscard]] static constexpr auto
      pcrop_area(std::span<std::uint32_t const> words, std::uint32_t bank)
          -> std::optional<std::pair<std::uint32_t, std::uint32_t>>
  {
    auto const start = words[1 + bank * 4] & 0xffffu;
    auto const end   = words[2 + bank * 4] & 0xffffu;
    if(end < start)
    {
      return std::nullopt;
    }
    return std::pair{start * 8, (end + 1) * 8 - 1};
  }
  /** @brief No hide protection area. */
  static constexpr bool hide_without_trustzone = false;
  /** @brief No privileged pages. */
  static constexpr bool privilege_without_trustzone = false;
  /** @brief FLASH_ECCR keeps the address and bank of the first error, RM0351 3.3.2. */
  static constexpr bool ecc_record_clears = false;
  /** @brief Zeros program over any line, RM0351 3.7.5 PROGERR. */
  static constexpr bool zeroed_line_refused = false;
  /** @brief Bytes of a fast programming row, 32 double words, RM0351 3.3.7. */
  static constexpr std::uint32_t row_bytes = 32 * 8;
  /** @brief Typical tprog of a row in fast programming, DS10198 Rev 11 Table 63. */
  static constexpr std::chrono::nanoseconds row_program = std::chrono::microseconds{1910};
  /** @brief Least HCLK of fast programming, RM0351 3.3.7. */
  static constexpr std::uint64_t row_min_hclk = 8'000'000;
  /** @brief Time FSTPG stays set before FASTERR, RM0351 3.3.7. */
  static constexpr std::chrono::nanoseconds row_timeout = std::chrono::milliseconds{7};
  /** @brief Control field the out-of-range page warning names. */
  static constexpr std::string_view page_field = "PNB";
  /** @brief Register of the option key sequence, RM0351 3.7.4. */
  static constexpr std::string_view option_key_register = "OPTKEYR";
  /** @brief Register of the RUN_PD key sequence, RM0351 3.7.2. */
  static constexpr std::string_view power_down_key_register = "PDKEYR";
  /** @brief Datasheet times of an empty flash_options field. */
  static constexpr flash_timing timing = l4_flash_timing;
  /** @brief RDERR raises the interrupt with RDERRIE, RM0351 3.6 Table 16. */
  static constexpr std::span<error_enable const> error_enables = l4_error_enables;
  /** @brief Bytes of one program, a double word, RM0351 3.3.7. */
  static constexpr std::uint32_t program_bytes = 8;
  /** @brief Bytes of the write buffer, one double word. */
  static constexpr std::uint32_t buffer_bytes = program_bytes;
  /** @brief Bytes of an erase page, RM0351 3.3.1. */
  static constexpr std::uint32_t page_bytes = 2 * 1024;
  /** @brief Section the latency warnings cite. */
  static constexpr std::string_view latency_section = "RM0351 3.3.3 Table 11";
  /** @brief The register set. */
  static constexpr std::array<set_names, 1> set_registers{
      {
       {"KEYR", "CR", "SR"},
       }
  };
  /** @brief Role names of the register set. */
  static constexpr std::span<named_field<set_role> const> set_fields = l4_set_fields;
  /** @brief Role names of the fields outside the register set. */
  static constexpr std::span<named_field<unit_role> const> unit_fields = l4_unit_fields;
  /** @brief No TrustZone privilege fields. */
  static constexpr std::span<named_field<privilege_role> const> privilege_fields{};
  /** @brief No option register loaded from flash_options::option_bytes. */
  static constexpr std::array<std::string_view, 0> option_registers{};
  /** @brief No Secure option register. */
  static constexpr std::array<std::string_view, 0> secure_option_registers{};
  /** @brief No staging register. */
  static constexpr std::array<std::string_view, 0> option_staging_registers{};
  /** @brief No OTP block lock registers. */
  static constexpr std::array<std::string_view, 0> otp_lock_registers{};
  /** @brief Option registers OPTSTRT programs and the option byte loader loads, RM0351 3.4.2:
   *         FLASH_OPTR, then per bank PCROPxSR, PCROPxER, WRPxAR and WRPxBR. */
  static constexpr std::array<wrp_names, 9> wrp_registers{
      {
       {"OPTR", "OPTR"},
       {"PCROP1SR", "PCROP1SR"},
       {"PCROP1ER", "PCROP1ER"},
       {"WRP1AR", "WRP1AR"},
       {"WRP1BR", "WRP1BR"},
       {"PCROP2SR", "PCROP2SR"},
       {"PCROP2ER", "PCROP2ER"},
       {"WRP2AR", "WRP2AR"},
       {"WRP2BR", "WRP2BR"},
       }
  };
  /** @brief ST production values of wrp_registers, RM0351 3.4.1. */
  static constexpr std::array<std::uint32_t, 9> wrp_productions{
      0xffef'f8aa, 0xffff'ffff, 0xffff'0000, 0xff00'ffff, 0xff00'ffff,
      0xffff'ffff, 0xffff'0000, 0xff00'ffff, 0xff00'ffff,
  };
  /** @brief Registers the dropped-option warning names. */
  static constexpr std::string_view wrp_text = "option";
  /** @brief Clock domain ES0250 2.2.23 reads at OBL_LAUNCH. */
  static constexpr std::string_view option_load_clock = "msi";
  /** @brief MSI rate from which ES0250 2.2.23 says the option byte loading can fail. */
  static constexpr std::uint64_t option_load_clock_max = 8'000'000;
  /** @brief No block-based security register. */
  static constexpr std::array<std::string_view, 0> secure_block_registers{};
  /** @brief No block-based privilege register. */
  static constexpr std::array<std::string_view, 0> privileged_block_registers{};
  /** @brief No block register in a bank. */
  static constexpr std::size_t block_registers_per_bank = 0;
  /** @brief No watermark word. */
  static constexpr std::array<std::size_t, 0> watermark_words{};
  /** @brief No hide word. */
  static constexpr std::array<std::size_t, 0> hide_words{};

  /** @brief No hide protection area. */
  [[nodiscard]] static constexpr auto hidden(hide_inputs const&) -> bool
  {
    return false;
  }

  /** @brief No watermark field. */
  [[nodiscard]] static constexpr auto watermark_top(flash_variant) -> std::uint32_t
  {
    return 0;
  }

  /** @brief Bits of an option register a firmware write is compared on: all of them. */
  [[nodiscard]] static constexpr auto option_mask(std::string_view, flash_variant) -> std::uint32_t
  {
    return ~0u;
  }

  /** @brief ST production value of an option register, RM0351 3.4.1. */
  [[nodiscard]] static constexpr auto wrp_production(flash_variant, std::size_t index)
      -> std::uint32_t
  {
    return wrp_productions[index];
  }

  /** @brief A written option word as the description's fields store it. */
  [[nodiscard]] static constexpr auto wrp_normal(std::uint32_t word, flash_variant, std::size_t)
      -> std::uint32_t
  {
    return word;
  }

  /** @brief Every option change programs. */
  [[nodiscard]] static constexpr auto wrp_refused(std::uint32_t, std::uint32_t) -> bool
  {
    return false;
  }

  /**
   * @brief Whether the loaded WRP areas cover a page, RM0351 3.5.3: WRPxy_STRT <= page <=
   *        WRPxy_END of area A or B of the bank.
   * @param words Loaded words, wrp_registers order.
   * @param bank Bank of the page, 0 or 1.
   * @param page Page in its bank.
   */
  [[nodiscard]] static auto wrp_covers(
      std::span<std::uint32_t const> words,
      std::uint32_t                  bank,
      std::uint32_t                  page,
      flash_variant) -> bool
  {
    return std::ranges::any_of(words.subspan(3 + bank * 4, 2), [&](std::uint32_t word) {
      return (word & 0xffu) <= page and page <= (word >> 16 & 0xffu);
    });
  }

  /**
   * @brief Least LATENCY RM0351 3.3.3 Table 11 asks for.
   * @param hclk HCLK in Hz.
   * @param range Voltage range, 1 or 2.
   * @return The least LATENCY, empty when HCLK is above the maximum of the range.
   */
  [[nodiscard]] static auto wait_states(std::uint64_t hclk, std::uint32_t range, bool)
      -> std::optional<std::uint32_t>
  {
    return first_wait_states(l4_read_max_mhz[range - 1], hclk);
  }

  /** @brief No programming delay field. */
  [[nodiscard]] static auto programming_delay(std::uint64_t, std::uint32_t)
      -> std::optional<std::uint32_t>
  {
    return std::nullopt;
  }

  /**
   * @brief FLASH_ECCR.ADDR_ECC of a failing double word, its byte offset in its bank, RM0351
   *        3.3.2.
   * @param line Physical address of the double word.
   * @param bank_base Physical address of its bank.
   */
  [[nodiscard]] static constexpr auto ecc_address(std::uint32_t line, std::uint32_t bank_base)
      -> std::uint32_t
  {
    return line - bank_base;
  }

  /**
   * @brief FLASH_ECCR.ADDR_ECC of a failing double word of the OTP area, its byte offset in it.
   * @param offset Byte offset of the double word from the start of the OTP area.
   */
  [[nodiscard]] static constexpr auto otp_ecc_address(std::uint32_t offset) -> std::uint32_t
  {
    return offset;
  }

  /** @brief The U5 rule: PER, MER1 or MER2 selects an erase, RM0351 3.3.6. */
  template <typename Field> [[nodiscard]] static auto erase_selected(Field const& field) -> bool
  {
    return u5_flash::erase_selected(field);
  }

  /** @brief The U5 rule: PER with MER1 or MER2 conflicts. */
  template <typename Field> [[nodiscard]] static auto erase_conflict(Field const& field) -> bool
  {
    return u5_flash::erase_conflict(field);
  }

  /** @brief The U5 decode: PER with PNB and BKER, MER1 or MER2 a bank, both the two banks. */
  template <typename Field>
  [[nodiscard]] static auto decode_erase(Field const& field) -> erase_command
  {
    return u5_flash::decode_erase(field);
  }

  /**
   * @brief Encodes host option bytes into the programmed FLASH_OPTR, RM0351 3.7.8, the other
   *        wrp_registers at their production values: `swap_bank` sets BFB2 and boots from the
   *        bank 2 base, `dualbank` false clears DUALBANK on a flash of 512 KB or less. Every
   *        other field refused when it is not its default, as `option_bytes.<field>`.
   * @param flash_size Bytes of the main memory.
   * @param wanted Option bytes the machine boots with.
   * @return The words and the boot address, or the refusal.
   */
  [[nodiscard]] static auto encode_options(
      flash_variant,
      std::uint32_t       flash_size,
      option_bytes const& wanted)
      -> std::expected<option_words<option_registers.size(), wrp_registers.size()>, option_refusal>;
};

static_assert(names_every_role(l4_set_fields));
static_assert(names_every_role(l4_unit_fields));
static_assert(flag_matches_roles(l4_set_fields, l4_flash::burst_write, {set_role::burst}));
static_assert(flag_matches_roles(
    l4_set_fields,
    l4_flash::row_bytes != 0,
    {set_role::fast_program, set_role::miss_error, set_role::fast_error}));
static_assert(flag_matches_roles(
    l4_set_fields,
    l4_flash::force_write,
    {set_role::force_write, set_role::strobe_error, set_role::inconsistency_error}));
static_assert(flag_matches_roles(
    l4_set_fields,
    not l4_flash::force_write,
    {set_role::size_error, set_role::alignment_error, set_role::program_error}));
static_assert(flag_matches_roles(
    l4_set_fields,
    l4_flash::erase_by_page,
    {set_role::page_erase, set_role::page, set_role::bank1_erase, set_role::bank2_erase}));
static_assert(flag_matches_roles(
    l4_set_fields,
    l4_flash::summary_error,
    {set_role::operation_error, set_role::error_irq}));
static_assert(flag_matches_roles(l4_unit_fields, l4_flash::option_load, {unit_role::option_load}));
static_assert(flag_matches_roles(
    l4_set_fields,
    l4_flash::per_error_irq,
    {set_role::protection_irq, set_role::sequence_irq, set_role::strobe_irq,
     set_role::inconsistency_irq}));
static_assert(flag_matches_roles(
    u5_set_fields,
    u5_flash::read_protection,
    {set_role::read_error, set_role::read_irq}));
static_assert(flag_matches_roles(
    h5_set_fields,
    h5_flash::read_protection,
    {set_role::read_error, set_role::read_irq}));
static_assert(flag_matches_roles(
    l4_set_fields,
    l4_flash::read_protection,
    {set_role::read_error, set_role::read_irq}));

/**
 * @brief FLASH interface of the STM32U5, RM0456 section 7, and of the STM32H5, RM0481 section 7:
 *        the Non-secure register set, and under TrustZone the Secure register set, page
 *        security, HDP and page privilege. The traits give the role names, the register
 *        sets, the program, buffer and page sizes, the erase decode, the latency table, the
 *        ECC address, the option registers and their encoding, and the capability flags.
 *        u5_flash holds the STM32U5 values below, h5_flash the STM32H5 ones of the last
 *        section.
 *
 * Unlock, RM0456 7.3.5: KEY1 then KEY2 in FLASH_NSKEYR clears FLASH_NSCR.LOCK, any other write
 * is a bus error and keeps FLASH_NSCR locked until the next reset. A key write while unlocked
 * counts as a wrong sequence. FLASH_NSCR ignores writes while locked.
 *
 * Option unlock, RM0456 7.4.2: OPTLOCK is 1 at reset. With LOCK clear, OPTKEY1 then OPTKEY2 in
 * FLASH_OPTKEYR clear it. Any other write to FLASH_OPTKEYR, a key while LOCK is set or OPTLOCK is
 * clear included, returns a bus error and locks the sequence until the next reset, and OPTLOCK,
 * once set, stays set until then. RM0456 states the bus error for FLASH_NSKEYR only, RM0481
 * states it for FLASH_OPTKEYR too, and the model follows it. OPTLOCK is set-only, and setting
 * LOCK sets it. While OPTLOCK is set, OPTSTRT and OBL_LAUNCH ignore writes and the option
 * registers keep their value.
 *
 * Write protection, RM0456 7.6.1 and 7.9.19 to 7.9.24: FLASH_WRP1AR, FLASH_WRP1BR, FLASH_WRP2AR
 * and FLASH_WRP2BR hold UNLOCK in bit 31, PEND in bits 23:16 and PSTRT in bits 7:0, the fields as
 * wide as the SECWM fields of the part. Other bits read 1. The production value has PSTRT at the
 * field maximum and PEND at 0, which protects nothing: 0xFF80FFFF on the STM32U575. Writes
 * are stored while OPTLOCK is clear and ignored while it is set. OPTSTRT, with OPTLOCK clear and
 * no PGSERR or OPTWERR set, programs the four registers as the option bytes. A register whose
 * programmed UNLOCK is 0 cannot change, and one such change discards the whole modification,
 * reloads the registers from the programmed words and sets OPTWERR. The programmed words survive
 * every reset and the snapshot holds them. OPTSTRT completes at once, with no BSY. A page of bank
 * x, the bank number following SWAP_BANK, lies in area A or B of that bank when PSTRT <= page <=
 * PEND. A store, page erase, bank erase or mass erase that reaches such a page sets WRPERR in its
 * register set, drops the store and erases nothing. A power-on, brown-out or option byte loader
 * reset loads the programmed words into the protection and the WRP registers, RM0456 7.4.2. Any
 * other reset keeps the loaded words and resets the registers to them. OBL_LAUNCH, with OPTLOCK
 * clear, clears itself and requests an option byte loader reset, reset_kind::option_load, which
 * sets RCC_CSR.OBLRSTF and loads the registers from the programmed words. OPTSTRT programs the WRP
 * registers only: FLASH_OPTR, the boot addresses and the SECWM registers keep the machine's
 * option bytes, and a write to one of them that differs from the loaded word logs a
 * model_warning once at the next OPTSTRT.
 *
 * Program, RM0456 7.3.7: with PG set, a 32-bit store at a quad-word address opens the write
 * buffer and sets WDW, the fourth word of that quad-word launches the program, BSY is set for
 * flash_options::quad_word_program, then the 16 bytes are written. With BWR also set when the
 * first word is stored, the buffer collects a burst of 8 quad-words: the first word at a 128-byte
 * address, the 31 others at consecutive addresses, then one program of the 128 bytes holds BSY
 * for flash_options::burst_program. RM0456 leaves a BWR change while the buffer fills
 * undefined: the mode of the first word holds until the buffer launches or is flushed. Erase,
 * RM0456 7.3.6: STRT with PER erases the page PNB of the bank BKER, with MER1 and MER2 one or both
 * banks, BSY set for the flash_options time, then the range reads 0xFF and STRT clears. EOP is set
 * at the end only with EOPIE. Geometry: without option bytes the model uses the production
 * FLASH_OPTR value 0x1FEFF8AA, RM0456 7.9.13: DUALBANK = 1, SWAP_BANK = 0, bank 2 at the flash
 * base plus half its size, 8 Kbyte pages. With flash_options::option_bytes, SWAP_BANK = 1 puts
 * bank 2 at the flash base and bank 1 at half its size, for BKER, MER1, MER2 and BK_ECC. A PNB at
 * or above the pages of a bank, which RM0456 leaves undefined, erases nothing, sets no flag and
 * logs a model_warning once, and raises model_error under strict_peripherals.
 *
 * Option bytes, RM0456 7.9.13 to 7.9.22: without flash_options::option_bytes, FLASH_OPTR,
 * FLASH_NSBOOTADDxR, FLASH_SECBOOTADD0R and FLASH_SECWMxRy are the description's registers, which
 * firmware writes as storage. A TrustZone machine without option bytes is refused at
 * construction, key `option_bytes`, since its page security would have no watermark. With them,
 * every reset loads the encoded option bytes into those registers, and writes are ignored.
 * Without them the registers also ignore writes while OPTLOCK is set. FLASH_OPTR reads the
 * production value with TZEN, DUALBANK and SWAP_BANK replaced. FLASH_NSBOOTADD1R reads its
 * production value 0x0BF9007F. Reserved bits read their production values, and so do the bits of a
 * SECWMx_PSTRT, SECWMx_PEND or HDPx_PEND field above the part's 7 bits, 5 on the STM32U535 and
 * U545, 8 on the U59x, U5Ax, U5Fx and U5Gx: FLASH_SECWM1R1 reads 0xFFFFFF80 for the whole bank on
 * the U575. Deviation on the U535 and U545: FLASH_SECWMxR1 reads 0xFFFFFFE0 for the whole bank,
 * bits 7:5 set above the 5-bit fields, where RM0456 7.9.17 and 7.9.21 give 0xFFFFFF80. The CMSIS
 * header masks the fields with 0x1F, and every other U535 row of those registers sets bits 7:5, so
 * the RM0456 value reads as the U575 row repeated. A whole-bank area encodes PSTRT = 0 and PEND =
 * the field maximum, RM0456 Table 58, no area PSTRT = the field maximum and PEND = 0, Table 61.
 * With TZEN = 0, FLASH_SECBOOTADD0R and FLASH_SECWMxRy are secure registers and read as zero,
 * RM0456 7.5.1. The checks, all made before the machine is built: watermark and HDP pages inside
 * the bank, an HDP area starting at the first page of its secure area and ending inside it, RM0456
 * Table 60, boot addresses aligned to 128 bytes. RM0456 Table 27 allows any boot address at RDP
 * level 0, so no range is checked. DUALBANK = 0, the single-bank organization, is not modelled and
 * refused.
 *
 * Errors, RM0456 7.3.9: PGSERR, SIZERR, PGAERR and PROGERR as its list states. For PROGERR the
 * 7.3.9 list wins over the FLASH_NSSR bit text, which accepts all-zero data over an all-zero
 * target: the model refuses it. A burst is checked per quad-word and programs nothing when one
 * of its 8 quad-words fails. Every error aborts the operation and flushes the write buffer.
 * With ERRIE an error also sets OPERR. FLASH_IRQn follows EOP with EOPIE and OPERR with ERRIE.
 * HSI16 is kept on while PG or STRT is set in either register set, through the RCC model.
 *
 * TrustZone, RM0456 7.5 and 7.7. With TZEN = 0 FLASH_SECKEYR, FLASH_SECSR, FLASH_SECCR,
 * FLASH_SECyBBRx and FLASH_SECHDPCR read as zero and ignore writes, RM0456 7.5.1,
 * FLASH_PRIVCFGR stays the description's storage, and FLASH_PRIVyBBRx gates unprivileged
 * accesses as the privileged pages rule below states. For it the model installs a memory filter
 * for the flash: a CPU block transfer such as exception stacking moves word by word through it,
 * every MMIO access asks it for a verdict, every engine TLB fill of RAM or flash asks it for the
 * page, and every FLASH_PRIVyBBRx change drops the engine's page verdicts. With TZEN = 1:
 * - The Secure set FLASH_SECKEYR, FLASH_SECCR and FLASH_SECSR works as the Non-secure one, with
 *   its own key sequence and lock, RM0456 7.3.5. One operation engine and one write buffer serve
 *   both sets: BSY and WDW read the same in both status registers. A program belongs to the set
 *   of the store's transaction, its first word fixing it for the buffer. RM0456 does not say what
 *   a store of the other set does to a filling buffer: the model sets PGSERR in the store's set
 *   and flushes the buffer. An erase belongs to the set whose STRT
 *   started it. Errors, EOP and OPERR go to the set of the operation, RM0456 7.3.9, and
 *   FLASH_S_IRQn follows the Secure EOP with EOPIE and OPERR with ERRIE, Table 78. A Secure
 *   access that sets the Non-secure STRT is a Non-secure PGSERR. An error of one set never ends
 *   an operation of the other: it sets its flags and leaves the running operation, its buffer
 *   and BSY alone.
 * - A page is Secure inside the SECWMx area of its bank or with its SECyBBRx bit set, RM0456
 *   7.5.2 and 7.5.4, banks following SWAP_BANK, 7.5.8. It is in the HDP area while HDPxEN is set,
 *   HDPx_ACCDIS is set and it lies from SECWMx_PSTRT to HDPx_PEND, 7.5.3. It is privileged with its
 *   PRIVyBBRx bit set, 7.5.6. The GTZC memory filter reads the same policy: the HDP area reads
 *   zero to every load and refuses every fetch, a privileged page does so to unprivileged
 *   accesses. Deviation: RM0456 Table 73 gives an unprivileged fetch of a privileged page zeros,
 *   the model a BusFault, as for an MPCBB block.
 * - A store whose transaction security differs from its page, into the HDP area, or
 *   unprivileged into a privileged page is dropped with WRPERR in its set, Tables 68 and 73. A
 *   page, bank or mass erase covering such a page, judged by the set and the privilege of the
 *   STRT write, erases nothing and sets WRPERR, Tables 68, 70 and 74: a bank that mixes Secure
 *   and Non-secure pages is refused whole. A security mismatch also raises the TZIC `FLASHIE`
 *   event.
 * - A Non-secure access to a Secure register reads zero, drops the write and raises the TZIC
 *   `FLASH_REGIE` event, an unprivileged one with SPRIV, or to a Non-secure register with
 *   NSPRIV, reads zero and drops the write, RM0456 Table 72. Only the registers the model serves
 *   follow NSPRIV: the rest of the block stays storage. SECyBBRx reads in any state, takes a
 *   Secure write, a Non-secure one being dropped with `FLASH_REGIE`, and from an unprivileged
 *   Secure write only the bits whose page is unprivileged, Table 75. PRIVyBBRx reads in any
 *   state, takes a privileged write only, and from a Non-secure one only the bits of Non-secure
 *   pages, Table 76. FLASH_PRIVCFGR takes NSPRIV from a privileged write and SPRIV from a Secure
 *   privileged one, 7.9.32. FLASH_SECHDPCR bits are set-only, cleared by every reset.
 * - A write that changes SECyBBRx, PRIVyBBRx or FLASH_SECHDPCR drops the engine's page verdicts
 *   and ends the engine run after the instruction, a reset or a restore drops them too. SECCR.INV
 *   inverts the flash security state of Table 62, Secure when a page is Secure, which the RCC
 *   FLASHEN and FLASHSMEN bits follow, RM0456 7.5.5.
 * - Deviation from RM0456 3.5.5: it calls a bank secure when one page is secure, which would let
 *   a Secure bank erase run over a mixed bank. The model follows Table 70 and refuses it whole.
 *
 * OTP, RM0456 7.3.7 and Table 71: the 512 bytes at 0x0BFA0000 and their Secure alias at
 * 0x0FFA0000 program through the FLASH interface like the main memory. With PG set, a Non-secure
 * quad-word store sequence, or a burst of 8 quad-words, programs a quad-word that reads all 0xFF
 * for the quad-word time. A quad-word with any bit at 0 sets PROGERR, also for zero data, and
 * keeps its bytes. SIZERR, PGAERR and PGSERR apply as in the main memory, and no erase reaches the
 * OTP area. With TrustZone a Secure store sets the Secure WRPERR and raises the TZIC `FLASHIE`
 * event, and writes nothing. A store to the 512 bytes past the OTP area, in the 1 KB of each OTP
 * region, sets the Non-secure WRPERR and writes nothing, inferred. A burst over a programmed
 * quad-word sets PROGERR and programs none of its 8 quad-words, and the times are those of the
 * main memory, as DS13737 has no OTP row, inferred. A power cut during an OTP program tears the
 * quad-word as in the main memory, and a CPU or DMA load of it is a double error with BK_ECC 0 and
 * ADDR_ECC the quad-word's byte offset in the OTP area, inferred.
 *
 * Latency, RM0456 7.3.3: FLASH_ACR.LATENCY is compared with Table 54, or Table 55 with LPM set,
 * for HCLK and the voltage range PWR_SVMSR.ACTVOS applies, on a FLASH_ACR write, an HCLK change
 * and a range change. Silicon refuses nothing and reads wrong data with too few wait states, so
 * a violation logs a model_warning once per HCLK, range and LATENCY since power-on or the last
 * restore, naming its trigger. Under strict_peripherals every violation logs it and raises
 * model_error, which a violation found in an RCC or PWR event carries out of the run. Without a
 * PWR model the range is taken as range 1, the most permissive, so no violation is invented. A
 * correct RM0456 10.5.4 sequence never violates the table at those points.
 *
 * Deviations: a store into flash while BSY is set stalls the bus on silicon until BSY clears.
 * The model lets the store complete at once and applies it by the rules above when BSY clears,
 * with the PG and BWR bits FLASH_NSCR held when the store was made, as the stalled bus would
 * have seen them. A store from a DMA channel instead takes the PG and BWR bits FLASH_NSCR holds
 * when BSY clears, since silicon stalls the channel and not the CPU, which can still write
 * FLASH_NSCR meanwhile. The next instructions run earlier than on silicon. The held stores have no
 * bound: a store stream during a 195 ms bank erase keeps every word until the erase ends. Code
 * fetches from a bank being erased or programmed also stall on silicon, RM0456 7.3.10, the model
 * keeps executing without a stall. STRT written while BSY is set, which RM0456 leaves undefined, is
 * ignored: STRT stays set and no flag is raised.
 *
 * Power cut: RM0456 7.3.11 leaves the contents of a program or erase cut in flight undefined. The
 * model applies a deterministic stand-in that depends only on the virtual time of the cut, not
 * a behaviour of silicon. Of the `n` quad-words of the operation, the first
 * `floor(n * elapsed / duration)` are done. For a program the next quad-word is torn: its first
 * 8 data bytes are ANDed into the old bytes, its last 8 keep theirs, the rest keep their old
 * bytes. A program that would set PROGERR at its end changes nothing. For an erase the done
 * quad-words read 0xFF, the next one keeps its old bytes and is torn unless they are all 0xFF,
 * the rest keep theirs. Torn quad-words are kept across every reset and in the snapshot, and only
 * an erase that covers one clears it. A program into a range holding a torn quad-word sets
 * PROGERR, RM0456 7.3.12. A partly filled write buffer is dropped. A reset of any kind outside
 * `power_cycle()`, a power-on reset or one a model requests included, still drops the operation
 * in flight.
 *
 * ECC, RM0456 7.3.2 and 7.9.11: a CPU or DMA load that reaches a torn quad-word, through either
 * flash alias, is a double error. With ECCD and ECCC clear it sets ECCD, BK_ECC to the bank
 * and ADDR_ECC to the quad-word's offset in its bank, and drives the NMI input. Once ECCD or
 * ECCC is set, a new error updates nothing. The NMI input stays active while ECCD is set, so a
 * handler that never clears ECCD is entered again on its return. Writing 1 to ECCD or ECCC
 * clears it, ECCIE is stored, the other fields are read-only. Every reset kind clears
 * FLASH_ECCR and lowers the NMI input, the torn quad-words stay. Deviations: host and debugger
 * reads, instruction fetches and vector table reads never detect an error, where silicon
 * raises the NMI on a debugger read too. ECCC is never set, as no single error is modelled, and
 * ECCIE has no effect. The model keeps no read buffer, so every load of a torn quad-word reports
 * once the flags are clear, where the 7.3.2 note lets a repeated read of a buffered line report
 * nothing.
 *
 * STM32H5, h5_flash, RM0481 section 7. The rules above hold with these differences:
 * - Program, RM0481 7.3.5: one 128-bit write buffer takes 8-, 16- and 32-bit stores into one
 *   flash word. WBNE is set while it fills, a full buffer starts the program, BSY set for
 *   flash_options::quad_word_program. A second store to a byte sets STRBERR, a store into another
 *   flash word sets INCERR, a store with PG clear or with SER, BER or MER set sets PGSERR, and
 *   each flushes the buffer and writes nothing, RM0481 7.9. A 16-bit store while WBNE is set
 *   fills the buffer like a word store, as measured on an STM32H573. FW programs a partly
 *   filled buffer with its unwritten bytes at 0xFF, and does nothing for a buffer of 0xFF bytes. A
 * program over a word that is not erased writes the data as given.
 * - Erase, RM0481 7.3.6: STRT with SER erases sector SNB of the physical bank BKSEL, with BER
 *   that bank, with MER both banks. STRT with none or more than one of them is PGSERR, 7.9.4.
 * - EOP sets at the end of every operation. FLASH_NSSR and FLASH_SECSR are read-only:
 *   FLASH_NSCCR and FLASH_SECCCR clear their flags through the description's cross rules,
 *   7.11.13 and 7.11.14. FLASH_IRQn follows EOP with EOPIE,
 *   WRPERR, PGSERR, STRBERR and INCERR each with its own enable, and OPTCHANGEERR with
 *   OPTCHANGEERRIE, 7.11.11.
 * - Option unlock, 7.4.3 and 7.11.8: OPTLOCK and OPTSTRT are bits 0 and 1 of FLASH_OPTCR, and
 *   the OPTKEYR sequence works with FLASH_NSCR locked. FLASH_OPTCR and the _PRG registers ignore
 *   writes while OPTLOCK is set. OPTSTRT programs FLASH_WRP1R_PRG and FLASH_WRP2R_PRG and loads
 *   them into FLASH_WRP1R_CUR and FLASH_WRP2R_CUR at once, with no BSY. Bit N of a WRPSG word
 *   protects sectors 4N to 4N+3 of its bank when 0, 7.11.35. The other _PRG registers are
 *   storage and log a model_warning once at the next OPTSTRT. No option byte loader reset.
 * - Option bytes, 7.4 and 7.11.19 to 7.11.52: every reset loads the encoded option bytes into
 *   FLASH_OPTSR_CUR, FLASH_OPTSR2_CUR, FLASH_NSBOOTR_CUR, FLASH_SECBOOTR_CUR, FLASH_SECWMxR_CUR
 *   and FLASH_HDPxR_CUR, from the delivery values of Table 55: TZEN 0xB4 or 0xC3, boot
 *   addresses with their locks at 0xC3, a whole-bank watermark as STRT 0 END 0x7F, no area as
 *   STRT 0x7F END 0, no HDP area as STRT 1 END 0. Without option bytes the eight registers
 *   reset to those delivery values of the description. FLASH_OPTCR.SWAP_BANK
 *   reads SWAP_BANK. The checks: sectors inside the bank, boot addresses aligned to 256 bytes,
 *   DUALBANK set. With TZEN = 0xC3, with or without option bytes, FLASH_SECBOOTR_CUR,
 *   FLASH_BOOTR_PRG, FLASH_SECWM1R_PRG, FLASH_SECWM2R_PRG and the Secure set read zero and
 *   ignore writes, 7.6.1.
 * - TrustZone, 7.6.1 to 7.6.4: a sector is Secure inside FLASH_SECWMxR_CUR, SECWMx_STRT to
 *   SECWMx_END, or with its FLASH_SECBBxRy bit set, 32 sectors per register and 4 registers per
 *   bank, and privileged with its FLASH_PRIVBBxRy bit set. The HDP area of a bank is
 *   FLASH_HDPxR_CUR, HDPx_STRT to HDPx_END, independent of the watermark. The SBS HDPL level
 *   closes it, Table 63: at HDPL 2 from HDPx_STRT to HDPx_END, at HDPL 3 from the lower of the
 *   two to HDPx_END plus the HDPx_EXT sectors of FLASH_HDPEXTR. FLASH_HDPEXTR fields only grow
 *   and ignore writes at HDPL 3, 7.11.18. A closed sector reads zero and refuses every fetch, as
 *   the U5 HDP area does, Table 64.
 * - HDP without TrustZone, 7.6.2 and Table 63, and Table 72 note 1: with machine option bytes
 *   and TZEN = 0xC3 the HDP areas close by HDPL as above. A load of a closed sector reads zero
 *   and a fetch from it is a BusFault, and a program or erase of it sets WRPERR in FLASH_NSSR.
 *   The watermark and the FLASH_SECBBxRy bits take no part there.
 * - Without TrustZone, with or without option bytes, the model installs a memory filter for the
 *   flash, which applies the closed HDP areas and the privileged sectors of 7.6.4. With the
 *   filter installed, a CPU block transfer such as exception stacking and unstacking moves word
 *   by word through the filter, every MMIO access asks it for a verdict, every engine TLB fill of
 *   RAM or flash asks it for the page, and every FLASH_PRIVBBxRy change drops the engine's page
 *   verdicts.
 * - ECC, 7.9.10: ECCD and its record are in FLASH_ECCDETR, ADDR_ECC the 128-bit word index in
 *   the bank, and clearing ECCD clears the record. ECCC is in FLASH_ECCCORR.
 * - Latency: RM0481 Table 48 per VOS level, with no LPM. No oscillator is held for programming.
 *   WRHIGHFREQ is compared with the same table at an erase START and at a store with PG set, one
 *   model_warning per HCLK, range and value since the last restore, model_error under
 *   strict_peripherals.
 * - Timings default to DS14121 Rev 5 Table 52, h5_flash_timing.
 * - OTP, RM0481 7.3.7 and 7.3.9: a 16-bit or 32-bit store to 0x08FFF000 to 0x08FFF7FF with PG set
 *   programs one or two half-words of 16 bits, with no write buffer, for the quad_word_program time
 *   per half-word, DS14121 Table 52 states 31 us for 16 bits, the 32-bit double is inferred. A
 *   byte store is a bus error, RM0481 Table 81 footnote 1 and 7.3.9, where 7.3.7 says
 *   byte writes are ignored. A store at an odd address is a bus error, inferred. A store with PG
 *   clear, with SER, BER or MER set, with an error flag pending or while the main write buffer is
 *   open sets PGSERR and writes nothing, 7.9.4, the open buffer rule stated for a 16-bit store and
 *   inferred for a 32-bit one. A Secure store sets the Secure WRPERR and attempts the ILAFM event,
 *   Table 81 and 7.9.11. A half-word is programmed when firmware programmed it or it reads other
 *   than 0xFFFF, inferred. A program of a programmed half-word writes the old data ANDed with
 *   the new and marks the half-word ECC-bad, inferred, the data and the mark are the model's
 *   reading of "an ECC error is generated and is therefore not supported" in 7.3.9. A CPU or DMA
 *   load of an ECC-bad or virgin half-word sets ECCD, OTP_ECC and FLASH_ECCDR and takes the NMI
 *   unless SBS_ECCNMIR masks it, ADDR_ECC from 0x700 inferred, and a power cut tears the
 *   half-word in flight, inferred.
 *
 * The STM32L47x/L48x, RM0351 section 3, through l4_flash: one register set, FLASH_KEYR, FLASH_CR
 * and FLASH_SR, no TrustZone and no block registers.
 * - Unlock, 3.3.5 and 3.4.2: as the U5, FLASH_OPTKEYR with LOCK clear. A wrong option key is a
 *   bus error and keeps OPTLOCK set until reset, inferred from the U5 rule, RM0351 3.7.6 states
 *   the lock only.
 * - Program, 3.3.7: with PG set, the second 32-bit store of a double word launches it for
 *   flash_options::quad_word_program, a double word that does not read 0xFFFFFFFF sets PROGERR
 *   unless the data is zero, which programs over any double word. No burst, no WDW.
 * - Erase, 3.3.6: PER with PNB and BKER, 2-Kbyte pages, MER1 and MER2. A PNB at or above the
 *   pages of a bank erases nothing as on the U5.
 * - Fast programming, 3.3.7: with FSTPG set, with or without PG, each double word programs for
 *   l4_flash::row_program / 32, 59.69 us from the DS10198 Table 63 row time, where RM0351 3.3.7
 *   gives about 20 us between double words. BSY stays set from the first double word to the
 *   32nd, and EOP sets only after the 32nd. A double word stored while one programs waits for
 *   it. A double word outside the row of the first or not above the last is PGAERR, a byte or
 *   half-word SIZERR, a protected one WRPERR, each with FASTERR, inferred for the first store
 *   of a row. A double word that is not complete when the one before it ends sets MISERR and
 *   FASTERR. FSTPG set for 7 ms sets FASTERR, the count restarting at each FSTPG 0 to 1, and a
 *   store after it sets PGSERR, inferred. An error ends the row, the double words before it
 *   stay programmed. A CPU or DMA load of the bank under a row ends the row with no flag, the
 *   double word in flight and the rest not programmed, inferred, and logs one warning per
 *   machine life, model_error under strict_peripherals. Inferred: a fast double word clears the
 *   bits it programs over any content, with no PROGERR.
 * - Fast programming prerequisites, 3.3.7: a row started on a bank with no MER1, MER2 or mass
 *   erase since the last reset, or with HCLK below 8 MHz, programs, and logs one warning per
 *   machine life for each rule, model_error under strict_peripherals. RM0351 sets PGSERR
 *   without the mass erase. The tracking from the last reset is inferred.
 * - Errors, 3.7.5: PROGERR, WRPERR, PGAERR, SIZERR and PGSERR as on the U5, OPERR with ERRIE.
 *   OPTVERR stays 0.
 * - Power cut and ECC, 3.3.2 and 3.7.7: the U5 rules above per double word. A cut tears the
 *   double word in flight, its first 4 data bytes ANDed into the old bytes and its last 4 kept.
 *   ADDR_ECC is its byte offset in its bank, BK_ECC its bank. FLASH_ECCR keeps ADDR_ECC and
 *   BK_ECC when ECCD is cleared. SYSF_ECC stays 0.
 * - FLASH_ACR, 3.7.1: LATENCY against Table 11 for HCLK and the PWR voltage range. RUN_PD takes
 *   a write only after PDKEY1 then PDKEY2 in FLASH_PDKEYR, 3.7.2. The pair unlocks the next
 *   FLASH_ACR write only and any other key restarts the sequence, both inferred. A CPU or DMA
 *   write after the pair that sets RUN_PD logs one warning per machine life, model_error under
 *   strict_peripherals with FLASH_ACR kept. PRFTEN, ICEN, DCEN, ICRST, DCRST and SLEEP_PD are
 *   storage.
 * - Option bytes, 3.4: FLASH_OPTR, FLASH_PCROP1SR, FLASH_PCROP1ER, FLASH_WRP1AR,
 *   FLASH_WRP1BR and their bank 2 registers are the U5 WRP registers above, without UNLOCK.
 *   Writes are stored while OPTLOCK is clear, reserved bits keep their production value, and
 *   writes while OPTLOCK is set are ignored, inferred. OPTSTRT, with OPTLOCK clear and no error
 *   pending, programs all nine at once with no BSY. A power-on, brown-out or option byte loader
 *   reset loads them, every other reset puts the loaded words back in the registers, 3.4.2.
 *   The production values of 3.4.1 hold at construction: FLASH_OPTR 0xFFEFF8AA, RDP level 0.
 *   The construction and every OPTSTRT write the programmed words into the option byte area
 *   of Table 13, bank 1 from 0x1FFF7800 and bank 2 from 0x1FFFF808, each double word the word
 *   and its complement. The Unused fields hold the register's reserved bits and their
 *   complement, and the double word at 0x1FFFF800 stays erased, both inferred.
 *   WRPxy_STRT to WRPxy_END of the loaded words protect their pages of bank x, 3.5.3: a store,
 *   page erase or bank erase that reaches one sets WRPERR. OPTR, PCROP and RDP have no other
 *   effect. OBL_LAUNCH with MSI at 8 MHz or more logs one warning per machine life,
 *   model_error under strict_peripherals with FLASH_CR kept, ES0250 2.2.23, and loads the
 *   option bytes.
 * - Host option bytes, l4_encode_options(): flash_options::option_bytes replace the programmed
 *   and loaded FLASH_OPTR at construction, the option byte area with it. `swap_bank` sets BFB2
 *   and the core boots from the bank 2 base at that address whatever bank 2 holds, the banks
 *   keep their addresses, a popcorn rule where the AN2606 Figure 102 boot loader checks the
 *   first word of each bank and swaps them. `dualbank` false clears DUALBANK on a flash of
 *   512 KB or less. RDP and the other user option bits keep their production values, firmware
 *   programs them with OPTSTRT.
 * - Read protection, 3.5.1: the loaded RDP gives level 0 for 0xAA, 2 for 0xCC, 1 otherwise, from
 *   FLASH_OPTR alone. read_protection_filter makes a DAP access, a filtered debugger access, to
 *   the main memory, the OTP area or SRAM2 a bus error at level 1, inferred for the OTP area
 *   and SRAM2 from Table 15, and every DAP access a bus error at level 2. CPU, DMA and
 *   unfiltered debugger accesses run at every level, the boot from flash user mode. At level 2
 *   OPTSTRT sets WRPERR and puts the programmed words back, inferred. OPTSTRT from level 1 with
 *   RDP 0xAA erases the flash at once, inferred: both banks with PCROP_RDP set, the PCROP words
 *   programmed to their production values, or with PCROP_RDP clear every page of a bank but
 *   those holding part of its PCROP area, an END below STRT defining none (inferred), a bank
 *   with no area erased whole (inferred), the PCROP words kept. It then calls every
 *   read_protection_listener peer for the SRAM2 and backup register erase. The new level loads
 *   at the next option byte load.
 * - PCROP, 3.5.2: the loaded area of each bank, STRT x 8 to (END + 1) x 8. A CPU, DMA or DAP
 *   load from it reads 0, inferred, and sets RDERR, which raises FLASH_IRQn with RDERRIE, 3.6.
 *   A DAP store is dropped, a fetch runs. A program in it, an erase of a page holding part of
 *   it and the erase of its bank set WRPERR, the bank rule inferred. An OPTSTRT that clears or
 *   shrinks an area keeps that bank's PCROP words.
 * - OTP, 3.3.1: a double word of the OTP area programs once under the OTP rule of the U5 above,
 *   per double word, a later program sets PROGERR, also with zeros, inferred flag. A store to the
 *   rest of the information block, and a FSTPG store to the OTP area, set WRPERR, inferred. A
 *   power cut during an OTP program tears the double word, a CPU load of it sets ECCD with BK_ECC
 *   0 and ADDR_ECC the byte offset from 0x1FFF7000, inferred.
 * - DUALBANK, 3.7.8: on a part of 512 KB or less a loaded DUALBANK 0 makes one bank of the whole
 *   flash. A bank 2 page erase or MER2 alone erases nothing, warns once and raises under
 *   strict_peripherals, inferred.
 * - Timings default to DS10198 Rev 11 Table 63, l4_flash_timing.
 *
 * @limits flash FLASH
 *
 * @group u5,h5 unmodelled "Not modelled"
 * - Single ECC errors. ECCC never sets and ECCIE has no effect.
 *
 * @group u5,h5 deviation "Differs from RM0456 and RM0481"
 * - An unprivileged fetch of a privileged page or sector is a BusFault, with TrustZone on and
 *   off. RM0456 Table 73 and RM0481 Table 66 give zeros.
 *
 * @group u5 rule "Privileged pages, RM0456 7.5.6"
 * With TZEN = 0 and 1, an unprivileged load of a page with its FLASH_PRIVyBBRx bit set reads zero.
 * An unprivileged CPU or DMA store into it is dropped with WRPERR, also a store held while BSY is
 * set, and a page, bank or mass erase covering such a page started by an unprivileged STRT write
 * erases nothing and sets WRPERR, Tables 73 and 74. An unprivileged write of FLASH_PRIVyBBRx is
 * dropped, Table 77 with TZEN = 0 and Table 76 with TZEN = 1. Table 73 note 1 and Table 74 note 1
 * put the security firewall before the privilege check only when TZEN = 1, and 3.6.3 keeps the
 * privileged isolation with TZEN = 0. The rule needs no machine option bytes.
 *
 * @group u5 rule "OTP, RM0456 7.3.7 and Table 71"
 * - A Non-secure quad-word program or burst of 8 quad-words to 0x0BFA0000 to 0x0BFA01FF programs
 *   a quad-word that reads all 0xFF, RM0456 7.3.7 and 7.3.9, and its alias at 0x0FFA0000 reaches
 *   the same bytes. BSY is held for the quad-word time.
 * - A quad-word with any bit at 0 sets PROGERR, also for zero data, and keeps its bytes. SIZERR,
 *   PGAERR and PGSERR apply as in the main memory. No erase reaches the OTP area, 7.3.9.
 * - With TrustZone a Secure store sets the Secure WRPERR, raises the TZIC `FLASHIE` event and
 *   writes nothing, Table 71.
 * - A store to the 512 bytes past the OTP area in the 1 KB OTP region sets the Non-secure WRPERR
 *   and writes nothing, inferred.
 * - A burst over a programmed quad-word sets PROGERR and programs none of its 8 quad-words, and
 *   the quad-word and burst times are those of the main memory, as DS13737 has no OTP row,
 *   inferred.
 * - A power cut during an OTP program tears the quad-word as in the main memory. A CPU or DMA
 *   load of it sets ECCD with BK_ECC 0 and ADDR_ECC the byte offset in the OTP area, inferred.
 *
 * @group u5 deviation "Differs from RM0456"
 * - OPTSTRT programs the FLASH_WRPxyR registers only and completes at once, with no BSY. The
 *   protection follows OBL_LAUNCH, a power-on or a brown-out reset. FLASH_OPTR, the boot addresses
 *   and the SECWM registers keep the machine's option bytes, and a write to one of them logs a
 *   warning once at the next OPTSTRT.
 * - A store while BSY is set completes at once and is applied when BSY clears. Silicon stalls the
 *   bus until then.
 * - Host and debugger reads, instruction fetches and vector table reads never detect an ECC error.
 * - A Secure bank erase over a bank with mixed pages is refused whole, by Table 70, not by 3.5.5.
 *
 * @group h5 unmodelled "Not modelled on the STM32H5"
 * - OBK key storage, the high-cycle data area and read-only area programming. Their registers
 *   are storage.
 * - FLASH_OPSR is storage and never reports an interrupted operation.
 * - The effect of FLASH_ACR.WRHIGHFREQ on programming: a program or erase takes its datasheet time
 *   whatever the delay. A WRHIGHFREQ below RM0481 Table 48 for the current HCLK and voltage range
 *   warns once per HCLK, range and value at an erase START or a store with PG set, and raises a
 *   model error under `strict`. LATENCY is checked against the same table.
 *
 * @group h5 rule "HDP areas"
 * The HDP area of each bank closes by the SBS HDPL level of RM0481 Table 63, with TrustZone on and
 * off, RM0481 7.6.2 and Table 72 note 1. A closed sector reads zero to a load, a fetch from it is a
 * BusFault, and a program or erase of it sets WRPERR, Table 64. FLASH_HDPEXTR extends the area at
 * HDPL 3. Without TrustZone the rule needs machine option bytes, which set the HDP areas.
 *
 * @group h5 rule "Privileged sectors, RM0481 7.6.4"
 * With TrustZone on and off, an unprivileged load of a sector with its FLASH_PRIVBBxRy bit set
 * reads zero. An unprivileged CPU or DMA store into it is dropped with WRPERR, also a store held
 * while BSY is set, and a sector, bank or mass erase covering such a sector started by an
 * unprivileged STRT write erases nothing and sets WRPERR, Tables 66 and 67, whose access columns
 * read "TZ not relevant", and 3.7.2, which keeps the privileged isolation with TrustZone
 * disabled. An unprivileged write of FLASH_PRIVBBxRy is dropped, Table 69 without TrustZone and
 * Table 68 with it. The rule needs no machine option bytes.
 *
 * @group h5 rule "OTP block lock, RM0481 7.11.29 and 7.11.30"
 * - A bit of FLASH_OTPBLR_PRG can be set while FLASH_NSCR.OPTLOCK is clear and its FLASH_OTPBLR_CUR
 *   bit is 0, a bit never clears and a write with OPTLOCK set is ignored, RM0481 7.4. OPTSTRT
 *   latches PRG into FLASH_OTPBLR_CUR, which is read only. A failed OPTSTRT leaves both as they
 *   are.
 * - A 16-bit or 32-bit store to a locked 32-half-word block, 64 bytes from 0x08FFF000, sets WRPERR
 *   and writes nothing, whether the block holds data or not, RM0481 7.3.9. An unaligned 32-bit
 *   store that spans two blocks is refused whole when either is locked, inferred.
 * - Every reset keeps the lock and FLASH_OTPBLR_PRG reads the lock after it, inferred, RM0481 gives
 *   the reset value as 0xXXXXXXXX.
 *
 * @group h5 rule "OTP, RM0481 7.3.9"
 * - A 16-bit or 32-bit store with PG set programs one or two half-words, each store starts a
 *   program. BSY is held for 31 us per half-word, DS14121 Table 52, the 32-bit double inferred.
 * - A byte store is a bus error, Table 81 footnote 1 and 7.3.9. Section 7.3.7 says such writes
 *   are ignored, the model follows the two sections Table 81 names. A store at an odd address is
 *   a bus error, inferred.
 * - A 32-bit store at an offset of 2 in a word programs the two half-words it covers, inferred.
 * - A store with PG clear, with SER, BER or MER set, with an error flag pending or with the main
 *   write buffer open sets PGSERR and writes nothing, 7.9.4. The open buffer is stated for a
 *   16-bit store and inferred for a 32-bit one.
 * - A Secure store sets the Secure WRPERR and attempts the ILAFM event, Table 81 and 7.9.11.
 * - A program of a half-word that is programmed, by firmware or by other data than 0xFFFF, writes
 *   the old data ANDed with the new and marks it ECC-bad, with no flag, inferred.
 * - A CPU, DMA or DAP load of an OTP half-word that is ECC-bad, or never programmed and reading
 *   0xFFFF, sets ECCD, OTP_ECC, BK_ECC 0, ADDR_ECC and FLASH_ECCDR.DATA_ECC with the data read
 *   and raises the NMI, RM0481 7.3.4, 7.3.8, 7.3.9 and 7.9.10. A half-word programmed 0xFFFF or
 *   written by the host reads clean once programmed, and a host write of other data makes it
 *   non-virgin, inferred. ADDR_ECC counts 16-byte units from the 8-KB RO and OTP sector, so the
 *   OTP area gives 0x700 to 0x77F, inferred, Table 88 states the range 0x600 to 0x7FF only. A
 *   load that covers two half-words reports the lower one that qualifies. Once ECCD is set a new
 *   error updates nothing, and writing 1 to ECCD clears OTP_ECC and DATA_ECC with it, DATA_ECC
 *   inferred.
 * - SBS_ECCNMIR.ECCNMI_MASK_EN set stops the NMI of the OTP double error, RM0481 7.9.10 and
 *   14.5.19. ECCD and the record stay set under the mask, and the bit is read when the error
 *   occurs, so a later write does not lower an NMI already raised, both inferred. A torn main
 *   memory word always raises the NMI. Without an SBS model the NMI is not masked.
 * - A power cut during an OTP program programs the half-words done, tears the next one, which
 *   reads the old data ANDed with the new and is marked ECC-bad, and keeps the rest, inferred.
 *
 * @group h5 deviation "Differs from RM0481"
 * - A 64-bit store to the OTP area reaches the model as two 32-bit stores and programs four
 *   half-words, where silicon gives a bus error, Table 81 footnote 1.
 * - A Secure load of the OTP area returns the data where RM0481 Table 81 gives zeros and an
 *   illegal access event, and the ILAFM of a Secure store raises nothing without a TZIC flash
 *   source. An 8-bit or 64-bit load of the OTP area is a bus error on silicon, 7.3.4 step 6, and
 *   returns the data.
 * - OPTSTRT programs FLASH_WRP1R_PRG and FLASH_WRP2R_PRG into the _CUR registers and latches
 *   FLASH_OTPBLR_PRG into FLASH_OTPBLR_CUR at once, with no BSY. The other _PRG registers are
 *   storage, except FLASH_BOOTR_PRG, FLASH_SECWM1R_PRG and FLASH_SECWM2R_PRG, which read 0 and
 *   ignore writes while TrustZone is off. A write to a storage register logs a warning once at the
 *   next OPTSTRT.
 * - Without machine option bytes the OPTSR, OPTSR2, NSBOOTR, SECWM and HDP _CUR registers read the
 *   delivery values of RM0481 Table 55, FLASH_SECBOOTR_CUR reads 0 on the bus while TrustZone is
 *   off, and the WRP _CUR registers read 0xFFFFFFFF. With them every reset loads the encoded
 *   values. FLASH_NSEPOCHR_CUR, FLASH_SECEPOCHR_CUR and the _PRG registers reset to 0.
 * - On the STM32H562, H563 and H573 FLASH_OPTSR_CUR reads the delivery value 0x2D30EDF8 read from
 *   silicon, which differs from RM0481 Table 55 in bit 5. The STM32H523, H533, H543 and H553 read
 *   the Table 55 value.
 * - A program over a word that is not erased writes the new data as given.
 *
 * @group l1 rule "On the STM32L1, RM0038 section 3"
 * - A program memory word write, page erase or half page write holds BSY for one tprog of 3.28 ms,
 *   the typical of the STM32L15x datasheets and inferred for the 2.1 MHz MSI clock, and the memory
 *   reads its new content from the last store of the operation on. During a word write or a page
 *   erase, code and data reads of the bank complete and the core keeps running from it. RM0038
 *   3.4.3 stalls code run from the bank for one tprog.
 * - From the first store of a half page sequence to the end of its tprog, a CPU or DMA load of the
 *   bank written, its program memory and its half of the data EEPROM, is a bus error and a fetch
 *   from it a BusFault, RM0038 3.4.3 note 2 and Table 15 note 3. The bus error of a load from SRAM
 *   code and of a DMA read, and the start of the lock at the first store, are inferred from those
 *   notes. A data EEPROM double word erase or write locks its bank the same way, inferred from
 *   RM0038 3.4.3 note 2 and 3.7.3. A parallel page erase or parallel half page locks both banks the
 *   same way, from the first store, inferred from RM0038 3.4.2 and 3.4.3, which run them from SRAM
 *   only. Host and debugger reads complete. A vector read from a locked bank is a bus error too, so
 *   an exception entry with VTOR in that bank escalates to HardFault with HFSR.VECTTBL, inferred
 *   from RM0038 Table 15 note 3. Firmware runs these operations from SRAM with VTOR in SRAM or in
 *   the other bank.
 * - A store while BSY is set is decided against FLASH_PECR at its own time and writes at once. An
 *   operation it completes adds its tprogs to BSY. EOP sets once at the end of each operation.
 *   Silicon stalls the store until the operation before it ends. While a half page or a data EEPROM
 *   double word of one bank is BSY, a program memory or data EEPROM store to the other bank sets
 *   WRPERR and writes nothing, RM0038 3.4.4 and 3.7.3, inferred. A Cat.5 data EEPROM store to bank
 *   2 during a bank 1 half page does the same.
 * - A program memory word written over a word that is not erased holds the word as given, inferred
 *   from RM0038 3.4.3, and Table 15 covers the data EEPROM only. A page erase writes 0, and a
 *   never-programmed word reads 0, the erased value.
 * - A store with FLASH_PECR.ERASE or FPRG set and PROG clear, or with both set, programs nothing,
 *   logs one `model_warning` and raises `ModelError` under `strict`.
 * - A data EEPROM byte, halfword or word write takes one tprog when FTDW is clear and the word
 *   reads 0, else two, RM0038 Table 15. A word store of 0 is a word erase of one tprog. With ERASE
 *   or FPRG set, DATA set and PROG clear, two word stores from an 8-byte boundary erase or program
 *   a double word in one tprog. A never written data EEPROM byte reads 0.
 * - The option words of the information block, offsets 0x00 to 0x1F and 0x80 to 0x9F on Cat.4 to
 *   Cat.6, take a word store with PELOCK and OPTLOCK clear, timed as the data EEPROM. A power-on,
 *   brown-out or option load reset loads FLASH_OBR and FLASH_WRPRx from them, FLASH_PECR.OBL_LAUNCH
 *   requests that reset. A write protected sector, one FLASH_WRPRx bit per 4 KB counted over the
 *   Flash regions in address order, refuses a program or erase with WRPERR. RDP level 2 refuses
 *   every option store with WRPERR. At level 1, a store of RDP 0xAA erases the Flash regions, the
 *   data EEPROM, the option words and the RTC backup registers to 0, then programs the word, in
 *   three tprog. A part starts with the virgin option words: FLASH_OBR 0x00F800AA, FLASH_WRPRx 0.
 * - At RDP level 1 every read, program and erase completes, the user flash boot of RM0038 3.7.1.
 *   BOR_LEV, IWDG_SW, nRST_STOP, nRST_STDBY and nBFB2 read in FLASH_OBR as loaded, and the BOR
 *   threshold, the watchdog start, Stop, Standby and the boot address follow the machine's own
 *   configuration.
 * - PCROP on STM32L151, L152 and L162 Cat.2 and Cat.3 on DIE427, RM0038 3.7.4: SPRMOD loads with
 *   RDP against nSPRMOD and nRDP. With SPRMOD set a FLASH_WRPRx bit at 0 protects its sector
 *   against program and erase, WRPERR, and against a CPU, DMA or filtered debugger data read, which
 *   reads 0 and sets FLASH_SR.RDERR. A fetch from it runs. Host and unfiltered debugger reads
 *   return the content. An option store programs with SPRMOD and every protected WRPx bit kept. The
 *   RDP level 1 to 0 store programs the SPRMOD bit it carries, and its mass erase clears the WRPx
 *   words. The value a PCROP read returns and the absence of a fault are inferred. So are the
 *   option store rule that keeps every protected WRPx bit, the words read back before the next
 *   reload, and the load of SPRMOD 1, OPTVERR and WRPR1 and WRPR2 at 0 after an RDP 1 to 0 store
 *   and a power-on, RM0038 3.7.4. On every other category and part FLASH_WRPRx bits at 1 are write
 *   protection.
 * - `Machine(option_bytes=)` selects the boot bank: address 0, the flash alias, or with `swap_bank`
 *   on Cat.4 to Cat.6 the bank 2 base, whatever the first word of bank 2 holds. RM0038 Table 19
 *   boots the system bootloader, which jumps to bank 2 when its first word is an SRAM address.
 *   FLASH_OBR.nBFB2 then loads as the inverse of `swap_bank` at every option load, whatever the
 *   USER word holds. Any other field away from its default is refused as `option_bytes.<field>`.
 * - OPTVERR and OPTVERRUSR set again at every reset and FLITFRST pulse after an option load that
 *   set them, RM0038 3.9.7. An option store programs whatever OPTVERR and OPTVERRUSR hold.
 * - A program in voltage range 3 completes, logs one `model_warning` and raises `ModelError` under
 *   `strict`. RM0038 3.6 allows programming in ranges 1 and 2 only. That the program completes is
 *   inferred.
 * - FLASH_ACR.RUN_PD powers nothing down: the flash stays readable and fetchable, and
 *   FLASH_SR.READY reads the inverse of RUN_PD. SLEEP_PD and PRFTEN are storage.
 * - An RCC FLITFRST pulse resets the FLASH registers only while FLASH_ACR.RUN_PD is set, inferred
 *   from RM0038 6.3.5, and keeps FLASH_OBR and FLASH_WRPRx at their loaded values. While FLITFRST
 *   is held, FLASH register writes are ignored whatever RUN_PD holds.
 * - A supply cut during a program leaves the word as the store wrote it.
 * - Inferred rules: a wrong key, a third key write after the unlock, or a write to FLASH_PRGKEYR or
 *   FLASH_OPTKEYR while PELOCK is set is a bus error that sets the lock it targets until the next
 *   reset, a rejected FLASH_PEKEYR write also sets PRGLOCK and OPTLOCK, a wrong FLASH_PDKEYR key
 *   restarts the sequence, RUN_PD takes only the first FLASH_ACR write after the PDKEYR pair, a
 *   FLASH_ACR write that changes ACC64 keeps LATENCY and PRFTEN, so ACC64 clears while LATENCY or
 *   PRFTEN is 1, a byte or halfword store to program memory sets SIZERR and an unaligned word store
 *   PGAERR, a store to a page start with ERASE and PROG set erases the page whatever value it
 *   writes, an erase store away from a page start sets PGAERR, a half page store that skips a word
 *   inside the half page sets PGAERR, BSY stays 0 while the first 31 half page words load, a
 *   parallel operation takes a bank 1 page or half page first and a bank 2 one second and sets
 *   PGAERR for any other order, a FLASH_PECR write that ends a half page sequence early, setting
 *   PELOCK included, sets PGAERR, a byte or halfword store inside a sequence sets SIZERR and drops
 *   it, FLASH_SR.READY reads 1 after a reset, where RM0038 3.9.7 gives 0, the virgin option words
 *   hold 0xFF in the upper byte of the RDP and USER words and complement 0xFFFF of WRPx 0, an
 *   option word whose complement is wrong loads 0, so after an RDP 1 to 0 regression FLASH_OBR
 *   reads USER 0 with OPTVERR and OPTVERRUSR set, a write of 1 to OPTVERR or OPTVERRUSR clears it
 *   until the next reset, an option store with OPTVERR or OPTVERRUSR set programs, a data EEPROM
 *   store that spans two words counts the tprogs of each word, RM0038 Table 20 note 5, a store to
 *   the factory information or at RDP level 2 sets WRPERR, an unaligned or a byte or halfword
 *   option store sets PGAERR or SIZERR, a byte or halfword store of 0 to the Cat.1 data EEPROM
 *   programs nothing and logs one `model_warning`, `ModelError` under `strict`.
 *
 * @group l4 rule "On the STM32L47x/L48x, RM0351 section 3"
 * - One register set, FLASH_KEYR, FLASH_CR and FLASH_SR, and no TrustZone. KEY1 then KEY2 clear
 *   LOCK, any other key write is a bus error and keeps FLASH_CR locked until the next reset.
 *   FLASH_OPTKEYR clears OPTLOCK with LOCK clear. A wrong option key is a bus error that keeps
 *   OPTLOCK set until the next reset, inferred from the U5 rule: RM0351 3.7.6 states the lock only.
 * - A double word programs when its second word is stored, BSY set for
 *   `flash_options.quad_word_program`, 81.69 us by default, the DS10198 Table 63 tprog. A double
 *   word that does not read 0xFFFFFFFF sets PROGERR, except when the data is zero: zeros program
 *   over any double word. A page erase holds BSY for 22.02 ms, a bank or two-bank mass erase for
 *   22.13 ms, the DS10198 typical values. A PNB at or above the pages of a bank, 64 on a 256-Kbyte
 *   part, erases nothing and logs one warning, a `model_error` under `strict_peripherals`.
 * - A read of the bank under program or erase returns its stored data at once, with no bus stall.
 *   With `FLASH_ACR.DCEN` set such a read returns the stored data too, a popcorn rule for ES0250
 *   2.2.14.
 * - `PRFTEN`, `ICEN`, `DCEN`, `ICRST`, `DCRST` and `SLEEP_PD` are storage, the flash reads at once.
 *   `RUN_PD` takes a write only after PDKEY1 then PDKEY2 in `FLASH_PDKEYR`, RM0351 3.7.1. Inferred:
 *   the pair unlocks only the next `FLASH_ACR` write, and any other `FLASH_PDKEYR` value restarts
 *   the sequence. A CPU or DMA write after the pair that sets `RUN_PD` logs one warning per machine
 *   life and stores it, and under `strict_peripherals` it is a `model_error` with `FLASH_ACR` kept.
 *   The flash stays readable, so ES0250 2.2.15 does not arise.
 * - `LATENCY` is checked against RM0351 Table 11 for HCLK in the voltage range PWR applies: a lower
 *   value, or an HCLK above 80 MHz in range 1 or 26 MHz in range 2, logs one warning per HCLK,
 *   range and value, a `model_error` under `strict_peripherals`. `LATENCY` 5 to 7 counts as that
 *   many wait states.
 * - Fast programming, RM0351 3.3.7: with `FSTPG` set each double word of a row of 32 programs for
 *   1/32 of the DS10198 Table 63 fast row time, 1.91 ms, so 59.69 us, where RM0351 3.3.7 gives
 *   about 20 us between double words. BSY is set from the first double word to the 32nd and EOP
 *   after the 32nd. `flash_options` sets no fast row time. A double word not complete when the one
 *   before it ends sets MISERR and FASTERR. PGAERR, SIZERR and WRPERR of a store with `FSTPG` set
 *   come with FASTERR, inferred for the first store of a row. `FSTPG` set for 7 ms sets FASTERR,
 *   counted from each `FSTPG` 0 to 1, and a store after it sets PGSERR, inferred.
 * - A CPU or DMA load of the bank under a fast row ends the row with no flag: the double word in
 *   flight and the rest of the row stay unprogrammed, inferred, and one warning per machine life is
 *   logged, a `model_error` under `strict_peripherals`. Code fetched from that bank runs and the
 *   row goes on, where RM0351 3.3.7 aborts it.
 * - A fast row on a bank with no `MER1`, `MER2` or two-bank mass erase since the last reset, or
 *   with HCLK below 8 MHz, logs one warning per machine life for each rule, a `model_error` under
 *   `strict_peripherals`, and programs. RM0351 3.3.7 sets PGSERR without the mass erase, which the
 *   model does not set. Counting the mass erase from the last reset is inferred.
 * - A fast row programs over any content, clearing only the bits it programs, with no PROGERR,
 *   inferred.
 * - Option bytes, RM0351 3.4: `FLASH_OPTR`, `FLASH_PCROPxSR`, `FLASH_PCROPxER`, `FLASH_WRPxAR` and
 *   `FLASH_WRPxBR` read their ST production values, `FLASH_OPTR` 0xFFEFF8AA. Writes are stored
 *   while `OPTLOCK` is clear and ignored while it is set, inferred, and reserved bits keep their
 *   production value. `OPTSTRT` programs the nine registers at once, with no BSY, inferred. A
 *   power-on, brown-out or option byte loader reset loads them, `OBL_LAUNCH` requests the last, and
 *   every other reset puts the loaded words back. The construction and every `OPTSTRT` write the
 *   programmed words into the option byte area of RM0351 3.4.1 Table 13, bank 1 from 0x1FFF7800,
 *   bank 2 from 0x1FFFF808, each double word the word in its low half and its complement in its
 *   high half. The Unused fields hold the register's reserved bits and their complement, and the
 *   double word at 0x1FFFF800 stays erased, inferred. The loaded `WRPxy_STRT` to `WRPxy_END` pages
 *   of bank x refuse a store, a page erase and a bank erase with WRPERR. `RDP`, the PCROP words and
 *   `DUALBANK` act as below. The other option fields take no effect. `OPTVERR` stays 0.
 * - Read protection, RM0351 3.5.1: the loaded `RDP` gives level 0 for 0xAA, level 2 for 0xCC and
 *   level 1 for any other value, from `FLASH_OPTR` alone, whatever the complement in the option
 *   byte area holds. A debug port access is an access through `m.mem.secure` or `m.mem.nonsecure`.
 *   At level 1 such an access to the flash main memory, the OTP area or SRAM2 is a bus error, a
 *   `BusAccessError` in Python, inferred for the OTP area and SRAM2 from RM0351 Table 15. The
 *   option bytes, the system memory, the other memory and the peripherals stay open. At level 2
 *   every such access is a bus error. `m.mem` and the CPU keep every access at every level: the
 *   model runs the boot from flash user mode. The RTC backup registers stay open to the debug port
 *   at level 1.
 * - At level 2 `OPTSTRT` sets `WRPERR`, programs nothing and puts the programmed words back in the
 *   option registers, inferred.
 * - `OPTSTRT` with the loaded level 1 and `RDP` 0xAA in `FLASH_OPTR` erases the flash at once, with
 *   no BSY time, inferred. With `PCROP_RDP` set both banks are erased and the PCROP words program
 *   their production values. With `PCROP_RDP` clear, a bank with a PCROP area, `PCROPx_END` not
 *   below `PCROPx_STRT` (inferred), keeps the pages that hold part of the area and the PCROP words
 *   keep their programmed values. The other bank is erased, inferred. The OTP area and the system
 *   memory are kept. The other option words program as written. The SYSCFG model writes 0 to the
 *   whole SRAM2 at once, inferred, with no SRAM2BSY. The RTC model writes 0 to every RTC backup
 *   register, RM0351 3.5.1. The new level takes effect at the next option byte load.
 * - PCROP, RM0351 3.5.2: the loaded `PCROPx_STRT` and `PCROPx_END` of each bank give an area from
 *   STRT x 8 to (END + 1) x 8 in the bank. A CPU, DMA or debug port load from it reads 0 and sets
 *   `RDERR`, 0 is inferred, and `RDERRIE` raises `FLASH_IRQn`, 3.6 Table 16. A debug port store to
 *   it is dropped. A fetch from it runs. `m.mem` reads its content. A program of a double word in
 *   it, an erase of a page holding part of it and the erase of its bank or of both banks set
 *   `WRPERR`, the bank erase rule inferred. An `OPTSTRT` that clears or shrinks a bank's area keeps
 *   that bank's two PCROP words and programs the rest, an `OPTSTRT` that grows it programs it.
 * - OTP, RM0351 3.3.1: a double word of 0x1FFF7000 to 0x1FFF73FF programs once with `PG`. A program
 *   of a double word with any bit at 0 sets `PROGERR`, also with zeros, inferred flag. A store to
 *   the rest of the information block, the option bytes and the signature, and a `FSTPG` store to
 *   the OTP area, set `WRPERR`, inferred. A power cut during an OTP program tears the double word,
 *   a CPU load of it sets `ECCD` with `BK_ECC` 0 and `ADDR_ECC` the byte offset from 0x1FFF7000,
 *   inferred.
 * - `DUALBANK`, RM0351 3.7.8: on a 256 KB or 512 KB part a loaded `DUALBANK` 0 makes the flash one
 *   bank, pages 0 up to the flash size, `MER1` erases all of it. `BKER` 1 and `MER2` alone erase
 *   nothing, log one warning per machine life and raise `model_error` under `strict_peripherals`,
 *   inferred. The bank 2 WRP and PCROP words protect nothing then. On a 1 MB part the flash is
 *   always two banks.
 * - `Machine(option_bytes=)` programs and loads `FLASH_OPTR` at construction, the option byte area
 *   with it: `swap_bank` sets `BFB2`, `dualbank=False` clears `DUALBANK` on a 256 KB or 512 KB
 *   part. A BFB2 boot runs bank 2 code at its own address: the core boots from the bank 2 base,
 *   0x08020000 on a 256 KB part, and the banks keep their addresses. Without `swap_bank` the core
 *   boots from address 0, the flash alias. An image linked at 0x08000000 for a bank-swap boot runs
 *   only from bank 1. The core boots the bank 2 base whatever bank 2 holds. On silicon, AN2606 Rev
 *   71 79.1.2 Figure 102 and 79.2.2 Figure 104, the system bootloader boots bank 2 only when its
 *   first word is an internal SRAM address, else bank 1 when bank 1's first word is one, else bank
 *   1 at RDP level 2, else it runs its own command loop. `RDP` and the other user option bits keep
 *   their production values, firmware programs them with `OPTSTRT`. A `BFB2` that firmware programs
 *   is loaded only. Any other field away from its default, `dualbank=False` on a 1 MB part and
 *   `swap_bank` with `dualbank=False` are refused as `option_bytes.<field>`.
 *
 * @group l4 note "STM32L47x/L48x errata and the power cut"
 * - ES0250 2.2.2: a PCROP area within one page is kept with its page at the regression, as RM0351
 *   3.5.1 states, where the erratum leaves the bank unerased and the area unprotected.
 * - ES0250 2.2.23: `OBL_LAUNCH` with MSI at 8 MHz or more logs one warning per machine life, a
 *   `model_error` under `strict_peripherals` with `FLASH_CR` kept, and loads the option bytes.
 * - ECC, RM0351 3.3.2: a power cut tears the double word in flight, its first 4 data bytes ANDed
 *   into the old ones and its last 4 kept. A CPU or DMA load of it sets `ECCD`, `BK_ECC` and
 *   `ADDR_ECC`, the offset in its bank, and takes the NMI. Clearing `ECCD` keeps `ADDR_ECC` and
 *   `BK_ECC`. `ECCC` and `SYSF_ECC` stay 0, and `ECCIE` is storage. A reset clears `FLASH_ECCR`.
 * - ES0250 2.2.9: on silicon a read of a location a reset or power-down hit during its program or
 *   erase may corrupt `FLASH_ECCR`. The model records that read's `ECCD`, `BK_ECC` and
 *   `ADDR_ECC` exactly, and only a power cut tears a location: a reset of another kind drops the
 *   operation.
 */
template <typename Traits>
class flash_model final : public dispatch_model<flash_model<Traits>, flash_state>,
                          public clock_listener,
                          public voltage_range_listener,
                          public secure_page_controller,
                          public trustzone_aware
{
  using base = dispatch_model<flash_model<Traits>, flash_state>;
  using base::apply_crosses;
  using base::crosses_from;
  static_assert(Traits::buffer_bytes / 4 <= buffer_words);
  static_assert(Traits::buffer_bytes % Traits::program_bytes == 0);
  static_assert(names_control_or_status(Traits::set_fields));
  static_assert(Traits::secure_block_registers.size() == 2 * Traits::block_registers_per_bank);
  static_assert(Traits::privileged_block_registers.size() == 2 * Traits::block_registers_per_bank);
  static constexpr std::string_view access_register =
      register_of(Traits::unit_fields, unit_role::latency);
  static constexpr bool extended =
      not Traits::power_down_key_register.empty() or Traits::row_bytes != 0;
  using base::claims;
  using base::ctx_;
  using base::desc_;
  using base::describe;
  using base::field;
  using base::has_register;
  using base::irq;
  using base::reg;
  using base::schedule_in;
  using base::state_;
  using base::warn;

public:
  flash_model(model_context& ctx, peripheral_desc const& desc, flash_options const& options);

  void reset(register_file& regs, reset_kind kind) override;
  void power_cut() override;
  void save(std::vector<std::byte>& out) const override;
  void load(std::span<std::byte const> in) override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  void on_poked(std::uint32_t offset) override;
  auto on_write(
      register_file& regs,
      std::uint32_t  offset,
      std::uint8_t   size,
      std::uint32_t  old,
      std::uint32_t  value,
      access_ctx     ctx) -> std::expected<void, bus_error> override;
  auto on_memory_write(
      region_desc const& region,
      address            addr,
      std::uint8_t       size,
      std::uint32_t      value,
      access_ctx         ctx) -> std::expected<void, bus_error> override;
  void on_memory_read(region_desc const& region, address addr, std::uint8_t size, access_ctx ctx)
      override;

  void on_clock_change() override;
  void on_voltage_range_change() override;

  [[nodiscard]] auto page_secure(address at) const -> std::optional<bool> override;
  [[nodiscard]] auto page_rule(address at) const -> std::optional<page_policy> override;
  [[nodiscard]] auto secure_page_size() const -> std::uint32_t override;
  [[nodiscard]] auto secure_function() const -> bool override;
  [[nodiscard]] auto secure_word() const -> std::uint32_t override;

  void               access_written(std::uint32_t old, std::uint32_t now);
  void               key_written(std::uint32_t old, std::uint32_t now);
  void               secure_key_written(std::uint32_t old, std::uint32_t now);
  void               option_key_written(std::uint32_t old, std::uint32_t now);
  void               power_down_key_written(std::uint32_t old, std::uint32_t now);
  void               control_written(std::uint32_t old, std::uint32_t now);
  void               secure_control_written(std::uint32_t old, std::uint32_t now);
  void               status_written(std::uint32_t old, std::uint32_t now);
  void               secure_status_written(std::uint32_t old, std::uint32_t now);
  void               clear_written(std::uint32_t old, std::uint32_t now);
  void               secure_clear_written(std::uint32_t old, std::uint32_t now);
  void               option_control_written(std::uint32_t old, std::uint32_t now);
  void               staging_written(std::uint32_t old, std::uint32_t now);
  void               otp_lock_written(std::uint32_t old, std::uint32_t now);
  void               poke_otp_lock();
  void               ecc_written(std::uint32_t old, std::uint32_t now);
  void               option_written(std::uint32_t old, std::uint32_t now);
  void               wrp_written(std::uint32_t old, std::uint32_t now);
  [[nodiscard]] auto option_locked() const -> bool;
  void               secure_block_written(std::uint32_t old, std::uint32_t now);
  void               hide_written(std::uint32_t old, std::uint32_t now);
  void               extension_written(std::uint32_t old, std::uint32_t now);
  [[nodiscard]] auto isolation() const -> temporal_isolation const*;
  void               privilege_written(std::uint32_t old, std::uint32_t now);
  void               privileged_block_written(std::uint32_t old, std::uint32_t now);

  auto on_read(register_file& regs, std::uint32_t offset, std::uint8_t size, access_ctx ctx)
      -> std::expected<std::uint32_t, bus_error> override;

private:
  struct register_set
  {
    reg_ref                key;
    reg_ref                control;
    reg_ref                status;
    field_table<set_role>  fields;
    std::uint32_t          clearable{};
    std::vector<cross_ref> clears{};
  };

  [[nodiscard]] static constexpr auto set_index(bool secure) -> std::size_t
  {
    return Traits::set_registers.size() > 1 and secure ? 1 : 0;
  }
  [[nodiscard]] auto make_set(std::size_t index) const -> register_set;
  template <typename Role>
  [[nodiscard]] auto make_table(std::span<named_field<Role> const> names) const
      -> field_table<Role>;
  [[nodiscard]] auto has_field(std::string_view reg, std::string_view name) const -> bool;
  [[nodiscard]] auto option_field(unit_role role, std::uint32_t control) const
      -> std::optional<field_ref>;
  [[nodiscard]] auto field_of(bool secure, set_role role) const -> field_ref;
  [[nodiscard]] auto value_of(bool secure, set_role role, std::uint32_t word) const
      -> std::uint32_t;
  [[nodiscard]] auto unit_value(unit_role role) const -> std::uint32_t;
  [[nodiscard]] auto flag(bool secure, set_role role) const -> bool;
  [[nodiscard]] auto busy() const -> bool;
  [[nodiscard]] auto errors_pending(bool secure) const -> bool;
  void               fail(bool secure, set_role role);
  void               fail(bool secure, field_ref flagged);
  void               set_busy(bool on);
  void               set_waiting(bool on);
  void               interrupt();
  void               finish();
  void               store(held_store const& one);
  void               fill(std::uint32_t addr, std::uint8_t size, std::uint32_t value, bool secure);
  void               force(bool secure);
  void               hold(held_store const& one);
  void start(operation which, std::uint32_t target, std::uint32_t length, bool secure);
  void start_erase(bool secure, std::uint32_t control);
  [[nodiscard]] auto duration_of(operation which, std::uint32_t length) const
      -> std::chrono::nanoseconds;
  [[nodiscard]] auto refused(
      std::uint32_t              at,
      std::span<std::byte const> target,
      std::span<std::byte const> data) const -> bool;
  [[nodiscard]] auto buffered() const -> std::array<std::byte, Traits::buffer_bytes>;
  void               tear_program(std::uint32_t full);
  void               tear_erase(std::uint32_t full);
  void               forget_torn(std::uint32_t from, std::uint32_t length);
  void               sync_watches();
  void               report_double_error(std::uint32_t line);
  struct ecc_place
  {
    std::uint32_t bank;
    std::uint32_t address;
  };
  [[nodiscard]] auto        ecc_place_of(std::uint32_t line) const -> ecc_place;
  void                      record_double_error(ecc_place place, bool otp, std::uint32_t data);
  [[nodiscard]] auto        ecc_nmi_masked() -> bool;
  void                      otp_read(std::uint32_t at, std::uint8_t size);
  void                      watch_otp();
  void                      tear_otp();
  [[nodiscard]] static auto is_otp_region(region_desc const& region) -> bool;
  [[nodiscard]] static auto in_otp(std::uint32_t at) -> bool;
  [[nodiscard]] auto        otp_store_allowed(std::uint32_t at, bool secure, bool fast) -> bool;
  void                      open_row(std::uint32_t at);
  void                      close_row();
  void                      watch_row();
  void                      abort_row();
  [[nodiscard]] auto        banks() const -> bank_geometry;
  [[nodiscard]] auto        bank_count() const -> std::uint32_t;
  [[nodiscard]] auto        bank_of(std::uint32_t at) const -> std::uint32_t;
  [[nodiscard]] auto        bank_base(std::uint32_t at) const -> std::uint32_t;
  [[nodiscard]] auto        bank_start(std::uint32_t bank) const -> std::uint32_t;
  [[nodiscard]] auto        rule_of(std::uint32_t at) const -> page_policy;
  [[nodiscard]] auto        pages_ruled() const -> bool;
  [[nodiscard]] auto        block_bit(std::span<std::uint32_t const> words, std::uint32_t at) const
      -> bool;
  [[nodiscard]] auto
      writable(std::uint32_t from, std::uint32_t length, bool secure, bool privileged) -> bool;
  [[nodiscard]] auto register_refused(std::uint32_t word, access_ctx ctx, bool write) -> bool;
  void               control_written(bool secure, std::uint32_t old, std::uint32_t now);
  void               key_written(bool secure, std::uint32_t now);
  void               status_written(bool secure, std::uint32_t old);
  void               policy_written(std::uint32_t old, std::uint32_t now);
  void               illegal_access(std::string_view enable_field);
  [[nodiscard]] auto hsi16_held() const -> bool;
  void               program(bool secure);
  void               program_otp(std::uint32_t units, bool tear);
  void               otp_halfword_store(
      std::uint32_t addr,
      std::uint8_t  size,
      std::uint32_t value,
      bool          secure,
      std::uint32_t control);
  void                      hold_hsi16(bool held);
  [[nodiscard]] auto        wrp_programmed(std::size_t index) const -> std::uint32_t;
  [[nodiscard]] auto        option_loaded(std::uint32_t offset) const -> std::uint32_t;
  [[nodiscard]] auto        option_mask(std::uint32_t offset) const -> std::uint32_t;
  void                      warn_dropped_options();
  [[nodiscard]] auto        wrp_protected(std::uint32_t from, std::uint32_t length) const -> bool;
  [[nodiscard]] auto        info_refused(std::uint32_t at) const -> bool;
  [[nodiscard]] static auto loads_options(reset_kind kind) -> bool;
  void                      poke_wrp();
  void                      load_options();
  void                      program_options();
  void                      write_option_area();
  [[nodiscard]] auto        protection_level() const -> std::uint32_t;
  void                      update_pcrop();
  void                      read_protected();
  void                      regress(std::vector<std::uint32_t>& requested);
  void                      check_latency(std::string_view trigger);
  void                      check_row_clock();
  void                      check_row_erased(std::uint32_t at);
  void                      check_option_load_clock(std::uint32_t control, std::uint32_t old);
  void check_erase_bank(bool secure, std::uint32_t control, std::uint32_t old, std::uint32_t now);
  void check_programming_delay(std::string_view trigger);
  [[nodiscard]] auto active_range() const -> std::uint32_t;

  flash_options                                                     options_;
  flash_variant                                                     variant_;
  register_file&                                                    regs_;
  region_desc const*                                                storage_{};
  field_table<unit_role>                                            unit_;
  std::array<register_set, Traits::set_registers.size()>            sets_;
  irq_line&                                                         line_;
  irq_line*                                                         secure_line_{};
  core::clock_domain                                                hclk_;
  std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> latency_logged_;
  std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> delay_logged_;
  std::vector<std::uint32_t>                                        watched_;
  std::uint32_t                                                     written_{};
  std::uint32_t                                                     written_word_{};
  access_ctx                                                        access_{};
  bool                                                              rejected_{};
  bool                                                              page_logged_{};
  bool                                                              bank_logged_{};
  bool                                                              option_logged_{};
  bool                                                              power_down_logged_{};
  bool                                                              row_clock_logged_{};
  bool                                                              row_erase_logged_{};
  bool                                                              row_read_logged_{};
  bool                                                              otp_load_logged_{};
  bool                                                              option_clock_logged_{};
  std::optional<core::clock_domain>                                 option_clock_;
  std::optional<std::pair<std::uint32_t, std::uint32_t>>            row_watch_;
  std::vector<std::uint32_t>                                        option_changed_;
  std::vector<std::pair<std::uint32_t, std::uint32_t>>              option_words_;
  std::vector<std::uint32_t>                                        option_offsets_;
  std::vector<std::uint32_t>                                        wrp_offsets_;
  std::vector<std::uint32_t>                                        wrp_active_offsets_;
  bool                                                              swapped_{};
  std::vector<std::uint32_t>                                        secure_words_;
  std::vector<std::uint32_t>                                        secure_blocks_;
  std::vector<std::uint32_t>                                        privileged_blocks_;
  std::optional<field_table<privilege_role>>                        privilege_;
  std::optional<std::uint32_t>                                      privilege_word_;
  secure_flash_state                                                secure_;
  extension_flash_state                                             extension_;
  illegal_access_controller*                                        events_{};
  bool                                                              events_linked_{};
  bool                                                              mask_linked_{};
  ecc_nmi_mask_source const*                                        mask_source_{};
  mutable temporal_isolation const*                                 isolation_{};
  mutable bool                                                      isolation_resolved_{};
  std::unique_ptr<page_filter>                                      page_filter_;
  std::unique_ptr<read_protection_filter>                           protection_filter_;
  std::vector<memory_extent>                                        pcrop_extents_;
};

template <typename Traits>
auto flash_table(peripheral_desc const& desc, flash_options const& options, bool trustzone)
    -> std::vector<write_entry<flash_model<Traits>>>
{
  using model                     = flash_model<Traits>;
  constexpr auto access_register  = register_of(Traits::unit_fields, unit_role::latency);
  constexpr auto ecc_register     = register_of(Traits::unit_fields, unit_role::ecc_detect);
  constexpr auto hide_register    = register_of(Traits::unit_fields, unit_role::hide_bank1);
  constexpr auto correct_register = register_of(Traits::unit_fields, unit_role::ecc_correct);
  constexpr auto option_register  = register_of(Traits::unit_fields, unit_role::option_lock);
  auto const&    nonsecure        = Traits::set_registers[0];
  std::vector<write_entry<model>> table{
      {access_register,             &model::access_written    },
      {nonsecure.key,               &model::key_written       },
      {Traits::option_key_register, &model::option_key_written},
      {nonsecure.control,           &model::control_written   },
      {nonsecure.status,            &model::status_written    },
      {ecc_register,                &model::ecc_written       },
  };
  if constexpr(correct_register != ecc_register)
  {
    table.push_back({correct_register, &model::ecc_written});
  }
  if constexpr(not Traits::power_down_key_register.empty())
  {
    table.push_back({Traits::power_down_key_register, &model::power_down_key_written});
  }
  if constexpr(option_register != Traits::set_registers[0].control)
  {
    table.push_back({option_register, &model::option_control_written});
  }
  if constexpr(not Traits::set_registers[0].clear.empty())
  {
    table.push_back({nonsecure.clear, &model::clear_written});
  }
  if constexpr(Traits::set_registers.size() > 1)
  {
    auto const& secure = Traits::set_registers[1];
    table.push_back({secure.key, &model::secure_key_written});
    table.push_back({secure.control, &model::secure_control_written});
    table.push_back({secure.status, &model::secure_status_written});
    if constexpr(not Traits::set_registers[1].clear.empty())
    {
      table.push_back({secure.clear, &model::secure_clear_written});
    }
    if constexpr(not hide_register.empty())
    {
      table.push_back({hide_register, &model::hide_written});
    }
  }
  for(auto const name : Traits::secure_block_registers)
  {
    if(find_register(desc, name) != nullptr)
    {
      table.push_back({name, &flash_model<Traits>::secure_block_written});
    }
  }
  if(trustzone)
  {
    table.push_back({"FLASH_PRIVCFGR", &flash_model<Traits>::privilege_written});
    if constexpr(
        constexpr auto extension = register_of(Traits::unit_fields, unit_role::hide_extension1);
        not extension.empty())
    {
      table.push_back({extension, &flash_model<Traits>::extension_written});
    }
  }
  if(trustzone or Traits::privilege_without_trustzone)
  {
    for(auto const name : Traits::privileged_block_registers)
    {
      if(find_register(desc, name) != nullptr)
      {
        table.push_back({name, &flash_model<Traits>::privileged_block_written});
      }
    }
  }
  for(auto const name : Traits::option_registers)
  {
    if(options.option_bytes or find_register(desc, name) != nullptr)
    {
      table.push_back({name, &flash_model<Traits>::option_written});
    }
  }
  for(auto const name : Traits::option_staging_registers)
  {
    if(find_register(desc, name) != nullptr)
    {
      table.push_back({name, &flash_model<Traits>::staging_written});
    }
  }
  if constexpr(Traits::otp_lock_registers.size() == 2)
  {
    if(find_register(desc, Traits::otp_lock_registers[0]) != nullptr
       and find_register(desc, Traits::otp_lock_registers[1]) != nullptr)
    {
      table.push_back({Traits::otp_lock_registers[0], &flash_model<Traits>::otp_lock_written});
      table.push_back({Traits::otp_lock_registers[1], nullptr});
    }
  }
  if(std::ranges::all_of(Traits::wrp_registers, [&desc](wrp_names const& names) {
       return find_register(desc, names.program) != nullptr
          and find_register(desc, names.active) != nullptr;
     }))
  {
    for(auto const& names : Traits::wrp_registers)
    {
      table.push_back({names.program, &flash_model<Traits>::wrp_written});
      if(names.active != names.program)
      {
        table.push_back({names.active, nullptr});
      }
    }
  }
  return table;
}

template <typename Traits>
flash_model<Traits>::flash_model(
    model_context&         ctx,
    peripheral_desc const& desc,
    flash_options const&   options)
    : base{ctx, desc, "FLASH", flash_table<Traits>(desc, options, ctx.trustzone)},
      options_{options}, variant_{flash_variant_of(ctx.part, desc)}, regs_{ctx.regs},
      unit_{make_table<unit_role>(Traits::unit_fields)},
      sets_{[this]<std::size_t... index>(std::index_sequence<index...>) {
        return std::array{make_set(index)...};
      }(std::make_index_sequence<Traits::set_registers.size()>{})},
      line_{irq("FLASH_IRQn")}, hclk_{ctx.clock.domain("hclk")}
{
  if constexpr(not Traits::option_load_clock.empty())
  {
    option_clock_ = ctx.clock.domain(Traits::option_load_clock);
  }
  if(ctx.trustzone)
  {
    secure_line_    = &irq("FLASH_S_IRQn");
    privilege_      = make_table<privilege_role>(Traits::privilege_fields);
    privilege_word_ = (*privilege_)[privilege_role::nonsecure].offset;
  }
  if constexpr(Traits::set_registers.size() > 1)
  {
    auto const& secure_set = sets_[1];
    secure_words_.push_back(secure_set.key.offset);
    secure_words_.push_back(secure_set.status.offset);
    secure_words_.push_back(secure_set.control.offset);
    if constexpr(not Traits::set_registers[1].clear.empty())
    {
      secure_words_.push_back(reg(Traits::set_registers[1].clear).offset);
    }
    if constexpr(not register_of(Traits::unit_fields, unit_role::hide_bank1).empty())
    {
      secure_words_.push_back(unit_[unit_role::hide_bank1].offset);
    }
  }
  for(auto const name : Traits::option_registers)
  {
    if(has_register(name))
    {
      option_offsets_.push_back(reg(name).offset);
    }
  }
  if(std::ranges::all_of(Traits::wrp_registers, [this](wrp_names const& names) {
       return has_register(names.program) and has_register(names.active);
     }))
  {
    for(auto const& names : Traits::wrp_registers)
    {
      wrp_offsets_.push_back(reg(names.program).offset);
      wrp_active_offsets_.push_back(reg(names.active).offset);
      option_offsets_.push_back(reg(names.program).offset);
      if(names.active != names.program)
      {
        option_offsets_.push_back(reg(names.active).offset);
      }
    }
    state_.wrp.clear();
    for(std::size_t index = 0; index < wrp_offsets_.size(); ++index)
    {
      state_.wrp.push_back(Traits::wrp_production(variant_, index));
    }
    state_.wrp_active = state_.wrp;
    write_option_area();
  }
  for(auto const name : Traits::secure_block_registers)
  {
    secure_blocks_.push_back(has_register(name) ? reg(name).offset : ~0u);
  }
  for(auto const name : Traits::privileged_block_registers)
  {
    privileged_blocks_.push_back(has_register(name) ? reg(name).offset : ~0u);
  }
  auto const own = std::ranges::find_if(ctx.part.regions, [&desc](region_desc const& region) {
    return region.controller == desc.name and not region.physical and not is_otp_region(region);
  });
  if(own != ctx.part.regions.end())
  {
    storage_ = &*own;
    if constexpr(Traits::block_registers_per_bank > 0)
    {
      auto const needed = (banks().size / Traits::page_bytes + pages_per_block_register - 1)
                        / pages_per_block_register;
      if(needed > Traits::block_registers_per_bank)
      {
        throw config_error(
            desc.name, 0, std::string{Traits::secure_block_registers.front()},
            std::format(
                "{} block registers per bank, the traits hold {}", needed,
                Traits::block_registers_per_bank));
      }
      for(std::size_t bank = 0; bank < 2; ++bank)
      {
        for(std::size_t index = 0; index < needed; ++index)
        {
          auto const at = bank * Traits::block_registers_per_bank + index;
          this->expect_register(Traits::secure_block_registers[at], true);
          this->expect_register(Traits::privileged_block_registers[at], true);
        }
      }
    }
  }
  for(auto const name : Traits::secure_option_registers)
  {
    secure_words_.push_back(reg(name).offset);
  }
  if constexpr(Traits::read_protection)
  {
    std::vector<memory_extent> windows{Traits::otp_area};
    for(auto const& region : ctx.part.regions)
    {
      if(not region.physical
         and (&region == storage_ or std::ranges::contains(Traits::read_protected_regions, region.name)))
      {
        windows.push_back(
            {.first = region.start,
             .last  = static_cast<address>(region.start + (region.size - 1u))});
      }
    }
    update_pcrop();
    protection_filter_ = std::make_unique<read_protection_filter>(
        std::move(windows), memory_aliases(ctx.part), pcrop_extents_,
        [this] { return protection_level(); }, [this] { read_protected(); });
    ctx.install_firewall(*protection_filter_);
  }
  if(not ctx.trustzone
     and (Traits::privilege_without_trustzone or (Traits::hide_without_trustzone and options_.option_bytes)))
  {
    page_filter_ = std::make_unique<page_filter>(
        *this, ctx.part.regions, desc.name, Traits::page_bytes, Traits::otp_regions);
    ctx.install_firewall(*page_filter_);
  }
  if(not options_.option_bytes)
  {
    if(ctx.trustzone)
    {
      throw config_error(
          desc.name, 0, "option_bytes",
          "the FLASH option bytes of a TrustZone machine, set with configure_option_bytes");
    }
    return;
  }
  if(options_.option_bytes->tzen != ctx.trustzone)
  {
    throw config_error(
        desc.name, 0, "option_bytes.tzen",
        std::format("TZEN {}, as machine_options::trustzone", ctx.trustzone ? 1 : 0));
  }
  if(storage_ == nullptr)
  {
    throw config_error(
        desc.name, 0, "option_bytes", "a flash region that names FLASH as its controller");
  }
  auto const words = Traits::encode_options(variant_, storage_->size, *options_.option_bytes);
  if(not words)
  {
    throw config_error(desc.name, 0, words.error().key, words.error().expected);
  }
  for(auto const [name, value] : std::views::zip(Traits::option_registers, words->words))
  {
    option_words_.emplace_back(reg(name).offset, value);
  }
  if constexpr(std::tuple_size_v<decltype(words->wrp)> > 0)
  {
    if(state_.wrp.size() != words->wrp.size())
    {
      throw config_error(
          desc.name, 0, "option_bytes",
          "a FLASH description with every option register OPTSTRT programs");
    }
    state_.wrp.assign(words->wrp.begin(), words->wrp.end());
    state_.wrp_active = state_.wrp;
    update_pcrop();
    write_option_area();
  }
  swapped_ = words->swapped;
}

template <typename Traits>
auto flash_model<Traits>::has_field(std::string_view reg, std::string_view name) const -> bool
{
  auto const* const found = find_register(desc_, reg);
  return found != nullptr and std::ranges::contains(found->fields, name, &field_desc::name);
}

template <typename Traits>
template <typename Role>
auto flash_model<Traits>::make_table(std::span<named_field<Role> const> names) const
    -> field_table<Role>
{
  return {
      names, [this](std::string_view reg, std::string_view name) { return field(reg, name); },
      [this](std::string_view reg, std::string_view name) { return has_field(reg, name); }};
}

template <typename Traits>
auto flash_model<Traits>::option_field(unit_role role, std::uint32_t control) const
    -> std::optional<field_ref>
{
  auto const found = unit_.find(role);
  return found and found->offset == control ? found : std::nullopt;
}

template <typename Traits>
auto flash_model<Traits>::make_set(std::size_t index) const -> register_set
{
  auto const& names = Traits::set_registers[index];
  auto const  named = [&names](std::string_view reg) {
    return reg == "CR" ? names.control : names.status;
  };
  field_table<set_role> fields{
      Traits::set_fields,
      [&](std::string_view reg, std::string_view name) { return field(named(reg), name); },
      [&](std::string_view reg, std::string_view name) { return has_field(named(reg), name); }};
  std::uint32_t clearable = 0;
  for(auto const role :
      {set_role::end, set_role::operation_error, set_role::program_error,
       set_role::protection_error, set_role::alignment_error, set_role::size_error,
       set_role::sequence_error, set_role::strobe_error, set_role::inconsistency_error,
       set_role::miss_error, set_role::fast_error, set_role::read_error})
  {
    if(auto const found = fields.find(role))
    {
      clearable |= found->mask();
    }
  }
  auto const status = reg(names.status);
  if(auto const option_error = option_field(unit_role::option_error, status.offset))
  {
    clearable |= option_error->mask();
  }
  if(not names.clear.empty())
  {
    clearable = 0;
  }
  return {
      .key       = reg(names.key),
      .control   = reg(names.control),
      .status    = status,
      .fields    = fields,
      .clearable = clearable,
      .clears    = names.clear.empty() ? std::vector<cross_ref>{} : crosses_from(names.clear)};
}

auto u5_flash::encode_options(
    flash_variant       variant,
    std::uint32_t       flash_size,
    option_bytes const& wanted)
    -> std::expected<option_words<option_registers.size()>, option_refusal>
{
  auto const refuse = [](std::string_view field, std::string expected) {
    return std::unexpected{
        option_refusal{
                       .key = std::format("option_bytes.{}", field), .expected = std::move(expected)}
    };
  };
  auto const pages  = flash_size / 2 / page_bytes;
  auto const top    = watermark_top(variant);
  auto const unused = 0xffu & ~top;
  struct area
  {
    std::uint32_t first{};
    std::uint32_t last{};
    std::uint32_t encoded_last{};
  };
  auto const area_of =
      [&](watermark const& wanted_area,
          std::string_view field) -> std::expected<std::optional<area>, option_refusal> {
    if(std::holds_alternative<no_area>(wanted_area))
    {
      return std::nullopt;
    }
    if(std::holds_alternative<whole_bank>(wanted_area))
    {
      return area{.first = 0, .last = pages - 1, .encoded_last = top};
    }
    auto const range = std::get<page_range>(wanted_area);
    if(range.first > range.last or range.last >= pages)
    {
      return refuse(
          field, std::format(
                     "a first and a last page from 0 to {}, the {} pages of a bank, not {} to {}",
                     pages - 1, pages, range.first, range.last));
    }
    return area{.first = range.first, .last = range.last, .encoded_last = range.last};
  };
  auto const first_word = [&](std::optional<area> const& secure) {
    auto const [start, end] =
        secure ? std::pair{secure->first, secure->encoded_last} : std::pair{top, std::uint32_t{0}};
    return secwm_r1_reserved | unused << 16 | unused | end << 16 | start;
  };
  auto const second_word =
      [&](std::optional<area> const& secure, std::optional<page_range> const& hidden,
          std::string_view field) -> std::expected<std::uint32_t, option_refusal> {
    auto const word = secwm_r2_reserved | unused << 16 | unused;
    if(not hidden)
    {
      return word;
    }
    if(not secure)
    {
      return refuse(field, "a hide-protection area inside a secure area, RM0456 Table 60");
    }
    if(hidden->first != secure->first
       or hidden->last < hidden->first
       or hidden->last > secure->last)
    {
      return refuse(
          field, std::format(
                     "a hide-protection area from page {}, the first of its secure area, to at "
                     "most page {}, RM0456 Table 60, not {} to {}",
                     secure->first, secure->last, hidden->first, hidden->last));
    }
    return word | hdp_enable | hidden->last << 16;
  };
  auto const boot_of =
      [&](std::optional<std::uint32_t> given, std::uint32_t fallback, std::string_view field,
          std::string_view section) -> std::expected<std::uint32_t, option_refusal> {
    auto const at = given.value_or(fallback);
    if(at % boot_granule != 0)
    {
      return refuse(
          field,
          std::format("an address aligned to 128 bytes, RM0456 {}, not {:#010x}", section, at));
    }
    return at;
  };
  auto const secure1 = area_of(wanted.secwm1, "secwm1");
  if(not secure1)
  {
    return std::unexpected{secure1.error()};
  }
  auto const secure2 = area_of(wanted.secwm2, "secwm2");
  if(not secure2)
  {
    return std::unexpected{secure2.error()};
  }
  auto const hidden1 = second_word(*secure1, wanted.hdp1, "hdp1");
  if(not hidden1)
  {
    return std::unexpected{hidden1.error()};
  }
  auto const hidden2 = second_word(*secure2, wanted.hdp2, "hdp2");
  if(not hidden2)
  {
    return std::unexpected{hidden2.error()};
  }
  auto const secboot = boot_of(wanted.secboot, secure_boot_default, "secboot", "7.9.16");
  if(not secboot)
  {
    return std::unexpected{secboot.error()};
  }
  auto const nsboot = boot_of(wanted.nsboot, nonsecure_boot_default, "nsboot", "7.9.14");
  if(not nsboot)
  {
    return std::unexpected{nsboot.error()};
  }
  if(not wanted.dualbank.value_or(true))
  {
    return refuse(
        "dualbank", "a dual-bank flash: the single-bank organization of DUALBANK = 0 is not "
                    "modelled");
  }
  auto const optr        = (optr_production & ~(optr_tzen | optr_swap_bank))
                         | (wanted.tzen ? optr_tzen : 0)
                         | optr_dualbank
                         | (wanted.swap_bank ? optr_swap_bank : 0);
  auto const secure_word = [&wanted](std::uint32_t word) { return wanted.tzen ? word : 0; };
  return option_words<option_registers.size()>{
      .words =
          {optr, *nsboot | nsboot_reserved, nsbootadd1_production,
                  secure_word(*secboot | secboot_reserved), secure_word(first_word(*secure1)),
                  secure_word(*hidden1), secure_word(first_word(*secure2)), secure_word(*hidden2)},
      .boot    = wanted.tzen ? *secboot : *nsboot,
      .swapped = wanted.swap_bank,
  };
}

auto h5_flash::encode_options(flash_variant, std::uint32_t flash_size, option_bytes const& wanted)
    -> std::expected<option_words<option_registers.size()>, option_refusal>
{
  auto const refuse = [](std::string_view field, std::string expected) {
    return std::unexpected{
        option_refusal{
                       .key = std::format("option_bytes.{}", field), .expected = std::move(expected)}
    };
  };
  auto const sectors = flash_size / 2 / page_bytes;
  auto const range_word =
      [&](page_range const& range,
          std::string_view  field) -> std::expected<std::uint32_t, option_refusal> {
    if(range.first > range.last or range.last >= sectors)
    {
      return refuse(
          field, std::format(
                     "a first and a last sector from 0 to {}, the {} sectors of a bank, RM0481 "
                     "7.11.33, not {} to {}",
                     sectors - 1, sectors, range.first, range.last));
    }
    return range.last << 16 | range.first;
  };
  auto const watermark_word =
      [&](watermark const& area,
          std::string_view field) -> std::expected<std::uint32_t, option_refusal> {
    if(std::holds_alternative<no_area>(area))
    {
      return sector_top;
    }
    if(std::holds_alternative<whole_bank>(area))
    {
      return (sectors - 1) << 16;
    }
    return range_word(std::get<page_range>(area), field);
  };
  auto const hide_word =
      [&](std::optional<page_range> const& area,
          std::string_view                 field) -> std::expected<std::uint32_t, option_refusal> {
    return area ? range_word(*area, field) : std::expected<std::uint32_t, option_refusal>{1u};
  };
  auto const boot_of =
      [&](std::optional<std::uint32_t> given, std::uint32_t fallback, std::string_view field,
          std::string_view section) -> std::expected<std::uint32_t, option_refusal> {
    auto const at = given.value_or(fallback);
    if(at % h5_boot_granule != 0)
    {
      return refuse(
          field,
          std::format("an address aligned to 256 bytes, RM0481 {}, not {:#010x}", section, at));
    }
    return at;
  };
  auto const secure1 = watermark_word(wanted.secwm1, "secwm1");
  if(not secure1)
  {
    return std::unexpected{secure1.error()};
  }
  auto const secure2 = watermark_word(wanted.secwm2, "secwm2");
  if(not secure2)
  {
    return std::unexpected{secure2.error()};
  }
  auto const hidden1 = hide_word(wanted.hdp1, "hdp1");
  if(not hidden1)
  {
    return std::unexpected{hidden1.error()};
  }
  auto const hidden2 = hide_word(wanted.hdp2, "hdp2");
  if(not hidden2)
  {
    return std::unexpected{hidden2.error()};
  }
  auto const secboot = boot_of(wanted.secboot, secure_boot_default, "secboot", "7.11.27");
  if(not secboot)
  {
    return std::unexpected{secboot.error()};
  }
  auto const nsboot = boot_of(wanted.nsboot, nonsecure_boot_default, "nsboot", "7.11.25");
  if(not nsboot)
  {
    return std::unexpected{nsboot.error()};
  }
  if(not wanted.dualbank.value_or(true))
  {
    return refuse("dualbank", "a dual-bank flash, RM0481 7.2 has no single-bank organization");
  }
  return option_words<option_registers.size()>{
      .words =
          {optsr_production | (wanted.swap_bank ? optsr_swap_bank : 0),
                  optsr2_production | (wanted.tzen ? tzen_enabled : tzen_disabled) << 24,
                  *nsboot | boot_unlocked, *secboot | boot_unlocked, *secure1, *secure2, *hidden1,
                  *hidden2},
      .boot    = wanted.tzen ? *secboot : *nsboot,
      .swapped = wanted.swap_bank,
  };
}

auto l4_flash::encode_options(flash_variant, std::uint32_t flash_size, option_bytes const& wanted)
    -> std::expected<option_words<option_registers.size(), wrp_registers.size()>, option_refusal>
{
  constexpr std::uint32_t bfb2       = 1u << 20;
  constexpr address       flash_base = 0x0800'0000;
  auto const              refuse     = [](std::string_view field, std::string expected) {
    return std::unexpected{
        option_refusal{
                       .key = std::format("option_bytes.{}", field), .expected = std::move(expected)}
    };
  };
  auto const unset = [](std::string_view what) {
    return std::format("unset on an STM32L4, RM0351 has no {}", what);
  };
  if(wanted.tzen)
  {
    return refuse("tzen", unset("TrustZone"));
  }
  if(not std::holds_alternative<whole_bank>(wanted.secwm1))
  {
    return refuse("secwm1", unset("secure watermark"));
  }
  if(not std::holds_alternative<whole_bank>(wanted.secwm2))
  {
    return refuse("secwm2", unset("secure watermark"));
  }
  if(wanted.hdp1)
  {
    return refuse("hdp1", unset("hide protection"));
  }
  if(wanted.hdp2)
  {
    return refuse("hdp2", unset("hide protection"));
  }
  if(wanted.secboot)
  {
    return refuse("secboot", unset("boot address option byte"));
  }
  if(wanted.nsboot)
  {
    return refuse("nsboot", unset("boot address option byte"));
  }
  auto const dual = wanted.dualbank.value_or(true);
  if(not dual and flash_size > single_bank_max)
  {
    return refuse(
        "dualbank", std::format(
                        "true or unset on a flash of {} KB, DUALBANK selects the organization of "
                        "256 KB and 512 KB parts only, RM0351 3.7.8",
                        flash_size / 1024));
  }
  if(wanted.swap_bank and not dual)
  {
    return refuse(
        "swap_bank", "false with dualbank false, a single-bank flash has no bank 2 to boot from, "
                     "RM0351 3.7.8");
  }
  option_words<option_registers.size(), wrp_registers.size()> encoded{
      .wrp  = wrp_productions,
      .boot = flash_base + (wanted.swap_bank ? flash_size / 2 : 0),
  };
  encoded.wrp[0] = (encoded.wrp[0] & ~(dual_bank_bit | bfb2))
                 | (dual ? dual_bank_bit : 0)
                 | (wanted.swap_bank ? bfb2 : 0);
  return encoded;
}

template <typename Traits> void flash_model<Traits>::reset(register_file& regs, reset_kind kind)
{
  for(auto const& name : claims())
  {
    auto const& described = describe(name);
    regs.poke(reg(name).offset, described.reset & described.reset_mask);
  }
  auto const generation     = state_.generation;
  auto       torn           = std::move(state_.torn);
  auto       wrp            = std::move(state_.wrp);
  auto       wrp_active     = std::move(state_.wrp_active);
  auto       otp_programmed = std::move(state_.otp_programmed);
  auto       otp_bad        = std::move(state_.otp_bad);
  auto const otp_lock       = state_.otp_lock;
  state_                    = {};
  state_.generation         = generation + 1;
  state_.torn               = std::move(torn);
  state_.wrp                = std::move(wrp);
  state_.otp_programmed     = std::move(otp_programmed);
  state_.otp_bad            = std::move(otp_bad);
  state_.otp_lock           = otp_lock;
  state_.wrp_active         = loads_options(kind) ? state_.wrp : std::move(wrp_active);
  update_pcrop();
  option_changed_.clear();
  secure_ = {};
  close_row();
  extension_ = {.fast_generation = extension_.fast_generation + 1};
  for(auto const [offset, value] : option_words_)
  {
    regs.poke(offset, value);
  }
  poke_wrp();
  poke_otp_lock();
  watch_otp();
  if(auto const swap = unit_.find(unit_role::option_swap))
  {
    update(regs, *swap, swapped_ ? 1 : 0);
  }
  line_.lower();
  if(secure_line_ != nullptr)
  {
    secure_line_->lower();
  }
  if(pages_ruled())
  {
    ctx_.services.memory_policy_changed();
  }
  ctx_.nmi.lower();
}

template <typename Traits>
auto flash_model<Traits>::on_read(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    access_ctx     ctx) -> std::expected<std::uint32_t, bus_error>
{
  auto const word = offset & ~3u;
  if(register_refused(word, ctx, false))
  {
    return 0;
  }
  if(std::ranges::contains(option_offsets_, word))
  {
    return read_lanes(regs.peek(word), offset, size);
  }
  return base::on_read(regs, offset, size, ctx);
}

template <typename Traits>
void flash_model<Traits>::option_written(std::uint32_t old, std::uint32_t now)
{
  if(not option_locked()
     and ((now ^ option_loaded(written_word_)) & option_mask(written_word_)) != 0
     and not std::ranges::contains(option_changed_, written_word_))
  {
    option_changed_.push_back(written_word_);
  }
  if(option_words_.empty())
  {
    if(option_locked())
    {
      regs_.poke(written_word_, old);
    }
    return;
  }
  for(auto const [offset, value] : option_words_)
  {
    regs_.poke(offset, value);
  }
}

template <typename Traits>
void flash_model<Traits>::wrp_written(std::uint32_t old, std::uint32_t now)
{
  auto const index = static_cast<std::size_t>(
      std::ranges::find(wrp_offsets_, written_word_) - wrp_offsets_.begin());
  regs_.poke(written_word_, option_locked() ? old : Traits::wrp_normal(now, variant_, index));
}

template <typename Traits>
void flash_model<Traits>::staging_written(std::uint32_t old, std::uint32_t now)
{
  if(option_locked())
  {
    regs_.poke(written_word_, old);
    return;
  }
  if(now != old and not std::ranges::contains(option_changed_, written_word_))
  {
    option_changed_.push_back(written_word_);
  }
}

template <typename Traits>
void flash_model<Traits>::otp_lock_written(std::uint32_t old, std::uint32_t now)
{
  regs_.poke(written_word_, option_locked() ? old : old | (now & ~state_.otp_lock));
}

template <typename Traits> void flash_model<Traits>::poke_otp_lock()
{
  if constexpr(Traits::otp_lock_registers.size() == 2)
  {
    for(auto const name : Traits::otp_lock_registers)
    {
      if(has_register(name))
      {
        regs_.poke(reg(name).offset, state_.otp_lock);
      }
    }
  }
}

template <typename Traits>
auto flash_model<Traits>::wrp_programmed(std::size_t index) const -> std::uint32_t
{
  return state_.wrp[index];
}

template <typename Traits>
auto flash_model<Traits>::option_loaded(std::uint32_t offset) const -> std::uint32_t
{
  auto const found =
      std::ranges::find(option_words_, offset, &std::pair<std::uint32_t, std::uint32_t>::first);
  if(found != option_words_.end())
  {
    return found->second;
  }
  for(auto const name : Traits::option_registers)
  {
    if(has_register(name) and reg(name).offset == offset)
    {
      auto const& described = describe(name);
      return described.reset & described.reset_mask;
    }
  }
  return 0;
}

template <typename Traits>
auto flash_model<Traits>::option_mask(std::uint32_t offset) const -> std::uint32_t
{
  for(auto const name : Traits::option_registers)
  {
    if(has_register(name) and reg(name).offset == offset)
    {
      return Traits::option_mask(name, variant_);
    }
  }
  return ~0u;
}

template <typename Traits> void flash_model<Traits>::warn_dropped_options()
{
  if(option_changed_.empty() or std::exchange(option_logged_, true))
  {
    return;
  }
  auto const offset = option_changed_.front();
  for(auto const list :
      {std::span<std::string_view const>{Traits::option_registers},
       std::span<std::string_view const>{Traits::option_staging_registers}})
  {
    for(auto const name : list)
    {
      if(has_register(name) and reg(name).offset == offset)
      {
        warn(
            name, std::format(
                      "written, but OPTSTRT programs only the {} registers: the machine's option "
                      "bytes set the others",
                      Traits::wrp_text));
        return;
      }
    }
  }
}

template <typename Traits>
auto flash_model<Traits>::wrp_protected(std::uint32_t from, std::uint32_t length) const -> bool
{
  if(storage_ == nullptr or wrp_offsets_.empty())
  {
    return false;
  }
  if(std::ranges::any_of(pcrop_extents_, [&](memory_extent const& area) {
       return area.first < std::uint64_t{from} + length and area.last >= from;
     }))
  {
    return true;
  }
  auto const [base, size] = banks();
  for(auto at = from; at - from < length; at += Traits::page_bytes)
  {
    if(at - base >= 2 * size)
    {
      continue;
    }
    if(Traits::wrp_covers(
           state_.wrp_active, bank_of(at), (at - bank_base(at)) / Traits::page_bytes, variant_))
    {
      return true;
    }
  }
  return false;
}

template <typename Traits> auto flash_model<Traits>::loads_options(reset_kind kind) -> bool
{
  return kind == reset_kind::power_on
      or kind == reset_kind::brown_out
      or kind == reset_kind::option_load;
}

template <typename Traits> void flash_model<Traits>::poke_wrp()
{
  for(auto const [index, offset] : std::views::enumerate(wrp_active_offsets_))
  {
    regs_.poke(offset, state_.wrp_active[static_cast<std::size_t>(index)]);
  }
}

template <typename Traits> void flash_model<Traits>::load_options()
{
  for(auto const [index, offset] : std::views::enumerate(wrp_offsets_))
  {
    regs_.poke(offset, wrp_programmed(static_cast<std::size_t>(index)));
  }
}

template <typename Traits> void flash_model<Traits>::program_options()
{
  if(flag(false, set_role::sequence_error) or unit_value(unit_role::option_error) != 0)
  {
    load_options();
    return;
  }
  if(protection_level() == 2)
  {
    load_options();
    fail(false, set_role::protection_error);
    return;
  }
  std::vector<std::uint32_t> requested;
  auto                       violation = false;
  for(auto const [index, offset] : std::views::enumerate(wrp_offsets_))
  {
    auto const programmed = wrp_programmed(static_cast<std::size_t>(index));
    auto const word =
        Traits::wrp_normal(regs_.peek(offset), variant_, static_cast<std::size_t>(index));
    requested.push_back(word);
    violation = violation or Traits::wrp_refused(programmed, word);
  }
  if(violation)
  {
    load_options();
    if(auto const option_error = unit_.find(unit_role::option_error))
    {
      fail(false, *option_error);
    }
    return;
  }
  if constexpr(Traits::read_protection)
  {
    if(protection_level() == 1 and Traits::protection_level(requested.front()) == 0)
    {
      regress(requested);
    }
    else
    {
      for(std::uint32_t bank = 0; bank < 2; ++bank)
      {
        auto const old  = Traits::pcrop_area(state_.wrp, bank);
        auto const next = Traits::pcrop_area(requested, bank);
        if(old and (not next or next->first > old->first or next->second < old->second))
        {
          requested[1 + bank * 4] = state_.wrp[1 + bank * 4];
          requested[2 + bank * 4] = state_.wrp[2 + bank * 4];
        }
      }
    }
  }
  state_.wrp = std::move(requested);
  write_option_area();
  if constexpr(Traits::otp_lock_registers.size() == 2)
  {
    if(has_register(Traits::otp_lock_registers[0]))
    {
      state_.otp_lock |= regs_.peek(reg(Traits::otp_lock_registers[0]).offset);
      poke_otp_lock();
    }
  }
  if constexpr(Traits::option_reload_on_start)
  {
    state_.wrp_active = state_.wrp;
    poke_wrp();
  }
}

template <typename Traits> auto flash_model<Traits>::protection_level() const -> std::uint32_t
{
  if constexpr(Traits::read_protection)
  {
    return state_.wrp_active.empty() ? 0 : Traits::protection_level(state_.wrp_active.front());
  }
  return 0;
}

template <typename Traits> auto flash_model<Traits>::info_refused(std::uint32_t at) const -> bool
{
  if constexpr(Traits::read_protection)
  {
    return not(
        storage_ != nullptr and at >= storage_->start and at - storage_->start < storage_->size);
  }
  return false;
}

template <typename Traits>
auto flash_model<Traits>::is_otp_region(region_desc const& region) -> bool
{
  return std::ranges::contains(Traits::otp_regions, region.name);
}

template <typename Traits> auto flash_model<Traits>::in_otp(std::uint32_t at) -> bool
{
  if constexpr(Traits::otp_kind != otp_program::none)
  {
    return at >= Traits::otp_window.first and at <= Traits::otp_window.last;
  }
  return false;
}

template <typename Traits>
auto flash_model<Traits>::otp_store_allowed(std::uint32_t at, bool secure, bool fast) -> bool
{
  if constexpr(Traits::otp_kind != otp_program::none)
  {
    if(secure)
    {
      fail(true, set_role::protection_error);
      if(Traits::otp_secure_event)
      {
        illegal_access("FLASHIE");
      }
      return false;
    }
    if(fast or at > Traits::otp_area.last)
    {
      fail(false, set_role::protection_error);
      if(fast)
      {
        fail(false, set_role::fast_error);
      }
      return false;
    }
  }
  return true;
}

template <typename Traits> void flash_model<Traits>::update_pcrop()
{
  if constexpr(Traits::read_protection)
  {
    std::vector<memory_extent> next;
    if(storage_ != nullptr and not state_.wrp_active.empty())
    {
      auto const size = banks().size;
      for(std::uint32_t bank = 0; bank < bank_count(); ++bank)
      {
        auto const area = Traits::pcrop_area(state_.wrp_active, bank);
        if(area and area->first < size)
        {
          auto const base = bank_start(bank);
          next.push_back(
              {.first = base + area->first, .last = base + std::min(area->second, size - 1)});
        }
      }
    }
    if(next != pcrop_extents_)
    {
      pcrop_extents_ = std::move(next);
      ctx_.services.memory_policy_changed();
    }
  }
}

template <typename Traits> void flash_model<Traits>::read_protected()
{
  update(regs_, field_of(false, set_role::read_error), 1);
  interrupt();
}

template <typename Traits> void flash_model<Traits>::regress(std::vector<std::uint32_t>& requested)
{
  if constexpr(Traits::read_protection)
  {
    auto const& loaded = state_.wrp_active;
    auto const  kept   = Traits::pcrop_kept(loaded);
    auto const  size   = banks().size;
    for(std::uint32_t bank = 0; bank < bank_count(); ++bank)
    {
      auto const base = bank_start(bank);
      auto const area = kept ? Traits::pcrop_area(loaded, bank) : std::nullopt;
      for(std::uint32_t page = 0; page < size / Traits::page_bytes; ++page)
      {
        auto const first = page * Traits::page_bytes;
        if(area and first <= area->second and area->first < first + Traits::page_bytes)
        {
          continue;
        }
        std::vector<std::byte> const erased(Traits::page_bytes, std::byte{0xff});
        static_cast<void>(ctx_.services.write_block(base + first, erased, initiator::debugger));
        forget_torn(base + first, Traits::page_bytes);
      }
      if(not area)
      {
        extension_.banks_erased |= 1u << bank;
      }
    }
    sync_watches();
    for(auto const index : Traits::pcrop_words)
    {
      requested[index] = kept ? state_.wrp[index] : Traits::wrp_production(variant_, index);
    }
    for(auto* const peer : ctx_.peers.all())
    {
      if(auto* const listener = dynamic_cast<read_protection_listener*>(peer))
      {
        listener->on_read_protection_regression();
      }
    }
  }
}

template <typename Traits> void flash_model<Traits>::write_option_area()
{
  if constexpr(not Traits::option_area.empty())
  {
    for(auto const [at, word] : std::views::zip(Traits::option_area, state_.wrp))
    {
      auto const bytes =
          std::bit_cast<std::array<std::byte, 8>>(std::uint64_t{word} | std::uint64_t{~word} << 32);
      static_cast<void>(ctx_.services.write_block(at, bytes, initiator::debugger));
    }
  }
}

template <typename Traits> auto flash_model<Traits>::option_locked() const -> bool
{
  auto const found = unit_.find(unit_role::option_lock);
  return found and get(regs_, *found) != 0;
}

template <typename Traits> void flash_model<Traits>::power_cut()
{
  auto const which = static_cast<operation>(state_.running);
  if(which == operation::none)
  {
    return;
  }
  state_.running = static_cast<std::uint8_t>(operation::none);
  if(which == operation::otp_program)
  {
    tear_otp();
    return;
  }
  auto const now   = ctx_.clock.since_power_on().ps;
  auto const total = static_cast<std::uint64_t>(duration_of(which, state_.length).count()) * 1000u;
  auto const left  = state_.due_ps > now ? state_.due_ps - now : 0;
  auto const lines = state_.length / Traits::program_bytes;
  auto const full =
      total == 0
          ? lines
          : static_cast<std::uint32_t>(
                static_cast<unsigned __int128>(lines) * (total - std::min(total, left)) / total);
  if(which == operation::program)
  {
    tear_program(full);
  }
  else
  {
    tear_erase(full);
  }
  sync_watches();
}

template <typename Traits>
auto flash_model<Traits>::duration_of(operation which, std::uint32_t length) const
    -> std::chrono::nanoseconds
{
  constexpr auto const& timing = Traits::timing;
  switch(which)
  {
    case operation::program:
      if constexpr(Traits::row_bytes != 0)
      {
        if(extension_.row_open and length == Traits::program_bytes)
        {
          return Traits::row_program / (Traits::row_bytes / Traits::program_bytes);
        }
      }
      return length == Traits::program_bytes
               ? options_.quad_word_program.value_or(timing.quad_word_program)
               : options_.burst_program.value_or(timing.burst_program);
    case operation::otp_program:
      return options_.quad_word_program.value_or(timing.quad_word_program) * (length / 2);
    case operation::page_erase:
      return options_.page_erase.value_or(timing.page_erase);
    case operation::bank_erase:
      return options_.bank_erase.value_or(timing.bank_erase);
    case operation::mass_erase:
    case operation::none:
      break;
  }
  return options_.mass_erase.value_or(timing.mass_erase);
}

template <typename Traits>
auto flash_model<Traits>::refused(
    std::uint32_t              at,
    std::span<std::byte const> target,
    std::span<std::byte const> data) const -> bool
{
  if constexpr(Traits::force_write)
  {
    return false;
  }
  if constexpr(Traits::otp_kind == otp_program::once)
  {
    if(at >= Traits::otp_area.first and at <= Traits::otp_area.last)
    {
      return not all_of_byte(target, std::byte{0xff});
    }
  }
  for(std::size_t line = 0; line < data.size(); line += Traits::program_bytes)
  {
    auto const old       = target.subspan(line, Traits::program_bytes);
    auto const zero_data = all_of_byte(data.subspan(line, Traits::program_bytes), std::byte{0});
    if((Traits::zeroed_line_refused and all_of_byte(old, std::byte{0}))
       or (not all_of_byte(old, std::byte{0xff}) and not zero_data))
    {
      return true;
    }
  }
  auto const first = std::ranges::lower_bound(state_.torn, at);
  return first != state_.torn.end() and *first < at + data.size();
}

template <typename Traits>
auto flash_model<Traits>::buffered() const -> std::array<std::byte, Traits::buffer_bytes>
{
  std::array<std::byte, Traits::buffer_bytes> data{};
  for(std::size_t i = 0; i < data.size(); ++i)
  {
    data[i] = static_cast<std::byte>(state_.buffer[i / 4] >> (8 * (i % 4)));
  }
  return data;
}

template <typename Traits> void flash_model<Traits>::tear_program(std::uint32_t full)
{
  std::array<std::byte, Traits::buffer_bytes> target_bytes{};
  auto const                                  target = std::span{target_bytes}.first(state_.length);
  auto                                        data_bytes = buffered();
  auto const                                  data = std::span{data_bytes}.first(state_.length);
  if(not ctx_.services.read_block(state_.target, target, initiator::debugger)
     or refused(state_.target, target, data))
  {
    return;
  }
  auto const done = full * Traits::program_bytes;
  if(done < data.size())
  {
    for(std::size_t i = done; i < done + Traits::program_bytes / 2; ++i)
    {
      data[i] &= target[i];
    }
    std::ranges::copy(
        target.subspan(done + Traits::program_bytes / 2),
        data.begin() + done + Traits::program_bytes / 2);
    auto const line = state_.target + done;
    state_.torn.insert(std::ranges::upper_bound(state_.torn, line), line);
  }
  static_cast<void>(ctx_.services.write_block(state_.target, data, initiator::debugger));
}

template <typename Traits> void flash_model<Traits>::tear_erase(std::uint32_t full)
{
  auto const                   done = full * Traits::program_bytes;
  std::vector<std::byte> const erased(done, std::byte{0xff});
  static_cast<void>(ctx_.services.write_block(state_.target, erased, initiator::debugger));
  forget_torn(state_.target, done);
  if(done >= state_.length)
  {
    return;
  }
  std::array<std::byte, Traits::program_bytes> old{};
  auto const                                   line = state_.target + done;
  if(not ctx_.services.read_block(line, old, initiator::debugger)
     or all_of_byte(old, std::byte{0xff}))
  {
    return;
  }
  auto const at = std::ranges::lower_bound(state_.torn, line);
  if(at == state_.torn.end() or *at != line)
  {
    state_.torn.insert(at, line);
  }
}

template <typename Traits>
void flash_model<Traits>::forget_torn(std::uint32_t from, std::uint32_t length)
{
  auto const first = std::ranges::lower_bound(state_.torn, from);
  auto const last  = std::ranges::lower_bound(state_.torn, from + length);
  state_.torn.erase(first, last);
}

template <typename Traits> void flash_model<Traits>::sync_watches()
{
  std::vector<std::uint32_t> gone;
  std::vector<std::uint32_t> added;
  std::ranges::set_difference(watched_, state_.torn, std::back_inserter(gone));
  std::ranges::set_difference(state_.torn, watched_, std::back_inserter(added));
  for(auto const line : gone)
  {
    ctx_.services.watch_reads(line, Traits::program_bytes, false);
  }
  for(auto const line : added)
  {
    ctx_.services.watch_reads(line, Traits::program_bytes, true);
  }
  watched_ = state_.torn;
}

template <typename Traits> auto flash_model<Traits>::banks() const -> bank_geometry
{
  contract_assert(storage_ != nullptr);
  return {
      .base = static_cast<std::uint32_t>(storage_->start), .size = storage_->size / bank_count()};
}

template <typename Traits> auto flash_model<Traits>::bank_count() const -> std::uint32_t
{
  if constexpr(Traits::single_bank_max != 0)
  {
    if(storage_ != nullptr
       and storage_->size <= Traits::single_bank_max
       and not state_.wrp_active.empty()
       and (state_.wrp_active.front() & Traits::dual_bank_bit) == 0)
    {
      return 1;
    }
  }
  return 2;
}

template <typename Traits>
auto flash_model<Traits>::bank_of(std::uint32_t at) const -> std::uint32_t
{
  auto const [base, size] = banks();
  return ((at - base) / size) ^ (swapped_ ? 1u : 0u);
}

template <typename Traits>
auto flash_model<Traits>::bank_base(std::uint32_t at) const -> std::uint32_t
{
  auto const [base, size] = banks();
  return base + (at - base) / size * size;
}

template <typename Traits>
auto flash_model<Traits>::page_secure(address at) const -> std::optional<bool>
{
  return page_rule(at).transform([](page_policy const& page) { return page.secure; });
}

template <typename Traits>
auto flash_model<Traits>::page_rule(address at) const -> std::optional<page_policy>
{
  if(not pages_ruled() or storage_ == nullptr)
  {
    return std::nullopt;
  }
  auto const region = std::ranges::find_if(ctx_.part.regions, [&](region_desc const& r) {
    return r.controller == desc_.name and at >= r.start and at - r.start < r.size;
  });
  if(region == ctx_.part.regions.end() or is_otp_region(*region))
  {
    return std::nullopt;
  }
  return rule_of(physical(*region, at));
}

template <typename Traits> auto flash_model<Traits>::pages_ruled() const -> bool
{
  return (Traits::privilege_without_trustzone and not ctx_.trustzone)
      or ((ctx_.trustzone or Traits::hide_without_trustzone)
          and option_words_.size() == Traits::option_registers.size());
}

template <typename Traits> auto flash_model<Traits>::rule_of(std::uint32_t at) const -> page_policy
{
  page_policy policy{.privileged = block_bit(privileged_blocks_, at)};
  if(ctx_.trustzone)
  {
    policy.secure = block_bit(secure_blocks_, at);
  }
  if(Traits::option_registers.empty() or option_words_.size() != Traits::option_registers.size())
  {
    return policy;
  }
  auto const bank        = bank_of(at);
  auto const page        = (at - bank_base(at)) / Traits::page_bytes;
  auto const first       = option_words_[Traits::watermark_words[bank]].second;
  auto const top         = Traits::watermark_top(variant_);
  auto const watermarked = (first & top) <= page and page <= (first >> 16 & top);
  auto const hide        = unit_.find(bank == 0 ? unit_role::hide_bank1 : unit_role::hide_bank2);
  auto const extension =
      unit_.find(bank == 0 ? unit_role::hide_extension1 : unit_role::hide_extension2);
  auto const* const isolation = this->isolation();
  policy.secure               = policy.secure or (ctx_.trustzone and watermarked);
  policy.hidden               = Traits::hidden(
      {.watermark       = first,
       .area            = option_words_[Traits::hide_words[bank]].second,
       .access_disabled = hide and get(regs_, *hide) != 0,
       .extension       = extension ? get(regs_, *extension) : 0,
       .level           = isolation != nullptr ? isolation->isolation_level() : std::uint8_t{0},
       .page            = page,
       .top             = top});
  return policy;
}

template <typename Traits>
auto flash_model<Traits>::block_bit(std::span<std::uint32_t const> words, std::uint32_t at) const
    -> bool
{
  auto const page = (at - bank_base(at)) / Traits::page_bytes;
  auto const index =
      bank_of(at) * Traits::block_registers_per_bank + page / pages_per_block_register;
  if(index >= words.size() or words[index] == ~0u)
  {
    return false;
  }
  return (regs_.peek(words[index]) >> (page % pages_per_block_register) & 1u) != 0;
}

template <typename Traits> auto flash_model<Traits>::secure_page_size() const -> std::uint32_t
{
  return Traits::page_bytes;
}

template <typename Traits> auto flash_model<Traits>::secure_function() const -> bool
{
  if(not ctx_.trustzone or storage_ == nullptr)
  {
    return false;
  }
  auto const [base, size] = banks();
  auto any                = false;
  for(std::uint32_t at = base; not any and at - base < 2 * size; at += Traits::page_bytes)
  {
    any = rule_of(at).secure;
  }
  return any != (get(regs_, unit_[unit_role::invert]) != 0);
}

template <typename Traits> auto flash_model<Traits>::secure_word() const -> std::uint32_t
{
  return secure_function() ? 1u : 0u;
}

template <typename Traits>
auto flash_model<Traits>::bank_start(std::uint32_t bank) const -> std::uint32_t
{
  auto const [base, size] = banks();
  return base + (bank ^ (swapped_ ? 1u : 0u)) * size;
}

template <typename Traits>
void flash_model<Traits>::on_memory_read(
    region_desc const& region,
    address            addr,
    std::uint8_t       size,
    access_ctx)
{
  auto const at = physical(region, addr);
  if constexpr(Traits::row_bytes != 0)
  {
    if(extension_.row_open and row_watch_ and at - row_watch_->first < row_watch_->second)
    {
      abort_row();
    }
  }
  if constexpr(Traits::otp_kind == otp_program::half_word)
  {
    if(in_otp(at))
    {
      otp_read(at, size);
      return;
    }
  }
  auto const first = at & ~(Traits::program_bytes - 1);
  auto const last  = (at + size - 1) & ~(Traits::program_bytes - 1);
  for(auto line = first; line <= last; line += Traits::program_bytes)
  {
    if(std::ranges::binary_search(state_.torn, line))
    {
      report_double_error(line);
    }
  }
}

template <typename Traits> void flash_model<Traits>::report_double_error(std::uint32_t line)
{
  record_double_error(ecc_place_of(line), false, 0);
}

template <typename Traits>
void flash_model<Traits>::record_double_error(ecc_place place, bool otp, std::uint32_t data)
{
  if(get(regs_, unit_[unit_role::ecc_detect]) != 0
     or get(regs_, unit_[unit_role::ecc_correct]) != 0)
  {
    return;
  }
  update(regs_, unit_[unit_role::ecc_address], place.address);
  update(regs_, unit_[unit_role::ecc_bank], place.bank);
  if(auto const field = unit_.find(unit_role::ecc_otp))
  {
    update(regs_, *field, otp ? 1 : 0);
  }
  if(auto const field = unit_.find(unit_role::ecc_data))
  {
    update(regs_, *field, data);
  }
  update(regs_, unit_[unit_role::ecc_detect], 1);
  if(otp and ecc_nmi_masked())
  {
    return;
  }
  ctx_.nmi.raise();
}

template <typename Traits> auto flash_model<Traits>::ecc_nmi_masked() -> bool
{
  if(not mask_linked_ and not ctx_.peers.all().empty())
  {
    mask_linked_ = true;
    for(auto* const peer : ctx_.peers.all())
    {
      if(auto const* const source = dynamic_cast<ecc_nmi_mask_source const*>(peer))
      {
        mask_source_ = source;
        break;
      }
    }
  }
  return mask_source_ != nullptr and mask_source_->ecc_nmi_masked();
}

template <typename Traits> void flash_model<Traits>::watch_otp()
{
  if constexpr(Traits::otp_kind == otp_program::half_word)
  {
    if(std::ranges::any_of(ctx_.part.regions, [this](region_desc const& region) {
         return region.controller == desc_.name and is_otp_region(region);
       }))
    {
      ctx_.services.watch_reads(
          Traits::otp_area.first, Traits::otp_area.last - Traits::otp_area.first + 1, true);
    }
  }
}

template <typename Traits> void flash_model<Traits>::otp_read(std::uint32_t at, std::uint8_t size)
{
  if constexpr(Traits::otp_kind == otp_program::half_word)
  {
    if(size != 2 and size != 4)
    {
      auto const unit = unit_[unit_role::ecc_detect];
      this->warn_once_or_refuse(
          otp_load_logged_, register_of(Traits::unit_fields, unit_role::ecc_detect), unit.offset,
          "an 8-bit or 64-bit load of the OTP area is an AHB bus error on silicon, RM0481 7.3.4 "
          "step 6 and Table 81: the load returns its data");
    }
    auto const bit_of = [](std::vector<std::uint32_t> const& bits, std::uint32_t half) {
      return half / 32 < bits.size() and (bits[half / 32] >> (half % 32) & 1u) != 0;
    };
    for(auto half = at & ~1u; half < at + size; half += 2)
    {
      std::array<std::byte, 2> bytes{};
      if(not ctx_.services.read_block(half, bytes, initiator::debugger))
      {
        continue;
      }
      auto const unit = (half - Traits::otp_area.first) / 2;
      auto const data = static_cast<std::uint32_t>(
          std::to_integer<unsigned>(bytes[0]) | std::to_integer<unsigned>(bytes[1]) << 8);
      if(bit_of(state_.otp_bad, unit)
         or (data == 0xffff and not bit_of(state_.otp_programmed, unit)))
      {
        record_double_error(ecc_place_of(half), true, data);
      }
    }
  }
}

template <typename Traits>
auto flash_model<Traits>::ecc_place_of(std::uint32_t line) const -> ecc_place
{
  if constexpr(Traits::otp_kind != otp_program::none)
  {
    if(line >= Traits::otp_area.first and line <= Traits::otp_area.last)
    {
      return {.bank = 0, .address = Traits::otp_ecc_address(line - Traits::otp_area.first)};
    }
  }
  return {.bank = bank_of(line), .address = Traits::ecc_address(line, bank_base(line))};
}

template <typename Traits> auto flash_model<Traits>::busy() const -> bool
{
  return static_cast<operation>(state_.running) != operation::none;
}

template <typename Traits>
auto flash_model<Traits>::field_of(bool secure, set_role role) const -> field_ref
{
  return sets_[set_index(secure)].fields[role];
}

template <typename Traits>
auto flash_model<Traits>::value_of(bool secure, set_role role, std::uint32_t word) const
    -> std::uint32_t
{
  auto const found = sets_[set_index(secure)].fields.find(role);
  return found ? found->of(word) : 0;
}

template <typename Traits>
auto flash_model<Traits>::unit_value(unit_role role) const -> std::uint32_t
{
  auto const found = unit_.find(role);
  return found ? get(regs_, *found) : 0;
}

template <typename Traits> auto flash_model<Traits>::flag(bool secure, set_role role) const -> bool
{
  auto const found = sets_[set_index(secure)].fields.find(role);
  return found and get(regs_, *found) != 0;
}

template <typename Traits> void flash_model<Traits>::set_busy(bool on)
{
  update(regs_, field_of(false, set_role::busy), on ? 1 : 0);
  if(ctx_.trustzone)
  {
    update(regs_, field_of(true, set_role::busy), on ? 1 : 0);
  }
}

template <typename Traits> void flash_model<Traits>::set_waiting(bool on)
{
  for(auto const secure : {false, true})
  {
    if(secure and not ctx_.trustzone)
    {
      continue;
    }
    if(auto const open = sets_[set_index(secure)].fields.find(set_role::buffer_open))
    {
      update(regs_, *open, on ? 1 : 0);
    }
  }
}

template <typename Traits> auto flash_model<Traits>::errors_pending(bool secure) const -> bool
{
  return std::ranges::any_of(error_roles, [&](set_role role) { return flag(secure, role); })
      or (not secure and unit_value(unit_role::option_error) != 0);
}

template <typename Traits> void flash_model<Traits>::interrupt()
{
  auto const raised = [this](bool secure) {
    auto const option_error = not secure
                          and unit_value(unit_role::option_error) != 0
                          and unit_value(unit_role::option_error_irq) != 0;
    return (flag(secure, set_role::end) and flag(secure, set_role::end_irq))
        or (flag(secure, set_role::operation_error) and flag(secure, set_role::error_irq))
        or std::ranges::any_of(
               Traits::error_enables,
               [&](error_enable const& pair) {
                 return flag(secure, pair.flag) and flag(secure, pair.enable);
               })
        or option_error;
  };
  drive(line_, raised(false));
  if(secure_line_ != nullptr)
  {
    drive(*secure_line_, raised(true));
  }
}

template <typename Traits> void flash_model<Traits>::fail(bool secure, set_role role)
{
  fail(secure, field_of(secure, role));
}

template <typename Traits> void flash_model<Traits>::fail(bool secure, field_ref flagged)
{
  update(regs_, flagged, 1);
  close_row();
  if(flag(secure, set_role::error_irq))
  {
    update(regs_, field_of(secure, set_role::operation_error), 1);
  }
  auto const owner = secure == secure_.running_secure;
  if(not busy() or owner)
  {
    state_.filled = 0;
    set_waiting(false);
  }
  if(busy() and owner)
  {
    state_.running = static_cast<std::uint8_t>(operation::none);
    state_.held.clear();
    set_busy(false);
    update(regs_, field_of(secure_.running_secure, set_role::start), 0);
  }
  interrupt();
}

template <typename Traits> void flash_model<Traits>::hold_hsi16(bool held)
{
  for(auto* const peer : ctx_.peers.all())
  {
    if(auto* const source = dynamic_cast<hsi16_source*>(peer))
    {
      source->hold_hsi16(held);
    }
  }
}

template <typename Traits> void flash_model<Traits>::illegal_access(std::string_view enable_field)
{
  if(not events_linked_ and not ctx_.peers.all().empty())
  {
    events_linked_ = true;
    for(auto* const peer : ctx_.peers.all())
    {
      if(auto* const tzic = dynamic_cast<illegal_access_controller*>(peer))
      {
        if(tzic->source("FLASHIE") and tzic->source("FLASH_REGIE"))
        {
          events_ = tzic;
          break;
        }
      }
    }
  }
  if(events_ != nullptr)
  {
    if(auto const source = events_->source(enable_field))
    {
      events_->illegal_access(*source);
    }
  }
}

template <typename Traits>
auto flash_model<Traits>::register_refused(std::uint32_t word, access_ctx ctx, bool write) -> bool
{
  auto const in = [word](std::span<std::uint32_t const> words) {
    return std::ranges::contains(words, word);
  };
  if(not ctx_.trustzone)
  {
    if(in(privileged_blocks_))
    {
      return write and not ctx.privileged;
    }
    return in(secure_words_) or in(secure_blocks_);
  }
  if(in(secure_words_))
  {
    if(not ctx.secure)
    {
      if(ctx.by != initiator::debugger)
      {
        illegal_access("FLASH_REGIE");
      }
      return true;
    }
    return not ctx.privileged and get(regs_, (*privilege_)[privilege_role::secure]) != 0;
  }
  if(in(secure_blocks_))
  {
    if(write and not ctx.secure)
    {
      if(ctx.by != initiator::debugger)
      {
        illegal_access("FLASH_REGIE");
      }
      return true;
    }
    return false;
  }
  if(in(privileged_blocks_))
  {
    return write and not ctx.privileged;
  }
  if(word == privilege_word_)
  {
    return false;
  }
  return not ctx.privileged and get(regs_, (*privilege_)[privilege_role::nonsecure]) != 0;
}

template <typename Traits>
auto flash_model<Traits>::writable(
    std::uint32_t from,
    std::uint32_t length,
    bool          secure,
    bool          privileged) -> bool
{
  auto allowed = true;
  auto event   = false;
  for(auto at = from; at - from < length; at += Traits::page_bytes)
  {
    auto const rule = rule_of(at);
    event           = event or rule.secure != secure;
    allowed         = allowed
          and rule.secure == secure
          and not rule.hidden
          and (privileged or not rule.privileged);
  }
  if(event)
  {
    illegal_access("FLASHIE");
  }
  return allowed;
}

template <typename Traits>
void flash_model<Traits>::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if constexpr(Traits::row_bytes != 0)
  {
    if(kind == row_timeout)
    {
      if(payload == extension_.fast_generation and flag(false, set_role::fast_program))
      {
        fail(false, set_role::fast_error);
      }
      return;
    }
  }
  if(kind != operation_end or payload != state_.generation or not busy())
  {
    return;
  }
  finish();
}

template <typename Traits>
auto flash_model<Traits>::on_write(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    std::uint32_t  old,
    std::uint32_t  value,
    access_ctx     ctx) -> std::expected<void, bus_error>
{
  written_      = merge_write(0, offset, size, value);
  written_word_ = offset & ~3u;
  access_       = ctx;
  if(register_refused(written_word_, ctx, true))
  {
    return {};
  }
  auto const done = base::on_write(regs, offset, size, old, value, ctx);
  if(std::exchange(rejected_, false))
  {
    return std::unexpected{bus_error::denied};
  }
  return done;
}

template <typename Traits>
auto flash_model<Traits>::on_memory_write(
    region_desc const& region,
    address            addr,
    std::uint8_t       size,
    std::uint32_t      value,
    access_ctx         ctx) -> std::expected<void, bus_error>
{
  if constexpr(Traits::otp_kind == otp_program::half_word)
  {
    if(in_otp(physical(region, addr)) and (size == 1 or (addr & 1u) != 0))
    {
      return std::unexpected{bus_error::denied};
    }
  }
  auto const       secure = ctx_.trustzone and ctx.secure;
  held_store const one{
      .addr    = physical(region, addr),
      .size    = size,
      .value   = value,
      .control = regs_.peek(sets_[set_index(secure)].control.offset),
      .dma     = ctx.by == initiator::dma,
      .attrs   = static_cast<std::uint8_t>(
          (secure ? held_secure : 0u) | (ctx.privileged ? held_privileged : 0u))};
  if(field_of(secure, set_role::program).of(one.control) != 0)
  {
    check_programming_delay("on a flash store with PG set");
  }
  if(busy())
  {
    hold(one);
    return {};
  }
  store(one);
  return {};
}

template <typename Traits> void flash_model<Traits>::hold(held_store const& one)
{
  state_.held.push_back(one);
}

template <typename Traits> void flash_model<Traits>::store(held_store const& one)
{
  auto const [addr, size, value, written, dma, attrs] = one;
  auto const secure                                   = (attrs & held_secure) != 0;
  auto const control = dma ? regs_.peek(sets_[set_index(secure)].control.offset) : written;
  auto const fast    = value_of(secure, set_role::fast_program, control) != 0;
  auto const fault   = [&](set_role role) {
    fail(secure, role);
    if(fast)
    {
      fail(secure, set_role::fast_error);
    }
  };
  if constexpr(Traits::row_bytes != 0)
  {
    if(fast and not extension_.row_open and state_.filled == 0)
    {
      check_row_clock();
      check_row_erased(addr);
    }
  }
  if(in_otp(addr))
  {
    if(not otp_store_allowed(addr, secure, fast))
    {
      return;
    }
    if constexpr(Traits::otp_kind == otp_program::half_word)
    {
      otp_halfword_store(addr, size, value, secure, control);
      return;
    }
  }
  else if(
      (pages_ruled() and not writable(addr, 1, secure, (attrs & held_privileged) != 0))
      or wrp_protected(addr, 1)
      or info_refused(addr))
  {
    fault(set_role::protection_error);
    return;
  }
  if(not fast and field_of(secure, set_role::program).of(control) == 0)
  {
    fail(secure, set_role::sequence_error);
    return;
  }
  if(state_.filled == 0 and errors_pending(secure))
  {
    fail(secure, set_role::sequence_error);
    return;
  }
  if(state_.filled != 0 and secure_.buffer_secure != secure)
  {
    fail(secure, Traits::force_write ? set_role::inconsistency_error : set_role::sequence_error);
    return;
  }
  if constexpr(Traits::force_write)
  {
    if(Traits::erase_selected([&](set_role role) { return value_of(secure, role, control); }))
    {
      fail(secure, set_role::sequence_error);
      return;
    }
    fill(addr, size, value, secure);
    return;
  }
  if(size != 4)
  {
    fault(set_role::size_error);
    return;
  }
  auto const next =
      state_.buffer_addr + 4 * static_cast<std::uint32_t>(std::popcount(state_.filled));
  if(state_.filled == 0)
  {
    state_.burst = value_of(secure, set_role::burst, control) != 0;
    if(addr % (state_.burst ? Traits::buffer_bytes : Traits::program_bytes) != 0)
    {
      fault(set_role::alignment_error);
      return;
    }
    if constexpr(Traits::row_bytes != 0)
    {
      if(fast and extension_.row_open
         and (addr / Traits::row_bytes != extension_.row_base / Traits::row_bytes
              or addr <= extension_.row_last))
      {
        fault(set_role::alignment_error);
        return;
      }
    }
    state_.buffer_addr    = addr;
    secure_.buffer_secure = secure;
    set_waiting(true);
  }
  else if(
      state_.burst
          ? addr != next
          : addr < state_.buffer_addr or addr >= state_.buffer_addr + Traits::program_bytes)
  {
    fault(set_role::alignment_error);
    return;
  }
  auto const length   = state_.burst ? Traits::buffer_bytes : Traits::program_bytes;
  auto const word     = (addr - state_.buffer_addr) / 4;
  state_.buffer[word] = value;
  state_.filled |= 1u << word;
  if(std::cmp_not_equal(std::popcount(state_.filled), length / 4))
  {
    return;
  }
  set_waiting(false);
  if constexpr(Traits::row_bytes != 0)
  {
    if(fast)
    {
      if(not extension_.row_open)
      {
        open_row(state_.buffer_addr);
      }
      extension_.row_last = state_.buffer_addr;
    }
  }
  start(operation::program, state_.buffer_addr, length, secure);
}

template <typename Traits>
void flash_model<Traits>::fill(
    std::uint32_t addr,
    std::uint8_t  size,
    std::uint32_t value,
    bool          secure)
{
  auto const line  = addr & ~(Traits::program_bytes - 1);
  auto const first = addr - line;
  if(state_.filled == 0)
  {
    state_.buffer_addr    = line;
    secure_.buffer_secure = secure;
    std::ranges::fill(state_.buffer, ~0u);
    set_waiting(true);
  }
  else if(line != state_.buffer_addr)
  {
    fail(secure, set_role::inconsistency_error);
    return;
  }
  if(first + size > Traits::program_bytes)
  {
    fail(secure, set_role::inconsistency_error);
    return;
  }
  auto const bytes = ((1u << size) - 1) << first;
  if((state_.filled & bytes) != 0)
  {
    fail(secure, set_role::strobe_error);
    return;
  }
  for(std::uint32_t i = 0; i < size; ++i)
  {
    auto const at   = first + i;
    auto&      out  = state_.buffer[at / 4];
    auto const lane = 8 * (at % 4);
    out             = (out & ~(0xffu << lane)) | ((value >> (8 * i) & 0xffu) << lane);
  }
  state_.filled |= bytes;
  if(state_.filled != (1u << Traits::program_bytes) - 1)
  {
    return;
  }
  set_waiting(false);
  start(operation::program, state_.buffer_addr, Traits::program_bytes, secure);
}

template <typename Traits> void flash_model<Traits>::force(bool secure)
{
  if(state_.filled == 0 or busy() or secure_.buffer_secure != secure)
  {
    return;
  }
  auto const data = buffered();
  if(all_of_byte(std::span{data}.first(Traits::program_bytes), std::byte{0xff}))
  {
    return;
  }
  set_waiting(false);
  start(operation::program, state_.buffer_addr, Traits::program_bytes, secure);
}

template <typename Traits>
void flash_model<Traits>::start(
    operation     which,
    std::uint32_t target,
    std::uint32_t length,
    bool          secure)
{
  state_.running         = static_cast<std::uint8_t>(which);
  secure_.running_secure = secure;
  state_.target          = target;
  state_.length          = length;
  set_busy(true);
  auto const delay = duration_of(which, length);
  state_.due_ps =
      ctx_.clock.since_power_on().ps + static_cast<std::uint64_t>(delay.count()) * 1000u;
  schedule_in(delay, operation_end, ++state_.generation);
}

template <typename Traits> void flash_model<Traits>::start_erase(bool secure, std::uint32_t control)
{
  auto const register_name = Traits::set_registers[set_index(secure)].control;
  check_programming_delay("on an erase START");
  if(storage_ == nullptr)
  {
    warn(register_name, "erase requested, but no flash region names FLASH as its controller");
    return;
  }
  auto const [base, bank_size] = banks();
  auto const field             = [&](set_role role) { return value_of(secure, role, control); };
  auto const command           = Traits::decode_erase(field);
  auto       target            = base;
  auto       length            = storage_->size;
  if(command.op != operation::mass_erase and command.bank >= bank_count())
  {
    update(regs_, field_of(secure, set_role::start), 0);
    return;
  }
  if(command.op == operation::page_erase)
  {
    auto const pages = bank_size / Traits::page_bytes;
    auto const page  = command.page;
    if(page >= pages)
    {
      update(regs_, field_of(secure, set_role::start), 0);
      if(not std::exchange(page_logged_, true))
      {
        warn(
            register_name, std::format(
                               "{} {} is past the {} pages of a bank: nothing is erased",
                               Traits::page_field, page, pages));
      }
      if(ctx_.strict_peripherals)
      {
        throw model_error(desc_.name, std::string{register_name}, reg(register_name).offset);
      }
      return;
    }
    target = bank_start(command.bank) + page * Traits::page_bytes;
    length = Traits::page_bytes;
  }
  else if(command.op == operation::bank_erase)
  {
    target = bank_start(command.bank);
    length = bank_size;
  }
  if((pages_ruled() and not writable(target, length, secure, access_.privileged))
     or wrp_protected(target, length))
  {
    fail(secure, set_role::protection_error);
    update(regs_, field_of(secure, set_role::start), 0);
    return;
  }
  start(command.op, target, length, secure);
}

template <typename Traits> void flash_model<Traits>::program(bool secure)
{
  std::array<std::byte, Traits::buffer_bytes> target_bytes{};
  auto const                                  target = std::span{target_bytes}.first(state_.length);
  auto const                                  data_bytes = buffered();
  auto const                                  data = std::span{data_bytes}.first(state_.length);
  state_.filled                                    = 0;
  auto const read = ctx_.services.read_block(state_.target, target, initiator::debugger);
  if constexpr(Traits::row_bytes != 0)
  {
    if(read and extension_.row_open)
    {
      std::array<std::byte, Traits::buffer_bytes> anded{};
      std::ranges::transform(target, data, anded.begin(), std::bit_and{});
      static_cast<void>(ctx_.services.write_block(
          state_.target, std::span{anded}.first(state_.length), initiator::debugger));
      return;
    }
  }
  if(not read or refused(state_.target, target, data))
  {
    fail(secure, set_role::program_error);
    return;
  }
  static_cast<void>(ctx_.services.write_block(state_.target, data, initiator::debugger));
}

template <typename Traits> void flash_model<Traits>::program_otp(std::uint32_t units, bool tear)
{
  if constexpr(Traits::otp_kind == otp_program::half_word)
  {
    if(state_.otp_programmed.size() != otp_half_words / 32)
    {
      state_.otp_programmed.assign(otp_half_words / 32, 0);
      state_.otp_bad.assign(otp_half_words / 32, 0);
    }
    std::array<std::byte, 4> bytes{};
    auto const               current = std::span{bytes}.first(state_.length);
    if(not ctx_.services.read_block(state_.target, current, initiator::debugger))
    {
      return;
    }
    for(std::uint32_t at = 0; at < state_.length; at += 2)
    {
      auto const unit = at / 2;
      if(unit > units or (unit == units and not tear))
      {
        break;
      }
      auto const half = (state_.target + at - Traits::otp_area.first) / 2;
      auto const word = half / 32;
      auto const mask = 1u << (half % 32);
      auto const old  = static_cast<std::uint16_t>(
          std::to_integer<unsigned>(current[at]) | std::to_integer<unsigned>(current[at + 1]) << 8);
      auto const data = static_cast<std::uint16_t>(state_.buffer[0] >> (8 * at));
      if(unit == units or (state_.otp_programmed[word] & mask) != 0 or old != 0xffff)
      {
        auto const merged = static_cast<std::uint16_t>(old & data);
        current[at]       = static_cast<std::byte>(merged & 0xff);
        current[at + 1]   = static_cast<std::byte>(merged >> 8);
        state_.otp_bad[word] |= mask;
      }
      else
      {
        current[at]     = static_cast<std::byte>(data & 0xff);
        current[at + 1] = static_cast<std::byte>(data >> 8);
      }
      state_.otp_programmed[word] |= mask;
    }
    static_cast<void>(ctx_.services.write_block(state_.target, current, initiator::debugger));
  }
}

template <typename Traits> void flash_model<Traits>::tear_otp()
{
  auto const units = state_.length / 2;
  auto const now   = ctx_.clock.since_power_on().ps;
  auto const total =
      static_cast<std::uint64_t>(duration_of(operation::otp_program, state_.length).count())
      * 1000u;
  auto const left = state_.due_ps > now ? state_.due_ps - now : 0;
  auto const full =
      total == 0
          ? units
          : static_cast<std::uint32_t>(
                static_cast<unsigned __int128>(units) * (total - std::min(total, left)) / total);
  program_otp(full, true);
}

template <typename Traits>
void flash_model<Traits>::otp_halfword_store(
    std::uint32_t addr,
    std::uint8_t  size,
    std::uint32_t value,
    bool          secure,
    std::uint32_t control)
{
  for(auto at = addr; at < addr + size; at += 2)
  {
    if((state_.otp_lock >> ((at - Traits::otp_area.first) / 64) & 1u) != 0)
    {
      fail(secure, set_role::protection_error);
      return;
    }
  }
  if(field_of(secure, set_role::program).of(control) == 0
     or Traits::erase_selected([&](set_role role) { return value_of(secure, role, control); })
     or errors_pending(secure)
     or state_.filled != 0)
  {
    fail(secure, set_role::sequence_error);
    return;
  }
  state_.buffer[0] = value;
  start(operation::otp_program, addr, size, secure);
}

template <typename Traits> void flash_model<Traits>::finish()
{
  auto const which  = static_cast<operation>(state_.running);
  auto const secure = secure_.running_secure;
  state_.running    = static_cast<std::uint8_t>(operation::none);
  set_busy(false);
  auto const errors = errors_pending(secure);
  if(which == operation::otp_program)
  {
    program_otp(state_.length / 2, false);
  }
  else if(which == operation::program)
  {
    program(secure);
  }
  else
  {
    std::vector<std::byte> const erased(state_.length, std::byte{0xff});
    static_cast<void>(ctx_.services.write_block(state_.target, erased, initiator::debugger));
    forget_torn(state_.target, state_.length);
    sync_watches();
    update(regs_, field_of(secure, set_role::start), 0);
    if(which == operation::mass_erase)
    {
      extension_.banks_erased = 3;
    }
    else if(which == operation::bank_erase)
    {
      extension_.banks_erased |= 1u << bank_of(state_.target);
    }
  }
  auto row_end = false;
  if constexpr(Traits::row_bytes != 0)
  {
    if(which == operation::program and extension_.row_open)
    {
      row_end = ++extension_.row_done == Traits::row_bytes / Traits::program_bytes;
    }
  }
  auto const row_running = extension_.row_open and not row_end;
  if(errors_pending(secure) == errors
     and not row_running
     and (Traits::end_flag_always or flag(secure, set_role::end_irq)))
  {
    update(regs_, field_of(secure, set_role::end), 1);
  }
  if(row_end)
  {
    close_row();
  }
  interrupt();
  for(auto const& one : std::exchange(state_.held, {}))
  {
    if(busy())
    {
      hold(one);
      continue;
    }
    store(one);
  }
  if constexpr(Traits::row_bytes != 0)
  {
    if(extension_.row_open and not busy())
    {
      fail(secure, set_role::miss_error);
      fail(secure, set_role::fast_error);
    }
  }
  if(not busy() and not hsi16_held())
  {
    hold_hsi16(false);
  }
}

template <typename Traits> auto flash_model<Traits>::hsi16_held() const -> bool
{
  if constexpr(not Traits::holds_hsi16)
  {
    return false;
  }
  return busy() or std::ranges::any_of(std::array{false, true}, [this](bool secure) {
           return (secure ? ctx_.trustzone : true)
              and (flag(secure, set_role::program)
                   or flag(secure, set_role::fast_program)
                   or flag(secure, set_role::start));
         });
}

template <typename Traits> auto flash_model<Traits>::active_range() const -> std::uint32_t
{
  std::uint32_t range = 1;
  for(auto* const peer : ctx_.peers.all())
  {
    if(auto const* const source = dynamic_cast<voltage_range_source const*>(peer))
    {
      range = source->active_level() + 1;
    }
  }
  return range;
}

template <typename Traits>
void flash_model<Traits>::check_programming_delay(std::string_view trigger)
{
  auto const field = unit_.find(unit_role::programming_delay);
  if(not field)
  {
    return;
  }
  auto const hclk = ctx_.clock.hz(hclk_);
  if(hclk == 0)
  {
    return;
  }
  auto const range    = active_range();
  auto const required = Traits::programming_delay(hclk, range);
  auto const delay    = get(regs_, *field);
  if(not required or delay >= *required)
  {
    return;
  }
  if(delay_logged_.emplace(hclk, range, delay).second or ctx_.strict_peripherals)
  {
    warn(
        access_register, std::format(
                             "{}: WRHIGHFREQ {} is below the {} {} asks for HCLK {} Hz in voltage "
                             "range {}, silicon would program out of timing",
                             trigger, delay, *required, Traits::latency_section, hclk, range));
  }
  if(ctx_.strict_peripherals)
  {
    throw model_error(desc_.name, std::string{access_register}, reg(access_register).offset);
  }
}

template <typename Traits> void flash_model<Traits>::check_row_clock()
{
  if constexpr(Traits::row_bytes != 0)
  {
    auto const hclk = ctx_.clock.hz(hclk_);
    if(hclk == 0 or hclk >= Traits::row_min_hclk)
    {
      return;
    }
    auto const control = Traits::set_registers[0].control;
    this->warn_once_or_refuse(
        row_clock_logged_, control, reg(control).offset,
        std::format(
            "FSTPG with HCLK {} Hz, below the {} Hz fast programming asks for: the model programs "
            "the row",
            hclk, Traits::row_min_hclk));
  }
}

template <typename Traits> void flash_model<Traits>::check_row_erased(std::uint32_t at)
{
  if constexpr(Traits::row_bytes != 0)
  {
    auto const bank = bank_of(at);
    if(storage_ == nullptr or bank > 1 or (extension_.banks_erased >> bank & 1u) != 0)
    {
      return;
    }
    auto const control = Traits::set_registers[0].control;
    this->warn_once_or_refuse(
        row_erase_logged_, control, reg(control).offset,
        std::format(
            "FSTPG row at {:#010x} in a bank with no mass erase since the last reset, which "
            "RM0351 3.3.7 asks for: the model programs the row",
            at));
  }
}

template <typename Traits>
void flash_model<Traits>::check_option_load_clock(std::uint32_t control, std::uint32_t old)
{
  auto const hz = ctx_.clock.hz(*option_clock_);
  if(hz < Traits::option_load_clock_max)
  {
    return;
  }
  if(ctx_.strict_peripherals)
  {
    regs_.poke(control, old);
  }
  auto const name = Traits::set_registers[0].control;
  this->warn_once_or_refuse(
      option_clock_logged_, name, control,
      std::format(
          "OBL_LAUNCH with {} at {} Hz, where ES0250 2.2.23 says the option byte loading can "
          "fail from {} Hz: the model loads the option bytes",
          Traits::option_load_clock, hz, Traits::option_load_clock_max));
}

template <typename Traits>
void flash_model<Traits>::check_erase_bank(
    bool          secure,
    std::uint32_t control,
    std::uint32_t old,
    std::uint32_t now)
{
  if constexpr(Traits::single_bank_max != 0)
  {
    auto const command =
        Traits::decode_erase([&](set_role role) { return value_of(secure, role, now); });
    if(storage_ == nullptr or command.op == operation::mass_erase or command.bank < bank_count())
    {
      return;
    }
    if(ctx_.strict_peripherals)
    {
      regs_.poke(control, old);
    }
    this->warn_once_or_refuse(
        bank_logged_, Traits::set_registers[set_index(secure)].control, control,
        "an erase of bank 2 on a flash that FLASH_OPTR.DUALBANK 0 makes one bank: nothing is "
        "erased");
  }
}

template <typename Traits> void flash_model<Traits>::open_row(std::uint32_t at)
{
  extension_.row_open = true;
  extension_.row_base = at & ~(Traits::row_bytes - 1);
  extension_.row_done = 0;
  watch_row();
}

template <typename Traits> void flash_model<Traits>::watch_row()
{
  if(storage_ == nullptr)
  {
    return;
  }
  auto const [base, size] = banks();
  auto const at           = extension_.row_base;
  if(at - base < 2 * size)
  {
    auto const start = bank_start(bank_of(at));
    row_watch_       = std::pair{start, size};
    ctx_.services.watch_reads(start, size, true);
  }
}

template <typename Traits> void flash_model<Traits>::close_row()
{
  extension_.row_open = false;
  if(auto const watch = std::exchange(row_watch_, std::nullopt))
  {
    ctx_.services.watch_reads(watch->first, watch->second, false);
  }
}

template <typename Traits> void flash_model<Traits>::abort_row()
{
  auto const control = Traits::set_registers[0].control;
  this->warn_once_or_refuse(
      row_read_logged_, control, reg(control).offset,
      "a load of the bank under a fast row aborts the row, RM0351 3.3.7: the double word in "
      "flight and the rest of the row are not programmed, no flag is set");
  close_row();
  state_.running = static_cast<std::uint8_t>(operation::none);
  state_.filled  = 0;
  state_.held.clear();
  set_waiting(false);
  set_busy(false);
  if(not hsi16_held())
  {
    hold_hsi16(false);
  }
}

template <typename Traits> void flash_model<Traits>::check_latency(std::string_view trigger)
{
  auto const hclk = ctx_.clock.hz(hclk_);
  if(hclk == 0)
  {
    return;
  }
  auto const range   = active_range();
  auto const latency = get(regs_, unit_[unit_role::latency]);
  auto const required =
      Traits::wait_states(hclk, range, unit_value(unit_role::low_power_read) != 0);
  if(required and latency >= *required)
  {
    return;
  }
  if(latency_logged_.emplace(hclk, range, latency).second or ctx_.strict_peripherals)
  {
    warn(
        access_register,
        required ? std::format(
                       "{}: LATENCY {} is below the {} wait states {} asks for HCLK {} Hz in "
                       "voltage range {}, silicon would read wrong data",
                       trigger, latency, *required, Traits::latency_section, hclk, range)
                 : std::format(
                       "{}: HCLK {} Hz is above the maximum of voltage range {}, {}", trigger, hclk,
                       range, Traits::latency_section));
  }
  if(ctx_.strict_peripherals)
  {
    throw model_error(desc_.name, std::string{access_register}, reg(access_register).offset);
  }
}

template <typename Traits> void flash_model<Traits>::save(std::vector<std::byte>& out) const
{
  if(ctx_.trustzone)
  {
    reflex::serde::bson::serializer{out}.dump(
        trustzone_flash_state{.flash = state_, .secure = secure_});
    return;
  }
  if constexpr(extended)
  {
    reflex::serde::bson::serializer{out}.dump(
        extended_flash_state{.flash = state_, .extension = extension_});
    return;
  }
  base::save(out);
}

template <typename Traits> void flash_model<Traits>::load(std::span<std::byte const> in)
{
  if(ctx_.trustzone)
  {
    auto loaded = reflex::serde::bson::deserializer{in}.load<trustzone_flash_state>();
    state_      = std::move(loaded.flash);
    secure_     = std::move(loaded.secure);
    ctx_.services.memory_policy_changed();
  }
  else if constexpr(extended)
  {
    auto loaded = reflex::serde::bson::deserializer{in}.load<extended_flash_state>();
    state_      = std::move(loaded.flash);
    close_row();
    extension_ = loaded.extension;
    if(extension_.row_open)
    {
      watch_row();
    }
  }
  else
  {
    base::load(in);
    if(pages_ruled())
    {
      ctx_.services.memory_policy_changed();
    }
  }
  option_changed_.clear();
  latency_logged_.clear();
  delay_logged_.clear();
  sync_watches();
  update_pcrop();
}

template <typename Traits> void flash_model<Traits>::on_poked(std::uint32_t)
{
  ctx_.services.memory_policy_changed();
  ctx_.services.end_after_instruction();
}

template <typename Traits> void flash_model<Traits>::on_clock_change()
{
  check_latency("after an HCLK change");
}

template <typename Traits> void flash_model<Traits>::on_voltage_range_change()
{
  check_latency("after a voltage range change");
}

template <typename Traits>
void flash_model<Traits>::access_written(std::uint32_t old, std::uint32_t now)
{
  auto const down = unit_.find(unit_role::power_down);
  if constexpr(extended)
  {
    if(down
       and not std::exchange(extension_.power_down_unlocked, false)
       and down->of(old) != down->of(now))
    {
      update(regs_, *down, down->of(old));
      now = regs_.peek(written_word_);
    }
  }
  if(down and down->of(old) == 0 and down->of(now) != 0 and access_.by != initiator::debugger)
  {
    if(ctx_.strict_peripherals)
    {
      regs_.poke(written_word_, old);
    }
    constexpr auto name =
        std::ranges::find(Traits::unit_fields, unit_role::power_down, &named_field<unit_role>::role)
            ->name.field;
    this->warn_once_or_refuse(
        power_down_logged_, access_register, written_word_,
        std::format(
            "{} puts the flash in power-down, which the model does not run: the flash stays "
            "readable",
            name));
  }
  check_latency(std::format("on a {} write", access_register));
}

template <typename Traits> void flash_model<Traits>::key_written(std::uint32_t, std::uint32_t now)
{
  key_written(false, now);
}

template <typename Traits>
void flash_model<Traits>::secure_key_written(std::uint32_t, std::uint32_t now)
{
  key_written(true, now);
}

template <typename Traits> void flash_model<Traits>::key_written(bool secure, std::uint32_t now)
{
  auto& first_key = secure ? secure_.first_key : state_.first_key;
  auto& locked_up = secure ? secure_.locked_up : state_.locked_up;
  regs_.poke(sets_[set_index(secure)].key.offset, 0);
  auto const locked = flag(secure, set_role::lock);
  if(not locked_up and locked and not first_key and now == key1)
  {
    first_key = true;
    return;
  }
  if(not locked_up and locked and first_key and now == key2)
  {
    first_key = false;
    update(regs_, field_of(secure, set_role::lock), 0);
    return;
  }
  first_key = false;
  locked_up = true;
  rejected_ = true;
}

template <typename Traits>
void flash_model<Traits>::option_key_written(std::uint32_t, std::uint32_t now)
{
  regs_.poke(reg(Traits::option_key_register).offset, 0);
  auto const armed = option_locked()
                 and not(Traits::option_key_needs_unlock and flag(false, set_role::lock))
                 and not state_.option_locked_up;
  if(armed and not state_.option_first_key and now == option_key1)
  {
    state_.option_first_key = true;
    return;
  }
  if(armed and state_.option_first_key and now == option_key2)
  {
    state_.option_first_key = false;
    update(regs_, unit_[unit_role::option_lock], 0);
    return;
  }
  state_.option_first_key = false;
  state_.option_locked_up = true;
  rejected_               = true;
}

template <typename Traits>
void flash_model<Traits>::power_down_key_written(std::uint32_t, std::uint32_t now)
{
  regs_.poke(reg(Traits::power_down_key_register).offset, 0);
  auto& keys = extension_;
  if(not keys.power_down_first_key and now == power_down_key1)
  {
    keys.power_down_first_key = true;
    return;
  }
  keys.power_down_unlocked  = keys.power_down_first_key and now == power_down_key2;
  keys.power_down_first_key = false;
}

template <typename Traits>
void flash_model<Traits>::control_written(std::uint32_t old, std::uint32_t now)
{
  control_written(false, old, now);
}

template <typename Traits>
void flash_model<Traits>::secure_control_written(std::uint32_t old, std::uint32_t now)
{
  control_written(true, old, now);
}

template <typename Traits>
void flash_model<Traits>::control_written(bool secure, std::uint32_t old, std::uint32_t now)
{
  auto const of = [&](set_role role, std::uint32_t word) {
    return value_of(secure, role, word) != 0;
  };
  auto const in = [&](std::uint32_t word) {
    return [&, word](set_role role) { return value_of(secure, role, word); };
  };
  auto const control = sets_[set_index(secure)].control.offset;
  if(of(set_role::lock, old))
  {
    regs_.poke(control, old);
    return;
  }
  auto const option_lock       = option_field(unit_role::option_lock, control);
  auto const option_start_bit  = option_field(unit_role::option_start, control);
  auto const option_load_field = option_field(unit_role::option_load, control);
  auto const erase_select = [&](std::uint32_t word) { return Traits::erase_selected(in(word)); };
  auto const other_held =
      ctx_.trustzone and (flag(not secure, set_role::program) or flag(not secure, set_role::start));
  auto const programs = [&](std::uint32_t word) {
    return of(set_role::program, word) or of(set_role::fast_program, word);
  };
  auto const hsi16_before = programs(old) or of(set_role::start, old) or other_held;
  auto const program_set  = programs(now) and not programs(old);
  auto const start_set    = of(set_role::start, now) and not of(set_role::start, old);
  auto const unlocked     = option_lock and option_lock->of(old) == 0;
  auto const option_start = unlocked and option_start_bit and option_start_bit->of(now) != 0;
  auto const waiting      = flag(false, set_role::buffer_open);
  auto       sequence     = false;
  if constexpr(Traits::force_write)
  {
    if(start_set and of(set_role::program, now))
    {
      sequence = true;
    }
  }
  else if(programs(now) and erase_select(now) and (program_set or not erase_select(old)))
  {
    sequence = true;
  }
  if(program_set and of(set_role::start, old))
  {
    sequence = true;
  }
  if((start_set or option_start) and waiting)
  {
    sequence = true;
  }
  if(start_set and option_start)
  {
    sequence = true;
  }
  if(ctx_.trustzone and not secure and start_set and access_.secure)
  {
    sequence = true;
  }
  if(option_lock)
  {
    auto const relock =
        option_lock->of(old) != 0 or option_lock->of(now) != 0 or of(set_role::lock, now);
    now = option_lock->with(now, relock ? 1 : 0);
  }
  if(option_start_bit)
  {
    now = option_start_bit->with(now, 0);
  }
  if(option_load_field)
  {
    if(not unlocked)
    {
      now = option_load_field->with(now, option_load_field->of(old));
    }
  }
  auto const start = field_of(secure, set_role::start);
  now              = start.with(now, start.of(old));
  auto launch      = false;
  auto forced      = false;
  if(auto const fw = sets_[set_index(secure)].fields.find(set_role::force_write))
  {
    forced = fw->of(now) != 0;
    now    = fw->with(now, 0);
  }
  if(start_set and not busy())
  {
    if(errors_pending(secure) or not erase_select(now) or Traits::erase_conflict(in(now)))
    {
      sequence = true;
    }
    if(not sequence)
    {
      now    = start.with(now, 1);
      launch = true;
    }
  }
  if(launch)
  {
    check_erase_bank(secure, control, old, now);
  }
  auto const load = unlocked and option_load_field and option_load_field->of(now) != 0;
  if(load and option_clock_)
  {
    check_option_load_clock(control, old);
  }
  if(load)
  {
    now = option_load_field->with(now, 0);
  }
  regs_.poke(control, now);
  if constexpr(Traits::row_bytes != 0)
  {
    if(of(set_role::fast_program, now) != of(set_role::fast_program, old))
    {
      ++extension_.fast_generation;
      if(of(set_role::fast_program, now))
      {
        schedule_in(Traits::row_timeout, row_timeout, extension_.fast_generation);
      }
    }
  }
  if(option_start and not sequence and not busy())
  {
    program_options();
    warn_dropped_options();
  }
  if(load)
  {
    ctx_.services.request_reset(reset_kind::option_load);
  }
  if(sequence)
  {
    fail(secure, set_role::sequence_error);
  }
  if(launch)
  {
    start_erase(secure, now);
    if(not busy())
    {
      update(regs_, start, 0);
    }
  }
  if(forced)
  {
    force(secure);
  }
  auto const hsi16_after = hsi16_held();
  if(hsi16_after != hsi16_before)
  {
    hold_hsi16(hsi16_after);
  }
  interrupt();
}

template <typename Traits>
void flash_model<Traits>::status_written(std::uint32_t old, std::uint32_t)
{
  status_written(false, old);
}

template <typename Traits>
void flash_model<Traits>::secure_status_written(std::uint32_t old, std::uint32_t)
{
  status_written(true, old);
}

template <typename Traits> void flash_model<Traits>::status_written(bool secure, std::uint32_t old)
{
  auto const& set = sets_[set_index(secure)];
  regs_.poke(set.status.offset, old & ~(written_ & set.clearable));
  interrupt();
}

template <typename Traits> void flash_model<Traits>::clear_written(std::uint32_t, std::uint32_t now)
{
  apply_crosses(sets_[0].clears, now);
  regs_.poke(written_word_, 0);
  interrupt();
}

template <typename Traits>
void flash_model<Traits>::secure_clear_written(std::uint32_t, std::uint32_t now)
{
  apply_crosses(sets_.back().clears, now);
  regs_.poke(written_word_, 0);
  interrupt();
}

template <typename Traits>
void flash_model<Traits>::option_control_written(std::uint32_t old, std::uint32_t now)
{
  auto const lock      = unit_[unit_role::option_lock];
  auto const start     = unit_[unit_role::option_start];
  auto const unlocked  = lock.of(old) == 0;
  auto const requested = unlocked and start.of(now) != 0;
  auto       kept      = unlocked ? now : old;
  kept                 = lock.with(kept, lock.of(old) | lock.of(now));
  kept                 = start.with(kept, 0);
  regs_.poke(written_word_, kept);
  if(requested and not busy())
  {
    if(flag(false, set_role::buffer_open) or errors_pending(false))
    {
      fail(false, set_role::sequence_error);
      return;
    }
    program_options();
    warn_dropped_options();
  }
  interrupt();
}

template <typename Traits>
void flash_model<Traits>::secure_block_written(std::uint32_t old, std::uint32_t now)
{
  auto const index   = std::ranges::find(secure_blocks_, written_word_) - secure_blocks_.begin();
  auto const partner = privileged_blocks_[static_cast<std::size_t>(index)];
  auto const allowed = access_.privileged or partner == ~0u ? ~0u : ~regs_.peek(partner);
  auto const kept    = (now & allowed) | (old & ~allowed);
  regs_.poke(written_word_, kept);
  policy_written(old, kept);
}

template <typename Traits>
void flash_model<Traits>::hide_written(std::uint32_t old, std::uint32_t now)
{
  regs_.poke(written_word_, old | now);
  policy_written(old, old | now);
}

template <typename Traits>
void flash_model<Traits>::extension_written(std::uint32_t old, std::uint32_t now)
{
  auto const* const isolation = this->isolation();
  auto              kept      = old;
  if(isolation == nullptr or isolation->isolation_level() <= 2)
  {
    for(auto const role : {unit_role::hide_extension1, unit_role::hide_extension2})
    {
      auto const bits = unit_[role];
      kept            = bits.with(kept, std::max(bits.of(old), bits.of(now)));
    }
  }
  regs_.poke(written_word_, kept);
}

template <typename Traits> auto flash_model<Traits>::isolation() const -> temporal_isolation const*
{
  if(not isolation_resolved_ and not ctx_.peers.all().empty())
  {
    isolation_resolved_ = true;
    isolation_          = dynamic_cast<temporal_isolation const*>(ctx_.peers.find("SBS"));
  }
  return isolation_;
}

template <typename Traits>
void flash_model<Traits>::privilege_written(std::uint32_t old, std::uint32_t now)
{
  auto allowed = 0u;
  if(access_.privileged)
  {
    allowed |= (*privilege_)[privilege_role::nonsecure].mask();
    if(access_.secure)
    {
      allowed |= (*privilege_)[privilege_role::secure].mask();
    }
  }
  regs_.poke(written_word_, (now & allowed) | (old & ~allowed));
}

template <typename Traits>
void flash_model<Traits>::privileged_block_written(std::uint32_t old, std::uint32_t now)
{
  auto allowed = ~0u;
  if(not access_.secure)
  {
    auto const index =
        std::ranges::find(privileged_blocks_, written_word_) - privileged_blocks_.begin();
    auto const bank  = static_cast<std::uint32_t>(index) / Traits::block_registers_per_bank;
    auto const first = static_cast<std::uint32_t>(index)
                     % Traits::block_registers_per_bank
                     * pages_per_block_register;
    for(std::uint32_t bit = 0; bit < pages_per_block_register; ++bit)
    {
      auto const at = bank_start(bank) + (first + bit) * Traits::page_bytes;
      if(first + bit >= banks().size / Traits::page_bytes or rule_of(at).secure)
      {
        allowed &= ~(1u << bit);
      }
    }
  }
  auto const kept = (now & allowed) | (old & ~allowed);
  regs_.poke(written_word_, kept);
  policy_written(old, kept);
}

template <typename Traits>
void flash_model<Traits>::policy_written(std::uint32_t old, std::uint32_t now)
{
  if(old != now)
  {
    ctx_.services.memory_policy_changed();
    ctx_.services.end_after_instruction();
  }
}

template <typename Traits>
void flash_model<Traits>::ecc_written(std::uint32_t old, std::uint32_t now)
{
  auto const detect = unit_[unit_role::ecc_detect];
  auto       flags  = 0u;
  for(auto const role : {unit_role::ecc_detect, unit_role::ecc_correct})
  {
    if(auto const found = unit_.find(role); found and found->offset == written_word_)
    {
      flags |= found->mask();
    }
  }
  regs_.poke(written_word_, (now & ~flags) | (old & flags & ~written_));
  if(get(regs_, detect) != 0)
  {
    return;
  }
  ctx_.nmi.lower();
  for(auto const role : {unit_role::ecc_otp, unit_role::ecc_data})
  {
    if(auto const field = unit_.find(role))
    {
      update(regs_, *field, 0);
    }
  }
  if constexpr(Traits::ecc_record_clears)
  {
    update(regs_, unit_[unit_role::ecc_address], 0);
    update(regs_, unit_[unit_role::ecc_bank], 0);
  }
}
}

auto flash_unit(part_description const& part) -> std::optional<flash_program>
{
  auto const program = [](region_desc const& region) {
    return region.controller and not region.physical and region.acc.execute;
  };
  auto       controlled = part.regions | std::views::filter(program);
  auto const lowest     = std::ranges::min_element(controlled, {}, &region_desc::start);
  if(lowest == controlled.end())
  {
    return std::nullopt;
  }
  auto const& name = *lowest->controller;
  auto const  unit = std::ranges::find_if(part.peripherals, [&name](peripheral_desc const& p) {
    return p.name == name and not p.alias_of;
  });
  if(unit == part.peripherals.end())
  {
    return std::nullopt;
  }
  auto regions = controlled
               | std::views::filter([&name](region_desc const& r) { return *r.controller == name; })
               | std::views::transform([](region_desc const& r) { return &r; })
               | std::ranges::to<std::vector>();
  std::ranges::sort(regions, {}, &region_desc::start);
  return flash_program{.unit = &*unit, .regions = std::move(regions)};
}

auto u5_encode_options(
    flash_variant const& variant,
    flash_program const& program,
    option_bytes const&  wanted) -> std::expected<address, option_refusal>
{
  return u5_flash::encode_options(variant, program.regions.front()->size, wanted)
      .transform([](auto const& words) { return words.boot; });
}

auto h5_encode_options(
    flash_variant const& variant,
    flash_program const& program,
    option_bytes const&  wanted) -> std::expected<address, option_refusal>
{
  return h5_flash::encode_options(variant, program.regions.front()->size, wanted)
      .transform([](auto const& words) { return words.boot; });
}

auto l4_encode_options(
    flash_variant const& variant,
    flash_program const& program,
    option_bytes const&  wanted) -> std::expected<address, option_refusal>
{
  return l4_flash::encode_options(variant, program.regions.front()->size, wanted)
      .transform([](auto const& words) { return words.boot; });
}

auto check_option_bytes(part_description const& part, option_bytes const& wanted)
    -> std::expected<address, option_refusal>
{
  auto const refuse = [&part](std::string_view expected) {
    return std::unexpected{
        option_refusal{
                       .key = "option_bytes", .expected = std::format("{}, not {}", expected, part.part)}
    };
  };
  auto const program = flash_unit(part);
  if(not program)
  {
    return refuse("a part with a flash region its FLASH controls");
  }
  auto const variant = flash_variant_of(part, *program->unit);
  if(variant.encode_options == nullptr)
  {
    return refuse("a part whose FLASH row encodes option bytes");
  }
  return variant.encode_options(variant, *program, wanted).transform([&part](address boot) {
    auto const& regions = part.regions;
    auto const  alias   = std::ranges::find_if(regions, [boot](region_desc const& region) {
      return region.start == 0 and region.physical == boot;
    });
    return alias == regions.end() ? boot : address{0};
  });
}

auto flash_factory(flash_options options) -> model_factory
{
  return [options](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<flash_model<u5_flash>>(ctx, desc, options);
  };
}

auto flash_l4_factory(flash_options options) -> model_factory
{
  return [options](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<flash_model<l4_flash>>(ctx, desc, options);
  };
}

auto flash_h5_factory(flash_options options) -> model_factory
{
  return [options](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<flash_model<h5_flash>>(ctx, desc, options);
  };
}
namespace
{
constexpr auto u5_flash_5bit_parts = std::to_array<std::string_view>({"STM32U535*", "STM32U545*"});
constexpr auto u5_flash_8bit_parts =
    std::to_array<std::string_view>({"STM32U59*", "STM32U5A*", "STM32U5F*", "STM32U5G*"});

constexpr auto flash_entries = std::to_array<flash_entry>({
    flash_entry_of<^^flash_factory, ^^flash_5bit>(
        {.ip              = "flash",
         .ip_version_glob = "v1.0.0_U5_Cube",
         .families        = family::u5,
         .lines           = u5_flash_5bit_parts}),
    flash_entry_of<^^flash_factory, ^^flash_8bit>(
        {.ip              = "flash",
         .ip_version_glob = "v1.0.0_U5_Cube",
         .families        = family::u5,
         .lines           = u5_flash_8bit_parts}),
    flash_entry_of<^^flash_factory, ^^flash_u5>(
        {.ip = "flash", .ip_version_glob = "v1.0.0_U5_Cube", .families = family::u5}),
    flash_entry_of<^^flash_h5_factory, ^^flash_h5>(
        {.ip = "flash", .ip_version_glob = "v1.0.0_H5_Cube", .families = family::h5}),
    flash_entry_of<^^flash_l4_factory, ^^flash_l4>(
        {.ip = "Flash", .ip_version_glob = "", .families = family::l4}),
});

template <std::size_t... Index> constexpr auto flash_rows_of(std::index_sequence<Index...>)
{
  return std::array<builtin, sizeof...(Index)>{flash_entries[Index].row...};
}

constexpr auto flash_row_table = flash_rows_of(std::make_index_sequence<flash_entries.size()>{});
}

auto flash_rows() -> std::span<builtin const>
{
  return flash_row_table;
}

auto flash_variant_of(part_description const& part, peripheral_desc const& unit) -> flash_variant
{
  auto const* const row =
      select_in(flash_row_table, unit.ip, unit.ip_version, part.part, unit.name);
  return row == nullptr ? flash_l1_variant_of(part, unit)
                        : flash_entries[row - flash_row_table.data()].variant;
}

}
