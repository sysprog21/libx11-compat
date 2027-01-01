/*
 * Out-of-range coordinates and widths reach the server as 16-bit values. The
 * probe prints the inked pixels of each request for comparison with Xvfb.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
static void dump(Display *d, Pixmap p, const char *name)
{
    XImage *im = XGetImage(d, p, 0, 0, 24, 24, AllPlanes, ZPixmap);
    printf("%s:", name);
    for (int y = 0; y < 24; y++)
        for (int x = 0; x < 24; x++)
            if ((XGetPixel(im, x, y) & 0xffffff) != 0x203040)
                printf(" %d,%d", x, y);
    printf("\n");
    XDestroyImage(im);
}
static void clear(Display *d, Pixmap p, GC g)
{
    XSetForeground(d, g, 0x203040);
    XFillRectangle(d, p, g, 0, 0, 24, 24);
    XSetForeground(d, g, 0xabcdef);
}
int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d)
        return 1;
    Pixmap p =
        XCreatePixmap(d, DefaultRootWindow(d), 24, 24, DefaultDepth(d, 0));
    GC g = XCreateGC(d, p, 0, NULL);
    clear(d, p, g);
    XDrawLine(d, p, g, 65540, 4, 65552, 4);
    dump(d, p, "line-65540");
    clear(d, p, g);
    XDrawLine(d, p, g, 70000, 4, 70010, 4);
    dump(d, p, "line-70000");
    clear(d, p, g);
    XPoint rel[] = {{10, 4}, {32767, 0}, {2, 0}};
    XDrawLines(d, p, g, rel, 3, CoordModePrevious);
    dump(d, p, "rel-cross");
    clear(d, p, g);
    XSetLineAttributes(d, g, 0, LineOnOffDash, CapButt, JoinMiter);
    XDrawLines(d, p, g, rel, 3, CoordModePrevious);
    dump(d, p, "dashed-rel-cross");
    clear(d, p, g);
    XSetLineAttributes(d, g, 3, LineOnOffDash, CapButt, JoinMiter);
    XPoint wideRelDash[] = {{10, 4}, {32767, 0}};
    XDrawLines(d, p, g, wideRelDash, 2, CoordModePrevious);
    dump(d, p, "wide-dashed-rel-cross");
    clear(d, p, g);
    XSetLineAttributes(d, g, 3, LineSolid, CapButt, JoinMiter);
    XPoint wideRel[] = {{10, 4}, {32767, 0}};
    XDrawLines(d, p, g, wideRel, 2, CoordModePrevious);
    dump(d, p, "wide-rel-cross");
    clear(d, p, g);

    /* A point equal to the one before it is dropped, so the cap is on the last
     * point that moved.
     */
    XSetLineAttributes(d, g, 6, LineSolid, CapProjecting, JoinMiter);
    XPoint projecting[] = {{32767, 12}, {100, 0}, {-32768, 0}, {0, 0}};
    XDrawLines(d, p, g, projecting, 4, CoordModePrevious);
    dump(d, p, "wide-rel-projecting-repeat");
    clear(d, p, g);
    XSetLineAttributes(d, g, 3, LineSolid, CapButt, JoinBevel);
    XDrawRectangle(d, p, g, 4, 4, 32780, 6);
    dump(d, p, "rect-far");
    clear(d, p, g);
    XSetLineAttributes(d, g, 65537, LineSolid, CapButt, JoinMiter);
    XDrawLine(d, p, g, 2, 12, 20, 12);
    dump(d, p, "w65537-setlineattr");
    clear(d, p, g);
    XGCValues v;
    v.line_width = 65537;
    XSetLineAttributes(d, g, 0, LineSolid, CapButt, JoinMiter);
    XChangeGC(d, g, GCLineWidth, &v);
    XDrawLine(d, p, g, 2, 12, 20, 12);
    dump(d, p, "w65537-changegc");
    XGCValues got;
    XGetGCValues(d, g, GCLineWidth, &got);
    printf("w65537-getgcvalues: %d\n", got.line_width);
    return 0;
}
