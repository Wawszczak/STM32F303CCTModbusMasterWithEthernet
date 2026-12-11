/*
 * ccmram.h — place zero-initialised data in the 8 KB CCM-RAM (0x10000000).
 *
 * Section .ccmbss (STM32F303CCTX_FLASH.ld) is cleared by Reset_Handler.
 * Only for data the CPU alone touches: the DMA controller cannot access
 * CCM-RAM, so never put SPI/UART DMA buffers there (e.g. the KSZ8851 RX
 * frame buffer in ethernetif_ksz8851.c, or anything handed to *_DMA()).
 */
#pragma once

#if defined(__arm__)
#define CCM_BSS  __attribute__((section(".ccmbss")))
#else
#define CCM_BSS  /* host builds (tests): ordinary RAM */
#endif
