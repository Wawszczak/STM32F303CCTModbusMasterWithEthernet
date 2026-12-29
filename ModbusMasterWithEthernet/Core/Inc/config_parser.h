/*
 * config_parser.h — parse TFTP-fetched text config into DeviceConfig
 */
#pragma once
#include "device_config.h"
#include <stdbool.h>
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
 *   mqtt_log=<0|1>            also send the log to <prefix>/log (default 0, netlog.h)
 *   syslog_server=<ip>[:port] where the log goes (UDP syslog, port 514 by default);
 *                             without it DHCP option 7 (Log Server) is used, if
 *                             offered; "off" turns syslog off altogether
 *   modbus_baud=<n>           1200 2400 4800 9600 14400 19200 38400 57600 115200 230400
 *                             (default 115200)
 *   modbus_parity=<N|E|O>     also none/even/odd (default N)
 *   modbus_stop_bits=<1|2>    (default 1)
 *   modbus_poll_interval=<t>  how often a slave line is read when the line does
 *                             not say (default 1s); <t> is "250", "250ms", "5s",
 *                             "2min" or "20Hz", 10 ms (100 Hz) to 1 h
 *   modbus_poll_delay_ms=<n>  minimum bus silence between two requests, 2-60000
 *                             (default 5; never below the 3.5-character RTU gap)
 *   stats_interval_s=<n>      how often the bus statistics line "[MB] Stats <n> s:"
 *                             is logged, 10-3600 s (default 60)
 *   modbus_timeout_ms=<n>     reply deadline, 10-5000 (default 500), on top of
 *                             the time the frames themselves take on the wire
 *       out-of-range or malformed values are logged and the default is kept
 *   modbus_restore_delay_ms=<n>  at least this long between two writes that put
 *                             outputs back (mode restore below), 50-10000 (default 250)
 *   slave=<id>,<func>,<start_reg>,<reg_count>[,<deadband>[,<interval>[,<type>[,<mode>]]]]
 *       id 1-247, func 1-4 (read functions only), reg_count 1-MODBUS_MAX_REGS
 *       (FC3/FC4 registers) or 1-MODBUS_MAX_BITS (FC1/FC2 coils / inputs),
 *       start_reg + reg_count - 1 <= 65535; invalid lines are skipped.
 *       deadband 0-65535 (default 0, FC3/FC4 only): a register is published
 *       when it differs from the last published value by >= deadband
 *       (modulo 65536, so it works for signed and unsigned registers)
 *       interval: as modbus_poll_interval; an empty field keeps the default,
 *       e.g. slave=110,3,16,4,,20Hz
 *       type (FC3/FC4 only): uint16 (default), int16, or a 32-bit value in two
 *       registers: int32 / uint32 / float32 (high word first), int32_swap /
 *       uint32_swap / float32_swap (low word first) -- the openHAB Modbus
 *       binding's names. float32 lines take a decimal deadband in the value's
 *       own units, e.g. slave=30,4,0,4,0.5,,float32 (kept to ~3 significant
 *       digits). reg_count must
 *       be even for 32-bit types; each value is published under its first
 *       register, e.g. slave=101,3,18,6,,30s,int32_swap -> .../holding/18, 20, 22.
 *       Lines with a 32-bit type cannot be written to.
 *       mode: report (default) or restore: outputs that a module lost in a
 *       power cut are written back (restore.h). restore:<hex> does so only for
 *       the values in the mask, bit 0 = first. func 1, or 3 with a 16-bit type,
 *       at most 32 values, e.g. slave=102,1,816,8,,2s,,restore
 *   At most MODBUS_MAX_SLAVES slave lines, and at most MODBUS_POOL_SLOTS
 *   registers, coils and inputs read by all of them together; more is an
 *   error (the config is refused), as is a file over CONFIG_FILE_MAX bytes.
 *
 * Lines beginning with '#' are ignored. Lines end in LF, CRLF or CR; a line
 * longer than CONFIG_LINE_MAX - 1 characters is skipped (and logged).
 */
int config_parse(const char *buf, uint16_t len, DeviceConfig *cfg);

/*
 * The same, a piece at a time, as the file arrives (TFTP blocks): no buffer
 * for the whole file. begin() resets cfg to the defaults; feed() takes the
 * next bytes (pieces may split a line anywhere) and returns -1 once the file
 * is over CONFIG_FILE_MAX; end() finishes the last line and checks the result
 * like config_parse(). cfg is complete only after end() returned 0: on any
 * failure (including a transfer cut short) begin() again, or reset.
 */
#define CONFIG_LINE_MAX  128u    /* line buffer, NUL included */

typedef struct {
    DeviceConfig *cfg;
    uint32_t      bytes;          /* fed so far */
    uint16_t      extra_slaves;   /* slave= lines beyond MODBUS_MAX_SLAVES */
    uint8_t       len;            /* characters in line[] */
    bool          too_long;       /* this line overflowed line[] */
    bool          too_large;      /* the file is over CONFIG_FILE_MAX */
    char          line[CONFIG_LINE_MAX];
} ConfigStream;

void config_stream_begin(ConfigStream *s, DeviceConfig *cfg);
int  config_stream_feed(ConfigStream *s, const char *data, uint16_t len);
int  config_stream_end(ConfigStream *s);
