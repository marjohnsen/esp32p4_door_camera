#include "signaling.h"

#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "settings.h"

#define MAX_MSG_LEN (16 * 1024)

static const char *TAG = "signaling";

static httpd_handle_t     s_server;
static signaling_on_msg_t s_on_msg;
static int                s_client_fd = -1;  // Socket of the client that sent the last offer

static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        ESP_LOGI(TAG, "Client connected");
        return ESP_OK;
    }

    // The first call gets the length of the frame, the second call its data.
    httpd_ws_frame_t frame = { 0 };
    ESP_RETURN_ON_ERROR(httpd_ws_recv_frame(req, &frame, 0), TAG, "Cannot read the frame header");
    if (frame.type != HTTPD_WS_TYPE_TEXT || frame.len == 0) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(frame.len <= MAX_MSG_LEN, ESP_ERR_INVALID_SIZE, TAG, "Message too long");
    char *text = calloc(1, frame.len + 1);
    ESP_RETURN_ON_FALSE(text, ESP_ERR_NO_MEM, TAG, "No memory for the message");
    frame.payload = (uint8_t *)text;
    esp_err_t ret = httpd_ws_recv_frame(req, &frame, frame.len);
    cJSON *msg = ret == ESP_OK ? cJSON_Parse(text) : NULL;
    free(text);

    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "type"));
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "value"));
    int fd = httpd_req_to_sockfd(req);
    if (type && value && strcmp(type, SIGNALING_TYPE_OFFER) == 0) {
        s_client_fd = fd;
        s_on_msg(SIGNALING_TYPE_OFFER, strdup(value));
    } else if (type && value && strcmp(type, SIGNALING_TYPE_CANDIDATE) == 0 && fd == s_client_fd) {
        s_on_msg(SIGNALING_TYPE_CANDIDATE, strdup(value));
    } else if (ret == ESP_OK) {
        ESP_LOGW(TAG, "Ignored message of type %s", type ? type : "?");
    }
    cJSON_Delete(msg);
    return ret;
}

void signaling_send(const char *type, const char *value)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", type);
    cJSON_AddStringToObject(msg, "value", value);
    char *text = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (text == NULL) {
        ESP_LOGE(TAG, "No memory for the message");
        return;
    }
    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)text,
        .len = strlen(text),
    };
    // The send fails if go2rtc closed the WebSocket already.
    esp_err_t ret = httpd_ws_send_data(s_server, s_client_fd, &frame);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Cannot send %s: %s", type, esp_err_to_name(ret));
    }
    free(text);
}

esp_err_t signaling_start(signaling_on_msg_t on_msg)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = SIGNALING_PORT;
    config.lru_purge_enable = true;
    config.stack_size = 8192;
    s_on_msg = on_msg;
    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &config), TAG, "Cannot start the HTTP server");

    const httpd_uri_t ws_uri = {
        .uri = "/api/ws",
        .method = HTTP_GET,
        .handler = ws_handler,
        .is_websocket = true,
    };
    return httpd_register_uri_handler(s_server, &ws_uri);
}
