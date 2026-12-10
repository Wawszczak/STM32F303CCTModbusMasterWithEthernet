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

#define MOCK_MAX_FRAMES 32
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
} MockStats;

void     mock_reset(void);
void     mock_inject_rx(const uint8_t *payload, uint16_t len, uint16_t status);
int      mock_rxq_count(void);
uint16_t mock_reg(uint16_t reg);
void     mock_set_reg(uint16_t reg, uint16_t val);
void     mock_dma_fail_next(void);

extern MockStats   mock_stats;
extern MockTxFrame mock_tx[MOCK_MAX_FRAMES];
extern int         mock_tx_count;

#define MOCK_RX_GOOD 0x8000u         /* RXFHSR.RXFV */
