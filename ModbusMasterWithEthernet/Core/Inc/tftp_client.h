/*
 * tftp_client.h — minimal TFTP read-only client (RFC 1350)
 */
#pragma once
#include "lwip/ip_addr.h"
#include <stdint.h>

/*
 * Fetch a file from a TFTP server into buf.
 * Must be called from a FreeRTOS task (blocks internally on a semaphore).
 * Returns number of bytes written, or < 0 on error (-2 = timeout).
 */
int tftp_client_fetch(const ip_addr_t *server, const char *filename,
                      uint8_t *buf, uint16_t max_len, uint32_t timeout_ms);
