/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_capture_bounds_test.c - acceptance harness for window capture bounds.
 *
 * Isolated environment (never touches the live seat or :0):
 *   Xvfb :99 (or next free) + xfwm4 (+compositor) + navy root wallpaper +
 *   green decoy window behind the target position + a real Google Chrome
 *   window placed at exactly (100,100,800,600) showing a solid red page.
 *
 * tr_media runs in window capture mode with the Chrome window as target.
 * The raw capture frame is asserted against independently computed Xlib
 * geometry: dims == client rect inset by _GTK_FRAME_EXTENTS (even-rounded),
 * zero desktop pixels (navy wallpaper / green decoy) inside the frame, no
 * dark CSD-shadow band, edges/corners are window content, bounds follow
 * window move and odd-size resize, target loss never leaks the desktop, and
 * selector NULL still captures the full desktop (legacy behavior).
 *
 * Final line: "tr_capture_bounds_test: n/n"
 */
#define _GNU_SOURCE
#include "tr_media.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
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

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* ---------- constants ---------- */
#define PAGE_R 192
#define PAGE_G 32
#define PAGE_B 32
#define NAVY_R 0
#define NAVY_G 0
#define NAVY_B 128
#define GREEN_R 0
#define GREEN_G 255
#define GREEN_B 0

static int dist2(int r, int g, int b, int tr, int tg, int tb) {
    int dr = r - tr, dg = g - tg, db = b - tb;
    return dr * dr + dg * dg + db * db;
}

/* BGRA pixel at (x,y) of a frame buffer */
static void px_get(const uint8_t *bgra, int w, int x, int y, int *r, int *g, int *b) {
    const uint8_t *p = bgra + ((size_t)y * w + x) * 4;
    *b = p[0]; *g = p[1]; *r = p[2];
}

static int is_redish(const uint8_t *bgra, int w, int x, int y) {
    int r, g, b;
    px_get(bgra, w, x, y, &r, &g, &b);
    return dist2(r, g, b, PAGE_R, PAGE_G, PAGE_B) < 60 * 60;
}
static int is_navish(const uint8_t *bgra, int w, int x, int y) {
    int r, g, b;
    px_get(bgra, w, x, y, &r, &g, &b);
    return dist2(r, g, b, NAVY_R, NAVY_G, NAVY_B) < 50 * 50;
}
static int is_greenish(const uint8_t *bgra, int w, int x, int y) {
    int r, g, b;
    px_get(bgra, w, x, y, &r, &g, &b);
    return dist2(r, g, b, GREEN_R, GREEN_G, GREEN_B) < 80 * 80 || (g > 120 && r < 100 && b < 100);
}
static int is_dark(const uint8_t *bgra, int w, int x, int y) {
    int r, g, b;
    px_get(bgra, w, x, y, &r, &g, &b);
    return r < 40 && g < 40 && b < 40;
}

/* ---------- frame sink (latest raw captured frame) ---------- */
typedef struct {
    pthread_mutex_t mu;
    uint8_t *buf;
    size_t cap;
    int w, h;
    uint64_t seq; /* bumped on every captured raw frame */
} sink_t;

static sink_t g_sink;

static void sink_init(sink_t *s) {
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->mu, NULL);
}

static void on_raw_frame(void *user, const uint8_t *bgra, int w, int h) {
    sink_t *s = (sink_t *)user;
    size_t need = (size_t)w * (size_t)h * 4;
    pthread_mutex_lock(&s->mu);
    if (need > s->cap) {
        free(s->buf);
        s->buf = (uint8_t *)malloc(need);
        s->cap = s->buf ? need : 0;
    }
    if (s->buf) {
        memcpy(s->buf, bgra, need);
        s->w = w;
        s->h = h;
        s->seq++;
    }
    pthread_mutex_unlock(&s->mu);
}

/* Wait until a frame with seq > *seen arrives whose dims satisfy want
 * (want_w/h < 0 = any dims). Copies it into *out (caller frees). */
static int wait_frame(sink_t *s, uint64_t *seen, int want_w, int want_h, int timeout_ms,
                      uint8_t **out, int *ow, int *oh, uint64_t *out_seq) {
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    uint64_t last_seq = *seen;
    for (;;) {
        pthread_mutex_lock(&s->mu);
        if (s->buf && s->seq > last_seq && s->w > 0 && s->h > 0
            && (want_w < 0 || want_w == s->w) && (want_h < 0 || want_h == s->h)) {
            size_t need = (size_t)s->w * (size_t)s->h * 4;
            uint8_t *cp = (uint8_t *)malloc(need);
            if (cp) memcpy(cp, s->buf, need);
            *ow = s->w; *oh = s->h; *out_seq = s->seq;
            pthread_mutex_unlock(&s->mu);
            if (!cp) return -1;
            *out = cp;
            *seen = *out_seq;
            return 0;
        }
        uint64_t seq_now = s->seq;
        pthread_mutex_unlock(&s->mu);
        last_seq = (seq_now > last_seq) ? seq_now : last_seq;
        if (now_ms() >= deadline) return -2;
        sleep_ms(20);
    }
}

static uint64_t sink_seq(sink_t *s) {
    pthread_mutex_lock(&s->mu);
    uint64_t v = s->seq;
    pthread_mutex_unlock(&s->mu);
    return v;
}

/* ---------- environment helpers ---------- */
static pid_t start_xvfb(const char *display, int w, int h) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char geom[64];
        snprintf(geom, sizeof(geom), "%dx%dx24", w, h);
        int fd = open("/tmp/tr_capture_bounds_test.xvfb.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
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

static Window root_window_of(Display *d) { return DefaultRootWindow(d); }

static int get_cardinal4(Display *d, Window w, const char *atom_name, int out[4]) {
    Atom a = XInternAtom(d, atom_name, True);
    if (a == None) return 0;
    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, left = 0;
    unsigned char *data = NULL;
    int ok = 0;
    if (XGetWindowProperty(d, w, a, 0, 4, False, XA_CARDINAL, &type, &fmt, &n, &left, &data) == Success
        && type == XA_CARDINAL && fmt == 32 && n >= 4 && data) {
        long *v = (long *)data;
        out[0] = (int)v[0]; out[1] = (int)v[1]; out[2] = (int)v[2]; out[3] = (int)v[3];
        ok = 1;
    }
    if (data) XFree(data);
    return ok;
}

/* Independent expected capture rect for a client window: absolute client
 * rect inset by _GTK_FRAME_EXTENTS, clamped to the root, even-rounded
 * inward (mirror of the contract, computed with plain Xlib here). */
static int expected_rect(Display *d, Window win, int scr_w, int scr_h,
                         int *ex, int *ey, int *ew, int *eh) {
    XWindowAttributes a;
    if (!XGetWindowAttributes(d, win, &a)) return -1;
    if (a.map_state != IsViewable) return -2;
    int wx = 0, wy = 0;
    Window child = None;
    if (!XTranslateCoordinates(d, win, root_window_of(d), 0, 0, &wx, &wy, &child)) return -1;
    int ww = a.width, wh = a.height;
    int ext[4] = {0, 0, 0, 0};
    get_cardinal4(d, win, "_GTK_FRAME_EXTENTS", ext);
    wx += ext[0];
    wy += ext[2];
    ww -= ext[0] + ext[1];
    wh -= ext[2] + ext[3];
    if (wx < 0) { ww += wx; wx = 0; }
    if (wy < 0) { wh += wy; wy = 0; }
    if (wx + ww > scr_w) ww = scr_w - wx;
    if (wy + wh > scr_h) wh = scr_h - wy;
    ww &= ~1;
    wh &= ~1;
    if (ww < 16 || wh < 16) return -3;
    *ex = wx; *ey = wy; *ew = ww; *eh = wh;
    return 0;
}

/* Largest mapped Google Chrome client window (>= 600px wide). */
static Window find_chrome_window(Display *d) {
    Window root = root_window_of(d);
    Window ret = None;
    Atom list = XInternAtom(d, "_NET_CLIENT_LIST", False);
    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, left = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(d, root, list, 0, 4096, False, XA_WINDOW, &type, &fmt, &n, &left, &data) == Success
        && data) {
        Window *wins = (Window *)data;
        int best_area = 0;
        for (unsigned long i = 0; i < n; i++) {
            XClassHint ch = {NULL, NULL};
            if (!XGetClassHint(d, wins[i], &ch)) continue;
            int is_chrome = (ch.res_class && strstr(ch.res_class, "hrome")) ||
                            (ch.res_name && strstr(ch.res_name, "hrome"));
            if (ch.res_name) XFree(ch.res_name);
            if (ch.res_class) XFree(ch.res_class);
            if (!is_chrome) continue;
            XWindowAttributes a;
            if (!XGetWindowAttributes(d, wins[i], &a)) continue;
            if (a.map_state != IsViewable || a.class != InputOutput) continue;
            if (a.width < 600 || a.height < 400) continue;
            int area = a.width * a.height;
            if (area > best_area) { best_area = area; ret = wins[i]; }
        }
        XFree(data);
    }
    return ret;
}

static int wm_active(Display *d) {
    Window root = root_window_of(d);
    Atom wm = XInternAtom(d, "_NET_SUPPORTING_WM_CHECK", True);
    if (wm != None) {
        Atom type = None;
        int fmt = 0;
        unsigned long n = 0, left = 0;
        unsigned char *data = NULL;
        int ok = 0;
        if (XGetWindowProperty(d, root, wm, 0, 1, False, XA_WINDOW, &type, &fmt, &n, &left, &data) == Success
            && data && n >= 1 && type == XA_WINDOW) {
            ok = 1;
        }
        if (data) XFree(data);
        if (ok) return 1;
    }
    return 0;
}

static int grab_ppm(const char *path, const uint8_t *bgra, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) {
        const uint8_t *row = bgra + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            uint8_t rgb[3] = { row[x*4+2], row[x*4+1], row[x*4+0] };
            if (fwrite(rgb, 1, 3, f) != 3) { fclose(f); return -1; }
        }
    }
    fclose(f);
    return 0;
}

/* Full-frame pixel scan: desktop colors / dark shadow band counts. */
static void scan_frame(const char *tag, const uint8_t *bgra, int w, int h) {
    long navy = 0, green = 0, dark = 0, red = 0;
    long total = (long)w * h;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            if (is_navish(bgra, w, x, y)) navy++;
            else if (is_greenish(bgra, w, x, y)) green++;
            else if (is_dark(bgra, w, x, y)) dark++;
            else if (is_redish(bgra, w, x, y)) red++;
        }
    }
    check(navy == 0, "%s: zero desktop wallpaper pixels (navy=%ld)", tag, navy);
    check(green == 0, "%s: zero decoy-window pixels (green=%ld)", tag, green);
    /* CSD shadow lives in the corner regions only; dark pixels elsewhere are
     * window content (tab strip text/icons) */
    long dark_corners = 0;
    int corner_boxes[4][2] = { {0, 0}, {w - 32, 0}, {0, h - 32}, {w - 32, h - 32} };
    for (int c = 0; c < 4; c++) {
        for (int y = corner_boxes[c][1]; y < corner_boxes[c][1] + 32 && y < h; y++)
            for (int x = corner_boxes[c][0]; x < corner_boxes[c][0] + 32 && x < w; x++)
                if (is_dark(bgra, w, x, y)) dark_corners++;
    }
    check(dark_corners == 0, "%s: no CSD shadow/dark band in corner regions (dark=%ld)", tag, dark_corners);
    check(red * 100 > total * 50, "%s: page content dominates frame (red=%ld of %ld)", tag, red, total);
}

static void check_edges(const char *tag, const uint8_t *bgra, int w, int h) {
    int xs[] = {1, w / 4, w / 2, (3 * w) / 4, w - 2};
    int sides_ok = 1;
    for (int i = 0; i < 5; i++) {
        /* bottom content edge: the red page must reach the frame border */
        if (!is_redish(bgra, w, xs[i], h - 1)) sides_ok = 0;
        if (!is_redish(bgra, w, xs[i], h - 2)) sides_ok = 0;
    }
    int ys[] = { h / 2, (3 * h) / 4 };
    for (int i = 0; i < 2; i++) {
        if (!is_redish(bgra, w, 0, ys[i])) sides_ok = 0; /* left edge */
        if (!is_redish(bgra, w, w - 1, ys[i])) sides_ok = 0; /* right edge */
    }
    check(sides_ok, "%s: left/right/bottom frame edges are window page content (not desktop)", tag);

    /* top edge is Chromium's CSD titlebar: must not be desktop/shadow either */
    int top_ok = 1;
    for (int i = 0; i < 5; i++) {
        int x = xs[i];
        if (is_navish(bgra, w, x, 0) || is_greenish(bgra, w, x, 0) || is_dark(bgra, w, x, 0)) top_ok = 0;
        if (is_navish(bgra, w, x, 1) || is_greenish(bgra, w, x, 1) || is_dark(bgra, w, x, 1)) top_ok = 0;
    }
    check(top_ok, "%s: top frame edge is window titlebar content (no desktop/shadow)", tag);

    /* the 4 frame corners: continuation color = page red (bottom) or
     * titlebar (top); never wallpaper/decoy/black shadow notch */
    int corners_ok = 1;
    struct { int x, y; } pts[4] = { {0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1} };
    for (int i = 0; i < 4; i++) {
        if (is_navish(bgra, w, pts[i].x, pts[i].y) || is_greenish(bgra, w, pts[i].x, pts[i].y) ||
            is_dark(bgra, w, pts[i].x, pts[i].y)) corners_ok = 0;
    }
    check(corners_ok, "%s: frame corners carry window color (rounded-corner/shadow excluded)", tag);
}

static int rect_eq(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh) {
    return ax == bx && ay == by && aw == bw && ah == bh;
}

static void kill_group(pid_t pid) {
    if (pid <= 0) return;
    int r1 = kill(-pid, SIGTERM);
    int r2 = kill(pid, SIGTERM);
    printf("NOTE kill_group(%d): kill(-p)=%d errno=%d kill(p)=%d errno=%d\n", pid, r1, errno, r2, errno);
    for (int i = 0; i < 30; i++) {
        if (waitpid(pid, NULL, WNOHANG) == pid) { printf("NOTE kill_group: reaped %d\n", pid); return; }
        sleep_ms(100);
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, WNOHANG);
    printf("NOTE kill_group: SIGKILL fallback for %d\n", pid);
}

int main(void) {
    const char *evdir = getenv("TR_EVIDENCE_DIR");
    if (!evdir || !evdir[0]) evdir = "/tmp/tr_capture_bounds_evidence";
    mkdir(evdir, 0755);

    /* 1) isolated display: :99, stepping to :100.. if taken */
    char display_name[32];
    const char *env_disp = getenv("TR_TEST_DISPLAY");
    Display *d = NULL;
    pid_t xvfb_pid = -1;
    if (env_disp && env_disp[0]) {
        snprintf(display_name, sizeof(display_name), "%s", env_disp);
        d = XOpenDisplay(display_name);
        if (!d) { fprintf(stderr, "cannot open TR_TEST_DISPLAY=%s\n", display_name); return 2; }
        xvfb_pid = -1; /* external display: never killed */
    } else {
        for (int num = 99; num <= 105; num++) {
            snprintf(display_name, sizeof(display_name), ":%d", num);
            xvfb_pid = start_xvfb(display_name, 1920, 1080);
            d = wait_display(display_name, 5000);
            if (d) break;
            if (xvfb_pid > 0) kill_group(xvfb_pid);
            xvfb_pid = -1;
        }
    }
    check(d != NULL, "isolated Xvfb display ready (%s)", display_name);
    if (!d) { printf("tr_capture_bounds_test: %d/%d\n", g_pass, g_pass + g_fail); return 1; }

    setenv("DISPLAY", display_name, 1);
    setpgid(0, 0); /* own process group for chrome children */

    Window root = root_window_of(d);
    int scr_w = DisplayWidth(d, DefaultScreen(d));
    int scr_h = DisplayHeight(d, DefaultScreen(d));

    /* 2) window manager + compositor (xfwm4), isolated from the live seat */
    pid_t wm_pid = fork();
    if (wm_pid == 0) {
        int fd = open("/tmp/tr_capture_bounds_test.xfwm4.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        execlp("xfwm4", "xfwm4", "--replace", "--compositor=on", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 100 && !wm_active(d); i++) sleep_ms(100);
    check(wm_active(d), "window manager active on %s (xfwm4 manages windows)", display_name);
    sleep_ms(500);
    Atom cm = XInternAtom(d, "_NET_WM_CM_S0", False);
    Window owner = XGetSelectionOwner(d, cm);
    printf("NOTE compositor selection _NET_WM_CM_S0 owner=%s\n", owner != None ? "present" : "none");

    /* 3) navy root wallpaper + green decoy window occupying the target rect
     *    (any overshoot beyond the window's content paints decoy green) */
    XSetWindowAttributes swa;
    swa.background_pixel = 0x000080; /* navy */
    XChangeWindowAttributes(d, root, CWBackPixel, &swa);
    XClearWindow(d, root);
    XFlush(d);

    Window decoy = XCreateSimpleWindow(d, root, 100, 100, 800, 600, 0, 0, 0x00ff00);
    XSetWindowBackground(d, decoy, 0x00ff00);
    XMapWindow(d, decoy);
    XFlush(d);
    sleep_ms(300);

    /* 4) Google Chrome at exactly (100,100,800,600), solid red page */
    char profile[256];
    snprintf(profile, sizeof(profile), "/tmp/tr_capture_bounds_test.chrome-profile.%d", (int)getpid());
    /* sweep stragglers from a timed-out earlier run (a live instance on the
     * same profile makes the new chrome hand off and exit instantly, which
     * would break the target-gone phase) */
    {
        char pat[64];
        snprintf(pat, sizeof(pat), "tr_capture_bounds_test.chrome-profile");
        for (int sweep = 0; sweep < 20; sweep++) {
            char cmd[256];
            snprintf(cmd, sizeof(cmd),
                     "grep -l '%s' /proc/*/cmdline 2>/dev/null | head -20", pat);
            FILE *p = popen(cmd, "r");
            int killed = 0;
            if (p) {
                char line[128];
                while (fgets(line, sizeof(line), p)) {
                    int pid = atoi(line + strlen("/proc/"));
                    if (pid > 1 && pid != (int)getpid()) { kill(pid, SIGKILL); killed++; }
                }
                pclose(p);
            }
            if (!killed) break;
            sleep_ms(500);
        }
    }
    pid_t chrome_pid = fork();
    if (chrome_pid == 0) {
        setpgid(0, 0);
        int fd = open("/tmp/tr_capture_bounds_test.chrome.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        char udd_arg[320];
        snprintf(udd_arg, sizeof(udd_arg), "--user-data-dir=%s", profile);
        execlp("google-chrome", "google-chrome", "--no-sandbox",
               udd_arg,
               "--ozone-platform=x11", "--no-first-run", "--no-default-browser-check",
               "--disable-session-crashed-bubble",
               "--window-position=100,100", "--window-size=800,600",
               "data:text/html,<body style='background:%23c02020;margin:0'></body>", (char *)NULL);
        _exit(127);
    }
    Window chrome = None;
    for (int i = 0; i < 300 && chrome == None; i++) {
        chrome = find_chrome_window(d);
        if (chrome == None) sleep_ms(100);
    }
    check(chrome != None, "Google Chrome window mapped on %s", display_name);
    if (chrome == None) goto cleanup;
    printf("NOTE chrome window id=0x%lx\n", (unsigned long)chrome);

    /* pin the window to exactly (100,100,800,600) per the task book */
    XMoveResizeWindow(d, chrome, 100, 100, 800, 600);
    XFlush(d);
    sleep_ms(600);
    {
        XWindowAttributes a;
        XGetWindowAttributes(d, chrome, &a);
        int ax = 0, ay = 0, cx = 0, cy = 0;
        Window ch = None;
        XTranslateCoordinates(d, chrome, root, 0, 0, &ax, &ay, &ch);
        check(a.width == 800 && a.height == 600 && ax == 100 && ay == 100,
              "Chrome client window pinned at (100,100,800,600) (got %dx%d%+d%+d)", a.width, a.height, ax, ay);
    }

    int ex = 0, ey = 0, ew = 0, eh = 0;
    for (int i = 0; i < 50; i++) {
        if (expected_rect(d, chrome, scr_w, scr_h, &ex, &ey, &ew, &eh) == 0) {
            int ex2 = 0, ey2 = 0, ew2 = 0, eh2 = 0;
            sleep_ms(150);
            if (expected_rect(d, chrome, scr_w, scr_h, &ex2, &ey2, &ew2, &eh2) == 0 &&
                rect_eq(ex, ey, ew, eh, ex2, ey2, ew2, eh2)) { ex = ex2; ey = ey2; ew = ew2; eh = eh2; break; }
        }
        sleep_ms(100);
    }
    printf("NOTE expected content rect x=%d y=%d w=%d h=%d\n", ex, ey, ew, eh);

    /* 5) tr_media in window capture mode targeting that window id */
    sink_init(&g_sink);
    tr_media_config mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.display_name = display_name;
    mcfg.fps = 30;
    mcfg.bitrate_kbps = 2000;
    mcfg.keyint_sec = 2;
    /* owner-facing selector: title substring (covers _NET_WM_NAME fallback;
     * the fixed-id selector path is exercised by the live-service smoke) */
    mcfg.capture_window = "title:Google Chrome";
    mcfg.on_raw_frame = on_raw_frame;
    mcfg.user = &g_sink;
    tr_media *media = tr_media_create(&mcfg);
    check(media != NULL, "tr_media_create with capture_window=title:Google Chrome");
    if (!media) goto cleanup;
    int sstart = tr_media_start(media);
    check(sstart == 0, "tr_media_start ok (rc=%d)", sstart);
    if (sstart != 0) { tr_media_destroy(media); goto cleanup; }

    /* wait for first frame at expected dims */
    uint64_t seen = 0;
    uint8_t *fr = NULL;
    int fw = 0, fh = 0;
    uint64_t fseq = 0;
    int rc = wait_frame(&g_sink, &seen, ew, eh, 8000, &fr, &fw, &fh, &fseq);
    check(rc == 0, "initial frame arrives at exact window content bounds %dx%d (got %dx%d rc=%d)", ew, eh, fw, fh, rc);
    for (int i = 0; rc != 0 && i < 40; i++) { /* dims may settle one tick later */
        rc = wait_frame(&g_sink, &seen, ew, eh, 500, &fr, &fw, &fh, &fseq);
    }
    if (rc != 0) goto media_cleanup;
    check(fw == ew && fh == eh, "frame dims == expected content bounds (%dx%d vs %dx%d)", fw, fh, ew, eh);

    int bx = 0, by = 0, bw = 0, bh = 0;
    tr_media_get_capture_bounds(media, &bx, &by, &bw, &bh);
    check(rect_eq(bx, by, bw, bh, ex, ey, ew, eh), "capture bounds == expected rect (%d,%d %dx%d vs %d,%d %dx%d)",
          bx, by, bw, bh, ex, ey, ew, eh);

    scan_frame("initial", fr, fw, fh);
    check_edges("initial", fr, fw, fh);
    char ppath[512];
    snprintf(ppath, sizeof(ppath), "%s/frame-initial.ppm", evdir);
    check(grab_ppm(ppath, fr, fw, fh) == 0, "evidence dump %s", ppath);
    free(fr); fr = NULL;

    /* 6) window drag: move to (200,150); frame must follow; the decoy at
     *    the OLD rect is now uncovered on the desktop and must NOT appear */
    XMoveWindow(d, chrome, 200, 150);
    XFlush(d);
    sleep_ms(800);
    int mx = 0, my = 0, mw = 0, mh = 0;
    for (int i = 0; i < 50; i++) {
        if (expected_rect(d, chrome, scr_w, scr_h, &mx, &my, &mw, &mh) == 0 &&
            mx == 200 + (ex - 100) && my == 150 + (ey - 100)) break;
        sleep_ms(100);
    }
    rc = wait_frame(&g_sink, &seen, mw, mh, 5000, &fr, &fw, &fh, &fseq);
    for (int i = 0; rc != 0 && i < 40; i++) rc = wait_frame(&g_sink, &seen, mw, mh, 500, &fr, &fw, &fh, &fseq);
    check(rc == 0, "after drag: frame follows to new bounds %dx%d%+d%+d (rc=%d got %dx%d)", mw, mh, mx, my, rc, fw, fh);
    if (rc != 0) goto media_cleanup;
    tr_media_get_capture_bounds(media, &bx, &by, &bw, &bh);
    check(rect_eq(bx, by, bw, bh, mx, my, mw, mh), "after drag: capture bounds == new rect (%d,%d %dx%d vs %d,%d %dx%d)",
          bx, by, bw, bh, mx, my, mw, mh);
    check(bx == 200 + (ex - 100) && by == 150 + (ey - 100), "after drag: bounds moved by drag delta (+100,+50)");
    scan_frame("moved", fr, fw, fh);
    check_edges("moved", fr, fw, fh);
    snprintf(ppath, sizeof(ppath), "%s/frame-moved.ppm", evdir);
    check(grab_ppm(ppath, fr, fw, fh) == 0, "evidence dump %s", ppath);
    free(fr); fr = NULL;

    /* 7) resize with odd dimensions: 701x503 -> even-rounded content bounds */
    XResizeWindow(d, chrome, 701, 503);
    XFlush(d);
    sleep_ms(800);
    int rx = 0, ry = 0, rw = 0, rh = 0;
    for (int i = 0; i < 50; i++) {
        if (expected_rect(d, chrome, scr_w, scr_h, &rx, &ry, &rw, &rh) == 0) {
            int rx2 = 0, ry2 = 0, rw2 = 0, rh2 = 0;
            sleep_ms(150);
            if (expected_rect(d, chrome, scr_w, scr_h, &rx2, &ry2, &rw2, &rh2) == 0 &&
                rect_eq(rx, ry, rw, rh, rx2, ry2, rw2, rh2)) break;
        }
        sleep_ms(100);
    }
    check((rw & 1) == 0 && (rh & 1) == 0, "odd 701x503 resize -> even-rounded capture dims %dx%d", rw, rh);
    rc = wait_frame(&g_sink, &seen, rw, rh, 5000, &fr, &fw, &fh, &fseq);
    for (int i = 0; rc != 0 && i < 60; i++) rc = wait_frame(&g_sink, &seen, rw, rh, 500, &fr, &fw, &fh, &fseq);
    check(rc == 0 && fw == rw && fh == rh, "after resize: frame dims follow to %dx%d (got %dx%d rc=%d)", rw, rh, fw, fh, rc);
    if (rc == 0) {
        free(fr);
        /* pixel checks run on a settled frame: Chromium re-renders its CSD
         * corners asynchronously right after a resize, and the very first
         * frame can carry its own transient dark-corner pixels */
        sleep_ms(500);
        rc = wait_frame(&g_sink, &seen, rw, rh, 2000, &fr, &fw, &fh, &fseq);
        tr_media_get_capture_bounds(media, &bx, &by, &bw, &bh);
        check(rect_eq(bx, by, bw, bh, rx, ry, rw, rh), "after resize: capture bounds == expected rect (%d,%d %dx%d vs %d,%d %dx%d)",
              bx, by, bw, bh, rx, ry, rw, rh);
        scan_frame("resized", fr, fw, fh);
        check_edges("resized", fr, fw, fh);
        snprintf(ppath, sizeof(ppath), "%s/frame-resized.ppm", evdir);
        check(grab_ppm(ppath, fr, fw, fh) == 0, "evidence dump %s", ppath);
        free(fr); fr = NULL;
    }

    /* 10) "active" selector: activate the chrome window via the EWMH
     *     _NET_ACTIVE_WINDOW client message (XSetInputFocus alone does not
     *     change the window manager's active window) */
    check(tr_media_set_capture_window(media, "active") == 0, "switch to active-window capture mode");
    {
        Atom naw = XInternAtom(d, "_NET_ACTIVE_WINDOW", False);
        XEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.xclient.type = ClientMessage;
        ev.xclient.window = chrome;
        ev.xclient.message_type = naw;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = 1; /* source: application */
        ev.xclient.data.l[1] = 0; /* timestamp */
        ev.xclient.data.l[2] = 0; /* requestor's currently active window */
        XSendEvent(d, root_window_of(d), False,
                   SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        XFlush(d);
    }
    sleep_ms(800);
    int ax = 0, ay = 0, aw = 0, ah = 0;
    for (int i = 0; i < 50; i++) {
        if (expected_rect(d, chrome, scr_w, scr_h, &ax, &ay, &aw, &ah) == 0) break;
        sleep_ms(100);
    }
    rc = wait_frame(&g_sink, &seen, aw, ah, 5000, &fr, &fw, &fh, &fseq);
    for (int i = 0; rc != 0 && i < 40; i++) rc = wait_frame(&g_sink, &seen, aw, ah, 500, &fr, &fw, &fh, &fseq);
    check(rc == 0 && fw == aw && fh == ah, "active mode: frame follows focused window %dx%d (got %dx%d rc=%d)", aw, ah, fw, fh, rc);
    if (rc == 0) {
        long green2 = 0;
        for (int y = 0; y < fh; y += 4)
            for (int x = 0; x < fw; x += 4)
                if (is_greenish(fr, fw, x, y)) green2++;
        check(green2 == 0, "active mode: zero decoy pixels (green=%ld)", green2);
        free(fr); fr = NULL;
    }
    /* restore explicit window target before the desktop regression */
    check(tr_media_set_capture_window(media, "title:Google Chrome") == 0, "switch back to title selector");
    sleep_ms(400);

    /* 8) target loss (chrome closes): window mode must hold the last frame
     *    and never flash the full desktop */
    printf("NOTE target-gone: chrome_pid=%d\n", chrome_pid);
    kill_group(chrome_pid);
    chrome_pid = -1;
    for (int i = 0; i < 100 && find_chrome_window(d) != None; i++) sleep_ms(100);
    check(find_chrome_window(d) == None, "target gone: chrome window unmapped from %s", display_name);
    sleep_ms(500);
    {
        uint64_t s0 = sink_seq(&g_sink);
        sleep_ms(800);
        uint64_t s1 = sink_seq(&g_sink);
        check(s1 == s0, "target gone: capture holds (no desktop flash frames, seq %llu -> %llu)",
              (unsigned long long)s0, (unsigned long long)s1);
        tr_media_get_capture_bounds(media, &bx, &by, &bw, &bh);
        check(bw == rw && bh == rh, "target gone: bounds stay at last window rect %dx%d (not full desktop %dx%d)", bw, bh, scr_w, scr_h);
    }

    /* 9) legacy desktop mode regression: selector NULL captures full screen
     *    (root navy wallpaper + decoy green both visible again) */
    check(tr_media_set_capture_window(media, NULL) == 0, "switch back to desktop capture mode");
    rc = wait_frame(&g_sink, &seen, scr_w, scr_h, 5000, &fr, &fw, &fh, &fseq);
    for (int i = 0; rc != 0 && i < 60; i++) rc = wait_frame(&g_sink, &seen, scr_w, scr_h, 500, &fr, &fw, &fh, &fseq);
    check(rc == 0 && fw == scr_w && fh == scr_h, "desktop mode: frame dims == full screen %dx%d (got %dx%d rc=%d)",
          scr_w, scr_h, fw, fh, rc);
    if (rc == 0) {
        long navy = 0, green = 0;
        for (int y = 0; y < fh; y += 4) {
            for (int x = 0; x < fw; x += 4) {
                if (is_navish(fr, fw, x, y)) navy++;
                else if (is_greenish(fr, fw, x, y)) green++;
            }
        }
        check(green > 100, "desktop mode: desktop content visible (decoy=%ld samples, legacy behavior)", green);
        snprintf(ppath, sizeof(ppath), "%s/frame-desktop.ppm", evdir);
        grab_ppm(ppath, fr, fw, fh);
        free(fr); fr = NULL;
    }


media_cleanup:
    tr_media_stop(media);
    tr_media_destroy(media);

cleanup:
    if (chrome_pid > 0) kill_group(chrome_pid);
    if (wm_pid > 0) kill_group(wm_pid);
    XDestroyWindow(d, decoy);
    XCloseDisplay(d);
    if (xvfb_pid > 0) kill_group(xvfb_pid);
    pthread_mutex_destroy(&g_sink.mu);
    free(g_sink.buf);

    int total = g_pass + g_fail;
    printf("tr_capture_bounds_test: %d/%d\n", g_pass, total);
    return g_fail == 0 ? 0 : 1;
}
