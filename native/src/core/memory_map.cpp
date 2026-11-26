#include "memory_map.hpp"

#include "engine.hpp"
#include "machine_impl.hpp"

#include <popcorn/core/errors.hpp>

#include <sys/mman.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <format>
#include <ranges>
#include <string>
#include <tuple>
#include <vector>

namespace popcorn::core
{
namespace
{
constexpr std::align_val_t host_alignment{4096};

auto region_key(region_desc const& region) -> std::string
{
  return std::format("regions.{}", region.name);
}

auto region_end(region_desc const& region) noexcept -> std::uint64_t
{
  return std::uint64_t{region.start} + region.size;
}

auto protection(region_desc const& region) noexcept -> std::uint32_t
{
  std::uint32_t prot = UC_PROT_NONE;
  if(region.acc.read)
  {
    prot |= UC_PROT_READ;
  }
  if(region.acc.write and region.kind != region_kind::rom)
  {
    prot |= UC_PROT_WRITE;
  }
  if(region.acc.execute)
  {
    prot |= UC_PROT_EXEC;
  }
  return prot;
}

auto overlaps(std::uint64_t start, std::uint64_t end, address other, std::uint64_t size) noexcept
    -> bool
{
  return start < other + size and other < end;
}

void check_content(std::string const& part, region_desc const& region)
{
  if(not region.content)
  {
    return;
  }
  if(region.physical or region.kind != region_kind::rom)
  {
    throw config_error(
        part, 0, region_key(region) + ".content", "content only on a rom region that is no alias");
  }
  std::uint64_t end = 0;
  for(auto const& [index, piece] : std::views::enumerate(*region.content))
  {
    auto const first = std::uint64_t{piece.offset};
    auto const last  = first + piece.data.size();
    if(first < end or last > region.size)
    {
      throw config_error(
          part, 0, std::format("{}.content[{}]", region_key(region), index),
          std::format(
              "bytes in offset order, clear of the previous ones, inside {:#x} bytes",
              region.size));
    }
    end = last;
  }
}

auto allocate(region_desc const& region) -> std::shared_ptr<host_buffer>
{
  auto buffer  = std::make_shared<host_buffer>();
  buffer->size = region.size;
  buffer->bytes =
      host_bytes{static_cast<std::byte*>(::operator new[](region.size, host_alignment))};
  std::ranges::fill_n(
      buffer->bytes.get(), region.size,
      std::byte{region.fill.value_or(region.kind == region_kind::rom ? 0xff : 0)});
  if(region.content)
  {
    for(auto const& piece : *region.content)
    {
      std::ranges::transform(
          piece.data, buffer->bytes.get() + piece.offset,
          [](std::uint8_t value) { return std::byte{value}; });
    }
  }
  return buffer;
}
}

auto machine::mapped_region::scratch_region(
    part_description const& description,
    address_range const&    scratch,
    std::uint32_t           page) -> std::unique_ptr<mapped_region>
{
  auto const refuse = [&](std::string expected) {
    throw config_error("machine_options", 0, "scratch", std::move(expected));
  };
  auto const start = std::uint64_t{scratch.start};
  auto const end   = start + scratch.size;
  auto const name  = scratch.name.empty() ? std::string{"scratch"} : scratch.name;
  if(scratch.size == 0 or start % page != 0 or scratch.size % page != 0)
  {
    refuse(std::format("a non-empty range, start and size multiples of {} bytes", page));
  }
  for(auto const& region : description.regions)
  {
    if(overlaps(start, end, region.start, region.size))
    {
      refuse(std::format("a range outside region {}", region.name));
    }
    if(region.name == name)
    {
      refuse(std::format("a name other than region {}", region.name));
    }
  }
  for(auto const& peripheral : description.peripherals)
  {
    if(overlaps(start, end, peripheral.base, peripheral.size))
    {
      refuse(std::format("a range outside peripheral {}", peripheral.name));
    }
  }
  auto              owned = std::make_unique<region_desc const>(region_desc{
      .name       = name,
      .start      = scratch.start,
      .size       = scratch.size,
      .kind       = region_kind::ram,
      .acc        = {.read = true, .write = true, .execute = false},
      .secure     = false,
      .physical   = std::nullopt,
      .controller = std::nullopt,
      .content    = std::nullopt,
      .fill       = std::nullopt,
  });
  auto const* const desc  = owned.get();
  return std::make_unique<mapped_region>(
      mapped_region{.desc = desc, .buffer = {}, .offset = 0, .owned = std::move(owned)});
}

void buffer_free::operator()(std::byte* bytes) const noexcept
{
  if(mapped)
  {
    ::munmap(bytes, size);
  }
  else
  {
    ::operator delete[](bytes, host_alignment);
  }
}

auto allocate_lazy(std::size_t size) -> host_bytes
{
  void* const bytes = ::mmap(
      nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if(bytes == MAP_FAILED)
  {
    throw emulation_error(
        std::format("cannot map {:#x} bytes of host memory: {}", size, std::strerror(errno)));
  }
  return host_bytes{
      static_cast<std::byte*>(bytes), buffer_free{.size = size, .mapped = true}
  };
}

void release(host_bytes const& bytes, std::size_t offset, std::size_t size)
{
  auto const& deleter = bytes.get_deleter();
  if(not deleter.mapped)
  {
    return;
  }
  if(offset > deleter.size or size > deleter.size - offset)
  {
    throw emulation_error(
        std::format(
            "cannot release {:#x} bytes at offset {:#x} of a buffer of {:#x} bytes", size, offset,
            deleter.size));
  }
  if(size == 0)
  {
    return;
  }
  if(::madvise(bytes.get() + offset, size, MADV_DONTNEED) != 0)
  {
    throw emulation_error(
        std::format(
            "cannot release {:#x} bytes at offset {:#x}: {}", size, offset, std::strerror(errno)));
  }
}

auto allocate_window(region_desc const& region) -> std::shared_ptr<host_buffer>
{
  if(region.fill.value_or(0) != 0)
  {
    return allocate(region);
  }
  auto buffer   = std::make_shared<host_buffer>();
  buffer->size  = region.size;
  buffer->bytes = allocate_lazy(region.size);
  return buffer;
}

auto machine::mapped_region::build(
    uc_struct*                          engine,
    part_description const&             description,
    std::optional<address_range> const& scratch) -> std::vector<std::unique_ptr<mapped_region>>
{
  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine, &page), "reading the engine page size");

  constexpr std::uint64_t bit_band_ratio = 32;

  std::vector<std::unique_ptr<mapped_region>> memory;
  memory.reserve(description.regions.size() + 1);
  for(auto const& region : description.regions)
  {
    if(region.start % page != 0 or region.size % page != 0)
    {
      throw config_error(
          description.part, 0, region_key(region),
          std::format("start and size multiples of the engine page size, {} bytes", page));
    }
    if(region.kind == region_kind::bit_band)
    {
      if(not region.physical or region.content)
      {
        throw config_error(
            description.part, 0, region_key(region) + (region.physical ? ".content" : ".physical"),
            "a bit_band region with physical, the base of its target range, and no content");
      }
      auto const target_end = std::uint64_t{*region.physical} + region.size / bit_band_ratio;
      if(std::ranges::any_of(description.regions, [&](region_desc const& other) {
           return other.kind == region_kind::bit_band
              and *region.physical < region_end(other)
              and other.start < target_end;
         }))
      {
        throw config_error(
            description.part, 0, region_key(region) + ".physical",
            "a target range clear of every bit_band region");
      }
      continue;
    }
    check_content(description.part, region);
    memory.push_back(
        std::make_unique<mapped_region>(mapped_region{.desc = &region, .buffer = {}, .offset = 0}));
  }
  if(scratch)
  {
    memory.push_back(scratch_region(description, *scratch, page));
  }

  for(auto& mapped : memory)
  {
    auto const& region = *mapped->desc;
    if(not region.physical)
    {
      if(not mapped->buffer)
      {
        mapped->buffer = allocate(region);
      }
      continue;
    }
    auto const target = std::ranges::find_if(memory, [&](auto const& candidate) {
      auto const& other = *candidate->desc;
      return not candidate->owned
         and not other.physical
         and other.start <= *region.physical
         and *region.physical + std::uint64_t{region.size} <= region_end(other);
    });
    if(target == memory.end())
    {
      throw config_error(
          description.part, 0, region_key(region) + ".physical",
          std::format(
              "{:#010x} to {:#010x} inside a region without physical", *region.physical,
              *region.physical + std::uint64_t{region.size}));
    }
    if(not(*target)->buffer)
    {
      (*target)->buffer = allocate(*(*target)->desc);
    }
    mapped->buffer = (*target)->buffer;
    mapped->offset = *region.physical - (*target)->desc->start;
  }

  auto const owner_of = [&](mapped_region const& window) -> mapped_region const* {
    if(not window.desc->physical or window.offset != 0 or window.desc->size != window.buffer->size)
    {
      return nullptr;
    }
    auto const owner = std::ranges::find_if(memory, [&](auto const& candidate) {
      return candidate->buffer == window.buffer
         and not candidate->desc->physical
         and candidate->offset == 0
         and candidate->desc->size == window.buffer->size;
    });
    return owner == memory.end() ? nullptr : owner->get();
  };

  std::vector<mapped_region const*> mapped_order;
  try
  {
    for(bool const aliases : {false, true})
    {
      for(auto const& mapped : memory)
      {
        auto const* const owner = owner_of(*mapped);
        if((owner != nullptr) != aliases)
        {
          continue;
        }
        auto const& region = *mapped->desc;
        check(
            aliases ? uc_mem_map_alias(
                          engine, region.start, region.size, protection(region), owner->desc->start)
                    : uc_mem_map_ptr(
                          engine, region.start, region.size, protection(region),
                          mapped->buffer->bytes.get() + mapped->offset),
            std::format("mapping region {}", region.name));
        mapped_order.push_back(mapped.get());
        mapped->buffer->executable = mapped->buffer->executable or region.acc.execute;
        mapped->buffer->mappings.push_back(
            {.start    = region.start,
             .offset   = mapped->offset,
             .size     = region.size,
             .writable = (protection(region) & UC_PROT_WRITE) != 0,
             .alias    = aliases});
      }
    }
  }
  catch(...)
  {
    for(auto const* mapped : mapped_order | std::views::reverse)
    {
      std::ignore = uc_mem_unmap(engine, mapped->desc->start, mapped->desc->size);
    }
    throw;
  }
  mapped_region::reindex(memory);
  return memory;
}

void machine::mapped_region::reindex(std::span<std::unique_ptr<mapped_region> const> memory)
{
  auto index = std::make_shared<mapped_region::region_index>();
  for(auto const& mapped : memory)
  {
    index->sorted.push_back({mapped->desc->start, mapped.get()});
    mapped->index.reset();
  }
  std::ranges::sort(index->sorted, {}, &mapped_region::region_index::entry::start);
  for(std::size_t at = 1; at < index->sorted.size(); ++at)
  {
    contract_assert(region_end(*index->sorted[at - 1].region->desc) <= index->sorted[at].start);
  }
  if(not memory.empty())
  {
    memory.front()->index = std::move(index);
  }
}

auto machine::mapped_region::find(
    std::span<std::unique_ptr<mapped_region> const> memory,
    address                                         addr,
    std::size_t                                     size) -> mapped_region*
{
  if(memory.empty())
  {
    return nullptr;
  }
  auto const& index = *memory.front()->index;
  auto const  above = std::ranges::upper_bound(
      index.sorted, std::uint64_t{addr}, {}, &mapped_region::region_index::entry::start);
  if(above == index.sorted.begin())
  {
    return nullptr;
  }
  auto* const candidate = std::prev(above)->region;
  return candidate->contains(addr, size) ? candidate : nullptr;
}

auto machine::mapped_region::contains(address addr, std::size_t size) const noexcept -> bool
{
  return desc->start <= addr and addr + std::uint64_t{size} <= region_end(*desc);
}

auto machine::mapped_region::remaining(address addr) const noexcept -> std::size_t
{
  return static_cast<std::size_t>(region_end(*desc) - addr);
}

void machine::mapped_region::refresh_gates() noexcept
{
  auto const& state  = gate->state;
  auto const  first  = std::uint64_t{desc->start} + state.first;
  auto const  size   = state.size == ~std::uint32_t{} ? std::uint64_t{desc->size} - state.first
                                                      : std::uint64_t{state.size};
  auto const  open   = state.mode == window_mode::open and size != 0;
  auto const  whole  = first == desc->start and size == desc->size;
  auto const  reads  = open and state.read and not gate->viewed;
  auto const  writes = open and state.write and gate->store == window_store::direct;
  read_lo            = reads ? first : 0;
  read_hi            = reads ? first + size : 0;
  write_lo           = writes ? first : 0;
  write_hi           = writes ? first + size : 0;
  read_gated         = not(reads and whole);
  write_gated        = not(writes and whole);
}

auto machine::mapped_region::window_load(address addr, std::size_t size) const noexcept
    -> load_outcome
{
  switch(gate->state.mode)
  {
    case window_mode::closed:
      return load_outcome::unmapped;
    case window_mode::floating:
      return load_outcome::zero;
    case window_mode::open:
      break;
  }
  if(not gate->state.read or not gate->reaches(desc->size, addr - desc->start, size))
  {
    return load_outcome::unmapped;
  }
  return gate->viewed ? load_outcome::view : load_outcome::pass;
}

auto machine::mapped_region::guest_load(address addr, std::uint8_t size) const noexcept
    -> std::optional<std::uint32_t>
{
  if(gate) [[unlikely]]
  {
    auto const& view = gate->engine_view();
    switch(view.mode)
    {
      case window_mode::closed:
        return std::nullopt;
      case window_mode::floating:
        return 0u;
      case window_mode::open:
        if(not(view.read and window_gate::reaches(view, desc->size, addr - desc->start, size)))
        {
          return std::nullopt;
        }
        break;
    }
  }
  return gather_le({host(addr), size});
}

auto machine::mapped_region::reads_stored_bytes(address addr, std::uint8_t size) const noexcept
    -> bool
{
  if(not gate) [[likely]]
  {
    return true;
  }
  auto const& view = gate->engine_view();
  return view.mode == window_mode::open
     and view.read
     and window_gate::reaches(view, desc->size, addr - desc->start, size);
}

auto machine::mapped_region::guest_store_runs(address addr, std::uint8_t size) const noexcept
    -> bool
{
  if(not gate) [[likely]]
  {
    return true;
  }
  auto const& view = gate->engine_view();
  switch(view.mode)
  {
    case window_mode::closed:
      return false;
    case window_mode::floating:
      return true;
    case window_mode::open:
      break;
  }
  return view.write
     and gate->store == window_store::direct
     and window_gate::reaches(view, desc->size, addr - desc->start, size);
}

auto machine::mapped_region::host(address addr) const noexcept -> std::byte*
{
  return buffer->bytes.get() + offset + (addr - desc->start);
}

auto remove_translated(
    uc_struct*         engine,
    host_buffer const& buffer,
    std::size_t        first,
    std::size_t        last) -> std::size_t
{
  std::size_t calls = 0;
  for(auto const& window : buffer.mappings | std::views::filter(&buffer_window::separate))
  {
    auto const from = std::max(first, window.offset);
    auto const to   = std::min(last, window.offset + window.size);
    if(from < to)
    {
      auto const guest = std::uint64_t{window.start} - window.offset;
      ++calls;
      if(auto const err = uc_ctl_remove_cache(engine, guest + from, guest + to); err != UC_ERR_OK)
      {
        check(err, std::format("removing translated code at {:#010x}", guest + from));
      }
    }
  }
  return calls;
}

void machine::mapped_region::host_wrote(run_state& run, address addr, std::size_t size) const
{
  if(not buffer->executable or size == 0)
  {
    return;
  }
  auto const first = offset + (addr - desc->start);
  run.code_changed(*buffer, first, first + size);
}

void machine::mapped_region::clear_to_fill() const
{
  if(buffer->bytes.get_deleter().mapped)
  {
    release(buffer->bytes, offset, desc->size);
    return;
  }
  std::ranges::fill_n(host(desc->start), desc->size, std::byte{desc->fill.value_or(0)});
}
}
