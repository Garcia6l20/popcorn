#include "machine_impl.hpp"

#include "engine.hpp"

#include <popcorn/core/errors.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

namespace popcorn::core
{
namespace
{
constexpr auto engine_attrs(bus_attrs attrs) noexcept -> uc_mem_attrs
{
  return {
      .secure     = attrs.secure,
      .privileged = attrs.privileged,
      .debugger   = attrs.by == initiator::debugger};
}

constexpr auto reports_reads(bus_attrs attrs) noexcept -> bool
{
  return attrs.by == initiator::dma or (attrs.by == initiator::debugger and attrs.filtered);
}

enum class store_route : std::uint8_t
{
  store,
  route,
  refuse,
  unmapped,
  drop,
};

constexpr auto unfiltered_debugger(bus_attrs attrs) noexcept -> bool
{
  return attrs.by == initiator::debugger and not attrs.filtered;
}

template <typename Region>
auto window_reaches(Region const& region, address addr, std::uint8_t size) noexcept -> bool
{
  return region.gate->reaches(region.desc->size, addr - region.desc->start, size);
}

template <typename Region>
[[gnu::cold, gnu::noinline]] auto
    window_load_outcome(Region const& region, address addr, std::uint8_t size) noexcept
    -> load_outcome
{
  return region.window_load(addr, size);
}

template <typename Region>
[[gnu::cold, gnu::noinline]] auto
    window_route(Region const& region, address addr, std::uint8_t size) noexcept -> store_route
{
  auto const& gate = *region.gate;
  switch(gate.state.mode)
  {
    case window_mode::closed:
      return store_route::unmapped;
    case window_mode::floating:
      return store_route::drop;
    case window_mode::open:
      break;
  }
  if(not window_reaches(region, addr, size))
  {
    return store_route::unmapped;
  }
  if(not gate.state.write)
  {
    return store_route::refuse;
  }
  switch(gate.store)
  {
    case window_store::direct:
      return store_route::store;
    case window_store::routed:
      return store_route::route;
    case window_store::fault:
      break;
  }
  return store_route::refuse;
}

template <typename Region>
[[gnu::cold, gnu::noinline]] auto
    store_elsewhere(Region const& region, address addr, std::uint8_t size) noexcept -> store_route
{
  if(region.gate)
  {
    return window_route(region, addr, size);
  }
  return store_route::route;
}

template <typename Region>
[[gnu::always_inline]] inline auto
    store_for(Region const& region, bus_attrs attrs, address addr, std::uint8_t size) noexcept
    -> store_route
{
  if((attrs.by == initiator::debugger and (not attrs.filtered or not region.gate))
     or (region.desc->acc.write and region.desc->kind != region_kind::rom))
  {
    return store_route::store;
  }
  if(addr >= region.write_lo and std::uint64_t{addr} + size <= region.write_hi)
  {
    return store_route::store;
  }
  return store_elsewhere(region, addr, size);
}

/**
 * @brief Where the bus accesses of a block split by block_access_size() leave @p grant: past
 *        the last granted byte when that is the block end or 4-byte aligned, since no access
 *        then straddles it, else after the current access of @p size bytes.
 * @param grant Grant that holds the access at @p done.
 * @param addr First address of the block.
 * @param done Offset of the current access in the block.
 * @param end Offset of the end of the run being split.
 * @param size Size of the current access.
 */
auto granted_end(
    memory_grant const& grant,
    address             addr,
    std::size_t         done,
    std::size_t         end,
    std::uint8_t        size) noexcept -> std::size_t
{
  auto const stop =
      static_cast<std::size_t>(std::min<std::uint64_t>(end, std::uint64_t{grant.last} + 1u - addr));
  return stop == end or (std::uint64_t{addr} + stop) % 4u == 0 ? stop : done + size;
}

template <typename Region>
auto read_run(Region const& region, address at, bus_attrs attrs) noexcept -> std::size_t
{
  if(unfiltered_debugger(attrs) or not region.read_gated)
  {
    return region.remaining(at);
  }
  return at >= region.read_lo and at < region.read_hi ? region.read_hi - at : 0;
}

template <typename Region>
auto write_run(Region const& region, address at, bus_attrs attrs) noexcept -> std::size_t
{
  if(unfiltered_debugger(attrs) or not region.write_gated)
  {
    return region.remaining(at);
  }
  return at >= region.write_lo and at < region.write_hi ? region.write_hi - at : 0;
}

template <typename Region>
auto load_outcome_of(
    Region const& region,
    address       addr,
    std::uint8_t  size,
    bus_attrs     attrs) noexcept -> load_outcome
{
  if(not region.read_gated
     or unfiltered_debugger(attrs)
     or (addr >= region.read_lo and std::uint64_t{addr} + size <= region.read_hi)) [[likely]]
  {
    return load_outcome::pass;
  }
  return window_load_outcome(region, addr, size);
}
}

namespace
{
template <typename Run, typename Engine>
auto read_outside_memory(Run& run, Engine* engine, address addr, std::uint8_t size, bus_attrs attrs)
    -> std::expected<std::uint32_t, bus_error>
{
  auto const by = attrs.by;
  if(auto const* const window = run.window_at(addr, size))
  {
    auto read            = run.dispatch_read(*window, addr - window->base, size, attrs);
    run.firewall_refused = false;
    return read;
  }
  if(auto* const raz = run.raz_at(addr, size))
  {
    if(run.refuses_unprivileged(by, attrs, addr))
    {
      return std::unexpected(bus_error::denied);
    }
    std::uint32_t value = 0;
    if(by == initiator::debugger
       and run.arch->debug_block_read(addr, size, attrs, value) == arch::debug_access::served)
    {
      return value;
    }
    run.note_raz(*raz, addr - raz->range->start, false, by);
    return 0u;
  }
  if(auto const* const band = run.bit_band_at(addr, size))
  {
    return run.bit_band_read(*band, addr, size, attrs);
  }
  std::uint32_t value = 0;
  if(uc_mem_read_attrs(engine, addr, &value, size, engine_attrs(attrs)) != UC_ERR_OK)
  {
    return std::unexpected(bus_error::unmapped);
  }
  return value;
}

template <typename Run, typename Engine>
auto write_outside_memory(
    Run&          run,
    Engine*       engine,
    address       addr,
    std::uint8_t  size,
    std::uint32_t value,
    bus_attrs     attrs) -> std::expected<void, bus_error>
{
  auto const by = attrs.by;
  if(auto const* const window = run.window_at(addr, size))
  {
    auto done            = run.dispatch_write(*window, addr - window->base, size, value, attrs);
    run.firewall_refused = false;
    return done;
  }
  if(auto* const raz = run.raz_at(addr, size))
  {
    if(run.refuses_unprivileged(by, attrs, addr))
    {
      return std::unexpected(bus_error::denied);
    }
    if(by == initiator::debugger
       and run.arch->debug_block_write(addr, size, value, attrs) == arch::debug_access::served)
    {
      return {};
    }
    run.note_raz(*raz, addr - raz->range->start, true, by);
    return {};
  }
  if(auto const* const band = run.bit_band_at(addr, size))
  {
    return run.bit_band_write(*band, addr, size, value, attrs);
  }
  if(uc_mem_write_attrs(engine, addr, &value, size, engine_attrs(attrs)) != UC_ERR_OK)
  {
    return std::unexpected(bus_error::unmapped);
  }
  return {};
}

}

auto machine::run_state::check_store_window(
    mapped_region const& region,
    address              addr,
    std::uint8_t         size,
    bus_attrs            attrs) -> store_check
{
  switch(window_route(region, addr, size))
  {
    case store_route::unmapped:
      return store_check::unmapped;
    case store_route::drop:
      return store_check::drop;
    default:
      break;
  }
  switch(check_memory(addr, size, attrs, arch::memory_op::write))
  {
    case periph::bus_verdict::allow:
      break;
    case periph::bus_verdict::read_zero_write_ignore:
      return store_check::read_zero_write_ignore;
    case periph::bus_verdict::bus_error:
      return store_check::bus_error;
  }
  return store_check::allow;
}

[[gnu::always_inline]] inline auto machine::read_memory(
    mapped_region const& region,
    address              addr,
    std::uint8_t         size,
    bus_attrs            attrs) -> std::uint32_t
{
  if(reports_reads(attrs) and not run_->controller_runs.empty())
  {
    run_->note_controller_read(region, addr, size, attrs);
  }
  auto const value = gather_le({region.host(addr), size});
  run_->note_watched(addr, size, value, false, attrs.by);
  return value;
}

auto machine::do_read_granted(address addr, std::uint8_t size, bus_attrs attrs, memory_grant& grant)
    -> std::expected<std::uint32_t, bus_error>
{
  auto const* const region = mapped_region::find(memory_, addr, size);
  if(region == nullptr)
  {
    grant = {};
    return read_outside_memory(*run_, engine_.get(), addr, size, attrs);
  }
  auto const outcome = load_outcome_of(*region, addr, size, attrs);
  switch(outcome)
  {
    case load_outcome::pass:
    case load_outcome::view:
      break;
    case load_outcome::unmapped:
      grant = {};
      return std::unexpected(bus_error::unmapped);
    case load_outcome::zero:
      grant = {};
      run_->note_floating(*region, addr, false, attrs.by);
      return 0u;
  }
  if(not run_->granted(grant, addr, size))
  {
    switch(run_->check_memory(addr, size, attrs, arch::memory_op::read))
    {
      case periph::bus_verdict::allow:
        break;
      case periph::bus_verdict::read_zero_write_ignore:
        grant = {};
        run_->note_watched(addr, size, 0, false, attrs.by);
        return 0u;
      case periph::bus_verdict::bus_error:
        grant = {};
        return std::unexpected(bus_error::denied);
    }
    grant = run_->grant(*region->desc, addr, size, attrs, arch::memory_op::read);
  }
  if(outcome == load_outcome::view) [[unlikely]]
  {
    if(auto const viewed = run_->view_load(addr, size, attrs))
    {
      grant = {};
      return *viewed;
    }
  }
  return read_memory(*region, addr, size, attrs);
}

auto machine::do_read(address addr, std::uint8_t size, bus_attrs attrs)
    -> std::expected<std::uint32_t, bus_error>
{
  auto const by = attrs.by;
  if(auto const* const region = mapped_region::find(memory_, addr, size))
  {
    auto const outcome = load_outcome_of(*region, addr, size, attrs);
    switch(outcome)
    {
      case load_outcome::pass:
      case load_outcome::view:
        break;
      case load_outcome::unmapped:
        return std::unexpected(bus_error::unmapped);
      case load_outcome::zero:
        run_->note_floating(*region, addr, false, by);
        return 0u;
    }
    switch(run_->check_memory(addr, size, attrs, arch::memory_op::read))
    {
      case periph::bus_verdict::allow:
        break;
      case periph::bus_verdict::read_zero_write_ignore:
        run_->note_watched(addr, size, 0, false, by);
        return 0u;
      case periph::bus_verdict::bus_error:
        return std::unexpected(bus_error::denied);
    }
    if(outcome == load_outcome::view) [[unlikely]]
    {
      if(auto const viewed = run_->view_load(addr, size, attrs))
      {
        return *viewed;
      }
    }
    return read_memory(*region, addr, size, attrs);
  }
  return read_outside_memory(*run_, engine_.get(), addr, size, attrs);
}

[[gnu::always_inline]] inline auto machine::write_memory(
    mapped_region const& region,
    address              addr,
    std::uint8_t         size,
    std::uint32_t        value,
    bus_attrs            attrs) -> std::expected<void, bus_error>
{
  if(auto const route = store_for(region, attrs, addr, size); route != store_route::store)
  {
    switch(route)
    {
      case store_route::route:
        if(region.controller != nullptr)
        {
          return run_->dispatch_controller_write(region, addr, size, value, attrs);
        }
        break;
      case store_route::unmapped:
        return std::unexpected(bus_error::unmapped);
      case store_route::drop:
        run_->note_floating(region, addr, true, attrs.by);
        return {};
      case store_route::store:
      case store_route::refuse:
        break;
    }
    return std::unexpected(bus_error::denied);
  }
  scatter_le({region.host(addr), size}, value);
  region.host_wrote(*run_, addr, size);
  run_->note_watched(addr, size, value, true, attrs.by);
  return {};
}

auto machine::do_write_granted(
    address       addr,
    std::uint8_t  size,
    std::uint32_t value,
    bus_attrs     attrs,
    memory_grant& grant) -> std::expected<void, bus_error>
{
  auto const* const region = mapped_region::find(memory_, addr, size);
  if(region == nullptr)
  {
    grant = {};
    return write_outside_memory(*run_, engine_.get(), addr, size, value, attrs);
  }
  if(not run_->granted(grant, addr, size))
  {
    switch(run_->check_store(*region, addr, size, attrs))
    {
      case run_state::store_check::allow:
        break;
      case run_state::store_check::read_zero_write_ignore:
        grant = {};
        run_->note_watched(addr, size, value, true, attrs.by);
        return {};
      case run_state::store_check::bus_error:
        grant = {};
        return std::unexpected(bus_error::denied);
      case run_state::store_check::unmapped:
        grant = {};
        return std::unexpected(bus_error::unmapped);
      case run_state::store_check::drop:
        grant = {};
        run_->note_floating(*region, addr, true, attrs.by);
        return {};
    }
    grant = run_->grant(*region->desc, addr, size, attrs, arch::memory_op::write);
  }
  return write_memory(*region, addr, size, value, attrs);
}

auto machine::do_write(address addr, std::uint8_t size, std::uint32_t value, bus_attrs attrs)
    -> std::expected<void, bus_error>
{
  auto const by = attrs.by;
  if(auto const* const region = mapped_region::find(memory_, addr, size))
  {
    switch(run_->check_store(*region, addr, size, attrs))
    {
      case run_state::store_check::allow:
        break;
      case run_state::store_check::read_zero_write_ignore:
        run_->note_watched(addr, size, value, true, by);
        return {};
      case run_state::store_check::bus_error:
        return std::unexpected(bus_error::denied);
      case run_state::store_check::unmapped:
        return std::unexpected(bus_error::unmapped);
      case run_state::store_check::drop:
        run_->note_floating(*region, addr, true, by);
        return {};
    }
    return write_memory(*region, addr, size, value, attrs);
  }
  return write_outside_memory(*run_, engine_.get(), addr, size, value, attrs);
}

auto machine::do_read_block(address addr, std::span<std::byte> out, bus_attrs attrs)
    -> std::expected<void, block_error>
{
  std::size_t done = 0;
  while(done < out.size())
  {
    auto const        at              = static_cast<address>(addr + done);
    auto const* const region          = mapped_region::find(memory_, at, 1);
    auto const        limit           = region == nullptr ? 0 : read_run(*region, at, attrs);
    auto const        hits_controller = [&] {
      auto const first = region->offset + (at - region->desc->start);
      auto const bytes = std::min(out.size() - done, limit);
      return run_->controller_block_hit(region->buffer.get(), first, first + bytes - 1);
    };
    auto const misses = [&] {
      return not reports_reads(attrs) or run_->controller_runs.empty() or not hits_controller();
    };
    if(limit != 0
       and (unfiltered_debugger(attrs) or (run_->watches.empty() and not run_->filters_host(attrs) and misses())))
    {
      auto const run = std::min(out.size() - done, limit);
      std::memcpy(out.data() + done, region->host(at), run);
      done += run;
      continue;
    }
    if(limit != 0 and run_->watches.empty() and misses())
    {
      auto const end   = done + std::min(out.size() - done, limit);
      auto&      grant = run_->block_grant_for(attrs, arch::memory_op::read);
      while(done < end)
      {
        auto const piece = static_cast<address>(addr + done);
        auto const size  = block_access_size(piece, end - done);
        if(not run_->granted(grant, piece, size))
        {
          switch(run_->check_memory(piece, size, attrs, arch::memory_op::read))
          {
            case periph::bus_verdict::allow:
              grant = run_->grant(*region->desc, piece, size, attrs, arch::memory_op::read);
              break;
            case periph::bus_verdict::read_zero_write_ignore:
              grant = {};
              std::memset(out.data() + done, 0, size);
              done += size;
              continue;
            case periph::bus_verdict::bus_error:
              return std::unexpected(block_error{.error = bus_error::denied, .at = piece});
          }
        }
        auto const next = granted_end(grant, addr, done, end, size);
        std::memcpy(out.data() + done, region->host(piece), next - done);
        done = next;
      }
      continue;
    }
    auto const size  = block_access_size(at, out.size() - done);
    auto const value = do_read(at, size, attrs);
    if(not value)
    {
      return std::unexpected(block_error{.error = value.error(), .at = at});
    }
    scatter_le(out.subspan(done, size), *value);
    done += size;
  }
  return {};
}

auto machine::do_write_block(address addr, std::span<std::byte const> in, bus_attrs attrs)
    -> std::expected<void, block_error>
{
  struct clear_decided
  {
    std::vector<run_state::decided_store>* decided{};
    clear_decided()                                        = default;
    clear_decided(clear_decided const&)                    = delete;
    auto operator=(clear_decided const&) -> clear_decided& = delete;
    ~clear_decided()
    {
      if(decided != nullptr)
      {
        decided->clear();
      }
    }
  } clear{};
  if(attrs.by == initiator::cpu
     and run_->filters_host(attrs)
     and run_->decided.empty()
     and not(
         in.size() <= std::numeric_limits<std::uint8_t>::max()
         and run_->granted(
             run_->block_grant_for(attrs, arch::memory_op::write), addr,
             static_cast<std::uint8_t>(in.size()))))
  {
    clear.decided               = &run_->decided;
    auto&                run    = *run_;
    auto                 grant  = run.block_grant_for(attrs, arch::memory_op::write);
    mapped_region const* region = nullptr;
    std::size_t          at     = 0;
    while(at < in.size())
    {
      auto const piece = static_cast<address>(addr + at);
      auto const size  = block_access_size(piece, in.size() - at);
      if(region == nullptr
         or piece < region->desc->start
         or std::uint64_t{piece} + size > std::uint64_t{region->desc->start} + region->desc->size)
      {
        region = mapped_region::find(memory_, piece, size);
      }
      at += size;
      if(region == nullptr
         or region->controller != nullptr
         or region->gate
         or store_for(*region, attrs, piece, size) != store_route::store)
      {
        continue;
      }
      auto verdict = periph::bus_verdict::allow;
      if(not run.granted(grant, piece, size))
      {
        verdict = run.check_memory(piece, size, attrs, arch::memory_op::write);
        grant   = verdict == periph::bus_verdict::allow
                    ? run.grant(*region->desc, piece, size, attrs, arch::memory_op::write)
                    : memory_grant{};
      }
      run.decided.push_back({.at = piece, .size = size, .verdict = verdict});
      if(verdict == periph::bus_verdict::bus_error)
      {
        break;
      }
    }
  }
  auto const  by   = attrs.by;
  std::size_t done = 0;
  while(done < in.size())
  {
    auto const        at     = static_cast<address>(addr + done);
    auto const* const region = mapped_region::find(memory_, at, 1);
    if(region != nullptr
       and region->controller != nullptr
       and not region->gate
       and by != initiator::debugger)
    {
      return std::unexpected(block_error{.error = bus_error::denied, .at = at});
    }
    auto const limit = region == nullptr ? 0 : write_run(*region, at, attrs);
    auto const gated = region != nullptr and limit == 0;
    if(region != nullptr
       and not gated
       and (unfiltered_debugger(attrs) or (run_->watches.empty() and not run_->filters_host(attrs))))
    {
      auto const route = store_for(*region, attrs, at, 1);
      if(route == store_route::store)
      {
        auto const run = std::min(in.size() - done, limit);
        std::memcpy(region->host(at), in.data() + done, run);
        region->host_wrote(*run_, at, run);
        done += run;
        continue;
      }
      return std::unexpected(block_error{.error = bus_error::denied, .at = at});
    }
    if(region != nullptr
       and not gated
       and run_->watches.empty()
       and store_for(*region, attrs, at, 1) == store_route::store)
    {
      auto const  end   = done + std::min(in.size() - done, limit);
      auto        first = at;
      std::size_t dirty = 0;
      auto const  flush = [&] { region->host_wrote(*run_, first, std::exchange(dirty, 0)); };
      auto&       grant = run_->block_grant_for(attrs, arch::memory_op::write);
      try
      {
        while(done < end)
        {
          auto const piece = static_cast<address>(addr + done);
          auto const size  = block_access_size(piece, end - done);
          if(not run_->granted(grant, piece, size))
          {
            switch(run_->check_memory(piece, size, attrs, arch::memory_op::write))
            {
              case periph::bus_verdict::allow:
                grant = run_->grant(*region->desc, piece, size, attrs, arch::memory_op::write);
                break;
              case periph::bus_verdict::read_zero_write_ignore:
                flush();
                grant = {};
                done += size;
                continue;
              case periph::bus_verdict::bus_error:
                flush();
                return std::unexpected(block_error{.error = bus_error::denied, .at = piece});
            }
          }
          auto const next = granted_end(grant, addr, done, end, size);
          if(dirty == 0)
          {
            first = piece;
          }
          std::memcpy(region->host(piece), in.data() + done, next - done);
          dirty += next - done;
          done = next;
        }
      }
      catch(...)
      {
        flush();
        throw;
      }
      flush();
      continue;
    }
    auto const size       = block_access_size(at, in.size() - done);
    auto const done_write = do_write(at, size, gather_le(in.subspan(done, size)), attrs);
    if(not done_write)
    {
      return std::unexpected(block_error{.error = done_write.error(), .at = at});
    }
    done += size;
  }
  return {};
}
}
