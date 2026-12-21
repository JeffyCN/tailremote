/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media_idle_test.c - Deterministic dual-control unit & Xvfb integration
 * battery for two-tier idle CPU gating, XDamageSubtract, strided/odd BGRA->I420,
 * paused live geometry probing, no-XDamage hash fallback, and <200ms stop latency.
 */
#define _GNU_SOURCE
#include "tr_media.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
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

#define CHECK(cond, fmt, ...) do { \
    if (cond) { \
        g_pass++; \
    } else { \
        g_fail++; \
        fprintf(stderr, "  [FAIL] %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

static uint64_t test_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') n++;
    }
    closedir(d);
    return n - 1; /* exclude opendir fd itself */
}

static int count_self_threads(void) {
    DIR *d = opendir("/proc/self/task");
    if (!d) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') n++;
    }
    closedir(d);
    return n;
}

/* Returns self process CPU ticks (utime + stime) from /proc/self/stat. */
static long read_self_cpu_ticks(void) {
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return -1;
    char buf[1024];
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    char *rparen = strrchr(buf, ')');
    if (!rparen || !rparen[1]) return -1;
    /* Fields after ')': state(3) ppid(4) pgrp(5) session(6) tty(7) tpgid(8)
     * flags(9) minflt(10) cminflt(11) majflt(12) cmajflt(13) utime(14) stime(15) */
    char state = 0;
    unsigned long utime_v = 0, stime_v = 0;
    int matched = sscanf(rparen + 2,
                         "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu",
                         &state, &utime_v, &stime_v);
    if (matched < 3) return -1;
    return (long)(utime_v + stime_v);
}

/* ---------- T1: Reference scalar BT.601 vs strided 2x2 BGRA->I420 (F-17 / F-26) ---------- */

static inline uint8_t ref_clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void ref_bgra_to_i420_strided(const uint8_t *bgra, int w, int h, int bgra_stride,
                                     uint8_t *y, int y_stride,
                                     uint8_t *u, int u_stride,
                                     uint8_t *v, int v_stride) {
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            const uint8_t *p = bgra + (size_t)j * (size_t)bgra_stride + (size_t)i * 4u;
            int b = p[0], g = p[1], r = p[2];
            int yy = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            y[(size_t)j * (size_t)y_stride + (size_t)i] = ref_clamp_u8(yy);
            if ((j % 2) == 0 && (i % 2) == 0) {
                int uu = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int vv = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                u[(size_t)(j / 2) * (size_t)u_stride + (size_t)(i / 2)] = ref_clamp_u8(uu);
                v[(size_t)(j / 2) * (size_t)v_stride + (size_t)(i / 2)] = ref_clamp_u8(vv);
            }
        }
    }
}

static void verify_i420_case(const char *label, int w, int h, int y_stride, int uv_stride) {
    int bgra_stride = w * 4 + 16;
    int uv_h = (h + 1) / 2;
    size_t bgra_sz = (size_t)bgra_stride * (size_t)h;
    size_t y_sz = (size_t)y_stride * (size_t)h;
    size_t uv_sz = (size_t)uv_stride * (size_t)uv_h;

    uint8_t *bgra = (uint8_t *)malloc(bgra_sz);
    uint8_t *y_ref = (uint8_t *)malloc(y_sz);
    uint8_t *u_ref = (uint8_t *)malloc(uv_sz);
    uint8_t *v_ref = (uint8_t *)malloc(uv_sz);
    uint8_t *y_got = (uint8_t *)malloc(y_sz);
    uint8_t *u_got = (uint8_t *)malloc(uv_sz);
    uint8_t *v_got = (uint8_t *)malloc(uv_sz);

    CHECK(bgra && y_ref && u_ref && v_ref && y_got && u_got && v_got, "%s alloc", label);
    if (!bgra || !y_ref || !u_ref || !v_ref || !y_got || !u_got || !v_got) {
        free(bgra); free(y_ref); free(u_ref); free(v_ref);
        free(y_got); free(u_got); free(v_got);
        return;
    }

    /* Deterministic PRNG fill + 0xA5 canary bytes in stride padding */
    uint32_t seed = (uint32_t)(w * 2654435761u ^ (uint32_t)h);
    for (size_t k = 0; k < bgra_sz; k++) {
        seed = seed * 1664525u + 1013904223u;
        bgra[k] = (uint8_t)(seed >> 24);
    }
    memset(y_ref, 0xA5, y_sz);
    memset(u_ref, 0xA5, uv_sz);
    memset(v_ref, 0xA5, uv_sz);
    memset(y_got, 0xA5, y_sz);
    memset(u_got, 0xA5, uv_sz);
    memset(v_got, 0xA5, uv_sz);

    ref_bgra_to_i420_strided(bgra, w, h, bgra_stride, y_ref, y_stride, u_ref, uv_stride, v_ref, uv_stride);
    tr_media_bgra_to_i420_strided(bgra, w, h, bgra_stride, y_got, y_stride, u_got, uv_stride, v_got, uv_stride);

    CHECK(memcmp(y_ref, y_got, y_sz) == 0, "%s Y plane bit-exact (w=%d h=%d y_stride=%d)", label, w, h, y_stride);
    CHECK(memcmp(u_ref, u_got, uv_sz) == 0, "%s U plane bit-exact (w=%d h=%d uv_stride=%d)", label, w, h, uv_stride);
    CHECK(memcmp(v_ref, v_got, uv_sz) == 0, "%s V plane bit-exact (w=%d h=%d uv_stride=%d)", label, w, h, uv_stride);

    free(bgra);
    free(y_ref); free(u_ref); free(v_ref);
    free(y_got); free(u_got); free(v_got);
}

static void test_bgra_to_i420_matrix(void) {
    printf("[T1] BGRA->I420 bit-exact & non-32-aligned stride matrix (F-17 / F-26)\n");
    verify_i420_case("1920x1080_tight", 1920, 1080, 1920, 960);
    verify_i420_case("16x16_tight", 16, 16, 16, 8);
    verify_i420_case("1000x562_x264_padded", 1000, 562, 1024, 512);
    verify_i420_case("1919x1079_odd_dims", 1919, 1079, 1920, 960);
}

/* ---------- T2: NULL safety, CREATED state & eventfd leak hygiene ---------- */

static void silent_log(void *user, const char *msg) {
    (void)user;
    (void)msg;
}

static void test_null_and_created_lifecycle(void) {
    printf("[T2] NULL safety, CREATED pre-start state & eventfd hygiene (F-04 / F-05 / F-13)\n");
    CHECK(tr_media_is_active(NULL) == 0, "is_active(NULL) == 0");
    CHECK(tr_media_has_damage(NULL) == 0, "has_damage(NULL) == 0");
    CHECK(tr_media_frames_captured(NULL) == 0, "frames_captured(NULL) == 0");
    CHECK(tr_media_frames_encoded(NULL) == 0, "frames_encoded(NULL) == 0");
    int gw = 0, gh = 0, gdpi = 0;
    CHECK(tr_media_get_geometry(NULL, &gw, &gh, &gdpi) == -1, "get_geometry(NULL) == -1");
    tr_media_capture_info ci;
    CHECK(tr_media_get_capture_info(NULL, &ci) == -1, "get_capture_info(NULL) == -1");

    int fds_before = count_open_fds();
    for (int i = 0; i < 12; i++) {
        tr_media_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.on_log = silent_log;
        cfg.start_paused = 1;
        tr_media *m = tr_media_create(&cfg);
        CHECK(m != NULL, "create iter %d", i);
        if (!m) break;
        if (i == 0) {
            CHECK(tr_media_is_active(m) == 0, "CREATED with start_paused=1 => active==0");
            tr_media_set_active(m, 1);
            CHECK(tr_media_is_active(m) == 1, "CREATED set_active(1) preserved before start");
            tr_media_set_active(m, 0);
            CHECK(tr_media_is_active(m) == 0, "CREATED set_active(0) preserved before start");
        }
        tr_media_destroy(m);
    }
    int fds_after = count_open_fds();
    if (fds_before >= 0 && fds_after >= 0) {
        CHECK(fds_after == fds_before, "zero eventfd leak across 12 create/destroy cycles (%d -> %d)",
              fds_before, fds_after);
    }
}

/* ---------- Ephemeral Xvfb helper & live X11 capture/encode tests ---------- */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint64_t total_frames;
    uint64_t keyframes;
    int last_w;
    int last_h;
    int saw_sps_pps;
} frame_sink_t;

static void sink_init(frame_sink_t *s) {
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&s->cv, &ca);
    pthread_condattr_destroy(&ca);
}

static void sink_destroy(frame_sink_t *s) {
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
}

static void on_test_frame(void *user, const tr_media_frame *f) {
    frame_sink_t *s = (frame_sink_t *)user;
    if (!s || !f || !f->data || f->len == 0) return;
    pthread_mutex_lock(&s->mu);
    s->total_frames++;
    if (f->is_keyframe) {
        s->keyframes++;
        if (f->sps && f->sps_len > 0 && f->pps && f->pps_len > 0) {
            s->saw_sps_pps = 1;
        }
    }
    s->last_w = f->width;
    s->last_h = f->height;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

static int sink_wait_keyframes(frame_sink_t *s, uint64_t target_kf, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&s->mu);
    while (s->keyframes < target_kf) {
        if (pthread_cond_timedwait(&s->cv, &s->mu, &ts) == ETIMEDOUT) break;
    }
    int ok = (s->keyframes >= target_kf);
    pthread_mutex_unlock(&s->mu);
    return ok;
}

static int sink_wait_frames(frame_sink_t *s, uint64_t target_total, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&s->mu);
    while (s->total_frames < target_total) {
        if (pthread_cond_timedwait(&s->cv, &s->mu, &ts) == ETIMEDOUT) break;
    }
    int ok = (s->total_frames >= target_total);
    pthread_mutex_unlock(&s->mu);
    return ok;
}

static pid_t spawn_ephemeral_xvfb(char *disp_out, size_t disp_cap, int disable_damage) {
    for (int num = 135; num <= 189; num++) {
        char sock[128];
        char lockf[128];
        snprintf(sock, sizeof(sock), "/tmp/.X11-unix/X%d", num);
        snprintf(lockf, sizeof(lockf), "/tmp/.X%d-lock", num);
        if (access(sock, F_OK) == 0 || access(lockf, F_OK) == 0) continue;

        snprintf(disp_out, disp_cap, ":%d", num);
        pid_t pid = fork();
        if (pid < 0) return -1;
        if (pid == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                if (dn > 2) close(dn);
            }
            setsid();
            if (disable_damage) {
                execlp("Xvfb", "Xvfb", disp_out, "-screen", "0", "1280x720x24",
                       "-nolisten", "tcp", "-ac", "-extension", "DAMAGE", (char *)NULL);
            } else {
                execlp("Xvfb", "Xvfb", disp_out, "-screen", "0", "1280x720x24",
                       "-nolisten", "tcp", "-ac", (char *)NULL);
            }
            _exit(127);
        }
        int child_exited = 0;
        for (int w = 0; w < 60; w++) {
            int st = 0;
            if (waitpid(pid, &st, WNOHANG) == pid) {
                if (WIFEXITED(st) && WEXITSTATUS(st) == 127) {
                    return -1; /* Xvfb binary missing */
                }
                child_exited = 1;
                break; /* display collided; try next display number */
            }
            if (access(sock, F_OK) == 0) {
                usleep(50000);
                return pid;
            }
            usleep(50000);
        }
        if (!child_exited) {
            kill(pid, SIGTERM);
            waitpid(pid, NULL, 0);
        }
    }
    return -1;
}

static void stop_ephemeral_xvfb(pid_t pid) {
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) return;
        usleep(50000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

typedef struct {
    tr_media *m;
    volatile int stop;
    int max_probe_ms;
} probe_hammer_ctx_t;

static void *probe_hammer_thread(void *arg) {
    probe_hammer_ctx_t *ctx = (probe_hammer_ctx_t *)arg;
    while (!ctx->stop) {
        uint64_t t0 = test_now_ms();
        tr_media_capture_info ci;
        memset(&ci, 0, sizeof(ci));
        (void)tr_media_get_capture_info(ctx->m, &ci);
        int dt = (int)(test_now_ms() - t0);
        if (dt > ctx->max_probe_ms) ctx->max_probe_ms = dt;
        usleep(4000);
    }
    return NULL;
}

static void run_xvfb_integration_tests(const char *disp) {
    printf("[T3] Pre-start set_active(1) preservation race test on %s (F-04)\n", disp);
    {
        frame_sink_t sink;
        sink_init(&sink);
        tr_media_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.display_name = disp;
        cfg.fps = 30;
        cfg.bitrate_kbps = 1500;
        cfg.keyint_sec = 2;
        cfg.on_frame = on_test_frame;
        cfg.on_log = silent_log;
        cfg.user = &sink;
        cfg.start_paused = 1;
        cfg.skip_clean_frames = 1;
        cfg.idle_keepalive_ms = 1000;
        cfg.enc_threads = 2;

        tr_media *m = tr_media_create(&cfg);
        CHECK(m != NULL, "tr_media_create");
        if (m) {
            /* Simulate early /api/offer arriving between create and tr_media_start */
            tr_media_set_active(m, 1);
            CHECK(tr_media_is_active(m) == 1, "active==1 before start");
            uint64_t t0 = test_now_ms();
            CHECK(tr_media_start(m) == 0, "tr_media_start rc==0");
            CHECK(tr_media_is_active(m) == 1, "tr_media_start did NOT clobber active==1");
            int got_idr = sink_wait_keyframes(&sink, 1, 250);
            uint64_t dt = test_now_ms() - t0;
            CHECK(got_idr && sink.saw_sps_pps, "pre-start active produced IDR+SPS/PPS in %llums",
                  (unsigned long long)dt);
            tr_media_destroy(m);
        }
        sink_destroy(&sink);
    }

    printf("[T4] M-1 paused idle 0-frame/0-CPU/thread-count + B-3 live geometry probe + M-2/M-3/M-4/B-4\n");
    Display *xdpy = XOpenDisplay(disp);
    CHECK(xdpy != NULL, "XOpenDisplay(%s)", disp);
    if (!xdpy) return;
    int scr = DefaultScreen(xdpy);
    Window root = RootWindow(xdpy, scr);

    frame_sink_t sink;
    sink_init(&sink);
    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = disp;
    cfg.fps = 30;
    cfg.bitrate_kbps = 1500;
    cfg.keyint_sec = 2;
    cfg.on_frame = on_test_frame;
    cfg.on_log = silent_log;
    cfg.user = &sink;
    cfg.start_paused = 1;
    cfg.skip_clean_frames = 1;
    cfg.idle_keepalive_ms = 1000;
    cfg.enc_threads = 2;

    tr_media *m = tr_media_create(&cfg);
    CHECK(m != NULL && tr_media_start(m) == 0, "start paused media");
    if (!m) {
        sink_destroy(&sink);
        XCloseDisplay(xdpy);
        return;
    }

    /* M-1: Paused idle check over 1.2s */
    usleep(150000);
    int thr_paused = count_self_threads();
    long ticks0 = read_self_cpu_ticks();
    uint64_t t_idle0 = test_now_ms();
    uint64_t cap0 = tr_media_frames_captured(m);
    uint64_t enc0 = tr_media_frames_encoded(m);
    usleep(1200000);
    long ticks1 = read_self_cpu_ticks();
    uint64_t dt_idle_ms = test_now_ms() - t_idle0;
    long clk_tck = sysconf(_SC_CLK_TCK);
    if (clk_tck <= 0) clk_tck = 100;
    double idle_cpu_pct = 0.0;
    if (ticks0 >= 0 && ticks1 >= ticks0 && dt_idle_ms > 0) {
        double cpu_ms = ((double)(ticks1 - ticks0) * 1000.0) / (double)clk_tck;
        idle_cpu_pct = (cpu_ms / (double)dt_idle_ms) * 100.0;
    }
    CHECK(tr_media_is_active(m) == 0, "M-1 media_active == 0");
    CHECK(tr_media_frames_captured(m) == cap0, "M-1 frames_captured delta == 0");
    CHECK(tr_media_frames_encoded(m) == enc0, "M-1 frames_encoded delta == 0");
    CHECK(idle_cpu_pct < 1.0, "M-1 paused CPU %.3f%% < 1.0%%", idle_cpu_pct);
    if (thr_paused > 0) {
        CHECK(thr_paused <= 4, "M-1 paused threads=%d <= 4 (0 x264 threads)", thr_paused);
    }

    /* B-3a & B-3b: Paused geometry probe on mapped, moved, and unmapped window (F-08 / F-16) */
    Window test_win = XCreateSimpleWindow(xdpy, root, 120, 80, 640, 480, 0, 0x224466, 0x113355);
    Atom gtk_ext = XInternAtom(xdpy, "_GTK_FRAME_EXTENTS", False);
    long extents[4] = {10, 10, 12, 12}; /* inset -> x=130, y=92, w=620, h=456 */
    XChangeProperty(xdpy, test_win, gtk_ext, XA_CARDINAL, 32, PropModeReplace,
                    (const unsigned char *)extents, 4);
    XMapRaised(xdpy, test_win);
    XSync(xdpy, False);
    usleep(50000);

    char win_sel[64];
    snprintf(win_sel, sizeof(win_sel), "0x%lx", (unsigned long)test_win);
    CHECK(tr_media_set_capture_window(m, win_sel) == 0, "set_capture_window(%s)", win_sel);
    tr_media_capture_info ci;
    memset(&ci, 0, sizeof(ci));
    CHECK(tr_media_get_capture_info(m, &ci) == 0, "B-3a get_capture_info mapped");
    CHECK(ci.mode == 1 && ci.target_available == 1 && ci.probe_rc == 0,
          "B-3a mode=%d avail=%d probe=%d", ci.mode, ci.target_available, ci.probe_rc);
    CHECK(ci.x == 130 && ci.y == 92 && ci.w == 620 && ci.h == 456,
          "B-3a inset rect got (%d,%d,%d,%d) expected (130,92,620,456)", ci.x, ci.y, ci.w, ci.h);
    CHECK(tr_media_frames_encoded(m) == 0, "B-3a paused probe encoded 0 frames");

    XMoveWindow(xdpy, test_win, 200, 140);
    XSync(xdpy, False);
    memset(&ci, 0, sizeof(ci));
    CHECK(tr_media_get_capture_info(m, &ci) == 0, "B-3a moved probe");
    CHECK(ci.x == 210 && ci.y == 152 && ci.w == 620 && ci.h == 456,
          "B-3a moved rect got (%d,%d,%d,%d) expected (210,152,620,456)", ci.x, ci.y, ci.w, ci.h);

    XUnmapWindow(xdpy, test_win);
    XSync(xdpy, False);
    memset(&ci, 0, sizeof(ci));
    CHECK(tr_media_get_capture_info(m, &ci) == 0, "B-3b unmapped probe");
    CHECK(ci.target_available == 0 && ci.probe_rc == 0,
          "B-3b unmapped target_available=%d probe_rc=%d", ci.target_available, ci.probe_rc);
    CHECK(tr_media_frames_encoded(m) == 0, "B-3b still 0 encoded frames");

    XMapRaised(xdpy, test_win);
    XSync(xdpy, False);
    usleep(30000);

    /* F-08 / F-09: Concurrent probe + active 0<->1 + request_keyframe stress */
    probe_hammer_ctx_t hctx;
    hctx.m = m;
    hctx.stop = 0;
    hctx.max_probe_ms = 0;
    pthread_t hth;
    CHECK(pthread_create(&hth, NULL, probe_hammer_thread, &hctx) == 0, "spawn probe hammer");
    for (int k = 0; k < 10; k++) {
        tr_media_set_active(m, 1);
        tr_media_request_keyframe(m);
        usleep(12000);
        tr_media_set_active(m, 0);
        usleep(12000);
    }
    hctx.stop = 1;
    pthread_join(hth, NULL);
    CHECK(hctx.max_probe_ms < 120, "F-08 concurrent probe max latency %dms < 120ms", hctx.max_probe_ms);

    /* Return to desktop mode & paused state before M-2 */
    CHECK(tr_media_set_capture_window(m, "") == 0, "restore desktop mode");
    tr_media_set_active(m, 0);
    usleep(100000);

    /* M-2: Wake on static desktop + on_connected delayed IDR guarantee (P0-4) */
    pthread_mutex_lock(&sink.mu);
    uint64_t kf_base = sink.keyframes;
    pthread_mutex_unlock(&sink.mu);
    uint64_t t_wake = test_now_ms();
    tr_media_set_active(m, 1);
    int got_kf1 = sink_wait_keyframes(&sink, kf_base + 1, 250);
    uint64_t wake_ms = test_now_ms() - t_wake;
    CHECK(got_kf1, "M-2 wake IDR #1 produced in %llums (<250ms)", (unsigned long long)wake_ms);

    usleep(140000); /* simulate 140ms DTLS handshake on completely static desktop */
    pthread_mutex_lock(&sink.mu);
    uint64_t kf_before_conn = sink.keyframes;
    pthread_mutex_unlock(&sink.mu);
    uint64_t t_conn = test_now_ms();
    tr_media_request_keyframe(m);
    int got_kf2 = sink_wait_keyframes(&sink, kf_before_conn + 1, 200);
    uint64_t conn_idr_ms = test_now_ms() - t_conn;
    CHECK(got_kf2, "M-2 on_connected static IDR #2 produced in %llums (<200ms)",
          (unsigned long long)conn_idr_ms);

    /* M-3: Online static desktop keepalive (~1fps) + <50ms XDamage wake */
    usleep(120000); /* let post-IDR settle tail frame finish */
    uint64_t static_enc0 = tr_media_frames_encoded(m);
    long s_ticks0 = read_self_cpu_ticks();
    uint64_t s_t0 = test_now_ms();
    usleep(2200000);
    uint64_t static_enc_delta = tr_media_frames_encoded(m) - static_enc0;
    long s_ticks1 = read_self_cpu_ticks();
    uint64_t s_dt = test_now_ms() - s_t0;
    double static_cpu_pct = 0.0;
    if (s_ticks0 >= 0 && s_ticks1 >= s_ticks0 && s_dt > 0) {
        static_cpu_pct = (((double)(s_ticks1 - s_ticks0) * 1000.0 / (double)clk_tck) / (double)s_dt) * 100.0;
    }
    CHECK(static_enc_delta >= 1 && static_enc_delta <= 4,
          "M-3 static 2.2s encoded delta=%llu expected 1..4 (~1fps keepalive)",
          (unsigned long long)static_enc_delta);
    CHECK(static_cpu_pct < 5.0, "M-3 static CPU %.2f%% < 5.0%%", static_cpu_pct);

    /* Draw a rectangle on root -> must wake poll() via XDamage in <80ms */
    pthread_mutex_lock(&sink.mu);
    uint64_t pre_draw_total = sink.total_frames;
    pthread_mutex_unlock(&sink.mu);
    GC gc = XCreateGC(xdpy, root, 0, NULL);
    XSetForeground(xdpy, gc, 0x00ff8800UL);
    uint64_t t_draw = test_now_ms();
    XFillRectangle(xdpy, root, gc, 40, 40, 200, 160);
    XFlush(xdpy);
    int woke_on_damage = sink_wait_frames(&sink, pre_draw_total + 1, 150);
    uint64_t dmg_lat_ms = test_now_ms() - t_draw;
    CHECK(woke_on_damage && dmg_lat_ms < 100,
          "M-3 XDamage wake latency=%llums (<100ms)", (unsigned long long)dmg_lat_ms);

    /* Active 30fps continuous redraw throughput check (>=20 fps sustained) */
    uint64_t act_enc0 = tr_media_frames_encoded(m);
    for (int f = 0; f < 32; f++) {
        XSetForeground(xdpy, gc, (unsigned long)(0x00204000UL + (unsigned long)f * 0x050307UL));
        XFillRectangle(xdpy, root, gc, 40 + (f % 8) * 12, 40 + (f % 6) * 10, 240, 180);
        XFlush(xdpy);
        usleep(33000);
    }
    uint64_t act_enc_delta = tr_media_frames_encoded(m) - act_enc0;
    CHECK(act_enc_delta >= 20,
          "M-3 active 30fps redraw encoded delta=%llu >= 20 over ~1.05s",
          (unsigned long long)act_enc_delta);

    /* M-4 & F-22: Window mode outside-damage filtering + inside draw/cursor overlay */
    CHECK(tr_media_set_capture_window(m, win_sel) == 0, "M-4 switch to window mode");
    usleep(220000); /* let mode-switch IDR + settle frame complete */
    uint64_t win_enc0 = tr_media_frames_encoded(m);
    for (int f = 0; f < 30; f++) {
        /* Draw strictly outside window (210,152,620,456) at (4,4,30,30) */
        XSetForeground(xdpy, gc, (unsigned long)(0x101010 * (f + 1)));
        XFillRectangle(xdpy, root, gc, 4, 4, 30, 30);
        XFlush(xdpy);
        usleep(33000);
    }
    uint64_t win_enc_delta = tr_media_frames_encoded(m) - win_enc0;
    CHECK(win_enc_delta <= 3,
          "M-4 30 outside-window draws over 1.0s produced %llu frames (<=3 keepalive)",
          (unsigned long long)win_enc_delta);

    XWarpPointer(xdpy, None, test_win, 0, 0, 0, 0, 100, 100);
    pthread_mutex_lock(&sink.mu);
    uint64_t pre_in_win = sink.total_frames;
    pthread_mutex_unlock(&sink.mu);
    XSetForeground(xdpy, gc, 0x0000ff44UL);
    XFillRectangle(xdpy, test_win, gc, 40, 40, 120, 90);
    XFlush(xdpy);
    CHECK(sink_wait_frames(&sink, pre_in_win + 1, 150) == 1,
          "M-4/F-22 inside-window draw + cursor overlay frame delivered");

    XFreeGC(xdpy, gc);
    XDestroyWindow(xdpy, test_win);
    XSync(xdpy, False);

    /* B-4 / F-25: Clean stop latency < 200ms from active static poll */
    usleep(120000);
    uint64_t t_stop0 = test_now_ms();
    tr_media_stop(m);
    uint64_t stop_active_ms = test_now_ms() - t_stop0;
    CHECK(stop_active_ms < 200, "B-4/F-25 tr_media_stop from active poll took %llums (<200ms)",
          (unsigned long long)stop_active_ms);

    /* Also verify <200ms stop from PAUSED_IDLE */
    tr_media_set_active(m, 0);
    CHECK(tr_media_start(m) == 0, "restart in PAUSED_IDLE");
    usleep(60000);
    uint64_t t_stop1 = test_now_ms();
    tr_media_stop(m);
    uint64_t stop_paused_ms = test_now_ms() - t_stop1;
    CHECK(stop_paused_ms < 200, "B-4/F-25 tr_media_stop from PAUSED_IDLE took %llums (<200ms)",
          (unsigned long long)stop_paused_ms);

    tr_media_destroy(m);
    sink_destroy(&sink);
    XCloseDisplay(xdpy);
}

static void run_no_damage_extension_test(void) {
    char nodmg_disp[32] = {0};
    pid_t xvfb_pid = spawn_ephemeral_xvfb(nodmg_disp, sizeof(nodmg_disp), 1);
    if (xvfb_pid <= 0) {
        printf("[T5] Xvfb -extension DAMAGE unavailable in this sandbox; skipping live no-damage arm\n");
        return;
    }
    printf("[T5] Degraded no-XDamage hash-gated static fallback test on %s (F-15 / F-20)\n", nodmg_disp);

    frame_sink_t sink;
    sink_init(&sink);
    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = nodmg_disp;
    cfg.fps = 30;
    cfg.bitrate_kbps = 1200;
    cfg.keyint_sec = 2;
    cfg.on_frame = on_test_frame;
    cfg.on_log = silent_log;
    cfg.user = &sink;
    cfg.start_paused = 0;
    cfg.skip_clean_frames = 1;
    cfg.idle_keepalive_ms = 1000;
    cfg.enc_threads = 2;

    tr_media *m = tr_media_create(&cfg);
    CHECK(m != NULL && tr_media_start(m) == 0, "start media on no-DAMAGE Xvfb");
    if (m) {
        CHECK(tr_media_has_damage(m) == 0, "F-15 tr_media_has_damage(m) == 0");
        CHECK(sink_wait_keyframes(&sink, 1, 400) == 1, "initial IDR on no-DAMAGE display");
        usleep(300000); /* let initial tail frame settle */
        uint64_t enc0 = tr_media_frames_encoded(m);
        usleep(2000000);
        uint64_t delta = tr_media_frames_encoded(m) - enc0;
        CHECK(delta <= 5, "F-15/F-20 no-DAMAGE static 2.0s encoded delta=%llu <= 5 (not 60 @ 30fps!)",
              (unsigned long long)delta);

        Display *d = XOpenDisplay(nodmg_disp);
        if (d) {
            Window r = DefaultRootWindow(d);
            GC gc = XCreateGC(d, r, 0, NULL);
            XSetForeground(d, gc, 0x00ffffffUL);
            pthread_mutex_lock(&sink.mu);
            uint64_t before = sink.total_frames;
            pthread_mutex_unlock(&sink.mu);
            XFillRectangle(d, r, gc, 100, 100, 400, 300);
            XFlush(d);
            CHECK(sink_wait_frames(&sink, before + 1, 500) == 1,
                  "F-15 no-DAMAGE screen change detected & encoded <=500ms");
            XFreeGC(d, gc);
            XCloseDisplay(d);
        }
        tr_media_destroy(m);
    }
    sink_destroy(&sink);
    stop_ephemeral_xvfb(xvfb_pid);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_bgra_to_i420_matrix();
    test_null_and_created_lifecycle();

    const char *ext_disp = getenv("TR_IDLE_TEST_DISPLAY");
    char own_disp[32] = {0};
    pid_t own_xvfb = -1;
    const char *use_disp = NULL;

    if (ext_disp && ext_disp[0]) {
        use_disp = ext_disp;
    } else {
        own_xvfb = spawn_ephemeral_xvfb(own_disp, sizeof(own_disp), 0);
        if (own_xvfb > 0) use_disp = own_disp;
    }

    if (use_disp) {
        run_xvfb_integration_tests(use_disp);
        if (own_xvfb > 0) {
            stop_ephemeral_xvfb(own_xvfb);
            own_xvfb = -1;
        }
        run_no_damage_extension_test();
    } else {
        printf("[INFO] Xvfb not installed in current container; X11 live arms skipped after pure unit suite\n");
    }

    printf("[tr_media_idle_test] Summary: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
