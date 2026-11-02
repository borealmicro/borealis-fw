#include "auto_brightness.h"
#include "scene_engine.h"
#include "lux_sensor_fw.h"
#include <nvs.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <string.h>
#include <math.h>

static const char *TAG = "auto_brightness";

#define NVS_NAMESPACE    "brl_autobri"
#define NVS_KEY_ENABLED  "enabled"
#define NVS_KEY_CURVE    "curve"
#define NVS_KEY_CURVE_N  "curve_n"

// No visual ramp on this device's side — the tiles/light handle their own
// fade — so this only needs to sample often enough for the debounce timing
// below to be reasonably precise, not for smooth output.
#define CONTROL_LOOP_INTERVAL_MS  250

// Debounce: lux must stay within LUX_TOLERANCE_PCT of a "candidate" level for
// STABLE_DELAY_MS before that level is treated as real and used to compute a
// target. Any excursion past the tolerance restarts the clock on a new
// candidate. This is what filters out brief transients (someone walking past
// the sensor, a cloud passing) as well as providing the lag before reacting
// to a genuine change — both fall out of the same mechanism, since a
// transient shorter than STABLE_DELAY_MS never survives to be committed.
#define LUX_TOLERANCE_PCT   0.10f
#define STABLE_DELAY_MS     3500

// Once a candidate survives the stability window, only adopt it as the new
// target if it differs from the current target by at least this much —
// avoids recommitting to near-identical targets from residual sensor noise.
#define BRIGHTNESS_COMMIT_HYSTERESIS  8

// Reasonable out-of-the-box shape until the user customizes it in the app's
// curve editor: dim in a dark room, brighter as it gets light.
static const auto_brightness_point_t k_default_curve[] = {
    { 1.0f,    26  }, // ~10%
    { 50.0f,   140 }, // ~55%
    { 1000.0f, 255 }, // 100%
};
#define DEFAULT_CURVE_COUNT (sizeof(k_default_curve) / sizeof(k_default_curve[0]))

static bool    s_enabled = false;
static auto_brightness_point_t s_curve[AUTO_BRIGHTNESS_MAX_POINTS];
static uint8_t s_curve_count = 0;
static esp_timer_handle_t s_timer = NULL;

// Debounce state — see LUX_TOLERANCE_PCT/STABLE_DELAY_MS above.
static bool     s_have_candidate     = false;
static float    s_candidate_lux      = 0.0f;
static uint32_t s_candidate_since_ms = 0;

// Committed target brightness — only updated once a candidate survives the
// stability window, so brightness changes at most once per debounced event.
static uint8_t s_target_brightness = 0;
static bool    s_have_target       = false;

// Last brightness this module pushed to the scene engine — lets the notify
// callback tell "our own write echoing back" apart from "someone else
// changed it," same idiom app_driver.cpp uses for Matter sync.
static uint8_t s_last_pushed_brightness = 0;
static bool    s_have_last_pushed       = false;

static void save_enabled(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY_ENABLED, s_enabled ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static void save_curve(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY_CURVE, s_curve, sizeof(auto_brightness_point_t) * s_curve_count);
    nvs_set_u8(h, NVS_KEY_CURVE_N, s_curve_count);
    nvs_commit(h);
    nvs_close(h);
}

static void load_settings(void)
{
    memcpy(s_curve, k_default_curve, sizeof(k_default_curve));
    s_curve_count = DEFAULT_CURVE_COUNT;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return; // keep defaults

    uint8_t enabled_u8;
    if (nvs_get_u8(h, NVS_KEY_ENABLED, &enabled_u8) == ESP_OK)
        s_enabled = (enabled_u8 != 0);

    uint8_t stored_count;
    if (nvs_get_u8(h, NVS_KEY_CURVE_N, &stored_count) == ESP_OK &&
        stored_count >= 2 && stored_count <= AUTO_BRIGHTNESS_MAX_POINTS) {
        size_t expected = sizeof(auto_brightness_point_t) * stored_count;
        size_t actual   = expected;
        if (nvs_get_blob(h, NVS_KEY_CURVE, s_curve, &actual) == ESP_OK && actual == expected) {
            s_curve_count = stored_count;
        }
        // Mismatched/corrupt blob — silently keep the default curve loaded above.
    }

    nvs_close(h);
}

// Floor lux is clamped to before taking log10 — matches the app curve
// editor's chart, which starts its log-scaled X axis at 1 lux (anything at
// or below that pins to the left edge). Must stay in sync with
// AutoBrightnessCurveGeometry.luxMin in auto_brightness_curve_painter.dart.
#define LUX_INTERP_FLOOR  1.0f

// Piecewise lookup: walk to the first point whose lux >= query lux,
// interpolate from the previous point to it. Equal consecutive lux values
// (a step) resolve to the later point at/after that lux. Clamps flat beyond
// the first/last point.
//
// Interpolation happens in log10(lux) space, not raw lux: the app's curve
// editor plots lux on a log-scaled axis, so a straight line drawn between
// two points there is a straight line in (log10(lux), brightness) space. If
// this evaluated in raw lux instead, the device's actual behavior would
// silently disagree with the curve the app shows — e.g. two points at 0 and
// 1000 lux would visually promise 50% brightness at ~32 lux (the chart's
// visual midpoint) but actually only reach 50% at 500 lux.
static uint8_t interpolate_curve(float lux)
{
    if (lux <= s_curve[0].lux) return s_curve[0].brightness;

    for (uint8_t i = 1; i < s_curve_count; i++) {
        if (lux <= s_curve[i].lux) {
            float x0 = s_curve[i - 1].lux, x1 = s_curve[i].lux;
            if (x1 <= x0) return s_curve[i].brightness; // step (raw-lux equality)

            float lx  = log10f(fmaxf(lux, LUX_INTERP_FLOOR));
            float lx0 = log10f(fmaxf(x0,  LUX_INTERP_FLOOR));
            float lx1 = log10f(fmaxf(x1,  LUX_INTERP_FLOOR));
            if (lx1 <= lx0) return s_curve[i].brightness; // both floor-clamped to the same spot

            float t = (lx - lx0) / (lx1 - lx0);
            float b = s_curve[i - 1].brightness +
                      t * ((float)s_curve[i].brightness - (float)s_curve[i - 1].brightness);
            return (uint8_t)(b + 0.5f);
        }
    }
    return s_curve[s_curve_count - 1].brightness;
}

static void apply_brightness(uint8_t target)
{
    // Set before calling — scene_engine_set_brightness() synchronously fires
    // the notify callback below, which must see this as "our own write".
    s_last_pushed_brightness = target;
    s_have_last_pushed       = true;
    scene_engine_set_brightness(target);
}

static void on_scene_engine_change(void)
{
    if (!s_enabled) return;

    uint8_t current = scene_engine_get_brightness();
    if (s_have_last_pushed && current != s_last_pushed_brightness) {
        ESP_LOGI(TAG, "Manual brightness change detected (%u != %u) — disabling auto-brightness",
                 current, s_last_pushed_brightness);
        auto_brightness_set_enabled(false);
    }
}

static void control_loop_cb(void *arg)
{
    (void)arg;
    if (!s_enabled || !lux_sensor_is_present()) return;

    float    lux    = lux_sensor_get_lux();
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    // Debounce: has lux moved past tolerance of the current candidate level?
    if (!s_have_candidate) {
        s_candidate_lux      = lux;
        s_candidate_since_ms = now_ms;
        s_have_candidate     = true;
    } else {
        float ref = s_candidate_lux > 1.0f ? s_candidate_lux : 1.0f;
        if (fabsf(lux - s_candidate_lux) / ref > LUX_TOLERANCE_PCT) {
            s_candidate_lux      = lux; // new candidate — restart the clock
            s_candidate_since_ms = now_ms;
        }
    }

    // Candidate hasn't survived the stability window yet — nothing to do.
    if (now_ms - s_candidate_since_ms < STABLE_DELAY_MS) return;

    uint8_t candidate_brightness = interpolate_curve(s_candidate_lux);
    int delta = s_have_target ? (int)candidate_brightness - (int)s_target_brightness : 256;
    if (delta < 0) delta = -delta;
    if (delta < BRIGHTNESS_COMMIT_HYSTERESIS) return;

    s_target_brightness = candidate_brightness;
    s_have_target        = true;
    apply_brightness(s_target_brightness); // the light handles its own fade
}

esp_err_t auto_brightness_init(void)
{
    load_settings();

    scene_engine_add_notify_cb(on_scene_engine_change);

    const esp_timer_create_args_t timer_args = {
        .callback = control_loop_cb,
        .name     = "auto_bri",
    };
    esp_err_t err = esp_timer_create(&timer_args, &s_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_create failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_timer_start_periodic(s_timer, CONTROL_LOOP_INTERVAL_MS * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_start_periodic failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Auto-brightness initialized (enabled=%d, %u curve points)",
             s_enabled, s_curve_count);
    return ESP_OK;
}

void auto_brightness_set_enabled(bool enabled)
{
    if (enabled && !s_enabled) {
        // Fresh start — don't let a candidate/target from a previous
        // session (however long ago) apply immediately.
        s_have_candidate = false;
        s_have_target    = false;
    }
    s_enabled = enabled;
    save_enabled();
    ESP_LOGI(TAG, "Auto-brightness %s", enabled ? "enabled" : "disabled");
}

bool auto_brightness_get_enabled(void)
{
    return s_enabled;
}

esp_err_t auto_brightness_set_curve(const auto_brightness_point_t *points, uint8_t count)
{
    if (points == NULL || count < 2 || count > AUTO_BRIGHTNESS_MAX_POINTS)
        return ESP_ERR_INVALID_ARG;

    for (uint8_t i = 1; i < count; i++) {
        if (points[i].lux < points[i - 1].lux) return ESP_ERR_INVALID_ARG;
    }

    memcpy(s_curve, points, sizeof(auto_brightness_point_t) * count);
    s_curve_count = count;
    save_curve();
    ESP_LOGI(TAG, "Auto-brightness curve updated (%u points)", count);
    return ESP_OK;
}

uint8_t auto_brightness_get_curve(auto_brightness_point_t *points_out, uint8_t max_count)
{
    uint8_t n = s_curve_count < max_count ? s_curve_count : max_count;
    memcpy(points_out, s_curve, sizeof(auto_brightness_point_t) * n);
    return n;
}
