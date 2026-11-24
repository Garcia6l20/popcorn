#include <popcorn/core/machine.hpp>

#include "../../../native/src/core/machine_impl.hpp"
#include "../../../native/src/core/page_hooks.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "window_model.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::testing::m33;

constexpr popcorn::address sram_code = 0x2000'0400;
constexpr popcorn::address data      = 0x2000'4000;

struct seen_access
{
  popcorn::address addr{};
  unsigned         size{};
  core::hook_kind  kind{};
  std::int64_t     value{};

  friend auto operator==(seen_access const&, seen_access const&) -> bool = default;
};

struct sink
{
  std::vector<seen_access>        seen{};
  std::vector<int>                order{};
  int                             id = 0;
  std::move_only_function<void()> inside{};

  static void call(
      void*            user,
      popcorn::address addr,
      std::uint8_t     size,
      core::hook_kind  kind,
      std::int64_t     value) noexcept
  {
    auto& self = *static_cast<sink*>(user);
    self.seen.push_back({addr, size, kind, value});
    if(self.inside)
    {
      self.inside();
    }
  }
};

struct rig
{
  std::unique_ptr<core::machine> target;

  rig()
      : target{std::make_unique<core::machine>(
            m33(),
            popcorn::testing::test_arch_factory(),
            core::machine_options{})}
  {
    std::vector<std::byte> code;
    for(auto const byte : {0x08, 0x68, 0x00, 0xbe, 0x08, 0x60, 0x00, 0xbe, 0x08, 0x78, 0x00, 0xbe})
    {
      code.push_back(static_cast<std::byte>(byte));
    }
    REQUIRE(target->mem().write_block(sram_code, code));
  }

  auto refs() -> core::page_hook_refs&
  {
    return core::machine_internals::run(*target).page_hooks;
  }

  auto page() -> std::uint64_t
  {
    return refs().page_bytes();
  }

  void set(std::string_view name, std::uint64_t value)
  {
    auto const registers = target->regs();
    registers.write(*registers.find(name), value);
  }

  auto load(popcorn::address at) -> popcorn::stop_reason
  {
    set("pc", sram_code);
    set("r1", at);
    return target->run_slice({.wall_budget = std::chrono::seconds{5}}).stopped->reason;
  }

  auto byte_load(popcorn::address at) -> popcorn::stop_reason
  {
    set("pc", sram_code + 8);
    set("r1", at);
    return target->run_slice({.wall_budget = std::chrono::seconds{5}}).stopped->reason;
  }

  auto store(popcorn::address at, std::uint64_t value) -> popcorn::stop_reason
  {
    set("pc", sram_code + 4);
    set("r1", at);
    set("r0", value);
    return target->run_slice({.wall_budget = std::chrono::seconds{5}}).stopped->reason;
  }
};

constexpr auto reads  = core::hook_kind::read;
constexpr auto writes = core::hook_kind::write;
constexpr auto both   = core::hook_kind::read | core::hook_kind::write;
}

TEST_CASE("a lease reports the accesses of its kinds that start in its range")
{
  rig  f;
  sink one;
  auto lease = f.refs().acquire(data + 0x10, data + 0x1f, both, &sink::call, &one);
  REQUIRE(lease);
  CHECK(f.load(data + 0x10) == popcorn::stop_reason::user);
  CHECK(f.load(data + 0x1c) == popcorn::stop_reason::user);
  CHECK(f.load(data + 0x20) == popcorn::stop_reason::user);
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(f.store(data + 0x14, 0x55) == popcorn::stop_reason::user);
  CHECK(
      one.seen
      == std::vector<seen_access>{
          {data + 0x10, 4, reads,  0   },
          {data + 0x1c, 4, reads,  0   },
          {data + 0x14, 4, writes, 0x55}
  });
}

TEST_CASE("a lease of one kind ignores the other and a released lease reports nothing")
{
  rig  f;
  sink one;
  auto lease = f.refs().acquire(data, data + 3, writes, &sink::call, &one);
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(one.seen.empty());
  CHECK(f.store(data, 7) == popcorn::stop_reason::user);
  CHECK(one.seen.size() == 1);
  lease.release();
  CHECK_FALSE(lease);
  CHECK(f.store(data, 8) == popcorn::stop_reason::user);
  CHECK(one.seen.size() == 1);
  CHECK(f.refs().engine_hooks(writes) == 0);
}

TEST_CASE("the lead widens a lease downward and defaults to 3 bytes")
{
  rig        f;
  sink       wide;
  sink       exact;
  auto const first = static_cast<popcorn::address>(data + f.page());
  auto       a     = f.refs().acquire(first, first + 3, reads, &sink::call, &wide);
  auto       b     = f.refs().acquire(first + 0x100, first + 0x103, reads, &sink::call, &exact, 0);
  CHECK(f.load(first - 3) == popcorn::stop_reason::user);
  CHECK(f.load(first - 4) == popcorn::stop_reason::user);
  CHECK(f.load(first + 0x100 - 3) == popcorn::stop_reason::user);
  CHECK(
      wide.seen
      == std::vector<seen_access>{
          {first - 3, 4, reads, 0}
  });
  CHECK(exact.seen.empty());
}

TEST_CASE("an access starting inside a lease and running past its end is reported once")
{
  rig  f;
  sink one;
  auto lease = f.refs().acquire(data, data + 1, reads, &sink::call, &one, 0);
  CHECK(f.load(data + 1) == popcorn::stop_reason::user);
  CHECK(
      one.seen
      == std::vector<seen_access>{
          {data + 1, 4, reads, 0}
  });
}

TEST_CASE("leases over one page share one engine hook per kind and report in acquisition order")
{
  rig  f;
  auto order = std::make_shared<std::vector<int>>();
  struct tagged
  {
    std::vector<int>* order;
    int               id;
  };
  tagged     first_tag{order.get(), 1};
  tagged     second_tag{order.get(), 2};
  auto const call = [](void* user, popcorn::address, std::uint8_t, core::hook_kind,
                       std::int64_t) noexcept {
    auto& tag = *static_cast<tagged*>(user);
    tag.order->push_back(tag.id);
  };
  auto b = f.refs().acquire(data, data + 3, reads, call, &second_tag);
  auto a = f.refs().acquire(data, data + 3, reads, call, &first_tag);
  CHECK(f.refs().engine_hooks(reads) == 1);
  CHECK(f.refs().engine_hooks(writes) == 0);
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(*order == std::vector<int>{2, 1});
}

TEST_CASE("consecutive pages share one engine hook and a gap splits it, a release merges back")
{
  rig        f;
  sink       one;
  auto const page = static_cast<popcorn::address>(f.page());
  auto       a    = f.refs().acquire(data, data + page + 3, reads, &sink::call, &one, 0);
  auto       c    = f.refs().acquire(data + 3 * page, data + 4 * page, reads, &sink::call, &one, 0);
  CHECK(f.refs().engine_hooks(reads) == 2);
  auto b = f.refs().acquire(data + 2 * page, data + 2 * page + 3, reads, &sink::call, &one, 0);
  CHECK(f.refs().engine_hooks(reads) == 1);
  b.release();
  CHECK(f.refs().engine_hooks(reads) == 2);
  a.release();
  CHECK(f.refs().engine_hooks(reads) == 1);
  c.release();
  CHECK(f.refs().engine_hooks(reads) == 0);
}

TEST_CASE("the TLB flushes once per acquire or release that moves a page between 0 and 1 leases")
{
  rig        f;
  sink       one;
  auto const page   = static_cast<popcorn::address>(f.page());
  auto const before = f.refs().flushes();
  auto       a      = f.refs().acquire(data, data + 5 * page, both, &sink::call, &one, 0);
  CHECK(f.refs().flushes() == before + 1);
  auto b = f.refs().acquire(data + page, data + 2 * page, reads, &sink::call, &one, 0);
  CHECK(f.refs().flushes() == before + 1);
  b.release();
  CHECK(f.refs().flushes() == before + 1);
  auto c = f.refs().acquire(data + 6 * page, data + 6 * page + 3, reads, &sink::call, &one, 0);
  CHECK(f.refs().flushes() == before + 2);
  c.release();
  CHECK(f.refs().flushes() == before + 3);
  a.release();
  CHECK(f.refs().flushes() == before + 4);
}

TEST_CASE("a callback that releases its own lease leaves the hooks until it returns")
{
  rig  f;
  sink one;
  int  hooks_inside = -1;
  auto lease        = f.refs().acquire(data, data + 3, reads, &sink::call, &one);
  one.inside        = [&] {
    lease.release();
    hooks_inside = static_cast<int>(f.refs().engine_hooks(reads));
  };
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(hooks_inside == 1);
  CHECK(f.refs().engine_hooks(reads) == 0);
  CHECK(f.refs().leases() == 0);
  CHECK(one.seen.size() == 1);
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(one.seen.size() == 1);
}

TEST_CASE("a lease released by another callback of the same access is not called")
{
  rig  f;
  sink first;
  sink second;
  auto a       = f.refs().acquire(data, data + 3, reads, &sink::call, &first);
  auto b       = f.refs().acquire(data, data + 3, reads, &sink::call, &second);
  first.inside = [&] { b.release(); };
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(first.seen.size() == 1);
  CHECK(second.seen.empty());
}

TEST_CASE("a lease acquired by a callback reports from the next access and not a second time")
{
  rig              f;
  sink             first;
  sink             added;
  core::page_lease extra;
  auto const       page  = static_cast<popcorn::address>(f.page());
  auto             lease = f.refs().acquire(data, data + 3, reads, &sink::call, &first, 0);
  bool             done  = false;
  first.inside           = [&] {
    if(done)
    {
      return;
    }
    done  = true;
    extra = f.refs().acquire(data + page, data + page + 3, reads, &sink::call, &added, 0);
  };
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(first.seen.size() == 1);
  CHECK(added.seen.empty());
  CHECK(f.load(data + page) == popcorn::stop_reason::user);
  CHECK(added.seen.size() == 1);
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(first.seen.size() == 2);
}

TEST_CASE("a hook the engine reaches in the same pass of a load does not report it twice")
{
  rig              f;
  sink             first;
  core::page_lease extra;
  sink             added;
  auto const       page  = static_cast<popcorn::address>(f.page());
  auto             lease = f.refs().acquire(data, data + 3, reads, &sink::call, &first, 0);
  bool             done  = false;
  first.inside           = [&] {
    if(done)
    {
      return;
    }
    done  = true;
    extra = f.refs().acquire(data + 4, data + page - 1, reads, &sink::call, &added, 0);
    extra.release();
    extra = f.refs().acquire(data - page, data - 1, reads, &sink::call, &added, 0);
  };
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(first.seen.size() == 1);
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(first.seen.size() == 2);
}

TEST_CASE("a watch reports an access that overlaps its bytes and not one that ends below them")
{
  rig                           f;
  std::vector<popcorn::address> hits;
  auto const                    watch =
      f.target->add_watch(data + 0x10, 4, core::watch_kind::read, [&](core::watch_hit const& hit) {
        hits.push_back(hit.addr);
        return core::watch_action::resume;
      });
  CHECK(f.byte_load(data + 0xe) == popcorn::stop_reason::user);
  CHECK(hits.empty());
  CHECK(f.load(data + 0xe) == popcorn::stop_reason::user);
  CHECK(f.byte_load(data + 0x10) == popcorn::stop_reason::user);
  CHECK(hits == std::vector<popcorn::address>{data + 0xe, data + 0x10});
}

TEST_CASE("a machine destroyed with live leases of every user leaves nothing behind")
{
  auto       f = std::make_unique<rig>();
  sink       watched;
  auto const watch =
      f->target->add_watch(data, 4, core::watch_kind::access, [](core::watch_hit const&) {
        return core::watch_action::resume;
      });
  std::vector<core::trace_record> records;
  auto const                      traced = f->target->add_trace_sink(
      {
          core::trace_kind::mem
  },
      [&](std::span<core::trace_record const> batch) {
        records.insert(records.end(), batch.begin(), batch.end());
      },
      {{.name = "code", .start = sram_code, .size = 0x20}});
  auto lease = f->refs().acquire(data, data + 3, both, &sink::call, &watched);
  CHECK(f->refs().leases() >= 3);
  CHECK(f->load(data) == popcorn::stop_reason::user);
  lease.release();
  f.reset();
}

namespace
{
auto read_text(std::filesystem::path const& path) -> std::string
{
  std::ifstream      in{path};
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}
}

TEST_CASE("no engine memory hook over a host buffer is added outside the page hook helper")
{
  auto const* const root = std::getenv("POPCORN_NATIVE_SRC");
  REQUIRE(root != nullptr);
  std::vector<std::string> found;
  for(auto const& entry : std::filesystem::recursive_directory_iterator{root})
  {
    auto const extension = entry.path().extension();
    if(not entry.is_regular_file() or (extension != ".cpp" and extension != ".hpp"))
    {
      continue;
    }
    auto const name = std::filesystem::relative(entry.path(), root).generic_string();
    if(name == "core/page_hooks.cpp" or name == "core/engine.cpp")
    {
      continue;
    }
    auto const text = read_text(entry.path());
    for(std::string_view const call : {"add_engine_hook<", "uc_hook_add("})
    {
      for(std::size_t at = 0; (at = text.find(call, at)) != std::string::npos; ++at)
      {
        auto const statement = text.substr(at, text.find(';', at) - at);
        if(statement.contains("UC_HOOK_MEM_READ")
           or statement.contains("UC_HOOK_MEM_WRITE")
           or statement.contains("UC_HOOK_MEM_VALID"))
        {
          found.push_back(name);
        }
      }
    }
  }
  CHECK(found.empty());
}

TEST_CASE("ten leases over one page report in acquisition order, one lease at a time too")
{
  rig f;
  struct tagged
  {
    std::vector<int>* order;
    int               id;
  };
  std::vector<int>    order;
  std::vector<tagged> tags;
  for(int id = 0; id < 10; ++id)
  {
    tags.push_back({&order, id});
  }
  auto const call = [](void* user, popcorn::address, std::uint8_t, core::hook_kind,
                       std::int64_t) noexcept {
    auto& tag = *static_cast<tagged*>(user);
    tag.order->push_back(tag.id);
  };
  std::vector<core::page_lease> leases;
  leases.push_back(f.refs().acquire(data, data + 3, reads, call, &tags[0], 0));
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(order == std::vector<int>{0});
  for(int id = 9; id >= 1; --id)
  {
    leases.push_back(
        f.refs().acquire(data, data + 3, reads, call, &tags[static_cast<std::size_t>(id)], 0));
  }
  order.clear();
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(order == std::vector<int>{0, 9, 8, 7, 6, 5, 4, 3, 2, 1});
  for(std::size_t at = 1; at < leases.size(); ++at)
  {
    leases[at].release();
  }
  order.clear();
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(order == std::vector<int>{0});
}

TEST_CASE("a dispatch over more leases than the inline candidates collects them without allocating")
{
  rig f;
  struct tagged
  {
    std::vector<int>*               order;
    int                             id;
    std::move_only_function<void()> inside{};
  };
  std::vector<int>                     order;
  std::vector<std::unique_ptr<tagged>> tags;
  for(int id = 0; id < 14; ++id)
  {
    tags.push_back(std::make_unique<tagged>(&order, id));
  }
  auto const call = [](void* user, popcorn::address, std::uint8_t, core::hook_kind,
                       std::int64_t) noexcept {
    auto& tag = *static_cast<tagged*>(user);
    tag.order->push_back(tag.id);
    if(tag.inside)
    {
      tag.inside();
    }
  };
  std::vector<core::page_lease> leases;
  for(std::size_t id = 0; id < 12; ++id)
  {
    leases.push_back(f.refs().acquire(data, data + 3, reads, call, tags[id].get(), 0));
    if(leases.size() > 8)
    {
      CHECK(f.refs().candidate_capacity() >= leases.size());
    }
  }
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(order.size() == 12);
  CHECK(f.refs().candidate_capacity() >= 12);
  bool added      = false;
  tags[3]->inside = [&] {
    if(std::exchange(added, true))
    {
      return;
    }
    leases.push_back(f.refs().acquire(data, data + 3, reads, call, tags[12].get(), 0));
    leases.push_back(f.refs().acquire(data, data + 3, reads, call, tags[13].get(), 0));
  };
  order.clear();
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(order == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11});
  CHECK(f.refs().candidate_capacity() >= 14);
  order.clear();
  CHECK(f.load(data) == popcorn::stop_reason::user);
  CHECK(order.size() == 14);
  CHECK(f.refs().candidate_capacity() >= 14);
}

TEST_CASE("a sink does not report a load that starts in the 3 bytes below its region twice")
{
  using core::window_mode;
  popcorn::testing::window_gater* gater = nullptr;
  core::machine_options           options;
  options.models.emplace(
      "TESTDEV", popcorn::testing::gating(
                     {
                         {.name = "A", .start = 0x5fff'0000, .size = 0x1'0000},
                         {.name = "B", .start = 0x6000'0000, .size = 0x1'0000}
  },
                     &gater));
  core::machine target{m33(), popcorn::testing::test_arch_factory(), std::move(options)};
  for(auto* const window : gater->windows)
  {
    window->set_state({.mode = window_mode::open});
  }
  std::size_t at_edge = 0;
  auto const  traced  = target.add_trace_sink(
      {
          core::trace_kind::mem
  },
      [&](std::span<core::trace_record const> batch) {
        at_edge += static_cast<std::size_t>(std::ranges::count_if(
            batch, [](auto const& record) { return record.payload[1] == 0x5fff'fffe; }));
      },
      {{.name = "code", .start = sram_code, .size = 0x20}});
  REQUIRE(target.mem().write_block(
      sram_code,
      std::vector<std::byte>{std::byte{0x08}, std::byte{0x78}, std::byte{0x00}, std::byte{0xbe}}));
  auto const registers = target.regs();
  registers.write(*registers.find("pc"), sram_code);
  registers.write(*registers.find("r1"), 0x5fff'fffe);
  CHECK(
      target.run_slice({.wall_budget = std::chrono::seconds{5}}).stopped->reason
      == popcorn::stop_reason::user);
  CHECK(at_edge == 1);
}
