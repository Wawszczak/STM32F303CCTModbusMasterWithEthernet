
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

#define KSZ_CS_GPIO_Port               GPIOB   // PB12 repurposed as GPIO (Software NSS)
#define KSZ_CS_Pin                     GPIO_PIN_12

#define KSZ_INT_GPIO_Port              GPIOB   // PB0 EXTI0
#define KSZ_INT_Pin                    GPIO_PIN_0

#define KSZ_RST_GPIO_Port              GPIOB   // PB3 reset
#define KSZ_RST_Pin                    GPIO_PIN_3

#define LED_GPIO_Port                  GPIOA   // PA7 GreenLed
#define LED_Pin                        GPIO_PIN_7

// ---- SPI opcodes / command header (datasheet §SPI, step-by-step guide) ----
// Byte0: OPCODE | reg[15:6]  ; Byte1: reg[5:0]<<2 | BYTE_ENABLE
#define KSZ_OP_REG_READ                0x00
#define KSZ_OP_REG_WRITE               0x40
#define KSZ_OP_FIFO_READ               0x80
#define KSZ_OP_FIFO_WRITE              0xC0
#define KSZ_BYTE_ENABLE_BOTH           0x03

// ---- Registers (addresses from datasheet / public drivers) ----
#define KSZ_REG_TXCR                   0x0070  // Transmit Control
#define KSZ_REG_TXSR                   0x0072  // Transmit Status
#define KSZ_REG_RXCR1                  0x0074  // Receive Control 1
#define KSZ_REG_RXCR2                  0x0076  // Receive Control 2
#define KSZ_REG_TXMIR                  0x0078  // TX memory info
#define KSZ_REG_RXFHSR                 0x007C  // RX Frame Header Status
#define KSZ_REG_RXFHBCR                0x007E  // RX Frame Byte Count
#define KSZ_REG_TXQCR                  0x0080  // TX Queue Control
#define KSZ_REG_RXQCR                  0x0082  // RX Queue Control
#define KSZ_REG_TXFDPR                 0x0084  // TX FD pointer
#define KSZ_REG_RXFDPR                 0x0086  // RX FD pointer
#define KSZ_REG_RXDTTR                 0x008C  // RX threshold
#define KSZ_REG_RXDBCTR                0x008E  // RX byte count threshold
#define KSZ_REG_IER                    0x0090  // Interrupt Enable
#define KSZ_REG_ISR                    0x0092  // Interrupt Status
#define KSZ_REG_RXFCTR                 0x009C  // RX frame count
#define KSZ_REG_TXNTFSR                0x009E  // TX not-full status
#define KSZ_REG_CIDER                  0x00C0  // Chip ID
#define KSZ_REG_GRR                    0x0026  // Global reset
#define KSZ_REG_MARL                   0x0010
#define KSZ_REG_MARM                   0x0012
#define KSZ_REG_MARH                   0x0014
#define KSZ_REG_P1MBSR                 0x00E6  // PHY basic status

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

// RX/TX enable (QMU controls) — verify against DS00002381C §3
#define KSZ_TXCR_TXE                   0x0001  // TX enable
#define KSZ_RXCR1_RXE                  0x0001  // RX enable
// RX filter examples: accept unicast/broadcast CRC good, etc.
#define KSZ_RXCR1_FLT_BCAST            0x0002
#define KSZ_RXCR1_FLT_MCAST            0x0004

// RXQCR bits (queue engine)
#define KSZ_RXQCR_RXFQEN               0x0001  // Enable RX frame queue
#define KSZ_RXQCR_SDAUTO               0x0010  // Auto-dequeue
// TXQCR manual enqueue bit
#define KSZ_TXQCR_TXQE                 0x0001  // Manual enqueue trigger

// API for upper layers
typedef void (*ksz_link_state_cb_t)(bool link_up);

bool     ksz_init(ksz_link_state_cb_t linkcb);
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

// Interrupt hook (call from HAL_GPIO_EXTI_Callback)
void     ksz_exti_isr(void);

// Helpers to check link
bool     ksz_link_is_up(void);

#ifdef __cplusplus
}
#endif
