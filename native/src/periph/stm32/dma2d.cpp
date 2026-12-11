#include "dma2d_engine.hpp"
#include "dma2d_rows.hpp"
#include "gtzc.hpp"
#include "model_base.hpp"

#include <popcorn/core/clock.hpp>
#include <popcorn/core/services.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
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
namespace pix = popcorn::periph::stm32::dma2d;

constexpr std::uint32_t clut_first        = 0x400;
constexpr std::uint32_t clut_bank_bytes   = 0x400;
constexpr std::uint32_t clut_bank_words   = 256;
constexpr unsigned      clut_banks        = 2;
constexpr std::uint32_t clut_end          = clut_first + clut_banks * clut_bank_bytes;
constexpr std::uint32_t last_mode         = 5;
constexpr std::uint32_t last_input        = 10;
constexpr std::uint32_t last_output       = 4;
constexpr std::uint32_t reserved_alpha    = 3;
constexpr std::uint32_t memory_to_memory  = 0;
constexpr std::uint32_t with_pfc          = 1;
constexpr std::uint32_t blend             = 2;
constexpr std::uint32_t register_fill     = 3;
constexpr std::uint32_t blend_fixed_fg    = 4;
constexpr std::uint32_t blend_fixed_bg    = 5;
constexpr std::uint32_t line_done         = 0;
constexpr std::uint64_t address_space     = std::uint64_t{1} << 32;
constexpr std::uint32_t pixel_offset_mask = 0x3FFF;

struct dma2d_state
{
  std::array<std::uint32_t, clut_banks * clut_bank_words> clut{};
  std::uint64_t                                           anchor_ps{};
  std::uint64_t                                           anchor_quarters{};
  std::uint64_t                                           due{};
  std::uint64_t                                           load_len{};
  std::uint64_t                                           queued{};
  std::uint64_t                                           plan_latency{};
  std::uint64_t                                           plan_period{};
  std::uint64_t                                           plan_interval{};
  std::uint64_t                                           plan_first{};
  std::uint64_t                                           plan_twif{};
  std::uint32_t                                           plan_line_bursts{};
  std::uint32_t                                           plan_bursts{};
  std::uint32_t                                           written{};
  std::uint32_t                                           generation{};
  std::uint32_t                                           rate_hz{};
  std::uint32_t                                           line{};
  std::uint32_t                                           twif_line{};
  bool                                                    running{};

  friend auto operator==(dma2d_state const&, dma2d_state const&) -> bool = default;
};

struct layer_config
{
  std::uint32_t format{};
  std::uint32_t alpha_mode{};
  std::uint32_t alpha{};
  std::uint32_t address{};
  std::uint32_t offset{};
  std::uint32_t color{};
  bool          rbs{};
  bool          ai{};
  bool          clut_rgb888{};
};

struct transfer_config
{
  std::uint32_t mode{};
  bool          byte_offsets{};
  std::uint32_t pixels{};
  std::uint32_t lines{};
  layer_config  fg;
  layer_config  bg;
  std::uint32_t output_format{};
  std::uint32_t output_address{};
  std::uint32_t output_offset{};
  std::uint32_t output_color{};
  bool          output_rbs{};
  bool          output_ai{};
  bool          swap_bytes{};
};

enum class item_kind
{
  data,
  watermark,
  finish
};

struct item
{
  item_kind     kind{};
  std::uint64_t due{};
};

struct clut_config
{
  std::uint32_t address{};
  std::uint32_t entries{};
  bool          rgb888{};
};

constexpr auto clut_name(std::uint32_t offset) -> std::string_view
{
  return offset < clut_first + clut_bank_bytes ? "FGCLUT" : "BGCLUT";
}

constexpr auto alignment(unsigned bits) -> std::uint32_t
{
  return bits == 32 ? 4 : bits == 16 ? 2 : 1;
}

constexpr auto fetches_foreground(std::uint32_t mode) -> bool
{
  return mode == memory_to_memory or mode == with_pfc or mode == blend or mode == blend_fixed_bg;
}

constexpr auto fetches_background(std::uint32_t mode) -> bool
{
  return mode == blend or mode == blend_fixed_fg;
}

constexpr auto four_bit(std::uint32_t format) -> bool
{
  return format == static_cast<std::uint32_t>(pix::in_format::l4)
      or format == static_cast<std::uint32_t>(pix::in_format::a4);
}

constexpr auto layer_valid(layer_config const& layer, transfer_config const& transfer) -> bool
{
  if(layer.format > last_input or layer.alpha_mode == reserved_alpha)
  {
    return false;
  }
  auto const bits = pix::bits_per_pixel(static_cast<pix::in_format>(layer.format));
  if(layer.address % alignment(bits) != 0)
  {
    return false;
  }
  if(four_bit(layer.format))
  {
    auto const offset = transfer.byte_offsets ? 0 : layer.offset;
    return transfer.pixels % 2 == 0 and offset % 2 == 0;
  }
  return true;
}

constexpr auto output_bits(transfer_config const& transfer) -> unsigned
{
  return transfer.mode == memory_to_memory
           ? pix::bits_per_pixel(static_cast<pix::in_format>(transfer.fg.format))
           : pix::bits_per_pixel(static_cast<pix::out_format>(transfer.output_format));
}

constexpr auto output_valid(transfer_config const& transfer) -> bool
{
  if(transfer.mode != memory_to_memory and transfer.output_format > last_output)
  {
    return false;
  }
  auto const bits = output_bits(transfer);
  if(transfer.mode != memory_to_memory
     and transfer.mode != blend_fixed_fg
     and transfer.output_address % alignment(bits) != 0)
  {
    return false;
  }
  if(not transfer.swap_bytes)
  {
    return true;
  }
  auto const line_bits = transfer.output_offset * (transfer.byte_offsets ? 8u : bits);
  return transfer.pixels % 2 == 0 and transfer.output_address % 2 == 0 and line_bits % 16 == 0;
}

constexpr auto transfer_valid(transfer_config const& transfer) -> bool
{
  if(transfer.mode > last_mode or transfer.pixels == 0 or transfer.lines == 0)
  {
    return false;
  }
  if(fetches_foreground(transfer.mode) and not layer_valid(transfer.fg, transfer))
  {
    return false;
  }
  if(fetches_background(transfer.mode) and not layer_valid(transfer.bg, transfer))
  {
    return false;
  }
  if((transfer.mode == blend_fixed_fg and transfer.fg.alpha_mode == reserved_alpha)
     or (transfer.mode == blend_fixed_bg and transfer.bg.alpha_mode == reserved_alpha))
  {
    return false;
  }
  return output_valid(transfer);
}

constexpr auto clut_valid(clut_config const& clut) -> bool
{
  return clut.rgb888 or clut.address % 4 == 0;
}

constexpr auto output_sink(transfer_config const& transfer) -> pix::sink
{
  return {
      .fmt        = static_cast<pix::out_format>(transfer.output_format),
      .rbs        = transfer.output_rbs,
      .ai         = transfer.output_ai,
      .swap_bytes = transfer.swap_bytes};
}

auto input_layer(layer_config const& config, std::span<std::uint32_t const, 256> clut) -> pix::layer
{
  return {
      .fmt         = static_cast<pix::in_format>(config.format),
      .am          = static_cast<pix::alpha_mode>(config.alpha_mode),
      .alpha       = static_cast<std::uint8_t>(config.alpha),
      .rbs         = config.rbs,
      .ai          = config.ai,
      .color       = config.color,
      .clut_rgb888 = config.clut_rgb888,
      .clut        = clut};
}

auto fixed_pixel(layer_config const& config) -> std::uint32_t
{
  auto layer        = input_layer(config, pix::empty_clut);
  layer.fmt         = pix::in_format::argb8888;
  auto const source = std::to_array<std::byte>(
      {static_cast<std::byte>(config.color & 0xFFu),
       static_cast<std::byte>((config.color >> 8) & 0xFFu),
       static_cast<std::byte>((config.color >> 16) & 0xFFu), std::byte{0xFF}});
  std::uint32_t pixel{};
  pix::decode_line(layer, source, 0, std::span{&pixel, 1});
  return pixel;
}

constexpr auto bytes_of(std::uint32_t pixels, unsigned bits) -> std::uint64_t
{
  return (std::uint64_t{pixels} * bits + 7) / 8;
}

constexpr auto words_of(std::uint32_t pixels, unsigned bits) -> std::uint64_t
{
  return (std::uint64_t{pixels} * bits + 31) / 32;
}

constexpr auto offset_bytes(std::uint32_t offset, bool in_bytes, unsigned bits) -> std::uint64_t
{
  return in_bytes ? offset : std::uint64_t{offset & pixel_offset_mask} * bits / 8;
}

constexpr auto layer_bits(layer_config const& layer) -> unsigned
{
  return pix::bits_per_pixel(static_cast<pix::in_format>(layer.format));
}

constexpr auto odd_nibble_offset(transfer_config const& transfer) -> bool
{
  return transfer.mode == memory_to_memory
     and four_bit(transfer.fg.format)
     and not transfer.byte_offsets
     and (transfer.output_offset & pixel_offset_mask) % 2 != 0;
}

constexpr auto
    line_start(std::uint32_t base, std::uint64_t bytes, std::uint64_t gap, std::uint32_t line)
        -> std::optional<std::uint32_t>
{
  auto const first = base + std::uint64_t{line} * (bytes + gap);
  if(first + bytes > address_space)
  {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(first);
}

constexpr auto round_div(std::uint64_t numerator, std::uint64_t denominator) -> std::uint64_t
{
  return (2 * numerator + denominator) / (2 * denominator);
}

struct burst_plan
{
  std::uint64_t latency{};
  std::uint64_t period{};
  std::uint64_t interval{};
  std::uint64_t first{};
  std::uint64_t twif{};
  std::uint32_t line_bursts{};
};

constexpr auto burst_plan_of(
    transfer_config const&    transfer,
    dma2d_burst_timing const& timing,
    std::uint32_t             dead) -> burst_plan
{
  auto const bits = std::uint64_t{output_bits(transfer)};
  auto const line = bytes_of(transfer.pixels, static_cast<unsigned>(bits));
  burst_plan plan{
      .line_bursts =
          static_cast<std::uint32_t>((line + timing.burst_bytes - 1) / timing.burst_bytes)};
  auto const burst_words = timing.burst_bytes / 4;
  if(transfer.mode == register_fill)
  {
    plan.latency  = timing.fill_latency;
    plan.period   = timing.fill_period_base + round_div(timing.fill_period_bits, bits);
    plan.first    = (32 - bits) * timing.fill_first_slope / 16;
    plan.twif     = (bits - 16) * timing.fill_twif_slope / 16;
    plan.interval = plan.period - timing.fill_rebate;
    plan.period += std::uint64_t{4} * dead * burst_words;
    plan.interval += std::uint64_t{4} * dead * burst_words;
    return plan;
  }
  std::uint64_t read_words{};
  std::uint64_t read{};
  for(auto const& [fetched, layer] : {
          std::pair{fetches_foreground(transfer.mode), &transfer.fg},
          std::pair{fetches_background(transfer.mode), &transfer.bg}
  })
  {
    if(fetched)
    {
      read_words += (burst_words * layer_bits(*layer) + bits - 1) / bits;
      read += round_div(std::uint64_t{timing.bus_word} * burst_words * layer_bits(*layer), bits);
    }
  }
  auto const narrowing = transfer.mode == with_pfc and bits < layer_bits(transfer.fg);
  auto const extra     = std::uint64_t{4} * dead;
  plan.latency         = narrowing ? timing.narrowing_latency : timing.bus_latency;
  plan.interval =
      read + timing.bus_word * burst_words - timing.bus_rebate + extra * (read_words + burst_words);
  plan.period = plan.interval - (narrowing ? timing.narrowing_rebate : 0);
  plan.first  = transfer.mode == memory_to_memory ? timing.copy_first + extra * read_words
                                                  : read + extra * read_words;
  plan.twif   = transfer.mode == memory_to_memory ? 0
              : narrowing                         ? timing.narrowing_twif
                                                  : timing.blend_twif;
  return plan;
}

constexpr auto
    load_cycles(clut_config const& clut, dma2d_variant const& variant, std::uint32_t dead)
        -> std::uint64_t
{
  auto const words = words_of(clut.entries, clut.rgb888 ? 24 : 32);
  return words * (std::uint64_t{variant.cycles_per_word} + dead) + variant.line_overhead;
}

constexpr auto quarters_in(std::uint64_t ps, std::uint32_t hz) -> std::uint64_t
{
  return static_cast<std::uint64_t>(
      (static_cast<unsigned __int128>(ps) * hz * 8 + ps_per_second) / (2 * ps_per_second));
}

constexpr auto ps_of(std::uint64_t quarters, std::uint32_t hz) -> std::uint64_t
{
  return static_cast<std::uint64_t>(
      (static_cast<unsigned __int128>(quarters) * ps_per_second + 4 * std::uint64_t{hz} - 1)
      / (4 * std::uint64_t{hz}));
}

struct layer_regs
{
  reg_ref   memory;
  reg_ref   offset;
  reg_ref   pfc;
  reg_ref   color;
  reg_ref   clut_memory;
  field_ref format;
  field_ref alpha_mode;
  field_ref alpha;
  field_ref rbs;
  field_ref ai;
  field_ref clut_format;
  field_ref clut_size;
  field_ref clut_start;
};

constexpr unsigned any_bank = clut_banks;

struct lock_row
{
  std::uint32_t word{};
  std::uint32_t transfer{};
  std::uint32_t clut{};
  unsigned      bank{};
};

struct interrupt_pair
{
  field_ref flag;
  field_ref enable;
};

constexpr std::array<std::string_view, 6> flag_names{"CEIF", "CTCIF", "CAEIF",
                                                     "TWIF", "TCIF",  "TEIF"};
constexpr std::array<std::string_view, 6> enable_names{"CEIE", "CTCIE", "CAEIE",
                                                       "TWIE", "TCIE",  "TEIE"};

/**
 * @brief Chrom-ART accelerator of the STM32U575 and STM32U585, RM0456 chapter 19: the registers,
 *        the flags and `DMA2D_IRQn`, the two CLUT memories with their automatic loading, the
 *        configuration check of a START and the six transfer modes of `CR.MODE`.
 *
 *        A transfer writes bursts of 32 bytes of output. A transfer of `N` bursts, `N` the sum over
 *        its lines of the line bytes divided by 32 and rounded up, ends `L + P * N` HCLK cycles
 *        after START, measured on an STM32U575 at 4 MHz for the eight shapes of the timing
 *        measurement of 2026-12-08, the polled `TCIF` of its 32 cells within 3 cycles of the model,
 *        exact for 24 of them. The burst `j` is in memory from `a + (j - 1) * P_w` cycles, and a
 *        line costs nothing of its own. `L` and `P` are 23 and 14 for register-to-memory ARGB8888,
 *        23 and 21 for RGB565, 13 and 27 for memory-to-memory and for the PFC ARGB8888 to ARGB8888,
 *        and 13 and 55 for the blend of ARGB8888 over RGB565 to RGB565, measured. The PFC ARGB8888
 *        to RGB565 takes 19 and 40.5 and the blend of ARGB8888 over ARGB8888 13 and 41, fits of the
 *        measured 18.5 and 40.55 and 12.3 and 41.1, inferred. `a` and `P_w` are the model's fit of
 *        the byte staircase, see the abort rule for its residual. Every other format and mode
 *        follows the same laws, inferred: a bus-bound burst takes 1.75 cycles per 32-bit word read
 *        or written and one cycle less, `L` is 13 and 19 for a PFC to an output narrower than its
 *        input, the first burst waits for the words it reads and a copy for 1.5 cycles, a fill of
 *        `b` bits per pixel takes `7 + 224 / b` cycles per burst, and the time is kept in quarters
 *        of an HCLK cycle.
 *        The dead time is `AMTCR.DT` while `AMTCR.EN` is 1 and 0 otherwise, it adds that many
 *        cycles to every 32-bit word of a burst, read or written, and its value at START holds for
 *        the transfer, inferred. RM0456 gives no cycle count. An HCLK change after START keeps the
 *        quarter cycles elapsed, rounded to the nearest, and runs the rest at the new rate, an HCLK
 *        of 0 Hz holds the transfer until the clock returns, inferred. A START with the HCLK
 *        stopped logs one warning, raises model_error under strict_peripherals and otherwise starts
 *        the transfer held. The destination line is written with its last burst and its source read
 *        then, so a read of the destination between two writes sees the earlier lines only. Line
 *        addresses advance by the line bytes plus `LO`, in pixels of the layer format (`LO[13:0]`)
 *        or in bytes with `LOM`. Register-to-memory writes `OCOLR` in the `OPFCCR` format as
 *        written, `RBS` and `AI` do not apply there while they apply in the PFC mode 1, measured on
 *        an STM32U575, RM0456 19.3.8 says otherwise, and `SB` swaps the bytes written, inferred.
 *        `RBS` and `AI` of the output stage of the blend modes 2, 4 and 5 are inferred.
 *        Memory-to-memory copies the source bytes unchanged and `SB` has no effect there, measured
 *        on an STM32U575 for 16 RGB565 pixels and inferred for the other formats, so a `SB`
 *        configuration the PFC modes refuse does not set `CEIF`, inferred. When the last burst is
 *        complete START, ABORT and SUSP clear and `TCIF` sets. `TWIF` sets with the line `LW`
 *        counted from 1, never for an `LW` of 0 or above `NL`, and with the last line for `LW` =
 *        `NL`, measured on an STM32U575. It rises 0 to 27 cycles after the end of a line below `NL`
 *        and with `TCIF` for `LW` = `NL`, see the timing rule. A written ABORT clears START and
 *        ABORT with no `TCIF`, measured on an STM32U575, and SUSP too, inferred. A written SUSP
 *        freezes the elapsed cycles until it is cleared and the transfer ends as if it had started
 *        later by the time suspended. At an ABORT and at a SUSP the bursts that began, the burst in
 *        flight included, are written, `bursts(d)` = 0 for `d` below `a` and 1 + floor((`d` - `a`)
 *        / `P_w`) after, each burst 32 bytes and a partial last burst of a line its remaining
 *        bytes, byte-wise with no pixel rounding. The 32 byte bursts and the byte-wise count are
 *        measured on an STM32U575, the values of `a` and `P_w` are the model's fit of the measured
 *        staircase and inferred outside its residual, see the abort rule. SUSP then ABORT leaves
 *        the bytes of an ABORT at the same cycle, measured on a PFC ARGB8888 line, inferred for the
 *        other modes. Resuming writes the rest of the transfer with its bursts, inferred. ABORT or
 *        SUSP written while no START is set stay set, a START that then passes the check aborts at
 *        once with ABORT and starts suspended with SUSP, inferred. A refused access of either block
 *        call, an address that leaves the 32-bit space, or an unmapped, closed or write-refused
 *        target ends the transfer at that line with `TEIF` and START cleared, and the bytes of the
 *        line before the failing access stay written, none of an unreadable source line, inferred.
 *        The same ends an ABORT or a SUSP whose pixels reach a refused address, inferred. A
 *        firewall verdict that reads zero and drops writes is no error. The block calls carry the
 *        DMA master attributes: Secure and privileged as the TZSC `DMA2DSEC` and `DMA2DPRIV` bits
 *        say under TrustZone, Non-secure and privileged without TrustZone since no TZSC exists to
 *        set the privilege, inferred and not measurable, since no unprivileged Non-secure master
 *        exists without TrustZone. A 4-bit memory-to-memory transfer with an odd `OOR` in pixels is
 *        unsupported.
 *
 *        Modes 1, 2, 4 and 5 convert each line. A fetched layer expands to ARGB8888 with `RBS`,
 *        then `AI` on its alpha and on `ALPHA`, then `AM`, in that order, inferred. `AM` replaces
 *        the alpha or takes the product `alpha * ALPHA / 255` rounded down, measured on an
 *        STM32U575. Mode 1 writes that layer. Modes 2, 4 and 5 blend the foreground over the
 *        background with both divisions of the blend equation rounded down and the pixel 0x00FFFFFF
 *        when the output alpha is 0, measured on an STM32U575 for a foreground of alpha 0 over a
 *        background of alpha 0 and for mode 4 with `AI`, the colors of the layers varied. The layer
 *        that fetches nothing in modes 4 and 5 is the pixel of its `xxCOLR` with alpha 0xFF, `RBS`,
 *        `AI`, `AM` and `ALPHA` of that layer applied, measured on an STM32U575, and its `CM`
 *        ignored, inferred. The output pixel narrows to the `OPFCCR` format by dropping the low
 *        bits, with `RBS` and `AI` applied first and `SB` after, in the PFC mode 1, measured on an
 *        STM32U575, in the blend modes inferred. The foreground, the background and the output each
 *        follow their own `xxOR` and format, `PL` and `NL` are shared, and a line is read from
 *        every fetched layer before it is written, so an output that overlaps a source sees the
 *        lines written before it, inferred. A line stopped by SUSP reads the rest of its sources
 *        when it resumes, so an overlapping output sees the stopped prefix, inferred.
 *
 *        `DMA2D_ISR` flags are set by hardware only and `DMA2D_IFCR` clears them through the
 *        description's cross rules, reading 0. `DMA2D_IRQn` is high while a flag and its `CR`
 *        enable are both set. While `CR.START` is 1, `CR.MODE` and `CR.LOM`, the address, offset
 *        and color registers, `NLR`, `LWR`, `OPFCCR`, `OCOLR`, both `xxCMAR` and `ALPHA`, `RBS`,
 *        `AI`, `AM` and `CM` of `FGPFCCR` and `BGPFCCR` ignore writes, RM0456 19.5. While a CLUT
 *        loading START is 1, `OCOLR` and both `xxCMAR` ignore writes, and so do `CS` and `CCM` of
 *        the `xxPFCCR` of the bank that loads, RM0456 19.5.8 to 19.5.18. That `RBS` and `AI` lock
 *        with `CR.START`, that a loading of either bank locks `OCOLR` and both `xxCMAR`, and that
 *        `CS` and `CCM` lock per bank are inferred. `START` and `ABORT` are set by a written 1 and
 *        never cleared by a written 0.
 *
 *        A START of a data transfer while a CLUT loading runs, or of a CLUT loading while another
 *        loading or a data transfer runs, clears START and sets no flag whatever its configuration,
 *        inferred. A START that fails the configuration check of RM0456 19.3.13 sets `CEIF`, clears
 *        START and leaves memory untouched. A data START that fails the check, and one refused as
 *        busy, also clears `ABORT` and `SUSP`, a refused CLUT loading START leaves them, inferred.
 *        The check reads the foreground registers in modes 0, 1, 2 and 5 and the background
 *        registers in modes 2 and 4, inferred from the conflicting lists of 19.3.13. It checks
 *        `OPFCCR.CM` in modes 1 to 5 and the alignment of `OMAR` against it in modes 1, 2, 3 and 5.
 *        An RGB888 pixel and a 24-bit CLUT entry need byte alignment, inferred. A reserved `AM` of
 *        a fetched layer, or of the fixed layer of mode 4 or 5, is a configuration error,
 *        inferred. `LO[15:14]` of a line offset in pixels, multiples of 16384 pixels, change none
 *        of these checks.
 *
 *        A fetched layer with an L8, AL44, AL88 or L4 format looks its pixels up in the CLUT of
 *        its own bank, the foreground in `FGCLUT` and the background in `BGCLUT`, an index above
 *        `CS` reading the entry stored, measured on an STM32U575.
 *
 *        `FGCLUT` and `BGCLUT` are 256-word memories at 0x400 and 0x800, their first word is the
 *        register of that name. A 32-bit access reaches their words. A byte or half-word write of
 *        the CPU or a DMA is dropped and a read returns the stored lanes, each logs one warning and
 *        raises model_error under strict_peripherals, inferred. They keep their words over an RCC
 *        reset of `DMA2DRST`, measured on an STM32U575 in 20 of 20 repeats for both banks. A system
 *        reset of every kind keeps them, inferred, the board record names no kind. A power-on and a
 *        brown-out reset clear them to 0, a stand-in for the undefined SRAM content of the chip,
 *        inferred. An RCC reset of `DMA2DRST` returns the registers and the flags to their reset
 *        values.
 *
 *        A START in `FGPFCCR` or `BGPFCCR` that passes the check loads `CS + 1` entries from
 *        `xxCMAR` into the CLUT of that bank, 4 bytes each for `CCM` 0 and 3 bytes each, blue
 *        first, for `CCM` 1. The table is read with one block call at the end of the loading, the
 *        DMA master attributes of a transfer, and a 24-bit entry is stored with alpha 0xFF,
 *        measured on an STM32U575 through an L8 pixel into ARGB8888. The loading ends
 *        `start_latency` plus the words of the table times the cycles per word and the dead time,
 *        plus `line_overhead`, HCLK cycles after START, inferred. It then sets `CTCIF`, clears
 *        START and raises `DMA2D_IRQn` with `CTCIE`. A refused access of the block call sets `TEIF`
 *        instead and no `CTCIF`, the entries wholly before the refused access stay stored,
 *        inferred. A table that leaves the 32-bit space sets `TEIF` and stores no entry, inferred.
 *        ABORT and SUSP of `CR` act on a loading as on a transfer. At either the entries the
 *        elapsed cycles cover, `elapsed * entries / loading cycles` rounded down, are stored. An
 *        abort sets no `CTCIF` and clears START of the bank, ABORT and SUSP, a suspend freezes the
 *        elapsed cycles, inferred. An ABORT stored while idle aborts a CLUT START that passes the
 *        check at once and stores no entry, a SUSP stored while idle starts it suspended, inferred.
 *        A data START refused as busy clears SUSP and releases a suspended loading, inferred.
 *
 *        RM0456 19.3.13 makes the CLUT inaccessible to the CPU while a transfer that uses it runs
 *        and 19.3.16 lists a CLUT access during a loading or a transfer as the `CAEIF` case. An
 *        access of the CPU to a CLUT window sets `CAEIF` while `CR.START` is 1 or while START of
 *        the `xxPFCCR` of that bank is 1. That a transfer of any color format closes both banks,
 *        that an access of a DMA master counts as well and that a debugger access is served and
 *        sets no flag are inferred. A read returns 0 and a write is dropped, the other bank stays
 *        accessible during a loading, inferred.
 *
 * @limits dma2d DMA2D
 *
 * @group u5 rule "Modes and formats"
 * - `CR.MODE` 0 to 5 run: memory-to-memory copy, pixel format conversion, blend, register-to-memory
 *   fill, blend with a fixed foreground color and blend with a fixed background color, in the
 *   register encoding of RM0456 19.5.1.
 * - A fetched layer in ARGB8888, RGB888, RGB565, ARGB1555, ARGB4444, L8, AL44, AL88, L4, A8 or A4
 *   expands to ARGB8888. The output is ARGB8888, RGB888, RGB565, ARGB1555 or ARGB4444 and narrows
 *   by dropping the low bits of each channel, measured on an STM32U575. `RBS` and `AI` of `OPFCCR`
 *   apply before the narrowing and `SB` after it in the PFC mode 1, measured on an STM32U575, and
 *   in the blend modes 2, 4 and 5, inferred.
 * - Register-to-memory writes `OCOLR` in the `OPFCCR` format as written, `RBS` and `AI` do not
 *   apply, measured on an STM32U575, RM0456 19.3.8 says they swap its R and B fields and invert
 *   its alpha. `SB` swaps the bytes written, inferred.
 * - Memory-to-memory copies the source bytes unchanged, `SB` has no effect, measured on an
 *   STM32U575 for 16 RGB565 pixels and inferred for the other formats. A `SB` configuration that
 *   the alignment check of the PFC modes refuses starts and sets no `CEIF`, inferred.
 * - The fixed layer of mode 4 and 5 is the pixel of its color register with alpha 0xFF, and `RBS`,
 *   `AI`, `AM` and `ALPHA` of that layer apply, measured on an STM32U575. Its `CM` is ignored,
 *   inferred.
 * - A memory-to-memory START of a 4-bit format with an odd `OOR` in pixels logs one warning and
 *   leaves START set with no line scheduled until ABORT or a reset clears it. Under
 *   strict_peripherals it raises model_error and leaves START clear. While START is set the CLUT
 *   windows raise `CAEIF` and read 0, as during any transfer, until ABORT or a reset.
 *
 * @group u5 rule "Timing"
 * - A transfer of `N` bursts of 32 bytes ends `L + P * N` HCLK cycles after START, the burst `j` is
 *   in memory from `a + (j - 1) * P_w`, the line `k` is written with its last burst and a line
 *   costs nothing of its own. `L` and `P` are measured on an STM32U575 NUCLEO-U575ZI-Q at 4 MHz
 *   HCLK, 2026-12-08, for register-to-memory ARGB8888 (23, 14) and RGB565 (23, 21),
 *   memory-to-memory (13, 27), PFC ARGB8888 to ARGB8888 (13, 27) and blend ARGB8888 over RGB565 to
 *   RGB565 (13, 55), each at 16 x 1, 16 x 8, 64 x 4 and 128 x 1 pixels, the 32 polled `TCIF` times
 *   within 3 cycles of the model. The PFC ARGB8888 to RGB565 (19, 40.5) and the blend of ARGB8888
 *   over ARGB8888 (13, 41) are fits of the measured 18.5 and 40.55 and 12.3 and 41.1, inferred. `a`
 *   and `P_w` are the model's fit of the byte staircase, see the abort rule for its residual.
 * - Formats and modes the timing measurement did not run follow the laws of the shapes, inferred: a
 *   bus-bound burst takes 1.75 cycles per 32-bit word read or written, one cycle less per burst,
 *   the words read per burst following the bytes per pixel of each fetched layer against the
 *   output, `a` is the words read before the first burst, a copy first writes at 1.5 cycles, `L` is
 *   13 and 19 for a PFC to an output narrower than its input. A fill takes `7 + 224 / b` cycles per
 *   burst for `b` bits per pixel with `L` 23, the first burst at `(32 - b) * 9.5 / 16` cycles. The
 *   modes 4 and 5 read one layer. RM0456 chapter 19 gives no cycle count.
 * - While `AMTCR.EN` is 1 each 32-bit word of a burst, read or written, takes `DT` more cycles, and
 *   the first burst waits for the words it reads at that rate. The value at START holds for the
 *   transfer, a `DT` written while it runs changes nothing, inferred.
 * - A CLUT loading ends `start_latency` plus the words of its table times `cycles_per_word + dead
 *   time`, plus `line_overhead`, HCLK cycles after START, a 24-bit entry counting 3 bytes,
 *   inferred.
 * - An HCLK change after START keeps the quarter cycles elapsed, rounded to the nearest, and runs
 *   the rest at the new rate, inferred. An HCLK of 0 Hz holds the transfer until the clock returns,
 *   inferred. A START with the HCLK stopped logs one warning, starts held and raises model_error
 *   under strict_peripherals.
 * - A line is read and written with its last burst, so a read of the destination between two line
 *   writes sees the earlier lines only. A source that overlaps the output sees the lines written
 *   before it, inferred.
 *
 * @group u5 rule "Conversion and rounding"
 * - A fetched layer applies `RBS`, then `AI` on its alpha and on `ALPHA`, then `AM`, in that
 *   order, inferred. `AI` also inverts the opaque alpha of a format with no alpha channel,
 *   measured on an STM32U575, and of a 24-bit CLUT entry, inferred.
 * - `AM` 2 takes the product `alpha * ALPHA / 255` rounded down, measured on an STM32U575. `AM` 3
 *   of a fetched layer, or of the fixed layer of mode 4 and 5, sets `CEIF` at START, inferred.
 * - The blend of RM0456 19.3.13 rounds the division of the alpha product and the division of each
 *   channel down, measured on an STM32U575. An output alpha of 0 gives the pixel 0x00FFFFFF,
 *   measured on an STM32U575 for a foreground of alpha 0 over a background of alpha 0, 16 of 16
 *   pixels with varied colors, and for mode 4 with `AI`, 2 of 16 pixels. RM0456 does not describe
 *   the division by an output alpha of 0.
 * - The alpha of A4 and AL44 widens by replication, measured on an STM32U575 into ARGB8888. An AL44
 *   pixel takes its color from the CLUT, its index is the `L` nibble and its alpha comes from the
 *   pixel, measured on an STM32U575. An AL88 pixel takes its color from the CLUT and its alpha from
 *   the pixel, measured on an STM32U575.
 * - A pixel index above `CS` reads the entry stored, measured on an STM32U575. A 24-bit CLUT entry
 *   is stored with alpha 0xFF, measured on an STM32U575 through an L8 pixel into ARGB8888.
 * - An RGB888 pixel and a 24-bit CLUT entry need byte alignment, inferred.
 *
 * @group u5 rule "Abort, suspend and watermark"
 * - ABORT and SUSP write the bursts that began: 32 bytes each, the burst in flight included, whole
 *   bursts across the lines and a partial last burst of a line with its remaining bytes, written
 *   byte-wise with no pixel rounding, `bursts(d)` = 0 for `d` below `a` and 1 + floor((`d` - `a`) /
 *   `P_w`) after, capped at `N`. The 32 byte bursts and the byte-wise count are measured on an
 *   STM32U575 at 4 MHz. The values of `a` and `P_w` are the model's, a fit of the measured
 *   staircase, inferred. Against the 1818 points of the timing measurement the model's burst count
 *   differs from the median of the board in 213, by at most this many cycles of delay:
 *   register-to-memory ARGB8888 19 (58 of 225 points) and RGB565 0 (0 of 216), memory-to-memory
 *   ARGB8888 24 (37 of 229) and RGB565 10 (17 of 214), PFC ARGB8888 to ARGB8888 22 (41 of 229) and
 *   to RGB565 16 (17 of 232), blend over ARGB8888 20 (33 of 241) and over RGB565 15 (10 of 232).
 *   SUSP then ABORT leaves the bytes of an ABORT at the same cycle, a SUSP then a resume completes
 *   the transfer with `TCIF`, measured on a PFC ARGB8888 line, inferred for the other modes.
 * - A written ABORT clears START and ABORT with no `TCIF`, measured on an STM32U575. It clears SUSP
 *   too and wins over SUSP in one write, inferred. A written SUSP reads back START and SUSP set,
 *   measured on an STM32U575, and freezes the elapsed cycles, the transfer ends later by the time
 *   suspended and the rest of the stopped line is written with its last burst, inferred. A line
 *   stopped by SUSP reads the rest of its sources when it resumes, so an overlapping output sees
 *   the stopped prefix, inferred.
 * - ABORT or SUSP written while no START is set stay set. A START that passes the check aborts at
 *   once with ABORT set and starts suspended with SUSP set, inferred.
 * - A stopped prefix that reaches a refused address ends the transfer with `TEIF`, START and SUSP
 *   cleared, inferred.
 * - `TWIF` sets with the line `LW` counted from 1, never for an `LW` of 0 or above `NL`, and with
 *   the last line for `LW` = `NL`, measured on an STM32U575 with `NL` 4 and `LW` 0 to 5. It rises
 *   `L + P * N_k + o` cycles after START for the line `k` below `NL` with `N_k` the bursts up to
 *   that line and `o` 8 (register-to-memory ARGB8888), 0 (RGB565 fill and copy), 27 (PFC ARGB8888
 *   to ARGB8888, blends) or 24 (PFC ARGB8888 to RGB565), and with `TCIF` for `LW` = `NL`, measured
 *   on an STM32U575 at 4 MHz, polled in steps of 8 cycles. The PFC to RGB565 offset is 9 for `LW`
 *   1, the model keeps 24, inferred. A refused burst of a later line can end the transfer before
 *   the `TWIF` of an earlier line, inferred.
 *
 * @group u5 rule "CLUT"
 * - `FGCLUT` and `BGCLUT` are 256-word memories at 0x400 and 0x800. A 32-bit access reaches a word.
 *   A byte or half-word write is dropped and a read returns the stored lanes, each logs one
 *   warning and raises model_error under strict_peripherals, inferred.
 * - The CLUT words keep their values over an RCC reset of `DMA2DRST`, measured on an STM32U575 in
 *   20 of 20 repeats for both banks. A system reset of every kind keeps them, inferred, the board
 *   record names no kind. A power-on and a brown-out reset clear them to 0, a stand-in for the
 *   undefined SRAM content of the chip, inferred.
 * - A START in `xxPFCCR` that passes the check loads `CS + 1` entries from `xxCMAR`, 4 bytes each
 *   for `CCM` 0 and 3 bytes each, blue first, for `CCM` 1. It sets `CTCIF` and clears START at the
 *   end. A refused table access sets `TEIF` and no `CTCIF`, and the entries wholly before the
 *   refused access stay stored, inferred. A table that leaves the 32-bit space sets `TEIF` and
 *   stores no entry, inferred.
 * - ABORT and SUSP act on a loading as on a transfer: the entries the elapsed cycles cover are
 *   stored, an abort sets no `CTCIF`. An ABORT stored while idle aborts a CLUT START at once and a
 *   SUSP stored while idle starts it suspended, inferred.
 * - RM0456 19.3.13 makes the CLUT inaccessible to the CPU while a transfer that uses it runs and
 *   19.3.16 lists a CLUT access during a loading or a transfer as the `CAEIF` case. An access of
 *   the CPU to a CLUT window sets `CAEIF` while `CR.START` is 1 or START of that bank is 1. That a
 *   transfer of any color format closes both banks, that an access of a DMA master counts as well
 *   and that a debugger access is served and sets no flag are inferred.
 * - A CLUT read during a conflict returns 0 and a write is dropped, the other bank stays
 *   accessible during a loading, inferred.
 *
 * @group u5 rule "Configuration check and busy START"
 * - A START that fails the check of RM0456 19.3.13 sets `CEIF`, clears START and leaves memory
 *   untouched. The check reads the foreground registers in modes 0, 1, 2 and 5 and the background
 *   registers in modes 2 and 4, which is inferred from the conflicting lists of the manual.
 * - A START of a data transfer while a loading runs, or of a loading while another loading or a
 *   data transfer runs, clears START and sets no flag, inferred. A data START that fails the check
 *   or is refused as busy also clears ABORT and SUSP, which releases a suspended loading, inferred.
 * - While `CR.START` is 1 the mode, address, offset, color and size registers, `OPFCCR`, `OCOLR`,
 *   `LWR` and the `ALPHA`, `RBS`, `AI`, `AM` and `CM` of both layers ignore writes. That `RBS` and
 *   `AI` lock with `CR.START`, that a loading of either bank locks `OCOLR` and both `xxCMAR`, and
 *   that `CS` and `CCM` lock per bank, are inferred.
 * - The block calls carry the DMA master attributes: Secure and privileged as `DMA2DSEC` and
 *   `DMA2DPRIV` say under TrustZone, Non-secure and privileged without it, inferred. A firewall
 *   verdict that reads zero and drops writes is no error. An unmapped, closed or write-refused
 *   target, or a line that leaves the 32-bit space, ends the transfer with `TEIF` and START
 *   cleared, and the bytes of the line before the refused access stay written, none of an
 *   unreadable source line, inferred.
 *
 * @group u5 deviation "Differs from the silicon"
 * - The virtual time advances by the instruction count only, so a running transfer never stalls
 *   the CPU. RM0456 gives no wait-state rule for such an access and silicon is not measured,
 *   inferred.
 * - The abort cells of the first ABORT measurement (a PFC ARGB8888 to ARGB8888 line of 128 pixels
 *   aborted at 20 to 300 cycles) wrote 32 bytes at 20 cycles and 448 at 300, 14 bursts at about 20
 *   cycles each, where the burst fit of the timing measurement for that shape gives 11 bursts at
 *   300 cycles, 27.5 cycles per burst. The model follows the timing measurement, the two disagree,
 *   inferred.
 * - The first three bursts of a register-to-memory ARGB8888 fill reach memory 6 cycles apart from
 *   cycle 6 on the chip, measured on an STM32U575. The model writes them at 0, 13 and 26 cycles.
 * - `PWR_CR2.DMA2DRAMPDS` set to 1 loses the DMA2D SRAM content in Stop modes, RM0456 10.10.2. The
 *   CLUT keeps its content across Stop whatever the bit says, inferred.
 *
 * @group u5 note "Outside the block"
 * - The STM32U575 and STM32U585 DMA2D has no trigger output. `dma2d_tc`, `dma2d_ctc` and
 *   `dma2d_tw` of RM0456 Table 157 reach the GPDMA triggers of the STM32U59x and STM32U5Ax only.
 * - ES0499 2.2.26, a hang entering a low-power mode while the DMA2D reads flash, 2.5.3, byte
 *   accesses to a synchronous PSRAM behind the FMC write FIFO, and 2.6.5 and 2.6.7, 8-bit and
 *   16-bit read corruption of the OCTOSPI memory, concern other blocks and the bus.
 */
class dma2d_model final : public dispatch_model<dma2d_model, dma2d_state>,
                          public bus_reset_listener,
                          public clock_listener
{
public:
  dma2d_model(model_context& ctx, peripheral_desc const& desc, dma2d_variant const& variant);

  [[nodiscard]] auto served_ranges() const
      -> std::vector<std::pair<std::uint32_t, std::uint32_t>> override;
  void reset(register_file& regs, reset_kind kind) override;
  void on_bus_reset() override;
  void on_clock_change() override;
  void on_poked(std::uint32_t offset) override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  auto on_read(register_file& regs, std::uint32_t offset, std::uint8_t size, access_ctx ctx)
      -> std::expected<std::uint32_t, bus_error> override;
  auto on_write(
      register_file& regs,
      std::uint32_t  offset,
      std::uint8_t   size,
      std::uint32_t  old,
      std::uint32_t  value,
      access_ctx     ctx) -> std::expected<void, bus_error> override;

  auto guard(std::uint32_t word, access_ctx const& ctx, bool write) const -> bus_guard;

  void control_written(std::uint32_t old, std::uint32_t now);
  void flags_cleared(std::uint32_t old, std::uint32_t now);
  void foreground_clut_written(std::uint32_t old, std::uint32_t now)
  {
    clut_control_written(0, old, now);
  }
  void background_clut_written(std::uint32_t old, std::uint32_t now)
  {
    clut_control_written(1, old, now);
  }

private:
  void               clut_control_written(unsigned bank, std::uint32_t old, std::uint32_t now);
  void               data_start(std::uint32_t old);
  void               begin_transfer(std::uint32_t old, transfer_config const& transfer);
  void               begin_load(unsigned bank, std::uint32_t old);
  void               complete_load(unsigned bank);
  void               end_load(unsigned bank, field_ref flag);
  void               end_active(field_ref flag);
  void               clear_load(unsigned bank);
  void               arm();
  void               withdraw();
  void               advance();
  void               retime();
  void               drop_transfer();
  void               stop_transfer();
  void               end_transfer(field_ref flag);
  void               abort_transfer();
  void               suspend_changed(bool suspended);
  [[nodiscard]] auto position() const -> std::uint64_t;
  [[nodiscard]] auto effective_rate() const -> std::uint32_t;
  [[nodiscard]] auto dead_time() const -> std::uint32_t;
  [[nodiscard]] auto next_item() const -> item;
  [[nodiscard]] auto bursts_at(std::uint64_t quarters) const -> std::uint32_t;
  [[nodiscard]] auto commit_line(transfer_config const& transfer) -> bool;
  [[nodiscard]] auto write_stopped() -> bool;
  [[nodiscard]] auto loading() const -> std::optional<unsigned>;
  [[nodiscard]] auto read_clut(unsigned bank) const -> clut_config;
  [[nodiscard]] auto stopped_entries(clut_config const& clut) const -> std::uint32_t;
  [[nodiscard]] auto load_stopped(unsigned bank) -> bool;
  [[nodiscard]] auto load_entries(unsigned bank, std::uint32_t from, std::uint32_t to) -> bool;
  [[nodiscard]] auto clut_conflict(unsigned bank, access_ctx const& access) -> bool;
  [[nodiscard]] auto
      move_span(transfer_config const& transfer, std::uint32_t from, std::uint32_t to) -> bool;
  [[nodiscard]] auto source_pixels(
      transfer_config const&    transfer,
      unsigned                  bank,
      std::uint32_t             first,
      std::span<std::uint32_t>  pixels,
      popcorn::bus_attrs const& attrs) -> bool;
  [[nodiscard]] auto convert_span(
      transfer_config const&    transfer,
      popcorn::bus_attrs const& attrs,
      std::uint32_t             first,
      std::uint32_t             last) -> bool;
  [[nodiscard]] auto master_attrs() const -> popcorn::bus_attrs;
  void               clear_start();
  void               refuse_clut_start(unsigned bank);
  void               unsupported_start(
      bool&            logged,
      std::string_view reg,
      std::uint32_t    offset,
      std::uint32_t    old,
      std::string      what);
  void               set_flag(field_ref flag);
  void               update_interrupt();
  void               restore_reset_values(bool keep_clut);
  void               store_clut(std::uint32_t index, std::uint32_t value);
  [[nodiscard]] auto clut_read(std::uint32_t offset, std::uint8_t size, access_ctx access)
      -> std::expected<std::uint32_t, bus_error>;
  [[nodiscard]] auto
      clut_write(std::uint32_t offset, std::uint8_t size, std::uint32_t value, access_ctx access)
          -> std::expected<void, bus_error>;
  [[nodiscard]] auto clut_busy() const -> bool;
  [[nodiscard]] auto read_transfer() const -> transfer_config;
  [[nodiscard]] auto read_layer(layer_regs const& layer) const -> layer_config;

  dma2d_variant                 variant_;
  register_file&                regs_;
  core::clock_domain            hclk_;
  std::optional<std::size_t>    unit_;
  std::vector<std::byte>        line_buffer_;
  std::vector<std::byte>        source_buffer_;
  std::vector<std::uint32_t>    foreground_pixels_;
  std::vector<std::uint32_t>    background_pixels_;
  std::vector<std::uint32_t>    blended_pixels_;
  irq_line&                     line_;
  std::vector<cross_ref>        clears_;
  std::vector<lock_row>         locks_;
  std::array<layer_regs, 2>     layers_{};
  std::array<interrupt_pair, 6> pairs_{};
  reg_ref                       control_;
  reg_ref                       clear_;
  reg_ref                       output_memory_;
  reg_ref                       output_offset_;
  reg_ref                       output_color_;
  std::array<reg_ref, 2>        clut_window_{};
  field_ref                     mode_;
  field_ref                     byte_offsets_;
  field_ref                     start_;
  field_ref                     abort_;
  field_ref                     suspend_;
  field_ref                     pixels_;
  field_ref                     line_count_;
  field_ref                     output_format_;
  field_ref                     swap_bytes_;
  field_ref                     output_rbs_;
  field_ref                     output_ai_;
  field_ref                     config_error_;
  field_ref                     complete_flag_;
  field_ref                     error_flag_;
  field_ref                     access_error_flag_;
  field_ref                     clut_complete_flag_;
  field_ref                     watermark_flag_;
  field_ref                     watermark_line_;
  field_ref                     dead_time_enable_;
  field_ref                     dead_time_cycles_;
  bool                          transfer_logged_{};
  bool                          stopped_logged_{};
  bool                          narrow_logged_{};
};

constexpr std::array<write_entry<dma2d_model>, 22> dma2d_writes{
    {
     {"CR", &dma2d_model::control_written},
     {"ISR", nullptr},
     {"IFCR", &dma2d_model::flags_cleared},
     {"FGMAR", nullptr},
     {"FGOR", nullptr},
     {"BGMAR", nullptr},
     {"BGOR", nullptr},
     {"FGPFCCR", &dma2d_model::foreground_clut_written},
     {"FGCOLR", nullptr},
     {"BGPFCCR", &dma2d_model::background_clut_written},
     {"BGCOLR", nullptr},
     {"FGCMAR", nullptr},
     {"BGCMAR", nullptr},
     {"OPFCCR", nullptr},
     {"OCOLR_RGB888", nullptr},
     {"OMAR", nullptr},
     {"OOR", nullptr},
     {"NLR", nullptr},
     {"LWR", nullptr},
     {"AMTCR", nullptr},
     {"FGCLUT", nullptr},
     {"BGCLUT", nullptr},
     }
};

dma2d_model::dma2d_model(
    model_context&         ctx,
    peripheral_desc const& desc,
    dma2d_variant const&   variant)
    : dispatch_model{ctx, desc, "DMA2D", dma2d_writes}, variant_{variant}, regs_{ctx.regs},
      hclk_{ctx.clock.domain("hclk")}, unit_{unit_named(ctx.part, desc.name)},
      line_{irq("DMA2D_IRQn")}, clears_{crosses_from("IFCR")}, control_{reg("CR")},
      clear_{reg("IFCR")}, output_memory_{reg("OMAR")}, output_offset_{reg("OOR")},
      output_color_{reg("OCOLR_RGB888")}, mode_{field("CR", "MODE")},
      byte_offsets_{field("CR", "LOM")}, start_{field("CR", "START")}, abort_{field("CR", "ABORT")},
      suspend_{field("CR", "SUSP")}, pixels_{field("NLR", "PL")}, line_count_{field("NLR", "NL")},
      output_format_{field("OPFCCR", "CM")}, swap_bytes_{field("OPFCCR", "SB")},
      output_rbs_{field("OPFCCR", "RBS")}, output_ai_{field("OPFCCR", "AI")},
      config_error_{field("ISR", "CEIF")}, complete_flag_{field("ISR", "TCIF")},
      error_flag_{field("ISR", "TEIF")}, access_error_flag_{field("ISR", "CAEIF")},
      clut_complete_flag_{field("ISR", "CTCIF")}, watermark_flag_{field("ISR", "TWIF")},
      watermark_line_{field("LWR", "LW")}, dead_time_enable_{field("AMTCR", "EN")},
      dead_time_cycles_{field("AMTCR", "DT")}
{
  if(clears_.size() != flag_names.size())
  {
    throw config_error(
        ctx.part.part, 0, std::format("peripherals.{}.cross_rules.IFCR", desc.name),
        std::format("{} cross rules from IFCR to ISR, one per flag", flag_names.size()));
  }
  for(auto bank = 0u; bank < clut_banks; ++bank)
  {
    auto const prefix = std::string_view{bank == 0 ? "FG" : "BG"};
    auto const name   = [&](std::string_view tail) { return std::format("{}{}", prefix, tail); };
    layers_[bank]     = {
        .memory      = reg(name("MAR")),
        .offset      = reg(name("OR")),
        .pfc         = reg(name("PFCCR")),
        .color       = reg(name("COLR")),
        .clut_memory = reg(name("CMAR")),
        .format      = field(name("PFCCR"), "CM"),
        .alpha_mode  = field(name("PFCCR"), "AM"),
        .alpha       = field(name("PFCCR"), "ALPHA"),
        .rbs         = field(name("PFCCR"), "RBS"),
        .ai          = field(name("PFCCR"), "AI"),
        .clut_format = field(name("PFCCR"), "CCM"),
        .clut_size   = field(name("PFCCR"), "CS"),
        .clut_start  = field(name("PFCCR"), "START")};
    clut_window_[bank] = reg(name("CLUT"));
    auto const pfc     = name("PFCCR");
    auto const bits    = [&](std::initializer_list<std::string_view> fields) {
      std::uint32_t mask = 0;
      for(auto const field_name : fields)
      {
        mask |= field(pfc, field_name).mask();
      }
      return mask;
    };
    locks_.push_back(
        {.word     = layers_[bank].memory.offset,
         .transfer = ~std::uint32_t{},
         .clut     = 0,
         .bank     = bank});
    locks_.push_back(
        {.word     = layers_[bank].offset.offset,
         .transfer = ~std::uint32_t{},
         .clut     = 0,
         .bank     = bank});
    locks_.push_back(
        {.word = reg(name("COLR")).offset, .transfer = ~std::uint32_t{}, .clut = 0, .bank = bank});
    locks_.push_back(
        {.word     = layers_[bank].pfc.offset,
         .transfer = bits({"ALPHA", "RBS", "AI", "AM", "CM"}),
         .clut     = bits({"CS", "CCM"}),
         .bank     = bank});
    locks_.push_back(
        {.word     = layers_[bank].clut_memory.offset,
         .transfer = ~std::uint32_t{},
         .clut     = ~std::uint32_t{},
         .bank     = any_bank});
  }
  locks_.push_back(
      {.word     = control_.offset,
       .transfer = mode_.mask() | byte_offsets_.mask(),
       .clut     = 0,
       .bank     = 0});
  for(auto const name : {"OPFCCR", "OMAR", "OOR", "NLR", "LWR"})
  {
    locks_.push_back(
        {.word = reg(name).offset, .transfer = ~std::uint32_t{}, .clut = 0, .bank = 0});
  }
  locks_.push_back(
      {.word     = reg("OCOLR_RGB888").offset,
       .transfer = ~std::uint32_t{},
       .clut     = ~std::uint32_t{},
       .bank     = any_bank});
  for(auto at = 0uz; at < pairs_.size(); ++at)
  {
    pairs_[at] = {.flag = field("ISR", flag_names[at]), .enable = field("CR", enable_names[at])};
  }
}

auto dma2d_model::served_ranges() const -> std::vector<std::pair<std::uint32_t, std::uint32_t>>
{
  return {
      {clut_first,                   clut_first + clut_bank_bytes},
      {clut_first + clut_bank_bytes, clut_end                    }
  };
}

auto dma2d_model::guard(std::uint32_t word, access_ctx const&, bool write) const -> bus_guard
{
  if(not write)
  {
    return {};
  }
  auto const transfer = get(regs_, start_) != 0;
  for(auto const& row : locks_)
  {
    if(row.word != word)
    {
      continue;
    }
    auto       locked = transfer ? row.transfer : std::uint32_t{};
    auto const loading =
        row.bank == any_bank ? clut_busy() : get(regs_, layers_[row.bank].clut_start) != 0;
    if(loading)
    {
      locked |= row.clut;
    }
    return {.raz = 0, .wi = locked};
  }
  return {};
}

auto dma2d_model::on_read(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    access_ctx     access) -> std::expected<std::uint32_t, bus_error>
{
  if(offset >= clut_first and offset < clut_end)
  {
    return clut_read(offset, size, access);
  }
  return dispatch_model::on_read(regs, offset, size, access);
}

auto dma2d_model::on_write(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    std::uint32_t  old,
    std::uint32_t  value,
    access_ctx     access) -> std::expected<void, bus_error>
{
  if(offset >= clut_first and offset < clut_end)
  {
    return clut_write(offset, size, value, access);
  }
  return dispatch_model::on_write(regs, offset, size, old, value, access);
}

auto dma2d_model::clut_read(std::uint32_t offset, std::uint8_t size, access_ctx access)
    -> std::expected<std::uint32_t, bus_error>
{
  if(size != 4 and access.by != initiator::debugger)
  {
    warn_once_or_refuse(
        narrow_logged_, clut_name(offset), offset,
        std::format(
            "{}-bit read of the CLUT at offset {:#x}, only 32-bit accesses are allowed, {}",
            8 * size, offset, variant_.access_rule));
  }
  if(clut_conflict((offset - clut_first) / clut_bank_bytes, access))
  {
    return 0;
  }
  return read_lanes(state_.clut[(offset - clut_first) / 4], offset, size);
}

auto dma2d_model::clut_write(
    std::uint32_t offset,
    std::uint8_t  size,
    std::uint32_t value,
    access_ctx    access) -> std::expected<void, bus_error>
{
  auto const index  = (offset - clut_first) / 4;
  auto const narrow = size != 4 and access.by != initiator::debugger;
  if(narrow)
  {
    warn_once_or_refuse(
        narrow_logged_, clut_name(offset), offset,
        std::format(
            "{}-bit write to the CLUT at offset {:#x} ignored, only 32-bit accesses are allowed, "
            "{}",
            8 * size, offset, variant_.access_rule));
  }
  if(not clut_conflict(index / clut_bank_words, access) and not narrow)
  {
    store_clut(index, size == 4 ? value : merge_write(state_.clut[index], offset, size, value));
  }
  return {};
}

auto dma2d_model::clut_conflict(unsigned bank, access_ctx const& access) -> bool
{
  if(access.by == initiator::debugger
     or (get(regs_, start_) == 0 and get(regs_, layers_[bank].clut_start) == 0))
  {
    return false;
  }
  set_flag(access_error_flag_);
  return true;
}

void dma2d_model::store_clut(std::uint32_t index, std::uint32_t value)
{
  state_.clut[index] = value;
  if(index % clut_bank_words == 0)
  {
    regs_.poke(clut_window_[index / clut_bank_words].offset, value);
  }
}

void dma2d_model::on_poked(std::uint32_t offset)
{
  for(auto bank = 0u; bank < clut_banks; ++bank)
  {
    if(offset == clut_window_[bank].offset)
    {
      state_.clut[bank * clut_bank_words] = regs_.peek(offset);
    }
  }
  if(offset == control_.offset)
  {
    retime();
  }
  update_interrupt();
}

auto dma2d_model::clut_busy() const -> bool
{
  return std::ranges::any_of(
      layers_, [&](layer_regs const& layer) { return get(regs_, layer.clut_start) != 0; });
}

auto dma2d_model::read_layer(layer_regs const& layer) const -> layer_config
{
  return {
      .format      = get(regs_, layer.format),
      .alpha_mode  = get(regs_, layer.alpha_mode),
      .alpha       = get(regs_, layer.alpha),
      .address     = regs_.peek(layer.memory.offset),
      .offset      = regs_.peek(layer.offset.offset) & 0xFFFFu,
      .color       = regs_.peek(layer.color.offset) & 0xFFFFFFu,
      .rbs         = get(regs_, layer.rbs) != 0,
      .ai          = get(regs_, layer.ai) != 0,
      .clut_rgb888 = get(regs_, layer.clut_format) != 0};
}

auto dma2d_model::read_transfer() const -> transfer_config
{
  auto const mode = get(regs_, mode_);
  return {
      .mode           = mode,
      .byte_offsets   = get(regs_, byte_offsets_) != 0,
      .pixels         = get(regs_, pixels_),
      .lines          = get(regs_, line_count_),
      .fg             = read_layer(layers_[0]),
      .bg             = read_layer(layers_[1]),
      .output_format  = get(regs_, output_format_),
      .output_address = regs_.peek(output_memory_.offset),
      .output_offset  = regs_.peek(output_offset_.offset) & 0xFFFFu,
      .output_color   = regs_.peek(output_color_.offset),
      .output_rbs     = get(regs_, output_rbs_) != 0 and mode != register_fill,
      .output_ai      = get(regs_, output_ai_) != 0 and mode != register_fill,
      .swap_bytes     = get(regs_, swap_bytes_) != 0 and mode != memory_to_memory};
}

void dma2d_model::set_flag(field_ref flag)
{
  update(regs_, flag, 1);
  update_interrupt();
}

void dma2d_model::update_interrupt()
{
  auto active = false;
  for(auto const& pair : pairs_)
  {
    active = active or (get(regs_, pair.flag) != 0 and get(regs_, pair.enable) != 0);
  }
  if(active)
  {
    line_.raise();
  }
  else
  {
    line_.lower();
  }
}

void dma2d_model::control_written(std::uint32_t old, std::uint32_t now)
{
  auto word = now;
  for(auto const bit : {start_, abort_})
  {
    word = bit.with(word, bit.of(old) | bit.of(now));
  }
  regs_.poke(control_.offset, word);
  if(start_.of(old) == 0 and start_.of(now) != 0)
  {
    data_start(old);
  }
  else if(start_.of(old) != 0 or loading())
  {
    if(abort_.of(word) != 0)
    {
      abort_transfer();
    }
    else if(suspend_.of(now) != suspend_.of(old))
    {
      suspend_changed(suspend_.of(now) != 0);
    }
  }
  update_interrupt();
}

void dma2d_model::data_start(std::uint32_t old)
{
  if(clut_busy())
  {
    clear_start();
    return;
  }
  auto const transfer = read_transfer();
  if(not transfer_valid(transfer))
  {
    set_flag(config_error_);
    clear_start();
    return;
  }
  if(get(regs_, abort_) != 0)
  {
    clear_start();
    return;
  }
  if(odd_nibble_offset(transfer))
  {
    unsupported_start(
        transfer_logged_, "CR", control_.offset, old,
        std::format(
            "DMA2D 4-bit memory-to-memory transfer with an odd OOR in pixels unsupported, START "
            "stays set and no pixel moves, {}",
            variant_.transfer_rule));
    return;
  }
  begin_transfer(old, transfer);
}

void dma2d_model::begin_transfer(std::uint32_t old, transfer_config const& transfer)
{
  stop_transfer();
  if(ctx_.clock.hz(hclk_) == 0)
  {
    unsupported_start(
        stopped_logged_, "CR", control_.offset, old,
        std::format("HCLK is stopped, the transfer waits, {}", variant_.transfer_rule));
  }
  auto const plan         = burst_plan_of(transfer, variant_.burst, dead_time());
  state_.running          = true;
  state_.anchor_ps        = ctx_.clock.time().ps;
  state_.anchor_quarters  = 0;
  state_.line             = 0;
  state_.twif_line        = 0;
  state_.written          = 0;
  state_.plan_latency     = plan.latency;
  state_.plan_period      = plan.period;
  state_.plan_interval    = plan.interval;
  state_.plan_first       = plan.first;
  state_.plan_twif        = plan.twif;
  state_.plan_line_bursts = plan.line_bursts;
  state_.plan_bursts      = plan.line_bursts * transfer.lines;
  state_.rate_hz          = effective_rate();
  arm();
}

void dma2d_model::begin_load(unsigned bank, std::uint32_t old)
{
  auto const& layer = layers_[bank];
  stop_transfer();
  if(ctx_.clock.hz(hclk_) == 0)
  {
    unsupported_start(
        stopped_logged_, bank == 0 ? "FGPFCCR" : "BGPFCCR", layer.pfc.offset, old,
        std::format("HCLK is stopped, the CLUT loading waits, {}", variant_.transfer_rule));
  }
  state_.running         = true;
  state_.anchor_ps       = ctx_.clock.time().ps;
  state_.anchor_quarters = 0;
  state_.line            = 0;
  state_.twif_line       = 0;
  state_.written         = 0;
  state_.load_len        = 4 * load_cycles(read_clut(bank), variant_, dead_time());
  state_.due             = 4 * variant_.start_latency + state_.load_len;
  state_.rate_hz         = effective_rate();
  arm();
}

auto dma2d_model::effective_rate() const -> std::uint32_t
{
  if(get(regs_, suspend_) != 0)
  {
    return 0;
  }
  return static_cast<std::uint32_t>(ctx_.clock.hz(hclk_));
}

auto dma2d_model::dead_time() const -> std::uint32_t
{
  return get(regs_, dead_time_enable_) != 0 ? get(regs_, dead_time_cycles_) : 0u;
}

auto dma2d_model::position() const -> std::uint64_t
{
  auto const now = ctx_.clock.time().ps;
  if(state_.rate_hz == 0 or now <= state_.anchor_ps)
  {
    return state_.anchor_quarters;
  }
  return state_.anchor_quarters + quarters_in(now - state_.anchor_ps, state_.rate_hz);
}

void dma2d_model::advance()
{
  state_.anchor_quarters = position();
  state_.anchor_ps       = ctx_.clock.time().ps;
}

void dma2d_model::arm()
{
  if(state_.rate_hz == 0)
  {
    return;
  }
  if(not loading())
  {
    state_.due = next_item().due;
  }
  auto const left = state_.due > state_.anchor_quarters ? state_.due - state_.anchor_quarters : 0;
  auto const due  = state_.anchor_ps + ps_of(left, state_.rate_hz);
  state_.queued = ctx_.events.schedule_at(vtime{due}, line_done, state_.generation, ctx_.clock) + 1;
}

void dma2d_model::withdraw()
{
  if(auto const seq = std::exchange(state_.queued, 0); seq != 0)
  {
    ctx_.events.cancel(seq - 1);
  }
  ++state_.generation;
}

void dma2d_model::retime()
{
  auto const rate = effective_rate();
  if(not state_.running or rate == state_.rate_hz)
  {
    return;
  }
  advance();
  withdraw();
  state_.rate_hz = rate;
  arm();
}

void dma2d_model::on_clock_change()
{
  retime();
}

void dma2d_model::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if(kind != line_done or not state_.running or payload != state_.generation)
  {
    return;
  }
  state_.queued = 0;
  if(auto const bank = loading())
  {
    complete_load(*bank);
    return;
  }
  if(get(regs_, start_) == 0)
  {
    stop_transfer();
    return;
  }
  auto const transfer = read_transfer();
  auto const now      = position();
  for(auto next = next_item(); next.due <= now; next = next_item())
  {
    switch(next.kind)
    {
      case item_kind::data:
        if(not commit_line(transfer))
        {
          end_transfer(error_flag_);
          return;
        }
        break;
      case item_kind::watermark:
        if(++state_.twif_line == get(regs_, watermark_line_))
        {
          set_flag(watermark_flag_);
        }
        break;
      case item_kind::finish:
        if(transfer.lines == get(regs_, watermark_line_))
        {
          set_flag(watermark_flag_);
        }
        end_transfer(complete_flag_);
        return;
    }
  }
  arm();
}

auto dma2d_model::next_item() const -> item
{
  auto const lines  = state_.plan_bursts / state_.plan_line_bursts;
  auto const finish = state_.plan_latency + state_.plan_period * state_.plan_bursts;
  item       best{item_kind::finish, finish};
  if(state_.twif_line + 1 < lines)
  {
    auto const bursts = std::uint64_t{state_.twif_line + 1} * state_.plan_line_bursts;
    auto const due    = state_.plan_latency + state_.plan_period * bursts + state_.plan_twif;
    best              = {item_kind::watermark, std::min(due, finish)};
  }
  if(state_.line < lines)
  {
    auto const bursts = std::uint64_t{state_.line + 1} * state_.plan_line_bursts;
    auto const due    = std::min(state_.plan_first + (bursts - 1) * state_.plan_interval, finish);
    if(due <= best.due)
    {
      best = {item_kind::data, due};
    }
  }
  return best;
}

auto dma2d_model::commit_line(transfer_config const& transfer) -> bool
{
  auto const whole = static_cast<std::uint32_t>(bytes_of(transfer.pixels, output_bits(transfer)));
  if(not move_span(transfer, state_.written, whole))
  {
    return false;
  }
  state_.written = 0;
  ++state_.line;
  return true;
}

auto dma2d_model::master_attrs() const -> popcorn::bus_attrs
{
  if(not ctx_.trustzone or not unit_)
  {
    return {.by = initiator::dma, .secure = false, .privileged = true};
  }
  return {
      .by         = initiator::dma,
      .secure     = unit_secure(ctx_.peers, ctx_.part, *unit_),
      .privileged = unit_privileged(ctx_.peers, ctx_.part, *unit_)};
}

auto dma2d_model::move_span(transfer_config const& transfer, std::uint32_t from, std::uint32_t to)
    -> bool
{
  if(from >= to)
  {
    return true;
  }
  auto const bits        = output_bits(transfer);
  auto const bytes       = bytes_of(transfer.pixels, bits);
  auto const destination = line_start(
      transfer.output_address, bytes,
      offset_bytes(transfer.output_offset, transfer.byte_offsets, bits), state_.line);
  if(not destination)
  {
    return false;
  }
  auto const attrs = master_attrs();
  if(transfer.mode == memory_to_memory)
  {
    auto const source = line_start(
        transfer.fg.address, bytes, offset_bytes(transfer.fg.offset, transfer.byte_offsets, bits),
        state_.line);
    line_buffer_.resize(to - from);
    if(not source or not ctx_.services.read_block(*source + from, line_buffer_, attrs))
    {
      return false;
    }
    return ctx_.services.write_block(*destination + from, line_buffer_, attrs).has_value();
  }
  auto const pixel_bytes = bits / 8;
  auto       first       = from / pixel_bytes;
  auto       last        = (to + pixel_bytes - 1) / pixel_bytes;
  if(transfer.swap_bytes)
  {
    first -= first * pixel_bytes % 2;
    last += (last - first) * pixel_bytes % 2;
  }
  line_buffer_.resize((last - first) * pixel_bytes);
  if(transfer.mode == register_fill)
  {
    pix::fill_line(output_sink(transfer), transfer.output_color, line_buffer_);
  }
  else if(not convert_span(transfer, attrs, first, last))
  {
    return false;
  }
  return ctx_.services
      .write_block(
          *destination + from,
          std::span<std::byte const>{line_buffer_}.subspan(from - first * pixel_bytes, to - from),
          attrs)
      .has_value();
}

auto dma2d_model::source_pixels(
    transfer_config const&    transfer,
    unsigned                  bank,
    std::uint32_t             first,
    std::span<std::uint32_t>  pixels,
    popcorn::bus_attrs const& attrs) -> bool
{
  auto const& config = bank == 0 ? transfer.fg : transfer.bg;
  auto const  bits   = layer_bits(config);
  auto const  line   = line_start(
      config.address, bytes_of(transfer.pixels, bits),
      offset_bytes(config.offset, transfer.byte_offsets, bits), state_.line);
  if(not line)
  {
    return false;
  }
  auto const begin = std::uint64_t{first} * bits / 8;
  auto const end   = (std::uint64_t{first + pixels.size()} * bits + 7) / 8;
  source_buffer_.resize(end - begin);
  if(not ctx_.services.read_block(static_cast<std::uint32_t>(*line + begin), source_buffer_, attrs))
  {
    return false;
  }
  pix::decode_line(
      input_layer(config, std::span{state_.clut}.subspan(bank * clut_bank_words).first<256>()),
      source_buffer_, first, pixels);
  return true;
}

auto dma2d_model::convert_span(
    transfer_config const&    transfer,
    popcorn::bus_attrs const& attrs,
    std::uint32_t             first,
    std::uint32_t             last) -> bool
{
  auto const count = last - first;
  foreground_pixels_.resize(count);
  if(fetches_foreground(transfer.mode))
  {
    if(not source_pixels(transfer, 0, first, foreground_pixels_, attrs))
    {
      return false;
    }
  }
  else
  {
    std::ranges::fill(foreground_pixels_, fixed_pixel(transfer.fg));
  }
  auto const sink = output_sink(transfer);
  if(transfer.mode == with_pfc)
  {
    pix::encode_line(sink, foreground_pixels_, line_buffer_);
    return true;
  }
  background_pixels_.resize(count);
  if(fetches_background(transfer.mode))
  {
    if(not source_pixels(transfer, 1, first, background_pixels_, attrs))
    {
      return false;
    }
  }
  else
  {
    std::ranges::fill(background_pixels_, fixed_pixel(transfer.bg));
  }
  blended_pixels_.resize(count);
  pix::blend_line(foreground_pixels_, background_pixels_, blended_pixels_);
  pix::encode_line(sink, blended_pixels_, line_buffer_);
  return true;
}

auto dma2d_model::bursts_at(std::uint64_t quarters) const -> std::uint32_t
{
  if(quarters < state_.plan_first)
  {
    return 0;
  }
  auto const done = 1 + (quarters - state_.plan_first) / state_.plan_interval;
  return static_cast<std::uint32_t>(std::min<std::uint64_t>(done, state_.plan_bursts));
}

auto dma2d_model::write_stopped() -> bool
{
  auto const transfer = read_transfer();
  auto const bursts   = bursts_at(position());
  auto const whole = static_cast<std::uint32_t>(bytes_of(transfer.pixels, output_bits(transfer)));
  auto const complete = bursts / state_.plan_line_bursts;
  while(state_.line < complete)
  {
    if(not commit_line(transfer))
    {
      return false;
    }
  }
  auto const prefix = std::min<std::uint64_t>(
      whole, std::uint64_t{bursts % state_.plan_line_bursts} * variant_.burst.burst_bytes);
  if(prefix > state_.written)
  {
    if(not move_span(transfer, state_.written, static_cast<std::uint32_t>(prefix)))
    {
      return false;
    }
    state_.written = static_cast<std::uint32_t>(prefix);
  }
  return true;
}

auto dma2d_model::loading() const -> std::optional<unsigned>
{
  if(not state_.running or get(regs_, start_) != 0)
  {
    return std::nullopt;
  }
  for(auto bank = 0u; bank < clut_banks; ++bank)
  {
    if(get(regs_, layers_[bank].clut_start) != 0)
    {
      return bank;
    }
  }
  return std::nullopt;
}

auto dma2d_model::read_clut(unsigned bank) const -> clut_config
{
  auto const& layer = layers_[bank];
  return {
      .address = regs_.peek(layer.clut_memory.offset),
      .entries = get(regs_, layer.clut_size) + 1,
      .rgb888  = get(regs_, layer.clut_format) != 0};
}

auto dma2d_model::stopped_entries(clut_config const& clut) const -> std::uint32_t
{
  if(state_.load_len == 0)
  {
    return clut.entries;
  }
  auto const begin = state_.due - state_.load_len;
  auto const at    = position();
  auto const into  = at > begin ? std::min(at - begin, state_.load_len) : std::uint64_t{0};
  return static_cast<std::uint32_t>(into * clut.entries / state_.load_len);
}

auto dma2d_model::load_entries(unsigned bank, std::uint32_t from, std::uint32_t to) -> bool
{
  if(from >= to)
  {
    return true;
  }
  auto const clut  = read_clut(bank);
  auto const size  = clut.rgb888 ? 3u : 4u;
  auto const first = std::uint64_t{clut.address} + std::uint64_t{from} * size;
  auto const bytes = std::uint64_t{to - from} * size;
  if(first + bytes > address_space)
  {
    return false;
  }
  source_buffer_.resize(bytes);
  auto const read =
      ctx_.services.read_block(static_cast<std::uint32_t>(first), source_buffer_, master_attrs());
  auto const count =
      read ? to - from : static_cast<std::uint32_t>((read.error().at - first) / size);
  for(auto at = 0u; at < count; ++at)
  {
    auto const lane = [&](unsigned byte) {
      return std::to_integer<std::uint32_t>(source_buffer_[at * size + byte]);
    };
    auto const alpha = clut.rgb888 ? 0xFFu : lane(3);
    store_clut(
        bank * clut_bank_words + from + at,
        lane(0) | (lane(1) << 8) | (lane(2) << 16) | (alpha << 24));
  }
  return read.has_value();
}

auto dma2d_model::load_stopped(unsigned bank) -> bool
{
  auto const to = stopped_entries(read_clut(bank));
  if(not load_entries(bank, state_.written, to))
  {
    return false;
  }
  state_.written = std::max(state_.written, to);
  return true;
}

void dma2d_model::complete_load(unsigned bank)
{
  auto const done = load_entries(bank, state_.written, read_clut(bank).entries);
  end_load(bank, done ? clut_complete_flag_ : error_flag_);
}

void dma2d_model::end_load(unsigned bank, field_ref flag)
{
  stop_transfer();
  clear_load(bank);
  set_flag(flag);
}

void dma2d_model::end_active(field_ref flag)
{
  if(auto const bank = loading())
  {
    end_load(*bank, flag);
  }
  else
  {
    end_transfer(flag);
  }
}

void dma2d_model::clear_load(unsigned bank)
{
  for(auto const bit : {layers_[bank].clut_start, abort_, suspend_})
  {
    update(regs_, bit, 0);
  }
}

void dma2d_model::drop_transfer()
{
  ++state_.generation;
  state_.running          = false;
  state_.anchor_ps        = 0;
  state_.anchor_quarters  = 0;
  state_.due              = 0;
  state_.load_len         = 0;
  state_.queued           = 0;
  state_.plan_latency     = 0;
  state_.plan_period      = 0;
  state_.plan_interval    = 0;
  state_.plan_first       = 0;
  state_.plan_twif        = 0;
  state_.plan_line_bursts = 0;
  state_.plan_bursts      = 0;
  state_.written          = 0;
  state_.rate_hz          = 0;
  state_.line             = 0;
  state_.twif_line        = 0;
}

void dma2d_model::stop_transfer()
{
  withdraw();
  drop_transfer();
}

void dma2d_model::end_transfer(field_ref flag)
{
  stop_transfer();
  clear_start();
  set_flag(flag);
}

void dma2d_model::abort_transfer()
{
  auto const bank    = loading();
  auto const written = not state_.running or (bank ? load_stopped(*bank) : write_stopped());
  stop_transfer();
  if(bank)
  {
    clear_load(*bank);
  }
  else
  {
    clear_start();
  }
  if(not written)
  {
    set_flag(error_flag_);
  }
}

void dma2d_model::suspend_changed(bool suspended)
{
  if(not state_.running)
  {
    return;
  }
  auto const bank = loading();
  if(suspended and not(bank ? load_stopped(*bank) : write_stopped()))
  {
    end_active(error_flag_);
    return;
  }
  retime();
}

void dma2d_model::clear_start()
{
  for(auto const bit : {start_, abort_, suspend_})
  {
    update(regs_, bit, 0);
  }
  retime();
}

void dma2d_model::refuse_clut_start(unsigned bank)
{
  update(regs_, layers_[bank].clut_start, 0);
}

void dma2d_model::clut_control_written(unsigned bank, std::uint32_t old, std::uint32_t now)
{
  auto const& layer = layers_[bank];
  auto const  start = layer.clut_start;
  regs_.poke(layer.pfc.offset, start.with(now, start.of(old) | start.of(now)));
  if(start.of(old) == 0 and start.of(now) != 0)
  {
    auto const config = read_clut(bank);
    if(get(regs_, start_) != 0 or std::ranges::any_of(layers_, [&](layer_regs const& other) {
         return &other != &layer and get(regs_, other.clut_start) != 0;
       }))
    {
      refuse_clut_start(bank);
    }
    else if(not clut_valid(config))
    {
      set_flag(config_error_);
      refuse_clut_start(bank);
    }
    else if(get(regs_, abort_) != 0)
    {
      clear_load(bank);
    }
    else
    {
      begin_load(bank, old);
    }
  }
  update_interrupt();
}

void dma2d_model::unsupported_start(
    bool&            logged,
    std::string_view reg_name,
    std::uint32_t    offset,
    std::uint32_t    old,
    std::string      what)
{
  if(ctx_.strict_peripherals)
  {
    regs_.poke(offset, old);
  }
  warn_once_or_refuse(logged, reg_name, offset, std::move(what));
}

void dma2d_model::flags_cleared(std::uint32_t, std::uint32_t now)
{
  apply_crosses(clears_, now);
  regs_.poke(clear_.offset, 0);
  update_interrupt();
}

void dma2d_model::reset(register_file&, reset_kind kind)
{
  restore_reset_values(kind != reset_kind::power_on and kind != reset_kind::brown_out);
}

void dma2d_model::on_bus_reset()
{
  restore_reset_values(true);
}

void dma2d_model::restore_reset_values(bool keep_clut)
{
  for(auto const& name : claims())
  {
    if(std::ranges::none_of(
           clut_window_, [&](reg_ref const& window) { return window.offset == reg(name).offset; }))
    {
      regs_.poke(reg(name).offset, describe(name).reset);
    }
  }
  if(not keep_clut)
  {
    state_.clut.fill(0);
  }
  drop_transfer();
  for(auto bank = 0u; bank < clut_banks; ++bank)
  {
    regs_.poke(clut_window_[bank].offset, state_.clut[bank * clut_bank_words]);
  }
  update_interrupt();
}
}

auto dma2d_factory(dma2d_variant variant) -> model_factory
{
  return [variant](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<dma2d_model>(ctx, desc, variant);
  };
}

namespace
{
constexpr auto u5_lines = std::to_array<std::string_view>({"STM32U575*", "STM32U585*"});

constexpr auto dma2d_row_table = std::to_array<builtin>({
    row_of<^^dma2d_factory, ^^u5_dma2d>(
        {.ip              = "DMA2D",
         .ip_version_glob = "dma2d1_v1_0",
         .families        = family::u5,
         .lines           = u5_lines}),
});
}

auto dma2d_rows() -> std::span<builtin const>
{
  return dma2d_row_table;
}
}
