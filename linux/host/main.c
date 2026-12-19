/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "httpd.h"
#include "tr_media.h"
#include "tr_audio.h"
#include "clipboard.h"
#include "x11_text.h"
#include "tailrtc.h"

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

typedef struct {
    volatile int running;
    volatile uint64_t frames_in;
    volatile uint64_t bytes_in;
    pthread_mutex_t mu;
    pthread_mutex_t rtc_mu;

    tailrtc_t *rtc;
    tr_media *media;
    tr_input *input;
    tr_httpd *httpd;
    x11_text *x11;

    char token[128];
    int no_token;
    char allow_cidrs[512];
    char web_root[512];
    char display_name[64];
    char bind_addr[64];
    uint16_t port;
    char state_path[512];
    uint32_t session_seq;

    pid_t xvfb_pid;
    int xvfb_started_by_us;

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

    /* audio (optional; started only when negotiated) */
    tr_audio *audio;
    int audio_started;
    char audio_error[256];

    /* P5: clipboard push monitor state */
    volatile uint64_t clip_last_seen_ver;   /* version known seen (POST/clear) - do not push */
    volatile uint64_t clip_last_pushed_ver; /* version last pushed to a viewer */
    volatile int clip_monitor_inited;
} app_t;

static app_t g_app;

static int g_width;
static int g_height;
static int settings_valid(int w, int h);
static int settings_save(int w, int h);
static void *restart_soon(void *arg);

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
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

static size_t collect_host_ips(const char **out, char buf[][64], size_t max_out) {
    size_t n = 0;
    /* always include loopback first */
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
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.tmp", app->state_path);
    int tfd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (tfd < 0) return -1;
    FILE *f = fdopen(tfd, "w");
    if (!f) { close(tfd); unlink(tmp); return -1; }
    fprintf(f,
            "{\n"
            "  \"pid\": %d,\n"
            "  \"port\": %u,\n"
            "  \"token\": \"%s\",\n"
            "  \"display\": \"%s\",\n"
            "  \"web_root\": \"%s\",\n"
            "  \"bind\": \"%s\",\n"
            "  \"version\": \"%s\"\n"
            "}\n",
            (int)pid, (unsigned)app->port, app->token, app->display_name,
            app->web_root, app->bind_addr, TR_HOST_VERSION);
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

static pid_t xvfb_start(const char *display_name, int width, int height, int *started_by_us) {
    if (started_by_us) *started_by_us = 0;
    /* if already there, don't kill someone else's */
    if (xvfb_wait_ready(display_name, 0) == 0) {
        app_log("X display %s already present, reusing", display_name);
        return -1;
    }
    char screen[64];
    snprintf(screen, sizeof(screen), "%dx%dx24", width, height);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        /* child */
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); dup2(devnull, STDERR_FILENO); if (devnull>2) close(devnull); }
        /* detach a bit */
        setsid();
        execlp("Xvfb", "Xvfb", display_name, "-screen", "0", screen, "-nolisten", "tcp", "-ac", (char *)NULL);
        _exit(127);
    }
    /* parent: wait for readiness */
    if (xvfb_wait_ready(display_name, 3000) != 0) {
        app_log("Xvfb %s not ready after 3s (pid %d)", display_name, (int)pid);
        /* still return pid; maybe it becomes ready */
    } else {
        app_log("Xvfb started on %s (pid %d)", display_name, (int)pid);
    }
    if (started_by_us) *started_by_us = 1;
    return pid;
}

static void xvfb_stop(pid_t pid, int started_by_us) {
    if (!started_by_us || pid <= 0) return;
    kill(pid, SIGTERM);
    /* reap */
    for (int i = 0; i < 20; i++) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return;
        usleep(50000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, WNOHANG);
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

/* ---------- tailrtc callbacks ---------- */

static void on_connected(void *ud) { (void)ud; app_log("tailrtc: connected"); }
static void on_disconnected(void *ud) {
    app_t *app = (app_t *)ud;
    app_log("tailrtc: disconnected");
    /* T4: a modifier must not survive the session it belonged to. */
    if (app && app->x11) x11_text_release_all_modifiers(app->x11);
}
static void on_request_keyframe(void *ud) {
    app_t *app = (app_t *)ud;
    if (app->media) tr_media_request_keyframe(app->media);
}
static void on_target_bitrate(void *ud, uint32_t bps) {
    app_t *app = (app_t *)ud;
    if (app->media) tr_media_set_target_bitrate(app->media, bps);
}
static void on_dc_open(void *ud, const char *label) {
    (void)ud; app_log("datachannel open: %s", label ? label : "(null)");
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

static void handle_input_binary(app_t *app, const uint8_t *data, size_t len) {
    if (!app->input || len < 2) return;
    int sw = 1920, sh = 1080, dpi = 96;
    if (app->media) tr_media_get_geometry(app->media, &sw, &sh, &dpi);
    uint8_t type = data[0];
    switch (type) {
    case 0x01: /* mouse move */
        if (len >= 10) {
            uint16_t nx = (uint16_t)(data[2] | ((uint16_t)data[3] << 8));
            uint16_t ny = (uint16_t)(data[4] | ((uint16_t)data[5] << 8));
            int x = (int)((nx / 65535.0) * (sw > 0 ? sw - 1 : 0));
            int y = (int)((ny / 65535.0) * (sh > 0 ? sh - 1 : 0));
            tr_input_xtest_mouse_move(app->input, x, y);
        }
        break;
    case 0x02: /* mouse down */
    case 0x03: /* mouse up */
        if (len >= 7) {
            uint8_t btn = data[2];
            uint16_t nx = (uint16_t)(data[3] | ((uint16_t)data[4] << 8));
            uint16_t ny = (uint16_t)(data[5] | ((uint16_t)data[6] << 8));
            int x = (int)((nx / 65535.0) * (sw > 0 ? sw - 1 : 0));
            int y = (int)((ny / 65535.0) * (sh > 0 ? sh - 1 : 0));
            unsigned int xbtn = 1;
            if (btn == 1) xbtn = 2; /* middle */
            else if (btn == 2) xbtn = 3; /* right */
            else xbtn = 1; /* left */
            tr_input_xtest_mouse_move(app->input, x, y);
            tr_input_xtest_mouse_button(app->input, xbtn, type == 0x02 ? 1 : 0);
        }
        break;
    case 0x04: /* wheel */
        if (len >= 15) {
            /* flags at 2, dx at 7 float, dy at 11 float */
            float dy;
            memcpy(&dy, data + 11, 4);
            /* negative dy -> scroll up (button 4), positive -> down (button 5) */
            int ticks = (int)(dy / 30.0f);
            if (ticks == 0 && dy != 0.0f) ticks = dy > 0 ? 1 : -1;
            if (ticks < 0) {
                for (int i = 0; i < -ticks && i < 20; i++) { tr_input_xtest_mouse_button(app->input, 4, 1); tr_input_xtest_mouse_button(app->input, 4, 0); }
            } else if (ticks > 0) {
                for (int i = 0; i < ticks && i < 20; i++) { tr_input_xtest_mouse_button(app->input, 5, 1); tr_input_xtest_mouse_button(app->input, 5, 0); }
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

static void handle_input_json(app_t *app, const char *msg, size_t len) {
    if (!app->input && !app->x11) return;
    char type[64] = {0};
    char buf[8192];
    size_t n = len < sizeof(buf)-1 ? len : sizeof(buf)-1;
    memcpy(buf, msg, n); buf[n] = '\0';
    if (json_get_string(buf, "type", type, sizeof(type)) != 0) return;
    int sw = 1920, sh = 1080, dpi = 96;
    if (app->media) tr_media_get_geometry(app->media, &sw, &sh, &dpi);
    if (strcmp(type, "mouse_move") == 0 || strcmp(type, "mousemove") == 0) {
        double x = json_get_number(buf, "x", 0); double y = json_get_number(buf, "y", 0);
        tr_input_xtest_mouse_move(app->input, (int)(x * (sw>0?sw-1:0)), (int)(y * (sh>0?sh-1:0)));
    } else if (strcmp(type, "mouse_down") == 0 || strcmp(type, "mousedown") == 0) {
        double x = json_get_number(buf, "x", 0); double y = json_get_number(buf, "y", 0);
        int btn = (int)json_get_number(buf, "button", 0);
        unsigned int xbtn = (btn==2)?3:((btn==1)?2:1);
        tr_input_xtest_mouse_move(app->input, (int)(x * (sw>0?sw-1:0)), (int)(y * (sh>0?sh-1:0)));
        tr_input_xtest_mouse_button(app->input, xbtn, 1);
    } else if (strcmp(type, "mouse_up") == 0 || strcmp(type, "mouseup") == 0) {
        double x = json_get_number(buf, "x", 0); double y = json_get_number(buf, "y", 0);
        int btn = (int)json_get_number(buf, "button", 0);
        unsigned int xbtn = (btn==2)?3:((btn==1)?2:1);
        tr_input_xtest_mouse_move(app->input, (int)(x * (sw>0?sw-1:0)), (int)(y * (sh>0?sh-1:0)));
        tr_input_xtest_mouse_button(app->input, xbtn, 0);
    } else if (strcmp(type, "click") == 0) {
        double x = json_get_number(buf, "x", 0); double y = json_get_number(buf, "y", 0);
        int btn = (int)json_get_number(buf, "button", 0);
        unsigned int xbtn = (btn==2)?3:((btn==1)?2:1);
        tr_input_xtest_mouse_move(app->input, (int)(x * (sw>0?sw-1:0)), (int)(y * (sh>0?sh-1:0)));
        tr_input_xtest_mouse_button(app->input, xbtn, 1);
        tr_input_xtest_mouse_button(app->input, xbtn, 0);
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
}

static void on_dc_message(void *ud, const uint8_t *data, size_t len) {
    app_t *app = (app_t *)ud;
    if (!data || len == 0) return;
    /* Binary frames start with 0x01..0x06; JSON starts with '{' */
    if (data[0] >= 0x01 && data[0] <= 0x06) {
        handle_input_binary(app, data, len);
        return;
    }
    if (data[0] == '{') {
        handle_input_json(app, (const char *)data, len);
        return;
    }
    /* ignore unknown */
}

static void on_media_frame(void *user, const tr_media_frame *f) {
    app_t *app = (app_t *)user;
    if (!app || !f || !f->data || f->len == 0) return;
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
    if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
        if (app->rtc) r = tailrtc_send_video_frame_ex(app->rtc, &vf);
        pthread_mutex_unlock(&app->rtc_mu);
    }
    if (r >= 0) {
        __atomic_fetch_add(&app->frames_in, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&app->bytes_in, (uint64_t)f->len, __ATOMIC_RELAXED);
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
    if (pthread_mutex_trylock(&app->rtc_mu) == 0) {
        if (app->rtc) (void)tailrtc_send_audio_packet(app->rtc, opus_data, len, rtp_ts_48khz);
        pthread_mutex_unlock(&app->rtc_mu);
    }
}

static tailrtc_t *create_rtc_instance(app_t *app) {
    tailrtc_config_t rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.user_data = app;
    rcfg.on_connected = on_connected;
    rcfg.on_disconnected = on_disconnected;
    rcfg.on_request_keyframe = on_request_keyframe;
    rcfg.on_target_bitrate = on_target_bitrate;
    rcfg.on_datachannel_open = on_dc_open;
    rcfg.on_datachannel_message = on_dc_message;
    rcfg.max_bitrate_bps = 4000000;
    rcfg.min_bitrate_bps = 300000;
    rcfg.tailscale_only = 0;
    tailrtc_t *rtc = tailrtc_create(&rcfg);
    if (rtc) tailrtc_set_tailscale_only(rtc, 0);
    return rtc;
}

static void stop_audio(app_t *app) {
    if (!app) return;
    if (app->audio) {
        tr_audio_stop(app->audio);
        tr_audio_destroy(app->audio);
        app->audio = NULL;
    }
    app->audio_started = 0;
}

static void maybe_start_audio(app_t *app) {
    if (!app || !app->rtc) return;
    tailrtc_stats_t st;
    memset(&st, 0, sizeof(st));
    tailrtc_get_stats(app->rtc, &st);
    if (!st.audio_enabled) {
        /* No audio negotiated: do not start. If it was running (renegotiate off), stop. */
        if (app->audio_started) {
            app_log("audio no longer negotiated, stopping capture");
            stop_audio(app);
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

static void build_status_json(app_t *app, char *body_buf, size_t body_buf_cap) {
    tailrtc_stats_t st;
    memset(&st, 0, sizeof(st));
    int sessions_count = 0;
    if (app->rtc) {
        tailrtc_get_stats(app->rtc, &st);
        sessions_count = app->have_offer ? 1 : 0;
    }
    uint64_t up = (now_ms() - app->start_ms) / 1000;
    uint64_t fin = __atomic_load_n(&app->frames_in, __ATOMIC_RELAXED);
    /* collect ips for info */
    const char *ips[16]; char ipbuf[16][64];
    size_t nip = collect_host_ips(ips, ipbuf, 16);
    char ipjson[512]; size_t off = 0;
    ipjson[0] = '\0';
    for (size_t i = 0; i < nip && off + 80 < sizeof(ipjson); i++) {
        off += snprintf(ipjson + off, sizeof(ipjson) - off, "%s\"%s\"", (i?",":""), ips[i]);
    }
    char esc_err[300]; json_escape(app->last_error, esc_err, sizeof(esc_err));
    tr_audio_stats ast; memset(&ast, 0, sizeof(ast));
    if (app->audio) tr_audio_get_stats(app->audio, &ast);
    char esc_aerr[300]; json_escape(app->audio_error, esc_aerr, sizeof(esc_aerr));

    int sw = 1920, sh = 1080, dpi = 96;
    if (app->media) tr_media_get_geometry(app->media, &sw, &sh, &dpi);
    if (sw <= 0) sw = 1920;
    if (sh <= 0) sh = 1080;

    char hostname[128];
    hostname[0] = '\0';
    if (gethostname(hostname, sizeof(hostname)-1) != 0) strncpy(hostname, "linux-host", sizeof(hostname)-1);
    hostname[sizeof(hostname)-1] = '\0';
    for (char *p = hostname; *p; p++) { if (*p == '"') *p = '_'; }
    char esc_host[160]; json_escape(hostname, esc_host, sizeof(esc_host));

    /* session info */
    const char *conn_state = st.connected ? "connected" : (app->have_offer ? "connecting" : "disconnected");
    const char *ice_state = st.ice_connected ? "connected" : (app->have_offer ? "checking" : "new");
    /* T5: report the real rtc frames_sent (no fallback to frames_encoded). */
    uint64_t frames_encoded = tr_media_frames_encoded(app->media);

    char sessions_json[1024];
    if (app->have_offer && app->session_id[0]) {
        snprintf(sessions_json, sizeof(sessions_json),
            "[{\"id\":\"%s\",\"direct\":true,\"connectionState\":\"%s\",\"iceState\":\"%s\","
            "\"width\":%d,\"height\":%d,\"fps\":30,\"framesEncoded\":%llu,"
            "\"encoder\":\"x264\",\"capture\":\"xshm\",\"colorConvert\":\"swscale\","
            "\"displayId\":\"DISPLAY1\",\"connected\":%s}]",
            app->session_id, conn_state, ice_state,
            sw, sh, (unsigned long long)frames_encoded,
            st.connected ? "true" : "false");
    } else {
        snprintf(sessions_json, sizeof(sessions_json), "[]");
    }

    /* direct addresses */
    char addr_json[1024]; size_t aoff = 0; addr_json[0] = '\0';
    for (size_t i = 0; i < nip && aoff + 120 < sizeof(addr_json); i++) {
        aoff += snprintf(addr_json + aoff, sizeof(addr_json) - aoff,
            "%s\"%s:%u\"", (i?",":""), ips[i], (unsigned)app->port);
    }
    char iplist_json[512]; size_t ioff = 0; iplist_json[0] = '\0';
    for (size_t i = 0; i < nip && ioff + 80 < sizeof(iplist_json); i++) {
        ioff += snprintf(iplist_json + ioff, sizeof(iplist_json) - ioff, "%s\"%s\"", (i?",":""), ips[i]);
    }

    snprintf(body_buf, body_buf_cap,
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
        "}"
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
        (unsigned long long)__atomic_load_n(&app->bytes_in, __ATOMIC_RELAXED),
        (unsigned)app->port,
        app->display_name,
        ipjson,
        esc_err,
        st.audio_enabled ? "true" : "false",
        app->audio_started ? "true" : "false",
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
        (unsigned long long)st.audio_bytes_sent
    );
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
        build_status_json(app, body_buf, body_buf_cap);
        resp->status = 200;
        resp->content_type = "application/json; charset=utf-8";
        resp->body = body_buf;
        resp->body_len = strlen(body_buf);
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
            tailrtc_stats_t st; memset(&st,0,sizeof(st)); if (app->rtc) tailrtc_get_stats(app->rtc,&st);
            snprintf(body_buf, body_buf_cap,
                "{\"ok\":true,\"id\":\"%s\",\"framesSent\":%llu,\"framesEncoded\":%llu,\"bytesSent\":%llu,\"packetsSent\":%llu,\"rttMs\":%.2f,\"connected\":%s}",
                sid,
                (unsigned long long)st.frames_sent,
                (unsigned long long)tr_media_frames_encoded(app->media),
                (unsigned long long)st.bytes_sent,
                (unsigned long long)st.packets_sent,
                st.rtt_ms,
                st.connected ? "true":"false");
            resp->status = 200; resp->content_type = "application/json; charset=utf-8"; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }

        if ((strcmp(action, "audio") == 0 || strcmp(action, "stream") == 0) && strcmp(req->method, "POST") == 0) {
            /* stream: accept no-op; audio: may carry SDP renegotiation */
            char sdp[65536]; sdp[0] = '\0';
            if (req->body_len > 0 && (strstr(req->content_type, "application/json") != NULL || req->body[0] == '{')) {
                json_get_string(req->body, "sdp", sdp, sizeof(sdp));
            }
            if (sdp[0] == '\0') {
                /* no SDP: just acknowledge (stream change / no-op) */
                snprintf(body_buf, body_buf_cap, "{\"ok\":true,\"applied\":true}");
                resp->status = 200; resp->content_type = "application/json; charset=utf-8"; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
            /* SDP renegotiation (audio add) */
            if (!app->rtc) { snprintf(body_buf, body_buf_cap, "{\"error\":\"no rtc\"}"); resp->status=500; resp->body=body_buf; resp->body_len=strlen(body_buf); return; }
            const char *ips[32]; char ipbuf2[32][64]; size_t nip2 = collect_host_ips(ips, ipbuf2, 32);
            char answer[65536]; memset(answer,0,sizeof(answer));
            pthread_mutex_lock(&app->mu);
            int rc = tailrtc_renegotiate_offer(app->rtc, sdp, ips, nip2, answer, sizeof(answer));
            pthread_mutex_unlock(&app->mu);
            if (rc != 0) {
                snprintf(app->last_error, sizeof(app->last_error), "renegotiate rc=%d", rc);
                snprintf(body_buf, body_buf_cap, "{\"error\":\"renegotiate failed\",\"rc\":%d}", rc);
                resp->status=500; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
            }
            maybe_start_audio(app);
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
            /* stop session - best effort: just acknowledge */
            snprintf(body_buf, body_buf_cap, "{\"ok\":true}");
            resp->status=200; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
        }

        snprintf(body_buf, body_buf_cap, "{\"error\":\"not found\",\"code\":\"not_found\"}");
        resp->status=404; resp->content_type="application/json; charset=utf-8"; resp->body=body_buf; resp->body_len=strlen(body_buf); return;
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
            char cb_text[65536];
            char cb_html[8];
            int has_text = (tr_clipboard_json_get_string(req->body, "text", cb_text, sizeof(cb_text)) == 0);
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
        if (!app->rtc) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"no rtc\"}");
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }
        /* extract SDP */
        char sdp[65536];
        sdp[0] = '\0';
        if (req->body_len > 0 && (strstr(req->content_type, "application/json") != NULL || req->body[0] == '{')) {
            /* JSON: {"sdp":"...","type":"offer"} */
            /* Need to unescape JSON string - our json_get_string handles basic escapes */
            if (json_get_string(req->body, "sdp", sdp, sizeof(sdp)) != 0) {
                /* maybe the body is {"type":"offer","sdp":"..."} - same */
                snprintf(body_buf, body_buf_cap, "{\"error\":\"missing sdp\"}");
                resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
            }
        } else {
            /* raw SDP */
            size_t n = req->body_len < sizeof(sdp)-1 ? req->body_len : sizeof(sdp)-1;
            memcpy(sdp, req->body, n); sdp[n] = '\0';
        }
        if (sdp[0] == '\0') {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"empty sdp\"}");
            resp->status = 400; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }

        const char *ips[32]; char ipbuf3[32][64];
        size_t nip = collect_host_ips(ips, ipbuf3, 32);
        char answer[65536];
        memset(answer, 0, sizeof(answer));

        pthread_mutex_lock(&app->mu);
        int rc = -1;
        if (app->have_offer) {
            /* New browser tab / mobile reconnect: tear down previous session cleanly */
            app_log("new /api/offer from %s: resetting previous session %s",
                    req->remote_ip[0] ? req->remote_ip : "unknown", app->session_id);
            /* T4: release any held modifiers before the old session is discarded. */
            if (app->x11) x11_text_release_all_modifiers(app->x11);
            stop_audio(app);
            pthread_mutex_lock(&app->rtc_mu);
            if (app->rtc) {
                tailrtc_destroy(app->rtc);
                app->rtc = NULL;
            }
            app->rtc = create_rtc_instance(app);
            pthread_mutex_unlock(&app->rtc_mu);
            app->have_offer = 0;
            /* Nothing is cleared here on purpose.  clip_last_seen_ver (text the
             * viewer itself posted, or a cleared clipboard) and
             * clip_last_pushed_ver (already delivered to a viewer) both survive
             * a session replacement: the new viewer is not sent content an
             * earlier viewer already received, and never gets the viewer's own
             * text pushed back.  A change missed while no viewer was connected
             * still reaches the next one, because an unsuccessful send never
             * advances the pushed version. */
        }
        if (app->rtc) {
            rc = tailrtc_handle_offer(app->rtc, sdp, ips, nip, answer, sizeof(answer));
            if (rc == 0) {
                app->have_offer = 1;
                app->session_seq++;
                snprintf(app->session_id, sizeof(app->session_id), "sess-%u-%u-%u",
                         (unsigned)getpid(), (unsigned)app->port, (unsigned)app->session_seq);
                if (app->media) tr_media_request_keyframe(app->media);
            }
        }
        pthread_mutex_unlock(&app->mu);

        if (rc != 0) {
            snprintf(app->last_error, sizeof(app->last_error), "handle_offer rc=%d", rc);
            snprintf(body_buf, body_buf_cap, "{\"error\":\"offer failed\",\"rc\":%d}", rc);
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }
        app->last_error[0] = '\0';
        /* Start audio capture only when the negotiated session includes audio. */
        maybe_start_audio(app);
        /* build JSON response */
        char *escaped = (char *)malloc(strlen(answer) * 2 + 64);
        if (!escaped) {
            snprintf(body_buf, body_buf_cap, "{\"error\":\"oom\"}");
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf); return;
        }
        json_escape(answer, escaped, strlen(answer) * 2 + 64);
        /* Use malloc'd body via static trick: copy into body_buf if fits, else truncate */
        size_t need = strlen(escaped) + 64;
        if (need < body_buf_cap) {
            snprintf(body_buf, body_buf_cap, "{\"type\":\"answer\",\"sdp\":\"%s\",\"sessionID\":\"%s\"}", escaped, app->session_id);
            free(escaped);
            resp->status = 200;
            resp->content_type = "application/json; charset=utf-8";
            resp->body = body_buf;
            resp->body_len = strlen(body_buf);
        } else {
            /* too big for stack buf - should not happen, but handle */
            free(escaped);
            snprintf(body_buf, body_buf_cap, "{\"error\":\"answer too large\"}");
            resp->status = 500; resp->body = body_buf; resp->body_len = strlen(body_buf);
        }
        return;
    }

    /* Unknown /api path: return JSON 404 (not static 404) */
    if (strncmp(path, "/api/", 5) == 0) {
        snprintf(body_buf, body_buf_cap, "{\"error\":\"not found\",\"code\":\"not_found\",\"path\":\"%s\"}", path);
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
        "  trlinux start [--json] [--port N] [--bind ADDR] [--allow-cidr CIDRS] [--no-token] [--display :N] [--web-root PATH] [--token TOK] [--state PATH] [--foreground]\n"
        "  trlinux status [--json] [--state PATH]\n"
        "  trlinux stop [--json] [--state PATH]\n");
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
    char http_body[4096]; http_body[0] = '\0';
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
                char buf[4096]; ssize_t n = recv(fd, buf, sizeof(buf)-1, 0);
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
            /* print the status body but augment */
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
    /* also cleanup any Xvfb on the display from state? only if we own it - unknown; best effort */
    /* try to reap */
    waitpid(pid, NULL, WNOHANG);
    remove_state_file(state_path);
    if (json_out) printf("{\"ok\":true,\"stopped\":true,\"pid\":%d,\"was_alive\":%s}\n", (int)pid, was_alive?"true":"false");
    else printf("stopped pid=%d was_alive=%d\n", (int)pid, was_alive);
    return 0;
}


static void clipboard_push_tick(app_t *app) {
    if (!app || !app->have_offer) return;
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
            if (app->rtc) sr = tailrtc_send_datachannel(app->rtc, msg, strlen(msg));
            pthread_mutex_unlock(&app->rtc_mu);
        } else {
            free(msg);
            free(text);
            return;
        }
        if (sr == 0) {
            __atomic_store_n(&app->clip_last_pushed_ver, v, __ATOMIC_RELEASE);
        }
        /* sr -1/-2 (not connected): not marked pushed, retry next tick */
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
}

static int settings_save(int w, int h) {
    char tmp[620];
    snprintf(tmp, sizeof(tmp), "%s.tmp", display_settings_path());
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "{\"width\":%d,\"height\":%d}\n", w, h);
    fclose(f);
    return rename(tmp, display_settings_path());
}

/* The mode reply must reach the viewer before the host stops, so the stop is
 * requested from a detached thread one second later. */
static void *restart_soon(void *arg) {
    (void)arg;
    sleep(1);
    g_app.running = 0;
    return NULL;
}

static int run_server(app_t *app, int foreground, int json_out) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    /* Start Xvfb */
    settings_load();
    app_log("display size %dx%d (settings %s)", g_width, g_height, display_settings_path());
    app->xvfb_pid = xvfb_start(app->display_name, g_width, g_height, &app->xvfb_started_by_us);
    /* The viewer draws its own cursor; hide the X pointer so the captured
     * desktop does not show a second one. Only on a display we own. */
    if (app->xvfb_started_by_us) x11_hide_pointer(app->display_name);
    /* even if not ready, try to continue - tr_media may retry? tr_media_create will try to open */

    /* Create tailrtc */
    app->rtc = create_rtc_instance(app);
    if (!app->rtc) {
        fprintf(stderr, "tailrtc_create failed\n");
        xvfb_stop(app->xvfb_pid, app->xvfb_started_by_us);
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

    /* Create media */
    tr_media_config mcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.display_name = app->display_name;
    mcfg.width = 0; mcfg.height = 0; /* use screen */
    mcfg.fps = 30;
    mcfg.bitrate_kbps = 2000;
    mcfg.keyint_sec = 2;
    mcfg.on_frame = on_media_frame;
    mcfg.on_log = on_media_log;
    mcfg.user = app;
    app->media = tr_media_create(&mcfg);
    if (!app->media) {
        fprintf(stderr, "tr_media_create failed\n");
        tailrtc_destroy(app->rtc); app->rtc = NULL;
        if (app->input) { tr_input_close(app->input); app->input = NULL; }
        if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
        tr_clipboard_stop();
        session_stop(app->session_pid); app->session_pid = 0;
        xvfb_stop(app->xvfb_pid, app->xvfb_started_by_us);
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
    /* Invariant: all HTTP handling runs serially on the single accept thread;
     * httpd.c must not become per-connection threaded without adding locks. */
    hcfg.handler = handle_http;
    hcfg.user = app;
    app->httpd = tr_httpd_create(&hcfg);
    if (!app->httpd || tr_httpd_start(app->httpd) != 0) {
        fprintf(stderr, "httpd start failed on %s:%u\n", app->bind_addr, (unsigned)app->port);
        if (app->httpd) { tr_httpd_destroy(app->httpd); app->httpd = NULL; }
        tr_media_destroy(app->media); app->media = NULL;
        tailrtc_destroy(app->rtc); app->rtc = NULL;
        if (app->input) { tr_input_close(app->input); app->input = NULL; }
        if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
        tr_clipboard_stop();
        session_stop(app->session_pid); app->session_pid = 0;
        xvfb_stop(app->xvfb_pid, app->xvfb_started_by_us);
        return 4;
    }
    app->port = tr_httpd_port(app->httpd);

    /* Start media capture+encode */
    if (tr_media_start(app->media) != 0) {
        fprintf(stderr, "tr_media_start failed\n");
        tr_httpd_stop(app->httpd); tr_httpd_destroy(app->httpd); app->httpd = NULL;
        tr_media_destroy(app->media); app->media = NULL;
        tailrtc_destroy(app->rtc); app->rtc = NULL;
        if (app->input) { tr_input_close(app->input); app->input = NULL; }
        if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
        tr_clipboard_stop();
        session_stop(app->session_pid); app->session_pid = 0;
        xvfb_stop(app->xvfb_pid, app->xvfb_started_by_us);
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

    while (app->running) {
        usleep(200000);
        clipboard_push_tick(app);
    }

    app_log("stopping...");
    /* cleanup */
    tr_media_stop(app->media);
    stop_audio(app);
    tr_httpd_stop(app->httpd);
    tr_httpd_destroy(app->httpd); app->httpd = NULL;
    tr_media_destroy(app->media); app->media = NULL;
    pthread_mutex_lock(&app->rtc_mu);
    if (app->rtc) { tailrtc_destroy(app->rtc); app->rtc = NULL; }
    pthread_mutex_unlock(&app->rtc_mu);
    if (app->x11) { x11_text_close(app->x11); app->x11 = NULL; }
    if (app->input) { tr_input_close(app->input); app->input = NULL; }
    tr_clipboard_stop();
    session_stop(app->session_pid); app->session_pid = 0;
    xvfb_stop(app->xvfb_pid, app->xvfb_started_by_us);
    remove_state_file(app->state_path);
    app_log("stopped cleanly");
    return 0;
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
    int no_token = has_flag(argc, argv, "--no-token");

    app_t *app = &g_app;
    memset(app, 0, sizeof(*app));
    pthread_mutex_init(&app->mu, NULL);
    pthread_mutex_init(&app->rtc_mu, NULL);
    app->port = port_s ? (uint16_t)atoi(port_s) : 18989;
    strncpy(app->bind_addr, bind_s ? bind_s : "127.0.0.1", sizeof(app->bind_addr)-1);
    strncpy(app->display_name, display_s ? display_s : ":97", sizeof(app->display_name)-1);
    if (allow_cidr_s && allow_cidr_s[0]) {
        strncpy(app->allow_cidrs, allow_cidr_s, sizeof(app->allow_cidrs)-1);
    }
    app->no_token = no_token;
    if (state_s) strncpy(app->state_path, state_s, sizeof(app->state_path)-1);
    else default_state_path(app->state_path, sizeof(app->state_path));
    if (session_s && session_s[0]) strncpy(app->session_cmd, session_s, sizeof(app->session_cmd)-1);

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
        else if (access("/tmp/opencode/tailremote-linux-B/web/index.html", R_OK) == 0) strncpy(app->web_root, "/tmp/opencode/tailremote-linux-B/web", sizeof(app->web_root)-1);
        else strncpy(app->web_root, "web", sizeof(app->web_root)-1);
    }
    if (app->no_token) {
        app->token[0] = '\0';
    } else if (token_s && token_s[0]) {
        strncpy(app->token, token_s, sizeof(app->token)-1);
    } else {
        gen_token(app->token, sizeof(app->token));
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
        int lfd = open(logpath, O_CREAT|O_WRONLY|O_APPEND, 0600);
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
    if (app->no_token) snprintf(url_buf, sizeof(url_buf), "http://%s:%u/", url_host, (unsigned)rport);
    else snprintf(url_buf, sizeof(url_buf), "http://%s:%u/?token=%s", url_host, (unsigned)rport, eff_tok);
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
