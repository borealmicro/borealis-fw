#include "lux_sensor_fw.h"
#include "lux_sensor_hw.h"
#include <esp_log.h>
#include <esp_timer.h>

static const char *TAG = "lux_sensor";

// VEML7700 registers (16-bit, LSB-first on the wire).
#define VEML7700_REG_ALS_CONF   0x00
#define VEML7700_REG_ALS        0x04

// ALS_CONF_0 = 0x0000 selects: ALS_GAIN x1, ALS_IT 100ms, ALS_PERS 1,
// interrupt disabled, ALS_SD = 0 (powered on). See VEML7700 datasheet
// "ALS_CONF_0" register table.
#define VEML7700_CONF_GAIN1_IT100MS_ON  0x0000

// Counts-to-lux resolution for gain x1 / IT 100ms (datasheet "Resolution and
// Dynamic Range" table). This is the *uncorrected* value for an open sensor;
// the enclosure's diffuser will attenuate real readings below this, but
// since the value only drives a relative auto-brightness curve (not a
// calibrated lux meter), that offset doesn't matter — verify/recalibrate
// here first if absolute lux accuracy is ever needed.
#define VEML7700_LUX_PER_COUNT  0.0576f

// Poll at ~2x the integration time so each read sees a fresh conversion.
#define POLL_INTERVAL_MS  250

// Light smoothing to knock down single-sample ADC noise — kept fast
// (settles to ~90% of a step change in ~4 samples, 1s) since auto_brightness
// now owns the real "is this a stable, lasting change" debounce on top of
// this. A slower alpha here would just add latency underneath that debounce
// without doing anything the debounce doesn't already do better.
#define LUX_EMA_ALPHA  0.5f

static bool            s_present = false;
static bool            s_read_failing = false; // log transitions only, not every poll
static float           s_lux_smoothed = 0.0f;
static esp_timer_handle_t s_poll_timer = NULL;

static void poll_timer_cb(void *arg)
{
    (void)arg;
    uint16_t raw;
    esp_err_t err = lux_sensor_hw_read_reg(VEML7700_REG_ALS, &raw);
    if (err != ESP_OK) {
        if (!s_read_failing) ESP_LOGW(TAG, "ALS read failed: %s", esp_err_to_name(err));
        s_read_failing = true;
        return;
    }
    if (s_read_failing) ESP_LOGI(TAG, "ALS reads recovered");
    s_read_failing = false;

    float lux = (float)raw * VEML7700_LUX_PER_COUNT;
    // 32-bit-aligned float store; single writer (this timer callback), safe
    // to read from other tasks without a lock on this single-core target —
    // same reasoning the scene engine uses for its power/brightness flags.
    s_lux_smoothed = s_lux_smoothed + LUX_EMA_ALPHA * (lux - s_lux_smoothed);
    ESP_LOGD(TAG, "raw=%u lux=%.2f smoothed=%.2f", raw, lux, s_lux_smoothed);
}

esp_err_t lux_sensor_init(void)
{
    esp_err_t err = lux_sensor_hw_init();
    if (err != ESP_OK) {
        s_present = false;
        return err;
    }

    err = lux_sensor_hw_write_reg(VEML7700_REG_ALS_CONF, VEML7700_CONF_GAIN1_IT100MS_ON);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure VEML7700: %s", esp_err_to_name(err));
        return err;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = poll_timer_cb,
        .name     = "lux_poll",
    };
    err = esp_timer_create(&timer_args, &s_poll_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_create failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_timer_start_periodic(s_poll_timer, POLL_INTERVAL_MS * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_start_periodic failed: %s", esp_err_to_name(err));
        return err;
    }

    s_present = true;
    ESP_LOGI(TAG, "VEML7700 initialized, polling every %d ms", POLL_INTERVAL_MS);
    return ESP_OK;
}

float lux_sensor_get_lux(void)
{
    return s_present ? s_lux_smoothed : 0.0f;
}

bool lux_sensor_is_present(void)
{
    return s_present;
}
