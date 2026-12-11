#include <esp_log.h>
#include <stdlib.h>
#include <string.h>
#include <cmath>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/timers.h>

#include <button_gpio.h>
#include <esp_matter.h>
#include <iot_button.h>
#include <nvs.h>
#include <app/server/Server.h>
#include <platform/CHIPDeviceLayer.h>

#include "app_priv.h"
#include "scene_engine.h"
#include "device_name.h"
#include "wifi_setup.h"
#include "status_display.h"
#include "board.h"

using namespace chip::app::Clusters;
using namespace esp_matter;

static const char *TAG = "app_driver";
extern uint16_t light_endpoint_id;

#define BUTTON_GPIO         BOARD_USER_BUTTON
#define BUTTON_ACTIVE_LEVEL 0
#define LED_GPIO            BOARD_LED_STAT

// --------------------------------------------------------------------------
// Light state — tracks the current Matter attribute values so that any
// individual color attribute callback can compute and push the full RGB.
// --------------------------------------------------------------------------

typedef enum { COLOR_MODE_HSV = 0, COLOR_MODE_CT } color_mode_t;

typedef struct {
    uint8_t      hue;         // Matter scale 0-254
    uint8_t      saturation;  // Matter scale 0-254
    uint8_t      brightness;  // LevelControl scale 1-254
    bool         power;
    color_mode_t color_mode;
    uint16_t     color_temp;  // mireds
} light_state_t;

static light_state_t s_state = {
    .hue        = DEFAULT_HUE,
    .saturation = DEFAULT_SATURATION,
    .brightness = DEFAULT_BRIGHTNESS,
    .power      = DEFAULT_POWER,
    .color_mode = COLOR_MODE_HSV
};

// --------------------------------------------------------------------------
// Color conversion helpers
// --------------------------------------------------------------------------

static void hsv_to_rgb(uint8_t h_matter, uint8_t s_matter,
                        uint8_t *r, uint8_t *g, uint8_t *b)
{
    float h = h_matter * 360.0f / 254.0f;
    float s = s_matter / 254.0f;

    float c = s;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = 1.0f - c;

    float rr, gg, bb;
    if      (h < 60.0f)  { rr = c; gg = x; bb = 0; }
    else if (h < 120.0f) { rr = x; gg = c; bb = 0; }
    else if (h < 180.0f) { rr = 0; gg = c; bb = x; }
    else if (h < 240.0f) { rr = 0; gg = x; bb = c; }
    else if (h < 300.0f) { rr = x; gg = 0; bb = c; }
    else                 { rr = c; gg = 0; bb = x; }

    *r = (uint8_t)((rr + m) * 255.0f);
    *g = (uint8_t)((gg + m) * 255.0f);
    *b = (uint8_t)((bb + m) * 255.0f);
}

// Inverse of hsv_to_rgb — used to mirror direct-colour changes that originate
// outside Matter (HTTP API, scenes) back into the ColorControl
// hue/saturation attributes.
static void rgb_to_hsv(uint8_t r, uint8_t g, uint8_t b,
                        uint8_t *h_matter, uint8_t *s_matter)
{
    float rf = r / 255.0f, gf = g / 255.0f, bf = b / 255.0f;
    float cmax  = fmaxf(rf, fmaxf(gf, bf));
    float cmin  = fminf(rf, fminf(gf, bf));
    float delta = cmax - cmin;

    float h = 0.0f;
    if (delta > 0.0f) {
        if      (cmax == rf) h = 60.0f * fmodf((gf - bf) / delta, 6.0f);
        else if (cmax == gf) h = 60.0f * (((bf - rf) / delta) + 2.0f);
        else                 h = 60.0f * (((rf - gf) / delta) + 4.0f);
        if (h < 0.0f) h += 360.0f;
    }

    float s = (cmax > 0.0f) ? (delta / cmax) : 0.0f;

    *h_matter = (uint8_t)(h * 254.0f / 360.0f + 0.5f);
    *s_matter = (uint8_t)(s * 254.0f + 0.5f);
}

// Tanner Helland blackbody approximation — matches the colour Apple Home displays.
static void color_temp_to_rgb(uint16_t mireds, uint8_t *r, uint8_t *g, uint8_t *b)
{
    float k    = 1000000.0f / mireds;
    float temp = k / 100.0f;

    auto clamp = [](float v) -> uint8_t {
        return (uint8_t)(v < 0.0f ? 0.0f : v > 255.0f ? 255.0f : v);
    };

    float rf = (temp <= 66.0f) ? 255.0f
             : 329.698727446f * powf(temp - 60.0f, -0.1332047592f);

    float gf = (temp <= 66.0f) ? 99.4708025861f * logf(temp) - 161.1195681661f
             : 288.1221695283f * powf(temp - 60.0f, -0.0755148492f);

    float bf = (temp >= 66.0f) ? 255.0f
             : (temp <= 19.0f) ? 0.0f
             : 138.5177312231f * logf(temp - 10.0f) - 305.0447927307f;

    *r = clamp(rf);
    *g = clamp(gf);
    *b = clamp(bf);
}

// Matter LevelControl levels run 1-254 — 255 is how a null CurrentLevel is
// stored — while the scene engine's brightness runs 0-255. Mirroring 255
// (100% from the app) into CurrentLevel unconverted makes it null, after
// which Apple Home's brightness and on/off commands stop working. The two
// conversions round-trip exactly for every level.
static uint8_t level_to_brightness(uint8_t level)
{
    return (uint8_t)(((uint16_t)level * 255 + 127) / 254);
}

static uint8_t brightness_to_level(uint8_t brightness)
{
    uint8_t level = (uint8_t)(((uint16_t)brightness * 254 + 127) / 255);
    return level < 1 ? 1 : level;
}

// RGB last pushed to the scene engine by push_matter_color(). Used by
// app_driver_sync_from_scene_engine() to tell apart Matter-originated colour
// changes (echoed straight back, ignore) from changes made elsewhere — HTTP
// API, scenes — which must be mirrored into Matter attributes.
static uint8_t s_last_pushed_r, s_last_pushed_g, s_last_pushed_b;
static bool    s_have_last_pushed = false;

// Compute the current RGB from s_state and push it to the scene engine as
// a static color scene. Called whenever a color or color-temperature
// attribute changes.
static void push_matter_color(void)
{
    uint8_t r, g, b;
    if (s_state.color_mode == COLOR_MODE_HSV) {
        hsv_to_rgb(s_state.hue, s_state.saturation, &r, &g, &b);
    } else {
        color_temp_to_rgb(s_state.color_temp, &r, &g, &b);
    }
    s_last_pushed_r = r;
    s_last_pushed_g = g;
    s_last_pushed_b = b;
    s_have_last_pushed = true;
    scene_engine_set_color(r, g, b);
}

// --------------------------------------------------------------------------
// Scene-engine → Matter sync
//
// Mirrors state changes that originate outside Matter (HTTP API,
// scenes starting and stopping) back into the Matter attribute store so
// that subscribed controllers (Apple Home, Google Home) see the change. Power
// and level go through attribute::update() — the same mechanism
// app_driver_button_toggle_cb uses — and colour through report_color_attr().
//
// Loop avoidance: changes that originated FROM Matter already match s_state
// (set by app_driver_light_set_* before calling into the scene engine) or
// match the last RGB this driver pushed via push_matter_color(), so they are
// recognised and skipped here rather than echoed back.
// --------------------------------------------------------------------------

// Store and report a ColorControl attribute without running the attribute
// callback. attribute::update() would call app_driver_light_set_hue() /
// _saturation(), which re-derive RGB from hue and saturation at full value
// and push that back to the tiles, replacing the colour that was just set
// (and losing its exact value to the round trip).
static void report_color_attr(uint32_t attribute_id, uint8_t value)
{
    attribute_t *attribute = attribute::get(light_endpoint_id, ColorControl::Id, attribute_id);
    if (attribute == NULL) return;
    esp_matter_attr_val_t val = esp_matter_invalid(NULL);
    attribute::get_val(attribute, &val);
    if (val.val.u8 == value) return;
    val.val.u8 = value;
    attribute::report(light_endpoint_id, ColorControl::Id, attribute_id, &val);
}

static void app_driver_sync_from_scene_engine(void)
{
    // Notifications arrive on the HTTP, timer and Matter tasks, and the
    // Matter attribute callbacks write s_state too. The CHIP stack lock
    // serialises them (it is already held when this runs on the Matter task).
    esp_matter::lock::status_t lock = esp_matter::lock::chip_stack_lock(portMAX_DELAY);

    bool power = scene_engine_get_power();
    if (power != s_state.power) {
        s_state.power = power;
        attribute_t *attribute = attribute::get(light_endpoint_id, OnOff::Id,
                                                 OnOff::Attributes::OnOff::Id);
        esp_matter_attr_val_t val = esp_matter_invalid(NULL);
        attribute::get_val(attribute, &val);
        val.val.b = power;
        attribute::update(light_endpoint_id, OnOff::Id,
                          OnOff::Attributes::OnOff::Id, &val);
    }

    uint8_t level = brightness_to_level(scene_engine_get_brightness());
    if (level != s_state.brightness) {
        s_state.brightness = level;
        attribute_t *attribute = attribute::get(light_endpoint_id, LevelControl::Id,
                                                 LevelControl::Attributes::CurrentLevel::Id);
        esp_matter_attr_val_t val = esp_matter_invalid(NULL);
        attribute::get_val(attribute, &val);
        val.val.u8 = level;
        attribute::update(light_endpoint_id, LevelControl::Id,
                          LevelControl::Attributes::CurrentLevel::Id, &val);
    }

    // While a scene runs, controllers get its most vivid palette colour
    // rather than the stored direct colour, which isn't on the tiles.
    uint8_t r, g, b;
    scene_engine_get_display_color(&r, &g, &b);
    bool color_changed = !s_have_last_pushed ||
                         r != s_last_pushed_r ||
                         g != s_last_pushed_g ||
                         b != s_last_pushed_b;
    if (color_changed) {
        uint8_t hue, saturation;
        rgb_to_hsv(r, g, b, &hue, &saturation);

        s_state.hue        = hue;
        s_state.saturation = saturation;
        s_state.color_mode = COLOR_MODE_HSV;
        s_last_pushed_r = r;
        s_last_pushed_g = g;
        s_last_pushed_b = b;
        s_have_last_pushed = true;

        report_color_attr(ColorControl::Attributes::CurrentHue::Id, hue);
        report_color_attr(ColorControl::Attributes::CurrentSaturation::Id, saturation);
        // Controllers show whichever colour the mode names, so a colour set
        // after a colour temperature must switch the mode or Apple Home keeps
        // showing the old temperature.
        report_color_attr(ColorControl::Attributes::ColorMode::Id,
                          (uint8_t)ColorControl::ColorMode::kCurrentHueAndCurrentSaturation);
        report_color_attr(ColorControl::Attributes::EnhancedColorMode::Id,
                          (uint8_t)ColorControl::ColorMode::kCurrentHueAndCurrentSaturation);
    }

    if (lock == esp_matter::lock::SUCCESS) esp_matter::lock::chip_stack_unlock();
}

// --------------------------------------------------------------------------
// Attribute setters
// --------------------------------------------------------------------------

static esp_err_t app_driver_light_set_power(void *handle,
                                             esp_matter_attr_val_t *val) {
    s_state.power = val->val.b;
    ESP_LOGI(TAG, "Power: %s", s_state.power ? "on" : "off");
    status_display_set_power(s_state.power);
    scene_engine_set_power(s_state.power);
    return ESP_OK;
}

static esp_err_t app_driver_light_set_brightness(void *handle,
                                                  esp_matter_attr_val_t *val) {
    // A null level (stored as 255) carries no brightness; keep the current one.
    if (val->val.u8 == 255) return ESP_OK;
    s_state.brightness = val->val.u8;
    // Brightness 0 and 127 share a level with a neighbour, so the level the
    // sync below mirrors for them converts back to 1 and 128. Leave the
    // scene engine alone when it is already at this level: pushing the echo
    // would change its brightness, and auto-brightness would take that as a
    // manual override and switch itself off.
    if (brightness_to_level(scene_engine_get_brightness()) == s_state.brightness) return ESP_OK;
    ESP_LOGI(TAG, "Brightness: %d", s_state.brightness);
    scene_engine_set_brightness(level_to_brightness(s_state.brightness));
    return ESP_OK;
}

static esp_err_t app_driver_light_set_hue(void *handle,
                                           esp_matter_attr_val_t *val) {
    s_state.hue = val->val.u8;
    s_state.color_mode = COLOR_MODE_HSV;
    ESP_LOGI(TAG, "Hue: %d", s_state.hue);
    push_matter_color();
    return ESP_OK;
}

static esp_err_t app_driver_light_set_saturation(void *handle,
                                                  esp_matter_attr_val_t *val) {
    s_state.saturation = val->val.u8;
    s_state.color_mode = COLOR_MODE_HSV;
    ESP_LOGI(TAG, "Saturation: %d", s_state.saturation);
    push_matter_color();
    return ESP_OK;
}

static esp_err_t app_driver_light_set_temperature(void *handle,
                                                   esp_matter_attr_val_t *val) {
    s_state.color_temp = val->val.u16;
    s_state.color_mode = COLOR_MODE_CT;
    ESP_LOGI(TAG, "Color temp: %d mireds", s_state.color_temp);
    push_matter_color();
    return ESP_OK;
}

// --------------------------------------------------------------------------
// Device name <-> Basic Information NodeLabel
//
// The name lives in device_name (shared with the HTTP API and mDNS); NodeLabel
// mirrors it so Matter controllers can read it, and a controller writing
// NodeLabel renames the light.
// --------------------------------------------------------------------------

// Set while a controller's NodeLabel write is being applied: the attribute
// is about to take the new value itself, so the listener mustn't write it
// again from inside its own write.
static bool s_applying_node_label = false;

static void set_node_label(const char *name)
{
    if (s_applying_node_label) return;
    char buf[DEVICE_NAME_MAX + 1];
    strlcpy(buf, name, sizeof(buf));
    esp_matter_attr_val_t val = esp_matter_char_str(buf, (uint16_t)strlen(buf));
    attribute::update(0, BasicInformation::Id, BasicInformation::Attributes::NodeLabel::Id, &val);
}

static esp_err_t app_driver_node_label_written(esp_matter_attr_val_t *val)
{
    // An empty label carries no name; keep the current one.
    if (val->val.a.b == NULL || val->val.a.s == 0) return ESP_OK;

    char name[DEVICE_NAME_MAX + 1];
    size_t len = val->val.a.s < DEVICE_NAME_MAX ? val->val.a.s : DEVICE_NAME_MAX;
    memcpy(name, val->val.a.b, len);
    name[len] = '\0';

    s_applying_node_label = true;
    esp_err_t err = device_name_set(name);
    s_applying_node_label = false;
    if (err != ESP_OK) ESP_LOGW(TAG, "Ignoring NodeLabel '%s': not a valid name", name);
    return ESP_OK;
}

void app_driver_sync_device_name(void)
{
    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));
    set_node_label(name);
    device_name_add_listener(set_node_label);
}

// --------------------------------------------------------------------------
// Button
//
// Click: toggle power (ignored during setup). Double-click during setup:
// switch between Matter setup (the default) and app setup. Hold 10 s:
// factory reset on release.
// --------------------------------------------------------------------------

#define FACTORY_RESET_HOLD_MS 10000

// False in Wi-Fi setup mode, where Matter isn't started: the button then
// only does factory reset, which skips Matter's part (a light in setup mode
// has no fabrics or network to clear).
static bool s_matter_started = false;

// Every NVS namespace the app keeps settings in; factory reset erases them
// along with Matter's data (fabrics, Wi-Fi) so the light starts fresh.
static const char *const k_app_nvs_namespaces[] = {
    "borealis",     // device name, setup-mode request
    "brl_scenes",   // user scenes
    "brl_autobri",  // auto-brightness enable and curve
    "brl_state",    // the colour or scene shown, restored at boot
};

static bool s_factory_reset_armed = false;

static void button_factory_reset_armed_cb(void *arg, void *data) {
    if (s_factory_reset_armed) return;
    s_factory_reset_armed = true;
    ESP_LOGI(TAG, "Factory reset armed; release the button to reset");
    status_display_set_factory_reset_armed();
}

static void button_released_cb(void *arg, void *data) {
    if (!s_factory_reset_armed) return;
    ESP_LOGI(TAG, "Factory reset");
    for (size_t i = 0; i < sizeof(k_app_nvs_namespaces) / sizeof(k_app_nvs_namespaces[0]); i++) {
        nvs_handle_t h;
        if (nvs_open(k_app_nvs_namespaces[i], NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_all(h);
            nvs_commit(h);
            nvs_close(h);
        }
    }
    if (!s_matter_started) esp_restart();
    esp_matter::factory_reset(); // restarts
}

// A light with no Matter fabric and no Wi-Fi — the state after a factory
// reset, even once Matter's commissioning window (and its setup display) has
// timed out.
static bool is_unconfigured(void) {
    if (!s_matter_started) return false;
    esp_matter::lock::status_t lock = esp_matter::lock::chip_stack_lock(portMAX_DELAY);
    bool unconfigured = chip::Server::GetInstance().GetFabricTable().FabricCount() == 0 &&
                        !chip::DeviceLayer::ConnectivityMgr().IsWiFiStationProvisioned();
    if (lock == esp_matter::lock::SUCCESS) esp_matter::lock::chip_stack_unlock();
    return unconfigured;
}

// Switching setup modes is only possible on a light that isn't set up yet,
// so a double-click can't knock a working light off its network or out of
// Apple Home.
static void button_double_click_cb(void *arg, void *data) {
    if (status_display_get_setup() == STATUS_SETUP_APP) {
        ESP_LOGI(TAG, "Leaving app setup for Matter setup");
        esp_restart(); // a normal boot of an unconfigured light is Matter setup
    }
    if (status_display_get_setup() == STATUS_SETUP_MATTER || is_unconfigured()) {
        wifi_setup_request_and_restart();
    }
    ESP_LOGI(TAG, "Double-click ignored: the light is already set up (factory reset first)");
}

static void app_driver_button_toggle_cb(void *arg, void *data) {
    if (!s_matter_started || status_display_get_setup() != STATUS_SETUP_NONE) return;
    ESP_LOGI(TAG, "Toggle button pressed");
    uint16_t endpoint_id  = light_endpoint_id;
    uint32_t cluster_id   = OnOff::Id;
    uint32_t attribute_id = OnOff::Attributes::OnOff::Id;

    attribute_t *attribute = attribute::get(endpoint_id, cluster_id, attribute_id);
    esp_matter_attr_val_t val = esp_matter_invalid(NULL);
    attribute::get_val(attribute, &val);
    val.val.b = !val.val.b;
    attribute::update(endpoint_id, cluster_id, attribute_id, &val);
}

// --------------------------------------------------------------------------
// Public driver API
// --------------------------------------------------------------------------

esp_err_t app_driver_attribute_update(app_driver_handle_t driver_handle,
                                       uint16_t endpoint_id, uint32_t cluster_id,
                                       uint32_t attribute_id,
                                       esp_matter_attr_val_t *val) {
    esp_err_t err = ESP_OK;
    if (endpoint_id == 0 && cluster_id == BasicInformation::Id &&
        attribute_id == BasicInformation::Attributes::NodeLabel::Id) {
        return app_driver_node_label_written(val);
    }
    if (endpoint_id == light_endpoint_id) {
        void *handle = driver_handle;
        if (cluster_id == OnOff::Id) {
            if (attribute_id == OnOff::Attributes::OnOff::Id) {
                err = app_driver_light_set_power(handle, val);
            }
        } else if (cluster_id == LevelControl::Id) {
            if (attribute_id == LevelControl::Attributes::CurrentLevel::Id) {
                err = app_driver_light_set_brightness(handle, val);
            }
        } else if (cluster_id == ColorControl::Id) {
            if (attribute_id == ColorControl::Attributes::CurrentHue::Id) {
                err = app_driver_light_set_hue(handle, val);
            } else if (attribute_id == ColorControl::Attributes::CurrentSaturation::Id) {
                err = app_driver_light_set_saturation(handle, val);
            } else if (attribute_id == ColorControl::Attributes::ColorTemperatureMireds::Id) {
                err = app_driver_light_set_temperature(handle, val);
            }
        }
    }
    return err;
}

esp_err_t app_driver_light_set_defaults(uint16_t endpoint_id) {
    esp_err_t err = ESP_OK;
    void *handle  = endpoint::get_priv_data(endpoint_id);
    esp_matter_attr_val_t val = esp_matter_invalid(NULL);

    // Brightness first — push before color so the initial frame is correct.
    attribute_t *attribute =
        attribute::get(endpoint_id, LevelControl::Id,
                       LevelControl::Attributes::CurrentLevel::Id);
    attribute::get_val(attribute, &val);
    err |= app_driver_light_set_brightness(handle, &val);

    // Color — the scene engine saves exactly what was shown (a scene, or an
    // RGB colour that hue/saturation can only approximate). Matter's colour
    // is the fallback for a light that hasn't saved anything yet.
    bool restored = scene_engine_restore();
    attribute = attribute::get(endpoint_id, ColorControl::Id,
                               ColorControl::Attributes::ColorMode::Id);
    attribute::get_val(attribute, &val);
    if (restored) {
        // Matter is brought in line below, once the bridge is registered.
    } else if (val.val.u8 == (uint8_t)ColorControl::ColorMode::kCurrentHueAndCurrentSaturation) {
        attribute = attribute::get(endpoint_id, ColorControl::Id,
                                   ColorControl::Attributes::CurrentHue::Id);
        attribute::get_val(attribute, &val);
        err |= app_driver_light_set_hue(handle, &val);

        attribute = attribute::get(endpoint_id, ColorControl::Id,
                                   ColorControl::Attributes::CurrentSaturation::Id);
        attribute::get_val(attribute, &val);
        err |= app_driver_light_set_saturation(handle, &val);
    } else if (val.val.u8 == (uint8_t)ColorControl::ColorMode::kColorTemperature) {
        attribute = attribute::get(endpoint_id, ColorControl::Id,
                                   ColorControl::Attributes::ColorTemperatureMireds::Id);
        attribute::get_val(attribute, &val);
        err |= app_driver_light_set_temperature(handle, &val);
    }

    // Power last — if the saved state is off, blank the tiles after the color
    // has been pushed (so the off state is applied on top of the color state).
    attribute = attribute::get(endpoint_id, OnOff::Id,
                               OnOff::Attributes::OnOff::Id);
    attribute::get_val(attribute, &val);
    err |= app_driver_light_set_power(handle, &val);

    // Only now show anything: the steps above each repaint the tiles, and
    // before them the scene engine would show its default warm white.
    scene_engine_start_output();

    // From here on, mirror state changes that originate outside Matter
    // (HTTP API, scenes) back into the Matter attribute store so
    // Apple Home / Google Home stay in sync. Registered last — s_state and
    // s_last_pushed_* now match the live Matter attributes, so the loop
    // guard in app_driver_sync_from_scene_engine() starts in the right state.
    scene_engine_add_notify_cb(app_driver_sync_from_scene_engine);
    if (restored) app_driver_sync_from_scene_engine(); // show the restored colour in Home apps
    s_matter_started = true;

    return err;
}

app_driver_handle_t app_driver_light_init() {
    status_display_init(LED_GPIO);
    status_display_set_power(DEFAULT_POWER);

    ESP_LOGI(TAG, "Light driver initialized");
    return (app_driver_handle_t)&s_state;
}

app_driver_handle_t app_driver_button_init() {
    const button_gpio_config_t btn_gpio_cfg = {
        .gpio_num    = BUTTON_GPIO,
        .active_level = BUTTON_ACTIVE_LEVEL,
    };
    button_config_t btn_cfg = {};
    btn_cfg.long_press_time = FACTORY_RESET_HOLD_MS;
    button_handle_t button_handle = NULL;
    esp_err_t err = iot_button_new_gpio_device(&btn_cfg, &btn_gpio_cfg,
                                               &button_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create button device: %s", esp_err_to_name(err));
        return NULL;
    }

    err = iot_button_register_cb(button_handle, BUTTON_SINGLE_CLICK, NULL,
                                 app_driver_button_toggle_cb, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register button callback: %s", esp_err_to_name(err));
        iot_button_delete(button_handle);
        return NULL;
    }

    iot_button_register_cb(button_handle, BUTTON_DOUBLE_CLICK, NULL,
                           button_double_click_cb, NULL);
    iot_button_register_cb(button_handle, BUTTON_LONG_PRESS_START, NULL,
                           button_factory_reset_armed_cb, NULL);
    iot_button_register_cb(button_handle, BUTTON_PRESS_UP, NULL,
                           button_released_cb, NULL);

    ESP_LOGI(TAG, "Button driver initialized on GPIO %d, active level: %d",
             BUTTON_GPIO, BUTTON_ACTIVE_LEVEL);
    return (app_driver_handle_t)button_handle;
}
