/*
 * Host tests for Core/Inc/mb_rx.h (which USART errors end a Modbus reply).
 * Bits as in the HAL: 1 parity, 2 noise, 4 framing, 8 overrun.
 */
#include "test.h"
#include "mb_rx.h"

static void only_plain_noise_is_left_to_the_crc(void)
{
    CHECK(mb_uart_noise_only(0x2u));
    for (uint32_t e = 0; e < 0x40u; e++)
        if (e != 0x2u) CHECK(!mb_uart_noise_only(e));
}

int main(void)
{
    RUN(only_plain_noise_is_left_to_the_crc);
    TEST_MAIN_END();
}
