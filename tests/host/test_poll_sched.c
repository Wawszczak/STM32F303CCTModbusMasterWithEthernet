/*
 * Host tests for Core/Src/poll_sched.c (per-line Modbus poll schedule).
 * A simulated bus: each poll occupies the bus for `cost` ticks.
 */
#include "test.h"
#include "poll_sched.h"

/* Run the schedule for `duration` ticks starting at `t0`; count polls per line. */
static uint32_t simulate(PollSched *s, uint32_t t0, uint32_t duration, uint32_t cost,
                         uint32_t *polls, uint32_t *max_gap)
{
    uint32_t now = t0, last[MODBUS_MAX_SLAVES];
    for (int i = 0; i < MODBUS_MAX_SLAVES; i++) { polls[i] = 0; max_gap[i] = 0; last[i] = t0; }
    while ((uint32_t)(now - t0) < duration) {
        uint32_t wait = 0;
        int line = sched_pick(s, now, &wait);
        if (line < 0) { now += wait; continue; }
        if (polls[line] && now - last[line] > max_gap[line]) max_gap[line] = now - last[line];
        last[line] = now;
        polls[line]++;
        now += cost;
        sched_done(s, (uint8_t)line, now);
    }
    return now;
}

static void equal_periods_spread_over_the_period(void)
{
    PollSched s;
    uint32_t p[4] = {300, 300, 300, 1000};
    sched_init(&s, p, 4, 1000);
    CHECK_EQ(s.due[0], 1000);
    CHECK_EQ(s.due[1], 1100);
    CHECK_EQ(s.due[2], 1200);
    CHECK_EQ(s.due[3], 1000);                 /* alone in its group */
    uint32_t wait;
    CHECK_EQ(sched_pick(&s, 1000, &wait), 0);
    sched_done(&s, 0, 1001);
    CHECK_EQ(sched_pick(&s, 1001, &wait), 3);
    sched_done(&s, 3, 1002);
    CHECK_EQ(sched_pick(&s, 1002, &wait), -1);
    CHECK_EQ(wait, 98);                       /* line 1 at 1100 */
}

/* long periods are spread over 10 s at most: every line read soon after start */
static void long_periods_spread_over_ten_seconds(void)
{
    PollSched s;
    uint32_t p[4] = {3600000, 3600000, 3600000, 3600000};
    sched_init(&s, p, 4, 0);
    CHECK_EQ(s.due[3], 7500);
}

/* HIL 2026-12-11: 5 input lines at 200 ms plus 43 lines every 10 s, all due at
 * once, missed 15 slots every 10 s at half the bus capacity. Spread: none. */
static void slow_group_does_not_hold_back_fast_lines(void)
{
    PollSched s;
    uint32_t p[48];
    for (int i = 0; i < 48; i++) p[i] = i < 5 ? 200 : 10000;
    uint32_t polls[MODBUS_MAX_SLAVES], gap[MODBUS_MAX_SLAVES];
    sched_init(&s, p, 48, 0);
    simulate(&s, 0, 120000, 17, polls, gap);
    CHECK_EQ(s.skipped, 0);
    for (int i = 0; i < 5; i++) CHECK(gap[i] <= 200 + 17);
    CHECK_EQ(polls[47], 12);
}

static void rates_follow_periods(void)
{
    /* 20 Hz, 1 Hz and every 5 s on a 1 kHz tick, polls cost 3 ms */
    PollSched s;
    uint32_t p[3] = {50, 1000, 5000};
    uint32_t polls[MODBUS_MAX_SLAVES], gap[MODBUS_MAX_SLAVES];
    sched_init(&s, p, 3, 0);
    simulate(&s, 0, 60000, 3, polls, gap);
    CHECK_EQ(polls[0], 1200);
    CHECK_EQ(polls[1], 60);
    CHECK_EQ(polls[2], 12);
    CHECK_EQ(s.polls[0], 1200);              /* the scheduler's own counter agrees */
    CHECK_EQ(s.polls[2], 12);
    CHECK(gap[0] <= 53);                      /* jitter at most one other poll */
    CHECK_EQ(s.skipped, 0);
}

static void idle_bus_is_not_flooded(void)
{
    /* one line every 5 s: in 60 s exactly 12 polls, never back-to-back */
    PollSched s;
    uint32_t p[1] = {5000};
    uint32_t polls[MODBUS_MAX_SLAVES], gap[MODBUS_MAX_SLAVES];
    sched_init(&s, p, 1, 0);
    simulate(&s, 0, 60000, 4, polls, gap);
    CHECK_EQ(polls[0], 12);
    CHECK_EQ(gap[0], 5000);
}

static void no_drift_with_slow_replies(void)
{
    /* a reply that takes 30 ms of a 100 ms period must not stretch the period */
    PollSched s;
    uint32_t p[1] = {100};
    uint32_t polls[MODBUS_MAX_SLAVES], gap[MODBUS_MAX_SLAVES];
    sched_init(&s, p, 1, 0);
    simulate(&s, 0, 10000, 30, polls, gap);
    CHECK_EQ(polls[0], 100);
    CHECK_EQ(gap[0], 100);
}

static void overload_skips_and_counts(void)
{
    /* three lines at 100 Hz each, but a poll takes 6 ms: the bus can do ~167/s.
     * Every line must still get a fair share, and the shortfall is counted. */
    PollSched s;
    uint32_t p[3] = {10, 10, 10};
    uint32_t polls[MODBUS_MAX_SLAVES], gap[MODBUS_MAX_SLAVES];
    sched_init(&s, p, 3, 0);
    simulate(&s, 0, 6000, 6, polls, gap);
    uint32_t total = polls[0] + polls[1] + polls[2];
    CHECK(total >= 990 && total <= 1001);    /* bus saturated */
    for (int i = 0; i < 3; i++) {
        CHECK(polls[i] >= 320 && polls[i] <= 340);
        CHECK(gap[i] <= 20);
    }
    CHECK(s.skipped > 700);
}

static void slow_line_not_starved_by_fast_ones(void)
{
    /* a 20 Hz line saturating most of the bus must not starve a 1 s line */
    PollSched s;
    uint32_t p[2] = {10, 1000};
    uint32_t polls[MODBUS_MAX_SLAVES], gap[MODBUS_MAX_SLAVES];
    sched_init(&s, p, 2, 0);
    simulate(&s, 0, 10000, 9, polls, gap);
    CHECK(polls[1] >= 10);
    CHECK(gap[1] <= 1009);
}

static void tick_wraparound(void)
{
    PollSched s;
    uint32_t p[2] = {50, 1000};
    uint32_t polls[MODBUS_MAX_SLAVES], gap[MODBUS_MAX_SLAVES];
    uint32_t t0 = 0xFFFFFFFFu - 20000u;       /* crosses zero after 20 s */
    sched_init(&s, p, 2, t0);
    simulate(&s, t0, 40000, 3, polls, gap);
    CHECK_EQ(polls[0], 800);
    CHECK_EQ(polls[1], 40);
    CHECK(gap[0] <= 53);
    CHECK(gap[1] <= 1003);
}

static void zero_period_and_bad_line_safe(void)
{
    PollSched s;
    uint32_t p[1] = {0};
    sched_init(&s, p, 1, 0);
    CHECK_EQ(s.period[0], 1);
    sched_done(&s, 5, 10);                    /* out of range: ignored */
    uint32_t wait = 0;
    CHECK_EQ(sched_pick(&s, 0, &wait), 0);
}

static void poke_makes_line_due_now(void)
{
    PollSched s;
    uint32_t p[2] = {1000, 1000};
    sched_init(&s, p, 2, 0);
    uint32_t wait;
    sched_done(&s, 0, 1);
    sched_done(&s, 1, 2);
    CHECK_EQ(sched_pick(&s, 10, &wait), -1);
    sched_poke(&s, 1, 10);
    CHECK_EQ(sched_pick(&s, 10, &wait), 1);
    sched_done(&s, 1, 11);
    CHECK_EQ(s.skipped, 0);
    CHECK_EQ(sched_pick(&s, 11, &wait), -1);   /* not polled again right away */
    sched_poke(&s, 5, 11);                     /* bad line: ignored */
    CHECK_EQ(sched_pick(&s, 11, &wait), -1);
}

/* Bus where the lines in `dead` never answer: a poll costs `cost` ticks, or
 * `cost_timeout` for a dead line (the whole reply timeout). Reports the polls
 * per line; skipped slots are in s->skipped. */
static uint32_t simulate_dead(PollSched *s, uint32_t t0, uint32_t duration, uint32_t cost,
                              uint32_t cost_timeout, uint64_t dead, uint32_t *polls)
{
    uint32_t now = t0;
    for (int i = 0; i < MODBUS_MAX_SLAVES; i++) polls[i] = 0;
    while ((uint32_t)(now - t0) < duration) {
        uint32_t wait = 0;
        int line = sched_pick(s, now, &wait);
        if (line < 0) { now += wait; continue; }
        bool d = (dead >> line) & 1u;
        polls[line]++;
        now += d ? cost_timeout : cost;
        sched_result(s, (uint8_t)line, !d);
        sched_done(s, (uint8_t)line, now);
    }
    return now;
}

/* The F1 bus as found on 2026-12-12: 2 input lines at 100 ms, 20 relay
 * states at 2 s, 20 counter lines at 30 s, 4 coil lines at 2 s; relay modules
 * 108 and 109 (lines 26-41) dead. Without the back-off this was 73-93 missed
 * slots per 10 s on the board (modbus_timeout_ms=100). A dead poll must also
 * be shorter than the input period, or the input line misses a slot on every
 * one: with modbus_timeout_ms=50 it takes ~54 ms. */
static void dead_slaves_back_off_and_free_the_bus(void)
{
    PollSched s;
    uint32_t p[46], polls[MODBUS_MAX_SLAVES];
    p[0] = p[1] = 100;
    for (int i = 2; i < 42; i += 2) { p[i] = 2000; p[i + 1] = 30000; }
    for (int i = 42; i < 46; i++) p[i] = 2000;
    uint64_t dead = 0;
    for (int i = 26; i < 42; i++) dead |= 1ull << i;
    sched_init(&s, p, 46, 0);
    /* first 100 s: the dead lines go silent after 3 polls (90 s at 30 s) */
    uint32_t now = simulate_dead(&s, 0, 100000, 17, 54, dead, polls);
    for (int i = 26; i < 42; i++) CHECK(sched_silent(&s, (uint8_t)i));
    CHECK(!sched_silent(&s, 0));
    /* then 5 minutes: no slot missed, input lines on time, dead ones probed
     * every 10 s (2 s lines) or keep their 30 s period */
    uint32_t skipped = s.skipped;
    simulate_dead(&s, now, 300000, 17, 54, dead, polls);
    CHECK_EQ(s.skipped - skipped, 0);
    CHECK(polls[0] >= 2990 && polls[1] >= 2990);
    CHECK(polls[26] >= 29 && polls[26] <= 31);     /* 108 relay state: 300 s / 10 s */
    CHECK(polls[27] >= 9 && polls[27] <= 11);      /* 108 counters stay at 30 s */
    CHECK(polls[2] >= 149);                        /* live relay state still every 2 s */
}

static void answer_restores_the_period(void)
{
    PollSched s;
    uint32_t p[1] = {2000}, polls[MODBUS_MAX_SLAVES];
    sched_init(&s, p, 1, 0);
    uint32_t now = simulate_dead(&s, 0, 60000, 17, 104, 1, polls);
    CHECK(sched_silent(&s, 0));
    CHECK(polls[0] <= 3 + 6 + 1);                  /* 3 at 2 s, then every 10 s */
    /* the module is reset and answers again: read within 10 s, then every 2 s */
    simulate_dead(&s, now, 10000, 17, 104, 0, polls);
    CHECK(polls[0] >= 1);
    CHECK(!sched_silent(&s, 0));
    simulate_dead(&s, now + 10000, 20000, 17, 104, 0, polls);
    CHECK(polls[0] >= 9 && polls[0] <= 11);
}

static void silent_reported_once_and_any_reply_counts(void)
{
    PollSched s;
    uint32_t p[1] = {100};
    sched_init(&s, p, 1, 0);
    CHECK(!sched_result(&s, 0, false));
    CHECK(!sched_result(&s, 0, false));
    CHECK(sched_result(&s, 0, false));             /* 3rd in a row: goes silent, log it */
    CHECK(sched_silent(&s, 0));
    CHECK(!sched_result(&s, 0, false));            /* not reported again */
    CHECK(!sched_result(&s, 0, true));             /* exception/noise = alive */
    CHECK(!sched_silent(&s, 0));
    CHECK(!sched_result(&s, 0, false));            /* the count starts over */
    CHECK(!sched_silent(&s, 0));
    CHECK(!sched_result(&s, 9, false));            /* bad line ignored */
}

/* a module is back: its other lines are read at once, not up to 10 s later */
static void answer_wakes_the_silent_lines_of_the_slave(void)
{
    static DeviceConfig c;
    static PollSched s;
    uint32_t p[4] = {2000, 2000, 2000, 2000}, wait;
    c.slave_count = 4;
    c.slaves[0].id = c.slaves[1].id = c.slaves[2].id = 102;
    c.slaves[3].id = 103;
    sched_init(&s, p, 4, 0);
    for (int k = 0; k < 3; k++)
        for (uint8_t i = 0; i < 4; i++) { sched_result(&s, i, false); sched_done(&s, i, 100); }
    CHECK_EQ(sched_pick(&s, 5000, &wait), -1);
    sched_result(&s, 0, true);
    sched_wake(&s, &c, 102, 5000);
    CHECK_EQ(sched_pick(&s, 5000, &wait), 1);
    sched_result(&s, 1, true);
    sched_done(&s, 1, 5010);
    CHECK_EQ(sched_pick(&s, 5010, &wait), 2);
    /* line 2 never answers: woken once, then back to the slow rate */
    sched_result(&s, 2, false);
    sched_done(&s, 2, 5020);
    sched_wake(&s, &c, 102, 5030);
    CHECK_EQ(sched_pick(&s, 5030, &wait), -1);
    /* after an answer the next silence counts anew; the other slave is untouched */
    CHECK(sched_silent(&s, 3));
    sched_result(&s, 2, true);
    for (int k = 0; k < 3; k++) sched_result(&s, 2, false);
    sched_wake(&s, &c, 102, 5040);
    CHECK_EQ(sched_pick(&s, 5040, &wait), 2);
}

int main(void)
{
    RUN(equal_periods_spread_over_the_period);
    RUN(long_periods_spread_over_ten_seconds);
    RUN(slow_group_does_not_hold_back_fast_lines);
    RUN(rates_follow_periods);
    RUN(idle_bus_is_not_flooded);
    RUN(no_drift_with_slow_replies);
    RUN(overload_skips_and_counts);
    RUN(slow_line_not_starved_by_fast_ones);
    RUN(tick_wraparound);
    RUN(zero_period_and_bad_line_safe);
    RUN(poke_makes_line_due_now);
    RUN(dead_slaves_back_off_and_free_the_bus);
    RUN(answer_restores_the_period);
    RUN(silent_reported_once_and_any_reply_counts);
    RUN(answer_wakes_the_silent_lines_of_the_slave);
    TEST_MAIN_END();
}
