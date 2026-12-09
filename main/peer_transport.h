// Packet-level controls for the pinned esp_peer UDP/SRTP transport.
#pragma once

#include <stdbool.h>
#include "esp_peer.h"
#include "esp_err.h"

esp_err_t peer_transport_init(void);
bool peer_transport_send_video(esp_peer_handle_t peer, esp_peer_video_frame_t *frame);
void peer_transport_log_stats(void);
