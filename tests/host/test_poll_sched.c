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

static void all_due_at_start_in_order(void)
{
    PollSched s;
    uint32_t p[3] = {100, 100, 100};
    sched_init(&s, p, 3, 1000);
    uint32_t wait;
    CHECK_EQ(sched_pick(&s, 1000, &wait), 0);
    sched_done(&s, 0, 1001);
    CHECK_EQ(sched_pick(&s, 1001, &wait), 1);
    sched_done(&s, 1, 1002);
    CHECK_EQ(sched_pick(&s, 1002, &wait), 2);
    sched_done(&s, 2, 1003);
    CHECK_EQ(sched_pick(&s, 1003, &wait), -1);
    CHECK_EQ(wait, 97);                       /* line 0 due again at 1100 */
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

int main(void)
{
    RUN(all_due_at_start_in_order);
    RUN(rates_follow_periods);
    RUN(idle_bus_is_not_flooded);
    RUN(no_drift_with_slow_replies);
    RUN(overload_skips_and_counts);
    RUN(slow_line_not_starved_by_fast_ones);
    RUN(tick_wraparound);
    RUN(zero_period_and_bad_line_safe);
    RUN(poke_makes_line_due_now);
    TEST_MAIN_END();
}
