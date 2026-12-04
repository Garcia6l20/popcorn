#include "../../../native/src/core/machine_impl.hpp"
#include "../support/bench.hpp"
#include "../support/inert_model.hpp"
#include "bench_common.hpp"

#include <popcorn/arch/armv8m/armv8m.hpp>
#include <popcorn/core/description.hpp>
#include <popcorn/core/machine.hpp>
#include <popcorn/core/snapshot.hpp>
#include <popcorn/image/image.hpp>
#include <popcorn/periph/firewall.hpp>
#include <popcorn/periph/stm32/board.hpp>
#include <popcorn/periph/stm32/builtin.hpp>
#include <popcorn/periph/uart.hpp>

#include <sched.h>

#include <unicorn/unicorn.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <meta>
#include <optional>
#include <print>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
namespace core   = popcorn::core;
namespace periph = popcorn::periph;
namespace stm32  = popcorn::periph::stm32;
using popcorn::icount;
using popcorn::vtime;
using popcorn::testing::bench::fnv;
using popcorn::testing::bench::median;
using popcorn::testing::bench::u575;
using clock_type = std::chrono::steady_clock;

constexpr std::int64_t  ms_ps          = 1'000'000'000;
constexpr std::uint32_t core_hz        = 160'000'000;
constexpr std::size_t   irq_array_size = 32;
constexpr std::size_t   uart_words     = 2 * 3;
constexpr std::uint32_t tim_cnt        = 0x24;

auto firmware() -> popcorn::image::image const&
{
  static auto const loaded = popcorn::image::load_elf(POPCORN_FW_IRQ_LL);
  return loaded;
}

auto symbol(std::string_view name) -> popcorn::address
{
  return firmware().lookup(name).value;
}

class hashing_endpoint final : public periph::uart_endpoint
{
public:
  std::uint64_t frames{};
  fnv           hash{};

  void transmitted(std::uint16_t data, vtime at, bool) override
  {
    ++frames;
    hash.mix(data);
    hash.mix(at.ps);
  }
};

class chain_member final : public popcorn::testing::inert_model, public periph::bus_firewall
{
public:
  explicit chain_member(periph::model_context& ctx)
  {
    ctx.install_firewall(*this);
  }

  auto check_peripheral(std::size_t, popcorn::bus_attrs, popcorn::arch::memory_op)
      -> periph::bus_verdict override
  {
    return periph::bus_verdict::allow;
  }
  [[nodiscard]] auto filters_peripherals() const -> bool override
  {
    return false;
  }
  [[nodiscard]] auto filters_memory() const -> bool override
  {
    return true;
  }
  auto allowed_extent(popcorn::address, std::uint8_t, popcorn::bus_attrs, popcorn::arch::memory_op)
      -> periph::memory_extent override
  {
    return {.first = 0, .last = ~popcorn::address{}};
  }
};

struct ns_region
{
  popcorn::address base{};
  popcorn::address limit{};
};

struct store_loop
{
  popcorn::address                code{};
  popcorn::address                store{};
  bool                            nonsecure{};
  std::uint32_t                   seccfgr0 = 0xffff'ffffu;
  std::optional<ns_region>        sau{};
  std::optional<popcorn::address> hop{};
};

struct dma_copy
{
  popcorn::address source{};
  popcorn::address destination{};
  std::uint32_t    bytes{};
};

struct row
{
  std::string               name;
  std::string               entry;
  std::uint32_t             rate{};
  std::uint32_t             stores{};
  std::int64_t              divisor = 1;
  bool                      trustzone{};
  std::optional<store_loop> loop{};
  std::optional<dma_copy>   dma{};
};

constexpr std::array<std::uint16_t, 3> store_loop_code{0x6001, 0x3101, 0xe7fc};
constexpr popcorn::address             sau_ctrl  = 0xe000'edd0;
constexpr popcorn::address             sau_rnr   = 0xe000'edd8;
constexpr popcorn::address             sau_rbar  = 0xe000'eddc;
constexpr popcorn::address             sau_rlar  = 0xe000'ede0;
constexpr std::uint32_t                sau_allns = 2;

constexpr auto thumb_branch(popcorn::address from, popcorn::address to) -> std::uint16_t
{
  return static_cast<std::uint16_t>(0xe000u | (((to - (from + 4)) >> 1) & 0x7ffu));
}

struct options
{
  std::int64_t               runs       = 5;
  std::int64_t               virtual_ms = 1000;
  std::int64_t               warmup_ms  = 100;
  std::optional<std::string> only;
  std::optional<std::string> dump_dir;
  bool                       chain_member{};
  std::optional<bool>        flush_probe;
};

struct translation_counts
{
  std::uint64_t translations{};
  std::uint64_t flushes{};
};

struct sample
{
  double                 wall{};
  double                 virtual_s{};
  core::run_counters     counters{};
  translation_counts     translated{};
  std::string            dump;
  std::vector<std::byte> snapshot;
};

auto rows() -> std::vector<row>
{
  std::vector<row> out;
  out.push_back({.name = "spin", .entry = "irq_rate"});
  out.push_back({.name = "spin_store", .entry = "spin_store", .divisor = 50});
  for(auto const* entry : {"irq_rate", "irq_wfi"})
  {
    for(std::uint32_t const stores : {0u, 8u})
    {
      for(std::uint32_t const rate : {10'000u, 25'000u, 50'000u, 100'000u, 200'000u})
      {
        out.push_back(
            {.name   = std::format("{}/s{}/{}k", entry, stores, rate / 1000),
             .entry  = entry,
             .rate   = rate,
             .stores = stores});
      }
    }
  }
  out.push_back({.name = "uart_tx", .entry = "uart_tx"});
  auto const dma = dma_copy{.source = 0x2000'3000, .destination = 0x2000'3100, .bytes = 256};
  out.push_back({.name = "dma_copy", .entry = "irq_rate", .dma = dma});
  out.push_back({.name = "dma_copy/tz", .entry = "irq_rate", .trustzone = true, .dma = dma});
  out.push_back({.name = "poll/100k", .entry = "irq_unmask", .rate = 100'000u});
  out.push_back(
      {.name = "poll/100k/tz", .entry = "irq_unmask", .rate = 100'000u, .trustzone = true});
  auto const loop = [&out](std::string name, bool trustzone, store_loop how) {
    out.push_back(
        {.name      = std::move(name),
         .entry     = "main",
         .divisor   = 4,
         .trustzone = trustzone,
         .loop      = how});
  };
  loop("store/off", false, {.code = 0x2000'0400, .store = 0x2000'1000});
  loop("store/tz-secure", true, {.code = 0x3000'0400, .store = 0x3000'1000});
  loop(
      "store/tz-nonsecure", true,
      {.code = 0x2000'0400, .store = 0x2000'1000, .nonsecure = true, .seccfgr0 = 0});
  loop(
      "store/tz-mixed", true,
      {.code = 0x2000'0400, .store = 0x2000'1000, .nonsecure = true, .seccfgr0 = 1u << 9});
  loop(
      "store/tz-subpage", true,
      {
          .code  = 0x3000'0400,
          .store = 0x3000'1000,
          .sau   = ns_region{.base = 0x3000'1200, .limit = 0x3000'121f}
  });
  loop(
      "store/tz-subpage-code", true,
      {
          .code  = 0x3000'0400,
          .store = 0x3000'2000,
          .sau   = ns_region{.base = 0x3000'0780, .limit = 0x3000'079f}
  });
  loop(
      "store/tz-mixed-code", true,
      {.code = 0x2000'0400, .store = 0x2000'1000, .nonsecure = true, .seccfgr0 = 1u << 3});
  loop(
      "store/tz-mixed-code-high", true,
      {.code = 0x2000'0600, .store = 0x2000'1000, .nonsecure = true, .seccfgr0 = 1u << 2});
  loop(
      "store/tz-subpage-hop", true,
      {
          .code  = 0x3000'0400,
          .store = 0x3000'2000,
          .sau   = ns_region{.base = 0x3000'0780, .limit = 0x3000'079f},
          .hop   = 0x3000'07c0
  });
  return out;
}

auto register_address(std::string_view peripheral, std::string_view name) -> popcorn::address
{
  auto const& desc = u575();
  auto const  found =
      std::ranges::find(desc.peripherals, peripheral, &popcorn::peripheral_desc::name);
  if(found == desc.peripherals.end())
  {
    throw std::runtime_error{std::format("no peripheral {}", peripheral)};
  }
  auto const* reg = popcorn::find_register(*found, name);
  if(reg == nullptr)
  {
    throw std::runtime_error{std::format("no register {}.{}", peripheral, name)};
  }
  return found->base + reg->offset;
}

struct lone
{
  std::array<std::shared_ptr<hashing_endpoint>, 2> ends{
      std::make_shared<hashing_endpoint>(), std::make_shared<hashing_endpoint>()};
  std::unique_ptr<core::machine> target;
  std::uint64_t                  origin{};

  explicit lone(row const& r, bool with_member = false)
  {
    stm32::register_builtin_models();
    stm32::board board{};
    board.uarts.emplace("USART1", ends[0]);
    board.uarts.emplace("USART2", ends[1]);
    core::machine_options options;
    options.faults         = popcorn::arch::fault_policy::stop;
    options.spin_threshold = 0;
    options.models         = stm32::factories(board, u575());
    if(with_member)
    {
      options.hidden_models.emplace(
          "BENCH_CHAIN_MEMBER",
          [](periph::model_context& ctx, popcorn::peripheral_desc const&)
              -> std::shared_ptr<periph::model> { return std::make_shared<chain_member>(ctx); });
    }
    if(r.trustzone)
    {
      options.models.erase("FLASH");
      if(not stm32::configure_option_bytes(u575(), {.tzen = true}, options))
      {
        throw std::runtime_error{"the U575 refused TZEN=1"};
      }
    }
    target = std::make_unique<core::machine>(
        u575(), popcorn::arch::armv8m::factory(), std::move(options));
    if(with_member and not core::machine_internals::chained(*target))
    {
      throw std::runtime_error{"the bench chain member did not join a firewall chain"};
    }
    target->load(firmware());
    target->reset();
    auto const booted = target->run_slice(
        {.max_instructions = icount{100'000'000},
         .wall_budget      = std::chrono::seconds{60},
         .until            = symbol("main")});
    if(not booted.stopped or booted.stopped->reason != popcorn::stop_reason::address)
    {
      throw std::runtime_error{"the machine did not reach main"};
    }
    auto const period = r.rate == 0 ? 0u : core_hz / r.rate;
    if(not target->mem().write(symbol("irq_period_cycles"), 4, period)
       or not target->mem().write(symbol("irq_stores"), 4, r.stores))
    {
      throw std::runtime_error{"the bench variables are not writable"};
    }
    if(r.loop)
    {
      enter_loop(*r.loop, r.trustzone);
    }
    else
    {
      target->regs().write(*target->regs().find("pc"), symbol(r.entry));
    }
    if(r.dma)
    {
      start_copy(*r.dma, r.trustzone);
    }
    origin = target->virtual_clock().time().ps;
  }

  void write(popcorn::address at, std::uint32_t value, std::uint8_t size = 4) const
  {
    if(not target->mem().write(at, size, value))
    {
      throw std::runtime_error{std::format("the bench cannot write {:#010x}", at)};
    }
  }

  void start_copy(dma_copy const& how, bool trustzone) const
  {
    auto const at = [](std::string_view name) { return register_address("GPDMA1", name); };
    if(trustzone)
    {
      write(at("SECCFGR"), 1);
      write(at("PRIVCFGR"), 1);
    }
    auto const word_size          = 2u;
    auto const secure_source      = trustzone ? 1u << 15 : 0u;
    auto const secure_destination = trustzone ? 1u << 31 : 0u;
    write(at("C0TR1"), word_size | word_size << 16 | secure_source | secure_destination);
    write(at("C0TR2"), 1u << 9);
    write(at("C0BR1"), how.bytes);
    write(at("C0SAR"), how.source);
    write(at("C0DAR"), how.destination);
    write(at("C0LBAR"), how.source & 0xffff'0000u);
    write(at("C0LLR"), how.source & 0xfffcu);
    write(at("C0CR"), 1);
  }

  void enter_loop(store_loop const& how, bool trustzone) const
  {
    for(auto const& [index, insn] : std::views::enumerate(store_loop_code))
    {
      write(how.code + 2 * static_cast<popcorn::address>(index), insn, 2);
    }
    if(how.hop)
    {
      write(how.code + 4, thumb_branch(how.code + 4, *how.hop), 2);
      write(*how.hop, thumb_branch(*how.hop, how.code), 2);
    }
    auto regs = target->regs();
    regs.write(*regs.find("primask"), 1);
    regs.write(*regs.find("r0"), how.store);
    regs.write(*regs.find("r1"), 0);
    regs.write(*regs.find("pc"), how.code | 1u);
    if(not trustzone)
    {
      return;
    }
    write(register_address("GTZC1_MPCBB1", "SECCFGR0"), how.seccfgr0);
    if(how.sau)
    {
      write(sau_rnr, 0);
      write(sau_rbar, how.sau->base);
      write(sau_rlar, (how.sau->limit & ~0x1fu) | 1u);
      write(sau_ctrl, 1);
    }
    if(how.nonsecure)
    {
      write(sau_ctrl, sau_allns);
      std::uint32_t value = 0;
      if(uc_reg_write(core::machine_internals::engine(*target), UC_ARM_REG_SECURE, &value)
         != UC_ERR_OK)
      {
        throw std::runtime_error{"the engine refused the Non-secure state"};
      }
    }
  }

  void run_to(std::int64_t until) const
  {
    for(;;)
    {
      auto const result = target->run_slice(
          {.max_instructions = icount{1'000'000'000},
           .wall_budget      = std::chrono::seconds{60},
           .until_time       = vtime{origin + static_cast<std::uint64_t>(until)}});
      if(not result.stopped)
      {
        continue;
      }
      if(result.stopped->reason != popcorn::stop_reason::time)
      {
        throw std::runtime_error{std::format(
            "the machine stopped as {} at {:#010x}", static_cast<int>(result.stopped->reason),
            result.stopped->where.pc)};
      }
      return;
    }
  }

  [[nodiscard]] auto translated() const -> translation_counts
  {
    auto*              engine = core::machine_internals::engine(*target);
    translation_counts out;
    std::uint64_t      live{};
    if(uc_ctl_tb_translations(engine, &out.translations, &live) != UC_ERR_OK
       or uc_ctl_tb_flushes(engine, &out.flushes) != UC_ERR_OK)
    {
      throw std::runtime_error{"the engine refused the translation counts"};
    }
    return out;
  }

  [[nodiscard]] auto word(popcorn::address at) const -> std::uint64_t
  {
    return target->mem().read(at, 4).value_or(0xdead'beefu);
  }

  [[nodiscard]] auto dump() const -> std::string
  {
    std::string out;
    auto const  put = [&out](std::uint64_t value) {
      out.append(reinterpret_cast<char const*>(&value), sizeof value);
    };
    put(target->virtual_clock().time().ps);
    put(target->virtual_clock().now().value);
    put(word(symbol("irq_count")));
    put(word(symbol("spins")));
    put(target->peripheral("TIM6").peek(tim_cnt));
    fnv registers;
    for(auto const& reg : target->regs().list())
    {
      registers.mix(target->regs().read(reg));
    }
    put(registers.value);
    fnv array;
    for(std::size_t index = 0; index < irq_array_size; ++index)
    {
      array.mix(word(symbol("irq_array") + 4 * index));
    }
    put(array.value);
    for(std::size_t index = 0; index < uart_words; ++index)
    {
      put(word(symbol("uart_ports") + 4 * index));
    }
    for(auto const& end : ends)
    {
      put(end->frames);
      put(end->hash.value);
    }
    return out;
  }
};

auto difference(core::run_counters const& to, core::run_counters const& from) -> core::run_counters
{
  core::run_counters out;
  template for(constexpr auto member : std::define_static_array(
                   std::meta::nonstatic_data_members_of(
                       ^^core::run_counters, std::meta::access_context::unchecked())))
  {
    if constexpr(std::is_integral_v<typename[:std::meta::type_of(member):]>)
    {
      out.[:member:] = to.[:member:] - from.[:member:];
    }
    else
    {
      for(std::size_t index = 0; index < out.[:member:].size(); ++index)
      {
        out.[:member:][index] = to.[:member:][index] - from.[:member:][index];
      }
    }
  }
  return out;
}

auto measure(options const& how, row const& r) -> sample
{
  lone       m{r, how.chain_member};
  auto const warmup = how.warmup_ms * ms_ps;
  auto const span   = how.virtual_ms * ms_ps / r.divisor;
  m.run_to(warmup);
  auto const before            = core::machine_internals::counters(*m.target);
  auto const translated_before = m.translated();
  auto const from              = clock_type::now();
  m.run_to(warmup + span);
  auto const wall             = std::chrono::duration<double>(clock_type::now() - from).count();
  auto const after            = core::machine_internals::counters(*m.target);
  auto const translated_after = m.translated();
  return {
      .wall      = wall,
      .virtual_s = static_cast<double>(span) / 1e12,
      .counters  = difference(after, before),
      .translated =
          {.translations = translated_after.translations - translated_before.translations,
                       .flushes      = translated_after.flushes - translated_before.flushes},
      .dump     = m.dump(),
      .snapshot = how.dump_dir ? core::encode_snapshot(m.target->snapshot().data())
                               : std::vector<std::byte>{}
  };
}

auto parse_number(std::string_view text) -> std::int64_t
{
  std::int64_t value{};
  auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if(error != std::errc{} or end != text.data() + text.size() or value <= 0)
  {
    throw std::invalid_argument{std::format("bad number {}", text)};
  }
  return value;
}

auto parse(std::vector<std::string_view> const& args) -> options
{
  options out;
  for(std::size_t index = 0; index < args.size(); ++index)
  {
    auto const flag = args[index];
    if(index + 1 >= args.size())
    {
      throw std::invalid_argument{std::format("{} needs a value", flag)};
    }
    auto const value = args[++index];
    if(flag == "--runs")
    {
      out.runs = parse_number(value);
    }
    else if(flag == "--virtual-ms")
    {
      out.virtual_ms = parse_number(value);
    }
    else if(flag == "--warmup-ms")
    {
      out.warmup_ms = parse_number(value);
    }
    else if(flag == "--rows")
    {
      out.only = std::string{value};
    }
    else if(flag == "--dump")
    {
      out.dump_dir = std::string{value};
    }
    else if(flag == "--chain-member")
    {
      out.chain_member = parse_number(value) != 0;
    }
    else if(flag == "--flush-probe")
    {
      out.flush_probe = value == "on";
    }
    else
    {
      throw std::invalid_argument{std::format("unknown flag {}", flag)};
    }
  }
  return out;
}

auto first_line(std::string const& path) -> std::string
{
  std::ifstream file{path};
  std::string   line;
  std::getline(file, line);
  return line;
}

auto usable_cpus() -> int
{
  cpu_set_t set;
  CPU_ZERO(&set);
  return sched_getaffinity(0, sizeof set, &set) == 0 ? CPU_COUNT(&set) : 0;
}

void env_line()
{
  auto const now  = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
  auto       load = first_line("/proc/loadavg");
  load            = load.substr(0, load.find(' ', load.find(' ', load.find(' ') + 1) + 1));
  std::println(
      "# {:%FT%T} load={} governor={} epp={} cpus={}", now, load,
      first_line("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"),
      first_line("/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference"),
      usable_cpus());
  auto const group = first_line("/proc/self/cgroup");
  auto const path  = group.substr(group.rfind(':') + 1);
  auto const quota = first_line(std::format("/sys/fs/cgroup{}/cpu.max", path));
  std::println("# cgroup {} cpu.max={}", path, quota.empty() ? "none" : quota);
  std::fflush(stdout);
}

auto end_names() -> std::string
{
  std::string out;
  template for(constexpr auto e :
               std::define_static_array(std::meta::enumerators_of(^^core::engine_end)))
  {
    out += std::format(" end_{}/vs", std::meta::identifier_of(e));
  }
  return out;
}

struct collected
{
  std::vector<double>             per_vs;
  std::vector<core::run_counters> counters;
  std::vector<translation_counts> translated;
  double                          virtual_s{};
};

auto translated_per_vs(collected const& c, std::uint64_t translation_counts::* field) -> double
{
  std::vector<double> values;
  for(auto const& one : c.translated)
  {
    values.push_back(static_cast<double>(one.*field) / c.virtual_s);
  }
  return median(values);
}

auto per_vs(collected const& c, auto field) -> double
{
  std::vector<double> values;
  for(auto const& one : c.counters)
  {
    values.push_back(static_cast<double>(field(one)) / c.virtual_s);
  }
  return median(values);
}

struct fit
{
  double slope{};
  double intercept{};
  double slope_error{};
  double max_residual{};
};

auto least_squares(std::vector<std::pair<double, double>> const& points) -> fit
{
  auto const n = static_cast<double>(points.size());
  double     sx{}, sy{}, sxx{}, sxy{};
  for(auto const& [x, y] : points)
  {
    sx += x;
    sy += y;
    sxx += x * x;
    sxy += x * y;
  }
  fit        out;
  auto const denominator = n * sxx - sx * sx;
  out.slope              = (n * sxy - sx * sy) / denominator;
  out.intercept          = (sy - out.slope * sx) / n;
  double squares{};
  for(auto const& [x, y] : points)
  {
    auto const residual = y - (out.intercept + out.slope * x);
    squares += residual * residual;
    out.max_residual = std::max(out.max_residual, std::abs(residual));
  }
  auto const variance = points.size() > 2 ? squares / (n - 2) : 0.0;
  out.slope_error     = std::sqrt(variance * n / denominator);
  return out;
}

void summary(std::vector<row> const& chosen, std::map<std::string, collected> const& results)
{
  std::println(
      "\n| row | median wall s/vs | min | max | spread % | entries/vs | runs/vs | runs/entry | "
      "hooked stores/vs | stores/entry | ctl calls/vs | ctl/entry | ctl/store | translations/vs | "
      "buffer flushes/vs |{}",
      end_names());
  std::println("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|{}", [] {
    std::string bars;
    for(std::size_t index = 0; index < core::engine_end_count; ++index)
    {
      bars += "---|";
    }
    return bars;
  }());
  for(auto const& r : chosen)
  {
    auto const& c       = results.at(r.name);
    auto const  md      = median(c.per_vs);
    auto const  lo      = *std::ranges::min_element(c.per_vs);
    auto const  hi      = *std::ranges::max_element(c.per_vs);
    auto const  entries = per_vs(c, [](auto const& k) { return k.entries; });
    auto const  runs    = per_vs(c, [](auto const& k) { return k.engine_runs; });
    auto const  stores  = per_vs(c, [](auto const& k) { return k.guest_stores_hooked; });
    auto const  calls =
        per_vs(c, [](auto const& k) { return k.remove_calls_in_engine + k.remove_calls_direct; });
    auto const  ratio = [](double a, double b) { return b == 0 ? 0.0 : a / b; };
    std::string ends;
    for(std::size_t index = 0; index < core::engine_end_count; ++index)
    {
      ends += std::format(" {:.0f} |", per_vs(c, [index](auto const& k) { return k.ends[index]; }));
    }
    std::println(
        "| {} | {:.4f} | {:.4f} | {:.4f} | {:.1f} | {:.0f} | {:.0f} | {:.2f} | {:.0f} | {:.2f} | "
        "{:.0f} | {:.2f} | {:.2f} | {:.0f} | {:.1f} |{}",
        r.name, md, lo, hi, (hi - lo) / md * 100, entries, runs, ratio(runs, entries), stores,
        ratio(stores, entries), calls, ratio(calls, entries), ratio(calls, stores),
        translated_per_vs(c, &translation_counts::translations),
        translated_per_vs(c, &translation_counts::flushes), ends);
  }
  std::println(
      "\n| slope over | us/entry | intercept s/vs | slope error us/entry | error % | "
      "max residual s/vs |");
  std::println("|---|---|---|---|---|---|");
  for(auto const* entry : {"irq_rate", "irq_wfi"})
  {
    for(std::uint32_t const stores : {0u, 8u})
    {
      std::vector<std::pair<double, double>> points;
      for(auto const& r : chosen)
      {
        if(r.entry == entry and r.stores == stores and r.rate != 0)
        {
          auto const& c = results.at(r.name);
          points.emplace_back(per_vs(c, [](auto const& k) { return k.entries; }), median(c.per_vs));
        }
      }
      if(points.size() < 2)
      {
        continue;
      }
      auto const f = least_squares(points);
      std::println(
          "| {}/s{} | {:.3f} | {:.4f} | {:.3f} | {:.1f} | {:.4f} |", entry, stores, f.slope * 1e6,
          f.intercept, f.slope_error * 1e6, f.slope_error / f.slope * 100, f.max_residual);
    }
  }
  std::fflush(stdout);
}

constexpr std::size_t snapshot_cycles = 200;
constexpr auto        snapshot_row    = std::string_view{"snapshot"};

auto measure_snapshot(options const& how) -> double
{
  lone m{
      {.name = std::string{snapshot_row}, .entry = "irq_rate"}
  };
  m.run_to(how.warmup_ms * ms_ps);
  auto const from = clock_type::now();
  for(std::size_t cycle = 0; cycle < snapshot_cycles; ++cycle)
  {
    auto const bytes = core::encode_snapshot(m.target->snapshot().data());
    m.target->restore(core::snapshot{core::decode_snapshot(bytes)});
  }
  auto const wall = std::chrono::duration<double, std::micro>(clock_type::now() - from).count();
  return wall / static_cast<double>(snapshot_cycles);
}

void bench_snapshot(options const& how)
{
  std::vector<double> samples;
  for(std::int64_t run = 0; run < how.runs; ++run)
  {
    samples.push_back(measure_snapshot(how));
    std::println("run={} row={} us_per_cycle={:.3f}", run, snapshot_row, samples.back());
    std::fflush(stdout);
  }
  std::println(
      "\n| row | median us/cycle | min | max |\n|---|---|---|---|\n| {} | {:.3f} | {:.3f} | {:.3f} "
      "|",
      snapshot_row, median(samples), *std::ranges::min_element(samples),
      *std::ranges::max_element(samples));
  std::fflush(stdout);
}

constexpr std::uint32_t flush_pages = 16;
constexpr std::int64_t  flush_calls = 20'000;

auto flush_probe(bool flush) -> int
{
  lone const m{
      {.name = "flush", .entry = "irq_rate"}
  };
  constexpr popcorn::address             code = 0x2000'0400;
  constexpr std::array<std::uint16_t, 7> loop{
      0x2200 | flush_pages, 0x4620, 0x6001, 0x1940, 0x3a01, 0xd1fb, 0xbe00};
  for(std::size_t index = 0; index < loop.size(); ++index)
  {
    m.write(code + 2 * static_cast<popcorn::address>(index), loop[index], 2);
  }
  auto regs = m.target->regs();
  regs.write(*regs.find("r4"), 0x2003'0000);
  regs.write(*regs.find("r5"), 0x400);
  auto&         services = core::machine_internals::services(*m.target);
  std::uint64_t ran      = 0;
  for(std::int64_t call = 0; call < flush_calls; ++call)
  {
    if(flush)
    {
      services.memory_policy_changed();
    }
    regs.write(*regs.find("pc"), code | 1u);
    auto const result = m.target->run_slice(
        {.max_instructions = icount{4 * flush_pages + 4}, .wall_budget = std::chrono::seconds{60}});
    if(not result.stopped or result.stopped->reason != popcorn::stop_reason::user)
    {
      throw std::runtime_error{"the flush probe loop did not reach its breakpoint"};
    }
    ++ran;
  }
  std::println(
      "# flush-probe flush={} calls={} pages={} chained={}", flush ? 1 : 0, ran, flush_pages,
      core::machine_internals::chained(*m.target) ? 1 : 0);
  return 0;
}

auto bench(options const& how) -> int
{
  if(how.flush_probe)
  {
    return flush_probe(*how.flush_probe);
  }
  std::println(
      "# bench-irq runs={} virtual_ms={} warmup_ms={} spin_threshold=0 chain_member={}", how.runs,
      how.virtual_ms, how.warmup_ms, how.chain_member ? 1 : 0);
  std::println("# build {} compiler=gcc {}", POPCORN_BENCH_BUILD, __VERSION__);
  env_line();
  if(how.dump_dir)
  {
    std::filesystem::create_directories(*how.dump_dir);
  }
  auto const named = [&](std::string_view name) {
    return how.only
       and std::ranges::contains(
               std::views::split(*how.only, ',') | std::views::transform([](auto part) {
                 return std::string_view{part.begin(), part.end()};
               }),
               name);
  };
  if(named(snapshot_row))
  {
    bench_snapshot(how);
  }
  std::vector<row> chosen;
  for(auto const& r : rows())
  {
    if(not how.only or named(r.name))
    {
      chosen.push_back(r);
    }
  }
  if(chosen.empty())
  {
    env_line();
    return 0;
  }
  std::map<std::string, collected>   results;
  std::map<std::string, std::string> references;
  bool                               mismatch = false;
  for(std::int64_t run = 0; run < how.runs; ++run)
  {
    for(auto const& r : chosen)
    {
      auto const  out       = measure(how, r);
      auto const& reference = references.try_emplace(r.name, out.dump).first->second;
      auto const  same      = out.dump == reference;
      mismatch              = mismatch or not same;
      if(how.dump_dir)
      {
        auto file = r.name;
        std::ranges::replace(file, '/', '-');
        std::ofstream{std::format("{}/{}-{}.bin", *how.dump_dir, file, run), std::ios::binary}
            << out.dump;
        std::ofstream{std::format("{}/{}-{}.snap", *how.dump_dir, file, run), std::ios::binary}
            .write(
                reinterpret_cast<char const*>(out.snapshot.data()),
                static_cast<std::streamsize>(out.snapshot.size()));
      }
      fnv hash;
      for(auto const c : out.dump)
      {
        hash.mix(static_cast<unsigned char>(c));
      }
      auto& c     = results[r.name];
      c.virtual_s = out.virtual_s;
      c.per_vs.push_back(out.wall / out.virtual_s);
      c.counters.push_back(out.counters);
      c.translated.push_back(out.translated);
      std::println(
          "run={} row={} wall_s={:.4f} wall_per_vs={:.4f} entries={} engine_runs={} "
          "hooked_stores={} translations={} buffer_flushes={} dump={:016x} same={}",
          run, r.name, out.wall, out.wall / out.virtual_s, out.counters.entries,
          out.counters.engine_runs, out.counters.guest_stores_hooked, out.translated.translations,
          out.translated.flushes, hash.value, same ? "yes" : "NO");
      std::fflush(stdout);
    }
  }
  summary(chosen, results);
  env_line();
  if(mismatch)
  {
    std::println("MISMATCH: a run's dump differs from the first run's of its row");
    return 2;
  }
  return 0;
}
}

auto main(int argc, char** argv) -> int
{
  try
  {
    return bench(parse(std::vector<std::string_view>(argv + 1, argv + argc)));
  }
  catch(std::exception const& e)
  {
    std::println(stderr, "error: {}", e.what());
    return 1;
  }
}
