
#pragma once
#include "lwip/netif.h"
#include "lwip/err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Derive and return the UID-based MAC before tcpip_init() is called */
void ethernetif_get_mac(uint8_t mac[6]);

// Called by netif_add()
err_t ethernetif_ksz8851_init(struct netif *netif);

// Low-level transmit (LwIP -> KSZ8851)
err_t ksz8851_low_level_output(struct netif *netif, struct pbuf *p);

// RX service: should run in its own FreeRTOS task, polling KSZ8851 and
// passing frames to netif->input(p, netif). Create that task in ethernetif_ksz8851_init().
void ksz8851_rx_service(void *argument);

#ifdef __cplusplus
}
#endif
