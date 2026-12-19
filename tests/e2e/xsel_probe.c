/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/* xsel_probe - X11 CLIPBOARD test helper for the clipboard e2e.
 *
 * Usage:
 *   xsel_probe read                  print CLIPBOARD text (UTF8_STRING,
 *                                    fallback STRING) from $DISPLAY to stdout
 *   xsel_probe own <text> <seconds>  hold the CLIPBOARD selection with <text>
 *                                    (UTF8_STRING + STRING) for <seconds>
 *
 * Exit codes: 0 ok, 2 no content / refusal, 1 usage or X error.
 */
#define _GNU_SOURCE
#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

static Atom a_clip, a_utf8, a_string, a_targets, a_prop;
static const char *g_own_text = NULL;
static size_t g_own_len = 0;

static void read_mode(Display *dpy, Window win) {
    Atom best = a_utf8;
    XConvertSelection(dpy, a_clip, best, a_prop, win, CurrentTime);
    XFlush(dpy);
    int have = 0;
    Atom got_type = None;
    unsigned char *data = NULL;
    unsigned long nitems = 0;
    for (int i = 0; i < 300 && !have; i++) { /* up to ~3 s */
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ConnectionNumber(dpy), &rf);
        struct timeval tv = {0, 10 * 1000}; /* 10 ms */
        if (select(ConnectionNumber(dpy) + 1, &rf, NULL, NULL, &tv) > 0) {
            while (XPending(dpy) > 0 && !have) {
                XEvent ev;
                XNextEvent(dpy, &ev);
                if (ev.type == SelectionNotify && ev.xselection.selection == a_clip) {
                    Atom type = None;
                    int fmt = 0;
                    unsigned long rest = 0;
                    if (ev.xselection.property != None) {
                        XGetWindowProperty(dpy, win, a_prop, 0, 1 << 20, True,
                                           AnyPropertyType, &type, &fmt, &nitems,
                                           &rest, &data);
                    }
                    if (type != None && nitems > 0 && data) {
                        have = 1;
                        got_type = type;
                    } else if (best == a_utf8) {
                        /* retry with latin-1 */
                        best = a_string;
                        XConvertSelection(dpy, a_clip, best, a_prop, win, CurrentTime);
                        XFlush(dpy);
                    } else {
                        have = 0;
                        break;
                    }
                }
            }
        }
    }
    if (!have) {
        fprintf(stderr, "no clipboard content\n");
        if (data) XFree(data);
        exit(2);
    }
    if (got_type == a_string) {
        /* latin-1 -> UTF-8 so stdout is always UTF-8 */
        for (unsigned long i = 0; i < nitems; i++) {
            unsigned int c = data[i];
            if (c < 0x80) putchar((int)c);
            else {
                putchar((int)(0xC0 | (c >> 6)));
                putchar((int)(0x80 | (c & 0x3F)));
            }
        }
    } else {
        fwrite(data, 1, nitems, stdout);
    }
    fflush(stdout);
    if (data) XFree(data);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    exit(0);
}

static void reply_request(Display *dpy, XSelectionRequestEvent *req) {
    XSelectionEvent reply;
    memset(&reply, 0, sizeof(reply));
    reply.type = SelectionNotify;
    reply.display = req->display;
    reply.requestor = req->requestor;
    reply.selection = req->selection;
    reply.target = req->target;
    reply.time = req->time;
    reply.property = (req->property == None) ? req->target : req->property;
    if (req->target == a_targets) {
        Atom list[3];
        list[0] = a_utf8;
        list[1] = a_string;
        list[2] = a_targets;
        XChangeProperty(dpy, req->requestor, reply.property, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)list, 3);
    } else if (req->target == a_utf8 || req->target == a_string) {
        XChangeProperty(dpy, req->requestor, reply.property, req->target, 8,
                        PropModeReplace, (const unsigned char *)g_own_text,
                        (int)g_own_len);
    } else {
        reply.property = None;
    }
    XSendEvent(dpy, req->requestor, False, NoEventMask, (XEvent *)&reply);
    XFlush(dpy);
}

static void own_mode(Display *dpy, Window win, int seconds) {
    XSetSelectionOwner(dpy, a_clip, win, CurrentTime);
    XFlush(dpy);
    if (XGetSelectionOwner(dpy, a_clip) != win) {
        fprintf(stderr, "could not take ownership\n");
        exit(1);
    }
    for (int i = 0; i < seconds * 100; i++) { /* 10 ms slices */
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ConnectionNumber(dpy), &rf);
        struct timeval tv = {0, 10 * 1000};
        if (select(ConnectionNumber(dpy) + 1, &rf, NULL, NULL, &tv) > 0) {
            while (XPending(dpy) > 0) {
                XEvent ev;
                XNextEvent(dpy, &ev);
                if (ev.type == SelectionRequest &&
                    ev.xselectionrequest.selection == a_clip)
                    reply_request(dpy, &ev.xselectionrequest);
            }
        }
    }
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    exit(0);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: xsel_probe read | xsel_probe own <text> <seconds>\n");
        return 1;
    }
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "cannot open display\n");
        return 1;
    }
    a_clip = XInternAtom(dpy, "CLIPBOARD", False);
    a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    a_string = XA_STRING;
    a_targets = XInternAtom(dpy, "TARGETS", False);
    a_prop = XInternAtom(dpy, "XSEL_PROBE_DATA", False);
    Window win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), -10, -10, 1, 1, 0, 0, 0);
    if (strcmp(argv[1], "read") == 0) {
        read_mode(dpy, win);
    } else if (strcmp(argv[1], "own") == 0 && argc >= 4) {
        g_own_text = argv[2];
        g_own_len = strlen(argv[2]);
        own_mode(dpy, win, atoi(argv[3]));
    } else {
        fprintf(stderr, "usage: xsel_probe read | xsel_probe own <text> <seconds>\n");
        return 1;
    }
    return 0;
}
