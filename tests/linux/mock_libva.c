/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * mock_libva.c - Deterministic mock libva/libva-drm shared library for
 *                fault-injection tests (GPU hang in vaSyncSurface, runtime
 *                health check drop, BRC error propagation, alignment checks).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void *VADisplay;
typedef int VAStatus;
typedef unsigned int VAGenericID;
typedef VAGenericID VAConfigID;
typedef VAGenericID VAContextID;
typedef VAGenericID VASurfaceID;
typedef VAGenericID VABufferID;
typedef VAGenericID VAImageID;

#define VA_PADDING_LOW                  4
#define VA_STATUS_SUCCESS               0
#define VA_STATUS_ERROR_OPERATION_FAILED 1
#define VA_STATUS_ERROR_UNKNOWN         -1
#define VA_RT_FORMAT_YUV420             0x1u
#define VA_FOURCC_NV12                  0x3231564eu
#define VA_LSB_FIRST                    1
#define VAProfileH264ConstrainedBaseline 13
#define VAEntrypointEncSlice            6
#define VAConfigAttribRTFormat          0
#define VAConfigAttribRateControl       5
#define VAConfigAttribEncPackedHeaders  10
#define VA_RC_CBR                       0x2u
#define VA_ENC_PACKED_HEADER_SEQUENCE   0x1u
#define VA_ENC_PACKED_HEADER_PICTURE    0x2u
#define VAEncCodedBufferType            21
#define VAEncSequenceParameterBufferType 22
#define VAEncPictureParameterBufferType 23
#define VAEncPackedHeaderDataBufferType 26
#define VAEncMiscParameterBufferType    27

typedef struct {
    int type;
    uint32_t value;
} mock_VAConfigAttrib;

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
} mock_VAImageFormat;

typedef struct {
    VAImageID image_id;
    mock_VAImageFormat format;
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
} mock_VAImage;

typedef struct {
    uint32_t size;
    uint32_t bit_offset;
    uint32_t status;
    uint32_t reserved;
    void *buf;
    void *next;
    uint32_t va_reserved[VA_PADDING_LOW];
} mock_VACodedBufferSegment;

typedef struct {
    uint64_t init_calls;
    uint64_t term_calls;
    uint64_t sync_calls;
    uint64_t brc_buf_calls;
    uint64_t health_calls;
    uint64_t concurrent_term_while_hung;
} mock_va_counters_t;

typedef struct {
    int fd;
    int width;
    int height;
    int next_is_idr;
    uint8_t packed_hdr[256];
    size_t packed_len;
    uint8_t coded_data[512];
    mock_VACodedBufferSegment coded_seg;
    uint8_t *img_buf;
    size_t img_buf_sz;
    VABufferID next_buf_id;
    VABufferID coded_buf_id;
    VABufferID img_buf_id;
    VABufferID last_packed_id;
    uint8_t last_packed_tmp[256];
    size_t last_packed_tmp_len;
} mock_dpy_t;

static pthread_mutex_t g_mock_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_mock_cv = PTHREAD_COND_INITIALIZER;
static mock_va_counters_t g_cnt;
static int g_in_sync_hang = 0;
static int g_release_hang = 0;

static int env_int(const char *name, int def) {
    const char *v = getenv(name);
    if (!v || !v[0]) return def;
    return atoi(v);
}

void mock_va_reset_counters(void) {
    pthread_mutex_lock(&g_mock_mu);
    memset(&g_cnt, 0, sizeof(g_cnt));
    g_in_sync_hang = 0;
    g_release_hang = 0;
    pthread_mutex_unlock(&g_mock_mu);
}

void mock_va_get_counters(mock_va_counters_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_mock_mu);
    *out = g_cnt;
    pthread_mutex_unlock(&g_mock_mu);
}

void mock_va_release_hang(void) {
    pthread_mutex_lock(&g_mock_mu);
    g_release_hang = 1;
    pthread_cond_broadcast(&g_mock_cv);
    pthread_mutex_unlock(&g_mock_mu);
}

VADisplay vaGetDisplayDRM(int fd) {
    if (fd < 0) return NULL;
    mock_dpy_t *d = (mock_dpy_t *)calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->fd = fd;
    d->next_buf_id = 100;
    return d;
}

VAStatus vaInitialize(VADisplay dpy, int *major, int *minor) {
    if (!dpy) return VA_STATUS_ERROR_UNKNOWN;
    pthread_mutex_lock(&g_mock_mu);
    g_cnt.init_calls++;
    pthread_mutex_unlock(&g_mock_mu);
    if (env_int("MOCK_VA_FAIL_INIT", 0)) return VA_STATUS_ERROR_OPERATION_FAILED;
    if (major) *major = 1;
    if (minor) *minor = 22;
    return VA_STATUS_SUCCESS;
}

VAStatus vaTerminate(VADisplay dpy) {
    if (!dpy) return VA_STATUS_ERROR_UNKNOWN;
    pthread_mutex_lock(&g_mock_mu);
    g_cnt.term_calls++;
    if (g_in_sync_hang) g_cnt.concurrent_term_while_hung++;
    pthread_mutex_unlock(&g_mock_mu);
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    free(d->img_buf);
    free(d);
    return VA_STATUS_SUCCESS;
}

const char *vaQueryVendorString(VADisplay dpy) {
    (void)dpy;
    pthread_mutex_lock(&g_mock_mu);
    uint64_t n = ++g_cnt.health_calls;
    pthread_mutex_unlock(&g_mock_mu);
    int fail_after = env_int("MOCK_VA_FAIL_HEALTH_AFTER", 0);
    if (fail_after > 0 && (int)n >= fail_after) return NULL;
    return "Mock VAAPI iHD Driver 25.2.3";
}

VAStatus vaQueryConfigEntrypoints(VADisplay dpy, int profile, int *eps, int *num) {
    (void)dpy;
    if (!eps || !num) return VA_STATUS_ERROR_UNKNOWN;
    if (env_int("MOCK_VA_NO_H264", 0)) {
        *num = 0;
        return VA_STATUS_SUCCESS;
    }
    if (profile == VAProfileH264ConstrainedBaseline) {
        eps[0] = VAEntrypointEncSlice;
        *num = 1;
    } else {
        *num = 0;
    }
    return VA_STATUS_SUCCESS;
}

VAStatus vaGetConfigAttributes(VADisplay dpy, int profile, int ep,
                               mock_VAConfigAttrib *attribs, int num) {
    (void)dpy; (void)profile; (void)ep;
    for (int i = 0; i < num; i++) {
        if (attribs[i].type == VAConfigAttribRTFormat) {
            attribs[i].value = VA_RT_FORMAT_YUV420;
        } else if (attribs[i].type == VAConfigAttribRateControl) {
            attribs[i].value = VA_RC_CBR;
        } else if (attribs[i].type == VAConfigAttribEncPackedHeaders) {
            attribs[i].value = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE;
        }
    }
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateConfig(VADisplay dpy, int profile, int ep,
                        mock_VAConfigAttrib *attribs, int num, VAConfigID *cfg) {
    (void)dpy; (void)profile; (void)ep; (void)attribs; (void)num;
    if (cfg) *cfg = 1;
    return VA_STATUS_SUCCESS;
}

VAStatus vaDestroyConfig(VADisplay dpy, VAConfigID cfg) {
    (void)dpy; (void)cfg;
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateSurfaces(VADisplay dpy, unsigned int format,
                          unsigned int w, unsigned int h,
                          VASurfaceID *surfs, unsigned int num,
                          void *attribs, unsigned int num_attribs) {
    (void)format; (void)attribs; (void)num_attribs;
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    if (d) { d->width = (int)w; d->height = (int)h; }
    for (unsigned int i = 0; i < num; i++) surfs[i] = 10u + i;
    return VA_STATUS_SUCCESS;
}

VAStatus vaDestroySurfaces(VADisplay dpy, VASurfaceID *surfs, int num) {
    (void)dpy; (void)surfs; (void)num;
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateContext(VADisplay dpy, VAConfigID cfg, int w, int h, int flag,
                         VASurfaceID *targets, int num_targets, VAContextID *ctx) {
    (void)cfg; (void)flag; (void)targets; (void)num_targets;
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    if (d) { d->width = w; d->height = h; }
    if (ctx) *ctx = 1;
    return VA_STATUS_SUCCESS;
}

VAStatus vaDestroyContext(VADisplay dpy, VAContextID ctx) {
    (void)dpy; (void)ctx;
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateBuffer(VADisplay dpy, VAContextID ctx, int type,
                        unsigned int size, unsigned int num_elements,
                        void *data, VABufferID *buf) {
    (void)ctx; (void)num_elements;
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    if (!d || !buf) return VA_STATUS_ERROR_UNKNOWN;

    if (type == VAEncMiscParameterBufferType) {
        pthread_mutex_lock(&g_mock_mu);
        uint64_t n = ++g_cnt.brc_buf_calls;
        pthread_mutex_unlock(&g_mock_mu);
        int fail_after = env_int("MOCK_VA_FAIL_BRC_AFTER", 0);
        if (fail_after > 0 && (int)n >= fail_after) {
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }

    VABufferID id = d->next_buf_id++;
    if (type == VAEncCodedBufferType) {
        d->coded_buf_id = id;
    } else if (type == VAEncSequenceParameterBufferType) {
        d->next_is_idr = 1;
        d->packed_len = 0;
    } else if (type == VAEncPackedHeaderDataBufferType && data && size > 0) {
        if (d->packed_len + size <= sizeof(d->packed_hdr)) {
            memcpy(d->packed_hdr + d->packed_len, data, size);
            d->packed_len += size;
        }
    }
    *buf = id;
    return VA_STATUS_SUCCESS;
}

VAStatus vaDestroyBuffer(VADisplay dpy, VABufferID buf) {
    (void)dpy; (void)buf;
    return VA_STATUS_SUCCESS;
}

VAStatus vaBeginPicture(VADisplay dpy, VAContextID ctx, VASurfaceID target) {
    (void)ctx; (void)target;
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    if (d) {
        d->next_is_idr = 0;
        d->packed_len = 0;
    }
    return VA_STATUS_SUCCESS;
}

VAStatus vaRenderPicture(VADisplay dpy, VAContextID ctx, VABufferID *bufs, int num_bufs) {
    (void)dpy; (void)ctx; (void)bufs; (void)num_bufs;
    return VA_STATUS_SUCCESS;
}

VAStatus vaEndPicture(VADisplay dpy, VAContextID ctx) {
    (void)dpy; (void)ctx;
    return VA_STATUS_SUCCESS;
}

VAStatus vaSyncSurface(VADisplay dpy, VASurfaceID target) {
    (void)dpy; (void)target;
    pthread_mutex_lock(&g_mock_mu);
    uint64_t n = ++g_cnt.sync_calls;
    int hang_after = env_int("MOCK_VA_HANG_SYNC_AFTER", 0);
    if (hang_after > 0 && (int)n >= hang_after) {
        g_in_sync_hang = 1;
        while (!g_release_hang) {
            pthread_cond_wait(&g_mock_cv, &g_mock_mu);
        }
        g_in_sync_hang = 0;
        pthread_mutex_unlock(&g_mock_mu);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    pthread_mutex_unlock(&g_mock_mu);
    return VA_STATUS_SUCCESS;
}

VAStatus vaMapBuffer(VADisplay dpy, VABufferID buf, void **pbuf) {
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    if (!d || !pbuf) return VA_STATUS_ERROR_UNKNOWN;
    if (buf == d->img_buf_id) {
        *pbuf = d->img_buf;
        return VA_STATUS_SUCCESS;
    }
    if (buf == d->coded_buf_id) {
        size_t off = 0;
        if (d->next_is_idr && d->packed_len > 0) {
            memcpy(d->coded_data, d->packed_hdr, d->packed_len);
            off = d->packed_len;
        }
        static const uint8_t idr_nal[] = { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xa0 };
        static const uint8_t p_nal[]   = { 0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x24, 0x6c, 0x41 };
        const uint8_t *nal = d->next_is_idr ? idr_nal : p_nal;
        size_t nlen = d->next_is_idr ? sizeof(idr_nal) : sizeof(p_nal);
        memcpy(d->coded_data + off, nal, nlen);
        off += nlen;

        memset(&d->coded_seg, 0, sizeof(d->coded_seg));
        d->coded_seg.size = (uint32_t)off;
        d->coded_seg.buf = d->coded_data;
        d->coded_seg.next = NULL;
        *pbuf = &d->coded_seg;
        return VA_STATUS_SUCCESS;
    }
    return VA_STATUS_ERROR_UNKNOWN;
}

VAStatus vaUnmapBuffer(VADisplay dpy, VABufferID buf) {
    (void)dpy; (void)buf;
    return VA_STATUS_SUCCESS;
}

VAStatus vaDeriveImage(VADisplay dpy, VASurfaceID surf, mock_VAImage *img) {
    (void)surf;
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    if (!d || !img) return VA_STATUS_ERROR_UNKNOWN;
    int unaligned = env_int("MOCK_VA_UNALIGNED_IMAGE", 0);
    uint32_t stride = (uint32_t)((d->width + 15) & ~15);
    uint32_t y_off = unaligned ? 4u : 0u;
    if (unaligned) stride = (uint32_t)d->width + 2u;
    uint32_t uv_off = y_off + stride * (uint32_t)d->height;
    size_t need = (size_t)uv_off + (size_t)stride * (size_t)(d->height / 2) + 64u;
    if (need > d->img_buf_sz) {
        uint8_t *nb = (uint8_t *)realloc(d->img_buf, need);
        if (!nb) return VA_STATUS_ERROR_UNKNOWN;
        d->img_buf = nb;
        d->img_buf_sz = need;
    }
    d->img_buf_id = d->next_buf_id++;
    memset(img, 0, sizeof(*img));
    img->image_id = 1;
    img->format.fourcc = VA_FOURCC_NV12;
    img->format.byte_order = VA_LSB_FIRST;
    img->format.bits_per_pixel = 12;
    img->buf = d->img_buf_id;
    img->width = (uint16_t)d->width;
    img->height = (uint16_t)d->height;
    img->data_size = (uint32_t)need;
    img->num_planes = 2;
    img->pitches[0] = stride;
    img->pitches[1] = stride;
    img->offsets[0] = y_off;
    img->offsets[1] = uv_off;
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateImage(VADisplay dpy, mock_VAImageFormat *fmt, int w, int h, mock_VAImage *img) {
    (void)fmt;
    mock_dpy_t *d = (mock_dpy_t *)dpy;
    if (d) { d->width = w; d->height = h; }
    return vaDeriveImage(dpy, 0, img);
}

VAStatus vaDestroyImage(VADisplay dpy, VAImageID img) {
    (void)dpy; (void)img;
    return VA_STATUS_SUCCESS;
}

VAStatus vaPutImage(VADisplay dpy, VASurfaceID surf, VAImageID img,
                    int sx, int sy, unsigned int sw, unsigned int sh,
                    int dx, int dy, unsigned int dw, unsigned int dh) {
    (void)dpy; (void)surf; (void)img; (void)sx; (void)sy; (void)sw; (void)sh;
    (void)dx; (void)dy; (void)dw; (void)dh;
    return VA_STATUS_SUCCESS;
}

int vaMaxNumImageFormats(VADisplay dpy) {
    (void)dpy;
    return 1;
}

VAStatus vaQueryImageFormats(VADisplay dpy, mock_VAImageFormat *fmts, int *num) {
    (void)dpy;
    if (!fmts || !num) return VA_STATUS_ERROR_UNKNOWN;
    memset(&fmts[0], 0, sizeof(fmts[0]));
    fmts[0].fourcc = VA_FOURCC_NV12;
    fmts[0].byte_order = VA_LSB_FIRST;
    fmts[0].bits_per_pixel = 12;
    *num = 1;
    return VA_STATUS_SUCCESS;
}
