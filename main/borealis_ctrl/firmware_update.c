#include "firmware_update.h"
#include <esp_app_desc.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <sdkconfig.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "firmware_update";

// Enough of the image to read its app description.
#define HEAD_LEN (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

static bool                   s_active = false;
static bool                   s_installed = false; // finished; restarting into it
static esp_ota_handle_t       s_ota;
static const esp_partition_t *s_target;
static uint8_t                s_head[HEAD_LEN];
static size_t                 s_head_len;

static esp_err_t check_head(char *err, size_t err_len)
{
    const esp_image_header_t *img = (const esp_image_header_t *)s_head;
    const esp_app_desc_t *desc =
        (const esp_app_desc_t *)(s_head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));

    if (img->magic != ESP_IMAGE_HEADER_MAGIC || desc->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        snprintf(err, err_len, "Not a firmware image");
        return ESP_ERR_INVALID_ARG;
    }
    if (img->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        snprintf(err, err_len, "Firmware is for a different chip");
        return ESP_ERR_INVALID_ARG;
    }
    if (strncmp(desc->project_name, esp_app_get_description()->project_name, sizeof(desc->project_name)) != 0) {
        snprintf(err, err_len, "Firmware is for a different device ('%.32s')", desc->project_name);
        return ESP_ERR_INVALID_ARG;
    }
    ESP_LOGI(TAG, "Receiving firmware %.32s", desc->version);
    return ESP_OK;
}

esp_err_t firmware_update_begin(size_t image_size, char *err, size_t err_len)
{
    if (s_active) {
        snprintf(err, err_len, "An update is already in progress");
        return ESP_ERR_INVALID_STATE;
    }
    // The spare slot now holds the new firmware; writing it again before
    // the restart would replace the image that's about to boot.
    if (s_installed) {
        snprintf(err, err_len, "An update has been installed; the controller is restarting");
        return ESP_ERR_INVALID_STATE;
    }
    s_target = esp_ota_get_next_update_partition(NULL);
    if (s_target == NULL) {
        snprintf(err, err_len, "No update partition");
        return ESP_FAIL;
    }
    if (image_size < HEAD_LEN || image_size > s_target->size) {
        snprintf(err, err_len, "Image must be %u-%lu bytes", (unsigned)HEAD_LEN, (unsigned long)s_target->size);
        return ESP_ERR_INVALID_SIZE;
    }
    // Sequential writes erase as they go, rather than the whole slot up
    // front (seconds of blocked flash).
    esp_err_t e = esp_ota_begin(s_target, OTA_WITH_SEQUENTIAL_WRITES, &s_ota);
    if (e != ESP_OK) {
        snprintf(err, err_len, "Couldn't start the update: %s", esp_err_to_name(e));
        return e;
    }
    s_active   = true;
    s_head_len = 0;
    ESP_LOGI(TAG, "Updating %s with %u bytes", s_target->label, (unsigned)image_size);
    return ESP_OK;
}

esp_err_t firmware_update_write(const void *data, size_t len, char *err, size_t err_len)
{
    if (!s_active) {
        snprintf(err, err_len, "No update in progress");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_head_len < HEAD_LEN) {
        size_t n = len < HEAD_LEN - s_head_len ? len : HEAD_LEN - s_head_len;
        memcpy(s_head + s_head_len, data, n);
        s_head_len += n;
        if (s_head_len == HEAD_LEN) {
            esp_err_t e = check_head(err, err_len);
            if (e != ESP_OK) {
                firmware_update_abort();
                return e;
            }
        }
    }
    esp_err_t e = esp_ota_write(s_ota, data, len);
    if (e != ESP_OK) {
        snprintf(err, err_len, "Writing the update failed: %s", esp_err_to_name(e));
        firmware_update_abort();
    }
    return e;
}

esp_err_t firmware_update_finish(char *version, size_t version_len, char *err, size_t err_len)
{
    if (!s_active) {
        snprintf(err, err_len, "No update in progress");
        return ESP_ERR_INVALID_STATE;
    }
    s_active = false;

    // Checks the image's hash and, with CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT,
    // that it's signed with the same key as the running firmware.
    esp_err_t e = esp_ota_end(s_ota);
    if (e == ESP_ERR_OTA_VALIDATE_FAILED) {
        snprintf(err, err_len, "Firmware is damaged or not signed by Borealis");
        return e;
    }
    if (e != ESP_OK) {
        snprintf(err, err_len, "Finishing the update failed: %s", esp_err_to_name(e));
        return e;
    }
    e = esp_ota_set_boot_partition(s_target);
    if (e != ESP_OK) {
        snprintf(err, err_len, "Couldn't switch to the new firmware: %s", esp_err_to_name(e));
        return e;
    }

    const esp_app_desc_t *desc =
        (const esp_app_desc_t *)(s_head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    snprintf(version, version_len, "%.32s", desc->version);
    s_installed = true;
    ESP_LOGI(TAG, "Firmware %s installed in %s; restart to run it", version, s_target->label);
    return ESP_OK;
}

void firmware_update_abort(void)
{
    if (!s_active) return;
    s_active = false;
    esp_ota_abort(s_ota);
    ESP_LOGW(TAG, "Update abandoned");
}

static void restart_cb(void *arg)
{
    esp_restart();
}

void firmware_update_restart_soon(void)
{
    static esp_timer_handle_t timer = NULL;
    if (timer == NULL) {
        const esp_timer_create_args_t args = { .callback = restart_cb, .name = "fw_restart" };
        if (esp_timer_create(&args, &timer) != ESP_OK) esp_restart();
    }
    esp_timer_start_once(timer, 1000 * 1000);
}

void firmware_update_confirm(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK) return;
    if (state != ESP_OTA_IMG_PENDING_VERIFY) return;
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "Firmware %s confirmed after update", esp_app_get_description()->version);
    }
}
