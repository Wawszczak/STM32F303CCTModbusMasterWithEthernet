#include "dhcp_options.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/pbuf.h"
#include "lwip/prot/dhcp.h"
#include <stdio.h>
#include <string.h>

#define DHCP_OPT_TFTP_SERVER  66u
#define DHCP_OPT_BOOTFILE     67u
#define DHCP_OPT_LOG_SERVER    7u   /* list of IPv4 addresses: the first is used */
#define OPT_BUF_LEN           64u

static char s_tftp_server[OPT_BUF_LEN];
static char s_bootfile[OPT_BUF_LEN];
static char s_log_server[16];

void dhcp_option_hook(struct netif *netif, struct dhcp *dhcp,
                      uint8_t state, struct dhcp_msg *msg,
                      uint8_t msg_type, uint8_t option, uint8_t len,
                      struct pbuf *p, uint16_t offset)
{
    (void)netif; (void)dhcp; (void)state; (void)msg;

    /* Only capture from OFFER (2) and ACK (5); ignore other messages */
    if (msg_type != 2u && msg_type != 5u) return;
    if (len == 0u) return;

    if (option == DHCP_OPT_LOG_SERVER) {
        uint8_t ip[4];
        if (len < 4u || pbuf_copy_partial(p, ip, 4, offset) != 4u) return;
        snprintf(s_log_server, sizeof s_log_server, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
        return;
    }

    char *dst = NULL;
    if (option == DHCP_OPT_TFTP_SERVER) dst = s_tftp_server;
    else if (option == DHCP_OPT_BOOTFILE) dst = s_bootfile;
    else return;

    uint8_t copy_len = (len < OPT_BUF_LEN - 1u) ? len : (uint8_t)(OPT_BUF_LEN - 1u);
    pbuf_copy_partial(p, dst, copy_len, offset);
    dst[copy_len] = '\0';
}

const char *dhcp_get_tftp_server(void)
{
    return (s_tftp_server[0] != '\0') ? s_tftp_server : NULL;
}

const char *dhcp_get_bootfile(void)
{
    return (s_bootfile[0] != '\0') ? s_bootfile : NULL;
}

const char *dhcp_get_log_server(void)
{
    return (s_log_server[0] != '\0') ? s_log_server : NULL;
}
