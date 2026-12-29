/*
 * device_config.h — shared config structs populated from TFTP config file
 */
#pragma once
#include <stdint.h>

#define MODBUS_MAX_SLAVES   64   /* slave= lines, not devices: one device often needs several */
#define MODBUS_MAX_REGS     60   /* FC3/FC4 registers per slave= line (125 B reply) */
#define MODBUS_MAX_BITS     32   /* FC1/FC2 coils / inputs per slave= line */
/* The values of all lines share one pool (telemetry.c): each register, coil
 * or input of a slave= line takes one slot. A config needing more is refused. */
#define MODBUS_POOL_SLOTS  384
_Static_assert(MODBUS_MAX_BITS <= MODBUS_MAX_REGS, "a reply buffer for registers holds the bits too");
_Static_assert(MODBUS_POOL_SLOTS <= 0xFFFF, "pool offsets are uint16_t");
#define CONFIG_FILE_MAX   8192   /* bytes; a larger config file is refused, not cut short.
                                 * Parsed as it arrives (config_stream_*): costs no RAM */

#define MQTT_BROKER_MAXLEN  64
#define MQTT_TOPIC_MAXLEN   64

/*
 * The TFTP server comes from DHCP option 66. There is no built-in fallback
 * address: without option 66 the status LED shows SOS three times
 * (status_led.h), then the gateway resets (DHCP again).
 * A build for a network without option 66 can still name one with
 * -DDEFAULT_TFTP_SERVER_IP=\"x.x.x.x\" in the compiler flags.
 */

/* How the registers of a line are published (slave= 7th field). The 32-bit
 * types take two registers per value, named after the openHAB Modbus binding:
 * "int32"/"uint32"/"float32" high word first, "*_swap" low word first.
 * float32 is IEEE 754 single precision. */
typedef enum {
    MB_TYPE_UINT16 = 0,   /* default */
    MB_TYPE_INT16,
    MB_TYPE_UINT32,
    MB_TYPE_INT32,
    MB_TYPE_UINT32_SWAP,
    MB_TYPE_INT32_SWAP,
    MB_TYPE_FLOAT32,
    MB_TYPE_FLOAT32_SWAP,
} MbValueType;

static inline uint8_t mb_type_width(uint8_t type)   /* registers per value */
{
    return (type >= MB_TYPE_UINT32) ? 2u : 1u;
}

static inline int mb_type_is_float(uint8_t type)
{
    return type == MB_TYPE_FLOAT32 || type == MB_TYPE_FLOAT32_SWAP;
}

/* Low word first in the register pair */
static inline int mb_type_swapped(uint8_t type)
{
    return type == MB_TYPE_UINT32_SWAP || type == MB_TYPE_INT32_SWAP ||
           type == MB_TYPE_FLOAT32_SWAP;
}

/* The deadband of a float32 line is a float kept in the uint16_t deadband
 * field as bfloat16: the top 16 bits of the IEEE 754 single (sign, exponent,
 * 7 mantissa bits: ~3 significant digits, the full float range). */
typedef union { float f; uint32_t u; } MbFloatBits;

static inline uint16_t mb_bf16_from_float(float f)
{
    MbFloatBits b = { .f = f };
    if ((b.u & 0x7F800000u) == 0x7F800000u) return (uint16_t)(b.u >> 16);   /* inf, nan */
    b.u += 0x7FFFu + ((b.u >> 16) & 1u);                  /* round to nearest even */
    return (uint16_t)(b.u >> 16);
}

static inline float mb_float_from_bf16(uint16_t h)
{
    MbFloatBits b = { .u = (uint32_t)h << 16 };
    return b.f;
}

/* FC1/FC2: coils / discrete inputs, one bit per value */
static inline int mb_is_bits(uint8_t function)
{
    return function == 1u || function == 2u;
}

/* Largest reg_count a slave= line may have for this function */
static inline uint8_t mb_max_count(uint8_t function)
{
    return mb_is_bits(function) ? MODBUS_MAX_BITS : MODBUS_MAX_REGS;
}

/* Pool slots a slave= line takes: one per register, coil or input */
static inline uint16_t mb_line_slots(uint8_t function, uint8_t reg_count)
{
    uint8_t max = mb_max_count(function);
    return reg_count > max ? max : reg_count;
}

typedef struct {
    uint8_t  id;
    uint8_t  function;
    uint8_t  reg_count;
    uint8_t  value_type;   /* MbValueType */
    uint16_t start_reg;
    uint16_t deadband;   /* FC3/FC4: publish only when a value moved >= this far
                          * from the last published one; 0 = every change.
                          * float32 lines: bfloat16 (mb_float_from_bf16) */
    uint32_t interval_ms;  /* how often this line is read (modbus_poll_interval if not given) */
    uint32_t restore_mask; /* values put back when the module lost them (restore.h), bit 0 =
                            * first; 0 = report only */
} ModbusSlaveConfig;

/* Defaults and limits for the optional timing/QoS keys (config_parser.h) */
#define MODBUS_POLL_DELAY_DEFAULT_MS   5u      /* gap after each reply, before the next request */
#define MODBUS_POLL_DELAY_MIN_MS       2u      /* >= 1.75 ms Modbus RTU inter-frame gap above 19200 Bd */
#define MODBUS_POLL_DELAY_MAX_MS       60000u
#define MODBUS_TIMEOUT_DEFAULT_MS      500u    /* reply deadline */
#define MODBUS_TIMEOUT_MIN_MS          10u
#define MODBUS_TIMEOUT_MAX_MS          5000u   /* watchdogs are fed by defaultTask, not by the poll loop */
#define MODBUS_RESTORE_DELAY_DEFAULT_MS 250u   /* between two corrective writes (restore.h) */
#define MODBUS_RESTORE_DELAY_MIN_MS    50u
#define MODBUS_RESTORE_DELAY_MAX_MS    10000u
#define MODBUS_INTERVAL_DEFAULT_MS     1000u   /* each line once a second unless told otherwise */
#define STATS_INTERVAL_DEFAULT_S       60u     /* "[MB] Stats <n> s:" report period */
#define STATS_INTERVAL_MIN_S           10u
#define STATS_INTERVAL_MAX_S           3600u
#define MODBUS_INTERVAL_MIN_MS         10u     /* 100 Hz */
#define MODBUS_INTERVAL_MAX_MS         3600000u /* 1 h */
/* Serial line. 115200 8N1 keeps existing installations working; the Modbus
 * spec's own default would be 19200 8E1. */
#define MODBUS_BAUD_DEFAULT            115200u
#define MODBUS_PARITY_DEFAULT          'N'
#define MODBUS_STOP_BITS_DEFAULT       1u
#define MQTT_QOS_DEFAULT               1u
#define MQTT_RETAIN_DEFAULT            1u      /* openHAB gets the last values right after it (re)starts */
#define MQTT_LOG_DEFAULT               0u      /* the log goes to syslog; <prefix>/log on request (netlog.h) */
#define SYSLOG_PORT_DEFAULT            514u

typedef struct {
    char              mqtt_broker[MQTT_BROKER_MAXLEN];
    uint16_t          mqtt_port;
    uint8_t           mqtt_qos;            /* 0 or 1 */
    uint8_t           mqtt_retain;         /* 0 or 1 */
    uint8_t           mqtt_log;            /* 0 or 1: log to <prefix>/log */
    uint8_t           syslog_off;          /* syslog_server=off: no syslog, not even from DHCP */
    char              syslog_server[16];   /* dotted IPv4, "" = take DHCP option 7 */
    uint16_t          syslog_port;
    uint16_t          modbus_poll_delay_ms;
    uint16_t          modbus_timeout_ms;
    uint16_t          modbus_restore_delay_ms;
    uint16_t          stats_interval_s;    /* bus statistics report period */
    uint32_t          modbus_poll_interval_ms; /* default for slave lines without their own */
    uint32_t          modbus_baud;
    char              modbus_parity;       /* 'N', 'E' or 'O' */
    uint8_t           modbus_stop_bits;    /* 1 or 2 */
    char              mqtt_topic_prefix[MQTT_TOPIC_MAXLEN];
    ModbusSlaveConfig slaves[MODBUS_MAX_SLAVES];
    uint8_t           slave_count;
} DeviceConfig;
