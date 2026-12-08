#include <stdint.h>

namespace
{
volatile uint32_t hidden = 11;

[[gnu::noipa]] uint32_t hide(uint32_t value)
{
  hidden = hidden + value;
  return hidden;
}
}

uint32_t hide_other(uint32_t value)
{
  return hide(value);
}

[[gnu::noipa]] uint32_t SystemInit(uint32_t value)
{
  return value + 5U;
}
