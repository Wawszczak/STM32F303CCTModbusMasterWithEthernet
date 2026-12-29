/*
 * restore.c — see restore.h
 */
#include "restore.h"
#include <string.h>

void rst_init(Restore *r, const DeviceConfig *cfg)
{
    memset(r, 0, sizeof(*r));
    r->cfg = cfg;
}

/* Forget the restores that began more than RST_WINDOW_MS ago */
static void drop_old_events(RestoreLine *l, uint32_t now)
{
    uint8_t n = 0;
    for (uint8_t i = 0; i < l->events; i++)
        if (now - l->event_at[i] < RST_WINDOW_MS) l->event_at[n++] = l->event_at[i];
    l->events = n;
}

/* Give up on this line: what the module has is the truth from now on */
static void stop(RestoreLine *l, uint32_t now)
{
    l->active = false;
    l->pending = 0;
    l->stopped = true;
    l->stopped_at = now;
}

static void resume(RestoreLine *l)
{
    l->stopped = false;
    l->events = 0;
    l->tries = 0;
}

uint32_t rst_read(Restore *r, uint8_t line, const uint16_t *regs, uint32_t now, RestoreEvent *ev)
{
    *ev = RST_NONE;
    if (line >= r->cfg->slave_count) return 0;
    const ModbusSlaveConfig *sl = &r->cfg->slaves[line];
    if (sl->restore_mask == 0u) return 0;
    RestoreLine *l = &r->line[line];

    uint32_t is = 0, usable = 0;            /* state read; values that are 0 or 1 */
    for (uint8_t i = 0; i < sl->reg_count && i < 32u; i++) {
        uint16_t v = mb_is_bits(sl->function) ? (uint16_t)((regs[i / 16u] >> (i % 16u)) & 1u) : regs[i];
        if (v <= 1u) usable |= (uint32_t)1u << i;
        if (v == 1u) is |= (uint32_t)1u << i;
    }
    usable &= sl->restore_mask;

    uint32_t fresh = usable & ~l->known;    /* first read: take it as it is */
    l->want = (l->want & ~fresh) | (is & fresh);
    l->known |= fresh;
    uint32_t diff = (is ^ l->want) & usable;
    uint32_t late = diff & l->settling;     /* written just now: ask once more */
    l->settling = 0;

    if (l->stopped) {
        if (diff) {
            l->want ^= diff;
            l->stopped_at = now;
        } else if (now - l->stopped_at >= RST_WINDOW_MS) {
            resume(l);
            *ev = RST_RESUMED;
        }
        return 0;
    }

    if (diff == 0u) {
        if (l->active) *ev = RST_DONE;
        l->active = false;
        l->pending = 0;
        l->tries = 0;
        return 0;
    }

    uint32_t hold = diff;
    diff &= ~late;
    if (!l->active) {
        if (diff == 0u) return hold;
        drop_old_events(l, now);
        if (l->events >= RST_MAX_EVENTS) {
            l->want ^= diff;
            stop(l, now);
            *ev = RST_STOP_LOOP;
            return 0;
        }
        l->event_at[l->events++] = now;
        l->active = true;
        l->tries = 0;
        l->pending = diff;
        *ev = RST_STARTED;
        return hold;
    }

    l->pending &= hold;                     /* a read in the middle of a round */
    if (l->pending == 0u && late == 0u) {
        if (++l->tries >= RST_MAX_TRIES) {
            l->want ^= diff;
            stop(l, now);
            *ev = RST_STOP_FAILED;
            return 0;
        }
        l->pending = diff;
    }
    return hold;
}

uint8_t rst_stopped(const Restore *r)
{
    uint8_t n = 0;
    for (uint8_t i = 0; i < r->cfg->slave_count; i++) n = (uint8_t)(n + r->line[i].stopped);
    return n;
}

bool rst_next(const Restore *r, uint32_t now, MbWrite *w, uint32_t *wait)
{
    int line = -1;
    uint32_t bits = 0;
    bool on = false;
    for (uint8_t i = 0; i < r->cfg->slave_count; i++) {
        const RestoreLine *l = &r->line[i];
        if (l->pending == 0u) continue;
        uint32_t off = l->pending & ~l->want;
        if (off) { line = i; bits = off; on = false; break; }      /* OFF first: takes load away */
        if (line < 0) { line = i; bits = l->pending; on = true; }
    }
    if (line < 0) return false;

    uint32_t gone = now - r->last_write, delay = r->cfg->modbus_restore_delay_ms;
    if (r->written && gone < delay) {
        if (wait && *wait > delay - gone) *wait = delay - gone;
        return false;
    }
    const ModbusSlaveConfig *sl = &r->cfg->slaves[line];
    uint8_t reg = 0;
    while (!((bits >> reg) & 1u)) reg++;
    w->line = (uint8_t)line;
    w->reg = reg;
    w->id = sl->id;
    w->function = mb_is_bits(sl->function) ? 5u : 6u;
    w->address = (uint16_t)(sl->start_reg + reg);
    w->value = !on ? 0u : w->function == 5u ? 0xFF00u : 1u;
    return true;
}

bool rst_corrected(Restore *r, const MbWrite *w, RestoreWrite res, uint32_t now)
{
    RestoreLine *l = &r->line[w->line];
    r->last_write = now;
    r->written = true;
    l->pending &= ~((uint32_t)1u << w->reg);
    /* a module that does not answer is off again: no point in trying the rest */
    if (res == RSTW_FAILED) l->pending = 0;
    if (res == RSTW_OK) l->settling |= (uint32_t)1u << w->reg;
    return l->pending == 0u;
}

void rst_command(Restore *r, uint8_t id, uint8_t function, uint16_t address, uint16_t value,
                 RestoreWrite res)
{
    uint8_t read_fc = function == 5u ? 1u : 3u;
    for (uint8_t i = 0; i < r->cfg->slave_count; i++) {
        const ModbusSlaveConfig *sl = &r->cfg->slaves[i];
        if (sl->id != id || sl->function != read_fc || address < sl->start_reg ||
            address >= (uint32_t)sl->start_reg + sl->reg_count) continue;
        uint8_t reg = (uint8_t)(address - sl->start_reg);
        if (reg >= 32u || !((sl->restore_mask >> reg) & 1u)) continue;

        RestoreLine *l = &r->line[i];
        uint32_t bit = (uint32_t)1u << reg;
        if (res != RSTW_OK && value != 0u) {
            /* Failed ON: the wanted state stays. But if the module is there and
             * only its answer was damaged, the output may well be on: let the
             * next read say. */
            if (res == RSTW_DAMAGED && !(l->want & bit)) {
                l->known &= ~bit;
                l->pending &= ~bit;
            }
            continue;
        }
        l->pending &= ~bit;                 /* the command replaces a waiting correction */
        if (l->stopped) resume(l);
        if (value == 0u)                              l->want &= ~bit;
        else if (function == 5u || value == 1u)       l->want |= bit;
        else { l->known &= ~bit; continue; }          /* not a plain on/off value */
        l->known |= bit;
        if (res == RSTW_OK) l->settling |= bit;
    }
}
