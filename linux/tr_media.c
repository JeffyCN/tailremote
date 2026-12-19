/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media.c - Linux capture/encode/input vertical slice.
 * Build: see CMakeLists.txt (links X11, Xext, Xfixes, Xdamage, Xrandr, x264, asound, pthread)
 */
#define _GNU_SOURCE
#include "tr_media.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrandr.h>
#include <X11/keysym.h>
/* XTest prototypes (libXtst.so present; xtst-dev headers may be absent) */
extern int XTestQueryExtension(Display *dpy, int *ev, int *err, int *major, int *minor);
extern int XTestFakeMotionEvent(Display *dpy, int screen, int x, int y, unsigned long delay);
extern int XTestFakeButtonEvent(Display *dpy, unsigned int button, Bool is_press, unsigned long delay);
extern int XTestFakeKeyEvent(Display *dpy, unsigned int keycode, Bool is_press, unsigned long delay);

#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <x264.h>
#include <alsa/asoundlib.h>

/* ---------- utils ---------- */

static uint64_t tr_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint32_t tr_90khz(uint64_t us) {
    return (uint32_t)((us * 90ull) / 1000ull);
}

static void tr_log(const tr_media_config *cfg, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (cfg->on_log) cfg->on_log(cfg->user, buf);
    else fprintf(stderr, "[tr_media] %s\n", buf);
}

/* AnnexB NAL iterator: returns pointer to NAL payload (after start code) and length. */
typedef struct { const uint8_t *p; size_t len; } tr_nal;

static size_t tr_start_code_len(const uint8_t *p, size_t n) {
    if (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) return 4;
    if (n >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) return 3;
    return 0;
}

static int tr_find_nals(const uint8_t *buf, size_t len, tr_nal *out, int max_out) {
    int count = 0;
    size_t i = 0;
    while (i < len) {
        size_t sc = tr_start_code_len(buf + i, len - i);
        if (!sc) { i++; continue; }
        size_t start = i + sc;
        size_t end = len;
        for (size_t j = start; j + 2 < len; j++) {
            if (buf[j] == 0 && buf[j+1] == 0 && (buf[j+2] == 1 || (j + 3 < len && buf[j+2] == 0 && buf[j+3] == 1))) {
                end = j;
                break;
            }
        }
        if (count < max_out) { out[count].p = buf + start; out[count].len = end - start; }
        count++;
        i = end;
        if (i == start) i++; /* safety */
    }
    return count;
}

static int tr_nal_type_h264(const uint8_t *nal, size_t len) {
    if (len < 1) return -1;
    return nal[0] & 0x1f;
}

/* ---------- media context ---------- */

struct tr_media {
    tr_media_config cfg;
    Display *dpy;
    Window root;
    int screen;
    int scr_w;
    int scr_h;
    int dpi;
    int cap_w;
    int cap_h;

    /* XShm */
    XShmSegmentInfo shm;
    XImage *img;
    int use_shm;

    /* XDamage */
    Damage damage;
    int damage_event_base;
    int have_damage;
    volatile int dirty;

    /* XFixes cursor */
    int have_xfixes;

    /* encoder */
    x264_t *enc;
    x264_picture_t pic;
    int pic_inited;
    uint8_t *sps;
    size_t sps_len;
    uint8_t *pps;
    size_t pps_len;

    /* control */
    volatile int want_keyframe;
    volatile uint32_t want_bitrate_bps;
    pthread_mutex_t ctrl_mu;

    /* threads */
    pthread_t cap_thread;
    pthread_t enc_thread;
    int threads_running;
    volatile int stop;

    /* frame handoff (single-slot latest) */
    pthread_mutex_t frame_mu;
    pthread_cond_t frame_cv;
    uint8_t *frame_buf; /* BGRA */
    size_t frame_buf_sz;
    uint64_t frame_pts_us;
    int frame_ready;
    uint64_t cap_count;
    uint64_t enc_count;

    /* timing */
    uint64_t t0_us;
};

/* ---------- X / capture ---------- */

static int tr_open_display(tr_media *m) {
    const char *name = m->cfg.display_name;
    m->dpy = XOpenDisplay(name);
    if (!m->dpy) return -1;
    m->screen = DefaultScreen(m->dpy);
    m->root = RootWindow(m->dpy, m->screen);
    m->scr_w = DisplayWidth(m->dpy, m->screen);
    m->scr_h = DisplayHeight(m->dpy, m->screen);
    m->cap_w = m->cfg.width > 0 ? m->cfg.width : m->scr_w;
    m->cap_h = m->cfg.height > 0 ? m->cfg.height : m->scr_h;
    if (m->cap_w > m->scr_w) m->cap_w = m->scr_w;
    if (m->cap_h > m->scr_h) m->cap_h = m->scr_h;

    /* XRandR geometry/DPI */
    m->dpi = 96;
    int rr_event = 0, rr_err = 0;
    if (XRRQueryExtension(m->dpy, &rr_event, &rr_err)) {
        XRRScreenResources *res = XRRGetScreenResourcesCurrent(m->dpy, m->root);
        if (res) {
            for (int i = 0; i < res->noutput; i++) {
                XRROutputInfo *oi = XRRGetOutputInfo(m->dpy, res, res->outputs[i]);
                if (!oi) continue;
                if (oi->connection == RR_Connected && oi->mm_width > 0 && oi->crtc) {
                    /* dpi = pixels * 25.4 / mm */
                    XRRCrtcInfo *ci = XRRGetCrtcInfo(m->dpy, res, oi->crtc);
                    if (ci) {
                        int dpi = (int)((double)ci->width * 25.4 / (double)oi->mm_width + 0.5);
                        if (dpi > 10 && dpi < 1000) m->dpi = dpi;
                        XRRFreeCrtcInfo(ci);
                        XRRFreeOutputInfo(oi);
                        break;
                    }
                }
                XRRFreeOutputInfo(oi);
            }
            XRRFreeScreenResources(res);
        }
    }
    /* fallback DPI */
    if (m->dpi == 96) {
        int wmm = DisplayWidthMM(m->dpy, m->screen);
        if (wmm > 0) {
            int dpi = (int)((double)m->scr_w * 25.4 / (double)wmm + 0.5);
            if (dpi > 10 && dpi < 1000) m->dpi = dpi;
        }
    }

    /* XFixes */
    int xf_event = 0, xf_err = 0;
    m->have_xfixes = XFixesQueryExtension(m->dpy, &xf_event, &xf_err) ? 1 : 0;

    /* XDamage */
    int dmg_err = 0;
    m->have_damage = XDamageQueryExtension(m->dpy, &m->damage_event_base, &dmg_err) ? 1 : 0;
    if (m->have_damage) {
        m->damage = XDamageCreate(m->dpy, m->root, XDamageReportRawRectangles);
        m->dirty = 1; /* first frame */
    } else {
        m->damage = 0;
        m->dirty = 1;
    }

    /* XShm */
    m->use_shm = XShmQueryExtension(m->dpy) ? 1 : 0;
    m->img = NULL;
    memset(&m->shm, 0, sizeof(m->shm));
    if (m->use_shm) {
        m->img = XShmCreateImage(m->dpy, DefaultVisual(m->dpy, m->screen),
                                 (unsigned int)DefaultDepth(m->dpy, m->screen),
                                 ZPixmap, NULL, &m->shm, (unsigned int)m->cap_w, (unsigned int)m->cap_h);
        if (!m->img) {
            m->use_shm = 0;
        } else {
            m->shm.shmid = shmget(IPC_PRIVATE, (size_t)m->img->bytes_per_line * (size_t)m->img->height, IPC_CREAT | 0600);
            if (m->shm.shmid < 0) { XDestroyImage(m->img); m->img = NULL; m->use_shm = 0; }
            else {
                m->shm.shmaddr = (char *)shmat(m->shm.shmid, NULL, 0);
                m->img->data = m->shm.shmaddr;
                m->shm.readOnly = False;
                if (m->shm.shmaddr == (char *)-1) {
                    shmctl(m->shm.shmid, IPC_RMID, NULL);
                    XDestroyImage(m->img); m->img = NULL; m->use_shm = 0;
                } else if (!XShmAttach(m->dpy, &m->shm)) {
                    shmdt(m->shm.shmaddr); shmctl(m->shm.shmid, IPC_RMID, NULL);
                    XDestroyImage(m->img); m->img = NULL; m->use_shm = 0;
                } else {
                    /* mark for removal after detach */
                    shmctl(m->shm.shmid, IPC_RMID, NULL);
                }
            }
        }
    }
    if (!m->use_shm) {
        m->img = XGetImage(m->dpy, m->root, 0, 0, (unsigned int)m->cap_w, (unsigned int)m->cap_h, AllPlanes, ZPixmap);
        if (!m->img) return -2;
    }
    return 0;
}

static void tr_close_display(tr_media *m) {
    if (!m->dpy) return;
    if (m->use_shm && m->img) {
        XShmDetach(m->dpy, &m->shm);
        XDestroyImage(m->img);
        shmdt(m->shm.shmaddr);
        m->img = NULL;
    } else if (m->img) {
        XDestroyImage(m->img);
        m->img = NULL;
    }
    if (m->have_damage && m->damage) {
        XDamageDestroy(m->dpy, m->damage);
        m->damage = 0;
    }
    XCloseDisplay(m->dpy);
    m->dpy = NULL;
}

static void tr_drain_damage(tr_media *m) {
    if (!m->have_damage) { m->dirty = 1; return; }
    while (XPending(m->dpy) > 0) {
        XEvent ev;
        XNextEvent(m->dpy, &ev);
        if (ev.type == m->damage_event_base + XDamageNotify) {
            m->dirty = 1;
        }
    }
}

/* Draw cursor into BGRA buffer (simple overlay using XFixes cursor image). */
static void tr_overlay_cursor(tr_media *m, uint8_t *bgra, int w, int h, int stride) {
    if (!m->have_xfixes) return;
    XFixesCursorImage *cur = XFixesGetCursorImage(m->dpy);
    if (!cur) return;
    int cx = cur->x - cur->xhot;
    int cy = cur->y - cur->yhot;
    for (int y = 0; y < (int)cur->height; y++) {
        int dy = cy + y;
        if (dy < 0 || dy >= h) continue;
        for (int x = 0; x < (int)cur->width; x++) {
            int dx = cx + x;
            if (dx < 0 || dx >= w) continue;
            unsigned long px = cur->pixels[y * cur->width + x];
            uint8_t a = (uint8_t)((px >> 24) & 0xff);
            if (a == 0) continue;
            uint8_t r = (uint8_t)((px >> 16) & 0xff);
            uint8_t g = (uint8_t)((px >> 8) & 0xff);
            uint8_t b = (uint8_t)(px & 0xff);
            uint8_t *dst = bgra + dy * stride + dx * 4;
            /* BGRA */
            if (a == 255) {
                dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = 255;
            } else {
                dst[0] = (uint8_t)((b * a + dst[0] * (255 - a)) / 255);
                dst[1] = (uint8_t)((g * a + dst[1] * (255 - a)) / 255);
                dst[2] = (uint8_t)((r * a + dst[2] * (255 - a)) / 255);
                dst[3] = 255;
            }
        }
    }
    XFree(cur);
}

static int tr_capture_one(tr_media *m, uint8_t *dst_bgra, size_t dst_sz) {
    if (!m->dpy || !m->img) return -1;
    if (m->use_shm) {
        Status s = XShmGetImage(m->dpy, m->root, m->img, 0, 0, AllPlanes);
        if (!s) return -2;
    } else {
        XImage *ni = XGetImage(m->dpy, m->root, 0, 0, (unsigned int)m->cap_w, (unsigned int)m->cap_h, AllPlanes, ZPixmap);
        if (!ni) return -2;
        /* copy */
        size_t n = (size_t)ni->bytes_per_line * (size_t)ni->height;
        if (n > dst_sz) n = dst_sz;
        memcpy(dst_bgra, ni->data, n);
        XDestroyImage(ni);
        tr_overlay_cursor(m, dst_bgra, m->cap_w, m->cap_h, m->cap_w * 4);
        return 0;
    }

    /* XShm path: copy image data to dst (we need a stable buffer for encode thread) */
    int stride = m->img->bytes_per_line;
    size_t need = (size_t)stride * (size_t)m->cap_h;
    if (need > dst_sz) need = dst_sz;
    /* handle 32bpp/BGRA; also 24bpp */
    if (m->img->bits_per_pixel == 32) {
        memcpy(dst_bgra, m->img->data, need);
    } else if (m->img->bits_per_pixel == 24) {
        /* convert 24bpp BGR to 32bpp BGRA */
        for (int y = 0; y < m->cap_h; y++) {
            const uint8_t *src = (const uint8_t *)m->img->data + y * stride;
            uint8_t *d = dst_bgra + y * m->cap_w * 4;
            for (int x = 0; x < m->cap_w; x++) {
                d[x*4+0] = src[x*3+0];
                d[x*4+1] = src[x*3+1];
                d[x*4+2] = src[x*3+2];
                d[x*4+3] = 255;
            }
        }
    } else {
        /* generic fallback via XGetPixel (slow, but rare) */
        for (int y = 0; y < m->cap_h; y++) {
            uint8_t *d = dst_bgra + y * m->cap_w * 4;
            for (int x = 0; x < m->cap_w; x++) {
                unsigned long px = XGetPixel(m->img, x, y);
                d[x*4+0] = (uint8_t)(px & 0xff);
                d[x*4+1] = (uint8_t)((px >> 8) & 0xff);
                d[x*4+2] = (uint8_t)((px >> 16) & 0xff);
                d[x*4+3] = 255;
            }
        }
    }
    tr_overlay_cursor(m, dst_bgra, m->cap_w, m->cap_h, m->cap_w * 4);
    return 0;
}

/* ---------- BGRA -> I420 ---------- */

static inline uint8_t tr_clamp_u8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

static void tr_bgra_to_i420(const uint8_t *bgra, int w, int h, int stride,
                            uint8_t *y, uint8_t *u, uint8_t *v) {
    /* BT.601 limited range-ish full range; good enough for test/slice */
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            const uint8_t *p = bgra + j * stride + i * 4;
            int b = p[0], g = p[1], r = p[2];
            int yy = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            y[j * w + i] = tr_clamp_u8(yy);
            if ((j % 2) == 0 && (i % 2) == 0) {
                /* sample top-left of 2x2 */
                int uu = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int vv = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                int idx = (j / 2) * (w / 2) + (i / 2);
                u[idx] = tr_clamp_u8(uu);
                v[idx] = tr_clamp_u8(vv);
            }
        }
    }
}

/* ---------- encoder ---------- */

static int tr_encoder_open(tr_media *m) {
    x264_param_t param;
    int fps = m->cfg.fps > 0 ? m->cfg.fps : 30;
    int kbps = m->cfg.bitrate_kbps > 0 ? m->cfg.bitrate_kbps : 2000;
    int keyint = (m->cfg.keyint_sec > 0 ? m->cfg.keyint_sec : 2) * fps;

    if (x264_param_default_preset(&param, "veryfast", "zerolatency") < 0) return -1;
    param.i_width = m->cap_w;
    param.i_height = m->cap_h;
    param.i_fps_num = (uint32_t)fps;
    param.i_fps_den = 1;
    param.i_keyint_max = keyint;
    param.i_keyint_min = fps; /* allow IDR at least every 1s */
    param.b_intra_refresh = 0;
    param.b_annexb = 1;
    param.b_repeat_headers = 1; /* SPS/PPS before each IDR - convenient for contract */
    param.rc.i_rc_method = X264_RC_ABR;
    param.rc.i_bitrate = kbps;
    param.rc.i_vbv_max_bitrate = kbps;
    param.rc.i_vbv_buffer_size = kbps;
    param.b_vfr_input = 0;
    param.i_timebase_num = 1;
    param.i_timebase_den = 90000;

    x264_param_apply_profile(&param, "baseline");

    if (x264_picture_alloc(&m->pic, X264_CSP_I420, m->cap_w, m->cap_h) < 0) return -2;
    m->pic_inited = 1;

    m->enc = x264_encoder_open(&param);
    if (!m->enc) { x264_picture_clean(&m->pic); m->pic_inited = 0; return -3; }

    /* cache SPS/PPS headers */
    x264_nal_t *headers = NULL;
    int i_nal = 0;
    int hdr_size = x264_encoder_headers(m->enc, &headers, &i_nal);
    (void)hdr_size;
    m->sps = NULL; m->sps_len = 0; m->pps = NULL; m->pps_len = 0;
    for (int i = 0; i < i_nal; i++) {
        const uint8_t *p = headers[i].p_payload;
        int sz = headers[i].i_payload;
        if (sz <= 0) continue;
        tr_nal nals[4];
        int n = tr_find_nals(p, (size_t)sz, nals, 4);
        for (int k = 0; k < n && k < 4; k++) {
            int t = tr_nal_type_h264(nals[k].p, nals[k].len);
            if (t == 7 && !m->sps) { /* SPS */
                m->sps = (uint8_t *)malloc(nals[k].len + 4);
                if (m->sps) { memcpy(m->sps, p, (size_t)sz); m->sps_len = (size_t)sz; }
            } else if (t == 8 && !m->pps) {
                m->pps = (uint8_t *)malloc(nals[k].len + 4);
                if (m->pps) { memcpy(m->pps, p, (size_t)sz); m->pps_len = (size_t)sz; }
            }
        }
        /* if not parsed via nals, store raw payload */
        if (!m->sps && headers[i].i_type == NAL_SPS) { m->sps = (uint8_t *)malloc((size_t)sz); if (m->sps) { memcpy(m->sps, p, (size_t)sz); m->sps_len = (size_t)sz; } }
        if (!m->pps && headers[i].i_type == NAL_PPS) { m->pps = (uint8_t *)malloc((size_t)sz); if (m->pps) { memcpy(m->pps, p, (size_t)sz); m->pps_len = (size_t)sz; } }
    }
    return 0;
}

static void tr_encoder_close(tr_media *m) {
    if (m->enc) { x264_encoder_close(m->enc); m->enc = NULL; }
    if (m->pic_inited) { x264_picture_clean(&m->pic); m->pic_inited = 0; }
    free(m->sps); m->sps = NULL; m->sps_len = 0;
    free(m->pps); m->pps = NULL; m->pps_len = 0;
}

static void tr_apply_controls(tr_media *m) {
    pthread_mutex_lock(&m->ctrl_mu);
    uint32_t want_bps = m->want_bitrate_bps;
    m->want_bitrate_bps = 0;
    pthread_mutex_unlock(&m->ctrl_mu);

    if (want_bps && m->enc) {
        x264_param_t param;
        x264_encoder_parameters(m->enc, &param);
        int kbps = (int)(want_bps / 1000u);
        if (kbps < 100) kbps = 100;
        param.rc.i_bitrate = kbps;
        param.rc.i_vbv_max_bitrate = kbps;
        param.rc.i_vbv_buffer_size = kbps;
        int rc = x264_encoder_reconfig(m->enc, &param);
        tr_log(&m->cfg, "set_target_bitrate %u bps (reconfig rc=%d)", want_bps, rc);
    }
}

static int tr_encode_bgra(tr_media *m, const uint8_t *bgra, uint64_t pts_us) {
    if (!m->enc || !m->pic_inited) return -1;
    tr_apply_controls(m);

    /* convert */
    tr_bgra_to_i420(bgra, m->cap_w, m->cap_h, m->cap_w * 4,
                    m->pic.img.plane[0], m->pic.img.plane[1], m->pic.img.plane[2]);
    m->pic.i_pts = (int64_t)(pts_us * 90ull / 1000ull);

    int force_idr = 0;
    if (m->want_keyframe) { m->want_keyframe = 0; force_idr = 1; }
    m->pic.i_type = force_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;

    x264_nal_t *nals = NULL;
    int i_nal = 0;
    x264_picture_t pic_out;
    int frame_size = x264_encoder_encode(m->enc, &nals, &i_nal, &m->pic, &pic_out);
    if (frame_size < 0) return -2;
    if (frame_size == 0) return 0; /* delayed */

    /* concat AnnexB */
    size_t total = 0;
    for (int i = 0; i < i_nal; i++) if (nals[i].i_payload > 0) total += (size_t)nals[i].i_payload;
    if (total == 0) return 0;

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -3;
    size_t off = 0;
    int is_key = 0;
    const uint8_t *sps = NULL; size_t sps_len = 0;
    const uint8_t *pps = NULL; size_t pps_len = 0;

    for (int i = 0; i < i_nal; i++) {
        if (nals[i].i_payload <= 0) continue;
        memcpy(buf + off, nals[i].p_payload, (size_t)nals[i].i_payload);
        /* inspect NALs inside this payload */
        tr_nal found[16];
        int nf = tr_find_nals(nals[i].p_payload, (size_t)nals[i].i_payload, found, 16);
        for (int k = 0; k < nf && k < 16; k++) {
            int t = tr_nal_type_h264(found[k].p, found[k].len);
            if (t == 5) is_key = 1; /* IDR slice */
            if (t == 7) { sps = found[k].p; sps_len = found[k].len; }
            if (t == 8) { pps = found[k].p; pps_len = found[k].len; }
        }
        off += (size_t)nals[i].i_payload;
    }

    /* also mark keyframe from x264 pic_out */
    if (pic_out.b_keyframe) is_key = 1;

    tr_media_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.data = buf;
    frame.len = off;
    frame.is_keyframe = is_key;
    frame.pts_90khz = tr_90khz(pts_us - m->t0_us);
    frame.sps = sps;
    frame.sps_len = sps_len;
    frame.pps = pps;
    frame.pps_len = pps_len;
    frame.width = m->cap_w;
    frame.height = m->cap_h;

    if (m->cfg.on_frame) m->cfg.on_frame(m->cfg.user, &frame);
    m->enc_count++;
    free(buf);
    return 1;
}

static void *tr_capture_thread(void *arg) {
    tr_media *m = (tr_media *)arg;
    int fps = m->cfg.fps > 0 ? m->cfg.fps : 30;
    uint64_t frame_us = 1000000ull / (uint64_t)fps;
    uint64_t next = tr_now_us();
    while (!m->stop) {
        tr_drain_damage(m);
        /* capture even if not dirty to keep fps stable for self-test; damage still tracked */
        uint8_t *bgra = (uint8_t *)malloc(m->frame_buf_sz);
        if (!bgra) { usleep(10000); continue; }
        int rc = tr_capture_one(m, bgra, m->frame_buf_sz);
        if (rc == 0) {
            uint64_t pts = tr_now_us();
            pthread_mutex_lock(&m->frame_mu);
            if (m->frame_buf) {
                memcpy(m->frame_buf, bgra, m->frame_buf_sz);
                m->frame_pts_us = pts;
                m->frame_ready = 1;
                m->cap_count++;
            }
            pthread_cond_signal(&m->frame_cv);
            pthread_mutex_unlock(&m->frame_mu);
        }
        free(bgra);

        next += frame_us;
        uint64_t now = tr_now_us();
        if (next > now) usleep((useconds_t)(next - now));
        else next = now;
    }
    return NULL;
}

static void *tr_encode_thread(void *arg) {
    tr_media *m = (tr_media *)arg;
    while (!m->stop) {
        pthread_mutex_lock(&m->frame_mu);
        while (!m->frame_ready && !m->stop) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50000000; /* 50ms */
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&m->frame_cv, &m->frame_mu, &ts);
        }
        if (m->stop) { pthread_mutex_unlock(&m->frame_mu); break; }
        /* copy out */
        size_t sz = m->frame_buf_sz;
        uint8_t *bgra = (uint8_t *)malloc(sz);
        uint64_t pts = m->frame_pts_us;
        if (bgra) memcpy(bgra, m->frame_buf, sz);
        m->frame_ready = 0;
        pthread_mutex_unlock(&m->frame_mu);

        if (bgra) {
            tr_encode_bgra(m, bgra, pts);
            free(bgra);
        }
    }
    return NULL;
}

tr_media *tr_media_create(const tr_media_config *cfg) {
    if (!cfg) return NULL;
    tr_media *m = (tr_media *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->cfg = *cfg;
    pthread_mutex_init(&m->ctrl_mu, NULL);
    pthread_mutex_init(&m->frame_mu, NULL);
    pthread_cond_init(&m->frame_cv, NULL);
    m->dirty = 1;
    m->want_bitrate_bps = 0;
    m->t0_us = tr_now_us();
    return m;
}

int tr_media_start(tr_media *m) {
    if (!m || m->threads_running) return -1;
    m->stop = 0;
    m->want_keyframe = 1; /* first frame IDR */

    if (tr_open_display(m) != 0) {
        tr_log(&m->cfg, "open display failed (%s)", m->cfg.display_name ? m->cfg.display_name : "(null)");
        return -2;
    }
    tr_log(&m->cfg, "capture: display=%s %dx%d dpi=%d shm=%d damage=%d xfixes=%d",
           m->cfg.display_name ? m->cfg.display_name : "(env)", m->cap_w, m->cap_h, m->dpi,
           m->use_shm, m->have_damage, m->have_xfixes);

    m->frame_buf_sz = (size_t)m->cap_w * (size_t)m->cap_h * 4;
    m->frame_buf = (uint8_t *)malloc(m->frame_buf_sz);
    if (!m->frame_buf) { tr_close_display(m); return -3; }
    memset(m->frame_buf, 0, m->frame_buf_sz);

    if (tr_encoder_open(m) != 0) {
        tr_log(&m->cfg, "x264 encoder open failed");
        free(m->frame_buf); m->frame_buf = NULL;
        tr_close_display(m);
        return -4;
    }
    tr_log(&m->cfg, "encoder: x264 %dx%d fps=%d kbps=%d zerolatency annexb",
           m->cap_w, m->cap_h, m->cfg.fps > 0 ? m->cfg.fps : 30,
           m->cfg.bitrate_kbps > 0 ? m->cfg.bitrate_kbps : 2000);

    m->threads_running = 1;
    if (pthread_create(&m->cap_thread, NULL, tr_capture_thread, m) != 0) {
        m->threads_running = 0; tr_encoder_close(m); free(m->frame_buf); m->frame_buf = NULL; tr_close_display(m); return -5;
    }
    if (pthread_create(&m->enc_thread, NULL, tr_encode_thread, m) != 0) {
        m->stop = 1; pthread_join(m->cap_thread, NULL);
        m->threads_running = 0; tr_encoder_close(m); free(m->frame_buf); m->frame_buf = NULL; tr_close_display(m); return -6;
    }
    return 0;
}

void tr_media_stop(tr_media *m) {
    if (!m || !m->threads_running) return;
    m->stop = 1;
    pthread_mutex_lock(&m->frame_mu);
    pthread_cond_broadcast(&m->frame_cv);
    pthread_mutex_unlock(&m->frame_mu);
    pthread_join(m->cap_thread, NULL);
    pthread_join(m->enc_thread, NULL);
    m->threads_running = 0;
    tr_encoder_close(m);
    if (m->frame_buf) { free(m->frame_buf); m->frame_buf = NULL; }
    tr_close_display(m);
}

void tr_media_destroy(tr_media *m) {
    if (!m) return;
    if (m->threads_running) tr_media_stop(m);
    pthread_mutex_destroy(&m->ctrl_mu);
    pthread_mutex_destroy(&m->frame_mu);
    pthread_cond_destroy(&m->frame_cv);
    free(m);
}

void tr_media_request_keyframe(tr_media *m) {
    if (!m) return;
    m->want_keyframe = 1;
    tr_log(&m->cfg, "request_keyframe");
}

void tr_media_set_target_bitrate(tr_media *m, uint32_t bitrate_bps) {
    if (!m) return;
    pthread_mutex_lock(&m->ctrl_mu);
    m->want_bitrate_bps = bitrate_bps;
    pthread_mutex_unlock(&m->ctrl_mu);
}

int tr_media_get_geometry(tr_media *m, int *w, int *h, int *dpi) {
    if (!m) return -1;
    if (w) *w = m->cap_w;
    if (h) *h = m->cap_h;
    if (dpi) *dpi = m->dpi;
    return 0;
}

uint64_t tr_media_frames_captured(tr_media *m) { return m ? m->cap_count : 0; }
uint64_t tr_media_frames_encoded(tr_media *m) { return m ? m->enc_count : 0; }

/* ---------- XTest input ---------- */

struct tr_input {
    Display *dpy;
    int uinput_fd;
};

tr_input *tr_input_open_xtest(const char *display_name) {
    Display *d = XOpenDisplay(display_name);
    if (!d) return NULL;
    int ev = 0, err = 0, major = 0, minor = 0;
    if (!XTestQueryExtension(d, &ev, &err, &major, &minor)) {
        XCloseDisplay(d);
        return NULL;
    }
    tr_input *in = (tr_input *)calloc(1, sizeof(*in));
    if (!in) { XCloseDisplay(d); return NULL; }
    in->dpy = d;
    in->uinput_fd = -1;
    return in;
}

int tr_input_xtest_mouse_move(tr_input *in, int x, int y) {
    if (!in || !in->dpy) return -1;
    int rc = XTestFakeMotionEvent(in->dpy, -1, x, y, CurrentTime);
    XFlush(in->dpy);
    return rc ? 0 : -2;
}

int tr_input_xtest_mouse_button(tr_input *in, unsigned int button, int down) {
    if (!in || !in->dpy) return -1;
    int rc = XTestFakeButtonEvent(in->dpy, button, down ? True : False, CurrentTime);
    XFlush(in->dpy);
    return rc ? 0 : -2;
}

int tr_input_xtest_key(tr_input *in, unsigned int keysym, int down) {
    if (!in || !in->dpy) return -1;
    KeyCode kc = XKeysymToKeycode(in->dpy, (KeySym)keysym);
    if (kc == 0) return -3;
    int rc = XTestFakeKeyEvent(in->dpy, kc, down ? True : False, CurrentTime);
    XFlush(in->dpy);
    return rc ? 0 : -2;
}

int tr_input_xtest_query_pointer(tr_input *in, int *x, int *y) {
    if (!in || !in->dpy) return -1;
    Window root = DefaultRootWindow(in->dpy);
    Window rr, cr;
    int rx, ry, wx, wy;
    unsigned int mask;
    Bool ok = XQueryPointer(in->dpy, root, &rr, &cr, &rx, &ry, &wx, &wy, &mask);
    if (!ok) return -2;
    if (x) *x = rx;
    if (y) *y = ry;
    return 0;
}

void tr_input_close(tr_input *in) {
    if (!in) return;
    if (in->dpy) XCloseDisplay(in->dpy);
    if (in->uinput_fd >= 0) {
        ioctl(in->uinput_fd, UI_DEV_DESTROY);
        close(in->uinput_fd);
    }
    free(in);
}

/* ---------- uinput input ---------- */

static int tr_uinput_setup_abs(int fd, int code, int minv, int maxv) {
    struct uinput_abs_setup s;
    memset(&s, 0, sizeof(s));
    s.code = (uint16_t)code;
    s.absinfo.minimum = minv;
    s.absinfo.maximum = maxv;
    s.absinfo.resolution = 0;
    if (ioctl(fd, UI_ABS_SETUP, &s) < 0) return -1;
    return 0;
}

tr_input *tr_input_open_uinput(const char *name) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return NULL;

    /* enable keys/buttons/rel/abs */
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    ioctl(fd, UI_SET_EVBIT, EV_REL);
    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE);
    ioctl(fd, UI_SET_RELBIT, REL_X);
    ioctl(fd, UI_SET_RELBIT, REL_Y);
    ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
    /* also some keyboard keys for completeness */
    for (int k = KEY_ESC; k <= KEY_MAX && k < 256; k++) ioctl(fd, UI_SET_KEYBIT, k);

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "%s", name ? name : "tailremote-uinput");
    usetup.id.bustype = BUS_USB;
    usetup.id.vendor = 0x1234;
    usetup.id.product = 0x5678;
    usetup.id.version = 1;

    if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0) {
        /* fallback for older kernels: UI_DEV_CREATE via uinput_user_dev */
        struct uinput_user_dev udev;
        memset(&udev, 0, sizeof(udev));
        snprintf(udev.name, UINPUT_MAX_NAME_SIZE, "%s", name ? name : "tailremote-uinput");
        udev.id.bustype = BUS_USB;
        udev.id.vendor = 0x1234;
        udev.id.product = 0x5678;
        udev.id.version = 1;
        if (write(fd, &udev, sizeof(udev)) < 0) { close(fd); return NULL; }
        if (ioctl(fd, UI_DEV_CREATE) < 0) { close(fd); return NULL; }
    } else {
        if (ioctl(fd, UI_DEV_CREATE) < 0) { close(fd); return NULL; }
    }

    tr_input *in = (tr_input *)calloc(1, sizeof(*in));
    if (!in) { ioctl(fd, UI_DEV_DESTROY); close(fd); return NULL; }
    in->dpy = NULL;
    in->uinput_fd = fd;
    return in;
}

static int tr_uinput_emit(int fd, uint16_t type, uint16_t code, int32_t val) {
    struct input_event ie;
    memset(&ie, 0, sizeof(ie));
    ie.type = type;
    ie.code = code;
    ie.value = val;
    return write(fd, &ie, sizeof(ie)) == (ssize_t)sizeof(ie) ? 0 : -1;
}

int tr_input_uinput_mouse_move(tr_input *in, int dx, int dy) {
    if (!in || in->uinput_fd < 0) return -1;
    int rc = 0;
    if (dx) rc |= tr_uinput_emit(in->uinput_fd, EV_REL, REL_X, dx);
    if (dy) rc |= tr_uinput_emit(in->uinput_fd, EV_REL, REL_Y, dy);
    rc |= tr_uinput_emit(in->uinput_fd, EV_SYN, SYN_REPORT, 0);
    return rc;
}

int tr_input_uinput_mouse_button(tr_input *in, unsigned int button, int down) {
    if (!in || in->uinput_fd < 0) return -1;
    uint16_t code = BTN_LEFT;
    if (button == 2) code = BTN_MIDDLE;
    else if (button == 3) code = BTN_RIGHT;
    else if (button == 1) code = BTN_LEFT;
    else code = (uint16_t)button;
    int rc = tr_uinput_emit(in->uinput_fd, EV_KEY, code, down ? 1 : 0);
    rc |= tr_uinput_emit(in->uinput_fd, EV_SYN, SYN_REPORT, 0);
    return rc;
}

int tr_input_uinput_key(tr_input *in, unsigned int linux_keycode, int down) {
    if (!in || in->uinput_fd < 0) return -1;
    int rc = tr_uinput_emit(in->uinput_fd, EV_KEY, (uint16_t)linux_keycode, down ? 1 : 0);
    rc |= tr_uinput_emit(in->uinput_fd, EV_SYN, SYN_REPORT, 0);
    return rc;
}

void tr_input_uinput_close(tr_input *in) {
    tr_input_close(in);
}

/* ---------- ALSA audio capture ---------- */

struct tr_m2_audio {
    tr_m2_audio_config cfg;
    snd_pcm_t *pcm;
    pthread_t thread;
    volatile int stop;
    int running;
};

static void *tr_m2_audio_thread(void *arg) {
    tr_m2_audio *a = (tr_m2_audio *)arg;
    unsigned int frame_samples = a->cfg.frame_samples ? a->cfg.frame_samples : 960;
    unsigned int channels = a->cfg.channels ? a->cfg.channels : 2;
    size_t bytes = (size_t)frame_samples * channels * sizeof(int16_t);
    int16_t *buf = (int16_t *)malloc(bytes);
    if (!buf) return NULL;
    uint64_t seq = 0;
    while (!a->stop) {
        snd_pcm_sframes_t n = snd_pcm_readi(a->pcm, buf, frame_samples);
        if (n < 0) {
            snd_pcm_recover(a->pcm, (int)n, 0);
            continue;
        }
        if (n == 0) continue;
        tr_m2_audio_packet pkt;
        pkt.data = (const uint8_t *)buf;
        pkt.len = (size_t)n * channels * sizeof(int16_t);
        pkt.pts_48khz = (uint32_t)(seq * frame_samples);
        seq++;
        if (a->cfg.on_packet) a->cfg.on_packet(a->cfg.user, &pkt);
    }
    free(buf);
    return NULL;
}

tr_m2_audio *tr_m2_audio_open(const tr_m2_audio_config *cfg) {
    if (!cfg || !cfg->device) return NULL;
    snd_pcm_t *pcm = NULL;
    int rc = snd_pcm_open(&pcm, cfg->device, SND_PCM_STREAM_CAPTURE, 0);
    if (rc < 0) {
        fprintf(stderr, "[tr_media] alsa open '%s' failed: %s\n", cfg->device, snd_strerror(rc));
        return NULL;
    }
    unsigned int rate = cfg->sample_rate ? cfg->sample_rate : 48000;
    unsigned int channels = cfg->channels ? cfg->channels : 2;
    snd_pcm_hw_params_t *hw = NULL;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, hw, channels);
    snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, 0);
    snd_pcm_uframes_t period = cfg->frame_samples ? cfg->frame_samples : 960;
    snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, 0);
    rc = snd_pcm_hw_params(pcm, hw);
    if (rc < 0) {
        fprintf(stderr, "[tr_media] alsa hw_params '%s' failed: %s\n", cfg->device, snd_strerror(rc));
        snd_pcm_close(pcm);
        return NULL;
    }
    snd_pcm_prepare(pcm);

    tr_m2_audio *a = (tr_m2_audio *)calloc(1, sizeof(*a));
    if (!a) { snd_pcm_close(pcm); return NULL; }
    a->cfg = *cfg;
    a->pcm = pcm;
    a->stop = 0;
    a->running = 0;
    return a;
}

int tr_m2_audio_start(tr_m2_audio *a) {
    if (!a || a->running) return -1;
    a->stop = 0;
    a->running = 1;
    if (pthread_create(&a->thread, NULL, tr_m2_audio_thread, a) != 0) { a->running = 0; return -2; }
    return 0;
}

void tr_m2_audio_stop(tr_m2_audio *a) {
    if (!a || !a->running) return;
    a->stop = 1;
    pthread_join(a->thread, NULL);
    a->running = 0;
}

void tr_m2_audio_destroy(tr_m2_audio *a) {
    if (!a) return;
    if (a->running) tr_m2_audio_stop(a);
    if (a->pcm) snd_pcm_close(a->pcm);
    free(a);
}
