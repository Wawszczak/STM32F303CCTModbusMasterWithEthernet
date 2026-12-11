/*
 * telemetry.c — see telemetry.h
 */
#include "telemetry.h"
#include "ccmram.h"
#include <stdio.h>
#include <string.h>

#ifndef TELEM_LOCK
#include "FreeRTOS.h"
#include "task.h"
/* Held only to copy/compare at most MODBUS_MAX_REGS values or flip bits. */
#define TELEM_LOCK()    taskENTER_CRITICAL()
#define TELEM_UNLOCK()  taskEXIT_CRITICAL()
#endif

typedef uint32_t RegMask;   /* one bit per register of a line */
_Static_assert(MODBUS_MAX_REGS <= 32, "RegMask too small");

typedef struct {
    uint16_t values[MODBUS_MAX_REGS];     /* latest read */
    uint16_t published[MODBUS_MAX_REGS];  /* last value the MQTT client accepted */
    RegMask  dirty;      /* not yet accepted by the MQTT client */
    bool     valid;      /* at least one good read */
} TelemLine;

static const DeviceConfig *s_cfg;
static TelemLine s_lines[MODBUS_MAX_SLAVES] CCM_BSS;
/* Round-robin position, so one refused value cannot starve the rest. */
static uint8_t   s_next_line, s_next_reg;

static RegMask all_regs(uint8_t line)
{
    uint8_t n = s_cfg->slaves[line].reg_count;
    if (n > MODBUS_MAX_REGS) n = MODBUS_MAX_REGS;
    return (n >= 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
}

/* Worth publishing? Distance is taken modulo 65536, so -1 -> 1 (0xFFFF -> 0x0001)
 * is 2 for a signed register, and a counter wrapping 65535 -> 0 is 1. */
static bool moved(uint16_t cur, uint16_t pub, uint16_t deadband)
{
    if (deadband == 0u) return cur != pub;
    uint16_t d = (uint16_t)(cur - pub);
    if (d > 0x8000u) d = (uint16_t)(0u - d);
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
    uint16_t db = s_cfg->slaves[line].deadband;
    TELEM_LOCK();
    for (uint8_t i = 0; i < n; i++) {
        l->values[i] = values[i];
        if (!l->valid || moved(values[i], l->published[i], db))
            l->dirty |= (RegMask)1u << i;
    }
    l->valid = true;
    TELEM_UNLOCK();
}

void telem_mark_all_dirty(void)
{
    if (s_cfg == NULL) return;
    TELEM_LOCK();
    for (uint8_t i = 0; i < s_cfg->slave_count; i++)
        if (s_lines[i].valid) s_lines[i].dirty = all_regs(i);
    TELEM_UNLOCK();
}

void telem_publish_failed(uint8_t line, uint8_t reg)
{
    telem_mark_dirty(line, reg);
}

void telem_mark_dirty(uint8_t line, uint8_t reg)
{
    if (s_cfg == NULL || line >= s_cfg->slave_count || reg >= s_cfg->slaves[line].reg_count) return;
    TELEM_LOCK();
    if (s_lines[line].valid) s_lines[line].dirty |= (RegMask)1u << reg;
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

int telem_format(uint8_t line, uint8_t reg, uint16_t value, char *topic, char *payload)
{
    const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
    snprintf(topic, TELEM_TOPIC_MAX, "%s/%u/%s/%u", s_cfg->mqtt_topic_prefix,
             (unsigned)sl->id, table_name(sl->function), (unsigned)(sl->start_reg + reg));
    return snprintf(payload, TELEM_PAYLOAD_MAX, "%u", (unsigned)value);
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
        for (uint8_t reg = first; reg < last; reg++) {
            RegMask bit = (RegMask)1u << reg;
            TELEM_LOCK();
            bool dirty = (s_lines[line].dirty & bit) != 0;
            uint16_t value = s_lines[line].values[reg];
            TELEM_UNLOCK();
            if (!dirty) continue;

            int len = telem_format(line, reg, value, topic, payload);
            if (fn(line, reg, topic, payload, (uint16_t)len, arg) != 0) {
                s_next_line = line;        /* retry from here next time */
                s_next_reg = reg;
                return sent;
            }
            sent++;

            TELEM_LOCK();
            s_lines[line].published[reg] = value;
            /* a newer value that moved far enough meanwhile: send again */
            if (!moved(s_lines[line].values[reg], value, s_cfg->slaves[line].deadband))
                s_lines[line].dirty &= ~bit;
            TELEM_UNLOCK();
        }
    }
    s_next_line = s_next_reg = 0;
    return sent;
}
