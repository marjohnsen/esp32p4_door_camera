#include "peer_transport.h"

#include <stdatomic.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "settings.h"
#include "srtp.h"
#include "udp.h"

// One millisecond of service per 1000 video bytes (8 Mbit/s). Two MTUs
// of initial credit allow short AUs and SPS/PPS to pass immediately.
#define VIDEO_BYTES_PER_MS 1000
#define BURST_BYTES 2600
#define MAX_REPAIR_BURST_BYTES (4 * 1300)
#define FRAME_SLACK_US 80000

static SemaphoreHandle_t s_protect_lock;
static portMUX_TYPE s_pacer_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_video_due_us;
static int64_t s_repair_due_us;
static _Thread_local int64_t s_frame_deadline;
static _Thread_local bool s_frame_failed;

static atomic_uint s_video_packets;
static atomic_uint s_repairs;
static atomic_uint s_repair_drops;
static atomic_uint s_send_errors;
static atomic_uint s_protect_errors;

esp_err_t peer_transport_init(void)
{
    s_protect_lock = xSemaphoreCreateMutex();
    return s_protect_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

// esp_peer 1.5.8 protects audio, video and RTCP on different tasks. Its
// wildcard libSRTP session clones share the mutable cipher and HMAC state.
// Serialize only protection, leaving audio free to send between fragments.
extern __typeof__(srtp_protect) __real_srtp_protect;
extern __typeof__(srtp_protect_rtcp) __real_srtp_protect_rtcp;

static srtp_err_status_t protect_packet(__typeof__(srtp_protect) *protect,
                                        srtp_t session, const uint8_t *in, size_t size,
                                        uint8_t *out, size_t *out_size, size_t key)
{
    xSemaphoreTake(s_protect_lock, portMAX_DELAY);
    srtp_err_status_t ret = protect(session, in, size, out, out_size, key);
    xSemaphoreGive(s_protect_lock);
    if (ret != srtp_err_status_ok) {
        // The peer ignores the result and uses the returned length for both
        // UDP and retransmission history. Never publish a failed packet.
        *out_size = 0;
        atomic_fetch_add(&s_protect_errors, 1);
    }
    return ret;
}

srtp_err_status_t __wrap_srtp_protect(srtp_t session, const uint8_t *in, size_t size,
                                      uint8_t *out, size_t *out_size, size_t key)
{
    return protect_packet(__real_srtp_protect, session, in, size, out, out_size, key);
}

srtp_err_status_t __wrap_srtp_protect_rtcp(srtp_t session, const uint8_t *in, size_t size,
                                           uint8_t *out, size_t *out_size, size_t key)
{
    return protect_packet(__real_srtp_protect_rtcp, session, in, size, out, out_size, key);
}

// Reserve wire time across the video sender and the RTCP/NACK handler. No
// packet buffers or busy waiting. Never sleep in the RTCP handler for a
// large NACK batch: allow four MTUs of credit at 1/4 of the target bitrate.
static bool pace_video(unsigned bytes, bool repair)
{
    int64_t now = esp_timer_get_time();
    int64_t burst_us = BURST_BYTES * 1000 / VIDEO_BYTES_PER_MS;
    int64_t service_us = bytes * 1000 / VIDEO_BYTES_PER_MS;
    int64_t wait_us;
    portENTER_CRITICAL(&s_pacer_lock);
    if (repair) {
        int64_t repair_burst_us = MAX_REPAIR_BURST_BYTES * 32000LL / VIDEO_BITRATE_KBPS;
        int64_t repair_us = bytes * 32000LL / VIDEO_BITRATE_KBPS;
        if (s_repair_due_us < now) {
            s_repair_due_us = now;
        }
        if (s_repair_due_us + repair_us > now + repair_burst_us) {
            portEXIT_CRITICAL(&s_pacer_lock);
            return false;
        }
        s_repair_due_us += repair_us;
    }
    if (s_video_due_us < now) {
        s_video_due_us = now;
    }
    s_video_due_us += service_us;
    wait_us = s_video_due_us - burst_us - now;
    portEXIT_CRITICAL(&s_pacer_lock);
    if (wait_us > 0) {
        vTaskDelay((wait_us * configTICK_RATE_HZ + 999999) / 1000000);
    }
    return true;
}

extern __typeof__(udp_socket_sendto) __real_udp_socket_sendto;

int __wrap_udp_socket_sendto(udp_socket_t *socket, esp_peer_addr_t *addr,
                             const uint8_t *buf, int size)
{
    if (size <= 0) {
        s_frame_failed = true;
        return -1;
    }
    // RTP/RTCP-mux: H.264 uses a dynamic PT, PCMA uses PT 8. ICE, DTLS,
    // RTCP and audio bypass the video pacer. NACK reuses cached ciphertext.
    bool video = size >= 12 && (buf[0] >> 6) == 2 && (buf[1] & 0x7f) >= 96;
    if (video) {
        bool repair = s_frame_deadline == 0;
        if (!repair && (s_frame_failed || esp_timer_get_time() >= s_frame_deadline)) {
            s_frame_failed = true;
            return -1;
        }
        if (!pace_video(size, repair)) {
            atomic_fetch_add(&s_repair_drops, 1);
            return -1;
        }
        int ret = __real_udp_socket_sendto(socket, addr, buf, size);
        if (ret != size) {
            s_frame_failed = true;
            atomic_fetch_add(&s_send_errors, 1);
        } else if (repair) {
            atomic_fetch_add(&s_repairs, 1);
        } else {
            atomic_fetch_add(&s_video_packets, 1);
        }
        return ret;
    }
    return __real_udp_socket_sendto(socket, addr, buf, size);
}

bool peer_transport_send_video(esp_peer_handle_t peer, esp_peer_video_frame_t *frame)
{
    // Packetization, encryption and UDP writes run synchronously on this
    // task. The packetizer discards each write result; propagate failures.
    s_frame_failed = false;
    s_frame_deadline = esp_timer_get_time() + frame->size * 1000LL / VIDEO_BYTES_PER_MS + FRAME_SLACK_US;
    int ret = esp_peer_send_video(peer, frame);
    s_frame_deadline = 0;
    return ret == ESP_PEER_ERR_NONE && !s_frame_failed;
}

void peer_transport_log_stats(void)
{
    ESP_LOGI("rtp", "video UDP %u packets, repairs %u sent/%u budget drops, UDP errors %u, SRTP errors %u",
             atomic_exchange(&s_video_packets, 0), atomic_exchange(&s_repairs, 0),
             atomic_exchange(&s_repair_drops, 0), atomic_exchange(&s_send_errors, 0),
             atomic_exchange(&s_protect_errors, 0));
}
