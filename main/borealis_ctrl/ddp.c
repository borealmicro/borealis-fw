// DDP receiver: pixel data from xLights, LedFx and other DDP senders goes to
// the scene engine's realtime mode, one RGB pixel per panel. See docs/ddp.md.

#include "ddp.h"
#include "ddp_packet.h"
#include "borealis_ctrl.h"
#include <scene_engine.h>
#include <nanoleaf_fw.h>
#include <board.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "borealis_ddp";

#define TASK_STACK      BOARD_STACK(4096)
#define TASK_PRIORITY   5
#define RX_BUF_LEN      (DDP_HEADER_LEN + DDP_TIMECODE_LEN + DDP_MAX_DATA_LEN)
#define TX_BUF_LEN      256
// recvfrom() wakes at least this often, to restore Wi-Fi power saving once
// a stream ends.
#define RX_TIMEOUT_MS   500

// Receive buffer and the frame being assembled, in pixel order.
static uint8_t s_rx[RX_BUF_LEN];
static uint8_t s_frame[NANOLEAF_MAX_TILES * 3];
// Whether this stream's sender marks the end of a frame with the push flag.
// Until it does, every packet is shown as it arrives.
static bool     s_seen_push = false;
static uint32_t s_last_data_ms = 0;
static bool     s_have_data = false;

// Wi-Fi modem sleep can hold received packets for a beacon interval, so it's
// off while streaming and restored after.
static bool          s_ps_lowered = false;
static wifi_ps_type_t s_ps_saved = WIFI_PS_MIN_MODEM;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// ---------------------------------------------------------------------------
// Packets
// ---------------------------------------------------------------------------

static void handle_query(int sock, const ddp_packet_t *p,
                         const struct sockaddr *from, socklen_t from_len)
{
    char json[192];
    if (p->id == DDP_ID_STATUS) {
        snprintf(json, sizeof(json),
                 "{\"status\":{\"man\":\"Boreal Micro\",\"mod\":\"%s\",\"ver\":\"%s\"}}",
                 BOREALIS_CTRL_MODEL, BOREALIS_CTRL_FIRMWARE_VER);
    } else {
        // xLights sizes the output as (ts + 1) * l * 3 channels.
        snprintf(json, sizeof(json),
                 "{\"config\":{\"ports\":[{\"port\":\"1\",\"ts\":\"0\",\"l\":\"%u\"}]}}",
                 (unsigned)nanoleaf_get_network()->count);
    }

    uint8_t tx[TX_BUF_LEN];
    size_t len = ddp_build_reply(p->id, json, tx, sizeof(tx));
    if (len > 0) sendto(sock, tx, len, 0, from, from_len);
}

// Say why a sender's packets don't show, at most once every few seconds.
static void log_ignored(const uint8_t *pkt, int n)
{
    static uint32_t last_ms = 0;
    uint32_t now = now_ms();
    if (n < DDP_HEADER_LEN || (last_ms != 0 && now - last_ms < 5000)) return;
    last_ms = now;
    ESP_LOGW(TAG, "Ignored a packet: %d bytes, flags %02x, type %02x, id %u, length %u",
             n, pkt[0], pkt[2], pkt[3], (unsigned)(pkt[8] << 8 | pkt[9]));
}

static void handle_data(const ddp_packet_t *p)
{
    uint32_t now = now_ms();
    // A new stream: start from a black frame, and learn again whether the
    // sender uses push.
    if (!s_have_data || now - s_last_data_ms > SCENE_REALTIME_TIMEOUT_MS) {
        memset(s_frame, 0, sizeof(s_frame));
        s_seen_push = false;
        ESP_LOGI(TAG, "Stream started: %u bytes at %u%s", (unsigned)p->len,
                 (unsigned)p->offset, p->rgbw ? ", RGBW" : "");
    }
    s_have_data    = true;
    s_last_data_ms = now;

    size_t pixels = nanoleaf_get_network()->count;
    if (pixels > NANOLEAF_MAX_TILES) pixels = NANOLEAF_MAX_TILES;
    ddp_apply(p, s_frame, pixels);

    if (p->push) s_seen_push = true;
    if (p->push || !s_seen_push) {
        scene_engine_realtime_frame(s_frame, pixels);
    } else {
        scene_engine_realtime_keepalive();
    }
}

static void update_power_save(void)
{
    bool active = scene_engine_realtime_active();
    if (active && !s_ps_lowered) {
        if (esp_wifi_get_ps(&s_ps_saved) != ESP_OK) s_ps_saved = WIFI_PS_MIN_MODEM;
        if (s_ps_saved != WIFI_PS_NONE) esp_wifi_set_ps(WIFI_PS_NONE);
        s_ps_lowered = true;
    } else if (!active && s_ps_lowered) {
        if (s_ps_saved != WIFI_PS_NONE) esp_wifi_set_ps(s_ps_saved);
        s_ps_lowered = false;
    }
}

static void ddp_task(void *arg)
{
    (void)arg;

    // One socket for IPv4 and IPv6: apps that find the controller by mDNS,
    // such as iLightShow, may stream to its IPv6 address.
    int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }

    int v6_only = 0;
    setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, &v6_only, sizeof(v6_only));

    struct sockaddr_in6 bind_addr = {
        .sin6_family = AF_INET6,
        .sin6_addr   = IN6ADDR_ANY_INIT, // also receives xLights' broadcast sync
        .sin6_port   = htons(DDP_PORT),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "bind() failed: errno %d", errno);
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = { .tv_sec = 0, .tv_usec = RX_TIMEOUT_MS * 1000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ESP_LOGI(TAG, "Listening for DDP on UDP port %d", DDP_PORT);

    while (true) {
        struct sockaddr_storage from = {0};
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, s_rx, sizeof(s_rx), 0, (struct sockaddr *)&from, &from_len);

        if (n > 0) {
            ddp_packet_t p;
            switch (ddp_parse(s_rx, (size_t)n, &p)) {
            case DDP_PACKET_DATA:  handle_data(&p); break;
            case DDP_PACKET_QUERY: handle_query(sock, &p, (struct sockaddr *)&from, from_len); break;
            default: log_ignored(s_rx, n); break;
            }
        }

        update_power_save();
    }
}

esp_err_t ddp_start(void)
{
    BaseType_t ret = xTaskCreate(ddp_task, "borealis_ddp", TASK_STACK, NULL, TASK_PRIORITY, NULL);
    return (ret == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
