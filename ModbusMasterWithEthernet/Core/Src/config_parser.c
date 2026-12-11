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

int config_parse(const char *buf, uint16_t len, DeviceConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->mqtt_port = 1883;  /* MQTT standard default */
    cfg->mqtt_qos = MQTT_QOS_DEFAULT;
    cfg->mqtt_retain = MQTT_RETAIN_DEFAULT;
    cfg->modbus_poll_delay_ms = MODBUS_POLL_DELAY_DEFAULT_MS;
    cfg->modbus_timeout_ms = MODBUS_TIMEOUT_DEFAULT_MS;

    char line[128];
    uint16_t pos = 0;

    while (pos < len) {
        /* Extract one line */
        uint16_t line_len = 0;
        while ((pos + line_len) < len &&
               buf[pos + line_len] != '\n' &&
               buf[pos + line_len] != '\r') {
            line_len++;
        }

        if (line_len > 0 && line_len < (uint16_t)sizeof(line)) {
            memcpy(line, buf + pos, line_len);
            line[line_len] = '\0';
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

                    } else if (strcmp(key, "mqtt_port") == 0) {
                        int p = atoi(val);
                        if (p > 0 && p <= 65535)
                            cfg->mqtt_port = (uint16_t)p;

                    } else if (strcmp(key, "mqtt_qos") == 0 ||
                               strcmp(key, "mqtt_retain") == 0) {
                        if (strcmp(val, "0") == 0 || strcmp(val, "1") == 0) {
                            if (key[5] == 'q') cfg->mqtt_qos = (uint8_t)(val[0] - '0');
                            else               cfg->mqtt_retain = (uint8_t)(val[0] - '0');
                        } else {
                            printf("[CFG] Bad %s: %s (0 or 1)\n", key, val);
                        }

                    } else if (strcmp(key, "modbus_poll_delay_ms") == 0 ||
                               strcmp(key, "modbus_timeout_ms") == 0) {
                        bool poll = (key[7] == 'p');
                        long lo = poll ? MODBUS_POLL_DELAY_MIN_MS : MODBUS_TIMEOUT_MIN_MS;
                        long hi = poll ? MODBUS_POLL_DELAY_MAX_MS : MODBUS_TIMEOUT_MAX_MS;
                        char *end;
                        long v = strtol(val, &end, 10);
                        if (end != val && *end == '\0' && v >= lo && v <= hi) {
                            if (poll) cfg->modbus_poll_delay_ms = (uint16_t)v;
                            else      cfg->modbus_timeout_ms = (uint16_t)v;
                        } else {
                            printf("[CFG] Bad %s: %s (%ld-%ld), keeping default\n", key, val, lo, hi);
                        }

                    } else if (strcmp(key, "mqtt_topic_prefix") == 0) {
                        strncpy(cfg->mqtt_topic_prefix, val,
                                sizeof(cfg->mqtt_topic_prefix) - 1u);

                    } else if (strcmp(key, "slave") == 0 &&
                               cfg->slave_count < MODBUS_MAX_SLAVES) {
                        int id = 0, func = 0, start = 0, count = 0, deadband = 0;
                        /* Only read functions 1-4: ModbusTask polls with no
                         * write buffer, so a write function here would send
                         * garbage write frames to the slave. */
                        int fields = sscanf(val, "%d,%d,%d,%d,%d", &id, &func, &start, &count, &deadband);
                        if ((fields == 4 || fields == 5) &&
                            deadband >= 0 && deadband <= 0xFFFF &&
                            id > 0 && id <= 247 &&
                            func >= 1 && func <= 4 &&
                            count > 0 && count <= MODBUS_MAX_REGS &&
                            start >= 0 && start + count - 1 <= 0xFFFF) {
                            ModbusSlaveConfig *sl = &cfg->slaves[cfg->slave_count];
                            sl->id        = (uint8_t)id;
                            sl->function  = (uint8_t)func;
                            sl->start_reg = (uint16_t)start;
                            sl->reg_count = (uint8_t)count;
                            /* coils / discrete inputs are 0/1: any change matters */
                            sl->deadband  = (func >= 3) ? (uint16_t)deadband : 0u;
                            cfg->slave_count++;
                        } else {
                            printf("[CFG] Bad slave line: %s\n", val);
                        }
                    }
                }
            }
        }

        pos += line_len;
        /* Skip line ending(s) */
        while (pos < len && (buf[pos] == '\n' || buf[pos] == '\r')) pos++;
    }

    if (cfg->mqtt_broker[0] == '\0') {
        printf("[CFG] Error: mqtt_broker missing\n");
        return -1;
    }
    if (cfg->slave_count == 0) {
        printf("[CFG] Error: no slaves configured\n");
        return -1;
    }

    printf("[CFG] Loaded: broker=%s:%u qos=%u retain=%u, %u slaves, poll gap %u ms, timeout %u ms, prefix=%s\n",
           cfg->mqtt_broker, cfg->mqtt_port, cfg->mqtt_qos, cfg->mqtt_retain, cfg->slave_count,
           cfg->modbus_poll_delay_ms, cfg->modbus_timeout_ms,
           cfg->mqtt_topic_prefix[0] ? cfg->mqtt_topic_prefix : "(none)");
    return 0;
}
