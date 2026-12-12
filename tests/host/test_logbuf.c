/*
 * Host tests for Core/Src/logbuf.c (printf log copy for MQTT).
 * Built with LOGBUF_LOCK()/UNLOCK() empty and a settable clock.
 */
#include "test.h"
#include "logbuf.h"

uint32_t logbuf_host_now_ms;

static void w(const char *s) { logbuf_write(s, (uint16_t)strlen(s)); }

/* everything currently readable, as one string */
static const char *drain(void)
{
    static char all[LOGBUF_SIZE * 4];
    char part[LOGBUF_MSG_MAX];
    size_t pos = 0;
    uint16_t n;
    while ((n = logbuf_peek(part, sizeof part)) > 0) {
        memcpy(all + pos, part, n);
        pos += n;
        logbuf_consume(n);
    }
    all[pos] = '\0';
    return all;
}

static void lines_get_uptime_and_lose_cr(void)
{
    drain();
    logbuf_host_now_ms = 12345;
    w("[MB] hello\r\n");
    logbuf_host_now_ms = 2000001;
    w("[NET] a");
    w("b\r\n");
    CHECK(logbuf_has_line());
    CHECK_STR(drain(), "[12.345] [MB] hello\n[2000.001] [NET] ab\n");
    CHECK(!logbuf_has_line());
}

static void unfinished_line_waits(void)
{
    drain();
    logbuf_host_now_ms = 5;
    w("one\ntwo");
    char out[LOGBUF_MSG_MAX];
    uint16_t n = logbuf_peek(out, sizeof out);
    CHECK_EQ(n, 12);                                   /* "[0.005] one\n", not "two" yet */
    w(" three\n");
    CHECK_STR(drain(), "[0.005] one\n[0.005] two three\n");
}

static void peek_is_whole_lines_up_to_max(void)
{
    drain();
    logbuf_host_now_ms = 0;
    w("aaaa\nbbbb\ncccc\n");                           /* "[0.000] " + 5 = 13 each */
    char out[64];
    uint16_t n = logbuf_peek(out, 30);
    CHECK_EQ(n, 26);
    logbuf_consume(n);
    n = logbuf_peek(out, 30);
    CHECK_EQ(n, 13);
    logbuf_consume(n);
    CHECK(!logbuf_has_line());
    /* a line longer than max comes out in pieces */
    w("0123456789012345678901234567890123456789\n");
    n = logbuf_peek(out, 20);
    CHECK_EQ(n, 20);
    logbuf_consume(n);
    CHECK(logbuf_has_line());
    CHECK_STR(drain(), "2345678901234567890123456789\n");
}

static void full_buffer_drops_whole_lines_and_reports(void)
{
    drain();
    logbuf_host_now_ms = 1000;
    char line[100];
    memset(line, 'x', sizeof line);
    line[98] = '\n';
    line[99] = '\0';
    for (int i = 0; i < 40; i++) w(line);   /* 40 * 107 B >> 1024 */
    const char *all = drain();
    /* only complete lines, each "[1.000] " + 98 x + "\n" */
    size_t len = strlen(all);
    CHECK_EQ(len % 107u, 0);
    CHECK(len <= LOGBUF_SIZE);
    CHECK(len >= LOGBUF_SIZE - 107u);
    /* the next line first reports how much was lost */
    logbuf_host_now_ms = 2000;
    w("after\n");
    all = drain();
    unsigned lost = 0;
    CHECK(sscanf(all, "[2.000] [LOG] %u bytes of log lost\n", &lost) == 1);
    CHECK_EQ(lost, (40u - (unsigned)(len / 107u)) * 107u);   /* stamp + text of each dropped line */
    CHECK(strstr(all, "[2.000] after\n") != NULL);
}

static void line_cut_by_full_buffer_is_dropped(void)
{
    drain();
    logbuf_host_now_ms = 0;
    char big[LOGBUF_SIZE];
    memset(big, 'y', sizeof big);
    big[900] = '\n';
    logbuf_write(big, 901);                            /* 909 B */
    w("start of a long line ");                         /* fits */
    logbuf_write(big, 200);                             /* no longer fits: line dropped */
    w("end\n");
    w("still full\n");                                  /* fits, too early to report */
    const char *all = drain();
    CHECK(strncmp(all, "[0.000] yyy", 11) == 0);
    CHECK(strstr(all, "start of") == NULL);
    CHECK(strstr(all, "lost") == NULL);
    CHECK(strstr(all, "[0.000] still full\n") != NULL);
    w("next\n");                                        /* drained: reports the loss first */
    all = drain();
    CHECK(strncmp(all, "[0.000] [LOG] ", 14) == 0);
    CHECK(strstr(all, "bytes of log lost\n[0.000] next\n") != NULL);
}

static void disabled_collects_nothing(void)
{
    drain();
    w("kept\n");
    logbuf_disable();
    CHECK(!logbuf_has_line());
    w("gone\n");
    CHECK(!logbuf_has_line());
    char out[16];
    CHECK_EQ(logbuf_peek(out, sizeof out), 0);
}

int main(void)
{
    RUN(lines_get_uptime_and_lose_cr);
    RUN(unfinished_line_waits);
    RUN(peek_is_whole_lines_up_to_max);
    RUN(full_buffer_drops_whole_lines_and_reports);
    RUN(line_cut_by_full_buffer_is_dropped);
    RUN(disabled_collects_nothing);
    TEST_MAIN_END();
}
