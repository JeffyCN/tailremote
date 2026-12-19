/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media.h - Linux media vertical slice for TailRemote.
 *
 * Contract (tailrtc.h):
 *  - produces encoded H264 AnnexB access units with 90kHz timestamps,
 *    SPS/PPS, and keyframe flag, ready for tailrtc_send_video_frame_ex().
 *  - provides on_target_bitrate / on_request_keyframe control points.
 *
 * Ownership:
 *  - Frame data passed to tr_media_frame_cb is owned by tr_media and is
 *    valid ONLY for the duration of the callback. Copy if you need it later.
 *  - SPS/PPS pointers point into the encoder's stable headers (valid until
 *    tr_media_destroy) or into the current frame buffer (valid during cb).
 *  - tr_media runs capture+encode on its own threads; callbacks fire on the
 *    encode thread. The callback MUST NOT call tr_media_destroy().
 *
 * Threading:
 *  - capture thread: XShm/XDamage grab -> BGRA frame -> ring handoff
 *  - encode thread: BGRA -> I420 -> x264 -> AnnexB callback
 *  - caller thread: create/start/stop/destroy + control calls (thread-safe)
 *
 * Timebase: monotonic clock, converted to 90kHz RTP timestamp (uint32 wrap).
 */
#ifndef TR_MEDIA_H
#define TR_MEDIA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tr_media tr_media;

typedef struct {
    /* AnnexB buffer (start codes). May contain SPS/PPS/SEI/IDR or P slices. */
    const uint8_t *data;
    size_t len;
    int is_keyframe; /* 1 = IDR */
    uint32_t pts_90khz; /* monotonic, wraps */
    /* Parameter sets (AnnexB NALUs without/with start code as produced by x264;
     * pointers valid during callback; may also be present inside data). */
    const uint8_t *sps;
    size_t sps_len;
    const uint8_t *pps;
    size_t pps_len;
    int width;
    int height;
} tr_media_frame;

typedef void (*tr_media_frame_cb)(void *user, const tr_media_frame *frame);
typedef void (*tr_media_log_cb)(void *user, const char *msg);

typedef struct {
    const char *display_name; /* e.g. ":99", NULL => $DISPLAY */
    int width;   /* capture width, 0 = screen width */
    int height;  /* capture height, 0 = screen height */
    int fps;     /* target fps, default 30 */
    int bitrate_kbps; /* initial bitrate, default 2000 */
    int keyint_sec;   /* max IDR interval seconds, default 2 */
    tr_media_frame_cb on_frame;
    tr_media_log_cb on_log;
    void *user;
} tr_media_config;

tr_media *tr_media_create(const tr_media_config *cfg);
int tr_media_start(tr_media *m); /* 0 ok */
void tr_media_stop(tr_media *m);
void tr_media_destroy(tr_media *m);

/* Contract stubs: mirror tailrtc_config_t callbacks. Thread-safe. */
void tr_media_request_keyframe(tr_media *m); /* forces next frame IDR */
void tr_media_set_target_bitrate(tr_media *m, uint32_t bitrate_bps);

/* Stats / introspection */
int tr_media_get_geometry(tr_media *m, int *w, int *h, int *dpi);
uint64_t tr_media_frames_captured(tr_media *m);
uint64_t tr_media_frames_encoded(tr_media *m);

/* --- Input injection --- */

typedef struct tr_input tr_input;

/* XTest path (works against Xvfb / any X server with XTEST). */
tr_input *tr_input_open_xtest(const char *display_name);
int tr_input_xtest_mouse_move(tr_input *in, int x, int y); /* 0 ok */
int tr_input_xtest_mouse_button(tr_input *in, unsigned int button, int down);
int tr_input_xtest_key(tr_input *in, unsigned int keysym, int down);
int tr_input_xtest_query_pointer(tr_input *in, int *x, int *y); /* self-test */
void tr_input_close(tr_input *in);

/* uinput path (Linux virtual input device). Requires /dev/uinput write access.
 * Returns NULL if unavailable; caller must mark unverified, not fake. */
tr_input *tr_input_open_uinput(const char *name);
int tr_input_uinput_mouse_move(tr_input *in, int dx, int dy);
int tr_input_uinput_mouse_button(tr_input *in, unsigned int button, int down);
int tr_input_uinput_key(tr_input *in, unsigned int linux_keycode, int down);
void tr_input_uinput_close(tr_input *in);

/* --- Audio (ALSA) --- */

typedef struct tr_m2_audio tr_m2_audio;

typedef struct {
    const uint8_t *data;
    size_t len; /* encoded opus bytes (or raw pcm if not encoded) */
    uint32_t pts_48khz;
} tr_m2_audio_packet;

typedef void (*tr_m2_audio_cb)(void *user, const tr_m2_audio_packet *pkt);

typedef struct {
    const char *device; /* e.g. "hw:Loopback,1,0" or "default" */
    unsigned int sample_rate; /* 48000 */
    unsigned int channels;    /* 2 */
    unsigned int frame_samples; /* 960 = 20ms @ 48k */
    tr_m2_audio_cb on_packet;
    void *user;
} tr_m2_audio_config;

/* Opens ALSA capture. Returns NULL if device unavailable (caller marks unverified). */
tr_m2_audio *tr_m2_audio_open(const tr_m2_audio_config *cfg);
int tr_m2_audio_start(tr_m2_audio *a);
void tr_m2_audio_stop(tr_m2_audio *a);
void tr_m2_audio_destroy(tr_m2_audio *a);

#ifdef __cplusplus
}
#endif

#endif /* TR_MEDIA_H */
