#include "ecc_code.hpp"
#include "ecc_shadow.hpp"
#include "flash_option.hpp"
#include "memory_alias.hpp"
#include "model_base.hpp"
#include "ramcfg_rows.hpp"
#include "secure_config.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/periph/firewall.hpp>
#include <popcorn/periph/stm32/ramcfg.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <meta>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace popcorn::periph::stm32
{
namespace
{
constexpr std::size_t   groups            = 5;
constexpr std::uint32_t option_read       = groups + 1;
constexpr std::uint32_t settle_end        = option_read + 1;
constexpr std::uint32_t page_bytes        = 0x400;
constexpr std::size_t   max_quiet_entries = 4096;
constexpr std::uint32_t page_words        = page_bytes / 4;

using entry_records               = std::vector<std::byte>;
constexpr std::size_t entry_bytes = 10;

auto entry_count(entry_records const& records) -> std::size_t
{
  return records.size() / entry_bytes;
}

auto entry_at(entry_records const& records, std::size_t index) -> ecc::entry
{
  ecc::entry  one;
  auto const* at = records.data() + entry_bytes * index;
  std::memcpy(&one.word, at, 4);
  std::memcpy(&one.raw, at + 4, 4);
  std::memcpy(&one.stored, at + 8, 1);
  std::memcpy(&one.kind, at + 9, 1);
  return one;
}

auto entry_word(entry_records const& records, std::size_t index) -> std::uint32_t
{
  std::uint32_t word = 0;
  std::memcpy(&word, records.data() + entry_bytes * index, 4);
  return word;
}

auto entry_live(entry_records const& records, std::size_t index) -> bool
{
  std::uint8_t kind = 0;
  std::memcpy(&kind, records.data() + entry_bytes * index + 9, 1);
  return kind != 0;
}

void kill_entry(entry_records& records, std::size_t index)
{
  constexpr std::uint8_t none = 0;
  std::memcpy(records.data() + entry_bytes * index + 9, &none, 1);
}

auto entry_from(entry_records const& records, std::uint32_t word) -> std::size_t
{
  std::size_t low  = 0;
  std::size_t high = entry_count(records);
  while(low < high)
  {
    auto const middle = low + (high - low) / 2;
    if(entry_word(records, middle) < word)
    {
      low = middle + 1;
    }
    else
    {
      high = middle;
    }
  }
  return low;
}

void store_entry(std::byte* at, ecc::entry const& one)
{
  std::memcpy(at, &one.word, 4);
  std::memcpy(at + 4, &one.raw, 4);
  std::memcpy(at + 8, &one.stored, 1);
  std::memcpy(at + 9, &one.kind, 1);
}

void append_entry(entry_records& records, ecc::entry const& one)
{
  auto const end = records.size();
  records.resize(end + entry_bytes);
  store_entry(records.data() + end, one);
}

void insert_entry(entry_records& records, std::size_t index, ecc::entry const& one)
{
  records.insert(
      records.begin() + static_cast<std::ptrdiff_t>(entry_bytes * index), entry_bytes, std::byte{});
  store_entry(records.data() + entry_bytes * index, one);
}

constexpr auto system_reset(reset_kind kind) -> bool
{
  switch(kind)
  {
    case reset_kind::pin:
    case reset_kind::software:
    case reset_kind::watchdog:
    case reset_kind::window_watchdog:
    case reset_kind::low_power:
    case reset_kind::option_load:
      return true;
    case reset_kind::power_on:
    case reset_kind::brown_out:
    case reset_kind::peripheral:
      return false;
  }
  return false;
}

enum class lock : std::uint8_t
{
  locked,
  half,
  open,
};

struct ramcfg_state
{
  std::uint64_t                                  generation{};
  std::uint8_t                                   system_reset{};
  std::array<std::uint8_t, groups + 1>           ecc_lock{};
  std::array<std::uint8_t, groups + 1>           erase_lock{};
  std::array<std::uint64_t, groups + 1>          erase_event{};
  std::array<std::vector<std::byte>, groups + 1> check{};
  std::array<entry_records, groups + 1>          entries{};
  std::array<std::uint64_t, groups + 1>          erase_end{};
  std::array<std::uint64_t, groups + 1>          settle_until{};
  std::array<std::uint8_t, groups + 1>           block_live{};

  friend auto operator==(ramcfg_state const&, ramcfg_state const&) -> bool = default;
};

struct group_refs
{
  bool                       present{};
  std::string_view           name;
  bool                       ecc{};
  bool                       write_protect{};
  reg_ref                    control;
  reg_ref                    enable;
  reg_ref                    status;
  reg_ref                    single;
  reg_ref                    dual;
  reg_ref                    clear;
  reg_ref                    protect1;
  reg_ref                    protect2;
  reg_ref                    ecc_key;
  reg_ref                    erase_key;
  field_ref                  ecce;
  field_ref                  ale;
  field_ref                  sramer;
  field_ref                  seie;
  field_ref                  deie;
  field_ref                  eccnmi;
  field_ref                  sedc;
  field_ref                  ded;
  field_ref                  busy;
  address                    erase_start{};
  std::size_t                erase_bytes{};
  std::size_t                ecc_bytes{};
  address                    storage_start{};
  std::size_t                storage_bytes{};
  bool                       check_visible{};
  ecc_enable_after_erase     after_erase{};
  std::optional<option_bits> ecc_option;
  std::optional<option_bits> reset_option;
};

/**
 * @brief RAMCFG of the STM32U5, RM0456 section 6, and of the STM32H5, RM0481 section 6. Each SRAM
 *        has a `MxCR` group at 0x40 * (x - 1). `ECCE` clears only after the key sequence 0xAE then
 *        0x75 in `MxECCKEYR`, and a software `ECCE` set is always taken. After a system reset
 *        `ECCE` of an SRAM whose FLASH ECC option bit (`SRAM2_ECC`, `SRAM3_ECC`, `BKPRAM_ECC`)
 *        reads 0 is set, the delivery value 1 leaves it clear, and the same holds after the RCC
 *        `RAMCFGRST` reset and a power-on, inferred. An SRAM without ECC reads `ECCE` and `ALE` as
 *        0. `SRAMER` takes a 1 only after 0xCA then 0x53 in `MxERKEYR`, then the erase sets
 *        `SRAMER` and `SRAMBUSY`, zeroes the whole SRAM at once and ends after one HCLK cycle per
 *        32-bit word at the HCLK of the write, not re-timed by a clock change during the erase,
 *        which clears both bits and locks the key again. A second request during the erase changes
 *        nothing. A wrong key, and any key written after the sequence completed, locks the register
 *        again, inferred from the manual note "Writing a wrong key reactivates the write
 *        protection". The key registers read 0, inferred. A reset cancels a running erase and
 *        clears both bits, the zeroing is done. An option bit `SRAM2_RST`, `SRAM1345_RST` (STM32U5)
 *        or `SRAM13_RST` (STM32H5) of 0 makes every system reset zero its SRAMs and set `SRAMBUSY`
 *        for the same time, inferred. `IER.ECCNMI` is set by software and cleared by a reset only.
 *        `SEDC` and `DED` are flags that `MxICR` clears by a write of 1 to `CSEDC` and `CDED`, and
 *        `ICR` reads the two flags. Clearing `ECCE` takes one check byte per covered word from
 *        memory as it stands, and a write while `ECCE` is clear leaves the check bytes. Setting
 *        `ECCE` decodes each word against its check byte: a syndrome equal to the column of a data
 *        bit is a single error and memory takes the corrected word, any other odd syndrome is a
 *        single error with the word raw, and a non-zero even syndrome a double error with the word
 *        raw. Each makes an error entry for the word. Clearing `ECCE` writes back the raw word of
 *        each entry whose word still holds what the decode left, and keeps its stored check byte.
 *        An error survives every reset as its raw word and stored check byte, and the next `ECCE`
 *        set rebuilds its entry. A reset clears `ECCE` and the entries. The erase of `SRAMER` or
 *        of an option bit clears the errors. While `ECCE` is set a CPU or DMA read
 *        of an entry word reports its error and returns the corrected word for a correctable
 *        single error, the raw word otherwise, with no BusFault. The entry stays, so the next read
 *        reports it again. A word write drops the entry, and a byte or halfword write reads the
 *        word, reports a double error, then drops the entry. An access through the Secure alias
 *        reaches the entry of its physical word, and no DMA grant covers an entry word. The test
 *        hook raise_ecc_error of ecc_error_injector reports an error as such a read does, and does
 *        nothing while `ECCE` of the SRAM is clear, as a silicon read returns the raw value then.
 *        The hook inject_ecc_error makes an entry as the decode at an `ECCE` set does. A report
 *        sets `SEDC` for a single error only with `SEIE` set and no `SEDC` set, and `DED` for a
 *        double error only with `DEIE` or `ECCNMI` set and no `DED` set. `SEAR` and `DEAR` latch
 *        the bus address of the word as the access issued it, word aligned, only with `ALE` set
 *        when the flag sets.
 *        The maskable interrupt `RAMCFG_IRQn` is the OR over the SRAMs of `SEIE & SEDC` and of
 *        `DEIE & !ECCNMI & DED`, and `ECCNMI & DED` raises the non-maskable interrupt. The write
 *        protection words `WPR1` and `WPR2` only gain bits, a write ORs in and a write of 0 clears
 *        nothing, and need no key. Bit y protects the 1 KB page y of SRAM2, `WPR1` pages 0 to 31
 *        and `WPR2` pages 32 to 63. The model is a bus firewall after the FLASH or GTZC one: a CPU
 *        write of any size to a protected page, privileged or not, is a precise BusFault with the
 *        address in `BFAR` and the page unchanged, a GPDMA write fails with `DTEF`, a read is
 *        served, and the erase zeroes protected pages. A write through the Secure alias of SRAM2 is
 *        judged at the page it reaches, inferred. A debugger write through the unfiltered memory
 *        view lands, a filtered view write is refused as a CPU write. Every reset kind and the RCC
 *        reset clear every register and the key locks, and lower the lines. The registers `M6*`
 *        and `M7*`, the SRAM5 and SRAM6 of the STM32U5, stay plain storage.
 *        ECC covers the first 256 KB of SRAM3 and its last 64 KB hold the check bytes: on the
 *        STM32U575 and U585 the block at 0x200B0000 after 192 KB without ECC, on the STM32H562,
 *        H563 and H573 the block at 0x20090000 right after the ECC range. While `ECCE` of SRAM3 is
 *        clear the block reads and writes as RAM. On the STM32U5 it holds the check bytes of SRAM3
 *        then, byte i for data word i: clearing `ECCE` writes them there, setting `ECCE` after a
 *        clear wrote them decodes each word against the byte the block holds, inferred, and a
 *        firmware write to the block changes the check byte it reaches. On the STM32H5 the check
 *        bytes stay hidden and the block keeps what was written to it, inferred. While `ECCE` is
 *        set a CPU read or write of the block is a precise BusFault with the address in `BFAR`, an
 *        instruction fetch from it a BusFault, inferred, and a DMA access fails with a transfer
 *        error. On the STM32H5 a CPU write into the ECC range of SRAM3 raises `ModelError` after
 *        one warning, with or without strict_peripherals, while `ECCE` was set less than 100000
 *        HCLK cycles after the end of a `SRAMER` erase of SRAM3, from the set until 100000 HCLK
 *        cycles later, a CPU or DMA read of any RAMCFG register or an `ECCE` clear, the 100000
 *        cycle lengths and the ends inferred.
 *
 * @limits ramcfg RAMCFG
 *
 * @group u5,h5 unmodelled
 * - A byte or halfword write to an SRAM with ECC takes no extra cycle. Silicon takes `WSC` + 2 AHB
 *   cycles for its read-modify-write, RM0456 6.3.2.
 * - An access through the unfiltered memory view, such as `m.mem`, reports no error.
 * - An instruction fetch from a word in error runs the word memory holds, corrected for a single
 *   error and raw for a double one, and reads no entry.
 * - A write through the unfiltered memory view, such as `m.mem`, while `ECCE` is set keeps the
 *   error entry of the word until `ECCE` clears, which then keeps the written word and its own
 *   check byte.
 * - No access waits for an erase. On the STM32U5 and STM32H5 a read during the erase returns 0 as
 *   on silicon, measured.
 * - `WSC` is stored, wait states change no access time.
 *
 * @group u5 rule "CPU write during a software erase"
 * - A CPU write into an SRAM while its `SRAMER` erase runs raises `ModelError` after one warning,
 *   with or without strict_peripherals, and the write is not done: the run stops after the
 *   instruction, an exception frame stacked there is not written. On silicon it hangs the core and
 *   the debug port until a system reset, measured on an STM32U575ZITxQ, 2026-11-17. A read during
 *   the erase returns 0 and a DMA write lands, as on silicon.
 * - The STM32U59x, U5Ax, U5Fx and U5Gx lines follow the same rule, inferred.
 * - A CPU write during the erase a system reset starts by an erase option bit of 0 lands, inferred.
 *
 * @group h5 deviation "Differs from the STM32H5 silicon"
 * - A CPU write into an SRAM while it erases lands at once and is kept. On silicon it waits for
 *   the end of the erase and then lands, measured on an STM32H573IIKxQ, 2026-11-17.
 *
 * @group u5,h5 note "Measured"
 * - SRAM1, SRAM2 and SRAM3 keep their content over a software reset and an NRST pin reset with the
 *   option bytes as delivered, measured on an STM32U575ZITxQ and an STM32H573IIKxQ with 50 resets
 *   of each kind and a marker in each SRAM read back every time, 150 of 150, 2026-12-08.
 * - The erase of SRAM2 zeroes all 64 KB, ends after N cycles for N words with SRAMBUSY and SRAMER
 *   set meanwhile, and a GPDMA write during it lands after the zeroing and is kept. A CPU read
 *   during it returns 0 at once. Measured on an STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - `WPR1` and `WPR2` are set-only: a write ORs in, a write of 0 clears nothing, no key exists,
 *   and an RCC `RAMCFGRST` pulse and a system reset clear both words. Measured on an
 *   STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - A CPU write of any size to a protected SRAM2 page, privileged or not and also of the value
 *   already there, is a precise BusFault with `BFAR` the written address and the page unchanged,
 *   a GPDMA write sets `DTEF` and leaves the page, a read is served, and `SRAMER` zeroes the
 *   protected pages. Measured on an STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - A data error of weight 3 is a single error, corrected when its syndrome is the column of a
 *   data bit and raw otherwise, and one of weight 4 a double error, or no error when its syndrome
 *   is 0, the word raw. An error survives `RAMCFGRST` and a system reset, `SRAMER` clears it with
 *   the word reading 0, and a read with `ECCE` clear returns the raw word. Measured on SRAM2 of an
 *   STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - A single error sets `SEDC` only with `SEIE` set and a double error `DED` only with `DEIE`
 *   set. `SEAR` and `DEAR` hold the absolute bus address 0x20030400 on the STM32U575ZITxQ and
 *   0x20040400 on the STM32H573IIKxQ for the page offset 0x400, and 0 with `ALE` clear.
 * - A read of a single error word sets `SEDC` and returns the corrected word, and after `ICR`
 *   clears the flag the next read sets it again. A read of a double error word sets `DED`,
 *   returns the raw word and takes no BusFault. A halfword write over a double error word sets
 *   `DED`, over a single error word it flags nothing, and either leaves no error. Measured on
 *   SRAM2 of an STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - With `ECCE` of SRAM3 set a CPU read or write of any size at the first, a middle or the last
 *   word of its check byte block is a precise BusFault, `CFSR` 0x8200, and with `ECCE` clear the
 *   block is RAM. The STM32U5 part of SRAM3 without ECC, 0x20080000 to 0x200AFFFF, is RAM at both
 *   `ECCE` values. Measured on an STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 * - The STM32U5 SRAM3 block holds the check byte of data word i at byte i, 7 bits used, the
 *   columns of the code, `SRAMER` zeroes it, and a check bit flipped there reads back the correct
 *   word with `SEDC`. The STM32H5 block reads 0 after writes to the ECC range. Measured on an
 *   STM32U575ZITxQ and an STM32H573IIKxQ, 2026-11-17.
 *
 * @group h5 rule "CPU write after an SRAM3 erase and ECCE set"
 * - After a `SRAMER` erase of SRAM3 and an `ECCE` set, a CPU write into its ECC range with no
 *   RAMCFG register read between raises `ModelError` after one warning, with or without
 *   strict_peripherals, and the write is not done. On silicon it hangs the core and the debug
 *   port until a reset, measured on an STM32H573IIKxQ, 2026-11-17. A RAMCFG register read
 *   between, no erase first, or a delay after the erase or after the set leave the write
 *   working, measured.
 * - The window is 100000 HCLK cycles from the erase end to the `ECCE` set and from the set to the
 *   write, inferred: a delay of about 100000 loop passes avoided the hang, the threshold was not
 *   searched. Both lengths are counted at the HCLK of the `ECCE` set, and a rate change after the
 *   set does not move the end, inferred.
 * - A CPU or DMA read of any RAMCFG register ends the window, inferred, the measured read named
 *   no register. A debugger read leaves it.
 * - An `ECCE` clear ends the window, and a set again after the erase window opens none, inferred.
 * - An erase of SRAM3 by the `SRAM13_RST` option bit at a system reset opens no window, inferred.
 * - A DMA write and a debugger write into the ECC range during the window land, inferred.
 * - `RAMCFGRST` and a system reset end the window and keep the erase end, so an `ECCE` set after
 *   them inside the window from the erase end opens it again, inferred. The `ECCE` set of an ECC
 *   option bit at a reset opens none, inferred.
 *
 * @group u5 rule "Lines of the STM32U5"
 * - The SRAM sizes are those of RM0456 Table 45: SRAM1 192 KB and SRAM2 64 KB on the STM32U535,
 *   U545, U575 and U585, SRAM3 512 KB on the U575 and U585 only, SRAM1 768 KB, SRAM2 64 KB and
 *   SRAM3 832 KB on the U59x, U5Ax, U5Fx and U5Gx. The erase of an absent SRAM changes nothing.
 * - The U59x variant is never built: those lines build no Machine yet, so its regions are not
 *   checked against a description, and the U59x variant models no check byte block.
 * - A CPU write into SRAM3 right after its erase and an `ECCE` set lands, inferred, the sequence
 *   that hangs the STM32H5 was not run on an STM32U5.
 *
 * @group h5 rule "Lines of the STM32H5"
 * - The H5 variant is checked against the STM32H562, STM32H563 and STM32H573 lines. A line with
 *   another SRAM set, such as the STM32H503, STM32H523 or STM32H533, fails to build a Machine
 *   with a configuration error naming the missing register.
 *
 * @group u5,h5 rule "Inferred"
 * - The key registers read 0 and keep no written key, inferred, the manual lists them write only.
 * - `ECCNMI` alone sets `DED`, ES0499 2.2.23 reads the double error interrupt or the NMI as the
 *   gate of `DEAR`. The NMI asserts with `DED` and stays up until `CDED` clears the flag, inferred.
 * - A key register relocks on any write after the sequence completed, inferred.
 * - A system reset erases the SRAMs that an option bit of 0 selects and `SRAMBUSY` runs for N
 *   cycles, the RAMCFG reads the FLASH option registers at the reset, inferred from RM0456
 *   6.3.1 and RM0481 6.3.1.
 * - `ECCE` follows an ECC option bit of 0 after a system reset, which RM0456 6.3.2 and RM0481
 *   6.3.2 state, and after the RCC `RAMCFGRST` reset and a power-on too, inferred.
 * - A write to `ECCE` or `SRAMER` while the key is locked is ignored with no message, inferred.
 * - A write through the Secure alias of SRAM2 to a protected page is refused as through the
 *   Non-secure address, inferred.
 * - Exception stacking into a protected page is a stacking BusFault, `STKERR`, and the frame
 *   stops at the first protected word: the words below it in an unprotected page are written, no
 *   word of the protected page, inferred.
 * - An unaligned CPU store that crosses from an unprotected page into a protected one stores its
 *   bytes in the unprotected page, then takes the precise BusFault, inferred.
 * - A DMA2D write to a protected page ends its transfer with `TEIF` and leaves the page, inferred.
 * - SRAM3 and BKPSRAM use the ECC code measured on SRAM2, inferred.
 * - An access through the Secure alias of an SRAM reaches the error entry of the physical word,
 *   inferred.
 * - A DMA read of a word in error reports it as a CPU read does, inferred.
 * - `SEAR` and `DEAR` of an access through the Secure alias hold the alias address, inferred.
 * - An instruction fetch from the SRAM3 check byte block while `ECCE` is set is a BusFault,
 *   inferred, as a read and a write are measured.
 * - Setting `ECCE` of the STM32U5 SRAM3 decodes against its block only after a clear of `ECCE`
 *   wrote the check bytes there, a block the firmware wrote before that makes no error, inferred.
 * - The STM32H5 SRAM3 check bytes are hidden: its block keeps what the firmware writes to it with
 *   `ECCE` clear, inferred, and an edit there makes no ECC error at the next `ECCE` set, inferred.
 *   RM0481 6.3.2 says the area "can be read and written for ECC user test purpose" with `ECCE`
 *   clear.
 *
 * @group u5,h5 note "Debugger"
 * - A write through the unfiltered memory view, such as `m.mem`, lands on a protected page. A
 *   filtered view write is refused as a CPU write.
 * - A read through a filtered view, such as `m.mem.secure` or `m.mem.nonsecure`, reports an ECC
 *   error as a CPU read does, and a write through it drops the error as a CPU write does.
 * - `inject_ecc_error` flips any data and check bits of a word of an ECC range while `ECCE` is
 *   set and leaves the error the test procedure of RM0456 6.3.2 and RM0481 6.3.2 leaves, so the
 *   next CPU or DMA read reports it. It refuses a word that already holds an error.
 * - An `inject_ecc_error` while `SRAMER` erases the SRAM makes an error over the zeroed word that
 *   the erase end keeps, as a debugger write during the erase lands and survives.
 */
class ramcfg final : public dispatch_model<ramcfg, ramcfg_state>,
                     public bus_reset_listener,
                     public ecc_error_injector,
                     public ecc_shadow_probe,
                     public bus_firewall
{
public:
  ramcfg(model_context& ctx, peripheral_desc const& desc, ramcfg_variant const& variant);

  void reset(register_file& regs, reset_kind kind) override;
  void on_bus_reset() override;
  auto on_read(register_file& regs, std::uint32_t offset, std::uint8_t size, access_ctx ctx)
      -> std::expected<std::uint32_t, bus_error> override;
  void on_event(std::uint32_t kind, std::uint64_t payload) override;
  void on_poked(std::uint32_t offset) override;
  void load(std::span<std::byte const> in) override;
  void raise_ecc_error(std::string_view sram, std::uint32_t address, bool double_error) override;
  void inject_ecc_error(std::uint32_t address, std::uint32_t data_mask, std::uint8_t check_mask)
      override;
  [[nodiscard]] auto check_bytes(std::size_t group) const -> std::vector<std::uint8_t> override;
  [[nodiscard]] auto entries(std::size_t group) const -> std::vector<ecc::entry> override;
  [[nodiscard]] auto entry_reads(std::size_t group) const -> std::uint64_t override;

  auto check_peripheral(std::size_t, bus_attrs, arch::memory_op) -> bus_verdict override;
  [[nodiscard]] auto filters_peripherals() const -> bool override;
  [[nodiscard]] auto filters_memory() const -> bool override;
  [[nodiscard]] auto
      memory_page(address page, std::uint32_t size, address at, bus_attrs attrs, arch::memory_op op)
          -> page_verdict override;
  [[nodiscard]] auto
      check_memory(address at, std::uint8_t size, bus_attrs attrs, arch::memory_op op)
          -> bus_verdict override;
  [[nodiscard]] auto
      allowed_extent(address at, std::uint8_t size, bus_attrs attrs, arch::memory_op op)
          -> memory_extent override;

  template <std::size_t G> void control_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void enable_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void clear_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void protect1_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void protect2_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void ecc_key_written(std::uint32_t old, std::uint32_t now);
  template <std::size_t G> void erase_key_written(std::uint32_t old, std::uint32_t now);

private:
  void               restore_reset_values(reset_kind kind);
  void               load_options();
  void               refresh_lines();
  void               mirror_clear(group_refs const& g);
  void               flag_ecc_error(std::size_t group, std::uint32_t address, bool double_error);
  void               start_erase(std::size_t group, bool software);
  void               zero_sram(group_refs const& g);
  [[nodiscard]] auto erase_ps(group_refs const& g) const -> std::uint64_t;
  [[nodiscard]] auto hclk_ps(std::uint64_t cycles) const -> std::uint64_t;
  [[nodiscard]] auto storage_blocked(std::size_t group) const -> bool;
  [[nodiscard]] auto storage_at(std::uint64_t first, std::uint64_t bytes) const -> bool;
  [[nodiscard]] auto hang_armed(std::size_t group) const -> bool;
  [[nodiscard]] auto hang_at(std::uint64_t first, std::uint64_t bytes) const -> std::size_t;
  [[nodiscard]] auto blocked_extent(std::uint64_t first, std::uint64_t bytes) const
      -> std::optional<std::pair<std::uint64_t, std::uint64_t>>;
  [[nodiscard]] auto arm_after_erase(std::size_t group) -> bool;
  [[nodiscard]] auto disarm(bool expired_only) -> bool;
  using option_word = std::optional<std::pair<address, std::uint32_t>>;
  [[nodiscard]] auto
       option_clear(std::optional<option_bits> const& option, option_word& cache) const -> bool;
  void protect_written(reg_ref which, std::uint32_t old, std::uint32_t now);
  void materialise_check(std::size_t group);
  void store_check_block(std::size_t group);
  void load_check_block(std::size_t group);
  void ecc_set(std::size_t group);
  [[nodiscard]] auto protects_any() const -> bool;
  [[nodiscard]] auto page_protected(std::uint64_t physical) const -> bool;
  [[nodiscard]] auto range_protected(std::uint64_t first, std::uint64_t bytes) const -> bool;
  [[nodiscard]] auto erase_armed(std::size_t group) const -> bool;
  [[nodiscard]] auto armed_at(std::uint64_t first, std::uint64_t bytes) const -> std::size_t;
  void               index_entries(std::size_t group);
  void               compact_entries(std::size_t group);
  [[nodiscard]] auto checking(std::size_t group) const -> bool;
  [[nodiscard]] auto live_from(std::size_t group, std::uint32_t word) const
      -> std::optional<std::uint32_t>;
  [[nodiscard]] auto live_before(std::size_t group, std::uint32_t word) const
      -> std::optional<std::uint32_t>;
  [[nodiscard]] auto ecc_words(std::size_t group) const -> std::uint32_t;
  void touch_entries(address seen, std::uint64_t first, std::uint64_t bytes, arch::memory_op op);
  void drop_entry(std::size_t group, std::uint32_t word);
  [[nodiscard]] auto
      entry_extent(std::uint64_t first, std::uint64_t bytes, arch::memory_op op) const
      -> std::optional<std::pair<std::uint64_t, std::uint64_t>>;
  static void
      advance(std::uint8_t& state, std::uint32_t value, std::uint32_t first, std::uint32_t second);

  ramcfg_variant                                     variant_;
  register_file&                                     regs_;
  irq_line&                                          line_;
  std::array<group_refs, groups + 1>                 group_;
  core::clock_domain                                 hclk_;
  std::vector<memory_alias>                          aliases_;
  group_refs const*                                  protected_{};
  std::uint64_t                                      protect_first_{};
  std::uint64_t                                      protect_bytes_{};
  std::array<std::uint64_t, groups + 1>              physical_start_{};
  std::array<std::uint64_t, groups + 1>              physical_storage_{};
  bool                                               erasing_{};
  std::array<std::size_t, groups + 1>                live_{};
  std::array<std::vector<std::uint16_t>, groups + 1> page_live_{};
  std::array<std::uint64_t, groups + 1>              entry_reads_{};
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
      variant_{variant}, regs_{ctx.regs}, line_{irq("RAMCFG_IRQn")},
      hclk_{ctx.clock.domain("hclk")}, aliases_{memory_aliases(ctx.part)}
{
  for(auto const& sram : variant.srams)
  {
    auto&      g      = group_[sram.index];
    auto const prefix = std::format("M{}", sram.index);
    g.present         = true;
    g.name            = sram.name;
    g.ecc             = sram.ecc;
    g.after_erase     = sram.after_erase;
    g.check_visible   = sram.check_in_storage;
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
    g.busy      = field(prefix + "ISR", "SRAMBUSY");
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
    auto const region = std::ranges::find(ctx.part.regions, sram.region, &region_desc::name);
    if(region == ctx.part.regions.end())
    {
      throw config_error(
          ctx.part.part, 0, std::format("regions.{}", sram.region),
          std::format("the memory region of {}, which the RAMCFG model erases", sram.name));
    }
    if(sram.offset < region->size)
    {
      auto const room = region->size - sram.offset;
      g.erase_start   = region->start + sram.offset;
      g.erase_bytes   = sram.size == 0 ? room : std::min<std::size_t>(sram.size, room);
      g.ecc_bytes     = sram.ecc_bytes == 0 ? g.erase_bytes
                                            : std::min<std::size_t>(sram.ecc_bytes, g.erase_bytes);
      if(sram.storage_bytes != 0)
      {
        if(g.erase_bytes < g.ecc_bytes + sram.storage_bytes)
        {
          throw config_error(
              ctx.part.part, 0, std::format("regions.{}", sram.region),
              std::format(
                  "room for the {:#x} ECC bytes and the {:#x} check byte block of {}", g.ecc_bytes,
                  sram.storage_bytes, sram.name));
        }
        if(sram.check_in_storage and sram.storage_bytes != g.ecc_bytes / 4)
        {
          throw config_error(
              ctx.part.part, 0, std::format("regions.{}", sram.region),
              std::format(
                  "a check byte block of one byte per ECC word of {}, {:#x} bytes", sram.name,
                  g.ecc_bytes / 4));
        }
        g.storage_bytes = sram.storage_bytes;
        g.storage_start = static_cast<address>(g.erase_start + g.erase_bytes - g.storage_bytes);
      }
    }
    if(not sram.ecc_option.reg.empty())
    {
      g.ecc_option =
          option_bits_of(ctx, sram.ecc_option, "the ECC option the RAMCFG reads at reset");
    }
    if(not sram.reset_option.reg.empty())
    {
      g.reset_option =
          option_bits_of(ctx, sram.reset_option, "the erase option the RAMCFG reads at reset");
    }
    physical_start_[sram.index]   = physical_of(aliases_, g.erase_start);
    physical_storage_[sram.index] = physical_of(aliases_, g.storage_start);
    if(sram.write_protect and g.erase_bytes != 0)
    {
      protected_     = &g;
      protect_first_ = physical_of(aliases_, g.erase_start);
      protect_bytes_ = g.erase_bytes;
    }
  }
  if(protected_ != nullptr)
  {
    ctx.install_firewall(*this);
  }
}

auto ramcfg::protects_any() const -> bool
{
  return protected_ != nullptr
     and (regs_.peek(protected_->protect1.offset) | regs_.peek(protected_->protect2.offset)) != 0;
}

auto ramcfg::page_protected(std::uint64_t physical) const -> bool
{
  if(physical < protect_first_ or physical - protect_first_ >= protect_bytes_)
  {
    return false;
  }
  auto const page = (physical - protect_first_) / page_bytes;
  auto const word =
      regs_.peek(page < 32 ? protected_->protect1.offset : protected_->protect2.offset);
  return ((word >> (page % 32)) & 1u) != 0;
}

auto ramcfg::range_protected(std::uint64_t first, std::uint64_t bytes) const -> bool
{
  auto const last = first + bytes - 1u;
  for(auto at = first - (first % page_bytes); at <= last; at += page_bytes)
  {
    if(page_protected(at < first ? first : at))
    {
      return true;
    }
  }
  return false;
}

auto ramcfg::erase_armed(std::size_t group) const -> bool
{
  auto const& g = group_[group];
  return variant_.cpu_write_during_erase == erase_write::hangs
     and g.present
     and g.erase_bytes != 0
     and g.sramer.of(regs_.peek(g.control.offset)) != 0;
}

auto ramcfg::armed_at(std::uint64_t first, std::uint64_t bytes) const -> std::size_t
{
  for(std::size_t index = 1; index <= groups; ++index)
  {
    auto const start = physical_start_[index];
    if(erase_armed(index) and first < start + group_[index].erase_bytes and first + bytes > start)
    {
      return index;
    }
  }
  return 0;
}

auto ramcfg::storage_blocked(std::size_t group) const -> bool
{
  auto const& g = group_[group];
  return g.storage_bytes != 0 and get(regs_, g.ecce) != 0;
}

auto ramcfg::storage_at(std::uint64_t first, std::uint64_t bytes) const -> bool
{
  for(std::size_t index = 1; index <= groups; ++index)
  {
    auto const start = physical_storage_[index];
    if(storage_blocked(index)
       and first < start + group_[index].storage_bytes
       and first + bytes > start)
    {
      return true;
    }
  }
  return false;
}

auto ramcfg::hang_armed(std::size_t group) const -> bool
{
  auto const until = state_.settle_until[group];
  return until != 0
     and ctx_.clock.since_power_on().ps < until
     and get(regs_, group_[group].ecce) != 0;
}

auto ramcfg::hang_at(std::uint64_t first, std::uint64_t bytes) const -> std::size_t
{
  for(std::size_t index = 1; index <= groups; ++index)
  {
    auto const start = physical_start_[index];
    if(hang_armed(index) and first < start + group_[index].ecc_bytes and first + bytes > start)
    {
      return index;
    }
  }
  return 0;
}

auto ramcfg::blocked_extent(std::uint64_t first, std::uint64_t bytes) const
    -> std::optional<std::pair<std::uint64_t, std::uint64_t>>
{
  std::uint64_t low  = 0;
  std::uint64_t high = ~address{};
  auto const    last = first + bytes - 1u;
  for(std::size_t index = 1; index <= groups; ++index)
  {
    if(not storage_blocked(index))
    {
      continue;
    }
    auto const start = physical_storage_[index];
    auto const end   = start + group_[index].storage_bytes;
    if(last < start)
    {
      high = std::min(high, start - 1u);
    }
    else if(first >= end)
    {
      low = std::max(low, end);
    }
    else
    {
      return std::nullopt;
    }
  }
  return std::pair{low, high};
}

auto ramcfg::check_peripheral(std::size_t, bus_attrs, arch::memory_op) -> bus_verdict
{
  return bus_verdict::allow;
}

auto ramcfg::filters_peripherals() const -> bool
{
  return false;
}

auto ramcfg::filters_memory() const -> bool
{
  return true;
}

auto ramcfg::memory_page(address page, std::uint32_t size, address at, bus_attrs, arch::memory_op)
    -> page_verdict
{
  auto const physical      = std::uint64_t{physical_of(aliases_, page)};
  auto       entry_on_page = false;
  for(std::size_t group = 1; group <= groups and not entry_on_page; ++group)
  {
    auto const start = physical_start_[group];
    auto const end   = start + std::uint64_t{4} * ecc_words(group);
    if(not checking(group) or physical >= end or physical + size <= start)
    {
      continue;
    }
    auto const& pages = page_live_[group];
    auto const  from  = (std::max(physical, start) - start) / page_bytes;
    auto const  to    = (std::min(physical + size, end) - 1u - start) / page_bytes;
    for(auto page = from; page <= to and not entry_on_page; ++page)
    {
      entry_on_page = pages[page] != 0;
    }
  }
  return {
      .filter_data = (protects_any() and range_protected(physical, size))
                  or armed_at(physical, size) != 0
                  or entry_on_page
                  or storage_at(physical, size)
                  or hang_at(physical, size) != 0,
      .deny_fetch  = storage_at(physical_of(aliases_, at), 1)};
}

auto ramcfg::check_memory(address at, std::uint8_t size, bus_attrs attrs, arch::memory_op op)
    -> bus_verdict
{
  if(op == arch::memory_op::write and not erasing_ and attrs.by == initiator::cpu)
  {
    if(auto const group = armed_at(physical_of(aliases_, at), size); group != 0)
    {
      auto const name = std::format("M{}CR", group);
      warn(
          name, std::format(
                    "a CPU write at {:#010x} into an SRAM during its software erase, which hangs "
                    "the core on silicon",
                    at));
      throw model_error(desc_.name, name, group_[group].control.offset);
    }
    if(auto const group = hang_at(physical_of(aliases_, at), size); group != 0)
    {
      auto const name = std::format("M{}CR", group);
      warn(
          name, std::format(
                    "a CPU write at {:#010x} into {} right after ECCE was set following its "
                    "erase, with no RAMCFG register read between, which hangs the core on silicon",
                    at, group_[group].name));
      throw model_error(desc_.name, name, group_[group].control.offset);
    }
  }
  auto const physical = std::uint64_t{physical_of(aliases_, at)};
  if(erasing_)
  {
    return bus_verdict::allow;
  }
  if(storage_at(physical, size))
  {
    return bus_verdict::bus_error;
  }
  if(op == arch::memory_op::write and protects_any() and range_protected(physical, size))
  {
    return bus_verdict::bus_error;
  }
  if(op != arch::memory_op::fetch)
  {
    touch_entries(at, physical, size, op);
  }
  return bus_verdict::allow;
}

auto ramcfg::allowed_extent(address at, std::uint8_t size, bus_attrs, arch::memory_op op)
    -> memory_extent
{
  auto const physical = std::uint64_t{physical_of(aliases_, at)};
  auto const around   = entry_extent(physical, size, op);
  auto const open     = blocked_extent(physical, size);
  if(not around or not open)
  {
    return {.first = ~address{}, .last = 0};
  }
  auto const    last = protect_first_ + protect_bytes_ - 1u;
  memory_extent extent{.first = 0, .last = ~address{}};
  if(physical + size - 1u < protect_first_)
  {
    extent.last = static_cast<address>(protect_first_ - 1u);
  }
  else if(physical > last)
  {
    extent.first = static_cast<address>(last + 1u);
  }
  else if(op != arch::memory_op::write)
  {
    extent = {.first = static_cast<address>(protect_first_), .last = static_cast<address>(last)};
  }
  else
  {
    if(page_protected(physical))
    {
      return {.first = ~address{}, .last = 0};
    }
    auto first = physical - ((physical - protect_first_) % page_bytes);
    while(first > protect_first_ and not page_protected(first - page_bytes))
    {
      first -= page_bytes;
    }
    auto end = physical - ((physical - protect_first_) % page_bytes) + page_bytes;
    while(end <= last and not page_protected(end))
    {
      end += page_bytes;
    }
    extent = {.first = static_cast<address>(first), .last = static_cast<address>(end - 1u)};
  }
  extent.first = std::max(
      {extent.first, static_cast<address>(around->first), static_cast<address>(open->first)});
  extent.last = std::min(
      {extent.last, static_cast<address>(around->second), static_cast<address>(open->second)});
  return seen_extent(aliases_, at, extent);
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
  auto policy = false;
  if(g.ecc and g.ecce.of(old) != 0 and g.ecce.of(word) == 0)
  {
    materialise_check(G);
    auto const disarmed = std::exchange(state_.settle_until[G], 0) != 0;
    policy              = g.storage_bytes != 0 or disarmed;
  }
  else if(g.ecc and g.ecce.of(old) == 0 and g.ecce.of(word) != 0)
  {
    ecc_set(G);
    policy = arm_after_erase(G) or g.storage_bytes != 0;
  }
  if(state_.erase_event[G] != 0)
  {
    word = g.sramer.with(word, g.sramer.of(old));
  }
  else if(g.sramer.of(word) != 0)
  {
    if(static_cast<lock>(state_.erase_lock[G]) == lock::open)
    {
      start_erase(G, true);
    }
    else
    {
      word = g.sramer.with(word, 0);
    }
  }
  regs_.poke(g.control.offset, word);
  if(policy)
  {
    ctx_.services.memory_policy_changed();
  }
}

auto ramcfg::arm_after_erase(std::size_t group) -> bool
{
  auto const& g   = group_[group];
  auto const  end = state_.erase_end[group];
  auto const  now = ctx_.clock.since_power_on().ps;
  if(g.after_erase != ecc_enable_after_erase::cpu_write_hangs or end == 0)
  {
    return false;
  }
  auto const settle = hclk_ps(variant_.settle_cycles);
  if(now - end >= settle)
  {
    return false;
  }
  state_.settle_until[group] = now + settle;
  ctx_.events.schedule_at(
      vtime{ctx_.clock.time().ps + settle}, settle_end, state_.generation, ctx_.clock);
  return true;
}

auto ramcfg::disarm(bool expired_only) -> bool
{
  auto const now     = ctx_.clock.since_power_on().ps;
  auto       changed = false;
  for(auto& until : state_.settle_until)
  {
    if(until != 0 and (not expired_only or now >= until))
    {
      until   = 0;
      changed = true;
    }
  }
  return changed;
}

auto ramcfg::on_read(register_file& regs, std::uint32_t offset, std::uint8_t size, access_ctx ctx)
    -> std::expected<std::uint32_t, bus_error>
{
  if(ctx.by != initiator::debugger and disarm(false))
  {
    ctx_.services.memory_policy_changed();
  }
  return dispatch_model::on_read(regs, offset, size, ctx);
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
  if((old | now) != old)
  {
    ctx_.services.memory_policy_changed();
  }
}

void ramcfg::on_poked(std::uint32_t offset)
{
  auto const control = std::ranges::any_of(
      group_, [offset](group_refs const& g) { return g.present and g.control.offset == offset; });
  if(control
     or (protected_ != nullptr
         and (offset == protected_->protect1.offset or offset == protected_->protect2.offset)))
  {
    ctx_.services.memory_policy_changed();
  }
}

void ramcfg::load(std::span<std::byte const> in)
{
  dispatch_model::load(in);
  for(std::size_t group = 1; group <= groups; ++group)
  {
    index_entries(group);
  }
  ctx_.services.memory_policy_changed();
}

template <std::size_t G> void ramcfg::protect1_written(std::uint32_t old, std::uint32_t now)
{
  protect_written(group_[G].protect1, old, now);
}

template <std::size_t G> void ramcfg::protect2_written(std::uint32_t old, std::uint32_t now)
{
  protect_written(group_[G].protect2, old, now);
}

void ramcfg::materialise_check(std::size_t group)
{
  auto const&            g       = group_[group];
  auto&                  entries = state_.entries[group];
  std::vector<std::byte> memory(g.ecc_bytes);
  if(not memory.empty()
     and not ctx_.services.read_block(g.erase_start, memory, initiator::debugger))
  {
    throw model_error(desc_.name, "", 0);
  }
  auto& check = state_.check[group];
  check.resize(memory.size() / 4);
  for(std::size_t index = 0; index < check.size(); ++index)
  {
    std::uint32_t word = 0;
    std::memcpy(&word, memory.data() + 4 * index, 4);
    check[index] = std::byte{ecc::code(word)};
  }
  for(std::size_t index = 0; index < entry_count(entries); ++index)
  {
    if(not entry_live(entries, index))
    {
      continue;
    }
    auto const    one  = entry_at(entries, index);
    auto const    kind = static_cast<ecc::syndrome_kind>(one.kind);
    std::uint32_t now  = 0;
    std::memcpy(&now, memory.data() + 4 * one.word, 4);
    auto const left = kind == ecc::syndrome_kind::data_bit
                        ? one.raw ^ (std::uint32_t{1} << ecc::decode(one.raw, one.stored).bit)
                        : one.raw;
    if(now != left)
    {
      continue;
    }
    std::array<std::byte, 4> raw{};
    std::memcpy(raw.data(), &one.raw, 4);
    if(not write_through(ctx_.services, static_cast<address>(g.erase_start + 4 * one.word), raw))
    {
      throw model_error(desc_.name, "", 0);
    }
    check[one.word] = std::byte{one.stored};
  }
  if(g.check_visible)
  {
    store_check_block(group);
  }
  entries = {};
  index_entries(group);
  ctx_.services.memory_policy_changed();
}

void ramcfg::store_check_block(std::size_t group)
{
  auto const& g     = group_[group];
  auto&       check = state_.check[group];
  if(not write_through(ctx_.services, g.storage_start, check))
  {
    throw model_error(desc_.name, "", 0);
  }
  check                    = {};
  state_.block_live[group] = 1;
}

void ramcfg::load_check_block(std::size_t group)
{
  auto const& g     = group_[group];
  auto&       check = state_.check[group];
  check.resize(g.ecc_bytes / 4);
  if(not ctx_.services.read_block(g.storage_start, check, initiator::debugger))
  {
    throw model_error(desc_.name, "", 0);
  }
  state_.block_live[group] = 0;
}

void ramcfg::ecc_set(std::size_t group)
{
  if(state_.block_live[group] != 0)
  {
    load_check_block(group);
  }
  auto& check = state_.check[group];
  if(check.empty())
  {
    return;
  }
  auto const&            g = group_[group];
  std::vector<std::byte> memory(check.size() * 4);
  if(not ctx_.services.read_block(g.erase_start, memory, initiator::debugger))
  {
    throw model_error(desc_.name, "", 0);
  }
  auto& entries = state_.entries[group];
  entries.clear();
  for(std::size_t index = 0; index < check.size(); ++index)
  {
    std::uint32_t word = 0;
    std::memcpy(&word, memory.data() + 4 * index, 4);
    auto const stored  = std::to_integer<std::uint8_t>(check[index]);
    auto const meaning = ecc::decode(word, stored);
    if(meaning.kind == ecc::syndrome_kind::none)
    {
      continue;
    }
    append_entry(
        entries, {.word   = static_cast<std::uint32_t>(index),
                  .raw    = word,
                  .stored = stored,
                  .kind   = std::to_underlying(meaning.kind)});
    if(meaning.kind == ecc::syndrome_kind::data_bit)
    {
      auto const               corrected = word ^ (std::uint32_t{1} << meaning.bit);
      std::array<std::byte, 4> bytes{};
      std::memcpy(bytes.data(), &corrected, 4);
      if(not write_through(ctx_.services, static_cast<address>(g.erase_start + 4 * index), bytes))
      {
        throw model_error(desc_.name, "", 0);
      }
    }
  }
  check = {};
  index_entries(group);
  if(entry_count(entries) > max_quiet_entries)
  {
    warn(
        std::format("M{}CR", group), std::format(
                                         "setting ECCE found {} words in error, more than {}",
                                         entry_count(entries), max_quiet_entries));
  }
  if(not entries.empty())
  {
    ctx_.services.memory_policy_changed();
  }
}

auto ramcfg::entries(std::size_t group) const -> std::vector<ecc::entry>
{
  std::vector<ecc::entry> live;
  if(group < state_.entries.size())
  {
    for(std::size_t index = 0; index < entry_count(state_.entries[group]); ++index)
    {
      if(entry_live(state_.entries[group], index))
      {
        live.push_back(entry_at(state_.entries[group], index));
      }
    }
  }
  return live;
}

auto ramcfg::entry_reads(std::size_t group) const -> std::uint64_t
{
  return group < entry_reads_.size() ? entry_reads_[group] : 0;
}

void ramcfg::index_entries(std::size_t group)
{
  auto const& entries = state_.entries[group];
  auto&       pages   = page_live_[group];
  live_[group]        = 0;
  pages.assign(entries.empty() ? 0 : (ecc_words(group) + page_words - 1) / page_words, 0);
  for(std::size_t index = 0; index < entry_count(entries); ++index)
  {
    if(entry_live(entries, index))
    {
      ++live_[group];
      ++pages[entry_word(entries, index) / page_words];
    }
  }
}

void ramcfg::compact_entries(std::size_t group)
{
  auto&         entries = state_.entries[group];
  entry_records kept;
  for(std::size_t index = 0; index < entry_count(entries); ++index)
  {
    if(entry_live(entries, index))
    {
      append_entry(kept, entry_at(entries, index));
    }
  }
  entries = std::move(kept);
  index_entries(group);
}

auto ramcfg::checking(std::size_t group) const -> bool
{
  return live_[group] != 0 and get(regs_, group_[group].ecce) != 0;
}

auto ramcfg::ecc_words(std::size_t group) const -> std::uint32_t
{
  auto const& g = group_[group];
  return g.present and g.ecc ? static_cast<std::uint32_t>(g.ecc_bytes / 4) : 0;
}

auto ramcfg::live_from(std::size_t group, std::uint32_t word) const -> std::optional<std::uint32_t>
{
  auto const& entries = state_.entries[group];
  auto const& pages   = page_live_[group];
  for(auto page = word / page_words; page < pages.size(); ++page)
  {
    if(pages[page] == 0)
    {
      continue;
    }
    auto const end = (page + 1) * page_words;
    for(auto index = entry_from(entries, std::max(word, page * page_words));
        index < entry_count(entries) and entry_word(entries, index) < end; ++index)
    {
      if(entry_live(entries, index))
      {
        return entry_word(entries, index);
      }
    }
  }
  return std::nullopt;
}

auto ramcfg::live_before(std::size_t group, std::uint32_t word) const
    -> std::optional<std::uint32_t>
{
  auto const& entries = state_.entries[group];
  auto const& pages   = page_live_[group];
  if(word == 0)
  {
    return std::nullopt;
  }
  for(auto page = (word - 1) / page_words + 1; page-- > 0;)
  {
    if(page >= pages.size() or pages[page] == 0)
    {
      continue;
    }
    auto const first = page * page_words;
    for(auto index = entry_from(entries, std::min(word, first + page_words)); index > 0;)
    {
      --index;
      if(entry_word(entries, index) < first)
      {
        break;
      }
      if(entry_live(entries, index))
      {
        return entry_word(entries, index);
      }
    }
  }
  return std::nullopt;
}

void ramcfg::drop_entry(std::size_t group, std::uint32_t word)
{
  auto& entries = state_.entries[group];
  kill_entry(entries, entry_from(entries, word));
  --live_[group];
  --page_live_[group][word / page_words];
  if(entry_count(entries) - live_[group] > live_[group])
  {
    compact_entries(group);
  }
}

void ramcfg::touch_entries(
    address         seen,
    std::uint64_t   first,
    std::uint64_t   bytes,
    arch::memory_op op)
{
  for(std::size_t group = 1; group <= groups; ++group)
  {
    if(not checking(group))
    {
      continue;
    }
    auto const start = physical_start_[group];
    auto const end   = start + std::uint64_t{4} * ecc_words(group);
    if(first >= end or first + bytes <= start)
    {
      continue;
    }
    auto const last = static_cast<std::uint32_t>((std::min(first + bytes, end) - 1u - start) / 4);
    auto next = live_from(group, static_cast<std::uint32_t>((std::max(first, start) - start) / 4));
    while(next and *next <= last)
    {
      auto const word    = *next;
      auto const at      = start + std::uint64_t{4} * word;
      auto const issued  = static_cast<std::uint32_t>(seen + at - first);
      auto const partial = first > at or first + bytes < at + 4;
      auto const dual =
          entry_at(state_.entries[group], entry_from(state_.entries[group], word)).kind
          == std::to_underlying(ecc::syndrome_kind::double_error);
      if(op != arch::memory_op::write or partial)
      {
        ++entry_reads_[group];
      }
      if(op == arch::memory_op::write)
      {
        if(dual and partial)
        {
          flag_ecc_error(group, issued, true);
        }
        drop_entry(group, word);
      }
      else
      {
        flag_ecc_error(group, issued, dual);
      }
      next = live_from(group, word + 1);
    }
  }
}

auto ramcfg::entry_extent(std::uint64_t first, std::uint64_t bytes, arch::memory_op op) const
    -> std::optional<std::pair<std::uint64_t, std::uint64_t>>
{
  std::uint64_t low  = 0;
  std::uint64_t high = ~address{};
  auto const    last = first + bytes - 1u;
  for(std::size_t group = 1; group <= groups; ++group)
  {
    auto const words = ecc_words(group);
    if(words == 0)
    {
      continue;
    }
    auto const start = physical_start_[group];
    auto const end   = start + std::uint64_t{4} * words - 1u;
    if(last < start)
    {
      high = std::min(high, start - 1u);
    }
    else if(first > end)
    {
      low = std::max(low, end + 1u);
    }
    else
    {
      low  = std::max(low, start);
      high = std::min(high, end);
      if(op == arch::memory_op::fetch or not checking(group))
      {
        continue;
      }
      auto const from = static_cast<std::uint32_t>((std::max(first, start) - start) / 4);
      auto const to   = static_cast<std::uint32_t>((std::min(last, end) - start) / 4);
      if(auto const hit = live_from(group, from); hit and *hit <= to)
      {
        return std::nullopt;
      }
      if(auto const below = live_before(group, from))
      {
        low = std::max(low, start + std::uint64_t{4} * (*below + 1));
      }
      if(auto const above = live_from(group, to + 1))
      {
        high = std::min(high, start + std::uint64_t{4} * *above - 1u);
      }
    }
  }
  return std::pair{low, high};
}

auto ramcfg::check_bytes(std::size_t group) const -> std::vector<std::uint8_t>
{
  if(group >= state_.check.size())
  {
    return {};
  }
  std::vector<std::byte> check = state_.check[group];
  if(state_.block_live[group] != 0)
  {
    check.resize(group_[group].ecc_bytes / 4);
    if(not ctx_.services.read_block(group_[group].storage_start, check, initiator::debugger))
    {
      return {};
    }
  }
  std::vector<std::uint8_t> bytes(check.size());
  std::ranges::transform(
      check, bytes.begin(), [](std::byte one) { return std::to_integer<std::uint8_t>(one); });
  return bytes;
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

void ramcfg::inject_ecc_error(
    std::uint32_t address,
    std::uint32_t data_mask,
    std::uint8_t  check_mask)
{
  if(check_mask > 0x7fu)
  {
    throw std::invalid_argument(std::format("an ECC check mask has 7 bits, not {:#x}", check_mask));
  }
  auto const  physical = std::uint64_t{physical_of(aliases_, address)};
  std::size_t group    = 0;
  for(std::size_t index = 1; index <= groups and group == 0; ++index)
  {
    auto const start = physical_start_[index];
    if(physical >= start and physical < start + std::uint64_t{4} * ecc_words(index))
    {
      group = index;
    }
  }
  if(group == 0 or address % 4 != 0)
  {
    throw std::invalid_argument(
        std::format("{:#010x} is not an aligned word in the ECC range of an SRAM", address));
  }
  auto const& g       = group_[group];
  auto&       entries = state_.entries[group];
  auto const  word    = static_cast<std::uint32_t>((physical - physical_start_[group]) / 4);
  auto const  index   = entry_from(entries, word);
  if(get(regs_, g.ecce) == 0)
  {
    throw model_error(desc_.name, std::format("M{}CR", group), g.control.offset);
  }
  if(index < entry_count(entries)
     and entry_word(entries, index) == word
     and entry_live(entries, index))
  {
    throw model_error(desc_.name, std::format("M{}ISR", group), g.status.offset);
  }
  auto const               at = static_cast<popcorn::address>(g.erase_start + 4 * word);
  std::array<std::byte, 4> bytes{};
  if(not ctx_.services.read_block(at, bytes, initiator::debugger))
  {
    throw model_error(desc_.name, "", 0);
  }
  std::uint32_t stored_word = 0;
  std::memcpy(&stored_word, bytes.data(), 4);
  auto const raw     = stored_word ^ data_mask;
  auto const stored  = static_cast<std::uint8_t>(ecc::code(stored_word) ^ check_mask);
  auto const meaning = ecc::decode(raw, stored);
  auto const left =
      meaning.kind == ecc::syndrome_kind::data_bit ? raw ^ (std::uint32_t{1} << meaning.bit) : raw;
  std::memcpy(bytes.data(), &left, 4);
  if(not write_through(ctx_.services, at, bytes))
  {
    throw model_error(desc_.name, "", 0);
  }
  if(meaning.kind == ecc::syndrome_kind::none)
  {
    return;
  }
  insert_entry(
      entries, index,
      {.word = word, .raw = raw, .stored = stored, .kind = std::to_underlying(meaning.kind)});
  index_entries(group);
  ctx_.services.memory_policy_changed();
}

void ramcfg::reset(register_file&, reset_kind kind)
{
  restore_reset_values(kind);
}

void ramcfg::on_bus_reset()
{
  restore_reset_values(reset_kind::peripheral);
}

auto ramcfg::option_clear(std::optional<option_bits> const& option, option_word& cache) const
    -> bool
{
  if(not option)
  {
    return false;
  }
  if(not cache or cache->first != option->at)
  {
    auto const word = ctx_.services.read(option->at, 4, initiator::debugger);
    cache           = std::pair{option->at, word ? *word : ~std::uint32_t{}};
  }
  return (cache->second & option->mask) == 0;
}

auto ramcfg::hclk_ps(std::uint64_t cycles) const -> std::uint64_t
{
  auto const hz = std::max<std::uint64_t>(
      ctx_.clock.hz(hclk_) != 0 ? ctx_.clock.hz(hclk_) : ctx_.clock.core_hz(), 1);
  return (cycles * 1'000'000'000'000u + hz - 1) / hz;
}

auto ramcfg::erase_ps(group_refs const& g) const -> std::uint64_t
{
  return hclk_ps(g.erase_bytes / 4);
}

void ramcfg::zero_sram(group_refs const& g)
{
  if(g.erase_bytes == 0)
  {
    return;
  }
  std::vector<std::byte> const zeros(g.erase_bytes);
  auto const                   bypassed = protects_any();
  auto                         written  = false;
  erasing_                              = true;
  try
  {
    written = ctx_.services.write_block(g.erase_start, zeros, initiator::dma).has_value();
  }
  catch(...)
  {
    erasing_ = false;
    throw;
  }
  erasing_ = false;
  if(bypassed)
  {
    ctx_.services.memory_policy_changed();
  }
  if(not written)
  {
    throw model_error(desc_.name, "", 0);
  }
}

void ramcfg::start_erase(std::size_t group, bool software)
{
  auto const& g = group_[group];
  zero_sram(g);
  std::ranges::fill(state_.check[group], std::byte{0});
  state_.entries[group] = {};
  index_entries(group);
  regs_.poke(g.status.offset, g.busy.with(regs_.peek(g.status.offset), 1));
  if(software)
  {
    regs_.poke(g.control.offset, g.sramer.with(regs_.peek(g.control.offset), 1));
    if(erase_armed(group))
    {
      ctx_.services.memory_policy_changed();
    }
  }
  state_.erase_event[group] = ctx_.events.schedule_at(
                                  vtime{ctx_.clock.time().ps + erase_ps(g)},
                                  static_cast<std::uint32_t>(group), state_.generation, ctx_.clock)
                            + 1;
}

void ramcfg::on_event(std::uint32_t kind, std::uint64_t payload)
{
  if(payload != state_.generation)
  {
    return;
  }
  if(kind == option_read)
  {
    load_options();
    return;
  }
  if(kind == settle_end)
  {
    if(disarm(true))
    {
      ctx_.services.memory_policy_changed();
    }
    return;
  }
  if(kind > groups or not group_[kind].present)
  {
    return;
  }
  auto const& g     = group_[kind];
  auto const  armed = erase_armed(kind);
  if(g.sramer.of(regs_.peek(g.control.offset)) != 0)
  {
    state_.erase_end[kind] = ctx_.clock.since_power_on().ps;
  }
  state_.erase_event[kind] = 0;
  state_.erase_lock[kind]  = std::to_underlying(lock::locked);
  regs_.poke(g.status.offset, g.busy.with(regs_.peek(g.status.offset), 0));
  regs_.poke(g.control.offset, g.sramer.with(regs_.peek(g.control.offset), 0));
  if(armed)
  {
    ctx_.services.memory_policy_changed();
  }
}

void ramcfg::restore_reset_values(reset_kind kind)
{
  auto protecting = protects_any();
  for(std::size_t index = 1; index <= groups; ++index)
  {
    protecting = protecting
              or erase_armed(index)
              or storage_blocked(index)
              or state_.settle_until[index] != 0;
  }
  std::array<bool, groups + 1> cleared{};
  for(std::size_t index = 1; index <= groups; ++index)
  {
    auto const& g  = group_[index];
    cleared[index] = g.present and g.ecc and get(regs_, g.ecce) != 0;
  }
  for(auto const& name : claims())
  {
    regs_.poke(reg(name).offset, describe(name).reset);
  }
  for(auto& seq : state_.erase_event)
  {
    if(seq != 0)
    {
      ctx_.events.cancel(seq - 1);
    }
  }
  auto const generation = state_.generation + 1;
  auto       check      = std::move(state_.check);
  auto       entries    = std::move(state_.entries);
  auto const erase_end  = state_.erase_end;
  auto const block_live = state_.block_live;
  state_                = {};
  state_.generation     = generation;
  state_.check          = std::move(check);
  state_.entries        = std::move(entries);
  state_.block_live     = block_live;
  if(kind != reset_kind::power_on and kind != reset_kind::brown_out)
  {
    state_.erase_end = erase_end;
  }
  for(std::size_t index = 1; index <= groups; ++index)
  {
    if(cleared[index] and get(regs_, group_[index].ecce) == 0)
    {
      materialise_check(index);
    }
  }
  state_.system_reset = system_reset(kind) ? 1 : 0;
  line_.lower();
  ctx_.nmi.lower();
  if(protecting)
  {
    ctx_.services.memory_policy_changed();
  }
  ctx_.events.schedule_at(ctx_.clock.time(), option_read, state_.generation, ctx_.clock);
}

void ramcfg::load_options()
{
  option_word cache;
  for(std::size_t index = 1; index <= groups; ++index)
  {
    auto const& g = group_[index];
    if(not g.present)
    {
      continue;
    }
    if(g.ecc and option_clear(g.ecc_option, cache))
    {
      auto const was_clear = get(regs_, g.ecce) == 0;
      if(was_clear)
      {
        ecc_set(index);
      }
      regs_.poke(g.control.offset, g.ecce.with(regs_.peek(g.control.offset), 1));
      if(was_clear and g.storage_bytes != 0)
      {
        ctx_.services.memory_policy_changed();
      }
    }
    if(state_.system_reset != 0 and option_clear(g.reset_option, cache))
    {
      start_erase(index, false);
    }
  }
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
constexpr auto u5_small_lines =
    std::to_array<std::string_view>({"STM32U535*", "STM32U545*", "STM32U575*", "STM32U585*"});
constexpr auto u59_lines =
    std::to_array<std::string_view>({"STM32U59*", "STM32U5A*", "STM32U5F*", "STM32U5G*"});

constexpr auto ramcfg_row_table = std::to_array<builtin>({
    row_of<^^ramcfg_factory, ^^u5_ramcfg>(
        {.ip              = "RAMCFG",
         .ip_version_glob = "v1_0_Cube",
         .families        = family::u5,
         .lines           = u5_small_lines}),
    row_of<^^ramcfg_factory, ^^u59_ramcfg>(
        {.ip              = "RAMCFG",
         .ip_version_glob = "v1_0_Cube",
         .families        = family::u5,
         .lines           = u59_lines}),
    row_of<^^ramcfg_factory, ^^h5_ramcfg>(
        {.ip = "RAMCFG", .ip_version_glob = "v1_0_Cube", .families = family::h5}),
});
}

auto ramcfg_rows() -> std::span<builtin const>
{
  return ramcfg_row_table;
}
}
