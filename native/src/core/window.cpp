#include "engine.hpp"
#include "machine_impl.hpp"
#include "memory_map.hpp"

#include <popcorn/core/errors.hpp>

#include <algorithm>
#include <format>
#include <ranges>
#include <string>
#include <tuple>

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
  return state_;
}

void machine::run_state::window_block::set_state(window_state const& next)
{
  if(run->running and not run->in_handler)
  {
    throw machine_running(std::format("window {} is set while the machine runs a slice", name()));
  }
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
  state_ = next;
  if(state_.mode == window_mode::floating)
  {
    state_.read  = true;
    state_.write = true;
    state_.fetch = false;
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
      .kind       = region_kind::ram,
      .acc        = {.read = true, .write = true, .execute = request.executable},
      .secure     = request.secure,
      .physical   = std::nullopt,
      .controller = std::nullopt,
      .content    = std::nullopt,
      .fill       = request.fill,
  });
  auto region = std::make_unique<mapped_region>(
      mapped_region{.desc = owned.get(), .buffer = allocate_window(*owned), .offset = 0});
  region->owned              = std::move(owned);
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
  auto raz       = std::make_unique<raz_window>(raz_window{.run = this, .range = &block->range_});
  auto info      = window_info{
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

void machine::run_state::adopt_windows(std::size_t first, periph::model* controller) noexcept
{
  for(auto const& block : window_blocks | std::views::drop(first))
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

auto machine::do_declare_window(window_request const& request) -> device_window&
{
  return run_->declare_window(request);
}

auto machine::do_windows() const -> std::span<window_info const>
{
  return run_->window_infos;
}
}
