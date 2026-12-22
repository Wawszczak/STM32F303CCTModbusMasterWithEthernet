/*
 * netsim.c — discrete-time simulation of the device's receive path and DHCP
 * start-up against a simulated LAN, without hardware.
 *
 * Real code under test:
 *   - Core/Src/ksz8851.c      (driver, against the KSZ8851 model in ksz_mock.c)
 *   - lwIP 2.1.2 from Middlewares/ incl. the project's dhcp.c changes
 *   - Core/Src/dhcp_options.c (option 66/67 hook)
 *   - the firmware's lwipopts.h (PBUF_POOL_SIZE 4, TCPIP_MBOX_SIZE 8, ...)
 * Emulated (kept as close as possible to the firmware, see comments):
 *   - rx_task + low_level_output from Core/Src/ethernetif_ksz8851.c
 *   - the tcpip thread (mbox of TCPIP_MBOX_SIZE, per-packet CPU cost)
 *   - FreeRTOS scheduling: one CPU; rx_task and tcpip have the same priority
 *     (24), so tcpip runs while rx_task waits for SPI DMA and gets every other
 *     1 ms slice while rx_task busy-waits (printf on the 115200 bd UART).
 * Simulated network: DHCP server with configurable response delays and lost
 * packets, an IP-conflicting host, and layer-2 noise (ARP, gratuitous ARP,
 * STP, LLDP, IPv6/IPv4 multicast, NetBIOS, VLAN, unknown EtherTypes, foreign
 * unicast, CRC/runt errors) plus broadcast storms.
 *
 * Timing model (assumptions, all in one place):
 *   SPI 4.5 MHz (PCLK1 36 MHz / 8, main.c), 2 us per CS window, KSZ8851 RXQ
 *   12 KB, IRQ latency 10 us, rx_task poll timeout 10 ms, tcpip cost 30 us +
 *   20 ns/byte per packet, RX log printf 25 chars @115200 = 2.17 ms, printed
 *   for the first 5 frames and every 100th (as rx_task does).
 * Starvation: NetTask (prio 3) and ModbusTask (prio 2) run only when every
 * priority-24 task blocks; R.max_rx_busy_ms is the longest stretch in which
 * rx_task never blocked, i.e. how long those tasks were frozen.
 */
#include "test.h"
#include "ksz_mock.h"
#include "ksz8851.h"
#include "dhcp_options.h"

#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/timeouts.h"
#include "lwip/pbuf.h"
#include "lwip/ip4_addr.h"
#include "lwip/prot/dhcp.h"
#include "netif/ethernet.h"

#include <stdlib.h>
#include <math.h>

#define US 1000ull
#define MS 1000000ull
#define S  1000000000ull

/* ------------------------------------------------------------------ scenario */
typedef struct {
    const char *name;
    unsigned seed;
    double   duration_s;
    double   offer_ms_min, offer_ms_max;   /* DHCP server think time */
    double   ack_ms_min, ack_ms_max;
    int      drop_discovers;               /* first N DISCOVERs lost */
    int      drop_offers;                  /* first N OFFERs lost on the wire */
    int      ip_conflict;                  /* a host answers the ARP probe for the 1st offer */
    double   noise_fps;                    /* mixed L2 noise, Poisson */
    double   storm_fps, storm_from_s, storm_to_s;   /* broadcast ARP storm */
    double   rx_log_us;                    /* cost of one RX printf line */
    int      rx_log_every;                 /* firmware: 100 (plus first 5); 1 = every frame */
    int      irq;                          /* 0: emulate never-unmasked IER (poll only) */
    uint32_t spi_hz;                       /* fastest clock the board handles; 0 = 4.5 MHz
                                            * (unproven board: the boot self-test stays at /8) */
} Scenario;

static const Scenario *sc;

/* ------------------------------------------------------------------ results */
typedef struct {
    double t_discover1, t_bound;
    int discovers, requests, declines, offers_sent, acks_sent;
    int arp_req_for_us, arp_replies;
    double arp_lat_max_ms, arp_lat_sum_ms;
    int frames_offered, frames_filtered;
    int pool_drop, mbox_drop, delivered;
    int dhcp_frames_lost;                  /* DHCP replies dropped anywhere in the device */
    int max_mbox;
    double max_rx_busy_ms;                 /* longest rx_task run without blocking */
    double storm_rx_fps;                   /* frames delivered/s during the storm window */
} Result;
static Result R;

/* ------------------------------------------------------------------ addresses */
static const uint8_t DEV_MAC[6] = {0x02, 0x19, 0x00, 0x2A, 0x00, 0x01};
static const uint8_t SRV_MAC[6] = {0x74, 0x83, 0xC2, 0x00, 0x00, 0x01};
static const uint8_t ROGUE_MAC[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
#define SRV_IP   0xC0A84D01u   /* 192.168.77.1 */
#define POOL_IP  0xC0A84D32u   /* 192.168.77.50 */

static double now_s(void) { return (double)mock_now_ns / 1e9; }
static double urand(void) { return (double)rand() / ((double)RAND_MAX + 1.0); }
static double uniform(double a, double b) { return a + (b - a) * urand(); }
static uint64_t exp_gap_ns(double rate) { return (uint64_t)(-log(1.0 - urand()) / rate * 1e9); }

u32_t sys_now(void) { return (u32_t)(mock_now_ns / MS); }

/* ------------------------------------------------------------------ wire queue */
enum { K_DHCP = 1, K_NOISE, K_STORM, K_ARPREPLY, K_ARP_FOR_US };
typedef struct { uint64_t t; uint16_t len, status; uint8_t kind; uint8_t *data; } Wire;
static Wire *heap; static int heap_n, heap_cap;

static void heap_push(Wire w)
{
    if (heap_n == heap_cap) { heap_cap = heap_cap ? heap_cap * 2 : 1024; heap = realloc(heap, sizeof(Wire) * (size_t)heap_cap); }
    int i = heap_n++;
    while (i > 0 && heap[(i - 1) / 2].t > w.t) { heap[i] = heap[(i - 1) / 2]; i = (i - 1) / 2; }
    heap[i] = w;
}
static Wire heap_pop(void)
{
    Wire top = heap[0], last = heap[--heap_n];
    int i = 0;
    for (;;) {
        int c = 2 * i + 1;
        if (c >= heap_n) break;
        if (c + 1 < heap_n && heap[c + 1].t < heap[c].t) c++;
        if (last.t <= heap[c].t) break;
        heap[i] = heap[c]; i = c;
    }
    if (heap_n) heap[i] = last;
    return top;
}
static void send_at(uint64_t t, const uint8_t *f, uint16_t len, uint8_t kind, uint16_t status)
{
    Wire w = { t, len, status, kind, malloc(len) };
    memcpy(w.data, f, len);
    heap_push(w);
}

/* ------------------------------------------------------------------ frame builders */
static uint16_t ip_csum(const uint8_t *h, int n)
{
    uint32_t s = 0;
    for (int i = 0; i < n; i += 2) s += (uint32_t)(h[i] << 8 | h[i + 1]);
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)(v >> 16)); put16(p + 2, (uint16_t)v); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int eth(uint8_t *f, const uint8_t *dst, const uint8_t *src, uint16_t type)
{
    memcpy(f, dst, 6); memcpy(f + 6, src, 6); put16(f + 12, type);
    return 14;
}
static int arp(uint8_t *f, const uint8_t *edst, const uint8_t *src_mac, uint16_t op,
               uint32_t sip, const uint8_t *tmac, uint32_t tip)
{
    int n = eth(f, edst, src_mac, 0x0806);
    put16(f + n, 1); put16(f + n + 2, 0x0800); f[n + 4] = 6; f[n + 5] = 4; put16(f + n + 6, op);
    memcpy(f + n + 8, src_mac, 6); put32(f + n + 14, sip);
    memcpy(f + n + 18, tmac, 6); put32(f + n + 24, tip);
    n += 28;
    memset(f + n, 0, 60 - n);
    return 60;
}
/* IPv4/UDP with checksum 0 (allowed for UDP/IPv4) */
static int udp(uint8_t *f, const uint8_t *edst, const uint8_t *esrc, uint32_t sip, uint32_t dip,
               uint16_t sport, uint16_t dport, const uint8_t *pl, int plen)
{
    int n = eth(f, edst, esrc, 0x0800);
    uint8_t *ip = f + n;
    memset(ip, 0, 20);
    ip[0] = 0x45; put16(ip + 2, (uint16_t)(20 + 8 + plen)); ip[8] = 64; ip[9] = 17;
    put32(ip + 12, sip); put32(ip + 16, dip);
    put16(ip + 10, ip_csum(ip, 20));
    uint8_t *u = ip + 20;
    put16(u, sport); put16(u + 2, dport); put16(u + 4, (uint16_t)(8 + plen)); put16(u + 6, 0);
    memcpy(u + 8, pl, (size_t)plen);
    n += 28 + plen;
    if (n < 60) { memset(f + n, 0, (size_t)(60 - n)); n = 60; }
    return n;
}

/* ------------------------------------------------------------------ DHCP server */
static uint32_t offer_ip = POOL_IP;
static int discovers_seen, offers_emitted;
static uint32_t probe_conflict_ip;          /* rogue host owns this IP */

static int dhcp_reply(uint8_t *f, const uint8_t *req, uint8_t type, uint32_t yiaddr)
{
    uint8_t b[400];
    memset(b, 0, sizeof b);
    b[0] = 2; b[1] = 1; b[2] = 6;
    memcpy(b + 4, req + 4, 4);              /* xid */
    put32(b + 16, yiaddr);
    put32(b + 20, SRV_IP);                  /* siaddr */
    memcpy(b + 28, req + 28, 16);           /* chaddr */
    put32(b + 236, 0x63825363);
    uint8_t *o = b + 240;
    *o++ = 53; *o++ = 1; *o++ = type;
    *o++ = 54; *o++ = 4; put32(o, SRV_IP); o += 4;
    *o++ = 51; *o++ = 4; put32(o, 86400); o += 4;
    *o++ = 1;  *o++ = 4; put32(o, 0xFFFFFF00u); o += 4;
    *o++ = 3;  *o++ = 4; put32(o, SRV_IP); o += 4;
    const char *tftp = "192.168.77.1", *boot = "0219002A0001.cfg";
    *o++ = 66; *o++ = (uint8_t)strlen(tftp); memcpy(o, tftp, strlen(tftp)); o += strlen(tftp);
    *o++ = 67; *o++ = (uint8_t)strlen(boot); memcpy(o, boot, strlen(boot)); o += strlen(boot);
    *o++ = 255;
    int plen = (int)(o - b);
    if (plen < 300) plen = 300;
    /* lwIP clears the BOOTP broadcast flag -> server unicasts to chaddr/yiaddr (dnsmasq behaviour) */
    return udp(f, DEV_MAC, SRV_MAC, SRV_IP, yiaddr, 67, 68, b, plen);
}

static const uint8_t *dhcp_opt(const uint8_t *opts, int len, uint8_t code, int *olen)
{
    for (int i = 0; i < len;) {
        uint8_t c = opts[i];
        if (c == 255) break;
        if (c == 0) { i++; continue; }
        if (i + 1 >= len) break;
        if (c == code) { *olen = opts[i + 1]; return opts + i + 2; }
        i += 2 + opts[i + 1];
    }
    return NULL;
}

static double arp_req_t[256];
static uint64_t sim_end;
static uint32_t rx_count;
static int storm_delivered;               /* outstanding who-has-us, by sender last octet */

static void on_device_tx(const MockTxFrame *t)
{
    const uint8_t *f = t->data;
    uint16_t type = (uint16_t)(f[12] << 8 | f[13]);
    if (type == 0x0806 && t->len >= 42) {
        const uint8_t *a = f + 14;
        uint16_t op = (uint16_t)(a[6] << 8 | a[7]);
        uint32_t sip = get32(a + 14), tip = get32(a + 24);
        if (op == 1 && sc->ip_conflict && tip == probe_conflict_ip && sip == 0) {
            uint8_t r[64];
            int n = arp(r, DEV_MAC, ROGUE_MAC, 2, tip, DEV_MAC, 0);
            send_at(mock_now_ns + 300 * US, r, (uint16_t)n, K_ARPREPLY, MOCK_RX_GOOD);
        } else if (op == 1 && tip == SRV_IP) {
            uint8_t r[64];
            int n = arp(r, DEV_MAC, SRV_MAC, 2, SRV_IP, DEV_MAC, sip);
            send_at(mock_now_ns + 200 * US, r, (uint16_t)n, K_ARPREPLY, MOCK_RX_GOOD);
        } else if (op == 2) {
            uint8_t k = (uint8_t)tip;
            if (arp_req_t[k] > 0) {
                double lat = (now_s() - arp_req_t[k]) * 1e3;
                R.arp_replies++;
                R.arp_lat_sum_ms += lat;
                if (lat > R.arp_lat_max_ms) R.arp_lat_max_ms = lat;
                arp_req_t[k] = 0;
            }
        }
        return;
    }
    if (type != 0x0800 || t->len < 14 + 20 + 8 + 240) return;
    const uint8_t *ip = f + 14;
    if (ip[9] != 17) return;
    const uint8_t *u = ip + (ip[0] & 0x0F) * 4;
    if ((u[2] << 8 | u[3]) != 67) return;
    const uint8_t *b = u + 8;
    int olen = 0;
    const uint8_t *mt = dhcp_opt(b + 240, t->len - (int)(b + 240 - f), 53, &olen);
    if (!mt) return;
    uint8_t r[600];
    if (*mt == DHCP_DISCOVER) {
        R.discovers++;
        if (R.discovers == 1) R.t_discover1 = now_s();
        if (++discovers_seen <= sc->drop_discovers) return;
        if (sc->ip_conflict && offers_emitted == 0) probe_conflict_ip = offer_ip;
        int n = dhcp_reply(r, b, DHCP_OFFER, offer_ip);
        offers_emitted++;
        if (offers_emitted <= sc->drop_offers) return;
        R.offers_sent++;
        send_at(mock_now_ns + (uint64_t)(uniform(sc->offer_ms_min, sc->offer_ms_max) * MS), r, (uint16_t)n, K_DHCP, MOCK_RX_GOOD);
    } else if (*mt == DHCP_REQUEST) {
        R.requests++;
        int n = dhcp_reply(r, b, DHCP_ACK, offer_ip);
        R.acks_sent++;
        send_at(mock_now_ns + (uint64_t)(uniform(sc->ack_ms_min, sc->ack_ms_max) * MS), r, (uint16_t)n, K_DHCP, MOCK_RX_GOOD);
    } else if (*mt == DHCP_DECLINE) {
        R.declines++;
        offer_ip++;                          /* server marks the address bad */
    }
}

/* ------------------------------------------------------------------ L2 noise */
static uint64_t noise_next, storm_next;

static void gen_noise(int storm)
{
    uint8_t f[1600];
    int n = 60;
    uint16_t status = MOCK_RX_GOOD;
    uint8_t kind = storm ? K_STORM : K_NOISE;
    uint8_t host[6] = {0x00, 0x1B, 0x21, 0x00, (uint8_t)rand(), (uint8_t)rand()};
    uint32_t hip = 0xC0A84D00u | (uint32_t)(100 + rand() % 100);
    if (storm) {
        n = arp(f, BCAST, host, 1, hip, (const uint8_t *)"\0\0\0\0\0\0", 0xC0A84D00u | (uint32_t)(rand() % 254 + 1));
        send_at(mock_now_ns, f, (uint16_t)n, kind, status);
        return;
    }
    int bound = dhcp_supplied_address(netif_default);
    double r = urand() * 100;
    if (r < 35) {                                            /* who-has other host */
        n = arp(f, BCAST, host, 1, hip, (const uint8_t *)"\0\0\0\0\0\0", 0xC0A84D00u | (uint32_t)(rand() % 254 + 1));
    } else if (r < 40) {                                     /* gratuitous ARP */
        n = arp(f, BCAST, host, 1, hip, (const uint8_t *)"\0\0\0\0\0\0", hip);
    } else if (r < 45 && bound) {                            /* who-has US */
        uint32_t our = ip4_addr_get_u32(netif_ip4_addr(netif_default));
        n = arp(f, BCAST, host, 1, hip, (const uint8_t *)"\0\0\0\0\0\0", lwip_ntohl(our));
        if (arp_req_t[(uint8_t)hip] == 0) arp_req_t[(uint8_t)hip] = now_s();
        R.arp_req_for_us++;
        kind = K_ARP_FOR_US;
    } else if (r < 55) {                                     /* STP BPDU, 802.3 + LLC */
        static const uint8_t stp[6] = {0x01, 0x80, 0xC2, 0x00, 0x00, 0x00};
        eth(f, stp, host, 39); f[14] = 0x42; f[15] = 0x42; f[16] = 0x03; memset(f + 17, 0, 43);
    } else if (r < 60) {                                     /* LLDP */
        static const uint8_t lldp[6] = {0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E};
        n = eth(f, lldp, host, 0x88CC); memset(f + n, 0x02, 110); n += 110;
    } else if (r < 70) {                                     /* IPv6 RA to all-nodes */
        static const uint8_t v6[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0x01};
        n = eth(f, v6, host, 0x86DD); memset(f + n, 0x60, 96); n += 96;
    } else if (r < 80) {                                     /* SSDP NOTIFY (IPv4 multicast) */
        static const uint8_t mc[6] = {0x01, 0x00, 0x5E, 0x7F, 0xFF, 0xFA};
        uint8_t pl[280]; memset(pl, 'N', sizeof pl);
        n = udp(f, mc, host, hip, 0xEFFFFFFAu, 1900, 1900, pl, sizeof pl);
    } else if (r < 85) {                                     /* NetBIOS name service broadcast */
        uint8_t pl[50]; memset(pl, 0x20, sizeof pl);
        n = udp(f, BCAST, host, hip, 0xC0A84DFFu, 137, 137, pl, sizeof pl);
    } else if (r < 90) {                                     /* VLAN-tagged ARP */
        n = eth(f, BCAST, host, 0x8100); put16(f + 14, 20); put16(f + 16, 0x0806);
        memset(f + 18, 0, 46); n = 64;
    } else if (r < 94) {                                     /* unknown EtherType, random size */
        n = eth(f, BCAST, host, 0x88B5);
        int pl = 46 + rand() % 1454; memset(f + n, 0xA5, (size_t)pl); n += pl;
    } else if (r < 98) {                                     /* unicast for someone else */
        static const uint8_t other[6] = {0x00, 0x1B, 0x21, 0x99, 0x99, 0x99};
        n = eth(f, other, host, 0x0800); memset(f + n, 0x45, 200); n += 200;
    } else {                                                 /* CRC error / runt */
        n = eth(f, BCAST, host, 0x0806); memset(f + 14, 0, 46);
        status = MOCK_RX_GOOD | (rand() & 1 ? 0x0001 : 0x0002);
    }
    send_at(mock_now_ns, f, (uint16_t)n, kind, status);
}

/* KSZ8851 address filter (RXCR1: own unicast + all broadcast + all multicast). */
static int chip_accepts(const uint8_t *f)
{
    return memcmp(f, DEV_MAC, 6) == 0 || (f[0] & 1);
}

static void deliver_due(void)
{
    uint64_t now = mock_now_ns;
    while (sc->noise_fps > 0 && noise_next <= now) { gen_noise(0); noise_next += exp_gap_ns(sc->noise_fps); }
    while (sc->storm_fps > 0 && storm_next <= now && now_s() < sc->storm_to_s) {
        if (now_s() >= sc->storm_from_s) gen_noise(1);
        storm_next += exp_gap_ns(sc->storm_fps);
    }
    while (heap_n && heap[0].t <= now) {
        Wire w = heap_pop();
        R.frames_offered++;
        if (!chip_accepts(w.data)) { R.frames_filtered++; free(w.data); continue; }
        if (!mock_inject_rx(w.data, w.len, w.status) && w.kind == K_DHCP) R.dhcp_frames_lost++;
        free(w.data);
    }
}

/* ------------------------------------------------------------------ device: tcpip thread */
#define MBOX_N TCPIP_MBOX_SIZE
static struct pbuf *mbox[MBOX_N];
static int mbox_h, mbox_n;
static struct netif nif;

static int is_dhcp_reply(const struct pbuf *p)
{
    uint8_t h[42];
    if (pbuf_copy_partial(p, h, sizeof h, 0) != sizeof h) return 0;
    return h[12] == 0x08 && h[13] == 0x00 && h[23] == 17 && h[36] == 0 && h[37] == 68;
}

/* Run queued packets through lwIP. overlap_ns of CPU time is "free" (tcpip ran
 * while rx_task was blocked on SPI DMA, already accounted on the clock). */
static uint64_t tcpip_run(uint64_t budget_ns, uint64_t overlap_ns)
{
    uint64_t used = 0;
    while (mbox_n && used < budget_ns) {
        struct pbuf *p = mbox[mbox_h];
        mbox_h = (mbox_h + 1) % MBOX_N; mbox_n--;
        uint64_t cost = 30 * US + (uint64_t)p->tot_len * 20u;
        uint64_t free_part = overlap_ns < cost ? overlap_ns : cost;
        overlap_ns -= free_part;
        mock_now_ns += cost - free_part;
        used += cost;
        uint64_t t0 = mock_now_ns;
        ethernet_input(p, &nif);              /* may transmit: clock advanced by the SPI model */
        used += mock_now_ns - t0;
    }
    sys_check_timeouts();
    if (R.t_bound < 0 && dhcp_supplied_address(&nif)) R.t_bound = now_s();   /* status_cb runs in tcpip */
    return used;
}

/* rx_task busy-waits (printf on UART); same-priority tcpip gets every other slice */
static void cpu_busy(uint64_t ns)
{
    uint64_t start = mock_now_ns;
    while (mbox_n && mock_now_ns - start < ns) tcpip_run(1 * MS, 0);   /* tcpip's slices */
    mock_now_ns += ns;                                                  /* rx_task's own time */
}

/* ------------------------------------------------------------------ device: ethernetif glue */
static err_t ll_output(struct netif *n, struct pbuf *p)
{
    (void)n;
    struct pbuf *q = pbuf_coalesce(p, PBUF_RAW);       /* as low_level_output() */
    if (!q) return ERR_MEM;
    bool ok = ksz_tx_frame((const uint8_t *)q->payload, (uint16_t)q->len);
    if (q != p) pbuf_free(q);
    return ok ? ERR_OK : ERR_IF;
}

static err_t nif_init(struct netif *n)
{
    n->hwaddr_len = ETH_HWADDR_LEN;
    memcpy(n->hwaddr, DEV_MAC, 6);
    n->mtu = 1500;
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;
    n->linkoutput = ll_output;
    n->output = etharp_output;
    return ERR_OK;
}

/* One wake-up of rx_task (Core/Src/ethernetif_ksz8851.c). */
static void rx_task_iteration(void)
{
    static uint8_t buf[1600];
    uint64_t t_start = mock_now_ns;
    ksz_irq_mask();
    ksz_process_isr();
    while (mock_now_ns < sim_end) {         /* firmware: for (;;) -- bounded only to end the sim */
        uint64_t dma0 = mock_stats.dma_ns;
        int len = ksz_rx_frame(buf, sizeof buf);
        if (len <= 0) break;
        /* tcpip ran on the CPU while this frame's DMA was in flight */
        if (mbox_n) tcpip_run(mock_stats.dma_ns - dma0 + 1 * MS, mock_stats.dma_ns - dma0);
        if (rx_count < 5 || rx_count % (uint32_t)sc->rx_log_every == 0)
            cpu_busy((uint64_t)(sc->rx_log_us * US));          /* printf("[ETH] ... RX#%lu %d B") */
        rx_count++;
        if (now_s() >= sc->storm_from_s && now_s() < sc->storm_to_s) storm_delivered++;
        struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
        if (p == NULL) {
            R.pool_drop++;
            if (len > 300 && buf[23] == 17 && buf[37] == 68) R.dhcp_frames_lost++;
            continue;
        }
        pbuf_take(p, buf, (u16_t)len);
        if (mbox_n == MBOX_N) {                                 /* tcpip_input -> ERR_MEM */
            R.mbox_drop++;
            if (is_dhcp_reply(p)) R.dhcp_frames_lost++;
            pbuf_free(p);
            continue;
        }
        mbox[(mbox_h + mbox_n) % MBOX_N] = p;
        mbox_n++;
        if (mbox_n > R.max_mbox) R.max_mbox = mbox_n;
        R.delivered++;
    }
    if (sc->irq) ksz_irq_unmask();
    double busy = (double)(mock_now_ns - t_start) / 1e6;
    if (busy > R.max_rx_busy_ms) R.max_rx_busy_ms = busy;
}

/* ------------------------------------------------------------------ main loop */
static void simulate(const Scenario *s)
{
    sc = s;
    memset(&R, 0, sizeof R);
    srand(s->seed);
    R.t_bound = -1;

    mock_reset();
    mock_spi_max_ok_hz = s->spi_hz ? s->spi_hz : 4500000u;
    CHECK(ksz_hw_preinit(DEV_MAC));             /* includes the 3 s auto-neg wait */
    CHECK(ksz_init(NULL, DEV_MAC));
    mock_now_ns = 0;                            /* t = 0: DHCP start */
    mock_time_hook = deliver_due;
    mock_tx_hook = on_device_tx;
    noise_next = exp_gap_ns(s->noise_fps > 0 ? s->noise_fps : 1);
    storm_next = 0;

    lwip_init();
    ip4_addr_t z = {0};
    netif_add(&nif, &z, &z, &z, NULL, nif_init, ethernet_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
    netif_set_link_up(&nif);
    CHECK_EQ(dhcp_start(&nif), ERR_OK);

    uint64_t end = (uint64_t)(s->duration_s * 1e9);
    sim_end = end;
    rx_count = 0;
    storm_delivered = 0;
    uint64_t last_wake = 0;
    int irq_level = 0;
    while (mock_now_ns < end) {
        deliver_due();
        int level = mock_irq_pending();
        int edge = s->irq && level && !irq_level;
        irq_level = level;
        if (edge || mock_now_ns >= last_wake + 10 * MS) {
            if (edge) { mock_now_ns += 10 * US; ksz_exti_isr(); }
            rx_task_iteration();
            last_wake = mock_now_ns;
            irq_level = mock_irq_pending();
            if (s->irq && irq_level) irq_level = 0;              /* unmask re-asserts INTRN -> new edge */
        }
        tcpip_run(~0ull, 0);

        /* advance to the next thing that can happen */
        uint64_t next = last_wake + 10 * MS;
        if (heap_n && heap[0].t < next) next = heap[0].t;
        if (s->noise_fps > 0 && noise_next < next) next = noise_next;
        if (s->storm_fps > 0 && storm_next < next && now_s() < s->storm_to_s) next = storm_next;
        uint32_t sleep_ms = sys_timeouts_sleeptime();
        if (sleep_ms != SYS_TIMEOUTS_SLEEPTIME_INFINITE && mock_now_ns + (uint64_t)sleep_ms * MS < next)
            next = mock_now_ns + (uint64_t)sleep_ms * MS;
        if (next > mock_now_ns) mock_now_ns = next;
        else mock_now_ns += 1 * US;
    }
    mock_time_hook = NULL;
    mock_tx_hook = NULL;

    printf("    t_bound=%.3fs DISCOVER=%d REQUEST=%d DECLINE=%d | opt66=%s opt67=%s\n",
           R.t_bound, R.discovers, R.requests, R.declines,
           dhcp_get_tftp_server() ? dhcp_get_tftp_server() : "-",
           dhcp_get_bootfile() ? dhcp_get_bootfile() : "-");
    printf("    wire=%d filtered=%d rxq_ok=%d rxq_overflow=%d rxq_peak=%uB | to_lwip=%d pool_drop=%d mbox_drop=%d mbox_peak=%d dhcp_lost=%d\n",
           R.frames_offered, R.frames_filtered, mock_stats.rx_accepted, mock_stats.rx_overflow,
           (unsigned)mock_stats.rxq_peak_bytes, R.delivered, R.pool_drop, R.mbox_drop, R.max_mbox, R.dhcp_frames_lost);
    if (R.arp_req_for_us)
        printf("    ARP who-has-us: %d asked, %d answered, latency avg %.2f ms max %.2f ms\n",
               R.arp_req_for_us, R.arp_replies,
               R.arp_replies ? R.arp_lat_sum_ms / R.arp_replies : 0.0, R.arp_lat_max_ms);
    printf("    rx_task longest run without blocking: %.1f ms (NetTask/ModbusTask frozen meanwhile)\n",
           R.max_rx_busy_ms);
    if (s->storm_fps > 0) {
        R.storm_rx_fps = storm_delivered / (s->storm_to_s - s->storm_from_s);
        printf("    storm %.0f fps offered -> %.0f fps read from KSZ8851 (RX capacity of this path)\n",
               s->storm_fps, R.storm_rx_fps);
    }
    CHECK_EQ(mock_stats.reg_access_during_dma, 0);
    CHECK_EQ(mock_stats.fifo_access_without_start, 0);
    CHECK_EQ(mock_stats.releases_on_empty_queue, 0);
}

/* ------------------------------------------------------------------ scenarios */
#define BASE .seed = 1, .duration_s = 20, .offer_ms_min = 2, .offer_ms_max = 10, \
             .ack_ms_min = 2, .ack_ms_max = 10, .rx_log_us = 2170, .rx_log_every = 100, .irq = 1

/* Fast server, quiet LAN: DISCOVER-OFFER-REQUEST-ACK + 500 ms ARP check. */
static void dhcp_fast_quiet_lan(void)
{
    Scenario s = { .name = __func__, BASE };
    simulate(&s);
    CHECK(R.t_bound > 0.5 && R.t_bound < 1.2);
    CHECK_EQ(R.discovers, 1);
    CHECK_EQ(R.requests, 1);
    CHECK_STR(dhcp_get_tftp_server(), "192.168.77.1");
    CHECK_STR(dhcp_get_bootfile(), "0219002A0001.cfg");
}

/* Server thinks 1.5 s (e.g. ping-before-offer) — still inside lwIP's 2 s DISCOVER timeout. */
static void dhcp_slow_server_1500ms(void)
{
    Scenario s = { .name = __func__, BASE, .offer_ms_min = 1500, .offer_ms_max = 1500,
                   .ack_ms_min = 300, .ack_ms_max = 300 };
    simulate(&s);
    CHECK(R.t_bound > 2.3 && R.t_bound < 3.0);
    CHECK_EQ(R.discovers, 1);
}

/* Server slower than the retransmit timer: a second DISCOVER goes out, binding still works. */
static void dhcp_server_slower_than_retransmit(void)
{
    Scenario s = { .name = __func__, BASE, .offer_ms_min = 2600, .offer_ms_max = 2600 };
    simulate(&s);
    CHECK(R.t_bound > 0 && R.t_bound < 4.5);
    CHECK(R.discovers >= 2);
}

/* First two DISCOVERs lost: lwIP backs off 2 s, 4 s -> bound after ~6.5 s. */
static void dhcp_two_discovers_lost(void)
{
    Scenario s = { .name = __func__, BASE, .drop_discovers = 2 };
    simulate(&s);
    CHECK(R.t_bound > 6.0 && R.t_bound < 8.0);
    CHECK_EQ(R.discovers, 3);
}

/* Lost OFFER on the wire, then normal. */
static void dhcp_offer_lost(void)
{
    Scenario s = { .name = __func__, BASE, .drop_offers = 1 };
    simulate(&s);
    CHECK(R.t_bound > 2.0 && R.t_bound < 3.5);
}

/* Another host already uses the first offered address: ARP probe answered -> DECLINE -> new lease. */
static void dhcp_ip_conflict_declined(void)
{
    Scenario s = { .name = __func__, BASE, .ip_conflict = 1, .duration_s = 30 };
    simulate(&s);
    CHECK_EQ(R.declines, 1);
    CHECK(R.t_bound > 0);
    CHECK_EQ(lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&nif))), POOL_IP + 1);
    printf("    bound to 192.168.77.%u after conflict\n",
           (unsigned)(lwip_ntohl(ip4_addr_get_u32(netif_ip4_addr(&nif))) & 0xFF));
}

/* Typical office LAN background: 100 frames/s of mixed L2 traffic. */
static void noise_100fps_mixed_l2(void)
{
    Scenario s = { .name = __func__, BASE, .noise_fps = 100, .offer_ms_min = 20, .offer_ms_max = 200,
                   .ack_ms_min = 20, .ack_ms_max = 200 };
    simulate(&s);
    CHECK(R.t_bound > 0 && R.t_bound < 2.0);
    CHECK_EQ(R.dhcp_frames_lost, 0);
    CHECK_EQ(mock_stats.rx_overflow, 0);
    CHECK_EQ(R.pool_drop + R.mbox_drop, 0);
    CHECK(R.arp_replies >= R.arp_req_for_us - 1);
    CHECK(R.arp_lat_max_ms < 25.0);
}

/* Busy LAN: 1000 frames/s with the firmware's rate-limited RX log. */
static void noise_1000fps_mixed_l2(void)
{
    Scenario s = { .name = __func__, BASE, .noise_fps = 1000, .duration_s = 20 };
    simulate(&s);
    CHECK(R.t_bound > 0 && R.t_bound < 2.0);
    CHECK_EQ(mock_stats.rx_overflow, 0);
    CHECK_EQ(R.dhcp_frames_lost, 0);
    CHECK(R.arp_lat_max_ms < 25.0);
    CHECK(R.max_rx_busy_ms < 50.0);
}

/* Before this change rx_task printed every frame (2.2 ms each on the UART):
 * report-only scenario showing why that was removed. At 1000 frames/s rx_task
 * never blocks again, so priority 2-3 tasks (Modbus, MQTT) stop completely. */
static void noise_1000fps_printf_every_frame_report(void)
{
    Scenario s = { .name = __func__, BASE, .noise_fps = 1000, .duration_s = 10, .rx_log_every = 1 };
    simulate(&s);
    CHECK(R.max_rx_busy_ms > 1000.0);       /* documents the starvation the old log caused */
}

/* Broadcast storm (8000 ARP/s for 3 s) during boot, then a quiet LAN: must recover and bind. */
static void broadcast_storm_during_boot_recovers(void)
{
    Scenario s = { .name = __func__, BASE, .storm_fps = 8000, .storm_from_s = 0, .storm_to_s = 3,
                   .noise_fps = 50, .duration_s = 25 };
    simulate(&s);
    CHECK(R.t_bound > 0 && R.t_bound < 12.0);
}

/* Saturate the RX path (20000 small frames/s for 2 s after DHCP) to measure its capacity. */
static void rx_capacity_small_frames(void)
{
    Scenario s = { .name = __func__, BASE, .storm_fps = 20000, .storm_from_s = 3, .storm_to_s = 5,
                   .duration_s = 8 };
    simulate(&s);
    CHECK(R.t_bound > 0 && R.t_bound < 2.0);
    CHECK(R.storm_rx_fps > 2000.0);
}

/* Same load with SPI2 prescaler 2 (36 MHz / 2 = 18 MHz; KSZ8851SNL allows faster SPI). */
static void rx_capacity_small_frames_spi_18mhz(void)
{
    Scenario s = { .name = __func__, BASE, .storm_fps = 20000, .storm_from_s = 3, .storm_to_s = 5,
                   .duration_s = 8, .spi_hz = 18000000u };
    simulate(&s);
    CHECK(R.t_bound > 0 && R.t_bound < 2.0);
}

/* Interrupts never re-armed (the bug fixed in d5a929b): RX only by 10 ms polling. */
static void poll_only_rx_latency(void)
{
    Scenario s = { .name = __func__, BASE, .noise_fps = 100, .irq = 0 };
    simulate(&s);
    CHECK(R.t_bound > 0);
    CHECK(R.arp_lat_max_ms < 25.0);
}

int main(void)
{
    RUN(dhcp_fast_quiet_lan);
    RUN(dhcp_slow_server_1500ms);
    RUN(dhcp_server_slower_than_retransmit);
    RUN(dhcp_two_discovers_lost);
    RUN(dhcp_offer_lost);
    RUN(dhcp_ip_conflict_declined);
    RUN(noise_100fps_mixed_l2);
    RUN(noise_1000fps_mixed_l2);
    RUN(noise_1000fps_printf_every_frame_report);
    RUN(broadcast_storm_during_boot_recovers);
    RUN(rx_capacity_small_frames);
    RUN(rx_capacity_small_frames_spi_18mhz);
    RUN(poll_only_rx_latency);
    TEST_MAIN_END();
}
