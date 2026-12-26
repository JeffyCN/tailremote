/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "httpd.h"
#include "tr_media.h"
#include "tr_tile.h"
#include "tr_audio.h"
#include "clipboard.h"
#include "x11_text.h"
#include "tailrtc.h"

#include <X11/Xlib.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef TR_HOST_VERSION
#define TR_HOST_VERSION "0.2.0-linux-merged"
#endif

typedef enum {
    TR_STREAM_CFG_H264 = 0,
    TR_STREAM_CFG_TILES = 1,
    TR_STREAM_CFG_H264_ONLY = 2
} tr_stream_cfg_mode_t;

typedef struct app_s app_t;

/* Per-generation heap-allocated, atomic-refcounted callback context (F-01 / F-14).
 * Never reused across generations; freed only after tailrtc_destroy + grace period
 * and refcnt == 0. */
typedef struct rtc_cb_ctx_s {
    app_t *app;
    uint64_t gen;
    int refcnt;
    uint64_t retired_ms;
    struct rtc_cb_ctx_s *next;
} rtc_cb_ctx_t;

/* Two-stage retire queue node so tailrtc_destroy never runs inside app->mu,
 * inside app->rtc_mu, or on the single-threaded HTTP handler (F-06 / F-19). */
typedef struct rtc_retire_item_s {
    tailrtc_t *rtc;
    rtc_cb_ctx_t *ctx;
    uint64_t retired_ms;
    struct rtc_retire_item_s *next;
} rtc_retire_item_t;

#define TR_INPUT_Q_CAP 128

typedef struct tr_input_ev_s {
    int is_json;
    size_t len;
    uint8_t small[64];
    uint8_t *heap;
} tr_input_ev_t;

struct app_s {
    volatile int running;
    uint64_t frames_in;
    uint64_t bytes_in;

    /* Global lock order (strict DAG, Sec 3.1):
     *   app->mu -> { app->rtc_mu | app->retire_mu | app->input_mu | tr_media APIs }
     *   Never call tailrtc_destroy while holding app->mu or app->rtc_mu. */
    pthread_mutex_t mu;
    pthread_mutex_t rtc_mu;
    pthread_mutex_t retire_mu;
    pthread_mutex_t input_mu;

    tailrtc_t *rtc;
    rtc_cb_ctx_t *rtc_ctx;
    uint64_t rtc_gen; /* generation of installed app->rtc (protected by rtc_mu, F-23) */

    rtc_retire_item_t *retire_head;
    rtc_retire_item_t *retire_tail;
    rtc_cb_ctx_t *retired_ctx_head;
    size_t retired_ctx_count;

    /* Atomic session generation & callback event mailboxes (F-02 / F-07 / F-18) */
    uint64_t active_rtc_gen;
    uint64_t connected_gen;
    uint64_t pending_connect_gen;
    uint64_t pending_disc_gen;
    uint64_t pending_teardown_gen;
    uint64_t sent_video_gen;
    uint64_t pending_idr_gen;
    uint64_t next_idr_retry_ms;
    int idr_retry_step;
    int media_active_flag;
    uint64_t last_rtc_ok_ms;

    uint64_t offer_ms;
    uint64_t disconnected_since_ms;
    uint64_t renegotiate_until_ms;
    uint64_t connect_timeout_ms;
    uint64_t disc_timeout_ms;

    tr_media *media;
    tr_input *input;
    tr_httpd *httpd;
    x11_text *x11;

    char token[128];
    int no_token;
    uint32_t cookie_ttl_sec;
    int ephemeral_token;
    char allow_cidrs[512];
    char web_root[512];
    char display_name[64];
    char bind_addr[64];
    uint16_t port;
    char state_path[512];
    uint32_t session_seq;

    pid_t xvfb_pid;
    int xvfb_started_by_us;
    char xauth_path[600];

    char session_cmd[512];
    pid_t session_pid;

    uint64_t start_ms;
    int have_offer;
    char session_id[64];
    char last_error[256];

    /* sps/pps cache for convenience (not required; tr_media provides them) */
    uint8_t sps[256];
    size_t sps_len;
    uint8_t pps[128];
    size_t pps_len;

    /* audio (optional; started only when negotiated, protected by app->mu) */
    tr_audio *audio;
    int audio_started;
    char audio_error[256];

    /* P5: clipboard push monitor state */
    volatile uint64_t clip_last_seen_ver;   /* version known seen (POST/clear) - do not push */
    volatile uint64_t clip_last_pushed_ver; /* version last pushed to a viewer */
    volatile int clip_monitor_inited;

    /* Dedicated input worker queue (decouples X11 injection from TailRTC I/O thread) */
    pthread_mutex_t input_q_mu;
    pthread_cond_t input_q_cv;
    tr_input_ev_t input_q[TR_INPUT_Q_CAP];
    size_t input_q_head;
    size_t input_q_tail;
    size_t input_q_count;
    int input_q_stop;
    pthread_t input_thread;
    int input_thread_started;

    /* Pointer sequence & fractional wheel accumulators (protected by input_mu) */
    uint32_t last_pointer_seq;
    int has_pointer_seq;
    float wheel_acc_x;
    float wheel_acc_y;

    /* Pending cursor-embedded notification for opted-in web clients */
    uint64_t pending_cursor_embedded_gen;
    int client_wants_cursor_msg;

    /* Heap scratch buffers for serial HTTP thread (musl 128 KB stack safe) */
    char *http_buf_a;
    char *http_buf_b;

    /* Set by restart_soon() so systemd Restart=on-failure restarts cleanly */
    volatile int restart_requested;

    /* Compressed-frame (tiles) stream configuration & runtime state */
    tr_stream_cfg_mode_t default_stream_cfg;
    int tile_baked_cursor_cli;
    int active_stream_mode; /* tr_media_out_mode_t (atomic) */
    uint64_t tiles_state_gen; /* atomic packed ((uint32_t)gen << 32) | TR_TILES_ST_* */
    uint64_t tiles_dc_open_gen;
    uint64_t tiles_small_mtu_gen;
    uint64_t tiles_conn_ms;
    uint32_t tiles_last_sent_seq;
    uint64_t tiles_acked_gen_seq; /* atomic packed ((uint32_t)gen << 32) | acked_seq */
    uint64_t tiles_frames_sent;
    uint64_t tiles_packets_sent;
    uint64_t tiles_bytes_sent;
    uint64_t tiles_fallback_count;
    int tiles_bp_active;
    uint64_t tiles_bp_since_ms;
    uint64_t tiles_last_bp_burst_ms;
    uint32_t tiles_bp_burst_count;
    uint64_t tiles_rgb565_until_ms;
    uint64_t tiles_tack_stall_since_ms;
    uint32_t tiles_tack_stall_acked;
    int tiles_tack_reset_tried;
    int tiles_data_saver;
    int tiles_show_cursor;
};

#define TR_TILE_MIN_PEER_MSG_SIZE 20480u
#define TR_TILES_ST_IDLE     0u
#define TR_TILES_ST_PENDING  1u
#define TR_TILES_ST_ACTIVE   2u
#define TR_TILES_ST_FALLBACK 3u

static inline uint64_t tiles_pack_u64(uint64_t gen, uint32_t val) {
    return (((uint64_t)(uint32_t)gen) << 32) | (uint64_t)val;
}

static inline void tiles_ack_reset(app_t *app, uint64_t gen) {
    __atomic_store_n(&app->tiles_acked_gen_seq, tiles_pack_u64(gen, 0u), __ATOMIC_RELEASE);
}

static inline void tiles_ack_advance(app_t *app, uint64_t gen, uint32_t ack_seq) {
    uint32_t gtag = (uint32_t)gen;
    uint64_t cur = __atomic_load_n(&app->tiles_acked_gen_seq, __ATOMIC_ACQUIRE);
    while ((uint32_t)(cur >> 32) == gtag && (int32_t)(ack_seq - (uint32_t)cur) > 0) {
        uint64_t desired = tiles_pack_u64(gen, ack_seq);
        if (__atomic_compare_exchange_n(&app->tiles_acked_gen_seq, &cur, desired,
                                        1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
}

static inline uint32_t tiles_ack_get(app_t *app, uint64_t gen) {
    uint64_t cur = __atomic_load_n(&app->tiles_acked_gen_seq, __ATOMIC_ACQUIRE);
    return ((uint32_t)(cur >> 32) == (uint32_t)gen) ? (uint32_t)cur : 0u;
}

static inline void tiles_state_set(app_t *app, uint64_t gen, uint32_t st) {
    __atomic_store_n(&app->tiles_state_gen, tiles_pack_u64(gen, st), __ATOMIC_RELEASE);
}

static inline int tiles_state_cas(app_t *app, uint64_t gen, uint32_t expected_st, uint32_t new_st) {
    uint64_t exp = tiles_pack_u64(gen, expected_st);
    uint64_t des = tiles_pack_u64(gen, new_st);
    return __atomic_compare_exchange_n(&app->tiles_state_gen, &exp, des,
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 1 : 0;
}

static inline uint32_t tiles_state_get(app_t *app, uint64_t gen) {
    uint64_t cur = __atomic_load_n(&app->tiles_state_gen, __ATOMIC_ACQUIRE);
    return ((uint32_t)(cur >> 32) == (uint32_t)gen) ? (uint32_t)cur : TR_TILES_ST_IDLE;
}

static void json_escape(const char *in, char *out, size_t cap);

static app_t g_app;

static int g_width;
static int g_height;
/* Window capture selector ("", "active", "0x<id>", "title:SUB"); CLI
 * --capture-window wins over display.json, HTTP updates persist. */
static char g_capture_window[128];
static int settings_valid(int w, int h);
static int settings_save(int w, int h);
static int settings_save_capture(const char *selector);
static void *restart_soon(void *arg);

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint64_t env_timeout_ms(const char *name, uint64_t def_ms, uint64_t min_ms, uint64_t max_ms) {
    const char *v = getenv(name);
    if (!v || !v[0]) return def_ms;
    char *ep = NULL;
    unsigned long long parsed = strtoull(v, &ep, 10);
    if (!ep || *ep != '\0' || parsed == 0) return def_ms;
    if (parsed < min_ms) return min_ms;
    if (parsed > max_ms) return max_ms;
    return (uint64_t)parsed;
}

static void app_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[trlinux] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void on_signal(int sig) {
    (void)sig;
    g_app.running = 0;
}

static void gen_token(char *out, size_t cap) {
    static const char hex[] = "0123456789abcdef";
    uint8_t buf[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof(buf));
        close(fd);
        if (n != (ssize_t)sizeof(buf)) {
            /* fallback */
            for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)(rand() ^ (now_ms() >> (i % 8)));
        }
    } else {
        srand((unsigned)time(NULL) ^ (unsigned)getpid());
        for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)rand();
    }
    size_t o = 0;
    for (size_t i = 0; i < sizeof(buf) && o + 2 < cap; i++) {
        out[o++] = hex[(buf[i] >> 4) & 0xf];
        out[o++] = hex[buf[i] & 0xf];
    }
    out[o] = '\0';
}

static size_t collect_host_ips(const app_t *app, const char **out, char buf[][64], size_t max_out) {
    size_t n = 0;
    if (app && app->bind_addr[0] && strcmp(app->bind_addr, "0.0.0.0") != 0) {
        if (n < max_out) {
            snprintf(buf[n], sizeof(buf[n]), "%s", app->bind_addr);
            out[n] = buf[n];
            n++;
        }
        return n;
    }
    /* wildcard bind: include loopback first, then non-loopback IPv4 interfaces */
    if (n < max_out) { strncpy(buf[n], "127.0.0.1", 63); buf[n][63] = '\0'; out[n] = buf[n]; n++; }

    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) != 0) return n;
    for (struct ifaddrs *ifa = ifas; ifa && n < max_out; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr) continue;
        if (ifa->ifa_addr->sa_family != AF_INET) continue;
        if (ifa->ifa_flags & IFF_LOOPBACK) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        char ip[64];
        if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;
        if (strncmp(ip, "169.254.", 8) == 0) continue;
        /* dedupe */
        int dup = 0;
        for (size_t i = 0; i < n; i++) if (strcmp(out[i], ip) == 0) { dup = 1; break; }
        if (dup) continue;
        snprintf(buf[n], sizeof(buf[n]), "%s", ip); out[n] = buf[n]; n++;
    }
    freeifaddrs(ifas);
    return n;
}

static int write_state_file(const app_t *app, pid_t pid) {
    if (!app->state_path[0]) return -1;
    char tmp[620];
    snprintf(tmp, sizeof(tmp), "%.590s.tmp.XXXXXX", app->state_path);
    int tfd = mkostemp(tmp, O_CLOEXEC);
    if (tfd < 0) return -1;
    (void)fchmod(tfd, 0600);
    FILE *f = fdopen(tfd, "w");
    if (!f) { close(tfd); unlink(tmp); return -1; }
    char esc_tok[256], esc_disp[128], esc_web[1024], esc_bind[128], esc_xauth[1200];
    json_escape(app->token, esc_tok, sizeof(esc_tok));
    json_escape(app->display_name, esc_disp, sizeof(esc_disp));
    json_escape(app->web_root, esc_web, sizeof(esc_web));
    json_escape(app->bind_addr, esc_bind, sizeof(esc_bind));
    json_escape(app->xauth_path, esc_xauth, sizeof(esc_xauth));
    fprintf(f,
            "{\n"
            "  \"pid\": %d,\n"
            "  \"port\": %u,\n"
            "  \"token\": \"%s\",\n"
            "  \"display\": \"%s\",\n"
            "  \"web_root\": \"%s\",\n"
            "  \"bind\": \"%s\",\n"
            "  \"xauthority\": \"%s\",\n"
            "  \"version\": \"%s\"\n"
            "}\n",
            (int)pid, (unsigned)app->port, esc_tok, esc_disp,
            esc_web, esc_bind, esc_xauth, TR_HOST_VERSION);
    fclose(f);
    if (rename(tmp, app->state_path) != 0) { unlink(tmp); return -1; }
    return 0;
}

static int read_state_file(const char *path, pid_t *pid, uint16_t *port, char *token, size_t token_cap,
                           char *display, size_t display_cap, char *bind_out, size_t bind_cap) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf)-1, f);
    fclose(f);
    buf[n] = '\0';
    /* minimal JSON parse */
    char *p;
    if (pid) { p = strstr(buf, "\"pid\""); if (p) { p = strchr(p, ':'); if (p) *pid = (pid_t)atoi(p+1); } }
    if (port) { p = strstr(buf, "\"port\""); if (p) { p = strchr(p, ':'); if (p) *port = (uint16_t)atoi(p+1); } }
    if (token && token_cap) {
        token[0] = '\0';
        p = strstr(buf, "\"token\"");
        if (p) { p = strchr(p, ':'); if (p) { p = strchr(p, '"'); if (p) { p++; char *e = strchr(p,'"'); if (e) { size_t l=(size_t)(e-p); if(l>=token_cap) l=token_cap-1; memcpy(token,p,l); token[l]='\0'; } } } }
    }
    if (display && display_cap) {
        display[0] = '\0';
        p = strstr(buf, "\"display\"");
        if (p) { p = strchr(p, ':'); if (p) { p = strchr(p, '"'); if (p) { p++; char *e = strchr(p,'"'); if (e) { size_t l=(size_t)(e-p); if(l>=display_cap) l=display_cap-1; memcpy(display,p,l); display[l]='\0'; } } } }
    }
    if (bind_out && bind_cap) {
        bind_out[0] = '\0';
        p = strstr(buf, "\"bind\"");
        if (p) { p = strchr(p, ':'); if (p) { p = strchr(p, '"'); if (p) { p++; char *e = strchr(p,'"'); if (e) { size_t l=(size_t)(e-p); if(l>=bind_cap) l=bind_cap-1; memcpy(bind_out,p,l); bind_out[l]='\0'; } } } }
    }
    return 0;
}

static int pid_alive(pid_t pid) {
    if (pid <= 0) return 0;
    return kill(pid, 0) == 0;
}

static void remove_state_file(const char *path) {
    if (path && path[0]) unlink(path);
}

static int xvfb_wait_ready(const char *display_name, int timeout_ms) {
    /* display ":97" -> socket /tmp/.X11-unix/X97 */
    const char *num = display_name;
    if (num[0] == ':') num++;
    char sock[128];
    snprintf(sock, sizeof(sock), "/tmp/.X11-unix/X%s", num);
    int waited = 0;
    while (waited < timeout_ms) {
        if (access(sock, F_OK) == 0) return 0;
        usleep(50000);
        waited += 50;
    }
    return -1;
}

static void xauth_put_be16(uint8_t **p, uint16_t v) {
    (*p)[0] = (uint8_t)((v >> 8) & 0xFFu);
    (*p)[1] = (uint8_t)(v & 0xFFu);
    *p += 2;
}

static void xauth_put_str(uint8_t **p, const void *s, size_t n) {
    xauth_put_be16(p, (uint16_t)n);
    if (n > 0) {
        memcpy(*p, s, n);
        *p += n;
    }
}

static int create_xvfb_xauth(app_t *app) {
    if (!app) return -1;
    app->xauth_path[0] = '\0';
    uint8_t cookie[16];
    int rfd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (rfd < 0) return -1;
    ssize_t rn = read(rfd, cookie, sizeof(cookie));
    close(rfd);
    if (rn != (ssize_t)sizeof(cookie)) return -1;

    char dir[512] = {0};
    const char *env = getenv("RUNTIME_DIRECTORY");
    if (!env || !env[0]) env = getenv("XDG_RUNTIME_DIR");
    if (!env || !env[0]) env = getenv("STATE_DIRECTORY");
    if (env && env[0]) {
        snprintf(dir, sizeof(dir), "%s", env);
        char *colon = strchr(dir, ':');
        if (colon) *colon = '\0';
    } else if (app->state_path[0]) {
        snprintf(dir, sizeof(dir), "%s", app->state_path);
        char *sl = strrchr(dir, '/');
        if (sl) *sl = '\0';
        else snprintf(dir, sizeof(dir), "/tmp");
    } else {
        snprintf(dir, sizeof(dir), "/tmp");
    }

    char tmpl[600];
    snprintf(tmpl, sizeof(tmpl), "%.540s/trlinux-xauth-XXXXXX", dir);
    int fd = mkostemp(tmpl, O_CLOEXEC);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0600);

    const char *num = app->display_name;
    if (num[0] == ':') num++;
    char disp_num[32];
    size_t dn = 0;
    while (num[dn] && num[dn] != '.' && dn + 1 < sizeof(disp_num)) {
        disp_num[dn] = num[dn];
        dn++;
    }
    disp_num[dn] = '\0';

    char host[128] = {0};
    if (gethostname(host, sizeof(host) - 1) != 0 || !host[0]) {
        snprintf(host, sizeof(host), "localhost");
    }
    const char *proto = "MIT-MAGIC-COOKIE-1";
    size_t proto_len = strlen(proto);

    uint8_t buf[512];
    uint8_t *p = buf;
    /* FamilyWild (65535) matches local unix socket connections regardless of hostname */
    xauth_put_be16(&p, 65535u);
    xauth_put_str(&p, "", 0);
    xauth_put_str(&p, disp_num, dn);
    xauth_put_str(&p, proto, proto_len);
    xauth_put_str(&p, cookie, sizeof(cookie));
    /* FamilyLocal (256) with local hostname for Xlib clients checking hostname match */
    xauth_put_be16(&p, 256u);
    xauth_put_str(&p, host, strlen(host));
    xauth_put_str(&p, disp_num, dn);
    xauth_put_str(&p, proto, proto_len);
    xauth_put_str(&p, cookie, sizeof(cookie));

    size_t total = (size_t)(p - buf);
    ssize_t wn = write(fd, buf, total);
    close(fd);
    if (wn != (ssize_t)total) {
        unlink(tmpl);
        return -1;
    }
    snprintf(app->xauth_path, sizeof(app->xauth_path), "%s", tmpl);
    return 0;
}

static pid_t xvfb_start(app_t *app, int width, int height, int *started_by_us) {
    const char *display_name = app->display_name;
    if (started_by_us) *started_by_us = 0;
    /* if already there, don't kill someone else's */
    if (xvfb_wait_ready(display_name, 0) == 0) {
        app_log("X display %s already present, reusing", display_name);
        return -1;
    }
    if (create_xvfb_xauth(app) != 0) {
        app_log("ERROR: failed to create Xauthority cookie for %s", display_name);
        return -1;
    }
    setenv("XAUTHORITY", app->xauth_path, 1);
    char screen[64];
    snprintf(screen, sizeof(screen), "%dx%dx24", width, height);
    pid_t pid = fork();
    if (pid < 0) {
        unlink(app->xauth_path);
        app->xauth_path[0] = '\0';
        return -1;
    }
    if (pid == 0) {
        /* child */
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); dup2(devnull, STDERR_FILENO); if (devnull>2) close(devnull); }
        /* detach a bit */
        setsid();
        execlp("Xvfb", "Xvfb", display_name, "-screen", "0", screen,
               "-nolisten", "tcp", "-auth", app->xauth_path, (char *)NULL);
        _exit(127);
    }
    /* parent: wait for readiness */
    if (xvfb_wait_ready(display_name, 3000) != 0) {
        app_log("Xvfb %s not ready after 3s (pid %d)", display_name, (int)pid);
        /* still return pid; maybe it becomes ready */
    } else {
        app_log("Xvfb started on %s (pid %d, xauth protected)", display_name, (int)pid);
    }
    if (started_by_us) *started_by_us = 1;
    return pid;
}

static void xvfb_stop(app_t *app) {
    if (!app) return;
    if (app->xvfb_started_by_us && app->xvfb_pid > 0) {
        kill(app->xvfb_pid, SIGTERM);
        /* reap */
        int reaped = 0;
        for (int i = 0; i < 20; i++) {
            int st = 0;
            pid_t r = waitpid(app->xvfb_pid, &st, WNOHANG);
            if (r == app->xvfb_pid) { reaped = 1; break; }
            usleep(50000);
        }
        if (!reaped) {
            kill(app->xvfb_pid, SIGKILL);
            waitpid(app->xvfb_pid, NULL, WNOHANG);
        }
        app->xvfb_pid = 0;
        app->xvfb_started_by_us = 0;
    }
    if (app->xauth_path[0]) {
        unlink(app->xauth_path);
        app->xauth_path[0] = '\0';
    }
}

/* T8: optional desktop session script (window manager / terminal / etc). */
static pid_t session_start(const char *script_path, const char *display_name) {
    if (!script_path || !script_path[0]) return 0;
    if (access(script_path, R_OK) != 0) {
        fprintf(stderr, "[trlinux] session script not found/readable: %s\n", script_path);
        return 0;
    }
    pid_t pid = fork();
    if (pid < 0) {
        perror("session fork");
        return 0;
    }
    if (pid == 0) {
        /* own process group so trlinux stop can terminate the whole session */
        setsid();
        setenv("DISPLAY", display_name, 1);
        /* Run the script as a program so its own #! line picks the
         * interpreter (the shipped session script is bash).  Only a
         * non-executable script is handed to /bin/sh. */
        if (access(script_path, X_OK) == 0) {
            execl(script_path, script_path, (char *)NULL);
        } else {
            fprintf(stderr, "[trlinux] session script not executable; running it with /bin/sh: %s\n", script_path);
            execl("/bin/sh", "sh", script_path, (char *)NULL);
        }
        _exit(127);
    }
    return pid;
}

static void session_stop(pid_t pid) {
    if (pid <= 0) return;
    /* SIGTERM the process group (setsid makes pid == pgid). */
    kill(-pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return;
        usleep(100000); /* up to 2s total */
    }
    kill(-pid, SIGKILL);
    waitpid(pid, NULL, WNOHANG);
}

/* ---------- refcounted tailrtc callback contexts & retire queue ---------- */

static void rtc_cb_leave(rtc_cb_ctx_t *ctx) {
    if (!ctx) return;
    if (__atomic_sub_fetch(&ctx->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
        free(ctx);
    }
}

static app_t *rtc_cb_enter(void *ud, uint64_t *out_gen) {
    rtc_cb_ctx_t *ctx = (rtc_cb_ctx_t *)ud;
    if (!ctx) return NULL;
    int old_rc = __atomic_load_n(&ctx->refcnt, __ATOMIC_ACQUIRE);
    while (old_rc > 0) {
        if (__atomic_compare_exchange_n(&ctx->refcnt, &old_rc, old_rc + 1,
                                        1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    if (old_rc <= 0) return NULL;
    app_t *app = __atomic_load_n(&ctx->app, __ATOMIC_ACQUIRE);
    uint64_t gen = __atomic_load_n(&ctx->gen, __ATOMIC_ACQUIRE);
    if (!app || gen != __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE)) {
        rtc_cb_leave(ctx);
        return NULL;
    }
    if (out_gen) *out_gen = gen;
    return app;
}

static void enqueue_rtc_retire(app_t *app, tailrtc_t *old_rtc, rtc_cb_ctx_t *old_ctx) {
    if (!app || (!old_rtc && !old_ctx)) return;
    rtc_retire_item_t *it = (rtc_retire_item_t *)calloc(1, sizeof(*it));
    if (!it) {
        /* OOM fallback: leak-safe ctx release after synchronous destroy if outside lock */
        if (old_ctx) rtc_cb_leave(old_ctx);
        return;
    }
    it->rtc = old_rtc;
    it->ctx = old_ctx;
    it->retired_ms = now_ms();
    it->next = NULL;
    pthread_mutex_lock(&app->retire_mu);
    if (app->retire_tail) app->retire_tail->next = it;
    else app->retire_head = it;
    app->retire_tail = it;
    pthread_mutex_unlock(&app->retire_mu);
}

/* Drain retired tailrtc_t handles on the main-loop thread strictly OUTSIDE
 * app->mu and app->rtc_mu (F-06), then age out retired callback contexts (F-14). */
static void drain_rtc_retire_queue(app_t *app, int force_all) {
    if (!app) return;
    rtc_retire_item_t *items = NULL;
    pthread_mutex_lock(&app->retire_mu);
    items = app->retire_head;
    app->retire_head = NULL;
    app->retire_tail = NULL;
    pthread_mutex_unlock(&app->retire_mu);

    while (items) {
        rtc_retire_item_t *it = items;
        items = it->next;
        if (it->rtc) {
            tailrtc_destroy(it->rtc);
            it->rtc = NULL;
        }
        if (it->ctx) {
            if (force_all) {
                rtc_cb_leave(it->ctx);
            } else {
                it->ctx->retired_ms = now_ms();
                pthread_mutex_lock(&app->retire_mu);
                it->ctx->next = app->retired_ctx_head;
                app->retired_ctx_head = it->ctx;
                app->retired_ctx_count++;
                pthread_mutex_unlock(&app->retire_mu);
            }
        }
        free(it);
    }

    uint64_t now = now_ms();
    rtc_cb_ctx_t *to_release = NULL;
    pthread_mutex_lock(&app->retire_mu);
    rtc_cb_ctx_t **pp = &app->retired_ctx_head;
    size_t idx = 0;
    while (*pp) {
        rtc_cb_ctx_t *cur = *pp;
        int expired = force_all || (now >= cur->retired_ms && (now - cur->retired_ms) >= 60000ull) || (idx >= 128u);
        if (expired) {
            *pp = cur->next;
            cur->next = to_release;
            to_release = cur;
            if (app->retired_ctx_count > 0) app->retired_ctx_count--;
        } else {
            pp = &cur->next;
            idx++;
        }
    }
    pthread_mutex_unlock(&app->retire_mu);

    while (to_release) {
        rtc_cb_ctx_t *c = to_release;
        to_release = c->next;
        c->next = NULL;
        rtc_cb_leave(c);
    }
}

/* Thread-safe tailrtc stats snapshot under app->rtc_mu (F-03). */
static int snapshot_rtc_stats(app_t *app, tailrtc_stats_t *out_st) {
    if (out_st) memset(out_st, 0, sizeof(*out_st));
    if (!app) return 0;
    int has_rtc = 0;
    pthread_mutex_lock(&app->rtc_mu);
    if (app->rtc) {
        if (out_st) tailrtc_get_stats(app->rtc, out_st);
        has_rtc = 1;
    }
    pthread_mutex_unlock(&app->rtc_mu);
    return has_rtc;
}

/* ---------- tailrtc callbacks (F-01 / F-07: all 6 use rtc_cb_ctx_t + gen events) ---------- */

static void on_connected(void *ud) {
    uint64_t gen = 0;
    app_t *app = rtc_cb_enter(ud, &gen);
    if (!app) return;
    uint64_t now = now_ms();
    __atomic_store_n(&app->connected_gen, gen, __ATOMIC_RELEASE);
    __atomic_store_n(&app->pending_connect_gen, gen, __ATOMIC_RELEASE);
    __atomic_store_n(&app->last_rtc_ok_ms, now, __ATOMIC_RELEASE);
    __atomic_store_n(&app->pending_idr_gen, gen, __ATOMIC_RELEASE);
    __atomic_store_n(&app->idr_retry_step, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&app->next_idr_retry_ms, now + 50ull, __ATOMIC_RELEASE);
    app_log("tailrtc: connected (gen=%llu)", (unsigned long long)gen);
    if (app->media) {
        tr_media_request_keyframe(app->media);
    }
    rtc_cb_leave((rtc_cb_ctx_t *)ud);
}

static void on_disconnected(void *ud) {
    uint64_t gen = 0;
    app_t *app = rtc_cb_enter(ud, &gen);
    if (!app) return;
    /* F-07: publish generation-stamped disconnect event only; never directly
     * hibernate global media here so a preempted old callback cannot kill a new session. */
    app_log("tailrtc: disconnected (gen=%llu)", (unsigned long long)gen);
    __atomic_store_n(&app->pending_disc_gen, gen, __ATOMIC_RELEASE);
    rtc_cb_leave((rtc_cb_ctx_t *)ud);
}

static void on_request_keyframe(void *ud) {
    uint64_t gen = 0;
    app_t *app = rtc_cb_enter(ud, &gen);
    if (!app) return;
    __atomic_store_n(&app->last_rtc_ok_ms, now_ms(), __ATOMIC_RELEASE);
    if (app->media) tr_media_request_keyframe(app->media);
    rtc_cb_leave((rtc_cb_ctx_t *)ud);
}

static void on_target_bitrate(void *ud, uint32_t bps) {
    uint64_t gen = 0;
    app_t *app = rtc_cb_enter(ud, &gen);
    if (!app) return;
    __atomic_store_n(&app->last_rtc_ok_ms, now_ms(), __ATOMIC_RELEASE);
    if (app->media) tr_media_set_target_bitrate(app->media, bps);
    rtc_cb_leave((rtc_cb_ctx_t *)ud);
}

static int parse_stream_cfg_mode(const char *s, tr_stream_cfg_mode_t *out) {
    if (!s || !s[0] || !out) return -1;
    if (strcmp(s, "h264") == 0) { *out = TR_STREAM_CFG_H264; return 0; }
    if (strcmp(s, "tiles") == 0) { *out = TR_STREAM_CFG_TILES; return 0; }
    if (strcmp(s, "h264-only") == 0) { *out = TR_STREAM_CFG_H264_ONLY; return 0; }
    return -1;
}

static tr_media_out_mode_t resolve_offer_stream_mode(tr_stream_cfg_mode_t cfg, const char *req_mode) {
    if (cfg == TR_STREAM_CFG_H264_ONLY) return TR_MEDIA_OUT_H264;
    if (!req_mode || !req_mode[0]) return TR_MEDIA_OUT_H264; /* Legacy clients without streamMode */
    if (strcmp(req_mode, "tiles") == 0) return TR_MEDIA_OUT_TILES;
    if (strcmp(req_mode, "h264") == 0) return TR_MEDIA_OUT_H264;
    if (strcmp(req_mode, "auto") == 0) {
        return (cfg == TR_STREAM_CFG_TILES) ? TR_MEDIA_OUT_TILES : TR_MEDIA_OUT_H264;
    }
    return TR_MEDIA_OUT_H264;
}

static void on_dc_open(void *ud, const char *label) {
    uint64_t gen = 0;
    app_t *app = rtc_cb_enter(ud, &gen);
    if (!app) return;
    __atomic_store_n(&app->last_rtc_ok_ms, now_ms(), __ATOMIC_RELEASE);
    app_log("datachannel open: %s (gen=%llu)", label ? label : "(null)", (unsigned long long)gen);
    if (label && strcmp(label, "tiles") == 0) {
        if (!tiles_state_cas(app, gen, TR_TILES_ST_PENDING, TR_TILES_ST_ACTIVE)) {
            app_log("ignoring tiles datachannel open (gen=%llu state=%u)",
                    (unsigned long long)gen, (unsigned)tiles_state_get(app, gen));
            rtc_cb_leave((rtc_cb_ctx_t *)ud);
            return;
        }
        __atomic_store_n(&app->tiles_dc_open_gen, gen, __ATOMIC_RELEASE);
        __atomic_store_n(&app->tiles_last_sent_seq, 0u, __ATOMIC_RELEASE);
        tiles_ack_reset(app, gen);
        __atomic_store_n(&app->tiles_bp_active, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->tiles_bp_since_ms, 0ull, __ATOMIC_RELEASE);
        if (app->media &&
            __atomic_load_n(&app->active_stream_mode, __ATOMIC_ACQUIRE) == TR_MEDIA_OUT_TILES) {
            tr_media_reset_tile_session(app->media);
            tr_media_notify_send_ready(app->media);
        }
    } else if (label && strcmp(label, "input") == 0) {
        if (__atomic_load_n(&app->client_wants_cursor_msg, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&app->pending_cursor_embedded_gen, gen, __ATOMIC_RELEASE);
        }
    }
    rtc_cb_leave((rtc_cb_ctx_t *)ud);
}

/* Minimal keycode mapping for XTest (from JS code names) */
typedef struct { const char *name; unsigned int keysym; } keymap_t;
static const keymap_t g_keymap[] = {
    {"Escape",0xff1b},{"Enter",0xff0d},{"Return",0xff0d},{"Tab",0xff09},{"Backspace",0xff08},
    {"Space",0x0020},{"Minus",0x002d},{"Equal",0x003d},{"BracketLeft",0x005b},{"BracketRight",0x005d},
    {"Backslash",0x005c},{"Semicolon",0x003b},{"Quote",0x0027},{"Backquote",0x0060},
    {"Comma",0x002c},{"Period",0x002e},{"Slash",0x002f},
    {"ArrowLeft",0xff51},{"ArrowUp",0xff52},{"ArrowRight",0xff53},{"ArrowDown",0xff54},
    {"Home",0xff50},{"End",0xff57},{"PageUp",0xff55},{"PageDown",0xff56},{"Insert",0xff63},{"Delete",0xffff},
    {"CapsLock",0xffe5},{"ShiftLeft",0xffe1},{"ShiftRight",0xffe2},
    {"ControlLeft",0xffe3},{"ControlRight",0xffe4},{"AltLeft",0xffe9},{"AltRight",0xffea},
    {"MetaLeft",0xffeb},{"MetaRight",0xffec},
    {"F1",0xffbe},{"F2",0xffbf},{"F3",0xffc0},{"F4",0xffc1},{"F5",0xffc2},{"F6",0xffc3},
    {"F7",0xffc4},{"F8",0xffc5},{"F9",0xffc6},{"F10",0xffc7},{"F11",0xffc8},{"F12",0xffc9},
    {"Numpad0",0xffb0},{"Numpad1",0xffb1},{"Numpad2",0xffb2},{"Numpad3",0xffb3},{"Numpad4",0xffb4},
    {"Numpad5",0xffb5},{"Numpad6",0xffb6},{"Numpad7",0xffb7},{"Numpad8",0xffb8},{"Numpad9",0xffb9},
    {"NumpadEnter",0xff8d},{"NumpadAdd",0xffab},{"NumpadSubtract",0xffad},{"NumpadMultiply",0xffaa},
    {"NumpadDivide",0xffaf},{"NumpadDecimal",0xffae},
    {NULL,0}
};

static unsigned int keysym_from_code(const char *code) {
    if (!code || !code[0]) return 0;
    for (const keymap_t *k = g_keymap; k->name; k++) if (strcmp(code, k->name) == 0) return k->keysym;
    if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
        return (unsigned int)(code[3] - 'A' + 'a'); /* lowercase keysym */
    }
    if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
        return (unsigned int)code[5];
    }
    if (code[0] && !code[1]) return (unsigned int)(unsigned char)code[0];
    return 0;
}

/* Viewer pointer coords are fractions of the CAPTURED frame; map them onto
 * the capture rect in root coordinates (window mode: window content bounds;
 * desktop mode: (0,0,cap_w,cap_h) = legacy behavior). Output is clamped to
 * the rect so stray input can never click outside the streamed area. */
static void input_capture_rect(app_t *app, int *rx, int *ry, int *rw, int *rh) {
    int x = 0, y = 0, w = 0, h = 0;
    if (app->media) tr_media_get_capture_bounds(app->media, &x, &y, &w, &h);
    if (w <= 0 || h <= 0) { w = 1920; h = 1080; }
    *rx = x; *ry = y; *rw = w; *rh = h;
}

static double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }
static int clamp_to_rect(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void release_x11_modifiers_safe(app_t *app) {
    if (!app || !app->x11) return;
    pthread_mutex_lock(&app->input_mu);
    x11_text_release_all_modifiers(app->x11);
    pthread_mutex_unlock(&app->input_mu);
}

static uint32_t read_le32_unaligned(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void handle_input_binary(app_t *app, const uint8_t *data, size_t len) {
    if (!app->input || len < 2) return;
    int rx = 0, ry = 0, rw = 1920, rh = 1080;
    input_capture_rect(app, &rx, &ry, &rw, &rh);
    pthread_mutex_lock(&app->input_mu);
    uint8_t type = data[0];
    switch (type) {
    case 0x01: /* mouse move */
        if (len >= 10) {
            uint32_t seq = read_le32_unaligned(data + 6);
            if (seq != 0 && app->has_pointer_seq && (int32_t)(seq - app->last_pointer_seq) <= 0) {
                break;
            }
            if (seq != 0) {
                app->last_pointer_seq = seq;
                app->has_pointer_seq = 1;
            }
            uint16_t nx = (uint16_t)(data[2] | ((uint16_t)data[3] << 8));
            uint16_t ny = (uint16_t)(data[4] | ((uint16_t)data[5] << 8));
            int x = clamp_to_rect(rx + (int)((nx / 65535.0) * (rw > 0 ? rw - 1 : 0)), rx, rx + rw - 1);
            int y = clamp_to_rect(ry + (int)((ny / 65535.0) * (rh > 0 ? rh - 1 : 0)), ry, ry + rh - 1);
            tr_input_xtest_mouse_move(app->input, x, y);
            if (app->media) tr_media_notify_cursor_move(app->media);
        }
        break;
    case 0x02: /* mouse down */
    case 0x03: /* mouse up */
        if (len >= 7) {
            if (len >= 11) {
                uint32_t seq = read_le32_unaligned(data + 7);
                if (seq != 0) {
                    app->last_pointer_seq = seq;
                    app->has_pointer_seq = 1;
                }
            }
            uint8_t btn = data[2];
            uint16_t nx = (uint16_t)(data[3] | ((uint16_t)data[4] << 8));
            uint16_t ny = (uint16_t)(data[5] | ((uint16_t)data[6] << 8));
            int x = clamp_to_rect(rx + (int)((nx / 65535.0) * (rw > 0 ? rw - 1 : 0)), rx, rx + rw - 1);
            int y = clamp_to_rect(ry + (int)((ny / 65535.0) * (rh > 0 ? rh - 1 : 0)), ry, ry + rh - 1);
            unsigned int xbtn = 1;
            if (btn == 1) xbtn = 2; /* middle */
            else if (btn == 2) xbtn = 3; /* right */
            else xbtn = 1; /* left */
            tr_input_xtest_mouse_move(app->input, x, y);
            tr_input_xtest_mouse_button(app->input, xbtn, type == 0x02 ? 1 : 0);
            if (app->media) tr_media_notify_cursor_move(app->media);
        }
        break;
    case 0x04: /* wheel */
        if (len >= 15) {
            uint16_t nx = (uint16_t)(data[3] | ((uint16_t)data[4] << 8));
            uint16_t ny = (uint16_t)(data[5] | ((uint16_t)data[6] << 8));
            if (nx != 0 || ny != 0) {
                int x = clamp_to_rect(rx + (int)((nx / 65535.0) * (rw > 0 ? rw - 1 : 0)), rx, rx + rw - 1);
                int y = clamp_to_rect(ry + (int)((ny / 65535.0) * (rh > 0 ? rh - 1 : 0)), ry, ry + rh - 1);
                tr_input_xtest_mouse_move(app->input, x, y);
                if (app->media) tr_media_notify_cursor_move(app->media);
            }
            float dx = 0.0f, dy = 0.0f;
            memcpy(&dx, data + 7, 4);
            memcpy(&dy, data + 11, 4);
            app->wheel_acc_y += dy / 30.0f;
            int ty = (int)app->wheel_acc_y;
            if (ty != 0) app->wheel_acc_y -= (float)ty;
            if (ty < -20) ty = -20;
            if (ty > 20) ty = 20;
            if (ty < 0) {
                for (int i = 0; i < -ty; i++) { tr_input_xtest_mouse_button(app->input, 4, 1); tr_input_xtest_mouse_button(app->input, 4, 0); }
            } else if (ty > 0) {
                for (int i = 0; i < ty; i++) { tr_input_xtest_mouse_button(app->input, 5, 1); tr_input_xtest_mouse_button(app->input, 5, 0); }
            }
            app->wheel_acc_x += dx / 30.0f;
            int tx = (int)app->wheel_acc_x;
            if (tx != 0) app->wheel_acc_x -= (float)tx;
            if (tx < -20) tx = -20;
            if (tx > 20) tx = 20;
            if (tx < 0) {
                for (int i = 0; i < -tx; i++) { tr_input_xtest_mouse_button(app->input, 6, 1); tr_input_xtest_mouse_button(app->input, 6, 0); }
            } else if (tx > 0) {
                for (int i = 0; i < tx; i++) { tr_input_xtest_mouse_button(app->input, 7, 1); tr_input_xtest_mouse_button(app->input, 7, 0); }
            }
        }
        break;
    case 0x05: /* key down */
    case 0x06: /* key up */
        if (len >= 4) {
            uint8_t code_len = data[3];
            if ((size_t)4 + code_len <= len && code_len > 0) {
                char code[256];
                memcpy(code, data + 4, code_len);
                code[code_len] = '\0';
                if (app->x11) {
                    unsigned int mods = data[1];
                    int repeat = data[2] ? 1 : 0;
                    x11_text_key(app->x11, type == 0x05 ? "down" : "up", code, mods, repeat);
                } else {
                    unsigned int ks = keysym_from_code(code);
                    if (ks) tr_input_xtest_key(app->input, ks, type == 0x05 ? 1 : 0);
                }
            }
        }
        break;
    default:
        break;
    }
    pthread_mutex_unlock(&app->input_mu);
}

/* very small JSON field extractor: finds "key":"value" or "key":number */
static int json_get_string(const char *json, const char *key, char *out, size_t cap) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p) return -1;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return -1;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) {
        if (*p == '\\' && p[1]) {
            char esc = p[1];
            if (esc == 'n') { out[o++] = '\n'; p += 2; }
            else if (esc == 'r') { out[o++] = '\r'; p += 2; }
            else if (esc == 't') { out[o++] = '\t'; p += 2; }
            else if (esc == '"') { out[o++] = '"'; p += 2; }
            else if (esc == '\\') { out[o++] = '\\'; p += 2; }
            else { out[o++] = esc; p += 2; }
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return 0;
}

static double json_get_number(const char *json, const char *key, double defv) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return defv;
    p = strchr(p + strlen(pat), ':');
    if (!p) return defv;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if ((*p < '0' || *p > '9') && *p != '-' && *p != '.') return defv;
    return strtod(p, NULL);
}

static int json_get_bool(const char *json, const char *key, int defv) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return defv;
    p = strchr(p + strlen(pat), ':');
    if (!p) return defv;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (strncmp(p, "true", 4) == 0) return 1;
    if (strncmp(p, "false", 5) == 0) return 0;
    return defv;
}

static void handle_input_json(app_t *app, const char *msg, size_t len) {
    if (!app->input && !app->x11) return;
    char type[64] = {0};
    char buf[8192];
    size_t n = len < sizeof(buf)-1 ? len : sizeof(buf)-1;
    memcpy(buf, msg, n); buf[n] = '\0';
    if (json_get_string(buf, "type", type, sizeof(type)) != 0) return;
    int rx = 0, ry = 0, rw = 1920, rh = 1080;
    input_capture_rect(app, &rx, &ry, &rw, &rh);
    pthread_mutex_lock(&app->input_mu);
    if (strcmp(type, "mouse_move") == 0 || strcmp(type, "mousemove") == 0) {
        double x = clamp01(json_get_number(buf, "x", 0));
        double y = clamp01(json_get_number(buf, "y", 0));
        int px = clamp_to_rect(rx + (int)(x * (rw - 1)), rx, rx + rw - 1);
        int py = clamp_to_rect(ry + (int)(y * (rh - 1)), ry, ry + rh - 1);
        if (app->input) {
            tr_input_xtest_mouse_move(app->input, px, py);
            if (app->media) tr_media_notify_cursor_move(app->media);
        }
    } else if (strcmp(type, "mouse_down") == 0 || strcmp(type, "mousedown") == 0) {
        double x = clamp01(json_get_number(buf, "x", 0));
        double y = clamp01(json_get_number(buf, "y", 0));
        int btn = (int)json_get_number(buf, "button", 0);
        unsigned int xbtn = (btn==2)?3:((btn==1)?2:1);
        int px = clamp_to_rect(rx + (int)(x * (rw - 1)), rx, rx + rw - 1);
        int py = clamp_to_rect(ry + (int)(y * (rh - 1)), ry, ry + rh - 1);
        if (app->input) {
            tr_input_xtest_mouse_move(app->input, px, py);
            tr_input_xtest_mouse_button(app->input, xbtn, 1);
            if (app->media) tr_media_notify_cursor_move(app->media);
        }
    } else if (strcmp(type, "mouse_up") == 0 || strcmp(type, "mouseup") == 0) {
        double x = clamp01(json_get_number(buf, "x", 0));
        double y = clamp01(json_get_number(buf, "y", 0));
        int btn = (int)json_get_number(buf, "button", 0);
        unsigned int xbtn = (btn==2)?3:((btn==1)?2:1);
        int px = clamp_to_rect(rx + (int)(x * (rw - 1)), rx, rx + rw - 1);
        int py = clamp_to_rect(ry + (int)(y * (rh - 1)), ry, ry + rh - 1);
        if (app->input) {
            tr_input_xtest_mouse_move(app->input, px, py);
            tr_input_xtest_mouse_button(app->input, xbtn, 0);
            if (app->media) tr_media_notify_cursor_move(app->media);
        }
    } else if (strcmp(type, "click") == 0) {
        double x = clamp01(json_get_number(buf, "x", 0));
        double y = clamp01(json_get_number(buf, "y", 0));
        int btn = (int)json_get_number(buf, "button", 0);
        unsigned int xbtn = (btn==2)?3:((btn==1)?2:1);
        int px = clamp_to_rect(rx + (int)(x * (rw - 1)), rx, rx + rw - 1);
        int py = clamp_to_rect(ry + (int)(y * (rh - 1)), ry, ry + rh - 1);
        if (app->input) {
            tr_input_xtest_mouse_move(app->input, px, py);
            tr_input_xtest_mouse_button(app->input, xbtn, 1);
            tr_input_xtest_mouse_button(app->input, xbtn, 0);
            if (app->media) tr_media_notify_cursor_move(app->media);
        }
    } else if (strcmp(type, "text") == 0) {
        /* Finished text from viewer IME / soft keyboard -> inject via x11_text.
         * Use tr_clipboard_json_get_string to decode \uXXXX and emoji surrogates. */
        if (app->x11) {
            char text[6144];
            if (tr_clipboard_json_get_string(buf, "text", text, sizeof(text)) == 0 && text[0]) {
                x11_text_send_text(app->x11, text, strlen(text));
            }
        }
    } else if (strcmp(type, "key") == 0) {
        if (app->x11) {
            char action[16] = {0};
            char code[128] = {0};
            if (json_get_string(buf, "action", action, sizeof(action)) == 0 &&
                json_get_string(buf, "code", code, sizeof(code)) == 0 && code[0]) {
                unsigned int mods = (unsigned int)json_get_number(buf, "modifiers", 0);
                int repeat = json_get_number(buf, "repeat", 0) != 0.0;
                x11_text_key(app->x11, action, code, mods, repeat);
            }
        }
    } else if (strcmp(type, "key_down") == 0 || strcmp(type, "keydown") == 0) {
        char code[128] = {0}; json_get_string(buf, "code", code, sizeof(code));
        if (app->x11 && code[0]) {
            x11_text_key(app->x11, "down", code, 0, 0);
        } else if (app->input) {
            unsigned int ks = keysym_from_code(code);
            if (ks) tr_input_xtest_key(app->input, ks, 1);
        }
    } else if (strcmp(type, "key_up") == 0 || strcmp(type, "keyup") == 0) {
        char code[128] = {0}; json_get_string(buf, "code", code, sizeof(code));
        if (app->x11 && code[0]) {
            x11_text_key(app->x11, "up", code, 0, 0);
        } else if (app->input) {
            unsigned int ks = keysym_from_code(code);
            if (ks) tr_input_xtest_key(app->input, ks, 0);
        }
    }
    pthread_mutex_unlock(&app->input_mu);
}

static void input_worker_enqueue(app_t *app, int is_json, const uint8_t *data, size_t len) {
    if (!app || !data || len == 0 || len > 8192u) return;
    pthread_mutex_lock(&app->input_q_mu);
    if (app->input_q_stop) {
        pthread_mutex_unlock(&app->input_q_mu);
        return;
    }
    /* Coalesce consecutive binary mouse moves at the tail of the queue */
    if (!is_json && data[0] == 0x01 && len <= sizeof(app->input_q[0].small) && app->input_q_count > 0) {
        size_t last = (app->input_q_tail + TR_INPUT_Q_CAP - 1u) % TR_INPUT_Q_CAP;
        tr_input_ev_t *prev = &app->input_q[last];
        if (!prev->is_json && !prev->heap && prev->len >= 1 && prev->small[0] == 0x01) {
            memcpy(prev->small, data, len);
            prev->len = len;
            pthread_mutex_unlock(&app->input_q_mu);
            return;
        }
    }
    if (app->input_q_count >= TR_INPUT_Q_CAP) {
        /* Queue full: drop oldest item to keep queue bounded */
        tr_input_ev_t *old = &app->input_q[app->input_q_head];
        free(old->heap);
        old->heap = NULL;
        app->input_q_head = (app->input_q_head + 1u) % TR_INPUT_Q_CAP;
        app->input_q_count--;
    }
    tr_input_ev_t *ev = &app->input_q[app->input_q_tail];
    ev->is_json = is_json;
    ev->len = len;
    ev->heap = NULL;
    if (len <= sizeof(ev->small)) {
        memcpy(ev->small, data, len);
    } else {
        ev->heap = (uint8_t *)malloc(len);
        if (!ev->heap) {
            pthread_mutex_unlock(&app->input_q_mu);
            return;
        }
        memcpy(ev->heap, data, len);
    }
    app->input_q_tail = (app->input_q_tail + 1u) % TR_INPUT_Q_CAP;
    app->input_q_count++;
    pthread_cond_signal(&app->input_q_cv);
    pthread_mutex_unlock(&app->input_q_mu);
}

static void *input_worker_main(void *arg) {
    app_t *app = (app_t *)arg;
    for (;;) {
        pthread_mutex_lock(&app->input_q_mu);
        while (app->input_q_count == 0 && !app->input_q_stop) {
            pthread_cond_wait(&app->input_q_cv, &app->input_q_mu);
        }
        if (app->input_q_count == 0 && app->input_q_stop) {
            pthread_mutex_unlock(&app->input_q_mu);
            break;
        }
        tr_input_ev_t ev = app->input_q[app->input_q_head];
        app->input_q[app->input_q_head].heap = NULL;
        app->input_q_head = (app->input_q_head + 1u) % TR_INPUT_Q_CAP;
        app->input_q_count--;
        pthread_mutex_unlock(&app->input_q_mu);

        const uint8_t *payload = ev.heap ? ev.heap : ev.small;
        if (ev.is_json) {
            handle_input_json(app, (const char *)payload, ev.len);
        } else {
            handle_input_binary(app, payload, ev.len);
        }
        free(ev.heap);
    }
    return NULL;
}

static void input_worker_start(app_t *app) {
    pthread_mutex_lock(&app->input_q_mu);
    app->input_q_stop = 0;
    app->input_q_head = 0;
    app->input_q_tail = 0;
    app->input_q_count = 0;
    pthread_mutex_unlock(&app->input_q_mu);
    if (pthread_create(&app->input_thread, NULL, input_worker_main, app) == 0) {
        app->input_thread_started = 1;
    }
}

static void input_worker_stop(app_t *app) {
    if (!app || !app->input_thread_started) return;
    pthread_mutex_lock(&app->input_q_mu);
    app->input_q_stop = 1;
    pthread_cond_broadcast(&app->input_q_cv);
    pthread_mutex_unlock(&app->input_q_mu);
    pthread_join(app->input_thread, NULL);
    app->input_thread_started = 0;
    pthread_mutex_lock(&app->input_q_mu);
    while (app->input_q_count > 0) {
        tr_input_ev_t *ev = &app->input_q[app->input_q_head];
        free(ev->heap);
        ev->heap = NULL;
        app->input_q_head = (app->input_q_head + 1u) % TR_INPUT_Q_CAP;
        app->input_q_count--;
    }
    pthread_mutex_unlock(&app->input_q_mu);
}

static void on_dc_message(void *ud, const uint8_t *data, size_t len) {
    /* F-01 BLOCKER fix: extract app_t via refcounted rtc_cb_ctx_t + active generation check */
    uint64_t gen = 0;
    app_t *app = rtc_cb_enter(ud, &gen);
    if (!app) return;
    if (data && len > 0 && __atomic_load_n(&app->pending_disc_gen, __ATOMIC_ACQUIRE) != gen) {
        /* Lock-free TACK fast path (8 bytes: "TACK" + frame_seq LE) */
        uint32_t ack_seq = 0;
        if (len == 8u && tr_tile_parse_tack(data, len, &ack_seq) == 0) {
            tiles_ack_advance(app, gen, ack_seq);
            __atomic_store_n(&app->last_rtc_ok_ms, now_ms(), __ATOMIC_RELEASE);
            if (app->media) tr_media_notify_send_ready(app->media);
            rtc_cb_leave((rtc_cb_ctx_t *)ud);
            return;
        }
        __atomic_store_n(&app->last_rtc_ok_ms, now_ms(), __ATOMIC_RELEASE);
        if (len == 16u && memcmp(data, "request-keyframe", 16u) == 0) {
            if (app->media) tr_media_request_keyframe(app->media);
        } else if (data[0] >= 0x01 && data[0] <= 0x06) {
            input_worker_enqueue(app, 0, data, len);
        } else if (data[0] == '{') {
            input_worker_enqueue(app, 1, data, len);
        }
    }
    rtc_cb_leave((rtc_cb_ctx_t *)ud);
}

static int on_tile_packet(void *user, const uint8_t *pkt, size_t pkt_len,
                          int is_keyframe, uint32_t frame_seq,
                          uint16_t pkt_idx, uint16_t pkt_cnt) {
    app_t *app = (app_t *)user;
    if (!app || !pkt || pkt_len == 0) return -1;
    if (!__atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE)) return -2;
    if (__atomic_load_n(&app->active_stream_mode, __ATOMIC_ACQUIRE) != TR_MEDIA_OUT_TILES) {
        return -2;
    }

    int rc = -2;
    uint64_t send_gen = 0;
    pthread_mutex_lock(&app->rtc_mu);
    uint64_t agen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
    uint64_t dgen = __atomic_load_n(&app->pending_disc_gen, __ATOMIC_ACQUIRE);
    if (app->rtc &&
        __atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE) &&
        app->rtc_gen == agen &&
        dgen != agen) {
        send_gen = agen;
        rc = tailrtc_send_datachannel_binary(app->rtc, "tiles", pkt, pkt_len);
    }
    pthread_mutex_unlock(&app->rtc_mu);

    if (rc == 0) {
        uint64_t now = now_ms();
        __atomic_fetch_add(&app->tiles_packets_sent, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&app->tiles_bytes_sent, (uint64_t)pkt_len, __ATOMIC_RELAXED);
        __atomic_fetch_add(&app->bytes_in, (uint64_t)pkt_len, __ATOMIC_RELAXED);
        __atomic_store_n(&app->last_rtc_ok_ms, now, __ATOMIC_RELEASE);
        if ((uint32_t)pkt_idx + 1u == (uint32_t)pkt_cnt) {
            __atomic_store_n(&app->tiles_last_sent_seq, frame_seq, __ATOMIC_RELEASE);
            __atomic_fetch_add(&app->tiles_frames_sent, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&app->frames_in, 1, __ATOMIC_RELAXED);
            if (is_keyframe && __atomic_load_n(&app->connected_gen, __ATOMIC_ACQUIRE) == send_gen) {
                __atomic_store_n(&app->sent_video_gen, send_gen, __ATOMIC_RELEASE);
                uint64_t expected_p = send_gen;
                (void)__atomic_compare_exchange_n(&app->pending_idr_gen, &expected_p, 0,
                                                  0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            }
        }
    }
    return rc;
}

static int can_send_tiles(void *user, int *out_want_rgb565, uint32_t *out_pkt_cap) {
    app_t *app = (app_t *)user;
    if (out_pkt_cap) *out_pkt_cap = (uint32_t)TR_TILE_DEFAULT_PKT_CAP;
    if (out_want_rgb565) *out_want_rgb565 = 0;
    if (!app) return 0;
    if (!__atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE)) return 0;
    if (__atomic_load_n(&app->active_stream_mode, __ATOMIC_ACQUIRE) != TR_MEDIA_OUT_TILES) return 0;

    uint64_t agen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
    if (agen == 0 ||
        tiles_state_get(app, agen) != TR_TILES_ST_ACTIVE ||
        __atomic_load_n(&app->tiles_dc_open_gen, __ATOMIC_ACQUIRE) != agen) {
        return 0;
    }

    size_t buffered = 0;
    size_t max_msg = TR_TILE_DEFAULT_PKT_CAP;
    int has_rtc = 0;
    if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
        uint64_t dgen = __atomic_load_n(&app->pending_disc_gen, __ATOMIC_ACQUIRE);
        if (app->rtc && app->rtc_gen == agen && dgen != agen) {
            has_rtc = 1;
            buffered = tailrtc_datachannel_buffered_bytes(app->rtc);
            max_msg = tailrtc_datachannel_max_message_size(app->rtc);
        }
        pthread_mutex_unlock(&app->rtc_mu);
    } else {
        return 0;
    }
    if (!has_rtc) return 0;

    if (max_msg > 0 && max_msg < TR_TILE_MIN_PEER_MSG_SIZE) {
        __atomic_store_n(&app->tiles_small_mtu_gen, agen, __ATOMIC_RELEASE);
        return 0;
    }

    if (out_pkt_cap) {
        size_t cap = (max_msg > 0 && max_msg < TR_TILE_DEFAULT_PKT_CAP)
                     ? max_msg : TR_TILE_DEFAULT_PKT_CAP;
        *out_pkt_cap = (uint32_t)cap;
    }

    uint64_t now = now_ms();

    /* SCTP buffered bytes watermark hysteresis (256 KiB pause / 128 KiB resume) */
    int bp = __atomic_load_n(&app->tiles_bp_active, __ATOMIC_ACQUIRE);
    if (bp) {
        if (buffered <= 131072u) {
            __atomic_store_n(&app->tiles_bp_active, 0, __ATOMIC_RELEASE);
            bp = 0;
        }
    } else {
        if (buffered >= 262144u) {
            __atomic_store_n(&app->tiles_bp_active, 1, __ATOMIC_RELEASE);
            bp = 1;
            uint64_t last_b = __atomic_load_n(&app->tiles_last_bp_burst_ms, __ATOMIC_ACQUIRE);
            if (last_b > 0 && now >= last_b && (now - last_b) <= 500ull) {
                uint32_t cnt = __atomic_add_fetch(&app->tiles_bp_burst_count, 1u, __ATOMIC_ACQ_REL);
                if (cnt >= 3u) {
                    __atomic_store_n(&app->tiles_rgb565_until_ms, now + 2000ull, __ATOMIC_RELEASE);
                }
            } else {
                __atomic_store_n(&app->tiles_last_bp_burst_ms, now, __ATOMIC_RELEASE);
                __atomic_store_n(&app->tiles_bp_burst_count, 1u, __ATOMIC_RELEASE);
            }
        }
    }
    if (bp) return 0;

    /* TACK in-flight window (max 2 unacked frames, 250ms deadlock release) */
    uint32_t last_sent = __atomic_load_n(&app->tiles_last_sent_seq, __ATOMIC_ACQUIRE);
    uint32_t acked = tiles_ack_get(app, agen);
    uint32_t inflight = (uint32_t)(last_sent - acked);
    if (inflight >= 2u) {
        uint64_t since = __atomic_load_n(&app->tiles_bp_since_ms, __ATOMIC_ACQUIRE);
        if (since == 0) {
            __atomic_store_n(&app->tiles_bp_since_ms, now, __ATOMIC_RELEASE);
            return 0;
        }
        if (now >= since && (now - since) < 250ull) {
            return 0;
        }
        /* Deadlock release: permit one frame and re-arm 250ms timer */
        __atomic_store_n(&app->tiles_bp_since_ms, now, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&app->tiles_bp_since_ms, 0ull, __ATOMIC_RELEASE);
    }

    if (out_want_rgb565) {
        int ds = __atomic_load_n(&app->tiles_data_saver, __ATOMIC_ACQUIRE);
        uint64_t until = __atomic_load_n(&app->tiles_rgb565_until_ms, __ATOMIC_ACQUIRE);
        *out_want_rgb565 = (ds || (until > 0 && now < until)) ? 1 : 0;
    }
    return 1;
}

static void on_cursor_shape(void *user, const char *css_cursor) {
    app_t *app = (app_t *)user;
    if (!app || !css_cursor || !css_cursor[0]) return;
    if (!__atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&app->active_stream_mode, __ATOMIC_ACQUIRE) != TR_MEDIA_OUT_TILES) return;

    char msg[128];
    int n = snprintf(msg, sizeof(msg), "{\"type\":\"cursor-shape\",\"cursor\":\"%s\"}", css_cursor);
    if (n <= 0 || (size_t)n >= sizeof(msg)) return;

    if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
        uint64_t agen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
        uint64_t dgen = __atomic_load_n(&app->pending_disc_gen, __ATOMIC_ACQUIRE);
        if (app->rtc && app->rtc_gen == agen && dgen != agen) {
            (void)tailrtc_send_datachannel(app->rtc, msg, (size_t)n);
        }
        pthread_mutex_unlock(&app->rtc_mu);
    }
}

static void on_media_frame(void *user, const tr_media_frame *f) {
    app_t *app = (app_t *)user;
    if (!app || !f || !f->data || f->len == 0) return;
    if (!__atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE)) return;

    tailrtc_video_frame_t vf;
    memset(&vf, 0, sizeof(vf));
    vf.codec = TAILRTC_CODEC_H264;
    vf.data = f->data;
    vf.len = f->len;
    vf.is_avcc = 0; /* AnnexB */
    vf.rtp_timestamp_90khz = f->pts_90khz;
    vf.is_keyframe = f->is_keyframe;
    vf.sps = f->sps;
    vf.sps_len = f->sps_len;
    vf.pps = f->pps;
    vf.pps_len = f->pps_len;

    int r = -1;
    int attempted = 0;
    uint64_t send_gen = 0;

    /* P0-06: block on rtc_mu (leaf lock, <20us ring copy) so encoded P-frames are never dropped */
    pthread_mutex_lock(&app->rtc_mu);
    {
        uint64_t agen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
        uint64_t dgen = __atomic_load_n(&app->pending_disc_gen, __ATOMIC_ACQUIRE);
        if (app->rtc &&
            __atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE) &&
            app->rtc_gen == agen &&
            dgen != agen) {
            send_gen = agen;
            attempted = 1;
            r = tailrtc_send_video_frame_ex(app->rtc, &vf);
        }
    }
    pthread_mutex_unlock(&app->rtc_mu);

    if (attempted && r >= 0) {
        uint64_t now = now_ms();
        __atomic_fetch_add(&app->frames_in, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&app->bytes_in, (uint64_t)f->len, __ATOMIC_RELAXED);
        __atomic_store_n(&app->last_rtc_ok_ms, now, __ATOMIC_RELEASE);
        if (f->is_keyframe && __atomic_load_n(&app->connected_gen, __ATOMIC_ACQUIRE) == send_gen) {
            __atomic_store_n(&app->sent_video_gen, send_gen, __ATOMIC_RELEASE);
            uint64_t expected_p = send_gen;
            (void)__atomic_compare_exchange_n(&app->pending_idr_gen, &expected_p, 0,
                                              0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        }
    } else if (__atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE)) {
        if (attempted && r < 0 && app->media) {
            /* Dropped frame breaks inter-prediction chain; request fresh IDR immediately */
            tr_media_request_keyframe(app->media);
        }
        /* F-02: arm 50/100/250ms backoff IDR retry so static desktop never stays black. */
        uint64_t agen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
        if (agen > 0 && (f->is_keyframe || __atomic_load_n(&app->sent_video_gen, __ATOMIC_ACQUIRE) != agen)) {
            uint64_t prev_p = __atomic_exchange_n(&app->pending_idr_gen, agen, __ATOMIC_ACQ_REL);
            if (prev_p != agen) {
                __atomic_store_n(&app->idr_retry_step, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&app->next_idr_retry_ms, now_ms() + 50ull, __ATOMIC_RELEASE);
            }
        }
    }
}

static void on_media_log(void *user, const char *msg) {
    (void)user;
    fprintf(stderr, "[tr_media] %s\n", msg);
}

static void on_audio_log(void *user, const char *msg) {
    (void)user;
    fprintf(stderr, "[tr_audio] %s\n", msg);
}

static void on_audio_packet(void *user, const uint8_t *opus_data, size_t len,
                            uint32_t rtp_ts_48khz) {
    app_t *app = (app_t *)user;
    if (!app || !opus_data || len == 0) return;
    if (!__atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&app->rtc_mu);
    {
        uint64_t agen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
        uint64_t dgen = __atomic_load_n(&app->pending_disc_gen, __ATOMIC_ACQUIRE);
        if (app->rtc && app->rtc_gen == agen && dgen != agen) {
            if (tailrtc_send_audio_packet(app->rtc, opus_data, len, rtp_ts_48khz) >= 0) {
                __atomic_store_n(&app->last_rtc_ok_ms, now_ms(), __ATOMIC_RELEASE);
            }
        }
    }
    pthread_mutex_unlock(&app->rtc_mu);
}

static tailrtc_t *create_rtc_instance(app_t *app, uint64_t gen, rtc_cb_ctx_t **out_ctx) {
    if (out_ctx) *out_ctx = NULL;
    rtc_cb_ctx_t *ctx = (rtc_cb_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    __atomic_store_n(&ctx->app, app, __ATOMIC_RELEASE);
    __atomic_store_n(&ctx->gen, gen, __ATOMIC_RELEASE);
    __atomic_store_n(&ctx->refcnt, 1, __ATOMIC_RELEASE);

    tailrtc_config_t rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.user_data = ctx;
    rcfg.on_connected = on_connected;
    rcfg.on_disconnected = on_disconnected;
    rcfg.on_request_keyframe = on_request_keyframe;
    rcfg.on_target_bitrate = on_target_bitrate;
    rcfg.on_datachannel_open = on_dc_open;
    rcfg.on_datachannel_message = on_dc_message;
    rcfg.max_bitrate_bps = 4000000;
    rcfg.min_bitrate_bps = 300000;
    rcfg.tailscale_only = 0;
    rcfg.bind_addr = (app->bind_addr[0] && strcmp(app->bind_addr, "0.0.0.0") != 0) ? app->bind_addr : NULL;
    rcfg.allow_cidrs = app->allow_cidrs[0] ? app->allow_cidrs : NULL;
    tailrtc_t *rtc = tailrtc_create(&rcfg);
    if (!rtc) {
        rtc_cb_leave(ctx);
        return NULL;
    }
    tailrtc_set_tailscale_only(rtc, 0);
    if (out_ctx) *out_ctx = ctx;
    return rtc;
}

/* Detach old rtc under app->rtc_mu and enqueue it onto retire_mu without calling
 * tailrtc_destroy inside any lock (F-06). Caller MUST hold app->mu. */
static void rotate_rtc_instance_locked(app_t *app, uint64_t new_gen) {
    rtc_cb_ctx_t *fresh_ctx = NULL;
    tailrtc_t *fresh_rtc = create_rtc_instance(app, new_gen, &fresh_ctx);

    tailrtc_t *old_rtc = NULL;
    rtc_cb_ctx_t *old_ctx = NULL;
    pthread_mutex_lock(&app->rtc_mu);
    old_rtc = app->rtc;
    old_ctx = app->rtc_ctx;
    app->rtc = fresh_rtc;
    app->rtc_ctx = fresh_ctx;
    app->rtc_gen = fresh_rtc ? new_gen : 0;
    pthread_mutex_unlock(&app->rtc_mu);

    enqueue_rtc_retire(app, old_rtc, old_ctx);
}

/* Caller MUST hold app->mu. */
static void stop_audio_locked(app_t *app) {
    if (!app) return;
    if (app->audio) {
        tr_audio_stop(app->audio);
        tr_audio_destroy(app->audio);
        app->audio = NULL;
    }
    app->audio_started = 0;
}

/* Caller MUST hold app->mu (F-03: reads rtc stats via snapshot_rtc_stats under rtc_mu). */
static void maybe_start_audio_locked(app_t *app) {
    if (!app) return;
    tailrtc_stats_t st;
    if (!snapshot_rtc_stats(app, &st)) return;
    if (!st.audio_enabled) {
        /* No audio negotiated: do not start. If it was running (renegotiate off), stop. */
        if (app->audio_started) {
            app_log("audio no longer negotiated, stopping capture");
            stop_audio_locked(app);
        }
        return;
    }
    if (app->audio_started) return;

    tr_audio_config acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.capture_device = NULL; /* default device; contract: NULL => "default" */
    acfg.channels = 1;
    acfg.bitrate_bps = 32000;
    acfg.complexity = 5;
    acfg.on_packet = on_audio_packet;
    acfg.on_log = on_audio_log;
    acfg.user = app;

    app->audio = tr_audio_create(&acfg);
    if (!app->audio) {
        snprintf(app->audio_error, sizeof(app->audio_error), "tr_audio_create failed");
        app_log("audio: %s", app->audio_error);
        return;
    }
    if (tr_audio_start(app->audio) != 0) {
        snprintf(app->audio_error, sizeof(app->audio_error), "tr_audio_start failed (device unavailable?)");
        app_log("audio: %s", app->audio_error);
        tr_audio_destroy(app->audio);
        app->audio = NULL;
        return;
    }
    app->audio_started = 1;
    app->audio_error[0] = '\0';
    app_log("audio capture started (negotiated pt=%u stereo=%d)", (unsigned)st.negotiated_audio_pt, st.audio_stereo);
}

static void json_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; in && in[i] && o + 2 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { if (o + 2 >= cap) break; out[o++]='\\'; out[o++]=(char)c; }
        else if (c == '\n') { if (o + 2 >= cap) break; out[o++]='\\'; out[o++]='n'; }
        else if (c == '\r') { if (o + 2 >= cap) break; out[o++]='\\'; out[o++]='r'; }
        else if (c == '\t') { if (o + 2 >= cap) break; out[o++]='\\'; out[o++]='t'; }
        else if (c < 0x20) { if (o + 6 >= cap) break; o += snprintf(out+o, cap-o, "\\u%04x", c); }
        else out[o++] = (char)c;
    }
    out[o] = '\0';
}

/* Format /status JSON under proper locks (F-03 / F-13 / F-15).
 * Returns required length (excluding NUL), identical to snprintf semantics. */
static int format_status_json(app_t *app, char *out_buf, size_t out_cap) {
    tailrtc_stats_t st;
    memset(&st, 0, sizeof(st));
    tr_audio_stats ast;
    memset(&ast, 0, sizeof(ast));
    int have_offer_snap = 0;
    int audio_started_snap = 0;
    char session_id_snap[64] = {0};
    char last_err_snap[256] = {0};
    char audio_err_snap[256] = {0};

    /* Snapshot mutable session/audio/rtc state respecting app->mu -> app->rtc_mu (F-03) */
    pthread_mutex_lock(&app->mu);
    int has_rtc = snapshot_rtc_stats(app, &st);
    have_offer_snap = app->have_offer;
    audio_started_snap = app->audio_started;
    snprintf(session_id_snap, sizeof(session_id_snap), "%s", app->session_id);
    snprintf(last_err_snap, sizeof(last_err_snap), "%s", app->last_error);
    snprintf(audio_err_snap, sizeof(audio_err_snap), "%s", app->audio_error);
    if (app->audio) tr_audio_get_stats(app->audio, &ast);
    pthread_mutex_unlock(&app->mu);

    int sessions_count = (has_rtc && have_offer_snap) ? 1 : 0;
    uint64_t up = (now_ms() - app->start_ms) / 1000;
    uint64_t fin = __atomic_load_n(&app->frames_in, __ATOMIC_RELAXED);
    uint64_t bin = __atomic_load_n(&app->bytes_in, __ATOMIC_RELAXED);

    const char *ips[16]; char ipbuf[16][64];
    size_t nip = collect_host_ips(app, ips, ipbuf, 16);
    char ipjson[512]; size_t off = 0;
    ipjson[0] = '\0';
    for (size_t i = 0; i < nip && off + 80 < sizeof(ipjson); i++) {
        off += (size_t)snprintf(ipjson + off, sizeof(ipjson) - off, "%s\"%s\"", (i?",":""), ips[i]);
    }
    char esc_err[300]; json_escape(last_err_snap, esc_err, sizeof(esc_err));
    char esc_aerr[300]; json_escape(audio_err_snap, esc_aerr, sizeof(esc_aerr));

    int sw = 1920, sh = 1080, dpi = 96;
    if (app->media) tr_media_get_geometry(app->media, &sw, &sh, &dpi);
    if (sw <= 0) sw = 1920;
    if (sh <= 0) sh = 1080;

    /* F-13 / F-15: mandatory media introspection fields; safe when app->media == NULL */
    int media_active = app->media ? tr_media_is_active(app->media) : 0;
    int have_damage = app->media ? tr_media_has_damage(app->media) : 0;
    uint64_t frames_captured = app->media ? tr_media_frames_captured(app->media) : 0;
    uint64_t frames_encoded = app->media ? tr_media_frames_encoded(app->media) : 0;

    char hostname[128];
    hostname[0] = '\0';
    if (gethostname(hostname, sizeof(hostname)-1) != 0) strncpy(hostname, "linux-host", sizeof(hostname)-1);
    hostname[sizeof(hostname)-1] = '\0';
    for (char *p = hostname; *p; p++) { if (*p == '"') *p = '_'; }
    char esc_host[160]; json_escape(hostname, esc_host, sizeof(esc_host));

    const char *conn_state = st.connected ? "connected" : (have_offer_snap ? "connecting" : "disconnected");
    const char *ice_state = st.ice_connected ? "connected" : (have_offer_snap ? "checking" : "new");

    int tile_supported = (app->default_stream_cfg != TR_STREAM_CFG_H264_ONLY);
    const char *default_stream_mode = (app->default_stream_cfg == TR_STREAM_CFG_TILES) ? "tiles" : "h264";
    int active_mode_val = __atomic_load_n(&app->active_stream_mode, __ATOMIC_ACQUIRE);
    const char *active_stream_mode = (have_offer_snap && active_mode_val == TR_MEDIA_OUT_TILES) ? "tiles" : "h264";
    const char *enc_name = (have_offer_snap && active_mode_val == TR_MEDIA_OUT_TILES)
        ? "tiles"
        : (app->media ? tr_media_active_encoder_name(app->media) : "x264");
    tr_media_encoder_stats enc_stats;
    memset(&enc_stats, 0, sizeof(enc_stats));
    if (app->media) tr_media_get_encoder_stats(app->media, &enc_stats);
    int vaapi_avail = tr_media_vaapi_available();
    int gst_avail = tr_media_gst_available();
    const char *gst_elem = enc_stats.gst_element[0]
        ? enc_stats.gst_element : tr_media_gst_cached_element();
    uint64_t tile_frames_sent = __atomic_load_n(&app->tiles_frames_sent, __ATOMIC_RELAXED);
    uint64_t tile_pkts_sent = __atomic_load_n(&app->tiles_packets_sent, __ATOMIC_RELAXED);
    uint64_t tile_bytes_sent = __atomic_load_n(&app->tiles_bytes_sent, __ATOMIC_RELAXED);
    uint64_t cur_gen_snap = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
    uint32_t tile_acked_seq = tiles_ack_get(app, cur_gen_snap);
    uint32_t tile_last_sent = __atomic_load_n(&app->tiles_last_sent_seq, __ATOMIC_RELAXED);
    uint32_t tile_unacked = (active_mode_val == TR_MEDIA_OUT_TILES && have_offer_snap)
                            ? (uint32_t)(tile_last_sent - tile_acked_seq) : 0u;
    uint64_t tile_fallback_cnt = __atomic_load_n(&app->tiles_fallback_count, __ATOMIC_RELAXED);
    int tile_bp_active = __atomic_load_n(&app->tiles_bp_active, __ATOMIC_RELAXED);

    char sessions_json[1024];
    if (have_offer_snap && session_id_snap[0]) {
        snprintf(sessions_json, sizeof(sessions_json),
            "[{\"id\":\"%s\",\"direct\":true,\"connectionState\":\"%s\",\"iceState\":\"%s\","
            "\"width\":%d,\"height\":%d,\"fps\":%d,\"framesEncoded\":%llu,"
            "\"encoder\":\"%s\",\"capture\":\"xshm\",\"colorConvert\":\"swscale\","
            "\"displayId\":\"DISPLAY1\",\"connected\":%s}]",
            session_id_snap, conn_state, ice_state,
            sw, sh, (active_mode_val == TR_MEDIA_OUT_TILES ? 60 : 30),
            (unsigned long long)frames_encoded,
            enc_name,
            st.connected ? "true" : "false");
    } else {
        snprintf(sessions_json, sizeof(sessions_json), "[]");
    }

    char iplist_json[512]; size_t ioff = 0; iplist_json[0] = '\0';
    for (size_t i = 0; i < nip && ioff + 80 < sizeof(iplist_json); i++) {
        ioff += (size_t)snprintf(iplist_json + ioff, sizeof(iplist_json) - ioff, "%s\"%s\"", (i?",":""), ips[i]);
    }

    return snprintf(out_buf, out_cap,
        "{"
        "\"ok\":true,"
        "\"running\":true,"
        "\"name\":\"%s\","
        "\"platform\":\"linux\","
        "\"deviceType\":\"desktop\","
        "\"language\":\"en\","
        "\"url\":\"\","
        "\"screenRecording\":true,"
        "\"accessibility\":true,"
        "\"codecs\":[\"H264\"],"
        "\"sameDevice\":false,"
        "\"localSettings\":false,"
        "\"displays\":[{\"id\":\"DISPLAY1\",\"name\":\"Display 1\",\"width\":%d,\"height\":%d,\"pixelWidth\":%d,\"pixelHeight\":%d,\"refreshRate\":60,\"primary\":true,\"isVirtual\":false,\"canRestore\":false,\"gpu\":\"Xvfb\",\"hdr\":false}],"
        "\"connections\":%d,"
        "\"networkError\":\"\","
        "\"launchAtLogin\":false,"
        "\"remoteUnlock\":false,"
        "\"displayModes\":true,"
        "\"virtualDisplays\":false,"
        "\"virtualDisplayDriverInstalled\":false,"
        "\"sessions\":%s,"
        "\"update\":{\"current\":\"%s\",\"state\":\"idle\"},"
        "\"direct\":{\"enabled\":true,\"port\":%u,\"addresses\":[%s]},"
        "\"lan\":[],"
        "\"version\":\"%s\","
        "\"uptime_s\":%llu,"
        "\"connected\":%d,"
        "\"ice_connected\":%d,"
        "\"dtls_connected\":%d,"
        "\"sctp_connected\":%d,"
        "\"datachannel_open\":%d,"
        "\"frames_in\":%llu,"
        "\"bytes_in\":%llu,"
        "\"port\":%u,"
        "\"display\":\"%s\","
        "\"host_ips\":[%s],"
        "\"last_error\":\"%s\","
        "\"audio_enabled\":%s,"
        "\"audio_started\":%s,"
        "\"audio_error\":\"%s\","
        "\"audio\":{"
          "\"frames_captured\":%llu,"
          "\"frames_encoded\":%llu,"
          "\"xruns\":%llu,"
          "\"encode_errors\":%llu,"
          "\"rtp_ts\":%llu"
        "},"
        "\"stats\":{"
          "\"packets_sent\":%llu,"
          "\"bytes_sent\":%llu,"
          "\"frames_sent\":%llu,"
          "\"rtc_frames_sent\":%llu,"
          "\"keyframes_sent\":%llu,"
          "\"pli_count\":%llu,"
          "\"fir_count\":%llu,"
          "\"nack_count\":%llu,"
          "\"rtt_ms\":%.2f,"
          "\"target_bitrate_bps\":%u,"
          "\"negotiated_video_pt\":%u,"
          "\"negotiated_audio_pt\":%u,"
          "\"audio_packets_sent\":%llu,"
          "\"audio_bytes_sent\":%llu"
        "},"
        "\"media_active\":%s,"
        "\"damage\":%s,"
        "\"frames_captured\":%llu,"
        "\"frames_encoded\":%llu,"
        "\"tileStreamSupported\":%s,"
        "\"defaultStreamMode\":\"%s\","
        "\"activeStreamMode\":\"%s\","
        "\"tileFramesSent\":%llu,"
        "\"tilePacketsSent\":%llu,"
        "\"tileBytesSent\":%llu,"
        "\"tileAckedSeq\":%u,"
        "\"tileFallbackCount\":%llu,"
        "\"tileBackpressureActive\":%s,"
        "\"tileUnackedFrames\":%u,"
        "\"encoder\":\"%s\","
        "\"vaapiAvailable\":%s,"
        "\"vaapiFallbacks\":%llu,"
        "\"gstAvailable\":%s,"
        "\"gstElement\":\"%s\","
        "\"gstFallbacks\":%llu,"
        "\"encoderErrors\":%llu,"
        "\"authMode\":\"%s\""
        "}",
        esc_host,
        sw, sh, sw, sh,
        sessions_count,
        sessions_json,
        TR_HOST_VERSION,
        (unsigned)app->port,
        iplist_json,
        TR_HOST_VERSION,
        (unsigned long long)up,
        st.connected, st.ice_connected, st.dtls_connected, st.sctp_connected, st.datachannel_open,
        (unsigned long long)fin,
        (unsigned long long)bin,
        (unsigned)app->port,
        app->display_name,
        ipjson,
        esc_err,
        st.audio_enabled ? "true" : "false",
        audio_started_snap ? "true" : "false",
        esc_aerr,
        (unsigned long long)ast.frames_captured,
        (unsigned long long)ast.frames_encoded,
        (unsigned long long)ast.xruns,
        (unsigned long long)ast.encode_errors,
        (unsigned long long)ast.rtp_ts,
        (unsigned long long)st.packets_sent,
        (unsigned long long)st.bytes_sent,
        (unsigned long long)st.frames_sent,
        (unsigned long long)st.frames_sent,
        (unsigned long long)st.keyframes_sent,
        (unsigned long long)st.pli_count,
        (unsigned long long)st.fir_count,
        (unsigned long long)st.nack_count,
        st.rtt_ms,
        (unsigned)st.target_bitrate_bps,
        (unsigned)st.negotiated_video_pt,
        (unsigned)st.negotiated_audio_pt,
        (unsigned long long)st.audio_packets_sent,
        (unsigned long long)st.audio_bytes_sent,
        media_active ? "true" : "false",
        have_damage ? "true" : "false",
        (unsigned long long)frames_captured,
        (unsigned long long)frames_encoded,
        tile_supported ? "true" : "false",
        default_stream_mode,
        active_stream_mode,
        (unsigned long long)tile_frames_sent,
        (unsigned long long)tile_pkts_sent,
        (unsigned long long)tile_bytes_sent,
        (unsigned)tile_acked_seq,
        (unsigned long long)tile_fallback_cnt,
        tile_bp_active ? "true" : "false",
        (unsigned)tile_unacked,
        enc_name,
        vaapi_avail ? "true" : "false",
        (unsigned long long)enc_stats.vaapi_fallbacks,
        gst_avail ? "true" : "false",
        gst_elem ? gst_elem : "",
        (unsigned long long)enc_stats.gst_fallbacks,
        (unsigned long long)enc_stats.encoder_errors,
        app->no_token ? "none" : "token"
    );
}

static int inline_status_cb(void *user, char *buf, size_t cap) {
    return format_status_json((app_t *)user, buf, cap);
}

static void handle_http(void *user, const tr_http_req *req, tr_http_resp *resp,
                        char *body_buf, size_t body_buf_cap,
                        char *hdr_buf, size_t hdr_buf_cap) {
    (void)hdr_buf; (void)hdr_buf_cap;
    app_t *app = (app_t *)user;
    const char *path = req->path;
    int is_status = (strcmp(path, "/status") == 0 || strcmp(path, "/api/status") == 0 || strcmp(path, "/api/debug") == 0);
    int is_offer = (strcmp(path, "/offer") == 0 || strcmp(path, "/api/offer") == 0);

    if (is_status) {
        int n = format_status_json(app, body_buf, body_buf_cap);
        if (n < 0) {
            snprintf(body_buf, body_buf_cap, "{\"ok\":false,\"error\":\"status format failed\"}");
            resp->status = 500;
            resp->content_type = "application/json; charset=utf-8";
            resp->body = body_buf;
            resp->body_len = strlen(body_buf);
            return;
        }
        if ((size_t)n >= body_buf_cap) {
            /* F-13: dynamic heap fallback so /status can never return truncated JSON */
            size_t dyn_cap = (size_t)n + 16u;
            char *dyn_buf = (char *)malloc(dyn_cap);
            if (!dyn_buf) {
                snprintf(body_buf, body_buf_cap, "{\"ok\":false,\"error\":\"oom\"}");
                resp->status = 500;
                resp->content_type = "application/json; charset=utf-8";
                resp->body = body_buf;
                resp->body_len = strlen(body_buf);
                return;
            }
            int n2 = format_status_json(app, dyn_buf, dyn_cap);
            if (n2 < 0 || (size_t)n2 >= dyn_cap) {
                free(dyn_buf);
                snprintf(body_buf, body_buf_cap, "{\"ok\":false,\"error\":\"status overflow\"}");
                resp->status = 500;
                resp->content_type = "application/json; charset=utf-8";
                resp->body = body_buf;
                resp->body_len = strlen(body_buf);
                return;
            }
            resp->status = 200;
            resp->content_type = "application/json; charset=utf-8";
            resp->body = dyn_buf;
            resp->body_len = (size_t)n2;
            resp->body_owned = 1;
            return;
        }
        resp->status = 200;
        resp->content_type = "application/json; charset=utf-8";
        resp->body = body_buf;
        resp->body_len = (size_t)n;
        return;
    }

    /* --- session/aux API routes (web viewer compat) --- */
    if (strncmp(path, "/api/sessions/", 14) == 0) {
        const char *rest = path + 14; /* <id>/... */
        const char *slash = strchr(rest, '/');
        char sid[128] = {0};
        if (slash) { size_t n = (size_t)(slash-rest); if (n >= sizeof(sid)) n = sizeof(sid)-1; memcpy(sid, rest, n); sid[n]='\0'; }
        else { strncpy(sid, rest, sizeof(sid)-1); }
        const char *action = slash ? (slash + 1) : "";

        if (strcmp(action, "stats") == 0 && strcmp(req->method, "GET") == 0) {
            /* F-03: read tailrtc stats strictly under app->rtc_mu */
            tailrtc_stats_t st;
            snapshot_rtc_stats(app, &st);
            char esc_sid[256];
            json_escape(sid, esc_sid, sizeof(esc_sid));
            snprintf(body_buf, body_buf_cap,
                "{\"ok\":true,\"id\":\"%s\",\"framesSent\":%llu,\"framesEncoded\":%llu,\"bytesSent\":%llu,\"packetsSent\":%llu,\"rttMs\":%.2f,\"connected\":%s}",
                esc_sid,
                (unsigned long long)st.frames_sent,
                (unsigned long long)(app->media ? tr_media_frames_encoded(app->media) : 0),
                (unsigned long long)st.bytes_sent,
                (unsigned long long)st.packets_sent,
                st.rtt_ms,
                st.connected ? "true":"false");
            resp->status = 200; resp->content_type = "application/json; charset=utf-8"; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }

        if ((strcmp(action, "audio") == 0 || strcmp(action, "stream") == 0) && strcmp(req->method, "POST") == 0) {
            /* stream: accept no-op; audio: may carry SDP renegotiation (F-03 / F-24) */
            char *sdp = app->http_buf_a;
            char *answer = app->http_buf_b;
            if (!sdp || !answer) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}");
                resp->status=500; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
            }
            sdp[0] = '\0';
            if (req->body_len > 0 && (strstr(req->content_type, "application/json") != NULL || req->body[0] == '{')) {
                json_get_string(req->body, "sdp", sdp, 65536u);
            }
            if (sdp[0] == '\0') {
                /* no SDP: apply optional stream parameters (fps / dataSaver) for tiles/h264 */
                if (strcmp(action, "stream") == 0 && req->body_len > 0 && req->body[0] == '{') {
                    double req_fps = json_get_number(req->body, "fps", 0.0);
                    if (req_fps >= 5.0 && req_fps <= 120.0 && app->media) {
                        tr_media_set_tile_fps(app->media, (int)req_fps);
                    }
                    if (strstr(req->body, "\"maxBitrateMbps\"") != NULL) {
                        double req_mbps = json_get_number(req->body, "maxBitrateMbps", 0.0);
                        int ds = (req_mbps > 0.0 && req_mbps <= 4.0) ? 1 : 0;
                        __atomic_store_n(&app->tiles_data_saver, ds, __ATOMIC_RELEASE);
                    }
                }
                snprintf(body_buf, body_buf_cap, "{\"ok\":true,\"applied\":true}");
                resp->status = 200; resp->content_type = "application/json; charset=utf-8"; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            const char *ips[32]; char ipbuf2[32][64]; size_t nip2 = collect_host_ips(app, ips, ipbuf2, 32);
            memset(answer, 0, 65536u);

            int has_rtc = 0;
            int bad_sid = 0;
            int rc = -1;
            pthread_mutex_lock(&app->mu);
            if (!app->have_offer || (sid[0] && app->session_id[0] && strcmp(sid, app->session_id) != 0)) {
                bad_sid = 1;
            } else {
                /* F-24: arm 3s renegotiation grace window so transient state flicker does not tear down session */
                app->renegotiate_until_ms = now_ms() + 3000ull;
                pthread_mutex_lock(&app->rtc_mu);
                if (app->rtc) {
                    has_rtc = 1;
                    rc = tailrtc_renegotiate_offer(app->rtc, sdp, ips, nip2, answer, 65536u);
                }
                pthread_mutex_unlock(&app->rtc_mu);
                if (has_rtc && rc == 0) {
                    app->disconnected_since_ms = 0;
                    __atomic_store_n(&app->last_rtc_ok_ms, now_ms(), __ATOMIC_RELEASE);
                    maybe_start_audio_locked(app);
                } else if (has_rtc) {
                    snprintf(app->last_error, sizeof(app->last_error), "renegotiate rc=%d", rc);
                }
            }
            pthread_mutex_unlock(&app->mu);

            if (bad_sid) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"session mismatch\",\"code\":\"not_found\"}");
                resp->status=404; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
            }
            if (!has_rtc) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"no rtc\"}");
                resp->status=500; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
            }
            if (rc != 0) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"renegotiate failed\",\"rc\":%d}", rc);
                resp->status=500; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
            }
            char *escaped = (char *)malloc(strlen(answer) * 2 + 64);
            if (!escaped) { snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}"); resp->status=500; resp->body=body_buf; resp->body_len=strlen(body_buf); return; }
            json_escape(answer, escaped, strlen(answer) * 2 + 64);
            if (strlen(escaped) + 64 < body_buf_cap) {
                snprintf(body_buf, body_buf_cap, "{\"type\":\"answer\",\"sdp\":\"%s\"}", escaped);
                free(escaped);
                resp->status=200; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
            }
            free(escaped);
            snprintf(body_buf, body_buf_cap, "{\"error\":\"answer too large\"}"); resp->status=500; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
        }

        if (strcmp(req->method, "DELETE") == 0) {
            /* F-19: non-blocking DELETE handler -- validate sid under app->mu, hibernate media
             * immediately (<1ms), and delegate stop_audio + rtc retire to main loop (<=50ms). */
            int matched = 0;
            pthread_mutex_lock(&app->mu);
            if (app->have_offer && (!sid[0] || strcmp(sid, app->session_id) == 0)) {
                uint64_t cur_gen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
                __atomic_store_n(&app->pending_teardown_gen, cur_gen, __ATOMIC_RELEASE);
                __atomic_store_n(&app->media_active_flag, 0, __ATOMIC_RELEASE);
                matched = 1;
            }
            pthread_mutex_unlock(&app->mu);
            if (matched && app->media) {
                tr_media_set_active(app->media, 0);
            }
            snprintf(body_buf, body_buf_cap, "{\"ok\":true}");
            resp->status=200; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
        }

        snprintf(body_buf, body_buf_cap, "{\"error\":\"not found\",\"code\":\"not_found\"}");
        resp->status=404; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
    }

    if (strcmp(path, "/api/capture") == 0 && strcmp(req->method, "GET") == 0) {
        tr_media_capture_info ci;
        memset(&ci, 0, sizeof(ci));
        ci.target_available = 1;
        if (app->media) (void)tr_media_get_capture_info(app->media, &ci);
        char esc_target[256];
        json_escape(ci.target, esc_target, sizeof(esc_target));
        snprintf(body_buf, body_buf_cap,
                 "{\"mode\":\"%s\",\"target\":\"%s\",\"rect\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d},\"target_available\":%s,\"probe\":\"%s\"}",
                 ci.mode == 1 ? "window" : "desktop", esc_target,
                 ci.x, ci.y, ci.w, ci.h,
                 ci.target_available ? "true" : "false",
                 ci.probe_rc == -2 ? "timeout" : "ok");
        resp->status = 200; resp->content_type = "application/json; charset=utf-8";
        resp->body = body_buf; resp->body_len = strlen(body_buf);
        return;
    }
    if (strcmp(path, "/api/capture/mode") == 0 && strcmp(req->method, "POST") == 0) {
        char mode[32] = {0};
        char target[112] = {0};
        json_get_string(req->body_len > 0 ? req->body : "{}", "mode", mode, sizeof(mode));
        json_get_string(req->body_len > 0 ? req->body : "{}", "target", target, sizeof(target));
        char sel[128] = {0};
        if (strcmp(mode, "desktop") == 0) {
            sel[0] = '\0';
        } else if (strcmp(mode, "window") == 0) {
            if (!target[0]) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"missing target\",\"code\":\"bad_target\"}");
                resp->status = 400; resp->content_type = "application/json; charset=utf-8";
                resp->body = body_buf; resp->body_len = strlen(body_buf);
                return;
            }
            snprintf(sel, sizeof(sel), "%s", target);
        } else {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"mode must be window or desktop\",\"code\":\"bad_mode\"}");
            resp->status = 400; resp->content_type = "application/json; charset=utf-8";
            resp->body = body_buf; resp->body_len = strlen(body_buf);
            return;
        }
        if (!app->media || tr_media_set_capture_window(app->media, sel) != 0) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"invalid selector\",\"code\":\"bad_target\"}");
            resp->status = 400; resp->content_type = "application/json; charset=utf-8";
            resp->body = body_buf; resp->body_len = strlen(body_buf);
            return;
        }
        if (settings_save_capture(sel) != 0) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"cannot save settings\",\"code\":\"save_failed\"}");
            resp->status = 500; resp->content_type = "application/json; charset=utf-8";
            resp->body = body_buf; resp->body_len = strlen(body_buf);
            return;
        }
        app_log("capture mode set to %s (target=%s), persisted", sel[0] ? "window" : "desktop", sel);
        tr_media_capture_info ci;
        memset(&ci, 0, sizeof(ci));
        ci.target_available = 1;
        if (app->media) (void)tr_media_get_capture_info(app->media, &ci);
        char esc_target[256];
        json_escape(ci.target, esc_target, sizeof(esc_target));
        snprintf(body_buf, body_buf_cap,
                 "{\"mode\":\"%s\",\"target\":\"%s\",\"rect\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d},\"target_available\":%s,\"probe\":\"%s\"}",
                 ci.mode == 1 ? "window" : "desktop", esc_target,
                 ci.x, ci.y, ci.w, ci.h,
                 ci.target_available ? "true" : "false",
                 ci.probe_rc == -2 ? "timeout" : "ok");
        resp->status = 200; resp->content_type = "application/json; charset=utf-8";
        resp->body = body_buf; resp->body_len = strlen(body_buf);
        return;
    }

    if (strncmp(path, "/api/displays", 13) == 0) {
        /* GET /api/displays or /api/displays/... */
        if (strcmp(req->method, "GET") == 0) {
            int sw=1920, sh=1080, dpi=96; if (app->media) tr_media_get_geometry(app->media,&sw,&sh,&dpi);
            snprintf(body_buf, body_buf_cap, "[{\"id\":\"DISPLAY1\",\"name\":\"Display 1\",\"width\":%d,\"height\":%d,\"pixelWidth\":%d,\"pixelHeight\":%d,\"refreshRate\":60,\"primary\":true,\"isVirtual\":false,\"canRestore\":false,\"gpu\":\"Xvfb\",\"hdr\":false}]", sw,sh,sw,sh);
            resp->status=200; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
        }
        if (strcmp(req->method, "POST") == 0 && strstr(path, "/mode") != NULL) {
            int w = (int)json_get_number(req->body_len > 0 ? req->body : "", "width", 0);
            int h = (int)json_get_number(req->body_len > 0 ? req->body : "", "height", 0);
            if (!settings_valid(w, h)) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"invalid size\",\"code\":\"bad_size\"}");
                resp->status = 400; resp->content_type = "application/json; charset=utf-8";
                resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            if (w != g_width || h != g_height) {
                if (settings_save(w, h) != 0) {
                    snprintf(body_buf, body_buf_cap, "{\"error\":\"cannot save settings\",\"code\":\"save_failed\"}");
                    resp->status = 500; resp->content_type = "application/json; charset=utf-8";
                    resp->body = body_buf; resp->body_len = strlen(body_buf); return;
                }
                g_width = w; g_height = h;
                pthread_t th; pthread_attr_t attr;
                pthread_attr_init(&attr);
                pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                if (pthread_create(&th, &attr, restart_soon, NULL) == 0)
                    app_log("display size change to %dx%d, restarting", w, h);
                pthread_attr_destroy(&attr);
            }
            snprintf(body_buf, body_buf_cap, "{\"id\":\"DISPLAY1\",\"name\":\"Display 1\",\"width\":%d,\"height\":%d,\"pixelWidth\":%d,\"pixelHeight\":%d,\"refreshRate\":60,\"primary\":true,\"isVirtual\":false,\"canRestore\":false,\"gpu\":\"Xvfb\",\"hdr\":false}", g_width,g_height,g_width,g_height);
            resp->status=200; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
        }
        if (strcmp(req->method, "POST") == 0) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"virtual displays not supported\",\"code\":\"unsupported\"}");
            resp->status=501; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
        }
        if (strcmp(req->method, "DELETE") == 0) {
            snprintf(body_buf, body_buf_cap, "{\"ok\":true}");
            resp->status=200; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
        }
    }

    if (strcmp(path, "/api/update/install") == 0) {
        snprintf(body_buf, body_buf_cap, "{\"error\":\"updates not supported on linux host\",\"code\":\"unsupported\",\"update\":{\"current\":\"%s\",\"state\":\"idle\"}}", TR_HOST_VERSION);
        resp->status=501; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
    }
    if (strcmp(path, "/api/wake") == 0) {
        snprintf(body_buf, body_buf_cap, "{\"error\":\"wake not supported on linux host\",\"code\":\"unsupported\"}");
        resp->status=501; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
    }
    if (strcmp(path, "/api/clipboard") == 0) {
        if (strcmp(req->method, "GET") == 0) {
            char *cb_text = NULL;
            size_t cb_len = 0;
            uint64_t cb_ver = 0;
            int cb_kind = 0;
            int sup = tr_clipboard_snapshot(&cb_text, &cb_len, &cb_ver, &cb_kind);
            (void)cb_kind;
            if (sup != 0) {
                free(cb_text);
                snprintf(body_buf, body_buf_cap,
                         "{\"ok\":false,\"text\":\"\",\"html\":\"\",\"files\":[],\"version\":0,\"supported\":false}");
                resp->status = 200;
                resp->content_type = "application/json; charset=utf-8";
                resp->body = body_buf;
                resp->body_len = strlen(body_buf);
                return;
            }
            size_t esc_cap = cb_len * 6 + 256;
            char *esc = (char *)malloc(esc_cap);
            char *out = (char *)malloc(esc_cap + 256);
            if (!esc || !out) {
                free(esc); free(out); free(cb_text);
                snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}");
                resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            json_escape(cb_text ? cb_text : "", esc, esc_cap);
            int n = snprintf(out, esc_cap + 256,
                     "{\"ok\":true,\"text\":\"%s\",\"html\":\"\",\"files\":[],\"version\":%llu,\"supported\":true}",
                     esc, (unsigned long long)cb_ver);
            free(esc);
            free(cb_text);
            if (n < 0) { free(out); snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}"); resp->status=500; resp->body=body_buf; resp->body_len=strlen(body_buf); return; }
            resp->status = 200;
            resp->content_type = "application/json; charset=utf-8";
            resp->body = out;
            resp->body_len = strlen(out);
            resp->body_owned = 1;
            return;
        }
        if (strcmp(req->method, "POST") == 0) {
            if (!tr_clipboard_supported()) {
                snprintf(body_buf, body_buf_cap,
                         "{\"error\":\"clipboard unavailable\",\"supported\":false}");
                resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            if (strstr(req->body, "\"files\"") != NULL) {
                snprintf(body_buf, body_buf_cap,
                         "{\"error\":\"clipboard file transfer is not supported on this host\",\"code\":\"files_unsupported\"}");
                resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            char *cb_text = app->http_buf_a;
            if (!cb_text) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}");
                resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            char cb_html[8];
            int has_text = (tr_clipboard_json_get_string(req->body, "text", cb_text, 65536u) == 0);
            int has_html = (tr_clipboard_json_get_string(req->body, "html", cb_html, sizeof(cb_html)) == 0);
            if (!has_text && !has_html) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"Expected clipboard text, html, or files\"}");
                resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            const char *settext = has_text ? cb_text : "";
            if (tr_clipboard_set_text(settext, strlen(settext)) != 0) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"Clipboard write failed.\"}");
                resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            /* P5: anti-echo - record version produced by viewer POST as seen. */
            {
                uint64_t v = 0; int k = 0;
                if (tr_clipboard_snapshot(NULL, NULL, &v, &k) == 0) {
                    __atomic_store_n(&app->clip_last_seen_ver, v, __ATOMIC_RELEASE);
                    __atomic_store_n(&app->clip_last_pushed_ver, v, __ATOMIC_RELEASE);
                    __atomic_store_n(&app->clip_monitor_inited, 1, __ATOMIC_RELEASE);
                }
            }
            snprintf(body_buf, body_buf_cap, "{\"ok\":true}");
            resp->status = 200;
            resp->content_type = "application/json; charset=utf-8";
            resp->body = body_buf;
            resp->body_len = strlen(body_buf);
            return;
        }
        snprintf(body_buf, body_buf_cap, "{\"error\":\"method not allowed\"}");
        resp->status = 405; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
    }

    if (is_offer) {
        if (strcmp(req->method, "POST") != 0) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"method not allowed\"}");
            resp->status = 405; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }
        /* extract SDP and optional streamMode/showCursor/fps/maxBitrateMbps */
        char *sdp = app->http_buf_a;
        char *answer = app->http_buf_b;
        char req_stream_mode[32] = {0};
        int req_show_cursor = 0;
        int req_fps = 0;
        int req_data_saver = 0;
        if (!sdp || !answer) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}");
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }
        sdp[0] = '\0';
        if (req->body_len > 0 && (strstr(req->content_type, "application/json") != NULL || req->body[0] == '{')) {
            if (json_get_string(req->body, "sdp", sdp, 65536u) != 0) {
                snprintf(body_buf, body_buf_cap, "{\"error\":\"missing sdp\"}");
                resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            (void)json_get_string(req->body, "streamMode", req_stream_mode, sizeof(req_stream_mode));
            req_show_cursor = json_get_bool(req->body, "showCursor", 0);
            double fps_v = json_get_number(req->body, "fps", 0.0);
            if (fps_v >= 5.0 && fps_v <= 120.0) req_fps = (int)fps_v;
            double mbps_v = json_get_number(req->body, "maxBitrateMbps", 0.0);
            if (mbps_v > 0.0 && mbps_v <= 4.0) req_data_saver = 1;
        } else {
            size_t n = req->body_len < 65535u ? req->body_len : 65535u;
            memcpy(sdp, req->body, n); sdp[n] = '\0';
        }
        if (sdp[0] == '\0') {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"empty sdp\"}");
            resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }
        tr_media_out_mode_t negotiated_mode =
            resolve_offer_stream_mode(app->default_stream_cfg, req_stream_mode);

        const char *ips[32]; char ipbuf3[32][64];
        size_t nip = collect_host_ips(app, ips, ipbuf3, 32);
        memset(answer, 0, 65536u);
        char session_id_resp[64] = {0};

        pthread_mutex_lock(&app->mu);
        int rc = -1;
        int has_rtc_inst = 0;
        pthread_mutex_lock(&app->rtc_mu);
        has_rtc_inst = (app->rtc != NULL);
        pthread_mutex_unlock(&app->rtc_mu);

        /* F-06 / F-07 / F-14: bump generation atomically & enqueue old_rtc for main-loop retire
         * (never calling tailrtc_destroy inside app->mu or on the HTTP thread!). */
        if (app->have_offer || !has_rtc_inst) {
            uint64_t ngen = __atomic_add_fetch(&app->active_rtc_gen, 1, __ATOMIC_ACQ_REL);
            if (app->have_offer) {
                app_log("new /api/offer from %s: replacing session %s (new_gen=%llu)",
                        req->remote_ip[0] ? req->remote_ip : "unknown",
                        app->session_id, (unsigned long long)ngen);
                release_x11_modifiers_safe(app);
                stop_audio_locked(app);
            }
            rotate_rtc_instance_locked(app, ngen);
            app->have_offer = 0;
        }

        uint64_t cur_gen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
        uint64_t now = now_ms();
        __atomic_store_n(&app->connected_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_connect_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_disc_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_teardown_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->sent_video_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_idr_gen, cur_gen, __ATOMIC_RELEASE);
        __atomic_store_n(&app->idr_retry_step, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->next_idr_retry_ms, now + 50ull, __ATOMIC_RELEASE);
        __atomic_store_n(&app->last_rtc_ok_ms, now, __ATOMIC_RELEASE);
        app->disconnected_since_ms = 0;
        app->renegotiate_until_ms = 0;

        pthread_mutex_lock(&app->rtc_mu);
        if (app->rtc) {
            has_rtc_inst = 1;
            rc = tailrtc_handle_offer(app->rtc, sdp, ips, nip, answer, 65536u);
        } else {
            has_rtc_inst = 0;
        }
        pthread_mutex_unlock(&app->rtc_mu);

        if (!has_rtc_inst) {
            pthread_mutex_unlock(&app->mu);
            snprintf(body_buf, body_buf_cap, "{\"error\":\"no rtc\"}");
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf);
            return;
        }

        if (rc == 0) {
            app->have_offer = 1;
            app->offer_ms = now_ms();
            app->session_seq++;
            snprintf(app->session_id, sizeof(app->session_id), "sess-%u-%u-%u",
                     (unsigned)getpid(), (unsigned)app->port, (unsigned)app->session_seq);
            snprintf(session_id_resp, sizeof(session_id_resp), "%s", app->session_id);
            app->last_error[0] = '\0';
            __atomic_store_n(&app->client_wants_cursor_msg, req_stream_mode[0] != '\0' ? 1 : 0, __ATOMIC_RELEASE);
            __atomic_store_n(&app->pending_cursor_embedded_gen, 0ull, __ATOMIC_RELEASE);
            pthread_mutex_lock(&app->input_mu);
            app->has_pointer_seq = 0;
            app->last_pointer_seq = 0;
            app->wheel_acc_x = 0.0f;
            app->wheel_acc_y = 0.0f;
            pthread_mutex_unlock(&app->input_mu);
            __atomic_store_n(&app->active_stream_mode, (int)negotiated_mode, __ATOMIC_RELEASE);
            tiles_state_set(app, cur_gen,
                            negotiated_mode == TR_MEDIA_OUT_TILES ? TR_TILES_ST_PENDING : TR_TILES_ST_IDLE);
            __atomic_store_n(&app->tiles_dc_open_gen, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&app->tiles_small_mtu_gen, 0ull, __ATOMIC_RELEASE);
            app->tiles_conn_ms = 0;
            app->tiles_tack_stall_since_ms = 0;
            app->tiles_tack_stall_acked = 0;
            app->tiles_tack_reset_tried = 0;
            __atomic_store_n(&app->tiles_last_sent_seq, 0u, __ATOMIC_RELEASE);
            tiles_ack_reset(app, cur_gen);
            __atomic_store_n(&app->tiles_bp_active, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&app->tiles_bp_since_ms, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&app->tiles_last_bp_burst_ms, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&app->tiles_bp_burst_count, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&app->tiles_rgb565_until_ms, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&app->tiles_data_saver, req_data_saver, __ATOMIC_RELEASE);
            __atomic_store_n(&app->tiles_show_cursor, req_show_cursor, __ATOMIC_RELEASE);
            __atomic_store_n(&app->media_active_flag, 1, __ATOMIC_RELEASE);
            if (app->media) {
                tr_media_set_out_mode(app->media, negotiated_mode);
                tr_media_set_tile_baked_cursor(app->media, (app->tile_baked_cursor_cli || req_show_cursor) ? 1 : 0);
                tr_media_set_tile_fps(app->media, req_fps > 0 ? req_fps : (req_data_saver ? 30 : 60));
                if (negotiated_mode == TR_MEDIA_OUT_TILES) {
                    tr_media_reset_tile_session(app->media);
                }
                tr_media_set_active(app->media, 1);
                tr_media_request_keyframe(app->media);
            }
            maybe_start_audio_locked(app);
        } else {
            /* Invalid SDP / offer negotiation failed: revert to PAUSED_IDLE and install clean rtc */
            snprintf(app->last_error, sizeof(app->last_error), "handle_offer rc=%d", rc);
            __atomic_store_n(&app->active_stream_mode, (int)TR_MEDIA_OUT_H264, __ATOMIC_RELEASE);
            __atomic_store_n(&app->media_active_flag, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&app->pending_idr_gen, 0, __ATOMIC_RELEASE);
            if (app->media) tr_media_set_active(app->media, 0);
            uint64_t rgen = __atomic_add_fetch(&app->active_rtc_gen, 1, __ATOMIC_ACQ_REL);
            rotate_rtc_instance_locked(app, rgen);
        }
        pthread_mutex_unlock(&app->mu);

        if (rc != 0) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"offer failed\",\"rc\":%d}", rc);
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }

        char *escaped = (char *)malloc(strlen(answer) * 2 + 64);
        if (!escaped) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}");
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }
        json_escape(answer, escaped, strlen(answer) * 2 + 64);
        size_t need = strlen(escaped) + 128;
        if (need < body_buf_cap) {
            const char *mode_str = (negotiated_mode == TR_MEDIA_OUT_TILES) ? "tiles" : "h264";
            snprintf(body_buf, body_buf_cap,
                     "{\"type\":\"answer\",\"sdp\":\"%s\",\"sessionID\":\"%s\",\"streamMode\":\"%s\"}",
                     escaped, session_id_resp, mode_str);
            free(escaped);
            resp->status = 200;
            resp->content_type = "application/json; charset=utf-8";
            resp->body = body_buf;
            resp->body_len = strlen(body_buf);
        } else {
            free(escaped);
            snprintf(body_buf, body_buf_cap, "{\"error\":\"answer too large\"}");
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf);
        }
        return;
    }

    /* Unknown /api path: return JSON 404 (not static 404) */
    if (strncmp(path, "/api/", 5) == 0) {
        char esc_path[1024];
        json_escape(path, esc_path, sizeof(esc_path));
        snprintf(body_buf, body_buf_cap, "{\"error\":\"not found\",\"code\":\"not_found\",\"path\":\"%s\"}", esc_path);
        resp->status = 404;
        resp->content_type = "application/json; charset=utf-8";
        resp->body = body_buf;
        resp->body_len = strlen(body_buf);
        return;
    }

    snprintf(body_buf, body_buf_cap, "{\"error\":\"not found\"}");
    resp->status = 404;
    resp->content_type = "application/json; charset=utf-8";
    resp->body = body_buf;
    resp->body_len = strlen(body_buf);
}

static void usage(void) {
    fprintf(stderr,
        "trlinux - TailRemote Linux host (module 3)\n"
        "Usage:\n"
        "  trlinux start [--json] [--port N] [--bind ADDR] [--allow-cidr CIDRS] [--no-token] [--cookie-ttl SEC] [--ephemeral-token] [--display :N] [--web-root PATH] [--token TOK] [--state PATH] [--foreground] [--capture-window SELECTOR] [--stream-mode h264|tiles|h264-only] [--tile-baked-cursor]\n"
        "  trlinux status [--json] [--state PATH]\n"
        "  trlinux stop [--json] [--state PATH]\n"
        "    --cookie-ttl SEC          : Max-Age for tr_token cookie in seconds (default 2592000; 0=session)\n"
        "    --ephemeral-token         : generate a fresh token on each start instead of persisting it\n"
        "    --capture-window SELECTOR : capture region = target window content bounds\n"
        "      (\"active\", \"0x<id>\"/\"<dec>\", \"title:SUB\"; omit = full desktop)\n"
        "    --stream-mode MODE        : default stream transport (h264, tiles, h264-only; env TRLINUX_STREAM_MODE)\n"
        "    --tile-baked-cursor       : bake XFixes cursor into tile pixels instead of CSS cursor sync\n");
}

static const char *get_arg(int argc, char **argv, const char *name) {
    size_t n = strlen(name);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], name) == 0 && i + 1 < argc) return argv[i+1];
        if (strncmp(argv[i], name, n) == 0 && argv[i][n] == '=') return argv[i] + n + 1;
    }
    return NULL;
}
static int has_flag(int argc, char **argv, const char *name) {
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], name) == 0) return 1;
    return 0;
}

static int default_state_path(char *out, size_t cap) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && rt[0]) snprintf(out, cap, "%s/trlinux.json", rt);
    else snprintf(out, cap, "/tmp/trlinux-%d.json", (int)getuid());
    return 0;
}

static int do_status(const char *state_path, int json_out) {
    pid_t pid = 0; uint16_t port = 0; char token[128] = {0}; char display[64] = {0}; char bind_ip[64] = {0};
    if (read_state_file(state_path, &pid, &port, token, sizeof(token), display, sizeof(display), bind_ip, sizeof(bind_ip)) != 0) {
        if (json_out) printf("{\"ok\":false,\"running\":false,\"error\":\"no state\"}\n");
        else printf("not running (no state)\n");
        return 1;
    }
    int alive = pid_alive(pid);
    /* try HTTP probe */
    int http_ok = 0;
    char http_body[8192]; http_body[0] = '\0';
    if (alive && port > 0) {
        /* simple probe via curl-less raw socket */
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in a; memset(&a,0,sizeof(a)); a.sin_family=AF_INET; a.sin_port=htons(port);
            const char *probe_ip = (bind_ip[0] && strcmp(bind_ip, "0.0.0.0") != 0) ? bind_ip : "127.0.0.1";
            inet_pton(AF_INET, probe_ip, &a.sin_addr);
            struct timeval tv; tv.tv_sec=2; tv.tv_usec=0; setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv)); setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
            if (connect(fd,(struct sockaddr*)&a,sizeof(a)) == 0) {
                char req[1024];
                if (token[0]) {
                    snprintf(req, sizeof(req),
                             "GET /status?token=%s HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\n\r\n",
                             token, probe_ip, (unsigned)port);
                } else {
                    snprintf(req, sizeof(req),
                             "GET /status HTTP/1.1\r\nHost: %s:%u\r\nConnection: close\r\n\r\n",
                             probe_ip, (unsigned)port);
                }
                send(fd, req, strlen(req), MSG_NOSIGNAL);
                char buf[8192]; ssize_t n = recv(fd, buf, sizeof(buf)-1, 0);
                if (n > 0) {
                    buf[n] = '\0';
                    char *body = strstr(buf, "\r\n\r\n");
                    if (body) { body += 4; strncpy(http_body, body, sizeof(http_body)-1); http_body[sizeof(http_body)-1]='\0'; http_ok = 1; }
                }
            }
            close(fd);
        }
    }
    if (json_out) {
        if (http_ok) {
            printf("%s\n", http_body);
        } else {
            printf("{\"ok\":%s,\"running\":%s,\"pid\":%d,\"port\":%u,\"display\":\"%s\",\"state\":\"%s\"}\n",
                   alive?"true":"false", alive?"true":"false", (int)pid, (unsigned)port, display, state_path);
        }
    } else {
        printf("pid=%d alive=%d port=%u display=%s http_ok=%d\n", (int)pid, alive, (unsigned)port, display, http_ok);
        if (http_ok) printf("%s\n", http_body);
    }
    return alive ? 0 : 1;
}

static int do_stop(const char *state_path, int json_out) {
    pid_t pid = 0; uint16_t port = 0; char token[128] = {0}; char display[64] = {0};
    if (read_state_file(state_path, &pid, &port, token, sizeof(token), display, sizeof(display), NULL, 0) != 0) {
        if (json_out) printf("{\"ok\":true,\"stopped\":false,\"reason\":\"no state\"}\n");
        else printf("no state\n");
        return 0;
    }
    int was_alive = pid_alive(pid);
    if (was_alive) {
        kill(pid, SIGTERM);
        for (int i = 0; i < 50; i++) {
            if (!pid_alive(pid)) break;
            usleep(100000);
        }
        if (pid_alive(pid)) {
            kill(pid, SIGKILL);
            usleep(100000);
        }
    }
    waitpid(pid, NULL, WNOHANG);
    remove_state_file(state_path);
    if (json_out) printf("{\"ok\":true,\"stopped\":true,\"pid\":%d,\"was_alive\":%s}\n", (int)pid, was_alive?"true":"false");
    else printf("stopped pid=%d was_alive=%d\n", (int)pid, was_alive);
    return 0;
}

/* Main-loop 50ms session state-machine & watchdog coordinator (F-02 / F-06 / F-07 / F-18 / F-19 / F-24).
 * Serializes all generation-stamped callback events and timeouts under app->mu,
 * detaching old tailrtc_t instances to retire_mu without calling tailrtc_destroy under lock. */
static void session_housekeeping_tick(app_t *app) {
    if (!app) return;
    if (pthread_mutex_trylock(&app->mu) != 0) return;

    uint64_t now = now_ms();
    uint64_t cur_gen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
    int do_hibernate = 0;
    const char *reason = NULL;

    if (app->have_offer && cur_gen > 0) {
        /* 1) Confirm pending on_connected for cur_gen (F-07 / P0-4) */
        if (__atomic_load_n(&app->pending_connect_gen, __ATOMIC_ACQUIRE) == cur_gen) {
            __atomic_store_n(&app->pending_connect_gen, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&app->media_active_flag, 1, __ATOMIC_RELEASE);
            app->disconnected_since_ms = 0;
            if (app->media) {
                tr_media_set_active(app->media, 1);
                tr_media_request_keyframe(app->media);
            }
        }

        /* 2) Check explicit HTTP DELETE teardown for cur_gen (F-19) */
        if (__atomic_load_n(&app->pending_teardown_gen, __ATOMIC_ACQUIRE) == cur_gen) {
            do_hibernate = 1;
            reason = "http DELETE session";
        }

        /* 3) Check generation-stamped on_disconnected callback for cur_gen (F-07 / F-24) */
        if (!do_hibernate && __atomic_load_n(&app->pending_disc_gen, __ATOMIC_ACQUIRE) == cur_gen) {
            int defer_for_reneg = 0;
            if (app->renegotiate_until_ms > 0 && now < app->renegotiate_until_ms) {
                tailrtc_stats_t rst;
                if (snapshot_rtc_stats(app, &rst) && (rst.connected || rst.ice_connected || rst.dtls_connected)) {
                    defer_for_reneg = 1;
                }
            }
            if (!defer_for_reneg) {
                do_hibernate = 1;
                reason = "peer disconnected";
            }
        }

        /* 4) Check connecting (20s) and silent-disconnect / send-stall (5s) watchdogs (F-07 / F-18) */
        if (!do_hibernate) {
            int ever_conn = (__atomic_load_n(&app->connected_gen, __ATOMIC_ACQUIRE) == cur_gen);
            int got_stats = 0;
            tailrtc_stats_t st;
            memset(&st, 0, sizeof(st));
            if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
                if (app->rtc && app->rtc_gen == cur_gen) {
                    tailrtc_get_stats(app->rtc, &st);
                    got_stats = 1;
                }
                pthread_mutex_unlock(&app->rtc_mu);
            }
            if (got_stats && st.connected) {
                if (!ever_conn) {
                    __atomic_store_n(&app->connected_gen, cur_gen, __ATOMIC_RELEASE);
                    ever_conn = 1;
                }
                __atomic_store_n(&app->last_rtc_ok_ms, now, __ATOMIC_RELEASE);
                app->disconnected_since_ms = 0;
            }

            if (!ever_conn) {
                if (app->offer_ms > 0 && now > app->offer_ms &&
                    (now - app->offer_ms) > app->connect_timeout_ms) {
                    /* F-07: re-verify connected_gen inside same app->mu critical section */
                    if (__atomic_load_n(&app->connected_gen, __ATOMIC_ACQUIRE) != cur_gen) {
                        do_hibernate = 1;
                        reason = "connecting timeout >20s";
                    }
                }
            } else if (!(app->renegotiate_until_ms > 0 && now < app->renegotiate_until_ms)) {
                if (got_stats) {
                    if (!st.connected) {
                        if (app->disconnected_since_ms == 0) {
                            app->disconnected_since_ms = now;
                        } else if (now > app->disconnected_since_ms &&
                                   (now - app->disconnected_since_ms) > app->disc_timeout_ms) {
                            do_hibernate = 1;
                            reason = "silent ice disconnect >5s";
                        }
                    }
                } else {
                    /* F-18: rtc_mu trylock contended -- do NOT blindly treat as alive forever;
                     * check atomic last_rtc_ok_ms so stalled sends cannot starve 5s cleanup. */
                    uint64_t last_ok = __atomic_load_n(&app->last_rtc_ok_ms, __ATOMIC_ACQUIRE);
                    if (last_ok > 0 && now > last_ok && (now - last_ok) > app->disc_timeout_ms) {
                        do_hibernate = 1;
                        reason = "rtc send stalled >5s";
                    }
                }
            }

            /* 5) F-02: First-IDR / dropped-IDR stepped retry (50/100/250/500ms) on static desktop */
            if (!do_hibernate && ever_conn &&
                __atomic_load_n(&app->media_active_flag, __ATOMIC_ACQUIRE) &&
                (__atomic_load_n(&app->sent_video_gen, __ATOMIC_ACQUIRE) != cur_gen ||
                 __atomic_load_n(&app->pending_idr_gen, __ATOMIC_ACQUIRE) == cur_gen)) {
                uint64_t due = __atomic_load_n(&app->next_idr_retry_ms, __ATOMIC_ACQUIRE);
                if (due == 0 || now >= due) {
                    static const uint64_t backoff_ms[4] = {50ull, 100ull, 250ull, 500ull};
                    int step = __atomic_load_n(&app->idr_retry_step, __ATOMIC_ACQUIRE);
                    if (step < 0) step = 0;
                    uint64_t delay = backoff_ms[step < 3 ? step : 3];
                    __atomic_store_n(&app->idr_retry_step, step < 3 ? step + 1 : 3, __ATOMIC_RELEASE);
                    __atomic_store_n(&app->next_idr_retry_ms, now + delay, __ATOMIC_RELEASE);
                    if (app->media) {
                        tr_media_request_keyframe(app->media);
                    }
                }
            }

            /* 6) Notify browser whether cursor pixels are embedded in stream */
            if (!do_hibernate &&
                __atomic_load_n(&app->pending_cursor_embedded_gen, __ATOMIC_ACQUIRE) == cur_gen) {
                int in_tiles =
                    (__atomic_load_n(&app->active_stream_mode, __ATOMIC_ACQUIRE) == TR_MEDIA_OUT_TILES);
                int embedded = in_tiles
                    ? (app->tile_baked_cursor_cli ||
                       __atomic_load_n(&app->tiles_show_cursor, __ATOMIC_ACQUIRE))
                    : 1;
                const char *cmsg = embedded
                    ? "{\"type\":\"cursor-embedded\",\"embedded\":true}"
                    : "{\"type\":\"cursor-embedded\",\"embedded\":false}";
                if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
                    if (app->rtc && app->rtc_gen == cur_gen) {
                        if (tailrtc_send_datachannel(app->rtc, cmsg, strlen(cmsg)) == 0) {
                            __atomic_store_n(&app->pending_cursor_embedded_gen, 0ull, __ATOMIC_RELEASE);
                        }
                    }
                    pthread_mutex_unlock(&app->rtc_mu);
                }
            }

            /* 6b) Tiles mode per-gen fallback state machine (timeout / small MTU / TACK stall) */
            if (!do_hibernate &&
                __atomic_load_n(&app->active_stream_mode, __ATOMIC_ACQUIRE) == TR_MEDIA_OUT_TILES) {
                uint32_t tst = tiles_state_get(app, cur_gen);
                const char *fb_reason = NULL;
                if (__atomic_load_n(&app->tiles_small_mtu_gen, __ATOMIC_ACQUIRE) == cur_gen) {
                    fb_reason = "peer max-message-size < 20480";
                } else if (tst == TR_TILES_ST_PENDING && ever_conn) {
                    if (app->tiles_conn_ms == 0) {
                        app->tiles_conn_ms = now;
                    } else if (now > app->tiles_conn_ms && (now - app->tiles_conn_ms) >= 2000ull) {
                        fb_reason = "tiles datachannel open timeout (>2000ms)";
                    }
                } else if (tst == TR_TILES_ST_ACTIVE) {
                    uint32_t lsent = __atomic_load_n(&app->tiles_last_sent_seq, __ATOMIC_ACQUIRE);
                    uint32_t acked = tiles_ack_get(app, cur_gen);
                    uint32_t unacked = (uint32_t)(lsent - acked);
                    if (unacked >= 2u) {
                        if (app->tiles_tack_stall_since_ms == 0 ||
                            app->tiles_tack_stall_acked != acked) {
                            app->tiles_tack_stall_since_ms = now;
                            app->tiles_tack_stall_acked = acked;
                            app->tiles_tack_reset_tried = 0;
                        } else if (now > app->tiles_tack_stall_since_ms) {
                            uint64_t stall_ms = now - app->tiles_tack_stall_since_ms;
                            if (stall_ms >= 5000ull && !app->tiles_tack_reset_tried) {
                                app->tiles_tack_reset_tried = 1;
                                app_log("tiles TACK stalled (%llums, unacked=%u, gen=%llu); resetting tile session",
                                        (unsigned long long)stall_ms, (unsigned)unacked,
                                        (unsigned long long)cur_gen);
                                if (app->media) {
                                    tr_media_reset_tile_session(app->media);
                                    tr_media_request_keyframe(app->media);
                                    tr_media_notify_send_ready(app->media);
                                }
                            } else if (stall_ms >= 10000ull) {
                                fb_reason = "tiles TACK stalled >10000ms";
                            }
                        }
                    } else {
                        app->tiles_tack_stall_since_ms = 0;
                        app->tiles_tack_reset_tried = 0;
                    }
                }

                if (fb_reason &&
                    (tiles_state_cas(app, cur_gen, TR_TILES_ST_PENDING, TR_TILES_ST_FALLBACK) ||
                     tiles_state_cas(app, cur_gen, TR_TILES_ST_ACTIVE, TR_TILES_ST_FALLBACK))) {
                    app_log("%s (gen=%llu); falling back to h264",
                            fb_reason, (unsigned long long)cur_gen);
                    __atomic_fetch_add(&app->tiles_fallback_count, 1, __ATOMIC_RELAXED);
                    __atomic_store_n(&app->active_stream_mode, (int)TR_MEDIA_OUT_H264, __ATOMIC_RELEASE);
                    __atomic_store_n(&app->tiles_dc_open_gen, 0ull, __ATOMIC_RELEASE);
                    if (app->media) {
                        tr_media_set_out_mode(app->media, TR_MEDIA_OUT_H264);
                        tr_media_request_keyframe(app->media);
                    }
                    if (__atomic_load_n(&app->client_wants_cursor_msg, __ATOMIC_ACQUIRE)) {
                        __atomic_store_n(&app->pending_cursor_embedded_gen, cur_gen, __ATOMIC_RELEASE);
                    }
                    const char *fb = "{\"type\":\"stream-mode\",\"mode\":\"h264\"}";
                    if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
                        if (app->rtc && app->rtc_gen == cur_gen) {
                            (void)tailrtc_send_datachannel(app->rtc, fb, strlen(fb));
                        }
                        pthread_mutex_unlock(&app->rtc_mu);
                    }
                }
            }
        }
    }

    if (do_hibernate) {
        app_log("session %s cleanup (%s)", app->session_id[0] ? app->session_id : "-", reason ? reason : "cleanup");
        __atomic_store_n(&app->media_active_flag, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_idr_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->active_stream_mode, (int)TR_MEDIA_OUT_H264, __ATOMIC_RELEASE);
        tiles_state_set(app, 0ull, TR_TILES_ST_IDLE);
        __atomic_store_n(&app->tiles_dc_open_gen, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&app->tiles_small_mtu_gen, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_cursor_embedded_gen, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&app->tiles_last_sent_seq, 0u, __ATOMIC_RELEASE);
        tiles_ack_reset(app, 0ull);
        __atomic_store_n(&app->tiles_bp_active, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->tiles_bp_since_ms, 0ull, __ATOMIC_RELEASE);
        app->tiles_conn_ms = 0;
        app->tiles_tack_stall_since_ms = 0;
        app->tiles_tack_stall_acked = 0;
        app->tiles_tack_reset_tried = 0;
        /* Stop capture & encode first so encode thread stops contending on rtc_mu */
        if (app->media) tr_media_set_active(app->media, 0);
        release_x11_modifiers_safe(app);
        stop_audio_locked(app);

        uint64_t ngen = __atomic_add_fetch(&app->active_rtc_gen, 1, __ATOMIC_ACQ_REL);
        rotate_rtc_instance_locked(app, ngen);

        app->have_offer = 0;
        app->session_id[0] = '\0';
        __atomic_store_n(&app->connected_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_connect_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_disc_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->pending_teardown_gen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&app->sent_video_gen, 0, __ATOMIC_RELEASE);
        app->offer_ms = 0;
        app->disconnected_since_ms = 0;
        app->renegotiate_until_ms = 0;
    }

    pthread_mutex_unlock(&app->mu);
}

static void clipboard_push_tick(app_t *app) {
    if (!app) return;
    int active_offer = 0;
    pthread_mutex_lock(&app->mu);
    active_offer = app->have_offer;
    pthread_mutex_unlock(&app->mu);
    if (!active_offer) return;

    uint64_t seen = __atomic_load_n(&app->clip_last_seen_ver, __ATOMIC_ACQUIRE);
    uint64_t pushed = __atomic_load_n(&app->clip_last_pushed_ver, __ATOMIC_ACQUIRE);
    int inited = __atomic_load_n(&app->clip_monitor_inited, __ATOMIC_ACQUIRE);
    uint64_t v = 0; int kind = 0; size_t tlen = 0;
    if (tr_clipboard_snapshot(NULL, &tlen, &v, &kind) != 0) return;
    if (!inited) {
        __atomic_store_n(&app->clip_last_seen_ver, v, __ATOMIC_RELEASE);
        __atomic_store_n(&app->clip_last_pushed_ver, v, __ATOMIC_RELEASE);
        __atomic_store_n(&app->clip_monitor_inited, 1, __ATOMIC_RELEASE);
        return;
    }
    if (v == seen || v == pushed) return;
    if (kind == 0) {
        /* cleared owner: do not send, but mark seen */
        __atomic_store_n(&app->clip_last_seen_ver, v, __ATOMIC_RELEASE);
        __atomic_store_n(&app->clip_last_pushed_ver, v, __ATOMIC_RELEASE);
        return;
    }

    /* Confirm viewer connected before building (avoid 2MB alloc/escape while disconnected). */
    {
        if (pthread_mutex_trylock(&app->rtc_mu) != 0) return; /* busy: retry next tick */
        int connected = 0;
        if (app->rtc) {
            tailrtc_stats_t st;
            memset(&st, 0, sizeof(st));
            tailrtc_get_stats(app->rtc, &st);
            connected = st.connected;
        }
        pthread_mutex_unlock(&app->rtc_mu);
        if (!connected) return; /* keep version unseen for reconnect push */
    }

    char *msg = NULL;
    char *text = NULL;
    int should_send = 0;

    if (kind == 2) {
        msg = strdup("{\"type\":\"clipboard-rich\"}");
        should_send = (msg != NULL);
    } else {
        /* kind == 1: text */
        if (tr_clipboard_snapshot(&text, &tlen, &v, &kind) != 0) { free(text); return; }
        if (kind != 1) { free(text); return; }
        size_t esc_cap = tlen * 6 + 64;
        char *esc = (char *)malloc(esc_cap);
        if (!esc) { free(text); return; }
        json_escape(text ? text : "", esc, esc_cap);
        size_t json_len = strlen(esc) + 64;
        if (json_len > 64 * 1024) {
            free(esc);
            if (tlen <= 2 * 1024 * 1024) {
                msg = strdup("{\"type\":\"clipboard-text\",\"fetch\":true}");
                should_send = (msg != NULL);
            } else {
                /* >2MB: do not send */
                __atomic_store_n(&app->clip_last_seen_ver, v, __ATOMIC_RELEASE);
                __atomic_store_n(&app->clip_last_pushed_ver, v, __ATOMIC_RELEASE);
                free(text);
                return;
            }
        } else {
            msg = (char *)malloc(json_len);
            if (msg) {
                snprintf(msg, json_len, "{\"type\":\"clipboard-text\",\"text\":\"%s\"}", esc);
                should_send = 1;
            }
            free(esc);
        }
    }

    if (should_send && msg) {
        int sr = -1;
        if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
            uint64_t agen = __atomic_load_n(&app->active_rtc_gen, __ATOMIC_ACQUIRE);
            if (app->rtc && app->rtc_gen == agen) {
                sr = tailrtc_send_datachannel(app->rtc, msg, strlen(msg));
            }
            pthread_mutex_unlock(&app->rtc_mu);
        } else {
            free(msg);
            free(text);
            return;
        }
        if (sr == 0) {
            __atomic_store_n(&app->clip_last_pushed_ver, v, __ATOMIC_RELEASE);
        }
    }
    free(msg);
    free(text);
}

static int g_width = 1920;
static int g_height = 1080;

/* Display size is kept next to the other host state so that a restart (by
 * the supervisor) brings the virtual display up at the requested size. */
static const char *display_settings_path(void) {
    static char path[600];
    static char dir[512];
    const char *env = getenv("STATE_DIRECTORY");
    if (env && *env) {
        snprintf(dir, sizeof(dir), "%s", env);
        char *colon = strchr(dir, ':');
        if (colon) *colon = '\0';
    } else {
        snprintf(dir, sizeof(dir), "/var/lib/tailremote");
    }
    snprintf(path, sizeof(path), "%.500s/display.json", dir);
    return path;
}

static int settings_valid(int w, int h) {
    return w >= 640 && w <= 4096 && h >= 480 && h <= 2160;
}

static void settings_load(void) {
    FILE *f = fopen(display_settings_path(), "rb");
    if (!f) return;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    int w = (int)json_get_number(buf, "width", 0);
    int h = (int)json_get_number(buf, "height", 0);
    if (settings_valid(w, h)) { g_width = w; g_height = h; }
    /* persisted window-capture mode; the CLI flag wins when given */
    if (!g_capture_window[0]) {
        json_get_string(buf, "captureWindow", g_capture_window, sizeof(g_capture_window));
    }
}

static int settings_save(int w, int h) {
    char tmp[620];
    snprintf(tmp, sizeof(tmp), "%s.tmp", display_settings_path());
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    if (g_capture_window[0]) {
        char esc_cw[256];
        json_escape(g_capture_window, esc_cw, sizeof(esc_cw));
        fprintf(f, "{\"width\":%d,\"height\":%d,\"captureWindow\":\"%s\"}\n", w, h, esc_cw);
    } else {
        fprintf(f, "{\"width\":%d,\"height\":%d}\n", w, h);
    }
    fclose(f);
    return rename(tmp, display_settings_path());
}

/* Persist the capture mode next to width/height so a service restart keeps
 * the single-app window mode the owner enabled. */
static int settings_save_capture(const char *selector) {
    snprintf(g_capture_window, sizeof(g_capture_window), "%s", selector ? selector : "");
    return settings_save(g_width, g_height);
}

/* The mode reply must reach the viewer before the host stops, so the stop is
 * requested from a detached thread one second later. */
static void *restart_soon(void *arg) {
    (void)arg;
    sleep(1);
    g_app.restart_requested = 1;
    g_app.running = 0;
    return NULL;
}

static int run_server(app_t *app, int foreground, int json_out) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    XInitThreads();
    tr_media_install_xerror_handler();

    app->http_buf_a = (char *)malloc(65536u);
    app->http_buf_b = (char *)malloc(65536u);
    if (!app->http_buf_a || !app->http_buf_b) {
        free(app->http_buf_a); app->http_buf_a = NULL;
        free(app->http_buf_b); app->http_buf_b = NULL;
        return 1;
    }

    app->connect_timeout_ms = env_timeout_ms("TRLINUX_CONNECT_TIMEOUT_MS", 20000ull, 1000ull, 60000ull);
    app->disc_timeout_ms = env_timeout_ms("TRLINUX_DISC_TIMEOUT_MS", 5000ull, 500ull, 30000ull);

    /* Start Xvfb */
    settings_load();
    app_log("display size %dx%d (settings %s)", g_width, g_height, display_settings_path());
    app->xvfb_pid = xvfb_start(app, g_width, g_height, &app->xvfb_started_by_us);
    /* The viewer draws its own cursor; hide the X pointer so the captured
     * desktop does not show a second one. Only on a display we own. */
    if (app->xvfb_started_by_us) x11_hide_pointer(app->display_name);

    /* Create initial generation-1 tailrtc instance */
    __atomic_store_n(&app->active_rtc_gen, 1, __ATOMIC_RELEASE);
    app->rtc_gen = 1;
    app->rtc = create_rtc_instance(app, 1, &app->rtc_ctx);
    if (!app->rtc) {
        fprintf(stderr, "tailrtc_create failed\n");
        xvfb_stop(app);
        return 2;
    }

    /* Create input (XTest) */
    app->input = tr_input_open_xtest(app->display_name);
    if (!app->input) {
        app_log("WARN: tr_input_open_xtest failed on %s (input injection unavailable)", app->display_name);
    } else {
        app_log("XTest input ready on %s", app->display_name);
    }

    /* Unicode text / Chinese input & rich key injection (x11_text) */
    app->x11 = x11_text_open(app->display_name);
    if (!app->x11) {
        app_log("WARN: x11_text_open failed on %s (text/key injection unavailable)", app->display_name);
    } else {
        app_log("x11_text ready on %s", app->display_name);
    }
    input_worker_start(app);

    /* Clipboard sync (X11 CLIPBOARD owner + watcher); non-fatal without X */
    if (tr_clipboard_start(app->display_name) != 0) {
        app_log("WARN: clipboard worker failed to start");
    } else {
        app_log("clipboard worker started on %s", app->display_name);
    }

    /* T8: optional session script (WM/terminal) once display is up. */
    if (app->session_cmd[0]) {
        app->session_pid = session_start(app->session_cmd, app->display_name);
        if (app->session_pid > 0) app_log("session started pid=%d cmd=%s", (int)app->session_pid, app->session_cmd);
    }

    /* Create media (two-tier demand + XDamage gating; F-04 / F-22) */
    tr_media_config mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.display_name = app->display_name;
    mcfg.width = 0; mcfg.height = 0; /* use screen */
    mcfg.fps = 30;
    mcfg.bitrate_kbps = 2000;
    mcfg.keyint_sec = 2;
    mcfg.capture_window = g_capture_window[0] ? g_capture_window : NULL;
    mcfg.on_frame = on_media_frame;
    mcfg.on_tile_packet = on_tile_packet;
    mcfg.can_send_tiles = can_send_tiles;
    mcfg.on_cursor_shape = on_cursor_shape;
    mcfg.on_log = on_media_log;
    mcfg.user = app;
    mcfg.out_mode = TR_MEDIA_OUT_H264;
    mcfg.tile_fps = 60;
    mcfg.tile_baked_cursor = app->tile_baked_cursor_cli;
    mcfg.start_paused = 1;
    mcfg.skip_clean_frames = 1;
    mcfg.idle_keepalive_ms = 1000;
    mcfg.enc_threads = 2;
    mcfg.disable_cursor_overlay = 0; /* F-22: preserve cursor shape overlay on captured frames */
    mcfg.track_cursor_moves = 1;

    app->media = tr_media_create(&mcfg);
    if (!app->media) {
        fprintf(stderr, "tr_media_create failed\n");
        tailrtc_destroy(app->rtc); app->rtc = NULL;
        rtc_cb_leave(app->rtc_ctx); app->rtc_ctx = NULL;
        drain_rtc_retire_queue(app, 1);
        input_worker_stop(app);
        if (app->input) { tr_input_close(app->input); app->input = NULL; }
        if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
        tr_clipboard_stop();
        session_stop(app->session_pid); app->session_pid = 0;
        xvfb_stop(app);
        return 3;
    }

    /* Start HTTP */
    tr_httpd_config hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.bind_addr = app->bind_addr;
    hcfg.port = app->port;
    hcfg.web_root = app->web_root;
    hcfg.token = app->no_token ? "" : app->token;
    hcfg.allow_cidrs = app->allow_cidrs[0] ? app->allow_cidrs : NULL;
    hcfg.cookie_ttl_sec = app->cookie_ttl_sec;
    hcfg.inline_status_fn = inline_status_cb;
    /* Invariant: all HTTP handling runs serially on the single accept thread;
     * httpd.c must not become per-connection threaded without adding locks. */
    hcfg.handler = handle_http;
    hcfg.user = app;
    app->httpd = tr_httpd_create(&hcfg);
    if (!app->httpd || tr_httpd_start(app->httpd) != 0) {
        fprintf(stderr, "httpd start failed on %s:%u\n", app->bind_addr, (unsigned)app->port);
        if (app->httpd) { tr_httpd_destroy(app->httpd); app->httpd = NULL; }
        pthread_mutex_lock(&app->rtc_mu);
        tailrtc_t *ertc = app->rtc; rtc_cb_ctx_t *ectx = app->rtc_ctx;
        app->rtc = NULL; app->rtc_ctx = NULL; app->rtc_gen = 0;
        pthread_mutex_unlock(&app->rtc_mu);
        if (ertc) tailrtc_destroy(ertc);
        if (ectx) rtc_cb_leave(ectx);
        drain_rtc_retire_queue(app, 1);
        tr_media_destroy(app->media); app->media = NULL;
        input_worker_stop(app);
        if (app->input) { tr_input_close(app->input); app->input = NULL; }
        if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
        tr_clipboard_stop();
        session_stop(app->session_pid); app->session_pid = 0;
        xvfb_stop(app);
        return 4;
    }
    app->port = tr_httpd_port(app->httpd);

    /* Start media capture+encode (F-04: preserves any active=1 set by early /api/offer!) */
    if (tr_media_start(app->media) != 0) {
        fprintf(stderr, "tr_media_start failed\n");
        tr_httpd_stop(app->httpd); tr_httpd_destroy(app->httpd); app->httpd = NULL;
        pthread_mutex_lock(&app->rtc_mu);
        tailrtc_t *ertc = app->rtc; rtc_cb_ctx_t *ectx = app->rtc_ctx;
        app->rtc = NULL; app->rtc_ctx = NULL; app->rtc_gen = 0;
        pthread_mutex_unlock(&app->rtc_mu);
        if (ertc) tailrtc_destroy(ertc);
        if (ectx) rtc_cb_leave(ectx);
        drain_rtc_retire_queue(app, 1);
        tr_media_destroy(app->media); app->media = NULL;
        input_worker_stop(app);
        if (app->input) { tr_input_close(app->input); app->input = NULL; }
        if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
        tr_clipboard_stop();
        session_stop(app->session_pid); app->session_pid = 0;
        xvfb_stop(app);
        return 5;
    }

    app->start_ms = now_ms();
    app->running = 1;
    write_state_file(app, getpid());

    app_log("started pid=%d port=%u display=%s web_root=%s", (int)getpid(), (unsigned)app->port, app->display_name, app->web_root);
    const char *url_host = (app->bind_addr[0] && strcmp(app->bind_addr, "0.0.0.0") != 0) ? app->bind_addr : "127.0.0.1";
    char url_buf[4096];
    if (app->no_token) {
        snprintf(url_buf, sizeof(url_buf), "http://%s:%u/", url_host, (unsigned)app->port);
        app_log("auth=no-token allow_cidrs=%s", app->allow_cidrs[0] ? app->allow_cidrs : "(bind-scoped)");
    } else {
        snprintf(url_buf, sizeof(url_buf), "http://%s:%u/", url_host, (unsigned)app->port);
        app_log("auth=token (the token is not logged; it is in the state file, mode 0600)");
    }
    app_log("url=%s", url_buf);

    if (foreground && json_out) {
        printf("{\"ok\":true,\"running\":true,\"pid\":%d,\"port\":%u,\"display\":\"%s\",\"token\":\"%s\",\"no_token\":%s,\"url\":\"%s\"}\n",
               (int)getpid(), (unsigned)app->port, app->display_name, app->no_token ? "" : app->token,
               app->no_token ? "true" : "false", url_buf);
        fflush(stdout);
    }

    /* P5: init clipboard monitor baseline (startup version). */
    {
        uint64_t v = 0; int k = 0; size_t tl = 0;
        if (tr_clipboard_snapshot(NULL, &tl, &v, &k) == 0) {
            __atomic_store_n(&app->clip_last_seen_ver, v, __ATOMIC_RELEASE);
            __atomic_store_n(&app->clip_last_pushed_ver, v, __ATOMIC_RELEASE);
            __atomic_store_n(&app->clip_monitor_inited, 1, __ATOMIC_RELEASE);
        }
    }

    unsigned int loop_tick = 0;
    while (app->running) {
        usleep(50000); /* 50ms tick for fast retire/DELETE/IDR-retry with <0.01% idle CPU */
        session_housekeeping_tick(app);
        drain_rtc_retire_queue(app, 0); /* F-06: destroy retired tailrtc_t with ZERO locks held */
        loop_tick++;
        if ((loop_tick & 3u) == 0u) {
            clipboard_push_tick(app); /* 200ms cadence preserved */
        }
    }

    app_log("stopping...");
    /* cleanup */
    __atomic_store_n(&app->media_active_flag, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&app->active_rtc_gen, 1, __ATOMIC_ACQ_REL);
    tr_media_stop(app->media);
    pthread_mutex_lock(&app->mu);
    stop_audio_locked(app);
    pthread_mutex_unlock(&app->mu);
    tr_httpd_stop(app->httpd);
    tr_httpd_destroy(app->httpd); app->httpd = NULL;

    /* Join all TailRTC I/O threads before freeing app->media so DC callbacks
     * (TACK / request-keyframe / tiles open) can never dereference freed media. */
    tailrtc_t *final_rtc = NULL;
    rtc_cb_ctx_t *final_ctx = NULL;
    pthread_mutex_lock(&app->rtc_mu);
    final_rtc = app->rtc;
    final_ctx = app->rtc_ctx;
    app->rtc = NULL;
    app->rtc_ctx = NULL;
    app->rtc_gen = 0;
    pthread_mutex_unlock(&app->rtc_mu);
    if (final_rtc) tailrtc_destroy(final_rtc);
    if (final_ctx) rtc_cb_leave(final_ctx);
    drain_rtc_retire_queue(app, 1);

    tr_media_destroy(app->media); app->media = NULL;

    input_worker_stop(app);
    if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
    if (app->input) { tr_input_close(app->input); app->input = NULL; }
    tr_clipboard_stop();
    session_stop(app->session_pid); app->session_pid = 0;
    xvfb_stop(app);
    remove_state_file(app->state_path);
    free(app->http_buf_a); app->http_buf_a = NULL;
    free(app->http_buf_b); app->http_buf_b = NULL;
    app_log("stopped cleanly%s", app->restart_requested ? " (restart requested)" : "");
    return app->restart_requested ? 75 : 0;
}

static int cidr_spec_has_prefix0(const char *spec) {
    if (!spec || !spec[0]) return 0;
    const char *p = spec;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *end = p;
        while (*end && *end != ',') end++;
        const char *slash = NULL;
        for (const char *q = p; q < end; q++) if (*q == '/') { slash = q; break; }
        if (slash) {
            char *ep = NULL;
            long v = strtol(slash + 1, &ep, 10);
            while (ep && *ep != ',' && *ep != '\0' && (*ep == ' ' || *ep == '\t')) ep++;
            if (ep && ep <= end && v == 0) return 1;
        }
        p = (*end == ',') ? end + 1 : end;
    }
    return 0;
}

static int do_start(int argc, char **argv) {
    int json_out = has_flag(argc, argv, "--json");
    int foreground = has_flag(argc, argv, "--foreground");
    const char *port_s = get_arg(argc, argv, "--port");
    const char *bind_s = get_arg(argc, argv, "--bind");
    const char *display_s = get_arg(argc, argv, "--display");
    const char *web_root_s = get_arg(argc, argv, "--web-root");
    const char *token_s = get_arg(argc, argv, "--token");
    const char *state_s = get_arg(argc, argv, "--state");
    const char *allow_cidr_s = get_arg(argc, argv, "--allow-cidr");
    const char *session_s = get_arg(argc, argv, "--session");
    const char *capture_window_s = get_arg(argc, argv, "--capture-window");
    const char *stream_mode_s = get_arg(argc, argv, "--stream-mode");
    const char *cookie_ttl_s = get_arg(argc, argv, "--cookie-ttl");
    int tile_baked_cursor = !has_flag(argc, argv, "--no-tile-baked-cursor");
    if (has_flag(argc, argv, "--tile-baked-cursor")) tile_baked_cursor = 1;
    int no_token = has_flag(argc, argv, "--no-token");
    int ephemeral_token = has_flag(argc, argv, "--ephemeral-token");

    app_t *app = &g_app;
    memset(app, 0, sizeof(*app));
    pthread_mutex_init(&app->mu, NULL);
    pthread_mutex_init(&app->rtc_mu, NULL);
    pthread_mutex_init(&app->retire_mu, NULL);
    pthread_mutex_init(&app->input_mu, NULL);
    pthread_mutex_init(&app->input_q_mu, NULL);
    pthread_cond_init(&app->input_q_cv, NULL);
    app->default_stream_cfg = TR_STREAM_CFG_H264;
    app->tile_baked_cursor_cli = tile_baked_cursor;
    {
        const char *mode_val = stream_mode_s;
        if (!mode_val || !mode_val[0]) {
            mode_val = getenv("TRLINUX_STREAM_MODE");
        }
        if (mode_val && mode_val[0]) {
            if (parse_stream_cfg_mode(mode_val, &app->default_stream_cfg) != 0) {
                if (json_out) {
                    printf("{\"ok\":false,\"error\":\"invalid --stream-mode (expected h264, tiles, or h264-only)\"}\n");
                } else {
                    fprintf(stderr, "ERROR: invalid --stream-mode '%s' (expected h264, tiles, or h264-only)\n", mode_val);
                }
                return 2;
            }
        }
    }
    app->port = port_s ? (uint16_t)atoi(port_s) : 18989;
    strncpy(app->bind_addr, bind_s ? bind_s : "127.0.0.1", sizeof(app->bind_addr)-1);
    strncpy(app->display_name, display_s ? display_s : ":97", sizeof(app->display_name)-1);
    if (allow_cidr_s && allow_cidr_s[0]) {
        strncpy(app->allow_cidrs, allow_cidr_s, sizeof(app->allow_cidrs)-1);
    }
    app->no_token = no_token;
    app->ephemeral_token = ephemeral_token;
    app->cookie_ttl_sec = TR_HTTPD_DEFAULT_COOKIE_TTL_SEC;
    if (cookie_ttl_s && cookie_ttl_s[0]) {
        char *ep = NULL;
        unsigned long long v = strtoull(cookie_ttl_s, &ep, 10);
        if (!ep || *ep != '\0' || cookie_ttl_s[0] == '-' || v > 315360000ull) {
            if (json_out) {
                printf("{\"ok\":false,\"error\":\"invalid --cookie-ttl (expected 0..315360000 seconds)\"}\n");
            } else {
                fprintf(stderr, "ERROR: invalid --cookie-ttl '%s'\n", cookie_ttl_s);
            }
            return 2;
        }
        app->cookie_ttl_sec = (uint32_t)v;
    }
    if (state_s) strncpy(app->state_path, state_s, sizeof(app->state_path)-1);
    else default_state_path(app->state_path, sizeof(app->state_path));
    if (session_s && session_s[0]) strncpy(app->session_cmd, session_s, sizeof(app->session_cmd)-1);
    /* CLI window-capture selector wins over the persisted display.json one
     * (settings_load runs later in run_server and skips a non-empty flag). */
    if (capture_window_s) {
        snprintf(g_capture_window, sizeof(g_capture_window), "%s", capture_window_s);
    }

    /* T1: --bind must be a legal IPv4 literal (no fallback to wildcard). */
    if (bind_s && bind_s[0]) {
        struct in_addr btmp;
        if (inet_pton(AF_INET, bind_s, &btmp) != 1) {
            if (json_out) {
                printf("{\"ok\":false,\"error\":\"--bind must be a single IPv4 address\"}\n");
            } else {
                fprintf(stderr, "ERROR: --bind must be a single IPv4 address\n");
            }
            return 2;
        }
    }

    /* Safety guard: refuse unauthenticated wildcard bind without CIDR allowlist */
    if (app->no_token &&
        (app->bind_addr[0] == '\0' || strcmp(app->bind_addr, "0.0.0.0") == 0) &&
        app->allow_cidrs[0] == '\0') {
        if (json_out) {
            printf("{\"ok\":false,\"error\":\"--no-token requires --allow-cidr or a specific --bind address (not 0.0.0.0)\"}\n");
        } else {
            fprintf(stderr, "ERROR: --no-token requires --allow-cidr or a specific --bind address (not 0.0.0.0)\n");
        }
        return 2;
    }
    /* Safety guard: refuse unauthenticated mode when any CIDR entry is /0 (allows everyone) */
    if (app->no_token && cidr_spec_has_prefix0(app->allow_cidrs)) {
        if (json_out) {
            printf("{\"ok\":false,\"error\":\"--no-token refuses a /0 allowlist entry\"}\n");
        } else {
            fprintf(stderr, "ERROR: --no-token refuses a /0 allowlist entry\n");
        }
        return 2;
    }

    if (web_root_s) {
        strncpy(app->web_root, web_root_s, sizeof(app->web_root)-1);
    } else {
        if (access("web/index.html", R_OK) == 0) strncpy(app->web_root, "web", sizeof(app->web_root)-1);
        else if (access("/var/lib/tailremote/web/index.html", R_OK) == 0) strncpy(app->web_root, "/var/lib/tailremote/web", sizeof(app->web_root)-1);
        else strncpy(app->web_root, "web", sizeof(app->web_root)-1);
    }
    if (app->no_token) {
        app->token[0] = '\0';
    } else if (token_s && token_s[0]) {
        strncpy(app->token, token_s, sizeof(app->token)-1);
    } else if (app->ephemeral_token) {
        gen_token(app->token, sizeof(app->token));
    } else {
        char tok_path[600];
        const char *sdir = getenv("STATE_DIRECTORY");
        if (sdir && sdir[0]) {
            char dir[512];
            snprintf(dir, sizeof(dir), "%s", sdir);
            char *colon = strchr(dir, ':');
            if (colon) *colon = '\0';
            snprintf(tok_path, sizeof(tok_path), "%.500s/token", dir);
        } else {
            snprintf(tok_path, sizeof(tok_path), "%.580s.token", app->state_path);
        }
        int created = 0;
        if (tr_httpd_token_file_load_or_create(tok_path, app->token, sizeof(app->token), &created) != 0) {
            fprintf(stderr, "WARN: persisted token file '%s' unusable; falling back to ephemeral token\n", tok_path);
            gen_token(app->token, sizeof(app->token));
        }
    }

    /* refuse if already running */
    {
        pid_t oldpid = 0; uint16_t oldport = 0; char oldtok[128]={0}; char olddisp[64]={0};
        if (read_state_file(app->state_path, &oldpid, &oldport, oldtok, sizeof(oldtok), olddisp, sizeof(olddisp), NULL, 0) == 0) {
            if (pid_alive(oldpid)) {
                if (json_out) printf("{\"ok\":false,\"running\":true,\"pid\":%d,\"port\":%u,\"error\":\"already running\"}\n", (int)oldpid, (unsigned)oldport);
                else fprintf(stderr, "already running pid=%d port=%u\n", (int)oldpid, (unsigned)oldport);
                return 1;
            }
            /* stale state */
            remove_state_file(app->state_path);
        }
    }

    if (foreground) {
        return run_server(app, 1, json_out);
    }

    /* daemonize: fork */
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        /* child: become session leader, detach */
        setsid();
        /* redirect stdio to log */
        char logpath[1200];
        snprintf(logpath, sizeof(logpath), "%.1190s.log", app->state_path);
        int lfd = open(logpath, O_CREAT | O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (lfd >= 0) {
            dup2(lfd, STDOUT_FILENO);
            dup2(lfd, STDERR_FILENO);
            if (lfd > 2) close(lfd);
        }
        /* second fork not needed; setsid is enough */
        int rc = run_server(app, 0, 0);
        _exit(rc);
    }

    /* parent: wait for state file to appear */
    int ok = 0;
    uint16_t rport = 0; pid_t rpid = 0; char rtok[128]={0}; char rdisp[64]={0};
    for (int i = 0; i < 100; i++) {
        usleep(100000);
        /* check child alive */
        int st = 0; pid_t wr = waitpid(pid, &st, WNOHANG);
        if (wr == pid) {
            /* child exited early */
            if (json_out) printf("{\"ok\":false,\"error\":\"child exited early\",\"exit_status\":%d}\n", st);
            else fprintf(stderr, "child exited early status=%d\n", st);
            return 1;
        }
        if (read_state_file(app->state_path, &rpid, &rport, rtok, sizeof(rtok), rdisp, sizeof(rdisp), NULL, 0) == 0) {
            /* also probe using the actual bound address when non-wildcard */
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd >= 0) {
                struct sockaddr_in a; memset(&a,0,sizeof(a)); a.sin_family=AF_INET; a.sin_port=htons(rport);
                const char *probe_ip = (app->bind_addr[0] && strcmp(app->bind_addr, "0.0.0.0") != 0) ? app->bind_addr : "127.0.0.1";
                inet_pton(AF_INET, probe_ip, &a.sin_addr);
                struct timeval tv; tv.tv_sec=1; tv.tv_usec=0; setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv)); setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
                if (connect(fd,(struct sockaddr*)&a,sizeof(a)) == 0) { ok = 1; close(fd); break; }
                close(fd);
            }
        }
    }
    if (!ok) {
        /* last read */
        read_state_file(app->state_path, &rpid, &rport, rtok, sizeof(rtok), rdisp, sizeof(rdisp), NULL, 0);
    }
    const char *url_host = (app->bind_addr[0] && strcmp(app->bind_addr, "0.0.0.0") != 0) ? app->bind_addr : "127.0.0.1";
    const char *eff_tok = app->no_token ? "" : (rtok[0] ? rtok : app->token);
    char url_buf[4096];
    if (app->no_token) snprintf(url_buf, sizeof(url_buf), "http://%.63s:%u/", url_host, (unsigned)rport);
    else snprintf(url_buf, sizeof(url_buf), "http://%.63s:%u/?token=%.127s", url_host, (unsigned)rport, eff_tok);
    if (json_out) {
        printf("{\"ok\":%s,\"running\":%s,\"pid\":%d,\"port\":%u,\"display\":\"%s\",\"token\":\"%s\",\"no_token\":%s,\"url\":\"%s\",\"state\":\"%s\"}\n",
               ok?"true":"false", ok?"true":"false", (int)(rpid?rpid:pid), (unsigned)rport, rdisp[0]?rdisp:app->display_name,
               eff_tok, app->no_token?"true":"false", url_buf, app->state_path);
    } else {
        printf("started pid=%d port=%u url=%s\n", (int)(rpid?rpid:pid), (unsigned)rport, url_buf);
    }
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return 2; }
    const char *cmd = argv[1];
    char state_path[512]; default_state_path(state_path, sizeof(state_path));
    const char *state_s = get_arg(argc, argv, "--state");
    if (state_s) strncpy(state_path, state_s, sizeof(state_path)-1);

    if (strcmp(cmd, "start") == 0) {
        return do_start(argc, argv);
    } else if (strcmp(cmd, "status") == 0) {
        return do_status(state_path, has_flag(argc, argv, "--json"));
    } else if (strcmp(cmd, "stop") == 0) {
        return do_stop(state_path, has_flag(argc, argv, "--json"));
    } else if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        usage(); return 0;
    } else {
        fprintf(stderr, "unknown command: %s\n", cmd);
        usage(); return 2;
    }
}
