// SDP adaptation between go2rtc and esp_peer.
//
// go2rtc offers three media sections: video (recvonly), microphone audio
// (recvonly) and talkback audio (sendonly). esp_peer supports only one audio
// section, and its answer always has the audio section first, with its own
// mid values. Thus:
// - The offer gets one sendrecv audio section before esp_peer reads it.
// - The answer of esp_peer is written again with the sections, the mid
//   values and the directions that the offer requires.
//
// This file has no ESP-IDF dependency. test/sdp_test.c tests it on the host.
#pragma once

#define SDP_MID_LEN   16
#define SDP_MAX_MEDIA 4

typedef enum {
    SDP_MEDIA_VIDEO,       // The camera sends video
    SDP_MEDIA_AUDIO,       // The camera sends and receives audio
    SDP_MEDIA_AUDIO_MIC,   // The camera only sends audio (microphone)
    SDP_MEDIA_AUDIO_TALK,  // The camera only receives audio (talkback)
} sdp_media_type_t;

// Media sections of the offer, in the sequence of the offer.
typedef struct {
    int count;
    unsigned char video_feedback[129]; // Indexed by RTP PT (128 = wildcard).
    struct {
        sdp_media_type_t type;
        char             mid[SDP_MID_LEN];
    } media[SDP_MAX_MEDIA];
} sdp_ctx_t;

// Returns the offer for esp_peer and fills ctx. The caller must free() the
// result. Returns NULL if the offer is not valid or has a layout that
// esp_peer cannot answer.
char *sdp_offer_for_peer(const char *offer, sdp_ctx_t *ctx);

// Returns the answer for the remote side, made from the answer of esp_peer.
// The caller must free() the result. Returns NULL if the answer is not valid.
char *sdp_answer_for_remote(const char *answer, const sdp_ctx_t *ctx);
