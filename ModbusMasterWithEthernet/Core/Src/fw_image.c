/*
 * fw_image.c — see fw_image.h. No libc: the bootloader links this too.
 */
#include "fw_image.h"

#define HDR_SIZE      ((uint32_t)sizeof(FwHeader))
#define HDR_CRC_SPAN  (HDR_SIZE - 4u)
#define CHUNK         64u          /* bytes per program/kick step */

_Static_assert(sizeof(FwHeader) == 64, "FwHeader is 64 bytes in the .fw file");

uint32_t fwi_crc32(uint32_t crc, const uint8_t *p, uint32_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (unsigned k = 0; k < 8u; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static uint32_t header_crc(const FwHeader *h)
{
    FwHeader c = *h;
    c.applied = FWI_PENDING;
    return fwi_crc32(0, (const uint8_t *)&c, HDR_CRC_SPAN);
}

const char *fwi_check_header(const FwHeader *h)
{
    if (h->magic != FWI_MAGIC) return "not a firmware file (magic)";
    if (h->format != FWI_FORMAT) return "unknown file format";
    if (h->hdr_crc != header_crc(h)) return "header CRC mismatch";
    if (h->length < 8u || h->length > FWI_MAX_IMAGE) return "image size out of range";
    if (h->version[FWI_VERSION_LEN - 1u] != '\0') return "version not terminated";
    return 0;
}

const char *fwi_check_vectors(const uint8_t v[8])
{
    uint32_t sp = (uint32_t)v[0] | (uint32_t)v[1] << 8 | (uint32_t)v[2] << 16 | (uint32_t)v[3] << 24;
    uint32_t pc = (uint32_t)v[4] | (uint32_t)v[5] << 8 | (uint32_t)v[6] << 16 | (uint32_t)v[7] << 24;
    if (sp <= FWI_RAM_START || sp > FWI_RAM_END) return "stack pointer not in RAM";
    if (!(pc & 1u) || pc < FWI_APP_ADDR || pc >= FWI_APP_ADDR + FWI_APP_SIZE)
        return "not linked for 0x08001000 (reset vector outside slot A)";
    return 0;
}

static void kick(const FwiFlashOps *o) { if (o->kick) o->kick(o->ctx); }

static uint32_t flash_crc(const FwiFlashOps *o, uint32_t addr, uint32_t len)
{
    uint32_t crc = 0;
    while (len) {
        uint32_t n = len < 4096u ? len : 4096u;
        crc = fwi_crc32(crc, o->read(o->ctx, addr, n), n);
        addr += n; len -= n;
        kick(o);
    }
    return crc;
}

/* ---------------------------------------------------------------- writer */

static int fail(FwiWriter *w, const char *why)
{
    if (!w->err) w->err = why;
    return -1;
}

void fwi_writer_begin(FwiWriter *w, const FwiFlashOps *ops)
{
    uint8_t *b = (uint8_t *)w;
    for (uint32_t i = 0; i < sizeof *w; i++) b[i] = 0;
    w->ops = *ops;
    w->erased_to = FWI_DL_DATA;
}

/* Program an even number of image bytes at image offset off. */
static int put(FwiWriter *w, uint32_t off, const uint8_t *d, uint32_t n)
{
    uint32_t addr = FWI_DL_DATA + off;
    while (addr + n > w->erased_to) {
        if (w->ops.erase_page(w->ops.ctx, w->erased_to) < 0) return fail(w, "flash erase failed");
        w->erased_to += FWI_PAGE;
    }
    if (w->ops.program(w->ops.ctx, addr, d, n) < 0) return fail(w, "flash write failed");
    return 0;
}

int fwi_writer_feed(FwiWriter *w, const uint8_t *data, uint32_t len)
{
    if (w->err) return -1;
    /* the header: checked before anything is erased */
    while (len && w->got < HDR_SIZE) {
        ((uint8_t *)&w->hdr)[w->got++] = *data++;
        len--;
        if (w->got == HDR_SIZE) {
            const char *e = fwi_check_header(&w->hdr);
            if (e) return fail(w, e);
            /* no stale pending header may survive a half-written slot B */
            if (w->ops.erase_page(w->ops.ctx, FWI_DL_ADDR) < 0) return fail(w, "flash erase failed");
        }
    }
    if (!len) return 0;
    uint32_t off = w->got - HDR_SIZE;            /* image offset of data[0] */
    if (off + len > w->hdr.length) return fail(w, "file longer than its header says");
    for (uint32_t i = 0; i < len && off + i < 8u; i++) {
        w->first8[off + i] = data[i];
        if (off + i == 7u) {
            const char *e = fwi_check_vectors(w->first8);
            if (e) return fail(w, e);
        }
    }
    w->got += len;

    uint8_t pair[2];
    if (w->has_odd) {                            /* complete the waiting halfword */
        pair[0] = w->odd; pair[1] = *data++; len--;
        w->has_odd = false;
        if (put(w, off - 1u, pair, 2) < 0) return -1;
        off++;
    }
    while (len >= 2u) {
        uint32_t n = len >= CHUNK ? CHUNK : (len & ~1u);
        if (put(w, off, data, n) < 0) return -1;
        data += n; off += n; len -= n;
    }
    if (len) { w->odd = *data; w->has_odd = true; }
    return 0;
}

int fwi_writer_finish(FwiWriter *w)
{
    if (w->err) return -1;
    if (w->got < HDR_SIZE || w->got - HDR_SIZE != w->hdr.length)
        return fail(w, "file shorter than its header says");
    if (w->has_odd) {
        uint8_t pair[2] = { w->odd, 0xFFu };
        w->has_odd = false;
        if (put(w, w->hdr.length - 1u, pair, 2) < 0) return -1;
    }
    if (flash_crc(&w->ops, FWI_DL_DATA, w->hdr.length) != w->hdr.crc)
        return fail(w, "image CRC mismatch (download damaged or flash write failed)");
    /* header: everything but the magic first, so a cut leaves no valid header */
    const uint8_t *h = (const uint8_t *)&w->hdr;
    if (w->ops.program(w->ops.ctx, FWI_DL_ADDR + 4u, h + 4, HDR_SIZE - 4u) < 0 ||
        w->ops.program(w->ops.ctx, FWI_DL_ADDR, h, 4u) < 0)
        return fail(w, "flash write failed (header)");
    const FwHeader *f = (const FwHeader *)w->ops.read(w->ops.ctx, FWI_DL_ADDR, HDR_SIZE);
    if (fwi_check_header(f) || f->applied != FWI_PENDING)
        return fail(w, "header does not read back");
    return 0;
}

/* ------------------------------------------------------------ bootloader */

static const FwHeader *pending(const FwiFlashOps *o)
{
    const FwHeader *h = (const FwHeader *)o->read(o->ctx, FWI_DL_ADDR, HDR_SIZE);
    return (fwi_check_header(h) == 0 && h->applied == FWI_PENDING) ? h : 0;
}

static int copy_once(const FwiFlashOps *o, const FwHeader *h)
{
    for (uint32_t a = FWI_APP_ADDR; a < FWI_APP_ADDR + h->length; a += FWI_PAGE) {
        if (o->erase_page(o->ctx, a) < 0) return -1;
        kick(o);
    }
    uint32_t len = (h->length + 1u) & ~1u;          /* the writer padded an odd byte */
    for (uint32_t off = 0; off < len; off += CHUNK) {
        uint32_t n = len - off < CHUNK ? len - off : CHUNK;
        if (o->program(o->ctx, FWI_APP_ADDR + off, o->read(o->ctx, FWI_DL_DATA + off, n), n) < 0)
            return -1;
        if ((off & 2047u) == 0u) kick(o);
    }
    return flash_crc(o, FWI_APP_ADDR, h->length) == h->crc ? 0 : -1;
}

FwiApply fwi_apply(const FwiFlashOps *o)
{
    const FwHeader *h = pending(o);
    if (!h) return FWI_NOTHING;
    if (fwi_check_vectors(o->read(o->ctx, FWI_DL_DATA, 8)) ||
        flash_crc(o, FWI_DL_DATA, h->length) != h->crc)
        return FWI_BAD_DOWNLOAD;
    for (unsigned t = 0; t < FWI_COPY_TRIES; t++) {
        if (copy_once(o, h) == 0) {
            static const uint8_t zero[2] = { 0, 0 };
            (void)o->program(o->ctx, FWI_DL_ADDR + 6u, zero, 2);   /* applied */
            return FWI_COPIED;
        }
    }
    return FWI_COPY_FAILED;
}

bool fwi_app_present(const FwiFlashOps *o)
{
    return fwi_check_vectors(o->read(o->ctx, FWI_APP_ADDR, 8)) == 0;
}

const char *fwi_running_version(const FwiFlashOps *o)
{
    const FwHeader *h = (const FwHeader *)o->read(o->ctx, FWI_DL_ADDR, HDR_SIZE);
    if (fwi_check_header(h) || h->applied != FWI_APPLIED) return 0;
    if (flash_crc(o, FWI_APP_ADDR, h->length) != h->crc) return 0;
    return h->version;
}
