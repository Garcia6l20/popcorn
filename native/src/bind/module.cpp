// false positive on std::optional<std::string> move-assign in nanobind def_rw, PR 80635
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"

#include "../obs/profile_sink.hpp"
#include "description.hpp"
#include "devices.hpp"
#include "errors.hpp"
#include "fault_bits.hpp"
#include "image.hpp"
#include "machine.hpp"
#include "models.hpp"
#include "plugins.hpp"
#include "support.hpp"
#include "system.hpp"

#include <popcorn/arch/arch.hpp>
#include <popcorn/core/description.hpp>
#include <popcorn/core/types.hpp>
#include <popcorn/core/version.hpp>
#include <popcorn/periph/i2c.hpp>
#include <popcorn/periph/stm32/rng.hpp>

#include <reflex/py.hpp>

#include <nanobind/stl/array.h>
#include <nanobind/stl/map.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

#include <algorithm>
#include <cstdint>
#include <format>
#include <meta>
#include <string>
#include <utility>
#include <vector>

namespace nb = nanobind;
namespace py = reflex::py;

namespace popcorn::bind
{
[[= py::doc{"Version of popcorn and of the linked Unicorn commit."}]] auto version() -> std::string
{
  return std::string{core::version()};
}

[[= py::doc{"Most words the queue of the built-in RNG model holds."}]] auto rng_max_queued()
    -> std::uint64_t
{
  return periph::stm32::rng_max_queued;
}
}

namespace popcorn::bind::detail
{
/**
 * @brief The method groups of machine_handle, one member per distinct name in declaration order.
 *
 * Same list as reflex's bindable_method_groups, found by sorting the names instead of comparing
 * each against every group kept, which exceeds GCC's constexpr operation limit on this class.
 */
consteval auto machine_method_groups() -> std::vector<std::meta::info>
{
  namespace rd = reflex::py::detail;

  std::vector<std::meta::info> methods;
  std::vector<std::string>     names;
  for(auto const m : std::meta::members_of(^^machine_handle, std::meta::access_context::current()))
  {
    if(rd::is_bindable_method(m))
    {
      methods.push_back(m);
      names.push_back(reflex::meta::spelling_of(m));
    }
  }

  std::vector<std::size_t> order(methods.size());
  for(std::size_t i = 0; i < order.size(); ++i)
  {
    order[i] = i;
  }
  std::ranges::sort(order, [&](std::size_t a, std::size_t b) {
    return names[a] == names[b] ? a < b : names[a] < names[b];
  });

  std::vector<std::size_t> first;
  for(std::size_t i = 0; i < order.size(); ++i)
  {
    if(i == 0 or names[order[i]] != names[order[i - 1]])
    {
      first.push_back(order[i]);
    }
  }
  std::ranges::sort(first);

  std::vector<std::meta::info> groups;
  for(auto const i : first)
  {
    groups.push_back(methods[i]);
  }
  return groups;
}

/** @brief The method groups of machine_handle, computed once. */
inline constexpr auto machine_groups = std::define_static_array(machine_method_groups());

/** @brief Binds the @p Part th of @p Parts slices of the machine_handle method groups. */
template <std::size_t Part, std::size_t Parts>
void bind_machine_method_part(nb::class_<machine_handle>& c)
{
  namespace rd = reflex::py::detail;

  constexpr auto first = machine_groups.size() * Part / Parts;
  constexpr auto last  = machine_groups.size() * (Part + 1) / Parts;

  template for(constexpr auto group : machine_groups.subspan(first, last - first))
  {
    constexpr auto written = std::define_static_string(reflex::meta::spelling_of(group));
    constexpr auto name =
        std::define_static_string(rd::group_python_name(^^machine_handle, written).get());

    template for(constexpr auto o :
                 std::define_static_array(rd::bindable_overloads(^^machine_handle, written)))
    {
      rd::bind_overload<machine_handle, o>(c, name);
    }
  }
}
}

template <>
void reflex::py::detail::
    bind_methods<popcorn::bind::machine_handle, nanobind::class_<popcorn::bind::machine_handle>>(
        nanobind::class_<popcorn::bind::machine_handle>& c)
{
  popcorn::bind::detail::bind_machine_method_part<0, 4>(c);
  popcorn::bind::detail::bind_machine_method_part<1, 4>(c);
  popcorn::bind::detail::bind_machine_method_part<2, 4>(c);
  popcorn::bind::detail::bind_machine_method_part<3, 4>(c);
}

REFLEX_PY_MODULE(_core, m)
{
  popcorn::bind::detail::register_error_translator();
  popcorn::bind::detail::load_builtin_plugins();
  m.bind_enum<popcorn::stop_reason>("StopReason");
  m.bind_enum<popcorn::fault_kind>("FaultKind");
  m.bind_enum<popcorn::reset_kind>("ResetKind");
  m.bind_enum<popcorn::arch::float_abi>("FloatAbi");
  m.bind_enum<popcorn::arch::value_kind>("ValueKind");
  m.bind_enum<popcorn::arch::call_stack>("CallStack");
  m.bind<popcorn::arch::call_arg>("CallArg");
  m.bind<popcorn::arch::call_frame>("CallFrame");
  m.bind_enum<popcorn::initiator>("Initiator");
  m.bind_enum<popcorn::bind::memory_space>("MemorySpace");
  m.bind_enum<popcorn::bind::removed_entry>("RemovedEntry");
  m.bind_enum<popcorn::core::intercept_action>("InterceptAction");
  m.bind_enum<popcorn::core::watch_kind>("WatchKind");
  m.bind_enum<popcorn::core::watch_action>("WatchAction");
  m.bind<popcorn::core::intercept_result>("InterceptResult");
  m.bind<popcorn::core::watch_hit>("WatchHit");
  m.bind_enum<popcorn::core::condition::kind>("ConditionKind");
  m.bind_enum<popcorn::core::condition::op>("ConditionOp");
  m.bind<popcorn::core::condition>("MemoryCondition");
  m.bind_enum<popcorn::core::condition_set::mode>("ConditionMode");
  m.bind<popcorn::core::condition_set>("ConditionSet");
  m.bind_enum<popcorn::periph::stm32::pin_mode>("PinMode");
  m.bind_enum<popcorn::periph::stm32::analog_bank>("AdcBank");
  m.bind_enum<popcorn::periph::i2c_error>("I2CError");
  m.bind_enum<popcorn::periph::i2c_phase>("I2CPhase");
  m.bind_enum<popcorn::periph::uart_error>("UartError");
  m.bind_enum<popcorn::periph::usb::device_state>("UsbDeviceState");
  m.bind_enum<popcorn::periph::usb::transfer_status>("UsbTransferStatus");
  m.bind_enum<popcorn::core::log_kind>("LogKind");
  m.bind_enum<popcorn::core::pause_reason>("PauseReason");
  m.bind<popcorn::core::log_record>("LogRecord");
  m.bind_enum<popcorn::access>("Access");
  m.bind_enum<popcorn::write_effect>("WriteEffect");
  m.bind_enum<popcorn::read_effect>("ReadEffect");
  m.bind_enum<popcorn::cross_effect>("CrossEffect");
  m.bind_enum<popcorn::region_kind>("RegionKind");
  m.bind<popcorn::field_desc>("FieldDesc");
  m.bind<popcorn::register_desc>("RegisterDesc");
  m.bind<popcorn::cross_rule>("CrossRule");
  m.bind<popcorn::peripheral_desc>("PeripheralDesc")
      .def(
          "register",
          [](popcorn::peripheral_desc const& self,
             std::string const&              name) -> popcorn::register_desc {
            auto const* const found = popcorn::find_register(self, name);
            if(found == nullptr)
            {
              throw nb::key_error(std::format("{} has no register {}", self.name, name).c_str());
            }
            return *found;
          },
          nb::arg("name"),
          "The register with this bare name, such as \"CR1\", or this SVD alias, such as "
          "\"TIM1_CR1\". KeyError when no register has either.");
  m.bind<popcorn::region_access>("RegionAccess");
  m.bind<popcorn::region_content>("RegionContent");
  m.bind<popcorn::region_desc>("RegionDesc");
  m.bind<popcorn::irq_desc>("IrqDesc");
  m.bind<popcorn::core_desc>("CoreDesc");
  m.bind<popcorn::part_description>("PartDescription");
  m.bind_enum<popcorn::obs::frame_kind>("ProfileFrameKind");
  m.bind<popcorn::obs::profile_frame>("ProfileFrame");
  m.bind<popcorn::obs::profile_block>("ProfileBlock");
  m.bind<popcorn::obs::profile_gaps>("ProfileGaps");
  m.bind<popcorn::obs::profile_exception>("ProfileException");
  m.bind<popcorn::obs::profile_register>("ProfileRegister");
  m.bind<popcorn::obs::profile_write>("ProfileWrite");
  m.bind<popcorn::obs::profile_write_log>("ProfileWriteLog");
  m.bind<popcorn::obs::profile_reload_gap>("ProfileReloadGap");
  m.bind_enum<popcorn::obs::epoch_kind>("EpochKind");
  m.bind<popcorn::obs::profile_epoch>("ProfileEpoch");
  m.bind<popcorn::obs::profile_reload_tail>("ProfileReloadTail");
  m.bind<popcorn::obs::profile_reload_track>("ProfileReloadTrack");
  m.bind<popcorn::obs::profile_clock>("ProfileClock");
  m.bind<popcorn::obs::profile_rate>("ProfileRate");
  m.bind<popcorn::obs::profile_loop>("ProfileLoop");
  m.bind<popcorn::obs::profile_result>("ProfileResult");
  popcorn::bind::detail::bind_model_base(m.handle);
  popcorn::bind::detail::bind_device_bases(m.handle);
  popcorn::bind::detail::bind_plugins(m.handle);
  m.bind<^^popcorn::bind>();
}
