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

// --- Memory and buffer settings (adjust as needed) ---
#define MEM_ALIGNMENT                   4
#define MEM_SIZE                        (10*1024)
#define MEMP_NUM_PBUF                   16
#define PBUF_POOL_SIZE                  16
#define PBUF_POOL_BUFSIZE               1520

// --- Protocols ---
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0

#define LWIP_ARP                        1
#define ARP_TABLE_SIZE                  10

#define LWIP_TCP                        1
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

#define TCPIP_THREAD_STACKSIZE          1024
#define TCPIP_THREAD_PRIO               24
#define DEFAULT_THREAD_STACKSIZE        1024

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

// --- If using the lwIP contrib MQTT client, you may want: ---
#define MQTT_OUTPUT_RINGBUF_SIZE      512
#define MQTT_REQ_MAX_IN_FLIGHT        4
#define MQTT_VAR_HEADER_BUFFER_LEN    128

#undef LWIP_PROVIDE_ERRNO
