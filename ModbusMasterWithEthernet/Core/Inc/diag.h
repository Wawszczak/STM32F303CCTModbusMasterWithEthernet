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
 *   <prefix>/cmd/reboot   payload "reboot": publishes status "offline" and
 *                         restarts the device, which then fetches its config
 *                         file again (the way to apply a changed config).
 *
 * The log (printf) goes to syslog and optionally <prefix>/log, see netlog.h.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DIAG_MAX_REGS     16u    /* FC3/FC4 */
#define DIAG_MAX_BITS     64u    /* FC1/FC2 */
#define DIAG_PAYLOAD_MAX  32u    /* longest accepted request payload */
#define DIAG_REPLY_MAX   256u    /* longest answer: 64 coils as "0," plus the rest */

typedef enum {
    DIAG_NONE = 0,     /* not <prefix>/cmd/... */
    DIAG_READ,
    DIAG_REBOOT,
    DIAG_UNKNOWN,      /* <prefix>/cmd/<something else> */
} DiagCmd;

typedef struct {
    uint8_t  id;        /* slave address 1-247 */
    uint8_t  function;  /* 1-4 */
    uint8_t  count;     /* registers or bits */
    uint16_t address;
} DiagRead;

/* Which command `topic` is. */
DiagCmd     diag_topic(const char *prefix, const char *topic);
/* "<prefix>/cmd/+" (subscription filter) and "<prefix>/reply/<name>". */
void        diag_filter(const char *prefix, char *out, size_t size);
void        diag_reply_topic(const char *prefix, const char *name, char *out, size_t size);
/* Payload (not NUL-terminated) -> request. NULL if fine, else the reason. */
const char *diag_parse_read(const char *payload, uint16_t len, DiagRead *r);
bool        diag_reboot_ok(const char *payload, uint16_t len);

/* Answer to a read. result: "ok" (values[0..n-1]), "exception" (detail = its
 * code), "timeout" / "bad reply" / "uart error" (detail = bytes received).
 * Returns the length (always < size, truncated JSON if size is too small). */
int diag_format_read(char *out, size_t size, const DiagRead *r, const char *result,
                     uint16_t detail, const uint16_t *values, uint8_t n, uint32_t ms);
/* Answer to a request that could not be parsed; the raw payload is echoed with
 * anything that is not printable ASCII (or a quote / backslash) shown as '?'. */
int diag_format_error(char *out, size_t size, const char *payload, uint16_t len,
                      const char *error);
