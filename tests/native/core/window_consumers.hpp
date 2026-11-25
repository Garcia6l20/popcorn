#pragma once

#include <popcorn/core/window.hpp>
#include <popcorn/periph/firewall.hpp>
#include <popcorn/periph/model.hpp>

#include "../support/inert_model.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

/**
 * @file
 * @brief Toy consumers of core::device_window, each written as a peripheral model built on the
 *        window contract would be: a serial flash in memory-mapped mode with a read filter, a
 *        bank controller of external memories, and a firewall that reads the declared windows.
 */

namespace popcorn::testing::consumers
{
/** @brief Byte offset of the `DATA` register of the test peripheral. */
inline constexpr std::uint32_t data_offset = 0x58;
/** @brief Byte offset of the `CTRL` register of the test peripheral. */
inline constexpr std::uint32_t ctrl_offset = 0x5c;

/** @brief Kinds of range a read filter serves, as OTFDEC region modes. */
enum class filter_range : std::uint8_t
{
  /** @brief Decrypted at refill. */
  decrypt,
  /** @brief No key: reads 0 and raises KEIF per load. */
  key_error,
  /** @brief Execute-only: fetches run the plaintext, data loads read 0 and raise XONEIF. */
  execute_only,
};

/**
 * @brief An OTFDEC-like read filter registered with a serial_flash: an address-dependent XOR over
 *        its ranges, the KEIF and XONEIF flags, and the ENC store intercept.
 */
class xor_filter
{
public:
  /** @brief One filtered range, bus addresses. */
  struct range
  {
    /** @brief First bus address, a multiple of 4096. */
    address first{};
    /** @brief Bytes, a multiple of 4096. */
    std::uint32_t size{};
    /** @brief What the range does. */
    filter_range kind{};
  };

  /** @brief Ranges, disjoint. */
  std::vector<range> ranges;
  /** @brief Key byte of the keystream. */
  std::uint8_t key{0x5a};
  /** @brief Whether 32-bit stores to a decrypted range are intercepted and encrypted. */
  bool enc{};
  /** @brief KEIF raises. */
  int keif{};
  /** @brief XONEIF raises. */
  int xoneif{};
  /** @brief Bytes passed through transform. */
  std::uint64_t transformed{};
  /** @brief transform calls not 16-byte aligned or crossing a 4096-byte boundary. */
  int bad_calls{};

  /** @brief Keystream byte at bus address @p at. */
  [[nodiscard]] auto keystream(address at) const -> std::uint8_t
  {
    return static_cast<std::uint8_t>(key ^ (at & 0xffu) ^ ((at >> 8) & 0xffu));
  }

  /** @brief Kind of the range holding @p at, none outside every range. */
  [[nodiscard]] auto kind_at(address at) const -> std::optional<filter_range>
  {
    for(auto const& one : ranges)
    {
      if(at >= one.first and at - one.first < one.size)
      {
        return one.kind;
      }
    }
    return std::nullopt;
  }

  /** @brief Device byte holding plaintext @p plain at @p at. */
  [[nodiscard]] auto encrypt(address at, std::uint8_t plain) const -> std::byte
  {
    return static_cast<std::byte>(plain ^ keystream(at));
  }

  /** @brief Ciphertext of the word @p plain stored at @p at. */
  [[nodiscard]] auto encrypt_word(address at, std::uint32_t plain) const -> std::uint32_t
  {
    std::uint32_t out = 0;
    for(std::uint32_t index = 0; index < 4; ++index)
    {
      auto const byte = static_cast<std::uint8_t>(plain >> (8 * index));
      out |= std::uint32_t{std::to_integer<std::uint8_t>(encrypt(at + index, byte))} << (8 * index);
    }
    return out;
  }

  /**
   * @brief Derives the window bytes of [@p at, @p at + in.size()) from the device bytes.
   * @param at Bus address of the first byte.
   * @param in Device bytes.
   * @param out Window bytes, as many as @p in.
   */
  void transform(address at, std::span<std::byte const> in, std::span<std::byte> out)
  {
    if(at % 16 != 0 or in.size() % 16 != 0 or at / 4096 != (at + in.size() - 1) / 4096)
    {
      ++bad_calls;
    }
    transformed += in.size();
    for(std::size_t index = 0; index < in.size(); ++index)
    {
      auto const where = at + static_cast<address>(index);
      auto const kind  = kind_at(where);
      if(not kind)
      {
        out[index] = in[index];
      }
      else if(*kind == filter_range::key_error)
      {
        out[index] = std::byte{0};
      }
      else
      {
        out[index] = in[index] ^ static_cast<std::byte>(keystream(where));
      }
    }
  }
};

/**
 * @brief A serial flash controller in memory-mapped mode, the shape of an OCTOSPI or QUADSPI
 *        model: a 4 MB `derived`, `routed`, executable window over a 1 MB device array.
 *        `CTRL` bit 0 starts memory-mapped mode, 0 aborts it, bit 1 lets stores reach the device.
 *        `DATA` is log2 of the device size, 0 for the whole array, the extent rounded up to the
 *        engine page. A store programs the array by AND, as NOR programming clears bits, and the
 *        window follows. A filter change disarms the watches and views of the old ranges before
 *        it arms the new ones.
 */
class serial_flash final : public inert_model
{
public:
  /** @brief Bank address. */
  static constexpr address bank = 0x9000'0000;
  /** @brief Window size. */
  static constexpr std::uint32_t window_size = 4u << 20;
  /** @brief Device array size. */
  static constexpr std::uint32_t array_size = 1u << 20;
  /** @brief Engine page of the core test part, the smallest extent. */
  static constexpr std::uint32_t page_size = 0x400;
  /** @brief `CTRL` bit starting memory-mapped mode. */
  static constexpr std::uint32_t mapped = 1u;
  /** @brief `CTRL` bit letting stores reach the device. */
  static constexpr std::uint32_t writes = 2u;

  /**
   * @brief Declares the window.
   * @param ctx Context of the model, kept.
   * @param data_view Whether the window is declared with `data_view`, for an execute-only range.
   */
  serial_flash(periph::model_context& ctx, bool data_view)
      : context{&ctx}, array(array_size, std::byte{0xff})
  {
    window = &ctx.declare_window({
        .name       = "OCTO",
        .start      = bank,
        .size       = window_size,
        .store      = core::window_store::routed,
        .executable = true,
        .derived    = true,
        .data_view  = data_view,
    });
  }

  /** @brief Context the model was built with. */
  periph::model_context* context{};
  /** @brief The window. */
  core::device_window* window{};
  /** @brief Device array, erased to 0xFF. */
  std::vector<std::byte> array;
  /** @brief `CTRL`. */
  std::uint32_t ctrl{};
  /** @brief `DATA`, log2 of the device size. */
  std::uint32_t device_log2{};
  /** @brief Window bytes refilled. */
  std::uint64_t refilled{};
  /** @brief States of the window at the start of each load(). */
  std::vector<core::window_mode> at_load;

  /** @brief A store the model took. */
  struct seen_store
  {
    /** @brief Address. */
    address addr{};
    /** @brief Size. */
    std::uint8_t size{};
    /** @brief Value. */
    std::uint32_t value{};
    /** @brief Initiator. */
    initiator by{};

    /** @brief Member-wise equality. */
    friend auto operator==(seen_store const&, seen_store const&) -> bool = default;
  };

  /** @brief Stores taken, in order. */
  std::vector<seen_store> stores;

  /**
   * @brief Registers a read filter, refills the window through it and sets its watches and
   *        views.
   * @param filter The filter, which outlives the model.
   * @return False, changing nothing, when a filter is already registered.
   */
  auto attach(xor_filter& filter) -> bool
  {
    if(filter_ != nullptr)
    {
      return false;
    }
    filter_ = &filter;
    apply();
    return true;
  }

  /**
   * @brief Takes a change of the filter over [@p first, @p first + @p size): refills that range
   *        only and sets the watches and views again.
   * @param first First bus address.
   * @param size Bytes.
   */
  void filter_changed(address first, std::uint32_t size)
  {
    if((ctrl & mapped) == 0)
    {
      return;
    }
    refill(static_cast<std::uint32_t>(first - bank), size);
    arm_filter();
  }

  /**
   * @brief Extent of the mapping, the device size clipped to the array and rounded up to the
   *        engine page.
   */
  [[nodiscard]] auto extent() const -> std::uint32_t
  {
    if(device_log2 == 0 or device_log2 >= 32)
    {
      return array_size;
    }
    return std::max(std::min(std::uint32_t{1} << device_log2, array_size), page_size);
  }

  /**
   * @brief Refills [@p offset, @p offset + @p size) of the window from the array, through the
   *        filter, in calls 16-byte aligned that never cross a 4096-byte boundary.
   * @param offset First byte, a window offset.
   * @param size Bytes.
   */
  void refill(std::uint32_t offset, std::uint32_t size)
  {
    auto const first = offset & ~std::uint32_t{15};
    auto const end   = std::min((offset + size + 15) & ~std::uint32_t{15}, extent());
    auto       bytes = window->bytes();
    for(auto at = first; at < end;)
    {
      auto const next = std::min((at | 0xfffu) + 1, end);
      auto const in   = std::span<std::byte const>{array}.subspan(at, next - at);
      auto const out  = bytes.subspan(at, next - at);
      if(filter_ != nullptr)
      {
        filter_->transform(bank + at, in, out);
      }
      else
      {
        std::ranges::copy(in, out.begin());
      }
      at = next;
    }
    if(end > first)
    {
      refilled += end - first;
      window->wrote(first, end - first);
    }
  }

  [[nodiscard]] auto claims() const -> std::vector<std::string> override
  {
    return {"DATA", "CTRL"};
  }

  auto on_write(
      periph::register_file&,
      std::uint32_t offset,
      std::uint8_t,
      std::uint32_t,
      std::uint32_t value,
      periph::access_ctx) -> std::expected<void, bus_error> override
  {
    if(offset == data_offset)
    {
      device_log2 = value;
    }
    else if(offset == ctrl_offset)
    {
      ctrl = value;
      apply();
    }
    return {};
  }

  void reset(periph::register_file&, reset_kind) override
  {
    ctrl        = 0;
    device_log2 = 0;
    apply();
  }

  void save(std::vector<std::byte>& out) const override
  {
    auto const put = [&out](std::uint32_t word) {
      auto const at = out.size();
      out.resize(at + 4);
      std::memcpy(out.data() + at, &word, 4);
    };
    put(ctrl);
    put(device_log2);
    out.insert(out.end(), array.begin(), array.end());
  }

  void load(std::span<std::byte const> in) override
  {
    at_load.push_back(window->state().mode);
    std::memcpy(&ctrl, in.data(), 4);
    std::memcpy(&device_log2, in.data() + 4, 4);
    std::ranges::copy(in.subspan(8, array_size), array.begin());
    apply();
  }

  auto on_memory_write(
      region_desc const&,
      address            addr,
      std::uint8_t       size,
      std::uint32_t      value,
      periph::access_ctx ctx) -> std::expected<void, bus_error> override
  {
    stores.push_back({addr, size, value, ctx.by});
    auto const offset = static_cast<std::uint32_t>(addr - bank);
    if(filter_ != nullptr
       and filter_->enc
       and size == 4
       and filter_->kind_at(addr) == filter_range::decrypt)
    {
      auto const cipher = filter_->encrypt_word(addr, value);
      std::memcpy(window->bytes().data() + offset, &cipher, 4);
      window->wrote(offset, 4);
      return {};
    }
    for(std::uint32_t index = 0; index < size; ++index)
    {
      array[offset + index] &= static_cast<std::byte>(value >> (8 * index));
    }
    refill(offset, size);
    return {};
  }

  void on_memory_read(region_desc const&, address addr, std::uint8_t, periph::access_ctx) override
  {
    if(filter_ != nullptr and filter_->kind_at(addr) == filter_range::key_error)
    {
      ++filter_->keif;
    }
  }

  auto on_window_load(core::device_window&, address addr, std::uint8_t, periph::access_ctx)
      -> std::optional<std::uint64_t> override
  {
    if(filter_ != nullptr and filter_->kind_at(addr) == filter_range::execute_only)
    {
      ++filter_->xoneif;
      return 0;
    }
    return std::nullopt;
  }

private:
  void apply()
  {
    if((ctrl & mapped) == 0)
    {
      window->set_state({});
      return;
    }
    refill(0, extent());
    window->set_state({
        .mode  = core::window_mode::open,
        .write = (ctrl & writes) != 0,
        .first = 0,
        .size  = extent(),
    });
    arm_filter();
  }

  void arm_filter()
  {
    if(filter_ == nullptr)
    {
      return;
    }
    for(auto const& one : armed_)
    {
      auto const offset = static_cast<std::uint32_t>(one.first - bank);
      if(one.kind == filter_range::key_error)
      {
        window->watch_loads(offset, one.size, false);
      }
      else if(one.kind == filter_range::execute_only)
      {
        window->set_load_view(offset, one.size, core::load_view::normal);
      }
    }
    armed_ = filter_->ranges;
    for(auto const& one : filter_->ranges)
    {
      auto const offset = static_cast<std::uint32_t>(one.first - bank);
      if(one.kind == filter_range::key_error)
      {
        window->watch_loads(offset, one.size, true);
      }
      else if(one.kind == filter_range::execute_only)
      {
        window->set_load_view(offset, one.size, core::load_view::notify);
      }
    }
  }

  xor_filter*                    filter_{};
  std::vector<xor_filter::range> armed_;
};

/** @brief Declaration options of one bank of a memory_banks controller. */
struct bank_option
{
  /** @brief Byte every address holds at construction and after a power cycle. */
  std::optional<std::uint8_t> fill{};
  /** @brief Whether the bytes survive a power cycle. */
  bool retain{};
  /** @brief Whether the bank is in the Secure address space. */
  bool secure{};
};

/**
 * @brief A bank controller of external memories, the shape of an FMC or FSMC model: four 64 MB
 *        `direct` executable windows. `CTRL` holds a nibble per bank, bank n at bits 4n to 4n+3:
 *        `MBKEN` opens the bank, `WREN` lets stores in, `FACCEN` clear leaves an enabled bank with
 *        no device, floating.
 */
class memory_banks final : public inert_model
{
public:
  /** @brief Address of bank 0. */
  static constexpr address base = 0x6000'0000;
  /** @brief Bank size. */
  static constexpr std::uint32_t bank_size = 64u << 20;
  /** @brief Bank count. */
  static constexpr std::size_t banks = 4;
  /** @brief Nibble bit enabling the bank. */
  static constexpr std::uint32_t mbken = 1u;
  /** @brief Nibble bit enabling stores. */
  static constexpr std::uint32_t wren = 2u;
  /** @brief Nibble bit telling a device answers. */
  static constexpr std::uint32_t faccen = 4u;

  /** @brief `CTRL` value setting @p bits for bank @p index. */
  static constexpr auto bits(std::size_t index, std::uint32_t bits) -> std::uint32_t
  {
    return bits << (4 * index);
  }

  /** @brief Address of bank @p index. */
  static constexpr auto bank(std::size_t index) -> address
  {
    return base + static_cast<address>(index) * bank_size;
  }

  /**
   * @brief Declares the four banks.
   * @param ctx Context of the model.
   * @param options Per-bank options.
   */
  memory_banks(periph::model_context& ctx, std::array<bank_option, banks> const& options)
  {
    for(std::size_t index = 0; index < banks; ++index)
    {
      windows[index] = &ctx.declare_window({
          .name       = "BANK" + std::to_string(index + 1),
          .start      = bank(index),
          .size       = bank_size,
          .store      = core::window_store::direct,
          .executable = true,
          .retain     = options[index].retain,
          .secure     = options[index].secure,
          .fill       = options[index].fill,
      });
    }
  }

  /** @brief The banks' windows. */
  std::array<core::device_window*, banks> windows{};
  /** @brief `CTRL`. */
  std::uint32_t ctrl{};
  /** @brief Modes of the windows at the start of each load(). */
  std::vector<std::array<core::window_mode, banks>> at_load;

  [[nodiscard]] auto claims() const -> std::vector<std::string> override
  {
    return {"CTRL"};
  }

  auto on_write(
      periph::register_file&,
      std::uint32_t offset,
      std::uint8_t,
      std::uint32_t,
      std::uint32_t value,
      periph::access_ctx) -> std::expected<void, bus_error> override
  {
    if(offset == ctrl_offset)
    {
      ctrl = value;
      apply();
    }
    return {};
  }

  void reset(periph::register_file&, reset_kind) override
  {
    ctrl = 0;
    apply();
  }

  void save(std::vector<std::byte>& out) const override
  {
    out.resize(4);
    std::memcpy(out.data(), &ctrl, 4);
  }

  void load(std::span<std::byte const> in) override
  {
    std::array<core::window_mode, banks> modes{};
    for(std::size_t index = 0; index < banks; ++index)
    {
      modes[index] = windows[index]->state().mode;
    }
    at_load.push_back(modes);
    std::memcpy(&ctrl, in.data(), 4);
    apply();
  }

private:
  void apply()
  {
    for(std::size_t index = 0; index < banks; ++index)
    {
      auto const nibble = (ctrl >> (4 * index)) & 0xfu;
      if((nibble & mbken) == 0)
      {
        windows[index]->set_state({});
      }
      else if((nibble & faccen) == 0)
      {
        windows[index]->set_state({.mode = core::window_mode::floating});
      }
      else
      {
        windows[index]->set_state({.mode = core::window_mode::open, .write = (nibble & wren) != 0});
      }
    }
  }
};

/**
 * @brief A bus firewall that reads model_context::windows() at its first call and refuses every
 *        fetch and data access of a window declared `secure`, whatever the attributes: the core
 *        test part has no TrustZone, so the toy stands for a TrustZone rule on a window, such as
 *        the TZSC watermark of a window, with a verdict that refuses every access it is asked
 *        about.
 */
class window_firewall final : public periph::bus_firewall
{
public:
  /** @brief Takes the context whose windows it reads. */
  explicit window_firewall(periph::model_context& ctx) : context_{&ctx}
  {}

  /** @brief Names of the Secure windows it resolved, empty before its first call. */
  std::vector<std::string> secure_names;
  /** @brief memory_page calls. */
  int page_calls{};
  /** @brief check_memory calls. */
  int memory_calls{};

  auto check_peripheral(std::size_t, bus_attrs, arch::memory_op) -> periph::bus_verdict override
  {
    return periph::bus_verdict::allow;
  }

  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return true;
  }

  auto memory_page(address page, std::uint32_t, address, bus_attrs, arch::memory_op)
      -> periph::page_verdict override
  {
    ++page_calls;
    if(secure_at(page))
    {
      return {.filter_data = true, .deny_fetch = true};
    }
    return {};
  }

  auto check_memory(address at, std::uint8_t, bus_attrs, arch::memory_op)
      -> periph::bus_verdict override
  {
    ++memory_calls;
    if(secure_at(at))
    {
      return periph::bus_verdict::bus_error;
    }
    return periph::bus_verdict::allow;
  }

private:
  auto secure_at(address at) -> bool
  {
    if(not resolved_)
    {
      resolved_ = true;
      for(auto const& info : context_->windows())
      {
        if(info.secure)
        {
          secure_.push_back({.name = info.name, .start = info.start, .size = info.size});
          secure_names.push_back(info.name);
        }
      }
    }
    return std::ranges::any_of(secure_, [at](address_range const& range) {
      return at >= range.start and at - range.start < range.size;
    });
  }

  periph::model_context*     context_{};
  bool                       resolved_{};
  std::vector<address_range> secure_;
};

/** @brief A model with no register that installs a window_firewall, as a TZSC does. */
class firewall_owner final : public inert_model
{
public:
  /** @brief Installs the firewall. */
  explicit firewall_owner(periph::model_context& ctx) : firewall{ctx}
  {
    ctx.install_firewall(firewall);
  }

  /** @brief The firewall. */
  window_firewall firewall;
};
}
