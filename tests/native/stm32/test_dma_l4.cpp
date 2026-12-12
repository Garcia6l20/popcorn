#include "../support/inert_model.hpp"
#include "dma.hpp"
#include "dma_rows.hpp"
#include "dma_signal.hpp"
#include "stm32_fixture.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/core/log.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/periph/stm32/board.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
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
using popcorn::icount;
using popcorn::part_description;
using popcorn::reset_kind;
using popcorn::stop_reason;
using popcorn::testing::l476rc;
using popcorn::testing::stm32_fixture;

constexpr auto          firmware   = std::string_view{"l476_l4_dma_ll"};
constexpr address       dma1       = 0x4002'0000;
constexpr address       dma2       = 0x4002'0400;
constexpr address       isr        = 0x00;
constexpr address       ifcr       = 0x04;
constexpr address       cselr      = 0xA8;
constexpr address       source     = 0x2000'2000;
constexpr address       target     = 0x2000'2400;
constexpr std::uint32_t en         = 1u << 0;
constexpr std::uint32_t word_sizes = (2u << 8) | (2u << 10);
constexpr std::uint64_t cycle_ps   = 4'000'000'000'000 / 4'000'000 / 4;
constexpr std::uint64_t latency_ps = 4 * cycle_ps;
constexpr std::uint64_t memory_ps  = 6 * cycle_ps;
constexpr std::uint64_t apb_ps     = 5 * cycle_ps;

constexpr auto ccr(std::uint32_t ch) -> address
{
  return 0x08 + 20 * (ch - 1);
}

constexpr auto cndtr(std::uint32_t ch) -> address
{
  return ccr(ch) + 4;
}

class requester final : public popcorn::testing::inert_model, public stm32::dma_requester
{
public:
  requester(periph::model_context& ctx, std::vector<std::string> names)
      : ctx_{&ctx}, names_{std::move(names)}
  {
    for(auto const& name : names_)
    {
      signals_.emplace_back(ctx.peers, name);
    }
  }

  void at(std::uint64_t ps, std::string_view name, bool level)
  {
    auto const found = std::ranges::find(names_, name);
    REQUIRE(found != names_.end());
    ctx_->events.schedule_at(
        popcorn::vtime{ps}, static_cast<std::uint32_t>(found - names_.begin()), level ? 1 : 0,
        ctx_->clock);
  }

  void on_event(std::uint32_t kind, std::uint64_t payload) override
  {
    fired.push_back(ctx_->clock.time().ps);
    signals_[kind].set(payload != 0);
  }

  std::vector<std::string>   acks;
  std::vector<std::uint64_t> fired;
  std::size_t                calls{};
  bool                       drop_on_ack = true;

  void set(std::string_view name, bool level)
  {
    auto const found = std::ranges::find(names_, name);
    REQUIRE(found != names_.end());
    signals_[static_cast<std::size_t>(found - names_.begin())].set(level);
  }

  auto acknowledges(stm32::dma_controller const& by, std::uint32_t request) -> bool override
  {
    return std::ranges::any_of(signals_, [&](auto& signal) { return signal.carries(by, request); });
  }

  void acknowledged(stm32::dma_controller const& by, std::uint32_t request) override
  {
    ++calls;
    for(std::size_t index = 0; index < signals_.size(); ++index)
    {
      if(signals_[index].carries(by, request))
      {
        acks.push_back(names_[index]);
        if(drop_on_ack)
        {
          signals_[index].set(false);
        }
      }
    }
  }

  void transfer_completed(stm32::dma_controller const&, std::uint32_t) override
  {}
  void last_but_one(stm32::dma_controller const&, std::uint32_t) override
  {}
  void count_ended(stm32::dma_controller const&, std::uint32_t) override
  {}

  void reset(periph::register_file&, reset_kind) override
  {
    for(auto& one : signals_)
    {
      one.resolve();
    }
  }

private:
  periph::model_context*         ctx_;
  std::vector<std::string>       names_;
  std::vector<stm32::dma_signal> signals_;
};

struct table_row
{
  std::string_view instance;
  std::uint32_t    channel;
  std::uint32_t    code;
  std::string_view signal;
};

constexpr auto rm0351_requests = std::to_array<table_row>({
    {"DMA1", 1, 0, "adc1_dma"       },
    {"DMA1", 1, 4, "tim2_cc3_dma"   },
    {"DMA1", 1, 5, "tim17_cc1_dma"  },
    {"DMA1", 1, 5, "tim17_upd_dma"  },
    {"DMA1", 1, 6, "tim4_cc1_dma"   },
    {"DMA1", 2, 0, "adc2_dma"       },
    {"DMA1", 2, 1, "spi1_rx_dma"    },
    {"DMA1", 2, 2, "usart3_tx_dma"  },
    {"DMA1", 2, 3, "i2c3_tx_dma"    },
    {"DMA1", 2, 4, "tim2_upd_dma"   },
    {"DMA1", 2, 5, "tim3_cc3_dma"   },
    {"DMA1", 2, 7, "tim1_cc1_dma"   },
    {"DMA1", 3, 0, "adc3_dma"       },
    {"DMA1", 3, 1, "spi1_tx_dma"    },
    {"DMA1", 3, 2, "usart3_rx_dma"  },
    {"DMA1", 3, 3, "i2c3_rx_dma"    },
    {"DMA1", 3, 4, "tim16_cc1_dma"  },
    {"DMA1", 3, 4, "tim16_upd_dma"  },
    {"DMA1", 3, 5, "tim3_cc4_dma"   },
    {"DMA1", 3, 5, "tim3_upd_dma"   },
    {"DMA1", 3, 6, "tim6_upd_dma"   },
    {"DMA1", 3, 6, "dac1_ch1_dma"   },
    {"DMA1", 3, 7, "tim1_cc2_dma"   },
    {"DMA1", 4, 0, "dfsdm1_flt0_dma"},
    {"DMA1", 4, 1, "spi2_rx_dma"    },
    {"DMA1", 4, 2, "usart1_tx_dma"  },
    {"DMA1", 4, 3, "i2c2_tx_dma"    },
    {"DMA1", 4, 5, "tim7_upd_dma"   },
    {"DMA1", 4, 5, "dac1_ch2_dma"   },
    {"DMA1", 4, 6, "tim4_cc2_dma"   },
    {"DMA1", 4, 7, "tim1_cc4_dma"   },
    {"DMA1", 4, 7, "tim1_trg_dma"   },
    {"DMA1", 4, 7, "tim1_com_dma"   },
    {"DMA1", 5, 0, "dfsdm1_flt1_dma"},
    {"DMA1", 5, 1, "spi2_tx_dma"    },
    {"DMA1", 5, 2, "usart1_rx_dma"  },
    {"DMA1", 5, 3, "i2c2_rx_dma"    },
    {"DMA1", 5, 4, "tim2_cc1_dma"   },
    {"DMA1", 5, 5, "quadspi_dma"    },
    {"DMA1", 5, 6, "tim4_cc3_dma"   },
    {"DMA1", 5, 7, "tim15_cc1_dma"  },
    {"DMA1", 5, 7, "tim15_upd_dma"  },
    {"DMA1", 5, 7, "tim15_trg_dma"  },
    {"DMA1", 5, 7, "tim15_com_dma"  },
    {"DMA1", 6, 0, "dfsdm1_flt2_dma"},
    {"DMA1", 6, 1, "sai2_a_dma"     },
    {"DMA1", 6, 2, "usart2_rx_dma"  },
    {"DMA1", 6, 3, "i2c1_tx_dma"    },
    {"DMA1", 6, 4, "tim16_cc1_dma"  },
    {"DMA1", 6, 4, "tim16_upd_dma"  },
    {"DMA1", 6, 5, "tim3_cc1_dma"   },
    {"DMA1", 6, 5, "tim3_trg_dma"   },
    {"DMA1", 6, 7, "tim1_upd_dma"   },
    {"DMA1", 7, 0, "dfsdm1_flt3_dma"},
    {"DMA1", 7, 1, "sai2_b_dma"     },
    {"DMA1", 7, 2, "usart2_tx_dma"  },
    {"DMA1", 7, 3, "i2c1_rx_dma"    },
    {"DMA1", 7, 4, "tim2_cc2_dma"   },
    {"DMA1", 7, 4, "tim2_cc4_dma"   },
    {"DMA1", 7, 5, "tim17_cc1_dma"  },
    {"DMA1", 7, 5, "tim17_upd_dma"  },
    {"DMA1", 7, 6, "tim4_upd_dma"   },
    {"DMA1", 7, 7, "tim1_cc3_dma"   },
    {"DMA2", 1, 1, "sai1_a_dma"     },
    {"DMA2", 1, 2, "uart5_tx_dma"   },
    {"DMA2", 1, 3, "spi3_rx_dma"    },
    {"DMA2", 1, 4, "swpmi1_rx_dma"  },
    {"DMA2", 1, 5, "tim5_cc4_dma"   },
    {"DMA2", 1, 5, "tim5_trg_dma"   },
    {"DMA2", 1, 6, "aes_in_dma"     },
    {"DMA2", 1, 7, "tim8_cc3_dma"   },
    {"DMA2", 1, 7, "tim8_upd_dma"   },
    {"DMA2", 2, 1, "sai1_b_dma"     },
    {"DMA2", 2, 2, "uart5_rx_dma"   },
    {"DMA2", 2, 3, "spi3_tx_dma"    },
    {"DMA2", 2, 4, "swpmi1_tx_dma"  },
    {"DMA2", 2, 5, "tim5_cc3_dma"   },
    {"DMA2", 2, 5, "tim5_upd_dma"   },
    {"DMA2", 2, 6, "aes_out_dma"    },
    {"DMA2", 2, 7, "tim8_cc4_dma"   },
    {"DMA2", 2, 7, "tim8_trg_dma"   },
    {"DMA2", 2, 7, "tim8_com_dma"   },
    {"DMA2", 3, 0, "adc1_dma"       },
    {"DMA2", 3, 1, "sai2_a_dma"     },
    {"DMA2", 3, 2, "uart4_tx_dma"   },
    {"DMA2", 3, 4, "spi1_rx_dma"    },
    {"DMA2", 3, 6, "aes_out_dma"    },
    {"DMA2", 4, 0, "adc2_dma"       },
    {"DMA2", 4, 1, "sai2_b_dma"     },
    {"DMA2", 4, 3, "tim6_upd_dma"   },
    {"DMA2", 4, 3, "dac1_ch1_dma"   },
    {"DMA2", 4, 4, "spi1_tx_dma"    },
    {"DMA2", 4, 5, "tim5_cc2_dma"   },
    {"DMA2", 4, 7, "sdmmc1_dma"     },
    {"DMA2", 5, 0, "adc3_dma"       },
    {"DMA2", 5, 2, "uart4_rx_dma"   },
    {"DMA2", 5, 3, "tim7_upd_dma"   },
    {"DMA2", 5, 3, "dac1_ch2_dma"   },
    {"DMA2", 5, 5, "tim5_cc1_dma"   },
    {"DMA2", 5, 6, "aes_in_dma"     },
    {"DMA2", 5, 7, "sdmmc1_dma"     },
    {"DMA2", 6, 1, "sai1_a_dma"     },
    {"DMA2", 6, 2, "usart1_tx_dma"  },
    {"DMA2", 6, 4, "lpuart1_tx_dma" },
    {"DMA2", 6, 5, "i2c1_rx_dma"    },
    {"DMA2", 6, 7, "tim8_cc1_dma"   },
    {"DMA2", 7, 1, "sai1_b_dma"     },
    {"DMA2", 7, 2, "usart1_rx_dma"  },
    {"DMA2", 7, 3, "quadspi_dma"    },
    {"DMA2", 7, 4, "lpuart1_rx_dma" },
    {"DMA2", 7, 5, "i2c1_tx_dma"    },
    {"DMA2", 7, 7, "tim8_cc2_dma"   },
});

auto instance_of(std::string_view signal) -> std::string
{
  std::string out{signal.substr(0, signal.find('_'))};
  std::ranges::transform(out, out.begin(), [](char c) {
    return static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  });
  return out;
}

auto has_unit(part_description const& desc, std::string_view name) -> bool
{
  return std::ranges::any_of(
      desc.peripherals, [name](popcorn::peripheral_desc const& unit) { return unit.name == name; });
}

using names_by_unit = std::map<std::string, std::vector<std::string>>;

auto with_requesters(
    names_by_unit const&  by_unit,
    core::machine_options options = popcorn::testing::stm32_options()) -> core::machine_options
{
  for(auto const& [unit, names] : by_unit)
  {
    if(has_unit(l476rc(), unit))
    {
      options.models.emplace(
          unit,
          [names](periph::model_context& ctx, popcorn::peripheral_desc const&)
              -> std::shared_ptr<periph::model> {
            return std::make_shared<requester>(ctx, names);
          });
    }
  }
  return options;
}

auto all_requesters() -> names_by_unit
{
  names_by_unit out;
  for(auto const& row : rm0351_requests)
  {
    auto& names = out[instance_of(row.signal)];
    if(not std::ranges::contains(names, row.signal))
    {
      names.emplace_back(row.signal);
    }
  }
  return out;
}

auto parked(core::machine_options options = popcorn::testing::stm32_options()) -> stm32_fixture
{
  stm32_fixture f{l476rc(), firmware, std::move(options)};
  f.set("pc", popcorn::testing::sym(firmware, "idle"));
  return f;
}

auto read(stm32_fixture const& f, address at) -> std::uint32_t
{
  auto const value = f.target->mem().read(at, 4);
  REQUIRE(value.has_value());
  return static_cast<std::uint32_t>(*value);
}

void write(stm32_fixture const& f, address at, std::uint32_t value)
{
  REQUIRE(f.target->mem().write(at, 4, value).has_value());
}

auto now_ps(stm32_fixture const& f) -> std::uint64_t
{
  return f.target->virtual_clock().time().ps;
}

void idle_to(stm32_fixture const& f, std::uint64_t ps)
{
  f.set("pc", popcorn::testing::sym(firmware, "idle"));
  f.run_to_stop({.max_instructions = icount{10'000}, .until_time = popcorn::vtime{ps}});
}

void program(stm32_fixture const& f, address dma, std::uint32_t ch, std::uint32_t items)
{
  write(f, dma + ccr(ch), 0);
  write(f, dma + 0x10 + 20 * (ch - 1), source);
  write(f, dma + 0x14 + 20 * (ch - 1), target);
  write(f, dma + cndtr(ch), items);
  write(f, dma + ccr(ch), word_sizes | en);
}

void select(stm32_fixture const& f, address dma, std::uint32_t ch, std::uint32_t code)
{
  auto const shift = 4 * (ch - 1);
  write(f, dma + cselr, (read(f, dma + cselr) & ~(0xFu << shift)) | (code << shift));
}

auto peer(stm32_fixture const& f, std::string_view unit) -> requester&
{
  auto* const found = f.model_of<requester>(unit);
  REQUIRE(found != nullptr);
  return *found;
}

auto cpu_store(stm32_fixture const& f, std::uint16_t opcode, address at, std::uint32_t value)
    -> popcorn::stop
{
  constexpr address code = 0x2000'0100;
  REQUIRE(f.target->mem().write(code, 2, opcode).has_value());
  REQUIRE(f.target->mem().write(code + 2, 2, 0xbe00).has_value());
  f.set("r0", at);
  f.set("r1", value);
  f.set("pc", code | 1u);
  return f.run_to_stop({.max_instructions = icount{4}});
}

constexpr std::uint16_t strb = 0x7001;
constexpr std::uint16_t strh = 0x8001;
}

TEST_CASE(
    "RM0351 Tables 46 and 47: the DMA1 and DMA2 variants hold every request, channel and code")
{
  auto const listed = [](stm32::dma_l1l4_variant const& variant, std::string_view instance) {
    std::vector<std::tuple<std::string_view, std::uint32_t, std::uint32_t>> out;
    for(auto const& request : variant.requests)
    {
      out.emplace_back(request.signal, request.channel, request.code);
    }
    std::vector<std::tuple<std::string_view, std::uint32_t, std::uint32_t>> expected;
    for(auto const& row : rm0351_requests)
    {
      if(row.instance == instance)
      {
        expected.emplace_back(row.signal, row.channel, row.code);
      }
    }
    std::ranges::sort(out);
    std::ranges::sort(expected);
    CHECK(out == expected);
  };
  listed(stm32::l4_dma1, "DMA1");
  listed(stm32::l4_dma2, "DMA2");
  CHECK(stm32::l4_dma1.requests.size() == 63);
  CHECK(stm32::l4_dma2.requests.size() == 49);
  CHECK(stm32::l4_dma1.selection_register == "CSELR");
  CHECK(stm32::l1_dma1.selection_register.empty());
  CHECK(stm32::l1_dma2.selection_register.empty());
}

TEST_CASE(
    "RM0351 11.6.7: every request moves one item only while CSELR selects its code, the other "
    "codes of its channel move nothing")
{
  auto const                    f = parked(with_requesters(all_requesters()));
  std::vector<std::string_view> unrouted;
  std::size_t                   routed = 0;
  for(auto const& row : rm0351_requests)
  {
    auto const unit = instance_of(row.signal);
    if(not has_unit(l476rc(), unit))
    {
      unrouted.push_back(row.signal);
      continue;
    }
    CAPTURE(row.instance);
    CAPTURE(row.channel);
    CAPTURE(row.signal);
    auto const dma = row.instance == "DMA1" ? dma1 : dma2;
    auto&      p   = peer(f, unit);
    write(f, source, 0x5A00'0000u + row.channel);
    write(f, target, 0);
    write(f, dma + ifcr, 0x0FFF'FFFFu);
    select(f, dma, row.channel, (row.code + 1) % 16);
    program(f, dma, row.channel, 1);
    p.acks.clear();
    p.set(row.signal, true);
    idle_to(f, now_ps(f) + 3 * latency_ps);
    CHECK(read(f, dma + cndtr(row.channel)) == 1);
    CHECK(p.acks.empty());
    select(f, dma, row.channel, row.code);
    idle_to(f, now_ps(f) + 3 * latency_ps);
    CHECK(read(f, dma + cndtr(row.channel)) == 0);
    CHECK(read(f, target) == 0x5A00'0000u + row.channel);
    CHECK(p.acks == std::vector<std::string>{std::string{row.signal}});
    p.set(row.signal, false);
    write(f, dma + ccr(row.channel), 0);
    write(f, dma + cselr, 0);
    ++routed;
  }
  CHECK(routed == rm0351_requests.size() - 4);
  CHECK(
      unrouted
      == std::vector<std::string_view>{"aes_in_dma", "aes_out_dma", "aes_out_dma", "aes_in_dma"});
}

TEST_CASE(
    "RM0351 Table 47: SAI1_A on DMA2 channels 1 and 6 reaches both channels, each "
    "acknowledged with the signal's request")
{
  auto const f  = parked(with_requesters({
      {"SAI1", {"sai1_a_dma"}}
  }));
  auto&      p  = peer(f, "SAI1");
  p.drop_on_ack = false;
  write(f, source, 0x1234'5678u);
  select(f, dma2, 1, 1);
  select(f, dma2, 6, 1);
  program(f, dma2, 1, 1);
  program(f, dma2, 6, 1);
  p.set("sai1_a_dma", true);
  idle_to(f, now_ps(f) + 4 * latency_ps);
  CHECK(read(f, dma2 + cndtr(1)) == 0);
  CHECK(read(f, dma2 + cndtr(6)) == 0);
  CHECK(p.acks == std::vector<std::string>{"sai1_a_dma", "sai1_a_dma"});
  p.set("sai1_a_dma", false);
  select(f, dma2, 6, 2);
  program(f, dma2, 1, 1);
  program(f, dma2, 6, 1);
  p.set("sai1_a_dma", true);
  idle_to(f, now_ps(f) + 4 * latency_ps);
  CHECK(read(f, dma2 + cndtr(1)) == 0);
  CHECK(read(f, dma2 + cndtr(6)) == 1);
}

TEST_CASE("RM0351 Table 47: a requester on another request is never acknowledged by a beat")
{
  auto const f = parked(with_requesters({
      {"SAI1", {"sai1_a_dma"} },
      {"SPI3", {"spi3_rx_dma"}}
  }));
  auto&      p = peer(f, "SAI1");
  write(f, source, 0x1234'5678u);
  select(f, dma2, 1, 1);
  program(f, dma2, 1, 1);
  p.set("sai1_a_dma", true);
  idle_to(f, now_ps(f) + 4 * latency_ps);
  CHECK(read(f, dma2 + cndtr(1)) == 0);
  CHECK(p.acks == std::vector<std::string>{"sai1_a_dma"});
  CHECK(peer(f, "SPI3").calls == 0);
}

TEST_CASE("a held request with a number above 47, USART2_TX at 55, survives a snapshot restore")
{
  auto const f = parked(with_requesters({
      {"USART2", {"usart2_tx_dma"}}
  }));
  REQUIRE(stm32::l4_dma1.requests[55].signal == "usart2_tx_dma");
  auto& p       = peer(f, "USART2");
  p.drop_on_ack = false;
  write(f, source, 0x0BAD'F00Du);
  p.set("usart2_tx_dma", true);
  auto const saved = f.target->snapshot();
  f.target->reset(reset_kind::power_on);
  idle_to(f, now_ps(f) + 3 * latency_ps);
  f.target->restore(saved);
  select(f, dma1, 7, 2);
  program(f, dma1, 7, 1);
  idle_to(f, now_ps(f) + 3 * latency_ps);
  CHECK(read(f, dma1 + cndtr(7)) == 0);
  CHECK(read(f, target) == 0x0BAD'F00Du);
}

TEST_CASE(
    "RM0351 11.6: a firmware byte or halfword write to a DMA register warns once, raises under "
    "strict before the store, a debugger write passes, popcorn policy")
{
  {
    auto const f = parked();
    popcorn::testing::enable_clocks(
        *f.target, {
                       {"AHB1ENR", "DMA1EN"}
    });
    std::vector<core::log_record> logged;
    auto const                    sink =
        f.target->add_log_sink([&](core::log_record const& record) { logged.push_back(record); });
    REQUIRE(cpu_store(f, strb, dma1 + cselr, 0x2).reason == stop_reason::user);
    CHECK(read(f, dma1 + cselr) == 0x2u);
    REQUIRE(cpu_store(f, strh, dma1 + cndtr(1), 0x10).reason == stop_reason::user);
    REQUIRE(f.target->mem().write(dma1 + cselr, 1, 0x3).has_value());
    REQUIRE(logged.size() == 1);
    CHECK(logged[0].kind == core::log_kind::model_warning);
    CHECK(logged[0].reg == "CSELR");
    CHECK(read(f, dma1 + cndtr(1)) == 0x10u);
  }
  auto options               = popcorn::testing::stm32_options();
  options.strict_peripherals = true;
  auto const f               = parked(std::move(options));
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR", "DMA2EN"}
  });
  CHECK(f.target->mem().write(dma2 + cselr, 1, 0x1).has_value());
  CHECK(read(f, dma2 + cselr) == 0x1u);
  CHECK_THROWS_AS((void)cpu_store(f, strb, dma2 + cselr, 0x2), popcorn::model_error);
  CHECK(read(f, dma2 + cselr) == 0x1u);
  REQUIRE(cpu_store(f, 0x6001, dma2 + cselr, 0x2).reason == stop_reason::user);
  CHECK(read(f, dma2 + cselr) == 0x2u);
}

TEST_CASE(
    "the LL sequence copies memory to memory on DMA1 channel 1 and serves USART2_TX on "
    "channel 7 at code 2")
{
  stm32_fixture f{
      l476rc(), firmware, with_requesters({{"USART2", {"usart2_tx_dma"}}}
        )
  };
  REQUIRE(f.run_to_stop({.max_instructions = icount{100'000}}).reason == stop_reason::user);
  REQUIRE(f.log() == std::vector<std::uint32_t>{0x7, 0, 1, 1, 0x0200'0000u});
  auto& p       = peer(f, "USART2");
  p.drop_on_ack = false;
  p.set("usart2_tx_dma", true);
  REQUIRE(f.run_to_stop({.max_instructions = icount{100'000}}).reason == stop_reason::user);
  CHECK(f.log() == std::vector<std::uint32_t>{0x7, 0, 1, 1, 0x0200'0000u, 0, 1});
  CHECK(p.acks.size() == 4);
}

TEST_CASE("the L4 DMA rows serve DMA1 and DMA2, an L1 variant does not attach to the L4 layout")
{
  auto const f = parked();
  CHECK(f.model_of<stm32::dma_controller>("DMA1") != nullptr);
  CHECK(f.model_of<stm32::dma_controller>("DMA2") != nullptr);
  auto options = popcorn::testing::stm32_options();
  options.models.insert_or_assign("DMA2", stm32::dma_l1l4_factory(stm32::l1_dma2));
  CHECK_THROWS_AS((stm32_fixture{l476rc(), firmware, std::move(options)}), popcorn::config_error);
}

TEST_CASE("a held request moves items a whole number of latencies apart at any core period")
{
  for(auto const cpi : {1.5, 3.0})
  {
    CAPTURE(cpi);
    auto options  = with_requesters(all_requesters());
    options.cpi   = cpi;
    auto const f  = parked(std::move(options));
    auto&      p  = peer(f, "ADC1");
    p.drop_on_ack = false;
    write(f, source, 0x5A00'0000u);
    program(f, dma1, 1, 16);
    p.set("adc1_dma", true);
    auto const& units = f.target->description().peripherals;
    auto const  owner = static_cast<std::uint32_t>(
        std::ranges::find(units, std::string_view{"DMA1"}, &popcorn::peripheral_desc::name)
        - units.begin());
    std::vector<std::uint64_t> seen;
    for(int count = 0; count < 400 and seen.size() < 8; ++count)
    {
      for(auto const& event : f.target->snapshot().data().events.pending)
      {
        if(event.id.owner == owner and not std::ranges::contains(seen, event.due_ps))
        {
          seen.push_back(event.due_ps);
        }
      }
      idle_to(f, now_ps(f) + static_cast<std::uint64_t>(250'000 * cpi));
    }
    REQUIRE(seen.size() >= 8);
    for(std::size_t index = 1; index < seen.size(); ++index)
    {
      CAPTURE(index);
      CHECK(seen[index] > seen[index - 1]);
      CHECK((seen[index] - seen[0]) % memory_ps == 0);
    }
  }
}

namespace
{
constexpr std::uint32_t locked_ccr =
    (1u << 14) | (3u << 12) | (3u << 10) | (3u << 8) | (1u << 7) | (1u << 6) | (1u << 4);
constexpr std::uint32_t mem2mem  = 1u << 14;
constexpr std::uint32_t circ_bit = 1u << 5;
constexpr std::uint32_t teie     = 1u << 3;
constexpr std::uint32_t htie     = 1u << 2;
constexpr std::uint32_t tcie     = 1u << 1;
constexpr address       bad_read = 0x6000'0000;
}

TEST_CASE(
    "RM0351 11.6.3: MEM2MEM, PL, MSIZE, PSIZE, MINC, PINC and DIR ignore writes while EN is 1")
{
  auto const f = parked();
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    write(f, dma + ccr(1), word_sizes | en);
    auto const kept = read(f, dma + ccr(1));
    write(f, dma + ccr(1), en | locked_ccr);
    CHECK(read(f, dma + ccr(1)) == kept);
    write(f, dma + ccr(1), en | circ_bit | teie | htie | tcie);
    CHECK(read(f, dma + ccr(1)) == (kept | circ_bit | teie | htie | tcie));
    write(f, dma + ccr(1), kept & ~en);
    write(f, dma + ccr(1), locked_ccr);
    CHECK(read(f, dma + ccr(1)) == locked_ccr);
  }
}

TEST_CASE("RM0351 11.6.3, inferred: a write that clears EN leaves the locked fields as they were")
{
  auto const f = parked();
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    write(f, dma + ccr(1), word_sizes | en);
    auto const kept = read(f, dma + ccr(1));
    write(f, dma + ccr(1), 0);
    CHECK(read(f, dma + ccr(1)) == (kept & ~en));
    write(f, dma + ccr(1), kept | locked_ccr);
    write(f, dma + ccr(1), locked_ccr);
    CHECK(read(f, dma + ccr(1)) == locked_ccr);
  }
}

TEST_CASE("RM0351 11.4.7: EN cannot be set while TEIFx is set and takes effect once it is cleared")
{
  auto const f = parked();
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    write(f, dma + 0x10 + 20 * 0, bad_read);
    write(f, dma + 0x14 + 20 * 0, target);
    write(f, dma + cndtr(1), 1);
    write(f, dma + ccr(1), mem2mem | word_sizes | en);
    idle_to(f, now_ps(f) + 4 * latency_ps);
    REQUIRE((read(f, dma + isr) & (1u << 3)) != 0);
    REQUIRE((read(f, dma + ccr(1)) & en) == 0);
    write(f, dma + ccr(1), mem2mem | word_sizes | en);
    CHECK((read(f, dma + ccr(1)) & en) == 0);
    CHECK(read(f, dma + ccr(1)) == (mem2mem | word_sizes));
    write(f, dma + ifcr, 1u << 3);
    CHECK((read(f, dma + isr) & (1u << 3)) == 0);
    write(f, dma + ccr(1), mem2mem | word_sizes | en);
    CHECK((read(f, dma + ccr(1)) & en) != 0);
  }
}

namespace
{
constexpr address       tim2_cnt     = 0x4000'0024;
constexpr address       rcc_cfgr     = 0x4002'1000 + 0x08;
constexpr std::uint32_t minc_bit     = 1u << 7;
constexpr std::uint32_t pinc_bit     = 1u << 6;
constexpr std::uint32_t word_copy    = mem2mem | word_sizes | minc_bit | pinc_bit;
constexpr std::uint32_t word_stream  = word_sizes | minc_bit | pinc_bit;
constexpr std::uint32_t transfer_due = 0;
constexpr std::uint32_t grant_due    = 1;

constexpr auto cpar(std::uint32_t ch) -> address
{
  return 0x10 + 20 * (ch - 1);
}

constexpr auto cmar(std::uint32_t ch) -> address
{
  return 0x14 + 20 * (ch - 1);
}

constexpr auto priority(std::uint32_t level) -> std::uint32_t
{
  return level << 12;
}

void fill_words(stm32_fixture const& f, address at, std::uint32_t tag, std::uint32_t count)
{
  for(std::uint32_t index = 0; index < count; ++index)
  {
    write(f, at + 4 * index, tag + index);
  }
}

void clear_words(stm32_fixture const& f, address at, std::uint32_t count)
{
  for(std::uint32_t index = 0; index < count; ++index)
  {
    write(f, at + 4 * index, 0);
  }
}

auto words(stm32_fixture const& f, address at, std::uint32_t count) -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  for(std::uint32_t index = 0; index < count; ++index)
  {
    out.push_back(read(f, at + 4 * index));
  }
  return out;
}

auto run_of(std::uint32_t tag, std::uint32_t first, std::uint32_t last)
    -> std::vector<std::uint32_t>
{
  std::vector<std::uint32_t> out;
  for(std::uint32_t index = first; index < last; ++index)
  {
    out.push_back(tag + index);
  }
  return out;
}

void set_up(
    stm32_fixture const& f,
    address              dma,
    std::uint32_t        ch,
    address              par,
    address              mar,
    std::uint32_t        items)
{
  write(f, dma + ccr(ch), 0);
  write(f, dma + cpar(ch), static_cast<std::uint32_t>(par));
  write(f, dma + cmar(ch), static_cast<std::uint32_t>(mar));
  write(f, dma + cndtr(ch), items);
}

void go(stm32_fixture const& f, address dma, std::uint32_t ch, std::uint32_t control)
{
  write(f, dma + ccr(ch), control | en);
}

auto name_of(address dma) -> std::string
{
  return dma == dma1 ? "DMA1" : "DMA2";
}

auto dues_of(stm32_fixture const& f, std::string_view unit)
    -> std::vector<std::pair<std::uint32_t, std::uint64_t>>
{
  auto const& units = f.target->description().peripherals;
  auto const  owner = static_cast<std::uint32_t>(
      std::ranges::find(units, unit, &popcorn::peripheral_desc::name) - units.begin());
  std::vector<std::pair<std::uint32_t, std::uint64_t>> out;
  for(auto const& event : f.target->snapshot().data().events.pending)
  {
    if(event.id.owner == owner)
    {
      out.emplace_back(event.id.kind, event.due_ps);
    }
  }
  return out;
}

auto timers() -> names_by_unit
{
  return {
      {"TIM2", {"tim2_cc3_dma", "tim2_upd_dma", "tim2_cc1_dma", "tim2_cc2_dma"}}
  };
}

auto pacing(double cpi = 1.0) -> core::machine_options
{
  auto options = with_requesters(timers());
  options.cpi  = cpi;
  return options;
}

constexpr auto signal_of(std::uint32_t channel) -> std::string_view
{
  switch(channel)
  {
    case 1:
      return "tim2_cc3_dma";
    case 2:
      return "tim2_upd_dma";
    case 5:
      return "tim2_cc1_dma";
    default:
      return "tim2_cc2_dma";
  }
}

struct pending_request
{
  std::uint32_t channel;
  std::uint32_t level;
  std::uint64_t cycle;
};

auto service_order(std::vector<pending_request> const& list, address dma = dma1)
    -> std::vector<std::uint32_t>
{
  auto const f = parked(pacing());
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR",  "DMA1EN"},
                     {"AHB1ENR",  "DMA2EN"},
                     {"APB1ENR1", "TIM2EN"}
  });
  auto&      p  = peer(f, "TIM2");
  auto const t0 = now_ps(f) + 16 * cycle_ps;
  for(auto const& one : list)
  {
    select(f, dma, one.channel, 4);
    set_up(f, dma, one.channel, tim2_cnt, target + 0x40 * one.channel, 1);
    go(f, dma, one.channel, word_sizes | priority(one.level));
    p.at(t0 + one.cycle * cycle_ps, signal_of(one.channel), true);
  }
  std::vector<std::uint32_t> order;
  for(std::uint64_t step = 1; step <= 70; ++step)
  {
    idle_to(f, t0 + step * cycle_ps);
    for(auto const& one : list)
    {
      if(read(f, dma + cndtr(one.channel)) == 0 and not std::ranges::contains(order, one.channel))
      {
        order.push_back(one.channel);
      }
    }
  }
  return order;
}

using order_t = std::vector<std::uint32_t>;
}

TEST_CASE(
    "RM0351 11.6.5 and 11.6.6, measured on an STM32L476 2026-12-08: CPAR and CMAR written while "
    "EN is 1 move the next item and keep the items done")
{
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    auto const f = parked();
    fill_words(f, source, 0x100, 8);
    fill_words(f, source + 0x100, 0x200, 8);
    clear_words(f, target, 8);
    clear_words(f, target + 0x100, 8);
    set_up(f, dma, 1, source, target, 8);
    auto const t0 = now_ps(f);
    go(f, dma, 1, word_copy);
    idle_to(f, t0 + 3 * memory_ps + cycle_ps);
    REQUIRE(read(f, dma + cndtr(1)) == 5);
    write(f, dma + cpar(1), static_cast<std::uint32_t>(source + 0x100));
    write(f, dma + cmar(1), static_cast<std::uint32_t>(target + 0x100));
    idle_to(f, t0 + 9 * memory_ps);
    CHECK(read(f, dma + cndtr(1)) == 0);
    CHECK(words(f, target, 8) == std::vector<std::uint32_t>{0x100, 0x101, 0x102, 0, 0, 0, 0, 0});
    CHECK(
        words(f, target + 0x100, 8)
        == std::vector<std::uint32_t>{0, 0, 0, 0x203, 0x204, 0x205, 0x206, 0x207});
  }
}

TEST_CASE(
    "RM0351 11.6.5 and 11.6.6, measured on an STM32L476 2026-12-08: a circular channel takes a "
    "new CPAR in the pass at the same offset and from its first item at the reload")
{
  for(auto const& [dma, ch] : {
          std::pair{dma1, 1u},
          std::pair{dma2, 3u},
  })
  {
    CAPTURE(dma);
    auto const f  = parked(with_requesters({
        {"ADC1", {"adc1_dma"}}
    }));
    auto&      p  = peer(f, "ADC1");
    p.drop_on_ack = false;
    fill_words(f, source, 0xA0, 4);
    fill_words(f, source + 0x100, 0xB0, 4);
    clear_words(f, target, 4);
    set_up(f, dma, ch, source, target, 4);
    auto const t0 = now_ps(f);
    go(f, dma, ch, word_stream | circ_bit);
    p.set("adc1_dma", true);
    idle_to(f, t0 + 2 * memory_ps + cycle_ps);
    write(f, dma + cpar(ch), static_cast<std::uint32_t>(source + 0x100));
    idle_to(f, t0 + 4 * memory_ps + cycle_ps);
    CHECK(words(f, target, 4) == std::vector<std::uint32_t>{0xA0, 0xA1, 0xB2, 0xB3});
    idle_to(f, t0 + 8 * memory_ps + cycle_ps);
    CHECK(words(f, target, 4) == std::vector<std::uint32_t>{0xB0, 0xB1, 0xB2, 0xB3});
  }
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: a channel disabled at NDT 5 and enabled "
    "with no CNDTR write resumes at item 4, HTIF keeps the threshold of the count it started")
{
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    auto const f = parked();
    fill_words(f, source, 0x100, 8);
    clear_words(f, target, 8);
    set_up(f, dma, 1, source, target, 8);
    auto const t0 = now_ps(f);
    go(f, dma, 1, word_copy);
    idle_to(f, t0 + 3 * memory_ps + cycle_ps);
    REQUIRE(read(f, dma + cndtr(1)) == 5);
    write(f, dma + ccr(1), word_copy);
    idle_to(f, t0 + 7 * memory_ps);
    REQUIRE(read(f, dma + cndtr(1)) == 5);
    CHECK((read(f, dma + isr) & (1u << 2)) == 0);
    auto const t1 = now_ps(f);
    go(f, dma, 1, word_copy);
    idle_to(f, t1 + memory_ps + cycle_ps);
    CHECK(read(f, dma + cndtr(1)) == 4);
    CHECK((read(f, dma + isr) & (1u << 2)) != 0);
    idle_to(f, t1 + 6 * memory_ps);
    CHECK(read(f, dma + cndtr(1)) == 0);
    CHECK(words(f, target, 8) == run_of(0x100, 0, 8));
    CHECK((read(f, dma + isr) & (1u << 1)) != 0);
  }
}

TEST_CASE(
    "RM0351 11.6.5 and 11.6.6, measured on an STM32L476 2026-12-08: CPAR and CMAR written while "
    "the channel is disabled, then EN with no CNDTR write, continue at the same offset")
{
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    auto const f = parked();
    fill_words(f, source, 0x100, 8);
    fill_words(f, source + 0x100, 0x200, 8);
    clear_words(f, target, 8);
    clear_words(f, target + 0x100, 8);
    set_up(f, dma, 1, source, target, 8);
    auto const t0 = now_ps(f);
    go(f, dma, 1, word_copy);
    idle_to(f, t0 + 3 * memory_ps + cycle_ps);
    write(f, dma + ccr(1), word_copy);
    write(f, dma + cpar(1), static_cast<std::uint32_t>(source + 0x100));
    write(f, dma + cmar(1), static_cast<std::uint32_t>(target + 0x100));
    REQUIRE(read(f, dma + cndtr(1)) == 5);
    auto const t1 = now_ps(f);
    go(f, dma, 1, word_copy);
    idle_to(f, t1 + 6 * memory_ps);
    CHECK(read(f, dma + cndtr(1)) == 0);
    CHECK(words(f, target, 8) == std::vector<std::uint32_t>{0x100, 0x101, 0x102, 0, 0, 0, 0, 0});
    CHECK(
        words(f, target + 0x100, 8)
        == std::vector<std::uint32_t>{0, 0, 0, 0x203, 0x204, 0x205, 0x206, 0x207});
  }
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: a CNDTR write while EN is 0, the same "
    "value included, restarts the pass from the base addresses")
{
  for(auto const count : {5u, 3u})
  {
    CAPTURE(count);
    auto const f = parked();
    fill_words(f, source, 0x100, 8);
    clear_words(f, target, 8);
    set_up(f, dma1, 1, source, target, 8);
    auto const t0 = now_ps(f);
    go(f, dma1, 1, word_copy);
    idle_to(f, t0 + 3 * memory_ps + cycle_ps);
    REQUIRE(read(f, dma1 + cndtr(1)) == 5);
    write(f, dma1 + ccr(1), word_copy);
    write(f, dma1 + cndtr(1), count);
    auto const t1 = now_ps(f);
    go(f, dma1, 1, word_copy);
    idle_to(f, t1 + 8 * memory_ps);
    CHECK(read(f, dma1 + cndtr(1)) == 0);
    auto expected = run_of(0x100, 0, count);
    expected.resize(8, 0);
    CHECK(words(f, target, 8) == expected);
  }
}

TEST_CASE("a poke of CMAR takes effect at the next item, nothing is cached")
{
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    auto const f = parked();
    fill_words(f, source, 0x100, 8);
    clear_words(f, target, 8);
    clear_words(f, target + 0x100, 8);
    set_up(f, dma, 1, source, target, 8);
    auto const t0 = now_ps(f);
    go(f, dma, 1, word_copy);
    idle_to(f, t0 + 3 * memory_ps + cycle_ps);
    f.target->peripheral(name_of(dma)).poke(cmar(1), static_cast<std::uint32_t>(target + 0x100));
    idle_to(f, t0 + 9 * memory_ps);
    CHECK(words(f, target, 8) == std::vector<std::uint32_t>{0x100, 0x101, 0x102, 0, 0, 0, 0, 0});
    CHECK(
        words(f, target + 0x100, 8)
        == std::vector<std::uint32_t>{0, 0, 0, 0x103, 0x104, 0x105, 0x106, 0x107});
  }
}

TEST_CASE(
    "a DMA snapshot mid-pass with a transfer in flight resumes at the item it was on, in place "
    "and serialized")
{
  auto const f = parked();
  fill_words(f, source, 0x100, 8);
  clear_words(f, target, 8);
  set_up(f, dma1, 1, source, target, 8);
  auto const t0 = now_ps(f);
  go(f, dma1, 1, word_copy);
  idle_to(f, t0 + 3 * memory_ps + cycle_ps);
  REQUIRE(read(f, dma1 + cndtr(1)) == 5);
  auto const saved = f.target->snapshot();
  idle_to(f, t0 + 9 * memory_ps);
  auto const result = words(f, target, 8);
  REQUIRE(result == run_of(0x100, 0, 8));
  clear_words(f, target, 8);
  f.target->restore(saved);
  idle_to(f, t0 + 9 * memory_ps);
  CHECK(words(f, target, 8) == result);
  auto other = parked();
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  idle_to(other, t0 + 9 * memory_ps);
  CHECK(words(other, target, 8) == result);
  CHECK(read(other, dma1 + cndtr(1)) == 0);
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: of requests waiting together the "
    "highest PL is granted, the first request is granted at once, a request 5 cycles "
    "later still waits")
{
  for(auto const& [first, second, third] : {
          std::tuple{1u, 5u, 7u},
          std::tuple{7u, 5u, 1u},
  })
  {
    CAPTURE(first);
    CAPTURE(third);
    for(auto const d : {1u, 2u, 3u, 4u})
    {
      CAPTURE(d);
      CHECK(
          service_order({
              {first,  1, 0    },
              {second, 0, 1    },
              {third,  3, 1 + d}
      })
          == order_t{first, third, second});
    }
    for(auto const d : {5u, 8u})
    {
      CAPTURE(d);
      CHECK(
          service_order({
              {first,  1, 0    },
              {second, 0, 1    },
              {third,  3, 1 + d}
      })
          == order_t{first, second, third});
    }
    for(auto const d : {1u, 4u, 8u})
    {
      CAPTURE(d);
      CHECK(
          service_order({
              {first,  1, 0    },
              {second, 3, 1    },
              {third,  0, 1 + d}
      })
          == order_t{first, second, third});
    }
  }
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: equal PL by channel number, not by "
    "arrival, four requests by PL")
{
  CHECK(
      service_order({
          {1, 1, 0},
          {5, 1, 1},
          {7, 1, 3}
  })
      == order_t{1, 5, 7});
  CHECK(
      service_order({
          {1, 1, 0},
          {7, 1, 1},
          {5, 1, 3}
  })
      == order_t{1, 5, 7});
  for(auto const d : {1u, 2u, 4u})
  {
    CAPTURE(d);
    CHECK(
        service_order({
            {1, 1, 0    },
            {5, 0, 1    },
            {7, 3, 1 + d},
            {2, 2, 2 + d}
    })
        == order_t{1, 7, 2, 5});
  }
  CHECK(
      service_order({
          {1, 1, 0 },
          {5, 0, 1 },
          {7, 3, 9 },
          {2, 2, 10}
  })
      == order_t{1, 5, 7, 2});
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: an idle controller grants the first "
    "request at once whatever the PL of the second, 2 cycles later")
{
  CHECK(
      service_order({
          {1, 0, 0},
          {5, 3, 2}
  })
      == order_t{1, 5});
  CHECK(
      service_order({
          {5, 0, 0},
          {1, 3, 2}
  })
      == order_t{5, 1});
}

TEST_CASE(
    "RM0351 11.4.4, inferred: two requests raised at one instant by two events queued before the "
    "grant, the higher PL is granted whichever was posted first")
{
  for(auto const cpi : {1.0, 1.5})
  {
    CAPTURE(cpi);
    auto const f = parked(pacing(cpi));
    auto&      p = peer(f, "TIM2");
    popcorn::testing::enable_clocks(
        *f.target, {
                       {"AHB1ENR",  "DMA1EN"},
                       {"APB1ENR1", "TIM2EN"}
    });
    for(auto const ch : {1u, 5u})
    {
      select(f, dma1, ch, 4);
      set_up(f, dma1, ch, tim2_cnt, target + 0x40 * ch, 1);
      go(f, dma1, ch, word_sizes | priority(ch == 1 ? 0 : 3));
    }
    auto const period = static_cast<std::uint64_t>(cycle_ps * cpi);
    auto const t0     = now_ps(f) + 16 * period;
    p.at(t0, "tim2_cc3_dma", true);
    p.at(t0, "tim2_cc1_dma", true);
    auto const queued = f.target->snapshot().data().events.pending;
    REQUIRE(std::ranges::count(queued, t0, &core::event::due_ps) == 2);
    idle_to(f, t0 + 2 * period);
    REQUIRE(p.fired.size() == 2);
    CHECK(p.fired[0] == p.fired[1]);
    CHECK(
        dues_of(f, "DMA1")
        == std::vector<std::pair<std::uint32_t, std::uint64_t>>{
            {transfer_due, p.fired[0] + apb_ps}
    });
    idle_to(f, p.fired[0] + apb_ps + period);
    CHECK(read(f, dma1 + cndtr(5)) == 0);
    CHECK(read(f, dma1 + cndtr(1)) == 1);
    idle_to(f, t0 + 3 * apb_ps);
    CHECK(read(f, dma1 + cndtr(5)) == 0);
    CHECK(read(f, dma1 + cndtr(1)) == 0);
    CHECK((read(f, dma1 + isr) & (1u << 17)) != 0);
    CHECK((read(f, dma1 + isr) & (1u << 1)) != 0);
  }
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: a paced transfer takes 5 cycles from an "
    "APB register at 4 MHz with PCLK equal to HCLK and, inferred, 6 from SRAM, due counted from "
    "the request off the instruction grid")
{
  for(auto const cpi : {1.0, 1.5})
  {
    for(auto const apb : {true, false})
    {
      CAPTURE(cpi);
      CAPTURE(apb);
      auto const f = parked(pacing(cpi));
      auto&      p = peer(f, "TIM2");
      popcorn::testing::enable_clocks(
          *f.target, {
                         {"AHB1ENR",  "DMA1EN"},
                         {"APB1ENR1", "TIM2EN"}
      });
      p.drop_on_ack = false;
      select(f, dma1, 5, 4);
      set_up(f, dma1, 5, apb ? tim2_cnt : source, target, 2);
      go(f, dma1, 5, word_sizes);
      auto const period = static_cast<std::uint64_t>(cycle_ps * cpi);
      auto const t0     = now_ps(f) + 16 * period;
      p.at(t0, "tim2_cc1_dma", true);
      idle_to(f, t0 + 2 * period);
      REQUIRE(p.fired.size() == 1);
      auto const due = p.fired[0] + (apb ? apb_ps : memory_ps);
      CHECK(
          dues_of(f, "DMA1")
          == std::vector<std::pair<std::uint32_t, std::uint64_t>>{
              {transfer_due, due}
      });
      if(cpi == 1.5 and apb)
      {
        CHECK((due - p.fired[0]) % period != 0);
      }
      idle_to(f, due + 2 * period);
      CHECK(read(f, dma1 + cndtr(5)) == 1);
      CHECK(
          dues_of(f, "DMA1")
          == std::vector<std::pair<std::uint32_t, std::uint64_t>>{
              {transfer_due, due + (apb ? apb_ps : memory_ps)}
      });
    }
  }
}

TEST_CASE(
    "RM0351 11.4.4, inferred: a transfer into an APB register and a memory-to-memory copy from "
    "one take 5 cycles")
{
  for(auto const copy : {false, true})
  {
    CAPTURE(copy);
    auto const f = parked(pacing());
    auto&      p = peer(f, "TIM2");
    popcorn::testing::enable_clocks(
        *f.target, {
                       {"AHB1ENR",  "DMA1EN"},
                       {"APB1ENR1", "TIM2EN"}
    });
    auto const    t0 = now_ps(f) + 16 * cycle_ps;
    std::uint64_t stored{};
    if(copy)
    {
      set_up(f, dma1, 1, tim2_cnt, target, 1);
      idle_to(f, t0);
      stored = now_ps(f);
      write(f, dma1 + ccr(1), mem2mem | word_sizes | en);
    }
    else
    {
      select(f, dma1, 5, 4);
      set_up(f, dma1, 5, tim2_cnt + 0x34, target, 1);
      write(f, dma1 + ccr(5), word_sizes | (1u << 4) | en);
      p.at(t0, "tim2_cc1_dma", true);
    }
    idle_to(f, t0 + 2 * cycle_ps);
    auto const started = copy ? stored : p.fired.at(0);
    if(copy)
    {
      CHECK(stored == t0);
    }
    CHECK(
        dues_of(f, "DMA1")
        == std::vector<std::pair<std::uint32_t, std::uint64_t>>{
            {transfer_due, started + apb_ps}
    });
  }
}

TEST_CASE(
    "RM0351 11.4.4, inferred: an idle controller forgets the copy it served last, the next copy "
    "and a requester of lower PL starting together are granted by PL")
{
  auto const f = parked(pacing());
  auto&      p = peer(f, "TIM2");
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR",  "DMA1EN"},
                     {"APB1ENR1", "TIM2EN"}
  });
  fill_words(f, source, 0x100, 8);
  select(f, dma1, 5, 4);
  set_up(f, dma1, 1, source, target, 2);
  set_up(f, dma1, 5, source, target + 0x400, 1);
  auto const t0 = now_ps(f);
  write(f, dma1 + ccr(1), word_copy | priority(3) | en);
  idle_to(f, t0 + 3 * memory_ps);
  REQUIRE(read(f, dma1 + cndtr(1)) == 0);
  write(f, dma1 + ccr(1), 0);
  write(f, dma1 + cndtr(1), 2);
  write(f, dma1 + ccr(5), word_sizes | priority(1) | en);
  auto const t1 = now_ps(f);
  write(f, dma1 + ccr(1), word_copy | priority(3) | en);
  p.set("tim2_cc1_dma", true);
  idle_to(f, t1 + memory_ps + cycle_ps);
  CHECK(read(f, dma1 + cndtr(1)) == 1);
  CHECK(read(f, dma1 + cndtr(5)) == 1);
}

TEST_CASE(
    "RM0351 11.4.4, inferred: the item time counts HCLK cycles at the rate of the grant, 5 and 6 "
    "cycles at 2 MHz and again at 1 MHz")
{
  for(auto const apb : {true, false})
  {
    CAPTURE(apb);
    auto const f = parked(pacing());
    auto&      p = peer(f, "TIM2");
    popcorn::testing::enable_clocks(
        *f.target, {
                       {"AHB1ENR",  "DMA1EN"},
                       {"APB1ENR1", "TIM2EN"}
    });
    select(f, dma1, 5, 4);
    set_up(f, dma1, 5, apb ? tim2_cnt : source, target, 2);
    go(f, dma1, 5, word_sizes);
    std::uint64_t scale = 1;
    for(auto const hpre : {0x80u, 0x90u})
    {
      scale *= 2;
      write(f, rcc_cfgr, (read(f, rcc_cfgr) & ~0xF0u) | hpre);
      idle_to(f, now_ps(f) + 4 * scale * cycle_ps);
      auto const t0 = now_ps(f) + 16 * scale * cycle_ps;
      p.at(t0, "tim2_cc1_dma", true);
      idle_to(f, t0 + 3 * scale * cycle_ps);
      REQUIRE(p.fired.size() == scale / 2);
      CHECK(
          dues_of(f, "DMA1")
          == std::vector<std::pair<std::uint32_t, std::uint64_t>>{
              {transfer_due, p.fired.back() + (apb ? 5 : 6) * scale * cycle_ps}
      });
      idle_to(f, p.fired.back() + 8 * scale * cycle_ps);
    }
  }
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: a memory-to-memory copy of any PL takes "
    "one item in turn, two copies alternate")
{
  for(auto const dma : {dma1, dma2})
  {
    CAPTURE(dma);
    for(auto const long_pl : {3u, 0u})
    {
      CAPTURE(long_pl);
      auto const f = parked();
      fill_words(f, source, 0x100, 40);
      set_up(f, dma, 1, source, target, 40);
      set_up(f, dma, 2, source, target + 0x400, 10);
      auto const t0 = now_ps(f);
      write(f, dma + ccr(1), word_copy | priority(long_pl) | en);
      write(f, dma + ccr(2), word_copy | priority(3 - long_pl) | en);
      idle_to(f, t0 + 20 * memory_ps + cycle_ps);
      CHECK(read(f, dma + cndtr(2)) == 0);
      CHECK(read(f, dma + cndtr(1)) == 30);
    }
  }
}

TEST_CASE(
    "RM0351 11.4.4, measured on an STM32L476 2026-12-08: a copy of PL 3 does not block requesters "
    "of PL 1 and 2, each moves an item while the copy runs")
{
  auto const f = parked(pacing());
  auto&      p = peer(f, "TIM2");
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR",  "DMA1EN"},
                     {"APB1ENR1", "TIM2EN"}
  });
  fill_words(f, source, 0x100, 40);
  select(f, dma1, 5, 4);
  select(f, dma1, 7, 4);
  set_up(f, dma1, 1, source, target, 40);
  set_up(f, dma1, 5, source, target + 0x400, 1);
  set_up(f, dma1, 7, source, target + 0x440, 1);
  auto const t0 = now_ps(f) + 16 * cycle_ps;
  write(f, dma1 + ccr(1), word_copy | priority(3) | en);
  write(f, dma1 + ccr(5), word_sizes | priority(1) | en);
  write(f, dma1 + ccr(7), word_sizes | priority(2) | en);
  p.at(t0, "tim2_cc1_dma", true);
  p.at(t0, "tim2_cc2_dma", true);
  idle_to(f, t0 + 5 * memory_ps);
  CHECK(read(f, dma1 + cndtr(7)) == 0);
  CHECK(read(f, dma1 + cndtr(5)) == 0);
  CHECK(read(f, dma1 + cndtr(1)) > 0);
}

TEST_CASE(
    "a DMA snapshot taken between a request and its grant runs the transfer after a restore, in "
    "place and serialized")
{
  auto const f = parked(pacing());
  auto&      p = peer(f, "TIM2");
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR",  "DMA1EN"},
                     {"APB1ENR1", "TIM2EN"}
  });
  write(f, source, 0x5A5A'0001u);
  clear_words(f, target, 1);
  select(f, dma1, 5, 4);
  set_up(f, dma1, 5, source, target, 1);
  go(f, dma1, 5, word_sizes);
  auto const t0 = now_ps(f);
  p.set("tim2_cc1_dma", true);
  REQUIRE(
      dues_of(f, "DMA1")
      == std::vector<std::pair<std::uint32_t, std::uint64_t>>{
          {grant_due, t0}
  });
  auto const saved = f.target->snapshot();
  idle_to(f, t0 + 2 * memory_ps);
  REQUIRE(read(f, dma1 + cndtr(5)) == 0);
  REQUIRE(read(f, target) == 0x5A5A'0001u);
  clear_words(f, target, 1);
  f.target->restore(saved);
  idle_to(f, t0 + 2 * memory_ps);
  CHECK(read(f, dma1 + cndtr(5)) == 0);
  CHECK(read(f, target) == 0x5A5A'0001u);
  auto other = parked(pacing());
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  idle_to(other, t0 + 2 * memory_ps);
  CHECK(read(other, dma1 + cndtr(5)) == 0);
  CHECK(read(other, target) == 0x5A5A'0001u);
}

TEST_CASE(
    "a DMA snapshot taken between two grants of alternating copies keeps the alternation, in "
    "place and serialized")
{
  auto const f = parked();
  fill_words(f, source, 0x100, 10);
  set_up(f, dma1, 1, source, target, 10);
  set_up(f, dma1, 2, source, target + 0x400, 10);
  auto const t0 = now_ps(f);
  write(f, dma1 + ccr(1), word_copy | priority(3) | en);
  write(f, dma1 + ccr(2), word_copy | en);
  idle_to(f, t0 + 3 * memory_ps + cycle_ps);
  REQUIRE(read(f, dma1 + cndtr(1)) == 8);
  REQUIRE(read(f, dma1 + cndtr(2)) == 9);
  auto const saved = f.target->snapshot();
  auto const rest  = [&](stm32_fixture const& g) {
    idle_to(g, t0 + 4 * memory_ps + cycle_ps);
    CHECK(read(g, dma1 + cndtr(1)) == 8);
    CHECK(read(g, dma1 + cndtr(2)) == 8);
    idle_to(g, t0 + 20 * memory_ps + cycle_ps);
    CHECK(read(g, dma1 + cndtr(1)) == 0);
    CHECK(read(g, dma1 + cndtr(2)) == 0);
  };
  rest(f);
  f.target->restore(saved);
  rest(f);
  auto other = parked();
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  rest(other);
}

TEST_CASE(
    "RM0351 11.4.4, inferred: a poke of CNDTR while EN is clear starts the next pass from the "
    "base addresses as a write does")
{
  for(auto const poke : {false, true})
  {
    CAPTURE(poke);
    auto const f = parked();
    fill_words(f, source, 0x100, 8);
    clear_words(f, target, 8);
    set_up(f, dma1, 1, source, target, 8);
    auto const t0 = now_ps(f);
    go(f, dma1, 1, word_copy);
    idle_to(f, t0 + 9 * memory_ps);
    REQUIRE(read(f, dma1 + cndtr(1)) == 0);
    write(f, dma1 + ccr(1), word_copy);
    clear_words(f, target, 8);
    if(poke)
    {
      f.target->peripheral("DMA1").poke(cndtr(1), 8);
      f.target->model("DMA1")->on_poked(cndtr(1));
    }
    else
    {
      write(f, dma1 + cndtr(1), 8);
    }
    auto const t1 = now_ps(f);
    go(f, dma1, 1, word_copy);
    idle_to(f, t1 + 9 * memory_ps);
    CHECK(read(f, dma1 + cndtr(1)) == 0);
    CHECK(words(f, target, 8) == run_of(0x100, 0, 8));
  }
}

TEST_CASE(
    "a DMA snapshot taken while a transfer is in flight keeps the copy served before it, which "
    "the next grant passes over when that transfer was skipped, in place and serialized")
{
  auto const f = parked(pacing());
  auto&      p = peer(f, "TIM2");
  popcorn::testing::enable_clocks(
      *f.target, {
                     {"AHB1ENR",  "DMA1EN"},
                     {"APB1ENR1", "TIM2EN"}
  });
  fill_words(f, source, 0x100, 20);
  select(f, dma1, 5, 4);
  set_up(f, dma1, 1, source, target, 20);
  set_up(f, dma1, 2, source, target + 0x400, 10);
  set_up(f, dma1, 5, source, target + 0x800, 1);
  go(f, dma1, 5, word_sizes | priority(1));
  auto const t0 = now_ps(f);
  write(f, dma1 + ccr(1), word_copy | priority(3) | en);
  p.set("tim2_cc1_dma", true);
  idle_to(f, t0 + 7 * cycle_ps);
  REQUIRE(read(f, dma1 + cndtr(1)) == 19);
  REQUIRE(read(f, dma1 + cndtr(5)) == 1);
  auto const saved = f.target->snapshot();
  auto const rest  = [&](stm32_fixture const& g) {
    write(g, dma1 + ccr(5), word_sizes | priority(1));
    write(g, dma1 + ccr(2), word_copy | en);
    idle_to(g, t0 + 19 * cycle_ps);
    CHECK(read(g, dma1 + cndtr(5)) == 1);
    CHECK(read(g, dma1 + cndtr(2)) == 9);
    CHECK(read(g, dma1 + cndtr(1)) == 19);
  };
  rest(f);
  f.target->restore(saved);
  rest(f);
  auto other = parked(pacing());
  other.target->restore(core::snapshot{core::decode_snapshot(core::encode_snapshot(saved.data()))});
  rest(other);
}
