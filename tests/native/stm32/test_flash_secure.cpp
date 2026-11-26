#include "../../../native/src/core/machine_impl.hpp"
#include "../support/inert_model.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/arch/armv8m/armv8m.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/model.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/builtin.hpp>

#include <doctest/doctest.h>

#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
namespace stm32  = popcorn::periph::stm32;
using popcorn::address;
using popcorn::bus_attrs;
using popcorn::icount;
using popcorn::initiator;
using popcorn::testing::u575;

constexpr bus_attrs secure_priv{.by = initiator::cpu, .secure = true, .privileged = true};
constexpr bus_attrs secure_unpriv{.by = initiator::cpu, .secure = true, .privileged = false};
constexpr bus_attrs nonsecure_priv{.by = initiator::cpu, .secure = false, .privileged = true};
constexpr bus_attrs nonsecure_unpriv{.by = initiator::cpu, .secure = false, .privileged = false};

constexpr address       flash_ns       = 0x0800'0000;
constexpr address       flash_s        = 0x0c00'0000;
constexpr address       page_bytes     = 0x2000;
constexpr address       idle_at        = 0x2000'2000;
constexpr address       code_at        = 0x2000'2100;
constexpr address       vectors_at     = 0x2000'3000;
constexpr address       handler_at     = 0x2000'3100;
constexpr address       stack_top      = 0x2000'3800;
constexpr address       vtor           = 0xe000'ed08;
constexpr address       hfsr           = 0xe000'ed2c;
constexpr address       cfsr           = 0xe000'ed28;
constexpr address       sau_ctrl       = 0xe000'edd0;
constexpr address       sau_rnr        = 0xe000'edd8;
constexpr address       sau_rbar       = 0xe000'eddc;
constexpr address       sau_rlar       = 0xe000'ede0;
constexpr std::uint32_t sau_enable     = 1;
constexpr address       nonsecure_cfsr = 0xe002'ed28;
constexpr std::uint32_t sau_allns      = 2;
constexpr std::uint32_t key1           = 0x4567'0123;
constexpr std::uint32_t key2           = 0xcdef'89ab;
constexpr std::uint32_t pg             = 1u << 0;
constexpr std::uint32_t per            = 1u << 1;
constexpr std::uint32_t mer1           = 1u << 2;
constexpr std::uint32_t mer2           = 1u << 15;
constexpr std::uint32_t strt           = 1u << 16;
constexpr std::uint32_t optstrt        = 1u << 17;
constexpr std::uint32_t eopie          = 1u << 24;
constexpr std::uint32_t inv            = 1u << 29;
constexpr std::uint32_t eop            = 1u << 0;
constexpr std::uint32_t wrperr         = 1u << 4;
constexpr std::uint32_t pgserr         = 1u << 7;
constexpr std::uint32_t bsy            = 1u << 16;
constexpr std::uint32_t flash_irq      = 6;
constexpr std::uint32_t flash_s_irq    = 7;
constexpr std::uint32_t cfsr_ibuserr   = 1u << 8;
constexpr std::uint32_t hfsr_forced    = 1u << 30;
constexpr std::uint16_t bkpt           = 0xbe01;
constexpr std::uint16_t ldr_r2_r0      = 0x6802;
constexpr std::uint16_t str_r1_r0      = 0x6001;

auto pnb(std::uint32_t page) -> std::uint32_t
{
  return page << 3;
}

class probe final : public popcorn::testing::inert_model
{
public:
  explicit probe(periph::model_context& ctx) : ctx_{ctx}
  {}

  auto on_read(periph::register_file&, std::uint32_t, std::uint8_t, periph::access_ctx)
      -> std::expected<std::uint32_t, popcorn::bus_error> override
  {
    return 0;
  }

  [[nodiscard]] auto services() const -> core::machine_services&
  {
    return ctx_.services;
  }

private:
  periph::model_context& ctx_;
};

auto unit(std::string_view name) -> popcorn::peripheral_desc const&
{
  return *std::ranges::find(u575().peripherals, name, &popcorn::peripheral_desc::name);
}

auto address_of(std::string_view peripheral, std::string_view reg) -> address
{
  auto const& p     = unit(peripheral);
  auto const* found = popcorn::find_register(p, reg);
  REQUIRE(found != nullptr);
  return p.base + found->offset;
}

auto bit(std::string_view peripheral, std::string_view reg, std::string_view field) -> std::uint32_t
{
  auto const* found = popcorn::find_register(unit(peripheral), reg);
  REQUIRE(found != nullptr);
  auto const bits = std::ranges::find(found->fields, field, &popcorn::field_desc::name);
  REQUIRE(bits != found->fields.end());
  return std::uint32_t{1} << bits->lsb;
}

struct rig
{
  std::unique_ptr<core::machine> target;
  probe*                         bus{};
  std::vector<core::log_record>  logged{};
  core::hook_handle              sink{};

  explicit rig(
      bool                        trustzone,
      stm32::option_bytes         wanted = {.tzen = true},
      popcorn::arch::fault_policy faults = popcorn::arch::fault_policy::stop)
  {
    stm32::register_builtin_models();
    auto options   = popcorn::testing::stm32_options();
    options.faults = faults;
    options.raz_wi = stm32::raz_wi_map(u575());
    if(trustzone)
    {
      wanted.tzen = true;
      REQUIRE(stm32::configure_option_bytes(u575(), wanted, options).has_value());
    }
    options.models.emplace(
        "LPGPIO1", [this](periph::model_context& ctx, popcorn::peripheral_desc const&) {
          auto made = std::make_shared<probe>(ctx);
          bus       = made.get();
          return made;
        });
    target = std::make_unique<core::machine>(u575(), popcorn::arch::armv8m::factory(), options);
    sink =
        target->add_log_sink([this](core::log_record const& record) { logged.push_back(record); });
    target->reset();
    REQUIRE(target->mem().write(idle_at, 2, 0xe7fe));
  }

  auto write(std::string_view reg, std::uint32_t value, bus_attrs attrs) const -> void
  {
    REQUIRE(bus->services().write(address_of("FLASH", reg), 4, value, attrs).has_value());
  }

  auto write(std::string_view peripheral, std::string_view reg, std::uint32_t value) const -> void
  {
    REQUIRE(bus->services().write(address_of(peripheral, reg), 4, value, secure_priv).has_value());
  }

  [[nodiscard]] auto read(std::string_view reg, bus_attrs attrs) const -> std::uint32_t
  {
    auto const value = bus->services().read(address_of("FLASH", reg), 4, attrs);
    REQUIRE(value.has_value());
    return *value;
  }

  [[nodiscard]] auto peek(std::string_view peripheral, std::string_view reg) const -> std::uint32_t
  {
    auto const* found = popcorn::find_register(unit(peripheral), reg);
    REQUIRE(found != nullptr);
    return target->peripheral(peripheral).peek(found->offset & ~3u);
  }

  [[nodiscard]] auto peek(std::string_view reg) const -> std::uint32_t
  {
    return peek("FLASH", reg);
  }

  [[nodiscard]] auto word(address at) const -> std::uint32_t
  {
    auto const value = target->mem().read(at, 4);
    REQUIRE(value.has_value());
    return static_cast<std::uint32_t>(*value);
  }

  [[nodiscard]] auto pending(std::uint32_t irq) const -> bool
  {
    return (word(0xe000'e200u + 4 * (irq / 32)) >> (irq % 32) & 1u) != 0;
  }

  [[nodiscard]] auto tzic(std::string_view field) const -> bool
  {
    return (peek("GTZC1_TZIC", "SR4") & bit("GTZC1_TZIC", "SR4", field)) != 0;
  }

  auto clear_events() const -> void
  {
    write("GTZC1_TZIC", "FCR4", ~0u);
    REQUIRE(peek("GTZC1_TZIC", "SR4") == 0);
  }

  auto unlock(bool secure) const -> void
  {
    auto const attrs = secure ? secure_priv : nonsecure_priv;
    write(secure ? "SECKEYR" : "NSKEYR", key1, attrs);
    write(secure ? "SECKEYR" : "NSKEYR", key2, attrs);
    REQUIRE((peek(secure ? "SECCR" : "NSCR") >> 31) == 0);
  }

  auto store(address at, std::initializer_list<std::uint32_t> words, bus_attrs attrs) const -> void
  {
    for(auto const [index, value] : std::views::enumerate(words))
    {
      REQUIRE(
          bus->services().write(at + 4 * static_cast<address>(index), 4, value, attrs).has_value());
    }
  }

  auto settle(std::chrono::microseconds wait = std::chrono::microseconds{2000}) const -> void
  {
    auto const& clock = target->virtual_clock();
    auto const  until =
        popcorn::vtime{clock.time().ps + static_cast<std::uint64_t>(wait.count()) * 1'000'000u};
    target->regs().write(*target->regs().find("pc"), idle_at | 1u);
    for(;;)
    {
      auto const result = target->run_slice(
          {.max_instructions = icount{50'000'000},
           .wall_budget      = std::chrono::seconds{60},
           .until_time       = until});
      if(result.stopped)
      {
        REQUIRE(result.stopped->reason == popcorn::stop_reason::time);
        return;
      }
    }
  }

  auto set(std::string_view name, std::uint64_t value) const -> void
  {
    target->regs().write(*target->regs().find(name), value);
  }

  [[nodiscard]] auto get(std::string_view name) const -> std::uint64_t
  {
    return target->regs().read(*target->regs().find(name));
  }

  auto engine_secure(bool secure) const -> void
  {
    std::uint32_t value = secure ? 1 : 0;
    REQUIRE(
        uc_reg_write(core::machine_internals::engine(*target), UC_ARM_REG_SECURE, &value)
        == UC_ERR_OK);
  }

  auto put(address at, std::initializer_list<std::uint16_t> code) const -> void
  {
    for(auto const [index, insn] : std::views::enumerate(code))
    {
      REQUIRE(target->mem().write(at + 2 * static_cast<address>(index), 2, insn));
    }
  }

  auto sau_region(std::uint32_t number, address base, address limit) const -> void
  {
    REQUIRE(target->mem().write(sau_rnr, 4, number));
    REQUIRE(target->mem().write(sau_rbar, 4, base));
    REQUIRE(target->mem().write(sau_rlar, 4, (limit & ~0x1fu) | 1u));
  }

  auto run_code(std::initializer_list<std::uint16_t> code, icount bound) const -> popcorn::stop
  {
    put(code_at, code);
    set("pc", code_at | 1u);
    auto const result = target->run_slice({.max_instructions = bound});
    REQUIRE(result.stopped.has_value());
    return *result.stopped;
  }

  [[nodiscard]] auto warned(std::string_view text) const -> std::size_t
  {
    return static_cast<std::size_t>(std::ranges::count_if(logged, [text](auto const& record) {
      return record.peripheral == "FLASH" and record.message.contains(text);
    }));
  }
};

auto nonsecure_code(rig const& r) -> void
{
  auto const block = (code_at - 0x2000'0000) / 0x200;
  for(auto const prefix : {"SECCFGR", "PRIVCFGR"})
  {
    auto const name = std::format("{}{}", prefix, block / 32);
    r.write("GTZC1_MPCBB1", name, r.peek("GTZC1_MPCBB1", name) & ~(1u << (block % 32)));
  }
  REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_allns));
  r.engine_secure(false);
}

constexpr stm32::option_bytes four_secure_pages{
    .tzen   = true,
    .secwm1 = stm32::page_range{.first = 0, .last = 3},
    .secwm2 = stm32::no_area{}
};

TEST_CASE(
    "with TZEN = 0 SECKEYR, SECSR, SECCR, SECBB and SECHDPCR read zero and ignore writes, SECCR "
    "no longer 0x80000000, RM0456 7.5.1")
{
  rig const r{false};
  CHECK(r.peek("SECCR") == 0x8000'0000u);
  for(auto const reg : {"SECKEYR", "SECSR", "SECCR", "SEC1BBR1", "SEC2BBR8", "SECHDPCR"})
  {
    CAPTURE(reg);
    r.write(reg, 0x5a5a'0003, secure_priv);
    r.write(reg, 0x5a5a'0003, nonsecure_priv);
    CHECK(r.read(reg, secure_priv) == 0);
    CHECK(r.read(reg, nonsecure_priv) == 0);
    CHECK(r.word(address_of("FLASH", reg)) == 0);
  }
  CHECK(r.peek("SECCR") == 0x8000'0000u);
  CHECK(r.peek("SEC1BBR1") == 0);
  r.write("PRIVCFGR", 3, nonsecure_unpriv);
  CHECK(r.read("PRIVCFGR", nonsecure_unpriv) == 3);
  r.write("PRIV1BBR1", 0x10, nonsecure_unpriv);
  CHECK(r.read("PRIV1BBR1", nonsecure_unpriv) == 0);
  r.write("PRIV1BBR1", 0x10, nonsecure_priv);
  CHECK(r.read("PRIV1BBR1", nonsecure_unpriv) == 0x10);
}

TEST_CASE(
    "RM0456 Table 68 and 7.3.7: a program through each register set lands only on a page of its "
    "security, SECWM1 pages 0 to 3")
{
  rig const r{true, four_secure_pages};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  r.unlock(true);
  r.unlock(false);
  r.write("SECCR", pg | eopie, secure_priv);
  r.store(flash_s, {1, 2, 3, 4}, secure_priv);
  CHECK((r.peek("SECSR") & bsy) != 0);
  CHECK((r.peek("NSSR") & bsy) != 0);
  r.settle();
  CHECK(r.word(flash_s + 12) == 4);
  CHECK(r.peek("SECSR") == eop);
  CHECK(r.peek("NSSR") == 0);
  CHECK(r.pending(flash_s_irq));
  CHECK_FALSE(r.pending(flash_irq));
  CHECK_FALSE(r.tzic("FLASHF"));
  r.write("SECSR", eop, secure_priv);

  r.store(flash_s + 8 * page_bytes, {5, 6, 7, 8}, secure_priv);
  r.settle();
  CHECK(r.word(flash_ns + 8 * page_bytes) == 0xffff'ffff);
  CHECK((r.peek("SECSR") & wrperr) != 0);
  CHECK((r.peek("NSSR") & wrperr) == 0);
  CHECK(r.tzic("FLASHF"));
  r.clear_events();
  r.write("SECCR", 0, secure_priv);
  r.write("SECSR", ~0u, secure_priv);

  r.write("NSCR", pg, nonsecure_priv);
  r.store(flash_ns + 8 * page_bytes, {5, 6, 7, 8}, nonsecure_priv);
  r.settle();
  CHECK(r.word(flash_ns + 8 * page_bytes + 4) == 6);
  CHECK(r.peek("NSSR") == 0);
  CHECK_FALSE(r.tzic("FLASHF"));

  r.store(flash_ns + 16, {9, 10, 11, 12}, nonsecure_priv);
  r.settle();
  CHECK(r.word(flash_s + 16) == 0xffff'ffff);
  CHECK((r.peek("NSSR") & wrperr) != 0);
  CHECK((r.peek("SECSR") & wrperr) == 0);
  CHECK(r.tzic("FLASHF"));
}

TEST_CASE(
    "RM0456 Table 68: the bootloader's straddling erase, page 3 through SECCR and page 4 through "
    "NSCR, erases both, and each set refuses the other's page")
{
  rig const r{true, four_secure_pages};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  for(address const at : {flash_ns + 3 * page_bytes, flash_ns + 4 * page_bytes})
  {
    REQUIRE(r.target->mem().write(at, 4, 0));
  }
  r.unlock(true);
  r.unlock(false);
  r.write("NSCR", per | pnb(3) | strt, nonsecure_priv);
  CHECK((r.peek("NSSR") & wrperr) != 0);
  CHECK((r.peek("NSSR") & bsy) == 0);
  CHECK((r.peek("NSCR") & strt) == 0);
  CHECK(r.tzic("FLASHF"));
  r.clear_events();
  r.write("SECCR", per | pnb(4) | strt, secure_priv);
  CHECK((r.peek("SECSR") & wrperr) != 0);
  CHECK(r.tzic("FLASHF"));
  r.write("NSSR", ~0u, nonsecure_priv);
  r.write("SECSR", ~0u, secure_priv);

  r.write("SECCR", per | pnb(3) | strt, secure_priv);
  r.settle();
  r.write("SECCR", 0, secure_priv);
  r.write("NSCR", per | pnb(4) | strt, nonsecure_priv);
  r.settle();
  CHECK(r.word(flash_ns + 3 * page_bytes) == 0xffff'ffff);
  CHECK(r.word(flash_ns + 4 * page_bytes) == 0xffff'ffff);
  CHECK(r.peek("NSSR") == 0);
  CHECK(r.peek("SECSR") == 0);
}

TEST_CASE(
    "RM0456 Table 70: a bank erase over Secure and Non-secure pages is refused whole by either "
    "set, a bank erase of an all-Secure bank runs")
{
  {
    rig const r{true, four_secure_pages};
    popcorn::testing::enable_clocks(
        *r.target, {
                       {"AHB1ENR", "GTZC1EN"}
    });
    REQUIRE(r.target->mem().write(flash_ns + 5 * page_bytes, 4, 0));
    r.unlock(true);
    r.unlock(false);
    r.write("SECCR", mer1 | strt, secure_priv);
    CHECK((r.peek("SECSR") & wrperr) != 0);
    CHECK(r.tzic("FLASHF"));
    r.clear_events();
    r.write("NSCR", mer1 | strt, nonsecure_priv);
    CHECK((r.peek("NSSR") & wrperr) != 0);
    CHECK(r.tzic("FLASHF"));
    CHECK(r.word(flash_ns + 5 * page_bytes) == 0);
  }
  {
    rig const r{true};
    REQUIRE(r.target->mem().write(flash_ns + 5 * page_bytes, 4, 0));
    r.unlock(true);
    r.write("SECCR", mer1 | strt, secure_priv);
    CHECK((r.peek("SECSR") & bsy) != 0);
    r.settle(std::chrono::microseconds{200'000});
    CHECK(r.word(flash_ns + 5 * page_bytes) == 0xffff'ffff);
    CHECK(r.peek("SECSR") == 0);
  }
}

TEST_CASE(
    "RM0456 7.3.9: the Non-secure STRT set by a Secure access is a Non-secure PGSERR, a store of "
    "the other set into a filling buffer a PGSERR of its own set, popcorn's rule, RM0456 leaves "
    "it unstated")
{
  rig const r{true, four_secure_pages};
  r.unlock(true);
  r.unlock(false);
  r.write("NSCR", per | pnb(5) | strt, secure_priv);
  CHECK((r.peek("NSSR") & pgserr) != 0);
  CHECK((r.peek("NSSR") & bsy) == 0);
  r.write("NSSR", ~0u, nonsecure_priv);
  r.write("NSCR", pg, nonsecure_priv);
  r.write("SECCR", pg, secure_priv);
  r.store(flash_ns + 8 * page_bytes, {1}, nonsecure_priv);
  CHECK((r.peek("NSSR") & (1u << 17)) != 0);
  CHECK((r.peek("SECSR") & (1u << 17)) != 0);
  r.store(flash_s, {2}, secure_priv);
  CHECK((r.peek("SECSR") & pgserr) != 0);
  CHECK((r.peek("NSSR") & pgserr) == 0);
  CHECK((r.peek("NSSR") & (1u << 17)) == 0);
}

TEST_CASE(
    "RM0456 Table 72: a Non-secure access to SECCR is RAZ/WI with FLASH_REGIE, SPRIV and NSPRIV "
    "make their set RAZ/WI to unprivileged accesses")
{
  rig const r{true, four_secure_pages};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  CHECK(r.read("SECCR", nonsecure_priv) == 0);
  CHECK(r.tzic("FLASH_REGF"));
  r.clear_events();
  r.write("SECKEYR", key1, nonsecure_priv);
  r.write("SECKEYR", key2, nonsecure_priv);
  CHECK((r.peek("SECCR") >> 31) == 1);
  CHECK(r.tzic("FLASH_REGF"));
  r.clear_events();
  CHECK(r.read("SECCR", secure_unpriv) == 0x8000'0000u);
  CHECK(r.read("NSCR", nonsecure_unpriv) == 0xc000'0000u);
  CHECK_FALSE(r.tzic("FLASH_REGF"));

  r.write("PRIVCFGR", 3, nonsecure_unpriv);
  CHECK(r.peek("PRIVCFGR") == 0);
  r.write("PRIVCFGR", 3, nonsecure_priv);
  CHECK(r.peek("PRIVCFGR") == 2);
  r.write("PRIVCFGR", 3, secure_priv);
  CHECK(r.peek("PRIVCFGR") == 3);
  CHECK(r.read("PRIVCFGR", nonsecure_unpriv) == 3);
  CHECK(r.read("SECCR", secure_unpriv) == 0);
  CHECK(r.read("NSCR", nonsecure_unpriv) == 0);
  CHECK(r.read("SECCR", secure_priv) == 0x8000'0000u);
  r.write("NSKEYR", key1, nonsecure_unpriv);
  r.write("NSKEYR", key2, nonsecure_unpriv);
  CHECK((r.peek("NSCR") >> 31) == 1);
  CHECK_FALSE(r.tzic("FLASH_REGF"));
}

TEST_CASE(
    "RM0456 Tables 75 and 76: SECBB takes a Secure write, from an unprivileged one only the "
    "unprivileged pages, PRIVBB a privileged one, from Non-secure only Non-secure pages")
{
  rig const r{true, four_secure_pages};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  r.write("SEC1BBR1", 0xf0, nonsecure_priv);
  CHECK(r.peek("SEC1BBR1") == 0);
  CHECK(r.tzic("FLASH_REGF"));
  CHECK(r.read("SEC1BBR1", nonsecure_unpriv) == 0);
  r.clear_events();
  r.write("PRIV1BBR1", 0xff, nonsecure_unpriv);
  CHECK(r.peek("PRIV1BBR1") == 0);
  r.write("PRIV1BBR1", 0xff, nonsecure_priv);
  CHECK(r.peek("PRIV1BBR1") == 0xf0);
  r.write("PRIV1BBR1", 0x30, secure_priv);
  CHECK(r.peek("PRIV1BBR1") == 0x30);
  r.write("SEC1BBR1", 0x330, secure_unpriv);
  CHECK(r.peek("SEC1BBR1") == 0x300);
  r.write("SEC1BBR1", 0x330, secure_priv);
  CHECK(r.peek("SEC1BBR1") == 0x330);
  CHECK(r.read("SEC1BBR1", nonsecure_unpriv) == 0x330);
  r.write("PRIV1BBR1", 0x00, nonsecure_priv);
  CHECK(r.peek("PRIV1BBR1") == 0x30);
  r.write("PRIV1BBR2", ~0u, nonsecure_priv);
  CHECK(r.peek("PRIV1BBR2") == ~0u);
  r.write("PRIV1BBR3", ~0u, nonsecure_priv);
  CHECK(r.peek("PRIV1BBR3") == 0);
  CHECK_FALSE(r.tzic("FLASH_REGF"));
}

TEST_CASE(
    "RM0456 7.5.4 and Table 68: a SECBB bit makes page 9 Secure: a Non-secure program is refused "
    "and a Non-secure load that read data before reads 0")
{
  rig const r{true, four_secure_pages};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  constexpr address page9 = flash_ns + 9 * page_bytes;
  REQUIRE(r.target->mem().write(page9 + 0x100, 4, 0x1234'5678));
  nonsecure_code(r);
  auto const load = [&r] {
    r.set("r0", page9 + 0x100);
    r.set("r2", 0xdead'beef);
    REQUIRE(r.run_code({ldr_r2_r0, bkpt}, icount{2}).reason == popcorn::stop_reason::user);
    return r.get("r2");
  };
  CHECK(load() == 0x1234'5678);
  r.write("SEC1BBR1", 1u << 9, secure_priv);
  CHECK(load() == 0);
  CHECK(r.tzic("FLASHF"));
  r.clear_events();
  r.unlock(false);
  r.write("NSCR", pg, nonsecure_priv);
  r.store(page9, {1, 2, 3, 4}, nonsecure_priv);
  CHECK((r.peek("NSSR") & wrperr) != 0);
  CHECK(r.word(page9) == 0xffff'ffff);
  CHECK(r.tzic("FLASHF"));
}

TEST_CASE(
    "RM0456 Table 73: an unprivileged program or erase of a privileged page is refused with "
    "WRPERR and no event, a privileged one lands")
{
  rig const         r{true, four_secure_pages};
  constexpr address page6 = flash_ns + 6 * page_bytes;
  r.write("PRIV1BBR1", 1u << 6, secure_priv);
  r.unlock(false);
  r.write("NSCR", pg, nonsecure_priv);
  r.store(page6, {1, 2, 3, 4}, nonsecure_unpriv);
  CHECK((r.peek("NSSR") & wrperr) != 0);
  CHECK_FALSE(r.tzic("FLASHF"));
  r.write("NSSR", ~0u, nonsecure_priv);
  r.store(page6, {1, 2, 3, 4}, nonsecure_priv);
  r.settle();
  CHECK(r.word(page6 + 8) == 3);
  r.write("NSCR", per | pnb(6) | strt, nonsecure_unpriv);
  CHECK((r.peek("NSSR") & wrperr) != 0);
  CHECK(r.word(page6 + 8) == 3);
}

TEST_CASE(
    "RM0456 7.5.3 and Table 68: with HDP1_ACCDIS set a Secure program and erase of the HDP area "
    "are refused, the bit is set-only and a system reset clears it")
{
  rig const r{
      true,
      {.secwm1 = stm32::page_range{.first = 0, .last = 3},
        .secwm2 = stm32::no_area{},
        .hdp1   = stm32::page_range{.first = 0, .last = 1}}
  };
  r.unlock(true);
  r.write("SECCR", pg, secure_priv);
  r.store(flash_s + page_bytes, {1, 2, 3, 4}, secure_priv);
  r.settle();
  CHECK(r.word(flash_s + page_bytes) == 1);
  r.write("SECHDPCR", 1, secure_priv);
  r.write("SECHDPCR", 0, secure_priv);
  CHECK(r.peek("SECHDPCR") == 1);
  r.write("SECHDPCR", 0xffff'fffc, secure_priv);
  CHECK(r.peek("SECHDPCR") == 1);
  CHECK(r.read("SECHDPCR", secure_priv) == 1);
  r.store(flash_s + page_bytes + 16, {1, 2, 3, 4}, secure_priv);
  CHECK((r.peek("SECSR") & wrperr) != 0);
  CHECK_FALSE(r.tzic("FLASHF"));
  r.write("SECSR", ~0u, secure_priv);
  r.write("SECCR", per | pnb(1) | strt, secure_priv);
  CHECK((r.peek("SECSR") & wrperr) != 0);
  r.write("SECSR", ~0u, secure_priv);
  r.write("SECCR", per | pnb(2) | strt, secure_priv);
  CHECK((r.peek("SECSR") & bsy) != 0);
  r.settle();
  r.target->reset(popcorn::reset_kind::software);
  CHECK(r.peek("SECHDPCR") == 0);
}

TEST_CASE("SECCR.INV is stored, and OPTSTRT under TrustZone completes and clears, RM0456 7.5.5")
{
  rig const r{true, four_secure_pages};
  r.unlock(true);
  r.write("SECCR", inv, secure_priv);
  CHECK(r.read("SECCR", secure_priv) == inv);
  r.unlock(false);
  r.write("OPTKEYR", 0x0819'2a3bu, nonsecure_priv);
  r.write("OPTKEYR", 0x4c5d'6e7fu, nonsecure_priv);
  r.write("NSCR", optstrt, nonsecure_priv);
  r.write("NSCR", optstrt, nonsecure_priv);
  CHECK((r.peek("NSCR") & optstrt) == 0);
  CHECK(r.warned("option-byte programming") == 0);
}

TEST_CASE(
    "a Secure core's store through an SAU Non-secure region programs a Non-secure page through "
    "NSCR, without the region it is a Secure store refused with SECSR.WRPERR, B10.2")
{
  constexpr address page8 = flash_ns + 8 * page_bytes;
  for(auto const sau_over : {true, false})
  {
    CAPTURE(sau_over);
    rig const r{true, four_secure_pages};
    r.unlock(false);
    r.write("NSCR", pg, nonsecure_priv);
    if(not sau_over)
    {
      r.unlock(true);
      r.write("SECCR", pg, secure_priv);
    }
    r.sau_region(0, page8, page8 + page_bytes - 32);
    REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_over ? sau_enable : 0u));
    r.set("r0", page8);
    r.set("r1", 0x0bad'f00d);
    auto const stopped = r.run_code({0x6001, 0x6041, 0x6081, 0x60c1, bkpt}, icount{5});
    CHECK(stopped.reason == popcorn::stop_reason::user);
    REQUIRE(r.target->mem().write(sau_ctrl, 4, 0));
    r.settle();
    CHECK(r.word(page8 + 12) == (sau_over ? 0x0bad'f00du : 0xffff'ffffu));
    CHECK((r.peek("NSSR") & wrperr) == 0);
    CHECK(((r.peek("SECSR") & wrperr) != 0) == not sau_over);
  }
}

TEST_CASE(
    "a SECBB store that makes the running Secure loop's flash page Non-secure faults its next "
    "fetch in an SAU-split page, RM0456 7.5.4, Table 68 and B3.11 RJQMQ")
{
  rig const         r{true, four_secure_pages, popcorn::arch::fault_policy::enter_handler};
  constexpr address page4 = flash_ns + 4 * page_bytes;
  r.write("SEC1BBR1", 1u << 4, secure_priv);
  r.put(handler_at, {bkpt});
  REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 3, 4, handler_at | 1u));
  REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
  r.set("msp", stack_top);
  r.put(page4, {0x3b01, 0x42a3, 0xd100, 0x6001, 0x2b00, 0xd1f9, bkpt});
  r.sau_region(0, page4 + 0x200, page4 + 0x3e0);
  REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_enable));
  r.set("r0", address_of("FLASH", "SEC1BBR1"));
  r.set("r1", 0);
  r.set("r3", 100);
  r.set("r4", 50);
  r.set("pc", page4 | 1u);
  auto const result = r.target->run_slice(
      {.max_instructions = icount{2000}, .wall_budget = std::chrono::seconds{60}});
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == popcorn::stop_reason::user);
  CHECK(r.get("pc") == handler_at + 2);
  CHECK((r.get("xpsr") & 0x1ff) == 3);
  CHECK((r.word(hfsr) & hfsr_forced) != 0);
  CHECK((r.word(cfsr) & cfsr_ibuserr) != 0);
  CHECK(r.word(static_cast<address>(r.get("msp")) + 24) == page4 + 8);
  CHECK(r.get("r3") == 50);
}

TEST_CASE("rewriting SECBB with its value keeps the page verdicts and the engine run")
{
  auto const runs = [](std::uint32_t toggle) {
    rig const  r{true, four_secure_pages};
    auto const before = core::machine_internals::counters(*r.target).engine_runs;
    r.put(code_at, {0x4071, 0x6001, 0x3b01, 0xd1fb, bkpt});
    r.set("r0", address_of("FLASH", "SEC1BBR1"));
    r.set("r1", 0);
    r.set("r6", toggle);
    r.set("r3", 1000);
    r.set("pc", code_at | 1u);
    auto const limit   = r.target->virtual_clock().now().value + 10'000;
    auto       stopped = false;
    while(not stopped and r.target->virtual_clock().now().value < limit)
    {
      auto const left   = limit - r.target->virtual_clock().now().value;
      auto const result = r.target->run_slice(
          {.max_instructions = icount{left}, .wall_budget = std::chrono::seconds{60}});
      if(result.stopped)
      {
        REQUIRE(result.stopped->reason == popcorn::stop_reason::user);
        stopped = true;
      }
    }
    if(not stopped)
    {
      FAIL("the SECBB loop did not reach its bkpt within 10'000 instructions");
    }
    return core::machine_internals::counters(*r.target).engine_runs - before;
  };
  CHECK(runs(0) <= 2);
  CHECK(runs(1u << 5) >= 1000);
}

TEST_CASE(
    "a TZEN=1 snapshot taken while a Secure program is BSY ends it in SECSR after a restore into "
    "a fresh machine, the Secure lock state kept")
{
  rig const r{true, four_secure_pages};
  r.unlock(true);
  r.write("SECCR", pg | eopie, secure_priv);
  r.store(flash_s + 32, {1, 2, 3, 4}, secure_priv);
  REQUIRE((r.peek("SECSR") & bsy) != 0);
  auto const taken = r.target->snapshot();
  rig const  fresh{true, four_secure_pages};
  fresh.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(taken.data()))});
  fresh.settle();
  CHECK(fresh.word(flash_s + 44) == 4);
  CHECK(fresh.peek("SECSR") == eop);
  CHECK((fresh.peek("SECCR") >> 31) == 0);
  CHECK(fresh.pending(flash_s_irq));
}

TEST_CASE(
    "power_cycle under TrustZone keeps the option bytes, resets SECBB, HDP1_ACCDIS, the MPCBB, "
    "the SAU and the security state")
{
  rig const r{
      true,
      {.secwm1 = stm32::page_range{.first = 0, .last = 3},
        .secwm2 = stm32::no_area{},
        .hdp1   = stm32::page_range{.first = 0, .last = 1}}
  };
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  auto const secwm = r.peek("SECWM1R1");
  r.write("SEC1BBR1", 0xf0, secure_priv);
  r.write("SECHDPCR", 1, secure_priv);
  r.write("GTZC1_MPCBB1", "SECCFGR0", 0xffff'fffe);
  r.sau_region(0, 0x2000'0000, 0x2000'03e0);
  REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_enable));
  r.engine_secure(false);
  r.target->power_cycle();
  CHECK(r.peek("SECWM1R1") == secwm);
  CHECK(r.peek("SEC1BBR1") == 0);
  CHECK(r.peek("SECHDPCR") == 0);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR0") == 0xffff'ffff);
  CHECK(r.word(sau_ctrl) == 0);
  std::uint32_t secure = 0;
  REQUIRE(
      uc_reg_read(core::machine_internals::engine(*r.target), UC_ARM_REG_SECURE, &secure)
      == UC_ERR_OK);
  CHECK(secure == 1);
  CHECK((r.get("pc") & ~1u) == (r.word(flash_s + 4) & ~1u));
}

constexpr stm32::option_bytes hidden_pages{
    .tzen   = true,
    .secwm1 = stm32::page_range{.first = 0, .last = 3},
    .secwm2 = stm32::no_area{},
    .hdp1   = stm32::page_range{.first = 0, .last = 1}
};

auto secure_vectors(rig const& r) -> void
{
  r.put(handler_at, {bkpt});
  REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 3, 4, handler_at | 1u));
  REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
  r.set("msp", stack_top);
}

auto load_from(rig const& r, address at, bool nonsecure, bool unprivileged) -> std::uint64_t
{
  if(nonsecure)
  {
    nonsecure_code(r);
  }
  r.set("control", unprivileged ? 1 : 0);
  r.set("r0", at);
  r.set("r2", 0xdead'beef);
  REQUIRE(r.run_code({ldr_r2_r0, bkpt}, icount{2}).reason == popcorn::stop_reason::user);
  r.set("control", 0);
  if(nonsecure)
  {
    r.engine_secure(true);
    REQUIRE(r.target->mem().write(sau_ctrl, 4, 0));
  }
  return r.get("r2");
}

TEST_CASE(
    "RM0456 7.5.3 and Table 68: with HDP1_ACCDIS set the HDP area reads 0 to a Secure load "
    "with no event and to a Non-secure one with FLASHF, a Secure fetch is a bus fault")
{
  rig const r{true, hidden_pages, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  REQUIRE(r.target->mem().write(flash_ns + page_bytes + 0x40, 4, 0x4444'4444));
  REQUIRE(r.target->mem().write(flash_ns + 2 * page_bytes, 4, 0x2222'2222));
  r.put(flash_ns + page_bytes, {bkpt});
  CHECK(load_from(r, flash_s + page_bytes + 0x40, false, false) == 0x4444'4444);
  r.write("SECHDPCR", 1, secure_priv);
  CHECK(load_from(r, flash_s + page_bytes + 0x40, false, false) == 0);
  CHECK_FALSE(r.tzic("FLASHF"));
  CHECK(load_from(r, flash_s + 2 * page_bytes, false, false) == 0x2222'2222);
  CHECK(load_from(r, flash_ns + page_bytes + 0x40, true, false) == 0);
  CHECK(r.tzic("FLASHF"));
  r.clear_events();
  secure_vectors(r);
  r.set("pc", (flash_s + page_bytes) | 1u);
  auto const fetched =
      r.target->run_slice({.max_instructions = icount{4}, .wall_budget = std::chrono::seconds{60}});
  REQUIRE(fetched.stopped.has_value());
  CHECK(fetched.stopped->reason == popcorn::stop_reason::user);
  CHECK(r.get("pc") == handler_at + 2);
  CHECK((r.get("xpsr") & 0x1ff) == 3);
  CHECK((r.word(hfsr) & hfsr_forced) != 0);
  CHECK((r.word(cfsr) & cfsr_ibuserr) != 0);
  CHECK(r.word(static_cast<address>(r.get("msp")) + 24) == flash_s + page_bytes);
  r.target->reset(popcorn::reset_kind::software);
  REQUIRE(r.target->mem().write(idle_at, 2, 0xe7fe));
  CHECK(load_from(r, flash_s + page_bytes + 0x40, false, false) == 0x4444'4444);
}

TEST_CASE(
    "RM0456 7.5.6 and Table 73: a PRIVBB page reads 0 to an unprivileged load with no event and "
    "data to a privileged one, an unprivileged fetch is a bus fault, popcorn's deviation from the "
    "zeros of Table 73")
{
  rig const r{true, four_secure_pages, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  constexpr address page6 = flash_ns + 6 * page_bytes;
  REQUIRE(r.target->mem().write(page6 + 0x20, 4, 0x6666'6666));
  CHECK(load_from(r, page6 + 0x20, true, true) == 0x6666'6666);
  r.write("PRIV1BBR1", 1u << 6, secure_priv);
  CHECK(load_from(r, page6 + 0x20, true, true) == 0);
  CHECK(load_from(r, page6 + 0x20, true, false) == 0x6666'6666);
  CHECK_FALSE(r.tzic("FLASHF"));
  r.put(page6, {bkpt});
  r.put(page6 + page_bytes, {bkpt});
  nonsecure_code(r);
  r.set("control", 1);
  r.set("pc", (page6 + page_bytes) | 1u);
  auto const control = r.target->run_slice({.max_instructions = icount{2}});
  REQUIRE(control.stopped.has_value());
  CHECK(control.stopped->reason == popcorn::stop_reason::user);
  secure_vectors(r);
  REQUIRE(r.target->mem().write(sau_ctrl, 4, 0));
  r.sau_region(0, page6, page6 + 2 * page_bytes - 0x20);
  r.sau_region(1, code_at & ~0x1ffu, (code_at & ~0x1ffu) + 0x1e0);
  REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_enable));
  std::uint32_t stack = (code_at & ~0x1ffu) + 0x1f0;
  REQUIRE(
      uc_reg_write(core::machine_internals::engine(*r.target), UC_ARM_REG_MSP_NS, &stack)
      == UC_ERR_OK);
  r.set("pc", page6 | 1u);
  auto const fetched =
      r.target->run_slice({.max_instructions = icount{4}, .wall_budget = std::chrono::seconds{60}});
  REQUIRE(fetched.stopped.has_value());
  CHECK(fetched.stopped->reason == popcorn::stop_reason::user);
  CHECK(r.get("pc") == handler_at + 2);
  CHECK((r.get("xpsr") & 0x1ff) == 3);
  CHECK((r.word(hfsr) & hfsr_forced) != 0);
  CHECK((r.word(cfsr) & cfsr_ibuserr) != 0);
  CHECK((r.word(nonsecure_cfsr) & cfsr_ibuserr) == 0);
  std::uint32_t framed = 0;
  REQUIRE(
      uc_reg_read(core::machine_internals::engine(*r.target), UC_ARM_REG_MSP_NS, &framed)
      == UC_ERR_OK);
  CHECK(framed == stack - 32);
  CHECK(r.word(framed + 24) == page6);
}

TEST_CASE(
    "RM0456 7.5.6, Tables 73, 74 and 77: with TZEN = 0 an unprivileged load of a PRIV1BBR1 page "
    "reads 0 and a privileged one its data, an unprivileged fetch is a bus fault, popcorn's "
    "deviation from the zeros of Table 73, an unprivileged program, page, bank or mass erase of "
    "it sets WRPERR and an unprivileged PRIV1BBR1 write is dropped")
{
  rig const         r{false};
  constexpr address page6 = flash_ns + 6 * page_bytes;
  constexpr address code  = page6 + 0x100;
  REQUIRE(r.target->mem().write(page6 + 0x20, 4, 0x6666'6666));
  r.put(code, {bkpt});
  CHECK(load_from(r, page6 + 0x20, false, true) == 0x6666'6666);
  r.write("PRIV1BBR1", 1u << 6, nonsecure_priv);
  CHECK(load_from(r, page6 + 0x20, false, true) == 0);
  CHECK(load_from(r, page6 + 0x20, false, false) == 0x6666'6666);
  CHECK(load_from(r, page6 - 4, false, true) == 0xffff'ffff);
  r.set("control", 1);
  r.set("pc", code | 1u);
  auto const fetched = r.target->run_slice({.max_instructions = icount{2}});
  REQUIRE(fetched.stopped.has_value());
  CHECK(fetched.stopped->reason == popcorn::stop_reason::fault);
  CHECK((r.word(cfsr) & cfsr_ibuserr) != 0);
  r.set("control", 0);
  r.set("pc", code | 1u);
  auto const privileged = r.target->run_slice({.max_instructions = icount{2}});
  REQUIRE(privileged.stopped.has_value());
  CHECK(privileged.stopped->reason == popcorn::stop_reason::user);
  r.write("PRIV1BBR1", 0, nonsecure_unpriv);
  CHECK(r.read("PRIV1BBR1", nonsecure_unpriv) == 1u << 6);
  CHECK(load_from(r, page6 + 0x20, false, true) == 0);
  r.unlock(false);
  r.write("NSCR", pg, nonsecure_priv);
  r.store(page6 + 0x40, {1, 2, 3, 4}, nonsecure_unpriv);
  CHECK((r.peek("NSSR") & wrperr) != 0);
  r.write("NSSR", ~0u, nonsecure_priv);
  r.settle();
  CHECK(r.word(page6 + 0x40) == 0xffff'ffff);
  r.store(page6 + 0x40, {1, 2, 3, 4}, nonsecure_priv);
  r.settle();
  CHECK((r.peek("NSSR") & wrperr) == 0);
  CHECK(r.word(page6 + 0x48) == 3);
  r.write("NSCR", 0, nonsecure_priv);
  for(auto const erase : {per | pnb(6) | strt, mer1 | strt, mer1 | mer2 | strt})
  {
    CAPTURE(erase);
    r.write("NSCR", erase, nonsecure_unpriv);
    CHECK((r.peek("NSSR") & wrperr) != 0);
    CHECK((r.peek("NSSR") & bsy) == 0);
    CHECK(r.word(page6 + 0x48) == 3);
    r.write("NSCR", 0, nonsecure_priv);
    r.write("NSSR", ~0u, nonsecure_priv);
  }
  r.write("NSCR", per | pnb(6) | strt, nonsecure_priv);
  r.settle(std::chrono::microseconds{5000});
  CHECK((r.peek("NSSR") & wrperr) == 0);
  CHECK(r.word(page6 + 0x48) == 0xffff'ffff);
  r.write("PRIV1BBR1", 0, nonsecure_priv);
  CHECK(load_from(r, page6 + 0x20, false, true) == 0xffff'ffff);
}

TEST_CASE(
    "RM0456 Table 73: with TZEN = 0 an unprivileged exception return from a frame across a "
    "PRIV1BBR1 page reads its words in that page as 0 and the others as data, as a frame moved "
    "one word at a time")
{
  struct outcome
  {
    popcorn::stop_reason         reason{};
    std::array<std::uint64_t, 5> regs{};
    std::uint64_t                pc{};

    auto operator==(outcome const&) const -> bool = default;
  };
  constexpr address page6     = flash_ns + 6 * page_bytes;
  constexpr address ret_at    = code_at + 0x40;
  auto const        unstacked = [](address frame, bool word_by_word) {
    rig const  r{false};
    auto const watch = word_by_word
                         ? std::optional{r.target->add_watch(
                               stack_top + 0x800, 4, core::watch_kind::write,
                               [](core::watch_hit const&) { return core::watch_action::resume; })}
                         : std::nullopt;
    std::array<std::uint32_t, 8> const words{0x1000'0000, 0x1000'0001, 0x1000'0002, 0x1000'0003,
                                             0x1212'1212, 0x1e1e,      ret_at,      0x0100'0000};
    for(std::size_t i = 0; i < words.size(); ++i)
    {
      REQUIRE(r.target->mem().write(frame + 4 * static_cast<address>(i), 4, words[i]));
    }
    r.write("PRIV1BBR1", 1u << 6, nonsecure_priv);
    constexpr address svc_at = handler_at + 0x10;
    r.put(code_at, {0xdf00, bkpt});
    r.put(ret_at, {bkpt});
    r.put(svc_at, {0xf380, 0x8809, 0x4770});
    REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
    REQUIRE(r.target->mem().write(vectors_at + 4 * 11, 4, svc_at | 1u));
    REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
    r.set("msp", stack_top);
    r.set("psp", stack_top - 0x200);
    r.set("control", 3);
    r.set("r0", frame);
    r.set("r12", 0x7777'7777);
    r.set("pc", code_at | 1u);
    auto const result = r.target->run_slice({.max_instructions = icount{8}});
    REQUIRE(result.stopped.has_value());
    return outcome{
        .reason = result.stopped->reason,
        .regs   = {r.get("r0"), r.get("r1"), r.get("r2"), r.get("r3"), r.get("r12")},
        .pc     = r.get("pc")
    };
  };

  auto const low = unstacked(page6 + page_bytes - 0x10, false);
  CHECK(low == unstacked(page6 + page_bytes - 0x10, true));
  CHECK(low.reason == popcorn::stop_reason::user);
  CHECK(low.regs == std::array<std::uint64_t, 5>{0, 0, 0, 0, 0x1212'1212});
  CHECK(low.pc == ret_at + 2);

  auto const high = unstacked(page6 - 0x10, false);
  CHECK(high == unstacked(page6 - 0x10, true));
  CHECK(high.reason == popcorn::stop_reason::fault);
  CHECK(
      high.regs
      == std::array<std::uint64_t, 5>{0x1000'0000, 0x1000'0001, 0x1000'0002, 0x1000'0003, 0});
}

TEST_CASE(
    "RM0456 Table 73: with TZEN = 0 a CPU block read of a PRIV1BBR1 page reads 0 when "
    "unprivileged after a privileged one read its data, and once the bit is set after an "
    "unprivileged one read its data")
{
  rig const         r{false};
  constexpr address page6 = flash_ns + 6 * page_bytes;
  REQUIRE(r.target->mem().write(page6 + 0x20, 4, 0x6666'6666));
  auto&      bus   = r.bus->services();
  auto const block = [&bus](bool privileged) {
    std::array<std::byte, 8> out{};
    REQUIRE(bus.read_block(
                   page6 + 0x1c, out,
                   bus_attrs{.by = initiator::cpu, .secure = false, .privileged = privileged})
                .has_value());
    std::uint32_t second = 0;
    std::memcpy(&second, out.data() + 4, 4);
    return second;
  };
  CHECK(block(false) == 0x6666'6666);
  r.write("PRIV1BBR1", 1u << 6, nonsecure_priv);
  CHECK(block(false) == 0);
  CHECK(block(true) == 0x6666'6666);
  CHECK(block(false) == 0);
  r.write("PRIV1BBR1", 0, nonsecure_priv);
  CHECK(block(false) == 0x6666'6666);
}

TEST_CASE(
    "popcorn applies a machine poke of FLASH_PRIV1BBR1 with TZEN = 0 to the next unprivileged CPU "
    "load and CPU block read of the page, set and cleared, as a bus write of it does")
{
  constexpr address page6 = flash_ns + 6 * page_bytes;
  auto const        seen  = [](bool poked) {
    rig const r{false};
    REQUIRE(r.target->mem().write(page6 + 0x20, 4, 0x6666'6666));
    auto&      bus   = r.bus->services();
    auto const block = [&bus] {
      std::array<std::byte, 8> out{};
      REQUIRE(bus.read_block(
                     page6 + 0x1c, out,
                     bus_attrs{.by = initiator::cpu, .secure = false, .privileged = false})
                  .has_value());
      std::uint32_t second = 0;
      std::memcpy(&second, out.data() + 4, 4);
      return std::uint64_t{second};
    };
    auto const set_rule = [&r, poked](std::uint32_t value) {
      if(not poked)
      {
        r.write("PRIV1BBR1", value, nonsecure_priv);
        return;
      }
      auto&      unit = r.target->peripheral("FLASH");
      auto const offset =
          static_cast<std::uint32_t>(address_of("FLASH", "PRIV1BBR1") - unit.description().base);
      unit.poke(offset, value);
      auto* const owner = r.target->model("FLASH");
      REQUIRE(owner != nullptr);
      owner->on_poked(offset);
    };
    std::vector<std::uint64_t> out;
    out.push_back(load_from(r, page6 + 0x20, false, true));
    out.push_back(block());
    set_rule(1u << 6);
    CHECK(r.peek("PRIV1BBR1") == 1u << 6);
    out.push_back(load_from(r, page6 + 0x20, false, true));
    out.push_back(block());
    set_rule(0);
    out.push_back(load_from(r, page6 + 0x20, false, true));
    out.push_back(block());
    return out;
  };
  auto const poked = seen(true);
  CHECK(poked == seen(false));
  CHECK(
      poked
      == std::vector<std::uint64_t>{0x6666'6666, 0x6666'6666, 0, 0, 0x6666'6666, 0x6666'6666});
}

TEST_CASE(
    "popcorn ends the run after a machine poke of FLASH_PRIV1BBR1 from a watch handler with "
    "TZEN = 0, so the running unprivileged loop faults its next fetch from the page, as a bus "
    "write of it does")
{
  constexpr address page6 = flash_ns + 6 * page_bytes;
  constexpr address flag  = 0x2000'2000;
  struct outcome
  {
    popcorn::stop_reason reason{};
    std::uint64_t        pc{};
    std::uint64_t        ipsr{};
    bool                 ibuserr{};
    std::uint32_t        stacked_pc{};
    std::uint64_t        r3{};

    auto operator==(outcome const&) const -> bool = default;
  };
  auto const run = [](bool poked) {
    rig const r{false, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
    r.put(handler_at, {bkpt});
    REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
    REQUIRE(r.target->mem().write(vectors_at + 4 * 3, 4, handler_at | 1u));
    REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
    r.set("msp", stack_top);
    r.put(page6, {0x3b01, 0x42a3, 0xd100, 0x6001, 0x2b00, 0xd1f9, bkpt});
    auto const watch =
        r.target->add_watch(flag, 4, core::watch_kind::write, [&r, poked](core::watch_hit const&) {
          if(not poked)
          {
            r.write("PRIV1BBR1", 1u << 6, nonsecure_priv);
            return core::watch_action::resume;
          }
          auto&      unit   = r.target->peripheral("FLASH");
          auto const offset = static_cast<std::uint32_t>(
              address_of("FLASH", "PRIV1BBR1") - unit.description().base);
          unit.poke(offset, 1u << 6);
          auto* const owner = r.target->model("FLASH");
          REQUIRE(owner != nullptr);
          owner->on_poked(offset);
          return core::watch_action::resume;
        });
    r.set("r0", flag);
    r.set("r1", 1);
    r.set("r3", 100);
    r.set("r4", 50);
    r.set("control", 1);
    r.set("pc", page6 | 1u);
    auto const result = r.target->run_slice(
        {.max_instructions = icount{2000}, .wall_budget = std::chrono::seconds{60}});
    REQUIRE(result.stopped.has_value());
    return outcome{
        .reason     = result.stopped->reason,
        .pc         = r.get("pc"),
        .ipsr       = r.get("xpsr") & 0x1ff,
        .ibuserr    = (r.word(cfsr) & cfsr_ibuserr) != 0,
        .stacked_pc = r.word(static_cast<address>(r.get("msp")) + 24),
        .r3         = r.get("r3")};
  };
  auto const poked = run(true);
  CHECK(poked == run(false));
  CHECK(poked.reason == popcorn::stop_reason::user);
  CHECK(poked.pc == handler_at + 2);
  CHECK(poked.ipsr == 3);
  CHECK(poked.ibuserr);
  CHECK(poked.stacked_pc == page6 + 8);
  CHECK(poked.r3 == 50);
}

auto store_from(rig const& r, address at, std::uint32_t value, bool unprivileged) -> void
{
  r.set("control", unprivileged ? 1 : 0);
  r.set("r0", at);
  r.set("r1", value);
  REQUIRE(r.run_code({str_r1_r0, bkpt}, icount{2}).reason == popcorn::stop_reason::user);
  r.set("control", 0);
}

auto dma_write(rig const& r, std::string_view reg, std::uint32_t value) -> void
{
  REQUIRE(r.bus->services().write(address_of("GPDMA1", reg), 4, value, nonsecure_priv).has_value());
}

TEST_CASE(
    "RM0456 17.4.15, 17.8.2 and 17.8.4: with TZEN = 0 unprivileged code neither sets "
    "GPDMA_PRIVCFGR nor reads or rewrites the C0DAR of a privileged channel, so a GPDMA copy "
    "into a PRIV1BBR1 page stays refused, and MISR hides the privileged channel")
{
  rig const r{false};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GPDMA1EN"}
  });
  constexpr address                page6  = flash_ns + 6 * page_bytes;
  constexpr address                target = page6 + 0x40;
  constexpr address                source = 0x2000'1000;
  constexpr address                own    = 0x2000'1100;
  std::vector<std::uint32_t> const data{0x1111'1111, 0x2222'2222, 0x3333'3333, 0x4444'4444};
  for(auto const [index, value] : std::views::enumerate(data))
  {
    REQUIRE(r.target->mem().write(source + 4 * static_cast<address>(index), 4, value));
  }
  auto const enable = bit("GPDMA1", "GPDMA_C0CR", "EN");
  auto const arm    = [&r](address from, address to) {
    dma_write(
        r, "GPDMA_C0TR1",
        2u * bit("GPDMA1", "GPDMA_C0TR1", "SDW_LOG2")
            | 2u * bit("GPDMA1", "GPDMA_C0TR1", "DDW_LOG2")
            | bit("GPDMA1", "GPDMA_C0TR1", "SINC")
            | bit("GPDMA1", "GPDMA_C0TR1", "DINC"));
    dma_write(r, "GPDMA_C0TR2", bit("GPDMA1", "GPDMA_C0TR2", "SWREQ"));
    dma_write(r, "GPDMA_C0BR1", 16);
    dma_write(r, "GPDMA_C0SAR", static_cast<std::uint32_t>(from));
    dma_write(r, "GPDMA_C0DAR", static_cast<std::uint32_t>(to));
  };
  r.write("PRIV1BBR1", 1u << 6, nonsecure_priv);
  r.unlock(false);
  r.write("NSCR", pg, nonsecure_priv);
  SUBCASE("an unprivileged PRIVCFGR store")
  {
    store_from(r, address_of("GPDMA1", "GPDMA_PRIVCFGR"), 1, true);
    CHECK(r.peek("GPDMA1", "GPDMA_PRIVCFGR") == 0);
    arm(source, target);
    dma_write(r, "GPDMA_C0CR", enable);
    r.settle();
    CHECK((r.peek("NSSR") & wrperr) != 0);
    CHECK(r.word(target) == 0xffff'ffff);
  }
  SUBCASE("an unprivileged C0DAR store to a privileged channel")
  {
    dma_write(r, "GPDMA_PRIVCFGR", 1);
    arm(source, own);
    store_from(r, address_of("GPDMA1", "GPDMA_C0DAR"), static_cast<std::uint32_t>(target), true);
    CHECK(load_from(r, address_of("GPDMA1", "GPDMA_C0DAR"), false, true) == 0);
    CHECK(r.peek("GPDMA1", "GPDMA_C0DAR") == own);
    dma_write(r, "GPDMA_C0CR", enable | bit("GPDMA1", "GPDMA_C0CR", "TCIE"));
    r.settle();
    CHECK((r.peek("NSSR") & wrperr) == 0);
    CHECK(r.word(target) == 0xffff'ffff);
    CHECK(
        std::vector<std::uint32_t>{r.word(own), r.word(own + 4), r.word(own + 8), r.word(own + 12)}
        == data);
    CHECK(load_from(r, address_of("GPDMA1", "GPDMA_MISR"), false, true) == 0);
    CHECK(load_from(r, address_of("GPDMA1", "GPDMA_MISR"), false, false) == 1);
  }
}

TEST_CASE(
    "an SECHDPCR store that hides the running Secure loop's flash page faults its next fetch in "
    "an SAU-split page, RM0456 7.5.3 and B3.11 RJQMQ")
{
  rig const         r{true, hidden_pages, popcorn::arch::fault_policy::enter_handler};
  constexpr address page1 = flash_ns + page_bytes;
  r.put(handler_at, {bkpt});
  REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 3, 4, handler_at | 1u));
  REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
  r.set("msp", stack_top);
  r.put(page1, {0x3b01, 0x42a3, 0xd100, 0x6001, 0x2b00, 0xd1f9, bkpt});
  r.sau_region(0, page1 + 0x200, page1 + 0x3e0);
  REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_enable));
  r.set("r0", address_of("FLASH", "SECHDPCR"));
  r.set("r1", 1);
  r.set("r3", 100);
  r.set("r4", 50);
  r.set("pc", page1 | 1u);
  auto const result = r.target->run_slice(
      {.max_instructions = icount{2000}, .wall_budget = std::chrono::seconds{60}});
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == popcorn::stop_reason::user);
  CHECK(r.get("pc") == handler_at + 2);
  CHECK((r.get("xpsr") & 0x1ff) == 3);
  CHECK((r.word(hfsr) & hfsr_forced) != 0);
  CHECK((r.word(cfsr) & cfsr_ibuserr) != 0);
  CHECK(r.word(static_cast<address>(r.get("msp")) + 24) == page1 + 8);
  CHECK(r.get("r3") == 50);
}
}

TEST_CASE(
    "a Non-secure sequence error while a Secure page erase is BSY leaves the erase running, "
    "RM0456 7.3.9 per set, the bus stall of RM0456 7.3.5 not modelled")
{
  rig const r{true, four_secure_pages};
  REQUIRE(r.target->mem().write(flash_ns + 2 * page_bytes, 4, 0));
  r.unlock(true);
  r.unlock(false);
  r.write("SECCR", per | pnb(2) | strt | eopie, secure_priv);
  REQUIRE((r.peek("SECSR") & bsy) != 0);
  r.write("NSCR", pg | per, nonsecure_priv);
  CHECK((r.peek("NSSR") & pgserr) != 0);
  CHECK((r.peek("SECSR") & bsy) != 0);
  CHECK((r.peek("SECCR") & strt) != 0);
  r.settle();
  CHECK(r.word(flash_ns + 2 * page_bytes) == 0xffff'ffff);
  CHECK((r.peek("SECSR") & eop) != 0);
  CHECK((r.peek("SECSR") & bsy) == 0);
  CHECK(r.pending(flash_s_irq));
}

TEST_CASE("a TrustZone machine whose FLASH has no option bytes is refused at construction")
{
  stm32::register_builtin_models();
  auto options      = popcorn::testing::stm32_options();
  options.trustzone = true;
  try
  {
    core::machine const target{u575(), popcorn::arch::armv8m::factory(), options};
    FAIL("built a TrustZone FLASH without option bytes");
  }
  catch(popcorn::config_error const& refused)
  {
    CHECK(refused.key() == "option_bytes");
  }
  options.trustzone = false;
  CHECK_NOTHROW(core::machine{u575(), popcorn::arch::armv8m::factory(), options});
}

TEST_CASE("a PRIVBB write drops the cached data verdict of its page, RM0456 7.5.6 and Table 76")
{
  rig const r{true, four_secure_pages};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  constexpr address page6 = flash_ns + 6 * page_bytes;
  REQUIRE(r.target->mem().write(page6 + 0x20, 4, 0x6666'6666));
  nonsecure_code(r);
  r.set("control", 1);
  r.put(code_at, {ldr_r2_r0, bkpt});
  auto const load = [&r] {
    r.set("r0", page6 + 0x20);
    r.set("r2", 0xdead'beef);
    r.set("pc", code_at | 1u);
    auto const result = r.target->run_slice({.max_instructions = icount{2}});
    REQUIRE(result.stopped.has_value());
    REQUIRE(result.stopped->reason == popcorn::stop_reason::user);
    return r.get("r2");
  };
  CHECK(load() == 0x6666'6666);
  r.write("PRIV1BBR1", 1u << 6, secure_priv);
  CHECK(load() == 0);
  r.write("PRIV1BBR1", 0, secure_priv);
  CHECK(load() == 0x6666'6666);
}

TEST_CASE("RM0456 7.6.1: under TrustZone a WRP area set by OPTSTRT refuses a Non-secure program")
{
  rig const         r{true, four_secure_pages};
  constexpr address page9  = flash_ns + 9 * page_bytes;
  constexpr address page10 = flash_ns + 10 * page_bytes;
  r.unlock(false);
  r.write("OPTKEYR", 0x0819'2a3bu, nonsecure_priv);
  r.write("OPTKEYR", 0x4c5d'6e7fu, nonsecure_priv);
  r.write("WRP1AR", 0x8009'0009u, nonsecure_priv);
  r.write("NSCR", optstrt, nonsecure_priv);
  r.target->reset(popcorn::reset_kind::option_load);
  r.unlock(false);
  r.write("NSCR", pg, nonsecure_priv);
  r.store(page10, {1, 2, 3, 4}, nonsecure_priv);
  r.settle();
  CHECK((r.peek("NSSR") & wrperr) == 0);
  CHECK(r.word(page10) == 1);
  r.store(page9, {1, 2, 3, 4}, nonsecure_priv);
  CHECK((r.peek("NSSR") & wrperr) != 0);
  CHECK(r.word(page9) == 0xffff'ffff);
}

TEST_CASE(
    "the TrustZone FLASH state after a Secure program saves the bytes captured before the "
    "template")
{
  constexpr auto expected = std::to_array<unsigned char>(
      {0x54, 0x03, 0x00, 0x00, 0x03, 0x66, 0x6c, 0x61, 0x73, 0x68, 0x00, 0x02, 0x03, 0x00, 0x00,
       0x08, 0x66, 0x69, 0x72, 0x73, 0x74, 0x5f, 0x6b, 0x65, 0x79, 0x00, 0x00, 0x08, 0x6c, 0x6f,
       0x63, 0x6b, 0x65, 0x64, 0x5f, 0x75, 0x70, 0x00, 0x00, 0x08, 0x6f, 0x70, 0x74, 0x69, 0x6f,
       0x6e, 0x5f, 0x66, 0x69, 0x72, 0x73, 0x74, 0x5f, 0x6b, 0x65, 0x79, 0x00, 0x00, 0x08, 0x6f,
       0x70, 0x74, 0x69, 0x6f, 0x6e, 0x5f, 0x6c, 0x6f, 0x63, 0x6b, 0x65, 0x64, 0x5f, 0x75, 0x70,
       0x00, 0x00, 0x04, 0x62, 0x75, 0x66, 0x66, 0x65, 0x72, 0x00, 0x7b, 0x01, 0x00, 0x00, 0x12,
       0x30, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x00, 0x06, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x12, 0x33, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x34,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x35, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x37, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x38, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x31, 0x31, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31,
       0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x33, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x35, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x31, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31,
       0x37, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x38, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x31, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x32, 0x31, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32,
       0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x33, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x35, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x32, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32,
       0x37, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x38, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x12, 0x33, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x12, 0x33, 0x31, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12,
       0x66, 0x69, 0x6c, 0x6c, 0x65, 0x64, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x08, 0x62, 0x75, 0x72, 0x73, 0x74, 0x00, 0x00, 0x12, 0x62, 0x75, 0x66, 0x66, 0x65, 0x72,
       0x5f, 0x61, 0x64, 0x64, 0x72, 0x00, 0x10, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x10,
       0x72, 0x75, 0x6e, 0x6e, 0x69, 0x6e, 0x67, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x74, 0x61,
       0x72, 0x67, 0x65, 0x74, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x12, 0x6c,
       0x65, 0x6e, 0x67, 0x74, 0x68, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12,
       0x67, 0x65, 0x6e, 0x65, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x02, 0x00, 0x00, 0x00,
       0x00, 0x00, 0x00, 0x00, 0x04, 0x68, 0x65, 0x6c, 0x64, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00,
       0x12, 0x64, 0x75, 0x65, 0x5f, 0x70, 0x73, 0x00, 0x80, 0x89, 0x08, 0x07, 0x00, 0x00, 0x00,
       0x00, 0x04, 0x74, 0x6f, 0x72, 0x6e, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x04, 0x77, 0x72,
       0x70, 0x00, 0x31, 0x00, 0x00, 0x00, 0x12, 0x30, 0x00, 0xff, 0xff, 0x80, 0xff, 0x00, 0x00,
       0x00, 0x00, 0x12, 0x31, 0x00, 0xff, 0xff, 0x80, 0xff, 0x00, 0x00, 0x00, 0x00, 0x12, 0x32,
       0x00, 0xff, 0xff, 0x80, 0xff, 0x00, 0x00, 0x00, 0x00, 0x12, 0x33, 0x00, 0xff, 0xff, 0x80,
       0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x77, 0x72, 0x70, 0x5f, 0x61, 0x63, 0x74, 0x69,
       0x76, 0x65, 0x00, 0x31, 0x00, 0x00, 0x00, 0x12, 0x30, 0x00, 0xff, 0xff, 0x80, 0xff, 0x00,
       0x00, 0x00, 0x00, 0x12, 0x31, 0x00, 0xff, 0xff, 0x80, 0xff, 0x00, 0x00, 0x00, 0x00, 0x12,
       0x32, 0x00, 0xff, 0xff, 0x80, 0xff, 0x00, 0x00, 0x00, 0x00, 0x12, 0x33, 0x00, 0xff, 0xff,
       0x80, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x6f, 0x74, 0x70, 0x5f, 0x70, 0x72, 0x6f,
       0x67, 0x72, 0x61, 0x6d, 0x6d, 0x65, 0x64, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x04, 0x6f,
       0x74, 0x70, 0x5f, 0x62, 0x61, 0x64, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x12, 0x6f, 0x74,
       0x70, 0x5f, 0x6c, 0x6f, 0x63, 0x6b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
       0x00, 0x03, 0x73, 0x65, 0x63, 0x75, 0x72, 0x65, 0x00, 0x3e, 0x00, 0x00, 0x00, 0x08, 0x66,
       0x69, 0x72, 0x73, 0x74, 0x5f, 0x6b, 0x65, 0x79, 0x00, 0x00, 0x08, 0x6c, 0x6f, 0x63, 0x6b,
       0x65, 0x64, 0x5f, 0x75, 0x70, 0x00, 0x00, 0x08, 0x62, 0x75, 0x66, 0x66, 0x65, 0x72, 0x5f,
       0x73, 0x65, 0x63, 0x75, 0x72, 0x65, 0x00, 0x01, 0x08, 0x72, 0x75, 0x6e, 0x6e, 0x69, 0x6e,
       0x67, 0x5f, 0x73, 0x65, 0x63, 0x75, 0x72, 0x65, 0x00, 0x01, 0x00, 0x00});
  rig const r{true, four_secure_pages};
  r.unlock(true);
  r.unlock(false);
  r.write("SECCR", pg | eopie, secure_priv);
  r.store(flash_s, {1, 2, 3, 4}, secure_priv);
  r.settle();
  r.write("SECCR", pg, secure_priv);
  r.store(flash_s + 16, {5, 6}, secure_priv);
  std::vector<std::byte> bytes;
  r.target->model("FLASH")->save(bytes);
  CHECK(std::ranges::equal(bytes, expected, {}, [](std::byte b) {
    return std::to_integer<unsigned char>(b);
  }));
}

namespace
{
constexpr address otp_nonsecure = 0x0bfa'0000;
constexpr address otp_alias     = 0x0ffa'0000;
}

TEST_CASE(
    "RM0456 Table 71: with TrustZone a Secure store to the OTP in either alias sets the Secure "
    "WRPERR, raises FLASHIE, leaves the Non-secure flags clear and the OTP bytes as they were")
{
  for(address const at : {otp_nonsecure, otp_alias, otp_nonsecure + 0x10, otp_alias + 0x1f0})
  {
    CAPTURE(at);
    rig const r{true};
    r.unlock(true);
    r.write("SECCR", pg, secure_priv);
    r.store(at, {1, 2, 3, 4}, secure_priv);
    r.settle();
    CHECK((r.peek("SECSR") & wrperr) != 0);
    CHECK((r.peek("NSSR") & (wrperr | pgserr)) == 0);
    CHECK(r.tzic("FLASHF"));
    CHECK((r.peek("SECSR") & bsy) == 0);
    for(address const alias : {otp_nonsecure, otp_alias})
    {
      CHECK(r.word(alias + (at & 0x1ff)) == 0xffff'ffffu);
    }
  }
}

TEST_CASE(
    "RM0456 Table 71 and 7.3.7: with TrustZone a Non-secure store to the OTP programs it with no "
    "FLASHIE, the Secure alias reads the same bytes, a second program sets PROGERR")
{
  rig const r{true};
  r.unlock(false);
  r.write("NSCR", pg, nonsecure_priv);
  r.store(otp_nonsecure, {1, 2, 3, 4}, nonsecure_priv);
  r.settle();
  CHECK((r.peek("NSSR") & (wrperr | pgserr | 0x8u)) == 0);
  CHECK_FALSE(r.tzic("FLASHF"));
  for(address const alias : {otp_nonsecure, otp_alias})
  {
    CHECK(r.word(alias) == 1);
    CHECK(r.word(alias + 12) == 4);
  }
  r.store(otp_nonsecure, {5, 6, 7, 8}, nonsecure_priv);
  r.settle();
  CHECK((r.peek("NSSR") & 0x8u) != 0);
  CHECK(r.word(otp_alias) == 1);
}

TEST_CASE(
    "model-level pin of the attribute rule: a Non-secure store through the Secure OTP alias "
    "programs the Non-secure bytes, silicon refuses it at the IDAU before the FLASH, the Secure "
    "store case above is the Table 71 rule")
{
  rig const r{true};
  r.unlock(false);
  r.write("NSCR", pg, nonsecure_priv);
  r.store(otp_alias + 0x20, {9, 8, 7, 6}, nonsecure_priv);
  r.settle();
  CHECK((r.peek("NSSR") & (wrperr | pgserr | 0x8u)) == 0);
  CHECK(r.word(otp_nonsecure + 0x20) == 9);
  CHECK(r.word(otp_alias + 0x2c) == 6);
}

TEST_CASE(
    "inferred: a store to the OTP regions past byte 0x1FF sets the Non-secure WRPERR and writes "
    "nothing, with TrustZone and without")
{
  for(bool const trustzone : {true, false})
  {
    for(address const at : {otp_nonsecure + 0x200, otp_nonsecure + 0x3fc, otp_alias + 0x200})
    {
      CAPTURE(trustzone);
      CAPTURE(at);
      rig const r{trustzone};
      r.unlock(false);
      r.write("NSCR", pg, nonsecure_priv);
      r.store(at, {1}, nonsecure_priv);
      r.settle();
      CHECK((r.peek("NSSR") & wrperr) != 0);
      CHECK((r.peek("NSSR") & bsy) == 0);
      CHECK(r.word(otp_nonsecure + (at & 0x3ff)) == 0xffff'ffffu);
      CHECK_FALSE(r.tzic("FLASHF"));
    }
  }
}
