/*
 * XCopyArea and XCopyPlane from sources that are partly covered or partly
 * outside the drawable, compared line by line with system Xlib under Xvfb. Each
 * case prints the destination's pixels and the area its GraphicsExpose events
 * report.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <stdio.h>
#include <stdlib.h>

enum { W = 24, H = 14 };

static Display *dpy;
static Window root, from;

enum { SRC = 0x101010, CHILD = 0x202020, SIBLING = 0x303030, OLD = 0x404040 };

static char symbol(unsigned long pixel)
{
    switch (pixel & 0xffffff) {
    case SRC:
        return 's';
    case CHILD:
        return 'C';
    case SIBLING:
        return 'S';
    case OLD:
        return '.';
    case 0x505050:
        return 'b';
    case 0x606060:
        return 't';
    case 0x707070:
        return 'T';
    case 0x0000ff:
        return '1';
    case 0x00ff00:
        return '0';
    default:
        return '?';
    }
}

static void waitExposed(Window window)
{
    XEvent event;
    XSelectInput(dpy, window, ExposureMask);
    XMapWindow(dpy, window);
    XWindowEvent(dpy, window, ExposureMask, &event);
}

static void fill(Drawable d, unsigned long pixel)
{
    GC gc = XCreateGC(dpy, d, 0, NULL);
    XSetForeground(dpy, gc, pixel);
    XFillRectangle(dpy, d, gc, 0, 0, W, H);
    XFreeGC(dpy, gc);
}

static void report(Drawable dest)
{
    unsigned char exposed[H][W] = {{0}};
    int graphics = 0, none = 0, last = -1, outside = 0;
    int repeated = 0, order = 0;
    XEvent event;
    XSync(dpy, False);
    while (XPending(dpy)) {
        XNextEvent(dpy, &event);
        if (event.type == NoExpose)
            none++;
        if (event.type != GraphicsExpose)
            continue;
        graphics = 1;
        if (last >= 0 && event.xgraphicsexpose.count != last - 1)
            order = 1;
        last = event.xgraphicsexpose.count;
        for (int y = 0; y < event.xgraphicsexpose.height; y++) {
            for (int x = 0; x < event.xgraphicsexpose.width; x++) {
                int px = event.xgraphicsexpose.x + x;
                int py = event.xgraphicsexpose.y + y;
                if (px < 0 || py < 0 || px >= W || py >= H)
                    outside++;
                else
                    repeated += exposed[py][px]++;
            }
        }
    }
    printf(
        "  graphics %d none %d last count %d outside %d repeated %d misordered "
        "%d\n",
        graphics, none, last, outside, repeated, order);
    XImage *image = XGetImage(dpy, dest, 0, 0, W, H, AllPlanes, ZPixmap);
    for (int y = 0; y < H; y++) {
        printf("  ");
        for (int x = 0; x < W; x++)
            /* Contents under the sibling are undefined. */
            putchar(dest == from && x >= 18 && y >= 9
                        ? '-'
                        : symbol(XGetPixel(image, x, y)));
        printf("  ");
        for (int x = 0; x < W; x++)
            putchar(exposed[y][x] ? 'x' : '.');
        putchar('\n');
    }
    XDestroyImage(image);
}

static const char *const backgrounds[] = {"pixel", "tile", "none", "parent",
                                          "pixmap dest"};
static const char *const sources[] = {"window", "pixmap", "same"};

static const struct {
    int sx, sy, w, h, dx, dy;
} areas[] = {
    {0, 0, 20, 12, 2, 1},  {-3, -2, 12, 8, 1, 1}, {14, 6, 16, 14, 3, 2},
    {30, 3, 5, 5, 4, 4},   {8, 3, 6, 5, -2, -1},  {10, 5, 3, 2, 4, 4},
    {-4, 2, 40, 6, -4, 3}, {2, 1, 16, 10, 12, 8},
};

/* A grandchild of shaped ancestors. Its window is cut to the shape of every
 * ancestor, so a copy out of it reports what lies outside as not viewable.
 */
static void shapedAncestors(Window top, Pixmap target)
{
    enum { CUT = 0, MOVED = 1, CLEARED = 2 };
    Window holder =
        XCreateSimpleWindow(dpy, top, 2, 40, 30, 16, 0, 0, 0x505050);
    Window middle = XCreateSimpleWindow(dpy, holder, 3, 1, 24, 14, 0, 0, CHILD);
    Window leaf = XCreateSimpleWindow(dpy, middle, 1, 1, 20, 12, 0, 0, SIBLING);
    waitExposed(holder);
    waitExposed(middle);
    waitExposed(leaf);
    for (int kind = 0; kind < 2; kind++) {
        for (int phase = CUT; phase <= CLEARED; phase++) {
            XRectangle part = {0, 0, 14, 16};
            if (phase == CUT)
                XShapeCombineRectangles(dpy, holder,
                                        kind ? ShapeClip : ShapeBounding, 0, 0,
                                        &part, 1, ShapeSet, Unsorted);
            else if (phase == MOVED)
                XShapeOffsetShape(dpy, holder, kind ? ShapeClip : ShapeBounding,
                                  8, 0);
            else
                XShapeCombineMask(dpy, holder, kind ? ShapeClip : ShapeBounding,
                                  0, 0, None, ShapeSet);
            GC gc = XCreateGC(dpy, leaf, 0, NULL);
            XSetForeground(dpy, gc, SIBLING);
            XFillRectangle(dpy, leaf, gc, 0, 0, 20, 12);
            fill(target, OLD);
            XSync(dpy, True);
            printf("ancestors %s shape %s, area 0\n",
                   kind ? "clip" : "bounding",
                   phase == CUT     ? "set"
                   : phase == MOVED ? "moved"
                                    : "cleared");
            XCopyArea(dpy, leaf, target, gc, 0, 0, 20, 12, 2, 1);
            report(target);
            XFreeGC(dpy, gc);
        }
        XShapeCombineMask(dpy, holder, kind ? ShapeClip : ShapeBounding, 0, 0,
                          None, ShapeSet);
    }
    XDestroyWindow(dpy, holder);
}

/* A child moved partly outside the shape of its parent. What lies outside the
 * shape belongs to the grandparent, so the child must not paint there, and the
 * pixels it left behind show the parent again.
 */
static void movedUnderShape(Window top)
{
    Window stage = XCreateSimpleWindow(dpy, top, 50, 0, W, H, 0, 0, 0x606060);
    waitExposed(stage);
    Window parent = XCreateSimpleWindow(dpy, stage, 0, 0, W, H, 0, 0, 0x505050);
    XRectangle inside = {0, 0, 20, H};
    XShapeCombineRectangles(dpy, parent, ShapeBounding, 0, 0, &inside, 1,
                            ShapeSet, Unsorted);
    Window child =
        XCreateSimpleWindow(dpy, parent, 0, 0, 10, 10, 0, 0, SIBLING);
    waitExposed(parent);
    waitExposed(child);
    XSync(dpy, False);
    printf("before the move\n");
    report(stage);
    XMoveWindow(dpy, child, 18, 0);
    XSync(dpy, False);
    printf("child moved from x 0 to 18 under a parent shaped to x < 20\n");
    report(stage);
    XDestroyWindow(dpy, stage);
}

int main(void)
{
    dpy = XOpenDisplay(NULL);
    if (!dpy)
        return 1;
    root = DefaultRootWindow(dpy);
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    Pixmap tile = XCreatePixmap(dpy, root, 3, 2, (unsigned) depth);
    GC tileGc = XCreateGC(dpy, tile, 0, NULL);
    XSetForeground(dpy, tileGc, 0x606060);
    XFillRectangle(dpy, tile, tileGc, 0, 0, 3, 2);
    XSetForeground(dpy, tileGc, 0x707070);
    XDrawPoint(dpy, tile, tileGc, 1, 0);

    /* Overlapping windows need a parent both libraries composite alike. */
    Window top = XCreateSimpleWindow(dpy, root, 0, 0, 80, 60, 0, 0, 0);
    waitExposed(top);
    XSetWindowBackgroundPixmap(dpy, top, tile);
    from = XCreateSimpleWindow(dpy, top, 2, 2, W, H, 0, 0, SRC);
    Window child = XCreateSimpleWindow(dpy, from, 9, 4, 5, 4, 0, 0, CHILD);
    Window sibling =
        XCreateSimpleWindow(dpy, top, 20, 11, 12, 12, 0, 0, SIBLING);
    Window to = XCreateSimpleWindow(dpy, top, 40, 21, W, H, 0, 0, 0);
    waitExposed(from);
    waitExposed(child);
    waitExposed(sibling);
    waitExposed(to);
    Pixmap plain = XCreatePixmap(dpy, root, W, H, (unsigned) depth);
    Pixmap target = XCreatePixmap(dpy, root, W, H, (unsigned) depth);
    fill(plain, SRC);

    for (int plane = 0; plane < 2; plane++)
        for (int mode = 0; mode < 2; mode++)
            for (int exposures = 0; exposures < 2; exposures++)
                for (int source = 0; source < 3; source++)
                    for (int background = 0; background < 5; background++) {
                        if (background == 0)
                            XSetWindowBackground(dpy, to, 0x505050);
                        else if (background == 1)
                            XSetWindowBackgroundPixmap(dpy, to, tile);
                        else if (background == 2)
                            XSetWindowBackgroundPixmap(dpy, to, None);
                        else if (background == 3)
                            XSetWindowBackgroundPixmap(dpy, to, ParentRelative);
                        if (source == 2 && background)
                            continue;
                        Drawable dest = source == 2       ? from
                                        : background == 4 ? target
                                                          : to;
                        Drawable src = source == 1 ? plain : from;
                        for (size_t a = 0; a < sizeof(areas) / sizeof(areas[0]);
                             a++) {
                            GC gc = XCreateGC(dpy, dest, 0, NULL);
                            XSetSubwindowMode(
                                dpy, gc,
                                mode ? IncludeInferiors : ClipByChildren);
                            XSetGraphicsExposures(dpy, gc, exposures);
                            XSetForeground(dpy, gc, 0x0000ff);
                            XSetBackground(dpy, gc, 0x00ff00);
                            fill(from, SRC);
                            fill(child, CHILD);
                            fill(sibling, SIBLING);
                            if (dest != from)
                                fill(dest, OLD);
                            XSync(dpy, True);
                            printf("%s %s exposures %d from %s, %s, area %d\n",
                                   plane ? "plane" : "area",
                                   mode ? "inferiors" : "clip", exposures,
                                   sources[source], backgrounds[background],
                                   (int) a);
                            if (plane)
                                XCopyPlane(dpy, src, dest, gc, areas[a].sx,
                                           areas[a].sy, (unsigned) areas[a].w,
                                           (unsigned) areas[a].h, areas[a].dx,
                                           areas[a].dy, 0x100000);
                            else
                                XCopyArea(dpy, src, dest, gc, areas[a].sx,
                                          areas[a].sy, (unsigned) areas[a].w,
                                          (unsigned) areas[a].h, areas[a].dx,
                                          areas[a].dy);
                            report(dest);
                            XFreeGC(dpy, gc);
                        }
                    }
    /* A destination under a GC clip, or with a mapped child of its own. */
    Window cover = XCreateSimpleWindow(dpy, to, 5, 3, 7, 4, 0, 0, CHILD);
    XSetWindowBackground(dpy, to, 0x505050);
    for (int covered = 0; covered < 2; covered++) {
        if (covered)
            waitExposed(cover);
        for (int mode = 0; mode < 2; mode++) {
            for (int plane = 0; plane < 2; plane++) {
                for (int function = 0; function < 2; function++) {
                    GC gc = XCreateGC(dpy, to, 0, NULL);
                    XSetSubwindowMode(dpy, gc,
                                      mode ? IncludeInferiors : ClipByChildren);
                    XSetForeground(dpy, gc, 0x0000ff);
                    XSetBackground(dpy, gc, 0x00ff00);
                    XSetFunction(dpy, gc, function ? GXor : GXcopy);
                    if (!covered) {
                        XRectangle clips[] = {{2, 0, 8, 9}, {12, 5, 9, 6}};
                        XSetClipRectangles(dpy, gc, 0, 0, clips, 2, Unsorted);
                    }
                    fill(from, SRC);
                    fill(child, CHILD);
                    fill(to, function ? 0 : OLD);
                    if (covered)
                        fill(cover, CHILD);
                    XSync(dpy, True);
                    printf(
                        "destination covered %d mode %d plane %d function "
                        "%d, area 0\n",
                        covered, mode, plane, function);
                    if (plane)
                        XCopyPlane(dpy, from, to, gc, 4, 1, 24, 12, 1, 1,
                                   0x100000);
                    else
                        XCopyArea(dpy, from, to, gc, 4, 1, 24, 12, 1, 1);
                    report(to);
                    XFreeGC(dpy, gc);
                }
            }
        }
    }
    shapedAncestors(top, target);
    movedUnderShape(top);
    XCloseDisplay(dpy);
    return 0;
}
