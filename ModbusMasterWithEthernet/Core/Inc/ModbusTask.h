/*
 * ModbusTask.h — FreeRTOS task that polls the configured Modbus RTU slave
 *                lines round-robin and stores the values in telemetry.c
 */
#pragma once
#include "device_config.h"
#include "mb_write.h"
#include <stdbool.h>

/*
 * Create and start the Modbus polling task.
 * cfg must remain valid for the lifetime of the task (static in nettask.c).
 * telem_init(cfg) must have been called first.
 */
void ModbusTask_Start(const DeviceConfig *cfg);

/* Queue a write for the bus (any task, not from an ISR). False if the task is
 * not running or the queue is full; it never blocks. */
bool ModbusTask_SubmitWrite(const MbWrite *w);
