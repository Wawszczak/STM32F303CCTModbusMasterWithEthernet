/*
 * ksz8851.c
 *
 *  Created on: Dec 21, 2025
 *      Author: stanislaw.wawszczak
 */



#include "ksz8851.h"
#include "cmsis_os2.h"
#include "lwip/def.h"

// ----------------- Local state -----------------
static ksz_link_state_cb_t s_linkcb = NULL;
static volatile bool s_rx_irq_flag = false;

// DMA completion sync
static osSemaphoreId_t s_spi_dma_sem;

// ---- Short helpers ----
static inline void CS_LOW(void)  { HAL_GPIO_WritePin(KSZ_CS_GPIO_Port, KSZ_CS_Pin, GPIO_PIN_RESET); }
static inline void CS_HIGH(void) { HAL_GPIO_WritePin(KSZ_CS_GPIO_Port, KSZ_CS_Pin, GPIO_PIN_SET); }

static void build_cmd(uint8_t *h, uint16_t reg, uint8_t opcode)
{
  h[0] = (uint8_t)(opcode | ((reg >> 6) & 0x3F));
  h[1] = (uint8_t)(((reg << 2) & 0xFC) | KSZ_BYTE_ENABLE_BOTH);
}

void ksz_hw_reset(void)
{
  HAL_GPIO_WritePin(KSZ_RST_GPIO_Port, KSZ_RST_Pin, GPIO_PIN_RESET);
  HAL_Delay(2);
  HAL_GPIO_WritePin(KSZ_RST_GPIO_Port, KSZ_RST_Pin, GPIO_PIN_SET);
  HAL_Delay(5);
}

uint16_t ksz_read_reg(uint16_t reg)
{
  uint8_t tx[4], rx[4];
  build_cmd(tx, reg, KSZ_OP_REG_READ);
  tx[2] = tx[3] = 0x00;

  CS_LOW();
  HAL_SPI_TransmitReceive(&KSZ_SPI, tx, rx, sizeof(tx), HAL_MAX_DELAY);
  CS_HIGH();

  return (uint16_t)((rx[3] << 8) | rx[2]);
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

// Read RX FIFO payload using DMA (single CS window)
bool ksz_fifo_read_dma(uint8_t* dst, uint16_t length)
{
  uint8_t hdr[2];
  build_cmd(hdr, 0, KSZ_OP_FIFO_READ);   // FIFO read uses the opcode; address bits ignored

  CS_LOW();
  // phase 1: send header
  if (HAL_SPI_Transmit(&KSZ_SPI, hdr, sizeof(hdr), HAL_MAX_DELAY) != HAL_OK) { CS_HIGH(); return false; }

  // phase 2: clock in payload with dummy TX (DMA)
  // Reuse TX DMA as dummy: HAL will send 0xFF if tx buffer is NULL -> not allowed,
  // so we use a static dummy byte.
  static uint8_t dummy = 0xFF;
  // Start RX DMA: TransmitReceive DMA lets us provide a dummy stream
  if (HAL_SPI_TransmitReceive_DMA(&KSZ_SPI, &dummy, dst, length) != HAL_OK) { CS_HIGH(); return false; }

  // wait
  osSemaphoreAcquire(s_spi_dma_sem, osWaitForever);
  CS_HIGH();
  return true;
}

// Write TX FIFO payload using DMA (single CS window)
bool ksz_fifo_write_dma(const uint8_t* src, uint16_t length)
{
  uint8_t hdr[2];
  build_cmd(hdr, 0, KSZ_OP_FIFO_WRITE);

  CS_LOW();
  if (HAL_SPI_Transmit(&KSZ_SPI, hdr, sizeof(hdr), HAL_MAX_DELAY) != HAL_OK) { CS_HIGH(); return false; }

  if (HAL_SPI_Transmit_DMA(&KSZ_SPI, (uint8_t*)src, length) != HAL_OK) { CS_HIGH(); return false; }
  osSemaphoreAcquire(s_spi_dma_sem, osWaitForever);
  CS_HIGH();
  return true;
}

static void enable_rx_tx_queues(void)
{
  // Clear pending
  ksz_write_reg(KSZ_REG_ISR, KSZ_INT_ALL_CLEAR);

  // Enable RX Queue engine + auto dequeue for convenience
  uint16_t rxq = ksz_read_reg(KSZ_REG_RXQCR);
  rxq |= (KSZ_RXQCR_RXFQEN | KSZ_RXQCR_SDAUTO);
  ksz_write_reg(KSZ_REG_RXQCR, rxq);

  // Enable RX/TX engines
  uint16_t rxcr1 = ksz_read_reg(KSZ_REG_RXCR1);
  rxcr1 |= (KSZ_RXCR1_RXE | KSZ_RXCR1_FLT_BCAST);
  ksz_write_reg(KSZ_REG_RXCR1, rxcr1);

  uint16_t txcr = ksz_read_reg(KSZ_REG_TXCR);
  txcr |= KSZ_TXCR_TXE;
  ksz_write_reg(KSZ_REG_TXCR, txcr);
}

bool ksz_init(ksz_link_state_cb_t linkcb)
{
  // Create DMA semaphore once
  if (!s_spi_dma_sem) {
    const osSemaphoreAttr_t a = { .name = "spi_sem" };
    s_spi_dma_sem = osSemaphoreNew(1, 0, &a);
  }

  s_linkcb = linkcb;

  ksz_hw_reset();

  // Verify CIDER (0xC0) upper nibble 0x887
  uint16_t cider = ksz_read_reg(KSZ_REG_CIDER);
  if ((cider & KSZ_CIDER_EXPECT_MASK) != KSZ_CIDER_EXPECT) {
    // visible error blink
    for (int i=0;i<6;i++){ HAL_GPIO_TogglePin(LED_GPIO_Port, LED_Pin); HAL_Delay(80); }
    return false;
  }

  // Global soft reset
  ksz_write_reg(KSZ_REG_GRR, 0x0001);
  HAL_Delay(2);

  // Program MAC if no EEPROM (sample addr 02:00:00:00:00:01)
  ksz_write_reg(KSZ_REG_MARL, 0x0001);
  ksz_write_reg(KSZ_REG_MARM, 0x0000);
  ksz_write_reg(KSZ_REG_MARH, 0x0002);

  // Enable queue engines and RX/TX
  enable_rx_tx_queues();

  // Unmask useful interrupts: LINK_CHANGE, RX_DONE, TX_DONE
  ksz_write_reg(KSZ_REG_IER, (KSZ_INT_LINK_CHANGE | KSZ_INT_RX_DONE | KSZ_INT_TX_DONE));

  return true;
}

bool ksz_link_is_up(void)
{
  uint16_t bs = ksz_read_reg(KSZ_REG_P1MBSR);
  // Basic status register: link up reflected here; exact bit depends on silicon.
  return (bs & 0x0004) != 0; // conservative: treat non-zero as up if your board toggles a specific bit.
}

// ----- Frame TX path -----
// Writes frame into TX FIFO, then triggers manual enqueue
bool ksz_tx_frame(const uint8_t* frame, uint16_t len)
{
  if (len < 14 || len > 1536) return false;

  // (1) Point TX data pointer to start (auto inc)
  ksz_write_reg(KSZ_REG_TXFDPR, 0x0000);

  // (2) QMU requires 4 bytes of control/len header before payload (see app note)
  // Many drivers push two extra bytes for alignment. Simplest: 2-byte length twice (low, high)
  uint8_t hdr[4];
  hdr[0] = (uint8_t)len;
  hdr[1] = (uint8_t)(len >> 8);
  hdr[2] = hdr[0];
  hdr[3] = hdr[1];

  if (!ksz_fifo_write_dma(hdr, sizeof(hdr))) return false;
  if (!ksz_fifo_write_dma(frame, len))       return false;

  // (3) Manual enqueue: set TXQCR.TXQE = 1 (then it auto-clears)
  uint16_t txq = ksz_read_reg(KSZ_REG_TXQCR);
  txq |= KSZ_TXQCR_TXQE;
  ksz_write_reg(KSZ_REG_TXQCR, txq);

  return true;
}

// ----- Frame RX path -----
// Returns frame length and copies into dst (<= maxlen); 0 if no frame
int ksz_rx_frame(uint8_t* dst, uint16_t maxlen)
{
  // Check if any frame is pending
  uint16_t fhsr = ksz_read_reg(KSZ_REG_RXFHSR);
  uint16_t fbcr = ksz_read_reg(KSZ_REG_RXFHBCR);
  uint16_t len  = fbcr;

  if ((fhsr == 0) || (len < 14)) return 0;
  if (len > maxlen) { // drop frame (read and toss)
    uint8_t dump[64];
    ksz_write_reg(KSZ_REG_RXFDPR, 0x0000);
    while (len) {
      uint16_t chunk = (len > sizeof(dump)) ? sizeof(dump) : len;
      (void)ksz_fifo_read_dma(dump, chunk);
      len -= chunk;
    }
    return 0;
  }

  // Move RX FD pointer to start of this frame
  ksz_write_reg(KSZ_REG_RXFDPR, 0x0000);

  // Read payload
  if (!ksz_fifo_read_dma(dst, len)) return 0;

  // Auto-dequeue is set (SDAUTO), so HW pops frame after read.
  return (int)fbcr;
}

// ---- EXTI ISR entry point ----
void ksz_exti_isr(void)
{
  s_rx_irq_flag = true;

  // Read & clear ISR
  uint16_t isr = ksz_read_reg(KSZ_REG_ISR);
  ksz_write_reg(KSZ_REG_ISR, isr);

  // Link change?
  if ((isr & KSZ_INT_LINK_CHANGE) && s_linkcb) {
    s_linkcb(ksz_link_is_up());
  }
}
