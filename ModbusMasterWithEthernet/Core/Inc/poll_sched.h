/*
 * poll_sched.h — per-line Modbus poll schedule (earliest deadline first).
 *
 * Every slave line has its own period. The bus is a single shared resource,
 * so the task asks which line is due, polls it, and reports it done:
 *
 *     int line = sched_pick(&s, now, &wait);
 *     if (line < 0) sleep(wait); else { poll(line); sched_done(&s, line, now_after); }
 *
 * Lines keep a fixed cadence (next = previous deadline + period), so a slow
 * reply does not make the rate drift. When the bus cannot keep up, the most
 * overdue line goes first and missed periods are skipped, not queued: a line
 * is never polled twice in a row to "catch up", the skips are counted, and
 * the lines share the bus round-robin.
 *
 * Times are ticks in a free-running uint32 counter; wrap-around is handled.
 * No RTOS dependency, so it is unit-tested on the host.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "device_config.h"

typedef struct {
    uint32_t period[MODBUS_MAX_SLAVES];
    uint32_t due[MODBUS_MAX_SLAVES];
    uint8_t  count;
    uint32_t skipped;          /* slots missed because the bus was busy (overload) */
    uint32_t polls[MODBUS_MAX_SLAVES];   /* completed polls per line */
    uint8_t  timeouts[MODBUS_MAX_SLAVES]; /* consecutive unanswered polls per line */
    uint32_t woken[(MODBUS_MAX_SLAVES + 31u) / 32u]; /* silent lines sched_wake() made due */
} PollSched;

/* Lines that share a period are spread evenly over it (but over at most
 * SCHED_SPREAD_MAX ticks); the first of each group is due at `now`. */
#define SCHED_SPREAD_MAX  10000u   /* ticks: 10 s at the 1 kHz FreeRTOS tick */

/* Periods in ticks (0 is treated as 1). */
void sched_init(PollSched *s, const uint32_t *period, uint8_t count, uint32_t now);

/* Most overdue line that is due at `now`, or -1 and *wait = ticks until the
 * next deadline. */
int sched_pick(const PollSched *s, uint32_t now, uint32_t *wait);

/* Make `line` due at `now` (e.g. read back right after a write). Its cadence
 * continues from this poll; not counted as a skipped slot. */
void sched_poke(PollSched *s, uint8_t line, uint32_t now);

/* `line` has been polled; `now` is the time the poll finished. */
void sched_done(PollSched *s, uint8_t line, uint32_t now);

/* A slave that does not answer costs the whole reply timeout on every poll:
 * a dead relay module read every 2 s on 8 lines took ~20 % of the bus and
 * delayed the 100 ms input lines. After SCHED_SILENT_AFTER polls of a line in
 * a row without any reply, that line is polled at most every
 * SCHED_SILENT_RETRY ticks; the first reply restores its own period.
 * Call before sched_done: answered = some reply came (an exception or a
 * corrupt frame still means the slave is there). Returns true when this poll
 * made the line silent (to log it once). */
#define SCHED_SILENT_AFTER  3u
#define SCHED_SILENT_RETRY  10000u   /* ticks: 10 s */
bool sched_result(PollSched *s, uint8_t line, bool answered);
bool sched_silent(const PollSched *s, uint8_t line);

/* Slave `id` answered something: read its silent lines at `now` instead of up
 * to SCHED_SILENT_RETRY later. Once per silence, so a line that never answers
 * on a slave that does keeps its slow rate. */
void sched_wake(PollSched *s, const DeviceConfig *cfg, uint8_t id, uint32_t now);
