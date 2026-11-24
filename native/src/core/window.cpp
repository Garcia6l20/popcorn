#include "engine.hpp"
#include "machine_impl.hpp"
#include "memory_map.hpp"

#include <popcorn/core/errors.hpp>

#include <algorithm>
#include <exception>
#include <format>
#include <ranges>
#include <string>
#include <tuple>
#include <vector>

namespace popcorn::core
{
namespace
{
auto overlaps(std::uint64_t start, std::uint64_t end, address other, std::uint64_t size) -> bool
{
  return start < other + size and other < end;
}
}

auto machine::run_state::window_block::name() const noexcept -> std::string_view
{
  return range_.name;
}

auto machine::run_state::window_block::range() const noexcept -> address_range const&
{
  return range_;
}

auto machine::run_state::window_block::bytes() noexcept -> std::span<std::byte>
{
  return {region->buffer->bytes.get(), region->desc->size};
}

auto machine::run_state::window_block::state() const noexcept -> window_state const&
{
  return region->gate->state;
}

void machine::run_state::window_block::set_state(window_state const& next)
{
  if(run->running and not run->in_handler)
  {
    throw machine_running(std::format("window {} is set while the machine runs a slice", name()));
  }
  run->refuse_in_window_load("set_state");
  auto const refuse = [&](std::string expected) {
    throw config_error(
        run->owner.description_.part, 0, std::format("windows[{}].state", name()),
        std::move(expected));
  };
  auto const whole = next.size == ~std::uint32_t{};
  if(next.first % page != 0 or (not whole and next.size % page != 0))
  {
    refuse(std::format("an extent starting and sized in multiples of {} bytes", page));
  }
  if(next.first > request.size or (not whole and next.size > request.size - next.first))
  {
    refuse(std::format("an extent inside the window's {:#x} bytes", request.size));
  }
  auto normal = next;
  if(normal.mode == window_mode::floating)
  {
    normal.read  = true;
    normal.write = true;
    normal.fetch = false;
  }
  run->request_window_state(*this, normal);
}

void machine::run_state::window_block::wrote(std::uint32_t offset, std::uint32_t size)
{
  if(std::uint64_t{offset} + size > request.size)
  {
    throw config_error(
        run->owner.description_.part, 0, std::format("windows[{}].wrote", name()),
        std::format("a range inside the window's {:#x} bytes", request.size));
  }
  region->host_wrote(*run, request.start + offset, size);
}

void machine::run_state::window_block::watch_loads(
    std::uint32_t offset,
    std::uint32_t size,
    bool          on)
{
  run->refuse_in_window_load("watch_loads");
  auto const refuse = [&](std::string expected) {
    throw config_error(
        run->owner.description_.part, 0, std::format("windows[{}].watch_loads", name()),
        std::move(expected));
  };
  if(region->controller == nullptr)
  {
    refuse("a call once the machine attached its models");
  }
  if(size == 0 or std::uint64_t{offset} + size > request.size)
  {
    refuse(std::format("a non-empty range inside the window's {:#x} bytes", request.size));
  }
  run->owner.do_watch_reads(request.start + offset, size, on);
}

void machine::run_state::window_block::set_load_view(
    std::uint32_t offset,
    std::uint32_t size,
    load_view     view)
{
  if(run->running and not run->in_handler)
  {
    throw machine_running(
        std::format("the load view of window {} is set while the machine runs a slice", name()));
  }
  run->refuse_in_window_load("set_load_view");
  auto const refuse = [&](std::string expected) {
    throw config_error(
        run->owner.description_.part, 0, std::format("windows[{}].load_view", name()),
        std::move(expected));
  };
  if(not request.data_view)
  {
    refuse("a window declared with data_view");
  }
  if(size == 0 or std::uint64_t{offset} + size > request.size)
  {
    refuse(std::format("a non-empty range inside the window's {:#x} bytes", request.size));
  }
  run->set_load_view(*this, offset, size, view);
}

void machine::run_state::set_load_view(
    window_block& block,
    std::uint32_t offset,
    std::uint32_t size,
    load_view     view)
{
  auto const                  first = std::uint64_t{block.request.start} + offset;
  auto const                  end   = first + size;
  std::vector<load_view_span> next;
  next.reserve(load_views.size() + 2);
  for(auto const& span : load_views)
  {
    if(span.end <= first or span.first >= end)
    {
      next.push_back(span);
      continue;
    }
    if(span.first < first)
    {
      next.push_back({.first = span.first, .end = first, .view = span.view, .block = span.block});
    }
    if(span.end > end)
    {
      next.push_back({.first = end, .end = span.end, .view = span.view, .block = span.block});
    }
  }
  if(view != load_view::normal)
  {
    next.push_back({.first = first, .end = end, .view = view, .block = &block});
  }
  std::ranges::sort(next, {}, &load_view_span::first);
  std::vector<load_view_span> merged;
  merged.reserve(next.size());
  for(auto const& span : next)
  {
    if(not merged.empty()
       and merged.back().end == span.first
       and merged.back().block == span.block
       and merged.back().view == span.view)
    {
      merged.back().end = span.end;
      continue;
    }
    merged.push_back(span);
  }
  if(merged == load_views)
  {
    return;
  }
  load_views                 = std::move(merged);
  block.region->gate->viewed = std::ranges::any_of(
      load_views, [&](load_view_span const& span) { return span.block == &block; });
  block.region->refresh_gates();
  check(
      uc_ctl_flush_tlb(engine),
      std::format("flushing the TLB for the load view of window {}", block.request.name));
}

void machine::run_state::note_floating(
    mapped_region const& region,
    address              addr,
    bool                 write,
    initiator            by)
{
  auto const found = std::ranges::find_if(
      window_blocks, [&](auto const& block) { return block->region == &region; });
  if(found != window_blocks.end())
  {
    note_raz(
        *window_raz[static_cast<std::size_t>(found - window_blocks.begin())],
        addr - region.desc->start, write, by);
  }
}

auto machine::run_state::declare_window(window_request const& request) -> device_window&
{
  if(building == nullptr)
  {
    throw model_error({}, "window", 0);
  }
  auto const& description = owner.description_;
  auto const& options     = owner.options_;
  auto const  key         = std::format("windows[{}]", request.name);
  auto const  refuse      = [&](std::string expected) {
    throw config_error(description.part, 0, key, std::move(expected));
  };
  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine, &page), "reading the engine page size");
  auto const start = std::uint64_t{request.start};
  auto const end   = start + request.size;
  if(request.name.empty())
  {
    refuse("a non-empty name");
  }
  if(request.size == 0 or start % page != 0 or request.size % page != 0)
  {
    refuse(std::format("a non-empty range, start and size multiples of {} bytes", page));
  }
  if(end > std::uint64_t{1} << 32)
  {
    refuse("a range inside the 32-bit address space");
  }
  if(request.derived and request.retain)
  {
    refuse("derived and retain not both set");
  }
  auto const named = [&](std::string_view other) { return other == request.name; };
  if(std::ranges::any_of(
         description.regions, [&](auto const& region) { return named(region.name); }))
  {
    refuse("a name no region of the description has");
  }
  if(std::ranges::any_of(
         description.peripherals, [&](auto const& unit) { return named(unit.name); }))
  {
    refuse("a name no peripheral of the description has");
  }
  if(options.hidden_models.contains(request.name))
  {
    refuse("a name no hidden model has");
  }
  if(options.scratch and named(options.scratch->name.empty() ? "scratch" : options.scratch->name))
  {
    refuse("a name other than the scratch region's");
  }
  if(std::ranges::any_of(window_blocks, [&](auto const& other) { return named(other->name()); }))
  {
    refuse("a name no other window has");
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
  for(auto const& [index, range] : std::views::enumerate(options.raz_wi))
  {
    if(overlaps(start, end, range.start, range.size))
    {
      refuse(std::format("a range outside raz_wi[{}]", index));
    }
  }
  for(auto const& other : window_blocks)
  {
    if(overlaps(start, end, other->request.start, other->request.size))
    {
      refuse(std::format("a range outside window {}", other->name()));
    }
  }

  auto owned  = std::make_unique<region_desc const>(region_desc{
      .name       = request.name,
      .start      = request.start,
      .size       = request.size,
      .kind       = region_kind::rom,
      .acc        = {.read = true, .write = false, .execute = request.executable},
      .secure     = request.secure,
      .physical   = std::nullopt,
      .controller = std::nullopt,
      .content    = std::nullopt,
      .fill       = request.fill,
  });
  auto region = std::make_unique<mapped_region>(
      mapped_region{.desc = owned.get(), .buffer = allocate_window(*owned), .offset = 0});
  region->owned = std::move(owned);
  region->gate  = window_gate{
      .store   = request.store,
      .derived = request.derived,
      .retain  = request.retain,
  };
  region->refresh_gates();
  region->buffer->executable = request.executable;
  region->buffer->mappings.push_back(
      {.start    = request.start,
       .offset   = 0,
       .size     = request.size,
       .writable = false,
       .alias    = false});

  auto block     = std::make_unique<window_block>();
  block->run     = this;
  block->request = request;
  block->range_  = {.name = request.name, .start = request.start, .size = request.size};
  block->region  = region.get();
  block->page    = page;
  auto raz       = std::make_unique<raz_window>(
      raz_window{.run = this, .range = &block->range_, .controller = building->name});
  auto info = window_info{
      .name       = request.name,
      .start      = request.start,
      .size       = request.size,
      .secure     = request.secure,
      .controller = building->name,
      .store      = request.store};
  owner.memory_.reserve(owner.memory_.size() + 1);
  window_raz.reserve(window_raz.size() + 1);
  window_infos.reserve(window_infos.size() + 1);
  window_blocks.reserve(window_blocks.size() + 1);

  check(
      uc_mem_map_ptr(
          engine, request.start, request.size, UC_PROT_NONE, region->buffer->bytes.get()),
      std::format("mapping window {}", request.name));
  owner.memory_.push_back(std::move(region));
  window_raz.push_back(std::move(raz));
  window_infos.push_back(std::move(info));
  window_blocks.push_back(std::move(block));
  try
  {
    mapped_region::reindex(owner.memory_);
  }
  catch(...)
  {
    std::ignore = uc_mem_unmap(engine, request.start, request.size);
    owner.memory_.pop_back();
    window_raz.pop_back();
    window_infos.pop_back();
    window_blocks.pop_back();
    throw;
  }
  return *window_blocks.back();
}

void machine::run_state::adopt_windows(std::size_t first, periph::model* controller)
{
  auto const adopted = window_blocks | std::views::drop(first);
  if(not adopted.empty() and controller->stateless())
  {
    throw config_error(
        owner.description_.part, 0, std::format("windows[{}]", adopted.front()->name()),
        "a declaring model that is not stateless");
  }
  for(auto const& block : adopted)
  {
    block->region->controller = controller;
  }
}

void machine::run_state::drop_windows(std::size_t first)
{
  while(window_blocks.size() > first)
  {
    auto const& block = *window_blocks.back();
    std::ignore       = uc_mem_unmap(engine, block.request.start, block.request.size);
    std::erase_if(owner.memory_, [&](auto const& region) { return region.get() == block.region; });
    window_blocks.pop_back();
    window_raz.pop_back();
    window_infos.pop_back();
  }
  mapped_region::reindex(owner.memory_);
}

namespace
{
struct extent
{
  std::uint32_t first{};
  std::uint32_t size{};
  std::uint32_t bits{};
};

auto target_of(window_request const& request, window_state const& state) -> extent
{
  if(state.mode != window_mode::open)
  {
    return {};
  }
  auto const size = state.size == ~std::uint32_t{} ? request.size - state.first : state.size;
  auto       bits = std::uint32_t{};
  bits |= state.read ? std::uint32_t{UC_PROT_READ} : 0u;
  bits |= state.fetch and request.executable ? std::uint32_t{UC_PROT_EXEC} : 0u;
  bits |= state.write and request.store == window_store::direct ? std::uint32_t{UC_PROT_WRITE} : 0u;
  return {.first = state.first, .size = size, .bits = size == 0 ? 0u : bits};
}
}

void machine::run_state::apply_window(window_block& block)
{
  auto&      gate         = *block.region->gate;
  auto const want         = target_of(block.request, gate.state);
  auto const start        = std::uint64_t{block.request.start};
  auto const same         = gate.applied_size == want.size and gate.applied_first == want.first;
  auto       changed      = false;
  auto const old_first    = std::size_t{gate.applied_first};
  auto const old_last     = old_first + gate.applied_size;
  auto       retired      = (gate.applied_bits & UC_PROT_EXEC) == 0;
  auto const was_floating = gate.applied == window_mode::floating;
  auto const retire       = [&] {
    if(not retired)
    {
      retired = true;
      code_changed(*block.region->buffer, old_first, old_last);
    }
  };
  try
  {
    if(gate.applied_size != 0 and (not same or want.size == 0))
    {
      check(
          uc_mem_protect(engine, start + gate.applied_first, gate.applied_size, UC_PROT_NONE),
          std::format("closing window {}", block.request.name));
      gate.applied_size  = 0;
      gate.applied_bits  = 0;
      gate.applied_state = window_state{};
      gate.applied       = window_mode::closed;
      changed            = true;
      retire();
    }
    if(auto const floating = gate.state.mode == window_mode::floating; floating != was_floating)
    {
      auto const index = static_cast<std::size_t>(
          std::ranges::find_if(
              window_blocks, [&](auto const& held) { return held.get() == &block; })
          - window_blocks.begin());
      if(floating)
      {
        check(
            uc_mem_unmap(engine, start, block.request.size),
            std::format("unmapping window {} to float it", block.request.name));
        auto const err = map_engine_mmio<&on_raz_read, &on_raz_write>(
            start, block.request.size, *window_raz[index]);
        if(err != UC_ERR_OK)
        {
          std::ignore = uc_mem_map_ptr(
              engine, start, block.request.size, UC_PROT_NONE, block.region->buffer->bytes.get());
          check(err, std::format("floating window {}", block.request.name));
        }
      }
      else
      {
        check(
            uc_mem_unmap(engine, start, block.request.size),
            std::format("unmapping the floating window {}", block.request.name));
        auto const err = uc_mem_map_ptr(
            engine, start, block.request.size, UC_PROT_NONE, block.region->buffer->bytes.get());
        if(err != UC_ERR_OK)
        {
          std::ignore = map_engine_mmio<&on_raz_read, &on_raz_write>(
              start, block.request.size, *window_raz[index]);
          check(err, std::format("mapping window {} after it floated", block.request.name));
        }
      }
      changed = true;
    }
    if(want.size != 0 and (gate.applied_size != want.size or gate.applied_bits != want.bits))
    {
      check(
          uc_mem_protect(engine, start + want.first, want.size, want.bits),
          std::format("opening window {}", block.request.name));
      changed = true;
      if((want.bits & UC_PROT_EXEC) == 0)
      {
        retire();
      }
    }
  }
  catch(...)
  {
    gate.state = gate.applied_state;
    block.region->refresh_gates();
    ++memory_generation;
    gate.pending.reset();
    if(changed)
    {
      std::ignore = uc_ctl_flush_tlb(engine);
    }
    throw;
  }
  gate.applied_first = want.first;
  gate.applied_size  = want.size;
  gate.applied_bits  = want.bits;
  gate.applied       = gate.state.mode;
  gate.applied_state = gate.state;
  if(changed)
  {
    check(
        uc_ctl_flush_tlb(engine),
        std::format("flushing the TLB for window {}", block.request.name));
  }
}

void machine::run_state::request_window_state(window_block& block, window_state const& next)
{
  auto&      gate         = *block.region->gate;
  auto const before       = target_of(block.request, gate.state);
  auto const after        = target_of(block.request, next);
  auto const mapping_gone = before.size != 0
                        and (after.size == 0
                             or after.first != before.first
                             or after.size != before.size
                             or ((before.bits & UC_PROT_EXEC) != 0
                                 and (after.bits & UC_PROT_EXEC) == 0));
  auto const inside =
      in_engine
      and std::uint64_t{access_pc()} >= block.request.start
      and std::uint64_t{access_pc()} < std::uint64_t{block.request.start} + block.request.size;
  if(mapping_gone and in_engine)
  {
    request_precise_exit();
  }
  gate.state = next;
  block.region->refresh_gates();
  ++memory_generation;
  if(inside)
  {
    gate.pending   = next;
    window_pending = true;
    raise_stop();
  }
  else
  {
    gate.pending.reset();
    apply_window(block);
  }
}

void machine::run_state::apply_pending_windows()
{
  window_pending = false;
  std::exception_ptr first;
  for(auto const& block : window_blocks)
  {
    auto& gate = *block->region->gate;
    if(gate.pending)
    {
      gate.pending.reset();
      try
      {
        apply_window(*block);
      }
      catch(...)
      {
        if(not first)
        {
          first = std::current_exception();
        }
      }
    }
  }
  if(first)
  {
    std::rethrow_exception(first);
  }
}

void machine::run_state::close_windows()
{
  window_pending    = false;
  auto const viewed = not load_views.empty();
  load_views.clear();
  std::exception_ptr first;
  for(auto const& block : window_blocks)
  {
    auto& gate = *block->region->gate;
    gate.pending.reset();
    gate.viewed = false;
    gate.state  = window_state{};
    block->region->refresh_gates();
    try
    {
      apply_window(*block);
    }
    catch(...)
    {
      if(not first)
      {
        first = std::current_exception();
      }
    }
  }
  if(viewed)
  {
    check(uc_ctl_flush_tlb(engine), "flushing the TLB for the dropped load views");
  }
  if(first)
  {
    std::rethrow_exception(first);
  }
}

auto machine::do_declare_window(window_request const& request) -> device_window&
{
  return run_->declare_window(request);
}

auto machine::do_windows() const -> std::span<window_info const>
{
  return run_->window_infos;
}
}
