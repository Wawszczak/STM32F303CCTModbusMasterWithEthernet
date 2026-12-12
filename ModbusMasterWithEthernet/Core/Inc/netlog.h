/*
 * netlog.h — the log over the network: syslog frames (pure logic, host-tested).
 *
 * Where the log goes (nettask.c):
 *   syslog (default)  UDP, one datagram per log line, RFC 5424, facility
 *                     local0. Server: syslog_server=<ip>[:<port>] in the config
 *                     file, else DHCP option 7 (Log Server), else none.
 *                     syslog_server=off turns it off even if DHCP offers one.
 *   MQTT              <prefix>/log, only with mqtt_log=1 (off by default: it
 *                     costs broker traffic and request slots).
 *   UART              always.
 *
 * The device has no wall clock: TIMESTAMP is "-" and the syslog server stamps
 * the time of arrival. The uptime stays at the start of the message,
 * "[123.456] ...".
 */
#pragma once
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#define NETLOG_PORT_DEFAULT   514u
#define NETLOG_APP            "modbus-gw"
#define NETLOG_FRAME_MAX      (256u + 64u)   /* one line (LOGBUF_MSG_MAX) + header */

/* Severity of a log line (RFC 5424): 4 warning if it reports a failure,
 * else 6 informational. */
uint8_t netlog_severity(const char *line, uint16_t len);

/* True for lines kept off syslog: the Ethernet driver's frame counters. */
bool netlog_skip(const char *line, uint16_t len);

/* "<PRI>1 - <host> modbus-gw - - - <line>" for one line (its '\n', if any,
 * dropped). Returns the length; the frame is cut to fit `size`. */
int netlog_frame(char *out, size_t size, const char *host, const char *line, uint16_t len);

/* Next line of `buf` starting at *pos (up to and without '\n'); 0 at the end. */
uint16_t netlog_next_line(const char *buf, uint16_t n, uint16_t *pos, const char **line);
