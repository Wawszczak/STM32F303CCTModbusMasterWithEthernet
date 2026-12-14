/*
 * status_led.h — patterns of the green status LED (driven by defaultTask).
 *
 * Normally the LED toggles every 500 ms. A fault that ends in a reset can
 * first show itself on the LED, so it can be told apart without a UART:
 *
 *   SOS  no TFTP server (DHCP gave no option 66). Three times: 3 s dark,
 *        then ...---... (Morse unit 200 ms), then the gateway resets.
 *
 * Header-only and free of HAL calls so the host tests can check it.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    LED_BLINK = 0,   /* default: toggle every 500 ms */
    LED_SOS,         /* led_sos_on() from the moment it was set */
} LedMode;

#define LED_SOS_UNIT_MS    200u   /* Morse unit: dot = 1, dash = 3, gaps 1 / 3 */
#define LED_SOS_PAUSE_U     15u   /* 3 s dark before each SOS */
#define LED_SOS_REPEATS      3u

/* One SOS, one char per unit: dots, letter gap, dashes, letter gap, dots. */
#define LED_SOS_PATTERN    "10101" "000" "11101110111" "000" "10101"
#define LED_SOS_LEN_U      (sizeof(LED_SOS_PATTERN) - 1u)        /* 27 units */
#define LED_SOS_PERIOD_U   (LED_SOS_PAUSE_U + LED_SOS_LEN_U)    /* 42 units */
#define LED_SOS_TOTAL_MS   (LED_SOS_REPEATS * LED_SOS_PERIOD_U * LED_SOS_UNIT_MS) /* 25.2 s */

/* LED state t_ms after the SOS signal started; dark once all repeats are over. */
static inline bool led_sos_on(uint32_t t_ms)
{
    uint32_t u = t_ms / LED_SOS_UNIT_MS;
    if (u >= LED_SOS_REPEATS * LED_SOS_PERIOD_U) return false;
    u %= LED_SOS_PERIOD_U;
    if (u < LED_SOS_PAUSE_U) return false;
    return LED_SOS_PATTERN[u - LED_SOS_PAUSE_U] == '1';
}

/* Set by any task, read by defaultTask every 100 ms. */
extern volatile LedMode gLedMode;
