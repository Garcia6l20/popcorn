#include "../../../native/src/core/machine_impl.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/services.hpp>
#include <popcorn/periph/firewall.hpp>
#include <popcorn/periph/model.hpp>

#include "../fake_services.hpp"
#include "../support/inert_model.hpp"
#include "../support/it_block.hpp"
#include "../support/machine_fixture.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
using periph::bus_verdict;
using popcorn::address;
using popcorn::bus_attrs;
using popcorn::initiator;
using popcorn::arch::memory_op;
using popcorn::testing::m33;
using fixture = popcorn::testing::machine_fixture<>;

constexpr address   sram       = 0x2000'0000;
constexpr address   extent     = 0x400;
constexpr bus_attrs dma        = {.by = initiator::dma};
constexpr address   sram_last  = 0x200b'ffff;
constexpr address   flash      = 0x0800'0000;
constexpr address   flash_last = 0x081f'ffff;

class counting_firewall final : public popcorn::testing::inert_model, public periph::bus_firewall
{
public:
  counting_firewall(periph::model_context& ctx, bool filtering)
      : services{ctx.services}, filtering{filtering}
  {
    ctx.install_firewall(*this);
  }

  auto check_peripheral(std::size_t, bus_attrs, memory_op) -> bus_verdict override
  {
    return bus_verdict::allow;
  }
  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return filtering;
  }
  [[nodiscard]] auto memory_page(address, std::uint32_t, address, bus_attrs, memory_op)
      -> periph::page_verdict override
  {
    return {.filter_data = filter_pages};
  }
  auto check_memory(address at, std::uint8_t size, bus_attrs, memory_op) -> bus_verdict override
  {
    ++checks;
    if(on_check)
    {
      on_check(at);
    }
    auto const hit = at <= refused_last and at + size - 1u >= refused_first;
    if(hit and throws)
    {
      throw popcorn::model_error{"FIREWALL", "", 0};
    }
    return hit ? refused : verdict;
  }
  auto allowed_extent(address at, std::uint8_t size, bus_attrs, memory_op)
      -> periph::memory_extent override
  {
    if(access_only)
    {
      return {.first = at, .last = at + size - 1u};
    }
    if(broken_shift != 0)
    {
      return {.first = at + broken_shift, .last = at + broken_shift + extent - 1u};
    }
    auto first = at & ~(extent - 1u);
    auto last  = first + extent - 1u;
    if(refused_first <= refused_last and at < refused_first)
    {
      last = std::min(last, refused_first - 1u);
    }
    if(refused_first <= refused_last and at > refused_last)
    {
      first = std::max(first, refused_last + 1u);
    }
    return {.first = first, .last = last};
  }

  core::machine_services&                services;
  bool                                   filtering{};
  std::size_t                            checks{};
  bus_verdict                            verdict = bus_verdict::allow;
  bool                                   access_only{};
  address                                broken_shift{};
  address                                refused_first = 1;
  address                                refused_last  = 0;
  bus_verdict                            refused       = bus_verdict::allow;
  bool                                   throws{};
  std::move_only_function<void(address)> on_check{};
  bool                                   filter_pages{};
};

struct rig
{
  std::shared_ptr<counting_firewall> firewall{};
  std::unique_ptr<fixture>           f{};
};

auto booted(bool filtering) -> rig
{
  rig                   out;
  core::machine_options options;
  options.models.emplace(
      "UNMODELLED",
      [&out, filtering](periph::model_context& ctx, popcorn::peripheral_desc const&)
          -> std::shared_ptr<periph::model> {
        out.firewall = std::make_shared<counting_firewall>(ctx, filtering);
        return out.firewall;
      });
  out.f = std::make_unique<fixture>(m33(), "intercepts", std::move(options));
  return out;
}

auto services(rig const& r) -> core::machine_services&
{
  return r.firewall->services;
}

void read_through(rig const& r, address at, core::memory_grant& grant)
{
  REQUIRE(services(r).read(at, 4, dma, grant).has_value());
}
}

TEST_CASE("an access inside a grant skips the firewall, one outside it asks again")
{
  auto const         r = booted(true);
  core::memory_grant grant;
  read_through(r, sram + 0x10, grant);
  CHECK(r.firewall->checks == 1);
  CHECK(grant.first == sram);
  CHECK(grant.last == sram + extent - 1u);
  read_through(r, sram + extent - 4u, grant);
  REQUIRE(services(r).write(sram + 0x20, 4, 0x1234'5678, dma, grant).has_value());
  CHECK(r.firewall->checks == 1);
  read_through(r, sram + extent, grant);
  CHECK(r.firewall->checks == 2);
  CHECK(grant.first == sram + extent);
}

TEST_CASE("a granted access outside every region clears the grant and answers as the plain access")
{
  auto const r = booted(true);
  for(address const at : {address{0x4001'0000}, address{0x4002'0000}, address{0x6000'0000}})
  {
    CAPTURE(at);
    core::memory_grant grant{.generation = 7, .first = sram, .last = sram_last};
    auto const         granted = services(r).read(at, 4, dma, grant);
    CHECK(grant.generation == 0);
    CHECK(granted == services(r).read(at, 4, dma));
    grant              = {.generation = 7, .first = sram, .last = sram_last};
    auto const written = services(r).write(at, 4, 0, dma, grant);
    CHECK(grant.generation == 0);
    CHECK(written.has_value() == (at != 0x6000'0000));
  }
}

TEST_CASE("a grant shorter than the access does not hold it")
{
  auto const         r = booted(true);
  core::memory_grant grant;
  r.firewall->access_only = true;
  REQUIRE(services(r).read(sram + 0x10, 1, dma, grant).has_value());
  REQUIRE(grant.first == grant.last);
  read_through(r, sram + 0x10, grant);
  CHECK(r.firewall->checks == 2);
  CHECK(grant.last == sram + 0x13);
}

TEST_CASE("memory_policy_changed, a reset and a restore each make the next access ask again")
{
  auto const         r     = booted(true);
  auto const         saved = r.f->target->snapshot();
  core::memory_grant grant;
  read_through(r, sram, grant);
  REQUIRE(r.firewall->checks == 1);

  SUBCASE("memory_policy_changed")
  {
    services(r).memory_policy_changed();
  }
  SUBCASE("a reset")
  {
    r.f->target->reset();
  }
  SUBCASE("a restore")
  {
    r.f->target->restore(saved);
  }
  r.firewall->verdict = bus_verdict::read_zero_write_ignore;
  REQUIRE(r.f->target->mem().write(sram, 4, 0x5ec0'0001));
  auto const value = services(r).read(sram, 4, dma, grant);
  REQUIRE(value.has_value());
  CHECK(*value == 0u);
  CHECK(r.firewall->checks == 2);
  CHECK(grant.generation == 0);
}

TEST_CASE("without a filtering firewall a grant spans the region of the access")
{
  auto const         r = booted(false);
  core::memory_grant grant;
  auto&              bus = services(r);
  REQUIRE(bus.read(sram + 0x100, 4, dma, grant).has_value());
  CHECK(grant.generation != 0);
  CHECK(grant.first == sram);
  CHECK(grant.last == sram_last);
  REQUIRE(bus.read(flash + 0x100, 4, dma, grant).has_value());
  CHECK(grant.first == flash);
  CHECK(grant.last == flash_last);
  CHECK(r.firewall->checks == 0);
}

TEST_CASE("the base granted overloads clear the grant and take the plain access")
{
  popcorn::testing::fake_services services;
  core::memory_grant              grant{.generation = 7, .first = sram, .last = sram_last};
  REQUIRE(services.write(sram, 4, 0x1234'5678, dma, grant).has_value());
  CHECK(grant.generation == 0);
  grant = {.generation = 7, .first = sram, .last = sram_last};
  CHECK(services.read(sram, 4, dma, grant) == 0x1234'5678u);
  CHECK(grant.generation == 0);
  CHECK(services.last_by == initiator::dma);
}

TEST_CASE(
    "a filtered block write drops translated code once per run the firewall allowed and keeps "
    "the bytes it refused")
{
  auto const r       = booted(true);
  auto&      bus     = services(r);
  auto const counted = [&r] { return core::machine_internals::counters(*r.f->target); };
  std::vector<std::byte> const old(32, std::byte{0xee});
  std::vector<std::byte>       in(32);
  for(std::size_t i = 0; i < in.size(); ++i)
  {
    in[i] = static_cast<std::byte>(i + 1);
  }
  auto const bytes = [&bus] {
    std::vector<std::byte> out(32);
    REQUIRE(bus.read_block(sram + 0x200, out, dma).has_value());
    return out;
  };
  auto const span_of = [](std::vector<std::byte> const& from, std::size_t first, std::size_t last) {
    return std::vector<std::byte>(from.begin() + first, from.begin() + last);
  };

  SUBCASE("every word allowed")
  {
    auto const before = counted();
    REQUIRE(bus.write_block(sram + 0x200, in, dma).has_value());
    CHECK(counted().removes_direct - before.removes_direct == 1);
    CHECK(counted().remove_calls_direct - before.remove_calls_direct == 1);
    CHECK(bytes() == in);
  }
  SUBCASE("two words read as zero and ignore writes")
  {
    REQUIRE(bus.write_block(sram + 0x200, old, dma).has_value());
    r.firewall->refused_first = sram + 0x20c;
    r.firewall->refused_last  = sram + 0x213;
    r.firewall->refused       = bus_verdict::read_zero_write_ignore;
    services(r).memory_policy_changed();
    auto const before = counted();
    REQUIRE(bus.write_block(sram + 0x200, in, dma).has_value());
    CHECK(counted().removes_direct - before.removes_direct == 2);
    CHECK(counted().remove_calls_direct - before.remove_calls_direct == 2);
    r.firewall->refused = bus_verdict::allow;
    auto const now      = bytes();
    CHECK(span_of(now, 0, 12) == span_of(in, 0, 12));
    CHECK(span_of(now, 12, 20) == span_of(old, 12, 20));
    CHECK(span_of(now, 20, 32) == span_of(in, 20, 32));
  }
  SUBCASE("a bus error stops the block after the words before it")
  {
    REQUIRE(bus.write_block(sram + 0x200, old, dma).has_value());
    r.firewall->refused_first = sram + 0x214;
    r.firewall->refused_last  = sram + 0x217;
    r.firewall->refused       = bus_verdict::bus_error;
    services(r).memory_policy_changed();
    auto const before = counted();
    auto const done   = bus.write_block(sram + 0x200, in, dma);
    REQUIRE_FALSE(done.has_value());
    CHECK(done.error().at == sram + 0x214);
    CHECK(done.error().error == popcorn::bus_error::denied);
    CHECK(counted().removes_direct - before.removes_direct == 1);
    CHECK(counted().remove_calls_direct - before.remove_calls_direct == 1);
    r.firewall->refused = bus_verdict::allow;
    auto const now      = bytes();
    CHECK(span_of(now, 0, 20) == span_of(in, 0, 20));
    CHECK(span_of(now, 20, 32) == span_of(old, 20, 32));
  }
  SUBCASE("a firewall that throws drops the code of the words written before it")
  {
    r.firewall->refused_first = sram + 0x208;
    r.firewall->refused_last  = sram + 0x20b;
    r.firewall->throws        = true;
    services(r).memory_policy_changed();
    auto const before = counted();
    CHECK_THROWS_AS(
        static_cast<void>(bus.write_block(sram + 0x200, in, dma)), popcorn::model_error);
    CHECK(counted().removes_direct - before.removes_direct == 1);
    r.firewall->throws = false;
  }
  SUBCASE("a bus error on the first word drops no code")
  {
    r.firewall->refused_first = sram + 0x200;
    r.firewall->refused_last  = sram + 0x203;
    r.firewall->refused       = bus_verdict::bus_error;
    services(r).memory_policy_changed();
    auto const before = counted();
    CHECK_FALSE(bus.write_block(sram + 0x200, in, dma).has_value());
    CHECK(counted().removes_direct == before.removes_direct);
  }
}

TEST_CASE("code a filtered block write replaces after a refused word runs as the new code")
{
  auto const r   = booted(true);
  auto&      bus = services(r);
  auto const run = [&r] {
    auto const registers = r.f->target->regs();
    registers.write(*registers.find("pc"), sram + 0x214);
    auto const slice = r.f->target->run_slice(
        {.max_instructions = popcorn::icount{16}, .wall_budget = std::chrono::seconds{10}});
    REQUIRE(slice.stopped.has_value());
    REQUIRE(slice.stopped->reason == popcorn::stop_reason::user);
    return registers.read(*registers.find("r0"));
  };
  std::vector<std::byte> block(32, std::byte{0});
  auto const             code = [&block](std::byte value) {
    block[20] = value;
    block[21] = std::byte{0x20};
    block[22] = std::byte{0x00};
    block[23] = std::byte{0xbe};
  };
  code(std::byte{0x01});
  REQUIRE(bus.write_block(sram + 0x200, block, dma).has_value());
  CHECK(run() == 1);
  code(std::byte{0x02});
  r.firewall->refused_first = sram + 0x20c;
  r.firewall->refused_last  = sram + 0x20f;
  r.firewall->refused       = bus_verdict::read_zero_write_ignore;
  services(r).memory_policy_changed();
  REQUIRE(bus.write_block(sram + 0x200, block, dma).has_value());
  r.firewall->refused = bus_verdict::allow;
  CHECK(run() == 2);
}

TEST_CASE("a filtered block write over a watched range reports each written word")
{
  auto const                   r   = booted(true);
  auto&                        bus = services(r);
  std::vector<core::watch_hit> hits;
  auto const                   watch = r.f->target->add_watch(
      sram + 0x304, 8, core::watch_kind::write, [&hits](core::watch_hit const& hit) {
        hits.push_back(hit);
        return core::watch_action::resume;
      });
  std::vector<std::byte> in(16);
  for(std::size_t i = 0; i < in.size(); ++i)
  {
    in[i] = static_cast<std::byte>(0x10 + i);
  }
  REQUIRE(bus.write_block(sram + 0x300, in, dma).has_value());
  REQUIRE(hits.size() == 2);
  CHECK(hits[0].addr == sram + 0x304);
  CHECK(hits[0].value == 0x1716'1514u);
  CHECK(hits[1].addr == sram + 0x308);
  CHECK(hits[1].value == 0x1b1a'1918u);
  CHECK(hits[0].write);
  CHECK(hits[0].by == initiator::dma);
}

TEST_CASE("a filtered DMA block write into ROM is refused or ignored and leaves its bytes")
{
  auto const                     r   = booted(true);
  auto&                          bus = services(r);
  auto const                     at  = flash + 0x100;
  auto const                     old = r.f->target->mem().read(at, 4).value();
  std::array<std::byte, 8> const in{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                    std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
  auto const                     done = bus.write_block(at, in, dma);
  REQUIRE_FALSE(done.has_value());
  CHECK(done.error() == core::block_error{popcorn::bus_error::denied, at});
  CHECK(r.f->target->mem().read(at, 4) == old);
  r.firewall->refused_first = at;
  r.firewall->refused_last  = at + 7;
  r.firewall->refused       = bus_verdict::read_zero_write_ignore;
  services(r).memory_policy_changed();
  CHECK(bus.write_block(at, in, dma).has_value());
  r.firewall->refused = bus_verdict::allow;
  CHECK(r.f->target->mem().read(at, 4) == old);
}

TEST_CASE(
    "a filtered block read or write asks the firewall once per allowed extent, reads zero and "
    "drops the words it ignores and stops at a bus error, as one word at a time under a watch")
{
  struct outcome
  {
    std::expected<void, core::block_error> done;
    std::vector<std::byte>                 bytes;
    std::size_t                            checks{};

    auto operator==(outcome const&) const -> bool = default;
  };
  constexpr address      first = sram + 0x200;
  std::vector<std::byte> in(32);
  for(std::size_t i = 0; i < in.size(); ++i)
  {
    in[i] = static_cast<std::byte>(i + 1);
  }
  std::vector<std::byte> const old(32, std::byte{0xee});
  auto const run = [&](bus_attrs attrs, bool write, bool word_by_word, bus_verdict refused,
                       address refused_first, address refused_last) {
    auto const r   = booted(true);
    auto&      bus = services(r);
    REQUIRE(r.f->target->mem().write_block(first, write ? old : in).has_value());
    auto const watch = word_by_word
                         ? std::optional{r.f->target->add_watch(
                               sram + 0x1000, 4, core::watch_kind::write,
                               [](core::watch_hit const&) { return core::watch_action::resume; })}
                         : std::nullopt;
    r.firewall->refused_first = refused_first;
    r.firewall->refused_last  = refused_last;
    r.firewall->refused       = refused;
    outcome out{.done = {}, .bytes = old};
    out.done = write ? bus.write_block(first, in, attrs) : bus.read_block(first, out.bytes, attrs);
    out.checks          = r.firewall->checks;
    r.firewall->refused = bus_verdict::allow;
    if(write)
    {
      REQUIRE(r.f->target->mem().read_block(first, out.bytes).has_value());
    }
    return out;
  };
  auto const span_of = [](std::vector<std::byte> const& from, std::size_t begin, std::size_t end) {
    return std::vector<std::byte>(from.begin() + begin, from.begin() + end);
  };
  for(auto const attrs : {
          dma, bus_attrs{.by = initiator::cpu, .secure = false, .privileged = false}
  })
  {
    auto const cpu = attrs.by == initiator::cpu;
    CAPTURE(cpu);
    for(auto const write : {false, true})
    {
      CAPTURE(write);
      auto const all = run(attrs, write, false, bus_verdict::allow, 1, 0);
      CHECK(all.done.has_value());
      CHECK(all.bytes == in);
      CHECK(all.checks == 1);
      auto const all_words = run(attrs, write, true, bus_verdict::allow, 1, 0);
      CHECK(all_words.checks == (cpu and write ? 1 : 8));
      CHECK(all_words.done == all.done);
      CHECK(all_words.bytes == all.bytes);

      auto const ignored =
          run(attrs, write, false, bus_verdict::read_zero_write_ignore, first + 0xc, first + 0x13);
      CHECK(ignored.done.has_value());
      CHECK(span_of(ignored.bytes, 0, 12) == span_of(in, 0, 12));
      CHECK(
          span_of(ignored.bytes, 12, 20)
          == (write ? span_of(old, 12, 20) : std::vector<std::byte>(8)));
      CHECK(span_of(ignored.bytes, 20, 32) == span_of(in, 20, 32));
      CHECK(ignored.checks == 4);
      auto const ignored_words =
          run(attrs, write, true, bus_verdict::read_zero_write_ignore, first + 0xc, first + 0x13);
      CHECK(ignored_words.done == ignored.done);
      CHECK(ignored_words.bytes == ignored.bytes);

      auto const halfway =
          run(attrs, write, false, bus_verdict::read_zero_write_ignore, first + 0xe, first + 0x13);
      CHECK(halfway.bytes == ignored.bytes);
      CHECK(halfway.checks == 4);
      auto const halfway_words =
          run(attrs, write, true, bus_verdict::read_zero_write_ignore, first + 0xe, first + 0x13);
      CHECK(halfway_words.done == halfway.done);
      CHECK(halfway_words.bytes == halfway.bytes);

      auto const refused =
          run(attrs, write, false, bus_verdict::bus_error, first + 0x14, first + 0x17);
      REQUIRE_FALSE(refused.done.has_value());
      CHECK(refused.done.error() == core::block_error{popcorn::bus_error::denied, first + 0x14});
      CHECK(span_of(refused.bytes, 0, 20) == span_of(in, 0, 20));
      CHECK(span_of(refused.bytes, 20, 32) == span_of(old, 20, 32));
      CHECK(refused.checks == 2);
      auto const refused_words =
          run(attrs, write, true, bus_verdict::bus_error, first + 0x14, first + 0x17);
      CHECK(refused_words.done == refused.done);
      CHECK(refused_words.bytes == refused.bytes);
    }
  }
}

TEST_CASE(
    "a block read or write keeps its grant for the next block with the same attributes until a "
    "memory policy change, and asks again for other attributes")
{
  auto const                      r   = booted(true);
  auto&                           bus = services(r);
  std::array<std::byte, 16>       out{};
  std::array<std::byte, 16> const in{};
  auto const cpu          = bus_attrs{.by = initiator::cpu, .secure = false, .privileged = true};
  auto const unprivileged = bus_attrs{.by = initiator::cpu, .secure = false, .privileged = false};
  REQUIRE(bus.read_block(sram + 0x100, out, cpu).has_value());
  REQUIRE(bus.read_block(sram + 0x180, out, cpu).has_value());
  REQUIRE(bus.write_block(sram + 0x100, in, cpu).has_value());
  REQUIRE(bus.write_block(sram + 0x180, in, cpu).has_value());
  CHECK(r.firewall->checks == 2);
  REQUIRE(bus.read_block(sram + 0x100, out, unprivileged).has_value());
  REQUIRE(bus.write_block(sram + 0x100, in, unprivileged).has_value());
  CHECK(r.firewall->checks == 4);
  REQUIRE(bus.read_block(sram + 0x100, out, unprivileged).has_value());
  REQUIRE(bus.write_block(sram + 0x100, in, unprivileged).has_value());
  CHECK(r.firewall->checks == 4);
  auto const saved = r.f->target->snapshot();
  SUBCASE("a memory policy change")
  {
    services(r).memory_policy_changed();
  }
  SUBCASE("a reset")
  {
    r.f->target->reset();
  }
  SUBCASE("a restore")
  {
    r.f->target->restore(saved);
  }
  auto const before = r.firewall->checks;
  REQUIRE(bus.read_block(sram + 0x100, out, unprivileged).has_value());
  REQUIRE(bus.write_block(sram + 0x100, in, unprivileged).has_value());
  CHECK(r.firewall->checks == before + 2);
}

TEST_CASE(
    "a filtered block read or write under a firewall whose extent leaves out the access it "
    "allowed asks for each access, as one word at a time under a watch, and ends")
{
  struct outcome
  {
    std::expected<void, core::block_error> done;
    std::vector<std::byte>                 bytes;
    std::size_t                            checks{};

    auto operator==(outcome const&) const -> bool = default;
  };
  constexpr address      first = sram + 0x200;
  std::vector<std::byte> in(32);
  for(std::size_t i = 0; i < in.size(); ++i)
  {
    in[i] = static_cast<std::byte>(i + 1);
  }
  std::vector<std::byte> const old(32, std::byte{0xee});
  auto const                   run = [&](bool write, bool word_by_word, address shift) {
    auto const r   = booted(true);
    auto&      bus = services(r);
    REQUIRE(r.f->target->mem().write_block(first, write ? old : in).has_value());
    auto const watch = word_by_word
                         ? std::optional{r.f->target->add_watch(
                               sram + 0x1000, 4, core::watch_kind::write,
                               [](core::watch_hit const&) { return core::watch_action::resume; })}
                         : std::nullopt;
    r.firewall->broken_shift  = shift;
    r.firewall->refused_first = first + 0x14;
    r.firewall->refused_last  = first + 0x17;
    r.firewall->refused       = bus_verdict::read_zero_write_ignore;
    outcome out{.done = {}, .bytes = old};
    out.done   = write ? bus.write_block(first, in, dma) : bus.read_block(first, out.bytes, dma);
    out.checks = r.firewall->checks;
    r.firewall->refused = bus_verdict::allow;
    if(write)
    {
      REQUIRE(r.f->target->mem().read_block(first, out.bytes).has_value());
    }
    return out;
  };
  for(auto const write : {false, true})
  {
    CAPTURE(write);
    for(auto const shift : {address{0x100}, address{0x4}, -address{0x1000}, -extent})
    {
      CAPTURE(shift);
      auto const blocked = run(write, false, shift);
      REQUIRE(blocked == run(write, true, shift));
      CHECK(blocked.done.has_value());
      CHECK(blocked.checks == 8);
      auto expected = in;
      std::fill_n(expected.begin() + 0x14, 4, write ? std::byte{0xee} : std::byte{});
      CHECK(blocked.bytes == expected);
    }
  }
}

TEST_CASE(
    "an extent that leaves out the access it allowed grants nothing, so the same access through "
    "the grant and the same DMA block access each ask the firewall again")
{
  auto const r             = booted(true);
  auto&      bus           = services(r);
  r.firewall->broken_shift = 0x100;
  core::memory_grant grant;
  read_through(r, sram + 0x10, grant);
  CHECK(grant.generation == 0);
  read_through(r, sram + 0x10, grant);
  CHECK(r.firewall->checks == 2);
  std::array<std::byte, 4> word{};
  REQUIRE(bus.read_block(sram + 0x10, word, dma).has_value());
  REQUIRE(bus.read_block(sram + 0x10, word, dma).has_value());
  CHECK(r.firewall->checks == 4);
  REQUIRE(bus.write_block(sram + 0x10, word, dma).has_value());
  REQUIRE(bus.write_block(sram + 0x10, word, dma).has_value());
  CHECK(r.firewall->checks == 6);
}

TEST_CASE(
    "a DMA block write the firewall throws on at its third word keeps the two words before it and "
    "leaves the rest unwritten")
{
  auto const                   r   = booted(true);
  auto&                        bus = services(r);
  std::vector<std::byte> const old(16, std::byte{0xee});
  std::vector<std::byte>       in(16);
  for(std::size_t i = 0; i < in.size(); ++i)
  {
    in[i] = static_cast<std::byte>(i + 1);
  }
  REQUIRE(r.f->target->mem().write_block(sram + 0x40, old).has_value());
  r.firewall->refused_first = sram + 0x48;
  r.firewall->refused_last  = sram + 0x4b;
  r.firewall->throws        = true;
  CHECK_THROWS_AS(std::ignore = bus.write_block(sram + 0x40, in, dma), popcorn::model_error);
  r.firewall->throws = false;
  std::vector<std::byte> out(16);
  REQUIRE(r.f->target->mem().read_block(sram + 0x40, out).has_value());
  auto expected = old;
  std::copy_n(in.begin(), 8, expected.begin());
  CHECK(out == expected);
}

TEST_CASE(
    "a CPU-initiator block write the firewall throws on at its third word writes none of it, "
    "while a DMA one keeps the words before the throw")
{
  std::vector<std::byte> const old(16, std::byte{0xee});
  std::vector<std::byte>       in(16);
  for(std::size_t i = 0; i < in.size(); ++i)
  {
    in[i] = static_cast<std::byte>(i + 1);
  }
  for(auto const by : {initiator::cpu, initiator::dma})
  {
    CAPTURE(by == initiator::cpu);
    auto const r   = booted(true);
    auto&      bus = services(r);
    REQUIRE(r.f->target->mem().write_block(sram + 0x40, old).has_value());
    r.firewall->refused_first = sram + 0x48;
    r.firewall->refused_last  = sram + 0x4b;
    r.firewall->throws        = true;
    CHECK_THROWS_AS(
        std::ignore = bus.write_block(sram + 0x40, in, bus_attrs{.by = by}), popcorn::model_error);
    r.firewall->throws = false;
    std::vector<std::byte> out(16);
    REQUIRE(r.f->target->mem().read_block(sram + 0x40, out).has_value());
    auto expected = old;
    if(by == initiator::dma)
    {
      std::copy_n(in.begin(), 8, expected.begin());
    }
    CHECK(out == expected);
    CHECK(r.firewall->checks == 2);
  }
}

TEST_CASE("a pc write from a firewall check of a store in a block an isb starts inside an IT block")
{
  namespace it                = popcorn::testing::it_block;
  constexpr address code      = it::code_at;
  constexpr address target    = it::data_at;
  constexpr address elsewhere = 0x2008'6900;
  auto const        armed     = [](rig& r, std::initializer_list<std::uint16_t> halves) {
    auto& m                  = *r.f->target;
    r.firewall->access_only  = true;
    r.firewall->filter_pages = true;
    it::put(m, code, halves);
    it::put(m, elsewhere, {it::add_r3_1, it::b_self});
    it::set(m, "r0", 0x55);
    it::set(m, "r1", 1);
    it::set(m, "r2", target);
    it::set(m, "r3", 0);
    it::set(m, "pc", code | 1u);
    it::set(m, "xpsr", it::xpsr_thumb);
    r.firewall->on_check = [&m](address at) {
      if(at == target)
      {
        it::set(m, "pc", elsewhere | 1u);
      }
    };
  };
  SUBCASE("the block starts inside the IT block: raises naming it")
  {
    auto r = booted(true);
    armed(r, {it::cmp_r1, 0xbf1c, 0xf3bf, 0x8f6f, 0x6010, it::nop, it::b_self});
    try
    {
      std::ignore = r.f->run(
          {.max_instructions = popcorn::icount{100},
           .wall_budget      = std::chrono::seconds{10},
           .until            = code + 12});
      FAIL("the pc write from the firewall check did not raise");
    }
    catch(popcorn::emulation_error const& error)
    {
      CHECK(std::string_view{error.what()}.contains("IT block"));
      CHECK(std::string_view{error.what()}.contains(std::format("{:#010x}", code + 8)));
    }
  }
  SUBCASE("no IT block: pc moves")
  {
    auto r = booted(true);
    armed(r, {0x6010, it::nop, it::b_self});
    auto const result = r.f->run(
        {.max_instructions = popcorn::icount{100},
         .wall_budget      = std::chrono::seconds{10},
         .until            = elsewhere + 2});
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == popcorn::stop_reason::address);
    CHECK(it::reg(*r.f->target, "r3") == 1);
  }
}
