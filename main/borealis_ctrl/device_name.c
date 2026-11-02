#include "device_name.h"
#include <esp_log.h>
#include <esp_mac.h>
#include <nvs.h>
#include <stdio.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "device_name";

#define NVS_NAMESPACE "borealis"
#define NVS_KEY_NAME  "dev_name"

static char              s_name[DEVICE_NAME_MAX + 1];
static char              s_default[DEVICE_NAME_MAX + 1];
static char              s_id[13];
static SemaphoreHandle_t s_lock;

static device_name_listener_t s_listeners[DEVICE_NAME_MAX_LISTENERS];
static uint8_t                s_listener_count = 0;

void device_name_init(void)
{
    s_lock = xSemaphoreCreateMutex();

    // Last two MAC bytes tell several lights apart until they're renamed.
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_default, sizeof(s_default), "Borealis %02X%02X", mac[4], mac[5]);
    snprintf(s_id, sizeof(s_id), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    strlcpy(s_name, s_default, sizeof(s_name));

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_name);
        if (nvs_get_str(h, NVS_KEY_NAME, s_name, &len) != ESP_OK || s_name[0] == '\0') {
            strlcpy(s_name, s_default, sizeof(s_name));
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Device name: %s", s_name);
}

const char *device_id_get(void)
{
    return s_id;
}

void device_name_get(char *out, size_t out_len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(out, s_name, out_len);
    xSemaphoreGive(s_lock);
}

bool device_name_is_default(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool is_default = strcmp(s_name, s_default) == 0;
    xSemaphoreGive(s_lock);
    return is_default;
}

esp_err_t device_name_set(const char *name)
{
    // Trim surrounding spaces; reject control characters (they'd break the
    // mDNS instance name and most UIs).
    while (*name == ' ') name++;
    size_t len = strlen(name);
    while (len > 0 && name[len - 1] == ' ') len--;
    if (len > DEVICE_NAME_MAX) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)name[i] < 0x20 || name[i] == 0x7F) return ESP_ERR_INVALID_ARG;
    }

    char next[DEVICE_NAME_MAX + 1];
    if (len == 0) {
        strlcpy(next, s_default, sizeof(next));
    } else {
        memcpy(next, name, len);
        next[len] = '\0';
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = strcmp(next, s_name) != 0;
    if (changed) strlcpy(s_name, next, sizeof(s_name));
    xSemaphoreGive(s_lock);
    if (!changed) return ESP_OK;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        // The default isn't stored, so a later default (e.g. a new MAC) wins.
        err = len == 0 ? nvs_erase_key(h, NVS_KEY_NAME) : nvs_set_str(h, NVS_KEY_NAME, next);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "Saving name failed: %s", esp_err_to_name(err));

    ESP_LOGI(TAG, "Device name: %s", next);
    for (uint8_t i = 0; i < s_listener_count; i++) s_listeners[i](next);
    return ESP_OK;
}

void device_name_add_listener(device_name_listener_t cb)
{
    if (cb == NULL || s_listener_count >= DEVICE_NAME_MAX_LISTENERS) return;
    s_listeners[s_listener_count++] = cb;
}
