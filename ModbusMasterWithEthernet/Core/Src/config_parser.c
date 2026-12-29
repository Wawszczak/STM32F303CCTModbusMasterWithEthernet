/*
 * config_parser.c — parse a text config file fetched via TFTP
 */
#include "config_parser.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>

/* Strip trailing whitespace in-place. */
static void rtrim(char *s) {
    int n = (int)strlen(s) - 1;
    while (n >= 0 && (s[n] == ' ' || s[n] == '\t' || s[n] == '\r')) {
        s[n--] = '\0';
    }
}

/* Strip leading whitespace, returning pointer into s. */
static const char *ltrim(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

/* Dotted IPv4 "a.b.c.d", each part 0-255; *end points after it. */
static bool parse_ipv4(const char *s, const char **end) {
    const char *p = s;
    for (int part = 0; part < 4; part++) {
        unsigned v = 0, digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 4u) { v = v * 10u + (unsigned)(*p - '0'); p++; digits++; }
        if (digits == 0u || digits > 3u || v > 255u) return false;
        if (part < 3) { if (*p != '.') return false; p++; }
    }
    *end = p;
    return true;
}

/* Strict unsigned decimal: digits only, no sign; *end points after them. */
static bool parse_uint(const char *s, const char **end, uint32_t *out) {
    uint32_t v = 0;
    const char *p = s;
    while (*p >= '0' && *p <= '9') {
        if (v > 429496728u) return false;          /* would overflow */
        v = v * 10u + (uint32_t)(*p - '0');
        p++;
    }
    if (p == s) return false;
    *end = p;
    *out = v;
    return true;
}

static bool ieq(const char *a, const char *b) {     /* ASCII case-insensitive equality */
    for (; *a && *b; a++, b++) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return false;
    }
    return *a == *b;
}

/* "250", "250ms", "5s", "2min", "20Hz" -> milliseconds within the allowed range */
static bool parse_interval(const char *s, uint32_t *ms) {
    const char *u;
    uint32_t v;
    if (!parse_uint(s, &u, &v)) return false;
    uint32_t r;
    if (*u == '\0' || ieq(u, "ms"))    r = v;
    else if (ieq(u, "s"))              r = (v <= MODBUS_INTERVAL_MAX_MS / 1000u) ? v * 1000u : 0u;
    else if (ieq(u, "min"))            r = (v <= MODBUS_INTERVAL_MAX_MS / 60000u) ? v * 60000u : 0u;
    else if (ieq(u, "hz"))             r = (v > 0u) ? (1000u + v / 2u) / v : 0u;   /* rounded */
    else return false;
    if (r < MODBUS_INTERVAL_MIN_MS || r > MODBUS_INTERVAL_MAX_MS) return false;
    *ms = r;
    return true;
}

static bool valid_baud(uint32_t b) {
    static const uint32_t ok[] = {1200u, 2400u, 4800u, 9600u, 14400u, 19200u,
                                  38400u, 57600u, 115200u, 230400u};
    for (unsigned i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
        if (ok[i] == b) return true;
    return false;
}

/* Split "a, b,,c" in place on ',' into trimmed fields. Returns the field count
 * (max_fields + 1 if there are too many). Empty fields are "". */
static int split_fields(char *s, char **f, int max_fields) {
    int n = 0;
    for (;;) {
        char *comma = strchr(s, ',');
        if (comma) *comma = '\0';
        if (n == max_fields) return max_fields + 1;
        rtrim(s);
        f[n++] = (char *)ltrim(s);
        if (!comma) return n;
        s = comma + 1;
    }
}

/* "uint16" "int16" "uint32" "int32" "uint32_swap" "int32_swap" "float32"
 * "float32_swap" (openHAB names), in MbValueType order */
static bool parse_type(const char *s, uint8_t *type) {
    static const char *const names[] = {"uint16", "int16", "uint32", "int32",
                                        "uint32_swap", "int32_swap",
                                        "float32", "float32_swap"};
    for (uint8_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (ieq(s, names[i])) { *type = i; return true; }
    return false;
}

/* Non-negative decimal: "100", "0.5", ".25", "1e3" is not accepted. At most 9
 * digits before the point; digits past the 7th after it are ignored. */
static bool parse_decimal(const char *s, float *out) {
    float v = 0.0f, scale = 1.0f;
    uint8_t int_digits = 0, frac_digits = 0;
    while (*s >= '0' && *s <= '9') {
        if (++int_digits > 9u) return false;
        v = v * 10.0f + (float)(*s++ - '0');
    }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            if (frac_digits++ < 7u) { scale /= 10.0f; v += (float)(*s - '0') * scale; }
            s++;
        }
    }
    if (*s != '\0' || int_digits + frac_digits == 0u) return false;
    *out = v;
    return true;
}

/* "", "report", "restore", "restore:<hex mask>" for a line of `count` values */
static bool parse_mode(const char *s, uint32_t count, uint32_t *mask) {
    *mask = 0;
    if (*s == '\0' || ieq(s, "report")) return true;
    if (count == 0u || count > 32u) return false;
    const uint32_t all = 0xFFFFFFFFu >> (32u - count);
    if (ieq(s, "restore")) { *mask = all; return true; }
    static const char word[] = "restore:";
    for (uint8_t i = 0; word[i]; i++, s++)
        if ((char)(*s | 0x20) != word[i]) return false;
    uint8_t digits = 0;
    for (; *s; s++) {
        char c = (char)(*s | 0x20);                /* lower case; digits stay */
        uint32_t d;
        if (*s >= '0' && *s <= '9')    d = (uint32_t)(*s - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a') + 10u;
        else return false;
        if (++digits > 8u) return false;
        *mask = (*mask << 4) | d;
    }
    return *mask != 0u && (*mask & ~all) == 0u;
}

/* One "slave=" value; returns false if the line must be skipped. */
static bool parse_slave(char *val, ModbusSlaveConfig *sl) {
    char *f[8];
    int n = split_fields(val, f, 8);
    if (n < 4 || n > 8) return false;
    uint32_t id, func, start, count, deadband = 0, interval = 0, restore = 0;
    uint8_t type = MB_TYPE_UINT16;
    const char *e;
    if (!parse_uint(f[0], &e, &id) || *e) return false;
    if (!parse_uint(f[1], &e, &func) || *e) return false;
    if (!parse_uint(f[2], &e, &start) || *e) return false;
    if (!parse_uint(f[3], &e, &count) || *e) return false;
    if (n >= 6 && f[5][0] != '\0' && !parse_interval(f[5], &interval)) return false;
    if (n >= 7 && f[6][0] != '\0' && !parse_type(f[6], &type)) return false;
    /* deadband: a whole number, or for float32 lines any decimal (kept as bfloat16) */
    if (n >= 5 && f[4][0] != '\0') {
        if (mb_type_is_float(type)) {
            float db;
            if (!parse_decimal(f[4], &db)) return false;
            deadband = mb_bf16_from_float(db);
        } else if (!parse_uint(f[4], &e, &deadband) || *e) {
            return false;
        }
    }
    /* Only read functions 1-4: ModbusTask polls with no write buffer, so a
     * write function here would send garbage write frames to the slave. */
    if (id < 1u || id > 247u || func < 1u || func > 4u ||
        count < 1u || count > mb_max_count((uint8_t)func) || start + count - 1u > 0xFFFFu ||
        deadband > 0xFFFFu)
        return false;
    /* coils / discrete inputs are bits; a 32-bit value needs whole register pairs */
    if (type != MB_TYPE_UINT16 && func < 3u) return false;
    if (count % mb_type_width(type) != 0u) return false;
    /* only what a command can write can be put back: coils and 16-bit holding registers */
    if (n == 8 && !parse_mode(f[7], count, &restore)) return false;
    if (restore && ((func != 1u && func != 3u) || mb_type_width(type) != 1u)) return false;
    sl->value_type  = type;
    sl->id          = (uint8_t)id;
    sl->function    = (uint8_t)func;
    sl->start_reg   = (uint16_t)start;
    sl->reg_count   = (uint8_t)count;
    /* coils / discrete inputs are 0/1: any change matters */
    sl->deadband    = (func >= 3u) ? (uint16_t)deadband : 0u;
    sl->restore_mask = restore;
    sl->interval_ms = interval;                       /* 0 = global default, filled in later */
    return true;
}

void config_stream_begin(ConfigStream *s, DeviceConfig *cfg) {
    memset(s, 0, sizeof(*s));
    s->cfg = cfg;
    memset(cfg, 0, sizeof(*cfg));
    cfg->mqtt_port = 1883;  /* MQTT standard default */
    cfg->mqtt_qos = MQTT_QOS_DEFAULT;
    cfg->mqtt_retain = MQTT_RETAIN_DEFAULT;
    cfg->mqtt_log = MQTT_LOG_DEFAULT;
    cfg->syslog_port = SYSLOG_PORT_DEFAULT;
    cfg->modbus_poll_delay_ms = MODBUS_POLL_DELAY_DEFAULT_MS;
    cfg->modbus_timeout_ms = MODBUS_TIMEOUT_DEFAULT_MS;
    cfg->modbus_restore_delay_ms = MODBUS_RESTORE_DELAY_DEFAULT_MS;
    cfg->stats_interval_s = STATS_INTERVAL_DEFAULT_S;
    cfg->modbus_poll_interval_ms = MODBUS_INTERVAL_DEFAULT_MS;
    cfg->modbus_baud = MODBUS_BAUD_DEFAULT;
    cfg->modbus_parity = MODBUS_PARITY_DEFAULT;
    cfg->modbus_stop_bits = MODBUS_STOP_BITS_DEFAULT;
}

/* One complete line, without its line ending, NUL-terminated in s->line. */
static void parse_line(ConfigStream *s) {
    DeviceConfig *cfg = s->cfg;
    char *line = s->line;
    rtrim(line);

    const char *trimmed = ltrim(line);
    if (trimmed[0] != '#' && trimmed[0] != '\0') {
        /* Split on first '=' */
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = '\0';
            rtrim(line);            /* allow "key = value" */
            const char *key = ltrim(line);
            const char *val = ltrim(eq + 1);

            if (strcmp(key, "mqtt_broker") == 0) {
                strncpy(cfg->mqtt_broker, val, sizeof(cfg->mqtt_broker) - 1u);

            } else if (strcmp(key, "syslog_server") == 0) {
                const char *e;
                uint32_t port = SYSLOG_PORT_DEFAULT;
                if (strcmp(val, "off") == 0 || strcmp(val, "0") == 0) {
                    cfg->syslog_off = 1;
                    cfg->syslog_server[0] = '\0';
                } else if (parse_ipv4(val, &e) && (size_t)(e - val) < sizeof(cfg->syslog_server) &&
                           (*e == '\0' || (*e == ':' && parse_uint(e + 1, &e, &port) &&
                                           *e == '\0' && port >= 1u && port <= 65535u))) {
                    const char *colon = strchr(val, ':');
                    size_t n = colon ? (size_t)(colon - val) : strlen(val);
                    memcpy(cfg->syslog_server, val, n);
                    cfg->syslog_server[n] = '\0';
                    cfg->syslog_port = (uint16_t)port;
                    cfg->syslog_off = 0;
                } else {
                    printf("[CFG] Bad syslog_server: %s (IPv4[:port] or off)\n", val);
                }

            } else if (strcmp(key, "mqtt_port") == 0) {
                int p = atoi(val);
                if (p > 0 && p <= 65535)
                    cfg->mqtt_port = (uint16_t)p;

            } else if (strcmp(key, "mqtt_qos") == 0 ||
                       strcmp(key, "mqtt_retain") == 0 ||
                       strcmp(key, "mqtt_log") == 0) {
                if (strcmp(val, "0") == 0 || strcmp(val, "1") == 0) {
                    uint8_t v = (uint8_t)(val[0] - '0');
                    if (key[5] == 'q')      cfg->mqtt_qos = v;
                    else if (key[5] == 'r') cfg->mqtt_retain = v;
                    else                    cfg->mqtt_log = v;
                } else {
                    printf("[CFG] Bad %s: %s (0 or 1)\n", key, val);
                }

            } else if (strcmp(key, "stats_interval_s") == 0) {
                char *end;
                long v = strtol(val, &end, 10);
                if (end != val && *end == '\0' && v >= (long)STATS_INTERVAL_MIN_S &&
                    v <= (long)STATS_INTERVAL_MAX_S) {
                    cfg->stats_interval_s = (uint16_t)v;
                } else {
                    printf("[CFG] Bad %s: %s (%u-%u), keeping default\n", key, val,
                           STATS_INTERVAL_MIN_S, STATS_INTERVAL_MAX_S);
                }

            } else if (strcmp(key, "modbus_poll_delay_ms") == 0 ||
                       strcmp(key, "modbus_restore_delay_ms") == 0 ||
                       strcmp(key, "modbus_timeout_ms") == 0) {
                bool poll = (key[7] == 'p'), rest = (key[7] == 'r');
                long lo = poll ? MODBUS_POLL_DELAY_MIN_MS
                        : rest ? MODBUS_RESTORE_DELAY_MIN_MS : MODBUS_TIMEOUT_MIN_MS;
                long hi = poll ? MODBUS_POLL_DELAY_MAX_MS
                        : rest ? MODBUS_RESTORE_DELAY_MAX_MS : MODBUS_TIMEOUT_MAX_MS;
                char *end;
                long v = strtol(val, &end, 10);
                if (end != val && *end == '\0' && v >= lo && v <= hi) {
                    if (poll)      cfg->modbus_poll_delay_ms = (uint16_t)v;
                    else if (rest) cfg->modbus_restore_delay_ms = (uint16_t)v;
                    else           cfg->modbus_timeout_ms = (uint16_t)v;
                } else {
                    printf("[CFG] Bad %s: %s (%ld-%ld), keeping default\n", key, val, lo, hi);
                }

            } else if (strcmp(key, "mqtt_topic_prefix") == 0) {
                strncpy(cfg->mqtt_topic_prefix, val,
                        sizeof(cfg->mqtt_topic_prefix) - 1u);

            } else if (strcmp(key, "modbus_baud") == 0) {
                uint32_t v;
                const char *e;
                if (parse_uint(val, &e, &v) && *e == '\0' && valid_baud(v))
                    cfg->modbus_baud = v;
                else
                    printf("[CFG] Bad %s: %s, keeping %lu\n", key, val, (unsigned long)cfg->modbus_baud);

            } else if (strcmp(key, "modbus_parity") == 0) {
                if (ieq(val, "N") || ieq(val, "none"))      cfg->modbus_parity = 'N';
                else if (ieq(val, "E") || ieq(val, "even")) cfg->modbus_parity = 'E';
                else if (ieq(val, "O") || ieq(val, "odd"))  cfg->modbus_parity = 'O';
                else printf("[CFG] Bad %s: %s (N/E/O)\n", key, val);

            } else if (strcmp(key, "modbus_stop_bits") == 0) {
                if (strcmp(val, "1") == 0 || strcmp(val, "2") == 0)
                    cfg->modbus_stop_bits = (uint8_t)(val[0] - '0');
                else
                    printf("[CFG] Bad %s: %s (1 or 2)\n", key, val);

            } else if (strcmp(key, "modbus_poll_interval") == 0) {
                if (!parse_interval(val, &cfg->modbus_poll_interval_ms))
                    printf("[CFG] Bad %s: %s (10ms-1h, e.g. 500ms, 5s, 20Hz)\n", key, val);

            } else if (strcmp(key, "slave") == 0) {
                if (cfg->slave_count >= MODBUS_MAX_SLAVES)
                    s->extra_slaves++;
                else if (parse_slave((char *)val, &cfg->slaves[cfg->slave_count]))
                    cfg->slave_count++;
                else
                    printf("[CFG] Bad slave line: %s\n", val);
            }
        }
    }
}

/* At a line ending: parse the line collected so far, start the next one. */
static void end_line(ConfigStream *s) {
    s->line[s->len] = '\0';
    if (s->too_long)
        printf("[CFG] Line longer than %u characters, skipped: %.40s...\n",
               (unsigned)sizeof(s->line) - 1u, s->line);
    else if (s->len > 0u)
        parse_line(s);
    s->len = 0;
    s->too_long = false;
}

int config_stream_feed(ConfigStream *s, const char *data, uint16_t len) {
    s->bytes += len;
    if (s->bytes > CONFIG_FILE_MAX) {
        if (!s->too_large)
            printf("[CFG] Error: config file over %u bytes\n", (unsigned)CONFIG_FILE_MAX);
        s->too_large = true;
        return -1;
    }
    for (uint16_t i = 0; i < len; i++) {
        char c = data[i];
        if (c != '\n' && c != '\r') {
            if (s->len < sizeof(s->line) - 1u) s->line[s->len++] = c;
            else s->too_long = true;
            continue;
        }
        end_line(s);
    }
    return 0;
}

int config_stream_end(ConfigStream *s) {
    DeviceConfig *cfg = s->cfg;
    if (s->too_large) return -1;
    if (s->len > 0u || s->too_long) end_line(s);   /* last line without a line ending */
    if (cfg->mqtt_broker[0] == '\0') {
        printf("[CFG] Error: mqtt_broker missing\n");
        return -1;
    }
    if (s->extra_slaves) {
        printf("[CFG] Error: %u slave lines, at most %u are supported\n",
               (unsigned)(cfg->slave_count + s->extra_slaves), (unsigned)MODBUS_MAX_SLAVES);
        return -1;
    }
    if (cfg->slave_count == 0) {
        printf("[CFG] Error: no slaves configured\n");
        return -1;
    }
    uint32_t slots = 0;
    for (uint8_t i = 0; i < cfg->slave_count; i++)
        slots += mb_line_slots(cfg->slaves[i].function, cfg->slaves[i].reg_count);
    if (slots > MODBUS_POOL_SLOTS) {
        printf("[CFG] Error: the slave lines read %lu registers/coils, at most %u are supported\n",
               (unsigned long)slots, (unsigned)MODBUS_POOL_SLOTS);
        return -1;
    }

    /* lines without their own interval follow modbus_poll_interval, wherever
     * in the file that key appears */
    for (uint8_t i = 0; i < cfg->slave_count; i++)
        if (cfg->slaves[i].interval_ms == 0u)
            cfg->slaves[i].interval_ms = cfg->modbus_poll_interval_ms;

    printf("[CFG] Loaded: broker=%s:%u qos=%u retain=%u mqtt_log=%u, %u slaves, bus %lu 8%c%u, "
           "interval %lu ms, gap %u ms, timeout %u ms, prefix=%s\n",
           cfg->mqtt_broker, cfg->mqtt_port, cfg->mqtt_qos, cfg->mqtt_retain, cfg->mqtt_log,
           cfg->slave_count,
           (unsigned long)cfg->modbus_baud, cfg->modbus_parity, cfg->modbus_stop_bits,
           (unsigned long)cfg->modbus_poll_interval_ms,
           cfg->modbus_poll_delay_ms, cfg->modbus_timeout_ms,
           cfg->mqtt_topic_prefix[0] ? cfg->mqtt_topic_prefix : "(none)");
    return 0;
}

int config_parse(const char *buf, uint16_t len, DeviceConfig *cfg) {
    ConfigStream s;
    config_stream_begin(&s, cfg);
    (void)config_stream_feed(&s, buf, len);
    return config_stream_end(&s);
}
