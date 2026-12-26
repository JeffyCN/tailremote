/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media_gst.h - Runtime-loaded (dlopen) GStreamer H.264 HW encoder backend.
 *
 * Design invariants:
 *  - Zero compile-time GStreamer/GLib dependency: loads libglib-2.0.so.0,
 *    libgobject-2.0.so.0, libgstreamer-1.0.so.0, and libgstapp-1.0.so.0 via
 *    dlopen() at runtime. Hosts without GStreamer or without HW H.264 encoder
 *    elements compile cleanly and fall back to x264 automatically.
 *  - Every dlsym() lookup is NULL-checked and names the missing symbol in the
 *    returned error string; every pipeline error names the target element.
 *  - Decode-only GPU fast-reject: PID-scoped probe checks the ranked HW encode
 *    factories (mpph264enc > vah264enc > vaapih264enc > v4l2h264enc >
 *    nvh264enc) first and allocates ZERO pipelines when no factory is present.
 *    A bounded 500 ms 1-frame micro-smoke runs ONLY when a factory exists.
 *  - Bounded hang isolation (F-01): all blocking GStreamer pipeline calls run
 *    exclusively on a per-session worker thread. Callers wait on a
 *    CLOCK_MONOTONIC condvar with bounded timeout; on timeout the session is
 *    marked poisoned and torn down without blocking caller or concurrent
 *    pipeline state transitions.
 *  - Output contract: produces AnnexB H.264 access units with 4-byte start
 *    codes where every IDR carries SPS (7) + PPS (8) before IDR (5).
 */
#ifndef TR_MEDIA_GST_H
#define TR_MEDIA_GST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Allowed GStreamer encoder configuration ranges. */
#define TR_GST_MIN_WIDTH            64
#define TR_GST_MAX_WIDTH            4096
#define TR_GST_MIN_HEIGHT           64
#define TR_GST_MAX_HEIGHT           4096
#define TR_GST_MIN_FPS              1
#define TR_GST_MAX_FPS              120
#define TR_GST_MIN_BITRATE_KBPS     100
#define TR_GST_MAX_BITRATE_KBPS     50000
#define TR_GST_MIN_KEYINT           1
#define TR_GST_MAX_KEYINT           600
#define TR_GST_MIN_TIMEOUT_MS       20
#define TR_GST_MAX_TIMEOUT_MS       5000
#define TR_GST_DEFAULT_TIMEOUT_MS   250
#define TR_GST_SMOKE_TIMEOUT_MS     500
#define TR_GST_BRC_MIN_INTERVAL_MS  250

/* Negative error codes returned by tr_gst_enc_* APIs. */
#define TR_GST_OK                   0
#define TR_GST_ERR_INVALID         -1
#define TR_GST_ERR_UNAVAILABLE     -2
#define TR_GST_ERR_OPEN            -3
#define TR_GST_ERR_ENCODE          -4
#define TR_GST_ERR_BRC             -5
#define TR_GST_ERR_POISONED        -7
#define TR_GST_ERR_OOM             -8
#define TR_GST_ERR_TIMEOUT        -10

typedef struct tr_gst_enc tr_gst_enc;

typedef struct {
    int width;              /* even, [64, 4096] */
    int height;             /* even, [64, 4096] */
    int fps;                /* [1, 120] */
    int bitrate_kbps;       /* [100, 50000] */
    int keyint;             /* [1, 600] frames */
    int timeout_ms;         /* 0 => default (250ms or TR_GST_TIMEOUT_MS) */
    const char *element;    /* NULL => auto-probe / TR_GST_ENCODER */
} tr_gst_enc_config;

typedef struct {
    const uint8_t *data;    /* AnnexB AU owned by enc until next encode/close */
    size_t len;
    int is_keyframe;
    const uint8_t *sps;     /* pointer into data or cached SPS (AnnexB) */
    size_t sps_len;
    const uint8_t *pps;     /* pointer into data or cached PPS (AnnexB) */
    size_t pps_len;
} tr_gst_frame_out;

typedef struct {
    int available;          /* 1 if a HW H.264 GStreamer encoder passed smoke */
    int probed;             /* 1 if probe has run in current process */
    int factories_checked;  /* number of candidate factories checked */
    int smoke_ran;          /* 1 if 1-frame micro-smoke executed */
    uint64_t probe_us;      /* CLOCK_MONOTONIC probe duration in microseconds */
    uint64_t probe_ts_ms;   /* CLOCK_MONOTONIC timestamp of last probe */
    char element[64];       /* selected element name or "" */
    char reason[192];       /* "ok" or concise failure reason */
} tr_gst_probe_info;

/* Validate encoder configuration against schema ranges. Returns 0 on success. */
int tr_gst_validate_config(const tr_gst_enc_config *cfg,
                           char *err, size_t err_cap);

/* Cached static capability probe (PID-scoped; allocates zero pipelines if no
 * HW H.264 encoder factory exists). Pass force_refresh=0 for cached read. */
int tr_media_gst_probe(tr_gst_probe_info *out, int force_refresh);

/* Convenience wrapper returning cached availability (0 or 1). Safe for /status. */
int tr_media_gst_available(void);

/* Cached element name ("mpph264enc", "vah264enc", ...) or "". Safe for /status. */
const char *tr_media_gst_cached_element(void);

/* Reset cached probe state (primarily for fault-injection tests). */
void tr_media_gst_reset_probe_cache(void);

/* Open/close/encode lifecycle (all blocking GStreamer calls isolated on worker). */
tr_gst_enc *tr_gst_enc_open(const tr_gst_enc_config *cfg,
                            char *err, size_t err_cap);
void tr_gst_enc_close(tr_gst_enc *enc);

/* Schedule bitrate change (clamped, deduplicated, rate-limited). Returns 0 ok. */
int tr_gst_enc_set_bitrate(tr_gst_enc *enc, uint32_t bitrate_bps);

/* Encode one BGRA frame with bounded CLOCK_MONOTONIC timeout.
 * Returns 1 if output AU produced in *out, < 0 on error (TR_GST_ERR_*). */
int tr_gst_enc_encode(tr_gst_enc *enc,
                      const uint8_t *bgra, int bgra_stride,
                      int force_idr,
                      tr_gst_frame_out *out);

/* Introspection helpers (thread-safe). */
int tr_gst_enc_is_poisoned(const tr_gst_enc *enc);
const char *tr_gst_enc_last_error(const tr_gst_enc *enc);
const char *tr_gst_enc_element_name(const tr_gst_enc *enc);
uint64_t tr_gst_enc_brc_submit_count(const tr_gst_enc *enc);

#ifdef __cplusplus
}
#endif

#endif /* TR_MEDIA_GST_H */
