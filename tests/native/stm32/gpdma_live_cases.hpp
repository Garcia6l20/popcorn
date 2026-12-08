#pragma once

#include "stm32_fixture.hpp"

#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace gpdma_live
{
using popcorn::icount;
using popcorn::testing::stm32_fixture;

constexpr std::uint32_t block_bytes = 2048;
constexpr std::uint64_t ps_per_us   = 1'000'000;

class rig
{
public:
  rig(stm32_fixture const& fixture,
      std::string_view     unit,
      std::string_view     prefix,
      popcorn::address     from,
      popcorn::address     to)
      : f_{fixture}, unit_{unit}, prefix_{prefix}, from_{from}, to_{to}
  {}

  [[nodiscard]] auto name(std::string_view reg) const -> std::string
  {
    return prefix_ + std::string{reg};
  }

  [[nodiscard]] auto bit(std::string_view reg, std::string_view field) const -> std::uint32_t
  {
    auto const& desc  = f_.target->peripheral(unit_).description();
    auto const  found = popcorn::find_register(desc, name(reg));
    REQUIRE(found != nullptr);
    auto const bits = std::ranges::find(found->fields, field, &popcorn::field_desc::name);
    REQUIRE(bits != found->fields.end());
    return std::uint32_t{1} << bits->lsb;
  }

  void write(std::string_view reg, std::uint32_t value) const
  {
    auto&      regs  = f_.target->peripheral(unit_);
    auto const found = popcorn::find_register(regs.description(), name(reg));
    REQUIRE(found != nullptr);
    REQUIRE(f_.target->model(unit_)
                ->on_write(
                    regs, found->offset, 4, regs.peek(found->offset), value,
                    {.pc = 0, .now = icount{0}})
                .has_value());
  }

  [[nodiscard]] auto field(std::string_view reg, std::string_view field) const -> std::uint32_t
  {
    return f_.field(unit_, name(reg), field);
  }

  [[nodiscard]] auto word(std::string_view reg) const -> std::uint32_t
  {
    auto const& regs  = f_.target->peripheral(unit_);
    auto const  found = popcorn::find_register(regs.description(), name(reg));
    REQUIRE(found != nullptr);
    return regs.peek(found->offset);
  }

  void program(std::uint32_t bytes = block_bytes) const
  {
    write("TR1", bit("TR1", "SINC") | bit("TR1", "DINC"));
    write("TR2", bit("TR2", "SWREQ"));
    write("BR1", bytes);
    write("SAR", static_cast<std::uint32_t>(from_));
    write("DAR", static_cast<std::uint32_t>(to_));
  }

  void start(std::uint32_t bytes = block_bytes) const
  {
    program(bytes);
    write("CR", bit("CR", "EN"));
    run_us(2);
    REQUIRE(field("CR", "EN") == 1);
    REQUIRE(field("SR", "IDLEF") == 0);
  }

  void suspend() const
  {
    write("CR", word("CR") | bit("CR", "SUSP"));
    REQUIRE(field("SR", "SUSPF") == 1);
  }

  void run_us(std::uint64_t us) const
  {
    f_.run_for(us * ps_per_us);
  }

  [[nodiscard]] auto progress() const -> std::uint32_t
  {
    return word("SAR");
  }

  [[nodiscard]] auto unit_field(std::string_view reg, std::string_view field) const -> std::uint32_t
  {
    auto const channel = prefix_.substr(0, prefix_.find("_C"));
    return f_.field(unit_, std::string{channel} + "_" + std::string{reg}, field);
  }

  [[nodiscard]] auto machine() const -> popcorn::core::machine&
  {
    return *f_.target;
  }

  void poke(std::string_view reg, std::uint32_t value) const
  {
    auto&      regs  = f_.target->peripheral(unit_);
    auto const found = popcorn::find_register(regs.description(), name(reg));
    REQUIRE(found != nullptr);
    regs.poke(found->offset, value);
  }

  [[nodiscard]] auto has_register(std::string_view reg) const -> bool
  {
    return popcorn::find_register(f_.target->peripheral(unit_).description(), name(reg)) != nullptr;
  }

  [[nodiscard]] auto has_field(std::string_view reg, std::string_view field) const -> bool
  {
    auto const* const found =
        popcorn::find_register(f_.target->peripheral(unit_).description(), name(reg));
    return found != nullptr
       and std::ranges::contains(found->fields, field, &popcorn::field_desc::name);
  }

  [[nodiscard]] auto from() const -> std::uint32_t
  {
    return static_cast<std::uint32_t>(from_);
  }

  [[nodiscard]] auto to() const -> std::uint32_t
  {
    return static_cast<std::uint32_t>(to_);
  }

  void run_to_end() const
  {
    for(int step = 0; step < 400 and field("CR", "EN") == 1; ++step)
    {
      run_us(100);
    }
  }

  [[nodiscard]] auto moves(std::uint64_t us = 5) const -> bool
  {
    auto const before = progress();
    run_us(us);
    return progress() != before;
  }

private:
  stm32_fixture const& f_;
  std::string_view     unit_;
  std::string_view     prefix_;
  popcorn::address     from_;
  popcorn::address     to_;
};

inline void enable_clear_ignored_while_live(rig const& r)
{
  r.start();
  r.write("CR", 0);
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("SR", "IDLEF") == 0);
  CHECK(r.moves());
  r.write("CR", r.bit("CR", "TCIE"));
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "TCIE") == 1);
  CHECK(r.moves());
  r.run_to_end();
  CHECK(r.field("SR", "TCF") == 1);
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK(r.progress() == r.from() + block_bytes);
}

inline void reset_kept_on_live_channel(rig const& r)
{
  r.start();
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("CR", "RESET") == 0);
  CHECK(r.field("SR", "IDLEF") == 0);
  CHECK(r.moves());
  r.suspend();
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "SUSPF") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
}

inline void kept_reset_survives_later_writes(rig const& r)
{
  r.start();
  r.write("CR", r.bit("CR", "RESET"));
  r.run_us(2);
  r.write("CR", r.bit("CR", "EN"));
  r.run_us(2);
  r.write("CR", 0);
  r.run_us(2);
  REQUIRE(r.field("CR", "EN") == 1);
  REQUIRE(r.moves());
  r.suspend();
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
}

inline void kept_reset_ends_with_the_transfer(rig const& r)
{
  r.program(16);
  r.write("CR", r.bit("CR", "EN"));
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "RESET"));
  r.run_to_end();
  REQUIRE(r.field("SR", "TCF") == 1);
  r.write("FCR", r.bit("FCR", "TCF"));
  r.start();
  r.suspend();
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
}

inline void kept_reset_ends_with_a_data_error(rig const& r)
{
  r.program(16);
  r.write("SAR", 0x6000'0000);
  r.write("CR", r.bit("CR", "EN"));
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "RESET"));
  r.run_to_end();
  REQUIRE(r.field("SR", "DTEF") == 1);
  r.write("FCR", r.bit("FCR", "DTEF"));
  r.start();
  r.suspend();
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
}

inline void kept_reset_ends_with_a_link_error(rig const& r)
{
  r.program(16);
  r.write("LBAR", 0x6000'0000);
  r.write("LLR", r.bit("LLR", "UB1") | r.bit("LLR", "ULL") | 0x10u);
  r.write("CR", r.bit("CR", "EN"));
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "RESET"));
  r.run_to_end();
  REQUIRE(r.field("SR", "ULEF") == 1);
  r.write("FCR", r.bit("FCR", "ULEF"));
  r.write("LLR", 0);
  r.start();
  r.suspend();
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
}

inline void kept_reset_survives_a_snapshot(rig const& r)
{
  r.start();
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  auto const saved = r.machine().snapshot();
  r.suspend();
  REQUIRE(r.field("CR", "EN") == 0);
  r.machine().restore(saved);
  REQUIRE(r.field("CR", "EN") == 1);
  r.suspend();
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
}

inline void suspend_with_reset_disables_live_channel(rig const& r)
{
  r.start();
  r.write("CR", r.word("CR") | r.bit("CR", "SUSP") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("CR", "RESET") == 0);
  CHECK(r.field("SR", "SUSPF") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
}

inline void reset_after_suspend_aborts(rig const& r)
{
  r.start();
  r.suspend();
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("CR", "RESET") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK(r.field("SR", "SUSPF") == 1);
  CHECK_FALSE(r.moves());
}

inline void reset_alone_on_suspended_channel(rig const& r)
{
  r.start();
  r.suspend();
  r.write("CR", r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
}

inline void reset_after_suspend_flag_cleared(rig const& r)
{
  r.start();
  r.suspend();
  r.write("FCR", r.bit("FCR", "SUSPF"));
  REQUIRE(r.field("SR", "SUSPF") == 0);
  REQUIRE(r.field("CR", "SUSP") == 1);
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "SUSPF") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
}

inline void next_enable_runs_with_suspf_set(rig const& r)
{
  r.start();
  r.suspend();
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  REQUIRE(r.field("SR", "SUSPF") == 1);
  r.program(16);
  r.write("CR", r.bit("CR", "EN"));
  CHECK(r.field("SR", "SUSPF") == 1);
  CHECK(r.field("SR", "IDLEF") == 0);
  r.run_to_end();
  CHECK(r.field("SR", "TCF") == 1);
  CHECK(r.field("SR", "SUSPF") == 1);
}

inline void suspension_interrupt_stays_until_cleared(rig const& r)
{
  r.start();
  r.write("CR", r.word("CR") | r.bit("CR", "SUSPIE"));
  r.suspend();
  CHECK(r.unit_field("MISR", "MIS0") == 1);
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.unit_field("MISR", "MIS0") == 1);
  r.write("FCR", r.bit("FCR", "SUSPF"));
  CHECK(r.unit_field("MISR", "MIS0") == 0);
}

inline void abort_from_the_suspension_interrupt(rig const& r)
{
  r.start();
  r.write("CR", r.word("CR") | r.bit("CR", "SUSP") | r.bit("CR", "SUSPIE"));
  REQUIRE(r.unit_field("MISR", "MIS0") == 1);
  r.write("FCR", r.bit("FCR", "SUSPF"));
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "SUSPF") == 0);
  CHECK(r.unit_field("MISR", "MIS0") == 0);
  CHECK_FALSE(r.moves());
}

inline void suspended_enable_clear_ignored(rig const& r)
{
  r.start();
  r.suspend();
  r.write("CR", r.bit("CR", "SUSP"));
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
  r.write("CR", 0);
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "IDLEF") == 0);
  CHECK(r.moves());
}

inline void suspend_stored_on_disabled_channel(rig const& r)
{
  r.program();
  r.write("CR", r.bit("CR", "SUSP"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "SUSPF") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "SUSP"));
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "SUSPF") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
  r.write("CR", r.bit("CR", "EN"));
  CHECK(r.field("SR", "IDLEF") == 0);
  CHECK(r.moves());
}

inline void enable_with_suspend_in_one_write(rig const& r)
{
  r.program();
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "SUSP"));
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "SUSPF") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
}

inline void reset_on_disabled_channel(rig const& r)
{
  r.program(16);
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
  r.program(16);
  r.write("CR", r.bit("CR", "EN"));
  r.run_us(100);
  REQUIRE(r.field("SR", "TCF") == 1);
  REQUIRE(r.field("CR", "EN") == 0);
  r.program(16);
  auto const before = r.progress();
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  r.run_us(100);
  CHECK(r.progress() == before);
}

inline void interrupt_enable_write_keeps_disabled_channel_off(rig const& r)
{
  r.program();
  r.write("CR", r.bit("CR", "TCIE"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "TCIE") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK_FALSE(r.moves());
}

struct locked_register
{
  std::string_view name;
  std::uint32_t    flip;
};

inline constexpr std::array<locked_register, 9> locked_registers{
    {
     {"LBAR", 0x10000},
     {"TR1", 0x8},
     {"TR2", 0x200},
     {"BR1", 0x100},
     {"SAR", 0x100},
     {"DAR", 0x100},
     {"TR3", 0x10},
     {"BR2", 0x10},
     {"LLR", 0x100},
     }
};

inline void locked_registers_ignore_writes_while_enabled(rig const& r)
{
  r.start();
  for(bool const suspended : {false, true})
  {
    if(suspended)
    {
      r.suspend();
    }
    for(auto const& [reg, flip] : locked_registers)
    {
      if(not r.has_register(reg))
      {
        continue;
      }
      CAPTURE(reg);
      CAPTURE(suspended);
      auto const before = r.word(reg);
      r.write(reg, before ^ flip);
      CHECK(r.word(reg) == before);
    }
    auto const cr        = r.word("CR");
    auto const priority  = r.bit("CR", "PRIO") | (r.bit("CR", "PRIO") << 1);
    auto const link_step = r.bit("CR", "LSM");
    auto const alternate = r.has_field("CR", "LAP") ? r.bit("CR", "LAP") : 0u;
    auto const config    = priority | link_step | alternate;
    r.write("CR", cr | config);
    CHECK((r.word("CR") & config) == 0);
    r.write("CR", cr | r.bit("CR", "TCIE") | r.bit("CR", "TOIE"));
    CHECK(r.field("CR", "TCIE") == 1);
    CHECK(r.field("CR", "TOIE") == 1);
    CHECK(r.field("CR", "EN") == 1);
  }
}

inline void locked_registers_take_writes_while_disabled(rig const& r)
{
  r.program();
  for(auto const& [reg, flip] : locked_registers)
  {
    if(not r.has_register(reg))
    {
      continue;
    }
    CAPTURE(reg);
    auto const before = r.word(reg);
    r.write(reg, before ^ flip);
    CHECK(r.word(reg) == (before ^ flip));
  }
  auto const config = (r.bit("CR", "PRIO") << 1) | r.bit("CR", "LSM");
  r.write("CR", config);
  CHECK((r.word("CR") & config) == config);
}

inline void reprogramming_a_live_channel_leaves_the_old_transfer_running(rig const& r)
{
  r.start();
  r.write("CR", 0);
  r.write("SAR", r.from() + 0x800);
  r.write("DAR", r.from() + 0xc00);
  r.write("BR1", 16);
  r.write("CR", r.bit("CR", "EN"));
  CHECK(r.field("CR", "EN") == 1);
  r.run_to_end();
  CHECK(r.field("SR", "TCF") == 1);
  CHECK(r.progress() == r.from() + block_bytes);
}

inline void a_poke_that_disables_the_channel_ends_a_kept_reset(rig const& r)
{
  r.start();
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  r.poke("CR", r.word("CR") & ~r.bit("CR", "EN"));
  r.program(16);
  r.write("CR", r.bit("CR", "EN"));
  r.run_us(2);
  r.write("CR", r.word("CR") | r.bit("CR", "SUSP"));
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "SUSPF") == 1);
}

inline void enable_with_suspend_and_a_bad_setting(rig const& r)
{
  r.program(0);
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "SUSP"));
  CHECK(r.field("SR", "USEF") == 1);
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "SUSPF") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  r.run_us(50);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "SUSPF") == 0);
  r.write("CR", 0);
  CHECK(r.word("CR") == 0);
}

inline void
    place_list_item(rig const& r, popcorn::address node, std::uint32_t bytes, std::uint32_t link)
{
  REQUIRE(r.machine().mem().write(node, 4, bytes).has_value());
  REQUIRE(r.machine().mem().write(node + 4, 4, link).has_value());
}

inline void program_list(rig const& r, popcorn::address node, std::uint32_t bytes)
{
  r.write("TR1", r.bit("TR1", "SINC") | r.bit("TR1", "DINC"));
  r.write("TR2", r.bit("TR2", "SWREQ") | 2u * r.bit("TR2", "TCEM"));
  r.write("BR1", bytes);
  r.write("SAR", static_cast<std::uint32_t>(r.from()));
  r.write("DAR", static_cast<std::uint32_t>(r.to()));
  r.write("LBAR", static_cast<std::uint32_t>(node) & 0xffff'0000u);
  r.write(
      "LLR",
      r.bit("LLR", "UB1") | r.bit("LLR", "ULL") | (static_cast<std::uint32_t>(node) & 0xfffcu));
}

inline void
    enable_with_suspend_loads_the_first_item_at_the_resume(rig const& r, popcorn::address node)
{
  place_list_item(r, node, 64, 0);
  program_list(r, node, 0);
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "SUSP"));
  for(auto const waited : {0u, 40u, 400u})
  {
    CAPTURE(waited);
    r.run_us(waited);
    CHECK(r.field("CR", "EN") == 1);
    CHECK(r.field("CR", "SUSP") == 1);
    CHECK(r.field("SR", "SUSPF") == 1);
    CHECK(r.field("SR", "IDLEF") == 1);
    CHECK(r.field("SR", "TCF") == 0);
    CHECK(r.word("BR1") == 0);
    CHECK(r.word("LLR") != 0);
    CHECK_FALSE(r.moves());
  }
  r.write("CR", r.bit("CR", "EN"));
  r.run_us(2);
  CHECK(r.field("SR", "TCF") == 1);
  r.run_to_end();
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  CHECK(r.progress() == r.from() + 64);
}

inline void a_reset_ends_the_pending_first_item(rig const& r, popcorn::address node)
{
  place_list_item(r, node, 64, 0);
  program_list(r, node, 0);
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "SUSP"));
  REQUIRE(r.field("SR", "SUSPF") == 1);
  r.write("CR", r.word("CR") | r.bit("CR", "RESET"));
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK(r.field("SR", "IDLEF") == 1);
  r.run_us(50);
  CHECK(r.field("SR", "TCF") == 0);
  CHECK(r.word("BR1") == 0);
  r.write("FCR", r.bit("FCR", "SUSPF"));
  r.write("CR", r.bit("CR", "EN"));
  r.run_us(2);
  CHECK(r.field("SR", "TCF") == 1);
  r.run_to_end();
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.progress() == r.from() + 64);
}

inline void a_stored_suspend_cleared_with_the_enable_loads_each_item_once(
    rig const&       r,
    popcorn::address node)
{
  auto const second = static_cast<std::uint32_t>(node) + 0x20;
  auto const link   = r.bit("LLR", "UB1") | r.bit("LLR", "ULL") | (second & 0xfffcu);
  place_list_item(r, node, 64, link);
  place_list_item(r, node + 0x20, 64, 0);
  r.write("CR", r.bit("CR", "SUSP"));
  program_list(r, node, 0);
  r.write("CR", r.bit("CR", "EN"));
  CHECK(r.field("CR", "SUSP") == 0);
  CHECK((r.word("LLR") & 0xfffcu) == (second & 0xfffcu));
  r.run_us(2);
  CHECK(r.field("SR", "TCF") == 1);
  r.run_to_end();
  CHECK(r.field("CR", "EN") == 0);
  CHECK(r.progress() == r.from() + 128);
}

inline void kept_reset_ends_with_a_user_setting_error(rig const& r, popcorn::address node)
{
  place_list_item(r, node, 0, 0);
  r.program(16);
  r.write("LBAR", static_cast<std::uint32_t>(node) & 0xffff'0000u);
  r.write(
      "LLR",
      r.bit("LLR", "UB1") | r.bit("LLR", "ULL") | (static_cast<std::uint32_t>(node) & 0xfffcu));
  r.write("CR", r.bit("CR", "EN"));
  r.write("CR", r.bit("CR", "EN") | r.bit("CR", "RESET"));
  r.run_to_end();
  REQUIRE(r.field("SR", "USEF") == 1);
  REQUIRE(r.field("CR", "EN") == 0);
  r.write("FCR", r.bit("FCR", "USEF"));
  r.write("LLR", 0);
  r.start();
  r.suspend();
  CHECK(r.field("CR", "EN") == 1);
  CHECK(r.field("CR", "SUSP") == 1);
  CHECK(r.field("SR", "SUSPF") == 1);
  CHECK(r.field("SR", "IDLEF") == 1);
}
}
