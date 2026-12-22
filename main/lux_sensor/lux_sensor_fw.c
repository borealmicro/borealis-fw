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

// A little over the integration time, so each read sees a fresh conversion.
#define POLL_INTERVAL_MS  125

// The reading is the median of the last 1.9 s. A lasting change shows after
// about 1 s, whichever way it goes, and anything shorter (someone walking
// past, a flash) never does.
#define MEDIAN_SAMPLES  15

static bool            s_present = false;
static bool            s_read_failing = false; // log transitions only, not every poll
static uint16_t        s_samples[MEDIAN_SAMPLES]; // the newest, in a ring
static uint32_t        s_sample_count = 0;        // ever taken
static float           s_lux = 0.0f;
static esp_timer_handle_t s_poll_timer = NULL;

static uint16_t median(void)
{
    uint16_t sorted[MEDIAN_SAMPLES];
    int n = s_sample_count < MEDIAN_SAMPLES ? (int)s_sample_count : MEDIAN_SAMPLES;
    for (int i = 0; i < n; i++) {
        int j = i;
        for (; j > 0 && sorted[j - 1] > s_samples[i]; j--) sorted[j] = sorted[j - 1];
        sorted[j] = s_samples[i];
    }
    return sorted[n / 2];
}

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

    s_samples[s_sample_count++ % MEDIAN_SAMPLES] = raw;
    // An aligned float has one writer, this callback, and needs no lock.
    s_lux = (float)median() * VEML7700_LUX_PER_COUNT;
    ESP_LOGD(TAG, "raw=%u lux=%.2f", raw, s_lux);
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
    return s_present ? s_lux : 0.0f;
}

bool lux_sensor_is_present(void)
{
    return s_present;
}
