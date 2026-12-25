/*
 * status_led.h — patterns of the green status LED (driven by defaultTask).
 *
 * One look at the panel tells whether the gateway takes MQTT commands:
 *
 *   slow blink     (toggles every 500 ms) ready: link up, MQTT connected and
 *                  the broker confirmed the subscription to the commands
 *   fast flicker   (toggles every 100 ms) not ready: starting, no link, no
 *                  config or no broker
 *
 * It says nothing about the Modbus side. A broker that vanishes without
 * closing the connection is noticed by the MQTT keep-alive, within 90 s.
 *
 * A fault that ends in a reset can first show itself on the LED:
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
    LED_WAIT = 0,    /* from the start until commands get through, and when they stop */
    LED_READY,       /* MQTT commands get through */
    LED_SOS,         /* led_sos_on() from the moment it was set */
} LedMode;

/* defaultTask toggles the LED every so many ms (not for LED_SOS). */
static inline uint32_t led_toggle_ms(LedMode m) { return m == LED_READY ? 500u : 100u; }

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
