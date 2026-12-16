/*
 * logbuf.h — keeps a copy of the printf log for the network (netlog.h:
 *            syslog, and <prefix>/log with mqtt_log=1).
 *
 * Everything printf writes to USART2 is also appended here (syscalls.c
 * _write), each line prefixed with the uptime in seconds, "[123.456] ", and
 * without '\r'. The network task sends whole lines. Lines that do not fit
 * (no network yet, a burst at boot) are dropped whole and counted; once there
 * is room again a line "[LOG] <n> bytes of log lost" says so. Turned off when
 * there is neither a syslog server nor mqtt_log=1.
 *
 * Writers: any task or interrupt. Reader: the tcpip thread.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* In CCM (logbuf.c). The lines printed at boot wait here until DHCP has named
 * the syslog server and ARP has found it, ~6 s after reset; right then the
 * config and the slave list come in a burst. 1 KB lost 200-400 B of it. */
#define LOGBUF_SIZE   2048u
#define LOGBUF_MSG_MAX 256u   /* longest MQTT message (whole lines up to this) */

void     logbuf_write(const char *s, uint16_t len);
/* Stop collecting and forget what was collected (mqtt_log=0). */
void     logbuf_disable(void);
/* Copy whole lines, at most `max` bytes (a single longer line: its first
 * `max` bytes), without removing them. 0 = no complete line yet. */
uint16_t logbuf_peek(char *out, uint16_t max);
/* Remove `n` bytes, after logbuf_peek() returned at least that many. */
void     logbuf_consume(uint16_t n);
bool     logbuf_has_line(void);
