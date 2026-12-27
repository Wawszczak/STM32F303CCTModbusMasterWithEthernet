/*
 * mb_rx.h — which USART receive errors end a Modbus reply.
 *
 * Noise flag alone: the three samples of a bit differed and the receiver took
 * the majority. The byte is stored and reception goes on, so the reply is
 * collected to its end and its CRC decides. Framing, parity and overrun
 * errors mean a wrong or lost byte: the reply is dropped at once.
 *
 * Header-only and free of HAL calls so the host tests can check it.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define MB_UART_ERR_NOISE  0x02u     /* = HAL_UART_ERROR_NE (checked in ModbusTask.c) */

static inline bool mb_uart_noise_only(uint32_t hal_error_code)
{
    return hal_error_code == MB_UART_ERR_NOISE;
}
