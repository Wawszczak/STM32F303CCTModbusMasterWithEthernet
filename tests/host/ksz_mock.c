/*
 * ksz_mock.c — KSZ8851SNL SPI/QMU model + HAL / CMSIS-RTOS stubs for host tests.
 * See ksz_mock.h for the behaviour contract and its source (Micrel guide).
 */
#include "ksz_mock.h"
#include "stm32f3xx_hal.h"
#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include <string.h>

/* Register addresses / bits used by the model (chip facts, not driver macros). */
#define R_TXQCR  0x80
#define R_RXQCR  0x82
#define R_TXFDPR 0x84
#define R_RXFDPR 0x86
#define R_RXFHSR 0x7C
#define R_RXFHBCR 0x7E
#define R_ISR    0x92
#define R_RXFCTR 0x9C
#define R_RXCR1  0x74
#define R_CIDER  0xC0
#define R_P1SR   0xF8

#define RXQCR_RELEASE 0x0001
#define RXQCR_START   0x0008
#define RXQCR_ADRFE   0x0010
#define ISR_RXIS      0x2000
#define TXQCR_TXQE    0x0001

GPIO_TypeDef stub_gpioa, stub_gpiob;
static DMA_Channel_TypeDef spi2_tx_ch;
static DMA_HandleTypeDef   hdma_spi2_tx = { &spi2_tx_ch };
SPI_HandleTypeDef hspi2 = { .hdmatx = &hdma_spi2_tx };
IWDG_HandleTypeDef hiwdg;

MockStats   mock_stats;
uint64_t mock_now_ns;
uint32_t mock_spi_hz = 4500000u;
uint32_t mock_cs_overhead_ns = 2000u;
uint32_t mock_rxq_capacity = 12288u;
uint32_t mock_spi_max_ok_hz = 18000000u;
uint32_t mock_spi_err_period = 37u;
static uint32_t reg_reads;
void (*mock_time_hook)(void);
void (*mock_tx_hook)(const MockTxFrame *f);
#define R_IER 0x90
MockTxFrame mock_tx[MOCK_MAX_FRAMES];
int         mock_tx_count;

static uint16_t regs[128];                 /* index = reg / 2 */
static MockRxFrame rxq[MOCK_MAX_FRAMES];
static int      rxq_n;
static uint8_t  rxfctr_latched;
static uint32_t rx_new;                    /* frames since RXIS was last cleared */
static uint32_t rx_bytes_read;             /* FIFO bytes read in this START window */
static uint8_t  txbuf[MOCK_FRAME_MAX + 8];
static uint32_t txbuf_n;
static int      dma_fail_next;
static uint32_t rxq_bytes;
static int      in_hook;

static uint32_t frame_space(uint16_t bytecount) { return 4u + ((bytecount + 3u) & ~3u); }
static void spend_bytes(uint32_t n)
{
    mock_now_ns += (uint64_t)n * 8u * 1000000000u / mock_spi_hz;
}

/* SPI transaction state */
static int      cs_low;
static uint32_t xfer_pos;
static uint8_t  cmd0, cmd1;
static enum { X_NONE, X_REG_RD, X_REG_WR, X_FIFO_RD, X_FIFO_WR } xfer;
static uint16_t xreg, xval;

/* ------------------------------------------------------------------ model */
void mock_reset(void)
{
    memset(regs, 0, sizeof regs);
    memset(&mock_stats, 0, sizeof mock_stats);
    rxq_n = 0; rxfctr_latched = 0; rx_new = 0; rx_bytes_read = 0; rxq_bytes = 0;
    txbuf_n = 0; mock_tx_count = 0; dma_fail_next = 0;
    cs_low = 0; xfer = X_NONE;
    reg_reads = 0;
    hspi2.Init.BaudRatePrescaler = SPI_BAUDRATEPRESCALER_8;   /* as MX_SPI2_Init */
    spi2_tx_ch.CCR = DMA_CCR_MINC;                             /* as HAL_SPI_MspInit */
    mock_spi_hz = 4500000u;
    regs[R_CIDER / 2] = 0x8872;
    regs[R_P1SR / 2]  = 0x0020;            /* link good */
}

uint16_t mock_reg(uint16_t reg)            { return regs[(reg & 0xFE) / 2]; }
void mock_set_reg(uint16_t reg, uint16_t v) { regs[(reg & 0xFE) / 2] = v; }
int  mock_rxq_count(void)                  { return rxq_n; }
uint32_t mock_rxq_bytes(void)              { return rxq_bytes; }
int  mock_irq_pending(void)                { return (regs[0x92 / 2] & regs[R_IER / 2]) != 0; }
void mock_dma_fail_next(void)              { dma_fail_next = 1; }

int mock_inject_rx(const uint8_t *payload, uint16_t len, uint16_t status)
{
    if (!(regs[R_RXCR1 / 2] & 0x0001u)) return 0;   /* RXE off: the MAC takes nothing */
    uint32_t need = frame_space((uint16_t)(len + 4));
    if (rxq_n >= MOCK_MAX_FRAMES || rxq_bytes + need > mock_rxq_capacity) {
        mock_stats.rx_overflow++;
        return 0;
    }
    rxq_bytes += need;
    if (rxq_bytes > mock_stats.rxq_peak_bytes) mock_stats.rxq_peak_bytes = rxq_bytes;
    mock_stats.rx_accepted++;
    MockRxFrame *f = &rxq[rxq_n++];
    f->status = status;
    f->bytecount = (uint16_t)(len + 4);
    memcpy(f->data, payload, len);
    memset(f->data + len, 0xCC, 4);       /* CRC bytes */
    rx_new++;
    regs[R_ISR / 2] |= ISR_RXIS;          /* threshold = 1 frame */
    return 1;
}

static void dequeue_head(void)
{
    if (rxq_n == 0) return;
    rxq_bytes -= frame_space(rxq[0].bytecount);
    memmove(&rxq[0], &rxq[1], sizeof(rxq[0]) * (size_t)(rxq_n - 1));
    rxq_n--;
}

static uint16_t reg_read(uint16_t reg)
{
    if ((regs[R_RXQCR / 2] & RXQCR_START) && reg != R_RXQCR)
        mock_stats.reg_access_during_dma++;
    switch (reg) {
    case R_RXFHSR:  return rxq_n ? rxq[0].status : 0;
    case R_RXFHBCR: return rxq_n ? rxq[0].bytecount : 0;
    case R_RXFCTR:  return (uint16_t)((rxfctr_latched << 8) | (regs[reg / 2] & 0xFF));
    default:        return regs[reg / 2];
    }
}

static void tx_commit(void)
{
    if (txbuf_n < 4 || mock_tx_count >= MOCK_MAX_FRAMES) return;
    MockTxFrame *t = &mock_tx[mock_tx_count++];
    t->ctrl = (uint16_t)(txbuf[0] | (txbuf[1] << 8));
    t->len  = (uint16_t)(txbuf[2] | (txbuf[3] << 8));
    uint32_t avail = txbuf_n - 4;
    memcpy(t->data, txbuf + 4, avail < t->len ? avail : t->len);
    txbuf_n = 0;
    if (mock_tx_hook) mock_tx_hook(t);
    if (mock_tx_count >= MOCK_MAX_FRAMES - 1) mock_tx_count = 0;   /* ring for long sims */
}

static void reg_write(uint16_t reg, uint16_t v)
{
    uint16_t old = regs[reg / 2];
    if ((regs[R_RXQCR / 2] & RXQCR_START) && reg != R_RXQCR)
        mock_stats.reg_access_during_dma++;

    switch (reg) {
    case R_ISR:                                   /* write-1-to-clear */
        /* Measured on the chip (2026-12-22): the count covers the frames since
         * the last clear, not the whole queue. Clear RXIS without reading the
         * frames and the driver stays that many frames behind for good. */
        if ((v & ISR_RXIS) && (old & ISR_RXIS)) {
            rxfctr_latched = (uint8_t)rx_new;
            rx_new = 0;
        }
        regs[reg / 2] = (uint16_t)(old & ~v);
        return;
    case R_RXQCR: {
        if (v & RXQCR_RELEASE) {
            mock_stats.releases++;
            if (rxq_n == 0) mock_stats.releases_on_empty_queue++;
            dequeue_head();
            v &= (uint16_t)~RXQCR_RELEASE;        /* self-clearing */
        }
        int was = (old & RXQCR_START) != 0, now = (v & RXQCR_START) != 0;
        if (!was && now) { rx_bytes_read = 0; }
        if (was && !now && rx_bytes_read > 0 && rxq_n > 0) {
            uint32_t need = 8u + ((rxq[0].bytecount + 3u) & ~3u);
            if (rx_bytes_read >= need) {
                if (v & RXQCR_ADRFE) { mock_stats.auto_dequeues++; dequeue_head(); }
            } else {
                mock_stats.start_cleared_partial_read++;
            }
        }
        regs[reg / 2] = v;
        return;
    }
    case R_TXQCR:
        if (v & TXQCR_TXQE) tx_commit();
        regs[reg / 2] = (uint16_t)(v & ~TXQCR_TXQE);
        return;
    case R_TXFDPR:
        txbuf_n = 0;
        regs[reg / 2] = v;
        return;
    case R_CIDER: case R_RXFHSR: case R_RXFHBCR:
        return;                                    /* read-only */
    default:
        regs[reg / 2] = v;
    }
}

static uint8_t fifo_rd_byte(void)
{
    uint32_t k = rx_bytes_read++;
    if (rxq_n == 0) return 0;
    const MockRxFrame *f = &rxq[0];
    if (k < 4) return 0;
    if (k < 6) return (uint8_t)(k == 4 ? f->status : f->status >> 8);
    if (k < 8) return (uint8_t)(k == 6 ? f->bytecount : f->bytecount >> 8);
    k -= 8;
    return k < f->bytecount ? f->data[k] : 0;
}

static uint8_t spi_byte(uint8_t out)
{
    uint8_t in = 0;
    uint32_t p = xfer_pos++;
    if (p == 0) {
        cmd0 = out;
        if ((out & 0xC0) == 0x80) {
            xfer = X_FIFO_RD;
            if (!(regs[R_RXQCR / 2] & RXQCR_START)) mock_stats.fifo_access_without_start++;
        } else if ((out & 0xC0) == 0xC0) {
            xfer = X_FIFO_WR;
            if (!(regs[R_RXQCR / 2] & RXQCR_START)) mock_stats.fifo_access_without_start++;
        } else {
            xfer = (out & 0x40) ? X_REG_WR : X_REG_RD;
        }
        return 0;
    }
    switch (xfer) {
    case X_REG_RD:
    case X_REG_WR:
        if (p == 1) {
            cmd1 = out;
            uint16_t cmd = (uint16_t)((cmd0 << 8) | cmd1);
            uint16_t be  = (uint16_t)((cmd >> 10) & 0xF);
            xreg = (uint16_t)(((cmd & 0x3F0) >> 2) | (be == 0xC ? 2 : 0));
            if (xfer == X_REG_RD) {
                xval = reg_read(xreg);
                if (mock_spi_hz > mock_spi_max_ok_hz && ++reg_reads % mock_spi_err_period == 0) {
                    xval ^= 0x0100;               /* MISO glitch: the chip's register is unaffected */
                    mock_stats.spi_corrupted_reads++;
                }
            }
        } else if (p == 2) {
            if (xfer == X_REG_RD) in = (uint8_t)xval;
            else xval = out;
        } else if (p == 3) {
            if (xfer == X_REG_RD) in = (uint8_t)(xval >> 8);
            else reg_write(xreg, (uint16_t)(xval | (out << 8)));
        }
        break;
    case X_FIFO_RD:
        in = fifo_rd_byte();
        break;
    case X_FIFO_WR:
        if (txbuf_n < sizeof txbuf) txbuf[txbuf_n++] = out;
        break;
    default:
        break;
    }
    return in;
}

static void spi_run(const uint8_t *tx, uint8_t *rx, uint16_t n)
{
    spend_bytes(n);
    for (uint16_t i = 0; i < n; i++) {
        uint8_t in = spi_byte(tx ? tx[i] : 0);
        if (rx) rx[i] = in;
    }
}

/* ------------------------------------------------------------------ HAL */
void HAL_GPIO_WritePin(GPIO_TypeDef *port, uint16_t pin, GPIO_PinState s)
{
    if (port == GPIOB && pin == GPIO_PIN_12) {
        if (s == GPIO_PIN_RESET && !cs_low) {
            mock_now_ns += mock_cs_overhead_ns;
            if (mock_time_hook && !in_hook) { in_hook = 1; mock_time_hook(); in_hook = 0; }
            cs_low = 1; xfer_pos = 0; xfer = X_NONE;
        }
        else if (s == GPIO_PIN_SET && cs_low) { cs_low = 0; mock_stats.spi_transactions++; }
    }
}
uint32_t HAL_RCC_GetPCLK1Freq(void) { return 36000000u; }
HAL_StatusTypeDef HAL_SPI_Init(SPI_HandleTypeDef *h)
{
    mock_spi_hz = HAL_RCC_GetPCLK1Freq() >> (1u + (h->Init.BaudRatePrescaler >> 3));
    return HAL_OK;
}
static void check_meminc_restored(void)
{
    if (!(spi2_tx_ch.CCR & DMA_CCR_MINC)) mock_stats.tx_dma_meminc_left_off++;
}
HAL_StatusTypeDef HAL_SPI_Transmit(SPI_HandleTypeDef *h, uint8_t *tx, uint16_t n, uint32_t to)
{ (void)h; (void)to; if (n > 1) check_meminc_restored(); spi_run(tx, NULL, n); return HAL_OK; }
HAL_StatusTypeDef HAL_SPI_TransmitReceive(SPI_HandleTypeDef *h, uint8_t *tx, uint8_t *rx, uint16_t n, uint32_t to)
{ (void)h; (void)to; check_meminc_restored(); spi_run(tx, rx, n); return HAL_OK; }
HAL_StatusTypeDef HAL_SPI_TransmitReceive_DMA(SPI_HandleTypeDef *h, uint8_t *tx, uint8_t *rx, uint16_t n)
{
    if ((spi2_tx_ch.CCR & DMA_CCR_MINC) && n > 1) mock_stats.tx_dma_meminc_on_read++;
    static uint8_t repeated[MOCK_FRAME_MAX + 64];
    if (!(spi2_tx_ch.CCR & DMA_CCR_MINC) && n <= sizeof repeated) {  /* DMA re-reads one byte */
        memset(repeated, tx[0], n);
        tx = repeated;
    }
    if (dma_fail_next) { dma_fail_next = 0; spi_run(tx, rx, (uint16_t)(n / 2)); return HAL_ERROR; }
    uint64_t t0 = mock_now_ns;
    spi_run(tx, rx, n);
    mock_stats.dma_ns += mock_now_ns - t0;
    HAL_SPI_TxRxCpltCallback(h);
    return HAL_OK;
}
HAL_StatusTypeDef HAL_SPI_Transmit_DMA(SPI_HandleTypeDef *h, uint8_t *tx, uint16_t n)
{ spi_run(tx, NULL, n); HAL_SPI_TxCpltCallback(h); return HAL_OK; }
HAL_StatusTypeDef HAL_SPI_DMAStop(SPI_HandleTypeDef *h) { (void)h; return HAL_OK; }
void HAL_Delay(uint32_t ms) { mock_now_ns += (uint64_t)ms * 1000000u; }
void HAL_NVIC_EnableIRQ(IRQn_Type i) { (void)i; }
void HAL_NVIC_DisableIRQ(IRQn_Type i) { (void)i; }
HAL_StatusTypeDef HAL_IWDG_Refresh(IWDG_HandleTypeDef *h) { (void)h; return HAL_OK; }

/* ------------------------------------------------------------------ RTOS */
static int dummy_obj;
osSemaphoreId_t osSemaphoreNew(uint32_t m, uint32_t i, const osSemaphoreAttr_t *a) { (void)m; (void)i; (void)a; return &dummy_obj; }
osStatus_t osSemaphoreAcquire(osSemaphoreId_t s, uint32_t t) { (void)s; (void)t; return osOK; }
osStatus_t osSemaphoreRelease(osSemaphoreId_t s) { (void)s; return osOK; }
osMutexId_t osMutexNew(const osMutexAttr_t *a) { (void)a; return &dummy_obj; }
osStatus_t osMutexAcquire(osMutexId_t m, uint32_t t) { (void)m; (void)t; return osOK; }
osStatus_t osMutexRelease(osMutexId_t m) { (void)m; return osOK; }
/* +1 us per call: models call overhead and guarantees polling loops progress */
uint32_t osKernelGetTickCount(void) { mock_now_ns += 1000u; return (uint32_t)(mock_now_ns / 1000000u); }
void vTaskDelay(uint32_t t) { mock_now_ns += (uint64_t)t * 1000000u; }
