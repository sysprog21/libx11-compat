/*
 * Compare small arc rasterization against system Xlib. Each line identifies one
 * case and hashes every output pixel; a mismatch can be reproduced by drawing
 * the printed dimensions, angles, mode and fill style individually.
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
    Pixmap p = XCreatePixmap(d, root, 12, 12, depth),
           t = XCreatePixmap(d, root, 2, 2, depth);
    GC g = XCreateGC(d, p, 0, NULL), tg = XCreateGC(d, t, 0, NULL);
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++) {
            XSetForeground(d, tg, 0x123456 + (x + 2 * y) * 0x243901);
            XFillRectangle(d, t, tg, x, y, 1, 1);
        }
    XSetTile(d, g, t);
    const int sweep[] = {-315, -180, -45, 0, 45, 180, 315};
    for (int w = 1; w <= 8; w++)
        for (int h = 1; h <= 8; h++)
            for (int start = 0; start < 360; start += 15)
                for (int e = 0; e < 7; e++)
                    for (int mode = 0; mode < 2; mode++)
                        for (int style = 0; style < 2; style++) {
                            XSetFillStyle(d, g, FillSolid);
                            XSetForeground(d, g, 0x203040);
                            XFillRectangle(d, p, g, 0, 0, 12, 12);
                            XSetForeground(d, g, 0xabcdef);
                            XSetFillStyle(d, g, style ? FillTiled : FillSolid);
                            XSetArcMode(d, g, mode ? ArcChord : ArcPieSlice);
                            XFillArc(d, p, g, 2, 2, w, h, start * 64,
                                     sweep[e] * 64);
                            XImage *im = XGetImage(d, p, 0, 0, 12, 12,
                                                   AllPlanes, ZPixmap);
                            if (!im)
                                return 2;
                            uint64_t hash = 1469598103934665603ULL;
                            for (int y = 0; y < 12; y++)
                                for (int x = 0; x < 12; x++) {
                                    hash ^= XGetPixel(im, x, y) & 0xffffff;
                                    hash *= 1099511628211ULL;
                                }
                            XDestroyImage(im);
                            printf("%d %d %d %d %d %d %016llx\n", w, h, start,
                                   sweep[e], mode, style,
                                   (unsigned long long) hash);
                        }
    XFreeGC(d, g);
    XFreeGC(d, tg);
    XFreePixmap(d, p);
    XFreePixmap(d, t);
    XCloseDisplay(d);
    return 0;
}
