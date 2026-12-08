#include "webrtc.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_peer.h"
#include "esp_peer_default.h"
#include "sdp.h"
#include "settings.h"
#include "signaling.h"

#define STATS_PERIOD_S 10

static const char *TAG = "webrtc";

typedef struct {
    const char *type;
    char       *value;
} signaling_msg_t;

static esp_peer_handle_t s_peer;
static QueueHandle_t     s_queue;  // Signaling messages for signaling_task()
static SemaphoreHandle_t s_lock;   // Guards the change of s_connected and the media start and stop
static webrtc_media_t    s_media;
static sdp_ctx_t         s_sdp;
static volatile bool     s_connected;

// Counters for the statistics line in the log. They are only for diagnosis,
// thus a lost count because of two tasks is acceptable.
static struct {
    uint32_t video_frames, video_bytes, video_max, video_errors;
    uint32_t audio_frames, audio_errors;
} s_stats;

// Called from loop_task() (state of esp_peer) and from signaling_task() (new offer).
static void set_connected(bool connected)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (connected != s_connected) {
        ESP_LOGI(TAG, "%s", connected ? "Connected" : "Disconnected");
        s_connected = connected;
        if (connected) {
            s_media.start();
        } else {
            s_media.stop();
        }
    }
    xSemaphoreGive(s_lock);
}

static int on_state(esp_peer_state_t state, void *ctx)
{
    ESP_LOGD(TAG, "esp_peer state %d", state);
    if (state == ESP_PEER_STATE_CONNECTED) {
        set_connected(true);
    } else if (state == ESP_PEER_STATE_DISCONNECTED || state == ESP_PEER_STATE_CONNECT_FAILED) {
        set_connected(false);
    }
    return 0;
}

// Local SDP from esp_peer. It contains the local ICE candidates.
static int on_msg(esp_peer_msg_t *msg, void *ctx)
{
    if (msg->type == ESP_PEER_MSG_TYPE_SDP) {
        ESP_LOGD(TAG, "Answer of esp_peer:\n%s", (const char *)msg->data);
        char *answer = sdp_answer_for_remote((const char *)msg->data, &s_sdp);
        ESP_RETURN_ON_FALSE(answer, -1, TAG, "Cannot convert the SDP answer");
        signaling_send(SIGNALING_TYPE_ANSWER, answer);
        free(answer);
    }
    return 0;
}

static int on_audio_info(esp_peer_audio_stream_info_t *info, void *ctx)
{
    if (info->codec != ESP_PEER_AUDIO_CODEC_G711A) {
        ESP_LOGW(TAG, "The peer sends audio codec %d, only G.711 A-law can be played", info->codec);
    }
    return 0;
}

static int on_audio_data(esp_peer_audio_frame_t *frame, void *ctx)
{
    s_media.play_audio(frame->data, frame->size);
    return 0;
}

static int on_video_info(esp_peer_video_stream_info_t *info, void *ctx)
{
    return 0;
}

static int on_video_data(esp_peer_video_frame_t *frame, void *ctx)
{
    return 0;
}

static void send_to_peer(esp_peer_msg_type_t type, char *text)
{
    esp_peer_msg_t msg = { .type = type, .data = (uint8_t *)text, .size = strlen(text) };
    if (esp_peer_send_msg(s_peer, &msg) != ESP_PEER_ERR_NONE) {
        ESP_LOGE(TAG, "esp_peer did not accept a signaling message");
    }
}

static void handle_offer(const char *offer)
{
    char *sdp = sdp_offer_for_peer(offer, &s_sdp);
    if (sdp == NULL) {
        ESP_LOGE(TAG, "The SDP offer is not valid or not supported");
        return;
    }
    ESP_LOGI(TAG, "Offer received");

    // Each offer starts a new connection and replaces the current one.
    // esp_peer_disconnect() also stops a connection attempt that did not
    // complete, for example because go2rtc stopped during the handshake.
    set_connected(false);
    esp_peer_disconnect(s_peer);
    esp_peer_new_connection(s_peer);
    send_to_peer(ESP_PEER_MSG_TYPE_SDP, sdp);
    free(sdp);
}

// Handles the signaling messages. This must not be the task that calls
// esp_peer_main_loop(): the main loop does not return while a DTLS handshake
// is in progress, and only a call from a different task can stop it.
static void signaling_task(void *arg)
{
    signaling_msg_t in;

    while (true) {
        xQueueReceive(s_queue, &in, portMAX_DELAY);
        if (strcmp(in.type, SIGNALING_TYPE_OFFER) == 0) {
            handle_offer(in.value);
        } else {
            send_to_peer(ESP_PEER_MSG_TYPE_CANDIDATE, in.value);
        }
        free(in.value);
    }
}

static void log_stats(void)
{
    ESP_LOGI(TAG, "Sent in %d s: video %u frames, %u kbit/s, largest frame %u bytes, %u errors; "
             "audio %u frames, %u errors", STATS_PERIOD_S,
             (unsigned)s_stats.video_frames, (unsigned)(s_stats.video_bytes / (125 * STATS_PERIOD_S)),
             (unsigned)s_stats.video_max, (unsigned)s_stats.video_errors,
             (unsigned)s_stats.audio_frames, (unsigned)s_stats.audio_errors);
    memset(&s_stats, 0, sizeof(s_stats));
}

static void loop_task(void *arg)
{
    TickType_t last_stats = xTaskGetTickCount();

    while (true) {
        esp_peer_main_loop(s_peer);
        vTaskDelay(pdMS_TO_TICKS(10));
        if (xTaskGetTickCount() - last_stats >= pdMS_TO_TICKS(STATS_PERIOD_S * 1000)) {
            last_stats = xTaskGetTickCount();
            if (s_connected) {
                log_stats();
            }
        }
    }
}

// Called in the HTTP server task.
static void on_signaling(const char *type, char *value)
{
    signaling_msg_t msg = { .type = type, .value = value };
    if (value == NULL || xQueueSend(s_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "Signaling message dropped");
        free(value);
    }
}

void webrtc_send_video(uint8_t *h264, size_t size, uint32_t pts_ms)
{
    if (s_connected) {
        esp_peer_video_frame_t frame = { .pts = pts_ms, .data = h264, .size = size };
        s_stats.video_errors += esp_peer_send_video(s_peer, &frame) != ESP_PEER_ERR_NONE;
        s_stats.video_frames++;
        s_stats.video_bytes += size;
        s_stats.video_max = size > s_stats.video_max ? size : s_stats.video_max;
    }
}

void webrtc_send_audio(uint8_t *alaw, size_t size, uint32_t pts_ms)
{
    if (s_connected) {
        esp_peer_audio_frame_t frame = { .pts = pts_ms, .data = alaw, .size = size };
        s_stats.audio_errors += esp_peer_send_audio(s_peer, &frame) != ESP_PEER_ERR_NONE;
        s_stats.audio_frames++;
    }
}

esp_err_t webrtc_start(const webrtc_media_t *media)
{
    s_media = *media;
    s_queue = xQueueCreate(16, sizeof(signaling_msg_t));
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_queue && s_lock, ESP_ERR_NO_MEM, TAG, "No memory for the queue");

    // go2rtc sends the offer, thus it is the controlling ICE agent and the
    // camera is the controlled agent. Without keep_role, esp_peer becomes the
    // controlling agent after a disconnect. It then does not answer the
    // offer, but makes an offer of its own.
    esp_peer_default_cfg_t default_cfg = {
        .keep_role = true,
    };
    // go2rtc is in the local network, thus no STUN or TURN server is used.
    esp_peer_cfg_t cfg = {
        .role = ESP_PEER_ROLE_CONTROLLED,
        .audio_info = {
            .codec = ESP_PEER_AUDIO_CODEC_G711A,
            .sample_rate = 8000,
            .channel = 1,
        },
        .video_info = {
            .codec = ESP_PEER_VIDEO_CODEC_H264,
            .width = VIDEO_WIDTH,
            .height = VIDEO_HEIGHT,
            .fps = VIDEO_FPS,
        },
        .audio_dir = ESP_PEER_MEDIA_DIR_SEND_RECV,
        .video_dir = ESP_PEER_MEDIA_DIR_SEND_ONLY,
        .no_auto_reconnect = true,
        .extra_cfg = &default_cfg,
        .extra_size = sizeof(default_cfg),
        .on_state = on_state,
        .on_msg = on_msg,
        .on_audio_info = on_audio_info,
        .on_audio_data = on_audio_data,
        .on_video_info = on_video_info,
        .on_video_data = on_video_data,
    };
    ESP_RETURN_ON_FALSE(esp_peer_open(&cfg, esp_peer_get_default_impl(), &s_peer) == ESP_PEER_ERR_NONE,
                        ESP_FAIL, TAG, "Cannot open esp_peer");

    // The DTLS handshake runs in loop_task() and needs a large stack.
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(loop_task, "peer_loop", 24 * 1024, NULL, 18, NULL, 1) == pdPASS &&
                        xTaskCreatePinnedToCore(signaling_task, "peer_sig", 8 * 1024, NULL, 17, NULL, 1) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "Cannot create the WebRTC tasks");
    return signaling_start(on_signaling);
}
