/*
 * tftp_client.c — RFC 1350 TFTP read client using LwIP raw UDP API.
 *
 * Threading model:
 *   tftp_client_fetch() is called from a FreeRTOS task.
 *   It schedules work into the LwIP tcpip thread via tcpip_callback,
 *   then blocks on a semaphore until the transfer completes or times out.
 */
#include "tftp_client.h"
#include "lwip/udp.h"
#include "lwip/tcpip.h"
#include "lwip/pbuf.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include <string.h>
#include <stdio.h>

#define TFTP_SERVER_PORT  69u
#define TFTP_BLOCK_SIZE   512u
#define TFTP_OP_RRQ       1u
#define TFTP_OP_DATA      3u
#define TFTP_OP_ACK       4u
#define TFTP_OP_ERROR     5u

typedef struct {
    struct udp_pcb    *pcb;
    ip_addr_t          server_ip;
    char               filename[64];
    uint8_t           *buf;         /* tftp_client_fetch: into this buffer */
    uint16_t           buf_size;
    tftp_sink_fn       sink;        /* tftp_client_stream: to this sink */
    void              *sink_ctx;
    uint32_t           received;    /* file bytes so far */
    uint16_t           expected_block;
    SemaphoreHandle_t  done_sem;
    volatile uint8_t   abandoned;   /* set on timeout so tcpip thread frees state */
    int32_t            result;
} TftpState;

/* Called from tcpip thread only. Closes PCB and signals/frees state. */
static void tftp_finish(TftpState *s, int32_t result) {
    s->result = result;
    if (s->pcb) { udp_remove(s->pcb); s->pcb = NULL; }
    if (s->abandoned) {
        /* Caller already returned from tftp_client_fetch — we own the state */
        vSemaphoreDelete(s->done_sem);
        vPortFree(s);
    } else {
        xSemaphoreGive(s->done_sem);
    }
}

/* Scheduled from tcpip thread on timeout to clean up the PCB. */
static void tftp_cleanup_cb(void *arg) {
    TftpState *s = (TftpState *)arg;
    if (s->pcb) { udp_remove(s->pcb); s->pcb = NULL; }
    /* State already owned by tcpip thread — free it. */
    vSemaphoreDelete(s->done_sem);
    vPortFree(s);
}

static void send_ack(TftpState *s, uint16_t block) {
    struct pbuf *ack = pbuf_alloc(PBUF_TRANSPORT, 4, PBUF_RAM);
    if (!ack) return;
    uint8_t *d = (uint8_t *)ack->payload;
    d[0] = 0; d[1] = TFTP_OP_ACK;
    d[2] = (uint8_t)(block >> 8);
    d[3] = (uint8_t)(block & 0xFF);
    udp_send(s->pcb, ack);   /* uses connected TID address */
    pbuf_free(ack);
}

/* Tell the server to stop (error code 0, "not defined"). */
static void send_error(TftpState *s, const char *msg) {
    uint16_t n = (uint16_t)strlen(msg);
    struct pbuf *e = pbuf_alloc(PBUF_TRANSPORT, (u16_t)(5u + n), PBUF_RAM);
    if (!e) return;
    uint8_t *d = (uint8_t *)e->payload;
    d[0] = 0; d[1] = TFTP_OP_ERROR; d[2] = 0; d[3] = 0;
    memcpy(d + 4, msg, n + 1u);
    udp_send(s->pcb, e);
    pbuf_free(e);
}

/* LwIP UDP receive callback — runs in tcpip thread. */
static void tftp_recv_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                         const ip_addr_t *addr, u16_t port) {
    TftpState *s = (TftpState *)arg;
    (void)pcb;

    if (!p) { tftp_finish(s, -1); return; }
    /* The caller timed out and returned; tftp_cleanup_cb (queued) frees s.
     * Finishing here would free it twice, and a sink would get data for a
     * transfer its caller has given up on. */
    if (s->abandoned) { pbuf_free(p); return; }
    if (p->tot_len < 4) { pbuf_free(p); tftp_finish(s, -1); return; }

    uint8_t header[4];
    pbuf_copy_partial(p, header, 4, 0);
    uint16_t opcode    = (uint16_t)((header[0] << 8) | header[1]);
    uint16_t block_num = (uint16_t)((header[2] << 8) | header[3]);

    if (opcode == TFTP_OP_ERROR) {
        printf("[TFTP] Server error %u%s\n", (unsigned)block_num,
               block_num == 1u ? " (file not found)" : "");
        pbuf_free(p);
        tftp_finish(s, block_num == 1u ? TFTP_ERR_NOT_FOUND : -1);
        return;
    }
    if (opcode != TFTP_OP_DATA) { pbuf_free(p); return; }
    if (block_num != s->expected_block) {
        /* The server sent this block again: our ACK was lost. Repeat it, or
         * the transfer would stall until the server gives up. */
        if ((uint16_t)(block_num + 1u) == s->expected_block) send_ack(s, block_num);
        pbuf_free(p);
        return;
    }

    /* On first block: connect PCB to server TID so LwIP filters future packets */
    if (block_num == 1u) {
        udp_connect(s->pcb, addr, port);
    }

    uint16_t data_len = (uint16_t)(p->tot_len - 4u);
    if (s->sink) {
        if (data_len && s->sink(s->sink_ctx, s->received, p, 4u, data_len) < 0) {
            pbuf_free(p);
            send_error(s, "rejected");
            tftp_finish(s, TFTP_ERR_SINK);
            return;
        }
    } else {
        if (s->received + data_len > s->buf_size) {
            /* never hand back a file cut short: a truncated config would run */
            printf("[TFTP] %s is larger than %u bytes\n", s->filename, (unsigned)s->buf_size);
            pbuf_free(p);
            tftp_finish(s, TFTP_ERR_TOO_LARGE);
            return;
        }
        pbuf_copy_partial(p, s->buf + s->received, data_len, 4);
    }
    s->received += data_len;
    pbuf_free(p);

    send_ack(s, block_num);
    s->expected_block++;

    if (data_len < TFTP_BLOCK_SIZE) {
        tftp_finish(s, (int32_t)s->received);
    }
}

/* Scheduled into tcpip thread to send the initial RRQ. */
static void tftp_start_rrq(void *arg) {
    TftpState *s = (TftpState *)arg;

    s->pcb = udp_new();
    if (!s->pcb) { tftp_finish(s, -1); return; }

    udp_bind(s->pcb, IP4_ADDR_ANY, 0);   /* bind to ephemeral local port */
    udp_recv(s->pcb, tftp_recv_cb, s);

    /* RRQ packet: [0][1][filename\0][octet\0] */
    uint16_t    fname_len = (uint16_t)strlen(s->filename);
    uint16_t    pkt_len   = (uint16_t)(2u + fname_len + 1u + 5u + 1u);
    struct pbuf *p        = pbuf_alloc(PBUF_TRANSPORT, pkt_len, PBUF_RAM);
    if (!p) {
        udp_remove(s->pcb); s->pcb = NULL;
        tftp_finish(s, -1);
        return;
    }
    uint8_t *d = (uint8_t *)p->payload;
    d[0] = 0; d[1] = TFTP_OP_RRQ;
    memcpy(&d[2], s->filename, fname_len);
    d[2 + fname_len] = 0;
    memcpy(&d[2 + fname_len + 1], "octet", 5);
    d[2 + fname_len + 6] = 0;

    udp_sendto(s->pcb, p, &s->server_ip, TFTP_SERVER_PORT);
    pbuf_free(p);
    printf("[TFTP] RRQ sent for %s\n", s->filename);
}

static int32_t tftp_run(const ip_addr_t *server, const char *filename, uint8_t *buf,
                        uint16_t max_len, tftp_sink_fn sink, void *ctx, uint32_t timeout_ms) {
    TftpState *s = (TftpState *)pvPortMalloc(sizeof(TftpState));
    if (!s) return -1;
    memset(s, 0, sizeof(*s));

    s->server_ip      = *server;
    s->buf            = buf;
    s->buf_size       = max_len;
    s->sink           = sink;
    s->sink_ctx       = ctx;
    s->expected_block = 1u;
    s->result         = -1;
    strncpy(s->filename, filename, sizeof(s->filename) - 1u);

    s->done_sem = xSemaphoreCreateBinary();
    if (!s->done_sem) { vPortFree(s); return -1; }

    tcpip_callback(tftp_start_rrq, s);

    if (xSemaphoreTake(s->done_sem, pdMS_TO_TICKS(timeout_ms)) == pdFALSE) {
        /* Timeout: hand ownership of state to the tcpip thread for cleanup.
         * Do NOT touch s after setting abandoned. */
        s->abandoned = 1u;
        tcpip_callback(tftp_cleanup_cb, s);
        printf("[TFTP] Timeout fetching %s\n", filename);
        return TFTP_ERR_TIMEOUT;
    }

    int32_t result = s->result;
    vSemaphoreDelete(s->done_sem);
    vPortFree(s);
    printf("[TFTP] Fetched %ld bytes\n", (long)result);
    return result;
}

int tftp_client_fetch(const ip_addr_t *server, const char *filename,
                      uint8_t *buf, uint16_t max_len, uint32_t timeout_ms) {
    return (int)tftp_run(server, filename, buf, max_len, NULL, NULL, timeout_ms);
}

int32_t tftp_client_stream(const ip_addr_t *server, const char *filename,
                           tftp_sink_fn sink, void *ctx, uint32_t timeout_ms) {
    return tftp_run(server, filename, NULL, 0, sink, ctx, timeout_ms);
}
