/*
 * ModbusTask.c — polls Modbus RTU slave lines round-robin and stores the
 *                values in telemetry.c, which publishes them via MQTT.
 *
 * Reception is interrupt-driven (HAL_UARTEx_ReceiveToIdle_IT), armed right
 * after the request has left the wire. The previous blocking
 * HAL_UART_Receive after vTaskDelay(2) lost replies from slaves answering
 * within ~2 ms (USART overrun -> timeout) and busy-waited the CPU for the
 * whole reply. Idle-line detection also ends a 5-byte exception reply, which
 * used to wait for the full expected length and be reported as a timeout.
 */
#include "ModbusTask.h"
#include "Modbus.h"
#include "telemetry.h"
#include "FreeRTOS.h"
#include "task.h"
#include "stm32f3xx_hal.h"
#include <string.h>
#include <stdio.h>

#define MODBUS_TASK_STACK   512u    /* words */
#define MODBUS_TASK_PRIO    (tskIDLE_PRIORITY + 2u)
#define MODBUS_TX_TIMEOUT   100u    /* ms, HAL_UART_Transmit (8-byte request) */

/* RS-485 transceiver DE (Driver Enable), PA12 — see main.c MX_GPIO_Init_2.
 * USART1 is set up with HAL_MultiProcessor_Init (no hardware auto-DE), so DE
 * must be toggled manually around each transmit. */
#define MODBUS_DE_GPIO_Port GPIOA
#define MODBUS_DE_Pin       GPIO_PIN_12

extern UART_HandleTypeDef huart1;
extern IWDG_HandleTypeDef hiwdg;

static TaskHandle_t      s_task;
static volatile uint16_t s_rx_size;   /* bytes delivered by the last RX event */
static volatile uint8_t  s_rx_error;  /* USART error (overrun, framing, noise) */

/* ---- USART1 interrupt callbacks (HAL_UART_IRQHandler, priority 5) ---- */
void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *huart, uint16_t size)
{
    if (huart != &huart1 || s_task == NULL) return;
    s_rx_size = size;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart != &huart1 || s_task == NULL) return;
    s_rx_error = 1u;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

/* Expected Modbus response size for a given function and register count. */
static uint8_t response_len(uint8_t func, uint8_t count) {
    switch (func) {
        case READ_HOLDING_REGISTERS:
        case READ_INPUT_REGISTERS:
            return (uint8_t)(5u + (uint8_t)(count * 2u));
        case READ_COIL_STATUS:
        case READ_INPUT_STATUS:
            return (uint8_t)(5u + (uint8_t)((count + 7u) / 8u));
        default:
            return 8u;
    }
}

static void rx_flush(void)
{
    __HAL_UART_SEND_REQ(&huart1, UART_RXDATA_FLUSH_REQUEST);
    __HAL_UART_CLEAR_FLAG(&huart1, UART_CLEAR_OREF | UART_CLEAR_NEF |
                                   UART_CLEAR_FEF | UART_CLEAR_IDLEF);
}

typedef enum { MB_OK, MB_TX_FAIL, MB_TIMEOUT, MB_UART_ERROR } MbResult;

/* Send a request and collect the reply into rx (up to `expect` bytes).
 * Returns the byte count in *got. Ends early on a complete exception reply. */
static MbResult transact(const uint8_t *tx, uint8_t tx_len, uint8_t *rx,
                         uint8_t expect, uint32_t timeout_ms, uint8_t *got)
{
    *got = 0;
    HAL_UART_AbortReceive(&huart1);
    rx_flush();
    s_rx_error = 0;
    (void)ulTaskNotifyTake(pdTRUE, 0);                 /* drop a stale notification */

    HAL_GPIO_WritePin(MODBUS_DE_GPIO_Port, MODBUS_DE_Pin, GPIO_PIN_SET);
    HAL_StatusTypeDef st = HAL_UART_Transmit(&huart1, (uint8_t *)tx, tx_len, MODBUS_TX_TIMEOUT);
    HAL_GPIO_WritePin(MODBUS_DE_GPIO_Port, MODBUS_DE_Pin, GPIO_PIN_RESET);  /* Transmit waited for TC */
    if (st != HAL_OK) return MB_TX_FAIL;

    rx_flush();                                         /* own echo, if the transceiver's RE is not tied to DE */
    TickType_t start = xTaskGetTickCount();
    TickType_t limit = pdMS_TO_TICKS(timeout_ms);

    while (*got < expect) {
        if (HAL_UARTEx_ReceiveToIdle_IT(&huart1, rx + *got, (uint16_t)(expect - *got)) != HAL_OK)
            return MB_UART_ERROR;
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit ||
            ulTaskNotifyTake(pdTRUE, limit - elapsed) == 0) {
            HAL_UART_AbortReceive(&huart1);
            return MB_TIMEOUT;
        }
        if (s_rx_error) {
            HAL_UART_AbortReceive(&huart1);
            return MB_UART_ERROR;
        }
        *got = (uint8_t)(*got + s_rx_size);
        if (*got == 5u && (rx[1] & 0x80u)) break;      /* exception reply: id, fc|0x80, code, crc */
        /* fewer bytes than expected: the slave paused mid-frame, keep collecting */
    }
    return MB_OK;
}

static void modbus_task(void *arg) {
    const DeviceConfig *cfg = (const DeviceConfig *)arg;

    uint8_t tx_frame[64];
    uint8_t rx_frame[64];
    uint8_t line = 0;
    /* vTaskDelay(n) can return after n-1 tick periods: +1 tick guarantees the
     * configured gap (>= 1.75 ms Modbus inter-frame time). */
    const TickType_t gap = pdMS_TO_TICKS(cfg->modbus_poll_delay_ms) + 1u;

    for (;;) {
        if (cfg->slave_count == 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        const ModbusSlaveConfig *sl = &cfg->slaves[line];

        Packet pkt;
        memset(&pkt, 0, sizeof(pkt));
        modbus_constructPacket(&pkt, sl->id, sl->function, sl->start_reg, sl->reg_count);
        uint8_t tx_len = modbus_constructRawFrame(tx_frame, &pkt, NULL);

        uint8_t got;
        MbResult r = transact(tx_frame, tx_len, rx_frame,
                              response_len(sl->function, sl->reg_count),
                              cfg->modbus_timeout_ms, &got);
        if (r == MB_OK) {
            uint16_t regs[MODBUS_MAX_REGS] = {0};
            modbus_processReply(rx_frame, got, &pkt, regs);
            if (pkt.successful_requests > 0u)
                telem_update(line, regs, sl->reg_count);
            else if (pkt.exception_errors > 0u)
                printf("[MB] Slave %u exception %u\n", sl->id, (unsigned)rx_frame[2]);
            else
                printf("[MB] Slave %u bad reply (%u B)\n", sl->id, got);
        } else {
            printf("[MB] Slave %u %s\n", sl->id,
                   r == MB_TIMEOUT ? "timeout" : r == MB_TX_FAIL ? "TX failed" : "UART error");
        }

        line = (uint8_t)((line + 1u) % cfg->slave_count);
        if (line == 0u) HAL_IWDG_Refresh(&hiwdg);

        vTaskDelay(gap);
    }
}

void ModbusTask_Start(const DeviceConfig *cfg) {
    xTaskCreate(modbus_task, "modbus", MODBUS_TASK_STACK, (void *)cfg,
                MODBUS_TASK_PRIO, &s_task);
}
