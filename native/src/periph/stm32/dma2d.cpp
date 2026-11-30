#include "dma2d_engine.hpp"
#include "dma2d_rows.hpp"
#include "model_base.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <format>
#include <memory>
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

constexpr std::uint32_t clut_first       = 0x400;
constexpr std::uint32_t clut_bank_bytes  = 0x400;
constexpr std::uint32_t clut_bank_words  = 256;
constexpr unsigned      clut_banks       = 2;
constexpr std::uint32_t clut_end         = clut_first + clut_banks * clut_bank_bytes;
constexpr std::uint32_t last_mode        = 5;
constexpr std::uint32_t last_input       = 10;
constexpr std::uint32_t last_output      = 4;
constexpr std::uint32_t reserved_alpha   = 3;
constexpr std::uint32_t memory_to_memory = 0;
constexpr std::uint32_t with_pfc         = 1;
constexpr std::uint32_t blend            = 2;
constexpr std::uint32_t register_fill    = 3;
constexpr std::uint32_t blend_fixed_fg   = 4;
constexpr std::uint32_t blend_fixed_bg   = 5;

struct dma2d_state
{
  std::array<std::uint32_t, clut_banks * clut_bank_words> clut{};

  friend auto operator==(dma2d_state const&, dma2d_state const&) -> bool = default;
};

struct layer_config
{
  std::uint32_t format{};
  std::uint32_t alpha_mode{};
  std::uint32_t address{};
  std::uint32_t offset{};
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
  bool          swap_bytes{};
};

struct clut_config
{
  std::uint32_t address{};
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
  return output_valid(transfer);
}

constexpr auto clut_valid(clut_config const& clut) -> bool
{
  return clut.rgb888 or clut.address % 4 == 0;
}

struct layer_regs
{
  reg_ref   memory;
  reg_ref   offset;
  reg_ref   pfc;
  reg_ref   clut_memory;
  field_ref format;
  field_ref alpha_mode;
  field_ref clut_format;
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
 *        the flags and `DMA2D_IRQn`, the two CLUT memories and the configuration check of a
 *        START. A START that passes the check and that no running block refuses keeps START set,
 *        logs one warning and raises model_error under strict_peripherals.
 *
 *        `DMA2D_ISR` flags are set by hardware only and `DMA2D_IFCR` clears them through the
 *        description's cross rules, reading 0. `DMA2D_IRQn` is high while a flag and its `CR`
 *        enable are both set. While `CR.START` is 1, `CR.MODE` and `CR.LOM`, the address, offset
 *        and color registers, `NLR`, `LWR`, `OPFCCR`, `OCOLR`, both `xxCMAR` and `ALPHA`, `RBS`,
 *        `AI`, `AM` and `CM` of `FGPFCCR` and `BGPFCCR` ignore writes, RM0456 19.5. While a CLUT
 *        loading START is 1, `OCOLR` and both `xxCMAR` ignore writes, and so do `CS` and `CCM` of
 *        the `xxPFCCR` of the bank that loads, RM0456 19.5.8 to 19.5.18. That `RBS` and `AI` lock
 *        with `CR.START`, that a loading of either bank locks `OCOLR` and both `xxCMAR`, and that
 *        `CS` and `CCM` lock per bank are inferred. `START` and `ABORT` are set by a written 1
 *        and never cleared by a written 0.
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
 *        a fetched layer is a configuration error, inferred. `LO[15:14]` of a line offset in
 *        pixels, multiples of 16384 pixels, change none of these checks.
 *
 *        `FGCLUT` and `BGCLUT` are 256-word memories at 0x400 and 0x800, their first word is the
 *        register of that name. A 32-bit access reaches their words. A byte or half-word write
 *        of the CPU or a DMA is dropped and a read returns the stored lanes, each logs one
 *        warning and raises model_error under strict_peripherals, inferred. They read 0 after
 *        every reset, an RCC reset of `DMA2DRST` included, inferred. An RCC reset of `DMA2DRST`
 *        returns the registers, the flags and the CLUT words to their reset values.
 */
class dma2d_model final : public dispatch_model<dma2d_model, dma2d_state>, public bus_reset_listener
{
public:
  dma2d_model(model_context& ctx, peripheral_desc const& desc, dma2d_variant const& variant);

  [[nodiscard]] auto served_ranges() const
      -> std::vector<std::pair<std::uint32_t, std::uint32_t>> override;
  void reset(register_file& regs, reset_kind kind) override;
  void on_bus_reset() override;
  void on_poked(std::uint32_t offset) override;
  void on_event(std::uint32_t, std::uint64_t) override
  {}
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
  void clut_control_written(unsigned bank, std::uint32_t old, std::uint32_t now);
  void data_start(std::uint32_t old);
  void refuse_start();
  void refuse_clut_start(unsigned bank);
  void unsupported_start(
      bool&            logged,
      std::string_view reg,
      std::uint32_t    offset,
      std::uint32_t    old,
      std::string      what);
  void               set_flag(field_ref flag);
  void               update_interrupt();
  void               restore_reset_values();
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
  irq_line&                     line_;
  std::vector<cross_ref>        clears_;
  std::vector<lock_row>         locks_;
  std::array<layer_regs, 2>     layers_{};
  std::array<interrupt_pair, 6> pairs_{};
  reg_ref                       control_;
  reg_ref                       clear_;
  reg_ref                       output_memory_;
  reg_ref                       output_offset_;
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
  field_ref                     config_error_;
  bool                          transfer_logged_{};
  bool                          clut_logged_{};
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
      line_{irq("DMA2D_IRQn")}, clears_{crosses_from("IFCR")}, control_{reg("CR")},
      clear_{reg("IFCR")}, output_memory_{reg("OMAR")}, output_offset_{reg("OOR")},
      mode_{field("CR", "MODE")}, byte_offsets_{field("CR", "LOM")}, start_{field("CR", "START")},
      abort_{field("CR", "ABORT")}, suspend_{field("CR", "SUSP")}, pixels_{field("NLR", "PL")},
      line_count_{field("NLR", "NL")}, output_format_{field("OPFCCR", "CM")},
      swap_bytes_{field("OPFCCR", "SB")}, config_error_{field("ISR", "CEIF")}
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
        .clut_memory = reg(name("CMAR")),
        .format      = field(name("PFCCR"), "CM"),
        .alpha_mode  = field(name("PFCCR"), "AM"),
        .clut_format = field(name("PFCCR"), "CCM"),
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
  return read_lanes(state_.clut[(offset - clut_first) / 4], offset, size);
}

auto dma2d_model::clut_write(
    std::uint32_t offset,
    std::uint8_t  size,
    std::uint32_t value,
    access_ctx    access) -> std::expected<void, bus_error>
{
  auto const index = (offset - clut_first) / 4;
  if(size == 4)
  {
    store_clut(index, value);
  }
  else if(access.by == initiator::debugger)
  {
    store_clut(index, merge_write(state_.clut[index], offset, size, value));
  }
  else
  {
    warn_once_or_refuse(
        narrow_logged_, clut_name(offset), offset,
        std::format(
            "{}-bit write to the CLUT at offset {:#x} ignored, only 32-bit accesses are allowed, "
            "{}",
            8 * size, offset, variant_.access_rule));
  }
  return {};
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
      .format     = get(regs_, layer.format),
      .alpha_mode = get(regs_, layer.alpha_mode),
      .address    = regs_.peek(layer.memory.offset),
      .offset     = regs_.peek(layer.offset.offset) & 0xFFFFu};
}

auto dma2d_model::read_transfer() const -> transfer_config
{
  return {
      .mode           = get(regs_, mode_),
      .byte_offsets   = get(regs_, byte_offsets_) != 0,
      .pixels         = get(regs_, pixels_),
      .lines          = get(regs_, line_count_),
      .fg             = read_layer(layers_[0]),
      .bg             = read_layer(layers_[1]),
      .output_format  = get(regs_, output_format_),
      .output_address = regs_.peek(output_memory_.offset),
      .output_offset  = regs_.peek(output_offset_.offset) & 0xFFFFu,
      .swap_bytes     = get(regs_, swap_bytes_) != 0};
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
  update_interrupt();
}

void dma2d_model::data_start(std::uint32_t old)
{
  if(clut_busy())
  {
    refuse_start();
    return;
  }
  if(not transfer_valid(read_transfer()))
  {
    set_flag(config_error_);
    refuse_start();
    return;
  }
  unsupported_start(
      transfer_logged_, "CR", control_.offset, old,
      std::format(
          "DMA2D data transfer unsupported, START stays set and no pixel moves, {}",
          variant_.transfer_rule));
}

void dma2d_model::refuse_start()
{
  for(auto const bit : {start_, abort_, suspend_})
  {
    update(regs_, bit, 0);
  }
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
    auto const config = clut_config{
        .address = regs_.peek(layer.clut_memory.offset),
        .rgb888  = get(regs_, layer.clut_format) != 0};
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
    else
    {
      unsupported_start(
          clut_logged_, bank == 0 ? "FGPFCCR" : "BGPFCCR", layer.pfc.offset, old,
          std::format(
              "DMA2D automatic CLUT loading unsupported, START stays set and the CLUT is not "
              "loaded, {}",
              variant_.transfer_rule));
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

void dma2d_model::reset(register_file&, reset_kind)
{
  restore_reset_values();
}

void dma2d_model::on_bus_reset()
{
  restore_reset_values();
}

void dma2d_model::restore_reset_values()
{
  for(auto const& name : claims())
  {
    if(std::ranges::none_of(
           clut_window_, [&](reg_ref const& window) { return window.offset == reg(name).offset; }))
    {
      regs_.poke(reg(name).offset, describe(name).reset);
    }
  }
  state_.clut.fill(0);
  for(auto const& window : clut_window_)
  {
    regs_.poke(window.offset, 0);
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
