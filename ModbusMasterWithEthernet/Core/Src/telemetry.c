/*
 * telemetry.c — see telemetry.h
 */
#include "telemetry.h"
#include <stdio.h>
#include <string.h>

#ifndef TELEM_LOCK
#include "FreeRTOS.h"
#include "task.h"
/* Held only to copy/compare at most 32 values of one line or flip bits. */
#define TELEM_LOCK()    taskENTER_CRITICAL()
#define TELEM_UNLOCK()  taskEXIT_CRITICAL()
#endif

/* A line publishes "values": one register each, or two for the 32-bit types
 * (MbValueType); value i of a line starts at register i * width. FC1/FC2
 * lines publish one bit each, kept packed 16 to a slot (bit i of the line is
 * bit i % 16 of slot i / 16, as modbus_processReply() leaves them). */
typedef uint32_t ValMask;   /* one bit per value of a line */
_Static_assert(MODBUS_MAX_REGS <= 32 && MODBUS_MAX_BITS <= 32, "ValMask too small");

typedef struct {
    uint16_t values[MODBUS_MAX_REGS];     /* latest read: raw registers or packed bits */
    uint16_t published[MODBUS_MAX_REGS];  /* the same, as the MQTT client last accepted it */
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
    if (n > mb_max_count(sl->function)) n = mb_max_count(sl->function);
    return mb_is_bits(sl->function) ? n : (uint8_t)(n / mb_type_width(sl->value_type));
}

/* Register slots a line uses in TelemLine.values */
static uint8_t slot_count(const ModbusSlaveConfig *sl)
{
    uint8_t n = sl->reg_count;
    if (mb_is_bits(sl->function)) n = (uint8_t)((n + 15u) / 16u);
    return n > MODBUS_MAX_REGS ? MODBUS_MAX_REGS : n;
}

static ValMask all_values(uint8_t line)
{
    uint8_t n = value_count(line);
    return (n >= 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
}

/* Value `i` of a line from its raw registers, as an unsigned bit pattern. */
static uint32_t raw_value(const uint16_t *regs, uint8_t type, uint8_t i)
{
    if (mb_type_width(type) == 1u) return regs[i];
    if (mb_type_swapped(type)) return ((uint32_t)regs[2u * i + 1u] << 16) | regs[2u * i];
    return ((uint32_t)regs[2u * i] << 16) | regs[2u * i + 1u];
}

/* Value `i` of line `sl` held in `slots` (values[] or published[]) */
static uint32_t get_value(const ModbusSlaveConfig *sl, const uint16_t *slots, uint8_t i)
{
    if (mb_is_bits(sl->function)) return (slots[i / 16u] >> (i % 16u)) & 1u;
    return raw_value(slots, sl->value_type, i);
}

static void set_value(const ModbusSlaveConfig *sl, uint16_t *slots, uint8_t i, uint32_t v)
{
    if (mb_is_bits(sl->function)) {
        uint16_t bit = (uint16_t)(1u << (i % 16u));
        if (v) slots[i / 16u] |= bit; else slots[i / 16u] &= (uint16_t)~bit;
        return;
    }
    if (mb_type_width(sl->value_type) == 1u) { slots[i] = (uint16_t)v; return; }
    uint8_t hi = mb_type_swapped(sl->value_type) ? 1u : 0u;
    slots[2u * i + hi] = (uint16_t)(v >> 16);
    slots[2u * i + 1u - hi] = (uint16_t)v;
}

/* Coils / discrete inputs are 0/1: any change matters (the parser zeroes
 * their deadband too) */
static uint16_t deadband_of(const ModbusSlaveConfig *sl)
{
    return mb_is_bits(sl->function) ? 0u : sl->deadband;
}

/* Worth publishing? Distance is taken modulo 2^16 (2^32 for 32-bit values), so
 * -1 -> 1 is 2 for a signed value, and a counter wrapping to 0 moved by 1. */
static bool moved(uint32_t cur, uint32_t pub, uint16_t deadband, uint8_t type)
{
    if (deadband == 0u) return cur != pub;
    if (mb_type_is_float(type)) {
        MbFloatBits c = { .u = cur }, p = { .u = pub };
        /* to or from NaN: always; inf - inf = NaN: unchanged */
        if (c.f != c.f || p.f != p.f) return cur != pub;
        float d = c.f - p.f;
        if (d < 0.0f) d = -d;
        return d >= mb_float_from_bf16(deadband);
    }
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
    TelemLine *l = &s_lines[line];
    const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
    if (n > slot_count(sl)) n = slot_count(sl);
    uint8_t type = sl->value_type;
    uint8_t nv = value_count(line);
    TELEM_LOCK();
    for (uint8_t i = 0; i < n; i++) l->values[i] = values[i];
    for (uint8_t i = 0; i < nv; i++)
        if (!l->valid || moved(get_value(sl, l->values, i), get_value(sl, l->published, i),
                               deadband_of(sl), type))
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

/* A float as a plain decimal without printf("%f") (newlib-nano float printf
 * costs 8-12 KB of flash): up to 3 decimals without trailing zeros ("21.5",
 * "-0.125", "400"); |x| >= 1e9 or below 0.001 as "1.235e12" / "-4.5e-5";
 * "nan", "inf", "-inf". Fits TELEM_PAYLOAD_MAX ("-999999999.999"). */
int telem_format_float(char *out, size_t size, float v)
{
    if (v != v) return snprintf(out, size, "nan");
    const char *sign = (v < 0.0f) ? "-" : "";
    float x = (v < 0.0f) ? -v : v;
    if (x > 3.4028235e38f) return snprintf(out, size, "%sinf", sign);
    if (x == 0.0f) return snprintf(out, size, "0");

    if (x >= 1e9f || x < 1e-3f) {           /* d.ddd e N */
        int e = 0;
        while (x >= 10.0f) { x /= 10.0f; e++; }
        while (x < 1.0f)   { x *= 10.0f; e--; }
        uint32_t m = (uint32_t)(x * 1000.0f + 0.5f);   /* 1000..10000 */
        if (m >= 10000u) { m /= 10u; e++; }
        uint32_t f = m % 1000u;
        int n = snprintf(out, size, "%s%lu", sign, (unsigned long)(m / 1000u));
        if (f != 0u) {
            uint8_t digits = 3u;
            while (f % 10u == 0u) { f /= 10u; digits--; }
            n += snprintf(out + n, size - (size_t)n, ".%0*lu", (int)digits, (unsigned long)f);
        }
        return n + snprintf(out + n, size - (size_t)n, "e%d", e);
    }

    uint32_t ip = (uint32_t)x;              /* x < 1e9 fits */
    uint32_t f = (uint32_t)((x - (float)ip) * 1000.0f + 0.5f);
    if (f >= 1000u) { ip++; f -= 1000u; }
    if (ip == 0u && f == 0u) sign = "";     /* never "-0" */
    int n = snprintf(out, size, "%s%lu", sign, (unsigned long)ip);
    if (f != 0u) {
        uint8_t digits = 3u;
        while (f % 10u == 0u) { f /= 10u; digits--; }
        n += snprintf(out + n, size - (size_t)n, ".%0*lu", (int)digits, (unsigned long)f);
    }
    return n;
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
        case MB_TYPE_FLOAT32: case MB_TYPE_FLOAT32_SWAP: {
            MbFloatBits b = { .u = value };
            return telem_format_float(payload, TELEM_PAYLOAD_MAX, b.f);
        }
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
        uint8_t nv    = value_count(line);
        uint8_t last  = (k == count) ? s_next_reg : nv;  /* wrap back to the start */
        if (last > nv) last = nv;
        const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
        uint8_t type = sl->value_type;
        for (uint8_t reg = first; reg < last; reg++) {   /* reg: value index */
            ValMask bit = (ValMask)1u << reg;
            uint32_t value = 0;
            TELEM_LOCK();
            bool dirty = (s_lines[line].dirty & bit) != 0;
            if (dirty) value = get_value(sl, s_lines[line].values, reg);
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
            set_value(sl, s_lines[line].published, reg, value);
            /* a newer value that moved far enough meanwhile: send again */
            if (!moved(get_value(sl, s_lines[line].values, reg), value, deadband_of(sl), type))
                s_lines[line].dirty &= ~bit;
            TELEM_UNLOCK();
        }
    }
    s_next_line = s_next_reg = 0;
    return sent;
}
