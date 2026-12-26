/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * mock_libgst.c - Controllable mock GStreamer/GLib shared library for
 * dual-arm unit & fault-injection testing of tr_media_gst.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    uint32_t domain;
    int code;
    char *message;
} mock_gerror;

typedef struct {
    void *memory;
    int flags;
    uint8_t *data;
    size_t size;
    size_t maxsize;
    void *user_data[4];
    void *_gst_reserved[4];
} mock_map_info;

typedef struct {
    int magic;
    char kind[32];
    char factory[64];
    int in_state;
    int frame_count;
    int force_idr_next;
    int bus_err_pending;
    char bus_err_msg[128];
    int active_pull;
} mock_obj;

typedef struct {
    uint8_t *data;
    size_t size;
    int is_sample;
} mock_buf;

typedef struct {
    char name[64];
} mock_struct;

typedef struct {
    char name[64];
} mock_event;

static pthread_mutex_t g_mock_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_pipelines_created = 0;
static uint64_t g_concurrent_teardowns = 0;
static uint64_t g_force_key_units = 0;
static uint64_t g_brc_updates = 0;
static mock_obj *g_active_pipeline = NULL;
static char g_last_enc_name[64] = {0};

static int env_int_or(const char *k, int defv) {
    const char *v = getenv(k);
    if (!v || !v[0]) return defv;
    return atoi(v);
}

static int factory_allowed(const char *name) {
    if (!name || !name[0]) return 0;
    if (strcmp(name, "appsrc") == 0 ||
        strcmp(name, "appsink") == 0 ||
        strcmp(name, "h264parse") == 0) {
        return 1;
    }
    const char *list = getenv("TR_MOCK_GST_FACTORIES");
    if (!list) list = "mpph264enc,vah264enc,vaapih264enc,v4l2h264enc,nvh264enc";
    if (!list[0]) return 0;

    char buf[512];
    snprintf(buf, sizeof(buf), "%s", list);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (strcmp(tok, name) == 0) return 1;
    }
    return 0;
}

void tr_mock_gst_reset_stats(void) {
    pthread_mutex_lock(&g_mock_mu);
    g_pipelines_created = 0;
    g_concurrent_teardowns = 0;
    g_force_key_units = 0;
    g_brc_updates = 0;
    g_active_pipeline = NULL;
    g_last_enc_name[0] = '\0';
    pthread_mutex_unlock(&g_mock_mu);
}

void tr_mock_gst_get_stats(uint64_t *pipelines, uint64_t *conc_td,
                           uint64_t *fku, uint64_t *brc) {
    pthread_mutex_lock(&g_mock_mu);
    if (pipelines) *pipelines = g_pipelines_created;
    if (conc_td) *conc_td = g_concurrent_teardowns;
    if (fku) *fku = g_force_key_units;
    if (brc) *brc = g_brc_updates;
    pthread_mutex_unlock(&g_mock_mu);
}

void g_free(void *mem) {
    free(mem);
}

void g_error_free(mock_gerror *err) {
    if (!err) return;
    free(err->message);
    free(err);
}

void g_object_unref(void *obj) {
    free(obj);
}

void g_object_set(void *obj, const char *first_prop, ...) {
    mock_obj *o = (mock_obj *)obj;
    va_list ap;
    va_start(ap, first_prop);
    const char *prop = first_prop;
    while (prop) {
        if (strcmp(prop, "bps") == 0 || strcmp(prop, "bitrate") == 0) {
            unsigned int val = va_arg(ap, unsigned int);
            (void)val;
            pthread_mutex_lock(&g_mock_mu);
            g_brc_updates++;
            if (o && g_active_pipeline && env_int_or("TR_MOCK_GST_FAIL_BRC", 0)) {
                g_active_pipeline->bus_err_pending = 1;
                snprintf(g_active_pipeline->bus_err_msg,
                         sizeof(g_active_pipeline->bus_err_msg),
                         "mock BRC error");
            }
            pthread_mutex_unlock(&g_mock_mu);
        } else if (strcmp(prop, "extra-controls") == 0) {
            void *p = va_arg(ap, void *);
            free(p);
            pthread_mutex_lock(&g_mock_mu);
            g_brc_updates++;
            pthread_mutex_unlock(&g_mock_mu);
        } else {
            int iv = va_arg(ap, int);
            (void)iv;
        }
        prop = va_arg(ap, const char *);
    }
    va_end(ap);
}

int gst_init_check(int *argc, char ***argv, mock_gerror **err) {
    (void)argc; (void)argv; (void)err;
    return 1;
}

void *gst_element_factory_find(const char *name) {
    if (!factory_allowed(name)) return NULL;
    mock_obj *o = (mock_obj *)calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->magic = 0x46414354;
    snprintf(o->kind, sizeof(o->kind), "factory");
    snprintf(o->factory, sizeof(o->factory), "%s", name);
    return o;
}

void *gst_element_factory_make(const char *factoryname, const char *name) {
    (void)name;
    if (!factory_allowed(factoryname)) return NULL;
    mock_obj *o = (mock_obj *)calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->magic = 0x454c454d;
    snprintf(o->kind, sizeof(o->kind), "element");
    snprintf(o->factory, sizeof(o->factory), "%s", factoryname);
    if (strcmp(factoryname, "appsrc") != 0 &&
        strcmp(factoryname, "appsink") != 0 &&
        strcmp(factoryname, "h264parse") != 0) {
        pthread_mutex_lock(&g_mock_mu);
        snprintf(g_last_enc_name, sizeof(g_last_enc_name), "%s", factoryname);
        pthread_mutex_unlock(&g_mock_mu);
    }
    return o;
}

void *gst_pipeline_new(const char *name) {
    (void)name;
    mock_obj *o = (mock_obj *)calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->magic = 0x50495045;
    snprintf(o->kind, sizeof(o->kind), "pipeline");
    pthread_mutex_lock(&g_mock_mu);
    g_pipelines_created++;
    g_active_pipeline = o;
    pthread_mutex_unlock(&g_mock_mu);
    return o;
}

int gst_bin_add(void *bin, void *element) {
    mock_obj *p = (mock_obj *)bin;
    mock_obj *e = (mock_obj *)element;
    if (!p || !e) return 0;
    if (strcmp(e->factory, "appsrc") != 0 &&
        strcmp(e->factory, "appsink") != 0 &&
        strcmp(e->factory, "h264parse") != 0) {
        snprintf(p->factory, sizeof(p->factory), "%s", e->factory);
    }
    free(e);
    return 1;
}

int gst_element_link(void *src, void *dest) {
    (void)src; (void)dest;
    return 1;
}

int gst_element_link_filtered(void *src, void *dest, void *caps) {
    (void)src; (void)dest; (void)caps;
    return 1;
}

int gst_element_set_state(void *element, int state) {
    mock_obj *p = (mock_obj *)element;
    if (!p) return 0;
    if (state == 1) { /* NULL teardown */
        pthread_mutex_lock(&g_mock_mu);
        if (p->active_pull) g_concurrent_teardowns++;
        p->in_state = 1;
        pthread_mutex_unlock(&g_mock_mu);
        return 1;
    }
    const char *fail_el = getenv("TR_MOCK_GST_FAIL_OPEN_ELEM");
    if (fail_el && fail_el[0] && strcmp(fail_el, p->factory) == 0) {
        return 0; /* GST_STATE_CHANGE_FAILURE */
    }
    p->in_state = state;
    return 1;
}

int gst_element_get_state(void *element, int *state, int *pending, uint64_t timeout) {
    (void)timeout;
    mock_obj *p = (mock_obj *)element;
    if (state) *state = p ? p->in_state : 1;
    if (pending) *pending = 0;
    return 1;
}

int gst_element_send_event(void *element, void *event) {
    (void)element;
    mock_event *ev = (mock_event *)event;
    if (ev && strcmp(ev->name, "GstForceKeyUnit") == 0) {
        pthread_mutex_lock(&g_mock_mu);
        g_force_key_units++;
        if (g_active_pipeline) g_active_pipeline->force_idr_next = 1;
        pthread_mutex_unlock(&g_mock_mu);
    }
    free(ev);
    return 1;
}

void *gst_element_get_bus(void *element) {
    mock_obj *b = (mock_obj *)calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->magic = 0x42555300;
    snprintf(b->kind, sizeof(b->kind), "bus");
    (void)element;
    return b;
}

void *gst_bus_timed_pop_filtered(void *bus, uint64_t timeout, unsigned int types) {
    (void)bus; (void)timeout; (void)types;
    pthread_mutex_lock(&g_mock_mu);
    mock_obj *p = g_active_pipeline;
    if (p && p->bus_err_pending) {
        p->bus_err_pending = 0;
        mock_obj *msg = (mock_obj *)calloc(1, sizeof(*msg));
        if (msg) {
            snprintf(msg->bus_err_msg, sizeof(msg->bus_err_msg), "%s", p->bus_err_msg);
        }
        pthread_mutex_unlock(&g_mock_mu);
        return msg;
    }
    pthread_mutex_unlock(&g_mock_mu);
    return NULL;
}

void gst_message_parse_error(void *msg, mock_gerror **gerror, char **debug) {
    mock_obj *m = (mock_obj *)msg;
    if (gerror) {
        mock_gerror *ge = (mock_gerror *)calloc(1, sizeof(*ge));
        if (ge) {
            ge->code = 1;
            ge->message = strdup((m && m->bus_err_msg[0]) ? m->bus_err_msg : "mock bus error");
        }
        *gerror = ge;
    }
    if (debug) *debug = strdup("mock debug");
}

void *gst_caps_from_string(const char *str) {
    return strdup(str ? str : "");
}

void *gst_buffer_new_allocate(void *alloc, size_t size, void *params) {
    (void)alloc; (void)params;
    mock_buf *b = (mock_buf *)calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->data = (uint8_t *)calloc(1, size > 0 ? size : 1);
    if (!b->data) { free(b); return NULL; }
    b->size = size;
    return b;
}

int gst_buffer_map(void *buf, mock_map_info *info, int flags) {
    mock_buf *b = (mock_buf *)buf;
    if (!b || !info) return 0;
    memset(info, 0, sizeof(*info));
    info->flags = flags;
    info->data = b->data;
    info->size = b->size;
    info->maxsize = b->size;
    return 1;
}

void gst_buffer_unmap(void *buf, mock_map_info *info) {
    (void)buf; (void)info;
}

void *gst_sample_get_buffer(void *sample) {
    return sample;
}

void *gst_structure_new(const char *name, const char *firstfield, ...) {
    (void)firstfield;
    mock_struct *s = (mock_struct *)calloc(1, sizeof(*s));
    if (s && name) snprintf(s->name, sizeof(s->name), "%s", name);
    return s;
}

void *gst_event_new_custom(unsigned int type, void *structure) {
    (void)type;
    mock_struct *s = (mock_struct *)structure;
    mock_event *ev = (mock_event *)calloc(1, sizeof(*ev));
    if (ev && s) snprintf(ev->name, sizeof(ev->name), "%s", s->name);
    free(s);
    return ev;
}

void gst_mini_object_unref(void *mini_obj) {
    if (!mini_obj) return;
    /* Distinguish mock_buf vs strdup/mock_obj safely: we allocate mock_buf for samples/buffers
     * only in gst_buffer_new_allocate and try_pull_sample; keep simple tag or unified free. */
    free(mini_obj);
}

void gst_object_unref(void *obj) {
    if (!obj) return;
    mock_obj *o = (mock_obj *)obj;
    pthread_mutex_lock(&g_mock_mu);
    if (o == g_active_pipeline) g_active_pipeline = NULL;
    pthread_mutex_unlock(&g_mock_mu);
    free(o);
}

void gst_app_src_set_caps(void *appsrc, void *caps) {
    (void)appsrc; (void)caps;
}

int gst_app_src_push_buffer(void *appsrc, void *buf) {
    (void)appsrc;
    mock_buf *b = (mock_buf *)buf;
    if (b) {
        free(b->data);
        free(b);
    }
    return 0; /* GST_FLOW_OK */
}

int gst_app_src_end_of_stream(void *appsrc) {
    (void)appsrc;
    return 0;
}

/* Synthetic valid AnnexB SPS + PPS + IDR and P-slice fixtures */
static const uint8_t k_mock_idr[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1f, 0xda, 0x01, 0x40, 0x16, 0xec, 0x04, 0x40,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x3c, 0x80,
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xa0, 0x11, 0x22, 0x33
};

static const uint8_t k_mock_pslice[] = {
    0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x24, 0x6c, 0x10, 0x20, 0x30
};

static const uint8_t k_mock_bad_au[] = {
    0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84 /* IDR missing SPS and PPS */
};

void *gst_app_sink_try_pull_sample(void *appsink, uint64_t timeout) {
    (void)appsink; (void)timeout;
    pthread_mutex_lock(&g_mock_mu);
    mock_obj *p = g_active_pipeline;
    int fidx = p ? p->frame_count : 0;
    int is_idr = (fidx == 0) || (p && p->force_idr_next);
    if (p) {
        p->frame_count++;
        p->force_idr_next = 0;
        p->active_pull = 1;
    }
    pthread_mutex_unlock(&g_mock_mu);

    int hang_after = env_int_or("TR_MOCK_GST_HANG_AFTER", -1);
    if (hang_after >= 0 && fidx >= hang_after) {
        usleep(450000); /* 450 ms simulated GPU/pipeline hang > 80 ms test timeout */
        pthread_mutex_lock(&g_mock_mu);
        if (p) p->active_pull = 0;
        pthread_mutex_unlock(&g_mock_mu);
        return NULL;
    }

    int bus_after = env_int_or("TR_MOCK_GST_BUS_ERR_AFTER", -1);
    if (bus_after >= 0 && fidx >= bus_after) {
        pthread_mutex_lock(&g_mock_mu);
        if (p) {
            p->bus_err_pending = 1;
            snprintf(p->bus_err_msg, sizeof(p->bus_err_msg), "simulated hw bus fault");
            p->active_pull = 0;
        }
        pthread_mutex_unlock(&g_mock_mu);
        return NULL;
    }

    int bad_after = env_int_or("TR_MOCK_GST_BAD_AU_AFTER", -1);
    const uint8_t *src = is_idr ? k_mock_idr : k_mock_pslice;
    size_t slen = is_idr ? sizeof(k_mock_idr) : sizeof(k_mock_pslice);
    if (bad_after >= 0 && fidx >= bad_after) {
        src = k_mock_bad_au;
        slen = sizeof(k_mock_bad_au);
    }

    /* Pack header + payload in one allocation so gst_mini_object_unref(sample) frees cleanly */
    mock_buf *b = (mock_buf *)calloc(1, sizeof(*b) + slen);
    if (b) {
        b->data = (uint8_t *)(b + 1);
        memcpy(b->data, src, slen);
        b->size = slen;
        b->is_sample = 1;
    }

    pthread_mutex_lock(&g_mock_mu);
    if (p) p->active_pull = 0;
    pthread_mutex_unlock(&g_mock_mu);
    return b;
}
