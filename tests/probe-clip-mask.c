/*
 * Drawing under a bitmap clip mask, and copying clips between GCs, compared
 * line by line with system Xlib under Xvfb.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <string.h>

enum { W = 24, H = 14, MASK_W = 16, MASK_H = 10 };

static Display *dpy;
static int lastError;

static int recordError(Display *display, XErrorEvent *event)
{
    (void) display;
    lastError = event->error_code;
    return 0;
}

static Bool inMask(int x, int y)
{
    return x >= 0 && y >= 0 && x < MASK_W && y < MASK_H &&
           ((x / 3 + y / 2) % 2 || y == 5) && !(x > 9 && y > 6);
}

static Pixmap makeMask(void)
{
    Pixmap mask = XCreatePixmap(dpy, DefaultRootWindow(dpy), MASK_W, MASK_H, 1);
    GC gc = XCreateGC(dpy, mask, 0, NULL);
    XSetForeground(dpy, gc, 0);
    XFillRectangle(dpy, mask, gc, 0, 0, MASK_W, MASK_H);
    XSetForeground(dpy, gc, 1);
    for (int y = 0; y < MASK_H; y++)
        for (int x = 0; x < MASK_W; x++)
            if (inMask(x, y))
                XDrawPoint(dpy, mask, gc, x, y);
    XFreeGC(dpy, gc);
    return mask;
}

static void clear(Drawable d)
{
    GC gc = XCreateGC(dpy, d, 0, NULL);
    XSetForeground(dpy, gc, 0x404040);
    XFillRectangle(dpy, d, gc, 0, 0, W, H);
    XFreeGC(dpy, gc);
}

static void report(const char *name, int step, Drawable d)
{
    XSync(dpy, False);
    printf("%s, step %d, error %d\n", name, step, lastError);
    lastError = 0;
    XEvent event;
    while (XPending(dpy)) {
        XNextEvent(dpy, &event);
        if (event.type == NoExpose)
            puts("  none");
        if (event.type == GraphicsExpose)
            printf("  graphics %d %d %d %d\n", event.xgraphicsexpose.x,
                   event.xgraphicsexpose.y, event.xgraphicsexpose.width,
                   event.xgraphicsexpose.height);
    }
    XImage *image = XGetImage(dpy, d, 0, 0, W, H, AllPlanes, ZPixmap);
    for (int y = 0; y < H; y++) {
        printf("  ");
        for (int x = 0; x < W; x++) {
            unsigned long pixel = XGetPixel(image, x, y) & 0xffffff;
            putchar(pixel == 0x404040   ? '.'
                    : pixel == 0x101010 ? 's'
                    : pixel == 0x202020 ? 'f'
                    : pixel == 0x505050 ? 'b'
                                        : '?');
        }
        putchar('\n');
    }
    XDestroyImage(image);
}

static void draw(const char *name, Drawable d, Pixmap source, GC gc)
{
    XSetForeground(dpy, gc, 0x202020);
    XSetBackground(dpy, gc, 0x101010);
    XGCValues values;
    XGetGCValues(dpy, gc, GCClipXOrigin | GCClipYOrigin, &values);
    for (int step = 0; step < 7; step++) {
        /* For the part a copy's source lacks, the X server clips to the mask
         * without its origin, and so paints outside the clip. Not a model.
         */
        if (step == 4 && (values.clip_x_origin || values.clip_y_origin))
            continue;
        clear(d);
        XSync(dpy, True);
        switch (step) {
        case 0:
            XFillRectangle(dpy, d, gc, 0, 0, W, H);
            break;
        case 1:
            XDrawLine(dpy, d, gc, 0, 0, W - 1, H - 1);
            XDrawRectangle(dpy, d, gc, 2, 2, 15, 8);
            break;
        case 2:
            XFillArc(dpy, d, gc, 1, 1, 20, 12, 0, 360 * 64);
            break;
        case 3:
            XCopyArea(dpy, source, d, gc, 0, 0, W, H, 0, 0);
            break;
        case 4:
            XCopyArea(dpy, source, d, gc, 8, 3, W, H, 0, 0);
            break;
        case 5:
            XCopyPlane(dpy, source, d, gc, 0, 0, W, H, 0, 0, 0x10);
            break;
        case 6:
            XSetFunction(dpy, gc, GXnoop);
            XFillRectangle(dpy, d, gc, 0, 0, W, H);
            XSetFunction(dpy, gc, GXcopy);
            break;
        }
        report(name, step, d);
    }
    /* Fonts differ between libraries, so only look where text must not be. */
    clear(d);
    XDrawString(dpy, d, gc, 0, 11, "MMMMMM", 6);
    XImage *image = XGetImage(dpy, d, 0, 0, W, H, AllPlanes, ZPixmap);
    int strays = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            strays +=
                (XGetPixel(image, x, y) & 0xffffff) != 0x404040 &&
                !inMask(x - values.clip_x_origin, y - values.clip_y_origin);
    XDestroyImage(image);
    if (!strstr(name, "rectangles") && !strstr(name, "no clip"))
        printf("%s, stray text pixels %d\n", name, strays);
}

/* Lines, arcs and text, by kind. */
static void drawShape(Drawable d, GC gc, int shape)
{
    XPoint zigzag[] = {{0, 1}, {20, 8}, {3, 12}, {23, 0}, {9, 13}};
    XPoint loop[] = {{2, 1}, {21, 5}, {8, 12}, {2, 1}};
    XSegment segments[] = {{0, 0, 23, 5},
                           {23, 1, 0, 12},
                           {3, 13, 9, 0},
                           {12, 0, 17, 13},
                           {4, 4, 4, 4}};
    int style = shape % 3;
    XSetLineAttributes(dpy, gc, 0,
                       style == 1   ? LineOnOffDash
                       : style == 2 ? LineDoubleDash
                                    : LineSolid,
                       CapButt, JoinMiter);
    if (shape < 3) {
        XDrawSegments(dpy, d, gc, segments, 5);
    } else if (shape < 6) {
        XDrawLines(dpy, d, gc, zigzag, 5, CoordModeOrigin);
        XDrawLines(dpy, d, gc, loop, 4, CoordModeOrigin);
    } else if (shape < 9) {
        XDrawLine(dpy, d, gc, 1, 13, 22, 2);
        XDrawRectangle(dpy, d, gc, 3, 2, 15, 9);
    } else if (shape == 9) {
        XDrawArc(dpy, d, gc, 1, 1, 21, 11, 30 * 64, 290 * 64);
        XDrawArc(dpy, d, gc, 4, 2, 9, 9, 0, 360 * 64);
    } else {
        XDrawString(dpy, d, gc, 0, 11, "Wxgj", 4);
    }
}

/* A clip may only hide pixels. Two libraries can disagree on a font or a curve,
 * so this compares each with its own unclipped drawing.
 */
static void drawShapes(Drawable d, Bool xor)
{
    static const char *const fonts[] = {"fixed", "9x15"};
    Pixmap mask = makeMask();
    GC gc = XCreateGC(dpy, d, 0, NULL);
    XSetForeground(dpy, gc, xor? 0x606060 : 0x202020);
    XSetBackground(dpy, gc, xor? 0x505050 : 0x101010);
    XSetFunction(dpy, gc, xor? GXxor : GXcopy);
    char dashes[] = {3, 2};
    XSetDashes(dpy, gc, 1, dashes, 2);
    for (int shape = 0; shape < 12; shape++) {
        Font font = 0;
        if (shape >= 10) {
            font = XLoadFont(dpy, fonts[shape - 10]);
            XSetFont(dpy, gc, font);
        }
        clear(d);
        drawShape(d, gc, shape < 10 ? shape : 10);
        if (shape < 9)
            report("whole shape", shape, d);
        XImage *whole = XGetImage(dpy, d, 0, 0, W, H, AllPlanes, ZPixmap);
        clear(d);
        XSetClipMask(dpy, gc, mask);
        drawShape(d, gc, shape < 10 ? shape : 10);
        XSetClipMask(dpy, gc, None);
        XImage *part = XGetImage(dpy, d, 0, 0, W, H, AllPlanes, ZPixmap);
        int wrong = 0;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                wrong += (XGetPixel(part, x, y) & 0xffffff) !=
                         (inMask(x, y) ? XGetPixel(whole, x, y) & 0xffffff
                                       : 0x404040);
        XDestroyImage(whole);
        XDestroyImage(part);
        printf("shape %d xor %d, pixels moved by the clip %d\n", shape, xor,
               wrong);
        if (shape < 9)
            report("shape", shape, d);
        if (font)
            XUnloadFont(dpy, font);
    }
    XFreeGC(dpy, gc);
    XFreePixmap(dpy, mask);
}

int main(void)
{
    dpy = XOpenDisplay(NULL);
    if (!dpy)
        return 1;
    XSetErrorHandler(recordError);
    Window root = DefaultRootWindow(dpy);
    unsigned depth = (unsigned) DefaultDepth(dpy, DefaultScreen(dpy));
    Window window = XCreateSimpleWindow(dpy, root, 0, 0, W, H, 0, 0, 0x505050);
    XEvent event;
    XSelectInput(dpy, window, ExposureMask);
    XMapWindow(dpy, window);
    XWindowEvent(dpy, window, ExposureMask, &event);
    Pixmap source = XCreatePixmap(dpy, root, W, H, depth);
    GC plain = XCreateGC(dpy, source, 0, NULL);
    XSetForeground(dpy, plain, 0x101010);
    XFillRectangle(dpy, source, plain, 0, 0, W, H);
    Pixmap target = XCreatePixmap(dpy, root, W, H, depth);

    for (int kind = 0; kind < 2; kind++) {
        Drawable d = kind ? target : window;
        drawShapes(d, False);
        drawShapes(d, True);
        Pixmap mask = makeMask();
        GC gc = XCreateGC(dpy, d, 0, NULL);
        XSetClipMask(dpy, gc, mask);
        draw("set", d, source, gc);
        XSetClipOrigin(dpy, gc, 5, -2);
        draw("origin", d, source, gc);

        /* The mask counts as it was when set. */
        GC bits = XCreateGC(dpy, mask, 0, NULL);
        XSetForeground(dpy, bits, 0);
        XFillRectangle(dpy, mask, bits, 0, 0, MASK_W, MASK_H);
        XFreeGC(dpy, bits);
        draw("bitmap cleared", d, source, gc);
        XFreePixmap(dpy, mask);
        draw("bitmap freed", d, source, gc);

        GC copy = XCreateGC(dpy, d, 0, NULL);
        XCopyGC(dpy, gc, GCClipMask, copy);
        draw("copied mask", d, source, copy);
        XCopyGC(dpy, gc, GCClipXOrigin | GCClipYOrigin, copy);
        draw("copied origin", d, source, copy);
        XRectangle rects[] = {{1, 1, 6, 5}, {9, 4, 8, 7}};
        XSetClipRectangles(dpy, gc, 2, 1, rects, 2, Unsorted);
        XCopyGC(dpy, gc, GCClipMask | GCClipXOrigin | GCClipYOrigin, copy);
        draw("copied rectangles", d, source, copy);
        XSetClipRectangles(dpy, gc, 0, 0, rects, 0, Unsorted);
        XCopyGC(dpy, gc, GCClipMask, copy);
        draw("copied empty rectangles", d, source, copy);
        XSetClipMask(dpy, gc, None);
        XCopyGC(dpy, gc, GCClipMask, copy);
        draw("copied no clip", d, source, copy);

        /* An empty clip hides everything, drawn on a GC of its own. */
        GC hidden = XCreateGC(dpy, d, 0, NULL);
        XSetClipRectangles(dpy, hidden, 0, 0, rects, 0, Unsorted);
        draw("empty clip", d, source, hidden);
        XFreeGC(dpy, hidden);

        /* A copy keeps its own clip when the source and its mask are gone, and
         * moving its origin moves that clip.
         */
        Pixmap shortLived = makeMask();
        GC original = XCreateGC(dpy, d, 0, NULL);
        XSetClipMask(dpy, original, shortLived);
        GC kept = XCreateGC(dpy, d, 0, NULL);
        XCopyGC(dpy, original, GCClipMask, kept);
        XFreeGC(dpy, original);
        XFreePixmap(dpy, shortLived);
        draw("copy after source freed", d, source, kept);
        XSetClipOrigin(dpy, kept, 4, 1);
        draw("copy origin moved after source freed", d, source, kept);
        XSetClipOrigin(dpy, kept, -3, 2);
        draw("copy origin moved again", d, source, kept);
        XFreeGC(dpy, kept);

        mask = makeMask();
        XGCValues values = {.clip_mask = mask, .clip_x_origin = 3};
        GC made = XCreateGC(dpy, d, GCClipMask | GCClipXOrigin, &values);
        draw("created", d, source, made);
        values.clip_x_origin = 1;
        XChangeGC(dpy, gc, GCClipMask | GCClipXOrigin, &values);
        draw("changed", d, source, gc);
        /* A mask must have depth 1; the old clip stays. */
        XSetClipMask(dpy, gc, source);
        draw("deep", d, source, gc);
        XFreePixmap(dpy, mask);
        XFreeGC(dpy, made);
        XFreeGC(dpy, copy);
        XFreeGC(dpy, gc);
    }
    XCloseDisplay(dpy);
    return 0;
}
