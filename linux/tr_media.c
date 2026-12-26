/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media.c - Linux capture/encode/input vertical slice.
 * Build: see CMakeLists.txt (links X11, Xext, Xfixes, Xdamage, Xrandr, x264, asound, pthread)
 */
#define _GNU_SOURCE
#include "tr_media.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>
#include <X11/keysym.h>
/* XTest prototypes (libXtst.so present; xtst-dev headers may be absent) */
extern int XTestQueryExtension(Display *dpy, int *ev, int *err, int *major, int *minor);
extern int XTestFakeMotionEvent(Display *dpy, int screen, int x, int y, unsigned long delay);
extern int XTestFakeButtonEvent(Display *dpy, unsigned int button, Bool is_press, unsigned long delay);
extern int XTestFakeKeyEvent(Display *dpy, unsigned int keycode, Bool is_press, unsigned long delay);

#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <poll.h>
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
    int desk_w;
    int desk_h;
    /* window capture mode (capture rect in root coords; capture thread updates
     * under frame_mu, all cross-thread reads go through frame_mu) */
    char win_selector[128];
    int win_mode;          /* 0 = desktop, 1 = window */
    int cap_x;
    int cap_y;
    int target_available;  /* 1 = desktop or mapped window rect valid, 0 = unmapped */
    int win_lost_logged;   /* one log line per target-loss episode */

    /* XShm */
    XShmSegmentInfo shm;
    XImage *img;
    int use_shm;

    /* XDamage & atomic dirty/control flags (F-09: strictly __atomic_*) */
    Damage damage;
    int damage_event_base;
    int have_damage;
    int dirty;
    int cursor_dirty;

    /* XFixes cursor */
    int have_xfixes;
    int xfixes_event_base;
    int cursor_hidden;        /* capture thread only */
    int cursor_hidden_atomic; /* atomic introspection */
    unsigned long last_cursor_serial;
    int have_cursor_box;
    int prev_cur_x;
    int prev_cur_y;
    int prev_cur_w;
    int prev_cur_h;

    /* Tile output mode (out_mode/tile_fps/tile_baked_cursor/pending_tile_* under frame_mu) */
    tr_media_out_mode_t out_mode;
    int tile_fps;
    int tile_baked_cursor;
    int tile_reset_req;
    int tile_force_kf;
    uint64_t pending_tile_mask[TR_TILE_MASK_WORDS];
    int pending_tile_full;
    uint64_t cap_tile_mask[TR_TILE_MASK_WORDS]; /* capture thread only */
    int cap_tile_full;

    /* window capture: shadow/corner exclusion marks (capture thread only) */
    int marks_seq;          /* bumped when capture geometry changes */
    int marks_built_seq;    /* marks cache validity */
    XRectangle shape_rects[64];
    int shape_n;
    int mark_l, mark_t;     /* cached _GTK_FRAME_EXTENTS left/top */
    int mark_r, mark_b;     /* cached _GTK_FRAME_EXTENTS right/bottom */
    int mark_cw, mark_ch;   /* cached client window dims */
    uint8_t *patch_alpha;   /* 4 x 32x32 ARGB corner patches (alpha bytes) */
    int patch_valid;
    uint8_t *mask_buf;      /* w*h outside-mask, sized like frame_buf */
    Window win_target;      /* resolved target (capture thread) */
    uint64_t last_reopen_us;/* x264 reopen coalescing (encode thread) */

    /* cursor tracking, degraded hash & log deduplication (capture thread only) */
    int last_ptr_x;
    int last_ptr_y;
    int ptr_inited;
    int last_logged_mark_w;
    int last_logged_mark_h;
    int last_logged_patch_valid;
    uint64_t last_no_damage_hash;
    int have_no_damage_hash;

    /* encoder (x264 + optional dlopen VAAPI / GStreamer backends) */
    x264_t *enc;
    x264_picture_t pic;
    int pic_inited;
    tr_vaapi_enc *vaapi;
    tr_gst_enc *gst;
    tr_media_encoder_pref_t encoder_pref;
    int active_encoder_kind; /* __atomic_*: 0=x264, 1=vaapi, 2=tiles, 3=gst */
    int encoder_fatal;       /* __atomic_*: strict HW encoder fatal halt */
    uint64_t vaapi_fallbacks;/* __atomic_* */
    uint64_t gst_fallbacks;  /* __atomic_* */
    uint64_t enc_errors;     /* __atomic_* */
    uint64_t dropped_frames; /* __atomic_* */
    uint64_t last_cap_to_enc_us; /* __atomic_* */
    char active_gst_elem[64];/* protected by ctrl_mu */
    char last_enc_err[128];  /* protected by ctrl_mu */
    uint8_t *sps;
    size_t sps_len;
    uint8_t *pps;
    size_t pps_len;
    int64_t x264_frame_idx; /* synthetic sequential PTS for x264 CFR ABR */

    /* control (want_keyframe & force_capture are __atomic_*; bitrate under ctrl_mu) */
    int want_keyframe;
    int force_capture;
    uint32_t want_bitrate_bps;
    int cur_bitrate_kbps;
    pthread_mutex_t ctrl_mu;

    /* threads & demand gating (active & geom_probe_* strictly under frame_mu) */
    pthread_t cap_thread;
    pthread_t enc_thread;
    int threads_running;
    int stop;               /* __atomic_* + set under frame_mu */
    int active;             /* initialized once in tr_media_create (F-04) */
    uint64_t session_epoch; /* incremented under frame_mu on 0->1 active wake (F-03) */
    int wake_efd;           /* EFD_CLOEXEC | EFD_NONBLOCK (F-05) */
    uint64_t geom_probe_req;
    uint64_t geom_probe_done;
    pthread_cond_t probe_cv;/* CLOCK_MONOTONIC */

    /* frame handoff (single-slot latest) */
    pthread_mutex_t frame_mu;
    pthread_cond_t frame_cv;/* CLOCK_MONOTONIC */
    uint8_t *frame_buf;     /* BGRA (freed on active==0 hibernate, F-12) */
    size_t frame_buf_sz;
    uint64_t frame_pts_us;
    int frame_ready;
    uint64_t cap_count;     /* __atomic_* */
    uint64_t enc_count;     /* __atomic_* */

    /* timing */
    uint64_t t0_us;
};

static void tr_wake_capture(tr_media *m) {
    if (m && m->wake_efd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(m->wake_efd, &one, sizeof(one));
        (void)r;
    }
}

static void tr_drain_wake_efd(tr_media *m) {
    if (m && m->wake_efd >= 0) {
        uint64_t val = 0;
        while (read(m->wake_efd, &val, sizeof(val)) == (ssize_t)sizeof(val)) {
            /* drain non-blocking eventfd counter */
        }
    }
}

/* Wakeable microsecond sleep: returns early if stop or wake_efd fires. */
static void tr_sleep_wakeable_us(tr_media *m, uint64_t wait_us) {
    if (wait_us == 0) return;
    if (m && m->wake_efd >= 0) {
        int wait_ms = (int)((wait_us + 999ull) / 1000ull);
        if (wait_ms < 1) wait_ms = 1;
        struct pollfd pfd;
        pfd.fd = m->wake_efd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        (void)poll(&pfd, 1, wait_ms);
    } else {
        usleep((useconds_t)wait_us);
    }
}

/* ---------- X11 window capture helpers ---------- */

/* Non-fatal X error flag: the default Xlib error handler exits the process,
 * which would take the whole host down when a capture target window is
 * destroyed between geometry query and grab. Our handler records the error;
 * capture paths reset it, XSync, and skip the frame when set. */
static _Thread_local int tr_xerr_flag = 0;

static int tr_xerror_handler(Display *dpy, XErrorEvent *ev) {
    (void)dpy; (void)ev;
    tr_xerr_flag = 1;
    return 0;
}

static pthread_once_t tr_xerr_once = PTHREAD_ONCE_INIT;

static void tr_xerr_install_once(void) {
    XSetErrorHandler(tr_xerror_handler);
}

void tr_media_install_xerror_handler(void) {
    pthread_once(&tr_xerr_once, tr_xerr_install_once);
}

/* Parse a window selector string. Returns:
 *  0 = desktop (empty), 1 = "active", 2 = fixed id (out_id), 3 = "title:SUB" */
static int tr_parse_selector(const char *sel, Window *out_id, char *title, size_t title_sz) {
    if (out_id) *out_id = None;
    if (title && title_sz) title[0] = '\0';
    if (!sel || !sel[0]) return 0;
    if (strcmp(sel, "active") == 0) return 1;
    if (strncmp(sel, "title:", 6) == 0) {
        if (title && title_sz) snprintf(title, title_sz, "%s", sel + 6);
        return 3;
    }
    if (out_id) {
        const char *p = sel;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) *out_id = (Window)strtoul(p + 2, NULL, 16);
        else *out_id = (Window)strtoul(p, NULL, 10);
        if (*out_id != None) return 2;
    }
    return -1;
}

/* CARDINAL array property read (4 ints). Returns 1 when present. */
static int tr_get_cardinal4(Display *dpy, Window w, const char *atom_name, int out[4]) {
    Atom a = XInternAtom(dpy, atom_name, True);
    if (a == None) return 0;
    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, left = 0;
    unsigned char *data = NULL;
    int ok = 0;
    if (XGetWindowProperty(dpy, w, a, 0, 4, False, XA_CARDINAL, &type, &fmt, &n, &left, &data) == Success
        && type == XA_CARDINAL && fmt == 32 && n >= 4 && data) {
        long *vals = (long *)data;
        out[0] = (int)vals[0]; out[1] = (int)vals[1]; out[2] = (int)vals[2]; out[3] = (int)vals[3];
        ok = 1;
    }
    if (data) XFree(data);
    return ok;
}

/* Window name for title matching: XFetchName reads WM_NAME (XA_STRING),
 * which modern Chromium/GTK apps do not set; fall back to _NET_WM_NAME
 * (UTF8_STRING). */
static void tr_window_name(tr_media *m, Window w, char *out, size_t cap) {
    out[0] = '\0';
    char *name = NULL;
    if (XFetchName(m->dpy, w, &name) && name) {
        snprintf(out, cap, "%s", name);
        XFree(name);
        return;
    }
    if (name) XFree(name);
    Atom a = XInternAtom(m->dpy, "_NET_WM_NAME", True);
    if (a == None) return;
    Atom utf8 = XInternAtom(m->dpy, "UTF8_STRING", True);
    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, left = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(m->dpy, w, a, 0, 2048, False,
                           utf8 != None ? utf8 : XA_STRING, &type, &fmt, &n, &left, &data) == Success
        && data && n > 0) {
        size_t len = n < cap - 1 ? n : cap - 1;
        memcpy(out, data, len);
        out[len] = '\0';
    }
    if (data) XFree(data);
}

/* EWMH active window (root property _NET_ACTIVE_WINDOW). */
static Window tr_active_window(tr_media *m) {
    int v[4] = {0, 0, 0, 0};
    if (!tr_get_cardinal4(m->dpy, m->root, "_NET_ACTIVE_WINDOW", v)) return None;
    return (Window)v[0];
}

static int tr_window_mapped(tr_media *m, Window w) {
    if (w == None) return 0;
    XWindowAttributes attr;
    if (!XGetWindowAttributes(m->dpy, w, &attr)) return 0;
    return attr.map_state == IsViewable && attr.class == InputOutput;
}

/* Resolve a selector string to a concrete target window (None = none). */
static Window tr_resolve_target(tr_media *m, const char *sel) {
    Window id = None;
    char title[112];
    int kind = tr_parse_selector(sel, &id, title, sizeof(title));
    switch (kind) {
    case 0:
        return None;
    case 1: {
        Window a = tr_active_window(m);
        return tr_window_mapped(m, a) ? a : None;
    }
    case 2:
        return tr_window_mapped(m, id) ? id : None;
    case 3: {
        /* walk _NET_CLIENT_LIST for a WM_NAME substring match */
        Atom a = XInternAtom(m->dpy, "_NET_CLIENT_LIST", True);
        if (a != None) {
            Atom type = None;
            int fmt = 0;
            unsigned long n = 0, left = 0;
            unsigned char *data = NULL;
            if (XGetWindowProperty(m->dpy, m->root, a, 0, 4096, False, XA_WINDOW, &type, &fmt, &n, &left, &data) == Success
                && type == XA_WINDOW && data && n > 0) {
                Window *wins = (Window *)data;
                for (unsigned long i = 0; i < n; i++) {
                    if (!tr_window_mapped(m, wins[i])) continue;
                    char name[256];
                    tr_window_name(m, wins[i], name, sizeof(name));
                    if (name[0] && strstr(name, title)) {
                        Window found = wins[i]; /* copy before freeing the list buffer */
                        XFree(data);
                        return found;
                    }
                }
            }
            if (data) XFree(data);
        }
        return None;
    }
    default:
        return None;
    }
}

/* Absolute client-window content rect on the root, inset by the app-drawn
 * CSD shadow margins (_GTK_FRAME_EXTENTS), clamped to the root, rounded
 * inward to even dimensions (x264 I420 requires even; inward rounding never
 * expands into shadow/desktop pixels). Returns 0 on success. */
static int tr_window_rect(tr_media *m, Window w, int *ox, int *oy, int *ow, int *oh) {
    XWindowAttributes attr;
    tr_xerr_flag = 0;
    if (!XGetWindowAttributes(m->dpy, w, &attr)) return -1;
    if (attr.map_state != IsViewable) return -2;
    if (attr.width < 1 || attr.height < 1) return -3;
    /* cache client dims for the corner-alpha marks (client-local coords) */
    m->mark_cw = attr.width;
    m->mark_ch = attr.height;
    int wx = 0, wy = 0;
    Window child = None;
    tr_xerr_flag = 0;
    if (!XTranslateCoordinates(m->dpy, w, m->root, 0, 0, &wx, &wy, &child)) return -1;
    int ww = attr.width, wh = attr.height;

    /* CSD shadow margins live INSIDE the client rect: inset by them so the
     * semi-transparent shadow gradient and rounded-corner notches never
     * enter the captured frame. (_NET_FRAME_EXTENTS describes WM decoration
     * OUTSIDE the client rect and must not be inset here.) */
    int ext[4] = {0, 0, 0, 0}; /* left, right, top, bottom */
    tr_get_cardinal4(m->dpy, w, "_GTK_FRAME_EXTENTS", ext);
    wx += ext[0];
    wy += ext[2];
    ww -= ext[0] + ext[1];
    wh -= ext[2] + ext[3];

    /* clamp to root */
    if (wx < 0) { ww += wx; wx = 0; }
    if (wy < 0) { wh += wy; wy = 0; }
    if (wx + ww > m->scr_w) ww = m->scr_w - wx;
    if (wy + wh > m->scr_h) wh = m->scr_h - wy;

    /* inward even rounding */
    ww &= ~1;
    wh &= ~1;
    if (ww < 16 || wh < 16) return -3;
    *ox = wx; *oy = wy; *ow = ww; *oh = wh;
    return 0;
}


/* ---------- X / capture ---------- */

/* Destroy the current grab image (capture thread only). */
static void tr_destroy_img(tr_media *m) {
    if (m->use_shm && m->img) {
        XShmDetach(m->dpy, &m->shm);
        XDestroyImage(m->img);
        shmdt(m->shm.shmaddr);
        m->img = NULL;
    } else if (m->img) {
        XDestroyImage(m->img);
        m->img = NULL;
    }
}

/* Ensure a grab image of exactly w x h exists (capture thread only; no lock
 * held across X11 round trips). Falls back to per-frame XGetImage when the
 * SHM path cannot (re)create. Non-shm mode keeps img == NULL here. */
static void tr_ensure_img(tr_media *m, int w, int h) {
    if (m->img && m->img->width == w && m->img->height == h) return;
    tr_destroy_img(m);
    if (!m->use_shm) return;
    memset(&m->shm, 0, sizeof(m->shm));
    m->img = XShmCreateImage(m->dpy, DefaultVisual(m->dpy, m->screen),
                             (unsigned int)DefaultDepth(m->dpy, m->screen),
                             ZPixmap, NULL, &m->shm, (unsigned int)w, (unsigned int)h);
    if (!m->img) { m->use_shm = 0; return; }
    m->shm.shmid = shmget(IPC_PRIVATE, (size_t)m->img->bytes_per_line * (size_t)m->img->height, IPC_CREAT | 0600);
    if (m->shm.shmid < 0) { XDestroyImage(m->img); m->img = NULL; m->use_shm = 0; return; }
    m->shm.shmaddr = (char *)shmat(m->shm.shmid, NULL, 0);
    m->img->data = m->shm.shmaddr;
    m->shm.readOnly = False;
    if (m->shm.shmaddr == (char *)-1) {
        shmctl(m->shm.shmid, IPC_RMID, NULL);
        XDestroyImage(m->img); m->img = NULL; m->use_shm = 0;
        return;
    }
    if (!XShmAttach(m->dpy, &m->shm)) {
        shmdt(m->shm.shmaddr);
        shmctl(m->shm.shmid, IPC_RMID, NULL);
        XDestroyImage(m->img); m->img = NULL; m->use_shm = 0;
        return;
    }
    /* mark for removal after detach */
    shmctl(m->shm.shmid, IPC_RMID, NULL);
    XSync(m->dpy, False);
}

static int tr_open_display(tr_media *m, int initial_active) {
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
    /* configured desktop capture size (restored when window mode ends) */
    m->desk_w = m->cap_w;
    m->desk_h = m->cap_h;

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
    m->xfixes_event_base = xf_event;
    if (m->have_xfixes) {
        XFixesSelectCursorInput(m->dpy, m->root, XFixesDisplayCursorNotifyMask);
    }
    m->last_cursor_serial = 0;
    m->have_cursor_box = 0;

    /* XDamage (P0-1: DeltaRectangles + XDamageSubtract; F-15: low-rate hash fallback when absent) */
    int dmg_err = 0;
    m->have_damage = XDamageQueryExtension(m->dpy, &m->damage_event_base, &dmg_err) ? 1 : 0;
    if (m->have_damage) {
        m->damage = XDamageCreate(m->dpy, m->root, XDamageReportDeltaRectangles);
        __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
    } else {
        m->damage = 0;
        __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
        if (m->cfg.skip_clean_frames) {
            tr_log(&m->cfg, "XDamage extension unavailable; using low-rate hash-gated static fallback");
        }
    }

    /* Window selector & initial geometry pre-resolution (P0-3 / F-16) */
    m->win_selector[0] = '\0';
    m->win_mode = 0;
    m->cap_x = 0;
    m->cap_y = 0;
    m->target_available = 1;
    m->win_lost_logged = 0;
    m->win_target = None;
    m->last_reopen_us = 0;
    m->marks_seq = 1;
    m->marks_built_seq = 0;
    m->shape_n = 0;
    m->patch_valid = 0;
    m->patch_alpha = NULL;
    m->mask_buf = NULL;
    m->last_logged_mark_w = -1;
    m->last_logged_mark_h = -1;
    m->last_logged_patch_valid = -1;
    m->ptr_inited = 0;
    m->have_no_damage_hash = 0;

    tr_media_install_xerror_handler();

    if (m->cfg.capture_window && m->cfg.capture_window[0]) {
        Window id = None;
        char title[112];
        if (tr_parse_selector(m->cfg.capture_window, &id, title, sizeof(title)) > 0) {
            snprintf(m->win_selector, sizeof(m->win_selector), "%s", m->cfg.capture_window);
            m->win_mode = 1;
            Window init_w = tr_resolve_target(m, m->win_selector);
            int wx = 0, wy = 0, ww = 0, wh = 0;
            if (init_w != None && tr_window_rect(m, init_w, &wx, &wy, &ww, &wh) == 0 && !tr_xerr_flag) {
                m->win_target = init_w;
                m->cap_x = wx;
                m->cap_y = wy;
                m->cap_w = ww;
                m->cap_h = wh;
                m->target_available = 1;
            } else {
                m->win_target = None;
                m->target_available = 0;
            }
        } else {
            tr_log(&m->cfg, "capture_window selector '%s' invalid, capturing full desktop", m->cfg.capture_window);
        }
    }

    m->use_shm = XShmQueryExtension(m->dpy) ? 1 : 0;
    m->img = NULL;
    memset(&m->shm, 0, sizeof(m->shm));
    if (initial_active) {
        tr_ensure_img(m, m->cap_w, m->cap_h);
    }
    XSync(m->dpy, False);
    return 0;
}

static void tr_set_xfixes_cursor_hidden(tr_media *m, int hide) {
    if (!m || !m->dpy || !m->have_xfixes) return;
    if (hide) {
        if (!m->cursor_hidden) {
            /* Guard against a prior crashed process leaving cursor hidden;
             * tr_media_install_xerror_handler swallows BadMatch if already visible. */
            tr_xerr_flag = 0;
            XFixesShowCursor(m->dpy, m->root);
            XSync(m->dpy, False);
            tr_xerr_flag = 0;
            XFixesHideCursor(m->dpy, m->root);
            XSync(m->dpy, False);
            if (!tr_xerr_flag) {
                m->cursor_hidden = 1;
                __atomic_store_n(&m->cursor_hidden_atomic, 1, __ATOMIC_RELEASE);
            }
        }
    } else if (m->cursor_hidden) {
        tr_xerr_flag = 0;
        XFixesShowCursor(m->dpy, m->root);
        XSync(m->dpy, False);
        m->cursor_hidden = 0;
        __atomic_store_n(&m->cursor_hidden_atomic, 0, __ATOMIC_RELEASE);
    }
}

static void tr_close_display(tr_media *m) {
    if (!m->dpy) return;
    tr_set_xfixes_cursor_hidden(m, 0);
    tr_destroy_img(m);
    free(m->patch_alpha); m->patch_alpha = NULL;
    free(m->mask_buf); m->mask_buf = NULL;
    m->patch_valid = 0;
    m->shape_n = 0;
    if (m->have_damage && m->damage) {
        XDamageDestroy(m->dpy, m->damage);
        m->damage = 0;
    }
    XCloseDisplay(m->dpy);
    m->dpy = NULL;
}

static int tr_rects_intersect(int ax, int ay, int aw, int ah,
                              int bx, int by, int bw, int bh) {
    return (ax < bx + bw) && (ax + aw > bx) && (ay < by + bh) && (ay + ah > by);
}

static const char *tr_map_x11_cursor_name(const char *name) {
    if (!name || !name[0]) return "default";
    if (strcmp(name, "xterm") == 0 || strcmp(name, "text") == 0 || strcmp(name, "ibeam") == 0) return "text";
    if (strcmp(name, "hand1") == 0 || strcmp(name, "hand2") == 0 || strcmp(name, "pointer") == 0 || strcmp(name, "pointing_hand") == 0) return "pointer";
    if (strcmp(name, "sb_h_double_arrow") == 0 || strcmp(name, "ew-resize") == 0 || strcmp(name, "col-resize") == 0 || strcmp(name, "size_hor") == 0) return "ew-resize";
    if (strcmp(name, "sb_v_double_arrow") == 0 || strcmp(name, "ns-resize") == 0 || strcmp(name, "row-resize") == 0 || strcmp(name, "size_ver") == 0) return "ns-resize";
    if (strcmp(name, "bd_double_arrow") == 0 || strcmp(name, "nwse-resize") == 0 || strcmp(name, "size_fdiag") == 0 || strcmp(name, "top_left_corner") == 0 || strcmp(name, "bottom_right_corner") == 0) return "nwse-resize";
    if (strcmp(name, "fd_double_arrow") == 0 || strcmp(name, "nesw-resize") == 0 || strcmp(name, "size_bdiag") == 0 || strcmp(name, "top_right_corner") == 0 || strcmp(name, "bottom_left_corner") == 0) return "nesw-resize";
    if (strcmp(name, "fleur") == 0 || strcmp(name, "move") == 0 || strcmp(name, "all-scroll") == 0 || strcmp(name, "size_all") == 0) return "move";
    if (strcmp(name, "watch") == 0 || strcmp(name, "wait") == 0) return "wait";
    if (strcmp(name, "left_ptr_watch") == 0 || strcmp(name, "progress") == 0 || strcmp(name, "half-busy") == 0) return "progress";
    if (strcmp(name, "crosshair") == 0 || strcmp(name, "tcross") == 0 || strcmp(name, "cross") == 0) return "crosshair";
    if (strcmp(name, "crossed_circle") == 0 || strcmp(name, "not-allowed") == 0 || strcmp(name, "no-drop") == 0) return "not-allowed";
    if (strcmp(name, "grab") == 0 || strcmp(name, "openhand") == 0) return "grab";
    if (strcmp(name, "grabbing") == 0 || strcmp(name, "closedhand") == 0) return "grabbing";
    return "default";
}

static void tr_sync_cursor_shape(tr_media *m) {
    if (!m->have_xfixes || !m->cfg.on_cursor_shape) return;
    tr_xerr_flag = 0;
    XFixesCursorImage *cur = XFixesGetCursorImage(m->dpy);
    if (!cur) return;
    if (cur->cursor_serial != m->last_cursor_serial) {
        m->last_cursor_serial = cur->cursor_serial;
        const char *css = tr_map_x11_cursor_name(cur->name);
        m->cfg.on_cursor_shape(m->cfg.user, css);
    }
    XFree(cur);
}

static void tr_drain_and_subtract_damage(tr_media *m, int rx, int ry, int rw, int rh,
                                         int filter_rect, int collect_tiles) {
    if (!m->have_damage) {
        /* F-15 / F-20: never force dirty=1 at 30fps when XDamage is absent;
         * caller uses low-rate hash-gated fallback when skip_clean_frames=1. */
        return;
    }
    int saw_any_damage = 0;
    int matched_damage = 0;
    int saw_cursor_change = 0;
    while (XEventsQueued(m->dpy, QueuedAfterFlush) > 0) {
        XEvent ev;
        XNextEvent(m->dpy, &ev);
        if (ev.type == m->damage_event_base + XDamageNotify) {
            const XDamageNotifyEvent *dev = (const XDamageNotifyEvent *)&ev;
            saw_any_damage = 1;
            if (!filter_rect ||
                tr_rects_intersect(dev->area.x, dev->area.y, dev->area.width, dev->area.height,
                                   rx, ry, rw, rh)) {
                matched_damage = 1;
                if (collect_tiles) {
                    tr_tile_mask_mark_rect(m->cap_tile_mask, rw, rh,
                                           dev->area.x - rx, dev->area.y - ry,
                                           dev->area.width, dev->area.height);
                }
            }
        } else if (m->have_xfixes && ev.type == m->xfixes_event_base + XFixesCursorNotify) {
            saw_cursor_change = 1;
        }
    }
    if (saw_any_damage && m->damage) {
        tr_xerr_flag = 0;
        XDamageSubtract(m->dpy, m->damage, None, None);
        XFlush(m->dpy);
    }
    if (matched_damage) {
        __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
    }
    if (saw_cursor_change) {
        __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&m->cursor_dirty, 1, __ATOMIC_RELEASE);
        if (collect_tiles) {
            tr_sync_cursor_shape(m);
        }
    }
}

/* Fast sparse FNV-1a BGRA hash (~64x36 grid + corners) used ONLY when !have_damage
 * and skip_clean_frames=1 so static screens stay at keepalive rate (F-15 / F-20). */
static uint64_t tr_hash_bgra_sparse(const uint8_t *bgra, int w, int h) {
    uint64_t hval = 1469598103934665603ull;
    if (!bgra || w < 1 || h < 1) return hval;
    int step_y = h > 64 ? (h / 36) : 1;
    int step_x = w > 64 ? (w / 64) : 1;
    if (step_y < 1) step_y = 1;
    if (step_x < 1) step_x = 1;
    for (int y = 0; y < h; y += step_y) {
        const uint8_t *row = bgra + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w; x += step_x) {
            uint32_t px = 0;
            memcpy(&px, row + (size_t)x * 4u, 4u);
            px &= 0x00ffffffu;
            hval ^= (uint64_t)px;
            hval *= 1099511628211ull;
        }
    }
    return hval;
}

/* Draw cursor into BGRA buffer (simple overlay using XFixes cursor image).
 * Cursor coordinates are root-absolute; subtract the capture origin so the
 * pointer lands at the same position in window-crop frames. */
static void tr_overlay_cursor(tr_media *m, int cap_x, int cap_y,
                              uint8_t *bgra, int w, int h, int stride,
                              int mark_tile_bbox) {
    if (!m->have_xfixes) return;
    XFixesCursorImage *cur = XFixesGetCursorImage(m->dpy);
    if (!cur) return;
    int cx = cur->x - cur->xhot - cap_x;
    int cy = cur->y - cur->yhot - cap_y;
    if (mark_tile_bbox) {
        if (m->have_cursor_box) {
            tr_tile_mask_mark_rect(m->cap_tile_mask, w, h,
                                   m->prev_cur_x, m->prev_cur_y,
                                   m->prev_cur_w, m->prev_cur_h);
        }
        tr_tile_mask_mark_rect(m->cap_tile_mask, w, h,
                               cx, cy, (int)cur->width, (int)cur->height);
        m->prev_cur_x = cx;
        m->prev_cur_y = cy;
        m->prev_cur_w = (int)cur->width;
        m->prev_cur_h = (int)cur->height;
        m->have_cursor_box = 1;
    }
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

/* Rebuild the outside-mark cache for the current target geometry: the
 * window's XShape bounding region (client-local coords) plus ARGB corner
 * patches read from the target window itself (alpha < 255 = transparent
 * CSD margin / rounded-corner notch). Capture thread only. */
#define TR_PATCH_SZ 32
#define TR_ALPHA_OUTSIDE 254 /* alpha below this composites desktop behind the window: CSD shadow / rounded-corner arc */

/* Rebuild the geometry part of the outside-mark cache (capture thread only):
 * cached _GTK_FRAME_EXTENTS insets and the XShape bounding region, both in
 * client-local coords. The ARGB corner patches are re-read every frame by
 * tr_read_patches (an app re-renders its corners asynchronously after a
 * resize, so caching them would go stale). */
static void tr_build_marks(tr_media *m, int client_w, int client_h) {
    m->marks_built_seq = m->marks_seq;
    m->shape_n = 0;
    if (!m->win_mode || m->win_target == None) return;
    int ext[4] = {0, 0, 0, 0};
    tr_get_cardinal4(m->dpy, m->win_target, "_GTK_FRAME_EXTENTS", ext);
    m->mark_l = ext[0];
    m->mark_r = ext[1];
    m->mark_t = ext[2];
    m->mark_b = ext[3];
    m->mark_cw = client_w;
    m->mark_ch = client_h;
    if (client_w < 1 || client_h < 1) return;

    tr_xerr_flag = 0;
    Bool bshaped = False, cshaped = False;
    int bx = 0, by = 0, cx = 0, cy = 0;
    unsigned int bw = 0, bh = 0, cw2 = 0, ch2 = 0;
    if (XShapeQueryExtents(m->dpy, m->win_target, &bshaped, &bx, &by, &bw, &bh, &cshaped, &cx, &cy, &cw2, &ch2) && bshaped) {
        int n = 0, ord = 0;
        XRectangle *rects = XShapeGetRectangles(m->dpy, m->win_target, ShapeBounding, &n, &ord);
        if (rects && n > 0) {
            int full = (n == 1 && (int)rects[0].width >= client_w && (int)rects[0].height >= client_h);
            if (!full) {
                for (int i = 0; i < n && i < 64; i++) m->shape_rects[i] = rects[i];
                m->shape_n = n < 64 ? n : 64;
            }
        }
        if (rects) XFree(rects);
    }
    XSync(m->dpy, False);
}

/* Read the 4 ARGB corner patches at the CONTENT-rect corners (client origin
 * + GTK insets): Chromium carves the visible window's rounded corners there
 * and the arc/shadow tails are alpha < 255. Best effort: skipped when the
 * server does not return alpha or the window is depth 24. */
static void tr_read_patches(tr_media *m) {
    m->patch_valid = 0;
    if (!m->win_mode || m->win_target == None) return;
    if (!m->patch_alpha) {
        m->patch_alpha = (uint8_t *)malloc(4 * TR_PATCH_SZ * TR_PATCH_SZ);
        if (!m->patch_alpha) return;
    }
    memset(m->patch_alpha, 255, 4 * TR_PATCH_SZ * TR_PATCH_SZ);
    int corners[4][2] = {
        {m->mark_l, m->mark_t},
        {m->mark_cw - m->mark_r - TR_PATCH_SZ + 1, m->mark_t},
        {m->mark_l, m->mark_ch - m->mark_b - TR_PATCH_SZ + 1},
        {m->mark_cw - m->mark_r - TR_PATCH_SZ + 1, m->mark_ch - m->mark_b - TR_PATCH_SZ + 1}
    };
    int any_transparent = 0;
    for (int c = 0; c < 4; c++) {
        if (corners[c][0] < 0 || corners[c][1] < 0) continue;
        tr_xerr_flag = 0;
        XImage *img = XGetImage(m->dpy, m->win_target, corners[c][0], corners[c][1],
                                (unsigned)TR_PATCH_SZ, (unsigned)TR_PATCH_SZ, AllPlanes, ZPixmap);
        if (!img || tr_xerr_flag) { if (img) XDestroyImage(img); continue; }
        if (img->bits_per_pixel == 32 && img->byte_order == LSBFirst) {
            uint8_t *pa = m->patch_alpha + c * TR_PATCH_SZ * TR_PATCH_SZ;
            for (int y = 0; y < TR_PATCH_SZ; y++) {
                const uint8_t *row = (const uint8_t *)img->data + (size_t)y * img->bytes_per_line;
                for (int x = 0; x < TR_PATCH_SZ; x++) {
                    uint8_t a = row[x * 4 + 3];
                    pa[y * TR_PATCH_SZ + x] = a;
                    if (a < TR_ALPHA_OUTSIDE) any_transparent = 1;
                }
            }
        }
        XDestroyImage(img);
    }
    m->patch_valid = any_transparent;
}

/* Fill pixels outside the target window's visible content (outside the
 * XShape bounding region or alpha < 255 corner patches) with the nearest
 * opaque interior pixel of the same row - the "window continuation color".
 * This removes rounded-corner notches and any remaining transparent CSD
 * margin pixels so no desktop content can bleed into the frame. */
static void tr_marks_fill(tr_media *m, uint8_t *dst, int w, int h) {
    if (!m->win_mode || m->win_target == None) return;
    if (m->marks_seq != m->marks_built_seq) {
        tr_build_marks(m, m->mark_cw, m->mark_ch);
        m->last_logged_mark_w = -1;
        m->last_logged_mark_h = -1;
        m->last_logged_patch_valid = -1;
    }
    tr_read_patches(m);
    if (m->shape_n == 0 && !m->patch_valid) return;
    if (!m->mask_buf) return;
    uint8_t *mask = m->mask_buf;
    /* default: every pixel is inside the window content (0); outside marks
     * (1) are added from the XShape region and ARGB corner patches */
    memset(mask, 0, (size_t)w * (size_t)h);

    /* XShape bounding rects (client-local coords -> dst coords via insets):
     * pixels NOT covered by the bounding region are outside */
    if (m->shape_n > 0) {
        for (int i = 0; i < m->shape_n; i++) {
            int sx = (int)m->shape_rects[i].x - m->mark_l;
            int sy = (int)m->shape_rects[i].y - m->mark_t;
            int ex = sx + (int)m->shape_rects[i].width;
            int ey = sy + (int)m->shape_rects[i].height;
            if (sx < 0) sx = 0;
            if (sy < 0) sy = 0;
            if (ex > w) ex = w;
            if (ey > h) ey = h;
            for (int y = sy; y < ey; y++) memset(mask + (size_t)y * w + sx, 1, (size_t)(ex - sx));
        }
        for (long i = 0; i < (long)w * h; i++) mask[i] = mask[i] ? 0 : 1;
    }

    /* ARGB corner patches (client-local coords -> dst coords via insets) */
    if (m->patch_valid) {
        int corners[4][2] = {
            {m->mark_l, m->mark_t},
            {m->mark_cw - m->mark_r - TR_PATCH_SZ + 1, m->mark_t},
            {m->mark_l, m->mark_ch - m->mark_b - TR_PATCH_SZ + 1},
            {m->mark_cw - m->mark_r - TR_PATCH_SZ + 1, m->mark_ch - m->mark_b - TR_PATCH_SZ + 1}
        };
        for (int c = 0; c < 4; c++) {
            const uint8_t *pa = m->patch_alpha + c * TR_PATCH_SZ * TR_PATCH_SZ;
            for (int py = 0; py < TR_PATCH_SZ; py++) {
                int y = corners[c][1] + py - m->mark_t;
                if (y < 0 || y >= h) continue;
                for (int px = 0; px < TR_PATCH_SZ; px++) {
                    if (pa[py * TR_PATCH_SZ + px] < TR_ALPHA_OUTSIDE) {
                        int x = corners[c][0] + px - m->mark_l;
                        if (x >= 0 && x < w) mask[(size_t)y * w + x] = 1;
                    }
                }
            }
        }
    }

    /* two-pass edge extension: left->right fills marked pixels with the
     * nearest inside pixel on their left; right->left covers pixels that had
     * no inside pixel on their left (pure edge rows) */
    for (int y = 0; y < h; y++) {
        uint8_t *row = dst + (size_t)y * w * 4;
        uint8_t *mrow = mask + (size_t)y * w;
        const uint8_t *last = NULL;
        for (int x = 0; x < w; x++) {
            if (!mrow[x]) { last = row + (size_t)x * 4; continue; }
            if (last) { memcpy(row + (size_t)x * 4, last, 4); mrow[x] = 2; }
        }
        const uint8_t *next = NULL;
        for (int x = w - 1; x >= 0; x--) {
            if (!mrow[x]) { next = row + (size_t)x * 4; continue; }
            if (mrow[x] == 1 && next) memcpy(row + (size_t)x * 4, next, 4);
        }
    }
    if (w != m->last_logged_mark_w || h != m->last_logged_mark_h ||
        m->patch_valid != m->last_logged_patch_valid) {
        m->last_logged_mark_w = w;
        m->last_logged_mark_h = h;
        m->last_logged_patch_valid = m->patch_valid;
        tr_log(&m->cfg, "marks fill done %dx%d patch_valid=%d", w, h, m->patch_valid);
    }
}

static int tr_capture_one(tr_media *m, int cap_x, int cap_y, int w, int h,
                          uint8_t *dst_bgra, size_t dst_sz,
                          int overlay_cursor, int mark_tile_cursor_bbox) {
    if (w < 1 || h < 1) return -1;
    if (dst_sz < (size_t)w * (size_t)h * 4) return -1;

    if (m->use_shm) {
        tr_ensure_img(m, w, h);
        if (!m->img) return -1;
        tr_xerr_flag = 0;
        Status s = XShmGetImage(m->dpy, m->root, m->img, cap_x, cap_y, AllPlanes);
        XSync(m->dpy, False);
        if (!s || tr_xerr_flag) return -2;
    } else {
        tr_destroy_img(m);
        tr_xerr_flag = 0;
        m->img = XGetImage(m->dpy, m->root, cap_x, cap_y, (unsigned int)w, (unsigned int)h, AllPlanes, ZPixmap);
        XSync(m->dpy, False);
        if (!m->img || tr_xerr_flag) return -2;
    }

    int bpl = m->img->bytes_per_line;
    const uint8_t *src = (const uint8_t *)m->img->data;
    if (m->img->bits_per_pixel == 32) {
        for (int y = 0; y < h; y++) {
            memcpy(dst_bgra + (size_t)y * w * 4, src + (size_t)y * bpl, (size_t)w * 4);
        }
    } else if (m->img->bits_per_pixel == 24) {
        /* convert 24bpp BGR to 32bpp BGRA */
        for (int y = 0; y < h; y++) {
            const uint8_t *s = src + (size_t)y * bpl;
            uint8_t *d = dst_bgra + (size_t)y * w * 4;
            for (int x = 0; x < w; x++) {
                d[x*4+0] = s[x*3+0];
                d[x*4+1] = s[x*3+1];
                d[x*4+2] = s[x*3+2];
                d[x*4+3] = 255;
            }
        }
    } else {
        /* generic fallback via XGetPixel (slow, but rare) */
        for (int y = 0; y < h; y++) {
            uint8_t *d = dst_bgra + (size_t)y * w * 4;
            for (int x = 0; x < w; x++) {
                unsigned long px = XGetPixel(m->img, x, y);
                d[x*4+0] = (uint8_t)(px & 0xff);
                d[x*4+1] = (uint8_t)((px >> 8) & 0xff);
                d[x*4+2] = (uint8_t)((px >> 16) & 0xff);
                d[x*4+3] = 255;
            }
        }
    }
    tr_marks_fill(m, dst_bgra, w, h);
    if (overlay_cursor) {
        tr_overlay_cursor(m, cap_x, cap_y, dst_bgra, w, h, w * 4, mark_tile_cursor_bbox);
    }
    return 0;
}

/* ---------- BGRA -> I420 (F-17 / F-26: stride-aware & odd-tail exact) ---------- */

static inline uint8_t tr_clamp_u8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

void tr_media_bgra_to_i420_strided(const uint8_t *bgra, int w, int h, int bgra_stride,
                                   uint8_t *y, int y_stride,
                                   uint8_t *u, int u_stride,
                                   uint8_t *v, int v_stride) {
    if (!bgra || !y || !u || !v || w <= 0 || h <= 0) return;
    int j = 0;
    for (; j + 1 < h; j += 2) {
        const uint8_t *s0 = bgra + (size_t)j * (size_t)bgra_stride;
        const uint8_t *s1 = s0 + (size_t)bgra_stride;
        uint8_t *y0 = y + (size_t)j * (size_t)y_stride;
        uint8_t *y1 = y0 + (size_t)y_stride;
        uint8_t *urow = u + (size_t)(j >> 1) * (size_t)u_stride;
        uint8_t *vrow = v + (size_t)(j >> 1) * (size_t)v_stride;
        int i = 0;
        for (; i + 1 < w; i += 2) {
            int b00 = s0[0], g00 = s0[1], r00 = s0[2];
            int b01 = s0[4], g01 = s0[5], r01 = s0[6];
            int b10 = s1[0], g10 = s1[1], r10 = s1[2];
            int b11 = s1[4], g11 = s1[5], r11 = s1[6];
            y0[i]     = tr_clamp_u8(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
            y0[i + 1] = tr_clamp_u8(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
            y1[i]     = tr_clamp_u8(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
            y1[i + 1] = tr_clamp_u8(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);
            urow[i >> 1] = tr_clamp_u8(((-38 * r00 - 74 * g00 + 112 * b00 + 128) >> 8) + 128);
            vrow[i >> 1] = tr_clamp_u8(((112 * r00 - 94 * g00 -  18 * b00 + 128) >> 8) + 128);
            s0 += 8;
            s1 += 8;
        }
        if (i < w) {
            int b0 = s0[0], g0 = s0[1], r0 = s0[2];
            int b1 = s1[0], g1 = s1[1], r1 = s1[2];
            y0[i] = tr_clamp_u8(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
            y1[i] = tr_clamp_u8(((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16);
            if ((i >> 1) < u_stride && (i >> 1) < v_stride) {
                urow[i >> 1] = tr_clamp_u8(((-38 * r0 - 74 * g0 + 112 * b0 + 128) >> 8) + 128);
                vrow[i >> 1] = tr_clamp_u8(((112 * r0 - 94 * g0 -  18 * b0 + 128) >> 8) + 128);
            }
        }
    }
    if (j < h) {
        const uint8_t *s0 = bgra + (size_t)j * (size_t)bgra_stride;
        uint8_t *y0 = y + (size_t)j * (size_t)y_stride;
        uint8_t *urow = u + (size_t)(j >> 1) * (size_t)u_stride;
        uint8_t *vrow = v + (size_t)(j >> 1) * (size_t)v_stride;
        for (int i = 0; i < w; i++) {
            int b0 = s0[i * 4 + 0], g0 = s0[i * 4 + 1], r0 = s0[i * 4 + 2];
            y0[i] = tr_clamp_u8(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
            if ((i & 1) == 0 && (i >> 1) < u_stride && (i >> 1) < v_stride) {
                urow[i >> 1] = tr_clamp_u8(((-38 * r0 - 74 * g0 + 112 * b0 + 128) >> 8) + 128);
                vrow[i >> 1] = tr_clamp_u8(((112 * r0 - 94 * g0 -  18 * b0 + 128) >> 8) + 128);
            }
        }
    }
}

/* ---------- encoder (x264 + runtime dlopen VAAPI) ---------- */

enum {
    TR_ENC_KIND_X264  = 0,
    TR_ENC_KIND_VAAPI = 1,
    TR_ENC_KIND_TILES = 2,
    TR_ENC_KIND_GST   = 3
};

static void tr_record_enc_error(tr_media *m, const char *msg) {
    if (!m || !msg) return;
    pthread_mutex_lock(&m->ctrl_mu);
    snprintf(m->last_enc_err, sizeof(m->last_enc_err), "%s", msg);
    pthread_mutex_unlock(&m->ctrl_mu);
}

static int tr_x264_open(tr_media *m, int enc_w, int enc_h) {
    x264_param_t param;
    int fps = m->cfg.fps > 0 ? m->cfg.fps : 30;
    pthread_mutex_lock(&m->ctrl_mu);
    int kbps = m->cur_bitrate_kbps > 0 ? m->cur_bitrate_kbps :
               (m->cfg.bitrate_kbps > 0 ? m->cfg.bitrate_kbps : 2000);
    pthread_mutex_unlock(&m->ctrl_mu);
    int keyint = (m->cfg.keyint_sec > 0 ? m->cfg.keyint_sec : 2) * fps;
    int threads = m->cfg.enc_threads > 0 ? m->cfg.enc_threads : 2;
    if (threads > 4) threads = 4;

    if (x264_param_default_preset(&param, "veryfast", "zerolatency") < 0) return -1;
    param.i_threads = threads;
    param.i_width = enc_w;
    param.i_height = enc_h;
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
    param.i_timebase_den = (uint32_t)fps;

    x264_param_apply_profile(&param, "baseline");

    if (x264_picture_alloc(&m->pic, X264_CSP_I420, enc_w, enc_h) < 0) return -2;
    m->pic_inited = 1;
    m->x264_frame_idx = 0;

    m->enc = x264_encoder_open(&param);
    if (!m->enc) { x264_picture_clean(&m->pic); m->pic_inited = 0; return -3; }

    /* cache SPS/PPS headers (F-11: defensive full-payload allocation) */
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
                m->sps = (uint8_t *)malloc((size_t)sz);
                if (m->sps) { memcpy(m->sps, p, (size_t)sz); m->sps_len = (size_t)sz; }
            } else if (t == 8 && !m->pps) {
                m->pps = (uint8_t *)malloc((size_t)sz);
                if (m->pps) { memcpy(m->pps, p, (size_t)sz); m->pps_len = (size_t)sz; }
            }
        }
        /* if not parsed via nals, store raw payload */
        if (!m->sps && headers[i].i_type == NAL_SPS) { m->sps = (uint8_t *)malloc((size_t)sz); if (m->sps) { memcpy(m->sps, p, (size_t)sz); m->sps_len = (size_t)sz; } }
        if (!m->pps && headers[i].i_type == NAL_PPS) { m->pps = (uint8_t *)malloc((size_t)sz); if (m->pps) { memcpy(m->pps, p, (size_t)sz); m->pps_len = (size_t)sz; } }
    }
    __atomic_store_n(&m->active_encoder_kind, TR_ENC_KIND_X264, __ATOMIC_RELEASE);
    return 0;
}

static int tr_vaapi_try_open(tr_media *m, int enc_w, int enc_h, char *err, size_t err_cap) {
    int fps = m->cfg.fps > 0 ? m->cfg.fps : 30;
    pthread_mutex_lock(&m->ctrl_mu);
    int kbps = m->cur_bitrate_kbps > 0 ? m->cur_bitrate_kbps :
               (m->cfg.bitrate_kbps > 0 ? m->cfg.bitrate_kbps : 2000);
    pthread_mutex_unlock(&m->ctrl_mu);
    int keyint = (m->cfg.keyint_sec > 0 ? m->cfg.keyint_sec : 2) * fps;
    if (keyint < TR_VAAPI_MIN_KEYINT) keyint = TR_VAAPI_MIN_KEYINT;
    if (keyint > TR_VAAPI_MAX_KEYINT) keyint = TR_VAAPI_MAX_KEYINT;

    tr_vaapi_enc_config vcfg;
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.width = enc_w;
    vcfg.height = enc_h;
    vcfg.fps = fps;
    vcfg.bitrate_kbps = kbps;
    vcfg.keyint = keyint;
    vcfg.timeout_ms = m->cfg.vaapi_timeout_ms;

    tr_vaapi_enc *ve = tr_vaapi_enc_open(&vcfg, err, err_cap);
    if (!ve) return -1;
    m->vaapi = ve;
    __atomic_store_n(&m->active_encoder_kind, TR_ENC_KIND_VAAPI, __ATOMIC_RELEASE);
    return 0;
}

static int tr_gst_try_open(tr_media *m, int enc_w, int enc_h, char *err, size_t err_cap) {
    int fps = m->cfg.fps > 0 ? m->cfg.fps : 30;
    pthread_mutex_lock(&m->ctrl_mu);
    int kbps = m->cur_bitrate_kbps > 0 ? m->cur_bitrate_kbps :
               (m->cfg.bitrate_kbps > 0 ? m->cfg.bitrate_kbps : 2000);
    pthread_mutex_unlock(&m->ctrl_mu);
    int keyint = (m->cfg.keyint_sec > 0 ? m->cfg.keyint_sec : 2) * fps;
    if (keyint < TR_GST_MIN_KEYINT) keyint = TR_GST_MIN_KEYINT;
    if (keyint > TR_GST_MAX_KEYINT) keyint = TR_GST_MAX_KEYINT;

    tr_gst_enc_config gcfg;
    memset(&gcfg, 0, sizeof(gcfg));
    gcfg.width = enc_w;
    gcfg.height = enc_h;
    gcfg.fps = fps;
    gcfg.bitrate_kbps = kbps;
    gcfg.keyint = keyint;
    gcfg.timeout_ms = m->cfg.gst_timeout_ms;

    tr_gst_enc *ge = tr_gst_enc_open(&gcfg, err, err_cap);
    if (!ge) return -1;
    m->gst = ge;
    pthread_mutex_lock(&m->ctrl_mu);
    snprintf(m->active_gst_elem, sizeof(m->active_gst_elem), "%s", tr_gst_enc_element_name(ge));
    pthread_mutex_unlock(&m->ctrl_mu);
    __atomic_store_n(&m->active_encoder_kind, TR_ENC_KIND_GST, __ATOMIC_RELEASE);
    return 0;
}

static int tr_gst_auto_preferred_first(void) {
    const char *el = getenv("TR_GST_ENCODER");
    const char *lp = getenv("TR_GST_LIB_PATH");
    if ((el && el[0]) || (lp && lp[0])) return 1;
#if defined(__aarch64__) || defined(__arm__)
    return 1;
#else
    return 0;
#endif
}

static int tr_encoder_open(tr_media *m, int enc_w, int enc_h,
                           int *vaapi_broken_io, int *gst_broken_io) {
    int vaapi_broken = vaapi_broken_io ? *vaapi_broken_io : 0;
    int gst_broken = gst_broken_io ? *gst_broken_io : 0;
    int valid_hw_dims =
        (enc_w >= TR_VAAPI_MIN_WIDTH && enc_h >= TR_VAAPI_MIN_HEIGHT &&
         enc_w <= TR_VAAPI_MAX_WIDTH && enc_h <= TR_VAAPI_MAX_HEIGHT &&
         (enc_w & 1) == 0 && (enc_h & 1) == 0);

    if (m->encoder_pref == TR_MEDIA_ENCODER_GST) {
        char gerr[192] = {0};
        if (tr_gst_try_open(m, enc_w, enc_h, gerr, sizeof(gerr)) == 0) {
            tr_log(&m->cfg, "encoder: gst(%s) %dx%d fps=%d kbps=%d (strict)",
                   tr_gst_enc_element_name(m->gst),
                   enc_w, enc_h, m->cfg.fps > 0 ? m->cfg.fps : 30, m->cur_bitrate_kbps);
            return 0;
        }
        tr_record_enc_error(m, gerr[0] ? gerr : "gst strict open failed");
        __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&m->encoder_fatal, 1, __ATOMIC_RELEASE);
        tr_log(&m->cfg, "ERROR: strict gst open failed at %dx%d: %s", enc_w, enc_h, gerr);
        return -4;
    }

    if (m->encoder_pref == TR_MEDIA_ENCODER_VAAPI) {
        char verr[128] = {0};
        if (tr_vaapi_try_open(m, enc_w, enc_h, verr, sizeof(verr)) == 0) {
            tr_log(&m->cfg, "encoder: vaapi %dx%d fps=%d kbps=%d (strict)",
                   enc_w, enc_h, m->cfg.fps > 0 ? m->cfg.fps : 30, m->cur_bitrate_kbps);
            return 0;
        }
        tr_record_enc_error(m, verr[0] ? verr : "vaapi strict open failed");
        __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&m->encoder_fatal, 1, __ATOMIC_RELEASE);
        tr_log(&m->cfg, "ERROR: strict vaapi open failed at %dx%d: %s", enc_w, enc_h, verr);
        return -4;
    }

    if (m->encoder_pref == TR_MEDIA_ENCODER_AUTO && valid_hw_dims) {
        int gst_first = tr_gst_auto_preferred_first();
        for (int pass = 0; pass < 2; pass++) {
            int try_gst = (pass == 0) ? gst_first : !gst_first;
            if (try_gst) {
                if (gst_broken) continue;
                char gerr[192] = {0};
                if (tr_gst_try_open(m, enc_w, enc_h, gerr, sizeof(gerr)) == 0) {
                    tr_log(&m->cfg, "encoder: gst(%s) %dx%d fps=%d kbps=%d (auto)",
                           tr_gst_enc_element_name(m->gst),
                           enc_w, enc_h, m->cfg.fps > 0 ? m->cfg.fps : 30, m->cur_bitrate_kbps);
                    return 0;
                }
                if (gst_broken_io) *gst_broken_io = 1;
                gst_broken = 1;
                tr_log(&m->cfg, "gst hw encoder unavailable at %dx%d (%s)",
                       enc_w, enc_h, gerr[0] ? gerr : "unknown");
            } else {
                if (vaapi_broken) continue;
                char verr[128] = {0};
                if (tr_vaapi_try_open(m, enc_w, enc_h, verr, sizeof(verr)) == 0) {
                    tr_log(&m->cfg, "encoder: vaapi %dx%d fps=%d kbps=%d (auto)",
                           enc_w, enc_h, m->cfg.fps > 0 ? m->cfg.fps : 30, m->cur_bitrate_kbps);
                    return 0;
                }
                if (vaapi_broken_io) *vaapi_broken_io = 1;
                vaapi_broken = 1;
                tr_record_enc_error(m, verr[0] ? verr : "vaapi open failed");
                tr_log(&m->cfg, "vaapi unavailable at %dx%d (%s); falling back to x264",
                       enc_w, enc_h, verr[0] ? verr : "unknown");
            }
        }
    }

    int xrc = tr_x264_open(m, enc_w, enc_h);
    if (xrc != 0) {
        tr_record_enc_error(m, "x264 encoder open failed");
        __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
    }
    return xrc;
}

static void tr_encoder_close(tr_media *m) {
    if (m->gst) { tr_gst_enc_close(m->gst); m->gst = NULL; }
    if (m->vaapi) { tr_vaapi_enc_close(m->vaapi); m->vaapi = NULL; }
    if (m->enc) { x264_encoder_close(m->enc); m->enc = NULL; }
    if (m->pic_inited) { x264_picture_clean(&m->pic); m->pic_inited = 0; }
    free(m->sps); m->sps = NULL; m->sps_len = 0;
    free(m->pps); m->pps = NULL; m->pps_len = 0;
}

static int tr_apply_controls(tr_media *m) {
    /* F-06: snapshot under ctrl_mu, release lock BEFORE any libva/gst/x264 call */
    pthread_mutex_lock(&m->ctrl_mu);
    uint32_t want_bps = m->want_bitrate_bps;
    m->want_bitrate_bps = 0;
    pthread_mutex_unlock(&m->ctrl_mu);

    if (!want_bps) return 0;

    if (m->gst) {
        int rc = tr_gst_enc_set_bitrate(m->gst, want_bps);
        if (rc != TR_GST_OK) {
            tr_record_enc_error(m, "gst set_bitrate failed");
            __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
            tr_log(&m->cfg, "gst set_target_bitrate %u bps failed (rc=%d)", want_bps, rc);
            return rc;
        }
        return 0;
    }

    if (m->vaapi) {
        int rc = tr_vaapi_enc_set_bitrate(m->vaapi, want_bps);
        if (rc != TR_VAAPI_OK) {
            tr_record_enc_error(m, "vaapi set_bitrate failed");
            __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
            tr_log(&m->cfg, "vaapi set_target_bitrate %u bps failed (rc=%d)", want_bps, rc);
            return rc;
        }
        return 0;
    }

    if (m->enc) {
        x264_param_t param;
        x264_encoder_parameters(m->enc, &param);
        int kbps = (int)(want_bps / 1000u);
        if (kbps < 100) kbps = 100;
        param.rc.i_bitrate = kbps;
        param.rc.i_vbv_max_bitrate = kbps;
        param.rc.i_vbv_buffer_size = kbps;
        int rc = x264_encoder_reconfig(m->enc, &param);
        tr_log(&m->cfg, "set_target_bitrate %u bps (reconfig rc=%d)", want_bps, rc);
        return (rc < 0) ? -1 : 0;
    }
    return 0;
}

static int tr_encode_x264_bgra(tr_media *m, const uint8_t *bgra, uint64_t pts_us,
                               int w, int h, int force_idr) {
    if (!m->enc || !m->pic_inited) return -1;

    /* convert using real x264 plane strides (F-26) */
    tr_media_bgra_to_i420_strided(
        bgra, w, h, w * 4,
        m->pic.img.plane[0], m->pic.img.i_stride[0],
        m->pic.img.plane[1], m->pic.img.i_stride[1],
        m->pic.img.plane[2], m->pic.img.i_stride[2]);
    m->pic.i_pts = m->x264_frame_idx++;
    m->pic.i_type = force_idr ? X264_TYPE_IDR : X264_TYPE_AUTO;

    x264_nal_t *nals = NULL;
    int i_nal = 0;
    x264_picture_t pic_out;
    int frame_size = x264_encoder_encode(m->enc, &nals, &i_nal, &m->pic, &pic_out);
    if (frame_size < 0) {
        tr_record_enc_error(m, "x264_encoder_encode failed");
        __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
        return -2;
    }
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

    uint64_t done_us = tr_now_us();
    uint64_t lat_us = (done_us >= pts_us) ? (done_us - pts_us) : 0ull;
    __atomic_store_n(&m->last_cap_to_enc_us, lat_us, __ATOMIC_RELAXED);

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
    frame.width = w;
    frame.height = h;
    frame.capture_ts_us = pts_us;
    frame.encode_done_ts_us = done_us;

    if (m->cfg.on_frame) m->cfg.on_frame(m->cfg.user, &frame);
    __atomic_add_fetch(&m->enc_count, 1, __ATOMIC_RELEASE);
    free(buf);
    return 1;
}

static int tr_encode_bgra(tr_media *m, const uint8_t *bgra, uint64_t pts_us,
                          int w, int h, int *vaapi_broken_io, int *gst_broken_io) {
    int ctrl_rc = tr_apply_controls(m);
    int force_idr = __atomic_exchange_n(&m->want_keyframe, 0, __ATOMIC_ACQ_REL);

    if (m->gst) {
        tr_gst_frame_out gout;
        int grc = (ctrl_rc != 0) ? ctrl_rc :
            tr_gst_enc_encode(m->gst, bgra, w * 4, force_idr, &gout);
        if (grc > 0) {
            uint64_t done_us = tr_now_us();
            uint64_t lat_us = (done_us >= pts_us) ? (done_us - pts_us) : 0ull;
            __atomic_store_n(&m->last_cap_to_enc_us, lat_us, __ATOMIC_RELAXED);

            tr_media_frame frame;
            memset(&frame, 0, sizeof(frame));
            frame.data = gout.data;
            frame.len = gout.len;
            frame.is_keyframe = gout.is_keyframe;
            frame.pts_90khz = tr_90khz(pts_us - m->t0_us);
            frame.sps = gout.sps;
            frame.sps_len = gout.sps_len;
            frame.pps = gout.pps;
            frame.pps_len = gout.pps_len;
            frame.width = w;
            frame.height = h;
            frame.capture_ts_us = pts_us;
            frame.encode_done_ts_us = done_us;

            if (m->cfg.on_frame) m->cfg.on_frame(m->cfg.user, &frame);
            __atomic_add_fetch(&m->enc_count, 1, __ATOMIC_RELEASE);
            return 1;
        }

        const char *gerr = tr_gst_enc_last_error(m->gst);
        tr_record_enc_error(m, (gerr && gerr[0]) ? gerr : "gst encode failed");
        __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
        tr_log(&m->cfg, "gst encode error (rc=%d, err=%s)", grc, gerr ? gerr : "");

        tr_encoder_close(m);
        if (gst_broken_io) *gst_broken_io = 1;

        if (m->encoder_pref == TR_MEDIA_ENCODER_GST) {
            __atomic_store_n(&m->encoder_fatal, 1, __ATOMIC_RELEASE);
            return -5;
        }

        /* Same-frame hot-fallback to x264 with forced IDR */
        __atomic_add_fetch(&m->gst_fallbacks, 1, __ATOMIC_RELEASE);
        tr_log(&m->cfg, "gst hot-fallback to x264 at %dx%d (force IDR)", w, h);
        if (tr_x264_open(m, w, h) != 0) {
            tr_record_enc_error(m, "x264 fallback open failed");
            __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&m->encoder_fatal, 1, __ATOMIC_RELEASE);
            return -6;
        }
        return tr_encode_x264_bgra(m, bgra, pts_us, w, h, 1);
    }

    if (m->vaapi) {
        tr_vaapi_frame_out vout;
        int vrc = (ctrl_rc != 0) ? ctrl_rc :
            tr_vaapi_enc_encode(m->vaapi, bgra, w * 4, force_idr, &vout);
        if (vrc > 0) {
            uint64_t done_us = tr_now_us();
            uint64_t lat_us = (done_us >= pts_us) ? (done_us - pts_us) : 0ull;
            __atomic_store_n(&m->last_cap_to_enc_us, lat_us, __ATOMIC_RELAXED);

            tr_media_frame frame;
            memset(&frame, 0, sizeof(frame));
            frame.data = vout.data;
            frame.len = vout.len;
            frame.is_keyframe = vout.is_keyframe;
            frame.pts_90khz = tr_90khz(pts_us - m->t0_us);
            frame.sps = vout.sps;
            frame.sps_len = vout.sps_len;
            frame.pps = vout.pps;
            frame.pps_len = vout.pps_len;
            frame.width = w;
            frame.height = h;
            frame.capture_ts_us = pts_us;
            frame.encode_done_ts_us = done_us;

            if (m->cfg.on_frame) m->cfg.on_frame(m->cfg.user, &frame);
            __atomic_add_fetch(&m->enc_count, 1, __ATOMIC_RELEASE);
            return 1;
        }

        /* VAAPI runtime / BRC / health / GPU-hang timeout error */
        const char *verr = tr_vaapi_enc_last_error(m->vaapi);
        tr_record_enc_error(m, (verr && verr[0]) ? verr : "vaapi encode failed");
        __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
        tr_log(&m->cfg, "vaapi encode error (rc=%d, err=%s)", vrc, verr ? verr : "");

        tr_encoder_close(m);
        if (vaapi_broken_io) *vaapi_broken_io = 1;

        if (m->encoder_pref == TR_MEDIA_ENCODER_VAAPI) {
            /* F-04: strict VAAPI mode escalates to session fatal; stop spinning */
            __atomic_store_n(&m->encoder_fatal, 1, __ATOMIC_RELEASE);
            return -5;
        }

        /* Same-frame hot-fallback to x264 with forced IDR (F-01, F-02) */
        __atomic_add_fetch(&m->vaapi_fallbacks, 1, __ATOMIC_RELEASE);
        tr_log(&m->cfg, "hot-fallback to x264 at %dx%d (force IDR)", w, h);
        if (tr_x264_open(m, w, h) != 0) {
            tr_record_enc_error(m, "x264 fallback open failed");
            __atomic_add_fetch(&m->enc_errors, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&m->encoder_fatal, 1, __ATOMIC_RELEASE);
            return -6;
        }
        return tr_encode_x264_bgra(m, bgra, pts_us, w, h, 1);
    }

    return tr_encode_x264_bgra(m, bgra, pts_us, w, h, force_idr);
}

static void *tr_capture_thread(void *arg) {
    tr_media *m = (tr_media *)arg;
    int fps = m->cfg.fps > 0 ? m->cfg.fps : 30;
    uint64_t frame_us = 1000000ull / (uint64_t)fps;
    uint64_t next = tr_now_us();

    int idle_ms_cfg = m->cfg.idle_keepalive_ms;
    uint64_t keepalive_us = (idle_ms_cfg == 0) ? 1000000ull :
                            (idle_ms_cfg > 0 ? (uint64_t)idle_ms_cfg * 1000ull : 0ull);
    uint8_t *scratch = NULL;
    size_t scratch_cap = 0;
    uint64_t last_grab_us = 0;
    int tail_frames_left = 0;
    int no_damage_hot_frames = 0;

    while (!__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
        /* 1) Hibernation gate (active == 0 and no pending geometry probe -> 0.0% CPU) */
        pthread_mutex_lock(&m->frame_mu);
        while (!__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE) &&
               !m->active &&
               m->geom_probe_done >= m->geom_probe_req) {
            /* F-12: release frame_buf, XShm segment, mask_buf, and scratch while hibernated */
            free(scratch);
            scratch = NULL;
            scratch_cap = 0;
            if (m->frame_buf) {
                free(m->frame_buf);
                m->frame_buf = NULL;
            }
            m->frame_buf_sz = 0;
            m->frame_ready = 0;
            if (m->img || m->mask_buf || m->patch_alpha || m->cursor_hidden) {
                pthread_mutex_unlock(&m->frame_mu);
                tr_set_xfixes_cursor_hidden(m, 0);
                tr_destroy_img(m);
                free(m->mask_buf); m->mask_buf = NULL;
                free(m->patch_alpha); m->patch_alpha = NULL;
                m->patch_valid = 0;
                pthread_mutex_lock(&m->frame_mu);
                continue;
            }
            tail_frames_left = 0;
            last_grab_us = 0;
            no_damage_hot_frames = 0;
            m->have_no_damage_hash = 0;
            m->ptr_inited = 0;
            pthread_cond_wait(&m->frame_cv, &m->frame_mu);
        }
        if (__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&m->frame_mu);
            break;
        }
        int is_active = m->active;
        tr_media_out_mode_t cur_out_mode = m->out_mode;
        int cur_tile_fps = m->tile_fps > 0 ? m->tile_fps : 60;
        int cur_tile_baked_cursor = m->tile_baked_cursor;
        uint64_t probe_target = m->geom_probe_req;
        char sel[128];
        snprintf(sel, sizeof(sel), "%s", m->win_selector);
        int wmode = m->win_mode;
        int cur_x = m->cap_x;
        int cur_y = m->cap_y;
        int cur_w = m->cap_w;
        int cur_h = m->cap_h;
        int force = __atomic_exchange_n(&m->force_capture, 0, __ATOMIC_ACQ_REL);
        pthread_mutex_unlock(&m->frame_mu);

        int tiles_mode = (cur_out_mode == TR_MEDIA_OUT_TILES);
        uint64_t eff_frame_us = tiles_mode ? (1000000ull / (uint64_t)cur_tile_fps) : frame_us;
        uint64_t eff_keepalive_us = tiles_mode ? 0ull : keepalive_us;

        tr_drain_wake_efd(m);

        /* 2) Resolve capture geometry on X11 capture thread */
        int ox = cur_x, oy = cur_y, ow = cur_w, oh = cur_h;
        int have_rect = 0;
        Window prev_win = m->win_target;
        if (wmode) {
            m->win_target = tr_resolve_target(m, sel);
            if (m->win_target != None) {
                tr_xerr_flag = 0;
                int wx = 0, wy = 0, ww = 0, wh = 0;
                int rrc = tr_window_rect(m, m->win_target, &wx, &wy, &ww, &wh);
                if (rrc == 0 && !tr_xerr_flag) {
                    ox = wx; oy = wy; ow = ww; oh = wh;
                    have_rect = 1;
                }
                XSync(m->dpy, False);
            }
            if (!have_rect) {
                m->win_target = None;
                m->marks_seq++; /* invalidate marks; rebuild on restore */
                if (!m->win_lost_logged) {
                    tr_log(&m->cfg, "window capture target unavailable, holding last frame");
                    m->win_lost_logged = 1;
                }
            } else if (m->win_lost_logged) {
                m->win_lost_logged = 0;
                tr_log(&m->cfg, "window capture target restored at %dx%d%+d%+d", ow, oh, ox, oy);
            }
        } else {
            m->win_target = None;
            ox = 0; oy = 0; ow = m->desk_w; oh = m->desk_h;
            have_rect = 1;
        }

        int geom_changed = have_rect &&
            (ow != cur_w || oh != cur_h || ox != cur_x || oy != cur_y || m->win_target != prev_win);

        if (!is_active) {
            /* Paused geometry probe only: update metadata under frame_mu with 0 buffer allocations (F-12 / F-16) */
            pthread_mutex_lock(&m->frame_mu);
            m->target_available = have_rect;
            if (have_rect) {
                m->cap_x = ox;
                m->cap_y = oy;
                m->cap_w = ow;
                m->cap_h = oh;
            }
            if (m->geom_probe_done < probe_target) {
                m->geom_probe_done = probe_target;
            }
            pthread_cond_broadcast(&m->probe_cv);
            pthread_mutex_unlock(&m->frame_mu);
            continue;
        }

        /* Active path: ensure buffers exist and match (ow, oh), update geometry under frame_mu (F-08) */
        size_t want_buf_sz = have_rect ? ((size_t)ow * (size_t)oh * 4u) : 0u;
        pthread_mutex_lock(&m->frame_mu);
        int need_buf_alloc = have_rect &&
            (!m->frame_buf || m->frame_buf_sz != want_buf_sz || (wmode && !m->mask_buf) || ow != m->cap_w || oh != m->cap_h);
        pthread_mutex_unlock(&m->frame_mu);

        if (need_buf_alloc) {
            tr_ensure_img(m, ow, oh);
            m->marks_seq++;
            uint8_t *nb = (uint8_t *)malloc(want_buf_sz);
            uint8_t *nm = (uint8_t *)malloc((size_t)ow * (size_t)oh);
            if (nb && nm) {
                memset(nb, 0, want_buf_sz);
                pthread_mutex_lock(&m->frame_mu);
                free(m->frame_buf);
                m->frame_buf = nb;
                m->frame_buf_sz = want_buf_sz;
                m->cap_w = ow;
                m->cap_h = oh;
                m->cap_x = ox;
                m->cap_y = oy;
                m->target_available = have_rect;
                m->frame_ready = 0;
                pthread_mutex_unlock(&m->frame_mu);
                free(m->mask_buf);
                m->mask_buf = nm;
                m->marks_built_seq = 0;
                cur_x = ox; cur_y = oy; cur_w = ow; cur_h = oh;
            } else {
                free(nb);
                free(nm);
                have_rect = 0;
            }
        } else {
            pthread_mutex_lock(&m->frame_mu);
            m->target_available = have_rect;
            if (have_rect) {
                m->cap_x = ox;
                m->cap_y = oy;
                m->cap_w = ow;
                m->cap_h = oh;
                cur_x = ox; cur_y = oy; cur_w = ow; cur_h = oh;
            }
            pthread_mutex_unlock(&m->frame_mu);
        }

        /* F-08: Always answer any pending geometry probe even when active==1! */
        if (probe_target > 0) {
            pthread_mutex_lock(&m->frame_mu);
            if (m->geom_probe_done < probe_target) {
                m->geom_probe_done = probe_target;
            }
            pthread_cond_broadcast(&m->probe_cv);
            pthread_mutex_unlock(&m->frame_mu);
        }

        /* 3) Drain XDamage & call XDamageSubtract BEFORE XShmGetImage (P0-1) */
        tr_drain_and_subtract_damage(m, cur_x, cur_y, cur_w, cur_h, wmode, tiles_mode);
        if (tiles_mode && !cur_tile_baked_cursor && m->last_cursor_serial == 0) {
            tr_sync_cursor_shape(m);
        }

        /* Optional external X pointer movement tracking + instant input wake */
        int cursor_moved = __atomic_exchange_n(&m->cursor_dirty, 0, __ATOMIC_ACQ_REL) ? 1 : 0;
        if (m->cfg.track_cursor_moves && have_rect && (!tiles_mode || cur_tile_baked_cursor)) {
            Window rr = None, cr = None;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned int mask = 0;
            if (XQueryPointer(m->dpy, m->root, &rr, &cr, &rx, &ry, &wx, &wy, &mask)) {
                if (!m->ptr_inited) {
                    m->last_ptr_x = rx;
                    m->last_ptr_y = ry;
                    m->ptr_inited = 1;
                } else if (rx != m->last_ptr_x || ry != m->last_ptr_y) {
                    m->last_ptr_x = rx;
                    m->last_ptr_y = ry;
                    cursor_moved = 1;
                }
            }
        }

        uint64_t now = tr_now_us();
        int keepalive_due = (eff_keepalive_us > 0 && (last_grab_us == 0 || (now >= last_grab_us && now - last_grab_us >= eff_keepalive_us)));
        int want_kf = __atomic_load_n(&m->want_keyframe, __ATOMIC_ACQUIRE);
        int is_dirty = __atomic_load_n(&m->dirty, __ATOMIC_ACQUIRE);
        int no_damage_probe_due = (!m->have_damage && m->cfg.skip_clean_frames);

        int should_grab = !m->cfg.skip_clean_frames ||
                          is_dirty || force || want_kf ||
                          geom_changed || cursor_moved ||
                          (tail_frames_left > 0) || keepalive_due ||
                          no_damage_probe_due;

        if (have_rect && should_grab && want_buf_sz > 0) {
            int was_dirty = __atomic_exchange_n(&m->dirty, 0, __ATOMIC_ACQ_REL);
            int explicit_trigger = (was_dirty || force || want_kf || geom_changed || cursor_moved);

            if (want_buf_sz > scratch_cap) {
                uint8_t *nb = (uint8_t *)realloc(scratch, want_buf_sz);
                if (!nb) {
                    if (was_dirty) __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
                    tr_sleep_wakeable_us(m, 10000ull);
                    continue;
                }
                scratch = nb;
                scratch_cap = want_buf_sz;
            }

            int do_overlay = tiles_mode ? cur_tile_baked_cursor : (!m->cfg.disable_cursor_overlay);
            tr_set_xfixes_cursor_hidden(m, do_overlay ? 1 : 0);
            int rc = tr_capture_one(m, cur_x, cur_y, cur_w, cur_h, scratch, want_buf_sz,
                                    do_overlay, tiles_mode && cur_tile_baked_cursor);
            if (rc == 0) {
                int deliver = 1;
                int real_change = explicit_trigger;

                if (!m->have_damage && m->cfg.skip_clean_frames) {
                    uint64_t hval = tr_hash_bgra_sparse(scratch, cur_w, cur_h);
                    int hash_changed = (!m->have_no_damage_hash || hval != m->last_no_damage_hash);
                    m->last_no_damage_hash = hval;
                    m->have_no_damage_hash = 1;
                    if (hash_changed) {
                        real_change = 1;
                        no_damage_hot_frames = 4;
                    } else if (!explicit_trigger && tail_frames_left == 0 && !keepalive_due) {
                        /* F-15 / F-20: unchanged screen without XDamage -> do not encode */
                        deliver = 0;
                        if (no_damage_hot_frames > 0) no_damage_hot_frames--;
                    }
                }

                if (deliver) {
                    last_grab_us = tr_now_us();
                    if (real_change && m->cfg.skip_clean_frames) tail_frames_left = tiles_mode ? 0 : 1;
                    else if (tail_frames_left > 0) tail_frames_left--;

                    if (m->cfg.on_raw_frame) {
                        m->cfg.on_raw_frame(m->cfg.user, scratch, cur_w, cur_h);
                    }
                    pthread_mutex_lock(&m->frame_mu);
                    if (m->active && m->frame_buf && m->frame_buf_sz == want_buf_sz) {
                        memcpy(m->frame_buf, scratch, want_buf_sz);
                        m->frame_pts_us = last_grab_us;
                        m->frame_ready = 1;
                        if (tiles_mode) {
                            if (geom_changed || !m->have_damage || force || want_kf ||
                                m->cap_tile_full || !tr_tile_mask_any(m->cap_tile_mask)) {
                                m->pending_tile_full = 1;
                            } else {
                                tr_tile_mask_or(m->pending_tile_mask, m->cap_tile_mask);
                            }
                            tr_tile_mask_zero(m->cap_tile_mask);
                            m->cap_tile_full = 0;
                        }
                        __atomic_add_fetch(&m->cap_count, 1, __ATOMIC_RELEASE);
                        pthread_cond_signal(&m->frame_cv);
                    }
                    pthread_mutex_unlock(&m->frame_mu);

                    next += eff_frame_us;
                    uint64_t after = tr_now_us();
                    if (next > after) tr_sleep_wakeable_us(m, next - after);
                    else next = after;
                    continue;
                }
            } else {
                if (was_dirty) __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
            }
        }

        /* 4) Static low-power wait: unified poll_ms clipped by keepalive deadline (F-20) */
        int poll_ms = 1000;
        if (!m->have_damage && m->cfg.skip_clean_frames) {
            poll_ms = (no_damage_hot_frames > 0) ? 50 : 250;
        } else if (wmode || (m->cfg.track_cursor_moves && (!tiles_mode || cur_tile_baked_cursor))) {
            poll_ms = 33;
        } else if (eff_keepalive_us > 0) {
            poll_ms = (int)(eff_keepalive_us / 1000ull);
            if (poll_ms < 1) poll_ms = 1;
        }

        if (eff_keepalive_us > 0) {
            uint64_t cur_us = tr_now_us();
            uint64_t rem_ms = 1;
            if (last_grab_us == 0) {
                rem_ms = (eff_keepalive_us + 999ull) / 1000ull;
            } else if (cur_us > last_grab_us) {
                uint64_t elapsed = cur_us - last_grab_us;
                rem_ms = (elapsed < eff_keepalive_us) ? ((eff_keepalive_us - elapsed + 999ull) / 1000ull) : 1ull;
            } else {
                rem_ms = (eff_keepalive_us + 999ull) / 1000ull;
            }
            if ((int)rem_ms < poll_ms) poll_ms = (int)rem_ms;
        }
        if (poll_ms < 1) poll_ms = 1;

        if (XEventsQueued(m->dpy, QueuedAfterFlush) == 0 && !__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
            struct pollfd pfds[2];
            int nfds = 0;
            pfds[nfds].fd = ConnectionNumber(m->dpy);
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
            if (m->wake_efd >= 0) {
                pfds[nfds].fd = m->wake_efd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
            (void)poll(pfds, (nfds_t)nfds, poll_ms);
        }
        next = tr_now_us();
    }

    tr_set_xfixes_cursor_hidden(m, 0);
    free(scratch);
    return NULL;
}

static void tr_cond_timedwait_ms(pthread_cond_t *cv, pthread_mutex_t *mu, int wait_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += wait_ms / 1000;
    ts.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(cv, mu, &ts);
}

static void *tr_encode_thread(void *arg) {
    tr_media *m = (tr_media *)arg;
    pthread_mutex_lock(&m->frame_mu);
    int enc_w = m->cap_w;
    int enc_h = m->cap_h;
    uint64_t last_epoch = m->session_epoch;
    pthread_mutex_unlock(&m->frame_mu);
    int have_enc = (m->enc != NULL || m->vaapi != NULL || m->gst != NULL);
    int vaapi_broken = 0; /* F-03: encode-thread exclusive ownership */
    int gst_broken = 0;   /* encode-thread exclusive ownership */
    int session_fatal = __atomic_load_n(&m->encoder_fatal, __ATOMIC_ACQUIRE);
    uint8_t *enc_scratch = NULL;
    size_t enc_cap = 0;
    int last_tile_w = 0;
    int last_tile_h = 0;
    int have_tile_scratch = 0;

    /* F-05: bounded 150ms resize coalescing timer state */
    int have_pending_reopen = 0;
    int pending_reopen_w = 0;
    int pending_reopen_h = 0;
    uint64_t pending_reopen_pts = 0;
    uint64_t reopen_deadline_us = 0;

    tr_tile_encoder_t tile_enc;
    tr_tile_encoder_init(&tile_enc, 2);

    while (!__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&m->frame_mu);
        while (!__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
            if (!m->active) {
                if (have_enc || enc_scratch || tile_enc.prev_bgra || tile_enc.stage_buf ||
                    have_pending_reopen) {
                    pthread_mutex_unlock(&m->frame_mu);
                    tr_encoder_close(m);
                    have_enc = 0;
                    m->last_reopen_us = 0;
                    have_pending_reopen = 0;
                    tr_tile_encoder_reset(&tile_enc, 1);
                    free(enc_scratch);
                    enc_scratch = NULL;
                    enc_cap = 0;
                    have_tile_scratch = 0;
                    pthread_mutex_lock(&m->frame_mu);
                    continue;
                }
                pthread_cond_wait(&m->frame_cv, &m->frame_mu);
                continue;
            }
            /* F-03: clear vaapi_broken/gst_broken/fatal ONLY after old encoder closed & new epoch seen */
            if (!have_enc && m->session_epoch != last_epoch) {
                last_epoch = m->session_epoch;
                vaapi_broken = 0;
                gst_broken = 0;
                session_fatal = 0;
                __atomic_store_n(&m->encoder_fatal, 0, __ATOMIC_RELEASE);
            }
            if (m->out_mode == TR_MEDIA_OUT_TILES) {
                have_pending_reopen = 0;
                if (m->frame_ready) break;
                if (have_tile_scratch && tr_tile_encoder_needs_settle(&tile_enc, tr_now_us())) break;
                if (have_tile_scratch && tile_enc.has_lossy_tainted) {
                    tr_cond_timedwait_ms(&m->frame_cv, &m->frame_mu, 30);
                    continue;
                }
                pthread_cond_wait(&m->frame_cv, &m->frame_mu);
                continue;
            }
            if (m->frame_ready) break;
            if (have_pending_reopen) {
                uint64_t now_w = tr_now_us();
                if (now_w >= reopen_deadline_us) break;
                int rem_ms = (int)((reopen_deadline_us - now_w + 999ull) / 1000ull);
                if (rem_ms < 1) rem_ms = 1;
                tr_cond_timedwait_ms(&m->frame_cv, &m->frame_mu, rem_ms);
                continue;
            }
            pthread_cond_wait(&m->frame_cv, &m->frame_mu);
        }
        if (__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&m->frame_mu);
            break;
        }

        tr_media_out_mode_t cur_mode = m->out_mode;
        if (cur_mode == TR_MEDIA_OUT_TILES) {
            __atomic_store_n(&m->active_encoder_kind, TR_ENC_KIND_TILES, __ATOMIC_RELEASE);
            /* Backpressure gate BEFORE consuming frame_ready so capture coalesces dirty tiles */
            if (m->cfg.can_send_tiles) {
                pthread_mutex_unlock(&m->frame_mu);
                int want_565_probe = 0;
                uint32_t cap_probe = 0;
                int can_send = m->cfg.can_send_tiles(m->cfg.user, &want_565_probe, &cap_probe);
                pthread_mutex_lock(&m->frame_mu);
                if (!m->active || __atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
                    pthread_mutex_unlock(&m->frame_mu);
                    continue;
                }
                if (!can_send) {
                    tr_cond_timedwait_ms(&m->frame_cv, &m->frame_mu, 4);
                    pthread_mutex_unlock(&m->frame_mu);
                    continue;
                }
            }

            int do_reset = m->tile_reset_req;
            int do_kf = m->tile_force_kf;
            m->tile_reset_req = 0;
            m->tile_force_kf = 0;

            uint64_t snap_mask[TR_TILE_MASK_WORDS];
            int snap_full = m->pending_tile_full;
            memcpy(snap_mask, m->pending_tile_mask, sizeof(snap_mask));

            int copied = 0;
            int w = last_tile_w;
            int h = last_tile_h;
            if (m->frame_ready && m->frame_buf && m->frame_buf_sz > 0) {
                size_t sz = m->frame_buf_sz;
                w = m->cap_w;
                h = m->cap_h;
                if (sz > enc_cap) {
                    uint8_t *nb = (uint8_t *)realloc(enc_scratch, sz);
                    if (nb) {
                        enc_scratch = nb;
                        enc_cap = sz;
                    }
                }
                if (enc_scratch && enc_cap >= sz) {
                    memcpy(enc_scratch, m->frame_buf, sz);
                    copied = 1;
                    last_tile_w = w;
                    last_tile_h = h;
                    have_tile_scratch = 1;
                }
                m->frame_ready = 0;
                tr_tile_mask_zero(m->pending_tile_mask);
                m->pending_tile_full = 0;
            } else if (have_tile_scratch && enc_scratch && last_tile_w > 0 && last_tile_h > 0) {
                copied = 1; /* lossless settle pass on last captured frame */
            }
            pthread_mutex_unlock(&m->frame_mu);

            if (have_enc) {
                tr_encoder_close(m);
                have_enc = 0;
                m->last_reopen_us = 0;
            }
            if (do_reset) {
                tr_tile_encoder_reset(&tile_enc, 0);
            }
            if (!copied || !m->cfg.on_tile_packet) continue;

            int want_565 = 0;
            uint32_t pkt_cap = TR_TILE_DEFAULT_PKT_CAP;
            if (m->cfg.can_send_tiles) {
                (void)m->cfg.can_send_tiles(m->cfg.user, &want_565, &pkt_cap);
            }
            int force_kf = do_kf || __atomic_exchange_n(&m->want_keyframe, 0, __ATOMIC_ACQ_REL);
            tr_tile_encode_opts_t topts;
            memset(&topts, 0, sizeof(topts));
            topts.force_keyframe = force_kf;
            topts.use_rgb565 = want_565;
            topts.pkt_cap = pkt_cap;
            topts.now_us = tr_now_us();
            topts.dirty_mask = (snap_full || force_kf) ? NULL : snap_mask;

            uint64_t uncommitted[TR_TILE_MASK_WORDS];
            tr_tile_mask_zero(uncommitted);
            tr_tile_encode_result_t tres;
            int erc = tr_tile_encoder_encode(&tile_enc, enc_scratch, w, h, w * 4,
                                             &topts, m->cfg.on_tile_packet, m->cfg.user,
                                             uncommitted, &tres);
            if (erc > 0) {
                __atomic_add_fetch(&m->enc_count, 1, __ATOMIC_RELEASE);
            } else if (erc < 0) {
                /* Preserve uncommitted dirty tiles for the next attempt */
                pthread_mutex_lock(&m->frame_mu);
                if (m->active && m->out_mode == TR_MEDIA_OUT_TILES) {
                    if (tr_tile_mask_any(uncommitted)) {
                        tr_tile_mask_or(m->pending_tile_mask, uncommitted);
                    } else {
                        m->pending_tile_full = 1;
                    }
                    m->frame_ready = 1;
                }
                pthread_mutex_unlock(&m->frame_mu);
            }
            continue;
        }

        /* H264 path: snapshot the frame tuple atomically: pixels + geometry travel together */
        int copied = 0;
        int w = pending_reopen_w;
        int h = pending_reopen_h;
        uint64_t pts = pending_reopen_pts;
        if (m->frame_ready) {
            size_t sz = m->frame_buf_sz;
            w = m->cap_w;
            h = m->cap_h;
            pts = m->frame_pts_us;
            if (sz > enc_cap && sz > 0) {
                uint8_t *nb = (uint8_t *)realloc(enc_scratch, sz);
                if (nb) {
                    enc_scratch = nb;
                    enc_cap = sz;
                }
            }
            if (enc_scratch && sz > 0 && enc_cap >= sz && m->frame_buf) {
                memcpy(enc_scratch, m->frame_buf, sz);
                copied = 1;
            }
            m->frame_ready = 0;
        } else if (have_pending_reopen && enc_scratch && pending_reopen_w > 0 && pending_reopen_h > 0) {
            copied = 1; /* F-05: 150ms coalescing timer expired; reopen with latest stashed frame */
        }
        pthread_mutex_unlock(&m->frame_mu);

        if (tile_enc.prev_bgra || tile_enc.stage_buf) {
            tr_tile_encoder_reset(&tile_enc, 1);
            have_tile_scratch = 0;
        }

        if (!copied) continue;
        if (session_fatal) {
            __atomic_add_fetch(&m->dropped_frames, 1, __ATOMIC_RELAXED);
            continue;
        }

        if (!have_enc || w != enc_w || h != enc_h) {
            /* resolution change or lazy open on wake: bounded 150ms coalescing timer (F-05) */
            uint64_t now = tr_now_us();
            if (!have_enc || m->last_reopen_us == 0 || now - m->last_reopen_us >= 150000ull) {
                have_pending_reopen = 0;
                tr_encoder_close(m);
                if (tr_encoder_open(m, w, h, &vaapi_broken, &gst_broken) == 0) {
                    enc_w = w;
                    enc_h = h;
                    have_enc = 1;
                    __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);
                    m->last_reopen_us = now;
                    tr_log(&m->cfg, "encoder opened at %dx%d (%s)",
                           w, h, tr_media_active_encoder_name(m));
                } else {
                    have_enc = 0;
                    if (__atomic_load_n(&m->encoder_fatal, __ATOMIC_ACQUIRE)) {
                        session_fatal = 1;
                    }
                    tr_log(&m->cfg, "encoder open failed at %dx%d", w, h);
                }
            } else {
                /* Stash latest BGRA frame & wake promptly at last_reopen_us + 150ms */
                pending_reopen_w = w;
                pending_reopen_h = h;
                pending_reopen_pts = pts;
                reopen_deadline_us = m->last_reopen_us + 150000ull;
                have_pending_reopen = 1;
                __atomic_add_fetch(&m->dropped_frames, 1, __ATOMIC_RELAXED);
                continue;
            }
        }
        if (have_enc) {
            int erc = tr_encode_bgra(m, enc_scratch, pts, w, h, &vaapi_broken, &gst_broken);
            if (erc < 0) {
                if (__atomic_load_n(&m->encoder_fatal, __ATOMIC_ACQUIRE)) {
                    session_fatal = 1;
                    have_enc = 0;
                }
            }
        }
    }

    tr_tile_encoder_reset(&tile_enc, 1);
    free(enc_scratch);
    return NULL;
}

tr_media *tr_media_create(const tr_media_config *cfg) {
    if (!cfg) return NULL;
    tr_media *m = (tr_media *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->cfg = *cfg;
    pthread_mutex_init(&m->ctrl_mu, NULL);
    pthread_mutex_init(&m->frame_mu, NULL);

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&m->frame_cv, &ca);
    pthread_cond_init(&m->probe_cv, &ca);
    pthread_condattr_destroy(&ca);

    /* F-05: non-blocking close-on-exec eventfd for immediate poll() wakeups */
    m->wake_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (m->wake_efd < 0) {
        m->wake_efd = -1;
        tr_log(&m->cfg, "WARN: eventfd failed (errno=%d); using condvar-only wakeups", errno);
    }

    /* F-04: active is initialized strictly once in tr_media_create so any
     * tr_media_set_active(1) call prior to tr_media_start() is preserved. */
    m->active = cfg->start_paused ? 0 : 1;
    m->session_epoch = m->active ? 1ull : 0ull;
    m->out_mode = (cfg->out_mode == TR_MEDIA_OUT_TILES) ? TR_MEDIA_OUT_TILES : TR_MEDIA_OUT_H264;
    if (cfg->encoder_pref_set) {
        m->encoder_pref = cfg->encoder_pref;
    } else {
        tr_media_encoder_pref_t ep = TR_MEDIA_ENCODER_AUTO;
        const char *env_enc = getenv("TR_MEDIA_ENCODER");
        if (env_enc && env_enc[0] && tr_vaapi_parse_encoder_pref(env_enc, &ep) != 0) {
            tr_log(&m->cfg, "WARN: invalid TR_MEDIA_ENCODER='%s'; defaulting to auto", env_enc);
            ep = TR_MEDIA_ENCODER_AUTO;
        }
        m->encoder_pref = ep;
    }
    __atomic_store_n(&m->active_encoder_kind,
                     m->out_mode == TR_MEDIA_OUT_TILES ? TR_ENC_KIND_TILES : TR_ENC_KIND_X264,
                     __ATOMIC_RELEASE);
    m->tile_fps = cfg->tile_fps > 0 ? cfg->tile_fps : 60;
    m->tile_baked_cursor = cfg->tile_baked_cursor ? 1 : 0;
    m->pending_tile_full = 1;
    m->target_available = 1;
    __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->force_capture, m->active ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&m->stop, 0, __ATOMIC_RELEASE);
    m->want_bitrate_bps = 0;
    m->cur_bitrate_kbps = cfg->bitrate_kbps > 0 ? cfg->bitrate_kbps : 2000;
    m->t0_us = tr_now_us();
    return m;
}

int tr_media_start(tr_media *m) {
    if (!m || m->threads_running) return -1;
    __atomic_store_n(&m->stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);

    /* F-04: Read current m->active without clobbering pre-start set_active() calls */
    pthread_mutex_lock(&m->frame_mu);
    int start_active = m->active;
    if (start_active) {
        __atomic_store_n(&m->force_capture, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&m->frame_mu);

    if (tr_open_display(m, start_active) != 0) {
        tr_log(&m->cfg, "open display failed (%s)", m->cfg.display_name ? m->cfg.display_name : "(null)");
        return -2;
    }
    tr_log(&m->cfg, "capture: display=%s %dx%d dpi=%d shm=%d damage=%d xfixes=%d start_active=%d",
           m->cfg.display_name ? m->cfg.display_name : "(env)", m->cap_w, m->cap_h, m->dpi,
           m->use_shm, m->have_damage, m->have_xfixes, start_active);

    if (start_active) {
        m->frame_buf_sz = (size_t)m->cap_w * (size_t)m->cap_h * 4u;
        m->frame_buf = (uint8_t *)malloc(m->frame_buf_sz);
        if (!m->frame_buf) { tr_close_display(m); return -3; }
        memset(m->frame_buf, 0, m->frame_buf_sz);
        if (m->win_mode) {
            m->mask_buf = (uint8_t *)malloc((size_t)m->cap_w * (size_t)m->cap_h);
        }

        if (m->out_mode == TR_MEDIA_OUT_H264) {
            if (tr_encoder_open(m, m->cap_w, m->cap_h, NULL, NULL) != 0) {
                tr_log(&m->cfg, "H264 encoder open failed");
                free(m->frame_buf); m->frame_buf = NULL; m->frame_buf_sz = 0;
                tr_close_display(m);
                return -4;
            }
            tr_log(&m->cfg, "encoder: %s %dx%d fps=%d kbps=%d threads=%d zerolatency annexb",
                   tr_media_active_encoder_name(m),
                   m->cap_w, m->cap_h, m->cfg.fps > 0 ? m->cfg.fps : 30,
                   m->cur_bitrate_kbps, m->cfg.enc_threads > 0 ? m->cfg.enc_threads : 2);
        } else {
            tr_log(&m->cfg, "encoder: tiles %dx%d fps=%d zlib=L2 (x264 disabled)",
                   m->cap_w, m->cap_h, m->tile_fps > 0 ? m->tile_fps : 60);
        }
    } else {
        m->frame_buf = NULL;
        m->frame_buf_sz = 0;
        tr_log(&m->cfg, "encoder: deferred (start_paused=1, lazy-open on viewer connect)");
    }

    pthread_mutex_lock(&m->frame_mu);
    m->threads_running = 1;
    pthread_mutex_unlock(&m->frame_mu);

    if (pthread_create(&m->cap_thread, NULL, tr_capture_thread, m) != 0) {
        pthread_mutex_lock(&m->frame_mu);
        m->threads_running = 0;
        pthread_mutex_unlock(&m->frame_mu);
        tr_encoder_close(m);
        free(m->frame_buf); m->frame_buf = NULL; m->frame_buf_sz = 0;
        tr_close_display(m);
        return -5;
    }
    if (pthread_create(&m->enc_thread, NULL, tr_encode_thread, m) != 0) {
        pthread_mutex_lock(&m->frame_mu);
        __atomic_store_n(&m->stop, 1, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&m->frame_cv);
        pthread_cond_broadcast(&m->probe_cv);
        pthread_mutex_unlock(&m->frame_mu);
        tr_wake_capture(m);
        pthread_join(m->cap_thread, NULL);
        pthread_mutex_lock(&m->frame_mu);
        m->threads_running = 0;
        pthread_mutex_unlock(&m->frame_mu);
        tr_encoder_close(m);
        free(m->frame_buf); m->frame_buf = NULL; m->frame_buf_sz = 0;
        tr_close_display(m);
        return -6;
    }
    return 0;
}

void tr_media_stop(tr_media *m) {
    if (!m) return;
    pthread_mutex_lock(&m->frame_mu);
    if (!m->threads_running) {
        pthread_mutex_unlock(&m->frame_mu);
        return;
    }
    /* F-25 / F-08: set stop inside frame_mu, broadcast both frame_cv and probe_cv,
     * then write wake_efd outside frame_mu to interrupt poll()/sleep immediately. */
    __atomic_store_n(&m->stop, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&m->frame_cv);
    pthread_cond_broadcast(&m->probe_cv);
    pthread_mutex_unlock(&m->frame_mu);
    tr_wake_capture(m);

    pthread_join(m->cap_thread, NULL);
    pthread_join(m->enc_thread, NULL);

    pthread_mutex_lock(&m->frame_mu);
    m->threads_running = 0;
    pthread_mutex_unlock(&m->frame_mu);

    tr_encoder_close(m);
    if (m->frame_buf) { free(m->frame_buf); m->frame_buf = NULL; }
    m->frame_buf_sz = 0;
    tr_close_display(m);
}

void tr_media_destroy(tr_media *m) {
    if (!m) return;
    tr_media_stop(m);
    if (m->wake_efd >= 0) {
        close(m->wake_efd);
        m->wake_efd = -1;
    }
    pthread_cond_destroy(&m->probe_cv);
    pthread_cond_destroy(&m->frame_cv);
    pthread_mutex_destroy(&m->frame_mu);
    pthread_mutex_destroy(&m->ctrl_mu);
    free(m);
}

void tr_media_set_active(tr_media *m, int active) {
    if (!m) return;
    int want = active ? 1 : 0;
    int changed = 0;
    pthread_mutex_lock(&m->frame_mu);
    if (m->active != want) {
        m->active = want;
        changed = 1;
        if (want) {
            m->session_epoch++; /* F-03: monotonic epoch for encode-thread vaapi reset */
        }
    }
    if (want) {
        __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&m->force_capture, 1, __ATOMIC_RELEASE);
    } else {
        m->frame_ready = 0;
    }
    pthread_cond_broadcast(&m->frame_cv);
    pthread_mutex_unlock(&m->frame_mu);
    tr_wake_capture(m);
    if (changed) tr_log(&m->cfg, "media active=%d", want);
}

int tr_media_is_active(tr_media *m) {
    if (!m) return 0;
    pthread_mutex_lock(&m->frame_mu);
    int a = m->active;
    pthread_mutex_unlock(&m->frame_mu);
    return a;
}

int tr_media_has_damage(tr_media *m) {
    if (!m) return 0;
    return m->have_damage ? 1 : 0;
}

int tr_media_is_cursor_hidden(tr_media *m) {
    return m ? __atomic_load_n(&m->cursor_hidden_atomic, __ATOMIC_ACQUIRE) : 0;
}

void tr_media_notify_cursor_move(tr_media *m) {
    if (!m) return;
    __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->cursor_dirty, 1, __ATOMIC_RELEASE);
    tr_wake_capture(m);
}

void tr_media_request_keyframe(tr_media *m) {
    if (!m) return;
    pthread_mutex_lock(&m->frame_mu);
    __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->force_capture, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&m->frame_cv);
    pthread_mutex_unlock(&m->frame_mu);
    tr_wake_capture(m);
    tr_log(&m->cfg, "request_keyframe");
}

void tr_media_set_target_bitrate(tr_media *m, uint32_t bitrate_bps) {
    if (!m) return;
    int kbps = (int)(bitrate_bps / 1000u);
    if (kbps < 100) kbps = 100;
    pthread_mutex_lock(&m->ctrl_mu);
    m->want_bitrate_bps = bitrate_bps;
    m->cur_bitrate_kbps = kbps;
    pthread_mutex_unlock(&m->ctrl_mu);
}

void tr_media_set_out_mode(tr_media *m, tr_media_out_mode_t mode) {
    if (!m) return;
    tr_media_out_mode_t next = (mode == TR_MEDIA_OUT_TILES) ? TR_MEDIA_OUT_TILES : TR_MEDIA_OUT_H264;
    pthread_mutex_lock(&m->frame_mu);
    if (m->out_mode != next) {
        m->out_mode = next;
        m->tile_reset_req = 1;
        m->tile_force_kf = 1;
        m->pending_tile_full = 1;
        __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&m->force_capture, 1, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&m->frame_cv);
    }
    pthread_mutex_unlock(&m->frame_mu);
    tr_wake_capture(m);
    tr_log(&m->cfg, "media out_mode=%s", next == TR_MEDIA_OUT_TILES ? "tiles" : "h264");
}

tr_media_out_mode_t tr_media_get_out_mode(tr_media *m) {
    if (!m) return TR_MEDIA_OUT_H264;
    pthread_mutex_lock(&m->frame_mu);
    tr_media_out_mode_t mode = m->out_mode;
    pthread_mutex_unlock(&m->frame_mu);
    return mode;
}

void tr_media_reset_tile_session(tr_media *m) {
    if (!m) return;
    pthread_mutex_lock(&m->frame_mu);
    m->tile_reset_req = 1;
    m->tile_force_kf = 1;
    m->pending_tile_full = 1;
    tr_tile_mask_zero(m->pending_tile_mask);
    __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->force_capture, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&m->frame_cv);
    pthread_mutex_unlock(&m->frame_mu);
    tr_wake_capture(m);
}

void tr_media_notify_send_ready(tr_media *m) {
    if (!m) return;
    pthread_mutex_lock(&m->frame_mu);
    pthread_cond_broadcast(&m->frame_cv);
    pthread_mutex_unlock(&m->frame_mu);
}

void tr_media_set_tile_baked_cursor(tr_media *m, int baked) {
    if (!m) return;
    pthread_mutex_lock(&m->frame_mu);
    m->tile_baked_cursor = baked ? 1 : 0;
    pthread_mutex_unlock(&m->frame_mu);
}

void tr_media_set_tile_fps(tr_media *m, int fps) {
    if (!m) return;
    if (fps < 5) fps = 5;
    if (fps > 120) fps = 120;
    pthread_mutex_lock(&m->frame_mu);
    m->tile_fps = fps;
    pthread_mutex_unlock(&m->frame_mu);
}

int tr_media_get_geometry(tr_media *m, int *w, int *h, int *dpi) {
    if (!m) return -1;
    pthread_mutex_lock(&m->frame_mu);
    if (w) *w = m->cap_w;
    if (h) *h = m->cap_h;
    if (dpi) *dpi = m->dpi;
    pthread_mutex_unlock(&m->frame_mu);
    return 0;
}

uint64_t tr_media_frames_captured(tr_media *m) {
    return m ? __atomic_load_n(&m->cap_count, __ATOMIC_ACQUIRE) : 0;
}

uint64_t tr_media_frames_encoded(tr_media *m) {
    return m ? __atomic_load_n(&m->enc_count, __ATOMIC_ACQUIRE) : 0;
}

const char *tr_media_active_encoder_name(const tr_media *m) {
    if (!m) return "x264";
    int kind = __atomic_load_n(&((tr_media *)m)->active_encoder_kind, __ATOMIC_ACQUIRE);
    if (kind == TR_ENC_KIND_VAAPI) return "vaapi";
    if (kind == TR_ENC_KIND_GST) return "gst";
    if (kind == TR_ENC_KIND_TILES) return "tiles";
    return "x264";
}

int tr_media_get_encoder_stats(const tr_media *m, tr_media_encoder_stats *out) {
    if (!m || !out) return -1;
    tr_media *mm = (tr_media *)m;
    memset(out, 0, sizeof(*out));
    out->active_encoder = tr_media_active_encoder_name(m);
    out->encoder_fatal = __atomic_load_n(&mm->encoder_fatal, __ATOMIC_ACQUIRE);
    out->vaapi_fallbacks = __atomic_load_n(&mm->vaapi_fallbacks, __ATOMIC_ACQUIRE);
    out->gst_fallbacks = __atomic_load_n(&mm->gst_fallbacks, __ATOMIC_ACQUIRE);
    out->encoder_errors = __atomic_load_n(&mm->enc_errors, __ATOMIC_ACQUIRE);
    out->dropped_frames = __atomic_load_n(&mm->dropped_frames, __ATOMIC_RELAXED);
    out->last_cap_to_enc_us = __atomic_load_n(&mm->last_cap_to_enc_us, __ATOMIC_RELAXED);
    pthread_mutex_lock(&mm->ctrl_mu);
    snprintf(out->gst_element, sizeof(out->gst_element), "%s", mm->active_gst_elem);
    snprintf(out->last_error, sizeof(out->last_error), "%s", mm->last_enc_err);
    pthread_mutex_unlock(&mm->ctrl_mu);
    return 0;
}

/* ---------- window capture mode API & live paused geometry probe ---------- */

/* Request capture_thread to refresh window geometry on its own Display*.
 * INVARIANT (F-08): Caller MUST NOT hold m->frame_mu on entry!
 * Returns 0 on fresh probe (or when probe is not needed), -2 on ETIMEDOUT. */
static int tr_request_geom_probe(tr_media *m, int timeout_ms, int allow_when_active) {
    if (!m) return -1;
    int eff_ms = (timeout_ms > 0) ? timeout_ms : 50;
    pthread_mutex_lock(&m->frame_mu);
    if (!m->threads_running ||
        __atomic_load_n(&m->stop, __ATOMIC_ACQUIRE) ||
        !m->win_mode ||
        (m->active && !allow_when_active)) {
        pthread_mutex_unlock(&m->frame_mu);
        return 0;
    }
    uint64_t req = ++m->geom_probe_req;
    pthread_cond_broadcast(&m->frame_cv);
    tr_wake_capture(m);

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += eff_ms / 1000;
    ts.tv_nsec += (long)(eff_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    int timed_out = 0;
    while (m->geom_probe_done < req && !__atomic_load_n(&m->stop, __ATOMIC_ACQUIRE)) {
        if (pthread_cond_timedwait(&m->probe_cv, &m->frame_mu, &ts) == ETIMEDOUT) {
            if (m->geom_probe_done < req) timed_out = 1;
            break;
        }
    }
    int ok = (m->geom_probe_done >= req);
    pthread_mutex_unlock(&m->frame_mu);
    return (ok || !timed_out) ? 0 : -2;
}

int tr_media_set_capture_window(tr_media *m, const char *selector) {
    if (!m) return -1;
    Window id = None;
    char title[112];
    int kind = tr_parse_selector(selector, &id, title, sizeof(title));
    if (kind < 0) return -1; /* malformed selector */

    int wmode = 0;
    pthread_mutex_lock(&m->frame_mu);
    if (!selector || !selector[0]) {
        m->win_selector[0] = '\0';
        m->win_mode = 0;
        m->cap_x = 0;
        m->cap_y = 0;
        if (m->desk_w > 0 && m->desk_h > 0) {
            m->cap_w = m->desk_w;
            m->cap_h = m->desk_h;
        }
        m->target_available = 1;
        wmode = 0;
    } else {
        snprintf(m->win_selector, sizeof(m->win_selector), "%s", selector);
        m->win_mode = 1;
        wmode = 1;
    }
    __atomic_store_n(&m->dirty, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->want_keyframe, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->force_capture, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&m->frame_cv);
    pthread_mutex_unlock(&m->frame_mu);

    tr_wake_capture(m);
    if (wmode) {
        (void)tr_request_geom_probe(m, 50, 1);
    }
    tr_log(&m->cfg, "capture mode: %s", wmode ? "window" : "desktop");
    return 0;
}

int tr_media_get_capture_bounds(tr_media *m, int *x, int *y, int *w, int *h) {
    if (!m) return -1;
    (void)tr_request_geom_probe(m, 50, 0);
    pthread_mutex_lock(&m->frame_mu);
    if (x) *x = m->cap_x;
    if (y) *y = m->cap_y;
    if (w) *w = m->cap_w;
    if (h) *h = m->cap_h;
    pthread_mutex_unlock(&m->frame_mu);
    return 0;
}

int tr_media_probe_capture_info(tr_media *m, tr_media_capture_info *info, int timeout_ms) {
    if (!m || !info) return -1;
    int prc = tr_request_geom_probe(m, timeout_ms, 0);
    pthread_mutex_lock(&m->frame_mu);
    info->mode = m->win_mode;
    snprintf(info->target, sizeof(info->target), "%s", m->win_selector);
    info->x = m->cap_x;
    info->y = m->cap_y;
    info->w = m->cap_w;
    info->h = m->cap_h;
    info->target_available = m->win_mode ? m->target_available : 1;
    info->probe_rc = prc;
    pthread_mutex_unlock(&m->frame_mu);
    return prc < 0 ? prc : 0;
}

int tr_media_get_capture_info(tr_media *m, tr_media_capture_info *info) {
    return tr_media_probe_capture_info(m, info, 50);
}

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

static __attribute__((unused)) int tr_uinput_setup_abs(int fd, int code, int minv, int maxv) {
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
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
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
