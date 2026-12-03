#include "periph_test.h"

#if defined(STM32U575xx)
#include "stm32u5xx.h"
#define SRAM2_WORD 0x20030400u
#define STORAGE    0x200B0000u
#elif defined(STM32H573xx)
#include "stm32h5xx.h"
#define SRAM2_WORD 0x20040400u
#define STORAGE    0x20090000u
#else
#error "no RAMCFG firmware for this chipset define"
#endif

#define PATTERN    0x12345678u
#define SRAM3_LAST (SRAM3_BASE_NS + 0x3FFFCu)

void idle(void);
void single(void);
void dual(void);
void nmi(void);
void sram3_first(void);
void sram3_last(void);
void storage(void);
void erase_write(void);
void erase_read_write(void);
void RAMCFG_IRQHandler(void);
void NMI_Handler(void);
int  main(void);

volatile uint32_t value;
volatile uint32_t irqs;
volatile uint32_t nmis;
volatile uint32_t seen_isr;
volatile uint32_t seen_address;
volatile uint32_t after_isr;

static RAMCFG_TypeDef* volatile unit = RAMCFG_SRAM2;

void idle(void)
{
  for(;;)
  {
    __WFI();
  }
}

int main(void)
{
  idle();
  return 0;
}

void RAMCFG_IRQHandler(void)
{
  ++irqs;
  seen_isr     = unit->ISR;
  seen_address = (seen_isr & RAMCFG_ISR_DED) != 0 ? unit->DEAR : unit->SEAR;
  unit->ICR    = RAMCFG_ICR_CSEDC | RAMCFG_ICR_CDED;
}

void NMI_Handler(void)
{
  ++nmis;
  seen_isr     = unit->ISR;
  seen_address = unit->DEAR;
  unit->ICR    = RAMCFG_ICR_CDED;
}

static void inject_at(RAMCFG_TypeDef* target, uint32_t address, uint32_t mask, uint32_t interrupts)
{
  volatile uint32_t* const word = (volatile uint32_t*)address;
  unit                          = target;
  RCC->AHB1ENR |= RCC_AHB1ENR_RAMCFGEN;
  (void)RCC->AHB1ENR;
  value        = 0;
  irqs         = 0;
  nmis         = 0;
  seen_isr     = 0;
  seen_address = 0;
  unit->CR |= RAMCFG_CR_ECCE | RAMCFG_CR_ALE;
  *word        = PATTERN;
  unit->ECCKEY = 0xAEu;
  unit->ECCKEY = 0x75u;
  unit->CR &= ~RAMCFG_CR_ECCE;
  *word     = PATTERN ^ mask;
  unit->IER = interrupts;
  NVIC_ClearPendingIRQ(RAMCFG_IRQn);
  NVIC_EnableIRQ(RAMCFG_IRQn);
  unit->CR |= RAMCFG_CR_ECCE;
  __DSB();
  value = *word;
  __DSB();
  __ISB();
  after_isr = unit->ISR;
  DONE();
}

static void inject(uint32_t mask, uint32_t interrupts)
{
  inject_at(RAMCFG_SRAM2, SRAM2_WORD, mask, interrupts);
}

void single(void)
{
  inject(1u, RAMCFG_IER_SEIE);
}

void dual(void)
{
  inject(3u, RAMCFG_IER_DEIE);
}

void nmi(void)
{
  inject(3u, RAMCFG_IER_DEIE | RAMCFG_IER_ECCNMI);
}

void sram3_first(void)
{
  inject_at(RAMCFG_SRAM3, SRAM3_BASE_NS, 1u, RAMCFG_IER_SEIE);
}

void sram3_last(void)
{
  inject_at(RAMCFG_SRAM3, SRAM3_LAST, 1u, RAMCFG_IER_SEIE);
}

void storage(void)
{
  RCC->AHB1ENR |= RCC_AHB1ENR_RAMCFGEN;
  (void)RCC->AHB1ENR;
  *(volatile uint32_t*)STORAGE = PATTERN;
  value                        = *(volatile uint32_t*)STORAGE;
  RAMCFG_SRAM3->CR |= RAMCFG_CR_ECCE;
  __DSB();
  value = *(volatile uint32_t*)(STORAGE + 4u);
  DONE();
}

static void erase_then(uint32_t read_between)
{
  RCC->AHB1ENR |= RCC_AHB1ENR_RAMCFGEN;
  (void)RCC->AHB1ENR;
  RAMCFG_SRAM3->ERKEYR = 0xCAu;
  RAMCFG_SRAM3->ERKEYR = 0x53u;
  RAMCFG_SRAM3->CR |= RAMCFG_CR_SRAMER;
  while((RAMCFG_SRAM3->ISR & RAMCFG_ISR_SRAMBUSY) != 0)
  {
  }
  RAMCFG_SRAM3->CR |= RAMCFG_CR_ECCE;
  if(read_between != 0)
  {
    (void)RAMCFG_SRAM3->ISR;
  }
  *(volatile uint32_t*)(SRAM3_BASE_NS + 0x80u) = PATTERN;
  DONE();
}

void erase_write(void)
{
  erase_then(0);
}

void erase_read_write(void)
{
  erase_then(1);
}
