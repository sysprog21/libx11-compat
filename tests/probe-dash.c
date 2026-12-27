/*
 * Wide strokes, solid and dashed, open and closed, against the X server. Closed
 * ones join their last segment to the first, or cap the start again if they end
 * in a gap.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>

#include "probe-hash.h"

enum { SIDE = 28 };

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d)
        return 1;
    Window root = DefaultRootWindow(d);
    Pixmap p = XCreatePixmap(d, root, SIDE, SIDE, 24);
    Pixmap tile = XCreatePixmap(d, root, 2, 2, 24);
    static char bits[] = {1, 2};
    Pixmap stipple = XCreateBitmapFromData(d, root, bits, 2, 2);
    GC clear = XCreateGC(d, p, 0, NULL), gc = XCreateGC(d, p, 0, NULL);
    for (int i = 0; i < 4; i++) {
        XSetForeground(d, clear, 0x123456 + (unsigned) i * 0x243901);
        XFillRectangle(d, tile, clear, i & 1, i >> 1, 1, 1);
    }
    XSetForeground(d, clear, 0x203040);
    XSetForeground(d, gc, 0xabcdef);
    XSetBackground(d, gc, 0x334455);
    XSetTile(d, gc, tile);
    XSetStipple(d, gc, stipple);
    static const short sizes[][2] = {{8, 0}, {0, 3}, {5, 1},
                                     {8, 3}, {0, 0}, {13, 11}};
    /* The corner lists after the rectangles; the last five are open. */
    static const XPoint shapes[][5] = {
        {{8, 8}, {19, 11}, {10, 20}, {8, 8}, {8, 8}},
        {{8, 8}, {19, 8}, {8, 8}, {8, 8}, {8, 8}},
        {{8, 19}, {19, 17}, {17, 7}, {9, 10}, {8, 19}},
        {{8, 8}, {19, 11}, {10, 20}, {18, 21}, {9, 9}},
        {{8, 8}, {19, 8}, {19, 19}, {8, 19}, {8, 10}},
        /* A last segment shorter than its cap, and a single point. */
        {{8, 9}, {8, 9}, {19, 9}, {19, 9}, {18, 9}},
        {{12, 12}, {12, 12}, {12, 12}, {12, 12}, {12, 12}},
        /* A whole-number length, where edges fall on rounding ties. */
        {{12, 12}, {8, 9}, {8, 9}, {8, 9}, {8, 9}},
    };
    static const char dashes[][3] = {{1, 1, 0}, {3, 2, 0}, {4, 1, 2}};
    static const int counts[] = {2, 2, 3};
    static const int styles[] = {FillSolid, FillTiled, FillStippled,
                                 FillOpaqueStippled};
    for (int shape = 0; shape < 14; shape++)
        for (int width = 1; width <= 4; width++)
            for (int line = LineSolid; line <= LineDoubleDash; line++)
                for (int cap = CapNotLast; cap <= CapProjecting; cap++)
                    for (int join = JoinMiter; join <= JoinBevel; join++)
                        for (int dash = 0; dash < 3; dash++)
                            for (int offset = 0; offset < 5; offset += 2)
                                for (int style = 0; style < 4; style++) {
                                    /* Dashes do not change a solid line. */
                                    if (line == LineSolid && (dash || offset))
                                        continue;
                                    for (int rop = 0; rop < 2; rop++) {
                                        XFillRectangle(d, p, clear, 0, 0, SIDE,
                                                       SIDE);
                                        XSetFunction(d, gc,
                                                     rop ? GXxor : GXcopy);
                                        XSetFillStyle(d, gc, styles[style]);
                                        XSetLineAttributes(d, gc,
                                                           (unsigned) width,
                                                           line, cap, join);
                                        XSetDashes(d, gc, offset, dashes[dash],
                                                   counts[dash]);
                                        if (shape < 6)
                                            XDrawRectangle(
                                                d, p, gc, 8, 8,
                                                (unsigned) sizes[shape][0],
                                                (unsigned) sizes[shape][1]);
                                        else
                                            XDrawLines(
                                                d, p, gc,
                                                (XPoint *) shapes[shape - 6], 5,
                                                CoordModeOrigin);
                                        printf(
                                            "shape %d width %d line %d cap %d "
                                            "join %d dash %d+%d fill %d rop %d "
                                            " ",
                                            shape, width, line, cap, join, dash,
                                            offset, style, rop);
                                        if (!printPixels(d, p, SIDE))
                                            return 2;
                                    }
                                }
    XCloseDisplay(d);
    return 0;
}
