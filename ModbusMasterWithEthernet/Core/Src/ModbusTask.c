/*
 * ModbusTask.c — polls Modbus RTU slave lines round-robin and stores the
 *                values in telemetry.c, which publishes them via MQTT.
 *
 * The whole exchange runs on the USART, not on task timing. This task has
 * the lowest priority; when it sent the request with a blocking
 * HAL_UART_Transmit and toggled DE from software, any preemption by the
 * network tasks (rx_task can run for >10 ms) put a gap into the request (the
 * slave drops a frame with a >1.5-character gap) or kept DE asserted over the
 * start of the reply. On the HIL rig that showed up as a random slave timing
 * out about twice a second, each costing the full reply timeout.
 *  - DE is driven by the USART itself (RS-485 driver-enable mode, PA12 AF7),
 *    asserted just before the start bit and released right after the stop bit;
 *  - the request goes out by interrupt, so its bytes are back to back;
 *  - reception is armed in the TX-complete interrupt, i.e. the moment the
 *    last bit has left, whatever the task is doing;
 *  - idle-line detection (ReceiveToIdle) ends a short exception reply early.
 *
 * Writes (MQTT ".../set" -> mb_write.c -> ModbusTask_SubmitWrite) wait in a
 * queue and go out before the next read, at most one bus slot late. A write
 * is retried up to MB_WRITE_ATTEMPTS times unless the slave answers with an
 * exception; then the line holding that register is read back at once and
 * the register is published even if it did not change, so openHAB shows the
 * real state. After a failed write the current value is published again,
 * which takes back the state openHAB assumed for its command.
 *
 * Lines with mode "restore" (restore.h): outputs a module lost in a power cut
 * are written back, one corrective write at a time, after commands and before
 * the next scheduled read.
 *
 * Diagnostic reads (MQTT <prefix>/cmd/read, diag.h) of any register of any
 * slave go out after pending writes and before the next scheduled read; their
 * result goes back to the network task through the callback given with the
 * request. They do not touch telemetry or the poll statistics.
 */
#include "ModbusTask.h"
#include "Modbus.h"
#include "telemetry.h"
#include "ccmram.h"
#include "poll_sched.h"
#include "mb_write.h"
#include "mb_rx.h"
#include "restore.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "stm32f3xx_hal.h"
#include <string.h>
#include <stdio.h>

/* Static allocation in CCM-RAM: the 12 KB FreeRTOS heap has only ~1.1 KB
 * left once lwIP and the network tasks are up, so xTaskCreate() with a
 * 2 KB stack failed silently and Modbus never ran (found on the HIL rig).
 * CCM is CPU-only; nothing on this stack is touched by DMA (USART1 runs in
 * interrupt mode, printf goes out byte by byte). */
#define MODBUS_TASK_STACK   384u    /* words */
#define MODBUS_TASK_PRIO    (tskIDLE_PRIORITY + 2u)

static mb_stats_fn s_stats_fn;                   /* ModbusTask_OnStats() */

/* RS-485 transceiver DE (Driver Enable) on PA12 = USART1_DE (AF7).
 * Assertion/deassertion times are in 1/16 bit (oversampling 16): 1 bit each. */
#define MODBUS_DE_GPIO_Port GPIOA
#define MODBUS_DE_Pin       GPIO_PIN_12
#define MODBUS_DE_TIME      16u

extern UART_HandleTypeDef huart1;

_Static_assert(MB_UART_ERR_NOISE == HAL_UART_ERROR_NE, "mb_rx.h follows the HAL");

#define MB_WRITE_QUEUE      8u      /* commands waiting for the bus */
#define MB_WRITE_ATTEMPTS   3u

static QueueHandle_t s_wq;
static StaticQueue_t s_wq_cb;
static uint8_t       s_wq_buf[MB_WRITE_QUEUE * sizeof(MbWrite)];

static QueueHandle_t     s_rq;          /* one diagnostic read at a time */
static StaticQueue_t     s_rq_cb;
static uint8_t           s_rq_buf[sizeof(DiagRead)];
static mb_read_done_fn   s_read_done;

static TaskHandle_t      s_task;
static volatile bool     s_pause_req; /* ModbusTask_Pause(): keep off the bus */
static volatile bool     s_paused;    /* the task has seen it and is idle */
static volatile uint16_t s_rx_size;   /* bytes delivered by the last RX event */
static volatile uint8_t  s_rx_error;  /* USART error that ends the reception (overrun, framing) */
static volatile uint8_t  s_rx_noise;  /* noise flag seen in this reply; its CRC decides */
static Restore           s_restore;   /* wanted state of the outputs (restore.h) */
static uint32_t          s_noisy;     /* transactions with the noise flag since boot */
static uint8_t          *s_rx_buf;    /* armed by the TX-complete interrupt */
static uint16_t          s_rx_len;
static volatile uint8_t  s_rx_armed;
static volatile uint32_t s_err_code;  /* HAL_UART_ERROR_* of the last error (diagnostics) */
/* When the bus last went quiet, as DWT cycle count (set in the ISR the moment
 * the reply ends) and as RTOS tick (to detect CYCCNT wrap-around, ~59 s). */
static volatile uint32_t s_bus_end_cyc;
static volatile TickType_t s_bus_end_tick;
/* diagnostics of a USART error: time since the request ended, bytes in so far,
 * ISR flags at the time */
static volatile uint32_t s_txend_cyc, s_err_after_us, s_err_bytes, s_err_isr;

static inline void bus_mark_quiet_isr(void)
{
    s_bus_end_cyc = DWT->CYCCNT;
    s_bus_end_tick = xTaskGetTickCountFromISR();
}

/* ---- USART1 interrupt callbacks (HAL_UART_IRQHandler, priority 5) ---- */
void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *huart, uint16_t size)
{
    if (huart != &huart1 || s_task == NULL) return;
    bus_mark_quiet_isr();
    s_rx_size = size;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void rx_flush(void);

/* The request has fully left the shift register (TC): drop whatever the
 * receiver saw meanwhile (our own echo if the transceiver's RE is not tied to
 * DE) and listen for the reply -- in the ISR, so no task latency. */
void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart != &huart1 || s_task == NULL) return;
    s_txend_cyc = DWT->CYCCNT;
    rx_flush();
    if (HAL_UARTEx_ReceiveToIdle_IT(&huart1, s_rx_buf, s_rx_len) == HAL_OK) {
        s_rx_armed = 1u;
        return;
    }
    s_rx_error = 1u;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart != &huart1 || s_task == NULL) return;
    s_err_code = huart->ErrorCode;
    s_err_after_us = (DWT->CYCCNT - s_txend_cyc) / (SystemCoreClock / 1000000u);
    s_err_bytes = s_rx_armed ? (uint32_t)(huart->RxXferSize - huart->RxXferCount) : 0xFFu;
    s_err_isr = huart->Instance->ISR;
    if (mb_uart_noise_only(s_err_code)) {
        /* the three samples of a bit differed and the majority was taken: the
         * byte is stored and the HAL keeps receiving. The CRC tells whether
         * the reply is good. */
        s_rx_noise = 1u;
        return;
    }
    bus_mark_quiet_isr();
    s_rx_error = 1u;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

/* Expected Modbus response size for a given function and register count. */
static uint8_t response_len(uint8_t func, uint8_t count) {
    switch (func) {
        case READ_HOLDING_REGISTERS:
        case READ_INPUT_REGISTERS:
            return (uint8_t)(5u + (uint8_t)(count * 2u));
        case READ_COIL_STATUS:
        case READ_INPUT_STATUS:
            return (uint8_t)(5u + (uint8_t)((count + 7u) / 8u));
        default:
            return 8u;
    }
}

static void rx_flush(void)
{
    __HAL_UART_SEND_REQ(&huart1, UART_RXDATA_FLUSH_REQUEST);
    __HAL_UART_CLEAR_FLAG(&huart1, UART_CLEAR_OREF | UART_CLEAR_NEF |
                                   UART_CLEAR_FEF | UART_CLEAR_IDLEF);
}

typedef enum { MB_OK, MB_TX_FAIL, MB_TIMEOUT, MB_UART_ERROR } MbResult;

static MbResult transact_frame(const uint8_t *tx, uint8_t tx_len, uint8_t *rx,
                         uint8_t expect, uint32_t timeout_ms, uint8_t *got)
{
    *got = 0;
    HAL_UART_Abort(&huart1);
    rx_flush();
    s_rx_error = 0;
    s_rx_noise = 0;
    s_rx_armed = 0;
    s_err_code = 0;
    s_rx_buf = rx;
    s_rx_len = expect;
    (void)ulTaskNotifyTake(pdTRUE, 0);                 /* drop a stale notification */

    TickType_t start = xTaskGetTickCount();
    /* timeout_ms includes the frames' wire time (caller); one extra tick
     * covers a tick boundary right after start */
    TickType_t limit = pdMS_TO_TICKS(timeout_ms) + 1u;

    if (HAL_UART_Transmit_IT(&huart1, (uint8_t *)tx, tx_len) != HAL_OK)
        return MB_TX_FAIL;

    while (*got < expect) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit ||
            ulTaskNotifyTake(pdTRUE, limit - elapsed) == 0) {
            /* count what arrived of a reply that never went idle-complete */
            if (s_rx_armed && huart1.RxState == HAL_UART_STATE_BUSY_RX)
                *got = (uint8_t)(*got + (huart1.RxXferSize - huart1.RxXferCount));
            HAL_UART_Abort(&huart1);
            taskENTER_CRITICAL();
            bus_mark_quiet_isr();          /* nothing heard: count the gap from now */
            taskEXIT_CRITICAL();
            return s_rx_armed ? MB_TIMEOUT : MB_TX_FAIL;
        }
        if (s_rx_error) {
            HAL_UART_Abort(&huart1);
            return MB_UART_ERROR;
        }
        *got = (uint8_t)(*got + s_rx_size);
        if (*got == 5u && (rx[1] & 0x80u)) break;      /* exception reply: id, fc|0x80, code, crc */
        if (*got < expect &&                           /* slave paused mid-frame: keep collecting */
            HAL_UARTEx_ReceiveToIdle_IT(&huart1, rx + *got, (uint16_t)(expect - *got)) != HAL_OK)
            return MB_UART_ERROR;
    }
    return MB_OK;
}

/* Send a request and collect the reply into rx (up to `expect` bytes).
 * Returns the byte count in *got. Ends early on a complete exception reply. */
static MbResult transact(const uint8_t *tx, uint8_t tx_len, uint8_t *rx,
                         uint8_t expect, uint32_t timeout_ms, uint8_t *got)
{
    MbResult r = transact_frame(tx, tx_len, rx, expect, timeout_ms, got);
    if (s_rx_noise) s_noisy++;
    return r;
}

/* ---- serial line from the TFTP config ---- */
static uint32_t s_char_us;     /* one character on the wire, microseconds */

static void bus_configure(const DeviceConfig *cfg)
{
    uint32_t parity_bits = (cfg->modbus_parity == 'N') ? 0u : 1u;
    uint32_t bits = 1u + 8u + parity_bits + cfg->modbus_stop_bits;
    s_char_us = (bits * 1000000u + cfg->modbus_baud - 1u) / cfg->modbus_baud;

    huart1.Init.BaudRate   = cfg->modbus_baud;
    /* STM32 counts the parity bit in the word length: 8 data + parity = 9 bits */
    huart1.Init.WordLength = parity_bits ? UART_WORDLENGTH_9B : UART_WORDLENGTH_8B;
    huart1.Init.Parity     = cfg->modbus_parity == 'E' ? UART_PARITY_EVEN
                           : cfg->modbus_parity == 'O' ? UART_PARITY_ODD : UART_PARITY_NONE;
    huart1.Init.StopBits   = cfg->modbus_stop_bits == 2u ? UART_STOPBITS_2 : UART_STOPBITS_1;
    HAL_UART_Abort(&huart1);
    /* The handle is already initialised (MX_USART1_UART_Init), so this only
     * rewrites the line settings and turns on driver-enable mode; the pins
     * and the IRQ stay as they are. */
    if (HAL_RS485Ex_Init(&huart1, UART_DE_POLARITY_HIGH, MODBUS_DE_TIME, MODBUS_DE_TIME) != HAL_OK)
        printf("[MB] USART1 reconfiguration FAILED\n");

    /* PA12 from GPIO output (low = receive) to USART1_DE; the line was low until now */
    GPIO_InitTypeDef g = {0};
    g.Pin       = MODBUS_DE_Pin;
    g.Mode      = GPIO_MODE_AF_PP;
    g.Pull      = GPIO_PULLDOWN;          /* stays in receive if the USART is ever reset */
    g.Speed     = GPIO_SPEED_FREQ_HIGH;
    g.Alternate = GPIO_AF7_USART1;
    HAL_GPIO_Init(MODBUS_DE_GPIO_Port, &g);
}

/* Modbus RTU silent interval between frames: 3.5 characters, fixed 1.75 ms
 * above 19200 Bd (spec, section 2.5.1.1). */
static uint32_t t35_us(const DeviceConfig *cfg)
{
    return cfg->modbus_baud > 19200u ? 1750u : (7u * s_char_us + 1u) / 2u;
}

/* Hold the next request until the bus has been quiet for gap_us, measured
 * from the end of the last reply with the CPU cycle counter: sleep for the
 * bulk of it, then spin the last ~1 ms. vTaskDelay alone has 1-tick
 * granularity and needed a whole extra tick (~10 % of a poll at 10 ms gap)
 * to be sure the gap was never short. */
static void wait_bus_quiet(uint32_t gap_us)
{
    const uint32_t cyc_per_us = SystemCoreClock / 1000000u;
    for (;;) {
        if (xTaskGetTickCount() - s_bus_end_tick > pdMS_TO_TICKS(30000))
            return;                                   /* long idle: CYCCNT may have wrapped */
        uint32_t quiet_us = (DWT->CYCCNT - s_bus_end_cyc) / cyc_per_us;
        if (quiet_us >= gap_us) return;
        uint32_t left_us = gap_us - quiet_us;
        if (left_us > 1500u)
            vTaskDelay(pdMS_TO_TICKS((left_us - 500u) / 1000u));   /* wakes before the end */
    }
}

/* How one FC5/FC6 write ended */
typedef struct {
    MbResult r;             /* of the exchange; MB_OK: some whole reply came */
    uint8_t  got;           /* bytes of the reply */
    uint8_t  code;          /* exception code when `exception` */
    bool     done;          /* the slave confirmed it */
    bool     exception;     /* the slave refused */
} WriteResult;

/* Send one FC5/FC6 request, one attempt */
static WriteResult write_once(const DeviceConfig *cfg, uint8_t id, uint8_t function, uint16_t address,
                              uint16_t value, uint8_t *tx, uint8_t *rx, uint32_t gap_us)
{
    WriteResult res = {0};
    Packet pkt;
    memset(&pkt, 0, sizeof(pkt));
    modbus_constructPacket(&pkt, id, function, address, value);
    uint16_t v = value;
    uint8_t tx_len = modbus_constructRawFrame(tx, &pkt, &v);
    uint32_t timeout_ms = cfg->modbus_timeout_ms +
                          ((uint32_t)(tx_len + 8u) * s_char_us + 999u) / 1000u;
    wait_bus_quiet(gap_us);
    res.r = transact(tx, tx_len, rx, 8u, timeout_ms, &res.got);
    if (res.r == MB_OK) {
        modbus_processReply(rx, res.got, &pkt, NULL);
        res.done = pkt.successful_requests > 0u;
        res.exception = !res.done && pkt.exception_errors > 0u;
        if (res.exception && res.got >= 3u) res.code = rx[2];
    }
    return res;
}

/* Did anything come back? Even a torn reply means the slave is there. */
static bool write_answered(const WriteResult *w)
{
    return w->r == MB_OK || w->r == MB_UART_ERROR || w->got > 0u;
}

static RestoreWrite restore_result(const WriteResult *w)
{
    return w->done ? RSTW_OK : w->exception ? RSTW_REFUSED
         : write_answered(w) ? RSTW_DAMAGED : RSTW_FAILED;
}

/* One diagnostic write (cmd/write): any slave, any address, FC5/FC6, one
 * attempt -- whoever sends it sees the answer and decides. */
static void diag_write(const DeviceConfig *cfg, const DiagRead *rd, uint8_t *tx, uint8_t *rx,
                       uint32_t gap_us)
{
    wait_bus_quiet(gap_us);                  /* before t0: not part of the reply time */
    TickType_t t0 = xTaskGetTickCount();
    WriteResult wr = write_once(cfg, rd->id, rd->function, rd->address, rd->value, tx, rx, gap_us);
    uint32_t ms = (uint32_t)(xTaskGetTickCount() - t0) * portTICK_PERIOD_MS;
    rst_command(&s_restore, rd->id, rd->function, rd->address, rd->value, restore_result(&wr));

    const char *res;
    const MbResult r = wr.r;
    uint16_t detail = wr.got;
    if (wr.done) {
        res = "ok";
    } else if (wr.exception) {
        res = "exception";
        detail = wr.code;
    } else if (r == MB_OK) {
        res = "bad reply";
    } else {
        res = r == MB_TIMEOUT ? "timeout" : r == MB_TX_FAIL ? "TX failed" : "uart error";
    }
    printf("[DIAG] Write slave %u %s %u = %u: %s (%lu ms)\n", rd->id,
           rd->function == 5u ? "coil" : "holding", rd->address,
           rd->function == 5u ? (rd->value ? 1u : 0u) : rd->value, res, (unsigned long)ms);
    if (s_read_done) s_read_done(rd, res, detail, NULL, 0, ms);
}

/* One diagnostic read: any slave, any address, FC1-4. */
static void diag_read(const DeviceConfig *cfg, const DiagRead *rd, uint8_t *tx, uint8_t *rx,
                      uint32_t gap_us)
{
    static uint16_t regs[DIAG_MAX_REGS];     /* FC1/2: 64 bits packed in 4 */
    static uint16_t vals[DIAG_MAX_BITS];
    _Static_assert(DIAG_MAX_REGS * 16u >= DIAG_MAX_BITS, "packed bits fit in regs[]");
    _Static_assert(5u + DIAG_MAX_REGS * 2u <= 64u, "reply fits in rx_frame");

    Packet pkt;
    memset(&pkt, 0, sizeof(pkt));
    memset(regs, 0, sizeof(regs));
    modbus_constructPacket(&pkt, rd->id, rd->function, rd->address, rd->count);
    uint8_t tx_len = modbus_constructRawFrame(tx, &pkt, NULL);
    uint8_t expect = response_len(rd->function, rd->count);
    uint32_t timeout_ms = cfg->modbus_timeout_ms +
                          ((uint32_t)(tx_len + expect) * s_char_us + 999u) / 1000u;
    uint8_t got;
    wait_bus_quiet(gap_us);
    TickType_t t0 = xTaskGetTickCount();
    MbResult r = transact(tx, tx_len, rx, expect, timeout_ms, &got);
    uint32_t ms = (uint32_t)(xTaskGetTickCount() - t0) * portTICK_PERIOD_MS;

    const char *res;
    uint16_t detail = got;
    uint8_t n = 0;
    if (r == MB_OK) {
        modbus_processReply(rx, got, &pkt, regs);
        if (pkt.successful_requests > 0u) {
            res = "ok";
            n = rd->count;
            if (rd->function <= 2u) modbus_unpackBits(regs, vals, n);
            else                    memcpy(vals, regs, (size_t)n * sizeof(uint16_t));
        } else if (pkt.exception_errors > 0u) {
            res = "exception";
            detail = got >= 3u ? rx[2] : 0u;
        } else {
            res = "bad reply";
        }
    } else {
        res = r == MB_TIMEOUT ? "timeout" : r == MB_TX_FAIL ? "TX failed" : "uart error";
    }
    printf("[DIAG] Read slave %u fc%u %u x%u: %s (%lu ms)\n", rd->id, rd->function,
           rd->address, rd->count, res, (unsigned long)ms);
    if (s_read_done) s_read_done(rd, res, detail, vals, n, ms);
}

/* Put one output back (restore.h). Returns true when the slave confirmed it. */
static bool restore_write(const DeviceConfig *cfg, PollSched *sched, const MbWrite *w,
                          uint8_t *tx, uint8_t *rx, uint32_t gap_us)
{
    WriteResult wr = write_once(cfg, w->id, w->function, w->address, w->value, tx, rx, gap_us);
    TickType_t now = xTaskGetTickCount();
    printf("[MB] Restore slave %u %s %u = %u: %s\n", w->id, w->function == 5u ? "coil" : "holding",
           w->address, w->value ? 1u : 0u,
           wr.done ? "OK" : wr.exception ? "refused" : write_answered(&wr) ? "bad reply" : "no reply");
    if (rst_corrected(&s_restore, w, restore_result(&wr), now)) sched_poke(sched, w->line, now);
    return wr.done;
}

static void log_restore(const ModbusSlaveConfig *sl, RestoreEvent ev)
{
    static const char *const text[] = {
        [RST_STARTED]     = "outputs changed by themselves, restoring",
        [RST_DONE]        = "outputs restored",
        [RST_STOP_FAILED] = "ERROR: could not restore the outputs, giving up",
        [RST_STOP_LOOP]   = "ERROR: restored too often (power supply?), giving up",
        [RST_RESUMED]     = "quiet again, outputs are watched",
    };
    if (ev != RST_NONE)
        printf("[MB] Slave %u fc%u reg %u: %s\n", sl->id, sl->function, sl->start_reg, text[ev]);
}

static void modbus_task(void *arg) {
    const DeviceConfig *cfg = (const DeviceConfig *)arg;

    uint8_t tx_frame[64];
    uint8_t rx_frame[128];
    _Static_assert(5u + MODBUS_MAX_REGS * 2u <= sizeof rx_frame, "longest reply fits in rx_frame");
    _Static_assert(5u + DIAG_MAX_REGS * 2u <= sizeof rx_frame, "diagnostic reply fits in rx_frame");
    /* one line's reply decoded: RAM, not this stack (FC1/FC2: bits packed 16 per entry) */
    static uint16_t  regs[MODBUS_MAX_REGS];
    static PollSched sched;                       /* RAM, not this stack */
    static uint16_t  fails[MODBUS_MAX_SLAVES];    /* consecutive failures per line */
    static uint16_t  noisy[MODBUS_MAX_SLAVES];    /* good replies with noise per line */

    /* Silence between two requests: the configured gap, never below t3.5. */
    uint32_t gap_us = cfg->modbus_poll_delay_ms * 1000u;
    if (gap_us < t35_us(cfg)) gap_us = t35_us(cfg);

    static uint32_t period[MODBUS_MAX_SLAVES];    /* RAM, not this stack */
    for (uint8_t i = 0; i < cfg->slave_count; i++)
        period[i] = pdMS_TO_TICKS(cfg->slaves[i].interval_ms);
    sched_init(&sched, period, cfg->slave_count, xTaskGetTickCount());

    const uint32_t report_s = cfg->stats_interval_s ? cfg->stats_interval_s : STATS_INTERVAL_DEFAULT_S;
    TickType_t report_at = xTaskGetTickCount() + pdMS_TO_TICKS(report_s * 1000u);
    uint32_t skipped_reported = 0, polls_reported = 0, noisy_reported = 0;
    /* uptime in s, counted by report so it does not wrap with the tick count (49 days) */
    uint32_t uptime_s = xTaskGetTickCount() / configTICK_RATE_HZ;
    /* diagnostics: what preceded a failure, and 10-second totals */
    TickType_t prev_end = xTaskGetTickCount();
    uint8_t prev_id = 0;
    uint32_t n_ok = 0, n_timeout = 0, n_uart = 0, n_bad = 0, n_wr_ok = 0, n_wr_fail = 0, n_restored = 0;

    for (;;) {
        if (s_pause_req) {
            /* between two transactions: the bus is ours to leave */
            if (!s_paused) {
                s_paused = true;
                printf("[MB] Polling paused\n");
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (s_paused) {
            /* every line is overdue now: start the schedule afresh instead
             * of counting the pause as missed slots */
            s_paused = false;
            sched_init(&sched, period, cfg->slave_count, xTaskGetTickCount());
            polls_reported = 0;
            skipped_reported = 0;
            printf("[MB] Polling resumed\n");
        }
        if (cfg->slave_count == 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        uint32_t wait = 0;
        int pick;
        MbWrite w;
        DiagRead rd;
        if (xQueueReceive(s_wq, &w, 0) == pdTRUE) {
            /* ---- write: ahead of all reads ---- */
            WriteResult wr;
            uint8_t attempt = 0;
            RestoreWrite rres = RSTW_FAILED;
            do {
                wr = write_once(cfg, w.id, w.function, w.address, w.value, tx_frame, rx_frame, gap_us);
                /* one damaged answer among the attempts: the write may have worked */
                RestoreWrite one = restore_result(&wr);
                if (one != RSTW_FAILED) rres = one;
                attempt++;
            } while (attempt < MB_WRITE_ATTEMPTS && !wr.done && !wr.exception);
            prev_end = xTaskGetTickCount();
            prev_id = w.id;
            rst_command(&s_restore, w.id, w.function, w.address, w.value, rres);
            const char *table = (w.function == 5u) ? "coil" : "holding";
            unsigned shown = (w.function == 5u) ? (w.value ? 1u : 0u) : w.value;
            if (wr.done) {
                n_wr_ok++;
                sched_wake(&sched, cfg, w.id, prev_end);
                telem_confirm_after_read(w.line, w.reg);
                sched_poke(&sched, w.line, xTaskGetTickCount());
                printf("[MB] Write slave %u %s %u = %u: OK%s\n", w.id, table, w.address, shown,
                       attempt > 1u ? " (retried)" : "");
            } else {
                n_wr_fail++;
                telem_mark_dirty(w.line, w.reg);   /* openHAB: back to the real state */
                if (rres == RSTW_DAMAGED && cfg->slaves[w.line].restore_mask)
                    sched_poke(&sched, w.line, prev_end);   /* did it work after all? */
                if (wr.exception)
                    printf("[MB] Write slave %u %s %u = %u: exception %u (slave refused)\n",
                           w.id, table, w.address, shown, wr.code);
                else
                    printf("[MB] Write slave %u %s %u = %u: FAILED after %u attempts (%s)\n",
                           w.id, table, w.address, shown, (unsigned)attempt,
                           wr.r == MB_OK ? "bad reply" : wr.r == MB_TIMEOUT ? "timeout" :
                           wr.r == MB_TX_FAIL ? "TX failed" : "UART error");
            }
        } else if (xQueueReceive(s_rq, &rd, 0) == pdTRUE) {
            /* ---- diagnostic read/write: after writes, ahead of scheduled reads ---- */
            if (rd.function >= 5u) diag_write(cfg, &rd, tx_frame, rx_frame, gap_us);
            else                   diag_read(cfg, &rd, tx_frame, rx_frame, gap_us);
            prev_end = xTaskGetTickCount();
            prev_id = rd.id;
        } else if (rst_next(&s_restore, xTaskGetTickCount(), &w, NULL)) {
            /* ---- put an output back: after commands, ahead of scheduled reads ---- */
            if (restore_write(cfg, &sched, &w, tx_frame, rx_frame, gap_us)) n_restored++;
            prev_end = xTaskGetTickCount();
            prev_id = w.id;
        } else if ((pick = sched_pick(&sched, xTaskGetTickCount(), &wait)) < 0) {
            (void)rst_next(&s_restore, xTaskGetTickCount(), &w, &wait);
            if (wait > pdMS_TO_TICKS(1000)) wait = pdMS_TO_TICKS(1000);   /* still report below */
            (void)xQueuePeek(s_wq, &w, (TickType_t)wait);   /* a write ends the wait early */
        } else {
            uint8_t line = (uint8_t)pick;
            const ModbusSlaveConfig *sl = &cfg->slaves[line];

            Packet pkt;
            memset(&pkt, 0, sizeof(pkt));
            modbus_constructPacket(&pkt, sl->id, sl->function, sl->start_reg, sl->reg_count);
            uint8_t tx_len = modbus_constructRawFrame(tx_frame, &pkt, NULL);
            uint8_t expect = response_len(sl->function, sl->reg_count);

            /* the deadline runs from the start of our request: add the wire
             * time of the request and of the reply itself (slow baud rates) */
            uint32_t timeout_ms = cfg->modbus_timeout_ms +
                                  ((uint32_t)(tx_len + expect) * s_char_us + 999u) / 1000u;

            uint8_t got;
            wait_bus_quiet(gap_us);
            TickType_t t_start = xTaskGetTickCount();
            MbResult r = transact(tx_frame, tx_len, rx_frame, expect, timeout_ms, &got);
            TickType_t t_end = xTaskGetTickCount();
            const char *err = NULL;
            if (r == MB_OK) {
                /* FC1/FC2: the bits stay packed, 16 per entry (telem_update) */
                modbus_processReply(rx_frame, got, &pkt, regs);
                if (pkt.successful_requests > 0u) {
                    uint8_t n = mb_is_bits(sl->function) ? (uint8_t)((sl->reg_count + 15u) / 16u)
                                                         : sl->reg_count;
                    RestoreEvent ev;
                    uint32_t hold = rst_read(&s_restore, line, regs, t_end, &ev);
                    telem_update_hold(line, regs, n, hold);   /* also publishes what was written */
                    log_restore(sl, ev);
                    n_ok++;
                    /* good data over a poor signal: name the slave, not every time */
                    if (s_rx_noise && noisy[line]++ % 1000u == 0u)
                        printf("[MB] Slave %u: noise in a good reply (%u so far), check its wiring\n",
                               sl->id, (unsigned)noisy[line]);
                } else {
                    err = (pkt.exception_errors > 0u) ? "exception" : "bad reply";
                    n_bad++;
                }
            } else {
                err = r == MB_TIMEOUT ? "timeout" : r == MB_TX_FAIL ? "TX failed" : "UART error";
                if (r == MB_UART_ERROR) n_uart++; else n_timeout++;
            }

            /* a missing slave polled at 20 Hz must not flood the log: report
             * the first failure, then every 100th, and the recovery. The
             * details say what the bus looked like: bytes of the reply that
             * did arrive, the previous slave and how long the bus was quiet
             * before this request, the USART error flags (1 parity, 2 noise,
             * 4 framing, 8 overrun). */
            if (err) {
                if (fails[line] == 0u || fails[line] % 100u == 0u)
                    printf("[MB] Slave %u %s (%u in a row): got %u/%u B [%02X %02X %02X], "
                           "after slave %u, idle %lu ms, took %lu ms, usart err 0x%lX "
                           "(%lu us after TX end, %lu B in, ISR 0x%04lX)\n",
                           sl->id, err, (unsigned)fails[line] + 1u, got, expect,
                           got > 0u ? rx_frame[0] : 0u, got > 1u ? rx_frame[1] : 0u,
                           got > 2u ? rx_frame[2] : 0u, prev_id,
                           (unsigned long)(t_start - prev_end), (unsigned long)(t_end - t_start),
                           (unsigned long)s_err_code, (unsigned long)s_err_after_us,
                           (unsigned long)s_err_bytes, (unsigned long)(s_err_isr & 0xFFFFu));
                if (fails[line] < 0xFFFFu) fails[line]++;
            } else if (fails[line]) {
                printf("[MB] Slave %u answering again after %u failures\n", sl->id, (unsigned)fails[line]);
                fails[line] = 0;
            }

            /* no byte at all = nobody there; anything else (exception, noise,
             * a torn frame) means the slave is alive */
            if (sched_result(&sched, line, !(r == MB_TIMEOUT && got == 0u)))
                printf("[MB] Slave %u fc%u reg %u silent (%u polls without a reply): "
                       "now read every %lu s until it answers\n",
                       sl->id, sl->function, sl->start_reg, SCHED_SILENT_AFTER,
                       (unsigned long)(SCHED_SILENT_RETRY / 1000u));

            if (r == MB_OK) sched_wake(&sched, cfg, sl->id, t_end);

            prev_end = t_end;
            prev_id = sl->id;
            sched_done(&sched, line, xTaskGetTickCount());
        }

        if ((int32_t)(xTaskGetTickCount() - report_at) >= 0) {
            report_at += pdMS_TO_TICKS(report_s * 1000u);
            uptime_s += report_s;
            uint32_t polls = 0;
            unsigned silent = 0;
            for (uint8_t i = 0; i < sched.count; i++) {
                polls += sched.polls[i];
                if (sched_silent(&sched, i)) silent++;
            }
            /* lowest free stack since boot: room left for longer frames */
            const uint32_t stack_free = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
            printf("[MB] Stats %lu s: %lu polls/s (ok %lu, timeout %lu, uart err %lu, bad %lu), noisy %lu, slots missed %lu, "
                   "writes ok %lu failed %lu, silent lines %u, stack free %lu B, restored %lu\n",
                   (unsigned long)report_s,
                   (unsigned long)((polls - polls_reported) / report_s), (unsigned long)n_ok,
                   (unsigned long)n_timeout, (unsigned long)n_uart, (unsigned long)n_bad,
                   (unsigned long)(s_noisy - noisy_reported),
                   (unsigned long)(sched.skipped - skipped_reported),
                   (unsigned long)n_wr_ok, (unsigned long)n_wr_fail, silent,
                   (unsigned long)stack_free, (unsigned long)n_restored);
            if (s_stats_fn) {
                const DiagStats st = {
                    .interval = report_s,
                    .uptime = uptime_s,
                    .polls = polls - polls_reported, .ok = n_ok, .timeout = n_timeout,
                    .uart_err = n_uart, .bad = n_bad, .missed = sched.skipped - skipped_reported,
                    .noisy = s_noisy - noisy_reported,
                    .writes_ok = n_wr_ok, .writes_failed = n_wr_fail, .restored = n_restored,
                    .stack_free = stack_free, .heap_free = xPortGetFreeHeapSize(),
                    .heap_min = xPortGetMinimumEverFreeHeapSize(),
                    .lines = sched.count, .silent = (uint16_t)silent,
                    .restore_held = rst_stopped(&s_restore),
                };
                s_stats_fn(&st);
            }
            n_ok = n_timeout = n_uart = n_bad = n_wr_ok = n_wr_fail = n_restored = 0;
            noisy_reported = s_noisy;
            if (sched.skipped != skipped_reported) {
                printf("[MB] Bus overloaded: %lu polls/s done, %lu slots missed in %lu s -- lower the "
                       "rates, raise modbus_baud or shorten modbus_poll_delay_ms\n",
                       (unsigned long)((polls - polls_reported) / report_s),
                       (unsigned long)(sched.skipped - skipped_reported), (unsigned long)report_s);
                skipped_reported = sched.skipped;
            }
            polls_reported = polls;
        }
    }
}

void ModbusTask_OnStats(mb_stats_fn fn) { s_stats_fn = fn; }

static StackType_t s_stack[MODBUS_TASK_STACK] CCM_BSS;
static StaticTask_t s_tcb CCM_BSS;

void ModbusTask_Start(const DeviceConfig *cfg) {
    /* cycle counter for the inter-frame gap (also used by debuggers; harmless) */
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    s_bus_end_cyc = DWT->CYCCNT;
    s_bus_end_tick = xTaskGetTickCount();
    bus_configure(cfg);
    rst_init(&s_restore, cfg);
    s_wq = xQueueCreateStatic(MB_WRITE_QUEUE, sizeof(MbWrite), s_wq_buf, &s_wq_cb);
    s_rq = xQueueCreateStatic(1u, sizeof(DiagRead), s_rq_buf, &s_rq_cb);
    s_task = xTaskCreateStatic(modbus_task, "modbus", MODBUS_TASK_STACK, (void *)cfg,
                               MODBUS_TASK_PRIO, s_stack, &s_tcb);
    if (s_task == NULL) {
        printf("[MB] task create FAILED\n");
        return;
    }
    printf("[MB] polling %u slave line(s), bus %lu 8%c%u\n", (unsigned)cfg->slave_count,
           (unsigned long)cfg->modbus_baud, cfg->modbus_parity, (unsigned)cfg->modbus_stop_bits);
    for (uint8_t i = 0; i < cfg->slave_count; i++) {
        const ModbusSlaveConfig *sl = &cfg->slaves[i];
        printf("[MB]   line %u: slave %u fc%u reg %u x%u every %lu ms%s\n", (unsigned)i,
               sl->id, sl->function, sl->start_reg, sl->reg_count, (unsigned long)sl->interval_ms,
               sl->restore_mask ? ", restore" : "");
    }
}

bool ModbusTask_SubmitWrite(const MbWrite *w)
{
    if (s_wq == NULL || s_task == NULL) return false;
    return xQueueSend(s_wq, w, 0) == pdTRUE;
}

bool ModbusTask_SubmitRead(const DiagRead *r, mb_read_done_fn done)
{
    if (s_rq == NULL || s_task == NULL) return false;
    s_read_done = done;
    return xQueueSend(s_rq, r, 0) == pdTRUE;
}

bool ModbusTask_Pause(uint32_t timeout_ms)
{
    s_pause_req = true;
    if (s_task == NULL) return true;
    /* a transaction lasts at most the reply timeout plus the frames */
    for (uint32_t t = 0; !s_paused; t += 5u) {
        if (t >= timeout_ms) return false;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return true;
}

void ModbusTask_Resume(void)
{
    s_pause_req = false;
}
