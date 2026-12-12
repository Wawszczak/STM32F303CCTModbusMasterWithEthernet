/*
 * fw_update.h — <prefix>/cmd/update on the device: fetch a .fw file over
 *               TFTP into slot B (fw_image.h) with the HAL flash driver.
 */
#pragma once
#include "lwip/ip_addr.h"
#include <stddef.h>

/* Blocking (call from a task, not the tcpip thread): download `file` from
 * `server` into slot B and check it. Writes the JSON answer for
 * <prefix>/reply/update into reply. 0 = a checked image waits in slot B:
 * reboot to install it. */
int fwu_run(const ip_addr_t *server, const char *file, char *reply, size_t size);

/* Version of the running firmware: from its update header, or a note that
 * it was flashed some other way (ST-LINK). Valid for the whole run. */
const char *fwu_version(void);

/* Log what the bootloader did on this start (it has no network itself:
 * fw_image.h, FWI_BKP_MAGIC), then forget it. */
void fwu_log_bootloader(void);
