/*
 * config_parser.h — parse TFTP-fetched text config into DeviceConfig
 */
#pragma once
#include "device_config.h"
#include <stdint.h>

/*
 * Parse a newline-delimited key=value config buffer.
 * Returns 0 on success, -1 if mandatory fields (mqtt_broker, slaves) are absent.
 *
 * Supported keys:
 *   mqtt_broker=<ip>
 *   mqtt_port=<port>          (default 1883 if omitted)
 *   mqtt_topic_prefix=<str>   (optional)
 *   mqtt_qos=<0|1>            (default 1)
 *   mqtt_retain=<0|1>         (default 1)
 *   modbus_poll_delay_ms=<n>  gap after each reply, 2-60000 (default 5)
 *   modbus_timeout_ms=<n>     reply deadline, 10-5000 (default 500)
 *       out-of-range or malformed values are logged and the default is kept
 *   slave=<id>,<func>,<start_reg>,<reg_count>
 *       id 1-247, func 1-4 (read functions only), reg_count 1-MODBUS_MAX_REGS,
 *       start_reg + reg_count - 1 <= 65535; invalid lines are skipped
 *
 * Lines beginning with '#' are ignored.
 */
int config_parse(const char *buf, uint16_t len, DeviceConfig *cfg);
