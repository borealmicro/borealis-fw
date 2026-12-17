#include "status_display.h"
#include "nanoleaf_fw.h"
#include "board.h"
#include "scene_engine.h"
#include <math.h>
#include <driver/ledc.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "status_display";

// -------------------------------------------------------------------------
// Status LED
//
// A 50 ms tick walks a one-second, 20-step pattern; bit i set means the LED
// is on during step i. "No Wi-Fi" spans two seconds, so it alternates whole
// cycles instead.
// -------------------------------------------------------------------------

#define LED_TICK_MS 50
#define LED_STEPS   20

// The LED is driven by LEDC PWM so its brightness can be set. Duty is a
// fraction of LED_DUTY_MAX; 15% duty is 15% of the drive current on average
// (perceived as somewhat more than half as bright).
#define LED_PWM_MODE    LEDC_LOW_SPEED_MODE
#define LED_PWM_TIMER   LEDC_TIMER_0
#define LED_PWM_CHANNEL LEDC_CHANNEL_0
#define LED_PWM_FREQ_HZ 5000
#define LED_PWM_RES     LEDC_TIMER_10_BIT
#define LED_DUTY_MAX    ((1u << 10) - 1)
#define LED_BRIGHTNESS_PCT 15
#define LED_DUTY_ON     (LED_DUTY_MAX * LED_BRIGHTNESS_PCT / 100)

#define PATTERN_FACTORY_RESET 0xAAAAAu  // every other step: 10 Hz
#define PATTERN_MATTER_SETUP  0x00003u  // one 100 ms flash
#define PATTERN_APP_SETUP     0x00063u  // two 100 ms flashes, then a pause
#define PATTERN_ON            0xFFFFFu

static int                    s_led_gpio = -1;
static volatile bool          s_power;
static volatile bool          s_wifi_connected;
static volatile bool          s_factory_reset_armed;
static volatile status_setup_method_t s_setup;
static uint8_t                s_step;
static uint32_t               s_cycle;

static uint32_t current_pattern(void)
{
    if (s_factory_reset_armed)           return PATTERN_FACTORY_RESET;
    if (s_setup == STATUS_SETUP_APP)     return PATTERN_APP_SETUP;
    if (s_setup == STATUS_SETUP_MATTER)  return PATTERN_MATTER_SETUP;
    if (!s_wifi_connected)               return (s_cycle & 1u) ? 0 : PATTERN_ON; // 1 s on, 1 s off
    return s_power ? PATTERN_ON : 0;
}

static void led_tick(void *arg)
{
    (void)arg;
    bool on = (current_pattern() >> s_step) & 1u;
    ledc_set_duty(LED_PWM_MODE, LED_PWM_CHANNEL, on ? LED_DUTY_ON : 0);
    ledc_update_duty(LED_PWM_MODE, LED_PWM_CHANNEL);
    if (++s_step == LED_STEPS) {
        s_step = 0;
        s_cycle++;
    }
}

void status_display_init(int led_gpio)
{
    s_led_gpio = led_gpio;
    const ledc_timer_config_t timer_cfg = {
        .speed_mode      = LED_PWM_MODE,
        .duty_resolution = LED_PWM_RES,
        .timer_num       = LED_PWM_TIMER,
        .freq_hz         = LED_PWM_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));
    const ledc_channel_config_t chan_cfg = {
        .gpio_num   = led_gpio,
        .speed_mode = LED_PWM_MODE,
        .channel    = LED_PWM_CHANNEL,
        .timer_sel  = LED_PWM_TIMER,
        .duty       = 0,
        .hpoint     = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&chan_cfg));

    const esp_timer_create_args_t args = { .callback = led_tick, .name = "status_led" };
    esp_timer_handle_t timer;
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_periodic(timer, LED_TICK_MS * 1000);
    }
}

void status_display_set_power(bool on)              { s_power = on; }
status_setup_method_t status_display_get_setup(void) { return s_setup; }
void status_display_set_wifi_connected(bool connected)
{
    if (connected != s_wifi_connected) ESP_LOGI(TAG, "Wi-Fi %s", connected ? "connected" : "not connected");
    s_wifi_connected = connected;
}
void status_display_set_factory_reset_armed(void)   { s_factory_reset_armed = true; }

// -------------------------------------------------------------------------
// Tiles during setup
// -------------------------------------------------------------------------

#define FAILED_FLASH_MS 2000

typedef enum { TILES_WAITING, TILES_SUCCEEDED, TILES_FAILED } tiles_t;

static volatile tiles_t s_tiles;
static volatile int64_t s_tiles_since_us;
static volatile int64_t s_leave_at_us;      // 0: stay
static TaskHandle_t     s_task;

static void tiles_task(void *arg)
{
    (void)arg;
    while (true) {
        if (s_setup == STATUS_SETUP_NONE) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // until setup starts again
            continue;
        }

        int64_t now_us = esp_timer_get_time();
        if (s_leave_at_us != 0 && now_us >= s_leave_at_us) {
            status_display_set_setup(STATUS_SETUP_NONE);
            continue;
        }
        tiles_t tiles = s_tiles;
        if (tiles == TILES_FAILED && now_us - s_tiles_since_us > FAILED_FLASH_MS * 1000LL) {
            s_tiles = tiles = TILES_WAITING;
        }

        uint8_t r = 0, g = 0, b = 0, bri = 200;
        switch (tiles) {
            case TILES_WAITING: {
                // Azure for Matter (the default); for app setup, the Boreal
                // Micro logo's mint (#88D8AD), converted for the LEDs, which
                // are linear where the logo's values are sRGB.
                if (s_setup == STATUS_SETUP_APP) { r = 63; g = 175; b = 107; }
                else                             { r = 0;  g = 90;  b = 255; }
                float phase = (float)(now_us % 3000000) / 3000000.0f;
                bri = (uint8_t)(30.0f + 170.0f * (0.5f - 0.5f * cosf(2.0f * (float)M_PI * phase)));
                break;
            }
            case TILES_SUCCEEDED: g = 255; break;
            case TILES_FAILED:    r = 255; break;
        }
        if (nanoleaf_tile_lock()) {
            nanoleaf_set_all(r, g, b, 0, bri);
            nanoleaf_tile_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

void status_display_set_setup(status_setup_method_t method)
{
    if (method == s_setup) return;
    status_setup_method_t was = s_setup;
    s_setup = method;
    s_leave_at_us = 0;

    if (method == STATUS_SETUP_NONE) {
        ESP_LOGI(TAG, "Setup display off");
        scene_engine_set_output_suspended(false);
        return;
    }

    ESP_LOGI(TAG, "Setup display: %s", method == STATUS_SETUP_APP ? "app" : "Matter");
    s_tiles = TILES_WAITING;
    if (was == STATUS_SETUP_NONE) scene_engine_set_output_suspended(true);
    if (s_task == NULL) {
        xTaskCreate(tiles_task, "status_tiles", BOARD_STACK(3072), NULL, 5, &s_task);
    } else {
        xTaskNotifyGive(s_task);
    }
}

void status_display_setup_failed(void)
{
    s_tiles_since_us = esp_timer_get_time();
    s_tiles = TILES_FAILED;
}

void status_display_setup_succeeded(int leave_after_ms)
{
    s_tiles_since_us = esp_timer_get_time();
    s_tiles = TILES_SUCCEEDED;
    if (leave_after_ms > 0) s_leave_at_us = s_tiles_since_us + leave_after_ms * 1000LL;
}
