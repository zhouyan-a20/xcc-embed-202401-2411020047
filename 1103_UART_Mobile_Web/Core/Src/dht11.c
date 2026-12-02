/*
 * dht11.c - single-wire DHT11 driver on PC13 for STM32F407ZETx (HAL, 168 MHz)
 *
 * Design notes (lab requirements 5, 7, 8):
 *   - 40 data bits are read as 5 bytes; byte 4 must equal the low byte of
 *     (byte0+byte1+byte2+byte3).
 *   - Every bus wait has a hard timeout based on the DWT cycle counter, so a
 *     missing / stuck sensor can never hang the firmware.
 *   - The 18 ms start pulse is emitted with interrupts ENABLED: TIM6 (1 s
 *     software clock) and TIM7 (1 ms digit scan) keep running.  Only the
 *     ~5 ms response+data phase uses a short critical section.
 *   - DWT->CYCCNT advances only while the CPU runs.  Comparing its elapsed
 *     time with HAL_GetTick() (wall clock) lets us flag a debugger halt as a
 *     "pause suspect" instead of reporting it as a persistent sensor fault.
 *   - A failed read never clears the last good temperature/humidity.
 */

#include "dht11.h"

/* --- fast bit access (BSRR / IDR), no HAL call inside the timing loops --- */
#define DHT11_LOW()   (DHT11_GPIO_PORT->BSRR = ((uint32_t)DHT11_GPIO_PIN << 16))
#define DHT11_HIGH()  (DHT11_GPIO_PORT->BSRR = ((uint32_t)DHT11_GPIO_PIN))
#define DHT11_READ()  (((DHT11_GPIO_PORT->IDR & (uint32_t)DHT11_GPIO_PIN) != 0u) ? 1u : 0u)

#define EDGE_TIMEOUT_US   110u            /* max wait for one bus edge      */
#define TIMEOUT_MARK      0xFFFFFFFFu
#define START_LOW_US      18000u          /* >= 18 ms start pulse          */
#define START_HIGH_US     30u             /* 20..40 us release             */
#define BIT_SAMPLE_US     40u             /* sample after the rising edge   */

static uint32_t s_cycles_per_us;
static uint8_t  s_dwt_ok;

/* ------------------------------------------------------------------ */
/* DWT cycle counter as a CPU-time reference (168 cycles per us)        */
/* ------------------------------------------------------------------ */
static void DWT_TimingInit(void)
{
  volatile uint32_t a, b;

  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->CYCCNT = 0u;
  DWT->CTRL  |= DWT_CTRL_CYCCNTENA_Msk;

  a = DWT->CYCCNT;
  b = DWT->CYCCNT;
  s_dwt_ok = (b != a) ? 1u : 0u;

  s_cycles_per_us = SystemCoreClock / 1000000u;
  if (s_cycles_per_us == 0u)
  {
    s_cycles_per_us = 168u;              /* HSE 8 MHz -> PLL 168 MHz */
  }
}

static void DelayUs(uint32_t us)
{
  if (s_dwt_ok != 0u)
  {
    uint32_t start = DWT->CYCCNT;
    uint32_t ticks = us * s_cycles_per_us;
    while ((uint32_t)(DWT->CYCCNT - start) < ticks)
    {
      /* busy wait on the hardware counter */
    }
  }
  else
  {
    /* Coarse fallback: never hang, sensor reading will simply time out. */
    volatile uint32_t n = us * 20u;
    while (n--)
    {
      __NOP();
    }
  }
}

/* Wait until the data line reaches 'level'. Returns elapsed us, or mark. */
static uint32_t WaitLevel(uint8_t level, uint32_t timeout_us)
{
  uint32_t start;
  uint32_t limit;

  if (s_dwt_ok == 0u)
  {
    /* Bounded fallback: never loop forever if the cycle counter is absent. */
    volatile uint32_t n = timeout_us * 20u;
    while (n--)
    {
      if (DHT11_READ() == level) { return 0u; }
      __NOP();
    }
    return TIMEOUT_MARK;
  }

  start = DWT->CYCCNT;
  limit = timeout_us * s_cycles_per_us;

  while ((uint32_t)(DWT->CYCCNT - start) < limit)
  {
    if (DHT11_READ() == level)
    {
      return (uint32_t)(DWT->CYCCNT - start) / s_cycles_per_us;
    }
  }
  return TIMEOUT_MARK;
}

/* ------------------------------------------------------------------ */
/* Pin direction switching through MODER/OTYPER/OSPEEDR/PUPDR          */
/* ------------------------------------------------------------------ */
static void DHT11_ModeOut(void)
{
  uint32_t pos  = 2u * DHT11_GPIO_PIN_NUM;
  uint32_t mask = 3u << pos;

  DHT11_GPIO_PORT->MODER  = (DHT11_GPIO_PORT->MODER  & ~mask) | (1u << pos); /* output */
  DHT11_GPIO_PORT->OTYPER &= ~(1u << DHT11_GPIO_PIN_NUM);                    /* push-pull */
  DHT11_GPIO_PORT->OSPEEDR |= mask;                                           /* high speed */
  DHT11_GPIO_PORT->PUPDR  = (DHT11_GPIO_PORT->PUPDR  & ~mask) | (1u << pos); /* pull-up */
}

static void DHT11_ModeIn(void)
{
  uint32_t pos  = 2u * DHT11_GPIO_PIN_NUM;
  uint32_t mask = 3u << pos;

  DHT11_GPIO_PORT->MODER &= ~mask;                                            /* input */
  DHT11_GPIO_PORT->PUPDR = (DHT11_GPIO_PORT->PUPDR & ~mask) | (1u << pos);   /* pull-up */
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */
void DHT11_GPIO_Init(void)
{
  __HAL_RCC_GPIOC_CLK_ENABLE();
  DHT11_ModeOut();
  DHT11_HIGH();                       /* idle high, ready for the start pulse */
  DWT_TimingInit();
}

const char *DHT11_ResultText(DHT11_Result r)
{
  switch (r)
  {
    case DHT11_OK:                 return "OK";
    case DHT11_ERR_NO_RESPONSE:    return "NO SENSOR";
    case DHT11_ERR_TIMEOUT:        return "TIMEOUT";
    case DHT11_ERR_CHECKSUM:       return "CHECKSUM";
    case DHT11_ERR_PAUSE_SUSPECT:  return "PAUSE?";
    default:                       return "UNKNOWN";
  }
}

DHT11_Result DHT11_Read(DHT11_Status *st)
{
  uint8_t  buf[5] = {0u, 0u, 0u, 0u, 0u};
  uint32_t i;
  uint32_t primask;
  uint32_t tick0, cyc0, tick_ms, cpu_ms;
  uint8_t  pause_suspect = 0u;
  DHT11_Result res = DHT11_OK;

  if (st == 0)
  {
    return DHT11_ERR_NO_RESPONSE;
  }

  tick0 = HAL_GetTick();              /* wall clock, ms */
  cyc0  = DWT->CYCCNT;               /* CPU-active clock */

  /* ---- Start signal (interrupts stay ON, TIM6/TIM7 unaffected) ---- */
  DHT11_ModeOut();
  DHT11_LOW();
  DelayUs(START_LOW_US);
  DHT11_HIGH();
  DelayUs(START_HIGH_US);
  DHT11_ModeIn();

  /* ---- Response pulse + 40 data bits (short critical section) ---- */
  primask = __get_PRIMASK();
  __disable_irq();

  if ((WaitLevel(0u, 100u) == TIMEOUT_MARK) ||   /* sensor pulls low ~80 us */
      (WaitLevel(1u, 100u) == TIMEOUT_MARK))     /* then releases ~80 us    */
  {
    res = DHT11_ERR_NO_RESPONSE;
  }
  else
  {
    for (i = 0u; i < 40u; i++)
    {
      /* Each bit: ~50 us low, then 26..28 us (0) or 70 us (1) high. */
      if (WaitLevel(0u, EDGE_TIMEOUT_US) == TIMEOUT_MARK)
      {
        res = DHT11_ERR_TIMEOUT;
        break;
      }
      if (WaitLevel(1u, EDGE_TIMEOUT_US) == TIMEOUT_MARK)
      {
        res = DHT11_ERR_TIMEOUT;
        break;
      }
      DelayUs(BIT_SAMPLE_US);
      buf[i >> 3] = (uint8_t)((buf[i >> 3] << 1) | (uint8_t)DHT11_READ());
    }
  }

  __set_PRIMASK(primask);

  /* Let the sensor finish its 50 us end-of-transmission low pulse before the
     master drives the line high again (avoids bus contention). */
  (void)WaitLevel(1u, 100u);

  /* Leave the bus in a safe idle state. */
  DHT11_ModeOut();
  DHT11_HIGH();

  /* ---- Checksum: low 8 bits of the 40-bit data sum ---- */
  if (res == DHT11_OK)
  {
    uint8_t sum = (uint8_t)(buf[0] + buf[1] + buf[2] + buf[3]);
    if (sum != buf[4])
    {
      res = DHT11_ERR_CHECKSUM;
    }
  }

  /* ---- Distinguish a debugger pause from a real persistent failure ----
   * DWT->CYCCNT stops while the core is halted, while HAL_GetTick() keeps
   * the wall time.  A gap > 25 ms means the CPU was stopped during this
   * transfer: the timeout must not be counted as a sensor defect.        */
  tick_ms = HAL_GetTick() - tick0;
  cpu_ms  = (uint32_t)(DWT->CYCCNT - cyc0) / (s_cycles_per_us * 1000u);
  if (tick_ms > cpu_ms + 25u)
  {
    pause_suspect = 1u;
    if (st->pause_count < 0xFFFFu)
    {
      st->pause_count++;
    }
    if ((res == DHT11_ERR_TIMEOUT) || (res == DHT11_ERR_NO_RESPONSE))
    {
      res = DHT11_ERR_PAUSE_SUSPECT;
    }
  }

  /* ---- Update snapshot and statistics ---- */
  if (res == DHT11_OK)
  {
    st->humi_int = buf[0];
    st->humi_dec = buf[1];
    st->temp_int = buf[2];
    st->temp_dec = buf[3];
    st->has_valid_data = 1u;

    /* An isolated miss that recovered on the very next attempt is logged as
       a transient event, not a persistent (stand-alone) sensor failure. */
    if ((st->consecutive_fail == 1u) && (st->transient_count < 0xFFFFu))
    {
      st->transient_count++;
    }
    st->consecutive_fail = 0u;
    if (st->ok_count < 0xFFFFu)
    {
      st->ok_count++;
    }
  }
  else
  {
    /* Keep the last valid temperature / humidity untouched. */
    if (res == DHT11_ERR_CHECKSUM)
    {
      if (st->checksum_count < 0xFFFFu) { st->checksum_count++; }
    }
    else
    {
      if (st->timeout_count < 0xFFFFu) { st->timeout_count++; }
    }
    if (st->consecutive_fail < 255u)
    {
      st->consecutive_fail++;
    }
  }

  st->last_result = (uint8_t)res;
  (void)pause_suspect;
  return res;
}
