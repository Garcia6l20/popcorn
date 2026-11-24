#include "machine_impl.hpp"

#include "engine.hpp"
#include "engine_context.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/core/version.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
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
auto levels(auto const& lines) -> std::vector<std::uint8_t>
{
  return lines
       | std::views::transform(
             [](auto const& line) { return line.level() ? std::uint8_t{1} : std::uint8_t{0}; })
       | std::ranges::to<std::vector>();
}

template <typename Item>
auto named(std::vector<Item> const& items, std::string_view name, auto key) -> Item const*
{
  auto const found = std::ranges::find(items, name, key);
  return found == items.end() ? nullptr : &*found;
}

auto window_pieces(std::span<std::byte const> bytes, std::byte fill, std::uint32_t page)
    -> std::vector<memory_piece>
{
  std::vector<std::byte> const blank(page, fill);
  std::vector<memory_piece>    pieces;
  for(std::size_t at = 0; at < bytes.size(); at += page)
  {
    auto const length = std::min<std::size_t>(page, bytes.size() - at);
    auto const here   = bytes.subspan(at, length);
    if(std::memcmp(here.data(), blank.data(), length) == 0)
    {
      continue;
    }
    if(not pieces.empty() and pieces.back().offset + pieces.back().bytes.size() == at)
    {
      pieces.back().bytes.append_range(here);
      continue;
    }
    pieces.push_back({.offset = at, .bytes = here | std::ranges::to<std::vector>()});
  }
  return pieces;
}

auto sparse_fits(memory_image const& image, std::uint64_t size, std::uint32_t page) -> bool
{
  std::uint64_t end = 0;
  for(auto const& piece : image.pieces)
  {
    auto const length = std::uint64_t{piece.bytes.size()};
    if(length == 0
       or piece.offset < end
       or piece.offset % page != 0
       or piece.offset > size
       or length > size - piece.offset
       or (length % page != 0 and piece.offset + length != size))
    {
      return false;
    }
    end = piece.offset + length;
  }
  return image.bytes.empty();
}

auto digests(std::span<popcorn::image::image const> images) -> std::vector<std::string>
{
  return images
       | std::views::transform(&popcorn::image::image::digest)
       | std::ranges::to<std::vector>();
}
}

auto machine::snapshot() const -> core::snapshot
{
  require_stopped(*this);
  if(in_call())
  {
    throw machine_busy("a call is in progress");
  }
  auto& run = *run_;
  if(run.invalid)
  {
    throw emulation_error("the machine was left invalid by a failed restore");
  }
  contract_assert(run.stale_code.empty());
  contract_assert(run.failure == nullptr);
  contract_assert(not run.trap.has_value());
  contract_assert(not run.unmapped.has_value());
  contract_assert(not run.bus_fault.has_value());
  run.notify_before_snapshot();

  snapshot_data data{
      .format             = snapshot_format_version,
      .popcorn_version    = std::string{version()},
      .unicorn_commit     = POPCORN_UNICORN_COMMIT,
      .description_digest = run.description_digest,
      .image_digests      = digests(loaded_images()),
      .config_digest      = options_.config_digest,
      .generation         = generation_,
      .trustzone          = options_.trustzone,
      .idau               = options_.idau,
  };
  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine_.get(), &page), "reading the engine page size");
  for(auto const& region : memory_)
  {
    if(region->desc->physical or (region->gate and region->gate->derived))
    {
      continue;
    }
    auto const* const first = region->host(region->desc->start);
    if(region->gate)
    {
      data.memory.push_back(
          {.region = region->desc->name,
           .start  = region->desc->start,
           .size   = region->desc->size,
           .pieces = window_pieces(
               std::span{first, region->desc->size}, std::byte{region->desc->fill.value_or(0)},
               page),
           .sparse = true});
      continue;
    }
    data.memory.push_back(
        {.region = region->desc->name,
         .start  = region->desc->start,
         .size   = region->desc->size,
         .bytes  = std::vector<std::byte>(first, first + region->desc->size)});
  }
  auto const registers = arch_->registers();
  auto const values    = read_registers(engine_.get(), registers);
  for(auto const& [reg, value] : std::views::zip(registers, values))
  {
    data.registers.push_back({.name = std::string{reg.name}, .value = value});
  }
  data.arch.owner = "arch";
  arch_->save(data.arch.data);
  for(auto const& slot : peripherals_)
  {
    if(not slot)
    {
      continue;
    }
    peripheral_image image{
        .peripheral    = slot->desc.name,
        .words         = {},
        .irq_levels    = levels(slot->irqs),
        .dma_levels    = levels(slot->dma),
        .nmi_level     = slot->nmi.level_ ? std::uint8_t{1} : std::uint8_t{0},
        .write_locked  = slot->layer.write_locked,
        .held_in_reset = slot->held_in_reset ? std::uint8_t{1} : std::uint8_t{0},
        .clock_gated   = slot->clock_gated ? std::uint8_t{1} : std::uint8_t{0},
    };
    for(std::uint32_t offset = 0; offset < slot->desc.size; offset += 4)
    {
      image.words.push_back(slot->regs.peek(offset));
    }
    data.peripherals.push_back(std::move(image));
    if(slot->model and not slot->model->stateless())
    {
      snapshot_part part{.owner = slot->desc.name, .data = {}};
      slot->model->save(part.data);
      data.models.push_back(std::move(part));
    }
  }
  data.events = {
      .pending  = scheduler_.pending()
                | std::views::filter([](event const& e) { return e.id.owner != loop_event_owner; })
                | std::ranges::to<std::vector>(),
      .next_seq = scheduler_.next_seq(),
      .next_lane_seq = scheduler_.next_lane_seq()};
  data.clock = clock_driver_.state();
  for(auto const& [id, entry] : run.intercepts)
  {
    data.intercepts.push_back({.at = entry->at, .calls = entry->calls, .spent = entry->spent});
  }
  for(auto const& [id, entry] : run.return_hooks)
  {
    return_hook_state state{.at = entry->at, .calls = entry->calls, .in_flight = {}};
    for(auto const& frame : run.frames)
    {
      if(frame.entry == entry.get())
      {
        state.in_flight.push_back(
            {.return_address = frame.ret,
             .stack_pointer  = static_cast<address>(frame.sp),
             .args           = frame.args,
             .entered        = frame.entered});
      }
    }
    data.return_hooks.push_back(std::move(state));
  }
  data.core_held     = run.core_held;
  data.held_through  = run.held_through;
  data.executed      = run.retired;
  data.reset_pending = run.reset_pending;
  return core::snapshot{
      std::move(data), std::make_shared<engine_context const>(engine_.get()), id_};
}

void machine::restore(core::snapshot const& saved)
{
  restore_checked(saved, true);
}

void machine::check_restore(core::snapshot const& saved)
{
  restore_checked(saved, false);
}

void machine::restore_checked(core::snapshot const& saved, bool apply)
{
  require_stopped(*this);
  if(in_call())
  {
    throw machine_busy("a call is in progress");
  }
  auto const& data      = saved.data();
  auto const  own       = saved.machine_id() == id_;
  auto const  registers = arch_->registers();
  if(saved.machine_id() != 0 and not own)
  {
    throw emulation_error(
        std::format(
            "the snapshot was taken by machine {}, not by machine {}", saved.machine_id(), id_));
  }
  auto const refuse = [&](std::string key, std::string expected) {
    throw config_error("snapshot", 0, std::move(key), std::move(expected));
  };
  if(data.format != snapshot_format_version)
  {
    refuse("format", std::format("snapshot_format_version {}", snapshot_format_version));
  }
  if(not own)
  {
    if(data.description_digest != run_->description_digest)
    {
      refuse(
          "description_digest",
          std::format("the digest of {}, {}", description_.part, run_->description_digest));
    }
    auto const loaded = digests(loaded_images());
    if(data.image_digests != loaded)
    {
      refuse("image_digests", std::format("the digests of the loaded images, {}", loaded));
    }
    if(data.config_digest != options_.config_digest)
    {
      refuse(
          "config_digest",
          std::format("the config digest of this machine, {}", options_.config_digest));
    }
  }
  if(data.trustzone != options_.trustzone or data.idau != options_.idau)
  {
    refuse(
        "trustzone", std::format(
                         "a snapshot of a machine with trustzone {} and the same IDAU ranges",
                         options_.trustzone));
  }

  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine_.get(), &page), "reading the engine page size");
  auto const holds = [&](memory_image const* image, mapped_region const& region) {
    auto const& desc = *region.desc;
    if(image == nullptr or image->start != desc.start or image->size != desc.size)
    {
      return false;
    }
    if(region.gate)
    {
      return image->sparse and sparse_fits(*image, desc.size, page);
    }
    return not image->sparse and image->pieces.empty() and image->bytes.size() == desc.size;
  };
  auto const lock_words = [](peripheral_slot const& slot) -> std::size_t {
    return slot.layout.has_write_once() ? (slot.layout.words() + 31) / 32 : 0;
  };
  auto const matches = [&](peripheral_image const* image, peripheral_slot const& slot) {
    if(image == nullptr)
    {
      return false;
    }
    auto const saved =
        std::array{image->words.size(), image->irq_levels.size(), image->dma_levels.size()};
    auto const live =
        std::array{std::size_t{(slot.desc.size + 3) / 4}, slot.irqs.size(), slot.dma.size()};
    auto const locks = image->write_locked.size();
    return saved == live and (locks == 0 or locks == lock_words(slot));
  };
  auto const& names   = data.clock.domain_names;
  auto const& domains = clock_driver_.state().domain_names;
  if(not std::ranges::equal(
         names | std::views::take(domains.size()), domains | std::views::take(names.size())))
  {
    refuse("clock.domain_names", std::format("the clock domains of this machine, {}", domains));
  }
  if(data.clock.epoch_icount > data.clock.now)
  {
    refuse(
        "clock.epoch_icount",
        std::format("an epoch start at or before the instruction count {}", data.clock.now.value));
  }
  for(auto const& pending : data.events.pending)
  {
    auto const owner = pending.id.owner;
    auto const known =
        owner == arch::arch_event_owner
        or (owner < peripherals_.size() and peripherals_[owner] and peripherals_[owner]->model);
    if(not known)
    {
      refuse(
          std::format("events.{}", pending.seq),
          std::format("an event of the arch or of a modelled peripheral, not owner {}", owner));
    }
  }
  struct
  {
    std::vector<std::pair<mapped_region const*, memory_image const*>> memory;
    std::vector<std::uint64_t>                                        registers;
    std::vector<peripheral_image const*>                              peripherals;
    std::vector<snapshot_part const*>                                 models;
  } plan;
  for(auto const& region : memory_)
  {
    if(region->desc->physical or (region->gate and region->gate->derived))
    {
      continue;
    }
    auto const* const image = named(data.memory, region->desc->name, &memory_image::region);
    if(not holds(image, *region))
    {
      refuse(
          std::format("memory.{}", region->desc->name),
          std::format("{} bytes at {:#010x}", region->desc->size, region->desc->start));
    }
    plan.memory.emplace_back(region.get(), image);
  }
  for(auto const& image : data.memory)
  {
    auto const mapped = std::ranges::any_of(memory_, [&](auto const& region) {
      return not region->desc->physical and region->desc->name == image.region;
    });
    if(not mapped)
    {
      refuse(
          std::format("memory.{}", image.region),
          "a RAM, flash or scratch region or a window of this machine");
    }
  }
  if(not own or not saved.has_engine_context())
  {
    plan.registers = read_registers(engine_.get(), registers);
    for(auto const& value : data.registers)
    {
      auto const found = std::ranges::find(registers, value.name, &arch::cpu_register::name);
      if(found == registers.end())
      {
        refuse(std::format("registers.{}", value.name), "a register of this core");
      }
      plan.registers[static_cast<std::size_t>(found - registers.begin())] = value.value;
    }
  }
  for(auto const& slot : peripherals_)
  {
    if(not slot)
    {
      continue;
    }
    auto const* const image =
        named(data.peripherals, slot->desc.name, &peripheral_image::peripheral);
    if(not matches(image, *slot))
    {
      refuse(
          std::format("peripherals.{}", slot->desc.name),
          std::format("{} words and the lines of {}", slot->desc.size / 4, slot->desc.name));
    }
    plan.peripherals.push_back(image);
    snapshot_part const* part = nullptr;
    if(slot->model)
    {
      part = named(data.models, slot->desc.name, &snapshot_part::owner);
      if(part == nullptr and not slot->model->stateless())
      {
        refuse(std::format("models.{}", slot->desc.name), "the bytes of its model");
      }
    }
    plan.models.push_back(part);
  }
  for(auto const& image : data.peripherals)
  {
    auto const live = std::ranges::any_of(peripherals_, [&](auto const& slot) {
      return slot and slot->desc.name == image.peripheral;
    });
    if(not live)
    {
      refuse(
          std::format("peripherals.{}", image.peripheral),
          "a peripheral or hidden model of this machine");
    }
  }
  if(not apply)
  {
    return;
  }

  auto& run = *run_;
  if(run.loop_reports != 0)
  {
    run.end_loop_run(loop_ender::rebase);
  }
  run.invalid = true;
  run.restore_memory(plan.memory);
  run.close_windows();
  if(plan.registers.empty())
  {
    check(uc_context_restore(engine_.get(), saved.context_->get()), "restoring the CPU context");
  }
  else
  {
    write_registers(engine_.get(), registers, std::move(plan.registers));
  }
  scheduler_.restore(data.events.pending, data.events.next_seq, data.events.next_lane_seq);
  clock_driver_.restore(data.clock);
  run.post_loop();
  trace_.rebase(clock_.now());
  run.asleep_since.reset();
  run.open_record_insns = 0;
  run.rebase_sinks(clock_.now());
  arch_->load(data.arch.data);
  std::ranges::fill(run.lines.active, 0u);
  run.lines.nmi_active = 0;
  auto next            = plan.peripherals.begin();
  for(auto const& slot : peripherals_)
  {
    if(not slot)
    {
      continue;
    }
    auto const& image = **next++;
    for(auto const& [index, word] : std::views::enumerate(image.words))
    {
      slot->regs.poke(static_cast<std::uint32_t>(index * 4), word);
    }
    if(image.write_locked.empty())
    {
      slot->layer.write_locked.assign(lock_words(*slot), 0);
    }
    else
    {
      slot->layer.write_locked = image.write_locked;
    }
    for(auto const& [line, level] : std::views::zip(slot->irqs, image.irq_levels))
    {
      line.level_ = level != 0;
      if(line.level_)
      {
        if(line.source_ >= run.lines.active.size())
        {
          run.lines.active.resize(line.source_ + 1);
        }
        ++run.lines.active[line.source_];
      }
    }
    slot->nmi.level_    = image.nmi_level != 0;
    slot->held_in_reset = image.held_in_reset != 0;
    slot->clock_gated   = image.clock_gated != 0;
    run.lines.nmi_active += slot->nmi.level_ ? 1u : 0u;
    for(auto const& [line, level] : std::views::zip(slot->dma, image.dma_levels))
    {
      line.level_ = level != 0;
    }
  }
  auto part = plan.models.begin();
  for(auto const& slot : peripherals_)
  {
    if(not slot)
    {
      continue;
    }
    if(auto const* const bytes = *part++; bytes != nullptr and not slot->model->stateless())
    {
      slot->model->load(bytes->data);
    }
  }

  ++run.memory_generation;
  run.restore_hook_state(data.intercepts, data.return_hooks);
  run.core_held     = data.core_held;
  run.held_through  = data.held_through;
  run.retired       = data.executed;
  run.reset_pending = data.reset_pending;
  run.frames.clear();
  run.coverage.has_previous = false;
  run.spin.clear();
  run.instant_events = 0;
  run.return_watch   = 0;
  run.rewatch();
  run.resume_past.reset();
  std::ignore = run.take_requested();
  run.reset_requested.reset();
  run.end_requested = false;
  run.clear_internal_stop();
  ++generation_;
  run.invalid = false;
}

void machine::run_state::restore_memory(
    std::span<std::pair<mapped_region const*, memory_image const*> const> plan)
{
  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine, &page), "reading the engine page size");
  for(auto const& [region, image] : plan)
  {
    if(image->sparse)
    {
      restore_window(*region, *image);
      continue;
    }
    auto&       buffer = *region->buffer;
    auto* const live   = region->host(region->desc->start);
    auto const* stored = image->bytes.data();
    auto const  size   = image->bytes.size();
    if(not buffer.executable)
    {
      std::memcpy(live, stored, size);
      continue;
    }
    std::optional<std::size_t> run_start;
    auto const                 flush = [&](std::size_t end) {
      if(run_start)
      {
        counters.restore_removed_bytes += end - *run_start;
        remove_translated(engine, buffer, region->offset + *run_start, region->offset + end);
        run_start.reset();
      }
    };
    for(std::size_t at = 0; at < size; at += page)
    {
      auto const length = std::min<std::size_t>(page, size - at);
      if(std::memcmp(live + at, stored + at, length) == 0)
      {
        flush(at);
        continue;
      }
      std::memcpy(live + at, stored + at, length);
      if(not run_start)
      {
        run_start = at;
      }
    }
    flush(size);
  }
}

void machine::run_state::restore_window(mapped_region const& region, memory_image const& image)
{
  auto* const live = region.host(region.desc->start);
  region.clear_to_fill();
  for(auto const& piece : image.pieces)
  {
    std::ranges::copy(piece.bytes, live + piece.offset);
  }
}

void machine::run_state::restore_hook_state(
    std::span<intercept_state const>   saved_intercepts,
    std::span<return_hook_state const> saved_returns)
{
  std::vector<bool> used(saved_intercepts.size());
  for(auto const& [id, entry] : intercepts)
  {
    entry->calls = 0;
    entry->spent = false;
    for(auto const& [index, state] : std::views::enumerate(saved_intercepts))
    {
      if(not used[static_cast<std::size_t>(index)] and state.at == entry->at)
      {
        used[static_cast<std::size_t>(index)] = true;
        entry->calls                          = state.calls;
        entry->spent                          = state.spent;
        break;
      }
    }
  }
  std::vector<bool> taken(saved_returns.size());
  for(auto const& [id, entry] : return_hooks)
  {
    entry->calls = 0;
    for(auto const& [index, state] : std::views::enumerate(saved_returns))
    {
      if(not taken[static_cast<std::size_t>(index)] and state.at == entry->at)
      {
        taken[static_cast<std::size_t>(index)] = true;
        entry->calls                           = state.calls;
        break;
      }
    }
  }
}
}
