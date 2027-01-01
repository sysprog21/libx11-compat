/*
 * Compare clipped, protocol-sized arcs against system Xlib. Large ellipses
 * cross a small drawable so arithmetic and clipping are exercised without a
 * large backing pixmap. Each line hashes every output pixel for one case.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdint.h>
#include <stdio.h>

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d)
        return 1;
    Window root = DefaultRootWindow(d);
    int depth = DefaultDepth(d, DefaultScreen(d));
    Pixmap p = XCreatePixmap(d, root, 12, 12, depth);
    Pixmap tile = XCreatePixmap(d, root, 2, 2, depth);
    GC gc = XCreateGC(d, p, 0, NULL);
    GC tileGc = XCreateGC(d, tile, 0, NULL);
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++) {
            XSetForeground(d, tileGc, 0x123456 + (x + 2 * y) * 0x243901);
            XFillRectangle(d, tile, tileGc, x, y, 1, 1);
        }
    XSetTile(d, gc, tile);
#ifdef PROBE_ARC_NONCARDINAL
    const int sweeps[] = {-271, -179, 17, 181, 359};
    const int sizes[] = {2, 255, 256, 1023, 32767, 32768, 65533, 65534, 65535};
    const int firstStart = 17;
#else
    const int sweeps[] = {-270, -180, 45, 270, 360};
    const int sizes[] = {1,     2,     255,   256,   1023,
                         32767, 32768, 65533, 65534, 65535};
    const int firstStart = 0;
#endif
    const int sizeCount = (int) (sizeof(sizes) / sizeof(sizes[0]));
    for (int wi = 0; wi < sizeCount; wi++)
        for (int hi = 0; hi < sizeCount; hi++)
            for (int start = firstStart; start < 360; start += 120)
                for (int e = 0; e < (int) (sizeof(sweeps) / sizeof(sweeps[0]));
                     e++)
                    for (int mode = 0; mode < 2; mode++)
                        for (int style = 0; style < 2; style++)
                            for (int edge = 0; edge < 4; edge++)
                                for (int rop = 0; rop < 2; rop++) {
                                    int w = sizes[wi], h = sizes[hi];

                                    /* Four spans, but the X server makes room
                                     * for three: the last one overwrites a
                                     * width, and the server can hang.
                                     * test_extreme_pie has it instead.
                                     */
                                    if (w == 65534 && h == 2 && !mode &&
                                        start == 17 && sweeps[e] == 359)
                                        continue;
                                    XSetFunction(d, gc, GXcopy);
                                    XSetPlaneMask(d, gc, AllPlanes);
                                    XSetFillStyle(d, gc, FillSolid);
                                    XSetForeground(d, gc, 0x203040);
                                    XFillRectangle(d, p, gc, 0, 0, 12, 12);
                                    XSetForeground(d, gc, 0xabcdef);
                                    XSetFillStyle(
                                        d, gc, style ? FillTiled : FillSolid);
                                    XSetArcMode(d, gc,
                                                mode ? ArcChord : ArcPieSlice);
                                    if (rop) {
                                        XSetFunction(d, gc, GXxor);
                                        XSetPlaneMask(d, gc, 0x00ff00);
                                    }

                                    /* Exercise Xlib's signed and unsigned wire
                                     * conversions on each backend.
                                     */
                                    int extra = rop ? 65536 : 0;
                                    XFillArc(
                                        d, p, gc,
                                        extra + (edge >= 2
                                                     ? 32767
                                                     : (w > 24 ? -(w / 2) : 2)),
                                        (edge & 1 ? 2
                                                  : (h > 24 ? -(h / 2) : 2)) -
                                            extra,
                                        w + extra, h + extra,
                                        start * 64 - extra,
                                        sweeps[e] * 64 + extra);
                                    XImage *im = XGetImage(d, p, 0, 0, 12, 12,
                                                           AllPlanes, ZPixmap);
                                    if (!im)
                                        return 2;
                                    uint64_t hash = 1469598103934665603ULL;
                                    for (int y = 0; y < 12; y++)
                                        for (int x = 0; x < 12; x++) {
                                            hash ^=
                                                XGetPixel(im, x, y) & 0xffffff;
                                            hash *= 1099511628211ULL;
                                        }
                                    XDestroyImage(im);
                                    printf("%d %d %d %d %d %d %d %d %016llx\n",
                                           w, h, start, sweeps[e], mode, style,
                                           edge, rop,
                                           (unsigned long long) hash);
                                }
    XFreeGC(d, gc);
    XFreeGC(d, tileGc);
    XFreePixmap(d, tile);
    XFreePixmap(d, p);
    XCloseDisplay(d);
    return 0;
}
