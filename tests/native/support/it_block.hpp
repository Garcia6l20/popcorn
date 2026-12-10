#pragma once

#include <popcorn/core/machine.hpp>

#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

/**
 * @brief Thumb code with IT blocks and the checks that stepping through it matches a continuous
 *        run, shared by the core and Cortex-M test programs.
 */
namespace popcorn::testing::it_block
{
/** @brief Address the code goes to, in the SRAM of the core test description and the U575. */
inline constexpr address code_at = 0x2008'6000;
/** @brief Code that bx lr and pop {pc} return to: a nop, then a branch to itself. */
inline constexpr address return_at = 0x2008'6800;
/** @brief Word the code reads and writes through r0. */
inline constexpr address data_at = 0x2008'7000;
/** @brief Initial stack pointer. The word there holds return_at for pop {pc}. */
inline constexpr address stack_at = 0x2008'7800;
/** @brief Value of the word at data_at before each case. */
inline constexpr std::uint32_t data_start = 0x100;
/** @brief IT[7:0] in xPSR. */
inline constexpr std::uint32_t xpsr_it = 0x0600'fc00;
/** @brief xPSR with only the Thumb bit set. */
inline constexpr std::uint32_t xpsr_thumb = 0x0100'0000;

/** @brief A nop. */
inline constexpr std::uint16_t nop = 0xbf00;
/** @brief A branch to itself. */
inline constexpr std::uint16_t b_self = 0xe7fe;
/** @brief cmp r1, #0. */
inline constexpr std::uint16_t cmp_r1 = 0x2900;
/** @brief ittt pl. */
inline constexpr std::uint16_t ittt_pl = 0xbf5e;
/** @brief itt pl. */
inline constexpr std::uint16_t itt_pl = 0xbf5c;
/** @brief ldr r3, [r0]. */
inline constexpr std::uint16_t ldr_r3 = 0x6803;
/** @brief str r3, [r0]. */
inline constexpr std::uint16_t str_r3 = 0x6003;
/** @brief add r3, #1, adds outside an IT block. */
inline constexpr std::uint16_t add_r3_1 = 0x3301;
/** @brief add r3, #2, adds outside an IT block. */
inline constexpr std::uint16_t add_r3_2 = 0x3302;
/** @brief bx lr. */
inline constexpr std::uint16_t bx_lr = 0x4770;

/** @brief Code from code_at with an IT block, ending in a branch to itself. */
struct body
{
  /** @brief What the block holds. */
  std::string_view name;
  /** @brief Halfwords from code_at. */
  std::vector<std::uint16_t> code;
};

/** @brief `cmp r1, #0`, `ittt pl` over a load, a 32-bit orr.w and a store of the word at r0. */
inline auto load_or_store() -> body
{
  return {
      "ittt pl over ldr, a 32-bit orr.w and str",
      {cmp_r1, ittt_pl, ldr_r3, 0xea43, 0x0302, str_r3, nop, nop, b_self}
  };
}

/** @brief The bodies of the walk cases, each ending in a branch to itself. */
inline auto bodies() -> std::vector<body>
{
  return {
      load_or_store(),
      {"ittee eq over four adds",   {cmp_r1, 0xbf07, 0x3301, 0x3302, 0x3304, 0x3308, nop, b_self}    },
      {"itt eq ending in b",        {cmp_r1, 0xbf04, add_r3_1, 0xe002, nop, nop, b_self, nop, b_self}},
      {"itt eq ending in bx lr",    {cmp_r1, 0xbf04, add_r3_1, bx_lr, nop, b_self}                   },
      {"itt eq ending in pop {pc}", {cmp_r1, 0xbf04, add_r3_1, 0xbd00, nop, b_self}                  },
  };
}

/** @brief r1 values: cmp r1, #0 then makes eq and pl true, both false, or pl true and eq false. */
inline constexpr std::array<std::uint32_t, 3> conditions{0, 0xffff'ffff, 1};

/** @brief What the cases compare after each instruction. */
struct state
{
  /** @brief Program counter. */
  address pc{};
  /** @brief xPSR, IT state included. */
  std::uint32_t xpsr{};
  /** @brief Instruction count of the clock. */
  std::uint64_t count{};
  /** @brief Virtual time in picoseconds. */
  std::uint64_t ps{};
  /** @brief r3, which the bodies compute in. */
  std::uint32_t r3{};
  /** @brief The word at data_at. */
  std::uint32_t data{};

  /** @brief Member-wise equality. */
  friend auto operator==(state const&, state const&) -> bool = default;
};

/** @brief Reads a register by name. */
inline auto reg(core::machine& target, std::string_view name) -> std::uint32_t
{
  return static_cast<std::uint32_t>(target.regs().read(*target.regs().find(name)));
}

/** @brief Writes a register by name. */
inline void set(core::machine& target, std::string_view name, std::uint32_t value)
{
  target.regs().write(*target.regs().find(name), value);
}

/** @brief Writes @p halves from @p at on. */
inline void put(core::machine& target, address at, std::span<std::uint16_t const> halves)
{
  for(auto const half : halves)
  {
    REQUIRE(target.mem().write(at, 2, half));
    at += 2;
  }
}

/** @brief Writes @p halves from @p at on. */
inline void put(core::machine& target, address at, std::initializer_list<std::uint16_t> halves)
{
  put(target, at, std::span{halves.begin(), halves.size()});
}

/**
 * @brief Writes @p code at @p at, the return code, the stack and the data word, and sets what
 *        the code reads: r0 data_at, r1 @p r1, r2 @p r2, r3 0, sp, lr return_at, pc @p at, then
 *        xPSR with the flags and the IT state clear.
 */
inline void prepare(
    core::machine&                 target,
    std::span<std::uint16_t const> code,
    std::uint32_t                  r1,
    address                        at = code_at,
    std::uint32_t                  r2 = 1)
{
  put(target, at, code);
  put(target, return_at, {nop, b_self});
  REQUIRE(target.mem().write(stack_at, 4, return_at | 1u));
  REQUIRE(target.mem().write(data_at, 4, data_start));
  set(target, "r0", data_at);
  set(target, "r1", r1);
  set(target, "r2", r2);
  set(target, "r3", 0);
  set(target, "sp", stack_at);
  set(target, "lr", return_at | 1u);
  set(target, "pc", at | 1u);
  set(target, "xpsr", xpsr_thumb);
}

/** @brief The state of @p target now. */
inline auto capture(core::machine& target) -> state
{
  auto const data = target.mem().read(data_at, 4);
  REQUIRE(data.has_value());
  return {
      .pc    = reg(target, "pc"),
      .xpsr  = reg(target, "xpsr"),
      .count = target.virtual_clock().now().value,
      .ps    = target.virtual_clock().time().ps,
      .r3    = reg(target, "r3"),
      .data  = *data,
  };
}

/** @brief Runs exactly @p n instructions in one slice. */
inline auto step(core::machine& target, std::uint64_t n = 1) -> core::slice_result
{
  return target.run_slice(
      {.wall_budget = std::chrono::seconds{10}, .exact_instructions = icount{n}});
}

/** @brief Runs one slice to @p at, nothing else bounding it but an instruction cap. */
inline auto until(core::machine& target, address at) -> core::slice_result
{
  return target.run_slice(
      {.max_instructions = icount{1000}, .wall_budget = std::chrono::seconds{10}, .until = at});
}

/**
 * @brief Steps one instruction at a time until the branch to itself at the end runs once.
 * @return The state before the first step, then after each step.
 */
inline auto walk(core::machine& target) -> std::vector<state>
{
  std::vector<state> states{capture(target)};
  for(int i = 0; i < 24; ++i)
  {
    auto const result = step(target);
    REQUIRE(result.stopped.has_value());
    REQUIRE(result.stopped->reason == stop_reason::budget);
    REQUIRE(result.executed.value == 1);
    states.push_back(capture(target));
    if(states.back().pc == states[states.size() - 2].pc)
    {
      return states;
    }
  }
  FAIL("no branch to itself within 24 steps");
  return states;
}

/**
 * @brief Checks that one-instruction steps through @p code reach each address with the pc,
 *        xPSR, count, time, r3 and data word of a continuous run stopped there by until, and
 *        that exact_instructions = n ends where n single steps end, for every n up to one past
 *        the end.
 * @param make Makes a fresh fixture, whose `target` is the machine.
 * @return The states of the walk.
 */
template <typename Make>
auto check_walk(
    Make const&                    make,
    std::span<std::uint16_t const> code,
    std::uint32_t                  r1,
    address                        at = code_at) -> std::vector<state>
{
  auto stepped = make();
  prepare(*stepped.target, code, r1, at);
  auto const states    = walk(*stepped.target);
  auto       until_run = make();
  prepare(*until_run.target, code, r1, at);
  for(std::size_t index = 1; index + 1 < states.size(); ++index)
  {
    CAPTURE(index);
    auto const result = until(*until_run.target, states[index].pc);
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == stop_reason::address);
    CHECK(capture(*until_run.target) == states[index]);
  }
  for(std::size_t n = 1; n < states.size(); ++n)
  {
    CAPTURE(n);
    auto exact = make();
    prepare(*exact.target, code, r1, at);
    auto const result = step(*exact.target, n);
    CHECK(result.executed.value == n);
    CHECK(capture(*exact.target) == states[n]);
  }
  return states;
}

/** @brief The stacked pc and xPSR of a basic frame at the current stack pointer. */
inline auto stacked(core::machine& target) -> std::pair<address, std::uint32_t>
{
  auto const sp   = reg(target, "sp");
  auto const pc   = target.mem().read(sp + 24, 4);
  auto const xpsr = target.mem().read(sp + 28, 4);
  REQUIRE(pc.has_value());
  REQUIRE(xpsr.has_value());
  return {static_cast<address>(*pc), static_cast<std::uint32_t>(*xpsr)};
}

/**
 * @brief Checks an interrupt pended before each step of a walk through @p code: the next step
 *        enters the handler at @p handler and runs its first instruction, the handler's
 *        @p handler_length instructions return to the interrupted instruction with its IT state,
 *        and the walk goes on as without the interrupt, @p handler_length instructions later.
 *        From the pend, exact_instructions = n ends where n single steps end, also when the
 *        steps cross the exception return.
 * @param make Makes a fresh fixture, whose `target` is the machine.
 * @param pend Pends the interrupt on a fixture.
 * @param basic_frame Whether the entry stacks a basic frame at sp, checked for pc and IT state.
 */
template <typename Make, typename Pend>
void check_interrupts(
    Make const&                    make,
    Pend const&                    pend,
    std::span<std::uint16_t const> code,
    std::uint32_t                  r1,
    address                        handler,
    std::uint64_t                  handler_length,
    bool                           basic_frame,
    std::uint32_t                  r2 = 1)
{
  auto plain = make();
  prepare(*plain.target, code, r1, code_at, r2);
  auto const states = walk(*plain.target);
  for(std::size_t k = 0; k + 1 < states.size(); ++k)
  {
    CAPTURE(k);
    auto f = make();
    prepare(*f.target, code, r1, code_at, r2);
    for(std::size_t done = 0; done < k; ++done)
    {
      REQUIRE(step(*f.target).executed.value == 1);
    }
    REQUIRE(capture(*f.target) == states[k]);
    pend(f);
    auto const         pended = f.target->snapshot();
    std::vector<state> path{capture(*f.target)};
    REQUIRE(step(*f.target).executed.value == 1);
    path.push_back(capture(*f.target));
    CHECK(path.back().pc == handler + 2);
    if(basic_frame)
    {
      auto const [pc, xpsr] = stacked(*f.target);
      CHECK(pc == states[k].pc);
      CHECK((xpsr & xpsr_it) == (states[k].xpsr & xpsr_it));
    }
    for(std::uint64_t done = 1; done < handler_length; ++done)
    {
      REQUIRE(step(*f.target).executed.value == 1);
      path.push_back(capture(*f.target));
    }
    CHECK(path.back().pc == states[k].pc);
    CHECK(path.back().xpsr == states[k].xpsr);
    CHECK(path.back().count == states[k].count + handler_length);
    for(std::size_t j = k + 1; j < states.size(); ++j)
    {
      CAPTURE(j);
      REQUIRE(step(*f.target).executed.value == 1);
      path.push_back(capture(*f.target));
      CHECK(path.back().pc == states[j].pc);
      CHECK(path.back().xpsr == states[j].xpsr);
      CHECK(path.back().r3 == states[j].r3);
      CHECK(path.back().data == states[j].data);
      CHECK(path.back().count == states[j].count + handler_length);
    }
    for(std::size_t n = 2; n < path.size(); ++n)
    {
      CAPTURE(n);
      f.target->restore(pended);
      CHECK(step(*f.target, n).executed.value == n);
      CHECK(capture(*f.target) == path[n]);
    }
  }
}
}
