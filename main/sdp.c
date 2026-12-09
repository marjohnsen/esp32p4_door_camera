#include "sdp.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_MEDIA 8  // Media sections that the parser accepts

typedef struct {
    const char *start;  // First character of the "m=" line
    const char *end;    // One after the last character of the section
    bool        audio;
    bool        video;
    char        dir;    // 's' sendonly, 'r' recvonly, 'i' inactive, 'b' sendrecv
    char        mid[SDP_MID_LEN];
} media_t;

typedef struct {
    const char *session_end;  // One after the last character of the session part
    int         count;
    media_t     media[MAX_MEDIA];
} layout_t;

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} out_t;

// Length of the line at s, including its line end.
static size_t line_len(const char *s, const char *end)
{
    const char *nl = memchr(s, '\n', end - s);
    return nl ? (size_t)(nl - s) + 1 : (size_t)(end - s);
}

static bool has_prefix(const char *s, size_t len, const char *prefix)
{
    size_t n = strlen(prefix);
    return len >= n && memcmp(s, prefix, n) == 0;
}

// True if the line is exactly `attr`, without a value.
static bool is_attr(const char *s, size_t len, const char *attr)
{
    size_t n = strlen(attr);
    return has_prefix(s, len, attr) && (len == n || s[n] == '\r' || s[n] == '\n');
}

// esp_peer advertises additional feedback modes unconditionally. The sender
// implements generic NACK and PLI. RFC 4585 requires the answer to select
// feedback from the offer for the same payload type (or its wildcard).
enum { FB_NACK = 1, FB_PLI = 2, FB_ANY_PT = 128 };

static unsigned feedback(const char *s, size_t len, unsigned *pt)
{
    const char *end = s + len;
    if (!has_prefix(s, len, "a=rtcp-fb:")) {
        return 0;
    }
    s += sizeof("a=rtcp-fb:") - 1;
    if (s < end && *s == '*') {
        *pt = FB_ANY_PT;
        s++;
    } else {
        if (s == end || *s < '0' || *s > '9') {
            return 0;
        }
        *pt = 0;
        while (s < end && *s >= '0' && *s <= '9') {
            *pt = *pt * 10 + (*s++ - '0');
            if (*pt >= FB_ANY_PT) {
                return 0;
            }
        }
    }
    if (s == end || *s++ != ' ') {
        return 0;
    }
    if (is_attr(s, end - s, "nack")) {
        return FB_NACK;
    }
    return is_attr(s, end - s, "nack pli") ? FB_PLI : 0;
}

static char direction_of(const char *s, size_t len)
{
    if (is_attr(s, len, "a=sendonly")) {
        return 's';
    }
    if (is_attr(s, len, "a=recvonly")) {
        return 'r';
    }
    if (is_attr(s, len, "a=sendrecv")) {
        return 'b';
    }
    if (is_attr(s, len, "a=inactive")) {
        return 'i';
    }
    return 0;
}

static bool parse_layout(const char *sdp, layout_t *layout)
{
    const char *end = sdp + strlen(sdp);
    media_t *m = NULL;

    memset(layout, 0, sizeof(*layout));
    layout->session_end = end;
    for (const char *s = sdp; s < end;) {
        size_t len = line_len(s, end);
        if (has_prefix(s, len, "m=")) {
            if (layout->count == MAX_MEDIA) {
                return false;
            }
            if (m) {
                m->end = s;
            } else {
                layout->session_end = s;
            }
            m = &layout->media[layout->count++];
            m->start = s;
            m->end = end;
            m->audio = has_prefix(s, len, "m=audio");
            m->video = has_prefix(s, len, "m=video");
            m->dir = 'b';
        } else if (m && has_prefix(s, len, "a=mid:")) {
            size_t n = strcspn(s + 6, "\r\n");
            if (n >= sizeof(m->mid) || s + 6 + n > end) {
                return false;
            }
            memcpy(m->mid, s + 6, n);
        } else if (m && direction_of(s, len)) {
            m->dir = direction_of(s, len);
        }
        s += len;
    }
    return layout->count > 0;
}

static void out_add(out_t *out, const char *s, size_t len)
{
    if (out->len + len < out->cap) {
        memcpy(out->buf + out->len, s, len);
        out->len += len;
        out->buf[out->len] = '\0';
    }
}

static void out_line(out_t *out, const char *key, const char *value)
{
    out_add(out, key, strlen(key));
    out_add(out, value, strlen(value));
    out_add(out, "\r\n", 2);
}

// Copies the session part. The BUNDLE group is replaced by `bundle`.
static void copy_session(out_t *out, const char *sdp, const layout_t *layout, const char *bundle)
{
    for (const char *s = sdp; s < layout->session_end;) {
        size_t len = line_len(s, layout->session_end);
        if (has_prefix(s, len, "a=group:BUNDLE")) {
            out_line(out, "a=group:BUNDLE", bundle);
        } else {
            out_add(out, s, len);
        }
        s += len;
    }
}

// Copies a media section. If mid or dir is not NULL, it replaces the value in
// the section. If strip_source is true, the lines that identify the sender
// and the ICE candidates are removed.
static void copy_media(out_t *out, const media_t *m, const char *mid, const char *dir, bool strip_source,
                       const sdp_ctx_t *answer_ctx)
{
    bool dir_done = false;

    for (const char *s = m->start; s < m->end;) {
        size_t len = line_len(s, m->end);
        if (answer_ctx && has_prefix(s, len, "a=rtcp-fb:")) {
            unsigned pt = 0;
            unsigned mode = feedback(s, len, &pt);
            if (m->video && mode &&
                (mode & (answer_ctx->video_feedback[pt] | answer_ctx->video_feedback[FB_ANY_PT]))) {
                out_add(out, s, len);
            }
        } else if (mid && has_prefix(s, len, "a=mid:")) {
            out_line(out, "a=mid:", mid);
        } else if (dir && direction_of(s, len)) {
            out_line(out, "a=", dir);
            dir_done = true;
        } else if (strip_source && (has_prefix(s, len, "a=ssrc") || has_prefix(s, len, "a=msid:") ||
                                    has_prefix(s, len, "a=candidate:") ||
                                    has_prefix(s, len, "a=end-of-candidates"))) {
            // Removed
        } else {
            out_add(out, s, len);
        }
        s += len;
    }
    if (dir && !dir_done) {
        out_line(out, "a=", dir);
    }
}

static bool out_init(out_t *out, const char *in)
{
    out->len = 0;
    out->cap = 2 * strlen(in) + 256;
    out->buf = malloc(out->cap);
    if (out->buf) {
        out->buf[0] = '\0';
    }
    return out->buf != NULL;
}

char *sdp_offer_for_peer(const char *offer, sdp_ctx_t *ctx)
{
    layout_t layout;
    int mic = -1, talk = -1, audio_count = 0, video_count = 0;

    memset(ctx, 0, sizeof(*ctx));
    if (!parse_layout(offer, &layout) || layout.count > SDP_MAX_MEDIA) {
        return NULL;
    }
    for (int i = 0; i < layout.count; i++) {
        const media_t *m = &layout.media[i];
        if (!m->audio && !m->video) {
            return NULL;
        }
        ctx->media[i].type = m->audio ? SDP_MEDIA_AUDIO : SDP_MEDIA_VIDEO;
        strcpy(ctx->media[i].mid, m->mid);
        audio_count += m->audio;
        video_count += m->video;
        if (m->video) {
            for (const char *s = m->start; s < m->end;) {
                size_t len = line_len(s, m->end);
                unsigned pt = 0;
                unsigned mode = feedback(s, len, &pt);
                if (mode) {
                    ctx->video_feedback[pt] |= mode;
                }
                s += len;
            }
        }
        // "recvonly" in the offer: the remote side receives, the camera sends.
        if (m->audio && m->dir == 'r') {
            mic = i;
        } else if (m->audio && m->dir == 's') {
            talk = i;
        }
    }
    ctx->count = layout.count;
    if (video_count > 1 || audio_count > 2 || (audio_count == 2 && (mic < 0 || talk < 0))) {
        return NULL;
    }
    if (audio_count == 2) {
        ctx->media[mic].type = SDP_MEDIA_AUDIO_MIC;
        ctx->media[talk].type = SDP_MEDIA_AUDIO_TALK;
    } else {
        mic = -1;
    }

    // esp_peer does not get the microphone section. The talkback section
    // becomes sendrecv. The talkback section is used because it contains the
    // SSRC of the audio that the remote side sends.
    // esp_peer only answers correctly if the mid values are 0, 1, ... in the
    // sequence of the sections, thus the sections get these values.
    out_t out;
    char mid[SDP_MID_LEN];
    char bundle[SDP_MAX_MEDIA * (SDP_MID_LEN + 1)] = "";
    int count = layout.count - (mic >= 0);
    if (!out_init(&out, offer)) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        snprintf(mid, sizeof(mid), " %d", i);
        strcat(bundle, mid);
    }
    copy_session(&out, offer, &layout, bundle);
    for (int i = 0, index = 0; i < layout.count; i++) {
        if (i == mic) {
            continue;
        }
        snprintf(mid, sizeof(mid), "%d", index++);
        copy_media(&out, &layout.media[i], mid, ctx->media[i].type == SDP_MEDIA_AUDIO_TALK ? "sendrecv" : NULL, false, NULL);
    }
    return out.buf;
}

char *sdp_answer_for_remote(const char *answer, const sdp_ctx_t *ctx)
{
    layout_t layout;
    const media_t *audio = NULL;
    const media_t *video = NULL;

    if (!parse_layout(answer, &layout)) {
        return NULL;
    }
    for (int i = 0; i < layout.count; i++) {
        if (layout.media[i].audio && !audio) {
            audio = &layout.media[i];
        } else if (layout.media[i].video && !video) {
            video = &layout.media[i];
        }
    }

    // The sections are written in the sequence and with the mid values of
    // the offer. For separate microphone and talkback sections, the audio
    // section of esp_peer is written two times: one section on which the
    // camera only sends, and one section on which the camera only receives.
    out_t out;
    char bundle[SDP_MAX_MEDIA * (SDP_MID_LEN + 1)] = "";
    if (!out_init(&out, answer)) {
        return NULL;
    }
    for (int i = 0; i < ctx->count; i++) {
        strcat(bundle, " ");
        strcat(bundle, ctx->media[i].mid);
    }
    copy_session(&out, answer, &layout, bundle);
    for (int i = 0; i < ctx->count; i++) {
        sdp_media_type_t type = ctx->media[i].type;
        const media_t *m = type == SDP_MEDIA_VIDEO ? video : audio;
        if (m == NULL) {
            free(out.buf);
            return NULL;
        }
        copy_media(&out, m, ctx->media[i].mid,
                   type == SDP_MEDIA_AUDIO_MIC ? "sendonly" : type == SDP_MEDIA_AUDIO_TALK ? "recvonly" : NULL,
                   type == SDP_MEDIA_AUDIO_TALK, ctx);
    }
    return out.buf;
}
