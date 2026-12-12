/*
 * Host tests for Core/Src/dhcp_options.c (DHCP option 66/67 capture hook).
 */
#include "test.h"
#include "dhcp_options.h"
#include "lwip/pbuf.h"

#define DHCP_OFFER 2
#define DHCP_ACK   5
#define DHCP_NAK   6

/* Single-segment pbuf, copy semantics identical to lwIP for that case. */
u16_t pbuf_copy_partial(const struct pbuf *p, void *dst, u16_t len, u16_t offset)
{
    if (offset >= p->len) return 0;
    if (len > p->len - offset) len = (u16_t)(p->len - offset);
    memcpy(dst, (const uint8_t *)p->payload + offset, len);
    return len;
}

static void opt(uint8_t msg_type, uint8_t code, const char *val)
{
    uint8_t buf[300];
    memset(buf, 0xEE, sizeof buf);
    size_t n = strlen(val);
    buf[10] = code; buf[11] = (uint8_t)n;
    memcpy(buf + 12, val, n);
    struct pbuf p = { NULL, buf, sizeof buf, sizeof buf };
    dhcp_option_hook(NULL, NULL, 0, NULL, msg_type, code, (uint8_t)n, &p, 12);
}

static void nothing_seen_returns_null(void)
{
    CHECK(dhcp_get_tftp_server() == NULL);
    CHECK(dhcp_get_bootfile() == NULL);
}

static void nak_and_other_options_ignored(void)
{
    opt(DHCP_NAK, 66, "6.6.6.6");
    opt(DHCP_OFFER, 12, "hostname");
    CHECK(dhcp_get_tftp_server() == NULL);
}

static void option66_from_offer(void)
{
    opt(DHCP_OFFER, 66, "192.168.77.1");
    CHECK_STR(dhcp_get_tftp_server(), "192.168.77.1");
}

static void option67_from_ack_overrides(void)
{
    opt(DHCP_ACK, 67, "cfg/0219002A0001.cfg");
    CHECK_STR(dhcp_get_bootfile(), "cfg/0219002A0001.cfg");
    opt(DHCP_ACK, 66, "10.0.0.9");
    CHECK_STR(dhcp_get_tftp_server(), "10.0.0.9");
}

static void long_value_truncated_and_terminated(void)
{
    char v[201];
    memset(v, 'x', 200); v[200] = 0;
    opt(DHCP_ACK, 67, v);
    CHECK_EQ(strlen(dhcp_get_bootfile()), 63);
}

static void log_server_option_7(void)
{
    CHECK(dhcp_get_log_server() == NULL);
    uint8_t buf[32] = { 0 };
    const uint8_t v[] = { 192, 0, 2, 21, 192, 168, 1, 1 };   /* two servers: first wins */
    memcpy(buf + 12, v, sizeof v);
    struct pbuf p = { NULL, buf, sizeof buf, sizeof buf };
    dhcp_option_hook(NULL, NULL, 0, NULL, DHCP_NAK, 7, 8, &p, 12);
    CHECK(dhcp_get_log_server() == NULL);
    dhcp_option_hook(NULL, NULL, 0, NULL, DHCP_ACK, 7, 3, &p, 12);   /* too short */
    CHECK(dhcp_get_log_server() == NULL);
    dhcp_option_hook(NULL, NULL, 0, NULL, DHCP_ACK, 7, 8, &p, 12);
    CHECK_STR(dhcp_get_log_server(), "192.0.2.21");
}

int main(void)
{
    RUN(log_server_option_7);
    RUN(nothing_seen_returns_null);
    RUN(nak_and_other_options_ignored);
    RUN(option66_from_offer);
    RUN(option67_from_ack_overrides);
    RUN(long_value_truncated_and_terminated);
    TEST_MAIN_END();
}
