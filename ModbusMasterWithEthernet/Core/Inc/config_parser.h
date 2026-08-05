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
 *   slave=<id>,<func>,<start_reg>,<reg_count>
 *
 * Lines beginning with '#' are ignored.
 */
int config_parse(const char *buf, uint16_t len, DeviceConfig *cfg);
