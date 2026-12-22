#include <esp_err.h>
#include <esp_log.h>
#include <nvs_flash.h>

#include <esp_matter.h>
#include <esp_matter_console.h>
#include <esp_matter_ota.h>

#include <app/server/CommissioningWindowManager.h>
#include <app/server/Server.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/internal/BLEManager.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_wifi.h>

#include "app_priv.h"
#include "common_macros.h"
#include "nanoleaf_fw.h"
#include "borealis_ctrl.h"
#include "device_name.h"
#include "wifi_setup.h"
#include "status_display.h"
#include "scene_engine.h"
#include "lux_sensor_fw.h"
#include "auto_brightness.h"
#include "audio_engine_fw.h"

static const char *TAG = "app_main";
uint16_t light_endpoint_id = 0;

using namespace esp_matter;
using namespace esp_matter::attribute;
using namespace esp_matter::endpoint;
using namespace chip::app::Clusters;

constexpr auto k_timeout_seconds = 300;

// --------------------------------------------------------------------------
// Setup feedback for Matter commissioning
//
// Shown only on a factory-reset light (no fabric, no Wi-Fi): a light set up
// from the Borealis app also opens a commissioning window at every boot, and
// shouldn't breathe blue each time. Commissioning closes the window as soon
// as the PASE session is up, so the display ends only once the window has
// been closed with no fail-safe armed for a while — not at the first close.
// --------------------------------------------------------------------------

#define MATTER_SETUP_CHECK_S     2
#define MATTER_SETUP_IDLE_CHECKS 5

static bool s_matter_setup     = false;
static int  s_matter_idle_checks = 0;

static void matter_setup_check(chip::System::Layer *, void *) {
    if (!s_matter_setup) return;
    chip::Server &server = chip::Server::GetInstance();
    bool busy = server.GetCommissioningWindowManager().IsCommissioningWindowOpen() ||
                server.GetFailSafeContext().IsFailSafeArmed();
    s_matter_idle_checks = busy ? 0 : s_matter_idle_checks + 1;
    if (s_matter_idle_checks >= MATTER_SETUP_IDLE_CHECKS) {
        s_matter_setup = false;
        status_display_set_setup(STATUS_SETUP_NONE);
        return;
    }
    chip::DeviceLayer::SystemLayer().StartTimer(chip::System::Clock::Seconds32(MATTER_SETUP_CHECK_S),
                                                matter_setup_check, nullptr);
}

static void matter_setup_begin_if_factory_new(void) {
    if (s_matter_setup) return;
    if (chip::Server::GetInstance().GetFabricTable().FabricCount() != 0 ||
        chip::DeviceLayer::ConnectivityMgr().IsWiFiStationProvisioned()) {
        return;
    }
    s_matter_setup = true;
    s_matter_idle_checks = 0;
    status_display_set_setup(STATUS_SETUP_MATTER);
    chip::DeviceLayer::SystemLayer().StartTimer(chip::System::Clock::Seconds32(MATTER_SETUP_CHECK_S),
                                                matter_setup_check, nullptr);
}

// --------------------------------------------------------------------------
// Releasing Bluetooth once nothing can use it
//
// CONFIG_USE_BLE_ONLY_FOR_COMMISSIONING frees the BLE stack (~30 KB of heap)
// only once the light has a Matter fabric. A light set up from the Borealis
// app is on Wi-Fi with no fabric, so it kept BLE for good, leaving too little
// heap for audio scenes (the mic stayed off and the panels stayed dim) or,
// when the mic did start, for the network (the REST API stopped answering).
//
// Once the light is on Wi-Fi it doesn't need BLE to be paired: it advertises
// its commissioning window on the network (_matterc._udp), and the setup QR
// code in the README lists both BLE and on-network discovery. So BLE is
// released as soon as Wi-Fi is up. A factory-new light being commissioned
// over BLE also joins Wi-Fi part-way through, so wait until no fail-safe is
// armed and no BLE connection is open, for a while, before releasing it;
// once commissioning finishes it has a fabric and esp-matter frees BLE.
// --------------------------------------------------------------------------

static uint8_t s_ble_idle_checks = 0;
static bool    s_ble_check_running = false;

static void ble_release_check(chip::System::Layer *, void *) {
    chip::Server &server = chip::Server::GetInstance();
    bool busy = server.GetFailSafeContext().IsFailSafeArmed() ||
                chip::DeviceLayer::ConnectivityMgr().NumBLEConnections() > 0;
    s_ble_idle_checks = busy ? 0 : s_ble_idle_checks + 1;
    if (s_ble_idle_checks < MATTER_SETUP_IDLE_CHECKS) {
        chip::DeviceLayer::SystemLayer().StartTimer(chip::System::Clock::Seconds32(MATTER_SETUP_CHECK_S),
                                                    ble_release_check, nullptr);
        return;
    }
    s_ble_check_running = false;
    // With a fabric, esp-matter has already released it.
    if (server.GetFabricTable().FabricCount() == 0 &&
        chip::DeviceLayer::ConnectivityMgr().IsWiFiStationProvisioned()) {
        ESP_LOGI(TAG, "On Wi-Fi with no fabric; releasing BLE (pairing continues over Wi-Fi)");
        chip::DeviceLayer::Internal::BLEMgr().Shutdown(); // idempotent
    }
}

// The mic holds off at boot until Wi-Fi is up and BLE is gone (see
// audio_engine_set_boot_ready()).
static bool s_ip_up    = false;
static bool s_ble_gone = false;

static void boot_ready_check(void) {
    if (s_ip_up && s_ble_gone) audio_engine_set_boot_ready();
}

static void ble_release_when_idle(void) {
    if (s_ble_check_running) return;
    s_ble_check_running = true;
    s_ble_idle_checks = 0;
    chip::DeviceLayer::SystemLayer().StartTimer(chip::System::Clock::Seconds32(MATTER_SETUP_CHECK_S),
                                                ble_release_check, nullptr);
}

// --------------------------------------------------------------------------
// Wi-Fi state for the status LED
// --------------------------------------------------------------------------

static void wifi_state_cb(void *arg, esp_event_base_t base, int32_t id, void *data) {
    status_display_set_wifi_connected(base == IP_EVENT && id == IP_EVENT_STA_GOT_IP);
}

static void wifi_state_watch(void) {
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_state_cb, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wifi_state_cb, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_state_cb, NULL);

    // In case the address arrived before the handlers were registered.
    esp_netif_ip_info_t ip = {};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
        status_display_set_wifi_connected(true);
    }
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg) {
    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::kInterfaceIpAddressChanged:
        ESP_LOGI(TAG, "Interface IP Address changed");
        borealis_ctrl_start();
        s_ip_up = true;
        boot_ready_check();
        ble_release_when_idle();
        break;

    case chip::DeviceLayer::DeviceEventType::kCommissioningComplete:
        ESP_LOGI(TAG, "Commissioning complete");
        if (s_matter_setup) {
            s_matter_setup = false;
            status_display_setup_succeeded(3000);
        }
        break;

    case chip::DeviceLayer::DeviceEventType::kFailSafeTimerExpired:
        ESP_LOGI(TAG, "Commissioning failed, fail safe timer expired");
        if (s_matter_setup) status_display_setup_failed();
        break;

    case chip::DeviceLayer::DeviceEventType::kCommissioningSessionStarted:
        ESP_LOGI(TAG, "Commissioning session started");
        break;

    case chip::DeviceLayer::DeviceEventType::kCommissioningSessionStopped:
        ESP_LOGI(TAG, "Commissioning session stopped");
        break;

    case chip::DeviceLayer::DeviceEventType::kCommissioningWindowOpened:
        ESP_LOGI(TAG, "Commissioning window opened");
        matter_setup_begin_if_factory_new();
        break;

    case chip::DeviceLayer::DeviceEventType::kCommissioningWindowClosed:
        ESP_LOGI(TAG, "Commissioning window closed");
        break;

    case chip::DeviceLayer::DeviceEventType::kFabricRemoved: {
        ESP_LOGI(TAG, "Fabric removed successfully");
        if (chip::Server::GetInstance().GetFabricTable().FabricCount() == 0) {
            chip::CommissioningWindowManager &commissionMgr =
                chip::Server::GetInstance().GetCommissioningWindowManager();
            constexpr auto kTimeoutSeconds =
                chip::System::Clock::Seconds16(k_timeout_seconds);
            if (!commissionMgr.IsCommissioningWindowOpen()) {
                CHIP_ERROR err = commissionMgr.OpenBasicCommissioningWindow(
                    kTimeoutSeconds,
                    chip::CommissioningWindowAdvertisement::kDnssdOnly);
                if (err != CHIP_NO_ERROR) {
                    ESP_LOGE(TAG,
                             "Failed to open commissioning window, err:%" CHIP_ERROR_FORMAT,
                             err.Format());
                }
            }
        }
        break;
    }

    case chip::DeviceLayer::DeviceEventType::kFabricWillBeRemoved:
        ESP_LOGI(TAG, "Fabric will be removed");
        break;

    case chip::DeviceLayer::DeviceEventType::kFabricUpdated:
        ESP_LOGI(TAG, "Fabric is updated");
        break;

    case chip::DeviceLayer::DeviceEventType::kFabricCommitted:
        ESP_LOGI(TAG, "Fabric is committed");
        break;

    case chip::DeviceLayer::DeviceEventType::kBLEDeinitialized:
        ESP_LOGI(TAG, "BLE deinitialized and memory reclaimed");
        s_ble_gone = true;
        boot_ready_check();
        break;

    default:
        break;
    }
}

static esp_err_t app_identification_cb(identification::callback_type_t type,
                                        uint16_t endpoint_id, uint8_t effect_id,
                                        uint8_t effect_variant, void *priv_data) {
    ESP_LOGI(TAG, "Identification callback: type: %u, effect: %u, variant: %u",
             type, effect_id, effect_variant);
    return ESP_OK;
}

static esp_err_t app_attribute_update_cb(attribute::callback_type_t type,
                                          uint16_t endpoint_id, uint32_t cluster_id,
                                          uint32_t attribute_id,
                                          esp_matter_attr_val_t *val, void *priv_data) {
    esp_err_t err = ESP_OK;
    if (type == PRE_UPDATE) {
        app_driver_handle_t driver_handle = (app_driver_handle_t)priv_data;
        err = app_driver_attribute_update(driver_handle, endpoint_id, cluster_id,
                                          attribute_id, val);
    }
    return err;
}

static void matter_init(app_driver_handle_t light_handle) {
    node::config_t node_config;
    node_t *node = node::create(&node_config, app_attribute_update_cb,
                                app_identification_cb);
    ABORT_APP_ON_FAILURE(node != nullptr,
                         ESP_LOGE(TAG, "Failed to create Matter node"));

    extended_color_light::config_t light_config;
    light_config.on_off.on_off = DEFAULT_POWER;
    light_config.on_off_lighting.start_up_on_off = nullptr;
    light_config.level_control.current_level = DEFAULT_BRIGHTNESS;
    light_config.level_control.on_level = nullptr;
    light_config.level_control_lighting.start_up_current_level = nullptr;
    light_config.color_control.color_mode =
        (uint8_t)ColorControl::ColorMode::kCurrentHueAndCurrentSaturation;
    light_config.color_control.enhanced_color_mode =
        (uint8_t)ColorControl::ColorMode::kCurrentHueAndCurrentSaturation;

    endpoint_t *endpoint = extended_color_light::create(
        node, &light_config, ENDPOINT_FLAG_NONE, light_handle);
    ABORT_APP_ON_FAILURE(endpoint != nullptr,
                         ESP_LOGE(TAG, "Failed to create extended color light endpoint"));

    light_endpoint_id = endpoint::get_id(endpoint);
    ESP_LOGI(TAG, "Light created with endpoint_id %d", light_endpoint_id);

    // extended_color_light only enables CT by default; add HS so Apple Home
    // shows the full colour wheel instead of a temperature-only palette.
    esp_matter::cluster::color_control::feature::hue_saturation::config_t hs_config;
    hs_config.current_hue = DEFAULT_HUE;
    hs_config.current_saturation = DEFAULT_SATURATION;
    cluster_t *color_ctrl = esp_matter::cluster::get(endpoint, ColorControl::Id);
    ABORT_APP_ON_FAILURE(
        esp_matter::cluster::color_control::feature::hue_saturation::add(
            color_ctrl, &hs_config) == ESP_OK,
        ESP_LOGE(TAG, "Failed to add hue/saturation feature"));

    attribute::set_deferred_persistence(attribute::get(
        light_endpoint_id, LevelControl::Id,
        LevelControl::Attributes::CurrentLevel::Id));
    attribute::set_deferred_persistence(attribute::get(
        light_endpoint_id, ColorControl::Id,
        ColorControl::Attributes::ColorTemperatureMireds::Id));
}

extern "C" void app_main() {

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // Unusable as it is, so nothing would be saved; start it afresh. This
        // also clears Matter fabrics and Wi-Fi, which couldn't be read anyway.
        ESP_LOGW(TAG, "NVS unusable (%s), erasing it", esp_err_to_name(nvs_err));
        nvs_err = nvs_flash_erase();
        if (nvs_err == ESP_OK) nvs_err = nvs_flash_init();
    }
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed (%s): settings won't be saved", esp_err_to_name(nvs_err));
    }
    device_name_init();

    app_driver_handle_t light_handle = app_driver_light_init();
    app_driver_button_init();

    if (nanoleaf_init() != ESP_OK)
        ESP_LOGW(TAG, "Nanoleaf init failed (UART), continuing without tile support");

    // Wi-Fi setup over Bluetooth runs instead of Matter on this boot, then
    // restarts (see wifi_setup.h).
    if (wifi_setup_take_request()) {
        wifi_setup_run();
    }

    if (lux_sensor_init() != ESP_OK)
        ESP_LOGW(TAG, "Lux sensor init failed, continuing without ambient light sensing");

    // Allocates nothing: the audio task only exists while an audio scene has
    // the mic on, so it can't eat into the heap Matter commissioning needs.
    if (audio_engine_init() != ESP_OK)
        ESP_LOGW(TAG, "Audio engine init failed, continuing without audio-reactive scenes");

    // Scene engine manages Matter color/brightness state independently of tiles.
    if (scene_engine_init() != ESP_OK)
        ESP_LOGW(TAG, "Scene engine init failed");

    // Auto-brightness bridges the lux sensor into scene engine brightness;
    // needs the scene engine's notify mechanism, so init after it.
    if (auto_brightness_init() != ESP_OK)
        ESP_LOGW(TAG, "Auto-brightness init failed");

    matter_init(light_handle);

    esp_err_t err = esp_matter::start(app_event_cb);
    ABORT_APP_ON_FAILURE(err == ESP_OK,
                         ESP_LOGE(TAG, "Failed to start Matter, err:%d", err));

    wifi_state_watch();
    app_driver_light_set_defaults(light_endpoint_id);
    if (auto_brightness_start() != ESP_OK)
        ESP_LOGW(TAG, "Auto-brightness start failed");
    app_driver_sync_device_name();
}
