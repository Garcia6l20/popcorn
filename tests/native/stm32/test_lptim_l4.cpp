#include "stm32_fixture.hpp"
#include "trigger_probe.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/intercept.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/gpio.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::address;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::l476rc;
using popcorn::testing::set_debug_freeze;
using popcorn::testing::stm32_fixture;
using popcorn::testing::sym;
using popcorn::testing::trigger_probe;

constexpr std::string_view firmware   = "l476_l4_rcc_ll";
constexpr std::string_view lptim_ll   = "l476_l4_lptim_ll";
constexpr address          lptim1     = 0x4000'7C00;
constexpr address          lptim2     = 0x4000'9400;
constexpr address          isr        = 0x00;
constexpr address          icr        = 0x04;
constexpr address          ier        = 0x08;
constexpr address          cfgr       = 0x0C;
constexpr address          cr         = 0x10;
constexpr address          cmp        = 0x14;
constexpr address          arr        = 0x18;
constexpr address          cnt        = 0x1C;
constexpr address          option     = 0x20;
constexpr address          apb1enr1   = 0x4002'1058;
constexpr address          apb1enr2   = 0x4002'105C;
constexpr address          apb1rstr1  = 0x4002'1038;
constexpr address          apb1rstr2  = 0x4002'103C;
constexpr address          rcc_cfgr   = 0x4002'1008;
constexpr address          rcc_ccipr  = 0x4002'1088;
constexpr address          ispr2      = 0xE000'E208;
constexpr std::uint32_t    cmpm       = 1u << 0;
constexpr std::uint32_t    arrm       = 1u << 1;
constexpr std::uint32_t    cmpok      = 1u << 3;
constexpr std::uint32_t    arrok      = 1u << 4;
constexpr std::uint32_t    enable     = 1u << 0;
constexpr std::uint32_t    sngstrt    = 1u << 1;
constexpr std::uint32_t    cntstrt    = 1u << 2;
constexpr std::uint32_t    preload    = 1u << 22;
constexpr std::uint32_t    wavpol     = 1u << 21;
constexpr std::uint32_t    wave       = 1u << 20;
constexpr std::uint32_t    exttrig    = 1u << 2;
constexpr std::uint32_t    timout     = 1u << 19;
constexpr std::uint32_t    rising     = 1u << 17;
constexpr std::uint32_t    falling    = 2u << 17;
constexpr std::uint32_t    both_edges = 3u << 17;
constexpr address          ahb2enr    = 0x4002'104C;
constexpr std::uint32_t    lptim1_irq = 1u << (65 - 64);
constexpr std::uint64_t    cycle      = 250'000;
constexpr std::uint64_t    lsi_tick   = 31'250'000;
constexpr std::uint64_t    us         = 1'000'000;

constexpr auto presc(std::uint32_t value) -> std::uint32_t
{
  return value << 9;
}

constexpr auto start_delay(std::uint32_t level) -> std::uint64_t
{
  return level == 0 ? 3 * cycle : 5 * (cycle << level) / 2;
}

constexpr auto ok_delay(std::uint32_t level) -> std::uint64_t
{
  return level == 0 ? 3 * cycle : 7 * (cycle << level) / 2;
}

struct rig
{
  std::unique_ptr<stm32_fixture> f;
  trigger_probe*                 probe{};
  std::vector<core::log_record>  logged;
  core::hook_handle              sink;

  rig(rig const&)                    = delete;
  auto operator=(rig const&) -> rig& = delete;

  explicit rig(
      bool                             strict = false,
      popcorn::part_description const& desc   = l476rc(),
      bool                             listen = false)
  {
    auto options               = popcorn::testing::stm32_options();
    options.models             = stm32::factories(stm32::board{}, desc);
    options.strict_peripherals = strict;
    if(listen)
    {
      options.models.insert_or_assign(
          "DAC1", [](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&) {
            return std::make_shared<trigger_probe>(ctx);
          });
    }
    f = std::make_unique<stm32_fixture>(desc, firmware, std::move(options));
    if(listen)
    {
      probe = f->model_of<trigger_probe>("DAC1");
      REQUIRE(probe != nullptr);
      probe->watched = "lptim1_out";
      probe->listen(true);
    }
    f->set("pc", sym(firmware, "idle"));
    sink = f->target->add_log_sink(
        [this](core::log_record const& record) { logged.push_back(record); });
    write(apb1enr1, 1u << 31);
    write(apb1enr2, 1u << 5);
  }

  [[nodiscard]] auto read(address at) const -> std::uint32_t
  {
    auto const value = f->target->mem().read(at, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void write(address at, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at, 4, value).has_value());
  }

  void idle_to(std::uint64_t ps) const
  {
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{1'000'000}, .until_time = vtime{ps}}).reason
        == stop_reason::time);
  }

  void step() const
  {
    static_cast<void>(f->run({.max_instructions = icount{1}}));
  }

  [[nodiscard]] auto now_ps() const -> std::uint64_t
  {
    return f->target->virtual_clock().time().ps;
  }

  [[nodiscard]] auto pending(std::string_view unit = "LPTIM1") const -> std::optional<std::uint64_t>
  {
    auto const& units = f->target->description().peripherals;
    auto const  found = std::ranges::find(units, unit, &popcorn::peripheral_desc::name);
    REQUIRE(found != units.end());
    auto const owner  = static_cast<std::uint32_t>(found - units.begin());
    auto const events = f->target->snapshot().data().events.pending;
    auto const event  = std::ranges::find_if(
        events, [&](auto const& one) { return one.id.owner == owner and one.id.kind == 0; });
    return event == events.end() ? std::nullopt : std::optional{event->due_ps};
  }

  [[nodiscard]] auto warnings(std::string_view text) const -> std::ptrdiff_t
  {
    return std::ranges::count_if(logged, [&](core::log_record const& record) {
      return record.message.find(text) != std::string::npos;
    });
  }

  [[nodiscard]] auto out_level() const -> std::optional<bool>
  {
    auto* const source = dynamic_cast<stm32::trigger_source*>(f->target->model("LPTIM1"));
    REQUIRE(source != nullptr);
    return source->level("lptim1_out");
  }

  [[nodiscard]] auto saved() const -> std::vector<std::byte>
  {
    auto out = std::vector<std::byte>{};
    f->target->model("LPTIM1")->save(out);
    return out;
  }

  void settle_values(std::uint32_t compare, std::uint32_t reload, std::uint32_t level = 0) const
  {
    write(lptim1 + arr, reload);
    write(lptim1 + cmp, compare);
    idle_to(now_ps() + (4 * cycle << level));
    write(lptim1 + icr, cmpok | arrok);
  }

  [[nodiscard]] auto started(
      std::uint32_t compare,
      std::uint32_t reload,
      std::uint32_t mode   = cntstrt,
      std::uint32_t config = 0,
      std::uint32_t irqs   = 0) const -> std::uint64_t
  {
    write(lptim1 + cfgr, config);
    write(lptim1 + ier, irqs);
    write(lptim1 + cr, enable);
    idle_to(now_ps() + 300 * cycle);
    settle_values(compare, reload, (config >> 9) & 7);
    auto const at = now_ps();
    write(lptim1 + cr, enable | mode);
    return at;
  }
};

struct firmware_run
{
  std::unique_ptr<stm32_fixture>      f;
  std::vector<std::uint64_t>          compares;
  std::vector<std::uint64_t>          reloads;
  std::vector<core::intercept_handle> hooks;

  explicit firmware_run(std::string_view entry)
  {
    f = std::make_unique<stm32_fixture>(l476rc(), lptim_ll, popcorn::testing::stm32_options());
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{1'000'000}, .until = sym(lptim_ll, "main")})
            .reason
        == stop_reason::address);
    f->set("pc", sym(lptim_ll, entry));
    record("on_compare", compares);
    record("on_reload", reloads);
  }

  void record(std::string_view symbol, std::vector<std::uint64_t>& into)
  {
    hooks.push_back(
        f->target->add_intercept(sym(lptim_ll, symbol), [&into](core::intercept_call const& c) {
          into.push_back(c.target().virtual_clock().time().ps);
          return core::intercept_result::proceed();
        }));
  }

  [[nodiscard]] auto started() const -> std::uint64_t
  {
    auto const stopped = f->run_to_stop(
        {.max_instructions = icount{1'000'000}, .until = sym(lptim_ll, "on_started")});
    REQUIRE(stopped.reason == stop_reason::address);
    return f->target->virtual_clock().time().ps;
  }

  [[nodiscard]] auto finish() const -> std::vector<std::uint32_t>
  {
    auto const stopped = f->run_to_stop({.max_instructions = icount{1'000'000}});
    CAPTURE(stopped.detail);
    REQUIRE(stopped.reason == stop_reason::user);
    return f->log();
  }
};

auto gaps(std::vector<std::uint64_t> const& at) -> std::vector<std::uint64_t>
{
  auto out = std::vector<std::uint64_t>{};
  for(std::size_t index = 1; index < at.size(); ++index)
  {
    out.push_back(at[index] - at[index - 1]);
  }
  return out;
}

TEST_CASE("ES0250 2.18.3: CMPM is due one kernel clock after CNT reaches CMP, CMP 6 ARR 10")
{
  rig        r;
  auto const t = r.started(6, 10);
  CHECK(r.pending() == t + 3 * cycle + 6 * cycle + cycle);
}

TEST_CASE(
    "RM0351 34.4.5: with PRESC 3 ARRM is due 8 kernel clocks per count, plus the ES0250 "
    "2.18.3 clock unprescaled, inferred")
{
  rig        r;
  auto const t = r.started(20, 10, cntstrt, presc(3));
  CHECK(r.pending() == t + start_delay(3) + 10 * 8 * cycle + cycle);
}

TEST_CASE("RM0351 34.4.6 note: CNT reads 0 until 3 kernel clocks after CNTSTRT, then counts")
{
  rig        r;
  auto const t = r.started(20, 30);
  r.idle_to(t + 3 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(t + 4 * cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
  r.idle_to(t + 13 * cycle);
  CHECK(r.read(lptim1 + cnt) == 10);
}

TEST_CASE(
    "RM0351 34.4.12: a CNTSTRT written at the ENABLE instant starts 2.5 prescaled clocks later, "
    "the two clocks after ENABLE never bind, inferred")
{
  rig r;
  r.write(lptim1 + cfgr, presc(2));
  r.write(lptim1 + cr, enable);
  auto const t = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  CHECK(r.pending() == t + start_delay(2) + cycle);
}

TEST_CASE("RM0351 34.4.10: CMPOK sets 3 kernel clocks after the CMP write at PRESC 0, measured")
{
  rig r;
  r.write(lptim1 + cr, enable);
  auto const t = r.now_ps();
  r.write(lptim1 + cmp, 5);
  CHECK(r.pending() == t + 3 * cycle);
  r.idle_to(t + 2 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpok) == 0);
  r.idle_to(t + 3 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpok) == cmpok);
  CHECK(r.read(lptim1 + cmp) == 5);
}

TEST_CASE("RM0351 34.4.10: with PRESC 0 an ARR write while counting applies at ARROK, CNT goes on")
{
  rig        r;
  auto const t = r.started(20, 10);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 25 * cycle);
  REQUIRE(r.read(lptim1 + cnt) == 3);
  r.write(lptim1 + icr, cmpm | arrm);
  r.write(lptim1 + arr, 20);
  r.idle_to(a + 28 * cycle);
  CHECK(r.read(lptim1 + cnt) == 6);
  CHECK((r.read(lptim1 + isr) & arrok) == arrok);
  CHECK(r.pending() == a + 42 * cycle + cycle);
}

TEST_CASE("inferred: a CMPOK or ARROK at or after a counter tick keeps that tick's CMPM and ARRM")
{
  for(auto const& [written, value, flag, from] : {
          std::tuple{arr, 12u, cmpm, 3u},
          std::tuple{arr, 10u, cmpm, 4u},
          std::tuple{cmp, 20u, arrm, 7u},
          std::tuple{cmp, 20u, arrm, 8u},
  })
  {
    CAPTURE(written);
    CAPTURE(from);
    rig        r;
    auto const t     = r.started(flag == cmpm ? 6 : 20, 10);
    auto const a     = t + 3 * cycle;
    auto const match = a + (flag == cmpm ? 7 : 11) * cycle;
    r.idle_to(a + from * cycle);
    r.write(lptim1 + written, value);
    auto const ok = a + (from + 3) * cycle;
    r.idle_to(ok);
    if(ok < match)
    {
      CHECK(r.pending() == match);
      r.idle_to(match);
    }
    CHECK((r.read(lptim1 + isr) & flag) == flag);
    r.write(lptim1 + icr, flag);
    CHECK((r.read(lptim1 + isr) & flag) == 0);
    if(value == 12)
    {
      r.idle_to(a + 19 * cycle);
      CHECK((r.read(lptim1 + isr) & cmpm) == 0);
      r.idle_to(a + 20 * cycle);
      CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
    }
  }
}

TEST_CASE("inferred: a CMP applied on the tick of its value matches one period later")
{
  rig        r;
  auto const t = r.started(6, 10);
  auto const a = t + 3 * cycle;
  r.idle_to(a);
  r.write(lptim1 + cmp, 3);
  r.idle_to(a + 5 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(a + 15 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("RM0351 34.6: LPTIM1_IRQn rises at the CMPM due with no register read in between")
{
  rig        r;
  auto const t   = r.started(6, 10, cntstrt, 0, cmpm);
  auto const due = t + 10 * cycle;
  REQUIRE(r.pending() == due);
  r.idle_to(due - cycle);
  CHECK((r.read(ispr2) & lptim1_irq) == 0);
  r.idle_to(due);
  CHECK((r.read(ispr2) & lptim1_irq) == lptim1_irq);
  r.write(lptim1 + icr, cmpm);
  r.write(ispr2 - 0x100 + 0x180, lptim1_irq);
  CHECK((r.read(ispr2) & lptim1_irq) == 0);
}

TEST_CASE("RM0351 34.6 note: an IER bit set after its flag raises no IRQ")
{
  rig        r;
  auto const t = r.started(6, 10);
  r.idle_to(t + 12 * cycle);
  REQUIRE((r.read(lptim1 + isr) & cmpm) == cmpm);
  r.write(lptim1 + cr, 0);
  r.write(lptim1 + ier, cmpm);
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(r.now_ps() + 30 * cycle);
  CHECK((r.read(ispr2) & lptim1_irq) == 0);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE(
    "checklist 53 policy: IER, CFGR and OR writes with ENABLE 1 are kept out, logged once, "
    "RM0351 34.4.12")
{
  for(auto const at : {ier, cfgr, option})
  {
    CAPTURE(at);
    rig r;
    r.write(lptim1 + cr, enable);
    r.write(lptim1 + at, 1);
    r.write(lptim1 + at, 2);
    CHECK(r.read(lptim1 + at) == 0);
    CHECK(r.warnings("with CR.ENABLE 1: the register keeps its value") == 1);
    rig strict{true};
    strict.write(lptim1 + cr, enable);
    CHECK_THROWS_AS(
        static_cast<void>(strict.f->target->mem().write(lptim1 + at, 4, 1)), popcorn::model_error);
    CHECK(strict.read(lptim1 + at) == 0);
    strict.write(lptim1 + cr, 0);
    strict.write(lptim1 + at, 1);
    CHECK(strict.read(lptim1 + at) == 1);
  }
}

TEST_CASE(
    "checklist 53 policy: CMP and ARR writes with ENABLE 0 are kept out, logged once, "
    "RM0351 34.7.6 and 34.7.7")
{
  for(auto const at : {cmp, arr})
  {
    CAPTURE(at);
    rig        r;
    auto const reset = r.read(lptim1 + at);
    r.write(lptim1 + at, 7);
    r.write(lptim1 + at, 8);
    CHECK(r.read(lptim1 + at) == reset);
    CHECK(r.warnings("write with CR.ENABLE 0: the register keeps its value") == 1);
    rig strict{true};
    CHECK_THROWS_AS(
        static_cast<void>(strict.f->target->mem().write(lptim1 + at, 4, 7)), popcorn::model_error);
    CHECK(strict.read(lptim1 + at) == reset);
  }
}

TEST_CASE(
    "inferred: a second CMP write two kernel clocks after the first replaces the value, logged "
    "once, RM0351 34.4.10")
{
  rig r;
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + cmp, 4);
  r.idle_to(r.now_ps() + 2 * cycle);
  r.write(lptim1 + cmp, 5);
  CHECK(r.warnings("before its OK flag") == 1);
  r.idle_to(r.now_ps() + 4 * cycle);
  CHECK(r.read(lptim1 + cmp) == 5);
  rig strict{true};
  strict.write(lptim1 + cr, enable);
  strict.write(lptim1 + cmp, 4);
  strict.idle_to(strict.now_ps() + 2 * cycle);
  CHECK_THROWS_AS(
      static_cast<void>(strict.f->target->mem().write(lptim1 + cmp, 4, 5)), popcorn::model_error);
  CHECK(strict.read(lptim1 + cmp) == 4);
}

TEST_CASE("checklist 27: an ICR write at the CMPM due time leaves CMPM 0 until the next match")
{
  rig        r;
  auto const t   = r.started(6, 10);
  auto const due = t + 10 * cycle;
  r.idle_to(due);
  REQUIRE(r.now_ps() == due);
  r.write(lptim1 + icr, cmpm);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(due + 10 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(due + 11 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("RM0351 34.4.7: SNGSTRT counts once to ARR, sets ARRM once and stops at 0")
{
  rig        r;
  auto const t = r.started(2, 5, sngstrt, presc(1));
  auto const a = t + start_delay(1);
  r.idle_to(a + 11 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  CHECK(r.pending() == a + 12 * cycle);
  r.write(lptim1 + icr, cmpm | arrm);
  r.idle_to(a + 80 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & (cmpm | arrm)) == 0);
  CHECK(r.pending() == std::nullopt);
  auto const again = r.now_ps();
  r.write(lptim1 + cr, enable | sngstrt);
  r.idle_to(again + start_delay(1) + 4 * cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
}

TEST_CASE("inferred: an OK on the ARR tick or the wrap of a one-shot run keeps ARRM and the stop")
{
  for(auto const& [written, value, from] : {
          std::tuple{cmp, 2u, 2u},
          std::tuple{cmp, 2u, 3u},
          std::tuple{arr, 7u, 3u},
          std::tuple{cmp, 4u, 3u},
  })
  {
    CAPTURE(written);
    CAPTURE(from);
    rig        r;
    auto const t = r.started(2, 5, sngstrt);
    auto const a = t + 3 * cycle;
    r.idle_to(a + from * cycle);
    if(value == 4)
    {
      r.write(lptim1 + icr, cmpm);
    }
    r.write(lptim1 + written, value);
    r.idle_to(a + 6 * cycle);
    CHECK((r.read(lptim1 + isr) & arrm) == arrm);
    CHECK((r.read(lptim1 + isr) & cmpm) == (value == 4 ? 0 : cmpm));
    r.write(lptim1 + icr, cmpm | arrm);
    r.idle_to(a + 30 * cycle);
    CHECK(r.read(lptim1 + cnt) == 0);
    CHECK((r.read(lptim1 + isr) & (cmpm | arrm)) == 0);
    CHECK(r.pending() == std::nullopt);
  }
}

TEST_CASE("checklist 31: an LPTIM1RST pulse resets the registers and withdraws the pending event")
{
  rig        r;
  auto const t = r.started(6, 10, cntstrt, 0, cmpm);
  auto const a = t + 3 * cycle;
  REQUIRE(r.pending() == a + 7 * cycle);
  r.idle_to(a + 2 * cycle);
  r.write(apb1rstr1, 1u << 31);
  r.write(apb1rstr1, 0);
  CHECK(r.pending() == std::nullopt);
  CHECK(r.read(lptim1 + cr) == 0);
  CHECK(r.read(lptim1 + cmp) == 0);
  CHECK(r.read(lptim1 + arr) == 1);
  CHECK(r.read(lptim1 + ier) == 0);
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + arr, 10);
  r.write(lptim1 + cmp, 2);
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + icr, cmpok | arrok);
  auto const s = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(a + 8 * cycle);
  CHECK(r.read(lptim1 + isr) == 0);
  CHECK(r.pending() == s + 6 * cycle);
  r.idle_to(s + 6 * cycle);
  CHECK(r.read(lptim1 + isr) == cmpm);
  CHECK((r.read(ispr2) & lptim1_irq) == 0);
}

TEST_CASE("RM0351 6.4.13 and 6.4.14: LPTIM1RST and LPTIM2RST each reset only their own LPTIM")
{
  for(auto const& [unit, base, reset, bit] : {
          std::tuple{std::string_view{"LPTIM1"}, lptim1, apb1rstr1, 1u << 31},
          std::tuple{std::string_view{"LPTIM2"}, lptim2, apb1rstr2, 1u << 5 },
  })
  {
    CAPTURE(unit);
    rig r;
    for(auto const at : {lptim1, lptim2})
    {
      r.write(at + cr, enable);
      r.write(at + cmp, 5);
    }
    auto const other = base == lptim1 ? lptim2 : lptim1;
    REQUIRE(r.pending(unit).has_value());
    r.write(reset, bit);
    r.write(reset, 0);
    CHECK(r.pending(unit) == std::nullopt);
    CHECK(r.read(base + cr) == 0);
    CHECK(r.read(base + cmp) == 0);
    CHECK(r.read(other + cr) == enable);
    CHECK(r.read(other + cmp) == 5);
    r.idle_to(r.now_ps() + 4 * cycle);
    CHECK(r.read(base + isr) == 0);
    CHECK(r.read(other + isr) == cmpok);
  }
}

TEST_CASE("inferred: a PCLK1 rate change keeps CNT and the tick's elapsed kernel clocks")
{
  rig        r;
  auto const t = r.started(5, 100, cntstrt, presc(2));
  auto const x = t + start_delay(2) + 10 * cycle;
  r.idle_to(x);
  REQUIRE(r.read(lptim1 + cnt) == 2);
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  CHECK(r.pending() == x + 22 * cycle);
  r.idle_to(x + 3 * cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
  r.idle_to(x + 4 * cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
  r.idle_to(x + 22 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("inferred: a CMPM in its delay at a PCLK1 rate change sets one new kernel clock later")
{
  rig        r;
  auto const t = r.started(2, 100, cntstrt, presc(2));
  auto const x = t + start_delay(2) + 8 * cycle;
  r.idle_to(x);
  REQUIRE(r.read(lptim1 + cnt) == 2);
  REQUIRE((r.read(lptim1 + isr) & cmpm) == 0);
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  CHECK(r.pending() == x + 2 * cycle);
  r.idle_to(x + 2 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

auto started_at_half_pclk1(rig const& r, std::uint32_t compare) -> std::uint64_t
{
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
  r.write(lptim1 + arr, 100);
  r.write(lptim1 + cmp, compare);
  r.idle_to(r.now_ps() + 8 * cycle);
  r.write(lptim1 + icr, cmpok | arrok);
  auto const t = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  return t;
}

TEST_CASE("inferred: a rate drop in the start's first tick keeps CMPM of count 0, no stale floor")
{
  rig        r;
  auto const t = started_at_half_pclk1(r, 0);
  CHECK(r.pending() == t + 8 * cycle);
  r.idle_to(t + 7 * cycle);
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (7u << 8));
  CHECK(r.pending() == t + 15 * cycle);
  r.idle_to(t + 15 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("inferred: a rate rise after a CMP applied on its tick keeps CMPM a period later")
{
  rig        r;
  auto const t = started_at_half_pclk1(r, 6);
  auto const a = t + 6 * cycle;
  r.idle_to(a + 4 * cycle);
  r.write(lptim1 + cmp, 5);
  r.idle_to(a + 11 * cycle);
  REQUIRE(r.read(lptim1 + cnt) == 5);
  REQUIRE((r.read(lptim1 + isr) & cmpok) == cmpok);
  r.write(rcc_cfgr, r.read(rcc_cfgr) & ~(7u << 8));
  CHECK(r.pending() > a + 100 * cycle);
  r.idle_to(a + 14 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
}

TEST_CASE(
    "inferred: an OK on the one-shot wrap stops there, a later rate change leaves CNT 0 and "
    "nothing pending")
{
  rig        r;
  auto const t = r.started(2, 5, sngstrt, presc(2));
  auto const a = t + start_delay(2);
  r.idle_to(a + 24 * cycle - ok_delay(2));
  r.write(lptim1 + cmp, 3);
  r.idle_to(a + 25 * cycle);
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  CHECK((r.read(lptim1 + isr) & (arrm | cmpok)) == (arrm | cmpok));
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.pending() == std::nullopt);
  r.idle_to(a + 60 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("inferred: a stopped kernel clock freezes CNT and a pending CMPOK, both resume")
{
  rig        r;
  auto const t = r.started(30, 100);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + cmp, 40);
  r.idle_to(a + 6 * cycle);
  r.write(apb1enr1, 0);
  r.idle_to(a + 50 * cycle);
  CHECK(r.read(lptim1 + cnt) == 6);
  CHECK((r.read(lptim1 + isr) & cmpok) == 0);
  CHECK(r.pending() == std::nullopt);
  r.write(apb1enr1, 1u << 31);
  r.idle_to(a + 51 * cycle);
  CHECK(r.read(lptim1 + cnt) == 7);
  CHECK((r.read(lptim1 + isr) & cmpok) == 0);
  r.idle_to(a + 52 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpok) == cmpok);
}

TEST_CASE("RM0351 34.3 Table 216: LPTIM2 has no CFGR.ENC, bit 24 reads 0, LPTIM1 keeps it")
{
  rig r;
  r.write(lptim1 + cfgr, 1u << 24);
  r.write(lptim2 + cfgr, 1u << 24);
  CHECK(r.read(lptim1 + cfgr) == 1u << 24);
  CHECK(r.read(lptim2 + cfgr) == 0);
  r.write(lptim2 + option, 3);
  CHECK(r.read(lptim2 + option) == 3);
}

TEST_CASE("checklist 39: LPTIM1 needs CFGR.ENC")
{
  auto       desc  = l476rc();
  auto const found = std::ranges::find(
      desc.peripherals, std::string_view{"LPTIM1"}, &popcorn::peripheral_desc::name);
  REQUIRE(found != desc.peripherals.end());
  auto owner =
      std::ranges::find(found->registers, std::string_view{"CFGR"}, &popcorn::register_desc::name);
  REQUIRE(owner != found->registers.end());
  REQUIRE(std::erase_if(owner->fields, [](auto const& one) { return one.name == "ENC"; }) == 1);
  CHECK_THROWS_AS(rig(false, desc), popcorn::config_error);
}

TEST_CASE("a snapshot mid period restores the model state and its pending event")
{
  rig        r;
  auto const t = r.started(6, 10);
  r.idle_to(t + 12 * cycle);
  r.write(lptim1 + icr, cmpm);
  r.idle_to(t + 15 * cycle);
  auto const saved = r.f->target->snapshot();
  rig        other;
  other.f->target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(other.saved() == r.saved());
  CHECK(other.pending() == r.pending());
  CHECK((other.read(lptim1 + isr) & cmpm) == 0);
  for(auto const* one : {&r, &other})
  {
    CHECK(one->read(lptim1 + cnt) == 1);
    one->idle_to(t + 22 * cycle);
    CHECK(one->read(lptim1 + isr) == (cmpm | arrm));
  }
}

TEST_CASE("a machine reset gives ARR 1, the counter then wraps at 1")
{
  rig r;
  static_cast<void>(r.started(6, 10));
  r.f->target->reset();
  r.f->set("pc", sym(firmware, "idle"));
  r.write(apb1enr1, 1u << 31);
  CHECK(r.read(lptim1 + arr) == 1);
  CHECK(r.read(lptim1 + isr) == 0);
  CHECK(r.pending() == std::nullopt);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 4 * cycle);
  auto const t = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(t + 4 * cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
  r.idle_to(t + 5 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("a machine reset after PPRE1 /2 takes the reset kernel rate, CMPM on the 4 MHz count")
{
  rig r;
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  static_cast<void>(r.started(6, 10));
  r.f->target->reset();
  r.f->set("pc", sym(firmware, "idle"));
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + arr, 10);
  r.write(lptim1 + cmp, 6);
  CHECK(r.pending() == std::nullopt);
  r.idle_to(r.now_ps() + 20 * cycle);
  CHECK(r.read(lptim1 + isr) == 0);
  auto const e = r.now_ps();
  r.write(apb1enr1, 1u << 31);
  CHECK(r.pending() == e + 3 * cycle);
  r.idle_to(e + 4 * cycle);
  CHECK(r.read(lptim1 + isr) == (cmpok | arrok));
  r.write(lptim1 + icr, cmpok | arrok);
  auto const t = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  CHECK(r.pending() == t + 3 * cycle + 6 * cycle + cycle);
  r.idle_to(t + 10 * cycle);
  CHECK(r.read(lptim1 + isr) == cmpm);
}

TEST_CASE("checklist 53: each CFGR and OR function the model lacks logs once, raises under strict")
{
  for(auto const& [at, bits] : std::vector<std::pair<address, std::uint32_t>>{
          {cfgr,   1u << 17 | 1u << 13},
          {cfgr,   1u << 17 | 7u << 13},
          {cfgr,   1u << 23 | presc(1)},
          {cfgr,   1u << 23 | 3u << 1 },
          {cfgr,   1u | 2u << 1       },
          {cfgr,   1u << 23 | 1u << 3 },
          {cfgr,   1u << 24 | 1u      },
          {option, 1u << 0            }
  })
  {
    CAPTURE(at);
    CAPTURE(bits);
    rig r;
    r.write(lptim1 + at, bits);
    r.write(lptim1 + cr, enable);
    r.write(lptim1 + cr, enable | cntstrt);
    r.write(lptim1 + cr, enable);
    r.write(lptim1 + cr, 0);
    r.write(lptim1 + cr, enable);
    r.write(lptim1 + cr, enable | cntstrt);
    CHECK(r.warnings("at a counter start: not modelled") == 1);
    rig strict{true};
    strict.write(lptim1 + at, bits);
    strict.write(lptim1 + cr, enable);
    CHECK_THROWS_AS(
        static_cast<void>(strict.f->target->mem().write(lptim1 + cr, 4, enable | cntstrt)),
        popcorn::model_error);
    CHECK(strict.pending() == std::nullopt);
  }
}

TEST_CASE("RM0351 34.4.10: with PRELOAD 1 a CMP write while counting applies at the next wrap")
{
  rig        r;
  auto const t = r.started(2, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cmp, 6);
  r.idle_to(a + 4 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpok) == cmpok);
  r.write(lptim1 + icr, cmpm | cmpok);
  CHECK(r.pending() == a + 11 * cycle);
  r.idle_to(a + 11 * cycle);
  CHECK(r.pending() == a + 18 * cycle);
  r.idle_to(a + 17 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(a + 18 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("RM0351 34.4.10: with PRELOAD 1 an ARR write while counting applies at the next wrap")
{
  rig        r;
  auto const t = r.started(0, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 2 * cycle);
  r.write(lptim1 + arr, 15);
  r.idle_to(a + 11 * cycle);
  CHECK((r.read(lptim1 + isr) & (arrm | arrok)) == (arrm | arrok));
  r.write(lptim1 + icr, arrm | arrok);
  CHECK(r.pending() == a + 27 * cycle);
  r.idle_to(a + 26 * cycle);
  CHECK(r.read(lptim1 + cnt) == 15);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
}

TEST_CASE("RM0351 34.4.10: with PRELOAD 1 a CMP write applies at its OK before the start")
{
  rig r;
  r.write(lptim1 + cfgr, preload);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
  r.settle_values(5, 10);
  auto const t = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  CHECK(r.pending() == t + 3 * cycle + 5 * cycle + cycle);
}

TEST_CASE("inferred: with PRELOAD 1 a second CMP write waits for its own OK and wrap")
{
  rig        r;
  auto const t = r.started(2, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cmp, 6);
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + icr, cmpm | cmpok);
  r.idle_to(a + 9 * cycle);
  r.write(lptim1 + cmp, 8);
  r.idle_to(a + 17 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(a + 18 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  r.write(lptim1 + icr, cmpm | cmpok);
  r.idle_to(a + 30 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(a + 31 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("inferred: with PRELOAD 1 a second ARR write waits for its own OK and wrap")
{
  rig        r;
  auto const t = r.started(0, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + arr, 12);
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + icr, arrok);
  r.idle_to(a + 9 * cycle);
  r.write(lptim1 + arr, 15);
  r.idle_to(a + 12 * cycle);
  r.write(lptim1 + icr, arrm | arrok);
  r.idle_to(a + 23 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  r.idle_to(a + 24 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  r.write(lptim1 + icr, arrm);
  r.idle_to(a + 39 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  r.idle_to(a + 40 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
}

TEST_CASE("checklist 64: with PRELOAD 1 a CMP write in the third period applies at its next wrap")
{
  for(auto const written : {23u, 30u})
  {
    CAPTURE(written);
    rig        r;
    auto const t = r.started(2, 10, cntstrt, preload);
    auto const a = t + 3 * cycle;
    r.idle_to(a + written * cycle);
    r.write(lptim1 + cmp, 6);
    r.idle_to(a + (written + 4) * cycle);
    r.write(lptim1 + icr, cmpm | cmpok);
    r.idle_to(a + 39 * cycle);
    CHECK((r.read(lptim1 + isr) & cmpm) == 0);
    r.idle_to(a + 40 * cycle);
    CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  }
}

TEST_CASE("checklist 64: with PRELOAD 1 an ARR write in the third period applies at its next wrap")
{
  rig        r;
  auto const t = r.started(0, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 23 * cycle);
  r.write(lptim1 + arr, 15);
  r.idle_to(a + 27 * cycle);
  r.write(lptim1 + icr, arrm | arrok);
  r.idle_to(a + 33 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  r.write(lptim1 + icr, arrm);
  r.idle_to(a + 48 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  r.idle_to(a + 49 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
}

TEST_CASE("inferred: with PRELOAD 1 an OK in the start latency waits for the first wrap")
{
  rig r;
  r.write(lptim1 + cfgr, preload);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
  r.settle_values(0, 10);
  auto const w = r.now_ps();
  r.write(lptim1 + cmp, 5);
  r.idle_to(w + cycle);
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(w + 5 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  r.write(lptim1 + icr, cmpm | cmpok);
  r.idle_to(w + 20 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(w + 21 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("inferred: with PRELOAD 1 and ARR preloaded, a CMP OK on the wrap applies there too")
{
  rig        r;
  auto const t = r.started(2, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + arr, 10);
  r.idle_to(a + 4 * cycle);
  r.write(lptim1 + icr, cmpm);
  r.idle_to(a + 8 * cycle);
  r.write(lptim1 + cmp, 6);
  r.idle_to(a + 17 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(a + 18 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("inferred: a CNTSTRT due on the one-shot wrap restarts with the preloaded CMP")
{
  rig        r;
  auto const t = r.started(2, 5, sngstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cmp, 0);
  r.idle_to(a + 3 * cycle);
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + icr, cmpm | cmpok);
  r.idle_to(a + 6 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(a + 7 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  r.idle_to(a + 9 * cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
}

TEST_CASE("inferred: ENABLE 0 applies a CMP value waiting for the wrap with PRELOAD 1")
{
  rig        r;
  auto const t = r.started(2, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cmp, 6);
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + cr, 0);
  r.write(lptim1 + icr, cmpm | cmpok);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 4 * cycle);
  auto const s = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  CHECK(r.pending() == s + 3 * cycle + 6 * cycle + cycle);
}

TEST_CASE(
    "RM0351 34.4.7: SNGSTRT while counting continuously stops at the wrap after the switch, its "
    "latency inferred")
{
  for(auto const& [written, stop] : {
          std::tuple{1u, 6u },
          std::tuple{4u, 12u},
  })
  {
    CAPTURE(written);
    rig        r;
    auto const t = r.started(0, 5);
    auto const a = t + 3 * cycle;
    r.idle_to(a + written * cycle);
    r.write(lptim1 + cr, enable | sngstrt);
    CHECK(r.pending() == a + std::min(written + 3, 6u) * cycle);
    r.idle_to(a + (written + 3) * cycle);
    CHECK(r.pending() == a + stop * cycle);
    r.idle_to(a + (stop - 1) * cycle);
    CHECK(r.read(lptim1 + cnt) == 5);
    r.idle_to(a + (stop + 2) * cycle);
    CHECK(r.read(lptim1 + cnt) == 0);
    CHECK(r.pending() == std::nullopt);
  }
}

TEST_CASE("RM0351 34.4.7: CNTSTRT in one-shot mode keeps the counter going past the wrap")
{
  rig        r;
  auto const t = r.started(0, 5, sngstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(a + 4 * cycle);
  CHECK(r.pending() == a + 6 * cycle);
  r.idle_to(a + 20 * cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
}

TEST_CASE("inferred: a CNTSTRT reaching a counter the one-shot wrap stopped starts it")
{
  rig        r;
  auto const t = r.started(0, 5, sngstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(a + 7 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.pending() == a + 8 * cycle);
  r.idle_to(a + 10 * cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
  r.idle_to(a + 20 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("inferred: CNTSTRT while counting continuously is discarded, no restart, no warning")
{
  rig        r;
  auto const t = r.started(0, 5);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cr, enable | cntstrt);
  CHECK(r.pending() == a + 6 * cycle);
  r.idle_to(a + 3 * cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
  CHECK(r.logged.empty());
}

TEST_CASE("inferred: a kernel rate change keeps the kernel clocks left before a mode switch")
{
  rig        r;
  auto const t = r.started(20, 100);
  auto const x = t + 4 * cycle;
  r.idle_to(x);
  r.write(lptim1 + cr, enable | sngstrt);
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  CHECK(r.pending() == x + 6 * cycle);
}

TEST_CASE("inferred: a SNGSTRT written with the kernel clock stopped lands 3 clocks after it runs")
{
  rig        r;
  auto const t = r.started(0, 5);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(apb1enr1, 0);
  r.write(lptim1 + cr, enable | sngstrt);
  r.idle_to(a + 10 * cycle);
  CHECK(r.pending() == std::nullopt);
  auto const e = r.now_ps();
  r.write(apb1enr1, 1u << 31);
  CHECK(r.pending() == e + 3 * cycle);
  r.idle_to(e + 6 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.pending() == std::nullopt);
}

TEST_CASE(
    "checklist 53 policy: a second CNTSTRT or SNGSTRT before the switch replaces it, inferred")
{
  rig        r;
  auto const t = r.started(0, 5);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cr, enable | sngstrt);
  r.write(lptim1 + cr, enable | cntstrt);
  r.write(lptim1 + cr, enable | cntstrt);
  CHECK(r.warnings("before the previous one reaches the counter") == 1);
  r.idle_to(a + 20 * cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
  rig        strict{true};
  auto const s = strict.started(0, 5);
  strict.idle_to(s + 4 * cycle);
  strict.write(lptim1 + cr, enable | sngstrt);
  CHECK_THROWS_AS(
      static_cast<void>(strict.f->target->mem().write(lptim1 + cr, 4, enable | cntstrt)),
      popcorn::model_error);
}

TEST_CASE("ES0250 2.18.3: lptim1_out rises one kernel clock after CMP and falls after ARR")
{
  for(auto const scale : {1u, 2u})
  {
    CAPTURE(scale);
    rig        r{false, l476rc(), true};
    auto const t = r.started(2, 5, cntstrt, presc(scale == 1 ? 0 : 1));
    auto const a = t + start_delay(scale == 1 ? 0 : 1);
    auto const k = std::uint64_t{scale} * cycle;
    r.idle_to(a + 12 * k + 2 * cycle);
    CHECK(r.probe->pulses == std::vector{a + 2 * k + cycle, a + 8 * k + cycle});
    CHECK(r.probe->falls == std::vector{a + 5 * k + cycle, a + 11 * k + cycle});
  }
}

TEST_CASE("RM0351 34.4.9: WAVPOL inverts lptim1_out at once, also with ENABLE 0")
{
  rig        r{false, l476rc(), true};
  auto const x = r.now_ps();
  r.write(lptim1 + cfgr, wavpol);
  CHECK(r.probe->pulses == std::vector{x});
  CHECK(r.out_level() == true);
  r.idle_to(x + 2 * cycle);
  r.write(lptim1 + cfgr, 0);
  CHECK(r.probe->falls == std::vector{x + 2 * cycle});
  CHECK(r.out_level() == false);
  r.probe->pulses.clear();
  r.probe->falls.clear();
  auto const t = r.started(2, 5, cntstrt, wavpol);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 7 * cycle);
  CHECK(r.probe->falls == std::vector{a + 3 * cycle});
  CHECK(r.probe->pulses.size() == 2);
  CHECK(r.probe->pulses.back() == a + 6 * cycle);
}

TEST_CASE(
    "RM0351 34.4.9: one-pulse falls at ARR, set-once keeps its level and discards a restart, "
    "the software restart inferred")
{
  for(auto const config : {0u, wave})
  {
    CAPTURE(config);
    rig        r{false, l476rc(), true};
    auto const t = r.started(2, 5, sngstrt, config);
    auto const a = t + 3 * cycle;
    r.idle_to(a + 20 * cycle);
    CHECK(r.probe->pulses == std::vector{a + 3 * cycle});
    CHECK(r.probe->falls.size() == (config == wave ? 0u : 1u));
    CHECK(r.out_level() == (config == wave));
    CHECK(r.read(lptim1 + cnt) == 0);
    r.write(lptim1 + cr, enable | sngstrt);
    r.idle_to(a + 25 * cycle);
    CHECK(r.read(lptim1 + cnt) == (config == wave ? 0u : 2u));
    r.idle_to(a + 30 * cycle);
    CHECK(r.probe->pulses.size() == (config == wave ? 1u : 2u));
    if(config == wave)
    {
      auto const x = r.now_ps();
      r.write(lptim1 + cr, 0);
      CHECK(r.probe->falls == std::vector{x});
    }
  }
}

TEST_CASE("inferred: set-once latches lptim1_out with no sink listening and CMPM already set")
{
  rig r;
  static_cast<void>(r.started(2, 5));
  r.idle_to(r.now_ps() + 20 * cycle);
  REQUIRE((r.read(lptim1 + isr) & (cmpm | arrm)) == (cmpm | arrm));
  r.write(lptim1 + cr, 0);
  r.write(lptim1 + cfgr, wave);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 4 * cycle);
  auto const t = r.now_ps();
  r.write(lptim1 + cr, enable | sngstrt);
  r.idle_to(t + 30 * cycle);
  CHECK(r.out_level() == true);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("inferred: ENABLE 0 drops lptim1_out at the write")
{
  rig        r{false, l476rc(), true};
  auto const t = r.started(2, 5, cntstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 4 * cycle);
  auto const x = r.now_ps();
  r.write(lptim1 + cr, 0);
  r.idle_to(x + 5 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.probe->falls == std::vector{x});
}

TEST_CASE("inferred: an LPTIM1RST pulse drops a high lptim1_out at the write")
{
  rig        r{false, l476rc(), true};
  auto const t = r.started(2, 5, cntstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 4 * cycle);
  auto const x = r.now_ps();
  r.write(apb1rstr1, 1u << 31);
  r.write(apb1rstr1, 0);
  CHECK(r.probe->falls == std::vector{x});
  CHECK(r.out_level() == false);
}

TEST_CASE("each LPTIM drives its own output signal")
{
  rig r;
  for(auto const& [unit, own, other] : {
          std::tuple{"LPTIM1", "lptim1_out", "lptim2_out"},
          std::tuple{"LPTIM2", "lptim2_out", "lptim1_out"},
  })
  {
    CAPTURE(unit);
    auto* const source = dynamic_cast<stm32::trigger_source*>(r.f->target->model(unit));
    REQUIRE(source != nullptr);
    CHECK(source->produces(own));
    CHECK_FALSE(source->produces(other));
  }
}

TEST_CASE("a sink that starts listening after a long span sees edges from then on only")
{
  rig r{false, l476rc(), true};
  r.probe->listen(false);
  auto const t = r.started(2, 5, cntstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 6000 * cycle + cycle);
  r.probe->listening = true;
  CHECK(r.read(lptim1 + cnt) == 1);
  CHECK(r.probe->pulses.empty());
  CHECK(r.probe->falls.empty());
  r.idle_to(a + 6012 * cycle);
  CHECK(r.probe->pulses == std::vector{a + 6003 * cycle, a + 6009 * cycle});
  CHECK(r.probe->falls == std::vector{a + 6006 * cycle, a + 6012 * cycle});
}

TEST_CASE("a snapshot restored under a listening sink gives it the next lptim1_out edges")
{
  rig        r{false, l476rc(), true};
  auto const t = r.started(2, 5, cntstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 4 * cycle);
  auto const saved = r.f->target->snapshot();
  rig        other{false, l476rc(), true};
  other.probe->listen(false);
  other.f->target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  other.probe->listening = true;
  other.idle_to(a + 13 * cycle);
  CHECK(other.probe->pulses == std::vector{a + 9 * cycle});
  CHECK(other.probe->falls == std::vector{a + 6 * cycle, a + 12 * cycle});
}

TEST_CASE("inferred: CMP equal to ARR keeps lptim1_out inactive")
{
  rig        r{false, l476rc(), true};
  auto const t = r.started(5, 5, cntstrt);
  r.idle_to(t + 30 * cycle);
  CHECK((r.read(lptim1 + isr) & (cmpm | arrm)) == (cmpm | arrm));
  CHECK(r.probe->pulses.empty());
  CHECK(r.out_level() == false);
}

TEST_CASE("RM0351 34.4.6 note: LL firmware on LSI, CMPM 19 ticks after CNTSTRT, then every 32")
{
  firmware_run run{"lptim1_continuous"};
  auto const   started = run.started();
  CHECK(run.finish() == std::vector<std::uint32_t>{10, 10});
  REQUIRE(run.compares.size() == 10);
  REQUIRE(run.reloads.size() == 10);
  CHECK(run.compares.front() - started > 19 * lsi_tick - us);
  CHECK(run.compares.front() - started < 19 * lsi_tick + us);
  CHECK(gaps(run.compares) == std::vector<std::uint64_t>(9, 32 * lsi_tick));
  CHECK(gaps(run.reloads) == std::vector<std::uint64_t>(9, 32 * lsi_tick));
  CHECK(run.reloads.front() - run.compares.front() >= 16 * lsi_tick);
  CHECK(run.reloads.front() - run.compares.front() < 16 * lsi_tick + us);
}

TEST_CASE("RM0351 34.4.7: LL firmware SNGSTRT gives one CMPM and one ARRM, then CNT 0")
{
  firmware_run run{"lptim1_one_shot"};
  auto const   started = run.started();
  CHECK(run.finish() == std::vector<std::uint32_t>{1, 1, 0});
  REQUIRE(run.reloads.size() == 1);
  REQUIRE(run.compares.size() == 1);
  CHECK(run.reloads.front() - started > 35 * lsi_tick - us);
  CHECK(run.reloads.front() - started < 35 * lsi_tick + us);
}
}

TEST_CASE("RM0351 48.16.4: DBG_LPTIM1_STOP freezes CNT, tick phase and CMPM due while held")
{
  rig        r;
  auto const t = r.started(6, 100, cntstrt, presc(2), cmpm);
  auto const a = t + start_delay(2);
  REQUIRE(r.pending() == a + 25 * cycle);
  auto const x = a + 17 * cycle;
  r.idle_to(x);
  REQUIRE(r.read(lptim1 + cnt) == 4);
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", true);
  r.f->target->hold_core(true);
  CHECK(r.pending() == std::nullopt);
  r.idle_to(x + 40 * cycle);
  CHECK(r.read(lptim1 + cnt) == 4);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.f->target->hold_core(false);
  auto const span = r.now_ps() - x;
  CHECK(r.pending() == a + 25 * cycle + span);
  r.idle_to(x + span + 2 * cycle);
  CHECK(r.read(lptim1 + cnt) == 4);
  r.idle_to(x + span + 3 * cycle);
  CHECK(r.read(lptim1 + cnt) == 5);
  r.idle_to(a + 25 * cycle + span);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  CHECK((r.read(ispr2) & lptim1_irq) == lptim1_irq);
}

TEST_CASE("RM0351 48.16.5: DBG_LPTIM2_STOP freezes LPTIM2 only, LPTIM1 counts on while held")
{
  rig r;
  r.write(lptim2 + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
  r.write(lptim2 + arr, 100);
  r.write(lptim2 + cmp, 30);
  r.idle_to(r.now_ps() + 4 * cycle);
  r.write(lptim2 + icr, cmpok | arrok);
  static_cast<void>(r.started(30, 100));
  r.write(lptim2 + cr, enable | cntstrt);
  r.idle_to(r.now_ps() + 5 * cycle);
  auto const first  = r.pending();
  auto const second = r.pending("LPTIM2");
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  auto const x  = r.now_ps();
  auto const c1 = r.read(lptim1 + cnt);
  auto const c2 = r.read(lptim2 + cnt);
  set_debug_freeze(*r.f, "DBG_LPTIM2_STOP", true);
  r.f->target->hold_core(true);
  CHECK(r.pending() == first);
  CHECK(r.pending("LPTIM2") == std::nullopt);
  r.idle_to(x + 10 * cycle);
  CHECK(r.read(lptim1 + cnt) == c1 + 10);
  CHECK(r.read(lptim2 + cnt) == c2);
  r.f->target->hold_core(false);
  CHECK(r.pending("LPTIM2") == *second + 10 * cycle);
}

TEST_CASE("RM0351 48.16.4: DBG_LPTIM1_STOP 0 leaves LPTIM1 counting while the core is held")
{
  rig        r;
  auto const t = r.started(30, 100);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 5 * cycle);
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", false);
  r.f->target->hold_core(true);
  CHECK(r.pending() == a + 31 * cycle);
  r.idle_to(a + 15 * cycle);
  CHECK(r.read(lptim1 + cnt) == 15);
  r.f->target->hold_core(false);
}

TEST_CASE("inferred: a PCLK1 rate change while held keeps LPTIM1 frozen, the release runs at it")
{
  rig        r;
  auto const t = r.started(30, 100);
  auto const a = t + 3 * cycle;
  auto const x = a + 5 * cycle;
  r.idle_to(x);
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", true);
  r.f->target->hold_core(true);
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  r.idle_to(x + 20 * cycle);
  CHECK(r.read(lptim1 + cnt) == 5);
  CHECK(r.pending() == std::nullopt);
  r.f->target->hold_core(false);
  CHECK(r.pending() == r.now_ps() + 26 * 2 * cycle);
}

TEST_CASE("RM0351 34.4.14: the DBG_LPTIM1_STOP hold is kept across an LPTIM1RST pulse")
{
  rig r;
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", true);
  r.f->target->hold_core(true);
  r.write(apb1rstr1, 1u << 31);
  r.write(apb1rstr1, 0);
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + arr, 10);
  r.idle_to(r.now_ps() + 50 * cycle);
  CHECK((r.read(lptim1 + isr) & arrok) == 0);
  CHECK(r.pending() == std::nullopt);
  r.f->target->hold_core(false);
  auto const x = r.now_ps();
  CHECK(r.pending() == x + 3 * cycle);
  r.idle_to(x + 3 * cycle);
  CHECK((r.read(lptim1 + isr) & arrok) == arrok);
}

TEST_CASE("RM0351 48.16.4: a power-on reset clears DBG_LPTIM1_STOP, LPTIM1 runs while held")
{
  rig r;
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", true);
  r.f->target->hold_core(true);
  r.f->target->reset(popcorn::reset_kind::power_on);
  r.write(apb1enr1, 1u << 31);
  r.write(lptim1 + cr, enable);
  auto const x = r.now_ps();
  r.write(lptim1 + arr, 10);
  CHECK(r.pending() == x + 3 * cycle);
  r.idle_to(x + 3 * cycle);
  CHECK((r.read(lptim1 + isr) & arrok) == arrok);
  r.f->target->hold_core(false);
}

TEST_CASE("RM0351 48.16.4: a system reset keeps DBG_LPTIM1_STOP, LPTIM1 stays frozen while held")
{
  rig r;
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", true);
  r.f->target->hold_core(true);
  r.f->target->reset(popcorn::reset_kind::software);
  r.write(apb1enr1, 1u << 31);
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + arr, 10);
  r.idle_to(r.now_ps() + 50 * cycle);
  CHECK((r.read(lptim1 + isr) & arrok) == 0);
  CHECK(r.pending() == std::nullopt);
  r.f->target->hold_core(false);
  auto const x = r.now_ps();
  CHECK(r.pending() == x + 3 * cycle);
}

namespace
{
auto etr_pin(rig const& r, std::string_view port, std::uint8_t pin, std::uint32_t af)
    -> stm32::gpio_port&
{
  auto const base = port == "GPIOA" ? address{0x4800'0000} : address{0x4800'0400};
  r.write(ahb2enr, r.read(ahb2enr) | (port == "GPIOA" ? 1u : 2u));
  auto* const found = r.f->model_of<stm32::gpio_port>(port);
  REQUIRE(found != nullptr);
  found->drive(pin, false);
  r.write(base, (r.read(base) & ~(3u << (2 * pin))) | (2u << (2 * pin)));
  r.write(base + 0x20, (r.read(base + 0x20) & ~(15u << (4 * pin))) | (af << (4 * pin)));
  return *found;
}

auto lptim1_etr(rig const& r) -> stm32::gpio_port&
{
  return etr_pin(r, "GPIOB", 6, 1);
}
}

TEST_CASE("RM0351 34.4.6: a rising PB6 LPTIM1_ETR edge starts CNTSTRT two clocks later, EXTTRIG")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(6, 100, cntstrt, rising, exttrig);
  r.idle_to(t + 20 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.read(lptim1 + isr) == 0);
  auto const e = r.now_ps() + 2 * cycle;
  pins.drive_at(6, true, vtime{e});
  r.idle_to(e);
  CHECK((r.read(lptim1 + isr) & exttrig) == exttrig);
  CHECK((r.read(ispr2) & lptim1_irq) == lptim1_irq);
  CHECK(r.pending() == e + 2 * cycle + 6 * cycle + cycle);
  r.idle_to(e + 2 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(e + 3 * cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
}

TEST_CASE("RM0351 34.7.4 TRIGEN: 10 starts on the falling edge only, 11 on either edge")
{
  for(auto const& [config, first_starts] : {
          std::pair{falling,    false},
          std::pair{both_edges, true }
  })
  {
    CAPTURE(config);
    rig        r;
    auto&      pins = lptim1_etr(r);
    auto const t    = r.started(6, 100, cntstrt, config);
    auto const e    = t + 20 * cycle;
    pins.drive_at(6, true, vtime{e});
    pins.drive_at(6, false, vtime{e + 10 * cycle});
    r.idle_to(e + 5 * cycle);
    CHECK(r.read(lptim1 + cnt) == (first_starts ? 3u : 0u));
    r.idle_to(e + 15 * cycle);
    CHECK(r.read(lptim1 + cnt) == (first_starts ? 13u : 3u));
  }
}

TEST_CASE("RM0351 34.4.6: a trigger while counting is ignored and sets no EXTTRIG")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(60, 100, cntstrt, rising);
  auto const e    = t + 20 * cycle;
  pins.drive_at(6, true, vtime{e});
  pins.drive_at(6, false, vtime{e + 5 * cycle});
  pins.drive_at(6, true, vtime{e + 10 * cycle});
  r.idle_to(e + 6 * cycle);
  r.write(lptim1 + icr, exttrig);
  r.idle_to(e + 20 * cycle);
  CHECK(r.read(lptim1 + isr) == 0);
  CHECK(r.read(lptim1 + cnt) == 18);
}

TEST_CASE("RM0351 34.4.8: with TIMOUT 1 a trigger while counting restarts CNT from 0")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(30, 100, cntstrt, rising | timout, cmpm);
  auto const e    = t + 20 * cycle;
  pins.drive_at(6, true, vtime{e});
  pins.drive_at(6, false, vtime{e + 5 * cycle});
  pins.drive_at(6, true, vtime{e + 20 * cycle});
  r.idle_to(e + 6 * cycle);
  r.write(lptim1 + icr, exttrig);
  r.idle_to(e + 20 * cycle);
  CHECK((r.read(lptim1 + isr) & exttrig) == exttrig);
  CHECK(r.pending() == e + 22 * cycle + 31 * cycle);
  r.idle_to(e + 22 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(e + 25 * cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
}

TEST_CASE("RM0351 34.7.4 TRGFLT: 01, 10 and 11 delay EXTTRIG and the start by 2, 4 and 8 clocks")
{
  for(std::uint32_t code = 1; code <= 3; ++code)
  {
    CAPTURE(code);
    rig        r;
    auto&      pins  = lptim1_etr(r);
    auto const delay = (1u << code) * cycle;
    auto const t     = r.started(6, 100, cntstrt, rising | code << 6, cmpm);
    auto const e     = t + 20 * cycle;
    pins.drive_at(6, true, vtime{e});
    r.idle_to(e + delay - cycle);
    CHECK((r.read(lptim1 + isr) & exttrig) == 0);
    r.idle_to(e + delay);
    CHECK((r.read(lptim1 + isr) & exttrig) == exttrig);
    CHECK(r.pending() == e + delay + 9 * cycle);
  }
}

TEST_CASE("RM0351 34.4.7: SNGSTRT with a trigger counts once to ARR, the next trigger restarts it")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(3, 10, sngstrt, rising);
  auto const e    = t + 20 * cycle;
  pins.drive_at(6, true, vtime{e});
  pins.drive_at(6, false, vtime{e + 4 * cycle});
  pins.drive_at(6, true, vtime{e + 6 * cycle});
  pins.drive_at(6, false, vtime{e + 30 * cycle});
  pins.drive_at(6, true, vtime{e + 40 * cycle});
  r.idle_to(e + 8 * cycle);
  CHECK(r.read(lptim1 + cnt) == 6);
  r.idle_to(e + 20 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.write(lptim1 + icr, exttrig | arrm | cmpm);
  r.idle_to(e + 45 * cycle);
  CHECK((r.read(lptim1 + isr) & exttrig) == exttrig);
  CHECK(r.read(lptim1 + cnt) == 3);
}

TEST_CASE("RM0351 34.4.7: with WAVE 1 only the first trigger starts the one-shot run")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(3, 10, sngstrt, rising | wave);
  auto const e    = t + 20 * cycle;
  pins.drive_at(6, true, vtime{e});
  pins.drive_at(6, false, vtime{e + 30 * cycle});
  pins.drive_at(6, true, vtime{e + 40 * cycle});
  r.idle_to(e + 20 * cycle);
  r.write(lptim1 + icr, exttrig | arrm | cmpm);
  r.idle_to(e + 45 * cycle);
  CHECK(r.read(lptim1 + isr) == 0);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("inferred: a trigger before CNTSTRT or SNGSTRT starts nothing and sets no EXTTRIG")
{
  rig   r;
  auto& pins = lptim1_etr(r);
  r.write(lptim1 + cfgr, rising);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
  auto const e = r.now_ps() + 2 * cycle;
  pins.drive_at(6, true, vtime{e});
  r.idle_to(e + 10 * cycle);
  CHECK(r.read(lptim1 + isr) == 0);
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(e + 20 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("RM0351 34.4.6: a rising PA5 LPTIM2_ETR edge starts LPTIM2, LPTIM1 stays at 0")
{
  rig   r;
  auto& pins = etr_pin(r, "GPIOA", 5, 14);
  for(auto const base : {lptim1, lptim2})
  {
    r.write(base + cfgr, rising);
    r.write(base + cr, enable);
  }
  r.idle_to(r.now_ps() + 300 * cycle);
  for(auto const base : {lptim1, lptim2})
  {
    r.write(base + arr, 100);
    r.idle_to(r.now_ps() + 4 * cycle);
    r.write(base + cr, enable | cntstrt);
  }
  auto const e = r.now_ps() + 2 * cycle;
  pins.drive_at(5, true, vtime{e});
  r.idle_to(e + 12 * cycle);
  CHECK(r.read(lptim2 + cnt) == 10);
  CHECK((r.read(lptim2 + isr) & exttrig) == exttrig);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & exttrig) == 0);
}

TEST_CASE(
    "RM0351 34.4.4: at TRGFLT 11 a 2-clock pulse while counting with TIMOUT 1 restarts nothing")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(60, 100, cntstrt, rising | timout | 3u << 6);
  auto const e    = t + 20 * cycle;
  pins.drive_at(6, true, vtime{e});
  pins.drive_at(6, false, vtime{e + 10 * cycle});
  pins.drive_at(6, true, vtime{e + 20 * cycle});
  pins.drive_at(6, false, vtime{e + 22 * cycle});
  r.idle_to(e + 12 * cycle);
  REQUIRE(r.read(lptim1 + cnt) == 2);
  r.write(lptim1 + icr, exttrig);
  r.idle_to(e + 40 * cycle);
  CHECK((r.read(lptim1 + isr) & exttrig) == 0);
  CHECK(r.read(lptim1 + cnt) == 30);
}

TEST_CASE(
    "RM0351 34.7.4 TRGFLT: a pulse shorter than 2 or 8 clocks starts nothing, one of 2 or 8 does")
{
  for(std::uint32_t code : {1u, 3u})
  {
    CAPTURE(code);
    auto const n = std::uint64_t{1} << code;
    for(auto const width : {n - 1, n})
    {
      CAPTURE(width);
      rig        r;
      auto&      pins = lptim1_etr(r);
      auto const t    = r.started(60, 100, cntstrt, rising | code << 6);
      auto const e    = t + 20 * cycle;
      pins.drive_at(6, true, vtime{e});
      pins.drive_at(6, false, vtime{e + width * cycle});
      r.idle_to(e + 30 * cycle);
      auto const started = width == n;
      CHECK((r.read(lptim1 + isr) & exttrig) == (started ? exttrig : 0u));
      CHECK(r.read(lptim1 + cnt) == (started ? 30u - n - 2u : 0u));
    }
  }
}

TEST_CASE("RM0351 34.4.4: with TRIGEN 11 and TRGFLT 11 a 2-clock pulse starts nothing")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(60, 100, cntstrt, both_edges | 3u << 6);
  auto const e    = t + 20 * cycle;
  pins.drive_at(6, true, vtime{e});
  pins.drive_at(6, false, vtime{e + 2 * cycle});
  r.idle_to(e + 30 * cycle);
  CHECK(r.read(lptim1 + isr) == 0);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("an LPTIM1RST pulse with PB6 high keeps the ETR level, TRIGEN 10 starts on its fall")
{
  for(auto const high : {true, false})
  {
    CAPTURE(high);
    rig   r;
    auto& pins = lptim1_etr(r);
    pins.drive(6, high);
    r.write(apb1rstr1, 1u << 31);
    r.write(apb1rstr1, 0);
    auto const t = r.started(60, 100, cntstrt, falling);
    auto const e = t + 20 * cycle;
    pins.drive_at(6, false, vtime{e});
    r.idle_to(e + 12 * cycle);
    CHECK((r.read(lptim1 + isr) & exttrig) == (high ? exttrig : 0u));
    CHECK(r.read(lptim1 + cnt) == (high ? 10u : 0u));
  }
}

namespace
{
constexpr std::uint32_t cksel     = 1u << 0;
constexpr std::uint32_t countmode = 1u << 23;

auto lptim1_in1(rig const& r) -> stm32::gpio_port&
{
  return etr_pin(r, "GPIOB", 5, 1);
}

auto pulses(stm32::gpio_port& port, std::uint8_t pin, std::uint64_t from, std::uint32_t count)
    -> std::vector<std::uint64_t>
{
  auto rises = std::vector<std::uint64_t>{};
  for(std::uint32_t index = 0; index < count; ++index)
  {
    auto const at = from + index * 10 * cycle;
    port.drive_at(pin, true, vtime{at});
    port.drive_at(pin, false, vtime{at + 5 * cycle});
    rises.push_back(at);
  }
  return rises;
}
}

TEST_CASE(
    "RM0351 34.4.11 CKSEL 1: the first five PB5 edges after ENABLE are lost, then each counts")
{
  rig        r;
  auto&      pins  = lptim1_in1(r);
  auto const t     = r.started(6, 100, cntstrt, cksel, cmpm);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 12);
  r.idle_to(rises[4] + cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(rises[5] + cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
  r.idle_to(rises[10] - cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(rises[10]);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  CHECK((r.read(ispr2) & lptim1_irq) == lptim1_irq);
  r.idle_to(rises[11] + 200 * cycle);
  CHECK(r.read(lptim1 + cnt) == 7);
}

TEST_CASE("RM0351 34.7.4 CKPOL 01: CKSEL 1 counts falling PB5 edges only")
{
  rig        r;
  auto&      pins  = lptim1_in1(r);
  auto const t     = r.started(60, 100, cntstrt, cksel | 1u << 1);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 8);
  r.idle_to(rises[7] + 2 * cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
  r.idle_to(rises[7] + 6 * cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
}

TEST_CASE("RM0351 34.4.11 COUNTMODE 1: every PB5 edge counts, CMPM one kernel clock after the edge")
{
  rig        r;
  auto&      pins  = lptim1_in1(r);
  auto const t     = r.started(3, 100, cntstrt, countmode, cmpm);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 4);
  r.idle_to(rises[0]);
  CHECK(r.read(lptim1 + cnt) == 1);
  r.idle_to(rises[2]);
  CHECK(r.read(lptim1 + cnt) == 3);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  CHECK(r.pending() == rises[2] + cycle);
  r.idle_to(rises[2] + cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  r.idle_to(rises[3] + 100 * cycle);
  CHECK(r.read(lptim1 + cnt) == 4);
}

TEST_CASE("RM0351 34.7.4 CKPOL 10: COUNTMODE 1 counts both PB5 edges")
{
  rig        r;
  auto&      pins  = lptim1_in1(r);
  auto const t     = r.started(60, 100, cntstrt, countmode | 2u << 1);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 3);
  r.idle_to(rises[2] + 6 * cycle);
  CHECK(r.read(lptim1 + cnt) == 6);
}

TEST_CASE("RM0351 34.4.7: with COUNTMODE 1 the counter wraps after ARR, ARRM at ARR, ARR 3")
{
  rig        r;
  auto&      pins  = lptim1_in1(r);
  auto const t     = r.started(60, 3, cntstrt, countmode);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 5);
  r.idle_to(rises[2] + 2 * cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  r.idle_to(rises[3] + cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(rises[4] + cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
  CHECK(r.warnings("CMP at or above ARR") == 0);
}

TEST_CASE("RM0351 34.4.7: SNGSTRT with COUNTMODE 1 counts to ARR, stops at 0 on the next edge")
{
  rig        r;
  auto&      pins  = lptim1_in1(r);
  auto const t     = r.started(60, 3, sngstrt, countmode);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 7);
  r.idle_to(rises[2] + cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
  r.idle_to(rises[6] + cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
}

TEST_CASE("RM0351 34.4.11: ENABLE 0 then 1 loses the first five CKSEL 1 edges again")
{
  rig        r;
  auto&      pins  = lptim1_in1(r);
  auto const t     = r.started(60, 100, cntstrt, cksel);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 7);
  r.idle_to(rises[6] + cycle);
  REQUIRE(r.read(lptim1 + cnt) == 2);
  r.write(lptim1 + cr, 0);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
  r.settle_values(60, 100);
  r.write(lptim1 + cr, enable | cntstrt);
  auto const more = pulses(pins, 5, r.now_ps() + 20 * cycle, 6);
  r.idle_to(more[5] + cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
}

TEST_CASE("inferred: COUNTMODE 1 drops PB5 edges while DBG_LPTIM1_STOP holds the core")
{
  rig        r;
  auto&      pins = lptim1_in1(r);
  auto const t    = r.started(60, 100, cntstrt, countmode);
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", true);
  r.f->target->hold_core(true);
  auto const rises = pulses(pins, 5, t + 20 * cycle, 3);
  r.idle_to(rises[2] + 6 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.f->target->hold_core(false);
  auto const more = pulses(pins, 5, r.now_ps() + 2 * cycle, 2);
  r.idle_to(more[1] + cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
}

TEST_CASE("RM0351 34.4.11: LPTIM2 counts PB1 LPTIM2_IN1 edges with COUNTMODE 1, LPTIM1 does not")
{
  rig   r;
  auto& pins = etr_pin(r, "GPIOB", 1, 14);
  for(auto const base : {lptim1, lptim2})
  {
    r.write(base + cfgr, countmode);
    r.write(base + cr, enable);
  }
  r.idle_to(r.now_ps() + 300 * cycle);
  for(auto const base : {lptim1, lptim2})
  {
    r.write(base + arr, 100);
    r.idle_to(r.now_ps() + 4 * cycle);
    r.write(base + cr, enable | cntstrt);
  }
  auto const rises = pulses(pins, 1, r.now_ps() + 20 * cycle, 4);
  r.idle_to(rises[3] + cycle);
  CHECK(r.read(lptim2 + cnt) == 4);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE("inferred: CKSEL 1 drops PB5 edges while DBG_LPTIM1_STOP holds the core")
{
  rig        r;
  auto&      pins = lptim1_in1(r);
  auto const t    = r.started(60, 100, cntstrt, cksel);
  auto const lost = pulses(pins, 5, t + 20 * cycle, 5);
  r.idle_to(lost[4] + 6 * cycle);
  REQUIRE(r.read(lptim1 + cnt) == 0);
  set_debug_freeze(*r.f, "DBG_LPTIM1_STOP", true);
  r.f->target->hold_core(true);
  auto const held = pulses(pins, 5, r.now_ps() + 2 * cycle, 3);
  r.idle_to(held[2] + 6 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.f->target->hold_core(false);
  auto const more = pulses(pins, 5, r.now_ps() + 2 * cycle, 2);
  r.idle_to(more[1] + cycle);
  CHECK(r.read(lptim1 + cnt) == 2);
}

TEST_CASE("RM0351 34.4.11: with CKSEL 1 and LSE off, PB5 edges clock ARROK and the start")
{
  rig   r;
  auto& pins = lptim1_in1(r);
  r.write(rcc_ccipr, r.read(rcc_ccipr) | 3u << 18);
  r.write(lptim1 + cfgr, cksel);
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + arr, 100);
  auto const rises = pulses(pins, 5, r.now_ps() + 20 * cycle, 4);
  r.idle_to(rises[3] + cycle);
  CHECK((r.read(lptim1 + isr) & arrok) == 0);
  auto const fifth = pulses(pins, 5, rises[3] + 10 * cycle, 1);
  r.idle_to(fifth[0] + cycle);
  CHECK((r.read(lptim1 + isr) & arrok) == arrok);
  r.write(lptim1 + cr, enable | cntstrt);
  auto const more = pulses(pins, 5, fifth[0] + 10 * cycle, 7);
  r.idle_to(more[2] + cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(more[6] + cycle);
  CHECK(r.read(lptim1 + cnt) == 4);
}

TEST_CASE("RM0351 34.4.11: with CKSEL 1 and no PB5 edge, PCLK1 sets no ARROK and starts nothing")
{
  rig r;
  r.write(lptim1 + cfgr, cksel);
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + arr, 100);
  r.write(lptim1 + cr, enable | cntstrt);
  r.idle_to(r.now_ps() + 500 * cycle);
  CHECK((r.read(lptim1 + isr) & arrok) == 0);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.pending() == std::nullopt);
}

TEST_CASE("RM0351 34.4.5: with CKSEL 1 and PRESC 2 the counter counts every fourth PB5 edge")
{
  rig   r;
  auto& pins = lptim1_in1(r);
  r.write(lptim1 + cfgr, cksel | presc(2));
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + arr, 100);
  r.write(lptim1 + cr, enable | cntstrt);
  auto const rises = pulses(pins, 5, r.now_ps() + 20 * cycle, 23);
  r.idle_to(rises[7] + cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(rises[8] + cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
  r.idle_to(rises[16] + cycle);
  CHECK(r.read(lptim1 + cnt) == 3);
}

namespace
{
constexpr std::uint32_t enc    = 1u << 24;
constexpr std::uint32_t up_bit = 1u << 5;
constexpr std::uint32_t down_b = 1u << 6;

struct encoder_pins
{
  stm32::gpio_port& in1;
  stm32::gpio_port& in2;
  bool              a{};
  bool              b{};
  std::uint64_t     at{};

  void edge(bool first, bool level)
  {
    at += 5 * cycle;
    (first ? in1 : in2).drive_at(first ? 5 : 7, level, vtime{at});
    (first ? a : b) = level;
  }

  void forward(std::uint32_t cycles)
  {
    for(std::uint32_t index = 0; index < cycles; ++index)
    {
      edge(true, true);
      edge(false, true);
      edge(true, false);
      edge(false, false);
    }
  }

  void backward(std::uint32_t cycles)
  {
    for(std::uint32_t index = 0; index < cycles; ++index)
    {
      edge(false, true);
      edge(true, true);
      edge(false, false);
      edge(true, false);
    }
  }
};

auto encoder_rig(rig const& r, std::uint64_t from) -> encoder_pins
{
  auto& in1 = etr_pin(r, "GPIOB", 5, 1);
  auto& in2 = etr_pin(r, "GPIOB", 7, 1);
  return encoder_pins{.in1 = in1, .in2 = in2, .at = from};
}
}

TEST_CASE("RM0351 34.4.13 Table 220: both edges count 4 per encoder cycle, DOWN at the reversal")
{
  rig        r;
  auto const t    = r.started(60, 100, cntstrt, enc | 2u << 1);
  auto       pins = encoder_rig(r, t + 20 * cycle);
  pins.forward(2);
  r.idle_to(pins.at + cycle);
  CHECK(r.read(lptim1 + cnt) == 8);
  CHECK((r.read(lptim1 + isr) & (up_bit | down_b)) == 0);
  pins.backward(1);
  r.idle_to(pins.at + cycle);
  CHECK(r.read(lptim1 + cnt) == 4);
  CHECK((r.read(lptim1 + isr) & (up_bit | down_b)) == down_b);
  pins.forward(1);
  r.idle_to(pins.at + cycle);
  CHECK(r.read(lptim1 + cnt) == 8);
  CHECK((r.read(lptim1 + isr) & up_bit) == up_bit);
}

TEST_CASE("RM0351 34.4.13 Table 220: rising edges only and falling edges only count 2 per cycle")
{
  for(std::uint32_t polarity : {0u, 1u})
  {
    CAPTURE(polarity);
    rig        r;
    auto const t    = r.started(60, 100, cntstrt, enc | polarity << 1);
    auto       pins = encoder_rig(r, t + 20 * cycle);
    pins.forward(3);
    r.idle_to(pins.at + cycle);
    CHECK(r.read(lptim1 + cnt) == 6);
    pins.backward(2);
    r.idle_to(pins.at + cycle);
    CHECK(r.read(lptim1 + cnt) == 2);
    CHECK((r.read(lptim1 + isr) & down_b) == down_b);
  }
}

TEST_CASE("RM0351 34.4.13: counting down from 0 wraps to ARR and sets ARRM, inferred")
{
  rig        r;
  auto const t    = r.started(60, 10, cntstrt, enc | 2u << 1);
  auto       pins = encoder_rig(r, t + 20 * cycle);
  pins.edge(false, true);
  r.idle_to(pins.at + 2 * cycle);
  CHECK(r.read(lptim1 + cnt) == 10);
  CHECK((r.read(lptim1 + isr) & (arrm | down_b)) == (arrm | down_b));
}

TEST_CASE("inferred: counting down onto CMP sets CMPM one kernel clock after the edge")
{
  rig        r;
  auto const t    = r.started(5, 100, cntstrt, enc | 2u << 1, cmpm);
  auto       pins = encoder_rig(r, t + 20 * cycle);
  pins.forward(2);
  r.idle_to(pins.at + cycle);
  r.write(lptim1 + icr, cmpm);
  pins.edge(false, true);
  pins.edge(true, true);
  pins.edge(false, false);
  r.idle_to(pins.at);
  CHECK(r.read(lptim1 + cnt) == 5);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  CHECK(r.pending() == pins.at + cycle);
  r.idle_to(pins.at + cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
}

TEST_CASE("RM0351 34.6: DOWNIE raises LPTIM1_IRQn at the direction change")
{
  rig        r;
  auto const t    = r.started(60, 100, cntstrt, enc | 2u << 1, down_b);
  auto       pins = encoder_rig(r, t + 20 * cycle);
  pins.forward(1);
  r.idle_to(pins.at + cycle);
  CHECK((r.read(ispr2) & lptim1_irq) == 0);
  pins.edge(false, true);
  r.idle_to(pins.at);
  CHECK((r.read(ispr2) & lptim1_irq) == lptim1_irq);
}

TEST_CASE("an LPTIM1RST pulse with PB7 high keeps the IN2 level, an IN1 rise then counts down")
{
  rig  r;
  auto pins = encoder_rig(r, 0);
  pins.in2.drive(7, true);
  r.write(apb1rstr1, 1u << 31);
  r.write(apb1rstr1, 0);
  auto const t = r.started(60, 10, cntstrt, enc | 2u << 1);
  pins.at      = t + 20 * cycle;
  pins.edge(true, true);
  r.idle_to(pins.at + 2 * cycle);
  CHECK(r.read(lptim1 + cnt) == 10);
  CHECK((r.read(lptim1 + isr) & down_b) == down_b);
}

TEST_CASE("checklist 53: SNGSTRT with ENC 1 logs once, raises under strict, RM0351 34.4.13")
{
  rig r;
  r.write(lptim1 + cfgr, enc);
  r.write(lptim1 + cr, enable);
  r.write(lptim1 + cr, enable | sngstrt);
  r.write(lptim1 + cr, enable | sngstrt);
  CHECK(r.warnings("SNGSTRT with ENC 1") == 1);
  rig strict{true};
  strict.write(lptim1 + cfgr, enc);
  strict.write(lptim1 + cr, enable);
  CHECK_THROWS_AS(
      static_cast<void>(strict.f->target->mem().write(lptim1 + cr, 4, enable | sngstrt)),
      popcorn::model_error);
  CHECK(strict.read(lptim1 + cr) == enable);
  auto const logged = strict.warnings("SNGSTRT with ENC 1");
  strict.write(lptim1 + cr, enable | cntstrt);
  CHECK(strict.warnings("SNGSTRT with ENC 1") == logged);
}

TEST_CASE("inferred: with PRELOAD 1 the down wrap from 0 applies a pending ARR and loads it")
{
  rig        r;
  auto const t    = r.started(60, 10, cntstrt, enc | 2u << 1 | preload);
  auto       pins = encoder_rig(r, t + 20 * cycle);
  r.write(lptim1 + arr, 5);
  r.idle_to(r.now_ps() + 4 * cycle);
  REQUIRE((r.read(lptim1 + isr) & arrok) == arrok);
  pins.at = r.now_ps();
  pins.edge(false, true);
  r.idle_to(pins.at + 2 * cycle);
  CHECK(r.read(lptim1 + cnt) == 5);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
}

namespace
{
constexpr std::uint32_t count_mode = 1u << 23;
constexpr std::uint32_t enc_bit    = 1u << 24;
constexpr std::uint32_t cksel_bit  = 1u << 0;

struct instance
{
  std::string_view unit;
  address          base;
};

constexpr std::array<instance, 2> instances{
    {{"LPTIM1", lptim1}, {"LPTIM2", lptim2}}
};

void enable_instance(rig const& r, instance const& one, std::uint32_t config)
{
  r.write(one.base + cfgr, config);
  r.write(one.base + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
}

auto start_instance(rig const& r, instance const& one, std::uint32_t mode, std::uint32_t level)
    -> std::uint64_t
{
  r.write(one.base + arr, 10);
  r.write(one.base + cmp, 0);
  r.idle_to(r.now_ps() + ok_delay(level) + cycle);
  r.write(one.base + icr, cmpok | arrok);
  auto const at = r.now_ps();
  r.write(one.base + cr, enable | mode);
  return at;
}
}

TEST_CASE(
    "inferred: CMPOK and ARROK set 3 kernel clocks after the write at PRESC 0 and 3.5 prescaled "
    "clocks at PRESC 3, a fit inside the windows measured on an STM32L476, PRESC 7 inferred, on "
    "both instances")
{
  for(auto const& one : instances)
  {
    for(auto const level : {0u, 3u, 7u})
    {
      CAPTURE(one.unit);
      CAPTURE(level);
      rig r;
      enable_instance(r, one, presc(level));
      for(auto const& [value, flag] : {
              std::pair{arr, arrok},
              std::pair{cmp, cmpok}
      })
      {
        auto const t = r.now_ps();
        r.write(one.base + value, 5);
        CHECK(r.pending(one.unit) == t + ok_delay(level));
        r.idle_to(t + ok_delay(level) - cycle);
        CHECK((r.read(one.base + isr) & flag) == 0);
        r.idle_to(t + ok_delay(level));
        CHECK((r.read(one.base + isr) & flag) == flag);
        CHECK(r.read(one.base + value) == 5);
        r.write(one.base + icr, flag);
      }
    }
  }
}

TEST_CASE(
    "inferred: a PCLK1 rate change inside the OK latency keeps the kernel clocks left, and the "
    "next write counts at the new rate")
{
  rig r;
  enable_instance(r, instances[0], presc(3));
  auto const t = r.now_ps();
  r.write(lptim1 + arr, 5);
  r.idle_to(t + 10 * cycle);
  auto const x = r.now_ps();
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  CHECK(r.pending() == x + (ok_delay(3) - (x - t)) * 2);
  r.idle_to(x + (ok_delay(3) - (x - t)) * 2);
  REQUIRE((r.read(lptim1 + isr) & arrok) == arrok);
  r.write(lptim1 + icr, arrok);
  auto const again = r.now_ps();
  r.write(lptim1 + arr, 6);
  CHECK(r.pending() == again + 2 * ok_delay(3));
}

TEST_CASE(
    "inferred: the first count follows a CNTSTRT by 3 kernel clocks plus one at PRESC 0 and 2.5 "
    "plus one prescaled clocks at PRESC 3, a fit inside the windows measured on an STM32L476, "
    "PRESC 7 inferred, on both instances")
{
  for(auto const& one : instances)
  {
    for(auto const level : {0u, 3u, 7u})
    {
      CAPTURE(one.unit);
      CAPTURE(level);
      rig r;
      enable_instance(r, one, presc(level));
      auto const t    = start_instance(r, one, cntstrt, level);
      auto const tick = cycle << level;
      CHECK(r.pending(one.unit) == t + start_delay(level) + cycle);
      r.idle_to(t + start_delay(level) + tick - cycle);
      CHECK(r.read(one.base + cnt) == 0);
      r.idle_to(t + start_delay(level) + tick);
      CHECK(r.read(one.base + cnt) == 1);
    }
  }
}

TEST_CASE(
    "inferred: CNTSTRT and SNGSTRT read 1 until the counter takes the start, only CNTSTRT right "
    "after the write is measured on an STM32L476, at PRESC 0 and 3 on both instances")
{
  for(auto const& one : instances)
  {
    for(auto const mode : {cntstrt, sngstrt})
    {
      for(auto const level : {0u, 3u})
      {
        CAPTURE(one.unit);
        CAPTURE(mode);
        CAPTURE(level);
        rig r;
        enable_instance(r, one, presc(level));
        auto const t = start_instance(r, one, mode, level);
        CHECK(r.read(one.base + cr) == (enable | mode));
        r.idle_to(t + start_delay(level) - cycle);
        CHECK(r.read(one.base + cr) == (enable | mode));
        r.idle_to(t + start_delay(level));
        CHECK(r.read(one.base + cr) == enable);
      }
    }
  }
}

TEST_CASE(
    "inferred: a poke of CNTSTRT reads back 0 while the counter is stopped, a poke of 0 reads "
    "back 1 while a start is pending")
{
  rig r;
  enable_instance(r, instances[0], 0);
  auto& lptim = r.f->target->peripheral("LPTIM1");
  lptim.poke(cr, enable | cntstrt);
  CHECK(r.read(lptim1 + cr) == enable);
  auto const t = start_instance(r, instances[0], cntstrt, 0);
  lptim.poke(cr, enable);
  CHECK(r.read(lptim1 + cr) == (enable | cntstrt));
  r.idle_to(t + start_delay(0));
  lptim.poke(cr, enable | sngstrt);
  CHECK(r.read(lptim1 + cr) == enable);
}

TEST_CASE(
    "RM0351 34.4.6, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI: a start "
    "written with ENABLE 0 and a start written together with ENABLE start nothing")
{
  rig r;
  r.write(lptim1 + cr, cntstrt);
  CHECK(r.read(lptim1 + cr) == 0);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 300 * cycle);
  CHECK(r.read(lptim1 + cr) == enable);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.pending() == std::nullopt);
  rig together;
  together.write(lptim1 + cr, enable | cntstrt);
  CHECK(together.read(lptim1 + cr) == enable);
  together.idle_to(together.now_ps() + 300 * cycle);
  CHECK(together.read(lptim1 + cnt) == 0);
  CHECK(together.pending() == std::nullopt);
  rig later;
  enable_instance(later, instances[0], 0);
  later.write(lptim1 + cr, enable | cntstrt);
  CHECK(later.read(lptim1 + cr) == (enable | cntstrt));
  later.idle_to(later.now_ps() + 50 * cycle);
  CHECK(later.read(lptim1 + cnt) != 0);
}

TEST_CASE(
    "inferred: a pending mode switch reads its start bit until it reaches the counter, a write of "
    "the running mode sets none")
{
  for(auto const level : {0u, 3u})
  {
    CAPTURE(level);
    rig        r;
    auto const one = instances[0];
    enable_instance(r, one, presc(level));
    auto const t = start_instance(r, one, cntstrt, level);
    r.idle_to(t + start_delay(level) + 4 * (cycle << level));
    r.write(lptim1 + cr, enable | cntstrt);
    CHECK(r.read(lptim1 + cr) == enable);
    auto const x = r.now_ps();
    r.write(lptim1 + cr, enable | sngstrt);
    CHECK(r.read(lptim1 + cr) == (enable | sngstrt));
    r.idle_to(x + start_delay(level) - cycle);
    CHECK(r.read(lptim1 + cr) == (enable | sngstrt));
    r.idle_to(x + start_delay(level));
    CHECK(r.read(lptim1 + cr) == enable);
  }
}

TEST_CASE(
    "inferred: CNTSTRT reads 0 with CKSEL 1, COUNTMODE 1, ENC 1 and a stopped kernel clock, and 1 "
    "with the kernel clock running")
{
  for(auto const config : {cksel_bit, count_mode, enc_bit})
  {
    CAPTURE(config);
    rig r;
    r.write(lptim1 + cfgr, config);
    r.write(lptim1 + cr, enable);
    r.write(lptim1 + cr, enable | cntstrt);
    CHECK(r.read(lptim1 + cr) == enable);
  }
  rig running;
  enable_instance(running, instances[0], 0);
  running.write(lptim1 + cr, enable | cntstrt);
  CHECK(running.read(lptim1 + cr) == (enable | cntstrt));
  rig stopped;
  enable_instance(stopped, instances[0], 0);
  stopped.write(lptim1 + cr, enable | cntstrt);
  stopped.write(apb1enr1, 0);
  CHECK(stopped.read(lptim1 + cr) == enable);
}

TEST_CASE("inferred: the start bit reads 1 for the two prescaled clocks after a trigger edge")
{
  rig        r;
  auto&      pins = lptim1_etr(r);
  auto const t    = r.started(6, 100, cntstrt, rising);
  r.idle_to(t + 20 * cycle);
  CHECK(r.read(lptim1 + cr) == enable);
  auto const e = r.now_ps() + 2 * cycle;
  pins.drive_at(6, true, vtime{e});
  r.idle_to(e + cycle);
  CHECK(r.read(lptim1 + cr) == (enable | cntstrt));
  r.idle_to(e + 2 * cycle);
  CHECK(r.read(lptim1 + cr) == enable);
}

TEST_CASE(
    "inferred: a PCLK1 rate change inside the start latency keeps the kernel clocks "
    "left at PRESC 3")
{
  rig r;
  enable_instance(r, instances[0], presc(3));
  auto const t = start_instance(r, instances[0], cntstrt, 3);
  auto const x = t + 8 * cycle;
  r.idle_to(x);
  r.write(rcc_cfgr, r.read(rcc_cfgr) | (4u << 8));
  auto const left = (start_delay(3) - (x - t)) * 2;
  CHECK(r.pending() == x + left + 2 * cycle);
  r.idle_to(x + left - cycle);
  CHECK(r.read(lptim1 + cr) == (enable | cntstrt));
  r.idle_to(x + left);
  CHECK(r.read(lptim1 + cr) == enable);
}

TEST_CASE("a snapshot inside the start latency restores the start bit and its pending event")
{
  rig r;
  enable_instance(r, instances[0], presc(3));
  auto const t = start_instance(r, instances[0], cntstrt, 3);
  r.idle_to(t + 8 * cycle);
  auto const saved = r.f->target->snapshot();
  rig        other;
  other.f->target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(other.saved() == r.saved());
  CHECK(other.pending() == r.pending());
  for(auto const* one : {&r, &other})
  {
    CHECK(one->read(lptim1 + cr) == (enable | cntstrt));
    one->idle_to(t + start_delay(3));
    CHECK(one->read(lptim1 + cr) == enable);
  }
}

namespace
{
constexpr std::uint64_t lse_hz = 32'768;

void select_lse(rig const& r)
{
  constexpr address pwr_cr1 = 0x4000'7000;
  constexpr address bdcr    = 0x4002'1090;
  r.write(apb1enr1, r.read(apb1enr1) | (1u << 28));
  r.write(pwr_cr1, r.read(pwr_cr1) | (1u << 8));
  r.write(bdcr, r.read(bdcr) | 1u);
  for(auto round = 0; round < 1000 and (r.read(bdcr) & 2u) == 0; ++round)
  {
    r.idle_to(r.now_ps() + 100 * cycle);
  }
  REQUIRE((r.read(bdcr) & 2u) != 0);
  r.write(rcc_ccipr, r.read(rcc_ccipr) | 3u << 18);
}

auto lse_due(std::uint64_t ps, std::uint64_t clocks) -> std::uint64_t
{
  using wide = unsigned __int128;
  return static_cast<std::uint64_t>(
      (wide{ps} * lse_hz + wide{clocks} * std::uint64_t{1'000'000'000'000} + lse_hz - 1) / lse_hz);
}
}

TEST_CASE("inferred: CNTSTRT reads 0 once the LSE kernel clock stops inside the start latency")
{
  rig r;
  select_lse(r);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 1000 * cycle);
  r.write(lptim1 + cr, enable | cntstrt);
  CHECK(r.read(lptim1 + cr) == (enable | cntstrt));
  r.write(apb1enr1, r.read(apb1enr1) & ~(1u << 31));
  CHECK(r.read(lptim1 + cr) == enable);
}

TEST_CASE(
    "inferred: at the LSE kernel clock the OK flag and the first count are due at the rounded up "
    "picosecond of 3 and 4 clocks, 30517578.125 ps each")
{
  rig r;
  select_lse(r);
  r.write(lptim1 + cr, enable);
  r.idle_to(r.now_ps() + 1000 * cycle);
  for(auto const& [value, flag, written] : {
          std::tuple{arr, arrok, 10u},
          std::tuple{cmp, cmpok, 0u }
  })
  {
    auto const t = r.now_ps();
    r.write(lptim1 + value, written);
    auto const due = t + 91552735;
    CHECK(due == lse_due(t, 3));
    CHECK(r.pending() == due);
    r.idle_to(due - cycle);
    CHECK((r.read(lptim1 + isr) & flag) == 0);
    r.idle_to(due);
    CHECK((r.read(lptim1 + isr) & flag) == flag);
    r.write(lptim1 + icr, flag);
  }
  auto const t = r.now_ps();
  r.write(lptim1 + cr, enable | cntstrt);
  auto const first = t + 122070313;
  CHECK(first == lse_due(t, 4));
  CHECK(r.pending() == first);
  r.idle_to(first - cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(first);
  CHECK(r.read(lptim1 + cnt) == 1);
}

TEST_CASE(
    "RM0351 34.4.10, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI at PRESC 0: "
    "a counter above a lowered ARR runs on to the OK, restarts at 0 and never counts to 0xFFFF, "
    "ARRM sets at the restart, PRESC 3 and 7 inferred")
{
  for(auto const level : {0u, 3u, 7u})
  {
    CAPTURE(level);
    rig        r;
    auto const t    = r.started(0, 300, cntstrt, presc(level));
    auto const tick = cycle << level;
    auto const a    = t + start_delay(level);
    r.idle_to(a + 100 * tick);
    REQUIRE(r.read(lptim1 + cnt) == 100);
    r.write(lptim1 + icr, cmpm | arrm | cmpok | arrok);
    auto const w = r.now_ps();
    r.write(lptim1 + arr, 50);
    r.idle_to(w + 4 * tick - cycle);
    CHECK((r.read(lptim1 + isr) & arrok) == arrok);
    CHECK((r.read(lptim1 + isr) & arrm) == 0);
    CHECK(r.read(lptim1 + cnt) == 103);
    CHECK(r.read(lptim1 + arr) == 50);
    CHECK(r.pending() == w + 4 * tick);
    r.idle_to(w + 4 * tick);
    CHECK(r.read(lptim1 + cnt) == 0);
    CHECK((r.read(lptim1 + isr) & arrm) == arrm);
    r.write(lptim1 + icr, cmpm | arrm);
    CHECK(r.pending() == w + 4 * tick + cycle);
    r.idle_to(w + 54 * tick);
    CHECK(r.read(lptim1 + cnt) == 50);
    r.write(lptim1 + icr, cmpm);
    CHECK(r.pending() == w + 54 * tick + cycle);
    r.idle_to(w + 55 * tick);
    CHECK(r.read(lptim1 + cnt) == 0);
    r.idle_to(w + 2000 * tick);
    CHECK(r.read(lptim1 + cnt) == (2000 - 4) % 51);
  }
}

TEST_CASE(
    "RM0351 34.4.10, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI: an ARR "
    "raised or lowered above the counter never restarts it")
{
  for(auto const value : {400u, 150u})
  {
    CAPTURE(value);
    rig        r;
    auto const t = r.started(0, 300);
    auto const a = t + 3 * cycle;
    r.idle_to(a + 100 * cycle);
    r.write(lptim1 + icr, arrm | arrok);
    r.write(lptim1 + arr, value);
    r.idle_to(a + 120 * cycle);
    CHECK(r.read(lptim1 + cnt) == 120);
    CHECK((r.read(lptim1 + isr) & arrm) == 0);
    r.idle_to(a + (value + 1) * cycle);
    CHECK(r.read(lptim1 + cnt) == 0);
    CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  }
}

TEST_CASE(
    "inferred: a one-shot counter above a lowered ARR stops at 0 at the restart and sets ARRM, "
    "a CMP lowered below a counter above its old ARR restarts it too")
{
  rig        r;
  auto const t = r.started(0, 300, sngstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 100 * cycle);
  r.write(lptim1 + icr, arrm);
  r.write(lptim1 + arr, 50);
  r.idle_to(a + 103 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  r.idle_to(a + 104 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  CHECK(r.pending() == std::nullopt);
  r.idle_to(a + 400 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  rig        other;
  auto const s = other.started(30, 20);
  auto const b = s + 3 * cycle;
  other.idle_to(b + 25 * cycle);
  REQUIRE(other.read(lptim1 + cnt) == 25);
  other.write(lptim1 + icr, arrm | cmpm);
  other.write(lptim1 + cmp, 5);
  other.idle_to(b + 29 * cycle);
  CHECK(other.read(lptim1 + cnt) == 0);
  CHECK((other.read(lptim1 + isr) & arrm) == arrm);
}

TEST_CASE("inferred: a one-shot counter above a lowered ARR sets ARRM at its restart at PRESC 3")
{
  rig        r;
  auto const t    = r.started(0, 300, sngstrt, presc(3));
  auto const tick = cycle << 3;
  auto const a    = t + start_delay(3);
  r.idle_to(a + 100 * tick);
  r.write(lptim1 + icr, arrm);
  r.write(lptim1 + arr, 50);
  auto const written = r.now_ps();
  r.idle_to(written + ok_delay(3) + 2 * tick);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  CHECK(r.pending() == std::nullopt);
}

TEST_CASE(
    "inferred: a one-shot switch written at count 10 then ARR lowered to 5 stops at the restart "
    "and sets ARRM once at that instant")
{
  rig        r;
  auto const t = r.started(0, 20);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 10 * cycle);
  r.write(lptim1 + cr, enable | sngstrt);
  r.idle_to(a + 14 * cycle);
  r.write(lptim1 + arr, 5);
  auto const written = r.now_ps();
  r.idle_to(written + 3 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  r.idle_to(written + 4 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  CHECK(r.pending() == std::nullopt);
  r.write(lptim1 + icr, arrm);
  r.idle_to(written + 400 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  CHECK(r.pending() == std::nullopt);
}

TEST_CASE(
    "inferred: a one-shot switch written at count 10 then ARR lowered to 5 with its OK at the wrap "
    "tick stops at the wrap and sets ARRM once at that instant")
{
  rig        r{false, l476rc(), true};
  auto const t = r.started(0, 20);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 10 * cycle);
  r.write(lptim1 + cr, enable | sngstrt);
  r.idle_to(a + 18 * cycle);
  r.write(lptim1 + arr, 5);
  auto const written = r.now_ps();
  REQUIRE(written + 3 * cycle == a + 21 * cycle);
  r.idle_to(written + 2 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  CHECK(r.pending() == a + 21 * cycle);
  r.idle_to(written + 3 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
  CHECK(r.pending() == std::nullopt);
  r.write(lptim1 + icr, arrm);
  CHECK(r.probe->pulses == std::vector{a + cycle});
  CHECK(r.probe->falls == std::vector{a + 21 * cycle});
  r.idle_to(written + 400 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  CHECK(r.pending() == std::nullopt);
}

TEST_CASE("a snapshot with the counter above a lowered ARR restarts it at the same instant")
{
  rig        r;
  auto const t = r.started(0, 300);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 100 * cycle);
  r.write(lptim1 + icr, arrm | arrok);
  r.write(lptim1 + arr, 50);
  r.idle_to(a + 103 * cycle);
  auto const saved = r.f->target->snapshot();
  rig        other;
  other.f->target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(other.saved() == r.saved());
  CHECK(other.pending() == r.pending());
  for(auto const* one : {&r, &other})
  {
    one->idle_to(a + 104 * cycle);
    CHECK(one->read(lptim1 + cnt) == 0);
    CHECK((one->read(lptim1 + isr) & arrm) == arrm);
  }
}

TEST_CASE(
    "RM0351 34.4.10, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI at PRESC 0: "
    "with CMP above ARR the counter counts to CMP + 1 and CMPM sets at CMP, ARRM sets once at ARR, "
    "the chip sets it at every clock above ARR, PRESC 3 inferred")
{
  for(auto const level : {0u, 3u})
  {
    CAPTURE(level);
    rig        r;
    auto const t    = r.started(30, 20, cntstrt, presc(level));
    auto const tick = cycle << level;
    auto const a    = t + start_delay(level);
    CHECK(r.warnings("CMP at or above ARR, which RM0351 34.4.9 and 34.7.7 forbid") == 1);
    CHECK(r.pending() == a + 20 * tick + cycle);
    r.idle_to(a + 20 * tick + cycle);
    CHECK((r.read(lptim1 + isr) & (cmpm | arrm)) == arrm);
    r.write(lptim1 + icr, arrm);
    CHECK(r.pending() == a + 30 * tick + cycle);
    r.idle_to(a + 31 * tick);
    CHECK(r.read(lptim1 + cnt) == 31);
    CHECK((r.read(lptim1 + isr) & (cmpm | arrm)) == cmpm);
    r.idle_to(a + 32 * tick);
    CHECK(r.read(lptim1 + cnt) == 0);
    r.write(lptim1 + icr, cmpm);
    CHECK(r.pending() == a + 52 * tick + cycle);
    r.idle_to(a + 200 * tick);
    CHECK(r.read(lptim1 + cnt) == 200 % 32);
  }
}

TEST_CASE(
    "RM0351 34.4.10, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI: with CMP "
    "equal to ARR the counter counts to CMP + 1 and CMPM and ARRM set together at CMP")
{
  rig        r;
  auto const t = r.started(20, 20);
  auto const a = t + 3 * cycle;
  CHECK(r.pending() == a + 21 * cycle);
  r.idle_to(a + 21 * cycle);
  CHECK((r.read(lptim1 + isr) & (cmpm | arrm)) == (cmpm | arrm));
  CHECK(r.read(lptim1 + cnt) == 21);
  r.idle_to(a + 22 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.warnings("CMP at or above ARR") == 1);
}

TEST_CASE("inferred: with CMP 0xFFFF and ARR 5 the counter counts to 0xFFFF and wraps at 0x10000")
{
  rig        r;
  auto const t = r.started(0xFFFF, 5);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 0xFFFF * cycle);
  CHECK(r.read(lptim1 + cnt) == 0xFFFF);
  r.idle_to(a + 0x10000 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(a + 0x10001 * cycle);
  CHECK(r.read(lptim1 + cnt) == 1);
  CHECK(r.warnings("CMP at or above ARR") == 1);
}

TEST_CASE("inferred: with CMP at or above ARR lptim1_out stays inactive")
{
  rig        r{false, l476rc(), true};
  auto const t = r.started(8, 5, cntstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 12 * cycle);
  CHECK(r.pending() == a + 16 * cycle);
  r.idle_to(a + 60 * cycle);
  CHECK(r.out_level() == false);
  CHECK(r.probe->pulses.empty());
  CHECK(r.probe->falls.empty());
}

TEST_CASE(
    "inferred: with PRELOAD 1 an ARR written in the third period of a run with CMP above ARR "
    "applies at the next wrap, the counter keeps its phase")
{
  rig        r;
  auto const t = r.started(8, 5, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 25 * cycle);
  r.write(lptim1 + arr, 7);
  r.idle_to(a + 29 * cycle);
  CHECK(r.read(lptim1 + cnt) == 9);
  r.idle_to(a + 30 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(a + 39 * cycle);
  CHECK(r.read(lptim1 + cnt) == 9);
  r.idle_to(a + 40 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE(
    "inferred: with CMP above ARR a SNGSTRT run counts to CMP + 1 and stops at 0, ARRM sets once")
{
  rig        r;
  auto const t = r.started(8, 5, sngstrt);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 9 * cycle);
  CHECK(r.read(lptim1 + cnt) == 9);
  CHECK((r.read(lptim1 + isr) & (cmpm | arrm)) == (cmpm | arrm));
  r.idle_to(a + 10 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK(r.pending() == std::nullopt);
}

TEST_CASE(
    "inferred: with PRELOAD 1 a CMP written above ARR applies at the wrap and sets the period")
{
  rig        r;
  auto const t = r.started(2, 10, cntstrt, preload);
  auto const a = t + 3 * cycle;
  r.idle_to(a + cycle);
  r.write(lptim1 + cmp, 20);
  r.idle_to(a + 5 * cycle);
  r.write(lptim1 + icr, cmpm | cmpok);
  r.idle_to(a + 11 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.idle_to(a + 11 * cycle + 21 * cycle);
  CHECK(r.read(lptim1 + cnt) == 21);
  r.idle_to(a + 11 * cycle + 22 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
}

TEST_CASE(
    "inferred: CMP at or above ARR at a start or at a CMP or ARR write with the counter running "
    "logs once and raises under strict, a lost write above ARR logs the lost pair only")
{
  rig strict{true};
  strict.write(lptim1 + cr, enable);
  strict.idle_to(strict.now_ps() + 300 * cycle);
  strict.write(lptim1 + arr, 5);
  strict.idle_to(strict.now_ps() + 4 * cycle);
  strict.write(lptim1 + cmp, 9);
  strict.idle_to(strict.now_ps() + 4 * cycle);
  strict.write(lptim1 + icr, cmpok | arrok);
  CHECK_THROWS_AS(
      static_cast<void>(strict.f->target->mem().write(lptim1 + cr, 4, enable | cntstrt)),
      popcorn::model_error);
  CHECK(strict.read(lptim1 + cr) == enable);
  CHECK(strict.read(lptim1 + cnt) == 0);
  CHECK(strict.pending() == std::nullopt);
  rig        running{true};
  auto const t = running.started(2, 10);
  running.idle_to(t + 10 * cycle);
  CHECK_THROWS_AS(
      static_cast<void>(running.f->target->mem().write(lptim1 + cmp, 4, 12)), popcorn::model_error);
  CHECK(running.read(lptim1 + cmp) == 12);
  running.idle_to(running.now_ps() + 4 * cycle);
  CHECK((running.read(lptim1 + isr) & cmpok) == cmpok);
  rig        lost;
  auto const s = lost.started(2, 10);
  lost.idle_to(s + 10 * cycle);
  lost.write(lptim1 + cmp, 3);
  lost.write(lptim1 + cmp, 12);
  CHECK(lost.warnings("both writes are lost") == 1);
  CHECK(lost.warnings("CMP at or above ARR") == 0);
}

TEST_CASE(
    "RM0351 34.4.10, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI, the "
    "bound of one kernel clock inferred: two CMP or ARR writes in the same kernel clock or one "
    "clock apart lose both, the register reads the second value, no OK flag sets and the counter "
    "keeps the value it had, two clocks apart the second replaces the first")
{
  for(auto const& [reg, flag] : {
          std::pair{arr, arrok},
          std::pair{cmp, cmpok}
  })
  {
    CAPTURE(reg);
    for(auto const gap : {0u, 1u})
    {
      CAPTURE(gap);
      rig        r;
      auto const t = r.started(0, 40);
      r.idle_to(t + 6 * cycle);
      r.write(lptim1 + reg, reg == arr ? 30u : 3u);
      if(gap != 0)
      {
        auto const first = r.now_ps();
        r.step();
        CHECK(r.now_ps() - first == cycle);
      }
      r.write(lptim1 + reg, reg == arr ? 20u : 9u);
      CHECK(r.read(lptim1 + reg) == (reg == arr ? 20u : 9u));
      CHECK(r.warnings("both writes are lost") == 1);
      r.idle_to(t + 20 * cycle);
      CHECK((r.read(lptim1 + isr) & flag) == 0);
      CHECK(r.pending() != std::nullopt);
      if(reg == cmp)
      {
        r.write(lptim1 + icr, cmpm | arrm);
        r.idle_to(t + 47 * cycle);
        CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
      }
      r.idle_to(t + 80 * cycle);
      CHECK(r.read(lptim1 + cnt) == (80 - 3) % 41);
    }
    rig        r;
    auto const t = r.started(0, 40);
    r.idle_to(t + 6 * cycle);
    r.write(lptim1 + reg, reg == arr ? 30u : 3u);
    r.step();
    r.step();
    r.write(lptim1 + reg, reg == arr ? 20u : 9u);
    CHECK(r.warnings("both writes are lost") == 0);
    CHECK(r.warnings("before its OK flag") == 1);
    r.idle_to(t + 12 * cycle);
    CHECK((r.read(lptim1 + isr) & flag) == flag);
  }
  rig strict{true};
  static_cast<void>(strict.started(0, 40));
  strict.write(lptim1 + arr, 30);
  CHECK_THROWS_AS(
      static_cast<void>(strict.f->target->mem().write(lptim1 + arr, 4, 20)), popcorn::model_error);
  CHECK(strict.read(lptim1 + arr) == 30);
}

TEST_CASE(
    "RM0351 34.4.10, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI, ENABLE "
    "written to 0 before the ARROK flag drops a pending ARR write, the register reads the new "
    "value and the next run keeps the old one, the gaps, the after-flag leg and CMP inferred")
{
  for(auto const& [reg, flag] : {
          std::pair{arr, arrok},
          std::pair{cmp, cmpok}
  })
  {
    for(auto const gap : {0u, 1u, 2u, 3u, 10u})
    {
      CAPTURE(reg);
      CAPTURE(gap);
      rig        r;
      auto const t = r.started(0, 10);
      r.idle_to(t + 20 * cycle);
      r.write(lptim1 + icr, cmpm | arrm | cmpok | arrok);
      r.write(lptim1 + reg, reg == arr ? 20u : 8u);
      auto const dropped = gap < 3;
      r.idle_to(r.now_ps() + gap * cycle);
      r.write(lptim1 + cr, 0);
      CHECK(r.read(lptim1 + reg) == (reg == arr ? 20u : 8u));
      r.idle_to(r.now_ps() + 10 * cycle);
      CHECK(((r.read(lptim1 + isr) & flag) == flag) == not dropped);
      r.write(lptim1 + icr, cmpm | arrm | cmpok | arrok);
      r.write(lptim1 + cr, enable);
      r.idle_to(r.now_ps() + 300 * cycle);
      auto const again = r.now_ps();
      r.write(lptim1 + cr, enable | cntstrt);
      auto const b = again + 3 * cycle;
      if(reg == arr)
      {
        r.idle_to(b + 11 * cycle);
        CHECK(r.read(lptim1 + cnt) == (dropped ? 0u : 11u));
        CHECK((r.read(lptim1 + isr) & arrm) == (dropped ? arrm : 0u));
      }
      else
      {
        CHECK(r.pending() == b + (dropped ? 1 : 9) * cycle);
      }
    }
  }
}

TEST_CASE(
    "RM0351 34.4.10, measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, LPTIM1 on LSI, the "
    "bound of one kernel clock inferred: with the 32768 Hz LSE kernel clock a second ARR write 2 "
    "or 100 cycles after the first loses both, one 135 or 160 cycles after replaces it")
{
  for(auto const& [gap, lost] : {
          std::pair{2 * cycle,   true },
          std::pair{100 * cycle, true },
          std::pair{135 * cycle, false},
          std::pair{160 * cycle, false},
  })
  {
    CAPTURE(gap);
    rig r;
    select_lse(r);
    r.write(lptim1 + cr, enable);
    r.idle_to(r.now_ps() + 1000 * cycle);
    auto const at = r.now_ps();
    r.write(lptim1 + arr, 2);
    r.idle_to(at + gap);
    r.write(lptim1 + arr, 9);
    r.idle_to(r.now_ps() + 500 * cycle);
    CHECK(r.read(lptim1 + arr) == 9);
    CHECK(((r.read(lptim1 + isr) & arrok) == arrok) == not lost);
    CHECK(r.warnings("both writes are lost") == (lost ? 1 : 0));
  }
}

TEST_CASE(
    "RM0351 34.4.10, the bound of one kernel clock and the store spacing inferred: at kernel "
    "clocks whose period is not a whole ps, 24 and 48 MHz equal to the core clock and 12 MHz "
    "under a 48 MHz core, two ARR writes one clock apart lose both at every phase, one more "
    "instruction apart the second replaces")
{
  constexpr address rcc_cr = 0x4002'1000;
  struct clock
  {
    std::uint32_t code;
    std::uint32_t apb1;
    std::uint64_t hz;
    std::uint32_t steps;
  };
  for(auto const& [code, apb1, hz, steps] : {
          clock{9,  0, 24'000'000, 1},
          clock{11, 0, 48'000'000, 1},
          clock{11, 5, 12'000'000, 4},
  })
  {
    CAPTURE(hz);
    rig r;
    r.write(rcc_cr, (code << 4) | (1u << 3) | 1u);
    r.write(rcc_cfgr, r.read(rcc_cfgr) | (apb1 << 8));
    r.write(lptim1 + cr, enable);
    r.idle_to(r.now_ps() + 3000 * cycle);
    for(std::uint32_t pair = 0; pair < 16; ++pair)
    {
      CAPTURE(pair);
      r.idle_to(r.now_ps() + (40 + pair) * cycle);
      auto const first = r.now_ps();
      r.write(lptim1 + arr, 2);
      for(std::uint32_t index = 0; index < steps; ++index)
      {
        r.step();
      }
      auto const gap = r.now_ps() - first;
      CHECK(gap >= 1'000'000'000'000 / hz);
      CHECK(gap <= 1'000'000'000'000 / hz + 1);
      r.write(lptim1 + arr, 9);
      r.idle_to(r.now_ps() + 40 * cycle);
      CHECK((r.read(lptim1 + isr) & arrok) == 0);
      CHECK(r.pending() == std::nullopt);
      r.write(lptim1 + icr, arrok);
    }
    r.idle_to(r.now_ps() + 40 * cycle);
    auto const first = r.now_ps();
    r.write(lptim1 + arr, 2);
    for(std::uint32_t index = 0; index <= steps; ++index)
    {
      r.step();
    }
    r.write(lptim1 + arr, 9);
    CHECK(r.now_ps() - first > 1'000'000'000'000 / hz);
    CHECK(r.pending() != std::nullopt);
    r.idle_to(r.now_ps() + 40 * cycle);
    CHECK((r.read(lptim1 + isr) & arrok) == arrok);
  }
}

TEST_CASE(
    "inferred: with PRESC 3 two CMP or ARR writes one kernel clock apart lose both and two clocks "
    "apart the second replaces it, the bound is in kernel clocks")
{
  for(auto const& [reg, flag] : {
          std::pair{arr, arrok},
          std::pair{cmp, cmpok}
  })
  {
    CAPTURE(reg);
    for(auto const steps : {1u, 2u})
    {
      CAPTURE(steps);
      rig r;
      r.write(lptim1 + cfgr, presc(3));
      r.write(lptim1 + cr, enable);
      r.idle_to(r.now_ps() + 40 * cycle);
      auto const first = r.now_ps();
      r.write(lptim1 + reg, 2);
      for(std::uint32_t index = 0; index < steps; ++index)
      {
        r.step();
      }
      CHECK(r.now_ps() - first == steps * cycle);
      r.write(lptim1 + reg, 9);
      CHECK(r.warnings("both writes are lost") == (steps == 1 ? 1 : 0));
      r.idle_to(r.now_ps() + 100 * cycle);
      CHECK(((r.read(lptim1 + isr) & flag) == flag) == (steps == 2));
    }
  }
}

TEST_CASE(
    "inferred: an ARRM still set when a lowered ARR restarts the counter is not set again after "
    "it is cleared")
{
  rig        r;
  auto const t = r.started(0, 60);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 70 * cycle);
  REQUIRE((r.read(lptim1 + isr) & arrm) == arrm);
  r.idle_to(a + 100 * cycle);
  REQUIRE(r.read(lptim1 + cnt) == 100 % 61);
  r.write(lptim1 + arr, 10);
  r.idle_to(a + 100 * cycle + 4 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  r.write(lptim1 + icr, arrm | arrok);
  r.idle_to(a + 100 * cycle + 6 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  r.idle_to(a + 100 * cycle + 15 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
}

TEST_CASE("inferred: an ARR lowered below the counter but under CMP leaves it running past ARR")
{
  rig        r;
  auto const t = r.started(30, 40);
  auto const a = t + 3 * cycle;
  r.idle_to(a + 25 * cycle);
  r.write(lptim1 + icr, arrok);
  r.write(lptim1 + arr, 20);
  r.idle_to(a + 30 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == 0);
  r.idle_to(a + 31 * cycle);
  CHECK((r.read(lptim1 + isr) & cmpm) == cmpm);
  CHECK(r.read(lptim1 + cnt) == 31);
  r.idle_to(a + 32 * cycle);
  CHECK(r.read(lptim1 + cnt) == 0);
  CHECK((r.read(lptim1 + isr) & arrm) == 0);
  r.idle_to(a + 53 * cycle);
  CHECK((r.read(lptim1 + isr) & arrm) == arrm);
}
