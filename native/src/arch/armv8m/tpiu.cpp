#include "tpiu.hpp"

#include <array>

namespace popcorn::arch::armv8m
{
namespace
{
constexpr std::uint32_t sspsr_offset   = 0x000;
constexpr std::uint32_t cspsr_offset   = 0x004;
constexpr std::uint32_t acpr_offset    = 0x010;
constexpr std::uint32_t sppr_offset    = 0x0f0;
constexpr std::uint32_t ffsr_offset    = 0x300;
constexpr std::uint32_t ffcr_offset    = 0x304;
constexpr std::uint32_t pscr_offset    = 0x308;
constexpr std::uint32_t lar_offset     = 0xfb0;
constexpr std::uint32_t lsr_offset     = 0xfb4;
constexpr std::uint32_t devid_offset   = 0xfc8;
constexpr std::uint32_t devtype_offset = 0xfcc;
constexpr std::uint32_t id_first       = 0xfd0;
constexpr std::uint32_t pidr0_offset   = 0xfe0;
constexpr std::uint32_t pidr1_offset   = 0xfe4;
constexpr std::uint32_t pidr2_offset   = 0xfe8;
constexpr std::uint32_t pidr3_offset   = 0xfec;
constexpr std::uint32_t cidr_first     = 0xff0;
constexpr std::uint32_t acpr_prescaler = 0x0000'1fff;
constexpr std::uint32_t sppr_txmode    = 0x3;
constexpr std::uint32_t pscr_mask      = 0x1f;
constexpr std::uint32_t pscr_reset     = 0xa;
constexpr std::uint32_t ffcr_trigin    = 1u << 8;
constexpr std::uint32_t ffcr_enfcont   = 1u << 1;
constexpr std::uint32_t ffsr_ftnonstop = 1u << 3;
constexpr std::uint32_t lsr_sli        = 1u << 0;
constexpr std::uint32_t lsr_slk        = 1u << 1;
constexpr std::uint32_t cspsr_reset    = 0x01;
constexpr std::uint32_t sppr_reset     = 0x01;
constexpr std::uint32_t ffcr_reset     = ffcr_trigin | ffcr_enfcont;
constexpr std::uint32_t demcr_trcena   = 1u << 24;
constexpr std::uint32_t demcr_cold_v8m = demcr_trcena | 0x0000'0ff1;
constexpr std::uint32_t demcr_cold_v7m = demcr_trcena | 0x0000'07f1;
constexpr std::uint32_t dwt_cyccntena  = 1u << 0;
constexpr std::uint32_t devtype_value  = 0x11;
constexpr std::uint32_t sspsr_value    = 0xf;
constexpr std::uint32_t devid_value    = 0xca1;
constexpr std::uint32_t pidr2_value    = 0x0b;

enum class tpiu_table
{
  none,
  v8m,
  v7m,
  v7m_cm4,
};

constexpr auto table_of(profile const& core) noexcept -> tpiu_table
{
  if(core.arch == architecture::v8m_main)
  {
    return tpiu_table::v8m;
  }
  if(core.arch == architecture::v7m and core.cpu == "CM4")
  {
    return tpiu_table::v7m_cm4;
  }
  if(core.arch == architecture::v7m and core.cpu == "CM3")
  {
    return tpiu_table::v7m;
  }
  return tpiu_table::none;
}

constexpr std::array<std::uint32_t, 4> peripheral_ids_high{0x04, 0x00, 0x00, 0x00};
constexpr std::array<std::uint32_t, 4> component_ids{0x0d, 0x90, 0x05, 0xb1};

constexpr auto lists(tpiu_table table, std::uint32_t offset) noexcept -> bool
{
  switch(offset)
  {
    case cspsr_offset:
    case acpr_offset:
    case sppr_offset:
    case ffsr_offset:
    case ffcr_offset:
    case lar_offset:
    case lsr_offset:
    case pidr0_offset:
    case pidr1_offset:
      return true;
    case devid_offset:
    case devtype_offset:
      return table == tpiu_table::v8m or table == tpiu_table::v7m_cm4;
    case sspsr_offset:
    case pscr_offset:
    case pidr2_offset:
    case pidr3_offset:
      return table == tpiu_table::v8m;
    default:
      return (offset >= id_first and offset < pidr0_offset)
          or (offset >= cidr_first and offset <= 0xffc);
  }
}

constexpr auto clock_gated(scs_state const& scs) noexcept -> bool
{
  return (scs.demcr & demcr_trcena) == 0;
}

constexpr auto gated_read(tpiu_table table) noexcept -> std::uint32_t
{
  return table == tpiu_table::v8m ? 1u : 0u;
}

constexpr auto debugger(bus_attrs attrs) noexcept -> bool
{
  return attrs.by == initiator::debugger;
}

constexpr auto unprivileged_cpu(bus_attrs attrs) noexcept -> bool
{
  return attrs.by == initiator::cpu and not attrs.privileged;
}
}

auto tpiu_serves(profile const& core, address addr, std::uint8_t size) noexcept -> bool
{
  auto const table = table_of(core);
  return table != tpiu_table::none
     and size == 4
     and addr % 4 == 0
     and addr >= tpiu_base
     and addr - tpiu_base < tpiu_size
     and lists(table, addr - tpiu_base);
}

auto tpiu_read(
    profile const&   core,
    scs_state const& scs,
    address          addr,
    std::uint8_t     size,
    bus_attrs        attrs) noexcept -> std::optional<std::uint32_t>
{
  if(not tpiu_serves(core, addr, size) or unprivileged_cpu(attrs))
  {
    return std::nullopt;
  }
  if(clock_gated(scs))
  {
    return gated_read(table_of(core));
  }
  auto const offset = addr - tpiu_base;
  auto const v8     = table_of(core) == tpiu_table::v8m;
  switch(offset)
  {
    case sspsr_offset:
      return sspsr_value;
    case cspsr_offset:
      return scs.tpiu_cspsr;
    case acpr_offset:
      return scs.tpiu_acpr;
    case sppr_offset:
      return scs.tpiu_sppr;
    case ffsr_offset:
      return ffsr_ftnonstop;
    case ffcr_offset:
      return scs.tpiu_ffcr;
    case pscr_offset:
      return scs.tpiu_pscr;
    case lar_offset:
      return 0u;
    case lsr_offset:
      return debugger(attrs) ? 0u : lsr_sli | (scs.tpiu_locked ? lsr_slk : 0u);
    case devid_offset:
      return devid_value;
    case devtype_offset:
      return devtype_value;
    case pidr2_offset:
      return pidr2_value;
    case pidr3_offset:
      return 0u;
    case pidr0_offset:
      return v8 ? 0x21u : 0xa1u;
    case pidr1_offset:
      return v8 ? 0xbdu : 0xb9u;
    default:
      return offset >= cidr_first ? component_ids[(offset - cidr_first) / 4]
                                  : peripheral_ids_high[(offset - id_first) / 4];
  }
}

auto tpiu_write(
    profile const& core,
    scs_state&     scs,
    address        addr,
    std::uint8_t   size,
    std::uint32_t  value,
    bus_attrs      attrs) noexcept -> bool
{
  if(not tpiu_serves(core, addr, size) or unprivileged_cpu(attrs))
  {
    return false;
  }
  if(clock_gated(scs))
  {
    return true;
  }
  switch(addr - tpiu_base)
  {
    case cspsr_offset:
      scs.tpiu_cspsr = value;
      break;
    case acpr_offset:
      scs.tpiu_acpr = value & acpr_prescaler;
      break;
    case sppr_offset:
      scs.tpiu_sppr = value & sppr_txmode;
      break;
    case ffcr_offset:
      scs.tpiu_ffcr = ffcr_trigin | (value & ffcr_enfcont);
      break;
    case pscr_offset:
      scs.tpiu_pscr = value & pscr_mask;
      break;
    case lar_offset:
      if(not debugger(attrs))
      {
        scs.tpiu_locked = value != tpiu_lock_key;
      }
      break;
    default:
      break;
  }
  return true;
}

void tpiu_reset(scs_state& scs) noexcept
{
  scs.tpiu_cspsr  = cspsr_reset;
  scs.tpiu_acpr   = 0;
  scs.tpiu_sppr   = sppr_reset;
  scs.tpiu_ffcr   = ffcr_reset;
  scs.tpiu_pscr   = pscr_reset;
  scs.tpiu_locked = true;
}

auto debug_domain_retained(reset_kind kind) noexcept -> bool
{
  return kind != reset_kind::power_on and kind != reset_kind::brown_out;
}

void debug_domain_keep(profile const& core, scs_state& to, scs_state const& from) noexcept
{
  to.tpiu_cspsr   = from.tpiu_cspsr;
  to.tpiu_acpr    = from.tpiu_acpr;
  to.tpiu_sppr    = from.tpiu_sppr;
  to.tpiu_ffcr    = from.tpiu_ffcr;
  to.tpiu_pscr    = from.tpiu_pscr;
  to.tpiu_locked  = from.tpiu_locked;
  to.itm_ter      = from.itm_ter;
  to.itm_tpr      = from.itm_tpr;
  to.itm_tcr      = from.itm_tcr;
  to.itm_locked   = from.itm_locked;
  auto const v8m  = core.arch == architecture::v8m_main;
  auto const kept = v8m ? demcr_cold_v8m : demcr_cold_v7m;
  to.demcr        = (to.demcr & ~kept) | (from.demcr & kept);
  if(v8m)
  {
    to.dwt_ctrl        = from.dwt_ctrl;
    to.dwt_comparators = from.dwt_comparators;
  }
  else if(table_of(core) == tpiu_table::v7m_cm4)
  {
    to.dwt_ctrl = from.dwt_ctrl & dwt_cyccntena;
  }
}
}
