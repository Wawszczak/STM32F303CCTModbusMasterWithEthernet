/*
 * restore.h — put outputs back after their module lost power (slave= lines
 *             with mode "restore"; pure logic, host-tested).
 *
 * A relay module that comes back from a power cut has its outputs in its own
 * default state, while the gateway kept running and knows how they were. For
 * every value of a restore line this keeps the wanted state:
 *   - the first good read after start, then
 *   - every write the module confirmed (".../set" and cmd/write);
 *   - an OFF that failed counts too: a light switched off during the power cut
 *     must not come back. A failed ON does not: openHAB was told it failed,
 *     and the light must not go on by itself an hour later.
 * A read that differs starts a round: one corrective write per differing value
 * (OFF first), at least modbus_restore_delay_ms apart on the whole bus, then
 * the line is read again. Differing values are held back from MQTT meanwhile.
 * A value written just now may still read as before (a module that updates its
 * registers late), so it counts as different only from the second read on.
 *
 * The gateway stops restoring a line after RST_MAX_TRIES rounds that did not
 * bring the wanted state back, or when it would have to restore the line more
 * than RST_MAX_EVENTS times within RST_WINDOW_MS: it could be keeping an
 * overloaded power supply in a loop. The state the module really has is then
 * published and becomes the wanted one, so nothing old is switched on later.
 * The line is watched again after a command to it, or after RST_WINDOW_MS
 * without a change.
 *
 * Only values 0 and 1 are restored; a register holding anything else is left
 * alone. Times are ticks of a free-running uint32 ms counter.
 */
#pragma once
#include "device_config.h"
#include "mb_write.h"
#include <stdbool.h>
#include <stdint.h>

#define RST_MAX_TRIES   3u
#define RST_MAX_EVENTS  3u
#define RST_WINDOW_MS   600000u     /* 10 min */

typedef struct {
    uint32_t want;                  /* wanted state, one bit per value of the line */
    uint32_t known;                 /* values whose wanted state is known */
    uint32_t pending;               /* values still to be written in this round */
    uint32_t settling;              /* written since the last read, see above */
    uint32_t event_at[RST_MAX_EVENTS];   /* when the last restores began */
    uint32_t stopped_at;            /* stopped: time of the last change */
    uint8_t  events;                /* entries used in event_at[] */
    uint8_t  tries;                 /* rounds written since the line differed */
    bool     active;                /* the line differs and is being restored */
    bool     stopped;               /* gave up, see above */
} RestoreLine;

typedef struct {
    const DeviceConfig *cfg;
    uint32_t    last_write;         /* time of the last corrective write */
    bool        written;            /* last_write is set */
    RestoreLine line[MODBUS_MAX_SLAVES];
} Restore;

/* What a read changed (to log it once) */
typedef enum {
    RST_NONE = 0,
    RST_STARTED,                    /* the outputs changed by themselves: restoring */
    RST_DONE,                       /* the wanted state is back */
    RST_STOP_FAILED,                /* RST_MAX_TRIES rounds did not help */
    RST_STOP_LOOP,                  /* restored too often */
    RST_RESUMED,                    /* quiet for long enough: watched again */
} RestoreEvent;

/* How a write ended */
typedef enum {
    RSTW_OK = 0,
    RSTW_DAMAGED,                   /* some answer came, but not a good one: may have worked */
    RSTW_REFUSED,                   /* exception: the module is there but will not do it */
    RSTW_FAILED,                    /* no answer */
} RestoreWrite;

void rst_init(Restore *r, const DeviceConfig *cfg);

/* A good read of `line`; `regs` as from modbus_processReply() (FC1: bits packed
 * 16 per entry). Returns the values to hold back from MQTT (bit 0 = first). */
uint32_t rst_read(Restore *r, uint8_t line, const uint16_t *regs, uint32_t now, RestoreEvent *ev);

/* Lines the gateway gave up on, for now */
uint8_t rst_stopped(const Restore *r);

/* The next corrective write that may go out now. False if there is none; then
 * *wait (if there is one waiting) is lowered to the ticks until it may. */
bool rst_next(const Restore *r, uint32_t now, MbWrite *w, uint32_t *wait);

/* The write from rst_next() went out. True: the round is over, read the line. */
bool rst_corrected(Restore *r, const MbWrite *w, RestoreWrite res, uint32_t now);

/* A command from MQTT was carried out, or not. function 5 or 6, value as on
 * the wire (0xFF00 = coil on). */
void rst_command(Restore *r, uint8_t id, uint8_t function, uint16_t address, uint16_t value,
                 RestoreWrite res);
