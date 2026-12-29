/*
 * Host tests for Core/Src/telemetry.c: what reaches MQTT (one topic per
 * register, plain number payload), and that nothing is lost when the MQTT
 * client refuses or the broker does not confirm.
 */
#include "test.h"
#include "telemetry.h"
#include <stdlib.h>

static DeviceConfig cfg;

/* Fake MQTT client: accepts up to `slots` messages, records them. */
#define LOG_MAX 512
static int slots;
static int published;
static struct { uint8_t line, reg; char topic[TELEM_TOPIC_MAX]; char payload[TELEM_PAYLOAD_MAX]; } log_[LOG_MAX];

static int fake_publish(uint8_t line, uint8_t reg, const char *topic, const char *payload,
                        uint16_t len, void *arg)
{
    (void)arg;
    if (slots <= 0) return -1;                 /* ERR_MEM */
    slots--;
    if (published < LOG_MAX) {
        log_[published].line = line;
        log_[published].reg = reg;
        strcpy(log_[published].topic, topic);
        memcpy(log_[published].payload, payload, len);
        log_[published].payload[len] = '\0';
    }
    published++;
    return 0;
}

static void setup(int lines, int regs)
{
    memset(&cfg, 0, sizeof cfg);
    strcpy(cfg.mqtt_topic_prefix, "plant/dev1");
    cfg.slave_count = (uint8_t)lines;
    for (int i = 0; i < lines; i++) {
        cfg.slaves[i].id = (uint8_t)(i + 1);
        cfg.slaves[i].function = 3;
        cfg.slaves[i].start_reg = (uint16_t)(100 * i);
        cfg.slaves[i].reg_count = (uint8_t)regs;
    }
    telem_init(&cfg);
    slots = 100000; published = 0;
}

static void read_line(int line, uint16_t base)
{
    uint16_t v[MODBUS_MAX_REGS];
    for (int i = 0; i < MODBUS_MAX_REGS; i++) v[i] = (uint16_t)(base + i);
    telem_update((uint8_t)line, v, cfg.slaves[line].reg_count);
}

static int count_sent(int from, int line, int reg)
{
    int n = 0;
    for (int i = from; i < published && i < LOG_MAX; i++)
        n += (log_[i].line == line && log_[i].reg == reg);
    return n;
}

/* ------------------------------------------------------------------ cases */
static void one_topic_per_register_with_plain_number(void)
{
    setup(1, 3);
    cfg.slaves[0].id = 17; cfg.slaves[0].function = 4; cfg.slaves[0].start_reg = 40001;
    uint16_t v[3] = {0, 65535, 42};
    telem_update(0, v, 3);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 3);
    CHECK_STR(log_[0].topic, "plant/dev1/17/input/40001");
    CHECK_STR(log_[0].payload, "0");
    CHECK_STR(log_[1].topic, "plant/dev1/17/input/40002");
    CHECK_STR(log_[1].payload, "65535");
    CHECK_STR(log_[2].topic, "plant/dev1/17/input/40003");
    CHECK_STR(log_[2].payload, "42");
}

static void table_names_match_openhab_modbus_binding(void)
{
    setup(4, 1);
    for (int i = 0; i < 4; i++) { cfg.slaves[i].function = (uint8_t)(i + 1); read_line(i, 1); }
    telem_publish_pending(fake_publish, NULL);
    CHECK_STR(log_[0].topic, "plant/dev1/1/coil/0");
    CHECK_STR(log_[1].topic, "plant/dev1/2/discrete/100");
    CHECK_STR(log_[2].topic, "plant/dev1/3/holding/200");
    CHECK_STR(log_[3].topic, "plant/dev1/4/input/300");
    char t[TELEM_TOPIC_MAX];
    telem_status_topic(t);
    CHECK_STR(t, "plant/dev1/status");
}

static void longest_topic_fits(void)
{
    setup(1, MODBUS_MAX_REGS);
    memset(cfg.mqtt_topic_prefix, 'p', MQTT_TOPIC_MAXLEN - 1);
    cfg.slaves[0].id = 247; cfg.slaves[0].function = 2;
    cfg.slaves[0].start_reg = 65535 - MODBUS_MAX_REGS + 1;
    char topic[TELEM_TOPIC_MAX], payload[TELEM_PAYLOAD_MAX];
    int len = telem_format(0, MODBUS_MAX_REGS - 1, 65535, topic, payload);
    CHECK_EQ(len, 5);
    CHECK_STR(payload, "65535");
    CHECK(strlen(topic) < TELEM_TOPIC_MAX - 1);             /* not truncated */
    CHECK(strstr(topic, "/247/discrete/65535") != NULL);
}

/* The old per-register queue (32 entries) dropped most of the first read of
 * 16 x 8 values before MQTT was up, and never resent them. Now: a full pool,
 * 64 lines x 6 = 384 values, all of them, each with its own line's value. */
static void first_read_of_a_full_pool_is_published(void)
{
    _Static_assert(MODBUS_MAX_SLAVES * 6 == MODBUS_POOL_SLOTS, "64 lines of 6 fill the pool");
    setup(MODBUS_MAX_SLAVES, 6);
    for (int i = 0; i < MODBUS_MAX_SLAVES; i++) read_line(i, (uint16_t)(i * 10));
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), MODBUS_POOL_SLOTS);
    CHECK(!telem_has_pending());
    for (int k = 0; k < MODBUS_POOL_SLOTS; k++) {
        char want[TELEM_PAYLOAD_MAX];
        snprintf(want, sizeof want, "%d", log_[k].line * 10 + log_[k].reg);
        CHECK_STR(log_[k].payload, want);
    }
    /* the lines do not share slots: a change in one is one message */
    uint16_t v[6] = {630, 631, 632, 7777, 634, 635};
    telem_update(63, v, 6);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[MODBUS_POOL_SLOTS].topic, "plant/dev1/64/holding/6303");
    CHECK_STR(log_[MODBUS_POOL_SLOTS].payload, "7777");
}

/* An inverter block: one line of MODBUS_MAX_REGS registers */
static void line_of_60_registers(void)
{
    setup(2, MODBUS_MAX_REGS);
    cfg.slaves[1].value_type = MB_TYPE_INT32_SWAP;
    read_line(0, 1000);
    uint16_t v[MODBUS_MAX_REGS];
    for (int i = 0; i < MODBUS_MAX_REGS; i += 2) { v[i] = (uint16_t)i; v[i + 1] = 0xFFFF; }  /* low word first */
    telem_update(1, v, MODBUS_MAX_REGS);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), MODBUS_MAX_REGS + MODBUS_MAX_REGS / 2);
    CHECK_STR(log_[0].topic, "plant/dev1/1/holding/0");
    CHECK_STR(log_[59].topic, "plant/dev1/1/holding/59");
    CHECK_STR(log_[59].payload, "1059");
    CHECK_STR(log_[60].topic, "plant/dev1/2/holding/100");
    CHECK_STR(log_[60].payload, "-65536");                      /* 0xFFFF0000 */
    CHECK_STR(log_[89].topic, "plant/dev1/2/holding/158");
    CHECK_STR(log_[89].payload, "-65478");                      /* 0xFFFF003A */
    v[58] = 1;                                                  /* last value only */
    telem_update(1, v, MODBUS_MAX_REGS);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[90].topic, "plant/dev1/2/holding/158");
    CHECK_STR(log_[90].payload, "-65535");
}

/* The parser refuses such a config; if one got here anyway, the lines that
 * do not fit in the pool publish nothing and the others work. */
static void lines_beyond_the_pool_publish_nothing(void)
{
    setup(8, MODBUS_MAX_REGS);
    cfg.slaves[7].reg_count = 24;                 /* 6 x 60 + 24 = 384: fits after line 6 */
    telem_init(&cfg);                             /* line 6 would reach 420 */
    for (int i = 0; i < 8; i++) read_line(i, (uint16_t)(i * 100));
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 6 * MODBUS_MAX_REGS + 24);
    for (int k = 0; k < published; k++) CHECK(log_[k].line != 6);
    telem_mark_dirty(6, 0);
    telem_confirm_after_read(6, 0);
    read_line(6, 1);
    CHECK(!telem_has_pending());
    read_line(7, 1);                              /* line 7 has its own slots */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 24);
}

/* After a write: the next good read publishes the value even if it did not
 * change (openHAB sees the write confirmed), once */
static void confirm_after_read_publishes_once(void)
{
    setup(2, 4);
    read_line(0, 10); read_line(1, 20);
    telem_publish_pending(fake_publish, NULL);
    telem_confirm_after_read(1, 2);
    CHECK(!telem_has_pending());                  /* not before the read-back */
    read_line(1, 20);                             /* unchanged */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_EQ(log_[8].line, 1);
    CHECK_EQ(log_[8].reg, 2);
    CHECK_STR(log_[8].payload, "22");
    read_line(1, 20);                             /* and only once */
    CHECK(!telem_has_pending());
    telem_confirm_after_read(1, 4);               /* past the line: ignored */
    telem_confirm_after_read(2, 0);               /* no such line */
    read_line(0, 10); read_line(1, 20);
    CHECK(!telem_has_pending());
    /* coil line: the bit written, not its neighbours */
    setup(1, 12);
    cfg.slaves[0].function = 1;
    uint16_t packed = 0x0001;
    telem_update(0, &packed, 1);
    telem_publish_pending(fake_publish, NULL);
    telem_confirm_after_read(0, 9);
    telem_update(0, &packed, 1);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_EQ(log_[12].reg, 9);
    CHECK_STR(log_[12].payload, "0");
}

/* Lines of every kind side by side in the pool keep to their own slots */
static void mixed_lines_do_not_overlap(void)
{
    setup(4, 4);
    cfg.slaves[0].function = 1; cfg.slaves[0].reg_count = 20;        /* 20 coils */
    cfg.slaves[1].value_type = MB_TYPE_INT32_SWAP;                    /* 2 values */
    cfg.slaves[2].value_type = MB_TYPE_FLOAT32; cfg.slaves[2].reg_count = 2;
    cfg.slaves[3].function = 4; cfg.slaves[3].reg_count = 3;
    telem_init(&cfg);
    uint16_t coils[2] = {0xAAAA, 0x000A};
    uint16_t i32[4] = {1, 0, 0xFFFE, 0xFFFF};                         /* 1, -2 */
    uint16_t f[2] = {0x41AC, 0x0000};                                 /* 21.5 */
    uint16_t in[3] = {7, 8, 9};
    telem_update(0, coils, 2); telem_update(1, i32, 4);
    telem_update(2, f, 2); telem_update(3, in, 3);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 20 + 2 + 1 + 3);
    i32[2] = 0xFFFD;                                                  /* -3 */
    telem_update(1, i32, 4);
    telem_update(0, coils, 2); telem_update(2, f, 2); telem_update(3, in, 3);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[26].payload, "-3");
    telem_mark_all_dirty();
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 26);
    const char *want[26] = { "0","1","0","1","0","1","0","1","0","1","0","1","0","1","0","1",
                             "0","1","0","1", "1","-3", "21.5", "7","8","9" };
    for (int k = 0; k < 26; k++) CHECK_STR(log_[27 + k].payload, want[k]);
    CHECK_STR(log_[27 + 22].topic, "plant/dev1/3/holding/200");
    CHECK_STR(log_[27 + 25].topic, "plant/dev1/4/input/302");
}

/* A reply with fewer registers than the line (cannot happen with a checked
 * frame, but telem_update must not read or keep more than it was given) */
static void short_update_changes_only_what_it_got(void)
{
    setup(1, 6);
    read_line(0, 10);
    telem_publish_pending(fake_publish, NULL);
    uint16_t v[3] = {10, 99, 12};
    telem_update(0, v, 3);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[6].payload, "99");
    telem_mark_all_dirty();
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 6);
    CHECK_STR(log_[12].payload, "15");                /* untouched */
}

static void only_changed_registers_are_republished(void)
{
    setup(2, 4);
    read_line(0, 1); read_line(1, 2);
    telem_publish_pending(fake_publish, NULL);
    read_line(0, 1); read_line(1, 2);                       /* same values again */
    CHECK(!telem_has_pending());
    uint16_t v[4] = {2, 3, 99, 5};                          /* line 1: only reg 2 changed */
    telem_update(1, v, 4);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[8].topic, "plant/dev1/2/holding/102");
    CHECK_STR(log_[8].payload, "99");
}

/* MQTT client full (4 requests in flight): nothing is lost, the rest goes
 * out when slots free up. */
static void refused_messages_are_retried_later(void)
{
    setup(3, 4);
    for (int i = 0; i < 3; i++) read_line(i, (uint16_t)i);
    int total = 0;
    for (int call = 0; call < 3; call++) { slots = 4; total += telem_publish_pending(fake_publish, NULL); }
    CHECK_EQ(total, 12);
    CHECK(!telem_has_pending());
    for (int l = 0; l < 3; l++)
        for (int r = 0; r < 4; r++) CHECK_EQ(count_sent(0, l, r), 1);
}

static void round_robin_does_not_starve_late_values(void)
{
    setup(6, 1);
    for (int i = 0; i < 6; i++) read_line(i, 0);
    telem_publish_pending(fake_publish, NULL);
    int mark = published;
    /* lines 0 and 1 change before every call, the client takes one message
     * per call: starting each scan at line 0 would never reach line 5 */
    uint16_t n = 1;
    for (int cycle = 1; cycle <= 3; cycle++) {
        read_line(5, (uint16_t)cycle);
        for (int k = 0; k < 3; k++) {
            read_line(0, n); read_line(1, n); n++;
            slots = 1; telem_publish_pending(fake_publish, NULL);
        }
    }
    CHECK_EQ(count_sent(mark, 5, 0), 3);
}

static void value_changed_while_waiting_sends_latest(void)
{
    setup(1, 1);
    read_line(0, 1);
    slots = 0;
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 0);
    read_line(0, 2);                                       /* newer value while waiting */
    slots = 10;
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[0].payload, "2");                       /* latest value wins */
    CHECK(!telem_has_pending());
}

static void broker_not_confirming_resends_value(void)
{
    setup(3, 2);
    for (int i = 0; i < 3; i++) read_line(i, 0);
    telem_publish_pending(fake_publish, NULL);
    telem_publish_failed(1, 1);                            /* PUBACK timeout */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_EQ(log_[6].line, 1);
    CHECK_EQ(log_[6].reg, 1);
}

static void reconnect_resends_full_state_but_not_unread_lines(void)
{
    setup(3, 2);
    read_line(0, 5); read_line(2, 7);                      /* line 1 never answered */
    telem_publish_pending(fake_publish, NULL);
    telem_mark_all_dirty();
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 4);
}

static void out_of_range_ignored(void)
{
    setup(2, 2);
    uint16_t v[1] = {1};
    telem_update(2, v, 1);
    telem_update(200, v, 1);
    telem_publish_failed(200, 0);
    telem_publish_failed(0, 5);                            /* beyond reg_count */
    CHECK(!telem_has_pending());
}

static void set1(uint16_t v) { telem_update(0, &v, 1); }

/* deadband 5: small wobble is held back, drift adds up against the last
 * *published* value, and the full state on reconnect still has the latest. */
static void deadband_suppresses_small_changes(void)
{
    setup(1, 1);
    cfg.slaves[0].deadband = 5;
    set1(100);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);    /* first read always */
    set1(103); set1(97); set1(104);
    CHECK(!telem_has_pending());
    set1(105);                                                 /* 5 away from 100 */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[1].payload, "105");
    set1(108);                                                 /* 3 from 105: held */
    CHECK(!telem_has_pending());
    telem_mark_all_dirty();
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[2].payload, "108");
}

static void deadband_handles_signed_and_wrapping_values(void)
{
    setup(1, 1);
    cfg.slaves[0].deadband = 5;
    set1(0xFFFE);                                              /* -2 */
    telem_publish_pending(fake_publish, NULL);
    set1(2);                                                   /* -2 -> 2: 4 apart */
    CHECK(!telem_has_pending());
    set1(3);                                                   /* 5 apart */
    CHECK(telem_has_pending());
    telem_publish_pending(fake_publish, NULL);
    set1(0x8003);                                              /* far away either way */
    CHECK(telem_has_pending());
}

static void deadband_zero_publishes_every_change(void)
{
    setup(1, 1);
    set1(10);
    telem_publish_pending(fake_publish, NULL);
    set1(11);
    CHECK(telem_has_pending());
}

/* MR-RO-4 counters: openHAB "int32_swap" = low word in the first register */
static void int32_swap_one_topic_per_pair(void)
{
    setup(1, 6);
    cfg.slaves[0].id = 101; cfg.slaves[0].start_reg = 18;
    cfg.slaves[0].value_type = MB_TYPE_INT32_SWAP;
    uint16_t v[6] = {0x0001, 0x0002,          /* 0x00020001 = 131073 */
                     0xFFFF, 0xFFFF,          /* -1 */
                     0x0000, 0x8000};         /* INT32_MIN */
    telem_update(0, v, 6);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 3);
    CHECK_STR(log_[0].topic, "plant/dev1/101/holding/18");
    CHECK_STR(log_[0].payload, "131073");
    CHECK_STR(log_[1].topic, "plant/dev1/101/holding/20");
    CHECK_STR(log_[1].payload, "-1");
    CHECK_STR(log_[2].topic, "plant/dev1/101/holding/22");
    CHECK_STR(log_[2].payload, "-2147483648");
    CHECK_EQ(log_[2].reg, 2);                 /* value index, for publish_failed */
}

static void uint32_high_word_first_and_int16_signed(void)
{
    setup(2, 2);
    cfg.slaves[0].value_type = MB_TYPE_UINT32;
    cfg.slaves[1].value_type = MB_TYPE_INT16;
    uint16_t a[2] = {0xFFFF, 0xFFFE};
    uint16_t b[2] = {0xFFFB, 7};
    telem_update(0, a, 2);
    telem_update(1, b, 2);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 3);
    CHECK_STR(log_[0].topic, "plant/dev1/1/holding/0");
    CHECK_STR(log_[0].payload, "4294967294");
    CHECK_STR(log_[1].topic, "plant/dev1/2/holding/100");
    CHECK_STR(log_[1].payload, "-5");
    CHECK_STR(log_[2].payload, "7");
}

/* a change in either half republishes the whole value, once */
static void change_in_one_word_republishes_the_value(void)
{
    setup(1, 4);
    cfg.slaves[0].value_type = MB_TYPE_UINT32_SWAP;
    uint16_t v[4] = {10, 0, 20, 0};
    telem_update(0, v, 4);
    telem_publish_pending(fake_publish, NULL);
    v[1] = 1;                                 /* high word of value 0 */
    telem_update(0, v, 4);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[2].topic, "plant/dev1/1/holding/0");
    CHECK_STR(log_[2].payload, "65546");
    CHECK(!telem_has_pending());
}

static void deadband_on_32bit_values(void)
{
    setup(1, 2);
    cfg.slaves[0].value_type = MB_TYPE_INT32;
    cfg.slaves[0].deadband = 60;
    uint16_t v[2] = {0x0000, 0xFFF0};         /* 65520 */
    telem_update(0, v, 2);
    telem_publish_pending(fake_publish, NULL);
    v[0] = 0x0001; v[1] = 0x0020;             /* 65568: 48 more, across the word */
    telem_update(0, v, 2);
    CHECK(!telem_has_pending());
    v[1] = 0x002C;                            /* 65580: 60 more */
    telem_update(0, v, 2);
    CHECK(telem_has_pending());
    telem_publish_pending(fake_publish, NULL);
    CHECK_STR(log_[1].payload, "65580");
    v[0] = 0xFFFF; v[1] = 0xFFFF;             /* -1: far below */
    telem_update(0, v, 2);
    CHECK(telem_has_pending());
}

static void mark_dirty_counts_values_not_registers(void)
{
    setup(1, 4);
    cfg.slaves[0].value_type = MB_TYPE_INT32;
    read_line(0, 1);
    telem_publish_pending(fake_publish, NULL);
    telem_mark_dirty(0, 2);                   /* only values 0 and 1 exist */
    CHECK(!telem_has_pending());
    telem_mark_dirty(0, 1);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[2].topic, "plant/dev1/1/holding/2");
}

/* FC1/FC2 lines: bits packed 16 per entry, as modbus_processReply() leaves
 * them; one topic per coil (Thessla: blocks of 11 and 12 bits). */
static void coil_line_of_12_bits_one_topic_per_coil(void)
{
    setup(1, 12);
    cfg.slaves[0].function = 1; cfg.slaves[0].start_reg = 40;
    uint16_t packed = 0x0A05;                 /* coils 0, 2, 9, 11 on */
    telem_update(0, &packed, 1);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 12);
    for (int i = 0; i < 12; i++) {
        char t[TELEM_TOPIC_MAX];
        snprintf(t, sizeof t, "plant/dev1/1/coil/%d", 40 + i);
        CHECK_STR(log_[i].topic, t);
        CHECK_STR(log_[i].payload, (i == 0 || i == 2 || i == 9 || i == 11) ? "1" : "0");
    }
    packed = 0x0205;                          /* coil 11 off */
    telem_update(0, &packed, 1);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[12].topic, "plant/dev1/1/coil/51");
    CHECK_STR(log_[12].payload, "0");
    telem_update(0, &packed, 1);              /* unchanged: nothing */
    CHECK(!telem_has_pending());
}

static void discrete_line_of_32_bits(void)
{
    setup(1, 32);
    cfg.slaves[0].function = 2; cfg.slaves[0].deadband = 5;   /* never applies to bits */
    uint16_t packed[2] = {0x8000, 0x0010};    /* inputs 15 and 20 on */
    telem_update(0, packed, 2);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 32);
    CHECK_STR(log_[15].payload, "1");
    CHECK_STR(log_[20].payload, "1");
    CHECK_STR(log_[31].topic, "plant/dev1/1/discrete/31");
    CHECK_STR(log_[31].payload, "0");
    packed[1] = 0x8010;                       /* input 31 on: the top bit of the mask */
    telem_update(0, packed, 2);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[32].topic, "plant/dev1/1/discrete/31");
    CHECK_STR(log_[32].payload, "1");
    telem_mark_dirty(0, 32);                  /* past the line: ignored */
    CHECK(!telem_has_pending());
    telem_mark_dirty(0, 20);                  /* after a write: read-back confirmed */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_EQ(log_[33].reg, 20);
    CHECK_STR(log_[33].payload, "1");
}

/* A refused message in the middle of a long bit line resumes there, and a bit
 * that flips back meanwhile is not sent twice. */
static void bit_line_retry_resumes_and_sends_latest(void)
{
    setup(1, 20);
    cfg.slaves[0].function = 1;
    uint16_t packed[2] = {0xFFFF, 0x000F};
    telem_update(0, packed, 2);
    slots = 7;
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 7);
    packed[0] = 0xFF7F;                       /* coil 7 (unsent) goes off */
    telem_update(0, packed, 2);
    slots = 100;
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 13);
    CHECK_EQ(log_[7].reg, 7);
    CHECK_STR(log_[7].payload, "0");
    CHECK_EQ(log_[19].reg, 19);
    CHECK(!telem_has_pending());
}

/* ---------------------------------------------------------------- float32 */
static uint32_t fbits(float f) { MbFloatBits b = { .f = f }; return b.u; }

static void check_float(float v, const char *want)
{
    char out[TELEM_PAYLOAD_MAX];
    int n = telem_format_float(out, sizeof out, v);
    CHECK_STR(out, want);
    CHECK_EQ(n, (int)strlen(want));
}

static void float_payload_plain_decimal(void)
{
    check_float(0.0f, "0");
    check_float(-0.0f, "0");
    check_float(21.5f, "21.5");
    check_float(-0.125f, "-0.125");
    check_float(400.0f, "400");
    check_float(0.1f, "0.1");
    check_float(1.0f / 3.0f, "0.333");
    check_float(2.0f / 3.0f, "0.667");
    check_float(0.9996f, "1");                /* rounds up into the integer */
    check_float(-0.0004f, "-4e-4");           /* below 0.001: not "-0" */
    check_float(0.001f, "0.001");
    check_float(123456.789f, "123456.789");
    check_float(100000000.0f, "100000000");   /* x * 1000 would round in float */
    check_float(-999999936.0f, "-999999936"); /* longest plain form */
    check_float(1e9f, "1e9");
    check_float(1.2345e12f, "1.235e12");      /* also 1.2344999e12 in float */
    check_float(-4.5e-5f, "-4.5e-5");
    check_float(3.4028235e38f, "3.403e38");
    check_float(1e-45f, "1.401e-45");         /* subnormal */
    check_float(9.9996e9f, "1e10");           /* mantissa rounds up to 10 */
    MbFloatBits nan = { .u = 0x7FC00000u }, inf = { .u = 0x7F800000u }, ninf = { .u = 0xFF800000u };
    check_float(nan.f, "nan");
    check_float(inf.f, "inf");
    check_float(ninf.f, "-inf");
}

static void float32_word_order(void)
{
    setup(2, 4);
    cfg.slaves[0].value_type = MB_TYPE_FLOAT32;
    cfg.slaves[1].value_type = MB_TYPE_FLOAT32_SWAP;
    uint32_t a = fbits(21.5f), b = fbits(-1013.25f);
    uint16_t hi_first[4] = {(uint16_t)(a >> 16), (uint16_t)a, (uint16_t)(b >> 16), (uint16_t)b};
    uint16_t lo_first[4] = {(uint16_t)a, (uint16_t)(a >> 16), (uint16_t)b, (uint16_t)(b >> 16)};
    telem_update(0, hi_first, 4);
    telem_update(1, lo_first, 4);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 4);
    CHECK_STR(log_[0].topic, "plant/dev1/1/holding/0");
    CHECK_STR(log_[0].payload, "21.5");
    CHECK_STR(log_[1].topic, "plant/dev1/1/holding/2");
    CHECK_STR(log_[1].payload, "-1013.25");
    CHECK_STR(log_[2].topic, "plant/dev1/2/holding/100");
    CHECK_STR(log_[2].payload, "21.5");
    CHECK_STR(log_[3].payload, "-1013.25");
}

static void set_float(float f)
{
    uint32_t u = fbits(f);
    uint16_t r[2] = {(uint16_t)(u >> 16), (uint16_t)u};
    telem_update(0, r, 2);
}

static void float32_deadband_in_value_units(void)
{
    setup(1, 2);
    cfg.slaves[0].value_type = MB_TYPE_FLOAT32;
    cfg.slaves[0].deadband = mb_bf16_from_float(0.5f);
    set_float(20.0f);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    set_float(20.4f);                          /* 0.4 < 0.5 */
    CHECK(!telem_has_pending());
    set_float(19.5f);                          /* -0.5: far enough */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[1].payload, "19.5");
    MbFloatBits nan = { .u = 0x7FC00000u }, inf = { .u = 0x7F800000u };
    set_float(nan.f);                          /* to NaN: always */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[2].payload, "nan");
    set_float(nan.f);                          /* NaN again: nothing new */
    CHECK(!telem_has_pending());
    set_float(19.6f);                          /* back from NaN: always */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    set_float(inf.f);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[4].payload, "inf");
    set_float(inf.f);                          /* inf - inf = NaN: unchanged */
    CHECK(!telem_has_pending());
}

static void float32_deadband_zero_publishes_every_change(void)
{
    setup(1, 2);
    cfg.slaves[0].value_type = MB_TYPE_FLOAT32;
    set_float(1.0f);
    set_float(1.0000001f);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_STR(log_[0].payload, "1");           /* the latest value, shown rounded */
    set_float(1.0000001f);
    CHECK(!telem_has_pending());
}

/* values about to be written back (restore.h) do not reach MQTT */
static void held_values_are_not_published(void)
{
    setup(1, 3);
    telem_init(&cfg);
    slots = 100;
    published = 0;
    uint16_t v[3] = {1, 1, 0}, lost[3] = {0, 0, 1};
    telem_update(0, v, 3);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 3);
    published = 0;
    telem_update_hold(0, lost, 3, 0x03);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_EQ(log_[0].reg, 2);
    telem_mark_all_dirty();                         /* reconnect: the state before the cut */
    published = 0;
    telem_publish_pending(fake_publish, NULL);
    CHECK_STR(log_[0].payload, "1");
    telem_confirm_after_read(0, 0);                 /* a confirmation waits for the real read */
    telem_update_hold(0, lost, 3, 0x03);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 0);
    v[2] = 1;
    telem_update(0, v, 3);
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
}

static void value_held_on_the_first_read_is_published_later(void)
{
    setup(1, 2);
    telem_init(&cfg);
    slots = 100;
    published = 0;
    uint16_t on[2] = {1, 1}, off[2] = {0, 1};
    telem_update_hold(0, on, 2, 0x01);              /* OFF was sent before the first read */
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    telem_update(0, off, 2);
    published = 0;
    CHECK_EQ(telem_publish_pending(fake_publish, NULL), 1);
    CHECK_EQ(log_[0].reg, 0);
    CHECK_STR(log_[0].payload, "0");
}

int main(void)
{
    RUN(one_topic_per_register_with_plain_number);
    RUN(table_names_match_openhab_modbus_binding);
    RUN(longest_topic_fits);
    RUN(first_read_of_a_full_pool_is_published);
    RUN(only_changed_registers_are_republished);
    RUN(refused_messages_are_retried_later);
    RUN(round_robin_does_not_starve_late_values);
    RUN(value_changed_while_waiting_sends_latest);
    RUN(broker_not_confirming_resends_value);
    RUN(reconnect_resends_full_state_but_not_unread_lines);
    RUN(out_of_range_ignored);
    RUN(deadband_suppresses_small_changes);
    RUN(deadband_handles_signed_and_wrapping_values);
    RUN(deadband_zero_publishes_every_change);
    RUN(int32_swap_one_topic_per_pair);
    RUN(uint32_high_word_first_and_int16_signed);
    RUN(change_in_one_word_republishes_the_value);
    RUN(deadband_on_32bit_values);
    RUN(mark_dirty_counts_values_not_registers);
    RUN(coil_line_of_12_bits_one_topic_per_coil);
    RUN(discrete_line_of_32_bits);
    RUN(bit_line_retry_resumes_and_sends_latest);
    RUN(float_payload_plain_decimal);
    RUN(float32_word_order);
    RUN(float32_deadband_in_value_units);
    RUN(float32_deadband_zero_publishes_every_change);
    RUN(line_of_60_registers);
    RUN(lines_beyond_the_pool_publish_nothing);
    RUN(confirm_after_read_publishes_once);
    RUN(mixed_lines_do_not_overlap);
    RUN(short_update_changes_only_what_it_got);
    RUN(held_values_are_not_published);
    RUN(value_held_on_the_first_read_is_published_later);
    TEST_MAIN_END();
}
