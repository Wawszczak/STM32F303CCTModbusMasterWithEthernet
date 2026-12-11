/*
 * ksz_mock.h — register-level model of the KSZ8851SNL as seen over SPI.
 *
 * The model follows Micrel's "KSZ8851SNL Step-by-Step Programmer's Guide"
 * (KSZ8851-step-by-step.pdf in the repo root), not the driver:
 *  - RXQ holds whole frames; RXFHSR/RXFHBCR describe the head frame.
 *  - RXFHBCR byte count includes the 4-byte CRC (guide §5.1 step 22).
 *  - RXFCTR[15:8] is the frame count latched when ISR.RXIS is cleared
 *    (guide §5.1 steps 3-4: clear RXIS, then read RXFCTR).
 *  - A good frame leaves the RXQ only when RXQCR.ADRFE (0x0010, "RXQ
 *    auto-dequeue", set by the guide's init value 0x0230) is enabled and the
 *    frame was read out completely before RXQCR.START is cleared.
 *  - RXQCR.RELEASE (0x0001) drops the head frame; it self-clears.
 *  - While RXQCR.START is set the host must not touch other registers
 *    (guide §4 footnote 2); such accesses are counted as violations.
 *
 * Anything the guide does not pin down is modelled conservatively and is
 * re-checked on real hardware by the HIL tests (H3/H4).
 */
#pragma once
#include <stdint.h>

#define MOCK_MAX_FRAMES 256
#define MOCK_FRAME_MAX  1600

typedef struct {
    uint16_t status;                 /* RXFHSR */
    uint16_t bytecount;              /* RXFHBCR: payload + 4 CRC */
    uint8_t  data[MOCK_FRAME_MAX];
} MockRxFrame;

typedef struct {
    uint16_t len;
    uint16_t ctrl;
    uint8_t  data[MOCK_FRAME_MAX];
} MockTxFrame;

typedef struct {
    int reg_access_during_dma;       /* guide violation */
    int fifo_access_without_start;   /* chip would ignore / return junk */
    int releases;                    /* RELEASE commands issued */
    int releases_on_empty_queue;
    int auto_dequeues;
    int start_cleared_partial_read;  /* START cleared mid-frame */
    int spi_transactions;            /* CS low->high cycles */
    int rx_overflow;                 /* frames dropped: RXQ (12 KB) full */
    int rx_accepted;                 /* frames stored in RXQ */
    int spi_corrupted_reads;         /* register reads garbled by the SI model */
    int tx_dma_meminc_on_read;       /* FIFO read with TX DMA walking memory */
    int tx_dma_meminc_left_off;      /* other transfer with TX DMA MemInc still off */
    uint32_t rxq_peak_bytes;
    uint64_t dma_ns;                 /* total time spent in SPI DMA */
} MockStats;

/* ---- simulated time (used by the timing simulation in netsim.c) ----
 * Every SPI byte costs 8 / mock_spi_hz, every CS window mock_cs_overhead_ns
 * (HAL call + GPIO). The unit tests ignore time; netsim drives it. */
extern uint64_t mock_now_ns;
extern uint32_t mock_spi_hz;             /* default 4.5 MHz = PCLK1 36 MHz / 8 */
extern uint32_t mock_cs_overhead_ns;     /* default 2 us */
extern uint32_t mock_rxq_capacity;       /* default 12288 B (KSZ8851SNL RXQ) */
/* Board signal-integrity model: above mock_spi_max_ok_hz every
 * mock_spi_err_period-th register read returns a flipped bit (MISO glitch).
 * Defaults: 18 MHz (no errors at any SPI2 clock), period 37. */
extern uint32_t mock_spi_max_ok_hz;
extern uint32_t mock_spi_err_period;
/* called at the start of every SPI transaction: lets the network side
 * push frames whose arrival time has passed into the RXQ */
extern void (*mock_time_hook)(void);
/* called for every frame the driver transmits */
extern void (*mock_tx_hook)(const MockTxFrame *f);
int      mock_irq_pending(void);         /* INTRN asserted: ISR & IER != 0 */
uint32_t mock_rxq_bytes(void);

void     mock_reset(void);
int      mock_inject_rx(const uint8_t *payload, uint16_t len, uint16_t status); /* 0 = RXQ full */
int      mock_rxq_count(void);
uint16_t mock_reg(uint16_t reg);
void     mock_set_reg(uint16_t reg, uint16_t val);
void     mock_dma_fail_next(void);

extern MockStats   mock_stats;
extern MockTxFrame mock_tx[MOCK_MAX_FRAMES];
extern int         mock_tx_count;

#define MOCK_RX_GOOD 0x8000u         /* RXFHSR.RXFV */
