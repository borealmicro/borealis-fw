#include "wifi_setup.h"
#include "device_name.h"
#include "status_display.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <wifi_provisioning/manager.h>
#include <wifi_provisioning/scheme_ble.h>

static const char *TAG = "wifi_setup";

// Shares the namespace factory reset clears with the device name.
#define NVS_NAMESPACE "borealis"
#define NVS_KEY_SETUP "setup_mode"

#define SETUP_TIMEOUT_MS      (10 * 60 * 1000)
#define RESTART_AFTER_END_MS  1500

// -------------------------------------------------------------------------
// Request flag
// -------------------------------------------------------------------------

bool wifi_setup_take_request(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return false;
    uint8_t requested = 0;
    bool found = nvs_get_u8(h, NVS_KEY_SETUP, &requested) == ESP_OK;
    if (found) {
        nvs_erase_key(h, NVS_KEY_SETUP);
        nvs_commit(h);
    }
    nvs_close(h);
    return found && requested;
}

void wifi_setup_request_and_restart(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY_SETUP, 1);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Restarting into Wi-Fi setup mode");
    esp_restart();
}

static volatile bool s_done;

// -------------------------------------------------------------------------
// Provisioning
// -------------------------------------------------------------------------

static void prov_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base != WIFI_PROV_EVENT) return;
    switch (id) {
        case WIFI_PROV_START:
            ESP_LOGI(TAG, "Waiting for the app");
            break;
        case WIFI_PROV_CRED_RECV: {
            const wifi_sta_config_t *cfg = (const wifi_sta_config_t *)data;
            ESP_LOGI(TAG, "Received credentials for '%s'", (const char *)cfg->ssid);
            break;
        }
        case WIFI_PROV_CRED_FAIL: {
            const wifi_prov_sta_fail_reason_t *reason = (const wifi_prov_sta_fail_reason_t *)data;
            ESP_LOGW(TAG, "Couldn't join: %s",
                     *reason == WIFI_PROV_STA_AUTH_ERROR ? "wrong password" : "network not found");
            status_display_setup_failed();
            // Let the app send corrected credentials over the same session.
            wifi_prov_mgr_reset_sm_state_on_failure();
            break;
        }
        case WIFI_PROV_CRED_SUCCESS:
            ESP_LOGI(TAG, "Joined the network");
            status_display_setup_succeeded(0);
            break;
        case WIFI_PROV_END:
            // The app has read the result; the service has stopped.
            s_done = true;
            break;
        default:
            break;
    }
}

void wifi_setup_run(void)
{
    ESP_LOGI(TAG, "Wi-Fi setup mode");

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, prov_event_handler, NULL));

    wifi_prov_mgr_config_t prov_cfg = {
        .scheme               = wifi_prov_scheme_ble,
        .scheme_event_handler = WIFI_PROV_EVENT_HANDLER_NONE,
    };
    ESP_ERROR_CHECK(wifi_prov_mgr_init(prov_cfg));

    // The service UUID Espressif's provisioning apps and libraries look for.
    static uint8_t service_uuid[] = {
        0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
        0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02,
    };
    wifi_prov_scheme_ble_set_service_uuid(service_uuid);

    // "Borealis XXXX": the default device name, so the app can match the
    // light it set up to the one that then appears on the network.
    const char *id = device_id_get();
    char service_name[16];
    snprintf(service_name, sizeof(service_name), "Borealis %c%c%c%c",
             toupper((unsigned char)id[8]), toupper((unsigned char)id[9]),
             toupper((unsigned char)id[10]), toupper((unsigned char)id[11]));

    // Security 1: the session is encrypted (X25519 + AES-CTR) so the Wi-Fi
    // password isn't sent in the clear. No proof of possession — the
    // double-click and the ten-minute window limit who can set the light up.
    ESP_ERROR_CHECK(wifi_prov_mgr_start_provisioning(WIFI_PROV_SECURITY_1, NULL, service_name, NULL));
    ESP_LOGI(TAG, "Advertising as '%s'", service_name);

    status_display_set_setup(STATUS_SETUP_APP);

    int64_t deadline_us = esp_timer_get_time() + SETUP_TIMEOUT_MS * 1000LL;
    while (!s_done && esp_timer_get_time() < deadline_us) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (!s_done) ESP_LOGW(TAG, "No network set up in time");

    // Give the green confirmation a moment, then start normally — on the new
    // network if setup succeeded, else back to Matter commissioning.
    vTaskDelay(pdMS_TO_TICKS(RESTART_AFTER_END_MS));
    esp_restart();
}
