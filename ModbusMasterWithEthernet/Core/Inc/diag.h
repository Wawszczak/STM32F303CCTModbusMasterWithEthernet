/*
 * diag.h — administrator commands over MQTT (pure logic, host-tested).
 *
 * Requests go to <prefix>/cmd/<name>, answers come back on
 * <prefix>/reply/<name> (QoS 1, not retained). Like the "/set" writes, a
 * retained command is ignored: it would run again on every reconnect.
 *
 *   <prefix>/cmd/read     payload "<slave>,<fc>,<address>[,<count>]"
 *                         reads any register of any slave on the bus, whether
 *                         a slave= line reads it or not; fc 1-4 (read only),
 *                         count 1-DIAG_MAX_REGS registers or 1-DIAG_MAX_BITS
 *                         coils / discrete inputs (default 1). The answer is
 *                         JSON on <prefix>/reply/read, e.g.
 *                           {"req":"108,3,16,4","result":"ok","values":[1,0,0,0],"ms":12}
 *                           {"req":"108,3,16,4","result":"timeout","bytes":0,"ms":54}
 *                           {"req":"108,3,99,1","result":"exception","code":2,"ms":9}
 *                           {"req":"108,9,1","result":"bad request","error":"..."}
 *                         One request at a time: a second one sent before the
 *                         answer to the first is dropped (and logged).
 *   <prefix>/cmd/write    payload "<slave>,<fc>,<address>,<value>"
 *                         writes any register or coil of any slave, whether a
 *                         slave= line reads it or not (setting up a device:
 *                         address, baud rate...). fc 5 (coil, value 0 or 1) or
 *                         6 (holding register, 0-65535 or -32768..-1 as int16).
 *                         One attempt, no retry. The answer on <prefix>/reply/write:
 *                           {"req":"1,6,256,108","result":"ok","ms":9}
 *                           {"req":"1,6,999,1","result":"exception","code":2,"ms":9}
 *                         Shares the one-at-a-time slot with cmd/read.
 *   <prefix>/cmd/reboot   payload "reboot": publishes status "offline" and
 *                         restarts the device, which then fetches its config
 *                         file again (the way to apply a changed config).
 *   <prefix>/cmd/update   payload "<file>.fw": fetches that firmware file from
 *                         the TFTP server (the one the config comes from),
 *                         writes it into the download area, checks it and
 *                         reboots into the bootloader, which installs it
 *                         (fw_image.h). Polling goes on during the download.
 *                         The answer, before the reboot, on <prefix>/reply/update:
 *                           {"file":"gw-v1.3.fw","result":"ok","version":"v1.3","bytes":105840,"ms":3120}
 *                           {"file":"gw-v1.3.fw","result":"error","error":"image CRC mismatch ..."}
 *
 * Also on the broker, retained, published after every connect:
 *   <prefix>/status       "online" / "offline" (LWT). We subscribe to it: an
 *                         "offline" that arrives while we are connected is the
 *                         late LWT of a device that served this prefix before
 *                         (or of our own previous connection), so we answer
 *                         with "online" at once (diag_status_offline).
 *   <prefix>/info         which device serves the prefix, e.g.
 *                           {"mac":"02-2B-00-24-00-03","fw":"v1.3","ip":"10.0.0.7","cfg":"02-2B-00-24-00-03.cfg"}
 *                         fw: version from the .fw header, or "not from an
 *                         update (ST-LINK)".
 *   <prefix>/stats        the bus report of the last stats_interval_s seconds
 *                         (the "[MB] Stats" log line), every stats_interval_s, e.g.
 *                           {"interval":60,"uptime":3600,"polls":3000,"ok":2998,
 *                            "timeout":2,"uart_err":0,"bad":0,"noisy":0,"missed":0,
 *                            "writes_ok":1,"writes_failed":0,"restored":0,"restore_held":0,"lines":5,"silent":0,
 *                            "stack_free":608,"heap_free":1120,"heap_min":912}
 *                         counts are for the interval; restored: outputs written
 *                         back after a module lost them (restore.h), not in
 *                         writes_ok; restore_held: lines where it gave up
 *                         restoring, now; uptime in s; stack_free:
 *                         lowest free stack of the Modbus task since boot (B);
 *                         heap: FreeRTOS heap free now / lowest since boot (B).
 *
 * The log (printf) goes to syslog and optionally <prefix>/log, see netlog.h.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DIAG_MAX_REGS     16u    /* FC3/FC4 */
#define DIAG_MAX_BITS     64u    /* FC1/FC2 */
#define DIAG_PAYLOAD_MAX  48u    /* longest accepted request payload (+1) */
#define DIAG_REPLY_MAX   256u    /* longest answer: 64 coils as "0," plus the rest */
#define DIAG_INFO_MAX    192u    /* <prefix>/info: 43 B version + 63 B file name + the rest */
#define DIAG_STATS_MAX   376u    /* <prefix>/stats: every number at its largest is 368 B */

typedef enum {
    DIAG_NONE = 0,     /* not <prefix>/cmd/... */
    DIAG_READ,
    DIAG_REBOOT,
    DIAG_UPDATE,
    DIAG_WRITE,
    DIAG_UNKNOWN,      /* <prefix>/cmd/<something else> */
} DiagCmd;

/* A diagnostic request: a read (function 1-4) or a write (5 or 6). */
typedef struct {
    uint8_t  id;        /* slave address 1-247 */
    uint8_t  function;  /* 1-4 read, 5 coil write, 6 register write */
    uint8_t  count;     /* registers or bits (reads; 1 for writes) */
    uint16_t address;
    uint16_t value;     /* writes: register value, or 0xFF00 / 0 for a coil */
} DiagRead;

/* One bus report (<prefix>/stats). Counts are for the last `interval` s. */
typedef struct {
    uint32_t interval, uptime, polls, ok, timeout, uart_err, bad, missed;
    uint32_t noisy;     /* replies with the USART noise flag, good or bad */
    uint32_t restored;  /* corrective writes the modules confirmed (restore.h) */
    uint32_t writes_ok, writes_failed, stack_free, heap_free, heap_min;
    uint16_t lines, silent;
    uint16_t restore_held;   /* lines the gateway stopped restoring */
} DiagStats;

/* Which command `topic` is. */
DiagCmd     diag_topic(const char *prefix, const char *topic);
/* "<prefix>/cmd/+" (subscription filter) and "<prefix>/reply/<name>". */
void        diag_filter(const char *prefix, char *out, size_t size);
void        diag_reply_topic(const char *prefix, const char *name, char *out, size_t size);
/* Payload (not NUL-terminated) -> request. NULL if fine, else the reason. */
const char *diag_parse_read(const char *payload, uint16_t len, DiagRead *r);
/* "<slave>,<fc>,<address>,<value>", fc 5 or 6. NULL if fine, else the reason. */
const char *diag_parse_write(const char *payload, uint16_t len, DiagRead *r);
bool        diag_reboot_ok(const char *payload, uint16_t len);
/* <prefix>/status payload is "offline". */
bool        diag_status_offline(const char *payload, uint16_t len);
/* Firmware file name: [A-Za-z0-9._-], ends in ".fw", no leading dot, shorter
 * than DIAG_PAYLOAD_MAX. Copied NUL-terminated into out. NULL if fine. */
const char *diag_parse_update(const char *payload, uint16_t len, char *out, size_t size);

/* Answer to a read or a write (r->function 5/6: no values). result: "ok" (values[0..n-1]), "exception" (detail = its
 * code), "timeout" / "bad reply" / "uart error" (detail = bytes received).
 * Returns the length (always < size, truncated JSON if size is too small). */
int diag_format_read(char *out, size_t size, const DiagRead *r, const char *result,
                     uint16_t detail, const uint16_t *values, uint8_t n, uint32_t ms);
/* Answer to a request that could not be parsed; the raw payload is echoed with
 * anything that is not printable ASCII (or a quote / backslash) shown as '?'. */
int diag_format_error(char *out, size_t size, const char *payload, uint16_t len,
                      const char *error);
/* <prefix>/info payload. A quote, backslash or non-printable character in fw,
 * ip or cfg is shown as '?'. Returns the length (always < size). */
int diag_format_info(char *out, size_t size, const uint8_t mac[6], const char *fw,
                     const char *ip, const char *cfg);
/* <prefix>/stats payload. Returns the length (always < size). */
int diag_format_stats(char *out, size_t size, const DiagStats *s);
