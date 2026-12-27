/*
 * Several wide arcs in one request against the X server: arcs that meet are
 * joined and carry the dashes on, others start anew, and the gaps of a double
 * dash come before the dashes of every arc.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>

#include "probe-hash.h"

enum { SIDE = 56, TURN = 64 };

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d)
        return 1;
    Pixmap p = XCreatePixmap(d, DefaultRootWindow(d), SIDE, SIDE, 24);
    GC clear = XCreateGC(d, p, 0, NULL), gc = XCreateGC(d, p, 0, NULL);
    XSetForeground(d, clear, 0x203040);
    XSetForeground(d, gc, 0xabcdef);
    XSetBackground(d, gc, 0x334455);

    /* Axial boundary pixels in a stroke wider than the ellipse is tall. Also
     * draw it after a partial arc, where it uses the arc-list path.
     */
    XArc extrema[] = {{11, 12, 14, 0, 0, 90 * TURN},
                      {18, 10, 14, 4, 0, 360 * TURN}};
    for (int rop = 0; rop < 2; rop++) {
        XSetFunction(d, gc, rop ? GXxor : GXcopy);
        XSetLineAttributes(d, gc, 6, LineSolid, CapButt, JoinRound);
        XFillRectangle(d, p, clear, 0, 0, SIDE, SIDE);
        XDrawArc(d, p, gc, 18, 10, 14, 4, 0, 360 * TURN);
        printf("ellipse extrema rop %d ", rop);
        if (!printPixels(d, p, SIDE))
            return 2;
        XFillRectangle(d, p, clear, 0, 0, SIDE, SIDE);
        XDrawArcs(d, p, gc, extrema, 2);
        printf("ellipse extrema after arc rop %d ", rop);
        if (!printPixels(d, p, SIDE))
            return 2;

        /* The inner and outer edges can both land on pixel centers. */
        XSetLineAttributes(d, gc, 2, LineSolid, CapButt, JoinRound);
        XFillRectangle(d, p, clear, 0, 0, SIDE, SIDE);
        XDrawArc(d, p, gc, 18, 10, 8, 8, 24 * TURN, -360 * TURN);
        XDrawArc(d, p, gc, 30, 10, 4, 8, 24 * TURN, -360 * TURN);
        printf("ellipse hole edges rop %d ", rop);
        if (!printPixels(d, p, SIDE))
            return 2;
    }
    static const struct {
        const char *name;
        XArc arcs[4];
        int count;
    } shapes[] = {
        {"apart",
         {{12, 12, 12, 15, 0, 360 * TURN}, {18, 16, 13, 12, 0, 360 * TURN}},
         2},
        {"curve",
         {{8, 16, 15, 12, 180 * TURN, 180 * TURN},
          {23, 16, 15, 12, 180 * TURN, -180 * TURN}},
         2},
        {"corner",
         {{12, 16, 12, 15, 0, 90 * TURN},
          {18, 10, 15, 12, 180 * TURN, -90 * TURN}},
         2},
        {"closed",
         {{12, 12, 12, 15, 90 * TURN, 90 * TURN},
          {12, 12, 12, 15, 180 * TURN, 90 * TURN},
          {12, 12, 12, 15, 270 * TURN, 90 * TURN},
          {12, 12, 12, 15, 0, 90 * TURN}},
         4},
        {"flat",
         {{10, 20, 20, 0, 180 * TURN, 180 * TURN},
          {30, 10, 0, 20, 180 * TURN, 90 * TURN}},
         2},
        {"negative",
         {{10, 20, 3, 0, -180 * TURN, 180 * TURN},
          {13, 20, 8, 0, 180 * TURN, 180 * TURN}},
         2},
        {"broken",
         {{12, 12, 12, 15, 0, 90 * TURN},
          {30, 30, 13, 12, 0, 180 * TURN},
          {30, 30, 13, 12, 180 * TURN, 90 * TURN}},
         3},
        {"turn-first",
         {{30, 30, 13, 12, 0, 360 * TURN},
          {12, 12, 12, 14, 0, 180 * TURN},
          {12, 19, 12, 0, 180 * TURN, -180 * TURN}},
         3},
        {"hidden",
         {{12, 12, 12, 15, 0, 270 * TURN},
          {300, 12, 13, 12, 0, 180 * TURN},
          {18, 16, 13, 12, 0, 360 * TURN}},
         3},
    };
    static const char dashes[][3] = {{3, 2, 0}, {8, 3, 0}, {4, 1, 7}};
    static const int counts[] = {2, 2, 3};
    for (size_t shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]); shape++)
        for (int width = 1; width <= 5; width += 2)
            for (int line = LineSolid; line <= LineDoubleDash; line++)
                for (int cap = CapButt; cap <= CapProjecting; cap++)
                    for (int join = JoinMiter; join <= JoinBevel; join++)
                        for (int dash = 0; dash < 3; dash++)
                            for (int rop = 0; rop < 2; rop++) {
                                if (line == LineSolid && dash)
                                    continue;
                                XFillRectangle(d, p, clear, 0, 0, SIDE, SIDE);
                                XSetFunction(d, gc, rop ? GXxor : GXcopy);
                                XSetLineAttributes(d, gc, (unsigned) width,
                                                   line, cap, join);
                                XSetDashes(d, gc, dash, dashes[dash],
                                           counts[dash]);
                                XDrawArcs(d, p, gc, (XArc *) shapes[shape].arcs,
                                          shapes[shape].count);
                                printf(
                                    "%s width %d line %d cap %d join %d "
                                    "dash %d rop %d ",
                                    shapes[shape].name, width, line, cap, join,
                                    dash, rop);
                                if (!printPixels(d, p, SIDE))
                                    return 2;
                            }
    XCloseDisplay(d);
    return 0;
}
