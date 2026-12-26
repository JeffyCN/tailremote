/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media_vaapi.h - Runtime-loaded (dlopen) VAAPI H.264 encoder backend.
 *
 * Design invariants:
 *  - Zero compile-time libva dependency: loads libva.so.2 and libva-drm.so.2
 *    via dlopen() at runtime. Hosts without VAAPI compile cleanly and fall
 *    back to x264 automatically.
 *  - Bounded GPU-hang isolation: all blocking libva calls execute exclusively
 *    on a per-session worker thread. The caller waits on a CLOCK_MONOTONIC
 *    condvar with a bounded per-frame timeout; on timeout the session is
 *    marked poisoned, the caller hot-falls back to x264 immediately, and
 *    vaTerminate() is never invoked concurrently from another thread.
 *  - Memory alignment contract:
 *      * BGRA input pointer must be 4-byte aligned (stride >= width * 4).
 *      * NV12 Y and UV destination planes are expected 16-byte aligned; if a
 *        driver returns unaligned pitches/offsets, a safe row-buffered write
 *        path is used while maintaining sequential writes for USWC memory.
 *  - Multi-process safety:
 *      * dlopen handles and VAAPI displays are strictly process-local; the
 *        cached probe tracks owner PID and resets across fork().
 *  - Output contract:
 *      * Produces AnnexB H.264 access units with 4-byte start codes; every
 *        IDR frame carries SPS (NAL type 7) + PPS (NAL type 8) before IDR (5).
 */
#ifndef TR_MEDIA_VAAPI_H
#define TR_MEDIA_VAAPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Allowed VAAPI configuration ranges (schema validation contract). */
#define TR_VAAPI_MIN_WIDTH         64
#define TR_VAAPI_MAX_WIDTH         4096
#define TR_VAAPI_MIN_HEIGHT        64
#define TR_VAAPI_MAX_HEIGHT        4096
#define TR_VAAPI_MIN_FPS           1
#define TR_VAAPI_MAX_FPS           120
#define TR_VAAPI_MIN_BITRATE_KBPS  100
#define TR_VAAPI_MAX_BITRATE_KBPS  50000
#define TR_VAAPI_MIN_KEYINT        1
#define TR_VAAPI_MAX_KEYINT        600
#define TR_VAAPI_MIN_TIMEOUT_MS    20
#define TR_VAAPI_MAX_TIMEOUT_MS    5000
#define TR_VAAPI_DEFAULT_TIMEOUT_MS 250
#define TR_VAAPI_DEFAULT_HEALTH_MS  60000
#define TR_VAAPI_BRC_MIN_INTERVAL_MS 250

/* Negative error codes returned by tr_vaapi_enc_* APIs. */
#define TR_VAAPI_OK                0
#define TR_VAAPI_ERR_INVALID      -1
#define TR_VAAPI_ERR_UNAVAILABLE  -2
#define TR_VAAPI_ERR_OPEN         -3
#define TR_VAAPI_ERR_ENCODE       -4
#define TR_VAAPI_ERR_BRC          -5
#define TR_VAAPI_ERR_HEALTH       -6
#define TR_VAAPI_ERR_POISONED     -7
#define TR_VAAPI_ERR_OOM          -8
#define TR_VAAPI_ERR_TIMEOUT      -10

typedef enum {
    TR_MEDIA_ENCODER_AUTO  = 0,
    TR_MEDIA_ENCODER_VAAPI = 1,
    TR_MEDIA_ENCODER_X264  = 2,
    TR_MEDIA_ENCODER_GST   = 3
} tr_media_encoder_pref_t;

typedef struct tr_vaapi_enc tr_vaapi_enc;

typedef struct {
    int width;              /* even, [64, 4096] */
    int height;             /* even, [64, 4096] */
    int fps;                /* [1, 120] */
    int bitrate_kbps;       /* [100, 50000] */
    int keyint;             /* [1, 600] frames */
    int timeout_ms;         /* 0 => default (250ms or TR_VAAPI_TIMEOUT_MS) */
    int health_interval_ms; /* 0 => default (60000ms or TR_VAAPI_HEALTH_INTERVAL_MS) */
    const char *device_path;/* NULL => TR_VAAPI_DEVICE or /dev/dri/renderD128 */
} tr_vaapi_enc_config;

typedef struct {
    const uint8_t *data;    /* AnnexB AU owned by enc until next encode/close */
    size_t len;
    int is_keyframe;
    const uint8_t *sps;     /* pointer into data or cached SPS (AnnexB) */
    size_t sps_len;
    const uint8_t *pps;     /* pointer into data or cached PPS (AnnexB) */
    size_t pps_len;
} tr_vaapi_frame_out;

typedef struct {
    int available;          /* 1 if H.264 VAAPI encode entrypoint is usable */
    int probed;             /* 1 if probe has run in current process */
    int profile;            /* chosen VAProfile enum value, or -1 */
    int entrypoint;         /* chosen VAEntrypoint enum value, or -1 */
    uint32_t rc_mode;       /* chosen VA_RC_* mask */
    uint64_t probe_ts_ms;   /* CLOCK_MONOTONIC timestamp of last probe */
    char device[128];       /* probed DRM render node path */
    char vendor[128];       /* vaQueryVendorString() or "" */
    char reason[128];       /* "ok" or concise failure reason */
} tr_vaapi_probe_info;

typedef struct {
    int has_sps;
    int has_pps;
    int has_idr;
    int has_non_idr;
    int sps_before_idr;
    int pps_before_idr;
    size_t nal_count;
    const uint8_t *sps;
    size_t sps_len;
    const uint8_t *pps;
    size_t pps_len;
} tr_vaapi_au_info;

/* Validate encoder configuration against schema ranges. Returns 0 on success. */
int tr_vaapi_validate_config(const tr_vaapi_enc_config *cfg,
                             char *err, size_t err_cap);

/* Validate AnnexB H.264 access unit bit-exact framing and NAL ordering.
 * Returns 0 on valid AU matching expect_keyframe contract, < 0 on error. */
int tr_vaapi_validate_annexb_au(const uint8_t *buf, size_t len,
                                int expect_keyframe,
                                tr_vaapi_au_info *out);

/* Parse encoder preference string ("auto"|"vaapi"|"x264").
 * Returns 0 on valid string, -1 otherwise. */
int tr_vaapi_parse_encoder_pref(const char *s, tr_media_encoder_pref_t *out);

/* Cached static capability probe (process-local, closes all FDs before return).
 * Pass force_refresh=0 for cached read, force_refresh=1 to re-probe device. */
int tr_media_vaapi_probe(tr_vaapi_probe_info *out, int force_refresh);

/* Convenience wrapper returning cached availability (0 or 1). Does NOT open FDs
 * once cached; safe to query from status endpoints. */
int tr_media_vaapi_available(void);

/* Reset cached probe state (primarily for fault-injection tests). */
void tr_media_vaapi_reset_probe_cache(void);

/* Stride-aware BGRA -> NV12 converter matching BT.601 coefficients of
 * tr_media_bgra_to_i420_strided. Writes sequentially for USWC safety. */
void tr_vaapi_bgra_to_nv12_strided(const uint8_t *bgra, int w, int h,
                                   int bgra_stride,
                                   uint8_t *y_dst, int y_stride,
                                   uint8_t *uv_dst, int uv_stride);

/* Open/close/encode lifecycle (all blocking libva calls isolated on worker). */
tr_vaapi_enc *tr_vaapi_enc_open(const tr_vaapi_enc_config *cfg,
                                char *err, size_t err_cap);
void tr_vaapi_enc_close(tr_vaapi_enc *enc);

/* Schedule bitrate change (clamped, deduplicated, rate-limited). Does not hold
 * external locks or call libva synchronously. Returns 0 on success, < 0 on err. */
int tr_vaapi_enc_set_bitrate(tr_vaapi_enc *enc, uint32_t bitrate_bps);

/* Encode one BGRA frame with bounded CLOCK_MONOTONIC timeout.
 * bgra_stride must be >= width * 4; bgra should be 4-byte aligned.
 * Returns 1 if output AU produced in *out, < 0 on error (TR_VAAPI_ERR_*). */
int tr_vaapi_enc_encode(tr_vaapi_enc *enc,
                        const uint8_t *bgra, int bgra_stride,
                        int force_idr,
                        tr_vaapi_frame_out *out);

/* Introspection helpers (thread-safe). */
int tr_vaapi_enc_is_poisoned(const tr_vaapi_enc *enc);
const char *tr_vaapi_enc_last_error(const tr_vaapi_enc *enc);
uint64_t tr_vaapi_enc_brc_submit_count(const tr_vaapi_enc *enc);
uint64_t tr_vaapi_enc_health_check_count(const tr_vaapi_enc *enc);
uint64_t tr_vaapi_enc_unaligned_count(const tr_vaapi_enc *enc);

#ifdef __cplusplus
}
#endif

#endif /* TR_MEDIA_VAAPI_H */
