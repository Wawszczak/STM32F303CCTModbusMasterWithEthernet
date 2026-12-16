/*
 * fw_update.c — see fw_update.h. The checks and the slot B layout are in
 * fw_image.c (host-tested); this file is the flash driver and the glue.
 *
 * Flash writes run in the tcpip thread (TFTP callback). Each page erase
 * stalls the CPU for up to 40 ms and each halfword for ~50 us: the IWDG
 * (~410 ms) and the SP706 (1.6 s) are fed by defaultTask in between. Only
 * slot B (0x08020000-0x0803EFFF) can be written from here.
 */
#include "fw_update.h"
#include "fw_image.h"
#include "tftp_client.h"
#include "ModbusTask.h"
#include "stm32f3xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <string.h>

#define FWU_TIMEOUT_MS  90000u   /* the whole file; ~3 s on a quiet LAN */
#define FWU_PAUSE_WAIT_MS 2000u  /* longest Modbus transaction to wait out */

static bool in_slot_b(uint32_t addr, uint32_t len)
{
    return addr >= FWI_DL_ADDR && addr + len <= FWI_DL_ADDR + FWI_DL_SIZE;
}

static int erase_page(void *ctx, uint32_t addr)
{
    (void)ctx;
    if (!in_slot_b(addr, FWI_PAGE)) return -1;
    FLASH_EraseInitTypeDef e = { .TypeErase = FLASH_TYPEERASE_PAGES, .PageAddress = addr, .NbPages = 1 };
    uint32_t bad = 0;
    HAL_FLASH_Unlock();
    HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&e, &bad);
    HAL_FLASH_Lock();
    return st == HAL_OK ? 0 : -1;
}

static int program(void *ctx, uint32_t addr, const uint8_t *d, uint32_t n)
{
    (void)ctx;
    if (!in_slot_b(addr, n)) return -1;
    int r = 0;
    HAL_FLASH_Unlock();
    for (uint32_t i = 0; i < n && r == 0; i += 2) {
        uint16_t v = (uint16_t)(d[i] | d[i + 1] << 8);
        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_HALFWORD, addr + i, v) != HAL_OK ||
            *(volatile const uint16_t *)(addr + i) != v)
            r = -1;
    }
    HAL_FLASH_Lock();
    return r;
}

static const uint8_t *read(void *ctx, uint32_t addr, uint32_t len)
{
    (void)ctx; (void)len;
    return (const uint8_t *)addr;
}

static const FwiFlashOps s_ops = { erase_page, program, read, NULL, NULL };

/* TFTP sink, tcpip thread: pbuf -> writer, in small pieces (stack, not heap). */
static int sink(void *ctx, uint32_t offset, struct pbuf *p, uint16_t p_off, uint16_t len)
{
    (void)offset;
    FwiWriter *w = (FwiWriter *)ctx;
    uint8_t chunk[64];
    while (len) {
        uint16_t n = len < sizeof chunk ? len : (uint16_t)sizeof chunk;
        if (pbuf_copy_partial(p, chunk, n, p_off) != n) { w->err = "pbuf copy failed"; return -1; }
        if (fwi_writer_feed(w, chunk, n) < 0) return -1;
        p_off = (uint16_t)(p_off + n);
        len = (uint16_t)(len - n);
    }
    return 0;
}

int fwu_run(const ip_addr_t *server, const char *file, char *reply, size_t size)
{
    TickType_t t0 = xTaskGetTickCount();
    FwiWriter *w = (FwiWriter *)pvPortMalloc(sizeof *w);
    if (!w) {
        snprintf(reply, size, "{\"file\":\"%s\",\"result\":\"error\",\"error\":\"no memory\"}", file);
        return -1;
    }
    fwi_writer_begin(w, &s_ops);
    /* flash erases stall the CPU and the Modbus UART would overrun: keep
     * the bus quiet for the few seconds of the download */
    if (!ModbusTask_Pause(FWU_PAUSE_WAIT_MS))
        printf("[FW] Modbus did not pause in %u ms, fetching anyway\r\n", FWU_PAUSE_WAIT_MS);
    printf("[FW] Update: fetching %s\r\n", file);
    int32_t got = tftp_client_stream(server, file, sink, w, FWU_TIMEOUT_MS);
    const char *err = NULL;
    if (got == TFTP_ERR_TIMEOUT)      err = "TFTP timeout (server down?)";
    else if (got == TFTP_ERR_NOT_FOUND) err = "file not found on the TFTP server";
    else if (got < 0 && w->err)       err = w->err;
    else if (got < 0)                 err = "TFTP transfer failed";
    else if (fwi_writer_finish(w) < 0) err = w->err;
    uint32_t ms = (uint32_t)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
    int r;
    if (err) {
        printf("[FW] Update %s failed: %s\r\n", file, err);
        ModbusTask_Resume();               /* staying on this firmware */
        snprintf(reply, size, "{\"file\":\"%s\",\"result\":\"error\",\"error\":\"%s\",\"ms\":%lu}",
                 file, err, (unsigned long)ms);
        r = -1;
    } else {
        printf("[FW] Update %s: version %s, %lu bytes, checked, in %lu ms; rebooting to install\r\n",
               file, w->hdr.version, (unsigned long)w->hdr.length, (unsigned long)ms);
        snprintf(reply, size, "{\"file\":\"%s\",\"result\":\"ok\",\"version\":\"%s\",\"bytes\":%lu,\"ms\":%lu}",
                 file, w->hdr.version, (unsigned long)w->hdr.length, (unsigned long)ms);
        r = 0;
    }
    vPortFree(w);
    return r;
}

void fwu_log_bootloader(void)
{
    __HAL_RCC_PWR_CLK_ENABLE();
    uint32_t v = RTC->BKP0R;
    if ((v & 0xFFFF0000u) != FWI_BKP_MAGIC) return;
    HAL_PWR_EnableBkUpAccess();
    RTC->BKP0R = 0;
    HAL_PWR_DisableBkUpAccess();
    switch ((FwiApply)(v & 0xFFFFu)) {
    case FWI_COPIED:
        printf("[BOOT] Bootloader installed the update from slot B\r\n");
        break;
    case FWI_BAD_DOWNLOAD:
        printf("[BOOT] Bootloader: the update in slot B failed its check and was NOT installed"
               " -- still the old firmware\r\n");
        break;
    case FWI_COPY_FAILED:
        printf("[BOOT] Bootloader: slot A did not verify after copying (flash error?)\r\n");
        break;
    default:
        break;
    }
}

const char *fwu_version(void)
{
    /* a copy: a download erases the header this came from */
    static char v[FWI_VERSION_LEN];
    if (!v[0]) {
        const char *h = fwi_running_version(&s_ops);
        snprintf(v, sizeof v, "%s", h ? h : "not from an update (ST-LINK)");
    }
    return v;
}
