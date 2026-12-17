/*
 * Host tests for Core/Src/netlog.c (syslog frames).
 */
#include "test.h"
#include "netlog.h"

static const char *frame(const char *line)
{
    static char out[NETLOG_FRAME_MAX];
    netlog_frame(out, sizeof out, "stm32-0219002A0001", line, (uint16_t)strlen(line));
    return out;
}

static void rfc5424_frame(void)
{
    CHECK_STR(frame("[12.345] [MB] polling 46 slave line(s)\n"),
              "<134>1 - stm32-0219002A0001 modbus-gw - - - [12.345] [MB] polling 46 slave line(s)");
    CHECK_STR(frame("[1.000] [MB] Slave 108 timeout (1 in a row)\n"),
              "<132>1 - stm32-0219002A0001 modbus-gw - - - [1.000] [MB] Slave 108 timeout (1 in a row)");
    char out[64];
    netlog_frame(out, sizeof out, "", "x\r\n", 3);
    CHECK_STR(out, "<134>1 - - modbus-gw - - - x");
}

static void severity(void)
{
    const char *warn[] = { "TFTP fetch FAILED", "Config parse failed", "usart error",
                           "Slave 108 timeout (1 in a row)", "Bus overloaded", "3 bytes of log lost",
                           "Command rejected", "Read dropped", "Halting.",
                           "[BOOT] Crash E1 pc 0x08001234", "[LWIP] Assert at 0x08001234" };
    for (size_t i = 0; i < sizeof warn / sizeof warn[0]; i++)
        CHECK_EQ(netlog_severity(warn[i], (uint16_t)strlen(warn[i])), 4);
    const char *info[] = { "[MB] Stats 60 s: 30 polls/s (ok 300, timeout 4, uart err 0, bad 0), slots missed 0, writes ok 0 failed 0, silent lines 8", "Connected", "" };
    for (size_t i = 0; i < 3; i++)
        CHECK_EQ(netlog_severity(info[i], (uint16_t)strlen(info[i])), 6);
}

static void long_line_is_cut(void)
{
    char line[400];
    memset(line, 'a', sizeof line);
    char out[NETLOG_FRAME_MAX];
    int n = netlog_frame(out, sizeof out, "h", line, sizeof line);
    CHECK_EQ(n, (int)sizeof out - 1);
    CHECK_EQ(strlen(out), sizeof out - 1);
    char tiny[8];
    n = netlog_frame(tiny, sizeof tiny, "h", "abc", 3);
    CHECK_EQ(n, 7);
    CHECK_STR(tiny, "<134>1 ");
}

static void lines_of_a_chunk(void)
{
    const char *buf = "[1.0] a\n[2.0] bb\n\n[3.0] c\n";
    uint16_t pos = 0, n;
    const char *l;
    const char *want[] = { "[1.0] a", "[2.0] bb", "", "[3.0] c" };
    int k = 0;
    while ((n = netlog_next_line(buf, (uint16_t)strlen(buf), &pos, &l)) > 0 || pos < strlen(buf)) {
        CHECK(k < 4);
        if (k < 4) { CHECK_EQ(n, strlen(want[k])); CHECK(strncmp(l, want[k], n) == 0); }
        k++;
        if (k > 10) break;
    }
    CHECK_EQ(k, 4);
}

static void eth_counters_skipped(void)
{
    const char *skip[] = { "[6.476] [ETH] t=6469ms TX#20 119 B ok",
                           "[32.050] [ETH] t=32043ms RX#100 60 B" };
    const char *keep[] = { "[6.476] [ETH] t=6469ms TX#20 119 B FAIL",
                           "[1.000] [ETH] Link up",
                           "[2.000] [MB] Slave 108 timeout (1 in a row)" };
    for (size_t i = 0; i < 2; i++) CHECK(netlog_skip(skip[i], (uint16_t)strlen(skip[i])));
    for (size_t i = 0; i < 3; i++) CHECK(!netlog_skip(keep[i], (uint16_t)strlen(keep[i])));
    const char *back = "[51.837] [MB] Slave 103 answering again after 1 failures";
    CHECK_EQ(netlog_severity(back, (uint16_t)strlen(back)), 6);
}

int main(void)
{
    RUN(eth_counters_skipped);
    RUN(rfc5424_frame);
    RUN(severity);
    RUN(long_line_is_cut);
    RUN(lines_of_a_chunk);
    TEST_MAIN_END();
}
