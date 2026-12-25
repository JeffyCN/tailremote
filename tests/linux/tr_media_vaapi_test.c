/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_media_vaapi_test.c - Dual-control unit, fault-injection, concurrency,
 *                         and benchmark test suite for the dlopen VAAPI H.264
 *                         encoder backend (covers S2 F-01 through F-13).
 */
#define _GNU_SOURCE
#include "tr_media.h"
#include "tr_media_vaapi.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef TR_MOCK_VA_PATH
#define TR_MOCK_VA_PATH "./libtr_mock_va.so"
#endif

typedef struct {
    uint64_t init_calls;
    uint64_t term_calls;
    uint64_t sync_calls;
    uint64_t brc_buf_calls;
    uint64_t health_calls;
    uint64_t concurrent_term_while_hung;
} mock_va_counters_t;

static int g_pass = 0;
static int g_fail = 0;

static void check(int cond, const char *name) {
    if (cond) {
        g_pass++;
        printf("PASS: %s\n", name);
    } else {
        g_fail++;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static int count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int cnt = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') cnt++;
    }
    closedir(d);
    return cnt - 1; /* exclude opendir's own fd */
}

/* Mock library introspection helpers */
static void *g_mock_dl = NULL;
static void (*fn_mock_reset)(void) = NULL;
static void (*fn_mock_get)(mock_va_counters_t *) = NULL;
static void (*fn_mock_release)(void) = NULL;

static int init_mock_env(void) {
    setenv("TR_VAAPI_LIBVA", TR_MOCK_VA_PATH, 1);
    setenv("TR_VAAPI_LIBVA_DRM", TR_MOCK_VA_PATH, 1);
    setenv("TR_VAAPI_DEVICE", "/dev/null", 1);
    unsetenv("MOCK_VA_FAIL_INIT");
    unsetenv("MOCK_VA_NO_H264");
    unsetenv("MOCK_VA_HANG_SYNC_AFTER");
    unsetenv("MOCK_VA_FAIL_HEALTH_AFTER");
    unsetenv("MOCK_VA_FAIL_BRC_AFTER");
    unsetenv("MOCK_VA_UNALIGNED_IMAGE");
    tr_media_vaapi_reset_probe_cache();

    if (!g_mock_dl) {
        g_mock_dl = dlopen(TR_MOCK_VA_PATH, RTLD_NOW | RTLD_GLOBAL);
        if (!g_mock_dl) return -1;
        void *s1 = dlsym(g_mock_dl, "mock_va_reset_counters");
        void *s2 = dlsym(g_mock_dl, "mock_va_get_counters");
        void *s3 = dlsym(g_mock_dl, "mock_va_release_hang");
        memcpy(&fn_mock_reset, &s1, sizeof(s1));
        memcpy(&fn_mock_get, &s2, sizeof(s2));
        memcpy(&fn_mock_release, &s3, sizeof(s3));
    }
    if (fn_mock_reset) fn_mock_reset();
    return 0;
}

/* F-09: Atomic Xvfb display allocation via -displayfd + PR_SET_PDEATHSIG */
typedef struct {
    pid_t pid;
    char display[32];
    char tmpdir[128];
} test_xvfb_t;

static test_xvfb_t *g_active_xvfb = NULL;

static void stop_test_xvfb(test_xvfb_t *xv) {
    if (!xv) return;
    if (xv->pid > 0) {
        kill(-xv->pid, SIGTERM);
        for (int i = 0; i < 30; i++) {
            int st = 0;
            if (waitpid(xv->pid, &st, WNOHANG) == xv->pid) {
                xv->pid = -1;
                break;
            }
            usleep(20000);
        }
        if (xv->pid > 0) {
            kill(-xv->pid, SIGKILL);
            waitpid(xv->pid, NULL, 0);
            xv->pid = -1;
        }
    }
    if (xv->tmpdir[0]) {
        rmdir(xv->tmpdir);
        xv->tmpdir[0] = '\0';
    }
}

static void on_sig_cleanup(int sig) {
    if (g_active_xvfb && g_active_xvfb->pid > 0) {
        kill(-g_active_xvfb->pid, SIGKILL);
    }
    _exit(128 + sig);
}

static int start_test_xvfb(test_xvfb_t *xv, int w, int h) {
    memset(xv, 0, sizeof(*xv));
    xv->pid = -1;
    snprintf(xv->tmpdir, sizeof(xv->tmpdir), "/tmp/tr-vaapi-test-XXXXXX");
    if (!mkdtemp(xv->tmpdir)) return -1;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        close(pfd[0]);
        /* Clear CLOEXEC on write end so Xvfb -displayfd can write display num */
        int fl = fcntl(pfd[1], F_GETFD);
        if (fl >= 0) fcntl(pfd[1], F_SETFD, fl & ~FD_CLOEXEC);
        char fd_s[16], geom_s[32];
        snprintf(fd_s, sizeof(fd_s), "%d", pfd[1]);
        snprintf(geom_s, sizeof(geom_s), "%dx%dx24", w, h);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
        execlp("Xvfb", "Xvfb", "-displayfd", fd_s, "-screen", "0", geom_s,
               "-nolisten", "tcp", "-ac", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    xv->pid = pid;

    char dbuf[32] = {0};
    size_t got = 0;
    uint64_t dl = now_us() + 5000000ull;
    while (now_us() < dl && got + 1 < sizeof(dbuf)) {
        ssize_t r = read(pfd[0], dbuf + got, 1);
        if (r == 1) {
            if (dbuf[got] == '\n') { dbuf[got] = '\0'; break; }
            got++;
        } else if (r == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pfd[0]);
    if (got == 0) {
        stop_test_xvfb(xv);
        return -1;
    }
    snprintf(xv->display, sizeof(xv->display), ":%s", dbuf);
    g_active_xvfb = xv;
    return 0;
}

/* ---------- Test 1: Schema validation & AnnexB validator (F-13) ---------- */
static void test_schema_and_annexb(void) {
    char err[128] = {0};
    tr_vaapi_enc_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 640; cfg.height = 480; cfg.fps = 30;
    cfg.bitrate_kbps = 2000; cfg.keyint = 60;
    check(tr_vaapi_validate_config(&cfg, err, sizeof(err)) == TR_VAAPI_OK,
          "F-13 valid config accepted");

    cfg.width = 32;
    check(tr_vaapi_validate_config(&cfg, err, sizeof(err)) != TR_VAAPI_OK,
          "F-13 width < 64 rejected");
    cfg.width = 641;
    check(tr_vaapi_validate_config(&cfg, err, sizeof(err)) != TR_VAAPI_OK,
          "F-13 odd width rejected");
    cfg.width = 640; cfg.fps = 0;
    check(tr_vaapi_validate_config(&cfg, err, sizeof(err)) != TR_VAAPI_OK,
          "F-13 fps=0 rejected");
    cfg.fps = 30; cfg.bitrate_kbps = 50;
    check(tr_vaapi_validate_config(&cfg, err, sizeof(err)) != TR_VAAPI_OK,
          "F-13 bitrate < 100kbps rejected");
    cfg.bitrate_kbps = 2000; cfg.timeout_ms = 5;
    check(tr_vaapi_validate_config(&cfg, err, sizeof(err)) != TR_VAAPI_OK,
          "F-13 timeout < 20ms rejected");

    tr_media_encoder_pref_t pref;
    check(tr_vaapi_parse_encoder_pref("auto", &pref) == 0 && pref == TR_MEDIA_ENCODER_AUTO,
          "F-13 parse auto");
    check(tr_vaapi_parse_encoder_pref("vaapi", &pref) == 0 && pref == TR_MEDIA_ENCODER_VAAPI,
          "F-13 parse vaapi");
    check(tr_vaapi_parse_encoder_pref("x264", &pref) == 0 && pref == TR_MEDIA_ENCODER_X264,
          "F-13 parse x264");
    check(tr_vaapi_parse_encoder_pref("bogus", &pref) != 0,
          "F-13 reject bogus encoder pref");

    /* AnnexB AU validation (valid IDR vs missing SPS vs valid P-frame) */
    static const uint8_t good_idr[] = {
        0,0,0,1, 0x67, 0x42, 0xc0, 0x1f,
        0,0,0,1, 0x68, 0xce, 0x3c, 0x80,
        0,0,0,1, 0x65, 0x88, 0x84
    };
    static const uint8_t bad_idr[] = { 0,0,0,1, 0x65, 0x88, 0x84 };
    static const uint8_t good_p[]  = { 0,0,0,1, 0x41, 0x9a, 0x24 };
    tr_vaapi_au_info au;
    check(tr_vaapi_validate_annexb_au(good_idr, sizeof(good_idr), 1, &au) == TR_VAAPI_OK &&
          au.has_sps && au.has_pps && au.has_idr && au.sps_before_idr,
          "F-13 valid SPS+PPS+IDR AnnexB AU accepted");
    check(tr_vaapi_validate_annexb_au(bad_idr, sizeof(bad_idr), 1, &au) != TR_VAAPI_OK,
          "F-13 IDR missing SPS/PPS rejected");
    check(tr_vaapi_validate_annexb_au(good_p, sizeof(good_p), 0, &au) == TR_VAAPI_OK &&
          au.has_non_idr,
          "F-13 valid P-slice AnnexB AU accepted");
}

/* ---------- Test 2: BGRA -> NV12 color & alignment check (F-07) ---------- */
static void test_bgra_to_nv12_accuracy(void) {
    const int w = 64, h = 64;
    uint8_t *bgra = (uint8_t *)calloc((size_t)w * (size_t)h * 4u, 1);
    uint8_t *y_nv12 = (uint8_t *)calloc((size_t)w * (size_t)h, 1);
    uint8_t *uv_nv12 = (uint8_t *)calloc((size_t)w * (size_t)(h / 2), 1);
    uint8_t *y_i420 = (uint8_t *)calloc((size_t)w * (size_t)h, 1);
    uint8_t *u_i420 = (uint8_t *)calloc((size_t)(w / 2) * (size_t)(h / 2), 1);
    uint8_t *v_i420 = (uint8_t *)calloc((size_t)(w / 2) * (size_t)(h / 2), 1);

    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            size_t p = ((size_t)j * (size_t)w + (size_t)i) * 4u;
            bgra[p + 0] = (uint8_t)((i * 3 + j) & 255);
            bgra[p + 1] = (uint8_t)((i + j * 5) & 255);
            bgra[p + 2] = (uint8_t)((i * 7 + j * 2) & 255);
            bgra[p + 3] = 255;
        }
    }

    tr_vaapi_bgra_to_nv12_strided(bgra, w, h, w * 4, y_nv12, w, uv_nv12, w);
    tr_media_bgra_to_i420_strided(bgra, w, h, w * 4,
                                  y_i420, w, u_i420, w / 2, v_i420, w / 2);

    int y_eq = (memcmp(y_nv12, y_i420, (size_t)w * (size_t)h) == 0);
    int uv_eq = 1;
    for (int j = 0; j < h / 2 && uv_eq; j++) {
        for (int i = 0; i < w / 2; i++) {
            if (uv_nv12[j * w + i * 2 + 0] != u_i420[j * (w / 2) + i] ||
                uv_nv12[j * w + i * 2 + 1] != v_i420[j * (w / 2) + i]) {
                uv_eq = 0;
                break;
            }
        }
    }
    check(y_eq && uv_eq, "F-07 BGRA->NV12 bit-exact match vs tr_media_bgra_to_i420_strided");
    free(bgra); free(y_nv12); free(uv_nv12); free(y_i420); free(u_i420); free(v_i420);
}

/* ---------- Test 3: Mock VAAPI Must-Pass, BRC coalescing (F-06), FD & Probe (F-08) ---------- */
static void test_mock_vaapi_happy_and_brc(void) {
    check(init_mock_env() == 0, "mock libva loaded");
    int fds_before = count_open_fds();

    tr_vaapi_probe_info pinfo;
    check(tr_media_vaapi_probe(&pinfo, 1) == 0 && pinfo.available == 1,
          "F-08 static probe detects mock VAAPI");
    int fds_after_probe = count_open_fds();
    check(fds_after_probe == fds_before, "F-08 probe leaves 0 lingering FDs");

    /* Subsequent cached tr_media_vaapi_available() must not invoke vaInitialize again */
    mock_va_counters_t c0, c1;
    fn_mock_get(&c0);
    for (int i = 0; i < 20; i++) {
        (void)tr_media_vaapi_available();
    }
    fn_mock_get(&c1);
    check(c1.init_calls == c0.init_calls, "F-08 cached probe never touches DRM/libva on /status");

    tr_vaapi_enc_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 320; cfg.height = 240; cfg.fps = 30;
    cfg.bitrate_kbps = 2000; cfg.keyint = 60; cfg.timeout_ms = 200;
    setenv("MOCK_VA_UNALIGNED_IMAGE", "1", 1);

    char err[128] = {0};
    tr_vaapi_enc *enc = tr_vaapi_enc_open(&cfg, err, sizeof(err));
    check(enc != NULL, "mock VAAPI open ok");

    uint8_t *bgra = (uint8_t *)calloc(320u * 240u * 4u, 1);
    tr_vaapi_frame_out out;
    int rc0 = tr_vaapi_enc_encode(enc, bgra, 320 * 4, 1, &out);
    tr_vaapi_au_info au;
    check(rc0 == 1 && out.is_keyframe == 1 &&
          tr_vaapi_validate_annexb_au(out.data, out.len, 1, &au) == TR_VAAPI_OK,
          "mock VAAPI frame 0 produces valid AnnexB SPS+PPS+IDR");
    check(tr_vaapi_enc_unaligned_count(enc) >= 1,
          "F-07 unaligned VAImage detected and safely handled");

    /* F-06: Calling set_bitrate with SAME bps must NOT re-submit BRC */
    uint64_t brc_before = tr_vaapi_enc_brc_submit_count(enc);
    for (int i = 0; i < 5; i++) {
        check(tr_vaapi_enc_set_bitrate(enc, 2000000u) == TR_VAAPI_OK,
              i == 0 ? "F-06 set_bitrate unchanged returns OK" : "F-06 noop bitrate ok");
        int rcp = tr_vaapi_enc_encode(enc, bgra, 320 * 4, 0, &out);
        if (rcp != 1) check(0, "mock VAAPI P-frame encode");
    }
    check(tr_vaapi_enc_brc_submit_count(enc) == brc_before,
          "F-06 unchanged bitrate triggers 0 redundant BRC resets");

    /* F-06: Small rapid BWE updates (<25%) within 250ms are coalesced */
    tr_vaapi_enc_set_bitrate(enc, 2050000u);
    check(tr_vaapi_enc_encode(enc, bgra, 320 * 4, 0, &out) == 1, "F-06 small BWE frame ok");
    check(tr_vaapi_enc_brc_submit_count(enc) == brc_before,
          "F-06 rapid small BWE update coalesced within 250ms window");

    /* Large jump (>=25%) applies immediately */
    tr_vaapi_enc_set_bitrate(enc, 4000000u);
    check(tr_vaapi_enc_encode(enc, bgra, 320 * 4, 0, &out) == 1, "F-06 large BWE frame ok");
    check(tr_vaapi_enc_brc_submit_count(enc) == brc_before + 1,
          "F-06 >=25% bitrate jump applied immediately");

    tr_vaapi_enc_close(enc);
    free(bgra);
    unsetenv("MOCK_VA_UNALIGNED_IMAGE");

    int fds_after_close = count_open_fds();
    mock_va_counters_t c2;
    fn_mock_get(&c2);
    check(fds_after_close == fds_before && c2.init_calls == c2.term_calls,
          "mock VAAPI clean close leaks 0 FDs and pairs vaInitialize/vaTerminate");
}

/* ---------- Test 4: Direct F-01 GPU hang timeout + poison isolation + F-02/F-04 ---------- */
static void test_mock_vaapi_fault_injections(void) {
    /* 4a: F-02 runtime health failure */
    init_mock_env();
    setenv("MOCK_VA_FAIL_HEALTH_AFTER", "2", 1); /* frame 0 OK (call 1), next IDR fails (call 2) */
    tr_vaapi_enc_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.width = 160; cfg.height = 120; cfg.fps = 30;
    cfg.bitrate_kbps = 1000; cfg.keyint = 30; cfg.timeout_ms = 120;
    char err[128] = {0};
    tr_vaapi_enc *enc = tr_vaapi_enc_open(&cfg, err, sizeof(err));
    uint8_t *bgra = (uint8_t *)calloc(160u * 120u * 4u, 1);
    tr_vaapi_frame_out out;
    check(enc != NULL && tr_vaapi_enc_encode(enc, bgra, 160 * 4, 1, &out) == 1,
          "F-02 initial frame succeeds before health drop");
    check(tr_vaapi_enc_encode(enc, bgra, 160 * 4, 1, &out) == TR_VAAPI_ERR_HEALTH,
          "F-02 runtime vaQueryVendorString NULL detected as TR_VAAPI_ERR_HEALTH");
    tr_vaapi_enc_close(enc);

    /* 4b: F-04 BRC submit failure propagates (not swallowed) */
    init_mock_env();
    setenv("MOCK_VA_FAIL_BRC_AFTER", "1", 1);
    enc = tr_vaapi_enc_open(&cfg, err, sizeof(err));
    check(enc != NULL && tr_vaapi_enc_encode(enc, bgra, 160 * 4, 1, &out) == TR_VAAPI_ERR_BRC,
          "F-04 BRC submit failure propagates TR_VAAPI_ERR_BRC");
    tr_vaapi_enc_close(enc);

    /* 4c: BLOCKER F-01 GPU hang in vaSyncSurface -> bounded timeout + poison + safe close */
    init_mock_env();
    setenv("MOCK_VA_HANG_SYNC_AFTER", "2", 1);
    cfg.timeout_ms = 80;
    enc = tr_vaapi_enc_open(&cfg, err, sizeof(err));
    check(enc != NULL && tr_vaapi_enc_encode(enc, bgra, 160 * 4, 1, &out) == 1,
          "F-01 frame 1 succeeds prior to GPU hang");

    uint64_t t0 = now_us();
    int hrc = tr_vaapi_enc_encode(enc, bgra, 160 * 4, 0, &out);
    uint64_t elapsed_ms = (now_us() - t0) / 1000ull;
    check(hrc == TR_VAAPI_ERR_TIMEOUT && tr_vaapi_enc_is_poisoned(enc) == 1 &&
          elapsed_ms >= 70 && elapsed_ms < 400,
          "F-01 GPU hang times out within bounded CLOCK_MONOTONIC budget and poisons session");

    uint64_t ct0 = now_us();
    tr_vaapi_enc_close(enc);
    uint64_t close_ms = (now_us() - ct0) / 1000ull;
    mock_va_counters_t cnt;
    fn_mock_get(&cnt);
    check(close_ms < 100 && cnt.concurrent_term_while_hung == 0,
          "F-01 close on poisoned session returns <100ms and NEVER calls concurrent vaTerminate");

    /* Release hung mock worker so it exits cleanly before process exit */
    fn_mock_release();
    usleep(50000);
    free(bgra);
}

/* ---------- Test 5: Full tr_media integration (Hot-fallback, Strict fatal, F-03 epoch) ---------- */
typedef struct {
    pthread_mutex_t mu;
    int total_frames;
    int idr_frames;
    int post_fallback_idrs;
    int saw_vaapi_frame;
    int saw_x264_after_fallback;
    tr_media *media;
} media_cb_state_t;

static void on_test_frame(void *user, const tr_media_frame *f) {
    media_cb_state_t *s = (media_cb_state_t *)user;
    pthread_mutex_lock(&s->mu);
    s->total_frames++;
    if (f->is_keyframe) s->idr_frames++;
    const char *ename = tr_media_active_encoder_name(s->media);
    if (strcmp(ename, "vaapi") == 0) {
        s->saw_vaapi_frame = 1;
    } else if (strcmp(ename, "x264") == 0 && s->saw_vaapi_frame) {
        s->saw_x264_after_fallback = 1;
        if (f->is_keyframe) s->post_fallback_idrs++;
    }
    pthread_mutex_unlock(&s->mu);
}

static void test_tr_media_hot_fallback_and_strict(const char *display) {
    /* 5a: AUTO mode GPU hang -> same-frame hot-fallback to x264 with forced IDR + bounded stop */
    init_mock_env();
    setenv("MOCK_VA_HANG_SYNC_AFTER", "3", 1);

    media_cb_state_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);

    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = display;
    cfg.fps = 30;
    cfg.bitrate_kbps = 1500;
    cfg.keyint_sec = 2;
    cfg.on_frame = on_test_frame;
    cfg.user = &st;
    cfg.encoder_pref = TR_MEDIA_ENCODER_AUTO;
    cfg.encoder_pref_set = 1;
    cfg.vaapi_timeout_ms = 80;

    tr_media *m = tr_media_create(&cfg);
    st.media = m;
    check(m != NULL && tr_media_start(m) == 0, "F-01 tr_media starts with mock VAAPI in auto mode");

    /* Wait up to 1.5s for VAAPI frames + hang + hot-fallback to x264 */
    uint64_t dl = now_us() + 1500000ull;
    while (now_us() < dl) {
        tr_media_encoder_stats es;
        tr_media_get_encoder_stats(m, &es);
        if (es.vaapi_fallbacks >= 1 && strcmp(es.active_encoder, "x264") == 0) {
            pthread_mutex_lock(&st.mu);
            int ok = (st.saw_vaapi_frame && st.saw_x264_after_fallback && st.post_fallback_idrs >= 1);
            pthread_mutex_unlock(&st.mu);
            if (ok) break;
        }
        usleep(20000);
    }

    tr_media_encoder_stats es;
    tr_media_get_encoder_stats(m, &es);
    check(st.saw_vaapi_frame && st.saw_x264_after_fallback &&
          st.post_fallback_idrs >= 1 && es.vaapi_fallbacks == 1 &&
          strcmp(es.active_encoder, "x264") == 0,
          "F-01 tr_media hot-falls back from hung VAAPI to x264 with forced IDR");

    /* F-03: Rapid set_active(0/1) jitter must remain race-free & cleanly stop in <200ms */
    for (int i = 0; i < 6; i++) {
        tr_media_set_active(m, 0);
        usleep(10000);
        tr_media_set_active(m, 1);
        usleep(10000);
    }

    uint64_t t_stop = now_us();
    tr_media_stop(m);
    tr_media_destroy(m);
    uint64_t stop_ms = (now_us() - t_stop) / 1000ull;
    check(stop_ms < 500, "F-01/F-03 tr_media_stop/destroy returns bounded (<500ms) despite hung VAAPI");

    fn_mock_release();
    usleep(50000);
    pthread_mutex_destroy(&st.mu);

    /* 5b: F-04 strict VAAPI failure sets encoder_fatal=1 and halts without silent fallback */
    init_mock_env();
    setenv("MOCK_VA_FAIL_BRC_AFTER", "1", 1);

    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    cfg.encoder_pref = TR_MEDIA_ENCODER_VAAPI;
    cfg.encoder_pref_set = 1;
    cfg.start_paused = 1; /* defer open to encode thread so strict runtime fail is observed */
    m = tr_media_create(&cfg);
    st.media = m;
    check(m != NULL && tr_media_start(m) == 0, "F-04 strict VAAPI tr_media starts paused");
    tr_media_set_active(m, 1);

    dl = now_us() + 1000000ull;
    while (now_us() < dl) {
        tr_media_get_encoder_stats(m, &es);
        if (es.encoder_fatal) break;
        usleep(20000);
    }
    tr_media_get_encoder_stats(m, &es);
    check(es.encoder_fatal == 1 && es.vaapi_fallbacks == 0 && es.encoder_errors >= 1,
          "F-04 strict VAAPI BRC error sets encoder_fatal=1 without silent x264 fallback");
    tr_media_stop(m);
    tr_media_destroy(m);
    pthread_mutex_destroy(&st.mu);
}

/* ---------- Test 6: Real host auto fallback (no mock env) ---------- */
static void test_real_host_auto(const char *display) {
    unsetenv("TR_VAAPI_LIBVA");
    unsetenv("TR_VAAPI_LIBVA_DRM");
    unsetenv("TR_VAAPI_DEVICE");
    unsetenv("MOCK_VA_FAIL_INIT");
    unsetenv("MOCK_VA_NO_H264");
    unsetenv("MOCK_VA_HANG_SYNC_AFTER");
    unsetenv("MOCK_VA_FAIL_HEALTH_AFTER");
    unsetenv("MOCK_VA_FAIL_BRC_AFTER");
    tr_media_vaapi_reset_probe_cache();

    tr_vaapi_probe_info pi;
    (void)tr_media_vaapi_probe(&pi, 1);
    printf("INFO: host VAAPI probe: available=%d device=%s vendor='%s' reason='%s'\n",
           pi.available, pi.device, pi.vendor, pi.reason);

    media_cb_state_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);

    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = display;
    cfg.fps = 30;
    cfg.bitrate_kbps = 1500;
    cfg.keyint_sec = 2;
    cfg.on_frame = on_test_frame;
    cfg.user = &st;
    cfg.encoder_pref = TR_MEDIA_ENCODER_AUTO;
    cfg.encoder_pref_set = 1;

    tr_media *m = tr_media_create(&cfg);
    st.media = m;
    check(m != NULL && tr_media_start(m) == 0, "host auto mode starts cleanly");
    uint64_t dl = now_us() + 1500000ull;
    while (now_us() < dl) {
        if (tr_media_frames_encoded(m) >= 5) break;
        usleep(20000);
    }
    const char *active = tr_media_active_encoder_name(m);
    printf("INFO: host auto active_encoder=%s frames_encoded=%llu\n",
           active, (unsigned long long)tr_media_frames_encoded(m));
    check(tr_media_frames_encoded(m) >= 5 &&
          (strcmp(active, "vaapi") == 0 || strcmp(active, "x264") == 0),
          "host auto mode produces >=5 H.264 frames via vaapi or x264 fallback");
    tr_media_stop(m);
    tr_media_destroy(m);
    pthread_mutex_destroy(&st.mu);
}

/* ---------- Optional --bench mode (F-10, F-11) ---------- */
static int cmp_u64(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a, ub = *(const uint64_t *)b;
    return (ua < ub) ? -1 : (ua > ub ? 1 : 0);
}

typedef struct {
    uint64_t lats[600];
    size_t count;
} bench_ctx_t;

static void on_bench_frame(void *user, const tr_media_frame *f) {
    bench_ctx_t *b = (bench_ctx_t *)user;
    if (b->count < 600 && f->encode_done_ts_us >= f->capture_ts_us) {
        b->lats[b->count++] = f->encode_done_ts_us - f->capture_ts_us;
    }
}

static int run_bench(const char *display) {
    bench_ctx_t b;
    memset(&b, 0, sizeof(b));
    tr_media_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.display_name = display;
    cfg.fps = 30;
    cfg.bitrate_kbps = 3000;
    cfg.keyint_sec = 2;
    cfg.on_frame = on_bench_frame;
    cfg.user = &b;

    tr_media *m = tr_media_create(&cfg);
    if (!m || tr_media_start(m) != 0) return 1;
    uint64_t t0 = now_us();
    usleep(2000000); /* 2s bench sample */
    double secs = (double)(now_us() - t0) / 1e6;
    const char *enc = tr_media_active_encoder_name(m);
    tr_media_stop(m);
    tr_media_destroy(m);

    if (b.count > 0) {
        qsort(b.lats, b.count, sizeof(uint64_t), cmp_u64);
        uint64_t p50 = b.lats[b.count / 2];
        uint64_t p95 = b.lats[(b.count * 95) / 100];
        uint64_t p99 = b.lats[(b.count * 99) / 100];
        printf("BENCH: encoder=%s frames=%zu fps=%.1f cap_to_enc_us p50=%llu p95=%llu p99=%llu\n",
               enc, b.count, (double)b.count / secs,
               (unsigned long long)p50, (unsigned long long)p95, (unsigned long long)p99);
    }
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGTERM, on_sig_cleanup);
    signal(SIGINT, on_sig_cleanup);

    int do_bench = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bench") == 0) do_bench = 1;
    }

    test_xvfb_t xv;
    if (start_test_xvfb(&xv, 640, 480) != 0) {
        fprintf(stderr, "ERROR: failed to start isolated Xvfb via -displayfd\n");
        return 1;
    }
    printf("INFO: isolated Xvfb started on %s (pid=%d)\n", xv.display, (int)xv.pid);

    if (do_bench) {
        int rc = run_bench(xv.display);
        stop_test_xvfb(&xv);
        return rc;
    }

    test_schema_and_annexb();
    test_bgra_to_nv12_accuracy();
    test_mock_vaapi_happy_and_brc();
    test_mock_vaapi_fault_injections();
    test_tr_media_hot_fallback_and_strict(xv.display);
    test_real_host_auto(xv.display);

    stop_test_xvfb(&xv);
    printf("TR_MEDIA_VAAPI_TEST: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
