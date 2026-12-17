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
#include <string.h>

/* STM32F3xx unique device ID — 96 bits at fixed address, factory-programmed */
#define STM32_UID_BASE  0x1FFFF7ACU

static void mac_from_uid(uint8_t mac[6])
{
    uint32_t uid0 = *(volatile const uint32_t *) STM32_UID_BASE;
    uint32_t uid1 = *(volatile const uint32_t *)(STM32_UID_BASE + 4U);
    mac[0] = 0x02U;                        /* locally administered, unicast */
    mac[1] = (uint8_t)(uid0 >>  0);
    mac[2] = (uint8_t)(uid0 >>  8);
    mac[3] = (uint8_t)(uid0 >> 16);
    mac[4] = (uint8_t)(uid0 >> 24);
    mac[5] = (uint8_t)(uid1 >>  0);
}

void ethernetif_get_mac(uint8_t mac[6]) { mac_from_uid(mac); }

#define RX_TASK_STACK   1024

/* 1: frame counters "[ETH] t=...ms RX#n / TX#n" on the UART (driver debugging;
 * they never go to syslog, see netlog_skip). 0: only a failed send is logged. */
#ifndef ETH_TRACE
#define ETH_TRACE 0
#endif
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
  // Static: 1600 bytes would overflow the 1024-byte task stack
  static uint8_t buf[1600];

  for (;;)
  {
    // If EXTI fired, drain; else poll occasionally to be safe
    osSemaphoreAcquire(s_rx_sem, 10);

    ksz_irq_mask();               // <-- added: stop new INTRN assertions while we drain

    // Process deferred ISR work (clear chip ISR register, handle link change)
    // Must run from task context, not ISR, because it uses blocking SPI
    ksz_process_isr();

    for (;;)
    {
      int len = ksz_rx_frame(buf, sizeof(buf));
      if (len <= 0) break;

      // Rate-limited like the TX log. Each line is ~25 chars = 2.2 ms of busy-wait
      // on the 115200 Bd UART; logging every frame capped RX at ~450 frames/s
      // and, above that, kept rx_task (prio 24) from ever blocking, starving
      // NetTask (3) and ModbusTask (2) -- see tests/host/netsim.c.
#if ETH_TRACE
      static uint32_t rx_count = 0;
      if (rx_count < 5u || rx_count % 100u == 0u)
        printf("[ETH] t=%lums RX#%lu %d B\r\n", (unsigned long)osKernelGetTickCount(), (unsigned long)rx_count, len);
      rx_count++;
#endif

      struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
      if (p == NULL) continue;

      // copy into pbuf chain
      pbuf_take(p, buf, (u16_t)len);

      if (s_netif->input(p, s_netif) != ERR_OK) {
        pbuf_free(p);
      }
    }

    // Re-arm only after the RX queue is drained (guide §5.1 step 24). Must be
    // inside the loop: after the for(;;) it was unreachable, which left IER=0
    // forever and reduced RX to the 10 ms poll above.
    ksz_irq_unmask();
  }
}

// lwIP linkoutput -> called in TCPIP thread context
static err_t low_level_output(struct netif *netif, struct pbuf *p)
{
  (void)netif;
  static uint32_t tx_count = 0;
  // The KSZ wants one contiguous frame. A chain (e.g. a TCP segment: headers
  // in one pbuf, data in another) is copied. Not pbuf_coalesce: it frees p,
  // which belongs to the caller -- TCP keeps it for retransmission -- and the
  // caller's own pbuf_free then hit "pbuf_free: p->ref > 0" (seen once per
  // boot, right after the MQTT SUBSCRIBE), with the segment's memory reused.
  struct pbuf *q = p;
  if (p->next != NULL) {
    q = pbuf_clone(PBUF_RAW, PBUF_RAM, p);
    if (!q) return ERR_MEM;
  }

  bool ok = ksz_tx_frame((const uint8_t*)q->payload, (uint16_t)q->len);
  if (q != p) pbuf_free(q);

#if ETH_TRACE
  if (tx_count < 5u || tx_count % 10u == 0u)
    printf("[ETH] t=%lums TX#%lu %u B %s\r\n", (unsigned long)osKernelGetTickCount(), (unsigned long)tx_count, (unsigned)p->tot_len, ok ? "ok" : "FAIL");
#else
  if (!ok) printf("[ETH] TX#%lu %u B FAIL\r\n", (unsigned long)tx_count, (unsigned)p->tot_len);
#endif
  tx_count++;

  return ok ? ERR_OK : ERR_IF;
}

err_t ethernetif_ksz8851_init(struct netif *netif)
{
  s_netif = netif;

  uint8_t mac[6];
  mac_from_uid(mac);

  netif->hwaddr_len = ETH_HWADDR_LEN;
  memcpy(netif->hwaddr, mac, 6);
  netif->mtu   = 1500;
  netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;

  // IRQ semaphore
  if (!s_rx_sem) {
    const osSemaphoreAttr_t a = { .name = "rx_sem" };
    s_rx_sem = osSemaphoreNew(8, 0, &a);
  }

  // Bring up the chip and program the UID-derived MAC into its registers
  if (!ksz_init(link_callback, mac)) return ERR_IF;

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
