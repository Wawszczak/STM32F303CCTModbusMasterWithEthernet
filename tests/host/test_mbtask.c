/*
 * The real ModbusTask.c, with its scheduler, restore logic and telemetry, on
 * a simulated bus: modules that lose power, come back with their default or
 * remembered outputs, drop off again under load, or lose an answer. Checks
 * what goes over the bus and what reaches MQTT. Time is simulated.
 */
#include "test.h"
#include "ModbusTask.h"
#include "config_parser.h"
#include "telemetry.h"
#include "FreeRTOS.h"
#include "stm32f3xx_hal.h"
#include <setjmp.h>
#include <stdlib.h>

/* ---- modules ---- */
#define SDM 102     /* 16 coils from 816: all off after power-up */
#define MR  120     /* holding 16, 32, 48, 64: remembers its outputs */
typedef struct { uint8_t id; bool on; uint16_t out; uint32_t on_at; } Module;
static Module sdm, mr;
static bool     overload;       /* the SDM drops off when an output is switched on ... */
static uint32_t back_after;     /* ... and is back after this many ms */
static int      lose_answers;   /* next n write answers are lost on the way (torn frame) */

typedef struct { uint32_t t; uint8_t id; uint16_t addr; uint16_t value; } Rec;
static Rec writes[200];         /* that reached a module with power */
static int n_writes;
static int n_reads[256];

/* ---- time ---- */
static uint64_t us;
static uint32_t end_ms;
static jmp_buf  stop_sim;
static void (*script)(uint32_t ms);

/* ---- MQTT side ---- */
typedef struct { uint32_t t; char topic[40]; char val[8]; } Pub;
static Pub pubs[2000];
static int n_pubs;
static DiagStats last_stats;
static uint32_t restored_total;

static int publish(uint8_t line, uint8_t reg, const char *topic, const char *payload, uint16_t len, void *arg)
{
    (void)line; (void)reg; (void)arg; (void)len;
    if (n_pubs < 2000) {
        Pub *p = &pubs[n_pubs++];
        p->t = (uint32_t)(us / 1000u);
        snprintf(p->topic, sizeof p->topic, "%s", topic);
        snprintf(p->val, sizeof p->val, "%s", payload);
    }
    return 0;
}

static void pass_us(uint32_t d)
{
    uint64_t to = us + d;
    while (us / 1000u != to / 1000u) {
        us = (us / 1000u + 1u) * 1000u;
        uint32_t ms = (uint32_t)(us / 1000u);
        if (sdm.on_at == ms) { sdm.on = true; sdm.out = 0; }
        if (mr.on_at == ms) mr.on = true;
        if (script) script(ms);
        telem_publish_pending(publish, NULL);
        if (ms >= end_ms) longjmp(stop_sim, 1);
    }
    us = to;
}

/* ---- FreeRTOS and HAL ---- */
UART_HandleTypeDef huart1;
CoreDebug_Type sim_core_debug;
static USART_TypeDef usart;
static DWT_Type dwt;
static StaticTask_t tcb;
static void (*task_fn)(void *);
static void *task_arg;
static uint32_t notes;
static uint8_t reply[64], *rx_buf;
static uint8_t reply_len;
static bool torn;

DWT_Type *sim_dwt(void) { pass_us(5); dwt.CYCCNT = (uint32_t)(us * 72u); return &dwt; }
TickType_t xTaskGetTickCount(void) { return (TickType_t)(us / 1000u); }
void vTaskDelay(TickType_t t) { pass_us(t * 1000u); }
void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) { (void)t; (void)w; notes++; }
TaskHandle_t xTaskCreateStatic(void (*fn)(void *), const char *name, uint32_t depth, void *arg,
                               uint32_t prio, StackType_t *stack, StaticTask_t *t)
{
    (void)name; (void)depth; (void)prio; (void)stack; (void)t;
    task_fn = fn; task_arg = arg;
    return &tcb;
}

QueueHandle_t xQueueCreateStatic(uint32_t len, uint32_t item, uint8_t *buf, StaticQueue_t *q)
{
    *q = (StaticQueue_t){ .buf = buf, .size = len, .item = item };
    return q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)wait;
    if (q->len == q->size) return pdFALSE;
    memcpy(q->buf + ((q->head + q->len) % q->size) * q->item, item, q->item);
    q->len++;
    return pdTRUE;
}
BaseType_t xQueuePeek(QueueHandle_t q, void *item, TickType_t wait)
{
    for (; q->len == 0u && wait > 0u; wait--) pass_us(1000);
    if (q->len == 0u) return pdFALSE;
    memcpy(item, q->buf + q->head * q->item, q->item);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    pass_us(1);
    if (xQueuePeek(q, item, wait) != pdTRUE) return pdFALSE;
    q->head = (q->head + 1u) % q->size;
    q->len--;
    return pdTRUE;
}

static uint16_t crc16(const uint8_t *b, int n)
{
    uint16_t c = 0xFFFF;
    while (n--) { c ^= *b++; for (int i = 0; i < 8; i++) c = (uint16_t)(c & 1 ? (c >> 1) ^ 0xA001 : c >> 1); }
    return c;
}

static void module_handle(const uint8_t *q)
{
    uint16_t a = (uint16_t)(q[2] << 8 | q[3]), v = (uint16_t)(q[4] << 8 | q[5]);
    Module *m = q[0] == SDM ? &sdm : q[0] == MR ? &mr : NULL;
    reply_len = 0;
    torn = false;
    if (q[1] <= 4u) n_reads[q[0]]++;
    if (m == NULL || !m->on) return;
    if (q[1] <= 4u) {
        reply[0] = q[0]; reply[1] = q[1];
        if (q[1] == 1u) {
            uint16_t bits = (uint16_t)(sdm.out >> (a - 816u));
            reply[2] = (uint8_t)((v + 7u) / 8u);
            reply[3] = (uint8_t)bits; reply[4] = (uint8_t)(bits >> 8);
            reply_len = (uint8_t)(3u + reply[2]);
        } else {
            reply[2] = 2; reply[3] = 0; reply[4] = (uint8_t)((mr.out >> (a / 16u - 1u)) & 1u);
            reply_len = 5;
        }
    } else {
        uint8_t bit = (uint8_t)(m == &sdm ? a - 816u : a / 16u - 1u);
        if (n_writes < 200) writes[n_writes++] = (Rec){ (uint32_t)(us / 1000u), q[0], a, v };
        m->out = (uint16_t)(v ? m->out | (1u << bit) : m->out & ~(1u << bit));
        if (m == &sdm && overload && v) {
            m->on = false;
            m->on_at = (uint32_t)(us / 1000u) + back_after;
            return;
        }
        memcpy(reply, q, 6);
        reply_len = 6;
        if (lose_answers > 0) { lose_answers--; torn = true; }
    }
    uint16_t c = crc16(reply, reply_len);
    reply[reply_len++] = (uint8_t)c; reply[reply_len++] = (uint8_t)(c >> 8);
    if (torn) reply[2] ^= 0x55u;
}

HAL_StatusTypeDef HAL_UART_Transmit_IT(UART_HandleTypeDef *h, uint8_t *tx, uint16_t n)
{
    CHECK_EQ(n, 8);
    CHECK_EQ(crc16(tx, 8), 0);
    pass_us(n * 87u);                       /* 115200 Bd */
    module_handle(tx);
    HAL_UART_TxCpltCallback(h);
    return HAL_OK;
}
HAL_StatusTypeDef HAL_UARTEx_ReceiveToIdle_IT(UART_HandleTypeDef *h, uint8_t *rx, uint16_t n)
{
    rx_buf = rx;
    h->RxXferSize = h->RxXferCount = n;
    return HAL_OK;
}
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait)
{
    (void)clear;
    if (notes == 0u && wait > 0u) {
        if (reply_len > 0u) {
            pass_us(2000u + reply_len * 87u);
            memcpy(rx_buf, reply, reply_len);
            uint8_t n = reply_len;
            reply_len = 0;
            HAL_UARTEx_RxEventCallback(&huart1, n);
        } else {
            pass_us(wait * 1000u);
        }
    }
    uint32_t r = notes;
    notes = 0;
    return r;
}

/* ---- running it ---- */
static DeviceConfig cfg;
static void on_stats(const DiagStats *s) { last_stats = *s; restored_total += s->restored; }

static void simulate(const char *lines, uint32_t ms, void (*fn)(uint32_t))
{
    static char text[1000];
    snprintf(text, sizeof text, "mqtt_broker=1.2.3.4\nmqtt_topic_prefix=p\nmodbus_timeout_ms=50\n"
                                "stats_interval_s=10\n%s", lines);
    CHECK_EQ(config_parse(text, (uint16_t)strlen(text), &cfg), 0);
    huart1.Instance = &usart;
    sdm.id = SDM; mr.id = MR;
    sdm.on = mr.on = true;
    us = 1000000u;
    end_ms = 1000u + ms;
    script = fn;
    telem_init(&cfg);
    ModbusTask_OnStats(on_stats);
    ModbusTask_Start(&cfg);
    if (setjmp(stop_sim) == 0) task_fn(task_arg);
}

static void command(const char *topic, const char *payload)
{
    MbWrite w;
    CHECK_EQ(mbw_parse_topic(&cfg, topic, &w), MBW_OK);
    CHECK_EQ(mbw_parse_value(payload, (uint16_t)strlen(payload), &w), MBW_OK);
    CHECK(ModbusTask_SubmitWrite(&w));
}

static void power(Module *m, bool on)
{
    m->on = on;
    if (on && m == &sdm) m->out = 0;
}

/* messages on `topic` after t; the last one's value in *last */
static int count_pubs(const char *topic, uint32_t t, const char **last)
{
    int n = 0;
    for (int i = 0; i < n_pubs; i++)
        if (pubs[i].t > t && strcmp(pubs[i].topic, topic) == 0) { n++; if (last) *last = pubs[i].val; }
    return n;
}

#define SDM_LINES "slave=102,1,816,8,,2s,,restore\nslave=102,1,824,8,,2s,,restore\n"
#define MR_LINES  "slave=120,3,16,1,,2s,,restore\nslave=120,3,32,1,,2s,,restore\n" \
                  "slave=120,3,48,1,,2s,,restore\nslave=120,3,64,1,,2s,,restore\n"

/* ---- cases ---- */
static uint32_t t_back;

static void s_power_cut(uint32_t ms)
{
    if (ms == 1001) sdm.out = 0x8105;
    if (ms == 20000) power(&sdm, false);
    if (ms == 50000) power(&sdm, true);
    if (ms > 50000 && !t_back && sdm.out == 0x8105) t_back = ms;
}
static void outputs_are_back_after_a_power_cut(void)
{
    simulate(SDM_LINES, 100000, s_power_cut);
    CHECK_EQ(sdm.out, 0x8105);
    CHECK_EQ(n_writes, 4);
    /* found at the latest after the 10 s of a silent line, its other line at once */
    CHECK(t_back > 50000 && t_back < 50000 + 10000 + 2000);
    for (int i = 1; i < n_writes; i++) CHECK(writes[i].t - writes[i - 1].t >= 250);
    CHECK_EQ(count_pubs("p/102/coil/816", 20000, NULL), 0);     /* MQTT never saw it off */
    CHECK_EQ(count_pubs("p/102/coil/831", 20000, NULL), 0);
    CHECK_EQ(restored_total, 4);
    CHECK_EQ(last_stats.restore_held, 0);
}

static void report_lines_only_report(void)
{
    simulate("slave=102,1,816,8,,2s\nslave=102,1,824,8,,2s,,report\n", 100000, s_power_cut);
    CHECK_EQ(n_writes, 0);
    const char *v = "";
    CHECK_EQ(count_pubs("p/102/coil/816", 50000, &v), 1);
    CHECK_STR(v, "0");
}

static void s_mr_off(uint32_t ms)
{
    if (ms == 1001) mr.out = 0x5;
    if (ms == 20000) power(&mr, false);
    if (ms == 30000) command("p/120/holding/16/set", "OFF");
    if (ms == 31000) command("p/120/holding/32/set", "ON");
    if (ms == 60000) power(&mr, true);
}
static void commands_during_the_cut(void)
{
    simulate(MR_LINES, 100000, s_mr_off);
    CHECK_EQ(mr.out, 0x4);                      /* OFF done late, ON not */
    CHECK_EQ(n_writes, 1);
    CHECK_EQ(writes[0].addr, 16);
    const char *v = "";
    count_pubs("p/120/holding/16", 60000, &v);
    CHECK_STR(v, "0");
}

static void s_overload(uint32_t ms)
{
    if (ms == 1001) sdm.out = 0x00FF;
    if (ms == 10000) { power(&sdm, false); overload = true; back_after = 3000; }
    if (ms == 12000) power(&sdm, true);
}
static void overloaded_supply_is_left_alone(void)
{
    simulate(SDM_LINES, 400000, s_overload);
    CHECK_EQ(n_writes, 3);                      /* one per round, three rounds */
    CHECK(writes[n_writes - 1].t < 80000);
    const char *v = "";
    CHECK_EQ(count_pubs("p/102/coil/816", 10000, &v), 1);
    CHECK_STR(v, "0");
    CHECK_EQ(last_stats.restore_held, 1);
    CHECK_EQ(sdm.out, 0);
}

static void s_loop(uint32_t ms)
{
    if (ms == 1001) sdm.out = 0x01;
    if (ms > 10000 && ms % 40000 == 0) power(&sdm, false);
    if (ms > 10000 && ms % 40000 == 2000) power(&sdm, true);
}
static void fourth_power_cut_in_ten_minutes_is_reported(void)
{
    simulate(SDM_LINES, 300000, s_loop);
    CHECK_EQ(n_writes, 3);
    CHECK_EQ(last_stats.restore_held, 1);
    const char *v = "";
    CHECK_EQ(count_pubs("p/102/coil/816", 10000, &v), 1);
    CHECK_STR(v, "0");
}

static void s_command_wins(uint32_t ms)
{
    if (ms == 1001) sdm.out = 0xFF;
    if (ms == 10000) { power(&sdm, false); power(&sdm, true); }      /* a short dip */
    /* restoring takes 8 x 250 ms: switch the last one off while it waits */
    static bool sent;
    if (n_writes == 2 && !sent) { sent = true; command("p/102/coil/823/set", "OFF"); }
}
static void command_wins_over_a_waiting_correction(void)
{
    simulate(SDM_LINES, 30000, s_command_wins);
    CHECK_EQ(sdm.out, 0x7F);
    int on823 = 0;
    for (int i = 0; i < n_writes; i++) if (writes[i].addr == 823 && writes[i].value) on823++;
    CHECK_EQ(on823, 0);
    CHECK_EQ(writes[2].addr, 823);              /* not after the other five */
}

static void s_lost_answers(uint32_t ms)
{
    if (ms == 10000) { lose_answers = 3; command("p/102/coil/816/set", "ON"); }
}
static void on_whose_answers_were_lost_stays_on(void)
{
    simulate(SDM_LINES, 30000, s_lost_answers);
    CHECK_EQ(sdm.out, 0x01);
    CHECK_EQ(n_writes, 3);                      /* the three attempts, no correction */
    const char *v = "";
    count_pubs("p/102/coil/816", 10000, &v);
    CHECK_STR(v, "1");
}

static void diag_done(const DiagRead *r, const char *res, uint16_t detail, const uint16_t *v, uint8_t n, uint32_t ms)
{ (void)r; (void)detail; (void)v; (void)n; (void)ms; CHECK_STR(res, "ok"); }
static void s_cmd_write(uint32_t ms)
{
    if (ms == 10000) {
        DiagRead r;
        CHECK(diag_parse_write("102,5,817,1", 11, &r) == NULL);
        CHECK(ModbusTask_SubmitRead(&r, diag_done));
    }
    if (ms == 20000) { power(&sdm, false); power(&sdm, true); }
}
static void cmd_write_sets_the_wanted_state(void)
{
    simulate(SDM_LINES, 40000, s_cmd_write);
    CHECK_EQ(n_writes, 2);                      /* the command, and once put back */
    CHECK_EQ(sdm.out, 0x02);
}

static void s_ota_pause(uint32_t ms)
{
    if (ms == 1001) sdm.out = 0x01;
    if (ms == 10000) CHECK(!ModbusTask_Pause(0));
    if (ms == 12000) power(&sdm, false);
    if (ms == 13000) power(&sdm, true);
    if (ms == 20000) { CHECK_EQ(n_writes, 0); ModbusTask_Resume(); }
}
static void nothing_is_written_during_a_pause(void)
{
    simulate(SDM_LINES, 40000, s_ota_pause);
    CHECK_EQ(sdm.out, 0x01);
    CHECK_EQ(n_writes, 1);
}

int main(void)
{
    RUN(outputs_are_back_after_a_power_cut);
    RUN(report_lines_only_report);
    RUN(commands_during_the_cut);
    RUN(overloaded_supply_is_left_alone);
    RUN(fourth_power_cut_in_ten_minutes_is_reported);
    RUN(command_wins_over_a_waiting_correction);
    RUN(on_whose_answers_were_lost_stays_on);
    RUN(cmd_write_sets_the_wanted_state);
    RUN(nothing_is_written_during_a_pause);
    TEST_MAIN_END();
}
