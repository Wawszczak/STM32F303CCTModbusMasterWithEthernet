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
    uint16_t deadband;   /* FC3/FC4: publish only when a value moved >= this far
                          * from the last published one; 0 = every change */
} ModbusSlaveConfig;

/* Defaults and limits for the optional timing/QoS keys (config_parser.h) */
#define MODBUS_POLL_DELAY_DEFAULT_MS   5u      /* gap after each reply, before the next request */
#define MODBUS_POLL_DELAY_MIN_MS       2u      /* >= 1.75 ms Modbus RTU inter-frame gap above 19200 Bd */
#define MODBUS_POLL_DELAY_MAX_MS       60000u
#define MODBUS_TIMEOUT_DEFAULT_MS      500u    /* reply deadline */
#define MODBUS_TIMEOUT_MIN_MS          10u
#define MODBUS_TIMEOUT_MAX_MS          5000u   /* watchdogs are fed by defaultTask, not by the poll loop */
#define MQTT_QOS_DEFAULT               1u
#define MQTT_RETAIN_DEFAULT            1u      /* openHAB gets the last values right after it (re)starts */

typedef struct {
    char              mqtt_broker[MQTT_BROKER_MAXLEN];
    uint16_t          mqtt_port;
    uint8_t           mqtt_qos;            /* 0 or 1 */
    uint8_t           mqtt_retain;         /* 0 or 1 */
    uint16_t          modbus_poll_delay_ms;
    uint16_t          modbus_timeout_ms;
    char              mqtt_topic_prefix[MQTT_TOPIC_MAXLEN];
    ModbusSlaveConfig slaves[MODBUS_MAX_SLAVES];
    uint8_t           slave_count;
} DeviceConfig;
