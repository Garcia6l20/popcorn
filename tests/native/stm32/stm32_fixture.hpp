#pragma once

#include "../support/machine_fixture.hpp"

#include <popcorn/arch/armv8m/armv8m.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/builtin.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace popcorn::testing
{
/** @brief The STM32U575 description built from ST's files, `POPCORN_U575_DESC`, read once. */
inline auto u575() -> part_description const&
{
  static auto const desc = description_from("POPCORN_U575_DESC");
  return desc;
}

/** @brief The shipped STM32U575CGUx description, `POPCORN_U575CGU_DESC`: the 48-pin package, 7 of
 *         the 16 LPGPIO1 pads bonded. */
inline auto u575cgu() -> part_description const&
{
  static auto const desc = description_from("POPCORN_U575CGU_DESC");
  return desc;
}

/** @brief The shipped STM32U585AIIx description, `POPCORN_U585_DESC`, read once. */
inline auto u585() -> part_description const&
{
  static auto const desc = description_from("POPCORN_U585_DESC");
  return desc;
}

/** @brief The STM32H573 description built from ST's files, `POPCORN_H573_DESC`, read once. */
inline auto h573() -> part_description const&
{
  static auto const desc = description_from("POPCORN_H573_DESC");
  return desc;
}

/** @brief The STM32L152RETx description built from ST's files, `POPCORN_L152RE_DESC`, read once. */
inline auto l152re() -> part_description const&
{
  static auto const desc = description_from("POPCORN_L152RE_DESC");
  return desc;
}

/** @brief The STM32L152RBTx description built from ST's files, `POPCORN_L152RB_DESC`, read once. */
inline auto l152rb() -> part_description const&
{
  static auto const desc = description_from("POPCORN_L152RB_DESC");
  return desc;
}

/** @brief The STM32L152RCTx description built from ST's files, `POPCORN_L152RC_DESC`, read once:
 *         Cat.3 on DIE427, ports without `GPIOx_BRR`. */
inline auto l152rc() -> part_description const&
{
  static auto const desc = description_from("POPCORN_L152RC_DESC");
  return desc;
}

/** @brief The shipped STM32L476RCTx description, `POPCORN_L476RC_DESC`, read once: DIE415, 256 KB
 *         flash, SRAM1 96 KB, SRAM2 32 KB. */
inline auto l476rc() -> part_description const&
{
  static auto const desc = description_from("POPCORN_L476RC_DESC");
  return desc;
}

/** @brief Whether the configure built the unshipped STM32L152RDTx description, Cat.4: its
 *         `POPCORN_L152RD_DESC` path is set and not `None`. */
inline auto has_l152rd() -> bool
{
  char const* const path = std::getenv("POPCORN_L152RD_DESC");
  return path != nullptr and std::string_view{path} != "None";
}

/** @brief Machine options of the STM32 tests: faults and spins stop the run. */
inline auto stm32_options() -> core::machine_options
{
  core::machine_options options;
  options.faults         = arch::fault_policy::stop;
  options.spin_threshold = 1'000'000;
  options.hidden_models  = periph::stm32::hidden_models(periph::stm32::board{});
  return options;
}

/** @brief Tag of the stm32_fixture constructor that leaves the machine unreset. */
struct no_reset_t
{};

/** @brief Selects the stm32_fixture constructor that leaves the machine unreset. */
inline constexpr no_reset_t no_reset{};

/** @brief Machine over the Cortex-M module and the built-in STM32 models, a firmware loaded. */
struct stm32_fixture
{
  /** @brief Firmware loaded. */
  std::string firmware_name;
  /** @brief The machine. */
  std::unique_ptr<core::machine> target;

  /**
   * @brief Registers the built-in models, builds the machine, loads and resets.
   * @param desc Description.
   * @param name Firmware to load.
   * @param options Machine options.
   */
  stm32_fixture(
      part_description      desc,
      std::string_view      name,
      core::machine_options options = stm32_options())
      : firmware_name{name}
  {
    periph::stm32::register_builtin_models();
    target = std::make_unique<core::machine>(
        std::move(desc), arch::armv8m::factory(), std::move(options));
    target->load(elf(firmware_name));
    target->reset();
  }

  /**
   * @brief Registers the built-in models, builds the machine and loads, with no reset, as
   *        `MachineDescription.machine()` gives it before `Machine.load_snapshot`.
   * @param desc Description.
   * @param name Firmware to load.
   * @param options Machine options.
   */
  stm32_fixture(
      no_reset_t,
      part_description      desc,
      std::string_view      name,
      core::machine_options options = stm32_options())
      : firmware_name{name}
  {
    periph::stm32::register_builtin_models();
    target = std::make_unique<core::machine>(
        std::move(desc), arch::armv8m::factory(), std::move(options));
    target->load(elf(firmware_name));
  }

  /** @brief Writes a core register by name. */
  void set(std::string_view name, std::uint64_t value) const
  {
    target->regs().write(*target->regs().find(name), value);
  }

  /**
   * @brief Value of a register field, resolved by name from the description.
   * @param peripheral Instance name.
   * @param reg Register name.
   * @param field Field name.
   */
  [[nodiscard]] auto
      field(std::string_view peripheral, std::string_view reg, std::string_view field) const
      -> std::uint32_t
  {
    auto const& regs  = target->peripheral(peripheral);
    auto const  found = popcorn::find_register(regs.description(), reg);
    REQUIRE(found != nullptr);
    auto const bits = std::ranges::find(found->fields, field, &field_desc::name);
    REQUIRE(bits != found->fields.end());
    auto const mask = bits->width >= 32 ? ~std::uint32_t{} : (std::uint32_t{1} << bits->width) - 1u;
    return (regs.peek(found->offset & ~3u) >> (8 * (found->offset % 4) + bits->lsb)) & mask;
  }

  /** @brief Runs one slice. */
  auto run(core::slice_request const& request) const -> core::slice_result
  {
    return target->run_slice(request);
  }

  /** @brief Runs one slice with a 60 s wall budget and requires a stop. */
  auto run_to_stop(core::slice_request&& request = {.max_instructions = icount{100'000'000}}) const
      -> stop
  {
    return run_to_stop(request);
  }

  /** @brief Runs one slice with a 60 s wall budget, set in @p request, and requires a stop. */
  auto run_to_stop(core::slice_request& request) const -> stop
  {
    request.wall_budget = std::chrono::seconds{60};
    auto const result   = target->run_slice(request);
    REQUIRE(result.stopped.has_value());
    return *result.stopped;
  }

  /** @brief Virtual time of the machine. */
  [[nodiscard]] auto now() const -> vtime
  {
    return target->virtual_clock().time();
  }

  /**
   * @brief Runs for @p ps of virtual time and requires the run to stop on the time limit.
   * @param ps Duration in picoseconds.
   * @param budget Instruction cap of the slice.
   */
  void run_for(std::uint64_t ps, icount budget = icount{1'000'000'000}) const
  {
    REQUIRE(
        run_to_stop({.max_instructions = budget, .until_time = vtime{now().ps + ps}}).reason
        == stop_reason::time);
  }

  /**
   * @brief Whether an interrupt is pending in the NVIC.
   * @param irq External interrupt number.
   */
  [[nodiscard]] auto pending(std::uint32_t irq) const -> bool
  {
    auto const word = target->mem().read(0xe000'e200u + 4 * (irq / 32), 4);
    REQUIRE(word.has_value());
    return ((*word >> (irq % 32)) & 1u) != 0;
  }

  /** @brief The firmware's `log_buf` words up to `log_len`. */
  [[nodiscard]] auto log() const -> std::vector<std::uint32_t>
  {
    auto const                 count = read(sym(firmware_name, "log_len"));
    auto const                 base  = sym(firmware_name, "log_buf");
    std::vector<std::uint32_t> out;
    for(std::uint32_t index = 0; index < count and index < 256; ++index)
    {
      out.push_back(read(base + 4 * index));
    }
    return out;
  }

  /**
   * @brief Model of a peripheral as the type a test expects.
   * @tparam T Model type.
   * @param name Peripheral instance name.
   * @return The model, null when none serves the peripheral or it is not a @p T.
   */
  template <typename T> [[nodiscard]] auto model_of(std::string_view name) const -> T*
  {
    return dynamic_cast<T*>(target->model(name));
  }

private:
  [[nodiscard]] auto read(address at) const -> std::uint32_t
  {
    auto const value = target->mem().read(at, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }
};

/** @brief An RCC register and enable field, such as `{"APB2ENR", "SPI1EN"}`. */
using clock_bit = std::pair<std::string_view, std::string_view>;

/**
 * @brief Sets RCC bus clock enable bits, as firmware does before it touches a peripheral, with a
 *        debugger write of each RCC register, so the RCC model sees the write.
 * @param target Machine to write.
 * @param bits Register and field names, such as `{"APB2ENR", "SPI1EN"}`.
 */
inline void enable_clocks(
    core::machine&                                                 target,
    std::span<std::pair<std::string_view, std::string_view> const> bits)
{
  auto const& rcc = target.peripheral("RCC").description();
  for(auto const& [reg, field] : bits)
  {
    auto const* const found = popcorn::find_register(rcc, reg);
    REQUIRE_MESSAGE(found != nullptr, reg);
    auto const at = std::ranges::find(found->fields, field, &field_desc::name);
    REQUIRE_MESSAGE(at != found->fields.end(), field);
    auto const address = rcc.base + found->offset;
    auto const old     = target.mem().read(address, 4);
    REQUIRE(old.has_value());
    REQUIRE(target.mem().write(address, 4, *old | (std::uint32_t{1} << at->lsb)).has_value());
  }
}

/** @brief enable_clocks() over a braced list of register and field names. */
inline void enable_clocks(
    core::machine&                                                       target,
    std::initializer_list<std::pair<std::string_view, std::string_view>> bits)
{
  enable_clocks(target, std::span{bits.begin(), bits.size()});
}

/**
 * @brief Sets or clears a DBGMCU freeze field, found by its SVD name in any DBGMCU register.
 * @param f Machine to write.
 * @param name Field name, such as `DBG_IWDG_STOP`.
 * @param on Value of the bit.
 */
inline void set_debug_freeze(stm32_fixture const& f, std::string_view name, bool on)
{
  auto const& desc = f.target->peripheral("DBGMCU").description();
  for(auto const& reg : desc.registers)
  {
    auto const field = std::ranges::find(reg.fields, name, &field_desc::name);
    if(field != reg.fields.end())
    {
      auto const at  = desc.base + reg.offset;
      auto const old = f.target->mem().read(at, 4);
      REQUIRE(old.has_value());
      auto const bit = std::uint32_t{1} << field->lsb;
      REQUIRE(f.target->mem().write(at, 4, on ? (*old | bit) : (*old & ~bit)).has_value());
      return;
    }
  }
  FAIL("no DBGMCU field " << name);
}

/**
 * @brief Whether a DBGMCU freeze field is set.
 * @param f Machine to read.
 * @param name Field name, such as `DBG_IWDG_STOP`.
 */
inline auto debug_freeze_set(stm32_fixture const& f, std::string_view name) -> bool
{
  auto const& desc = f.target->peripheral("DBGMCU").description();
  for(auto const& reg : desc.registers)
  {
    auto const field = std::ranges::find(reg.fields, name, &field_desc::name);
    if(field != reg.fields.end())
    {
      auto const value = f.target->mem().read(desc.base + reg.offset, 4);
      REQUIRE(value.has_value());
      return (*value >> field->lsb & 1u) != 0;
    }
  }
  FAIL("no DBGMCU field " << name);
  return false;
}

/**
 * @brief Writes one RCC peripheral reset bit, as firmware does.
 * @param f Machine.
 * @param reg Reset register, such as `RCC_AHB2RSTR1`.
 * @param bit Reset field, such as `RNGRST`.
 * @param level 1 to hold the peripheral in reset, 0 to release it. Other bits of @p reg are 0.
 */
inline void rcc_reset_write(
    stm32_fixture const& f,
    std::string_view     reg,
    std::string_view     bit,
    std::uint32_t        level)
{
  auto const& desc  = f.target->peripheral("RCC").description();
  auto const* found = find_register(desc, reg);
  REQUIRE(found != nullptr);
  auto const field = std::ranges::find(found->fields, bit, &field_desc::name);
  REQUIRE(field != found->fields.end());
  REQUIRE(f.target->mem().write(desc.base + found->offset, 4, level << field->lsb).has_value());
}

/**
 * @brief Sets then clears one RCC peripheral reset bit, as LL_xxx_DeInit does.
 * @param f Machine.
 * @param reg Reset register, such as `RCC_AHB2RSTR1`.
 * @param bit Reset field, such as `RNGRST`.
 */
inline void rcc_reset_pulse(stm32_fixture const& f, std::string_view reg, std::string_view bit)
{
  rcc_reset_write(f, reg, bit, 1);
  rcc_reset_write(f, reg, bit, 0);
}

/**
 * @brief An integer of a model's saved state, found in its bson save by path. Reads the bson
 *        element layout directly, so any element type the save holds can be skipped.
 * @param target Machine.
 * @param instance Peripheral whose model saves the state.
 * @param path Dot-separated keys, an array index being its decimal key, such as
 *        `block.0.generation`.
 * @return The integer, nullopt when the save has no such key.
 */
inline auto saved_integer(core::machine& target, std::string_view instance, std::string_view path)
    -> std::optional<std::int64_t>
{
  auto* const model = target.model(instance);
  REQUIRE(model != nullptr);
  std::vector<std::byte> bytes;
  model->save(bytes);
  auto const read = [&](std::size_t at, std::size_t size) {
    REQUIRE(at + size <= bytes.size());
    std::uint64_t value = 0;
    for(std::size_t index = 0; index < size; ++index)
    {
      value |= std::to_integer<std::uint64_t>(bytes[at + index]) << (8 * index);
    }
    return value;
  };
  std::size_t document = 0;
  while(true)
  {
    auto const dot = path.find('.');
    auto const key = path.substr(0, dot);
    auto const end = document + read(document, 4) - 1;
    auto       at  = document + 4;
    auto       hit = std::optional<std::pair<std::uint8_t, std::size_t>>{};
    while(at < end)
    {
      auto const type = static_cast<std::uint8_t>(read(at, 1));
      auto       name = std::string{};
      for(at += 1; bytes[at] != std::byte{0}; ++at)
      {
        name.push_back(static_cast<char>(bytes[at]));
      }
      at += 1;
      if(name == key)
      {
        hit = std::pair{type, at};
        break;
      }
      switch(type)
      {
        case 0x01:
        case 0x09:
        case 0x11:
        case 0x12:
          at += 8;
          break;
        case 0x02:
          at += 4 + read(at, 4);
          break;
        case 0x03:
        case 0x04:
          at += read(at, 4);
          break;
        case 0x05:
          at += 5 + read(at, 4);
          break;
        case 0x08:
          at += 1;
          break;
        case 0x0A:
          break;
        case 0x10:
          at += 4;
          break;
        case 0x13:
          at += 16;
          break;
        default:
          FAIL("an unknown bson element type");
      }
    }
    if(not hit)
    {
      return std::nullopt;
    }
    if(dot == std::string_view::npos)
    {
      auto const [type, value] = *hit;
      if(type == 0x10)
      {
        return std::int64_t{static_cast<std::int32_t>(read(value, 4))};
      }
      REQUIRE((type == 0x12 or type == 0x11));
      return static_cast<std::int64_t>(read(value, 8));
    }
    REQUIRE((hit->first == 0x03 or hit->first == 0x04));
    document = hit->second;
    path     = path.substr(dot + 1);
  }
}

/** @brief saved_integer() on the machine of @p f. */
inline auto saved_integer(stm32_fixture const& f, std::string_view instance, std::string_view path)
    -> std::optional<std::int64_t>
{
  return saved_integer(*f.target, instance, path);
}

/**
 * @brief Whether the event queue holds an event of @p instance's model with @p kind and
 *        @p payload.
 * @param f Machine.
 * @param instance Peripheral whose model scheduled the event.
 * @param kind Event kind as the model schedules it.
 * @param payload Event payload.
 */
inline auto queued_event(
    stm32_fixture const& f,
    std::string_view     instance,
    std::uint32_t        kind,
    std::uint64_t        payload) -> bool
{
  auto const& units = f.target->description().peripherals;
  auto const  found = std::ranges::find(units, instance, &peripheral_desc::name);
  REQUIRE(found != units.end());
  auto const owner = static_cast<std::uint32_t>(found - units.begin());
  return std::ranges::any_of(f.target->snapshot().data().events.pending, [&](auto const& event) {
    return event.id.owner == owner and event.id.kind == kind and event.payload == payload;
  });
}
}
