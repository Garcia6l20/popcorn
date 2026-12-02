#include "firewall_chain.hpp"

#include <algorithm>

namespace popcorn::core
{
firewall_chain::firewall_chain(periph::bus_firewall& first, bool peripherals)
    : members_{&first}, peripherals_{peripherals}, count_{1},
      peripheral_count_{peripherals ? 1u : 0u}
{}

auto firewall_chain::add(periph::bus_firewall& member) -> bool
{
  if(count_ == capacity)
  {
    return false;
  }
  auto const peripherals = member.filters_peripherals();
  members_[count_]       = &member;
  peripherals_[count_]   = peripherals;
  ++count_;
  peripheral_count_ += peripherals ? 1u : 0u;
  return true;
}

auto firewall_chain::members() const noexcept -> std::span<periph::bus_firewall* const>
{
  return {members_.data(), count_};
}

auto firewall_chain::peripheral_firewall() noexcept -> periph::bus_firewall*
{
  if(peripheral_count_ == 0)
  {
    return nullptr;
  }
  if(peripheral_count_ > 1)
  {
    return this;
  }
  auto const index = static_cast<std::size_t>(
      std::ranges::find(peripherals_.begin(), peripherals_.begin() + count_, true)
      - peripherals_.begin());
  return members_[index];
}

auto firewall_chain::check_peripheral(std::size_t unit, bus_attrs attrs, arch::memory_op op)
    -> periph::bus_verdict
{
  for(std::size_t index = 0; index < count_; ++index)
  {
    if(not peripherals_[index])
    {
      continue;
    }
    if(auto const verdict = members_[index]->check_peripheral(unit, attrs, op);
       verdict != periph::bus_verdict::allow)
    {
      return verdict;
    }
  }
  return periph::bus_verdict::allow;
}

auto firewall_chain::filters_peripherals() const -> bool
{
  return peripheral_count_ != 0;
}

auto firewall_chain::filters_memory() const -> bool
{
  return std::ranges::any_of(
      members(), [](auto const* member) { return member->filters_memory(); });
}

auto firewall_chain::memory_page(
    address         page,
    std::uint32_t   size,
    address         at,
    bus_attrs       attrs,
    arch::memory_op op) -> periph::page_verdict
{
  periph::page_verdict out{};
  for(auto* const member : members())
  {
    auto const one  = member->memory_page(page, size, at, attrs, op);
    out.filter_data = out.filter_data or one.filter_data;
    out.deny_fetch  = out.deny_fetch or one.deny_fetch;
    if(one.fetch_each)
    {
      out.fetch_window_shift = out.fetch_each
                                 ? std::min(out.fetch_window_shift, one.fetch_window_shift)
                                 : one.fetch_window_shift;
      out.fetch_each         = true;
    }
  }
  return out;
}

auto firewall_chain::check_memory(
    address         at,
    std::uint8_t    size,
    bus_attrs       attrs,
    arch::memory_op op) -> periph::bus_verdict
{
  for(auto* const member : members())
  {
    if(auto const verdict = member->check_memory(at, size, attrs, op);
       verdict != periph::bus_verdict::allow)
    {
      return verdict;
    }
  }
  return periph::bus_verdict::allow;
}

auto firewall_chain::allowed_extent(
    address         at,
    std::uint8_t    size,
    bus_attrs       attrs,
    arch::memory_op op) -> periph::memory_extent
{
  periph::memory_extent out{.first = 0, .last = ~address{}};
  for(auto* const member : members())
  {
    auto const one = member->allowed_extent(at, size, attrs, op);
    out.first      = std::max(out.first, one.first);
    out.last       = std::min(out.last, one.last);
  }
  return out;
}
}
