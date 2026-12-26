/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "tr_media.h"
#include "tr_media_gst.h"
#include "tr_media_vaapi.h"

#include <X11/Xlib.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef TR_MOCK_GST_PATH
#define TR_MOCK_GST_PATH "./libtr_mock_gst.so"
#endif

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

typedef void (*fn_mock_reset)(void);
typedef void (*fn_mock_stats)(uint64_t *, uint64_t *, uint64_t *, uint64_t *);

static void *g_mock_h = NULL;
static fn_mock_reset g_mock_reset = NULL;
static fn_mock_stats g_mock_stats = NULL;

static void init_mock_hooks(void) {
    if (g_mock_h) return;
    g_mock_h = dlopen(TR_MOCK_GST_PATH, RTLD_NOW | RTLD_LOCAL);
    if (g_mock_h) {
        void *p1 = dlsym(g_mock_h, "tr_mock_gst_reset_stats");
        void *p2 = dlsym(g_mock_h, "tr_mock_gst_get_stats");
        if (p1) memcpy(&g_mock_reset, &p1, sizeof(p1));
        if (p2) memcpy(&g_mock_stats, &p2, sizeof(p2));
    }
}

static void clear_mock_env(void) {
    unsetenv("TR_GST_LIB_PATH");
    unsetenv("TR_GST_ENCODER");
    unsetenv("TR_MOCK_GST_FACTORIES");
    unsetenv("TR_MOCK_GST_FAIL_OPEN_ELEM");
    unsetenv("TR_MOCK_GST_HANG_AFTER");
    unsetenv("TR_MOCK_GST_BUS_ERR_AFTER");
    unsetenv("TR_MOCK_GST_BAD_AU_AFTER");
    unsetenv("TR_MOCK_GST_FAIL_BRC");
    tr_media_gst_reset_probe_cache();
}

static int start_xvfb(char *disp_out, size_t disp_cap, pid_t *pid_out) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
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
               "-screen", "0", "320x240x24", "-nolisten", "tcp", (char *)NULL);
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
        if (r > 0) { n += r; if (memchr(buf, '\n', (size_t)n)) break; }
        else if (r == 0) break;
        else if (errno == EAGAIN || errno == EWOULDBLOCK) usleep(10000);
        else break;
    }
    close(pfd[0]);
    if (n <= 0) { kill(pid, SIGTERM); waitpid(pid, NULL, 0); return -1; }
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

typedef struct {
    pthread_mutex_t mu;
    int total_frames;
    int idr_frames;
    int p_frames;
    int bad_au;
    int non_mono_pts;
    uint32_t last_pts;
    int has_pts;
    int saw_gst;
    int saw_x264;
    tr_media *media;
} frame_sink_t;

static void on_frame_cb(void *user, const tr_media_frame *f) {
    frame_sink_t *s = (frame_sink_t *)user;
    tr_vaapi_au_info au;
    int ok = (tr_vaapi_validate_annexb_au(f->data, f->len, f->is_keyframe, &au) == 0);
    const char *ename = s->media ? tr_media_active_encoder_name(s->media) : "";
    pthread_mutex_lock(&s->mu);
    s->total_frames++;
    if (f->is_keyframe) s->idr_frames++;
    else s->p_frames++;
    if (!ok) s->bad_au++;
    if (s->has_pts && (int32_t)(f->pts_90khz - s->last_pts) < 0) s->non_mono_pts++;
    s->last_pts = f->pts_90khz;
    s->has_pts = 1;
    if (strcmp(ename, "gst") == 0) s->saw_gst++;
    if (strcmp(ename, "x264") == 0) s->saw_x264++;
    pthread_mutex_unlock(&s->mu);
}

static void test_dlsym_missing_symbol_and_mf1(void) {
    clear_mock_env();

    /* MF-1: missing .so */
    setenv("TR_GST_LIB_PATH", "/nonexistent/libtr_missing_gst.so", 1);
    tr_media_gst_reset_probe_cache();
    tr_gst_probe_info pi;
    int rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc == TR_GST_ERR_UNAVAILABLE && !pi.available && strstr(pi.reason, "dlopen(") != NULL,
          "MF-1 missing .so rejected cleanly (%s)", pi.reason);

    /* Condition 1: dlsym NULL-check names exact missing symbol */
    setenv("TR_GST_LIB_PATH", "libz.so.1", 1);
    tr_media_gst_reset_probe_cache();
    rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc == TR_GST_ERR_UNAVAILABLE && !pi.available &&
          strstr(pi.reason, "dlsym missing symbol:") != NULL &&
          strstr(pi.reason, "g_free") != NULL,
          "Cond-1 dlsym missing symbol named explicitly (%s)", pi.reason);

    /* Preference parser accepts gst alongside auto|vaapi|x264 */
    tr_media_encoder_pref_t pref = TR_MEDIA_ENCODER_AUTO;
    CHECK(tr_vaapi_parse_encoder_pref("gst", &pref) == 0 && pref == TR_MEDIA_ENCODER_GST,
          "TR_MEDIA_ENCODER=gst parses to TR_MEDIA_ENCODER_GST");
    CHECK(tr_vaapi_parse_encoder_pref("bogus", &pref) != 0,
          "invalid TR_MEDIA_ENCODER rejected");

    clear_mock_env();
}

static void test_mp1_mf2_mf3_probe_ranking_and_smoke(void) {
    clear_mock_env();
    init_mock_hooks();
    setenv("TR_GST_LIB_PATH", TR_MOCK_GST_PATH, 1);

    /* MF-2: decode-only registry -> 0 pipeline allocations! */
    if (g_mock_reset) g_mock_reset();
    setenv("TR_MOCK_GST_FACTORIES", "vah264dec,x264enc", 1);
    tr_media_gst_reset_probe_cache();
    tr_gst_probe_info pi;
    int rc = tr_media_gst_probe(&pi, 1);
    uint64_t pipes = 99;
    if (g_mock_stats) g_mock_stats(&pipes, NULL, NULL, NULL);
    CHECK(rc == TR_GST_ERR_UNAVAILABLE && !pi.available && pi.smoke_ran == 0 && pipes == 0,
          "MF-2 decode-only registry fast-rejected with 0 pipeline allocs (pipes=%llu, %s)",
          (unsigned long long)pipes, pi.reason);

    /* MP-1: full priority ranking mpph264enc > vah264enc > vaapih264enc > v4l2h264enc > nvh264enc */
    setenv("TR_MOCK_GST_FACTORIES", "nvh264enc,v4l2h264enc,vaapih264enc,vah264enc,mpph264enc", 1);
    tr_media_gst_reset_probe_cache();
    rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc == 0 && pi.available && strcmp(pi.element, "mpph264enc") == 0,
          "MP-1 priority selects mpph264enc first (got %s)", pi.element);

    setenv("TR_MOCK_GST_FACTORIES", "vaapih264enc,vah264enc", 1);
    tr_media_gst_reset_probe_cache();
    rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc == 0 && pi.available && strcmp(pi.element, "vah264enc") == 0,
          "MP-1 x86 priority selects vah264enc over vaapih264enc (got %s)", pi.element);

    setenv("TR_MOCK_GST_FACTORIES", "mpph264enc,v4l2h264enc", 1);
    setenv("TR_GST_ENCODER", "v4l2h264enc", 1);
    tr_media_gst_reset_probe_cache();
    rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc == 0 && pi.available && strcmp(pi.element, "v4l2h264enc") == 0,
          "MP-1 TR_GST_ENCODER override selects v4l2h264enc (got %s)", pi.element);
    unsetenv("TR_GST_ENCODER");

    /* MF-3: open fail on first factory falls through to next; all-fail names element */
    setenv("TR_MOCK_GST_FACTORIES", "mpph264enc,vah264enc", 1);
    setenv("TR_MOCK_GST_FAIL_OPEN_ELEM", "mpph264enc", 1);
    tr_media_gst_reset_probe_cache();
    rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc == 0 && pi.available && strcmp(pi.element, "vah264enc") == 0,
          "MF-3 failed mpph264enc falls through to vah264enc (got %s)", pi.element);

    setenv("TR_MOCK_GST_FACTORIES", "mpph264enc", 1);
    tr_media_gst_reset_probe_cache();
    rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc != 0 && !pi.available && strstr(pi.reason, "mpph264enc") != NULL,
          "MF-3 open failure error names element (%s)", pi.reason);
    unsetenv("TR_MOCK_GST_FAIL_OPEN_ELEM");

    /* MF-3b: malformed AU in micro-smoke rejected with element name */
    setenv("TR_MOCK_GST_BAD_AU_AFTER", "0", 1);
    tr_media_gst_reset_probe_cache();
    rc = tr_media_gst_probe(&pi, 1);
    CHECK(rc != 0 && !pi.available && strstr(pi.reason, "mpph264enc") != NULL,
          "MF-3b malformed AU rejected in smoke naming element (%s)", pi.reason);

    clear_mock_env();
}

static void test_mp2_encode_brc_and_idr(void) {
    clear_mock_env();
    init_mock_hooks();
    setenv("TR_GST_LIB_PATH", TR_MOCK_GST_PATH, 1);
    setenv("TR_MOCK_GST_FACTORIES", "mpph264enc,vah264enc", 1);
    if (g_mock_reset) g_mock_reset();

    const char *elems[2] = { "mpph264enc", "vah264enc" };
    for (int eidx = 0; eidx < 2; eidx++) {
        tr_gst_enc_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.width = 320;
        cfg.height = 240;
        cfg.fps = 30;
        cfg.bitrate_kbps = 2000;
        cfg.keyint = 60;
        cfg.timeout_ms = 200;
        cfg.element = elems[eidx];

        char err[192] = {0};
        tr_gst_enc *enc = tr_gst_enc_open(&cfg, err, sizeof(err));
        CHECK(enc != NULL, "MP-2 open %s (%s)", elems[eidx], err);
        if (!enc) continue;

        uint8_t *bgra = (uint8_t *)calloc(1, 320u * 240u * 4u);
        int ok_frames = 0, idrs = 0, pslices = 0;
        for (int i = 0; i < 30; i++) {
            int force_idr = (i == 15) ? 1 : 0;
            if (i == 5) {
                /* Rapid duplicate BRC calls dedup cleanly */
                tr_gst_enc_set_bitrate(enc, 3000000u);
                tr_gst_enc_set_bitrate(enc, 3000000u);
                usleep(260000); /* allow >=250ms BRC interval */
            }
            tr_gst_frame_out out;
            int rc = tr_gst_enc_encode(enc, bgra, 320 * 4, force_idr, &out);
            if (rc > 0) {
                ok_frames++;
                if (out.is_keyframe) idrs++;
                else pslices++;
            }
        }
        CHECK(ok_frames == 30 && idrs == 2 && pslices == 28 && tr_gst_enc_brc_submit_count(enc) == 1,
              "MP-2 %s encoded 30 frames (idr=%d p=%d brc_submits=%llu)",
              elems[eidx], idrs, pslices, (unsigned long long)tr_gst_enc_brc_submit_count(enc));
        free(bgra);
        tr_gst_enc_close(enc);
    }

    uint64_t fku = 0;
    if (g_mock_stats) g_mock_stats(NULL, NULL, &fku, NULL);
    CHECK(fku >= 2, "MP-2 GstForceKeyUnit delivered to encoder (%llu)", (unsigned long long)fku);
    clear_mock_env();
}

static void test_mp3_mp4_mf4_live_media_fallback_and_strict(const char *disp) {
    /* MP-3: F-01 hang timeout -> poison -> same-frame hot-fallback to x264 + <500ms stop */
    clear_mock_env();
    init_mock_hooks();
    if (g_mock_reset) g_mock_reset();
    setenv("TR_GST_LIB_PATH", TR_MOCK_GST_PATH, 1);
    setenv("TR_MOCK_GST_FACTORIES", "mpph264enc", 1);
    setenv("TR_MOCK_GST_HANG_AFTER", "3", 1);
    tr_media_gst_reset_probe_cache();

    frame_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);

    tr_media_config mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.display_name = disp;
    mcfg.fps = 30;
    mcfg.bitrate_kbps = 1500;
    mcfg.keyint_sec = 2;
    mcfg.on_frame = on_frame_cb;
    mcfg.user = &sink;
    mcfg.encoder_pref = TR_MEDIA_ENCODER_AUTO;
    mcfg.encoder_pref_set = 1;
    mcfg.gst_timeout_ms = 80;
    mcfg.skip_clean_frames = 0;

    tr_media *m = tr_media_create(&mcfg);
    sink.media = m;
    CHECK(m != NULL && tr_media_start(m) == 0, "MP-3 tr_media_start with mock hang");
    if (m) {
        uint64_t dl = mono_us() + 3000000ull;
        while (mono_us() < dl) {
            tr_media_encoder_stats st;
            tr_media_get_encoder_stats(m, &st);
            pthread_mutex_lock(&sink.mu);
            int x264_n = sink.saw_x264;
            pthread_mutex_unlock(&sink.mu);
            if (st.gst_fallbacks >= 1 && x264_n >= 3) break;
            usleep(20000);
        }
        tr_media_encoder_stats st;
        tr_media_get_encoder_stats(m, &st);
        uint64_t t_stop0 = mono_us();
        tr_media_stop(m);
        double stop_ms = (double)(mono_us() - t_stop0) / 1000.0;
        tr_media_destroy(m);

        uint64_t conc_td = 99;
        if (g_mock_stats) g_mock_stats(NULL, &conc_td, NULL, NULL);
        CHECK(sink.saw_gst >= 2 && sink.saw_x264 >= 3 && st.gst_fallbacks == 1 &&
              sink.bad_au == 0 && stop_ms < 500.0 && conc_td == 0,
              "MP-3 F-01 hang -> same-frame x264 hot-fallback (gst=%d x264=%d fb=%llu stop=%.1fms conc_td=%llu)",
              sink.saw_gst, sink.saw_x264, (unsigned long long)st.gst_fallbacks, stop_ms,
              (unsigned long long)conc_td);
    }
    pthread_mutex_destroy(&sink.mu);

    /* MP-4: Bus error hot-fallback + rapid set_active(0->1) epoch reset clears gst_broken */
    clear_mock_env();
    setenv("TR_GST_LIB_PATH", TR_MOCK_GST_PATH, 1);
    setenv("TR_MOCK_GST_FACTORIES", "vah264enc", 1);
    setenv("TR_MOCK_GST_BUS_ERR_AFTER", "2", 1);
    tr_media_gst_reset_probe_cache();

    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    mcfg.gst_timeout_ms = 120;
    m = tr_media_create(&mcfg);
    sink.media = m;
    if (m && tr_media_start(m) == 0) {
        uint64_t dl = mono_us() + 2000000ull;
        while (mono_us() < dl) {
            tr_media_encoder_stats st;
            tr_media_get_encoder_stats(m, &st);
            if (st.gst_fallbacks >= 1) break;
            usleep(20000);
        }
        tr_media_encoder_stats st1;
        tr_media_get_encoder_stats(m, &st1);

        /* Clear fault & hibernate -> reactivate: new epoch must retry gst cleanly! */
        unsetenv("TR_MOCK_GST_BUS_ERR_AFTER");
        tr_media_set_active(m, 0);
        usleep(120000);
        pthread_mutex_lock(&sink.mu);
        int gst_before = sink.saw_gst;
        pthread_mutex_unlock(&sink.mu);
        tr_media_set_active(m, 1);
        dl = mono_us() + 2000000ull;
        while (mono_us() < dl) {
            pthread_mutex_lock(&sink.mu);
            int cur_g = sink.saw_gst;
            pthread_mutex_unlock(&sink.mu);
            if (cur_g > gst_before + 2) break;
            usleep(20000);
        }
        tr_media_encoder_stats st2;
        tr_media_get_encoder_stats(m, &st2);
        tr_media_stop(m);
        tr_media_destroy(m);
        CHECK(st1.gst_fallbacks == 1 && strcmp(st2.active_encoder, "gst") == 0 && sink.bad_au == 0,
              "MP-4 bus error hot-fallback & epoch reset recovers gst (fb=%llu recovered=%s)",
              (unsigned long long)st1.gst_fallbacks, st2.active_encoder);
    } else {
        CHECK(0, "MP-4 tr_media_start failed");
    }
    pthread_mutex_destroy(&sink.mu);

    /* MF-4: strict TR_MEDIA_ENCODER=gst + mid-stream bus error -> encoder_fatal=1, 0 silent x264 frames */
    clear_mock_env();
    setenv("TR_GST_LIB_PATH", TR_MOCK_GST_PATH, 1);
    setenv("TR_MOCK_GST_FACTORIES", "mpph264enc", 1);
    setenv("TR_MOCK_GST_BUS_ERR_AFTER", "2", 1);
    tr_media_gst_reset_probe_cache();

    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    mcfg.encoder_pref = TR_MEDIA_ENCODER_GST;
    m = tr_media_create(&mcfg);
    sink.media = m;
    if (m && tr_media_start(m) == 0) {
        uint64_t dl = mono_us() + 2000000ull;
        while (mono_us() < dl) {
            tr_media_encoder_stats st;
            tr_media_get_encoder_stats(m, &st);
            if (st.encoder_fatal) break;
            usleep(20000);
        }
        usleep(120000);
        tr_media_encoder_stats st;
        tr_media_get_encoder_stats(m, &st);
        tr_media_stop(m);
        tr_media_destroy(m);
        CHECK(st.encoder_fatal == 1 && st.gst_fallbacks == 0 && sink.saw_x264 == 0,
              "MF-4 strict gst bus error halts fatally with 0 silent x264 frames (fatal=%d x264=%d err=%s)",
              st.encoder_fatal, sink.saw_x264, st.last_error);
    } else {
        CHECK(0, "MF-4 tr_media_start failed");
    }
    pthread_mutex_destroy(&sink.mu);
    clear_mock_env();
}

static void test_mp5_live_host_probe_and_fallback(const char *disp) {
    /* MP-5: Real host GStreamer probe (no mock!) -> decode-only GPU fast-reject (<100ms) + clean auto stream */
    clear_mock_env();
    tr_gst_probe_info live;
    uint64_t t0 = mono_us();
    int rc = tr_media_gst_probe(&live, 1);
    double wall_ms = (double)(mono_us() - t0) / 1000.0;
    double inner_ms = (double)live.probe_us / 1000.0;

    printf("INFO MP-5 live host probe: rc=%d avail=%d elem='%s' factories_checked=%d smoke_ran=%d wall_ms=%.2f inner_ms=%.2f reason='%s'\n",
           rc, live.available, live.element, live.factories_checked, live.smoke_ran,
           wall_ms, inner_ms, live.reason);

    if (!live.available) {
        CHECK(live.smoke_ran == 0 && wall_ms < 100.0,
              "MP-5 live decode-only host fast-rejected in %.2fms (<100ms, smoke_ran=%d)",
              wall_ms, live.smoke_ran);
    } else {
        CHECK(live.element[0] != '\0',
              "MP-5 live HW host discovered gst encoder '%s' in %.2fms", live.element, wall_ms);
    }

    frame_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    tr_media_config mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.display_name = disp;
    mcfg.fps = 30;
    mcfg.bitrate_kbps = 1500;
    mcfg.keyint_sec = 2;
    mcfg.on_frame = on_frame_cb;
    mcfg.user = &sink;
    mcfg.encoder_pref = TR_MEDIA_ENCODER_AUTO;
    mcfg.encoder_pref_set = 1;
    mcfg.skip_clean_frames = 0;

    tr_media *m = tr_media_create(&mcfg);
    sink.media = m;
    CHECK(m != NULL && tr_media_start(m) == 0, "MP-5 live auto session start");
    if (m) {
        uint64_t dl = mono_us() + 2500000ull;
        while (mono_us() < dl) {
            pthread_mutex_lock(&sink.mu);
            int n = sink.total_frames;
            pthread_mutex_unlock(&sink.mu);
            if (n >= 10) break;
            usleep(20000);
        }
        tr_media_encoder_stats st;
        tr_media_get_encoder_stats(m, &st);
        tr_media_stop(m);
        tr_media_destroy(m);
        CHECK(sink.total_frames >= 10 && sink.idr_frames >= 1 && sink.bad_au == 0 &&
              sink.non_mono_pts == 0 && st.encoder_fatal == 0,
              "MP-5 live auto streamed %d valid frames via '%s' (idr=%d bad_au=%d)",
              sink.total_frames, st.active_encoder, sink.idr_frames, sink.bad_au);
    }
    pthread_mutex_destroy(&sink.mu);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t ua = *(const uint64_t *)a;
    uint64_t ub = *(const uint64_t *)b;
    return (ua < ub) ? -1 : ((ua > ub) ? 1 : 0);
}

typedef struct {
    pthread_mutex_t mu;
    uint64_t lats[2048];
    int n;
    int cap;
} bench_sink_t;

static void on_bench_frame(void *user, const tr_media_frame *f) {
    bench_sink_t *b = (bench_sink_t *)user;
    uint64_t lat = (f->encode_done_ts_us >= f->capture_ts_us)
        ? (f->encode_done_ts_us - f->capture_ts_us) : 0ull;
    pthread_mutex_lock(&b->mu);
    if (b->n < b->cap) b->lats[b->n++] = lat;
    pthread_mutex_unlock(&b->mu);
}

static int run_bench(const char *disp) {
    int sec = 2;
    const char *env_s = getenv("TR_MEDIA_BENCH_SEC");
    if (env_s && atoi(env_s) > 0) sec = atoi(env_s);

    bench_sink_t bs;
    memset(&bs, 0, sizeof(bs));
    bs.cap = 2048;
    pthread_mutex_init(&bs.mu, NULL);

    tr_media_config mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.display_name = disp;
    mcfg.fps = 30;
    mcfg.bitrate_kbps = 2000;
    mcfg.keyint_sec = 2;
    mcfg.on_frame = on_bench_frame;
    mcfg.user = &bs;
    mcfg.skip_clean_frames = 0;

    tr_media *m = tr_media_create(&mcfg);
    if (!m || tr_media_start(m) != 0) {
        fprintf(stderr, "BENCH: failed to start tr_media\n");
        return 1;
    }
    uint64_t t0 = mono_us();
    usleep((useconds_t)sec * 1000000u);
    double elapsed = (double)(mono_us() - t0) / 1000000.0;
    tr_media_encoder_stats st;
    tr_media_get_encoder_stats(m, &st);
    tr_media_stop(m);
    tr_media_destroy(m);

    if (bs.n > 0) qsort(bs.lats, (size_t)bs.n, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = bs.n > 0 ? bs.lats[bs.n / 2] : 0;
    uint64_t p95 = bs.n > 0 ? bs.lats[(bs.n * 95) / 100] : 0;
    uint64_t p99 = bs.n > 0 ? bs.lats[(bs.n * 99) / 100] : 0;
    printf("BENCH: encoder=%s elem=%s frames=%d fps=%.1f cap_to_enc_us p50=%llu p95=%llu p99=%llu fatal=%d\n",
           st.active_encoder, st.gst_element[0] ? st.gst_element : "-",
           bs.n, elapsed > 0 ? ((double)bs.n / elapsed) : 0.0,
           (unsigned long long)p50, (unsigned long long)p95, (unsigned long long)p99,
           st.encoder_fatal);
    pthread_mutex_destroy(&bs.mu);
    return (bs.n >= 5 && !st.encoder_fatal) ? 0 : 1;
}

int main(int argc, char **argv) {
    XInitThreads();

    char disp[32] = {0};
    pid_t xvfb_pid = -1;
    if (start_xvfb(disp, sizeof(disp), &xvfb_pid) != 0) {
        fprintf(stderr, "FAIL start isolated Xvfb\n");
        return 1;
    }

    if (argc >= 2 && strcmp(argv[1], "--bench") == 0) {
        int brc = run_bench(disp);
        stop_xvfb(xvfb_pid);
        return brc;
    }

    /* Run MP-5 live host probe in a clean forked child before any mock .so is loaded,
     * guaranteeing 100% authentic real libgstreamer-1.0.so.0 probe & r600 fast-reject! */
    fflush(stdout);
    pid_t mp5_pid = fork();
    if (mp5_pid == 0) {
        g_pass = 0;
        g_fail = 0;
        test_mp5_live_host_probe_and_fallback(disp);
        fflush(stdout);
        _exit(g_fail == 0 ? 0 : 1);
    }
    int mp5_st = 0;
    CHECK(mp5_pid > 0 && waitpid(mp5_pid, &mp5_st, 0) == mp5_pid &&
          WIFEXITED(mp5_st) && WEXITSTATUS(mp5_st) == 0,
          "MP-5 isolated real-host child process passed");

    test_dlsym_missing_symbol_and_mf1();
    test_mp1_mf2_mf3_probe_ranking_and_smoke();
    test_mp2_encode_brc_and_idr();
    test_mp3_mp4_mf4_live_media_fallback_and_strict(disp);

    stop_xvfb(xvfb_pid);
    printf("TR_MEDIA_GST_TEST: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
