/*
 * telemetry.c — see telemetry.h
 */
#include "telemetry.h"
#include <stdio.h>
#include <string.h>

#ifndef TELEM_LOCK
#include "FreeRTOS.h"
#include "task.h"
/* Held only to copy/compare one value or flip bits. */
#define TELEM_LOCK()    taskENTER_CRITICAL()
#define TELEM_UNLOCK()  taskEXIT_CRITICAL()
#endif

/* The values of all lines live in one pool of MODBUS_POOL_SLOTS slots, one
 * per register (FC3/FC4) or per coil / input (FC1/FC2, 0 or 1). Line `i`
 * owns slots s_base[i] .. s_base[i + 1] - 1, in config order; the parser
 * refuses a config that needs more slots than the pool has.
 *
 * A line publishes "values": one slot each, or two for the 32-bit types
 * (MbValueType); value i of a line starts at slot base + i * width. The
 * "to publish" and "confirm after a write" flags of value i are the bits of
 * that first slot in s_dirty / s_confirm. */
#define POOL_WORDS ((MODBUS_POOL_SLOTS + 31u) / 32u)

static uint16_t s_val[MODBUS_POOL_SLOTS];     /* latest read */
static uint16_t s_pub[MODBUS_POOL_SLOTS];     /* the same, as the MQTT client last accepted it */
static uint32_t s_dirty[POOL_WORDS];          /* values not yet accepted by the MQTT client */
static uint32_t s_confirm[POOL_WORDS];        /* written: publish after the next good read */
static uint32_t s_valid[(MODBUS_MAX_SLAVES + 31u) / 32u];   /* line had a good read */
static uint16_t s_base[MODBUS_MAX_SLAVES + 1u];

static const DeviceConfig *s_cfg;
/* Round-robin position, so one refused value cannot starve the rest. */
static uint8_t   s_next_line, s_next_reg;

static inline bool bit_get(const uint32_t *m, uint16_t i) { return (m[i / 32u] >> (i % 32u)) & 1u; }
static inline void bit_set(uint32_t *m, uint16_t i)       { m[i / 32u] |= (uint32_t)1u << (i % 32u); }
static inline void bit_clr(uint32_t *m, uint16_t i)       { m[i / 32u] &= ~((uint32_t)1u << (i % 32u)); }

/* Registers per value: 2 for the 32-bit types, else 1 (one coil per slot) */
static uint8_t width_of(const ModbusSlaveConfig *sl)
{
    return mb_is_bits(sl->function) ? 1u : mb_type_width(sl->value_type);
}

/* Values of a line; 0 for a line that got no room in the pool */
static uint8_t value_count(uint8_t line)
{
    const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
    uint16_t n = (uint16_t)(s_base[line + 1u] - s_base[line]);
    if (n != mb_line_slots(sl->function, sl->reg_count)) return 0;
    return (uint8_t)(n / width_of(sl));
}

/* First slot of value `i` of a line */
static uint16_t slot_of(uint8_t line, uint8_t i)
{
    return (uint16_t)(s_base[line] + (uint16_t)i * width_of(&s_cfg->slaves[line]));
}

/* Value starting at slot `s` of `arr` (s_val or s_pub), as an unsigned bit pattern */
static uint32_t get_value(const ModbusSlaveConfig *sl, const uint16_t *arr, uint16_t s)
{
    if (width_of(sl) == 1u) return arr[s];
    if (mb_type_swapped(sl->value_type)) return ((uint32_t)arr[s + 1u] << 16) | arr[s];
    return ((uint32_t)arr[s] << 16) | arr[s + 1u];
}

static void set_value(const ModbusSlaveConfig *sl, uint16_t *arr, uint16_t s, uint32_t v)
{
    if (width_of(sl) == 1u) { arr[s] = (uint16_t)v; return; }
    uint16_t hi = mb_type_swapped(sl->value_type) ? 1u : 0u;
    arr[s + hi] = (uint16_t)(v >> 16);
    arr[s + 1u - hi] = (uint16_t)v;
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
    memset(s_val, 0, sizeof s_val);
    memset(s_pub, 0, sizeof s_pub);
    memset(s_dirty, 0, sizeof s_dirty);
    memset(s_confirm, 0, sizeof s_confirm);
    memset(s_valid, 0, sizeof s_valid);
    /* the parser keeps the total within the pool; a line that would not fit
     * anyway gets no slots and publishes nothing */
    uint16_t used = 0;
    uint8_t count = cfg->slave_count > MODBUS_MAX_SLAVES ? MODBUS_MAX_SLAVES : cfg->slave_count;
    for (uint8_t i = 0; i < MODBUS_MAX_SLAVES; i++) {
        s_base[i] = used;
        if (i >= count) continue;
        uint16_t n = mb_line_slots(cfg->slaves[i].function, cfg->slaves[i].reg_count);
        if ((uint32_t)used + n <= MODBUS_POOL_SLOTS) used = (uint16_t)(used + n);
    }
    s_base[MODBUS_MAX_SLAVES] = used;
    s_next_line = s_next_reg = 0;
}

void telem_update(uint8_t line, const uint16_t *values, uint8_t n)
{
    telem_update_hold(line, values, n, 0u);
}

void telem_update_hold(uint8_t line, const uint16_t *values, uint8_t n, uint32_t hold)
{
    if (s_cfg == NULL || line >= s_cfg->slave_count) return;
    uint8_t nv = value_count(line);
    if (nv == 0u) return;
    const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
    bool bits = mb_is_bits(sl->function);
    uint8_t w = width_of(sl);
    bool valid = bit_get(s_valid, line);
    /* `values` holds whole values only: a short reply leaves the rest as they were */
    uint8_t have = bits ? (uint8_t)(n * 16u < nv ? n * 16u : nv) : (uint8_t)(n / w < nv ? n / w : nv);
    for (uint8_t i = 0; i < have; i++) {
        uint16_t s = slot_of(line, i);
        if (i < 32u && ((hold >> i) & 1u)) {
            if (!valid) {
                TELEM_LOCK();
                bit_set(s_confirm, s);
                TELEM_UNLOCK();
            }
            continue;
        }
        /* one value at a time: short locks, and a 32-bit value is never torn */
        TELEM_LOCK();
        if (bits) {
            s_val[s] = (uint16_t)((values[i / 16u] >> (i % 16u)) & 1u);
        } else {
            for (uint8_t k = 0; k < w; k++) s_val[s + k] = values[(uint16_t)i * w + k];
        }
        if (!valid || bit_get(s_confirm, s) ||
            moved(get_value(sl, s_val, s), get_value(sl, s_pub, s), deadband_of(sl), sl->value_type))
            bit_set(s_dirty, s);
        bit_clr(s_confirm, s);
        TELEM_UNLOCK();
    }
    TELEM_LOCK();
    bit_set(s_valid, line);
    TELEM_UNLOCK();
}

void telem_mark_all_dirty(void)
{
    if (s_cfg == NULL) return;
    for (uint8_t line = 0; line < s_cfg->slave_count; line++) {
        if (!bit_get(s_valid, line)) continue;
        uint8_t nv = value_count(line);
        TELEM_LOCK();
        for (uint8_t i = 0; i < nv; i++) bit_set(s_dirty, slot_of(line, i));
        TELEM_UNLOCK();
    }
}

void telem_publish_failed(uint8_t line, uint8_t reg)
{
    telem_mark_dirty(line, reg);
}

void telem_mark_dirty(uint8_t line, uint8_t reg)
{
    if (s_cfg == NULL || line >= s_cfg->slave_count || reg >= value_count(line)) return;
    TELEM_LOCK();
    if (bit_get(s_valid, line)) bit_set(s_dirty, slot_of(line, reg));
    TELEM_UNLOCK();
}

void telem_confirm_after_read(uint8_t line, uint8_t reg)
{
    if (s_cfg == NULL || line >= s_cfg->slave_count || reg >= value_count(line)) return;
    TELEM_LOCK();
    bit_set(s_confirm, slot_of(line, reg));
    TELEM_UNLOCK();
}

bool telem_has_pending(void)
{
    bool any = false;
    TELEM_LOCK();
    for (uint8_t i = 0; i < POOL_WORDS && !any; i++) any = s_dirty[i] != 0u;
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

    /* One pass over every (line, value), starting where the last call stopped. */
    for (uint16_t k = 0; k <= count; k++) {
        uint8_t line = (uint8_t)((s_next_line + k) % count);
        uint8_t first = (k == 0) ? s_next_reg : 0u;
        uint8_t nv    = value_count(line);
        uint8_t last  = (k == count) ? s_next_reg : nv;  /* wrap back to the start */
        if (last > nv) last = nv;
        const ModbusSlaveConfig *sl = &s_cfg->slaves[line];
        for (uint8_t reg = first; reg < last; reg++) {   /* reg: value index */
            uint16_t s = slot_of(line, reg);
            uint32_t value = 0;
            TELEM_LOCK();
            bool dirty = bit_get(s_dirty, s);
            if (dirty) value = get_value(sl, s_val, s);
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
            set_value(sl, s_pub, s, value);
            /* a newer value that moved far enough meanwhile: send again */
            if (!moved(get_value(sl, s_val, s), value, deadband_of(sl), sl->value_type))
                bit_clr(s_dirty, s);
            TELEM_UNLOCK();
        }
    }
    s_next_line = s_next_reg = 0;
    return sent;
}
