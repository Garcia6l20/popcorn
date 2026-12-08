#include <stdint.h>

extern "C" uint32_t _estack;

void operator delete(void*) noexcept
{}
void operator delete(void*, __SIZE_TYPE__) noexcept
{}

#define NOIPA [[gnu::noipa]]

namespace app::sensors
{
volatile uint32_t sample_count = 0;
uint32_t          gains[4]     = {1, 2, 3, 4};

NOIPA uint32_t read_sample(uint32_t channel)
{
  sample_count = sample_count + 1U;
  return sample_count + channel;
}
}

namespace app::motor
{
volatile uint32_t sample_count = 5;
}

namespace app
{
struct counter
{
  static volatile uint32_t ticks;
  static uint32_t          bump(uint32_t by);
};

volatile uint32_t counter::ticks = 7;

NOIPA uint32_t counter::bump(uint32_t by)
{
  ticks = ticks + by;
  return ticks;
}

NOIPA uint32_t scale(uint32_t value)
{
  return value * 2U;
}

NOIPA uint32_t scale(uint32_t value, uint32_t by)
{
  return value * by;
}

NOIPA uint8_t scale(uint8_t value)
{
  return static_cast<uint8_t>(value * 3U);
}

template <typename T> NOIPA T clamp(T value)
{
  return value > T(100) ? T(100) : value;
}

template <typename T> struct box
{
  static volatile T value;
  T                 get() const
  {
    return value;
  }
};

template <typename T> volatile T box<T>::value = T(3);

struct widget
{
  uint32_t level;

  widget(uint32_t start);
  virtual ~widget();
  uint32_t         operator()(uint32_t step);
  explicit         operator uint32_t() const;
  virtual uint32_t poke(uint32_t value);
};

NOIPA widget::widget(uint32_t start) : level(start)
{}
NOIPA widget::~widget()
{
  level = 0;
}
NOIPA uint32_t widget::operator()(uint32_t step)
{
  level += step;
  return level;
}
NOIPA widget::operator uint32_t() const
{
  return level;
}
NOIPA uint32_t widget::poke(uint32_t value)
{
  return level ^ value;
}

[[gnu::abi_tag("v2")]] NOIPA uint32_t tagged(uint32_t value)
{
  return value + 11U;
}
}

namespace
{
volatile uint32_t hidden = 9;

NOIPA uint32_t hide(uint32_t value)
{
  hidden = hidden + value;
  return hidden;
}
}

uint32_t hide_other(uint32_t value);
uint32_t SystemInit(uint32_t value);

extern "C"
{
  volatile uint32_t c_counter = 3;

  NOIPA uint32_t c_twice(uint32_t value)
  {
    return value * 2U;
  }
}

__attribute__((noinline)) static uint32_t with_local_static(uint32_t seed)
{
  static uint32_t latched = app::scale(seed);
  return latched;
}

__attribute__((noinline)) static uint32_t checked(uint32_t value, uint32_t limit)
{
  return value > limit ? limit : value + 1U;
}

extern "C" [[noreturn]] void Reset_Handler()
{
  uint32_t    total = 0;
  app::widget w(app::sensors::read_sample(1));
  total += w(3) + static_cast<uint32_t>(w) + w.poke(2);
  total += app::counter::bump(1) + app::scale(total) + app::scale(total, 3U);
  total +=
      app::scale(static_cast<uint8_t>(total)) + app::clamp<uint32_t>(total) + app::clamp<int>(5);
  total += app::box<uint32_t>::value + app::box<uint32_t>().get() + app::box<uint8_t>::value;
  total += app::tagged(1) + hide(1) + hide_other(2) + c_twice(c_counter) + SystemInit(total);
  total += with_local_static(total) + checked(total, 1000U);
  total += app::sensors::gains[total & 3] + app::motor::sample_count;
  for(;;)
  {
    __asm__ volatile("bkpt #0" : : "r"(total) : "memory");
  }
}

__attribute__((section(".isr_vector"), used)) static void const* const vectors[] = {
    &_estack,
    reinterpret_cast<void const*>(Reset_Handler),
};
