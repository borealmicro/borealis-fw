#include "audio_engine_fw.h"
#include "audio_engine_hw.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "audio_engine";

// -------------------------------------------------------------------------
// Tunables
// -------------------------------------------------------------------------

// Lower priority than scene_engine's render task (priority 7, 30 FPS) — this
// task must never contend with tile rendering for CPU time.
#define TASK_PRIORITY       4
#define TASK_STACK          4096

// -------------------------------------------------------------------------
// State
// -------------------------------------------------------------------------

// Nothing here is allocated until an audio scene turns the mic on: the task
// (4 KB stack) is created on enable and deletes itself on disable, and its
// working memory lives only as long as the mic runs. During Matter BLE
// commissioning free heap is only ~16 KB, and an always-on audio task was
// enough to make pairing fail ("PacketBuffer: pool EMPTY").

static volatile bool s_enabled      = false; // requested state, settable from any task
static bool          s_task_running = false; // guarded by s_task_lock
static portMUX_TYPE  s_task_lock    = portMUX_INITIALIZER_UNLOCKED;
static bool          s_hw_active    = false; // actual state, owned by the audio task only

// Analyser state and capture buffer (~8.5 KB). Audio task only.
typedef struct {
    audio_analysis_t analysis;
    int32_t          block[AUDIO_ANALYSIS_HOP];
} audio_work_t;

static audio_work_t *s_work;

// Latest results. Written by the audio task and copied out by readers (scene
// engine, HTTP API) under a short critical section so they always see one
// consistent hop.
static audio_snapshot_t s_snapshot;
static portMUX_TYPE     s_snapshot_lock = portMUX_INITIALIZER_UNLOCKED;
static float            s_analysis_us_avg;  // audio task only

// -------------------------------------------------------------------------
// Snapshot
// -------------------------------------------------------------------------

static void publish(const audio_features_t *ft, uint32_t now_ms, uint32_t analysis_us)
{
    s_analysis_us_avg += ((float)analysis_us - s_analysis_us_avg) * 0.05f;

    taskENTER_CRITICAL(&s_snapshot_lock);
    s_snapshot.active       = ft->ready;
    s_snapshot.silent       = ft->silent;
    s_snapshot.timestamp_ms = now_ms;
    s_snapshot.level        = ft->level;
    s_snapshot.level_db     = ft->level_db;
    memcpy(s_snapshot.bands, ft->bands, sizeof(s_snapshot.bands));
    if (ft->beat) {
        s_snapshot.beat_count++;
        s_snapshot.last_beat_ms       = now_ms;
        s_snapshot.last_beat_strength = ft->beat_strength;
    }
    s_snapshot.tempo_bpm        = ft->tempo_bpm;
    s_snapshot.tempo_confidence = ft->tempo_confidence;
    s_snapshot.beat_phase       = ft->beat_phase;
    if (ft->tempo_beat) {
        s_snapshot.tempo_beat_count++;
        s_snapshot.last_tempo_beat_ms = now_ms;
    }
    s_snapshot.analysis_us  = (uint16_t)s_analysis_us_avg;
    taskEXIT_CRITICAL(&s_snapshot_lock);
}

// Mic off: levels drop to zero; beat_count is kept so it stays monotonic.
static void publish_inactive(void)
{
    taskENTER_CRITICAL(&s_snapshot_lock);
    s_snapshot.active   = false;
    s_snapshot.silent   = true;
    s_snapshot.level    = 0.0f;
    s_snapshot.level_db = AUDIO_ANALYSIS_DB_FLOOR;
    memset(s_snapshot.bands, 0, sizeof(s_snapshot.bands));
    s_snapshot.tempo_bpm        = 0.0f;
    s_snapshot.tempo_confidence = 0.0f;
    s_snapshot.beat_phase       = 0.0f;
    s_snapshot.analysis_us = 0;
    taskEXIT_CRITICAL(&s_snapshot_lock);
}

// -------------------------------------------------------------------------
// Task
// -------------------------------------------------------------------------

static void audio_engine_task(void *arg)
{
    (void)arg;

    for (;;) {
        if (!s_enabled) {
            if (s_hw_active) {
                audio_engine_hw_deinit();
                free(s_work);
                s_work = NULL;
                s_hw_active = false;
                publish_inactive();
                ESP_LOGI(TAG, "Mic disabled");
            }
            // Exit unless re-enabled meanwhile. Deciding under the lock means
            // audio_engine_set_enabled() either sees this task still running
            // (and we pick the request up here) or sees it gone and starts a
            // new one — a request can't fall between the two.
            taskENTER_CRITICAL(&s_task_lock);
            bool stay = s_enabled;
            if (!stay) s_task_running = false;
            taskEXIT_CRITICAL(&s_task_lock);
            if (!stay) vTaskDelete(NULL);
            continue;
        }

        if (!s_hw_active) {
            s_work = malloc(sizeof(*s_work));
            if (s_work == NULL) {
                ESP_LOGW(TAG, "no memory for audio analysis (%u bytes) — retrying",
                         (unsigned)sizeof(*s_work));
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            esp_err_t err = audio_engine_hw_init();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "mic init failed: %s — retrying", esp_err_to_name(err));
                free(s_work);
                s_work = NULL;
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            audio_analysis_init(&s_work->analysis);   // analysis skips the mic's settling time
            s_analysis_us_avg = 0.0f;
            s_hw_active = true;
            ESP_LOGI(TAG, "Mic enabled");
        }

        esp_err_t err = audio_engine_hw_read(s_work->block, AUDIO_ANALYSIS_HOP, 200);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "mic read failed: %s", esp_err_to_name(err));
            continue;
        }

        audio_features_t ft;
        int64_t t0 = esp_timer_get_time();
        audio_analysis_process(&s_work->analysis, s_work->block, &ft);
        int64_t t1 = esp_timer_get_time();
        publish(&ft, (uint32_t)(t1 / 1000), (uint32_t)(t1 - t0));
    }
}

// -------------------------------------------------------------------------
// Public API
// -------------------------------------------------------------------------

esp_err_t audio_engine_init(void)
{
    publish_inactive();
    ESP_LOGI(TAG, "Audio engine ready (mic off until an audio scene enables it)");
    return ESP_OK;
}

void audio_engine_set_enabled(bool enabled)
{
    taskENTER_CRITICAL(&s_task_lock);
    s_enabled = enabled;
    bool start = enabled && !s_task_running;
    if (start) s_task_running = true;
    taskEXIT_CRITICAL(&s_task_lock);

    if (start && xTaskCreate(audio_engine_task, "audio_eng", TASK_STACK, NULL,
                             TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGW(TAG, "no memory for audio task — mic stays off");
        taskENTER_CRITICAL(&s_task_lock);
        s_task_running = false;
        s_enabled = false;
        taskEXIT_CRITICAL(&s_task_lock);
    }
}

bool audio_engine_is_present(void)
{
    return s_hw_active;
}

void audio_engine_get_snapshot(audio_snapshot_t *out)
{
    taskENTER_CRITICAL(&s_snapshot_lock);
    *out = s_snapshot;
    taskEXIT_CRITICAL(&s_snapshot_lock);
}
