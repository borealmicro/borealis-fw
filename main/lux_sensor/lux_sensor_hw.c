#include "lux_sensor_hw.h"
#include "board.h"
#include <driver/i2c_master.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "lux_sensor_hw";

// VEML7700 fixed 7-bit I2C address (not configurable, no ADDR pin).
#define VEML7700_I2C_ADDR   0x10
#define I2C_XFER_TIMEOUT_MS 100

// Board has external 5.1K pull-ups to 3.3V on both lines (R21/R23) — do not
// also enable the (weak) internal pull-ups.
static i2c_master_bus_handle_t s_bus    = NULL;
static i2c_master_dev_handle_t s_device = NULL;

// Diagnostic only — run when the VEML7700 doesn't respond at its expected
// address, to tell "wrong/no device on the bus" apart from "bus electrically
// dead" (which would show *nothing* acking, including this scan).
static void scan_bus_for_diagnostics(void)
{
    ESP_LOGW(TAG, "Scanning I2C bus 0x03-0x77 for any responding device...");
    bool found_any = false;
    for (uint8_t addr = 0x03; addr <= 0x77; addr++) {
        if (i2c_master_probe(s_bus, addr, 20) == ESP_OK) {
            ESP_LOGW(TAG, "  device acked at 0x%02X", addr);
            found_any = true;
        }
    }
    if (!found_any) {
        ESP_LOGW(TAG, "  no I2C device responded at any address");
    }
}

esp_err_t lux_sensor_hw_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port  = -1,
        .sda_io_num = (gpio_num_t)BOARD_I2C_SDA,
        .scl_io_num = (gpio_num_t)BOARD_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return err;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = VEML7700_I2C_ADDR,
        .scl_speed_hz    = 100000,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_device);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_master_bus_add_device failed: %s", esp_err_to_name(err));
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        return err;
    }

    // Probe: a register read acts as a presence check for boards that don't
    // populate the sensor. Retry a few times — a single NACK during boot
    // (other peripherals initializing concurrently) has been observed on
    // this board and shouldn't be fatal to the whole sensor.
    uint16_t probe;
    const int kMaxAttempts = 3;
    for (int attempt = 1; attempt <= kMaxAttempts; attempt++) {
        err = lux_sensor_hw_read_reg(0x00, &probe);
        if (err == ESP_OK) break;
        ESP_LOGW(TAG, "VEML7700 probe attempt %d/%d failed: %s",
                 attempt, kMaxAttempts, esp_err_to_name(err));
        if (attempt < kMaxAttempts) vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "VEML7700 not responding at 0x%02X after %d attempts",
                 VEML7700_I2C_ADDR, kMaxAttempts);
        scan_bus_for_diagnostics();
        i2c_master_bus_rm_device(s_device);
        i2c_del_master_bus(s_bus);
        s_device = NULL;
        s_bus    = NULL;
        return err;
    }

    ESP_LOGI(TAG, "VEML7700 present on SDA=%d SCL=%d", BOARD_I2C_SDA, BOARD_I2C_SCL);
    return ESP_OK;
}

esp_err_t lux_sensor_hw_write_reg(uint8_t reg, uint16_t value)
{
    if (s_device == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t buf[3] = { reg, (uint8_t)(value & 0xFF), (uint8_t)(value >> 8) };
    return i2c_master_transmit(s_device, buf, sizeof(buf), I2C_XFER_TIMEOUT_MS);
}

esp_err_t lux_sensor_hw_read_reg(uint8_t reg, uint16_t *value_out)
{
    if (s_device == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t rx[2];
    esp_err_t err = i2c_master_transmit_receive(s_device, &reg, 1, rx, sizeof(rx),
                                                 I2C_XFER_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    *value_out = (uint16_t)rx[0] | ((uint16_t)rx[1] << 8);
    return ESP_OK;
}
