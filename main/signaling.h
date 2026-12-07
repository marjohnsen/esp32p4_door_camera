// Signaling server for go2rtc: a WebSocket endpoint at /api/ws.
//
// This is the server side of the go2rtc source "webrtc:ws://<address>/api/ws".
// Each message is a JSON object {"type": ..., "value": ...}:
//   go2rtc -> camera  webrtc/offer      SDP offer
//   go2rtc -> camera  webrtc/candidate  ICE candidate
//   camera -> go2rtc  webrtc/answer     SDP answer, includes the ICE candidates
// go2rtc closes the WebSocket when the WebRTC connection is ready, thus a
// closed WebSocket does not mean that the stream stopped.
#pragma once

#include "esp_err.h"

#define SIGNALING_TYPE_OFFER     "webrtc/offer"
#define SIGNALING_TYPE_ANSWER    "webrtc/answer"
#define SIGNALING_TYPE_CANDIDATE "webrtc/candidate"

// Called in the HTTP server task for each offer and each candidate.
// The callback owns `value` and must free() it.
typedef void (*signaling_on_msg_t)(const char *type, char *value);

esp_err_t signaling_start(signaling_on_msg_t on_msg);

// Sends a message to the client that sent the last offer.
void signaling_send(const char *type, const char *value);
