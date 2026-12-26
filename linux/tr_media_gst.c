/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "tr_media_gst.h"
#include "tr_media_vaapi.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---------- Minimal GStreamer 1.0 / GLib 2.0 ABI definitions ----------
 * Verified against GStreamer 1.22 / GLib 2.0 ABI; zero compile-time headers. */

typedef int tr_gboolean;
typedef unsigned int tr_guint;
typedef int tr_gint;
typedef uint64_t tr_guint64;
typedef unsigned long tr_gtype;
typedef void tr_gpointer;

typedef struct {
    uint32_t domain;
    int code;
    char *message;
} tr_gerror;

typedef struct {
    void *memory;
    int flags;
    uint8_t *data;
    size_t size;
    size_t maxsize;
    void *user_data[4];
    void *_gst_reserved[4];
} tr_gst_map_info;

#if defined(__LP64__) || defined(_LP64)
_Static_assert(sizeof(tr_gst_map_info) == 104, "GstMapInfo ABI size mismatch");
_Static_assert(sizeof(tr_gerror) == 16, "GError ABI size mismatch");
#endif

#define TR_G_TYPE_BOOLEAN            ((tr_gtype)(5u << 2))
#define TR_G_TYPE_INT                ((tr_gtype)(6u << 2))
#define TR_G_TYPE_UINT               ((tr_gtype)(7u << 2))

#define TR_GST_STATE_NULL            1
#define TR_GST_STATE_READY           2
#define TR_GST_STATE_PAUSED          3
#define TR_GST_STATE_PLAYING         4

#define TR_GST_STATE_CHANGE_FAILURE  0

#define TR_GST_FLOW_OK               0

#define TR_GST_MAP_READ              1
#define TR_GST_MAP_WRITE             2

#define TR_GST_MESSAGE_EOS           (1u << 0)
#define TR_GST_MESSAGE_ERROR         (1u << 1)

#define TR_GST_EVENT_CUSTOM_DOWNSTREAM 71686u
#define TR_GST_FORMAT_TIME           3

/* ---------- Candidate hardware H.264 encoder ranking ---------- */

typedef enum {
    TR_GST_ELEM_MPP = 0,
    TR_GST_ELEM_VA,
    TR_GST_ELEM_VAAPI,
    TR_GST_ELEM_V4L2,
    TR_GST_ELEM_NV
} tr_gst_elem_kind_t;

typedef struct {
    const char *name;
    tr_gst_elem_kind_t kind;
    int uses_bgra; /* 1 = feed BGRA directly, 0 = convert BGRA -> NV12 */
} tr_gst_candidate_t;

static const tr_gst_candidate_t g_gst_candidates[] = {
    { "mpph264enc",   TR_GST_ELEM_MPP,   1 },
    { "vah264enc",    TR_GST_ELEM_VA,    0 },
    { "vaapih264enc", TR_GST_ELEM_VAAPI, 0 },
    { "v4l2h264enc",  TR_GST_ELEM_V4L2,  0 },
    { "nvh264enc",    TR_GST_ELEM_NV,    1 },
};
#define TR_GST_NUM_CANDIDATES ((int)(sizeof(g_gst_candidates) / sizeof(g_gst_candidates[0])))

static const tr_gst_candidate_t *find_candidate_by_name(const char *name) {
    if (!name || !name[0]) return NULL;
    for (int i = 0; i < TR_GST_NUM_CANDIDATES; i++) {
        if (strcmp(g_gst_candidates[i].name, name) == 0) {
            return &g_gst_candidates[i];
        }
    }
    return NULL;
}

/* ---------- Runtime dlopen symbol table ---------- */

typedef void (*fn_g_free)(void *mem);
typedef void (*fn_g_error_free)(tr_gerror *err);
typedef void (*fn_g_object_set)(void *obj, const char *first_prop, ...);
typedef void (*fn_g_object_unref)(void *obj);

typedef tr_gboolean (*fn_gst_init_check)(int *argc, char ***argv, tr_gerror **err);
typedef void *(*fn_gst_element_factory_find)(const char *name);
typedef void *(*fn_gst_element_factory_make)(const char *factoryname, const char *name);
typedef void *(*fn_gst_pipeline_new)(const char *name);
typedef tr_gboolean (*fn_gst_bin_add)(void *bin, void *element);
typedef tr_gboolean (*fn_gst_element_link)(void *src, void *dest);
typedef tr_gboolean (*fn_gst_element_link_filtered)(void *src, void *dest, void *caps);
typedef int (*fn_gst_element_set_state)(void *element, int state);
typedef int (*fn_gst_element_get_state)(void *element, int *state, int *pending, tr_guint64 timeout);
typedef tr_gboolean (*fn_gst_element_send_event)(void *element, void *event);
typedef void *(*fn_gst_element_get_bus)(void *element);
typedef void *(*fn_gst_bus_timed_pop_filtered)(void *bus, tr_guint64 timeout, tr_guint types);
typedef void (*fn_gst_message_parse_error)(void *msg, tr_gerror **gerror, char **debug);
typedef void *(*fn_gst_caps_from_string)(const char *str);
typedef void *(*fn_gst_buffer_new_allocate)(void *alloc, size_t size, void *params);
typedef tr_gboolean (*fn_gst_buffer_map)(void *buf, tr_gst_map_info *info, int flags);
typedef void (*fn_gst_buffer_unmap)(void *buf, tr_gst_map_info *info);
typedef void *(*fn_gst_sample_get_buffer)(void *sample);
typedef void *(*fn_gst_structure_new)(const char *name, const char *firstfield, ...);
typedef void *(*fn_gst_event_new_custom)(tr_guint type, void *structure);
typedef void (*fn_gst_mini_object_unref)(void *mini_obj);
typedef void (*fn_gst_object_unref)(void *obj);

typedef void (*fn_gst_app_src_set_caps)(void *appsrc, void *caps);
typedef int (*fn_gst_app_src_push_buffer)(void *appsrc, void *buf);
typedef int (*fn_gst_app_src_end_of_stream)(void *appsrc);
typedef void *(*fn_gst_app_sink_try_pull_sample)(void *appsink, tr_guint64 timeout);

typedef struct {
    int loaded;
    int loaded_from_override;
    int init_done;
    pid_t pid;
    void *h_glib;
    void *h_gobj;
    void *h_gst;
    void *h_app;
    char load_err[192];

    fn_g_free g_free;
    fn_g_error_free g_error_free;
    fn_g_object_set g_object_set;
    fn_g_object_unref g_object_unref;

    fn_gst_init_check gst_init_check;
    fn_gst_element_factory_find gst_element_factory_find;
    fn_gst_element_factory_make gst_element_factory_make;
    fn_gst_pipeline_new gst_pipeline_new;
    fn_gst_bin_add gst_bin_add;
    fn_gst_element_link gst_element_link;
    fn_gst_element_link_filtered gst_element_link_filtered;
    fn_gst_element_set_state gst_element_set_state;
    fn_gst_element_get_state gst_element_get_state;
    fn_gst_element_send_event gst_element_send_event;
    fn_gst_element_get_bus gst_element_get_bus;
    fn_gst_bus_timed_pop_filtered gst_bus_timed_pop_filtered;
    fn_gst_message_parse_error gst_message_parse_error;
    fn_gst_caps_from_string gst_caps_from_string;
    fn_gst_buffer_new_allocate gst_buffer_new_allocate;
    fn_gst_buffer_map gst_buffer_map;
    fn_gst_buffer_unmap gst_buffer_unmap;
    fn_gst_sample_get_buffer gst_sample_get_buffer;
    fn_gst_structure_new gst_structure_new;
    fn_gst_event_new_custom gst_event_new_custom;
    fn_gst_mini_object_unref gst_mini_object_unref;
    fn_gst_object_unref gst_object_unref;

    fn_gst_app_src_set_caps gst_app_src_set_caps;
    fn_gst_app_src_push_buffer gst_app_src_push_buffer;
    fn_gst_app_src_end_of_stream gst_app_src_end_of_stream;
    fn_gst_app_sink_try_pull_sample gst_app_sink_try_pull_sample;
} tr_gst_syms_t;

static pthread_mutex_t g_gst_mu = PTHREAD_MUTEX_INITIALIZER;
static tr_gst_syms_t g_syms;
static tr_gst_probe_info g_probe_cache;
static pid_t g_probe_pid = 0;

static uint64_t gst_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint64_t gst_now_ms(void) {
    return gst_now_us() / 1000ull;
}

static void gst_set_err(char *buf, size_t cap, const char *fmt, ...) {
    if (!buf || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
}

static int gst_env_int(const char *name, int defv, int minv, int maxv) {
    const char *v = getenv(name);
    if (!v || !v[0]) return defv;
    char *ep = NULL;
    long n = strtol(v, &ep, 10);
    if (!ep || *ep != '\0') return defv;
    if (n < minv) n = minv;
    if (n > maxv) n = maxv;
    return (int)n;
}

static void *gst_open_so(const char *env_override, const char *soname, char *err, size_t err_cap) {
    const char *single = getenv("TR_GST_LIB_PATH");
    if (single && single[0]) {
        void *h = dlopen(single, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            const char *de = dlerror();
            gst_set_err(err, err_cap, "dlopen(%s) failed: %s", single, de ? de : "unknown");
        }
        return h;
    }
    const char *ov = env_override ? getenv(env_override) : NULL;
    const char *target = (ov && ov[0]) ? ov : soname;
    void *h = dlopen(target, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char *de = dlerror();
        gst_set_err(err, err_cap, "dlopen(%s) failed: %s", target, de ? de : "unknown");
    }
    return h;
}

#define LOAD_SYM(handle, field, symname) do { \
    void *_p = dlsym((handle), (symname)); \
    if (!_p) { \
        gst_set_err(err, err_cap, "dlsym missing symbol: %s", (symname)); \
        goto fail; \
    } \
    memcpy(&s->field, &_p, sizeof(_p)); \
} while (0)

static int gst_syms_ensure_locked(char *err, size_t err_cap) {
    pid_t cur_pid = getpid();
    tr_gst_syms_t *s = &g_syms;

    if (s->pid != cur_pid) {
        memset(s, 0, sizeof(*s));
        s->pid = cur_pid;
    }
    if (s->loaded) {
        return 0;
    }

    s->h_glib = gst_open_so("TR_GST_LIB_GLIB", "libglib-2.0.so.0", err, err_cap);
    if (!s->h_glib) goto fail;
    s->h_gobj = gst_open_so("TR_GST_LIB_GOBJECT", "libgobject-2.0.so.0", err, err_cap);
    if (!s->h_gobj) goto fail;
    s->h_gst = gst_open_so("TR_GST_LIB_GSTREAMER", "libgstreamer-1.0.so.0", err, err_cap);
    if (!s->h_gst) goto fail;
    s->h_app = gst_open_so("TR_GST_LIB_GSTAPP", "libgstapp-1.0.so.0", err, err_cap);
    if (!s->h_app) goto fail;

    LOAD_SYM(s->h_glib, g_free, "g_free");
    LOAD_SYM(s->h_glib, g_error_free, "g_error_free");

    LOAD_SYM(s->h_gobj, g_object_set, "g_object_set");
    LOAD_SYM(s->h_gobj, g_object_unref, "g_object_unref");

    LOAD_SYM(s->h_gst, gst_init_check, "gst_init_check");
    LOAD_SYM(s->h_gst, gst_element_factory_find, "gst_element_factory_find");
    LOAD_SYM(s->h_gst, gst_element_factory_make, "gst_element_factory_make");
    LOAD_SYM(s->h_gst, gst_pipeline_new, "gst_pipeline_new");
    LOAD_SYM(s->h_gst, gst_bin_add, "gst_bin_add");
    LOAD_SYM(s->h_gst, gst_element_link, "gst_element_link");
    LOAD_SYM(s->h_gst, gst_element_link_filtered, "gst_element_link_filtered");
    LOAD_SYM(s->h_gst, gst_element_set_state, "gst_element_set_state");
    LOAD_SYM(s->h_gst, gst_element_get_state, "gst_element_get_state");
    LOAD_SYM(s->h_gst, gst_element_send_event, "gst_element_send_event");
    LOAD_SYM(s->h_gst, gst_element_get_bus, "gst_element_get_bus");
    LOAD_SYM(s->h_gst, gst_bus_timed_pop_filtered, "gst_bus_timed_pop_filtered");
    LOAD_SYM(s->h_gst, gst_message_parse_error, "gst_message_parse_error");
    LOAD_SYM(s->h_gst, gst_caps_from_string, "gst_caps_from_string");
    LOAD_SYM(s->h_gst, gst_buffer_new_allocate, "gst_buffer_new_allocate");
    LOAD_SYM(s->h_gst, gst_buffer_map, "gst_buffer_map");
    LOAD_SYM(s->h_gst, gst_buffer_unmap, "gst_buffer_unmap");
    LOAD_SYM(s->h_gst, gst_sample_get_buffer, "gst_sample_get_buffer");
    LOAD_SYM(s->h_gst, gst_structure_new, "gst_structure_new");
    LOAD_SYM(s->h_gst, gst_event_new_custom, "gst_event_new_custom");
    LOAD_SYM(s->h_gst, gst_mini_object_unref, "gst_mini_object_unref");
    LOAD_SYM(s->h_gst, gst_object_unref, "gst_object_unref");

    LOAD_SYM(s->h_app, gst_app_src_set_caps, "gst_app_src_set_caps");
    LOAD_SYM(s->h_app, gst_app_src_push_buffer, "gst_app_src_push_buffer");
    LOAD_SYM(s->h_app, gst_app_src_end_of_stream, "gst_app_src_end_of_stream");
    LOAD_SYM(s->h_app, gst_app_sink_try_pull_sample, "gst_app_sink_try_pull_sample");

    /* Prevent fork-based plugin registry scanner from interfering with host signals/Xvfb. */
    setenv("GST_REGISTRY_FORK", "no", 0);
    if (!s->init_done) {
        tr_gerror *gerr = NULL;
        if (!s->gst_init_check(NULL, NULL, &gerr)) {
            const char *m = (gerr && gerr->message) ? gerr->message : "gst_init_check failed";
            gst_set_err(err, err_cap, "gst_init_check failed: %s", m);
            if (gerr) s->g_error_free(gerr);
            goto fail;
        }
        if (gerr) s->g_error_free(gerr);
        s->init_done = 1;
    }

    const char *single = getenv("TR_GST_LIB_PATH");
    s->loaded_from_override = (single && single[0]) ? 1 : 0;
    s->loaded = 1;
    s->load_err[0] = '\0';
    return 0;

fail:
    if (s->h_app) { dlclose(s->h_app); s->h_app = NULL; }
    if (s->h_gst) { dlclose(s->h_gst); s->h_gst = NULL; }
    if (s->h_gobj) { dlclose(s->h_gobj); s->h_gobj = NULL; }
    if (s->h_glib) { dlclose(s->h_glib); s->h_glib = NULL; }
    s->loaded = 0;
    snprintf(s->load_err, sizeof(s->load_err), "%s", (err && err[0]) ? err : "gst dlopen failed");
    return TR_GST_ERR_UNAVAILABLE;
}

#undef LOAD_SYM

/* ---------- Configuration validation ---------- */

int tr_gst_validate_config(const tr_gst_enc_config *cfg,
                           char *err, size_t err_cap) {
    if (!cfg) {
        gst_set_err(err, err_cap, "null config");
        return TR_GST_ERR_INVALID;
    }
    if (cfg->width < TR_GST_MIN_WIDTH || cfg->width > TR_GST_MAX_WIDTH || (cfg->width & 1) != 0) {
        gst_set_err(err, err_cap, "invalid width %d (must be even in [%d,%d])",
                    cfg->width, TR_GST_MIN_WIDTH, TR_GST_MAX_WIDTH);
        return TR_GST_ERR_INVALID;
    }
    if (cfg->height < TR_GST_MIN_HEIGHT || cfg->height > TR_GST_MAX_HEIGHT || (cfg->height & 1) != 0) {
        gst_set_err(err, err_cap, "invalid height %d (must be even in [%d,%d])",
                    cfg->height, TR_GST_MIN_HEIGHT, TR_GST_MAX_HEIGHT);
        return TR_GST_ERR_INVALID;
    }
    if (cfg->fps < TR_GST_MIN_FPS || cfg->fps > TR_GST_MAX_FPS) {
        gst_set_err(err, err_cap, "invalid fps %d", cfg->fps);
        return TR_GST_ERR_INVALID;
    }
    if (cfg->bitrate_kbps < TR_GST_MIN_BITRATE_KBPS || cfg->bitrate_kbps > TR_GST_MAX_BITRATE_KBPS) {
        gst_set_err(err, err_cap, "invalid bitrate_kbps %d", cfg->bitrate_kbps);
        return TR_GST_ERR_INVALID;
    }
    if (cfg->keyint < TR_GST_MIN_KEYINT || cfg->keyint > TR_GST_MAX_KEYINT) {
        gst_set_err(err, err_cap, "invalid keyint %d", cfg->keyint);
        return TR_GST_ERR_INVALID;
    }
    if (cfg->timeout_ms < 0 ||
        (cfg->timeout_ms > 0 &&
         (cfg->timeout_ms < TR_GST_MIN_TIMEOUT_MS || cfg->timeout_ms > TR_GST_MAX_TIMEOUT_MS))) {
        gst_set_err(err, err_cap, "invalid timeout_ms %d", cfg->timeout_ms);
        return TR_GST_ERR_INVALID;
    }
    if (cfg->element && cfg->element[0] && !find_candidate_by_name(cfg->element)) {
        gst_set_err(err, err_cap, "unsupported gst encoder element '%s'", cfg->element);
        return TR_GST_ERR_INVALID;
    }
    return TR_GST_OK;
}

/* ---------- Per-session worker & pipeline state (F-01 isolation) ---------- */

typedef enum {
    TR_GST_CMD_NONE = 0,
    TR_GST_CMD_OPEN,
    TR_GST_CMD_ENCODE,
    TR_GST_CMD_CLOSE
} tr_gst_cmd_t;

struct tr_gst_enc {
    tr_gst_syms_t syms;
    tr_gst_enc_config cfg;
    const tr_gst_candidate_t *cand;
    int timeout_ms;

    /* Worker thread & bounded condvar synchronization (CLOCK_MONOTONIC) */
    pthread_mutex_t mu;
    pthread_cond_t req_cv;
    pthread_cond_t done_cv;
    pthread_t worker;
    int worker_started;
    int worker_exited;
    int detach_on_exit;
    int caller_detached;

    tr_gst_cmd_t cmd;
    int cmd_done;
    int cmd_rc;

    /* Current encode input (valid while req active) */
    const uint8_t *req_bgra;
    int req_stride;
    int req_force_idr;

    /* Rate-limited BRC update state (protected by mu) */
    uint32_t pending_bps;
    uint32_t applied_bps;
    uint64_t last_brc_ms;
    uint64_t brc_submit_count;

    /* Poison / error introspection (atomic + mu) */
    int poisoned;
    char last_err[192];

    /* Worker-thread-exclusive GStreamer pipeline objects */
    void *pipeline;
    void *appsrc;
    void *hw_enc;
    void *parser;
    void *appsink;
    void *bus;
    uint8_t *nv12_buf;
    size_t nv12_cap;
    uint64_t frame_idx;

    /* Output AnnexB buffer + cached SPS/PPS owned by enc */
    uint8_t *out_buf;
    size_t out_cap;
    size_t out_len;
    int out_is_keyframe;
    uint8_t *sps_buf;
    size_t sps_len;
    uint8_t *pps_buf;
    size_t pps_len;
};

static int cond_timedwait_mono_ms(pthread_cond_t *cv, pthread_mutex_t *mu, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(cv, mu, &ts);
}

static void worker_set_err(tr_gst_enc *e, const char *fmt, ...) {
    char tmp[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&e->mu);
    snprintf(e->last_err, sizeof(e->last_err), "%s", tmp);
    pthread_mutex_unlock(&e->mu);
}

static void worker_close_pipeline(tr_gst_enc *e) {
    if (e->pipeline) {
        (void)e->syms.gst_element_set_state(e->pipeline, TR_GST_STATE_NULL);
    }
    if (e->bus) {
        e->syms.gst_object_unref(e->bus);
        e->bus = NULL;
    }
    if (e->pipeline) {
        e->syms.gst_object_unref(e->pipeline);
        e->pipeline = NULL;
    }
    /* Elements added to pipeline are owned by the bin. */
    e->appsrc = NULL;
    e->hw_enc = NULL;
    e->parser = NULL;
    e->appsink = NULL;
}

static int worker_check_bus_error(tr_gst_enc *e) {
    if (!e->bus) return 0;
    void *msg = e->syms.gst_bus_timed_pop_filtered(e->bus, 0,
                                                   TR_GST_MESSAGE_ERROR | TR_GST_MESSAGE_EOS);
    if (!msg) return 0;

    tr_gerror *gerr = NULL;
    char *dbg = NULL;
    e->syms.gst_message_parse_error(msg, &gerr, &dbg);
    const char *m = (gerr && gerr->message) ? gerr->message : "pipeline bus error/eos";
    worker_set_err(e, "gst bus error on element %s: %s", e->cand->name, m);
    if (gerr) e->syms.g_error_free(gerr);
    if (dbg) e->syms.g_free(dbg);
    e->syms.gst_mini_object_unref(msg);
    return TR_GST_ERR_ENCODE;
}

static void worker_configure_hw_enc(tr_gst_enc *e) {
    uint32_t kbps = (uint32_t)e->cfg.bitrate_kbps;
    uint32_t bps = kbps * 1000u;
    int keyint = e->cfg.keyint;

    switch (e->cand->kind) {
    case TR_GST_ELEM_MPP:
        /* gstreamer-rockchip mpph264enc: RGA HW BGRA->NV12, zero-latency CBR, SPS/PPS each IDR */
        e->syms.g_object_set(e->hw_enc,
                             "rc-mode", (tr_gint)1,
                             "bps", (tr_guint)bps,
                             "gop", (tr_gint)keyint,
                             "max-reenc", (tr_guint)0,
                             "max-pending", (tr_guint)1,
                             "header-mode", (tr_gint)1,
                             "zero-copy-pkt", (tr_gboolean)1,
                             NULL);
        break;
    case TR_GST_ELEM_VA:
        e->syms.g_object_set(e->hw_enc,
                             "rate-control", (tr_gint)2,
                             "bitrate", (tr_guint)kbps,
                             "key-int-max", (tr_guint)keyint,
                             "b-frames", (tr_guint)0,
                             "target-usage", (tr_guint)7,
                             "aud", (tr_gboolean)0,
                             NULL);
        break;
    case TR_GST_ELEM_VAAPI:
        e->syms.g_object_set(e->hw_enc,
                             "rate-control", (tr_gint)2,
                             "bitrate", (tr_guint)kbps,
                             "keyframe-period", (tr_guint)keyint,
                             "max-bframes", (tr_guint)0,
                             NULL);
        break;
    case TR_GST_ELEM_V4L2: {
        void *ctrls = e->syms.gst_structure_new("controls",
                                                "video_bitrate", TR_G_TYPE_INT, (tr_gint)bps,
                                                "video_bitrate_mode", TR_G_TYPE_INT, (tr_gint)1,
                                                "prepend_sps_and_pps_to_idr", TR_G_TYPE_INT, (tr_gint)1,
                                                NULL);
        if (ctrls) {
            e->syms.g_object_set(e->hw_enc, "extra-controls", ctrls, NULL);
            /* extra-controls takes a copy or refs; GstStructure owned by caller when passed via boxed,
             * avoid double-free by not unreffing GstStructure via mini_object_unref (GstStructure is boxed). */
        }
        break;
    }
    case TR_GST_ELEM_NV:
        e->syms.g_object_set(e->hw_enc,
                             "rc-mode", (tr_gint)2,
                             "bitrate", (tr_guint)kbps,
                             "gop-size", (tr_gint)keyint,
                             "bframes", (tr_guint)0,
                             "zerolatency", (tr_gboolean)1,
                             NULL);
        break;
    }
}

static int worker_apply_brc(tr_gst_enc *e, uint32_t bps) {
    uint32_t kbps = bps / 1000u;
    if (kbps < TR_GST_MIN_BITRATE_KBPS) kbps = TR_GST_MIN_BITRATE_KBPS;
    if (kbps > TR_GST_MAX_BITRATE_KBPS) kbps = TR_GST_MAX_BITRATE_KBPS;
    bps = kbps * 1000u;

    switch (e->cand->kind) {
    case TR_GST_ELEM_MPP:
        e->syms.g_object_set(e->hw_enc, "bps", (tr_guint)bps, NULL);
        break;
    case TR_GST_ELEM_VA:
    case TR_GST_ELEM_VAAPI:
    case TR_GST_ELEM_NV:
        e->syms.g_object_set(e->hw_enc, "bitrate", (tr_guint)kbps, NULL);
        break;
    case TR_GST_ELEM_V4L2: {
        void *ctrls = e->syms.gst_structure_new("controls",
                                                "video_bitrate", TR_G_TYPE_INT, (tr_gint)bps,
                                                NULL);
        if (ctrls) {
            e->syms.g_object_set(e->hw_enc, "extra-controls", ctrls, NULL);
        }
        break;
    }
    }

    if (worker_check_bus_error(e) != 0) {
        return TR_GST_ERR_BRC;
    }
    return TR_GST_OK;
}

static int worker_open_pipeline(tr_gst_enc *e) {
    const char *ename = e->cand->name;
    void *in_caps = NULL;
    void *out_caps = NULL;

    e->pipeline = e->syms.gst_pipeline_new("tr-gst-enc");
    if (!e->pipeline) {
        worker_set_err(e, "gst_pipeline_new failed for element %s", ename);
        return TR_GST_ERR_OPEN;
    }

    e->appsrc = e->syms.gst_element_factory_make("appsrc", "tr_src");
    e->hw_enc = e->syms.gst_element_factory_make(ename, "tr_enc");
    e->parser = e->syms.gst_element_factory_make("h264parse", "tr_parse");
    e->appsink = e->syms.gst_element_factory_make("appsink", "tr_sink");
    if (!e->appsrc || !e->hw_enc || !e->appsink) {
        worker_set_err(e, "gst_element_factory_make failed for element %s (src=%d enc=%d sink=%d)",
                       ename, e->appsrc != NULL, e->hw_enc != NULL, e->appsink != NULL);
        if (e->appsrc) e->syms.gst_object_unref(e->appsrc);
        if (e->hw_enc) e->syms.gst_object_unref(e->hw_enc);
        if (e->parser) e->syms.gst_object_unref(e->parser);
        if (e->appsink) e->syms.gst_object_unref(e->appsink);
        e->appsrc = e->hw_enc = e->parser = e->appsink = NULL;
        worker_close_pipeline(e);
        return TR_GST_ERR_OPEN;
    }

    e->syms.g_object_set(e->appsrc,
                         "is-live", (tr_gboolean)1,
                         "format", (tr_gint)TR_GST_FORMAT_TIME,
                         "do-timestamp", (tr_gboolean)1,
                         "block", (tr_gboolean)0,
                         NULL);
    worker_configure_hw_enc(e);
    if (e->parser) {
        e->syms.g_object_set(e->parser, "config-interval", (tr_gint)-1, NULL);
    }
    e->syms.g_object_set(e->appsink,
                         "sync", (tr_gboolean)0,
                         "drop", (tr_gboolean)0,
                         "max-buffers", (tr_guint)2,
                         NULL);

    char capstr[256];
    snprintf(capstr, sizeof(capstr),
             "video/x-raw,format=%s,width=%d,height=%d,framerate=%d/1",
             e->cand->uses_bgra ? "BGRA" : "NV12",
             e->cfg.width, e->cfg.height, e->cfg.fps);
    in_caps = e->syms.gst_caps_from_string(capstr);
    out_caps = e->syms.gst_caps_from_string("video/x-h264,stream-format=byte-stream,alignment=au");
    if (!in_caps || !out_caps) {
        worker_set_err(e, "gst_caps_from_string failed for element %s", ename);
        if (in_caps) e->syms.gst_mini_object_unref(in_caps);
        if (out_caps) e->syms.gst_mini_object_unref(out_caps);
        e->syms.gst_object_unref(e->appsrc);
        e->syms.gst_object_unref(e->hw_enc);
        if (e->parser) e->syms.gst_object_unref(e->parser);
        e->syms.gst_object_unref(e->appsink);
        e->appsrc = e->hw_enc = e->parser = e->appsink = NULL;
        worker_close_pipeline(e);
        return TR_GST_ERR_OPEN;
    }
    e->syms.gst_app_src_set_caps(e->appsrc, in_caps);

    (void)e->syms.gst_bin_add(e->pipeline, e->appsrc);
    (void)e->syms.gst_bin_add(e->pipeline, e->hw_enc);
    if (e->parser) (void)e->syms.gst_bin_add(e->pipeline, e->parser);
    (void)e->syms.gst_bin_add(e->pipeline, e->appsink);

    tr_gboolean linked = 0;
    if (e->syms.gst_element_link_filtered(e->appsrc, e->hw_enc, in_caps)) {
        if (e->parser) {
            linked = e->syms.gst_element_link(e->hw_enc, e->parser) &&
                     e->syms.gst_element_link_filtered(e->parser, e->appsink, out_caps);
        } else {
            linked = e->syms.gst_element_link_filtered(e->hw_enc, e->appsink, out_caps);
        }
    }
    e->syms.gst_mini_object_unref(in_caps);
    e->syms.gst_mini_object_unref(out_caps);
    if (!linked) {
        worker_set_err(e, "gst pipeline link failed for element %s (%dx%d)",
                       ename, e->cfg.width, e->cfg.height);
        worker_close_pipeline(e);
        return TR_GST_ERR_OPEN;
    }

    e->bus = e->syms.gst_element_get_bus(e->pipeline);

    if (!e->cand->uses_bgra) {
        size_t need = (size_t)e->cfg.width * (size_t)e->cfg.height * 3u / 2u;
        e->nv12_buf = (uint8_t *)malloc(need);
        if (!e->nv12_buf) {
            worker_set_err(e, "nv12 alloc failed for element %s", ename);
            worker_close_pipeline(e);
            return TR_GST_ERR_OOM;
        }
        e->nv12_cap = need;
    }

    int st_rc = e->syms.gst_element_set_state(e->pipeline, TR_GST_STATE_PLAYING);
    if (st_rc == TR_GST_STATE_CHANGE_FAILURE) {
        if (worker_check_bus_error(e) == 0) {
            worker_set_err(e, "gst state PLAYING failed for element %s", ename);
        }
        worker_close_pipeline(e);
        return TR_GST_ERR_OPEN;
    }

    /* The sink may need the first buffer to finish preroll. This worker
     * cannot push it until OPEN returns, so only poll for immediate errors. */
    st_rc = e->syms.gst_element_get_state(e->pipeline, NULL, NULL, 0);
    if (st_rc == TR_GST_STATE_CHANGE_FAILURE) {
        if (worker_check_bus_error(e) == 0) {
            worker_set_err(e, "gst get_state PLAYING failed for element %s", ename);
        }
        worker_close_pipeline(e);
        return TR_GST_ERR_OPEN;
    }

    e->applied_bps = (uint32_t)e->cfg.bitrate_kbps * 1000u;
    e->last_brc_ms = gst_now_ms();
    e->frame_idx = 0;
    return TR_GST_OK;
}

static int worker_encode_frame(tr_gst_enc *e) {
    const char *ename = e->cand->name;

    /* Apply rate-limited BRC update if due */
    uint32_t apply_bps = 0;
    pthread_mutex_lock(&e->mu);
    if (e->pending_bps && e->pending_bps != e->applied_bps) {
        uint64_t now = gst_now_ms();
        if (now >= e->last_brc_ms + TR_GST_BRC_MIN_INTERVAL_MS) {
            apply_bps = e->pending_bps;
            e->pending_bps = 0;
            e->applied_bps = apply_bps;
            e->last_brc_ms = now;
            e->brc_submit_count++;
        }
    }
    pthread_mutex_unlock(&e->mu);
    if (apply_bps) {
        int brc = worker_apply_brc(e, apply_bps);
        if (brc != TR_GST_OK) {
            return brc;
        }
    }

    int expect_idr = (e->frame_idx == 0 || e->req_force_idr) ? 1 : 0;
    if (e->req_force_idr && e->frame_idx > 0) {
        void *st = e->syms.gst_structure_new("GstForceKeyUnit",
                                             "all-headers", TR_G_TYPE_BOOLEAN, (tr_gboolean)1,
                                             NULL);
        if (st) {
            void *ev = e->syms.gst_event_new_custom(TR_GST_EVENT_CUSTOM_DOWNSTREAM, st);
            if (ev) {
                (void)e->syms.gst_element_send_event(e->appsrc, ev);
            }
        }
    }

    size_t frame_bytes = e->cand->uses_bgra
        ? ((size_t)e->cfg.width * (size_t)e->cfg.height * 4u)
        : ((size_t)e->cfg.width * (size_t)e->cfg.height * 3u / 2u);

    void *gbuf = e->syms.gst_buffer_new_allocate(NULL, frame_bytes, NULL);
    if (!gbuf) {
        worker_set_err(e, "gst_buffer_new_allocate failed for element %s", ename);
        return TR_GST_ERR_OOM;
    }

    tr_gst_map_info wmap;
    memset(&wmap, 0, sizeof(wmap));
    if (!e->syms.gst_buffer_map(gbuf, &wmap, TR_GST_MAP_WRITE) || !wmap.data || wmap.size < frame_bytes) {
        e->syms.gst_mini_object_unref(gbuf);
        worker_set_err(e, "gst_buffer_map(WRITE) failed for element %s", ename);
        return TR_GST_ERR_ENCODE;
    }

    if (e->cand->uses_bgra) {
        size_t row_bytes = (size_t)e->cfg.width * 4u;
        if (e->req_stride == (int)row_bytes) {
            memcpy(wmap.data, e->req_bgra, frame_bytes);
        } else {
            for (int y = 0; y < e->cfg.height; y++) {
                memcpy(wmap.data + (size_t)y * row_bytes,
                       e->req_bgra + (size_t)y * (size_t)e->req_stride,
                       row_bytes);
            }
        }
    } else {
        uint8_t *y_dst = wmap.data;
        uint8_t *uv_dst = wmap.data + (size_t)e->cfg.width * (size_t)e->cfg.height;
        tr_vaapi_bgra_to_nv12_strided(e->req_bgra, e->cfg.width, e->cfg.height,
                                      e->req_stride,
                                      y_dst, e->cfg.width, uv_dst, e->cfg.width);
    }
    e->syms.gst_buffer_unmap(gbuf, &wmap);

    int frc = e->syms.gst_app_src_push_buffer(e->appsrc, gbuf);
    if (frc != TR_GST_FLOW_OK) {
        if (worker_check_bus_error(e) == 0) {
            worker_set_err(e, "gst appsrc push_buffer failed (flow=%d) for element %s", frc, ename);
        }
        return TR_GST_ERR_ENCODE;
    }

    tr_guint64 pull_ns = (tr_guint64)e->timeout_ms * 1000000ull;
    void *sample = e->syms.gst_app_sink_try_pull_sample(e->appsink, pull_ns);
    if (!sample) {
        if (worker_check_bus_error(e) != 0) {
            return TR_GST_ERR_ENCODE;
        }
        worker_set_err(e, "gst appsink timeout (%d ms) for element %s", e->timeout_ms, ename);
        return TR_GST_ERR_TIMEOUT;
    }

    void *obuf = e->syms.gst_sample_get_buffer(sample);
    if (!obuf) {
        e->syms.gst_mini_object_unref(sample);
        worker_set_err(e, "gst sample has null buffer for element %s", ename);
        return TR_GST_ERR_ENCODE;
    }

    tr_gst_map_info rmap;
    memset(&rmap, 0, sizeof(rmap));
    if (!e->syms.gst_buffer_map(obuf, &rmap, TR_GST_MAP_READ) || !rmap.data || rmap.size == 0) {
        e->syms.gst_mini_object_unref(sample);
        worker_set_err(e, "gst_buffer_map(READ) failed for element %s", ename);
        return TR_GST_ERR_ENCODE;
    }

    if (rmap.size > e->out_cap) {
        uint8_t *nb = (uint8_t *)realloc(e->out_buf, rmap.size);
        if (!nb) {
            e->syms.gst_buffer_unmap(obuf, &rmap);
            e->syms.gst_mini_object_unref(sample);
            worker_set_err(e, "output buffer realloc failed for element %s", ename);
            return TR_GST_ERR_OOM;
        }
        e->out_buf = nb;
        e->out_cap = rmap.size;
    }
    memcpy(e->out_buf, rmap.data, rmap.size);
    e->out_len = rmap.size;

    e->syms.gst_buffer_unmap(obuf, &rmap);
    e->syms.gst_mini_object_unref(sample);

    if (worker_check_bus_error(e) != 0) {
        return TR_GST_ERR_ENCODE;
    }

    tr_vaapi_au_info au;
    if (tr_vaapi_validate_annexb_au(e->out_buf, e->out_len, expect_idr, &au) != 0) {
        worker_set_err(e, "gst invalid annexb au from element %s (expect_idr=%d has_sps=%d has_pps=%d has_idr=%d)",
                       ename, expect_idr, au.has_sps, au.has_pps, au.has_idr);
        return TR_GST_ERR_ENCODE;
    }

    if (au.sps && au.sps_len > 0) {
        uint8_t *ns = (uint8_t *)realloc(e->sps_buf, au.sps_len);
        if (ns) {
            memcpy(ns, au.sps, au.sps_len);
            e->sps_buf = ns;
            e->sps_len = au.sps_len;
        }
    }
    if (au.pps && au.pps_len > 0) {
        uint8_t *np = (uint8_t *)realloc(e->pps_buf, au.pps_len);
        if (np) {
            memcpy(np, au.pps, au.pps_len);
            e->pps_buf = np;
            e->pps_len = au.pps_len;
        }
    }

    e->out_is_keyframe = au.has_idr ? 1 : 0;
    e->frame_idx++;
    return 1;
}

static void gst_enc_free_struct(tr_gst_enc *e) {
    free(e->nv12_buf);
    free(e->out_buf);
    free(e->sps_buf);
    free(e->pps_buf);
    pthread_cond_destroy(&e->req_cv);
    pthread_cond_destroy(&e->done_cv);
    pthread_mutex_destroy(&e->mu);
    free(e);
}

static void *gst_worker_main(void *arg) {
    tr_gst_enc *e = (tr_gst_enc *)arg;
    int self_free = 0;

    pthread_mutex_lock(&e->mu);
    for (;;) {
        while (e->cmd == TR_GST_CMD_NONE) {
            if (e->detach_on_exit) {
                e->cmd = TR_GST_CMD_CLOSE;
                break;
            }
            pthread_cond_wait(&e->req_cv, &e->mu);
        }
        tr_gst_cmd_t cmd = e->cmd;
        pthread_mutex_unlock(&e->mu);

        int rc = TR_GST_OK;
        if (cmd == TR_GST_CMD_OPEN) {
            rc = worker_open_pipeline(e);
        } else if (cmd == TR_GST_CMD_ENCODE) {
            rc = worker_encode_frame(e);
        } else if (cmd == TR_GST_CMD_CLOSE) {
            worker_close_pipeline(e);
            pthread_mutex_lock(&e->mu);
            e->cmd = TR_GST_CMD_NONE;
            e->cmd_rc = TR_GST_OK;
            e->cmd_done = 1;
            e->worker_exited = 1;
            self_free = e->caller_detached;
            pthread_cond_broadcast(&e->done_cv);
            pthread_mutex_unlock(&e->mu);
            break;
        }

        pthread_mutex_lock(&e->mu);
        e->cmd = TR_GST_CMD_NONE;
        e->cmd_rc = rc;
        e->cmd_done = 1;
        pthread_cond_broadcast(&e->done_cv);
        if (e->detach_on_exit) {
            pthread_mutex_unlock(&e->mu);
            worker_close_pipeline(e);
            pthread_mutex_lock(&e->mu);
            e->worker_exited = 1;
            self_free = e->caller_detached;
            pthread_cond_broadcast(&e->done_cv);
            pthread_mutex_unlock(&e->mu);
            break;
        }
    }

    if (self_free) {
        gst_enc_free_struct(e);
    }
    return NULL;
}

static int gst_run_cmd_bounded(tr_gst_enc *e, tr_gst_cmd_t cmd, int timeout_ms) {
    pthread_mutex_lock(&e->mu);
    if (__atomic_load_n(&e->poisoned, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&e->mu);
        return TR_GST_ERR_POISONED;
    }
    e->cmd = cmd;
    e->cmd_done = 0;
    e->cmd_rc = TR_GST_ERR_ENCODE;
    pthread_cond_signal(&e->req_cv);

    while (!e->cmd_done) {
        int wrc = cond_timedwait_mono_ms(&e->done_cv, &e->mu, timeout_ms);
        if (wrc == ETIMEDOUT && !e->cmd_done) {
            __atomic_store_n(&e->poisoned, 1, __ATOMIC_RELEASE);
            snprintf(e->last_err, sizeof(e->last_err),
                     "gst worker timeout (%d ms) for element %s",
                     timeout_ms, e->cand ? e->cand->name : "unknown");
            pthread_mutex_unlock(&e->mu);
            return TR_GST_ERR_TIMEOUT;
        }
    }
    int rc = e->cmd_rc;
    pthread_mutex_unlock(&e->mu);
    return rc;
}

/* ---------- Open / Encode / BRC / Close public API ---------- */

static tr_gst_enc *gst_open_with_candidate(const tr_gst_enc_config *cfg,
                                           const tr_gst_syms_t *syms,
                                           const tr_gst_candidate_t *cand,
                                           char *err, size_t err_cap) {
    tr_gst_enc *e = (tr_gst_enc *)calloc(1, sizeof(*e));
    if (!e) {
        gst_set_err(err, err_cap, "oom allocating tr_gst_enc for element %s", cand->name);
        return NULL;
    }
    e->syms = *syms;
    e->cfg = *cfg;
    e->cand = cand;
    e->timeout_ms = cfg->timeout_ms > 0 ? cfg->timeout_ms :
        gst_env_int("TR_GST_TIMEOUT_MS", TR_GST_DEFAULT_TIMEOUT_MS,
                    TR_GST_MIN_TIMEOUT_MS, TR_GST_MAX_TIMEOUT_MS);

    pthread_mutex_init(&e->mu, NULL);
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&e->req_cv, &attr);
    pthread_cond_init(&e->done_cv, &attr);
    pthread_condattr_destroy(&attr);

    if (pthread_create(&e->worker, NULL, gst_worker_main, e) != 0) {
        gst_set_err(err, err_cap, "pthread_create failed for gst element %s", cand->name);
        gst_enc_free_struct(e);
        return NULL;
    }
    e->worker_started = 1;

    int open_timeout = e->timeout_ms < TR_GST_SMOKE_TIMEOUT_MS ? TR_GST_SMOKE_TIMEOUT_MS : e->timeout_ms;
    int rc = gst_run_cmd_bounded(e, TR_GST_CMD_OPEN, open_timeout);
    if (rc != TR_GST_OK) {
        gst_set_err(err, err_cap, "%s", e->last_err[0] ? e->last_err : "gst pipeline open failed");
        tr_gst_enc_close(e);
        return NULL;
    }
    return e;
}

static int gst_run_micro_smoke(const tr_gst_syms_t *syms,
                               const tr_gst_candidate_t *cand,
                               char *err, size_t err_cap) {
    tr_gst_enc_config scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.width = 128;
    scfg.height = 128;
    scfg.fps = 30;
    scfg.bitrate_kbps = 500;
    scfg.keyint = 30;
    scfg.timeout_ms = TR_GST_SMOKE_TIMEOUT_MS;
    scfg.element = cand->name;

    tr_gst_enc *e = gst_open_with_candidate(&scfg, syms, cand, err, err_cap);
    if (!e) return TR_GST_ERR_OPEN;

    size_t bgra_sz = 128u * 128u * 4u;
    uint8_t *bgra = (uint8_t *)calloc(1, bgra_sz);
    if (!bgra) {
        tr_gst_enc_close(e);
        gst_set_err(err, err_cap, "oom in micro-smoke for element %s", cand->name);
        return TR_GST_ERR_OOM;
    }
    for (int y = 0; y < 128; y++) {
        for (int x = 0; x < 128; x++) {
            uint8_t *p = bgra + ((size_t)y * 128u + (size_t)x) * 4u;
            p[0] = (uint8_t)(x * 2);
            p[1] = (uint8_t)(y * 2);
            p[2] = 0x80;
            p[3] = 0xff;
        }
    }

    tr_gst_frame_out out;
    int rc = tr_gst_enc_encode(e, bgra, 128 * 4, 1, &out);
    if (rc <= 0) {
        const char *le = tr_gst_enc_last_error(e);
        gst_set_err(err, err_cap, "%s", (le && le[0]) ? le : "gst micro-smoke encode failed");
        free(bgra);
        tr_gst_enc_close(e);
        return rc < 0 ? rc : TR_GST_ERR_ENCODE;
    }

    free(bgra);
    tr_gst_enc_close(e);
    return TR_GST_OK;
}

int tr_media_gst_probe(tr_gst_probe_info *out, int force_refresh) {
    pid_t cur_pid = getpid();
    pthread_mutex_lock(&g_gst_mu);
    if (!force_refresh && g_probe_pid == cur_pid && g_probe_cache.probed) {
        if (out) *out = g_probe_cache;
        int avail = g_probe_cache.available;
        pthread_mutex_unlock(&g_gst_mu);
        return avail ? 0 : TR_GST_ERR_UNAVAILABLE;
    }

    uint64_t t0 = gst_now_us();
    tr_gst_probe_info info;
    memset(&info, 0, sizeof(info));
    info.probed = 1;

    char err[192] = {0};
    if (gst_syms_ensure_locked(err, sizeof(err)) != 0) {
        snprintf(info.reason, sizeof(info.reason), "%s", err[0] ? err : "libgstreamer unavailable");
        info.probe_us = gst_now_us() - t0;
        info.probe_ts_ms = gst_now_ms();
        g_probe_cache = info;
        g_probe_pid = cur_pid;
        if (out) *out = info;
        pthread_mutex_unlock(&g_gst_mu);
        return TR_GST_ERR_UNAVAILABLE;
    }

    tr_gst_syms_t syms_copy = g_syms;
    const char *forced_env = getenv("TR_GST_ENCODER");
    const tr_gst_candidate_t *list[TR_GST_NUM_CANDIDATES];
    int n_list = 0;

    if (forced_env && forced_env[0]) {
        const tr_gst_candidate_t *fc = find_candidate_by_name(forced_env);
        if (!fc) {
            snprintf(info.reason, sizeof(info.reason),
                     "invalid TR_GST_ENCODER='%s'", forced_env);
            info.probe_us = gst_now_us() - t0;
            info.probe_ts_ms = gst_now_ms();
            g_probe_cache = info;
            g_probe_pid = cur_pid;
            if (out) *out = info;
            pthread_mutex_unlock(&g_gst_mu);
            return TR_GST_ERR_INVALID;
        }
        list[n_list++] = fc;
    } else {
        for (int i = 0; i < TR_GST_NUM_CANDIDATES; i++) {
            list[n_list++] = &g_gst_candidates[i];
        }
    }

    /* Fast-path: check factories ONLY first; allocate ZERO pipelines if none present! */
    const tr_gst_candidate_t *present[TR_GST_NUM_CANDIDATES];
    int n_present = 0;
    for (int i = 0; i < n_list; i++) {
        info.factories_checked++;
        void *fac = syms_copy.gst_element_factory_find(list[i]->name);
        if (fac) {
            syms_copy.gst_object_unref(fac);
            present[n_present++] = list[i];
        }
    }

    if (n_present == 0) {
        snprintf(info.reason, sizeof(info.reason),
                 "no hw h264 gst encoder factory found");
        info.probe_us = gst_now_us() - t0;
        info.probe_ts_ms = gst_now_ms();
        g_probe_cache = info;
        g_probe_pid = cur_pid;
        if (out) *out = info;
        pthread_mutex_unlock(&g_gst_mu);
        return TR_GST_ERR_UNAVAILABLE;
    }

    /* Release global lock while running bounded micro-smoke on present factories */
    pthread_mutex_unlock(&g_gst_mu);

    char last_smoke_err[192] = {0};
    for (int i = 0; i < n_present; i++) {
        info.smoke_ran = 1;
        char serr[192] = {0};
        if (gst_run_micro_smoke(&syms_copy, present[i], serr, sizeof(serr)) == TR_GST_OK) {
            info.available = 1;
            snprintf(info.element, sizeof(info.element), "%s", present[i]->name);
            snprintf(info.reason, sizeof(info.reason), "ok");
            break;
        }
        snprintf(last_smoke_err, sizeof(last_smoke_err), "%s",
                 serr[0] ? serr : "micro-smoke failed");
    }

    if (!info.available) {
        snprintf(info.reason, sizeof(info.reason), "%s",
                 last_smoke_err[0] ? last_smoke_err : "all gst hw encoder factories failed smoke");
    }
    info.probe_us = gst_now_us() - t0;
    info.probe_ts_ms = gst_now_ms();

    pthread_mutex_lock(&g_gst_mu);
    g_probe_cache = info;
    g_probe_pid = cur_pid;
    if (out) *out = info;
    pthread_mutex_unlock(&g_gst_mu);
    return info.available ? 0 : TR_GST_ERR_UNAVAILABLE;
}

int tr_media_gst_available(void) {
    tr_gst_probe_info info;
    if (tr_media_gst_probe(&info, 0) != 0) return 0;
    return info.available ? 1 : 0;
}

const char *tr_media_gst_cached_element(void) {
    pid_t cur_pid = getpid();
    pthread_mutex_lock(&g_gst_mu);
    const char *el = (g_probe_pid == cur_pid && g_probe_cache.probed && g_probe_cache.available)
        ? g_probe_cache.element : "";
    pthread_mutex_unlock(&g_gst_mu);
    return el;
}

void tr_media_gst_reset_probe_cache(void) {
    pthread_mutex_lock(&g_gst_mu);
    memset(&g_probe_cache, 0, sizeof(g_probe_cache));
    g_probe_pid = 0;
    if (g_syms.loaded && g_syms.loaded_from_override) {
        if (g_syms.h_app) dlclose(g_syms.h_app);
        if (g_syms.h_gst) dlclose(g_syms.h_gst);
        if (g_syms.h_gobj) dlclose(g_syms.h_gobj);
        if (g_syms.h_glib) dlclose(g_syms.h_glib);
        memset(&g_syms, 0, sizeof(g_syms));
    }
    pthread_mutex_unlock(&g_gst_mu);
}

tr_gst_enc *tr_gst_enc_open(const tr_gst_enc_config *cfg,
                            char *err, size_t err_cap) {
    if (tr_gst_validate_config(cfg, err, err_cap) != 0) {
        return NULL;
    }

    const tr_gst_candidate_t *cand = NULL;
    if (cfg->element && cfg->element[0]) {
        cand = find_candidate_by_name(cfg->element);
    } else {
        tr_gst_probe_info pinfo;
        if (tr_media_gst_probe(&pinfo, 0) != 0 || !pinfo.available || !pinfo.element[0]) {
            gst_set_err(err, err_cap, "%s",
                        pinfo.reason[0] ? pinfo.reason : "no hw h264 gst encoder available");
            return NULL;
        }
        cand = find_candidate_by_name(pinfo.element);
    }
    if (!cand) {
        gst_set_err(err, err_cap, "no valid gst encoder element selected");
        return NULL;
    }

    pthread_mutex_lock(&g_gst_mu);
    if (gst_syms_ensure_locked(err, err_cap) != 0) {
        pthread_mutex_unlock(&g_gst_mu);
        return NULL;
    }
    tr_gst_syms_t syms_copy = g_syms;
    pthread_mutex_unlock(&g_gst_mu);

    return gst_open_with_candidate(cfg, &syms_copy, cand, err, err_cap);
}

void tr_gst_enc_close(tr_gst_enc *enc) {
    if (!enc) return;
    if (!enc->worker_started) {
        gst_enc_free_struct(enc);
        return;
    }

    if (__atomic_load_n(&enc->poisoned, __ATOMIC_ACQUIRE)) {
        /* F-01: never invoke GStreamer state teardown concurrently from caller thread;
         * give the worker a short bounded window to exit, else hand off ownership & detach. */
        pthread_mutex_lock(&enc->mu);
        pthread_t wtid = enc->worker;
        enc->detach_on_exit = 1;
        pthread_cond_signal(&enc->req_cv);
        if (!enc->worker_exited) {
            (void)cond_timedwait_mono_ms(&enc->done_cv, &enc->mu, 50);
        }
        int exited = enc->worker_exited;
        if (!exited) {
            enc->caller_detached = 1;
        }
        pthread_mutex_unlock(&enc->mu);
        if (exited) {
            pthread_join(wtid, NULL);
            gst_enc_free_struct(enc);
        } else {
            pthread_detach(wtid);
        }
        return;
    }

    int rc = gst_run_cmd_bounded(enc, TR_GST_CMD_CLOSE, 200);
    if (rc == TR_GST_ERR_TIMEOUT) {
        pthread_mutex_lock(&enc->mu);
        pthread_t wtid = enc->worker;
        enc->detach_on_exit = 1;
        int exited = enc->worker_exited;
        if (!exited) {
            enc->caller_detached = 1;
        }
        pthread_mutex_unlock(&enc->mu);
        if (exited) {
            pthread_join(wtid, NULL);
            gst_enc_free_struct(enc);
        } else {
            pthread_detach(wtid);
        }
        return;
    }

    pthread_join(enc->worker, NULL);
    gst_enc_free_struct(enc);
}

int tr_gst_enc_set_bitrate(tr_gst_enc *enc, uint32_t bitrate_bps) {
    if (!enc) return TR_GST_ERR_INVALID;
    if (__atomic_load_n(&enc->poisoned, __ATOMIC_ACQUIRE)) return TR_GST_ERR_POISONED;

    uint32_t min_bps = (uint32_t)TR_GST_MIN_BITRATE_KBPS * 1000u;
    uint32_t max_bps = (uint32_t)TR_GST_MAX_BITRATE_KBPS * 1000u;
    if (bitrate_bps < min_bps) bitrate_bps = min_bps;
    if (bitrate_bps > max_bps) bitrate_bps = max_bps;

    pthread_mutex_lock(&enc->mu);
    if (bitrate_bps != enc->applied_bps) {
        enc->pending_bps = bitrate_bps;
    } else {
        enc->pending_bps = 0;
    }
    pthread_mutex_unlock(&enc->mu);
    return TR_GST_OK;
}

int tr_gst_enc_encode(tr_gst_enc *enc,
                      const uint8_t *bgra, int bgra_stride,
                      int force_idr,
                      tr_gst_frame_out *out) {
    if (!enc || !bgra || !out || bgra_stride < enc->cfg.width * 4) {
        return TR_GST_ERR_INVALID;
    }
    if (__atomic_load_n(&enc->poisoned, __ATOMIC_ACQUIRE)) {
        return TR_GST_ERR_POISONED;
    }

    enc->req_bgra = bgra;
    enc->req_stride = bgra_stride;
    enc->req_force_idr = force_idr ? 1 : 0;

    /* Give worker slight headroom beyond appsink pull timeout so clean pull timeout
     * reports cleanly before worker poison triggers. */
    int rc = gst_run_cmd_bounded(enc, TR_GST_CMD_ENCODE, enc->timeout_ms);
    if (rc <= 0) {
        return rc;
    }

    memset(out, 0, sizeof(*out));
    out->data = enc->out_buf;
    out->len = enc->out_len;
    out->is_keyframe = enc->out_is_keyframe;
    out->sps = enc->sps_buf;
    out->sps_len = enc->sps_len;
    out->pps = enc->pps_buf;
    out->pps_len = enc->pps_len;
    return 1;
}

int tr_gst_enc_is_poisoned(const tr_gst_enc *enc) {
    if (!enc) return 0;
    return __atomic_load_n(&((tr_gst_enc *)enc)->poisoned, __ATOMIC_ACQUIRE) ? 1 : 0;
}

const char *tr_gst_enc_last_error(const tr_gst_enc *enc) {
    if (!enc) return "";
    return enc->last_err;
}

const char *tr_gst_enc_element_name(const tr_gst_enc *enc) {
    if (!enc || !enc->cand) return "";
    return enc->cand->name;
}

uint64_t tr_gst_enc_brc_submit_count(const tr_gst_enc *enc) {
    if (!enc) return 0;
    tr_gst_enc *me = (tr_gst_enc *)enc;
    pthread_mutex_lock(&me->mu);
    uint64_t c = me->brc_submit_count;
    pthread_mutex_unlock(&me->mu);
    return c;
}
