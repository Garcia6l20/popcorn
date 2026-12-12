#include "cortex_m.hpp"

#include "exceptions.hpp"
#include "registers.hpp"
#include "systick.hpp"
#include "tpiu.hpp"

#include <popcorn/arch/armv8m/thumb.hpp>
#include <popcorn/core/clock.hpp>
#include <popcorn/core/errors.hpp>
#include <popcorn/core/services.hpp>

#include <reflex/serde/bson.hpp>

#include <unicorn/unicorn.h>

/**
 * @limits core
 *
 * @group all deviation "Reset vector read"
 * A reset vector read the bus refuses, from unmapped memory or through a firewall, raises
 * `emulation_error`, "cortex_m reset: no vector table at ...", when the `Machine` is built or
 * reset. Silicon takes a lockup in HardFault with HFSR.VECTTBL set, IPSR 0 and the PC at
 * 0xEFFFFFFE (DDI0553B B3.33.2 RBHVG).
 *
 * @group all deviation "Unaligned device access"
 * An unaligned access to device memory reaches the model split into aligned accesses and raises
 * no fault. An `ldr.w` at offset 0x59 reads 0x58 and 0x5c, and an `str.w` there writes four
 * bytes from 0x59 to 0x5c, so it also touches the next register. Silicon raises an UNALIGNED
 * UsageFault. The check needs a hook on every load and store and costs about 38 percent of the
 * run time, so the core leaves it out. CMSIS register access is always aligned.
 *
 * @group u5,h5 deviation "Store across a security boundary"
 * A Non-secure store not aligned to its size, an unaligned STR or STRH or a word-aligned D register
 * of VSTR, VSTM or VPUSH, whose last bytes are Secure or Non-secure callable takes the SecureFault
 * with SFAR at its first such byte and writes none of its bytes. The ARMv8-M pseudocode, DDI0553B
 * E2.1.302 MemU_with_priv, writes the bytes of an unaligned store below the boundary first, and
 * silicon is inferred to do the same. Its VSTR, C2.4.483, and VSTM, C2.4.482, store a D register
 * as two words, the lower address first, and VSTM stores its lower registers first. popcorn writes
 * neither word of the crossing D register. A load takes the same fault and leaves its register
 * unchanged, as on silicon.
 *
 * @group u5,h5 rule "ID_PFR1 follows TrustZone"
 * On a Cortex-M33 ID_PFR1, 0xE000ED44, reads 0x200 with TrustZone off and 0x210 with TrustZone on,
 * the Security field, bits 7:4, being 0b0000 or 0b0001. 0x200 is measured on an STM32U575
 * NUCLEO-U575ZI-Q and an STM32H573I-DK, both with TZEN 0, read through the debugger with the core
 * halted, 3 runs each. The TZEN 1 value 0x210 is inferred from DDI0553B D1.2.141, where 0b0001
 * means "Security Extension implemented" and 0b0011 adds the state handling instructions VSCCLRM,
 * CLRM, FPCXT access and the disabling of SG Thread mode re-entrancy. The Cortex-M33 TRM r1p0
 * gives 0b0011 in the note of Table 3-1 and 0b0001 in footnote 3 of Table 3-2. With TrustZone on
 * the other ID words read as with it off, inferred.
 *
 * @group all deviation "Stop time of a time bound"
 * A run bounded in virtual time stops at the first instruction whose time is at or past the
 * bound, since time advances in whole core instruction periods. The stop is up to one core period
 * late, 250 ns at the 4 MHz MSI reset clock, also when an idle core in WFI sleeps to the bound.
 */

#include <algorithm>
#include <charconv>
#include <format>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

namespace popcorn::arch::armv8m
{
namespace
{
constexpr std::uint32_t excp_swi            = 2;
constexpr std::uint32_t excp_bkpt           = 7;
constexpr std::uint32_t excp_exception_exit = 8;
constexpr std::uint32_t reset_lr            = 0xffff'ffff;
constexpr std::uint32_t fnc_return          = 0xfeff'ffff;
constexpr std::uint32_t xpsr_thumb          = 0x0100'0000;
constexpr std::uint32_t epsr_it_left        = 0x0600'0c00;
constexpr std::uint32_t epsr_it_all         = 0x0600'fc00;
constexpr std::uint32_t ccr_reset           = 0x0000'0201;
constexpr std::uint32_t fpccr_reset         = 0xc000'0000;
constexpr std::uint32_t fpccr_aspen         = 0x8000'0000;
constexpr std::uint32_t fpccr_s             = 0x0000'0004;

auto profile_of(core_desc const& core) -> profile
{
  auto const found = find_profile(core.cpu);
  if(not found)
  {
    throw config_error(
        "description", 0, "core.cpu",
        std::format("a core the Cortex-M module implements, such as CM33, not {}", core.cpu));
  }
  return *found;
}

auto cpuid_of(core_desc const& core, profile const& found) -> std::uint32_t
{
  auto const& text     = core.revision;
  auto const  p        = text.find('p');
  auto        variant  = 0u;
  auto        revision = 0u;
  auto const  parse    = [](std::string_view digits, unsigned& out) {
    auto const [end, err] = std::from_chars(digits.data(), digits.data() + digits.size(), out);
    return err == std::errc{}
       and end == digits.data() + digits.size()
       and not digits.empty()
       and out < 16;
  };
  if(not text.starts_with('r')
     or p == std::string::npos
     or not parse(std::string_view{text}.substr(1, p - 1), variant)
     or not parse(std::string_view{text}.substr(p + 1), revision))
  {
    throw config_error(
        "description", 0, "core.revision",
        std::format("a revision spelled rNpM, such as r0p4, not {}", text));
  }
  return 0x41u << 24 | variant << 20 | 0xfu << 16 | std::uint32_t{found.cpuid_part} << 4 | revision;
}

void require(uc_err err, std::string_view what)
{
  if(err != UC_ERR_OK)
  {
    throw emulation_error(std::format("cortex_m {}: {}", what, uc_strerror(err)));
  }
}

auto bit_words(std::uint32_t count) -> std::vector<std::uint32_t>
{
  return std::vector<std::uint32_t>((count + 31) / 32, 0);
}

}

auto cortex_m::mmio_read(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    uc_mem_attrs  attrs,
    void*         user) noexcept -> std::uint64_t
{
  core::machine_services::engine_callback const entry{
      static_cast<window_user const*>(user)->self->context_->services};
  auto const& access   = *static_cast<window_user const*>(user);
  access.self->access_ = attrs;
  try
  {
    if(access.self->space_.rule_of(access.which, static_cast<std::uint32_t>(offset), false)
       == access_rule::fault)
    {
      access.self->refuse_access();
      return 0;
    }
    return access.self->space_.read(access.which, static_cast<std::uint32_t>(offset), size);
  }
  catch(...)
  {
    access.self->keep_failure(std::current_exception());
    return 0;
  }
}

void cortex_m::mmio_write(
    uc_struct*,
    std::uint64_t offset,
    unsigned      size,
    std::uint64_t value,
    uc_mem_attrs  attrs,
    void*         user) noexcept
{
  core::machine_services::engine_callback const entry{
      static_cast<window_user const*>(user)->self->context_->services};
  auto const& access   = *static_cast<window_user const*>(user);
  access.self->access_ = attrs;
  try
  {
    auto&      self = *access.self;
    auto const rule = self.space_.rule_of(access.which, static_cast<std::uint32_t>(offset), true);
    if(rule != access_rule::allow)
    {
      if(rule == access_rule::fault)
      {
        self.refuse_access();
      }
      return;
    }
    auto const was = self.pending() and self.deliverable_now();
    self.space_.write(
        access.which, static_cast<std::uint32_t>(offset), size, static_cast<std::uint32_t>(value));
    if(not was and self.pending() and self.deliverable_now())
    {
      self.context_->services.end_after_instruction();
    }
  }
  catch(...)
  {
    access.self->keep_failure(std::current_exception());
  }
}

void cortex_m::refuse_access()
{
  require(uc_ctl_refuse_mmio(engine_handle()), "refusing an unprivileged system space access");
}

cortex_m::cortex_m(core_desc const& core)
    : profile_{profile_of(core)}, core_{core}, cpuid_{cpuid_of(core, profile_)}
{}

cortex_m::~cortex_m() = default;

void cortex_m::context_free::operator()(uc_context* saved) const noexcept
{
  uc_context_free(saved);
}

auto cortex_m::engine() const -> engine_spec
{
  return {
      .arch      = UC_ARCH_ARM,
      .mode      = UC_MODE_THUMB | (profile_.mclass_mode ? UC_MODE_MCLASS : 0),
      .cpu_model = profile_.engine_model,
  };
}

void cortex_m::attach(arch_context const& ctx)
{
  for(auto const& unit : ctx.description.peripherals)
  {
    auto const first = std::uint64_t{unit.base};
    auto const last  = first + unit.size;
    for(auto const base : window_bases)
    {
      if(first < std::uint64_t{base} + window_size and base < last)
      {
        throw config_error(
            ctx.description.part, 0, std::format("peripherals.{}", unit.name),
            std::format(
                "no peripheral in the core's system space, {:#010x}-{:#010x}, served by the "
                "Cortex-M module",
                base, base + window_size - 1));
      }
    }
  }
  context_.emplace(ctx);
  tpiu_reset(state_.scs);
  trustzone_     = ctx.trustzone;
  auto const map = [&](window which, address base) {
    auto& user = windows_[static_cast<std::size_t>(which)];
    user       = {.self = this, .which = which};
    require(
        uc_mmio_map_attrs(ctx.engine, base, window_size, &mmio_read, &user, &mmio_write, &user),
        std::format("mapping the system space at {:#010x}", base));
  };
  for(auto const [index, base] : std::views::enumerate(window_bases))
  {
    map(static_cast<window>(index), base);
  }
  if(trustzone())
  {
    map(window::scs_nonsecure, scs_nonsecure_base);
    attach_security();
  }
  uc_hook wfi = 0;
  require(
      uc_hook_add(
          ctx.engine, &wfi, UC_HOOK_INSN, reinterpret_cast<void*>(&wfi_hook), this, 1, 0,
          UC_ARM_INS_WFI),
      "adding the WFI hook, popcorn needs the pinned Unicorn fork");
  uc_context* saved = nullptr;
  require(uc_context_alloc(ctx.engine, &saved), "allocating the pristine context");
  pristine_.reset(saved);
  require(uc_context_save(ctx.engine, saved), "saving the pristine context");
}

auto cortex_m::debug_block_serves(address addr, std::uint8_t size) const noexcept -> bool
{
  return tpiu_serves(profile_, addr, size);
}

auto cortex_m::debug_block_read(
    address        addr,
    std::uint8_t   size,
    bus_attrs      attrs,
    std::uint32_t& value) noexcept -> debug_access
{
  auto const read = tpiu_read(profile_, state_.scs, addr, size, attrs);
  if(not read)
  {
    return debug_access::unserved;
  }
  value = *read;
  return debug_access::served;
}

auto cortex_m::debug_block_write(
    address       addr,
    std::uint8_t  size,
    std::uint32_t value,
    bus_attrs     attrs) noexcept -> debug_access
{
  return tpiu_write(profile_, state_.scs, addr, size, value, attrs) ? debug_access::served
                                                                    : debug_access::unserved;
}

auto cortex_m::unprivileged_access_faults(address addr) const noexcept -> bool
{
  return addr >= external_ppb_first and addr <= external_ppb_last;
}

auto cortex_m::reset_state(address vector_table) const -> state
{
  auto const count = exception_count();
  state      fresh{};
  fresh.exceptions = {
      .priority = std::vector<std::uint8_t>(count, 0),
      .enabled  = bit_words(count),
      .pending  = bit_words(count),
      .active   = bit_words(count),
      .level    = bit_words(count),
  };
  fresh.scs.vtor     = vector_table;
  fresh.scs.ccr      = v7() ? ccr_stkalign : ccr_reset;
  fresh.scs.fpccr    = core_.fpu ? fpccr_reset : 0;
  fresh.scs.mpu_rbar = std::vector<std::uint32_t>(mpu_regions_of(security::secure), 0);
  fresh.scs.mpu_rlar = std::vector<std::uint32_t>(mpu_regions_of(security::secure), 0);
  tpiu_reset(fresh.scs);
  auto const retained = debug_domain_retained(reset_cause_);
  if(retained)
  {
    debug_domain_keep(profile_, fresh.scs, state_.scs);
  }
  if(trustzone())
  {
    auto& ns                           = fresh.scs.nonsecure;
    ns.ccr                             = ccr_reset;
    ns.fpccr                           = core_.fpu ? fpccr_aspen : 0;
    ns.mpu_rbar                        = std::vector<std::uint32_t>(core_.mpu_regions, 0);
    ns.mpu_rlar                        = std::vector<std::uint32_t>(core_.mpu_regions, 0);
    fresh.scs.sau_rbar                 = std::vector<std::uint32_t>(core_.sau_regions, 0);
    fresh.scs.sau_rlar                 = std::vector<std::uint32_t>(core_.sau_regions, 0);
    fresh.exceptions.targets_nonsecure = bit_words(count);
  }

  auto const origin = context_->clock.now().value;
  fresh.cyccnt      = {
      .base   = retained and profile_.arch == architecture::v8m_main ? cyccnt_carry_ : 0,
      .anchor = origin};
  fresh.ref_origin               = origin;
  fresh.systick.anchor           = origin;
  fresh.systick_nonsecure.anchor = origin;
  return fresh;
}

void cortex_m::reset_cause(reset_kind kind)
{
  reset_cause_ = kind;
  cyccnt_carry_ =
      debug_domain_retained(kind) and profile_.arch == architecture::v8m_main ? read_cyccnt() : 0;
}

void cortex_m::reset(address reset_vector)
{
  rethrow_failure();
  auto* const engine = engine_handle();
  require(uc_context_restore(engine, pristine_.get()), "restoring the pristine context");
  auto&      services = context_->services;
  auto const sp       = services.read(reset_vector, 4, initiator::cpu);
  auto const entry    = services.read(reset_vector + 4, 4, initiator::cpu);
  if(not sp or not entry)
  {
    throw emulation_error(std::format("cortex_m reset: no vector table at {:#010x}", reset_vector));
  }
  state_ = reset_state(reset_vector);
  ++generation_;
  for(auto const& reg : registers())
  {
    if(reg.name.starts_with('r') or reg.name.starts_with('s') or reg.name == "fpscr")
    {
      write(reg.engine_id, 0);
    }
  }
  write(UC_ARM_REG_LR, reset_lr);
  write(UC_ARM_REG_XPSR_NZCVQG, (*entry & 1u) != 0 ? xpsr_thumb : 0u);
  write(UC_ARM_REG_PC, *entry);
  state_.special = {.msp = *sp & ~3u};
  if(trustzone())
  {
    apply_security(false);
  }
  else
  {
    set_context(engine, state_.special, stack_limits());
  }
  set_pending(false);
}

auto cortex_m::deliver_pending() -> trap_result
{
  rethrow_failure();
  wake_if_due();
  if(trustzone())
  {
    return deliver_banked();
  }
  auto const best = best_pending_number(state_.exceptions, state_.call_masked);
  if(best == 0
     or group_priority(priority_of(state_.exceptions, best), state_.scs.prigroup)
            >= one_bank_priority(false))
  {
    return trap_result::resume();
  }
  return enter_as<false>(best, security::secure);
}

auto cortex_m::deliverable_now() const -> bool
{
  if(trustzone())
  {
    return banked_deliverable();
  }
  auto const best = best_pending_number(state_.exceptions, state_.call_masked);
  return best != 0
     and group_priority(priority_of(state_.exceptions, best), state_.scs.prigroup)
             < one_bank_priority(false);
}

auto cortex_m::would_preempt(std::uint32_t number) const -> bool
{
  return preempts(number);
}

auto cortex_m::current_priority(bool ignore_primask) const -> int
{
  return trustzone() ? banked_priority(ignore_primask) : one_bank_priority(ignore_primask);
}

[[gnu::aligned(64)]] auto cortex_m::one_bank_priority(bool ignore_primask) const -> int
{
  std::array<int, 3>           ids{UC_ARM_REG_PRIMASK, UC_ARM_REG_BASEPRI, UC_ARM_REG_FAULTMASK};
  std::array<std::uint32_t, 3> held{};
  std::array<void*, 3>         out{&held[0], &held[1], &held[2]};
  require(
      uc_reg_read_batch(engine_handle(), ids.data(), out.data(), static_cast<int>(ids.size())),
      "reading the priority masks");
  return execution_priority(
      state_.exceptions, state_.scs.prigroup,
      {.primask   = not ignore_primask and (held[0] & 1u) != 0,
       .basepri   = static_cast<std::uint8_t>(held[1]),
       .faultmask = (held[2] & 1u) != 0});
}

auto cortex_m::thread_mode() const -> bool
{
  return (read(UC_ARM_REG_IPSR) & 0x1ffu) == 0;
}

auto cortex_m::privileged() const -> bool
{
  return (read(UC_ARM_REG_IPSR) & 0x1ffu) != 0 or (read(UC_ARM_REG_CONTROL) & 1u) == 0;
}

auto cortex_m::preempts(std::uint32_t number) const -> bool
{
  if(trustzone())
  {
    return preempts(
        number, exception_target(state_.exceptions, priority_config(), number, current_security()));
  }
  return group_priority(priority_of(state_.exceptions, number), state_.scs.prigroup)
       < one_bank_priority(false);
}

auto cortex_m::preempts(std::uint32_t number, security state) const -> bool
{
  return exception_priority(state_.exceptions, priority_config(), number, state, true)
       < current_priority();
}

[[gnu::noinline]] auto cortex_m::raise(std::uint32_t number, address at) -> trap_result
{
  auto const config  = priority_config();
  auto const current = current_priority();
  auto const state   = exception_target(state_.exceptions, config, number, current_security());
  if(exception_priority(state_.exceptions, config, number, state, true) < current)
  {
    pend(number, state);
    return trap_result::resume();
  }
  auto const escalated = exception_target(state_.exceptions, config, exc_hardfault, state);
  if(exception_priority(state_.exceptions, config, exc_hardfault, escalated, true) < current)
  {
    state_.scs.hfsr |= hfsr_forced;
    pend(exc_hardfault, escalated);
    return trap_result::resume();
  }
  write(UC_ARM_REG_PC, at | 1u);
  return trap_result::fault(
      {.kind          = fault_kind::hard,
       .fault_address = at,
       .status        = state_.scs.cfsr,
       .detail        = state_.scs.hfsr});
}

void cortex_m::set_irq_line(std::uint32_t source, bool active)
{
  auto const number = 16 + source;
  contract_assert(number < exception_count());
  drive_line(number, active);
}

void cortex_m::set_nmi_line(bool active)
{
  drive_line(exc_nmi, active);
}

void cortex_m::drive_line(std::uint32_t number, bool active)
{
  auto&      exceptions = state_.exceptions;
  auto const was        = test_bit(exceptions.level, number);
  put_bit(exceptions.level, number, active);
  if(active and not was)
  {
    note_pending(number);
    put_bit(exceptions.pending, number, true);
  }
  refresh_pending();
}

auto cortex_m::on_interrupt(std::uint32_t intno) -> trap_result
{
  if(intno == excp_exception_exit)
  {
    return exception_return();
  }
  if(intno == excp_swi)
  {
    return raise(exc_svcall, pc() - 2);
  }
  if(intno == excp_bkpt)
  {
    write(UC_ARM_REG_PC, (pc() + 2) | 1u);
    return trap_result::stop(stop_reason::user);
  }
  return engine_fault(intno);
}

auto cortex_m::return_interrupt() const -> std::optional<std::uint32_t>
{
  auto const value = read(UC_ARM_REG_PC);
  if(trustzone() and (value | 1u) == fnc_return)
  {
    return excp_exception_exit;
  }
  if(thread_mode() or (value & 0xff00'0000u) != 0xff00'0000u)
  {
    return std::nullopt;
  }
  return excp_exception_exit;
}

auto cortex_m::interrupt_returns(std::uint32_t intno, address frame_return) const -> bool
{
  return intno == excp_exception_exit
     and not thread_mode()
     and valid_return(frame_return | 1u)
     and valid_return(read(UC_ARM_REG_PC) | 1u);
}

auto cortex_m::idle() const -> bool
{
  rethrow_failure();
  return sleeping();
}

auto cortex_m::idle_reason() const -> std::uint8_t
{
  if(not state_.sleep)
  {
    return 0;
  }
  return static_cast<std::uint8_t>(std::to_underlying(state_.sleep->kind) + 1);
}

auto cortex_m::pc() const -> address
{
  auto const at = raw_pc();
  return state_.sleep and state_.sleep->size != 0 and at == state_.sleep->at
           ? at + state_.sleep->size
           : at;
}

auto cortex_m::halfwords(address from, address to) const
    -> std::optional<std::span<std::uint16_t const>>
{
  if(to < from or (to - from) % 2 != 0)
  {
    return std::nullopt;
  }
  halfwords_.resize((to - from) / 2);
  if(not halfwords_.empty()
     and not context_->services.read_block(
         from, std::as_writable_bytes(std::span{halfwords_}), initiator::debugger))
  {
    return std::nullopt;
  }
  return std::span<std::uint16_t const>{halfwords_};
}

auto cortex_m::instructions_between(address from, address to) const -> std::optional<std::uint32_t>
{
  auto const code = halfwords(from, to);
  if(not code)
  {
    return std::nullopt;
  }
  std::uint32_t count = 0;
  std::size_t   at    = 0;
  for(; at < code->size(); ++count)
  {
    at += thumb::size((*code)[at]) / 2;
  }
  if(at != code->size())
  {
    return std::nullopt;
  }
  return count;
}

auto cortex_m::inside_it_block(address from, address to) const -> bool
{
  auto const code = halfwords(from, to);
  if(not code)
  {
    return false;
  }
  std::uint8_t covered = 0;
  for(std::size_t at = 0; at < code->size();)
  {
    auto const        first = (*code)[at];
    thumb::insn const insn{
        .at = from + static_cast<address>(2 * at), .bits = first, .size = thumb::size(first)};
    if(at + insn.size / 2 > code->size())
    {
      return false;
    }
    if(covered != 0)
    {
      --covered;
    }
    else if(thumb::is_it(insn))
    {
      covered = thumb::it_length(insn);
    }
    at += insn.size / 2;
  }
  return covered != 0;
}

auto cortex_m::in_it_block() const -> bool
{
  return (read(UC_ARM_REG_EPSR) & epsr_it_left) != 0;
}

void cortex_m::leave_it_block()
{
  if(auto const epsr = read(UC_ARM_REG_EPSR); (epsr & epsr_it_all) != 0)
  {
    write(UC_ARM_REG_EPSR, epsr & ~epsr_it_all);
  }
}

auto cortex_m::ends_block_before(address from, address to) const -> std::optional<bool>
{
  auto const code = halfwords(from, to);
  if(not code)
  {
    return std::nullopt;
  }
  return thumb::last_ends_block(from, std::as_bytes(std::span{*code}));
}

auto cortex_m::resume_address() const -> address
{
  return static_cast<address>(
      host_register_value({.name = "pc", .engine_id = UC_ARM_REG_PC, .bits = 32}, pc()));
}

auto cortex_m::host_register_value(cpu_register const& reg, std::uint64_t value) const
    -> std::uint64_t
{
  if(reg.engine_id != UC_ARM_REG_PC)
  {
    return value;
  }
  auto const thumb = (read(UC_ARM_REG_XPSR) & xpsr_thumb) != 0 ? 1u : 0u;
  return (value & ~std::uint64_t{1}) | thumb;
}

auto cortex_m::translation_register(cpu_register const& reg) const -> bool
{
  return reg.engine_id == UC_ARM_REG_SECURE
      or reg.engine_id == UC_ARM_REG_CONTROL_S
      or reg.engine_id == UC_ARM_REG_CONTROL_NS
      or (reg.engine_id == UC_ARM_REG_CONTROL and trustzone());
}

auto cortex_m::registers() const -> std::span<cpu_register const>
{
  if(trustzone())
  {
    return core_.fpu ? std::span<cpu_register const>{fpu_trustzone_registers}
                     : std::span<cpu_register const>{integer_trustzone_registers};
  }
  return core_.fpu ? fpu_registers : integer_registers;
}

void cortex_m::save(std::vector<std::byte>& out) const
{
  auto saved                     = state_;
  saved.special                  = read_special(engine_handle(), stack_limits());
  saved.systick.generation_floor = generation_;
  if(trustzone())
  {
    saved.current = read_security(engine_handle());
    saved.other   = read_bank(
        engine_handle(),
        saved.current == security::secure ? security::nonsecure : security::secure);
    if(core_.fpu)
    {
      saved.scs.fpccr = (saved.scs.fpccr & ~fpccr_s) | (engine_fpccr_s() ? fpccr_s : 0u);
    }
  }
  std::vector<std::byte> bytes;
  reflex::serde::bson::serializer{bytes}.dump(saved);
  out.insert(out.end(), bytes.begin(), bytes.end());
}

void cortex_m::load(std::span<std::byte const> in)
{
  auto live = state_;
  state_    = reflex::serde::bson::deserializer{in}.load<state>();
  if(not trustzone())
  {
    set_context(engine_handle(), state_.special, stack_limits());
  }
  auto const restored = not in_call_;
  if(in_call_)
  {
    in_call_ = false;
    for(std::uint32_t number = exc_nmi; number < exception_count(); ++number)
    {
      if(synchronous(number))
      {
        put_bit(live.exceptions.pending, number, test_bit(state_.exceptions.pending, number));
      }
    }
    live.exceptions.active   = std::move(state_.exceptions.active);
    state_.exceptions        = std::move(live.exceptions);
    state_.scs               = std::move(live.scs);
    state_.systick           = live.systick;
    state_.systick_nonsecure = live.systick_nonsecure;
    state_.cyccnt            = live.cyccnt;
    state_.ref_origin        = live.ref_origin;
    for(auto number = exc_nmi; number < exception_count(); ++number)
    {
      if(level_sensitive(number) and test_bit(state_.exceptions.level, number))
      {
        put_bit(state_.exceptions.pending, number, true);
      }
    }
  }
  else
  {
    generation_ = state_.systick.generation_floor;
  }
  if(trustzone())
  {
    apply_security(restored);
  }
  else if(core_.fpu)
  {
    mirror_cpacr();
  }
  refresh_pending();
}

auto cortex_m::stack_limits() const noexcept -> bool
{
  return profile_.arch == architecture::v8m_main;
}

auto cortex_m::v7() const noexcept -> bool
{
  return profile_.arch == architecture::v7m;
}

auto cortex_m::access_attrs() const noexcept -> uc_mem_attrs
{
  return access_;
}

auto cortex_m::cpuid() const noexcept -> std::uint32_t
{
  return cpuid_;
}

auto cortex_m::exception_count() const noexcept -> std::uint32_t
{
  return 16u + core_.num_irqs;
}

auto cortex_m::is_pending(std::uint32_t number) const noexcept -> bool
{
  return test_bit(state_.exceptions.pending, number);
}

auto cortex_m::is_active(std::uint32_t number) const noexcept -> bool
{
  return test_bit(state_.exceptions.active, number);
}

auto cortex_m::is_enabled(std::uint32_t number) const noexcept -> bool
{
  return number < 16 ? number >= 2 : test_bit(state_.exceptions.enabled, number);
}

void cortex_m::set_exception_pending(std::uint32_t number, bool value)
{
  if(value)
  {
    note_pending(number);
  }
  else
  {
    drop_deferred(number, security::secure);
  }
  put_bit(state_.exceptions.pending, number, value);
  refresh_pending();
}

void cortex_m::set_exception_enabled(std::uint32_t number, bool value)
{
  put_bit(state_.exceptions.enabled, number, value);
  refresh_pending();
}

void cortex_m::keep_failure(std::exception_ptr failure) noexcept
{
  if(not failure_)
  {
    failure_ = std::move(failure);
  }
  if(context_)
  {
    context_->services.end_slice();
  }
}

auto cortex_m::engine_handle() const -> uc_struct*
{
  return context_->engine;
}

auto cortex_m::read(int engine_id) const -> std::uint32_t
{
  std::uint32_t value = 0;
  require(uc_reg_read(engine_handle(), engine_id, &value), "reading a register");
  return value;
}

void cortex_m::write(int engine_id, std::uint32_t value) const
{
  require(uc_reg_write(engine_handle(), engine_id, &value), "writing a register");
}

void cortex_m::refresh_pending() noexcept
{
  set_pending(
      any_pending(state_.exceptions, exception_count(), state_.call_masked)
      or any_nonsecure_pending(state_.exceptions, state_.call_masked));
}

void cortex_m::rethrow_failure() const
{
  if(failure_)
  {
    std::rethrow_exception(std::exchange(failure_, nullptr));
  }
}

}
