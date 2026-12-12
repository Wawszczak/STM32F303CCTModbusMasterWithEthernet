/*
 * Host tests for Core/Src/fw_image.c: the download writer (application) and
 * the copy step (bootloader) on a simulated STM32F3 flash, with power cuts.
 *
 * The flash model follows the STM32F3 rules: erase sets a 2 KB page to 0xFF;
 * a halfword can be programmed only while it reads 0xFFFF, except that
 * 0x0000 may always be written. A cut stops before the n-th operation; a
 * cut erase leaves the page half garbage.
 *
 * Optional: test_fw_image <file.fw> also runs a file made by tools/mkfw.py.
 */
#include "test.h"
#include "fw_image.h"
#include <setjmp.h>
#include <stdlib.h>

static uint32_t flash_words[FWI_FLASH_SIZE / 4];
#define FL ((uint8_t *)flash_words)
static long    budget = -1;          /* operations until the power cut, -1 = none */
static jmp_buf cut;
static unsigned erases, kicks;

static uint32_t at(uint32_t addr)
{
    if (addr < FWI_FLASH_BASE || addr >= FWI_FLASH_BASE + FWI_FLASH_SIZE) {
        printf("  address 0x%08x outside flash\n", addr);
        abort();
    }
    return addr - FWI_FLASH_BASE;
}

static void spend(void)
{
    if (budget == 0) longjmp(cut, 1);
    if (budget > 0) budget--;
}

static int f_erase(void *ctx, uint32_t addr)
{
    (void)ctx;
    uint32_t o = at(addr);
    if (o % FWI_PAGE) { printf("  erase not page aligned\n"); abort(); }
    if (budget == 0) {                         /* cut in the middle of the erase */
        for (uint32_t i = 0; i < FWI_PAGE / 2; i++) FL[o + i] = (uint8_t)(i * 7u);
        longjmp(cut, 1);
    }
    spend();
    memset(FL + o, 0xFF, FWI_PAGE);
    erases++;
    return 0;
}

static int f_program(void *ctx, uint32_t addr, const uint8_t *d, uint32_t n)
{
    (void)ctx;
    if ((addr | n) & 1u) { printf("  odd program\n"); abort(); }
    uint8_t tmp[256];                          /* d may point into the flash itself */
    if (n > sizeof tmp) abort();
    memcpy(tmp, d, n);
    for (uint32_t i = 0; i < n; i += 2) {
        spend();
        uint32_t o = at(addr + i);
        uint16_t cur = (uint16_t)(FL[o] | FL[o + 1] << 8);
        uint16_t val = (uint16_t)(tmp[i] | tmp[i + 1] << 8);
        if (cur != 0xFFFFu && val != 0u) return -1;   /* PGERR */
        FL[o] = tmp[i]; FL[o + 1] = tmp[i + 1];
    }
    return 0;
}

static const uint8_t *f_read(void *ctx, uint32_t addr, uint32_t len)
{
    (void)ctx;
    (void)at(addr + len - 1u);
    return FL + at(addr);
}

static void f_kick(void *ctx) { (void)ctx; kicks++; }

static const FwiFlashOps OPS = { f_erase, f_program, f_read, f_kick, NULL };

/* ---------------------------------------------------------------- images */

static uint8_t *image(uint32_t len, uint32_t seed)
{
    uint8_t *p = malloc(len);
    for (uint32_t i = 0; i < len; i++) { seed = seed * 1103515245u + 12345u; p[i] = (uint8_t)(seed >> 16); }
    uint32_t sp = FWI_RAM_END, pc = FWI_APP_ADDR + 0x1C5u;
    memcpy(p, &sp, 4); memcpy(p + 4, &pc, 4);
    return p;
}

/* .fw file = header + image */
static uint8_t *fw_file(const uint8_t *img, uint32_t len, const char *ver)
{
    uint8_t *f = malloc(sizeof(FwHeader) + len);
    FwHeader h;
    memset(&h, 0, sizeof h);
    h.magic = FWI_MAGIC; h.format = FWI_FORMAT; h.applied = FWI_PENDING;
    h.length = len; h.crc = fwi_crc32(0, img, len);
    snprintf(h.version, sizeof h.version, "%s", ver);
    h.hdr_crc = fwi_crc32(0, (const uint8_t *)&h, 60);
    memcpy(f, &h, sizeof h);
    memcpy(f + sizeof h, img, len);
    return f;
}

static void reset_flash(const uint8_t *app, uint32_t len)
{
    memset(FL, 0xFF, FWI_FLASH_SIZE);
    if (app) memcpy(FL + at(FWI_APP_ADDR), app, len);
    budget = -1; erases = kicks = 0;
}

/* Feed in uneven chunks, as TFTP blocks and pbuf chains would. */
static int download(const uint8_t *file, uint32_t n, const char **err)
{
    static FwiWriter w;
    fwi_writer_begin(&w, &OPS);
    uint32_t pos = 0, k = 0;
    static const uint32_t sizes[] = { 1, 63, 512, 3, 200, 511, 2, 512, 77 };
    while (pos < n) {
        uint32_t c = sizes[k++ % 9];
        if (c > n - pos) c = n - pos;
        if (fwi_writer_feed(&w, file + pos, c) < 0) { *err = w.err; return -1; }
        pos += c;
    }
    int r = fwi_writer_finish(&w);
    *err = w.err;
    return r;
}

static bool app_is(const uint8_t *img, uint32_t len)
{
    return memcmp(FL + at(FWI_APP_ADDR), img, len) == 0;
}

/* ----------------------------------------------------------------- tests */

static void update_end_to_end(void)
{
    const uint32_t old_len = 90001, new_len = 104857;   /* odd and even */
    uint8_t *old = image(old_len, 1), *img = image(new_len, 2);
    uint8_t *f = fw_file(img, new_len, "v1.2-3-gabc");
    reset_flash(old, old_len);
    const char *err = NULL;
    CHECK_EQ(download(f, (uint32_t)sizeof(FwHeader) + new_len, &err), 0);
    if (err) printf("  %s\n", err);
    CHECK(app_is(old, old_len));                        /* the running app is not touched */
    CHECK(fwi_running_version(&OPS) == NULL);
    CHECK_EQ(fwi_apply(&OPS), FWI_COPIED);
    CHECK(app_is(img, new_len));
    CHECK(fwi_app_present(&OPS));
    CHECK(kicks > 50);                                  /* the SP706 is fed while copying */
    CHECK_EQ(fwi_apply(&OPS), FWI_NOTHING);             /* applied once only */
    CHECK_STR(fwi_running_version(&OPS), "v1.2-3-gabc");
    /* a second update over the first */
    uint8_t *img2 = image(60000, 3), *f2 = fw_file(img2, 60000, "v1.3");
    CHECK_EQ(download(f2, (uint32_t)sizeof(FwHeader) + 60000, &err), 0);
    CHECK_EQ(fwi_apply(&OPS), FWI_COPIED);
    CHECK(app_is(img2, 60000));
    CHECK_STR(fwi_running_version(&OPS), "v1.3");
    free(old); free(img); free(f); free(img2); free(f2);
}

static void bad_files_touch_nothing(void)
{
    const uint32_t len = 20000;
    uint8_t *old = image(len, 4), *img = image(len, 5);
    const char *err;
    for (int c = 0; c < 6; c++) {
        uint8_t *f = fw_file(img, len, "v2");
        uint32_t n = (uint32_t)sizeof(FwHeader) + len;
        FwHeader *h = (FwHeader *)f;
        switch (c) {
        case 0: h->magic ^= 1; break;                       /* not a .fw */
        case 1: h->version[0] ^= 1; break;                  /* header CRC */
        case 2: h->length = FWI_MAX_IMAGE + 2; h->hdr_crc = fwi_crc32(0, f, 60); break;
        case 3: f[sizeof(FwHeader) + 5000] ^= 0x10; break;  /* damaged in transit */
        case 4: n -= 100; break;                            /* cut short */
        case 5: {                                           /* linked for 0x08000000 */
            uint32_t pc = 0x080001C5u;
            memcpy(f + sizeof(FwHeader) + 4, &pc, 4);
            h->crc = fwi_crc32(0, f + sizeof(FwHeader), len);
            h->hdr_crc = fwi_crc32(0, f, 60);
            break;
        }
        }
        reset_flash(old, len);
        /* a previous image waiting in slot B must not survive a failed download */
        err = NULL;
        CHECK(download(f, n, &err) < 0);
        CHECK(err != NULL);
        if (c <= 2) CHECK_EQ(erases, 0);                    /* refused before any erase */
        CHECK_EQ(fwi_apply(&OPS), FWI_NOTHING);
        CHECK(app_is(old, len));
        free(f);
    }
    free(old); free(img);
}

static void power_cut_while_copying(void)
{
    const uint32_t len = 30001;
    uint8_t *old = image(len, 6), *img = image(len, 7), *f = fw_file(img, len, "v3");
    unsigned trials = 0, ok = 0;
    for (long b = 0; b < 16000; b += 97) {
        reset_flash(old, len);
        const char *err;
        CHECK_EQ(download(f, (uint32_t)sizeof(FwHeader) + len, &err), 0);
        budget = b;
        if (setjmp(cut) == 0) {
            (void)fwi_apply(&OPS);
        }
        budget = -1;                                   /* power back: boot again */
        FwiApply r = fwi_apply(&OPS);
        trials++;
        if (r == FWI_COPIED || (r == FWI_NOTHING && app_is(img, len))) ok++;
        if (!app_is(img, len)) printf("  cut after %ld operations: slot A wrong (apply %d)\n", b, r);
    }
    CHECK_EQ(ok, trials);
    free(old); free(img); free(f);
}

static void power_cut_while_downloading(void)
{
    const uint32_t len = 12000;
    uint8_t *old = image(len, 8), *img = image(len, 9), *f = fw_file(img, len, "v4");
    unsigned bad = 0;
    for (long b = 0; b < 6200; b += 13) {
        reset_flash(old, len);
        const char *err;
        budget = b;
        volatile bool finished = false;
        if (setjmp(cut) == 0) {
            finished = download(f, (uint32_t)sizeof(FwHeader) + len, &err) == 0;
        }
        budget = -1;
        FwiApply r = fwi_apply(&OPS);
        /* either the whole new image or the old one, never a mix */
        if (finished ? !(r == FWI_COPIED && app_is(img, len)) : !(r == FWI_NOTHING && app_is(old, len)))
            bad++;
    }
    CHECK_EQ(bad, 0);
    free(old); free(img); free(f);
}

static void slot_b_damaged_after_download(void)
{
    const uint32_t len = 8000;
    uint8_t *old = image(len, 10), *img = image(len, 11), *f = fw_file(img, len, "v5");
    reset_flash(old, len);
    const char *err;
    CHECK_EQ(download(f, (uint32_t)sizeof(FwHeader) + len, &err), 0);
    FL[at(FWI_DL_DATA + 4000)] ^= 0x01;                    /* a flipped bit in slot B */
    CHECK_EQ(fwi_apply(&OPS), FWI_BAD_DOWNLOAD);
    CHECK(app_is(old, len));
    free(old); free(img); free(f);
}

/* A worn slot A: writes report success but nothing sticks. */
static int f_program_lost(void *ctx, uint32_t addr, const uint8_t *d, uint32_t n)
{
    if (addr >= FWI_APP_ADDR && addr < FWI_APP_ADDR + FWI_APP_SIZE) return 0;
    return f_program(ctx, addr, d, n);
}

static void copy_that_never_verifies(void)
{
    const uint32_t len = 5000;
    uint8_t *old = image(len, 12), *img = image(len, 13), *f = fw_file(img, len, "v6");
    reset_flash(old, len);
    const char *err;
    CHECK_EQ(download(f, (uint32_t)sizeof(FwHeader) + len, &err), 0);
    FwiFlashOps worn = OPS;
    worn.program = f_program_lost;
    erases = 0;
    CHECK_EQ(fwi_apply(&worn), FWI_COPY_FAILED);
    CHECK_EQ(erases, FWI_COPY_TRIES * 3u);          /* 3 pages, retried */
    CHECK_EQ(fwi_apply(&OPS), FWI_COPIED);          /* still pending: a good flash finishes it */
    CHECK(app_is(img, len));
    free(old); free(img); free(f);
}

static void crc_matches_zlib(void)
{
    CHECK_EQ(fwi_crc32(0, (const uint8_t *)"123456789", 9), 0xCBF43926u);
    CHECK_EQ(fwi_crc32(fwi_crc32(0, (const uint8_t *)"1234", 4), (const uint8_t *)"56789", 5), 0xCBF43926u);
}

static const char *g_path;

static void real_file(void)
{
    const char *path = g_path;
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL);
    if (!fp) return;
    static uint8_t buf[FWI_MAX_IMAGE + 4096];
    uint32_t n = (uint32_t)fread(buf, 1, sizeof buf, fp);
    fclose(fp);
    reset_flash(NULL, 0);
    const char *err = NULL;
    int r = download(buf, n, &err);
    printf("  %s: %u bytes, download %s%s\n", path, n, r == 0 ? "ok" : "FAILED: ", r == 0 ? "" : err);
    CHECK_EQ(r, 0);
    CHECK_EQ(fwi_apply(&OPS), FWI_COPIED);
    CHECK(fwi_running_version(&OPS) != NULL);
    if (fwi_running_version(&OPS)) printf("  version %s\n", fwi_running_version(&OPS));
}

int main(int argc, char **argv)
{
    RUN(crc_matches_zlib);
    RUN(update_end_to_end);
    RUN(bad_files_touch_nothing);
    RUN(slot_b_damaged_after_download);
    RUN(power_cut_while_downloading);
    RUN(power_cut_while_copying);
    RUN(copy_that_never_verifies);
    if (argc > 1) { g_path = argv[1]; RUN(real_file); }
    TEST_MAIN_END();
}
