/*
 * ModbusTask.h — FreeRTOS task that polls the configured Modbus RTU slave
 *                lines round-robin and stores the values in telemetry.c
 */
#pragma once
#include "device_config.h"
#include "mb_write.h"
#include "diag.h"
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

/* A diagnostic read finished (called from the Modbus task). result and
 * detail as for diag_format_read(); values[0..n-1] hold the registers (one
 * 0/1 per coil for FC1/FC2) when result is "ok". */
typedef void (*mb_read_done_fn)(const DiagRead *r, const char *result, uint16_t detail,
                                const uint16_t *values, uint8_t n, uint32_t ms);

/* Queue a diagnostic read or write (function 5/6); `done` gets the result. One at a time: false if
 * the previous one has not started yet, or the task is not running. */
bool ModbusTask_SubmitRead(const DiagRead *r, mb_read_done_fn done);
