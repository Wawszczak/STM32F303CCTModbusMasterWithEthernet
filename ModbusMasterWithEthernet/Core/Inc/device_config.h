/*
 * device_config.h — shared config structs populated from TFTP config file
 */
#pragma once
#include <stdint.h>

#define MODBUS_MAX_SLAVES   16
#define MODBUS_MAX_REGS      8

#define MQTT_BROKER_MAXLEN  64
#define MQTT_TOPIC_MAXLEN   64

/*
 * Compile-time TFTP server fallback.
 * Used when DHCP option 66 is not delivered by the DHCP server.
 * Override by adding -DDEFAULT_TFTP_SERVER_IP=\"x.x.x.x\" to compiler flags.
 */
#ifndef DEFAULT_TFTP_SERVER_IP
#define DEFAULT_TFTP_SERVER_IP  "192.0.2.10"
#endif

typedef struct {
    uint8_t  id;
    uint8_t  function;
    uint16_t start_reg;
    uint8_t  reg_count;
} ModbusSlaveConfig;

typedef struct {
    char              mqtt_broker[MQTT_BROKER_MAXLEN];
    uint16_t          mqtt_port;
    char              mqtt_topic_prefix[MQTT_TOPIC_MAXLEN];
    ModbusSlaveConfig slaves[MODBUS_MAX_SLAVES];
    uint8_t           slave_count;
} DeviceConfig;
