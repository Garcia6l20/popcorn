#include "machine.hpp"
#include "python_callable.hpp"

#include <popcorn/core/errors.hpp>

#include <reflex/py.hpp>

#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/vector.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <concepts>
#include <exception>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace popcorn::bind
{
namespace
{
namespace nb = reflex::py::nb;

void refuse_both(std::optional<std::uint64_t> for_ps, std::optional<std::uint64_t> deadline_ps)
{
  if(for_ps and deadline_ps)
  {
    throw std::invalid_argument("a wait takes a duration or a deadline, not both");
  }
}

auto record(stop const& stopped) -> stop_record
{
  stop_record out{
      .reason       = stopped.reason,
      .where        = owned(stopped.where),
      .instructions = stopped.instructions.value,
      .time_ps      = stopped.time.ps,
      .resets       = stopped.resets,
      .fault        = std::nullopt,
      .detail       = stopped.detail,
  };
  if(stopped.fault)
  {
    out.fault = fault_record{
        .kind          = stopped.fault->kind,
        .fault_address = stopped.fault->fault_address,
        .status        = stopped.fault->status,
        .detail        = stopped.fault->detail,
    };
  }
  return out;
}

auto held_predicate(std::shared_ptr<detail::python_callable> held)
    -> std::move_only_function<bool()>
{
  return [held = std::move(held)] {
    detail::gil_entry const gil;
    return nb::cast<bool>(detail::call_python([&] { return (*held)(); }));
  };
}

auto predicate_of(std::optional<nb::object> callable) -> std::move_only_function<bool()>
{
  if(not callable or callable->is_none())
  {
    return {};
  }
  return held_predicate(detail::held(std::move(*callable)));
}

auto gated(native_predicate const& gate, std::shared_ptr<detail::python_callable> ready)
    -> std::move_only_function<bool()>
{
  return [gate = gate.test(), ready = held_predicate(std::move(ready))] mutable {
    return gate() and ready();
  };
}

auto exception_number(core::machine& target) -> std::uint32_t
{
  auto const xpsr = target.regs().find("xpsr");
  return xpsr ? static_cast<std::uint32_t>(target.regs().read(*xpsr) & 0x1ffu) : 0;
}

auto pending_enabled_exceptions(core::machine& target) -> std::vector<std::uint32_t>
{
  constexpr address                                      icsr{0xe000'ed04u};
  constexpr address                                      iser{0xe000'e100u};
  constexpr address                                      ispr{0xe000'e200u};
  constexpr std::array<std::pair<std::uint32_t, int>, 3> system{
      {{2u, 31}, {14u, 28}, {15u, 26}}
  };
  std::vector<std::uint32_t> found;
  if(auto const pending = target.mem().read(icsr, 4))
  {
    for(auto const& [number, bit] : system)
    {
      if(((*pending >> bit) & 1u) != 0u)
      {
        found.push_back(number);
      }
    }
  }
  std::uint32_t const count = target.description().core.num_irqs;
  for(std::uint32_t word = 0; word * 32u < count; ++word)
  {
    auto const enabled = target.mem().read(iser + 4u * word, 4);
    auto const pending = target.mem().read(ispr + 4u * word, 4);
    if(not enabled or not pending)
    {
      break;
    }
    for(auto bits = *enabled & *pending; bits != 0u; bits &= bits - 1u)
    {
      auto const irq = word * 32u + static_cast<std::uint32_t>(std::countr_zero(bits));
      if(irq < count)
      {
        found.push_back(16u + irq);
      }
    }
  }
  return found;
}

constexpr auto signal_check = std::chrono::milliseconds{50};

void wait_interruptibly(
    core::host&                 on,
    core::halt_ticket const&    ticket,
    detail::host_abandon const& abandon)
{
  detail::count_interruptible_wait();
  for(;;)
  {
    auto settled = false;
    {
      nb::gil_scoped_release const released;
      settled = on.wait_settled(core::member_id{}, ticket, signal_check);
    }
    if(settled)
    {
      return;
    }
    if(PyErr_CheckSignals() != 0)
    {
      nb::python_error const raised;
      abandon();
      throw raised;
    }
  }
}

auto cancel_goal(std::weak_ptr<core::host> host, detail::host_abandon abandon)
    -> std::move_only_function<bool()>
{
  return [host = std::move(host), abandon = std::move(abandon)] {
    auto const on = host.lock();
    if(on == nullptr)
    {
      return false;
    }
    std::optional<std::uint64_t> parks;
    {
      nb::gil_scoped_release const released;
      parks = on->request_cancel(core::member_id{});
    }
    if(parks)
    {
      wait_interruptibly(*on, {.finish = true, .with_host = true, .parks = *parks}, abandon);
    }
    return parks.has_value() or (core::detail::on_host_thread and not on->abandoned());
  };
}

void report_cancelled_finish(core::host_future<core::goal_result> const& watched)
{
  if(not watched.done())
  {
    return;
  }
  try
  {
    std::ignore = watched.get();
  }
  catch(core::chained_error const& chained)
  {
    try
    {
      std::rethrow_exception(chained.during());
    }
    catch(core::operation_cancelled const&)
    {
      try
      {
        auto raised = detail::python_exception(chained.raised());
        auto cause  = nb::module_::import_("asyncio").attr("CancelledError")();
        PyException_SetContext(raised.ptr(), cause.release().ptr());
        PyErr_SetRaisedException(raised.release().ptr());
      }
      catch(nb::python_error& failed)
      {
        failed.restore();
      }
      PyErr_WriteUnraisable(nullptr);
    }
    catch(...)
    {}
  }
  catch(...)
  {}
}

auto cancel_reporting_finish(std::move_only_function<bool()> cancel)
    -> std::move_only_function<bool(core::host_future<core::goal_result> const&)>
{
  return [cancel = std::move(cancel)](core::host_future<core::goal_result> const& watched) mutable {
    auto const cancelled = cancel();
    report_cancelled_finish(watched);
    return cancelled;
  };
}

void refuse_inside(core::host const& on)
{
  if(on.owns_engine())
  {
    throw popcorn::machine_busy("a run from inside a callback of this machine");
  }
  if(core::detail::on_host_thread or core::detail::host_locks_held > 0)
  {
    throw popcorn::machine_running("a run from inside a callback of another machine");
  }
}

auto later(std::uint64_t now_ps, std::uint64_t delay_ps) -> vtime
{
  if(delay_ps > std::numeric_limits<std::uint64_t>::max() - now_ps)
  {
    throw config_error("run", 0, "for", "a virtual time within 2^64 picoseconds");
  }
  return vtime{now_ps + delay_ps};
}
}

auto machine_handle::lock_for_request() const -> core::held_lock
{
  detail::raise_kept_log_error(*slot_->logs);
  if(host()->abandoned())
  {
    throw core::machine_closed("the host was abandoned");
  }
  refuse_inside(*host());
  detail::require_host_start();
  auto held = lock_releasing();
  if(host()->busy(held, core::member_id{}))
  {
    throw popcorn::machine_busy("a run, step, wait or running() is already active on this machine");
  }
  return held;
}

auto detail::stop_info(stop const& stopped) -> stop_record
{
  return record(stopped);
}

auto machine_handle::lock_releasing() const -> core::held_lock
{
  return detail::lock_releasing_gil(*host());
}

void machine_handle::apply_reset_request(core::held_lock const& held)
{
  if(not host()->parked(held, core::member_id{}) or slot_->refused.load(std::memory_order_acquire))
  {
    return;
  }
  core::owner_scope const owning{*host(), held};
  auto&                   target = host()->member(held, core::member_id{});
  if(not target.reset_pending() or target.in_call())
  {
    return;
  }
  detail::run_retired(*slot_);
  detail::superseding const ending{*host(), held};
  std::ignore = target.apply_reset_request();
}

auto machine_handle::run_goal(
    std::optional<address>                            until,
    std::optional<std::uint64_t>                      budget,
    std::optional<std::uint64_t>                      exact,
    std::optional<std::uint64_t>                      for_ps,
    std::optional<std::uint64_t>                      deadline_ps,
    std::optional<nb::object>                         stop_when,
    std::optional<std::tuple<address, std::uint64_t>> until_return) -> host_future_handle
{
  refuse_both(for_ps, deadline_ps);
  core::run_goal goal{.until = until, .stop_when = predicate_of(std::move(stop_when))};
  if(until_return)
  {
    auto const [ret, sp] = *until_return;
    goal.until_return    = core::frame_return{.ret = ret, .sp = sp};
  }

  if(budget)
  {
    goal.budget = icount{*budget};
  }
  if(exact)
  {
    goal.exact = icount{*exact};
  }
  auto future = [&] {
    auto const held = lock_for_request();
    apply_reset_request(held);
    if(for_ps or deadline_ps)
    {
      auto const now  = host()->member(held, core::member_id{}).virtual_clock().time();
      goal.until_time = for_ps ? later(now.ps, *for_ps) : std::max(vtime{*deadline_ps}, now);
    }
    if(for_ps)
    {
      goal.after = vtime{*for_ps};
    }
    return host()->run(held, core::member_id{}, std::move(goal));
  }();
  return host_future_handle{
      std::make_shared<detail::future_request<core::goal_result>>(
          std::move(future),
          [](core::goal_result const& result) { return nb::cast(record(result.stopped)); },
          cancel_goal(host(), abandoner())),
      slot_};
}

auto machine_handle::call_goal(
    arch::call_frame const&      frame,
    std::optional<std::uint64_t> budget,
    std::optional<nb::object>    prepare,
    bool                         from_thread) -> host_future_handle
{
  auto           ended  = std::make_shared<call_outcome>();
  bool const     masked = not frame.interrupts;
  core::run_goal goal{.finish = [ended, masked](core::machine& target, stop const* stopped) {
    if(not ended->began)
    {
      ended->ipsr = exception_number(target);
    }
    if(masked
       and stopped != nullptr
       and stopped->reason == stop_reason::budget
       and target.in_call())
    {
      for(auto const number : pending_enabled_exceptions(target))
      {
        (target.would_preempt(number) ? ended->pending_exceptions : ended->held_exceptions)
            .push_back(number);
      }
    }
    if(stopped != nullptr and stopped->reason == stop_reason::fault and target.in_call())
    {
      for(auto const& reg : target.regs().list())
      {
        ended->registers.push_back(target.regs().read(reg));
      }
    }
    if(target.in_call())
    {
      ended->bits = target.end_call();
    }
  }};
  if(budget)
  {
    goal.budget = icount{*budget};
  }
  auto future = [&] {
    auto const              held = lock_for_request();
    core::owner_scope const owning{*host(), held};
    auto&                   target = host()->member(held, core::member_id{});
    if(target.in_call())
    {
      throw popcorn::machine_busy("a call is already in progress on this machine");
    }
    host()->give_back_core(held, core::member_id{});
    if(prepare and not prepare->is_none())
    {
      (*prepare)();
    }
    target.check_call(frame);
    auto const begin = [ended, frame](core::machine& ready) {
      ended->ipsr = exception_number(ready);
      ready.begin_call(frame);
      ended->began = true;
    };
    if(from_thread and not target.thread_ready())
    {
      goal.until_thread = true;
      goal.then_thread  = begin;
    }
    else
    {
      begin(target);
    }
    return host()->run(held, core::member_id{}, std::move(goal));
  }();
  auto cancel = cancel_reporting_finish(cancel_goal(host(), abandoner()));
  return host_future_handle{
      std::make_shared<detail::future_request<core::goal_result>>(
          std::move(future),
          [ended](core::goal_result const& result) {
            auto outcome    = *ended;
            outcome.stopped = record(result.stopped);
            return nb::cast(std::move(outcome));
          },
          std::move(cancel)),
      slot_};
}

auto machine_handle::failing_finish_goal(std::uint64_t budget) -> host_future_handle
{
  core::run_goal goal{.budget = icount{budget}, .finish = [](core::machine&, stop const*) {
                        throw popcorn::error("the goal's finish failed");
                      }};
  auto           future = [&] {
    auto const held = lock_for_request();
    return host()->run(held, core::member_id{}, std::move(goal));
  }();
  auto cancel = cancel_reporting_finish(cancel_goal(host(), abandoner()));
  return host_future_handle{
      std::make_shared<detail::future_request<core::goal_result>>(
          std::move(future), [](core::goal_result const&) { return nb::none(); },
          std::move(cancel)),
      slot_};
}

void machine_handle::start(bool realtime)
{
  auto const held = lock_for_request();
  apply_reset_request(held);
  host()->start(held, core::member_id{}, realtime ? std::optional{core::pacing{}} : std::nullopt);
  delivered_->reset();
}

auto machine_handle::halt() -> nb::object
{
  if(host()->abandoned())
  {
    return nb::none();
  }
  return halt_or_park(true);
}

auto machine_handle::park() -> nb::object
{
  return halt_or_park(false);
}

auto machine_handle::halt_or_park(bool refuse_goal) -> nb::object
{
  core::halt_ticket ticket;
  {
    nb::gil_scoped_release const released;
    ticket = host()->request_halt(core::member_id{}, refuse_goal);
  }
  wait_interruptibly(*host(), ticket, abandoner());
  std::optional<core::held_end> ended;
  {
    nb::gil_scoped_release const released;
    ended = host()->finish_halt(core::member_id{}, ticket);
  }
  if(not ended)
  {
    detail::flush_logs(*slot_->logs, detail::log_errors::raise);
    return nb::none();
  }
  flush_logs_unraisable();
  if(not refuse_goal and delivered_->delivered(*ended))
  {
    return nb::none();
  }
  if(auto const* const stopped = std::get_if<stop>(&*ended))
  {
    return nb::cast(record(*stopped));
  }
  return detail::python_exception(std::get<std::exception_ptr>(*ended));
}

void machine_handle::flush_logs_unraisable() const noexcept
{
  try
  {
    detail::flush_logs(*slot_->logs, detail::log_errors::report);
  }
  catch(...)
  {}
}

auto machine_handle::unreported_end() -> nb::object
{
  if(host()->forked())
  {
    return nb::none();
  }
  std::optional<core::held_end> ended;
  {
    nb::gil_scoped_release const released;
    ended = host()->halt(core::member_id{});
  }
  flush_logs_unraisable();
  if(not ended)
  {
    return nb::none();
  }
  return detail::report_of(*ended, *delivered_);
}

void machine_handle::mark_collected() noexcept
{
  collected_->store(true, std::memory_order_release);
}

auto machine_handle::wait(
    std::optional<nb::object>    ready,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps) -> host_future_handle
{
  return waiting_on(
      {.ready = predicate_of(std::move(ready))}, for_ps, deadline_ps, wait_shape::stop);
}

auto machine_handle::wait_predicate(
    native_predicate const&      ready,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps) -> host_future_handle
{
  return waiting_on({.ready = ready.test()}, for_ps, deadline_ps, wait_shape::stop);
}

auto machine_handle::wait_predicate_ended(
    native_predicate const&      ready,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps) -> host_future_handle
{
  return waiting_on({.ready = ready.test()}, for_ps, deadline_ps, wait_shape::ended);
}

auto machine_handle::wait_predicate_timed(native_predicate const& ready, std::uint64_t for_ps)
    -> host_future_handle
{
  return waiting_on({.ready = ready.test()}, for_ps, std::nullopt, wait_shape::timed);
}

auto machine_handle::wait_gated(
    native_predicate const&      gate,
    nb::object                   ready,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps) -> host_future_handle
{
  auto keep = detail::held(std::move(ready));
  return waiting_on({.ready = gated(gate, keep)}, for_ps, deadline_ps, wait_shape::stop, keep);
}

auto machine_handle::run_predicate(
    native_predicate const&      ready,
    std::optional<std::uint64_t> budget,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps) -> host_future_handle
{
  return run_test(ready.test(), budget, for_ps, deadline_ps);
}

auto machine_handle::run_gated(
    native_predicate const&      gate,
    nb::object                   ready,
    std::optional<std::uint64_t> budget,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps) -> host_future_handle
{
  auto keep = detail::held(std::move(ready));
  return run_test(gated(gate, keep), budget, for_ps, deadline_ps, keep);
}

auto machine_handle::run_test(
    std::move_only_function<bool()> test,
    std::optional<std::uint64_t>    budget,
    std::optional<std::uint64_t>    for_ps,
    std::optional<std::uint64_t>    deadline_ps,
    std::shared_ptr<void const>     keep) -> host_future_handle
{
  refuse_both(for_ps, deadline_ps);
  core::run_goal goal{.stop_when = std::move(test)};

  if(budget)
  {
    goal.budget = icount{*budget};
  }
  auto future = [&] {
    auto const held = lock_for_request();
    apply_reset_request(held);
    if(for_ps or deadline_ps)
    {
      auto const now  = host()->member(held, core::member_id{}).virtual_clock().time();
      goal.until_time = for_ps ? later(now.ps, *for_ps) : std::max(vtime{*deadline_ps}, now);
    }
    if(for_ps)
    {
      goal.after = vtime{*for_ps};
    }
    return host()->run(held, core::member_id{}, std::move(goal));
  }();
  return host_future_handle{
      std::make_shared<detail::future_request<core::goal_result>>(
          std::move(future),
          [keep = std::move(keep)](core::goal_result const& result) {
            return nb::cast(record(result.stopped));
          },
          cancel_goal(host(), abandoner())),
      slot_};
}

auto machine_handle::predicate_pc_at(address at) const -> native_predicate
{
  return native_predicate{[engine = &engine(), at] { return engine->regs().pc() == at; }, slot_}
      .described("the core to reach an address");
}

void machine_handle::check_conditions(core::condition_set const& when) const
{
  if(when.members.empty() or when.members.size() > 64)
  {
    throw std::invalid_argument("a wait takes 1 to 64 conditions");
  }
  for(auto const& member : when.members)
  {
    auto const floating = member.encoding == core::condition::kind::floating;
    if(member.size < 1 or member.size > 8 or (floating and member.size != 4 and member.size != 8))
    {
      throw std::invalid_argument("a condition reads 1 to 8 bytes, 4 or 8 for a float");
    }
    if(member.bits < 1 or member.bits > 64 or member.shift + member.bits > 8 * member.size)
    {
      throw std::invalid_argument("a condition's shift and bits must fit the bytes it reads");
    }
    if(not engine().mem().is_plain_memory(member.where, member.size))
    {
      throw std::invalid_argument(
          std::format(
              "a condition reads plain memory, not {:#010x}, a peripheral window or unmapped",
              member.where));
    }
  }
}

auto machine_handle::predicate_condition(core::condition_set when) const -> native_predicate
{
  check_conditions(when);
  return native_predicate{
      [engine = &engine(), when = std::move(when)] {
        auto const tested = [&](auto const& member) {
          return core::condition_holds(member, *engine);
        };
        return when.combine == core::condition_set::mode::all
                 ? std::ranges::all_of(when.members, tested)
                 : std::ranges::any_of(when.members, tested);
      },
      slot_}
      .described("a condition on memory");
}

auto machine_handle::wait_when(
    core::condition_set          when,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps) -> host_future_handle
{
  check_conditions(when);
  return waiting_on({.when = std::move(when)}, for_ps, deadline_ps, wait_shape::fired);
}

auto machine_handle::waiting_on(
    core::waiter_spec            spec,
    std::optional<std::uint64_t> for_ps,
    std::optional<std::uint64_t> deadline_ps,
    wait_shape                   shape,
    std::shared_ptr<void const>  keep) -> host_future_handle
{
  refuse_both(for_ps, deadline_ps);
  if(for_ps)
  {
    spec.after = vtime{*for_ps};
  }
  if(deadline_ps)
  {
    spec.deadline = vtime{*deadline_ps};
  }
  if(host()->abandoned())
  {
    throw core::machine_closed("the host was abandoned");
  }
  detail::raise_kept_log_error(*slot_->logs);
  refuse_inside(*host());
  auto const held = lock_releasing();
  if(not host()->session_open(held, core::member_id{}))
  {
    throw std::runtime_error("wait() needs a free run opened by start()");
  }
  auto       waiting = host()->wait(held, core::member_id{}, std::move(spec));
  auto       future  = waiting.future();
  auto const made    = delivered_->generation();
  return host_future_handle{
      std::make_shared<detail::future_request<stop>>(
          std::move(future),
          [delivered = delivered_, made, shape, waiting,
           keep      = std::move(keep)](stop const& stopped) {
            delivered->returned(made, waiting.ended());
            switch(shape)
            {
              case wait_shape::fired:
                return nb::object{nb::make_tuple(record(stopped), waiting.fired())};
              case wait_shape::ended:
                return nb::object{nb::make_tuple(record(stopped), waiting.ended())};
              case wait_shape::timed:
                return nb::object{nb::make_tuple(
                    record(stopped), waiting.ended(),
                    waiting.deadline().transform([](vtime at) { return at.ps; }))};
              case wait_shape::stop:
                break;
            }
            return nb::cast(record(stopped));
          },
          [waiting] mutable {
            waiting.drop();
            return true;
          },
          [delivered = delivered_, made](std::exception_ptr const& error) {
            delivered->raised(made, error);
          }),
      slot_};
}

auto machine_handle::is_plain_memory(address addr, std::uint8_t size) const -> bool
{
  if(size < 1 or size > 8)
  {
    throw std::invalid_argument("an access of 1 to 8 bytes");
  }
  return engine().mem().is_plain_memory(addr, size);
}

auto machine_handle::busy() const -> bool
{
  if(host()->abandoned())
  {
    return false;
  }
  if(host()->owns_engine())
  {
    return core::detail::host_locks_held == 0;
  }
  auto const held = lock_releasing();
  return host()->busy(held, core::member_id{});
}

auto machine_handle::session_open() const -> bool
{
  if(host()->abandoned())
  {
    return false;
  }
  if(host()->owns_engine() and core::detail::host_locks_held > 0)
  {
    return false;
  }
  auto const held = lock_releasing();
  return host()->session_open(held, core::member_id{});
}

auto machine_handle::paced() const -> bool
{
  if(host()->abandoned())
  {
    return false;
  }
  if(host()->owns_engine() and core::detail::host_locks_held > 0)
  {
    return false;
  }
  auto const held = lock_releasing();
  return host()->paced(held, core::member_id{});
}

void machine_handle::require_boundary_caller() const
{
  detail::raise_kept_log_error(*slot_->logs);
  if(core::detail::on_host_thread or core::detail::host_locks_held > 0)
  {
    throw std::runtime_error("a handler accesses the machine directly");
  }
  if(host()->abandoned())
  {
    throw core::machine_closed("the host was abandoned");
  }
}

void machine_handle::at_boundary(std::move_only_function<void(core::machine&)> body)
{
  if(host()->owns_engine())
  {
    access(body);
    return;
  }
  require_boundary_caller();
  std::optional<core::host_future<vtime>> posted;
  {
    auto const held = lock_releasing();
    if(host()->busy(held, core::member_id{}))
    {
      posted = host()->post(held, core::member_id{}, std::move(body), std::nullopt, false);
    }
  }
  if(not posted)
  {
    access(body);
    return;
  }
  detail::count_interruptible_wait();
  for(;;)
  {
    auto done = false;
    {
      nb::gil_scoped_release const released;
      done = posted->wait_for(std::chrono::milliseconds{50});
    }
    if(done)
    {
      break;
    }
    if(PyErr_CheckSignals() != 0)
    {
      nb::python_error const raised;
      if(auto const held = detail::try_lock_releasing_gil(*host()); held.owns_lock())
      {
        std::ignore = host()->withdraw(held, core::member_id{}, *posted);
      }
      throw raised;
    }
  }
  std::ignore = posted->get();
}

auto machine_handle::submit(nb::object body, std::optional<std::uint64_t> at_ps)
    -> host_future_handle
{
  detail::raise_kept_log_error(*slot_->logs);
  if(core::detail::on_host_thread or core::detail::host_locks_held > 0)
  {
    throw std::runtime_error("a handler accesses the machine directly");
  }
  auto callable = detail::held_bare(std::move(body));
  auto command  = [callable](core::machine&) {
    detail::gil_entry const gil;
    try
    {
      std::ignore = (*callable)();
    }
    catch(nb::python_error const& raised)
    {
      detail::release_frames(raised.value());
      callable->drop();
      throw;
    }
    callable->drop();
  };
  std::optional<vtime> at;
  if(at_ps)
  {
    at = vtime{*at_ps};
  }
  auto future = [&] {
    auto const held = lock_releasing();
    return host()->post(held, core::member_id{}, std::move(command), at);
  }();
  auto withdraw = [host = std::weak_ptr{host()}](core::host_future<vtime> const& future) {
    auto const on = host.lock();
    if(on == nullptr)
    {
      return false;
    }
    auto const held = detail::try_lock_releasing_gil(*on);
    return held.owns_lock() and on->withdraw(held, core::member_id{}, future);
  };
  return host_future_handle{
      std::make_shared<detail::future_request<vtime>>(
          std::move(future), [](vtime const& ran) { return nb::cast(ran.ps); },
          std::move(withdraw)),
      slot_};
}

auto machine_handle::submit_ops(
    std::vector<access_op>       ops,
    std::vector<std::string>     notes,
    std::optional<std::uint64_t> at_ps) -> host_future_handle
{
  detail::raise_kept_log_error(*slot_->logs);
  if(core::detail::on_host_thread or core::detail::host_locks_held > 0)
  {
    throw std::runtime_error("a handler accesses the machine directly");
  }
  if(notes.size() != ops.size())
  {
    throw std::invalid_argument("submit_ops takes one note per op");
  }
  struct outcome
  {
    std::vector<op_value> values;
    std::size_t           failed = 0;
    std::exception_ptr    error;
  };
  auto ran     = std::make_shared<outcome>();
  auto command = [ops = std::move(ops), ran](core::machine& target) mutable {
    for(auto const& [index, op] : std::views::enumerate(ops))
    {
      op_value value;
      try
      {
        value = op.run(target);
      }
      catch(...)
      {
        ran->failed = static_cast<std::size_t>(index);
        ran->error  = std::current_exception();
        return;
      }
      ran->values.push_back(std::move(value));
    }
  };
  std::optional<vtime> at;
  if(at_ps)
  {
    at = vtime{*at_ps};
  }
  auto future = [&] {
    auto const held = lock_releasing();
    return host()->post(held, core::member_id{}, std::move(command), at);
  }();
  auto withdraw = [host = std::weak_ptr{host()}](core::host_future<vtime> const& future) {
    auto const on = host.lock();
    if(on == nullptr)
    {
      return false;
    }
    auto const held = detail::try_lock_releasing_gil(*on);
    return held.owns_lock() and on->withdraw(held, core::member_id{}, future);
  };
  auto kept_notes = notes;
  auto request    = std::make_shared<detail::future_request<vtime>>(
      std::move(future),
      [ran, notes = std::move(notes)](vtime const& time) -> nb::object {
        if(ran->error)
        {
          auto const raised = detail::python_exception(ran->error);
          if(auto const& note = notes[ran->failed]; not note.empty())
          {
            if(auto const noted =
                   nb::steal(PyObject_CallMethod(raised.ptr(), "add_note", "s", note.c_str()));
               not noted.is_valid())
            {
              PyErr_Clear();
            }
          }
          PyErr_SetRaisedException(raised.inc_ref().ptr());
          throw nb::python_error();
        }
        nb::list values;
        for(auto const& value : ran->values)
        {
          values.append(
              std::visit(
                  [](auto const& held) -> nb::object {
                    using kind = std::remove_cvref_t<decltype(held)>;
                    if constexpr(std::same_as<kind, std::monostate>)
                    {
                      return nb::none();
                    }
                    else if constexpr(std::same_as<kind, std::vector<std::byte>>)
                    {
                      return nb::bytes(held.data(), held.size());
                    }
                    else if constexpr(
                        std::same_as<kind, std::move_only_function<nb::object() const>>)
                    {
                      return held();
                    }
                    else
                    {
                      return nb::cast(held);
                    }
                  },
                  value));
        }
        return nb::make_tuple(time.ps, values);
      },
      std::move(withdraw));
  request->value_error([ran, noted = std::move(kept_notes)] {
    if(not ran->error)
    {
      return std::pair<std::exception_ptr, std::string>{};
    }
    return std::pair{ran->error, noted[ran->failed]};
  });
  return host_future_handle{std::move(request), slot_};
}

auto machine_handle::parked(nb::object fn) -> nb::object
{
  return access([&fn](core::machine&) { return fn(); });
}

auto machine_handle::instructions() const -> std::uint64_t
{
  return access([](core::machine& target) { return target.virtual_clock().now().value; });
}

auto machine_handle::executed() const -> std::uint64_t
{
  return access([](core::machine& target) { return target.executed().value; });
}

auto machine_handle::time_ps() const -> std::uint64_t
{
  return access([](core::machine& target) { return target.virtual_clock().time().ps; });
}

auto machine_handle::resets() const -> std::uint64_t
{
  return access([](core::machine& target) { return target.resets(); });
}

auto machine_handle::result_bits(arch::value_kind returns, arch::float_abi abi) const
    -> std::uint64_t
{
  return access(
      [returns, abi](core::machine& target) { return target.returned_value(returns, abi); });
}

auto machine_handle::pc() const -> address
{
  return access([](core::machine& target) { return target.regs().pc(); });
}
}
