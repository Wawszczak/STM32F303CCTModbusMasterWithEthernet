/*
 * Host tests for Core/Inc/status_led.h (patterns of the status LED).
 */
#include "test.h"
#include "status_led.h"
#include <string.h>

/* Render the whole signal as one char per Morse unit. */
static void render(char *out, size_t n)
{
    for (size_t u = 0; u < n; u++)
        out[u] = led_sos_on((uint32_t)(u * LED_SOS_UNIT_MS + LED_SOS_UNIT_MS / 2u)) ? '1' : '0';
    out[n] = '\0';
}

static void sos_three_times_with_3s_gaps(void)
{
    const size_t n = LED_SOS_REPEATS * LED_SOS_PERIOD_U;
    char got[256], want[256] = "";
    render(got, n);
    for (unsigned r = 0; r < 3; r++)
        strcat(want, "000000000000000" "10101" "000" "11101110111" "000" "10101");
    CHECK(strcmp(got, want) == 0);
    CHECK(LED_SOS_TOTAL_MS == 25200u);
}

static void dot_is_200ms_dash_600ms(void)
{
    uint32_t t0 = LED_SOS_PAUSE_U * LED_SOS_UNIT_MS;            /* first dot starts at 3 s */
    CHECK(!led_sos_on(t0 - 1u));
    CHECK(led_sos_on(t0));
    CHECK(led_sos_on(t0 + 199u));
    CHECK(!led_sos_on(t0 + 200u));
    uint32_t d0 = t0 + 8u * LED_SOS_UNIT_MS;                     /* first dash */
    CHECK(led_sos_on(d0));
    CHECK(led_sos_on(d0 + 599u));
    CHECK(!led_sos_on(d0 + 600u));
}

static void dark_after_the_signal(void)
{
    CHECK(!led_sos_on(LED_SOS_TOTAL_MS));
    CHECK(!led_sos_on(LED_SOS_TOTAL_MS + 5000u));
    CHECK(!led_sos_on(0xFFFFFFFFu));
}

static void slow_only_when_ready(void)
{
    CHECK_EQ(LED_WAIT, 0);                                       /* the state after a reset */
    CHECK_EQ(led_toggle_ms(LED_READY), 500);
    CHECK_EQ(led_toggle_ms(LED_WAIT), 100);
}

int main(void)
{
    RUN(slow_only_when_ready);
    RUN(sos_three_times_with_3s_gaps);
    RUN(dot_is_200ms_dash_600ms);
    RUN(dark_after_the_signal);
    TEST_MAIN_END();
}
