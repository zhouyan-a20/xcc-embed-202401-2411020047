#ifndef __DHT11_H
#define __DHT11_H

#include "main.h"

/*
 * DHT11 single-wire data pin: PC13 (PC13-ANTI_TAMP).
 * It is declared as GPIO_Output / user label "DHT11" in Template.ioc.
 * The pin direction is switched between output and input by the driver.
 */
#define DHT11_GPIO_PORT       GPIOC
#define DHT11_GPIO_PIN        GPIO_PIN_13
#define DHT11_GPIO_PIN_NUM    13u

/* Result of one complete bus transaction. */
typedef enum
{
  DHT11_OK = 0,
  DHT11_ERR_NO_RESPONSE,    /* sensor never generated the response pulse      */
  DHT11_ERR_TIMEOUT,        /* a 40-bit data window timed out                */
  DHT11_ERR_CHECKSUM,       /* low byte of the 40-bit sum did not match      */
  DHT11_ERR_PAUSE_SUSPECT   /* timeout that coincides with a CPU debug halt  */
} DHT11_Result;

/*
 * Sensor snapshot + statistics.
 * has_valid_data == 0  -> no successful reading since power-up.
 * On a failed transaction the temperature and humidity fields are
 * deliberately left untouched so the last good values stay on the LCD
 * (requirement 7).
 */
typedef struct
{
  uint8_t  has_valid_data;
  uint8_t  temp_int;
  uint8_t  temp_dec;
  uint8_t  humi_int;
  uint8_t  humi_dec;
  uint8_t  last_result;
  uint8_t  consecutive_fail;
  uint16_t ok_count;
  uint16_t timeout_count;      /* NO_RESPONSE + TIMEOUT + PAUSE_SUSPECT */
  uint16_t checksum_count;
  uint16_t pause_count;        /* debug-halt gaps explicitly detected     */
  uint16_t transient_count;    /* isolated miss followed by a good read   */
} DHT11_Status;

void          DHT11_GPIO_Init(void);
DHT11_Result  DHT11_Read(DHT11_Status *st);
const char   *DHT11_ResultText(DHT11_Result r);

#endif /* __DHT11_H */
