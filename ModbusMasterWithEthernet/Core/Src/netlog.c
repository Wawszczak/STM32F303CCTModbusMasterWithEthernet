/*
 * netlog.c — see netlog.h
 */
#include "netlog.h"
#include <stdio.h>
#include <string.h>

#define FACILITY_LOCAL0  16u

static int has_word(const char *s, uint16_t len, const char *w)
{
    size_t wl = strlen(w);
    for (uint16_t i = 0; i + wl <= len; i++) {
        size_t k = 0;
        while (k < wl) {
            char c = s[i + k];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != w[k]) break;
            k++;
        }
        if (k == wl) return 1;
    }
    return 0;
}

uint8_t netlog_severity(const char *line, uint16_t len)
{
    /* not "timeout" alone: lines that report a failing slave say "(<n> in a row)" */
    static const char *const bad[] = { "fail", "error", "in a row", "overloaded", "silent (",
                                       "lost", "rejected", "dropped", "halting", "crash", "assert" };
    /* the statistics line counts failures ("failed 0") and a slave that
     * answers again reports its past failures: both are good news */
    if (has_word(line, len, "[mb] stats ") || has_word(line, len, "answering again")) return 6u;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        if (has_word(line, len, bad[i])) return 4u;
    return 6u;
}

bool netlog_skip(const char *line, uint16_t len)
{
    /* the driver's frame counters: "[ETH] t=...ms RX#n" / "TX#n ... ok", about
     * one a second; they stay on the UART. A failed send ("FAIL") still goes. */
    return has_word(line, len, "[eth] t=") && !has_word(line, len, "fail");
}

int netlog_frame(char *out, size_t size, const char *host, const char *line, uint16_t len)
{
    if (size == 0u) return 0;
    while (len && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) len--;
    unsigned pri = FACILITY_LOCAL0 * 8u + netlog_severity(line, len);
    int h = snprintf(out, size, "<%u>1 - %s " NETLOG_APP " - - - ", pri,
                     (host && host[0]) ? host : "-");
    if (h < 0) { out[0] = '\0'; return 0; }
    size_t pos = (size_t)h < size ? (size_t)h : size - 1u;
    size_t room = size - 1u - pos;
    size_t n = len < room ? len : room;
    memcpy(out + pos, line, n);
    out[pos + n] = '\0';
    return (int)(pos + n);
}

uint16_t netlog_next_line(const char *buf, uint16_t n, uint16_t *pos, const char **line)
{
    if (*pos >= n) return 0;
    uint16_t start = *pos, i = start;
    while (i < n && buf[i] != '\n') i++;
    *line = buf + start;
    *pos = (uint16_t)(i < n ? i + 1u : i);
    return (uint16_t)(i - start);
}
