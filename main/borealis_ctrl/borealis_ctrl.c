#include "borealis_ctrl.h"
#include "ddp.h"
#include "http_api.h"
#include "device_name.h"
#include "wled_compat.h"
#include <mdns.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <stdbool.h>
#include <stdio.h>

static const char *TAG = "borealis_ctrl";

static bool s_servers_started  = false;
static bool s_mdns_registered  = false;

// ---------------------------------------------------------------------------
// mDNS registration
// ---------------------------------------------------------------------------

// Returns true when the service is registered.
// Called on every kInterfaceIpAddressChanged event so that it can retry if
// Matter has not yet called mdns_hostname_set() on the first IP event
// (which is typically the IPv6 link-local address, fired before Matter
// finishes setting up its own mDNS hostname).
static bool try_register_mdns(void)
{
    // The instance name is what browsers (the app, Home Assistant) show.
    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));

    // "id" lets clients recognise the light after its IP address changes;
    // "model" says which controller variant it is.
    const mdns_txt_item_t tcp_txt[] = {
        {"ver",   "1"},
        {"path",  "/api/v1"},
        {"id",    device_id_get()},
        {"model", BOREALIS_CTRL_MODEL},
    };

    esp_err_t tcp_err = mdns_service_add(
        name, "_borealis", "_tcp",
        BOREALIS_HTTP_PORT,
        (mdns_txt_item_t *)tcp_txt,
        sizeof(tcp_txt) / sizeof(tcp_txt[0])
    );

    if (tcp_err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS registration deferred (%s) — will retry", esp_err_to_name(tcp_err));
        return false;
    }

    ESP_LOGI(TAG, "mDNS: _borealis._tcp.local port %d", BOREALIS_HTTP_PORT);
    return true;
}

// Re-advertise under the new name once the services exist; before that,
// try_register_mdns() picks it up.
static void on_name_changed(const char *name)
{
    if (!s_mdns_registered) return;
    wled_compat_withdraw_mdns();
    mdns_service_instance_name_set("_borealis", "_tcp", name);
    wled_compat_name_changed();
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

esp_err_t borealis_ctrl_start(void)
{
    if (!s_servers_started) {
        s_servers_started = true;
        device_name_add_listener(on_name_changed);
        wled_compat_init();

        // The HTTP API starts even without DDP: firmware updates (and
        // confirming a just-installed update) depend on it.
        esp_err_t err = ddp_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start DDP receiver: %s", esp_err_to_name(err));
        }

        err = borealis_http_start();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HTTP API failed to start: %s (continuing)", esp_err_to_name(err));
        }
    }

    if (!s_mdns_registered) {
        s_mdns_registered = try_register_mdns();
    }
    if (s_mdns_registered) wled_compat_update_mdns();

    return ESP_OK;
}
