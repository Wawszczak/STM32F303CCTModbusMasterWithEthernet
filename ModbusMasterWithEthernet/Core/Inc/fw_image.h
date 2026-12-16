/*
 * fw_image.h — firmware update: flash layout, image format, download writer
 *              and the bootloader's copy step. Shared by the application,
 *              the bootloader (bootloader/) and the host tests; no HAL here,
 *              flash access goes through FwiFlashOps.
 *
 * Flash (256 KB, 2 KB pages):
 *
 *   0x08000000   4 KB  bootloader: copies a downloaded image, starts the app
 *   0x08001000 124 KB  slot A: the running application
 *   0x08020000 124 KB  slot B: download area
 *                        first page: header (FwHeader) of the image below
 *                        then up to FWI_MAX_IMAGE bytes of image
 *   0x0803F000   4 KB  unused
 *
 * Update, step by step:
 *   1. The application gets <prefix>/cmd/update <file>.fw and fetches the
 *      file over TFTP, writing it into slot B while it keeps running.
 *   2. The file is checked before anything is erased (header) and again
 *      after it is written (CRC of slot B as read back from flash). Only
 *      then is the header page written, magic last: a header in flash means
 *      a complete, checked image.
 *   3. Reboot. The bootloader sees a pending header, checks slot B again,
 *      copies it into slot A, checks slot A and marks the header applied.
 *      A power cut at any point repeats the copy on the next boot; a damaged
 *      slot B is never copied and the old application keeps running.
 *
 * The .fw file is FwHeader (64 B, little endian) followed by the raw
 * application binary linked for 0x08001000: tools/mkfw.py makes it.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FWI_PAGE          2048u
#define FWI_FLASH_BASE    0x08000000u
#define FWI_FLASH_SIZE    0x40000u
#define FWI_BOOT_SIZE     0x1000u
#define FWI_APP_ADDR      0x08001000u
#define FWI_APP_SIZE      0x1F000u                      /* 124 KB */
#define FWI_DL_ADDR       0x08020000u                   /* header page */
#define FWI_DL_SIZE       0x1F000u
#define FWI_DL_DATA       (FWI_DL_ADDR + FWI_PAGE)
#define FWI_MAX_IMAGE     (FWI_DL_SIZE - FWI_PAGE)      /* 122 KB */
#define FWI_RAM_START     0x20000000u
#define FWI_RAM_END       0x2000A000u                   /* 40 KB */

#define FWI_MAGIC         0x5747424Du                   /* "MBGW" */
#define FWI_FORMAT        1u
#define FWI_PENDING       0xFFFFu                       /* applied field */
#define FWI_APPLIED       0x0000u
#define FWI_VERSION_LEN   44u

typedef struct {
    uint32_t magic;
    uint16_t format;
    uint16_t applied;     /* FWI_PENDING in the file; the bootloader writes FWI_APPLIED */
    uint32_t length;      /* image bytes after the header */
    uint32_t crc;         /* CRC-32 (zlib) of the image */
    char     version[FWI_VERSION_LEN];   /* NUL-terminated, the build time YY-MM-DD.HH-MM */
    uint32_t hdr_crc;     /* CRC-32 of bytes 0-59 with applied = FWI_PENDING */
} FwHeader;

/* Flash access. read returns a pointer to len bytes at addr (memory mapped
 * on the MCU). erase_page and program return 0 or <0; program gets an even
 * addr and len. kick (may be NULL) is called between slow steps: the
 * bootloader feeds the SP706 there. */
typedef struct {
    int            (*erase_page)(void *ctx, uint32_t addr);
    int            (*program)(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len);
    const uint8_t *(*read)(void *ctx, uint32_t addr, uint32_t len);
    void           (*kick)(void *ctx);
    void            *ctx;
} FwiFlashOps;

/* zlib-compatible CRC-32: start with crc = 0. */
uint32_t fwi_crc32(uint32_t crc, const uint8_t *p, uint32_t n);

/* NULL if the header is valid, else why not. */
const char *fwi_check_header(const FwHeader *h);
/* NULL if the first 8 bytes of an image look like this layout's application
 * (stack pointer in RAM, reset handler in slot A), else why not. A binary
 * linked for 0x08000000 is refused here: copied into slot A it would never
 * start. */
const char *fwi_check_vectors(const uint8_t first8[8]);

/* ---- Application: write a downloaded .fw file into slot B ---- */
typedef struct {
    FwiFlashOps    ops;
    FwHeader       hdr;
    uint32_t       got;          /* file bytes fed so far */
    uint32_t       erased_to;    /* slot B data pages erased below this address */
    uint8_t        first8[8];
    uint8_t        odd;          /* a byte waiting for its pair */
    bool           has_odd;
    const char    *err;          /* first error, sticky */
} FwiWriter;

void        fwi_writer_begin(FwiWriter *w, const FwiFlashOps *ops);
/* Feed the next bytes of the file. 0, or <0 with w->err set (stop the transfer). */
int         fwi_writer_feed(FwiWriter *w, const uint8_t *data, uint32_t len);
/* After the last byte: check length and CRC in flash, then write the header.
 * 0 = slot B holds a pending image, reboot to apply it. */
int         fwi_writer_finish(FwiWriter *w);

/* ---- Bootloader: apply a pending image ---- */
typedef enum {
    FWI_NOTHING = 0,     /* no pending image: start slot A */
    FWI_COPIED,          /* slot B copied into slot A and checked */
    FWI_BAD_DOWNLOAD,    /* pending header but slot B fails its check: left alone */
    FWI_COPY_FAILED,     /* slot A does not verify after FWI_COPY_TRIES copies */
} FwiApply;
#define FWI_COPY_TRIES 3u

/* The bootloader has no network: it leaves what it did in RTC backup
 * register 0 (kept across resets, not across power loss) as
 * FWI_BKP_MAGIC | FwiApply, and the application logs it and clears it. */
#define FWI_BKP_MAGIC  0xB0070000u

FwiApply    fwi_apply(const FwiFlashOps *ops);
/* True if slot A holds something that can be started (its vectors check). */
bool        fwi_app_present(const FwiFlashOps *ops);
/* Version of the running image if it came from an update (applied header
 * whose CRC matches slot A), else NULL (e.g. flashed with ST-LINK). */
const char *fwi_running_version(const FwiFlashOps *ops);
