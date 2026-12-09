// WebRTC session with go2rtc: one peer connection at a time.
//
// The camera sends H.264 video and G.711 A-law audio, and receives G.711
// A-law audio. go2rtc always sends the offer, the camera answers.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Media sources and sinks. The session starts the sources when the peer is
// connected and stops them when it disconnects.
typedef struct {
    void (*start)(void);                                   // Start to capture and send media
    void (*stop)(void);                                    // Stop; returns when no more media is sent
    void (*play_audio)(const uint8_t *alaw, size_t size);  // Received audio; must not block
} webrtc_media_t;

esp_err_t webrtc_start(const webrtc_media_t *media);

// Send one encoded frame to the peer. Safe to call from any task; the frame
// is dropped if no peer is connected. `pts_ms` is the capture time.
bool webrtc_send_video(uint8_t *h264, size_t size, uint32_t pts_ms);
void webrtc_send_audio(uint8_t *alaw, size_t size, uint32_t pts_ms);
