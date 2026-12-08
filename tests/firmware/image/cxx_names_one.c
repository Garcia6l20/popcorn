#include <stdint.h>

extern uint32_t _estack;

__attribute__((noinline)) uint32_t _ZN3app5scaleEm(uint32_t value)
{
  return value * 2U;
}

[[noreturn]] void Reset_Handler(void)
{
  uint32_t total = 0;
  for(;;)
  {
    total = _ZN3app5scaleEm(total + 1U);
    __asm__ volatile("bkpt #0" : : "r"(total) : "memory");
  }
}

__attribute__((section(".isr_vector"), used)) static const void* const vectors[] = {
    &_estack,
    (const void*)Reset_Handler,
};
