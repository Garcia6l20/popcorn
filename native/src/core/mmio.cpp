#include "machine_impl.hpp"

#include "engine.hpp"
#include "handler_scope.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/periph/bus_reset.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace popcorn::core
{
namespace
{
constexpr auto size_mask(std::uint32_t size) noexcept -> std::uint32_t
{
  return size >= 4 ? 0xffff'ffffu : (std::uint32_t{1} << (8 * size)) - 1;
}

constexpr auto cpu_attrs(uc_mem_attrs attrs) noexcept -> bus_attrs
{
  return {.by = initiator::cpu, .secure = attrs.secure, .privileged = attrs.privileged};
}

template <bool trustzone> constexpr auto filter_attrs(uc_mem_attrs attrs) noexcept -> bus_attrs
{
  return {
      .by = initiator::cpu, .secure = trustzone and attrs.secure, .privileged = attrs.privileged};
}

auto register_name(peripheral_desc const& unit, std::uint32_t word) -> std::string
{
  auto const found = std::ranges::find_if(unit.registers, [word](register_desc const& reg) {
    return reg.offset / 4 == word and not reg.alternate_of;
  });
  return found == unit.registers.end() ? std::string{} : found->name;
}

}

void machine::run_state::map_peripherals()
{
  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine, &page), "reading the engine page size");
  check(uc_ctl_exit_after_insn_enable(engine), "enabling exits after an instruction");
  auto const& units = owner.description_.peripherals;
  for(auto const& [index, unit] : std::views::enumerate(units))
  {
    auto serving = static_cast<std::size_t>(index);
    if(unit.alias_of)
    {
      serving = static_cast<std::size_t>(
          std::ranges::find(units, *unit.alias_of, &peripheral_desc::name) - units.begin());
    }
    windows.push_back(
        std::make_unique<mmio_window>(mmio_window{
            .run          = this,
            .slot         = owner.peripherals_[serving].get(),
            .unit         = &unit,
            .base         = unit.base,
            .secure_alias = unit.alias_of.has_value(),
            .serving      = serving,
        }));
  }
  std::ranges::sort(windows, {}, [](auto const& window) { return window->base; });
  for(auto const& [index, window] : std::views::enumerate(windows))
  {
    window->id = static_cast<std::uint32_t>(index);
  }
  auto const refuse = [&](mmio_window const& window, std::string expected) {
    throw config_error(
        owner.description_.part, 0, std::format("peripherals.{}", window.unit->name),
        std::move(expected));
  };
  auto const end_of = [page](mmio_window const& window) {
    auto const end = std::uint64_t{window.base} + window.unit->size;
    return (end + page - 1) / page * page;
  };
  for(auto const [before, after] : windows | std::views::pairwise)
  {
    if(std::uint64_t{before->base} + before->unit->size > after->base)
    {
      refuse(*after, std::format("a window that does not overlap {}", before->unit->name));
    }
  }
  std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
  for(std::size_t first = 0; first < windows.size();)
  {
    auto end  = end_of(*windows[first]);
    auto last = first + 1;
    for(; last < windows.size() and windows[last]->base / page * page < end; ++last)
    {
      end = std::max(end, end_of(*windows[last]));
    }
    auto const group = std::span{windows}.subspan(first, last - first);
    auto&      lead  = *group.front();
    if(lead.base % page != 0)
    {
      refuse(lead, std::format("a window starting on an engine page of {} bytes", page));
    }
    for(auto const [index, window] : std::views::enumerate(group))
    {
      auto const next = static_cast<std::size_t>(index) + 1;
      auto const stop = next < group.size() ? std::uint64_t{group[next]->base} : end;
      window->size    = static_cast<std::uint32_t>(stop - window->base);
    }
    if(group.size() == 1)
    {
      check(
          map_engine_mmio<&on_mmio_read, &on_mmio_write>(lead.base, lead.size, lead),
          std::format("mapping peripheral {}", lead.unit->name));
    }
    else
    {
      for(auto const& window : group)
      {
        if(window->base % 4 != 0)
        {
          refuse(
              *window,
              std::format(
                  "a word-aligned window, it shares an engine page with {}", lead.unit->name));
        }
      }
      auto shared = std::make_unique<mmio_page>(mmio_page{
          .run     = this,
          .base    = lead.base,
          .members = group
                   | std::views::transform([](auto const& window) { return window.get(); })
                   | std::ranges::to<std::vector>(),
      });
      check(
          map_engine_mmio<&on_shared_read, &on_shared_write>(lead.base, end - lead.base, *shared),
          std::format("mapping peripherals {} to {}", lead.unit->name, group.back()->unit->name));
      shared_pages.push_back(std::move(shared));
    }
    ranges.emplace_back(lead.base, end - 1);
    first = last;
  }
  for(auto const [before, after] : windows | std::views::pairwise)
  {
    contract_assert(std::uint64_t{before->base} + before->size <= after->base);
  }
  ranges.append_range(map_raz_wi(page));
  for(auto const& [position, raz] : std::views::enumerate(window_raz))
  {
    raz->id = static_cast<std::uint32_t>(
        windows.size() + owner.options_.raz_wi.size() + static_cast<std::size_t>(position));
  }
  ranges.append_range(map_bit_bands());
  std::ranges::sort(ranges);
  if(not ranges.empty())
  {
    auto const first        = ranges.front().first;
    auto const last         = ranges.back().second;
    auto const holds_memory = std::ranges::any_of(owner.memory_, [&](auto const& region) {
      return region->desc->start <= last
         and first < std::uint64_t{region->desc->start} + region->desc->size;
    });
    if(not holds_memory)
    {
      ranges = {
          {first, last}
      };
    }
  }
  exact_pc.configure(
      engine, std::move(ranges), UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, &on_exact_access, this);
  std::vector<std::pair<std::uint64_t, std::uint64_t>> clock_ranges;
  for(auto const& window : windows)
  {
    if(window->slot->model and window->slot->model->drives_core_clock())
    {
      clock_ranges.emplace_back(window->base, std::uint64_t{window->base} + window->size - 1);
    }
  }
  clock_ranges.append_range(bit_band_clock_ranges());
  if(not clock_ranges.empty())
  {
    clock_pc.configure(engine, std::move(clock_ranges), UC_HOOK_MEM_WRITE, &on_exact_access, this);
    clock_pc.acquire();
  }
}

void machine::run_state::on_exact_access(
    uc_struct*,
    uc_mem_type,
    std::uint64_t,
    int,
    std::int64_t,
    void* user) noexcept
{
  auto& run   = *static_cast<run_state*>(user);
  std::ignore = run.guarded([&run] {
    run.exact_access = block_entry{.pc = run.arch->pc(), .in_it = run.arch->in_it_block()};
    return false;
  });
}

auto machine::run_state::map_raz_wi(std::uint32_t page)
    -> std::vector<std::pair<std::uint64_t, std::uint64_t>>
{
  auto const& options     = owner.options_;
  auto const& description = owner.description_;
  auto const  overlaps    = [](std::uint64_t start, std::uint64_t end, address other,
                               std::uint64_t size) { return start < other + size and other < end; };
  std::vector<std::pair<std::uint64_t, std::uint64_t>> mapped;
  for(auto const& [index, range] : std::views::enumerate(options.raz_wi))
  {
    auto const refuse = [&](std::string expected) {
      throw config_error(
          "machine_options", 0, std::format("raz_wi[{}]", index), std::move(expected));
    };
    auto const start = std::uint64_t{range.start};
    auto const end   = start + range.size;
    if(range.size == 0 or start % page != 0 or range.size % page != 0)
    {
      refuse(std::format("a non-empty range, start and size multiples of {} bytes", page));
    }
    for(auto const& region : description.regions)
    {
      if(overlaps(start, end, region.start, region.size))
      {
        refuse(std::format("a range outside region {}", region.name));
      }
    }
    for(auto const& unit : description.peripherals)
    {
      if(overlaps(start, end, unit.base, unit.size))
      {
        refuse(std::format("a range outside peripheral {}", unit.name));
      }
    }
    if(options.scratch and overlaps(start, end, options.scratch->start, options.scratch->size))
    {
      refuse("a range outside the scratch region");
    }
    for(auto const& [other, before] :
        std::views::enumerate(options.raz_wi | std::views::take(index)))
    {
      if(overlaps(start, end, before.start, before.size))
      {
        refuse(std::format("a range outside raz_wi[{}]", other));
      }
    }
    auto& window = *raz_windows.emplace_back(
        std::make_unique<raz_window>(raz_window{
            .run   = this,
            .range = &range,
            .id    = static_cast<std::uint32_t>(windows.size() + raz_windows.size())}));
    check(
        map_engine_mmio<&on_raz_read, &on_raz_write>(range.start, range.size, window),
        std::format("mapping the read-as-zero range {}", range.name));
    mapped.emplace_back(start, end - 1);
  }
  return mapped;
}

auto machine::run_state::map_bit_bands() -> std::vector<std::pair<std::uint64_t, std::uint64_t>>
{
  std::vector<std::pair<std::uint64_t, std::uint64_t>> mapped;
  for(auto const& region : owner.description_.regions)
  {
    if(region.kind != region_kind::bit_band)
    {
      continue;
    }
    auto& band = *bit_band_windows.emplace_back(
        std::make_unique<bit_band_window>(bit_band_window{.run = this, .desc = &region}));
    check(
        map_engine_mmio<&on_bit_band_read, &on_bit_band_write>(region.start, region.size, band),
        std::format("mapping the bit-band region {}", region.name));
    mapped.emplace_back(region.start, std::uint64_t{region.start} + region.size - 1);
  }
  return mapped;
}

auto machine::run_state::bit_band_clock_ranges() const
    -> std::vector<std::pair<std::uint64_t, std::uint64_t>>
{
  std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
  for(auto const& band : bit_band_windows)
  {
    auto const target = std::uint64_t{*band->desc->physical};
    auto const end    = target + band->desc->size / 32;
    for(auto const& window : windows)
    {
      if(not window->slot->model or not window->slot->model->drives_core_clock())
      {
        continue;
      }
      auto const low  = std::max<std::uint64_t>(window->base, target);
      auto const high = std::min<std::uint64_t>(std::uint64_t{window->base} + window->size, end);
      if(low < high)
      {
        auto const alias = std::uint64_t{band->desc->start};
        ranges.emplace_back(alias + (low - target) * 32, alias + (high - target) * 32 - 1);
      }
    }
  }
  return ranges;
}

auto machine::run_state::bit_band_at(address addr, std::uint8_t size) const noexcept
    -> bit_band_window const*
{
  auto const found = std::ranges::find_if(bit_band_windows, [&](auto const& band) {
    auto const start = std::uint64_t{band->desc->start};
    return addr >= start and std::uint64_t{addr} + size <= start + band->desc->size;
  });
  return found == bit_band_windows.end() ? nullptr : found->get();
}

auto machine::run_state::bit_band_read(
    bit_band_window const& band,
    address                addr,
    std::uint8_t           size,
    bus_attrs              attrs) -> std::expected<std::uint32_t, bus_error>
{
  if(attrs.by == initiator::dma)
  {
    return std::unexpected(bus_error::unmapped);
  }
  auto const [unit, bit] = bit_band_target(*band.desc, addr, size);
  return owner.do_read(unit, size, attrs).transform([bit](std::uint32_t value) {
    return value >> bit & 1u;
  });
}

auto machine::run_state::bit_band_write(
    bit_band_window const& band,
    address                addr,
    std::uint8_t           size,
    std::uint32_t          value,
    bus_attrs              attrs) -> std::expected<void, bus_error>
{
  if(attrs.by == initiator::dma)
  {
    return std::unexpected(bus_error::unmapped);
  }
  auto const [unit, bit] = bit_band_target(*band.desc, addr, size);
  auto const mask        = std::uint32_t{1} << bit;
  if(auto const* const window = window_at(unit, size);
     window != nullptr and window->slot->clock_gated and attrs.by != initiator::debugger)
  {
    return owner.do_write(unit, size, (value & 1u) != 0 ? mask : 0u, attrs);
  }
  auto const old = owner.do_read(unit, size, attrs);
  if(not old)
  {
    return std::unexpected(old.error());
  }
  return owner.do_write(unit, size, (value & 1u) != 0 ? *old | mask : *old & ~mask, attrs);
}

auto machine::run_state::on_bit_band_read(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    uc_mem_attrs  attrs,
    void*         user) noexcept -> std::uint64_t
{
  auto const& band    = *static_cast<bit_band_window const*>(user);
  auto&       run     = *band.run;
  run.access          = attrs;
  auto const    addr  = static_cast<address>(band.desc->start + offset);
  std::uint32_t value = 0;
  run.guarded([&] {
    auto const read = run.raising_access([&] {
      return run.bit_band_read(band, addr, static_cast<std::uint8_t>(size), cpu_attrs(attrs));
    });
    if(read)
    {
      value = *read;
    }
    else
    {
      run.cpu_bus_error(addr, arch::memory_op::read);
    }
    return false;
  });
  return value;
}

void machine::run_state::on_bit_band_write(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    std::uint64_t value,
    uc_mem_attrs  attrs,
    void*         user) noexcept
{
  auto const& band = *static_cast<bit_band_window const*>(user);
  auto&       run  = *band.run;
  run.access       = attrs;
  auto const addr  = static_cast<address>(band.desc->start + offset);
  run.guarded([&] {
    auto const done = run.raising_access([&] {
      return run.bit_band_write(
          band, addr, static_cast<std::uint8_t>(size), static_cast<std::uint32_t>(value),
          cpu_attrs(attrs));
    });
    if(not done)
    {
      run.cpu_bus_error(addr, arch::memory_op::write);
    }
    return false;
  });
}

void machine::run_state::note_raz(
    raz_window&   window,
    std::uint32_t offset,
    bool          write,
    initiator     by)
{
  if(record_unmodelled and by == initiator::cpu)
  {
    unmodelled_hits.count(access_pc(), window.id, offset / 4, write, unmodelled_reason::raz_wi);
  }
  auto const strict = owner.options_.strict_peripherals;
  if(by == initiator::debugger and strict)
  {
    return;
  }
  auto const& name = window.range->name;
  if(not std::exchange(window.warned, true))
  {
    owner.hooks_->log(
        {.kind       = log_kind::model_warning,
         .pc         = access_pc(),
         .peripheral = name,
         .reg        = {},
         .offset     = offset,
         .write      = write,
         .message    = window.controller.empty()
                         ? std::format(
                               "{} of {} at offset {:#x}, no model: it reads as zero and ignores "
                               "writes",
                               write ? "write" : "read", name, offset)
                         : std::format(
                               "{} of {} at offset {:#x}, floating under {}: it reads as zero and "
                               "ignores writes",
                               write ? "write" : "read", name, offset, window.controller)});
  }
  if(strict)
  {
    throw model_error(name, "", offset);
  }
}

auto machine::run_state::raz_at(address addr, std::uint8_t size) const noexcept -> raz_window*
{
  auto const found = std::ranges::find_if(raz_windows, [&](auto const& window) {
    auto const start = std::uint64_t{window->range->start};
    return addr >= start and std::uint64_t{addr} + size <= start + window->range->size;
  });
  return found == raz_windows.end() ? nullptr : found->get();
}

auto machine::run_state::on_raz_read(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    uc_mem_attrs  attrs,
    void*         user) noexcept -> std::uint64_t
{
  auto& window = *static_cast<raz_window*>(user);
  auto  value  = std::uint32_t{};
  window.run->guarded([&] {
    auto const at = static_cast<address>(window.range->start + offset);
    if(window.run->refuses_unprivileged(initiator::cpu, cpu_attrs(attrs), at))
    {
      window.run->firewall_refused = true;
      window.run->cpu_bus_error(at, arch::memory_op::read);
      return false;
    }
    if(window.run->arch->debug_block_read(
           at, static_cast<std::uint8_t>(size), cpu_attrs(attrs), value)
       == arch::debug_access::served)
    {
      return false;
    }
    window.run->note_raz(window, static_cast<std::uint32_t>(offset), false, initiator::cpu);
    return false;
  });
  return value;
}

void machine::run_state::on_raz_write(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    std::uint64_t value,
    uc_mem_attrs  attrs,
    void*         user) noexcept
{
  auto& window = *static_cast<raz_window*>(user);
  window.run->guarded([&] {
    auto const at = static_cast<address>(window.range->start + offset);
    if(window.run->refuses_unprivileged(initiator::cpu, cpu_attrs(attrs), at))
    {
      window.run->firewall_refused = true;
      window.run->cpu_bus_error(at, arch::memory_op::write);
      return false;
    }
    if(window.run->arch->debug_block_write(
           at, static_cast<std::uint8_t>(size), static_cast<std::uint32_t>(value), cpu_attrs(attrs))
       == arch::debug_access::served)
    {
      return false;
    }
    window.run->note_raz(window, static_cast<std::uint32_t>(offset), true, initiator::cpu);
    return false;
  });
}

auto machine::run_state::window_at(address addr, std::uint8_t size) const noexcept -> mmio_window*
{
  auto const after =
      std::ranges::upper_bound(windows, addr, {}, [](auto const& window) { return window->base; });
  if(after == windows.begin())
  {
    return nullptr;
  }
  auto* const window = std::prev(after)->get();
  return std::uint64_t{addr} + size <= std::uint64_t{window->base} + window->size ? window
                                                                                  : nullptr;
}

auto machine::run_state::refuses_unprivileged(initiator by, bus_attrs attrs, address addr)
    const noexcept -> bool
{
  return by == initiator::cpu and not attrs.privileged and arch->unprivileged_access_faults(addr);
}

auto machine::run_state::seen(bus_attrs attrs) const noexcept -> bus_attrs
{
  attrs.secure = attrs.secure and owner.options_.trustzone;
  return attrs;
}

auto machine::run_state::context_of(bus_attrs attrs, bool via_secure_alias) const
    -> periph::access_ctx
{
  return {
      .pc               = access_pc(),
      .now              = owner.clock_.now(),
      .by               = attrs.by,
      .secure           = attrs.secure,
      .privileged       = attrs.privileged,
      .via_secure_alias = via_secure_alias,
  };
}

void machine::run_state::install_firewall(periph::bus_firewall& installed)
{
  if(building == nullptr)
  {
    throw model_error({}, "firewall", 0);
  }
  if(firewall == nullptr)
  {
    firewall            = &installed;
    peripheral_firewall = installed.filters_peripherals() ? &installed : nullptr;
    ++firewalls_installed;
    return;
  }
  if(not chain)
  {
    chain.emplace(*firewall, peripheral_firewall != nullptr);
  }
  if(not chain->add(installed))
  {
    throw model_error(building->name, "firewall", 0);
  }
  firewall            = &*chain;
  peripheral_firewall = chain->peripheral_firewall();
  ++firewalls_installed;
}

void machine::do_install_firewall(periph::bus_firewall& firewall)
{
  run_->install_firewall(firewall);
}

void machine::do_memory_policy_changed()
{
  run_->refuse_in_window_load("memory_policy_changed");
  ++run_->memory_generation;
  if(run_->memory_filter)
  {
    check(uc_ctl_flush_tlb(engine_.get()), "flushing the TLB after a memory policy change");
  }
}

void machine::run_state::install_memory_filter()
{
  auto const data_view = std::ranges::any_of(
      window_blocks, [](auto const& block) { return block->request.data_view; });
  if(data_view and firewall == nullptr)
  {
    firewall = &view_firewall;
  }
  if(not data_view and (firewall == nullptr or not firewall->filters_memory()))
  {
    return;
  }
  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine, &page), "reading the engine page size");
  filter_page_bytes = page;
  using enum bus_filter_kind;
  auto       installed = UC_ERR_OK;
  auto const kind      = data_view ? viewed : window_blocks.empty() ? plain : windowed;
  if(owner.options_.trustzone)
  {
    installed = install_bus_filter<true>(kind);
  }
  else
  {
    installed = install_bus_filter<false>(kind);
  }
  check(installed, "installing the bus filter");
  memory_filter = true;
}

auto machine::run_state::check_memory(
    address         addr,
    std::uint8_t    size,
    bus_attrs       attrs,
    arch::memory_op op) -> periph::bus_verdict
{
  if(not filters_host(attrs))
  {
    return periph::bus_verdict::allow;
  }
  if(not decided.empty() and op == arch::memory_op::write) [[unlikely]]
  {
    auto const found = std::ranges::find_if(decided, [addr, size](decided_store const& store) {
      return store.at == addr and store.size == size;
    });
    if(found != decided.end())
    {
      return found->verdict;
    }
  }
  handler_scope const scope{in_handler};
  return firewall->check_memory(addr, size, seen(attrs), op);
}

auto machine::run_state::grant(
    region_desc const& region,
    address            addr,
    std::uint8_t       size,
    bus_attrs          attrs,
    arch::memory_op    op) -> memory_grant
{
  auto first = region.start;
  auto last  = static_cast<address>(region.start + (region.size - 1u));
  if(filters_host(attrs))
  {
    handler_scope const scope{in_handler};
    auto const          allowed     = firewall->allowed_extent(addr, size, seen(attrs), op);
    auto const          access_last = static_cast<address>(addr + (size - 1u));
    if(allowed.first > addr or allowed.last < access_last)
    {
      return {.generation = 0, .first = addr, .last = access_last};
    }
    first = std::max(first, allowed.first);
    last  = std::min(last, allowed.last);
  }
  return {.generation = memory_generation, .first = first, .last = last};
}

template <machine::run_state::bus_filter_kind kind, bool trustzone>
[[gnu::hot]] auto machine::run_state::on_bus_page(
    uc_struct*,
    std::uint64_t page,
    std::uint64_t addr,
    uc_mem_attrs  attrs,
    uc_mem_type   type,
    void*         user) noexcept -> unsigned
{
  auto& run = *static_cast<run_state*>(user);
  if constexpr(kind != bus_filter_kind::plain)
  {
    if(run.window_unmaps_page(page))
    {
      return 0u;
    }
  }
  unsigned   bits  = 0;
  auto const threw = run.guarded([&] {
    auto const           op = type == UC_MEM_FETCH ? arch::memory_op::fetch
                            : type == UC_MEM_WRITE ? arch::memory_op::write
                                                   : arch::memory_op::read;
    periph::page_verdict verdict;
    {
      handler_scope const scope{run.in_handler};
      verdict = run.firewall->memory_page(
          static_cast<address>(page), run.filter_page_bytes, static_cast<address>(addr),
          filter_attrs<trustzone>(attrs), op);
    }
    auto const window = std::min<unsigned>(verdict.fetch_window_shift, 31);
    bits = (verdict.filter_data ? unsigned{UC_BUS_FILTER_DATA} : 0u)
         | (verdict.deny_fetch ? unsigned{UC_BUS_DENY_FETCH} : 0u)
         | (verdict.fetch_each ? unsigned{UC_BUS_FETCH_EACH} | UC_BUS_FETCH_WINDOW(window) : 0u);
    return false;
  });
  if(threw) [[unlikely]]
  {
    bits = unsigned{UC_BUS_FILTER_DATA} | UC_BUS_FETCH_EACH | UC_BUS_FETCH_WINDOW(0);
  }
  if constexpr(kind == bus_filter_kind::viewed)
  {
    if(not run.load_views.empty())
    {
      bits |= run.view_page_bits(page);
    }
  }
  return bits;
}

auto machine::run_state::view_at(std::uint64_t addr, std::uint64_t size) const noexcept
    -> load_view_span const*
{
  auto const after = std::ranges::upper_bound(
      load_views, addr + size - 1, std::ranges::less{}, &load_view_span::first);
  auto const found = std::ranges::upper_bound(
      load_views.begin(), after, addr, std::ranges::less{}, &load_view_span::end);
  return found == after ? nullptr : &*found;
}

auto machine::run_state::view_page_bits(std::uint64_t page) const noexcept -> unsigned
{
  return view_at(page, filter_page_bytes) != nullptr ? unsigned{UC_BUS_FILTER_DATA} : 0u;
}

auto machine::run_state::viewed_value(
    load_view_span const& span,
    address               addr,
    std::uint8_t          size,
    bus_attrs             attrs) -> std::optional<std::uint64_t>
{
  if(span.view == load_view::zero)
  {
    return 0u;
  }
  auto&                        block = *span.block;
  auto const                   hz    = owner.clock_.instruction_hz();
  auto const*                  outer = std::exchange(window_loading, &block);
  std::optional<std::uint64_t> value;
  try
  {
    handler_scope const scope{in_handler};
    value = block.region->controller->on_window_load(
        block, addr, size, context_of(seen(attrs), block.region->desc->secure));
  }
  catch(...)
  {
    window_loading = outer;
    throw;
  }
  window_loading = outer;
  after_model(hz);
  return value;
}

auto machine::run_state::view_load(address addr, std::uint8_t size, bus_attrs attrs)
    -> std::optional<std::uint32_t>
{
  auto const* const span = view_at(addr, size);
  if(span == nullptr)
  {
    return std::nullopt;
  }
  auto const value = viewed_value(*span, addr, size, attrs);
  if(not value)
  {
    return std::nullopt;
  }
  auto const word = static_cast<std::uint32_t>(*value) & size_mask(size);
  note_watched(addr, size, word, false, attrs.by);
  return word;
}

auto machine::run_state::engine_view_load(
    std::uint64_t  addr,
    unsigned       size,
    uc_mem_attrs   attrs,
    std::uint64_t* value) noexcept -> bool
{
  auto const* const span = view_at(addr, size);
  if(span == nullptr)
  {
    return false;
  }
  auto const at    = static_cast<address>(addr);
  auto const bytes = static_cast<std::uint8_t>(size);
  if(not span->block->region->contains(at, bytes))
  {
    return false;
  }
  auto       answered = false;
  auto const threw    = guarded([&] {
    auto const viewed =
        raising_access([&] { return viewed_value(*span, at, bytes, cpu_attrs(attrs)); });
    if(viewed)
    {
      *value   = size >= 8 ? *viewed : *viewed & ((std::uint64_t{1} << (8 * size)) - 1);
      answered = true;
      note_watched(at, bytes, static_cast<std::uint32_t>(*value), false, initiator::cpu);
      trace_memory(at, bytes, static_cast<std::uint32_t>(*value), false);
    }
    return false;
  });
  if(threw)
  {
    *value = 0;
    return true;
  }
  return answered;
}

void machine::run_state::refuse_in_window_load(std::string_view what) const
{
  if(window_loading != nullptr) [[unlikely]]
  {
    auto const found = std::ranges::find_if(
        window_blocks, [&](auto const& block) { return block.get() == window_loading; });
    throw model_error(
        window_infos[static_cast<std::size_t>(found - window_blocks.begin())].controller,
        std::format("on_window_load: {}", what), 0);
  }
}

auto machine::run_state::window_refuses_load(std::uint64_t addr, unsigned size) const noexcept
    -> bool
{
  auto const at    = static_cast<address>(addr);
  auto const bytes = static_cast<std::uint8_t>(size);
  auto const found = std::ranges::find_if(
      window_blocks, [&](auto const& block) { return block->region->contains(at, bytes); });
  return found != window_blocks.end() and not(*found)->region->reads_stored_bytes(at, bytes);
}

auto machine::run_state::window_unmaps_page(std::uint64_t page) const noexcept -> bool
{
  auto const at    = static_cast<address>(page);
  auto const found = std::ranges::find_if(
      window_blocks, [&](auto const& block) { return block->region->contains(at, 1); });
  if(found == window_blocks.end())
  {
    return false;
  }
  auto const& region = *(*found)->region;
  auto const& view   = region.gate->engine_view();
  switch(view.mode)
  {
    case window_mode::closed:
      return true;
    case window_mode::floating:
      return false;
    case window_mode::open:
      break;
  }
  return not window_gate::reaches(
      view, region.desc->size, at - region.desc->start, filter_page_bytes);
}

auto machine::run_state::store_attrs(address addr) const -> bus_attrs
{
  return seen(arch->data_attrs(addr));
}

auto machine::run_state::window_store_verdict(
    mapped_region const& region,
    address              addr,
    std::uint8_t         size,
    std::uint32_t        value) noexcept -> periph::bus_verdict
{
  auto const& view = region.gate->engine_view();
  if(view.mode != window_mode::open
     or not window_gate::reaches(view, region.desc->size, addr - region.desc->start, size))
  {
    return periph::bus_verdict::allow;
  }
  auto       verdict = periph::bus_verdict::allow;
  auto const threw   = guarded([&] {
    verdict = raising_access([&] {
      handler_scope const scope{in_handler};
      return firewall->check_memory(addr, size, store_attrs(addr), arch::memory_op::write);
    });
    if(verdict == periph::bus_verdict::read_zero_write_ignore)
    {
      note_watched(addr, size, value, true, initiator::cpu);
      trace_memory(addr, size, value, true);
    }
    return false;
  });
  if(threw)
  {
    exit_after_failed_access();
    return periph::bus_verdict::read_zero_write_ignore;
  }
  return verdict;
}

void machine::run_state::exit_after_failed_access() noexcept
{
  guarded([&] {
    if(not precise_exit)
    {
      request_precise_exit();
    }
    return false;
  });
}

void machine::run_state::report_read_zero(
    uc_struct*     engine,
    run_state&     run,
    std::uint64_t  addr,
    unsigned       size,
    uc_mem_type    type,
    std::uint64_t* value) noexcept
{
  auto const write = type == UC_MEM_WRITE;
  if(not write)
  {
    *value = 0;
  }
  else if(not run.watches.empty() or run.sink_mem_active)
  {
    uc_ctl_bus_sync_pc(engine);
  }
  run.guarded([&] {
    auto const at    = static_cast<address>(addr);
    auto const bytes = static_cast<std::uint8_t>(size);
    auto const seen  = static_cast<std::uint32_t>(*value) & size_mask(size);
    run.note_watched(at, bytes, seen, write, initiator::cpu);
    run.trace_memory(at, bytes, seen, write);
    return false;
  });
}

template <machine::run_state::bus_filter_kind kind, bool trustzone>
auto machine::run_state::on_bus_access(
    uc_struct*     engine,
    std::uint64_t  addr,
    unsigned       size,
    uc_mem_attrs   attrs,
    uc_mem_type    type,
    std::uint64_t* value,
    void*          user) noexcept -> int
{
  auto& run = *static_cast<run_state*>(user);
  if constexpr(kind != bus_filter_kind::plain)
  {
    if(type != UC_MEM_WRITE and run.window_refuses_load(addr, size))
    {
      return UC_BUS_ALLOW;
    }
  }
  auto       verdict = periph::bus_verdict::allow;
  auto const threw   = run.guarded([&] {
    auto const op = type == UC_MEM_WRITE ? arch::memory_op::write : arch::memory_op::read;
    verdict       = run.raising_access([&] {
      handler_scope const scope{run.in_handler};
      return run.firewall->check_memory(
          static_cast<address>(addr), static_cast<std::uint8_t>(size),
          filter_attrs<trustzone>(attrs), op);
    });
    return false;
  });
  if(threw) [[unlikely]]
  {
    if(type != UC_MEM_WRITE)
    {
      *value = 0;
    }
    run.exit_after_failed_access();
    return UC_BUS_RAZ_WI;
  }
  if constexpr(kind == bus_filter_kind::viewed)
  {
    if(verdict == periph::bus_verdict::allow
       and type != UC_MEM_WRITE
       and not run.load_views.empty()
       and run.engine_view_load(addr, size, attrs, value))
    {
      return UC_BUS_RAZ_WI;
    }
  }
  if(verdict == periph::bus_verdict::read_zero_write_ignore)
  {
    report_read_zero(engine, run, addr, size, type, value);
  }
  switch(verdict)
  {
    case periph::bus_verdict::allow:
      return UC_BUS_ALLOW;
    case periph::bus_verdict::read_zero_write_ignore:
      return UC_BUS_RAZ_WI;
    case periph::bus_verdict::bus_error:
      return UC_BUS_FAULT;
  }
  return UC_BUS_ALLOW;
}

auto machine::run_state::dispatch_read(
    mmio_window const& window,
    std::uint32_t      offset,
    std::uint8_t       size,
    bus_attrs          attrs) -> std::expected<std::uint32_t, bus_error>
{
  attrs           = seen(attrs);
  auto const by   = attrs.by;
  auto&      slot = *window.slot;
  auto const word = offset / 4;
  if(not attrs.privileged and refuses_unprivileged(by, attrs, window.base + offset)) [[unlikely]]
  {
    firewall_refused = true;
    return std::unexpected(bus_error::denied);
  }
  if(peripheral_firewall != nullptr) [[unlikely]]
  {
    auto verdict = periph::bus_verdict::allow;
    {
      handler_scope const scope{in_handler};
      verdict = peripheral_firewall->check_peripheral(window.serving, attrs, arch::memory_op::read);
    }
    if(verdict == periph::bus_verdict::bus_error)
    {
      firewall_refused = by == initiator::cpu;
      return std::unexpected(bus_error::denied);
    }
    if(verdict == periph::bus_verdict::read_zero_write_ignore)
    {
      if(word < slot.layout.words())
      {
        trace_mmio(slot, window.base + offset, offset, size, 0, false, by);
      }
      note_watched(window.base + offset, size, 0, false, by);
      return 0u;
    }
  }
  if(slot.clock_gated and by != initiator::debugger) [[unlikely]]
  {
    note_gated(window, offset, size, 0, false, by);
    return 0u;
  }
  if(record_unmodelled and by == initiator::cpu)
  {
    count_unmodelled(window, word, false);
  }
  if(word >= slot.layout.words())
  {
    warn_unregistered(window, offset, false, by);
    note_watched(window.base + offset, size, 0, false, by);
    return 0u;
  }
  if(slot.claimed[word] != 0)
  {
    auto const                              hz = owner.clock_.instruction_hz();
    std::expected<std::uint32_t, bus_error> value{};
    {
      handler_scope const scope{in_handler};
      value = slot.model->on_read(slot.regs, offset, size, context_of(attrs, window.secure_alias));
    }
    after_model(hz);
    if(value)
    {
      trace_mmio(slot, window.base + offset, offset, size, *value & size_mask(size), false, by);
      if(spin_on and by == initiator::cpu)
      {
        spin_read(slot, window.base + offset, offset, *value & size_mask(size));
      }
      note_watched(window.base + offset, size, *value, false, by);
    }
    return value.transform([size](std::uint32_t read) { return read & size_mask(size); });
  }
  auto const* const rules = slot.layout.find(word);
  if(rules == nullptr)
  {
    warn_unregistered(window, offset, false, by);
    note_watched(window.base + offset, size, 0, false, by);
    return 0u;
  }
  if(not slot.model and (slot.logged[word] == 0 or owner.options_.strict_peripherals))
  {
    note_unmodelled(window, offset, false, by);
  }
  auto const read = periph::layer_read(*rules, slot.regs, offset, size);
  trace_mmio(slot, window.base + offset, offset, size, read, false, by);
  if(spin_on and by == initiator::cpu)
  {
    spin_read(slot, window.base + offset, offset, read);
  }
  note_watched(window.base + offset, size, read, false, by);
  return read;
}

auto machine::run_state::dispatch_write(
    mmio_window const& window,
    std::uint32_t      offset,
    std::uint8_t       size,
    std::uint32_t      value,
    bus_attrs          attrs) -> std::expected<void, bus_error>
{
  attrs           = seen(attrs);
  auto const by   = attrs.by;
  auto&      slot = *window.slot;
  auto const word = offset / 4;
  if(not attrs.privileged and refuses_unprivileged(by, attrs, window.base + offset)) [[unlikely]]
  {
    firewall_refused = true;
    return std::unexpected(bus_error::denied);
  }
  if(peripheral_firewall != nullptr) [[unlikely]]
  {
    auto verdict = periph::bus_verdict::allow;
    {
      handler_scope const scope{in_handler};
      verdict =
          peripheral_firewall->check_peripheral(window.serving, attrs, arch::memory_op::write);
    }
    if(verdict == periph::bus_verdict::bus_error)
    {
      firewall_refused = by == initiator::cpu;
      return std::unexpected(bus_error::denied);
    }
    if(verdict == periph::bus_verdict::read_zero_write_ignore)
    {
      if(word < slot.layout.words())
      {
        trace_mmio(slot, window.base + offset, offset, size, value & size_mask(size), true, by);
      }
      note_watched(window.base + offset, size, value, true, by);
      return {};
    }
  }
  if(slot.clock_gated and by != initiator::debugger) [[unlikely]]
  {
    note_gated(window, offset, size, value, true, by);
    return {};
  }
  if(record_unmodelled and by == initiator::cpu)
  {
    count_unmodelled(window, word, true);
  }
  auto const* const rules = word < slot.layout.words() ? slot.layout.find(word) : nullptr;
  if(rules == nullptr and (word >= slot.layout.words() or slot.claimed[word] == 0))
  {
    warn_unregistered(window, offset, true, by);
    note_watched(window.base + offset, size, value, true, by);
    return {};
  }
  if(slot.held_in_reset)
  {
    if(slot.claimed[word] != 0)
    {
      if(auto* const listener = dynamic_cast<periph::bus_reset_listener*>(slot.model.get()))
      {
        handler_scope const scope{in_handler};
        listener->on_held_write(offset, context_of(attrs, window.secure_alias));
      }
    }
    trace_mmio(slot, window.base + offset, offset, size, value & size_mask(size), true, by);
    note_watched(window.base + offset, size, value, true, by);
    return {};
  }
  if(slot.claimed[word] != 0)
  {
    auto const old  = (slot.regs.peek(word * 4) >> (8 * (offset % 4))) & size_mask(size);
    auto const hz   = owner.clock_.instruction_hz();
    auto const held = rules != nullptr
                        ? periph::hold_locked_write_once(
                              *rules, slot.layer, offset, size, old, value & size_mask(size))
                        : value & size_mask(size);
    std::expected<void, bus_error> done{};
    std::uint32_t                  ignored = 0;
    {
      handler_scope const scope{in_handler};
      flag_scope const exact{exact_write, by == initiator::cpu and slot.model->drives_core_clock()};
      done = slot.model->on_write(
          slot.regs, offset, size, old, held, context_of(attrs, window.secure_alias));
      ignored = slot.model->write_ignored_bits();
    }
    after_model(hz);
    if(done)
    {
      if(rules != nullptr and rules->write_once != 0)
      {
        periph::lock_write_once(slot.layout, *rules, slot.layer, offset, size, ignored);
      }
      trace_mmio(slot, window.base + offset, offset, size, value & size_mask(size), true, by);
      note_watched(window.base + offset, size, value, true, by);
    }
    return done;
  }
  if(not slot.model and (slot.logged[word] == 0 or owner.options_.strict_peripherals))
  {
    note_unmodelled(window, offset, true, by);
  }
  periph::layer_write(slot.layout, *rules, slot.regs, slot.layer, offset, size, value);
  trace_mmio(slot, window.base + offset, offset, size, value & size_mask(size), true, by);
  note_watched(window.base + offset, size, value, true, by);
  return {};
}

auto machine::run_state::dispatch_controller_write(
    mapped_region const& region,
    address              addr,
    std::uint8_t         size,
    std::uint64_t        value,
    bus_attrs            attrs) -> std::expected<void, bus_error>
{
  attrs           = seen(attrs);
  auto const by   = attrs.by;
  auto const hz   = owner.clock_.instruction_hz();
  auto const word = [&](address at, std::uint8_t bytes, std::uint32_t data) {
    handler_scope const scope{in_handler};
    return region.controller->on_memory_write(
        *region.desc, at, bytes, data, context_of(attrs, region.desc->secure));
  };
  auto done = size == 8 ? word(addr, 4, static_cast<std::uint32_t>(value))
                        : word(addr, size, static_cast<std::uint32_t>(value) & size_mask(size));
  if(done and size == 8)
  {
    done = word(addr + 4, 4, static_cast<std::uint32_t>(value >> 32));
  }
  after_model(hz);
  if(done and (by != initiator::cpu or region.gate))
  {
    note_watched(addr, size, static_cast<std::uint32_t>(value), true, by);
  }
  return done;
}

void machine::run_state::note_controller_read(
    mapped_region const& region,
    address              addr,
    std::uint8_t         size,
    bus_attrs            attrs)
{
  auto const  first      = region.offset + (addr - region.desc->start);
  auto* const controller = controller_read_hit(region.buffer.get(), first, first + size - 1);
  if(controller == nullptr)
  {
    return;
  }
  auto const hz = owner.clock_.instruction_hz();
  {
    handler_scope const scope{in_handler};
    controller->on_memory_read(
        *region.desc, addr, size, context_of(seen(attrs), region.desc->secure));
  }
  after_model(hz);
}

void machine::run_state::on_controller_read(
    void*        user,
    address      at,
    std::uint8_t bytes,
    hook_kind,
    std::int64_t) noexcept
{
  auto const& hook = *static_cast<controller_hook const*>(user);
  auto&       run  = *hook.owner;
  run.guarded([&] {
    auto const  first = static_cast<std::size_t>(static_cast<std::int64_t>(at) + hook.to_buffer);
    auto const  last  = first + bytes - 1;
    auto* const controller = run.controller_read_hit(hook.buffer, first, last);
    if(controller == nullptr)
    {
      return false;
    }
    if(hook.region->gate
       and not(hook.region->contains(at, bytes) and hook.region->reads_stored_bytes(at, bytes)))
        [[unlikely]]
    {
      return false;
    }
    auto const& region = *hook.region->desc;
    return run.raising_access([&] {
      auto const hz = run.owner.clock_.instruction_hz();
      {
        handler_scope const scope{run.in_handler};
        controller->on_memory_read(
            region, at, bytes, run.context_of(run.seen(run.arch->data_attrs(at)), region.secure));
      }
      run.after_model(hz);
      return false;
    });
  });
}

void machine::run_state::after_model(std::uint64_t instruction_hz)
{
  deadline = std::min(deadline, owner.scheduler_.earliest());
  if(owner.clock_.instruction_hz() != instruction_hz and in_engine)
  {
    raise_stop();
  }
}

auto machine::run_state::charged_ahead() const -> std::uint64_t
{
  if(not exact_write or stepping)
  {
    return 0;
  }
  auto const before = arch->instructions_between(block_pc, arch->pc());
  if(not before or *before >= block_size)
  {
    return 0;
  }
  return block_size - *before - 1;
}

void machine::run_state::request_precise_exit()
{
  check(uc_ctl_exit_after_insn(engine), "asking the engine to stop after the instruction");
  precise_exit = true;
}

void machine::run_state::take_precise_exit()
{
  std::uint64_t taken = 0;
  check(
      uc_ctl_exit_after_insn_taken(engine, &taken),
      "reading the instruction the engine stopped after");
  if(taken == 0)
  {
    return;
  }
  auto const at     = static_cast<address>(taken);
  auto const inside = at - block_pc < max_insn_bytes * block_size;
  auto const before = inside ? arch->instructions_between(block_pc, at) : std::nullopt;
  if(not before or *before + 1 >= block_size)
  {
    coverage.open_insns = 0;
    open_record_insns   = 0;
    return;
  }
  if(not stepping)
  {
    owner.clock_driver_.retract(icount{block_size - *before - 1});
  }
}

template <typename Access>
auto machine::run_state::raising_access(Access access) -> decltype(access())
{
  auto result = access();
  if(not precise_exit and arch->pending() and arch->deliverable_now())
  {
    request_precise_exit();
  }
  return result;
}

void machine::run_state::cpu_bus_error(address addr, arch::memory_op op)
{
  if(std::exchange(firewall_refused, false))
  {
    check(uc_ctl_refuse_mmio(engine), "refusing the engine access");
    return;
  }
  record_bus_fault(addr, op);
}

void machine::run_state::record_bus_fault(address addr, arch::memory_op op) noexcept
{
  if(not bus_fault)
  {
    bus_fault = unmapped_access{.addr = addr, .op = op};
  }
  raise_stop();
}

void machine::run_state::note_unmodelled(
    mmio_window const& window,
    std::uint32_t      offset,
    bool               write,
    initiator          by)
{
  if(by == initiator::debugger and owner.options_.strict_peripherals)
  {
    return;
  }
  auto&      logged = window.slot->logged[offset / 4];
  auto const reg    = register_name(window.slot->desc, offset / 4);
  auto const name   = window.unit->name;
  if(logged == 0)
  {
    logged = 1;
    owner.hooks_->log(
        {.kind       = log_kind::unmodelled_access,
         .pc         = access_pc(),
         .peripheral = name,
         .reg        = reg,
         .offset     = offset,
         .write      = write,
         .message    = std::format(
             "{} of {}.{} at offset {:#x}, no model", write ? "write" : "read", name, reg,
             offset)});
  }
  if(owner.options_.strict_peripherals)
  {
    throw model_error(name, reg, offset);
  }
}

void machine::run_state::note_gated(
    mmio_window const& window,
    std::uint32_t      offset,
    std::uint8_t       size,
    std::uint32_t      value,
    bool               write,
    initiator          by)
{
  auto&      slot   = *window.slot;
  auto const word   = offset / 4;
  auto const strict = owner.options_.strict_peripherals;
  if(not slot.gate_warned or strict) [[unlikely]]
  {
    auto const& name = window.unit->name;
    auto const  reg  = register_name(slot.desc, word);
    if(not std::exchange(slot.gate_warned, true))
    {
      owner.hooks_->log(
          {.kind       = log_kind::model_warning,
           .pc         = access_pc(),
           .peripheral = name,
           .reg        = reg,
           .offset     = offset,
           .write      = write,
           .message    = std::format(
               "{} of {}{}{} at offset {:#x} with its bus clock gated: {}",
               write ? "write" : "read", name, reg.empty() ? "" : ".", reg, offset,
               write ? "the write is lost" : "the read gives 0")});
    }
    if(strict)
    {
      throw model_error(name, reg, offset);
    }
  }
  auto const shown = write ? value & size_mask(size) : 0u;
  if(word < slot.layout.words())
  {
    trace_mmio(slot, window.base + offset, offset, size, shown, write, by);
  }
  note_watched(window.base + offset, size, value, write, by);
}

auto machine::run_state::raz_name(std::size_t index) const -> std::string
{
  auto const& ranges = owner.options_.raz_wi;
  if(index >= ranges.size())
  {
    return window_blocks[index - ranges.size()]->range_.name;
  }
  auto const& name   = ranges[index].name;
  auto const  shared = std::ranges::count(ranges, name, &address_range::name) > 1;
  if(name.empty())
  {
    return std::format("raz_wi[{}]", index);
  }
  return shared ? std::format("{}[{}]", name, index) : name;
}

auto machine::run_state::unmodelled_accesses() const -> std::vector<unmodelled_access>
{
  auto found = unmodelled_hits.entries()
             | std::views::transform([this](unmodelled_table::entry const& held) {
                 auto const        window = held.where >> 1;
                 auto const        word   = static_cast<std::uint32_t>(held.at);
                 unmodelled_access access{
                     .pc     = static_cast<address>(held.at >> 32),
                     .offset = word * 4,
                     .write  = (held.where & 1) != 0,
                     .reason = held.reason,
                     .hits   = held.hits};
                 if(window < windows.size())
                 {
                   auto const& mmio  = *windows[window];
                   access.peripheral = mmio.unit->name;
                   access.reg        = register_name(mmio.slot->desc, word);
                 }
                 else
                 {
                   access.peripheral = raz_name(window - windows.size());
                 }
                 return access;
               })
             | std::ranges::to<std::vector>();
  std::ranges::sort(found, {}, [](unmodelled_access const& access) {
    return std::tie(
        access.pc, access.peripheral, access.reg, access.offset, access.write, access.reason);
  });
  return found;
}

void machine::run_state::refuse_unmodelled(address addr, std::size_t size) const
{
  auto       at  = std::uint64_t{addr};
  auto const end = at + size;
  while(at < end)
  {
    auto const here = static_cast<address>(at);
    if(auto const* const region = mapped_region::find(owner.memory_, here, 1))
    {
      at += region->remaining(here);
      continue;
    }
    if(auto const* const window = window_at(here, 1))
    {
      auto const  offset = here - window->base;
      auto const& slot   = *window->slot;
      auto const  word   = offset / 4;
      auto const* rules  = word < slot.layout.words() ? slot.layout.find(word) : nullptr;
      auto const  served = word < slot.layout.words() and slot.claimed[word] != 0;
      if(served ? slot.model->storage_only(word * 4) : (rules == nullptr or not slot.model))
      {
        throw model_error(
            window->unit->name, rules == nullptr ? std::string{} : register_name(slot.desc, word),
            offset & ~3u);
      }
      at = (at & ~std::uint64_t{3}) + 4;
      continue;
    }
    if(auto const* const raz = raz_at(here, 1))
    {
      auto const width = static_cast<std::uint8_t>(std::min<std::uint64_t>(end - at, 4));
      if(arch->debug_block_serves(here, width))
      {
        at += width;
        continue;
      }
      throw model_error(raz->range->name, "", here - raz->range->start);
    }
    return;
  }
}

void machine::run_state::warn_unregistered(
    mmio_window const& window,
    std::uint32_t      offset,
    bool               write,
    initiator          by)
{
  auto const strict = owner.options_.strict_peripherals;
  if(by == initiator::debugger and strict)
  {
    return;
  }
  if(window.slot->warned.insert(offset).second)
  {
    owner.hooks_->log(
        {.kind       = log_kind::model_warning,
         .pc         = access_pc(),
         .peripheral = window.unit->name,
         .reg        = {},
         .offset     = offset,
         .write      = write,
         .message    = std::format(
             "{} of {} at offset {:#x}, no register there", write ? "write" : "read",
             window.unit->name, offset)});
  }
  if(strict)
  {
    throw model_error(window.unit->name, "", offset);
  }
}

auto machine::run_state::on_mmio_read(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    uc_mem_attrs  attrs,
    void*         user) noexcept -> std::uint64_t
{
  auto const& window  = *static_cast<mmio_window const*>(user);
  auto&       run     = *window.run;
  run.access          = attrs;
  std::uint32_t value = 0;
  run.guarded([&] {
    auto const read = run.raising_access([&] {
      return run.dispatch_read(
          window, static_cast<std::uint32_t>(offset), static_cast<std::uint8_t>(size),
          cpu_attrs(attrs));
    });
    if(read)
    {
      value = *read;
    }
    else
    {
      run.cpu_bus_error(window.base + static_cast<address>(offset), arch::memory_op::read);
    }
    return false;
  });
  return value;
}

void machine::run_state::on_mmio_write(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    std::uint64_t value,
    uc_mem_attrs  attrs,
    void*         user) noexcept
{
  auto const& window = *static_cast<mmio_window const*>(user);
  auto&       run    = *window.run;
  run.access         = attrs;
  run.guarded([&] {
    auto const done = run.raising_access([&] {
      return run.dispatch_write(
          window, static_cast<std::uint32_t>(offset), static_cast<std::uint8_t>(size),
          static_cast<std::uint32_t>(value), cpu_attrs(attrs));
    });
    if(not done)
    {
      run.cpu_bus_error(window.base + static_cast<address>(offset), arch::memory_op::write);
    }
    return false;
  });
}

auto machine::run_state::mmio_page::member_at(address addr) const noexcept -> mmio_window&
{
  auto const after = std::ranges::upper_bound(
      members, addr, {}, [](mmio_window const* window) { return window->base; });
  return **std::prev(after);
}

auto machine::run_state::on_shared_read(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    uc_mem_attrs  attrs,
    void*         user) noexcept -> std::uint64_t
{
  auto const& shared   = *static_cast<mmio_page const*>(user);
  auto&       run      = *shared.run;
  run.access           = attrs;
  auto const    addr   = static_cast<address>(shared.base + offset);
  auto const&   window = shared.member_at(addr);
  std::uint32_t value  = 0;
  run.guarded([&] {
    auto const read = run.raising_access([&] {
      return run.dispatch_read(
          window, addr - window.base, static_cast<std::uint8_t>(size), cpu_attrs(attrs));
    });
    if(read)
    {
      value = *read;
    }
    else
    {
      run.cpu_bus_error(addr, arch::memory_op::read);
    }
    return false;
  });
  return value;
}

void machine::run_state::on_shared_write(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    std::uint64_t value,
    uc_mem_attrs  attrs,
    void*         user) noexcept
{
  auto const& shared = *static_cast<mmio_page const*>(user);
  auto&       run    = *shared.run;
  run.access         = attrs;
  auto const  addr   = static_cast<address>(shared.base + offset);
  auto const& window = shared.member_at(addr);
  run.guarded([&] {
    auto const done = run.raising_access([&] {
      return run.dispatch_write(
          window, addr - window.base, static_cast<std::uint8_t>(size),
          static_cast<std::uint32_t>(value), cpu_attrs(attrs));
    });
    if(not done)
    {
      run.cpu_bus_error(addr, arch::memory_op::write);
    }
    return false;
  });
}

auto machine::add_log_sink(log_sink sink) -> hook_handle
{
  require_stopped(*this);
  auto const id = ++hooks_->last_id;
  hooks_->log_sinks.emplace(id, std::move(sink));
  return hook_handle{hooks_, id};
}
}
