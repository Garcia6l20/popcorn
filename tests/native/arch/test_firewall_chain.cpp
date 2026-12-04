#include "arch_fixture.hpp"

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/inert_model.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/services.hpp>
#include <popcorn/periph/firewall.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
using periph::bus_verdict;
using popcorn::address;
using popcorn::bus_attrs;
using popcorn::icount;
using popcorn::initiator;
using popcorn::stop_reason;
using popcorn::arch::memory_op;
using popcorn::testing::arch_fixture;
using popcorn::testing::m33_trustzone;

constexpr address   code_at = 0x2008'0000;
constexpr address   testdev = 0x4001'0000;
constexpr address   data    = 0x2004'0000;
constexpr bus_attrs dma     = {.by = initiator::dma};

class member final : public popcorn::testing::inert_model, public periph::bus_firewall
{
public:
  member(periph::model_context& ctx, bool peripherals, bool memory)
      : services{ctx.services}, peripherals{peripherals}, memory{memory}
  {
    ctx.install_firewall(*this);
  }

  auto check_peripheral(std::size_t, bus_attrs, memory_op) -> bus_verdict override
  {
    ++peripheral_calls;
    return peripheral_verdict;
  }
  [[nodiscard]] auto filters_peripherals() const -> bool override
  {
    return peripherals;
  }
  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return memory;
  }
  auto memory_page(address at, std::uint32_t, address, bus_attrs, memory_op)
      -> periph::page_verdict override
  {
    ++page_calls;
    if(throw_page and at == *throw_page)
    {
      throw_page.reset();
      throw popcorn::model_error{"FW", "", at};
    }
    if(filtered_page and at != *filtered_page)
    {
      return {};
    }
    return page;
  }
  auto check_memory(address at, std::uint8_t size, bus_attrs, memory_op) -> bus_verdict override
  {
    ++memory_calls;
    if(state_word and at <= *state_word and at + size > *state_word)
    {
      ++state_calls;
    }
    return at <= refused_last and at + size > refused_first ? refused : bus_verdict::allow;
  }
  auto allowed_extent(address at, std::uint8_t size, bus_attrs, memory_op)
      -> periph::memory_extent override
  {
    if(state_word)
    {
      auto const word = *state_word;
      if(at + size <= word)
      {
        return {.first = 0, .last = word - 1u};
      }
      return {.first = word + 4u, .last = ~address{}};
    }
    return extent;
  }

  core::machine_services& services;
  bool                    peripherals{};
  bool                    memory{};
  bus_verdict             peripheral_verdict = bus_verdict::allow;
  periph::page_verdict    page{};
  std::optional<address>  filtered_page{};
  std::optional<address>  throw_page{};
  address                 refused_first = 1;
  address                 refused_last  = 0;
  bus_verdict             refused       = bus_verdict::allow;
  periph::memory_extent   extent{.first = 0, .last = ~address{}};
  std::optional<address>  state_word{};
  int                     peripheral_calls{};
  int                     page_calls{};
  int                     memory_calls{};
  int                     state_calls{};
};

struct spec
{
  bool peripherals{true};
  bool memory{true};
};

struct chain_rig
{
  std::vector<std::shared_ptr<member>> members{};
  std::unique_ptr<arch_fixture>        f{};

  explicit chain_rig(std::vector<spec> const& specs)
  {
    members.resize(specs.size());
    core::machine_options options;
    for(std::size_t index = 0; index < specs.size(); ++index)
    {
      options.hidden_models.emplace(
          std::format("FW{}", index),
          [this, index, one = specs[index]](
              periph::model_context& ctx,
              popcorn::peripheral_desc const&) -> std::shared_ptr<periph::model> {
            members[index] = std::make_shared<member>(ctx, one.peripherals, one.memory);
            return members[index];
          });
    }
    f = std::make_unique<arch_fixture>(m33_trustzone(), "scs", std::move(options));
    REQUIRE(f->run_to_stop().reason == stop_reason::user);
  }

  [[nodiscard]] auto services() const -> core::machine_services&
  {
    return members.front()->services;
  }

  [[nodiscard]] auto firewall() const -> periph::bus_firewall*
  {
    return core::machine_internals::firewall(*f->target);
  }

  [[nodiscard]] auto peripheral_firewall() const -> periph::bus_firewall*
  {
    return core::machine_internals::peripheral_firewall(*f->target);
  }

  [[nodiscard]] auto cpu(std::uint16_t insn, address at, std::uint32_t value) const -> popcorn::stop
  {
    REQUIRE(f->target->mem().write(code_at, 2, 0x2301).has_value());
    REQUIRE(f->target->mem().write(code_at + 2, 2, insn).has_value());
    REQUIRE(f->target->mem().write(code_at + 4, 2, 0xbe01).has_value());
    f->set("r0", at);
    f->set("r1", value);
    f->set("pc", code_at | 1u);
    return f->run_to_stop({.max_instructions = icount{3}});
  }

  void clear() const
  {
    for(auto const& one : members)
    {
      one->peripheral_calls = 0;
      one->page_calls       = 0;
      one->memory_calls     = 0;
      one->state_calls      = 0;
    }
  }
};

constexpr std::uint16_t store = 0x6001;
}

TEST_CASE("one firewall is held directly, with no chain")
{
  chain_rig const r{{{}}};
  CHECK_FALSE(core::machine_internals::chained(*r.f->target));
  CHECK(r.firewall() == r.members[0].get());
  CHECK(r.peripheral_firewall() == r.members[0].get());
}

TEST_CASE(
    "two firewalls are asked about a peripheral in install order, and the first verdict that is "
    "not allow wins without asking the later one")
{
  chain_rig const r{
      {{}, {}}
  };
  REQUIRE(core::machine_internals::chained(*r.f->target));
  CHECK(r.peripheral_firewall() == r.firewall());
  auto& bus = r.services();
  CHECK(bus.read(testdev, 4, dma).has_value());
  CHECK(r.members[0]->peripheral_calls == 1);
  CHECK(r.members[1]->peripheral_calls == 1);
  r.clear();
  r.members[0]->peripheral_verdict = bus_verdict::bus_error;
  r.members[1]->peripheral_verdict = bus_verdict::read_zero_write_ignore;
  CHECK_FALSE(bus.read(testdev, 4, dma).has_value());
  CHECK(r.members[0]->peripheral_calls == 1);
  CHECK(r.members[1]->peripheral_calls == 0);
  r.clear();
  r.members[0]->peripheral_verdict = bus_verdict::allow;
  r.members[1]->peripheral_verdict = bus_verdict::bus_error;
  CHECK_FALSE(bus.read(testdev, 4, dma).has_value());
  CHECK(r.members[0]->peripheral_calls == 1);
  CHECK(r.members[1]->peripheral_calls == 1);
}

TEST_CASE(
    "the peripheral path asks the one firewall that filters peripherals directly, and a chain "
    "never asks a member that does not filter them")
{
  chain_rig const one{
      {{.peripherals = false}, {}}
  };
  REQUIRE(core::machine_internals::chained(*one.f->target));
  CHECK(one.peripheral_firewall() == one.members[1].get());
  one.members[0]->peripheral_verdict = bus_verdict::bus_error;
  CHECK(one.services().read(testdev, 4, dma).has_value());
  CHECK(one.members[0]->peripheral_calls == 0);
  CHECK(one.members[1]->peripheral_calls == 1);

  chain_rig const none{
      {{.peripherals = false}, {.peripherals = false}}
  };
  CHECK(none.peripheral_firewall() == nullptr);
  none.members[0]->peripheral_verdict = bus_verdict::bus_error;
  CHECK(none.services().read(testdev, 4, dma).has_value());
  CHECK(none.members[0]->peripheral_calls == 0);

  chain_rig const three{
      {{}, {.peripherals = false}, {}}
  };
  CHECK(three.peripheral_firewall() == three.firewall());
  three.members[1]->peripheral_verdict = bus_verdict::bus_error;
  CHECK(three.services().read(testdev, 4, dma).has_value());
  CHECK(three.members[0]->peripheral_calls == 1);
  CHECK(three.members[1]->peripheral_calls == 0);
  CHECK(three.members[2]->peripheral_calls == 1);
}

TEST_CASE(
    "every firewall is asked about a memory access in install order, and the first verdict that "
    "is not allow wins without asking the later one")
{
  chain_rig const r{
      {{}, {}}
  };
  auto& bus = r.services();
  REQUIRE(bus.write(data, 4, 0x1234'5678, dma).has_value());
  for(auto const& one : r.members)
  {
    one->refused_first = data;
    one->refused_last  = data + 3;
  }
  r.clear();
  r.members[0]->refused = bus_verdict::read_zero_write_ignore;
  r.members[1]->refused = bus_verdict::bus_error;
  CHECK(bus.read(data, 4, dma) == 0u);
  CHECK(r.members[0]->memory_calls == 1);
  CHECK(r.members[1]->memory_calls == 0);
  r.clear();
  r.members[0]->refused = bus_verdict::allow;
  CHECK_FALSE(bus.read(data, 4, dma).has_value());
  CHECK(r.members[0]->memory_calls == 1);
  CHECK(r.members[1]->memory_calls == 1);
  r.clear();
  r.members[1]->refused = bus_verdict::allow;
  CHECK(bus.read(data, 4, dma) == 0x1234'5678u);
  CHECK(r.members[1]->memory_calls == 1);
}

TEST_CASE(
    "a chain filters memory when its second firewall does, and a CPU store reaches every firewall "
    "in a page either one filters, in both install orders")
{
  for(bool const second : {false, true})
  {
    CAPTURE(second);
    chain_rig const r{
        {{.memory = not second}, {.memory = second}}
    };
    REQUIRE(r.firewall()->filters_memory());
    REQUIRE(core::machine_internals::run(*r.f->target).memory_filter);
    auto const page_bytes = core::machine_internals::filter_page_bytes(*r.f->target);
    REQUIRE(page_bytes != 0);
    auto const page         = data & ~(page_bytes - 1u);
    auto&      filtering    = *r.members[second ? 1 : 0];
    filtering.page          = {.filter_data = true};
    filtering.filtered_page = page;
    core::machine_internals::services(*r.f->target).memory_policy_changed();
    r.clear();
    REQUIRE(r.cpu(store, data, 0x55).reason == stop_reason::user);
    CHECK(r.members[0]->memory_calls == 1);
    CHECK(r.members[1]->memory_calls == 1);
    CHECK(r.members[0]->page_calls >= 1);
    CHECK(r.members[1]->page_calls >= 1);
    r.clear();
    REQUIRE(r.cpu(store, data + page_bytes, 0x55).reason == stop_reason::user);
    CHECK(r.members[0]->memory_calls == 0);
    CHECK(r.members[1]->memory_calls == 0);
  }
}

TEST_CASE(
    "a chain's page verdict filters what any firewall filters and keeps the smallest fetch window "
    "of the firewalls that fetch each, also with no firewall that filters memory")
{
  struct leg
  {
    periph::page_verdict first;
    periph::page_verdict second;
    periph::page_verdict expected;
  };
  constexpr periph::page_verdict none{};
  for(bool const memory : {true, false})
  {
    chain_rig const r{
        {{.memory = memory}, {.memory = memory}}
    };
    CHECK(r.firewall()->filters_memory() == memory);
    for(auto const& one : {
            leg{{.filter_data = true},                          none,                  {.filter_data = true}},
            leg{none,                                           {.filter_data = true}, {.filter_data = true}},
            leg{{.deny_fetch = true},                           none,                  {.deny_fetch = true} },
            leg{none,                                           {.deny_fetch = true},  {.deny_fetch = true} },
            leg{{.fetch_each = true, .fetch_window_shift = 0},
                {.fetch_each = true, .fetch_window_shift = 12},
                {.fetch_each = true, .fetch_window_shift = 0}                                               },
            leg{{.fetch_each = true, .fetch_window_shift = 12},
                {.fetch_each = true, .fetch_window_shift = 0},
                {.fetch_each = true, .fetch_window_shift = 0}                                               },
            leg{{.fetch_each = true, .fetch_window_shift = 12},
                {.fetch_each = true, .fetch_window_shift = 12},
                {.fetch_each = true, .fetch_window_shift = 12}                                              },
            leg{none,
                {.fetch_each = true, .fetch_window_shift = 10},
                {.fetch_each = true, .fetch_window_shift = 10}                                              },
            leg{{.fetch_each = true, .fetch_window_shift = 10},
                {.filter_data = true},
                {.filter_data = true, .fetch_each = true, .fetch_window_shift = 10}                         },
    })
    {
      CAPTURE(memory);
      CAPTURE(one.first.fetch_window_shift);
      CAPTURE(one.second.fetch_window_shift);
      r.members[0]->page = one.first;
      r.members[1]->page = one.second;
      r.clear();
      auto const got =
          r.firewall()->memory_page(data, 0x1000, data, {.by = initiator::cpu}, memory_op::fetch);
      CHECK(got == one.expected);
      CHECK(r.members[0]->page_calls == 1);
      CHECK(r.members[1]->page_calls == 1);
    }
  }
}

TEST_CASE(
    "a chain grants the intersection of the firewalls' extents, and nothing when the "
    "intersection leaves out the access")
{
  chain_rig const r{
      {{}, {}}
  };
  auto& bus            = r.services();
  r.members[0]->extent = {.first = data, .last = data + 0xfff};
  r.members[1]->extent = {.first = data + 0x800, .last = data + 0x1fff};
  core::memory_grant grant{};
  REQUIRE(bus.read(data + 0x900, 4, dma, grant).has_value());
  CHECK(grant.generation != 0);
  CHECK(grant.first == data + 0x800);
  CHECK(grant.last == data + 0xfff);
  r.clear();
  REQUIRE(bus.read(data + 0xa00, 4, dma, grant).has_value());
  CHECK(r.members[0]->memory_calls == 0);

  r.members[1]->extent = {.first = data + 0x1000, .last = data + 0x1fff};
  grant                = {};
  r.clear();
  REQUIRE(bus.read(data + 0x900, 4, dma, grant).has_value());
  CHECK(grant.generation == 0);
  REQUIRE(bus.read(data + 0x900, 4, dma, grant).has_value());
  CHECK(r.members[0]->memory_calls == 2);
  CHECK(r.members[1]->memory_calls == 2);
}

TEST_CASE(
    "a block write the second firewall's extent stops below a state word still asks about that "
    "word when a later block with the same attributes crosses it")
{
  constexpr address word = data + 0x40;
  chain_rig const   r{
      {{}, {}}
  };
  auto& bus                = r.services();
  r.members[1]->state_word = word;
  std::array<std::byte, 0x10> const below{};
  std::array<std::byte, 0x20> const across{};
  REQUIRE(bus.write_block(word - 0x20, below, dma).has_value());
  r.clear();
  REQUIRE(bus.write_block(word - 0x10, across, dma).has_value());
  CHECK(r.members[1]->state_calls == 1);
  REQUIRE(bus.write_block(word - 0x10, across, dma).has_value());
  CHECK(r.members[1]->state_calls == 2);
}

TEST_CASE(
    "a page whose memory_page threw asks the firewalls about the next data access of the page, "
    "also the other firewalls of a chain")
{
  for(std::size_t const count : {std::size_t{1}, std::size_t{2}})
  {
    CAPTURE(count);
    chain_rig const r{std::vector<spec>(count)};
    auto const      page_bytes = core::machine_internals::filter_page_bytes(*r.f->target);
    REQUIRE(page_bytes != 0);
    auto const page               = data & ~(page_bytes - 1u);
    auto&      refuser            = *r.members.back();
    refuser.page                  = {.filter_data = true};
    refuser.filtered_page         = page;
    refuser.refused_first         = data;
    refuser.refused_last          = data + 3;
    refuser.refused               = bus_verdict::read_zero_write_ignore;
    r.members.front()->throw_page = page;
    REQUIRE(r.f->target->mem().write(data, 4, 0x1234).has_value());
    core::machine_internals::services(*r.f->target).memory_policy_changed();
    CHECK_THROWS_AS(std::ignore = r.cpu(store, data, 0x55), popcorn::model_error);
    CHECK_FALSE(r.members.front()->throw_page.has_value());
    r.clear();
    REQUIRE(r.cpu(store, data, 0x66).reason == stop_reason::user);
    CHECK(refuser.memory_calls == 1);
    CHECK(r.f->target->mem().read(data, 4).value() == 0x1234);
  }
}

TEST_CASE(
    "a code page whose memory_page threw asks the firewalls again at the next fetch, so another "
    "firewall of the chain still denies it")
{
  chain_rig const r{
      {{}, {}}
  };
  auto const page_bytes = core::machine_internals::filter_page_bytes(*r.f->target);
  REQUIRE(page_bytes != 0);
  auto const page      = code_at & ~(page_bytes - 1u);
  auto&      denier    = *r.members[1];
  denier.page          = {.deny_fetch = true};
  denier.filtered_page = page;
  core::machine_internals::services(*r.f->target).memory_policy_changed();
  r.members[0]->throw_page = page;
  CHECK_THROWS_AS(std::ignore = r.cpu(store, data, 0x55), popcorn::model_error);
  REQUIRE_FALSE(r.members[0]->throw_page.has_value());
  r.f->set("pc", code_at | 1u);
  CHECK(r.f->run_to_stop({.max_instructions = icount{3}}).reason == stop_reason::fault);
}
