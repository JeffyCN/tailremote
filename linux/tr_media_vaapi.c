/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media_vaapi.c - Self-contained runtime dlopen VAAPI H.264 encoder with
 *                    dedicated worker thread, CLOCK_MONOTONIC hang timeout,
 *                    poison isolation, packed SPS/PPS AnnexB generation,
 *                    coalesced BRC updates, and periodic health checks.
 */
#define _GNU_SOURCE
#include "tr_media_vaapi.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* =========================================================================
 * Self-contained libva 2.x ABI definitions (verified bit-exact vs va.h 2.x)
 * ========================================================================= */

typedef void *VADisplay;
typedef int VAStatus;
typedef unsigned int VAGenericID;
typedef VAGenericID VAConfigID;
typedef VAGenericID VAContextID;
typedef VAGenericID VASurfaceID;
typedef VAGenericID VABufferID;
typedef VAGenericID VAImageID;
typedef void (*VAGenericFunc)(void);

#define VA_PADDING_LOW                  4
#define VA_STATUS_SUCCESS               0x00000000
#define VA_INVALID_ID                   0xffffffffu
#define VA_INVALID_SURFACE              VA_INVALID_ID

#define VA_RT_FORMAT_YUV420             0x00000001u
#define VA_FOURCC_NV12                  0x3231564eu
#define VA_LSB_FIRST                    1

#define VAProfileH264Main               6
#define VAProfileH264High               7
#define VAProfileH264ConstrainedBaseline 13

#define VAEntrypointEncSlice            6
#define VAEntrypointEncSliceLP          8

#define VAConfigAttribRTFormat          0
#define VAConfigAttribRateControl       5
#define VAConfigAttribEncPackedHeaders  10
#define VAConfigAttribEncMaxRefFrames   13

#define VA_RC_NONE                      0x00000001u
#define VA_RC_CBR                       0x00000002u
#define VA_RC_VBR                       0x00000004u
#define VA_RC_CQP                       0x00000010u

#define VA_ENC_PACKED_HEADER_SEQUENCE   0x00000001u
#define VA_ENC_PACKED_HEADER_PICTURE    0x00000002u
#define VA_ENC_PACKED_HEADER_SLICE      0x00000004u

#define VAEncPackedHeaderSequence       1u
#define VAEncPackedHeaderPicture        2u
#define VAEncPackedHeaderSlice          3u
#define VAEncPackedHeaderRawData        4u

#define VAEncCodedBufferType                 21
#define VAEncSequenceParameterBufferType     22
#define VAEncPictureParameterBufferType      23
#define VAEncSliceParameterBufferType        24
#define VAEncPackedHeaderParameterBufferType 25
#define VAEncPackedHeaderDataBufferType      26
#define VAEncMiscParameterBufferType         27

#define VAEncMiscParameterTypeFrameRate      0
#define VAEncMiscParameterTypeRateControl    1
#define VAEncMiscParameterTypeHRD            5

#define VASurfaceAttribPixelFormat           1
#define VAGenericValueTypeInteger            1
#define VA_SURFACE_ATTRIB_SETTABLE           0x00000002u

#define VA_PICTURE_H264_INVALID              0x00000001u
#define VA_PICTURE_H264_SHORT_TERM_REFERENCE 0x00000008u

#define VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK 0x200u
#define VA_PROGRESSIVE                       0x00000001u

typedef struct {
    int type;
    uint32_t value;
} tr_VAConfigAttrib;

typedef struct {
    int type;
    union {
        int32_t i;
        float f;
        void *p;
        VAGenericFunc fn;
    } value;
} tr_VAGenericValue;

typedef struct {
    int type;
    uint32_t flags;
    tr_VAGenericValue value;
} tr_VASurfaceAttrib;

typedef struct {
    uint32_t fourcc;
    uint32_t byte_order;
    uint32_t bits_per_pixel;
    uint32_t depth;
    uint32_t red_mask;
    uint32_t green_mask;
    uint32_t blue_mask;
    uint32_t alpha_mask;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAImageFormat;

typedef struct {
    VAImageID image_id;
    tr_VAImageFormat format;
    VABufferID buf;
    uint16_t width;
    uint16_t height;
    uint32_t data_size;
    uint32_t num_planes;
    uint32_t pitches[3];
    uint32_t offsets[3];
    int32_t num_palette_entries;
    int32_t entry_bytes;
    int8_t component_order[4];
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAImage;

typedef struct {
    uint32_t size;
    uint32_t bit_offset;
    uint32_t status;
    uint32_t reserved;
    void *buf;
    void *next;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VACodedBufferSegment;

typedef struct {
    uint32_t type;
    uint32_t bit_length;
    uint8_t has_emulation_bytes;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAEncPackedHeaderParameterBuffer;

typedef struct {
    int type;
    uint32_t data[];
} tr_VAEncMiscParameterBuffer;

typedef struct {
    uint32_t bits_per_second;
    uint32_t target_percentage;
    uint32_t window_size;
    uint32_t initial_qp;
    uint32_t min_qp;
    uint32_t basic_unit_size;
    union {
        struct {
            uint32_t reset : 1;
            uint32_t disable_frame_skip : 1;
            uint32_t disable_bit_stuffing : 1;
            uint32_t mb_rate_control : 4;
            uint32_t temporal_id : 8;
            uint32_t cfs_I_frames : 1;
            uint32_t enable_parallel_brc : 1;
            uint32_t enable_dynamic_scaling : 1;
            uint32_t frame_tolerance_mode : 2;
            uint32_t reserved : 12;
        } bits;
        uint32_t value;
    } rc_flags;
    uint32_t ICQ_quality_factor;
    uint32_t max_qp;
    uint32_t quality_factor;
    uint32_t target_frame_size;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAEncMiscParameterRateControl;

typedef struct {
    uint32_t framerate;
    union {
        struct {
            uint32_t temporal_id : 8;
            uint32_t reserved : 24;
        } bits;
        uint32_t value;
    } framerate_flags;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAEncMiscParameterFrameRate;

typedef struct {
    uint32_t initial_buffer_fullness;
    uint32_t buffer_size;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAEncMiscParameterHRD;

typedef struct {
    VASurfaceID picture_id;
    uint32_t frame_idx;
    uint32_t flags;
    int32_t TopFieldOrderCnt;
    int32_t BottomFieldOrderCnt;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAPictureH264;

typedef struct {
    uint8_t seq_parameter_set_id;
    uint8_t level_idc;
    uint32_t intra_period;
    uint32_t intra_idr_period;
    uint32_t ip_period;
    uint32_t bits_per_second;
    uint32_t max_num_ref_frames;
    uint16_t picture_width_in_mbs;
    uint16_t picture_height_in_mbs;
    union {
        struct {
            uint32_t chroma_format_idc : 2;
            uint32_t frame_mbs_only_flag : 1;
            uint32_t mb_adaptive_frame_field_flag : 1;
            uint32_t seq_scaling_matrix_present_flag : 1;
            uint32_t direct_8x8_inference_flag : 1;
            uint32_t log2_max_frame_num_minus4 : 4;
            uint32_t pic_order_cnt_type : 2;
            uint32_t log2_max_pic_order_cnt_lsb_minus4 : 4;
            uint32_t delta_pic_order_always_zero_flag : 1;
            uint32_t reserved : 15;
        } bits;
        uint32_t value;
    } seq_fields;
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    uint8_t num_ref_frames_in_pic_order_cnt_cycle;
    int32_t offset_for_non_ref_pic;
    int32_t offset_for_top_to_bottom_field;
    int32_t offset_for_ref_frame[256];
    uint8_t frame_cropping_flag;
    uint32_t frame_crop_left_offset;
    uint32_t frame_crop_right_offset;
    uint32_t frame_crop_top_offset;
    uint32_t frame_crop_bottom_offset;
    uint8_t vui_parameters_present_flag;
    union {
        struct {
            uint32_t aspect_ratio_info_present_flag : 1;
            uint32_t timing_info_present_flag : 1;
            uint32_t bitstream_restriction_flag : 1;
            uint32_t log2_max_mv_length_horizontal : 5;
            uint32_t log2_max_mv_length_vertical : 5;
            uint32_t fixed_frame_rate_flag : 1;
            uint32_t low_delay_hrd_flag : 1;
            uint32_t motion_vectors_over_pic_boundaries_flag : 1;
            uint32_t reserved : 16;
        } bits;
        uint32_t value;
    } vui_fields;
    uint8_t aspect_ratio_idc;
    uint32_t sar_width;
    uint32_t sar_height;
    uint32_t num_units_in_tick;
    uint32_t time_scale;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAEncSequenceParameterBufferH264;

typedef struct {
    tr_VAPictureH264 CurrPic;
    tr_VAPictureH264 ReferenceFrames[16];
    VABufferID coded_buf;
    uint8_t pic_parameter_set_id;
    uint8_t seq_parameter_set_id;
    uint8_t last_picture;
    uint16_t frame_num;
    uint8_t pic_init_qp;
    uint8_t num_ref_idx_l0_active_minus1;
    uint8_t num_ref_idx_l1_active_minus1;
    int8_t chroma_qp_index_offset;
    int8_t second_chroma_qp_index_offset;
    union {
        struct {
            uint32_t idr_pic_flag : 1;
            uint32_t reference_pic_flag : 2;
            uint32_t entropy_coding_mode_flag : 1;
            uint32_t weighted_pred_flag : 1;
            uint32_t weighted_bipred_idc : 2;
            uint32_t constrained_intra_pred_flag : 1;
            uint32_t transform_8x8_mode_flag : 1;
            uint32_t deblocking_filter_control_present_flag : 1;
            uint32_t redundant_pic_cnt_present_flag : 1;
            uint32_t pic_order_present_flag : 1;
            uint32_t pic_scaling_matrix_present_flag : 1;
            uint32_t reserved : 19;
        } bits;
        uint32_t value;
    } pic_fields;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAEncPictureParameterBufferH264;

typedef struct {
    uint32_t macroblock_address;
    uint32_t num_macroblocks;
    VABufferID macroblock_info;
    uint8_t slice_type;
    uint8_t pic_parameter_set_id;
    uint16_t idr_pic_id;
    uint16_t pic_order_cnt_lsb;
    int32_t delta_pic_order_cnt_bottom;
    int32_t delta_pic_order_cnt[2];
    uint8_t direct_spatial_mv_pred_flag;
    uint8_t num_ref_idx_active_override_flag;
    uint8_t num_ref_idx_l0_active_minus1;
    uint8_t num_ref_idx_l1_active_minus1;
    tr_VAPictureH264 RefPicList0[32];
    tr_VAPictureH264 RefPicList1[32];
    uint8_t luma_log2_weight_denom;
    uint8_t chroma_log2_weight_denom;
    uint8_t luma_weight_l0_flag;
    signed short luma_weight_l0[32];
    signed short luma_offset_l0[32];
    uint8_t chroma_weight_l0_flag;
    signed short chroma_weight_l0[32][2];
    signed short chroma_offset_l0[32][2];
    uint8_t luma_weight_l1_flag;
    signed short luma_weight_l1[32];
    signed short luma_offset_l1[32];
    uint8_t chroma_weight_l1_flag;
    signed short chroma_weight_l1[32][2];
    signed short chroma_offset_l1[32][2];
    uint8_t cabac_init_idc;
    int8_t slice_qp_delta;
    uint8_t disable_deblocking_filter_idc;
    int8_t slice_alpha_c0_offset_div2;
    int8_t slice_beta_offset_div2;
    uint32_t va_reserved[VA_PADDING_LOW];
} tr_VAEncSliceParameterBufferH264;

/* Compile-time ABI sanity checks against libva 2.x LP64/ILP32 layout */
_Static_assert(sizeof(tr_VAConfigAttrib) == 8, "VAConfigAttrib size mismatch");
_Static_assert(sizeof(tr_VAImageFormat) == 48, "VAImageFormat size mismatch");
_Static_assert(sizeof(tr_VAImage) == 120, "VAImage size mismatch");
_Static_assert(sizeof(tr_VAEncPackedHeaderParameterBuffer) == 28, "PackedHdr size mismatch");
_Static_assert(sizeof(tr_VAEncMiscParameterRateControl) == 60, "MiscRC size mismatch");
_Static_assert(sizeof(tr_VAEncMiscParameterFrameRate) == 24, "MiscFR size mismatch");
_Static_assert(sizeof(tr_VAEncMiscParameterHRD) == 24, "MiscHRD size mismatch");
_Static_assert(sizeof(tr_VAPictureH264) == 36, "VAPictureH264 size mismatch");
_Static_assert(sizeof(tr_VAEncSequenceParameterBufferH264) == 1132, "SeqH264 size mismatch");
_Static_assert(sizeof(tr_VAEncPictureParameterBufferH264) == 648, "PicH264 size mismatch");
_Static_assert(sizeof(tr_VAEncSliceParameterBufferH264) == 3140, "SliceH264 size mismatch");
_Static_assert(offsetof(tr_VAEncSequenceParameterBufferH264, vui_fields) == 1092, "Seq vui_fields");
_Static_assert(offsetof(tr_VAEncPictureParameterBufferH264, pic_fields) == 628, "Pic pic_fields");
_Static_assert(offsetof(tr_VAEncSliceParameterBufferH264, slice_qp_delta) == 3119, "Slice qp");

/* =========================================================================
 * Runtime dlopen function table (process-local, PID-checked)
 * ========================================================================= */

typedef struct {
    void *h_va;
    void *h_drm;
    pid_t pid;
    char libva_path[256];
    char libva_drm_path[256];

    VADisplay (*vaGetDisplayDRM)(int fd);
    VAStatus (*vaInitialize)(VADisplay dpy, int *major, int *minor);
    VAStatus (*vaTerminate)(VADisplay dpy);
    const char *(*vaQueryVendorString)(VADisplay dpy);
    VAStatus (*vaQueryConfigEntrypoints)(VADisplay dpy, int profile, int *eps, int *num);
    VAStatus (*vaGetConfigAttributes)(VADisplay dpy, int profile, int ep,
                                      tr_VAConfigAttrib *attribs, int num);
    VAStatus (*vaCreateConfig)(VADisplay dpy, int profile, int ep,
                               tr_VAConfigAttrib *attribs, int num, VAConfigID *cfg);
    VAStatus (*vaDestroyConfig)(VADisplay dpy, VAConfigID cfg);
    VAStatus (*vaCreateSurfaces)(VADisplay dpy, unsigned int format,
                                 unsigned int w, unsigned int h,
                                 VASurfaceID *surfs, unsigned int num,
                                 tr_VASurfaceAttrib *attribs, unsigned int num_attribs);
    VAStatus (*vaDestroySurfaces)(VADisplay dpy, VASurfaceID *surfs, int num);
    VAStatus (*vaCreateContext)(VADisplay dpy, VAConfigID cfg,
                                int w, int h, int flag,
                                VASurfaceID *targets, int num_targets,
                                VAContextID *ctx);
    VAStatus (*vaDestroyContext)(VADisplay dpy, VAContextID ctx);
    VAStatus (*vaCreateBuffer)(VADisplay dpy, VAContextID ctx, int type,
                               unsigned int size, unsigned int num_elements,
                               void *data, VABufferID *buf);
    VAStatus (*vaDestroyBuffer)(VADisplay dpy, VABufferID buf);
    VAStatus (*vaMapBuffer)(VADisplay dpy, VABufferID buf, void **pbuf);
    VAStatus (*vaUnmapBuffer)(VADisplay dpy, VABufferID buf);
    VAStatus (*vaBeginPicture)(VADisplay dpy, VAContextID ctx, VASurfaceID target);
    VAStatus (*vaRenderPicture)(VADisplay dpy, VAContextID ctx,
                                VABufferID *bufs, int num_bufs);
    VAStatus (*vaEndPicture)(VADisplay dpy, VAContextID ctx);
    VAStatus (*vaSyncSurface)(VADisplay dpy, VASurfaceID target);
    VAStatus (*vaDeriveImage)(VADisplay dpy, VASurfaceID surf, tr_VAImage *img);
    VAStatus (*vaCreateImage)(VADisplay dpy, tr_VAImageFormat *fmt,
                              int w, int h, tr_VAImage *img);
    VAStatus (*vaDestroyImage)(VADisplay dpy, VAImageID img);
    VAStatus (*vaPutImage)(VADisplay dpy, VASurfaceID surf, VAImageID img,
                           int sx, int sy, unsigned int sw, unsigned int sh,
                           int dx, int dy, unsigned int dw, unsigned int dh);
    VAStatus (*vaQueryImageFormats)(VADisplay dpy, tr_VAImageFormat *fmts, int *num);
    int (*vaMaxNumImageFormats)(VADisplay dpy);
} tr_va_api_t;

static pthread_mutex_t g_va_probe_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_va_api_t g_va_api;
static int g_va_api_loaded = 0;
static tr_vaapi_probe_info g_probe_cache;
static pid_t g_probe_pid = 0;

static uint64_t va_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint64_t va_now_ms(void) {
    return va_now_us() / 1000ull;
}

static void va_set_err(char *err, size_t cap, const char *msg) {
    if (!err || cap == 0) return;
    snprintf(err, cap, "%s", msg ? msg : "unknown error");
}

static void va_unload_api_locked(void) {
    if (g_va_api.h_drm) { dlclose(g_va_api.h_drm); g_va_api.h_drm = NULL; }
    if (g_va_api.h_va)  { dlclose(g_va_api.h_va);  g_va_api.h_va = NULL; }
    memset(&g_va_api, 0, sizeof(g_va_api));
    g_va_api_loaded = 0;
}

static int va_load_api_locked(tr_va_api_t *out, char *err, size_t err_cap) {
    pid_t self = getpid();
    const char *env_va = getenv("TR_VAAPI_LIBVA");
    const char *env_drm = getenv("TR_VAAPI_LIBVA_DRM");
    const char *p_va = (env_va && env_va[0]) ? env_va : "libva.so.2";
    const char *p_drm = (env_drm && env_drm[0]) ? env_drm : "libva-drm.so.2";

    if (g_va_api_loaded && g_va_api.pid == self &&
        strcmp(g_va_api.libva_path, p_va) == 0 &&
        strcmp(g_va_api.libva_drm_path, p_drm) == 0) {
        *out = g_va_api;
        return 0;
    }

    va_unload_api_locked();

    void *h_va = dlopen(p_va, RTLD_NOW | RTLD_LOCAL);
    if (!h_va) {
        va_set_err(err, err_cap, "dlopen libva.so.2 failed");
        return -1;
    }
    void *h_drm = dlopen(p_drm, RTLD_NOW | RTLD_LOCAL);
    if (!h_drm) {
        dlclose(h_va);
        va_set_err(err, err_cap, "dlopen libva-drm.so.2 failed");
        return -1;
    }

    tr_va_api_t api;
    memset(&api, 0, sizeof(api));
    api.h_va = h_va;
    api.h_drm = h_drm;
    api.pid = self;
    snprintf(api.libva_path, sizeof(api.libva_path), "%s", p_va);
    snprintf(api.libva_drm_path, sizeof(api.libva_drm_path), "%s", p_drm);

#define LOAD_SYM(handle, field, symname) do { \
    void *s_ = dlsym((handle), (symname)); \
    if (!s_) { \
        dlclose(h_drm); dlclose(h_va); \
        va_set_err(err, err_cap, "missing libva symbol: " symname); \
        return -1; \
    } \
    memcpy(&(api.field), &s_, sizeof(s_)); \
} while (0)

    LOAD_SYM(h_drm, vaGetDisplayDRM,          "vaGetDisplayDRM");
    LOAD_SYM(h_va,  vaInitialize,             "vaInitialize");
    LOAD_SYM(h_va,  vaTerminate,              "vaTerminate");
    LOAD_SYM(h_va,  vaQueryVendorString,      "vaQueryVendorString");
    LOAD_SYM(h_va,  vaQueryConfigEntrypoints, "vaQueryConfigEntrypoints");
    LOAD_SYM(h_va,  vaGetConfigAttributes,    "vaGetConfigAttributes");
    LOAD_SYM(h_va,  vaCreateConfig,           "vaCreateConfig");
    LOAD_SYM(h_va,  vaDestroyConfig,          "vaDestroyConfig");
    LOAD_SYM(h_va,  vaCreateSurfaces,         "vaCreateSurfaces");
    LOAD_SYM(h_va,  vaDestroySurfaces,        "vaDestroySurfaces");
    LOAD_SYM(h_va,  vaCreateContext,          "vaCreateContext");
    LOAD_SYM(h_va,  vaDestroyContext,         "vaDestroyContext");
    LOAD_SYM(h_va,  vaCreateBuffer,           "vaCreateBuffer");
    LOAD_SYM(h_va,  vaDestroyBuffer,          "vaDestroyBuffer");
    LOAD_SYM(h_va,  vaMapBuffer,              "vaMapBuffer");
    LOAD_SYM(h_va,  vaUnmapBuffer,            "vaUnmapBuffer");
    LOAD_SYM(h_va,  vaBeginPicture,           "vaBeginPicture");
    LOAD_SYM(h_va,  vaRenderPicture,          "vaRenderPicture");
    LOAD_SYM(h_va,  vaEndPicture,             "vaEndPicture");
    LOAD_SYM(h_va,  vaSyncSurface,            "vaSyncSurface");
    LOAD_SYM(h_va,  vaDeriveImage,            "vaDeriveImage");
    LOAD_SYM(h_va,  vaCreateImage,            "vaCreateImage");
    LOAD_SYM(h_va,  vaDestroyImage,           "vaDestroyImage");
    LOAD_SYM(h_va,  vaPutImage,               "vaPutImage");
    LOAD_SYM(h_va,  vaQueryImageFormats,      "vaQueryImageFormats");
    LOAD_SYM(h_va,  vaMaxNumImageFormats,     "vaMaxNumImageFormats");
#undef LOAD_SYM

    g_va_api = api;
    g_va_api_loaded = 1;
    *out = api;
    return 0;
}

/* =========================================================================
 * Schema validation & AnnexB validator (F-13)
 * ========================================================================= */

int tr_vaapi_validate_config(const tr_vaapi_enc_config *cfg,
                             char *err, size_t err_cap) {
    if (!cfg) {
        va_set_err(err, err_cap, "null vaapi config");
        return TR_VAAPI_ERR_INVALID;
    }
    if (cfg->width < TR_VAAPI_MIN_WIDTH || cfg->width > TR_VAAPI_MAX_WIDTH ||
        (cfg->width & 1) != 0) {
        va_set_err(err, err_cap, "invalid width (must be even in [64,4096])");
        return TR_VAAPI_ERR_INVALID;
    }
    if (cfg->height < TR_VAAPI_MIN_HEIGHT || cfg->height > TR_VAAPI_MAX_HEIGHT ||
        (cfg->height & 1) != 0) {
        va_set_err(err, err_cap, "invalid height (must be even in [64,4096])");
        return TR_VAAPI_ERR_INVALID;
    }
    if (cfg->fps < TR_VAAPI_MIN_FPS || cfg->fps > TR_VAAPI_MAX_FPS) {
        va_set_err(err, err_cap, "invalid fps (must be in [1,120])");
        return TR_VAAPI_ERR_INVALID;
    }
    if (cfg->bitrate_kbps < TR_VAAPI_MIN_BITRATE_KBPS ||
        cfg->bitrate_kbps > TR_VAAPI_MAX_BITRATE_KBPS) {
        va_set_err(err, err_cap, "invalid bitrate_kbps (must be in [100,50000])");
        return TR_VAAPI_ERR_INVALID;
    }
    if (cfg->keyint < TR_VAAPI_MIN_KEYINT || cfg->keyint > TR_VAAPI_MAX_KEYINT) {
        va_set_err(err, err_cap, "invalid keyint (must be in [1,600])");
        return TR_VAAPI_ERR_INVALID;
    }
    if (cfg->timeout_ms != 0 &&
        (cfg->timeout_ms < TR_VAAPI_MIN_TIMEOUT_MS ||
         cfg->timeout_ms > TR_VAAPI_MAX_TIMEOUT_MS)) {
        va_set_err(err, err_cap, "invalid timeout_ms (must be 0 or [20,5000])");
        return TR_VAAPI_ERR_INVALID;
    }
    return TR_VAAPI_OK;
}

int tr_vaapi_parse_encoder_pref(const char *s, tr_media_encoder_pref_t *out) {
    if (!out) return -1;
    if (!s || !s[0] || strcasecmp(s, "auto") == 0) {
        *out = TR_MEDIA_ENCODER_AUTO;
        return 0;
    }
    if (strcasecmp(s, "vaapi") == 0) {
        *out = TR_MEDIA_ENCODER_VAAPI;
        return 0;
    }
    if (strcasecmp(s, "gst") == 0) {
        *out = TR_MEDIA_ENCODER_GST;
        return 0;
    }
    if (strcasecmp(s, "x264") == 0) {
        *out = TR_MEDIA_ENCODER_X264;
        return 0;
    }
    return -1;
}

static size_t va_find_start_code(const uint8_t *buf, size_t len, size_t pos,
                                 size_t *sc_len) {
    for (size_t i = pos; i + 3 <= len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0) {
            if (buf[i + 2] == 1) {
                *sc_len = 3;
                return i;
            }
            if (i + 4 <= len && buf[i + 2] == 0 && buf[i + 3] == 1) {
                *sc_len = 4;
                return i;
            }
        }
    }
    *sc_len = 0;
    return len;
}

int tr_vaapi_validate_annexb_au(const uint8_t *buf, size_t len,
                                int expect_keyframe,
                                tr_vaapi_au_info *out) {
    tr_vaapi_au_info info;
    memset(&info, 0, sizeof(info));
    if (!buf || len < 5) return TR_VAAPI_ERR_INVALID;

    size_t sc_len = 0;
    size_t pos = va_find_start_code(buf, len, 0, &sc_len);
    if (pos != 0 || sc_len == 0) return TR_VAAPI_ERR_INVALID;

    int seen_idr = 0;
    while (pos < len) {
        size_t nal_start = pos + sc_len;
        if (nal_start >= len) return TR_VAAPI_ERR_INVALID;
        size_t next_sc_len = 0;
        size_t next_pos = va_find_start_code(buf, len, nal_start, &next_sc_len);
        size_t nal_len = next_pos - nal_start;
        if (nal_len == 0) return TR_VAAPI_ERR_INVALID;

        uint8_t ntype = buf[nal_start] & 0x1fu;
        info.nal_count++;
        if (ntype == 7) {
            info.has_sps = 1;
            if (!seen_idr) info.sps_before_idr = 1;
            if (!info.sps) { info.sps = buf + nal_start; info.sps_len = nal_len; }
        } else if (ntype == 8) {
            info.has_pps = 1;
            if (!seen_idr) info.pps_before_idr = 1;
            if (!info.pps) { info.pps = buf + nal_start; info.pps_len = nal_len; }
        } else if (ntype == 5) {
            info.has_idr = 1;
            seen_idr = 1;
        } else if (ntype == 1) {
            info.has_non_idr = 1;
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }

    if (out) *out = info;

    if (info.nal_count == 0) return TR_VAAPI_ERR_INVALID;
    if (expect_keyframe) {
        if (!info.has_sps || !info.has_pps || !info.has_idr ||
            !info.sps_before_idr || !info.pps_before_idr) {
            return TR_VAAPI_ERR_INVALID;
        }
    } else {
        if (!info.has_idr && !info.has_non_idr) {
            return TR_VAAPI_ERR_INVALID;
        }
    }
    return TR_VAAPI_OK;
}

/* =========================================================================
 * BGRA -> NV12 color conversion (BT.601, sequential writes for USWC, F-07)
 * ========================================================================= */

static inline uint8_t va_clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

void tr_vaapi_bgra_to_nv12_strided(const uint8_t *bgra, int w, int h,
                                   int bgra_stride,
                                   uint8_t *y_dst, int y_stride,
                                   uint8_t *uv_dst, int uv_stride) {
    if (!bgra || !y_dst || !uv_dst || w <= 0 || h <= 0) return;

    /* Pass 1: sequential Y plane writes (USWC write-combining friendly) */
    for (int j = 0; j < h; j++) {
        const uint8_t *src = bgra + (size_t)j * (size_t)bgra_stride;
        uint8_t *yrow = y_dst + (size_t)j * (size_t)y_stride;
        for (int i = 0; i < w; i++) {
            int b = src[i * 4 + 0];
            int g = src[i * 4 + 1];
            int r = src[i * 4 + 2];
            yrow[i] = va_clamp_u8(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        }
    }

    /* Pass 2: sequential interleaved UV plane writes */
    for (int j = 0; j < h; j += 2) {
        const uint8_t *src = bgra + (size_t)j * (size_t)bgra_stride;
        uint8_t *uvrow = uv_dst + (size_t)(j >> 1) * (size_t)uv_stride;
        for (int i = 0; i < w; i += 2) {
            int b = src[i * 4 + 0];
            int g = src[i * 4 + 1];
            int r = src[i * 4 + 2];
            uvrow[i + 0] = va_clamp_u8(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            uvrow[i + 1] = va_clamp_u8(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
    }
}

/* =========================================================================
 * Minimal H.264 AnnexB SPS / PPS Exp-Golomb writer (for packed VAAPI headers)
 * ========================================================================= */

typedef struct {
    uint8_t buf[128];
    size_t bit_len;
} va_bs_t;

static void bs_put_bits(va_bs_t *bs, uint32_t val, int nbits) {
    for (int i = nbits - 1; i >= 0; i--) {
        size_t byte_idx = bs->bit_len >> 3;
        int bit_idx = 7 - (int)(bs->bit_len & 7);
        if (byte_idx >= sizeof(bs->buf)) return;
        if (bit_idx == 7) bs->buf[byte_idx] = 0;
        if ((val >> i) & 1u) bs->buf[byte_idx] |= (uint8_t)(1u << bit_idx);
        bs->bit_len++;
    }
}

static void bs_put_ue(va_bs_t *bs, uint32_t val) {
    uint32_t v = val + 1u;
    int bits = 0;
    for (uint32_t t = v; t > 1u; t >>= 1) bits++;
    bs_put_bits(bs, 0u, bits);
    bs_put_bits(bs, v, bits + 1);
}

static void bs_put_se(va_bs_t *bs, int32_t val) {
    uint32_t mapped = (val <= 0) ? (uint32_t)(-2 * val) : (uint32_t)(2 * val - 1);
    bs_put_ue(bs, mapped);
}

static void bs_put_rbsp_trailing(va_bs_t *bs) {
    bs_put_bits(bs, 1u, 1);
    while ((bs->bit_len & 7u) != 0) bs_put_bits(bs, 0u, 1);
}

/* Wrap raw RBSP bytes with 4-byte AnnexB start code + 0x03 emulation prevention */
static size_t va_rbsp_to_annexb(uint8_t nal_hdr, const uint8_t *rbsp, size_t rbsp_len,
                                uint8_t *out, size_t out_cap) {
    if (out_cap < 5) return 0;
    size_t o = 0;
    out[o++] = 0x00; out[o++] = 0x00; out[o++] = 0x00; out[o++] = 0x01;
    out[o++] = nal_hdr;
    int zeros = 0;
    for (size_t i = 0; i < rbsp_len; i++) {
        uint8_t b = rbsp[i];
        if (zeros == 2 && b <= 0x03u) {
            if (o + 2 > out_cap) return 0;
            out[o++] = 0x03u;
            zeros = 0;
        }
        if (o + 1 > out_cap) return 0;
        out[o++] = b;
        zeros = (b == 0x00u) ? (zeros + 1) : 0;
    }
    return o;
}

static uint8_t va_pick_h264_level(int w, int h, int fps) {
    uint64_t mbs = (uint64_t)((w + 15) / 16) * (uint64_t)((h + 15) / 16);
    uint64_t mbps = mbs * (uint64_t)fps;
    if (mbs <= 3600 && mbps <= 108000) return 31;  /* 3.1 (720p30) */
    if (mbs <= 8192 && mbps <= 245760) return 40;  /* 4.0 (1080p30) */
    if (mbs <= 8704 && mbps <= 522240) return 42;  /* 4.2 (1080p60) */
    return 51;                                     /* 5.1 (4K) */
}

static size_t va_build_sps_annexb(int profile, int w, int h, int fps,
                                  uint8_t *out, size_t out_cap) {
    va_bs_t bs;
    memset(&bs, 0, sizeof(bs));

    uint8_t profile_idc = 66;
    uint8_t constraint_flags = 0xc0u; /* constraint_set0_flag | constraint_set1_flag */
    if (profile == VAProfileH264Main) {
        profile_idc = 77;
        constraint_flags = 0x40u;
    } else if (profile == VAProfileH264High) {
        profile_idc = 100;
        constraint_flags = 0x00u;
    }

    uint8_t level_idc = va_pick_h264_level(w, h, fps);
    uint32_t mb_w = (uint32_t)((w + 15) / 16);
    uint32_t mb_h = (uint32_t)((h + 15) / 16);
    uint32_t crop_r = (mb_w * 16u - (uint32_t)w) / 2u;
    uint32_t crop_b = (mb_h * 16u - (uint32_t)h) / 2u;

    bs_put_bits(&bs, profile_idc, 8);
    bs_put_bits(&bs, constraint_flags, 8);
    bs_put_bits(&bs, level_idc, 8);
    bs_put_ue(&bs, 0); /* seq_parameter_set_id */

    if (profile_idc == 100) {
        bs_put_ue(&bs, 1); /* chroma_format_idc = 4:2:0 */
        bs_put_ue(&bs, 0); /* bit_depth_luma_minus8 */
        bs_put_ue(&bs, 0); /* bit_depth_chroma_minus8 */
        bs_put_bits(&bs, 0, 1); /* qpprime_y_zero_transform_bypass_flag */
        bs_put_bits(&bs, 0, 1); /* seq_scaling_matrix_present_flag */
    }

    bs_put_ue(&bs, 0); /* log2_max_frame_num_minus4 (max_frame_num=16) */
    bs_put_ue(&bs, 2); /* pic_order_cnt_type = 2 (no B frames, zero reorder) */
    bs_put_ue(&bs, 1); /* max_num_ref_frames = 1 */
    bs_put_bits(&bs, 0, 1); /* gaps_in_frame_num_value_allowed_flag */
    bs_put_ue(&bs, mb_w - 1u);
    bs_put_ue(&bs, mb_h - 1u);
    bs_put_bits(&bs, 1, 1); /* frame_mbs_only_flag = 1 */
    bs_put_bits(&bs, 1, 1); /* direct_8x8_inference_flag = 1 */

    if (crop_r > 0 || crop_b > 0) {
        bs_put_bits(&bs, 1, 1); /* frame_cropping_flag */
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, crop_r);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, crop_b);
    } else {
        bs_put_bits(&bs, 0, 1);
    }

    /* VUI: timing_info + bitstream_restriction (max_num_reorder_frames=0) */
    bs_put_bits(&bs, 1, 1); /* vui_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* aspect_ratio_info_present_flag */
    bs_put_bits(&bs, 0, 1); /* overscan_info_present_flag */
    bs_put_bits(&bs, 0, 1); /* video_signal_type_present_flag */
    bs_put_bits(&bs, 0, 1); /* chroma_loc_info_present_flag */
    bs_put_bits(&bs, 1, 1); /* timing_info_present_flag */
    bs_put_bits(&bs, 1u, 32); /* num_units_in_tick */
    bs_put_bits(&bs, (uint32_t)(fps * 2), 32); /* time_scale */
    bs_put_bits(&bs, 1, 1); /* fixed_frame_rate_flag */
    bs_put_bits(&bs, 0, 1); /* nal_hrd_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* vcl_hrd_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* pic_struct_present_flag */
    bs_put_bits(&bs, 1, 1); /* bitstream_restriction_flag */
    bs_put_bits(&bs, 1, 1); /* motion_vectors_over_pic_boundaries_flag */
    bs_put_ue(&bs, 0); /* max_bytes_per_pic_denom */
    bs_put_ue(&bs, 0); /* max_bits_per_mb_denom */
    bs_put_ue(&bs, 11); /* log2_max_mv_length_horizontal */
    bs_put_ue(&bs, 11); /* log2_max_mv_length_vertical */
    bs_put_ue(&bs, 0); /* max_num_reorder_frames = 0 (low latency) */
    bs_put_ue(&bs, 1); /* max_dec_frame_buffering = 1 */
    bs_put_rbsp_trailing(&bs);

    return va_rbsp_to_annexb(0x67u, bs.buf, bs.bit_len >> 3, out, out_cap);
}

static size_t va_build_pps_annexb(int profile, uint8_t *out, size_t out_cap) {
    va_bs_t bs;
    memset(&bs, 0, sizeof(bs));
    int cabac = (profile == VAProfileH264Main || profile == VAProfileH264High) ? 1 : 0;

    bs_put_ue(&bs, 0); /* pic_parameter_set_id */
    bs_put_ue(&bs, 0); /* seq_parameter_set_id */
    bs_put_bits(&bs, (uint32_t)cabac, 1); /* entropy_coding_mode_flag */
    bs_put_bits(&bs, 0, 1); /* bottom_field_pic_order_in_frame_present_flag */
    bs_put_ue(&bs, 0); /* num_slice_groups_minus1 */
    bs_put_ue(&bs, 0); /* num_ref_idx_l0_default_active_minus1 */
    bs_put_ue(&bs, 0); /* num_ref_idx_l1_default_active_minus1 */
    bs_put_bits(&bs, 0, 1); /* weighted_pred_flag */
    bs_put_bits(&bs, 0, 2); /* weighted_bipred_idc */
    bs_put_se(&bs, 0); /* pic_init_qp_minus26 */
    bs_put_se(&bs, 0); /* pic_init_qs_minus26 */
    bs_put_se(&bs, 0); /* chroma_qp_index_offset */
    bs_put_bits(&bs, 1, 1); /* deblocking_filter_control_present_flag */
    bs_put_bits(&bs, 0, 1); /* constrained_intra_pred_flag */
    bs_put_bits(&bs, 0, 1); /* redundant_pic_cnt_present_flag */
    if (profile == VAProfileH264High) {
        bs_put_bits(&bs, 0, 1); /* transform_8x8_mode_flag */
        bs_put_bits(&bs, 0, 1); /* pic_scaling_matrix_present_flag */
        bs_put_se(&bs, 0); /* second_chroma_qp_index_offset */
    }
    bs_put_rbsp_trailing(&bs);

    return va_rbsp_to_annexb(0x68u, bs.buf, bs.bit_len >> 3, out, out_cap);
}

/* =========================================================================
 * Profile/entrypoint selection & cached static probe (F-08, F-12)
 * ========================================================================= */

static int va_select_profile_ep(const tr_va_api_t *api, VADisplay dpy,
                                int *out_profile, int *out_ep,
                                uint32_t *out_rc, uint32_t *out_packed) {
    static const int profiles[] = {
        VAProfileH264ConstrainedBaseline,
        VAProfileH264Main,
        VAProfileH264High
    };
    static const int eps[] = {
        VAEntrypointEncSliceLP,
        VAEntrypointEncSlice
    };

    for (size_t pi = 0; pi < sizeof(profiles) / sizeof(profiles[0]); pi++) {
        int ep_list[32];
        int num_ep = 0;
        if (api->vaQueryConfigEntrypoints(dpy, profiles[pi], ep_list, &num_ep) != VA_STATUS_SUCCESS ||
            num_ep <= 0) {
            continue;
        }
        for (size_t ei = 0; ei < sizeof(eps) / sizeof(eps[0]); ei++) {
            int found = 0;
            for (int k = 0; k < num_ep && k < 32; k++) {
                if (ep_list[k] == eps[ei]) { found = 1; break; }
            }
            if (!found) continue;

            tr_VAConfigAttrib attribs[3];
            memset(attribs, 0, sizeof(attribs));
            attribs[0].type = VAConfigAttribRTFormat;
            attribs[1].type = VAConfigAttribRateControl;
            attribs[2].type = VAConfigAttribEncPackedHeaders;
            if (api->vaGetConfigAttributes(dpy, profiles[pi], eps[ei], attribs, 3) != VA_STATUS_SUCCESS) {
                continue;
            }
            if ((attribs[0].value & VA_RT_FORMAT_YUV420) == 0) continue;

            uint32_t rc = VA_RC_CBR;
            if (attribs[1].value & VA_RC_CBR) rc = VA_RC_CBR;
            else if (attribs[1].value & VA_RC_VBR) rc = VA_RC_VBR;
            else if (attribs[1].value & VA_RC_CQP) rc = VA_RC_CQP;
            else continue;

            *out_profile = profiles[pi];
            *out_ep = eps[ei];
            *out_rc = rc;
            *out_packed = (attribs[2].value == VA_INVALID_ID) ? 0u : attribs[2].value;
            return 0;
        }
    }
    return -1;
}

static const char *va_default_device(void) {
    const char *env = getenv("TR_VAAPI_DEVICE");
    return (env && env[0]) ? env : "/dev/dri/renderD128";
}

void tr_media_vaapi_reset_probe_cache(void) {
    pthread_mutex_lock(&g_va_probe_mu);
    memset(&g_probe_cache, 0, sizeof(g_probe_cache));
    g_probe_pid = 0;
    pthread_mutex_unlock(&g_va_probe_mu);
}

int tr_media_vaapi_probe(tr_vaapi_probe_info *out, int force_refresh) {
    pid_t self = getpid();
    pthread_mutex_lock(&g_va_probe_mu);
    if (!force_refresh && g_probe_cache.probed && g_probe_pid == self) {
        if (out) *out = g_probe_cache;
        int avail = g_probe_cache.available;
        pthread_mutex_unlock(&g_va_probe_mu);
        return avail ? 0 : TR_VAAPI_ERR_UNAVAILABLE;
    }

    tr_vaapi_probe_info info;
    memset(&info, 0, sizeof(info));
    info.probed = 1;
    info.profile = -1;
    info.entrypoint = -1;
    info.probe_ts_ms = va_now_ms();
    const char *dev = va_default_device();
    snprintf(info.device, sizeof(info.device), "%s", dev);

    tr_va_api_t api;
    char errbuf[128] = {0};
    if (va_load_api_locked(&api, errbuf, sizeof(errbuf)) != 0) {
        snprintf(info.reason, sizeof(info.reason), "%s", errbuf);
        g_probe_cache = info;
        g_probe_pid = self;
        if (out) *out = info;
        pthread_mutex_unlock(&g_va_probe_mu);
        return TR_VAAPI_ERR_UNAVAILABLE;
    }

    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        snprintf(info.reason, sizeof(info.reason), "open %.80s failed (errno=%d)", dev, errno);
        g_probe_cache = info;
        g_probe_pid = self;
        if (out) *out = info;
        pthread_mutex_unlock(&g_va_probe_mu);
        return TR_VAAPI_ERR_UNAVAILABLE;
    }

    VADisplay dpy = api.vaGetDisplayDRM(fd);
    if (!dpy) {
        close(fd);
        snprintf(info.reason, sizeof(info.reason), "vaGetDisplayDRM returned NULL");
        g_probe_cache = info;
        g_probe_pid = self;
        if (out) *out = info;
        pthread_mutex_unlock(&g_va_probe_mu);
        return TR_VAAPI_ERR_UNAVAILABLE;
    }

    int major = 0, minor = 0;
    VAStatus st = api.vaInitialize(dpy, &major, &minor);
    if (st != VA_STATUS_SUCCESS) {
        api.vaTerminate(dpy);
        close(fd);
        snprintf(info.reason, sizeof(info.reason), "vaInitialize failed (%d)", st);
        g_probe_cache = info;
        g_probe_pid = self;
        if (out) *out = info;
        pthread_mutex_unlock(&g_va_probe_mu);
        return TR_VAAPI_ERR_UNAVAILABLE;
    }

    const char *vendor = api.vaQueryVendorString(dpy);
    if (vendor) snprintf(info.vendor, sizeof(info.vendor), "%s", vendor);

    int prof = -1, ep = -1;
    uint32_t rc = 0, packed = 0;
    if (va_select_profile_ep(&api, dpy, &prof, &ep, &rc, &packed) == 0) {
        info.available = 1;
        info.profile = prof;
        info.entrypoint = ep;
        info.rc_mode = rc;
        snprintf(info.reason, sizeof(info.reason), "ok");
    } else {
        snprintf(info.reason, sizeof(info.reason), "no H264 VAAPI encode entrypoint");
    }

    api.vaTerminate(dpy);
    close(fd);

    g_probe_cache = info;
    g_probe_pid = self;
    if (out) *out = info;
    pthread_mutex_unlock(&g_va_probe_mu);
    return info.available ? 0 : TR_VAAPI_ERR_UNAVAILABLE;
}

int tr_media_vaapi_available(void) {
    tr_vaapi_probe_info info;
    if (tr_media_vaapi_probe(&info, 0) != 0) return 0;
    return info.available ? 1 : 0;
}

/* =========================================================================
 * Per-session VAAPI worker thread & bounded hang-isolation engine (F-01..F-07)
 * ========================================================================= */

typedef enum {
    VA_CMD_NONE = 0,
    VA_CMD_OPEN = 1,
    VA_CMD_ENCODE = 2,
    VA_CMD_SHUTDOWN = 3
} va_cmd_t;

struct tr_vaapi_enc {
    tr_vaapi_enc_config cfg;
    char device_path[128];
    tr_va_api_t api;
    int timeout_ms;
    int health_interval_ms;

    /* Worker synchronization (CLOCK_MONOTONIC condvars) */
    pthread_mutex_t mu;
    pthread_cond_t req_cv;
    pthread_cond_t done_cv;
    pthread_t worker;
    int worker_started;

    /* Active request fields (owned by caller until req_seq advances, then worker) */
    va_cmd_t cmd;
    uint64_t req_seq;
    uint64_t done_seq;
    int cmd_rc;
    char cmd_err[128];
    char caller_err[128];

    /* Encode job input snapshot (copied into worker-private buffer before signal
     * so poisoned caller teardown never causes worker UAF on caller memory) */
    uint8_t *in_bgra;
    size_t in_bgra_cap;
    int in_stride;
    int in_force_idr;

    /* Output AnnexB buffer (filled by worker, read by caller after done_seq) */
    uint8_t *out_buf;
    size_t out_cap;
    size_t out_len;
    int out_is_keyframe;
    uint8_t sps_buf[128];
    size_t sps_len;
    uint8_t pps_buf[64];
    size_t pps_len;

    /* Poison / detached teardown flags (F-01) */
    int poisoned;
    int detached_cleanup;

    /* Rate-control target state (atomic / mu protected, F-06) */
    uint32_t want_bps;
    uint32_t applied_bps;
    uint64_t last_brc_submit_us;
    uint64_t brc_submit_count;

    /* Health & alignment telemetry (F-02, F-07) */
    uint64_t last_health_ms;
    uint64_t health_check_count;
    uint64_t unaligned_count;

    /* Worker-exclusive libva resources (NEVER touched from caller thread!) */
    int drm_fd;
    VADisplay dpy;
    int profile;
    int entrypoint;
    uint32_t rc_mode;
    uint32_t packed_hdr_caps;
    VAConfigID config_id;
    VAContextID context_id;
    VASurfaceID in_surfs[2];
    VASurfaceID ref_surfs[2];
    VABufferID coded_buf;
    uint32_t coded_buf_size;
    int cur_slot;
    int ref_slot;
    int have_ref;
    uint64_t frame_num;
    uint16_t idr_pic_id;
    uint8_t *nv12_y_tmp;
    uint8_t *nv12_uv_tmp;
    tr_VAImageFormat nv12_fmt;
    int have_nv12_fmt;
};

static int va_cond_timedwait_deadline(pthread_cond_t *cv, pthread_mutex_t *mu,
                                      uint64_t deadline_us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(deadline_us / 1000000ull);
    ts.tv_nsec = (long)((deadline_us % 1000000ull) * 1000ull);
    int rc = pthread_cond_timedwait(cv, mu, &ts);
    return (rc == ETIMEDOUT) ? -1 : 0;
}

static void va_worker_teardown_hw(tr_vaapi_enc *e) {
    if (e->dpy) {
        if (e->coded_buf != VA_INVALID_ID) {
            e->api.vaDestroyBuffer(e->dpy, e->coded_buf);
            e->coded_buf = VA_INVALID_ID;
        }
        if (e->context_id != VA_INVALID_ID) {
            e->api.vaDestroyContext(e->dpy, e->context_id);
            e->context_id = VA_INVALID_ID;
        }
        if (e->in_surfs[0] != VA_INVALID_SURFACE) {
            e->api.vaDestroySurfaces(e->dpy, e->in_surfs, 2);
            e->in_surfs[0] = VA_INVALID_SURFACE;
            e->in_surfs[1] = VA_INVALID_SURFACE;
        }
        if (e->ref_surfs[0] != VA_INVALID_SURFACE) {
            e->api.vaDestroySurfaces(e->dpy, e->ref_surfs, 2);
            e->ref_surfs[0] = VA_INVALID_SURFACE;
            e->ref_surfs[1] = VA_INVALID_SURFACE;
        }
        if (e->config_id != VA_INVALID_ID) {
            e->api.vaDestroyConfig(e->dpy, e->config_id);
            e->config_id = VA_INVALID_ID;
        }
        e->api.vaTerminate(e->dpy);
        e->dpy = NULL;
    }
    if (e->drm_fd >= 0) {
        close(e->drm_fd);
        e->drm_fd = -1;
    }
    free(e->nv12_y_tmp); e->nv12_y_tmp = NULL;
    free(e->nv12_uv_tmp); e->nv12_uv_tmp = NULL;
}

static int va_worker_open_hw(tr_vaapi_enc *e) {
    e->drm_fd = open(e->device_path, O_RDWR | O_CLOEXEC);
    if (e->drm_fd < 0) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "open %.80s failed (errno=%d)",
                 e->device_path, errno);
        return TR_VAAPI_ERR_UNAVAILABLE;
    }

    e->dpy = e->api.vaGetDisplayDRM(e->drm_fd);
    if (!e->dpy) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaGetDisplayDRM returned NULL");
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_OPEN;
    }

    int maj = 0, min = 0;
    VAStatus st = e->api.vaInitialize(e->dpy, &maj, &min);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaInitialize failed (%d)", st);
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_OPEN;
    }

    if (va_select_profile_ep(&e->api, e->dpy, &e->profile, &e->entrypoint,
                             &e->rc_mode, &e->packed_hdr_caps) != 0) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "no H264 encode entrypoint");
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_UNAVAILABLE;
    }

    /* Query NV12 VAImageFormat for vaCreateImage/vaPutImage fallback */
    int max_fmts = e->api.vaMaxNumImageFormats(e->dpy);
    if (max_fmts > 0 && max_fmts <= 256) {
        tr_VAImageFormat *fmts = (tr_VAImageFormat *)calloc((size_t)max_fmts, sizeof(*fmts));
        if (fmts) {
            int nfmts = 0;
            if (e->api.vaQueryImageFormats(e->dpy, fmts, &nfmts) == VA_STATUS_SUCCESS) {
                for (int i = 0; i < nfmts; i++) {
                    if (fmts[i].fourcc == VA_FOURCC_NV12) {
                        e->nv12_fmt = fmts[i];
                        e->have_nv12_fmt = 1;
                        break;
                    }
                }
            }
            free(fmts);
        }
    }

    tr_VAConfigAttrib cfg_attribs[3];
    int num_attribs = 0;
    cfg_attribs[num_attribs].type = VAConfigAttribRTFormat;
    cfg_attribs[num_attribs].value = VA_RT_FORMAT_YUV420;
    num_attribs++;
    cfg_attribs[num_attribs].type = VAConfigAttribRateControl;
    cfg_attribs[num_attribs].value = e->rc_mode;
    num_attribs++;
    uint32_t want_packed = e->packed_hdr_caps &
        (VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE);
    if (want_packed) {
        cfg_attribs[num_attribs].type = VAConfigAttribEncPackedHeaders;
        cfg_attribs[num_attribs].value = want_packed;
        num_attribs++;
    }

    st = e->api.vaCreateConfig(e->dpy, e->profile, e->entrypoint,
                               cfg_attribs, num_attribs, &e->config_id);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateConfig failed (%d)", st);
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_OPEN;
    }

    tr_VASurfaceAttrib surf_attr;
    memset(&surf_attr, 0, sizeof(surf_attr));
    surf_attr.type = VASurfaceAttribPixelFormat;
    surf_attr.flags = VA_SURFACE_ATTRIB_SETTABLE;
    surf_attr.value.type = VAGenericValueTypeInteger;
    surf_attr.value.value.i = (int32_t)VA_FOURCC_NV12;

    unsigned int uw = (unsigned int)e->cfg.width;
    unsigned int uh = (unsigned int)e->cfg.height;
    st = e->api.vaCreateSurfaces(e->dpy, VA_RT_FORMAT_YUV420, uw, uh,
                                 e->in_surfs, 2, &surf_attr, 1);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateSurfaces(in) failed (%d)", st);
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_OPEN;
    }
    st = e->api.vaCreateSurfaces(e->dpy, VA_RT_FORMAT_YUV420, uw, uh,
                                 e->ref_surfs, 2, &surf_attr, 1);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateSurfaces(ref) failed (%d)", st);
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_OPEN;
    }

    VASurfaceID all_surfs[4] = {
        e->in_surfs[0], e->in_surfs[1], e->ref_surfs[0], e->ref_surfs[1]
    };
    st = e->api.vaCreateContext(e->dpy, e->config_id,
                                e->cfg.width, e->cfg.height,
                                VA_PROGRESSIVE, all_surfs, 4, &e->context_id);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateContext failed (%d)", st);
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_OPEN;
    }

    uint32_t cbs = (uint32_t)((uint64_t)e->cfg.width * (uint64_t)e->cfg.height);
    if (cbs < 1024u * 1024u) cbs = 1024u * 1024u;
    e->coded_buf_size = cbs;
    st = e->api.vaCreateBuffer(e->dpy, e->context_id, VAEncCodedBufferType,
                               e->coded_buf_size, 1, NULL, &e->coded_buf);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateBuffer(coded) failed (%d)", st);
        va_worker_teardown_hw(e);
        return TR_VAAPI_ERR_OPEN;
    }

    e->sps_len = va_build_sps_annexb(e->profile, e->cfg.width, e->cfg.height,
                                     e->cfg.fps, e->sps_buf, sizeof(e->sps_buf));
    e->pps_len = va_build_pps_annexb(e->profile, e->pps_buf, sizeof(e->pps_buf));
    e->applied_bps = (uint32_t)e->cfg.bitrate_kbps * 1000u;
    e->want_bps = e->applied_bps;
    e->last_brc_submit_us = va_now_us();
    e->last_health_ms = va_now_ms();
    e->frame_num = 0;
    e->idr_pic_id = 0;
    e->have_ref = 0;
    e->cur_slot = 0;
    e->ref_slot = 0;
    return TR_VAAPI_OK;
}

static int va_worker_upload_bgra(tr_vaapi_enc *e, VASurfaceID surf,
                                 const uint8_t *bgra, int stride) {
    int w = e->cfg.width;
    int h = e->cfg.height;
    if (((uintptr_t)bgra & 3u) != 0) {
        __atomic_add_fetch(&e->unaligned_count, 1, __ATOMIC_RELAXED);
    }

    tr_VAImage img;
    memset(&img, 0, sizeof(img));
    img.image_id = VA_INVALID_ID;
    img.buf = VA_INVALID_ID;
    int used_derive = 0;

    VAStatus st = e->api.vaDeriveImage(e->dpy, surf, &img);
    if (st == VA_STATUS_SUCCESS && img.format.fourcc == VA_FOURCC_NV12 &&
        img.num_planes >= 2 && img.pitches[0] >= (uint32_t)w &&
        img.pitches[1] >= (uint32_t)w) {
        used_derive = 1;
    } else {
        if (st == VA_STATUS_SUCCESS) e->api.vaDestroyImage(e->dpy, img.image_id);
        if (!e->have_nv12_fmt) {
            snprintf(e->cmd_err, sizeof(e->cmd_err), "no NV12 image format");
            return TR_VAAPI_ERR_ENCODE;
        }
        st = e->api.vaCreateImage(e->dpy, &e->nv12_fmt, w, h, &img);
        if (st != VA_STATUS_SUCCESS) {
            snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateImage failed (%d)", st);
            return TR_VAAPI_ERR_ENCODE;
        }
    }

    void *mapped = NULL;
    st = e->api.vaMapBuffer(e->dpy, img.buf, &mapped);
    if (st != VA_STATUS_SUCCESS || !mapped) {
        e->api.vaDestroyImage(e->dpy, img.image_id);
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaMapBuffer(image) failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }

    uint8_t *y_dst = (uint8_t *)mapped + img.offsets[0];
    uint8_t *uv_dst = (uint8_t *)mapped + img.offsets[1];
    if (((uintptr_t)y_dst & 15u) != 0 || ((uintptr_t)uv_dst & 15u) != 0 ||
        (img.pitches[0] & 15u) != 0 || (img.pitches[1] & 15u) != 0) {
        __atomic_add_fetch(&e->unaligned_count, 1, __ATOMIC_RELAXED);
    }

    tr_vaapi_bgra_to_nv12_strided(bgra, w, h, stride,
                                  y_dst, (int)img.pitches[0],
                                  uv_dst, (int)img.pitches[1]);

    e->api.vaUnmapBuffer(e->dpy, img.buf);

    if (!used_derive) {
        st = e->api.vaPutImage(e->dpy, surf, img.image_id,
                               0, 0, (unsigned int)w, (unsigned int)h,
                               0, 0, (unsigned int)w, (unsigned int)h);
        if (st != VA_STATUS_SUCCESS) {
            e->api.vaDestroyImage(e->dpy, img.image_id);
            snprintf(e->cmd_err, sizeof(e->cmd_err), "vaPutImage failed (%d)", st);
            return TR_VAAPI_ERR_ENCODE;
        }
    }

    e->api.vaDestroyImage(e->dpy, img.image_id);
    return TR_VAAPI_OK;
}

static int va_worker_submit_brc(tr_vaapi_enc *e, uint32_t bps, int reset_flag) {
    uint8_t rc_storage[sizeof(tr_VAEncMiscParameterBuffer) +
                       sizeof(tr_VAEncMiscParameterRateControl)];
    memset(rc_storage, 0, sizeof(rc_storage));
    tr_VAEncMiscParameterBuffer *hdr = (tr_VAEncMiscParameterBuffer *)rc_storage;
    hdr->type = VAEncMiscParameterTypeRateControl;
    tr_VAEncMiscParameterRateControl *rc =
        (tr_VAEncMiscParameterRateControl *)(rc_storage + sizeof(tr_VAEncMiscParameterBuffer));
    rc->bits_per_second = bps;
    rc->target_percentage = 95;
    rc->window_size = 1000;
    rc->initial_qp = 26;
    rc->min_qp = 12;
    rc->max_qp = 48;
    rc->rc_flags.bits.reset = reset_flag ? 1u : 0u;
    rc->rc_flags.bits.disable_frame_skip = 1u;

    VABufferID b_rc = VA_INVALID_ID;
    VAStatus st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                                        VAEncMiscParameterBufferType,
                                        (unsigned int)sizeof(rc_storage), 1,
                                        rc_storage, &b_rc);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateBuffer(RC) failed (%d)", st);
        return TR_VAAPI_ERR_BRC;
    }
    st = e->api.vaRenderPicture(e->dpy, e->context_id, &b_rc, 1);
    e->api.vaDestroyBuffer(e->dpy, b_rc);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaRenderPicture(RC) failed (%d)", st);
        return TR_VAAPI_ERR_BRC;
    }

    /* Submit FrameRate + HRD alongside RC */
    uint8_t fr_storage[sizeof(tr_VAEncMiscParameterBuffer) +
                       sizeof(tr_VAEncMiscParameterFrameRate)];
    memset(fr_storage, 0, sizeof(fr_storage));
    tr_VAEncMiscParameterBuffer *fr_hdr = (tr_VAEncMiscParameterBuffer *)fr_storage;
    fr_hdr->type = VAEncMiscParameterTypeFrameRate;
    tr_VAEncMiscParameterFrameRate *fr =
        (tr_VAEncMiscParameterFrameRate *)(fr_storage + sizeof(tr_VAEncMiscParameterBuffer));
    fr->framerate = (uint32_t)e->cfg.fps;

    VABufferID b_fr = VA_INVALID_ID;
    st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                               VAEncMiscParameterBufferType,
                               (unsigned int)sizeof(fr_storage), 1,
                               fr_storage, &b_fr);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateBuffer(FR) failed (%d)", st);
        return TR_VAAPI_ERR_BRC;
    }
    st = e->api.vaRenderPicture(e->dpy, e->context_id, &b_fr, 1);
    e->api.vaDestroyBuffer(e->dpy, b_fr);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaRenderPicture(FR) failed (%d)", st);
        return TR_VAAPI_ERR_BRC;
    }

    uint8_t hrd_storage[sizeof(tr_VAEncMiscParameterBuffer) +
                        sizeof(tr_VAEncMiscParameterHRD)];
    memset(hrd_storage, 0, sizeof(hrd_storage));
    tr_VAEncMiscParameterBuffer *hrd_hdr = (tr_VAEncMiscParameterBuffer *)hrd_storage;
    hrd_hdr->type = VAEncMiscParameterTypeHRD;
    tr_VAEncMiscParameterHRD *hrd =
        (tr_VAEncMiscParameterHRD *)(hrd_storage + sizeof(tr_VAEncMiscParameterBuffer));
    hrd->buffer_size = bps;
    hrd->initial_buffer_fullness = bps / 2u;

    VABufferID b_hrd = VA_INVALID_ID;
    st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                               VAEncMiscParameterBufferType,
                               (unsigned int)sizeof(hrd_storage), 1,
                               hrd_storage, &b_hrd);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateBuffer(HRD) failed (%d)", st);
        return TR_VAAPI_ERR_BRC;
    }
    st = e->api.vaRenderPicture(e->dpy, e->context_id, &b_hrd, 1);
    e->api.vaDestroyBuffer(e->dpy, b_hrd);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaRenderPicture(HRD) failed (%d)", st);
        return TR_VAAPI_ERR_BRC;
    }

    e->applied_bps = bps;
    e->last_brc_submit_us = va_now_us();
    __atomic_add_fetch(&e->brc_submit_count, 1, __ATOMIC_RELAXED);
    return TR_VAAPI_OK;
}

static int va_worker_submit_packed(tr_vaapi_enc *e, uint32_t type,
                                   const uint8_t *data, size_t len) {
    tr_VAEncPackedHeaderParameterBuffer ph;
    memset(&ph, 0, sizeof(ph));
    ph.type = type;
    ph.bit_length = (uint32_t)(len * 8u);
    ph.has_emulation_bytes = 1;

    VABufferID bufs[2] = { VA_INVALID_ID, VA_INVALID_ID };
    VAStatus st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                                        VAEncPackedHeaderParameterBufferType,
                                        (unsigned int)sizeof(ph), 1, &ph, &bufs[0]);
    if (st != VA_STATUS_SUCCESS) return TR_VAAPI_ERR_ENCODE;

    st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                               VAEncPackedHeaderDataBufferType,
                               (unsigned int)len, 1, (void *)data, &bufs[1]);
    if (st != VA_STATUS_SUCCESS) {
        e->api.vaDestroyBuffer(e->dpy, bufs[0]);
        return TR_VAAPI_ERR_ENCODE;
    }

    st = e->api.vaRenderPicture(e->dpy, e->context_id, bufs, 2);
    e->api.vaDestroyBuffer(e->dpy, bufs[0]);
    e->api.vaDestroyBuffer(e->dpy, bufs[1]);
    return (st == VA_STATUS_SUCCESS) ? TR_VAAPI_OK : TR_VAAPI_ERR_ENCODE;
}

static int va_worker_encode_frame(tr_vaapi_enc *e) {
    int is_idr = e->in_force_idr || !e->have_ref ||
                 (e->frame_num % (uint64_t)e->cfg.keyint == 0);

    /* F-02: Periodic runtime availability health check (every GOP or interval) */
    uint64_t now_ms = va_now_ms();
    if (is_idr || now_ms - e->last_health_ms >= (uint64_t)e->health_interval_ms) {
        __atomic_add_fetch(&e->health_check_count, 1, __ATOMIC_RELAXED);
        const char *vendor = e->api.vaQueryVendorString(e->dpy);
        if (!vendor || !vendor[0]) {
            snprintf(e->cmd_err, sizeof(e->cmd_err), "vaapi runtime health check failed");
            return TR_VAAPI_ERR_HEALTH;
        }
        e->last_health_ms = now_ms;
    }

    VASurfaceID in_surf = e->in_surfs[e->cur_slot];
    VASurfaceID rec_surf = e->ref_surfs[e->cur_slot];
    VASurfaceID prev_ref = e->ref_surfs[e->ref_slot];

    int urc = va_worker_upload_bgra(e, in_surf, e->in_bgra, e->in_stride);
    if (urc != TR_VAAPI_OK) return urc;

    VAStatus st = e->api.vaBeginPicture(e->dpy, e->context_id, in_surf);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaBeginPicture failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }

    /* F-06: Coalesced / rate-limited BRC update (no per-frame spurious reset) */
    uint32_t want_bps = __atomic_load_n(&e->want_bps, __ATOMIC_ACQUIRE);
    int need_brc = 0;
    int brc_reset = 0;
    if (e->frame_num == 0) {
        need_brc = 1;
        brc_reset = 0;
    } else if (want_bps != e->applied_bps) {
        uint64_t elapsed_ms = (va_now_us() - e->last_brc_submit_us) / 1000ull;
        uint32_t diff = want_bps > e->applied_bps ?
            (want_bps - e->applied_bps) : (e->applied_bps - want_bps);
        int large_jump = (e->applied_bps > 0 && diff * 4u >= e->applied_bps);
        if (is_idr || large_jump || elapsed_ms >= TR_VAAPI_BRC_MIN_INTERVAL_MS) {
            need_brc = 1;
            brc_reset = is_idr ? 0 : 1;
        }
    }
    if (need_brc) {
        int brc_rc = va_worker_submit_brc(e, want_bps, brc_reset);
        if (brc_rc != TR_VAAPI_OK) {
            e->api.vaEndPicture(e->dpy, e->context_id);
            return brc_rc;
        }
    }

    if (is_idr) {
        tr_VAEncSequenceParameterBufferH264 seq;
        memset(&seq, 0, sizeof(seq));
        uint32_t mb_w = (uint32_t)((e->cfg.width + 15) / 16);
        uint32_t mb_h = (uint32_t)((e->cfg.height + 15) / 16);
        seq.seq_parameter_set_id = 0;
        seq.level_idc = va_pick_h264_level(e->cfg.width, e->cfg.height, e->cfg.fps);
        seq.intra_period = (uint32_t)e->cfg.keyint;
        seq.intra_idr_period = (uint32_t)e->cfg.keyint;
        seq.ip_period = 1;
        seq.bits_per_second = e->applied_bps;
        seq.max_num_ref_frames = 1;
        seq.picture_width_in_mbs = (uint16_t)mb_w;
        seq.picture_height_in_mbs = (uint16_t)mb_h;
        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.frame_mbs_only_flag = 1;
        seq.seq_fields.bits.direct_8x8_inference_flag = 1;
        seq.seq_fields.bits.log2_max_frame_num_minus4 = 0;
        seq.seq_fields.bits.pic_order_cnt_type = 2;
        if ((mb_w * 16u != (uint32_t)e->cfg.width) ||
            (mb_h * 16u != (uint32_t)e->cfg.height)) {
            seq.frame_cropping_flag = 1;
            seq.frame_crop_right_offset = (mb_w * 16u - (uint32_t)e->cfg.width) / 2u;
            seq.frame_crop_bottom_offset = (mb_h * 16u - (uint32_t)e->cfg.height) / 2u;
        }
        seq.vui_parameters_present_flag = 1;
        seq.vui_fields.bits.timing_info_present_flag = 1;
        seq.vui_fields.bits.fixed_frame_rate_flag = 1;
        seq.vui_fields.bits.bitstream_restriction_flag = 1;
        seq.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
        seq.vui_fields.bits.log2_max_mv_length_horizontal = 11;
        seq.vui_fields.bits.log2_max_mv_length_vertical = 11;
        seq.num_units_in_tick = 1;
        seq.time_scale = (uint32_t)(e->cfg.fps * 2);

        VABufferID b_seq = VA_INVALID_ID;
        st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                                   VAEncSequenceParameterBufferType,
                                   (unsigned int)sizeof(seq), 1, &seq, &b_seq);
        if (st != VA_STATUS_SUCCESS) {
            e->api.vaEndPicture(e->dpy, e->context_id);
            snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateBuffer(seq) failed (%d)", st);
            return TR_VAAPI_ERR_ENCODE;
        }
        st = e->api.vaRenderPicture(e->dpy, e->context_id, &b_seq, 1);
        e->api.vaDestroyBuffer(e->dpy, b_seq);
        if (st != VA_STATUS_SUCCESS) {
            e->api.vaEndPicture(e->dpy, e->context_id);
            snprintf(e->cmd_err, sizeof(e->cmd_err), "vaRenderPicture(seq) failed (%d)", st);
            return TR_VAAPI_ERR_ENCODE;
        }

        if ((e->packed_hdr_caps & VA_ENC_PACKED_HEADER_SEQUENCE) && e->sps_len > 0) {
            if (va_worker_submit_packed(e, VAEncPackedHeaderSequence,
                                        e->sps_buf, e->sps_len) != TR_VAAPI_OK) {
                e->api.vaEndPicture(e->dpy, e->context_id);
                snprintf(e->cmd_err, sizeof(e->cmd_err), "packed SPS submit failed");
                return TR_VAAPI_ERR_ENCODE;
            }
        }
        if ((e->packed_hdr_caps & VA_ENC_PACKED_HEADER_PICTURE) && e->pps_len > 0) {
            if (va_worker_submit_packed(e, VAEncPackedHeaderPicture,
                                        e->pps_buf, e->pps_len) != TR_VAAPI_OK) {
                e->api.vaEndPicture(e->dpy, e->context_id);
                snprintf(e->cmd_err, sizeof(e->cmd_err), "packed PPS submit failed");
                return TR_VAAPI_ERR_ENCODE;
            }
        }
    }

    uint16_t fnum = is_idr ? 0u : (uint16_t)(e->frame_num & 15u);
    int32_t poc = (int32_t)(fnum * 2u);

    tr_VAEncPictureParameterBufferH264 pic;
    memset(&pic, 0, sizeof(pic));
    pic.CurrPic.picture_id = rec_surf;
    pic.CurrPic.frame_idx = fnum;
    pic.CurrPic.flags = 0;
    pic.CurrPic.TopFieldOrderCnt = poc;
    pic.CurrPic.BottomFieldOrderCnt = poc;
    for (int i = 0; i < 16; i++) {
        pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    if (!is_idr && e->have_ref) {
        pic.ReferenceFrames[0].picture_id = prev_ref;
        pic.ReferenceFrames[0].frame_idx = (uint32_t)((e->frame_num - 1u) & 15u);
        pic.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        pic.ReferenceFrames[0].TopFieldOrderCnt = (int32_t)(pic.ReferenceFrames[0].frame_idx * 2u);
        pic.ReferenceFrames[0].BottomFieldOrderCnt = pic.ReferenceFrames[0].TopFieldOrderCnt;
    }
    pic.coded_buf = e->coded_buf;
    pic.pic_parameter_set_id = 0;
    pic.seq_parameter_set_id = 0;
    pic.frame_num = fnum;
    pic.pic_init_qp = 26;
    pic.num_ref_idx_l0_active_minus1 = 0;
    pic.num_ref_idx_l1_active_minus1 = 0;
    pic.pic_fields.bits.idr_pic_flag = is_idr ? 1u : 0u;
    pic.pic_fields.bits.reference_pic_flag = 1u;
    pic.pic_fields.bits.entropy_coding_mode_flag =
        (e->profile == VAProfileH264Main || e->profile == VAProfileH264High) ? 1u : 0u;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1u;

    VABufferID b_pic = VA_INVALID_ID;
    st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                               VAEncPictureParameterBufferType,
                               (unsigned int)sizeof(pic), 1, &pic, &b_pic);
    if (st != VA_STATUS_SUCCESS) {
        e->api.vaEndPicture(e->dpy, e->context_id);
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateBuffer(pic) failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }
    st = e->api.vaRenderPicture(e->dpy, e->context_id, &b_pic, 1);
    e->api.vaDestroyBuffer(e->dpy, b_pic);
    if (st != VA_STATUS_SUCCESS) {
        e->api.vaEndPicture(e->dpy, e->context_id);
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaRenderPicture(pic) failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }

    tr_VAEncSliceParameterBufferH264 slice;
    memset(&slice, 0, sizeof(slice));
    uint32_t mb_total = (uint32_t)((e->cfg.width + 15) / 16) *
                        (uint32_t)((e->cfg.height + 15) / 16);
    slice.macroblock_address = 0;
    slice.num_macroblocks = mb_total;
    slice.macroblock_info = VA_INVALID_ID;
    slice.slice_type = is_idr ? 2u : 0u; /* 2=I, 0=P */
    slice.pic_parameter_set_id = 0;
    slice.idr_pic_id = is_idr ? e->idr_pic_id++ : 0u;
    for (int i = 0; i < 32; i++) {
        slice.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
        slice.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
    }
    if (!is_idr && e->have_ref) {
        slice.num_ref_idx_active_override_flag = 1;
        slice.num_ref_idx_l0_active_minus1 = 0;
        slice.RefPicList0[0] = pic.ReferenceFrames[0];
    }

    VABufferID b_slc = VA_INVALID_ID;
    st = e->api.vaCreateBuffer(e->dpy, e->context_id,
                               VAEncSliceParameterBufferType,
                               (unsigned int)sizeof(slice), 1, &slice, &b_slc);
    if (st != VA_STATUS_SUCCESS) {
        e->api.vaEndPicture(e->dpy, e->context_id);
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaCreateBuffer(slice) failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }
    st = e->api.vaRenderPicture(e->dpy, e->context_id, &b_slc, 1);
    e->api.vaDestroyBuffer(e->dpy, b_slc);
    if (st != VA_STATUS_SUCCESS) {
        e->api.vaEndPicture(e->dpy, e->context_id);
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaRenderPicture(slice) failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }

    st = e->api.vaEndPicture(e->dpy, e->context_id);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaEndPicture failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }

    st = e->api.vaSyncSurface(e->dpy, in_surf);
    if (st != VA_STATUS_SUCCESS) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaSyncSurface failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }

    void *coded_ptr = NULL;
    st = e->api.vaMapBuffer(e->dpy, e->coded_buf, &coded_ptr);
    if (st != VA_STATUS_SUCCESS || !coded_ptr) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "vaMapBuffer(coded) failed (%d)", st);
        return TR_VAAPI_ERR_ENCODE;
    }

    size_t total = 0;
    int overflow = 0;
    for (tr_VACodedBufferSegment *seg = (tr_VACodedBufferSegment *)coded_ptr;
         seg != NULL; seg = (tr_VACodedBufferSegment *)seg->next) {
        if (seg->status & VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK) overflow = 1;
        total += (size_t)seg->size;
    }
    if (overflow || total == 0) {
        e->api.vaUnmapBuffer(e->dpy, e->coded_buf);
        snprintf(e->cmd_err, sizeof(e->cmd_err),
                 overflow ? "coded buffer overflow" : "empty coded buffer");
        return TR_VAAPI_ERR_ENCODE;
    }

    /* Reserve extra room in case driver omitted SPS/PPS on IDR */
    size_t need = total + e->sps_len + e->pps_len;
    if (need > e->out_cap) {
        uint8_t *nb = (uint8_t *)realloc(e->out_buf, need);
        if (!nb) {
            e->api.vaUnmapBuffer(e->dpy, e->coded_buf);
            snprintf(e->cmd_err, sizeof(e->cmd_err), "out_buf realloc OOM");
            return TR_VAAPI_ERR_OOM;
        }
        e->out_buf = nb;
        e->out_cap = need;
    }

    size_t off = 0;
    for (tr_VACodedBufferSegment *seg = (tr_VACodedBufferSegment *)coded_ptr;
         seg != NULL; seg = (tr_VACodedBufferSegment *)seg->next) {
        if (seg->size > 0 && seg->buf) {
            memcpy(e->out_buf + off, seg->buf, seg->size);
            off += seg->size;
        }
    }
    e->api.vaUnmapBuffer(e->dpy, e->coded_buf);

    /* Ensure IDR AnnexB contract: SPS + PPS precede IDR */
    tr_vaapi_au_info au;
    if (is_idr) {
        int vrc = tr_vaapi_validate_annexb_au(e->out_buf, off, 1, &au);
        if (vrc != TR_VAAPI_OK && e->sps_len > 0 && e->pps_len > 0) {
            size_t hdr_len = e->sps_len + e->pps_len;
            memmove(e->out_buf + hdr_len, e->out_buf, off);
            memcpy(e->out_buf, e->sps_buf, e->sps_len);
            memcpy(e->out_buf + e->sps_len, e->pps_buf, e->pps_len);
            off += hdr_len;
        }
    }

    if (tr_vaapi_validate_annexb_au(e->out_buf, off, is_idr, &au) != TR_VAAPI_OK) {
        snprintf(e->cmd_err, sizeof(e->cmd_err), "invalid H264 AnnexB output AU");
        return TR_VAAPI_ERR_ENCODE;
    }

    e->out_len = off;
    e->out_is_keyframe = is_idr ? 1 : 0;
    e->ref_slot = e->cur_slot;
    e->cur_slot ^= 1;
    e->have_ref = 1;
    e->frame_num = is_idr ? 1u : (e->frame_num + 1u);
    return 1;
}

static void va_free_enc_struct(tr_vaapi_enc *e) {
    free(e->in_bgra);
    free(e->out_buf);
    free(e->nv12_y_tmp);
    free(e->nv12_uv_tmp);
    pthread_cond_destroy(&e->req_cv);
    pthread_cond_destroy(&e->done_cv);
    pthread_mutex_destroy(&e->mu);
    free(e);
}

static void *va_worker_main(void *arg) {
    tr_vaapi_enc *e = (tr_vaapi_enc *)arg;
    uint64_t seen_seq = 0;

    for (;;) {
        pthread_mutex_lock(&e->mu);
        while (e->req_seq == seen_seq && !e->detached_cleanup) {
            pthread_cond_wait(&e->req_cv, &e->mu);
        }
        if (e->detached_cleanup) {
            pthread_mutex_unlock(&e->mu);
            va_worker_teardown_hw(e);
            va_free_enc_struct(e);
            return NULL;
        }
        va_cmd_t cmd = e->cmd;
        seen_seq = e->req_seq;
        pthread_mutex_unlock(&e->mu);

        int rc = TR_VAAPI_OK;
        if (cmd == VA_CMD_OPEN) {
            rc = va_worker_open_hw(e);
        } else if (cmd == VA_CMD_ENCODE) {
            rc = va_worker_encode_frame(e);
        } else if (cmd == VA_CMD_SHUTDOWN) {
            va_worker_teardown_hw(e);
            pthread_mutex_lock(&e->mu);
            e->cmd_rc = TR_VAAPI_OK;
            e->done_seq = seen_seq;
            pthread_cond_broadcast(&e->done_cv);
            pthread_mutex_unlock(&e->mu);
            return NULL;
        }

        pthread_mutex_lock(&e->mu);
        if (e->detached_cleanup) {
            /* Caller timed out and detached us while we were blocked in libva */
            pthread_mutex_unlock(&e->mu);
            va_worker_teardown_hw(e);
            va_free_enc_struct(e);
            return NULL;
        }
        e->cmd_rc = rc;
        e->done_seq = seen_seq;
        pthread_cond_broadcast(&e->done_cv);
        pthread_mutex_unlock(&e->mu);
    }
}

static int va_submit_sync(tr_vaapi_enc *e, va_cmd_t cmd, int timeout_ms) {
    pthread_mutex_lock(&e->mu);
    if (e->poisoned) {
        pthread_mutex_unlock(&e->mu);
        return TR_VAAPI_ERR_POISONED;
    }
    e->cmd = cmd;
    e->cmd_err[0] = '\0';
    uint64_t my_seq = ++e->req_seq;
    pthread_cond_signal(&e->req_cv);

    uint64_t deadline = va_now_us() + (uint64_t)timeout_ms * 1000ull;
    while (e->done_seq < my_seq) {
        if (va_cond_timedwait_deadline(&e->done_cv, &e->mu, deadline) != 0) {
            __atomic_store_n(&e->poisoned, 1, __ATOMIC_RELEASE);
            snprintf(e->caller_err, sizeof(e->caller_err), "vaapi_timeout (%dms)", timeout_ms);
            pthread_mutex_unlock(&e->mu);
            return TR_VAAPI_ERR_TIMEOUT;
        }
    }
    int rc = e->cmd_rc;
    snprintf(e->caller_err, sizeof(e->caller_err), "%s", e->cmd_err);
    pthread_mutex_unlock(&e->mu);
    return rc;
}

tr_vaapi_enc *tr_vaapi_enc_open(const tr_vaapi_enc_config *cfg,
                                char *err, size_t err_cap) {
    if (tr_vaapi_validate_config(cfg, err, err_cap) != TR_VAAPI_OK) {
        return NULL;
    }

    tr_va_api_t api;
    pthread_mutex_lock(&g_va_probe_mu);
    int lrc = va_load_api_locked(&api, err, err_cap);
    pthread_mutex_unlock(&g_va_probe_mu);
    if (lrc != 0) return NULL;

    tr_vaapi_enc *e = (tr_vaapi_enc *)calloc(1, sizeof(*e));
    if (!e) {
        va_set_err(err, err_cap, "vaapi enc calloc OOM");
        return NULL;
    }
    e->cfg = *cfg;
    e->api = api;
    e->drm_fd = -1;
    e->config_id = VA_INVALID_ID;
    e->context_id = VA_INVALID_ID;
    e->in_surfs[0] = VA_INVALID_SURFACE;
    e->in_surfs[1] = VA_INVALID_SURFACE;
    e->ref_surfs[0] = VA_INVALID_SURFACE;
    e->ref_surfs[1] = VA_INVALID_SURFACE;
    e->coded_buf = VA_INVALID_ID;

    const char *dev = (cfg->device_path && cfg->device_path[0])
        ? cfg->device_path : va_default_device();
    snprintf(e->device_path, sizeof(e->device_path), "%s", dev);

    int tmo = cfg->timeout_ms;
    if (tmo == 0) {
        const char *env_tmo = getenv("TR_VAAPI_TIMEOUT_MS");
        if (env_tmo && env_tmo[0]) tmo = atoi(env_tmo);
        if (tmo < TR_VAAPI_MIN_TIMEOUT_MS || tmo > TR_VAAPI_MAX_TIMEOUT_MS) {
            tmo = TR_VAAPI_DEFAULT_TIMEOUT_MS;
        }
    }
    e->timeout_ms = tmo;

    int health_ms = cfg->health_interval_ms;
    if (health_ms <= 0) {
        const char *env_h = getenv("TR_VAAPI_HEALTH_INTERVAL_MS");
        if (env_h && env_h[0]) health_ms = atoi(env_h);
        if (health_ms <= 0) health_ms = TR_VAAPI_DEFAULT_HEALTH_MS;
    }
    e->health_interval_ms = health_ms;

    pthread_mutex_init(&e->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&e->req_cv, &ca);
    pthread_cond_init(&e->done_cv, &ca);
    pthread_condattr_destroy(&ca);

    if (pthread_create(&e->worker, NULL, va_worker_main, e) != 0) {
        va_set_err(err, err_cap, "vaapi worker pthread_create failed");
        va_free_enc_struct(e);
        return NULL;
    }
    e->worker_started = 1;

    int open_tmo = e->timeout_ms * 2;
    if (open_tmo < 500) open_tmo = 500;
    int rc = va_submit_sync(e, VA_CMD_OPEN, open_tmo);
    if (rc != TR_VAAPI_OK) {
        va_set_err(err, err_cap, e->caller_err[0] ? e->caller_err : "vaapi open failed");
        tr_vaapi_enc_close(e);
        return NULL;
    }
    return e;
}

void tr_vaapi_enc_close(tr_vaapi_enc *e) {
    if (!e) return;
    if (!e->worker_started) {
        va_free_enc_struct(e);
        return;
    }

    pthread_mutex_lock(&e->mu);
    if (e->poisoned) {
        /* F-01: NEVER call vaTerminate concurrently on a hung worker.
         * Detach worker; if driver eventually unblocks, worker frees struct. */
        e->detached_cleanup = 1;
        pthread_cond_broadcast(&e->req_cv);
        pthread_t w = e->worker;
        pthread_mutex_unlock(&e->mu);
        pthread_detach(w);
        return;
    }
    e->cmd = VA_CMD_SHUTDOWN;
    uint64_t my_seq = ++e->req_seq;
    pthread_cond_signal(&e->req_cv);
    uint64_t deadline = va_now_us() + 200000ull; /* 200ms bounded teardown */
    while (e->done_seq < my_seq) {
        if (va_cond_timedwait_deadline(&e->done_cv, &e->mu, deadline) != 0) {
            __atomic_store_n(&e->poisoned, 1, __ATOMIC_RELEASE);
            e->detached_cleanup = 1;
            pthread_t w = e->worker;
            pthread_mutex_unlock(&e->mu);
            pthread_detach(w);
            return;
        }
    }
    pthread_t w = e->worker;
    pthread_mutex_unlock(&e->mu);
    pthread_join(w, NULL);
    va_free_enc_struct(e);
}

int tr_vaapi_enc_set_bitrate(tr_vaapi_enc *e, uint32_t bitrate_bps) {
    if (!e) return TR_VAAPI_ERR_INVALID;
    if (tr_vaapi_enc_is_poisoned(e)) return TR_VAAPI_ERR_POISONED;
    uint32_t min_bps = (uint32_t)TR_VAAPI_MIN_BITRATE_KBPS * 1000u;
    uint32_t max_bps = (uint32_t)TR_VAAPI_MAX_BITRATE_KBPS * 1000u;
    if (bitrate_bps < min_bps) bitrate_bps = min_bps;
    if (bitrate_bps > max_bps) bitrate_bps = max_bps;
    __atomic_store_n(&e->want_bps, bitrate_bps, __ATOMIC_RELEASE);
    return TR_VAAPI_OK;
}

int tr_vaapi_enc_encode(tr_vaapi_enc *e,
                        const uint8_t *bgra, int bgra_stride,
                        int force_idr,
                        tr_vaapi_frame_out *out) {
    if (!e || !bgra || !out || bgra_stride < e->cfg.width * 4) {
        return TR_VAAPI_ERR_INVALID;
    }
    if (tr_vaapi_enc_is_poisoned(e)) return TR_VAAPI_ERR_POISONED;

    size_t need = (size_t)bgra_stride * (size_t)e->cfg.height;
    if (need > e->in_bgra_cap) {
        uint8_t *nb = (uint8_t *)realloc(e->in_bgra, need);
        if (!nb) return TR_VAAPI_ERR_OOM;
        e->in_bgra = nb;
        e->in_bgra_cap = need;
    }
    memcpy(e->in_bgra, bgra, need);
    e->in_stride = bgra_stride;
    e->in_force_idr = force_idr ? 1 : 0;

    int rc = va_submit_sync(e, VA_CMD_ENCODE, e->timeout_ms);
    if (rc <= 0) return rc;

    memset(out, 0, sizeof(*out));
    out->data = e->out_buf;
    out->len = e->out_len;
    out->is_keyframe = e->out_is_keyframe;
    tr_vaapi_au_info au;
    if (tr_vaapi_validate_annexb_au(e->out_buf, e->out_len, e->out_is_keyframe, &au) == TR_VAAPI_OK) {
        out->sps = au.sps;
        out->sps_len = au.sps_len;
        out->pps = au.pps;
        out->pps_len = au.pps_len;
    }
    return 1;
}

int tr_vaapi_enc_is_poisoned(const tr_vaapi_enc *e) {
    if (!e) return 1;
    return __atomic_load_n(&((tr_vaapi_enc *)e)->poisoned, __ATOMIC_ACQUIRE);
}

const char *tr_vaapi_enc_last_error(const tr_vaapi_enc *e) {
    if (!e) return "null encoder";
    return e->caller_err;
}

uint64_t tr_vaapi_enc_brc_submit_count(const tr_vaapi_enc *e) {
    if (!e) return 0;
    return __atomic_load_n(&((tr_vaapi_enc *)e)->brc_submit_count, __ATOMIC_RELAXED);
}

uint64_t tr_vaapi_enc_health_check_count(const tr_vaapi_enc *e) {
    if (!e) return 0;
    return __atomic_load_n(&((tr_vaapi_enc *)e)->health_check_count, __ATOMIC_RELAXED);
}

uint64_t tr_vaapi_enc_unaligned_count(const tr_vaapi_enc *e) {
    if (!e) return 0;
    return __atomic_load_n(&((tr_vaapi_enc *)e)->unaligned_count, __ATOMIC_RELAXED);
}
