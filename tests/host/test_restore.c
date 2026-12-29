/*
 * Host tests for Core/Src/restore.c: outputs are put back after a module lost
 * its power, a command always wins, and the gateway gives up instead of
 * keeping an overloaded supply in a loop.
 */
#include "test.h"
#include "restore.h"

static DeviceConfig cfg;
static Restore rst;
static uint32_t now;
static RestoreEvent ev;

/* line 0: slave 102, coils 816-823; line 1: slave 120, holding 16-19;
 * line 2: slave 102 coils 824-831, report only */
static void setup(void)
{
    memset(&cfg, 0, sizeof cfg);
    cfg.modbus_restore_delay_ms = 250;
    cfg.slave_count = 3;
    cfg.slaves[0] = (ModbusSlaveConfig){ .id = 102, .function = 1, .start_reg = 816, .reg_count = 8,
                                         .restore_mask = 0xFF };
    cfg.slaves[1] = (ModbusSlaveConfig){ .id = 120, .function = 3, .start_reg = 16, .reg_count = 4,
                                         .restore_mask = 0x0F };
    cfg.slaves[2] = (ModbusSlaveConfig){ .id = 102, .function = 1, .start_reg = 824, .reg_count = 8 };
    now = 5000;
    rst_init(&rst, &cfg);
}

static uint32_t read_coils(uint8_t line, uint16_t bits)
{
    return rst_read(&rst, line, &bits, now, &ev);
}

/* All corrections of the round, written to `*coils`; how many went out */
static int fix_round(uint16_t *coils, RestoreWrite res)
{
    MbWrite w;
    int n = 0;
    for (;;) {
        uint32_t wait = 100000;
        if (!rst_next(&rst, now, &w, &wait)) {
            if (wait == 100000) return n;
            now += wait;
            continue;
        }
        n++;
        if (res == RSTW_OK && coils)
            *coils = (uint16_t)(w.value ? *coils | (1u << w.reg) : *coils & ~(1u << w.reg));
        rst_corrected(&rst, &w, res, now);
        CHECK(n < 100);
        if (n >= 100) return n;
    }
}

static void first_read_is_taken_as_it_is(void)
{
    setup();
    MbWrite w;
    CHECK_EQ(read_coils(0, 0xA5), 0);
    CHECK_EQ(ev, RST_NONE);
    CHECK_EQ(rst.line[0].want, 0xA5);
    CHECK(!rst_next(&rst, now, &w, NULL));
}

static void outputs_come_back_after_power_loss(void)
{
    setup();
    uint16_t coils = 0;
    read_coils(0, 0x05);
    now += 60000;
    CHECK_EQ(read_coils(0, coils), 0x05);           /* held back from MQTT */
    CHECK_EQ(ev, RST_STARTED);
    CHECK_EQ(fix_round(&coils, RSTW_OK), 2);
    CHECK_EQ(coils, 0x05);
    CHECK_EQ(read_coils(0, coils), 0);
    CHECK_EQ(ev, RST_DONE);
    CHECK_EQ(read_coils(0, coils), 0);
    CHECK_EQ(ev, RST_NONE);
}

static void write_fields_for_coils_and_registers(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0x04);
    read_coils(0, 0x00);
    CHECK(rst_next(&rst, now, &w, NULL));
    CHECK_EQ(w.line, 0); CHECK_EQ(w.reg, 2); CHECK_EQ(w.id, 102);
    CHECK_EQ(w.function, 5); CHECK_EQ(w.address, 818); CHECK_EQ(w.value, 0xFF00);

    setup();
    uint16_t a[4] = {0, 1, 0, 0}, b[4] = {0, 0, 0, 0};
    rst_read(&rst, 1, a, now, &ev);
    CHECK_EQ(rst_read(&rst, 1, b, now, &ev), 0x02);
    CHECK(rst_next(&rst, now, &w, NULL));
    CHECK_EQ(w.id, 120); CHECK_EQ(w.function, 6); CHECK_EQ(w.address, 17); CHECK_EQ(w.value, 1);
}

/* a module with its own memory comes back ON although OFF was sent meanwhile */
static void off_during_the_outage_wins(void)
{
    setup();
    uint16_t coils = 0x01;
    read_coils(0, coils);
    rst_command(&rst, 102, 5, 816, 0, RSTW_FAILED);
    CHECK_EQ(read_coils(0, coils), 0x01);
    CHECK_EQ(fix_round(&coils, RSTW_OK), 1);
    CHECK_EQ(coils, 0);
}

static void failed_on_is_not_done_later(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0);
    rst_command(&rst, 102, 5, 816, 0xFF00, RSTW_FAILED);
    rst_command(&rst, 102, 5, 817, 0xFF00, RSTW_REFUSED);
    CHECK_EQ(read_coils(0, 0), 0);
    CHECK(!rst_next(&rst, now, &w, NULL));
    CHECK_EQ(rst.line[0].want, 0);
}

/* the module did switch on, only its answer got lost: leave it on */
static void on_with_a_damaged_answer_is_not_undone(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0);
    rst_command(&rst, 102, 5, 816, 0xFF00, RSTW_DAMAGED);
    CHECK_EQ(read_coils(0, 0x01), 0);
    CHECK(!rst_next(&rst, now, &w, NULL));
    CHECK_EQ(rst.line[0].want, 0x01);
    /* an output that should be on stays wanted */
    rst_command(&rst, 102, 5, 816, 0xFF00, RSTW_DAMAGED);
    CHECK_EQ(read_coils(0, 0), 0x01);
}

static void confirmed_commands_set_the_wanted_state(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0);
    rst_command(&rst, 102, 5, 823, 0xFF00, RSTW_OK);
    CHECK_EQ(read_coils(0, 0x80), 0);
    CHECK(!rst_next(&rst, now, &w, NULL));
    uint16_t v[4] = {0, 0, 0, 0};
    rst_read(&rst, 1, v, now, &ev);
    rst_command(&rst, 120, 6, 19, 1, RSTW_OK);
    CHECK_EQ(rst.line[1].want, 0x08);
    /* other slave, other table, address outside, line in report mode */
    rst_command(&rst, 103, 5, 816, 0xFF00, RSTW_OK);
    rst_command(&rst, 102, 6, 816, 1, RSTW_OK);
    rst_command(&rst, 102, 5, 815, 0xFF00, RSTW_OK);
    rst_command(&rst, 102, 5, 824, 0xFF00, RSTW_OK);
    CHECK_EQ(rst.line[0].want, 0x80);
    CHECK_EQ(rst.line[2].want, 0);
}

static void command_before_the_first_read(void)
{
    setup();
    rst_command(&rst, 102, 5, 816, 0, RSTW_FAILED);     /* module off since before our start */
    CHECK_EQ(read_coils(0, 0x03), 0x01);                /* 817 was never known: taken as read */
    CHECK_EQ(rst.line[0].want, 0x02);
}

static void corrections_are_spaced_over_the_whole_bus(void)
{
    setup();
    MbWrite w;
    uint16_t on[4] = {1, 1, 0, 0}, off[4] = {0, 0, 0, 0};
    read_coils(0, 0x03);
    rst_read(&rst, 1, on, now, &ev);
    read_coils(0, 0);
    rst_read(&rst, 1, off, now, &ev);
    uint32_t last = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t wait = 1000;
        if (i) {
            CHECK(!rst_next(&rst, now, &w, &wait));
            CHECK_EQ(wait, 250);
            now += 249;
            CHECK(!rst_next(&rst, now, &w, NULL));
            now += 1;
        }
        CHECK(rst_next(&rst, now, &w, NULL));
        if (i) CHECK_EQ(now - last, 250);
        last = now;
        CHECK_EQ(rst_corrected(&rst, &w, RSTW_OK, now), i == 1 || i == 3);   /* read the line back */
    }
    uint32_t wait = 1000;
    CHECK(!rst_next(&rst, now + 1000, &w, &wait));
    CHECK_EQ(wait, 1000);                               /* nothing left to wait for */
}

static void off_goes_first(void)
{
    setup();
    MbWrite w;
    uint16_t a[4] = {0, 0, 0, 0}, b[4] = {0, 0, 0, 1};
    read_coils(0, 0x02);
    rst_read(&rst, 1, a, now, &ev);
    read_coils(0, 0x80);                    /* 817 to switch on, 823 off */
    rst_read(&rst, 1, b, now, &ev);         /* holding 19 off */
    CHECK(rst_next(&rst, now, &w, NULL));
    CHECK_EQ(w.address, 823); CHECK_EQ(w.value, 0);
    rst_corrected(&rst, &w, RSTW_OK, now); now += 250;
    CHECK(rst_next(&rst, now, &w, NULL));
    CHECK_EQ(w.address, 19); CHECK_EQ(w.value, 0);
    rst_corrected(&rst, &w, RSTW_OK, now); now += 250;
    CHECK(rst_next(&rst, now, &w, NULL));
    CHECK_EQ(w.address, 817); CHECK_EQ(w.value, 0xFF00);
}

static void a_command_cancels_the_waiting_correction(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0x03);
    read_coils(0, 0);
    rst_command(&rst, 102, 5, 816, 0, RSTW_OK);         /* switched off while waiting */
    CHECK(rst_next(&rst, now, &w, NULL));
    CHECK_EQ(w.address, 817);
    rst_corrected(&rst, &w, RSTW_OK, now);
    now += 250;
    CHECK(!rst_next(&rst, now, &w, NULL));
    CHECK_EQ(read_coils(0, 0x02), 0);
    CHECK_EQ(ev, RST_DONE);
}

static void reads_in_the_middle_of_a_round_are_no_failures(void)
{
    setup();
    MbWrite w;
    uint16_t coils = 0;
    read_coils(0, 0xFF);
    read_coils(0, 0);
    for (int i = 0; i < 8; i++) {
        CHECK(rst_next(&rst, now, &w, NULL));
        rst_corrected(&rst, &w, RSTW_OK, now);
        coils |= (uint16_t)(1u << w.reg);
        now += 250;
        CHECK_EQ(read_coils(0, coils), 0xFFu & ~coils);
        CHECK_EQ(ev, i == 7 ? RST_DONE : RST_NONE);
    }
}

static void gives_up_after_three_rounds(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0x03);
    CHECK_EQ(read_coils(0, 0), 0x03);
    for (int i = 0; i < 3; i++) {
        CHECK_EQ(fix_round(NULL, RSTW_OK), 2);          /* accepted, but nothing happens */
        CHECK_EQ(read_coils(0, 0), 0x03);               /* maybe the module is just late */
        CHECK_EQ(ev, RST_NONE);
        CHECK_EQ(rst_next(&rst, now + 1000, &w, NULL), false);
        CHECK_EQ(read_coils(0, 0), i < 2 ? 0x03 : 0);   /* the last one is published */
        CHECK_EQ(ev, i < 2 ? RST_NONE : RST_STOP_FAILED);
    }
    CHECK(!rst_next(&rst, now + 100000, &w, NULL));
    CHECK_EQ(read_coils(0, 0), 0);
    CHECK_EQ(ev, RST_NONE);                             /* logged once */
    CHECK_EQ(rst_stopped(&rst), 1);
}

/* the module drops off the bus on the first write: one write per round, not eight */
static void silent_module_costs_one_write_per_round(void)
{
    setup();
    read_coils(0, 0xFF);
    read_coils(0, 0);
    CHECK_EQ(fix_round(NULL, RSTW_FAILED), 1);
    CHECK_EQ(read_coils(0, 0), 0xFF);                   /* answers again: second round */
    CHECK_EQ(fix_round(NULL, RSTW_REFUSED), 8);         /* it is there: try every output */
}

static void power_loss(uint16_t want, RestoreEvent expect)
{
    uint16_t coils = 0;
    read_coils(0, 0);
    CHECK_EQ(ev, expect);
    if (expect != RST_STARTED) return;
    fix_round(&coils, RSTW_OK);
    CHECK_EQ(coils, want);
    read_coils(0, coils);
    CHECK_EQ(ev, RST_DONE);
}

static void fourth_restore_in_ten_minutes_stops(void)
{
    setup();
    read_coils(0, 0x03);
    for (int i = 0; i < 3; i++) { power_loss(0x03, RST_STARTED); now += 60000; }
    power_loss(0x03, RST_STOP_LOOP);
    CHECK_EQ(rst.line[0].want, 0);
}

static void restores_far_apart_go_on(void)
{
    setup();
    read_coils(0, 0x03);
    for (int i = 0; i < 20; i++) { power_loss(0x03, RST_STARTED); now += 201000; }
}

/* nothing old is switched on when restoring starts again */
static void quiet_time_resumes_with_the_real_state(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0x03);
    for (int i = 0; i < 3; i++) power_loss(0x03, RST_STARTED);
    power_loss(0x03, RST_STOP_LOOP);
    now += 599000;
    CHECK_EQ(read_coils(0, 0x04), 0);                   /* a change restarts the 10 min */
    CHECK_EQ(ev, RST_NONE);
    now += 599999;
    read_coils(0, 0x04);
    CHECK_EQ(ev, RST_NONE);
    now += 1;
    read_coils(0, 0x04);
    CHECK_EQ(ev, RST_RESUMED);
    CHECK(!rst_next(&rst, now, &w, NULL));
    power_loss(0x04, RST_STARTED);
}

static void command_resumes_at_once(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0x03);
    for (int i = 0; i < 3; i++) power_loss(0x03, RST_STARTED);
    power_loss(0x03, RST_STOP_LOOP);
    rst_command(&rst, 102, 5, 818, 0xFF00, RSTW_FAILED);    /* did not work: still stopped */
    CHECK(rst.line[0].stopped);
    rst_command(&rst, 102, 5, 818, 0xFF00, RSTW_OK);
    CHECK_EQ(read_coils(0, 0x04), 0);
    CHECK(!rst_next(&rst, now, &w, NULL));              /* 816 and 817 stay off */
    power_loss(0x04, RST_STARTED);
}

/* a module that shows a write one read late: no restore, however many commands */
static void late_module_is_not_restored(void)
{
    setup();
    MbWrite w;
    read_coils(0, 0);
    for (int i = 0; i < 20; i++) {
        uint16_t old = i % 2 ? 0x01 : 0, new = i % 2 ? 0 : 0x01;
        rst_command(&rst, 102, 5, 816, new ? 0xFF00 : 0, RSTW_OK);
        CHECK_EQ(read_coils(0, old), 0x01);             /* held: MQTT sees no flicker */
        CHECK_EQ(ev, RST_NONE);
        CHECK(!rst_next(&rst, now, &w, NULL));
        CHECK_EQ(read_coils(0, new), 0);
        CHECK_EQ(ev, RST_NONE);
        now += 1000;
    }
    /* but another output lost at that moment is seen at once */
    rst_command(&rst, 102, 5, 817, 0xFF00, RSTW_OK);
    read_coils(0, 0x02);
    rst_command(&rst, 102, 5, 816, 0xFF00, RSTW_OK);
    CHECK_EQ(read_coils(0, 0), 0x03);
    CHECK_EQ(ev, RST_STARTED);
    CHECK(rst_next(&rst, now, &w, NULL));
    CHECK_EQ(w.address, 817);
}

static void mask_limits_what_is_restored(void)
{
    setup();
    cfg.slaves[0].restore_mask = 0x01;
    uint16_t coils = 0;
    read_coils(0, 0x03);
    CHECK_EQ(read_coils(0, coils), 0x01);
    CHECK_EQ(fix_round(&coils, RSTW_OK), 1);
    CHECK_EQ(coils, 0x01);
    CHECK_EQ(read_coils(2, 0xFF), 0);                   /* report line: never */
    CHECK_EQ(read_coils(2, 0x00), 0);
    CHECK_EQ(read_coils(9, 0x00), 0);
}

static void other_register_values_left_alone(void)
{
    setup();
    MbWrite w;
    uint16_t a[4] = {1, 7, 0, 0}, b[4] = {5, 0, 0, 0}, c[4] = {0, 0, 0, 0};
    rst_read(&rst, 1, a, now, &ev);
    CHECK_EQ(rst_read(&rst, 1, b, now, &ev), 0);
    CHECK_EQ(rst_read(&rst, 1, c, now, &ev), 0x01);
    rst_command(&rst, 120, 6, 16, 2, RSTW_OK);          /* not on/off: take the next state */
    CHECK(!rst_next(&rst, now, &w, NULL));
    CHECK_EQ(rst_read(&rst, 1, c, now, &ev), 0);
}

static void all_32_coils_and_clock_wrap(void)
{
    setup();
    cfg.slaves[0].reg_count = 32;
    cfg.slaves[0].restore_mask = 0xFFFFFFFFu;
    now = 0xFFFFFF00u;
    uint16_t on[2] = {0xFFFF, 0x8001}, off[2] = {0, 0};
    rst_read(&rst, 0, on, now, &ev);
    CHECK_EQ(rst_read(&rst, 0, off, now, &ev), 0x8001FFFFu);
    CHECK_EQ(fix_round(NULL, RSTW_OK), 18);
    CHECK_EQ(now, 0xFFFFFF00u + 17u * 250u);
}

int main(void)
{
    RUN(first_read_is_taken_as_it_is);
    RUN(outputs_come_back_after_power_loss);
    RUN(write_fields_for_coils_and_registers);
    RUN(off_during_the_outage_wins);
    RUN(failed_on_is_not_done_later);
    RUN(on_with_a_damaged_answer_is_not_undone);
    RUN(confirmed_commands_set_the_wanted_state);
    RUN(command_before_the_first_read);
    RUN(corrections_are_spaced_over_the_whole_bus);
    RUN(off_goes_first);
    RUN(a_command_cancels_the_waiting_correction);
    RUN(reads_in_the_middle_of_a_round_are_no_failures);
    RUN(gives_up_after_three_rounds);
    RUN(silent_module_costs_one_write_per_round);
    RUN(fourth_restore_in_ten_minutes_stops);
    RUN(restores_far_apart_go_on);
    RUN(quiet_time_resumes_with_the_real_state);
    RUN(command_resumes_at_once);
    RUN(late_module_is_not_restored);
    RUN(mask_limits_what_is_restored);
    RUN(other_register_values_left_alone);
    RUN(all_32_coils_and_clock_wrap);
    TEST_MAIN_END();
}
