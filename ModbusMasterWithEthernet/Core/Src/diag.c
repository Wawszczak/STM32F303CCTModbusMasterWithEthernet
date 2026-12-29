/*
 * diag.c — see diag.h
 */
#include "diag.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *after_prefix(const char *prefix, const char *topic, const char *mid)
{
    size_t pl = strlen(prefix), ml = strlen(mid);
    if (pl == 0u || strncmp(topic, prefix, pl) != 0) return NULL;
    if (strncmp(topic + pl, mid, ml) != 0) return NULL;
    return topic + pl + ml;
}

DiagCmd diag_topic(const char *prefix, const char *topic)
{
    const char *name = after_prefix(prefix, topic, "/cmd/");
    if (name == NULL) return DIAG_NONE;
    if (strcmp(name, "read") == 0) return DIAG_READ;
    if (strcmp(name, "reboot") == 0) return DIAG_REBOOT;
    if (strcmp(name, "update") == 0) return DIAG_UPDATE;
    if (strcmp(name, "write") == 0) return DIAG_WRITE;
    return DIAG_UNKNOWN;
}

void diag_filter(const char *prefix, char *out, size_t size)
{
    snprintf(out, size, "%s/cmd/+", prefix);
}

void diag_reply_topic(const char *prefix, const char *name, char *out, size_t size)
{
    snprintf(out, size, "%s/reply/%s", prefix, name);
}

/* Trim spaces, tabs and line ends that a hand-typed mosquitto_pub may add. */
static void trim(const char **s, uint16_t *len)
{
    while (*len && ((*s)[0] == ' ' || (*s)[0] == '\t')) { (*s)++; (*len)--; }
    while (*len) {
        char c = (*s)[*len - 1u];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        (*len)--;
    }
}

/* One decimal field, spaces around it allowed. Advances *p past it and past
 * the following ',' (if any). False if there is no number or it is too big. */
static bool field(const char **p, const char *end, uint32_t *out)
{
    const char *s = *p;
    while (s < end && *s == ' ') s++;
    uint32_t v = 0;
    const char *d = s;
    while (s < end && *s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > 0xFFFFFu) return false;
        s++;
    }
    if (s == d) return false;
    while (s < end && *s == ' ') s++;
    if (s < end) {
        if (*s != ',') return false;
        s++;
    }
    *out = v;
    *p = s;
    return true;
}

const char *diag_parse_read(const char *s, uint16_t len, DiagRead *r)
{
    trim(&s, &len);
    if (len == 0u) return "empty request, expected slave,fc,address[,count]";
    if (len >= DIAG_PAYLOAD_MAX) return "request too long";
    const char *p = s, *end = s + len;
    uint32_t id, fc, addr, count = 1u;
    if (!field(&p, end, &id) || !field(&p, end, &fc) || !field(&p, end, &addr))
        return "expected slave,fc,address[,count]";
    if (p < end && !field(&p, end, &count)) return "bad count";
    if (p < end || end[-1] == ',') return "expected slave,fc,address[,count]";
    if (id < 1u || id > 247u) return "slave must be 1-247";
    if (fc < 1u || fc > 4u) return "fc must be 1-4 (read functions)";
    if (addr > 0xFFFFu) return "address must be 0-65535";
    uint32_t max = fc <= 2u ? DIAG_MAX_BITS : DIAG_MAX_REGS;
    if (count < 1u || count > max)
        return fc <= 2u ? "count must be 1-64 for fc 1/2" : "count must be 1-16 for fc 3/4";
    if (addr + count - 1u > 0xFFFFu) return "address + count beyond 65535";
    r->id = (uint8_t)id;
    r->function = (uint8_t)fc;
    r->address = (uint16_t)addr;
    r->count = (uint8_t)count;
    r->value = 0;
    return NULL;
}

const char *diag_parse_write(const char *s, uint16_t len, DiagRead *r)
{
    trim(&s, &len);
    if (len == 0u) return "empty request, expected slave,fc,address,value";
    if (len >= DIAG_PAYLOAD_MAX) return "request too long";
    const char *p = s, *end = s + len;
    uint32_t id, fc, addr, v;
    if (!field(&p, end, &id) || !field(&p, end, &fc) || !field(&p, end, &addr))
        return "expected slave,fc,address,value";
    while (p < end && *p == ' ') p++;
    bool neg = p < end && *p == '-';
    if (neg) p++;
    if (!field(&p, end, &v) || p < end || end[-1] == ',')
        return "expected slave,fc,address,value";
    if (id < 1u || id > 247u) return "slave must be 1-247";
    if (fc != 5u && fc != 6u) return "fc must be 5 (coil) or 6 (holding register)";
    if (addr > 0xFFFFu) return "address must be 0-65535";
    if (fc == 5u) {
        if (neg || v > 1u) return "a coil takes 0 or 1";
        v = v ? 0xFF00u : 0u;
    } else if (neg) {
        if (v < 1u || v > 32768u) return "value must be 0-65535 or -32768..-1";
        v = 0x10000u - v;
    } else if (v > 0xFFFFu) {
        return "value must be 0-65535 or -32768..-1";
    }
    r->id = (uint8_t)id;
    r->function = (uint8_t)fc;
    r->address = (uint16_t)addr;
    r->count = 1u;
    r->value = (uint16_t)v;
    return NULL;
}

bool diag_reboot_ok(const char *s, uint16_t len)
{
    trim(&s, &len);
    return len == 6u && memcmp(s, "reboot", 6u) == 0;
}

bool diag_status_offline(const char *s, uint16_t len)
{
    trim(&s, &len);
    return len == 7u && memcmp(s, "offline", 7u) == 0;
}

const char *diag_parse_update(const char *s, uint16_t len, char *out, size_t size)
{
    trim(&s, &len);
    if (len == 0u) return "expected a firmware file name";
    if ((size_t)len + 1u > size) return "file name too long";
    if (len < 4u || memcmp(s + len - 3u, ".fw", 3u) != 0) return "file name must end in .fw";
    if (s[0] == '.') return "file name must not start with a dot";
    for (uint16_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return "file name: only letters, digits, '.', '_' and '-'";
    }
    memcpy(out, s, len);
    out[len] = '\0';
    return NULL;
}

/* snprintf that keeps track of the position and never runs past `size` */
typedef struct { char *buf; size_t size, pos; } Out;

static void put(Out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(Out *o, const char *fmt, ...)
{
    if (o->pos + 1u >= o->size) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->buf + o->pos, o->size - o->pos, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    o->pos += (size_t)n;
    if (o->pos >= o->size) o->pos = o->size - 1u;
}

int diag_format_read(char *out, size_t size, const DiagRead *r, const char *result,
                     uint16_t detail, const uint16_t *values, uint8_t n, uint32_t ms)
{
    Out o = { out, size, 0 };
    out[0] = '\0';
    bool wr = r->function == 5u || r->function == 6u;
    unsigned shown = r->function == 5u ? (r->value ? 1u : 0u) : wr ? r->value : r->count;
    put(&o, "{\"req\":\"%u,%u,%u,%u\",\"result\":\"%s\"", r->id, r->function,
        r->address, shown, result);
    if (strcmp(result, "ok") == 0) {
        if (!wr) {
            put(&o, ",\"values\":[");
            for (uint8_t i = 0; i < n; i++) put(&o, i ? ",%u" : "%u", values[i]);
            put(&o, "]");
        }
    } else if (strcmp(result, "exception") == 0) {
        put(&o, ",\"code\":%u", detail);
    } else {
        put(&o, ",\"bytes\":%u", detail);
    }
    put(&o, ",\"ms\":%lu}", (unsigned long)ms);
    return (int)o.pos;
}

/* Safe inside a JSON string as it is. */
static char json_char(char c)
{
    return (c < ' ' || c > '~' || c == '"' || c == '\\') ? '?' : c;
}

int diag_format_error(char *out, size_t size, const char *payload, uint16_t len,
                      const char *error)
{
    char req[DIAG_PAYLOAD_MAX + 1u];
    uint16_t n = len < DIAG_PAYLOAD_MAX ? len : DIAG_PAYLOAD_MAX;
    for (uint16_t i = 0; i < n; i++) req[i] = json_char(payload[i]);
    req[n] = '\0';
    Out o = { out, size, 0 };
    out[0] = '\0';
    put(&o, "{\"req\":\"%s%s\",\"result\":\"bad request\",\"error\":\"%s\"}",
        req, len > n ? "..." : "", error);
    return (int)o.pos;
}

/* ,"<key>":"<value>" with json_char() applied to the value */
static void put_field(Out *o, const char *key, const char *val)
{
    put(o, ",\"%s\":\"", key);
    for (; val && *val && o->pos + 1u < o->size; val++) {
        o->buf[o->pos++] = json_char(*val);
        o->buf[o->pos] = '\0';
    }
    put(o, "\"");
}

int diag_format_info(char *out, size_t size, const uint8_t mac[6], const char *fw,
                     const char *ip, const char *cfg)
{
    Out o = { out, size, 0 };
    out[0] = '\0';
    put(&o, "{\"mac\":\"%02X-%02X-%02X-%02X-%02X-%02X\"",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    put_field(&o, "fw", fw);
    put_field(&o, "ip", ip);
    put_field(&o, "cfg", cfg);
    put(&o, "}");
    return (int)o.pos;
}

int diag_format_stats(char *out, size_t size, const DiagStats *s)
{
    Out o = { out, size, 0 };
    out[0] = '\0';
    put(&o, "{\"interval\":%lu,\"uptime\":%lu,\"polls\":%lu,\"ok\":%lu,\"timeout\":%lu,"
            "\"uart_err\":%lu,\"bad\":%lu,\"noisy\":%lu,\"missed\":%lu,",
        (unsigned long)s->interval, (unsigned long)s->uptime, (unsigned long)s->polls,
        (unsigned long)s->ok, (unsigned long)s->timeout, (unsigned long)s->uart_err,
        (unsigned long)s->bad, (unsigned long)s->noisy, (unsigned long)s->missed);
    put(&o, "\"writes_ok\":%lu,\"writes_failed\":%lu,\"restored\":%lu,\"restore_held\":%u,\"lines\":%u,\"silent\":%u,"
            "\"stack_free\":%lu,\"heap_free\":%lu,\"heap_min\":%lu}",
        (unsigned long)s->writes_ok, (unsigned long)s->writes_failed,
        (unsigned long)s->restored, (unsigned)s->restore_held, (unsigned)s->lines,
        (unsigned)s->silent, (unsigned long)s->stack_free, (unsigned long)s->heap_free,
        (unsigned long)s->heap_min);
    return (int)o.pos;
}
