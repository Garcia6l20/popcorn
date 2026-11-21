#pragma once

namespace popcorn::periph::stm32
{
/** @brief Model that follows the die temperature of the machine, such as the DTS. */
class die_temperature_listener
{
public:
  /** @brief Creates the interface. */
  die_temperature_listener() = default;
  /** @brief Not copyable. */
  die_temperature_listener(die_temperature_listener const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(die_temperature_listener const&) -> die_temperature_listener& = delete;
  /** @brief Not movable. */
  die_temperature_listener(die_temperature_listener&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(die_temperature_listener&&) -> die_temperature_listener& = delete;

  /**
   * @brief The die temperature is about to change. Called on the machine thread, at the
   *        instant of the change, before the source reads the new value. Never calls back into
   *        the source.
   * @param celsius The new temperature in degrees Celsius.
   */
  virtual void die_temperature_changing(double celsius) = 0;

protected:
  /** @brief Destroys the interface, only through its model. */
  ~die_temperature_listener() = default;
};

/** @brief The machine-level die temperature, in degrees Celsius, hosted by the `ANALOG` model. */
class die_temperature_source
{
public:
  /** @brief Creates the interface. */
  die_temperature_source() = default;
  /** @brief Not copyable. */
  die_temperature_source(die_temperature_source const&) = delete;
  /** @brief Not copy-assignable. */
  auto operator=(die_temperature_source const&) -> die_temperature_source& = delete;
  /** @brief Not movable. */
  die_temperature_source(die_temperature_source&&) = delete;
  /** @brief Not move-assignable. */
  auto operator=(die_temperature_source&&) -> die_temperature_source& = delete;

  /** @brief The die temperature in degrees Celsius. */
  [[nodiscard]] virtual auto celsius() const -> double = 0;

  /**
   * @brief Sets the die temperature and tells every listener before the value changes.
   * @param value Degrees Celsius, above die_c_floor and at most die_c_ceiling.
   * @throws config_error outside that range, before any change.
   */
  virtual void set_celsius(double value) = 0;

  /**
   * @brief Registers a listener. Listeners are not saved: a model registers again in `load()`.
   * @param listener Listener, which outlives the source.
   */
  virtual void add_listener(die_temperature_listener& listener) = 0;

protected:
  /** @brief Destroys the interface, only through its model. */
  ~die_temperature_source() = default;
};
}
