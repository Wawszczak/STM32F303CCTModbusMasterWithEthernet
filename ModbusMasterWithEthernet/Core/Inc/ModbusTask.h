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

/* Called from the Modbus task with every bus report (every stats_interval_s,
 * the same numbers as the "[MB] Stats" log line). Set before ModbusTask_Start. */
typedef void (*mb_stats_fn)(const DiagStats *s);
void ModbusTask_OnStats(mb_stats_fn fn);

/* Stop using the bus, e.g. while a firmware update writes flash: every page
 * erase stalls the CPU for up to 40 ms, the UART receiver overruns and polls
 * fail. Waits until the transaction in progress has ended (at most
 * timeout_ms); true when the task is idle or not running. Queued writes and
 * diagnostic reads wait until ModbusTask_Resume(), which also restarts the
 * poll schedule (a pause is not counted as missed slots). Any task. */
bool ModbusTask_Pause(uint32_t timeout_ms);
void ModbusTask_Resume(void);
