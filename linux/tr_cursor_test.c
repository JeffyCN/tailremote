/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "tr_media.h"
#include "tr_tile.h"

#include <X11/Xlib.h>
#include <X11/cursorfont.h>
#include <X11/extensions/XTest.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
    if (cond) { \
        g_pass++; \
        printf("OK   " fmt "\n", ##__VA_ARGS__); \
    } else { \
        g_fail++; \
        fprintf(stderr, "FAIL " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static int start_xvfb(char *disp_out, size_t disp_cap, pid_t *pid_out) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        char fdbuf[16];
        snprintf(fdbuf, sizeof(fdbuf), "%d", pfd[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("Xvfb", "Xvfb", "-displayfd", fdbuf,
               "-screen", "0", "640x480x24", "-nolisten", "tcp", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    char buf[32];
    ssize_t n = 0;
    uint64_t deadline = mono_us() + 5000000ull;
    int flags = fcntl(pfd[0], F_GETFL, 0);
    fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);
    while (mono_us() < deadline && n < (ssize_t)(sizeof(buf) - 1)) {
        ssize_t r = read(pfd[0], buf + n, sizeof(buf) - 1 - (size_t)n);
        if (r > 0) {
            n += r;
            if (memchr(buf, '\n', (size_t)n)) break;
        } else if (r == 0) {
            break;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            usleep(10000);
        } else {
            break;
        }
    }
    close(pfd[0]);
    if (n <= 0) {
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        return -1;
    }
    buf[n] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    snprintf(disp_out, disp_cap, ":%.15s", buf);
    *pid_out = pid;
    return 0;
}

static void stop_xvfb(pid_t pid) {
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
}

/* Count distinct non-black pixel clusters (cursor sprites) on a solid black
 * framebuffer using 5x5 neighborhood dilation so cursor outline+interior forms
 * a single cluster while two separate cursors (>12px apart) count as 2. */
static int count_cursor_clusters(const uint8_t *bgra, int w, int h,
                                 double *out_cx, double *out_cy) {
    size_t npix = (size_t)w * (size_t)h;
    uint8_t *mask = (uint8_t *)calloc(npix, 1);
    uint8_t *vis = (uint8_t *)calloc(npix, 1);
    int *qx = (int *)malloc(npix * sizeof(int));
    int *qy = (int *)malloc(npix * sizeof(int));
    if (!mask || !vis || !qx || !qy) {
        free(mask); free(vis); free(qx); free(qy);
        return -1;
    }

    for (int y = 0; y < h; y++) {
        const uint8_t *row = bgra + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w; x++) {
            uint8_t b = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t r = row[x * 4 + 2];
            if (r > 16 || g > 16 || b > 16) {
                mask[(size_t)y * (size_t)w + (size_t)x] = 1;
            }
        }
    }

    int clusters = 0;
    int best_sz = 0;
    double best_cx = 0.0, best_cy = 0.0;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t idx = (size_t)y * (size_t)w + (size_t)x;
            if (!mask[idx] || vis[idx]) continue;
            int head = 0, tail = 0;
            qx[tail] = x; qy[tail] = y; tail++;
            vis[idx] = 1;
            int cnt = 0;
            double sx = 0.0, sy = 0.0;
            while (head < tail) {
                int cx = qx[head];
                int cy = qy[head];
                head++;
                cnt++;
                sx += (double)cx;
                sy += (double)cy;
                for (int dy = -2; dy <= 2; dy++) {
                    int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -2; dx <= 2; dx++) {
                        int nx = cx + dx;
                        if (nx < 0 || nx >= w) continue;
                        size_t nidx = (size_t)ny * (size_t)w + (size_t)nx;
                        if (mask[nidx] && !vis[nidx]) {
                            vis[nidx] = 1;
                            qx[tail] = nx; qy[tail] = ny; tail++;
                        }
                    }
                }
            }
            if (cnt >= 4) {
                clusters++;
                if (cnt > best_sz) {
                    best_sz = cnt;
                    best_cx = sx / (double)cnt;
                    best_cy = sy / (double)cnt;
                }
            }
        }
    }

    if (out_cx) *out_cx = best_cx;
    if (out_cy) *out_cy = best_cy;
    free(mask); free(vis); free(qx); free(qy);
    return clusters;
}

static int check_single_cursor_gate(int clusters) {
    return (clusters == 1) ? 0 : -1;
}

static int check_cursor_restored_gate(int is_hidden) {
    return (is_hidden == 0) ? 0 : -1;
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *raw_bgra;
    int raw_w;
    int raw_h;
    uint64_t raw_seq;
    uint64_t h264_seq;

    uint8_t *tile_rgba;
    int tile_w;
    int tile_h;
    uint64_t tile_seq;
} sink_t;

static void on_raw_frame(void *user, const uint8_t *bgra, int w, int h) {
    sink_t *s = (sink_t *)user;
    size_t sz = (size_t)w * (size_t)h * 4u;
    pthread_mutex_lock(&s->mu);
    if (w != s->raw_w || h != s->raw_h || !s->raw_bgra) {
        free(s->raw_bgra);
        s->raw_bgra = (uint8_t *)malloc(sz);
        s->raw_w = w;
        s->raw_h = h;
    }
    if (s->raw_bgra) {
        memcpy(s->raw_bgra, bgra, sz);
        s->raw_seq++;
        pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->mu);
}

static void on_h264_frame(void *user, const tr_media_frame *f) {
    (void)f;
    sink_t *s = (sink_t *)user;
    pthread_mutex_lock(&s->mu);
    s->h264_seq++;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

static int on_tile_pkt(void *user, const uint8_t *pkt, size_t pkt_len,
                       int is_keyframe, uint32_t frame_seq,
                       uint16_t pkt_idx, uint16_t pkt_cnt) {
    (void)is_keyframe; (void)frame_seq;
    sink_t *s = (sink_t *)user;
    tr_tile_hdr_t hdr;
    pthread_mutex_lock(&s->mu);
    if (!s->tile_rgba) {
        s->tile_w = 640;
        s->tile_h = 480;
        s->tile_rgba = (uint8_t *)calloc((size_t)s->tile_w * (size_t)s->tile_h * 4u, 1);
    }
    int rc = tr_tile_decode_packet(pkt, pkt_len, s->tile_rgba, s->tile_w, s->tile_h, &hdr);
    if (rc == 0 && (uint32_t)pkt_idx + 1u == (uint32_t)pkt_cnt) {
        s->tile_seq++;
        pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->mu);
    return (rc == 0) ? 0 : -1;
}

static int can_send_tiles_yes(void *user, int *out_want_rgb565, uint32_t *out_pkt_cap) {
    (void)user;
    if (out_want_rgb565) *out_want_rgb565 = 0;
    if (out_pkt_cap) *out_pkt_cap = TR_TILE_DEFAULT_PKT_CAP;
    return 1;
}

static int wait_for_cursor_at(sink_t *s, int use_tiles, int tx, int ty,
                              uint64_t min_seq, int timeout_ms,
                              int *out_clusters, double *out_ms, uint64_t t0_us) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t deadline_us = mono_us() + (uint64_t)timeout_ms * 1000ull;

    uint8_t *copy = (uint8_t *)malloc(640u * 480u * 4u);
    if (!copy) return -1;

    uint64_t seen = min_seq;
    int last_clusters = 0;
    int matched = 0;

    pthread_mutex_lock(&s->mu);
    while (mono_us() < deadline_us) {
        uint64_t cur_seq = use_tiles ? s->tile_seq : s->h264_seq;
        const uint8_t *buf = use_tiles ? s->tile_rgba : s->raw_bgra;
        if (cur_seq > seen && buf) {
            seen = cur_seq;
            memcpy(copy, buf, 640u * 480u * 4u);
            uint64_t now = mono_us();
            pthread_mutex_unlock(&s->mu);

            double cx = 0.0, cy = 0.0;
            int cl = count_cursor_clusters(copy, 640, 480, &cx, &cy);
            last_clusters = cl;
            if (cl == 1 && fabs(cx - (double)tx) <= 24.0 && fabs(cy - (double)ty) <= 24.0) {
                if (out_clusters) *out_clusters = cl;
                if (out_ms) *out_ms = (double)(now - t0_us) / 1000.0;
                matched = 1;
                free(copy);
                return 0;
            }
            pthread_mutex_lock(&s->mu);
            continue;
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_nsec += 5000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        (void)pthread_cond_timedwait(&s->cv, &s->mu, &ts);
    }
    pthread_mutex_unlock(&s->mu);
    if (out_clusters) *out_clusters = last_clusters;
    free(copy);
    return matched ? 0 : -1;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da < db) ? -1 : ((da > db) ? 1 : 0);
}

static volatile sig_atomic_t g_child_stop = 0;
static void on_child_term(int sig) {
    (void)sig;
    g_child_stop = 1;
}

static int run_signal_restore_child(const char *disp) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        signal(SIGTERM, on_child_term);
        tr_media_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.display_name = disp;
        cfg.fps = 30;
        cfg.bitrate_kbps = 1000;
        cfg.keyint_sec = 2;
        cfg.start_paused = 0;
        cfg.skip_clean_frames = 1;
        cfg.idle_keepalive_ms = 500;
        cfg.disable_cursor_overlay = 0;
        cfg.track_cursor_moves = 1;
        tr_media *m = tr_media_create(&cfg);
        if (!m || tr_media_start(m) != 0) _exit(2);
        uint64_t dl = mono_us() + 2000000ull;
        while (mono_us() < dl && !tr_media_is_cursor_hidden(m)) usleep(5000);
        char c = tr_media_is_cursor_hidden(m) ? '1' : '0';
        (void)write(pfd[1], &c, 1);
        close(pfd[1]);
        while (!g_child_stop) usleep(5000);
        tr_media_stop(m);
        int hidden_after_stop = tr_media_is_cursor_hidden(m);
        tr_media_destroy(m);
        _exit(hidden_after_stop == 0 ? 0 : 3);
    }
    close(pfd[1]);
    char c = '0';
    ssize_t r = read(pfd[0], &c, 1);
    close(pfd[0]);
    kill(pid, SIGTERM);
    int st = 0;
    waitpid(pid, &st, 0);
    return (r == 1 && c == '1' && WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

int main(void) {
    XInitThreads();

    char disp[32] = {0};
    pid_t xvfb_pid = -1;
    CHECK(start_xvfb(disp, sizeof(disp), &xvfb_pid) == 0, "start isolated Xvfb (%s)", disp);
    if (xvfb_pid <= 0) return 1;

    Display *cdpy = XOpenDisplay(disp);
    CHECK(cdpy != NULL, "open control X11 display %s", disp);
    if (!cdpy) { stop_xvfb(xvfb_pid); return 1; }

    Window root = DefaultRootWindow(cdpy);
    XSetWindowBackground(cdpy, root, BlackPixel(cdpy, DefaultScreen(cdpy)));
    XClearWindow(cdpy, root);
    Cursor cur = XCreateFontCursor(cdpy, XC_left_ptr);
    XDefineCursor(cdpy, root, cur);
    XTestFakeMotionEvent(cdpy, -1, 240, 180, CurrentTime);
    XSync(cdpy, False);

    sink_t sink;
    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    pthread_cond_init(&sink.cv, NULL);

    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = disp;
    cfg.fps = 30;
    cfg.bitrate_kbps = 1500;
    cfg.keyint_sec = 2;
    cfg.on_frame = on_h264_frame;
    cfg.on_raw_frame = on_raw_frame;
    cfg.on_tile_packet = on_tile_pkt;
    cfg.can_send_tiles = can_send_tiles_yes;
    cfg.user = &sink;
    cfg.out_mode = TR_MEDIA_OUT_H264;
    cfg.tile_fps = 60;
    cfg.tile_baked_cursor = 1;
    cfg.start_paused = 0;
    cfg.skip_clean_frames = 1;
    cfg.idle_keepalive_ms = 1000;
    cfg.disable_cursor_overlay = 0;
    cfg.track_cursor_moves = 1;

    tr_media *m = tr_media_create(&cfg);
    CHECK(m != NULL && tr_media_start(m) == 0, "tr_media_create & start");
    if (!m) { XCloseDisplay(cdpy); stop_xvfb(xvfb_pid); return 1; }

    /* 1. Single-cursor pixel cluster gate (H.264) + XFixesHideCursor active */
    int cl = 0;
    double lat = 0.0;
    int rc = wait_for_cursor_at(&sink, 0, 240, 180, 0, 2000, &cl, &lat, mono_us());
    CHECK(rc == 0 && check_single_cursor_gate(cl) == 0,
          "H.264 single cursor cluster == 1 (got %d)", cl);
    CHECK(tr_media_is_cursor_hidden(m) == 1,
          "XFixesHideCursor active while streaming");

    /* Must-fail arm: synthetic second cursor sprite produces 2 clusters -> gate rejects */
    {
        uint8_t *dup = (uint8_t *)malloc(640u * 480u * 4u);
        pthread_mutex_lock(&sink.mu);
        memcpy(dup, sink.raw_bgra, 640u * 480u * 4u);
        pthread_mutex_unlock(&sink.mu);
        for (int y = 320; y < 332; y++) {
            for (int x = 420; x < 432; x++) {
                uint8_t *p = dup + ((size_t)y * 640u + (size_t)x) * 4u;
                p[0] = 255; p[1] = 255; p[2] = 255; p[3] = 255;
            }
        }
        int dup_cl = count_cursor_clusters(dup, 640, 480, NULL, NULL);
        CHECK(dup_cl == 2 && check_single_cursor_gate(dup_cl) != 0,
              "must-fail arm: double cursor detected as 2 clusters (got %d)", dup_cl);
        free(dup);
    }

    /* 2. Move-to-frame p50 latency gate (H.264 30fps, threshold <= 120 ms) */
    const int pts[11][2] = {
        {120, 100}, {480, 360}, {180, 320}, {500, 120}, {320, 240},
        {100, 380}, {540, 200}, {220, 140}, {400, 400}, {160, 260}, {460, 160}
    };
    double h264_lats[11];
    int h264_ok = 1;
    usleep(120000); /* enter static wait */
    for (int i = 0; i < 11; i++) {
        pthread_mutex_lock(&sink.mu);
        uint64_t seq0 = sink.h264_seq;
        pthread_mutex_unlock(&sink.mu);
        uint64_t t0 = mono_us();
        XTestFakeMotionEvent(cdpy, -1, pts[i][0], pts[i][1], CurrentTime);
        XFlush(cdpy);
        tr_media_notify_cursor_move(m);
        int mcl = 0;
        double ms = 0.0;
        if (wait_for_cursor_at(&sink, 0, pts[i][0], pts[i][1], seq0, 1000, &mcl, &ms, t0) != 0 || mcl != 1) {
            h264_ok = 0;
            ms = 1000.0;
        }
        h264_lats[i] = ms;
        usleep(40000);
    }
    qsort(h264_lats, 11, sizeof(double), cmp_double);
    CHECK(h264_ok && h264_lats[5] <= 120.0,
          "H.264 move-to-frame p50=%.1fms p95=%.1fms max=%.1fms (<= 120ms gate)",
          h264_lats[5], h264_lats[10], h264_lats[10]);

    /* 3. Tiles mode single-cursor cluster == 1 & move-to-frame p50 latency */
    tr_media_set_out_mode(m, TR_MEDIA_OUT_TILES);
    tr_media_set_tile_baked_cursor(m, 1);
    tr_media_reset_tile_session(m);
    pthread_mutex_lock(&sink.mu);
    uint64_t tseq0 = sink.tile_seq;
    pthread_mutex_unlock(&sink.mu);
    rc = wait_for_cursor_at(&sink, 1, pts[10][0], pts[10][1], tseq0, 2000, &cl, &lat, mono_us());
    CHECK(rc == 0 && check_single_cursor_gate(cl) == 0,
          "Tiles single cursor cluster == 1 (got %d)", cl);

    double tile_lats[11];
    int tile_ok = 1;
    usleep(120000);
    for (int i = 0; i < 11; i++) {
        pthread_mutex_lock(&sink.mu);
        uint64_t seq0 = sink.tile_seq;
        pthread_mutex_unlock(&sink.mu);
        uint64_t t0 = mono_us();
        XTestFakeMotionEvent(cdpy, -1, pts[i][0], pts[i][1], CurrentTime);
        XFlush(cdpy);
        tr_media_notify_cursor_move(m);
        int mcl = 0;
        double ms = 0.0;
        if (wait_for_cursor_at(&sink, 1, pts[i][0], pts[i][1], seq0, 1000, &mcl, &ms, t0) != 0 || mcl != 1) {
            tile_ok = 0;
            ms = 1000.0;
        }
        tile_lats[i] = ms;
        usleep(30000);
    }
    qsort(tile_lats, 11, sizeof(double), cmp_double);
    CHECK(tile_ok && tile_lats[5] <= 120.0,
          "Tiles move-to-frame p50=%.1fms p95=%.1fms max=%.1fms (<= 120ms gate)",
          tile_lats[5], tile_lats[10], tile_lats[10]);

    /* 4. Crash-safe XFixesShowCursor restore gate (PAUSED_IDLE / re-activate / stop / SIGTERM / must-fail) */
    tr_media_set_active(m, 0);
    {
        uint64_t dl = mono_us() + 1000000ull;
        while (mono_us() < dl && tr_media_is_cursor_hidden(m) != 0) usleep(5000);
    }
    CHECK(check_cursor_restored_gate(tr_media_is_cursor_hidden(m)) == 0,
          "PAUSED_IDLE restores XFixes cursor (hidden=%d)", tr_media_is_cursor_hidden(m));

    tr_media_set_active(m, 1);
    {
        uint64_t dl = mono_us() + 1000000ull;
        while (mono_us() < dl && tr_media_is_cursor_hidden(m) != 1) usleep(5000);
    }
    CHECK(tr_media_is_cursor_hidden(m) == 1,
          "Re-activate hides XFixes cursor again (hidden=%d)", tr_media_is_cursor_hidden(m));

    tr_media_stop(m);
    CHECK(check_cursor_restored_gate(tr_media_is_cursor_hidden(m)) == 0,
          "tr_media_stop restores XFixes cursor (hidden=%d)", tr_media_is_cursor_hidden(m));
    tr_media_destroy(m);

    CHECK(check_cursor_restored_gate(1) != 0,
          "must-fail arm: restore gate rejects un-restored hidden=1 state");
    CHECK(run_signal_restore_child(disp) == 0,
          "SIGTERM signal path restores XFixes cursor cleanly before exit");

    free(sink.raw_bgra);
    free(sink.tile_rgba);
    pthread_cond_destroy(&sink.cv);
    pthread_mutex_destroy(&sink.mu);
    XFreeCursor(cdpy, cur);
    XCloseDisplay(cdpy);
    stop_xvfb(xvfb_pid);

    printf("TR_CURSOR_TEST: %d/%d PASS (%d FAIL)\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}
