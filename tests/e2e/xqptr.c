/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * xqptr: print the pointer position of an X display using XQueryPointer.
 * usage: xqptr [display]   -> prints "<x> <y>"
 */
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    const char *dpy_name = argc > 1 ? argv[1] : ":95";
    Display *d = XOpenDisplay(dpy_name);
    if (!d) {
        fprintf(stderr, "xqptr: cannot open display %s\n", dpy_name);
        return 2;
    }
    Window root = DefaultRootWindow(d);
    Window root_ret, child_ret;
    int root_x = 0, root_y = 0, win_x = 0, win_y = 0;
    unsigned int mask = 0;
    if (!XQueryPointer(d, root, &root_ret, &child_ret, &root_x, &root_y,
                       &win_x, &win_y, &mask)) {
        fprintf(stderr, "xqptr: XQueryPointer failed\n");
        XCloseDisplay(d);
        return 3;
    }
    printf("%d %d\n", root_x, root_y);
    XCloseDisplay(d);
    return 0;
}
