#include "periph_test.h"
#include "stm32u5xx.h"

#define WIDTH       32u
#define HEIGHT      16u
#define PIXELS      (WIDTH * HEIGHT)
#define MODE(value) ((uint32_t)(value) << DMA2D_CR_MODE_Pos)
#define MODE_PFC    MODE(1)
#define MODE_BLEND  MODE(2)
#define MODE_FILL   MODE(3)
#define CM_ARGB8888 0u
#define CM_RGB565   2u
#define CM_L8       5u
#define AM_MULTIPLY 2u
#define ALL_FLAGS   0x3Fu
#define FILL_COLOR  0x3A5Cu
#define HALF_ALPHA  0x80u
#define WATERMARK   7u
#define SPIN_BEFORE 12u
#define SPIN_FROZEN 400u
#define FNV_BASIS   0x811C9DC5u
#define FNV_PRIME   0x01000193u

void idle(void);
void polled(void);
void interrupt(void);
void suspend_resume(void);
void abort_run(void);
void launched(void);
void DMA2D_IRQHandler(void);
int  main(void);

uint16_t fill565[HEIGHT][WIDTH] __attribute__((aligned(4)));
uint32_t convert8888[HEIGHT][WIDTH];
uint16_t back565[HEIGHT][WIDTH] __attribute__((aligned(4)));
uint16_t blend565[HEIGHT][WIDTH] __attribute__((aligned(4)));
uint32_t clut_table[256];
uint32_t clut_readback[256];
uint8_t  l8_image[HEIGHT][WIDTH] __attribute__((aligned(4)));
uint32_t l8_out[HEIGHT][WIDTH];
uint16_t partial565[HEIGHT][WIDTH] __attribute__((aligned(4)));
uint16_t after_abort565[HEIGHT / 2][WIDTH] __attribute__((aligned(4)));

uint32_t          sums[5];
uint32_t          flags[5];
uint32_t          irq_flags[4];
uint32_t          irq_count;
uint32_t          irq_sum;
uint32_t          frozen_before;
uint32_t          frozen_after;
uint32_t          frozen_control;
uint32_t          frozen_flags;
uint32_t          resumed_sum;
uint32_t          resumed_flags;
uint32_t          abort_words;
uint32_t          abort_control;
uint32_t          abort_flags;
uint32_t          abort_sum;
volatile uint32_t done;

static uint32_t checksum(void const* area, uint32_t bytes)
{
  uint8_t const* p = (uint8_t const*)area;
  uint32_t       h = FNV_BASIS;
  for(uint32_t i = 0; i < bytes; ++i)
  {
    h = (h ^ p[i]) * FNV_PRIME;
  }
  return h;
}

static uint32_t written_words(void const* area, uint32_t bytes)
{
  uint32_t const* p     = (uint32_t const*)area;
  uint32_t        count = 0;
  for(uint32_t i = 0; i < bytes / 4u; ++i)
  {
    count += p[i] != 0;
  }
  return count;
}

static void spin(uint32_t count)
{
  for(volatile uint32_t i = 0; i < count; ++i)
  {
  }
}

static void prepare(void)
{
  RCC->AHB1ENR |= RCC_AHB1ENR_DMA2DEN;
  (void)RCC->AHB1ENR;
  for(uint32_t y = 0; y < HEIGHT; ++y)
  {
    for(uint32_t x = 0; x < WIDTH; ++x)
    {
      uint32_t i     = y * WIDTH + x;
      back565[y][x]  = (uint16_t)(i * 0x0421u + 0x1357u);
      l8_image[y][x] = (uint8_t)(i * 5u + 1u);
    }
  }
  for(uint32_t i = 0; i < 256; ++i)
  {
    clut_table[i] = 0xFF000000u | (i << 16) | ((255u - i) << 8) | ((i * 7u) & 0xFFu);
  }
  DMA2D->IFCR = ALL_FLAGS;
  irq_count   = 0;
  done        = 0;
}

static uint32_t wait_flag(uint32_t mask)
{
  while((DMA2D->ISR & mask) == 0)
  {
  }
  uint32_t seen = DMA2D->ISR;
  DMA2D->IFCR   = ALL_FLAGS;
  return seen;
}

static void program_fill(void* area, uint32_t lines)
{
  DMA2D->CR     = MODE_FILL;
  DMA2D->OPFCCR = CM_RGB565;
  DMA2D->OCOLR  = FILL_COLOR;
  DMA2D->OMAR   = (uint32_t)area;
  DMA2D->OOR    = 0;
  DMA2D->NLR    = (WIDTH << DMA2D_NLR_PL_Pos) | lines;
}

__attribute__((noinline)) void launched(void)
{
  __asm__ volatile("" ::: "memory");
}

static void launch(uint32_t control)
{
  DMA2D->CR = control | DMA2D_CR_START;
  launched();
}

static void fill(void)
{
  program_fill(fill565, HEIGHT);
  launch(MODE_FILL);
  flags[0] = wait_flag(DMA2D_ISR_TCIF | DMA2D_ISR_TEIF);
  sums[0]  = checksum(fill565, sizeof(fill565));
}

static void convert(void)
{
  DMA2D->CR      = MODE_PFC;
  DMA2D->FGPFCCR = CM_RGB565;
  DMA2D->FGMAR   = (uint32_t)fill565;
  DMA2D->FGOR    = 0;
  DMA2D->OPFCCR  = CM_ARGB8888;
  DMA2D->OMAR    = (uint32_t)convert8888;
  DMA2D->OOR     = 0;
  DMA2D->NLR     = (WIDTH << DMA2D_NLR_PL_Pos) | HEIGHT;
  launch(MODE_PFC);
  flags[1] = wait_flag(DMA2D_ISR_TCIF | DMA2D_ISR_TEIF);
  sums[1]  = checksum(convert8888, sizeof(convert8888));
}

static void blend(void)
{
  DMA2D->CR = MODE_BLEND;
  DMA2D->FGPFCCR =
      CM_ARGB8888 | (AM_MULTIPLY << DMA2D_FGPFCCR_AM_Pos) | (HALF_ALPHA << DMA2D_FGPFCCR_ALPHA_Pos);
  DMA2D->FGMAR   = (uint32_t)convert8888;
  DMA2D->FGOR    = 0;
  DMA2D->BGPFCCR = CM_RGB565;
  DMA2D->BGMAR   = (uint32_t)back565;
  DMA2D->BGOR    = 0;
  DMA2D->OPFCCR  = CM_RGB565;
  DMA2D->OMAR    = (uint32_t)blend565;
  DMA2D->OOR     = 0;
  DMA2D->NLR     = (WIDTH << DMA2D_NLR_PL_Pos) | HEIGHT;
  launch(MODE_BLEND);
  flags[2] = wait_flag(DMA2D_ISR_TCIF | DMA2D_ISR_TEIF);
  sums[2]  = checksum(blend565, sizeof(blend565));
}

static void load_clut(void)
{
  DMA2D->FGCMAR  = (uint32_t)clut_table;
  DMA2D->FGPFCCR = CM_L8 | (255u << DMA2D_FGPFCCR_CS_Pos) | DMA2D_FGPFCCR_START;
  flags[3]       = wait_flag(DMA2D_ISR_CTCIF | DMA2D_ISR_TEIF);
  for(uint32_t i = 0; i < 256; ++i)
  {
    clut_readback[i] = DMA2D->FGCLUT[i];
  }
  sums[3] = checksum(clut_readback, sizeof(clut_readback));
}

static void convert_l8(void)
{
  DMA2D->CR      = MODE_PFC;
  DMA2D->FGPFCCR = CM_L8 | (255u << DMA2D_FGPFCCR_CS_Pos);
  DMA2D->FGMAR   = (uint32_t)l8_image;
  DMA2D->FGOR    = 0;
  DMA2D->OPFCCR  = CM_ARGB8888;
  DMA2D->OMAR    = (uint32_t)l8_out;
  DMA2D->OOR     = 0;
  DMA2D->NLR     = (WIDTH << DMA2D_NLR_PL_Pos) | HEIGHT;
  launch(MODE_PFC);
  flags[4] = wait_flag(DMA2D_ISR_TCIF | DMA2D_ISR_TEIF);
  sums[4]  = checksum(l8_out, sizeof(l8_out));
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

void polled(void)
{
  prepare();
  fill();
  convert();
  blend();
  load_clut();
  convert_l8();
  done = 5;
  DONE();
}

void DMA2D_IRQHandler(void)
{
  uint32_t seen = DMA2D->ISR;
  if(irq_count < 4)
  {
    irq_flags[irq_count] = seen;
  }
  ++irq_count;
  DMA2D->IFCR = seen;
}

void interrupt(void)
{
  prepare();
  NVIC_EnableIRQ(DMA2D_IRQn);
  program_fill(partial565, HEIGHT);
  DMA2D->LWR = WATERMARK;
  DMA2D->CR  = MODE_FILL | DMA2D_CR_TCIE | DMA2D_CR_TWIE | DMA2D_CR_TEIE;
  launch(MODE_FILL | DMA2D_CR_TCIE | DMA2D_CR_TWIE | DMA2D_CR_TEIE);
  for(uint32_t wanted = 1; wanted <= 2; ++wanted)
  {
    __disable_irq();
    while(irq_count < wanted)
    {
      __WFI();
      __enable_irq();
      __disable_irq();
    }
    __enable_irq();
  }
  irq_sum = checksum(partial565, sizeof(partial565));
  done    = irq_count;
  DONE();
}

void suspend_resume(void)
{
  prepare();
  program_fill(partial565, HEIGHT);
  launch(MODE_FILL);
  spin(SPIN_BEFORE);
  DMA2D->CR     = MODE_FILL | DMA2D_CR_START | DMA2D_CR_SUSP;
  frozen_before = written_words(partial565, sizeof(partial565));
  spin(SPIN_FROZEN);
  frozen_after   = written_words(partial565, sizeof(partial565));
  frozen_control = DMA2D->CR;
  frozen_flags   = DMA2D->ISR;
  DMA2D->CR &= ~DMA2D_CR_SUSP;
  resumed_flags = wait_flag(DMA2D_ISR_TCIF | DMA2D_ISR_TEIF);
  resumed_sum   = checksum(partial565, sizeof(partial565));
  done          = 1;
  DONE();
}

void abort_run(void)
{
  prepare();
  program_fill(partial565, HEIGHT);
  launch(MODE_FILL);
  spin(SPIN_BEFORE);
  DMA2D->CR |= DMA2D_CR_ABORT;
  while((DMA2D->CR & DMA2D_CR_START) != 0)
  {
  }
  abort_words   = written_words(partial565, sizeof(partial565));
  abort_control = DMA2D->CR;
  abort_flags   = DMA2D->ISR;
  DMA2D->IFCR   = ALL_FLAGS;
  program_fill(after_abort565, HEIGHT / 2u);
  launch(MODE_FILL);
  (void)wait_flag(DMA2D_ISR_TCIF | DMA2D_ISR_TEIF);
  abort_sum = checksum(after_abort565, sizeof(after_abort565));
  done      = 1;
  DONE();
}
