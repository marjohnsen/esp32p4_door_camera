// Microphone (INMP441) and speaker (ES8311 codec with amplifier).
// Both use G.711 A-law, 8 kHz, mono, in frames of 20 ms.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

esp_err_t audio_init(i2c_master_bus_handle_t i2c_bus);

// Start or stop to send microphone audio with webrtc_send_audio().
void audio_send_enable(bool enable);

// Put received audio in the queue of the speaker. Does not block; audio is
// dropped if the queue is full.
void audio_play(const uint8_t *alaw, size_t size);
