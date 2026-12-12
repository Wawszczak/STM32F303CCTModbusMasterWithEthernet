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
#include "ccmram.h"
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

extern IWDG_HandleTypeDef hiwdg;

/* -------------------------------------------------------------------------- */
/* Configuration                                                               */
/* -------------------------------------------------------------------------- */
#define NET_TASK_STACK          1024u
#define NET_TASK_PRIO           (tskIDLE_PRIORITY + 3u)

#define TFTP_FETCH_TIMEOUT_MS   5000u   /* per attempt */
#define TFTP_MAX_RETRIES        3u
#define TFTP_RETRY_DELAY_MS     2000u

#define MQTT_RECONNECT_MS       5000u   /* minimum time between reconnect attempts */
#define PUBLISH_CHECK_MS        100u    /* fallback poll for pending telemetry */

/* -------------------------------------------------------------------------- */
/* Module-level state                                                          */
/* -------------------------------------------------------------------------- */
static struct netif       gnetif;
static EventGroupHandle_t gNetEvents;
static mqtt_client_t     *gMqtt;
static ip_addr_t          gBrokerIp;
static DeviceConfig       gConfig;   /* RAM: CCM holds the config file buffer */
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
#define EVT_MQTT_CONN    (1U << 2)

/* -------------------------------------------------------------------------- */
/* Internal helpers                                                            */
/* -------------------------------------------------------------------------- */
static void print_ip(const char *tag, const ip_addr_t *ip) {
    printf("[%s] %s\r\n", tag, ipaddr_ntoa(ip));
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
        xEventGroupClearBits(gNetEvents, EVT_DHCP_BOUND | EVT_MQTT_CONN);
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

static void mqtt_incoming_publish_cb(void *arg, const char *topic, u32_t tot_len) {
    (void)arg;
    gCmdLen = 0;
    snprintf(gCmdTopic, sizeof gCmdTopic, "%s", topic);
    gCmdState = mbw_parse_topic(&gConfig, topic, &gCmd);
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
    (void)arg;
    if (result == ERR_OK) printf("[MQTT] Subscribed to commands: %s/+/+/+/set\r\n", gConfig.mqtt_topic_prefix);
    else { printf("[MQTT] Subscribe failed (%d), retrying\r\n", result); gSubPending = true; }
}

/* QoS 1: the broker keeps commands for us across short TCP drops. */
static void subscribe_commands(void) {
    static char filter[TELEM_TOPIC_MAX];
    snprintf(filter, sizeof filter, "%s/+/+/+/set", gConfig.mqtt_topic_prefix);
    gSubPending = mqtt_subscribe(gMqtt, filter, 1, mqtt_sub_cb, NULL) != ERR_OK;
}

/* -------------------------------------------------------------------------- */
/* Telemetry publishing — everything here runs in the tcpip thread            */
/* -------------------------------------------------------------------------- */
static void mqtt_pub_cb(void *arg, err_t result);
static struct tcpip_callback_msg *gPublishMsg;   /* preallocated: posting it never mallocs */

static char gStatusTopic[TELEM_TOPIC_MAX];       /* <prefix>/status: LWT + "online" */

static int publish_value(uint8_t line, uint8_t reg, const char *topic,
                         const char *payload, uint16_t len, void *arg) {
    (void)arg;
    err_t e = mqtt_publish(gMqtt, topic, payload, len, gConfig.mqtt_qos,
                           gConfig.mqtt_retain, mqtt_pub_cb,
                           (void *)(uintptr_t)(((unsigned)line << 8) | reg));
    return e == ERR_OK ? 0 : -1;   /* ERR_MEM: no request slot / ring buffer space yet */
}

static void publish_pending(void) {
    if (gMqtt && mqtt_client_is_connected(gMqtt))
        (void)telem_publish_pending(publish_value, NULL);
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
    if (gSubPending && gMqtt && mqtt_client_is_connected(gMqtt)) subscribe_commands();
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
        xEventGroupSetBits(gNetEvents, EVT_MQTT_CONN);
        /* Availability for openHAB; the broker publishes "offline" (LWT) if we vanish.
         * First request after connect: a slot is always free. */
        mqtt_publish(client, gStatusTopic, "online", 6, 1, 1, mqtt_pub_cb, (void *)UINTPTR_MAX);
        telem_mark_all_dirty();             /* the broker may have missed anything sent before */
        publish_pending();
    } else {
        printf("[MQTT] Disconnected (status %d)\r\n", status);
        xEventGroupClearBits(gNetEvents, EVT_MQTT_CONN);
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

    /* ---- Generate MQTT client ID from MAC ---- */
    snprintf(gMqttClientId, sizeof(gMqttClientId),
             "stm32-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    /* ---- TFTP server: DHCP option 66, now explicitly requested via the PRL
     * (see dhcp_discover_request_options[] in dhcp.c) and confirmed to work
     * on this network, else compile-time default.
     *
     * A BOOTP siaddr fallback (LWIP_DHCP_BOOTP_FILE) was tried here but
     * disabled again — see the comment in lwipopts.h. ---- */
    ip_addr_t tftp_server;
    char tftp_server_str[16];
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
            if (!ipaddr_aton(DEFAULT_TFTP_SERVER_IP, &tftp_server)) {
                printf("[NET] No valid TFTP server from opt66 or DEFAULT_TFTP_SERVER_IP\r\n");
                NVIC_SystemReset();
            }
            src = DEFAULT_TFTP_SERVER_IP;
            printf("[NET] TFTP server (default): %s\r\n", src);
        }
    }
    strncpy(tftp_server_str, src, sizeof(tftp_server_str) - 1u);
    tftp_server_str[sizeof(tftp_server_str) - 1u] = '\0';

    /* ---- Fetch config via TFTP, retry up to TFTP_MAX_RETRIES times ---- */
    /* CCM: no DMA into it (tftp_client copies). The FreeRTOS heap has only
     * ~1 KB left at this point, so it cannot lend these 2 KB. */
    static uint8_t cfg_buf[CONFIG_FILE_MAX] CCM_BSS;
    int cfg_len = 0;
    for (uint8_t attempt = 0; attempt < TFTP_MAX_RETRIES; attempt++) {
        HAL_IWDG_Refresh(&hiwdg);
        printf("[NET] TFTP fetch %s from %s (attempt %u/%u)\r\n",
               cfg_filename, tftp_server_str,
               (unsigned)(attempt + 1u), (unsigned)TFTP_MAX_RETRIES);

        cfg_len = tftp_client_fetch(&tftp_server, cfg_filename,
                                    cfg_buf, CONFIG_FILE_MAX,
                                    TFTP_FETCH_TIMEOUT_MS);
        if (cfg_len > 0) break;
        if (cfg_len == TFTP_ERR_TOO_LARGE) {
            printf("[NET] Config file %s is over %u bytes: shorten it (comments, "
                   "spaces), resetting\r\n", cfg_filename, (unsigned)CONFIG_FILE_MAX);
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
    if (config_parse((const char *)cfg_buf, (uint16_t)cfg_len, &gConfig) != 0) {
        printf("[NET] Config parse failed, resetting\r\n");
        NVIC_SystemReset();
    }
    printf("[NET] Config %d B, %u slave lines; heap free %u B (lowest %u B)\r\n",
           cfg_len, (unsigned)gConfig.slave_count, (unsigned)xPortGetFreeHeapSize(),
           (unsigned)xPortGetMinimumEverFreeHeapSize());

    /* Fallback for missing topic prefix: use device MAC */
    if (gConfig.mqtt_topic_prefix[0] == '\0') {
        snprintf(gConfig.mqtt_topic_prefix, sizeof(gConfig.mqtt_topic_prefix),
                 "stm32/%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    /* ---- Start Modbus polling task ---- */
    telem_init(&gConfig);
    gPublishMsg = tcpip_callbackmsg_new(do_publish_pending, NULL);
    if (gPublishMsg == NULL) {
        printf("[NET] tcpip_callbackmsg_new failed, resetting\r\n");
        NVIC_SystemReset();
    }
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
        EventBits_t bits = xEventGroupGetBits(gNetEvents);
        bool mqtt_connected = (bits & EVT_MQTT_CONN) != 0;

        /* New Modbus values: publish them. PUBACKs keep the pipeline going on
         * their own (mqtt_pub_cb); this covers values that arrive while idle.
         * If the message is still queued, trycallback just fails: harmless. */
        if (mqtt_connected && (telem_has_pending() || gSubPending))
            (void)tcpip_callbackmsg_trycallback(gPublishMsg);

        /* Reconnect if link is up but MQTT is disconnected */
        if (!netif_is_link_up(&gnetif)) {
            xEventGroupClearBits(gNetEvents, EVT_MQTT_CONN);
        } else if (!mqtt_connected) {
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
