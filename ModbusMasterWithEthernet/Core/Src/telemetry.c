/*
 * telemetry.c — see telemetry.h
 */
#include "telemetry.h"
#include <stdio.h>
#include <string.h>

#ifndef TELEM_LOCK
#include "FreeRTOS.h"
#include "task.h"
/* Held only to copy/compare at most MODBUS_MAX_REGS values or flip bits. */
#define TELEM_LOCK()    taskENTER_CRITICAL()
#define TELEM_UNLOCK()  taskEXIT_CRITICAL()
#endif

/* A line publishes "values": one register each, or two for the 32-bit types
 * (MbValueType). Value i of a line starts at register i * width. */
typedef uint32_t ValMask;   /* one bit per value of a line */
_Static_assert(MODBUS_MAX_REGS <= 32, "ValMask too small");

typedef struct {
    uint16_t values[MODBUS_MAX_REGS];     /* latest read, raw registers */
    uint16_t published[MODBUS_MAX_REGS];  /* registers the MQTT client last accepted */
    ValMask  dirty;      /* values not yet accepted by the MQTT client */
    bool     valid;      /* at least one good read */
} TelemLine;

static const DeviceConfig *s_cfg;
/* RAM, not CCM: ~40 B x MODBUS_MAX_SLAVES does not fit next to the stacks there */
static TelemLine s_lines[MODBUS_MAX_SLAVES];
/* Round-robin position, so one refused value cannot starve the rest. */
static uint8_t   s_next_line, s_next_reg;

static uint8_t value_count(uint8_t line)
{
    const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
    uint8_t n = sl->reg_count;
    if (n > MODBUS_MAX_REGS) n = MODBUS_MAX_REGS;
    return (uint8_t)(n / mb_type_width(sl->value_type));
}

static ValMask all_values(uint8_t line)
{
    uint8_t n = value_count(line);
    return (n >= 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
}

/* Value `i` of a line from its raw registers, as an unsigned bit pattern. */
static uint32_t raw_value(const uint16_t *regs, uint8_t type, uint8_t i)
{
    switch (type) {
        case MB_TYPE_UINT32: case MB_TYPE_INT32:
            return ((uint32_t)regs[2u * i] << 16) | regs[2u * i + 1u];
        case MB_TYPE_UINT32_SWAP: case MB_TYPE_INT32_SWAP:
            return ((uint32_t)regs[2u * i + 1u] << 16) | regs[2u * i];
        default:
            return regs[i];
    }
}

/* Worth publishing? Distance is taken modulo 2^16 (2^32 for 32-bit values), so
 * -1 -> 1 is 2 for a signed value, and a counter wrapping to 0 moved by 1. */
static bool moved(uint32_t cur, uint32_t pub, uint16_t deadband, uint8_t type)
{
    if (deadband == 0u) return cur != pub;
    uint32_t d;
    if (mb_type_width(type) == 1u) {
        d = (uint16_t)(cur - pub);
        if (d > 0x8000u) d = 0x10000u - d;
    } else {
        d = cur - pub;
        if (d > 0x80000000u) d = 0u - d;
    }
    return d >= deadband;
}

void telem_init(const DeviceConfig *cfg)
{
    s_cfg = cfg;
    memset(s_lines, 0, sizeof s_lines);
    s_next_line = s_next_reg = 0;
}

void telem_update(uint8_t line, const uint16_t *values, uint8_t n)
{
    if (s_cfg == NULL || line >= s_cfg->slave_count) return;
    if (n > MODBUS_MAX_REGS) n = MODBUS_MAX_REGS;
    TelemLine *l = &s_lines[line];
    const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
    uint8_t type = sl->value_type;
    uint8_t nv = value_count(line);
    TELEM_LOCK();
    for (uint8_t i = 0; i < n; i++) l->values[i] = values[i];
    for (uint8_t i = 0; i < nv; i++)
        if (!l->valid || moved(raw_value(l->values, type, i), raw_value(l->published, type, i),
                               sl->deadband, type))
            l->dirty |= (ValMask)1u << i;
    l->valid = true;
    TELEM_UNLOCK();
}

void telem_mark_all_dirty(void)
{
    if (s_cfg == NULL) return;
    TELEM_LOCK();
    for (uint8_t i = 0; i < s_cfg->slave_count; i++)
        if (s_lines[i].valid) s_lines[i].dirty = all_values(i);
    TELEM_UNLOCK();
}

void telem_publish_failed(uint8_t line, uint8_t reg)
{
    telem_mark_dirty(line, reg);
}

void telem_mark_dirty(uint8_t line, uint8_t reg)
{
    if (s_cfg == NULL || line >= s_cfg->slave_count || reg >= value_count(line)) return;
    TELEM_LOCK();
    if (s_lines[line].valid) s_lines[line].dirty |= (ValMask)1u << reg;
    TELEM_UNLOCK();
}

bool telem_has_pending(void)
{
    bool any = false;
    TELEM_LOCK();
    for (uint8_t i = 0; i < MODBUS_MAX_SLAVES && !any; i++) any = s_lines[i].dirty != 0;
    TELEM_UNLOCK();
    return any;
}

void telem_status_topic(char *topic)
{
    snprintf(topic, TELEM_TOPIC_MAX, "%s/status", s_cfg->mqtt_topic_prefix);
}

static const char *table_name(uint8_t function)
{
    switch (function) {
        case 1:  return "coil";
        case 2:  return "discrete";
        case 3:  return "holding";
        case 4:  return "input";
        default: return "unknown";
    }
}

int telem_format(uint8_t line, uint8_t reg, uint32_t value, char *topic, char *payload)
{
    const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
    uint8_t type = sl->value_type;
    snprintf(topic, TELEM_TOPIC_MAX, "%s/%u/%s/%u", s_cfg->mqtt_topic_prefix,
             (unsigned)sl->id, table_name(sl->function),
             (unsigned)(sl->start_reg + reg * mb_type_width(type)));
    switch (type) {
        case MB_TYPE_INT16:
            return snprintf(payload, TELEM_PAYLOAD_MAX, "%d", (int)(int16_t)(uint16_t)value);
        case MB_TYPE_INT32: case MB_TYPE_INT32_SWAP:
            return snprintf(payload, TELEM_PAYLOAD_MAX, "%ld", (long)(int32_t)value);
        default:
            return snprintf(payload, TELEM_PAYLOAD_MAX, "%lu", (unsigned long)value);
    }
}

int telem_publish_pending(telem_publish_fn fn, void *arg)
{
    /* Static: runs only in the tcpip thread; keeps the buffers off its stack. */
    static char topic[TELEM_TOPIC_MAX];
    static char payload[TELEM_PAYLOAD_MAX];
    if (s_cfg == NULL || s_cfg->slave_count == 0) return 0;

    int sent = 0;
    uint8_t count = s_cfg->slave_count;
    if (s_next_line >= count) s_next_line = s_next_reg = 0;

    /* One pass over every (line, reg), starting where the last call stopped. */
    for (uint16_t k = 0; k <= count; k++) {
        uint8_t line = (uint8_t)((s_next_line + k) % count);
        uint8_t first = (k == 0) ? s_next_reg : 0u;
        uint8_t last  = (k == count) ? s_next_reg : MODBUS_MAX_REGS;  /* wrap back to the start */
        const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
        uint8_t type = sl->value_type, w = mb_type_width(type);
        for (uint8_t reg = first; reg < last; reg++) {   /* reg: value index */
            ValMask bit = (ValMask)1u << reg;
            uint16_t regs[2] = {0, 0};
            TELEM_LOCK();
            bool dirty = (s_lines[line].dirty & bit) != 0;
            if (dirty) memcpy(regs, &s_lines[line].values[reg * w], w * sizeof regs[0]);
            TELEM_UNLOCK();
            if (!dirty) continue;
            /* regs[] holds just this value: index 0 */
            uint32_t value = raw_value(regs, type, 0);

            int len = telem_format(line, reg, value, topic, payload);
            if (fn(line, reg, topic, payload, (uint16_t)len, arg) != 0) {
                s_next_line = line;        /* retry from here next time */
                s_next_reg = reg;
                return sent;
            }
            sent++;

            TELEM_LOCK();
            memcpy(&s_lines[line].published[reg * w], regs, w * sizeof regs[0]);
            /* a newer value that moved far enough meanwhile: send again */
            if (!moved(raw_value(s_lines[line].values, type, reg), value, sl->deadband, type))
                s_lines[line].dirty &= ~bit;
            TELEM_UNLOCK();
        }
    }
    s_next_line = s_next_reg = 0;
    return sent;
}
