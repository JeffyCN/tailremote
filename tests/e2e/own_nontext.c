/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/* own_nontext: own X11 CLIPBOARD with a non-text target only (for P5 test). */
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile int g_running = 1;
int main(int argc, char **argv) {
    const char *dname = (argc > 1) ? argv[1] : ":0";
    int hold = (argc > 2) ? atoi(argv[2]) : 30;
    Display *dpy = XOpenDisplay(dname);
    if (!dpy) { fprintf(stderr, "XOpenDisplay failed\n"); return 2; }
    Window win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0,0,1,1,0,0,0);
    Atom clipboard = XInternAtom(dpy, "CLIPBOARD", False);
    Atom targets = XInternAtom(dpy, "TARGETS", False);
    Atom image_png = XInternAtom(dpy, "image/png", False);
    XSetSelectionOwner(dpy, clipboard, win, CurrentTime);
    XFlush(dpy);
    if (XGetSelectionOwner(dpy, clipboard) != win) {
        fprintf(stderr, "owner failed\n"); return 3;
    }
    printf("OWN_NONTEXT_READY\n"); fflush(stdout);
    int elapsed = 0;
    while (elapsed < hold * 10) {
        while (XPending(dpy) > 0) {
            XEvent ev; XNextEvent(dpy, &ev);
            if (ev.type == SelectionRequest) {
                XSelectionRequestEvent *req = &ev.xselectionrequest;
                XSelectionEvent reply; memset(&reply, 0, sizeof(reply));
                reply.type = SelectionNotify;
                reply.display = req->display;
                reply.requestor = req->requestor;
                reply.selection = req->selection;
                reply.target = req->target;
                reply.time = req->time;
                reply.property = (req->property == None) ? req->target : req->property;
                if (req->target == targets) {
                    Atom list[2]; list[0] = targets; list[1] = image_png;
                    XChangeProperty(dpy, req->requestor, reply.property, XA_ATOM, 32, PropModeReplace, (unsigned char*)list, 2);
                } else {
                    reply.property = None; /* refuse all data targets (no text) */
                }
                XSendEvent(dpy, req->requestor, False, 0, (XEvent*)&reply);
                XFlush(dpy);
            }
        }
        usleep(100000);
        elapsed++;
    }
    XSetSelectionOwner(dpy, clipboard, None, CurrentTime);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
