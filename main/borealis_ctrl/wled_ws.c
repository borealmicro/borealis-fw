#include "wled_ws.h"
#include "wled_compat.h"
#include <scene_engine.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "wled_ws";

// Changes within this time go out together: a slider makes many.
#define PUSH_DELAY_US  (300 * 1000)
#define MAX_MESSAGE    1024
// At least the server's max_open_sockets.
#define MAX_SOCKETS    16

static httpd_handle_t     s_server = NULL;
static esp_timer_handle_t s_timer  = NULL;

// The sockets of connected clients. Returns how many.
static size_t client_fds(int fds[MAX_SOCKETS])
{
    size_t open = MAX_SOCKETS, n = 0;
    if (s_server == NULL || httpd_get_client_list(s_server, &open, fds) != ESP_OK) return 0;
    for (size_t i = 0; i < open; i++) {
        if (httpd_ws_get_fd_info(s_server, fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET) fds[n++] = fds[i];
    }
    return n;
}

int wled_ws_client_count(void)
{
    int fds[MAX_SOCKETS];
    return (int)client_fds(fds);
}

static char *state_text(void)
{
    cJSON *root = wled_compat_get_json("/json/si");
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return text;
}

// Runs in the server's task, which owns the sockets.
static void push_state(void *arg)
{
    (void)arg;
    int fds[MAX_SOCKETS];
    size_t n = client_fds(fds);
    if (n == 0) return;
    if (!wled_compat_get_enabled()) { // just turned off
        for (size_t i = 0; i < n; i++) httpd_sess_trigger_close(s_server, fds[i]);
        return;
    }

    char *text = state_text();
    if (text == NULL) return;
    httpd_ws_frame_t frame = {
        .final = true, .type = HTTPD_WS_TYPE_TEXT, .payload = (uint8_t *)text, .len = strlen(text),
    };
    for (size_t i = 0; i < n; i++) {
        if (httpd_ws_send_frame_async(s_server, fds[i], &frame) != ESP_OK) {
            httpd_sess_trigger_close(s_server, fds[i]);
        }
    }
    free(text);
}

static void on_timer(void *arg)
{
    (void)arg;
    httpd_queue_work(s_server, push_state, NULL);
}

void wled_ws_notify(void)
{
    // Fails if it's already running, which is what we want.
    if (s_timer != NULL) esp_timer_start_once(s_timer, PUSH_DELAY_US);
}

static esp_err_t send_state(httpd_req_t *req)
{
    char *text = state_text();
    if (text == NULL) return ESP_ERR_NO_MEM;
    httpd_ws_frame_t frame = {
        .final = true, .type = HTTPD_WS_TYPE_TEXT, .payload = (uint8_t *)text, .len = strlen(text),
    };
    esp_err_t err = httpd_ws_send_frame(req, &frame);
    free(text);
    return err;
}

// Called once when a client connects, then for each message. Returning an
// error closes the connection.
static esp_err_t handler_ws(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        if (httpd_ws_get_fd_info(req->handle, httpd_req_to_sockfd(req)) != HTTPD_WS_CLIENT_WEBSOCKET) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "WebSocket only");
        }
        if (!wled_compat_get_enabled()) return ESP_FAIL;
        ESP_LOGI(TAG, "Client connected (%d)", wled_ws_client_count());
        return send_state(req);
    }

    httpd_ws_frame_t frame = {0};
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0); // its length
    if (err != ESP_OK) return err;
    if (frame.len > MAX_MESSAGE) {
        ESP_LOGW(TAG, "Message too long: %u bytes", (unsigned)frame.len);
        return ESP_ERR_INVALID_SIZE;
    }
    char *text = calloc(1, frame.len + 1);
    if (text == NULL) return ESP_ERR_NO_MEM;
    frame.payload = (uint8_t *)text;
    if (frame.len > 0) err = httpd_ws_recv_frame(req, &frame, frame.len);
    if (err != ESP_OK || !wled_compat_get_enabled()) {
        free(text);
        return err != ESP_OK ? err : ESP_FAIL;
    }

    cJSON *state = frame.type == HTTPD_WS_TYPE_TEXT ? cJSON_Parse(text) : NULL;
    if (cJSON_IsObject(state)) {
        ESP_LOGI(TAG, "Received %.200s", text);
        wled_compat_apply_state(state);
        err = send_state(req);
    }
    cJSON_Delete(state);
    free(text);
    return err;
}

esp_err_t wled_ws_start(httpd_handle_t server)
{
    s_server = server;
    const esp_timer_create_args_t timer = { .callback = on_timer, .name = "wled_ws" };
    esp_err_t err = esp_timer_create(&timer, &s_timer);
    if (err != ESP_OK) return err;
    scene_engine_add_notify_cb(wled_ws_notify);

    const httpd_uri_t uri = {
        .uri = "/ws", .method = HTTP_GET, .handler = handler_ws, .is_websocket = true,
    };
    return httpd_register_uri_handler(server, &uri);
}
