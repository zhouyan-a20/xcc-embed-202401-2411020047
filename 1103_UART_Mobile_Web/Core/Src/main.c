/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2022 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "rtc.h"
#include "tim.h"
#include "usart.h"
#include "gpio.h"
#include "fsmc.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "stdio.h"
#include "string.h"
#include "lcd.h"
#include "dht11.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/* 320 x 240 landscape LCD. Top half = white, bottom half = blue. */
#define LCD_W              320u
#define LCD_H              240u
#define TOP_H              120u

#define TITLE_Y            8u
#define TITLE_SIZE         16u
#define TIME_Y             44u
#define TIME_SIZE          32u
#define TIME_X             96u                 /* "HH:MM:SS" = 8 * 16 px    */
#define TIME_W             128u
#define DATE_Y             88u
#define DATE_SIZE          24u

/* Bottom (blue) zone: sensor values, sensor state and telemetry counters. */
#define SENSOR_Y           124u
#define SENSOR_SIZE        24u
#define HUMI_Y             150u
#define STATUS_Y           176u
#define STATUS_SIZE        16u
#define STATS1_Y           196u
#define STATS2_Y           210u
#define STATS3_Y           224u
#define STATS_SIZE         12u

#define FRAME_LEN          7u                  /* y, m, d, week, h, m, s     */
#define DHT_PERIOD_MS      2000u              /* >=2 s after power-up / tx  */

/* Outbound text queue: the RX ISR only enqueues, the main loop transmits.
   No blocking wait is ever performed inside a receive callback.            */
#define TXQ_MAX            48u
#define TXQ_LEN            40u

/*
 * T7 fault injection (TEST COPY ONLY).
 * Set to 1 -> rebuild -> download -> observe ERR,DHT11,3 / stale on the web
 * page, then set back to 0 -> rebuild -> download again.
 * The submitted firmware MUST keep this at 0.  When enabled, the real sensor
 * is not read at all, so the last good temperature/humidity and its time are
 * preserved exactly as a genuine checksum failure would do.
 */
#define DHT11_FAULT_INJECT 0u
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */
/* --- Chapter 11 hardware resources (kept unchanged) --- */
uint16_t *SEG_ADDR = (uint16_t *)(0x68000000);
uint8_t smgduan[10] = {0xc0, 0xf9, 0xa4, 0xb0, 0x99, 0x92, 0x82, 0xf8, 0x80, 0x90};
uint8_t smgwei[6]  = {0xfe, 0xfd, 0xfb, 0xf7, 0xef, 0xdf};

/* --- Software clock and calendar (TIM6 driven, no battery-backed RTC) --- */
volatile uint8_t Hour   = 9u;
volatile uint8_t Minute = 41u;
volatile uint8_t Second = 33u;
volatile uint8_t Year   = 26u;     /* 2000..2099 -> 2026 */
volatile uint8_t Month  = 11u;
volatile uint8_t Day    = 28u;
volatile uint8_t Week   = 6u;      /* 1..7 = Monday..Sunday */

volatile uint8_t ShowBuff[6];
volatile uint8_t ClockFresh  = 1u;
volatile uint8_t DateFresh   = 1u;
volatile uint8_t SensorFresh = 1u;

/* --- USART1: seven raw bytes downlink, LF-terminated text uplink --- */
uint8_t RxByte;                     /* only touched inside the RX ISR       */
uint8_t RxFrame[FRAME_LEN];
volatile uint8_t RxIndex  = 0u;
uint8_t RxAck = 0u;                /* uint8_t wraps 255 -> 0 automatically */
volatile uint16_t BadFrameCount = 0u;

char          TxQ[TXQ_MAX][TXQ_LEN];
uint8_t       TxQLen[TXQ_MAX];
volatile uint8_t TxQWr  = 0u;
volatile uint8_t TxQRd  = 0u;
volatile uint8_t TxQCnt = 0u;

volatile uint16_t EnvCount = 0u;   /* ENV messages sent since power-up      */
volatile uint16_t ErrCount = 0u;   /* ERR messages sent since power-up      */
uint16_t EnvSeq = 0u;              /* sample sequence, resets only on boot  */
volatile uint8_t LastTimeResult = 0u;  /* 0 none, 1 TIME,OK, 2 TIME,INVALID */

/* --- DHT11 on PC13 --- */
DHT11_Status Dht;
uint32_t DhtNextTick;

/* --- shared text buffer --- */
uint8_t TempStr[64];

static const char *WeekName[7] = {
  "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"
};

static const uint8_t MonthDays[12] = {
  31u, 28u, 31u, 30u, 31u, 30u, 31u, 31u, 30u, 31u, 30u, 31u
};
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */
void DsgShowTime(void);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/* Number of days in a given month of the 2000..2099 calendar. */
static uint8_t DaysInMonth(uint8_t year, uint8_t month)
{
  uint8_t dim = MonthDays[month - 1u];
  /* 2100 is outside the experiment range, so the /4 rule is sufficient. */
  if ((month == 2u) && (((2000u + (uint16_t)year) % 4u) == 0u))
  {
    dim = 29u;
  }
  return dim;
}

/*
 * A frame is applied only when all seven raw bytes are legal.
 *   f[0] year  0..99  (2000..2099)
 *   f[1] month 1..12
 *   f[2] day   1..days_of_month (leap year aware)
 *   f[3] week  1..7  (Monday..Sunday)
 *   f[4] hour  0..23, f[5] minute 0..59, f[6] second 0..59
 * 0xFF is illegal in EVERY field, so the host's 0xFF boundary probe can
 * never commit a mixed date (T6: an illegal frame leaves the clock intact).
 */
static uint8_t FrameIsValid(const uint8_t *f)
{
  if (f[0] > 99u)                    { return 0u; }
  if ((f[1] < 1u) || (f[1] > 12u))  { return 0u; }
  if ((f[3] < 1u) || (f[3] > 7u))   { return 0u; }
  if (f[4] > 23u)                   { return 0u; }
  if (f[5] > 59u)                   { return 0u; }
  if (f[6] > 59u)                   { return 0u; }
  if ((f[2] < 1u) || (f[2] > DaysInMonth(f[0], f[1]))) { return 0u; }
  return 1u;
}

/* TIM6 one-second tick. Also rolls the calendar over at midnight. */
static void AdvanceOneSecond(void)
{
  if (++Second < 60u) { return; }
  Second = 0u;
  if (++Minute < 60u) { return; }
  Minute = 0u;
  if (++Hour < 24u)   { return; }
  Hour = 0u;

  if (++Week > 7u) { Week = 1u; }
  if (++Day > DaysInMonth(Year, Month))
  {
    Day = 1u;
    if (++Month > 12u)
    {
      Month = 1u;
      if (++Year > 99u) { Year = 0u; }
    }
  }
  DateFresh = 1u;
}

/* ------------------------------------------------------------------ */
/* Outbound text queue                                                */
/* ------------------------------------------------------------------ */

/* Called from the RX ISR. Copy-only, bounded, never waits. */
static void TxQ_Push(const char *s)
{
  uint8_t i, n = 0u;
  uint32_t primask;

  /* Both the RX ISR and the main loop enqueue; the index/count update must
     be atomic.  The section is only a <=40 byte copy, so it stays short. */
  primask = __get_PRIMASK();
  __disable_irq();
  if (TxQCnt >= TXQ_MAX)
  {
    __set_PRIMASK(primask);
    return;                             /* overload: drop, never block */
  }
  i = TxQWr;
  while ((s[n] != '\0') && (n < (TXQ_LEN - 1u)))
  {
    TxQ[i][n] = s[n];
    n++;
  }
  TxQLen[i] = n;
  TxQWr = (uint8_t)((i + 1u) % TXQ_MAX);
  TxQCnt++;
  __set_PRIMASK(primask);
}

/* Decimal conversion without sprintf() inside an ISR. */
static uint8_t U8ToDec(char *dst, uint8_t v)
{
  uint8_t k = 0u;
  if (v >= 100u) { dst[k++] = (char)('0' + v / 100u); v = (uint8_t)(v % 100u); }
  if ((v >= 10u) || (k != 0u)) { dst[k++] = (char)('0' + v / 10u); }
  dst[k++] = (char)('0' + v % 10u);
  return k;
}

/* New-protocol ACK: "ACK,<cumulative count>\n" (count wraps 255 -> 0). */
static void TxQ_PushAck(uint8_t ack)
{
  char b[12];
  uint8_t k = 0u;

  b[k++] = 'A'; b[k++] = 'C'; b[k++] = 'K'; b[k++] = ',';
  k += U8ToDec(&b[k], ack);
  b[k++] = '\n';
  b[k]   = '\0';
  TxQ_Push(b);
}

/* Direct DR access: no HAL lock, no transmit-complete polling. */
static void UART1_SendString(const char *s, uint8_t n)
{
  uint8_t i;
  for (i = 0u; i < n; i++)
  {
    uint32_t guard = 200000u;
    while ((__HAL_UART_GET_FLAG(&huart1, UART_FLAG_TXE) == RESET) && (guard-- != 0u))
    {
      /* wait for an empty transmit data register, bounded */
    }
    if (guard == 0u) { return; }
    USART1->DR = (uint8_t)s[i];
  }
}

/* Drained by the main loop, so no communication wait sits in an ISR. */
static void TxQ_Drain(void)
{
  char local[TXQ_LEN];
  uint8_t n;

  while (TxQCnt != 0u)
  {
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    n = TxQLen[TxQRd];
    memcpy(local, TxQ[TxQRd], n);
    local[n] = '\0';
    TxQRd  = (uint8_t)((TxQRd + 1u) % TXQ_MAX);
    TxQCnt--;
    __set_PRIMASK(primask);

    UART1_SendString(local, n);
  }
}

/* ------------------------------------------------------------------ */
/* LCD helpers                                                        */
/* ------------------------------------------------------------------ */

/* Centred text with a full-width background wipe first, so a shorter
   weekday (Wednesday -> Monday) never leaves stale pixels. */
static void LCD_CenterLine(uint16_t y, const char *s, uint16_t fc, uint16_t bc, uint8_t size)
{
  uint16_t len = (uint16_t)strlen(s);
  uint16_t width = (uint16_t)(len * (uint16_t)size / 2u);
  int16_t x = (int16_t)((LCD_W - width) / 2u);

  LCD_Fill(0u, y, LCD_W, (uint16_t)(y + size), bc);
  if (x < 0) { x = 0; }
  LCD_ShowString((u16)x, y, (const u8 *)s, fc, bc, size, 0u);
}

/* Static two-zone background, drawn once at power-up. */
static void LCD_DrawFrame(void)
{
  LCD_Fill(0u, 0u, LCD_W, TOP_H, WHITE);
  LCD_Fill(0u, TOP_H, LCD_W, LCD_H, BLUE);
}

static void LCD_ShowTitle(void)
{
  LCD_CenterLine(TITLE_Y, "USART Telemetry + Web Monitor", BLUE, WHITE, TITLE_SIZE);
}

/* Large red time on a green block, centred in the white zone. */
static void LCD_ShowClock(void)
{
  LCD_Fill(0u, (uint16_t)(TIME_Y - 4u), LCD_W, (uint16_t)(TIME_Y + TIME_SIZE + 4u), WHITE);
  LCD_Fill((uint16_t)(TIME_X - 8u), (uint16_t)(TIME_Y - 4u),
           (uint16_t)(TIME_X + TIME_W + 8u), (uint16_t)(TIME_Y + TIME_SIZE + 4u), GREEN);

  sprintf((char *)TempStr, "%02d:%02d:%02d", (int)Hour, (int)Minute, (int)Second);
  LCD_ShowString(TIME_X, TIME_Y, (const u8 *)TempStr, RED, GREEN, TIME_SIZE, 0u);
}

static void LCD_ShowDate(void)
{
  sprintf((char *)TempStr, "20%02d-%02d-%02d  %s",
          (int)Year, (int)Month, (int)Day, WeekName[Week - 1u]);
  LCD_CenterLine(DATE_Y, (const char *)TempStr, BLUE, WHITE, DATE_SIZE);
}

/* Bottom blue zone: last valid reading, sensor status, telemetry counters. */
static void LCD_ShowSensor(void)
{
  const char *tres = (LastTimeResult == 1u) ? "OK" :
                     (LastTimeResult == 2u) ? "INVALID" : "--";

  LCD_Fill(0u, TOP_H, LCD_W, LCD_H, BLUE);

  if (Dht.has_valid_data != 0u)
  {
    sprintf((char *)TempStr, "Temp: %d.%d C", (int)Dht.temp_int, (int)Dht.temp_dec);
  }
  else
  {
    strcpy((char *)TempStr, "Temp: --.- C");
  }
  LCD_ShowString(8u, SENSOR_Y, (const u8 *)TempStr, WHITE, BLUE, SENSOR_SIZE, 0u);

  if (Dht.has_valid_data != 0u)
  {
    sprintf((char *)TempStr, "Humi: %d.%d %%RH", (int)Dht.humi_int, (int)Dht.humi_dec);
  }
  else
  {
    strcpy((char *)TempStr, "Humi: --.- %RH");
  }
  LCD_ShowString(8u, HUMI_Y, (const u8 *)TempStr, WHITE, BLUE, SENSOR_SIZE, 0u);

  /* Failed reads are flagged, but the last good values stay on screen. */
  if (Dht.has_valid_data == 0u)
  {
    strcpy((char *)TempStr, "DHT11: NO DATA");
  }
  else if (Dht.last_result == (uint8_t)DHT11_OK)
  {
    strcpy((char *)TempStr, "DHT11: OK");
  }
  else
  {
    sprintf((char *)TempStr, "DHT11: %s KEEP",
            DHT11_ResultText((DHT11_Result)Dht.last_result));
  }
  LCD_ShowString(8u, STATUS_Y, (const u8 *)TempStr, YELLOW, BLUE, STATUS_SIZE, 0u);

  /* Driver-side failure classification (debug halt vs. real sensor fault). */
  sprintf((char *)TempStr, "OK%d TO%d CK%d P%d CF%d BAD%d",
          (int)Dht.ok_count, (int)Dht.timeout_count, (int)Dht.checksum_count,
          (int)Dht.pause_count, (int)Dht.consecutive_fail, (int)BadFrameCount);
  LCD_ShowString(8u, STATS1_Y, (const u8 *)TempStr, WHITE, BLUE, STATS_SIZE, 0u);

  /* New uplink: ENV/ERR counters, cumulative ACK, last TIME result. */
  sprintf((char *)TempStr, "ENV%d ERR%d ACK%d SEQ%d T:%s",
          (int)EnvCount, (int)ErrCount, (int)RxAck, (int)EnvSeq, tres);
  LCD_ShowString(8u, STATS2_Y, (const u8 *)TempStr, WHITE, BLUE, STATS_SIZE, 0u);

  LCD_ShowString(8u, STATS3_Y, (const u8 *)"TX: ENV/ERR -> PC : HTTP 8765",
                 WHITE, BLUE, STATS_SIZE, 0u);
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_FSMC_Init();
  MX_TIM6_Init();
  MX_TIM7_Init();
  MX_USART1_UART_Init();
  MX_RTC_Init();
  /* USER CODE BEGIN 2 */
  DHT11_GPIO_Init();       /* PC13 idle high + DWT microsecond timing */
  LCD_Init();

  LCD_DrawFrame();
  LCD_ShowTitle();
  LCD_ShowClock();
  LCD_ShowDate();
  LCD_ShowSensor();        /* shows "NO DATA" until the first valid reading */

  ShowBuff[0] = Hour   / 10u; ShowBuff[1] = Hour   % 10u;
  ShowBuff[2] = Minute / 10u; ShowBuff[3] = Minute % 10u;
  ShowBuff[4] = Second / 10u; ShowBuff[5] = Second % 10u;

  HAL_TIM_Base_Start_IT(&htim6);       /* 1 s software clock             */
  HAL_TIM_Base_Start_IT(&htim7);       /* 1 ms seven-segment scan        */
  HAL_UART_Receive_IT(&huart1, &RxByte, 1u);

  /* Boot banner: the host uses it to detect a board reset and to clear a
     stale "time synced" hint.  It is deliberately NOT a temperature. */
  TxQ_Push("Hello World\n");

  /* >=2 s after power-up before the first DHT11 transaction. */
  DhtNextTick = HAL_GetTick() + DHT_PERIOD_MS;
  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* Seven-segment display buffer (scanned by TIM7 ISR). */
    ShowBuff[0] = Hour   / 10u; ShowBuff[1] = Hour   % 10u;
    ShowBuff[2] = Minute / 10u; ShowBuff[3] = Minute % 10u;
    ShowBuff[4] = Second / 10u; ShowBuff[5] = Second % 10u;

    /* Local functions never depend on the PC or the network (T1/T9/T10). */
    if (ClockFresh  != 0u) { LCD_ShowClock();  ClockFresh  = 0u; }
    if (DateFresh   != 0u) { LCD_ShowDate();   DateFresh   = 0u; }
    if (SensorFresh != 0u) { LCD_ShowSensor(); SensorFresh = 0u; }

    /* Flush outbound text (ACK/TIME/ENV/ERR/Hello). */
    TxQ_Drain();

    /*
     * IMPORTANT: RxIndex is NOT cleared on a timeout.  A short frame leaves
     * its bytes in the next packet; the host deliberately detects and repairs
     * that offset with the 7 x 0xFF probe (see host/server.py).  Clearing it
     * here would silently destroy the offset the recovery algorithm needs.
     * Every group of 7 bytes is always answered, so the host can re-align.
     */

    /* One bounded DHT11 transaction every >=2 s; hard timeouts inside the
       driver mean a missing sensor can never stall the clock, USART or scan. */
    if ((int32_t)(HAL_GetTick() - DhtNextTick) >= 0)
    {
      DHT11_Result r;
#if (DHT11_FAULT_INJECT != 0u)
      /* TEST COPY ONLY: reproduce a checksum failure without touching the
         real sensor, so the last valid reading and its time are preserved. */
      Dht.last_result = (uint8_t)DHT11_ERR_CHECKSUM;
      if (Dht.checksum_count < 0xFFFFu) { Dht.checksum_count++; }
      if (Dht.consecutive_fail < 255u)  { Dht.consecutive_fail++; }
      r = DHT11_ERR_CHECKSUM;
#else
      r = DHT11_Read(&Dht);
#endif
      if (r == DHT11_OK)
      {
        /* ENV,<seq>,<temp>,<humi>,OK + LF : one message per valid sample. */
        sprintf((char *)TempStr, "ENV,%d,%d.%d,%d.%d,OK\n",
                (int)EnvSeq, (int)Dht.temp_int, (int)Dht.temp_dec,
                (int)Dht.humi_int, (int)Dht.humi_dec);
        EnvCount++;
        EnvSeq++;
      }
      else
      {
        /* ERR,DHT11,<code> + LF : never disguise a failure as a zero value. */
        sprintf((char *)TempStr, "ERR,DHT11,%d\n", (int)r);
        ErrCount++;
      }
      TxQ_Push((const char *)TempStr);

      DhtNextTick = HAL_GetTick() + DHT_PERIOD_MS;
      SensorFresh = 1u;
    }
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure the main internal regulator output voltage
  */
  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_LSI|RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.LSIState = RCC_LSI_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLM = 4;
  RCC_OscInitStruct.PLL.PLLN = 168;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
  RCC_OscInitStruct.PLL.PLLQ = 4;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV4;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV2;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_5) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */

/* Chapter 11 helper, kept for compatibility with the original lab code. */
void DsgShowTime(void)
{
  uint16_t i;
  *SEG_ADDR = (uint16_t)((smgwei[0] << 8) + smgduan[Hour / 10u]);
  for (i = 0u; i < 2000u; i++);
  *SEG_ADDR = (uint16_t)((smgwei[1] << 8) + (smgduan[Hour % 10u] & 0x7fu));
  for (i = 0u; i < 2000u; i++);
  *SEG_ADDR = (uint16_t)((smgwei[2] << 8) + smgduan[Minute / 10u]);
  for (i = 0u; i < 2000u; i++);
  *SEG_ADDR = (uint16_t)((smgwei[3] << 8) + (smgduan[Minute % 10u] & 0x7fu));
  for (i = 0u; i < 2000u; i++);
  *SEG_ADDR = (uint16_t)((smgwei[4] << 8) + smgduan[Second / 10u]);
  for (i = 0u; i < 2000u; i++);
  *SEG_ADDR = (uint16_t)((smgwei[5] << 8) + smgduan[Second % 10u]);
  for (i = 0u; i < 2000u; i++);
}

/* PE0 = hour, PE1 = minute, PE2 = second (falling edge, pull-up). */
void HAL_GPIO_EXTI_Callback(uint16_t GPIO_Pin)
{
  volatile uint32_t n = 8000u;
  uint32_t primask;

  /* Short debounce WITHOUT HAL_Delay(): SysTick has a lower priority than
     EXTI, so HAL_Delay() inside this ISR would deadlock the original code. */
  while (n--) { __NOP(); }
  if (HAL_GPIO_ReadPin(GPIOE, GPIO_Pin) != GPIO_PIN_RESET) { return; }

  primask = __get_PRIMASK();
  __disable_irq();
  switch (GPIO_Pin)
  {
    case GPIO_PIN_0: if (++Hour   == 24u) { Hour   = 0u; } break;
    case GPIO_PIN_1: if (++Minute == 60u) { Minute = 0u; } break;
    case GPIO_PIN_2: if (++Second == 60u) { Second = 0u; } break;
    default: break;
  }
  __set_PRIMASK(primask);
  ClockFresh = 1u;
}

void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim)
{
  static uint8_t FreshenIndex = 0u;

  if (htim->Instance == TIM6)
  {
    AdvanceOneSecond();
    ClockFresh = 1u;
  }
  if (htim->Instance == TIM7)
  {
    if ((FreshenIndex == 1u) || (FreshenIndex == 3u))
    {
      *SEG_ADDR = (uint16_t)((smgwei[FreshenIndex] << 8) +
                             (smgduan[ShowBuff[FreshenIndex]] & 0x7fu));
    }
    else
    {
      *SEG_ADDR = (uint16_t)((smgwei[FreshenIndex] << 8) +
                             smgduan[ShowBuff[FreshenIndex]]);
    }
    if (++FreshenIndex == 6u) { FreshenIndex = 0u; }
  }
}

int fputc(int ch, FILE *f)
{
  HAL_UART_Transmit(&huart1, (uint8_t *)&ch, 1u, 1000u);
  return ch;
}

/*
 * USART1 RX: collect 7 raw bytes (year, month, day, week, hour, minute,
 * second).  Every byte is acknowledged with a cumulative, LF-terminated
 * TEXT counter ("ACK,<n>\n"), not a single binary byte.  Only a complete
 * AND fully legal frame updates the clock and produces "TIME,OK\n";
 * a complete but illegal frame (including the host's 0xFF probes) produces
 * "TIME,INVALID\n" and leaves the running clock untouched.
 *
 * RX is re-armed before any queue work so a host streaming bytes back to
 * back cannot lose one.  Outbound text is only enqueued here; the main
 * loop transmits it (no wait inside the ISR).
 */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
  if (huart->Instance == USART1)
  {
    uint8_t b = RxByte;
    uint32_t primask;

    /* Re-arm RX first: the reply path must never gate reception. */
    HAL_UART_Receive_IT(&huart1, &RxByte, 1u);

    RxAck++;                       /* uint8_t wraps 255 -> 0 by itself */
    TxQ_PushAck(RxAck);           /* ACK line always precedes TIME line */

    RxFrame[RxIndex++] = b;
    if (RxIndex == FRAME_LEN)
    {
      RxIndex = 0u;
      if (FrameIsValid(RxFrame) != 0u)
      {
        primask = __get_PRIMASK();
        __disable_irq();
        Year   = RxFrame[0]; Month  = RxFrame[1]; Day    = RxFrame[2];
        Week   = RxFrame[3]; Hour   = RxFrame[4]; Minute = RxFrame[5];
        Second = RxFrame[6];
        __set_PRIMASK(primask);
        ClockFresh = 1u;
        DateFresh  = 1u;
        LastTimeResult = 1u;
        TxQ_Push("TIME,OK\n");
      }
      else
      {
        if (BadFrameCount < 0xFFFFu) { BadFrameCount++; }
        LastTimeResult = 2u;
        TxQ_Push("TIME,INVALID\n");
      }
      SensorFresh = 1u;
    }
  }
}
/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
