/*
 * mb_write.h — MQTT command -> Modbus write request (pure logic, host-tested).
 *
 * openHAB sends a command to
 *     <prefix>/<slave>/<table>/<register>/set      payload: the value
 * i.e. the value topic with "/set" appended. Accepted:
 *   table "coil"    -> FC5 (force single coil):      0/1, ON/OFF, true/false, OPEN/CLOSED
 *   table "holding" -> FC6 (preset single register): 0..65535, or -32768..-1 as int16;
 *                      ON/OFF/true/false = 1/0; "12.0" is taken as 12
 * Only registers that a configured slave= line reads (FC1 for coils, FC3 for
 * holding) can be written: a typo in openHAB cannot reach a register nobody
 * configured, and the write is confirmed by reading that line right after.
 * "discrete" and "input" are read-only in Modbus; so are registers read only
 * by lines with a 32-bit type.
 */
#pragma once
#include "device_config.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t  line;       /* config line that reads this register (to re-read it) */
    uint8_t  reg;        /* index of the register within that line */
    uint8_t  id;         /* slave address */
    uint8_t  function;   /* 5 (coil) or 6 (holding register) */
    uint16_t address;    /* register / coil address */
    uint16_t value;      /* FC5: 0x0000 or 0xFF00; FC6: the register value */
} MbWrite;

typedef enum {
    MBW_OK = 0,
    MBW_NOT_SET,          /* not a ".../set" command topic */
    MBW_BAD_TOPIC,        /* wrong prefix or malformed slave/table/register */
    MBW_READ_ONLY,        /* discrete / input */
    MBW_NOT_CONFIGURED,   /* no slave= line reads this register */
    MBW_BAD_VALUE,        /* payload not a valid value for the table */
    MBW_WIDE,             /* only read as part of a 32-bit value: not writable */
} MbwResult;

/* Fill everything but `value` from the topic. */
MbwResult mbw_parse_topic(const DeviceConfig *cfg, const char *topic, MbWrite *w);
/* Payload (not NUL-terminated) -> w->value for w->function. */
MbwResult mbw_parse_value(const char *payload, uint16_t len, MbWrite *w);
const char *mbw_result_str(MbwResult r);
