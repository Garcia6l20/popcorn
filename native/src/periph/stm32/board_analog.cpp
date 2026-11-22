#include "board_analog.hpp"
#include "die_temperature.hpp"
#include "model_base.hpp"

#include <popcorn/core/errors.hpp>
#include <popcorn/periph/stm32/board.hpp>

#include <algorithm>
#include <expected>
#include <format>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace popcorn::periph::stm32
{
namespace
{
struct analog_state
{
  double celsius = 30.0;

  friend auto operator==(analog_state const&, analog_state const&) -> bool = default;
};

/**
 * @brief The hidden `ANALOG` model: the analog quantities of the machine that no peripheral owns.
 *        It holds the die temperature in degrees Celsius, the `thermal_options::die_c` at power-on
 *        and after a power cycle. Any other reset keeps the value, a temperature is not a reset
 *        state, inferred. The value is saved in snapshots. It has no description entry, no
 *        register and no interrupt, the machine builds it from
 *        `core::machine_options::hidden_models` after the description's peripherals. Models
 *        reach it as a peer named `ANALOG` through die_temperature_source and register a
 *        die_temperature_listener.
 *
 * @limits board_analog ANALOG
 *
 * @group all unmodelled
 * - The die temperature is the value the host sets, the activity of the machine does not change it.
 *
 * @group all rule "Inferred"
 * - Only a power cycle returns the die temperature to the board option, inferred.
 */
class board_analog final : public stm32_model<analog_state>, public die_temperature_source
{
public:
  board_analog(model_context& ctx, peripheral_desc const& desc, thermal_options options)
      : stm32_model{ctx, desc, "ANALOG"}, options_{options}
  {
    state_.celsius = options.die_c;
  }

  [[nodiscard]] auto claims() const -> std::vector<std::string> override
  {
    return {};
  }

  void reset(register_file&, reset_kind kind) override
  {
    if(kind == reset_kind::power_on)
    {
      state_.celsius = options_.die_c;
    }
  }

  auto on_read(register_file&, std::uint32_t, std::uint8_t, access_ctx)
      -> std::expected<std::uint32_t, bus_error> override
  {
    return 0u;
  }

  auto on_write(
      register_file&,
      std::uint32_t,
      std::uint8_t,
      std::uint32_t,
      std::uint32_t,
      access_ctx) -> std::expected<void, bus_error> override
  {
    return {};
  }

  void on_event(std::uint32_t, std::uint64_t) override
  {}

  [[nodiscard]] auto celsius() const -> double override
  {
    return state_.celsius;
  }

  void set_celsius(double value) override
  {
    if(not(value > die_c_floor and value <= die_c_ceiling))
    {
      throw config_error(
          ctx_.part.part, 0, "thermal.die_c",
          std::format(
              "a die temperature above {} and at most {} degrees Celsius, not {}", die_c_floor,
              die_c_ceiling, value));
    }
    for(auto* const listener : listeners_)
    {
      listener->die_temperature_changing(value);
    }
    state_.celsius = value;
  }

  void add_listener(die_temperature_listener& listener) override
  {
    if(std::ranges::find(listeners_, &listener) == listeners_.end())
    {
      listeners_.push_back(&listener);
    }
  }

private:
  thermal_options                        options_;
  std::vector<die_temperature_listener*> listeners_;
};
}

auto board_analog_factory(thermal_options options) -> model_factory
{
  return [options](model_context& ctx, peripheral_desc const& desc) -> std::shared_ptr<model> {
    return std::make_shared<board_analog>(ctx, desc, options);
  };
}

auto hidden_models(board const& b) -> std::map<std::string, model_factory, std::less<>>
{
  std::map<std::string, model_factory, std::less<>> out;
  out.emplace("ANALOG", board_analog_factory(b.thermal));
  return out;
}
}
