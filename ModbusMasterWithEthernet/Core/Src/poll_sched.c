/*
 * poll_sched.c — per-line Modbus poll schedule, see poll_sched.h
 */
#include "poll_sched.h"

/* signed distance a - b on a wrapping 32-bit clock */
static int32_t diff(uint32_t a, uint32_t b) { return (int32_t)(a - b); }

void sched_init(PollSched *s, const uint32_t *period, uint8_t count, uint32_t now)
{
    if (count > MODBUS_MAX_SLAVES) count = MODBUS_MAX_SLAVES;
    s->count = count;
    s->skipped = 0;
    for (uint8_t i = 0; i < count; i++) {
        s->period[i] = period[i] ? period[i] : 1u;
        s->due[i] = now;
        s->polls[i] = 0;
    }
}

int sched_pick(const PollSched *s, uint32_t now, uint32_t *wait)
{
    int best = -1;
    int32_t best_late = 0;          /* now - due of the chosen line */
    int32_t soonest = INT32_MAX;    /* due - now of the earliest future line */
    for (uint8_t i = 0; i < s->count; i++) {
        int32_t late = diff(now, s->due[i]);
        if (late >= 0) {
            if (best < 0 || late > best_late) { best = i; best_late = late; }
        } else if (-late < soonest) {
            soonest = -late;
        }
    }
    if (best < 0 && wait) *wait = (s->count ? (uint32_t)soonest : UINT32_MAX);
    return best;
}

void sched_done(PollSched *s, uint8_t line, uint32_t now)
{
    if (line >= s->count) return;
    s->polls[line]++;
    uint32_t p = s->period[line];
    uint32_t next = s->due[line] + p;
    int32_t behind = diff(now, next);
    if (behind > 0) {
        /* the next slot passed while the bus was busy: the bus is overloaded.
         * Do not poll this line back-to-back to catch up; restart its cadence
         * from now, so every line waits its turn behind the ones served
         * longer ago (a fair round-robin). Whole periods lost are counted. */
        s->skipped += (uint32_t)behind / p + 1u;
        next = now;
    }
    s->due[line] = next;
}

void sched_poke(PollSched *s, uint8_t line, uint32_t now)
{
    if (line >= s->count) return;
    /* due now unless it already is: an overdue line keeps its earlier deadline
     * (its priority), and sched_done then resumes the cadence from `now` */
    if ((int32_t)(s->due[line] - now) > 0) s->due[line] = now;
}
