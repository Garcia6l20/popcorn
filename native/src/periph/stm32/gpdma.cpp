#include "dma.hpp"
#include "dma_data.hpp"
#include "dma_rows.hpp"
#include "gpdma_requests.hpp"
#include "gtzc.hpp"
#include "model_base.hpp"

#include <popcorn/core/clock.hpp>
#include <popcorn/core/services.hpp>
#include <popcorn/periph/core_hold.hpp>

#include <algorithm>
#include <array>
#include <bit>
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
constexpr std::size_t   max_channels = 16;
constexpr std::size_t   requests     = 256;
constexpr std::uint32_t burst_done   = 0;

struct channel_state
{
  std::uint32_t generation{};
  std::uint32_t block_bytes{};
  std::uint16_t repeat{};
  std::uint32_t packed{};
  std::uint8_t  packed_bytes{};
  bool          half_reported{};
  bool          scheduled{};
  std::uint8_t  destination_beats{};
  std::uint64_t due_ps{};
  std::uint8_t  held{};
  std::uint8_t  burst_held{};
  bool          reset_kept{};
  std::uint64_t remaining_ps{};

  friend auto operator==(channel_state const&, channel_state const&) -> bool = default;
};

struct gpdma_state
{
  std::array<channel_state, max_channels> channel{};
  std::array<std::uint8_t, requests>      request{};
  std::array<std::uint8_t, requests>      stale{};
  std::array<std::uint8_t, requests>      stalled{};

  friend auto operator==(gpdma_state const&, gpdma_state const&) -> bool = default;
};

/** @brief The 2D addressing fields of channels 12 to 15 and their LLI updates, RM0456 17.8. */
struct two_d_fields
{
  reg_ref   tr3;
  reg_ref   br2;
  field_ref update_tr3;
  field_ref update_br2;
  field_ref repeat;
  field_ref source_decrement;
  field_ref destination_decrement;
  field_ref block_source_decrement;
  field_ref block_destination_decrement;
  field_ref source_offset;
  field_ref destination_offset;
  field_ref block_source_offset;
  field_ref block_destination_offset;
  field_ref destination_burst;
};

struct channel_fields
{
  reg_ref                     lbar;
  reg_ref                     fcr;
  reg_ref                     sr;
  reg_ref                     cr;
  reg_ref                     tr1;
  reg_ref                     tr2;
  reg_ref                     br1;
  reg_ref                     sar;
  reg_ref                     dar;
  reg_ref                     llr;
  field_ref                   enable;
  field_ref                   reset;
  field_ref                   suspend;
  std::uint32_t               locked_cr{};
  field_ref                   link_step;
  field_ref                   idle;
  field_ref                   suspended;
  field_ref                   source_width;
  field_ref                   source_increment;
  std::optional<field_ref>    source_burst;
  field_ref                   destination_width;
  field_ref                   destination_increment;
  field_ref                   request;
  field_ref                   software;
  field_ref                   event_mode;
  field_ref                   bytes;
  field_ref                   link_base;
  field_ref                   link_address;
  field_ref                   update_link;
  field_ref                   update_destination;
  field_ref                   update_source;
  field_ref                   update_block;
  field_ref                   update_tr2;
  field_ref                   update_tr1;
  std::array<field_ref, 7>    flag;
  std::array<field_ref, 7>    clear;
  std::array<field_ref, 7>    interrupt_enable;
  field_ref                   packing;
  std::optional<field_ref>    source_secure;
  std::optional<field_ref>    destination_secure;
  std::optional<field_ref>    source_exchange;
  std::optional<field_ref>    byte_exchange;
  std::optional<field_ref>    half_exchange;
  std::optional<two_d_fields> two_d;
  irq_line*                   line{};
};

constexpr std::array<std::string_view, 7> flag_names{"TCF",  "HTF",   "DTEF", "ULEF",
                                                     "USEF", "SUSPF", "TOF"};
constexpr std::array<std::string_view, 7> enable_names{"TCIE",  "HTIE",   "DTEIE", "ULEIE",
                                                       "USEIE", "SUSPIE", "TOIE"};

enum flag_index : std::size_t
{
  transfer_complete,
  half_transfer,
  data_error,
  link_error,
  user_error,
  suspended_flag,
};

/**
 * @brief Shape of one instance of the engine: its register prefix, channel count, 2D channels,
 *        burst and exchange fields, and request table.
 */
struct dma_layout
{
  std::string_view               ip;
  std::size_t                    channels;
  std::size_t                    first_2d;
  bool                           bursts;
  bool                           srd_only;
  bool                           request_stall;
  bool                           stale_request;
  std::span<gpdma_request const> requests;
  auto (*freeze_unit)(std::string_view instance, std::string_view ip, std::size_t channel)
      -> std::string;
};

/** @brief Freeze field unit of the U5 engines, the register prefix and the channel, `GPDMA3`. */
auto freeze_by_ip(std::string_view, std::string_view ip, std::size_t channel) -> std::string
{
  return std::format("{}{}", ip, channel);
}

/** @brief Freeze field unit of the H5 engines, the instance and the channel, `GPDMA1_3`. */
auto freeze_by_instance(std::string_view instance, std::string_view, std::size_t channel)
    -> std::string
{
  return std::format("{}_{}", instance, channel);
}

/** @brief Name prefix of the description's SRD SRAM regions, SRAM4 on the U5. */
constexpr std::string_view srd_sram_prefix{"SRAM_SRD"};

/** @brief Address range, end exclusive. */
struct address_range
{
  std::uint64_t start;
  std::uint64_t end;
};

/** @brief AHB3 and APB3 peripherals of the SRD domain, RM0456 2.1.13, non-secure aliases. */
constexpr std::array<address_range, 2> srd_peripheral_windows{
    address_range{0x4600'0400, 0x4600'8000},
    address_range{0x4602'0000, 0x4602'6000}
};
constexpr std::uint64_t secure_alias_offset = 0x1000'0000;

constexpr dma_layout gpdma_layout{
    .ip            = "GPDMA",
    .channels      = 16,
    .first_2d      = 12,
    .bursts        = true,
    .srd_only      = false,
    .request_stall = true,
    .stale_request = true,
    .requests      = gpdma_requests,
    .freeze_unit   = freeze_by_ip};
constexpr dma_layout h5_gpdma_layout{
    .ip            = "GPDMA",
    .channels      = 8,
    .first_2d      = 6,
    .bursts        = true,
    .srd_only      = false,
    .request_stall = true,
    .stale_request = true,
    .requests      = h5_gpdma_requests,
    .freeze_unit   = freeze_by_instance};
constexpr dma_layout lpdma_layout{
    .ip            = "LPDMA",
    .channels      = 4,
    .first_2d      = 4,
    .bursts        = false,
    .srd_only      = true,
    .request_stall = true,
    .stale_request = true,
    .requests      = lpdma_requests,
    .freeze_unit   = freeze_by_ip};

enum class unsupported : std::uint8_t
{
  link_step,
};

enum class reach_kind : std::uint8_t
{
  source,
  destination,
  link,
};

class gpdma;

/**
 * @brief What a channel keeps between beats, never saved: the attributes of its source and
 *        destination beats and the firewall grant of each side.
 */
struct transfer_cache
{
  bool               valid{};
  popcorn::bus_attrs source{};
  popcorn::bus_attrs destination{};
  core::memory_grant source_grant{};
  core::memory_grant destination_grant{};
};

/**
 * @brief GPDMA1 and LPDMA1 of the STM32U5. GPDMA1, RM0456 section 17: 16 channels, software or
 *        hardware requested, 1D transfers in bursts, block and linked-list transfers, half and
 *        complete transfer, error, suspend and reset. Each burst is an event a transfer latency
 *        after its request, never performed inside a register or request callback. Data handling,
 *        RM0456 17.4.10 and Table 141: SBX, then the width conversion of PAM, 0-padding or sign
 *        extension to a wider destination, right or left truncation to a narrower one, packing and
 *        unpacking LSB first, then DBX and DHX. BNDT counts source bytes. A packing channel needs
 *        BNDT to be a multiple of the destination width. A link with LLR.UB1 = 0 restores BNDT and
 *        BRC to the values the item started with, RM0456 GPDMA_CxBR1, so a last item with every
 *        update bit 0 and LA not 0 runs again without reading memory. A link with LLR.ULL = 0 keeps
 *        LLR: the item is recursive and the next link reads it again. Only LLR = 0 completes the
 *        channel. Channels 12 to 15 add 2D addressing, RM0456 17.4.10: BRC + 1 blocks per item,
 *        BNDT reloaded for each. SAO is added, or subtracted under SDEC, after each source burst of
 *        SBL_1 + 1 beats, never after a burst shortened by the block end. DAO likewise after each
 *        destination burst of DBL_1 + 1 items, counted after the data handling, so packing and
 *        unpacking change the count. A destination burst left partial by the block end gets no DAO,
 *        as measured on an STM32U575ZITxQ, 2026-11-17. BRSAO and BRDAO apply after every block, per
 *        BRSDEC and BRDDEC, on top of the burst offsets. SAO, BRSAO not a multiple of the source
 *        width and DAO, BRDAO not a multiple of the destination width are user setting errors. A
 *        state saved before the destination burst count existed loads with the count 0, exact when
 *        the save fell on a destination burst boundary, as it always does with one-item destination
 *        bursts.
 *        Not modelled: link step mode, logging once and running to completion, and triggers. The
 *        half transfer event rises at the half of each block under TCEM 0, 1 and 2, and only in the
 *        last item, the one running with LLR = 0, under TCEM 3. On channels 12 to 15, TCEM 0 keeps
 *        the block level, while TCEM 1 and 2, and 3 in the last item, raise the half transfer once
 *        the rounded-up half of the BRC + 1 blocks is done, and TCEM 1 raises the complete transfer
 *        at the end of the 2D block. With BRC 0 that half is the one block, so the half transfer
 *        rises at the block end, RM0456 GPDMA_CxTR2.TCEM and 17.7. A channel enabled with BNDT 0
 *        raises the complete transfer event once its first item is loaded when its TCEM before that
 *        load is 2, and no event under 0 and 1. A request level held by a requester across a
 *        machine reset is cleared: the requester announces it again on its next change. A
 *        hardware-requested channel that completes, its TC with LLR = 0, tells every
 *        `dma_requester` peer its REQSEL with this controller, and so does every burst of a
 *        hardware-requested channel, after its beats and before its half, complete and next
 *        scheduling decisions: the requester drops the request it served. A burst ended by a data
 *        error acknowledges nothing. While the machine holds its core, a channel whose DBGMCU
 *        `DBG_GPDMA<n>_STOP` is set stops at a burst boundary: a burst due at the hold runs first,
 *        the next one waits for the release with the latency it had left, and requests arriving
 *        meanwhile stay latched. Other channels run on. The bits are read at the hold: without a
 *        DBGMCU model or field every channel runs on, a warning logged, a model_error under
 *        strict_peripherals. LPDMA1, RM0456 section 18, is the same engine on its own registers,
 *        `LPDMA_C<n>`, 4 channels on `LPDMA1_Channel<n>_IRQn`, frozen by `DBG_LPDMA<n>_STOP`, its
 *        requests from RM0456 Table 147. It keeps linked lists, TCEM, suspend, reset and the error
 *        flags, and lacks what its registers lack, RM0456 18.4.10: one single per burst, no SBX,
 *        DBX or DHX, no 2D channel, and a 1-bit PAM, which is GPDMA's PAM[0]: 0-padding or left
 *        truncation at 0, sign extension or right truncation at 1, never packing. On
 *        silicon LPDMA1 masters only SRAM4 and the SRD peripherals, RM0456 2.1.13, and the
 *        outcome of an access outside them is not stated. The model still transfers, logs a
 *        warning once per channel for a source, a destination and a linked-list fetch outside
 *        the SRD SRAM regions of the description and the AHB3 and APB3 windows with their
 *        secure aliases, and raises a model_error under strict_peripherals. No DTEF or ULEF is
 *        set. The STM32H5 GPDMA1 and GPDMA2, RM0481 section 16, are the same engine on
 *        `GPDMA_C<n>`, 8 channels with 2D addressing on 6 and 7, on `<name>_Channel<n>_IRQn`,
 *        frozen by `DBG_<name>_<n>_STOP`, their requests from RM0481 Table 142, REQSEL 8 bits wide.
 *
 *        TrustZone, RM0456 17.4.14, 17.4.15, 17.8.1 to 17.8.5 and 18.8: `SECCFGR.SECx` makes
 *        channel x Secure, `PRIVCFGR.PRIVx` privileged. A Non-secure access to a register of a
 *        Secure channel, or to `SMISR`, is RAZ/WI with an illegal access event, an unprivileged
 *        access to a register of a privileged channel RAZ/WI. `SECCFGR` takes Secure privileged
 *        writes, a Non-secure one ignored with the event, `PRIVCFGR` privileged writes, a PRIVx of
 *        a Secure channel Secure ones only. Both read for every transaction, ignore the bits of
 *        a channel locked by `RCFGLOCKR` or enabled. `RCFGLOCKR` bits are set-only by a Secure
 *        privileged write until a reset. `MISR` shows the Non-secure channels, `SMISR` the
 *        Secure ones, each hiding privileged channels from an unprivileged read. Every transfer
 *        of a Non-secure channel, data and linked-list item, is a Non-secure transaction. A
 *        Secure channel reads its source with `CxTR1.SSEC`, writes its destination with
 *        `CxTR1.DSEC` and loads its linked-list items Secure. SSEC and DSEC take Secure writes
 *        to a Secure channel only, a linked-list load of a Non-secure channel keeps them, and
 *        they clear when the channel turns Non-secure. A transfer is privileged when its
 *        channel is. A refused transfer is what the bus firewall decides: a Non-secure read of
 *        Secure SRAM returns 0 and a write to it is dropped, with the firewall's event and no
 *        DTEF. A channel keeps its beat attributes and a core::memory_grant per side, so beats
 *        inside an allowed MPCBB block or page skip the firewall. It derives both again at the
 *        next beat after its start, a CxTR1 load, a SECCFGR or PRIVCFGR write, a
 *        machine poke of any GPDMA or LPDMA register, a reset and a restore, and the machine
 *        voids the grants at every memory policy change. Under TZEN=0 `SECCFGR`
 *        and `SMISR` are storage, `RCFGLOCKR` ignores writes, RM0456 17.8.3, and every transfer is
 *        Non-secure. The privilege rules hold with TrustZone on and off, RM0456 17.4.15, 17.8.2,
 *        17.8.4, 18.4.15, 18.8.2 and 18.8.4 and RM0481 16.4.16, 16.8.2 and 16.8.4: a channel's data
 *        and linked-list transfers are privileged when its `PRIVCFGR.PRIVx` is set, `PRIVCFGR`
 *        takes privileged writes only and ignores the bit of an enabled channel, `MISR` hides
 *        privileged channels from an unprivileged read, and an unprivileged access to a register of
 *        a privileged channel is RAZ/WI.
 *        Control writes, RM0456 17.8.9, 18.8.9 and RM0481 16.8.9: a write of 0 to `CxCR.EN` is
 *        ignored on a live and on a suspended channel, and only the hardware clears EN. A write
 *        of `RESET` acts at once on a disabled channel and on a suspended one: EN and SUSP clear,
 *        `SUSPF` and the other flags stay. Written to a live channel it does nothing while the
 *        channel runs, between bursts or at a block end, and the channel keeps it: it acts when
 *        the channel is suspended, a later CR write without RESET does not cancel it, and the end
 *        of the transfer, a data transfer error, an update link error or a peripheral reset ends
 *        it. `SUSP` with `RESET` in one write suspends the channel, raising `SUSPF`, then resets
 *        it: ST's disable, `__HAL_DMA_DISABLE` and `LL_DMA_DisableChannel`, which `HAL_DMA_Init`
 *        and `HAL_DMA_DeInit` follow by polling EN. `SUSP` written to a disabled channel is
 *        stored. EN written while SUSP is set, in one write or two, gives EN 1, SUSP 1, `SUSPF`
 *        1 and `IDLEF` 1 at once and moves no data. A channel started with `BNDT` 0 and a valid
 *        first list item loads that item when SUSP clears, `BR1` stays 0 until then. A bad
 *        setting raises `USEF` at the enable, EN clears and SUSP stays set, and a user setting
 *        error ends a kept RESET too, measured on GPDMA1 of an STM32U575ZIT6Q and an
 *        STM32H573IIK3Q and inferred for LPDMA1. A disabled channel keeps no RESET, so a poke
 *        that clears EN drops it. `SUSPF` clears through `CxFCR` only: a reset
 *        channel enables again with it set, and its `SUSPIE` interrupt stays raised until the
 *        firmware clears the flag. The manual leaves open whether a RESET written to a live
 *        channel is kept, what a reset does to `SUSPF`, and what an enable with SUSP set does.
 *        While EN is 1, live or suspended, writes to `CxLBAR`, `CxTR1`, `CxTR2`, `CxBR1`,
 *        `CxSAR`, `CxDAR`, `CxTR3`, `CxBR2` and `CxLLR`, and to `PRIO`, `LAP` and `LSM` of `CxCR`,
 *        are ignored, RM0456 17.8.6 to 17.8.19, 18.8.6 to 18.8.15 and RM0481 16.8.6 to 16.8.19. The
 *        interrupt enables of `CxCR` stay writable. The model's own link-list loads and block
 *        updates, and a poke through the machine, are not bus writes and still land. A firmware
 *        that leaves a channel with EN = 0, writes SAR, DAR and BR1 and sets EN again, as the
 *        manual forbids, finds the old transfer running.
 *        Measured on an STM32U575ZIT6Q, GPDMA1 channels 1 and 12 and LPDMA1 channel 0, and on an
 *        STM32H573IIK3Q, GPDMA1 channels 1 and 6, 100 trials each.
 *        A request going high reaches the channels whose `CxTR2` selects it through a per-request
 *        mask. Every register write, a linked-list load, a reset, a restore and a poke through
 *        the machine rebuild the mask at the next request, `CxTR2` pokes included.
 *
 * @limits gpdma GPDMA and LPDMA
 *
 * @group u5,h5 unmodelled
 * - The link step mode is not modelled. A channel that uses it runs to completion.
 * - Triggers are not modelled.
 *
 * @group u5,h5 rule
 * - `CxCR.EN` written 0 is ignored on a live and on a suspended channel, RM0456 17.8.9 and
 *   18.8.9, RM0481 16.8.9, measured on an STM32U575ZIT6Q and an STM32H573IIK3Q.
 * - `CxCR.RESET` acts at once on a disabled or suspended channel, RM0456 17.8.9 and 18.8.9, RM0481
 *   16.8.9. Written to a live channel it is kept and acts at the suspension, until the transfer
 *   ends or errors. `SUSPF` stays set after a reset. `SUSP` with `RESET` disables a live
 *   channel. `SUSP` is stored on a disabled channel and an enable with SUSP set suspends at once
 *   with `SUSPF` and `IDLEF` 1. The manuals leave these open, measured on an STM32U575ZIT6Q and
 *   an STM32H573IIK3Q. A channel started with `BNDT` 0 and a valid first list item loads that
 *   item when `SUSP` clears. A bad setting raises `USEF` at the enable, `EN` clears and `SUSP`
 *   stays set. A user setting error ends a kept RESET too. These three are measured on GPDMA1
 *   and inferred for LPDMA1.
 * - The USART receive request keeps a memory in the controller, measured on GPDMA1 of an
 *   STM32U575ZIT6Q (USART2) and an STM32H573IIK3Q (USART6), 2026-12-09. DMAR cleared and set again
 *   while no channel serves the request and a byte waits stalls the request until the CPU reads
 *   that byte and a byte follows, queued or new. A byte into an empty RDR is served at once. A CPU
 *   read of RDR made with DMAR 1 and no channel serving leaves one pending request, served after
 *   the level requests at the next enable, for one item more than there are bytes. DMAR 0 at the
 *   read leaves none. RM0456 17.4 and RM0481 16.4 describe the request as served at its rising
 *   edge and state neither rule. The requests of other peripherals are not covered. A clear of
 *   DMAR cancels the pending request, a reset of the controller clears both, and LPDMA1, the
 *   other parts of each family and a suspended channel, which does not serve, take the rules,
 *   inferred. `Machine.poke` of the requester bypasses the events.
 * - `CxLBAR`, `CxTR1`, `CxTR2`, `CxBR1`, `CxSAR`, `CxDAR`, `CxTR3`, `CxBR2`, `CxLLR` and `PRIO`,
 *   `LAP`, `LSM` of `CxCR` ignore writes while EN is 1, live or suspended, RM0456 17.8.6 to
 *   17.8.19, 18.8.6 to 18.8.15, RM0481 16.8.6 to 16.8.19, measured on an STM32U575ZIT6Q and an
 *   STM32H573IIK3Q.
 */
class gpdma final : public dispatch_model<gpdma, gpdma_state>,
                    public dma_controller,
                    public core_hold_listener,
                    public trustzone_aware,
                    public bus_reset_listener
{
public:
  gpdma(
      model_context&                      ctx,
      peripheral_desc const&              desc,
      dma_layout const&                   layout,
      std::span<write_entry<gpdma> const> table);

  void reset(register_file& regs, reset_kind kind) override;
  void on_bus_reset() override;
  void on_held_write(std::uint32_t offset, access_ctx ctx) override;
  void on_poked(std::uint32_t offset) override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  void on_request(std::uint32_t request, bool level) override;
  void on_request_event(std::uint32_t request, request_event event) override;
  auto on_write(
      register_file& regs,
      std::uint32_t  offset,
      std::uint8_t   size,
      std::uint32_t  old,
      std::uint32_t  value,
      access_ctx     ctx) -> std::expected<void, bus_error> override;
  void               on_core_hold(bool held) override;
  void               load(std::span<std::byte const> in) override;
  [[nodiscard]] auto request_of(std::string_view signal) const
      -> std::optional<std::uint32_t> override;

  template <std::size_t Ch> void control_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t Ch> void clear_written(std::uint32_t old, std::uint32_t now);
  void                           plain_written(std::uint32_t old, std::uint32_t now);
  void                           security_written(std::uint32_t old, std::uint32_t now);
  void                           privilege_written(std::uint32_t old, std::uint32_t now);
  void                           lock_written(std::uint32_t old, std::uint32_t now);
  [[nodiscard]] auto             secure_function() const -> bool override;
  [[nodiscard]] auto             secure_word() const -> std::uint32_t override;
  [[nodiscard]] auto guard(std::uint32_t word, access_ctx const& ctx, bool write) -> bus_guard;

private:
  void               restore_reset_values();
  [[nodiscard]] auto active(std::size_t ch) const -> bool;
  [[nodiscard]] auto wants_burst(std::size_t ch) const -> bool;
  [[nodiscard]] auto serving(std::uint32_t request) -> bool;
  [[nodiscard]] auto valid(std::size_t ch) const -> bool;
  void               start(std::size_t ch);
  void               schedule(std::size_t ch, std::uint64_t base_ps);
  void               burst(std::size_t ch);
  auto               convert(std::size_t ch, std::uint32_t value) -> bool;
  auto               deliver(std::size_t ch, std::uint32_t value) -> bool;
  void               block_done(std::size_t ch, std::uint64_t base_ps);
  void               offset(field_ref amount, field_ref decrement, reg_ref target);
  void               block_offsets(std::size_t ch);
  void               two_d_half(std::size_t ch, std::uint32_t mode);
  auto               repeat_block(std::size_t ch, std::uint32_t mode, std::uint64_t base) -> bool;
  auto               link(std::size_t ch) -> bool;
  void               latch(std::size_t ch);
  void               finish(std::size_t ch, flag_index flag);
  void               suspend_channel(std::size_t ch);
  void               reset_channel(std::size_t ch);
  void               raise_flag(std::size_t ch, flag_index flag);
  void               interrupts(std::size_t ch);
  void               warn_once(std::size_t ch, unsupported feature);
  void               check_reach(std::size_t ch, reach_kind kind, popcorn::address at);
  [[nodiscard]] auto or_zero(std::optional<field_ref> field) const -> std::uint32_t;
  [[nodiscard]] auto channel_reg(std::size_t ch, std::string_view reg) const -> std::string;
  [[nodiscard]] auto channel_secure(std::size_t ch) const -> bool;
  [[nodiscard]] auto channel_privileged(std::size_t ch) const -> bool;
  [[nodiscard]] auto transfer(std::size_t ch, std::optional<field_ref> secure) const
      -> popcorn::bus_attrs;
  [[nodiscard]] auto cached(std::size_t ch) -> transfer_cache&;
  void               drop_caches();
  void               rebuild_routes();
  [[nodiscard]] auto busy_channels() const -> std::uint32_t;
  [[nodiscard]] auto privilege_guard(std::uint32_t word, access_ctx const& ctx) const -> bus_guard;
  [[nodiscard]] auto access_guard(std::uint32_t word, access_ctx const& ctx, bool write)
      -> bus_guard;
  [[nodiscard]] auto enabled_lock(std::uint32_t word) const -> std::uint32_t;
  void               raise_illegal(bool raise, initiator by);

  dma_layout const&                                   layout_;
  register_file&                                      regs_;
  std::array<channel_fields, max_channels>            ch_{};
  reg_ref                                             misr_;
  std::array<field_ref, max_channels>                 masked_{};
  core::clock_domain                                  hclk_;
  std::array<bool, 1>                                 unsupported_logged_{};
  bool                                                stopped_clock_logged_{};
  dma_requester_list                                  requesters_;
  std::array<std::uint16_t, requests>                 routes_{};
  bool                                                routes_dirty_{true};
  bool                                                freeze_logged_{};
  std::vector<address_range>                          reach_;
  std::array<std::uint8_t, max_channels>              reach_logged_{};
  reg_ref                                             lock_;
  reg_ref                                             secure_;
  reg_ref                                             privilege_;
  reg_ref                                             secure_misr_;
  std::array<field_ref, max_channels>                 secure_masked_{};
  std::vector<std::pair<std::uint32_t, std::uint8_t>> channel_words_;
  std::optional<std::size_t>                          unit_;
  illegal_event                                       illegal_;
  std::array<transfer_cache, max_channels>            cache_{};
};

template <std::size_t... Ch>
auto channel_entries(
    dma_layout const& layout,
    std::index_sequence<Ch...>,
    std::deque<std::string>& names) -> std::vector<write_entry<gpdma>>
{
  std::vector<write_entry<gpdma>> out;
  auto const add = [&](std::string name, void (gpdma::*handler)(std::uint32_t, std::uint32_t)) {
    names.push_back(std::move(name));
    out.push_back({names.back(), handler});
  };
  (
      [&] {
        if(Ch >= layout.channels)
        {
          return;
        }
        auto const prefix = std::format("{}_C{}", layout.ip, Ch);
        add(prefix + "LBAR", &gpdma::plain_written);
        add(prefix + "FCR", &gpdma::clear_written<Ch>);
        add(prefix + "SR", &gpdma::plain_written);
        add(prefix + "CR", &gpdma::control_written<Ch>);
        add(prefix + "TR1", &gpdma::plain_written);
        add(prefix + "TR2", &gpdma::plain_written);
        add(prefix + "BR1", &gpdma::plain_written);
        add(prefix + "SAR", &gpdma::plain_written);
        add(prefix + "DAR", &gpdma::plain_written);
        add(prefix + "LLR", &gpdma::plain_written);
        if(Ch >= layout.first_2d)
        {
          add(prefix + "TR3", &gpdma::plain_written);
          add(prefix + "BR2", &gpdma::plain_written);
        }
      }(),
      ...);
  names.push_back(std::format("{}_MISR", layout.ip));
  out.push_back({names.back(), &gpdma::plain_written});
  return out;
}

template <dma_layout const& Layout> auto writes() -> std::span<write_entry<gpdma> const>
{
  static std::deque<std::string>               names;
  static std::vector<write_entry<gpdma>> const table =
      channel_entries(Layout, std::make_index_sequence<max_channels>{}, names);
  return table;
}

gpdma::gpdma(
    model_context&                      ctx,
    peripheral_desc const&              desc,
    dma_layout const&                   layout,
    std::span<write_entry<gpdma> const> table)
    : dispatch_model{ctx, desc, layout.ip, table}, layout_{layout}, regs_{ctx.regs},
      misr_{reg(std::format("{}_MISR", layout.ip))}, hclk_{ctx.clock.domain("hclk")},
      lock_{reg(std::format("{}_RCFGLOCKR", layout.ip))},
      secure_{reg(std::format("{}_SECCFGR", layout.ip))},
      privilege_{reg(std::format("{}_PRIVCFGR", layout.ip))},
      secure_misr_{reg(std::format("{}_SMISR", layout.ip))}, unit_{unit_named(ctx.part, desc.name)}
{
  {
    auto const lock_name      = std::format("{}_RCFGLOCKR", layout.ip);
    auto const privilege_name = std::format("{}_PRIVCFGR", layout.ip);
    auto const always         = std::array<write_entry<gpdma>, 2>{
        {{lock_name, &gpdma::lock_written}, {privilege_name, &gpdma::privilege_written}}
    };
    bind(always);
  }
  if(ctx.trustzone)
  {
    auto const secure_name = std::format("{}_SECCFGR", layout.ip);
    auto const masked_name = std::format("{}_SMISR", layout.ip);
    auto const extra       = std::array<write_entry<gpdma>, 2>{
        {{secure_name, &gpdma::security_written}, {masked_name, &gpdma::plain_written}}
    };
    bind(extra);
  }
  if(layout_.srd_only)
  {
    for(auto const& region : ctx.part.regions)
    {
      if(region.name.starts_with(srd_sram_prefix))
      {
        reach_.push_back({region.start, std::uint64_t{region.start} + region.size});
      }
    }
    for(auto const& window : srd_peripheral_windows)
    {
      reach_.push_back(window);
      reach_.push_back({window.start + secure_alias_offset, window.end + secure_alias_offset});
    }
  }
  auto const optional = [&](std::string const& reg, std::string_view name) {
    return layout_.bursts ? std::optional{field(reg, name)} : std::nullopt;
  };
  for(std::size_t ch = 0; ch < layout_.channels; ++ch)
  {
    auto const p            = std::format("{}_C{}", layout_.ip, ch);
    auto&      c            = ch_[ch];
    c.lbar                  = reg(p + "LBAR");
    c.fcr                   = reg(p + "FCR");
    c.sr                    = reg(p + "SR");
    c.cr                    = reg(p + "CR");
    c.tr1                   = reg(p + "TR1");
    c.tr2                   = reg(p + "TR2");
    c.br1                   = reg(p + "BR1");
    c.sar                   = reg(p + "SAR");
    c.dar                   = reg(p + "DAR");
    c.llr                   = reg(p + "LLR");
    c.enable                = field(p + "CR", "EN");
    c.reset                 = field(p + "CR", "RESET");
    c.suspend               = field(p + "CR", "SUSP");
    c.link_step             = field(p + "CR", "LSM");
    c.locked_cr             = field(p + "CR", "PRIO").mask()
                            | c.link_step.mask()
                            | (has_field(p + "CR", "LAP") ? field(p + "CR", "LAP").mask() : 0u);
    c.idle                  = field(p + "SR", "IDLEF");
    c.suspended             = field(p + "SR", "SUSPF");
    c.source_width          = field(p + "TR1", "SDW_LOG2");
    c.source_increment      = field(p + "TR1", "SINC");
    c.source_burst          = optional(p + "TR1", "SBL_1");
    c.destination_width     = field(p + "TR1", "DDW_LOG2");
    c.destination_increment = field(p + "TR1", "DINC");
    c.request               = field(p + "TR2", "REQSEL");
    c.software              = field(p + "TR2", "SWREQ");
    c.event_mode            = field(p + "TR2", "TCEM");
    c.bytes                 = field(p + "BR1", "BNDT");
    c.link_base             = field(p + "LBAR", "LBA");
    c.link_address          = field(p + "LLR", "LA");
    c.update_link           = field(p + "LLR", "ULL");
    c.update_destination    = field(p + "LLR", "UDA");
    c.update_source         = field(p + "LLR", "USA");
    c.update_block          = field(p + "LLR", "UB1");
    c.update_tr2            = field(p + "LLR", "UT2");
    c.update_tr1            = field(p + "LLR", "UT1");
    c.packing               = field(p + "TR1", "PAM");
    c.source_exchange       = optional(p + "TR1", "SBX");
    c.byte_exchange         = optional(p + "TR1", "DBX");
    c.half_exchange         = optional(p + "TR1", "DHX");
    if(ctx.trustzone)
    {
      c.source_secure      = field(p + "TR1", "SSEC");
      c.destination_secure = field(p + "TR1", "DSEC");
    }
    for(std::size_t f = 0; f < flag_names.size(); ++f)
    {
      c.flag[f]             = field(p + "SR", flag_names[f]);
      c.clear[f]            = field(p + "FCR", flag_names[f]);
      c.interrupt_enable[f] = field(p + "CR", enable_names[f]);
    }
    if(ch >= layout_.first_2d)
    {
      c.two_d = two_d_fields{
          .tr3                         = reg(p + "TR3"),
          .br2                         = reg(p + "BR2"),
          .update_tr3                  = field(p + "LLR", "UT3"),
          .update_br2                  = field(p + "LLR", "UB2"),
          .repeat                      = field(p + "BR1", "BRC"),
          .source_decrement            = field(p + "BR1", "SDEC"),
          .destination_decrement       = field(p + "BR1", "DDEC"),
          .block_source_decrement      = field(p + "BR1", "BRSDEC"),
          .block_destination_decrement = field(p + "BR1", "BRDDEC"),
          .source_offset               = field(p + "TR3", "SAO"),
          .destination_offset          = field(p + "TR3", "DAO"),
          .block_source_offset         = field(p + "BR2", "BRSAO"),
          .block_destination_offset    = field(p + "BR2", "BRDAO"),
          .destination_burst           = field(p + "TR1", "DBL_1"),
      };
    }
    c.line             = &irq(std::format("{}_Channel{}_IRQn", desc.name, ch));
    masked_[ch]        = field(std::format("{}_MISR", layout_.ip), std::format("MIS{}", ch));
    secure_masked_[ch] = field(std::format("{}_SMISR", layout_.ip), std::format("MIS{}", ch));
    for(auto const* const at :
        {&c.lbar, &c.fcr, &c.sr, &c.cr, &c.tr1, &c.tr2, &c.br1, &c.sar, &c.dar, &c.llr})
    {
      channel_words_.emplace_back(at->offset, static_cast<std::uint8_t>(ch));
    }
    if(c.two_d)
    {
      channel_words_.emplace_back(c.two_d->tr3.offset, static_cast<std::uint8_t>(ch));
      channel_words_.emplace_back(c.two_d->br2.offset, static_cast<std::uint8_t>(ch));
    }
  }
}

void gpdma::reset(register_file&, reset_kind)
{
  restore_reset_values();
}

auto gpdma::on_write(
    register_file& regs,
    std::uint32_t  offset,
    std::uint8_t   size,
    std::uint32_t  old,
    std::uint32_t  value,
    access_ctx     ctx) -> std::expected<void, bus_error>
{
  routes_dirty_ = true;
  return dispatch_model::on_write(regs, offset, size, old, value, ctx);
}

void gpdma::on_poked(std::uint32_t)
{
  routes_dirty_ = true;
  drop_caches();
}

void gpdma::on_held_write(std::uint32_t offset, access_ctx ctx)
{
  routes_dirty_ = true;
  static_cast<void>(guard(offset & ~3u, ctx, true));
}

void gpdma::on_bus_reset()
{
  auto const                             requests = state_.request;
  std::array<std::uint8_t, max_channels> held{};
  for(std::size_t ch = 0; ch < max_channels; ++ch)
  {
    held[ch] = state_.channel[ch].held;
  }
  restore_reset_values();
  state_.request = requests;
  for(std::size_t ch = 0; ch < max_channels; ++ch)
  {
    state_.channel[ch].held = held[ch];
  }
}

void gpdma::restore_reset_values()
{
  routes_dirty_ = true;
  drop_caches();
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  state_.request = {};
  state_.stale   = {};
  state_.stalled = {};
  for(auto& c : state_.channel)
  {
    ++c.generation;
    c.scheduled         = false;
    c.half_reported     = false;
    c.block_bytes       = 0;
    c.repeat            = 0;
    c.packed            = 0;
    c.packed_bytes      = 0;
    c.destination_beats = 0;
    c.held              = 0;
    c.burst_held        = 0;
    c.reset_kept        = false;
    c.remaining_ps      = 0;
  }
  for(std::size_t ch = 0; ch < layout_.channels; ++ch)
  {
    interrupts(ch);
  }
}

void gpdma::plain_written(std::uint32_t, std::uint32_t)
{}

void gpdma::drop_caches()
{
  cache_ = {};
}

void gpdma::load(std::span<std::byte const> in)
{
  dispatch_model::load(in);
  routes_dirty_ = true;
  drop_caches();
}

auto gpdma::cached(std::size_t ch) -> transfer_cache&
{
  auto& cache = cache_[ch];
  if(not cache.valid)
  {
    cache = {
        .valid       = true,
        .source      = transfer(ch, ch_[ch].source_secure),
        .destination = transfer(ch, ch_[ch].destination_secure)};
  }
  return cache;
}

void gpdma::security_written(std::uint32_t old, std::uint32_t)
{
  drop_caches();
  for(std::size_t ch = 0; ch < layout_.channels; ++ch)
  {
    auto const& c = ch_[ch];
    if(c.source_secure and (old >> ch & 1u) != 0 and not channel_secure(ch))
    {
      update(regs_, *c.source_secure, 0);
      update(regs_, *c.destination_secure, 0);
    }
    interrupts(ch);
  }
}

void gpdma::privilege_written(std::uint32_t, std::uint32_t)
{
  drop_caches();
  for(std::size_t ch = 0; ch < layout_.channels; ++ch)
  {
    interrupts(ch);
  }
}

void gpdma::lock_written(std::uint32_t old, std::uint32_t now)
{
  regs_.poke(lock_.offset, old | now);
}

auto gpdma::secure_word() const -> std::uint32_t
{
  return ctx_.trustzone ? regs_.peek(secure_.offset) : 0;
}

auto gpdma::secure_function() const -> bool
{
  return secure_word() != 0;
}

auto gpdma::channel_secure(std::size_t ch) const -> bool
{
  return (secure_word() >> ch & 1u) != 0;
}

auto gpdma::channel_privileged(std::size_t ch) const -> bool
{
  return (regs_.peek(privilege_.offset) >> ch & 1u) != 0;
}

auto gpdma::transfer(std::size_t ch, std::optional<field_ref> secure) const -> popcorn::bus_attrs
{
  if(not ctx_.trustzone)
  {
    return {.by = initiator::dma, .secure = false, .privileged = channel_privileged(ch)};
  }
  auto const in_secure = channel_secure(ch);
  return {
      .by         = initiator::dma,
      .secure     = in_secure and (not secure or get(regs_, *secure) != 0),
      .privileged = channel_privileged(ch)};
}

auto gpdma::busy_channels() const -> std::uint32_t
{
  std::uint32_t busy = 0;
  for(std::size_t ch = 0; ch < layout_.channels; ++ch)
  {
    if(get(regs_, ch_[ch].enable) != 0)
    {
      busy |= std::uint32_t{1} << ch;
    }
  }
  return busy;
}

void gpdma::raise_illegal(bool raise, initiator by)
{
  if(raise and unit_)
  {
    illegal_.raise(ctx_.peers, *unit_, by);
  }
}

auto gpdma::guard(std::uint32_t word, access_ctx const& ctx, bool write) -> bus_guard
{
  if(not write)
  {
    return access_guard(word, ctx, write);
  }
  return access_guard(word, ctx, write) | bus_guard{.wi = enabled_lock(word)};
}

auto gpdma::enabled_lock(std::uint32_t word) const -> std::uint32_t
{
  auto const found =
      std::ranges::find(channel_words_, word, &std::pair<std::uint32_t, std::uint8_t>::first);
  if(found == channel_words_.end())
  {
    return 0;
  }
  auto const& c = ch_[found->second];
  if(get(regs_, c.enable) == 0 or word == c.fcr.offset or word == c.sr.offset)
  {
    return 0;
  }
  return word == c.cr.offset ? c.locked_cr : ~std::uint32_t{};
}

auto gpdma::access_guard(std::uint32_t word, access_ctx const& ctx, bool write) -> bus_guard
{
  auto const all = ~std::uint32_t{};
  if(not ctx_.trustzone)
  {
    return privilege_guard(word, ctx);
  }
  auto const secure     = regs_.peek(secure_.offset);
  auto const privileged = regs_.peek(privilege_.offset);
  auto const frozen     = regs_.peek(lock_.offset) | busy_channels();
  if(word == secure_.offset)
  {
    raise_illegal(write and not ctx.secure, ctx.by);
    return {.wi = not ctx.secure or not ctx.privileged ? all : frozen};
  }
  if(word == privilege_.offset)
  {
    return {.wi = not ctx.privileged ? all : frozen | (ctx.secure ? 0 : secure)};
  }
  if(word == lock_.offset)
  {
    raise_illegal(write and not ctx.secure, ctx.by);
    return {.wi = ctx.secure and ctx.privileged ? 0 : all};
  }
  auto const hidden_privileged = ctx.privileged ? 0 : privileged;
  if(word == misr_.offset)
  {
    return bus_guard::both(hidden_privileged);
  }
  if(word == secure_misr_.offset)
  {
    raise_illegal(not ctx.secure, ctx.by);
    return bus_guard::both(ctx.secure ? hidden_privileged : all);
  }
  auto const found =
      std::ranges::find(channel_words_, word, &std::pair<std::uint32_t, std::uint8_t>::first);
  if(found == channel_words_.end())
  {
    return {};
  }
  auto const ch = found->second;
  if(not ctx.secure and (secure >> ch & 1u) != 0)
  {
    raise_illegal(true, ctx.by);
    return bus_guard::both(all);
  }
  if(not ctx.privileged and (privileged >> ch & 1u) != 0)
  {
    return bus_guard::both(all);
  }
  auto const& c = ch_[ch];
  if(c.source_secure and word == c.tr1.offset and ((secure >> ch & 1u) == 0 or not ctx.secure))
  {
    return bus_guard::both(c.source_secure->mask() | c.destination_secure->mask());
  }
  return {};
}

auto gpdma::privilege_guard(std::uint32_t word, access_ctx const& ctx) const -> bus_guard
{
  auto const all = ~std::uint32_t{};
  if(word == lock_.offset)
  {
    return bus_guard::both(all);
  }
  if(word == privilege_.offset)
  {
    return {.wi = ctx.privileged ? busy_channels() : all};
  }
  auto const hidden = ctx.privileged ? 0 : regs_.peek(privilege_.offset);
  if(word == misr_.offset)
  {
    return bus_guard::both(hidden);
  }
  auto const found =
      std::ranges::find(channel_words_, word, &std::pair<std::uint32_t, std::uint8_t>::first);
  if(found != channel_words_.end() and (hidden >> found->second & 1u) != 0)
  {
    return bus_guard::both(all);
  }
  return {};
}

auto gpdma::or_zero(std::optional<field_ref> field) const -> std::uint32_t
{
  return field ? get(regs_, *field) : 0;
}

auto gpdma::channel_reg(std::size_t ch, std::string_view reg) const -> std::string
{
  return std::format("{}_C{}{}", layout_.ip, ch, reg);
}

auto gpdma::active(std::size_t ch) const -> bool
{
  auto const& c = ch_[ch];
  return get(regs_, c.enable) != 0 and get(regs_, c.suspend) == 0;
}

auto gpdma::wants_burst(std::size_t ch) const -> bool
{
  auto const& c = ch_[ch];
  if(not active(ch) or get(regs_, c.bytes) == 0)
  {
    return false;
  }
  auto const request = get(regs_, c.request);
  return get(regs_, c.software) != 0
      or (state_.request[request] != 0 and state_.stalled[request] == 0)
      or state_.stale[request] != 0;
}

auto gpdma::serving(std::uint32_t request) -> bool
{
  if(routes_dirty_)
  {
    rebuild_routes();
  }
  for(auto routed = routes_[request]; routed != 0; routed &= routed - 1)
  {
    auto const ch = static_cast<std::size_t>(std::countr_zero(routed));
    if(active(ch) and get(regs_, ch_[ch].bytes) != 0)
    {
      return true;
    }
  }
  return false;
}

auto gpdma::valid(std::size_t ch) const -> bool
{
  auto const& c     = ch_[ch];
  auto const  bytes = get(regs_, c.bytes);
  auto const  sw    = std::uint32_t{1} << get(regs_, c.source_width);
  auto const  dw    = std::uint32_t{1} << get(regs_, c.destination_width);
  if(bytes == 0 and get(regs_, c.update_block) == 0)
  {
    return false;
  }
  auto const widths  = get(regs_, c.source_width) < 3 and get(regs_, c.destination_width) < 3;
  auto const packing = sw != dw and (get(regs_, c.packing) & 2u) != 0;
  auto const whole   = bytes % sw == 0 and (not packing or bytes % dw == 0);
  auto const source  = regs_.peek(c.sar.offset) % sw == 0;
  auto const target  = regs_.peek(c.dar.offset) % dw == 0;
  auto const offsets = not c.two_d
                    or (get(regs_, c.two_d->source_offset) % sw == 0
                        and get(regs_, c.two_d->block_source_offset) % sw == 0
                        and get(regs_, c.two_d->destination_offset) % dw == 0
                        and get(regs_, c.two_d->block_destination_offset) % dw == 0);
  return widths and whole and source and target and offsets;
}

void gpdma::warn_once(std::size_t ch, unsupported feature)
{
  constexpr std::array<std::string_view, 1> names{"link step mode"};
  auto const                                what = names[std::to_underlying(feature)];
  if(not std::exchange(unsupported_logged_[std::to_underlying(feature)], true))
  {
    warn(
        channel_reg(ch, "CR"),
        std::format("channel {} uses {}, not modelled: it runs to completion", ch, what));
  }
}

void gpdma::check_reach(std::size_t ch, reach_kind kind, popcorn::address at)
{
  if(not layout_.srd_only or std::ranges::any_of(reach_, [&](address_range const& r) {
       return at >= r.start and at < r.end;
     }))
  {
    return;
  }
  constexpr std::array<std::string_view, 3> names{"source", "destination", "linked-list"};
  auto const                                bit  = std::uint8_t(1u << std::to_underlying(kind));
  auto const                                what = names[std::to_underlying(kind)];
  if(not(reach_logged_[ch] & bit))
  {
    reach_logged_[ch] |= bit;
    warn(
        channel_reg(ch, "CR"),
        std::format(
            "channel {} {} address {:#010x} is outside SRAM4 and the SRD peripherals, which "
            "LPDMA1 does not reach: the transfer goes on",
            ch, what, at));
  }
  if(ctx_.strict_peripherals)
  {
    throw model_error(std::string{desc_.name}, channel_reg(ch, "CR"), 0);
  }
}

void gpdma::start(std::size_t ch)
{
  auto& c = ch_[ch];
  auto& s = state_.channel[ch];
  if(not valid(ch))
  {
    finish(ch, user_error);
    return;
  }
  if(get(regs_, c.link_step) != 0)
  {
    warn_once(ch, unsupported::link_step);
  }
  if(get(regs_, c.bytes) == 0 and get(regs_, c.suspend) != 0)
  {
    return;
  }
  update(regs_, c.idle, 0);
  cache_[ch] = {};
  if(get(regs_, c.bytes) == 0)
  {
    auto const mode = get(regs_, c.event_mode);
    if(not link(ch))
    {
      return;
    }
    if(mode == 2)
    {
      raise_flag(ch, transfer_complete);
    }
  }
  latch(ch);
  s.half_reported     = false;
  s.packed            = 0;
  s.packed_bytes      = 0;
  s.destination_beats = 0;
  schedule(ch, ctx_.clock.time().ps);
}

void gpdma::schedule(std::size_t ch, std::uint64_t base_ps)
{
  auto& s = state_.channel[ch];
  if(s.scheduled or s.held != 0 or not wants_burst(ch))
  {
    return;
  }
  auto const hz = ctx_.clock.hz(hclk_);
  if(hz == 0)
  {
    if(not std::exchange(stopped_clock_logged_, true))
    {
      warn(channel_reg(ch, "CR"), "HCLK is stopped: the transfer waits");
    }
    return;
  }
  constexpr std::uint64_t latency_cycles = 4;
  auto const              ps             = latency_cycles * ps_per_second / hz;
  s.scheduled                            = true;
  s.due_ps                               = base_ps + ps;
  ctx_.events.schedule_at(
      vtime{s.due_ps}, burst_done, (static_cast<std::uint64_t>(ch) << 32) | s.generation,
      ctx_.clock);
}

void gpdma::on_event(std::uint32_t kind, std::uint64_t payload)
{
  auto const ch = static_cast<std::size_t>(payload >> 32);
  if(kind != burst_done
     or ch >= layout_.channels
     or static_cast<std::uint32_t>(payload) != state_.channel[ch].generation)
  {
    return;
  }
  state_.channel[ch].scheduled = false;
  if(wants_burst(ch))
  {
    burst(ch);
  }
}

auto gpdma::deliver(std::size_t ch, std::uint32_t value) -> bool
{
  auto&      c           = ch_[ch];
  auto const dw          = static_cast<std::uint8_t>(1u << get(regs_, c.destination_width));
  auto const destination = regs_.peek(c.dar.offset);
  check_reach(ch, reach_kind::destination, destination);
  auto const bytes  = or_zero(c.byte_exchange) != 0;
  auto const halves = or_zero(c.half_exchange) != 0;
  auto const data   = exchange_destination(value, dw, bytes, halves);
  auto&      cache  = cached(ch);
  if(not ctx_.services.write(destination, dw, data, cache.destination, cache.destination_grant))
  {
    return false;
  }
  if(get(regs_, c.destination_increment) != 0)
  {
    regs_.poke(c.dar.offset, destination + dw);
  }
  if(c.two_d)
  {
    auto& s = state_.channel[ch];
    if(++s.destination_beats > get(regs_, c.two_d->destination_burst))
    {
      s.destination_beats = 0;
      offset(c.two_d->destination_offset, c.two_d->destination_decrement, c.dar);
    }
  }
  return true;
}

auto gpdma::convert(std::size_t ch, std::uint32_t value) -> bool
{
  auto&      c      = ch_[ch];
  auto&      s      = state_.channel[ch];
  auto const sw     = static_cast<std::uint8_t>(1u << get(regs_, c.source_width));
  auto const dw     = static_cast<std::uint8_t>(1u << get(regs_, c.destination_width));
  auto const pam    = get(regs_, c.packing);
  auto const source = exchange_source(value, sw, or_zero(c.source_exchange) != 0);
  if(sw == dw or (pam & 2u) == 0)
  {
    return deliver(ch, resize(source, sw, dw, pam));
  }
  if(dw < sw)
  {
    for(std::uint32_t at = 0; at < sw; at += dw)
    {
      if(not deliver(ch, (source >> (8u * at)) & data_mask(dw)))
      {
        return false;
      }
    }
    return true;
  }
  s.packed |= (source & data_mask(sw)) << (8u * s.packed_bytes);
  s.packed_bytes = static_cast<std::uint8_t>(s.packed_bytes + sw);
  if(s.packed_bytes < dw)
  {
    return true;
  }
  auto const packed = std::exchange(s.packed, 0);
  s.packed_bytes    = 0;
  return deliver(ch, packed);
}

void gpdma::burst(std::size_t ch)
{
  auto&         c        = ch_[ch];
  auto&         s        = state_.channel[ch];
  auto const    base     = s.due_ps;
  auto const    sw       = static_cast<std::uint8_t>(1u << get(regs_, c.source_width));
  auto const    beats    = or_zero(c.source_burst) + 1;
  auto const    request  = get(regs_, c.request);
  auto const    by_level = state_.request[request] != 0 and state_.stalled[request] == 0;
  std::uint32_t beat     = 0;
  for(; beat < beats and get(regs_, c.bytes) != 0; ++beat)
  {
    auto const source = regs_.peek(c.sar.offset);
    check_reach(ch, reach_kind::source, source);
    auto&      cache = cached(ch);
    auto const value = ctx_.services.read(source, sw, cache.source, cache.source_grant);
    if(not value or not convert(ch, *value))
    {
      finish(ch, data_error);
      return;
    }
    if(get(regs_, c.source_increment) != 0)
    {
      regs_.poke(c.sar.offset, source + sw);
    }
    update(regs_, c.bytes, get(regs_, c.bytes) - sw);
  }
  if(get(regs_, c.software) == 0)
  {
    if(not by_level)
    {
      state_.stale[request] = 0;
    }
    for(auto* const requester : requesters_.acknowledging(ctx_.peers, *this, request))
    {
      requester->acknowledged(*this, request);
    }
  }
  if(c.two_d and beat == beats)
  {
    offset(c.two_d->source_offset, c.two_d->source_decrement, c.sar);
  }
  auto const mode = get(regs_, c.event_mode);
  auto const last = regs_.peek(c.llr.offset) == 0;
  auto const half = c.two_d ? mode == 0 : mode < 3 or last;
  if(half and not s.half_reported and get(regs_, c.bytes) * 2 <= s.block_bytes)
  {
    s.half_reported = true;
    raise_flag(ch, half_transfer);
  }
  if(get(regs_, c.bytes) == 0)
  {
    block_done(ch, base);
    return;
  }
  schedule(ch, base);
}

void gpdma::block_done(std::size_t ch, std::uint64_t base_ps)
{
  auto&      c    = ch_[ch];
  auto&      s    = state_.channel[ch];
  auto const mode = get(regs_, c.event_mode);
  if(c.two_d and repeat_block(ch, mode, base_ps))
  {
    return;
  }
  if(regs_.peek(c.llr.offset) == 0)
  {
    finish(ch, transfer_complete);
    return;
  }
  if(mode < 2)
  {
    raise_flag(ch, transfer_complete);
  }
  if(not link(ch))
  {
    return;
  }
  if(mode == 2)
  {
    raise_flag(ch, transfer_complete);
  }
  latch(ch);
  s.half_reported = false;
  schedule(ch, base_ps);
}

auto gpdma::repeat_block(std::size_t ch, std::uint32_t mode, std::uint64_t base_ps) -> bool
{
  auto const& c = ch_[ch];
  auto&       s = state_.channel[ch];
  block_offsets(ch);
  two_d_half(ch, mode);
  auto const left = get(regs_, c.two_d->repeat);
  if(left == 0)
  {
    return false;
  }
  update(regs_, c.two_d->repeat, left - 1);
  update(regs_, c.bytes, s.block_bytes);
  if(mode == 0)
  {
    s.half_reported = false;
    raise_flag(ch, transfer_complete);
  }
  schedule(ch, base_ps);
  return true;
}

void gpdma::offset(field_ref amount, field_ref decrement, reg_ref target)
{
  auto const value = get(regs_, amount);
  auto const now   = regs_.peek(target.offset);
  regs_.poke(target.offset, get(regs_, decrement) != 0 ? now - value : now + value);
}

void gpdma::block_offsets(std::size_t ch)
{
  auto const& d                        = *ch_[ch].two_d;
  state_.channel[ch].destination_beats = 0;
  offset(d.block_source_offset, d.block_source_decrement, ch_[ch].sar);
  offset(d.block_destination_offset, d.block_destination_decrement, ch_[ch].dar);
}

void gpdma::two_d_half(std::size_t ch, std::uint32_t mode)
{
  auto& s = state_.channel[ch];
  if(mode == 0 or (mode == 3 and regs_.peek(ch_[ch].llr.offset) != 0) or s.half_reported)
  {
    return;
  }
  auto const done = s.repeat - get(regs_, ch_[ch].two_d->repeat) + 1;
  if(done >= (s.repeat + 2u) / 2)
  {
    s.half_reported = true;
    raise_flag(ch, half_transfer);
  }
}

void gpdma::latch(std::size_t ch)
{
  auto const& c = ch_[ch];
  auto&       s = state_.channel[ch];
  s.block_bytes = get(regs_, c.bytes);
  s.repeat      = c.two_d ? static_cast<std::uint16_t>(get(regs_, c.two_d->repeat)) : 0;
}

auto gpdma::link(std::size_t ch) -> bool
{
  auto&      c    = ch_[ch];
  auto&      s    = state_.channel[ch];
  auto const llr  = regs_.peek(c.llr.offset);
  auto const base = get(regs_, c.link_base) << 16;
  auto       at   = static_cast<popcorn::address>(base | c.link_address.of(llr) << 2);
  auto const load = [&](field_ref const& update_bit, reg_ref const& target) {
    if(update_bit.of(llr) == 0)
    {
      return true;
    }
    check_reach(ch, reach_kind::link, at);
    auto const word = ctx_.services.read(at, 4, transfer(ch, std::nullopt));
    if(not word)
    {
      return false;
    }
    auto stored = *word;
    if(&target == &c.tr1 and c.source_secure and not channel_secure(ch))
    {
      auto const kept = c.source_secure->mask() | c.destination_secure->mask();
      stored          = (stored & ~kept) | (regs_.peek(c.tr1.offset) & kept);
    }
    regs_.poke(target.offset, stored);
    at += 4;
    return true;
  };
  auto const two_d = [&] {
    return not c.two_d
        or (load(c.two_d->update_tr3, c.two_d->tr3) and load(c.two_d->update_br2, c.two_d->br2));
  };
  auto const loaded = load(c.update_tr1, c.tr1)
                  and load(c.update_tr2, c.tr2)
                  and load(c.update_block, c.br1)
                  and load(c.update_source, c.sar)
                  and load(c.update_destination, c.dar)
                  and two_d()
                  and load(c.update_link, c.llr);
  routes_dirty_ = true;
  if(c.update_tr1.of(llr) != 0)
  {
    cache_[ch] = {};
  }
  if(not loaded)
  {
    finish(ch, link_error);
    return false;
  }
  if(c.update_block.of(llr) == 0)
  {
    update(regs_, c.bytes, s.block_bytes);
    if(c.two_d)
    {
      update(regs_, c.two_d->repeat, s.repeat);
    }
  }
  if(not valid(ch))
  {
    finish(ch, user_error);
    return false;
  }
  return true;
}

void gpdma::finish(std::size_t ch, flag_index flag)
{
  auto& c = ch_[ch];
  auto& s = state_.channel[ch];
  ++s.generation;
  s.scheduled  = false;
  s.reset_kept = false;
  update(regs_, c.enable, 0);
  update(regs_, c.idle, 1);
  raise_flag(ch, flag);
  if(flag != transfer_complete or get(regs_, c.software) != 0)
  {
    return;
  }
  auto const request = get(regs_, c.request);
  for(auto* const requester : requesters_.resolve(ctx_.peers))
  {
    requester->transfer_completed(*this, request);
  }
}

void gpdma::raise_flag(std::size_t ch, flag_index flag)
{
  update(regs_, ch_[ch].flag[flag], 1);
  interrupts(ch);
}

void gpdma::interrupts(std::size_t ch)
{
  auto const& c     = ch_[ch];
  bool        level = false;
  for(std::size_t f = 0; f < c.flag.size(); ++f)
  {
    level = level or (get(regs_, c.flag[f]) != 0 and get(regs_, c.interrupt_enable[f]) != 0);
  }
  auto const secure = channel_secure(ch);
  update(regs_, masked_[ch], level and not secure ? 1 : 0);
  if(ctx_.trustzone)
  {
    update(regs_, secure_masked_[ch], level and secure ? 1 : 0);
  }
  if(level)
  {
    c.line->raise();
  }
  else
  {
    c.line->lower();
  }
}

void gpdma::suspend_channel(std::size_t ch)
{
  auto& s = state_.channel[ch];
  ++s.generation;
  s.scheduled = false;
  update(regs_, ch_[ch].idle, 1);
  raise_flag(ch, suspended_flag);
}

void gpdma::reset_channel(std::size_t ch)
{
  auto& c = ch_[ch];
  auto& s = state_.channel[ch];
  ++s.generation;
  s.scheduled  = false;
  s.reset_kept = false;
  auto word    = regs_.peek(c.cr.offset);
  word         = c.reset.with(word, 0);
  word         = c.enable.with(word, 0);
  word         = c.suspend.with(word, 0);
  regs_.poke(c.cr.offset, word);
  update(regs_, c.idle, 1);
  interrupts(ch);
}

template <std::size_t Ch> void gpdma::control_written(std::uint32_t old, std::uint32_t now)
{
  auto&      c     = ch_[Ch];
  auto&      s     = state_.channel[Ch];
  auto const live  = c.enable.of(old) != 0;
  auto const reset = c.reset.of(now) != 0;
  if(reset and (not live or c.suspend.of(old) != 0))
  {
    reset_channel(Ch);
    return;
  }
  if(not live)
  {
    s.reset_kept = false;
  }
  now = c.reset.with(now, 0);
  if(live)
  {
    now = c.enable.with(now, 1);
  }
  regs_.poke(c.cr.offset, now);
  auto const is_on         = c.enable.of(now) != 0;
  auto const was_suspended = c.suspend.of(old) != 0;
  auto const is_suspended  = c.suspend.of(now) != 0;
  if(is_suspended and not was_suspended and live)
  {
    suspend_channel(Ch);
  }
  else if(was_suspended and not is_suspended and is_on)
  {
    if(get(regs_, c.bytes) == 0)
    {
      start(Ch);
    }
    else
    {
      update(regs_, c.idle, 0);
      schedule(Ch, ctx_.clock.time().ps);
    }
  }
  if(is_on and not live)
  {
    start(Ch);
    if(is_suspended and get(regs_, c.enable) != 0)
    {
      suspend_channel(Ch);
    }
  }
  s.reset_kept = s.reset_kept or reset;
  if(s.reset_kept and is_suspended and get(regs_, c.enable) != 0)
  {
    reset_channel(Ch);
    return;
  }
  interrupts(Ch);
}

template <std::size_t Ch> void gpdma::clear_written(std::uint32_t, std::uint32_t now)
{
  auto& c = ch_[Ch];
  for(std::size_t f = 0; f < c.flag.size(); ++f)
  {
    if(c.clear[f].of(now) != 0)
    {
      update(regs_, c.flag[f], 0);
    }
  }
  regs_.poke(c.fcr.offset, 0);
  interrupts(Ch);
}

auto gpdma::request_of(std::string_view signal) const -> std::optional<std::uint32_t>
{
  auto const found = std::ranges::find(layout_.requests, signal, &gpdma_request::signal);
  if(found == layout_.requests.end())
  {
    return std::nullopt;
  }
  return found->request;
}

void gpdma::on_core_hold(bool held)
{
  auto const now = ctx_.clock.time().ps;
  if(held)
  {
    std::array<bool, max_channels> frozen{};
    for(std::size_t ch = 0; ch < layout_.channels; ++ch)
    {
      frozen[ch] = debug_frozen(freeze_logged_, layout_.freeze_unit(desc_.name, layout_.ip, ch));
    }
    for(std::size_t ch = 0; ch < layout_.channels; ++ch)
    {
      auto& s = state_.channel[ch];
      if(not frozen[ch] or s.held != 0)
      {
        continue;
      }
      if(s.scheduled and s.due_ps <= now)
      {
        on_event(burst_done, (static_cast<std::uint64_t>(ch) << 32) | s.generation);
      }
      s.burst_held   = s.scheduled ? 1 : 0;
      s.remaining_ps = s.scheduled and s.due_ps > now ? s.due_ps - now : 0;
      s.scheduled    = false;
      s.held         = 1;
      ++s.generation;
    }
    return;
  }
  for(std::size_t ch = 0; ch < layout_.channels; ++ch)
  {
    auto& s = state_.channel[ch];
    if(s.held == 0)
    {
      continue;
    }
    s.held = 0;
    if(std::exchange(s.burst_held, 0) != 0)
    {
      s.scheduled = true;
      s.due_ps    = now + std::exchange(s.remaining_ps, 0);
      ctx_.events.schedule_at(
          vtime{s.due_ps}, burst_done, (static_cast<std::uint64_t>(ch) << 32) | s.generation,
          ctx_.clock);
    }
    else
    {
      schedule(ch, now);
    }
  }
}

void gpdma::on_request(std::uint32_t request, bool level)
{
  if(request >= requests)
  {
    return;
  }
  state_.request[request] = level ? 1 : 0;
  if(not level)
  {
    return;
  }
  if(routes_dirty_)
  {
    rebuild_routes();
  }
  for(auto routed = routes_[request]; routed != 0; routed &= routed - 1)
  {
    schedule(static_cast<std::size_t>(std::countr_zero(routed)), ctx_.clock.time().ps);
  }
}

void gpdma::on_request_event(std::uint32_t request, request_event event)
{
  if(request >= requests)
  {
    return;
  }
  auto const level = state_.request[request] != 0;
  switch(event)
  {
    case request_event::loaded:
      state_.stalled[request] = 0;
      break;
    case request_event::read_by_cpu:
      if(layout_.stale_request and level and state_.stalled[request] == 0 and not serving(request))
      {
        state_.stale[request] = 1;
      }
      break;
    case request_event::dropped:
      state_.stale[request] = 0;
      if(layout_.request_stall and level and not serving(request))
      {
        state_.stalled[request] = 1;
      }
      break;
    case request_event::cleared:
      state_.stale[request]   = 0;
      state_.stalled[request] = 0;
      break;
  }
}

void gpdma::rebuild_routes()
{
  routes_.fill(0);
  for(std::size_t ch = 0; ch < layout_.channels; ++ch)
  {
    if(get(regs_, ch_[ch].software) == 0)
    {
      if(auto const request = get(regs_, ch_[ch].request); request < requests)
      {
        routes_[request] = static_cast<std::uint16_t>(routes_[request] | (1u << ch));
      }
    }
  }
  routes_dirty_ = false;
}
}

auto gpdma_factory() -> model_factory
{
  return [](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<gpdma>(ctx, desc, gpdma_layout, writes<gpdma_layout>());
  };
}

auto gpdma_h5_factory() -> model_factory
{
  return [](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<gpdma>(ctx, desc, h5_gpdma_layout, writes<h5_gpdma_layout>());
  };
}

auto lpdma_factory() -> model_factory
{
  return [](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<gpdma>(ctx, desc, lpdma_layout, writes<lpdma_layout>());
  };
}

namespace
{
constexpr auto gpdma_table = std::to_array<builtin>({
    row_of<^^gpdma_factory>(
        {.ip = "GPDMA", .ip_version_glob = "STM32U5_dma3_*", .families = family::u5}),
    row_of<^^gpdma_h5_factory>(
        {.ip = "GPDMA", .ip_version_glob = "*STM32H5_dma3_*", .families = family::h5}),
    row_of<^^lpdma_factory>(
        {.ip = "LPDMA", .ip_version_glob = "STM32U5_dma3_*", .families = family::u5}),
});
}

auto gpdma_rows() -> std::span<builtin const>
{
  return gpdma_table;
}
}
