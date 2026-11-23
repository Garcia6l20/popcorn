#include <popcorn/core/errors.hpp>
#include <popcorn/core/machine.hpp>

#include "../support/test_arch.hpp"

#include "../../../native/src/core/memory_map.hpp"

#include <doctest/doctest.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unicorn/unicorn.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace
{
namespace core = popcorn::core;
using popcorn::address;

auto description(char const* variable) -> popcorn::part_description
{
  char const* const path = std::getenv(variable);
  REQUIRE_MESSAGE(path != nullptr, variable);
  return popcorn::load_description(path);
}

auto resident_bytes(std::byte const* base, std::size_t size) -> std::size_t
{
  auto const page  = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  auto       pages = std::vector<unsigned char>((size + page - 1) / page);
  REQUIRE(::mincore(const_cast<std::byte*>(base), size, pages.data()) == 0);
  return static_cast<std::size_t>(std::ranges::count_if(pages, [](auto bits) { return bits & 1; }))
       * page;
}

auto commit_unit() -> std::size_t
{
  auto const page    = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  auto       enabled = std::string{};
  auto       setting = std::ifstream{"/sys/kernel/mm/transparent_hugepage/enabled"};
  std::getline(setting, enabled);
  if(enabled.find("[always]") == std::string::npos)
  {
    return page;
  }
  auto huge  = std::size_t{};
  auto sizes = std::ifstream{"/sys/kernel/mm/transparent_hugepage/hpage_pmd_size"};
  sizes >> huge;
  return huge != 0 ? huge : page;
}

auto mapped_bytes() -> std::size_t
{
  auto          stream = std::ifstream{"/proc/self/statm"};
  std::uint64_t total{};
  stream >> total;
  return total * static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
}

auto m33() -> popcorn::part_description
{
  return description("POPCORN_M33_DESC");
}

auto m33_code_alias() -> popcorn::part_description
{
  return description("POPCORN_M33_CODE_ALIAS_DESC");
}

struct recorded
{
  popcorn::testing::test_arch* module = nullptr;

  auto factory() -> popcorn::arch::arch_factory
  {
    return [this](popcorn::core_desc const& core) -> std::unique_ptr<popcorn::arch::arch> {
      auto made = std::make_unique<popcorn::testing::test_arch>(core);
      module    = made.get();
      return made;
    };
  }
};

struct mapping
{
  std::uint64_t begin{};
  std::uint64_t end{};
  std::uint32_t perms{};

  friend auto operator==(mapping, mapping) -> bool = default;
};

auto mappings(uc_engine* engine) -> std::vector<mapping>
{
  uc_mem_region* regions = nullptr;
  std::uint32_t  count   = 0;
  REQUIRE(uc_mem_regions(engine, &regions, &count) == UC_ERR_OK);
  std::vector<mapping> out;
  for(auto const& region : std::span{regions, count})
  {
    out.push_back({region.begin, region.end, region.perms});
  }
  uc_free(regions);
  return out;
}

auto config_key(auto&& build) -> std::string
{
  try
  {
    build();
  }
  catch(popcorn::config_error const& e)
  {
    return e.key();
  }
  return {};
}

class bkpt_runner
{
public:
  explicit bkpt_runner(core::machine& target) : target_{target}
  {}

  auto run(address at) -> std::uint64_t
  {
    auto const registers = target_.regs();
    registers.write(*registers.find("pc"), at);
    auto const slice = target_.run_slice({.wall_budget = std::chrono::seconds{60}});
    REQUIRE(slice.stopped.has_value());
    REQUIRE(slice.stopped->reason == popcorn::stop_reason::user);
    return registers.read(*registers.find("r0"));
  }

private:
  core::machine& target_;
};

constexpr std::uint32_t rx  = UC_PROT_READ | UC_PROT_EXEC;
constexpr std::uint32_t rw  = UC_PROT_READ | UC_PROT_WRITE;
constexpr std::uint32_t rwx = UC_PROT_ALL;
}

TEST_CASE("m33 description loads with its regions and test peripherals")
{
  auto const loaded = m33();
  CHECK(loaded.core.cpu == "CM33");
  CHECK(loaded.core.num_irqs == 8);
  REQUIRE(loaded.regions.size() == 3);
  CHECK(loaded.regions[1].physical == address{0x0800'0000});
  REQUIRE(loaded.peripherals.size() == 3);
  CHECK(loaded.peripherals[1].alias_of == "TESTDEV");
  CHECK(m33_code_alias().regions.back().physical == address{0x2000'0000});
}

TEST_CASE("machine maps every region, peripheral window and the arch system page")
{
  recorded      made;
  core::machine target{m33(), made.factory(), {}};
  REQUIRE(made.module != nullptr);
  auto* const engine = made.module->attached_engine();
  REQUIRE(engine != nullptr);

  std::uint32_t page = 0;
  REQUIRE(uc_ctl_get_page_size(engine, &page) == UC_ERR_OK);
  CHECK(page == 1024);

  auto const found = mappings(engine);
  REQUIRE(found.size() == 7);
  CHECK(found[0] == mapping{0x0000'0000, 0x001f'ffff, rx});
  CHECK(found[1] == mapping{0x0800'0000, 0x081f'ffff, rx});
  CHECK(found[2] == mapping{0x2000'0000, 0x200b'ffff, rwx});
  CHECK(found[3].begin == 0x4001'0000);
  CHECK(found[3].end == 0x4001'03ff);
  CHECK(found[4].begin == 0x4002'0000);
  CHECK(found[5].begin == 0x5001'0000);
  CHECK(found[6].begin == popcorn::testing::test_arch::system_base);
  CHECK(found[6].end == popcorn::testing::test_arch::system_base + 0xfff);
}

TEST_CASE("machine construction refuses what it cannot map")
{
  SUBCASE("a core Unicorn has no model for")
  {
    auto desc     = m33();
    desc.core.cpu = "CM99";
    CHECK(
        config_key([&] { core::machine{desc, popcorn::testing::test_arch_factory(), {}}; })
        == "core.cpu");
  }
  SUBCASE("a factory returning no module")
  {
    auto const none = [](popcorn::core_desc const&) -> std::unique_ptr<popcorn::arch::arch> {
      return nullptr;
    };
    CHECK(config_key([&] { core::machine{m33(), none, {}}; }) == "core.cpu");
  }
  SUBCASE("no executable region and no vector table")
  {
    auto desc = m33();
    for(auto& region : desc.regions)
    {
      region.acc = {.read = true, .write = true, .execute = false};
    }
    CHECK(
        config_key([&] {
          desc.regions.erase(desc.regions.begin() + 1);
          core::machine{desc, popcorn::testing::test_arch_factory(), {}};
        })
        == "regions");
    core::machine_options options;
    options.vector_table = 0x0800'0000;
    CHECK_NOTHROW(core::machine{desc, popcorn::testing::test_arch_factory(), options});
  }
  SUBCASE("a region not aligned to the engine page")
  {
    auto desc = m33();
    desc.regions[2].size += 512;
    CHECK(
        config_key([&] { core::machine{desc, popcorn::testing::test_arch_factory(), {}}; })
        == "regions.SRAM");
  }
  SUBCASE("an alias whose physical address is in no region")
  {
    auto desc                = m33();
    desc.regions[1].physical = 0x0900'0000;
    CHECK(
        config_key([&] { core::machine{desc, popcorn::testing::test_arch_factory(), {}}; })
        == "regions.FLASH_ALIAS.physical");
  }
}

TEST_CASE("region content is in a read-only region from power-on, through its alias too")
{
  auto       desc         = m33();
  auto const size         = desc.regions[0].size;
  desc.regions[0].content = std::vector<popcorn::region_content>{
      {.offset = 0x100,    .data = {0x03, 0x00}},
      {.offset = size - 2, .data = {0x00, 0x04}},
  };
  core::machine target{desc, popcorn::testing::test_arch_factory(), {}};
  auto const    memory = target.mem();
  CHECK(memory.read(0x0800'0100, 4) == 0xffff'0003u);
  CHECK(memory.read(0x0800'0000 + size - 4, 4) == 0x0400'ffffu);
  CHECK(memory.read(0x0000'0100, 2) == 0x0003u);
  CHECK(memory.read(0x0800'00fc, 4) == 0xffff'ffffu);
}

TEST_CASE(
    "region content outside its region, out of order, on an alias or in ram is a config_error")
{
  auto       desc = m33();
  auto const size = desc.regions[0].size;
  auto const key  = [&] {
    return config_key([&] { core::machine{desc, popcorn::testing::test_arch_factory(), {}}; });
  };
  SUBCASE("past the end")
  {
    desc.regions[0].content = std::vector<popcorn::region_content>{
        {.offset = size - 1, .data = {0x00, 0x04}}
    };
    CHECK(key() == "regions.FLASH.content[0]");
  }
  SUBCASE("overlapping the previous bytes")
  {
    desc.regions[0].content = std::vector<popcorn::region_content>{
        {.offset = 0x10, .data = {1, 2, 3}},
        {.offset = 0x12, .data = {4}      },
    };
    CHECK(key() == "regions.FLASH.content[1]");
  }
  SUBCASE("before the previous bytes")
  {
    desc.regions[0].content = std::vector<popcorn::region_content>{
        {.offset = 0x10, .data = {1}},
        {.offset = 0x08, .data = {2}},
    };
    CHECK(key() == "regions.FLASH.content[1]");
  }
  SUBCASE("on an alias region")
  {
    desc.regions[1].content = std::vector<popcorn::region_content>{
        {.offset = 0, .data = {1}}
    };
    CHECK(key() == "regions.FLASH_ALIAS.content");
  }
  SUBCASE("on a ram region")
  {
    desc.regions[2].content = std::vector<popcorn::region_content>{
        {.offset = 0, .data = {1}}
    };
    CHECK(key() == "regions.SRAM.content");
  }
}

TEST_CASE("a debugger write through an alias reads back through its target and the reverse")
{
  core::machine target{m33(), popcorn::testing::test_arch_factory(), {}};
  auto const    memory = target.mem();
  REQUIRE(memory.write(0x0800'0100, 4, 0x1234'5678));
  CHECK(memory.read(0x0000'0100, 4) == 0x1234'5678u);
  REQUIRE(memory.write(0x0000'0200, 2, 0xbeef));
  CHECK(memory.read(0x0800'0200, 2) == 0xbeefu);
  CHECK(memory.read(0x0800'0300, 4) == 0xffff'ffffu);
}

TEST_CASE("an rx alias over rw SRAM shares the buffer and keeps each protection")
{
  auto desc = m33_code_alias();
  SUBCASE("alias listed after its target")
  {}
  SUBCASE("alias listed before its target")
  {
    std::ranges::rotate(desc.regions.begin() + 2, desc.regions.begin() + 3, desc.regions.end());
    REQUIRE(desc.regions[2].name == "SRAM_CODE");
  }
  recorded      made;
  core::machine target{desc, made.factory(), {}};
  auto const    found = mappings(made.module->attached_engine());
  REQUIRE(found.size() == 8);
  CHECK(found[2] == mapping{0x0a00'0000, 0x0a0b'ffff, rx});
  CHECK(found[3] == mapping{0x2000'0000, 0x200b'ffff, rw});

  auto const memory = target.mem();
  REQUIRE(memory.write(0x2000'0100, 4, 0xcafe'f00d));
  CHECK(memory.read(0x0a00'0100, 4) == 0xcafe'f00du);
}

TEST_CASE("debugger writes into executable memory replace translated code at every mapping")
{
  constexpr std::array<std::byte, 4> movs_r0_1_bkpt{
      std::byte{0x01}, std::byte{0x20}, std::byte{0x00}, std::byte{0xbe}};
  constexpr std::array<std::byte, 2> movs_r0_2{std::byte{0x02}, std::byte{0x20}};

  SUBCASE("flash and its alias")
  {
    recorded      made;
    core::machine target{m33(), made.factory(), {}};
    bkpt_runner   runner{target};
    auto const    memory = target.mem();
    REQUIRE(memory.write_block(0x0800'0400, movs_r0_1_bkpt));
    CHECK(runner.run(0x0800'0400) == 1);
    CHECK(runner.run(0x0000'0400) == 1);
    REQUIRE(memory.write_block(0x0000'0400, movs_r0_2));
    CHECK(runner.run(0x0800'0400) == 2);
    CHECK(runner.run(0x0000'0400) == 2);
    REQUIRE(memory.write(0x0800'0400, 2, 0x2003));
    CHECK(runner.run(0x0000'0400) == 3);
    CHECK(runner.run(0x0800'0400) == 3);
  }
  SUBCASE("code written through rw SRAM runs through its rx alias")
  {
    recorded      made;
    core::machine target{m33_code_alias(), made.factory(), {}};
    bkpt_runner   runner{target};
    auto const    memory = target.mem();
    REQUIRE(memory.write_block(0x2000'0400, movs_r0_1_bkpt));
    CHECK(runner.run(0x0a00'0400) == 1);
    REQUIRE(memory.write(0x2000'0400, 2, 0x2002));
    CHECK(runner.run(0x0a00'0400) == 2);
  }
}

TEST_CASE("memory view reads and writes RAM and flash as the debugger")
{
  core::machine target{m33(), popcorn::testing::test_arch_factory(), {}};
  auto const    memory = target.mem();

  REQUIRE(memory.write(0x2000'0000, 1, 0xab));
  REQUIRE(memory.write(0x2000'0002, 2, 0xcdef));
  REQUIRE(memory.write(0x2000'0004, 4, 0x0102'0304));
  CHECK(memory.read(0x2000'0000, 1) == 0xabu);
  CHECK(memory.read(0x2000'0002, 2) == 0xcdefu);
  CHECK(memory.read(0x2000'0000, 4) == 0xcdef'00abu);
  CHECK(memory.read(0x2000'0004, 1) == 0x04u);
  CHECK(memory.read(0x2000'0006, 2) == 0x0102u);

  REQUIRE(memory.store<std::uint64_t>(0x2000'0101, 0x1122'3344'5566'7788));
  CHECK(memory.load<std::uint64_t>(0x2000'0101) == 0x1122'3344'5566'7788u);
  CHECK(memory.read(0x2000'0100, 4) == 0x6677'8800u);
  REQUIRE(memory.store<double>(0x2000'0203, 2.5));
  CHECK(memory.load<double>(0x2000'0203) == 2.5);

  std::array<std::byte, 4> tail{};
  REQUIRE(memory.store<std::uint16_t>(0x200b'fffe, 0x5aa5));
  auto const read = memory.read_block(0x200b'fffe, tail);
  REQUIRE_FALSE(read.has_value());
  CHECK(read.error() == core::block_error{popcorn::bus_error::unmapped, 0x200c'0000});
  CHECK(tail[0] == std::byte{0xa5});
  CHECK(tail[1] == std::byte{0x5a});
  CHECK(memory.read(0x6000'0000, 4).error() == popcorn::bus_error::unmapped);
  CHECK(memory.write(0x6000'0000, 4, 0).error() == popcorn::bus_error::unmapped);

  REQUIRE(memory.write(0x0800'1000, 4, 0x4770'4770));
  CHECK(memory.read(0x0800'1000, 4) == 0x4770'4770u);
}

TEST_CASE("flash denies CPU and DMA writes and accepts debugger writes")
{
  recorded                           made;
  core::machine                      target{m33(), made.factory(), {}};
  auto&                              services = made.module->attached_services();
  constexpr std::array<std::byte, 2> word{std::byte{0x12}, std::byte{0x34}};

  for(auto const by : {popcorn::initiator::cpu, popcorn::initiator::dma})
  {
    CAPTURE(by);
    CHECK(services.write(0x0800'0000, 4, 0, by).error() == popcorn::bus_error::denied);
    CHECK(
        services.write_block(0x0800'0000, word, by).error()
        == core::block_error{popcorn::bus_error::denied, 0x0800'0000});
    CHECK(services.read(0x0800'0000, 4, by) == 0xffff'ffffu);
  }
  REQUIRE(services.write(0x0800'0000, 4, 0x1234'5678, popcorn::initiator::debugger));
  CHECK(services.read(0x0800'0000, 4, popcorn::initiator::cpu) == 0x1234'5678u);
  REQUIRE(services.write_block(0x0800'0004, word, popcorn::initiator::debugger));
  CHECK(services.read(0x0800'0004, 2, popcorn::initiator::dma) == 0x3412u);
}

TEST_CASE(
    "a lookup finds the region holding every byte of an access, at its edges and not across them")
{
  constexpr std::uint64_t scratch_start = 0x3000'0000;
  constexpr std::uint32_t scratch_size  = 0x1000;
  for(auto const& desc : {m33(), m33_code_alias()})
  {
    for(auto const with_scratch : {false, true})
    {
      CAPTURE(with_scratch);
      core::machine_options options;
      if(with_scratch)
      {
        options.scratch = popcorn::address_range{
            .name = "arena", .start = static_cast<address>(scratch_start), .size = scratch_size};
      }
      core::machine target{desc, popcorn::testing::test_arch_factory(), options};
      auto const    memory = target.mem();
      struct span
      {
        std::uint64_t first;
        std::uint64_t size;
      };
      std::vector<span> spans;
      for(auto const& region : desc.regions)
      {
        spans.push_back({region.start, region.size});
      }
      if(with_scratch)
      {
        spans.push_back({scratch_start, scratch_size});
      }
      auto const inside = [&](std::uint64_t at, std::uint64_t bytes) {
        return std::ranges::any_of(
            spans, [&](span const& r) { return at >= r.first and at + bytes <= r.first + r.size; });
      };
      for(auto const& region : spans)
      {
        CAPTURE(region.first);
        auto const first = region.first;
        auto const last  = first + region.size - 1;
        for(auto const at :
            {first - 1, first, first + 1, first + region.size / 2, last - 3, last - 1, last,
             last + 1})
        {
          if(at > 0xffff'ffffu)
          {
            continue;
          }
          for(std::uint8_t const bytes : {1, 2, 4})
          {
            CAPTURE(at);
            CAPTURE(bytes);
            CHECK(memory.is_plain_memory(static_cast<address>(at), bytes) == inside(at, bytes));
          }
        }
      }
      CHECK_FALSE(memory.is_plain_memory(0x6000'0000, 1));
      CHECK_FALSE(memory.is_plain_memory(0xffff'fffc, 4));
    }
  }
}

TEST_CASE("register view round-trips every test arch register")
{
  core::machine target{m33(), popcorn::testing::test_arch_factory(), {}};
  auto const    registers = target.regs();
  REQUIRE(registers.list().size() == 21);
  CHECK_FALSE(registers.find("basepri").has_value());
  REQUIRE(registers.find("r0").has_value());

  for(auto const& reg : registers.list())
  {
    CAPTURE(reg.name);
    auto const value = reg.name == "xpsr"    ? std::uint64_t{0xf100'0000}
                     : reg.name == "control" ? std::uint64_t{0}
                     : reg.name == "primask" ? std::uint64_t{1}
                                             : std::uint64_t{0x2000'1230};
    registers.write(reg, value);
    CHECK(registers.read(reg) == value);
  }
  registers.write(*registers.find("pc"), 0x0800'0120);
  CHECK(registers.pc() == 0x0800'0120);
}

TEST_CASE("a lazy buffer reads zero and costs only the pages it touches")
{
  constexpr auto size  = std::size_t{64} << 20;
  auto           bytes = core::allocate_lazy(size);
  REQUIRE(bytes != nullptr);
  CHECK(reinterpret_cast<std::uintptr_t>(bytes.get()) % 4096 == 0);
  CHECK(bytes.get_deleter().mapped);
  CHECK(bytes.get_deleter().size == size);

  CHECK(bytes[0] == std::byte{0});
  CHECK(bytes[size / 2] == std::byte{0});
  CHECK(bytes[size - 1] == std::byte{0});
  auto const unit = commit_unit();
  INFO("commit unit ", unit);
  CHECK(resident_bytes(bytes.get(), size) <= 3 * unit);

  std::fill_n(bytes.get() + (std::size_t{8} << 20), std::size_t{1} << 20, std::byte{0xa5});
  auto const grown = resident_bytes(bytes.get(), size);
  CHECK(grown >= (std::size_t{1} << 20));
  CHECK(grown <= 3 * unit + (std::size_t{1} << 20) + unit);
}

TEST_CASE("release zeroes a touched range and returns its pages")
{
  constexpr auto size  = std::size_t{16} << 20;
  auto           bytes = core::allocate_lazy(size);
  std::fill_n(bytes.get(), size, std::byte{0x5a});
  CHECK(resident_bytes(bytes.get(), size) == size);

  core::release(bytes, std::size_t{4} << 20, std::size_t{8} << 20);
  CHECK(resident_bytes(bytes.get(), size) == size - (std::size_t{8} << 20));
  CHECK(bytes[(std::size_t{4} << 20)] == std::byte{0});
  CHECK(bytes[(std::size_t{12} << 20) - 1] == std::byte{0});
  CHECK(bytes[(std::size_t{4} << 20) - 1] == std::byte{0x5a});
  CHECK(bytes[std::size_t{12} << 20] == std::byte{0x5a});

  CHECK_NOTHROW(core::release(bytes, std::size_t{4} << 20, std::size_t{8} << 20));
  CHECK(bytes[std::size_t{8} << 20] == std::byte{0});
}

TEST_CASE("release leaves an eager buffer unchanged")
{
  auto bytes =
      core::host_bytes{static_cast<std::byte*>(::operator new[](4096, std::align_val_t{4096}))};
  bytes[0] = std::byte{0x11};
  core::release(bytes, 0, 4096);
  CHECK(bytes[0] == std::byte{0x11});
}

struct address_space_limit
{
  rlimit saved{};

  explicit address_space_limit(std::size_t bytes)
  {
    REQUIRE(::getrlimit(RLIMIT_AS, &saved) == 0);
    auto limited     = saved;
    limited.rlim_cur = bytes;
    REQUIRE(::setrlimit(RLIMIT_AS, &limited) == 0);
  }

  address_space_limit(address_space_limit const&)                    = delete;
  auto operator=(address_space_limit const&) -> address_space_limit& = delete;

  ~address_space_limit()
  {
    ::setrlimit(RLIMIT_AS, &saved);
  }
};

TEST_CASE("a lazy buffer the address space cannot hold throws and names the size")
{
  constexpr auto size = std::size_t{1} << 30;
  std::string    message;
  {
    address_space_limit const limit{mapped_bytes() + (std::size_t{64} << 20)};
    try
    {
      [[maybe_unused]] auto const bytes = core::allocate_lazy(size);
    }
    catch(popcorn::emulation_error const& error)
    {
      message = error.what();
    }
  }
  CHECK(message.find("0x40000000") != std::string::npos);
}

TEST_CASE("release refuses a range that leaves the buffer and leaves its neighbour intact")
{
  auto const       unit = std::size_t{1} << 20;
  auto             base = core::allocate_lazy(3 * unit).release();
  core::host_bytes first{
      base, core::buffer_free{.size = unit, .mapped = true}
  };
  core::host_bytes rest{
      base + unit, core::buffer_free{.size = 2 * unit, .mapped = true}
  };
  std::fill_n(rest.get(), 2 * unit, std::byte{0x5a});

  CHECK_THROWS_AS(core::release(first, 0, 2 * unit), popcorn::emulation_error);
  CHECK_THROWS_AS(core::release(first, unit, 4096), popcorn::emulation_error);
  CHECK_THROWS_AS(core::release(first, 2 * unit, 0), popcorn::emulation_error);
  CHECK(rest[0] == std::byte{0x5a});
  CHECK(rest[2 * unit - 1] == std::byte{0x5a});
  CHECK_NOTHROW(core::release(first, 0, unit));
  CHECK_NOTHROW(core::release(first, unit, 0));
}

TEST_CASE("destroying a lazy buffer unmaps it")
{
  constexpr auto size  = std::size_t{4} << 20;
  auto           bytes = core::allocate_lazy(size);
  auto* const    base  = bytes.get();
  unsigned char  vec[1]{};
  CHECK(::mincore(base, 4096, vec) == 0);
  auto const mapped = mapped_bytes();
  bytes.reset();
  CHECK(mapped - mapped_bytes() == size);
  CHECK(::mincore(base, 4096, vec) == -1);
  CHECK(errno == ENOMEM);
}
