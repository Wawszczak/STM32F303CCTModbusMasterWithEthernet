#pragma once

#include <stdint.h>

/* Called by lwIP's DHCP parser for every option not handled internally.
 * Captures option 66 (TFTP Server Name), option 67 (Bootfile Name) and
 * option 7 (Log Server, first address).
 * Expand via LWIP_HOOK_DHCP_PARSE_OPTION in lwipopts.h.
 *
 * Uses uint8_t/uint16_t (= u8_t/u16_t) so this header is safe to include
 * before or after lwIP headers are processed. */
struct netif; struct dhcp; struct dhcp_msg; struct pbuf;
void dhcp_option_hook(struct netif *netif, struct dhcp *dhcp,
                      uint8_t state, struct dhcp_msg *msg,
                      uint8_t msg_type, uint8_t option, uint8_t len,
                      struct pbuf *p, uint16_t offset);

/* Returns the TFTP server string captured from option 66, or NULL if not seen. */
const char *dhcp_get_tftp_server(void);

/* Returns the bootfile name captured from option 67, or NULL if not seen. */
const char *dhcp_get_bootfile(void);

/* Returns the first syslog server of option 7 as "a.b.c.d", or NULL if not seen. */
const char *dhcp_get_log_server(void);
