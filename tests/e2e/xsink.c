/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * xsink - Xlib text sink for the IME-E2E test.
 *
 * Opens a window on the given display, takes the X input focus, and appends
 * everything typed into it to a file:
 *   - KeyPress strings come from Xutf8LookupString;
 *   - Backspace applies editor semantics (drops the last UTF-8 character
 *     from the file), so mixed text/key sequences read like a text field;
 *   - when the lookup yields nothing and the keysym is in the Unicode range
 *     (0x01000000+cp), the code point is converted to UTF-8 directly (this
 *     covers the remapped CJK keysyms regardless of locale support);
 *   - with --markers, Enter/Tab/Escape/Delete become visible ASCII markers:
 *     [NL]/[TAB]/[ESC]/[DEL].
 *
 * usage: xsink <display> <outfile> [--markers]
 * Prints FOCUS_READY once mapped and focused (the test scripts wait for it).
 */
#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    KeySym ks;
    const char *mark;
} marker_t;

static const marker_t g_markers[] = {
    {XK_Return, "[NL]"},
    {XK_Tab, "[TAB]"},
    {XK_Escape, "[ESC]"},
    {XK_Delete, "[DEL]"},
    {0, NULL},
};

/* Backspace applies real editor semantics: drop the last UTF-8 character
 * from the file (disk is the source of truth, so external truncations are
 * honored). Returns 0 when something was dropped. */
static void apply_backspace(const char *path) {
    FILE *rf = fopen(path, "rb");
    if (!rf) return;
    fseek(rf, 0, SEEK_END);
    long sz = ftell(rf);
    if (sz <= 0) { fclose(rf); return; }
    char *buf = malloc((size_t)sz);
    if (!buf) { fclose(rf); return; }
    fseek(rf, 0, SEEK_SET);
    size_t rd = fread(buf, 1, (size_t)sz, rf);
    fclose(rf);
    long cut = (long)rd - 1;
    while (cut > 0 && ((unsigned char)buf[cut] & 0xC0) == 0x80) cut--;
    if (cut < 0) cut = 0;
    FILE *wf = fopen(path, "wb");
    if (wf) {
        if (cut > 0) fwrite(buf, 1, (size_t)cut, wf);
        fclose(wf);
    }
    free(buf);
}

static void append(const char *path, FILE **f, const char *bytes, size_t n) {
    if (!*f) {
        *f = fopen(path, "a");
        if (!*f) {
            fprintf(stderr, "xsink: cannot open %s\n", path);
            exit(4);
        }
    }
    if (n) fwrite(bytes, 1, n, *f);
    fflush(*f);
}

/* Encode a Unicode code point as UTF-8 (1..4 bytes). */
static size_t utf8_put(uint32_t cp, char *out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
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

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <display> <outfile> [--markers]\n", argv[0]);
        return 2;
    }
    const char *disp = argv[1];
    const char *outpath = argv[2];
    int markers = (argc > 3 && strcmp(argv[3], "--markers") == 0);

    /* Xutf8LookupString works best with a UTF-8 locale; fall back silently. */
    setlocale(LC_CTYPE, "");
    if (!XSupportsLocale()) setlocale(LC_CTYPE, "C.UTF-8");
    XSetLocaleModifiers("");

    Display *dpy = NULL;
    for (int i = 0; i < 40 && !dpy; i++) { /* Xvfb may still be starting */
        dpy = XOpenDisplay(disp);
        if (!dpy) usleep(250000);
    }
    if (!dpy) {
        fprintf(stderr, "xsink: cannot open display %s\n", disp);
        return 3;
    }

    Window w = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 400, 200,
                                   1, BlackPixel(dpy, DefaultScreen(dpy)),
                                   WhitePixel(dpy, DefaultScreen(dpy)));
    XSelectInput(dpy, w, KeyPressMask | KeyReleaseMask | StructureNotifyMask);
    XMapWindow(dpy, w);
    XSetInputFocus(dpy, w, RevertToParent, CurrentTime);
    XFlush(dpy);
    printf("FOCUS_READY display=%s file=%s markers=%d\n", disp, outpath, markers);
    fflush(stdout);

    FILE *f = NULL;
    /* UTF-8 lookup needs an input context; without locale/IM support the
     * Latin-1 XLookupString plus the keysym fallback path still runs. */
    XIM im = XOpenIM(dpy, NULL, NULL, NULL);
    XIC ic = NULL;
    if (im) {
        ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, w, XNFocusWindow, w, NULL);
    }
    printf("FOCUS_READY display=%s file=%s markers=%d im=%d\n", disp, outpath,
           markers, ic ? 1 : 0);
    fflush(stdout);

    int running = 1;
    while (running) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        switch (ev.type) {
        case MappingNotify:
            XRefreshKeyboardMapping(&ev.xmapping);
            XSetInputFocus(dpy, w, RevertToParent, CurrentTime);
            XFlush(dpy);
            break;
        case KeyPress: {
            KeySym ks = NoSymbol;
            char buf[64];
            int n = 0;
            if (ic) {
                Status st = 0;
                n = Xutf8LookupString(ic, &ev.xkey, buf, (int)sizeof(buf) - 1,
                                      &ks, &st);
            } else {
                n = XLookupString(&ev.xkey, buf, (int)sizeof(buf) - 1, &ks, NULL);
            }
            if (ks == XK_BackSpace) {
                apply_backspace(outpath);
                break;
            }
            /* with --markers, Enter/Tab/Escape/Delete become visible ASCII
             * markers instead of raw control characters */
            if (markers) {
                int marked = 0;
                for (const marker_t *m = g_markers; m->mark; m++) {
                    if (ks == m->ks) {
                        append(outpath, &f, m->mark, strlen(m->mark));
                        marked = 1;
                        break;
                    }
                }
                if (marked) break;
                if (n > 0 && (unsigned char)buf[0] < 0x20) break; /* control char: skip */
            }
            if (n > 0) {
                append(outpath, &f, buf, (size_t)n);
                break;
            }
            if (ks >= 0x01000000u && ks <= 0x0110FFFFu) {
                char u[4];
                size_t un = utf8_put(ks - 0x01000000u, u);
                append(outpath, &f, u, un);
            } else if (ks >= 0xA0 && ks <= 0xFF) {
                char u[2];
                size_t un = utf8_put((uint32_t)ks, u);
                append(outpath, &f, u, un);
            }
            break;
        }
        case DestroyNotify:
            running = 0;
            break;
        default:
            break;
        }
    }
    if (f) fclose(f);
    if (ic) XDestroyIC(ic);
    if (im) XCloseIM(im);
    XCloseDisplay(dpy);
    return 0;
}
