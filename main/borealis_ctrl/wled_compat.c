// WLED compatibility for apps that stream DDP only to WLED controllers, such
// as iLightShow. See wled_compat.h and docs/ddp.md.

#include "wled_compat.h"
#include "borealis_ctrl.h"
#include "device_name.h"
#include "http_api.h"
#include "wled_ws.h"
#include <nanoleaf_fw.h>
#include <scene_engine.h>
#include <scene_registry.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <mdns.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <nvs.h>
#include <sdkconfig.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "wled_compat";

#define NVS_NAMESPACE "borealis"
#define NVS_KEY       "wled_compat"

// The WLED release whose JSON API the replies follow. Clients compare it
// with the oldest release they support, so it can't be our own version.
#define WLED_VERSION  "0.15.0"
#define WLED_BUILD    2412100
// WLED's default port for its own UDP protocols. Clients expect the field,
// but nothing listens there: streams must use DDP.
#define WLED_UDP_PORT 21324

static SemaphoreHandle_t s_mdns_lock = NULL;
static bool s_enabled = false;

// ---------------------------------------------------------------------------
// Setting and mDNS
// ---------------------------------------------------------------------------

void wled_compat_init(void)
{
    s_mdns_lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v = 0;
    if (nvs_get_u8(h, NVS_KEY, &v) == ESP_OK) s_enabled = v != 0;
    nvs_close(h);
}

bool wled_compat_get_enabled(void)
{
    return s_enabled;
}

esp_err_t wled_compat_set_enabled(bool enabled)
{
    if (enabled != s_enabled) {
        nvs_handle_t h;
        esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_u8(h, NVS_KEY, enabled);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Saving setting failed: %s", esp_err_to_name(err));
            return err;
        }
        s_enabled = enabled;
        ESP_LOGI(TAG, "WLED compatibility %s", enabled ? "on" : "off");
    }
    wled_compat_update_mdns();
    wled_ws_notify(); // disconnects WebSocket clients when turned off
    return ESP_OK;
}

// The controller's IPv4 address, or 0 without one.
static uint32_t ipv4_address(void)
{
    esp_netif_ip_info_t ip = {0};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta == NULL || esp_netif_get_ip_info(sta, &ip) != ESP_OK) return 0;
    return ip.ip.addr;
}

// The service has a hostname of its own, with only an IPv4 address. Ours
// also has a link-local IPv6 address, which Matter needs but the WLED app
// can't use: it would store that one and show the controller as offline.
static esp_err_t advertise(uint32_t ip)
{
    char host[32];
    const char *id = device_id_get();
    size_t len = strlen(id);
    snprintf(host, sizeof(host), "borealis-%s", len > 6 ? id + len - 6 : id);

    if (mdns_service_exists("_wled", "_tcp", host)) {
        esp_err_t err = mdns_service_remove_for_host(NULL, "_wled", "_tcp", host);
        if (err != ESP_OK) return err;
    }
    if (ip == 0) return ESP_OK;

    mdns_ip_addr_t addr = { .addr = { .type = ESP_IPADDR_TYPE_V4, .u_addr.ip4.addr = ip } };
    esp_err_t err = mdns_hostname_exists(host) ? mdns_delegate_hostname_set_address(host, &addr)
                                               : mdns_delegate_hostname_add(host, &addr);
    if (err != ESP_OK) return err;

    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));
    mdns_txt_item_t txt[] = {{"mac", device_id_get()}};
    return mdns_service_add_for_host(name, "_wled", "_tcp", host, BOREALIS_HTTP_PORT, txt, 1);
}

static void set_advertised(uint32_t ip)
{
    static uint32_t advertised = 0; // the address, or 0 if we aren't

    xSemaphoreTake(s_mdns_lock, portMAX_DELAY);
    if (ip != advertised) {
        esp_err_t err = advertise(ip);
        advertised = ip;
        if (err != ESP_OK) {
            advertised = UINT32_MAX; // unknown: try again next time
            ESP_LOGW(TAG, "mDNS update failed: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_mdns_lock);
}

void wled_compat_update_mdns(void)
{
    set_advertised(s_enabled ? ipv4_address() : 0);
}

void wled_compat_withdraw_mdns(void)
{
    set_advertised(0);
}

void wled_compat_name_changed(void)
{
    wled_compat_update_mdns();
    wled_ws_notify();
}

// ---------------------------------------------------------------------------
// JSON API
// ---------------------------------------------------------------------------

// Scenes are WLED's effects. Effect 0 is "Solid", the direct colour; the
// scenes follow in registry order, so effect n is the nth scene.

typedef struct {
    uint32_t scene_id;
    int      effect;
    int      count;
} effect_lookup_t;

static void find_effect_cb(const scene_t *scene, void *user)
{
    effect_lookup_t *l = user;
    l->count++;
    if (scene->scene_id == l->scene_id) l->effect = l->count;
}

static void find_scene_cb(const scene_t *scene, void *user)
{
    effect_lookup_t *l = user;
    if (++l->count == l->effect) l->scene_id = scene->scene_id;
}

static int active_effect(void)
{
    effect_lookup_t l = { .scene_id = scene_engine_get_active_id() };
    if (l.scene_id != 0) scene_registry_foreach(find_effect_cb, &l);
    return l.effect;
}

// The scene that is effect n, or 0 if there isn't one.
static uint32_t effect_scene(int effect)
{
    effect_lookup_t l = { .effect = effect };
    if (effect > 0) scene_registry_foreach(find_scene_cb, &l);
    return l.scene_id;
}

// One segment covering every panel.
static cJSON *segment_json(void)
{
    int count = nanoleaf_get_network()->count;
    uint8_t rgb[3];
    scene_engine_get_display_color(&rgb[0], &rgb[1], &rgb[2]);

    cJSON *seg = cJSON_CreateObject();
    cJSON_AddNumberToObject(seg, "id",    0);
    cJSON_AddNumberToObject(seg, "start", 0);
    cJSON_AddNumberToObject(seg, "stop",  count);
    cJSON_AddNumberToObject(seg, "len",   count);
    cJSON_AddNumberToObject(seg, "grp",   1);
    cJSON_AddNumberToObject(seg, "spc",   0);
    cJSON_AddNumberToObject(seg, "of",    0);
    cJSON_AddBoolToObject  (seg, "on",    true);
    cJSON_AddBoolToObject  (seg, "frz",   false);
    cJSON_AddNumberToObject(seg, "bri",   255);
    cJSON_AddNumberToObject(seg, "cct",   127);
    cJSON *col = cJSON_AddArrayToObject(seg, "col");
    for (int i = 0; i < 3; i++) {
        cJSON *c = cJSON_CreateArray();
        for (int j = 0; j < 3; j++) {
            cJSON_AddItemToArray(c, cJSON_CreateNumber(i == 0 ? rgb[j] : 0));
        }
        cJSON_AddItemToArray(col, c);
    }
    cJSON_AddNumberToObject(seg, "lc",    1); // light capabilities: RGB only
    cJSON_AddNumberToObject(seg, "fx",    active_effect());
    cJSON_AddNumberToObject(seg, "sx",    128);
    cJSON_AddNumberToObject(seg, "ix",    128);
    cJSON_AddNumberToObject(seg, "pal",   0);
    cJSON_AddBoolToObject  (seg, "sel",   true);
    cJSON_AddBoolToObject  (seg, "rev",   false);
    cJSON_AddBoolToObject  (seg, "mi",    false);
    return seg;
}

static cJSON *state_json(void)
{
    uint8_t brightness = scene_engine_get_brightness();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject  (root, "on",         scene_engine_get_power());
    cJSON_AddNumberToObject(root, "bri",        brightness > 0 ? brightness : 1); // never 0 in WLED
    cJSON_AddNumberToObject(root, "transition", 0);
    cJSON_AddNumberToObject(root, "ps",         -1);
    cJSON_AddNumberToObject(root, "pl",         -1);
    cJSON *nl = cJSON_AddObjectToObject(root, "nl"); // nightlight
    cJSON_AddBoolToObject  (nl, "on",   false);
    cJSON_AddNumberToObject(nl, "dur",  60);
    cJSON_AddNumberToObject(nl, "mode", 1);
    cJSON_AddNumberToObject(nl, "tbri", 0);
    cJSON_AddNumberToObject(nl, "rem",  -1);
    cJSON *udpn = cJSON_AddObjectToObject(root, "udpn"); // sync between WLED devices
    cJSON_AddBoolToObject  (udpn, "send", false);
    cJSON_AddBoolToObject  (udpn, "recv", false);
    cJSON_AddNumberToObject(udpn, "sgrp", 0);
    cJSON_AddNumberToObject(udpn, "rgrp", 0);
    cJSON_AddNumberToObject(root, "lor",     0);
    cJSON_AddNumberToObject(root, "mainseg", 0);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(root, "seg"), segment_json());
    return root;
}

static cJSON *info_json(void)
{
    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));
    bool streaming = scene_engine_realtime_active();

    char ip[16] = "";
    esp_netif_ip_info_t ip_info = {0};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL && esp_netif_get_ip_info(sta, &ip_info) == ESP_OK) {
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.ip));
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "ver", WLED_VERSION);
    cJSON_AddNumberToObject(root, "vid", WLED_BUILD);

    cJSON *leds = cJSON_AddObjectToObject(root, "leds");
    cJSON_AddNumberToObject(leds, "count",  nanoleaf_get_network()->count);
    cJSON_AddNumberToObject(leds, "pwr",    0); // not measured
    cJSON_AddNumberToObject(leds, "fps",    (int)scene_engine_get_fps());
    cJSON_AddNumberToObject(leds, "maxpwr", 0);
    cJSON_AddNumberToObject(leds, "maxseg", 1);
    cJSON_AddNumberToObject(leds, "lc",     1); // light capabilities: RGB only
    cJSON_AddItemToArray(cJSON_AddArrayToObject(leds, "seglc"), cJSON_CreateNumber(1));
    cJSON_AddBoolToObject  (leds, "rgbw",   false);
    cJSON_AddNumberToObject(leds, "wv",     0);
    cJSON_AddNumberToObject(leds, "cct",    0);

    cJSON_AddBoolToObject  (root, "str",       false);
    cJSON_AddStringToObject(root, "name",      name);
    cJSON_AddNumberToObject(root, "udpport",   WLED_UDP_PORT);
    cJSON_AddBoolToObject  (root, "live",      streaming);
    cJSON_AddNumberToObject(root, "liveseg",   -1);
    cJSON_AddStringToObject(root, "lm",        streaming ? "DDP" : "");
    cJSON_AddStringToObject(root, "lip",       "");
    cJSON_AddNumberToObject(root, "ws",        wled_ws_client_count());
    cJSON_AddNumberToObject(root, "fxcount",   1 + scene_registry_count());
    cJSON_AddNumberToObject(root, "palcount",  1);
    cJSON_AddNumberToObject(root, "cpalcount", 0);

    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        // Signal in percent: -100 dBm or less is 0, -50 or more is 100.
        int signal = 2 * (ap.rssi + 100);
        if (signal < 0) signal = 0;
        if (signal > 100) signal = 100;
        cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
        cJSON_AddNumberToObject(wifi, "rssi",    ap.rssi);
        cJSON_AddNumberToObject(wifi, "signal",  signal);
        cJSON_AddNumberToObject(wifi, "channel", ap.primary);
    }
    cJSON *fs = cJSON_AddObjectToObject(root, "fs"); // no file system
    cJSON_AddNumberToObject(fs, "u",   0);
    cJSON_AddNumberToObject(fs, "t",   0);
    cJSON_AddNumberToObject(fs, "pmt", 1); // when presets last changed: never

    cJSON_AddNumberToObject(root, "ndc",      -1);
    cJSON_AddStringToObject(root, "arch",     CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(root, "core",     esp_get_idf_version());
    cJSON_AddNumberToObject(root, "freeheap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "uptime",   (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(root, "opt",      0);
    // Who it really is.
    cJSON_AddStringToObject(root, "brand",    "Boreal Micro");
    cJSON_AddStringToObject(root, "product",  BOREALIS_CTRL_MODEL_NAME);
    cJSON_AddStringToObject(root, "mac",      device_id_get());
    cJSON_AddStringToObject(root, "ip",       ip);
    return root;
}

// The settings clients check before streaming. Realtime data is always
// accepted, for every panel; nothing here can be changed.
static cJSON *cfg_json(void)
{
    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));

    cJSON *root = cJSON_CreateObject();
    cJSON *rev = cJSON_AddArrayToObject(root, "rev");
    cJSON_AddItemToArray(rev, cJSON_CreateNumber(1));
    cJSON_AddItemToArray(rev, cJSON_CreateNumber(0));
    cJSON_AddNumberToObject(root, "vid", WLED_BUILD);
    cJSON_AddStringToObject(cJSON_AddObjectToObject(root, "id"), "name", name);
    cJSON *led = cJSON_AddObjectToObject(cJSON_AddObjectToObject(root, "hw"), "led");
    cJSON_AddNumberToObject(led, "total", nanoleaf_get_network()->count);

    cJSON *live = cJSON_AddObjectToObject(cJSON_AddObjectToObject(root, "if"), "live");
    cJSON_AddBoolToObject  (live, "en",      true);  // Receive UDP realtime
    cJSON_AddBoolToObject  (live, "mso",     false); // Use main segment only
    cJSON_AddBoolToObject  (live, "rlm",     false); // Respect LED maps
    cJSON_AddNumberToObject(live, "timeout", SCENE_REALTIME_TIMEOUT_MS / 100);
    cJSON_AddBoolToObject  (live, "maxbri",  false); // Force max brightness
    cJSON_AddNumberToObject(live, "offset",  0);
    return root;
}

// The segment in a state object: "seg" is one segment or an array of them.
// Ours is number 0, which one without an id also means.
static const cJSON *find_segment(const cJSON *state)
{
    const cJSON *seg = cJSON_GetObjectItemCaseSensitive(state, "seg");
    if (cJSON_IsArray(seg)) seg = cJSON_GetArrayItem(seg, 0);
    if (!cJSON_IsObject(seg)) return NULL;
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(seg, "id");
    return id == NULL || (cJSON_IsNumber(id) && id->valueint == 0) ? seg : NULL;
}

// A colour as [r, g, b] or [r, g, b, w], or in hex as "RRGGBB" or
// "WWRRGGBB". The white channel is ignored.
static bool parse_colour(const cJSON *item, uint8_t rgb[3])
{
    if (cJSON_IsString(item)) {
        const char *hex = item->valuestring;
        size_t len = strlen(hex);
        if ((len != 6 && len != 8) || strspn(hex, "0123456789abcdefABCDEF") != len) return false;
        uint32_t v = strtoul(hex, NULL, 16);
        rgb[0] = v >> 16;
        rgb[1] = v >> 8;
        rgb[2] = v;
        return true;
    }
    if (!cJSON_IsArray(item) || cJSON_GetArraySize(item) < 3) return false;
    for (int i = 0; i < 3; i++) {
        const cJSON *c = cJSON_GetArrayItem(item, i);
        if (!cJSON_IsNumber(c) || c->valueint < 0 || c->valueint > 255) return false;
        rgb[i] = (uint8_t)c->valueint;
    }
    return true;
}

void wled_compat_apply_state(const cJSON *state)
{
    const cJSON *seg = find_segment(state);
    uint8_t rgb[3];
    bool colour = parse_colour(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(seg, "col"), 0), rgb);
    const cJSON *fx = cJSON_GetObjectItemCaseSensitive(seg, "fx");
    int effect = cJSON_IsNumber(fx) ? fx->valueint : -1;
    uint32_t scene_id = effect_scene(effect);
    // Scenes have their own colours, so a colour sent along with an effect
    // is ignored, unless that effect is already running: then only the
    // colour is new, and like any colour it stops the scene.
    if (scene_id != 0 && !(colour && scene_id == scene_engine_get_active_id())) {
        scene_engine_activate(scene_id);
    } else if (colour) {
        scene_engine_set_color(rgb[0], rgb[1], rgb[2]);
    } else if (effect == 0 && scene_engine_get_active_id() != 0) {
        scene_engine_deactivate();
    }
    const cJSON *bri = cJSON_GetObjectItemCaseSensitive(state, "bri");
    if (cJSON_IsNumber(bri) && bri->valueint >= 1 && bri->valueint <= 255) {
        scene_engine_set_brightness((uint8_t)bri->valueint);
    }
    // With one segment, turning it on or off is the same as the light.
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(state, "on");
    if (on == NULL) on = cJSON_GetObjectItemCaseSensitive(seg, "on");
    if (cJSON_IsBool(on)) {
        scene_engine_set_power(cJSON_IsTrue(on));
    } else if (cJSON_IsString(on) && strcmp(on->valuestring, "t") == 0) { // toggle
        scene_engine_set_power(!scene_engine_get_power());
    }
}

static void effect_name_cb(const scene_t *scene, void *user)
{
    cJSON_AddItemToArray(user, cJSON_CreateString(scene->name));
}

static cJSON *effects_json(void)
{
    cJSON *arr = cJSON_CreateArray();
    cJSON_AddItemToArray(arr, cJSON_CreateString("Solid"));
    scene_registry_foreach(effect_name_cb, arr);
    return arr;
}

static void effect_data_cb(const scene_t *scene, void *user)
{
    (void)scene;
    cJSON_AddItemToArray(user, cJSON_CreateString(""));
}

// The settings each effect has in WLED: none.
static cJSON *fxdata_json(void)
{
    cJSON *arr = cJSON_CreateArray();
    cJSON_AddItemToArray(arr, cJSON_CreateString(""));
    scene_registry_foreach(effect_data_cb, arr);
    return arr;
}

// A list of one name: the only palette.
static cJSON *names_json(const char *name)
{
    cJSON *arr = cJSON_CreateArray();
    cJSON_AddItemToArray(arr, cJSON_CreateString(name));
    return arr;
}

cJSON *wled_compat_get_json(const char *uri)
{
    char path[16];
    size_t len = strcspn(uri, "?");
    while (len > 1 && uri[len - 1] == '/') len--;
    if (len >= sizeof(path)) return NULL;
    memcpy(path, uri, len);
    path[len] = '\0';

    if (strcmp(path, "/json/info")  == 0) return info_json();
    if (strcmp(path, "/json/state") == 0) return state_json();
    if (strcmp(path, "/json/cfg")   == 0) return cfg_json();
    if (strcmp(path, "/json/eff") == 0 || strcmp(path, "/json/effects")  == 0) return effects_json();
    if (strcmp(path, "/json/pal") == 0 || strcmp(path, "/json/palettes") == 0) return names_json("Default");
    if (strcmp(path, "/json/fxdata") == 0) return fxdata_json();
    if (strcmp(path, "/presets.json") == 0) { // none; slot 0 is always empty
        cJSON *presets = cJSON_CreateObject();
        cJSON_AddObjectToObject(presets, "0");
        return presets;
    }

    bool all = strcmp(path, "/json") == 0;
    if (!all && strcmp(path, "/json/si") != 0) return NULL;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "state", state_json());
    cJSON_AddItemToObject(root, "info",  info_json());
    if (all) {
        cJSON_AddItemToObject(root, "effects",  effects_json());
        cJSON_AddItemToObject(root, "palettes", names_json("Default"));
    }
    return root;
}
