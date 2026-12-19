/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "clipboard.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define POLL_TICK_MS 100
#define READ_TIMEOUT_MS 800
#define SET_ACK_TIMEOUT_MS 2000

/* protocol note (web/transfer.js): the viewer pulls GET /api/clipboard and
 * pushes POST /api/clipboard {text|html|files}; this module backs both with
 * the X11 CLIPBOARD selection. File payloads are rejected by the caller. */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;

    /* cache guarded by mu */
    char *text; /* UTF-8 clipboard text, malloc'd, NUL-terminated */
    size_t text_len;
    uint64_t version;
    int content_kind; /* 0=none, 1=text, 2=non_text (no readable text target) */
    int supported; /* set once the worker opened the Display (or failed) */

    /* set-text command handshake */
    int cmd_pending; /* 1 while the worker has not acked */
    int cmd_result;
    char *cmd_text; /* owned by mu while cmd_pending */
    size_t cmd_len;
    int ack_pipe[2]; /* worker wakes the HTTP thread with one byte */

    volatile int running;
    pthread_t thread;
    int thread_started;
    char display[128];
} tr_clip;

static tr_clip g_clip = {
    PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER,
    NULL, 0, 0, 0, 0, /* text, text_len, version, content_kind, supported */
    0, 0, NULL, 0,    /* cmd_pending, cmd_result, cmd_text, cmd_len */
    {-1, -1},         /* ack_pipe */
    0,                /* running */
    0,                /* thread (pthread_t is a scalar on this platform) */
    0,                /* thread_started */
    {0}               /* display */
};

static uint64_t now_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void cache_replace_locked(const char *utf8, size_t len) {
    char *copy = (char *)malloc(len + 1);
    if (!copy) return;
    memcpy(copy, utf8, len);
    copy[len] = '\0';
    free(g_clip.text);
    g_clip.text = copy;
    g_clip.text_len = len;
    g_clip.version++;
}

/* ---------- small conversions ---------- */

/* decode a latin-1 (XA_STRING) byte string into UTF-8. Returns malloc'd or NULL. */
static char *latin1_to_utf8(const unsigned char *in, size_t len) {
    size_t cap = len * 2 + 1;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned int c = in[i];
        if (c < 0x80) {
            out[o++] = (char)c;
        } else {
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = '\0';
    return out;
}

/* encode UTF-8 text into latin-1 (XA_STRING); code points above 0xFF become '?'.
 * Returns malloc'd byte string (NUL-terminated, but callers use the length). */
static unsigned char *utf8_to_latin1(const char *in, size_t len, size_t *out_len) {
    unsigned char *out = (unsigned char *)malloc(len + 1);
    if (!out) return NULL;
    size_t o = 0;
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)in[i];
        unsigned int cp = c;
        size_t adv = 1;
        if (c >= 0xC2 && c <= 0xDF && i + 1 < len &&
            ((unsigned char)in[i + 1] & 0xC0) == 0x80) {
            cp = ((unsigned int)(c & 0x1F) << 6) | (unsigned int)(in[i + 1] & 0x3F);
            adv = 2;
        } else if (c >= 0xE0 && c <= 0xEF && i + 2 < len &&
                   ((unsigned char)in[i + 1] & 0xC0) == 0x80 &&
                   ((unsigned char)in[i + 2] & 0xC0) == 0x80) {
            cp = ((unsigned int)(c & 0x0F) << 12) |
                 ((unsigned int)(in[i + 1] & 0x3F) << 6) |
                 (unsigned int)(in[i + 2] & 0x3F);
            adv = 3;
        } else if (c >= 0xF0) {
            cp = 0x10000; /* beyond latin-1 */
            adv = 1;
            /* skip continuation bytes so they do not become garbage */
            while (i + adv < len && ((unsigned char)in[i + adv] & 0xC0) == 0x80) adv++;
        }
        out[o++] = (cp <= 0xFF) ? (unsigned char)cp : (unsigned char)'?';
        i += adv;
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}

/* ---------- JSON helper (escape decoding incl. \uXXXX) ---------- */

static int hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = (v << 4) | d;
    }
    return v;
}

static size_t utf8_encode(unsigned int cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

int tr_clipboard_json_get_string(const char *json, const char *key,
                                 char *out, size_t cap) {
    if (!json || !key || !out || cap == 0) return -1;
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
    while (*p && *p != '"') {
        if (o + 4 >= cap) break; /* keep room for the longest unit + NUL */
        if (*p == '\\' && p[1]) {
            char esc = p[1];
            p += 2;
            switch (esc) {
            case 'n': out[o++] = '\n'; break;
            case 'r': out[o++] = '\r'; break;
            case 't': out[o++] = '\t'; break;
            case 'b': out[o++] = '\b'; break;
            case 'f': out[o++] = '\f'; break;
            case '"': out[o++] = '"'; break;
            case '\\': out[o++] = '\\'; break;
            case '/': out[o++] = '/'; break;
            case 'u': {
                int cp = hex4(p);
                if (cp < 0) { out[o++] = 'u'; break; }
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                    int lo = hex4(p + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                o += utf8_encode((unsigned int)cp, out + o);
                break;
            }
            default: out[o++] = esc; break;
            }
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return 0;
}

/* ---------- worker ---------- */

/* Xlib's default error handler exits the process; a clipboard owner must
 * survive normal X races (a requestor window can die before our reply,
 * which is just a BadWindow). Log once per error and keep going. */
static int clip_xerror(Display *dpy, XErrorEvent *ev) {
    char buf[128];
    XGetErrorText(dpy, ev->error_code, buf, sizeof(buf));
    fprintf(stderr, "[clip] X error (ignored): code=%d major=%d %s\n",
            ev->error_code, (int)ev->request_code, buf);
    return 0;
}

typedef struct {
    Display *dpy;
    Window win;
    Atom clipboard;
    Atom utf8;
    Atom string;
    Atom targets;
    Atom plain_utf8;
    Atom prop;
    Window last_owner;
    /* in-flight external read */
    int reading;         /* 0 idle, 1 waiting SelectionNotify */
    int fallback_stage;  /* 0 = UTF8_STRING attempt, 1 = STRING attempt */
    uint64_t read_deadline;
    char *pending_set;   /* text of an in-progress set command */
    size_t pending_set_len;
} clip_x;

/* store the freshly read external content; version already bumped */
static void store_read(clip_x *x, Atom type, const unsigned char *data, size_t len, int kind) {
    (void)x;
    char *utf8 = NULL;
    if (type == x->string) {
        utf8 = latin1_to_utf8(data, len);
        if (utf8) len = strlen(utf8);
    } else {
        utf8 = (char *)malloc(len + 1);
        if (utf8) {
            memcpy(utf8, data, len);
            utf8[len] = '\0';
        }
    }
    pthread_mutex_lock(&g_clip.mu);
    if (utf8) {
        cache_replace_locked(utf8, len);
        g_clip.content_kind = kind;
    } else {
        cache_replace_locked("", 0);
        g_clip.content_kind = 0;
    }
    pthread_mutex_unlock(&g_clip.mu);
    free(utf8);
}

static void start_read(clip_x *x, Atom target, int fallback_stage) {
    x->reading = 1;
    x->fallback_stage = fallback_stage;
    x->read_deadline = now_mono_ms() + READ_TIMEOUT_MS;
    XConvertSelection(x->dpy, x->clipboard, target, x->prop, x->win, CurrentTime);
    XFlush(x->dpy);
}

/* someone else took (or cleared) the CLIPBOARD: read their content;
 * the version bumps once the read lands (store_read) */
static void on_external_owner(clip_x *x) {
    start_read(x, x->utf8, 0);
}

static void finish_read_ok(clip_x *x, Atom type, const unsigned char *data, size_t len) {
    x->reading = 0;
    store_read(x, type, data, len, 1);
}

static void finish_read_fail(clip_x *x) {
    x->reading = 0;
    if (x->fallback_stage == 0) {
        /* retry once with XA_STRING (many X clients only offer latin-1) */
        start_read(x, x->string, 1);
        return;
    }
    /* owner present but no readable text target -> non-text */
    pthread_mutex_lock(&g_clip.mu);
    cache_replace_locked("", 0);
    g_clip.content_kind = 2;
    pthread_mutex_unlock(&g_clip.mu);
}

static void handle_selection_request(clip_x *x, XSelectionRequestEvent *req) {
    XSelectionEvent reply;
    memset(&reply, 0, sizeof(reply));
    reply.type = SelectionNotify;
    reply.display = req->display;
    reply.requestor = req->requestor;
    reply.selection = req->selection;
    reply.target = req->target;
    reply.time = req->time;
    reply.property = (req->property == None) ? req->target : req->property;

    pthread_mutex_lock(&g_clip.mu);
    const char *text = g_clip.text ? g_clip.text : "";
    size_t text_len = g_clip.text_len;
    if (req->target == x->targets) {
        Atom list[4];
        list[0] = x->utf8;
        list[1] = x->plain_utf8;
        list[2] = x->string;
        list[3] = x->targets;
        XChangeProperty(x->dpy, req->requestor, reply.property, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)list, 4);
    } else if (req->target == x->utf8 || req->target == x->plain_utf8) {
        XChangeProperty(x->dpy, req->requestor, reply.property, req->target, 8,
                        PropModeReplace, (const unsigned char *)text,
                        (int)text_len);
    } else if (req->target == x->string) {
        size_t l1len = 0;
        unsigned char *l1 = utf8_to_latin1(text, text_len, &l1len);
        if (l1) {
            XChangeProperty(x->dpy, req->requestor, reply.property, x->string, 8,
                            PropModeReplace, l1, (int)l1len);
            free(l1);
        } else {
            reply.property = None; /* refuse on OOM */
        }
    } else {
        reply.property = None; /* unsupported target: refuse */
    }
    pthread_mutex_unlock(&g_clip.mu);

    XSendEvent(x->dpy, req->requestor, False, NoEventMask, (XEvent *)&reply);
}

static void do_set_command(clip_x *x) {
    (void)x;
    /* take ownership on behalf of the caller */
    pthread_mutex_lock(&g_clip.mu);
    char *text = g_clip.cmd_text;
    size_t len = g_clip.cmd_len;
    g_clip.cmd_text = NULL;
    g_clip.cmd_len = 0;
    pthread_mutex_unlock(&g_clip.mu);

    int ok = 0;
    if (text) {
        XSetSelectionOwner(x->dpy, x->clipboard, x->win, CurrentTime);
        XFlush(x->dpy);
        Window chk = XGetSelectionOwner(x->dpy, x->clipboard);
        if (chk == x->win) {
            ok = 1;
            x->last_owner = x->win;
            pthread_mutex_lock(&g_clip.mu);
            cache_replace_locked(text, len);
            g_clip.content_kind = 1;
            pthread_mutex_unlock(&g_clip.mu);
        }
    }
    free(text);

    pthread_mutex_lock(&g_clip.mu);
    g_clip.cmd_result = ok ? 0 : -1;
    g_clip.cmd_pending = 0;
    pthread_cond_broadcast(&g_clip.cv);
    pthread_mutex_unlock(&g_clip.mu);
}

static void *worker_main(void *arg) {
    (void)arg;
    clip_x x;
    memset(&x, 0, sizeof(x));

    Display *dpy = XOpenDisplay(g_clip.display[0] ? g_clip.display : NULL);
    pthread_mutex_lock(&g_clip.mu);
    g_clip.supported = dpy ? 1 : 0;
    pthread_mutex_unlock(&g_clip.mu);
    if (!dpy) return NULL;
    XSetErrorHandler(clip_xerror);

    x.dpy = dpy;
    x.win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), -10, -10, 1, 1, 0, 0, 0);
    x.clipboard = XInternAtom(dpy, "CLIPBOARD", False);
    x.utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    x.string = XA_STRING;
    x.targets = XInternAtom(dpy, "TARGETS", False);
    x.plain_utf8 = XInternAtom(dpy, "text/plain;charset=UTF-8", False);
    x.prop = XInternAtom(dpy, "TR_CLIPBOARD_DATA", False);
    x.last_owner = XGetSelectionOwner(dpy, x.clipboard);

    int xfd = ConnectionNumber(dpy);
    while (g_clip.running) {
        struct pollfd pfd[2];
        pfd[0].fd = xfd;
        pfd[0].events = POLLIN;
        pfd[1].fd = g_clip.ack_pipe[0];
        pfd[1].events = POLLIN;
        int r = poll(pfd, 2, POLL_TICK_MS);
        (void)r;

        /* 1) commands (set text): one byte per loop iteration; the pipe is
         * only ever written with single bytes, and poll() above guarantees
         * at least one is ready, so this read never blocks */
        char c;
        if (read(g_clip.ack_pipe[0], &c, 1) == 1 && c == 'S') {
            do_set_command(&x);
        }

        /* 2) X events */
        while (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (ev.type == SelectionRequest && ev.xselectionrequest.selection == x.clipboard) {
                handle_selection_request(&x, &ev.xselectionrequest);
            } else if (ev.type == SelectionClear && ev.xselectionclear.selection == x.clipboard) {
                /* lost ownership to another client; version bump comes with
                 * the owner-change poll below */
                if (x.last_owner == x.win) x.last_owner = None;
            } else if (ev.type == SelectionNotify && ev.xselection.selection == x.clipboard &&
                       x.reading) {
                Atom type = None;
                int fmt = 0;
                unsigned long nitems = 0, rest = 0;
                unsigned char *data = NULL;
                if (ev.xselection.property != None) {
                    XGetWindowProperty(dpy, x.win, x.prop, 0, 1 << 20, True,
                                       AnyPropertyType, &type, &fmt, &nitems, &rest, &data);
                }
                if (type != None && nitems > 0 && data) {
                    finish_read_ok(&x, type, data, (size_t)nitems);
                } else {
                    finish_read_fail(&x);
                }
                if (data) XFree(data);
            }
        }
        XFlush(dpy);

        /* 3) in-flight read timeout */
        if (x.reading && now_mono_ms() > x.read_deadline) {
            finish_read_fail(&x);
        }

        /* 4) poll the CLIPBOARD owner for external changes */
        if (!x.reading) {
            Window owner = XGetSelectionOwner(dpy, x.clipboard);
            if (owner != x.last_owner) {
                x.last_owner = owner;
                if (owner == x.win) {
                    /* our own ownership */
                } else if (owner == None) {
                    /* cleared: bump version, mark none (no push per P5) */
                    pthread_mutex_lock(&g_clip.mu);
                    cache_replace_locked("", 0);
                    g_clip.content_kind = 0;
                    pthread_mutex_unlock(&g_clip.mu);
                } else {
                    on_external_owner(&x);
                }
            }
        }
    }

    /* release ownership so paste sources do not linger on a dead window */
    if (XGetSelectionOwner(dpy, x.clipboard) == x.win)
        XSetSelectionOwner(dpy, x.clipboard, None, CurrentTime);
    XDestroyWindow(dpy, x.win);
    XCloseDisplay(dpy);
    return NULL;
}

/* ---------- public API ---------- */

int tr_clipboard_start(const char *display_name) {
    pthread_mutex_lock(&g_clip.mu);
    if (g_clip.thread_started) {
        pthread_mutex_unlock(&g_clip.mu);
        return 0;
    }
    if (g_clip.ack_pipe[0] < 0) {
        if (pipe(g_clip.ack_pipe) != 0) {
            pthread_mutex_unlock(&g_clip.mu);
            return -1;
        }
        /* the worker polls this pipe; a read must never block on it */
        int fl = fcntl(g_clip.ack_pipe[0], F_GETFL, 0);
        if (fl >= 0) fcntl(g_clip.ack_pipe[0], F_SETFL, fl | O_NONBLOCK);
    }
    snprintf(g_clip.display, sizeof(g_clip.display), "%s",
             display_name ? display_name : "");
    g_clip.running = 1;
    int rc = pthread_create(&g_clip.thread, NULL, worker_main, NULL);
    if (rc != 0) {
        g_clip.running = 0;
        pthread_mutex_unlock(&g_clip.mu);
        return -1;
    }
    g_clip.thread_started = 1;
    pthread_mutex_unlock(&g_clip.mu);
    return 0;
}

void tr_clipboard_stop(void) {
    pthread_mutex_lock(&g_clip.mu);
    if (!g_clip.thread_started) {
        pthread_mutex_unlock(&g_clip.mu);
        return;
    }
    g_clip.running = 0;
    pthread_mutex_unlock(&g_clip.mu);

    /* wake the poll loop via the pipe */
    char c = 'Q';
    ssize_t wr = write(g_clip.ack_pipe[1], &c, 1);
    (void)wr;
    pthread_join(g_clip.thread, NULL);
    pthread_mutex_lock(&g_clip.mu);
    g_clip.thread_started = 0;
    free(g_clip.text);
    g_clip.text = NULL;
    g_clip.text_len = 0;
    free(g_clip.cmd_text);
    g_clip.cmd_text = NULL;
    g_clip.cmd_len = 0;
    g_clip.cmd_pending = 0;
    g_clip.supported = 0;
    pthread_mutex_unlock(&g_clip.mu);
}

int tr_clipboard_supported(void) {
    pthread_mutex_lock(&g_clip.mu);
    int s = g_clip.supported;
    pthread_mutex_unlock(&g_clip.mu);
    return s;
}

int tr_clipboard_get(char *out, size_t cap, uint64_t *version) {
    if (!out || cap == 0) return -1;
    pthread_mutex_lock(&g_clip.mu);
    int s = g_clip.supported;
    if (s) {
        size_t n = g_clip.text_len;
        if (n >= cap) n = cap - 1;
        memcpy(out, g_clip.text, n);
        out[n] = '\0';
        if (version) *version = g_clip.version;
    }
    pthread_mutex_unlock(&g_clip.mu);
    return s ? 0 : -1;
}

int tr_clipboard_snapshot(char **out_text, size_t *out_len, uint64_t *version, int *content_kind) {
    if (out_text) *out_text = NULL;
    if (out_len) *out_len = 0;
    pthread_mutex_lock(&g_clip.mu);
    int s = g_clip.supported;
    if (s) {
        uint64_t v = g_clip.version;
        int kind = g_clip.content_kind;
        size_t tlen = g_clip.text_len;
        char *copy = NULL;
        if (out_text) {
            copy = (char *)malloc(tlen + 1);
            if (!copy) {
                pthread_mutex_unlock(&g_clip.mu);
                return -1;
            }
            if (g_clip.text && tlen > 0) memcpy(copy, g_clip.text, tlen);
            copy[tlen] = '\0';
        }
        if (version) *version = v;
        if (content_kind) *content_kind = kind;
        if (out_len) *out_len = tlen;
        if (out_text) *out_text = copy;
    }
    pthread_mutex_unlock(&g_clip.mu);
    return s ? 0 : -1;
}

int tr_clipboard_set_text(const char *utf8, size_t len) {
    pthread_mutex_lock(&g_clip.mu);
    if (!g_clip.thread_started || !g_clip.running) {
        pthread_mutex_unlock(&g_clip.mu);
        return -1;
    }
    if (g_clip.cmd_pending) { /* a previous set is still in flight */
        pthread_mutex_unlock(&g_clip.mu);
        return -1;
    }
    char *copy = (char *)malloc(len + 1);
    if (!copy) {
        pthread_mutex_unlock(&g_clip.mu);
        return -1;
    }
    memcpy(copy, utf8 ? utf8 : "", len);
    copy[len] = '\0';
    g_clip.cmd_text = copy;
    g_clip.cmd_len = len;
    g_clip.cmd_pending = 1;
    g_clip.cmd_result = -1;
    uint64_t deadline = now_mono_ms() + SET_ACK_TIMEOUT_MS;
    pthread_mutex_unlock(&g_clip.mu);

    char c = 'S';
    ssize_t wr = write(g_clip.ack_pipe[1], &c, 1);
    (void)wr;

    int result = -1;
    for (;;) {
        pthread_mutex_lock(&g_clip.mu);
        if (!g_clip.cmd_pending) {
            result = g_clip.cmd_result;
            pthread_mutex_unlock(&g_clip.mu);
            break;
        }
        if (now_mono_ms() > deadline) {
            /* worker stuck: fail the request but leave cmd_pending for the
             * worker to clear later (its ack simply lands nowhere) */
            pthread_mutex_unlock(&g_clip.mu);
            return -1;
        }
        struct timespec ts;
        ts.tv_sec = (time_t)((deadline - now_mono_ms()) / 1000 + 1);
        ts.tv_nsec = 0;
        pthread_cond_timedwait(&g_clip.cv, &g_clip.mu, &ts);
        pthread_mutex_unlock(&g_clip.mu);
    }
    return result;
}
