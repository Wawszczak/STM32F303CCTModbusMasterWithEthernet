/*
 * tftp_client.h — minimal TFTP read-only client (RFC 1350)
 */
#pragma once
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include <stdint.h>

#define TFTP_ERR_TIMEOUT    (-2)
#define TFTP_ERR_TOO_LARGE  (-3)   /* file does not fit in max_len bytes */

/*
 * Fetch a file from a TFTP server into buf.
 * Must be called from a FreeRTOS task (blocks internally on a semaphore).
 * Returns number of bytes written, or < 0 on error (TFTP_ERR_*, -1 other).
 */
int tftp_client_fetch(const ip_addr_t *server, const char *filename,
                      uint8_t *buf, uint16_t max_len, uint32_t timeout_ms);

#define TFTP_ERR_SINK       (-4)   /* the sink refused the data */
#define TFTP_ERR_NOT_FOUND  (-5)   /* server error 1: no such file */

/*
 * Stream a file to sink, block by block, in the tcpip thread: sink gets len
 * bytes of p starting at p_off, which are file bytes from offset on. It
 * returns 0 to go on, <0 to stop (the server gets an error packet). Called
 * from a task like tftp_client_fetch; timeout_ms covers the whole file.
 * Returns the file size or < 0 (TFTP_ERR_*, -1 other).
 */
typedef int (*tftp_sink_fn)(void *ctx, uint32_t offset, struct pbuf *p, uint16_t p_off, uint16_t len);
int32_t tftp_client_stream(const ip_addr_t *server, const char *filename,
                           tftp_sink_fn sink, void *ctx, uint32_t timeout_ms);
