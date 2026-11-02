#include "borealis_ctrl.h"
#include "udp.h"
#include "http_api.h"
#include "device_name.h"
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

// Returns true when both services are registered successfully.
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
    const mdns_txt_item_t udp_txt[] = {
        {"ver",   "1"},
        {"proto", "udp"},
        {"cbor",  "1"},
        {"id",    device_id_get()},
        {"model", BOREALIS_CTRL_MODEL},
    };
    const mdns_txt_item_t tcp_txt[] = {
        {"ver",   "1"},
        {"path",  "/api/v1"},
        {"id",    device_id_get()},
        {"model", BOREALIS_CTRL_MODEL},
    };

    esp_err_t udp_err = mdns_service_add(
        name, "_borealis", "_udp",
        BOREALIS_CTRL_UDP_PORT,
        (mdns_txt_item_t *)udp_txt,
        sizeof(udp_txt) / sizeof(udp_txt[0])
    );

    esp_err_t tcp_err = mdns_service_add(
        name, "_borealis", "_tcp",
        BOREALIS_HTTP_PORT,
        (mdns_txt_item_t *)tcp_txt,
        sizeof(tcp_txt) / sizeof(tcp_txt[0])
    );

    if (udp_err != ESP_OK || tcp_err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS registration deferred (udp:%s tcp:%s) — will retry",
                 esp_err_to_name(udp_err), esp_err_to_name(tcp_err));
        return false;
    }

    ESP_LOGI(TAG, "mDNS: _borealis._udp.local port %d", BOREALIS_CTRL_UDP_PORT);
    ESP_LOGI(TAG, "mDNS: _borealis._tcp.local port %d", BOREALIS_HTTP_PORT);
    return true;
}

// Re-advertise under the new name once the services exist; before that,
// try_register_mdns() picks it up.
static void on_name_changed(const char *name)
{
    if (!s_mdns_registered) return;
    mdns_service_instance_name_set("_borealis", "_udp", name);
    mdns_service_instance_name_set("_borealis", "_tcp", name);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

esp_err_t borealis_ctrl_start(void)
{
    if (!s_servers_started) {
        s_servers_started = true;
        device_name_add_listener(on_name_changed);

        // The HTTP API starts even without UDP: firmware updates (and
        // confirming a just-installed update) depend on it.
        esp_err_t err = borealis_udp_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start UDP server: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "UDP control service started on port %d", BOREALIS_CTRL_UDP_PORT);
        }

        err = borealis_http_start();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HTTP API failed to start: %s (continuing)", esp_err_to_name(err));
        }
    }

    if (!s_mdns_registered) {
        s_mdns_registered = try_register_mdns();
    }

    return ESP_OK;
}
