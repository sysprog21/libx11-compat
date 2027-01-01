#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdint.h>

/* Run against system Xlib and libX11-compat under the same 24-bit display.
 * Fixed seeds exercise clips, raster ops and sloped shapes with a color tile.
 * PROBE_STROKES selects the known-open stroke reference instead of polygons;
 * PROBE_THIN_POLYLINES selects only zero-width tiled polylines;
 * PROBE_DASHED_POLYLINES exercises their dash phase and double-dash style;
 * PROBE_WIDE_VARIANTS selects varied widths and caps for the stroke probe;
 * PROBE_TILE_ROPS exercises all raster operations with masks and clips;
 * PROBE_ARCS checks partial tiled arc geometry; PROBE_ARC_CARDINAL exercises
 * axis-aligned angles; PROBE_ARC_HORIZONTAL checks horizontal chords;
 * PROBE_ELLIPSES checks full ellipses.
 */
static uint32_t state = 0x12345678u;
static int next(void)
{
    state = state * 1664525u + 1013904223u;
    return (int) (state >> 24) % 40 - 8;
}

#ifdef PROBE_TILE_ROPS
static int probeDepth32Tile(Display *d, Window root)
{
    Pixmap tile = XCreatePixmap(d, root, 2, 1, 32);
    Pixmap dest = XCreatePixmap(d, root, 4, 1, 32);
    GC painter = XCreateGC(d, tile, 0, NULL);
    GC gc = XCreateGC(d, dest, 0, NULL);
    XSetForeground(d, painter, 0x20112233ul);
    XFillRectangle(d, tile, painter, 0, 0, 1, 1);
    XSetForeground(d, painter, 0x80445566ul);
    XFillRectangle(d, tile, painter, 1, 0, 1, 1);
    XSetForeground(d, painter, 0x60203040ul);
    XFillRectangle(d, dest, painter, 0, 0, 4, 1);
    XSetTile(d, gc, tile);
    XSetFillStyle(d, gc, FillTiled);
    XFillRectangle(d, dest, gc, 0, 0, 2, 1);
    XSetFunction(d, gc, GXxor);
    XSetPlaneMask(d, gc, 0xe0f000fful);
    XFillRectangle(d, dest, gc, 2, 0, 2, 1);
    XImage *image = XGetImage(d, dest, 0, 0, 4, 1, AllPlanes, ZPixmap);
    if (image) {
        for (int x = 0; x < 4; x++)
            printf("depth32 %08lx\n", XGetPixel(image, x, 0));
        XDestroyImage(image);
    }
    XFreeGC(d, gc);
    XFreeGC(d, painter);
    XFreePixmap(d, dest);
    XFreePixmap(d, tile);
    return image != NULL;
}

static int probeSolidPolygon(Display *d, Pixmap dest, GC gc)
{
    XSetFunction(d, gc, GXcopy);
    XSetPlaneMask(d, gc, AllPlanes);
    XSetClipMask(d, gc, None);
    XSetFillStyle(d, gc, FillSolid);
    XSetForeground(d, gc, 0x203040);
    XFillRectangle(d, dest, gc, 0, 0, 24, 24);
    XPoint p[] = {{-2, 1}, {21, 8}, {6, 21}};
    XSetForeground(d, gc, 0xabcdef);
    XFillPolygon(d, dest, gc, p, 3, Convex, CoordModeOrigin);
    XImage *im = XGetImage(d, dest, 0, 0, 24, 24, AllPlanes, ZPixmap);
    if (!im)
        return 0;
    for (int y = 0; y < 24; ++y) {
        for (int x = 0; x < 24; ++x)
            printf("%06lx ", XGetPixel(im, x, y) & 0xffffff);
        putchar('\n');
    }
    XDestroyImage(im);
    return 1;
}
#endif

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d)
        return 1;
    Window r = DefaultRootWindow(d);
    int depth = DefaultDepth(d, DefaultScreen(d));
    Pixmap p = XCreatePixmap(d, r, 24, 24, depth);
    Pixmap tile = XCreatePixmap(d, r, 3, 2, depth);
    GC g = XCreateGC(d, p, 0, NULL);
    GC tileGc = XCreateGC(d, tile, 0, NULL);
    const unsigned long colors[6] = {0x123456, 0xff0000, 0x00ff00,
                                     0x0000ff, 0xffff00, 0xabcdef};
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 3; ++x) {
            XSetForeground(d, tileGc, colors[y * 3 + x]);
            XFillRectangle(d, tile, tileGc, x, y, 1, 1);
        }
    XSetTile(d, g, tile);
#ifdef PROBE_WIDE_PATTERNS
    const char stippleBits[] = {0x02, 0x01};
    Pixmap stipple = XCreateBitmapFromData(d, r, stippleBits, 2, 2);
    XSetStipple(d, g, stipple);
#ifdef PROBE_WIDE_DASHED_GROUPS
    const int caseCount = 232;
#else
    const int caseCount = 216;
#endif
#elif defined(PROBE_WIDE_JOINS)
    const int caseCount = 288;
#elif defined(PROBE_WIDE_VARIANTS)
    const int caseCount = 432;
#elif defined(PROBE_WIDE_RECTS)
    const int caseCount = 320;
#elif defined(PROBE_TILE_ROPS)
    const int caseCount = 128;
#elif defined(PROBE_ARC_ROPS)
    const int caseCount = 1024;
#elif defined(PROBE_ARCS) || defined(PROBE_ARC_CARDINAL) || \
    defined(PROBE_ARC_HORIZONTAL)
    const int caseCount = 1000;
#else
    const int caseCount = 160;
#endif
    for (int k = 0; k < caseCount; k++) {
        XSetClipMask(d, g, None);
        XSetFunction(d, g, GXcopy);
        XSetPlaneMask(d, g, AllPlanes);
        XSetFillStyle(d, g, FillSolid);
        XSetForeground(d, g, 0x203040);
        XFillRectangle(d, p, g, 0, 0, 24, 24);
        XSetTSOrigin(d, g, (k % 9) - 4, (k % 7) - 3);
        if (
#ifdef PROBE_WIDE_VARIANTS
            (k / 108) % 2
#elif defined(PROBE_TILE_ROPS)
            (k / 32) % 2
#elif defined(PROBE_ARC_ROPS)
            (k / 32) % 2
#else
            k % 3 == 1
#endif
        ) {
            XRectangle clips[] = {{2, 3, 7, 16}, {13, 1, 9, 18}};
            XSetClipRectangles(d, g, 0, 0, clips, 2, Unsorted);
        }
        if (
#ifdef PROBE_WIDE_VARIANTS
            (k / 54) % 2
#elif defined(PROBE_TILE_ROPS) || defined(PROBE_ARC_ROPS)
            0
#else
            k % 3 == 2
#endif
        ) {
            XSetFunction(d, g, GXxor);
#ifndef PROBE_WIDE_VARIANTS
            XSetPlaneMask(d, g, 0x00ff00);
#endif
        }
#ifdef PROBE_WIDE_VARIANTS
        if ((k / 216) % 2)
            XSetPlaneMask(d, g, 0x00ff00);
#elif defined(PROBE_TILE_ROPS) || defined(PROBE_ARC_ROPS)
        XSetFunction(d, g, k % 16);
        if ((k / 16) % 2)
            XSetPlaneMask(d, g, 0x00ff00);
#endif
        XSetFillStyle(d, g, FillTiled);
#ifdef PROBE_ARC_SOLID
        XSetFillStyle(d, g, FillSolid);
        XSetForeground(d, g, 0xabcdef);
#elif defined(PROBE_ARC_ROPS)
        if ((k / 64) % 2) {
            XSetFillStyle(d, g, FillSolid);
            XSetForeground(d, g, 0xabcdef);
        }
#endif
        XPoint q[3];
        for (int i = 0; i < 3; i++) {
            q[i].x = next();
            q[i].y = next();
        }
#if defined(PROBE_THIN_POLYLINES) || defined(PROBE_DASHED_POLYLINES)
        XPoint poly[5] = {q[0], q[1], q[2], {next(), next()}, {next(), next()}};
        if (k == 0) {
            XPoint crossing[] = {{2, 8}, {13, 8}, {8, 2}, {8, 13}, {18, 13}};
            for (int i = 0; i < 5; ++i)
                poly[i] = crossing[i];
        } else if (k % 3 == 0) {
            poly[4] = poly[0];
        }
        if (k % 7 == 0 && k != 0)
            poly[2] = poly[1];
        XSetFunction(d, g, GXxor);
#ifdef PROBE_DASHED_POLYLINES
        const char dashes[] = {2, 5, 3};
        XSetDashes(d, g, k % 19, dashes, k % 2 ? 3 : 2);
        XSetLineAttributes(d, g, 0, k % 4 ? LineOnOffDash : LineDoubleDash,
                           k % 2 ? CapButt : CapNotLast, JoinMiter);
#else
        XSetLineAttributes(d, g, 0, LineSolid, k % 2 ? CapButt : CapNotLast,
                           JoinMiter);
#endif
        XDrawLines(d, p, g, poly, 5, CoordModeOrigin);
#elif defined(PROBE_STROKES)
#ifdef PROBE_WIDE_PATTERNS
        const int fills[] = {FillSolid, FillTiled, FillStippled,
                             FillOpaqueStippled};
        const char dashes[] = {3, 4, 2};
        XSetForeground(d, g, 0xabcdef);
        XSetBackground(d, g, 0x345678);
        XSetFillStyle(d, g, fills[k % 4]);
        XSetFunction(d, g, (k / 4) % 2 ? GXxor : GXcopy);
        XSetPlaneMask(d, g, (k / 8) % 2 ? 0x00ff00 : 0x00ffffff);
        XSetDashes(d, g, k % 13, dashes, sizeof(dashes));
        XSetLineAttributes(d, g, 2 + (k / 16) % 4, (k / 64) % 3, CapButt,
                           JoinMiter);
#ifdef PROBE_WIDE_DASHED_GROUPS
        if (k >= 216) {
            static const XPoint axes[][3] = {
                {{5, 5}, {12, 5}, {12, 16}},
                {{17, 17}, {10, 17}, {10, 6}},
                {{4, 6}, {4, 13}, {18, 13}},
                {{22, 20}, {22, 13}, {11, 13}},
            };
            int axis = (k - 216) % 4;
            for (int i = 0; i < 3; ++i)
                q[i] = axes[axis][i];
            XSetDashes(d, g, (k - 216) / 4, dashes, sizeof(dashes));
            XSetLineAttributes(d, g, 2 + axis,
                               k < 224 ? LineOnOffDash : LineDoubleDash,
                               CapButt, JoinMiter);
        }
        XDrawLines(d, p, g, q, 3, CoordModeOrigin);
#else
        XDrawLine(d, p, g, q[0].x, q[0].y, q[1].x, q[1].y);
#endif
#elif defined(PROBE_WIDE_JOINS)
        XPoint points[] = {q[0], q[1], q[2], q[0]};
        if ((k / 6) % 2) {
            XSetFillStyle(d, g, FillSolid);
            XSetForeground(d, g, 0xabcdef);
        }
        XSetFunction(d, g, (k / 12) % 2 ? GXxor : GXcopy);
        XSetPlaneMask(d, g, (k / 24) % 2 ? 0x00ff00 : 0x00ffffff);
        XSetLineAttributes(d, g, 1 + (k / 48) % 6, LineSolid, CapButt, k % 3);
        XDrawLines(d, p, g, points, (k / 3) % 2 ? 4 : 3, CoordModeOrigin);
#elif defined(PROBE_WIDE_RECTS)
        if (k == 0) {
            q[0].x = 10;
            q[0].y = 10;
        }
#ifndef PROBE_WIDE_RECTS_TILED
        XSetFillStyle(d, g, FillSolid);
        XSetForeground(d, g, 0xabcdef);
#endif
        XSetFunction(d, g, GXxor);
        XSetLineAttributes(d, g, k < 160 ? 5 : 1 + k % 9, LineSolid, CapButt,
                           JoinMiter);
        XDrawRectangle(d, p, g, q[0].x, q[0].y, (k * 7) % 24,
                       k == 0 ? 0 : (k * 11 + 3) % 24);
#elif defined(PROBE_WIDE_GROUPS)
        XSetFillStyle(d, g, FillSolid);
        XSetForeground(d, g, 0xabcdef);
        XSetFunction(d, g, GXxor);
        XSetLineAttributes(d, g, 5, LineSolid, CapButt, JoinMiter);
        if (k % 2) {
            XPoint poly[] = {q[0], q[1], q[2], {next(), next()}};
            XDrawLines(d, p, g, poly, 4, CoordModeOrigin);
        } else {
            XSegment segments[] = {{q[0].x, q[0].y, q[1].x, q[1].y},
                                   {q[1].x, q[1].y, q[2].x, q[2].y}};
            XDrawSegments(d, p, g, segments, 2);
        }
#else
#ifndef PROBE_WIDE_VARIANTS
        if (k == 0) {
            /* Nonadjacent segments cross at (8, 8): XOR must hit it twice. */
            XPoint crossing[] = {{2, 8}, {13, 8}, {8, 2}, {8, 13}};
            XSetFunction(d, g, GXxor);
            XSetLineAttributes(d, g, 0, LineSolid, CapButt, JoinMiter);
            XDrawLines(d, p, g, crossing, 4, CoordModeOrigin);
        } else
#endif
        {
            if (
#ifdef PROBE_WIDE_VARIANTS
                (k / 27) % 2
#else
                k & 1
#endif
            ) {
                XSetFillStyle(d, g, FillSolid);
                XSetForeground(d, g, 0xabcdef);
            }
#ifdef PROBE_WIDE_VARIANTS
            XSetLineAttributes(d, g, 1 + (k / 3) % 9, LineSolid,
                               k % 3 == 0   ? CapRound
                               : k % 3 == 1 ? CapButt
                                            : CapProjecting,
                               JoinMiter);
#else
            XSetLineAttributes(d, g, k % 3 == 0 ? 0 : 5, LineSolid, CapButt,
                               JoinMiter);
#endif
            XDrawLine(d, p, g, q[0].x, q[0].y, q[1].x, q[1].y);
        }
#endif
#else
#if defined(PROBE_ARCS) || defined(PROBE_ELLIPSES) || \
    defined(PROBE_ARC_CARDINAL) || defined(PROBE_ARC_HORIZONTAL)
        XSetArcMode(d, g,
#ifdef PROBE_ARC_ROPS
                    (k / 128) % 2 ? ArcChord : ArcPieSlice);
#elif defined(PROBE_ARC_HORIZONTAL)
                    ArcChord);
#else
                    k % 2 ? ArcChord : ArcPieSlice);
#endif
        XFillArc(d, p, g, q[0].x, q[0].y, 1 + (k * 7) % 30,
#ifdef PROBE_ARC_CARDINAL
                 1 + (k * 11) % 30, (k % 4) * 90 * 64,
                 ((k / 4) % 7 + 1) * 45 * 64);
#elif defined(PROBE_ARC_HORIZONTAL)
                 1 + (k * 11) % 30, (k % 360) * 64,
                 (((180 - 2 * (k % 360) + 720) % 360) - (k % 2 ? 360 : 0)) *
                     64);
#else
                 1 + (k * 11) % 30, ((k * 47) % 720 - 360) * 64,
#ifdef PROBE_ELLIPSES
                 (k % 2 ? 360 : -360) * 64);
#else
                 ((k * 71) % 721 - 360) * 64);
#endif
#endif
#else
#ifdef PROBE_TILE_ROPS
        if ((k / 64) % 2 == 0)
            XFillRectangle(d, p, g, 1, 2, 20, 19);
        else
            XFillPolygon(d, p, g, q, 3, Convex, CoordModeOrigin);
#else
        if (k == 0)
            XFillRectangle(d, p, g, 1, 2, 20, 19);
        else
            XFillPolygon(d, p, g, q, 3, Convex, CoordModeOrigin);
#endif
#endif
#endif
        XImage *im = XGetImage(d, p, 0, 0, 24, 24, AllPlanes, ZPixmap);
        if (!im)
            return 2;
        printf("%d %d,%d %d,%d %d,%d\n", k, q[0].x, q[0].y, q[1].x, q[1].y,
               q[2].x, q[2].y);
        for (int y = 0; y < 24; y++) {
            for (int x = 0; x < 24; x++)
                printf("%06lx ", XGetPixel(im, x, y) & 0xffffff);
            putchar('\n');
        }
        XDestroyImage(im);
    }
#ifdef PROBE_TILE_ROPS
    /* XCopyGC must retain the tile after both its pixmap XID and the original
     * GC have been released.
     */
    XFreeGC(d, tileGc);
    XFreePixmap(d, tile);
    GC copy = XCreateGC(d, p, 0, NULL);
    XCopyGC(d, g, GCTile, copy);
    XFreeGC(d, g);
    XSetFillStyle(d, copy, FillTiled);
    XFillRectangle(d, p, copy, 0, 0, 3, 2);
    XImage *retained = XGetImage(d, p, 0, 0, 3, 2, AllPlanes, ZPixmap);
    if (!retained)
        return 2;
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 3; x++)
            printf("%06lx\n", XGetPixel(retained, x, y) & 0xffffff);
    XDestroyImage(retained);
    if (!probeSolidPolygon(d, p, copy))
        return 2;
    XFreeGC(d, copy);
    if (!probeDepth32Tile(d, r))
        return 2;
#else
    XFreeGC(d, g);
    XFreeGC(d, tileGc);
    XFreePixmap(d, tile);
#endif
    XFreePixmap(d, p);
#ifdef PROBE_WIDE_PATTERNS
    XFreePixmap(d, stipple);
#endif
    XCloseDisplay(d);
    return 0;
}
