/*
 * lwIP options for the host timing simulation (netsim.c).
 * Takes the firmware's own lwipopts.h unchanged (pool sizes, MEM_SIZE,
 * ARP table, DHCP hook ...) and only switches lwIP to NO_SYS=1: the
 * simulator itself plays the tcpip thread, including its TCPIP_MBOX_SIZE.
 */
#ifndef NETSIM_LWIPOPTS_H
#define NETSIM_LWIPOPTS_H
#include "../../../ModbusMasterWithEthernet/Core/Inc/lwipopts.h"

#undef  NO_SYS
#define NO_SYS                 1
#undef  SYS_LIGHTWEIGHT_PROT
#define SYS_LIGHTWEIGHT_PROT   0
#define LWIP_TIMERS            1
#define LWIP_NETIF_API         0
#define LWIP_TCPIP_CORE_LOCKING 0
#define LWIP_NOASSERT_ON_ERROR 0
/* Host is 64-bit: struct pbuf holds 8-byte pointers. Firmware uses 4 (Cortex-M).
 * Pool *counts* (PBUF_POOL_SIZE, MEMP_NUM_*) stay exactly as in the firmware. */
#undef  MEM_ALIGNMENT
#define MEM_ALIGNMENT          8
/* lwIP's own ram_heap instead of the firmware's CCM-RAM array */
#undef  LWIP_RAM_HEAP_POINTER
#endif
