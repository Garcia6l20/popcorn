#include "machine_impl.hpp"

#include "engine.hpp"
#include "handler_scope.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/periph/core_hold.hpp>
#include <popcorn/periph/reset_listener.hpp>
#include <popcorn/periph/snapshot_listener.hpp>

#include <reflex/enum.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace popcorn::core
{
namespace
{
constexpr std::uint64_t tcg_block_limit = 512;

auto add_sat(icount now, std::uint64_t count) noexcept -> icount
{
  constexpr auto most = std::numeric_limits<std::uint64_t>::max();
  return icount{count > most - now.value ? most : now.value + count};
}

auto hold_limit(vtime until, clock const& time) -> std::optional<icount>
{
  auto const from  = vtime{std::max(until.ps, time.epoch_time().ps)};
  auto const first = time.to_icount(from).value;
  if(first == 0)
  {
    return std::nullopt;
  }
  return icount{first - 1};
}

auto internal_end(slice_request const& request, stop const& stopped) noexcept -> bool
{
  return request.internal_stop
     and (stopped.reason == stop_reason::time
          or (request.stop_quiescent and stopped.reason == stop_reason::idle));
}

auto left(icount bound, icount done) noexcept -> std::uint64_t
{
  return bound.value - std::min(bound.value, done.value);
}

auto memory_op_of(uc_mem_type type) noexcept -> arch::memory_op
{
  switch(type)
  {
    case UC_MEM_READ:
    case UC_MEM_READ_UNMAPPED:
    case UC_MEM_READ_PROT:
    case UC_MEM_READ_AFTER:
      return arch::memory_op::read;
    case UC_MEM_WRITE:
    case UC_MEM_WRITE_UNMAPPED:
    case UC_MEM_WRITE_PROT:
      return arch::memory_op::write;
    case UC_MEM_FETCH:
    case UC_MEM_FETCH_UNMAPPED:
    case UC_MEM_FETCH_PROT:
      return arch::memory_op::fetch;
  }
  return arch::memory_op::read;
}

auto refused_access(uc_err err) noexcept -> bool
{
  return err == UC_ERR_READ_UNMAPPED
      or err == UC_ERR_WRITE_UNMAPPED
      or err == UC_ERR_FETCH_UNMAPPED
      or err == UC_ERR_READ_PROT
      or err == UC_ERR_WRITE_PROT
      or err == UC_ERR_FETCH_PROT;
}

template <typename Run> class running_scope
{
public:
  explicit running_scope(Run& run, hook_registry& hooks) noexcept : run_{run}, hooks_{hooks}
  {
    run_.running   = true;
    hooks_.running = true;
  }
  running_scope(running_scope const&)                    = delete;
  auto operator=(running_scope const&) -> running_scope& = delete;
  ~running_scope()
  {
    run_.clear_slice();
    hooks_.running = false;
    run_.running   = false;
    hooks_.drain();
  }

private:
  Run&           run_;
  hook_registry& hooks_;
};

class engine_scope
{
public:
  explicit engine_scope(bool& in_engine) noexcept : in_engine_{in_engine}
  {
    in_engine_ = true;
  }
  engine_scope(engine_scope const&)                    = delete;
  auto operator=(engine_scope const&) -> engine_scope& = delete;
  ~engine_scope()
  {
    in_engine_ = false;
  }

private:
  bool& in_engine_;
};
}

void machine::run_state::install_hooks()
{
  arch         = owner.arch_.get();
  uc_hook hook = 0;
  check(add_block_hook(hook), "adding the block hook");
  check(
      add_engine_hook<&on_interrupt>(hook, UC_HOOK_INTR, *this, 1, 0), "adding the interrupt hook");
  check(
      add_engine_hook<&on_invalid_insn>(hook, UC_HOOK_INSN_INVALID, *this, 1, 0),
      "adding the invalid instruction hook");
  check(
      add_engine_hook<&on_bad_access>(hook, UC_HOOK_MEM_UNMAPPED | UC_HOOK_MEM_PROT, *this, 1, 0),
      "adding the refused access hook");
  check(uc_ctl_exits_enable(engine), "enabling exits");
  check(uc_ctl_tb_budget_enable(engine), "enabling the instruction budget");
  check(uc_ctl_tb_budget_state(engine, &tb_budget), "reading the instruction budget");

  for(auto const& region : owner.memory_)
  {
    auto const& buffer = *region->buffer;
    if(not buffer.executable
       or std::ranges::count_if(buffer.mappings, &buffer_window::separate) < 2)
    {
      continue;
    }
    for(auto const& window : buffer.mappings)
    {
      auto const known = std::ranges::any_of(guest_windows, [&](guest_window const& watched) {
        return watched.window.start == window.start;
      });
      if(window.writable and not known)
      {
        guest_windows.push_back({.run = this, .buffer = &buffer, .window = window});
      }
    }
  }
  for(auto& watched : guest_windows)
  {
    watched.lease = page_hooks.acquire(
        watched.window.start, watched.window.start + watched.window.size - 1, hook_kind::write,
        &on_guest_store, &watched, 0);
  }
  install_memory_filter();
}

void machine::run_state::notify_before_reset(reset_kind kind)
{
  handler_scope const scope{in_handler};
  for(auto const& slot : owner.peripherals_)
  {
    if(slot)
    {
      if(auto* const listener = dynamic_cast<periph::reset_listener*>(slot->model.get()))
      {
        listener->before_reset(kind);
      }
    }
  }
}

void machine::run_state::notify_before_snapshot()
{
  handler_scope const scope{in_handler};
  for(auto const& slot : owner.peripherals_)
  {
    if(slot)
    {
      if(auto* const listener = dynamic_cast<periph::snapshot_listener*>(slot->model.get()))
      {
        listener->before_snapshot();
      }
    }
  }
}

void machine::run_state::reset_machine(reset_kind kind)
{
  notify_before_reset(kind);
  reset_notified(kind);
}

void machine::run_state::post_loop()
{
  if(not loop_armed_ps)
  {
    return;
  }
  auto const& clock = owner.clock_;
  auto const  base  = clock.board_time().ps - clock.time().ps;
  auto const  stamp = std::max(*loop_armed_ps, base);
  loop_seq          = owner.scheduler_.schedule_unnumbered(
      vtime{stamp - base}, event_id{.owner = loop_event_owner, .kind = 0}, stamp, host_lane, clock);
}

void machine::set_loop_handler(std::move_only_function<void(std::uint64_t)> handler)
{
  run_->loop_handler = std::move(handler);
}

void machine::arm_loop(std::uint64_t board_ps)
{
  disarm_loop();
  run_->loop_armed_ps = board_ps;
  run_->post_loop();
}

void machine::disarm_loop()
{
  if(run_->loop_armed_ps)
  {
    scheduler_.cancel(run_->loop_seq, loop_event_owner);
    run_->loop_armed_ps.reset();
  }
}

void machine::run_state::reset_notified(reset_kind kind)
{
  {
    handler_scope const resetting{resetting_arch};
    owner.arch_->reset_cause(kind);
  }
  if(loop_reports != 0)
  {
    end_loop_run(loop_ender::rebase);
  }
  std::exception_ptr failure;
  if(window_pending)
  {
    try
    {
      apply_pending_windows();
    }
    catch(...)
    {
      failure = std::current_exception();
    }
  }
  ++memory_generation;
  retired       = {};
  reset_pending = std::nullopt;
  owner.scheduler_.restore({}, 0);
  held_through.reset();
  auto fresh            = owner.clock_driver_.state();
  fresh.before_reset_ps = kind == reset_kind::power_on ? 0 : owner.clock_.since_power_on().ps;
  fresh.board_base_ps   = owner.clock_.board_time().ps;
  fresh.now             = {};
  fresh.epoch_icount    = {};
  fresh.epoch_time      = {};
  fresh.held            = {};
  fresh.held_time       = {};
  fresh.core_hz         = core_clock_hz(owner.description_, owner.options_);
  fresh.cpi             = owner.options_.cpi;
  rebase_pending        = true;
  owner.clock_driver_.restore(fresh);
  post_loop();
  unmapped.reset();
  trap.reset();
  bus_fault.reset();
  frames.clear();
  return_watch = 0;
  rewatch();
  resume_past.reset();
  coverage.has_previous = false;
  spin.clear();
  instant_events = 0;
  remove_step_hook();
  {
    handler_scope const resetting{resetting_arch};
    owner.arch_->reset(reset_vector);
  }
  std::ranges::fill(lines.active, 0u);
  lines.nmi_active = 0;
  for(auto const& slot : owner.peripherals_)
  {
    if(slot)
    {
      for(auto& line : slot->irqs)
      {
        line.level_ = false;
      }
      slot->nmi.level_ = false;
      for(auto& line : slot->dma)
      {
        line.level_ = false;
      }
      slot->reset_layer(kind);
      slot->held_in_reset = false;
      slot->clock_gated   = false;
    }
  }
  {
    handler_scope const resetting_models{in_handler};
    for(auto const& slot : owner.peripherals_)
    {
      if(slot and slot->model)
      {
        try
        {
          slot->model->reset(slot->regs, kind);
        }
        catch(...)
        {
          if(not failure)
          {
            failure = std::current_exception();
          }
        }
      }
    }
  }
  owner.trace_.rebase(icount{0});
  asleep_since.reset();
  open_record_insns = 0;
  rebase_sinks(icount{0});
  ++resets;
  reset_count->fetch_add(1, std::memory_order_release);
  if(core_held)
  {
    notify_core_hold(true);
  }
  if(failure)
  {
    std::rethrow_exception(failure);
  }
}

auto machine::run_state::power_cut_models() noexcept -> std::exception_ptr
{
  handler_scope const scope{in_handler};
  std::exception_ptr  first;
  for(auto const& slot : owner.peripherals_)
  {
    if(not slot or not slot->model)
    {
      continue;
    }
    try
    {
      slot->model->power_cut();
    }
    catch(...)
    {
      if(not first)
      {
        first = std::current_exception();
      }
    }
  }
  return first;
}

void machine::run_state::zero_ram()
{
  for(auto const& region : owner.memory_)
  {
    if(region->gate)
    {
      if(not region->gate->derived and not region->gate->retain)
      {
        region->clear_to_fill();
        region->host_wrote(*this, region->desc->start, region->desc->size);
      }
      continue;
    }
    if(region->owned or region->desc->kind != region_kind::ram or region->desc->physical)
    {
      continue;
    }
    std::ranges::fill_n(region->host(region->desc->start), region->desc->size, std::byte{0});
    region->host_wrote(*this, region->desc->start, region->desc->size);
  }
}

void machine::run_state::notify_core_hold(bool held)
{
  owner.arch_->hold_core(held);
  for(auto const& slot : owner.peripherals_)
  {
    if(slot)
    {
      if(auto* const listener = dynamic_cast<periph::core_hold_listener*>(slot->model.get()))
      {
        listener->on_core_hold(held);
      }
    }
  }
}

void machine::run_state::code_changed(
    host_buffer const& buffer,
    std::size_t        first,
    std::size_t        last)
{
  if(in_engine)
  {
    stale_code.push_back({.buffer = &buffer, .first = first, .last = last});
    raise_stop();
    return;
  }
  ++counters.removes_direct;
  counters.remove_calls_direct += remove_translated(engine, buffer, first, last);
}

auto machine::run_state::payload_pending() const noexcept -> bool
{
  return stop_requested()
      or reset_requested
      or end_requested
      or failure
      or unmapped
      or trap
      or bus_fault;
}

void machine::run_state::drain_stale_code()
{
  while(not stale_code.empty())
  {
    auto const& range = stale_code.back();
    ++counters.removes_in_engine;
    counters.remove_calls_in_engine +=
        remove_translated(engine, *range.buffer, range.first, range.last);
    stale_code.pop_back();
  }
  if(window_pending)
  {
    apply_pending_windows();
  }
  clear_internal_stop();
  if(payload_pending())
  {
    raise_stop();
  }
}

auto machine::run_state::wall_expired_now() noexcept -> bool
{
  wall_countdown = wall_check_blocks;
  wall_expired   = std::chrono::steady_clock::now() >= wall_deadline;
  return wall_expired;
}

auto machine::run_state::boundary_cause(icount now) const noexcept -> engine_end
{
  if(failure)
  {
    return engine_end::other;
  }
  if(stop_pending())
  {
    return stale_code.empty() ? engine_end::request : engine_end::store;
  }
  if(now >= deadline or now >= owner.scheduler_.earliest())
  {
    return engine_end::event;
  }
  return wall_expired ? engine_end::wall : engine_end::interrupt;
}

auto machine::run_state::deliverable() noexcept -> bool
{
  return guarded([this] { return arch->deliverable_now(); });
}

[[gnu::hot]] void machine::run_state::on_block(
    uc_struct*    engine,
    std::uint64_t addr,
    std::uint32_t size,
    void*         user) noexcept
{
  auto&      run      = *static_cast<run_state*>(user);
  auto const now      = run.owner.clock_driver_.exact_now();
  auto const previous = std::exchange(run.block_pc, static_cast<address>(addr));
  if(run.stop_pending()
     or now >= run.deadline
     or now >= run.owner.scheduler_.earliest()
     or (--run.wall_countdown == 0 and run.wall_expired_now())
     or (run.arch->pending() and run.deliverable()))
  {
    run.stop_at_boundary(engine, now);
    return;
  }
  if(size == 1 and previous == run.block_pc and run.skip_self_branch(engine, now)) [[unlikely]]
  {
    return;
  }
  if(run.block_watch and run.watch_block(engine)) [[unlikely]]
  {
    return;
  }
  run.block_size = size;
  if(not run.stepping)
  {
    run.owner.clock_driver_.advance(icount{size});
  }
  else if(run.stepped_block(engine, now))
  {
    return;
  }
  if(run.spin_on) [[unlikely]]
  {
    run.spin_at_block();
  }
  if(run.coverage_on) [[unlikely]]
  {
    run.count_block();
  }
  if(run.block_records) [[unlikely]]
  {
    run.record_block();
  }
}

auto machine::run_state::stepped_block(uc_struct* engine, icount now) noexcept -> bool
{
  if(it != it_step::none)
  {
    if(block_pc != it_pc or std::exchange(it_charged, true))
    {
      stop_at_boundary(engine, now);
      return true;
    }
    owner.clock_driver_.advance(icount{block_size});
    return false;
  }
  if(guarded([this] { return before_it(block_pc); }))
  {
    stop_at_boundary(engine, now);
    return true;
  }
  return false;
}

void machine::run_state::stop_at_boundary(uc_struct* engine, icount now) noexcept
{
  stop_at_block(engine, boundary_cause(now));
}

void machine::run_state::stop_at_block(uc_struct* engine, engine_end cause) noexcept
{
  end_cause           = cause;
  boundary_stop       = true;
  coverage.open_insns = 0;
  open_record_insns   = 0;
  uc_emu_stop(engine);
}

auto machine::run_state::watch_block(uc_struct* engine) noexcept -> bool
{
  auto const addr = block_pc;
  if(return_watch != 0 and addr == return_watch)
  {
    guarded([this, addr] {
      on_return_block(addr);
      return false;
    });
  }
  if(addr == return_block and until_return and guarded([this] {
       return stack_pointer() == until_return->sp;
     }))
  {
    stop_at_block(engine, engine_end::other);
    return true;
  }
  return false;
}

void machine::run_state::spin_at_block() noexcept
{
  guarded([this] {
    spin_block(block_pc);
    return false;
  });
}

void machine::run_state::count_block() noexcept
{
  guarded([this] {
    coverage.count(block_pc, block_size);
    return false;
  });
  if(stepping)
  {
    coverage.has_previous = false;
  }
}

void machine::run_state::record_block() noexcept
{
  auto const now = owner.clock_.now();
  auto const aux = static_cast<std::uint16_t>(std::min<std::uint32_t>(block_size, 0xffff));
  if(sinks_want_cut)
  {
    open_record_pc    = block_pc;
    open_record_insns = aux;
  }
  if(ring_blocks) [[unlikely]]
  {
    record_block_slow(nullptr, now, aux);
  }
  for(auto* const entry : sinks_of_kind[std::to_underlying(trace_kind::block)])
  {
    if(not entry->ranges.empty() and not in_block_ranges(entry->ranges, block_pc))
    {
      continue;
    }
    auto&      stream = entry->stream;
    auto&      batch  = entry->batch;
    auto const dt     = now.value - stream.last.value;
    if(dt <= std::numeric_limits<std::uint32_t>::max()
       and not stream.rebased
       and batch.size() + 1 < sink_batch) [[likely]]
    {
      batch.push_back({
          .kind    = trace_kind::block,
          .aux     = aux,
          .dt      = static_cast<std::uint32_t>(dt),
          .payload = {block_pc, 0, 0}
      });
      stream.last = now;
      continue;
    }
    record_block_slow(entry, now, aux);
  }
}

void machine::run_state::record_block_slow(
    sink_entry*   entry,
    icount        now,
    std::uint16_t aux) noexcept
{
  trace_record const record{
      .kind = trace_kind::block, .aux = aux, .payload = {block_pc, 0, 0}
  };
  guarded([&] {
    if(entry == nullptr)
    {
      owner.trace_.append(record, now);
    }
    else
    {
      deliver_to(*entry, record, now);
    }
    return false;
  });
}

void machine::run_state::on_step(
    uc_struct*    engine,
    std::uint64_t addr,
    std::uint32_t,
    void* user) noexcept
{
  auto& run = *static_cast<run_state*>(user);
  if(run.it != it_step::none)
  {
    return;
  }
  auto const now = run.owner.clock_driver_.exact_now();
  if(run.guarded([&run, addr] { return run.before_it(static_cast<address>(addr)); })
     or run.step_ends(now))
  {
    run.end_cause = run.failure            ? engine_end::other
                  : not run.stop_pending() ? engine_end::event
                  : run.stale_code.empty() ? engine_end::request
                                           : engine_end::store;
    uc_emu_stop(engine);
    return;
  }
  run.owner.clock_driver_.advance(icount{1});
}

void machine::run_state::on_interrupt(uc_struct* engine, std::uint32_t intno, void* user) noexcept
{
  auto& run                 = *static_cast<run_state*>(user);
  run.coverage.has_previous = false;
  run.spin.previous         = {};
  if(run.call
     and run.guarded([&run] { return run.owner.arch_->pc() == run.call->frame.return_sentinel; }))
  {
    uc_emu_stop(engine);
    return;
  }
  auto const failed = run.return_watch != 0 and run.guarded([&run, intno] {
    if(run.arch->interrupt_returns(intno, run.return_watch))
    {
      run.on_exception_return(intno);
    }
    return false;
  });
  auto const target = run.until_return;
  auto       met    = false;
  auto const stops  = run.guarded([&] {
    met = target
      and run.arch->interrupt_returns(intno, target->ret)
      and run.stack_pointer() == target->sp;
    auto const handler_returns = run.spin_on and run.arch->interrupt_returns(intno, run.arch->pc());
    auto const result          = [&run, intno] {
      flag_scope const entering{run.in_exception, true};
      return run.owner.arch_->on_interrupt(intno);
    }();
    auto const arrived = std::exchange(run.arrival_stopped, false);
    run.deadline       = std::min(run.deadline, run.owner.scheduler_.earliest());
    if(result.resumes())
    {
      if(handler_returns)
      {
        if(run.loop_reports != 0)
        {
          run.end_loop_run(loop_ender::progress);
        }
        run.spin.leave();
      }
      if(failed or arrived)
      {
        return true;
      }
      if(met)
      {
        run.returned_at   = target;
        run.boundary_stop = true;
        return true;
      }
      if(run.until_thread and run.owner.arch_->thread_mode())
      {
        run.boundary_stop = true;
        return true;
      }
      if(run.stepping and run.arch->in_it_block())
      {
        run.boundary_stop = true;
        return true;
      }
      return run.stop_on_pending();
    }
    run.trap = result;
    run.raise_stop();
    return true;
  });
  if(stops)
  {
    if(run.end_cause == engine_end::exit)
    {
      run.end_cause = engine_end::other;
    }
    uc_emu_stop(engine);
  }
}

auto machine::run_state::on_invalid_insn(uc_struct* engine, void* user) noexcept -> bool
{
  auto&      run     = *static_cast<run_state*>(user);
  bool       resumes = false;
  auto const stops   = run.guarded([&] {
    auto const result = run.owner.arch_->on_invalid_insn();
    run.deadline      = std::min(run.deadline, run.owner.scheduler_.earliest());
    resumes           = result.resumes();
    if(not resumes)
    {
      run.trap = result;
      run.raise_stop();
      return false;
    }
    return run.stop_on_pending();
  });
  if(resumes and stops)
  {
    uc_emu_stop(engine);
  }
  return resumes;
}

auto machine::run_state::stop_on_pending() -> bool
{
  if(not(arch->pending() and arch->deliverable_now()))
  {
    return false;
  }
  boundary_stop = true;
  end_cause     = engine_end::interrupt;
  return true;
}

namespace
{
template <typename Region>
[[gnu::cold, gnu::noinline]] auto
    window_routes_store(Region const& region, address addr, int size) noexcept -> bool
{
  auto const& gate = *region.gate;
  auto const& view = gate.engine_view();
  return view.mode == window_mode::open
     and view.write
     and gate.store == window_store::routed
     and window_gate::reaches(
             view, region.desc->size, addr - region.desc->start, static_cast<unsigned>(size));
}
}

auto machine::run_state::on_bad_access(
    uc_struct*,
    uc_mem_type   type,
    std::uint64_t addr,
    int           size,
    std::int64_t  value,
    void*         user) noexcept -> bool
{
  auto& run = *static_cast<run_state*>(user);
  if(type == UC_MEM_WRITE_PROT)
  {
    auto const* const region = mapped_region::find(
        run.owner.memory_, static_cast<address>(addr), static_cast<std::size_t>(size));
    auto verdict = periph::bus_verdict::allow;
    if(region != nullptr
       and region->gate
       and run.memory_filter
       and (addr & static_cast<std::uint64_t>(size - 1)) != 0) [[unlikely]]
    {
      verdict = run.window_store_verdict(
          *region, static_cast<address>(addr), static_cast<std::uint8_t>(size),
          static_cast<std::uint32_t>(value));
      if(verdict == periph::bus_verdict::read_zero_write_ignore)
      {
        uc_ctl_drop_store(run.engine);
        return true;
      }
    }
    if(verdict == periph::bus_verdict::allow
       and region != nullptr
       and region->controller != nullptr
       and (not region->gate or window_routes_store(*region, static_cast<address>(addr), size)))
    {
      run.guarded([&] {
        auto const done = run.dispatch_controller_write(
            *region, static_cast<address>(addr), static_cast<std::uint8_t>(size),
            static_cast<std::uint64_t>(value), run.store_attrs(static_cast<address>(addr)));
        if(not done)
        {
          run.record_bus_fault(static_cast<address>(addr), arch::memory_op::write);
        }
        else if(region->gate)
        {
          run.trace_memory(
              static_cast<address>(addr), static_cast<std::uint8_t>(size),
              static_cast<std::uint32_t>(value), true);
        }
        return false;
      });
      uc_ctl_drop_store(run.engine);
      return true;
    }
  }
  run.unmapped = unmapped_access{.addr = static_cast<address>(addr), .op = memory_op_of(type)};
  run.raise_stop();
  return false;
}

void machine::run_state::on_guest_store(
    void*        user,
    address      addr,
    std::uint8_t size,
    hook_kind,
    std::int64_t) noexcept
{
  auto& watched = *static_cast<guest_window*>(user);
  auto& run     = *watched.run;
  ++run.counters.guest_stores_hooked;
  run.guarded([&] {
    auto const first =
        watched.window.offset + static_cast<std::size_t>(addr - watched.window.start);
    run.code_changed(*watched.buffer, first, first + std::size_t{size});
    return true;
  });
}

void machine::run_state::clear_slice() noexcept
{
  for(auto const& range : stale_code)
  {
    try
    {
      ++counters.removes_in_engine;
      counters.remove_calls_in_engine +=
          remove_translated(engine, *range.buffer, range.first, range.last);
    }
    catch(emulation_error const&)
    {}
  }
  stale_code.clear();
  remove_step_hook();
  it = it_step::none;
  reset_requested.reset();
  end_requested = false;
  trap.reset();
  unmapped.reset();
  bus_fault.reset();
  failure = nullptr;
  clear_internal_stop();
  wall_expired = false;
  until_thread = false;
}

void machine::run_state::set_exits(std::vector<address> list)
{
  std::ranges::sort(list);
  if(list == exits)
  {
    return;
  }
  std::vector<std::uint64_t> wide{list.begin(), list.end()};
  check(uc_ctl_set_exits(engine, wide.data(), wide.size()), "setting the exit list");
  std::vector<address> changed;
  std::ranges::set_symmetric_difference(list, exits, std::back_inserter(changed));
  exits = std::move(list);
  for(auto const at : changed)
  {
    check(
        uc_ctl_remove_cache(engine, at, std::uint64_t{at} + 2),
        std::format("removing translated code at exit {:#010x}", at));
  }
}

void machine::run_state::update_stepping(slice_request const& request)
{
  if(stepping
     or not request.exact_instructions
     or left(*request.exact_instructions, executed) > tcg_block_limit)
  {
    return;
  }
  check(
      add_engine_hook<&on_step>(step_hook, UC_HOOK_CODE, *this, 1, 0), "adding the stepping hook");
  stepping = true;
}

auto machine::run_state::arm_it_step(slice_request const& request) -> bool
{
  auto const pc = arch->pc();
  it            = arch->in_it_block()               ? it_step::inside
                : arch->inside_it_block(pc, pc + 2) ? it_step::head
                                                    : it_step::none;
  if(it == it_step::none)
  {
    return false;
  }
  it_pc      = pc;
  it_next    = pc + (arch->instructions_between(pc, pc + 2) == 1 ? 2 : 4);
  it_charged = false;
  auto list  = exit_list(request);
  std::erase(list, pc);
  if(not std::ranges::contains(list, it_next))
  {
    list.push_back(it_next);
  }
  set_exits(std::move(list));
  deadline = std::min(deadline, add_sat(owner.clock_driver_.exact_now(), 1));
  return true;
}

void machine::run_state::remove_step_hook() noexcept
{
  if(stepping)
  {
    uc_hook_del(engine, step_hook);
    stepping  = false;
    step_hook = 0;
  }
}

auto machine::run_state::next_deadline(slice_request const& request) const -> icount
{
  auto const now      = owner.clock_driver_.exact_now();
  auto const progress = count_progress();
  auto       bound    = add_sat(now, left(request.max_instructions, progress));
  if(request.budget_left)
  {
    bound = std::min(bound, add_sat(now, left(*request.budget_left, executed)));
  }
  if(request.exact_instructions)
  {
    auto const rest = left(*request.exact_instructions, executed);
    bound           = std::min(bound, add_sat(now, stepping ? rest : rest - tcg_block_limit));
  }
  if(request.until_time)
  {
    bound = std::min(bound, owner.clock_.to_icount(*request.until_time));
  }
  return bound;
}

auto machine::run_state::handle_requests_pending() -> std::optional<slice_end>
{
  auto const mail = not(trap or unmapped or bus_fault) and take_mail();
  if(auto const asked = take_requested())
  {
    return slice_end{make_stop(asked->reason, asked->detail, std::nullopt)};
  }
  if(reset_requested)
  {
    auto const kind = *std::exchange(reset_requested, std::nullopt);
    if(call or until_thread or owner.options_.on_reset_request == reset_request_policy::stop)
    {
      reset_pending = kind;
      return slice_end{make_stop(
          stop_reason::reset_request, std::string{reflex::enum_value_name(kind)}, std::nullopt)};
    }
    reset_machine(kind);
  }
  if(end_requested)
  {
    end_requested = false;
    if(not arch->idle())
    {
      return slice_end{.wall_dependent = true};
    }
  }
  if(mail)
  {
    return slice_end{.wall_dependent = true};
  }
  return std::nullopt;
}

auto machine::run_state::dispatch_due(slice_request const& request) -> std::optional<slice_end>
{
  std::uint32_t countdown = wall_check_blocks;
  auto          limit     = owner.clock_driver_.exact_now();
  auto          holding   = false;
  if(request.hold_from_until and request.until_time)
  {
    auto const held = hold_limit(*request.until_time, owner.clock_);
    if(not held)
    {
      return std::nullopt;
    }
    holding = *held < limit;
    limit   = std::min(limit, *held);
  }
  while(auto const due = owner.scheduler_.pop_due(limit))
  {
    owner.clock_driver_.read_cycle_end();
    event_dispatched_at = owner.clock_driver_.exact_now();
    if(due->id.owner == arch::arch_event_owner)
    {
      arch->on_event(due->id.kind, due->payload);
    }
    else if(due->id.owner == loop_event_owner)
    {
      loop_armed_ps.reset();
      if(loop_handler)
      {
        loop_handler(due->payload);
      }
    }
    else
    {
      auto const& peripherals = owner.peripherals_;
      contract_assert(
          due->id.owner < peripherals.size()
          and peripherals[due->id.owner]
          and peripherals[due->id.owner]->model);
      handler_scope const scope{in_handler};
      peripherals[due->id.owner]->model->on_event(due->id.kind, due->payload);
    }
    if(auto end = count_instant(*due))
    {
      return end;
    }
    if(request.stop_when and stop_requested())
    {
      return handle_requests();
    }
    if(request.stop_when and asks_stop(request))
    {
      return slice_end{.stopped = make_stop(stop_reason::user, {}, std::nullopt), .asked = true};
    }
    if(--countdown == 0)
    {
      countdown = wall_check_blocks;
      if(wall_expired_now())
      {
        return slice_end{.wall_dependent = true};
      }
    }
  }
  if(not holding)
  {
    held_through.reset();
  }
  return std::nullopt;
}

auto machine::run_state::count_instant(event const& due) -> std::optional<slice_end>
{
  auto const now = owner.clock_driver_.exact_now();
  if(now != instant)
  {
    instant        = now;
    instant_events = 0;
  }
  if(++instant_events < max_events_per_instant)
  {
    return std::nullopt;
  }
  instant_events  = 0;
  auto const name = due.id.owner == arch::arch_event_owner ? std::string{"arch"}
                  : due.id.owner == loop_event_owner ? std::string{"loop"}
                                                     : owner.peripherals_[due.id.owner]->desc.name;
  return slice_end{make_stop(
      stop_reason::spin,
      std::format("events repeat without time passing: {} kind {}", name, due.id.kind),
      std::nullopt)};
}

auto machine::run_state::asks_stop(slice_request const& request) -> bool
{
  handler_scope const scope{in_handler};
  return request.stop_when();
}

void machine::run_state::read_inside_cycle(slice_request const& request, bool allowed, bool fresh)
{
  if(not request.until_time)
  {
    return;
  }
  if(not request.exact_idle_stop)
  {
    if(owner.clock_driver_.reads_inside_cycle() and owner.clock_.time() < *request.until_time)
    {
      owner.clock_driver_.read_cycle_end();
    }
    return;
  }
  if(not allowed)
  {
    return;
  }
  auto const until = *request.until_time;
  auto const now   = owner.clock_driver_.exact_now();
  if(owner.clock_.to_icount(until) != now)
  {
    return;
  }
  if(event_dispatched_at.value != 0 and event_dispatched_at == now)
  {
    owner.clock_driver_.read_cycle_end();
    return;
  }
  if(owner.clock_driver_.exact_time() <= until)
  {
    owner.clock_driver_.read_cycle_end();
    return;
  }
  if(not fresh and owner.clock_.time() >= until)
  {
    return;
  }
  if(std::ranges::none_of(owner.scheduler_.pending(), [&](event const& pending) {
       return pending.kind == deadline::time and pending.at <= now and pending.due_ps > until.ps;
     }))
  {
    owner.clock_driver_.read_exactly(until);
  }
  else
  {
    owner.clock_driver_.read_cycle_end();
  }
}

auto machine::run_state::idle_jump(slice_request const& request) -> std::optional<slice_end>
{
  if(request.stop_when
     and request.stop_when_events_only
     and request.execute
     and not core_held
     and not idle_asked)
  {
    if(stop_requested())
    {
      return handle_requests();
    }
    idle_asked = true;
    if(asks_stop(request))
    {
      return slice_end{.stopped = make_stop(stop_reason::user, {}, std::nullopt), .asked = true};
    }
  }
  auto const next = owner.scheduler_.next_deadline();
  if(not next and not request.until_time)
  {
    return slice_end{make_stop(stop_reason::idle, {}, std::nullopt)};
  }
  if(request.stop_quiescent
     and (not next or (request.until_time and *next >= owner.clock_.to_icount(*request.until_time))))
  {
    return slice_end{make_stop(stop_reason::idle, {}, std::nullopt)};
  }
  auto const now    = owner.clock_driver_.exact_now();
  auto       target = add_sat(now, left(request.max_instructions, count_progress()));
  if(next)
  {
    target = std::min(target, *next);
  }
  if(request.until_time)
  {
    target = std::min(target, owner.clock_.to_icount(*request.until_time));
  }
  if(target > now)
  {
    jumped.value += target.value - now.value;
    owner.clock_driver_.jump_to(target);
    idle_arrival = target;
  }
  return std::nullopt;
}

auto machine::run_state::exit_list(slice_request const& request) const -> std::vector<address>
{
  std::vector<address> list;
  if(request.until)
  {
    list.push_back(*request.until);
  }
  list.append_range(request.until_also);
  if(call)
  {
    list.push_back(call->frame.return_sentinel);
  }
  return list;
}

auto machine::run_state::at_until(slice_request const& request, address pc) -> bool
{
  return request.until == pc or std::ranges::contains(request.until_also, pc);
}

auto machine::run_state::leaving_until(slice_request const& request) const -> bool
{
  if(not request.leave_until
     or executed.value != 0
     or (not request.until and request.until_also.empty()))
  {
    return false;
  }
  auto const pc = arch->pc();
  return at_until(request, pc) and not std::ranges::contains(request.arrive_at, pc);
}

auto machine::run_state::arrival() const -> slice_end
{
  return slice_end{make_stop(stop_reason::address, {}, std::nullopt)};
}

void machine::run_state::step_off_until(slice_request const& request)
{
  auto list = exit_list(request);
  list.erase(std::ranges::find(list, arch->pc()));
  set_exits(std::move(list));
  deadline = std::min(deadline, add_sat(owner.clock_driver_.exact_now(), 1));
}

auto machine::run_state::bound_reached(slice_request const& request) -> std::optional<slice_end>
{
  if(return_watch != 0 and arch->pc() == return_watch)
  {
    on_return_block(return_watch);
  }
  if(call and arch->pc() == call->frame.return_sentinel)
  {
    call->returned = true;
    return slice_end{make_stop(stop_reason::returned, {}, std::nullopt)};
  }
  if(request.budget_left and executed >= *request.budget_left)
  {
    return slice_end{make_stop(stop_reason::budget, {}, std::nullopt)};
  }
  if(request.exact_instructions and executed >= *request.exact_instructions)
  {
    return slice_end{make_stop(stop_reason::budget, {}, std::nullopt)};
  }
  if(request.until_time and owner.clock_driver_.exact_time() >= *request.until_time)
  {
    auto const arrived =
        idle_arrival.value != 0 and idle_arrival == owner.clock_driver_.exact_now();
    read_inside_cycle(request, arrived or owner.clock_driver_.reads_inside_cycle(), arrived);
    return slice_end{make_stop(stop_reason::time, {}, std::nullopt)};
  }
  if((request.until or not request.until_also.empty())
     and at_until(request, owner.arch_->pc())
     and not arch->idle()
     and not leaving_until(request))
  {
    return slice_end{make_stop(stop_reason::address, {}, std::nullopt)};
  }
  if(returned_at and returned_at == request.until_return)
  {
    return slice_end{make_stop(stop_reason::returned, {}, std::nullopt)};
  }
  if(request.until_return
     and arch->pc() == request.until_return->ret
     and stack_pointer() == request.until_return->sp)
  {
    return slice_end{make_stop(stop_reason::returned, {}, std::nullopt)};
  }
  if(count_progress() >= request.max_instructions)
  {
    return slice_end{};
  }
  return std::nullopt;
}

auto machine::run_state::trap_after(uc_err err) -> std::optional<slice_end>
{
  if(bus_fault)
  {
    auto const access = *std::exchange(bus_fault, std::nullopt);
    unmapped.reset();
    trap.reset();
    auto const result = arch->on_unmapped(access.addr, access.op);
    if(result.resumes())
    {
      return std::nullopt;
    }
    return stop_from(result);
  }
  if(trap)
  {
    auto const result = *std::exchange(trap, std::nullopt);
    unmapped.reset();
    return stop_from(result);
  }
  if(err == UC_ERR_OK)
  {
    return std::nullopt;
  }
  if(refused_access(err) and unmapped)
  {
    auto const access = *std::exchange(unmapped, std::nullopt);
    auto const result = owner.arch_->on_unmapped(access.addr, access.op);
    if(result.resumes())
    {
      return std::nullopt;
    }
    return stop_from(result);
  }
  throw emulation_error(
      std::format("engine stopped at {:#010x}: {}", owner.arch_->pc(), uc_strerror(err)));
}

auto machine::run_state::wants_live() noexcept -> bool
{
  return budget_off
      or stepping
      or spin_on
      or coverage_on
      or block_records
      or block_watch
      or (arch->pending() and not deliverable());
}

void machine::run_state::sync_clock() noexcept
{
  if(counting != count_mode::budget)
  {
    return;
  }
  auto const left  = tb_budget->budget;
  auto const spent = armed - left;
  armed            = left;
  if(spent > 0)
  {
    owner.clock_driver_.advance(icount{static_cast<std::uint64_t>(spent)});
  }
  auto const current = tb_budget->cur_block;
  block_pc           = static_cast<address>(current & 0xffff'ffffu);
  block_size         = static_cast<std::uint32_t>(current >> 32);
}

void machine::run_state::rearm() noexcept
{
  if(counting != count_mode::budget)
  {
    return;
  }
  if(wants_live())
  {
    go_live();
    return;
  }
  arm_budget();
}

void machine::run_state::arm_budget() noexcept
{
  auto const now    = owner.clock_driver_.exact_now();
  auto const target = std::min(deadline, owner.scheduler_.earliest());
  auto       budget = std::int64_t{};
  if(not stop_pending() and not arch->pending() and now < target)
  {
    budget = static_cast<std::int64_t>(
        std::min<std::uint64_t>(target.value - now.value, static_cast<std::uint64_t>(budget_cap)));
  }
  armed             = budget;
  tb_budget->budget = budget;
}

void machine::run_state::go_live() noexcept
{
  counting             = count_mode::live;
  armed                = std::numeric_limits<std::int64_t>::max();
  tb_budget->budget    = armed;
  tb_budget->hook_live = 1;
}

void machine::run_state::begin_engine_run() noexcept
{
  if(tb_budget == nullptr)
  {
    counting = count_mode::live;
    return;
  }
  std::atomic_ref{tb_budget->async_exit}.store(0, std::memory_order_seq_cst);
  auto const stopping = stop_bits.load(std::memory_order_seq_cst) != 0;
  if(not stopping and wants_live())
  {
    go_live();
    return;
  }
  counting             = count_mode::budget;
  tb_budget->hook_live = 0;
  arm_budget();
}

auto machine::run_state::at_block_start_exit() noexcept -> bool
{
  auto const cause = tb_budget == nullptr ? UC_TB_EXIT_NONE : tb_budget->exit_cause;
  if(cause == UC_TB_EXIT_NONE or precise_exit)
  {
    return false;
  }
  auto const resumes = arch->pc();
  if(counting == count_mode::budget
     and cause == UC_TB_EXIT_BUDGET
     and block_size == 1
     and block_pc == resumes
     and not sites.contains(resumes)
     and guarded([this, resumes] { return arch->self_branch(resumes); }))
  {
    ++counters.self_branch_skips;
  }
  block_pc           = resumes;
  auto const now     = owner.clock_driver_.exact_now();
  auto const runs_on = cause == UC_TB_EXIT_ASYNC or counting == count_mode::budget;
  if(runs_on
     and not failure
     and not stop_pending()
     and not(counting == count_mode::budget and arch->pending())
     and now < std::min(deadline, owner.scheduler_.earliest())
     and not wall_expired_now())
  {
    return true;
  }
  stop_at_boundary_exit(now);
  return false;
}

void machine::run_state::stop_at_boundary_exit(icount now) noexcept
{
  end_cause           = boundary_cause(now);
  boundary_stop       = true;
  coverage.open_insns = 0;
  open_record_insns   = 0;
}

auto machine::run_state::engine_run() -> uc_err
{
  engine_scope const scope{in_engine};
  end_cause = engine_end::exit;
  begin_engine_run();
  auto err = UC_ERR_OK;
  for(;;)
  {
    ++counters.engine_runs;
    if(counting == count_mode::budget)
    {
      ++counters.budget_runs;
    }
    err = uc_emu_start(engine, owner.arch_->resume_address(), 0, 0, 0);
    contract_assert(entry_depth == 0);
    sync_clock();
    if(err != UC_ERR_OK or not at_block_start_exit())
    {
      break;
    }
    ++counters.ends[std::to_underlying(engine_end::budget)];
    if(counting == count_mode::budget)
    {
      arm_budget();
    }
  }
  counting = count_mode::off;
  page_hooks.forget_access();
  if(err != UC_ERR_OK)
  {
    end_cause = engine_end::other;
  }
  else if(precise_exit)
  {
    end_cause = engine_end::precise;
  }
  ++counters.ends[std::to_underlying(end_cause)];
  return err;
}

void machine::run_state::rethrow_failure()
{
  if(failure)
  {
    std::rethrow_exception(std::exchange(failure, nullptr));
  }
}

auto machine::run_state::make_stop(
    stop_reason               reason,
    std::string               detail,
    std::optional<fault_info> fault) const -> stop
{
  return stop{
      .reason       = reason,
      .where        = {.pc = owner.arch_->pc()},
      .instructions = owner.clock_.now(),
      .time         = owner.clock_.time(),
      .resets       = resets,
      .fault        = fault,
      .detail       = std::move(detail),
  };
}

auto machine::run_state::stop_from(arch::trap_result const& result) const -> slice_end
{
  return slice_end{make_stop(*result.reason(), {}, result.fault_detail())};
}

auto machine::run_state::instant_left() const noexcept -> bool
{
  auto const next = owner.scheduler_.next_deadline();
  return next and *next <= owner.clock_driver_.exact_now();
}

auto machine::run_state::count_progress() const noexcept -> icount
{
  return icount{since_ask.value + executed.value + jumped.value};
}

auto machine::run_state::finish(slice_request const& request, slice_end end) -> slice_result
{
  rethrow_failure();
  idle_arrival        = {};
  event_dispatched_at = {};
  if(not end.stopped or end.stopped->reason == stop_reason::spin)
  {
    if(auto const asked = take_requested())
    {
      end.stopped = make_stop(asked->reason, asked->detail, std::nullopt);
    }
  }
  if(not end.stopped and arrived_at_until(request))
  {
    end = arrival();
  }
  flush_sinks();
  if(not end.stopped
     and request.until_time
     and owner.clock_driver_.exact_time() >= *request.until_time
     and (request.hold_from_until or not instant_left()))
  {
    end.stopped = make_stop(stop_reason::time, {}, std::nullopt);
  }
  if(not end.stopped
     and request.stop_when
     and not request.stop_when_events_only
     and not end.wall_dependent
     and asks_stop(request))
  {
    end.stopped = make_stop(stop_reason::user, {}, std::nullopt);
    end.asked   = true;
  }
  if(request.hold_from_until
     and request.until_time
     and owner.clock_driver_.exact_time() >= *request.until_time)
  {
    held_through = owner.clock_driver_.exact_now();
  }
  if(end.stopped and not internal_end(request, *end.stopped))
  {
    auto& where = end.stopped->where;
    where       = locate(where.pc);
    emit(
        {
            .kind    = trace_kind::stop,
            .aux     = static_cast<std::uint16_t>(std::to_underlying(end.stopped->reason)),
            .payload = {where.pc, 0, 0}
    },
        where.pc, true);
  }
  flush_sinks();
  since_ask               = not end.stopped
                                and end.wall_dependent
                                and request.stop_when
                                and not request.stop_when_events_only
                              ? count_progress()
                              : icount{};
  auto const thread_ready = end.thread_ready and not end.stopped;
  return slice_result{
      .stopped      = std::move(end.stopped),
      .executed     = executed,
      .asked        = end.asked,
      .thread_ready = thread_ready};
}

auto machine::run_state::run(slice_request const& request) -> slice_result
{
  if(running)
  {
    throw machine_busy("a slice is already running");
  }
  if(invalid)
  {
    throw emulation_error("the machine was left invalid by a failed restore");
  }
  running_scope const scope{*this, *owner.hooks_};
  executed = {};
  if(not request.continues_count)
  {
    since_ask  = {};
    idle_asked = false;
  }
  jumped         = {};
  wall_countdown = wall_check_blocks;
  wall_expired   = false;
  wall_deadline  = std::chrono::steady_clock::now() + request.wall_budget;
  until_thread   = request.until_thread;
  until_return   = request.until_return;
  return_block   = until_return ? until_return->ret : address{};
  rewatch();
  if(request.leave_until)
  {
    returned_at.reset();
  }
  set_exits(exit_list(request));
  if(not call and not until_thread)
  {
    reset_pending.reset();
  }
  auto const from  = std::exchange(arrival_from, std::nullopt);
  entries_at_start = from ? from->entries : counters.entries;
  resets_at_start  = from ? from->resets : resets;
  asleep_at_start =
      request.leave_until and (request.until or not request.until_also.empty()) and arch->idle();
  for(;;)
  {
    drain_stale_code();
    auto const resets_at_turn = resets;
    auto const reset_end      = [&]() -> std::optional<slice_end> {
      if(request.until_time and resets != resets_at_turn)
      {
        return slice_end{.wall_dependent = true};
      }
      return std::nullopt;
    };
    if(auto end = handle_requests())
    {
      return finish(request, std::move(*end));
    }
    if(auto end = dispatch_due(request))
    {
      return finish(request, std::move(*end));
    }
    if(auto end = handle_requests())
    {
      return finish(request, std::move(*end));
    }
    if(auto end = reset_end())
    {
      return finish(request, std::move(*end));
    }
    if(auto end = bound_reached(request))
    {
      return finish(request, std::move(*end));
    }
    if(core_held or not request.execute)
    {
      rethrow_failure();
      if(loop_reports != 0)
      {
        end_loop_run(loop_ender::sleep);
      }
      spin.progress();
      if(arrived_at_until(request))
      {
        return finish(request, arrival());
      }
      if(auto end = idle_jump(request))
      {
        return finish(request, std::move(*end));
      }
      continue;
    }
    auto const before      = coverage_on ? arch->pc() : address{};
    auto const spin_before = spin_on ? arch->pc() : address{};
    auto const spin_asleep = spin_on and arch->idle();
    auto const entries     = counters.entries;
    auto const entry       = [this] {
      flag_scope const entering{in_exception, true};
      return arch->deliver_pending();
    }();
    if(not entry.resumes())
    {
      return finish(request, stop_from(entry));
    }
    auto const idle_now = arch->idle();
    if(asleep_since and not idle_now)
    {
      end_sleep(0);
    }
    if(until_thread and owner.thread_ready())
    {
      return finish(request, {.thread_ready = true});
    }
    if(coverage_on and arch->pc() != before)
    {
      coverage.has_previous = false;
    }
    if(spin_on and arch->pc() != spin_before)
    {
      auto const after = arch->pc();
      auto const woke  = spin_asleep and after > spin_before and after - spin_before <= 4;
      spin.previous    = {};
      if(not woke)
      {
        if(loop_reports != 0)
        {
          end_loop_run(loop_ender::exception);
        }
        spin.enter();
      }
    }
    if(arrived_at_until(request))
    {
      return finish(request, arrival());
    }
    if(idle_now)
    {
      if(not asleep_since)
      {
        asleep_since = std::pair{
            owner.clock_driver_.exact_now(),
            sinks_want_sleep ? arch->idle_reason() : std::uint8_t{0}};
      }
      if(loop_reports != 0)
      {
        end_loop_run(loop_ender::sleep);
      }
      spin.progress();
      if(auto end = idle_jump(request))
      {
        return finish(request, std::move(*end));
      }
      continue;
    }
    if(resume_past and (arch->pc() != resume_past->first or counters.entries != entries))
    {
      resume_past.reset();
    }
    update_stepping(request);
    deadline = std::min(next_deadline(request), owner.scheduler_.earliest());
    if(not boundary_stop)
    {
      coverage.has_previous = false;
      spin.previous         = {};
    }
    boundary_stop      = false;
    arrival_stopped    = false;
    auto const leaving = leaving_until(request);
    if(leaving)
    {
      step_off_until(request);
    }
    auto const it_armed = stepping and arm_it_step(request);
    auto const started  = owner.clock_driver_.exact_now();
    auto const err      = engine_run();
    if(it_armed)
    {
      it = it_step::none;
    }
    if(std::exchange(precise_exit, false))
    {
      take_precise_exit();
    }
    auto const ran = owner.clock_driver_.exact_now().value - started.value;
    if(coverage_on)
    {
      auto const pc = arch->pc();
      coverage.leave(
          *arch, pc, (it_armed and pc == it_next) or std::ranges::contains(exit_list(request), pc));
    }
    if(open_record_insns != 0)
    {
      leave_record(arch->pc());
    }
    executed.value += ran;
    retired.value += ran;
    if(ran != 0)
    {
      idle_asked = false;
    }
    if(leaving or it_armed)
    {
      set_exits(exit_list(request));
    }
    if(ran == 0)
    {
      std::ignore = wall_expired_now();
    }
    rethrow_failure();
    auto const resets_before = resets;
    if(auto end = handle_requests())
    {
      trap.reset();
      unmapped.reset();
      return finish(request, std::move(*end));
    }
    if(resets != resets_before)
    {
      if(auto end = reset_end())
      {
        return finish(request, std::move(*end));
      }
      continue;
    }
    if(auto end = trap_after(err))
    {
      return finish(request, std::move(*end));
    }
    if(wall_expired)
    {
      return finish(request, {.wall_dependent = true});
    }
  }
}

auto machine::run_slice(slice_request const& request) -> slice_result
{
  return run_->run(request);
}

void machine::interrupt() noexcept
{
  run_->stop_bits.fetch_or(run_state::stop_mail, std::memory_order_seq_cst);
  run_->request_engine_exit();
}

void machine::do_request_stop(stop_reason reason, std::string detail)
{
  {
    std::scoped_lock const lock{run_->requested_mutex};
    if(not run_->requested)
    {
      run_->requested = requested_stop{.reason = reason, .detail = std::move(detail)};
      run_->has_requested.store(true, std::memory_order_release);
    }
  }
  run_->raise_stop();
}

void machine::do_request_reset(reset_kind kind)
{
  if(kind == reset_kind::peripheral)
  {
    throw config_error(
        "request_reset", 0, "kind",
        "a machine reset kind, reset_kind::peripheral resets one peripheral");
  }
  if(not run_->reset_requested)
  {
    run_->reset_requested = kind;
  }
  run_->raise_stop();
}

void machine::do_end_slice()
{
  run_->end_requested = true;
  run_->raise_stop();
}
}
