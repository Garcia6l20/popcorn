#include "machine_impl.hpp"

#include "engine.hpp"

#include <popcorn/core/errors.hpp>

#include <algorithm>
#include <cstring>
#include <exception>
#include <format>
#include <ranges>

namespace popcorn::core
{

void machine::require_view_access() const
{
  if(run_->running and not run_->in_handler)
  {
    throw machine_running("the machine is running a slice");
  }
}

auto memory_view::filtered() const noexcept -> bool
{
  return secure_.has_value();
}

auto memory_view::filtered_attrs(address addr) const -> std::optional<bus_attrs>
{
  return machine_->arch_->debug_attrs(addr, *secure_);
}

auto memory_view::read_filtered(address addr, std::span<std::byte> out) const
    -> std::expected<void, block_error>
{
  std::size_t done = 0;
  while(done < out.size())
  {
    auto const at    = static_cast<address>(addr + done);
    auto const size  = block_access_size(at, out.size() - done);
    auto const attrs = filtered_attrs(at);
    if(not attrs)
    {
      return std::unexpected(block_error{.error = bus_error::denied, .at = at});
    }
    auto const value = machine_->do_read(at, size, *attrs);
    if(not value)
    {
      return std::unexpected(block_error{.error = value.error(), .at = at});
    }
    scatter_le(out.subspan(done, size), *value);
    done += size;
  }
  return {};
}

auto memory_view::write_filtered(address addr, std::span<std::byte const> in) const
    -> std::expected<void, block_error>
{
  std::size_t done = 0;
  while(done < in.size())
  {
    auto const at    = static_cast<address>(addr + done);
    auto const size  = block_access_size(at, in.size() - done);
    auto const attrs = filtered_attrs(at);
    if(not attrs)
    {
      return std::unexpected(block_error{.error = bus_error::denied, .at = at});
    }
    if(auto const written = machine_->do_write(at, size, gather_le(in.subspan(done, size)), *attrs);
       not written)
    {
      return std::unexpected(block_error{.error = written.error(), .at = at});
    }
    done += size;
  }
  return {};
}

auto memory_view::read(address addr, std::uint8_t size) const
    -> std::expected<std::uint32_t, bus_error>
{
  machine_->require_view_access();
  machine_->run_->refuse_unmodelled(addr, size);
  if(filtered())
  {
    auto const attrs = filtered_attrs(addr);
    if(not attrs)
    {
      return std::unexpected(bus_error::denied);
    }
    return machine_->do_read(addr, size, *attrs);
  }
  return machine_->do_read(addr, size, bus_attrs{.by = initiator::debugger});
}

auto memory_view::is_plain_memory(address addr, std::uint8_t size) const noexcept -> bool
{
  return machine::mapped_region::find(machine_->memory_, addr, size) != nullptr;
}

auto memory_view::write(address addr, std::uint8_t size, std::uint32_t value) const
    -> std::expected<void, bus_error>
{
  machine_->require_view_access();
  machine_->run_->refuse_unmodelled(addr, size);
  if(filtered())
  {
    auto const attrs = filtered_attrs(addr);
    if(not attrs)
    {
      return std::unexpected(bus_error::denied);
    }
    return machine_->do_write(addr, size, value, *attrs);
  }
  return machine_->do_write(addr, size, value, bus_attrs{.by = initiator::debugger});
}

auto memory_view::read_block(address addr, std::span<std::byte> out) const
    -> std::expected<void, block_error>
{
  machine_->require_view_access();
  machine_->run_->refuse_unmodelled(addr, out.size());
  if(filtered())
  {
    return read_filtered(addr, out);
  }
  return machine_->do_read_block(addr, out, bus_attrs{.by = initiator::debugger});
}

auto memory_view::write_block(address addr, std::span<std::byte const> in) const
    -> std::expected<void, block_error>
{
  machine_->require_view_access();
  machine_->run_->refuse_unmodelled(addr, in.size());
  if(filtered())
  {
    return write_filtered(addr, in);
  }
  return machine_->do_write_block(addr, in, bus_attrs{.by = initiator::debugger});
}

auto register_view::list() const -> std::span<arch::cpu_register const>
{
  return machine_->arch_->registers();
}

auto register_view::find(std::string_view name) const -> std::optional<arch::cpu_register>
{
  auto const registers = list();
  auto const found     = std::ranges::find(registers, name, &arch::cpu_register::name);
  return found == registers.end() ? std::nullopt : std::optional{*found};
}

auto register_view::read(arch::cpu_register const& reg) const -> std::uint64_t
{
  machine_->require_view_access();
  auto* const engine = machine_->engine_.get();
  auto const  what   = std::format("reading register {}", reg.name);
  if(reg.bits > 32)
  {
    std::uint64_t value = 0;
    check(uc_reg_read(engine, reg.engine_id, &value), what);
    return value;
  }
  std::uint32_t value = 0;
  check(uc_reg_read(engine, reg.engine_id, &value), what);
  return value;
}

void register_view::write(arch::cpu_register const& reg, std::uint64_t value) const
{
  machine_->require_view_access();
  if(machine_->run_->running and machine_->arch_->translation_register(reg))
  {
    throw machine_running(
        std::format(
            "{} cannot be written from a handler: code already translated keeps the old value "
            "for the rest of the run, write it from a stop",
            reg.name));
  }
  machine_->run_->coverage.has_previous = false;
  auto* const engine                    = machine_->engine_.get();
  auto const  what                      = std::format("writing register {}", reg.name);
  auto const& run                       = *machine_->run_;
  auto const  from                      = machine_->arch_->pc();
  auto const  put                       = [engine, &reg, &what](std::uint64_t bits) {
    if(reg.bits > 32)
    {
      check(uc_reg_write(engine, reg.engine_id, &bits), what);
      return;
    }
    auto const narrow = static_cast<std::uint32_t>(bits);
    check(uc_reg_write(engine, reg.engine_id, &narrow), what);
  };
  put(machine_->arch_->host_register_value(reg, value));
  auto const to = machine_->arch_->pc();
  if(to == from)
  {
    return;
  }
  if(run.in_exception)
  {
    put(machine_->arch_->host_register_value(reg, from));
    machine_->run_->fail_after_exception(
        std::make_exception_ptr(emulation_error(
            std::format(
                "pc cannot be written during an exception entry or return: an exception entry or "
                "return sets pc, write pc to {:#010x} from a stop",
                to))));
    return;
  }
  if(run.exception_return)
  {
    put(machine_->arch_->host_register_value(reg, from));
    throw emulation_error(
        std::format(
            "pc cannot be written from a return hook that an exception return completes: the "
            "exception return sets pc, write pc to {:#010x} from a stop",
            to));
  }
  if(not run.in_engine)
  {
    machine_->arch_->leave_it_block();
    return;
  }
  if(not run.drops_pc_write(from))
  {
    return;
  }
  put(machine_->arch_->host_register_value(reg, from));
  if(run.exact_hook or run.pc_exact())
  {
    throw emulation_error(
        std::format(
            "pc cannot be written from a handler at {:#010x}, inside a Thumb IT block: the engine "
            "runs the block to its end, write pc to {:#010x} from a stop or after the block",
            from, to));
  }
  throw emulation_error(
      std::format(
          "pc cannot be written from a handler in the translated block at {:#010x}, which holds "
          "a Thumb IT block: the engine runs the block to its end, write pc to {:#010x} from a "
          "stop or after the block",
          run.block_pc, to));
}

auto machine::run_state::drops_pc_write(address at) const -> bool
{
  if(it == it_step::inside or arch->in_it_block())
  {
    return true;
  }
  if(exact_hook or stepping)
  {
    return false;
  }
  if(exact_write or exact_pc.users() != 0)
  {
    return exact_access and exact_access->pc == at and exact_access->in_it;
  }
  if(block_starts_inside_it())
  {
    return true;
  }
  for(address next = block_pc + 2; next < block_pc + max_insn_bytes * block_size; next += 2)
  {
    auto const before = arch->instructions_between(block_pc, next);
    if(before and *before >= block_size)
    {
      return false;
    }
    if(arch->inside_it_block(block_pc, next))
    {
      return true;
    }
  }
  return false;
}

auto machine::run_state::block_starts_inside_it() const -> bool
{
  std::uint32_t itstate = 0;
  return uc_ctl_access_tb_itstate(engine, &itstate) == UC_ERR_OK and (itstate & 0xfu) != 0;
}

auto register_view::pc() const -> address
{
  machine_->require_view_access();
  return machine_->arch_->pc();
}
}
