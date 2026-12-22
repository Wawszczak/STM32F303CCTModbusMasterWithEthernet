/*
 * lwipopts.h
 *
 *  Created on: Dec 21, 2025
 *      Author: stanislaw.wawszczak
 */


#pragma once

// --- Core system ---
#define NO_SYS                          0
#define SYS_LIGHTWEIGHT_PROT            1

// --- Memory and buffer settings ---
// STM32F303CCT6 has 40 KB RAM; keep LwIP pools tight.
#define MEM_ALIGNMENT                   4
#define MEM_SIZE                        (3*1024)   // LwIP heap: 3 KB, in CCM-RAM (below); peak 2376 B (2026-12-18)
/* The heap lives in CCM-RAM (nettask.c, lwip_ram_heap): only the CPU touches
 * it -- TX goes out by blocking SPI, RX DMA targets rx_task's own buffer. */
#define LWIP_RAM_HEAP_POINTER           lwip_ram_heap
#define LWIP_RAM_HEAP_BYTES             (MEM_SIZE + 64)   /* + 2 struct mem + alignment slack */
#ifndef __ASSEMBLER__
extern unsigned char lwip_ram_heap[];
#endif
#define MEMP_NUM_PBUF                   8
#define PBUF_POOL_SIZE                  4          // 4 × 1520 = 6080 bytes; peak 2 in use (2026-12-18)
#define PBUF_POOL_BUFSIZE               1520

/* Default MEMP_NUM_SYS_TIMEOUT == LWIP_NUM_SYS_TIMEOUT_INTERNAL, i.e. exactly
 * lwIP's own internal timers (ARP/DHCP/TCP/...) with ZERO headroom for
 * application-level sys_timeout() users -- the MQTT client schedules its own
 * cyclic/keepalive timer this way. Hit "pool MEMP_SYS_TIMEOUT is empty" in
 * testing (2026-08-05) once MQTT was in the picture. +4 matches lwIP's own
 * documented guidance for apps using sys_timeout beyond the stack itself
 * (see Middlewares/Third_Party/LwIP/test/unit/lwipopts.h, which uses +8). */
#define MEMP_NUM_SYS_TIMEOUT            (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 4)

// --- Protocols ---
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0

#define LWIP_ARP                        1
#define ARP_TABLE_SIZE                  10

#define LWIP_TCP                        1
/* One MQTT connection (+1 closing after a reconnect); no server. Peaks: 2 / 2 / 0 (2026-12-18) */
#define MEMP_NUM_TCP_PCB                3
#define MEMP_NUM_TCP_SEG                8          /* >= TCP_SND_QUEUELEN (8) */
#define MEMP_NUM_TCP_PCB_LISTEN         1
/* Nothing here sends or expects fragmented IP packets */
#define IP_REASSEMBLY                   0
#define IP_FRAG                         0
#define LWIP_UDP                        1    // <-- Enable UDP for DHCP (and DNS if needed)
#define LWIP_ICMP                       1    // Enable ICMP for PING
#define LWIP_SNMP                       0
#define LWIP_DNS                        0
#define LWIP_RAW                        1    // Needed for MQTT client (uses raw API)

#define LWIP_DHCP                       1
#define LWIP_AUTOIP                     0

#define LWIP_NETCONN                    0    // Disable Netconn API (not needed for raw MQTT)
#define LWIP_SOCKET                     0    // Disable BSD Sockets API

// --- MQTT ---
/* lwIP itself does not include MQTT by default; you can use the contrib MQTT client or Paho.
   If using lwIP contrib MQTT, you need LWIP_RAW=1 and include the MQTT client source in your build.
   No special lwIP core options are needed beyond this. */

// --- Threading (for RTOS) ---
#define TCPIP_MBOX_SIZE                 8
#define DEFAULT_UDP_RECVMBOX_SIZE       8
#define DEFAULT_TCP_RECVMBOX_SIZE       8
#define DEFAULT_ACCEPTMBOX_SIZE         8

#define TCPIP_THREAD_STACKSIZE          2560   /* bytes; peak use ~1300 B (2026-12-18) */
#define TCPIP_THREAD_PRIO               24
#define DEFAULT_THREAD_STACKSIZE        2048

// --- Miscellaneous ---
#define LWIP_STATS                      0
#define LWIP_DEBUG                      0
#define LWIP_CHECKSUM_ON_COPY           1

// --- Checksum offload (if your driver/hardware supports it) ---
#define CHECKSUM_GEN_IP                 1
#define CHECKSUM_GEN_UDP                1
#define CHECKSUM_GEN_TCP                1
#define CHECKSUM_CHECK_IP               1
#define CHECKSUM_CHECK_UDP              1
#define CHECKSUM_CHECK_TCP              1

// --- Disable unused features ---
#define LWIP_IGMP                       0
#define LWIP_MLD6                       0
#define LWIP_ND6                        0
#define LWIP_PPP_API                    0
#define LWIP_PPPOS_SUPPORT              0
#define LWIP_SLIP                       0
#define LWIP_HTTPD                		0
#define LWIP_SMTPC             	  		0
#define LWIP_TFTP               		0

#define LWIP_ETHERNET                   1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_NETIF_STATUS_CALLBACK      1

/* Capture DHCP options 66 (TFTP server) and 67 (bootfile name).
 * The hook is called for every option lwIP doesn't handle internally.
 * Use uint8_t/uint16_t here because u8_t/u16_t are not yet defined when
 * lwipopts.h is first included by lwIP's own headers. */
#include <stdint.h>
struct netif; struct dhcp; struct dhcp_msg; struct pbuf;
void dhcp_option_hook(struct netif *, struct dhcp *, uint8_t, struct dhcp_msg *,
                      uint8_t, uint8_t, uint8_t, struct pbuf *, uint16_t);
#define LWIP_HOOK_DHCP_PARSE_OPTION(netif, dhcp, state, msg, msg_type, option, len, pbuf, offset) \
  dhcp_option_hook(netif, dhcp, state, msg, msg_type, option, len, pbuf, offset)

/* LWIP_DHCP_BOOTP_FILE (siaddr/"file" legacy BOOTP fields) is intentionally
 * left OFF: enabling it activates a rarely-exercised branch in lwIP's
 * dhcp_parse_reply() that we saw correlate with DHCP never reaching the
 * bound state on this network (2026-08-05), even though the ACK on the wire
 * was well-formed. Since dhcp_discover_request_options[] (dhcp.c) now
 * explicitly requests options 66/67 via the Parameter Request List and the
 * server honors that, we don't need the siaddr fallback for this network. */

// --- If using the lwIP contrib MQTT client, you may want: ---
#define MQTT_OUTPUT_RINGBUF_SIZE      512
#define MQTT_REQ_MAX_IN_FLIGHT        8     // 16 B each, in the client (lwIP heap)
#define MQTT_VAR_HEADER_BUFFER_LEN    128

#undef LWIP_PROVIDE_ERRNO
