/*
 * Wide arcs, solid and dashed, against the X server: where the dashes fall and
 * which ends get a cap. The curved sizes are ones whose edges avoid rounding
 * ties.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>

#include "probe-hash.h"

enum { SIDE = 48 };

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d)
        return 1;
    Pixmap p = XCreatePixmap(d, DefaultRootWindow(d), SIDE, SIDE, 24);
    GC clear = XCreateGC(d, p, 0, NULL), gc = XCreateGC(d, p, 0, NULL);
    static const char bits[] = {1, 2};
    Pixmap stipple = XCreateBitmapFromData(d, DefaultRootWindow(d), bits, 2, 2);
    XSetStipple(d, gc, stipple);
    XSetForeground(d, clear, 0x203040);
    XSetForeground(d, gc, 0xabcdef);
    XSetBackground(d, gc, 0x334455);
    static const unsigned char sizes[][2] = {{30, 0},  {0, 20},  {7, 0},
                                             {12, 15}, {13, 12}, {15, 12}};
    static const short angles[][2] = {{0, 90},    {90, 180}, {180, 180},
                                      {180, -90}, {45, 360}, {120, -225},
                                      {30, 0}};
    static const char dashes[][3] = {{1, 1, 0}, {3, 2, 0}, {4, 1, 7}};
    static const int counts[] = {2, 2, 3};
    for (int size = 0; size < 6; size++)
        for (int angle = 0; angle < 7; angle++)
            for (int width = 1; width <= 6; width++)
                for (int line = LineSolid; line <= LineDoubleDash; line++)
                    for (int cap = CapButt; cap <= CapProjecting; cap++)
                        for (int dash = 0; dash < 3; dash++)
                            for (int rop = 0; rop < 3; rop++) {
                                if (line == LineSolid && dash)
                                    continue;

                                /* An even width puts curved edges on ties. Flat
                                 * arcs with GXxor go through a bitmap in the X
                                 * server that cuts some of them short.
                                 */
                                if (size < 3 ? rop == 1 : width % 2 == 0)
                                    continue;
                                XFillRectangle(d, p, clear, 0, 0, SIDE, SIDE);
                                XSetFunction(d, gc, rop == 1 ? GXxor : GXcopy);
                                /* Both colors in every dash. */
                                XSetFillStyle(
                                    d, gc,
                                    rop == 2 ? FillOpaqueStippled : FillSolid);
                                XSetLineAttributes(d, gc, (unsigned) width,
                                                   line, cap, JoinMiter);
                                XSetDashes(d, gc, dash * 2, dashes[dash],
                                           counts[dash]);
                                XDrawArc(d, p, gc, 8, 8, sizes[size][0],
                                         sizes[size][1], angles[angle][0] * 64,
                                         angles[angle][1] * 64);
                                printf(
                                    "size %dx%d angle %d+%d width %d line %d "
                                    "cap %d dash %d rop %d ",
                                    sizes[size][0], sizes[size][1],
                                    angles[angle][0], angles[angle][1], width,
                                    line, cap, dash, rop);
                                if (!printPixels(d, p, SIDE))
                                    return 2;
                            }
    XCloseDisplay(d);
    return 0;
}
