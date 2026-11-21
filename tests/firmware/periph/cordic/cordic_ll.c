#include "periph_test.h"

#if defined(STM32U575xx)
#include "stm32u5xx.h"
#define CORDIC_WRITE_REQUEST 102u
#define CORDIC_READ_REQUEST  101u
#elif defined(STM32H573xx)
#include "stm32h5xx.h"
#define CORDIC_WRITE_REQUEST 115u
#define CORDIC_READ_REQUEST  114u
#else
#error "no CORDIC firmware for this chipset define"
#endif

#define SAMPLES      16u
#define CSR_COSINE   ((6u << CORDIC_CSR_PRECISION_Pos) | CORDIC_CSR_NRES)
#define DMA_WORD     0x2u
#define DMA_SRC_INC  (1u << 3)
#define DMA_DST_INC  (1u << 19)
#define DMA_DST_WORD (2u << 16)
#define DMA_DREQ     (1u << 10)

void idle(void);
void zero_overhead(void);
void polled(void);
void interrupt(void);
void dma(void);
void CORDIC_IRQHandler(void);
int  main(void);

int32_t           angles[SAMPLES];
int32_t           results[SAMPLES][2];
volatile uint32_t done;

static volatile uint32_t received;

static void prepare(void)
{
  RCC->AHB1ENR |= RCC_AHB1ENR_CORDICEN;
  (void)RCC->AHB1ENR;
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    angles[i]     = (int32_t)(-1932735283LL + (int64_t)i * 214748365LL);
    results[i][0] = 0;
    results[i][1] = 0;
  }
  received    = 0;
  done        = 0;
  CORDIC->CSR = CSR_COSINE;
}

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

void zero_overhead(void)
{
  prepare();
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    CORDIC->WDATA = (uint32_t)angles[i];
    results[i][0] = (int32_t)CORDIC->RDATA;
    results[i][1] = (int32_t)CORDIC->RDATA;
  }
  done = SAMPLES;
  DONE();
}

void polled(void)
{
  prepare();
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    CORDIC->WDATA = (uint32_t)angles[i];
    while((CORDIC->CSR & CORDIC_CSR_RRDY) == 0)
    {
    }
    results[i][0] = (int32_t)CORDIC->RDATA;
    results[i][1] = (int32_t)CORDIC->RDATA;
  }
  done = SAMPLES;
  DONE();
}

void CORDIC_IRQHandler(void)
{
  results[received][0] = (int32_t)CORDIC->RDATA;
  results[received][1] = (int32_t)CORDIC->RDATA;
  ++received;
}

void interrupt(void)
{
  prepare();
  CORDIC->CSR = CSR_COSINE | CORDIC_CSR_IEN;
  NVIC_EnableIRQ(CORDIC_IRQn);
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    CORDIC->WDATA = (uint32_t)angles[i];
    __disable_irq();
    while(received == i)
    {
      __WFI();
      __enable_irq();
      __disable_irq();
    }
    __enable_irq();
  }
  done = received;
  DONE();
}

static void channel(
    DMA_Channel_TypeDef* ch,
    uint32_t             transfer1,
    uint32_t             transfer2,
    uint32_t             bytes,
    uint32_t             source,
    uint32_t             destination)
{
  ch->CTR1 = transfer1;
  ch->CTR2 = transfer2;
  ch->CBR1 = bytes;
  ch->CSAR = source;
  ch->CDAR = destination;
  ch->CLLR = 0;
  ch->CFCR = 0x3F00u;
  ch->CCR  = 1u;
}

void dma(void)
{
  prepare();
  RCC->AHB1ENR |= RCC_AHB1ENR_GPDMA1EN;
  (void)RCC->AHB1ENR;
  CORDIC->CSR = CSR_COSINE | CORDIC_CSR_DMAREN | CORDIC_CSR_DMAWEN;
  channel(
      GPDMA1_Channel1, DMA_WORD | DMA_DST_INC | DMA_DST_WORD, CORDIC_READ_REQUEST, SAMPLES * 8u,
      (uint32_t)&CORDIC->RDATA, (uint32_t)results);
  channel(
      GPDMA1_Channel0, DMA_WORD | DMA_SRC_INC | DMA_DST_WORD, CORDIC_WRITE_REQUEST | DMA_DREQ,
      SAMPLES * 4u, (uint32_t)angles, (uint32_t)&CORDIC->WDATA);
  while((GPDMA1_Channel1->CBR1 & 0xFFFFu) != 0)
  {
  }
  done = SAMPLES;
  DONE();
}
