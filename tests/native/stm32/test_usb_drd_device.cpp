#include "usb_drd_rig.hpp"

#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/usb_host.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace core = popcorn::core;
using namespace popcorn::testing::usb_drd;

constexpr usb::setup_packet
    get_device{.request_type = 0x80, .request = 6, .value = 0x0100, .index = 0, .length = 18};

auto sequence(std::size_t count, std::uint8_t first) -> std::vector<std::uint8_t>
{
  std::vector<std::uint8_t> bytes(count);
  for(std::size_t index = 0; index < count; ++index)
  {
    bytes[index] = static_cast<std::uint8_t>(first + index);
  }
  return bytes;
}
}

TEST_CASE("DPPU_DPD with a host attached tells the host once, and never without a host")
{
  rig const r;
  r.power_up();
  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  CHECK_FALSE(r.port().pulled_up());
  r.port().attach(r.host);
  CHECK(r.port().pulled_up());
  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  REQUIRE(r.host->changes.size() == 1);
  CHECK(r.host->changes[0].first);
  r.write("BCDR", 0);
  REQUIRE(r.host->changes.size() == 2);
  CHECK_FALSE(r.host->changes[1].first);
}

TEST_CASE(
    "a SETUP lands in the EP0 receive buffer with COUNT_RX 8, both toggles 1 and both STATs NAK")
{
  rig const r;
  r.enumerate();
  CHECK(r.port().setup(0, get_device, r.now()) == usb::handshake::ack);
  auto const bytes = get_device.bytes();
  CHECK(r.bytes_at(0x80, 8) == std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
  CHECK(r.rx_count(0) == 8);
  CHECK(r.get("CHEP0R", "DTOGRX") == 1);
  CHECK(r.get("CHEP0R", "DTOGTX") == 1);
  CHECK(r.get("CHEP0R", "STATRX") == nak);
  CHECK(r.get("CHEP0R", "STATTX") == nak);
  CHECK(r.get("CHEP0R", "SETUP") == 1);
  CHECK(r.get("CHEP0R", "VTRX") == 1);
  CHECK(r.get("ISTR", "CTR") == 1);
  CHECK(r.get("ISTR", "DIR") == 1);
  CHECK(r.get("ISTR", "IDN") == 0);
  CHECK(r.port().setup(0, get_device, r.now()) == usb::handshake::none);
}

TEST_CASE("an error of the host at a pull-up change comes out of the register write, once")
{
  struct refusing_host final : usb::host_side
  {
    bool              refuse{};
    std::vector<bool> changes;
    void              pull_up_changed(bool on, popcorn::vtime) override
    {
      changes.push_back(on);
      if(refuse)
      {
        throw std::runtime_error{"refused"};
      }
    }
    void on_time(popcorn::vtime) override
    {}
    void save(std::vector<std::byte>&) const override
    {}
    void load(std::span<std::byte const>) override
    {}
  };
  rig const r;
  r.power_up();
  auto const host = std::make_shared<refusing_host>();
  r.port().attach(host);
  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  REQUIRE(host->changes == std::vector<bool>{true});
  host->refuse = true;
  CHECK_THROWS_AS(r.write_unchecked("BCDR", 0), std::runtime_error);
  CHECK((r.read("BCDR") & r.mask("BCDR", "DPPU_DPD")) == 0);
  CHECK(host->changes == std::vector<bool>{true, false});
  host->refuse = false;
  CHECK_NOTHROW(r.write("BCDR", 0));
  CHECK_NOTHROW(r.write("BCDR", r.mask("BCDR", "DPPU_DPD")));
  CHECK(host->changes == std::vector<bool>{true, false, true});
}

TEST_CASE("a SETUP is taken with STATRX NAK or STALL, and ignored with STATRX DISABLED")
{
  rig const r;
  r.enumerate();
  r.endpoint(0, {.address = 0, .type = control, .stat_tx = nak, .stat_rx = stall});
  CHECK(r.port().setup(0, get_device, r.now()) == usb::handshake::ack);
  r.clear_flags(0);
  r.endpoint(0, {.address = 0, .type = control, .stat_tx = nak, .stat_rx = disabled});
  CHECK(r.port().setup(0, get_device, r.now()) == usb::handshake::none);
}

TEST_CASE("tokens to another address or with DADDR.EF clear get no answer")
{
  rig const r;
  r.enumerate();
  CHECK(r.port().setup(3, get_device, r.now()) == usb::handshake::none);
  r.write("DADDR", r.mask("DADDR", "ADD", 3));
  CHECK(r.port().setup(3, get_device, r.now()) == usb::handshake::none);
  r.write("DADDR", r.mask("DADDR", "ADD", 3) | r.mask("DADDR", "EF"));
  CHECK(r.port().setup(3, get_device, r.now()) == usb::handshake::ack);
}

TEST_CASE("an EP0 IN of 18 bytes NAKs until STATTX is VALID, then sends DATA1 and sets VTTX")
{
  rig const r;
  r.enumerate();
  REQUIRE(r.port().setup(0, get_device, r.now()) == usb::handshake::ack);
  auto const refusal = r.port().in(0, 0, r.now());
  CHECK(refusal.hs == usb::handshake::nak);
  CHECK(refusal.pid == usb::data_pid::data0);
  CHECK(refusal.data.empty());
  r.clear_flags(0);
  auto const reply = sequence(18, 1);
  r.put_bytes(0x40, reply);
  r.tx_buffer(0, 0x40, 18);
  r.endpoint(
      0, {.address = 0,
          .type    = control,
          .stat_tx = valid,
          .stat_rx = nak,
          .dtog_tx = 1,
          .dtog_rx = 1});
  auto const answer = r.port().in(0, 0, r.now());
  CHECK(answer.hs == usb::handshake::ack);
  CHECK(answer.pid == usb::data_pid::data1);
  CHECK(answer.data == reply);
  CHECK(r.get("CHEP0R", "STATTX") == nak);
  CHECK(r.get("CHEP0R", "DTOGTX") == 0);
  CHECK(r.get("CHEP0R", "VTTX") == 1);
  CHECK(r.get("ISTR", "DIR") == 0);
}

TEST_CASE(
    "an OUT with VALID and the expected toggle lands, an OUT with the other toggle is dropped")
{
  rig const r;
  r.enumerate();
  r.rx_buffer(2, 0x100, 64);
  r.endpoint(2, {.address = 2, .type = bulk, .stat_rx = valid});
  auto const data = sequence(10, 0x20);
  CHECK(r.port().out(0, 2, data, usb::data_pid::data1, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP2R", "VTRX") == 0);
  CHECK(r.port().out(0, 2, data, usb::data_pid::data0, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP2R", "VTRX") == 1);
  CHECK(r.rx_count(2) == 10);
  CHECK(r.bytes_at(0x100, 10) == data);
  CHECK(r.get("CHEP2R", "DTOGRX") == 1);
  CHECK(r.get("CHEP2R", "STATRX") == nak);
  CHECK(r.port().out(0, 2, data, usb::data_pid::data1, r.now()) == usb::handshake::nak);
}

TEST_CASE("an OUT longer than its buffer is STALLed with the bytes that fit and no VTRX")
{
  rig const r;
  r.enumerate();
  r.set_pma_word(0x110, 0xffff'ffffu);
  r.rx_buffer(2, 0x100, 16);
  r.endpoint(2, {.address = 2, .type = bulk, .stat_rx = valid});
  auto const data = sequence(20, 0x40);
  CHECK(r.port().out(0, 2, data, usb::data_pid::data0, r.now()) == usb::handshake::stall);
  CHECK(r.bytes_at(0x100, 16) == std::vector<std::uint8_t>(data.begin(), data.begin() + 16));
  CHECK(r.pma_word(0x110) == 0xffff'ffffu);
  CHECK(r.get("CHEP2R", "VTRX") == 0);
  CHECK(r.get("CHEP2R", "STATRX") == valid);
}

TEST_CASE("STATUS_OUT STALLs an EP0 OUT with data and takes a zero-length one")
{
  rig const r;
  r.enumerate();
  r.endpoint(
      0,
      {.address = 0, .type = control, .stat_tx = nak, .stat_rx = valid, .kind = 1, .dtog_rx = 1});
  std::vector<std::uint8_t> const one{7};
  CHECK(r.port().out(0, 0, one, usb::data_pid::data1, r.now()) == usb::handshake::stall);
  CHECK(r.port().out(0, 0, {}, usb::data_pid::data1, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP0R", "VTRX") == 1);
  CHECK(r.get("CHEP0R", "SETUP") == 0);
}

TEST_CASE("a STALLed endpoint answers STALL both ways")
{
  rig const r;
  r.enumerate();
  r.endpoint(1, {.address = 1, .type = bulk, .stat_tx = stall, .stat_rx = stall});
  auto const refusal = r.port().in(0, 1, r.now());
  CHECK(refusal.hs == usb::handshake::stall);
  CHECK(refusal.pid == usb::data_pid::data0);
  CHECK(refusal.data.empty());
  CHECK(r.port().out(0, 1, {}, usb::data_pid::data0, r.now()) == usb::handshake::stall);
}

TEST_CASE("a double-buffered bulk OUT fills the two buffers by DTOGRX and NAKs on SW_BUF")
{
  rig const r;
  r.enumerate();
  r.rx_buffer(3, 0x200, 64, 0);
  r.rx_buffer(3, 0x240, 64, 1);
  r.endpoint(3, {.address = 3, .type = bulk, .stat_rx = valid, .kind = 1, .dtog_tx = 1});
  auto const first  = sequence(8, 0x10);
  auto const second = sequence(8, 0x80);
  CHECK(r.port().out(0, 3, first, usb::data_pid::data0, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP3R", "STATRX") == nak);
  r.write(
      "CHEP3R",
      (r.read("CHEP3R")
       & ~(r.mask("CHEP3R", "STATRX", 3) | r.mask("CHEP3R", "DTOGRX") | r.mask("CHEP3R", "DTOGTX")))
          | r.mask("CHEP3R", "STATRX", nak ^ valid));
  CHECK(r.port().out(0, 3, second, usb::data_pid::data1, r.now()) == usb::handshake::nak);
  r.write(
      "CHEP3R", (r.read("CHEP3R") & ~r.mask("CHEP3R", "STATRX", 3) & ~r.mask("CHEP3R", "DTOGRX"))
                    | r.mask("CHEP3R", "DTOGTX"));
  CHECK(r.port().out(0, 3, second, usb::data_pid::data1, r.now()) == usb::handshake::ack);
  CHECK(r.bytes_at(0x200, 8) == first);
  CHECK(r.bytes_at(0x240, 8) == second);
  CHECK(r.rx_count(3, 0) == 8);
  CHECK(r.rx_count(3, 1) == 8);
  CHECK(r.get("CHEP3R", "STATRX") == valid);
}

TEST_CASE("a double-buffered bulk IN sends the two buffers by DTOGTX")
{
  rig const r;
  r.enumerate();
  auto const first  = sequence(4, 1);
  auto const second = sequence(6, 9);
  r.put_bytes(0x300, first);
  r.put_bytes(0x340, second);
  r.tx_buffer(4, 0x300, 4, 0);
  r.tx_buffer(4, 0x340, 6, 1);
  r.endpoint(4, {.address = 4, .type = bulk, .stat_tx = valid, .kind = 1, .dtog_rx = 1});
  auto const a = r.port().in(0, 4, r.now());
  CHECK(a.data == first);
  CHECK(a.pid == usb::data_pid::data0);
  CHECK(r.get("CHEP4R", "STATTX") == nak);
  r.write(
      "CHEP4R",
      (r.read("CHEP4R")
       & ~(r.mask("CHEP4R", "STATTX", 3) | r.mask("CHEP4R", "DTOGTX") | r.mask("CHEP4R", "DTOGRX")))
          | r.mask("CHEP4R", "STATTX", nak ^ valid));
  CHECK(r.port().in(0, 4, r.now()).hs == usb::handshake::nak);
  r.write(
      "CHEP4R", (r.read("CHEP4R") & ~r.mask("CHEP4R", "STATTX", 3) & ~r.mask("CHEP4R", "DTOGTX"))
                    | r.mask("CHEP4R", "DTOGRX"));
  auto const b = r.port().in(0, 4, r.now());
  CHECK(b.data == second);
  CHECK(b.pid == usb::data_pid::data1);
  CHECK(r.get("CHEP4R", "STATTX") == valid);
}

TEST_CASE(
    "the first double-buffered transaction after EPKIND or UTYPE changes NAKs, later ones keep "
    "VALID")
{
  rig const  r;
  auto const plain = [&] {
    return r.read("CHEP3R")
         & ~(r.mask("CHEP3R", "STATRX", 3)
             | r.mask("CHEP3R", "STATTX", 3)
             | r.mask("CHEP3R", "DTOGRX")
             | r.mask("CHEP3R", "DTOGTX"));
  };
  auto const release = [&] { r.write("CHEP3R", plain() | r.mask("CHEP3R", "DTOGTX")); };
  auto const rearm = [&] { r.write("CHEP3R", plain() | r.mask("CHEP3R", "STATRX", nak ^ valid)); };
  r.enumerate();
  r.rx_buffer(3, 0x200, 64, 0);
  r.rx_buffer(3, 0x240, 64, 1);
  r.endpoint(3, {.address = 3, .type = bulk, .stat_rx = valid, .kind = 1, .dtog_tx = 1});
  auto const data = sequence(8, 0x10);
  REQUIRE(r.port().out(0, 3, data, usb::data_pid::data0, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP3R", "STATRX") == nak);
  rearm();
  release();
  REQUIRE(r.port().out(0, 3, data, usb::data_pid::data1, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP3R", "STATRX") == valid);
  release();
  REQUIRE(r.port().out(0, 3, data, usb::data_pid::data0, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP3R", "STATRX") == valid);

  r.write("CHEP3R", plain() & ~r.mask("CHEP3R", "EPKIND"));
  r.write("CHEP3R", plain() | r.mask("CHEP3R", "EPKIND"));
  release();
  REQUIRE(r.port().out(0, 3, data, usb::data_pid::data1, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP3R", "STATRX") == nak);
  rearm();
  release();
  REQUIRE(r.port().out(0, 3, data, usb::data_pid::data0, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP3R", "STATRX") == valid);

  r.write("CHEP3R", plain() | r.mask("CHEP3R", "UTYPE", 3));
  r.write("CHEP3R", plain() & ~r.mask("CHEP3R", "UTYPE", 3));
  release();
  REQUIRE(r.port().out(0, 3, data, usb::data_pid::data1, r.now()) == usb::handshake::ack);
  CHECK(r.get("CHEP3R", "STATRX") == nak);
}

TEST_CASE("ISTR.RST_DCON set holds every token unanswered until the firmware clears it")
{
  rig const r;
  r.enumerate();
  r.reset_bus();
  REQUIRE(r.get("ISTR", "RST_DCON") == 1);
  r.write("DADDR", r.mask("DADDR", "EF"));
  r.open_control();
  r.tx_buffer(1, 0x300, 0);
  r.endpoint(1, {.address = 1, .type = bulk, .stat_tx = valid});
  CHECK(r.port().setup(0, get_device, r.now()) == usb::handshake::none);
  CHECK(r.port().in(0, 1, r.now()).hs == usb::handshake::none);
  CHECK(r.port().out(0, 1, {}, usb::data_pid::data0, r.now()) == usb::handshake::none);
  r.write("ISTR", ~r.mask("ISTR", "RST_DCON"));
  CHECK(r.port().in(0, 1, r.now()).hs == usb::handshake::ack);
  CHECK(r.port().setup(0, get_device, r.now()) == usb::handshake::ack);
}

TEST_CASE("an isochronous IN and OUT swap buffers by DTOG, send DATA0 and keep STAT")
{
  rig const r;
  r.enumerate();
  auto const even = sequence(3, 0x30);
  auto const odd  = sequence(5, 0x50);
  r.put_bytes(0x400, even);
  r.put_bytes(0x440, odd);
  r.tx_buffer(5, 0x400, 3, 0);
  r.tx_buffer(5, 0x440, 5, 1);
  r.endpoint(5, {.address = 5, .type = iso, .stat_tx = valid});
  CHECK(r.port().in(0, 5, r.now()).data == even);
  auto const next = r.port().in(0, 5, r.now());
  CHECK(next.data == odd);
  CHECK(next.pid == usb::data_pid::data0);
  CHECK(r.get("CHEP5R", "STATTX") == valid);
  CHECK(r.get("CHEP5R", "VTTX") == 1);

  r.rx_buffer(6, 0x500, 4, 0);
  r.rx_buffer(6, 0x540, 32, 1);
  r.endpoint(6, {.address = 6, .type = iso, .stat_rx = valid});
  auto const in = sequence(6, 0x60);
  CHECK(r.port().out(0, 6, in, usb::data_pid::data0, r.now()) == usb::handshake::ack);
  CHECK(r.rx_count(6, 0) == 4);
  CHECK(r.port().out(0, 6, in, usb::data_pid::data0, r.now()) == usb::handshake::ack);
  CHECK(r.rx_count(6, 1) == 6);
  CHECK(r.bytes_at(0x540, 6) == in);
  CHECK(r.get("CHEP6R", "STATRX") == valid);
}

TEST_CASE("an isochronous endpoint with SBUF_ISO uses its single buffer")
{
  rig const r;
  r.enumerate();
  auto const data = sequence(4, 0x70);
  r.put_bytes(0x400, data);
  r.tx_buffer(5, 0x400, 4, 0);
  r.endpoint(5, {.address = 5, .type = iso, .stat_tx = valid, .kind = 1});
  CHECK(r.port().in(0, 5, r.now()).data == data);
  CHECK(r.port().in(0, 5, r.now()).data == data);
  CHECK(r.get("CHEP5R", "DTOGTX") == 0);
}

TEST_CASE("IDN names a double-buffered or isochronous endpoint before a lower plain one")
{
  rig const r;
  r.enumerate();
  r.tx_buffer(1, 0x300, 0);
  r.endpoint(1, {.address = 1, .type = bulk, .stat_tx = valid});
  r.tx_buffer(5, 0x400, 0);
  r.endpoint(5, {.address = 5, .type = iso, .stat_tx = valid});
  REQUIRE(r.port().in(0, 1, r.now()).hs == usb::handshake::ack);
  CHECK(r.get("ISTR", "IDN") == 1);
  REQUIRE(r.port().in(0, 5, r.now()).hs == usb::handshake::ack);
  CHECK(r.get("ISTR", "IDN") == 5);
  r.clear_flags(5);
  CHECK(r.get("ISTR", "IDN") == 1);
}

TEST_CASE(
    "SOF sets FN and LCK from the second one, the frame timer raises SUSP, a host suspend "
    "raises no second one, resume raises WKUP and clears SUSPEN")
{
  rig const r;
  r.enumerate();
  r.port().start_of_frame(0x123, r.now());
  CHECK(r.get("FNR", "FN") == 0x123);
  CHECK(r.get("FNR", "LCK") == 0);
  r.port().start_of_frame(0x124, r.now());
  CHECK(r.get("FNR", "LCK") == 1);
  r.run_for(3'000 * us + 2 * us);
  CHECK(r.get("ISTR", "SUSP") == 1);
  CHECK(r.get("FNR", "LCK") == 0);
  r.write("ISTR", 0);
  r.port().suspend(r.now());
  CHECK(r.get("ISTR", "SUSP") == 0);
  r.write("CNTR", r.mask("CNTR", "SUSPEN"));
  r.port().resume(r.now());
  CHECK(r.get("ISTR", "WKUP") == 1);
  CHECK(r.get("CNTR", "SUSPEN") == 0);
  CHECK(r.get("CNTR", "SUSPRDY") == 0);
}

TEST_CASE("a cable plugged back, a pull-up drop and an unplug within 3 ms never suspend")
{
  popcorn::periph::stm32::board board;
  board.usb_hosts.emplace("USB", popcorn::periph::stm32::usb_host_options{.attached = true});
  rig const r{board};
  r.power_up();
  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  REQUIRE(r.port().pulled_up());
  r.cable().plug(false);
  r.run_for(1000 * us);
  r.cable().plug(true);
  r.run_for(500 * us);
  r.write("BCDR", 0);
  REQUIRE_FALSE(r.port().pulled_up());
  r.cable().plug(false);
  r.run_for(4000 * us);
  CHECK(r.get("ISTR", "SUSP") == 0);
}

TEST_CASE("a snapshot after a SETUP restored into a fresh machine gives the same IN and host bytes")
{
  rig const r;
  r.enumerate();
  r.host->memory = {std::byte{1}, std::byte{2}, std::byte{3}};
  REQUIRE(r.port().setup(0, get_device, r.now()) == usb::handshake::ack);
  r.clear_flags(0);
  auto const reply = sequence(18, 3);
  r.put_bytes(0x40, reply);
  r.tx_buffer(0, 0x40, 18);
  r.endpoint(
      0, {.address = 0,
          .type    = control,
          .stat_tx = valid,
          .stat_rx = nak,
          .dtog_tx = 1,
          .dtog_rx = 1});
  auto const saved = r.f->target->snapshot();

  rig const other;
  other.port().attach(other.host);
  other.f->target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  CHECK(other.host->memory == r.host->memory);
  CHECK(other.port().pulled_up());
  auto const restored = other.port().in(0, 0, other.now());
  auto const direct   = r.port().in(0, 0, r.now());
  CHECK(restored.hs == usb::handshake::ack);
  CHECK(restored.data == direct.data);
  CHECK(restored.pid == direct.pid);
}

namespace
{
struct scripted_firmware
{
  std::vector<usb::setup_packet> requests;
  std::optional<std::uint8_t>    address;
  std::vector<std::uint8_t>      pending;
  std::size_t                    sent{};
};

auto firmware_device() -> std::vector<std::uint8_t>
{
  return {18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x09, 0x12, 0x02, 0x00, 0x00, 0x01, 1, 2, 0, 1};
}

auto firmware_configuration() -> std::vector<std::uint8_t>
{
  return {9, 2, 32, 0, 1,    1, 0,  0x80, 50, 9, 4, 0,    0, 2,  0xff, 0,
          0, 0, 7,  5, 0x01, 2, 64, 0,    0,  7, 5, 0x81, 2, 64, 0,    0};
}

auto firmware_reply(usb::setup_packet const& setup) -> std::optional<std::vector<std::uint8_t>>
{
  if(setup.request_type != 0x80 or setup.request != 6)
  {
    return std::nullopt;
  }
  std::vector<std::uint8_t> reply;
  switch(setup.value)
  {
    case 0x0100:
      reply = firmware_device();
      break;
    case 0x0200:
      reply = firmware_configuration();
      break;
    case 0x0300:
      reply = {4, 3, 0x09, 0x04};
      break;
    case 0x0301:
      reply = {8, 3, 'p', 0, 'o', 0, 'p', 0};
      break;
    case 0x0302:
      reply = {6, 3, 'f', 0, 'w', 0};
      break;
    default:
      return std::nullopt;
  }
  reply.resize(std::min<std::size_t>(reply.size(), setup.length));
  return reply;
}

void send_packet(rig const& r, scripted_firmware& fw)
{
  auto const size = std::min<std::size_t>(64, fw.pending.size() - fw.sent);
  r.put_bytes(0x40, std::span{fw.pending}.subspan(fw.sent, size));
  r.tx_buffer(0, 0x40, static_cast<std::uint32_t>(size));
  fw.sent += size;
  auto const word = r.read("CHEP0R");
  r.write(
      "CHEP0R", (word
                 & ~(r.mask("CHEP0R", "STATRX", 3)
                     | r.mask("CHEP0R", "STATTX", 3)
                     | r.mask("CHEP0R", "DTOGTX")
                     | r.mask("CHEP0R", "DTOGRX")))
                    | r.mask("CHEP0R", "STATTX", valid ^ r.get("CHEP0R", "STATTX"))
                    | r.mask("CHEP0R", "VTRX")
                    | r.mask("CHEP0R", "VTTX"));
}

void arm_rx(rig const& r)
{
  auto const word = r.read("CHEP0R");
  r.write(
      "CHEP0R", (word
                 & ~(r.mask("CHEP0R", "STATTX", 3)
                     | r.mask("CHEP0R", "STATRX", 3)
                     | r.mask("CHEP0R", "DTOGTX")
                     | r.mask("CHEP0R", "DTOGRX")))
                    | r.mask("CHEP0R", "STATRX", valid ^ r.get("CHEP0R", "STATRX"))
                    | r.mask("CHEP0R", "VTRX")
                    | r.mask("CHEP0R", "VTTX"));
}

void clear_ep(rig const& r, std::size_t n, std::string_view flag)
{
  auto const name = std::format("CHEP{}R", n);
  auto const word = r.read(name);
  r.write(
      name, (word
             & ~(r.mask(name, "STATTX", 3)
                 | r.mask(name, "STATRX", 3)
                 | r.mask(name, "DTOGTX")
                 | r.mask(name, "DTOGRX")
                 | r.mask(name, flag)))
                | (flag == "VTRX" ? r.mask(name, "VTTX") : r.mask(name, "VTRX")));
}

void service(rig const& r, scripted_firmware& fw)
{
  if(r.get("ISTR", "RST_DCON") != 0)
  {
    r.write("ISTR", ~r.mask("ISTR", "RST_DCON"));
    r.write("DADDR", r.mask("DADDR", "EF"));
    r.open_control();
  }
  while(r.get("ISTR", "CTR") != 0)
  {
    auto const n    = r.get("ISTR", "IDN");
    auto const name = std::format("CHEP{}R", n);
    if(r.get(name, "VTRX") != 0)
    {
      auto const setup = r.get(name, "SETUP") != 0;
      auto const count = r.rx_count(n);
      auto const bytes = r.bytes_at(0x80, count);
      clear_ep(r, n, "VTRX");
      if(setup)
      {
        usb::setup_packet const packet{
            .request_type = bytes[0],
            .request      = bytes[1],
            .value        = static_cast<std::uint16_t>(bytes[2] | (bytes[3] << 8)),
            .index        = static_cast<std::uint16_t>(bytes[4] | (bytes[5] << 8)),
            .length       = static_cast<std::uint16_t>(bytes[6] | (bytes[7] << 8))};
        fw.requests.push_back(packet);
        fw.pending.clear();
        fw.sent = 0;
        if(auto const reply = firmware_reply(packet))
        {
          fw.pending = *reply;
          send_packet(r, fw);
          arm_rx(r);
        }
        else if(packet.request_type == 0 and packet.request == 5)
        {
          fw.address = static_cast<std::uint8_t>(packet.value);
          send_packet(r, fw);
        }
        else
        {
          send_packet(r, fw);
        }
      }
      else
      {
        arm_rx(r);
      }
    }
    if(r.get(name, "VTTX") != 0)
    {
      clear_ep(r, n, "VTTX");
      if(n == 0 and fw.address)
      {
        r.write("DADDR", r.mask("DADDR", "EF") | r.mask("DADDR", "ADD", *fw.address));
        fw.address.reset();
      }
      else if(n == 0 and fw.sent < fw.pending.size())
      {
        send_packet(r, fw);
      }
    }
  }
}

void run_firmware(
    rig const&                r,
    scripted_firmware&        fw,
    std::function_ref<bool()> done,
    std::uint64_t             reset_latency = 0)
{
  std::optional<std::uint64_t> raised;
  for(std::size_t slice = 0; slice < 20'000 and not done(); ++slice)
  {
    r.run_for(25 * us);
    if(r.get("ISTR", "RST_DCON") != 0)
    {
      raised = raised.value_or(r.now().ps);
      if(r.now().ps < *raised + reset_latency)
      {
        continue;
      }
    }
    raised.reset();
    service(r, fw);
  }
}
}

TEST_CASE("the virtual host enumerates the USB model run by a register-level firmware")
{
  rig const                r;
  std::vector<std::string> warnings;
  usb::host_options        options;
  options.warn           = [&](std::string const& message) { warnings.push_back(message); };
  auto const        host = std::make_shared<usb::host>(r.port(), std::move(options));
  scripted_firmware fw;
  r.power_up();
  r.port().attach(host);
  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  CHECK(host->state() == usb::device_state::powered);
  run_firmware(r, fw, [&] { return host->state() == usb::device_state::configured; });
  REQUIRE(host->state() == usb::device_state::configured);
  CHECK(warnings.empty());
  CHECK(host->address() == 1);
  CHECK(r.get("DADDR", "ADD") == 1);
  CHECK(std::ranges::equal(host->device_bytes(), firmware_device()));
  CHECK(std::ranges::equal(host->configuration_bytes(), firmware_configuration()));
  CHECK(host->strings().size() == 3);
  REQUIRE_FALSE(fw.requests.empty());
  CHECK(fw.requests.front().value == 0x0100);
  CHECK(fw.requests.back().request == 9);
  std::vector<usb::setup_packet> logged;
  for(auto const& entry : host->log())
  {
    if(entry.kind == usb::log_kind::request)
    {
      CHECK(entry.status == usb::transfer_status::completed);
      logged.push_back(entry.setup);
    }
  }
  CHECK(logged == fw.requests);

  std::vector<std::byte> host_state;
  host->save(host_state);
  std::vector<std::byte> model_state;
  r.f->target->model("USB")->save(model_state);
  CHECK_FALSE(std::ranges::search(model_state, host_state).empty());
}

TEST_CASE(
    "a firmware that serves RST_DCON 5 ms after it rises enumerates: the host sends its "
    "SETUP after the 10 ms reset recovery of USB 2.0 7.1.7.5")
{
  constexpr std::uint64_t  ms = 1000 * us;
  rig const                r;
  std::vector<std::string> warnings;
  usb::host_options        options;
  options.warn           = [&](std::string const& message) { warnings.push_back(message); };
  auto const        host = std::make_shared<usb::host>(r.port(), std::move(options));
  scripted_firmware fw;
  r.power_up();
  r.port().attach(host);
  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  run_firmware(r, fw, [&] { return host->state() == usb::device_state::configured; }, 5 * ms);
  REQUIRE(host->state() == usb::device_state::configured);
  CHECK(warnings.empty());
  CHECK(host->address() == 1);
  REQUIRE_FALSE(fw.requests.empty());
  CHECK(fw.requests.back().request == 9);
}

TEST_CASE(
    "H573 board, PC host: SE0 at DPPU_DPD 0, J at 1, ESOF and SUSP before the host's bus reset, "
    "LCK and FN on its SOFs, FN, LCK and ISTR kept after DPPU_DPD returns to 0")
{
  constexpr std::uint64_t ms = 1000 * us;
  rig const               r;
  auto const              host = std::make_shared<usb::host>(r.port(), usb::host_options{});
  r.power_up();
  r.port().attach(host);
  r.run_for(5 * ms);
  CHECK(r.get("FNR", "RXDP") == 0);
  CHECK(r.get("FNR", "RXDM") == 0);
  CHECK(r.read("ISTR") == 0);
  CHECK(r.read("FNR") == 0);

  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  auto const pulled = r.now().ps;
  auto const at     = [&](std::uint64_t ps) { r.run_for(pulled + ps - r.now().ps); };
  CHECK(r.get("FNR", "RXDP") == 1);
  CHECK(r.get("FNR", "RXDM") == 0);
  at(ms + us);
  CHECK(r.get("ISTR", "ESOF") == 1);
  CHECK(r.get("FNR", "LSOF") == 1);
  CHECK(r.get("ISTR", "SUSP") == 0);
  at(3 * ms + us);
  CHECK(r.get("ISTR", "SUSP") == 1);
  CHECK(r.get("FNR", "LSOF") == 3);
  CHECK(r.get("FNR", "RXDP") == 1);
  CHECK(r.get("FNR", "RXDM") == 0);
  CHECK(r.get("ISTR", "RST_DCON") == 0);

  at(99 * ms + 500 * us);
  r.write("ISTR", 0);
  at(115 * ms + 500 * us);
  CHECK(r.get("ISTR", "RST_DCON") == 1);
  CHECK(r.get("ISTR", "SOF") == 1);
  CHECK(r.get("FNR", "LCK") == 1);
  CHECK(r.get("FNR", "LSOF") == 0);
  auto const first = r.get("FNR", "FN");
  r.write("ISTR", 0);
  at(120 * ms + 500 * us);
  CHECK(r.get("FNR", "FN") == first + 5);
  CHECK(r.get("ISTR", "SOF") == 1);
  CHECK(r.get("ISTR", "ESOF") == 0);
  CHECK(r.get("ISTR", "SUSP") == 0);
  CHECK(r.get("FNR", "LCK") == 1);
  CHECK(r.get("FNR", "RXDP") == 1);
  CHECK(r.get("FNR", "RXDM") == 0);

  r.write("BCDR", 0);
  auto const latched = r.read("ISTR");
  auto const frozen  = r.read("FNR");
  CHECK(r.get("FNR", "RXDP") == 0);
  CHECK(r.get("FNR", "RXDM") == 0);
  r.run_for(10 * ms);
  CHECK(r.read("ISTR") == latched);
  CHECK(r.read("FNR") == frozen);
  CHECK(r.get("FNR", "LCK") == 1);
  CHECK(r.get("FNR", "LSOF") == 0);
  r.write("ISTR", 0);
  r.run_for(5 * ms);
  CHECK(r.read("ISTR") == 0);
  CHECK(r.read("FNR") == frozen);
}

TEST_CASE(
    "a bus reset stops the frame timer while SE0 lasts, inferred, then ESOF follows 1 ms after SE0 "
    "ends and SUSP at the third ESOF with no SOF, RM0481 61.6.2")
{
  constexpr std::uint64_t ms = 1000 * us;
  rig const               r;
  r.connect();
  r.port().start_of_frame(1, r.now());
  r.run_for(ms / 2);
  auto const reset = r.now().ps;
  r.port().bus_reset(r.now());
  auto const at = [&](std::uint64_t ps) { r.run_for(reset + ps - r.now().ps); };
  at(ms / 2);
  r.write("ISTR", 0);
  at(12 * ms);
  CHECK(r.get("ISTR", "ESOF") == 0);
  CHECK(r.get("FNR", "LSOF") == 0);
  r.port().bus_reset_end(r.now());
  r.write("ISTR", 0);
  at(13 * ms - us);
  CHECK(r.get("ISTR", "ESOF") == 0);
  CHECK(r.get("ISTR", "SUSP") == 0);
  CHECK(r.get("FNR", "LSOF") == 0);
  at(13 * ms + us);
  CHECK(r.get("ISTR", "ESOF") == 1);
  CHECK(r.get("FNR", "LSOF") == 1);
  at(15 * ms - us);
  CHECK(r.get("ISTR", "SUSP") == 0);
  at(15 * ms + us);
  CHECK(r.get("ISTR", "SUSP") == 1);
  CHECK(r.get("FNR", "LSOF") == 3);
}

TEST_CASE(
    "the frame timer holds through a bus reset, restarts at each SOF, raises SUSP at the third "
    "ESOF and every fourth after it, and a SOF starts the count again")
{
  constexpr std::uint64_t ms = 1000 * us;
  rig const               r;
  r.connect();
  r.port().bus_reset(r.now());
  r.run_for(5 * ms);
  CHECK(r.get("ISTR", "ESOF") == 0);
  CHECK(r.get("ISTR", "SUSP") == 0);
  r.port().bus_reset_end(r.now());
  r.write("ISTR", 0);

  r.port().start_of_frame(1, r.now());
  r.run_for(ms);
  r.port().start_of_frame(2, r.now());
  REQUIRE(r.get("FNR", "LCK") == 1);
  auto const sof = r.now().ps;
  auto const at  = [&](std::uint64_t ps) { r.run_for(sof + ps - r.now().ps); };
  at(ms + us / 2);
  CHECK(r.get("ISTR", "ESOF") == 0);
  at(ms + 3 * us / 2);
  CHECK(r.get("ISTR", "ESOF") == 1);
  CHECK(r.get("FNR", "LSOF") == 1);
  at(3 * ms + us / 2);
  CHECK(r.get("ISTR", "SUSP") == 0);
  CHECK(r.get("FNR", "LCK") == 1);
  at(3 * ms + 3 * us / 2);
  CHECK(r.get("ISTR", "SUSP") == 1);
  CHECK(r.get("FNR", "LCK") == 0);
  r.write("ISTR", 0);
  at(5 * ms + 3 * us / 2);
  CHECK(r.get("ISTR", "ESOF") == 1);
  CHECK(r.get("ISTR", "SUSP") == 0);
  at(7 * ms + us / 2);
  CHECK(r.get("ISTR", "SUSP") == 0);
  at(7 * ms + 3 * us / 2);
  CHECK(r.get("ISTR", "SUSP") == 1);
  CHECK(r.get("FNR", "LSOF") == 3);

  r.port().start_of_frame(3, r.now());
  CHECK(r.get("FNR", "LSOF") == 0);
  r.write("ISTR", 0);
  auto const again = r.now().ps;
  r.run_for(again + 3 * ms - us - r.now().ps);
  CHECK(r.get("ISTR", "ESOF") == 1);
  CHECK(r.get("ISTR", "SUSP") == 0);
  r.run_for(3 * us);
  CHECK(r.get("ISTR", "SUSP") == 1);

  r.write("CNTR", r.mask("CNTR", "SUSPEN"));
  r.port().resume(r.now());
  CHECK(r.get("ISTR", "WKUP") == 1);
  r.write("ISTR", 0);
  r.run_for(5 * ms);
  CHECK(r.get("ISTR", "ESOF") == 0);
  CHECK(r.get("ISTR", "SUSP") == 0);
  r.port().start_of_frame(4, r.now());
  r.run_for(ms + 2 * us);
  CHECK(r.get("ISTR", "ESOF") == 1);
  r.run_for(2 * ms);
  CHECK(r.get("ISTR", "SUSP") == 1);
}

namespace
{
struct bus_sample
{
  std::uint32_t susp{};
  std::uint32_t esof{};
  std::uint32_t wkup{};
  std::uint32_t sof{};
};

auto drain_flags(rig const& r) -> bus_sample
{
  auto const istr   = r.read("ISTR");
  auto const susp   = r.mask("ISTR", "SUSP");
  auto const esof   = r.mask("ISTR", "ESOF");
  auto const wkup   = r.mask("ISTR", "WKUP");
  auto const sof    = r.mask("ISTR", "SOF");
  auto const sample = bus_sample{
      .susp = (istr & susp) != 0,
      .esof = (istr & esof) != 0,
      .wkup = (istr & wkup) != 0,
      .sof  = (istr & sof) != 0};
  r.write("ISTR", ~(istr & (susp | esof | wkup | sof)));
  return sample;
}
}

TEST_CASE(
    "H573, host suspend and resume: one SUSP at 3 ms, no ESOF or SUSP after SUSPEN, K on RXDP and "
    "RXDM for the 20 ms of the resume, one WKUP, ESOF and SUSP stay quiet until the SOFs are back")
{
  constexpr std::uint64_t ms = 1000 * us;
  rig const               r;
  usb::host_options       options;
  auto const              host = std::make_shared<usb::host>(r.port(), std::move(options));
  scripted_firmware       fw;
  r.power_up();
  r.port().attach(host);
  r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
  run_firmware(r, fw, [&] { return host->state() == usb::device_state::configured; });
  REQUIRE(host->state() == usb::device_state::configured);
  for(int slice = 0; slice < 400; ++slice)
  {
    r.run_for(25 * us);
    service(r, fw);
  }
  static_cast<void>(drain_flags(r));

  auto const at = r.now().ps;
  REQUIRE(host->suspend());
  std::uint32_t susp       = 0;
  std::uint32_t esof_after = 0;
  std::uint32_t wkup       = 0;
  bool          susp_seen  = false;
  std::uint64_t susp_at    = 0;
  auto const    poll       = [&](bool after_suspend_event) {
    r.run_for(50 * us);
    auto const flags = drain_flags(r);
    if(flags.susp != 0)
    {
      ++susp;
      susp_seen = true;
      susp_at   = r.now().ps;
      r.write("CNTR", r.mask("CNTR", "SUSPEN"));
    }
    else if(susp_seen and after_suspend_event)
    {
      esof_after += flags.esof;
    }
    wkup += flags.wkup;
    return flags;
  };
  while(r.now().ps < at + 12 * ms)
  {
    auto const flags = poll(true);
    CHECK(flags.sof == 0);
    CHECK(r.get("FNR", "RXDP") == 1);
    CHECK(r.get("FNR", "RXDM") == 0);
  }
  CHECK(susp == 1);
  CHECK(susp_at > at + 2 * ms);
  CHECK(susp_at <= at + 3 * ms + 100 * us);
  CHECK(esof_after == 0);
  CHECK(r.get("CNTR", "SUSPEN") == 1);

  auto const k = r.now().ps;
  REQUIRE(host->resume());
  CHECK(r.get("ISTR", "WKUP") == 1);
  CHECK(r.get("CNTR", "SUSPEN") == 0);
  CHECK(r.get("FNR", "RXDP") == 0);
  CHECK(r.get("FNR", "RXDM") == 1);
  while(r.now().ps < k + 20 * ms - 100 * us)
  {
    auto const flags = poll(true);
    CHECK(flags.sof == 0);
    CHECK(flags.esof == 0);
    CHECK(flags.susp == 0);
    CHECK(r.get("FNR", "RXDP") == 0);
    CHECK(r.get("FNR", "RXDM") == 1);
  }
  bool sof_seen = false;
  while(r.now().ps < k + 40 * ms)
  {
    auto const flags = poll(true);
    sof_seen         = sof_seen or flags.sof != 0;
    if(r.now().ps > k + 20 * ms + 100 * us)
    {
      CHECK(r.get("FNR", "RXDP") == 1);
      CHECK(r.get("FNR", "RXDM") == 0);
    }
    CHECK(flags.esof == 0);
    CHECK(flags.susp == 0);
  }
  CHECK(sof_seen);
  CHECK(susp == 1);
  CHECK(wkup == 1);
  CHECK(r.get("CNTR", "SUSPEN") == 0);
}

TEST_CASE(
    "a host suspend while the frame timer runs raises no SUSP at the call, the timer raises "
    "it once 3.001 ms after the last SOF, and with the timer stopped the call raises it")
{
  constexpr std::uint64_t ms = 1000 * us;
  rig const               r;
  r.connect();
  r.port().bus_reset(r.now());
  r.run_for(5 * ms);
  r.port().bus_reset_end(r.now());
  r.write("ISTR", 0);
  r.port().start_of_frame(1, r.now());
  r.port().start_of_frame(2, r.now());
  auto const sof = r.now().ps;
  r.run_for(sof + 3 * ms - r.now().ps);
  r.port().suspend(r.now());
  CHECK(r.get("ISTR", "SUSP") == 0);
  r.run_for(2 * us);
  CHECK(r.get("ISTR", "SUSP") == 1);
  r.write("ISTR", 0);
  r.run_for(500 * us);
  CHECK(r.get("ISTR", "SUSP") == 0);

  rig const stopped;
  stopped.connect();
  stopped.write("CNTR", stopped.mask("CNTR", "SUSPEN"));
  stopped.write("ISTR", 0);
  stopped.port().suspend(stopped.now());
  CHECK(stopped.get("ISTR", "SUSP") == 1);
}

TEST_CASE("a snapshot taken in the K state of a resume restores into a fresh machine in that state")
{
  constexpr std::uint64_t ms = 1000 * us;
  rig const               r;
  r.connect();
  r.port().bus_reset(r.now());
  r.run_for(5 * ms);
  r.port().bus_reset_end(r.now());
  r.port().start_of_frame(1, r.now());
  r.port().start_of_frame(2, r.now());
  r.run_for(3 * ms + 2 * us);
  REQUIRE(r.get("ISTR", "SUSP") == 1);
  r.write("CNTR", r.mask("CNTR", "SUSPEN"));
  r.port().resume(r.now());
  r.write("ISTR", 0);
  r.run_for(ms);
  REQUIRE(r.get("FNR", "RXDP") == 0);
  auto const saved = r.f->target->snapshot();

  rig const other;
  other.port().attach(other.host);
  other.f->target->restore(
      core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  other.write("ISTR", 0);
  other.run_for(10 * ms);
  CHECK(other.get("ISTR", "ESOF") == 0);
  CHECK(other.get("ISTR", "SUSP") == 0);
  CHECK(other.get("FNR", "RXDP") == 0);
  CHECK(other.get("FNR", "RXDM") == 1);
  other.port().start_of_frame(3, other.now());
  CHECK(other.get("FNR", "RXDP") == 1);
  CHECK(other.get("FNR", "RXDM") == 0);
  other.run_for(ms + 2 * us);
  CHECK(other.get("ISTR", "ESOF") == 1);
}

TEST_CASE(
    "a bus reset or a lost pull-up ends the K state of a resume, the lines read idle again and "
    "the frame timer restarts")
{
  constexpr std::uint64_t ms = 1000 * us;
  for(auto const by_reset : {true, false})
  {
    CAPTURE(by_reset);
    rig const r;
    r.connect();
    r.port().bus_reset(r.now());
    r.run_for(5 * ms);
    r.port().bus_reset_end(r.now());
    r.port().start_of_frame(1, r.now());
    r.port().start_of_frame(2, r.now());
    r.run_for(3 * ms + 2 * us);
    REQUIRE(r.get("ISTR", "SUSP") == 1);
    r.write("CNTR", r.mask("CNTR", "SUSPEN"));
    r.port().resume(r.now());
    REQUIRE(r.get("FNR", "RXDP") == 0);
    REQUIRE(r.get("FNR", "RXDM") == 1);
    if(by_reset)
    {
      r.port().bus_reset(r.now());
      r.run_for(ms);
      r.port().bus_reset_end(r.now());
    }
    else
    {
      r.write("BCDR", 0);
      r.run_for(ms);
      r.write("BCDR", r.mask("BCDR", "DPPU_DPD"));
    }
    CHECK(r.get("FNR", "RXDP") == 1);
    CHECK(r.get("FNR", "RXDM") == 0);
    r.write("ISTR", 0);
    r.run_for(ms - us);
    CHECK(r.get("ISTR", "ESOF") == 0);
    r.run_for(3 * us);
    CHECK(r.get("ISTR", "ESOF") == 1);
  }
}
