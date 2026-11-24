#include "page_hooks.hpp"

#include "engine.hpp"

#include <algorithm>
#include <ranges>
#include <span>

namespace popcorn::core
{
namespace
{
struct page_run
{
  std::uint64_t first{};
  std::uint64_t last{};
};

auto runs_of(std::map<std::uint64_t, std::uint32_t> const& counts) -> std::vector<page_run>
{
  std::vector<page_run> runs;
  for(auto const& [page, count] : counts)
  {
    if(not runs.empty() and runs.back().last + 1 == page)
    {
      runs.back().last = page;
    }
    else
    {
      runs.push_back({.first = page, .last = page});
    }
  }
  return runs;
}
}

void page_lease::release() noexcept
{
  if(auto* const refs = std::exchange(refs_, nullptr))
  {
    refs->release_id(id_);
  }
}

page_hook_refs::~page_hook_refs()
{
  contract_assert(records_.empty());
  if(engine_ == nullptr)
  {
    return;
  }
  for(auto& hooks : hooks_)
  {
    for(auto const& [first, hook] : hooks)
    {
      uc_hook_del(engine_, hook->id);
    }
  }
}

void page_hook_refs::attach(uc_struct* engine, void* run, page_enter enter, page_enter leave)
{
  std::uint32_t page = 0;
  check(uc_ctl_get_page_size(engine, &page), "reading the engine page size");
  engine_     = engine;
  run_        = run;
  enter_      = enter;
  leave_      = leave;
  page_bytes_ = page;
}

auto page_hook_refs::acquire(
    address       first,
    address       last,
    hook_kind     kinds,
    page_callback fn,
    void*         user,
    std::uint8_t  lead) -> page_lease
{
  contract_assert(engine_ != nullptr and first <= last);
  if(records_.size() >= inline_candidates)
  {
    spill_.reserve(records_.size() + 1);
  }
  auto const low = first >= lead ? first - lead : address{0};
  auto const id  = ++next_id_;
  auto const entry =
      record{.id = id, .low = low, .last = last, .kinds = kinds, .fn = fn, .user = user};
  auto const drop_unheld_pages = [&] {
    for(auto const index : {std::size_t{0}, std::size_t{1}})
    {
      if(not has_kind(kinds, index == 0 ? hook_kind::read : hook_kind::write))
      {
        continue;
      }
      for(auto page = low / page_bytes_; page <= last / page_bytes_; ++page)
      {
        if(auto const held = counts_[index].find(page);
           held != counts_[index].end() and held->second == 0)
        {
          counts_[index].erase(held);
        }
      }
    }
  };
  record* held = nullptr;
  try
  {
    for(auto const index : {std::size_t{0}, std::size_t{1}})
    {
      if(has_kind(kinds, index == 0 ? hook_kind::read : hook_kind::write))
      {
        by_low_[index].reserve(by_low_[index].size() + 1);
        for(auto page = low / page_bytes_; page <= last / page_bytes_; ++page)
        {
          counts_[index].try_emplace(page, 0);
        }
      }
    }
    deferred_.reserve(records_.size() + 1);
    held = &records_.emplace(id, entry).first->second;
  }
  catch(...)
  {
    drop_unheld_pages();
    throw;
  }
  auto const previous_reach = reach_;
  for(auto const index : {std::size_t{0}, std::size_t{1}})
  {
    if(has_kind(kinds, index == 0 ? hook_kind::read : hook_kind::write))
    {
      auto& spans = by_low_[index];
      spans.insert(
          std::ranges::upper_bound(spans, low, {}, &span_entry::low),
          span_entry{.low = low, .last = last, .held = held});
    }
  }
  reach_ = std::max<std::uint64_t>(reach_, last - low);
  std::array<bool, kinds_count>   crossed{};
  std::array<change, kinds_count> changes;
  count_pages(entry, 1, crossed);
  try
  {
    for(auto const index : {std::size_t{0}, std::size_t{1}})
    {
      if(crossed[index])
      {
        changes[index] = prepare(index);
      }
    }
  }
  catch(...)
  {
    for(auto& made : changes)
    {
      discard(made);
    }
    std::array<bool, kinds_count> undone{};
    count_pages(entry, -1, undone);
    for(auto& hooks : by_low_)
    {
      std::erase_if(hooks, [id](auto const& held) { return held.held->id == id; });
    }
    records_.erase(id);
    reach_ = previous_reach;
    throw;
  }
  for(auto const index : {std::size_t{0}, std::size_t{1}})
  {
    commit(index, changes[index]);
    if(has_kind(kinds, index == 0 ? hook_kind::read : hook_kind::write))
    {
      refresh_single(index);
    }
  }
  if(crossed[0] or crossed[1])
  {
    flush();
  }
  page_lease lease;
  lease.refs_ = this;
  lease.id_   = id;
  return lease;
}

auto page_hook_refs::engine_hooks(hook_kind kind) const noexcept -> std::size_t
{
  return hooks_[index_of(kind)].size();
}

auto page_hook_refs::hook_of(page_lease const& lease) const noexcept -> std::uint64_t
{
  auto const held = records_.find(lease.id_);
  if(held == records_.end())
  {
    return 0;
  }
  auto const page  = held->second.low / page_bytes_;
  auto const after = hooks_[0].upper_bound(page);
  if(after == hooks_[0].begin())
  {
    return 0;
  }
  auto const& hook = *std::prev(after)->second;
  return hook.last_page >= page ? hook.serial : 0;
}

void page_hook_refs::count_pages(
    record const&                  entry,
    int                            delta,
    std::array<bool, kinds_count>& crossed)
{
  for(auto const index : {std::size_t{0}, std::size_t{1}})
  {
    if(not has_kind(entry.kinds, index == 0 ? hook_kind::read : hook_kind::write))
    {
      continue;
    }
    auto& counts = counts_[index];
    for(auto page = entry.low / page_bytes_; page <= entry.last / page_bytes_; ++page)
    {
      if(delta > 0)
      {
        if(++counts[page] == 1)
        {
          crossed[index] = true;
        }
        continue;
      }
      auto const held = counts.find(page);
      if(held != counts.end() and --held->second == 0)
      {
        counts.erase(held);
        crossed[index] = true;
      }
    }
  }
}

auto page_hook_refs::prepare(std::size_t index) -> change
{
  skip_.armed        = false;
  auto const desired = runs_of(counts_[index]);
  change     made;
  auto const type = index == 0 ? UC_HOOK_MEM_READ : UC_HOOK_MEM_WRITE;
  try
  {
    for(auto const& run : desired)
    {
      auto const held = hooks_[index].find(run.first);
      if(held != hooks_[index].end() and held->second->last_page == run.last)
      {
        continue;
      }
      auto hook = std::make_unique<engine_hook>(engine_hook{
          .refs       = this,
          .index      = index,
          .serial     = ++hook_serial_,
          .id         = 0,
          .first_page = run.first,
          .last_page  = run.last});
      check(
          uc_hook_add(
              engine_, &hook->id, type, reinterpret_cast<void*>(&on_engine_access), hook.get(),
              run.first * page_bytes_, (run.last + 1) * page_bytes_ - 1),
          "adding a memory hook");
      try
      {
        made.fresh.emplace(run.first, std::move(hook));
      }
      catch(...)
      {
        uc_hook_del(engine_, hook->id);
        throw;
      }
    }
  }
  catch(...)
  {
    discard(made);
    throw;
  }
  for(auto const& [first, hook] : hooks_[index])
  {
    auto const wanted = std::ranges::binary_search(desired, first, {}, &page_run::first);
    auto const same =
        wanted
        and std::ranges::lower_bound(desired, first, {}, &page_run::first)->last == hook->last_page;
    if(not same)
    {
      made.stale.push_back(first);
    }
  }
  return made;
}

void page_hook_refs::commit(std::size_t index, change& made) noexcept
{
  for(auto const first : made.stale)
  {
    auto const held = hooks_[index].find(first);
    uc_hook_del(engine_, held->second->id);
    hooks_[index].erase(held);
  }
  hooks_[index].merge(made.fresh);
  made = {};
}

void page_hook_refs::discard(change& made) noexcept
{
  for(auto const& [first, hook] : made.fresh)
  {
    uc_hook_del(engine_, hook->id);
  }
  made = {};
}

void page_hook_refs::flush() noexcept
{
  ++flushes_;
  std::ignore = uc_ctl_flush_tlb(engine_);
}

void page_hook_refs::release_id(std::uint64_t id) noexcept
{
  auto const held = records_.find(id);
  if(held == records_.end())
  {
    return;
  }
  if(dispatching_ != 0)
  {
    held->second.live = false;
    deferred_.push_back(id);
    return;
  }
  unrecord(id);
}

void page_hook_refs::unrecord(std::uint64_t id) noexcept
{
  auto const held = records_.find(id);
  auto const gone = held->second;
  for(auto& hooks : by_low_)
  {
    std::erase_if(hooks, [id](auto const& at) { return at.held->id == id; });
  }
  records_.erase(held);
  reach_ = 0;
  for(auto const& [key, other] : records_)
  {
    reach_ = std::max<std::uint64_t>(reach_, other.last - other.low);
  }
  std::array<bool, kinds_count> crossed{};
  count_pages(gone, -1, crossed);
  for(auto const index : {std::size_t{0}, std::size_t{1}})
  {
    if(not crossed[index])
    {
      continue;
    }
    try
    {
      auto made = prepare(index);
      commit(index, made);
    }
    catch(...)
    {}
  }
  for(auto const index : {std::size_t{0}, std::size_t{1}})
  {
    if(has_kind(gone.kinds, index == 0 ? hook_kind::read : hook_kind::write))
    {
      refresh_single(index);
    }
  }
  if(crossed[0] or crossed[1])
  {
    flush();
  }
}

void page_hook_refs::apply_deferred() noexcept
{
  while(not deferred_.empty())
  {
    auto const id = deferred_.back();
    deferred_.pop_back();
    unrecord(id);
  }
}

void page_hook_refs::on_engine_access(
    uc_struct*,
    uc_mem_type   type,
    std::uint64_t addr,
    int           size,
    std::int64_t  value,
    void*         user) noexcept
{
  auto& hook = *static_cast<engine_hook*>(user);
  auto* refs = hook.refs;
  refs->enter_(refs->run_);
  refs->dispatch(hook, type, addr, size, value);
  refs->leave_(refs->run_);
}

void page_hook_refs::refresh_single(std::size_t index) noexcept
{
  for(auto& [first, hook] : hooks_[index])
  {
    hook->only     = nullptr;
    hook->covering = 0;
  }
  for(auto const& span : by_low_[index])
  {
    auto const page  = span.low / page_bytes_;
    auto const after = hooks_[index].upper_bound(page);
    if(after == hooks_[index].begin())
    {
      continue;
    }
    auto& hook = *std::prev(after)->second;
    if(hook.last_page < page)
    {
      continue;
    }
    hook.only = ++hook.covering == 1 ? span.held : nullptr;
  }
}

void page_hook_refs::dispatch(
    engine_hook const& hook,
    uc_mem_type        type,
    std::uint64_t      addr,
    int                size,
    std::int64_t       value) noexcept
{
  auto const kind   = type == UC_MEM_WRITE ? hook_kind::write : hook_kind::read;
  auto const index  = index_of(kind);
  auto const serial = hook.serial;
  if(skip_.armed)
  {
    skip_.armed = false;
    if(serial > skip_.serial and skip_.addr == addr and skip_.size == size and skip_.index == index)
    {
      return;
    }
  }
  auto const entered = hook_serial_;
  auto const call    = [&](record* entry) {
    if(entry->live)
    {
      auto const  fn   = entry->fn;
      auto* const user = entry->user;
      fn(user, static_cast<address>(addr), static_cast<std::uint8_t>(size), kind,
         kind == hook_kind::write ? value : 0);
    }
  };
  if(auto* const only = hook.only) [[likely]]
  {
    if(addr < only->low or addr > only->last or not only->live)
    {
      return;
    }
    ++dispatching_;
    call(only);
  }
  else
  {
    std::array<record*, inline_candidates> inline_ids;
    auto                                   spill = std::move(spill_);
    spill.clear();
    std::size_t count = 0;
    auto const  from  = addr >= reach_ ? addr - reach_ : 0;
    auto const& held  = by_low_[index];
    contract_assert(records_.size() <= inline_candidates or spill.capacity() >= records_.size());
    for(auto at = std::ranges::lower_bound(held, static_cast<address>(from), {}, &span_entry::low);
        at != held.end() and at->low <= addr; ++at)
    {
      if(at->last >= addr and at->held->live)
      {
        if(count < inline_ids.size())
        {
          inline_ids[count] = at->held;
        }
        else
        {
          if(count == inline_ids.size())
          {
            spill.assign(inline_ids.begin(), inline_ids.end());
          }
          spill.push_back(at->held);
        }
        ++count;
      }
    }
    std::span<record*> picked =
        count > inline_ids.size() ? std::span{spill} : std::span{inline_ids.data(), count};
    if(picked.size() > 1)
    {
      std::ranges::sort(picked, {}, &record::id);
    }
    ++dispatching_;
    for(auto* const entry : picked)
    {
      call(entry);
    }
    if(spill.capacity() >= spill_.capacity())
    {
      spill_ = std::move(spill);
    }
  }
  if(--dispatching_ == 0)
  {
    apply_deferred();
  }
  if(hook_serial_ != entered)
  {
    skip_ = {.addr = addr, .size = size, .index = index, .serial = entered, .armed = true};
  }
}
}
