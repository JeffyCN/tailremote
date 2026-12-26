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

#include "tr_tile.h"
#include "tr_media_vaapi.h"
#include "tr_media_gst.h"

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
    /* Monotonic timestamps (CLOCK_MONOTONIC us) for capture->encode->send telemetry */
    uint64_t capture_ts_us;
    uint64_t encode_done_ts_us;
} tr_media_frame;

typedef void (*tr_media_frame_cb)(void *user, const tr_media_frame *frame);
typedef void (*tr_media_log_cb)(void *user, const char *msg);
/* Optional raw BGRA hook fired on the capture thread after each successful
 * grab (mainly for diagnostics/tests; the host does not set it). */
typedef void (*tr_media_raw_frame_cb)(void *user, const uint8_t *bgra, int w, int h);

typedef enum {
    TR_MEDIA_OUT_H264 = 0,
    TR_MEDIA_OUT_TILES = 1
} tr_media_out_mode_t;

typedef int (*tr_media_tile_pkt_cb)(void *user,
                                    const uint8_t *pkt,
                                    size_t pkt_len,
                                    int is_keyframe,
                                    uint32_t frame_seq,
                                    uint16_t pkt_idx,
                                    uint16_t pkt_cnt);
typedef int (*tr_media_can_send_tiles_cb)(void *user,
                                          int *out_want_rgb565,
                                          uint32_t *out_pkt_cap);
typedef void (*tr_media_cursor_shape_cb)(void *user, const char *css_cursor);

/* Capture mode descriptor (window-following capture).
 *  - mode 0: legacy full-desktop capture from (0,0), size cap_w x cap_h.
 *  - mode 1: capture region == target window content bounds (root coords),
 *    followed every frame (move/resize), inset by _GTK_FRAME_EXTENTS so the
 *    app-drawn CSD shadow margins and rounded-corner notches are excluded. */
typedef struct {
    int mode;             /* 0 = desktop, 1 = window */
    char target[128];     /* active selector string ("" in desktop mode) */
    int x, y, w, h;       /* current capture rect, root coordinates */
    int target_available; /* 1 = desktop or mapped window rect valid, 0 = unmapped */
    int probe_rc;         /* 0 = ok/fresh, -2 = paused geometry probe timed out */
} tr_media_capture_info;

typedef struct {
    const char *display_name; /* e.g. ":99", NULL => $DISPLAY */
    int width;   /* capture width, 0 = screen width */
    int height;  /* capture height, 0 = screen height */
    int fps;     /* target fps, default 30 */
    int bitrate_kbps; /* initial bitrate, default 2000 */
    int keyint_sec;   /* max IDR interval seconds, default 2 */
    /* Window capture selector: NULL/"" = full desktop (legacy behavior).
     * "active"    : follow the EWMH active window (_NET_ACTIVE_WINDOW);
     * "0x1a2"/"418" : capture that fixed X window id;
     * "title:SUB" : first mapped window whose WM_NAME contains SUB. */
    const char *capture_window;
    tr_media_frame_cb on_frame;
    tr_media_raw_frame_cb on_raw_frame;
    tr_media_log_cb on_log;
    void *user;
    /* Idle CPU & dirty-gating controls (0 = legacy behavior for existing tests): */
    int start_paused;           /* 1 = initialize active=0 in tr_media_create */
    int skip_clean_frames;      /* 1 = capture/encode only on XDamage/geom/keyframe/keepalive */
    int idle_keepalive_ms;      /* when skip_clean_frames=1: 0 => 1000ms (1fps), <0 => strict 0fps */
    int enc_threads;            /* x264 i_threads: 0 => default 2 (clamped 1..4) */
    int disable_cursor_overlay; /* 1 = skip XFixes cursor overlay on captured frames */
    int track_cursor_moves;     /* 1 = wake static capture on external XQueryPointer motion */
    /* Compressed tile stream mode (0 = legacy H264 default for full backwards compat): */
    tr_media_out_mode_t out_mode;
    int tile_fps;               /* target fps in TILES mode: 0 => 60 */
    int tile_baked_cursor;      /* 1 = bake cursor into tiles, 0 = client HW cursor + shape sync */
    tr_media_tile_pkt_cb on_tile_packet;
    tr_media_can_send_tiles_cb can_send_tiles;
    tr_media_cursor_shape_cb on_cursor_shape;
    /* Hardware H.264 encoder selection (0 = AUTO / TR_MEDIA_ENCODER env) */
    tr_media_encoder_pref_t encoder_pref;
    int encoder_pref_set;       /* 1 = honor encoder_pref over TR_MEDIA_ENCODER env */
    int vaapi_timeout_ms;       /* 0 => default bounded GPU-hang timeout */
    int gst_timeout_ms;         /* 0 => default bounded GStreamer timeout */
} tr_media_config;

typedef struct {
    const char *active_encoder; /* immutable static string: "vaapi", "gst", "x264", "tiles" */
    int encoder_fatal;          /* 1 if strict HW encoder failed fatally in current session */
    uint64_t vaapi_fallbacks;   /* runtime hot-fallbacks from VAAPI to x264 */
    uint64_t gst_fallbacks;     /* runtime hot-fallbacks from GStreamer to x264 */
    uint64_t encoder_errors;    /* total encoder / BRC / health errors */
    uint64_t dropped_frames;    /* frames skipped during resize coalesce / fatal state */
    uint64_t last_cap_to_enc_us;/* last capture-to-encode latency in microseconds */
    char gst_element[64];       /* active/selected GStreamer element name, or "" */
    char last_error[128];       /* last encoder error message, or "" */
} tr_media_encoder_stats;

tr_media *tr_media_create(const tr_media_config *cfg);
int tr_media_start(tr_media *m); /* 0 ok */
void tr_media_stop(tr_media *m);
void tr_media_destroy(tr_media *m);

/* Viewer session demand gating & state introspection (thread-safe). */
void tr_media_set_active(tr_media *m, int active); /* 1 = wake & force IDR, 0 = hibernate */
int  tr_media_is_active(tr_media *m);              /* returns 0 or 1 */
int  tr_media_has_damage(tr_media *m);             /* 1 if XDamage extension is active */
int  tr_media_is_cursor_hidden(tr_media *m);       /* 1 if XFixesHideCursor is currently active */
void tr_media_notify_cursor_move(tr_media *m);     /* lock-free wake on pointer move */

/* Contract stubs: mirror tailrtc_config_t callbacks. Thread-safe. */
void tr_media_request_keyframe(tr_media *m); /* forces next frame IDR & wakes static poll */
void tr_media_set_target_bitrate(tr_media *m, uint32_t bitrate_bps);

/* Tile stream mode controls (thread-safe). */
void tr_media_set_out_mode(tr_media *m, tr_media_out_mode_t mode);
tr_media_out_mode_t tr_media_get_out_mode(tr_media *m);
void tr_media_reset_tile_session(tr_media *m);
void tr_media_notify_send_ready(tr_media *m);
void tr_media_set_tile_baked_cursor(tr_media *m, int baked);
void tr_media_set_tile_fps(tr_media *m, int fps);

/* Window capture mode (thread-safe, applies on the next captured frame).
 * selector: NULL/"" = full desktop (legacy); "active" | "0x<id>"/"<dec>"
 * | "title:SUB" = capture target window content bounds (see tr_media_config).
 * Returns 0 on accepted selector, -1 on malformed selector. */
int tr_media_set_capture_window(tr_media *m, const char *selector);

/* Current capture rect in root coordinates (thread-safe). In desktop mode
 * this is (0,0,cap_w,cap_h); in window mode the target window content
 * bounds. Returns 0 and fills outputs, -1 when unavailable. */
int tr_media_get_capture_bounds(tr_media *m, int *x, int *y, int *w, int *h);

/* Mode descriptor for status endpoints: mode, selector string, rect, target_available.
 * Returns 0 on success, -1 on bad args, -2 if paused geometry probe timed out. */
int tr_media_get_capture_info(tr_media *m, tr_media_capture_info *info);
int tr_media_probe_capture_info(tr_media *m, tr_media_capture_info *info, int timeout_ms);

/* Stats / introspection */
void tr_media_install_xerror_handler(void);
int tr_media_get_geometry(tr_media *m, int *w, int *h, int *dpi);
uint64_t tr_media_frames_captured(tr_media *m);
uint64_t tr_media_frames_encoded(tr_media *m);
/* Lock-free active encoder name ("vaapi", "x264", or "tiles") & stats snapshot. */
const char *tr_media_active_encoder_name(const tr_media *m);
int tr_media_get_encoder_stats(const tr_media *m, tr_media_encoder_stats *out);

/* Stride-aware BGRA -> I420 converter exposed for deterministic bit-exact tests. */
void tr_media_bgra_to_i420_strided(const uint8_t *bgra, int w, int h, int bgra_stride,
                                   uint8_t *y, int y_stride,
                                   uint8_t *u, int u_stride,
                                   uint8_t *v, int v_stride);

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
