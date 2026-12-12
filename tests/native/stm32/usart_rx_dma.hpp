#pragma once

#include "../support/inert_model.hpp"
#include "dma.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/uart.hpp>
#include <popcorn/periph/uart.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace usart_rx_dma
{
namespace periph = popcorn::periph;
namespace stm32  = popcorn::periph::stm32;
using popcorn::testing::stm32_fixture;

constexpr std::uint32_t loop_at    = 0x2000'0100;
constexpr std::uint32_t buffer_at  = 0x2000'1000;
constexpr std::uint64_t ps_per_ms  = 1'000'000'000;
constexpr std::uint32_t wfi_branch = 0xE7FD'BF30;

class probe final : public popcorn::testing::inert_model
{
public:
  explicit probe(periph::model_context& ctx) : context{ctx}
  {}

  periph::model_context& context;
};

/** @brief The controller family the scene drives. */
enum class dma_kind
{
  gpdma,
  classic,
};

/** @brief What differs between the parts the scenes run on. */
struct part
{
  std::string_view usart;
  std::string_view dma;
  std::string_view probed;
  dma_kind         kind;
  std::uint32_t    channel;
  std::string_view selection_field;
  std::uint32_t    selection_code;
  bool             has_fifo;
  std::string_view freeze_prefix = {};
};

/** @brief A USART receive request served by one DMA channel, driven through registers. */
class scene
{
public:
  scene(stm32_fixture&& fixture, part const& one) : f{std::move(fixture)}, p{one}
  {
    REQUIRE(f.target->mem().write(loop_at, 4, wfi_branch).has_value());
    f.set("pc", loop_at | 1u);
    cr1_name_ = has_register(p.usart, "CR1_enabled") ? "CR1_enabled" : "CR1";
    isr_name_ = has_register(p.usart, "ISR_enabled") ? "ISR_enabled" : "ISR";
    enable_clock(p.usart);
    enable_clock(p.dma);
    if(p.kind == dma_kind::gpdma)
    {
      auto* const controller = dynamic_cast<stm32::dma_controller*>(f.target->model(p.dma));
      REQUIRE(controller != nullptr);
      auto const signal  = std::string{lower(p.usart)} + "_rx_dma";
      auto const request = controller->request_of(signal);
      REQUIRE(request.has_value());
      request_ = *request;
    }
  }

  static auto options(std::string_view probed) -> popcorn::core::machine_options
  {
    auto o = popcorn::testing::stm32_options();
    o.models.insert_or_assign(
        std::string{probed},
        [](periph::model_context& ctx, popcorn::peripheral_desc const&)
            -> std::shared_ptr<periph::model> { return std::make_shared<probe>(ctx); });
    return o;
  }

  stm32_fixture f;
  part          p;

  void configure(bool fifo, bool ddre, bool dmar = true)
  {
    write(p.usart, "BRR", 35);
    field(p.usart, "CR3", "DDRE", ddre ? 1u : 0u);
    if(fifo and p.has_fifo)
    {
      field(p.usart, cr1_name_, "FIFOEN", 1);
    }
    field(p.usart, cr1_name_, "RE", 1);
    field(p.usart, cr1_name_, "UE", 1);
    field(p.usart, "CR3", "DMAR", dmar ? 1u : 0u);
    program_channel();
  }

  void program_channel()
  {
    if(p.kind == dma_kind::gpdma)
    {
      write(p.dma, channel("TR1"), bit(p.dma, channel("TR1"), "DINC"));
      write(p.dma, channel("TR2"), request_ * bit(p.dma, channel("TR2"), "REQSEL"));
      write(p.dma, channel("SAR"), static_cast<std::uint32_t>(address_of(p.usart, "RDR")));
      write(p.dma, channel("DAR"), buffer_at);
    }
    else
    {
      if(not p.selection_field.empty())
      {
        field(p.dma, "CSELR", p.selection_field, p.selection_code);
      }
      write(p.dma, classic("CPAR"), static_cast<std::uint32_t>(address_of(p.usart, "RDR")));
      write(p.dma, classic("CMAR"), buffer_at);
    }
  }

  void arm(std::uint32_t items)
  {
    if(p.kind == dma_kind::gpdma)
    {
      write(p.dma, channel("BR1"), items);
      field(p.dma, channel("CR"), "EN", 1);
    }
    else
    {
      write(p.dma, classic("CNDTR"), items);
      write(
          p.dma, classic("CCR"),
          bit(p.dma, classic("CCR"), "EN") | bit(p.dma, classic("CCR"), "MINC"));
    }
  }

  void disarm()
  {
    if(p.kind == dma_kind::gpdma)
    {
      field(p.dma, channel("CR"), "SUSP", 1);
      field(p.dma, channel("CR"), "RESET", 1);
      REQUIRE(f.field(p.dma, channel("CR"), "EN") == 0);
    }
    else
    {
      field(p.dma, classic("CCR"), "EN", 0);
    }
  }

  [[nodiscard]] auto left() const -> std::uint32_t
  {
    return p.kind == dma_kind::gpdma ? f.field(p.dma, channel("BR1"), "BNDT")
                                     : f.field(p.dma, classic("CNDTR"), "NDT");
  }

  [[nodiscard]] auto bytes(std::size_t count) const -> std::vector<std::uint32_t>
  {
    std::vector<std::uint32_t> out;
    for(std::size_t index = 0; index < count; ++index)
    {
      auto const value = f.target->mem().read(buffer_at + index, 1);
      REQUIRE(value.has_value());
      out.push_back(static_cast<std::uint32_t>(*value));
    }
    return out;
  }

  void send(std::vector<periph::host_frame> frames) const
  {
    auto* const port = f.model_of<stm32::uart_link_port>(p.usart);
    REQUIRE(port != nullptr);
    port->receive_frames(frames);
    wait();
  }

  void wait(std::uint64_t ms = 3) const
  {
    f.run_for(ms * ps_per_ms);
  }

  void dmar(bool on) const
  {
    field(p.usart, "CR3", "DMAR", on ? 1u : 0u);
  }

  void freeze(bool on) const
  {
    f.target->hold_core(false);
    popcorn::testing::set_debug_freeze(
        f, std::string{p.freeze_prefix} + std::to_string(p.channel) + "_STOP", on);
    f.target->hold_core(true);
  }

  void toggle_dmar() const
  {
    dmar(false);
    dmar(true);
  }

  void clear_errors() const
  {
    write(p.usart, "ICR", 0x0F);
  }

  [[nodiscard]] auto cpu_read() const -> std::uint32_t
  {
    auto* const holder = f.model_of<probe>(p.probed);
    REQUIRE(holder != nullptr);
    auto const word =
        holder->context.services.read(address_of(p.usart, "RDR"), 4, popcorn::initiator::cpu);
    REQUIRE(word.has_value());
    return static_cast<std::uint32_t>(*word);
  }

  [[nodiscard]] auto flag(std::string_view name) const -> std::uint32_t
  {
    return f.field(p.usart, isr_name_, name);
  }

  void
      field(std::string_view unit, std::string_view reg, std::string_view name, std::uint32_t value)
          const
  {
    auto const& regs = f.target->peripheral(unit).description();
    auto const  desc = popcorn::find_register(regs, reg);
    REQUIRE(desc != nullptr);
    auto const bits = std::ranges::find(desc->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != desc->fields.end());
    auto const mask = ((std::uint64_t{1} << bits->width) - 1u) << bits->lsb;
    auto const word = read(unit, reg);
    write(
        unit, reg,
        static_cast<std::uint32_t>((word & ~mask) | ((std::uint64_t{value} << bits->lsb) & mask)));
  }

  void write(std::string_view unit, std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(f.target->mem().write(address_of(unit, reg), 4, value).has_value());
  }

  void poke(std::string_view unit, std::string_view reg, std::uint32_t value) const
  {
    auto&      regs  = f.target->peripheral(unit);
    auto const found = popcorn::find_register(regs.description(), reg);
    REQUIRE(found != nullptr);
    regs.poke(found->offset, value);
  }

  [[nodiscard]] auto read(std::string_view unit, std::string_view reg) const -> std::uint32_t
  {
    auto const value = f.target->mem().read(address_of(unit, reg), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  [[nodiscard]] auto address_of(std::string_view unit, std::string_view reg) const
      -> popcorn::address
  {
    auto const& desc  = f.target->peripheral(unit).description();
    auto const  found = popcorn::find_register(desc, reg);
    REQUIRE(found != nullptr);
    return desc.base + found->offset;
  }

  [[nodiscard]] auto has_register(std::string_view unit, std::string_view reg) const -> bool
  {
    return popcorn::find_register(f.target->peripheral(unit).description(), reg) != nullptr;
  }

  [[nodiscard]] auto bit(std::string_view unit, std::string_view reg, std::string_view name) const
      -> std::uint32_t
  {
    auto const desc = popcorn::find_register(f.target->peripheral(unit).description(), reg);
    REQUIRE(desc != nullptr);
    auto const bits = std::ranges::find(desc->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != desc->fields.end());
    return std::uint32_t{1} << bits->lsb;
  }

  void enable_clock(std::string_view unit) const
  {
    auto const wanted = std::string{unit} + "EN";
    for(auto const& reg : f.target->peripheral("RCC").description().registers)
    {
      if(std::ranges::contains(reg.fields, wanted, &popcorn::field_desc::name))
      {
        field("RCC", reg.name, wanted, 1);
        return;
      }
    }
    FAIL("no clock enable " << wanted);
  }

  [[nodiscard]] static auto lower(std::string_view text) -> std::string
  {
    std::string out{text};
    std::ranges::transform(out, out.begin(), [](char c) {
      return static_cast<char>(c >= 'A' and c <= 'Z' ? c + 32 : c);
    });
    return out;
  }

  [[nodiscard]] auto cr1() const -> std::string_view
  {
    return cr1_name_;
  }

  void rcc_pulse(std::string const& name) const
  {
    for(auto const& reg : f.target->peripheral("RCC").description().registers)
    {
      if(std::ranges::contains(reg.fields, name, &popcorn::field_desc::name))
      {
        field("RCC", reg.name, name, 1);
        field("RCC", reg.name, name, 0);
        return;
      }
    }
    FAIL("no reset bit " << name);
  }

  [[nodiscard]] auto channel(std::string_view reg) const -> std::string
  {
    return "GPDMA_C" + std::to_string(p.channel) + std::string{reg};
  }

  [[nodiscard]] auto classic(std::string_view reg) const -> std::string
  {
    return std::string{reg} + std::to_string(p.channel);
  }

private:
  std::string   cr1_name_;
  std::string   isr_name_;
  std::uint32_t request_{};
};

inline auto frame(std::uint16_t data) -> periph::host_frame
{
  return {.data = data};
}

inline auto framing(std::uint16_t data) -> periph::host_frame
{
  return {.data = data, .error = periph::uart_error::framing};
}

using bytes_t = std::vector<std::uint32_t>;

/** @brief Whether the controller of the scene remembers a toggle of DMAR (the GPDMA family). */
inline auto stalls(scene const& s) -> bool
{
  return s.p.kind == dma_kind::gpdma;
}

/** @brief Items the channel moved of the 8 it was armed for. */
inline auto moved(scene const& s) -> std::uint32_t
{
  return 8u - s.left();
}

/**
 * @brief One DMAR toggle with the channel off, a byte held in RDR, then the enable.
 * @param toggle Whether DMAR is cleared and set before the enable.
 */
inline void stall_case(scene& s, bool fifo, bool toggle)
{
  s.configure(fifo, false);
  s.arm(8);
  s.send({frame(0x41)});
  CHECK(moved(s) == 1);
  s.disarm();
  s.send({frame(0x55)});
  if(toggle)
  {
    s.toggle_dmar();
  }
  s.arm(8);
  s.wait();
  auto const expect_moved = (toggle and stalls(s)) ? 0u : 1u;
  CHECK(moved(s) == expect_moved);
  if(expect_moved == 1)
  {
    CHECK(s.bytes(2) == (stalls(s) ? bytes_t{0x41, 0x55} : bytes_t{0x55, 0}));
  }
  else
  {
    CHECK(s.cpu_read() == 0x55);
  }
}

/** @brief A CPU read of the held byte, then a new byte, ends the stall. */
inline void stall_ends_case(scene& s, bool fifo)
{
  s.configure(fifo, false);
  s.arm(8);
  s.send({frame(0x41)});
  s.disarm();
  s.send({frame(0x55)});
  s.toggle_dmar();
  s.arm(8);
  s.wait();
  REQUIRE(moved(s) == 0);
  CHECK(s.cpu_read() == 0x55);
  s.send({frame(0x44)});
  CHECK(moved(s) == 1);
  CHECK(s.bytes(2) == bytes_t{0x41, 0x44});
}

/** @brief A CPU read of the held byte with a byte queued behind it moves that byte at once. */
inline void stall_behind_case(scene& s)
{
  s.configure(true, false);
  s.arm(8);
  s.send({frame(0x41)});
  s.disarm();
  s.send({frame(0x55), frame(0x43)});
  s.toggle_dmar();
  s.arm(8);
  s.wait();
  REQUIRE(moved(s) == 0);
  CHECK(s.cpu_read() == 0x55);
  s.wait();
  CHECK(moved(s) == 1);
  CHECK(s.bytes(2) == bytes_t{0x41, 0x43});
}

/** @brief A byte arriving behind a held byte does not end the stall. */
inline void stall_holds_case(scene& s)
{
  s.configure(true, false);
  s.arm(8);
  s.send({frame(0x41)});
  s.disarm();
  s.send({frame(0x55)});
  s.toggle_dmar();
  s.arm(8);
  s.send({frame(0x44)});
  CHECK(moved(s) == 0);
}

/** @brief A byte into an empty RDR after the toggle moves, DMAR set for the first time stalls
 * nothing. */
inline void no_stall_case(scene& s, bool fifo)
{
  s.configure(fifo, false);
  s.arm(8);
  s.send({frame(0x41)});
  s.disarm();
  s.toggle_dmar();
  s.arm(8);
  s.send({frame(0x44)});
  CHECK(moved(s) == 1);
  CHECK(s.bytes(2) == (stalls(s) ? bytes_t{0x41, 0x44} : bytes_t{0x44, 0}));
}

inline void first_set_case(scene& s, bool fifo)
{
  s.configure(fifo, false, false);
  s.send({frame(0x41)});
  s.dmar(true);
  s.arm(8);
  s.wait();
  CHECK(moved(s) == 1);
  CHECK(s.bytes(1) == bytes_t{0x41});
}

/** @brief The toggle while a channel serves the request, here held by the debugger, stalls nothing.
 */
inline void toggle_serving_case(scene& s)
{
  s.configure(true, false);
  s.arm(8);
  s.freeze(true);
  s.send({frame(0x41)});
  s.toggle_dmar();
  s.freeze(false);
  s.wait();
  CHECK(moved(s) == 1);
  CHECK(s.bytes(1) == bytes_t{0x41});
}

inline void toggle_running_case(scene& s)
{
  s.configure(true, false);
  s.arm(8);
  s.send({frame(0x41)});
  s.toggle_dmar();
  s.send({frame(0x55)});
  CHECK(moved(s) == 2);
  CHECK(s.bytes(2) == bytes_t{0x41, 0x55});
}

/** @brief One row of the stale request table: frames, CPU reads before the enable, items moved. */
struct stale_row
{
  std::string_view                title;
  bool                            fifo;
  bool                            ddre;
  std::vector<periph::host_frame> frames;
  unsigned                        reads;
  bytes_t                         gpdma;
  bytes_t                         classic;
  bool                            classic_na = false;
};

inline void stale_case(scene& s, stale_row const& row)
{
  CAPTURE(row.title);
  if(not stalls(s) and row.classic_na)
  {
    return;
  }
  s.configure(row.fifo, row.ddre);
  s.send(row.frames);
  for(unsigned n = 0; n < row.reads; ++n)
  {
    std::ignore = s.cpu_read();
  }
  s.arm(8);
  s.wait();
  auto const& expect = stalls(s) ? row.gpdma : row.classic;
  CHECK(moved(s) == expect.size());
  CHECK(s.bytes(expect.size()) == expect);
}

/** @brief FIFO off: 41, a CPU read, then a clean 55, DMAR 1 or 0 at the read. */
inline void stale_then_byte_case(scene& s, bool dmar_at_read, bool errored)
{
  s.configure(false, errored, dmar_at_read);
  s.send({frame(0x41)});
  std::ignore = s.cpu_read();
  s.dmar(true);
  s.send({errored ? framing(0x55) : frame(0x55)});
  s.arm(8);
  s.wait();
  if(not dmar_at_read)
  {
    CHECK(moved(s) == (errored ? 0u : 1u));
    return;
  }
  if(errored)
  {
    CHECK(moved(s) == 1);
    return;
  }
  CHECK(moved(s) == (stalls(s) ? 2u : 1u));
  CHECK(s.bytes(stalls(s) ? 2 : 1) == (stalls(s) ? bytes_t{0x55, 0x55} : bytes_t{0x55}));
}

/** @brief A CPU read with DMAR 1, 200 bit times with the channel off, then the enable. */
inline void stale_survives_case(scene& s)
{
  s.configure(false, false);
  s.send({frame(0x41)});
  std::ignore = s.cpu_read();
  s.wait(3);
  s.arm(8);
  s.wait();
  CHECK(moved(s) == 1);
  CHECK(s.bytes(1) == bytes_t{0x41});
}

/**
 * @brief Stale request pending, then UE 0 and UE 1, RXFRQ, a USART reset, a controller reset or
 *        a DMAR clear: nothing moves.
 */
inline void stale_cleared_case(scene& s, unsigned how)
{
  s.configure(s.p.has_fifo, false);
  s.send({frame(0x41)});
  std::ignore = s.cpu_read();
  switch(how)
  {
    case 0:
      s.field(s.p.usart, s.cr1(), "UE", 0);
      s.field(s.p.usart, s.cr1(), "UE", 1);
      CHECK(s.cpu_read() == 0);
      break;
    case 1:
      s.write(s.p.usart, "RQR", 1u << 3);
      break;
    case 2:
      s.rcc_pulse(std::string{s.p.usart} + "RST");
      s.poke(s.p.usart, "BRR", 35);
      s.poke(s.p.usart, "CR3", s.bit(s.p.usart, "CR3", "DMAR"));
      s.poke(
          s.p.usart, s.cr1(),
          s.bit(s.p.usart, s.cr1(), "RE")
              | s.bit(s.p.usart, s.cr1(), "UE")
              | (s.p.has_fifo ? s.bit(s.p.usart, s.cr1(), "FIFOEN") : 0u));
      s.program_channel();
      break;
    case 3:
      s.rcc_pulse(std::string{s.p.dma} + "RST");
      s.program_channel();
      break;
    default:
      s.toggle_dmar();
      break;
  }
  s.arm(8);
  s.wait();
  CHECK(moved(s) == 0);
}

/** @brief A CPU read of the held byte during a stall, with the channel off, leaves no pending
 * request. */
inline void stall_read_case(scene& s)
{
  s.configure(true, false);
  s.arm(8);
  s.send({frame(0x41)});
  s.disarm();
  s.send({frame(0x55)});
  s.toggle_dmar();
  CHECK(s.cpu_read() == 0x55);
  s.arm(8);
  s.wait();
  CHECK(moved(s) == 0);
}

/** @brief The stale request and a stall survive a snapshot restored into the same machine. */
inline void snapshot_case(scene& s, bool stalled)
{
  s.configure(s.p.has_fifo, false);
  if(stalled)
  {
    s.arm(8);
    s.send({frame(0x41)});
    s.disarm();
    s.send({frame(0x55)});
    s.toggle_dmar();
  }
  else
  {
    s.send(s.p.has_fifo ? std::vector{frame(0x41), frame(0x55)} : std::vector{frame(0x41)});
    std::ignore = s.cpu_read();
  }
  auto const saved = s.f.target->snapshot();
  s.arm(8);
  s.wait();
  auto const first = moved(s);
  auto const data  = s.bytes(4);
  s.f.target->restore(saved);
  s.arm(8);
  s.wait();
  CHECK(moved(s) == first);
  CHECK(s.bytes(4) == data);
}

/** @brief A held errored byte under DDRE 1: the re-arm moves it on GPDMA, ICR moves it on the L4
 * DMA. */
inline void held_error_case(scene& s)
{
  s.configure(s.p.has_fifo, true);
  if(stalls(s))
  {
    s.send({frame(0x41), framing(0x55), frame(0x43)});
    s.arm(1);
    s.wait();
  }
  else
  {
    s.arm(1);
    s.send({frame(0x41)});
    s.send({framing(0x55)});
    s.disarm();
  }
  REQUIRE(s.left() == 0);
  s.arm(8);
  s.wait();
  CHECK(moved(s) == (stalls(s) ? 1u : 0u));
  s.clear_errors();
  s.wait();
  CHECK(moved(s) == (stalls(s) ? 2u : 1u));
}

/** @brief The same held errored byte after a CPU read of the byte before it and FECF before the
 * enable. */
inline void cleared_error_case(scene& s)
{
  s.configure(true, true);
  s.send({frame(0x41), framing(0x55), frame(0x43)});
  std::ignore = s.cpu_read();
  s.clear_errors();
  s.arm(8);
  s.wait();
  CHECK(moved(s) == 3);
  CHECK(s.bytes(3) == bytes_t{0x55, 0x43, 0x43});
}

inline auto stale_rows() -> std::vector<stale_row>
{
  using usart_rx_dma::frame;
  using usart_rx_dma::framing;
  return {
      {"D1 no CPU read, no stale read",
       true, false,
       {frame(0x41), frame(0x55), frame(0x43)},
       0, {0x41, 0x55, 0x43},
       {0x41, 0x55, 0x43}},
      {"D2 a CPU read of 41",
       true, false,
       {frame(0x41), frame(0x55), frame(0x43)},
       1, {0x55, 0x43, 0x43},
       {0x55, 0x43}},
      {"D5 the same with DDRE 1",
       true, true,
       {frame(0x41), frame(0x55), frame(0x43)},
       1, {0x55, 0x43, 0x43},
       {0x55, 0x43}},
      {"D6 one byte, read, nothing left", true, false, {frame(0x41)}, 1, {0x41}, {0x41}},
      {"D7 two CPU reads, one stale read",
       true, false,
       {frame(0x41), frame(0x55), frame(0x43), frame(0x45)},
       2, {0x43, 0x45, 0x45},
       {0x43, 0x45}},
      {"D9 no FIFO, one byte, read", false, false, {frame(0x41)}, 1, {0x41}, {0x41}},
      {"R1a a clean byte reaches RDR",
       true, true,
       {frame(0x41), frame(0x55), frame(0x43)},
       1, {0x55, 0x43, 0x43},
       {0x55, 0x43}},
      {"R1a an errored byte reaches RDR",
       true, true,
       {frame(0x41), framing(0x55), frame(0x43)},
       1, {0x55},
       {},
       true},
  };
}
}

#define USART_RX_DMA_CASES(PREFIX, MAKE)                                                           \
  TEST_CASE(PREFIX ": a DMAR toggle with the channel off and a byte held in RDR, then the enable") \
  {                                                                                                \
    for(auto const fifo : {false, true})                                                           \
    {                                                                                              \
      for(auto const toggle : {false, true})                                                       \
      {                                                                                            \
        CAPTURE(fifo);                                                                             \
        CAPTURE(toggle);                                                                           \
        auto s = MAKE;                                                                             \
        if(fifo and not s.p.has_fifo)                                                              \
        {                                                                                          \
          continue;                                                                                \
        }                                                                                          \
        usart_rx_dma::stall_case(s, fifo, toggle);                                                 \
      }                                                                                            \
    }                                                                                              \
  }                                                                                                \
  TEST_CASE(PREFIX ": the stall ends at a CPU read of the held byte and a byte after it")          \
  {                                                                                                \
    for(auto const fifo : {false, true})                                                           \
    {                                                                                              \
      auto s = MAKE;                                                                               \
      if((fifo and not s.p.has_fifo) or not usart_rx_dma::stalls(s))                               \
      {                                                                                            \
        continue;                                                                                  \
      }                                                                                            \
      CAPTURE(fifo);                                                                               \
      usart_rx_dma::stall_ends_case(s, fifo);                                                      \
    }                                                                                              \
    if(auto s = MAKE; s.p.has_fifo and usart_rx_dma::stalls(s))                                    \
    {                                                                                              \
      usart_rx_dma::stall_behind_case(s);                                                          \
    }                                                                                              \
    if(auto s = MAKE; s.p.has_fifo and usart_rx_dma::stalls(s))                                    \
    {                                                                                              \
      usart_rx_dma::stall_holds_case(s);                                                           \
    }                                                                                              \
  }                                                                                                \
  TEST_CASE(                                                                                       \
      PREFIX ": a byte into an empty RDR after the toggle moves, DMAR set first stalls nothing")   \
  {                                                                                                \
    for(auto const fifo : {false, true})                                                           \
    {                                                                                              \
      auto s = MAKE;                                                                               \
      if(fifo and not s.p.has_fifo)                                                                \
      {                                                                                            \
        continue;                                                                                  \
      }                                                                                            \
      CAPTURE(fifo);                                                                               \
      usart_rx_dma::no_stall_case(s, fifo);                                                        \
      auto first = MAKE;                                                                           \
      usart_rx_dma::first_set_case(first, fifo);                                                   \
    }                                                                                              \
    auto running = MAKE;                                                                           \
    if(running.p.has_fifo)                                                                         \
    {                                                                                              \
      usart_rx_dma::toggle_running_case(running);                                                  \
      auto serving = MAKE;                                                                         \
      usart_rx_dma::toggle_serving_case(serving);                                                  \
    }                                                                                              \
  }                                                                                                \
  TEST_CASE(PREFIX ": a CPU read with DMAR 1 and the channel off leaves one pending request")      \
  {                                                                                                \
    for(auto const& row : usart_rx_dma::stale_rows())                                              \
    {                                                                                              \
      auto s = MAKE;                                                                               \
      if(row.fifo and not s.p.has_fifo)                                                            \
      {                                                                                            \
        continue;                                                                                  \
      }                                                                                            \
      usart_rx_dma::stale_case(s, row);                                                            \
    }                                                                                              \
    for(auto const dmar : {false, true})                                                           \
    {                                                                                              \
      for(auto const errored : {false, true})                                                      \
      {                                                                                            \
        CAPTURE(dmar);                                                                             \
        CAPTURE(errored);                                                                          \
        auto s = MAKE;                                                                             \
        usart_rx_dma::stale_then_byte_case(s, dmar, errored);                                      \
      }                                                                                            \
    }                                                                                              \
    auto survives = MAKE;                                                                          \
    usart_rx_dma::stale_survives_case(survives);                                                   \
  }                                                                                                \
  TEST_CASE(                                                                                       \
      PREFIX                                                                                       \
      ", inferred: UE 0, RXFRQ, a reset, a DMAR clear or a CPU read during a stall leave no "      \
      "pending request")                                                                           \
  {                                                                                                \
    for(auto const how : {0u, 1u, 2u, 3u, 4u})                                                     \
    {                                                                                              \
      auto s = MAKE;                                                                               \
      CAPTURE(how);                                                                                \
      usart_rx_dma::stale_cleared_case(s, how);                                                    \
    }                                                                                              \
    if(auto s = MAKE; usart_rx_dma::stalls(s))                                                     \
    {                                                                                              \
      usart_rx_dma::stall_read_case(s);                                                            \
    }                                                                                              \
  }                                                                                                \
  TEST_CASE(PREFIX ": a held errored byte under DDRE 1 waits for ICR or moves at the enable")      \
  {                                                                                                \
    auto s = MAKE;                                                                                 \
    usart_rx_dma::held_error_case(s);                                                              \
    if(auto fifo = MAKE; fifo.p.has_fifo)                                                          \
    {                                                                                              \
      usart_rx_dma::cleared_error_case(fifo);                                                      \
    }                                                                                              \
  }                                                                                                \
  TEST_CASE(PREFIX ": a pending request and a stall survive a snapshot")                           \
  {                                                                                                \
    for(auto const stalled : {false, true})                                                        \
    {                                                                                              \
      auto s = MAKE;                                                                               \
      if(stalled and not usart_rx_dma::stalls(s))                                                  \
      {                                                                                            \
        continue;                                                                                  \
      }                                                                                            \
      CAPTURE(stalled);                                                                            \
      usart_rx_dma::snapshot_case(s, stalled);                                                     \
    }                                                                                              \
  }
