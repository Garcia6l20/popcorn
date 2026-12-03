#include "periph_test.h"

#if defined(STM32U575xx)
#include "stm32u5xx.h"
#define SRAM2_WORD 0x20030400u
#elif defined(STM32H573xx)
#include "stm32h5xx.h"
#define SRAM2_WORD 0x20040400u
#else
#error "no RAMCFG firmware for this chipset define"
#endif

#define PATTERN 0x12345678u

void idle(void);
void single(void);
void dual(void);
void nmi(void);
void RAMCFG_IRQHandler(void);
void NMI_Handler(void);
int  main(void);

volatile uint32_t value;
volatile uint32_t irqs;
volatile uint32_t nmis;
volatile uint32_t seen_isr;
volatile uint32_t seen_address;
volatile uint32_t after_isr;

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
  seen_isr          = RAMCFG_SRAM2->ISR;
  seen_address      = (seen_isr & RAMCFG_ISR_DED) != 0 ? RAMCFG_SRAM2->DEAR : RAMCFG_SRAM2->SEAR;
  RAMCFG_SRAM2->ICR = RAMCFG_ICR_CSEDC | RAMCFG_ICR_CDED;
}

void NMI_Handler(void)
{
  ++nmis;
  seen_isr          = RAMCFG_SRAM2->ISR;
  seen_address      = RAMCFG_SRAM2->DEAR;
  RAMCFG_SRAM2->ICR = RAMCFG_ICR_CDED;
}

static void inject(uint32_t mask, uint32_t interrupts)
{
  volatile uint32_t* const word = (volatile uint32_t*)SRAM2_WORD;
  RCC->AHB1ENR |= RCC_AHB1ENR_RAMCFGEN;
  (void)RCC->AHB1ENR;
  value        = 0;
  irqs         = 0;
  nmis         = 0;
  seen_isr     = 0;
  seen_address = 0;
  RAMCFG_SRAM2->CR |= RAMCFG_CR_ECCE | RAMCFG_CR_ALE;
  *word                = PATTERN;
  RAMCFG_SRAM2->ECCKEY = 0xAEu;
  RAMCFG_SRAM2->ECCKEY = 0x75u;
  RAMCFG_SRAM2->CR &= ~RAMCFG_CR_ECCE;
  *word             = PATTERN ^ mask;
  RAMCFG_SRAM2->IER = interrupts;
  NVIC_ClearPendingIRQ(RAMCFG_IRQn);
  NVIC_EnableIRQ(RAMCFG_IRQn);
  RAMCFG_SRAM2->CR |= RAMCFG_CR_ECCE;
  __DSB();
  value = *word;
  __DSB();
  __ISB();
  after_isr = RAMCFG_SRAM2->ISR;
  DONE();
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
