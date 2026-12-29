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
    for (uint8_t i = 0; i < sizeof(s->woken) / sizeof(s->woken[0]); i++) s->woken[i] = 0;
    for (uint8_t i = 0; i < count; i++) {
        s->period[i] = period[i] ? period[i] : 1u;
        s->polls[i] = 0;
        s->timeouts[i] = 0;
    }
    /* Lines with the same period would otherwise stay due at the same instant
     * for good: 20 relay lines every 2 s are a 340 ms burst that holds back the
     * 100 ms input lines each time. Spread each such group evenly over its
     * period (over SCHED_SPREAD_MAX at most, so that every line is still read
     * soon after start); fixed cadences then keep the spacing. */
    for (uint8_t i = 0; i < count; i++) {
        uint32_t m = 0, j = 0;
        for (uint8_t k = 0; k < count; k++)
            if (s->period[k] == s->period[i]) { m++; if (k < i) j++; }
        uint32_t window = s->period[i] < SCHED_SPREAD_MAX ? s->period[i] : SCHED_SPREAD_MAX;
        s->due[i] = now + (uint32_t)((uint64_t)window * j / m);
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
    if (sched_silent(s, line) && p < SCHED_SILENT_RETRY) p = SCHED_SILENT_RETRY;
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

bool sched_silent(const PollSched *s, uint8_t line)
{
    return line < s->count && s->timeouts[line] >= SCHED_SILENT_AFTER;
}

bool sched_result(PollSched *s, uint8_t line, bool answered)
{
    if (line >= s->count) return false;
    if (answered) {
        s->timeouts[line] = 0;
        s->woken[line / 32u] &= ~((uint32_t)1u << (line % 32u));
        return false;
    }
    if (s->timeouts[line] < 0xFFu) s->timeouts[line]++;
    return s->timeouts[line] == SCHED_SILENT_AFTER;
}

void sched_wake(PollSched *s, const DeviceConfig *cfg, uint8_t id, uint32_t now)
{
    for (uint8_t i = 0; i < s->count; i++) {
        uint32_t bit = (uint32_t)1u << (i % 32u);
        if (cfg->slaves[i].id != id || !sched_silent(s, i) || (s->woken[i / 32u] & bit)) continue;
        s->woken[i / 32u] |= bit;
        sched_poke(s, i, now);
    }
}

void sched_poke(PollSched *s, uint8_t line, uint32_t now)
{
    if (line >= s->count) return;
    /* due now unless it already is: an overdue line keeps its earlier deadline
     * (its priority), and sched_done then resumes the cadence from `now` */
    if ((int32_t)(s->due[line] - now) > 0) s->due[line] = now;
}
