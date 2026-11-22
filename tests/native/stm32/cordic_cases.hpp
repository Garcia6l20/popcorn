#pragma once

#include "cordic_engine.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/stm32/board.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cordic_cases
{
namespace core  = popcorn::core;
namespace stm32 = popcorn::periph::stm32;
using popcorn::address;
using popcorn::icount;
using popcorn::part_description;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::stm32_fixture;
using popcorn::testing::sym;
using stm32::cordic_compute;
using stm32::cordic_function;
using stm32::cordic_input;

constexpr std::uint64_t ps_per_s  = 1'000'000'000'000;
constexpr std::uint32_t ien       = 1u << 16;
constexpr std::uint32_t dmaren    = 1u << 17;
constexpr std::uint32_t dmawen    = 1u << 18;
constexpr std::uint32_t nres      = 1u << 19;
constexpr std::uint32_t nargs     = 1u << 20;
constexpr std::uint32_t ressize   = 1u << 21;
constexpr std::uint32_t argsize   = 1u << 22;
constexpr std::uint32_t rrdy      = 1u << 31;
constexpr std::uint64_t samples   = 0x2000'8000;
constexpr std::uint64_t results   = 0x2000'9000;
constexpr std::int32_t  arg2_init = 0x7FFF'FFFF;

constexpr auto csr_of(
    std::uint32_t function,
    std::uint32_t precision,
    std::uint32_t scale = 0,
    std::uint32_t flags = 0) -> std::uint32_t
{
  return function | (precision << 4) | (scale << 8) | flags;
}

constexpr auto cycles(std::uint64_t count, std::uint64_t hz) -> std::uint64_t
{
  return (count * ps_per_s + hz - 1) / hz;
}

struct rig
{
  std::string_view firmware;
  std::string_view ll_firmware;
  auto (*desc)() -> part_description const&;
  std::uint64_t hclk_hz;
  std::uint32_t write_request;
  std::uint32_t read_request;
};

auto the_rig() -> rig const&;

inline auto q31(double value) -> std::int32_t
{
  return static_cast<std::int32_t>(
      std::clamp(std::llround(value * 2147483648.0), -2147483648LL, 2147483647LL));
}

struct bench
{
  rig const&                     r;
  std::unique_ptr<stm32_fixture> f;
  std::vector<core::log_record>  logged;
  core::hook_handle              sink;

  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;

  explicit bench(rig const& which, bool strict = false) : r{which}
  {
    auto options               = popcorn::testing::stm32_options();
    options.strict_peripherals = strict;
    f = std::make_unique<stm32_fixture>(which.desc(), which.firmware, std::move(options));
    f->set("pc", sym(r.firmware, "idle"));
    sink = f->target->add_log_sink([this](core::log_record const& record) {
      if(record.kind == core::log_kind::model_warning and record.peripheral == "CORDIC")
      {
        logged.push_back(record);
      }
    });
    popcorn::testing::enable_clocks(
        *f->target, {
                        {"RCC_AHB1ENR", "CORDICEN"}
    });
  }

  [[nodiscard]] auto at(std::string_view peripheral, std::string_view reg) const -> address
  {
    auto const& desc  = f->target->peripheral(peripheral).description();
    auto const  found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    return desc.base + found->offset;
  }

  [[nodiscard]] auto csr() const -> std::uint32_t
  {
    auto const value = f->target->mem().read(at("CORDIC", "CSR"), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void set_csr(std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at("CORDIC", "CSR"), 4, value).has_value());
  }

  void push(std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at("CORDIC", "WDATA"), 4, value).has_value());
  }

  [[nodiscard]] auto try_push(std::uint32_t value) const -> bool
  {
    try
    {
      return f->target->mem().write(at("CORDIC", "WDATA"), 4, value).has_value();
    }
    catch(popcorn::model_error const&)
    {
      return false;
    }
  }

  [[nodiscard]] auto pop(popcorn::initiator by = popcorn::initiator::cpu) const -> std::uint32_t
  {
    auto&       regs  = f->target->peripheral("CORDIC");
    auto const* found = popcorn::find_register(regs.description(), "RDATA");
    REQUIRE(found != nullptr);
    auto const value = f->target->model("CORDIC")->on_read(
        regs, found->offset, 4, {.pc = 0, .now = icount{0}, .by = by});
    REQUIRE(value.has_value());
    return *value;
  }

  [[nodiscard]] auto pop_narrow(std::uint8_t size, std::uint32_t offset = 8) const -> std::uint32_t
  {
    auto&      regs  = f->target->peripheral("CORDIC");
    auto const value = f->target->model("CORDIC")->on_read(
        regs, offset, size, {.pc = 0, .now = icount{0}, .by = popcorn::initiator::cpu});
    REQUIRE(value.has_value());
    return *value;
  }

  void write_narrow(std::uint32_t offset, std::uint8_t size, std::uint32_t value) const
  {
    auto&      regs = f->target->peripheral("CORDIC");
    auto const old  = regs.peek(offset & ~3u);
    auto const done = f->target->model("CORDIC")->on_write(
        regs, offset, size, old, value, {.pc = 0, .now = icount{0}});
    REQUIRE(done.has_value());
  }

  void set_rcc(std::string_view reg, std::string_view name, std::uint32_t value) const
  {
    auto const& desc  = f->target->peripheral("RCC").description();
    auto const* found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    auto const bits = std::ranges::find(found->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != found->fields.end());
    auto const mask = ((std::uint32_t{1} << bits->width) - 1u) << bits->lsb;
    auto const at   = desc.base + found->offset;
    auto const old  = f->target->mem().read(at, 4);
    REQUIRE(old.has_value());
    REQUIRE(f->target->mem()
                .write(at, 4, (static_cast<std::uint32_t>(*old) & ~mask) | (value << bits->lsb))
                .has_value());
  }

  [[nodiscard]] auto now_ps() const -> std::uint64_t
  {
    return f->target->virtual_clock().time().ps;
  }

  void idle_to(std::uint64_t ps) const
  {
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{100'000'000}, .until_time = vtime{ps}}).reason
        == stop_reason::time);
  }

  [[nodiscard]] auto dues() const -> std::vector<std::uint64_t>
  {
    auto const& units = f->target->description().peripherals;
    auto const  found =
        std::ranges::find(units, std::string_view{"CORDIC"}, &popcorn::peripheral_desc::name);
    REQUIRE(found != units.end());
    auto const                 owner = static_cast<std::uint32_t>(found - units.begin());
    std::vector<std::uint64_t> out;
    for(auto const& event : f->target->snapshot().data().events.pending)
    {
      if(event.id.owner == owner)
      {
        out.push_back(event.due_ps);
      }
    }
    return out;
  }

  [[nodiscard]] auto first_due() const -> std::uint64_t
  {
    auto const all = dues();
    REQUIRE_FALSE(all.empty());
    return all.front();
  }

  [[nodiscard]] auto irq_number() const -> std::uint32_t
  {
    auto const& irqs = f->target->description().irqs;
    auto const  one = std::ranges::find(irqs, std::string{"CORDIC_IRQn"}, &popcorn::irq_desc::name);
    REQUIRE(one != irqs.end());
    return one->number;
  }

  [[nodiscard]] auto irq_pending() const -> bool
  {
    return f->pending(irq_number());
  }

  void clear_irq() const
  {
    auto const number = irq_number();
    REQUIRE(f->target->mem()
                .write(0xE000'E280u + 4 * (number / 32), 4, 1u << (number % 32))
                .has_value());
  }

  [[nodiscard]] auto cycle_ps(std::uint64_t count) const -> std::uint64_t
  {
    return cycles(count, r.hclk_hz);
  }

  void write_of(std::string_view peripheral, std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(at(peripheral, reg), 4, value).has_value());
  }

  [[nodiscard]] auto read_of(std::string_view peripheral, std::string_view reg) const
      -> std::uint32_t
  {
    auto const value = f->target->mem().read(at(peripheral, reg), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void put_word(std::uint64_t where, std::uint32_t value) const
  {
    REQUIRE(f->target->mem().write(where, 4, value).has_value());
  }

  [[nodiscard]] auto word(std::uint64_t where) const -> std::uint32_t
  {
    auto const value = f->target->mem().read(where, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  void dma_channel(
      std::size_t   index,
      std::uint32_t transfer1,
      std::uint32_t transfer2,
      std::uint32_t bytes,
      std::uint64_t source,
      std::uint64_t destination) const
  {
    auto const prefix = std::format("GPDMA_C{}", index);
    write_of("GPDMA1", prefix + "TR1", transfer1);
    write_of("GPDMA1", prefix + "TR2", transfer2);
    write_of("GPDMA1", prefix + "BR1", bytes);
    write_of("GPDMA1", prefix + "SAR", static_cast<std::uint32_t>(source));
    write_of("GPDMA1", prefix + "DAR", static_cast<std::uint32_t>(destination));
    write_of("GPDMA1", prefix + "LLR", 0);
    write_of("GPDMA1", prefix + "FCR", (1u << 8) | (1u << 9));
    write_of("GPDMA1", prefix + "CR", 1u);
  }

  [[nodiscard]] auto dma_left(std::size_t index) const -> std::uint32_t
  {
    return read_of("GPDMA1", std::format("GPDMA_C{}BR1", index)) & 0xFFFF;
  }
};

inline auto expect(
    cordic_function function,
    unsigned        precision,
    unsigned        scale,
    std::int32_t    arg1,
    std::int32_t    arg2 = arg2_init) -> stm32::cordic_result
{
  return cordic_compute({function, precision, scale, arg1, arg2});
}

inline void start_function(
    bench const&  b,
    std::uint32_t function,
    std::uint32_t precision,
    std::uint32_t flags = 0)
{
  b.set_csr(csr_of(function, precision, 0, flags));
}

TEST_CASE("RM0456 25.4 and RM0481 20.4: the registers reset to CSR 0x50, WDATA 0 and RDATA 0")
{
  bench const b{the_rig()};
  CHECK(b.csr() == 0x50);
  CHECK(b.pop(popcorn::initiator::debugger) == 0);
  CHECK(b.dues().empty());
  CHECK_FALSE(b.irq_pending());
}

TEST_CASE(
    "measured, board-checks 21 row 6: RRDY rises PRECISION + 3 HCLK cycles after the write that "
    "completes the arguments, for PRECISION 1, 5 and 15")
{
  for(std::uint32_t precision : {1u, 5u, 15u})
  {
    CAPTURE(precision);
    bench const b{the_rig()};
    start_function(b, 0, precision);
    auto const begin = b.now_ps();
    b.push(static_cast<std::uint32_t>(q31(0.25)));
    auto const due = begin + b.cycle_ps(precision + 3);
    REQUIRE(b.dues().size() == 1);
    CHECK(b.first_due() == due);
    CHECK((b.csr() & rrdy) == 0);
    b.idle_to(due + b.cycle_ps(1));
    CHECK((b.csr() & rrdy) != 0);
    auto const want = expect(cordic_function::cosine, precision, 0, q31(0.25));
    CHECK(static_cast<std::int32_t>(b.pop()) == want.res1);
    CHECK((b.csr() & rrdy) == 0);
  }
}

TEST_CASE(
    "RRDY rises PRECISION + 3 cycles of the HCLK of the launch: an AHB prescaler change before a "
    "launch gives the new latency")
{
  bench const b{the_rig()};
  start_function(b, 0, 5);
  auto const first = b.now_ps();
  b.push(static_cast<std::uint32_t>(q31(0.25)));
  CHECK(b.first_due() == first + b.cycle_ps(8));
  b.idle_to(b.first_due() + b.cycle_ps(2));
  static_cast<void>(b.pop());
  b.set_rcc("RCC_CFGR2", "HPRE", 0b1000);
  auto const hz    = the_rig().hclk_hz / 2;
  auto const begin = b.now_ps();
  b.push(static_cast<std::uint32_t>(q31(0.25)));
  REQUIRE(b.dues().size() == 1);
  CHECK(b.first_due() == begin + cycles(8, hz));
  b.idle_to(b.first_due() + b.cycle_ps(2));
  CHECK(
      static_cast<std::int32_t>(b.pop()) == expect(cordic_function::cosine, 5, 0, q31(0.25)).res1);
  start_function(b, 0, 1);
  auto const second = b.now_ps();
  b.push(static_cast<std::uint32_t>(q31(0.25)));
  REQUIRE(b.dues().size() == 1);
  CHECK(b.first_due() == second + cycles(4, hz));
}

TEST_CASE("a write launches only with the right argument count: NARGS 1 needs two writes")
{
  bench const b{the_rig()};
  start_function(b, 0, 5, nargs);
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  CHECK(b.dues().empty());
  b.push(static_cast<std::uint32_t>(q31(0.5)));
  CHECK(b.dues().size() == 1);
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  auto const want = expect(cordic_function::cosine, 5, 0, q31(0.1), q31(0.5));
  CHECK(static_cast<std::int32_t>(b.pop()) == want.res1);
}

TEST_CASE(
    "measured, board-checks 21 row 8: ARG2 resets to 0x7FFFFFFF and keeps its last value across a "
    "FUNC change and CSR writes until a reset")
{
  bench const b{the_rig()};
  start_function(b, 0, 6, nargs);
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.push(static_cast<std::uint32_t>(q31(0.5)));
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  static_cast<void>(b.pop());
  start_function(b, 1, 6);
  b.push(static_cast<std::uint32_t>(q31(0.2)));
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  auto const kept = expect(cordic_function::sine, 6, 0, q31(0.2), q31(0.5));
  CHECK(static_cast<std::int32_t>(b.pop()) == kept.res1);
  start_function(b, 0, 6, 0);
  b.push(static_cast<std::uint32_t>(q31(0.2)));
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  auto const still = expect(cordic_function::cosine, 6, 0, q31(0.2), q31(0.5));
  CHECK(static_cast<std::int32_t>(b.pop()) == still.res1);
  popcorn::testing::rcc_reset_pulse(*b.f, "RCC_AHB1RSTR", "CORDICRST");
  start_function(b, 0, 6);
  b.push(static_cast<std::uint32_t>(q31(0.2)));
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  auto const fresh = expect(cordic_function::cosine, 6, 0, q31(0.2), arg2_init);
  CHECK(static_cast<std::int32_t>(b.pop()) == fresh.res1);
}

TEST_CASE("NRES 1 reads RES1 then RES2 and RRDY clears at the second read only")
{
  bench const b{the_rig()};
  start_function(b, 0, 6, nres);
  b.push(static_cast<std::uint32_t>(q31(0.3)));
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  auto const want = expect(cordic_function::cosine, 6, 0, q31(0.3));
  CHECK(static_cast<std::int32_t>(b.pop()) == want.res1);
  CHECK((b.csr() & rrdy) != 0);
  CHECK(static_cast<std::int32_t>(b.pop()) == want.res2);
  CHECK((b.csr() & rrdy) == 0);
}

TEST_CASE("NRES 0 gives RES1 in one read and leaves RES2 unread")
{
  bench const b{the_rig()};
  start_function(b, 0, 6);
  b.push(static_cast<std::uint32_t>(q31(0.3)));
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  static_cast<void>(b.pop());
  CHECK((b.csr() & rrdy) == 0);
  CHECK(b.logged.empty());
}

TEST_CASE("ARGSIZE 1 packs both q1.15 arguments in one write and RESSIZE 1 returns both results")
{
  bench const b{the_rig()};
  start_function(b, 0, 6, argsize | ressize);
  auto const a1 = static_cast<std::uint32_t>(q31(0.1)) >> 16;
  auto const a2 = static_cast<std::uint32_t>(q31(0.5)) >> 16;
  b.push(a1 | (a2 << 16));
  CHECK(b.dues().size() == 1);
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  auto const want = cordic_compute(
      {cordic_function::cosine, 6, 0, static_cast<std::int32_t>(a1 << 16),
       static_cast<std::int32_t>(a2 << 16)});
  auto const word = b.pop();
  CHECK((word & 0xFFFF) == (static_cast<std::uint32_t>(stm32::cordic_to_q15(want.res1)) & 0xFFFF));
  CHECK((word >> 16) == (static_cast<std::uint32_t>(stm32::cordic_to_q15(want.res2)) & 0xFFFF));
  CHECK((b.csr() & rrdy) == 0);
}

TEST_CASE("IEN and RRDY hold CORDIC_IRQn, a read of RDATA clears it, IEN 0 raises nothing")
{
  bench const b{the_rig()};
  start_function(b, 0, 5, ien);
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  CHECK_FALSE(b.irq_pending());
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  CHECK(b.irq_pending());
  b.clear_irq();
  CHECK(b.irq_pending());
  static_cast<void>(b.pop());
  b.clear_irq();
  CHECK_FALSE(b.irq_pending());
  start_function(b, 0, 5);
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  b.clear_irq();
  CHECK_FALSE(b.irq_pending());
}

TEST_CASE(
    "a write during a run is pending and starts when the result is read, a third write replaces it")
{
  bench const b{the_rig()};
  start_function(b, 0, 5);
  auto const begin = b.now_ps();
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.push(static_cast<std::uint32_t>(q31(0.2)));
  b.push(static_cast<std::uint32_t>(q31(0.3)));
  CHECK(b.dues().size() == 1);
  auto const first = begin + b.cycle_ps(8);
  b.idle_to(first);
  CHECK(static_cast<std::int32_t>(b.pop()) == expect(cordic_function::cosine, 5, 0, q31(0.1)).res1);
  REQUIRE(b.dues().size() == 1);
  CHECK(b.first_due() == first + b.cycle_ps(8));
  b.idle_to(first + b.cycle_ps(8));
  CHECK(static_cast<std::int32_t>(b.pop()) == expect(cordic_function::cosine, 5, 0, q31(0.3)).res1);
  CHECK(b.dues().empty());
}

TEST_CASE(
    "a read well before the end of a run gives the result at once and the next one starts at the "
    "end")
{
  bench const b{the_rig()};
  start_function(b, 0, 15);
  auto const begin = b.now_ps();
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.push(static_cast<std::uint32_t>(q31(0.2)));
  auto const first = begin + b.cycle_ps(18);
  b.idle_to(begin + b.cycle_ps(2));
  CHECK(
      static_cast<std::int32_t>(b.pop()) == expect(cordic_function::cosine, 15, 0, q31(0.1)).res1);
  REQUIRE(b.dues().size() == 1);
  CHECK(b.first_due() == first + b.cycle_ps(18));
}

TEST_CASE("a CSR write during a run leaves the running calculation and its end alone")
{
  bench const b{the_rig()};
  start_function(b, 0, 5);
  auto const begin = b.now_ps();
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  start_function(b, 1, 1);
  CHECK(b.first_due() == begin + b.cycle_ps(8));
  b.idle_to(begin + b.cycle_ps(8));
  CHECK(static_cast<std::int32_t>(b.pop()) == expect(cordic_function::cosine, 5, 0, q31(0.1)).res1);
}

TEST_CASE("inferred: a byte read of CSR or WDATA logs one warning and reads the stored lane")
{
  bench const b{the_rig()};
  CHECK(b.pop_narrow(1, 0) == 0x50);
  CHECK(b.logged.size() == 1);
  CHECK(b.pop_narrow(2, 4) == 0);
  CHECK(b.logged.size() == 1);
}

TEST_CASE("inferred: under strict_peripherals a narrow read of CSR raises")
{
  bench const b{the_rig(), true};
  CHECK_THROWS_AS(static_cast<void>(b.pop_narrow(1, 0)), popcorn::model_error);
}

TEST_CASE(
    "inferred: a CPU read of RDATA drops the read request, so a channel enabled afterwards moves "
    "nothing until the next result")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  b.set_csr(csr_of(0, 6, 0, dmaren));
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.idle_to(b.now_ps() + b.cycle_ps(9));
  static_cast<void>(b.pop());
  b.put_word(results, 0xDEAD'BEEF);
  b.dma_channel(1, 0xA0002, the_rig().read_request, 4, b.at("CORDIC", "RDATA"), results);
  b.idle_to(b.now_ps() + b.cycle_ps(60));
  CHECK(b.dma_left(1) == 4);
  CHECK(b.word(results) == 0xDEAD'BEEF);
  b.push(static_cast<std::uint32_t>(q31(0.2)));
  b.idle_to(b.now_ps() + b.cycle_ps(60));
  CHECK(b.dma_left(1) == 0);
  CHECK(
      static_cast<std::int32_t>(b.word(results))
      == expect(cordic_function::cosine, 6, 0, q31(0.2)).res1);
}

TEST_CASE("inferred: a read with no result and no calculation reads 0 with one warning")
{
  bench const b{the_rig()};
  CHECK(b.pop() == 0);
  CHECK(b.pop() == 0);
  CHECK(b.logged.size() == 1);
}

TEST_CASE("inferred: under strict_peripherals an extraneous read raises and a narrow access raises")
{
  bench const b{the_rig(), true};
  CHECK_THROWS_AS(static_cast<void>(b.pop()), popcorn::model_error);
  CHECK_THROWS_AS(b.write_narrow(0, 1, 0xFF), popcorn::model_error);
  CHECK_THROWS_AS(static_cast<void>(b.pop_narrow(2)), popcorn::model_error);
  CHECK(b.csr() == 0x50);
}

TEST_CASE("inferred: a byte or halfword access to CSR and WDATA is ignored with one warning")
{
  bench const b{the_rig()};
  b.write_narrow(0, 1, 0x7);
  b.write_narrow(0, 2, 0x7);
  b.write_narrow(4, 1, 0x55);
  CHECK(b.csr() == 0x50);
  CHECK(b.dues().empty());
  CHECK(b.logged.size() == 1);
  CHECK(b.pop_narrow(1, 0) == 0x50);
}

TEST_CASE("inferred: a reserved FUNC or PRECISION 0 ends in the usual time with 0 and one warning")
{
  for(auto const csr : {csr_of(12, 5), csr_of(0, 0)})
  {
    CAPTURE(csr);
    bench const b{the_rig()};
    b.set_csr(csr);
    auto const begin = b.now_ps();
    b.push(static_cast<std::uint32_t>(q31(0.3)));
    REQUIRE(b.dues().size() == 1);
    auto const cycles_run = csr == csr_of(0, 0) ? 3u : 8u;
    CHECK(b.first_due() == begin + b.cycle_ps(cycles_run));
    b.idle_to(b.first_due());
    CHECK(b.pop() == 0);
    CHECK(b.logged.size() == 1);
  }
}

TEST_CASE("inferred: an ln or sqrt argument outside the window of its SCALE logs one warning")
{
  bench const b{the_rig()};
  b.set_csr(csr_of(8, 5, 4));
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  static_cast<void>(b.pop());
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  static_cast<void>(b.pop());
  CHECK(b.logged.size() == 1);
  b.set_csr(csr_of(8, 5, 4));
  b.push(static_cast<std::uint32_t>(q31(0.5)));
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  CHECK(b.logged.size() == 1);
}

TEST_CASE("under strict_peripherals an out of range argument raises and the calculation still ends")
{
  bench const b{the_rig(), true};
  b.set_csr(csr_of(9, 5, 0));
  CHECK_FALSE(b.try_push(static_cast<std::uint32_t>(q31(0.9))));
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  CHECK((b.csr() & rrdy) != 0);
}

TEST_CASE("every function gives the result of the engine through the registers")
{
  struct leg
  {
    cordic_function function;
    std::uint32_t   scale;
    double          arg1;
    double          arg2;
  };
  for(auto const& [function, scale, arg1, arg2] : {
          leg{cordic_function::cosine,     0, 0.3,  0.8},
          leg{cordic_function::sine,       0, -0.4, 0.7},
          leg{cordic_function::phase,      0, 0.3,  0.4},
          leg{cordic_function::modulus,    0, -0.3, 0.4},
          leg{cordic_function::arctangent, 0, 0.5,  0.0},
          leg{cordic_function::cosh,       1, 0.3,  0.0},
          leg{cordic_function::sinh,       1, -0.3, 0.0},
          leg{cordic_function::arctanh,    1, 0.3,  0.0},
          leg{cordic_function::ln,         2, 0.4,  0.0},
          leg{cordic_function::sqrt,       0, 0.4,  0.0},
  })
  {
    CAPTURE(static_cast<int>(function));
    bench const b{the_rig()};
    b.set_csr(csr_of(static_cast<std::uint32_t>(function), 6, scale, nres | nargs));
    b.push(static_cast<std::uint32_t>(q31(arg1)));
    b.push(static_cast<std::uint32_t>(q31(arg2 == 0.0 ? 0.5 : arg2)));
    b.idle_to(b.now_ps() + b.cycle_ps(9));
    auto const want = expect(function, 6, scale, q31(arg1), q31(arg2 == 0.0 ? 0.5 : arg2));
    CHECK(static_cast<std::int32_t>(b.pop()) == want.res1);
    CHECK(static_cast<std::int32_t>(b.pop()) == want.res2);
    CHECK(b.logged.empty());
  }
}

TEST_CASE("an RCC CORDICRST during a run drops it: no event, CSR and ARG2 back to reset")
{
  bench const b{the_rig()};
  start_function(b, 0, 5, ien | nargs);
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.push(static_cast<std::uint32_t>(q31(0.5)));
  CHECK(b.dues().size() == 1);
  popcorn::testing::rcc_reset_pulse(*b.f, "RCC_AHB1RSTR", "CORDICRST");
  CHECK(b.dues().empty());
  CHECK(b.csr() == 0x50);
  b.idle_to(b.now_ps() + b.cycle_ps(20));
  CHECK((b.csr() & rrdy) == 0);
  CHECK_FALSE(b.irq_pending());
}

TEST_CASE("a snapshot taken during a run restores into a never-reset machine and ends it on time")
{
  bench const b{the_rig()};
  start_function(b, 0, 5, nres);
  b.push(static_cast<std::uint32_t>(q31(0.3)));
  auto const    due     = b.first_due();
  auto const    bytes   = core::encode_snapshot(b.f->target->snapshot().data());
  auto          options = popcorn::testing::stm32_options();
  stm32_fixture fresh{
      popcorn::testing::no_reset, the_rig().desc(), the_rig().firmware, std::move(options)};
  fresh.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  REQUIRE(
      fresh.run_to_stop({.max_instructions = icount{100'000'000}, .until_time = vtime{due}}).reason
      == stop_reason::time);
  auto&       regs  = fresh.target->peripheral("CORDIC");
  auto const* found = popcorn::find_register(regs.description(), "RDATA");
  auto const  first = fresh.target->model("CORDIC")->on_read(
      regs, found->offset, 4, {.pc = 0, .now = icount{0}, .by = popcorn::initiator::cpu});
  REQUIRE(first.has_value());
  CHECK(static_cast<std::int32_t>(*first) == expect(cordic_function::cosine, 5, 0, q31(0.3)).res1);
  auto const second = fresh.target->model("CORDIC")->on_read(
      regs, found->offset, 4, {.pc = 0, .now = icount{0}, .by = popcorn::initiator::cpu});
  REQUIRE(second.has_value());
  CHECK(static_cast<std::int32_t>(*second) == expect(cordic_function::cosine, 5, 0, q31(0.3)).res2);
}

TEST_CASE("a debugger read of RDATA has no effect on RRDY or the results")
{
  bench const b{the_rig()};
  start_function(b, 0, 5);
  b.push(static_cast<std::uint32_t>(q31(0.1)));
  b.idle_to(b.now_ps() + b.cycle_ps(8));
  static_cast<void>(b.pop(popcorn::initiator::debugger));
  CHECK((b.csr() & rrdy) != 0);
  CHECK(
      b.pop() == static_cast<std::uint32_t>(expect(cordic_function::cosine, 5, 0, q31(0.1)).res1));
}

TEST_CASE(
    "RM0456 25.3.9: DMAWEN and DMAREN move a 16-sample buffer through the CORDIC in both "
    "directions")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  constexpr unsigned              count = 16;
  std::array<std::int32_t, count> input{};
  for(unsigned i = 0; i < count; ++i)
  {
    input[i] = q31(-0.9 + 0.1 * i);
    b.put_word(samples + 4 * i, static_cast<std::uint32_t>(input[i]));
    b.put_word(results + 4 * i, 0xDEAD'BEEF);
  }
  b.set_csr(csr_of(0, 6, 0, dmawen | dmaren));
  b.dma_channel(
      0, 0x2000A, the_rig().write_request | (1u << 10), 4 * count, samples,
      b.at("CORDIC", "WDATA"));
  b.dma_channel(1, 0xA0002, the_rig().read_request, 4 * count, b.at("CORDIC", "RDATA"), results);
  b.idle_to(b.now_ps() + b.cycle_ps(count * 16 + 80));
  for(unsigned i = 0; i < count; ++i)
  {
    CAPTURE(i);
    CHECK(
        static_cast<std::int32_t>(b.word(results + 4 * i))
        == expect(cordic_function::cosine, 6, 0, input[i]).res1);
  }
  CHECK(b.dma_left(0) == 0);
  CHECK(b.dma_left(1) == 0);
  CHECK((b.csr() & rrdy) == 0);
}

TEST_CASE("DMAREN alone moves the results the CPU's writes make, one word per result")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  b.set_csr(csr_of(1, 6, 0, dmaren));
  for(unsigned i = 0; i < 4; ++i)
  {
    b.put_word(results + 4 * i, 0xDEAD'BEEF);
  }
  b.dma_channel(1, 0xA0002, the_rig().read_request, 16, b.at("CORDIC", "RDATA"), results);
  for(unsigned i = 0; i < 4; ++i)
  {
    CAPTURE(i);
    b.push(static_cast<std::uint32_t>(q31(0.1 * (i + 1))));
    b.idle_to(b.now_ps() + b.cycle_ps(40));
    CHECK(
        static_cast<std::int32_t>(b.word(results + 4 * i))
        == expect(cordic_function::sine, 6, 0, q31(0.1 * (i + 1))).res1);
    CHECK(b.dma_left(1) == 12 - 4 * i);
  }
}

TEST_CASE("DMAWEN alone feeds the arguments: the first launches, the second waits pending")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  b.set_csr(csr_of(0, 6, 0, dmawen));
  for(unsigned i = 0; i < 4; ++i)
  {
    b.put_word(samples + 4 * i, static_cast<std::uint32_t>(q31(0.1 * (i + 1))));
  }
  b.dma_channel(
      0, 0x2000A, the_rig().write_request | (1u << 10), 16, samples, b.at("CORDIC", "WDATA"));
  b.idle_to(b.now_ps() + b.cycle_ps(30));
  CHECK(b.dma_left(0) == 8);
  CHECK((b.csr() & rrdy) != 0);
  CHECK(static_cast<std::int32_t>(b.pop()) == expect(cordic_function::cosine, 6, 0, q31(0.1)).res1);
  b.idle_to(b.now_ps() + b.cycle_ps(30));
  CHECK(b.dma_left(0) == 4);
}

TEST_CASE("DMAWEN 0 and DMAREN 0 raise no request: channels set up on both signals move nothing")
{
  bench const b{the_rig()};
  popcorn::testing::enable_clocks(
      *b.f->target, {
                        {"RCC_AHB1ENR", "GPDMA1EN"}
  });
  b.put_word(samples, static_cast<std::uint32_t>(q31(0.1)));
  b.put_word(results, 0xDEAD'BEEF);
  b.set_csr(csr_of(0, 6));
  b.dma_channel(
      0, 0x2000A, the_rig().write_request | (1u << 10), 4, samples, b.at("CORDIC", "WDATA"));
  b.dma_channel(1, 0xA0002, the_rig().read_request, 4, b.at("CORDIC", "RDATA"), results);
  b.push(static_cast<std::uint32_t>(q31(0.2)));
  b.idle_to(b.now_ps() + b.cycle_ps(60));
  CHECK(b.dma_left(0) == 4);
  CHECK(b.dma_left(1) == 4);
  CHECK(b.word(results) == 0xDEAD'BEEF);
}

TEST_CASE(
    "the LL firmware gives the engine result of 16 angles through the registers in the "
    "zero-overhead, polled, interrupt and DMA modes")
{
  std::uint64_t zero_overhead_ps = 0;
  std::uint64_t polled_ps        = 0;
  for(auto const entry : {"zero_overhead", "polled", "interrupt", "dma"})
  {
    CAPTURE(entry);
    auto const&   r = the_rig();
    stm32_fixture f{r.desc(), r.ll_firmware, popcorn::testing::stm32_options()};
    REQUIRE(
        f.run_to_stop({.max_instructions = icount{1'000'000}, .until = sym(r.ll_firmware, "main")})
            .reason
        == stop_reason::address);
    f.set("pc", sym(r.ll_firmware, entry));
    auto const started = f.target->virtual_clock().time().ps;
    auto const stopped = f.run_to_stop({.max_instructions = icount{20'000'000}});
    CAPTURE(stopped.detail);
    REQUIRE(stopped.reason == stop_reason::user);
    auto const elapsed = f.target->virtual_clock().time().ps - started;
    if(std::string_view{entry} == "zero_overhead")
    {
      zero_overhead_ps = elapsed;
    }
    if(std::string_view{entry} == "polled")
    {
      polled_ps = elapsed;
    }
    auto const word = [&](std::uint64_t where) {
      auto const value = f.target->mem().read(where, 4);
      REQUIRE(value.has_value());
      return static_cast<std::int32_t>(*value);
    };
    CHECK(word(sym(r.ll_firmware, "done")) == 16);
    for(unsigned i = 0; i < 16; ++i)
    {
      CAPTURE(i);
      auto const angle = word(sym(r.ll_firmware, "angles") + 4 * i);
      auto const want  = expect(cordic_function::cosine, 6, 0, angle);
      CHECK(word(sym(r.ll_firmware, "results") + 8 * i) == want.res1);
      CHECK(word(sym(r.ll_firmware, "results") + 8 * i + 4) == want.res2);
    }
  }
  CHECK(zero_overhead_ps != 0);
  CHECK(zero_overhead_ps < polled_ps);
}
}
