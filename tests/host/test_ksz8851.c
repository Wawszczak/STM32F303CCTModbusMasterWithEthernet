/*
 * Host tests for Core/Src/ksz8851.c against the KSZ8851SNL model in ksz_mock.c.
 * Each case runs in a forked child so the driver's static state starts clean.
 */
#include "test.h"
#include "ksz_mock.h"
#include "ksz8851.h"
#include <stdlib.h>

static const uint8_t MAC[6] = {0x02, 0x19, 0x00, 0x2A, 0x00, 0x01};
static uint8_t rxbuf[1600];

static void make_frame(uint8_t *f, uint16_t len, uint8_t seed)
{
    for (uint16_t i = 0; i < len; i++) f[i] = (uint8_t)(seed + i * 7);
    f[12] = 0x08; f[13] = 0x00;          /* ethertype IPv4 */
}

static void inject(uint16_t len, uint8_t seed, uint16_t status)
{
    uint8_t f[1600];
    make_frame(f, len, seed);
    mock_inject_rx(f, len, status);
}

static void bring_up(void)
{
    mock_reset();
    CHECK(ksz_hw_preinit(MAC));
    CHECK(ksz_init(NULL, MAC));
}

/* One rx_task iteration: deferred ISR work, then drain until empty. */
static int service(uint8_t seeds_out[], int max)
{
    int n = 0;
    ksz_exti_isr();
    ksz_process_isr();
    for (int guard = 0; guard < 100; guard++) {
        int len = ksz_rx_frame(rxbuf, sizeof rxbuf);
        if (len <= 0) return n;
        if (n < max) seeds_out[n] = rxbuf[0];
        n++;
    }
    CHECK(!"ksz_rx_frame never returned 0 (endless loop)");
    return n;
}

static void check_protocol_clean(void)
{
    CHECK_EQ(mock_stats.reg_access_during_dma, 0);
    CHECK_EQ(mock_stats.fifo_access_without_start, 0);
    CHECK_EQ(mock_stats.start_cleared_partial_read, 0);
    CHECK_EQ(mock_stats.releases_on_empty_queue, 0);
    CHECK_EQ(mock_stats.tx_dma_meminc_on_read, 0);
    CHECK_EQ(mock_stats.tx_dma_meminc_left_off, 0);
}

/* ------------------------------------------------------------------ cases */
static void init_programs_registers_per_guide(void)
{
    mock_reset();
    mock_set_reg(KSZ_REG_CGCR, 0x0835);                    /* chip default */
    CHECK(ksz_hw_preinit(MAC));
    CHECK_EQ(mock_reg(KSZ_REG_MARH), 0x0219);
    CHECK_EQ(mock_reg(KSZ_REG_MARM), 0x002A);
    CHECK_EQ(mock_reg(KSZ_REG_MARL), 0x0001);
    CHECK_EQ(mock_reg(KSZ_REG_IER), 0);                    /* armed later in ksz_init */
    CHECK(mock_reg(KSZ_REG_TXCR) & KSZ_TXCR_TXE);
    CHECK(!(mock_reg(KSZ_REG_RXCR1) & KSZ_RXCR1_RXE));     /* ksz_init turns RX on */
    CHECK_EQ(mock_reg(KSZ_REG_CGCR), 0x0A35);              /* 0x0835 + LEDSEL0, rest untouched */
    uint16_t rxqcr = mock_reg(KSZ_REG_RXQCR);
    CHECK(rxqcr & KSZ_RXQCR_FRAME_INT);
    CHECK(rxqcr & KSZ_RXQCR_SDAUTO);     /* guide init 0x0230: RXQ auto-dequeue */
    CHECK(!(rxqcr & KSZ_RXQCR_TWOBYTE)); /* driver strips 8-byte header only */
    CHECK(ksz_init(NULL, MAC));
    CHECK_EQ(mock_reg(KSZ_REG_IER), 0xE000 | KSZ_INT_RX_STOPPED | KSZ_INT_TX_STOPPED | KSZ_INT_SPI_ERR);
}

/* Frames on the wire during the 3 s auto-negotiation wait used to stay in the
 * queue uncounted: every later frame was then delivered only when the next
 * one came (late or lost pings, seen on hardware 2026-12-22). */
static void frames_during_link_wait_do_not_delay_later_ones(void)
{
    mock_reset();
    CHECK(ksz_hw_preinit(MAC));
    inject(60, 0x01, MOCK_RX_GOOD);
    inject(60, 0x02, MOCK_RX_GOOD);
    CHECK(ksz_init(NULL, MAC));
    CHECK(mock_reg(KSZ_REG_RXCR1) & KSZ_RXCR1_RXE);
    for (uint8_t seed = 0x31; seed < 0x35; seed++) {
        uint8_t got[4] = {0};
        inject(60, seed, MOCK_RX_GOOD);
        CHECK_EQ(service(got, 4), 1);
        CHECK_EQ(got[0], seed);
        CHECK_EQ(mock_rxq_count(), 0);
    }
    check_protocol_clean();
}

static void single_frame_payload_without_crc(void)
{
    bring_up();
    uint8_t exp[60];
    make_frame(exp, 60, 0x11);
    inject(60, 0x11, MOCK_RX_GOOD);
    int len = ksz_rx_frame(rxbuf, sizeof rxbuf);
    CHECK_EQ(len, 60);                         /* RXFHBCR includes 4 CRC bytes */
    CHECK_MEM(rxbuf, exp, 60);
    CHECK_EQ(ksz_rx_frame(rxbuf, sizeof rxbuf), 0);
    CHECK_EQ(mock_rxq_count(), 0);
    check_protocol_clean();
}

/* Regression for the "every other frame lost" / "same frame delivered N times" class. */
static void three_queued_frames_delivered_once_in_order(void)
{
    bring_up();
    inject(60, 0x10, MOCK_RX_GOOD);
    inject(342, 0x20, MOCK_RX_GOOD);            /* DHCP-sized */
    inject(98, 0x30, MOCK_RX_GOOD);
    uint8_t s[8] = {0};
    int n = service(s, 8);
    CHECK_EQ(n, 3);
    CHECK_EQ(s[0], 0x10); CHECK_EQ(s[1], 0x20); CHECK_EQ(s[2], 0x30);
    CHECK_EQ(mock_rxq_count(), 0);
    check_protocol_clean();
}

static void error_frames_released_good_ones_kept(void)
{
    bring_up();
    inject(60, 0x10, MOCK_RX_GOOD);
    inject(60, 0x20, MOCK_RX_GOOD | 0x0001);    /* CRC error */
    inject(60, 0x30, 0x0000);                   /* RXFV not set */
    inject(60, 0x40, MOCK_RX_GOOD | 0x0400);    /* bit 10 error (guide list) */
    inject(60, 0x50, MOCK_RX_GOOD);
    uint8_t s[8] = {0};
    int n = service(s, 8);
    CHECK_EQ(n, 2);
    CHECK_EQ(s[0], 0x10); CHECK_EQ(s[1], 0x50);
    CHECK_EQ(mock_stats.releases, 3);
    CHECK_EQ(mock_rxq_count(), 0);
    check_protocol_clean();
}

static void oversized_frame_released(void)
{
    bring_up();
    inject(1500, 0x10, MOCK_RX_GOOD);
    inject(60, 0x20, MOCK_RX_GOOD);
    int len = ksz_rx_frame(rxbuf, 600);
    CHECK_EQ(len, 60);
    CHECK_EQ(rxbuf[0], 0x20);
    CHECK_EQ(mock_stats.releases, 1);
    check_protocol_clean();
}

static void empty_queue_is_cheap_and_returns_zero(void)
{
    bring_up();
    int before = mock_stats.spi_transactions;
    CHECK_EQ(ksz_rx_frame(rxbuf, sizeof rxbuf), 0);
    CHECK(mock_stats.spi_transactions - before <= 4);
    CHECK_EQ(mock_stats.releases, 0);
    check_protocol_clean();
}

static void frames_after_drain_picked_up_next_service(void)
{
    bring_up();
    uint8_t s[8] = {0};
    inject(60, 0x10, MOCK_RX_GOOD);
    CHECK_EQ(service(s, 8), 1);
    inject(60, 0x20, MOCK_RX_GOOD);
    inject(60, 0x30, MOCK_RX_GOOD);
    CHECK_EQ(service(s, 8), 2);
    CHECK_EQ(s[0], 0x20); CHECK_EQ(s[1], 0x30);
    CHECK_EQ(service(s, 8), 0);                 /* idle poll: nothing, no phantom frames */
    CHECK_EQ(mock_rxq_count(), 0);
    check_protocol_clean();
}

static void frame_arriving_mid_drain_not_lost(void)
{
    bring_up();
    inject(60, 0x10, MOCK_RX_GOOD);
    inject(60, 0x20, MOCK_RX_GOOD);
    ksz_exti_isr();
    ksz_process_isr();
    CHECK_EQ(ksz_rx_frame(rxbuf, sizeof rxbuf), 60);
    inject(60, 0x30, MOCK_RX_GOOD);             /* arrives while draining */
    int got = 1;
    uint8_t s[8] = {0};
    while (ksz_rx_frame(rxbuf, sizeof rxbuf) > 0) got++;
    got += service(s, 8);                       /* next rx_task wake-up */
    CHECK_EQ(got, 3);
    CHECK_EQ(mock_rxq_count(), 0);
    check_protocol_clean();
}

static void tx_between_rx_does_not_drop_rx_head(void)
{
    bring_up();
    inject(60, 0x10, MOCK_RX_GOOD);
    inject(60, 0x20, MOCK_RX_GOOD);
    ksz_exti_isr();
    ksz_process_isr();
    CHECK_EQ(ksz_rx_frame(rxbuf, sizeof rxbuf), 60);
    CHECK_EQ(rxbuf[0], 0x10);
    uint8_t tx[42];
    make_frame(tx, sizeof tx, 0x77);
    CHECK(ksz_tx_frame(tx, sizeof tx));
    CHECK_EQ(ksz_rx_frame(rxbuf, sizeof rxbuf), 60);
    CHECK_EQ(rxbuf[0], 0x20);
    check_protocol_clean();
}

static void tx_frame_header_and_payload(void)
{
    bring_up();
    uint8_t tx[61];
    make_frame(tx, sizeof tx, 0x42);
    CHECK(ksz_tx_frame(tx, sizeof tx));
    CHECK_EQ(mock_tx_count, 1);
    CHECK_EQ(mock_tx[0].len, 61);
    CHECK_MEM(mock_tx[0].data, tx, 61);
    CHECK(!(mock_reg(KSZ_REG_RXQCR) & KSZ_RXQCR_START));
    CHECK(!ksz_tx_frame(tx, 10));               /* runt rejected */
    CHECK_EQ(mock_tx_count, 1);
    check_protocol_clean();
}

static void dma_failure_discards_frame_and_recovers(void)
{
    bring_up();
    inject(60, 0x10, MOCK_RX_GOOD);
    inject(60, 0x20, MOCK_RX_GOOD);
    ksz_exti_isr();
    ksz_process_isr();
    mock_dma_fail_next();
    CHECK_EQ(ksz_rx_frame(rxbuf, sizeof rxbuf), 0);
    CHECK_EQ(mock_rxq_count(), 1);              /* only the broken frame is gone */
    CHECK(!(mock_reg(KSZ_REG_RXQCR) & KSZ_RXQCR_START));
    int len = ksz_rx_frame(rxbuf, sizeof rxbuf);
    CHECK_EQ(len, 60);
    CHECK_EQ(rxbuf[0], 0x20);
    CHECK_EQ(mock_stats.tx_dma_meminc_left_off, 0);   /* restored on the failure path too */
    CHECK_EQ(mock_stats.tx_dma_meminc_on_read, 0);
}

static void irq_mask_unmask(void)
{
    bring_up();
    ksz_irq_mask();
    CHECK_EQ(mock_reg(KSZ_REG_IER), 0);
    ksz_irq_unmask();
    CHECK(mock_reg(KSZ_REG_IER) & KSZ_INT_RX_DONE);
    CHECK(mock_reg(KSZ_REG_IER) & KSZ_INT_LINK_CHANGE);
}

/* ---- SPI clock self-test: boot at 4.5 MHz, step up while the self-test passes ---- */
static void spi_clock_boot_selftest(uint32_t board_max_hz, uint32_t expect_hz, uint32_t expect_presc)
{
    mock_reset();
    mock_spi_max_ok_hz = board_max_hz;
    CHECK(ksz_hw_preinit(MAC));
    CHECK_EQ(ksz_spi_hz(), expect_hz);
    CHECK_EQ(mock_spi_hz, expect_hz);                      /* what the bus really runs at */
    CHECK_EQ(hspi2.Init.BaudRatePrescaler, expect_presc);
    CHECK_EQ(mock_reg(KSZ_REG_MARL), 0x0001);              /* self-test pattern replaced by the MAC */
    CHECK(mock_reg(KSZ_REG_TXCR) & KSZ_TXCR_TXE);          /* init completed after the fallback */
}

static void spi_clock_raised_to_18mhz_on_good_board(void)
{
    spi_clock_boot_selftest(18000000u, 18000000u, SPI_BAUDRATEPRESCALER_2);
    CHECK_EQ(mock_stats.spi_corrupted_reads, 0);
}

static void spi_clock_stays_at_9mhz_when_18mhz_garbles(void)
{
    spi_clock_boot_selftest(9000000u, 9000000u, SPI_BAUDRATEPRESCALER_4);
    CHECK(mock_stats.spi_corrupted_reads > 0);             /* the 18 MHz attempt was caught */
}

static void spi_clock_stays_at_boot_value_when_9mhz_garbles(void)
{
    spi_clock_boot_selftest(4500000u, 4500000u, SPI_BAUDRATEPRESCALER_8);
    CHECK(mock_stats.spi_corrupted_reads > 0);
}

static void spi_errors_flagged_by_chip_are_counted_and_acked(void)
{
    bring_up();
    CHECK_EQ(ksz_spi_error_count(), 0);
    mock_set_reg(KSZ_REG_ISR, KSZ_INT_SPI_ERR);
    ksz_exti_isr();
    ksz_process_isr();
    CHECK_EQ(ksz_spi_error_count(), 1);
    CHECK_EQ(mock_reg(KSZ_REG_ISR) & KSZ_INT_SPI_ERR, 0);
}

int main(void)
{
    RUN(init_programs_registers_per_guide);
    RUN(frames_during_link_wait_do_not_delay_later_ones);
    RUN(single_frame_payload_without_crc);
    RUN(three_queued_frames_delivered_once_in_order);
    RUN(error_frames_released_good_ones_kept);
    RUN(oversized_frame_released);
    RUN(empty_queue_is_cheap_and_returns_zero);
    RUN(frames_after_drain_picked_up_next_service);
    RUN(frame_arriving_mid_drain_not_lost);
    RUN(tx_between_rx_does_not_drop_rx_head);
    RUN(tx_frame_header_and_payload);
    RUN(dma_failure_discards_frame_and_recovers);
    RUN(irq_mask_unmask);
    RUN(spi_clock_raised_to_18mhz_on_good_board);
    RUN(spi_clock_stays_at_9mhz_when_18mhz_garbles);
    RUN(spi_clock_stays_at_boot_value_when_9mhz_garbles);
    RUN(spi_errors_flagged_by_chip_are_counted_and_acked);
    TEST_MAIN_END();
}
