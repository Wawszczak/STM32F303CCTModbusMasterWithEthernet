/*
 * Host tests for Core/Src/diag.c (admin commands over MQTT).
 */
#include "test.h"
#include "diag.h"

#define P "modbus/0219002a0001"

static const char *parse(const char *s, DiagRead *r)
{
    return diag_parse_read(s, (uint16_t)strlen(s), r);
}

static void topics(void)
{
    CHECK_EQ(diag_topic(P, P "/cmd/read"), DIAG_READ);
    CHECK_EQ(diag_topic(P, P "/cmd/reboot"), DIAG_REBOOT);
    CHECK_EQ(diag_topic(P, P "/cmd/format"), DIAG_UNKNOWN);
    CHECK_EQ(diag_topic(P, P "/cmd/read/x"), DIAG_UNKNOWN);
    CHECK_EQ(diag_topic(P, P "/101/holding/16/set"), DIAG_NONE);
    CHECK_EQ(diag_topic(P, "other/cmd/read"), DIAG_NONE);
    CHECK_EQ(diag_topic(P, P "x/cmd/read"), DIAG_NONE);
    CHECK_EQ(diag_topic("", "/cmd/read"), DIAG_NONE);
    char t[128];
    diag_filter(P, t, sizeof t);
    CHECK_STR(t, P "/cmd/+");
    diag_reply_topic(P, "read", t, sizeof t);
    CHECK_STR(t, P "/reply/read");
}

static void read_requests(void)
{
    DiagRead r;
    CHECK(parse("108,3,16,4", &r) == NULL);
    CHECK_EQ(r.id, 108); CHECK_EQ(r.function, 3); CHECK_EQ(r.address, 16); CHECK_EQ(r.count, 4);
    CHECK(parse(" 102 , 1 , 816 \r\n", &r) == NULL);          /* count defaults to 1 */
    CHECK_EQ(r.id, 102); CHECK_EQ(r.function, 1); CHECK_EQ(r.address, 816); CHECK_EQ(r.count, 1);
    CHECK(parse("1,2,0,64", &r) == NULL);
    CHECK(parse("247,4,65535,1", &r) == NULL);
    CHECK(parse("1,3,0,16", &r) == NULL);
}

static void bad_read_requests(void)
{
    DiagRead r = { 0 };
    CHECK(parse("", &r) != NULL);
    CHECK(parse("   ", &r) != NULL);
    CHECK(parse("108,3", &r) != NULL);
    CHECK(parse("108,3,16,", &r) != NULL);
    CHECK(parse("108,3,16,4,", &r) != NULL);
    CHECK(parse("108,3,16,4,5", &r) != NULL);
    CHECK(parse("108;3;16", &r) != NULL);
    CHECK(parse("0,3,16", &r) != NULL);
    CHECK(parse("248,3,16", &r) != NULL);
    CHECK(parse("108,5,16", &r) != NULL);                      /* writes are not diag reads */
    CHECK(parse("108,0,16", &r) != NULL);
    CHECK(parse("108,3,65536", &r) != NULL);
    CHECK(parse("108,3,0,17", &r) != NULL);
    CHECK(parse("108,1,0,65", &r) != NULL);
    CHECK(parse("108,3,0,0", &r) != NULL);
    CHECK(parse("108,3,65535,2", &r) != NULL);
    CHECK(parse("-1,3,0", &r) != NULL);
    CHECK(parse("108,3,0x10", &r) != NULL);
    CHECK(parse("99999999999,3,0", &r) != NULL);
    CHECK(parse("1,3,0,1                                ", &r) == NULL);  /* trailing spaces trimmed */
    CHECK(parse("1,3,0,0000000000000000000000000000000000000000000001", &r) != NULL);  /* too long */
    CHECK_EQ(r.id, 1);                                          /* untouched by failures */
}

static void reboot_payload(void)
{
    CHECK(diag_reboot_ok("reboot", 6));
    CHECK(diag_reboot_ok(" reboot\n", 8));
    CHECK(!diag_reboot_ok("1", 1));
    CHECK(!diag_reboot_ok("REBOOT", 6));
    CHECK(!diag_reboot_ok("reboot now", 10));
    CHECK(!diag_reboot_ok("", 0));
}

static void read_answers(void)
{
    char out[DIAG_REPLY_MAX];
    DiagRead r = { .id = 108, .function = 3, .address = 16, .count = 4 };
    uint16_t v[DIAG_MAX_BITS] = { 1, 0, 65535, 7 };
    diag_format_read(out, sizeof out, &r, "ok", 0, v, 4, 12);
    CHECK_STR(out, "{\"req\":\"108,3,16,4\",\"result\":\"ok\",\"values\":[1,0,65535,7],\"ms\":12}");
    diag_format_read(out, sizeof out, &r, "timeout", 0, NULL, 0, 54);
    CHECK_STR(out, "{\"req\":\"108,3,16,4\",\"result\":\"timeout\",\"bytes\":0,\"ms\":54}");
    diag_format_read(out, sizeof out, &r, "exception", 2, NULL, 0, 9);
    CHECK_STR(out, "{\"req\":\"108,3,16,4\",\"result\":\"exception\",\"code\":2,\"ms\":9}");

    /* the longest answer fits: 64 coils */
    DiagRead c = { .id = 247, .function = 1, .address = 65000, .count = 64 };
    for (int i = 0; i < 64; i++) v[i] = (uint16_t)(i & 1);
    int n = diag_format_read(out, sizeof out, &c, "ok", 0, v, 64, 4294967);
    CHECK((size_t)n < sizeof out - 1u);
    CHECK(strstr(out, ",1],\"ms\":4294967}") != NULL);
    /* and so do 16 registers of 65535 */
    DiagRead h = { .id = 247, .function = 4, .address = 65000, .count = 16 };
    for (int i = 0; i < 16; i++) v[i] = 65535;
    n = diag_format_read(out, sizeof out, &h, "ok", 0, v, 16, 4294967);
    CHECK((size_t)n < sizeof out - 1u);
    CHECK(out[n - 1] == '}');

    /* a buffer too small: cut, still terminated */
    char small[20];
    n = diag_format_read(small, sizeof small, &r, "ok", 0, v, 4, 1);
    CHECK_EQ(n, (int)strlen(small));
    CHECK((size_t)n < sizeof small);
}

static void error_answers(void)
{
    char out[DIAG_REPLY_MAX];
    diag_format_error(out, sizeof out, "108,9,1", 7, "fc must be 1-4 (read functions)");
    CHECK_STR(out, "{\"req\":\"108,9,1\",\"result\":\"bad request\",\"error\":\"fc must be 1-4 (read functions)\"}");
    diag_format_error(out, sizeof out, "a\"b\\c\n", 6, "x");
    CHECK_STR(out, "{\"req\":\"a?b?c?\",\"result\":\"bad request\",\"error\":\"x\"}");
    const char *longp = "012345678901234567890123456789012345678901234567890123456789";
    diag_format_error(out, sizeof out, longp, 60, "request too long");
    CHECK(strstr(out, "\"req\":\"012345678901234567890123456789012345678901234567...\"") != NULL);
}

static const char *wparse(const char *s, DiagRead *r)
{
    return diag_parse_write(s, (uint16_t)strlen(s), r);
}

static void write_requests(void)
{
    DiagRead r;
    CHECK_EQ(diag_topic(P, P "/cmd/write"), DIAG_WRITE);
    CHECK(wparse("1,6,256,108", &r) == NULL);
    CHECK_EQ(r.id, 1); CHECK_EQ(r.function, 6); CHECK_EQ(r.address, 256); CHECK_EQ(r.value, 108);
    CHECK(wparse(" 108 , 5 , 0 , 1 \r\n", &r) == NULL);
    CHECK_EQ(r.function, 5); CHECK_EQ(r.value, 0xFF00);
    CHECK(wparse("108,5,3,0", &r) == NULL);
    CHECK_EQ(r.value, 0);
    CHECK(wparse("1,6,0,65535", &r) == NULL);
    CHECK_EQ(r.value, 65535);
    CHECK(wparse("1,6,0,-1", &r) == NULL);
    CHECK_EQ(r.value, 65535);
    CHECK(wparse("1,6,0,-32768", &r) == NULL);
    CHECK_EQ(r.value, 0x8000);
    const char *bad[] = { "", "1,6,256", "1,6,256,", "1,6,256,1,2", "1,3,256,1", "1,4,0,1",
                          "0,6,0,1", "248,6,0,1", "1,6,65536,1", "1,6,0,65536", "1,6,0,-32769",
                          "1,6,0,-0", "1,5,0,2", "1,5,0,-1", "1;6;0;1", "1,6,0,x" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(wparse(bad[i], &r) != NULL);
}

static void write_answers(void)
{
    char out[DIAG_REPLY_MAX];
    DiagRead r = { .id = 1, .function = 6, .address = 256, .count = 1, .value = 108 };
    diag_format_read(out, sizeof out, &r, "ok", 0, NULL, 0, 9);
    CHECK_STR(out, "{\"req\":\"1,6,256,108\",\"result\":\"ok\",\"ms\":9}");
    r.function = 5; r.address = 0; r.value = 0xFF00;
    diag_format_read(out, sizeof out, &r, "exception", 2, NULL, 0, 7);
    CHECK_STR(out, "{\"req\":\"1,5,0,1\",\"result\":\"exception\",\"code\":2,\"ms\":7}");
}

static void update_payload(void)
{
    char f[DIAG_PAYLOAD_MAX];
    CHECK(diag_topic("modbus/x", "modbus/x/cmd/update") == DIAG_UPDATE);
    CHECK(diag_parse_update(" gw-v1.3_rc1.fw\r\n", 17, f, sizeof f) == NULL);
    CHECK_STR(f, "gw-v1.3_rc1.fw");
    const char *bad[] = { "", "gw.bin", ".fw", "../x.fw", "a b.fw", "x/y.fw", ".hidden.fw",
                          "0123456789012345678901234567890123456789012345.fw" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(diag_parse_update(bad[i], (uint16_t)strlen(bad[i]), f, sizeof f) != NULL);
}

static void status_payload(void)
{
    CHECK(diag_status_offline("offline", 7));
    CHECK(diag_status_offline(" offline\r\n", 10));
    CHECK(!diag_status_offline("online", 6));
    CHECK(!diag_status_offline("offline2", 8));
    CHECK(!diag_status_offline("", 0));
    /* our status topic is not an admin command */
    CHECK(diag_topic("modbus/F2", "modbus/F2/status") == DIAG_NONE);
}

static void info_payload(void)
{
    char out[DIAG_INFO_MAX];
    const uint8_t mac[6] = { 0x02, 0x2B, 0x00, 0x24, 0x00, 0x03 };
    int n = diag_format_info(out, sizeof out, mac, "v1.3-2-gabc", "192.0.2.50",
                             "02-2B-00-24-00-03.cfg");
    CHECK_STR(out, "{\"mac\":\"02-2B-00-24-00-03\",\"fw\":\"v1.3-2-gabc\","
                   "\"ip\":\"192.0.2.50\",\"cfg\":\"02-2B-00-24-00-03.cfg\"}");
    CHECK_EQ(n, (int)strlen(out));
    /* quotes, backslashes and control characters cannot break the JSON */
    diag_format_info(out, sizeof out, mac, "a\"b\\c\n", "", NULL);
    CHECK_STR(out, "{\"mac\":\"02-2B-00-24-00-03\",\"fw\":\"a?b?c?\",\"ip\":\"\",\"cfg\":\"\"}");
    /* longest fields fit */
    char fw[44], cfg[64];
    memset(fw, 'v', sizeof fw - 1); fw[sizeof fw - 1] = '\0';
    memset(cfg, 'c', sizeof cfg - 1); cfg[sizeof cfg - 1] = '\0';
    n = diag_format_info(out, sizeof out, mac, fw, "255.255.255.255", cfg);
    CHECK(n < (int)sizeof out - 1);
    CHECK(out[n - 1] == '}');
    /* too small a buffer: cut, still terminated */
    char small[20];
    n = diag_format_info(small, sizeof small, mac, fw, "1.2.3.4", cfg);
    CHECK_EQ(n, (int)strlen(small));
    CHECK(n < (int)sizeof small);
}

static void stats_payload(void)
{
    char out[DIAG_STATS_MAX];
    DiagStats s = { .interval = 60, .uptime = 3600, .polls = 3000, .ok = 2998, .timeout = 2,
                    .uart_err = 0, .bad = 0, .noisy = 7, .missed = 0, .writes_ok = 1, .writes_failed = 0, .restored = 4, .restore_held = 2,
                    .stack_free = 608, .heap_free = 1120, .heap_min = 912, .lines = 5, .silent = 0 };
    int n = diag_format_stats(out, sizeof out, &s);
    CHECK_STR(out, "{\"interval\":60,\"uptime\":3600,\"polls\":3000,\"ok\":2998,\"timeout\":2,"
                   "\"uart_err\":0,\"bad\":0,\"noisy\":7,\"missed\":0,\"writes_ok\":1,\"writes_failed\":0,\"restored\":4,\"restore_held\":2,"
                   "\"lines\":5,\"silent\":0,\"stack_free\":608,\"heap_free\":1120,\"heap_min\":912}");
    CHECK_EQ(n, (int)strlen(out));
    /* every number at its largest still fits, whole */
    memset(&s, 0xFF, sizeof s);
    n = diag_format_stats(out, sizeof out, &s);
    CHECK(n < (int)sizeof out);
    CHECK_EQ(n, 368);
    CHECK(out[n - 1] == '}');
    CHECK(strstr(out, "\"heap_min\":4294967295}") != NULL);
    CHECK(strstr(out, "\"lines\":65535,\"silent\":65535,") != NULL);
    /* too small a buffer: cut, still terminated */
    char small[30];
    n = diag_format_stats(small, sizeof small, &s);
    CHECK_EQ(n, (int)strlen(small));
    CHECK(n < (int)sizeof small);
}

int main(void)
{
    RUN(status_payload);
    RUN(info_payload);
    RUN(stats_payload);
    RUN(topics);
    RUN(read_requests);
    RUN(bad_read_requests);
    RUN(reboot_payload);
    RUN(update_payload);
    RUN(write_requests);
    RUN(write_answers);
    RUN(read_answers);
    RUN(error_answers);
    TEST_MAIN_END();
}
