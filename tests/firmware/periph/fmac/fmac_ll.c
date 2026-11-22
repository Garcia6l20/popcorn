#include "periph_test.h"

#if defined(STM32U575xx)
#include "stm32u5xx.h"
#define FMAC_WRITE_REQUEST 100u
#define FMAC_READ_REQUEST  99u
#elif defined(STM32H573xx)
#include "stm32h5xx.h"
#define FMAC_WRITE_REQUEST 117u
#define FMAC_READ_REQUEST  116u
#else
#error "no FMAC firmware for this chipset define"
#endif

#define SAMPLES      32u
#define TAPS         4u
#define GAIN         2u
#define START        (1u << 31)
#define FUNC_X2      2u
#define FUNC_Y       3u
#define FUNC_FIR     8u
#define FUNC_IIR     9u
#define SR_YEMPTY    (1u << 0)
#define CR_RIEN      (1u << 0)
#define CR_DMAREN    (1u << 8)
#define CR_DMAWEN    (1u << 9)
#define X1_CONFIG    (0u | (SAMPLES << 8))
#define Y_CONFIG     (64u | (SAMPLES << 8))
#define X2_BASE      128u
#define DMA_WRITE_T1 0x10009u
#define DMA_READ_T1  0x90001u
#define DMA_DREQ     (1u << 10)

void idle(void);
void fir_polled(void);
void fir_interrupt(void);
void fir_dma(void);
void iir_polled(void);
void FMAC_IRQHandler(void);
int  main(void);

int16_t           coefficients[TAPS] = {0x1000, -0x2000, 0x3000, 0x0400};
int16_t           samples[SAMPLES];
int16_t           outputs[SAMPLES];
int16_t           feedback[2]     = {0x1000, 0x0800};
int16_t           feed_forward[2] = {0x2000, 0x1000};
int16_t           history[2]      = {0x0100, 0x0200};
volatile uint32_t done;

static volatile uint32_t received;

static void delay(void)
{
  for(volatile uint32_t i = 0; i < 16u; ++i)
  {
  }
}

static void prepare(void)
{
  RCC->AHB1ENR |= RCC_AHB1ENR_FMACEN;
  (void)RCC->AHB1ENR;
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    samples[i] = (int16_t)(0x0800 * (int32_t)(i + 1) - 0x1000 * (int32_t)(i % 3u));
    outputs[i] = 0;
  }
  received = 0;
  done     = 0;
}

static void
    load_x2(uint32_t count, uint32_t feedback_count, int16_t const* first, int16_t const* second)
{
  FMAC->X2BUFCFG = X2_BASE | ((count) << 8);
  FMAC->PARAM    = (count - feedback_count) | (feedback_count << 8) | (FUNC_X2 << 24) | START;
  for(uint32_t i = 0; i < count - feedback_count; ++i)
  {
    FMAC->WDATA = (uint16_t)first[i];
  }
  for(uint32_t i = 0; i < feedback_count; ++i)
  {
    FMAC->WDATA = (uint16_t)second[i];
  }
}

static void start_fir(void)
{
  FMAC->X1BUFCFG = X1_CONFIG;
  FMAC->YBUFCFG  = Y_CONFIG;
  load_x2(TAPS, 0, coefficients, coefficients);
  FMAC->PARAM = TAPS | (GAIN << 16) | (FUNC_FIR << 24) | START;
}

int main(void)
{
  idle();
  return 0;
}

void idle(void)
{
  for(;;)
  {
    __WFI();
  }
}

void fir_polled(void)
{
  prepare();
  start_fir();
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    FMAC->WDATA = (uint16_t)samples[i];
    if(i + 1 >= TAPS)
    {
      while((FMAC->SR & SR_YEMPTY) != 0)
      {
      }
      outputs[received++] = (int16_t)FMAC->RDATA;
      while((FMAC->SR & SR_YEMPTY) == 0)
      {
      }
    }
  }
  done = received;
  DONE();
}

void FMAC_IRQHandler(void)
{
  while((FMAC->SR & SR_YEMPTY) == 0)
  {
    outputs[received++] = (int16_t)FMAC->RDATA;
    delay();
  }
}

void fir_interrupt(void)
{
  prepare();
  start_fir();
  FMAC->CR = CR_RIEN;
  NVIC_EnableIRQ(FMAC_IRQn);
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    FMAC->WDATA = (uint16_t)samples[i];
    delay();
    delay();
  }
  __disable_irq();
  while(received < SAMPLES - TAPS + 1u)
  {
    __WFI();
    __enable_irq();
    __disable_irq();
  }
  __enable_irq();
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

void fir_dma(void)
{
  prepare();
  FMAC->CR = CR_DMAREN | CR_DMAWEN;
  start_fir();
  RCC->AHB1ENR |= RCC_AHB1ENR_GPDMA1EN;
  (void)RCC->AHB1ENR;
  channel(
      GPDMA1_Channel1, DMA_READ_T1, FMAC_READ_REQUEST, (SAMPLES - TAPS + 1u) * 2u,
      (uint32_t)&FMAC->RDATA, (uint32_t)outputs);
  channel(
      GPDMA1_Channel0, DMA_WRITE_T1, FMAC_WRITE_REQUEST | DMA_DREQ, SAMPLES * 2u, (uint32_t)samples,
      (uint32_t)&FMAC->WDATA);
  while((GPDMA1_Channel1->CBR1 & 0xFFFFu) != 0)
  {
  }
  received = SAMPLES - TAPS + 1u;
  done     = received;
  DONE();
}

void iir_polled(void)
{
  prepare();
  FMAC->X1BUFCFG = X1_CONFIG;
  FMAC->YBUFCFG  = Y_CONFIG;
  FMAC->PARAM    = 2u | (FUNC_Y << 24) | START;
  FMAC->WDATA    = (uint16_t)history[0];
  FMAC->WDATA    = (uint16_t)history[1];
  load_x2(4, 2, feed_forward, feedback);
  FMAC->PARAM = 2u | (2u << 8) | (1u << 16) | (FUNC_IIR << 24) | START;
  for(uint32_t i = 0; i < SAMPLES; ++i)
  {
    FMAC->WDATA = (uint16_t)samples[i];
    if(i + 1 >= 2u)
    {
      while((FMAC->SR & SR_YEMPTY) != 0)
      {
      }
      outputs[received++] = (int16_t)FMAC->RDATA;
      while((FMAC->SR & SR_YEMPTY) == 0)
      {
      }
    }
  }
  done = received;
  DONE();
}
