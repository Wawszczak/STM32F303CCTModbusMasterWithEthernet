/*
 * ModbusTask.c — polls Modbus RTU slaves round-robin and pushes value changes
 *                to xModbusChangeQueue for publishing via MQTT.
 */
#include "ModbusTask.h"
#include "Modbus.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "stm32f3xx_hal.h"
#include <string.h>
#include <stdio.h>

#define MODBUS_TASK_STACK   512u    /* words */
#define MODBUS_TASK_PRIO    (tskIDLE_PRIORITY + 2u)
#define MODBUS_RX_TIMEOUT   500u    /* ms — slave response deadline */
#define MODBUS_TURNAROUND   2u      /* ms — DE pin release to RX start */
#define MODBUS_POLL_DELAY   10u     /* ms — between consecutive slave polls */

/* RS-485 transceiver DE (Driver Enable), PA12 — see main.c MX_GPIO_Init_2.
 * USART1 is set up with HAL_MultiProcessor_Init (no hardware auto-DE), so DE
 * must be toggled manually around each transmit. */
#define MODBUS_DE_GPIO_Port GPIOA
#define MODBUS_DE_Pin       GPIO_PIN_12

extern UART_HandleTypeDef huart1;
extern IWDG_HandleTypeDef hiwdg;

QueueHandle_t xModbusChangeQueue;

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

static void modbus_task(void *arg) {
    const DeviceConfig *cfg = (const DeviceConfig *)arg;

    static uint16_t prev[MODBUS_MAX_SLAVES][MODBUS_MAX_REGS];
    static uint8_t  initialized[MODBUS_MAX_SLAVES];  /* false until first good read */

    uint8_t tx_frame[64];
    uint8_t rx_frame[64];
    uint8_t slave_idx = 0;

    for (;;) {
        if (cfg->slave_count == 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        const ModbusSlaveConfig *sl = &cfg->slaves[slave_idx];

        Packet pkt;
        memset(&pkt, 0, sizeof(pkt));
        modbus_constructPacket(&pkt, sl->id, sl->function, sl->start_reg, sl->reg_count);

        uint8_t tx_len = modbus_constructRawFrame(tx_frame, &pkt, NULL);
        uint8_t rx_len = response_len(sl->function, sl->reg_count);

        /* Clear any stale overrun flag before RX */
        __HAL_UART_CLEAR_OREFLAG(&huart1);

        HAL_GPIO_WritePin(MODBUS_DE_GPIO_Port, MODBUS_DE_Pin, GPIO_PIN_SET);   /* drive: assert DE */
        HAL_StatusTypeDef tx_status = HAL_UART_Transmit(&huart1, tx_frame, tx_len, 100);
        HAL_GPIO_WritePin(MODBUS_DE_GPIO_Port, MODBUS_DE_Pin, GPIO_PIN_RESET); /* release: back to listen */

        if (tx_status == HAL_OK) {
            vTaskDelay(pdMS_TO_TICKS(MODBUS_TURNAROUND));

            uint16_t regs[MODBUS_MAX_REGS] = {0};
            if (HAL_UART_Receive(&huart1, rx_frame, rx_len, MODBUS_RX_TIMEOUT) == HAL_OK) {
                modbus_processReply(rx_frame, rx_len, &pkt, regs);

                if (pkt.successful_requests > 0u) {
                    /* Publish all on first read; then only changes */
                    for (uint8_t i = 0; i < sl->reg_count && i < MODBUS_MAX_REGS; i++) {
                        if (!initialized[slave_idx] || regs[i] != prev[slave_idx][i]) {
                            ModbusChangeEvent ev = {
                                .slave_id = sl->id,
                                .reg_addr = (uint16_t)(sl->start_reg + i),
                                .value    = regs[i]
                            };
                            xQueueSend(xModbusChangeQueue, &ev, 0);
                            prev[slave_idx][i] = regs[i];
                        }
                    }
                    initialized[slave_idx] = 1u;
                }
            } else {
                printf("[MB] Slave %u timeout\n", sl->id);
            }
        }

        slave_idx = (slave_idx + 1u) % cfg->slave_count;

        /* Refresh watchdog after completing a full round-robin cycle */
        if (slave_idx == 0u) {
            HAL_IWDG_Refresh(&hiwdg);
        }

        vTaskDelay(pdMS_TO_TICKS(MODBUS_POLL_DELAY));
    }
}

void ModbusTask_Start(const DeviceConfig *cfg) {
    xModbusChangeQueue = xQueueCreate(MODBUS_CHANGE_QUEUE_LEN, sizeof(ModbusChangeEvent));
    xTaskCreate(modbus_task, "modbus", MODBUS_TASK_STACK, (void *)cfg,
                MODBUS_TASK_PRIO, NULL);
}
