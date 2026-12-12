#include "../support/inert_model.hpp"
#include "stm32_fixture.hpp"
#include "usart_rows.hpp"
#include "usart_rx_dma.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/uart.hpp>
#include <popcorn/periph/uart.hpp>

#include <doctest/doctest.h>
#include <reflex/serde/bson.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
namespace stm32  = popcorn::periph::stm32;
using popcorn::icount;
using popcorn::stop_reason;
using popcorn::vtime;
using popcorn::testing::stm32_fixture;
using popcorn::testing::sym;
using popcorn::testing::u575;

constexpr std::uint64_t    ps_per_second  = 1'000'000'000'000;
constexpr std::uint64_t    instruction_ps = 250'000;
constexpr std::string_view hello          = "hello\r\n";

class bus_probe final : public popcorn::testing::inert_model
{
public:
  explicit bus_probe(popcorn::periph::model_context& ctx) : context{ctx}
  {}

  popcorn::periph::model_context& context;
};

struct rig
{
  std::shared_ptr<periph::capture_endpoint> usart1 = std::make_shared<periph::capture_endpoint>();
  std::shared_ptr<periph::capture_endpoint> uart4  = std::make_shared<periph::capture_endpoint>();
  std::shared_ptr<periph::capture_endpoint> lpuart = std::make_shared<periph::capture_endpoint>();
  stm32::board                              board{};
  std::unique_ptr<stm32_fixture>            f;

  explicit rig(std::string_view entry, bool strict = false)
  {
    board.uarts.emplace("USART1", usart1);
    board.uarts.emplace("UART4", uart4);
    board.uarts.emplace("LPUART1", lpuart);
    auto options               = popcorn::testing::stm32_options();
    options.strict_peripherals = strict;
    options.models             = stm32::factories(board, u575());
    options.models.insert_or_assign(
        "DAC1", [](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&) {
          return std::make_shared<bus_probe>(ctx);
        });
    f = std::make_unique<stm32_fixture>(u575(), "usart_ll", std::move(options));
    if(entry != "main")
    {
      REQUIRE(
          f->run_to_stop(
               {.max_instructions = icount{100'000'000}, .until = sym("usart_ll", "main")})
              .reason
          == stop_reason::address);
      f->set("pc", sym("usart_ll", entry));
    }
  }

  auto port(std::string_view name) const -> stm32::uart_link_port&
  {
    auto* const found = f->model_of<stm32::uart_link_port>(name);
    REQUIRE(found != nullptr);
    return *found;
  }

  auto finish() const -> std::vector<std::uint32_t>
  {
    auto const stopped = f->run_to_stop();
    CAPTURE(stopped.detail);
    REQUIRE(stopped.reason == stop_reason::user);
    return f->log();
  }
};

auto text(periph::capture_endpoint const& capture) -> std::string
{
  std::string out;
  for(auto const& frame : capture.frames)
  {
    out.push_back(static_cast<char>(frame.data));
  }
  return out;
}

void spaced(periph::capture_endpoint const& capture, std::uint64_t frame_ps)
{
  REQUIRE(capture.frames.size() > 1);
  for(std::size_t index = 1; index < capture.frames.size(); ++index)
  {
    auto const gap = capture.frames[index].at.ps - capture.frames[index - 1].at.ps;
    CAPTURE(index);
    CHECK(gap + instruction_ps >= frame_ps);
    CHECK(gap <= frame_ps + instruction_ps);
  }
}

auto due_times(rig const& r) -> std::set<std::uint64_t>
{
  auto const              snapshot = r.f->target->snapshot();
  std::set<std::uint64_t> out;
  for(auto const& pending : snapshot.data().events.pending)
  {
    out.insert(pending.due_ps);
  }
  return out;
}

auto frame_of(
    stm32_fixture const& f,
    std::string_view     name,
    std::uint64_t        kernel_hz,
    bool                 low_power) -> std::uint64_t
{
  auto const brr = std::uint64_t{f.field(name, "BRR", "BRR")};
  return 10 * ps_per_second * brr / (low_power ? 256 * kernel_hz : kernel_hz);
}
}

TEST_CASE("the USART factory copies the board's endpoints when it is made")
{
  auto         first  = std::make_shared<periph::capture_endpoint>();
  auto         second = std::make_shared<periph::capture_endpoint>();
  stm32::board board{};
  board.uarts.emplace("USART1", first);
  auto options             = popcorn::testing::stm32_options();
  options.models           = stm32::factories(board, u575());
  board.uarts.at("USART1") = second;
  stm32_fixture f{u575(), "usart_ll", std::move(options)};
  auto const    stopped = f.run_to_stop();
  CAPTURE(stopped.detail);
  REQUIRE(stopped.reason == stop_reason::user);
  CHECK(text(*first) == hello);
  CHECK(second->frames.empty());
}

TEST_CASE("polled USART1 transmission leaves one frame time apart at 115200 8N1")
{
  rig r{"main"};
  CHECK(r.finish() == std::vector<std::uint32_t>{1});
  CHECK(text(*r.usart1) == hello);
  spaced(*r.usart1, frame_of(*r.f, "USART1", 4'000'000, false));
  CHECK(r.f->target->virtual_clock().time() >= r.usart1->frames.back().at);

  rig again{"main"};
  again.finish();
  CHECK(again.usart1->frames == r.usart1->frames);
}

TEST_CASE("interrupt-driven transmission sends the same frames")
{
  rig        r{"tx_irq"};
  auto const log = r.finish();
  CHECK(text(*r.usart1) == hello);
  spaced(*r.usart1, frame_of(*r.f, "USART1", 4'000'000, false));
  REQUIRE(log.size() == 1);
  CHECK(log[0] == hello.size() + 1);
}

TEST_CASE("frames queued at once reach the receive interrupt one frame time apart, in order")
{
  rig r{"rx_irq"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  std::vector<std::uint16_t> const sent{'p', 'o', 'p', 'c', 'n'};
  r.port("USART1").receive(sent);
  CHECK(r.finish() == std::vector<std::uint32_t>{'p', 'o', 'p', 'c', 'n'});
}

TEST_CASE("the first queued frame arrives one frame time after it is queued")
{
  rig r{"overrun"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  auto const                       start = r.f->target->virtual_clock().time();
  std::vector<std::uint16_t> const one{'x'};
  r.port("USART1").receive(one);
  auto const stopped = r.f->run_to_stop({.max_instructions = icount{10'000'000}, .stop_when = [&] {
                                           return r.f->field("USART1", "ISR_enabled", "RXFNE") != 0;
                                         }});
  REQUIRE(stopped.reason == stop_reason::user);
  auto const frame = frame_of(*r.f, "USART1", 4'000'000, false);
  auto const took  = r.f->target->virtual_clock().time().ps - start.ps;
  CHECK(took + instruction_ps >= frame);
  CHECK(took <= frame + instruction_ps);
}

TEST_CASE("a stamped host frame counts from its stamp, not from the time it is queued")
{
  rig r{"overrun"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  auto const now = r.f->target->virtual_clock().time().ps;
  REQUIRE(now > 1000);
  auto const                              stamp = now - 1000;
  std::array<periph::host_frame, 2> const frames{
      {{.data = 'x', .start_ps = stamp}, {.data = 'y'}}
  };
  r.port("USART1").receive_frames(frames);
  auto const frame = frame_of(*r.f, "USART1", 4'000'000, false);
  CHECK(due_times(r).contains(stamp + frame));
}

TEST_CASE("a stamped host frame ahead of the clock leaves the line idle until its stamp")
{
  rig r{"overrun"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  auto const start = r.f->target->virtual_clock().time().ps + 1'000'000;
  std::array<periph::host_frame, 2> const frames{
      {{.data = 'x', .start_ps = start}, {.data = 'y'}}
  };
  r.port("USART1").receive_frames(frames);
  auto const frame = frame_of(*r.f, "USART1", 4'000'000, false);
  CHECK(due_times(r).contains(start));
  CHECK_FALSE(due_times(r).contains(start + frame));
  CHECK(r.f->field("USART1", "ISR_enabled", "BUSY") == 0);
  auto const started = r.f->run_to_stop(
      {.max_instructions = icount{10'000'000},
       .until_time       = popcorn::vtime{start},
       .hold_from_until  = false});
  CAPTURE(started.detail);
  CHECK(due_times(r).contains(start + frame));
  CHECK(r.f->field("USART1", "ISR_enabled", "BUSY") == 1);
}

TEST_CASE("a frame after a stamped one starts when the stamped one ends")
{
  rig r{"overrun"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  auto const                              start = r.f->target->virtual_clock().time().ps + 1000;
  std::array<periph::host_frame, 2> const frames{
      {{.data = 'x', .start_ps = start}, {.data = 'y'}}
  };
  r.port("USART1").receive_frames(frames);
  auto const frame = frame_of(*r.f, "USART1", 4'000'000, false);
  auto const first = r.f->run_to_stop({.max_instructions = icount{10'000'000}, .stop_when = [&] {
                                         return r.f->field("USART1", "ISR_enabled", "RXFNE") != 0;
                                       }});
  REQUIRE(first.reason == stop_reason::user);
  CHECK(due_times(r).contains(start + 2 * frame));
}

TEST_CASE("a frame after one shorter than the dispatch lag counts from that one's stamped end")
{
  rig r{"overrun"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  auto const                              now   = r.f->target->virtual_clock().time().ps;
  auto const                              frame = frame_of(*r.f, "USART1", 4'000'000, false);
  std::array<periph::host_frame, 2> const frames{
      {{.data = 'x', .start_ps = now > 2 * frame ? now - frame - frame / 2 : 1}, {.data = 'y'}}
  };
  r.port("USART1").receive_frames(frames);
  auto const stamp = frames[0].start_ps;
  auto const stop  = r.f->run_to_stop({.max_instructions = icount{1'000'000}, .stop_when = [&] {
                                        return r.port("USART1").queued() < 2;
                                       }});
  REQUIRE(stop.reason == stop_reason::user);
  CHECK(due_times(r).contains(stamp + 2 * frame));
}

TEST_CASE("a frame in flight across a core clock change arrives at its virtual time")
{
  rig r{"overrun"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  auto const                       start = r.f->target->virtual_clock().time();
  auto const                       frame = frame_of(*r.f, "USART1", 4'000'000, false);
  std::vector<std::uint16_t> const one{'x'};
  r.port("USART1").receive(one);
  REQUIRE(
      r.f->run_to_stop(
             {.max_instructions = icount{10'000'000}, .until_time = vtime{start.ps + frame / 4}})
          .reason
      == stop_reason::time);
  auto&      rcc    = r.f->target->peripheral("RCC");
  auto const icscr1 = popcorn::find_register(rcc.description(), std::string_view{"RCC_ICSCR1"});
  REQUIRE(icscr1 != nullptr);
  auto const at  = rcc.description().base + icscr1->offset;
  auto const old = r.f->target->mem().read(at, 4);
  REQUIRE(old.has_value());
  REQUIRE(
      r.f->target->mem()
          .write(
              at, 4, (static_cast<std::uint32_t>(*old) & ~(0xFu << 28)) | (1u << 28) | (1u << 23))
          .has_value());
  REQUIRE(r.f->target->virtual_clock().core_hz() == 24'000'000);
  auto const stopped = r.f->run_to_stop({.max_instructions = icount{100'000'000}, .stop_when = [&] {
                                           return r.f->field("USART1", "ISR_enabled", "RXFNE") != 0;
                                         }});
  REQUIRE(stopped.reason == stop_reason::user);
  auto const took = r.f->target->virtual_clock().time().ps - start.ps;
  CHECK(took >= frame);
  CHECK(took <= frame + instruction_ps);
}

TEST_CASE("a FIFO loopback returns 16 frames unchanged")
{
  rig r{"loop_fifo"};
  r.port("USART1").attach(std::make_shared<stm32::loopback_endpoint>(r.port("USART1")));
  CHECK(r.finish() == std::vector<std::uint32_t>{16, 1});
}

TEST_CASE("frames arriving with RDR full set ORE, ICR clears it")
{
  rig r{"overrun"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  std::vector<std::uint16_t> const three{1, 2, 3};
  r.port("USART1").receive(three);
  CHECK(r.finish() == std::vector<std::uint32_t>{1, 0});
}

TEST_CASE("UART4 at 9600 on PCLK1 and LPUART1 at 9600 on LSE keep their frame times")
{
  rig uart4{"uart4_poll"};
  uart4.finish();
  CHECK(text(*uart4.uart4) == hello);
  spaced(*uart4.uart4, frame_of(*uart4.f, "UART4", 4'000'000, false));

  rig lpuart{"lpuart_poll"};
  lpuart.finish();
  CHECK(text(*lpuart.lpuart) == hello);
  spaced(*lpuart.lpuart, frame_of(*lpuart.f, "LPUART1", 32'768, true));
}

TEST_CASE("a zero BRR transmits nothing and logs once")
{
  rig                           r{"tx_poll"};
  std::vector<core::log_record> logged;
  auto const                    sink =
      r.f->target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  auto&      regs  = r.f->target->peripheral("USART1");
  auto const write = [&](std::string_view reg, std::uint32_t value) {
    auto const found = popcorn::find_register(regs.description(), reg);
    REQUIRE(found != nullptr);
    REQUIRE(r.f->target->model("USART1")
                ->on_write(
                    regs, found->offset, 4, regs.peek(found->offset), value,
                    {.pc = 0, .now = icount{0}})
                .has_value());
  };
  write("CR1_enabled", 0x9);
  write("TDR", 'a');
  write("TDR", 'b');
  CHECK(r.usart1->frames.empty());
  REQUIRE(logged.size() == 1);
  CHECK(logged.front().peripheral == "USART1");
}

TEST_CASE("a snapshot mid-transmission restores to the same remaining frames")
{
  rig r{"main"};
  while(r.usart1->frames.size() < 3)
  {
    REQUIRE_FALSE(r.f->run({.max_instructions = icount{64}}).stopped.has_value());
  }
  auto const saved = r.f->target->snapshot();
  auto const mark  = r.usart1->frames.size();
  r.finish();
  std::vector<periph::captured_frame> const rest{
      r.usart1->frames.begin() + static_cast<long>(mark), r.usart1->frames.end()};
  r.usart1->frames.resize(mark);
  r.f->target->restore(saved);
  r.finish();
  CHECK(
      std::vector<periph::captured_frame>{
          r.usart1->frames.begin() + static_cast<long>(mark), r.usart1->frames.end()}
      == rest);
}

TEST_CASE("a snapshot after a BRR write with UE 1 restores the stored rate and the next frames")
{
  rig r{"brr_while_enabled"};
  while(r.usart1->frames.size() < 2)
  {
    REQUIRE_FALSE(r.f->run({.max_instructions = icount{64}}).stopped.has_value());
  }
  auto const saved = r.f->target->snapshot();
  auto const mark  = r.usart1->frames.size();
  CHECK(r.f->field("USART1", "BRR", "BRR") == 416);
  r.finish();
  std::vector<periph::captured_frame> const rest{
      r.usart1->frames.begin() + static_cast<long>(mark), r.usart1->frames.end()};
  r.usart1->frames.resize(mark);
  r.f->target->restore(saved);
  CHECK(r.f->field("USART1", "BRR", "BRR") == 416);
  r.finish();
  CHECK(
      std::vector<periph::captured_frame>{
          r.usart1->frames.begin() + static_cast<long>(mark), r.usart1->frames.end()}
      == rest);
  REQUIRE(r.usart1->frames.size() == 3);
}

TEST_CASE("the transmit buffer holds one frame without FIFO mode and eight with it")
{
  for(bool const with_fifo : {false, true})
  {
    rig        r{"idle"};
    auto&      regs  = r.f->target->peripheral("USART1");
    auto const write = [&](std::string_view reg, std::uint32_t value) {
      auto const found = popcorn::find_register(regs.description(), reg);
      REQUIRE(found != nullptr);
      REQUIRE(r.f->target->model("USART1")
                  ->on_write(
                      regs, found->offset, 4, regs.peek(found->offset), value,
                      {.pc = 0, .now = icount{0}})
                  .has_value());
    };
    auto&      rcc    = r.f->target->peripheral("RCC");
    auto const enable = popcorn::find_register(rcc.description(), std::string_view{"RCC_APB2ENR"});
    auto const usart1 =
        std::ranges::find(enable->fields, std::string_view{"USART1EN"}, &popcorn::field_desc::name);
    REQUIRE(r.f->target->model("RCC")
                ->on_write(
                    rcc, enable->offset, 4, rcc.peek(enable->offset), 1u << usart1->lsb,
                    {.pc = 0, .now = icount{0}})
                .has_value());
    write("BRR", 35);
    write("CR1_enabled", 0x9u | (with_fifo ? 1u << 29 : 0u));
    CAPTURE(with_fifo);
    write("TDR", 'a');
    CHECK(r.f->field("USART1", "ISR_enabled", "TXFNF") == 1);
    write("TDR", 'b');
    CHECK(r.f->field("USART1", "ISR_enabled", "TXFNF") == (with_fifo ? 1u : 0u));
    for(char c = 'c'; c < 'j'; ++c)
    {
      write("TDR", static_cast<std::uint32_t>(c));
    }
    CHECK(r.f->field("USART1", "ISR_enabled", "TXFNF") == 0);
    auto const now = r.f->target->virtual_clock().time();
    REQUIRE(
        r.f->run_to_stop({.max_instructions = icount{1'000'000'000},
                          .until_time       = vtime{now.ps + 2'000'000'000}})
            .reason
        == stop_reason::time);
    CHECK(r.usart1->frames.size() == (with_fifo ? 9u : 2u));
  }
}

TEST_CASE("a FIFO transmission fed from the TX threshold interrupt completes")
{
  rig        r{"tx_fifo_irq"};
  auto const log = r.finish();
  REQUIRE(r.usart1->frames.size() == 16);
  for(std::size_t index = 0; index < 16; ++index)
  {
    CHECK(r.usart1->frames[index].data == 0x30 + index);
  }
  spaced(*r.usart1, frame_of(*r.f, "USART1", 4'000'000, false));
  REQUIRE(log.size() == 1);
  CHECK(log[0] >= 2);
}

TEST_CASE("RXFT rises at the RX FIFO threshold and queued() counts host frames not yet delivered")
{
  rig        r{"idle"};
  auto&      regs  = r.f->target->peripheral("USART1");
  auto const write = [&](std::string_view reg, std::uint32_t value) {
    auto const found = popcorn::find_register(regs.description(), reg);
    REQUIRE(found != nullptr);
    REQUIRE(r.f->target->model("USART1")
                ->on_write(
                    regs, found->offset, 4, regs.peek(found->offset), value,
                    {.pc = 0, .now = icount{0}})
                .has_value());
  };
  auto&      rcc    = r.f->target->peripheral("RCC");
  auto const enable = popcorn::find_register(rcc.description(), std::string_view{"RCC_APB2ENR"});
  auto const usart1 =
      std::ranges::find(enable->fields, std::string_view{"USART1EN"}, &popcorn::field_desc::name);
  REQUIRE(r.f->target->model("RCC")
              ->on_write(
                  rcc, enable->offset, 4, rcc.peek(enable->offset), 1u << usart1->lsb,
                  {.pc = 0, .now = icount{0}})
              .has_value());
  write("CR3", 2u << 25);
  write("BRR", 35);
  write("CR1_enabled", 0x5u | (1u << 29));
  std::vector<std::uint16_t> const five{1, 2, 3, 4, 5};
  r.port("USART1").receive(five);
  CHECK(r.port("USART1").queued() == 5);
  auto const stopped = r.f->run_to_stop({.max_instructions = icount{10'000'000}, .stop_when = [&] {
                                           return r.f->field("USART1", "ISR_enabled", "RXFT") != 0;
                                         }});
  REQUIRE(stopped.reason == stop_reason::user);
  CHECK(r.port("USART1").queued() == 1);
  CHECK(r.f->field("USART1", "ISR_enabled", "RXFNE") == 1);
}

TEST_CASE("a GPDMA channel feeds USART1 through its TX request, one frame at a time")
{
  constexpr std::string_view banner =
      "popcorn usart dma banner, sixty-four bytes long, sent by gpdma!\n";
  rig        r{"tx_dma"};
  auto const log = r.finish();
  CHECK(log == std::vector<std::uint32_t>{1});
  CHECK(text(*r.usart1) == banner);
  spaced(*r.usart1, frame_of(*r.f, "USART1", 4'000'000, false));

  rig again{"tx_dma"};
  again.finish();
  CHECK(again.usart1->frames == r.usart1->frames);
}

TEST_CASE("a snapshot mid-DMA transmission restores to the same remaining frames")
{
  rig r{"tx_dma"};
  while(r.usart1->frames.size() < 10)
  {
    REQUIRE_FALSE(r.f->run({.max_instructions = icount{64}}).stopped.has_value());
  }
  auto const saved = r.f->target->snapshot();
  auto const mark  = r.usart1->frames.size();
  r.finish();
  std::vector<periph::captured_frame> const rest{
      r.usart1->frames.begin() + static_cast<long>(mark), r.usart1->frames.end()};
  r.usart1->frames.resize(mark);
  r.f->target->restore(saved);
  r.finish();
  CHECK(
      std::vector<periph::captured_frame>{
          r.usart1->frames.begin() + static_cast<long>(mark), r.usart1->frames.end()}
      == rest);
}

TEST_CASE("a circular GPDMA list receives USART2 into a ring with HT and TC under TCEM 2")
{
  rig r{"rx_dma_list"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  std::vector<std::uint16_t> sent;
  for(std::uint16_t index = 0; index < 40; ++index)
  {
    sent.push_back(static_cast<std::uint16_t>(0x40u + index));
  }
  r.port("USART2").receive(sent);
  CHECK(
      r.finish()
      == std::vector<std::uint32_t>{
          0x4800'0008, 0x5400'0000, 0x4800'0008, 0x5400'0000, 0x4800'0008});
  auto const ring = sym("usart_ll", "ring");
  for(std::uint32_t index = 0; index < 16; ++index)
  {
    auto const byte = r.f->target->mem().read(ring + index, 1);
    REQUIRE(byte.has_value());
    CHECK(*byte == 0x40u + (index < 8 ? 32u + index : 16u + index));
  }
}

namespace
{
auto address_of(stm32_fixture const& f, std::string_view peripheral, std::string_view reg)
    -> popcorn::address
{
  auto const& desc  = f.target->peripheral(peripheral).description();
  auto const  found = popcorn::find_register(desc, reg);
  REQUIRE(found != nullptr);
  return desc.base + found->offset;
}

struct locked_rig
{
  rig                           r;
  std::vector<core::log_record> logged;
  core::hook_handle             sink{r.f->target->add_log_sink(
      [this](core::log_record const& record) { logged.push_back(record); })};

  explicit locked_rig(bool strict = false) : r{"idle", strict}
  {
    set_bit("RCC", "RCC_APB2ENR", 14);
    set_bit("RCC", "RCC_APB3ENR", 6);
  }

  void set_bit(std::string_view peripheral, std::string_view reg, std::uint32_t bit) const
  {
    debugger(peripheral, reg, read(peripheral, reg) | (1u << bit));
  }

  void cpu(std::string_view peripheral, std::string_view reg, std::uint32_t value) const
  {
    auto* const probe = r.f->model_of<bus_probe>("DAC1");
    REQUIRE(probe != nullptr);
    REQUIRE(probe->context.services
                .write(address_of(*r.f, peripheral, reg), 4, value, popcorn::initiator::cpu)
                .has_value());
  }

  [[nodiscard]] auto
      refuses(std::string_view peripheral, std::string_view reg, std::uint32_t value) const -> bool
  {
    auto* const probe = r.f->model_of<bus_probe>("DAC1");
    REQUIRE(probe != nullptr);
    try
    {
      static_cast<void>(probe->context.services.write(
          address_of(*r.f, peripheral, reg), 4, value, popcorn::initiator::cpu));
    }
    catch(popcorn::model_error const&)
    {
      return true;
    }
    return false;
  }

  void dma(std::string_view peripheral, std::string_view reg, std::uint32_t value) const
  {
    auto* const probe = r.f->model_of<bus_probe>("DAC1");
    REQUIRE(probe != nullptr);
    REQUIRE(probe->context.services
                .write(address_of(*r.f, peripheral, reg), 4, value, popcorn::initiator::dma)
                .has_value());
  }

  void debugger(std::string_view peripheral, std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(r.f->target->mem().write(address_of(*r.f, peripheral, reg), 4, value).has_value());
  }

  [[nodiscard]] auto read(std::string_view peripheral, std::string_view reg) const -> std::uint32_t
  {
    auto const value = r.f->target->mem().read(address_of(*r.f, peripheral, reg), 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }
};

constexpr std::uint32_t ue = 1;
}

TEST_CASE(
    "a BRR write with UE 1 is stored, measured on an STM32U575, and the next frame has the new "
    "rate, inferred, firmware")
{
  rig                           r{"brr_while_enabled"};
  std::vector<core::log_record> logged;
  auto const                    sink =
      r.f->target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  CHECK(r.finish() == std::vector<std::uint32_t>{416});
  CHECK(text(*r.usart1) == "ABC");
  auto const frame = 10 * ps_per_second * 416 / 4'000'000;
  REQUIRE(r.usart1->frames.size() == 3);
  auto const gap = r.usart1->frames[2].at.ps - r.usart1->frames[1].at.ps;
  CHECK(gap + instruction_ps >= frame);
  CHECK(gap <= frame + instruction_ps);
  CHECK(logged.empty());
}

TEST_CASE("a BRR write with UE 1 raises nothing under strict peripherals, firmware")
{
  rig r{"brr_while_enabled", true};
  CHECK(r.finish() == std::vector<std::uint32_t>{416});
  CHECK(text(*r.usart1) == "ABC");
}

TEST_CASE("UE-locked USART1 and LPUART1 fields keep their value on CPU writes with UE 1")
{
  locked_rig t;
  SUBCASE("USART1")
  {
    t.cpu("USART1", "CR1_enabled", ue);
    t.cpu("USART1", "CR1_enabled", ue | (1u << 12) | (1u << 6));
    CHECK(t.read("USART1", "CR1_enabled") == (ue | (1u << 6)));
    t.cpu("USART1", "CR2", 2u << 12);
    CHECK(t.read("USART1", "CR2") == 0);
    t.cpu("USART1", "CR2", 1u << 21);
    CHECK(t.read("USART1", "CR2") == 1u << 21);
    t.cpu("USART1", "CR3", (1u << 0) | (1u << 12));
    CHECK(t.read("USART1", "CR3") == 1u);
    t.cpu("USART1", "CR3", 1u | (3u << 17));
    CHECK(t.read("USART1", "CR3") == (1u | (3u << 17)));
    t.cpu("USART1", "CR3", 1u);
    t.cpu("USART1", "BRR", 416);
    CHECK(t.read("USART1", "BRR") == 416);
    t.dma("USART1", "BRR", 417);
    CHECK(t.read("USART1", "BRR") == 417);
    t.cpu("USART1", "PRESC", 3);
    CHECK(t.read("USART1", "PRESC") == 0);
    REQUIRE(t.logged.size() == 4);
    CHECK(t.logged[0].reg == "CR1");
    t.debugger("USART1", "BRR", 416);
    CHECK(t.read("USART1", "BRR") == 416);
    CHECK(t.logged.size() == 4);
    t.cpu("USART1", "CR1_enabled", 0);
    t.cpu("USART1", "BRR", 35);
    CHECK(t.read("USART1", "BRR") == 35);
  }
  SUBCASE("LPUART1")
  {
    t.cpu("LPUART1", "CR1", ue);
    t.cpu("LPUART1", "CR1", ue | (1u << 12) | (1u << 29));
    CHECK(t.read("LPUART1", "CR1") == ue);
    t.cpu("LPUART1", "CR2", 2u << 12);
    CHECK(t.read("LPUART1", "CR2") == 0);
    t.cpu("LPUART1", "BRR", 0x300);
    CHECK(t.read("LPUART1", "BRR") == 0x300);
  }
}

TEST_CASE(
    "SCARCNT takes a write with UE 1, measured on an STM32U575, ABRMOD is locked only with ABREN")
{
  locked_rig t;
  t.cpu("USART1", "CR3", 5u << 17);
  t.cpu("USART1", "CR1_enabled", ue);
  t.cpu("USART1", "CR3", 3u << 17);
  CHECK(t.read("USART1", "CR3") == 3u << 17);
  t.cpu("USART1", "CR3", 0);
  CHECK(t.read("USART1", "CR3") == 0);
  t.cpu("USART1", "CR2", 1u << 21);
  CHECK(t.read("USART1", "CR2") == 1u << 21);
  t.cpu("USART1", "CR1_enabled", 0);
  t.cpu("USART1", "CR2", 1u << 20);
  t.cpu("USART1", "CR1_enabled", ue);
  t.cpu("USART1", "CR2", (1u << 20) | (2u << 21));
  CHECK(t.read("USART1", "CR2") == 1u << 20);
}

TEST_CASE(
    "a CR1 write of 0 with UE 1 clears UE and keeps the locked fields, measured on an STM32U575, "
    "no log, no error")
{
  locked_rig t{true};
  t.cpu("USART1", "CR1_enabled", ue | (1u << 12));
  t.cpu("USART1", "CR1_enabled", 0);
  CHECK(t.read("USART1", "CR1_enabled") == (1u << 12));
  CHECK(t.logged.empty());
}

TEST_CASE(
    "a CR1 word that clears UE keeps M0, PCE, OVER8 and FIFOEN and lands IDLEIE, a word that sets "
    "UE takes them, measured on an STM32U575, no log, no strict error")
{
  constexpr std::uint32_t idleie = 1u << 4;
  locked_rig              t{true};
  for(auto const bit : {1u << 12, 1u << 10, 1u << 15, 1u << 29})
  {
    CAPTURE(bit);
    t.cpu("USART1", "CR1_enabled", ue | bit);
    CHECK(t.read("USART1", "CR1_enabled") == (ue | bit));
    t.cpu("USART1", "CR1_enabled", idleie);
    CHECK(t.read("USART1", "CR1_enabled") == (bit | idleie));
    t.cpu("USART1", "CR1_enabled", 0);
    CHECK(t.read("USART1", "CR1_enabled") == 0);
  }
  for(auto const bit : {1u << 12, 1u << 10, 1u << 29})
  {
    CAPTURE(bit);
    t.cpu("LPUART1", "CR1", ue | bit);
    t.cpu("LPUART1", "CR1", idleie);
    CHECK(t.read("LPUART1", "CR1") == (bit | idleie));
    t.cpu("LPUART1", "CR1", 0);
    CHECK(t.read("LPUART1", "CR1") == 0);
  }
  CHECK(t.logged.empty());
}

TEST_CASE("CLKEN written with UE 1 keeps its value on U5 USART1, measured on an STM32U575")
{
  constexpr std::uint32_t clken = 1u << 11;
  locked_rig              t;
  t.cpu("USART1", "CR1_enabled", ue);
  t.cpu("USART1", "CR2", clken);
  CHECK(t.read("USART1", "CR2") == 0);
  CHECK(t.logged.size() == 1);
  t.cpu("USART1", "CR1_enabled", 0);
  t.cpu("USART1", "CR2", clken);
  CHECK(t.read("USART1", "CR2") == clken);
}

TEST_CASE("LPUART BRR written below 0x300 keeps the old value, 0x300 is stored, inferred on the U5")
{
  for(auto const enabled : {0u, ue})
  {
    CAPTURE(enabled);
    locked_rig t;
    t.cpu("LPUART1", "BRR", 0x345);
    t.cpu("LPUART1", "CR1", enabled);
    t.cpu("LPUART1", "BRR", 0x2FF);
    CHECK(t.read("LPUART1", "BRR") == 0x345);
    t.cpu("LPUART1", "BRR", 0);
    CHECK(t.read("LPUART1", "BRR") == 0x345);
    REQUIRE(t.logged.size() == 1);
    CHECK(t.logged[0].reg == "BRR");
    t.dma("LPUART1", "BRR", 0x100);
    CHECK(t.read("LPUART1", "BRR") == 0x345);
    t.cpu("LPUART1", "BRR", 0x300);
    CHECK(t.read("LPUART1", "BRR") == 0x300);
    t.debugger("LPUART1", "BRR", 0x10);
    CHECK(t.read("LPUART1", "BRR") == 0x10);
    locked_rig s{true};
    s.cpu("LPUART1", "BRR", 0x345);
    s.cpu("LPUART1", "CR1", enabled);
    CHECK(s.refuses("LPUART1", "BRR", 0x2FF));
    CHECK(s.read("LPUART1", "BRR") == 0x345);
  }
}

TEST_CASE("a write of the BRR value an LPUART already holds logs nothing, UE 0 and UE 1")
{
  for(auto const enabled : {0u, ue})
  {
    CAPTURE(enabled);
    locked_rig t{true};
    t.cpu("LPUART1", "CR1", enabled);
    t.cpu("LPUART1", "BRR", 0);
    CHECK(t.read("LPUART1", "BRR") == 0);
    t.cpu("LPUART1", "BRR", 0x345);
    t.cpu("LPUART1", "BRR", 0x345);
    CHECK(t.read("LPUART1", "BRR") == 0x345);
    CHECK(t.logged.empty());
  }
}

TEST_CASE("UESM written 1 on U5 USART1 logs once, a model_error under strict before the store")
{
  constexpr std::uint32_t uesm = 1u << 1;
  locked_rig              t;
  t.cpu("USART1", "CR1_enabled", uesm);
  t.cpu("USART1", "CR1_enabled", uesm);
  CHECK(t.read("USART1", "CR1_enabled") == uesm);
  CHECK(
      std::ranges::count_if(
          t.logged,
          [](core::log_record const& record) {
            return record.message.find("Stop mode") != std::string::npos;
          })
      == 1);
  locked_rig  s{true};
  auto* const probe = s.r.f->model_of<bus_probe>("DAC1");
  REQUIRE(probe != nullptr);
  CHECK_THROWS_AS(
      static_cast<void>(probe->context.services.write(
          address_of(*s.r.f, "USART1", "CR1_enabled"), 4, uesm, popcorn::initiator::cpu)),
      popcorn::model_error);
  CHECK(s.read("USART1", "CR1_enabled") == 0);
}

namespace
{
constexpr std::uint64_t us_ps         = 1'000'000;
constexpr std::uint64_t ms_ps         = 1'000'000'000;
constexpr std::uint32_t link_byte     = 1;
constexpr std::uint32_t link_idle     = 2;
constexpr std::uint64_t cycles_per_us = 160;

struct line_post
{
  bool               abort{};
  periph::line_frame frame{};
  vtime              at{};
};

class mailbox final : public periph::uart_endpoint
{
public:
  std::vector<line_post>                         posts;
  std::vector<periph::line_frame>                endings;
  std::vector<periph::captured_frame>            sent;
  std::vector<periph::line_frame>                receipts;
  std::vector<std::uint64_t>                     receipt_times;
  std::move_only_function<std::uint64_t() const> clock;
  int                                            transmissions = 0;

  periph::line_format                               format;
  std::vector<std::pair<periph::uart_error, vtime>> line_errors;

  [[nodiscard]] auto heard_format() const -> periph::line_format override
  {
    return format;
  }

  void line_error(periph::uart_error kind, vtime at) override
  {
    line_errors.emplace_back(kind, at);
  }

  void received(periph::line_frame const& frame) override
  {
    receipts.push_back(frame);
    receipt_times.push_back(clock ? clock() : 0);
  }

  void transmitted(std::uint16_t data, vtime at, bool brk) override
  {
    ++transmissions;
    sent.push_back({.data = data, .at = at, .brk = brk});
  }

  void started(periph::line_frame const& frame) override
  {
    posts.push_back({.frame = frame});
  }

  void ending(periph::line_frame const& frame) override
  {
    endings.push_back(frame);
  }

  void aborted(vtime at) override
  {
    posts.push_back({.abort = true, .at = at});
  }
};

struct member
{
  std::shared_ptr<mailbox>       box = std::make_shared<mailbox>();
  stm32::board                   board{};
  std::unique_ptr<stm32_fixture> f;
  std::uint64_t                  origin{};
  std::uint64_t                  slice{1'000'000'000};

  explicit member(
      std::string_view entry,
      std::uint64_t    instructions = 1'000'000'000,
      bool             probe        = false)
      : slice{instructions}
  {
    board.uarts.emplace("USART1", box);
    auto options   = popcorn::testing::stm32_options();
    options.models = stm32::factories(board, u575());
    if(probe)
    {
      options.models.insert_or_assign(
          "DAC1", [](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&) {
            return std::make_shared<bus_probe>(ctx);
          });
    }
    f = std::make_unique<stm32_fixture>(u575(), "usart_ll", std::move(options));
    REQUIRE(
        f->run_to_stop({.max_instructions = icount{100'000'000}, .until = sym("usart_ll", "main")})
            .reason
        == stop_reason::address);
    f->set("pc", sym("usart_ll", entry));
    origin = f->target->virtual_clock().time().ps;
  }

  auto port() const -> stm32::uart_link_port&
  {
    auto* const found = f->model_of<stm32::uart_link_port>("USART1");
    REQUIRE(found != nullptr);
    return *found;
  }

  auto to(std::uint64_t system_ps, bool hold = false) const -> stop_reason
  {
    for(;;)
    {
      auto const result = f->run(
          {.max_instructions = icount{slice},
           .wall_budget      = std::chrono::seconds{60},
           .until_time       = vtime{origin + system_ps},
           .hold_from_until  = hold});
      if(result.stopped)
      {
        return result.stopped->reason;
      }
    }
  }
};

auto shifted(vtime at, member const& from, member const& into, std::uint64_t latency) -> vtime
{
  return vtime{at.ps - from.origin + into.origin + latency};
}

void deliver(
    line_post const& post,
    member const&    from,
    member const&    into,
    std::uint64_t    latency,
    std::string_view unit = "USART1")
{
  auto* const port = into.f->model_of<stm32::uart_link_port>(unit);
  REQUIRE(port != nullptr);
  if(post.abort)
  {
    port->cancel_in_flight(shifted(post.at, from, into, latency), 1);
    return;
  }
  auto frame  = post.frame;
  frame.start = shifted(frame.start, from, into, latency);
  frame.end   = shifted(frame.end, from, into, latency);
  port->receive_at(frame, 1);
}

struct link_result
{
  std::vector<std::uint32_t> log;
  std::vector<line_post>     posts;
};

auto horizon_of(std::vector<line_post> const& posts, member const& sender, std::uint64_t latency)
    -> std::uint64_t
{
  std::uint64_t last = 0;
  for(auto const& post : posts)
  {
    last = std::max(last, (post.abort ? post.at.ps : post.frame.end.ps) - sender.origin);
  }
  return last + latency + ms_ps;
}

struct host_byte
{
  std::uint64_t at{};
  std::uint16_t data{};
};

void inject(member const& b, std::optional<host_byte> const& host)
{
  if(host)
  {
    std::vector<std::uint16_t> const one{host->data};
    b.port().receive(one);
  }
}

void set_baud(member const& b, std::uint32_t baud)
{
  if(baud != 0)
  {
    REQUIRE(b.f->target->mem().write(sym("usart_ll", "link_baud"), 4, baud).has_value());
  }
}

auto oracle(
    std::string_view         script,
    std::uint64_t            latency,
    std::string_view         receiver = "link_rx",
    std::optional<host_byte> host     = {},
    std::uint32_t            rx_baud  = 0) -> link_result
{
  member a{script};
  member b{receiver};
  set_baud(b, rx_baud);
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  for(auto const& post : a.box->posts)
  {
    deliver(post, a, b, latency);
  }
  if(host)
  {
    REQUIRE(b.to(host->at) == stop_reason::time);
    inject(b, host);
  }
  REQUIRE(b.to(horizon_of(a.box->posts, a, latency)) == stop_reason::time);
  return {.log = b.f->log(), .posts = a.box->posts};
}

auto barriers(
    std::string_view         script,
    std::uint64_t            latency,
    std::uint64_t            window,
    std::uint64_t            slice    = 1'000'000'000,
    std::string_view         receiver = "link_rx",
    std::optional<host_byte> host     = {},
    std::uint32_t            rx_baud  = 0) -> link_result
{
  member a{script, slice};
  member b{receiver, slice};
  set_baud(b, rx_baud);
  bool        done      = false;
  std::size_t delivered = 0;
  for(std::uint64_t barrier = window; not done; barrier += window)
  {
    done = a.to(barrier) == stop_reason::user;
    if(host and host->at <= barrier)
    {
      REQUIRE(b.to(host->at) == stop_reason::time);
      inject(b, host);
      host.reset();
    }
    REQUIRE(b.to(barrier, true) == stop_reason::time);
    for(; delivered < a.box->posts.size(); ++delivered)
    {
      deliver(a.box->posts[delivered], a, b, latency);
    }
  }
  REQUIRE(b.to(horizon_of(a.box->posts, a, latency)) == stop_reason::time);
  return {.log = b.f->log(), .posts = a.box->posts};
}

struct entry
{
  std::uint32_t kind{};
  std::uint32_t data{};
  std::uint32_t cycles{};
};

auto entries(std::vector<std::uint32_t> const& log) -> std::vector<entry>
{
  std::vector<entry> out;
  for(std::size_t index = 0; index + 1 < log.size(); index += 2)
  {
    out.push_back(
        {.kind = log[index] >> 16, .data = log[index] & 0xffffu, .cycles = log[index + 1]});
  }
  return out;
}

auto count_of(std::vector<std::uint32_t> const& log, std::uint32_t kind) -> std::size_t
{
  return static_cast<std::size_t>(
      std::ranges::count_if(entries(log), [kind](entry const& one) { return one.kind == kind; }));
}
}

TEST_CASE("a linked receiver gets the scripted frames the same whatever the barrier window")
{
  constexpr auto latency   = 20 * us_ps;
  auto const     reference = oracle("link_tx", latency);
  REQUIRE(count_of(reference.log, link_byte) == 64);
  CHECK(reference.posts.size() == 64);
  for(auto const window : {20 * us_ps, 7 * us_ps, us_ps})
  {
    CAPTURE(window);
    CHECK(barriers("link_tx", latency, window).log == reference.log);
  }
  CHECK(barriers("link_tx", latency, 20 * us_ps, 100).log == reference.log);
}

TEST_CASE("IDLE rises once per gap longer than a frame, at the last end plus L plus a frame")
{
  constexpr auto latency   = 20 * us_ps;
  auto const     reference = oracle("link_tx", latency);
  CHECK(count_of(reference.log, link_idle) == 3);
  auto const               seen = entries(reference.log);
  std::vector<std::size_t> idles;
  for(std::size_t index = 0; index < seen.size(); ++index)
  {
    if(seen[index].kind == link_idle)
    {
      idles.push_back(index);
    }
  }
  CHECK(idles == std::vector<std::size_t>{20, 41, 63 + 3});
}

TEST_CASE("IDLE rises in gaps between one frame and L although the next frame is queued")
{
  constexpr auto latency   = 100 * us_ps;
  auto const     reference = oracle("link_tx", latency);
  CHECK(count_of(reference.log, link_idle) == 3);
  for(auto const window : {100 * us_ps, 30 * us_ps})
  {
    CAPTURE(window);
    CHECK(barriers("link_tx", latency, window).log == reference.log);
  }
}

TEST_CASE("a longer latency shifts every received byte by the difference, exactly")
{
  auto const near = entries(oracle("link_tx", 20 * us_ps).log);
  auto const far  = entries(oracle("link_tx", 40 * us_ps).log);
  REQUIRE(near.size() == far.size());
  for(std::size_t index = 0; index < near.size(); ++index)
  {
    CAPTURE(index);
    CHECK(far[index].kind == near[index].kind);
    CHECK(far[index].data == near[index].data);
    CHECK(far[index].cycles - near[index].cycles == 20 * cycles_per_us);
  }
}

TEST_CASE("each frame reaches RDR at its sender's stop-bit end plus L, at the instruction")
{
  constexpr auto latency = 20 * us_ps;
  member         a{"link_tx"};
  member         b{"link_rx"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  auto const& first = a.box->posts.front().frame;
  CHECK(first.end.ps - first.start.ps == first.frame_ps);
  REQUIRE(b.to(first.start.ps - a.origin) == stop_reason::time);
  deliver(a.box->posts.front(), a, b, latency);
  auto const arrives = first.end.ps - a.origin + latency;
  auto const pending = b.f->target->snapshot().data().events.pending;
  auto const linked  = std::ranges::find(pending, std::uint32_t{1}, &core::event::lane);
  REQUIRE(linked != pending.end());
  CHECK(linked->due_ps == b.origin + arrives);
  REQUIRE(b.to(arrives - 7 * us_ps / 1000) == stop_reason::time);
  CHECK(b.f->field("USART1", "ISR_enabled", "RXFNE") == 0);
  auto const stopped =
      b.f->run({.wall_budget = std::chrono::seconds{60}, .exact_instructions = icount{1}});
  CHECK(stopped.executed.value == 1);
  CHECK(b.f->target->virtual_clock().time().ps >= b.origin + arrives);
  CHECK(b.f->target->virtual_clock().time().ps < b.origin + arrives + 2 * 6'250);
  CHECK(b.f->field("USART1", "ISR_enabled", "RXFNE") == 1);
}

TEST_CASE("a PRESC divisor of 6 stays exact in the frame time, RM0456 66.5.8")
{
  member a{"link_tx", 1'000'000'000, true};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{100'000'000},
                        .stop_when        = [&] { return not a.box->posts.empty(); }})
          .reason
      == stop_reason::user);
  auto const hz = a.f->target->virtual_clock().core_hz();
  REQUIRE(hz == 160'000'000);
  auto const brr = std::uint64_t{a.f->field("USART1", "BRR", "BRR")};
  REQUIRE(brr == 347);
  CHECK(a.box->posts.front().frame.frame_ps == 10 * brr * ps_per_second / hz);

  auto* const probe = a.f->model_of<bus_probe>("DAC1");
  REQUIRE(probe != nullptr);
  auto const cpu = [&](std::string_view reg, std::uint32_t value) {
    REQUIRE(probe->context.services
                .write(address_of(*a.f, "USART1", reg), 4, value, popcorn::initiator::cpu)
                .has_value());
  };
  auto const cr1 = a.f->target->mem().read(address_of(*a.f, "USART1", "CR1_enabled"), 4);
  REQUIRE(cr1.has_value());
  auto const enabled = static_cast<std::uint32_t>(*cr1);
  REQUIRE((enabled & ue) != 0);
  cpu("CR1_enabled", enabled & ~ue);
  cpu("PRESC", 3);
  cpu("CR1_enabled", enabled);
  REQUIRE(a.f->field("USART1", "PRESC", "PRESCALER") == 3);

  auto const before = a.box->posts.size();
  auto const later  = [&] {
    return std::ranges::count_if(
        a.box->posts | std::views::drop(before),
        [](line_post const& post) { return not post.abort; });
  };
  REQUIRE(
      a.f->run_to_stop(
             {.max_instructions = icount{100'000'000}, .stop_when = [&] { return later() >= 2; }})
          .reason
      == stop_reason::user);
  auto const& frame = a.box->posts.back().frame;
  REQUIRE_FALSE(a.box->posts.back().abort);
  CHECK(frame.frame_ps == 10 * brr * 6 * ps_per_second / hz);
  CHECK(frame.frame_ps == 130'125'000);
  CHECK(frame.end.ps - frame.start.ps == frame.frame_ps);
}

TEST_CASE("an aborted frame never reaches RDR, the next one does, whatever the window")
{
  constexpr auto             latency   = 20 * us_ps;
  auto const                 reference = oracle("link_abort", latency);
  std::vector<std::uint32_t> bytes;
  for(auto const& one : entries(reference.log))
  {
    if(one.kind == link_byte)
    {
      bytes.push_back(one.data);
    }
  }
  CHECK(bytes == std::vector<std::uint32_t>{'a', 'c'});
  CHECK(
      std::ranges::count_if(reference.posts, [](line_post const& post) { return post.abort; })
      == 1);
  for(auto const window : {latency, latency / 4})
  {
    CAPTURE(window);
    CHECK(barriers("link_abort", latency, window).log == reference.log);
  }
}

TEST_CASE("a frame queued ahead of the head becomes the head, both arrive at their own ends")
{
  member b{"link_rx"};
  REQUIRE(b.to(2 * ms_ps) == stop_reason::time);
  auto const base  = b.f->target->virtual_clock().time().ps;
  auto const frame = [&](std::uint16_t data, std::uint64_t end_us) {
    return periph::line_frame{
        .data     = data,
        .frame_ps = 21 * us_ps,
        .start    = vtime{base + (end_us - 21) * us_ps},
        .end      = vtime{base + end_us * us_ps}};
  };
  b.port().receive_at(frame('x', 200), 1);
  b.port().receive_at(frame('y', 100), 1);
  REQUIRE(b.to(base - b.origin + ms_ps) == stop_reason::time);
  auto const                 seen = entries(b.f->log());
  std::vector<std::uint32_t> bytes;
  for(auto const& one : seen)
  {
    if(one.kind == link_byte)
    {
      bytes.push_back(one.data);
    }
  }
  CHECK(bytes == std::vector<std::uint32_t>{'y', 'x'});
}

TEST_CASE("a reset of the receiver drops the frames queued from the other machine")
{
  member a{"link_tx"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  member b{"link_rx"};
  REQUIRE(b.to(a.box->posts.front().frame.start.ps - a.origin) == stop_reason::time);
  for(std::size_t index = 0; index < 3; ++index)
  {
    deliver(a.box->posts[index], a, b, 20 * us_ps);
  }
  b.f->target->reset();
  REQUIRE(
      b.f->run_to_stop({.max_instructions = icount{100'000'000}, .until = sym("usart_ll", "main")})
          .reason
      == stop_reason::address);
  b.f->set("pc", sym("usart_ll", "link_rx"));
  b.origin = b.f->target->virtual_clock().time().ps;
  REQUIRE(b.to(ms_ps) == stop_reason::time);
  CHECK(count_of(b.f->log(), link_byte) == 0);
  auto const now = b.f->target->virtual_clock().time().ps;
  b.port().receive_at(
      {.data     = 'z',
       .frame_ps = 21 * us_ps,
       .start    = vtime{now + 79 * us_ps},
       .end      = vtime{now + 100 * us_ps}},
      1);
  std::uint64_t last = 0;
  for(std::size_t index = 0; index < 3; ++index)
  {
    last = std::max(last, shifted(a.box->posts[index].frame.end, a, b, 20 * us_ps).ps);
  }
  REQUIRE(b.to(std::max(last, now + 100 * us_ps) - b.origin + ms_ps) == stop_reason::time);
  std::vector<std::uint32_t> bytes;
  for(auto const& one : entries(b.f->log()))
  {
    if(one.kind == link_byte)
    {
      bytes.push_back(one.data);
    }
  }
  CHECK(bytes == std::vector<std::uint32_t>{'z'});
}

TEST_CASE("a receiver snapshot mid-gap and mid-frame resumes in a fresh machine as the oracle")
{
  constexpr auto latency   = 20 * us_ps;
  constexpr auto window    = 7 * us_ps;
  auto const     reference = oracle("link_tx", latency);
  for(auto const cut : {std::size_t{21}, std::size_t{30}})
  {
    CAPTURE(cut);
    member      a{"link_tx"};
    auto        b         = std::make_unique<member>("link_rx");
    bool        done      = false;
    bool        saved     = false;
    std::size_t delivered = 0;
    for(std::uint64_t barrier = window; not done; barrier += window)
    {
      done = a.to(barrier) == stop_reason::user;
      REQUIRE(b->to(barrier, true) == stop_reason::time);
      for(; delivered < a.box->posts.size(); ++delivered)
      {
        deliver(a.box->posts[delivered], a, *b, latency);
      }
      if(not saved and count_of(b->f->log(), link_byte) >= cut)
      {
        auto const bytes = core::encode_snapshot(b->f->target->snapshot().data());
        auto       fresh = std::make_unique<member>("link_rx");
        fresh->f->target->restore(core::snapshot{core::decode_snapshot(bytes)});
        fresh->origin = b->origin;
        b             = std::move(fresh);
        saved         = true;
      }
    }
    REQUIRE(saved);
    REQUIRE(b->to(horizon_of(a.box->posts, a, latency)) == stop_reason::time);
    CHECK(b->f->log() == reference.log);
  }
}

TEST_CASE("the sender posts each frame at its start bit, aborts once on a UE clear, not on reset")
{
  member a{"link_abort"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  auto const& posts = a.box->posts;
  REQUIRE(posts.size() == 4);
  CHECK_FALSE(posts[0].abort);
  CHECK(posts[1].frame.data == 'b');
  CHECK(posts[2].abort);
  CHECK(posts[2].at.ps > posts[1].frame.start.ps);
  CHECK(posts[2].at.ps < posts[1].frame.end.ps);
  CHECK(posts[3].frame.data == 'c');
  for(auto const& post : posts)
  {
    if(not post.abort)
    {
      CHECK(post.frame.end.ps - post.frame.start.ps == post.frame.frame_ps);
      CHECK(post.frame.word_bits == 8);
      CHECK(post.frame.half_stops == 2);
    }
  }
  CHECK(a.box->transmissions == 2);
  a.f->target->reset();
  CHECK(posts.size() == 4);
}

TEST_CASE("a frame landing on the count of a host frame orders the same whatever the window")
{
  constexpr std::uint16_t host_data = 0x99;
  member                  a{"link_tx"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  REQUIRE(a.box->posts.size() == 64);
  auto const& first  = a.box->posts[40];
  auto const  before = first.frame.start.ps - a.origin - us_ps;

  member probe{"link_rx_2stop"};
  REQUIRE(probe.to(before) == stop_reason::time);
  auto const t0   = probe.f->target->virtual_clock().time().ps;
  auto const brr  = probe.f->field("USART1", "BRR", "BRR");
  auto const f_rx = 22 * ps_per_second * brr / (2 * 160'000'000);
  deliver(first, a, probe, 0);
  auto const pending = probe.f->target->snapshot().data().events.pending;
  auto const linked  = std::ranges::find(pending, std::uint32_t{1}, &core::event::lane);
  REQUIRE(linked != pending.end());
  REQUIRE(t0 + f_rx > linked->due_ps);
  auto const latency = t0 + f_rx - linked->due_ps;
  CAPTURE(latency);

  auto const host      = host_byte{.at = before, .data = host_data};
  auto const reference = oracle("link_tx", latency, "link_rx_2stop", host);
  auto const seen      = entries(reference.log);
  CHECK(std::ranges::any_of(seen, [](entry const& one) {
    return one.kind == link_byte and one.data == host_data;
  }));
  CHECK(std::ranges::none_of(seen, [](entry const& one) {
    return one.kind == link_byte and one.data == 0x20u + 40u;
  }));
  CHECK(count_of(reference.log, 3) == 1);
  for(auto const window : {latency, latency / 3})
  {
    CAPTURE(window);
    CHECK(
        barriers("link_tx", latency, window, 1'000'000'000, "link_rx_2stop", host).log
        == reference.log);
  }
}

TEST_CASE("an aborted frame ends on the wire's lane at the abort, delivering nothing")
{
  constexpr auto latency = 20 * us_ps;
  member         a{"link_abort"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  member      b{"link_rx"};
  auto const& posts = a.box->posts;
  REQUIRE(posts.size() == 4);
  REQUIRE(b.to(posts[1].frame.start.ps - a.origin) == stop_reason::time);
  deliver(posts[1], a, b, latency);
  deliver(posts[2], a, b, latency);
  auto const pending = b.f->target->snapshot().data().events.pending;
  auto const cut     = std::ranges::find_if(
      pending, [](core::event const& one) { return one.id.kind == 3 and one.lane == 1; });
  REQUIRE(cut != pending.end());
  CHECK(cut->due_ps == shifted(posts[2].at, a, b, latency).ps);
  CHECK(std::ranges::none_of(pending, [](core::event const& one) { return one.id.kind == 2; }));
}

TEST_CASE("an abort behind a queued frame idles the line one frame after the abort at any window")
{
  constexpr auto             latency   = 20 * us_ps;
  auto const                 reference = oracle("link_abort_b2b", latency);
  auto const                 seen      = entries(reference.log);
  std::vector<std::uint32_t> bytes;
  for(auto const& one : seen)
  {
    if(one.kind == link_byte)
    {
      bytes.push_back(one.data);
    }
  }
  CHECK(bytes == std::vector<std::uint32_t>{'a', 'c'});
  auto const& posts = reference.posts;
  REQUIRE(posts.size() == 4);
  REQUIRE(posts[2].abort);
  REQUIRE(seen.size() >= 3);
  CHECK(seen[0].data == 'a');
  CHECK(seen[1].kind == link_idle);
  auto const after_a  = posts[2].at.ps - posts[0].frame.end.ps + posts[0].frame.frame_ps;
  auto const expected = static_cast<std::int64_t>(after_a / 6'250);
  auto const measured = static_cast<std::int64_t>(seen[1].cycles - seen[0].cycles);
  CAPTURE(expected);
  CAPTURE(measured);
  CHECK(measured >= expected - 20);
  CHECK(measured <= expected + 20);
  for(auto const window : {latency, latency / 4, latency / 20})
  {
    CAPTURE(window);
    CHECK(barriers("link_abort_b2b", latency, window).log == reference.log);
  }
}

namespace
{
auto usart_isr(stm32_fixture const& f, std::string_view unit, std::string_view name)
    -> std::uint32_t
{
  return f.field(unit, "ISR_enabled", name);
}

auto ring_bytes(stm32_fixture const& f) -> std::vector<std::uint32_t>
{
  auto const                 ring = sym("usart_ll", "ring");
  std::vector<std::uint32_t> out;
  for(std::uint32_t index = 0; index < 16; ++index)
  {
    auto const byte = f.target->mem().read(ring + index, 1);
    REQUIRE(byte.has_value());
    out.push_back(static_cast<std::uint32_t>(*byte));
  }
  return out;
}

void run_for(stm32_fixture const& f, std::uint64_t ps)
{
  REQUIRE(
      f.run_to_stop({.max_instructions = icount{1'000'000'000},
                     .until_time       = vtime{f.target->virtual_clock().time().ps + ps}})
          .reason
      == stop_reason::time);
}

auto rdr_of(stm32_fixture const& f, std::string_view unit) -> std::uint32_t
{
  auto const value = f.target->mem().read(f.target->peripheral(unit).description().base + 0x24, 4);
  REQUIRE(value.has_value());
  return static_cast<std::uint32_t>(*value) & 0xffu;
}

constexpr std::uint64_t frame_115200 = 10 * ps_per_second / 115'200;
}

TEST_CASE("a held receiver's RX ring keeps filling without its GPDMA freeze bit, no overrun")
{
  rig r{"rx_dma_list"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  r.f->target->hold_core(true);
  std::vector<std::uint16_t> sent;
  for(std::uint16_t index = 0; index < 10; ++index)
  {
    sent.push_back(static_cast<std::uint16_t>(0x40u + index));
  }
  r.port("USART2").receive(sent);
  run_for(*r.f, 12 * frame_115200);
  auto const ring = ring_bytes(*r.f);
  for(std::uint32_t index = 0; index < 10; ++index)
  {
    CHECK(ring[index] == 0x40u + index);
  }
  CHECK(usart_isr(*r.f, "USART2", "ORE") == 0);
}

TEST_CASE("with its GPDMA freeze bit a held receiver's ring stops and the second frame overruns")
{
  rig r{"rx_dma_list"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  popcorn::testing::set_debug_freeze(*r.f, "DBG_GPDMA3_STOP", true);
  r.f->target->hold_core(true);
  std::vector<std::uint16_t> sent;
  for(std::uint16_t index = 0; index < 4; ++index)
  {
    sent.push_back(static_cast<std::uint16_t>(0x40u + index));
  }
  r.port("USART2").receive(sent);
  run_for(*r.f, frame_115200 + frame_115200 / 2);
  CHECK(usart_isr(*r.f, "USART2", "RXFNE") == 1);
  CHECK(usart_isr(*r.f, "USART2", "ORE") == 0);
  run_for(*r.f, frame_115200);
  CHECK(usart_isr(*r.f, "USART2", "ORE") == 1);
  CHECK(ring_bytes(*r.f) == std::vector<std::uint32_t>(16, 0));
  CHECK(rdr_of(*r.f, "USART2") == 0x40u);
}

TEST_CASE("a held core without RX DMA keeps the first byte, overruns, and takes the ISR first")
{
  rig r{"rx_irq"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  r.f->target->hold_core(true);
  std::vector<std::uint16_t> const sent{'p', 'o', 'p'};
  r.port("USART1").receive(sent);
  run_for(*r.f, frame_115200 + frame_115200 / 2);
  CHECK(usart_isr(*r.f, "USART1", "ORE") == 0);
  run_for(*r.f, 2 * frame_115200);
  CHECK(usart_isr(*r.f, "USART1", "ORE") == 1);
  CHECK(rdr_of(*r.f, "USART1") == 'p');
  CHECK(r.port("USART1").queued() == 0);
  r.f->target->hold_core(false);
  auto const step =
      r.f->run({.wall_budget = std::chrono::seconds{60}, .exact_instructions = icount{1}});
  CHECK(step.executed.value == 1);
  auto const handler = sym("usart_ll", "USART1_IRQHandler") & ~popcorn::address{1};
  auto const pc_reg  = r.f->target->regs().find("pc");
  REQUIRE(pc_reg.has_value());
  auto const pc = r.f->target->regs().read(*pc_reg);
  CHECK(pc >= handler);
  CHECK(pc < handler + 16);
}

TEST_CASE("a linked frame ending during a host frame leaves the IDLE to the host frame's end")
{
  member     b{"link_rx"};
  auto const start = 2 * ms_ps;
  REQUIRE(b.to(start) == stop_reason::time);
  auto const                       brr   = b.f->field("USART1", "BRR", "BRR");
  auto const                       frame = 20 * ps_per_second * brr / (2 * 160'000'000);
  auto const                       now   = b.f->target->virtual_clock().time().ps;
  std::vector<std::uint16_t> const one{0x99};
  b.port().receive(one);
  b.port().receive_at(
      {.data     = 0x42,
       .frame_ps = frame,
       .start    = vtime{now + frame / 2 - frame},
       .end      = vtime{now + frame / 2}},
      1);
  REQUIRE(b.to(start + 3 * frame + 5 * us_ps) == stop_reason::time);
  auto const seen = entries(b.f->log());
  auto const host = std::ranges::find_if(
      seen, [](entry const& one) { return one.kind == link_byte and one.data == 0x99; });
  auto const idle =
      std::ranges::find_if(seen, [](entry const& one) { return one.kind == link_idle; });
  REQUIRE(host != seen.end());
  REQUIRE(idle != seen.end());
  CHECK(idle->cycles - host->cycles + 100 >= frame * cycles_per_us / us_ps);
}

namespace
{
constexpr std::uint32_t link_error = 4;

auto bytes_of(std::vector<std::uint32_t> const& log) -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  for(auto const& one : entries(log))
  {
    if(one.kind == link_byte)
    {
      out.push_back(one.data);
    }
  }
  return out;
}

auto errors_of(std::vector<std::uint32_t> const& log) -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  for(auto const& one : entries(log))
  {
    if(one.kind == link_error)
    {
      out.push_back(one.data);
    }
  }
  return out;
}

auto scripted_bytes() -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  for(std::uint32_t index = 0; index < 64; ++index)
  {
    out.push_back(0x20u + index);
  }
  return out;
}

auto at_percent(int tenths_of_percent) -> std::uint32_t
{
  return static_cast<std::uint32_t>(460'800LL * (1000 + tenths_of_percent) / 1000);
}

void same_across_windows(
    std::string_view   script,
    std::uint32_t      rx_baud,
    link_result const& reference)
{
  constexpr auto latency = 20 * us_ps;
  for(auto const window : {latency, 7 * us_ps})
  {
    CAPTURE(window);
    CHECK(
        barriers(script, latency, window, 1'000'000'000, "link_rx_at", {}, rx_baud).log
        == reference.log);
  }
}
}

TEST_CASE("a receiver within 2 percent of the sender's baud reads every byte, no error")
{
  for(auto const tenths : {-20, 20})
  {
    CAPTURE(tenths);
    auto const reference = oracle("link_tx", 20 * us_ps, "link_rx_at", {}, at_percent(tenths));
    CHECK(bytes_of(reference.log) == scripted_bytes());
    CHECK(errors_of(reference.log).empty());
    same_across_windows("link_tx", at_percent(tenths), reference);
  }
}

TEST_CASE("a receiver 10 percent off samples the sender's waveform into the computed bytes")
{
  auto const slow = oracle("link_tx_pattern", 20 * us_ps, "link_rx_at", {}, at_percent(-100));
  auto const fast = oracle("link_tx_pattern", 20 * us_ps, "link_rx_at", {}, at_percent(100));
  std::vector<std::uint32_t> slow_bytes;
  std::vector<std::uint32_t> fast_bytes;
  std::vector<std::uint32_t> fast_errors;
  for(int pair = 0; pair < 8; ++pair)
  {
    slow_bytes.insert(slow_bytes.end(), {0xad, 0xf8});
    fast_bytes.insert(fast_bytes.end(), {0xb5, 0xf0});
    fast_errors.insert(fast_errors.end(), {3, 2});
  }
  slow_bytes.push_back(0xad);
  fast_bytes.push_back(0xb5);
  fast_errors.push_back(3);
  std::vector<std::uint32_t> slow_errors(15, 3);
  slow_errors.insert(slow_errors.end(), {2, 2});
  CHECK(bytes_of(slow.log) == slow_bytes);
  CHECK(errors_of(slow.log) == slow_errors);
  CHECK(bytes_of(fast.log) == fast_bytes);
  CHECK(errors_of(fast.log) == fast_errors);
  same_across_windows("link_tx_pattern", at_percent(-100), slow);
  same_across_windows("link_tx_pattern", at_percent(100), fast);
  CHECK(
      barriers(
          "link_tx_pattern", 20 * us_ps, us_ps, 1'000'000'000, "link_rx_at", {}, at_percent(-100))
          .log
      == slow.log);
}

TEST_CASE("a 115200 receiver on a 460800 sender reads the same garbage at any window")
{
  auto const reference = oracle("link_tx", 20 * us_ps, "link_rx_at", {}, 115'200);
  CHECK(bytes_of(reference.log) != scripted_bytes());
  CHECK_FALSE(errors_of(reference.log).empty());
  same_across_windows("link_tx", 115'200, reference);
}

TEST_CASE("a sender that drops to 115200 between bursts is sampled as a static mismatch")
{
  auto const reference = oracle("link_tx_switch", 20 * us_ps, "link_rx_at", {}, 460'800);
  auto const bytes     = bytes_of(reference.log);
  REQUIRE(bytes.size() >= 5);
  CHECK(
      std::vector<std::uint32_t>(bytes.begin(), bytes.begin() + 4)
      == std::vector<std::uint32_t>(4, 0x55));
  CHECK(bytes[4] != 0x55);
  CHECK_FALSE(errors_of(reference.log).empty());
  same_across_windows("link_tx_switch", 460'800, reference);
}

TEST_CASE("the receiver's error-free band is recorded each side, in 0.25 percent steps")
{
  auto const band = [](std::string_view script, std::vector<std::uint32_t> const& expected) {
    auto const clean = [&](int quarter_percent) {
      auto const baud   = static_cast<std::uint32_t>(460'800LL * (400 + quarter_percent) / 400);
      auto const result = oracle(script, 20 * us_ps, "link_rx_at", {}, baud);
      return bytes_of(result.log) == expected and errors_of(result.log).empty();
    };
    int slower = 0;
    while(clean(slower - 1))
    {
      --slower;
      REQUIRE(slower > -80);
    }
    int faster = 0;
    while(clean(faster + 1))
    {
      ++faster;
      REQUIRE(faster < 80);
    }
    return std::pair{slower * 25, faster * 25};
  };
  auto const script = band("link_tx", scripted_bytes());
  auto const fives  = band("link_tx_55", std::vector<std::uint32_t>(48, 0x55));
  MESSAGE("script error-free " << script.first << " to " << script.second << " hundredths");
  MESSAGE("0x55 error-free " << fives.first << " to " << fives.second << " hundredths");
  CHECK(script == std::pair{-400, 500});
  CHECK(fives == std::pair{-400, 500});
}

TEST_CASE("OVER8 and ONEBIT receivers sample 0x55 at their own offsets")
{
  auto const slow = at_percent(-100);
  auto const run  = [](std::string_view receiver, std::uint32_t baud) {
    return oracle("link_tx_55", 20 * us_ps, receiver, {}, baud);
  };
  auto const over8 = run("link_rx_over8", slow);
  CHECK(bytes_of(over8.log) == std::vector<std::uint32_t>(48, 0xad));
  std::vector<std::uint32_t> back_to_back(47, 3);
  back_to_back.push_back(2);
  CHECK(errors_of(over8.log) == back_to_back);

  auto const onebit = run("link_rx_onebit", slow);
  CHECK(bytes_of(onebit.log) == std::vector<std::uint32_t>(48, 0xad));
  std::vector<std::uint32_t> framing_only(47, 1);
  CHECK(errors_of(onebit.log) == framing_only);

  auto const near = run("link_rx_over8", at_percent(-40));
  CHECK(bytes_of(near.log) == std::vector<std::uint32_t>(48, 0x55));
  CHECK(errors_of(near.log) == std::vector<std::uint32_t>(47, 2));
  auto const near16 = run("link_rx_at", at_percent(-40));
  CHECK(errors_of(near16.log).empty());
}

namespace
{
constexpr std::uint32_t cr1_re     = 1u << 2;
constexpr std::uint32_t cr1_te     = 1u << 3;
constexpr std::uint32_t cr1_peie   = 1u << 8;
constexpr std::uint32_t cr1_ps     = 1u << 9;
constexpr std::uint32_t cr1_pce    = 1u << 10;
constexpr std::uint32_t cr1_m0     = 1u << 12;
constexpr std::uint32_t cr1_m1     = 1u << 28;
constexpr std::uint32_t cr1_fifoen = 1u << 29;
constexpr std::uint32_t isr_pe     = 1u << 0;
constexpr std::uint32_t isr_rxfne  = 1u << 5;
constexpr std::uint32_t isr_idle   = 1u << 4;
constexpr std::uint32_t icr_pecf   = 1u << 0;
constexpr std::uint32_t rqr_rxfrq  = 1u << 3;
constexpr std::uint32_t isr_fe     = 1u << 1;
constexpr std::uint32_t isr_ne     = 1u << 2;
constexpr std::uint32_t isr_ore    = 1u << 3;
constexpr std::uint32_t isr_errors = isr_pe | isr_fe | isr_ne;
constexpr std::uint32_t icr_errors = 0b111u;
constexpr std::uint32_t nvic_ispr1 = 0xe000'e204u;
constexpr std::uint32_t nvic_icpr1 = 0xe000'e284u;
constexpr std::uint32_t usart1_irq = 1u << (61 - 32);

struct line_config
{
  std::uint32_t       bits{8};
  periph::line_parity parity{};
};

constexpr std::array<line_config, 9> line_configs{
    {
     {.bits = 9, .parity = periph::line_parity::even},
     {.bits = 9, .parity = periph::line_parity::odd},
     {.bits = 8, .parity = periph::line_parity::even},
     {.bits = 8, .parity = periph::line_parity::odd},
     {.bits = 7, .parity = periph::line_parity::even},
     {.bits = 7, .parity = periph::line_parity::odd},
     {.bits = 9, .parity = periph::line_parity::none},
     {.bits = 8, .parity = periph::line_parity::none},
     {.bits = 7, .parity = periph::line_parity::none},
     }
};

constexpr std::array<std::uint32_t, 4> parity_values{0x00, 0x01, 0x7f, 0xff};

auto cr1_of(line_config config) -> std::uint32_t
{
  std::uint32_t out = ue | cr1_re | cr1_te;
  out |= config.bits == 9 ? cr1_m0 : (config.bits == 7 ? cr1_m1 : 0u);
  if(config.parity != periph::line_parity::none)
  {
    out |= cr1_pce | (config.parity == periph::line_parity::odd ? cr1_ps : 0u);
  }
  return out;
}

auto ones_of(std::uint32_t word) -> std::uint32_t
{
  std::uint32_t ones = 0;
  for(; word != 0; word >>= 1)
  {
    ones += word & 1u;
  }
  return ones;
}

auto data_bits(line_config config) -> std::uint32_t
{
  return config.parity == periph::line_parity::none ? config.bits : config.bits - 1;
}

auto expected_word(std::uint32_t value, line_config config) -> std::uint32_t
{
  auto const data = value & ((1u << data_bits(config)) - 1u);
  if(config.parity == periph::line_parity::none)
  {
    return data;
  }
  auto const odd = config.parity == periph::line_parity::odd ? 1u : 0u;
  return data | (((ones_of(data) % 2) ^ odd) << (config.bits - 1));
}

struct parity_rig
{
  locked_rig               t;
  std::shared_ptr<mailbox> box = std::make_shared<mailbox>();

  explicit parity_rig(line_config config, std::uint32_t brr = 35, std::uint32_t extra = 0)
  {
    t.r.port("USART1").attach(box);
    configure(config, brr, extra);
  }

  void configure(line_config config, std::uint32_t brr = 35, std::uint32_t extra = 0) const
  {
    t.cpu("USART1", "CR1_enabled", 0);
    t.cpu("USART1", "BRR", brr);
    t.cpu("USART1", "CR1_enabled", cr1_of(config) | extra);
  }

  [[nodiscard]] auto now() const -> std::uint64_t
  {
    return t.r.f->target->virtual_clock().time().ps;
  }

  void advance(std::uint64_t ps) const
  {
    auto const until = now() + ps;
    for(;;)
    {
      auto const result = t.r.f->run(
          {.max_instructions = icount{1'000'000'000},
           .wall_budget      = std::chrono::seconds{60},
           .until_time       = vtime{until}});
      if(result.stopped)
      {
        REQUIRE(result.stopped->reason == stop_reason::time);
        return;
      }
    }
  }

  void send(std::uint32_t value) const
  {
    t.cpu("USART1", "TDR", value);
    advance(200 * us_ps);
  }

  void host(std::uint16_t value) const
  {
    std::vector<std::uint16_t> const one{value};
    t.r.port("USART1").receive(one);
    advance(200 * us_ps);
  }

  void linked(periph::line_frame frame) const
  {
    auto const start = now() + 10 * us_ps;
    frame.end        = vtime{start + (frame.end.ps - frame.start.ps)};
    frame.start      = vtime{start};
    t.r.port("USART1").receive_at(frame, 1);
    advance(300 * us_ps);
  }

  [[nodiscard]] auto isr() const -> std::uint32_t
  {
    return t.read("USART1", "ISR_enabled");
  }

  [[nodiscard]] auto rdr() const -> std::uint32_t
  {
    return t.read("USART1", "RDR");
  }

  [[nodiscard]] auto pop() const -> std::uint32_t
  {
    auto* const probe = t.r.f->model_of<bus_probe>("DAC1");
    REQUIRE(probe != nullptr);
    auto const word = probe->context.services.read(
        address_of(*t.r.f, "USART1", "RDR"), 4, popcorn::initiator::cpu);
    REQUIRE(word.has_value());
    return static_cast<std::uint32_t>(*word);
  }

  void tagged(std::span<periph::host_frame const> frames) const
  {
    t.r.port("USART1").receive_frames(frames);
  }

  [[nodiscard]] auto pending() const -> bool
  {
    auto const word = t.r.f->target->mem().read(nvic_ispr1, 4);
    REQUIRE(word.has_value());
    return (*word & usart1_irq) != 0;
  }

  void unpend() const
  {
    REQUIRE(t.r.f->target->mem().write(nvic_icpr1, 4, usart1_irq).has_value());
  }

  void clear_rx() const
  {
    t.cpu("USART1", "ICR", icr_pecf);
    t.cpu("USART1", "RQR", rqr_rxfrq);
  }
};

struct received
{
  std::uint32_t word{};
  bool          pe{};

  friend auto operator==(received const&, received const&) -> bool = default;
};

auto across(
    line_config                    sender,
    line_config                    receiver,
    std::span<std::uint32_t const> values,
    std::uint32_t                  receiver_brr = 35) -> std::vector<received>
{
  parity_rig a{sender};
  parity_rig b{receiver, receiver_brr};
  for(auto const value : values)
  {
    a.send(value);
  }
  REQUIRE(a.box->posts.size() == values.size());
  std::vector<received> out;
  for(auto const& post : a.box->posts)
  {
    b.linked(post.frame);
    CHECK((b.isr() & isr_rxfne) != 0);
    out.push_back({.word = b.rdr(), .pe = (b.isr() & isr_pe) != 0});
    b.clear_rx();
  }
  return out;
}
}

TEST_CASE("TX frames carry the parity bit in their word and the endpoint gets the data bits")
{
  parity_rig p{line_configs[0]};
  for(auto const config : line_configs)
  {
    CAPTURE(config.bits);
    CAPTURE(config.parity);
    p.configure(config);
    p.box->posts.clear();
    p.box->sent.clear();
    for(auto const value : parity_values)
    {
      p.send(value);
    }
    REQUIRE(p.box->posts.size() == parity_values.size());
    REQUIRE(p.box->sent.size() == parity_values.size());
    for(std::size_t index = 0; index < parity_values.size(); ++index)
    {
      CAPTURE(parity_values[index]);
      auto const word = expected_word(parity_values[index], config);
      CHECK(p.box->posts[index].frame.data == word);
      CHECK(p.box->posts[index].frame.parity == config.parity);
      CHECK(p.box->posts[index].frame.word_bits == config.bits);
      CHECK(p.box->sent[index].data == (word & ((1u << data_bits(config)) - 1u)));
      if(config.parity != periph::line_parity::none)
      {
        CHECK(ones_of(word) % 2 == (config.parity == periph::line_parity::odd ? 1u : 0u));
      }
    }
  }
}

TEST_CASE("PCE 0 sends the TDR word unchanged in the M bits")
{
  parity_rig p{
      {.bits = 9, .parity = periph::line_parity::none}
  };
  for(auto const value : {0x000u, 0x0ffu, 0x100u, 0x1ffu, 0x2a5u})
  {
    p.send(value);
  }
  std::vector<std::uint32_t> words;
  std::vector<std::uint32_t> sent;
  for(std::size_t index = 0; index < p.box->posts.size(); ++index)
  {
    words.push_back(p.box->posts[index].frame.data);
    sent.push_back(p.box->sent[index].data);
  }
  CHECK(words == std::vector<std::uint32_t>{0x000, 0x0ff, 0x100, 0x1ff, 0x0a5});
  CHECK(sent == words);
}

TEST_CASE("an 8E1 frame takes the time of a 9N1 frame and 11 bit times")
{
  auto const frame_of = [](line_config config) {
    parity_rig p{config};
    p.send(0x55);
    p.send(0x56);
    REQUIRE(p.box->posts.size() == 2);
    REQUIRE(p.box->sent.size() == 2);
    auto const& frame = p.box->posts[0].frame;
    CHECK(frame.end.ps - frame.start.ps == frame.frame_ps);
    CHECK(p.box->sent[0].at == frame.end);
    return frame.frame_ps;
  };
  auto const even = frame_of({.bits = 9, .parity = periph::line_parity::even});
  auto const odd  = frame_of({.bits = 9, .parity = periph::line_parity::odd});
  auto const nine = frame_of({.bits = 9, .parity = periph::line_parity::none});
  auto const n81  = frame_of({.bits = 8, .parity = periph::line_parity::none});
  CHECK(even == nine);
  CHECK(odd == nine);
  CHECK(even * 10 + 10 >= n81 * 11);
  CHECK(even * 10 <= n81 * 11 + 10);
}

TEST_CASE("host frames reach RDR with the receiver's parity bit and never set PE")
{
  parity_rig p{line_configs[0]};
  for(auto const config : line_configs)
  {
    if(config.parity == periph::line_parity::none)
    {
      continue;
    }
    CAPTURE(config.bits);
    CAPTURE(config.parity);
    p.configure(config);
    for(auto const value : {0x00u, 0x01u, 0x7fu, 0xffu, 0xc1u})
    {
      CAPTURE(value);
      p.host(static_cast<std::uint16_t>(value));
      CHECK((p.isr() & isr_rxfne) != 0);
      CHECK((p.isr() & isr_pe) == 0);
      CHECK(p.rdr() == expected_word(value, config));
      p.clear_rx();
    }
  }
  p.configure({.bits = 8, .parity = periph::line_parity::none});
  p.host(0xc1);
  CHECK(p.rdr() == 0xc1);
}

TEST_CASE("a host byte is masked to the M-bit word without a parity")
{
  parity_rig p{
      {.bits = 7, .parity = periph::line_parity::none}
  };
  p.host(0xff);
  CHECK(p.rdr() == 0x7f);
  p.clear_rx();
  p.configure({.bits = 8, .parity = periph::line_parity::none});
  p.host(0xc1);
  CHECK(p.rdr() == 0xc1);
  p.clear_rx();
  p.configure({.bits = 9, .parity = periph::line_parity::none});
  p.host(0x1ff);
  CHECK(p.rdr() == 0x1ff);
}

TEST_CASE(
    "a linked frame of the receiver's parity sets no PE and one of the other parity always does")
{
  for(auto const bits : {9u, 8u, 7u})
  {
    CAPTURE(bits);
    line_config const     even{.bits = bits, .parity = periph::line_parity::even};
    line_config const     odd{.bits = bits, .parity = periph::line_parity::odd};
    std::vector<received> same;
    std::vector<received> crossed;
    for(auto const value : parity_values)
    {
      same.push_back({.word = expected_word(value, even), .pe = false});
      crossed.push_back({.word = expected_word(value, odd), .pe = true});
    }
    CHECK(across(even, even, parity_values) == same);
    CHECK(across(odd, even, parity_values) == crossed);
  }
}

TEST_CASE("a 9N1 sender on an 8E1 receiver sets PE on words with an odd count of ones")
{
  std::array<std::uint32_t, 6> const words{0x000, 0x001, 0x003, 0x100, 0x1ff, 0x0fe};
  std::vector<received>              expected;
  for(auto const word : words)
  {
    expected.push_back({.word = word, .pe = ones_of(word) % 2 == 1});
  }
  CHECK(
      across(
          {.bits = 9, .parity = periph::line_parity::none},
          {.bits = 9, .parity = periph::line_parity::even}, words)
      == expected);
}

TEST_CASE("a sampled linked frame is checked as sampled: same parity clean and the other one PE")
{
  line_config const     even{.bits = 9, .parity = periph::line_parity::even};
  line_config const     odd{.bits = 9, .parity = periph::line_parity::odd};
  std::vector<received> same;
  std::vector<received> crossed;
  for(auto const value : parity_values)
  {
    same.push_back({.word = expected_word(value, even), .pe = false});
    crossed.push_back({.word = expected_word(value, odd), .pe = true});
  }
  CHECK(across(even, even, parity_values, 36) == same);
  CHECK(across(odd, even, parity_values, 36) == crossed);
}

TEST_CASE(
    "a BRR write inside a transmitted frame: the model ends the frame at the old rate, the chip "
    "sends the bits left at the new rate, measured on an STM32L476")
{
  parity_rig p{{}};
  p.t.cpu("USART1", "TDR", 0x41);
  p.advance(40 * us_ps);
  p.t.cpu("USART1", "BRR", 70);
  p.advance(300 * us_ps);
  p.t.cpu("USART1", "TDR", 0x42);
  p.advance(300 * us_ps);
  REQUIRE(p.box->posts.size() == 2);
  CHECK(p.box->posts[0].frame.frame_ps == 87'500'000);
  CHECK(p.box->posts[0].frame.end.ps - p.box->posts[0].frame.start.ps == 87'500'000);
  CHECK(p.box->posts[1].frame.frame_ps == 175'000'000);
  CHECK(p.box->posts[1].frame.end.ps - p.box->posts[1].frame.start.ps == 175'000'000);
}

TEST_CASE(
    "a BRR write inside a received host frame: the model finishes the frame at the old rate, the "
    "chip samples the rest at the new rate, measured on an STM32L476")
{
  parity_rig                       p{{}};
  std::vector<std::uint16_t> const one{0x5A};
  p.t.r.port("USART1").receive(one);
  p.advance(40 * us_ps);
  p.t.cpu("USART1", "BRR", 70);
  p.advance(45 * us_ps);
  CHECK((p.isr() & isr_rxfne) == 0);
  p.advance(10 * us_ps);
  CHECK((p.isr() & isr_rxfne) != 0);
  CHECK((p.isr() & isr_errors) == 0);
  CHECK(p.rdr() == 0x5A);
  p.t.cpu("USART1", "RQR", rqr_rxfrq);
  p.t.r.port("USART1").receive(one);
  p.advance(150 * us_ps);
  CHECK((p.isr() & isr_rxfne) == 0);
  p.advance(30 * us_ps);
  CHECK((p.isr() & isr_rxfne) != 0);
  CHECK(p.rdr() == 0x5A);
}

TEST_CASE(
    "a BRR write inside a host frame with its own line format: the model samples it at the rate "
    "the frame started with, the chip at the new rate, measured on an STM32L476")
{
  parity_rig                              p{{}, 40};
  std::array<periph::host_frame, 1> const one{{{.data = 0x5A, .line = {.baud = 100'001}}}};
  p.tagged(one);
  p.advance(40 * us_ps);
  p.t.cpu("USART1", "BRR", 80);
  p.advance(300 * us_ps);
  CHECK((p.isr() & isr_rxfne) != 0);
  CHECK((p.isr() & isr_errors) == 0);
  CHECK(p.rdr() == 0x5A);
}

TEST_CASE(
    "a BRR write inside a frame received from another machine samples it at the new rate at its "
    "end, a noisy wrong byte, the chip samples the rest of the frame at the new rate")
{
  parity_rig a{{}};
  a.send(0x5A);
  REQUIRE(a.box->posts.size() == 1);
  parity_rig b{{}};
  auto       frame = a.box->posts[0].frame;
  auto const start = b.now() + 10 * us_ps;
  frame.end        = vtime{start + (frame.end.ps - frame.start.ps)};
  frame.start      = vtime{start};
  b.t.r.port("USART1").receive_at(frame, 1);
  b.advance(40 * us_ps);
  b.t.cpu("USART1", "BRR", 70);
  b.advance(300 * us_ps);
  CHECK((b.isr() & isr_rxfne) != 0);
  CHECK((b.isr() & isr_ne) != 0);
  CHECK(b.rdr() == 0xFE);
}

TEST_CASE(
    "a BRR write inside a transmitted break gives the stop time after it at the rate current when "
    "the break ends, inferred on the U5 and H5")
{
  for(auto const change : {false, true})
  {
    CAPTURE(change);
    parity_rig p{{}};
    p.t.cpu("USART1", "RQR", 1u << 1);
    p.t.cpu("USART1", "TDR", 0x42);
    p.advance(40 * us_ps);
    if(change)
    {
      p.t.cpu("USART1", "BRR", 70);
    }
    p.advance(2000 * us_ps);
    REQUIRE(p.box->posts.size() == 2);
    auto const& brk  = p.box->posts[0].frame;
    auto const& data = p.box->posts[1].frame;
    CHECK(brk.kind == periph::frame_kind::brk);
    CHECK(brk.frame_ps == 87'500'000);
    CHECK(data.frame_ps == (change ? 175'000'000 : 87'500'000));
    CHECK(data.start.ps - brk.end.ps == 4 * data.frame_ps / 20);
  }
}

TEST_CASE(
    "a BRR write inside a host frame puts the IDLE one frame at the new rate after its end, "
    "inferred on the U5 and H5")
{
  parity_rig                       p{{}};
  std::vector<std::uint16_t> const one{0x5A};
  p.t.r.port("USART1").receive(one);
  p.advance(40 * us_ps);
  p.t.cpu("USART1", "BRR", 70);
  p.advance(160 * us_ps);
  CHECK((p.isr() & isr_rxfne) != 0);
  CHECK((p.isr() & isr_idle) == 0);
  p.advance(70 * us_ps);
  CHECK((p.isr() & isr_idle) != 0);
}

TEST_CASE("PE raises USART1_IRQn with PEIE only and PECF clears it")
{
  line_config const even{.bits = 9, .parity = periph::line_parity::even};
  parity_rig        a{
      {.bits = 9, .parity = periph::line_parity::odd}
  };
  parity_rig b{even};
  a.send(0x41);
  REQUIRE(a.box->posts.size() == 1);
  b.linked(a.box->posts[0].frame);
  REQUIRE((b.isr() & isr_pe) != 0);
  b.t.cpu("USART1", "RQR", rqr_rxfrq);
  b.unpend();
  CHECK_FALSE(b.pending());
  b.t.cpu("USART1", "CR3", 1u);
  CHECK((b.isr() & isr_pe) != 0);
  CHECK_FALSE(b.pending());
  b.t.cpu("USART1", "CR1_enabled", cr1_of(even) | cr1_peie);
  CHECK(b.pending());
  b.t.cpu("USART1", "ICR", icr_pecf);
  CHECK((b.isr() & isr_pe) == 0);
  b.unpend();
  CHECK_FALSE(b.pending());
}

TEST_CASE("PCE under strict peripherals runs without a model_error or a warning")
{
  locked_rig t{true};
  t.cpu("USART1", "CR1_enabled", cr1_pce | cr1_m0);
  t.cpu("USART1", "CR1_enabled", ue | cr1_pce | cr1_m0 | cr1_te);
  REQUIRE(t.r.f->run_to_stop({.budget_left = icount{10}}).reason != stop_reason::user);
  CHECK(t.logged.empty());
}

TEST_CASE("a snapshot between host frames under 7E1 restores to the same RDR words")
{
  parity_rig p{
      {.bits = 8, .parity = periph::line_parity::even},
      35, cr1_fifoen
  };
  std::vector<std::uint16_t> const bytes{0x41, 0xc3, 0x7f, 0x80, 0x55};
  p.t.r.port("USART1").receive(bytes);
  p.advance(150 * us_ps);
  auto const saved = p.t.r.f->target->snapshot();
  auto const drain = [&] {
    p.advance(800 * us_ps);
    std::vector<std::uint32_t> words;
    auto* const                probe = p.t.r.f->model_of<bus_probe>("DAC1");
    REQUIRE(probe != nullptr);
    while((p.isr() & isr_rxfne) != 0)
    {
      auto const word = probe->context.services.read(
          address_of(*p.t.r.f, "USART1", "RDR"), 4, popcorn::initiator::cpu);
      REQUIRE(word.has_value());
      words.push_back(static_cast<std::uint32_t>(*word));
    }
    CHECK((p.isr() & isr_pe) == 0);
    return words;
  };
  auto const first = drain();
  CHECK(first == std::vector<std::uint32_t>{0x41, 0xc3, 0xff, 0x00, 0x55});
  p.t.r.f->target->restore(saved);
  CHECK(drain() == first);
}

namespace
{
using periph::frame_kind;
using periph::host_frame;
using periph::uart_error;

struct rx_view
{
  std::uint32_t word{};
  std::uint32_t errors{};

  friend auto operator==(rx_view const&, rx_view const&) -> bool = default;
};

auto drain_rx(parity_rig const& p) -> std::vector<rx_view>
{
  std::vector<rx_view> out;
  while((p.isr() & isr_rxfne) != 0)
  {
    out.push_back({.word = p.rdr(), .errors = p.isr() & isr_errors});
    p.t.cpu("USART1", "ICR", icr_errors);
    std::ignore = p.pop();
  }
  return out;
}
}

TEST_CASE("in FIFO mode a tagged host frame's flag rises when it reaches RDR, not at arrival")
{
  struct tagged_case
  {
    uart_error    error{};
    line_config   config{};
    std::uint32_t flag{};
  };
  line_config const even{.bits = 9, .parity = periph::line_parity::even};
  for(auto const [error, config, flag] : std::array<tagged_case, 3>{
          {{uart_error::framing, {}, isr_fe},
           {uart_error::noise, {}, isr_ne},
           {uart_error::parity, even, isr_pe}}
  })
  {
    CAPTURE(error);
    parity_rig                      p{config, 35, cr1_fifoen};
    std::array<host_frame, 3> const frames{
        {{.data = 'a'}, {.data = 'b', .error = error}, {.data = 'c'}}
    };
    p.tagged(frames);
    p.advance(400 * us_ps);
    CHECK(p.rdr() == expected_word('a', config));
    CHECK((p.isr() & isr_errors) == 0);
    CHECK(p.pop() == expected_word('a', config));
    auto const word_b = error == uart_error::parity ? expected_word('b', config) ^ 0x100u
                                                    : expected_word('b', config);
    CHECK(p.rdr() == word_b);
    CHECK((p.isr() & isr_errors) == flag);
    CHECK(p.pop() == word_b);
    CHECK(p.rdr() == expected_word('c', config));
    CHECK((p.isr() & isr_errors) == flag);
  }
}

TEST_CASE("without FIFO a tagged host frame sets its flag with its data, an overrun drops it")
{
  parity_rig                      p{{}};
  std::array<host_frame, 1> const one{{{.data = 'b', .error = uart_error::framing}}};
  p.tagged(one);
  p.advance(200 * us_ps);
  CHECK(p.rdr() == 'b');
  CHECK((p.isr() & isr_errors) == isr_fe);
  p.t.cpu("USART1", "ICR", icr_errors);
  std::ignore = p.pop();
  std::array<host_frame, 2> const two{
      {{.data = 'a'}, {.data = 'c', .error = uart_error::noise}}
  };
  p.tagged(two);
  p.advance(300 * us_ps);
  CHECK(p.rdr() == 'a');
  CHECK((p.isr() & isr_ore) != 0);
  CHECK((p.isr() & isr_errors) == 0);
}

TEST_CASE("a parity tag without PCE delivers the byte untouched, logs once and sets no PE")
{
  parity_rig                      p{{}, 35, cr1_fifoen};
  std::array<host_frame, 2> const frames{
      {{.data = 0xc1, .error = uart_error::parity}, {.data = 0x41, .error = uart_error::parity}}
  };
  p.tagged(frames);
  p.advance(300 * us_ps);
  CHECK(
      drain_rx(p)
      == std::vector<rx_view>{
          {.word = 0xc1, .errors = 0},
          {.word = 0x41, .errors = 0}
  });
  REQUIRE(p.t.logged.size() == 1);
  CHECK(p.t.logged[0].kind == core::log_kind::model_warning);
  CHECK(p.t.logged[0].reg == "CR1");
}

TEST_CASE("a host break reads as 0 with FE and holds the line a frame and 2 bits before the next")
{
  parity_rig                      p{{}, 35, cr1_fifoen};
  auto const                      frame = frame_of(*p.t.r.f, "USART1", 4'000'000, false);
  auto const                      start = p.now();
  constexpr std::uint64_t         slack = 2 * us_ps;
  std::array<host_frame, 2> const frames{
      {{.kind = frame_kind::brk}, {.data = 'x'}}
  };
  p.tagged(frames);
  CHECK(p.t.r.port("USART1").queued() == 2);
  p.advance(start + frame + slack - p.now());
  CHECK((p.isr() & isr_rxfne) != 0);
  CHECK(p.rdr() == 0);
  CHECK((p.isr() & isr_errors) == isr_fe);
  std::ignore = p.pop();
  p.advance(start + 2 * frame + frame / 5 - slack - p.now());
  CHECK((p.isr() & isr_rxfne) == 0);
  p.advance(2 * slack);
  CHECK((p.isr() & isr_rxfne) != 0);
  CHECK(p.rdr() == 'x');
}

TEST_CASE("a lone host break holds the line 2 bits for a byte queued after it was delivered")
{
  parity_rig                      p{{}, 35, cr1_fifoen};
  auto const                      frame = frame_of(*p.t.r.f, "USART1", 4'000'000, false);
  auto const                      start = p.now();
  constexpr std::uint64_t         slack = 2 * us_ps;
  std::array<host_frame, 1> const brk{{{.kind = frame_kind::brk}}};
  p.tagged(brk);
  p.advance(start + frame + slack - p.now());
  CHECK((p.isr() & isr_rxfne) != 0);
  std::ignore = p.pop();
  p.advance(start + frame + frame / 10 - p.now());
  std::array<host_frame, 1> const x{{{.data = 'x'}}};
  p.tagged(x);
  p.advance(start + frame + frame / 5 + frame - slack - p.now());
  CHECK((p.isr() & isr_rxfne) == 0);
  p.advance(2 * slack);
  CHECK((p.isr() & isr_rxfne) != 0);
  CHECK(p.rdr() == 'x');
}

TEST_CASE("IDLE after a lone host break rises one frame after the break ends")
{
  parity_rig                      p{{}, 35, cr1_fifoen};
  auto const                      frame = frame_of(*p.t.r.f, "USART1", 4'000'000, false);
  auto const                      start = p.now();
  constexpr std::uint64_t         slack = 2 * us_ps;
  std::array<host_frame, 1> const brk{{{.kind = frame_kind::brk}}};
  p.tagged(brk);
  p.advance(start + 2 * frame - slack - p.now());
  CHECK((p.isr() & isr_idle) == 0);
  p.advance(2 * slack);
  CHECK((p.isr() & isr_idle) != 0);
}

TEST_CASE("in FIFO mode a linked frame sampled with NE behind a good byte raises NE at RDR")
{
  parity_rig good{{}};
  parity_rig noisy{{}, 39};
  good.send(0x41);
  noisy.send(0x55);
  REQUIRE(good.box->posts.size() == 1);
  REQUIRE(noisy.box->posts.size() == 1);

  parity_rig alone{{}};
  alone.linked(noisy.box->posts[0].frame);
  REQUIRE((alone.isr() & isr_ne) != 0);
  auto const sampled = alone.rdr();

  parity_rig b{{}, 35, cr1_fifoen};
  b.linked(good.box->posts[0].frame);
  b.linked(noisy.box->posts[0].frame);
  CHECK(b.rdr() == 0x41);
  CHECK((b.isr() & isr_ne) == 0);
  std::ignore = b.pop();
  CHECK(b.rdr() == sampled);
  CHECK((b.isr() & isr_ne) != 0);
}

TEST_CASE("tagged host frames still queued survive a snapshot and 1000 restores with their tags")
{
  line_config const               even{.bits = 9, .parity = periph::line_parity::even};
  parity_rig                      p{even, 35, cr1_fifoen};
  std::array<host_frame, 5> const frames{
      {{.data = 'a'},
       {.data = 'b', .error = uart_error::framing},
       {.kind = frame_kind::brk},
       {.data = 'c', .error = uart_error::noise},
       {.data = 'd', .error = uart_error::parity}}
  };
  p.tagged(frames);
  p.advance(20 * us_ps);
  auto& port = p.t.r.port("USART1");
  REQUIRE(port.queued() == 5);
  auto const saved = p.t.r.f->target->snapshot();
  auto const run   = [&] {
    p.advance(800 * us_ps);
    return drain_rx(p);
  };
  auto const first = run();
  CHECK(
      first
      == std::vector<rx_view>{
          {.word = expected_word('a', even), .errors = 0},
          {.word = expected_word('b', even), .errors = isr_fe},
          {.word = 0, .errors = isr_fe},
          {.word = expected_word('c', even), .errors = isr_ne},
          {.word = expected_word('d', even) ^ 0x100u, .errors = isr_pe}
  });
  for(int index = 0; index < 1000; ++index)
  {
    p.t.r.f->target->restore(saved);
    REQUIRE(port.queued() == 5);
  }
  CHECK(run() == first);

  p.t.r.f->target->restore(saved);
  p.advance(310 * us_ps);
  REQUIRE(port.queued() == 2);
  CHECK((p.isr() & isr_errors) == 0);
  auto const midway = p.t.r.f->target->snapshot();
  CHECK(run() == first);
  for(int index = 0; index < 100; ++index)
  {
    p.t.r.f->target->restore(midway);
    REQUIRE(port.queued() == 2);
  }
  CHECK(run() == first);
}

TEST_CASE("SBKRQ sends a break after the frame in flight, SBKF set until its low part ends")
{
  member a{"break_tx"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  auto const& posts = a.box->posts;
  REQUIRE(posts.size() == 3);
  CHECK(posts[0].frame.data == 'a');
  CHECK(posts[1].frame.kind == periph::frame_kind::brk);
  CHECK(posts[2].frame.data == 'b');
  auto const frame = posts[1].frame.frame_ps;
  CHECK(posts[1].frame.start == posts[0].frame.end);
  CHECK(posts[2].frame.start.ps == posts[1].frame.end.ps + 4 * frame / 20);
  REQUIRE(a.box->sent.size() == 3);
  CHECK_FALSE(a.box->sent[0].brk);
  CHECK(a.box->sent[1].brk);
  CHECK(a.box->sent[1].data == 0);
  CHECK_FALSE(a.box->sent[2].brk);
  REQUIRE(a.box->endings.size() == 3);
  for(std::size_t n = 0; n < 3; ++n)
  {
    CHECK(a.box->endings[n].kind == posts[n].frame.kind);
    CHECK(a.box->endings[n].start == posts[n].frame.start);
    CHECK(a.box->endings[n].end == posts[n].frame.end);
  }
  CHECK(a.box->endings[1].kind == periph::frame_kind::brk);

  member again{"break_tx"};
  REQUIRE(again.to(posts[1].frame.start.ps - a.origin + frame / 2) == stop_reason::time);
  CHECK(again.f->field("USART1", "ISR_enabled", "SBKF") == 1);
  REQUIRE(again.to(posts[1].frame.end.ps - a.origin + 1) == stop_reason::time);
  CHECK(again.f->field("USART1", "ISR_enabled", "SBKF") == 0);

  auto const received = oracle("break_tx", 20 * us_ps, "link_rx_at", {}, 115'200);
  CHECK(bytes_of(received.log) == std::vector<std::uint32_t>{'a', 0, 'b'});
  CHECK(errors_of(received.log) == std::vector<std::uint32_t>{1});
  same_across_windows("break_tx", 115'200, received);
}

TEST_CASE(
    "a break and a frame after gaps shorter than a frame cancel the IDLE pending at any window")
{
  auto const received = oracle("break_gap", 20 * us_ps, "link_rx_at", {}, 115'200);
  CHECK(bytes_of(received.log) == std::vector<std::uint32_t>{'a', 0, 'b'});
  CHECK(errors_of(received.log) == std::vector<std::uint32_t>{1});
  CHECK(count_of(received.log, link_idle) == 1);
  same_across_windows("break_gap", 115'200, received);
}

TEST_CASE("a break requested with the TX FIFO full goes ahead of the queued data")
{
  member a{"break_fifo"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  std::vector<std::uint32_t> order;
  for(auto const& post : a.box->posts)
  {
    order.push_back(post.frame.kind == periph::frame_kind::brk ? 0xbbu : post.frame.data);
  }
  CHECK(order == std::vector<std::uint32_t>{'0', 0xbb, '1', '2', '3', '4', '5', '6', '7'});
}

TEST_CASE("512 bytes back to back then a gap give exactly one IDLE at any window")
{
  constexpr auto latency   = 20 * us_ps;
  auto const     reference = oracle("link_tx_long", latency, "link_rx_quiet");
  auto const     seen      = entries(reference.log);
  REQUIRE(seen.size() == 1);
  CHECK(seen[0].kind == link_idle);
  CHECK(seen[0].data == 512);
  member a{"link_tx_long"};
  member b{"link_rx_quiet"};
  REQUIRE(
      a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason == stop_reason::user);
  for(auto const& post : a.box->posts)
  {
    deliver(post, a, b, latency);
  }
  REQUIRE(b.to(horizon_of(a.box->posts, a, latency)) == stop_reason::time);
  REQUIRE(entries(b.f->log()).size() == 1);
  auto const brr     = b.f->field("USART1", "BRR", "BRR");
  auto const f_rx    = 20 * ps_per_second * brr / (2 * 160'000'000);
  auto const idle_at = shifted(a.box->posts.back().frame.end, a, b, latency).ps + f_rx;
  auto const now     = b.f->target->virtual_clock().time().ps;
  auto const cyccnt  = b.f->target->mem().read(0xe000'1004, 4);
  REQUIRE(cyccnt.has_value());
  auto const idle_cycle = static_cast<std::uint32_t>(*cyccnt - (now - idle_at) / 6'250);
  auto const stamp      = entries(b.f->log())[0].cycles;
  CAPTURE(idle_cycle);
  CHECK(stamp + 1 >= idle_cycle);
  CHECK(stamp < idle_cycle + 200);
  for(auto const window : {latency, latency / 3})
  {
    CAPTURE(window);
    CHECK(
        barriers("link_tx_long", latency, window, 1'000'000'000, "link_rx_quiet").log
        == reference.log);
  }
}

namespace
{
constexpr std::uint32_t ring_half     = 0x48;
constexpr std::uint32_t ring_complete = 0x54;
constexpr std::uint32_t ring_idle     = 0x49;

auto expected_ring_log() -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  std::uint32_t              received = 0;
  while(received < 200)
  {
    for(int index = 0; index < 37 and received < 200; ++index)
    {
      ++received;
      if(received % 64 == 32)
      {
        out.push_back(ring_half << 24 | 32);
      }
      if(received % 64 == 0)
      {
        out.push_back(ring_complete << 24 | 0);
      }
    }
    out.push_back(ring_idle << 24 | received % 64);
  }
  return out;
}

auto big_ring(stm32_fixture const& f) -> std::vector<std::uint32_t>
{
  auto const                 ring = sym("usart_ll", "big_ring");
  std::vector<std::uint32_t> out;
  for(std::uint32_t index = 0; index < 64; ++index)
  {
    auto const byte = f.target->mem().read(ring + index, 1);
    REQUIRE(byte.has_value());
    out.push_back(static_cast<std::uint32_t>(*byte));
  }
  return out;
}

auto expected_big_ring() -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out(64);
  for(std::uint32_t index = 0; index < 200; ++index)
  {
    out[index % 64] = index & 0xffu;
  }
  return out;
}
}

TEST_CASE("an RX DMA ring takes bursts with IDLE, HT and TC in order, BNDT as received")
{
  rig r{"dma_ring"};
  REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
  std::uint16_t next = 0;
  for(int sent = 0; sent < 200;)
  {
    std::vector<std::uint16_t> burst;
    for(int index = 0; index < 37 and sent < 200; ++index, ++sent)
    {
      burst.push_back(next++);
    }
    r.port("USART2").receive(burst);
    run_for(*r.f, (burst.size() + 3) * frame_115200);
  }
  CHECK(r.f->log() == expected_ring_log());
  CHECK(big_ring(*r.f) == expected_big_ring());
}

TEST_CASE("BNDT read at seeded instants is the same at two slicings")
{
  auto const polls = [](std::uint64_t slice) {
    rig r{"dma_ring"};
    REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
    std::vector<std::uint16_t> stream;
    for(std::uint16_t index = 0; index < 200; ++index)
    {
      stream.push_back(index);
    }
    r.port("USART2").receive(stream);
    auto const                                   start = r.f->target->virtual_clock().time().ps;
    std::mt19937                                 seed{7};
    std::uniform_int_distribution<std::uint64_t> pick{0, 201 * frame_115200};
    std::vector<std::uint64_t>                   instants(40);
    for(auto& at : instants)
    {
      at = start + pick(seed);
    }
    std::ranges::sort(instants);
    std::vector<std::uint32_t> seen;
    for(auto const at : instants)
    {
      for(;;)
      {
        auto const result = r.f->run(
            {.max_instructions = icount{slice},
             .wall_budget      = std::chrono::seconds{60},
             .until_time       = vtime{at}});
        if(result.stopped)
        {
          REQUIRE(result.stopped->reason == stop_reason::time);
          break;
        }
      }
      seen.push_back(r.f->field("GPDMA1", "GPDMA_C3BR1", "BNDT"));
    }
    return seen;
  };
  auto const coarse = polls(1'000'000);
  CHECK(coarse == polls(997));
  CHECK(std::ranges::adjacent_find(coarse) != coarse.end());
}

TEST_CASE("the RX DMA ring fed by another machine's USART gives the host-fed log at any window")
{
  constexpr auto latency = 20 * us_ps;
  auto const     run     = [latency](std::uint64_t window) {
    member a{"link_tx_bursts"};
    member b{"dma_ring"};
    REQUIRE(b.to(5 * ms_ps) == stop_reason::user);
    bool        done        = false;
    std::size_t delivered   = 0;
    auto const  deliver_new = [&] {
      for(; delivered < a.box->posts.size(); ++delivered)
      {
        deliver(a.box->posts[delivered], a, b, latency, "USART2");
      }
    };
    if(window == 0)
    {
      REQUIRE(
          a.f->run_to_stop({.max_instructions = icount{1'000'000'000}}).reason
          == stop_reason::user);
      deliver_new();
    }
    else
    {
      for(std::uint64_t barrier = window; not done; barrier += window)
      {
        done = a.to(barrier) == stop_reason::user;
        REQUIRE(b.to(barrier, true) == stop_reason::time);
        deliver_new();
      }
    }
    REQUIRE(b.to(horizon_of(a.box->posts, a, latency)) == stop_reason::time);
    return std::pair{b.f->log(), big_ring(*b.f)};
  };
  auto const reference = run(0);
  CHECK(reference.first == expected_ring_log());
  CHECK(reference.second == expected_big_ring());
  CHECK(run(latency) == reference);
  CHECK(run(7 * us_ps) == reference);
}

namespace
{
constexpr std::uint32_t cr3_ctsie  = 1u << 10;
constexpr std::uint32_t cr3_ctse   = 1u << 9;
constexpr std::uint32_t cr3_rtse   = 1u << 8;
constexpr std::uint32_t cr3_dem    = 1u << 14;
constexpr std::uint32_t isr_cts    = 1u << 10;
constexpr std::uint32_t isr_ctsif  = 1u << 9;
constexpr std::uint32_t isr_tc     = 1u << 6;
constexpr std::uint32_t isr_rxff   = 1u << 24;
constexpr std::uint32_t icr_ctscf  = 1u << 9;
constexpr std::uint32_t isr_sbkf   = 1u << 18;
constexpr std::uint32_t lpuart_brr = 106'666;
constexpr std::uint64_t flow_slack = 2 * us_ps;
constexpr std::uint32_t lpuart_cr1 = ue | cr1_re | cr1_te;

auto flow_rig(std::uint32_t cr3, std::uint32_t extra = 0) -> std::unique_ptr<parity_rig>
{
  auto p = std::make_unique<parity_rig>(line_config{}, 35, extra);
  p->t.cpu("USART1", "CR1_enabled", 0);
  p->t.cpu("USART1", "CR3", cr3);
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}) | extra);
  return p;
}

auto usart1_frame(parity_rig const& p) -> std::uint64_t
{
  return frame_of(*p.t.r.f, "USART1", 4'000'000, false);
}

auto lpuart_pop(locked_rig const& t) -> std::uint32_t
{
  auto* const probe = t.r.f->model_of<bus_probe>("DAC1");
  REQUIRE(probe != nullptr);
  auto const word = probe->context.services.read(
      address_of(*t.r.f, "LPUART1", "RDR"), 4, popcorn::initiator::cpu);
  REQUIRE(word.has_value());
  return static_cast<std::uint32_t>(*word);
}

void cts(parity_rig const& p, bool ready)
{
  p.t.r.port("USART1").set_cts(ready, vtime{p.now()});
  p.advance(1);
}

void lpuart_flow(locked_rig const& t, std::uint32_t cr3)
{
  t.cpu("LPUART1", "CR1", 0);
  t.cpu("LPUART1", "BRR", lpuart_brr);
  t.cpu("LPUART1", "CR3", cr3);
  t.cpu("LPUART1", "CR1", lpuart_cr1);
}
}

TEST_CASE("without CTSE the CTS input holds nothing and sets no flag")
{
  auto const p = flow_rig(0);
  cts(*p, false);
  CHECK((p->isr() & (isr_cts | isr_ctsif)) == 0);
  auto const start = p->now();
  p->t.cpu("USART1", "TDR", 'a');
  p->advance(2 * usart1_frame(*p));
  REQUIRE(p->box->sent.size() == 1);
  CHECK(p->box->sent[0].at.ps == start + usart1_frame(*p));
  cts(*p, true);
  CHECK((p->isr() & (isr_cts | isr_ctsif)) == 0);
}

TEST_CASE("with CTSE a frame written while CTS is not ready starts at the change to ready")
{
  auto const p     = flow_rig(cr3_ctse);
  auto const frame = usart1_frame(*p);
  cts(*p, false);
  p->t.cpu("USART1", "TDR", 'a');
  p->advance(3 * frame);
  CHECK(p->box->posts.empty());
  CHECK(p->box->sent.empty());
  CHECK((p->isr() & isr_tc) == 0);
  auto const ready = p->now();
  cts(*p, true);
  REQUIRE(p->box->posts.size() == 1);
  CHECK(p->box->posts[0].frame.start.ps == ready);
  p->advance(2 * frame);
  REQUIRE(p->box->sent.size() == 1);
  CHECK(p->box->sent[0].at.ps == ready + frame);
  CHECK((p->isr() & isr_tc) != 0);
}

TEST_CASE("CTS going not ready during a frame lets it complete and holds the next one")
{
  auto const p     = flow_rig(cr3_ctse, cr1_fifoen);
  auto const frame = usart1_frame(*p);
  auto const start = p->now();
  for(auto const byte : {'a', 'b', 'c'})
  {
    p->t.cpu("USART1", "TDR", static_cast<std::uint32_t>(byte));
  }
  p->advance(frame / 2);
  cts(*p, false);
  p->advance(4 * frame);
  REQUIRE(p->box->sent.size() == 1);
  CHECK(p->box->sent[0].data == 'a');
  CHECK(p->box->sent[0].at.ps == start + frame);
  CHECK((p->isr() & isr_tc) == 0);
  auto const ready = p->now();
  cts(*p, true);
  CHECK((p->isr() & isr_tc) == 0);
  p->advance(3 * frame);
  CHECK((p->isr() & isr_tc) != 0);
  REQUIRE(p->box->sent.size() == 3);
  CHECK(p->box->sent[1].at.ps == ready + frame);
  CHECK(p->box->sent[2].at.ps == ready + 2 * frame);
}

TEST_CASE("a held frame after a break keeps the break's 2-bit hold when CTS returns early")
{
  auto const p     = flow_rig(cr3_ctse);
  auto const frame = usart1_frame(*p);
  p->t.cpu("USART1", "RQR", 1u << 1);
  p->t.cpu("USART1", "TDR", 'x');
  cts(*p, false);
  auto const start = p->box->posts.at(0).frame.start.ps;
  p->advance(start + frame + frame / 10 - p->now());
  CHECK((p->isr() & isr_tc) == 0);
  cts(*p, true);
  CHECK((p->isr() & isr_tc) == 0);
  p->advance(3 * frame);
  REQUIRE(p->box->posts.size() == 2);
  CHECK(p->box->posts[1].frame.start.ps == start + frame + frame / 5);
  CHECK((p->isr() & isr_tc) != 0);
}

TEST_CASE("a break requested while CTS is not ready is held and starts at the change to ready")
{
  auto const p     = flow_rig(cr3_ctse);
  auto const frame = usart1_frame(*p);
  cts(*p, false);
  p->t.cpu("USART1", "RQR", 1u << 1);
  p->advance(2 * frame);
  CHECK(p->box->posts.empty());
  CHECK((p->isr() & isr_sbkf) != 0);
  auto const ready = p->now();
  cts(*p, true);
  REQUIRE(p->box->posts.size() == 1);
  CHECK(p->box->posts[0].frame.kind == frame_kind::brk);
  CHECK(p->box->posts[0].frame.start.ps == ready);
}

TEST_CASE("RM0456 66.8.10: a break CTS holds after a data frame leaves TC to rise at its end")
{
  auto const p     = flow_rig(cr3_ctse);
  auto const frame = usart1_frame(*p);
  p->t.cpu("USART1", "TDR", 'x');
  p->t.cpu("USART1", "RQR", 1u << 1);
  cts(*p, false);
  REQUIRE(p->box->posts.size() == 1);
  auto const start = p->box->posts[0].frame.start.ps;
  p->advance(start + frame + frame / 10 - p->now());
  CHECK(p->box->posts.size() == 1);
  CHECK((p->isr() & isr_sbkf) != 0);
  CHECK((p->isr() & isr_tc) != 0);
}

TEST_CASE("RM0456 66.8.10: TC sets at the end of a data frame a break follows, CTSE 0")
{
  auto const p     = flow_rig(0);
  auto const frame = usart1_frame(*p);
  p->t.cpu("USART1", "TDR", 'x');
  p->t.cpu("USART1", "RQR", 1u << 1);
  REQUIRE(p->box->posts.size() == 1);
  auto const start = p->box->posts[0].frame.start.ps;
  p->advance(start + frame + frame / 10 - p->now());
  REQUIRE(p->box->posts.size() == 2);
  CHECK(p->box->posts[1].frame.kind == frame_kind::brk);
  CHECK((p->isr() & isr_sbkf) != 0);
  CHECK((p->isr() & isr_tc) != 0);
}

TEST_CASE("a CTS change at the instant a frame ends does not hold the next, one before does")
{
  for(auto const early : {std::uint64_t{0}, instruction_ps})
  {
    CAPTURE(early);
    auto const p     = flow_rig(cr3_ctse, cr1_fifoen);
    auto const frame = usart1_frame(*p);
    auto const start = p->now();
    p->t.cpu("USART1", "TDR", 'a');
    p->t.cpu("USART1", "TDR", 'b');
    p->t.r.port("USART1").set_cts(false, vtime{start + frame - early});
    CHECK(p->t.r.port("USART1").pending_cts() == 1);
    p->advance(3 * frame);
    CHECK(p->t.r.port("USART1").pending_cts() == 0);
    CHECK((p->isr() & isr_ctsif) != 0);
    REQUIRE(p->box->posts.size() == (early == 0 ? 2u : 1u));
    if(early == 0)
    {
      CHECK(p->box->posts[1].frame.start.ps == start + frame);
    }
  }
}

TEST_CASE("a TDR write at the instant of a change to not ready is sent, one instruction later held")
{
  for(auto const late : {std::uint64_t{0}, instruction_ps})
  {
    CAPTURE(late);
    auto const p     = flow_rig(cr3_ctse);
    auto const frame = usart1_frame(*p);
    auto const at    = p->now();
    p->t.r.port("USART1").set_cts(false, vtime{at});
    p->advance(late);
    REQUIRE(p->now() == at + late);
    REQUIRE((p->isr() & isr_ctsif) != 0);
    p->t.cpu("USART1", "TDR", 'a');
    p->advance(2 * frame);
    CHECK(p->box->posts.size() == (late == 0 ? 1u : 0u));
  }
}

TEST_CASE("pending CTS changes keep their board instant across every reset kind")
{
  for(auto const kind :
      {popcorn::reset_kind::power_on, popcorn::reset_kind::pin, popcorn::reset_kind::software,
       popcorn::reset_kind::watchdog})
  {
    CAPTURE(kind);
    auto const p       = flow_rig(cr3_ctse);
    auto const restart = [&](popcorn::reset_kind how) {
      p->t.r.f->target->reset(how);
      p->t.r.f->set("pc", sym("usart_ll", "idle"));
      p->t.set_bit("RCC", "RCC_APB2ENR", 14);
      p->t.cpu("USART1", "CR1_enabled", 0);
      p->t.cpu("USART1", "BRR", 35);
      p->t.cpu("USART1", "CR3", cr3_ctse);
      p->t.cpu("USART1", "CR1_enabled", cr1_of({}));
    };
    p->advance(300 * us_ps);
    restart(popcorn::reset_kind::pin);
    p->advance(700 * us_ps);
    auto const due = p->now() + 500 * us_ps;
    p->t.r.port("USART1").set_cts(false, vtime{due});
    p->advance(200 * us_ps);
    auto const reset_at = p->now();
    restart(kind);
    CHECK(p->now() == 0);
    CHECK(p->t.r.port("USART1").pending_cts() == 1);
    p->advance(due - reset_at - instruction_ps);
    CHECK((p->isr() & isr_ctsif) == 0);
    p->advance(2 * instruction_ps);
    CHECK((p->isr() & isr_ctsif) != 0);
    CHECK((p->isr() & isr_cts) == 0);
  }
}

TEST_CASE("a pending CTS change survives a snapshot and applies at its time after each restore")
{
  auto const p     = flow_rig(cr3_ctse);
  auto const frame = usart1_frame(*p);
  auto const due   = p->now() + 2 * frame;
  p->t.r.port("USART1").set_cts(false, vtime{due});
  auto const saved = p->t.r.f->target->snapshot();
  for(int index = 0; index < 100; ++index)
  {
    p->t.r.f->target->restore(saved);
    REQUIRE(p->t.r.port("USART1").pending_cts() == 1);
  }
  p->advance(due - p->now() - instruction_ps);
  CHECK((p->isr() & isr_ctsif) == 0);
  p->advance(2 * instruction_ps);
  CHECK((p->isr() & isr_ctsif) != 0);
  CHECK(p->t.r.port("USART1").pending_cts() == 0);
}

TEST_CASE("set_cts refuses a past time and more than the pending limit, scheduling nothing")
{
  auto const p   = flow_rig(cr3_ctse);
  auto&      out = p->t.r.port("USART1");
  p->advance(10 * us_ps);
  CHECK_THROWS_AS(out.set_cts(false, vtime{p->now() - 1}), std::invalid_argument);
  CHECK(out.pending_cts() == 0);
  auto const empty = p->t.r.f->target->snapshot();
  auto const later = p->now() + ms_ps;
  for(std::size_t index = 0; index < stm32::max_pending_cts; ++index)
  {
    out.set_cts(index % 2 == 0, vtime{later});
  }
  CHECK_THROWS_AS(out.set_cts(false, vtime{later}), popcorn::config_error);
  CHECK(out.pending_cts() == stm32::max_pending_cts);
  p->t.r.f->target->restore(empty);
  CHECK(out.pending_cts() == 0);
}

TEST_CASE("the pending limit of CTS changes applies in time linear in their count")
{
  auto const p     = flow_rig(cr3_ctse);
  auto&      out   = p->t.r.port("USART1");
  auto const first = p->now() + 10 * us_ps;
  auto const step  = 4 * instruction_ps;
  auto const count = stm32::max_pending_cts;
  for(std::size_t index = 0; index < count; ++index)
  {
    out.set_cts(index % 2 == 1, vtime{first + index * step});
  }
  REQUIRE(out.pending_cts() == count);
  auto const started = std::clock();
  p->advance(first + (count / 2) * step - p->now() - instruction_ps);
  CHECK(out.pending_cts() == count / 2);
  p->advance(first + count * step - p->now() + instruction_ps);
  auto const seconds = static_cast<double>(std::clock() - started) / CLOCKS_PER_SEC;
  MESSAGE("applying ", count, " CTS changes took ", seconds, " s of CPU");
  CHECK(out.pending_cts() == 0);
  CHECK((p->isr() & isr_cts) != 0);
}

TEST_CASE("each CTS change with CTSE sets CTSIF, CTS follows the input, CTSIE raises the IRQ")
{
  auto const p = flow_rig(cr3_ctse);
  CHECK((p->isr() & (isr_cts | isr_ctsif)) == isr_cts);
  p->unpend();
  cts(*p, false);
  CHECK((p->isr() & (isr_cts | isr_ctsif)) == isr_ctsif);
  CHECK_FALSE(p->pending());
  p->t.cpu("USART1", "ICR", icr_ctscf);
  CHECK((p->isr() & (isr_cts | isr_ctsif)) == 0);
  cts(*p, false);
  CHECK((p->isr() & isr_ctsif) == 0);
  cts(*p, true);
  CHECK((p->isr() & (isr_cts | isr_ctsif)) == (isr_cts | isr_ctsif));
  CHECK_FALSE(p->pending());
  p->t.cpu("USART1", "CR3", cr3_ctse | cr3_ctsie);
  CHECK(p->pending());
  p->t.cpu("USART1", "ICR", icr_ctscf);
  CHECK((p->isr() & (isr_cts | isr_ctsif)) == isr_cts);
  p->unpend();
  CHECK_FALSE(p->pending());
  cts(*p, false);
  CHECK(p->pending());
}

TEST_CASE("with RTSE and no FIFO RTS drops with RDR full and host frames wait for the read")
{
  auto const p     = flow_rig(cr3_rtse);
  auto&      port  = p->t.r.port("USART1");
  auto const frame = usart1_frame(*p);
  CHECK(port.ready_to_receive());
  std::vector<std::uint16_t> const bytes{'a', 'b', 'c'};
  port.receive(bytes);
  p->advance(4 * frame);
  CHECK(p->rdr() == 'a');
  CHECK((p->isr() & isr_ore) == 0);
  CHECK(port.queued() == 2);
  CHECK_FALSE(port.ready_to_receive());
  auto const read = p->now();
  CHECK(p->pop() == 'a');
  CHECK(port.ready_to_receive());
  p->advance(read + frame - flow_slack - p->now());
  CHECK((p->isr() & isr_rxfne) == 0);
  p->advance(2 * flow_slack);
  CHECK(p->rdr() == 'b');
  CHECK_FALSE(port.ready_to_receive());
  p->advance(4 * frame);
  CHECK(port.queued() == 1);
  p->t.cpu("USART1", "RQR", rqr_rxfrq);
  p->advance(2 * frame);
  CHECK(p->rdr() == 'c');
  CHECK((p->isr() & isr_ore) == 0);
  CHECK(port.queued() == 0);
}

TEST_CASE("with RTSE an RTS-ignoring frame after one counts from that one's end")
{
  auto const p     = flow_rig(cr3_rtse);
  auto&      port  = p->t.r.port("USART1");
  auto const frame = usart1_frame(*p);
  p->advance(3 * frame);
  auto const stamp = p->t.r.f->target->virtual_clock().time().ps - frame - frame / 2;
  std::array<periph::host_frame, 2> const frames{
      {{.data = 'x', .start_ps = stamp, .ignores_rts = true}, {.data = 'y', .ignores_rts = true}}
  };
  port.receive_frames(frames);
  auto const stop = p->t.r.f->run_to_stop(
      {.max_instructions = icount{10'000'000}, .stop_when = [&] { return port.queued() < 2; }});
  REQUIRE(stop.reason == stop_reason::user);
  auto const  snapshot = p->t.r.f->target->snapshot();
  auto const& pending  = snapshot.data().events.pending;
  CHECK(std::ranges::any_of(pending, [&](core::event const& one) {
    return one.id.kind == 1 and one.due_ps == stamp + 2 * frame;
  }));
}

TEST_CASE("with RTSE in FIFO mode RTS drops only with the RX FIFO full")
{
  auto const                 p     = flow_rig(cr3_rtse, cr1_fifoen);
  auto&                      port  = p->t.r.port("USART1");
  auto const                 frame = usart1_frame(*p);
  std::vector<std::uint16_t> bytes;
  for(std::uint16_t value = 0; value < 10; ++value)
  {
    bytes.push_back(static_cast<std::uint16_t>('0' + value));
  }
  port.receive(bytes);
  p->advance(8 * frame + frame / 2);
  CHECK(port.ready_to_receive());
  CHECK((p->isr() & isr_rxff) == 0);
  p->advance(frame);
  CHECK((p->isr() & isr_rxff) != 0);
  CHECK_FALSE(port.ready_to_receive());
  CHECK(port.queued() == 1);
  CHECK((p->isr() & isr_ore) == 0);
  CHECK(p->pop() == '0');
  CHECK(port.ready_to_receive());
  p->advance(4 * frame);
  CHECK(port.queued() == 0);
  std::vector<std::uint32_t> words;
  while((p->isr() & isr_rxfne) != 0)
  {
    words.push_back(p->pop());
    p->advance(2 * frame);
  }
  CHECK(words.size() == 9);
  CHECK(words.back() == '9');
  CHECK((p->isr() & isr_ore) == 0);
}

TEST_CASE(
    "RTS drops at the ninth character in FIFO mode whatever RXFTCFG says, and at the first without")
{
  for(std::uint32_t const threshold : {1u, 4u})
  {
    CAPTURE(threshold);
    auto const                 p     = flow_rig(cr3_rtse | (threshold << 25), cr1_fifoen);
    auto&                      port  = p->t.r.port("USART1");
    auto const                 frame = usart1_frame(*p);
    std::vector<std::uint16_t> bytes;
    for(std::uint16_t value = 0; value < 10; ++value)
    {
      bytes.push_back(static_cast<std::uint16_t>('0' + value));
    }
    port.receive(bytes);
    p->advance(8 * frame + frame / 2);
    CHECK((p->isr() & isr_rxfne) != 0);
    CHECK(port.ready_to_receive());
    p->advance(frame);
    CHECK_FALSE(port.ready_to_receive());
  }
  auto const                       p     = flow_rig(cr3_rtse);
  auto&                            port  = p->t.r.port("USART1");
  auto const                       frame = usart1_frame(*p);
  std::vector<std::uint16_t> const bytes{'a', 'b'};
  port.receive(bytes);
  p->advance(frame / 2);
  CHECK(port.ready_to_receive());
  p->advance(frame);
  CHECK_FALSE(port.ready_to_receive());
  CHECK(p->pop() == 'a');
  CHECK(port.ready_to_receive());
}

TEST_CASE("the RX FIFO and RDR hold nine characters, RXFF rises at the ninth, ORE after the tenth")
{
  for(bool const with_fifo : {false, true})
  {
    CAPTURE(with_fifo);
    auto const                 p     = flow_rig(0, with_fifo ? cr1_fifoen : 0);
    auto&                      port  = p->t.r.port("USART1");
    auto const                 frame = usart1_frame(*p);
    auto const                 held  = with_fifo ? 9u : 1u;
    std::vector<std::uint16_t> bytes;
    for(std::uint16_t value = 0; value < 11; ++value)
    {
      bytes.push_back(static_cast<std::uint16_t>('0' + value));
    }
    port.receive(bytes);
    p->advance((held - 1) * frame + frame / 2);
    CHECK((p->isr() & isr_rxff) == 0);
    CHECK((p->isr() & isr_ore) == 0);
    p->advance(frame);
    if(with_fifo)
    {
      CHECK((p->isr() & isr_rxff) != 0);
    }
    CHECK((p->isr() & isr_ore) == 0);
    p->advance(frame);
    CHECK((p->isr() & isr_ore) != 0);
    p->advance((11 - held) * frame);
    std::vector<std::uint32_t> words;
    while((p->isr() & isr_rxfne) != 0)
    {
      words.push_back(p->pop());
      p->advance(2 * frame);
    }
    CHECK(words.size() == held);
    for(std::size_t index = 0; index < words.size(); ++index)
    {
      CHECK(words[index] == '0' + index);
    }
  }
}

TEST_CASE("RXFT with RXFTCFG 101 rises at eight characters and the ninth sets no ORE")
{
  auto const                 p     = flow_rig(5u << 25, cr1_fifoen);
  auto&                      port  = p->t.r.port("USART1");
  auto const                 frame = usart1_frame(*p);
  std::vector<std::uint16_t> bytes;
  for(std::uint16_t value = 0; value < 9; ++value)
  {
    bytes.push_back(static_cast<std::uint16_t>('0' + value));
  }
  port.receive(bytes);
  p->advance(6 * frame + frame / 2);
  CHECK(p->t.r.f->field("USART1", "ISR_enabled", "RXFT") == 0);
  p->advance(frame);
  CHECK(p->t.r.f->field("USART1", "ISR_enabled", "RXFT") == 0);
  p->advance(frame);
  CHECK(p->t.r.f->field("USART1", "ISR_enabled", "RXFT") != 0);
  CHECK((p->isr() & isr_rxff) == 0);
  p->advance(frame);
  CHECK((p->isr() & isr_rxff) != 0);
  CHECK((p->isr() & isr_ore) == 0);
}

TEST_CASE("a frame starting at the end of the frame that fills the queue waits, FIFO on and off")
{
  for(bool const with_fifo : {false, true})
  {
    CAPTURE(with_fifo);
    auto const                 p     = flow_rig(cr3_rtse, with_fifo ? cr1_fifoen : 0);
    auto&                      port  = p->t.r.port("USART1");
    auto const                 frame = usart1_frame(*p);
    auto const                 held  = with_fifo ? 9u : 1u;
    std::vector<std::uint16_t> bytes;
    for(std::uint16_t value = 0; value < held + 1; ++value)
    {
      bytes.push_back(static_cast<std::uint16_t>('0' + value));
    }
    port.receive(bytes);
    p->advance(held * frame + frame / 2);
    CHECK(port.queued() == 1);
    CHECK((p->isr() & isr_ore) == 0);
    CHECK_FALSE(port.ready_to_receive());
  }
}

TEST_CASE("RXFF stays 0 and RXFFIE raises nothing without FIFO mode, with one character held")
{
  constexpr std::uint32_t cr1_rxffie = 1u << 31;
  for(bool const with_fifo : {false, true})
  {
    CAPTURE(with_fifo);
    auto const                 p     = flow_rig(0, cr1_rxffie | (with_fifo ? cr1_fifoen : 0));
    auto&                      port  = p->t.r.port("USART1");
    auto const                 frame = usart1_frame(*p);
    std::vector<std::uint16_t> bytes;
    for(std::uint16_t value = 0; value < (with_fifo ? 9 : 2); ++value)
    {
      bytes.push_back(static_cast<std::uint16_t>('0' + value));
    }
    p->unpend();
    port.receive(bytes);
    p->advance(bytes.size() * frame + frame / 2);
    CHECK((p->isr() & isr_rxfne) != 0);
    CHECK((p->isr() & isr_rxff) == (with_fifo ? isr_rxff : 0u));
    CHECK(p->pending() == with_fifo);
  }
}

TEST_CASE("without RTSE, or with DEM, a host frame meeting RDR full still overruns")
{
  for(auto const cr3 : {0u, cr3_rtse | cr3_dem})
  {
    CAPTURE(cr3);
    auto const                       p    = flow_rig(cr3);
    auto&                            port = p->t.r.port("USART1");
    std::vector<std::uint16_t> const bytes{'a', 'b'};
    port.receive(bytes);
    p->advance(3 * usart1_frame(*p));
    CHECK(port.ready_to_receive());
    CHECK(port.queued() == 0);
    CHECK(p->rdr() == 'a');
    CHECK((p->isr() & isr_ore) != 0);
  }
}

TEST_CASE("with RTSE a linked frame meeting RDR full is not held and overruns")
{
  parity_rig a{{}};
  a.send('a');
  a.send('b');
  REQUIRE(a.box->posts.size() == 2);
  auto const b = flow_rig(cr3_rtse);
  b->linked(a.box->posts[0].frame);
  CHECK_FALSE(b->t.r.port("USART1").ready_to_receive());
  b->linked(a.box->posts[1].frame);
  CHECK(b->rdr() == 'a');
  CHECK((b->isr() & isr_ore) != 0);
}

TEST_CASE("LPUART1 holds a frame on CTS and host frames on RTS")
{
  locked_rig t;
  auto&      port = t.r.port("LPUART1");
  lpuart_flow(t, cr3_ctse | cr3_rtse);
  auto const run = [&](std::uint64_t ps) {
    auto const until = t.r.f->target->virtual_clock().time().ps + ps;
    auto const done  = t.r.f->run(
        {.max_instructions = icount{1'000'000'000},
         .wall_budget      = std::chrono::seconds{60},
         .until_time       = vtime{until}});
    REQUIRE(done.stopped);
    REQUIRE(done.stopped->reason == stop_reason::time);
  };
  port.set_cts(false, t.r.f->target->virtual_clock().time());
  run(1);
  CHECK((t.read("LPUART1", "ISR") & isr_ctsif) != 0);
  t.cpu("LPUART1", "TDR", 'a');
  run(5 * ms_ps);
  CHECK(t.r.lpuart->frames.empty());
  auto const ready = t.r.f->target->virtual_clock().time();
  port.set_cts(true, ready);
  run(5 * ms_ps);
  REQUIRE(t.r.lpuart->frames.size() == 1);
  CHECK(t.r.lpuart->frames[0].at.ps == ready.ps + frame_of(*t.r.f, "LPUART1", 4'000'000, true));

  std::vector<std::uint16_t> const bytes{'x', 'y'};
  port.receive(bytes);
  run(10 * ms_ps);
  CHECK_FALSE(port.ready_to_receive());
  CHECK(port.queued() == 1);
  CHECK(lpuart_pop(t) == 'x');
  run(5 * ms_ps);
  CHECK(lpuart_pop(t) == 'y');
  CHECK((t.read("LPUART1", "ISR") & isr_ore) == 0);
}

TEST_CASE("a CTS level survives a snapshot, its restores and a power-on reset")
{
  auto const p     = flow_rig(cr3_ctse);
  auto const frame = usart1_frame(*p);
  cts(*p, false);
  p->t.cpu("USART1", "TDR", 'a');
  p->advance(2 * frame);
  auto const saved = p->t.r.f->target->snapshot();
  cts(*p, true);
  p->advance(2 * frame);
  CHECK(p->box->sent.size() == 1);
  for(int index = 0; index < 100; ++index)
  {
    p->t.r.f->target->restore(saved);
  }
  p->advance(3 * frame);
  CHECK(p->box->sent.size() == 1);
  CHECK((p->isr() & isr_cts) == 0);
  cts(*p, true);
  p->advance(2 * frame);
  CHECK(p->box->sent.size() == 2);

  cts(*p, false);
  p->t.r.f->target->reset(popcorn::reset_kind::power_on);
  p->t.r.f->set("pc", sym("usart_ll", "idle"));
  p->t.set_bit("RCC", "RCC_APB2ENR", 14);
  p->t.cpu("USART1", "CR1_enabled", 0);
  p->t.cpu("USART1", "BRR", 35);
  p->t.cpu("USART1", "CR3", cr3_ctse);
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}));
  CHECK((p->isr() & isr_cts) == 0);
  p->t.cpu("USART1", "TDR", 'b');
  p->advance(3 * frame);
  CHECK(p->box->sent.size() == 2);
  cts(*p, true);
  p->advance(2 * frame);
  CHECK(p->box->sent.size() == 3);
}

TEST_CASE("a host frame held by RTS after a host break keeps the break's 2-bit hold")
{
  auto const                      p     = flow_rig(cr3_rtse);
  auto const                      frame = usart1_frame(*p);
  auto const                      start = p->now();
  std::array<host_frame, 2> const frames{
      {{.kind = frame_kind::brk}, {.data = 'x'}}
  };
  p->tagged(frames);
  p->advance(start + frame + flow_slack - p->now());
  CHECK_FALSE(p->t.r.port("USART1").ready_to_receive());
  CHECK(p->pop() == 0);
  p->advance(start + 2 * frame + frame / 5 - flow_slack - p->now());
  CHECK((p->isr() & isr_rxfne) == 0);
  p->advance(2 * flow_slack);
  CHECK(p->rdr() == 'x');
}

TEST_CASE("an RDR read releasing a held host frame within a frame time cancels the IDLE")
{
  auto const                       p     = flow_rig(cr3_rtse);
  auto const                       frame = usart1_frame(*p);
  auto const                       start = p->now();
  std::vector<std::uint16_t> const bytes{'a', 'b'};
  p->t.r.port("USART1").receive(bytes);
  p->advance(start + frame + frame / 2 - p->now());
  CHECK(p->pop() == 'a');
  p->advance(start + 2 * frame + flow_slack - p->now());
  CHECK((p->isr() & isr_idle) == 0);
  p->advance(start + 2 * frame + frame / 2 + flow_slack - p->now());
  CHECK(p->rdr() == 'b');
  CHECK((p->isr() & isr_idle) == 0);
  p->advance(start + 3 * frame + frame / 2 + flow_slack - p->now());
  CHECK((p->isr() & isr_idle) != 0);
}

TEST_CASE("a TDR write, a break request or a control write during a break's 2-bit hold waits")
{
  enum class second : std::uint8_t
  {
    tdr,
    sbkrq,
    control,
  };
  for(auto const how : {second::tdr, second::sbkrq, second::control})
  {
    CAPTURE(static_cast<int>(how));
    auto const p     = flow_rig(0);
    auto const frame = usart1_frame(*p);
    p->t.cpu("USART1", "RQR", 1u << 1);
    REQUIRE(p->box->posts.size() == 1);
    auto const start = p->box->posts[0].frame.start.ps;
    p->advance(start + frame + frame / 10 - p->now());
    switch(how)
    {
      case second::tdr:
        p->t.cpu("USART1", "TDR", 'x');
        break;
      case second::sbkrq:
        p->t.cpu("USART1", "RQR", 1u << 1);
        break;
      case second::control:
        p->t.cpu("RCC", "RCC_CCIPR1", 3);
        p->t.cpu("USART1", "TDR", 'x');
        p->t.cpu("RCC", "RCC_CCIPR1", 0);
        REQUIRE(p->box->posts.size() == 1);
        p->t.cpu("USART1", "CR1_enabled", cr1_of({}));
        break;
    }
    p->advance(2 * frame);
    REQUIRE(p->box->posts.size() == 2);
    CHECK(p->box->posts[1].frame.start.ps == start + frame + frame / 5);
  }
}

namespace
{
constexpr std::uint64_t hold_slack = instruction_ps + 50'000;
constexpr std::uint32_t cr1_over8  = 1u << 15;
constexpr std::uint32_t icr_idlecf = 1u << 4;
constexpr std::uint64_t usart1_hz  = 4'000'000;
constexpr std::uint64_t usart1_brr = 35;

auto frame_at(std::uint64_t clocks_per_bit, std::uint64_t hz) -> std::uint64_t
{
  return 20 * ps_per_second * clocks_per_bit / (2 * hz);
}

auto sample_of(std::uint64_t frame, std::uint32_t bit, std::uint32_t sixteenths) -> std::uint64_t
{
  return 2 * frame * (16 * std::uint64_t{bit} + sixteenths) / (16 * 20);
}

void run_until(stm32_fixture const& f, std::uint64_t until)
{
  for(;;)
  {
    auto const result = f.run(
        {.max_instructions = icount{1'000'000'000},
         .wall_budget      = std::chrono::seconds{60},
         .until_time       = vtime{until}});
    if(result.stopped)
    {
      REQUIRE(result.stopped->reason == stop_reason::time);
      return;
    }
  }
}

auto usart_dues(stm32_fixture const& f, std::uint32_t kind, std::optional<std::uint32_t> owner = {})
    -> std::vector<std::pair<std::uint32_t, std::uint64_t>>
{
  std::vector<std::pair<std::uint32_t, std::uint64_t>> out;
  for(auto const& one : f.target->snapshot().data().events.pending)
  {
    if(one.id.kind == kind and (owner ? one.id.owner == *owner : one.lane == 1))
    {
      out.emplace_back(one.id.owner, one.due_ps);
    }
  }
  return out;
}

auto has_due(stm32_fixture const& f, std::uint32_t owner, std::uint32_t kind, std::uint64_t due)
    -> bool
{
  return std::ranges::contains(usart_dues(f, kind, owner), std::pair{owner, due});
}

struct held_view
{
  std::vector<rx_view> rx;
  bool                 idle_early{};
  bool                 idle{};

  friend auto operator==(held_view const&, held_view const&) -> bool = default;
};
}

TEST_CASE("a line held three frames gives one break character at its stop-bit sample")
{
  for(auto const over8 : {false, true})
  {
    CAPTURE(over8);
    parity_rig p{{}, 35, over8 ? cr1_over8 : 0u};
    p.t.cpu("USART1", "ICR", icr_idlecf);
    auto const frame = over8 ? frame_at(38, 2 * usart1_hz) : frame_at(usart1_brr, usart1_hz);
    auto const from  = p.now() + 10 * us_ps;
    auto const until = from + 3 * frame;
    auto const stop  = from + sample_of(frame, 9, over8 ? 10 : 9);
    p.t.r.port("USART1").hold_line(vtime{from}, 1);
    p.t.r.port("USART1").release_line(vtime{until}, 1);
    auto const held = usart_dues(*p.t.r.f, 5);
    REQUIRE(held.size() == 1);
    CHECK(held[0].second == stop);
    CHECK(usart_dues(*p.t.r.f, 2, held[0].first).empty());
    p.advance(stop + hold_slack - p.now());
    CHECK((p.isr() & (isr_rxfne | isr_fe)) == (isr_rxfne | isr_fe));
    CHECK(p.rdr() == 0);
    CHECK((p.isr() & isr_idle) == 0);
    p.advance(until - p.now());
    CHECK(has_due(*p.t.r.f, held[0].first, 2, until + frame));
    CHECK((p.isr() & isr_idle) == 0);
    p.advance(until + frame + hold_slack - p.now());
    CHECK((p.isr() & isr_idle) != 0);
    CHECK(
        drain_rx(p)
        == std::vector<rx_view>{
            {.word = 0, .errors = isr_fe}
    });
  }
}

TEST_CASE("an LPUART line held three frames gives one break character at its middle stop sample")
{
  locked_rig t;
  lpuart_flow(t, 0);
  t.cpu("LPUART1", "ICR", icr_idlecf);
  auto const frame = frame_of(*t.r.f, "LPUART1", 4'000'000, true);
  auto const from  = t.r.f->target->virtual_clock().time().ps + 10 * us_ps;
  auto const until = from + 3 * frame;
  auto const stop  = from + sample_of(frame, 9, 8);
  auto&      port  = t.r.port("LPUART1");
  port.hold_line(vtime{from}, 1);
  port.release_line(vtime{until}, 1);
  auto const held = usart_dues(*t.r.f, 5);
  REQUIRE(held.size() == 1);
  CHECK(held[0].second == stop);
  run_until(*t.r.f, stop + hold_slack);
  CHECK((t.read("LPUART1", "ISR") & (isr_rxfne | isr_fe)) == (isr_rxfne | isr_fe));
  CHECK(t.read("LPUART1", "RDR") == 0);
  run_until(*t.r.f, until);
  CHECK(has_due(*t.r.f, held[0].first, 2, until + frame));
  CHECK((t.read("LPUART1", "ISR") & isr_idle) == 0);
  run_until(*t.r.f, until + frame + hold_slack);
  CHECK((t.read("LPUART1", "ISR") & isr_idle) != 0);
  CHECK(lpuart_pop(t) == 0);
  CHECK((t.read("LPUART1", "ISR") & isr_rxfne) == 0);
}

TEST_CASE("a hold shorter than a frame gives the sampled byte, or nothing before the start sample")
{
  struct short_case
  {
    std::uint64_t        until{};
    std::vector<rx_view> expected;
  };
  auto const frame = frame_at(usart1_brr, usart1_hz);
  for(auto const& one : std::array<short_case, 3>{
          {
           {.until = 3 * frame / 10, .expected = {{.word = 0xfc}}},
           {.until = sample_of(frame, 2, 8), .expected = {{.word = 0xfe, .errors = isr_ne}}},
           {.until = 3 * frame / 100, .expected = {}},
           }
  })
  {
    CAPTURE(one.until);
    parity_rig p{{}};
    p.t.cpu("USART1", "ICR", icr_idlecf);
    auto const from = p.now() + 10 * us_ps;
    p.t.r.port("USART1").hold_line(vtime{from}, 1);
    p.t.r.port("USART1").release_line(vtime{from + one.until}, 1);
    auto const held = usart_dues(*p.t.r.f, 5);
    REQUIRE(held.size() == 1);
    CHECK(held[0].second == from + sample_of(frame, 9, 9));
    p.advance(held[0].second + hold_slack - p.now());
    CHECK(((p.isr() & isr_rxfne) != 0) == not one.expected.empty());
    CHECK(has_due(
        *p.t.r.f, held[0].first, 2, from + (one.expected.empty() ? one.until : frame) + frame));
    CHECK(drain_rx(p) == one.expected);
  }
}

TEST_CASE("a USART saved during a hold and restored ends the hold the same")
{
  parity_rig p{{}};
  p.t.cpu("USART1", "ICR", icr_idlecf);
  auto const frame = frame_at(usart1_brr, usart1_hz);
  auto const from  = p.now() + 10 * us_ps;
  auto const until = from + 3 * frame;
  p.t.r.port("USART1").hold_line(vtime{from}, 1);
  p.advance(20 * us_ps);
  auto const bytes = core::encode_snapshot(p.t.r.f->target->snapshot().data());
  auto const rest  = [&] {
    p.t.r.port("USART1").release_line(vtime{until}, 1);
    p.advance(until + frame - hold_slack - p.now());
    held_view out{.rx = {}, .idle_early = (p.isr() & isr_idle) != 0};
    p.advance(2 * hold_slack);
    out.idle = (p.isr() & isr_idle) != 0;
    out.rx   = drain_rx(p);
    return out;
  };
  auto const first = rest();
  CHECK(first == held_view{.rx = {{.word = 0, .errors = isr_fe}}, .idle = true});
  p.t.r.f->target->restore(core::snapshot{core::decode_snapshot(bytes)});
  CHECK(rest() == first);
}

TEST_CASE("a break character tying with a local delivery comes after it, on the hold's lane")
{
  parity_rig p{{}, 35, cr1_fifoen};
  auto const frame = frame_at(usart1_brr, usart1_hz);
  auto const now   = p.now();
  auto const from  = now + frame - sample_of(frame, 9, 9);
  REQUIRE(from >= now);
  p.t.r.port("USART1").hold_line(vtime{from}, 1);
  p.t.r.port("USART1").release_line(vtime{from + 3 * frame}, 1);
  std::vector<std::uint16_t> const one{'A'};
  p.t.r.port("USART1").receive(one);
  p.advance(5 * frame);
  CHECK(
      drain_rx(p)
      == std::vector<rx_view>{
          {.word = 'A'},
          {.word = 0, .errors = isr_fe}
  });
}

namespace
{
auto linked_frame_at(std::uint64_t start, std::uint64_t frame, std::uint16_t data)
    -> periph::line_frame
{
  return {.data = data, .frame_ps = frame, .start = vtime{start}, .end = vtime{start + frame}};
}
}

TEST_CASE("an aborted frame whose stop bit was sampled before the line fell is left alone")
{
  parity_rig p{{}, 35, cr1_fifoen};
  auto const frame = frame_at(usart1_brr, usart1_hz);
  auto const tail  = frame - sample_of(frame, 9, 9);
  auto const start = p.now() + 10 * us_ps;
  auto const stop  = start + sample_of(frame, 9, 9);
  auto const from  = stop + tail / 3;
  auto&      port  = p.t.r.port("USART1");
  port.receive_at(linked_frame_at(start, frame, 'x'), 1);
  port.cancel_in_flight(vtime{stop + 2 * tail / 3}, 1);
  port.hold_line(vtime{from}, 1);
  port.release_line(vtime{from + 3 * frame}, 1);
  auto const held = usart_dues(*p.t.r.f, 5);
  REQUIRE(held.size() == 1);
  CHECK(held[0].second == from + sample_of(frame, 9, 9));
  p.advance(from + 5 * frame - p.now());
  CHECK(
      drain_rx(p)
      == std::vector<rx_view>{
          {.word = 0, .errors = isr_fe}
  });
}

TEST_CASE("a frame is turned into the break up to its stop-bit sample, received as sent after it")
{
  for(auto const after : {std::uint64_t{0}, std::uint64_t{1}})
  {
    CAPTURE(after);
    parity_rig p{{}, 35, cr1_fifoen};
    auto const frame = frame_at(usart1_brr, usart1_hz);
    auto const start = p.now() + 10 * us_ps;
    auto const stop  = start + sample_of(frame, 9, 9);
    auto const from  = stop + after;
    auto&      port  = p.t.r.port("USART1");
    port.receive_at(linked_frame_at(start, frame, 'x'), 1);
    port.hold_line(vtime{from}, 1);
    port.release_line(vtime{from + 3 * frame}, 1);
    auto const held = usart_dues(*p.t.r.f, 5);
    REQUIRE(held.size() == 1);
    CHECK(held[0].second == (after == 0 ? stop : from + sample_of(frame, 9, 9)));
    p.advance(from + 5 * frame - p.now());
    std::vector<rx_view> expected;
    if(after != 0)
    {
      expected.push_back({.word = 'x'});
    }
    expected.push_back({.word = 0, .errors = isr_fe});
    CHECK(drain_rx(p) == expected);
  }
}

TEST_CASE("a frame handed after a hold it crosses becomes the break at its own stop sample")
{
  parity_rig p{{}, 35, cr1_fifoen};
  auto const frame = frame_at(usart1_brr, usart1_hz);
  auto const start = p.now() + 10 * us_ps;
  auto const from  = start + frame / 2;
  auto&      port  = p.t.r.port("USART1");
  port.hold_line(vtime{from}, 1);
  port.release_line(vtime{from + 3 * frame}, 1);
  port.receive_at(linked_frame_at(start, frame, 'x'), 1);
  CHECK(
      std::ranges::contains(
          std::views::values(usart_dues(*p.t.r.f, 5)), start + sample_of(frame, 9, 9)));
  p.advance(from + 5 * frame - p.now());
  CHECK(
      drain_rx(p)
      == std::vector<rx_view>{
          {.word = 0, .errors = isr_fe}
  });
}

TEST_CASE("a hold starting where the last one is released continues it, no new character")
{
  parity_rig p{{}, 35, cr1_fifoen};
  p.t.cpu("USART1", "ICR", icr_idlecf);
  auto const frame = frame_at(usart1_brr, usart1_hz);
  auto const from  = p.now() + 10 * us_ps;
  auto const join  = from + 2 * frame;
  auto const until = join + 2 * frame;
  auto&      port  = p.t.r.port("USART1");
  port.hold_line(vtime{from}, 1);
  port.release_line(vtime{join}, 1);
  port.hold_line(vtime{join}, 1);
  port.release_line(vtime{until}, 1);
  auto const held = usart_dues(*p.t.r.f, 5);
  REQUIRE(held.size() == 1);
  CHECK(held[0].second == from + sample_of(frame, 9, 9));
  p.advance(until + frame - hold_slack - p.now());
  CHECK((p.isr() & isr_idle) == 0);
  p.advance(2 * hold_slack);
  CHECK((p.isr() & isr_idle) != 0);
  CHECK(
      drain_rx(p)
      == std::vector<rx_view>{
          {.word = 0, .errors = isr_fe}
  });
}

TEST_CASE("two holds handed before either is sampled are each released at their own end")
{
  parity_rig p{{}, 35, cr1_fifoen};
  p.t.cpu("USART1", "ICR", icr_idlecf);
  auto const frame  = frame_at(usart1_brr, usart1_hz);
  auto const first  = p.now() + 10 * us_ps;
  auto const second = first + 6 * frame;
  auto&      port   = p.t.r.port("USART1");
  port.hold_line(vtime{first}, 1);
  port.release_line(vtime{first + 2 * frame}, 1);
  port.hold_line(vtime{second}, 1);
  port.release_line(vtime{second + 2 * frame}, 1);
  auto const released = usart_dues(*p.t.r.f, 6);
  auto const ends     = std::views::values(released);
  CHECK(
      std::vector<std::uint64_t>{ends.begin(), ends.end()}
      == std::vector<std::uint64_t>{first + 2 * frame, second + 2 * frame});
  for(auto const end : {first + 3 * frame, second + 3 * frame})
  {
    CAPTURE(end);
    p.advance(end - hold_slack - p.now());
    CHECK((p.isr() & isr_idle) == 0);
    p.advance(2 * hold_slack);
    CHECK((p.isr() & isr_idle) != 0);
    p.t.cpu("USART1", "ICR", icr_idlecf);
  }
  CHECK(
      drain_rx(p)
      == std::vector<rx_view>{
          {.word = 0, .errors = isr_fe},
          {.word = 0, .errors = isr_fe}
  });
}

TEST_CASE("USART1RST mid-frame aborts the frame on the link once and sends nothing more")
{
  member        a{"link_tx"};
  std::uint64_t at = 0;
  while(a.box->posts.empty())
  {
    at += us_ps;
    REQUIRE(a.to(at) == stop_reason::time);
  }
  auto const& posts = a.box->posts;
  REQUIRE(posts.size() == 1);
  REQUIRE_FALSE(posts[0].abort);
  auto const now = a.f->target->virtual_clock().time().ps;
  REQUIRE(now < posts[0].frame.end.ps);
  rcc_reset_pulse(*a.f, "RCC_APB2RSTR", "USART1RST");
  REQUIRE(posts.size() == 2);
  CHECK(posts[1].abort);
  CHECK(posts[1].at.ps == now);
  CHECK((a.f->target->peripheral("USART1").peek(0) & 1u) == 0);
  static_cast<void>(a.to(at + 1000 * us_ps));
  CHECK(posts.size() == 2);
  CHECK(a.box->transmissions == 0);
}

TEST_CASE("USART1RST keeps a board CTS change already queued, once")
{
  auto const p   = flow_rig(cr3_ctse);
  auto const due = p->now() + 50 * us_ps;
  p->t.r.port("USART1").set_cts(false, vtime{due});
  auto const queued = [&] {
    return std::ranges::count(
        p->t.r.f->target->snapshot().data().events.pending, due, &core::event::due_ps);
  };
  REQUIRE(queued() == 1);
  rcc_reset_pulse(*p->t.r.f, "RCC_APB2RSTR", "USART1RST");
  CHECK(queued() == 1);
  p->t.cpu("USART1", "CR3", cr3_ctse);
  p->t.cpu("USART1", "BRR", 35);
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}));
  p->advance(due + us_ps - p->now());
  p->t.cpu("USART1", "TDR", 'a');
  p->advance(3 * usart1_frame(*p));
  CHECK(p->box->posts.empty());
}

TEST_CASE("each USART, UART and LPUART reset moves its frame generation past the queued frame")
{
  struct unit
  {
    std::string_view instance;
    std::string_view cr1;
    std::string_view enable_reg;
    std::string_view enable;
    std::string_view reset_reg;
    std::string_view reset;
  };
  for(auto const& u : {
          unit{"USART1",  "CR1_enabled", "RCC_APB2ENR",  "USART1EN",  "RCC_APB2RSTR",  "USART1RST" },
          unit{"UART4",   "CR1_enabled", "RCC_APB1ENR1", "UART4EN",   "RCC_APB1RSTR1", "UART4RST"  },
          unit{"LPUART1", "CR1",         "RCC_APB3ENR",  "LPUART1EN", "RCC_APB3RSTR",  "LPUART1RST"},
  })
  {
    CAPTURE(u.instance);
    parity_rig  p{line_config{}};
    auto const& f      = *p.t.r.f;
    auto const& rcc    = f.target->peripheral("RCC").description();
    auto const* enable = popcorn::find_register(rcc, u.enable_reg);
    REQUIRE(enable != nullptr);
    auto const bit = std::ranges::find(enable->fields, u.enable, &popcorn::field_desc::name);
    REQUIRE(bit != enable->fields.end());
    p.t.cpu(
        "RCC", u.enable_reg,
        f.target->peripheral("RCC").peek(enable->offset) | (std::uint32_t{1} << bit->lsb));
    std::vector<std::int64_t> seen;
    for(int pulse = 0; pulse < 2; ++pulse)
    {
      p.t.cpu(u.instance, u.cr1, 0);
      p.t.cpu(u.instance, "BRR", 0x300);
      p.t.cpu(u.instance, u.cr1, cr1_of(line_config{}));
      p.t.cpu(u.instance, "TDR", 'a');
      auto const before = popcorn::testing::saved_integer(f, u.instance, "generation.0");
      REQUIRE(before.has_value());
      REQUIRE(
          popcorn::testing::queued_event(f, u.instance, 0, static_cast<std::uint64_t>(*before)));
      seen.push_back(*before);
      rcc_reset_pulse(f, u.reset_reg, u.reset);
      for(std::size_t kind = 0; kind < 3; ++kind)
      {
        CAPTURE(kind);
        auto const after =
            popcorn::testing::saved_integer(f, u.instance, std::format("generation.{}", kind));
        REQUIRE(after.has_value());
        CHECK(*after > 0);
      }
      auto const after = popcorn::testing::saved_integer(f, u.instance, "generation.0");
      CHECK(*after > *before);
    }
    CHECK(seen[1] > seen[0]);
  }
}

TEST_CASE(
    "USART1RST keeps the frames the host queued, delivery resumes once the receiver is enabled")
{
  parity_rig                       p{line_config{}};
  auto&                            port = p.t.r.port("USART1");
  std::vector<std::uint16_t> const five{1, 2, 3, 4, 5};
  port.receive(five);
  REQUIRE(port.queued() == 5);
  rcc_reset_pulse(*p.t.r.f, "RCC_APB2RSTR", "USART1RST");
  CHECK(port.queued() == 5);
  p.advance(100 * us_ps);
  CHECK(port.queued() == 5);
  p.configure(line_config{});
  p.advance(100 * us_ps);
  CHECK(port.queued() < 5);
  CHECK(p.t.r.f->field("USART1", "ISR_enabled", "RXFNE") == 1);
}

namespace
{
struct heard_word
{
  std::uint32_t word{};
  std::uint32_t flags{};

  friend auto operator==(heard_word const&, heard_word const&) -> bool = default;
};

constexpr std::array<std::uint32_t, 5> own_values{0x55, 0xa5, 0x00, 0xff, 0xf0};

auto own_word_bits(periph::line_format const& line) -> std::uint32_t
{
  return 8u + (line.parity == periph::line_parity::none ? 0u : 1u);
}

auto own_linked(std::uint32_t value, periph::line_format const& line, std::uint64_t start)
    -> periph::line_frame
{
  auto const bits = own_word_bits(line);
  auto const ps   = periph::frame_ps_of(line);
  return {
      .data       = periph::with_parity(static_cast<std::uint16_t>(value), bits, line.parity),
      .word_bits  = static_cast<std::uint8_t>(bits),
      .half_stops = static_cast<std::uint8_t>(line.half_stops),
      .parity     = line.parity,
      .frame_ps   = ps,
      .start      = vtime{start},
      .end        = vtime{start + ps}};
}

auto drain(parity_rig const& p, std::size_t count) -> std::vector<heard_word>
{
  std::vector<heard_word> out;
  for(std::size_t index = 0; index < count; ++index)
  {
    CAPTURE(index);
    REQUIRE((p.isr() & isr_rxfne) != 0);
    out.push_back({.word = p.rdr(), .flags = p.isr() & (isr_errors | isr_ore)});
    p.t.cpu("USART1", "ICR", icr_errors | 1u << 3);
    std::ignore = p.pop();
  }
  CHECK((p.isr() & isr_rxfne) == 0);
  return out;
}

auto heard_as_host(
    line_config                    guest,
    std::uint32_t                  brr,
    periph::line_format const&     line,
    std::span<std::uint32_t const> values) -> std::vector<heard_word>
{
  parity_rig                      p{guest, brr, cr1_fifoen};
  auto const                      base = p.now() + 10 * us_ps;
  std::vector<periph::host_frame> frames;
  for(auto const value : values)
  {
    frames.push_back({.data = static_cast<std::uint16_t>(value), .line = line});
  }
  frames.front().start_ps = base;
  p.tagged(frames);
  p.advance(10 * us_ps + (values.size() + 2) * periph::frame_ps_of(line) + 400 * us_ps);
  return drain(p, values.size());
}

auto heard_as_linked(
    line_config                    guest,
    std::uint32_t                  brr,
    periph::line_format const&     line,
    std::span<std::uint32_t const> values) -> std::vector<heard_word>
{
  parity_rig p{guest, brr, cr1_fifoen};
  auto const base = p.now() + 10 * us_ps;
  auto const ps   = periph::frame_ps_of(line);
  for(std::size_t index = 0; index < values.size(); ++index)
  {
    p.t.r.port("USART1").receive_at(own_linked(values[index], line, base + index * ps), 1);
  }
  p.advance(10 * us_ps + (values.size() + 2) * ps + 400 * us_ps);
  return drain(p, values.size());
}
}

TEST_CASE("host frames in their own format read as the linked frames of the same waveform")
{
  struct guest_row
  {
    line_config   config;
    std::uint32_t brr;
  };
  std::size_t clean   = 0;
  std::size_t garbled = 0;
  std::size_t flagged = 0;
  for(auto const [config, brr] : std::array<guest_row, 3>{
          {{{.bits = 8}, 35},
           {{.bits = 8}, 9},
           {{.bits = 8, .parity = periph::line_parity::even}, 35}}
  })
  {
    for(auto const baud : {115'200u, 230'400u, 460'800u})
    {
      for(auto const parity : {periph::line_parity::none, periph::line_parity::odd})
      {
        for(auto const half_stops : {2u, 4u})
        {
          periph::line_format const line{.baud = baud, .parity = parity, .half_stops = half_stops};
          CAPTURE(config.bits);
          CAPTURE(config.parity);
          CAPTURE(brr);
          CAPTURE(baud);
          CAPTURE(parity);
          CAPTURE(half_stops);
          auto const host   = heard_as_host(config, brr, line, own_values);
          auto const linked = heard_as_linked(config, brr, line, own_values);
          CHECK(host == linked);
          for(std::size_t index = 0; index < host.size(); ++index)
          {
            auto const clean_word = expected_word(own_values[index], config);
            if(host[index] == heard_word{.word = clean_word, .flags = 0})
            {
              ++clean;
            }
            else
            {
              ++garbled;
            }
            flagged += host[index].flags != 0 ? 1 : 0;
          }
        }
      }
    }
  }
  CHECK(clean > 0);
  CHECK(garbled > 0);
  CHECK(flagged > 0);
  MESSAGE("clean " << clean << " garbled " << garbled << " flagged " << flagged);
}

TEST_CASE("an own-format host frame behind a gap reads as the linked frame of the same waveform")
{
  periph::line_format const line{.baud = 460'800};
  auto const                wire  = periph::frame_ps_of(line);
  std::size_t               cut   = 0;
  std::size_t               clean = 0;
  for(auto const gap :
      {0ull, 1ull, 1'000ull, 5'000'000ull, 20'000'000ull, 45'000'000ull, 70'000'000ull})
  {
    CAPTURE(gap);
    constexpr std::array<std::uint32_t, 2>  values{0xff, 0x00};
    parity_rig                              host{{}, 35, cr1_fifoen};
    auto const                              base = host.now() + 10 * us_ps;
    std::array<periph::host_frame, 2> const frames{
        {{.data = 0xff, .start_ps = base, .line = line},
         {.data = 0x00, .start_ps = base + wire + gap, .line = line}}
    };
    host.tagged(frames);
    host.advance(2000 * us_ps);
    auto const as_host = drain(host, 2);

    parity_rig linked{{}, 35, cr1_fifoen};
    auto const lbase = linked.now() + 10 * us_ps;
    linked.t.r.port("USART1").receive_at(own_linked(values[0], line, lbase), 1);
    linked.t.r.port("USART1").receive_at(own_linked(values[1], line, lbase + wire + gap), 1);
    linked.advance(2000 * us_ps);
    auto const as_linked = drain(linked, 2);
    CHECK(as_host == as_linked);
    cut += as_host.front().flags != 0 ? 1 : 0;
    clean += as_host.front().flags == 0 ? 1 : 0;
  }
  CHECK(cut > 0);
  CHECK(clean > 0);
}

TEST_CASE(
    "a 115200 device into a 444 kBd guest and a 460800 device into a 114 kBd guest read as the "
    "model samples")
{
  using heard = std::vector<heard_word>;
  periph::line_format const slow{.baud = 115'200};
  periph::line_format const fast{.baud = 460'800};
  CHECK(
      heard_as_host(
          {
  },
          9, slow, own_values)
      == heard{{0x78, isr_fe}, {0x78, isr_fe}, {0x00, isr_fe}, {0xf8, 0}, {0x00, isr_fe}});
  CHECK(
      heard_as_host(
          {
  },
          35, fast, own_values)
      == heard{
          {0x00, isr_fe | isr_ne},
          {0x01, isr_fe | isr_ne},
          {0x00, isr_fe | isr_ne},
          {0x01, isr_fe | isr_ne},
          {0xff, 0}});
  CHECK(
      heard_as_host(
          {
  },
          35, slow, own_values)
      == heard{{0x55, 0}, {0xa5, 0}, {0x00, 0}, {0xff, 0}, {0xf0, 0}});
}

TEST_CASE(
    "an own-format host frame reaches RDR at the later of its stop-bit end and the last sample")
{
  struct timing_row
  {
    std::uint32_t brr;
    std::uint32_t baud;
    std::uint64_t guest_ps;
    bool          sample_last;
  };
  for(auto const [brr, baud, guest_ps, sample_last] : std::array<timing_row, 2>{
          {{9, 115'200, 22'500'000, false}, {35, 460'800, 87'500'000, true}}
  })
  {
    CAPTURE(baud);
    periph::line_format const line{.baud = baud};
    parity_rig                p{{}, brr};
    p.box->clock = [&p] { return p.now(); };
    REQUIRE(usart1_frame(p) == guest_ps);
    auto const                              start = p.now() + 10 * us_ps;
    std::array<periph::host_frame, 1> const one{{{.data = 0xff, .start_ps = start, .line = line}}};
    p.tagged(one);
    p.advance(2000 * us_ps);
    auto const last_sample = start + 2 * guest_ps * (16 * 9 + 9) / (16 * 20);
    auto const wire_end    = start + periph::frame_ps_of(line);
    REQUIRE((last_sample > wire_end) == sample_last);
    REQUIRE(p.box->receipts.size() == 1);
    auto const due = std::max(last_sample, wire_end);
    CHECK(p.box->receipt_times[0] >= due);
    CHECK(p.box->receipt_times[0] < due + us_ps);
    CHECK(p.box->receipts[0].start.ps == start);
    CHECK(p.box->receipts[0].end.ps == wire_end);
    CHECK(p.box->receipts[0].frame_ps == periph::frame_ps_of(line));
  }
}

TEST_CASE("own-format host frames queued and in flight survive a snapshot and 1000 restores")
{
  parity_rig                      p{{}, 9, cr1_fifoen};
  std::array<host_frame, 4> const frames{
      {{.data = 0x55, .line = {.baud = 115'200}},
       {.data = 'a'},
       {.data = 0xa5, .line = {.baud = 460'800, .parity = periph::line_parity::odd}},
       {.data = 0x0f, .line = {.baud = 115'200, .half_stops = 4}}}
  };
  p.tagged(frames);
  auto&      port = p.t.r.port("USART1");
  auto const full = [&] {
    p.advance(800 * us_ps);
    return drain_rx(p);
  };
  p.advance(30 * us_ps);
  REQUIRE(port.queued() == 4);
  auto const early = p.t.r.f->target->snapshot();
  p.advance(110 * us_ps);
  REQUIRE(port.queued() == 1);
  auto const late  = p.t.r.f->target->snapshot();
  auto const first = full();
  REQUIRE(first.size() == 4);
  for(int index = 0; index < 1000; ++index)
  {
    p.t.r.f->target->restore(early);
    REQUIRE(port.queued() == 4);
  }
  CHECK(full() == first);
  p.t.r.f->target->restore(late);
  REQUIRE(port.queued() == 1);
  CHECK(full() == first);
}

namespace
{
struct heard_event
{
  bool          error{};
  std::uint32_t value{};
  std::uint64_t at{};

  friend auto operator==(heard_event const&, heard_event const&) -> bool = default;
};

constexpr std::uint32_t framing      = static_cast<std::uint32_t>(periph::uart_error::framing);
constexpr std::uint32_t parity_error = static_cast<std::uint32_t>(periph::uart_error::parity);

auto heard_by_device(parity_rig const& p) -> std::vector<heard_event>
{
  std::vector<heard_event> out;
  for(auto const& frame : p.box->sent)
  {
    out.push_back({.error = false, .value = frame.data, .at = frame.at.ps});
  }
  for(auto const& [kind, at] : p.box->line_errors)
  {
    out.push_back({.error = true, .value = static_cast<std::uint32_t>(kind), .at = at.ps});
  }
  std::ranges::sort(out, {}, &heard_event::at);
  return out;
}

auto values_of(std::vector<heard_event> const& events)
    -> std::vector<std::pair<bool, std::uint32_t>>
{
  std::vector<std::pair<bool, std::uint32_t>> out;
  for(auto const& event : events)
  {
    out.emplace_back(event.error, event.value);
  }
  return out;
}

auto back_to_back(
    std::uint32_t                  brr,
    periph::line_format const&     format,
    std::span<std::uint32_t const> values) -> std::vector<heard_event>
{
  parity_rig p{{}, brr, cr1_fifoen};
  p.box->format = format;
  for(auto const value : values)
  {
    p.t.cpu("USART1", "TDR", value);
  }
  p.advance(2000 * us_ps);
  auto const heard = heard_by_device(p);
  REQUIRE(p.box->endings.size() == values.size());
  REQUIRE(heard.size() == values.size());
  for(std::size_t index = 0; index < values.size(); ++index)
  {
    CHECK(heard[index].at == p.box->endings[index].end.ps);
  }
  return heard;
}
}

TEST_CASE("a device in another baud samples the firmware's frames at its own bit times")
{
  using pairs = std::vector<std::pair<bool, std::uint32_t>>;
  CHECK(
      values_of(back_to_back(
          35,
          {
              .baud = 460'800
  },
          own_values))
      == pairs{{true, framing}, {true, framing}, {true, framing}, {false, 0xf8}, {true, framing}});
  CHECK(
      values_of(back_to_back(
          9,
          {
              .baud = 115'200
  },
          own_values))
      == pairs{{true, framing}, {true, framing}, {true, framing}, {true, framing}, {false, 0xff}});
  CHECK(
      values_of(back_to_back(
          35,
          {
              .baud = 115'200
  },
          own_values))
      == pairs{{false, 0x55}, {false, 0xa5}, {false, 0x00}, {false, 0xff}, {false, 0xf0}});
}

TEST_CASE("a noise-only frame at the device reaches transmitted with the sampled byte")
{
  parity_rig p{{}, 35};
  p.box->format = {.baud = 64'000};
  p.send(0x55);
  CHECK(p.box->line_errors.empty());
  REQUIRE(p.box->sent.size() == 1);
  CHECK(p.box->sent[0].data == 0xf0);
  CHECK(p.box->sent[0].at.ps == p.box->endings[0].end.ps);
}

TEST_CASE("a device parity the firmware does not send reads the stop bit as the parity bit")
{
  parity_rig p{{}, 35};
  p.box->format = {.baud = 115'200, .parity = periph::line_parity::even};
  for(auto const value : {0x01u, 0x03u, 0x00u, 0x80u})
  {
    p.send(value);
  }
  using pairs = std::vector<std::pair<bool, std::uint32_t>>;
  CHECK(
      values_of(heard_by_device(p))
      == pairs{
          {false, 0x01        },
          {true,  parity_error},
          {true,  parity_error},
          {false, 0x80        }
  });
}

TEST_CASE("a break reaches the device as a break in any device format")
{
  parity_rig p{{}, 35};
  p.box->format = {.baud = 460'800};
  p.t.cpu("USART1", "RQR", 1u << 1);
  p.advance(1000 * us_ps);
  REQUIRE(p.box->sent.size() == 1);
  CHECK(p.box->sent[0].brk);
  CHECK(p.box->line_errors.empty());
}

TEST_CASE("RTS holds the next own-format host frame while RDR is full and releases it at a read")
{
  auto const                              p = flow_rig(cr3_rtse);
  std::array<periph::host_frame, 2> const frames{
      {{.data = 1, .line = {.baud = 115'200}}, {.data = 2, .line = {.baud = 115'200}}}
  };
  p->tagged(frames);
  p->advance(600 * us_ps);
  CHECK(p->t.r.port("USART1").queued() == 1);
  CHECK(p->box->receipts.size() == 1);
  CHECK(p->rdr() == 1);
  CHECK(not p->t.r.port("USART1").ready_to_receive());
  std::ignore = p->pop();
  p->advance(300 * us_ps);
  CHECK(p->t.r.port("USART1").queued() == 0);
  CHECK(p->box->receipts.size() == 2);
  CHECK(p->rdr() == 2);
}

TEST_CASE(
    "a fast own-format host frame already on the line when RDR fills overruns, the next waits")
{
  auto const                              p = flow_rig(cr3_rtse);
  std::array<periph::host_frame, 3> const frames{
      {{.data = 1, .line = {.baud = 460'800}},
       {.data = 2, .line = {.baud = 460'800}},
       {.data = 3, .line = {.baud = 460'800}}}
  };
  p->tagged(frames);
  p->advance(900 * us_ps);
  CHECK(p->box->receipts.size() == 2);
  CHECK(p->t.r.port("USART1").queued() == 1);
  CHECK((p->isr() & isr_ore) != 0);
  CHECK(not p->t.r.port("USART1").ready_to_receive());
  std::ignore = p->pop();
  p->advance(900 * us_ps);
  CHECK(p->box->receipts.size() == 3);
  CHECK(p->t.r.port("USART1").queued() == 0);
}

TEST_CASE("the received hook gives an own-format frame the word shape and frame time of its format")
{
  parity_rig p{{}, 35};
  p.box->clock = [&p] { return p.now(); };
  periph::line_format const line{
      .baud = 230'400, .parity = periph::line_parity::odd, .half_stops = 4};
  std::array<periph::host_frame, 1> const one{{{.data = 0x5a, .line = line}}};
  p.tagged(one);
  p.advance(1000 * us_ps);
  REQUIRE(p.box->receipts.size() == 1);
  auto const& frame = p.box->receipts[0];
  CHECK(frame.word_bits == 9);
  CHECK(frame.half_stops == 4);
  CHECK(frame.parity == periph::line_parity::odd);
  CHECK(frame.frame_ps == periph::frame_ps_of(line));
  CHECK(frame.data == 0x5a);
}

TEST_CASE("a line format equal to the guest's reads and arrives as the guest's own format does")
{
  struct arrival
  {
    std::uint64_t           at{};
    periph::line_frame      frame;
    std::vector<heard_word> words;
  };
  auto const run = [](periph::line_format const& line) {
    parity_rig p{{}, 40, cr1_fifoen};
    REQUIRE(usart1_frame(p) == 100'000'000);
    p.box->clock                         = [&p] { return p.now(); };
    auto const                      base = p.now() + 10 * us_ps;
    std::vector<periph::host_frame> frames;
    for(auto const value : own_values)
    {
      frames.push_back({.data = static_cast<std::uint16_t>(value), .line = line});
    }
    frames.front().start_ps = base;
    p.tagged(frames);
    p.advance(10 * us_ps + 8 * 100 * us_ps);
    REQUIRE(p.box->receipts.size() == own_values.size());
    return arrival{
        .at    = p.box->receipt_times.front(),
        .frame = p.box->receipts.front(),
        .words = drain(p, own_values.size())};
  };
  auto const guest = run({});
  auto const same  = run({.baud = 100'000});
  CHECK(same.at == guest.at);
  CHECK(same.frame == guest.frame);
  CHECK(same.words == guest.words);
  auto const off = run({.baud = 100'001});
  CHECK(off.frame.frame_ps == periph::frame_ps_of({.baud = 100'001}));
  CHECK(off.frame.frame_ps != guest.frame.frame_ps);
}

TEST_CASE("the firmware's frames reach a device whose line equals the guest's as with no line")
{
  auto const none = back_to_back(40, {}, own_values);
  auto const same = back_to_back(40, {.baud = 100'000}, own_values);
  CHECK(same == none);
  CHECK(std::ranges::none_of(same, [](heard_event const& event) { return event.error; }));
}

TEST_CASE("the U5 lock warning names RM0456 on USART1 and LPUART1")
{
  for(auto const& [unit_name, reg_name] : {
          std::pair<std::string_view, std::string_view>{"USART1",  "CR1_enabled"},
          std::pair<std::string_view, std::string_view>{"LPUART1", "CR1"        }
  })
  {
    CAPTURE(unit_name);
    locked_rig t;
    t.cpu(unit_name, reg_name, ue);
    t.cpu(unit_name, "CR2", 2u << 12);
    auto const found = std::ranges::find_if(t.logged, [](core::log_record const& record) {
      return record.message.find("written with UE 1") != std::string::npos;
    });
    REQUIRE(found != t.logged.end());
    CHECK(found->message.find("RM0456") != std::string::npos);
    CHECK(found->message.find("RM0481") == std::string::npos);
  }
}

TEST_CASE(
    "RM0456 66.8.3 and 67.7.3: ADD with UE 1 is kept on a U5 USART and LPUART whatever RE says")
{
  for(auto const& [unit_name, control1, section] : {
          std::tuple<std::string_view, std::string_view, std::string_view>{
                                                                           "USART1",  "CR1_enabled", "66.8.3"},
          std::tuple<std::string_view, std::string_view, std::string_view>{
                                                                           "LPUART1", "CR1",         "67.7.3"}
  })
  {
    CAPTURE(unit_name);
    CAPTURE(section);
    for(auto const receiver : {0u, 1u << 2})
    {
      CAPTURE(receiver);
      locked_rig t;
      t.cpu(unit_name, "CR2", 0x5Au << 24);
      t.cpu(unit_name, control1, ue | receiver);
      t.cpu(unit_name, "CR2", 0x11u << 24);
      CHECK(t.read(unit_name, "CR2") == (0x5Au << 24));
      CHECK(t.logged.size() == 1);
    }
  }
}

TEST_CASE("FIFOEN written with UE 1 is held on the USART and the LPUART, measured on an STM32U575")
{
  constexpr std::uint32_t fifoen = 1u << 29;
  locked_rig              t;
  t.cpu("USART1", "CR1_enabled", ue);
  t.cpu("USART1", "CR1_enabled", ue | fifoen);
  CHECK(t.read("USART1", "CR1_enabled") == ue);
  t.cpu("LPUART1", "CR1", ue);
  t.cpu("LPUART1", "CR1", ue | fifoen);
  CHECK(t.read("LPUART1", "CR1") == ue);
  t.cpu("LPUART1", "CR1", 0);
  t.cpu("LPUART1", "CR1", fifoen);
  t.cpu("LPUART1", "CR1", ue | fifoen);
  t.cpu("LPUART1", "CR1", ue);
  CHECK(t.read("LPUART1", "CR1") == (ue | fifoen));
}

TEST_CASE(
    "RM0456 66.8: a strict machine refuses every locked U5 write and reads the old value back")
{
  struct leg
  {
    std::string_view unit_name;
    std::string_view control1;
    std::string_view reg_name;
    std::uint32_t    value;
    std::uint32_t    enable;
  };
  for(auto const& entry : std::array<leg, 5>{
          {{"USART1", "CR1_enabled", "CR1_enabled", 1u << 12, ue},
           {"USART1", "CR1_enabled", "CR2", 2u << 12, ue},
           {"USART1", "CR1_enabled", "CR3", 1u << 15, ue},
           {"USART1", "CR1_enabled", "PRESC", 3, ue},
           {"LPUART1", "CR1", "CR2", 2u << 12, ue}}
  })
  {
    CAPTURE(entry.unit_name);
    CAPTURE(entry.reg_name);
    locked_rig t{true};
    auto const control = entry.reg_name == entry.control1;
    t.debugger(
        entry.unit_name, entry.reg_name, control ? (entry.enable | entry.value) : entry.value);
    t.debugger(
        entry.unit_name, entry.control1, control ? (entry.enable | entry.value) : entry.enable);
    auto const old = t.read(entry.unit_name, entry.reg_name);
    CHECK(t.refuses(entry.unit_name, entry.reg_name, control ? entry.enable : 0u));
    CHECK(t.read(entry.unit_name, entry.reg_name) == old);
    CHECK(t.logged.size() == 1);
  }
}

TEST_CASE("BRR written with UE 1 is stored on UART4, inferred, its own row")
{
  locked_rig t;
  t.set_bit("RCC", "RCC_APB1ENR1", 19);
  t.cpu("UART4", "BRR", 0x345);
  t.cpu("UART4", "CR1_enabled", ue);
  t.cpu("UART4", "BRR", 0x400);
  CHECK(t.read("UART4", "BRR") == 0x400);
  CHECK(t.logged.empty());
}

namespace
{
auto u5_mask(std::string_view peripheral, std::string_view reg_name, std::string_view field_name)
    -> std::uint32_t
{
  static auto const desc = u575();
  auto const        unit =
      std::ranges::find(desc.peripherals, peripheral, &popcorn::peripheral_desc::name);
  REQUIRE(unit != desc.peripherals.end());
  auto const reg_found =
      std::ranges::find(unit->registers, reg_name, &popcorn::register_desc::name);
  REQUIRE(reg_found != unit->registers.end());
  auto const bits = std::ranges::find(reg_found->fields, field_name, &popcorn::field_desc::name);
  REQUIRE(bits != reg_found->fields.end());
  return (bits->width >= 32 ? 0xFFFF'FFFFu : ((1u << bits->width) - 1u)) << bits->lsb;
}

auto records_with(locked_rig const& t, std::string_view text) -> std::ptrdiff_t
{
  return std::ranges::count_if(t.logged, [&](core::log_record const& record) {
    return record.message.find(text) != std::string::npos;
  });
}

auto claims_of(locked_rig const& t, std::string_view unit_name) -> std::vector<std::string>
{
  auto const* model = t.r.f->target->model(unit_name);
  REQUIRE(model != nullptr);
  return model->claims();
}
}

TEST_CASE("RM0456 66.8.7: GTPR written with UE 1 keeps its value on a U5 USART and logs once")
{
  locked_rig t;
  auto const gt  = u5_mask("USART1", "GTPR", "GT") & 0x0500;
  auto const psc = u5_mask("USART1", "GTPR", "PSC") & 0x03;
  t.debugger("USART1", "GTPR", gt | psc);
  t.cpu("USART1", "CR1_enabled", ue);
  t.cpu("USART1", "GTPR", 0);
  t.cpu("USART1", "GTPR", 0);
  CHECK(t.read("USART1", "GTPR") == (gt | psc));
  CHECK(records_with(t, "GTPR written with UE 1") == 1);
  t.cpu("USART1", "GTPR", 0xFFFF);
  CHECK(t.read("USART1", "GTPR") == (gt | psc));
}

TEST_CASE("RM0456 66.8.16 and 67.7.14: AUTOCR written with UE 1 keeps its fields, TECLREN is free")
{
  for(auto const unit_name : {"USART1", "LPUART1"})
  {
    CAPTURE(unit_name);
    locked_rig t;
    auto const sel   = u5_mask(unit_name, "AUTOCR", "TRIGSEL") & (5u << 19);
    auto const idle  = u5_mask(unit_name, "AUTOCR", "IDLEDIS");
    auto const teclr = u5_mask(unit_name, "AUTOCR", "TECLREN");
    auto const keep  = u5_mask(unit_name, "AUTOCR", "TRIGSEL")
                     | u5_mask(unit_name, "AUTOCR", "IDLEDIS")
                     | u5_mask(unit_name, "AUTOCR", "TRIGEN")
                     | u5_mask(unit_name, "AUTOCR", "TRIGPOL")
                     | u5_mask(unit_name, "AUTOCR", "TDN");
    t.debugger(unit_name, "AUTOCR", sel | idle);
    t.cpu(unit_name, std::string_view{unit_name} == "LPUART1" ? "CR1" : "CR1_enabled", ue);
    t.cpu(unit_name, "AUTOCR", teclr | keep);
    CHECK(t.read(unit_name, "AUTOCR") == (teclr | sel | idle));
    t.cpu(unit_name, "AUTOCR", 0);
    CHECK(t.read(unit_name, "AUTOCR") == (sel | idle));
    CHECK(records_with(t, "AUTOCR written with UE 1") == 1);
  }
}

TEST_CASE("GTPR and AUTOCR written with UE 0 are stored whole and read back")
{
  locked_rig t;
  t.cpu("USART1", "GTPR", 0x0000);
  auto const trigsel = u5_mask("USART1", "AUTOCR", "TRIGSEL") & (3u << 19);
  t.cpu("USART1", "AUTOCR", trigsel | u5_mask("USART1", "AUTOCR", "TDN"));
  CHECK(t.read("USART1", "AUTOCR") == (trigsel | u5_mask("USART1", "AUTOCR", "TDN")));
  t.cpu("USART1", "GTPR", 0x0A05);
  CHECK(t.read("USART1", "GTPR") == 0x0A05);
}

TEST_CASE("TECLREN keeps taking writes with UE 1 on a U5 USART")
{
  locked_rig t;
  auto const teclr = u5_mask("USART1", "AUTOCR", "TECLREN");
  t.debugger("USART1", "AUTOCR", teclr);
  t.cpu("USART1", "CR1_enabled", ue);
  t.cpu("USART1", "AUTOCR", 0);
  CHECK(t.read("USART1", "AUTOCR") == 0);
  t.cpu("USART1", "AUTOCR", teclr);
  CHECK(t.read("USART1", "AUTOCR") == teclr);
  CHECK(records_with(t, "AUTOCR written with UE 1") == 0);
}

TEST_CASE("setting GT, PSC or TRIGEN logs the not-modelled warning once, TRIGSEL alone does not")
{
  struct leg
  {
    std::string_view reg_name;
    std::string_view field_name;
    bool             warns;
  };
  for(auto const& entry : std::array<leg, 5>{
          {{"GTPR", "GT", true},
           {"GTPR", "PSC", true},
           {"AUTOCR", "TRIGEN", true},
           {"AUTOCR", "TRIGSEL", false},
           {"AUTOCR", "TRIGPOL", false}}
  })
  {
    CAPTURE(entry.reg_name);
    CAPTURE(entry.field_name);
    locked_rig t;
    auto const bit = u5_mask("USART1", entry.reg_name, entry.field_name)
                   & -u5_mask("USART1", entry.reg_name, entry.field_name);
    t.cpu("USART1", entry.reg_name, bit);
    CHECK(t.read("USART1", entry.reg_name) == bit);
    CHECK(records_with(t, "are not modelled") == (entry.warns ? 1 : 0));
    t.cpu("USART1", entry.reg_name, 0);
    t.cpu("USART1", entry.reg_name, bit);
    CHECK(records_with(t, "are not modelled") == (entry.warns ? 1 : 0));
  }
  locked_rig c;
  c.debugger("USART1", "GTPR", 0x0101);
  c.cpu("USART1", "GTPR", 0);
  CHECK(c.read("USART1", "GTPR") == 0);
  CHECK(records_with(c, "are not modelled") == 0);
  locked_rig other;
  other.cpu("USART1", "GTPR", 0x0001);
  other.cpu("USART1", "AUTOCR", u5_mask("USART1", "AUTOCR", "TRIGEN"));
  CHECK(records_with(other, "are not modelled") == 2);
}

TEST_CASE("a strict machine refuses GT, PSC and TRIGEN set and a locked GTPR write, old value kept")
{
  locked_rig t{true};
  auto const reset = t.read("USART1", "AUTOCR");
  CHECK(t.refuses("USART1", "GTPR", 0x0100));
  CHECK(t.read("USART1", "GTPR") == 0);
  CHECK(t.refuses("USART1", "GTPR", 0x0001));
  CHECK(t.read("USART1", "GTPR") == 0);
  auto const trigen = u5_mask("USART1", "AUTOCR", "TRIGEN");
  CHECK(t.refuses("USART1", "AUTOCR", reset | trigen));
  CHECK(t.read("USART1", "AUTOCR") == reset);
  auto const sel = u5_mask("USART1", "AUTOCR", "TRIGSEL") & (1u << 19);
  t.cpu("USART1", "AUTOCR", reset | sel);
  CHECK(t.read("USART1", "AUTOCR") == (reset | sel));
  t.debugger("USART1", "GTPR", 0x0200);
  t.debugger("USART1", "CR1_enabled", ue);
  CHECK(t.refuses("USART1", "GTPR", 0));
  CHECK(t.read("USART1", "GTPR") == 0x0200);
  CHECK(t.refuses("USART1", "AUTOCR", reset));
  CHECK(t.read("USART1", "AUTOCR") == (reset | sel));
}

TEST_CASE("RM0456 66.8: GTPR and AUTOCR are claimed where the description has them")
{
  locked_rig t;
  auto const has = [&](std::string_view unit_name, std::string_view reg_name) {
    auto const claimed = claims_of(t, unit_name);
    return std::ranges::contains(claimed, std::string{reg_name});
  };
  CHECK(has("USART1", "GTPR"));
  CHECK(has("USART1", "AUTOCR"));
  CHECK(has("UART4", "GTPR"));
  CHECK(has("UART4", "AUTOCR"));
  CHECK(has("LPUART1", "AUTOCR"));
  CHECK_FALSE(has("LPUART1", "GTPR"));
}

TEST_CASE("GTPR and AUTOCR survive a save and a load")
{
  locked_rig t;
  t.debugger("USART1", "GTPR", 0x0A05);
  t.debugger("USART1", "AUTOCR", 0x8008'0007);
  auto const saved = t.r.f->target->snapshot();
  t.debugger("USART1", "GTPR", 0);
  t.debugger("USART1", "AUTOCR", 0);
  t.r.f->target->restore(saved);
  CHECK(t.read("USART1", "GTPR") == 0x0A05);
  CHECK(t.read("USART1", "AUTOCR") == 0x8008'0007);
}

TEST_CASE("CPU accesses to the claimed GTPR and AUTOCR are not in the unmodelled report")
{
  locked_rig t;
  t.r.f->target->enable_coverage({}, true);
  auto* const probe = t.r.f->model_of<bus_probe>("DAC1");
  REQUIRE(probe != nullptr);
  for(auto const* unit_name : {"USART1", "UART4"})
  {
    for(auto const* reg_name : {"GTPR", "AUTOCR"})
    {
      auto const at = address_of(*t.r.f, unit_name, reg_name);
      REQUIRE(probe->context.services.read(at, 4, popcorn::initiator::cpu).has_value());
      REQUIRE(probe->context.services.write(at, 4, 0, popcorn::initiator::cpu).has_value());
    }
  }
  CHECK(t.r.f->target->coverage().unmodelled.empty());
}

TEST_CASE("RM0456 66.8.7 and 66.8.16: a reset restores GTPR to 0 and AUTOCR to 0x80000000")
{
  locked_rig t;
  t.cpu("USART1", "GTPR", 0x0A05);
  t.cpu("USART1", "AUTOCR", 0x0008'0007);
  CHECK(t.read("USART1", "GTPR") == 0x0A05);
  t.r.f->target->reset();
  CHECK(t.read("USART1", "GTPR") == 0);
  CHECK(t.read("USART1", "AUTOCR") == 0x8000'0000);
}

TEST_CASE("RM0456 67.7: the LPUART of the STM32U535 and STM32U545 binds the register views")
{
  namespace stm32 = popcorn::periph::stm32;
  for(auto const part : {"STM32U535CETx", "STM32U545RETx", "STM32U575QGIx", "STM32U5A5AJHx"})
  {
    auto const* row =
        stm32::select_in(stm32::usart_rows(), "LPUART", "sci3_v1_U5", part, "LPUART1");
    REQUIRE(row != nullptr);
    auto const views = std::string_view{part}.starts_with("STM32U535")
                    or std::string_view{part}.starts_with("STM32U545");
    CHECK(row->variant == (views ? "u535_u545_lpuart" : "u5_lpuart"));
  }
}

namespace
{
constexpr std::uint32_t cr3_dmar = 1u << 6;
constexpr std::uint32_t cr3_ddre = 1u << 13;

struct error_case
{
  uart_error    error{};
  line_config   config{};
  std::uint32_t flag{};
};

constexpr line_config even9{.bits = 9, .parity = periph::line_parity::even};

constexpr std::array<error_case, 3> error_cases{
    {{uart_error::framing, {}, isr_fe},
     {uart_error::noise, {}, isr_ne},
     {uart_error::parity, even9, isr_pe}}
};

auto ddre_rig(line_config config, std::uint32_t cr3, std::uint32_t extra = 0)
    -> std::unique_ptr<parity_rig>
{
  auto p = std::make_unique<parity_rig>(config, 35, extra);
  p->t.cpu("USART1", "CR1_enabled", 0);
  p->t.cpu("USART1", "CR3", cr3);
  p->t.cpu("USART1", "CR1_enabled", cr1_of(config) | extra);
  return p;
}

auto word_of(error_case const& one, std::uint16_t data) -> std::uint32_t
{
  auto const word = expected_word(data, one.config);
  return one.error == uart_error::parity ? word ^ 0x100u : word;
}

void after(parity_rig const& p, std::uint64_t frame, std::uint64_t halves)
{
  p.advance(halves * frame / 2 + frame / 20);
}

struct dma_rig
{
  rig r{"rx_dma_list"};

  dma_rig(bool fifo, bool ddre)
  {
    REQUIRE(r.f->run_to_stop().reason == stop_reason::user);
    r.f->target->hold_core(true);
    field("CR1_enabled", "FIFOEN", fifo ? 1u : 0u);
    field("CR3", "DDRE", ddre ? 1u : 0u);
  }

  void field(std::string_view reg, std::string_view name, std::uint32_t value) const
  {
    auto const& regs  = r.f->target->peripheral("USART2");
    auto const  found = popcorn::find_register(regs.description(), reg);
    REQUIRE(found != nullptr);
    auto const bits = std::ranges::find(found->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != found->fields.end());
    auto const mask = ((std::uint32_t{1} << bits->width) - 1u) << bits->lsb;
    auto const word = (regs.peek(found->offset) & ~mask) | ((value << bits->lsb) & mask);
    REQUIRE(r.f->target->mem().write(regs.description().base + found->offset, 4, word).has_value());
  }

  void write(std::string_view reg, std::uint32_t value) const
  {
    REQUIRE(r.f->target->mem().write(address_of(*r.f, "USART2", reg), 4, value).has_value());
  }

  void send(std::vector<host_frame> frames) const
  {
    r.port("USART2").receive_frames(frames);
  }

  void run(std::uint64_t halves) const
  {
    run_for(*r.f, halves * frame_115200 / 2 + frame_115200 / 20);
  }

  void freeze(bool on) const
  {
    r.f->target->hold_core(false);
    popcorn::testing::set_debug_freeze(*r.f, "DBG_GPDMA3_STOP", on);
    r.f->target->hold_core(true);
  }

  [[nodiscard]] auto cpu_read() const -> std::uint32_t
  {
    auto* const probe = r.f->model_of<bus_probe>("DAC1");
    REQUIRE(probe != nullptr);
    auto const word =
        probe->context.services.read(address_of(*r.f, "USART2", "RDR"), 4, popcorn::initiator::cpu);
    REQUIRE(word.has_value());
    return static_cast<std::uint32_t>(*word);
  }

  [[nodiscard]] auto isr(std::string_view name) const -> std::uint32_t
  {
    return usart_isr(*r.f, "USART2", name);
  }

  [[nodiscard]] auto moved() const -> std::uint32_t
  {
    return 16u - r.f->field("GPDMA1", "GPDMA_C3BR1", "BNDT");
  }

  [[nodiscard]] auto ring(std::size_t count) const -> std::vector<std::uint32_t>
  {
    auto all = ring_bytes(*r.f);
    all.resize(count);
    return all;
  }
};

}

TEST_CASE("with DDRE 0 and DMAR 1 an errored byte sets its flag at the frame end and is dropped")
{
  for(auto const fifo : {false, true})
  {
    for(auto const& one : error_cases)
    {
      CAPTURE(fifo);
      CAPTURE(one.error);
      auto const                      p = ddre_rig(one.config, cr3_dmar, fifo ? cr1_fifoen : 0u);
      auto const                      frame = usart1_frame(*p);
      std::array<host_frame, 3> const frames{
          {{.data = 'B', .error = one.error}, {.data = 'C'}, {.data = 'D'}}
      };
      p->tagged(frames);
      after(*p, frame, 3);
      CHECK((p->isr() & isr_errors) == one.flag);
      CHECK((p->isr() & isr_rxfne) == 0);
      CHECK((p->isr() & isr_ore) == 0);
      CHECK(p->rdr() == 0);
      after(*p, frame, 2);
      CHECK((p->isr() & isr_rxfne) != 0);
      CHECK((p->isr() & isr_ore) == 0);
      CHECK(p->rdr() == expected_word('C', one.config));
    }
    auto const                      p     = ddre_rig({}, cr3_dmar, fifo ? cr1_fifoen : 0u);
    auto const                      frame = usart1_frame(*p);
    std::array<host_frame, 2> const control{
        {{.data = 'B'}, {.data = 'C'}}
    };
    p->tagged(control);
    after(*p, frame, 3);
    CHECK((p->isr() & isr_rxfne) != 0);
    CHECK(p->rdr() == 'B');
  }
}

TEST_CASE("with DDRE 0 and DMAR 1 a break sets FE at its stop sample and is dropped")
{
  for(auto const fifo : {false, true})
  {
    CAPTURE(fifo);
    auto const                      p     = ddre_rig({}, cr3_dmar, fifo ? cr1_fifoen : 0u);
    auto const                      frame = usart1_frame(*p);
    std::array<host_frame, 2> const frames{
        {{.kind = frame_kind::brk}, {.data = 'C'}}
    };
    p->tagged(frames);
    after(*p, frame, 3);
    CHECK((p->isr() & isr_errors) == isr_fe);
    CHECK((p->isr() & isr_rxfne) == 0);
    after(*p, frame, 8);
    CHECK(p->rdr() == 'C');
  }
}

TEST_CASE("with DMAR 0 an errored byte is delivered with its flag and RXNE, DDRE 0 and 1")
{
  for(auto const ddre : {false, true})
  {
    for(auto const fifo : {false, true})
    {
      for(auto const& one : error_cases)
      {
        CAPTURE(ddre);
        CAPTURE(fifo);
        CAPTURE(one.error);
        auto const p     = ddre_rig(one.config, ddre ? cr3_ddre : 0u, fifo ? cr1_fifoen : 0u);
        auto const frame = usart1_frame(*p);
        std::array<host_frame, 1> const frames{{{.data = 'B', .error = one.error}}};
        p->tagged(frames);
        after(*p, frame, 3);
        CHECK((p->isr() & isr_errors) == one.flag);
        CHECK((p->isr() & isr_rxfne) != 0);
        CHECK(p->rdr() == word_of(one, 'B'));
      }
      auto const p     = ddre_rig({}, ddre ? cr3_ddre : 0u, fifo ? cr1_fifoen : 0u);
      auto const frame = usart1_frame(*p);
      std::array<host_frame, 1> const frames{{{.kind = frame_kind::brk}}};
      p->tagged(frames);
      after(*p, frame, 3);
      CHECK((p->isr() & isr_errors) == isr_fe);
      CHECK((p->isr() & isr_rxfne) != 0);
      CHECK(p->rdr() == 0);
    }
  }
}

TEST_CASE("with DDRE 1 and DMAR 1 an errored byte is delivered, in a queue it reads in order")
{
  for(auto const& one : error_cases)
  {
    CAPTURE(one.error);
    auto const                      off   = ddre_rig(one.config, cr3_dmar | cr3_ddre);
    auto const                      frame = usart1_frame(*off);
    std::array<host_frame, 2> const two{
        {{.data = 'B', .error = one.error}, {.data = 'C'}}
    };
    off->tagged(two);
    after(*off, frame, 5);
    CHECK((off->isr() & isr_errors) == one.flag);
    CHECK((off->isr() & isr_rxfne) != 0);
    CHECK((off->isr() & isr_ore) != 0);
    CHECK(off->rdr() == word_of(one, 'B'));

    auto const                      on = ddre_rig(one.config, cr3_dmar | cr3_ddre, cr1_fifoen);
    std::array<host_frame, 3> const three{
        {{.data = 'B', .error = one.error}, {.data = 'C'}, {.data = 'D'}}
    };
    on->tagged(three);
    after(*on, frame, 8);
    CHECK((on->isr() & isr_errors) == one.flag);
    CHECK((on->isr() & isr_ore) == 0);
    CHECK(on->pop() == word_of(one, 'B'));
    CHECK(on->pop() == expected_word('C', one.config));
    CHECK(on->pop() == expected_word('D', one.config));
  }
}

TEST_CASE("a dropped byte holds a FIFO slot for RXFF and RTS and sets its flag at the head")
{
  for(auto const clean : {7u, 8u})
  {
    CAPTURE(clean);
    auto const              p     = ddre_rig({}, cr3_dmar | cr3_rtse, cr1_fifoen);
    auto&                   port  = p->t.r.port("USART1");
    auto const              frame = usart1_frame(*p);
    std::vector<host_frame> frames;
    for(std::uint16_t index = 0; index < clean; ++index)
    {
      frames.push_back({.data = static_cast<std::uint16_t>('a' + index)});
    }
    frames.push_back({.data = 'E', .error = uart_error::framing});
    p->tagged(frames);
    after(*p, frame, 2 * clean + 3);
    CHECK((p->isr() & isr_fe) == 0);
    CHECK((p->isr() & isr_ore) == 0);
    CHECK(((p->isr() & isr_rxff) != 0) == (clean == 8));
    CHECK(port.ready_to_receive() == (clean == 7));
    for(std::uint16_t index = 0; index + 1u < clean; ++index)
    {
      CHECK(p->pop() == 'a' + index);
      CHECK((p->isr() & isr_fe) == 0);
    }
    CHECK(p->pop() == 'a' + (clean - 1));
    CHECK((p->isr() & isr_fe) != 0);
    CHECK((p->isr() & isr_rxfne) == 0);
    CHECK((p->isr() & isr_rxff) == 0);
    CHECK(port.ready_to_receive());
  }
}

TEST_CASE("a queued errored byte raises its flag when it reaches RDR, dropped or not")
{
  for(auto const dmar : {false, true})
  {
    for(auto const ddre : {false, true})
    {
      CAPTURE(dmar);
      CAPTURE(ddre);
      auto const p     = ddre_rig({}, (dmar ? cr3_dmar : 0u) | (ddre ? cr3_ddre : 0u), cr1_fifoen);
      auto const frame = usart1_frame(*p);
      std::array<host_frame, 4> const frames{
          {{.data = 'A'},
           {.data = 'B'},
           {.data = 'E', .error = uart_error::framing},
           {.data = 'C'}}
      };
      p->tagged(frames);
      after(*p, frame, 9);
      CHECK((p->isr() & isr_errors) == 0);
      CHECK(p->pop() == 'A');
      CHECK((p->isr() & isr_errors) == 0);
      CHECK(p->pop() == 'B');
      CHECK((p->isr() & isr_fe) != 0);
      if(dmar and not ddre)
      {
        CHECK(p->rdr() == 'C');
        CHECK(p->pop() == 'C');
        CHECK((p->isr() & isr_rxfne) == 0);
      }
      else
      {
        CHECK(p->pop() == 'E');
        CHECK(p->pop() == 'C');
        CHECK((p->isr() & isr_rxfne) == 0);
      }
    }
  }
}

TEST_CASE("a frame finding the receiver full sets ORE and no flag, dropped or not")
{
  for(auto const ddre : {false, true})
  {
    CAPTURE(ddre);
    for(auto const& one : error_cases)
    {
      CAPTURE(one.error);
      auto const                      cr3   = cr3_dmar | (ddre ? cr3_ddre : 0u);
      auto const                      off   = ddre_rig(one.config, cr3);
      auto const                      frame = usart1_frame(*off);
      std::array<host_frame, 2> const lost{
          {{.data = 'A'}, {.data = 'B', .error = one.error}}
      };
      off->tagged(lost);
      after(*off, frame, 5);
      CHECK((off->isr() & isr_ore) != 0);
      CHECK((off->isr() & isr_errors) == 0);
      CHECK(off->rdr() == expected_word('A', one.config));

      auto const              on = ddre_rig(one.config, cr3, cr1_fifoen);
      std::vector<host_frame> nine;
      for(std::uint16_t index = 0; index < 9; ++index)
      {
        nine.push_back({.data = static_cast<std::uint16_t>('a' + index)});
      }
      nine.push_back({.data = 'E', .error = one.error});
      on->tagged(nine);
      after(*on, frame, 24);
      CHECK((on->isr() & isr_ore) != 0);
      CHECK((on->isr() & isr_errors) == 0);
      CHECK((on->isr() & isr_rxff) != 0);
      for(std::uint16_t index = 0; index < 9; ++index)
      {
        CHECK(on->pop() == expected_word(static_cast<std::uint16_t>('a' + index), one.config));
      }
      CHECK((on->isr() & isr_rxfne) == 0);
    }
  }
}

TEST_CASE("eight clean bytes, a dropped byte and a clean one overrun, the flag follows the head")
{
  for(auto const ddre : {false, true})
  {
    CAPTURE(ddre);
    auto const              p     = ddre_rig({}, cr3_dmar | (ddre ? cr3_ddre : 0u), cr1_fifoen);
    auto const              frame = usart1_frame(*p);
    std::vector<host_frame> frames;
    for(std::uint16_t index = 0; index < 8; ++index)
    {
      frames.push_back({.data = static_cast<std::uint16_t>('a' + index)});
    }
    frames.push_back({.data = 'E', .error = uart_error::framing});
    frames.push_back({.data = 'C'});
    p->tagged(frames);
    after(*p, frame, 24);
    CHECK((p->isr() & isr_rxff) != 0);
    CHECK((p->isr() & isr_ore) != 0);
    CHECK((p->isr() & isr_fe) == 0);
    for(std::uint16_t index = 0; index < 8; ++index)
    {
      CHECK(p->pop() == 'a' + index);
    }
    CHECK((p->isr() & isr_fe) != 0);
    CHECK(((p->isr() & isr_rxfne) != 0) == ddre);
  }
}

TEST_CASE("IDLE sets after a dropped byte though RXNE never rose")
{
  auto const p     = ddre_rig({}, cr3_dmar);
  auto const frame = usart1_frame(*p);
  p->t.cpu("USART1", "ICR", icr_idlecf);
  std::array<host_frame, 1> const frames{{{.data = 'E', .error = uart_error::framing}}};
  p->tagged(frames);
  after(*p, frame, 5);
  CHECK((p->isr() & isr_rxfne) == 0);
  CHECK((p->isr() & isr_fe) != 0);
  CHECK((p->isr() & isr_idle) != 0);
}

TEST_CASE(
    "every receive source drops an errored byte with DDRE 0 and DMAR 1 and delivers it with DMAR 0")
{
  periph::line_format const slow{.baud = 57'600};
  auto const                noisy = [] {
    parity_rig a{{}, 39};
    a.send(0x55);
    REQUIRE(a.box->posts.size() == 1);
    return a.box->posts[0].frame;
  }();
  struct source
  {
    std::string                                           name;
    std::function<void(parity_rig const&, std::uint64_t)> feed;
    std::uint32_t                                         flag;
  };
  std::vector<source> const sources{
      {"sampled host frame",
       [&](parity_rig const& p, std::uint64_t) {
         std::array<host_frame, 1> const one{{{.data = 0x00, .line = slow}}};
         p.tagged(one);
         p.advance(10 * periph::frame_ps_of(slow));
       },                             isr_fe         },
      {"linked frame sampled with noise",
       [&](parity_rig const& p, std::uint64_t) { p.linked(noisy); }, isr_fe | isr_ne},
      {"held line",
       [&](parity_rig const& p, std::uint64_t frame) {
         auto const from = p.now() + 10 * us_ps;
         p.t.r.port("USART1").hold_line(vtime{from}, 1);
         p.t.r.port("USART1").release_line(vtime{from + 3 * frame}, 1);
         p.advance(10 * us_ps + 3 * frame + 2 * frame);
       },                             isr_fe         },
  };
  for(auto const& one : sources)
  {
    for(auto const dmar : {false, true})
    {
      CAPTURE(one.name);
      CAPTURE(dmar);
      auto const p = ddre_rig({}, dmar ? cr3_dmar : 0u);
      one.feed(*p, usart1_frame(*p));
      CHECK((p->isr() & isr_errors) == one.flag);
      CHECK(((p->isr() & isr_rxfne) != 0) == not dmar);
      CHECK(((p->isr() & isr_ore) != 0) == false);
    }
  }
}

TEST_CASE("a queue with a dropped byte survives a snapshot and 100 restores")
{
  auto const                      p     = ddre_rig({}, cr3_dmar, cr1_fifoen);
  auto const                      frame = usart1_frame(*p);
  std::array<host_frame, 4> const frames{
      {{.data = 'A'}, {.data = 'B'}, {.data = 'E', .error = uart_error::framing}, {.data = 'C'}}
  };
  p->tagged(frames);
  after(*p, frame, 9);
  auto const                 saved = p->t.r.f->target->snapshot();
  std::vector<rx_view> const expected{
      {.word = 'A', .errors = 0     },
      {.word = 'B', .errors = 0     },
      {.word = 'C', .errors = isr_fe}
  };
  CHECK(drain_rx(*p) == expected);
  p->t.r.f->target->restore(saved);
  CHECK(drain_rx(*p) == expected);

  for(int index = 0; index < 100; ++index)
  {
    p->t.r.f->target->restore(saved);
    CHECK(drain_rx(*p) == expected);
  }
}

TEST_CASE("a description without CR3.DDRE throws config_error naming the field")
{
  auto desc   = u575();
  auto erased = std::size_t{0};
  for(auto& unit : desc.peripherals)
  {
    if(not(unit.name.starts_with("USART")
           or unit.name.starts_with("UART")
           or unit.name.starts_with("LPUART")))
    {
      continue;
    }
    for(auto& reg : unit.registers)
    {
      if(reg.name == "CR3")
      {
        erased += std::erase_if(
            reg.fields, [](popcorn::field_desc const& one) { return one.name == "DDRE"; });
      }
    }
  }
  REQUIRE(erased >= 5);
  stm32::board board{};
  auto         options = popcorn::testing::stm32_options();
  options.models       = stm32::factories(board, desc);
  CHECK_THROWS_WITH_AS(
      stm32_fixture(desc, "usart_ll", std::move(options)), doctest::Contains("DDRE"),
      popcorn::config_error);
}

TEST_CASE("with DDRE 0 and DMAR 1 a GPDMA ring skips an errored byte and takes the next ones")
{
  for(auto const fifo : {false, true})
  {
    for(auto const error : {uart_error::framing, uart_error::noise})
    {
      CAPTURE(fifo);
      CAPTURE(error);
      dma_rig d{fifo, false};
      d.send({
          {.data = 0x41},
          {.data = 0x55, .error = error},
          {.data = 0x43},
          {.data = 0x44}
      });
      d.run(9);
      CHECK(d.ring(4) == std::vector<std::uint32_t>{0x41, 0x43, 0x44, 0});
      CHECK(d.moved() == 3);
      CHECK(d.isr("RXFNE") == 0);
      CHECK(d.isr("ORE") == 0);
      CHECK((d.isr("FE") | d.isr("NE")) == 1);
    }
    dma_rig control{fifo, false};
    control.send({{.data = 0x41}, {.data = 0x55}, {.data = 0x43}, {.data = 0x44}});
    control.run(9);
    CHECK(control.ring(4) == std::vector<std::uint32_t>{0x41, 0x55, 0x43, 0x44});
  }
}

TEST_CASE("with DDRE 1 the DMA request waits for the flag, the clear then moves the byte")
{
  struct release
  {
    char const* name;
  };
  dma_rig d{false, true};
  d.send({
      {.data = 0x41},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x43}
  });
  d.run(7);
  CHECK(d.ring(3) == std::vector<std::uint32_t>{0x41, 0, 0});
  CHECK(d.moved() == 1);
  CHECK(d.isr("RXFNE") == 1);
  CHECK(d.isr("FE") == 1);
  CHECK(d.isr("ORE") == 1);
  d.write("ICR", icr_errors);
  d.run(1);
  CHECK(d.ring(3) == std::vector<std::uint32_t>{0x41, 0x55, 0});
  CHECK(d.isr("RXFNE") == 0);
  d.send({{.data = 0x44}});
  d.run(3);
  CHECK(d.ring(3) == std::vector<std::uint32_t>{0x41, 0x55, 0x44});
}

TEST_CASE("with DDRE 1 a CPU read before the clear consumes the byte, a flush discards it")
{
  for(auto const flush : {false, true})
  {
    CAPTURE(flush);
    dma_rig d{false, true};
    d.send({
        {.data = 0x41},
        {.data = 0x55, .error = uart_error::framing}
    });
    d.run(5);
    REQUIRE(d.moved() == 1);
    REQUIRE(d.isr("RXFNE") == 1);
    if(flush)
    {
      d.write("RQR", rqr_rxfrq);
    }
    else
    {
      CHECK(d.cpu_read() == 0x55);
    }
    d.write("ICR", icr_errors);
    d.run(2);
    CHECK(d.moved() == 1);
    CHECK(d.ring(2) == std::vector<std::uint32_t>{0x41, 0});
  }
}

TEST_CASE("with DDRE 1 DMAR 0 across the clear keeps the byte until DMAR returns")
{
  dma_rig d{false, true};
  d.send({
      {.data = 0x41},
      {.data = 0x55, .error = uart_error::framing}
  });
  d.run(5);
  REQUIRE(d.moved() == 1);
  d.field("CR3", "DMAR", 0);
  d.write("ICR", icr_errors);
  d.run(2);
  CHECK(d.moved() == 1);
  CHECK(d.isr("RXFNE") == 1);
  d.field("CR3", "DMAR", 1);
  d.run(1);
  CHECK(d.ring(2) == std::vector<std::uint32_t>{0x41, 0x55});
}

TEST_CASE("a byte received with DMAR 0 moves when DMAR rises with DDRE 0, and waits with DDRE 1")
{
  for(auto const ddre : {false, true})
  {
    CAPTURE(ddre);
    dma_rig d{false, ddre};
    d.field("CR3", "DMAR", 0);
    d.send({
        {.data = 0x55, .error = uart_error::framing}
    });
    d.run(3);
    CHECK(d.isr("RXFNE") == 1);
    CHECK(d.isr("FE") == 1);
    CHECK(d.moved() == 0);
    d.field("CR3", "DMAR", 1);
    d.run(1);
    CHECK(d.moved() == (ddre ? 0u : 1u));
    CHECK(d.isr("FE") == 1);
    if(ddre)
    {
      d.write("ICR", icr_errors);
      d.run(1);
      CHECK(d.moved() == 1);
    }
  }
}

TEST_CASE("a queued DDRE 0 dropped byte is skipped at the head and the byte behind it moves")
{
  dma_rig d{true, false};
  d.freeze(true);
  d.send({
      {.data = 0x41},
      {.data = 0x42},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x43}
  });
  d.run(9);
  CHECK(d.moved() == 0);
  CHECK(d.isr("FE") == 0);
  d.freeze(false);
  d.run(3);
  CHECK(d.ring(4) == std::vector<std::uint32_t>{0x41, 0x42, 0x43, 0});
  CHECK(d.isr("FE") == 1);
  CHECK(d.isr("RXFNE") == 0);
}

TEST_CASE(
    "with DDRE 1 an errored byte reaching the head by a DMA read is moved, the next is masked")
{
  dma_rig d{true, true};
  d.freeze(true);
  d.send({
      {.data = 0x41},
      {.data = 0x42},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x43}
  });
  d.run(9);
  CHECK(d.moved() == 0);
  d.freeze(false);
  d.run(3);
  CHECK(d.ring(4) == std::vector<std::uint32_t>{0x41, 0x42, 0x55, 0});
  CHECK(d.isr("FE") == 1);
  CHECK(d.isr("RXFNE") == 1);
  d.write("ICR", icr_errors);
  d.run(1);
  CHECK(d.ring(4) == std::vector<std::uint32_t>{0x41, 0x42, 0x55, 0x43});
}

TEST_CASE("a poke of ISR or CR3 refreshes the DMA request without a write handler")
{
  auto const poke = [](dma_rig const& d, std::string_view reg, std::string_view name,
                       std::uint32_t value) {
    auto&      unit  = d.r.f->target->peripheral("USART2");
    auto const found = popcorn::find_register(unit.description(), reg);
    REQUIRE(found != nullptr);
    auto const bits = std::ranges::find(found->fields, name, &popcorn::field_desc::name);
    REQUIRE(bits != found->fields.end());
    auto const mask = ((std::uint32_t{1} << bits->width) - 1u) << bits->lsb;
    unit.poke(found->offset, (unit.peek(found->offset) & ~mask) | ((value << bits->lsb) & mask));
    auto* const owner = d.r.f->target->model("USART2");
    REQUIRE(owner != nullptr);
    owner->on_poked(found->offset);
  };
  for(auto const clears_flag : {true, false})
  {
    CAPTURE(clears_flag);
    dma_rig d{false, true};
    d.send({
        {.data = 0x55, .error = uart_error::framing}
    });
    d.run(3);
    REQUIRE(d.moved() == 0);
    REQUIRE(d.isr("FE") == 1);
    if(clears_flag)
    {
      poke(d, "ISR_enabled", "FE", 0);
    }
    else
    {
      poke(d, "CR3", "DDRE", 0);
    }
    run_for(*d.r.f, frame_115200 / 4);
    CHECK(d.moved() == 1);
    CHECK(d.ring(1) == std::vector<std::uint32_t>{0x55});
  }
}

TEST_CASE("RXFT counts a queued dropped byte, RXFRQ or UE 0 then 1 discards it without its flag")
{
  for(auto const flush : {true, false})
  {
    CAPTURE(flush);
    auto const                      p     = ddre_rig({}, cr3_dmar | (1u << 25), cr1_fifoen);
    auto const                      frame = usart1_frame(*p);
    std::array<host_frame, 2> const frames{
        {{.data = 'A'}, {.data = 'E', .error = uart_error::framing}}
    };
    p->tagged(frames);
    after(*p, frame, 1);
    CHECK(p->t.r.f->field("USART1", "ISR_enabled", "RXFT") == 0);
    after(*p, frame, 3);
    CHECK(p->t.r.f->field("USART1", "ISR_enabled", "RXFT") == 1);
    if(flush)
    {
      p->t.cpu("USART1", "RQR", rqr_rxfrq);
    }
    else
    {
      p->t.cpu("USART1", "CR1_enabled", 0);
      p->t.cpu("USART1", "CR1_enabled", cr1_of({}) | cr1_fifoen);
    }
    CHECK((p->isr() & isr_rxfne) == 0);
    CHECK((p->isr() & isr_errors) == 0);
    CHECK(p->t.r.f->field("USART1", "ISR_enabled", "RXFT") == 0);
  }
}

TEST_CASE("a byte received with DMAR 0 behind older bytes is delivered when DMAR rises before it")
{
  auto const                      p     = ddre_rig({}, 0, cr1_fifoen);
  auto const                      frame = usart1_frame(*p);
  std::array<host_frame, 2> const frames{
      {{.data = 'A'}, {.data = 'E', .error = uart_error::framing}}
  };
  p->tagged(frames);
  after(*p, frame, 5);
  p->t.cpu("USART1", "CR3", cr3_dmar);
  CHECK(p->pop() == 'A');
  CHECK((p->isr() & isr_fe) != 0);
  CHECK((p->isr() & isr_rxfne) != 0);
  CHECK(p->rdr() == 'E');
}

TEST_CASE("consecutive dropped bytes behind an older one raise their flags together at the head")
{
  auto const                      p     = ddre_rig({}, cr3_dmar, cr1_fifoen);
  auto const                      frame = usart1_frame(*p);
  std::array<host_frame, 4> const frames{
      {{.data = 'A'},
       {.data = 'E', .error = uart_error::framing},
       {.data = 'F', .error = uart_error::noise},
       {.data = 'C'}}
  };
  p->tagged(frames);
  after(*p, frame, 9);
  CHECK((p->isr() & isr_errors) == 0);
  CHECK(p->pop() == 'A');
  CHECK((p->isr() & isr_errors) == (isr_fe | isr_ne));
  CHECK(p->rdr() == 'C');
}

TEST_CASE("each of FE, NE and PE alone masks the DDRE 1 request, a poke clearing it releases it")
{
  for(std::string_view const flag : {"FE", "NE", "PE"})
  {
    CAPTURE(flag);
    dma_rig d{false, true};
    d.freeze(true);
    d.send({{.data = 0x41}});
    d.run(3);
    REQUIRE(d.isr("RXFNE") == 1);
    auto const poke = [&](std::uint32_t value) {
      auto&      unit  = d.r.f->target->peripheral("USART2");
      auto const found = popcorn::find_register(unit.description(), "ISR_enabled");
      REQUIRE(found != nullptr);
      auto const bits = std::ranges::find(found->fields, flag, &popcorn::field_desc::name);
      REQUIRE(bits != found->fields.end());
      unit.poke(
          found->offset, (unit.peek(found->offset) & ~(1u << bits->lsb)) | (value << bits->lsb));
      d.r.f->target->model("USART2")->on_poked(found->offset);
    };
    poke(1);
    d.freeze(false);
    d.run(3);
    CHECK(d.moved() == 0);
    poke(0);
    d.run(2);
    CHECK(d.moved() == 1);
  }
}

TEST_CASE("a DMA grant survives a snapshot taken between the read that raised it and the next")
{
  dma_rig d{true, true};
  d.freeze(true);
  d.send({
      {.data = 0x41},
      {.data = 0x42},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x43}
  });
  d.run(9);
  d.freeze(false);
  auto const stopped = d.r.f->run_to_stop(
      {.max_instructions = icount{1'000'000}, .stop_when = [&] { return d.moved() == 2; }});
  REQUIRE(stopped.reason == stop_reason::user);
  auto const saved = d.r.f->target->snapshot();
  d.r.f->target->restore(saved);
  d.write("ICR", 0);
  d.run(3);
  CHECK(d.ring(4) == std::vector<std::uint32_t>{0x41, 0x42, 0x55, 0});
  CHECK(d.isr("FE") == 1);
  CHECK(d.isr("RXFNE") == 1);
}

TEST_CASE("inferred: a CPU read that brings an errored byte to RDR grants no DMA read")
{
  dma_rig d{true, true};
  d.freeze(true);
  d.send({
      {.data = 0x41},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x43}
  });
  d.run(7);
  REQUIRE(d.cpu_read() == 0x41);
  d.freeze(false);
  d.run(3);
  CHECK(d.moved() == 0);
  CHECK(d.isr("FE") == 1);
  d.write("ICR", icr_errors);
  d.run(3);
  CHECK(d.ring(2) == std::vector<std::uint32_t>{0x55, 0x43});
}

TEST_CASE(
    "LPUART1 drops an errored byte with DDRE 0 and DMAR 1, delivers it otherwise, FIFO off and on")
{
  struct mode
  {
    std::uint32_t cr3{};
    bool          delivered{};
  };
  for(auto const fifo : {false, true})
  {
    for(auto const& [cr3, delivered] : {
            mode{cr3_dmar,            false},
            mode{0u,                  true },
            mode{cr3_dmar | cr3_ddre, true }
    })
    {
      CAPTURE(fifo);
      CAPTURE(cr3);
      locked_rig t;
      t.cpu("LPUART1", "CR1", 0);
      t.cpu("LPUART1", "BRR", lpuart_brr);
      t.cpu("LPUART1", "CR3", cr3);
      t.cpu("LPUART1", "CR1", lpuart_cr1 | (fifo ? cr1_fifoen : 0u));
      auto const                      frame = frame_of(*t.r.f, "LPUART1", 4'000'000, true);
      auto const                      stop  = [&](std::uint64_t ps) { run_for(*t.r.f, ps); };
      std::array<host_frame, 2> const frames{
          {{.data = 0x55, .error = uart_error::framing}, {.data = 'C'}}
      };
      t.r.port("LPUART1").receive_frames(frames);
      stop(frame + frame / 2);
      CHECK((t.read("LPUART1", "ISR") & isr_fe) != 0);
      CHECK(((t.read("LPUART1", "ISR") & isr_rxfne) != 0) == delivered);
      CHECK((t.read("LPUART1", "ISR") & isr_ore) == 0);
      stop(frame);
      CHECK(lpuart_pop(t) == (delivered ? 0x55u : 'C'));
    }
  }
}

namespace
{
constexpr std::uint32_t icr_fecf = 1u << 1;
constexpr std::uint32_t icr_necf = 1u << 2;

auto grant_rig(std::vector<host_frame> frames, bool parity = false) -> std::unique_ptr<dma_rig>
{
  auto d = std::make_unique<dma_rig>(true, true);
  if(parity)
  {
    d->field("CR1_enabled", "PCE", 1);
  }
  d->freeze(true);
  auto const halves = 2 * frames.size() + 1;
  d->send(std::move(frames));
  d->run(halves);
  d->freeze(false);
  auto const stopped = d->r.f->run_to_stop(
      {.max_instructions = icount{1'000'000}, .stop_when = [&] { return d->moved() == 1; }});
  REQUIRE(stopped.reason == stop_reason::user);
  d->freeze(true);
  return d;
}

auto grant_rig() -> std::unique_ptr<dma_rig>
{
  return grant_rig({
      {.data = 0x41},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x43}
  });
}

auto gpdma_at(dma_rig const& d, std::string_view name) -> std::uint64_t
{
  return address_of(*d.r.f, "GPDMA1", name);
}

void end_channel(dma_rig const& d)
{
  auto const at = gpdma_at(d, "GPDMA_C3CR");
  auto const cr = d.r.f->target->mem().read(at, 4);
  REQUIRE(cr.has_value());
  REQUIRE(d.r.f->target->mem().write(at, 4, *cr | 0x6u).has_value());
}

void rearm(dma_rig const& d, std::uint32_t bytes)
{
  auto       mem = d.r.f->target->mem();
  auto const cr  = gpdma_at(d, "GPDMA_C3CR");
  end_channel(d);
  REQUIRE(mem.write(gpdma_at(d, "GPDMA_C3LLR"), 4, 0).has_value());
  REQUIRE(mem.write(gpdma_at(d, "GPDMA_C3BR1"), 4, bytes).has_value());
  REQUIRE(
      mem.write(gpdma_at(d, "GPDMA_C3SAR"), 4, address_of(*d.r.f, "USART2", "RDR")).has_value());
  REQUIRE(mem.write(gpdma_at(d, "GPDMA_C3DAR"), 4, sym("usart_ll", "ring") + 1).has_value());
  REQUIRE(mem.write(cr, 4, 1).has_value());
}
}

TEST_CASE(
    "a channel serving the request again, after a channel reset, moves the errored byte at RDR")
{
  auto const d = grant_rig();
  REQUIRE(d->moved() == 1);
  CHECK(d->isr("FE") == 1);
  d->run(5);
  CHECK(d->moved() == 1);
  rearm(*d, 8);
  d->freeze(false);
  d->run(3);
  CHECK(d->ring(3) == std::vector<std::uint32_t>{0x41, 0x55, 0});
  CHECK(d->isr("FE") == 1);
  d->write("ICR", icr_fecf);
  d->run(3);
  CHECK(d->ring(3) == std::vector<std::uint32_t>{0x41, 0x55, 0x43});
  CHECK(d->isr("FE") == 0);
}

namespace
{
void errored_in_a_row(
    uart_error       error,
    std::string_view flag,
    std::uint32_t    clear,
    bool             rearmed,
    bool             parity = false)
{
  constexpr line_config even8{.bits = 8, .parity = periph::line_parity::even};
  auto const            word = [&](std::uint32_t value) {
    return parity ? expected_word(value, even8) : value;
  };
  auto const bad = parity ? word(0x55) ^ 0x80u : 0x55u;
  auto const d   = grant_rig(
      {
          {.data = 0x41},
          {.data = 0x55, .error = error},
          {.data = 0x55, .error = error},
          {.data = 0x55, .error = error},
          {.data = 0x43}
  },
      parity);
  if(rearmed)
  {
    rearm(*d, 8);
  }
  d->freeze(false);
  d->run(3);
  CHECK(d->ring(5) == std::vector<std::uint32_t>{word(0x41), bad, 0, 0, 0});
  CHECK(d->isr(flag) == 1);
  d->write("ICR", clear);
  d->run(3);
  CHECK(d->ring(5) == std::vector<std::uint32_t>{word(0x41), bad, bad, bad, 0});
  CHECK(d->isr(flag) == 1);
  CHECK(d->isr("RXFNE") == 1);
  d->write("ICR", clear);
  d->run(3);
  CHECK(d->ring(5) == std::vector<std::uint32_t>{word(0x41), bad, bad, bad, word(0x43)});
  CHECK(d->isr(flag) == 0);
  CHECK(d->isr("RXFNE") == 0);
  d->send({{.data = 0x44}});
  d->run(3);
  CHECK(
      d->ring(6) == std::vector<std::uint32_t>{word(0x41), bad, bad, bad, word(0x43), word(0x44)});
}
}

TEST_CASE("errored bytes in a row move one, then two, then the clean byte behind them")
{
  for(auto const rearmed : {false, true})
  {
    CAPTURE(rearmed);
    errored_in_a_row(uart_error::framing, "FE", icr_fecf, rearmed);
  }
}

TEST_CASE("inferred: noise errored bytes in a row move as framing errored ones do")
{
  errored_in_a_row(uart_error::noise, "NE", icr_necf, false);
}

TEST_CASE("inferred: parity errored bytes in a row move as framing errored ones do")
{
  errored_in_a_row(uart_error::parity, "PE", icr_pecf, false, true);
}

TEST_CASE("inferred: an error flag of another kind masks the byte behind the one that cleared")
{
  auto const d = grant_rig({
      {.data = 0x41},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x56, .error = uart_error::noise},
      {.data = 0x43}
  });
  d->freeze(false);
  d->run(3);
  CHECK(d->ring(4) == std::vector<std::uint32_t>{0x41, 0x55, 0, 0});
  CHECK(d->isr("FE") == 1);
  CHECK(d->isr("NE") == 1);
  d->write("ICR", icr_fecf);
  d->run(3);
  CHECK(d->ring(4) == std::vector<std::uint32_t>{0x41, 0x55, 0, 0});
  d->write("ICR", icr_necf);
  d->run(3);
  CHECK(d->ring(4) == std::vector<std::uint32_t>{0x41, 0x55, 0x56, 0x43});
}

TEST_CASE("UE 0 or an RCC reset or RXFRQ ends a DMA grant and discards a queued dropped byte")
{
  enum class way
  {
    ue_off,
    rcc_reset,
    flush
  };
  for(auto const how : {way::ue_off, way::rcc_reset, way::flush})
  {
    CAPTURE(static_cast<int>(how));
    auto const d    = grant_rig();
    auto const regs = [&](std::string_view name) {
      auto const& unit  = d->r.f->target->peripheral("USART2");
      auto const  found = popcorn::find_register(unit.description(), name);
      REQUIRE(found != nullptr);
      return unit.peek(found->offset);
    };
    auto const cr1 = regs("CR1_enabled");
    auto const cr3 = regs("CR3");
    auto const brr = regs("BRR");
    d->field("CR3", "DDRE", 0);
    d->send({
        {.data = 0x56, .error = uart_error::noise}
    });
    d->run(3);
    REQUIRE(d->moved() == 1);
    CHECK(d->isr("NE") == 0);
    if(how == way::ue_off)
    {
      d->write("CR1_enabled", cr1 & ~1u);
    }
    else if(how == way::rcc_reset)
    {
      popcorn::testing::rcc_reset_pulse(*d->r.f, "RCC_APB1RSTR1", "USART2RST");
    }
    else
    {
      d->write("RQR", rqr_rxfrq);
    }
    CHECK(d->isr("NE") == 0);
    CHECK(d->isr("RXFNE") == 0);
    if(how == way::rcc_reset)
    {
      d->write("CR1_enabled", cr1);
      d->write("BRR", brr);
    }
    d->write("CR3", cr3);
    if(how == way::ue_off)
    {
      d->write("CR1_enabled", cr1);
    }
    d->write("ICR", icr_errors);
    d->freeze(false);
    d->send({
        {.data = 0x57, .error = uart_error::framing}
    });
    d->run(5);
    CHECK(d->isr("FE") == 1);
    CHECK(d->isr("RXFNE") == 1);
    CHECK(d->moved() == 1);
  }
}

TEST_CASE("a channel that ends after eight bytes leaves an errored byte at RDR, a dropped one gone")
{
  for(auto const ddre : {false, true})
  {
    CAPTURE(ddre);
    dma_rig d{true, ddre};
    d.freeze(true);
    std::vector<host_frame> frames;
    for(std::uint16_t index = 0; index < 8; ++index)
    {
      frames.push_back({.data = static_cast<std::uint16_t>(0x41 + index)});
    }
    frames.push_back({.data = 0x55, .error = uart_error::framing});
    frames.push_back({.data = 0x43});
    d.send(frames);
    d.run(23);
    d.freeze(false);
    auto const stopped = d.r.f->run_to_stop(
        {.max_instructions = icount{1'000'000}, .stop_when = [&] { return d.moved() == 8; }});
    REQUIRE(stopped.reason == stop_reason::user);
    end_channel(d);
    d.run(5);
    CHECK(d.moved() == 8);
    CHECK(d.isr("FE") == 1);
    CHECK(d.isr("ORE") == 1);
    CHECK(d.isr("RXFNE") == (ddre ? 1u : 0u));
    CHECK(d.ring(8) == std::vector<std::uint32_t>{0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48});
  }
}

namespace
{
constexpr std::uint32_t cr1_mme   = 1u << 13;
constexpr std::uint32_t cr1_cmie  = 1u << 14;
constexpr std::uint32_t cr2_addm7 = 1u << 4;
constexpr std::uint32_t icr_cmcf  = 1u << 17;

auto cmf_rig(
    line_config   config,
    std::uint32_t add,
    std::uint32_t extra = 0,
    std::uint32_t cr3   = 0,
    bool          addm7 = false) -> std::unique_ptr<parity_rig>
{
  auto p = std::make_unique<parity_rig>(config, 35, extra);
  p->t.cpu("USART1", "CR1_enabled", 0);
  p->t.cpu("USART1", "CR2", (add << 24) | (addm7 ? cr2_addm7 : 0u));
  p->t.cpu("USART1", "CR3", cr3);
  p->t.cpu("USART1", "CR1_enabled", cr1_of(config) | extra);
  return p;
}

auto cmf(parity_rig const& p) -> std::uint32_t
{
  return p.t.r.f->field("USART1", "ISR_enabled", "CMF");
}

auto lpuart_cmf_rig(locked_rig& t, std::uint32_t add, std::uint32_t cr1_extra, std::uint32_t cr3)
{
  t.cpu("LPUART1", "CR1", 0);
  t.cpu("LPUART1", "BRR", lpuart_brr);
  t.cpu("LPUART1", "CR2", add << 24);
  t.cpu("LPUART1", "CR3", cr3);
  t.cpu("LPUART1", "CR1", lpuart_cr1 | cr1_extra);
}
}

TEST_CASE("CMF sets with RXNE on a character equal to ADD, stays until CMCF, CMIE raises the line")
{
  auto const p     = cmf_rig({}, 0x55);
  auto const frame = usart1_frame(*p);
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}) | cr1_cmie);
  std::array<periph::host_frame, 3> const frames{
      {{.data = 0x41}, {.data = 0x55}, {.data = 0x41}}
  };
  p->tagged(std::span{frames}.first(1));
  after(*p, frame, 3);
  CHECK((p->isr() & isr_rxfne) != 0);
  CHECK(cmf(*p) == 0);
  CHECK_FALSE(p->pending());
  CHECK(p->pop() == 0x41);
  p->tagged(std::span{frames}.subspan(1, 1));
  after(*p, frame, 3);
  CHECK((p->isr() & isr_rxfne) != 0);
  CHECK(cmf(*p) == 1);
  CHECK(p->pending());
  CHECK(p->pop() == 0x55);
  CHECK(cmf(*p) == 1);
  CHECK((p->isr() & isr_rxfne) == 0);
  p->unpend();
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}));
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}) | cr1_cmie);
  CHECK(p->pending());
  p->tagged(std::span{frames}.subspan(2, 1));
  after(*p, frame, 3);
  CHECK(cmf(*p) == 1);
  p->t.cpu("USART1", "ICR", icr_cmcf);
  CHECK(cmf(*p) == 0);
  p->unpend();
  CHECK_FALSE(p->pending());
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}));
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}) | cr1_cmie);
  CHECK_FALSE(p->pending());
  CHECK((p->isr() & isr_rxfne) != 0);
}

TEST_CASE("CMF raises the line again when CMIE is set while CMF is 1")
{
  auto const                              p     = cmf_rig({}, 0x55);
  auto const                              frame = usart1_frame(*p);
  std::array<periph::host_frame, 1> const frames{{{.data = 0x55}}};
  p->tagged(frames);
  after(*p, frame, 3);
  CHECK(cmf(*p) == 1);
  CHECK_FALSE(p->pending());
  p->t.cpu("USART1", "CR1_enabled", cr1_of({}) | cr1_cmie);
  CHECK(p->pending());
}

TEST_CASE("CMF stays 0 behind three unread bytes and reads 1 with the matching byte at the head")
{
  auto const                              p     = cmf_rig({}, 0x55, cr1_fifoen);
  auto const                              frame = usart1_frame(*p);
  std::array<periph::host_frame, 5> const frames{
      {{.data = 0x41}, {.data = 0x42}, {.data = 0x43}, {.data = 0x55}, {.data = 0x44}}
  };
  p->tagged(frames);
  after(*p, frame, 11);
  for(auto const expected : {0x41u, 0x42u, 0x43u})
  {
    CHECK(cmf(*p) == 0);
    CHECK(p->pop() == expected);
  }
  CHECK(cmf(*p) == 1);
  CHECK((p->isr() & isr_rxfne) != 0);
  CHECK(p->rdr() == 0x55);
  CHECK(p->pop() == 0x55);
  CHECK(p->pop() == 0x44);
  CHECK(cmf(*p) == 1);
}

TEST_CASE("a frame lost to overrun sets ORE and no CMF, FIFO off and on")
{
  for(auto const fifo : {false, true})
  {
    CAPTURE(fifo);
    auto const                      p     = cmf_rig({}, 0x55, fifo ? cr1_fifoen : 0u);
    auto const                      frame = usart1_frame(*p);
    std::vector<periph::host_frame> frames(fifo ? 9 : 1, periph::host_frame{.data = 0x41});
    frames.push_back({.data = 0x55});
    p->tagged(frames);
    after(*p, frame, 2 * frames.size() + 1);
    CHECK((p->isr() & isr_ore) != 0);
    CHECK(cmf(*p) == 0);
    CHECK(p->rdr() == 0x41);
  }
}

TEST_CASE("an errored byte equal to ADD sets CMF with its flag, dropped with DDRE 0 or delivered")
{
  struct leg
  {
    std::uint32_t cr3;
    bool          rxne;
  };
  for(auto const fifo : {false, true})
  {
    for(auto const& [cr3, rxne] : {
            leg{cr3_dmar,            false},
            leg{cr3_dmar | cr3_ddre, true },
            leg{0u,                  true }
    })
    {
      CAPTURE(fifo);
      CAPTURE(cr3);
      auto const                              p = cmf_rig({}, 0x55, fifo ? cr1_fifoen : 0u, cr3);
      auto const                              frame = usart1_frame(*p);
      std::array<periph::host_frame, 1> const frames{
          {{.data = 0x55, .error = periph::uart_error::framing}}};
      p->tagged(frames);
      after(*p, frame, 3);
      CHECK(cmf(*p) == 1);
      CHECK((p->isr() & isr_fe) != 0);
      CHECK(((p->isr() & isr_rxfne) != 0) == rxne);
    }
  }
}

TEST_CASE("a break matches ADD 0 and an errored 0x00 byte sets CMF with FE, dropped or not")
{
  for(auto const brk : {false, true})
  {
    CAPTURE(brk);
    auto const                              p     = cmf_rig({}, 0x00, 0, cr3_dmar);
    auto const                              frame = usart1_frame(*p);
    std::array<periph::host_frame, 1> const frames{
        {brk ? periph::host_frame{.kind = periph::frame_kind::brk}
             : periph::host_frame{.data = 0x00, .error = periph::uart_error::framing}}};
    p->tagged(frames);
    after(*p, frame, 3);
    CHECK(cmf(*p) == 1);
    CHECK((p->isr() & isr_fe) != 0);
    CHECK((p->isr() & isr_rxfne) == 0);
  }
}

TEST_CASE("a parity error byte matches ADD with its wrong parity bit, dropped with DDRE 0")
{
  constexpr line_config even8{.bits = 8, .parity = periph::line_parity::even};
  for(auto const& [add, matches] : {
          std::pair{0x55u, false},
          std::pair{0xd5u, true }
  })
  {
    CAPTURE(add);
    auto const                              p     = cmf_rig(even8, add, 0, cr3_dmar);
    auto const                              frame = usart1_frame(*p);
    std::array<periph::host_frame, 1> const frames{
        {{.data = 0x55, .error = periph::uart_error::parity}}};
    p->tagged(frames);
    after(*p, frame, 3);
    CHECK((p->isr() & isr_pe) != 0);
    CHECK((p->isr() & isr_rxfne) == 0);
    CHECK((cmf(*p) != 0) == matches);
  }
}

TEST_CASE("inferred: a dropped byte equal to ADD behind queued bytes sets CMF at the head")
{
  auto const                              p     = cmf_rig({}, 0x55, cr1_fifoen, cr3_dmar);
  auto const                              frame = usart1_frame(*p);
  std::array<periph::host_frame, 3> const frames{
      {{.data = 0x41}, {.data = 0x55, .error = periph::uart_error::framing}, {.data = 0x43}}
  };
  p->tagged(frames);
  after(*p, frame, 7);
  CHECK(cmf(*p) == 0);
  CHECK((p->isr() & isr_fe) == 0);
  CHECK(p->pop() == 0x41);
  CHECK(cmf(*p) == 1);
  CHECK((p->isr() & isr_fe) != 0);
  CHECK(p->rdr() == 0x43);
}

TEST_CASE("a GPDMA ring skips a dropped byte equal to ADD and CMF sets with its flag")
{
  dma_rig d{true, false};
  d.field("CR1_enabled", "UE", 0);
  d.write("CR2", 0x55u << 24);
  d.field("CR1_enabled", "UE", 1);
  d.freeze(true);
  d.send({
      {.data = 0x41},
      {.data = 0x55, .error = uart_error::framing},
      {.data = 0x43}
  });
  d.run(7);
  d.freeze(false);
  d.run(3);
  CHECK(d.ring(3) == std::vector<std::uint32_t>{0x41, 0x43, 0});
  CHECK(d.moved() == 2);
  CHECK(d.isr("CMF") == 1);
  CHECK(d.isr("FE") == 1);
}

TEST_CASE("the compare reads the character as RDR holds it, zero extended, whatever ADDM7 says")
{
  struct leg
  {
    line_config   config;
    std::uint32_t value;
    std::uint32_t add;
    bool          matches;
  };
  constexpr line_config even7{.bits = 7, .parity = periph::line_parity::even};
  constexpr line_config even8{.bits = 8, .parity = periph::line_parity::even};
  constexpr line_config none7{.bits = 7};
  constexpr line_config none8{.bits = 8};
  constexpr line_config none9{.bits = 9};
  for(auto const addm7 : {false, true})
  {
    for(auto const& one : {
            leg{none7, 0x55,  0x55, true },
            leg{none7, 0x55,  0xd5, false},
            leg{none8, 0xd5,  0xd5, true },
            leg{none8, 0xd5,  0x55, false},
            leg{none9, 0x155, 0x55, true },
            leg{none9, 0x055, 0x55, true },
            leg{none9, 0x155, 0xd5, false},
            leg{even8, 0x55,  0x55, true },
            leg{even8, 0x55,  0xd5, false},
            leg{even7, 0x15,  0x55, true },
            leg{even7, 0x15,  0x15, false},
    })
    {
      CAPTURE(addm7);
      CAPTURE(one.config.bits);
      CAPTURE(one.value);
      CAPTURE(one.add);
      auto const p = cmf_rig(one.config, one.add, 0, 0, addm7);
      p->host(static_cast<std::uint16_t>(one.value));
      CHECK((p->isr() & isr_rxfne) != 0);
      CHECK((cmf(*p) != 0) == one.matches);
      CHECK(((p->rdr() & 0xffu) == one.add) == one.matches);
    }
  }
}

TEST_CASE("every word format matches exactly the characters whose RDR low byte equals ADD")
{
  for(auto const config : line_configs)
  {
    for(auto const value : parity_values)
    {
      auto const word = expected_word(value, config) & 0xffu;
      for(auto const add : {word, word ^ 0x80u})
      {
        for(auto const addm7 : {false, true})
        {
          CAPTURE(config.bits);
          CAPTURE(config.parity);
          CAPTURE(value);
          CAPTURE(add);
          CAPTURE(addm7);
          auto const p = cmf_rig(config, add, 0, 0, addm7);
          p->host(static_cast<std::uint16_t>(value));
          CHECK((cmf(*p) != 0) == (add == word));
        }
      }
    }
  }
}

TEST_CASE("LPUART1 sets CMF on a matching 8-bit byte, dropped or delivered, as on the boards")
{
  struct leg
  {
    std::uint32_t cr3;
    bool          rxne;
  };
  for(auto const& [cr3, rxne] : {
          leg{cr3_dmar, false},
          leg{0u,       true }
  })
  {
    CAPTURE(cr3);
    locked_rig t;
    lpuart_cmf_rig(t, 0x55, 0, cr3);
    auto const                        frame = frame_of(*t.r.f, "LPUART1", 4'000'000, true);
    std::array<periph::host_frame, 3> frames{
        {{.data = 0x41}, {.data = 0x55, .error = periph::uart_error::framing}, {.data = 0x55}}
    };
    t.r.port("LPUART1").receive_frames(std::span{frames}.first(1));
    run_for(*t.r.f, frame + frame / 2);
    CHECK(t.r.f->field("LPUART1", "ISR", "CMF") == 0);
    CHECK(lpuart_pop(t) == 0x41);
    t.r.port("LPUART1").receive_frames(std::span{frames}.subspan(1, 1));
    run_for(*t.r.f, frame + frame / 2);
    CHECK(t.r.f->field("LPUART1", "ISR", "CMF") == 1);
    CHECK(t.r.f->field("LPUART1", "ISR", "FE") == 1);
    CHECK(((t.read("LPUART1", "ISR") & isr_rxfne) != 0) == rxne);
    t.cpu("LPUART1", "ICR", icr_cmcf | icr_errors);
    CHECK(t.r.f->field("LPUART1", "ISR", "CMF") == 0);
  }
}

TEST_CASE("inferred: LPUART1 7 bit words compare zero extended as the USART does")
{
  for(auto const& [add, matches] : {
          std::pair{0x55u, true },
          std::pair{0xd5u, false}
  })
  {
    CAPTURE(add);
    locked_rig t;
    lpuart_cmf_rig(t, add, 1u << 28, 0);
    auto const                        frame = frame_of(*t.r.f, "LPUART1", 4'000'000, true);
    std::array<periph::host_frame, 1> frames{{{.data = 0x55}}};
    t.r.port("LPUART1").receive_frames(frames);
    run_for(*t.r.f, frame + frame / 2);
    CHECK((t.r.f->field("LPUART1", "ISR", "CMF") != 0) == matches);
  }
}

TEST_CASE("MME written 1 logs once, a model_error under strict before the store")
{
  locked_rig t;
  t.cpu("USART1", "CR1_enabled", cr1_mme);
  t.cpu("USART1", "CR1_enabled", 0);
  t.cpu("USART1", "CR1_enabled", cr1_mme);
  CHECK(t.read("USART1", "CR1_enabled") == cr1_mme);
  CHECK(records_with(t, "mute mode is not modelled") == 1);
  locked_rig s{true};
  CHECK(s.refuses("USART1", "CR1_enabled", cr1_mme));
  CHECK(s.read("USART1", "CR1_enabled") == 0);
  CHECK_FALSE(s.refuses("USART1", "CR1_enabled", cr1_cmie));
  s.debugger("USART1", "CR1_enabled", cr1_mme);
  CHECK_FALSE(s.refuses("USART1", "CR1_enabled", cr1_mme | cr1_cmie));
  CHECK(s.read("USART1", "CR1_enabled") == (cr1_mme | cr1_cmie));
}

TEST_CASE("inferred: CMF sets with MME 1, a CPU write or a poke, the receiver is never muted")
{
  for(auto const poke : {false, true})
  {
    CAPTURE(poke);
    auto const p = cmf_rig({}, 0x55);
    if(poke)
    {
      p->t.debugger("USART1", "CR1_enabled", cr1_of({}) | cr1_mme);
    }
    else
    {
      p->t.cpu("USART1", "CR1_enabled", cr1_of({}) | cr1_mme);
    }
    p->host(0x41);
    CHECK((p->isr() & isr_rxfne) != 0);
    CHECK(cmf(*p) == 0);
    CHECK(p->pop() == 0x41);
    p->host(0x55);
    CHECK((p->isr() & isr_rxfne) != 0);
    CHECK(cmf(*p) == 1);
  }
}

TEST_CASE("CMF survives a snapshot and a restore")
{
  auto const p = cmf_rig({}, 0x55);
  p->host(0x55);
  REQUIRE(cmf(*p) == 1);
  auto const saved = p->t.r.f->target->snapshot();
  p->t.cpu("USART1", "ICR", icr_cmcf);
  REQUIRE(cmf(*p) == 0);
  p->t.r.f->target->restore(saved);
  CHECK(cmf(*p) == 1);
  CHECK((p->isr() & isr_rxfne) != 0);
}

namespace
{
auto u575_scene() -> usart_rx_dma::scene
{
  return {
      popcorn::testing::stm32_fixture{u575(), "usart_ll", usart_rx_dma::scene::options("DAC1")},
      usart_rx_dma::part{
                                      .usart           = "USART2",
                                      .dma             = "GPDMA1",
                                      .probed          = "DAC1",
                                      .kind            = usart_rx_dma::dma_kind::gpdma,
                                      .channel         = 1,
                                      .selection_field = {},
                                      .selection_code  = 0,
                                      .has_fifo        = true,
                                      .freeze_prefix   = "DBG_GPDMA"}
  };
}
}

USART_RX_DMA_CASES("GPDMA1 on an STM32U575 with USART2, measured 2026-12-09", u575_scene())
