
#pragma once
#include "stm32f3xx_hal.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Board bindings (your IOC) ----
extern SPI_HandleTypeDef hspi2;
#define KSZ_SPI                        hspi2
/* FIFO reads clock out one repeated filler byte: the SPI TX DMA channel
 * (hdma_spi2_tx, MemInc on for normal transmits) must not walk memory. */
#define KSZ_SPI_TX_DMA_MEMINC_OFF()    CLEAR_BIT(KSZ_SPI.hdmatx->Instance->CCR, DMA_CCR_MINC)
#define KSZ_SPI_TX_DMA_MEMINC_ON()     SET_BIT(KSZ_SPI.hdmatx->Instance->CCR, DMA_CCR_MINC)

#define KSZ_CS_GPIO_Port               GPIOB   // PB12 repurposed as GPIO (Software NSS)
#define KSZ_CS_Pin                     GPIO_PIN_12

#define KSZ_INT_GPIO_Port              GPIOB   // PB0 EXTI0
#define KSZ_INT_Pin                    GPIO_PIN_0

#define KSZ_RST_GPIO_Port              GPIOB   // PB3 reset
#define KSZ_RST_Pin                    GPIO_PIN_3

#define LED_GPIO_Port                  GPIOA   // PA7 GreenLed
#define LED_Pin                        GPIO_PIN_7

// ---- SPI opcodes ----
// 16-bit command word: [15:14]=opcode, [13:10]=byte_enables, [9:2]=reg_addr[7:0], [1:0]=DC
// FIFO commands use only 1 byte (the opcode byte itself), no address/BE fields.
#define KSZ_OP_REG_READ                0x00
#define KSZ_OP_REG_WRITE               0x40
#define KSZ_OP_FIFO_READ               0x80
#define KSZ_OP_FIFO_WRITE              0xC0

// ---- Registers (addresses from datasheet / public drivers) ----
#define KSZ_REG_ADDR_MASK         		0x3F0		/* Register address mask */
#define KSZ_REG_TXCR                   0x0070  // Transmit Control
#define KSZ_REG_TXSR                   0x0072  // Transmit Status
#define KSZ_REG_RXCR1                  0x0074  // Receive Control 1
#define KSZ_REG_RXCR2                  0x0076  // Receive Control 2
#define KSZ_REG_TXMIR                  0x0078  // TX memory info
#define KSZ_REG_RXFHSR                 0x007C  // RX Frame Header Status
#define KSZ_REG_RXFHBCR                0x007E  // RX Frame Byte Count (low 12 bits = length)
#define KSZ_REG_TXQCR                  0x0080  // TX Queue Control
#define KSZ_REG_RXQCR                  0x0082  // RX Queue Control
#define KSZ_REG_TXFDPR                 0x0084  // TX FD pointer
#define KSZ_REG_RXFDPR                 0x0086  // RX FD pointer
#define KSZ_REG_RXDTTR                 0x008C  // RX threshold
#define KSZ_REG_RXDBCTR                0x008E  // RX byte count threshold
#define KSZ_REG_IER                    0x0090  // Interrupt Enable
#define KSZ_REG_ISR                    0x0092  // Interrupt Status
#define KSZ_REG_RXFCTR                 0x009C  // RX frame count / threshold
#define KSZ_REG_TXNTFSR                0x009E  // TX not-full status
#define KSZ_REG_FCLWR                  0x00B0  // RX Flow Control Low Watermark
#define KSZ_REG_FCHWR                  0x00B2  // RX Flow Control High Watermark
#define KSZ_REG_CIDER                  0x00C0  // Chip ID
#define KSZ_REG_CGCR                   0x00C6  // Chip Global Control (LED mode)
#define KSZ_REG_GRR                    0x0026  // Global reset
#define KSZ_REG_MARL                   0x0010
#define KSZ_REG_MARM                   0x0012
#define KSZ_REG_MARH                   0x0014
#define KSZ_REG_P1MBCR                 0x00E4  // PHY Basic Control (P1MBCR)
#define KSZ_REG_P1MBSR                 0x00E6  // PHY basic status  (P1MBSR)
#define KSZ_REG_P1CR                   0x00F6  // Port 1 Control    (P1CR)
#define KSZ_REG_P1SR                   0x00F8  // Port 1 Status     (P1SR — KSZ-specific)

// ---- Bit masks (from “Step-by-Step Guide” and Silicon Labs kit driver) ----
// Adjust if your KSZ8851 revision differs (A2/A3—ID differs only in low nibble).
#define KSZ_CIDER_EXPECT_MASK          0xFFF0
#define KSZ_CIDER_EXPECT               0x8870   // upper 12 bits must match 0x887

// Interrupt bits (IER/ISR):
#define KSZ_INT_LINK_CHANGE            0x8000
#define KSZ_INT_TX_DONE                0x4000
#define KSZ_INT_RX_DONE                0x2000
#define KSZ_INT_RX_OVERRUN             0x0800
#define KSZ_INT_TX_STOPPED             0x0200
#define KSZ_INT_RX_STOPPED             0x0100
#define KSZ_INT_TX_SPACE               0x0040
#define KSZ_INT_LINKUP                 0x0008
#define KSZ_INT_MAGIC                  0x0010
#define KSZ_INT_ENERGY                 0x0004
#define KSZ_INT_SPI_ERR                0x0002
#define KSZ_INT_ALL_CLEAR              0xFFFF

// ---- TXCR bits (DS00002381C §3.3.1) ----
#define KSZ_TXCR_ICMP_CHKSUM           0x0100  // Generate ICMP checksum
#define KSZ_TXCR_UDP_CHKSUM            0x0080  // Generate UDP checksum
#define KSZ_TXCR_TCP_CHKSUM            0x0040  // Generate TCP checksum
#define KSZ_TXCR_IP_CHKSUM             0x0020  // Generate IP checksum
#define KSZ_TXCR_FLOW_EN               0x0008  // TX flow control
#define KSZ_TXCR_PAD_EN                0x0004  // Pad short frames to 64 bytes
#define KSZ_TXCR_CRC_EN                0x0002  // Append CRC
#define KSZ_TXCR_TXE                   0x0001  // TX enable (set last)

// ---- RXCR1 bits (DS00002381C §3.3.3) ----
#define KSZ_RXCR1_UDP_CHKSUM           0x4000  // Verify UDP checksum
#define KSZ_RXCR1_TCP_CHKSUM           0x2000  // Verify TCP checksum
#define KSZ_RXCR1_IP_CHKSUM           0x1000  // Verify IP checksum
#define KSZ_RXCR1_MAC_FILTER           0x0800  // Accept frames passing MAC filter
#define KSZ_RXCR1_FLOW_EN              0x0400  // RX flow control
#define KSZ_RXCR1_FLT_BCAST           0x0080  // Accept all broadcast
#define KSZ_RXCR1_FLT_MCAST_ALL       0x0040  // Accept all multicast
#define KSZ_RXCR1_FLT_UNICAST         0x0020  // Accept unicast matching MAC
#define KSZ_RXCR1_RXE                  0x0001  // RX enable (set last)

// ---- RXCR2 bits (DS00002381C §3.3.4) ----
#define KSZ_RXCR2_IPV6_UDP_NOCHKSUM   0x0010  // Pass IPv6 UDP fragments without checksum
#define KSZ_RXCR2_UDP_LITE_CHKSUM     0x0004  // UDP Lite checksum
#define KSZ_RXCR2_ICMP_CHKSUM         0x0002  // Verify ICMP checksum
#define KSZ_RXCR2_BURST_FRAME         0x0080  // SPI burst = full frame

// ---- RXQCR bits (DS00002381C §3.3.5) ----
#define KSZ_RXQCR_TWOBYTE             0x0200  // 2-byte IP-header alignment offset
#define KSZ_RXQCR_FRAME_INT           0x0020  // Interrupt on frame count threshold
#define KSZ_RXQCR_SDAUTO              0x0010  // Auto-dequeue after read
#define KSZ_RXQCR_START               0x0008  // Start QMU DMA transfer
#define KSZ_RXQCR_RELEASE             0x0001  // Release error/oversized frame from RXQ

// ---- TXQCR bits ----
#define KSZ_TXQCR_TXQE                 0x0001  // Manual enqueue trigger

// ---- TXFDPR / RXFDPR ----
#define KSZ_FDPR_AUTO_INC              0x4000  // Frame data pointer auto-increment

// ---- CGCR bits (DS00002381C table 4-60) ----
// LEDs of the Ethernet socket. 0 (chip default): LED0 link + activity, LED1 100 Mbit/s;
// 1: LED0 (green) link, LED1 (amber) activity -- as the device's original firmware.
#define KSZ_CGCR_LEDSEL0               0x0200

// ---- P1CR bits (DS00002381C §3.5.2) ----
#define KSZ_P1CR_AUTO_NEG_RESTART      0x2000  // Restart PHY auto-negotiation

// ---- P1SR bits ----
#define KSZ_P1SR_LINK_GOOD             0x0020  // Link good (same as PORT_STATUS_LINK_GOOD in original driver)

// ---- RX frame byte count mask ----
#define KSZ_RXFHBCR_LEN_MASK           0x0FFF

// ---- Watermarks ----
#define KSZ_WATERMARK_6KB              0x0600  // Low watermark  6 KB
#define KSZ_WATERMARK_4KB              0x0400  // High watermark 4 KB

// API for upper layers
typedef void (*ksz_link_state_cb_t)(bool link_up);

/* Phase 1 — hardware only, no FreeRTOS primitives.
 * Call BEFORE tcpip_init() so no tcpip thread is running during the 3-second
 * auto-neg wait.  Leaves EXTI0 disabled; ksz_init() enables it. */
bool     ksz_hw_preinit(const uint8_t mac[6]);

/* Phase 2 — RTOS setup (semaphore, link callback, EXTI enable).
 * Calls ksz_hw_preinit() internally if it was not called first (fallback). */
bool     ksz_init(ksz_link_state_cb_t linkcb, const uint8_t mac[6]);
void     ksz_hw_reset(void);

// Register access (blocking, short)
uint16_t ksz_read_reg(uint16_t reg);
void     ksz_write_reg(uint16_t reg, uint16_t val);

// FIFO access (DMA), returns true on success
bool     ksz_fifo_read_dma(uint8_t* dst, uint16_t length);
bool     ksz_fifo_write_dma(const uint8_t* src, uint16_t length);

// Frame I/O for ethernetif
bool     ksz_tx_frame(const uint8_t* frame, uint16_t len);
int      ksz_rx_frame(uint8_t* dst, uint16_t maxlen); // returns length or 0 if none

// Interrupt hook (call from HAL_GPIO_EXTI_Callback — ISR context, sets flag only)
void     ksz_exti_isr(void);

// Process pending KSZ interrupt — call from TASK context (not ISR) after ksz_exti_isr fires
void     ksz_process_isr(void);

// Helpers to check link
bool     ksz_link_is_up(void);

/* SPI clock chosen by the boot self-test in ksz_hw_preinit() and the number
 * of SPI errors the chip has flagged since (ISR.SPIBEIS). */
uint32_t ksz_spi_hz(void);
uint32_t ksz_spi_error_count(void);

// Mask/unmask KSZ8851 interrupt generation (IER register). Call ksz_irq_mask()
// as the first thing done when starting to service an interrupt, and
// ksz_irq_unmask() only after the RX drain loop is fully empty -- matches
// Micrel's KSZ8851SNL Step-by-Step Programmer's Guide ISR procedure
// (section 5.4): re-enabling IER while conditions are still latched in ISR
// immediately reasserts INTRN, so nothing that arrived while masked is lost.
void ksz_irq_mask(void);
void ksz_irq_unmask(void);

#ifdef __cplusplus
}
#endif
