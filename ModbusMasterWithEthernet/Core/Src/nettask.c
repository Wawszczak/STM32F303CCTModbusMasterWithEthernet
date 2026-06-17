/*
 * nettask.c
 *
 *  Created on: Dec 26, 2025
 *      Author: stanislaw.wawszczak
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
#include "netif/ethernet.h"
#include "lwip/prot/ethernet.h"
#include "lwip/etharp.h"
#include "lwip/timeouts.h"

#include "ethernetif_ksz8851.h"   // your KSZ8851 <-> LwIP glue (prototypes below)
#include "stm32f3xx_hal.h"
#include <string.h>
#include <stdio.h>

// ---------------- Configuration ----------------
#define NET_TASK_STACK          (1024U)
#define NET_TASK_PRIO           (tskIDLE_PRIORITY + 3)

#define MQTT_HEARTBEAT_PERIOD_MS  5000
#define MQTT_QOS                   1

// Provide broker either as hostname or dotted-IP string.
// If both are set, hostname wins (DNS). Fill in with your values.
static const char *MQTT_BROKER_HOST = "broker.hivemq.com";  // example; replace
static const char *MQTT_BROKER_IP   = "18.195.64.39";       // optional fallback
static const u16_t  MQTT_BROKER_PORT = 1883;                // 8883 for TLS
static const char *MQTT_CLIENT_ID    = "stm32f303";
static const char *MQTT_USERNAME     = NULL;                // or "user"
static const char *MQTT_PASSWORD     = NULL;                // or "pass"
static const char *MQTT_SUB_TOPIC    = "demo/stm32f303/sub";
static const char *MQTT_PUB_TOPIC    = "demo/stm32f303/heartbeat";

// If you need TLS later: enable ALTCP + mbedTLS in lwipopts.h and switch to altcp TLS layer.

// ---------------- State & handles ----------------
static struct netif gnetif;
static EventGroupHandle_t gNetEvents;

#define EVT_NETIF_UP     (1U << 0)
#define EVT_DHCP_BOUND   (1U << 1)
#define EVT_MQTT_CONN    (1U << 2)

static mqtt_client_t *gMqtt = NULL;
static ip_addr_t      gBrokerIp;

struct PubMsg {
	const char *topic;
	char       *data;
	u16_t       len;
} PubMsg;

static void print_ip(const char *tag, const ip_addr_t *ip) {
	printf("[%s] %s\n", tag, ipaddr_ntoa(ip));
}

// ---------------- Link & status callbacks ----------------
static void link_status_cb(struct netif *netif) {
	if (netif_is_link_up(netif)) {
		printf("[NET] Link UP\n");
		netif_set_up(netif);
	} else {
		printf("[NET] Link DOWN\n");
		netif_set_down(netif);
		xEventGroupClearBits(gNetEvents, EVT_DHCP_BOUND | EVT_MQTT_CONN);
	}
}

static void status_cb(struct netif *netif) {
	if (!ip4_addr_isany_val(*netif_ip4_addr(netif))) {
		print_ip("IP", netif_ip_addr4(netif));
		print_ip("MASK", netif_ip_netmask4(netif));
		print_ip("GW", netif_ip_gw4(netif));
		xEventGroupSetBits(gNetEvents, EVT_DHCP_BOUND);
	}
}

// ---------------- MQTT incoming data ----------------
static void mqtt_incoming_data_cb(void *arg, const u8_t *data, u16_t len, u8_t flags) {
	(void)arg; (void)flags;
	printf("[MQTT] RX %u bytes: ", len);
	for (u16_t i = 0; i < len; ++i) putchar(data[i]);
	putchar('\n');
}

static void mqtt_incoming_publish_cb(void *arg, const char *topic, u32_t tot_len) {
	(void)arg;
	printf("[MQTT] PUBLISH on <%s>, len=%lu\n", topic, (unsigned long)tot_len);
}

// ---------------- MQTT subscription & publish callbacks ----------------
static void mqtt_sub_cb(void *arg, err_t result) {
	(void)arg;
	printf("[MQTT] SUB result: %d\n", result);
}

static void mqtt_pub_cb(void *arg, err_t result) {
	(void)arg;
	printf("[MQTT] PUB result: %d\n", result);
}

// ---------------- MQTT connection callback ----------------
static void mqtt_conn_cb(mqtt_client_t *client, void *arg, mqtt_connection_status_t status) {
	(void)arg;
	if (status == MQTT_CONNECT_ACCEPTED) {
		printf("[MQTT] Connected\n");
		xEventGroupSetBits(gNetEvents, EVT_MQTT_CONN);

		mqtt_set_inpub_callback(client, mqtt_incoming_publish_cb, mqtt_incoming_data_cb, NULL);

		// Subscribe
		err_t e = mqtt_subscribe(client, MQTT_SUB_TOPIC, MQTT_QOS, mqtt_sub_cb, NULL);
		printf("[MQTT] subscribe(%s) -> %d\n", MQTT_SUB_TOPIC, e);
	} else {
		printf("[MQTT] Connection failed: %d\n", status);
		xEventGroupClearBits(gNetEvents, EVT_MQTT_CONN);
	}
}

// ---------------- Resolve broker (DNS or literal IP) ----------------
static err_t resolve_broker(ip_addr_t *out) {
	if (MQTT_BROKER_IP && ipaddr_aton(MQTT_BROKER_IP, out)) {
		print_ip("IP(broker)", out);
		return ERR_OK;
	}
	return ERR_ARG;
}

// ---------------- Start MQTT (must run in tcpip thread context) ----------------
static void do_mqtt_connect(void *ctx) {
	(void)ctx;
	if (gMqtt == NULL) gMqtt = mqtt_client_new();
	if (gMqtt == NULL) {
		printf("[MQTT] client_new failed\n");
		return;
	}

	struct mqtt_connect_client_info_t ci;
	memset(&ci, 0, sizeof(ci));
	ci.client_id   = MQTT_CLIENT_ID;
	ci.keep_alive  = 60;
	ci.client_user = MQTT_USERNAME;
	ci.client_pass = MQTT_PASSWORD;

	err_t e = mqtt_client_connect(gMqtt, &gBrokerIp, MQTT_BROKER_PORT, mqtt_conn_cb, NULL, &ci);
	printf("[MQTT] connect -> %d\n", e);
}

static void do_mqtt_publish(void *ctx) {
	PubMsg *p = (PubMsg*)ctx;
	if (gMqtt) {
		mqtt_publish(gMqtt, p->topic,
				p->data, p->len,
				MQTT_QOS, 0, mqtt_pub_cb, NULL);
	}
	vPortFree(p->data);
	vPortFree(p);
}

// ---------------- Net task ----------------
static void NetTask(void *arg) {
	(void)arg;
	gNetEvents = xEventGroupCreate();

	tcpip_init(NULL, NULL);

	// Add KSZ8851 netif
	ip4_addr_t ipaddr = IP4_ADDR_ANY4, netmask = IP4_ADDR_ANY4, gw = IP4_ADDR_ANY4;
	netif_add(&gnetif, &ipaddr, &netmask, &gw, NULL, ethernetif_ksz8851_init, tcpip_input);
	netif_set_default(&gnetif);
	netif_set_link_callback(&gnetif, link_status_cb);
	netif_set_status_callback(&gnetif, status_cb);

	// Bring interface up and start DHCP
	netif_set_up(&gnetif);
	dhcp_start(&gnetif);
	printf("[NET] DHCP started...\n");

	// Wait for DHCP bound
	EventBits_t bits;
	do {
		bits = xEventGroupWaitBits(gNetEvents, EVT_DHCP_BOUND, pdFALSE, pdFALSE, pdMS_TO_TICKS(50));
		sys_check_timeouts(); // drive lwIP timers from our task
	} while ((bits & EVT_DHCP_BOUND) == 0);

	printf("[NET] DHCP bound.\n");
	print_ip("IP", netif_ip_addr4(&gnetif));
	print_ip("GW", netif_ip_gw4(&gnetif));

	// Resolve broker
	if (resolve_broker(&gBrokerIp) != ERR_OK) {
		printf("[MQTT] Broker resolve failed\n");
		// keep going; we’ll retry later
	} else {
		// Initiate connect on LwIP (tcpip) thread
		tcpip_callback(do_mqtt_connect, NULL);
	}

	TickType_t last = xTaskGetTickCount();
	for (;;) {
		// Periodic heartbeat publish if connected
		if ((xEventGroupGetBits(gNetEvents) & EVT_MQTT_CONN) != 0) {
			char payload[64];
			ip_addr_t myip = *netif_ip_addr4(&gnetif);
			snprintf(payload, sizeof(payload), "{\"ip\":\"%s\",\"uptime_ms\":%lu}",
					ipaddr_ntoa(&myip), (unsigned long)xTaskGetTickCount());

			// Publish must run in tcpip thread; schedule via callback
			PubMsg *pub = pvPortMalloc(sizeof(PubMsg));
			if (pub) {
				pub->topic = MQTT_PUB_TOPIC;
				pub->len   = (u16_t)strlen(payload);
				pub->data  = pvPortMalloc(pub->len);
				if (pub->data) {
					memcpy(pub->data, payload, pub->len);
					tcpip_callback_with_block(do_mqtt_publish, pub, 0);
				} else {
					vPortFree(pub);
				}
			}
		}

		// Reconnect logic if link/IP/MQTT dropped
		if (!netif_is_link_up(&gnetif)) {
			xEventGroupClearBits(gNetEvents, EVT_MQTT_CONN);
		} else if ((xEventGroupGetBits(gNetEvents) & EVT_DHCP_BOUND) == 0) {
			// If DHCP lost, restart it
			dhcp_start(&gnetif);
		} else if ((xEventGroupGetBits(gNetEvents) & EVT_MQTT_CONN) == 0) {
			if (!ip_addr_isany(&gBrokerIp)) {
				tcpip_callback(do_mqtt_connect, NULL);
			}
		}

		vTaskDelayUntil(&last, pdMS_TO_TICKS(MQTT_HEARTBEAT_PERIOD_MS));
		sys_check_timeouts();
	}
}

// -------------- Public API to create the task --------------
void NetTask_Start(void) {
	xTaskCreate(NetTask, "net", NET_TASK_STACK, NULL, NET_TASK_PRIO, NULL);
}


