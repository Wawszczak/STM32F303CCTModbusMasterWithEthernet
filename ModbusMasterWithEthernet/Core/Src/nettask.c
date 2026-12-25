/*
 * nettask.c — LwIP network task: DHCP → TFTP config → Modbus + MQTT
 *
 * Boot sequence:
 *   1. DHCP — get IP from Unifi UCG Ultra
 *   2. TFTP — fetch per-device config file named <MAC>.cfg
 *   3. Parse config into DeviceConfig (broker IP, slaves list)
 *   4. Start ModbusTask with loaded config
 *   5. Connect MQTT broker (from config)
 *   6. Loop: publish changed Modbus lines (telemetry.c) to MQTT
 *
 * Administrator commands (diag.h): <prefix>/cmd/read (read any register),
 * <prefix>/cmd/reboot; answers on <prefix>/reply/<name>. After every connect:
 * <prefix>/status "online" (kept against a late LWT of the device that served
 * the prefix before) and <prefix>/info (which device this is). The printf log goes
 * to syslog and, with mqtt_log=1, to <prefix>/log (netlog.h, logbuf.h).
 */

#include "FreeRTOS.h"
#include "task.h"
#include "event_groups.h"
#include "semphr.h"

#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/dhcp.h"
#include "lwip/ip_addr.h"
#include "lwip/apps/mqtt.h"
#include "lwip/apps/mqtt_priv.h"   /* rx_buffer[0]: fixed header (retain flag) */
#include "netif/ethernet.h"
#include "lwip/prot/ethernet.h"
#include "lwip/etharp.h"
#include "lwip/sys.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"

#include "ethernetif_ksz8851.h"
#include "ksz8851.h"
#include "stm32f3xx_hal.h"
#include "device_config.h"
#include "dhcp_options.h"
#include "tftp_client.h"
#include "config_parser.h"
#include "ModbusTask.h"
#include "telemetry.h"
#include "mb_write.h"
#include "diag.h"
#include "logbuf.h"
#include "netlog.h"
#include "fw_update.h"
#include "status_led.h"
#include "ccmram.h"
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

extern IWDG_HandleTypeDef hiwdg;

/* -------------------------------------------------------------------------- */
/* Configuration                                                               */
/* -------------------------------------------------------------------------- */
#define NET_TASK_STACK          512u    /* words = 2 KB; peak use ~1050 B (2026-12-18) */
#define NET_TASK_PRIO           (tskIDLE_PRIORITY + 3u)

#define TFTP_FETCH_TIMEOUT_MS   5000u   /* per attempt */
#define TFTP_MAX_RETRIES        3u
#define TFTP_RETRY_DELAY_MS     2000u

#define MQTT_RECONNECT_MS       5000u   /* minimum time between reconnect attempts */
#define REBOOT_DELAY_MS         1000u   /* after "offline" and the last log lines went out */
#define LOG_MSGS_PER_ROUND      4u      /* log messages per publishing round, after telemetry */
#define LOG_FLUSH_MS            50u     /* syslog: logbuf emptied at least this often */
#define PUBLISH_CHECK_MS        100u    /* fallback poll for pending telemetry */

/* -------------------------------------------------------------------------- */
/* Module-level state                                                          */
/* -------------------------------------------------------------------------- */
static struct netif       gnetif;
static EventGroupHandle_t gNetEvents;
static mqtt_client_t     *gMqtt;
static ip_addr_t          gBrokerIp;
static DeviceConfig       gConfig;
/* lwIP heap (LWIP_RAM_HEAP_POINTER in lwipopts.h), CPU-only -> CCM-RAM */
unsigned char lwip_ram_heap[LWIP_RAM_HEAP_BYTES] __attribute__((aligned(MEM_ALIGNMENT))) CCM_BSS;
static char               gMqttClientId[32];
/* Guards against firing mqtt_client_connect() again while a previous attempt
 * is still outstanding. Only touched from tcpip-thread context (do_mqtt_connect
 * and mqtt_conn_cb both run there), so no extra locking is needed.
 * Without this, the 5 s reconnect loop kept calling mqtt_client_connect() on a
 * client still in TCP_CONNECTING state -> ERR_ISCONN every cycle, forever,
 * which was observed to eventually exhaust the MEMP_SYS_TIMEOUT pool and
 * trigger a hard lwIP assertion (2026-08-05). */
static bool               gMqttConnecting;

/* Persistent MQTT connect info — filled after config load */
static struct mqtt_connect_client_info_t gMqttCi;

#define EVT_DHCP_BOUND   (1U << 1)

/* -------------------------------------------------------------------------- */
/* Internal helpers                                                            */
/* -------------------------------------------------------------------------- */

/* The only source of truth for "MQTT is connected". A flag of our own, cleared
 * on link loss, got out of step: the TCP connection survives a short link drop,
 * so mqtt_conn_cb never came to set it again and connect() returned ERR_ISCONN
 * (-10) every 5 s (seen on a gateway 2026-12-25). Reads one byte: safe in any task. */
static bool mqtt_up(void) { return gMqtt && mqtt_client_is_connected(gMqtt); }
static void print_ip(const char *tag, const ip_addr_t *ip) {
    printf("[%s] %s\r\n", tag, ipaddr_ntoa(ip));
}

/* TFTP sink for the config file, tcpip thread: feed the parser in small
 * pieces (this stack, no copy of the whole file anywhere). */
static int cfg_sink(void *ctx, uint32_t offset, struct pbuf *p, uint16_t p_off, uint16_t len) {
    (void)offset;
    char chunk[64];
    while (len) {
        uint16_t n = len < sizeof chunk ? len : (uint16_t)sizeof chunk;
        if (pbuf_copy_partial(p, chunk, n, p_off) != n) return -1;
        if (config_stream_feed((ConfigStream *)ctx, chunk, n) != 0) return -1;
        p_off = (uint16_t)(p_off + n);
        len = (uint16_t)(len - n);
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Link / status callbacks (run in tcpip thread)                              */
/* -------------------------------------------------------------------------- */
static void link_status_cb(struct netif *netif) {
    if (netif_is_link_up(netif)) {
        printf("[NET] Link UP\r\n");
        netif_set_up(netif);
    } else {
        printf("[NET] Link DOWN\r\n");
        netif_set_down(netif);
        xEventGroupClearBits(gNetEvents, EVT_DHCP_BOUND);
    }
}

static void status_cb(struct netif *netif) {
    if (!ip4_addr_isany_val(*netif_ip4_addr(netif))) {
        print_ip("IP",   netif_ip_addr4(netif));
        print_ip("MASK", netif_ip_netmask4(netif));
        print_ip("GW",   netif_ip_gw4(netif));
        xEventGroupSetBits(gNetEvents, EVT_DHCP_BOUND);
    }
}

/* -------------------------------------------------------------------------- */
/* MQTT callbacks                                                              */
/* -------------------------------------------------------------------------- */
/* Commands: <prefix>/<slave>/<table>/<register>/set -> Modbus write (mb_write.h).
 * lwIP hands over the topic first, then the payload in one or more parts;
 * both callbacks run in the tcpip thread, so plain statics are enough. */
#define CMD_PAYLOAD_MAX 16u
static MbWrite   gCmd;
static MbwResult gCmdState = MBW_NOT_SET;
static char      gCmdTopic[TELEM_TOPIC_MAX];
static char      gCmdPayload[CMD_PAYLOAD_MAX];
static u16_t     gCmdLen;
static bool      gSubPending;
static volatile bool gCmdSubscribed;            /* the broker confirmed .../+/+/+/set: status LED */
static char      gCmdFilter[TELEM_TOPIC_MAX];

/* Administrator commands <prefix>/cmd/<name> (diag.h), same callbacks. */
static DiagCmd   gAdm = DIAG_NONE;
static char      gAdmPayload[DIAG_PAYLOAD_MAX];
static u16_t     gAdmLen;
static bool      gAdmTooLong;
/* The answer to a read: written by the tcpip thread (bad request) or by the
 * Modbus task (read_done) while gReadBusy, published and freed by the tcpip
 * thread. One read at a time keeps it single-owner. */
static char          gReply[DIAG_REPLY_MAX];
static volatile bool gReplyReady;
static volatile bool gReadBusy;
static volatile bool gRebootRequested;
static const char   *gReplyName = "read";       /* <prefix>/reply/<name> of gReply */
/* <prefix>/cmd/update: the tcpip thread sets the file, NetTask downloads it */
static char          gUpdateFile[DIAG_PAYLOAD_MAX];
static volatile bool gUpdateRequested;
static ip_addr_t     gTftpServer;               /* where config and firmware come from */
static char          gLogTopic[MQTT_TOPIC_MAXLEN + 16];
/* syslog (netlog.h): the pcb is used only in the tcpip thread */
static struct udp_pcb *gSyslogPcb;
static ip_addr_t      gSyslogIp;
static u16_t          gSyslogPort;
static volatile bool  gSyslogOn;
static struct tcpip_callback_msg *gPublishMsg;   /* preallocated: posting it never mallocs */
/* <prefix>/status: our LWT and "online". We subscribe to it too: a late
 * "offline" (diag.h) is answered with "online" while we are connected. */
static char          gStatusTopic[TELEM_TOPIC_MAX];
static bool          gStatusIn;                 /* tcpip thread: incoming message is gStatusTopic */
static char          gStatusPayload[8];         /* "offline" */
static u16_t         gStatusLen;
static volatile bool gOnlinePending;            /* publish "online" (retained) */
static volatile bool gInfoPending;              /* publish <prefix>/info (retained) */
static volatile bool gGoingDown;                /* our own "offline" before a reboot is sent */
static const char   *gCfgName;                  /* config file name for <prefix>/info */
/* <prefix>/stats: filled by the Modbus task while !gStatsPending, published
 * (retained) by the tcpip thread, which then clears the flag. A report that
 * comes while the previous one is still waiting is dropped. */
static DiagStats     gStats;
static volatile bool gStatsPending;

/* Modbus task: a bus report (every stats_interval_s). */
static void stats_ready(const DiagStats *s) {
    if (gStatsPending) return;
    gStats = *s;
    __DMB();                                     /* the copy is complete before the flag */
    gStatsPending = true;
    if (gPublishMsg) (void)tcpip_callbackmsg_trycallback(gPublishMsg);   /* else NetTask's loop posts it */
}

/* Modbus task: the diagnostic read is done. */
static void read_done(const DiagRead *r, const char *result, uint16_t detail,
                      const uint16_t *values, uint8_t n, uint32_t ms) {
    diag_format_read(gReply, sizeof gReply, r, result, detail, values, n, ms);
    gReplyReady = true;
    (void)tcpip_callbackmsg_trycallback(gPublishMsg);   /* else NetTask's loop posts it */
}

/* tcpip thread: a complete <prefix>/cmd/<name> message. */
static void handle_admin(DiagCmd cmd) {
    switch (cmd) {
    case DIAG_READ: {
        if (gReadBusy) {
            printf("[DIAG] Read %.*s dropped: the previous one is still running\r\n",
                   (int)gAdmLen, gAdmPayload);
            break;
        }
        DiagRead rd;
        const char *err = gAdmTooLong ? "request too long"
                                      : diag_parse_read(gAdmPayload, gAdmLen, &rd);
        gReadBusy = true;
        gReplyName = "read";
        if (err) {
            printf("[DIAG] Bad read request: %s\r\n", err);
            diag_format_error(gReply, sizeof gReply, gAdmPayload, gAdmLen, err);
            gReplyReady = true;
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);
        } else if (!ModbusTask_SubmitRead(&rd, read_done)) {
            diag_format_error(gReply, sizeof gReply, gAdmPayload, gAdmLen, "Modbus task not running");
            gReplyReady = true;
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);
        }
        break;
    }
    case DIAG_WRITE: {
        if (gReadBusy) {
            printf("[DIAG] Write %.*s dropped: the previous request is still running\r\n",
                   (int)gAdmLen, gAdmPayload);
            break;
        }
        DiagRead wr;
        const char *err = gAdmTooLong ? "request too long"
                                      : diag_parse_write(gAdmPayload, gAdmLen, &wr);
        gReadBusy = true;
        gReplyName = "write";
        if (err) {
            printf("[DIAG] Bad write request: %s\r\n", err);
            diag_format_error(gReply, sizeof gReply, gAdmPayload, gAdmLen, err);
            gReplyReady = true;
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);
        } else if (!ModbusTask_SubmitRead(&wr, read_done)) {
            diag_format_error(gReply, sizeof gReply, gAdmPayload, gAdmLen, "Modbus task not running");
            gReplyReady = true;
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);
        }
        break;
    }
    case DIAG_REBOOT:
        if (!gAdmTooLong && diag_reboot_ok(gAdmPayload, gAdmLen)) {
            printf("[SYS] Reboot requested over MQTT\r\n");
            gRebootRequested = true;
        } else {
            printf("[SYS] Reboot ignored: the payload must be \"reboot\"\r\n");
        }
        break;
    case DIAG_UPDATE: {
        if (gReadBusy || gUpdateRequested) {
            printf("[FW] Update request dropped: a read or an update is still running\r\n");
            break;
        }
        const char *err = gAdmTooLong ? "file name too long"
                                      : diag_parse_update(gAdmPayload, gAdmLen, gUpdateFile, sizeof gUpdateFile);
        gReadBusy = true;                        /* gReply is ours until the answer is out */
        gReplyName = "update";
        if (err) {
            printf("[FW] Bad update request: %s\r\n", err);
            diag_format_error(gReply, sizeof gReply, gAdmPayload, gAdmLen, err);
            gReplyReady = true;
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);
        } else {
            gUpdateRequested = true;             /* NetTask runs it: it blocks */
        }
        break;
    }
    case DIAG_UNKNOWN:
        printf("[MQTT] Unknown command %s (known: read, write, reboot, update)\r\n", gCmdTopic);
        break;
    default:
        break;
    }
}

static void mqtt_incoming_publish_cb(void *arg, const char *topic, u32_t tot_len) {
    (void)arg;
    gCmdLen = 0;
    gStatusLen = 0;
    gStatusIn = strcmp(topic, gStatusTopic) == 0;
    if (gStatusIn) {
        gCmdState = MBW_NOT_SET;
        gAdm = DIAG_NONE;
        return;
    }
    snprintf(gCmdTopic, sizeof gCmdTopic, "%s", topic);
    gCmdState = mbw_parse_topic(&gConfig, topic, &gCmd);
    gAdm = diag_topic(gConfig.mqtt_topic_prefix, topic);
    gAdmLen = 0;
    gAdmTooLong = tot_len >= DIAG_PAYLOAD_MAX;
    if (gAdm != DIAG_NONE && (gMqtt->rx_buffer[0] & 0x01u)) {
        printf("[MQTT] Ignoring retained command %s -- publish commands with retain off\r\n", topic);
        gAdm = DIAG_NONE;
        return;
    }
    /* A retained command would run again on every reconnect (a relay
     * switching after a power cut): only live commands are executed. lwIP
     * keeps the PUBLISH fixed header in rx_buffer[0]; bit 0 = RETAIN. The
     * broker sets it only when it replays a stored message after our
     * (re)subscription -- a retained command published while we are
     * connected arrives live, without the flag, and is executed. */
    if (gCmdState != MBW_NOT_SET && (gMqtt->rx_buffer[0] & 0x01u)) {
        printf("[MQTT] Ignoring retained command %s -- publish commands with retain off\r\n", topic);
        gCmdState = MBW_NOT_SET;
    } else if (gCmdState == MBW_OK && tot_len >= CMD_PAYLOAD_MAX) {
        gCmdState = MBW_BAD_VALUE;
    }
}

static void mqtt_incoming_data_cb(void *arg, const u8_t *data, u16_t len, u8_t flags) {
    (void)arg;
    if (gStatusIn) {
        u16_t room = (u16_t)(sizeof gStatusPayload - gStatusLen);
        u16_t n = len < room ? len : room;
        memcpy(gStatusPayload + gStatusLen, data, n);
        gStatusLen = (u16_t)(gStatusLen + n);
        if (len > room) gStatusLen = sizeof gStatusPayload;   /* too long: cannot be "offline" */
        if (!(flags & MQTT_DATA_FLAG_LAST)) return;
        gStatusIn = false;
        /* A late LWT (an old device on this prefix, or our previous connection)
         * would leave openHAB showing us offline: say "online" again. */
        if (!gGoingDown && gStatusLen < sizeof gStatusPayload &&
            diag_status_offline(gStatusPayload, gStatusLen)) {
            printf("[MQTT] %s went \"offline\" while we are connected: publishing \"online\" again\r\n",
                   gStatusTopic);
            gOnlinePending = true;
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);
        }
        return;
    }
    if (gAdm != DIAG_NONE) {
        if (!gAdmTooLong && (u32_t)gAdmLen + len < DIAG_PAYLOAD_MAX) {
            memcpy(gAdmPayload + gAdmLen, data, len);
            gAdmLen = (u16_t)(gAdmLen + len);
        } else {
            gAdmTooLong = true;
        }
        if (flags & MQTT_DATA_FLAG_LAST) {
            DiagCmd cmd = gAdm;
            gAdm = DIAG_NONE;
            handle_admin(cmd);
        }
        return;
    }
    if (gCmdState == MBW_OK) {
        if ((u32_t)gCmdLen + len < CMD_PAYLOAD_MAX) {
            memcpy(gCmdPayload + gCmdLen, data, len);
            gCmdLen = (u16_t)(gCmdLen + len);
        } else {
            gCmdState = MBW_BAD_VALUE;
        }
    }
    if (!(flags & MQTT_DATA_FLAG_LAST)) return;

    MbwResult r = gCmdState;
    gCmdState = MBW_NOT_SET;
    if (r == MBW_NOT_SET) return;          /* not a command (or retained) */
    if (r == MBW_OK) r = mbw_parse_value(gCmdPayload, gCmdLen, &gCmd);
    if (r != MBW_OK) {
        printf("[MQTT] Command %s rejected: %s\r\n", gCmdTopic, mbw_result_str(r));
        return;
    }
    if (!ModbusTask_SubmitWrite(&gCmd))
        printf("[MQTT] Command %s dropped: write queue full\r\n", gCmdTopic);
}

static void mqtt_sub_cb(void *arg, err_t result) {
    if (result == ERR_OK) {
        printf("[MQTT] Subscribed to %s\r\n", (const char *)arg);
        if (arg == gCmdFilter) gCmdSubscribed = true;
    }
    else { printf("[MQTT] Subscribe to %s failed (%d), retrying\r\n", (const char *)arg, result); gSubPending = true; }
}

/* QoS 1: the broker keeps commands for us across short TCP drops.
 * Subscribing again to a filter we already have is harmless. */
static void subscribe_commands(void) {
    static char admin[MQTT_TOPIC_MAXLEN + 16];
    gCmdSubscribed = false;
    snprintf(gCmdFilter, sizeof gCmdFilter, "%s/+/+/+/set", gConfig.mqtt_topic_prefix);
    diag_filter(gConfig.mqtt_topic_prefix, admin, sizeof admin);
    gSubPending = mqtt_subscribe(gMqtt, gCmdFilter, 1, mqtt_sub_cb, gCmdFilter) != ERR_OK ||
                  mqtt_subscribe(gMqtt, admin, 1, mqtt_sub_cb, admin) != ERR_OK ||
                  mqtt_subscribe(gMqtt, gStatusTopic, 1, mqtt_sub_cb, gStatusTopic) != ERR_OK;
}

/* -------------------------------------------------------------------------- */
/* Telemetry publishing — everything here runs in the tcpip thread            */
/* -------------------------------------------------------------------------- */
static void mqtt_pub_cb(void *arg, err_t result);


static int publish_value(uint8_t line, uint8_t reg, const char *topic,
                         const char *payload, uint16_t len, void *arg) {
    (void)arg;
    err_t e = mqtt_publish(gMqtt, topic, payload, len, gConfig.mqtt_qos,
                           gConfig.mqtt_retain, mqtt_pub_cb,
                           (void *)(uintptr_t)(((unsigned)line << 8) | reg));
    return e == ERR_OK ? 0 : -1;   /* ERR_MEM: no request slot / ring buffer space yet */
}

/* Where the log goes can change at boot: DHCP option 7 right after DHCP,
 * then syslog_server= from the config. NetTask sets these, the tcpip thread
 * applies them (it alone touches the pcb and gSyslogIp). */
static ip_addr_t      gSyslogNewIp;
static u16_t          gSyslogNewPort;
static volatile bool  gSyslogNewOn;

static void publish_log(void);

/* tcpip thread, every LOG_FLUSH_MS while syslog is on. At boot NetTask is
 * busy (TFTP, config) and posts nothing: without this the 1 KB logbuf
 * fills and the config lines are lost. */
static bool gLogTimer;                          /* tcpip thread only */

static void log_flush_timer(void *ctx) {
    (void)ctx;
    publish_log();
    gLogTimer = gSyslogOn;
    if (gLogTimer) sys_timeout(LOG_FLUSH_MS, log_flush_timer, NULL);
}

static void do_syslog_set(void *ctx) {
    (void)ctx;
    if (gSyslogNewOn && gSyslogPcb == NULL) {
        gSyslogPcb = udp_new();
        if (gSyslogPcb == NULL) printf("[NET] syslog: udp_new failed, log on UART only\r\n");
    }
    gSyslogIp = gSyslogNewIp;
    gSyslogPort = gSyslogNewPort;
    gSyslogOn = gSyslogNewOn && gSyslogPcb != NULL;
    if (gSyslogOn && !gLogTimer) {
        gLogTimer = true;
        sys_timeout(LOG_FLUSH_MS, log_flush_timer, NULL);
    }
}

static void syslog_set(const char *ip, u16_t port, const char *src) {
    if (ip && ipaddr_aton(ip, &gSyslogNewIp)) {
        gSyslogNewPort = port;
        gSyslogNewOn = true;
        printf("[NET] Log to syslog %s:%u (%s)\r\n", ip, (unsigned)port, src);
    } else {
        gSyslogNewOn = false;
    }
    tcpip_callback(do_syslog_set, NULL);
}

/* tcpip thread. Sending to a host whose MAC address lwIP does not know yet
 * loses all but the last datagram of a burst (one packet waits per ARP
 * entry): the start of the boot log, and a burst after each ARP entry
 * expiry. So ask first and keep the lines in logbuf until the answer. */
static bool syslog_ready(void) {
    const ip4_addr_t *hop = ip_2_ip4(&gSyslogIp);
    if (!ip4_addr_netcmp(hop, netif_ip4_addr(&gnetif), netif_ip4_netmask(&gnetif)))
        hop = netif_ip4_gw(&gnetif);
    struct eth_addr *ea;
    const ip4_addr_t *ipr;
    if (etharp_find_addr(&gnetif, hop, &ea, &ipr) >= 0) return true;
    static u32_t asked;
    if (asked == 0u || sys_now() - asked >= 1000u) {   /* one request a second */
        asked = sys_now() | 1u;
        (void)etharp_query(&gnetif, hop, NULL);
    }
    return false;
}

/* One datagram per line (RFC 5424). A line that finds no pbuf is lost. */
static void syslog_send(const char *buf, uint16_t n) {
    char frame[NETLOG_FRAME_MAX];                /* tcpip thread stack: 2.5 KB */
    uint16_t pos = 0, len;
    const char *line;
    while (pos < n) {
        len = netlog_next_line(buf, n, &pos, &line);
        if (len == 0u || netlog_skip(line, len)) continue;
        int fl = netlog_frame(frame, sizeof frame, gMqttClientId, line, len);
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)fl, PBUF_RAM);
        if (p == NULL) return;
        (void)pbuf_take(p, frame, (u16_t)fl);
        (void)udp_sendto(gSyslogPcb, p, &gSyslogIp, gSyslogPort);
        pbuf_free(p);
    }
}

/* Log lines to syslog and, with mqtt_log=1, to <prefix>/log: several lines per
 * MQTT message, QoS 0 (a lost log message is not worth a request slot waiting
 * for PUBACK). Syslog does not wait for MQTT: with syslog on, a chunk that
 * MQTT cannot take right now goes to syslog only. */
static void publish_log(void) {
    bool mqtt = gConfig.mqtt_log && mqtt_up();
    if (!gSyslogOn && !mqtt) return;             /* MQTT only and offline: keep the lines */
    if (gSyslogOn && !syslog_ready()) return;    /* lines wait for the ARP answer */
    char buf[LOGBUF_MSG_MAX];
    for (unsigned i = 0; i < LOG_MSGS_PER_ROUND; i++) {
        uint16_t n = logbuf_peek(buf, sizeof buf);
        if (n == 0u) break;
        if (mqtt && mqtt_publish(gMqtt, gLogTopic, buf, n, 0, 0, mqtt_pub_cb,
                                 (void *)UINTPTR_MAX) != ERR_OK) {
            if (!gSyslogOn) break;               /* no room now: the next PUBACK retries */
            mqtt = false;
        }
        if (gSyslogOn) syslog_send(buf, n);
        logbuf_consume(n);
    }
}

/* <prefix>/info, retained: which device serves this prefix (diag.h).
 * noinline: its buffers stay off the publish_log() -> syslog_send() stack chain. */
static __attribute__((noinline)) bool publish_info(void) {
    char topic[MQTT_TOPIC_MAXLEN + 8];
    char ip[IP4ADDR_STRLEN_MAX];
    char info[DIAG_INFO_MAX];                    /* tcpip thread stack; mqtt_publish copies it */
    snprintf(topic, sizeof topic, "%s/info", gConfig.mqtt_topic_prefix);
    ip4addr_ntoa_r(netif_ip4_addr(&gnetif), ip, sizeof ip);
    int n = diag_format_info(info, sizeof info, gnetif.hwaddr, fwu_version(), ip, gCfgName);
    return mqtt_publish(gMqtt, topic, info, (u16_t)n, 1, 1, mqtt_pub_cb,
                        (void *)UINTPTR_MAX) == ERR_OK;
}

/* <prefix>/stats, retained (diag.h). noinline: like publish_info. */
static __attribute__((noinline)) bool publish_stats(void) {
    char topic[MQTT_TOPIC_MAXLEN + 8];
    char payload[DIAG_STATS_MAX];                /* tcpip thread stack; mqtt_publish copies it */
    snprintf(topic, sizeof topic, "%s/stats", gConfig.mqtt_topic_prefix);
    int n = diag_format_stats(payload, sizeof payload, &gStats);
    return mqtt_publish(gMqtt, topic, payload, (u16_t)n, 1, 1, mqtt_pub_cb,
                        (void *)UINTPTR_MAX) == ERR_OK;
}

/* Status and info first (once per connect), then the answer to a read (rare,
 * someone waits for it), then telemetry, then log. */
static void publish_pending(void) {
    if (mqtt_up()) {
        if (gOnlinePending && !gGoingDown &&
            mqtt_publish(gMqtt, gStatusTopic, "online", 6, 1, 1, mqtt_pub_cb,
                         (void *)UINTPTR_MAX) == ERR_OK)
            gOnlinePending = false;
        if (gInfoPending && publish_info()) gInfoPending = false;
        if (gStatsPending && publish_stats()) gStatsPending = false;
        if (gReplyReady) {
            char topic[MQTT_TOPIC_MAXLEN + 16];
            diag_reply_topic(gConfig.mqtt_topic_prefix, gReplyName, topic, sizeof topic);
            if (mqtt_publish(gMqtt, topic, gReply, (u16_t)strlen(gReply), 1, 0,
                             mqtt_pub_cb, (void *)UINTPTR_MAX) == ERR_OK) {
                gReplyReady = false;
                gReadBusy = false;
            }
        }
        (void)telem_publish_pending(publish_value, NULL);
    }
    publish_log();
}

/* Last words before a reboot: the log so far and "offline" (a reset does not
 * close the TCP connection, so the broker would send the LWT only after the
 * keep-alive runs out, 90 s later). */
static void do_announce_reboot(void *ctx) {
    (void)ctx;
    publish_log();
    gGoingDown = true;                           /* our own "offline" must not be answered */
    if (!mqtt_up()) return;
    mqtt_publish(gMqtt, gStatusTopic, "offline", 7, 1, 1, mqtt_pub_cb, (void *)UINTPTR_MAX);
}

/* PUBACK (QoS 1) or sent (QoS 0): a request slot frees up -> send more.
 * lwIP calls this *before* it deletes the request, so the slot is still taken
 * here: publish from a fresh tcpip message instead of directly.
 * Failure (no PUBACK within MQTT_REQ_TIMEOUT): send that line again. */
static void mqtt_pub_cb(void *arg, err_t result) {
    uintptr_t id = (uintptr_t)arg;
    if (result != ERR_OK && id != UINTPTR_MAX) {
        printf("[MQTT] PUB line %u reg %u err %d, will resend\r\n",
               (unsigned)(id >> 8), (unsigned)(id & 0xFFu), result);
        telem_publish_failed((uint8_t)(id >> 8), (uint8_t)(id & 0xFFu));
    }
    (void)tcpip_callbackmsg_trycallback(gPublishMsg);   /* posted twice = runs twice: harmless */
}

static void do_publish_pending(void *ctx) {
    (void)ctx;
    if (gSubPending && mqtt_up()) subscribe_commands();
    publish_pending();
}

static void mqtt_conn_cb(mqtt_client_t *client, void *arg, mqtt_connection_status_t status) {
    (void)arg;
    /* Any terminal status (accepted or not) means the in-flight attempt this
     * callback belongs to has concluded -- safe to allow another connect(). */
    gMqttConnecting = false;
    if (status == MQTT_CONNECT_ACCEPTED) {
        printf("[MQTT] Connected to %s:%u\r\n",
               gConfig.mqtt_broker, gConfig.mqtt_port);
        mqtt_set_inpub_callback(client, mqtt_incoming_publish_cb,
                                mqtt_incoming_data_cb, NULL);
        subscribe_commands();               /* before the publish burst takes every request slot */
        /* Availability for openHAB; the broker publishes "offline" (LWT) if we
         * vanish. Sent by publish_pending() below, ahead of the telemetry burst. */
        gOnlinePending = true;
        gInfoPending = true;
        telem_mark_all_dirty();             /* the broker may have missed anything sent before */
        publish_pending();
    } else {
        printf("[MQTT] Disconnected (status %d)\r\n", status);
    }
}

/* -------------------------------------------------------------------------- */
/* MQTT connect — must run in tcpip thread                                     */
/* -------------------------------------------------------------------------- */
static void do_mqtt_connect(void *ctx) {
    (void)ctx;
    if (gMqttConnecting) {
        /* Previous attempt hasn't concluded (mqtt_conn_cb not yet called) --
         * calling mqtt_client_connect() again here would just get ERR_ISCONN
         * from lwIP every 5s forever without ever giving the first attempt a
         * chance to time out on its own. Skip this cycle instead. */
        return;
    }
    if (gMqtt == NULL) gMqtt = mqtt_client_new();
    if (gMqtt == NULL) { printf("[MQTT] client_new failed\r\n"); return; }

    gMqttConnecting = true;
    err_t e = mqtt_client_connect(gMqtt, &gBrokerIp, gConfig.mqtt_port,
                                  mqtt_conn_cb, NULL, &gMqttCi);
    printf("[MQTT] connect() -> %d\r\n", e);
    if (e != ERR_OK) {
        /* Connect couldn't even be issued (e.g. ERR_MEM) -- no callback will
         * ever fire for it, so clear the flag now instead of waiting forever. */
        gMqttConnecting = false;
    }
}

/* -------------------------------------------------------------------------- */
/* Main network task                                                           */
/* -------------------------------------------------------------------------- */
static void NetTask(void *arg) {
    (void)arg;
    gNetEvents = xEventGroupCreate();

    /* Phase 1: init KSZ8851 hardware BEFORE starting the tcpip thread.
     * The 3-second auto-neg wait uses HAL_Delay, which requires TIM2 to tick.
     * The tcpip thread (priority 24) can preempt this task (priority 3), fire
     * a configASSERT, call taskDISABLE_INTERRUPTS, freeze TIM2, and make
     * HAL_Delay hang forever — then IWDG fires ~410 ms later. */
    uint8_t dev_mac[6];
    ethernetif_get_mac(dev_mac);
    HAL_IWDG_Refresh(&hiwdg);
    printf("[NET] KSZ8851 hw preinit...\r\n");
    if (!ksz_hw_preinit(dev_mac)) {
        printf("[NET] KSZ8851 hw preinit failed -- check SPI/chip. Halting.\r\n");
        for (;;) { HAL_IWDG_Refresh(&hiwdg); vTaskDelay(pdMS_TO_TICKS(200)); }
    }

    HAL_IWDG_Refresh(&hiwdg);
    printf("[NET] tcpip_init...\r\n");
    tcpip_init(NULL, NULL);
    HAL_IWDG_Refresh(&hiwdg);
    printf("[NET] tcpip ready, adding netif...\r\n");

    /* Bring up KSZ8851 netif */
    ip4_addr_t ipaddr = {0}, netmask = {0}, gw = {0};
    struct netif *added = netif_add(&gnetif, &ipaddr, &netmask, &gw, NULL,
                                    ethernetif_ksz8851_init, tcpip_input);
    if (added == NULL) {
        printf("[NET] KSZ8851 init failed — check SPI/chip. Halting.\r\n");
        for (;;) { HAL_IWDG_Refresh(&hiwdg); vTaskDelay(pdMS_TO_TICKS(200)); }
    }
    netif_set_default(&gnetif);
    netif_set_link_callback(&gnetif, link_status_cb);
    netif_set_status_callback(&gnetif, status_cb);
    netif_set_up(&gnetif);

    dhcp_start(&gnetif);
    printf("[NET] DHCP started...\r\n");

    /* ---- Wait for DHCP, refreshing IWDG to avoid reset during boot ---- */
    {
        uint32_t dhcp_elapsed = 0;
        while ((xEventGroupGetBits(gNetEvents) & EVT_DHCP_BOUND) == 0) {
            HAL_IWDG_Refresh(&hiwdg);
            vTaskDelay(pdMS_TO_TICKS(200));
            dhcp_elapsed += 200u;
            if (dhcp_elapsed % 5000u == 0u) {
                printf("[NET] DHCP wait %lus link=%s\r\n",
                       (unsigned long)(dhcp_elapsed / 1000u),
                       netif_is_link_up(&gnetif) ? "UP" : "DOWN");
            }
            if (dhcp_elapsed >= 60000u) {
                printf("[NET] DHCP timeout after 60s, resetting\r\n");
                NVIC_SystemReset();
            }
        }
    }
    printf("[NET] DHCP bound\r\n");
    /* Log to syslog from here on if DHCP names a server (option 7): the
     * config fetch below and its errors then reach it too. The config may
     * still change or turn it off. */
    if (dhcp_get_log_server()) syslog_set(dhcp_get_log_server(), SYSLOG_PORT_DEFAULT, "DHCP option 7");

    uint8_t *mac = gnetif.hwaddr;

    /* ---- Config filename: DHCP option 67 (bootfile), else MAC-derived ---- */
    char cfg_filename[64];
    const char *opt67 = dhcp_get_bootfile();
    if (opt67 && opt67[0]) {
        strncpy(cfg_filename, opt67, sizeof(cfg_filename) - 1u);
        cfg_filename[sizeof(cfg_filename) - 1u] = '\0';
        printf("[NET] Config file from DHCP opt67: %s\r\n", cfg_filename);
    } else {
        snprintf(cfg_filename, sizeof(cfg_filename),
                 "%02X-%02X-%02X-%02X-%02X-%02X.cfg",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    gCfgName = cfg_filename;                    /* NetTask never returns: stays valid */

    /* ---- Generate MQTT client ID from MAC ---- */
    snprintf(gMqttClientId, sizeof(gMqttClientId),
             "stm32-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    /* ---- TFTP server: DHCP option 66, now explicitly requested via the PRL
     * (see dhcp_discover_request_options[] in dhcp.c) and confirmed to work
     * on this network. No address is built in: a build may name one with
     * -DDEFAULT_TFTP_SERVER_IP, else no option 66 means wait and reset.
     *
     * A BOOTP siaddr fallback (LWIP_DHCP_BOOTP_FILE) was tried here but
     * disabled again — see the comment in lwipopts.h. ---- */
    ip_addr_t tftp_server;
    char tftp_server_str[16];
    fwu_log_bootloader();
    printf("[BOOT] Firmware: %s\r\n", fwu_version());
    const char *opt66 = dhcp_get_tftp_server();
    const char *src = (opt66 && ipaddr_aton(opt66, &tftp_server)) ? opt66 : NULL;
    if (src) {
        printf("[NET] TFTP server from DHCP opt66: %s\r\n", src);
    } else {
#if LWIP_DHCP_BOOTP_FILE
        struct dhcp *dhcp = netif_dhcp_data(&gnetif);
        if (dhcp && !ip4_addr_isany_val(dhcp->offered_si_addr)) {
            ip_addr_copy_from_ip4(tftp_server, dhcp->offered_si_addr);
            src = ip4addr_ntoa(&dhcp->offered_si_addr);
            printf("[NET] TFTP server from DHCP siaddr: %s\r\n", src);
        } else
#endif
        {
#ifdef DEFAULT_TFTP_SERVER_IP
            if (ipaddr_aton(DEFAULT_TFTP_SERVER_IP, &tftp_server)) {
                src = DEFAULT_TFTP_SERVER_IP;
                printf("[NET] TFTP server (build default): %s\r\n", src);
            }
#endif
            if (!src) {
                /* the LED says SOS 3 times (status_led.h), then reset: DHCP again */
                printf("[NET] No TFTP server: DHCP gave no option 66. LED shows SOS, "
                       "resetting in %u s\r\n", (unsigned)(LED_SOS_TOTAL_MS / 1000u));
                gLedMode = LED_SOS;
                for (uint32_t t = 0; t < (LED_SOS_TOTAL_MS / 200u) + 1u; t++) {
                    HAL_IWDG_Refresh(&hiwdg);
                    vTaskDelay(pdMS_TO_TICKS(200));
                }
                NVIC_SystemReset();
            }
        }
    }
    strncpy(tftp_server_str, src, sizeof(tftp_server_str) - 1u);
    tftp_server_str[sizeof(tftp_server_str) - 1u] = '\0';

    /* ---- Fetch and parse the config via TFTP, retry up to TFTP_MAX_RETRIES times ----
     * Parsed block by block as it arrives (cfg_sink): no buffer for the whole
     * file. Each attempt starts from the defaults again; gConfig is used only
     * once a whole file has arrived and passed config_stream_end(). */
    ConfigStream cfg_stream;                    /* this stack: NetTask waits while the sink runs */
    int32_t cfg_len = 0;
    for (uint8_t attempt = 0; attempt < TFTP_MAX_RETRIES; attempt++) {
        HAL_IWDG_Refresh(&hiwdg);
        printf("[NET] TFTP fetch %s from %s (attempt %u/%u)\r\n",
               cfg_filename, tftp_server_str,
               (unsigned)(attempt + 1u), (unsigned)TFTP_MAX_RETRIES);

        config_stream_begin(&cfg_stream, &gConfig);
        cfg_len = tftp_client_stream(&tftp_server, cfg_filename, cfg_sink, &cfg_stream,
                                     TFTP_FETCH_TIMEOUT_MS);
        if (cfg_len > 0) break;
        if (cfg_stream.too_large) {
            printf("[NET] Config file %s is over %u bytes: shorten it, resetting\r\n",
                   cfg_filename, (unsigned)CONFIG_FILE_MAX);
            NVIC_SystemReset();
        }

        if (attempt + 1u < TFTP_MAX_RETRIES) {
            for (uint32_t t = 0; t < (TFTP_RETRY_DELAY_MS / 200u); t++) {
                HAL_IWDG_Refresh(&hiwdg);
                vTaskDelay(pdMS_TO_TICKS(200));
            }
        }
    }

    if (cfg_len <= 0) {
        printf("[NET] Config fetch failed after %u attempts, resetting\r\n",
               (unsigned)TFTP_MAX_RETRIES);
        NVIC_SystemReset();
    }

    /* ---- Parse config ---- */
    HAL_IWDG_Refresh(&hiwdg);
    if (config_stream_end(&cfg_stream) != 0) {
        printf("[NET] Config parse failed, resetting\r\n");
        NVIC_SystemReset();
    }
    printf("[NET] Config %ld B, %u slave lines; heap free %u B (lowest %u B)\r\n",
           (long)cfg_len, (unsigned)gConfig.slave_count, (unsigned)xPortGetFreeHeapSize(),
           (unsigned)xPortGetMinimumEverFreeHeapSize());

    /* Fallback for missing topic prefix: use device MAC */
    if (gConfig.mqtt_topic_prefix[0] == '\0') {
        snprintf(gConfig.mqtt_topic_prefix, sizeof(gConfig.mqtt_topic_prefix),
                 "stm32/%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    /* ---- Where the log goes: syslog_server=, else DHCP option 7 ---- */
    {
        const char *ls = NULL, *ls_src = NULL;
        if (!gConfig.syslog_off) {
            if (gConfig.syslog_server[0]) { ls = gConfig.syslog_server; ls_src = "config"; }
            else if ((ls = dhcp_get_log_server()) != NULL) ls_src = "DHCP option 7";
        }
        const char *dl = dhcp_get_log_server();
        if (ls && gConfig.syslog_server[0] &&
            !(dl && strcmp(dl, ls) == 0 && gConfig.syslog_port == SYSLOG_PORT_DEFAULT)) {
            syslog_set(ls, gConfig.syslog_port, ls_src);          /* config wins over DHCP */
        } else if (ls) {
            /* already on since DHCP (see above) */
        } else {
            if (gSyslogNewOn) syslog_set(NULL, 0, NULL);            /* syslog_server=off */
            printf("[NET] No syslog server (%s): log on the serial port%s\r\n",
                   gConfig.syslog_off ? "syslog_server=off" : "no syslog_server=, no DHCP option 7",
                   gConfig.mqtt_log ? " and MQTT" : " only");
            if (!gConfig.mqtt_log) logbuf_disable();
        }
    }
    gTftpServer = tftp_server;
    snprintf(gLogTopic, sizeof gLogTopic, "%s/log", gConfig.mqtt_topic_prefix);

    /* ---- Start Modbus polling task ---- */
    telem_init(&gConfig);
    gPublishMsg = tcpip_callbackmsg_new(do_publish_pending, NULL);
    if (gPublishMsg == NULL) {
        printf("[NET] tcpip_callbackmsg_new failed, resetting\r\n");
        NVIC_SystemReset();
    }
    ModbusTask_OnStats(stats_ready);
    ModbusTask_Start(&gConfig);

    /* ---- Set up MQTT connect info from config ---- */
    memset(&gMqttCi, 0, sizeof(gMqttCi));
    gMqttCi.client_id  = gMqttClientId;
    gMqttCi.keep_alive = 60;
    telem_status_topic(gStatusTopic);
    gMqttCi.will_topic  = gStatusTopic;
    gMqttCi.will_msg    = "offline";
    gMqttCi.will_qos    = 1;
    gMqttCi.will_retain = 1;

    if (!ipaddr_aton(gConfig.mqtt_broker, &gBrokerIp)) {
        printf("[MQTT] Invalid broker IP '%s', resetting\r\n", gConfig.mqtt_broker);
        NVIC_SystemReset();
    }
    print_ip("Broker", &gBrokerIp);

    tcpip_callback(do_mqtt_connect, NULL);

    /* ---- Main loop: kick telemetry publishing, reconnect as needed ---- */
    TickType_t last_reconnect = xTaskGetTickCount();

    for (;;) {
        bool link_up = netif_is_link_up(&gnetif);
        bool mqtt_connected = link_up && mqtt_up();
        gLedMode = mqtt_connected && gCmdSubscribed ? LED_READY : LED_WAIT;

        /* New Modbus values: publish them. PUBACKs keep the pipeline going on
         * their own (mqtt_pub_cb); this covers values that arrive while idle.
         * If the message is still queued, trycallback just fails: harmless. */
        bool log_ready = logbuf_has_line() &&
                         (gSyslogOn || (gConfig.mqtt_log && mqtt_connected));
        if ((mqtt_connected && (telem_has_pending() || gSubPending || gReplyReady ||
                                gOnlinePending || gInfoPending || gStatsPending)) || log_ready)
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);

        if (gUpdateRequested) {
            /* gReply is free: gReadBusy has been held since the request */
            int r = fwu_run(&gTftpServer, gUpdateFile, gReply, sizeof gReply);
            gReplyReady = true;
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);
            gUpdateRequested = false;
            if (r == 0) {
                /* let the answer go out first (up to 3 s), then reboot to install */
                for (unsigned i = 0; i < 30u && gReplyReady; i++) vTaskDelay(pdMS_TO_TICKS(100));
                gRebootRequested = true;
            }
        }

        if (gRebootRequested) {
            tcpip_callback(do_announce_reboot, NULL);
            vTaskDelay(pdMS_TO_TICKS(REBOOT_DELAY_MS));
            NVIC_SystemReset();
        }

        /* Reconnect if link is up but MQTT is disconnected. A connection that
         * did not survive the link loss is closed by lwIP (keep-alive, 90 s). */
        if (link_up && !mqtt_connected) {
            TickType_t now = xTaskGetTickCount();
            if ((now - last_reconnect) > pdMS_TO_TICKS(MQTT_RECONNECT_MS)) {
                last_reconnect = now;
                tcpip_callback(do_mqtt_connect, NULL);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(PUBLISH_CHECK_MS));
    }
}

/* -------------------------------------------------------------------------- */
/* Public API                                                                  */
/* -------------------------------------------------------------------------- */
void NetTask_Start(void) {
    xTaskCreate(NetTask, "net", NET_TASK_STACK, NULL, NET_TASK_PRIO, NULL);
}
