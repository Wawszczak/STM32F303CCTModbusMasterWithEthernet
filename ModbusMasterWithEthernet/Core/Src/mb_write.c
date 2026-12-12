/*
 * mb_write.c — see mb_write.h
 */
#include "mb_write.h"
#include <string.h>

/* Strict decimal: digits only, no sign, fits in uint32. Returns chars used. */
static uint8_t take_uint(const char *s, uint16_t len, uint32_t *out)
{
    uint32_t v = 0;
    uint8_t n = 0;
    while (n < len && s[n] >= '0' && s[n] <= '9') {
        v = v * 10u + (uint32_t)(s[n] - '0');
        if (v > 0xFFFFFFu) return 0;     /* far beyond any valid value */
        n++;
    }
    *out = v;
    return n;
}

static bool word_is(const char *s, uint16_t len, const char *w)
{
    uint16_t wl = (uint16_t)strlen(w);
    if (len != wl) return false;
    for (uint16_t i = 0; i < len; i++) {
        char c = s[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c != w[i]) return false;
    }
    return true;
}

MbwResult mbw_parse_topic(const DeviceConfig *cfg, const char *topic, MbWrite *w)
{
    size_t tl = strlen(topic);
    if (tl < 4u || strcmp(topic + tl - 4u, "/set") != 0) return MBW_NOT_SET;
    size_t pl = strlen(cfg->mqtt_topic_prefix);
    if (pl == 0u || strncmp(topic, cfg->mqtt_topic_prefix, pl) != 0 || topic[pl] != '/')
        return MBW_BAD_TOPIC;

    /* <slave>/<table>/<register>/set */
    const char *p = topic + pl + 1u;
    uint16_t rest = (uint16_t)(tl - pl - 1u);
    uint32_t id, reg;
    uint8_t n = take_uint(p, rest, &id);
    if (n == 0u || p[n] != '/' || id < 1u || id > 247u) return MBW_BAD_TOPIC;
    p += n + 1u;
    const char *slash = strchr(p, '/');
    if (slash == NULL) return MBW_BAD_TOPIC;
    uint16_t tlen = (uint16_t)(slash - p);
    uint8_t function, read_fc;
    if (word_is(p, tlen, "COIL"))          { function = 5u; read_fc = 1u; }
    else if (word_is(p, tlen, "HOLDING"))  { function = 6u; read_fc = 3u; }
    else if (word_is(p, tlen, "DISCRETE") || word_is(p, tlen, "INPUT")) return MBW_READ_ONLY;
    else return MBW_BAD_TOPIC;
    p = slash + 1;
    n = take_uint(p, (uint16_t)strlen(p), &reg);
    if (n == 0u || strcmp(p + n, "/set") != 0 || reg > 0xFFFFu) return MBW_BAD_TOPIC;

    bool wide = false;
    for (uint8_t i = 0; i < cfg->slave_count; i++) {
        const ModbusSlaveConfig *sl = &cfg->slaves[i];
        if (sl->id != id || sl->function != read_fc) continue;
        if (reg < sl->start_reg || reg >= (uint32_t)sl->start_reg + sl->reg_count) continue;
        /* FC6 writes one register: half of a 32-bit value is never meant */
        if (mb_type_width(sl->value_type) != 1u) { wide = true; continue; }
        w->line = i;
        w->reg = (uint8_t)(reg - sl->start_reg);
        w->id = (uint8_t)id;
        w->function = function;
        w->address = (uint16_t)reg;
        w->value = 0;
        return MBW_OK;
    }
    return wide ? MBW_WIDE : MBW_NOT_CONFIGURED;
}

MbwResult mbw_parse_value(const char *s, uint16_t len, MbWrite *w)
{
    /* trim spaces / line ends that a hand-typed mosquitto_pub may add */
    while (len && (s[0] == ' ' || s[0] == '\t')) { s++; len--; }
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                   s[len - 1] == '\r' || s[len - 1] == '\n')) len--;
    if (len == 0u) return MBW_BAD_VALUE;

    int32_t v;
    if (word_is(s, len, "ON") || word_is(s, len, "TRUE") || word_is(s, len, "OPEN")) {
        v = 1;
    } else if (word_is(s, len, "OFF") || word_is(s, len, "FALSE") || word_is(s, len, "CLOSED")) {
        v = 0;
    } else {
        bool neg = (s[0] == '-');
        if (neg) { s++; len--; }
        uint32_t u;
        uint8_t n = take_uint(s, len, &u);
        if (n == 0u) return MBW_BAD_VALUE;
        if (n < len) {                       /* only a zero fraction: "12.0", "12.00" */
            if (s[n] != '.') return MBW_BAD_VALUE;
            for (uint16_t i = (uint16_t)(n + 1u); i < len; i++)
                if (s[i] != '0') return MBW_BAD_VALUE;
        }
        v = neg ? -(int32_t)u : (int32_t)u;
    }

    if (w->function == 5u) {
        if (v != 0 && v != 1) return MBW_BAD_VALUE;
        w->value = v ? 0xFF00u : 0x0000u;
    } else {
        if (v < -32768 || v > 65535) return MBW_BAD_VALUE;
        w->value = (uint16_t)v;              /* negative: int16 two's complement */
    }
    return MBW_OK;
}

const char *mbw_result_str(MbwResult r)
{
    switch (r) {
        case MBW_OK:             return "ok";
        case MBW_NOT_SET:        return "not a /set topic";
        case MBW_BAD_TOPIC:      return "bad topic";
        case MBW_READ_ONLY:      return "read-only table";
        case MBW_NOT_CONFIGURED: return "register not read by any slave= line";
        case MBW_BAD_VALUE:      return "bad value";
        case MBW_WIDE:           return "register is part of a 32-bit value (read-only)";
        default:                 return "?";
    }
}
