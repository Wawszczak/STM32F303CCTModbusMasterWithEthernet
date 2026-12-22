/*
 * ksz8851.c
 *
 *  Created on: Dec 21, 2025
 *      Author: stanislaw.wawszczak
 */



#include "ksz8851.h"
#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/def.h"
#include <stdio.h>
#include <string.h>

// ----------------- Local state -----------------
static ksz_link_state_cb_t s_linkcb = NULL;
static volatile bool s_rx_irq_flag = false;

// DMA completion sync
static osSemaphoreId_t s_spi_dma_sem;

/* SPI bus mutex — serialises concurrent access from tcpip thread (TX) and
 * rx_task (ISR processing, RX).  Acquired for the duration of each
 * transaction so DMA + blocking-SPI cannot interleave. */
static osMutexId_t s_spi_mutex;

// ---- Short helpers ----
static inline void CS_LOW(void)  { HAL_GPIO_WritePin(KSZ_CS_GPIO_Port, KSZ_CS_Pin, GPIO_PIN_RESET); }
static inline void CS_HIGH(void) { HAL_GPIO_WritePin(KSZ_CS_GPIO_Port, KSZ_CS_Pin, GPIO_PIN_SET); }

static void build_cmd(uint8_t *h, uint16_t reg, uint8_t opcode)
{
  /* KSZ8851SNL SPI register command (16-bit):
   *   [15:14] = opcode  (0=read, 1=write)
   *   [13:10] = byte enables  (0b0011 even-word regs, 0b1100 odd-word regs)
   *   [9:2]   = register byte address [7:0]  (= reg << 2, DWORD-aligned)
   *   [1:0]   = don't care
   * Matches original F030 driver formula exactly. */
  uint16_t cmd = (uint16_t)opcode << 8;
  cmd |= (uint16_t)((reg << 2) & KSZ_REG_ADDR_MASK);
  cmd |= (reg & 2u) ? (uint16_t)(0xC << 10) : (uint16_t)(0x3 << 10);
  h[0] = (uint8_t)(cmd >> 8);
  h[1] = (uint8_t)(cmd & 0xFF);
  h[2] = 0x00;
  h[3] = 0x00;
}

void ksz_hw_reset(void)
{
  CS_HIGH();  /* deassert before toggling reset — CS was LOW since MX_GPIO_Init */
  HAL_GPIO_WritePin(KSZ_RST_GPIO_Port, KSZ_RST_Pin, GPIO_PIN_RESET);
  HAL_Delay(2);
  HAL_GPIO_WritePin(KSZ_RST_GPIO_Port, KSZ_RST_Pin, GPIO_PIN_SET);
  HAL_Delay(10);  /* KSZ8851 needs 5ms min after reset; 10ms for margin */
}

uint16_t ksz_read_reg(uint16_t reg)
{
  uint8_t tx[4], rx[4];
  build_cmd(tx, reg, KSZ_OP_REG_READ);
  tx[2] = tx[3] = 0x00;

  CS_LOW();
  HAL_SPI_TransmitReceive(&KSZ_SPI, tx, rx, sizeof(tx), HAL_MAX_DELAY);
  CS_HIGH();

  return (uint16_t)((rx[3] << 8) | rx[2]);  /* chip sends low byte in rx[2], high byte in rx[3] */
}

void ksz_write_reg(uint16_t reg, uint16_t val)
{
  uint8_t tx[4];
  build_cmd(tx, reg, KSZ_OP_REG_WRITE);
  tx[2] = (uint8_t)(val & 0xFF);
  tx[3] = (uint8_t)(val >> 8);

  CS_LOW();
  HAL_SPI_Transmit(&KSZ_SPI, tx, sizeof(tx), HAL_MAX_DELAY);
  CS_HIGH();
}

// DMA callback glue
void HAL_SPI_TxRxCpltCallback(SPI_HandleTypeDef *hspi)
{
  if (hspi == &KSZ_SPI) {
    osSemaphoreRelease(s_spi_dma_sem);
  }
}
void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi)
{
  if (hspi == &KSZ_SPI) {
    osSemaphoreRelease(s_spi_dma_sem);
  }
}
void HAL_SPI_RxCpltCallback(SPI_HandleTypeDef *hspi)
{
  if (hspi == &KSZ_SPI) {
    osSemaphoreRelease(s_spi_dma_sem);
  }
}
// A real SPI/DMA error (overrun, framing, mode fault) otherwise leaves
// s_spi_dma_sem un-posted forever, since only the complete callbacks above
// release it -- this is the escape hatch for that case.
void HAL_SPI_ErrorCallback(SPI_HandleTypeDef *hspi)
{
  if (hspi == &KSZ_SPI) {
    osSemaphoreRelease(s_spi_dma_sem);
  }
}

#define KSZ_SPI_DMA_TIMEOUT_MS   50u  /* generous for a <=1600B transfer at >=4.5MHz */
#define KSZ_BIT_POLL_TIMEOUT_MS  20u  /* TXQE/RELEASE self-clear almost immediately */

// Bounded replacement for "while (reg & bit) {}" -- returns false and logs
// once if the bit never clears, instead of spinning forever while holding
// s_spi_mutex (which would also starve the other side of the bus).
static bool ksz_wait_bit_clear(uint16_t reg, uint16_t bit, const char *what)
{
  uint32_t start = osKernelGetTickCount();
  while (ksz_read_reg(reg) & bit) {
    if ((osKernelGetTickCount() - start) > KSZ_BIT_POLL_TIMEOUT_MS) {
      printf("[KSZ] %s: bit 0x%04X in reg 0x%04X did not clear within %ums\r\n",
             what, (unsigned)bit, (unsigned)reg, KSZ_BIT_POLL_TIMEOUT_MS);
      return false;
    }
  }
  return true;
}

// Read RX FIFO payload using DMA (single CS window)
// KSZ8851 FIFO commands use a single command byte (0x80/0xC0), not the 2-byte register frame.
bool ksz_fifo_read_dma(uint8_t* dst, uint16_t length)
{
  uint8_t cmd = KSZ_OP_FIFO_READ;   /* 0x80 */
  /* MOSI content is a don't-care during a FIFO read; only the length matters.
   * hdma_spi2_tx has MemInc enabled (stm32f3xx_hal_msp.c), so it is switched
   * off for this transfer and one filler byte is repeated. (A 1600-byte zero
   * buffer used to stand in for it: 1.6 KB of RAM.) The channel is disabled
   * between transfers, which is when CCR may be changed. */
  static const uint8_t dummy_tx = 0x00;
  bool ok = false;

  CS_LOW();
  if (HAL_SPI_Transmit(&KSZ_SPI, &cmd, 1, HAL_MAX_DELAY) != HAL_OK) goto out;
  KSZ_SPI_TX_DMA_MEMINC_OFF();
  if (HAL_SPI_TransmitReceive_DMA(&KSZ_SPI, (uint8_t *)&dummy_tx, dst, length) != HAL_OK) goto out;
  if (osSemaphoreAcquire(s_spi_dma_sem, KSZ_SPI_DMA_TIMEOUT_MS) != osOK) {
    printf("[KSZ] fifo_read_dma: DMA timeout after %ums (len=%u)\r\n", KSZ_SPI_DMA_TIMEOUT_MS, length);
    HAL_SPI_DMAStop(&KSZ_SPI);
    goto out;
  }
  ok = true;
out:
  KSZ_SPI_TX_DMA_MEMINC_ON();
  CS_HIGH();
  return ok;
}

// Write TX FIFO payload using DMA (single CS window)
bool ksz_fifo_write_dma(const uint8_t* src, uint16_t length)
{
  uint8_t cmd = KSZ_OP_FIFO_WRITE;  /* 0xC0 */

  CS_LOW();
  if (HAL_SPI_Transmit(&KSZ_SPI, &cmd, 1, HAL_MAX_DELAY) != HAL_OK) { CS_HIGH(); return false; }
  if (HAL_SPI_Transmit_DMA(&KSZ_SPI, (uint8_t*)src, length) != HAL_OK) { CS_HIGH(); return false; }
  if (osSemaphoreAcquire(s_spi_dma_sem, KSZ_SPI_DMA_TIMEOUT_MS) != osOK) {
    printf("[KSZ] fifo_write_dma: DMA timeout after %ums (len=%u)\r\n", KSZ_SPI_DMA_TIMEOUT_MS, length);
    HAL_SPI_DMAStop(&KSZ_SPI);
    CS_HIGH();
    return false;
  }
  CS_HIGH();
  return true;
}

static void configure_queues(void)
{
  /* TX frame data pointer: auto-increment on every FIFO write */
  ksz_write_reg(KSZ_REG_TXFDPR, KSZ_FDPR_AUTO_INC);

  /* TXCR: checksums + padding + CRC + flow — TX not yet enabled */
  ksz_write_reg(KSZ_REG_TXCR,
      KSZ_TXCR_ICMP_CHKSUM | KSZ_TXCR_UDP_CHKSUM |
      KSZ_TXCR_TCP_CHKSUM  | KSZ_TXCR_IP_CHKSUM  |
      KSZ_TXCR_FLOW_EN     | KSZ_TXCR_PAD_EN      | KSZ_TXCR_CRC_EN);

  /* RX frame data pointer: auto-increment */
  ksz_write_reg(KSZ_REG_RXFDPR, KSZ_FDPR_AUTO_INC);

  /* One frame per interrupt */
  ksz_write_reg(KSZ_REG_RXFCTR, 1);

  /* RXCR1: checksums + filter + flow + accept bcast/mcast/unicast — RX not yet enabled */
  ksz_write_reg(KSZ_REG_RXCR1,
      KSZ_RXCR1_UDP_CHKSUM | KSZ_RXCR1_TCP_CHKSUM | KSZ_RXCR1_IP_CHKSUM |
      KSZ_RXCR1_MAC_FILTER | KSZ_RXCR1_FLOW_EN     |
      KSZ_RXCR1_FLT_BCAST  | KSZ_RXCR1_FLT_MCAST_ALL | KSZ_RXCR1_FLT_UNICAST);

  /* RXCR2: ICMP checksum + UDP Lite + burst=frame */
  ksz_write_reg(KSZ_REG_RXCR2,
      KSZ_RXCR2_IPV6_UDP_NOCHKSUM | KSZ_RXCR2_UDP_LITE_CHKSUM |
      KSZ_RXCR2_ICMP_CHKSUM       | KSZ_RXCR2_BURST_FRAME);

  /* RXQCR: interrupt on frame count + RXQ auto-dequeue (ADRFE, bit 4).
   * Micrel Step-by-Step Guide §3 initialises RXQCR to 0x0230, i.e. with
   * ADRFE set, and its good-frame receive path (§5.1 steps 9-21) never
   * releases the frame: a good frame leaves the RXQ only because ADRFE
   * dequeues it once it has been read out completely and START is cleared.
   * Without ADRFE (and without RELEASE) the head frame is never dequeued and
   * the same frame is delivered again and again.  RELEASE stays reserved for
   * error / oversized frames.  The TX path toggles START too, but it does not
   * read an RX frame, so it does not trigger an RX dequeue (the Linux ks8851
   * driver keeps ADRFE set across TX the same way).
   * RXQCR_TWOBYTE is omitted: the driver strips exactly the 8-byte FIFO
   * header, the extra 2 alignment bytes would offset every frame. */
  ksz_write_reg(KSZ_REG_RXQCR, KSZ_RXQCR_FRAME_INT | KSZ_RXQCR_SDAUTO);

  /* Flow control watermarks */
  ksz_write_reg(KSZ_REG_FCLWR, KSZ_WATERMARK_6KB);
  ksz_write_reg(KSZ_REG_FCHWR, KSZ_WATERMARK_4KB);
}


static bool s_hw_preinit_done = false;

// ---- SPI clock selection ----
// main.c starts SPI2 at a known-safe 4.5 MHz (PCLK1 36 MHz / 8). At boot the
// clock is raised one step at a time (9 MHz, then 18 MHz, the SPI2 maximum);
// each step must pass a register self-test or the last good clock is kept.
// The KSZ8851SNL's SPI slave is asynchronous to its 25 MHz reference clock,
// so any SCLK below the datasheet limit is fine. Faster SPI also frees CPU:
// register accesses and TX use blocking (busy-wait) HAL transfers.
#ifndef KSZ_SPI_FASTEST_PRESCALER
#define KSZ_SPI_FASTEST_PRESCALER  SPI_BAUDRATEPRESCALER_2   /* 18 MHz */
#endif
#define KSZ_SPI_SELFTEST_ROUNDS    256u

static uint32_t s_spi_errors = 0;

static uint32_t prescaler_div(uint32_t presc)
{
  switch (presc) {
    case SPI_BAUDRATEPRESCALER_2: return 2u;
    case SPI_BAUDRATEPRESCALER_4: return 4u;
    case SPI_BAUDRATEPRESCALER_8: return 8u;
    case SPI_BAUDRATEPRESCALER_16: return 16u;
    case SPI_BAUDRATEPRESCALER_32: return 32u;
    case SPI_BAUDRATEPRESCALER_64: return 64u;
    case SPI_BAUDRATEPRESCALER_128: return 128u;
    default: return 256u;
  }
}

uint32_t ksz_spi_hz(void)
{
  return HAL_RCC_GetPCLK1Freq() / prescaler_div(KSZ_SPI.Init.BaudRatePrescaler);
}

uint32_t ksz_spi_error_count(void) { return s_spi_errors; }

static bool spi_set_prescaler(uint32_t presc)
{
  KSZ_SPI.Init.BaudRatePrescaler = presc;
  return HAL_SPI_Init(&KSZ_SPI) == HAL_OK;   /* state READY: reprograms CR1, no MspInit */
}

// Reads CIDER and writes/reads back MARL with changing bit patterns:
// catches corruption on MISO (CIDER, read-back) and on MOSI (write data, command).
// MARL is overwritten with the real MAC afterwards.
static bool spi_selftest(void)
{
  for (uint32_t i = 0; i < KSZ_SPI_SELFTEST_ROUNDS; i++) {
    if ((ksz_read_reg(KSZ_REG_CIDER) & KSZ_CIDER_EXPECT_MASK) != KSZ_CIDER_EXPECT) return false;
    uint16_t pat = (uint16_t)(0x5AA5u ^ (i * 0x9E37u));
    ksz_write_reg(KSZ_REG_MARL, pat);
    if (ksz_read_reg(KSZ_REG_MARL) != pat) return false;
  }
  return true;
}

static void spi_select_clock(void)
{
  uint32_t good = KSZ_SPI.Init.BaudRatePrescaler;
  if (!spi_selftest()) {
    printf("[KSZ] SPI self-test FAILED at %lu Hz (boot clock) -- check wiring\r\n",
           (unsigned long)ksz_spi_hz());
    return;
  }
  /* SPI_BAUDRATEPRESCALER_x values step by 0x08 per halving of the divider */
  while (good > KSZ_SPI_FASTEST_PRESCALER) {
    uint32_t next = good - 0x08u;
    if (!spi_set_prescaler(next) || !spi_selftest()) {
      printf("[KSZ] SPI self-test failed at %lu Hz, staying at the previous clock\r\n",
             (unsigned long)ksz_spi_hz());
      spi_set_prescaler(good);
      break;
    }
    good = next;
  }
  printf("[KSZ] SPI clock %lu Hz\r\n", (unsigned long)ksz_spi_hz());
}

bool ksz_hw_preinit(const uint8_t mac[6])
{
  /* Hardware-only init — no FreeRTOS primitives.
   * Call BEFORE tcpip_init() so the 3-second auto-neg wait runs with no
   * tcpip thread alive.  The tcpip thread fires LwIP timers that can trigger
   * configASSERT -> taskDISABLE_INTERRUPTS -> TIM2 stops -> HAL_Delay hangs.
   * EXTI0 is left disabled; ksz_init() enables it after the RX task is up. */
  HAL_NVIC_DisableIRQ(EXTI0_IRQn);

  ksz_hw_reset();
  HAL_Delay(50);

  uint16_t cider = ksz_read_reg(KSZ_REG_CIDER);
  printf("[KSZ] CIDER=0x%04X (expect 0x887x)\r\n", cider);
  if ((cider & KSZ_CIDER_EXPECT_MASK) != KSZ_CIDER_EXPECT) {
    printf("[KSZ] CIDER mismatch -- SPI wiring problem\r\n");
    return false;
  }

  spi_select_clock();

  ksz_write_reg(KSZ_REG_MARH, ((uint16_t)mac[0] << 8) | mac[1]);
  ksz_write_reg(KSZ_REG_MARM, ((uint16_t)mac[2] << 8) | mac[3]);
  ksz_write_reg(KSZ_REG_MARL, ((uint16_t)mac[4] << 8) | mac[5]);

  configure_queues();

  /* Socket LEDs: green = link, amber = activity (ksz8851.h) */
  ksz_write_reg(KSZ_REG_CGCR, ksz_read_reg(KSZ_REG_CGCR) | KSZ_CGCR_LEDSEL0);
  printf("[KSZ] CGCR=0x%04X\r\n", ksz_read_reg(KSZ_REG_CGCR));

  uint16_t p1cr_default = ksz_read_reg(KSZ_REG_P1CR);
  printf("[KSZ] P1CR default=0x%04X\r\n", p1cr_default);
  ksz_write_reg(KSZ_REG_P1CR, p1cr_default | KSZ_P1CR_AUTO_NEG_RESTART);

  /* Keep IER = 0 here. Enabling interrupts before the auto-neg wait is done
   * allows KSZ8851 to assert INT (open-drain, active LOW) as soon as the link
   * comes up — which on some boards can pull nRST low and reset the MCU.
   * ISR is cleared so any stale flags don't fire the instant we enable IER later. */
  ksz_write_reg(KSZ_REG_IER, 0);
  ksz_write_reg(KSZ_REG_ISR, KSZ_INT_ALL_CLEAR);

  ksz_write_reg(KSZ_REG_TXCR,  ksz_read_reg(KSZ_REG_TXCR)  | KSZ_TXCR_TXE);
  /* RX stays off until ksz_init(): see there */

  /* Wait 3 s for auto-neg.
   * Use vTaskDelay (FreeRTOS SysTick) instead of HAL_Delay (TIM2) — the
   * scheduler is running so SysTick is authoritative.  TIM2 can mis-fire if
   * its NVIC priority is masked by FreeRTOS BASEPRI during the first few ticks. */
  extern IWDG_HandleTypeDef hiwdg;
  printf("[KSZ] Waiting 3s for auto-neg...\r\n");
  for (uint32_t i = 0; i < 30u; i++) {
    HAL_IWDG_Refresh(&hiwdg);
    vTaskDelay(pdMS_TO_TICKS(100));
    HAL_IWDG_Refresh(&hiwdg);
  }

  printf("[KSZ] P1CR=0x%04X P1SR=0x%04X P1MBSR=0x%04X\r\n",
         ksz_read_reg(KSZ_REG_P1CR),
         ksz_read_reg(KSZ_REG_P1SR),
         ksz_read_reg(KSZ_REG_P1MBSR));

  s_hw_preinit_done = true;
  return true;
}

bool ksz_init(ksz_link_state_cb_t linkcb, const uint8_t mac[6])
{
  /* RTOS setup only.  Hardware must already be done by ksz_hw_preinit().
   * Falls back to calling ksz_hw_preinit() inline if it was skipped. */
  HAL_NVIC_DisableIRQ(EXTI0_IRQn);

  if (!s_spi_dma_sem) {
    const osSemaphoreAttr_t a = { .name = "spi_sem" };
    s_spi_dma_sem = osSemaphoreNew(1, 0, &a);
  }

  if (!s_spi_mutex) {
    const osMutexAttr_t ma = { .name = "spi_mtx" };
    s_spi_mutex = osMutexNew(&ma);
  }

  s_linkcb = linkcb;

  if (!s_hw_preinit_done) {
    if (!ksz_hw_preinit(mac)) {
      HAL_NVIC_EnableIRQ(EXTI0_IRQn);
      return false;
    }
  }

  /* Now it is safe to arm KSZ8851 interrupts: preinit is done, the EXTI0
   * handler is in place, and we are about to enable EXTI0_IRQn.  Clear any
   * events that accumulated during the auto-neg wait before unmasking. */
  ksz_write_reg(KSZ_REG_ISR, KSZ_INT_ALL_CLEAR);
  ksz_write_reg(KSZ_REG_IER,
      KSZ_INT_LINK_CHANGE | KSZ_INT_RX_DONE | KSZ_INT_TX_DONE |
      KSZ_INT_RX_STOPPED  | KSZ_INT_TX_STOPPED | KSZ_INT_SPI_ERR);

  /* Receive only from here on, after the ISR clear above. Clearing RXIS is
   * what makes the chip count the new frames into RXFCTR; frames received
   * during the auto-neg wait and cleared without reading that count stayed in
   * the queue, and every later frame was delivered only when the next one
   * arrived: pings 260 ms late or lost until the next reset, depending on
   * whether a broadcast happened to fall into those 3 s. */
  ksz_write_reg(KSZ_REG_RXCR1, ksz_read_reg(KSZ_REG_RXCR1) | KSZ_RXCR1_RXE);

  HAL_NVIC_EnableIRQ(EXTI0_IRQn);
  return true;
}

bool ksz_link_is_up(void)
{
  /* Use P1SR (KSZ-specific status) — same register the original F030 driver uses.
   * PORT_STATUS_LINK_GOOD = 0x0020 (bit 5). */
  uint16_t p1sr = ksz_read_reg(KSZ_REG_P1SR);
  return (p1sr & KSZ_P1SR_LINK_GOOD) != 0;
}

// ----- Frame TX path -----
// KSZ8851 TX procedure (per datasheet §3.9 "Transmit Procedure"):
//   1. Write TXFDPR with auto-increment to reset the TX FIFO pointer.
//   2. Set RXQCR bit 3 (KSZ_RXQCR_START) to enable QMU DMA transfer.
//      This shared bit gates FIFO access for BOTH TX and RX; without it
//      the chip ignores the 0xC0 FIFO-write command and the TX FIFO stays
//      at its power-on value (0x55), producing all-0x55 frames on the wire.
//   3. In ONE CS window: send 0xC0 opcode + 4-byte TX header + frame + DWORD pad.
//   4. Clear RXQCR bit 3 to end DMA mode.
//   5. Set TXQCR bit 0 (TXQE) to kick the transmitter; wait for it to self-clear.
//
// Blocking HAL_SPI_Transmit is used (not DMA) because HAL_SPI_Transmit_DMA
// (TX-only) leaves the RX FIFO drained only by the DMA, which does not read
// the RX shift register, causing OVR after a few bytes and aborting the DMA.
bool ksz_tx_frame(const uint8_t* frame, uint16_t len)
{
  if (len < 14 || len > 1536) return false;

  osMutexAcquire(s_spi_mutex, osWaitForever);

  ksz_write_reg(KSZ_REG_TXFDPR, KSZ_FDPR_AUTO_INC);

  /* Step 2: enable QMU DMA transfer before the FIFO write */
  uint16_t rxqcr = ksz_read_reg(KSZ_REG_RXQCR);
  ksz_write_reg(KSZ_REG_RXQCR, rxqcr | KSZ_RXQCR_START);

  /* [opcode(1)] [ctrl_low(1)] [ctrl_high(1)] [byte_cnt_lo(1)] [byte_cnt_hi(1)] */
  uint8_t cmd_hdr[5] = {
    KSZ_OP_FIFO_WRITE,
    0x00,               /* TX ctrl low:  no TXIC, frame ID = 0 */
    0x00,               /* TX ctrl high: reserved              */
    (uint8_t)len,       /* byte count low                      */
    (uint8_t)(len >> 8) /* byte count high                     */
  };
  static const uint8_t s_pad[3] = {0, 0, 0};
  uint8_t pad_len = (uint8_t)((4u - ((uint32_t)len & 3u)) & 3u);

  bool ok = false;
  CS_LOW();
  if (HAL_SPI_Transmit(&KSZ_SPI, cmd_hdr, sizeof(cmd_hdr), HAL_MAX_DELAY) != HAL_OK) goto done;
  if (HAL_SPI_Transmit(&KSZ_SPI, (uint8_t*)frame, len, HAL_MAX_DELAY) != HAL_OK) goto done;
  if (pad_len && HAL_SPI_Transmit(&KSZ_SPI, (uint8_t*)s_pad, pad_len, HAL_MAX_DELAY) != HAL_OK) goto done;
  ok = true;
done:
  CS_HIGH();

  /* Step 4: disable QMU DMA transfer */
  ksz_write_reg(KSZ_REG_RXQCR, rxqcr);   /* restore original RXQCR (clears START bit) */

  if (ok) {
    /* Step 5: kick the transmitter and wait for it to complete */
    ksz_write_reg(KSZ_REG_TXQCR, ksz_read_reg(KSZ_REG_TXQCR) | KSZ_TXQCR_TXQE);
    ksz_wait_bit_clear(KSZ_REG_TXQCR, KSZ_TXQCR_TXQE, "tx_frame TXQE");
  }

  osMutexRelease(s_spi_mutex);
  return ok;
}

// ----- Frame RX path -----
// Returns Ethernet frame length (>= 14) copied into dst, or 0 if none.
//
// FIFO layout after 0x80 command:
//   [4 dummy] [2 status] [2 byte-count] [frame data, DWORD-aligned]
//
// KSZ8851 receive procedure (Micrel Step-by-Step Guide §5.1):
//   Phase A — only when the software frame counter has run out:
//     1. Read ISR; if RXIS is not set there is nothing new -> return 0
//     2. Clear ISR[RXIS]  -> chip latches the frame count into RXFCTR
//     3. Read RXFCTR[15:8] -> software pending count N
//     RXFCTR is read ONLY right after clearing RXIS: re-reading it later
//     returns the old count and made the driver chase frames that were
//     already consumed (endless RELEASE/retry loop on an empty queue).
//     ksz_process_isr() therefore leaves RXIS alone.
//   Phase B — for each of the N frames:
//     4. Read RXFHSR / RXFHBCR (byte count includes the 4-byte CRC)
//     5. Error frame (RXFV clear or any error bit) or too big -> RELEASE
//     6. RXFDPR auto-inc, set START, read header + DWORD-aligned frame,
//        clear START -> ADRFE dequeues the frame (see configure_queues)
//     7. Return the frame without its CRC.
#define KSZ_FIFO_RX_HDR 8u  /* 4 dummy + 2 status + 2 byte-count */

static uint8_t s_rx_pending = 0;  /* frames left from last RXFCTR snapshot */

/* RXFHSR error bits per guide §5.1 step 7: bits 0,1,2,4,10,11,12,13 */
#define KSZ_RXFHSR_VALID   0x8000u
#define KSZ_RXFHSR_ERRORS  0x3C17u
#define KSZ_RX_CRC_LEN     4u

int ksz_rx_frame(uint8_t* dst, uint16_t maxlen)
{
  osMutexAcquire(s_spi_mutex, osWaitForever);

retry:
  /* Phase A: refresh the hardware snapshot when our software counter is exhausted */
  if (s_rx_pending == 0) {
    uint16_t isr = ksz_read_reg(KSZ_REG_ISR);
    if (!(isr & KSZ_INT_RX_DONE)) {                  /* nothing received since last latch */
      osMutexRelease(s_spi_mutex);
      return 0;
    }
    ksz_write_reg(KSZ_REG_ISR, KSZ_INT_RX_DONE);     /* clear RXIS -> chip latches RXFCTR */
    uint16_t rxfctr = ksz_read_reg(KSZ_REG_RXFCTR);
    s_rx_pending = (uint8_t)(rxfctr >> 8);
    if (s_rx_pending == 0) {
      osMutexRelease(s_spi_mutex);
      return 0;
    }
  }

  /* Phase B: consume the head frame */
  uint16_t fhsr = ksz_read_reg(KSZ_REG_RXFHSR);
  uint16_t len  = ksz_read_reg(KSZ_REG_RXFHBCR) & KSZ_RXFHBCR_LEN_MASK;
  s_rx_pending--;

  uint16_t len_dw = (uint16_t)(((uint32_t)len + 3u) & ~3u);
  uint16_t total  = len_dw + KSZ_FIFO_RX_HDR;

  if (!(fhsr & KSZ_RXFHSR_VALID) || (fhsr & KSZ_RXFHSR_ERRORS) ||
      (len < 14u + KSZ_RX_CRC_LEN) || (total > maxlen)) {
    /* Bad / oversized frame — release it (advances queue to next frame) */
    ksz_write_reg(KSZ_REG_RXQCR, ksz_read_reg(KSZ_REG_RXQCR) | KSZ_RXQCR_RELEASE);
    ksz_wait_bit_clear(KSZ_REG_RXQCR, KSZ_RXQCR_RELEASE, "rx_frame RELEASE(bad)");
    goto retry;   /* next frame of the batch; Phase A again if the batch is done */
  }

  /* Step 6: DMA-read the FIFO */
  ksz_write_reg(KSZ_REG_RXFDPR, KSZ_FDPR_AUTO_INC);
  ksz_write_reg(KSZ_REG_RXQCR, ksz_read_reg(KSZ_REG_RXQCR) | KSZ_RXQCR_START);

  if (!ksz_fifo_read_dma(dst, total)) {
    ksz_write_reg(KSZ_REG_RXQCR, ksz_read_reg(KSZ_REG_RXQCR) & ~KSZ_RXQCR_START);
    ksz_write_reg(KSZ_REG_RXQCR, ksz_read_reg(KSZ_REG_RXQCR) | KSZ_RXQCR_RELEASE);
    ksz_wait_bit_clear(KSZ_REG_RXQCR, KSZ_RXQCR_RELEASE, "rx_frame RELEASE(dma-fail)");
    osMutexRelease(s_spi_mutex);
    return 0;
  }

  /* End DMA. With ADRFE set (configure_queues), clearing START after the
   * whole frame was read dequeues it (guide §5.1 step 21). No RELEASE here:
   * RELEASE would discard the *next*, unread frame. */
  ksz_write_reg(KSZ_REG_RXQCR, ksz_read_reg(KSZ_REG_RXQCR) & ~KSZ_RXQCR_START);

  osMutexRelease(s_spi_mutex);

  len = (uint16_t)(len - KSZ_RX_CRC_LEN);         /* guide §5.1 step 22: drop CRC */
  memmove(dst, dst + KSZ_FIFO_RX_HDR, len);
  return (int)len;
}

// ---- EXTI ISR entry point ----
// Called from HAL_GPIO_EXTI_Callback (ISR context).
// MUST NOT touch SPI here — blocking SPI from ISR races with DMA in rx_task.
// Just set the flag; ksz_process_isr() does the real work from task context.
void ksz_exti_isr(void)
{
  s_rx_irq_flag = true;
}

// ---- Deferred ISR processing (call from task context, never from ISR) ----
void ksz_process_isr(void)
{
  if (!s_rx_irq_flag) return;
  s_rx_irq_flag = false;

  osMutexAcquire(s_spi_mutex, osWaitForever);
  uint16_t isr = ksz_read_reg(KSZ_REG_ISR);
  /* Clear everything except RXIS: ksz_rx_frame() clears RXIS itself right
   * before reading RXFCTR, which is what latches the frame count. */
  uint16_t ack = (uint16_t)(isr & ~KSZ_INT_RX_DONE);
  if (ack) ksz_write_reg(KSZ_REG_ISR, ack);
  if (isr & KSZ_INT_SPI_ERR) {                     /* chip saw a malformed SPI transfer */
    s_spi_errors++;
    if (s_spi_errors <= 5u || s_spi_errors % 100u == 0u)
      printf("[KSZ] SPI error #%lu flagged by chip at %lu Hz\r\n",
             (unsigned long)s_spi_errors, (unsigned long)ksz_spi_hz());
  }
  bool link_change = (isr & KSZ_INT_LINK_CHANGE) != 0;
  bool link_up = link_change ? ksz_link_is_up() : false;
  osMutexRelease(s_spi_mutex);

  if (link_change && s_linkcb) {
    s_linkcb(link_up);
  }
}

#define KSZ_IER_ENABLE_MASK \
  (KSZ_INT_LINK_CHANGE | KSZ_INT_RX_DONE | KSZ_INT_TX_DONE | \
   KSZ_INT_RX_STOPPED  | KSZ_INT_TX_STOPPED | KSZ_INT_SPI_ERR)

void ksz_irq_mask(void)
{
  osMutexAcquire(s_spi_mutex, osWaitForever);
  ksz_write_reg(KSZ_REG_IER, 0);
  osMutexRelease(s_spi_mutex);
}

void ksz_irq_unmask(void)
{
  osMutexAcquire(s_spi_mutex, osWaitForever);
  ksz_write_reg(KSZ_REG_IER, KSZ_IER_ENABLE_MASK);
  osMutexRelease(s_spi_mutex);
}
