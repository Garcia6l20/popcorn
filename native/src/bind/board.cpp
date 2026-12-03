#include "board.hpp"
#include "../periph/stm32/die_temperature.hpp"
#include "../periph/stm32/pin_range.hpp"
#include "gil_locks.hpp"
#include "machine.hpp"
#include "python_callable.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/scheduler.hpp>
#include <popcorn/periph/i2c.hpp>
#include <popcorn/periph/spi.hpp>
#include <popcorn/periph/stm32/clock_output.hpp>
#include <popcorn/periph/stm32/i2c.hpp>
#include <popcorn/periph/stm32/ramcfg.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace popcorn::bind
{
namespace
{
constexpr std::uint8_t  i2c_start     = 0;
constexpr std::uint8_t  i2c_write     = 1;
constexpr std::uint8_t  i2c_read      = 2;
constexpr std::uint8_t  i2c_stop      = 3;
constexpr std::uint64_t i2c_latest_ps = std::uint64_t{1} << 63;
}

uart_queue::uart_queue(
    periph::uart_port&  port,
    core::reset_counter resets,
    detail::alive_flag  alive,
    detail::host_ref    host)
    : port_{&port}, endpoint_{std::make_shared<detail::queue_endpoint>(std::move(resets))},
      alive_{std::move(alive)}, host_{std::move(host)}
{
  port.attach(endpoint_);
}

auto uart_queue::port() const -> periph::uart_port&
{
  detail::require_alive(alive_, "uart", "a UART whose machine still exists");
  return *port_;
}

namespace
{
auto frames_of(reflex::py::nb::bytes const& data) -> std::vector<std::uint16_t>
{
  auto const bytes = std::span{static_cast<std::uint8_t const*>(data.data()), data.size()};
  return {bytes.begin(), bytes.end()};
}
}

uart_device_link::uart_device_link(
    periph::uart_port& port,
    detail::alive_flag alive,
    detail::host_ref   host)
    : port_{&port}, alive_{std::move(alive)}, host_{std::move(host)}
{}

void uart_device_link::send(
    reflex::py::nb::bytes const& data,
    std::uint64_t                at_ps,
    bool                         ignores_rts,
    std::uint32_t                baud,
    std::uint32_t                parity,
    std::uint32_t                half_stops)
{
  detail::require_alive(alive_, "uart", "a UART whose machine still exists");
  periph::line_format const line{
      .baud = baud, .parity = static_cast<periph::line_parity>(parity), .half_stops = half_stops};
  auto frames = frames_of(data)
              | std::views::transform([ignores_rts, line](std::uint16_t word) {
                  return periph::host_frame{.data = word, .ignores_rts = ignores_rts, .line = line};
                })
              | std::ranges::to<std::vector>();
  if(frames.empty())
  {
    return;
  }
  frames.front().start_ps = at_ps;
  detail::host_access(host_, [&] { port_->receive_frames(frames); });
}

void uart_device_link::send_break(std::uint64_t at_ps)
{
  detail::require_alive(alive_, "uart", "a UART whose machine still exists");
  std::array<periph::host_frame, 1> const frame{
      {{.kind = periph::frame_kind::brk, .start_ps = at_ps}}};
  detail::host_access(host_, [&] { port_->receive_frames(frame); });
}

void uart_device_link::set_cts(bool ready, std::uint64_t at_ps)
{
  detail::require_alive(alive_, "uart", "a UART whose machine still exists");
  detail::host_access(host_, [&] { port_->set_cts_stamped(ready, vtime{at_ps}); });
}

auto uart_device_link::rts_ready() const -> bool
{
  detail::require_alive(alive_, "uart", "a UART whose machine still exists");
  return detail::host_access(host_, [&] { return port_->ready_to_receive(); });
}

struct virtual_loop_port::fire_state
{
  detail::callback_cell                    cell;
  std::shared_ptr<detail::python_callable> relay;
};

virtual_loop_port::virtual_loop_port(
    core::machine&         engine,
    detail::alive_flag     alive,
    detail::plain_flag     collected,
    detail::host_ref       host,
    reflex::py::nb::object cell,
    reflex::py::nb::object relay)
    : engine_{&engine}, alive_{alive}, host_{std::move(host)}, fire_{std::make_shared<fire_state>()}
{
  fire_->cell.run_in(std::move(cell), std::move(alive), std::move(collected));
  fire_->relay = detail::held_bare(std::move(relay));
}

void virtual_loop_port::arm(std::uint64_t board_ps)
{
  detail::require_alive(alive_, "loop", "a loop whose machine still exists");
  detail::host_access(host_, [&] {
    if(not std::exchange(installed_, true))
    {
      engine_->set_loop_handler([fire = fire_](std::uint64_t stamp) {
        detail::gil_entry const gil;
        fire->cell.call([&] { return fire->relay->fn(stamp); });
      });
    }
    engine_->arm_loop(board_ps);
  });
}

auto virtual_loop_port::command_post(std::uint64_t id, std::uint64_t at_ps) const -> access_op
{
  detail::require_alive(alive_, "loop", "a loop whose machine still exists");
  return access_op{[fire = fire_, id, at_ps](core::machine& target) -> op_value {
    auto const&             clock = target.virtual_clock();
    auto const              base  = clock.board_time().ps - clock.time().ps;
    detail::gil_entry const gil;
    fire->cell.call([&] { return fire->relay->fn(base + at_ps, id); });
    return std::monostate{};
  }};
}

void virtual_loop_port::disarm()
{
  detail::require_alive(alive_, "loop", "a loop whose machine still exists");
  detail::host_access(host_, [&] { engine_->disarm_loop(); });
}

auto virtual_loop_port::board_time_ps() const -> std::uint64_t
{
  detail::require_alive(alive_, "loop", "a loop whose machine still exists");
  return detail::host_access(host_, [&] { return engine_->virtual_clock().board_time().ps; });
}

auto virtual_loop_port::board_base_ps() const -> std::uint64_t
{
  detail::require_alive(alive_, "loop", "a loop whose machine still exists");
  return detail::host_access(host_, [&] {
    auto const& clock = engine_->virtual_clock();
    return clock.board_time().ps - clock.time().ps;
  });
}

struct pin_watch::fire_state
{
  detail::callback_cell                    cell;
  std::shared_ptr<detail::python_callable> relay;
};

pin_watch::pin_watch(
    periph::stm32::subscription watch,
    detail::host_ref            host,
    std::shared_ptr<fire_state> fire) noexcept
    : watch_{std::make_shared<periph::stm32::subscription>(std::move(watch))},
      host_{std::move(host)}, fire_{std::move(fire)}
{}

pin_watch::~pin_watch()
{
  if(watch_ != nullptr)
  {
    detail::retire(host_, [owned = std::move(watch_)] { owned->reset(); });
  }
}

void pin_watch::remove()
{
  detail::host_access_if_alive(host_, [this] { watch_->reset(); });
}

auto pin_watch::active() const noexcept -> bool
{
  return watch_ != nullptr and not detail::host_gone(host_) and watch_->active();
}

auto uart_device_link::has_flow_control() const -> bool
{
  detail::require_alive(alive_, "uart", "a UART whose machine still exists");
  return port_->has_flow_control();
}

void uart_queue::send(reflex::py::nb::bytes const& data)
{
  auto const frames = frames_of(data);
  auto&      uart   = port();
  detail::host_access(host_, [&] { uart.receive(frames); }, {.lands = true});
}

auto uart_queue::command_send(reflex::py::nb::bytes const& data, std::uint8_t error) const
    -> access_op
{
  auto const tag = static_cast<periph::uart_error>(error);
  if(not is_enumerator(tag))
  {
    throw config_error("uart", 0, "error", "a UartError value");
  }
  std::ignore = port();
  auto link   = *this;
  link.host_.reset();
  auto frames = frames_of(data)
              | std::views::transform([tag](std::uint16_t word) {
                  return periph::host_frame{.data = word, .error = tag};
                })
              | std::ranges::to<std::vector>();
  return detail::link_op(
      [link = std::move(link), frames = std::move(frames)] { link.port().receive_frames(frames); });
}

auto uart_queue::command_break() const -> access_op
{
  std::ignore = port();
  auto link   = *this;
  link.host_.reset();
  return detail::link_op([link = std::move(link)] {
    std::array<periph::host_frame, 1> const frame{{{.kind = periph::frame_kind::brk}}};
    link.port().receive_frames(frame);
  });
}

auto uart_queue::command_set_cts(bool ready, std::optional<std::uint64_t> at_ps) const -> access_op
{
  std::ignore = port();
  auto link   = *this;
  link.host_.reset();
  return detail::machine_op([link = std::move(link), ready, at_ps](core::machine& target) {
    link.port().set_cts(ready, at_ps ? vtime{*at_ps} : target.virtual_clock().time());
  });
}

auto uart_queue::cts_settled_ready() const -> bool
{
  auto& uart = port();
  return detail::host_access(host_, [&] { return uart.cts_ready() and uart.pending_cts() == 0; });
}

auto uart_queue::rts_ready() const -> bool
{
  auto& uart = port();
  return detail::host_access(host_, [&] { return uart.ready_to_receive(); });
}

namespace
{
template <typename Port>
auto live_port(Port* port, detail::alive_flag const& alive, char const* what) -> Port&
{
  detail::require_alive(alive, what, "a link whose machine still exists");
  return *port;
}
}

auto uart_queue::queued() const -> std::uint64_t
{
  auto& uart = port();
  return detail::host_access(host_, [&] { return uart.queued(); });
}

auto uart_queue::op_queued() const -> access_op
{
  return detail::link_op(
      [uart = &port(), alive = alive_] { return live_port(uart, alive, "uart").queued(); });
}

auto uart_queue::available_tagged() const -> std::pair<std::uint64_t, std::uint64_t>
{
  auto& queue = *endpoint_;
  return detail::link_locked(queue, [&](core::link_guard const& held) {
    return std::pair{queue.available(held), queue.resets()};
  });
}

auto uart_queue::available() const -> std::uint64_t
{
  return detail::link_locked(
      *endpoint_, [&](core::link_guard const& held) { return endpoint_->available(held); });
}

auto uart_queue::peek(std::uint64_t start, std::uint64_t count) const -> reflex::py::nb::bytes
{
  auto const copied = detail::link_locked(*endpoint_, [&](core::link_guard const& held) {
    return endpoint_->peek(held, start, count);
  });
  return reflex::py::nb::bytes(copied.data(), copied.size());
}

auto uart_queue::drain(std::uint64_t count) -> std::vector<uart_frame>
{
  return drain_until(count, std::numeric_limits<std::uint64_t>::max(), std::nullopt);
}

auto uart_queue::drain_until(
    std::uint64_t                count,
    std::uint64_t                until_ps,
    std::optional<std::uint64_t> resets) -> std::vector<uart_frame>
{
  auto const taken = detail::link_locked(*endpoint_, [&](core::link_guard const& held) {
    return endpoint_->take(held, count, until_ps, resets);
  });
  return taken
       | std::views::transform([](detail::queued_uart_frame const& frame) {
           return uart_frame{.data = frame.data, .at_ps = frame.at_ps, .brk = frame.brk};
         })
       | std::ranges::to<std::vector>();
}

auto uart_queue::dropped() const -> std::uint64_t
{
  return detail::link_locked(
      *endpoint_, [&](core::link_guard const& held) { return endpoint_->dropped(held); });
}

void uart_queue::set_frame_limit(std::uint64_t limit)
{
  if(limit == 0)
  {
    throw config_error("uart", 0, "limit", "a frame limit of at least 1");
  }
  detail::link_locked(
      *endpoint_, [&](core::link_guard const& held) { endpoint_->set_limit(held, limit); });
}

auto uart_queue::bridged_link() const -> std::unique_ptr<detail::pty_link>
{
  return std::make_unique<detail::uart_pty_link>(port(), endpoint_);
}

auto uart_queue::native_port() const -> periph::uart_port&
{
  return port();
}

auto uart_queue::endpoint() const noexcept -> std::shared_ptr<detail::queue_endpoint> const&
{
  return endpoint_;
}

audio_link::audio_link(
    periph::stm32::audio_port& port,
    periph::stm32::audio_block block,
    std::uint32_t              decimation,
    std::uint32_t              external_frame_hz,
    bool                       clock_wired,
    core::reset_counter        resets,
    detail::alive_flag         alive,
    detail::host_ref           host)
    : endpoint_{std::make_shared<detail::audio_queue_endpoint>(std::move(resets))}, port_{&port},
      block_{block}, alive_{std::move(alive)}, host_{std::move(host)}
{
  port.attach(
      block, {.endpoint          = endpoint_,
              .decimation        = decimation,
              .external_frame_hz = external_frame_hz,
              .clock_wired       = clock_wired});
}

auto audio_link::endpoint() const -> detail::audio_queue_endpoint&
{
  detail::require_alive(alive_, "audio", "an SAI whose machine still exists");
  return *endpoint_;
}

auto audio_link::port() const -> periph::stm32::audio_port&
{
  detail::require_alive(alive_, "audio", "an SAI whose machine still exists");
  return *port_;
}

void audio_link::set_external_frame_hz(std::uint32_t frame_hz)
{
  auto& sai = port();
  detail::host_access(host_, [&] { sai.set_external_clock(block_, frame_hz); });
}

auto audio_link::external_frame_hz() const -> std::uint32_t
{
  auto& sai = port();
  return detail::host_access(host_, [&] { return sai.external_clock(block_); });
}

auto audio_link::op_external_frame_hz() const -> access_op
{
  return detail::link_op([sai = &port(), alive = alive_, block = block_] {
    return live_port(sai, alive, "audio").external_clock(block);
  });
}

auto audio_link::op_set_external_frame_hz(std::uint32_t frame_hz) const -> access_op
{
  return detail::link_op([sai = &port(), alive = alive_, block = block_, frame_hz] {
    live_port(sai, alive, "audio").set_external_clock(block, frame_hz);
  });
}

auto audio_link::available_tagged() const -> std::pair<std::uint64_t, std::uint64_t>
{
  auto& queue = endpoint();
  return detail::link_locked(queue, [&](core::link_guard const& held) {
    return std::pair{queue.available(held), queue.resets()};
  });
}

auto audio_link::available() const -> std::uint64_t
{
  auto& queue = endpoint();
  return detail::link_locked(
      queue, [&](core::link_guard const& held) { return queue.available(held); });
}

auto audio_link::dropped() const -> std::uint64_t
{
  auto& queue = endpoint();
  return detail::link_locked(
      queue, [&](core::link_guard const& held) { return queue.dropped(held); });
}

auto audio_link::queued() const -> std::uint64_t
{
  auto& queue = *endpoint_;
  return detail::link_locked(
      queue, [&](core::link_guard const& held) { return queue.queued(held); });
}

namespace
{
auto record_of(detail::queued_audio_frame&& frame) -> audio_record
{
  auto const& format = frame.format;
  auto const  starts = std::span{format.slot_starts}.first(
      std::min<std::size_t>(format.slot_count, format.slot_starts.size()));
  return audio_record{
      .slots            = std::move(frame.slots),
      .data_bits        = format.data_bits,
      .active_slots     = format.active_slots,
      .mono             = format.mono,
      .at_ps            = frame.at_ps,
      .frame_bits       = format.frame_bits,
      .slot_bits        = format.slot_bits,
      .first_bit_offset = format.first_bit_offset,
      .fs_definition    = format.fs_definition,
      .fs_offset        = format.fs_offset,
      .fs_active_high   = format.fs_active_high,
      .fs_active_bits   = format.fs_active_bits,
      .slot_starts      = {starts.begin(), starts.end()},
  };
}
}

auto audio_link::receive_layout() const -> std::optional<audio_record>
{
  auto& queue = endpoint();
  return detail::link_locked(
             queue, [&](core::link_guard const& held) { return queue.received(held); })
      .transform([](detail::queued_audio_frame frame) { return record_of(std::move(frame)); });
}

auto audio_link::drain(std::uint64_t count) -> std::vector<audio_record>
{
  return drain_until(count, std::numeric_limits<std::uint64_t>::max(), std::nullopt);
}

auto audio_link::drain_until(
    std::uint64_t                count,
    std::uint64_t                until_ps,
    std::optional<std::uint64_t> resets) -> std::vector<audio_record>
{
  auto& queue = endpoint();
  auto  taken = detail::link_locked(queue, [&](core::link_guard const& held) {
    return queue.take(held, count, until_ps, resets);
  });
  return taken
       | std::views::as_rvalue
       | std::views::transform(record_of)
       | std::ranges::to<std::vector>();
}

auto audio_link::starved() const -> std::uint64_t
{
  auto& queue = *endpoint_;
  return detail::link_locked(
      queue, [&](core::link_guard const& held) { return queue.starved(held); });
}

void audio_link::set_hook(std::function<void(std::uint64_t)> hook) const
{
  auto&      queue    = endpoint();
  auto const replaced = detail::link_locked(
      queue, [&](core::link_guard const& held) { return queue.set_hook(held, std::move(hook)); });
}

void audio_link::write(std::vector<std::uint32_t> const& words)
{
  auto& queue = endpoint();
  detail::link_locked(queue, [&](core::link_guard const& held) { queue.write(held, words); });
}

auto audio_link::command_write(std::vector<std::uint32_t> const& words) const -> access_op
{
  std::ignore = endpoint();
  auto link   = *this;
  link.host_.reset();
  return detail::link_op([link = std::move(link), words] {
    auto& queue = link.endpoint();
    detail::link_locked(queue, [&](core::link_guard const& held) { queue.write(held, words); });
  });
}

void audio_link::discard()
{
  auto& queue = endpoint();
  detail::link_locked(queue, [&](core::link_guard const& held) { queue.discard(held); });
}

void audio_link::set_frame_limit(std::uint64_t limit)
{
  if(limit == 0)
  {
    throw config_error("audio", 0, "limit", "a frame limit of at least 1");
  }
  auto& queue = endpoint();
  detail::link_locked(queue, [&](core::link_guard const& held) { queue.set_limit(held, limit); });
}

auto machine_handle::audio_names() const -> std::vector<std::string>
{
  return port_names<periph::stm32::audio_port>();
}

auto machine_handle::attach_audio(
    std::string const& peripheral,
    std::string const& block,
    std::uint32_t      decimation,
    std::uint32_t      external_frame_hz,
    bool               clock_wired) -> audio_link
{
  auto* const port = dynamic_cast<periph::stm32::audio_port*>(engine().model(peripheral));
  if(port == nullptr)
  {
    throw model_error(peripheral, "", 0);
  }
  if(block != "A" and block != "B")
  {
    throw config_error(peripheral, 0, "block", std::format("an audio block A or B, not {}", block));
  }
  auto const which = block == "A" ? periph::stm32::audio_block::a : periph::stm32::audio_block::b;
  return access([&](core::machine& target) {
    return audio_link{
        *port,  which, decimation, external_frame_hz, clock_wired, target.reset_counter(),
        alive_, slot_};
  });
}

void machine_handle::audio_frame_hook(audio_link const& link, reflex::py::nb::object relay)
{
  if(relay.is_none())
  {
    link.set_hook({});
    return;
  }
  auto fire = std::make_shared<pin_watch::fire_state>();
  fire->cell.run_in(models_cell_, alive_, collected_);
  fire->relay = detail::held_bare(std::move(relay));
  link.set_hook([fire](std::uint64_t end_ps) {
    detail::gil_entry const gil;
    fire->cell.call([&] { return fire->relay->fn(end_ps); });
  });
}

auto machine_handle::uart_names() const -> std::vector<std::string>
{
  return port_names<periph::uart_port>();
}

auto machine_handle::attach_uart(std::string const& peripheral) -> uart_queue
{
  auto* const port = dynamic_cast<periph::uart_port*>(engine().model(peripheral));
  if(port == nullptr)
  {
    throw model_error(peripheral, "", 0);
  }
  return access([&](core::machine& target) {
    return uart_queue{*port, target.reset_counter(), alive_, slot_};
  });
}

auto machine_handle::uart_device_link_of(std::string const& peripheral) -> uart_device_link
{
  auto* const port = dynamic_cast<periph::uart_port*>(engine().model(peripheral));
  if(port == nullptr)
  {
    throw model_error(peripheral, "", 0);
  }
  return uart_device_link{*port, alive_, slot_};
}

auto machine_handle::virtual_loop_port_of(reflex::py::nb::object relay) -> virtual_loop_port
{
  return virtual_loop_port{engine(), alive_, collected_, slot_, models_cell_, std::move(relay)};
}

auto machine_handle::gpio_watch(
    std::string const&     peripheral,
    std::uint8_t           pin,
    reflex::py::nb::object relay) -> pin_watch
{
  auto fire = std::make_shared<pin_watch::fire_state>();
  fire->cell.run_in(models_cell_, alive_, collected_);
  fire->relay = detail::held_bare(std::move(relay));
  return access([&](core::machine&) {
    auto& port = gpio(peripheral, pin);
    return pin_watch{
        port.watch(
            pin,
            [fire](bool level, vtime at) {
              detail::gil_entry const gil;
              fire->cell.call([&] { return fire->relay->fn(level, at.ps); });
            }),
        slot_, fire};
  });
}

void machine_handle::gpio_drive_stamped(
    std::string const& peripheral,
    std::uint8_t       pin,
    bool               level,
    std::uint64_t      at_ps)
{
  access(
      [&](core::machine&) { gpio(peripheral, pin).drive_stamped(pin, level, vtime{at_ps}); },
      {.stamp = vtime{at_ps}});
}

auto machine_handle::gpio(std::string const& peripheral, std::uint8_t pin) const
    -> periph::stm32::gpio_port&
{
  auto* const port = dynamic_cast<periph::stm32::gpio_port*>(engine().model(peripheral));
  if(port == nullptr)
  {
    throw model_error(peripheral, "", 0);
  }
  if(pin >= port->pin_count())
  {
    throw config_error(peripheral, 0, "pin", periph::stm32::pin_range_text(port->pin_count()));
  }
  if((port->bonded_pins() >> pin & 1U) == 0)
  {
    throw config_error(
        peripheral, 0, "pin",
        periph::stm32::unbonded_pin_text(
            engine().description().part, peripheral, pin, port->bonded_pins()));
  }
  return *port;
}

namespace
{
auto gpio_drive_body(periph::stm32::gpio_port& port, std::uint8_t pin, std::optional<bool> level)
{
  return [port = &port, pin, level](core::machine&) { port->drive(pin, level); };
}

auto gpio_level_body(periph::stm32::gpio_port& port, std::uint8_t pin)
{
  return [port = &port, pin](core::machine&) { return port->level(pin); };
}

auto gpio_drive_volts_body(
    periph::stm32::gpio_port&    port,
    std::uint8_t                 pin,
    std::optional<std::uint32_t> microvolts)
{
  return [port = &port, pin, microvolts](core::machine&) { port->drive_analog(pin, microvolts); };
}

auto gpio_volts_body(periph::stm32::gpio_port& port, std::uint8_t pin)
{
  return [port = &port, pin](core::machine&) { return port->analog_level(pin); };
}

auto gpio_mode_body(periph::stm32::gpio_port& port, std::uint8_t pin)
{
  return [port = &port, pin](core::machine&) { return port->mode(pin); };
}

auto gpio_alternate_body(periph::stm32::gpio_port& port, std::uint8_t pin)
{
  return [port = &port, pin](core::machine&) { return port->alternate(pin); };
}

auto adc_drive_body(
    periph::stm32::analog_port&   port,
    periph::stm32::analog_channel channel,
    std::uint32_t                 microvolts)
{
  return [port = &port, channel, microvolts](core::machine&) { port->drive(channel, microvolts); };
}

auto adc_input_body(periph::stm32::analog_port& port, periph::stm32::analog_channel channel)
{
  return [port = &port, channel](core::machine&) { return port->input(channel); };
}
}

void machine_handle::gpio_drive(
    std::string const&  peripheral,
    std::uint8_t        pin,
    std::optional<bool> level)
{
  access(
      [&](core::machine& target) { gpio_drive_body(gpio(peripheral, pin), pin, level)(target); },
      {.lands = true});
}

void machine_handle::gpio_drive_volts(
    std::string const&           peripheral,
    std::uint8_t                 pin,
    std::optional<std::uint32_t> microvolts)
{
  access(
      [&](core::machine& target) {
        gpio_drive_volts_body(gpio(peripheral, pin), pin, microvolts)(target);
      },
      {.lands = true});
}

auto machine_handle::gpio_volts(std::string const& peripheral, std::uint8_t pin) const
    -> std::uint32_t
{
  return access(
      [&](core::machine& target) { return gpio_volts_body(gpio(peripheral, pin), pin)(target); });
}

auto machine_handle::op_gpio_volts(std::string const& peripheral, std::uint8_t pin) const
    -> access_op
{
  return detail::machine_op(gpio_volts_body(gpio(peripheral, pin), pin));
}

auto machine_handle::op_gpio_drive_volts(
    std::string const&           peripheral,
    std::uint8_t                 pin,
    std::optional<std::uint32_t> microvolts) const -> access_op
{
  return detail::machine_op(gpio_drive_volts_body(gpio(peripheral, pin), pin, microvolts));
}

auto machine_handle::gpio_level(std::string const& peripheral, std::uint8_t pin) const -> bool
{
  return access(
      [&](core::machine& target) { return gpio_level_body(gpio(peripheral, pin), pin)(target); });
}

auto machine_handle::gpio_clock(std::string const& peripheral, std::uint8_t pin) const
    -> std::uint64_t
{
  return access([&](core::machine&) {
    static_cast<void>(gpio(peripheral, pin));
    return clock_outputs().clock_hz(peripheral, pin);
  });
}

auto machine_handle::gpio_clock_watch(
    std::string const&     peripheral,
    std::uint8_t           pin,
    reflex::py::nb::object relay) -> pin_watch
{
  auto fire = std::make_shared<pin_watch::fire_state>();
  fire->cell.run_in(models_cell_, alive_, collected_);
  fire->relay = detail::held_bare(std::move(relay));
  return access([&](core::machine&) {
    static_cast<void>(gpio(peripheral, pin));
    return pin_watch{
        clock_outputs().watch_clock(
            peripheral, pin,
            [fire](std::uint64_t hz, vtime at) {
              detail::gil_entry const gil;
              fire->cell.call([&] { return fire->relay->fn(hz, at.ps); });
            }),
        slot_, fire};
  });
}

auto machine_handle::clock_outputs() const -> periph::stm32::clock_output_port&
{
  auto* const port = dynamic_cast<periph::stm32::clock_output_port*>(engine().model("RCC"));
  if(port == nullptr)
  {
    throw model_error("RCC", "", 0);
  }
  return *port;
}

auto machine_handle::gpio_mode(std::string const& peripheral, std::uint8_t pin) const
    -> periph::stm32::pin_mode
{
  return access(
      [&](core::machine& target) { return gpio_mode_body(gpio(peripheral, pin), pin)(target); });
}

auto machine_handle::analog(std::string const& peripheral) const -> periph::stm32::analog_port&
{
  auto* const port = dynamic_cast<periph::stm32::analog_port*>(engine().model(peripheral));
  if(port == nullptr)
  {
    throw model_error(peripheral, "", 0);
  }
  return *port;
}

void machine_handle::adc_drive(
    std::string const&         peripheral,
    std::uint8_t               channel,
    periph::stm32::analog_bank bank,
    std::uint32_t              microvolts)
{
  access(
      [&](core::machine& target) {
        auto const key = periph::stm32::analog_channel{channel, bank};
        adc_drive_body(analog(peripheral, key), key, microvolts)(target);
      },
      {.lands = true});
}

auto machine_handle::adc_input(
    std::string const&         peripheral,
    std::uint8_t               channel,
    periph::stm32::analog_bank bank) const -> std::uint32_t
{
  return access([&](core::machine& target) {
    auto const key = periph::stm32::analog_channel{channel, bank};
    return adc_input_body(analog(peripheral, key), key)(target);
  });
}

auto machine_handle::adc_channels(std::string const& peripheral, periph::stm32::analog_bank bank)
    const -> std::uint32_t
{
  return analog(peripheral).external_channels(bank);
}

auto machine_handle::adc_bonded_channels(
    std::string const&         peripheral,
    periph::stm32::analog_bank bank) const -> std::uint32_t
{
  return analog(peripheral).bonded_channels(bank);
}

auto machine_handle::analog(std::string const& peripheral, periph::stm32::analog_channel channel)
    const -> periph::stm32::analog_port&
{
  auto&      port     = analog(peripheral);
  auto const bank_b   = channel.bank == periph::stm32::analog_bank::b;
  auto const suffix   = bank_b ? "b" : "";
  auto const external = port.external_channels(channel.bank);
  if(bank_b and external == 0)
  {
    throw config_error(peripheral, 0, "bank", "bank A, the ADC has one bank");
  }
  if(channel.number >= 32 or (external >> channel.number & 1U) == 0)
  {
    auto const shared =
        bank_b
        and channel.number < 32
        and (port.external_channels(periph::stm32::analog_bank::a) >> channel.number & 1U) != 0;
    throw config_error(
        peripheral, 0, "channel",
        std::format(
            "{}, one of {}, not {}{}{}",
            bank_b ? "a bank B channel on a pad of its own" : "an external channel",
            periph::stm32::bit_list_text(external, suffix), channel.number, suffix,
            shared ? std::format(", which shares the pad of bank A channel {}", channel.number)
                   : ""));
  }
  auto const bonded = port.bonded_channels(channel.bank);
  if((bonded >> channel.number & 1U) == 0)
  {
    throw config_error(
        peripheral, 0, "channel",
        periph::stm32::unbonded_channel_text(
            engine().description().part, peripheral, channel, bonded));
  }
  return port;
}

auto machine_handle::entropy(std::string const& peripheral) const -> periph::stm32::entropy_source&
{
  auto* const source = dynamic_cast<periph::stm32::entropy_source*>(engine().model(peripheral));
  if(source == nullptr)
  {
    throw model_error(peripheral, "", 0);
  }
  return *source;
}

auto machine_handle::rng_seed(std::string const& peripheral) const -> std::uint64_t
{
  return access([&](core::machine&) { return entropy(peripheral).seed(); });
}

auto machine_handle::rng_drawn(std::string const& peripheral) const -> std::uint64_t
{
  return access([&](core::machine&) { return entropy(peripheral).drawn(); });
}

auto machine_handle::rng_queued(std::string const& peripheral) const -> std::uint64_t
{
  return access(
      [&](core::machine&) { return static_cast<std::uint64_t>(entropy(peripheral).queued()); });
}

void machine_handle::rng_queue(
    std::string const&                peripheral,
    std::vector<std::uint32_t> const& words)
{
  access([&](core::machine&) { entropy(peripheral).queue(words); }, {.lands = true});
}

auto machine_handle::rng_stuck(std::string const& peripheral) const -> std::optional<std::uint32_t>
{
  return access([&](core::machine&) { return entropy(peripheral).stuck(); });
}

void machine_handle::rng_set_stuck(std::string const& peripheral, std::optional<std::uint32_t> word)
{
  access([&](core::machine&) { entropy(peripheral).set_stuck(word); });
}

auto machine_handle::rng_seed_fault(std::string const& peripheral) const -> bool
{
  return access([&](core::machine&) { return entropy(peripheral).seed_fault(); });
}

void machine_handle::rng_set_seed_fault(std::string const& peripheral, bool fault)
{
  access([&](core::machine&) { entropy(peripheral).set_seed_fault(fault); });
}

auto machine_handle::rng_seed_fault_after(std::string const& peripheral) const
    -> std::optional<std::uint64_t>
{
  return access([&](core::machine&) { return entropy(peripheral).seed_fault_after(); });
}

void machine_handle::rng_set_seed_fault_after(
    std::string const&           peripheral,
    std::optional<std::uint64_t> words)
{
  access([&](core::machine&) { entropy(peripheral).set_seed_fault_after(words); });
}

auto machine_handle::rng_clock_fault(std::string const& peripheral) const -> bool
{
  return access([&](core::machine&) { return entropy(peripheral).clock_fault(); });
}

void machine_handle::rng_set_clock_fault(std::string const& peripheral, bool fault)
{
  access([&](core::machine&) { entropy(peripheral).set_clock_fault(fault); }, {.lands = true});
}

auto machine_handle::rng_clock_fault_after(std::string const& peripheral) const
    -> std::optional<std::uint64_t>
{
  return access([&](core::machine&) { return entropy(peripheral).clock_fault_after(); });
}

void machine_handle::rng_set_clock_fault_after(
    std::string const&           peripheral,
    std::optional<std::uint64_t> words)
{
  access([&](core::machine&) { entropy(peripheral).set_clock_fault_after(words); });
}

namespace
{
auto die_source(core::machine& machine) -> periph::stm32::die_temperature_source&
{
  periph::stm32::die_temperature_source* source = nullptr;
  try
  {
    source = dynamic_cast<periph::stm32::die_temperature_source*>(machine.model("ANALOG"));
  }
  catch(config_error const&)
  {
    source = nullptr;
  }
  if(source == nullptr)
  {
    throw model_error("ANALOG", "", 0);
  }
  return *source;
}
}

auto machine_handle::die_temperature() const -> double
{
  return access([&](core::machine& machine) { return die_source(machine).celsius(); });
}

void machine_handle::set_die_temperature(double celsius)
{
  access([&](core::machine& machine) { die_source(machine).set_celsius(celsius); });
}

void machine_handle::ramcfg_raise_ecc_error(
    std::string const& peripheral,
    std::string const& sram,
    std::uint32_t      address,
    bool               double_error)
{
  access(
      [&](core::machine& machine) {
        auto* const hook =
            dynamic_cast<periph::stm32::ecc_error_injector*>(machine.model(peripheral));
        if(hook == nullptr)
        {
          throw model_error(peripheral, "", 0);
        }
        hook->raise_ecc_error(sram, address, double_error);
      },
      {.lands = true});
}

void machine_handle::ramcfg_inject_ecc_error(
    std::string const& peripheral,
    std::uint32_t      address,
    std::uint32_t      data_mask,
    std::uint8_t       check_mask)
{
  access(
      [&](core::machine& machine) {
        auto* const hook =
            dynamic_cast<periph::stm32::ecc_error_injector*>(machine.model(peripheral));
        if(hook == nullptr)
        {
          throw model_error(peripheral, "", 0);
        }
        hook->inject_ecc_error(address, data_mask, check_mask);
      },
      {.lands = true});
}

auto machine_handle::gpio_alternate(std::string const& peripheral, std::uint8_t pin) const
    -> std::uint8_t
{
  return access([&](core::machine& target) {
    return gpio_alternate_body(gpio(peripheral, pin), pin)(target);
  });
}

auto machine_handle::op_gpio_level(std::string const& peripheral, std::uint8_t pin) const
    -> access_op
{
  return detail::machine_op(gpio_level_body(gpio(peripheral, pin), pin));
}

auto machine_handle::op_gpio_drive(
    std::string const&  peripheral,
    std::uint8_t        pin,
    std::optional<bool> level) const -> access_op
{
  return detail::machine_op(gpio_drive_body(gpio(peripheral, pin), pin, level));
}

auto machine_handle::op_gpio_mode(std::string const& peripheral, std::uint8_t pin) const
    -> access_op
{
  return detail::machine_op(gpio_mode_body(gpio(peripheral, pin), pin));
}

auto machine_handle::op_gpio_alternate(std::string const& peripheral, std::uint8_t pin) const
    -> access_op
{
  return detail::machine_op(gpio_alternate_body(gpio(peripheral, pin), pin));
}

auto machine_handle::op_adc_input(
    std::string const&         peripheral,
    std::uint8_t               channel,
    periph::stm32::analog_bank bank) const -> access_op
{
  auto const key = periph::stm32::analog_channel{channel, bank};
  return detail::machine_op(adc_input_body(analog(peripheral, key), key));
}

auto machine_handle::command_i2c_hold(
    std::string const&           peripheral,
    std::optional<std::uint64_t> at_ps,
    std::uint64_t                for_ps) const -> access_op
{
  auto* const bus = dynamic_cast<periph::stm32::i2c_bus*>(engine().model(peripheral));
  if(bus == nullptr)
  {
    throw config_error(peripheral, 0, "devices", "a built-in I2C model");
  }
  auto constexpr last = std::numeric_limits<std::uint64_t>::max();
  if(for_ps == 0 or (at_ps and *at_ps > last - for_ps))
  {
    throw std::invalid_argument(
        "a bus hold lasts at least 1 ps and ends within the 64-bit picosecond range");
  }
  return detail::machine_op([bus, at_ps, for_ps](core::machine& target) {
    auto const now  = target.virtual_clock().time().ps;
    auto const from = at_ps.value_or(now);
    if(from < now)
    {
      throw std::invalid_argument(
          std::format("a bus hold at {} ps starts before the machine time {} ps", from, now));
    }
    if(from > last - for_ps)
    {
      throw std::invalid_argument("a bus hold ends within the 64-bit picosecond range");
    }
    bus->hold(vtime{from}, vtime{from + for_ps});
    return from;
  });
}

auto machine_handle::command_spi_transfer(
    std::string const&           peripheral,
    std::optional<std::uint64_t> at_ps,
    std::uint64_t                frame_ps,
    std::uint8_t                 bits,
    std::vector<std::uint32_t>   frames) const -> access_op
{
  auto* const port = dynamic_cast<periph::spi_controller_port*>(engine().model(peripheral));
  if(port == nullptr)
  {
    throw config_error(peripheral, 0, "devices", "a built-in SPI model");
  }
  return detail::machine_op(
      [port, at_ps, frame_ps, bits, frames = std::move(frames)](core::machine& target) {
        auto const from = at_ps.value_or(target.virtual_clock().time().ps);
        return port->transfer(vtime{from}, frame_ps, bits, frames).ps;
      });
}

auto machine_handle::command_i2c_phases(
    std::string const&           peripheral,
    std::optional<std::uint64_t> at_ps,
    std::uint64_t                phase_ps,
    std::vector<std::uint8_t>    kinds,
    std::vector<std::uint8_t>    values) const -> access_op
{
  auto* const port = dynamic_cast<periph::i2c_controller_port*>(engine().model(peripheral));
  if(port == nullptr)
  {
    throw config_error(peripheral, 0, "devices", "a built-in I2C model");
  }
  if(kinds.empty() or kinds.size() > periph::i2c_controller_port::max_entries)
  {
    throw std::invalid_argument(
        std::format(
            "an I2C controller call queues 1 to {} phases, not {}",
            periph::i2c_controller_port::max_entries, kinds.size()));
  }
  if(values.size() != kinds.size())
  {
    throw std::invalid_argument("an I2C phase list has one value per phase");
  }
  if(std::ranges::any_of(kinds, [](std::uint8_t kind) { return kind > i2c_stop; }))
  {
    throw std::invalid_argument("an I2C phase is a START, a write, a read or a STOP");
  }
  if(phase_ps == 0 or phase_ps >= i2c_latest_ps / periph::i2c_controller_port::max_entries)
  {
    throw std::invalid_argument("an I2C phase lasts at least 1 ps and less than 2**51 ps");
  }
  if(at_ps and *at_ps > i2c_latest_ps)
  {
    throw std::invalid_argument("an I2C phase starts at 2**63 ps at the latest");
  }
  return detail::machine_op([port, peripheral, at_ps, phase_ps, kinds = std::move(kinds),
                             values = std::move(values)](core::machine& target) {
    auto const now  = target.virtual_clock().time().ps;
    auto const from = at_ps.value_or(now);
    if(from < now)
    {
      throw std::invalid_argument(
          std::format("an I2C phase at {} ps starts before the machine time {} ps", from, now));
    }
    if(from > i2c_latest_ps)
    {
      throw std::invalid_argument("an I2C phase starts at 2**63 ps at the latest");
    }
    if(port->queued() + kinds.size() > periph::i2c_controller_port::max_entries)
    {
      throw config_error(
          peripheral, 0, std::format("devices.{}", peripheral),
          std::format(
              "at most {} I2C port entries queued", periph::i2c_controller_port::max_entries));
    }
    auto       unit = port->last_unit();
    auto const at   = vtime{from};
    for(std::size_t index = 0; index < kinds.size(); ++index)
    {
      auto const value = values[index];
      switch(kinds[index])
      {
        case i2c_start:
          port->start(
              static_cast<std::uint8_t>(value >> 1), (value & 1u) != 0, phase_ps, at,
              core::host_lane, ++unit);
          break;
        case i2c_write:
          port->write(value, phase_ps, at, core::host_lane, ++unit);
          break;
        case i2c_read:
          port->read(value != 0, phase_ps, at, core::host_lane, ++unit);
          break;
        default:
          port->stop(at, core::host_lane, ++unit);
          break;
      }
    }
    return from;
  });
}

auto machine_handle::command_gpio_edges(
    std::string const&         peripheral,
    std::uint8_t               pin,
    std::vector<std::uint64_t> at_ps,
    std::vector<std::uint8_t>  levels) const -> access_op
{
  auto& port = gpio(peripheral, pin);
  if(at_ps.empty() or at_ps.size() > periph::stm32::max_pending_edges)
  {
    throw std::invalid_argument(
        std::format(
            "a pin takes 1 to {} edges per call, not {}", periph::stm32::max_pending_edges,
            at_ps.size()));
  }
  if(levels.size() != at_ps.size())
  {
    throw std::invalid_argument("a pin edge list has one level per time");
  }
  if(not std::ranges::is_sorted(at_ps))
  {
    throw std::invalid_argument("pin edges are sorted by time");
  }
  if(std::ranges::any_of(levels, [](std::uint8_t level) { return level > 1; }))
  {
    throw std::invalid_argument("a pin edge level is 0 or 1");
  }
  return detail::machine_op([port = &port, peripheral, pin, at_ps = std::move(at_ps),
                             levels = std::move(levels)](core::machine& target) {
    auto const now  = target.virtual_clock().time().ps;
    auto const base = target.virtual_clock().board_time().ps - now;
    if(at_ps.front() < now)
    {
      throw std::invalid_argument(
          std::format(
              "a pin edge at {} ps lies before the machine time {} ps", at_ps.front(), now));
    }
    if(at_ps.back() > std::numeric_limits<std::uint64_t>::max() - base)
    {
      throw std::invalid_argument("a pin edge time leaves the 64-bit picosecond range");
    }
    if(port->pending_edges() + at_ps.size() > periph::stm32::max_pending_edges)
    {
      throw config_error(
          peripheral, 0, "edges",
          std::format("at most {} pending pin edges", periph::stm32::max_pending_edges));
    }
    for(std::size_t index = 0; index < at_ps.size(); ++index)
    {
      port->drive_at(pin, levels[index] != 0, vtime{at_ps[index]});
    }
  });
}

auto machine_handle::op_adc_drive(
    std::string const&         peripheral,
    std::uint8_t               channel,
    periph::stm32::analog_bank bank,
    std::uint32_t              microvolts) const -> access_op
{
  auto const key = periph::stm32::analog_channel{channel, bank};
  return detail::machine_op(adc_drive_body(analog(peripheral, key), key, microvolts));
}
auto uart_queue::predicate_available(std::uint64_t count) const -> native_predicate
{
  std::ignore = port();
  return native_predicate{
      [endpoint = endpoint_, alive = alive_, count] {
        return not detail::is_alive(alive)
            or detail::link_locked(*endpoint, [&](core::link_guard const& held) {
                 return endpoint->available(held) >= count;
               });
      },
      host_}
      .described("UART data");
}

auto uart_queue::predicate_changed(count_mark const& mark) const -> native_predicate
{
  std::ignore = port();
  return native_predicate{
      [endpoint = endpoint_, alive = alive_, mark = mark.shared()] {
        return not detail::is_alive(alive)
            or detail::link_locked(*endpoint, [&](core::link_guard const& held) {
                 return endpoint->available(held) != mark->load(std::memory_order_acquire);
               });
      },
      host_}
      .described("UART data");
}

auto audio_link::predicate_available(std::uint64_t count) const -> native_predicate
{
  std::ignore = endpoint();
  return native_predicate{
      [endpoint = endpoint_, alive = alive_, count] {
        return not detail::is_alive(alive)
            or detail::link_locked(*endpoint, [&](core::link_guard const& held) {
                 return endpoint->available(held) >= count;
               });
      },
      host_}
      .described("audio frames");
}
}
