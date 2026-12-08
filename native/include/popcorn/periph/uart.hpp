#pragma once

#include <popcorn/core/types.hpp>
#include <popcorn/export.hpp>

#include <reflex/enum.hpp>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace popcorn::periph
{
/**
 * @brief Parity of a UART frame: `none` for no parity bit, `even` or `odd` for a parity bit in
 *        the last bit of the frame's word.
 */
enum class[[= reflex::derive{reflex::Format}]] line_parity
{
  none,
  even,
  odd,
};

/**
 * @brief The word a UART puts on the line for @p data: with a parity, the data bits below
 *        bit `bits - 1` and the parity bit computed over them in bit `bits - 1`. Without one,
 *        @p data masked to @p bits bits.
 * @param data Data, bits from `bits - 1` up ignored with a parity, from `bits` up without.
 * @param bits Word bits, 7, 8 or 9, the parity bit included.
 * @param parity Parity.
 * @return The word.
 */
constexpr auto with_parity(std::uint16_t data, std::uint32_t bits, line_parity parity)
    -> std::uint16_t
{
  if(parity == line_parity::none)
  {
    return static_cast<std::uint16_t>(data & ((1u << bits) - 1u));
  }
  auto const kept = static_cast<std::uint16_t>(data & ((1u << (bits - 1)) - 1u));
  auto const ones = static_cast<std::uint32_t>(std::popcount(kept)) & 1u;
  auto const bit  = parity == line_parity::even ? ones : ones ^ 1u;
  return static_cast<std::uint16_t>(kept | (bit << (bits - 1)));
}

/**
 * @brief Whether the parity bit of a received word matches @p parity: an even or odd count
 *        of ones over its @p bits bits.
 * @param word The word as received.
 * @param bits Word bits, 7, 8 or 9, the parity bit included.
 * @param parity Parity the receiver checks, always true for line_parity::none.
 * @return Whether the word passes the check.
 */
constexpr auto parity_ok(std::uint16_t word, std::uint32_t bits, line_parity parity) -> bool
{
  if(parity == line_parity::none)
  {
    return true;
  }
  auto const ones = static_cast<std::uint32_t>(
                        std::popcount(static_cast<std::uint16_t>(word & ((1u << bits) - 1u))))
                  & 1u;
  return ones == (parity == line_parity::even ? 0u : 1u);
}

/**
 * @brief The data bits of a word: the word without its parity bit, masked to @p bits bits.
 * @param word The word.
 * @param bits Word bits, 7, 8 or 9, the parity bit included.
 * @param parity Parity, no bit stripped for line_parity::none.
 * @return The data bits, right-aligned.
 */
constexpr auto data_of(std::uint16_t word, std::uint32_t bits, line_parity parity) -> std::uint16_t
{
  return static_cast<std::uint16_t>(
      word & ((1u << (parity == line_parity::none ? bits : bits - 1)) - 1u));
}

/**
 * @brief What a UART frame carries: `data`, or `brk`, a break, the line held low for a frame,
 *        data and stop bits 0, then 2 bits high.
 */
enum class[[= reflex::derive{reflex::Format}]] frame_kind
{
  data,
  brk,
};

/**
 * @brief A line error a host frame carries into the receiver: `framing` a stop bit sampled low,
 *        `noise` a disagreeing sample, `parity` the parity bit inverted so the receiver's check
 *        fails. A `parity` frame arrives clean at a receiver that checks no parity.
 */
enum class[[= reflex::derive{reflex::Format}]] uart_error : std::uint8_t
{
  none,
  framing,
  noise,
  parity,
};

/**
 * @brief The line format of a device on a UART: its own baud, parity and stop length, with 8 data
 *        bits. A baud of 0 means the format of the UART the device is on.
 */
struct line_format
{
  /** @brief Baud, 0 for the format of the UART it is on. */
  std::uint32_t baud{};
  /** @brief Parity, the parity bit follows the 8 data bits. */
  line_parity parity{};
  /** @brief Stop length in half bits: 2 or 4. */
  std::uint32_t half_stops{2};

  /** @brief Member-wise equality. */
  friend auto operator==(line_format const&, line_format const&) -> bool = default;
};

/**
 * @brief Frame time of a frame of @p format, start bit to stop-bit end, in picoseconds.
 * @param format The format, a non-zero baud.
 * @return The time of 8 data bits, the parity bit if any, the start bit and the stop bits, rounded
 *         down to a picosecond.
 */
constexpr auto frame_ps_of(line_format const& format) -> std::uint64_t
{
  auto const word = std::uint64_t{8} + (format.parity == line_parity::none ? 0u : 1u);
  auto const half = 2 * (1 + word) + format.half_stops;
  return half * 1'000'000'000'000ull / (2 * std::uint64_t{format.baud});
}

/** @brief One frame the host queues towards a receiver. */
struct host_frame
{
  /** @brief Data bits, right-aligned, 0 for a break. */
  std::uint16_t data{};
  /** @brief The line error the frame carries, ignored for a break. */
  uart_error error{};
  /** @brief Data or a break. */
  frame_kind kind{};
  /** @brief Virtual time since the last reset the start bit is due, at or after the end of the
   * frame before it. 0 starts it when the frame before it ended, or at the time it is queued. */
  std::uint64_t start_ps{};
  /** @brief The frame starts whatever the firmware's RTS says. A frame finding the receiver full
   * overruns. Frames still start in queue order, so it waits behind a frame that RTS holds. */
  bool ignores_rts{};
  /** @brief The format the frame is shaped in, kept with the frame when it is queued. With a baud
   * the frame takes frame_ps_of() on the line and the receiver reads it by sampling the waveform
   * at its own bit times, as for a linked frame, and `error` is ignored. A baud of 0 gives the
   * receiver's format, delivered as queued. Ignored for a break. */
  line_format line{};

  /** @brief Member-wise equality. */
  friend auto operator==(host_frame const&, host_frame const&) -> bool = default;
};

/** @brief One frame on a UART line, as its sender shaped it. */
struct line_frame
{
  /** @brief The word on the line, right-aligned, the parity bit in its MSB with a parity. */
  std::uint16_t data{};
  /** @brief Word bits: 7, 8 or 9, parity included when there is one. */
  std::uint8_t word_bits{8};
  /** @brief Stop length in half bits: 1, 2, 3 or 4. */
  std::uint8_t half_stops{2};
  /** @brief Parity. */
  line_parity parity{};
  /** @brief Data or not. */
  frame_kind kind{};
  /** @brief Sender frame time, start bit to stop-bit end, in picoseconds. */
  std::uint64_t frame_ps{};
  /** @brief Start-bit edge, in the sender's virtual time since its last reset. */
  vtime start{};
  /** @brief Stop-bit end, in the sender's virtual time since its last reset. */
  vtime end{};

  /** @brief Member-wise equality. */
  friend auto operator==(line_frame const&, line_frame const&) -> bool = default;
};

/**
 * @brief The far end of a UART line. Receives what the firmware transmits, one frame at a time.
 *        Called from the UART model's events and register writes, on the machine's host thread in
 *        the middle of a slice: it must not run the machine, takes no lock but a leaf, and never
 *        feeds another machine. It may feed the port's own receiver. Times are the machine's
 *        virtual time since its last reset.
 */
class POPCORN_API uart_endpoint
{
public:
  /** @brief Creates the endpoint. */
  uart_endpoint() = default;
  /** @brief Not copyable. */
  uart_endpoint(uart_endpoint const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(uart_endpoint const&) -> uart_endpoint& = delete;
  /** @brief Not movable. */
  uart_endpoint(uart_endpoint&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(uart_endpoint&&) -> uart_endpoint& = delete;
  /** @brief Destroys the endpoint. */
  virtual ~uart_endpoint();

  /**
   * @brief A frame left the transmitter.
   * @param data Data bits of the frame, 6 to 9 of them, right-aligned, 0 for a break: the
   *        parity bit is stripped. started() gets the word with it.
   * @param at Virtual time the stop bit ended, the break's last low bit for a break.
   * @param brk Whether the frame is a break.
   */
  virtual void transmitted(std::uint16_t data, vtime at, bool brk) = 0;

  /**
   * @brief A frame's start bit left the transmitter: its whole shape and its times are known.
   *        The default does nothing.
   * @param frame The frame, times in the sender's virtual time.
   */
  virtual void started([[maybe_unused]] line_frame const& frame)
  {}

  /**
   * @brief The frame the next transmitted() or aborted() call ends, called just ahead of it: data
   *        with its parity bit, kind and word shape as the transmitter held them, `start` the
   *        start-bit edge kept from when the frame began, `end` the stop-bit end or the abort
   *        time. A frame cut by a disable reports the shape of the registers at the abort. The
   *        default does nothing.
   * @param frame The frame.
   */
  virtual void ending([[maybe_unused]] line_frame const& frame)
  {}

  /**
   * @brief A frame queued with uart_port::receive_frames() reached the receiver, called at its
   *        stop-bit end from the receive event, ahead of the receiver taking it. The default
   *        does nothing.
   * @param frame The frame: data, kind and word shape as the receiver reads it, `end` the
   *        stop-bit end, `start` that end less one frame time at the receiver's settings then, in
   *        the machine's virtual time since its last reset. A frame queued with a line format
   *        keeps that format's word shape and frame time on the line, and is called at the later
   *        of its stop-bit end and the receiver's last stop sample.
   */
  virtual void received([[maybe_unused]] line_frame const& frame)
  {}

  /**
   * @brief The format this end reads the firmware's frames in. Asked as each frame ends. A baud of
   *        0, the default, hears the frame as the firmware sent it. Otherwise the UART samples the
   *        frame's waveform at this format's bit times, with the model's sampler, and calls
   *        transmitted() with the data bits of a frame read without a framing or parity error, or
   *        line_error() for one with. A noise error alone still calls transmitted(). A break is
   *        heard as a break whatever the format. Called on the machine's host thread.
   * @return The format.
   */
  [[nodiscard]] virtual auto heard_format() const -> line_format
  {
    return {};
  }

  /**
   * @brief A frame the firmware sent was read with a framing or parity error at heard_format(),
   *        called just after ending() in place of transmitted(). The default does nothing.
   * @param kind uart_error::framing, a stop bit sampled low, or uart_error::parity.
   * @param at Virtual time the firmware's stop bit ended.
   */
  virtual void line_error([[maybe_unused]] uart_error kind, [[maybe_unused]] vtime at)
  {}

  /**
   * @brief The firmware disabled the transmitter with a frame in flight: that frame will not
   *        complete. Not called on a reset. The default does nothing.
   * @param at Virtual time of the disable, in the sender's time.
   */
  virtual void aborted([[maybe_unused]] vtime at)
  {}

  /**
   * @brief Whether aborted() comes from an event posted at its time on core::host_lane, on the
   *        machine's host thread, rather than from inside the write that cut the frame. The
   *        default is false.
   * @return Whether the UART posts an event per abort.
   */
  [[nodiscard]] virtual auto aborts_by_event() const -> bool
  {
    return false;
  }

  /**
   * @brief The machine was reset, called last by the UART's own reset. The default does nothing.
   * @param kind The kind of reset.
   */
  virtual void reset([[maybe_unused]] reset_kind kind)
  {}

  /**
   * @brief Appends the endpoint's state to the snapshot bytes of its UART. The default adds none.
   * @param out The bytes to append to.
   */
  virtual void save([[maybe_unused]] std::vector<std::byte>& out) const
  {}

  /**
   * @brief Loads what save() appended, called only when it appended something.
   * @param in The bytes save() appended.
   */
  virtual void load([[maybe_unused]] std::span<std::byte const> in)
  {}

  /**
   * @brief Whether the endpoint waits for attached(). The UART then posts one event at the current
   *        time after each reset, and after a snapshot load when the snapshot holds nothing of the
   *        endpoint. The default is false.
   * @return Whether attached() is due.
   */
  [[nodiscard]] virtual auto awaiting_attach() const -> bool
  {
    return false;
  }

  /**
   * @brief The event awaiting_attach() asked for runs, on the machine's host thread. The default
   *        does nothing.
   * @param at Virtual time the event was posted for.
   */
  virtual void attached([[maybe_unused]] vtime at)
  {}

  /**
   * @brief Whether the endpoint hears the firmware's RTS. The UART then posts one event per edge,
   *        on core::host_lane, for rts_changed(). The default is false.
   * @return Whether rts_changed() is due at each edge.
   */
  [[nodiscard]] virtual auto hears_rts() const -> bool
  {
    return false;
  }

  /**
   * @brief The firmware's RTS changed, on the machine's host thread, from an event after the edge.
   *        The default does nothing.
   * @param ready Whether the receiver is ready, uart_port::ready_to_receive.
   * @param at Virtual time of the edge.
   */
  virtual void rts_changed([[maybe_unused]] bool ready, [[maybe_unused]] vtime at)
  {}
};

/**
 * @brief The firmware side of a UART as a device on its line sees it, implemented by the UART
 *        model. Reach it with `dynamic_cast<uart_port*>(machine.model(name))`. Times are the
 *        machine's virtual time since its last reset.
 */
class POPCORN_API uart_port
{
public:
  /** @brief Creates the interface. */
  uart_port() = default;
  /** @brief Not copyable. */
  uart_port(uart_port const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(uart_port const&) -> uart_port& = delete;
  /** @brief Not movable. */
  uart_port(uart_port&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(uart_port&&) -> uart_port& = delete;

  /**
   * @brief Queues frames on the line towards the firmware. They arrive one frame time apart at the
   *        configured baud, the first one frame time from now. The queue is saved in snapshots,
   *        tags included. An MCU reset drops the frames still queued, as the line keeps no data
   *        on hardware. With a parity configured, each data frame gets the receiver's parity bit
   *        as it arrives, in place of the MSB of its word, so it fails the parity check only
   *        when tagged uart_error::parity, which inverts that bit. uart_error::framing and
   *        uart_error::noise raise the receiver's framing and noise errors. A frame with an
   *        error reaches RDR with its data, its flag and RXNE. With CR3.DMAR 1 and CR3.DDRE 0 it
   *        sets its flag, leaves RXNE 0 and is not transferred by the DMA, and with DDRE 1 the
   *        DMA request waits until every error flag is cleared. A break reads as 0 with a framing
   *        error, as such a frame does, and holds the line one frame time plus 2 bit times before
   *        the next frame. A frame finding the receiver full is dropped with its tag
   *        and raises an overrun. While ready_to_receive() is false the next frame waits, and
   *        starts when the firmware frees space.
   * @param frames Frames, with their tags.
   */
  virtual void receive_frames(std::span<host_frame const> frames) = 0;

  /**
   * @brief Queues clean data frames, as receive_frames().
   * @param data Frames, data bits right-aligned.
   */
  void receive(std::span<std::uint16_t const> data)
  {
    std::vector<host_frame> frames;
    frames.reserve(data.size());
    for(auto const word : data)
    {
      frames.push_back({.data = word});
    }
    receive_frames(frames);
  }

  /** @brief Host frames still queued by receive_frames(), not yet delivered to the receiver. */
  [[nodiscard]] virtual auto queued() const -> std::size_t = 0;

  /**
   * @brief Schedules a change of the port's clear-to-send input, nCTS, at @p at: @p ready is
   *        clear to send, the level at power-on. It applies through an event on core::host_lane
   *        at exactly @p at. With hardware flow control enabled by the firmware, a frame starts
   *        only while the input is ready, a frame in flight completes, and a held frame starts at
   *        the change to ready. A frame starting at the instant of a change to not ready is not
   *        held, whatever the order of that instant's events. The level and the pending changes
   *        are board state: saved in snapshots and kept across every MCU reset kind, each
   *        pending change at its board instant, see core::clock::board_time.
   * @param ready Whether the far end is ready to receive.
   * @param at Virtual time of the change, the machine's time or later.
   * @throws std::invalid_argument when @p at is before the machine's time or leaves the 64-bit
   *         picosecond range of board time.
   * @throws config_error when the port already keeps as many pending changes as it can.
   */
  virtual void set_cts(bool ready, vtime at) = 0;

  /**
   * @brief set_cts() for a stamp up to one block behind the machine's time, a device acting at the
   *        logical time of the event it runs in. The change applies at @p at all the same.
   * @param ready Whether the far end is ready to receive.
   * @param at Virtual time of the change.
   */
  virtual void set_cts_stamped(bool ready, vtime at)
  {
    set_cts(ready, at);
  }

  /** @brief Whether this instance has CTS and RTS. The default is true. */
  [[nodiscard]] virtual auto has_flow_control() const -> bool
  {
    return true;
  }

  /** @brief Number of changes set_cts() scheduled that have not applied yet. */
  [[nodiscard]] virtual auto pending_cts() const -> std::size_t = 0;

  /** @brief The nCTS input level the last applied set_cts() change left, true at power-on. */
  [[nodiscard]] virtual auto cts_ready() const -> bool = 0;

  /**
   * @brief The port's RTS output as clear-to-send for the far end: false only while the
   *        firmware enabled receive flow control and the receiver has no room for another
   *        frame. While it is false, frames of receive_frames() wait before their start bit.
   * @return Whether the receiver is ready for another frame.
   */
  [[nodiscard]] virtual auto ready_to_receive() const -> bool = 0;

  /**
   * @brief Connects the far end, replacing the board's endpoint. Not saved in snapshots.
   * @param far_end Endpoint, empty to disconnect: transmitted frames are then dropped.
   */
  virtual void attach(std::shared_ptr<uart_endpoint> far_end) = 0;

protected:
  /** @brief Destroys the interface, only through its model. */
  virtual ~uart_port();
};

/** @brief One frame a capture_endpoint kept. */
struct captured_frame
{
  /** @brief Data bits. */
  std::uint16_t data{};
  /** @brief Virtual time its stop bit ended. */
  vtime at{};
  /** @brief Whether it was a break. */
  bool brk{};

  /** @brief Member-wise equality. */
  friend auto operator==(captured_frame const&, captured_frame const&) -> bool = default;
};

/** @brief Keeps every transmitted frame with its time. */
class POPCORN_API capture_endpoint final : public uart_endpoint
{
public:
  /** @brief Frames received, in order. */
  std::vector<captured_frame> frames;

  void transmitted(std::uint16_t data, vtime at, bool brk) override
  {
    frames.push_back({.data = data, .at = at, .brk = brk});
  }

  /** @brief Destroys the endpoint. */
  ~capture_endpoint() override;
};
}
