/* Host stub: just enough of lwIP pbuf for dhcp_options.c */
#pragma once
#include <stdint.h>
typedef uint8_t  u8_t;
typedef uint16_t u16_t;
struct pbuf { struct pbuf *next; void *payload; u16_t tot_len; u16_t len; };
u16_t pbuf_copy_partial(const struct pbuf *p, void *dataptr, u16_t len, u16_t offset);
