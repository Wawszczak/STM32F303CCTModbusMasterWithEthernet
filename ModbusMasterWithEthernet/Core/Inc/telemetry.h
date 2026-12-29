/*
 * telemetry.h — latest Modbus values, published to MQTT one topic per
 *               register with a plain number as payload, with retry until
 *               the MQTT client takes it.
 *
 * Format (openHAB: Generic MQTT Thing, Number/Switch channel, no transformation):
 *   Topic:   <prefix>/<slave>/<table>/<register>
 *            table = coil (FC1) | discrete (FC2) | holding (FC3) | input (FC4),
 *            the same names as the openHAB Modbus binding
 *   Payload: decimal value, e.g. "1234" (coil/discrete: "0" or "1"); signed
 *            for int16/int32 lines, e.g. "-5"; float32 lines: up to 3 decimals,
 *            e.g. "21.5", "1.235e12" from 1e9 up or below 0.001, "nan", "inf"
 *   32-bit lines (slave= type int32, uint32, *_swap): one topic per register
 *            pair, named after its first register.
 *   Availability: <prefix>/status = "online" / "offline" (retained, LWT)
 *
 * Only values that changed since the last publish are sent (by at least the
 * line's deadband, if set); after every (re)connect the full state is sent
 * again, including values that moved by less than the deadband.
 *
 * Replaces the per-register change queue: that queue (32 entries) overflowed
 * on the first read of up to 128 values and lost them for good.
 *
 * Writer: ModbusTask (telem_update). Reader: tcpip thread
 * (telem_publish_pending). Shared state is guarded by TELEM_LOCK.
 */
#pragma once
#include "device_config.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define TELEM_TOPIC_MAX    128u
#define TELEM_PAYLOAD_MAX  16u   /* "-999999999.999" (float32) + NUL */

/* `reg` below is the index of a value within its line: the register index for
 * 16-bit lines, register pair index for 32-bit lines. */

/* Publish one value. Return 0 if the MQTT client accepted it (queued),
 * non-zero if it refused (out of request slots / buffer). `line`/`reg` come
 * back to telem_publish_failed() if the broker never confirms it. */
typedef int (*telem_publish_fn)(uint8_t line, uint8_t reg, const char *topic,
                                const char *payload, uint16_t len, void *arg);

void     telem_init(const DeviceConfig *cfg);
/* After a good read of config line `line`: store values, mark the ones that
 * changed (all of them on the first read) for publishing. `values`/`n`: the
 * registers as read, or for FC1/FC2 lines the bits packed 16 per entry (as
 * modbus_processReply() returns them, n = (reg_count + 15) / 16). */
void     telem_update(uint8_t line, const uint16_t *values, uint8_t n);
/* The same, but the values in `hold` (bit 0 = first value of the line, 16-bit
 * lines and coils only) are not taken: they are about to be written back
 * (restore.h). What was known before stays; a value never published yet, or
 * written just now, is published by the next read that is not held. */
void     telem_update_hold(uint8_t line, const uint16_t *values, uint8_t n, uint32_t hold);
/* (Re)connect to the broker: send the full state again. */
void     telem_mark_all_dirty(void);
/* Publish `line`/`reg` again even if unchanged (after a write, to show the
 * real state). No effect before the line's first good read. */
void     telem_mark_dirty(uint8_t line, uint8_t reg);
/* `line`/`reg` was written: publish it after the next good read of the line,
 * changed or not (the read-back confirms the write). */
void     telem_confirm_after_read(uint8_t line, uint8_t reg);
/* The broker did not confirm the message for `line`/`reg` (PUBACK timeout). */
void     telem_publish_failed(uint8_t line, uint8_t reg);
bool     telem_has_pending(void);
/* Publish pending values round-robin until done or `fn` refuses one.
 * Returns the number of messages accepted. */
int      telem_publish_pending(telem_publish_fn fn, void *arg);
/* "<prefix>/status" (exposed for nettask.c and tests). */
void     telem_status_topic(char *topic);
/* float32 payload (telemetry.h header comment); returns its length */
int      telem_format_float(char *out, size_t size, float v);
/* Topic and payload for one value (exposed for tests). Returns payload length. */
int      telem_format(uint8_t line, uint8_t reg, uint32_t value,
                      char *topic, char *payload);
