// Camera (MIPI CSI sensor) and H.264 hardware encoder.
#pragma once

#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t video_init(i2c_master_bus_handle_t i2c_bus);

// Start to capture, encode and send frames with webrtc_send_video().
void video_start(void);

// Stop the capture. Returns when no more frames are sent.
void video_stop(void);

// Effective capture/encoder rate after selecting a sensor frame divisor.
uint32_t video_frame_rate(void);

// Request an IDR with in-band SPS/PPS on the capture task.
void video_request_keyframe(void);
