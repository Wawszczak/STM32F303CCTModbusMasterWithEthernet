/*
 * ModbusTask.h — FreeRTOS task that polls Modbus slaves and queues value changes
 */
#pragma once
#include "device_config.h"
#include "FreeRTOS.h"
#include "queue.h"
#include <stdint.h>

#define MODBUS_CHANGE_QUEUE_LEN  32

typedef struct {
    uint8_t  slave_id;
    uint16_t reg_addr;   /* absolute register address (start_reg + index) */
    uint16_t value;
} ModbusChangeEvent;

/* Queue handle — populated by ModbusTask_Start, consumed by NetTask */
extern QueueHandle_t xModbusChangeQueue;

/*
 * Create and start the Modbus polling task.
 * cfg must remain valid for the lifetime of the task (static in nettask.c).
 */
void ModbusTask_Start(const DeviceConfig *cfg);
