/*
 * logbuf.c — see logbuf.h
 */
#include "logbuf.h"
#include "ccmram.h"

#ifndef LOGBUF_LOCK
#include "stm32f3xx_hal.h"
/* PRIMASK, not taskENTER_CRITICAL: printf runs before the scheduler starts
 * too (a FreeRTOS critical section there leaves interrupts off) and maybe
 * from an interrupt. Held for a copy of one printf call, a few microseconds. */
#define LOGBUF_LOCK()    uint32_t _pm = __get_PRIMASK(); __disable_irq()
#define LOGBUF_UNLOCK()  __set_PRIMASK(_pm)
#define LOGBUF_NOW_MS()  HAL_GetTick()
#else
extern uint32_t logbuf_host_now_ms;   /* host tests */
#define LOGBUF_NOW_MS()  logbuf_host_now_ms
#endif

static char     s_buf[LOGBUF_SIZE] CCM_BSS;   /* the main RAM is nearly full */
static uint16_t s_head;            /* next byte written */
static uint16_t s_used;
static uint16_t s_lines;           /* complete lines held */
static uint32_t s_lost;            /* bytes dropped since the last report */
static bool     s_line_start = true;
static bool     s_off;
static uint16_t s_pending_len;     /* line being assembled from several writes */

/* "[<s>.<ms>] " -- by hand: snprintf is slow for code that runs with
 * interrupts off (USART1 receives a Modbus byte every 87 us at 115200). */
static uint16_t stamp_into(char *o, uint32_t ms)
{
    char d[10];
    uint16_t n = 0, k = 0;
    uint32_t s = ms / 1000u;
    do { d[k++] = (char)('0' + s % 10u); s /= 10u; } while (s);
    o[n++] = '[';
    while (k) o[n++] = d[--k];
    o[n++] = '.';
    o[n++] = (char)('0' + (ms / 100u) % 10u);
    o[n++] = (char)('0' + (ms / 10u) % 10u);
    o[n++] = (char)('0' + ms % 10u);
    o[n++] = ']';
    o[n++] = ' ';
    return n;
}

static uint16_t lost_into(char *o, uint32_t ms, uint32_t lost)
{
    static const char txt[] = "[LOG] ";
    static const char tail_txt[] = " bytes of log lost\n";
    uint16_t n = stamp_into(o, ms);
    for (uint16_t i = 0; txt[i]; i++) o[n++] = txt[i];
    char d[10];
    uint16_t k = 0;
    do { d[k++] = (char)('0' + lost % 10u); lost /= 10u; } while (lost);
    while (k) o[n++] = d[--k];
    for (uint16_t i = 0; tail_txt[i]; i++) o[n++] = tail_txt[i];
    return n;
}

static uint16_t tail(void)
{
    return (uint16_t)((s_head + LOGBUF_SIZE - s_used) % LOGBUF_SIZE);
}

static void put_byte(char c)
{
    s_buf[s_head] = c;
    s_head = (uint16_t)((s_head + 1u) % LOGBUF_SIZE);
    s_used++;
}

static void put_str(const char *s, uint16_t n)
{
    for (uint16_t i = 0; i < n; i++) put_byte(s[i]);
}

/* The bytes of an unfinished line that did not fit: take them back out. */
static void drop_pending(void)
{
    s_head = (uint16_t)((s_head + LOGBUF_SIZE - s_pending_len) % LOGBUF_SIZE);
    s_used = (uint16_t)(s_used - s_pending_len);
    s_lost += s_pending_len;
    s_pending_len = 0;
}

void logbuf_write(const char *s, uint16_t len)
{
    char stamp[64];
    LOGBUF_LOCK();
    if (s_off) { LOGBUF_UNLOCK(); return; }
    for (uint16_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '\r') continue;
        if (s_line_start) {
            uint32_t ms = LOGBUF_NOW_MS();
            uint16_t n = 0;
            if (s_lost) n = lost_into(stamp, ms, s_lost);
            uint16_t room = (uint16_t)(LOGBUF_SIZE - s_used);
            /* only once the reader has made real room: not squeezed between
             * the last lines of the same burst */
            if (n > 0u && n + LOGBUF_MSG_MAX / 2u <= room) {
                put_str(stamp, n);
                s_lines++;
                s_lost = 0;
            }
            n = stamp_into(stamp, ms);
            room = (uint16_t)(LOGBUF_SIZE - s_used);
            s_line_start = false;
            s_pending_len = 0;
            if (n + 1u > room) {
                s_lost += n;                  /* counted like a line dropped later */
                s_pending_len = 0xFFFFu;      /* this line is lost: skip it */
            } else {
                put_str(stamp, n);
                s_pending_len = n;
            }
        }
        if (s_pending_len == 0xFFFFu) {       /* skipping a lost line */
            s_lost++;
            if (c == '\n') { s_line_start = true; s_pending_len = 0; }
            continue;
        }
        if (s_used >= LOGBUF_SIZE || (c != '\n' && s_used + 1u >= LOGBUF_SIZE)) {
            /* full: drop the whole line, keep only complete ones */
            drop_pending();
            s_lost++;
            if (c == '\n') s_line_start = true;
            else           s_pending_len = 0xFFFFu;
            continue;
        }
        put_byte(c);
        s_pending_len++;
        if (c == '\n') { s_lines++; s_line_start = true; s_pending_len = 0; }
    }
    LOGBUF_UNLOCK();
}

void logbuf_disable(void)
{
    LOGBUF_LOCK();
    s_off = true;
    s_head = s_used = s_lines = s_pending_len = 0;
    s_lost = 0;
    s_line_start = true;
    LOGBUF_UNLOCK();
}

bool logbuf_has_line(void)
{
    return s_lines != 0u;
}

uint16_t logbuf_peek(char *out, uint16_t max)
{
    uint16_t n = 0, last_nl = 0;
    LOGBUF_LOCK();
    if (s_lines != 0u) {
        /* only the complete lines: an unfinished one sits at the end */
        uint16_t avail = (uint16_t)(s_used - (s_pending_len == 0xFFFFu ? 0u : s_pending_len));
        uint16_t t = tail();
        for (; n < avail && n < max; n++) {
            char c = s_buf[(t + n) % LOGBUF_SIZE];
            out[n] = c;
            if (c == '\n') last_nl = (uint16_t)(n + 1u);
        }
        if (last_nl) n = last_nl;              /* else one line longer than max: its start */
    } else {
        n = 0;
    }
    LOGBUF_UNLOCK();
    return n;
}

void logbuf_consume(uint16_t n)
{
    LOGBUF_LOCK();
    if (n > s_used) n = s_used;
    uint16_t t = tail();
    for (uint16_t i = 0; i < n; i++)
        if (s_buf[(t + i) % LOGBUF_SIZE] == '\n' && s_lines) s_lines--;
    s_used = (uint16_t)(s_used - n);
    LOGBUF_UNLOCK();
}
