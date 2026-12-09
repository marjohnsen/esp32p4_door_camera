// Host test for main/sdp.c and main/g711.h. No ESP-IDF is necessary:
//
//   cc -Wall -Wextra -I main test/sdp_test.c main/sdp.c -o test/sdp_test && test/sdp_test
//
// Run it from the repository root. The test data are a real offer of go2rtc
// 1.10.0 and the real answer of esp_peer 1.5.8 to that offer.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "g711.h"
#include "sdp.h"

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "Cannot open %s. Run the test from the repository root.\n", path);
        exit(1);
    }
    static char buf[2][16384];
    static int slot;
    char *text = buf[slot++ % 2];
    text[fread(text, 1, sizeof(buf[0]) - 1, f)] = '\0';
    fclose(f);
    return text;
}

// Returns media section `index` of the SDP (0 = first), or the session part for -1.
static char *section(const char *sdp, int index)
{
    const char *start = sdp;
    for (int i = 0; i <= index; i++) {
        start = strstr(i == 0 && strncmp(start, "m=", 2) == 0 ? start : start + 1, "\nm=");
        if (start == NULL) {
            return NULL;
        }
        start++;
    }
    const char *end = strstr(start, "\nm=");
    size_t len = end ? (size_t)(end - start) + 1 : strlen(start);
    char *text = malloc(len + 1);
    memcpy(text, start, len);
    text[len] = '\0';
    return text;
}

static void expect(const char *text, const char *line, int present)
{
    char needle[128];
    snprintf(needle, sizeof(needle), "%s\r\n", line);
    if ((strstr(text, needle) != NULL) != present) {
        fprintf(stderr, "FAIL: \"%s\" is %s in:\n%s\n", line, present ? "not" : "", text);
        exit(1);
    }
}

static void test_go2rtc(void)
{
    const char *offer = read_file("test/go2rtc_offer.sdp");
    const char *peer_answer = read_file("test/esp_peer_answer.sdp");
    sdp_ctx_t ctx;

    // Offer: video and one sendrecv audio section, made from the talkback section.
    char *peer_offer = sdp_offer_for_peer(offer, &ctx);
    assert(peer_offer);
    assert(ctx.count == 3);
    assert(ctx.media[0].type == SDP_MEDIA_VIDEO && strcmp(ctx.media[0].mid, "0") == 0);
    assert(ctx.media[1].type == SDP_MEDIA_AUDIO_MIC && strcmp(ctx.media[1].mid, "1") == 0);
    assert(ctx.media[2].type == SDP_MEDIA_AUDIO_TALK && strcmp(ctx.media[2].mid, "2") == 0);
    expect(section(peer_offer, -1), "a=group:BUNDLE 0 1", 1);
    expect(section(peer_offer, 0), "m=video 9 UDP/TLS/RTP/SAVPF 96 97 98 100", 1);
    expect(section(peer_offer, 0), "a=recvonly", 1);
    expect(section(peer_offer, 1), "m=audio 9 UDP/TLS/RTP/SAVPF 101 0 8", 1);
    expect(section(peer_offer, 1), "a=mid:1", 1);
    expect(section(peer_offer, 1), "a=sendrecv", 1);
    expect(section(peer_offer, 1), "a=sendonly", 0);
    expect(section(peer_offer, 1), "a=ssrc:2702742670 cname:go2rtc", 1);
    assert(section(peer_offer, 2) == NULL);

    // Answer: the three sections of the offer, in the same sequence.
    char *answer = sdp_answer_for_remote(peer_answer, &ctx);
    assert(answer);
    expect(section(answer, -1), "a=group:BUNDLE 0 1 2", 1);
    expect(section(answer, 0), "m=video 9 UDP/TLS/RTP/SAVPF 96", 1);
    expect(section(answer, 0), "a=mid:0", 1);
    expect(section(answer, 0), "a=sendonly", 1);
    expect(section(answer, 0), "a=ssrc:1 cname:webrtc-h264", 1);
    expect(section(answer, 0), "a=rtcp-fb:96 nack", 1);
    expect(section(answer, 0), "a=rtcp-fb:96 nack pli", 1);
    expect(section(answer, 0), "a=rtcp-fb:96 ccm fir", 0);
    expect(section(answer, 0), "a=rtcp-fb:96 transport-cc", 0);
    expect(section(answer, 1), "m=audio 9 UDP/TLS/RTP/SAVPF 8", 1);
    expect(section(answer, 1), "a=mid:1", 1);
    expect(section(answer, 1), "a=sendonly", 1);
    expect(section(answer, 1), "a=ssrc:4 cname:EspSSpbA0", 1);
    expect(section(answer, 2), "m=audio 9 UDP/TLS/RTP/SAVPF 8", 1);
    expect(section(answer, 2), "a=mid:2", 1);
    expect(section(answer, 2), "a=recvonly", 1);
    expect(section(answer, 2), "a=rtpmap:8 PCMA/8000", 1);
    expect(section(answer, 2), "a=setup:active", 1);
    expect(section(answer, 2), "a=ssrc:4 cname:EspSSpbA0", 0);
    expect(section(answer, 2), "a=msid:esp_stream a0", 0);
    assert(strstr(section(answer, 2), "a=candidate") == NULL);
    assert(strstr(section(answer, 2), "a=ice-ufrag:") != NULL);
    assert(section(answer, 3) == NULL);
}

// An offer with one sendrecv audio section (a browser) keeps its layout.
static void test_single_audio(void)
{
    const char *offer =
        "v=0\r\na=group:BUNDLE a v\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 8\r\na=mid:a\r\na=sendrecv\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:v\r\na=recvonly\r\n";
    sdp_ctx_t ctx;

    char *peer_offer = sdp_offer_for_peer(offer, &ctx);
    assert(peer_offer);
    expect(section(peer_offer, -1), "a=group:BUNDLE 0 1", 1);
    expect(section(peer_offer, 0), "a=mid:0", 1);
    expect(section(peer_offer, 0), "a=sendrecv", 1);
    expect(section(peer_offer, 1), "a=mid:1", 1);
    assert(ctx.count == 2 && ctx.media[0].type == SDP_MEDIA_AUDIO && ctx.media[1].type == SDP_MEDIA_VIDEO);

    char *answer = sdp_answer_for_remote(read_file("test/esp_peer_answer.sdp"), &ctx);
    assert(answer);
    expect(section(answer, -1), "a=group:BUNDLE a v", 1);
    expect(section(answer, 0), "a=mid:a", 1);
    expect(section(answer, 0), "a=sendrecv", 1);
    expect(section(answer, 1), "a=mid:v", 1);
    expect(section(answer, 1), "a=sendonly", 1);
    assert(section(answer, 2) == NULL);
}

static void test_feedback(void)
{
    sdp_ctx_t ctx;
    char *offer = sdp_offer_for_peer("m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\na=mid:v\r\n"
                                     "a=rtcp-fb:97 nack\r\na=rtcp-fb:* nack pli\r\n", &ctx);
    assert(offer);
    free(offer);
    char *answer = sdp_answer_for_remote(read_file("test/esp_peer_answer.sdp"), &ctx);
    assert(answer);
    expect(answer, "a=rtcp-fb:96 nack", 0);
    expect(answer, "a=rtcp-fb:96 nack pli", 1);
    free(answer);
}

static void test_not_supported(void)
{
    sdp_ctx_t ctx;

    // Two audio sections with the same direction
    assert(sdp_offer_for_peer("v=0\r\nm=audio 9 X 8\r\na=mid:0\r\na=recvonly\r\n"
                              "m=audio 9 X 8\r\na=mid:1\r\na=recvonly\r\n", &ctx) == NULL);
    // Data channel
    assert(sdp_offer_for_peer("v=0\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=mid:0\r\n", &ctx) == NULL);
    // No media
    assert(sdp_offer_for_peer("v=0\r\n", &ctx) == NULL);
    // The answer has no audio section, but the offer has one
    assert(sdp_offer_for_peer("v=0\r\nm=audio 9 X 8\r\na=mid:0\r\n", &ctx) != NULL);
    assert(sdp_answer_for_remote("v=0\r\nm=video 9 X 96\r\na=mid:0\r\n", &ctx) == NULL);
}

static void test_g711(void)
{
    // Values from the ITU-T G.711 A-law table
    assert(g711_alaw_encode(0) == 0xD5 && g711_alaw_encode(-1) == 0x55);
    assert(g711_alaw_encode(32767) == 0xAA && g711_alaw_encode(-32768) == 0x2A);
    assert(g711_alaw_decode(0xD5) == 8 && g711_alaw_decode(0x55) == -8);
    assert(g711_alaw_decode(0xAA) == 32256 && g711_alaw_decode(0x2A) == -32256);

    for (int pcm = -32768; pcm <= 32767; pcm++) {
        int decoded = g711_alaw_decode(g711_alaw_encode(pcm));
        int error = abs(decoded - pcm);
        // The quantization step is 16 for small values and 1/16 of the value for large values.
        assert(error <= 8 + abs(pcm) / 16);
        assert(g711_alaw_encode(decoded) == g711_alaw_encode(pcm));
    }
}

int main(void)
{
    test_go2rtc();
    test_single_audio();
    test_feedback();
    test_not_supported();
    test_g711();
    printf("OK\n");
    return 0;
}
