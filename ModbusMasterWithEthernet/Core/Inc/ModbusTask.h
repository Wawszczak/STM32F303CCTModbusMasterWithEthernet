/*
 * ModbusTask.h — FreeRTOS task that polls the configured Modbus RTU slave
 *                lines round-robin and stores the values in telemetry.c
 */
#pragma once
#include "device_config.h"

/*
 * Create and start the Modbus polling task.
 * cfg must remain valid for the lifetime of the task (static in nettask.c).
 * telem_init(cfg) must have been called first.
 */
void ModbusTask_Start(const DeviceConfig *cfg);
