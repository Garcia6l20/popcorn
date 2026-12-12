#include "../../../native/src/core/machine_impl.hpp"
#include "../support/inert_model.hpp"
#include "gtzc.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/arch/armv8m/armv8m.hpp>
#include <popcorn/core/errors.hpp>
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
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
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
using popcorn::testing::h573;
using popcorn::testing::u575;

constexpr bus_attrs secure_priv{.by = initiator::cpu, .secure = true, .privileged = true};
constexpr bus_attrs secure_unpriv{.by = initiator::cpu, .secure = true, .privileged = false};
constexpr bus_attrs nonsecure_priv{.by = initiator::cpu, .secure = false, .privileged = true};
constexpr bus_attrs nonsecure_unpriv{.by = initiator::cpu, .secure = false, .privileged = false};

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

  [[nodiscard]] auto peers() const -> periph::peer_directory&
  {
    return ctx_.peers;
  }

private:
  periph::model_context& ctx_;
};

auto unit(std::string_view name, popcorn::part_description const& part = u575())
    -> popcorn::peripheral_desc const&
{
  auto const found = std::ranges::find(part.peripherals, name, &popcorn::peripheral_desc::name);
  REQUIRE(found != part.peripherals.end());
  return *found;
}

auto address_of(
    std::string_view                 peripheral,
    std::string_view                 reg,
    popcorn::part_description const& part = u575()) -> address
{
  auto const& p     = unit(peripheral, part);
  auto const* found = popcorn::find_register(p, reg);
  REQUIRE(found != nullptr);
  return p.base + found->offset;
}

auto bit(
    std::string_view                 peripheral,
    std::string_view                 reg,
    std::string_view                 field,
    popcorn::part_description const& part = u575()) -> std::uint32_t
{
  auto const* found = popcorn::find_register(unit(peripheral, part), reg);
  REQUIRE(found != nullptr);
  auto const bits = std::ranges::find(found->fields, field, &popcorn::field_desc::name);
  REQUIRE(bits != found->fields.end());
  return std::uint32_t{1} << bits->lsb;
}

struct on_u575
{
  static auto part() -> popcorn::part_description const&
  {
    return u575();
  }

  static constexpr stm32::gtzc_variant         variant            = stm32::u5_gtzc;
  static constexpr std::string_view            host               = "LPGPIO1";
  static constexpr std::string_view            lock_register      = "CFGLOCKR1";
  static constexpr std::uint32_t               mpcbb1_superblocks = 12;
  static constexpr std::uint32_t               lock_mask          = 0xfff;
  static constexpr std::size_t                 securable_units    = 69;
  static constexpr popcorn::testing::clock_bit gtzc1_mpcbb1{"AHB1ENR", "GTZC1EN"};
  static constexpr popcorn::testing::clock_bit gtzc1_tzic{"AHB1ENR", "GTZC1EN"};
  static constexpr popcorn::testing::clock_bit gtzc1_tzsc{"AHB1ENR", "GTZC1EN"};
  static constexpr popcorn::testing::clock_bit tim2{"APB1ENR1", "TIM2EN"};
};

struct on_h573
{
  static auto part() -> popcorn::part_description const&
  {
    return h573();
  }

  static constexpr stm32::gtzc_variant         variant            = stm32::h5_gtzc;
  static constexpr std::string_view            host               = "OTFDEC1";
  static constexpr std::string_view            lock_register      = "CFGLOCK1";
  static constexpr std::uint32_t               mpcbb1_superblocks = 16;
  static constexpr std::uint32_t               lock_mask          = 0xffff;
  static constexpr std::size_t                 securable_units    = 80;
  static constexpr popcorn::testing::clock_bit gtzc1_mpcbb1{"AHB1ENR", "TZSC1EN"};
  static constexpr popcorn::testing::clock_bit gtzc1_tzic{"AHB1ENR", "TZSC1EN"};
  static constexpr popcorn::testing::clock_bit gtzc1_tzsc{"AHB1ENR", "TZSC1EN"};
  static constexpr popcorn::testing::clock_bit tim2{"APB1LENR", "TIM2EN"};
};

struct rig
{
  std::unique_ptr<core::machine>   target;
  probe*                           bus{};
  popcorn::part_description const* part = &u575();

  rig(popcorn::part_description const&                     on,
      bool                                                 trustzone,
      std::string_view                                     host,
      std::pair<std::string, periph::model_factory> const& extra = {},
      popcorn::arch::fault_policy faults = popcorn::arch::fault_policy::stop,
      bool                        resets = true)
      : part{&on}
  {
    stm32::register_builtin_models();
    auto options   = popcorn::testing::stm32_options();
    options.faults = faults;
    options.raz_wi = stm32::raz_wi_map(on);
    if(trustzone)
    {
      REQUIRE(stm32::configure_option_bytes(on, {.tzen = true}, options).has_value());
    }
    options.models.insert_or_assign(
        std::string{host}, [this](periph::model_context& ctx, popcorn::peripheral_desc const&) {
          auto made = std::make_shared<probe>(ctx);
          bus       = made.get();
          return made;
        });
    if(extra.second)
    {
      options.models.insert_or_assign(extra.first, extra.second);
    }
    target = std::make_unique<core::machine>(on, popcorn::arch::armv8m::factory(), options);
    if(resets)
    {
      target->reset();
    }
  }

  template <typename Part>
  rig(Part,
      bool                        trustzone,
      stm32::option_bytes         wanted       = {.tzen = true},
      popcorn::arch::fault_policy faults       = popcorn::arch::fault_policy::stop,
      bool                        debug_blocks = true,
      bool                        strict       = false)
      : rig(Part::part(), Part::host, trustzone, wanted, faults, debug_blocks, strict)
  {}

  explicit rig(
      bool                        trustzone,
      stm32::option_bytes         wanted       = {.tzen = true},
      popcorn::arch::fault_policy faults       = popcorn::arch::fault_policy::stop,
      bool                        debug_blocks = true,
      bool                        strict       = false)
      : rig(u575(), "LPGPIO1", trustzone, wanted, faults, debug_blocks, strict)
  {}

  rig(popcorn::part_description const& on,
      std::string_view                 host,
      bool                             trustzone,
      stm32::option_bytes              wanted,
      popcorn::arch::fault_policy      faults,
      bool                             debug_blocks,
      bool                             strict)
      : part{&on}
  {
    stm32::register_builtin_models();
    auto options               = popcorn::testing::stm32_options();
    options.faults             = faults;
    options.strict_peripherals = strict;
    if(debug_blocks)
    {
      options.raz_wi = stm32::raz_wi_map(on);
    }
    if(trustzone)
    {
      wanted.tzen = true;
      REQUIRE(stm32::configure_option_bytes(on, wanted, options).has_value());
    }
    options.models.emplace(
        std::string{host}, [this](periph::model_context& ctx, popcorn::peripheral_desc const&) {
          auto made = std::make_shared<probe>(ctx);
          bus       = made.get();
          return made;
        });
    target = std::make_unique<core::machine>(on, popcorn::arch::armv8m::factory(), options);
    target->reset();
  }

  [[nodiscard]] auto
      bit(std::string_view peripheral, std::string_view reg, std::string_view field) const
      -> std::uint32_t
  {
    return ::bit(peripheral, reg, field, *part);
  }

  [[nodiscard]] auto address_of(std::string_view peripheral, std::string_view reg) const -> address
  {
    return ::address_of(peripheral, reg, *part);
  }

  auto
      write(std::string_view peripheral, std::string_view reg, std::uint32_t value, bus_attrs attrs)
          const -> void
  {
    REQUIRE(
        bus->services().write(::address_of(peripheral, reg, *part), 4, value, attrs).has_value());
  }

  [[nodiscard]] auto read(std::string_view peripheral, std::string_view reg, bus_attrs attrs) const
      -> std::uint32_t
  {
    auto const value = bus->services().read(::address_of(peripheral, reg, *part), 4, attrs);
    REQUIRE(value.has_value());
    return *value;
  }

  [[nodiscard]] auto peek(std::string_view peripheral, std::string_view reg) const -> std::uint32_t
  {
    auto const* found = popcorn::find_register(unit(peripheral, *part), reg);
    REQUIRE(found != nullptr);
    return target->peripheral(peripheral).peek(found->offset & ~3u);
  }

  [[nodiscard]] auto irq_pending(std::uint32_t irq) const -> bool
  {
    auto const word = target->mem().read(0xe000'e200u + 4 * (irq / 32), 4);
    REQUIRE(word.has_value());
    return (*word >> (irq % 32) & 1u) != 0;
  }
};

constexpr std::uint32_t gtzc_irq = 8;

TEST_CASE("gtzc_fields maps every TZSC SECCFGRx and TZIC IERx field of the U575")
{
  auto const            fields = stm32::gtzc_fields(u575(), stm32::u5_gtzc);
  std::set<std::string> unknown;
  std::set<std::string> memory;
  for(auto const& f : fields)
  {
    auto const name = f.owner + "." + f.field;
    if(f.target == stm32::gtzc_target::unknown)
    {
      unknown.insert(name);
    }
    if(f.target == stm32::gtzc_target::memory)
    {
      memory.insert(name);
    }
  }
  CHECK(
      unknown
      == std::set<std::string>{
          "GTZC1_TZIC.AESIE", "GTZC1_TZIC.SAESIE", "GTZC1_TZSC.AESSEC", "GTZC1_TZSC.SAESSEC"});
  CHECK(
      memory
      == std::set<std::string>{
          "GTZC1_TZIC.BKPSRAMIE", "GTZC1_TZIC.FLASHIE", "GTZC1_TZIC.FSMC_MEMIE",
          "GTZC1_TZIC.OCTOSPI1_MEMIE", "GTZC1_TZIC.OCTOSPI2_MEMIE", "GTZC1_TZIC.SRAM1IE",
          "GTZC1_TZIC.SRAM2IE", "GTZC1_TZIC.SRAM3IE", "GTZC2_TZIC.SRAM4IE"});
  auto const all_named = [&](std::string_view owner, std::string_view field) {
    auto const found = std::ranges::find_if(
        fields, [&](stm32::gtzc_field const& f) { return f.owner == owner and f.field == field; });
    REQUIRE(found != fields.end());
    std::vector<std::string> names;
    for(auto const unit : found->units)
    {
      names.push_back(u575().peripherals[unit].name);
    }
    return names;
  };
  auto const named = [&](std::string_view owner, std::string_view field) {
    auto const names = all_named(owner, field);
    REQUIRE(names.size() == 1);
    return names.front();
  };
  using names = std::vector<std::string>;
  CHECK(all_named("GTZC1_TZSC", "DCMISEC") == names{"DCMI", "PSSI"});
  CHECK(all_named("GTZC1_TZIC", "DCMIIE") == names{"DCMI", "PSSI"});
  CHECK(all_named("GTZC1_TZSC", "ADC1SEC") == names{"ADC1", "ADC12"});
  CHECK(all_named("GTZC1_TZIC", "ADC1IE") == names{"ADC1", "ADC12"});
  CHECK(all_named("GTZC1_TZSC", "FDCAN1SEC") == names{"FDCAN1", "FDCAN1_RAM"});
  CHECK(all_named("GTZC1_TZSC", "SDMMC1SEC") == names{"SDMMC1", "DLYBSD1"});
  CHECK(all_named("GTZC1_TZSC", "SDMMC2SEC") == names{"SDMMC2", "DLYBSD2"});
  CHECK(all_named("GTZC1_TZSC", "OCTOSPI1_REGSEC") == names{"OCTOSPI1", "DLYBOS1"});
  CHECK(all_named("GTZC1_TZIC", "OCTOSPI2IE") == names{"OCTOSPI2", "DLYBOS2"});
  CHECK(named("GTZC1_TZSC", "ICACHE_REGSEC") == "ICache");
  CHECK(named("GTZC1_TZSC", "OTGFSSEC") == "OTG_FS");
  CHECK(named("GTZC1_TZSC", "FSMC_REGSEC") == "FMC");
  CHECK(named("GTZC1_TZIC", "USART4IE") == "UART4");
  CHECK(named("GTZC1_TZIC", "FLASH_REGIE") == "FLASH");
  CHECK(named("GTZC1_TZIC", "TZSC1IE") == "GTZC1_TZSC");
  CHECK(named("GTZC1_TZIC", "MPCBB3_REGIE") == "GTZC1_MPCBB3");
  CHECK(named("GTZC2_TZIC", "MPCBB4_REGIE") == "GTZC2_MPCBB4");
  CHECK(named("GTZC2_TZSC", "LPUART1SEC") == "LPUART1");
  for(auto const& sec : fields)
  {
    if(sec.target != stm32::gtzc_target::peripheral or not sec.owner.ends_with("_TZSC"))
    {
      continue;
    }
    auto const tzic = sec.owner.substr(0, sec.owner.size() - 4) + "TZIC";
    CAPTURE(sec.field);
    CHECK(std::ranges::any_of(fields, [&](stm32::gtzc_field const& ie) {
      return ie.owner == tzic and ie.units == sec.units;
    }));
  }
}

TEST_CASE_TEMPLATE(
    "RM0456 5.4.2: a Non-secure access to a Secure TIM2 is RAZ/WI with a TZIC event and IRQ 8",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzic, P::gtzc1_tzsc, P::tim2});
  r.write("TIM2", "CR1", 0x80, nonsecure_priv);
  CHECK(r.peek("TIM2", "CR1") == 0x80);
  r.write("GTZC1_TZSC", "SECCFGR1", r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"), secure_priv);
  CHECK(r.peek("GTZC1_TZSC", "SECCFGR1") == r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"));
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);

  r.write("TIM2", "CR1", 0x1, nonsecure_priv);
  CHECK(r.peek("TIM2", "CR1") == 0x80);
  CHECK(r.read("TIM2", "CR1", nonsecure_priv) == 0);
  auto const flag = r.bit("GTZC1_TZIC", "SR1", "TIM2F");
  CHECK(r.peek("GTZC1_TZIC", "SR1") == flag);
  CHECK_FALSE(r.irq_pending(gtzc_irq));

  r.write("GTZC1_TZIC", "IER1", r.bit("GTZC1_TZIC", "IER1", "TIM2IE"), secure_priv);
  CHECK(r.irq_pending(gtzc_irq));
  CHECK(r.read("GTZC1_TZIC", "SR1", secure_priv) == flag);
  r.write("GTZC1_TZIC", "FCR1", flag, secure_priv);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);

  r.write("TIM2", "CR1", 0x81, secure_priv);
  CHECK(r.peek("TIM2", "CR1") == 0x81);
  CHECK(r.read("TIM2", "CR1", secure_priv) == 0x81);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
}

TEST_CASE_TEMPLATE(
    "RM0456 3.5.5 Table 11, RM0481 3.6.5 Table 13: a Non-secure DMA access to a Secure TIM2 is "
    "RAZ/WI with an event",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzsc, P::tim2});
  r.write("GTZC1_TZSC", "SECCFGR1", r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"), secure_priv);
  r.write("TIM2", "CR1", 0x1, bus_attrs{.by = initiator::dma, .secure = false});
  CHECK(r.peek("TIM2", "CR1") == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == r.bit("GTZC1_TZIC", "SR1", "TIM2F"));
  r.write("TIM2", "CR1", 0x1, bus_attrs{.by = initiator::dma, .secure = true});
  CHECK(r.peek("TIM2", "CR1") == 0x1);
}

auto firewall_of(periph::peer_directory const& peers) -> stm32::peripheral_security*
{
  for(auto* const peer : peers.all())
  {
    if(auto* const found = dynamic_cast<stm32::peripheral_security*>(peer))
    {
      return found;
    }
  }
  return nullptr;
}

TEST_CASE_TEMPLATE(
    "RM0456 5.6.2 and 5.6.5: the TZSC privilege of TIM2 reads from its PRIVCFGR1 bit, apart from "
    "its SECCFGR1 bit",
    P,
    on_u575,
    on_h573)
{
  rig const  r{P{}, true};
  auto const tim2 = stm32::unit_named(P::part(), "TIM2");
  REQUIRE(tim2.has_value());
  auto&       peers    = r.bus->peers();
  auto* const firewall = firewall_of(peers);
  REQUIRE(firewall != nullptr);
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzsc, P::tim2});
  auto const sec  = r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC");
  auto const priv = r.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM2PRIV");

  CHECK(firewall->peripheral_privileged(*tim2) == std::optional{false});
  CHECK_FALSE(stm32::unit_privileged(peers, P::part(), *tim2));

  r.write("GTZC1_TZSC", "PRIVCFGR1", priv, secure_priv);
  CHECK(firewall->peripheral_privileged(*tim2) == std::optional{true});
  CHECK(stm32::unit_privileged(peers, P::part(), *tim2));
  CHECK_FALSE(stm32::unit_secure(peers, P::part(), *tim2));

  r.write("GTZC1_TZSC", "PRIVCFGR1", 0, secure_priv);
  CHECK(firewall->peripheral_privileged(*tim2) == std::optional{false});
  CHECK_FALSE(stm32::unit_privileged(peers, P::part(), *tim2));

  r.write("GTZC1_TZSC", "SECCFGR1", sec, secure_priv);
  CHECK(stm32::unit_secure(peers, P::part(), *tim2));
  CHECK_FALSE(stm32::unit_privileged(peers, P::part(), *tim2));

  r.write("GTZC1_TZSC", "PRIVCFGR1", priv, secure_priv);
  CHECK(stm32::unit_secure(peers, P::part(), *tim2));
  CHECK(stm32::unit_privileged(peers, P::part(), *tim2));
}

TEST_CASE_TEMPLATE(
    "RM0456 3.5: a peripheral no TZSC field names has no privilege answer and is unprivileged",
    P,
    on_u575,
    on_h573)
{
  rig const   r{P{}, true};
  auto&       peers    = r.bus->peers();
  auto* const firewall = firewall_of(peers);
  REQUIRE(firewall != nullptr);
  for(auto const name : {"GTZC1_TZSC", "GTZC1_TZIC", "SCB"})
  {
    CAPTURE(name);
    auto const index = stm32::unit_named(P::part(), name);
    if(not index)
    {
      continue;
    }
    CHECK_FALSE(firewall->peripheral_privileged(*index).has_value());
    CHECK_FALSE(firewall->peripheral_secure(*index).has_value());
    CHECK_FALSE(stm32::unit_privileged(peers, P::part(), *index));
  }
  CHECK_FALSE(firewall->peripheral_privileged(P::part().peripherals.size()).has_value());
}

TEST_CASE_TEMPLATE(
    "RM0456 5.6.2 and 5.6.5: every securable peripheral of the TZSC answers its privilege from a "
    "PRIV bit paired with its SEC bit",
    P,
    on_u575,
    on_h573)
{
  rig const   r{P{}, true};
  auto&       peers    = r.bus->peers();
  auto* const firewall = firewall_of(peers);
  REQUIRE(firewall != nullptr);
  std::size_t named = 0;
  for(auto const& field : stm32::gtzc_fields(P::part(), P::variant))
  {
    if(field.target != stm32::gtzc_target::peripheral or not field.owner.ends_with("_TZSC"))
    {
      continue;
    }
    CAPTURE(field.owner);
    CAPTURE(field.field);
    REQUIRE(field.field.ends_with("SEC"));
    REQUIRE(field.reg.starts_with("SECCFGR"));
    auto const  priv_register = "PRIVCFGR" + field.reg.substr(std::string_view{"SECCFGR"}.size());
    auto const  priv_field    = field.field.substr(0, field.field.size() - 3) + "PRIV";
    auto const* paired        = popcorn::find_register(unit(field.owner, P::part()), priv_register);
    REQUIRE(paired != nullptr);
    auto const priv = std::ranges::find(paired->fields, priv_field, &popcorn::field_desc::name);
    REQUIRE(priv != paired->fields.end());
    REQUIRE(priv->width == 1);
    auto&      owner  = r.target->peripheral(field.owner);
    auto const offset = paired->offset & ~3u;
    auto const word   = owner.peek(offset);
    for(auto const index : field.units)
    {
      CHECK(firewall->peripheral_secure(index).has_value());
      CHECK(firewall->peripheral_privileged(index) == std::optional{false});
      owner.poke(offset, word | (std::uint32_t{1} << priv->lsb));
      CHECK(firewall->peripheral_privileged(index) == std::optional{true});
      owner.poke(offset, word);
      ++named;
    }
  }
  CHECK(named == P::securable_units);
}

TEST_CASE("RM0456 5.6.5: each TZSC of the U575 answers its own privilege bits, GTZC2 for LPUART1")
{
  rig const r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     on_u575::gtzc1_tzsc, {"AHB3ENR", "GTZC2EN"}
  });
  auto&      peers  = r.bus->peers();
  auto const tim2   = stm32::unit_named(u575(), "TIM2");
  auto const lpuart = stm32::unit_named(u575(), "LPUART1");
  REQUIRE(tim2.has_value());
  REQUIRE(lpuart.has_value());
  CHECK_FALSE(stm32::unit_privileged(peers, u575(), *lpuart));

  r.write("GTZC1_TZSC", "PRIVCFGR1", r.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM2PRIV"), secure_priv);
  CHECK(stm32::unit_privileged(peers, u575(), *tim2));
  CHECK_FALSE(stm32::unit_privileged(peers, u575(), *lpuart));

  r.write("GTZC2_TZSC", "PRIVCFGR1", r.bit("GTZC2_TZSC", "PRIVCFGR1", "LPUART1PRIV"), secure_priv);
  CHECK(stm32::unit_privileged(peers, u575(), *lpuart));
  CHECK(stm32::unit_privileged(peers, u575(), *tim2));

  r.write("GTZC1_TZSC", "PRIVCFGR1", 0, secure_priv);
  CHECK(stm32::unit_privileged(peers, u575(), *lpuart));
  CHECK_FALSE(stm32::unit_privileged(peers, u575(), *tim2));
}

TEST_CASE("RM0456 3.5: the units of one TZSC field, DCMI and PSSI, answer the same privilege")
{
  rig const r{true};
  popcorn::testing::enable_clocks(*r.target, {on_u575::gtzc1_tzsc});
  auto&      peers = r.bus->peers();
  auto const dcmi  = stm32::unit_named(u575(), "DCMI");
  auto const pssi  = stm32::unit_named(u575(), "PSSI");
  REQUIRE(dcmi.has_value());
  REQUIRE(pssi.has_value());
  CHECK_FALSE(stm32::unit_privileged(peers, u575(), *dcmi));
  CHECK_FALSE(stm32::unit_privileged(peers, u575(), *pssi));
  r.write("GTZC1_TZSC", "PRIVCFGR3", r.bit("GTZC1_TZSC", "PRIVCFGR3", "DCMIPRIV"), secure_priv);
  CHECK(stm32::unit_privileged(peers, u575(), *dcmi));
  CHECK(stm32::unit_privileged(peers, u575(), *pssi));
}

TEST_CASE("RM0456 3.5: without TrustZone no TZSC exists and no peripheral is privileged")
{
  rig const  r{false};
  auto&      peers = r.bus->peers();
  auto const tim2  = stm32::unit_named(u575(), "TIM2");
  REQUIRE(tim2.has_value());
  CHECK(firewall_of(peers) == nullptr);
  CHECK_FALSE(stm32::unit_privileged(peers, u575(), *tim2));
  CHECK_FALSE(stm32::unit_secure(peers, u575(), *tim2));
}

TEST_CASE("RM0456 3.5: the privilege reads after a restore into a machine that never reset")
{
  rig const first{true};
  popcorn::testing::enable_clocks(*first.target, {on_u575::gtzc1_tzsc});
  auto const tim2 = stm32::unit_named(u575(), "TIM2");
  REQUIRE(tim2.has_value());
  first.write(
      "GTZC1_TZSC", "PRIVCFGR1", first.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM2PRIV"), secure_priv);
  CHECK(stm32::unit_privileged(first.bus->peers(), u575(), *tim2));
  auto const saved =
      core::snapshot{core::decode_snapshot(core::encode_snapshot(first.target->snapshot().data()))};

  rig const second{u575(), true, "LPGPIO1", {}, popcorn::arch::fault_policy::stop, false};
  second.target->restore(saved);
  CHECK(stm32::unit_privileged(second.bus->peers(), u575(), *tim2));
}

TEST_CASE_TEMPLATE(
    "RM0456 5.4.2: an unprivileged access to a privileged TIM2 is RAZ/WI with no event",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzsc, P::tim2});
  r.write("TIM2", "CR1", 0x80, secure_priv);
  r.write("GTZC1_TZSC", "PRIVCFGR1", r.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM2PRIV"), nonsecure_priv);
  CHECK(r.peek("GTZC1_TZSC", "PRIVCFGR1") == r.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM2PRIV"));
  CHECK(r.read("TIM2", "CR1", nonsecure_unpriv) == 0);
  CHECK(r.read("TIM2", "CR1", secure_unpriv) == 0);
  r.write("TIM2", "CR1", 0x1, secure_unpriv);
  CHECK(r.peek("TIM2", "CR1") == 0x80);
  CHECK(r.read("TIM2", "CR1", nonsecure_priv) == 0x80);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
}

TEST_CASE_TEMPLATE(
    "RM0456 5.6.1: TZSC CR.LCK ignores SECCFGR and PRIVCFGR writes until a reset",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzsc});
  auto const tim2 = r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC");
  r.write("GTZC1_TZSC", "CR", 1, secure_unpriv);
  CHECK(r.peek("GTZC1_TZSC", "CR") == 0);
  r.write("GTZC1_TZSC", "CR", 1, secure_priv);
  CHECK(r.peek("GTZC1_TZSC", "CR") == 1);
  r.write("GTZC1_TZSC", "CR", 0, secure_priv);
  CHECK(r.peek("GTZC1_TZSC", "CR") == 1);
  r.write("GTZC1_TZSC", "SECCFGR1", tim2, secure_priv);
  r.write("GTZC1_TZSC", "PRIVCFGR1", tim2, secure_priv);
  CHECK(r.peek("GTZC1_TZSC", "SECCFGR1") == 0);
  CHECK(r.peek("GTZC1_TZSC", "PRIVCFGR1") == 0);
  r.target->reset(popcorn::reset_kind::software);
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzsc});
  CHECK(r.peek("GTZC1_TZSC", "CR") == 0);
  r.write("GTZC1_TZSC", "SECCFGR1", tim2, secure_priv);
  CHECK(r.peek("GTZC1_TZSC", "SECCFGR1") == tim2);
}

TEST_CASE_TEMPLATE(
    "RM0456 5.4.1 and 5.6.2: the TZSC write rules of the SEC and PRIV bits",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzic, P::gtzc1_tzsc});
  auto const tim2_sec  = r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC");
  auto const tim3_sec  = r.bit("GTZC1_TZSC", "SECCFGR1", "TIM3SEC");
  auto const tim2_priv = r.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM2PRIV");
  auto const tim3_priv = r.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM3PRIV");
  auto const tzsc_flag = r.bit("GTZC1_TZIC", "SR4", "TZSC1F");

  r.write("GTZC1_TZSC", "SECCFGR1", tim2_sec, nonsecure_priv);
  CHECK(r.peek("GTZC1_TZSC", "SECCFGR1") == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR4") == tzsc_flag);
  CHECK(r.read("GTZC1_TZSC", "SECCFGR1", nonsecure_unpriv) == 0);
  CHECK(r.read("GTZC1_TZSC", "CR", nonsecure_priv) == 0);
  r.write("GTZC1_TZIC", "FCR4", tzsc_flag, secure_priv);

  r.write("GTZC1_TZSC", "PRIVCFGR1", tim2_priv, secure_priv);
  r.write("GTZC1_TZSC", "SECCFGR1", tim2_sec | tim3_sec, secure_unpriv);
  CHECK(r.peek("GTZC1_TZSC", "SECCFGR1") == tim3_sec);
  CHECK(r.read("GTZC1_TZSC", "SECCFGR1", nonsecure_unpriv) == tim3_sec);
  r.write("GTZC1_TZSC", "SECCFGR1", tim2_sec | tim3_sec, secure_priv);
  CHECK(r.peek("GTZC1_TZSC", "SECCFGR1") == (tim2_sec | tim3_sec));
  CHECK(r.peek("GTZC1_TZIC", "SR4") == 0);

  r.write("GTZC1_TZSC", "PRIVCFGR1", tim3_priv, secure_unpriv);
  CHECK(r.peek("GTZC1_TZSC", "PRIVCFGR1") == tim2_priv);
  r.write("GTZC1_TZSC", "SECCFGR1", tim2_sec, secure_priv);
  r.write("GTZC1_TZSC", "PRIVCFGR1", tim3_priv, nonsecure_priv);
  CHECK(r.peek("GTZC1_TZSC", "PRIVCFGR1") == (tim2_priv | tim3_priv));
  r.write("GTZC1_TZSC", "SECCFGR1", tim2_sec | tim3_sec, secure_priv);
  r.write("GTZC1_TZSC", "PRIVCFGR1", 0, nonsecure_priv);
  CHECK(r.peek("GTZC1_TZSC", "PRIVCFGR1") == (tim2_priv | tim3_priv));
  r.write("GTZC1_TZSC", "PRIVCFGR1", 0, secure_priv);
  CHECK(r.peek("GTZC1_TZSC", "PRIVCFGR1") == 0);
}

TEST_CASE_TEMPLATE(
    "RM0456 5.7: TZIC registers are Secure privileged only, a Non-secure access flags TZIC1F",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzic});
  auto const tim2_ie = r.bit("GTZC1_TZIC", "IER1", "TIM2IE");
  auto const own     = r.bit("GTZC1_TZIC", "SR4", "TZIC1F");
  r.write("GTZC1_TZIC", "IER1", tim2_ie, secure_unpriv);
  CHECK(r.peek("GTZC1_TZIC", "IER1") == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR4") == 0);
  r.write("GTZC1_TZIC", "IER1", tim2_ie, nonsecure_priv);
  CHECK(r.peek("GTZC1_TZIC", "IER1") == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR4") == own);
  r.write("GTZC1_TZIC", "IER1", tim2_ie, secure_priv);
  CHECK(r.read("GTZC1_TZIC", "IER1", secure_priv) == tim2_ie);
  CHECK(r.read("GTZC1_TZIC", "IER1", secure_unpriv) == 0);
  CHECK(r.read("GTZC1_TZIC", "IER1", nonsecure_priv) == 0);
  CHECK(r.read("GTZC1_TZIC", "FCR4", secure_priv) == 0);
  r.write("GTZC1_TZIC", "SR1", tim2_ie, secure_priv);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
  r.write("GTZC1_TZIC", "IER4", own, secure_priv);
  CHECK(r.irq_pending(gtzc_irq));
}

TEST_CASE("RM0456 5.4.2: GTZC2 secures LPUART1, with the event in GTZC2_TZIC")
{
  rig const r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR",  "GTZC1EN"  },
                     {"AHB3ENR",  "GTZC2EN"  },
                     {"APB1ENR1", "TIM2EN"   },
                     {"APB3ENR",  "LPUART1EN"}
  });
  r.write("LPUART1", "CR1", 0x8, secure_priv);
  r.write("GTZC2_TZSC", "SECCFGR1", bit("GTZC2_TZSC", "SECCFGR1", "LPUART1SEC"), secure_priv);
  r.write("LPUART1", "CR1", 0x0, nonsecure_priv);
  CHECK(r.peek("LPUART1", "CR1") == 0x8);
  CHECK(r.peek("GTZC2_TZIC", "SR1") == bit("GTZC2_TZIC", "SR1", "LPUART1F"));
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR2") == 0);
  r.write("GTZC2_TZIC", "IER1", bit("GTZC2_TZIC", "IER1", "LPUART1IE"), secure_priv);
  CHECK(r.irq_pending(gtzc_irq));
  r.write("TIM2", "CR1", 0x1, nonsecure_priv);
  CHECK(r.peek("TIM2", "CR1") == 0x1);
}

auto superblocks(std::string_view mpcbb) -> std::uint32_t
{
  auto const g = stm32::mpcbb_geometry(u575(), mpcbb);
  REQUIRE(g.has_value());
  return g->size / (g->block_size * g->superblock_blocks);
}

TEST_CASE("RM0456 5.4.6 and 5.8.4: MPCBB SECCFGRx and PRIVCFGRx reset to all ones under TrustZone")
{
  rig const r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"},
                     {"AHB3ENR", "GTZC2EN"}
  });
  for(auto const name : {"GTZC1_MPCBB1", "GTZC1_MPCBB2", "GTZC1_MPCBB3", "GTZC2_MPCBB4"})
  {
    CAPTURE(name);
    for(std::uint32_t index = 0; index < superblocks(name); ++index)
    {
      CAPTURE(index);
      CHECK(r.read(name, std::format("SECCFGR{}", index), nonsecure_unpriv) == 0xffff'ffff);
      CHECK(r.read(name, std::format("PRIVCFGR{}", index), nonsecure_unpriv) == 0xffff'ffff);
    }
  }
  CHECK(superblocks("GTZC1_MPCBB1") == 12);
  CHECK(superblocks("GTZC1_MPCBB2") == 4);
  CHECK(superblocks("GTZC1_MPCBB3") == 32);
  CHECK(superblocks("GTZC2_MPCBB4") == 1);
}

TEST_CASE(
    "P1 row 3 kept at the SVD value: MPCBB SECCFGRx and PRIVCFGRx reset to all ones without "
    "TrustZone")
{
  rig const r{false};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  for(auto const name : {"GTZC1_MPCBB1", "GTZC1_MPCBB2", "GTZC1_MPCBB3", "GTZC2_MPCBB4"})
  {
    CAPTURE(name);
    for(auto const& described : unit(name).registers)
    {
      if(described.name.starts_with("SECCFGR") or described.name.starts_with("PRIVCFGR"))
      {
        CAPTURE(described.name);
        CHECK(r.peek(name, described.name) == 0xffff'ffff);
      }
    }
  }
  r.write("GTZC1_MPCBB1", "SECCFGR40", 0x5, nonsecure_unpriv);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR40") == 0x5);
}

TEST_CASE_TEMPLATE(
    "RM0456 5.8.2 and RM0481 5.8.2: SPLCK0 of the MPCBB1 lock register locks super-block 0 only",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  r.write("GTZC1_MPCBB1", P::lock_register, 1, secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", P::lock_register) == 1);
  r.write("GTZC1_MPCBB1", P::lock_register, 0, secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", P::lock_register) == 1);
  r.write("GTZC1_MPCBB1", "SECCFGR0", 0, secure_priv);
  r.write("GTZC1_MPCBB1", "PRIVCFGR0", 0, secure_priv);
  r.write("GTZC1_MPCBB1", "SECCFGR1", 0, secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR0") == 0xffff'ffff);
  CHECK(r.peek("GTZC1_MPCBB1", "PRIVCFGR0") == 0xffff'ffff);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR1") == 0);
  r.target->reset(popcorn::reset_kind::pin);
  CHECK(r.peek("GTZC1_MPCBB1", P::lock_register) == 0);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR1") == 0xffff'ffff);
}

TEST_CASE_TEMPLATE(
    "RM0456 and RM0481 5.3 Table 33: MPCBB1 has 12 super-blocks on the U575 and 16 on the H573, "
    "the SECCFGR past them is RAZ/WI",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  auto const last  = std::format("SECCFGR{}", P::mpcbb1_superblocks - 1);
  auto const after = std::format("SECCFGR{}", P::mpcbb1_superblocks);
  r.write("GTZC1_MPCBB1", last, 0x3, secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", last) == 0x3);
  CHECK(r.read("GTZC1_MPCBB1", after, secure_priv) == 0);
  r.write("GTZC1_MPCBB1", after, 0x3, secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", after) == 0);
  r.write("GTZC1_MPCBB1", P::lock_register, 0xffff'ffff, secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", P::lock_register) == P::lock_mask);
}

TEST_CASE_TEMPLATE(
    "RM0456 5.8.4 and 5.8.5, RM0481 5.8.3 and 5.8.4: the MPCBB write rules and the block bits",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzic});
  auto const* blocks = dynamic_cast<stm32::sram_block_controller*>(r.target->model("GTZC1_MPCBB1"));
  REQUIRE(blocks != nullptr);
  auto const own = r.bit("GTZC1_TZIC", "SR4", "MPCBB1_REGF");

  r.write("GTZC1_MPCBB1", "SECCFGR0", 0, nonsecure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR0") == 0xffff'ffff);
  CHECK(r.peek("GTZC1_TZIC", "SR4") == own);
  CHECK(r.read("GTZC1_MPCBB1", "CR", nonsecure_priv) == 0);
  r.write("GTZC1_TZIC", "FCR4", own, secure_priv);

  r.write("GTZC1_MPCBB1", "PRIVCFGR0", 0xffff'fffe, secure_priv);
  r.write("GTZC1_MPCBB1", "SECCFGR0", 0xffff'fffa, secure_unpriv);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR0") == 0xffff'fffe);
  r.write("GTZC1_MPCBB1", "SECCFGR0", 0xffff'fffa, secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", "SECCFGR0") == 0xffff'fffa);
  r.write("GTZC1_MPCBB1", "PRIVCFGR0", 0, nonsecure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", "PRIVCFGR0") == 0xffff'fffa);
  r.write("GTZC1_MPCBB1", "PRIVCFGR0", 0, secure_unpriv);
  CHECK(r.peek("GTZC1_MPCBB1", "PRIVCFGR0") == 0xffff'fffa);
  CHECK(r.peek("GTZC1_TZIC", "SR4") == 0);

  CHECK(blocks->block_secure(0x2000'0000) == false);
  CHECK(blocks->block_secure(0x2000'0200) == true);
  CHECK(blocks->block_secure(0x2000'0400) == false);
  CHECK(blocks->block_secure(0x2000'05ff) == false);
  CHECK(blocks->block_secure(0x2000'0600) == true);
  CHECK(blocks->block_privileged(0x2000'0000) == false);
  CHECK(blocks->block_privileged(0x2000'0200) == true);
  CHECK_FALSE(blocks->block_secure(0x2000'0000 + P::mpcbb1_superblocks * 0x4000).has_value());
  CHECK_FALSE(blocks->secure_data_allowed());
  r.write("GTZC1_MPCBB1", "CR", r.bit("GTZC1_MPCBB1", "CR", "SRWILADIS"), secure_priv);
  CHECK(blocks->secure_data_allowed());
  r.write("GTZC1_MPCBB1", "CR", r.bit("GTZC1_MPCBB1", "CR", "GLOCK"), secure_priv);
  r.write("GTZC1_MPCBB1", "CR", r.bit("GTZC1_MPCBB1", "CR", "SRWILADIS"), secure_priv);
  CHECK(r.peek("GTZC1_MPCBB1", "CR") == r.bit("GTZC1_MPCBB1", "CR", "GLOCK"));
}

TEST_CASE("RM0456 5.8.4: the U575 GTZC2_MPCBB4 block bits")
{
  rig const r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB3ENR", "GTZC2EN"}
  });
  auto const* sram4 = dynamic_cast<stm32::sram_block_controller*>(r.target->model("GTZC2_MPCBB4"));
  REQUIRE(sram4 != nullptr);
  r.write("GTZC2_MPCBB4", "SECCFGR0", 0x7fff'ffff, secure_priv);
  CHECK(sram4->block_secure(0x2800'3e00) == false);
  CHECK(sram4->block_secure(0x2800'3dff) == true);
  CHECK_FALSE(sram4->block_secure(0x2800'4000).has_value());
}

TEST_CASE("without TrustZone no GTZC block has a model and every register stays storage")
{
  rig const r{false};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR",  "GTZC1EN"},
                     {"APB1ENR1", "TIM2EN" }
  });
  CHECK(r.target->model("GTZC1_TZSC") == nullptr);
  CHECK(r.target->model("GTZC2_TZSC") == nullptr);
  CHECK(r.target->model("GTZC1_TZIC") == nullptr);
  CHECK(r.target->model("GTZC2_TZIC") == nullptr);
  CHECK(r.target->model("GTZC1_MPCBB1") == nullptr);
  CHECK(r.target->model("GTZC1_MPCBB2") == nullptr);
  CHECK(r.target->model("GTZC1_MPCBB3") == nullptr);
  CHECK(r.target->model("GTZC2_MPCBB4") == nullptr);
  r.write("GTZC1_TZSC", "SECCFGR1", bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"), nonsecure_unpriv);
  CHECK(r.peek("GTZC1_TZSC", "SECCFGR1") == bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"));
  r.write("TIM2", "CR1", 0x1, nonsecure_unpriv);
  CHECK(r.peek("TIM2", "CR1") == 0x1);
  r.write("GTZC1_TZIC", "IER1", 0x3, nonsecure_unpriv);
  CHECK(r.peek("GTZC1_TZIC", "IER1") == 0x3);
}

TEST_CASE_TEMPLATE(
    "a snapshot keeps the TZIC flags, the TZSC bits and the GTZC line",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzic, P::gtzc1_tzsc, P::tim2});
  r.write("GTZC1_TZSC", "SECCFGR1", r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"), secure_priv);
  r.write("GTZC1_TZIC", "IER1", r.bit("GTZC1_TZIC", "IER1", "TIM2IE"), secure_priv);
  r.write("TIM2", "CR1", 0x1, nonsecure_priv);
  auto const saved = r.target->snapshot();
  r.write("GTZC1_TZIC", "FCR1", r.bit("GTZC1_TZIC", "FCR1", "CTIM2F"), secure_priv);
  r.write("GTZC1_TZSC", "SECCFGR1", 0, secure_priv);
  REQUIRE(r.peek("GTZC1_TZIC", "SR1") == 0);
  r.target->restore(saved);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == r.bit("GTZC1_TZIC", "SR1", "TIM2F"));
  CHECK(r.irq_pending(gtzc_irq));
  r.write("TIM2", "CR1", 0x1, nonsecure_priv);
  CHECK(r.peek("TIM2", "CR1") == 0);
  r.write("GTZC1_TZIC", "FCR1", r.bit("GTZC1_TZIC", "FCR1", "CTIM2F"), secure_priv);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
  r.write("TIM2", "CR1", 0x1, nonsecure_priv);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == r.bit("GTZC1_TZIC", "SR1", "TIM2F"));
}

constexpr address code_at = 0x2000'0000;

struct cpu_access
{
  std::uint16_t insn{};
  bool          nonsecure{};
  bool          unprivileged{};
  address       code{code_at};
};

constexpr address       sau_ctrl  = 0xe000'edd0;
constexpr std::uint32_t sau_allns = 2;
constexpr std::uint16_t str_r1_r0 = 0x6001;
constexpr std::uint16_t ldr_r2_r0 = 0x6802;
constexpr std::uint16_t bkpt      = 0xbe01;

auto set(rig const& r, std::string_view name, std::uint64_t value) -> void
{
  r.target->regs().write(*r.target->regs().find(name), value);
}

auto get(rig const& r, std::string_view name) -> std::uint64_t
{
  return r.target->regs().read(*r.target->regs().find(name));
}

auto engine_secure(rig const& r, bool secure) -> void
{
  std::uint32_t value = secure ? 1 : 0;
  REQUIRE(
      uc_reg_write(core::machine_internals::engine(*r.target), UC_ARM_REG_SECURE, &value)
      == UC_ERR_OK);
}

constexpr address sram1     = 0x2000'0000;
constexpr address block_512 = 0x200;

auto block_bits(rig const& r, address at, bool secure, bool privileged) -> void
{
  auto const block = (at - sram1) / block_512;
  auto const mask  = std::uint32_t{1} << (block % 32);
  auto const sec   = std::format("SECCFGR{}", block / 32);
  auto const priv  = std::format("PRIVCFGR{}", block / 32);
  auto const was   = r.peek("GTZC1_MPCBB1", sec);
  r.write("GTZC1_MPCBB1", sec, secure ? was | mask : was & ~mask, secure_priv);
  auto const was_priv = r.peek("GTZC1_MPCBB1", priv);
  r.write("GTZC1_MPCBB1", priv, privileged ? was_priv | mask : was_priv & ~mask, secure_priv);
}

auto enter_state(rig const& r, bool nonsecure) -> void
{
  REQUIRE(r.target->mem().write(sau_ctrl, 4, nonsecure ? sau_allns : 0));
  engine_secure(r, not nonsecure);
}

auto run_cpu(rig const& r, cpu_access const& access, address at, std::uint32_t value) -> void
{
  block_bits(r, access.code, not access.nonsecure, not access.unprivileged);
  if(access.nonsecure)
  {
    enter_state(r, true);
  }
  set(r, "control", access.unprivileged ? 1 : 0);
  REQUIRE(r.target->mem().write(access.code, 2, access.insn));
  REQUIRE(r.target->mem().write(access.code + 2, 2, bkpt));
  set(r, "r0", at);
  set(r, "r1", value);
  set(r, "r2", 0xdead'beef);
  set(r, "pc", access.code | 1u);
  auto const result = r.target->run_slice({.max_instructions = icount{2}});
  REQUIRE(result.stopped.has_value());
  CHECK(result.stopped->reason == popcorn::stop_reason::user);
  CHECK(get(r, "pc") == access.code + 4);
  set(r, "control", 0);
  if(access.nonsecure)
  {
    enter_state(r, false);
  }
}

TEST_CASE_TEMPLATE(
    "RM0456 5.4.2: CPU accesses to a Secure and privileged TIM2 from each state",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(
      *r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzic, P::gtzc1_tzsc, P::tim2});
  auto const cr1 = r.address_of("TIM2", "CR1");
  r.write("TIM2", "CR1", 0x80, secure_priv);
  r.write("GTZC1_TZSC", "SECCFGR1", r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"), secure_priv);

  run_cpu(r, {.insn = str_r1_r0, .nonsecure = true}, cr1, 0x1);
  CHECK(r.peek("TIM2", "CR1") == 0x80);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == r.bit("GTZC1_TZIC", "SR1", "TIM2F"));
  run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = true}, cr1, 0);
  CHECK(get(r, "r2") == 0);
  r.write("GTZC1_TZIC", "FCR1", r.bit("GTZC1_TZIC", "FCR1", "CTIM2F"), secure_priv);

  run_cpu(r, {.insn = ldr_r2_r0}, cr1, 0);
  CHECK(get(r, "r2") == 0x80);
  run_cpu(r, {.insn = str_r1_r0}, cr1, 0x81);
  CHECK(r.peek("TIM2", "CR1") == 0x81);

  r.write("GTZC1_TZSC", "PRIVCFGR1", r.bit("GTZC1_TZSC", "PRIVCFGR1", "TIM2PRIV"), secure_priv);
  run_cpu(r, {.insn = str_r1_r0, .unprivileged = true}, cr1, 0x80);
  CHECK(r.peek("TIM2", "CR1") == 0x81);
  run_cpu(r, {.insn = ldr_r2_r0, .unprivileged = true}, cr1, 0);
  CHECK(get(r, "r2") == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
}

auto nonsecure_load(rig const& r, address at, bool sau_over, std::uint16_t insn = ldr_r2_r0)
    -> popcorn::stop
{
  constexpr address code    = 0x2000'2000;
  constexpr address sau_rnr = 0xe000'edd8;
  auto const        region  = [&r](std::uint32_t number, address base, address limit) {
    REQUIRE(r.target->mem().write(sau_rnr, 4, number));
    REQUIRE(r.target->mem().write(sau_rnr + 4, 4, base));
    REQUIRE(r.target->mem().write(sau_rnr + 8, 4, (limit & ~0x1fu) | 1u));
  };
  block_bits(r, code, false, true);
  region(0, code, code + 0x1e0);
  if(sau_over)
  {
    region(1, at & ~0x1fu, at & ~0x1fu);
  }
  REQUIRE(r.target->mem().write(sau_ctrl, 4, 1));
  REQUIRE(r.target->mem().write(code, 2, insn));
  REQUIRE(r.target->mem().write(code + 2, 2, bkpt));
  engine_secure(r, false);
  set(r, "r0", at);
  set(r, "r2", 0xdead'beef);
  set(r, "pc", code | 1u);
  auto const result = r.target->run_slice({.max_instructions = icount{2}});
  REQUIRE(result.stopped.has_value());
  return *result.stopped;
}

TEST_CASE(
    "the U5 IDAU makes 0xE0000000-0xFFFFFFFF Non-secure and exempts the external PPB, RM0456 "
    "Figures 3 to 6 and B10.4 RMVCM")
{
  constexpr address dbgmcu_idcode = 0xe004'4000;
  constexpr address past_ppb      = 0xe010'0000;
  {
    rig const r{true};
    popcorn::testing::enable_clocks(
        *r.target, {
                       {"AHB1ENR", "GTZC1EN"}
    });
    auto const id = r.target->mem().read(dbgmcu_idcode, 4);
    REQUIRE(id.has_value());
    auto const exempt = nonsecure_load(r, dbgmcu_idcode, false);
    CHECK(exempt.reason == popcorn::stop_reason::user);
    CHECK(get(r, "r2") == *id);
  }
  {
    rig const r{true};
    popcorn::testing::enable_clocks(
        *r.target, {
                       {"AHB1ENR", "GTZC1EN"}
    });
    auto const opened = nonsecure_load(r, past_ppb, true);
    REQUIRE(opened.reason == popcorn::stop_reason::fault);
    CHECK(opened.fault->kind == popcorn::fault_kind::bus);
  }
  {
    rig const r{true};
    popcorn::testing::enable_clocks(
        *r.target, {
                       {"AHB1ENR", "GTZC1EN"}
    });
    auto const closed = nonsecure_load(r, past_ppb, false);
    REQUIRE(closed.reason == popcorn::stop_reason::fault);
    CHECK(closed.fault->kind == popcorn::fault_kind::secure);
  }
}

auto debug_warnings(std::vector<core::log_record> const& logged, std::string_view block)
    -> std::vector<core::log_record>
{
  return logged
       | std::views::filter([&](core::log_record const& record) {
           return record.kind == core::log_kind::model_warning and record.peripheral == block;
         })
       | std::ranges::to<std::vector>();
}

TEST_CASE(
    "RM0456 75.5: the U5 debug blocks without a model are RAZ/WI with one warning, "
    "the TPIU outside its served registers, TZEN=0")
{
  rig const r{false};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  std::vector<core::log_record> logged;
  auto const                    sink =
      r.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  auto const blocks = stm32::raz_wi_map(u575());
  REQUIRE(
      (blocks
       | std::views::transform(&popcorn::address_range::name)
       | std::ranges::to<std::vector>())
      == std::vector<std::string>{"TPIU", "ETM", "CTI", "MCU_ROM_TABLE", "CPU_ROM_TABLE"});
  for(auto const& block : blocks)
  {
    CAPTURE(block.name);
    CHECK(block.size == 0x1000);
    auto const tpiu  = block.name == "TPIU";
    auto const first = tpiu ? 0x100u : 4u;
    auto const last  = tpiu ? 0x2fcu : block.size - 4;
    auto const at    = block.start + first;
    run_cpu(r, {.insn = str_r1_r0}, at, 0x1234'5678);
    run_cpu(r, {.insn = ldr_r2_r0}, at, 0);
    CHECK(get(r, "r2") == 0);
    run_cpu(r, {.insn = ldr_r2_r0}, block.start + last, 0);
    CHECK(get(r, "r2") == 0);
    auto const warned = debug_warnings(logged, block.name);
    REQUIRE(warned.size() == 1);
    CHECK(warned.front().write);
    CHECK(warned.front().offset == first);
  }
  constexpr address dbgmcu_cr = 0xe004'4004;
  run_cpu(r, {.insn = str_r1_r0}, dbgmcu_cr, 0x6);
  CHECK(r.target->mem().read(dbgmcu_cr, 4) == 0x6u);
}

TEST_CASE_TEMPLATE(
    "the TPIU registers the core serves read and write for a CPU, a debugger and a host view with "
    "no warning, hit or error, an unserved TPIU offset keeps the RAZ handling per initiator, "
    "strict or not, TZEN=0, the TRCENA gate and TPIU_PSCR are measured on the STM32U575 and "
    "inferred on the H573",
    P,
    on_u575,
    on_h573)
{
  constexpr address sppr     = 0xe004'00f0;
  constexpr address pscr     = 0xe004'0308;
  constexpr address unserved = 0xe004'0100;
  constexpr address demcr    = 0xe000'edfc;
  for(auto const strict : {false, true})
  {
    CAPTURE(strict);
    rig const r{P{}, false, {}, popcorn::arch::fault_policy::stop, true, strict};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    std::vector<core::log_record> logged;
    auto const                    sink =
        r.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    r.target->enable_coverage({}, true);
    auto const hits = [&] {
      auto const all = r.target->coverage().unmodelled;
      return std::ranges::count(
          all, std::string_view{"TPIU"}, &core::unmodelled_access::peripheral);
    };
    auto const cpu = [&](std::uint16_t insn, address at, std::uint32_t value) {
      REQUIRE(r.target->mem().write(code_at, 2, insn));
      REQUIRE(r.target->mem().write(code_at + 2, 2, bkpt));
      set(r, "r1", value);
      set(r, "r2", 0xdead'beef);
      set(r, "r0", at);
      set(r, "pc", code_at | 1u);
      std::ignore = r.target->run_slice({.max_instructions = icount{2}});
      return get(r, "r2");
    };
    auto&      bus  = r.bus->services();
    auto const view = r.target->mem();

    cpu(ldr_r2_r0, sppr, 0);
    CHECK(get(r, "r2") == 0x01);
    cpu(str_r1_r0, sppr, 0x2);
    cpu(ldr_r2_r0, sppr, 0);
    CHECK(get(r, "r2") == 0x01);
    cpu(str_r1_r0, demcr, 1u << 24);
    cpu(ldr_r2_r0, sppr, 0);
    CHECK(get(r, "r2") == 0x01);
    cpu(str_r1_r0, sppr, 0x2);
    cpu(ldr_r2_r0, sppr, 0);
    CHECK(get(r, "r2") == 0x2);
    CHECK(view.read(sppr, 4) == 0x2u);
    cpu(str_r1_r0, pscr, 0xffff'ffff);
    cpu(ldr_r2_r0, pscr, 0);
    CHECK(get(r, "r2") == 0x1f);
    REQUIRE(view.write(pscr, 4, 0x15).has_value());
    CHECK(view.read(pscr, 4) == 0x15u);
    REQUIRE(view.write(sppr, 4, 0x1).has_value());
    CHECK(bus.read(sppr, 4, initiator::debugger) == 0x1u);
    CHECK(bus.write(sppr, 4, 0x2, initiator::debugger).has_value());
    CHECK(view.read(sppr, 4) == 0x2u);
    CHECK(debug_warnings(logged, "TPIU").empty());
    CHECK(hits() == 0);

    CHECK_THROWS_AS(std::ignore = view.read(unserved, 4), popcorn::model_error);
    CHECK_THROWS_AS(std::ignore = view.write(unserved, 4, 1), popcorn::model_error);
    CHECK(bus.read(unserved, 4, initiator::debugger) == 0u);
    CHECK(bus.write(unserved, 4, 1, initiator::debugger).has_value());
    if(strict)
    {
      CHECK_THROWS_AS(
          std::ignore = bus.read(sppr, 4, bus_attrs{.by = initiator::dma}), popcorn::model_error);
      CHECK_THROWS_AS(
          std::ignore = bus.write(sppr, 4, 3, bus_attrs{.by = initiator::dma}),
          popcorn::model_error);
      CHECK(view.read(sppr, 4) == 0x2u);
      CHECK_THROWS_AS(
          std::ignore = bus.read(unserved, 4, bus_attrs{.by = initiator::dma}),
          popcorn::model_error);
      CHECK_THROWS_AS(
          std::ignore = bus.write(unserved, 4, 1, bus_attrs{.by = initiator::dma}),
          popcorn::model_error);
      CHECK_THROWS_AS(std::ignore = cpu(ldr_r2_r0, unserved, 0), popcorn::model_error);
      continue;
    }
    CHECK(bus.read(sppr, 4, bus_attrs{.by = initiator::dma}) == 0u);
    CHECK(bus.write(sppr, 4, 3, bus_attrs{.by = initiator::dma}).has_value());
    CHECK(view.read(sppr, 4) == 0x2u);
    CHECK(bus.read(unserved, 4, bus_attrs{.by = initiator::dma}) == 0u);
    CHECK(debug_warnings(logged, "TPIU").size() == 1);
    CHECK(hits() == 0);
    cpu(ldr_r2_r0, unserved, 0);
    CHECK(get(r, "r2") == 0);
    REQUIRE(hits() == 1);
    REQUIRE_FALSE(r.target->coverage().unmodelled.empty());
    CHECK(r.target->coverage().unmodelled.front().reason == core::unmodelled_reason::raz_wi);
  }
}

TEST_CASE_TEMPLATE(
    "a host view access to a debug block is a model_error naming the range, strict or not, logs "
    "nothing and leaves the firmware's first access logged, TZEN=0",
    P,
    on_u575,
    on_h573)
{
  constexpr address cti = 0xe004'2004;
  for(auto const strict : {false, true})
  {
    CAPTURE(strict);
    rig const r{P{}, false, {}, popcorn::arch::fault_policy::stop, true, strict};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    std::vector<core::log_record> logged;
    auto const                    sink =
        r.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    auto const               view = r.target->mem();
    std::array<std::byte, 8> bytes{};
    CHECK_THROWS_AS(std::ignore = view.read(cti, 4), popcorn::model_error);
    CHECK_THROWS_AS(std::ignore = view.write(cti, 4, 1), popcorn::model_error);
    CHECK_THROWS_AS(std::ignore = view.read_block(cti, bytes), popcorn::model_error);
    CHECK_THROWS_AS(std::ignore = view.write_block(cti, bytes), popcorn::model_error);
    try
    {
      std::ignore = view.read(cti, 4);
    }
    catch(popcorn::model_error const& error)
    {
      CHECK(error.peripheral() == "CTI");
      CHECK(error.reg().empty());
      CHECK(error.offset() == 4);
    }
    CHECK(logged.empty());
    if(strict)
    {
      continue;
    }
    run_cpu(r, {.insn = ldr_r2_r0}, cti, 0);
    CHECK(debug_warnings(logged, "CTI").size() == 1);
  }
}

TEST_CASE_TEMPLATE(
    "the RAZ/WI warning names the firmware pc and stays once per machine life across a restore",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, false};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  std::vector<core::log_record> logged;
  auto const                    sink =
      r.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  auto const        saved = r.target->snapshot();
  constexpr address cti   = 0xe004'2004;
  run_cpu(r, {.insn = ldr_r2_r0}, cti, 0);
  auto warned = debug_warnings(logged, "CTI");
  REQUIRE(warned.size() == 1);
  CHECK(warned.front().pc == code_at);
  r.target->restore(saved);
  run_cpu(r, {.insn = ldr_r2_r0}, cti, 0);
  CHECK(get(r, "r2") == 0);
  CHECK(debug_warnings(logged, "CTI").size() == 1);
}

TEST_CASE(
    "RM0481 66.5 Tables 870 and 871: an STM32H5 part gets the U5 debug blocks, other families none")
{
  auto h5 = u575();
  h5.part = "STM32H573IIKx";
  CHECK(stm32::raz_wi_map(h5) == stm32::raz_wi_map(u575()));
  auto g4 = u575();
  g4.part = "STM32G474RETx";
  CHECK(stm32::raz_wi_map(g4).empty());
}

TEST_CASE_TEMPLATE(
    "without the RAZ/WI ranges a CTI load is a precise BusFault, TZEN=0",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, false, {}, popcorn::arch::fault_policy::stop, false};
  set(r, "r0", 0xe004'2004);
  REQUIRE(r.target->mem().write(code_at, 2, ldr_r2_r0));
  REQUIRE(r.target->mem().write(code_at + 2, 2, bkpt));
  set(r, "pc", code_at | 1u);
  auto const result = r.target->run_slice({.max_instructions = icount{2}});
  REQUIRE(result.stopped.has_value());
  REQUIRE(result.stopped->reason == popcorn::stop_reason::fault);
  CHECK(result.stopped->fault->kind == popcorn::fault_kind::bus);
  CHECK(result.stopped->fault->status == 0x8200);
}

TEST_CASE_TEMPLATE(
    "a Non-secure load and store of the CTI with no SAU region over it are RAZ/WI, TZEN=1",
    P,
    on_u575,
    on_h573)
{
  constexpr address cti = 0xe004'2004;
  {
    rig const r{P{}, true};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    std::vector<core::log_record> logged;
    auto const                    sink =
        r.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    auto const loaded = nonsecure_load(r, cti, false);
    CHECK(loaded.reason == popcorn::stop_reason::user);
    CHECK(get(r, "r2") == 0);
    auto const stored = nonsecure_load(r, cti, false, str_r1_r0);
    CHECK(stored.reason == popcorn::stop_reason::user);
    auto const warned = debug_warnings(logged, "CTI");
    REQUIRE(warned.size() == 1);
    CHECK_FALSE(warned.front().write);
  }
  {
    rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::stop, false};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    auto const faulted = nonsecure_load(r, cti, false);
    REQUIRE(faulted.reason == popcorn::stop_reason::fault);
    CHECK(faulted.fault->kind == popcorn::fault_kind::bus);
  }
}

TEST_CASE_TEMPLATE(
    "under strict_peripherals a CPU or DMA access of a debug block is a model_error, an arch "
    "debugger read reads zero",
    P,
    on_u575,
    on_h573)
{
  constexpr address             cti = 0xe004'2004;
  rig const                     r{P{}, false, {}, popcorn::arch::fault_policy::stop, true, true};
  std::vector<core::log_record> logged;
  auto const                    sink =
      r.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
  auto const cpu = [&](std::uint16_t insn) {
    REQUIRE(r.target->mem().write(code_at, 2, insn));
    REQUIRE(r.target->mem().write(code_at + 2, 2, bkpt));
    set(r, "r0", cti);
    set(r, "pc", code_at | 1u);
    try
    {
      std::ignore = r.target->run_slice({.max_instructions = icount{2}});
      FAIL("no model_error");
    }
    catch(popcorn::model_error const& error)
    {
      CHECK(error.peripheral() == "CTI");
      CHECK(error.reg().empty());
      CHECK(error.offset() == 4);
    }
  };
  cpu(ldr_r2_r0);
  cpu(str_r1_r0);
  auto& bus = r.bus->services();
  CHECK_THROWS_AS(
      std::ignore = bus.read(cti, 4, bus_attrs{.by = initiator::dma}), popcorn::model_error);
  CHECK_THROWS_AS(
      std::ignore = bus.write(cti, 4, 1, bus_attrs{.by = initiator::dma}), popcorn::model_error);
  CHECK(bus.read(0xe004'0004, 2, initiator::debugger) == 0u);
  CHECK(bus.write(0xe004'0004, 4, 1, initiator::debugger).has_value());
  CHECK(debug_warnings(logged, "CTI").size() == 1);
  CHECK(debug_warnings(logged, "TPIU").empty());
}

TEST_CASE(
    "machine_options::raz_wi refuses a range over a region, a peripheral or the scratch region, "
    "unaligned or overlapping")
{
  popcorn::address_range const arena{.name = "arena", .start = 0xc000'0000, .size = 0x1000};
  auto const refused = [&](std::vector<popcorn::address_range> ranges, std::string_view key) {
    auto options    = popcorn::testing::stm32_options();
    options.scratch = arena;
    options.raz_wi  = std::move(ranges);
    CAPTURE(key);
    try
    {
      core::machine{u575(), popcorn::arch::armv8m::factory(), std::move(options)};
      FAIL("accepted");
    }
    catch(popcorn::config_error const& error)
    {
      CHECK(error.key() == key);
    }
  };
  refused(
      {
          {.name = "SRAM", .start = 0x2000'0000, .size = 0x1000}
  },
      "raz_wi[0]");
  refused({arena}, "raz_wi[0]");
  refused(
      {
          {.name = "OVER", .start = 0xe004'4000, .size = 0x1000}
  },
      "raz_wi[0]");
  refused(
      {
          {.name = "ODD", .start = 0xe004'0200, .size = 0x1000}
  },
      "raz_wi[0]");
  refused(
      {
          {.name = "EMPTY", .start = 0xe004'0000, .size = 0}
  },
      "raz_wi[0]");
  refused(
      {
          {.name = "A", .start = 0xe004'0000, .size = 0x2000},
          {.name = "B", .start = 0xe004'1000, .size = 0x1000}
  },
      "raz_wi[1]");
}

TEST_CASE("every peripheral with a Secure alias has a SEC rule, except the TrustZone-aware ones")
{
  std::set<std::size_t> ruled;
  for(auto const& f : stm32::gtzc_fields(u575(), stm32::u5_gtzc))
  {
    if(f.owner.ends_with("_TZSC"))
    {
      ruled.insert(f.units.begin(), f.units.end());
    }
  }
  std::set<std::string> unruled;
  for(auto const& [index, p] : std::views::enumerate(u575().peripherals))
  {
    auto const aliased =
        std::ranges::any_of(u575().peripherals, [&](popcorn::peripheral_desc const& a) {
          return a.alias_of == p.name;
        });
    if(aliased and not p.alias_of and not ruled.contains(static_cast<std::size_t>(index)))
    {
      unruled.insert(p.name);
    }
  }
  CHECK(
      unruled == std::set<std::string>{"EXTI",         "FLASH",        "GPDMA1",       "GPIOA",
                                       "GPIOB",        "GPIOC",        "GPIOD",        "GPIOE",
                                       "GPIOF",        "GPIOG",        "GPIOH",        "GPIOI",
                                       "GTZC1_MPCBB1", "GTZC1_MPCBB2", "GTZC1_MPCBB3", "GTZC1_TZIC",
                                       "GTZC1_TZSC",   "GTZC2_MPCBB4", "GTZC2_TZIC",   "GTZC2_TZSC",
                                       "LPDMA1",       "LPGPIO1",      "OTFDEC1",      "OTFDEC2",
                                       "PWR",          "RCC",          "RTC",          "SYSCFG",
                                       "TAMP"});
}

TEST_CASE("RM0456 5.6.4 and the layout: one SEC bit secures each block it covers, with its event")
{
  struct tie
  {
    std::string_view sec_reg;
    std::string_view sec;
    std::string_view peripheral;
    std::string_view reg;
    std::uint32_t    value;
    std::string_view flag_reg;
    std::string_view flag;
  };
  for(auto const& one : std::initializer_list<tie>{
          {"SECCFGR3", "DCMISEC",         "PSSI",    "CR",  0x4000'0020, "SR3", "DCMIF"    },
          {"SECCFGR3", "ADC1SEC",         "ADC12",   "CCR", 0x0040'0000, "SR3", "ADC1F"    },
          {"SECCFGR3", "SDMMC1SEC",       "DLYBSD1", "CR",  0x1,         "SR3", "SDMMC1F"  },
          {"SECCFGR3", "SDMMC2SEC",       "DLYBSD2", "CR",  0x1,         "SR3", "SDMMC2F"  },
          {"SECCFGR3", "OCTOSPI1_REGSEC", "DLYBOS1", "CR",  0x1,         "SR3", "OCTOSPI1F"},
          {"SECCFGR3", "OCTOSPI2_REGSEC", "DLYBOS2", "CR",  0x1,         "SR3", "OCTOSPI2F"},
  })
  {
    std::string const name{one.peripheral};
    CAPTURE(name);
    rig const r{true};
    popcorn::testing::enable_clocks(
        *r.target, {
                       {"AHB1ENR",  "GTZC1EN"    },
                       {"AHB2ENR1", "ADC12EN"    },
                       {"AHB2ENR1", "DCMI_PSSIEN"},
                       {"AHB2ENR1", "SDMMC1EN"   },
                       {"AHB2ENR1", "SDMMC2EN"   },
                       {"AHB2ENR2", "OCTOSPI1EN" },
                       {"AHB2ENR2", "OCTOSPI2EN" }
    });
    auto const before = r.peek(one.peripheral, one.reg);
    r.write("GTZC1_TZSC", one.sec_reg, bit("GTZC1_TZSC", one.sec_reg, one.sec), secure_priv);
    r.write(one.peripheral, one.reg, one.value, nonsecure_priv);
    CHECK(r.peek(one.peripheral, one.reg) == before);
    CHECK(r.read(one.peripheral, one.reg, nonsecure_priv) == 0);
    CHECK(r.peek("GTZC1_TZIC", one.flag_reg) == bit("GTZC1_TZIC", one.flag_reg, one.flag));
    r.write(one.peripheral, one.reg, one.value, secure_priv);
    CHECK(r.peek(one.peripheral, one.reg) != before);
  }
}

TEST_CASE("RM0456 5.6.4: FDCAN1SEC secures the FDCAN1 RAM window, which has no register")
{
  rig const r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR",  "GTZC1EN" },
                     {"APB1ENR2", "FDCAN1EN"}
  });
  auto const window = unit("FDCAN1_RAM").base;
  auto const flag   = bit("GTZC1_TZIC", "SR1", "FDCAN1F");
  REQUIRE(unit("FDCAN1_RAM").registers.empty());
  r.write("GTZC1_TZSC", "SECCFGR1", bit("GTZC1_TZSC", "SECCFGR1", "FDCAN1SEC"), secure_priv);

  REQUIRE(r.bus->services().write(window, 4, 0xa5a5'a5a5, secure_priv).has_value());
  REQUIRE(r.bus->services().read(window, 4, secure_priv).has_value());
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);

  auto const denied = r.bus->services().read(window, 4, nonsecure_priv);
  REQUIRE(denied.has_value());
  CHECK(*denied == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == flag);

  r.write("GTZC1_TZIC", "FCR1", flag, secure_priv);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
  REQUIRE(r.bus->services().write(window, 4, 0xa5a5'a5a5, nonsecure_priv).has_value());
  CHECK(r.peek("GTZC1_TZIC", "SR1") == flag);
}

TEST_CASE_TEMPLATE(
    "RM0456 3.5.5 and RM0481 3.6.5: a Non-secure read alone raises the event of a Secure register",
    P,
    on_u575,
    on_h573)
{
  struct leg
  {
    std::string_view peripheral;
    std::string_view reg;
    std::string_view flag_reg;
    std::string_view flag;
  };
  for(auto const& one : std::initializer_list<leg>{
          {"TIM2",         "CR1",            "SR1", "TIM2F"      },
          {"GTZC1_TZSC",   "CR",             "SR4", "TZSC1F"     },
          {"GTZC1_MPCBB1", "CR",             "SR4", "MPCBB1_REGF"},
          {"GTZC1_MPCBB1", P::lock_register, "SR4", "MPCBB1_REGF"},
          {"GTZC1_TZIC",   "IER1",           "SR4", "TZIC1F"     },
  })
  {
    std::string const name = std::string{one.peripheral} + "." + std::string{one.reg};
    CAPTURE(name);
    rig const r{P{}, true};
    popcorn::testing::enable_clocks(
        *r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzic, P::gtzc1_tzsc, P::tim2});
    r.write("GTZC1_TZSC", "SECCFGR1", r.bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"), secure_priv);
    REQUIRE(r.peek("GTZC1_TZIC", "SR1") == 0);
    REQUIRE(r.peek("GTZC1_TZIC", "SR4") == 0);
    CHECK(r.read(one.peripheral, one.reg, nonsecure_priv) == 0);
    CHECK(r.peek("GTZC1_TZIC", one.flag_reg) == r.bit("GTZC1_TZIC", one.flag_reg, one.flag));
  }
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzsc});
  CHECK(r.read("GTZC1_TZSC", "SECCFGR1", nonsecure_unpriv) == 0);
  CHECK(r.read("GTZC1_MPCBB1", "SECCFGR0", nonsecure_unpriv) == 0xffff'ffff);
  CHECK(r.read("GTZC1_TZSC", "PRIVCFGR1", nonsecure_unpriv) == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR4") == 0);
  CHECK(r.peek("GTZC1_TZIC", "SR1") == 0);
}

TEST_CASE("GTZC_IRQn is the OR of both TZICs and drops only when the last enabled flag clears")
{
  constexpr address icpr0 = 0xe000'e280;
  rig const         r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR",  "GTZC1EN"  },
                     {"AHB3ENR",  "GTZC2EN"  },
                     {"APB3ENR",  "LPUART1EN"},
                     {"APB1ENR1", "TIM2EN"   }
  });
  auto const tim2    = bit("GTZC1_TZIC", "SR1", "TIM2F");
  auto const lpuart1 = bit("GTZC2_TZIC", "SR1", "LPUART1F");
  auto const clear8 = [&] { REQUIRE(r.target->mem().write(icpr0, 4, 1u << gtzc_irq).has_value()); };
  r.write("GTZC1_TZSC", "SECCFGR1", bit("GTZC1_TZSC", "SECCFGR1", "TIM2SEC"), secure_priv);
  r.write("GTZC2_TZSC", "SECCFGR1", bit("GTZC2_TZSC", "SECCFGR1", "LPUART1SEC"), secure_priv);
  r.write("GTZC1_TZIC", "IER1", bit("GTZC1_TZIC", "IER1", "TIM2IE"), secure_priv);
  r.write("GTZC2_TZIC", "IER1", bit("GTZC2_TZIC", "IER1", "LPUART1IE"), secure_priv);
  r.write("TIM2", "CR1", 0x1, nonsecure_priv);
  r.write("LPUART1", "CR1", 0x1, nonsecure_priv);
  REQUIRE(r.peek("GTZC1_TZIC", "SR1") == tim2);
  REQUIRE(r.peek("GTZC2_TZIC", "SR1") == lpuart1);
  CHECK(r.irq_pending(gtzc_irq));

  r.write("GTZC2_TZIC", "FCR1", lpuart1, secure_priv);
  clear8();
  CHECK(r.irq_pending(gtzc_irq));
  r.write("GTZC1_TZIC", "FCR1", tim2, secure_priv);
  clear8();
  CHECK_FALSE(r.irq_pending(gtzc_irq));

  r.write("LPUART1", "CR1", 0x1, nonsecure_priv);
  CHECK(r.irq_pending(gtzc_irq));
  r.write("TIM2", "CR1", 0x1, nonsecure_priv);
  r.write("GTZC1_TZIC", "FCR1", tim2, secure_priv);
  clear8();
  CHECK(r.irq_pending(gtzc_irq));
  r.write("GTZC2_TZIC", "FCR1", lpuart1, secure_priv);
  clear8();
  CHECK_FALSE(r.irq_pending(gtzc_irq));
}

constexpr address       block_1      = sram1 + block_512;
constexpr address       block_2      = sram1 + 2 * block_512;
constexpr address       block_3      = sram1 + 3 * block_512;
constexpr address       loop_at      = 0x2000'2000;
constexpr address       vectors_at   = 0x2000'3000;
constexpr address       handler_at   = 0x2000'3100;
constexpr address       stack_top    = 0x2000'3800;
constexpr address       vtor         = 0xe000'ed08;
constexpr address       cfsr         = 0xe000'ed28;
constexpr address       hfsr         = 0xe000'ed2c;
constexpr address       sau_rnr      = 0xe000'edd8;
constexpr address       sau_rbar     = 0xe000'eddc;
constexpr address       sau_rlar     = 0xe000'ede0;
constexpr address       flash_ns     = 0x0800'0000;
constexpr address       flash_s      = 0x0c00'0000;
constexpr address       flash_page   = 0x2000;
constexpr address       backup_ns    = 0x4003'6400;
constexpr address       backup_s     = 0x5003'6400;
constexpr std::uint32_t cfsr_ibuserr = 1u << 8;
constexpr std::uint32_t hfsr_forced  = 1u << 30;
constexpr std::uint16_t adds_r3_1    = 0x3301;
constexpr std::uint16_t nop          = 0xbf00;
constexpr std::uint16_t bx_lr        = 0x4770;

auto sram_flag(rig const& r) -> bool
{
  return (r.peek("GTZC1_TZIC", "SR4") & bit("GTZC1_TZIC", "SR4", "SRAM1F")) != 0;
}

auto clear_events(rig const& r) -> void
{
  r.write("GTZC1_TZIC", "FCR4", ~0u, secure_priv);
  REQUIRE(r.peek("GTZC1_TZIC", "SR4") == 0);
}

auto put_code(rig const& r, address at, std::initializer_list<std::uint16_t> code) -> void
{
  for(auto const& [index, insn] : std::views::enumerate(code))
  {
    REQUIRE(r.target->mem().write(at + 2 * static_cast<address>(index), 2, insn));
  }
}

auto word(rig const& r, address at) -> std::uint32_t
{
  auto const value = r.target->mem().read(at, 4);
  REQUIRE(value.has_value());
  return *value;
}

struct fetched
{
  popcorn::stop stopped;
  icount        executed{};
};

auto run_from(rig const& r, address pc, icount bound, icount per_slice) -> fetched
{
  set(r, "pc", pc | 1u);
  fetched out;
  while(out.executed < bound)
  {
    auto const result = r.target->run_slice(
        {.max_instructions = std::min(per_slice, icount{bound.value - out.executed.value}),
         .wall_budget      = std::chrono::seconds{60}});
    out.executed = icount{out.executed.value + result.executed.value};
    if(result.stopped)
    {
      out.stopped = *result.stopped;
      return out;
    }
  }
  FAIL("no stop within the bound");
  return out;
}

auto expect_fetch_fault(fetched const& run) -> void
{
  REQUIRE(run.stopped.reason == popcorn::stop_reason::fault);
  REQUIRE(run.stopped.fault.has_value());
  CHECK(run.stopped.fault->kind == popcorn::fault_kind::bus);
  CHECK((run.stopped.fault->status & cfsr_ibuserr) != 0);
}

TEST_CASE_TEMPLATE(
    "RM0456 5.4.2: MPCBB blocks filter the CPU data accesses of each state",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzic});
  block_bits(r, block_2, false, true);
  REQUIRE(r.target->mem().write(block_1, 4, 0xcafe'f00d));

  run_cpu(r, {.insn = str_r1_r0, .nonsecure = true, .code = loop_at}, block_2, 0x1234);
  CHECK(word(r, block_2) == 0x1234);
  run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = true, .code = loop_at}, block_2, 0);
  CHECK(get(r, "r2") == 0x1234);
  CHECK_FALSE(sram_flag(r));

  run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = true, .code = loop_at}, block_1, 0);
  CHECK(get(r, "r2") == 0);
  CHECK(sram_flag(r));
  clear_events(r);
  run_cpu(r, {.insn = str_r1_r0, .nonsecure = true, .code = loop_at}, block_1, 0x55);
  CHECK(word(r, block_1) == 0xcafe'f00d);
  CHECK(sram_flag(r));
  clear_events(r);

  run_cpu(r, {.insn = ldr_r2_r0, .code = loop_at}, block_2, 0);
  CHECK(get(r, "r2") == 0);
  CHECK(sram_flag(r));
  clear_events(r);
  run_cpu(r, {.insn = ldr_r2_r0, .code = loop_at}, block_1, 0);
  CHECK(get(r, "r2") == 0xcafe'f00d);
  CHECK_FALSE(sram_flag(r));

  r.write("GTZC1_MPCBB1", "CR", r.bit("GTZC1_MPCBB1", "CR", "SRWILADIS"), secure_priv);
  run_cpu(r, {.insn = ldr_r2_r0, .code = loop_at}, block_2, 0);
  CHECK(get(r, "r2") == 0x1234);
  run_cpu(r, {.insn = str_r1_r0, .code = loop_at}, block_2, 0x5678);
  CHECK(word(r, block_2) == 0x5678);
  CHECK_FALSE(sram_flag(r));

  block_bits(r, block_1, true, true);
  run_cpu(r, {.insn = ldr_r2_r0, .unprivileged = true, .code = loop_at}, block_1, 0);
  CHECK(get(r, "r2") == 0);
  CHECK_FALSE(sram_flag(r));
  block_bits(r, block_1, true, false);
  run_cpu(r, {.insn = ldr_r2_r0, .unprivileged = true, .code = loop_at}, block_1, 0);
  CHECK(get(r, "r2") == 0xcafe'f00d);
}

TEST_CASE_TEMPLATE(
    "RM0456 5.4.2: a fetch the MPCBB refuses is a BusFault, for each state",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  block_bits(r, block_1, true, true);
  put_code(r, block_1, {nop, bkpt});
  enter_state(r, true);
  auto const nonsecure = run_from(r, block_1, icount{4}, icount{4});
  expect_fetch_fault(nonsecure);
  CHECK(get(r, "pc") == block_1);
  CHECK_FALSE(sram_flag(r));
  enter_state(r, false);

  rig const handled{true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(
      *handled.target, {
                           {"AHB1ENR", "GTZC1EN"}
  });
  block_bits(handled, block_1, false, true);
  put_code(handled, block_1, {nop, bkpt});
  put_code(handled, handler_at, {bkpt});
  REQUIRE(handled.target->mem().write(vectors_at, 4, stack_top));
  REQUIRE(handled.target->mem().write(vectors_at + 4 * 3, 4, handler_at | 1u));
  REQUIRE(handled.target->mem().write(vtor, 4, vectors_at));
  set(handled, "msp", stack_top);
  auto const secure = run_from(handled, block_1, icount{8}, icount{8});
  CHECK(secure.stopped.reason == popcorn::stop_reason::user);
  CHECK(get(handled, "pc") == handler_at + 2);
  CHECK((get(handled, "xpsr") & 0x1ff) == 3);
  CHECK((word(handled, hfsr) & hfsr_forced) != 0);
  CHECK((word(handled, cfsr) & cfsr_ibuserr) != 0);
  CHECK(sram_flag(handled));
}

TEST_CASE_TEMPLATE(
    "a 1 KB page whose two 512-byte blocks differ checks every fetch, both directions",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  block_bits(r, block_2, false, true);
  put_code(
      r, block_2 + block_512 - 16,
      {adds_r3_1, adds_r3_1, adds_r3_1, adds_r3_1, adds_r3_1, adds_r3_1, adds_r3_1, adds_r3_1});
  put_code(r, block_3, {adds_r3_1, bkpt});
  set(r, "r3", 0);
  enter_state(r, true);
  auto const into_secure = run_from(r, block_2 + block_512 - 16, icount{32}, icount{32});
  expect_fetch_fault(into_secure);
  CHECK(get(r, "pc") == block_3);
  CHECK(get(r, "r3") == 8);
  enter_state(r, false);

  rig const back{true};
  popcorn::testing::enable_clocks(
      *back.target, {
                        {"AHB1ENR", "GTZC1EN"}
  });
  block_bits(back, block_3, false, true);
  put_code(back, block_3, {adds_r3_1, 0xe6fd});
  put_code(back, block_2, {adds_r3_1, bkpt});
  set(back, "r3", 0);
  enter_state(back, true);
  auto const into_lower = run_from(back, block_3, icount{8}, icount{8});
  expect_fetch_fault(into_lower);
  CHECK(get(back, "pc") == block_2);
  CHECK(get(back, "r3") == 1);
  enter_state(back, false);
}

auto chained_flip(icount per_slice) -> std::tuple<fetched, std::uint64_t, std::uint64_t, bool>
{
  rig const r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  auto const seccfgr0 = address_of("GTZC1_MPCBB1", "SECCFGR0");
  auto const opened   = ~(std::uint32_t{1} << ((loop_at - sram1) / block_512));
  put_code(r, loop_at, {0x3b01, 0x42a3, 0xbf08, 0x4631, str_r1_r0, 0x2b00, 0xd1f8, bkpt});
  set(r, "r0", seccfgr0);
  set(r, "r1", 0xffff'ffff);
  set(r, "r6", opened);
  set(r, "r3", 100'000);
  set(r, "r4", 99'000);
  auto const run = run_from(r, loop_at, icount{800'000}, per_slice);
  return {run, get(r, "pc"), get(r, "r3"), sram_flag(r)};
}

TEST_CASE("a fetch-verdict change from a store in a chained loop faults at the next instruction")
{
  auto const [whole, pc, r3, flagged] = chained_flip(icount{800'000});
  expect_fetch_fault(whole);
  CHECK(pc == loop_at + 10);
  CHECK(r3 == 99'000);
  CHECK(flagged);
  CHECK(whole.executed == icount{999 * 7 + 5});
  for(auto const per_slice : {icount{1000}, icount{6997}, icount{3499}})
  {
    CAPTURE(per_slice.value);
    auto const [sliced, sliced_pc, sliced_r3, sliced_flagged] = chained_flip(per_slice);
    expect_fetch_fault(sliced);
    CHECK(sliced_pc == pc);
    CHECK(sliced_r3 == r3);
    CHECK(sliced.executed == whole.executed);
    CHECK(sliced_flagged);
  }
}

auto rewrite_loop(std::uint32_t toggle) -> std::pair<std::uint64_t, std::uint64_t>
{
  rig const r{true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  auto*      engine = core::machine_internals::engine(*r.target);
  auto const before = core::machine_internals::counters(*r.target).engine_runs;
  put_code(r, loop_at, {0x4071, str_r1_r0, 0x682a, 0x3b01, 0xd1fa, bkpt});
  set(r, "r0", address_of("GTZC1_MPCBB1", "SECCFGR1"));
  set(r, "r1", 0xffff'ffff);
  set(r, "r5", 0x2000'3000);
  set(r, "r6", toggle);
  set(r, "r3", 1000);
  REQUIRE(uc_ctl_slow_path_count_reset(engine) == UC_ERR_OK);
  auto const run = run_from(r, loop_at, icount{10'000}, icount{10'000});
  REQUIRE(run.stopped.reason == popcorn::stop_reason::user);
  std::uint64_t slow = 0;
  REQUIRE(uc_ctl_slow_path_count(engine, &slow) == UC_ERR_OK);
  return {slow, core::machine_internals::counters(*r.target).engine_runs - before};
}

TEST_CASE("rewriting an MPCBB SECCFGR word with its value keeps the page verdicts and the run")
{
  auto const [same_slow, same_runs]       = rewrite_loop(0);
  auto const [changed_slow, changed_runs] = rewrite_loop(1);
  CHECK(same_slow <= 2);
  CHECK(same_runs <= 2);
  CHECK(changed_slow >= 1000);
  CHECK(changed_runs >= 1000);
  MESSAGE(
      "same value: ", same_slow, " slow-path loads, ", same_runs,
      " engine runs, changed: ", changed_slow, ", ", changed_runs);
}

TEST_CASE_TEMPLATE(
    "RM0456 Table 68, RM0481 Table 60: flash pages filter data and fetches by the transaction's "
    "security, SECWM1 "
    "0 to 1",
    P,
    on_u575,
    on_h573)
{
  rig const r{
      P{},
      true, {.secwm1 = stm32::page_range{.first = 0, .last = 1}, .secwm2 = stm32::no_area{}}
  };
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzic});
  auto const flash_flag = [&r] {
    return (r.peek("GTZC1_TZIC", "SR4") & r.bit("GTZC1_TZIC", "SR4", "FLASHF")) != 0;
  };
  REQUIRE(r.target->mem().write(flash_ns, 4, 0x1111'1111));
  REQUIRE(r.target->mem().write(flash_ns + 2 * flash_page, 4, 0x2222'2222));

  run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = true, .code = loop_at}, flash_ns, 0);
  CHECK(get(r, "r2") == 0);
  CHECK(flash_flag());
  clear_events(r);
  run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = true, .code = loop_at}, flash_ns + 2 * flash_page, 0);
  CHECK(get(r, "r2") == 0x2222'2222);
  run_cpu(r, {.insn = ldr_r2_r0, .code = loop_at}, flash_s, 0);
  CHECK(get(r, "r2") == 0x1111'1111);
  CHECK_FALSE(flash_flag());

  run_cpu(r, {.insn = ldr_r2_r0, .code = loop_at}, flash_s + 2 * flash_page, 0);
  CHECK(get(r, "r2") == 0);
  CHECK(flash_flag());
  clear_events(r);

  REQUIRE(r.target->mem().write(sau_rnr, 4, 0));
  REQUIRE(r.target->mem().write(sau_rbar, 4, flash_ns + 2 * flash_page));
  REQUIRE(r.target->mem().write(sau_rlar, 4, (flash_ns + 3 * flash_page - 32) | 1u));
  REQUIRE(r.target->mem().write(sau_ctrl, 4, 1));
  run_cpu(r, {.insn = ldr_r2_r0, .code = loop_at}, flash_ns + 2 * flash_page, 0);
  CHECK(get(r, "r2") == 0x2222'2222);
  CHECK_FALSE(flash_flag());
  REQUIRE(r.target->mem().write(sau_ctrl, 4, 0));

  REQUIRE(r.target->mem().write(flash_ns, 2, bkpt));
  REQUIRE(r.target->mem().write(flash_ns + 2 * flash_page, 2, bkpt));
  enter_state(r, true);
  expect_fetch_fault(run_from(r, flash_ns, icount{2}, icount{2}));
  CHECK(get(r, "pc") == flash_ns);
  CHECK_FALSE(flash_flag());
  enter_state(r, false);
  expect_fetch_fault(run_from(r, flash_s + 2 * flash_page, icount{2}, icount{2}));
  CHECK(get(r, "pc") == flash_s + 2 * flash_page);
  CHECK_FALSE(flash_flag());
  auto const control = run_from(r, flash_s, icount{2}, icount{2});
  CHECK(control.stopped.reason == popcorn::stop_reason::user);
}

TEST_CASE_TEMPLATE(
    "host accesses by DMA and stacking obey the memory policy, the debugger does not",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzic});
  REQUIRE(r.target->mem().write(block_1, 4, 0xcafe'f00d));
  auto& bus = r.bus->services();
  CHECK(bus.read(block_1, 4, bus_attrs{.by = initiator::dma, .secure = false}) == 0u);
  CHECK(sram_flag(r));
  clear_events(r);
  CHECK(bus.write(block_1, 4, 0x55, bus_attrs{.by = initiator::dma, .secure = false}).has_value());
  CHECK(word(r, block_1) == 0xcafe'f00d);
  CHECK(sram_flag(r));
  clear_events(r);
  std::array<std::byte, 8> copied{};
  CHECK(bus.read_block(block_1, copied, bus_attrs{.by = initiator::dma, .secure = false})
            .has_value());
  CHECK(std::ranges::all_of(copied, [](std::byte b) { return b == std::byte{0}; }));
  CHECK(bus.read(block_1, 4, bus_attrs{.by = initiator::dma, .secure = true}) == 0xcafe'f00du);
  CHECK(
      bus.read(block_1, 4, bus_attrs{.by = initiator::debugger, .secure = false}) == 0xcafe'f00du);
  clear_events(r);

  rig const plain{false};
  REQUIRE(plain.target->mem().write(block_1, 4, 0xcafe'f00d));
  CHECK(
      plain.bus->services().read(block_1, 4, bus_attrs{.by = initiator::dma, .secure = false})
      == 0xcafe'f00du);
}

TEST_CASE_TEMPLATE(
    "a read the MPCBB refuses reports 0 to a read watch, from the CPU and from DMA",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  REQUIRE(r.target->mem().write(block_1, 4, 0xcafe'f00d));
  std::vector<core::watch_hit> hits;
  auto const                   watch =
      r.target->add_watch(block_1, 4, core::watch_kind::read, [&hits](core::watch_hit const& hit) {
        hits.push_back(hit);
        return core::watch_action::resume;
      });
  run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = true, .code = loop_at}, block_1, 0);
  CHECK(get(r, "r2") == 0);
  CHECK(r.bus->services().read(block_1, 4, bus_attrs{.by = initiator::dma, .secure = false}) == 0u);
  REQUIRE(hits.size() == 2);
  CHECK(hits[0].by == initiator::cpu);
  CHECK(hits[0].value == 0);
  CHECK(hits[0].pc == loop_at);
  CHECK(hits[1].by == initiator::dma);
  CHECK(hits[1].value == 0);
  run_cpu(r, {.insn = ldr_r2_r0, .code = loop_at}, block_1, 0);
  REQUIRE(hits.size() == 3);
  CHECK(hits[2].value == 0xcafe'f00d);
}

TEST_CASE_TEMPLATE(
    "Secure exception stacking into a Non-secure block is dropped with an event",
    P,
    on_u575,
    on_h573)
{
  auto const stacked = [](bool open) {
    rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    if(open)
    {
      block_bits(r, block_2, false, true);
    }
    for(address at = block_2 + 0x100 - 0x40; at < block_2 + 0x100; at += 4)
    {
      REQUIRE(r.target->mem().write(at, 4, 0xa5a5'a5a5));
    }
    put_code(r, loop_at, {0xdf00, bkpt});
    put_code(r, handler_at, {bkpt});
    REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
    REQUIRE(r.target->mem().write(vectors_at + 4 * 11, 4, handler_at | 1u));
    REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
    set(r, "msp", block_2 + 0x100);
    set(r, "r0", 0x1234'5678);
    auto const run = run_from(r, loop_at, icount{4}, icount{4});
    CHECK(run.stopped.reason == popcorn::stop_reason::user);
    CHECK(get(r, "pc") == handler_at + 2);
    return std::pair{word(r, block_2 + 0x100 - 0x20), sram_flag(r)};
  };
  auto const [kept, flagged] = stacked(false);
  CHECK(kept == 0x1234'5678);
  CHECK_FALSE(flagged);
  auto const [dropped, dropped_flag] = stacked(true);
  CHECK(dropped == 0xa5a5'a5a5);
  CHECK(dropped_flag);
}

TEST_CASE_TEMPLATE(
    "a Secure exception frame across a Non-secure block drops and reads as zero only the words in "
    "that block, as a frame moved one word at a time",
    P,
    on_u575,
    on_h573)
{
  struct outcome
  {
    std::array<std::uint64_t, 5> regs{};
    std::array<std::uint32_t, 8> frame{};
    std::uint64_t                pc{};
    std::uint64_t                ipsr{};
    bool                         flagged{};

    auto operator==(outcome const&) const -> bool = default;
  };
  auto const stacked = [](address frame, bool word_by_word) {
    rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    block_bits(r, block_2, false, true);
    for(address at = frame; at < frame + 0x20; at += 4)
    {
      REQUIRE(r.target->mem().write(at, 4, 0xa5a5'a5a5));
    }
    auto const watch = word_by_word
                         ? std::optional{r.target->add_watch(
                               stack_top - 0x100, 4, core::watch_kind::write,
                               [](core::watch_hit const&) { return core::watch_action::resume; })}
                         : std::nullopt;
    constexpr address svc_at = handler_at + 0x10;
    put_code(r, loop_at, {0xdf00, bkpt});
    put_code(r, handler_at, {bkpt});
    put_code(r, svc_at, {bx_lr});
    REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
    REQUIRE(r.target->mem().write(vectors_at + 4 * 3, 4, handler_at | 1u));
    REQUIRE(r.target->mem().write(vectors_at + 4 * 11, 4, svc_at | 1u));
    REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
    set(r, "msp", frame + 0x20);
    for(auto const& [index, name] : std::views::enumerate(std::array{"r0", "r1", "r2", "r3"}))
    {
      set(r, name, 0x1000'0000u + static_cast<std::uint32_t>(index));
    }
    set(r, "r12", 0x1212'1212);
    auto const run = run_from(r, loop_at, icount{8}, icount{8});
    CHECK(run.stopped.reason == popcorn::stop_reason::user);
    outcome out{
        .regs    = {get(r, "r0"), get(r, "r1"), get(r, "r2"), get(r, "r3"), get(r, "r12")},
        .pc      = get(r, "pc"),
        .ipsr    = get(r, "xpsr") & 0x1ff,
        .flagged = sram_flag(r)
    };
    for(std::size_t i = 0; i < out.frame.size(); ++i)
    {
      out.frame[i] = word(r, frame + 4 * static_cast<address>(i));
    }
    return out;
  };

  auto const low = stacked(block_3 - 0x10, false);
  CHECK(low == stacked(block_3 - 0x10, true));
  CHECK(low.regs == std::array<std::uint64_t, 5>{0, 0, 0, 0, 0x1212'1212});
  CHECK(low.pc == loop_at + 4);
  CHECK(low.ipsr == 0);
  CHECK(low.flagged);
  CHECK(low.frame[0] == 0xa5a5'a5a5);
  CHECK(low.frame[3] == 0xa5a5'a5a5);
  CHECK(low.frame[4] == 0x1212'1212);
  CHECK(low.frame[6] == loop_at + 2);

  auto const high = stacked(block_2 - 0x10, false);
  CHECK(high == stacked(block_2 - 0x10, true));
  CHECK(
      high.regs
      == std::array<std::uint64_t, 5>{0x1000'0000, 0x1000'0001, 0x1000'0002, 0x1000'0003, 0});
  CHECK(high.pc == handler_at + 2);
  CHECK(high.ipsr == 3);
  CHECK(high.flagged);
}

TEST_CASE_TEMPLATE(
    "popcorn applies a machine poke of an MPCBB SECCFGR word to the next Non-secure CPU load and "
    "CPU block read of its block, set and cleared, as a bus write of it does",
    P,
    on_u575,
    on_h573)
{
  auto const seen = [](bool poked) {
    rig const r{P{}, true};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzic});
    block_bits(r, loop_at, false, true);
    block_bits(r, block_2, false, true);
    REQUIRE(r.target->mem().write(block_2 + 0x20, 4, 0x2222'2222));
    put_code(r, loop_at, {ldr_r2_r0, bkpt});
    auto&      bus  = r.bus->services();
    auto const load = [&r] {
      set(r, "r0", block_2 + 0x20);
      set(r, "r2", 0xdead'beef);
      set(r, "pc", loop_at | 1u);
      auto const result = r.target->run_slice({.max_instructions = icount{2}});
      REQUIRE(result.stopped.has_value());
      REQUIRE(result.stopped->reason == popcorn::stop_reason::user);
      return get(r, "r2");
    };
    auto const block = [&bus] {
      std::array<std::byte, 8> out{};
      REQUIRE(bus.read_block(block_2 + 0x1c, out, nonsecure_priv).has_value());
      std::uint32_t second = 0;
      std::memcpy(&second, out.data() + 4, 4);
      return std::uint64_t{second};
    };
    auto const set_rule = [&r, poked](bool secure) {
      auto const was  = r.peek("GTZC1_MPCBB1", "SECCFGR0");
      auto const mask = std::uint32_t{1} << ((block_2 - sram1) / block_512);
      auto const now  = secure ? was | mask : was & ~mask;
      if(not poked)
      {
        r.write("GTZC1_MPCBB1", "SECCFGR0", now, secure_priv);
        return;
      }
      auto&      unit   = r.target->peripheral("GTZC1_MPCBB1");
      auto const offset = static_cast<std::uint32_t>(
          r.address_of("GTZC1_MPCBB1", "SECCFGR0") - unit.description().base);
      unit.poke(offset, now);
      auto* const owner = r.target->model("GTZC1_MPCBB1");
      REQUIRE(owner != nullptr);
      owner->on_poked(offset);
    };
    enter_state(r, true);
    std::vector<std::uint64_t> out;
    out.push_back(load());
    out.push_back(block());
    set_rule(true);
    out.push_back(load());
    out.push_back(block());
    set_rule(false);
    out.push_back(load());
    out.push_back(block());
    enter_state(r, false);
    return out;
  };
  auto const poked = seen(true);
  CHECK(poked == seen(false));
  CHECK(
      poked
      == std::vector<std::uint64_t>{0x2222'2222, 0x2222'2222, 0, 0, 0x2222'2222, 0x2222'2222});
}

TEST_CASE_TEMPLATE(
    "a call in Non-secure state writes its stack arguments as Non-secure transactions",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  block_bits(r, loop_at, false, true);
  block_bits(r, loop_at - block_512, false, true);
  put_code(r, loop_at, {0x9800, 0x4770});
  enter_state(r, true);
  popcorn::arch::call_frame frame{
      .entry           = loop_at | 1u,
      .returns         = popcorn::arch::value_kind::i32,
      .return_sentinel = loop_at + 0x100,
      .stack           = loop_at - 0x10};
  for(std::uint32_t arg = 1; arg <= 5; ++arg)
  {
    frame.args.push_back({.kind = popcorn::arch::value_kind::i32, .bits = 0x50 + arg});
  }
  auto const result = r.target->call(frame, icount{100});
  CHECK(result.stopped.reason == popcorn::stop_reason::returned);
  CHECK(result.value == 0x55);
  CHECK_FALSE(sram_flag(r));
  enter_state(r, false);
}

TEST_CASE_TEMPLATE(
    "MPCWM4: BKPSRAM is Secure and privileged outside its enabled sub-region, RM0456 5.6.8",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzic, P::gtzc1_tzsc});
  auto&      bus  = r.bus->services();
  auto const flag = [&r] {
    return (r.peek("GTZC1_TZIC", "SR4") & r.bit("GTZC1_TZIC", "SR4", "BKPSRAMF")) != 0;
  };
  auto const ns_read = [&](address at) {
    return bus.read(at, 4, bus_attrs{.by = initiator::dma, .secure = false});
  };
  REQUIRE(r.target->mem().write(backup_ns + 0x20, 4, 0x2020'2020));
  REQUIRE(r.target->mem().write(backup_ns + 0x5c, 4, 0x5c5c'5c5c));
  REQUIRE(r.target->mem().write(backup_ns + 0x60, 4, 0x6060'6060));
  REQUIRE(r.target->mem().write(backup_ns, 4, 0x0101'0101));
  CHECK(ns_read(backup_ns + 0x20) == 0u);
  CHECK(flag());
  clear_events(r);

  auto const config = std::string{"MPCWM4ACFGR"};
  auto const area   = std::string{"MPCWM4AR"};
  r.write("GTZC1_TZSC", area, 2u << 16 | 1u, secure_priv);
  r.write("GTZC1_TZSC", config, r.bit("GTZC1_TZSC", config, "SREN"), secure_priv);
  CHECK(ns_read(backup_ns + 0x20) == 0x2020'2020u);
  CHECK(ns_read(backup_ns + 0x5c) == 0x5c5c'5c5cu);
  CHECK(ns_read(backup_ns + 0x60) == 0u);
  CHECK(ns_read(backup_ns) == 0u);
  CHECK(flag());
  clear_events(r);
  CHECK(bus.read(backup_s + 0x20, 4, bus_attrs{.by = initiator::dma, .secure = true}) == 0u);
  CHECK(flag());
  clear_events(r);
  CHECK(bus.read(backup_s, 4, bus_attrs{.by = initiator::dma, .secure = true}) == 0x0101'0101u);
  CHECK(
      bus.read(
          backup_ns + 0x20, 4,
          bus_attrs{.by = initiator::dma, .secure = false, .privileged = false})
      == 0x2020'2020u);

  r.write("GTZC1_TZSC", config, 0, nonsecure_priv);
  CHECK(r.peek("GTZC1_TZSC", config) == r.bit("GTZC1_TZSC", config, "SREN"));
  CHECK((r.peek("GTZC1_TZIC", "SR4") & r.bit("GTZC1_TZIC", "SR4", "TZSC1F")) != 0);
  CHECK(r.read("GTZC1_TZSC", area, nonsecure_priv) == 0);
  r.write("GTZC1_TZSC", area, 0, secure_unpriv);
  CHECK(r.peek("GTZC1_TZSC", area) == (2u << 16 | 1u));

  r.write(
      "GTZC1_TZSC", config,
      r.bit("GTZC1_TZSC", config, "SREN")
          | r.bit("GTZC1_TZSC", config, "PRIV")
          | r.bit("GTZC1_TZSC", config, "SRLOCK"),
      secure_priv);
  CHECK(
      bus.read(
          backup_ns + 0x20, 4,
          bus_attrs{.by = initiator::dma, .secure = false, .privileged = false})
      == 0u);
  r.write("GTZC1_TZSC", area, 0, secure_priv);
  r.write("GTZC1_TZSC", config, 0, secure_priv);
  CHECK(r.peek("GTZC1_TZSC", area) == (2u << 16 | 1u));
  CHECK(ns_read(backup_ns + 0x20) == 0x2020'2020u);

  r.target->reset(popcorn::reset_kind::software);
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzsc});
  CHECK(r.peek("GTZC1_TZSC", config) == 0);
  r.write("GTZC1_TZSC", config, r.bit("GTZC1_TZSC", config, "SREN"), secure_priv);
  CHECK(r.peek("GTZC1_TZSC", config) == 0);
  CHECK(ns_read(backup_ns + 0x20) == 0u);
}

constexpr address       shcsr          = 0xe000'ed24;
constexpr address       shpr1          = 0xe000'ed18;
constexpr address       nonsecure_cfsr = 0xe002'ed28;
constexpr address       iser0          = 0xe000'e100;
constexpr address       ispr0          = 0xe000'e200;
constexpr address       ipr0           = 0xe000'e400;
constexpr std::uint32_t busfault_ena   = 1u << 17;
constexpr std::uint32_t sau_enable     = 1;

auto nonsecure_blocks(rig const& r) -> void
{
  REQUIRE(r.target->mem().write(sau_rnr, 4, 0));
  REQUIRE(r.target->mem().write(sau_rbar, 4, block_1));
  REQUIRE(r.target->mem().write(sau_rlar, 4, (block_3 + block_512 - 32) | 1u));
  REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_enable));
  block_bits(r, block_2, false, true);
  std::uint32_t stack = block_2 + 0x1f0;
  REQUIRE(
      uc_reg_write(core::machine_internals::engine(*r.target), UC_ARM_REG_MSP_NS, &stack)
      == UC_ERR_OK);
}

auto secure_vectors(rig const& r, std::initializer_list<std::uint32_t> numbers) -> void
{
  put_code(r, handler_at, {bkpt});
  REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
  for(auto const number : numbers)
  {
    REQUIRE(r.target->mem().write(vectors_at + 4 * number, 4, handler_at | 1u));
  }
  REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
  set(r, "msp", stack_top);
}

auto nonsecure_fetch_fault(address code, address entry, bool enabled) -> void
{
  rig const r{true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"AHB1ENR", "GTZC1EN"}
  });
  nonsecure_blocks(r);
  secure_vectors(r, {3, 5});
  if(code == block_2)
  {
    block_bits(r, block_3, true, true);
    put_code(r, block_2 + block_512 - 4, {adds_r3_1, adds_r3_1});
  }
  else
  {
    put_code(r, code, {nop, bkpt});
  }
  if(enabled)
  {
    REQUIRE(r.target->mem().write(shcsr, 4, busfault_ena));
  }
  engine_secure(r, false);
  auto const run = run_from(r, entry, icount{8}, icount{8});
  CHECK(run.stopped.reason == popcorn::stop_reason::user);
  CHECK(get(r, "pc") == handler_at + 2);
  CHECK((get(r, "xpsr") & 0x1ff) == (enabled ? 5u : 3u));
  CHECK((word(r, hfsr) & hfsr_forced) == (enabled ? 0u : hfsr_forced));
  CHECK((word(r, cfsr) & cfsr_ibuserr) != 0);
  CHECK((word(r, nonsecure_cfsr) & cfsr_ibuserr) == 0);
}

TEST_CASE(
    "a Non-secure fetch the MPCBB refuses is a Secure BusFault with BFHFNMINS 0, escalated to "
    "HardFault_S without BUSFAULTENA, B3.11 RJQMQ and RDXYK")
{
  for(auto const enabled : {false, true})
  {
    CAPTURE(enabled);
    nonsecure_fetch_fault(block_1, block_1, enabled);
    nonsecure_fetch_fault(block_2, block_2 + block_512 - 4, enabled);
  }
}

TEST_CASE_TEMPLATE(
    "a Secure IRQ handler that makes the running Non-secure loop's block Secure faults the loop's "
    "next fetch after the return",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  nonsecure_blocks(r);
  block_bits(r, block_3, false, true);
  std::uint32_t stack = block_3 + 0x1f0;
  REQUIRE(
      uc_reg_write(core::machine_internals::engine(*r.target), UC_ARM_REG_MSP_NS, &stack)
      == UC_ERR_OK);
  secure_vectors(r, {});
  auto const seccfgr0 = r.address_of("GTZC1_MPCBB1", "SECCFGR0");
  put_code(r, handler_at, {0x4802, 0x4903, str_r1_r0, bx_lr, nop, nop});
  REQUIRE(r.target->mem().write(handler_at + 12, 4, seccfgr0));
  REQUIRE(r.target->mem().write(handler_at + 16, 4, r.peek("GTZC1_MPCBB1", "SECCFGR0") | 4u));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 16, 4, handler_at | 1u));
  put_code(r, block_2, {adds_r3_1, 0xe7fd});
  set(r, "r3", 0);
  engine_secure(r, false);
  set(r, "pc", block_2 | 1u);
  auto const warm = r.target->run_slice({.max_instructions = icount{40}});
  REQUIRE_FALSE(warm.stopped.has_value());
  REQUIRE(get(r, "r3") == 20);
  REQUIRE(r.target->mem().write(iser0, 4, 1));
  REQUIRE(r.target->mem().write(ispr0, 4, 1));
  auto const run = run_from(r, get(r, "pc") & ~1u, icount{200}, icount{200});
  expect_fetch_fault(run);
  CHECK((get(r, "pc") & ~1u) >= block_2);
  CHECK((get(r, "pc") & ~1u) < block_2 + 4);
  CHECK(get(r, "r3") == 20);
  CHECK(sram_flag(r) == false);
}

TEST_CASE_TEMPLATE(
    "a Secure fetch of a Non-secure block with GTZC_IRQn above BusFault runs the GTZC handler "
    "first, the fault after it",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzic});
  block_bits(r, block_1, false, true);
  constexpr address gtzc_handler = handler_at + 0x40;
  put_code(r, block_1, {nop, bkpt});
  secure_vectors(r, {5});
  put_code(r, gtzc_handler, {bkpt});
  REQUIRE(r.target->mem().write(vectors_at + 4 * (16 + gtzc_irq), 4, gtzc_handler | 1u));
  REQUIRE(r.target->mem().write(ipr0 + gtzc_irq, 1, 0));
  REQUIRE(r.target->mem().write(iser0, 4, 1u << gtzc_irq));
  REQUIRE(r.target->mem().write(shpr1 + 1, 1, 0x80));
  REQUIRE(r.target->mem().write(shcsr, 4, busfault_ena));
  r.write("GTZC1_TZIC", "IER4", ~0u, secure_priv);
  auto const first = run_from(r, block_1, icount{8}, icount{8});
  CHECK(first.stopped.reason == popcorn::stop_reason::user);
  CHECK(get(r, "pc") == gtzc_handler + 2);
  CHECK((get(r, "xpsr") & 0x1ff) == 16 + gtzc_irq);
  CHECK(sram_flag(r));
}

TEST_CASE_TEMPLATE(
    "memory_page gives the fetch window: 9 in a mixed MPCBB page, 5 at a 32-byte MPCWM4 edge",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1, P::gtzc1_tzsc});
  auto* firewall = core::machine_internals::firewall(*r.target);
  REQUIRE(firewall != nullptr);
  constexpr bus_attrs secure_fetch{.by = initiator::cpu, .secure = true, .privileged = true};
  constexpr bus_attrs nonsecure_fetch{.by = initiator::cpu, .secure = false, .privileged = true};
  auto const          fetch = popcorn::arch::memory_op::fetch;
  block_bits(r, block_3, false, true);
  for(auto const at : {block_2, block_2 + 0x1fe, block_3, block_3 + 0x100})
  {
    CAPTURE(at);
    auto const verdict = firewall->memory_page(block_2, 0x400, at, secure_fetch, fetch);
    CHECK(verdict.fetch_each);
    CHECK(verdict.fetch_window_shift == 9);
    CHECK(verdict.deny_fetch == (at >= block_3));
  }
  auto const uniform = firewall->memory_page(sram1, 0x400, sram1 + 0x10, secure_fetch, fetch);
  CHECK_FALSE(uniform.fetch_each);
  CHECK(uniform.fetch_window_shift == 0);

  r.write("GTZC1_TZSC", "MPCWM4AR", 2u << 16 | 1u, secure_priv);
  r.write("GTZC1_TZSC", "MPCWM4ACFGR", r.bit("GTZC1_TZSC", "MPCWM4ACFGR", "SREN"), secure_priv);
  auto const page = backup_ns & ~address{0x3ff};
  for(auto const& [at, shift] : std::initializer_list<std::pair<address, unsigned>>{
          {backup_ns + 0x20,  5},
          {backup_ns + 0x40,  5},
          {backup_ns + 0x10,  5},
          {backup_ns + 0x60,  5},
          {backup_ns + 0x80,  7},
          {backup_ns + 0x200, 9}
  })
  {
    CAPTURE(at);
    auto const verdict = firewall->memory_page(page, 0x400, at, nonsecure_fetch, fetch);
    CHECK(verdict.fetch_each);
    CHECK(verdict.fetch_window_shift == shift);
  }
}

TEST_CASE_TEMPLATE(
    "memory_page leaves the fetch window 0 for a data access to a mixed page",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  auto* firewall = core::machine_internals::firewall(*r.target);
  REQUIRE(firewall != nullptr);
  constexpr bus_attrs secure_data{.by = initiator::cpu, .secure = true, .privileged = true};
  block_bits(r, block_3, false, true);
  for(auto const op : {popcorn::arch::memory_op::read, popcorn::arch::memory_op::write})
  {
    CAPTURE(op);
    auto const verdict = firewall->memory_page(block_2, 0x400, block_2 + 0x10, secure_data, op);
    CHECK(verdict.fetch_each);
    CHECK(verdict.fetch_window_shift == 0);
  }
  auto const fetch = firewall->memory_page(
      block_2, 0x400, block_2 + 0x10, secure_data, popcorn::arch::memory_op::fetch);
  CHECK(fetch.fetch_window_shift == 9);
}

constexpr address       hard_handler = handler_at + 0x40;
constexpr address       sfsr         = 0xe000'ede4;
constexpr std::uint32_t sfsr_invtran = 1u << 4;
constexpr std::uint16_t svc_0        = 0xdf00;

auto hard_fault_vector(rig const& r) -> void
{
  put_code(r, hard_handler, {bkpt});
  REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 3, 4, hard_handler | 1u));
  REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
  set(r, "msp", stack_top);
}

auto put_split_loop(rig const& r, address at, std::uint16_t change) -> void
{
  put_code(r, at, {0x3b01, 0x42a3, 0xd100, change, 0x2b00, 0xd1f9, bkpt});
  set(r, "r3", 100);
  set(r, "r4", 50);
}

auto expect_escalated_fetch_fault(rig const& r, fetched const& run, address at) -> void
{
  CHECK(run.stopped.reason == popcorn::stop_reason::user);
  CHECK(get(r, "pc") == hard_handler + 2);
  CHECK((get(r, "xpsr") & 0x1ff) == 3);
  CHECK((word(r, hfsr) & hfsr_forced) != 0);
  CHECK(word(r, static_cast<address>(get(r, "msp")) + 24) == at);
  CHECK(get(r, "r3") == 50);
}

TEST_CASE_TEMPLATE(
    "a SECCFGR store that makes the running loop's window of a split page Non-secure faults its "
    "next cached fetch, RM0456 5.4.2, B3.11 RJQMQ",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  block_bits(r, block_3, false, true);
  hard_fault_vector(r);
  put_split_loop(r, block_2, str_r1_r0);
  set(r, "r0", r.address_of("GTZC1_MPCBB1", "SECCFGR0"));
  set(r, "r1", (r.peek("GTZC1_MPCBB1", "SECCFGR0") & ~4u) | 8u);
  auto const run = run_from(r, block_2, icount{2000}, icount{2000});
  expect_escalated_fetch_fault(r, run, block_2 + 8);
  CHECK((word(r, cfsr) & cfsr_ibuserr) != 0);
}

TEST_CASE_TEMPLATE(
    "popcorn ends the run after a machine poke of an MPCBB SECCFGR word from a watch handler, so "
    "the running loop's window it makes Non-secure faults its next cached fetch, as a bus write "
    "of it does",
    P,
    on_u575,
    on_h573)
{
  constexpr address flag = loop_at + 0x400;
  auto const        run  = [](bool poked) {
    rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
    popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
    block_bits(r, block_3, false, true);
    hard_fault_vector(r);
    put_split_loop(r, block_2, str_r1_r0);
    auto const now   = (r.peek("GTZC1_MPCBB1", "SECCFGR0") & ~4u) | 8u;
    auto const watch = r.target->add_watch(
        flag, 4, core::watch_kind::write, [&r, poked, now](core::watch_hit const&) {
          if(not poked)
          {
            r.write("GTZC1_MPCBB1", "SECCFGR0", now, secure_priv);
            return core::watch_action::resume;
          }
          auto&      unit   = r.target->peripheral("GTZC1_MPCBB1");
          auto const offset = static_cast<std::uint32_t>(
              r.address_of("GTZC1_MPCBB1", "SECCFGR0") - unit.description().base);
          unit.poke(offset, now);
          auto* const owner = r.target->model("GTZC1_MPCBB1");
          REQUIRE(owner != nullptr);
          owner->on_poked(offset);
          return core::watch_action::resume;
        });
    set(r, "r0", flag);
    set(r, "r1", 1);
    auto const fetched = run_from(r, block_2, icount{2000}, icount{2000});
    return std::vector<std::uint64_t>{
        static_cast<std::uint64_t>(fetched.stopped.reason),
        get(r, "pc"),
        get(r, "xpsr") & 0x1ffu,
        word(r, hfsr) & hfsr_forced,
        word(r, cfsr) & cfsr_ibuserr,
        word(r, static_cast<address>(get(r, "msp")) + 24),
        get(r, "r3")};
  };
  auto const poked = run(true);
  CHECK(poked == run(false));
  CHECK(
      poked
      == std::vector<std::uint64_t>{
          static_cast<std::uint64_t>(popcorn::stop_reason::user), hard_handler + 2, 3, hfsr_forced,
          cfsr_ibuserr, block_2 + 8, 50});
}

TEST_CASE_TEMPLATE(
    "a PRIVCFGR store from an SVCall handler that makes the unprivileged loop's window of a split "
    "page privileged faults its next cached fetch after the return, RM0456 5.4.2",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  block_bits(r, block_2, true, false);
  block_bits(r, stack_top - block_512, true, false);
  hard_fault_vector(r);
  auto const privcfgr0 = r.address_of("GTZC1_MPCBB1", "PRIVCFGR0");
  put_code(r, handler_at, {0x4802, 0x4903, str_r1_r0, bx_lr, nop, nop});
  REQUIRE(r.target->mem().write(handler_at + 12, 4, privcfgr0));
  REQUIRE(r.target->mem().write(handler_at + 16, 4, r.peek("GTZC1_MPCBB1", "PRIVCFGR0") | 4u));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 11, 4, handler_at | 1u));
  put_split_loop(r, block_2, svc_0);
  set(r, "control", 1);
  auto const run = run_from(r, block_2, icount{2000}, icount{2000});
  expect_escalated_fetch_fault(r, run, block_2 + 8);
  CHECK((word(r, cfsr) & cfsr_ibuserr) != 0);
  CHECK((r.peek("GTZC1_MPCBB1", "PRIVCFGR0") & 4u) != 0);
}

TEST_CASE_TEMPLATE(
    "an SAU_RLAR store that makes the running loop's window of a split page Non-secure faults its "
    "next cached fetch as SecureFault INVTRAN, B3.15 RXWPC",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
  hard_fault_vector(r);
  put_split_loop(r, block_2, str_r1_r0);
  REQUIRE(r.target->mem().write(sau_rnr, 4, 0));
  REQUIRE(r.target->mem().write(sau_rbar, 4, block_3 + 0x100));
  REQUIRE(r.target->mem().write(sau_rlar, 4, (block_3 + 0x100) | 1u));
  REQUIRE(r.target->mem().write(sau_rnr, 4, 1));
  REQUIRE(r.target->mem().write(sau_rbar, 4, block_2));
  REQUIRE(r.target->mem().write(sau_ctrl, 4, sau_enable));
  set(r, "r0", sau_rlar);
  set(r, "r1", block_2 | 1u);
  auto const run = run_from(r, block_2, icount{2000}, icount{2000});
  expect_escalated_fetch_fault(r, run, block_2 + 8);
  CHECK((word(r, sfsr) & sfsr_invtran) != 0);
}

TEST_CASE_TEMPLATE(
    "a Secure IRQ handler that makes the Non-secure loop's window of a split page Secure faults "
    "its "
    "next cached fetch after the return, RM0456 5.4.2",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true, {.tzen = true}, popcorn::arch::fault_policy::enter_handler};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_mpcbb1});
  nonsecure_blocks(r);
  block_bits(r, block_1, false, true);
  std::uint32_t stack = block_1 + 0x1f0;
  REQUIRE(
      uc_reg_write(core::machine_internals::engine(*r.target), UC_ARM_REG_MSP_NS, &stack)
      == UC_ERR_OK);
  hard_fault_vector(r);
  constexpr address irq_handler = handler_at + 0x80;
  auto const        seccfgr0    = r.address_of("GTZC1_MPCBB1", "SECCFGR0");
  put_code(r, irq_handler, {0x4802, 0x4903, str_r1_r0, bx_lr, nop, nop});
  REQUIRE(r.target->mem().write(irq_handler + 12, 4, seccfgr0));
  REQUIRE(r.target->mem().write(irq_handler + 16, 4, r.peek("GTZC1_MPCBB1", "SECCFGR0") | 4u));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 16, 4, irq_handler | 1u));
  put_code(r, block_2, {adds_r3_1, 0xe7fd});
  set(r, "r3", 0);
  engine_secure(r, false);
  set(r, "pc", block_2 | 1u);
  auto const warm = r.target->run_slice({.max_instructions = icount{40}});
  REQUIRE_FALSE(warm.stopped.has_value());
  REQUIRE(get(r, "r3") == 20);
  REQUIRE(r.target->mem().write(iser0, 4, 1));
  REQUIRE(r.target->mem().write(ispr0, 4, 1));
  auto const run = run_from(r, get(r, "pc") & ~1u, icount{200}, icount{200});
  CHECK(run.stopped.reason == popcorn::stop_reason::user);
  CHECK(get(r, "pc") == hard_handler + 2);
  CHECK((get(r, "xpsr") & 0x1ff) == 3);
  CHECK((word(r, hfsr) & hfsr_forced) != 0);
  CHECK((word(r, cfsr) & cfsr_ibuserr) != 0);
  CHECK(get(r, "r3") == 20);
}

TEST_CASE_TEMPLATE(
    "an MPCWM4 store that makes a BKPSRAM sub-region Non-secure holds for the next Secure load "
    "of a cached loop, RM0456 5.6.8",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(*r.target, {P::gtzc1_tzsc});
  REQUIRE(r.target->mem().write(backup_ns + 0x20, 4, 0x2020'2020));
  r.write("GTZC1_TZSC", "MPCWM4AR", 2u << 16 | 1u, secure_priv);
  put_code(r, loop_at, {0x3b01, 0x42a3, 0xd100, str_r1_r0, 0x682a, 0x2b00, 0xd1f8, bkpt});
  set(r, "r0", r.address_of("GTZC1_TZSC", "MPCWM4ACFGR"));
  set(r, "r1", r.bit("GTZC1_TZSC", "MPCWM4ACFGR", "SREN"));
  set(r, "r5", backup_s + 0x20);
  set(r, "r3", 100);
  set(r, "r4", 50);
  auto const run = run_from(r, loop_at, icount{2000}, icount{2000});
  CHECK(run.stopped.reason == popcorn::stop_reason::user);
  CHECK(get(r, "r3") == 0);
  CHECK(get(r, "r2") == 0);
  CHECK((r.peek("GTZC1_TZIC", "SR4") & r.bit("GTZC1_TZIC", "SR4", "BKPSRAMF")) != 0);
}

TEST_CASE("RM0481 2.2 and 5: a TZEN=1 STM32H573 builds a model for each GTZC unit, TZEN=0 none")
{
  for(auto const trustzone : {false, true})
  {
    CAPTURE(trustzone);
    rig const r{h573(), trustzone, "OTFDEC1"};
    for(std::string_view const name :
        {"GTZC1_TZSC", "GTZC1_TZIC", "GTZC1_MPCBB1", "GTZC1_MPCBB2", "GTZC1_MPCBB3"})
    {
      CAPTURE(name);
      CHECK((r.target->model(name) != nullptr) == trustzone);
    }
  }
}

TEST_CASE("gtzc_fields maps every TZSC SECCFGRx and TZIC IERx field of the H573, RM0481 Table 3")
{
  auto const            fields = stm32::gtzc_fields(h573(), stm32::h5_gtzc);
  std::set<std::string> unknown;
  for(auto const& f : fields)
  {
    if(f.target == stm32::gtzc_target::unknown)
    {
      unknown.insert(f.owner + "." + f.field);
    }
  }
  CHECK(unknown == std::set<std::string>{"GTZC1_TZIC.HDMICECIE", "GTZC1_TZSC.HDMICECSEC"});
  auto const named = [&](std::string_view owner, std::string_view field) {
    auto const found = std::ranges::find_if(
        fields, [&](stm32::gtzc_field const& f) { return f.owner == owner and f.field == field; });
    REQUIRE(found != fields.end());
    std::vector<std::string> names;
    for(auto const index : found->units)
    {
      names.push_back(h573().peripherals[index].name);
    }
    return names;
  };
  using names = std::vector<std::string>;
  CHECK(named("GTZC1_TZSC", "ADC12SEC") == names{"ADC1", "ADC2", "ADCC"});
  CHECK(named("GTZC1_TZIC", "ADC12IE") == names{"ADC1", "ADC2", "ADCC"});
  CHECK(named("GTZC1_TZSC", "UCPDSEC") == names{"UCPD1"});
  CHECK(named("GTZC1_TZSC", "LPUART1SEC") == names{"LPUART"});
  CHECK(named("GTZC1_TZSC", "DAC1SEC") == names{"DAC"});
  CHECK(named("GTZC1_TZSC", "I3C1SEC") == names{"I3C"});
  CHECK(named("GTZC1_TZSC", "OCTOSPI1SEC") == names{"OCTOSPI", "DLYBOS1"});
  CHECK(named("GTZC1_TZSC", "SDMMC1SEC") == names{"SDMMC1", "DLYBSD1"});
  CHECK(named("GTZC1_TZIC", "SDMMC2IE") == names{"SDMMC2", "DLYBSD2"});
  CHECK(named("GTZC1_TZSC", "ICACHESEC") == names{"ICACHE"});
  CHECK(named("GTZC1_TZSC", "DCMISEC") == names{"DCMI", "PSSI"});
  CHECK(named("GTZC1_TZIC", "FLASH_REGIE") == names{"FLASH"});
}

TEST_CASE(
    "every H573 peripheral with a Secure alias has a SEC rule, except the TrustZone-aware ones")
{
  std::set<std::size_t> ruled;
  for(auto const& f : stm32::gtzc_fields(h573(), stm32::h5_gtzc))
  {
    if(f.owner.ends_with("_TZSC"))
    {
      ruled.insert(f.units.begin(), f.units.end());
    }
  }
  std::set<std::string> unruled;
  for(auto const& [index, p] : std::views::enumerate(h573().peripherals))
  {
    auto const aliased =
        std::ranges::any_of(h573().peripherals, [&](popcorn::peripheral_desc const& a) {
          return a.alias_of == p.name;
        });
    if(aliased and not p.alias_of and not ruled.contains(static_cast<std::size_t>(index)))
    {
      unruled.insert(p.name);
    }
  }
  CHECK(
      unruled == std::set<std::string>{"EXTI",       "FLASH",        "GPDMA1",       "GPDMA2",
                                       "GPIOA",      "GPIOB",        "GPIOC",        "GPIOD",
                                       "GPIOE",      "GPIOF",        "GPIOG",        "GPIOH",
                                       "GPIOI",      "GTZC1_MPCBB1", "GTZC1_MPCBB2", "GTZC1_MPCBB3",
                                       "GTZC1_TZIC", "GTZC1_TZSC",   "OTFDEC1",      "PWR",
                                       "RCC",        "RTC",          "SBS",          "TAMP"});
}

TEST_CASE(
    "RM0481 5.4.3: a Non-secure write to a peripheral whose SEC bit names it under another name "
    "is refused and raises its TZIC flag")
{
  struct tie
  {
    std::string_view sec_reg;
    std::string_view sec;
    std::string_view peripheral;
    std::string_view reg;
    std::uint32_t    value;
    std::string_view flag_reg;
    std::string_view flag;
  };
  for(auto const& one : std::initializer_list<tie>{
          {"SECCFGR3", "ADC12SEC",    "ADC1",    "IER",     0x1,         "SR3", "ADC12F"   },
          {"SECCFGR3", "ADC12SEC",    "ADC2",    "IER",     0x1,         "SR3", "ADC12F"   },
          {"SECCFGR3", "ADC12SEC",    "ADCC",    "ADC_CCR", 0x0040'0000, "SR3", "ADC12F"   },
          {"SECCFGR2", "UCPDSEC",     "UCPD1",   "CFGR1",   0x1,         "SR2", "UCPDF"    },
          {"SECCFGR2", "LPUART1SEC",  "LPUART",  "BRR",     0x300,       "SR2", "LPUART1F" },
          {"SECCFGR1", "DAC1SEC",     "DAC",     "DHR12R1", 0x1,         "SR1", "DAC1F"    },
          {"SECCFGR1", "I3C1SEC",     "I3C",     "CFGR",    0x1,         "SR1", "I3C1F"    },
          {"SECCFGR3", "OCTOSPI1SEC", "OCTOSPI", "DCR1",    0x1,         "SR3", "OCTOSPI1F"},
          {"SECCFGR3", "ICACHESEC",   "ICACHE",  "IER",     0x2,         "SR3", "ICACHEF"  },
          {"SECCFGR3", "SDMMC1SEC",   "DLYBSD1", "CR",      0x1,         "SR3", "SDMMC1F"  },
          {"SECCFGR3", "SDMMC2SEC",   "DLYBSD2", "CR",      0x1,         "SR3", "SDMMC2F"  },
          {"SECCFGR3", "OCTOSPI1SEC", "DLYBOS1", "CR",      0x1,         "SR3", "OCTOSPI1F"},
  })
  {
    std::string const name{one.peripheral};
    CAPTURE(name);
    rig const r{h573(), true, "OTFDEC1"};
    popcorn::testing::enable_clocks(
        *r.target, {
                       {"AHB1ENR",  "TZSC1EN"   },
                       {"AHB2ENR",  "ADC12EN"   },
                       {"AHB2ENR",  "DAC12EN"   },
                       {"AHB4ENR",  "OCTOSPI1EN"},
                       {"AHB4ENR",  "SDMMC1EN"  },
                       {"AHB4ENR",  "SDMMC2EN"  },
                       {"APB1LENR", "I3C1EN"    },
                       {"APB1HENR", "UCPDEN"    },
                       {"APB3ENR",  "LPUART1EN" }
    });
    auto const before = r.peek(one.peripheral, one.reg);
    r.write(
        "GTZC1_TZSC", one.sec_reg, bit("GTZC1_TZSC", one.sec_reg, one.sec, h573()), secure_priv);
    r.write(one.peripheral, one.reg, one.value, nonsecure_priv);
    CHECK(r.peek(one.peripheral, one.reg) == before);
    CHECK(r.read(one.peripheral, one.reg, nonsecure_priv) == 0);
    CHECK(r.peek("GTZC1_TZIC", one.flag_reg) == bit("GTZC1_TZIC", one.flag_reg, one.flag, h573()));
    r.write(one.peripheral, one.reg, one.value, secure_priv);
    CHECK(r.peek(one.peripheral, one.reg) != before);
  }
}

TEST_CASE("RM0481 2.3: the Secure LPUART window at 0x54002400 reaches the LPUART registers")
{
  rig const r{h573(), true, "OTFDEC1"};
  popcorn::testing::enable_clocks(
      *r.target, {
                     {"APB3ENR", "LPUART1EN"}
  });
  REQUIRE(r.bus->services().write(0x5400'240cu, 4, 0x300, secure_priv).has_value());
  CHECK(r.peek("LPUART", "BRR") == 0x300);
}

auto u575_bit_band() -> popcorn::part_description const&
{
  static auto const made = [] {
    auto desc = u575();
    desc.regions.push_back({
        .name       = "BB_SRAM",
        .start      = 0x2200'0000,
        .size       = 0x0200'0000,
        .kind       = popcorn::region_kind::bit_band,
        .acc        = {.read = true, .write = true, .execute = false},
        .secure     = false,
        .physical   = 0x2000'0000,
        .controller = std::nullopt,
        .content    = std::nullopt,
        .fill       = std::nullopt
    });
    return desc;
  }();
  return made;
}

TEST_CASE("the GTZC memory windows leave out a bit_band region, the target SRAM stays checked")
{
  rig const   r{u575_bit_band(), true, "LPGPIO1"};
  auto* const firewall = dynamic_cast<periph::bus_firewall*>(r.target->model("GTZC1_TZSC"));
  REQUIRE(firewall != nullptr);
  CHECK(
      firewall->check_memory(0x2000'0000, 4, nonsecure_priv, popcorn::arch::memory_op::read)
      == periph::bus_verdict::read_zero_write_ignore);
  CHECK(
      firewall->check_memory(0x2200'0000, 4, nonsecure_priv, popcorn::arch::memory_op::read)
      == periph::bus_verdict::allow);
  REQUIRE(r.bus->services().write(0x2000'0000, 4, 1, secure_priv).has_value());
  CHECK(r.bus->services().read(0x2200'0000, 4, nonsecure_priv) == 0u);
  CHECK(r.bus->services().read(0x2200'0000, 4, secure_priv) == 1u);
}

TEST_CASE("gap_extent spans from the nearest window below to the byte before the nearest above")
{
  struct window
  {
    address       start;
    std::uint32_t size;
  };
  auto const ascending = std::array<window, 2>{
      window{0x1000, 0x1000},
      window{0x4000, 0x1000}
  };
  auto const descending = std::array<window, 2>{
      window{0x4000, 0x1000},
      window{0x1000, 0x1000}
  };
  for(auto const& windows : {ascending, descending})
  {
    auto const between = stm32::gap_extent(windows, 0x3000);
    CHECK(between.first == 0x2000);
    CHECK(between.last == 0x3fff);
    auto const at_end = stm32::gap_extent(windows, 0x2000);
    CHECK(at_end.first == 0x2000);
    CHECK(at_end.last == 0x3fff);
    auto const before = stm32::gap_extent(windows, 0x100);
    CHECK(before.first == 0);
    CHECK(before.last == 0xfff);
    auto const after = stm32::gap_extent(windows, 0x9000);
    CHECK(after.first == 0x5000);
    CHECK(after.last == 0xffff'ffff);
  }
  auto const top = std::array<window, 1>{
      window{0xffff'0000, 0x1'0000}
  };
  auto const below = stm32::gap_extent(top, 0x1000);
  CHECK(below.first == 0);
  CHECK(below.last == 0xfffe'ffff);
}
}

namespace
{
constexpr address view_base = 0x6000'0000;

class viewer final : public popcorn::testing::inert_model
{
public:
  explicit viewer(periph::model_context& ctx)
      : window{&ctx.declare_window(
            {.name       = "VIEW",
             .start      = view_base,
             .size       = 0x1'0000,
             .executable = true,
             .data_view  = true})}
  {}

  core::device_window* window;
};
}

TEST_CASE("popcorn composes a data view with the tzsc verdict on a TrustZone U575")
{
  viewer*   made = nullptr;
  rig const r{
      u575(),
      true,
      "LPGPIO1",
      {"CRC", [&made](periph::model_context& ctx, popcorn::peripheral_desc const&) {
         auto model = std::make_shared<viewer>(ctx);
         made       = model.get();
         return model;
       }}
  };
  REQUIRE(made != nullptr);
  auto& run = core::machine_internals::run(*r.target);
  REQUIRE(run.chain.has_value());
  CHECK(
      run.chain->members().front()
      == dynamic_cast<periph::bus_firewall*>(r.target->model("GTZC1_TZSC")));
  CHECK(
      run.peripheral_firewall
      == dynamic_cast<periph::bus_firewall*>(r.target->model("GTZC1_TZSC")));
  CHECK(run.memory_filter);
  popcorn::testing::enable_clocks(*r.target, {on_u575::gtzc1_mpcbb1});
  REQUIRE(r.target->mem().write(view_base + 0x40, 4, 0xaaaa'aaaa));
  REQUIRE(r.target->mem().write(view_base + 0x80, 4, 0xbbbb'bbbb));
  REQUIRE(r.target->mem().write(sram1 + 0x800, 4, 0x1234'5678));
  made->window->set_state({.mode = core::window_mode::open});
  core::memory_grant grant{};
  auto&              services = r.bus->services();
  CHECK(services.read(view_base + 0x40, 4, {.by = initiator::dma}, grant).value() == 0xaaaa'aaaa);
  made->window->set_load_view(0x40, 4, core::load_view::zero);
  for(bool const nonsecure : {false, true})
  {
    CAPTURE(nonsecure);
    run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = nonsecure}, view_base + 0x40, 0);
    CHECK(get(r, "r2") == 0);
    run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = nonsecure}, view_base + 0x80, 0);
    CHECK(get(r, "r2") == 0xbbbb'bbbb);
    CHECK(
        services.read(view_base + 0x40, 4, {.by = initiator::dma, .secure = not nonsecure}).value()
        == 0);
  }
  run_cpu(r, {.insn = ldr_r2_r0, .nonsecure = true}, sram1 + 0x800, 0);
  CHECK(get(r, "r2") == 0);
  run_cpu(r, {.insn = ldr_r2_r0}, sram1 + 0x800, 0);
  CHECK(get(r, "r2") == 0x1234'5678);
  CHECK(services.read(view_base + 0x40, 4, {.by = initiator::dma}, grant).value() == 0);
  made->window->set_load_view(0x40, 4, core::load_view::normal);
  CHECK(services.read(view_base + 0x40, 4, {.by = initiator::dma}, grant).value() == 0xaaaa'aaaa);
  made->window->set_load_view(0, 0x10, core::load_view::zero);
  REQUIRE(r.target->mem().write(view_base, 2, 0x2205));
  REQUIRE(r.target->mem().write(view_base + 2, 2, bkpt));
  for(bool const nonsecure : {false, true})
  {
    CAPTURE(nonsecure);
    enter_state(r, nonsecure);
    set(r, "r2", 0);
    set(r, "pc", view_base | 1u);
    auto const result = r.target->run_slice({.max_instructions = icount{2}});
    REQUIRE(result.stopped.has_value());
    CHECK(result.stopped->reason == popcorn::stop_reason::user);
    CHECK(get(r, "r2") == 5);
    enter_state(r, false);
  }
  REQUIRE(r.target->mem().write(view_base + 8, 4, 0xdddd'dddd));
  for(int cycle = 0; cycle < 3; ++cycle)
  {
    CAPTURE(cycle);
    made->window->set_state({});
    block_bits(r, code_at, true, true);
    REQUIRE(r.target->mem().write(code_at, 2, ldr_r2_r0));
    REQUIRE(r.target->mem().write(code_at + 2, 2, bkpt));
    set(r, "r0", view_base + 8);
    set(r, "pc", code_at | 1u);
    auto const closed = r.target->run_slice({.max_instructions = icount{2}});
    REQUIRE(closed.stopped.has_value());
    CHECK(closed.stopped->reason == popcorn::stop_reason::fault);
    made->window->set_state({.mode = core::window_mode::open});
    run_cpu(r, {.insn = ldr_r2_r0}, view_base + 8, 0);
    CHECK(get(r, "r2") == 0);
  }
}

namespace
{
constexpr address mpcwm_base  = 0x6000'0000;
constexpr address other_base  = 0x6001'0000;
constexpr address viewed_base = 0x6002'0000;
constexpr address routed_base = 0x6003'0000;

class windower final : public popcorn::testing::inert_model
{
public:
  windower(periph::model_context& ctx, bool viewed, bool routed)
  {
    for(auto const& [name, start, view] : {
            std::tuple{"BKPSRAM_W", mpcwm_base,  false},
            std::tuple{"OTHER",     other_base,  false},
            std::tuple{"BKPSRAM_V", viewed_base, true },
    })
    {
      if(view and not viewed)
      {
        continue;
      }
      windows.push_back(&ctx.declare_window(
          {.name = name, .start = start, .size = 0x1'0000, .executable = true, .data_view = view}));
    }
    if(routed)
    {
      windows.push_back(&ctx.declare_window(
          {.name  = "BKPSRAM_R",
           .start = routed_base,
           .size  = 0x1'0000,
           .store = core::window_store::routed}));
    }
  }

  auto on_memory_write(
      popcorn::region_desc const&,
      address addr,
      std::uint8_t,
      std::uint32_t,
      periph::access_ctx) -> std::expected<void, popcorn::bus_error> override
  {
    stores.push_back(addr);
    return {};
  }

  void load(std::span<std::byte const>) override
  {
    ++restores;
    for(auto* const window : windows)
    {
      window->set_state({.mode = core::window_mode::open});
    }
  }

  auto on_window_load(core::device_window&, address addr, std::uint8_t, periph::access_ctx)
      -> std::optional<std::uint64_t> override
  {
    calls.push_back(addr);
    return value;
  }

  void on_memory_read(popcorn::region_desc const&, address, std::uint8_t, periph::access_ctx ctx)
      override
  {
    reads.push_back(ctx);
  }

  std::vector<core::device_window*> windows;
  std::vector<periph::access_ctx>   reads;
  std::vector<address>              calls;
  std::vector<address>              stores;
  int                               restores{};
  std::uint64_t                     value{0x77};
};

struct window_rig
{
  bool                        viewed{};
  bool                        routed{};
  popcorn::arch::fault_policy faults{popcorn::arch::fault_policy::stop};
  bool                        resets{true};
  windower*                   made = nullptr;
  rig                         r{
      u575(),
      true,
      "LPGPIO1",
      {"CRC",
        [this](periph::model_context& ctx, popcorn::peripheral_desc const&) {
         auto model = std::make_shared<windower>(ctx, viewed, routed);
         made       = model.get();
         return model;
       }},
      faults,
      resets
  };

  explicit window_rig(
      bool                        with_view   = false,
      bool                        with_routed = false,
      popcorn::arch::fault_policy policy      = popcorn::arch::fault_policy::stop,
      bool                        with_reset  = true)
      : viewed{with_view}, routed{with_routed}, faults{policy}, resets{with_reset}
  {
    REQUIRE(made != nullptr);
    if(not resets)
    {
      return;
    }
    popcorn::testing::enable_clocks(*r.target, {on_u575::gtzc1_tzic, on_u575::gtzc1_tzsc});
    for(auto* const window : made->windows)
    {
      window->set_state({.mode = core::window_mode::open});
    }
  }

  [[nodiscard]] auto flag() const -> bool
  {
    return (r.peek("GTZC1_TZIC", "SR4") & r.bit("GTZC1_TZIC", "SR4", "BKPSRAMF")) != 0;
  }

  void sub_region(std::uint32_t first, std::uint32_t length) const
  {
    r.write("GTZC1_TZSC", "MPCWM4AR", length << 16 | first, secure_priv);
    r.write("GTZC1_TZSC", "MPCWM4ACFGR", r.bit("GTZC1_TZSC", "MPCWM4ACFGR", "SREN"), secure_priv);
  }

  [[nodiscard]] auto cpu(std::uint16_t insn, bool nonsecure, address at, std::uint32_t value) const
      -> popcorn::stop
  {
    block_bits(r, code_at, not nonsecure, true);
    enter_state(r, nonsecure);
    REQUIRE(r.target->mem().write(code_at, 2, insn));
    REQUIRE(r.target->mem().write(code_at + 2, 2, bkpt));
    set(r, "r0", at);
    set(r, "r1", value);
    set(r, "r2", 0xdead'beef);
    set(r, "pc", code_at | 1u);
    auto const result = r.target->run_slice({.max_instructions = icount{2}});
    enter_state(r, false);
    REQUIRE(result.stopped.has_value());
    return *result.stopped;
  }
};
}

TEST_CASE(
    "popcorn applies MPCWM4 to a window named BKPSRAM_W on a TrustZone U575, sub-region offsets "
    "from the window start, and no verdict to a window under another name")
{
  window_rig f;
  auto&      r   = f.r;
  auto&      bus = r.bus->services();
  REQUIRE(r.target->mem().write(mpcwm_base + 0x20, 4, 0x2020'2020));
  REQUIRE(r.target->mem().write(mpcwm_base + 0x60, 4, 0x6060'6060));
  REQUIRE(r.target->mem().write(other_base + 0x20, 4, 0x0e0e'0e0e));
  CHECK(f.cpu(ldr_r2_r0, true, mpcwm_base + 0x20, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0);
  CHECK(f.flag());
  clear_events(r);
  CHECK(
      f.cpu(str_r1_r0, true, mpcwm_base + 0x20, 0x5555'5555).reason == popcorn::stop_reason::user);
  CHECK(r.target->mem().read(mpcwm_base + 0x20, 4).value() == 0x2020'2020);
  CHECK(f.flag());
  clear_events(r);
  CHECK(bus.read(mpcwm_base + 0x20, 4, {.by = initiator::dma, .secure = false}) == 0u);
  CHECK(f.cpu(ldr_r2_r0, false, mpcwm_base + 0x20, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0x2020'2020);
  CHECK(f.cpu(ldr_r2_r0, true, other_base + 0x20, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0x0e0e'0e0e);
  CHECK(bus.read(other_base + 0x20, 4, {.by = initiator::dma, .secure = false}) == 0x0e0e'0e0eu);
  clear_events(r);

  f.sub_region(1, 2);
  CHECK(f.cpu(ldr_r2_r0, true, mpcwm_base + 0x20, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0x2020'2020);
  CHECK(f.cpu(ldr_r2_r0, true, mpcwm_base + 0x60, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0);
  CHECK(f.flag());
  clear_events(r);
  CHECK(bus.read(mpcwm_base + 0x20, 4, {.by = initiator::dma, .secure = false}) == 0x2020'2020u);
  CHECK(bus.read(mpcwm_base + 0x60, 4, {.by = initiator::dma, .secure = false}) == 0u);
}

TEST_CASE(
    "popcorn clips a DMA grant of an MPCWM4 window to its 32-byte unit and drops it at a gate "
    "change on a TrustZone U575")
{
  window_rig f;
  auto&      r   = f.r;
  auto&      bus = r.bus->services();
  REQUIRE(r.target->mem().write(mpcwm_base + 0x24, 4, 0x2424'2424));
  REQUIRE(r.target->mem().write(mpcwm_base + 0x64, 4, 0x6464'6464));
  f.sub_region(1, 2);
  core::memory_grant grant{};
  auto const         dma_ns = bus_attrs{.by = initiator::dma, .secure = false};
  CHECK(bus.read(mpcwm_base + 0x24, 4, dma_ns, grant).value() == 0x2424'2424);
  CHECK(grant.first == mpcwm_base + 0x20);
  CHECK(grant.last == mpcwm_base + 0x3f);
  f.made->windows[0]->set_state({});
  CHECK(bus.read(mpcwm_base + 0x24, 4, dma_ns, grant).error() == popcorn::bus_error::unmapped);
  CHECK_FALSE(f.flag());
  f.made->windows[0]->set_state({.mode = core::window_mode::open});
  CHECK(bus.read(mpcwm_base + 0x24, 4, dma_ns, grant).value() == 0x2424'2424);
  CHECK_FALSE(f.flag());
  CHECK(bus.read(mpcwm_base + 0x64, 4, dma_ns, grant).value() == 0);
  CHECK(f.flag());
}

TEST_CASE(
    "popcorn faults a Non-secure CPU fetch of a Secure MPCWM4 window and runs a Secure one on a "
    "TrustZone U575")
{
  window_rig f;
  auto&      r = f.r;
  REQUIRE(r.target->mem().write(mpcwm_base, 2, 0x2205));
  REQUIRE(r.target->mem().write(mpcwm_base + 2, 2, bkpt));
  for(bool const nonsecure : {false, true})
  {
    CAPTURE(nonsecure);
    enter_state(r, nonsecure);
    set(r, "r2", 0);
    set(r, "pc", mpcwm_base | 1u);
    auto const result = r.target->run_slice({.max_instructions = icount{2}});
    enter_state(r, false);
    REQUIRE(result.stopped.has_value());
    CHECK(
        result.stopped->reason
        == (nonsecure ? popcorn::stop_reason::fault : popcorn::stop_reason::user));
    CHECK(get(r, "r2") == (nonsecure ? 0 : 5));
    if(nonsecure)
    {
      REQUIRE(result.stopped->fault.has_value());
      CHECK(result.stopped->fault->kind == popcorn::fault_kind::bus);
      CHECK(result.stopped->fault->status == cfsr_ibuserr);
      CHECK(result.stopped->fault->detail == 0x4000'0000);
      CHECK(result.stopped->where.pc == mpcwm_base);
    }
  }
  SUBCASE("a Secure fetch of a Non-secure sub-region, open, closed and outside the extent")
  {
    f.sub_region(0, 1);
    clear_events(r);
    auto const states = std::to_array<std::pair<core::window_state, bool>>({
        {{.mode = core::window_mode::open},                                  true },
        {{},                                                                 false},
        {{.mode = core::window_mode::open, .first = 0x1000, .size = 0x1000}, false},
    });
    for(auto const& [state, flagged] : states)
    {
      CAPTURE(state.size);
      f.made->windows[0]->set_state(state);
      set(r, "r2", 0);
      set(r, "pc", mpcwm_base | 1u);
      auto const result = r.target->run_slice({.max_instructions = icount{2}});
      REQUIRE(result.stopped.has_value());
      CHECK(result.stopped->reason == popcorn::stop_reason::fault);
      CHECK(f.flag() == flagged);
      clear_events(r);
    }
  }
}

TEST_CASE(
    "silicon (RM0456 5.4.2) takes a fetch tzsc refuses on a window as a BusFault escalated to "
    "HardFault, under enter_handler on a TrustZone U575")
{
  window_rig f{false, false, popcorn::arch::fault_policy::enter_handler};
  auto&      r = f.r;
  f.sub_region(0, 1);
  clear_events(r);
  REQUIRE(r.target->mem().write(mpcwm_base, 2, 0x2205));
  REQUIRE(r.target->mem().write(mpcwm_base + 2, 2, bkpt));
  put_code(r, handler_at, {bkpt});
  REQUIRE(r.target->mem().write(vectors_at, 4, stack_top));
  REQUIRE(r.target->mem().write(vectors_at + 4 * 3, 4, handler_at | 1u));
  REQUIRE(r.target->mem().write(vtor, 4, vectors_at));
  set(r, "msp", stack_top);
  set(r, "r2", 0);
  auto const run = run_from(r, mpcwm_base, icount{8}, icount{8});
  CHECK(run.stopped.reason == popcorn::stop_reason::user);
  CHECK(get(r, "pc") == handler_at + 2);
  CHECK((get(r, "xpsr") & 0x1ff) == 3);
  CHECK((word(r, hfsr) & hfsr_forced) != 0);
  CHECK((word(r, cfsr) & cfsr_ibuserr) != 0);
  CHECK(get(r, "r2") == 0);
  CHECK(f.flag());
}

TEST_CASE(
    "popcorn asks tzsc about a Non-secure CPU store to a Secure routed MPCWM4 window before the "
    "route, as about a DMA store, on a TrustZone U575")
{
  window_rig f{false, true};
  auto&      r      = f.r;
  auto&      bus    = r.bus->services();
  auto const dma_ns = bus_attrs{.by = initiator::dma, .secure = false};
  auto const dma_s  = bus_attrs{.by = initiator::dma, .secure = true};
  int        hits   = 0;
  auto const watch  = r.target->add_watch(
      routed_base + 0x40, 8, core::watch_kind::write, [&hits](core::watch_hit const&) {
        ++hits;
        return core::watch_action::resume;
      });
  CHECK(
      f.cpu(str_r1_r0, true, routed_base + 0x40, 0x5555'5555).reason == popcorn::stop_reason::user);
  CHECK(f.made->stores.empty());
  CHECK(hits == 1);
  CHECK(f.flag());
  clear_events(r);
  CHECK(bus.write(routed_base + 0x44, 4, 0x6666, dma_ns).has_value());
  CHECK(f.made->stores.empty());
  CHECK(hits == 2);
  CHECK(f.flag());
  clear_events(r);
  CHECK(
      f.cpu(str_r1_r0, false, routed_base + 0x40, 0x5555'5555).reason
      == popcorn::stop_reason::user);
  CHECK(hits == 3);
  CHECK(bus.write(routed_base + 0x44, 4, 0x6666, dma_s).has_value());
  CHECK(hits == 4);
  CHECK(f.made->stores == std::vector<address>{routed_base + 0x40, routed_base + 0x44});
  CHECK_FALSE(f.flag());
}

TEST_CASE(
    "popcorn drops an unprivileged Secure CPU store to a privileged routed MPCWM4 window as an "
    "unprivileged Secure DMA store, with no TZIC event, on a TrustZone U575")
{
  window_rig f{false, true};
  auto&      r     = f.r;
  auto&      bus   = r.bus->services();
  int        hits  = 0;
  auto const watch = r.target->add_watch(
      routed_base + 0x40, 8, core::watch_kind::write, [&hits](core::watch_hit const&) {
        ++hits;
        return core::watch_action::resume;
      });
  run_cpu(r, {.insn = str_r1_r0, .unprivileged = true}, routed_base + 0x40, 0x5555'5555);
  CHECK(f.made->stores.empty());
  CHECK(hits == 1);
  CHECK(bus.write(
               routed_base + 0x44, 4, 0x6666,
               bus_attrs{.by = initiator::dma, .secure = true, .privileged = false})
            .has_value());
  CHECK(f.made->stores.empty());
  CHECK(hits == 2);
  CHECK_FALSE(f.flag());
  run_cpu(r, {.insn = str_r1_r0}, routed_base + 0x40, 0x5555'5555);
  CHECK(bus.write(routed_base + 0x44, 4, 0x6666, bus_attrs{.by = initiator::dma}).has_value());
  CHECK(f.made->stores == std::vector<address>{routed_base + 0x40, routed_base + 0x44});
  CHECK(hits == 4);
  CHECK_FALSE(f.flag());
}

TEST_CASE(
    "popcorn hands a window owner the core's security attribution and privilege for a CPU load "
    "of a watched range, Secure for a Secure load of a window declared Non-secure, on a "
    "TrustZone U575")
{
  window_rig f;
  auto&      r     = f.r;
  auto&      other = *f.made->windows[1];
  other.watch_loads(0x40, 0x10, true);
  CHECK(f.cpu(ldr_r2_r0, false, other_base + 0x40, 0).reason == popcorn::stop_reason::user);
  REQUIRE(f.made->reads.size() == 1);
  CHECK(f.made->reads[0].by == initiator::cpu);
  CHECK(f.made->reads[0].secure);
  CHECK(f.made->reads[0].privileged);
  CHECK(f.cpu(ldr_r2_r0, true, other_base + 0x40, 0).reason == popcorn::stop_reason::user);
  REQUIRE(f.made->reads.size() == 2);
  CHECK_FALSE(f.made->reads[1].secure);
  CHECK(f.made->reads[1].privileged);
  run_cpu(r, {.insn = ldr_r2_r0, .unprivileged = true}, other_base + 0x40, 0);
  REQUIRE(f.made->reads.size() == 3);
  CHECK(f.made->reads[2].secure);
  CHECK_FALSE(f.made->reads[2].privileged);
}

TEST_CASE(
    "popcorn faults a Non-secure CPU load or store of a closed or out-of-extent MPCWM4 window "
    "page where tzsc would read zero, with no TZIC event, on a TrustZone U575")
{
  window_rig f;
  auto&      r      = f.r;
  auto&      window = *f.made->windows[0];
  REQUIRE(r.target->mem().write(mpcwm_base + 0x40, 4, 0x4040'4040));
  REQUIRE(r.target->mem().write(mpcwm_base + 0x1040, 4, 0x4040'4040));
  SUBCASE("closed")
  {
    window.set_state({});
    CHECK(f.cpu(ldr_r2_r0, true, mpcwm_base + 0x40, 0).reason == popcorn::stop_reason::fault);
    CHECK(f.cpu(str_r1_r0, true, mpcwm_base + 0x40, 1).reason == popcorn::stop_reason::fault);
    CHECK_FALSE(f.flag());
  }
  SUBCASE("outside the extent")
  {
    window.set_state({.mode = core::window_mode::open, .first = 0, .size = 0x1000});
    CHECK(f.cpu(ldr_r2_r0, true, mpcwm_base + 0x1040, 0).reason == popcorn::stop_reason::fault);
    CHECK(f.cpu(str_r1_r0, true, mpcwm_base + 0x1040, 1).reason == popcorn::stop_reason::fault);
    CHECK_FALSE(f.flag());
    CHECK(f.cpu(ldr_r2_r0, true, mpcwm_base + 0x40, 0).reason == popcorn::stop_reason::user);
    CHECK(get(r, "r2") == 0);
    CHECK(f.flag());
  }
  CHECK(r.target->mem().read(mpcwm_base + 0x40, 4).value() == 0x4040'4040);
  CHECK(r.target->mem().read(mpcwm_base + 0x1040, 4).value() == 0x4040'4040);
}

TEST_CASE(
    "popcorn applies MPCWM4 to a window restored into a fresh U575 with no reset, the owner "
    "reopening it in load() and tzsc reading windows() at its first call")
{
  window_rig f;
  REQUIRE(f.r.target->mem().write(mpcwm_base + 0x20, 4, 0x2020'2020));
  auto const saved =
      core::snapshot{core::decode_snapshot(core::encode_snapshot(f.r.target->snapshot().data()))};
  window_rig fresh{false, false, popcorn::arch::fault_policy::stop, false};
  CHECK(fresh.made->windows[0]->state().mode == core::window_mode::closed);
  fresh.r.target->restore(saved);
  CHECK(fresh.made->restores == 1);
  CHECK(fresh.made->windows[0]->state().mode == core::window_mode::open);
  auto& r = fresh.r;
  CHECK(fresh.cpu(ldr_r2_r0, true, mpcwm_base + 0x20, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0);
  CHECK(fresh.flag());
  clear_events(r);
  CHECK(
      r.bus->services().read(mpcwm_base + 0x20, 4, {.by = initiator::dma, .secure = false}) == 0u);
  CHECK(fresh.flag());
  clear_events(r);
  CHECK(fresh.cpu(ldr_r2_r0, false, mpcwm_base + 0x20, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0x2020'2020);
  CHECK_FALSE(fresh.flag());
}

TEST_CASE(
    "silicon refuses a Non-secure load of a Secure MPCWM4 window before its data view, MPCWM1 "
    "before OTFDEC in RM0481 Figure 1, so the owner sees no call, on a TrustZone U575")
{
  window_rig f{true};
  auto&      r   = f.r;
  auto&      bus = r.bus->services();
  f.made->windows[2]->set_load_view(0x40, 4, core::load_view::notify);
  CHECK(f.cpu(ldr_r2_r0, true, viewed_base + 0x40, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0);
  CHECK(bus.read(viewed_base + 0x40, 4, {.by = initiator::dma, .secure = false}) == 0u);
  CHECK(f.made->calls.empty());
  CHECK(f.flag());
  CHECK(f.cpu(ldr_r2_r0, false, viewed_base + 0x40, 0).reason == popcorn::stop_reason::user);
  CHECK(get(r, "r2") == 0x77);
  CHECK(bus.read(viewed_base + 0x40, 4, {.by = initiator::dma, .secure = true}) == 0x77u);
  CHECK(f.made->calls.size() == 2);
}

TEST_CASE(
    "the RAMCFG firewall joins after the FLASH or GTZC one in description order, and the "
    "peripheral path asks GTZC directly, on U575, U585 and H573 with and without TrustZone")
{
  struct leg
  {
    popcorn::part_description const* part;
    bool                             trustzone;
  };
  for(auto const one : {
          leg{&u575(),                   false},
          leg{&popcorn::testing::u585(), true },
          leg{&h573(),                   true },
          leg{&h573(),                   false},
  })
  {
    CAPTURE(one.part->part);
    CAPTURE(one.trustzone);
    stm32::register_builtin_models();
    auto options = popcorn::testing::stm32_options();
    if(one.trustzone)
    {
      REQUIRE(stm32::configure_option_bytes(*one.part, {.tzen = true}, options).has_value());
    }
    auto const target =
        std::make_unique<core::machine>(*one.part, popcorn::arch::armv8m::factory(), options);
    REQUIRE(core::machine_internals::chained(*target));
    auto& chain = dynamic_cast<core::firewall_chain&>(*core::machine_internals::firewall(*target));
    REQUIRE(chain.members().size() == 2);
    CHECK(chain.members()[1] == dynamic_cast<periph::bus_firewall*>(target->model("RAMCFG")));
    CHECK_FALSE(chain.members()[1]->filters_peripherals());
    CHECK(chain.members()[1]->filters_memory());
    CHECK(chain.members()[0]->filters_memory());
    CHECK(chain.members()[0]->filters_peripherals() == one.trustzone);
    CHECK(
        core::machine_internals::peripheral_firewall(*target)
        == (one.trustzone ? chain.members()[0] : nullptr));
  }
}

TEST_CASE_TEMPLATE(
    "inferred: a Secure write through the Secure alias of a write-protected SRAM2 page faults as a "
    "Non-secure write to a Non-secure protected page does, and GTZC refuses a Non-secure write to "
    "a Secure protected page first",
    P,
    on_u575,
    on_h573)
{
  rig const r{P{}, true};
  popcorn::testing::enable_clocks(
      *r.target, {
                     P::gtzc1_mpcbb1, P::gtzc1_tzic, P::gtzc1_tzsc, {"AHB1ENR", "RAMCFGEN"}
  });
  address const sram2 =
      std::string_view{P::part().part}.starts_with("STM32U") ? 0x2003'0000 : 0x2004'0000;
  auto const        page  = [sram2](unsigned index) { return sram2 + index * 0x400u; };
  constexpr address alias = 0x1000'0000;
  r.write("GTZC1_MPCBB2", "SECCFGR0", ~(3u << 14), secure_priv);
  r.write("GTZC1_MPCBB2", "PRIVCFGR0", 0, secure_priv);
  for(auto const index : {4u, 5u, 6u, 7u})
  {
    REQUIRE(r.target->mem().write(page(index), 4, 0x1000 + index));
  }
  REQUIRE(r.target->mem().write(r.address_of("RAMCFG", "M2WPR1"), 4, 0xe0u));
  auto const tzic_flags = [&r] {
    std::uint32_t any = 0;
    for(auto const& reg : r.target->peripheral("GTZC1_TZIC").description().registers)
    {
      if(reg.name.starts_with("SR"))
      {
        any |= r.peek("GTZC1_TZIC", reg.name);
      }
    }
    return any;
  };
  auto const store = [&r](bool nonsecure, address at) {
    block_bits(r, code_at, not nonsecure, true);
    enter_state(r, nonsecure);
    REQUIRE(r.target->mem().write(code_at, 2, str_r1_r0));
    REQUIRE(r.target->mem().write(code_at + 2, 2, bkpt));
    set(r, "r0", at);
    set(r, "r1", 0xdead'beef);
    set(r, "pc", code_at | 1u);
    auto const result = r.target->run_slice({.max_instructions = icount{2}});
    enter_state(r, false);
    REQUIRE(result.stopped.has_value());
    return result.stopped->reason;
  };
  CHECK(store(false, page(5) + alias) == popcorn::stop_reason::fault);
  CHECK(store(false, page(4) + alias) == popcorn::stop_reason::user);
  CHECK(store(true, page(7)) == popcorn::stop_reason::fault);
  CHECK(tzic_flags() == 0);
  CHECK(store(true, page(6)) == popcorn::stop_reason::user);
  CHECK(tzic_flags() != 0);
  CHECK(r.target->mem().read(page(5), 4).value() == 0x1005);
  CHECK(r.target->mem().read(page(4), 4).value() == 0xdead'beef);
  CHECK(r.target->mem().read(page(6), 4).value() == 0x1006);
  CHECK(r.target->mem().read(page(7), 4).value() == 0x1007);
}
