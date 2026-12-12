#include "dma.hpp"
#include "dma_data.hpp"
#include "dma_rows.hpp"
#include "model_base.hpp"

#include <popcorn/core/clock.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/services.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace popcorn::periph::stm32
{
namespace
{
constexpr std::size_t   max_channels = 7;
constexpr std::size_t   max_requests = 64;
constexpr std::uint32_t transfer_due = 0;
constexpr std::uint32_t grant_due    = 1;

struct dma_l1l4_channel
{
  std::uint32_t peripheral_done{};
  std::uint32_t memory_done{};
  std::uint16_t programmed{};
  bool          half_reported{};
  bool          loaded{};

  friend auto operator==(dma_l1l4_channel const&, dma_l1l4_channel const&) -> bool = default;
};

struct dma_l1l4_state
{
  std::array<dma_l1l4_channel, max_channels> channel{};
  std::array<std::uint8_t, max_requests>     request{};
  std::array<std::uint8_t, max_requests>     stale{};
  std::uint32_t                              generation{};
  bool                                       scheduled{};
  bool                                       arbitrating{};
  std::uint8_t                               granted{};
  std::uint8_t                               served{};
  std::uint64_t                              due_ps{};
  std::uint64_t                              grant_ps{};

  friend auto operator==(dma_l1l4_state const&, dma_l1l4_state const&) -> bool = default;
};

struct channel_fields
{
  reg_ref            ccr;
  reg_ref            cndtr;
  reg_ref            cpar;
  reg_ref            cmar;
  field_ref          enable;
  field_ref          complete_enable;
  field_ref          half_enable;
  field_ref          error_enable;
  field_ref          from_memory;
  field_ref          circular;
  field_ref          peripheral_increment;
  field_ref          memory_increment;
  field_ref          peripheral_size;
  field_ref          memory_size;
  field_ref          priority;
  field_ref          memory_to_memory;
  field_ref          count;
  std::uint32_t      locked{};
  field_ref          global;
  field_ref          complete;
  field_ref          half;
  field_ref          error;
  field_ref          clear_global;
  field_ref          clear_complete;
  field_ref          clear_half;
  field_ref          clear_error;
  field_ref          selection{};
  irq_line*          line{};
  core::memory_grant read_grant{};
  core::memory_grant write_grant{};
};

struct leg
{
  std::uint32_t source;
  std::uint32_t target;
  std::uint8_t  read_size;
  std::uint8_t  write_size;
};

enum class unsupported : std::uint8_t
{
  reserved_size,
  circular_memory,
};

/**
 * @brief Classic channel DMA of the STM32L1, DMA1 and DMA2, RM0038 section 11: 1 to 7 channels from
 *        the variant, `CCRx`, `CNDTRx`, `CPARx` and `CMARx` per channel, `ISR` and `IFCR` shared. A
 *        channel is ready while `EN` is set, `NDT` is not 0, and `MEM2MEM` is set or one of the
 *        hardware requests ORed into it is high. One transfer at a time runs for the whole
 *        controller. An idle controller grants in an event at the instant of the first request, so
 *        a second request made later is not pending at that grant. Each grant gives the transfer to
 *        the ready channel of the highest `PL` among those pending then, the lowest channel number
 *        among equals, RM0038 11.3.2, and the transfer ends `item_cycles_apb` HCLK cycles after the
 *        grant when its source or target is in an APB window of the variant, `item_cycles_other`
 *        otherwise, counted from the instant of the grant. The next grant is made at the end of the
 *        transfer, so a request that arrives within a transfer waits and competes by `PL` there,
 *        and a channel of higher priority enabled mid-copy takes the next transfer. Where the
 *        variant sets `memory_copy_yields`, the channel served last is passed over at the next
 *        grant while it copies memory to memory and another channel is ready, RM0351 11.4.4, and an
 *        idle controller forgets it, inferred. The cycle count is taken at the rate of the grant,
 *        the model has no `PCLK` term. No grant or transfer runs inside a register or request
 *        callback. Each transfer reads one item of the source width at the source's current address
 *        and writes one item of the destination width, 0-padded when wider and its low bytes when
 *        narrower, RM0038 11.3.4 Table 53. A byte or halfword write into an APB window of the
 *        variant writes the word at the address aligned down to 4, with the item repeated on every
 *        lane, as the AHB/APB bridge of RM0038 11.3.4 does. `DIR` 0 reads at the peripheral address
 *        and writes at the memory address, 1 the other way, under `MEM2MEM` too. The address of an
 *        item is `CPARx` or `CMARx`, read when the item runs, plus the bytes the pass has moved
 *        under `PINC` and `MINC`, aligned down to the item size, RM0038 11.4.5 and 11.4.6, so a
 *        write to `CPARx` or `CMARx` moves the next item at the same offset. `CNDTRx` takes writes
 *        only while `EN` is clear, RM0038 11.4.4, and counts down once per transfer. A `CNDTRx`
 *        write while `EN` is clear, the same value included, starts the next pass from the base
 *        addresses, an enable with no write resumes the pass at the item it was on. A poke of
 *        `CNDTRx` while `EN` is clear does the same as the write. On the STM32L1 the `CCRx` fields
 *        take writes while the channel runs and apply from the next item, inferred, RM0038 11.4.3
 *        locks none. On the STM32L4, RM0351 11.6.3, `MEM2MEM`, `PL`, `MSIZE`, `PSIZE`, `MINC`,
 *        `PINC` and `DIR` ignore writes while `EN` is set and `CIRC` and the interrupt enables take
 *        them, and a write that clears `EN` leaves the seven too. RM0351 11.4.7 refuses an `EN`
 *        write while `TEIFx` is set until `CTEIFx` clears it. `HTIF` sets once per pass, when the
 *        items left are at most half the count the pass started with, `TCIF` when they reach 0.
 *        Then a `CIRC` channel reloads the count and restarts the offsets, so the next pass starts
 *        at `CPARx` and `CMARx` as they are then, and runs on, any other keeps `EN` set and serves
 *        nothing until it is disabled and programmed again, RM0038 11.3.3. A read or write the bus
 *        refuses sets `TEIF` and clears `EN`, RM0038 11.3.5, with the count and the addresses left
 *        at the failed item. `GIFx` reads as the OR of `TEIFx`, `HTIFx` and `TCIFx`: RM0038 11.4.1
 *        sets it on any of them and clears it with `CGIFx`. A write of 1 to `CGIFx` clears all four
 *        flags, to `CTCIFx`, `CHTIFx` or `CTEIFx` one. The channel's `<instance>_Channel<n>_IRQn`
 *        is high while a flag is set with its enable bit, RM0038 Table 54. A reserved `PSIZE` or
 *        `MSIZE` of 3 transfers words, and `CIRC` with `MEM2MEM`, which RM0038 11.3.3 forbids, runs
 *        the copy once: each logs one warning, a model_error under strict_peripherals, from the
 *        write that sets `EN`, or from the transfer for a `PSIZE` or `MSIZE` written while the
 *        channel runs. Every transfer goes through a core::memory_grant per channel for reads and
 *        one for writes, so the bus firewall is asked once per extent it allows rather than once
 *        per item. A hardware-requested transfer acknowledges every request of its channel that is
 *        high, and the end of a non-circular one tells every `dma_requester` peer each request of
 *        the channel, inferred. A hardware-requested transfer that leaves one item tells every
 *        `dma_requester` peer each request of the channel through dma_requester::last_but_one(),
 *        the EOT_1 signal of RM0038 26.3.7, once per pass of a circular channel. The last item of a
 *        hardware-requested count tells every peer each request of the channel through
 *        dma_requester::count_ended(), at the end of a normal channel and at each circular reload.
 *        A request held high across a machine reset is cleared, one held across the RCC reset of
 *        the controller is kept. The STM32L47x/L48x DMA1 and DMA2, RM0351 section 11, add
 *        DMA_CSELR: a request of RM0351 Tables 46 and 47 is ORed into its channel only while the
 *        channel's C<n>S holds the request's code, and a CSELR write re-arbitrates. A signal the
 *        tables list on two channels raises its row on each, and its requester sees the number of
 *        its first row. A firmware byte or halfword write to a register logs one model_warning per
 *        controller and raises model_error under strict_peripherals before it is stored, popcorn
 *        policy after RM0351 11.6, "The DMA registers have to be accessed by words (32-bit)".
 *        Without strict the write lands as the bus merges it.
 *
 * @limits dma DMA
 *
 * @group l1,l4 rule
 * - STM32L1 DMA1 and DMA2, RM0038 section 11, and STM32L4 DMA1 and DMA2, RM0351 section 11. One
 *   transfer runs at a time per controller. The first request of an idle controller is granted
 *   at once and the grant at the end of each transfer gives the next one to the highest `PL`
 *   among the requests pending then, the lowest channel number among equals, RM0038 11.3.2.
 * - `GIFx` reads as the OR of `TEIFx`, `HTIFx` and `TCIFx`, RM0038 11.4.1 sets it on any of them
 *   and clears it with `CGIFx`.
 * - `HTIFx` sets once per pass, when the items left are at most half the count the pass started
 *   with. For an odd count the rounding is inferred.
 * - `CPARx` and `CMARx` take writes while the channel runs and move the next item at the same
 *   offset, the pass keeps the bytes it moved. A circular channel takes the new base at the
 *   reload. A `CNDTRx` write while `EN` is clear, the same value included, restarts the pass from
 *   the base addresses and an enable with no write resumes it. On the STM32L1 the `CCRx` fields
 *   take writes while the channel runs and apply from the next item, inferred. `CNDTRx` ignores
 *   writes while `EN` is set, RM0038 11.4.4.
 * - A transfer error leaves the count and the current addresses at the failed item, inferred. A
 *   channel disabled mid-copy and enabled again with no `CNDTRx` write resumes from the count and
 *   the addresses left at the disable.
 * - A reserved `PSIZE` or `MSIZE` of 3 transfers words, inferred from RM0038 11.4.3, and `CIRC`
 *   with `MEM2MEM` runs the copy once, inferred from RM0038 11.3.3. Each logs one `model_warning`.
 * - A byte or halfword DMA write to an APB1 or APB2 address is a word write at the address aligned
 *   down to 4, with the item repeated on every lane, RM0038 11.3.4. A CPU byte or halfword store to
 *   the same address writes its own lanes only, inferred.
 * - The requests of a channel are ORed, RM0038 11.3.7. Each item acknowledges every request of the
 *   channel that is high, and the end of a non-circular transfer tells every request of the
 *   channel, inferred.
 * - A peripheral-requested transfer that leaves one item tells every request of the channel, once
 *   per pass of a circular channel. This is the EOT_1 signal the I2C reads with CR2.LAST, RM0038
 *   26.3.7. A memory-to-memory copy tells none.
 * - The channels run whatever `RCC_AHBENR.DMAxEN` holds, which gates only their register access,
 *   see RCC.
 *
 * @group l1 rule
 * - STM32L1: a transfer takes 4 HCLK cycles whatever its source and target, inferred, RM0038 gives
 *   no transfer time. The grant, address and resume rules above and `GIFx` as the OR of the
 *   other flags are inferred from the STM32L4 measurement. A copy takes its turn at every grant
 *   like any other channel, with no pass over.
 *
 * @group l4 rule
 * - STM32L4 DMA1 and DMA2, RM0351 section 11, follow the STM32L1 rules above, the inferred ones
 *   inferred on the STM32L4 too except the `CCRx` write rule, the address, resume, grant and item
 *   time rules below, which are measured, with the APB windows of RM0351 Table 1 and
 *   `RCC_AHB1ENR`.
 * - STM32L4: `MEM2MEM`, `PL`, `MSIZE`, `PSIZE`, `MINC`, `PINC` and `DIR` of `CCRx` ignore writes
 *   while `EN` is set, RM0351 11.6.3. `CIRC`, `TEIE`, `HTIE` and `TCIE` take them, and so does a
 *   write that sets `EN` together with the fields. A write that clears `EN` leaves the seven
 *   fields as they were. Measured on an STM32L476 NUCLEO-L476RG, 2026-12-08, DMA1 and DMA2.
 * - STM32L4: `CPARx` and `CMARx` take writes while `EN` is set, RM0351 11.6.5 and 11.6.6 call
 *   them base addresses, and the next item reads the new base plus the bytes the pass has moved.
 *   A circular channel starts the next pass at the new base. An enable with no `CNDTRx` write
 *   resumes at the current address and count, `NDT` keeps counting and `HTIF` keeps the threshold
 *   of the pass. Only a `CNDTRx` write while `EN` is clear restarts the pass from the bases,
 *   a `CPARx` or `CMARx` write while `EN` is clear does not. Measured on an STM32L476
 *   NUCLEO-L476RG, 2026-12-08, DMA1 and DMA2.
 * - STM32L4: an idle controller grants the first request at once. At each grant the highest `PL`
 *   among the requests pending then is served, the lowest channel number among equals, and a
 *   request that arrives within a transfer waits for that grant, RM0351 11.4.4. A request made
 *   5 cycles after the first one is pending at the second grant, one made 6 cycles after it is
 *   not. A memory-to-memory channel takes one item in turn when another channel is ready,
 *   whatever its `PL` and channel number, RM0351 11.4.4, so two copies alternate and a copy of
 *   `PL` 3 does not block requesters of `PL` 1 and 2. Measured on an STM32L476 NUCLEO-L476RG,
 *   2026-12-08, the grant order on DMA1 and the alternation of copies on DMA1 and DMA2. Two
 *   requests made at one instant take the higher `PL`, an idle controller forgets the copy it
 *   served last, and DMA2 takes the grant order, all inferred.
 * - STM32L4: a paced transfer from an APB register takes 5 HCLK cycles and a memory-to-memory copy
 *   from SRAM to SRAM 6, measured on an STM32L476 NUCLEO-L476RG at 4 MHz with PCLK equal to HCLK,
 *   2026-12-08. The model counts the cycles at the rate of the grant, has no PCLK term, and takes
 *   5 when the source or the target is in an APB window and 6 otherwise. That split by endpoint,
 *   a copy from an APB register, a paced transfer from SRAM or from AHB2 such as the ADC data
 *   register, an APB target and another HCLK rate are inferred. Two interleaved copies take 3.85
 *   to 4.2 cycles per item on the chip, 4.2 for two copies of 100 items and 3.85 for two of 1000,
 *   and 6 in the model, a deviation.
 * - STM32L4: `EN` cannot be set while `TEIFx` is set, RM0351 11.4.7 and 11.6.3. 11.3.2 words it
 *   as "until TEIFx is set", the model follows 11.4.7.
 * - STM32L4: `DMA_CSELR` routes each request of RM0351 Tables 46 and 47 to its channel while the
 *   channel's `CxS` holds the request's code. A request with another code reaches nothing. A signal
 *   the tables list on two channels, such as `SAI1_A` on DMA2 channels 1 and 6, reaches both. The
 *   I2C4, DCMI and HASH requests of the STM32L49x/L4Ax have no row.
 * - STM32L4: a CPU read of the USART receive data register made with DMAR 1 while no channel is
 *   enabled for the request leaves one pending request, measured on an STM32L476RG, DMA1 channel
 *   3 with USART3, 2026-12-09. The next transfer of the channel serves it together with the
 *   request of a byte that is waiting, one transfer for both, and a pending request alone makes
 *   one transfer. DMAR cleared and set again stalls nothing, the byte moves at the enable.
 *   DMA2 takes the rules and a clear of DMAR cancels the request, inferred. The STM32L1 has none
 *   of them.
 * - STM32L4: a firmware byte or halfword write to a DMA register logs one `model_warning` per
 *   controller and, under `strict`, raises `ModelError` before the store, after RM0351 11.6 "The
 *   DMA registers have to be accessed by words (32-bit)". Without `strict` it lands. ES0250 2.4.2
 *   states the same as a description correction.
 *
 * @group l4 note
 * - STM32L4: ES0250 2.4.1. A transfer error sets `TEIFx` and clears `EN` whatever `CGIFx` the
 *   firmware writes in the same cycle.
 * - STM32L4: ES0250 2.8.14, 2.8.16 and 2.8.17. The ADC2 and ADC3 requests on DMA2 channels 4 and 5
 *   need no request 0 on channels 2 and 3, and DMA2 channels 4 and 5 hand their acknowledge and end
 *   of transfer to their own requests only, while DMA1 serves ADC2 or ADC3.
 */
class dma_l1l4 final : public dispatch_model<dma_l1l4, dma_l1l4_state>, public dma_controller
{
public:
  dma_l1l4(
      model_context&                         ctx,
      peripheral_desc const&                 desc,
      dma_l1l4_variant const&                variant,
      std::span<write_entry<dma_l1l4> const> table);

  void reset(register_file& regs, reset_kind kind) override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  void on_request(std::uint32_t request, bool level) override;
  void on_request_event(std::uint32_t request, request_event event) override;
  void on_poked(std::uint32_t offset) override;
  void load(std::span<std::byte const> in) override;
  auto on_write(
      register_file& regs,
      std::uint32_t  offset,
      std::uint8_t   size,
      std::uint32_t  old,
      std::uint32_t  value,
      access_ctx     ctx) -> std::expected<void, bus_error> override;
  [[nodiscard]] auto request_of(std::string_view signal) const
      -> std::optional<std::uint32_t> override;

  template <std::size_t Ch> void control_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t Ch> void count_written(std::uint32_t old, std::uint32_t now);
  void                           clear_written(std::uint32_t old, std::uint32_t now);
  void                           selection_written(std::uint32_t old, std::uint32_t now);

private:
  [[nodiscard]] auto ready(std::size_t ch) const -> bool;
  [[nodiscard]] auto requested(std::size_t ch) const -> bool;
  [[nodiscard]] auto serving(std::size_t r) const -> bool;
  [[nodiscard]] auto routed(std::size_t r, std::size_t ch) const -> bool;
  [[nodiscard]] auto first_of(std::size_t r) const -> std::uint32_t;
  [[nodiscard]] auto winner() const -> std::optional<std::size_t>;
  [[nodiscard]] auto width(std::size_t ch, field_ref size) -> std::uint8_t;
  [[nodiscard]] auto on_apb(std::uint32_t at) const -> bool;
  [[nodiscard]] auto route(std::size_t ch) -> leg;
  [[nodiscard]] auto hclk_hz() -> std::uint64_t;
  void               arbitrate(std::uint64_t at_ps);
  void               grant();
  void               finish_transfer();
  void               start(std::size_t ch);
  void               transfer(std::size_t ch);
  void               fail(std::size_t ch);
  void tell(std::size_t ch, void (dma_requester::*signal)(dma_controller const&, std::uint32_t));
  void raise(std::size_t ch, field_ref flag);
  void interrupts(std::size_t ch);
  void warn_once(std::size_t ch, unsupported what);
  void drop_grants();

  register_file&                           regs_;
  dma_l1l4_variant                         variant_;
  std::array<channel_fields, max_channels> ch_{};
  core::clock_domain                       hclk_;
  std::array<bool, 2>                      unsupported_logged_{};
  bool                                     stopped_clock_logged_{};
  bool                                     narrow_logged_{};
  dma_requester_list                       requesters_;
};

template <std::size_t... Ch>
auto channel_entries(std::index_sequence<Ch...>, std::deque<std::string>& names)
    -> std::vector<write_entry<dma_l1l4>>
{
  std::vector<write_entry<dma_l1l4>> out;
  auto const add = [&](std::string name, void (dma_l1l4::*handler)(std::uint32_t, std::uint32_t)) {
    names.push_back(std::move(name));
    out.push_back({names.back(), handler});
  };
  add("ISR", nullptr);
  add("IFCR", &dma_l1l4::clear_written);
  (
      [&] {
        add(std::format("CCR{}", Ch + 1), &dma_l1l4::control_written<Ch>);
        add(std::format("CNDTR{}", Ch + 1), &dma_l1l4::count_written<Ch>);
        add(std::format("CPAR{}", Ch + 1), nullptr);
        add(std::format("CMAR{}", Ch + 1), nullptr);
      }(),
      ...);
  return out;
}

template <std::size_t Channels> auto writes() -> std::span<write_entry<dma_l1l4> const>
{
  static std::deque<std::string>                  names;
  static std::vector<write_entry<dma_l1l4>> const table =
      channel_entries(std::make_index_sequence<Channels>{}, names);
  return table;
}

template <std::size_t... Ch>
auto writes_by_count(std::size_t channels, std::index_sequence<Ch...>)
    -> std::span<write_entry<dma_l1l4> const>
{
  std::span<write_entry<dma_l1l4> const> out;
  static_cast<void>(((channels == Ch + 1 ? (out = writes<Ch + 1>(), true) : false) or ...));
  return out;
}

dma_l1l4::dma_l1l4(
    model_context&                         ctx,
    peripheral_desc const&                 desc,
    dma_l1l4_variant const&                variant,
    std::span<write_entry<dma_l1l4> const> table)
    : dispatch_model{ctx, desc, "DMA", table}, regs_{ctx.regs}, variant_{variant},
      hclk_{ctx.clock.domain("hclk")}
{
  auto const unserved = std::ranges::any_of(variant_.requests, [&](dma_l1l4_request const& row) {
    return row.channel == 0 or row.channel > variant_.channels;
  });
  if(variant_.channels == 0
     or variant_.channels > max_channels
     or variant_.requests.size() > max_requests
     or unserved)
  {
    throw config_error(
        desc.name, 0, "variant",
        std::format(
            "1 to {} channels and at most {} requests, each on one of the channels", max_channels,
            max_requests));
  }
  for(std::size_t ch = 0; ch < variant_.channels; ++ch)
  {
    auto const n           = ch + 1;
    auto const ccr         = std::format("CCR{}", n);
    auto&      c           = ch_[ch];
    c.ccr                  = reg(ccr);
    c.cndtr                = reg(std::format("CNDTR{}", n));
    c.cpar                 = reg(std::format("CPAR{}", n));
    c.cmar                 = reg(std::format("CMAR{}", n));
    c.enable               = field(ccr, "EN");
    c.complete_enable      = field(ccr, "TCIE");
    c.half_enable          = field(ccr, "HTIE");
    c.error_enable         = field(ccr, "TEIE");
    c.from_memory          = field(ccr, "DIR");
    c.circular             = field(ccr, "CIRC");
    c.peripheral_increment = field(ccr, "PINC");
    c.memory_increment     = field(ccr, "MINC");
    c.peripheral_size      = field(ccr, "PSIZE");
    c.memory_size          = field(ccr, "MSIZE");
    c.priority             = field(ccr, "PL");
    c.memory_to_memory     = field(ccr, "MEM2MEM");
    c.count                = field(std::format("CNDTR{}", n), "NDT");
    c.locked               = c.memory_to_memory.mask()
                           | c.priority.mask()
                           | c.memory_size.mask()
                           | c.peripheral_size.mask()
                           | c.memory_increment.mask()
                           | c.peripheral_increment.mask()
                           | c.from_memory.mask();
    c.global               = field("ISR", std::format("GIF{}", n));
    c.complete             = field("ISR", std::format("TCIF{}", n));
    c.half                 = field("ISR", std::format("HTIF{}", n));
    c.error                = field("ISR", std::format("TEIF{}", n));
    c.clear_global         = field("IFCR", std::format("CGIF{}", n));
    c.clear_complete       = field("IFCR", std::format("CTCIF{}", n));
    c.clear_half           = field("IFCR", std::format("CHTIF{}", n));
    c.clear_error          = field("IFCR", std::format("CTEIF{}", n));
    c.line                 = &irq(std::format("{}_Channel{}_IRQn", desc.name, n));
    if(not variant_.selection_register.empty())
    {
      c.selection = field(variant_.selection_register, std::format("C{}S", n));
    }
  }
  if(variant_.channels < max_channels)
  {
    expect_register(std::format("CCR{}", variant_.channels + 1), false);
    expect_field("ISR", std::format("GIF{}", variant_.channels + 1), false);
  }
}

void dma_l1l4::reset(register_file&, reset_kind kind)
{
  drop_grants();
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  auto const requests = state_.request;
  auto const next     = state_.generation + 1;
  state_              = {};
  state_.generation   = next;
  if(kind == reset_kind::peripheral)
  {
    state_.request = requests;
  }
  for(std::size_t ch = 0; ch < variant_.channels; ++ch)
  {
    interrupts(ch);
  }
}

void dma_l1l4::load(std::span<std::byte const> in)
{
  dispatch_model::load(in);
  drop_grants();
}

void dma_l1l4::drop_grants()
{
  for(auto& c : ch_)
  {
    c.read_grant  = {};
    c.write_grant = {};
  }
}

auto dma_l1l4::routed(std::size_t r, std::size_t ch) const -> bool
{
  auto const& row = variant_.requests[r];
  return row.channel == ch + 1
     and (ch_[ch].selection.width == 0 or get(regs_, ch_[ch].selection) == row.code);
}

auto dma_l1l4::first_of(std::size_t r) const -> std::uint32_t
{
  auto const found =
      std::ranges::find(variant_.requests, variant_.requests[r].signal, &dma_l1l4_request::signal);
  return static_cast<std::uint32_t>(found - variant_.requests.begin());
}

auto dma_l1l4::requested(std::size_t ch) const -> bool
{
  for(std::size_t r = 0; r < variant_.requests.size() and r < max_requests; ++r)
  {
    if(routed(r, ch) and (state_.request[r] != 0 or state_.stale[r] != 0))
    {
      return true;
    }
  }
  return false;
}

auto dma_l1l4::serving(std::size_t r) const -> bool
{
  for(std::size_t ch = 0; ch < variant_.channels; ++ch)
  {
    if(routed(r, ch) and get(regs_, ch_[ch].enable) != 0 and get(regs_, ch_[ch].count) != 0)
    {
      return true;
    }
  }
  return false;
}

auto dma_l1l4::ready(std::size_t ch) const -> bool
{
  auto const& c = ch_[ch];
  return get(regs_, c.enable) != 0
     and get(regs_, c.count) != 0
     and (get(regs_, c.memory_to_memory) != 0 or requested(ch));
}

auto dma_l1l4::winner() const -> std::optional<std::size_t>
{
  constexpr auto none    = std::size_t{max_channels};
  auto const     skipped = variant_.memory_copy_yields
                               and state_.served != 0
                               and get(regs_, ch_[state_.served - 1u].memory_to_memory) != 0
                             ? std::size_t{state_.served - 1u}
                             : none;
  std::optional<std::size_t> best;
  for(std::size_t ch = 0; ch < variant_.channels; ++ch)
  {
    if(ch != skipped
       and ready(ch)
       and (not best or get(regs_, ch_[ch].priority) > get(regs_, ch_[*best].priority)))
    {
      best = ch;
    }
  }
  if(not best and skipped != none and ready(skipped))
  {
    best = skipped;
  }
  return best;
}

auto dma_l1l4::hclk_hz() -> std::uint64_t
{
  auto const hz = ctx_.clock.hz(hclk_);
  if(hz == 0 and not std::exchange(stopped_clock_logged_, true))
  {
    warn("CCR1", "HCLK is stopped: the transfer waits");
  }
  return hz;
}

void dma_l1l4::arbitrate(std::uint64_t at_ps)
{
  if(state_.scheduled or state_.arbitrating)
  {
    return;
  }
  if(not winner())
  {
    state_.served = 0;
    return;
  }
  if(hclk_hz() == 0)
  {
    return;
  }
  state_.arbitrating = true;
  state_.grant_ps    = at_ps;
  ctx_.events.schedule_at(vtime{at_ps}, grant_due, state_.generation, ctx_.clock);
}

void dma_l1l4::grant()
{
  state_.arbitrating = false;
  auto const ch      = winner();
  if(not ch)
  {
    state_.served = 0;
    return;
  }
  auto const hz = hclk_hz();
  if(hz == 0)
  {
    return;
  }
  auto const path   = route(*ch);
  auto const cycles = on_apb(path.source) or on_apb(path.target) ? variant_.item_cycles_apb
                                                                 : variant_.item_cycles_other;
  state_.granted    = static_cast<std::uint8_t>(*ch + 1);
  state_.scheduled  = true;
  state_.due_ps     = state_.grant_ps + cycles * ps_per_second / hz;
  ctx_.events.schedule_at(vtime{state_.due_ps}, transfer_due, state_.generation, ctx_.clock);
}

void dma_l1l4::finish_transfer()
{
  auto const ch    = std::size_t{state_.granted} - 1u;
  auto const base  = state_.due_ps;
  state_.scheduled = false;
  state_.granted   = 0;
  if(get(regs_, ch_[ch].enable) != 0 and get(regs_, ch_[ch].count) != 0)
  {
    transfer(ch);
    state_.served = static_cast<std::uint8_t>(ch + 1);
  }
  arbitrate(base);
}

void dma_l1l4::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if(payload != state_.generation)
  {
    return;
  }
  if(kind == grant_due and state_.arbitrating)
  {
    grant();
  }
  else if(kind == transfer_due and state_.scheduled)
  {
    finish_transfer();
  }
}

void dma_l1l4::warn_once(std::size_t ch, unsupported what)
{
  constexpr std::array<std::string_view, 2> texts{
      "a reserved PSIZE or MSIZE of 3: the channel transfers words",
      "CIRC with MEM2MEM, which RM0038 11.3.3 forbids: the copy runs once"};
  auto const index = static_cast<std::size_t>(what);
  if(not std::exchange(unsupported_logged_[index], true))
  {
    warn(std::format("CCR{}", ch + 1), std::format("channel {} uses {}", ch + 1, texts[index]));
  }
  if(ctx_.strict_peripherals)
  {
    throw model_error(std::string{desc_.name}, std::format("CCR{}", ch + 1), 0);
  }
}

auto dma_l1l4::width(std::size_t ch, field_ref size) -> std::uint8_t
{
  auto const code = get(regs_, size);
  if(code == 3)
  {
    warn_once(ch, unsupported::reserved_size);
    return 4;
  }
  return static_cast<std::uint8_t>(1u << code);
}

auto dma_l1l4::on_apb(std::uint32_t at) const -> bool
{
  return std::ranges::any_of(variant_.apb_windows, [at](bus_window const& window) {
    return at >= window.first and at <= window.last;
  });
}

auto dma_l1l4::route(std::size_t ch) -> leg
{
  auto const& c           = ch_[ch];
  auto const& s           = state_.channel[ch];
  auto const  psize       = width(ch, c.peripheral_size);
  auto const  msize       = width(ch, c.memory_size);
  auto const  from_memory = get(regs_, c.from_memory) != 0;
  auto const  peripheral  = (regs_.peek(c.cpar.offset) + s.peripheral_done) & ~(psize - 1u);
  auto const  memory      = (regs_.peek(c.cmar.offset) + s.memory_done) & ~(msize - 1u);
  return {
      .source     = from_memory ? memory : peripheral,
      .target     = from_memory ? peripheral : memory,
      .read_size  = from_memory ? msize : psize,
      .write_size = from_memory ? psize : msize};
}

void dma_l1l4::start(std::size_t ch)
{
  auto const& c = ch_[ch];
  auto&       s = state_.channel[ch];
  if(not s.loaded)
  {
    s.peripheral_done = 0;
    s.memory_done     = 0;
    s.programmed      = static_cast<std::uint16_t>(get(regs_, c.count));
    s.half_reported   = false;
    s.loaded          = true;
  }
  static_cast<void>(width(ch, c.peripheral_size));
  static_cast<void>(width(ch, c.memory_size));
  if(get(regs_, c.circular) != 0 and get(regs_, c.memory_to_memory) != 0)
  {
    warn_once(ch, unsupported::circular_memory);
  }
}

void dma_l1l4::transfer(std::size_t ch)
{
  auto& c                                            = ch_[ch];
  auto& s                                            = state_.channel[ch];
  auto const [source, target, read_size, write_size] = route(ch);
  constexpr bus_attrs by_dma{.by = initiator::dma};
  auto const          value = ctx_.services.read(source, read_size, by_dma, c.read_grant);
  if(not value)
  {
    fail(ch);
    return;
  }
  auto item = static_cast<std::uint32_t>(resize(*value, read_size, write_size, 0));
  auto at   = target;
  auto size = write_size;
  if(size < 4 and on_apb(target))
  {
    item = size == 1 ? item * 0x0101'0101u : item * 0x0001'0001u;
    at   = target & ~3u;
    size = 4;
  }
  if(not ctx_.services.write(at, size, item, by_dma, c.write_grant))
  {
    fail(ch);
    return;
  }
  if(get(regs_, c.peripheral_increment) != 0)
  {
    s.peripheral_done += width(ch, c.peripheral_size);
  }
  if(get(regs_, c.memory_increment) != 0)
  {
    s.memory_done += width(ch, c.memory_size);
  }
  auto const left     = get(regs_, c.count) - 1u;
  auto const hardware = get(regs_, c.memory_to_memory) == 0;
  update(regs_, c.count, left);
  if(hardware)
  {
    for(std::size_t r = 0; r < variant_.requests.size() and r < max_requests; ++r)
    {
      if(routed(r, ch))
      {
        state_.stale[r] = 0;
      }
    }
    for(std::size_t r = 0; r < variant_.requests.size() and r < max_requests; ++r)
    {
      if(routed(r, ch) and state_.request[r] != 0)
      {
        for(auto* const requester : requesters_.acknowledging(ctx_.peers, *this, first_of(r)))
        {
          requester->acknowledged(*this, first_of(r));
        }
      }
    }
    if(left == 1)
    {
      tell(ch, &dma_requester::last_but_one);
    }
  }
  if(not s.half_reported and left * 2u <= s.programmed)
  {
    s.half_reported = true;
    raise(ch, c.half);
  }
  if(left != 0)
  {
    return;
  }
  raise(ch, c.complete);
  if(hardware)
  {
    tell(ch, &dma_requester::count_ended);
  }
  if(get(regs_, c.circular) != 0 and hardware)
  {
    update(regs_, c.count, s.programmed);
    s.peripheral_done = 0;
    s.memory_done     = 0;
    s.half_reported   = false;
    return;
  }
  if(hardware)
  {
    tell(ch, &dma_requester::transfer_completed);
  }
}

void dma_l1l4::tell(
    std::size_t ch,
    void (dma_requester::*signal)(dma_controller const&, std::uint32_t))
{
  for(std::size_t r = 0; r < variant_.requests.size() and r < max_requests; ++r)
  {
    if(routed(r, ch))
    {
      for(auto* const requester : requesters_.resolve(ctx_.peers))
      {
        (requester->*signal)(*this, first_of(r));
      }
    }
  }
}

void dma_l1l4::fail(std::size_t ch)
{
  update(regs_, ch_[ch].enable, 0);
  raise(ch, ch_[ch].error);
}

void dma_l1l4::raise(std::size_t ch, field_ref flag)
{
  update(regs_, flag, 1);
  interrupts(ch);
}

void dma_l1l4::interrupts(std::size_t ch)
{
  auto const& c        = ch_[ch];
  auto const  complete = get(regs_, c.complete) != 0;
  auto const  half     = get(regs_, c.half) != 0;
  auto const  error    = get(regs_, c.error) != 0;
  update(regs_, c.global, complete or half or error ? 1 : 0);
  auto const level = (complete and get(regs_, c.complete_enable) != 0)
                  or (half and get(regs_, c.half_enable) != 0)
                  or (error and get(regs_, c.error_enable) != 0);
  if(level)
  {
    c.line->raise();
  }
  else
  {
    c.line->lower();
  }
}

template <std::size_t Ch> void dma_l1l4::control_written(std::uint32_t old, std::uint32_t now)
{
  auto const& c      = ch_[Ch];
  auto const  was_on = c.enable.of(old) != 0;
  if(variant_.config_locked and was_on)
  {
    now = (now & ~c.locked) | (old & c.locked);
    regs_.poke(c.ccr.offset, now);
  }
  if(variant_.error_blocks_enable
     and not was_on
     and get(regs_, c.error) != 0
     and c.enable.of(now) != 0)
  {
    now = c.enable.with(now, 0);
    regs_.poke(c.ccr.offset, now);
  }
  if(c.enable.of(now) != 0 and not was_on)
  {
    start(Ch);
  }
  interrupts(Ch);
  arbitrate(ctx_.clock.time().ps);
}

template <std::size_t Ch> void dma_l1l4::count_written(std::uint32_t old, std::uint32_t)
{
  if(get(regs_, ch_[Ch].enable) != 0)
  {
    regs_.poke(ch_[Ch].cndtr.offset, old);
    return;
  }
  state_.channel[Ch].loaded = false;
}

void dma_l1l4::clear_written(std::uint32_t, std::uint32_t now)
{
  for(std::size_t ch = 0; ch < variant_.channels; ++ch)
  {
    auto const& c   = ch_[ch];
    auto const  all = c.clear_global.of(now) != 0;
    if(all or c.clear_complete.of(now) != 0)
    {
      update(regs_, c.complete, 0);
    }
    if(all or c.clear_half.of(now) != 0)
    {
      update(regs_, c.half, 0);
    }
    if(all or c.clear_error.of(now) != 0)
    {
      update(regs_, c.error, 0);
    }
    interrupts(ch);
  }
  regs_.poke(ch_[0].clear_global.offset, 0);
}

void dma_l1l4::on_poked(std::uint32_t offset)
{
  for(std::size_t ch = 0; ch < variant_.channels; ++ch)
  {
    if(offset == ch_[ch].cndtr.offset and get(regs_, ch_[ch].enable) == 0)
    {
      state_.channel[ch].loaded = false;
    }
  }
}

void dma_l1l4::selection_written(std::uint32_t, std::uint32_t)
{
  arbitrate(ctx_.clock.time().ps);
}

auto dma_l1l4::on_write(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    std::uint32_t  old,
    std::uint32_t  value,
    access_ctx     ctx) -> std::expected<void, bus_error>
{
  if(variant_.word_only and size != 4 and ctx.by != initiator::debugger)
  {
    auto const word  = offset & ~3u;
    auto const named = std::ranges::find_if(
        desc_.registers, [&](register_desc const& r) { return r.offset == word; });
    auto const name = named != desc_.registers.end() ? named->name : std::string{};
    warn_once_or_refuse(narrow_logged_, name, word, [&] {
      return std::format(
          "a {}-byte write to {}: the DMA registers take 32-bit accesses, RM0351 11.6", size, name);
    });
  }
  return dispatch_model::on_write(regs, offset, size, old, value, ctx);
}

auto dma_l1l4::request_of(std::string_view signal) const -> std::optional<std::uint32_t>
{
  auto const found = std::ranges::find(variant_.requests, signal, &dma_l1l4_request::signal);
  if(found == variant_.requests.end())
  {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(found - variant_.requests.begin());
}

void dma_l1l4::on_request(std::uint32_t request, bool level)
{
  if(request >= max_requests or request >= variant_.requests.size())
  {
    return;
  }
  auto const signal = variant_.requests[request].signal;
  for(std::size_t r = 0; r < variant_.requests.size(); ++r)
  {
    if(variant_.requests[r].signal == signal)
    {
      state_.request[r] = level ? 1 : 0;
    }
  }
  if(level)
  {
    arbitrate(ctx_.clock.time().ps);
  }
}

void dma_l1l4::on_request_event(std::uint32_t request, request_event event)
{
  if(request >= max_requests or request >= variant_.requests.size())
  {
    return;
  }
  auto const signal = variant_.requests[request].signal;
  auto const level  = state_.request[request] != 0;
  auto const read   = event == request_event::read_by_cpu
                and variant_.stale_request
                and level
                and not serving(request);
  auto const cleared = event == request_event::cleared or event == request_event::dropped;
  if(not read and not cleared)
  {
    return;
  }
  for(std::size_t r = 0; r < variant_.requests.size() and r < max_requests; ++r)
  {
    if(variant_.requests[r].signal == signal)
    {
      state_.stale[r] = read ? 1 : 0;
    }
  }
}
}

auto dma_l1l4_factory(dma_l1l4_variant variant) -> model_factory
{
  return [variant](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    auto const base = writes_by_count(variant.channels, std::make_index_sequence<max_channels>{});
    std::vector<write_entry<dma_l1l4>> table{base.begin(), base.end()};
    if(not variant.selection_register.empty())
    {
      table.push_back({variant.selection_register, &dma_l1l4::selection_written});
    }
    return std::make_shared<dma_l1l4>(ctx, desc, variant, table);
  };
}

namespace
{
constexpr auto dma1_instances = std::to_array<std::string_view>({"DMA1"});
constexpr auto dma2_instances = std::to_array<std::string_view>({"DMA2"});
constexpr auto dma_l1l4_table = std::to_array<builtin>({
    row_of<^^dma_l1l4_factory, ^^l1_dma1>(
        {.ip              = "DMA",
         .ip_version_glob = "STM32L1*_dma_*",
         .instance_globs  = dma1_instances,
         .families        = family::l1}),
    row_of<^^dma_l1l4_factory, ^^l1_dma2>(
        {.ip              = "DMA",
         .ip_version_glob = "STM32L1*_dma_*",
         .instance_globs  = dma2_instances,
         .families        = family::l1}),
    row_of<^^dma_l1l4_factory, ^^l4_dma1>(
        {.ip              = "DMA",
         .ip_version_glob = "STM32L4*_dma_*",
         .instance_globs  = dma1_instances,
         .families        = family::l4}),
    row_of<^^dma_l1l4_factory, ^^l4_dma2>(
        {.ip              = "DMA",
         .ip_version_glob = "STM32L4*_dma_*",
         .instance_globs  = dma2_instances,
         .families        = family::l4}),
});
}

auto dma_l1l4_rows() -> std::span<builtin const>
{
  return dma_l1l4_table;
}
}
