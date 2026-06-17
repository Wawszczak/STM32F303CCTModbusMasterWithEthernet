/*
 * ethernetif_ksz8851.c
 *
 *  Created on: Dec 21, 2025
 *      Author: stanislaw.wawszczak
 */



#include "ethernetif_ksz8851.h"
#include "ksz8851.h"
#include "lwip/etharp.h"
#include "netif/ethernet.h"
#include "cmsis_os2.h"

#define RX_TASK_STACK   1024
#define RX_TASK_PRIO    osPriorityNormal

static struct netif *s_netif;
static osThreadId_t  s_rx_thread;
static osSemaphoreId_t s_rx_sem;

static void link_callback(bool up)
{
  if (up) netif_set_link_up(s_netif);
  else    netif_set_link_down(s_netif);
}

static void rx_task(void *arg)
{
  (void)arg;
  // Simple loop: wait on IRQ semaphore, then drain RX
  uint8_t buf[1600];

  for (;;)
  {
    // If EXTI fired, drain; else poll occasionally to be safe
    osSemaphoreAcquire(s_rx_sem, 10);

    for (;;)
    {
      int len = ksz_rx_frame(buf, sizeof(buf));
      if (len <= 0) break;

      struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
      if (p == NULL) continue;

      // copy into pbuf chain
      pbuf_take(p, buf, (u16_t)len);

      if (s_netif->input(p, s_netif) != ERR_OK) {
        pbuf_free(p);
      }
    }
  }
}

// lwIP linkoutput -> called in TCPIP thread context
static err_t low_level_output(struct netif *netif, struct pbuf *p)
{
  (void)netif;
  // Linearize (KSZ wants contiguous frame). You can optimize with pbuf_coalesce(PBUF_RAW)
  struct pbuf *q = pbuf_coalesce(p, PBUF_RAW);
  if (!q) return ERR_MEM;

  bool ok = ksz_tx_frame((const uint8_t*)q->payload, (uint16_t)q->len);
  if (q != p) pbuf_free(q);
  return ok ? ERR_OK : ERR_IF;
}

err_t ethernetif_ksz8851_init(struct netif *netif)
{
  s_netif = netif;

  // MAC (must match what we programmed in chip)
  netif->hwaddr_len = ETH_HWADDR_LEN;
  netif->hwaddr[0]=0x02; netif->hwaddr[1]=0x00; netif->hwaddr[2]=0x00;
  netif->hwaddr[3]=0x00; netif->hwaddr[4]=0x00; netif->hwaddr[5]=0x01;
  netif->mtu       = 1500;
  netif->flags     = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;

  // IRQ semaphore
  if (!s_rx_sem) {
    const osSemaphoreAttr_t a = { .name = "rx_sem" };
    s_rx_sem = osSemaphoreNew(8, 0, &a);
  }

  // Bring up the chip
  if (!ksz_init(link_callback)) return ERR_IF;

  // Create RX thread
  const osThreadAttr_t attr = {
    .name = "ksz_rx",
    .priority = RX_TASK_PRIO,
    .stack_size = RX_TASK_STACK
  };
  s_rx_thread = osThreadNew(rx_task, NULL, &attr);
  if (!s_rx_thread) return ERR_MEM;

  netif->linkoutput = low_level_output;
  netif->output     = etharp_output;

  // Set initial link state
  if (ksz_link_is_up()) netif_set_link_up(netif);
  else                  netif_set_link_down(netif);

  return ERR_OK;
}

// Called by EXTI ISR to wake the RX thread
void ethernetif_ksz8851_irq_notify(void)
{
  if (s_rx_sem) osSemaphoreRelease(s_rx_sem);
}
