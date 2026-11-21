#include "model_base.hpp"
#include "ramcfg_rows.hpp"
#include "secure_config.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/periph/stm32/ramcfg.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <meta>
#include <string>
#include <string_view>
#include <utility>

namespace popcorn::periph::stm32
{
namespace
{
constexpr std::size_t groups = 5;

enum class lock : std::uint8_t
{
  locked,
  half,
  open,
};

struct ramcfg_state
{
  std::array<std::uint8_t, groups + 1> ecc_lock{};
  std::array<std::uint8_t, groups + 1> erase_lock{};

  friend auto operator==(ramcfg_state const&, ramcfg_state const&) -> bool = default;
};

struct group_refs
{
  bool      present{};
  bool      ecc{};
  bool      write_protect{};
  reg_ref   control;
  reg_ref   enable;
  reg_ref   status;
  reg_ref   single;
  reg_ref   dual;
  reg_ref   clear;
  reg_ref   protect1;
  reg_ref   protect2;
  reg_ref   ecc_key;
  reg_ref   erase_key;
  field_ref ecce;
  field_ref ale;
  field_ref sramer;
  field_ref seie;
  field_ref deie;
  field_ref eccnmi;
  field_ref sedc;
  field_ref ded;
};

/**
 * @brief RAMCFG of the STM32U5, RM0456 section 6, and of the STM32H5, RM0481 section 6. Each SRAM
 *        has a `MxCR` group at 0x40 * (x - 1). `ECCE` clears only after the key sequence 0xAE then
 *        0x75 in `MxECCKEYR`, and a software `ECCE` set is always taken. An SRAM without ECC reads
 *        `ECCE` and `ALE` as 0. `SRAMER` takes a 1 only after 0xCA then 0x53 in `MxERKEYR`. A wrong
 *        key, and any key written after the sequence completed, locks the register again, inferred
 *        from the manual note "Writing a wrong key reactivates the write protection". The key
 *        registers read 0, inferred. An erase completes at once, zeroes no memory and `SRAMBUSY`
 *        reads 0. `IER.ECCNMI` is set by software and cleared by a reset only. `SEDC` and `DED` are
 *        flags that `MxICR` clears by a write of 1 to `CSEDC` and `CDED`, and `ICR` reads the two
 *        flags. The test hook of ecc_error_injector stands for a read that detected an error and
 *        does nothing while `ECCE` of the SRAM is clear, as a silicon read returns the raw value
 *        then: a single error sets `SEDC` only with `SEIE` set and no `SEDC` set, a double error
 *        sets `DED` only with `DEIE` or `ECCNMI` set and no `DED` set. `SEAR` and `DEAR` latch the
 *        absolute address of the word only with `ALE` set when the flag sets. The maskable
 *        interrupt `RAMCFG_IRQn` is the OR over the SRAMs of `SEIE & SEDC` and of `DEIE & !ECCNMI &
 *        DED`, and `ECCNMI & DED` raises the non-maskable interrupt. The write protection words
 *        `WPR1` and `WPR2` only gain bits, a write ORs in and a write of 0 clears nothing, and need
 *        no key. A write to one logs one `model_warning` per register and raises `ModelError` under
 *        strict_peripherals before it is stored, the protection is not enforced. Every reset kind
 *        and the RCC reset clear every register, the key locks and the lines. The registers `M6*`
 *        and `M7*`, the SRAM5 and SRAM6 of the STM32U5, stay plain storage.
 *
 * @limits ramcfg RAMCFG
 *
 * @group u5,h5 unmodelled
 * - A write to a page whose `WPR` bit is set lands, where silicon refuses it with a bus fault.
 * - No SRAM access detects an ECC error and `ECCE` changes no memory. Only the test hook sets the
 *   error flags.
 * - `SRAMER` completes at once and zeroes no memory, `SRAMBUSY` reads 0.
 * - `WSC` is stored, wait states change no access time.
 *
 * @group u5,h5 note "Measured"
 * - `WPR1` and `WPR2` are set-only: a write ORs in, a write of 0 clears nothing, no key exists,
 *   and an RCC `RAMCFGRST` pulse and a system reset clear both words. Measured on an
 *   STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - A single error sets `SEDC` only with `SEIE` set and a double error `DED` only with `DEIE`
 *   set. `SEAR` and `DEAR` hold the absolute bus address 0x20030400 on the STM32U575ZITxQ and
 *   0x20040400 on the STM32H573IIKxQ for the page offset 0x400, and 0 with `ALE` clear.
 *
 * @group h5 rule "Lines"
 * - The H5 variant is checked against the STM32H562, STM32H563 and STM32H573 lines. A line with
 *   another SRAM set, such as the STM32H503, STM32H523 or STM32H533, fails to build a Machine
 *   with a configuration error naming the missing register.
 *
 * @group u5,h5 rule "Inferred"
 * - The key registers read 0 and keep no written key, inferred, the manual lists them write only.
 * - `ECCNMI` alone sets `DED`, ES0499 2.2.23 reads the double error interrupt or the NMI as the
 *   gate of `DEAR`. The NMI asserts with `DED` and stays up until `CDED` clears the flag, inferred.
 * - A key register relocks on any write after the sequence completed, inferred.
 * - A write to `ECCE` or `SRAMER` while the key is locked is ignored with no message, inferred.
 */
class ramcfg final : public dispatch_model<ramcfg, ramcfg_state>,
                     public bus_reset_listener,
                     public ecc_error_injector
{
public:
  ramcfg(model_context& ctx, peripheral_desc const& desc, ramcfg_variant const& variant);

  void reset(register_file& regs, reset_kind kind) override;
  void on_bus_reset() override;
  void on_event(std::uint32_t, std::uint64_t) override
  {}
  [[nodiscard]] auto storage_only(std::uint32_t offset) const -> bool override;
  [[nodiscard]] auto guard(std::uint32_t word, access_ctx const& ctx, bool write) -> bus_guard;
  void raise_ecc_error(std::string_view sram, std::uint32_t address, bool double_error) override;

  template <std::size_t G> void control_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void enable_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void clear_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void protect1_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void protect2_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void ecc_key_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void erase_key_written(std::uint32_t old, std::uint32_t now);

private:
  void restore_reset_values();
  void refresh_lines();
  void mirror_clear(group_refs const& g);
  void flag_ecc_error(std::size_t group, std::uint32_t address, bool double_error);
  void protect_written(reg_ref which, std::uint32_t old, std::uint32_t now);
  static void
      advance(std::uint8_t& state, std::uint32_t value, std::uint32_t first, std::uint32_t second);

  ramcfg_variant                     variant_;
  register_file&                     regs_;
  irq_line&                          line_;
  std::array<group_refs, groups + 1> group_;
  storage_notes                      notes_;
};

enum class kind : std::uint8_t
{
  control,
  status,
  erase_key,
  enable,
  single,
  dual,
  clear,
  ecc_key,
  protect1,
  protect2,
};

struct group_entry
{
  write_entry<ramcfg> entry;
  kind                what;
};

consteval auto group_name(std::size_t group, std::string_view suffix) -> std::string_view
{
  std::string name{"M"};
  name += static_cast<char>('0' + group);
  name += suffix;
  return std::define_static_string(name);
}

template <std::size_t G>
constexpr auto group_table = std::array<group_entry, 10>{
    {
     {{group_name(G, "CR"), &ramcfg::control_written<G>}, kind::control},
     {{group_name(G, "ISR"), nullptr}, kind::status},
     {{group_name(G, "ERKEYR"), &ramcfg::erase_key_written<G>}, kind::erase_key},
     {{group_name(G, "IER"), &ramcfg::enable_written<G>}, kind::enable},
     {{group_name(G, "SEAR"), nullptr}, kind::single},
     {{group_name(G, "DEAR"), nullptr}, kind::dual},
     {{group_name(G, "ICR"), &ramcfg::clear_written<G>}, kind::clear},
     {{group_name(G, "ECCKEYR"), &ramcfg::ecc_key_written<G>}, kind::ecc_key},
     {{group_name(G, "WPR1"), &ramcfg::protect1_written<G>}, kind::protect1},
     {{group_name(G, "WPR2"), &ramcfg::protect2_written<G>}, kind::protect2},
     }
};

template <std::size_t... G>
constexpr auto make_groups(std::index_sequence<G...>)
    -> std::array<std::array<group_entry, 10>, sizeof...(G)>
{
  return {group_table<G + 1>...};
}

constexpr auto all_groups = make_groups(std::make_index_sequence<groups>{});

auto wanted(kind what, ramcfg_sram const& sram) -> bool
{
  switch(what)
  {
    case kind::control:
    case kind::status:
    case kind::erase_key:
      return true;
    case kind::enable:
    case kind::single:
    case kind::dual:
    case kind::clear:
    case kind::ecc_key:
      return sram.ecc;
    case kind::protect1:
    case kind::protect2:
      return sram.write_protect;
  }
  return false;
}

ramcfg::ramcfg(model_context& ctx, peripheral_desc const& desc, ramcfg_variant const& variant)
    : dispatch_model{ctx, desc, "RAMCFG", std::span<write_entry<ramcfg> const>{}},
      variant_{variant}, regs_{ctx.regs}, line_{irq("RAMCFG_IRQn")}
{
  for(auto const& sram : variant.srams)
  {
    auto&      g      = group_[sram.index];
    auto const prefix = std::format("M{}", sram.index);
    g.present         = true;
    g.ecc             = sram.ecc;
    g.write_protect   = sram.write_protect;
    for(auto const& [entry, what] : all_groups[sram.index - 1])
    {
      if(wanted(what, sram))
      {
        bind(std::span<write_entry<ramcfg> const>{&entry, 1});
      }
    }
    g.control   = reg(prefix + "CR");
    g.status    = reg(prefix + "ISR");
    g.erase_key = reg(prefix + "ERKEYR");
    g.ecce      = field(prefix + "CR", "ECCE");
    g.ale       = field(prefix + "CR", "ALE");
    g.sramer    = field(prefix + "CR", "SRAMER");
    g.sedc      = field(prefix + "ISR", "SEDC");
    g.ded       = field(prefix + "ISR", "DED");
    expect_field(prefix + "CR", "WSC", variant.wait_states);
    if(sram.ecc)
    {
      g.ecc_key = reg(prefix + "ECCKEYR");
      g.enable  = reg(prefix + "IER");
      g.single  = reg(prefix + "SEAR");
      g.dual    = reg(prefix + "DEAR");
      g.clear   = reg(prefix + "ICR");
      g.seie    = field(prefix + "IER", "SEIE");
      g.deie    = field(prefix + "IER", "DEIE");
      g.eccnmi  = field(prefix + "IER", "ECCNMI");
    }
    if(sram.write_protect)
    {
      g.protect1 = reg(prefix + "WPR1");
      g.protect2 = reg(prefix + "WPR2");
    }
  }
}

auto ramcfg::storage_only(std::uint32_t offset) const -> bool
{
  return std::ranges::any_of(group_, [offset](group_refs const& g) {
    return g.write_protect and (offset == g.protect1.offset or offset == g.protect2.offset);
  });
}

auto ramcfg::guard(std::uint32_t word, access_ctx const& ctx, bool write) -> bus_guard
{
  if(write and storage_only(word))
  {
    notes_.written(ctx_, desc_, "RAMCFG", word, ctx, {});
  }
  return {};
}

void ramcfg::advance(
    std::uint8_t& state,
    std::uint32_t value,
    std::uint32_t first,
    std::uint32_t second)
{
  value &= 0xFFu;
  auto const now = static_cast<lock>(state);
  if(now == lock::half and value == second)
  {
    state = std::to_underlying(lock::open);
  }
  else if(value == first)
  {
    state = std::to_underlying(lock::half);
  }
  else
  {
    state = std::to_underlying(lock::locked);
  }
}

template <std::size_t G> void ramcfg::ecc_key_written(std::uint32_t, std::uint32_t now)
{
  advance(state_.ecc_lock[G], now, 0xAE, 0x75);
  regs_.poke(group_[G].ecc_key.offset, 0);
}

template <std::size_t G> void ramcfg::erase_key_written(std::uint32_t, std::uint32_t now)
{
  advance(state_.erase_lock[G], now, 0xCA, 0x53);
  regs_.poke(group_[G].erase_key.offset, 0);
}

template <std::size_t G> void ramcfg::control_written(std::uint32_t old, std::uint32_t now)
{
  auto const& g    = group_[G];
  auto        word = now;
  if(not g.ecc)
  {
    word = g.ale.with(g.ecce.with(word, 0), 0);
  }
  else if(
      g.ecce.of(old) != 0
      and g.ecce.of(word) == 0
      and static_cast<lock>(state_.ecc_lock[G]) != lock::open)
  {
    word = g.ecce.with(word, 1);
  }
  word = g.sramer.with(word, 0);
  regs_.poke(g.control.offset, word);
}

template <std::size_t G> void ramcfg::enable_written(std::uint32_t old, std::uint32_t now)
{
  auto const& g = group_[G];
  regs_.poke(g.enable.offset, g.eccnmi.with(now, g.eccnmi.of(old) | g.eccnmi.of(now)));
  refresh_lines();
}

template <std::size_t G> void ramcfg::clear_written(std::uint32_t, std::uint32_t now)
{
  auto const& g     = group_[G];
  auto        flags = regs_.peek(g.status.offset);
  auto const  clear = [&](field_ref flag, std::uint32_t bit) {
    if((now & bit) != 0)
    {
      flags = flag.with(flags, 0);
    }
  };
  clear(g.sedc, 1u);
  clear(g.ded, 2u);
  regs_.poke(g.status.offset, flags);
  mirror_clear(g);
  refresh_lines();
}

void ramcfg::mirror_clear(group_refs const& g)
{
  auto const flags = regs_.peek(g.status.offset);
  regs_.poke(g.clear.offset, g.sedc.of(flags) | (g.ded.of(flags) << 1));
}

void ramcfg::protect_written(reg_ref which, std::uint32_t old, std::uint32_t now)
{
  regs_.poke(which.offset, old | now);
}

template <std::size_t G> void ramcfg::protect1_written(std::uint32_t old, std::uint32_t now)
{
  protect_written(group_[G].protect1, old, now);
}

template <std::size_t G> void ramcfg::protect2_written(std::uint32_t old, std::uint32_t now)
{
  protect_written(group_[G].protect2, old, now);
}

void ramcfg::refresh_lines()
{
  auto maskable = false;
  auto nmi      = false;
  for(auto const& g : group_)
  {
    if(not g.present or not g.ecc)
    {
      continue;
    }
    auto const ier    = regs_.peek(g.enable.offset);
    auto const isr    = regs_.peek(g.status.offset);
    auto const single = g.seie.of(ier) != 0 and g.sedc.of(isr) != 0;
    auto const dual   = g.deie.of(ier) != 0 and g.eccnmi.of(ier) == 0 and g.ded.of(isr) != 0;
    maskable          = maskable or single or dual;
    nmi               = nmi or (g.eccnmi.of(ier) != 0 and g.ded.of(isr) != 0);
  }
  if(maskable)
  {
    line_.raise();
  }
  else
  {
    line_.lower();
  }
  if(nmi)
  {
    ctx_.nmi.raise();
  }
  else
  {
    ctx_.nmi.lower();
  }
}

void ramcfg::flag_ecc_error(std::size_t group, std::uint32_t address, bool double_error)
{
  auto const& g = group_[group];
  if(get(regs_, g.ecce) == 0)
  {
    return;
  }
  auto const ier   = regs_.peek(g.enable.offset);
  auto       flags = regs_.peek(g.status.offset);
  if(double_error)
  {
    if((g.deie.of(ier) | g.eccnmi.of(ier)) == 0 or g.ded.of(flags) != 0)
    {
      return;
    }
    regs_.poke(g.status.offset, g.ded.with(flags, 1));
    if(get(regs_, g.ale) != 0)
    {
      regs_.poke(g.dual.offset, address);
    }
  }
  else
  {
    if(g.seie.of(ier) == 0 or g.sedc.of(flags) != 0)
    {
      return;
    }
    regs_.poke(g.status.offset, g.sedc.with(flags, 1));
    if(get(regs_, g.ale) != 0)
    {
      regs_.poke(g.single.offset, address);
    }
  }
  mirror_clear(g);
  refresh_lines();
}

void ramcfg::raise_ecc_error(std::string_view sram, std::uint32_t address, bool double_error)
{
  auto const found = std::ranges::find(variant_.srams, sram, &ramcfg_sram::name);
  if(found == variant_.srams.end() or not found->ecc)
  {
    throw config_error(
        ctx_.part.part, 0, "sram",
        std::format("an SRAM with ECC of the part, one of SRAM2, SRAM3 or BKPSRAM, not {}", sram));
  }
  flag_ecc_error(found->index, address, double_error);
}

void ramcfg::reset(register_file&, reset_kind)
{
  restore_reset_values();
}

void ramcfg::on_bus_reset()
{
  restore_reset_values();
}

void ramcfg::restore_reset_values()
{
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  state_ = {};
  line_.lower();
  ctx_.nmi.lower();
}
}

auto ramcfg_factory(ramcfg_variant variant) -> model_factory
{
  return [variant](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<ramcfg>(ctx, desc, variant);
  };
}

namespace
{
constexpr auto ramcfg_row_table = std::to_array<builtin>({
    row_of<^^ramcfg_factory, ^^u5_ramcfg>(
        {.ip = "RAMCFG", .ip_version_glob = "v1_0_Cube", .families = family::u5}),
    row_of<^^ramcfg_factory, ^^h5_ramcfg>(
        {.ip = "RAMCFG", .ip_version_glob = "v1_0_Cube", .families = family::h5}),
});
}

auto ramcfg_rows() -> std::span<builtin const>
{
  return ramcfg_row_table;
}
}
