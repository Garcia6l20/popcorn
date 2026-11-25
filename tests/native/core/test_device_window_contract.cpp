#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/core/window.hpp>
#include <popcorn/image/image.hpp>
#include <popcorn/periph/model.hpp>

#include "../../../native/src/core/machine_impl.hpp"
#include "../support/machine_fixture.hpp"
#include "../support/test_arch.hpp"
#include "window_consumers.hpp"

#include <doctest/doctest.h>

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::bus_error;
using popcorn::initiator;
using popcorn::stop_reason;
using popcorn::testing::consumers::bank_option;
using popcorn::testing::consumers::ctrl_offset;
using popcorn::testing::consumers::data_offset;
using popcorn::testing::consumers::filter_range;
using popcorn::testing::consumers::firewall_owner;
using popcorn::testing::consumers::memory_banks;
using popcorn::testing::consumers::serial_flash;
using popcorn::testing::consumers::xor_filter;

constexpr popcorn::address sram_code = 0x2000'0400;
constexpr popcorn::address scratch   = 0x2000'1000;
constexpr popcorn::address ctrl_reg  = 0x4001'0000 + ctrl_offset;
constexpr popcorn::address data_reg  = 0x4001'0000 + data_offset;
constexpr popcorn::address load_stub = sram_code;
constexpr popcorn::address save_stub = sram_code + 0x20;

constexpr popcorn::bus_attrs dma{.by = initiator::dma};
constexpr popcorn::bus_attrs filtered{.by = initiator::debugger, .filtered = true};
constexpr popcorn::bus_attrs raw{.by = initiator::debugger};

constexpr std::uint32_t bank_open = memory_banks::mbken | memory_banks::wren | memory_banks::faccen;

template <typename Model> struct rig
{
  Model*                         model = nullptr;
  std::unique_ptr<core::machine> target;

  template <typename Make>
  explicit rig(Make make, bool live = false, core::machine_options options = {})
  {
    options.models.emplace(
        "TESTDEV",
        [this, make](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&)
            -> std::shared_ptr<popcorn::periph::model> {
          auto made = make(ctx);
          model     = made.get();
          return made;
        });
    target = std::make_unique<core::machine>(
        popcorn::testing::m33(), popcorn::testing::test_arch_factory(), std::move(options));
    if(live)
    {
      core::machine_internals::set_budget_off(*target, true);
    }
    put16(load_stub, {0x6808, 0xbe00});
    put16(save_stub, {0x6008, 0xbe00});
  }

  rig(rig const&)                    = delete;
  auto operator=(rig const&) -> rig& = delete;

  auto services() -> core::machine_services&
  {
    return core::machine_internals::services(*target);
  }

  void put16(popcorn::address at, std::vector<std::uint16_t> const& code)
  {
    std::vector<std::byte> bytes;
    for(auto const half : code)
    {
      bytes.push_back(static_cast<std::byte>(half & 0xffu));
      bytes.push_back(static_cast<std::byte>(half >> 8));
    }
    REQUIRE(target->mem().write_block(at, bytes));
  }

  void poke(popcorn::address at, std::uint32_t value)
  {
    REQUIRE(target->mem().write(at, 4, value).has_value());
  }

  void set(std::string_view name, std::uint64_t value)
  {
    auto const registers = target->regs();
    registers.write(*registers.find(name), value);
  }

  auto reg(std::string_view name) -> std::uint64_t
  {
    auto const registers = target->regs();
    return registers.read(*registers.find(name));
  }

  auto run_to_stop(popcorn::address at) -> popcorn::stop
  {
    set("pc", at);
    for(int slices = 0; slices < 20; ++slices)
    {
      auto const slice = target->run_slice({.wall_budget = std::chrono::seconds{5}});
      if(slice.stopped)
      {
        return *slice.stopped;
      }
    }
    return {};
  }

  auto load(popcorn::address at) -> popcorn::stop
  {
    set("r1", at);
    set("r0", 0xdead'beef);
    return run_to_stop(load_stub);
  }

  auto store(popcorn::address at, std::uint32_t value) -> popcorn::stop
  {
    set("r1", at);
    set("r0", value);
    return run_to_stop(save_stub);
  }
};

auto flash(bool data_view = false)
{
  return [data_view](popcorn::periph::model_context& ctx) {
    return std::make_shared<serial_flash>(ctx, data_view);
  };
}

auto banks(std::array<bank_option, memory_banks::banks> options = {})
{
  return [options](popcorn::periph::model_context& ctx) {
    return std::make_shared<memory_banks>(ctx, options);
  };
}

void program(serial_flash& device, std::uint32_t offset, std::vector<std::uint16_t> const& code)
{
  for(auto const [index, half] : std::views::enumerate(code))
  {
    auto const at        = offset + static_cast<std::uint32_t>(index) * 2;
    device.array[at]     = static_cast<std::byte>(half & 0xffu);
    device.array[at + 1] = static_cast<std::byte>(half >> 8);
  }
}

void program_plain(
    serial_flash&                     device,
    xor_filter const&                 filter,
    std::uint32_t                     offset,
    std::vector<std::uint16_t> const& code)
{
  program(device, offset, code);
  for(std::uint32_t at = offset; at < offset + code.size() * 2; ++at)
  {
    device.array[at] =
        filter.encrypt(serial_flash::bank + at, std::to_integer<std::uint8_t>(device.array[at]));
  }
}

auto word_at(std::span<std::byte const> bytes, std::size_t at) -> std::uint32_t
{
  std::uint32_t word = 0;
  for(std::size_t index = 0; index < 4; ++index)
  {
    word |= std::uint32_t{std::to_integer<std::uint8_t>(bytes[at + index])} << (8 * index);
  }
  return word;
}

auto resident_pages(std::span<std::byte> bytes) -> std::size_t
{
  auto const                 page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  std::vector<unsigned char> resident((bytes.size() + page - 1) / page);
  REQUIRE(::mincore(bytes.data(), bytes.size(), resident.data()) == 0);
  return static_cast<std::size_t>(
      std::ranges::count_if(resident, [](unsigned char flags) { return (flags & 1u) != 0; }));
}

auto image_of(core::snapshot const& saved, std::string_view name) -> core::memory_image const*
{
  auto const& memory = saved.data().memory;
  auto const  found  = std::ranges::find(memory, name, &core::memory_image::region);
  return found == memory.end() ? nullptr : &*found;
}

auto read_back(core::snapshot const& saved) -> core::snapshot
{
  return core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))};
}
}

TEST_CASE(
    "serial flash, gate: popcorn opens the flash window at memory-mapped start, an abort stored "
    "by the loop in it faults the loop at its next iteration, and a reopen resumes")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig<serial_flash> f{flash(), live};
    auto&             device = *f.model;
    CHECK(device.window->state().mode == core::window_mode::closed);
    CHECK(device.window->range().size == serial_flash::window_size);
    REQUIRE(device.context->windows().size() == 1);
    CHECK(device.context->windows()[0].controller == "TESTDEV");
    program(device, 0, {0x3401, 0x3a01, 0x6008, 0xd1fb, 0xbe00});
    CHECK(f.load(serial_flash::bank).reason == stop_reason::fault);
    f.poke(ctrl_reg, serial_flash::mapped);
    CHECK(device.window->state().mode == core::window_mode::open);
    CHECK(device.window->state().size == serial_flash::array_size);
    f.set("r1", scratch);
    f.set("r0", 0);
    f.set("r2", 5);
    f.set("r4", 0);
    CHECK(f.run_to_stop(serial_flash::bank).reason == stop_reason::user);
    CHECK(f.reg("r4") == 5);

    f.set("r1", ctrl_reg);
    f.set("r2", 5);
    f.set("r4", 0);
    CHECK(f.run_to_stop(serial_flash::bank).reason == stop_reason::fault);
    CHECK(f.reg("r4") == 1);
    CHECK(device.window->state().mode == core::window_mode::closed);

    f.poke(ctrl_reg, serial_flash::mapped);
    f.set("r1", scratch);
    f.set("r2", 3);
    f.set("r4", 0);
    CHECK(f.run_to_stop(serial_flash::bank).reason == stop_reason::user);
    CHECK(f.reg("r4") == 3);
  }
}

TEST_CASE(
    "serial flash, refill: popcorn runs the refilled bytes of a sub-range the loop in it programs "
    "after the block boundary, never the old ones")
{
  for(bool const live : {false, true})
  {
    CAPTURE(live);
    rig<serial_flash> f{flash(), live};
    auto&             device = *f.model;
    program(device, 0, {0x2003, 0x1824, 0x800d, 0x3a01, 0xd1fa, 0xbe00});
    f.poke(ctrl_reg, serial_flash::mapped | serial_flash::writes);
    f.set("r1", serial_flash::bank);
    f.set("r5", 0xfffe);
    f.set("r2", 5);
    f.set("r4", 0);
    CHECK(f.run_to_stop(serial_flash::bank).reason == stop_reason::user);
    CHECK(f.reg("r4") == 3 + 4 * 2);
    CHECK(device.stores.size() == 5);
    CHECK(device.array[0] == std::byte{0x02});
    CHECK(f.target->mem().read(serial_flash::bank, 2).value() == 0x2002);
  }
}

TEST_CASE(
    "serial flash, extent: popcorn faults an access past the array, and one past a narrower "
    "device size at the extent end")
{
  rig<serial_flash> f{flash()};
  auto&             device = *f.model;
  auto&             bus    = f.services();
  f.poke(ctrl_reg, serial_flash::mapped);
  constexpr auto end = serial_flash::bank + serial_flash::array_size;
  CHECK(f.load(end - 4).reason == stop_reason::user);
  CHECK(f.reg("r0") == 0xffff'ffff);
  CHECK(f.load(end).reason == stop_reason::fault);
  CHECK(bus.read(end, 4, dma).error() == bus_error::unmapped);
  CHECK(bus.read(end, 4, raw).value() == 0);

  f.poke(data_reg, 16);
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(device.window->state().size == 0x1'0000);
  CHECK(f.load(serial_flash::bank + 0xfffc).reason == stop_reason::user);
  CHECK(f.load(serial_flash::bank + 0x1'0000).reason == stop_reason::fault);
  CHECK(bus.read(serial_flash::bank + 0x1'0000, 4, dma).error() == bus_error::unmapped);

  f.poke(data_reg, 24);
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(device.window->state().size == serial_flash::array_size);
  CHECK(f.load(end).reason == stop_reason::fault);

  f.poke(data_reg, 8);
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(device.window->state().size == serial_flash::page_size);
  CHECK(f.load(serial_flash::bank + serial_flash::page_size - 4).reason == stop_reason::user);
  CHECK(f.load(serial_flash::bank + serial_flash::page_size).reason == stop_reason::fault);
}

TEST_CASE(
    "serial flash, store routing: popcorn routes a CPU and a DMA store to the flash model, which "
    "programs its array and refreshes the window, and a load returns the programmed bytes")
{
  rig<serial_flash> f{flash()};
  auto&             device = *f.model;
  auto&             bus    = f.services();
  program(device, 0x100, {0x5678, 0x1234, 0x3c3c, 0xffa5});
  f.poke(ctrl_reg, serial_flash::mapped | serial_flash::writes);
  CHECK(f.store(serial_flash::bank + 0x100, 0xff00'ff00).reason == stop_reason::user);
  REQUIRE(device.stores.size() == 1);
  CHECK(
      device.stores[0]
      == serial_flash::seen_store{serial_flash::bank + 0x100, 4, 0xff00'ff00, initiator::cpu});
  CHECK(word_at(device.array, 0x100) == 0x1200'5600);
  CHECK(f.load(serial_flash::bank + 0x100).reason == stop_reason::user);
  CHECK(f.reg("r0") == 0x1200'5600);

  CHECK(bus.write(serial_flash::bank + 0x104, 2, 0x0ff0, dma).has_value());
  CHECK(bus.write(serial_flash::bank + 0x106, 1, 0x0f, dma).has_value());
  REQUIRE(device.stores.size() == 3);
  CHECK(
      device.stores[1]
      == serial_flash::seen_store{serial_flash::bank + 0x104, 2, 0x0ff0, initiator::dma});
  CHECK(device.stores[2].size == 1);
  CHECK(bus.read(serial_flash::bank + 0x104, 2, dma).value() == 0x0c30);
  CHECK(bus.read(serial_flash::bank + 0x106, 1, dma).value() == 0x05);
}

TEST_CASE(
    "serial flash, snapshot: popcorn saves no flash window and resumes the code in it after a "
    "restore, the model reopening and refilling it in load()")
{
  rig<serial_flash> f{flash()};
  program(*f.model, 0, {0x3401, 0x3a01, 0xd1fc, 0xbe00});
  f.poke(ctrl_reg, serial_flash::mapped);
  f.set("r2", 100);
  f.set("r4", 0);
  f.set("pc", serial_flash::bank);
  auto const partial = f.target->run_slice({.exact_instructions = popcorn::icount{30}});
  REQUIRE(partial.stopped.has_value());
  CHECK(f.reg("r4") == 10);
  auto const saved = f.target->snapshot();
  CHECK(image_of(saved, "OCTO") == nullptr);

  auto const finish = [](rig<serial_flash>& r) {
    REQUIRE_FALSE(r.model->at_load.empty());
    CHECK(r.model->at_load.back() == core::window_mode::closed);
    CHECK(r.model->window->state().mode == core::window_mode::open);
    auto const pc = r.reg("pc");
    CHECK(pc >= serial_flash::bank);
    CHECK(pc < serial_flash::bank + 8);
    CHECK(r.run_to_stop(pc).reason == stop_reason::user);
    CHECK(r.reg("r4") == 100);
  };
  std::ranges::fill(f.model->window->bytes().first(16), std::byte{0});
  f.model->window->wrote(0, 16);
  f.target->restore(saved);
  finish(f);

  rig<serial_flash> fresh{flash()};
  fresh.target->restore(read_back(saved));
  finish(fresh);
}

TEST_CASE(
    "read filter, decrypted range: popcorn shows the plaintext of a decrypted region through the "
    "filter, in calls 16-byte aligned that never cross 4096 bytes")
{
  xor_filter filter;
  filter.ranges = {
      {.first = serial_flash::bank + 0x1000, .size = 0x2000, .kind = filter_range::decrypt}
  };
  rig<serial_flash> f{flash()};
  auto&             device = *f.model;
  for(std::uint32_t at = 0x1000; at < 0x3000; ++at)
  {
    device.array[at] = filter.encrypt(serial_flash::bank + at, static_cast<std::uint8_t>(at * 7));
  }
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(device.attach(filter));
  auto const bytes = device.window->bytes();
  for(std::uint32_t at = 0x1000; at < 0x3000; ++at)
  {
    REQUIRE(bytes[at] == static_cast<std::byte>(at * 7));
  }
  CHECK(bytes[0xfff] == std::byte{0xff});
  CHECK(bytes[0x3000] == std::byte{0xff});
  CHECK(filter.bad_calls == 0);
  CHECK(filter.transformed == serial_flash::array_size);
  CHECK(f.load(serial_flash::bank + 0x1004).reason == stop_reason::user);
  CHECK(f.reg("r0") == word_at(bytes, 0x1004));
  CHECK(f.services().read(serial_flash::bank + 0x2ffc, 4, dma).value() == word_at(bytes, 0x2ffc));
}

TEST_CASE(
    "read filter, key-error range: silicon (RM0481 42.3.6) reads zeros from a key-error range and "
    "raises KEIF once per CPU, DMA and filtered debugger load, popcorn none for a fetch, which "
    "runs the zeros, and none for an unfiltered read")
{
  xor_filter filter;
  filter.ranges = {
      {.first = serial_flash::bank + 0x1000, .size = 0x1000, .kind = filter_range::key_error}
  };
  rig<serial_flash> f{flash()};
  auto&             device = *f.model;
  std::ranges::fill(std::span{device.array}.subspan(0x1000, 0x1000), std::byte{0x77});
  program(device, 0x2000, {0xbe00});
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(device.attach(filter));
  CHECK(std::ranges::count(device.window->bytes().subspan(0x1000, 0x1000), std::byte{0}) == 0x1000);
  auto& bus = f.services();

  CHECK(f.load(serial_flash::bank + 0x1000).reason == stop_reason::user);
  CHECK(f.reg("r0") == 0);
  CHECK(filter.keif == 1);
  CHECK(f.load(serial_flash::bank + 0xffc).reason == stop_reason::user);
  CHECK(f.load(serial_flash::bank + 0x2000).reason == stop_reason::user);
  CHECK(filter.keif == 1);
  CHECK(bus.read(serial_flash::bank + 0x1ffc, 4, dma).value() == 0);
  CHECK(filter.keif == 2);
  CHECK(bus.read(serial_flash::bank + 0x1800, 4, filtered).value() == 0);
  CHECK(filter.keif == 3);
  CHECK(bus.read(serial_flash::bank + 0x1800, 4, raw).value() == 0);
  CHECK(f.target->mem().read(serial_flash::bank + 0x1800, 4).value() == 0);
  CHECK(filter.keif == 3);

  f.set("r0", 0x55);
  CHECK(f.run_to_stop(serial_flash::bank + 0x1ff8).reason == stop_reason::user);
  CHECK(f.reg("r0") == 0x55);
  CHECK(filter.keif == 3);
}

TEST_CASE(
    "read filter, execute-only range: silicon (RM0481 42.3.6) runs the code of an execute-only "
    "range and reads 0 with XONEIF once per CPU, DMA and filtered debugger data load of it")
{
  xor_filter filter;
  filter.ranges = {
      {.first = serial_flash::bank + 0x1000, .size = 0x1000, .kind = filter_range::execute_only}
  };
  rig<serial_flash> f{flash(true)};
  auto&             device = *f.model;
  program_plain(device, filter, 0x1000, {0x6808, 0x3401, 0x3a01, 0xd1fb, 0xbe00});
  program_plain(device, filter, 0x1100, {0xccdd, 0xaabb});
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(device.attach(filter));
  CHECK(f.target->mem().read(serial_flash::bank + 0x1100, 4).value() == 0xaabb'ccdd);
  f.set("r1", serial_flash::bank + 0x1100);
  f.set("r0", 0x55);
  f.set("r2", 3);
  f.set("r4", 0);
  CHECK(f.run_to_stop(serial_flash::bank + 0x1000).reason == stop_reason::user);
  CHECK(f.reg("r4") == 3);
  CHECK(f.reg("r0") == 0);
  CHECK(filter.xoneif == 3);
  auto& bus = f.services();
  CHECK(bus.read(serial_flash::bank + 0x1100, 4, dma).value() == 0);
  CHECK(filter.xoneif == 4);
  CHECK(bus.read(serial_flash::bank + 0x1100, 4, filtered).value() == 0);
  CHECK(filter.xoneif == 5);
  CHECK(bus.read(serial_flash::bank + 0x1100, 4, raw).value() == 0xaabb'ccdd);
  CHECK(filter.xoneif == 5);
}

TEST_CASE(
    "read filter, execute-only range with ENC set: popcorn runs an execute-only range with ENC "
    "set and raises no XONEIF, a listed deviation from RM0481 42.3.6, "
    "which returns 0 and raises it")
{
  xor_filter filter;
  filter.ranges = {
      {.first = serial_flash::bank + 0x1000, .size = 0x1000, .kind = filter_range::execute_only}
  };
  filter.enc = true;
  rig<serial_flash> f{flash(true)};
  program_plain(*f.model, filter, 0x1000, {0x6808, 0x3401, 0x3a01, 0xd1fb, 0xbe00});
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(f.model->attach(filter));
  f.set("r1", scratch);
  f.set("r2", 3);
  f.set("r4", 0);
  CHECK(f.run_to_stop(serial_flash::bank + 0x1000).reason == stop_reason::user);
  CHECK(f.reg("r4") == 3);
  CHECK(filter.xoneif == 0);
}

TEST_CASE(
    "serial flash, store access: popcorn routes a store to the flash model while open with store "
    "access, and never while open without it or closed")
{
  rig<serial_flash> f{flash()};
  auto&             device = *f.model;
  auto&             bus    = f.services();
  f.poke(ctrl_reg, serial_flash::mapped | serial_flash::writes);
  CHECK(f.store(serial_flash::bank + 0x200, 0x1234).reason == stop_reason::user);
  CHECK(device.stores.size() == 1);
  f.poke(ctrl_reg, serial_flash::mapped);
  auto const refused = f.store(serial_flash::bank + 0x200, 0x1234);
  CHECK(refused.reason == stop_reason::fault);
  REQUIRE(refused.fault.has_value());
  CHECK(refused.fault->fault_address == serial_flash::bank + 0x200);
  CHECK(bus.write(serial_flash::bank + 0x200, 4, 1, dma).error() == bus_error::denied);
  f.poke(ctrl_reg, 0);
  CHECK(f.store(serial_flash::bank + 0x200, 0x1234).reason == stop_reason::fault);
  CHECK(bus.write(serial_flash::bank + 0x200, 4, 1, dma).error() == bus_error::unmapped);
  CHECK(device.stores.size() == 1);
}

TEST_CASE(
    "read filter, encrypted store: silicon (RM0481 42.5.3) intercepts a word stored with ENC set "
    "and reads it back encrypted, popcorn holds it as an overlay the next refill removes, the "
    "device unchanged")
{
  xor_filter filter;
  filter.ranges = {
      {.first = serial_flash::bank + 0x1000, .size = 0x1000, .kind = filter_range::decrypt}
  };
  filter.enc = true;
  rig<serial_flash> f{flash()};
  auto&             device = *f.model;
  f.poke(ctrl_reg, serial_flash::mapped | serial_flash::writes);
  CHECK(device.attach(filter));
  auto const     before = device.array;
  constexpr auto at     = serial_flash::bank + 0x1040;
  CHECK(f.store(at, 0x1122'3344).reason == stop_reason::user);
  CHECK(device.stores.size() == 1);
  CHECK(device.array == before);
  auto const cipher = filter.encrypt_word(at, 0x1122'3344);
  CHECK(f.target->mem().read(at, 4).value() == cipher);
  CHECK(f.load(at).reason == stop_reason::user);
  CHECK(f.reg("r0") == cipher);

  device.filter_changed(serial_flash::bank + 0x1000, 0x1000);
  std::uint32_t plain = 0;
  for(std::uint32_t index = 0; index < 4; ++index)
  {
    plain |= std::uint32_t{static_cast<std::uint8_t>(0xffu ^ filter.keystream(at + index))}
          << (8 * index);
  }
  CHECK(f.target->mem().read(at, 4).value() == plain);
  CHECK(device.array == before);
}

TEST_CASE(
    "read filter, filter change: popcorn refills only the range a filter change covers, drops "
    "the load watch of a range the change makes decrypted, and the model refuses a second filter")
{
  xor_filter filter;
  filter.ranges = {
      {.first = serial_flash::bank + 0x4000, .size = 0x2000, .kind = filter_range::key_error}
  };
  rig<serial_flash> f{flash()};
  auto&             device  = *f.model;
  auto const        watches = f.target->controller_watches();
  f.poke(ctrl_reg, serial_flash::mapped);
  CHECK(device.attach(filter));
  CHECK(filter.transformed == serial_flash::array_size);
  CHECK(f.target->controller_watches() == watches + 1);
  auto const transformed = filter.transformed;
  auto const refilled    = device.refilled;
  filter.ranges          = {
      {.first = serial_flash::bank + 0x4000, .size = 0x2000, .kind = filter_range::decrypt}
  };
  device.filter_changed(serial_flash::bank + 0x4000, 0x2000);
  CHECK(f.target->controller_watches() == watches);
  CHECK(filter.transformed - transformed == 0x2000);
  CHECK(device.refilled - refilled == 0x2000);
  CHECK(filter.bad_calls == 0);
  auto const bytes = device.window->bytes();
  CHECK(
      bytes[0x4000]
      == static_cast<std::byte>(0xffu ^ filter.keystream(serial_flash::bank + 0x4000)));
  CHECK(bytes[0x3fff] == std::byte{0xff});
  CHECK(bytes[0x6000] == std::byte{0xff});

  xor_filter other;
  CHECK_FALSE(device.attach(other));
  CHECK(other.transformed == 0);
}

TEST_CASE(
    "bank controller, declaration: popcorn builds four 64 MB banks, closed, with no page of "
    "them resident")
{
  rig<memory_banks> f{banks()};
  std::size_t       resident = 0;
  for(auto const [index, window] : std::views::enumerate(f.model->windows))
  {
    CHECK(window->name() == "BANK" + std::to_string(index + 1));
    CHECK(window->range().start == memory_banks::bank(static_cast<std::size_t>(index)));
    CHECK(window->bytes().size() == memory_banks::bank_size);
    CHECK(window->state().mode == core::window_mode::closed);
    resident += resident_pages(window->bytes());
  }
  CHECK(resident == 0);
}

TEST_CASE(
    "bank controller, gate: popcorn gates each bank by MBKEN and WREN for the CPU, DMA and the "
    "filtered debugger, and the unfiltered debugger reads the bytes in every state")
{
  rig<memory_banks> f{banks()};
  auto&             bus = f.services();
  for(std::size_t index = 0; index < memory_banks::banks; ++index)
  {
    CAPTURE(index);
    auto const at   = memory_banks::bank(index);
    auto const word = 0xa5a5'0000u + static_cast<std::uint32_t>(index);
    f.poke(ctrl_reg, 0);
    REQUIRE(f.target->mem().write(at + 0x40, 4, word).has_value());
    CHECK(f.load(at + 0x40).reason == stop_reason::fault);
    CHECK(bus.read(at + 0x40, 4, dma).error() == bus_error::unmapped);
    CHECK(bus.read(at + 0x40, 4, filtered).error() == bus_error::unmapped);
    CHECK(f.target->mem(true).read(at + 0x40, 4).error() == bus_error::unmapped);
    CHECK(bus.read(at + 0x40, 4, raw).value() == word);
    CHECK(f.target->mem().read(at + 0x40, 4).value() == word);

    f.poke(ctrl_reg, memory_banks::bits(index, bank_open));
    CHECK(f.load(at + 0x40).reason == stop_reason::user);
    CHECK(f.reg("r0") == word);
    CHECK(f.store(at + 0x44, 0x1111).reason == stop_reason::user);
    CHECK(f.target->mem().read(at + 0x44, 4).value() == 0x1111);
    core::memory_grant grant{};
    CHECK(bus.write(at + 0x48, 4, 7, dma, grant).has_value());
    CHECK(
        f.load(memory_banks::bank((index + 1) % memory_banks::banks)).reason == stop_reason::fault);

    f.poke(ctrl_reg, memory_banks::bits(index, memory_banks::mbken | memory_banks::faccen));
    CHECK(f.load(at + 0x44).reason == stop_reason::user);
    CHECK(f.reg("r0") == 0x1111);
    auto const refused = f.store(at + 0x44, 0x2222);
    CHECK(refused.reason == stop_reason::fault);
    REQUIRE(refused.fault.has_value());
    CHECK(refused.fault->fault_address == at + 0x44);
    CHECK(f.target->mem().read(at + 0x44, 4).value() == 0x1111);
    CHECK(bus.write(at + 0x48, 4, 9, dma, grant).error() == bus_error::denied);
    CHECK(bus.read(at + 0x48, 4, dma).value() == 7);
  }
}

TEST_CASE(
    "bank controller, floating: popcorn floats a bank with FACCEN clear, zeros and dropped stores "
    "for the CPU, DMA and the filtered view, the bytes for the unfiltered debugger, one warning, "
    "the window named in the unmodelled report, model_error under strict_peripherals")
{
  std::vector<core::log_record> logs;
  rig<memory_banks>             f{banks()};
  auto const                    sink =
      f.target->add_log_sink([&](core::log_record const& record) { logs.push_back(record); });
  auto&      bus = f.services();
  auto const at  = memory_banks::bank(2) + 0x40;
  REQUIRE(f.target->mem().write(at, 4, 0xaaaa'aaaa).has_value());
  f.poke(ctrl_reg, memory_banks::bits(2, memory_banks::mbken));
  CHECK(f.model->windows[2]->state().mode == core::window_mode::floating);
  f.target->enable_coverage(
      {
          {.name = "code", .start = sram_code, .size = 0x40}
  },
      true);
  CHECK(f.load(at).reason == stop_reason::user);
  CHECK(f.reg("r0") == 0);
  CHECK(f.store(at, 5).reason == stop_reason::user);
  CHECK(bus.read(at, 4, dma).value() == 0);
  std::vector<std::byte> block(8, std::byte{0x33});
  CHECK(bus.read_block(at, block, initiator::dma).has_value());
  CHECK(block == std::vector<std::byte>(8));
  CHECK(f.target->mem(true).read(at, 4).value() == 0);
  CHECK(bus.write(at, 4, 6, dma).has_value());
  CHECK(f.target->mem().read(at, 4).value() == 0xaaaa'aaaa);
  CHECK(f.target->mem().read_block(at, block).has_value());
  CHECK(
      block
      == std::vector<std::byte>{
          std::byte{0xaa}, std::byte{0xaa}, std::byte{0xaa}, std::byte{0xaa}, std::byte{0},
          std::byte{0}, std::byte{0}, std::byte{0}});
  CHECK(
      std::ranges::count_if(
          logs,
          [](core::log_record const& record) {
            return record.kind == core::log_kind::model_warning and record.peripheral == "BANK3";
          })
      == 1);
  auto const found = f.target->coverage().unmodelled;
  REQUIRE_FALSE(found.empty());
  for(auto const& access : found)
  {
    CHECK(access.peripheral == "BANK3");
    CHECK(access.reason == core::unmodelled_reason::raz_wi);
  }

  core::machine_options strict;
  strict.strict_peripherals = true;
  rig<memory_banks> s{banks(), false, std::move(strict)};
  s.poke(ctrl_reg, memory_banks::bits(2, memory_banks::mbken));
  CHECK_THROWS_AS(std::ignore = s.services().read(at, 4, dma), popcorn::model_error);
}

TEST_CASE("bank controller, gate: popcorn keeps a stored word of a bank across a close and an open")
{
  rig<memory_banks> f{banks()};
  auto const        at = memory_banks::bank(1) + 0x80;
  f.poke(ctrl_reg, memory_banks::bits(1, bank_open));
  CHECK(f.store(at, 0x5a5a).reason == stop_reason::user);
  f.poke(ctrl_reg, 0);
  CHECK(f.load(at).reason == stop_reason::fault);
  CHECK(f.target->mem().read(at, 4).value() == 0x5a5a);
  f.poke(ctrl_reg, memory_banks::bits(1, bank_open));
  CHECK(f.load(at).reason == stop_reason::user);
  CHECK(f.reg("r0") == 0x5a5a);
}

TEST_CASE(
    "bank controller, fill and retain: popcorn writes a 0xFF bank at construction, keeps a "
    "retained bank over a power cycle and clears a plain one")
{
  rig<memory_banks> f{banks({
      bank_option{.fill = std::uint8_t{0xff}},
      bank_option{.retain = true},
      bank_option{},
      bank_option{},
  })};
  auto&             model = *f.model;
  auto              page  = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  CHECK(resident_pages(model.windows[0]->bytes()) == memory_banks::bank_size / page);
  CHECK(std::ranges::count(model.windows[0]->bytes(), std::byte{0xff}) == memory_banks::bank_size);
  CHECK(resident_pages(model.windows[2]->bytes()) == 0);
  for(std::size_t index : {0u, 1u, 2u})
  {
    model.windows[index]->bytes()[7] = std::byte{0x5a};
  }
  f.target->reset(popcorn::reset_kind::software);
  for(std::size_t index : {0u, 1u, 2u})
  {
    CHECK(model.windows[index]->bytes()[7] == std::byte{0x5a});
  }
  f.target->power_cycle();
  CHECK(resident_pages(model.windows[2]->bytes()) == 0);
  CHECK(model.windows[0]->bytes()[7] == std::byte{0xff});
  CHECK(model.windows[1]->bytes()[7] == std::byte{0x5a});
  CHECK(model.windows[2]->bytes()[7] == std::byte{0});
}

TEST_CASE(
    "bank controller, snapshot: popcorn saves one stored page per bank as four pieces, closes "
    "every bank at a restore, and the model reopens them in load()")
{
  rig<memory_banks> f{banks()};
  std::uint32_t     all = 0;
  for(std::size_t index = 0; index < memory_banks::banks; ++index)
  {
    auto const at =
        memory_banks::bank(index) + static_cast<popcorn::address>(index) * 0x1000 + 0x10;
    REQUIRE(f.target->mem().write(at, 4, 0x100u + static_cast<std::uint32_t>(index)).has_value());
    all |= memory_banks::bits(index, bank_open);
  }
  f.poke(ctrl_reg, all);
  auto const  saved  = f.target->snapshot();
  std::size_t pieces = 0;
  for(std::size_t index = 0; index < memory_banks::banks; ++index)
  {
    auto const* const image = image_of(saved, "BANK" + std::to_string(index + 1));
    REQUIRE(image != nullptr);
    CHECK(image->sparse);
    REQUIRE(image->pieces.size() == 1);
    CHECK(image->pieces[0].offset == index * 0x1000);
    pieces += image->pieces.size();
  }
  CHECK(pieces == 4);

  auto const check = [](rig<memory_banks>& r) {
    REQUIRE_FALSE(r.model->at_load.empty());
    for(auto const mode : r.model->at_load.back())
    {
      CHECK(mode == core::window_mode::closed);
    }
    for(std::size_t index = 0; index < memory_banks::banks; ++index)
    {
      CAPTURE(index);
      CHECK(r.model->windows[index]->state().mode == core::window_mode::open);
      auto const at =
          memory_banks::bank(index) + static_cast<popcorn::address>(index) * 0x1000 + 0x10;
      CHECK(r.load(at).reason == stop_reason::user);
      CHECK(r.reg("r0") == 0x100u + index);
    }
  };
  REQUIRE(f.target->mem().write(memory_banks::bank(0) + 0x10, 4, 0).has_value());
  f.target->restore(saved);
  check(f);
  rig<memory_banks> fresh{banks()};
  fresh.target->restore(read_back(saved));
  check(fresh);
}

TEST_CASE(
    "bank controller, warm TLB: popcorn keeps a warm TLB honest over RWX, NONE, RX, NONE, RWX, "
    "RX, RWX, NONE, RW, RWX of a bank, 0 stale and 0 missed loads, stores and fetches")
{
  rig<memory_banks> f{banks()};
  auto&             window = *f.model->windows[0];
  auto const        at     = memory_banks::bank(0);
  f.put16(at, {0x2001, 0xbe00});
  struct step
  {
    char const* name;
    bool        read;
    bool        write;
    bool        fetch;
  };
  auto const steps  = std::to_array<step>({
      {"RWX",  true,  true,  true },
      {"NONE", false, false, false},
      {"RX",   true,  false, true },
      {"NONE", false, false, false},
      {"RWX",  true,  true,  true },
      {"RX",   true,  false, true },
      {"RWX",  true,  true,  true },
      {"NONE", false, false, false},
      {"RW",   true,  true,  false},
      {"RWX",  true,  true,  true },
  });
  int        stale  = 0;
  int        missed = 0;
  auto const tally  = [&](bool allowed, bool done) {
    stale += (done and not allowed) ? 1 : 0;
    missed += (allowed and not done) ? 1 : 0;
  };
  REQUIRE(f.target->mem().write(at + 0x800, 4, 0x77).has_value());
  for(auto const [number, one] : std::views::enumerate(steps))
  {
    CAPTURE(number);
    CAPTURE(one.name);
    auto const before_stale  = stale;
    auto const before_missed = missed;
    if(one.read or one.write or one.fetch)
    {
      window.set_state(
          {.mode  = core::window_mode::open,
           .read  = one.read,
           .write = one.write,
           .fetch = one.fetch});
    }
    else
    {
      window.set_state({});
    }
    auto const loaded = f.load(at + 0x800);
    tally(one.read, loaded.reason == stop_reason::user and f.reg("r0") == 0x77);
    auto const value = 0x1000u + static_cast<std::uint32_t>(number);
    std::ignore      = f.store(at + 0x804, value);
    tally(one.write, f.target->mem().read(at + 0x804, 4).value() == value);
    f.set("r0", 0);
    auto const fetched = f.run_to_stop(at);
    tally(one.fetch, fetched.reason == stop_reason::user and f.reg("r0") == 1);
    CHECK(stale == before_stale);
    CHECK(missed == before_missed);
  }
  CHECK(stale == 0);
  CHECK(missed == 0);
}

TEST_CASE(
    "bank controller, deferral: popcorn resumes a loop in a bank at the next run after a close "
    "plus reopen between slices with the pc inside, three variants, 100 times each")
{
  enum class variant : std::uint8_t
  {
    reopen,
    one_instruction,
    narrow,
  };
  for(auto const kind : {variant::reopen, variant::one_instruction, variant::narrow})
  {
    CAPTURE(static_cast<int>(kind));
    rig<memory_banks> f{banks()};
    auto const        at = memory_banks::bank(0);
    f.put16(at, {0x3401, 0x3a01, 0xd1fc, 0xbe00});
    f.poke(ctrl_reg, memory_banks::bits(0, bank_open));
    constexpr std::uint64_t loops = 100 * 10 + 50;
    f.set("r2", loops);
    f.set("r4", 0);
    f.set("pc", at);
    int resumed = 0;
    for(int repeat = 0; repeat < 100; ++repeat)
    {
      auto const r4    = f.reg("r4");
      auto const slice = f.target->run_slice({.exact_instructions = popcorn::icount{30}});
      REQUIRE(slice.stopped.has_value());
      resumed += f.reg("r4") == r4 + 10 ? 1 : 0;
      auto const pc = f.reg("pc");
      REQUIRE(pc >= at);
      REQUIRE(pc < at + 8);
      f.poke(ctrl_reg, 0);
      if(kind == variant::narrow)
      {
        f.model->windows[0]->set_state({.mode = core::window_mode::open, .size = 0x1000});
      }
      else
      {
        f.poke(ctrl_reg, memory_banks::bits(0, bank_open));
      }
      if(kind == variant::one_instruction)
      {
        auto const one = f.target->run_slice({.exact_instructions = popcorn::icount{1}});
        REQUIRE(one.stopped.has_value());
        REQUIRE(one.stopped->reason != stop_reason::fault);
      }
    }
    CHECK(resumed == 100);
    CHECK(f.run_to_stop(f.reg("pc")).reason == stop_reason::user);
    CHECK(f.reg("r4") == loops);
  }
}

TEST_CASE(
    "firewall: popcorn lets a firewall read windows() at its first call and refuse the fetches "
    "and loads of the bank declared secure, on the engine and the host paths, and leaves the "
    "other banks alone")
{
  firewall_owner*       owner = nullptr;
  core::machine_options options;
  options.hidden_models.emplace(
      "TZSC",
      [&owner](popcorn::periph::model_context& ctx, popcorn::peripheral_desc const&)
          -> std::shared_ptr<popcorn::periph::model> {
        auto made = std::make_shared<firewall_owner>(ctx);
        owner     = made.get();
        return made;
      });
  rig<memory_banks> f{banks({bank_option{.secure = true}}), false, std::move(options)};
  REQUIRE(owner != nullptr);
  auto& firewall = owner->firewall;
  CHECK(firewall.secure_names.empty());
  f.poke(ctrl_reg, memory_banks::bits(0, bank_open) | memory_banks::bits(1, bank_open));
  for(std::size_t index : {0u, 1u})
  {
    auto const at = memory_banks::bank(index);
    f.put16(at, {0x2001, 0xbe00});
    REQUIRE(f.target->mem().write(at + 0x40, 4, 0x77).has_value());
  }
  auto& bus = f.services();
  f.set("r0", 0);
  CHECK(f.run_to_stop(memory_banks::bank(0)).reason == stop_reason::fault);
  CHECK(f.reg("r0") == 0);
  CHECK(firewall.secure_names == std::vector<std::string>{"BANK1"});
  CHECK(f.load(memory_banks::bank(0) + 0x40).reason == stop_reason::fault);
  CHECK(bus.read(memory_banks::bank(0) + 0x40, 4, dma).error() == bus_error::denied);
  CHECK(bus.read(memory_banks::bank(0) + 0x40, 4, filtered).error() == bus_error::denied);
  CHECK(bus.read(memory_banks::bank(0) + 0x40, 4, raw).value() == 0x77);

  CHECK(f.run_to_stop(memory_banks::bank(1)).reason == stop_reason::user);
  CHECK(f.reg("r0") == 1);
  CHECK(f.load(memory_banks::bank(1) + 0x40).reason == stop_reason::user);
  CHECK(f.reg("r0") == 0x77);
  CHECK(bus.read(memory_banks::bank(1) + 0x40, 4, dma).value() == 0x77);
  CHECK(firewall.page_calls > 0);
  CHECK(firewall.memory_calls > 0);
}

TEST_CASE(
    "host paths: popcorn reads and writes a bank through m.mem in every state, loads an image "
    "and its symbols into a bank, refuses one in the flash window, and copies a bank "
    "to SRAM by DMA beats")
{
  rig<memory_banks> f{banks()};
  auto const        states = std::to_array<std::uint32_t>(
      {0, memory_banks::mbken, bank_open, memory_banks::mbken | memory_banks::faccen});
  for(auto const [number, bits] : std::views::enumerate(states))
  {
    CAPTURE(number);
    f.poke(ctrl_reg, memory_banks::bits(0, bits));
    auto const value = 0xc0de'0000u + static_cast<std::uint32_t>(number);
    REQUIRE(f.target->mem().write(memory_banks::bank(0) + 0x10, 4, value).has_value());
    CHECK(f.target->mem().read(memory_banks::bank(0) + 0x10, 4).value() == value);
  }

  popcorn::image::image loaded;
  loaded.segments.push_back(
      {.name        = "ext",
       .start       = memory_banks::bank(1) + 0x100,
       .bytes       = std::vector<std::byte>(64, std::byte{0x5c}),
       .memory_size = 64,
       .executable  = true});
  loaded.symbols.push_back(
      {.name   = "ext_entry",
       .value  = memory_banks::bank(1) + 0x100,
       .size   = 64,
       .kind   = popcorn::image::symbol_kind::function,
       .global = true});
  CHECK_NOTHROW(f.target->load(loaded));
  CHECK(f.target->mem().read(memory_banks::bank(1) + 0x100, 4).value() == 0x5c5c'5c5c);
  CHECK(f.target->locate(memory_banks::bank(1) + 0x108).symbol == "ext_entry");
  CHECK(f.target->locate(memory_banks::bank(1) + 0x108).offset == 8);

  f.poke(ctrl_reg, memory_banks::bits(1, bank_open));
  auto& bus = f.services();
  for(popcorn::address beat = 0; beat < 64; beat += 4)
  {
    auto const value = bus.read(memory_banks::bank(1) + 0x100 + beat, 4, dma);
    REQUIRE(value.has_value());
    REQUIRE(bus.write(scratch + beat, 4, *value, dma).has_value());
  }
  std::vector<std::byte> copied(64);
  CHECK(f.target->mem().read_block(scratch, copied).has_value());
  CHECK(copied == std::vector<std::byte>(64, std::byte{0x5c}));

  rig<serial_flash>     flashed{flash()};
  popcorn::image::image xip;
  xip.segments.push_back(
      {.name        = "xip",
       .start       = serial_flash::bank + 0x100,
       .bytes       = std::vector<std::byte>(16, std::byte{0x5c}),
       .memory_size = 16});
  try
  {
    flashed.target->load(xip);
    FAIL("the load must throw");
  }
  catch(popcorn::image_error const& error)
  {
    CHECK(error.region().find("OCTO") != std::string::npos);
    CHECK(error.segment() == "xip");
  }
}
