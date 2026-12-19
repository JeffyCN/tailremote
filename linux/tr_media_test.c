/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media_test.c - headless E2E for tr_media.
 * Starts Xvfb :99, draws a moving synthetic scene, captures+encodes to AnnexB,
 * parses/verifies NALs and timestamps, self-tests XTest pointer injection.
 */
#define _GNU_SOURCE
#include "tr_media.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

static void check(int cond, const char *fmt, ...) {
    va_list ap;
    char msg[512];
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (cond) { g_pass++; printf("OK   %s\n", msg); }
    else { g_fail++; printf("FAIL %s\n", msg); }
}

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000u); }

static pid_t start_xvfb(const char *display, int w, int h) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char geom[64];
        snprintf(geom, sizeof(geom), "%dx%dx24", w, h);
        /* close stdout/stderr to keep test output clean */
        int fd = open("/tmp/opencode/tailremote-linux-B/xvfb.log", O_WRONLY|O_CREAT|O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        execlp("Xvfb", "Xvfb", display, "-screen", "0", geom, "-nolisten", "tcp", (char *)NULL);
        _exit(127);
    }
    return pid;
}

static Display *wait_display(const char *name, int timeout_ms) {
    int tries = timeout_ms / 100;
    for (int i = 0; i < tries; i++) {
        Display *d = XOpenDisplay(name);
        if (d) return d;
        sleep_ms(100);
    }
    return NULL;
}

static void draw_scene(Display *d, Window root, GC gc, int w, int h, int x) {
    /* background */
    XSetForeground(d, gc, 0x202020);
    XFillRectangle(d, root, gc, 0, 0, (unsigned)w, (unsigned)h);
    /* moving red rectangle */
    XSetForeground(d, gc, 0xff4040);
    XFillRectangle(d, root, gc, x, 100, 200, 200);
    /* a static green bar so scene is not empty */
    XSetForeground(d, gc, 0x40ff40);
    XFillRectangle(d, root, gc, 50, 400, 600, 50);
    /* moving blue rectangle (different speed) */
    XSetForeground(d, gc, 0x4040ff);
    XFillRectangle(d, root, gc, (x * 2) % (w - 100), 600, 100, 100);
    XFlush(d);
}

/* ---------- raw capture for "scene moved" evidence ---------- */
static int grab_raw_xshm(Display *d, Window root, int w, int h, uint8_t *out, size_t out_sz) {
    int screen = DefaultScreen(d);
    int use_shm = XShmQueryExtension(d) ? 1 : 0;
    XShmSegmentInfo shm;
    XImage *img = NULL;
    memset(&shm, 0, sizeof(shm));
    if (use_shm) {
        img = XShmCreateImage(d, DefaultVisual(d, screen), (unsigned)DefaultDepth(d, screen),
                              ZPixmap, NULL, &shm, (unsigned)w, (unsigned)h);
        if (img) {
            shm.shmid = shmget(IPC_PRIVATE, (size_t)img->bytes_per_line * (size_t)img->height, IPC_CREAT | 0600);
            if (shm.shmid >= 0) {
                shm.shmaddr = (char *)shmat(shm.shmid, NULL, 0);
                img->data = shm.shmaddr;
                shm.readOnly = False;
                if (shm.shmaddr != (char *)-1 && XShmAttach(d, &shm)) {
                    shmctl(shm.shmid, IPC_RMID, NULL);
                    Status st = XShmGetImage(d, root, img, 0, 0, AllPlanes);
                    if (st) {
                        size_t n = (size_t)img->bytes_per_line * (size_t)img->height;
                        if (n > out_sz) n = out_sz;
                        memcpy(out, img->data, n);
                        XShmDetach(d, &shm);
                        XDestroyImage(img);
                        shmdt(shm.shmaddr);
                        return 0;
                    }
                    XShmDetach(d, &shm);
                    shmdt(shm.shmaddr);
                } else {
                    if (shm.shmaddr != (char *)-1) shmdt(shm.shmaddr);
                    shmctl(shm.shmid, IPC_RMID, NULL);
                }
            }
            XDestroyImage(img);
            img = NULL;
        }
    }
    /* fallback */
    XImage *ni = XGetImage(d, root, 0, 0, (unsigned)w, (unsigned)h, AllPlanes, ZPixmap);
    if (!ni) return -1;
    size_t n = (size_t)ni->bytes_per_line * (size_t)ni->height;
    if (n > out_sz) n = out_sz;
    memcpy(out, ni->data, n);
    XDestroyImage(ni);
    return 0;
}

static int buffers_differ(const uint8_t *a, const uint8_t *b, size_t n) {
    /* sample a few spots for speed */
    size_t step = n / 1000; if (step < 1) step = 1;
    for (size_t i = 0; i < n; i += step) if (a[i] != b[i]) return 1;
    return memcmp(a, b, n) != 0;
}

/* ---------- AnnexB parser ---------- */

typedef struct { const uint8_t *p; size_t len; int type; } Nal;

static size_t sc_len(const uint8_t *p, size_t n) {
    if (n >= 4 && p[0]==0 && p[1]==0 && p[2]==0 && p[3]==1) return 4;
    if (n >= 3 && p[0]==0 && p[1]==0 && p[2]==1) return 3;
    return 0;
}

static int parse_annexb(const uint8_t *buf, size_t len, Nal *out, int max_out) {
    int count = 0;
    size_t i = 0;
    while (i < len) {
        size_t sc = sc_len(buf + i, len - i);
        if (!sc) { i++; continue; }
        size_t start = i + sc;
        size_t end = len;
        for (size_t j = start; j + 2 < len; j++) {
            if (buf[j]==0 && buf[j+1]==0 && (buf[j+2]==1 || (j+3 < len && buf[j+2]==0 && buf[j+3]==1))) { end = j; break; }
        }
        if (count < max_out) {
            out[count].p = buf + start;
            out[count].len = end - start;
            out[count].type = (end > start) ? (buf[start] & 0x1f) : -1;
        }
        count++;
        i = end;
        if (i == start) i++;
    }
    return count;
}

/* ---------- frame collector ---------- */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    /* per-frame record */
    uint32_t pts[4096];
    int is_key[4096];
    int nframes;
    int has_sps;
    int has_pps;
    int first_slice_type; /* 5=IDR,1=nonIDR */
    int saw_non_idr;
    int pts_increasing;
} Collector;

static void collector_init(Collector *c) {
    memset(c, 0, sizeof(*c));
    c->cap = 4 * 1024 * 1024;
    c->buf = (uint8_t *)malloc(c->cap);
    c->len = 0;
    c->pts_increasing = 1;
    c->first_slice_type = -1;
}

static void collector_free(Collector *c) { free(c->buf); c->buf = NULL; }

static void on_frame(void *user, const tr_media_frame *f) {
    Collector *c = (Collector *)user;
    if (!f || !f->data || f->len == 0) return;
    if (c->len + f->len + 64 > c->cap) {
        size_t ncap = c->cap * 2;
        uint8_t *nb = (uint8_t *)realloc(c->buf, ncap);
        if (!nb) return;
        c->buf = nb; c->cap = ncap;
    }
    memcpy(c->buf + c->len, f->data, f->len);
    c->len += f->len;
    if (c->nframes < 4096) {
        if (c->nframes > 0 && f->pts_90khz <= c->pts[c->nframes-1]) c->pts_increasing = 0;
        c->pts[c->nframes] = f->pts_90khz;
        c->is_key[c->nframes] = f->is_keyframe;
        c->nframes++;
    }
    if (f->sps && f->sps_len) c->has_sps = 1;
    if (f->pps && f->pps_len) c->has_pps = 1;
    /* look at slice types */
    Nal nals[32];
    int n = parse_annexb(f->data, f->len, nals, 32);
    for (int i = 0; i < n && i < 32; i++) {
        if (nals[i].type == 5) { if (c->first_slice_type < 0) c->first_slice_type = 5; }
        if (nals[i].type == 1) { c->saw_non_idr = 1; if (c->first_slice_type < 0) c->first_slice_type = 1; }
        if (nals[i].type == 7) c->has_sps = 1;
        if (nals[i].type == 8) c->has_pps = 1;
    }
}

static void on_log(void *user, const char *msg) { (void)user; fprintf(stderr, "[media] %s\n", msg); }

static int ignore_xerr(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

int main(void) {
    const char *display_name = ":99";
    int W = 1920;
    int H = 1080;
    pid_t xvfb_pid = -1;
    int we_started_xvfb = 0;

    /* 1) Start Xvfb :99 */
    Display *probe = XOpenDisplay(display_name);
    if (probe) {
        /* Use existing display's actual size */
        W = DisplayWidth(probe, DefaultScreen(probe));
        H = DisplayHeight(probe, DefaultScreen(probe));
        XCloseDisplay(probe);
        printf("INFO  Xvfb %s already running, using it (%dx%d)\n", display_name, W, H);
    } else {
        xvfb_pid = start_xvfb(display_name, W, H);
        check(xvfb_pid > 0, "start Xvfb %s pid=%d", display_name, (int)xvfb_pid);
        if (xvfb_pid <= 0) {
            printf("MEDIA-E2E: %d/%d\n", g_pass, g_pass + g_fail);
            return 1;
        }
        we_started_xvfb = 1;
    }

    /* 2) Connect drawer */
    Display *draw_dpy = wait_display(display_name, 5000);
    check(draw_dpy != NULL, "connect to Xvfb %s for drawing", display_name);
    if (!draw_dpy) {
        if (we_started_xvfb && xvfb_pid > 0) { kill(xvfb_pid, SIGTERM); waitpid(xvfb_pid, NULL, 0); }
        printf("MEDIA-E2E: %d/%d\n", g_pass, g_pass + g_fail);
        return 1;
    }
    XSetErrorHandler(ignore_xerr);
    int screen = DefaultScreen(draw_dpy);
    Window root = RootWindow(draw_dpy, screen);
    /* if we started it, W/H match; if reused, take actual */
    int actual_w = DisplayWidth(draw_dpy, screen);
    int actual_h = DisplayHeight(draw_dpy, screen);
    if (actual_w > 0 && actual_h > 0) { W = actual_w; H = actual_h; }
    GC gc = XCreateGC(draw_dpy, root, 0, NULL);

    /* 3) Draw initial scene and prove it moves (raw XShm capture evidence) */
    draw_scene(draw_dpy, root, gc, W, H, 50);
    XSync(draw_dpy, False);
    sleep_ms(100);
    size_t raw_sz = (size_t)W * (size_t)H * 4;
    uint8_t *raw_a = (uint8_t *)malloc(raw_sz);
    uint8_t *raw_b = (uint8_t *)malloc(raw_sz);
    if (raw_a) memset(raw_a, 0, raw_sz);
    if (raw_b) memset(raw_b, 0, raw_sz);
    int grab_a = (raw_a && raw_b) ? grab_raw_xshm(draw_dpy, root, W, H, raw_a, raw_sz) : -1;
    draw_scene(draw_dpy, root, gc, W, H, 300);
    XSync(draw_dpy, False);
    sleep_ms(100);
    int grab_b = (raw_a && raw_b) ? grab_raw_xshm(draw_dpy, root, W, H, raw_b, raw_sz) : -1;
    int moved = (grab_a == 0 && grab_b == 0 && buffers_differ(raw_a, raw_b, raw_sz));
    check(moved, "synthetic scene moves (raw frame pixels differ after redraw, grab_a=%d grab_b=%d)", grab_a, grab_b);
    free(raw_a); free(raw_b);

    /* 4) Start media capture+encode */
    Collector col;
    collector_init(&col);

    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = display_name;
    cfg.width = W;
    cfg.height = H;
    cfg.fps = 30;
    cfg.bitrate_kbps = 2000;
    cfg.keyint_sec = 2;
    cfg.on_frame = on_frame;
    cfg.on_log = on_log;
    cfg.user = &col;

    tr_media *m = tr_media_create(&cfg);
    check(m != NULL, "tr_media_create");
    int start_rc = -1;
    if (m) start_rc = tr_media_start(m);
    check(start_rc == 0, "tr_media_start rc=%d", start_rc);

    /* 5) Animate scene for ~2 seconds to produce frames */
    if (start_rc == 0) {
        for (int i = 0; i < 60; i++) {
            int x = 50 + i * 20;
            draw_scene(draw_dpy, root, gc, W, H, x % (W - 220));
            /* also move an XDamage-producing small update */
            XSetForeground(draw_dpy, gc, 0xffffff);
            XFillRectangle(draw_dpy, root, gc, 10 + (i*10) % 500, 10, 20, 20);
            XFlush(draw_dpy);
            sleep_ms(33);
        }
        /* give encoder a moment to flush */
        sleep_ms(200);
    }

    /* collect stats */
    uint64_t cap_n = m ? tr_media_frames_captured(m) : 0;
    uint64_t enc_n = m ? tr_media_frames_encoded(m) : 0;
    int gw=0, gh=0, gdpi=0;
    if (m) tr_media_get_geometry(m, &gw, &gh, &gdpi);
    check(cap_n >= 10, "captured frames >= 10 (got %llu)", (unsigned long long)cap_n);
    check(enc_n >= 10, "encoded frames >= 10 (got %llu)", (unsigned long long)enc_n);
    check(gw == W && gh == H, "geometry reports %dx%d (expected %dx%d)", gw, gh, W, H);
    check(gdpi > 0, "DPI reported > 0 (got %d)", gdpi);

    /* 6) Stop media */
    if (m) { tr_media_stop(m); tr_media_destroy(m); m = NULL; }

    /* 7) Write AnnexB file */
    const char *out_path = "/tmp/opencode/tailremote-linux-B/linux/out.h264";
    FILE *fp = fopen(out_path, "wb");
    if (fp) {
        fwrite(col.buf, 1, col.len, fp);
        fclose(fp);
    }
    check(fp != NULL && col.len > 0, "wrote AnnexB file %s (%zu bytes)", out_path, col.len);

    /* 8) Parse AnnexB and verify */
    Nal nals[8192];
    int nn = parse_annexb(col.buf, col.len, nals, 8192);
    int has_sps = 0, has_pps = 0, has_idr = 0, has_non_idr = 0;
    int first_slice = -1;
    for (int i = 0; i < nn && i < 8192; i++) {
        if (nals[i].type == 7) has_sps = 1;
        if (nals[i].type == 8) has_pps = 1;
        if (nals[i].type == 5) { has_idr = 1; if (first_slice < 0) first_slice = 5; }
        if (nals[i].type == 1) { has_non_idr = 1; if (first_slice < 0) first_slice = 1; }
    }
    check(has_sps, "SPS (NAL type 7) present");
    check(has_pps, "PPS (NAL type 8) present");
    check(has_idr, "IDR slice (NAL type 5) present");
    check(first_slice == 5, "first coded slice is IDR (type=%d)", first_slice);
    check(has_non_idr, "non-IDR P slice (NAL type 1) present after IDR");
    check(col.nframes >= 10, "frame callback count >= 10 (got %d)", col.nframes);
    check(col.pts_increasing, "timestamps (90kHz) monotonically increasing");
    check(col.has_sps && col.has_pps, "callback saw SPS/PPS metadata");

    /* 9) XTest self-test: inject mouse move, query pointer */
    tr_input *xin = tr_input_open_xtest(display_name);
    check(xin != NULL, "XTest open on %s", display_name);
    if (xin) {
        int rx0=-1, ry0=-1, rx1=-1, ry1=-1;
        int q0 = tr_input_xtest_query_pointer(xin, &rx0, &ry0);
        int mv = tr_input_xtest_mouse_move(xin, 333, 444);
        XSync(draw_dpy, False);
        usleep(50000);
        int q1 = tr_input_xtest_query_pointer(xin, &rx1, &ry1);
        check(q0 == 0 && q1 == 0, "XTest query pointer ok (before=%d,%d after=%d,%d)", rx0, ry0, rx1, ry1);
        check(mv == 0, "XTest mouse move returned ok");
        check(rx1 == 333 && ry1 == 444, "XTest pointer moved to (333,444) got (%d,%d)", rx1, ry1);
        tr_input_close(xin);
    }

    /* 10) uinput availability (honest) */
    int uinput_fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (uinput_fd >= 0) {
        close(uinput_fd);
        printf("INFO  /dev/uinput is writable (uinput path available; not end-to-end injected in this test)\n");
        /* try open */
        tr_input *uin = tr_input_open_uinput("tailremote-test");
        if (uin) {
            printf("INFO  uinput device created successfully\n");
            tr_input_uinput_close(uin);
        } else {
            printf("INFO  uinput open/create failed despite writable node\n");
        }
    } else {
        printf("INFO  /dev/uinput not writable (%s) - uinput path NOT VERIFIED (code present)\n", strerror(errno));
    }

    /* 11) ALSA loopback availability (honest) */
    tr_m2_audio_config acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.device = "hw:Loopback,1,0";
    acfg.sample_rate = 48000;
    acfg.channels = 2;
    acfg.frame_samples = 960;
    acfg.on_packet = NULL;
    acfg.user = NULL;
    tr_m2_audio *aud = tr_m2_audio_open(&acfg);
    if (aud) {
        printf("INFO  ALSA loopback hw:Loopback,1,0 opened (audio capture available)\n");
        tr_m2_audio_destroy(aud);
    } else {
        printf("INFO  ALSA loopback hw:Loopback,1,0 unavailable - audio capture NOT VERIFIED (code present, no snd-aloop)\n");
    }

    /* cleanup */
    collector_free(&col);
    XFreeGC(draw_dpy, gc);
    XCloseDisplay(draw_dpy);

    if (we_started_xvfb && xvfb_pid > 0) {
        kill(xvfb_pid, SIGTERM);
        waitpid(xvfb_pid, NULL, 0);
    }

    printf("MEDIA-E2E: %d/%d\n", g_pass, g_pass + g_fail);
    return (g_fail == 0) ? 0 : 1;
}
