/*
 * Cold-start cost, one phase per JSON row, for bench-gate. Run once per sample
 * in a fresh process: XOpenDisplay, the first XLoadQueryFont (which builds the
 * font index), the same font again on that display, and the first
 * XCreateWindow.
 */
#include <X11/Xlib.h>
#include <stdio.h>

#include "bench-common.h"

static void row(const char *id, double start)
{
    benchEmitRow(id, benchNowNs() - start, 1);
}

int main(void)
{
    double start = benchNowNs();
    Display *display = XOpenDisplay(NULL);
    if (!display) {
        fprintf(stderr, "XOpenDisplay failed\n");
        return 1;
    }
    row("startup-XOpenDisplay", start);

    start = benchNowNs();
    XFontStruct *font = XLoadQueryFont(display, "fixed");
    row("startup-first-XLoadQueryFont", start);
    if (!font) {
        fprintf(stderr, "XLoadQueryFont failed\n");
        XCloseDisplay(display);
        return 1;
    }
    XFreeFont(display, font);

    start = benchNowNs();
    font = XLoadQueryFont(display, "fixed");
    row("startup-repeat-XLoadQueryFont", start);
    if (!font) {
        fprintf(stderr, "the repeated XLoadQueryFont failed\n");
        XCloseDisplay(display);
        return 1;
    }
    XFreeFont(display, font);

    start = benchNowNs();
    Window window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0,
                                        0, 200, 100, 0, 0, 0);
    XSync(display, False);
    row("startup-first-XCreateWindow", start);
    if (window == None) {
        fprintf(stderr, "XCreateSimpleWindow failed\n");
        XCloseDisplay(display);
        return 1;
    }
    XDestroyWindow(display, window);
    XCloseDisplay(display);
    return 0;
}
