/*
 * Drawing cases compared line by line with system Xlib under Xvfb. Fonts differ
 * between the two libraries, so the text cases print relations between requests
 * (each glyph pixel must hold the expected value) instead of glyph shapes.
 * Every other case prints pixels.
 *
 * Left out because the library differs on purpose:
 * - opaque GXcopy text on true-color drawables is anti-aliased;
 * - Xorg paints some pixels of a zero-width flattened arc, and one corner of a
 *   zero-width rectangle, twice, which shows under GXxor, though the protocol
 *   draws each pixel once;
 * - Xorg drops the leftmost pixel of a round cap whose edge falls exactly on a
 *   pixel (an even line width or an odd arc size), which the protocol counts
 *   as inside;
 * - dashes on a flattened arc can start or end a pixel away from Xorg's.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 40, H = 20 };

static Display *dpy;
static Window root;
static int errorCode;

static int recordError(Display *display, XErrorEvent *event)
{
    (void) display;
    errorCode = event->error_code;
    return 0;
}

static unsigned long planesOf(int depth)
{
    return depth == 32 ? 0xfffffffful : (1ul << depth) - 1;
}

static void check(const char *name)
{
    XSync(dpy, False);
    if (errorCode)
        printf("%s: error %d\n", name, errorCode);
    errorCode = 0;
}

static void dump(const char *name, Drawable d, int w, int h)
{
    check(name);
    XImage *image = XGetImage(dpy, d, 0, 0, w, h, AllPlanes, ZPixmap);
    check(name);
    printf("%s:\n", name);
    if (!image) {
        puts("no image");
        return;
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w;) {
            unsigned long pixel = XGetPixel(image, x, y);
            int run = x + 1;
            while (run < w && XGetPixel(image, run, y) == pixel)
                run++;
            printf("%s%dx%lx", x ? " " : "", run - x, pixel);
            x = run;
        }
        putchar('\n');
    }
    XDestroyImage(image);
}

static void clear(Drawable d, GC gc, unsigned long pixel, int w, int h)
{
    XGCValues saved;
    unsigned long mask =
        GCFunction | GCPlaneMask | GCForeground | GCFillStyle | GCSubwindowMode;
    XGetGCValues(dpy, gc, mask, &saved);
    XGCValues plain = {.function = GXcopy,
                       .plane_mask = AllPlanes,
                       .foreground = pixel,
                       .fill_style = FillSolid,
                       .subwindow_mode = IncludeInferiors};
    XChangeGC(dpy, gc, mask, &plain);
    XFillRectangle(dpy, d, gc, 0, 0, w, h);
    XChangeGC(dpy, gc, mask, &saved);
}

/* Text */

static unsigned long rop(int function, unsigned long s, unsigned long d)
{
    switch (function) {
    case GXclear:
        return 0;
    case GXand:
        return s & d;
    case GXandReverse:
        return s & ~d;
    case GXcopy:
        return s;
    case GXandInverted:
        return ~s & d;
    case GXnoop:
        return d;
    case GXxor:
        return s ^ d;
    case GXor:
        return s | d;
    case GXnor:
        return ~(s | d);
    case GXequiv:
        return ~(s ^ d);
    case GXinvert:
        return ~d;
    case GXorReverse:
        return s | ~d;
    case GXcopyInverted:
        return ~s;
    case GXorInverted:
        return ~s | d;
    case GXnand:
        return ~(s & d);
    default:
        return ~0ul;
    }
}

static unsigned long masked(int function,
                            unsigned long mask,
                            int depth,
                            unsigned long s,
                            unsigned long d)
{
    unsigned long planes = planesOf(depth);
    mask &= planes;
    return ((rop(function, s, d) & mask) | (d & ~mask)) & planes;
}

typedef enum { TEXT_POLY, TEXT_POLY16, TEXT_IMAGE, TEXT_ITEMS } TextCall;

static void drawText(Drawable d, GC gc, TextCall call)
{
    XChar2b wide[] = {{0, 'H'}, {0, 'g'}};
    XTextItem item = {"Hg", 2, 0, None};
    switch (call) {
    case TEXT_POLY:
        XDrawString(dpy, d, gc, 4, 14, "Hg", 2);
        break;
    case TEXT_POLY16:
        XDrawString16(dpy, d, gc, 4, 14, wide, 2);
        break;
    case TEXT_IMAGE:
        XDrawImageString(dpy, d, gc, 4, 14, "Hg", 2);
        break;
    case TEXT_ITEMS:
        XDrawText(dpy, d, gc, 4, 14, &item, 1);
        break;
    }
}

static void textCase(int depth,
                     TextCall call,
                     int function,
                     unsigned long mask,
                     int style)
{
    const unsigned long planes = planesOf(depth);
    const unsigned long under = 0x5a3c9669ul & planes;
    const unsigned long fg = depth == 1 ? 1 : 0xc3f00f35ul & planes;
    const unsigned long bg = depth == 1 ? 0 : 0x81182442ul & planes;
    Pixmap p = XCreatePixmap(dpy, root, W, H, depth);
    Pixmap tile = XCreatePixmap(dpy, root, 2, 1, depth);
    Pixmap stipple = XCreateBitmapFromData(dpy, root, "\1", 2, 1);
    GC gc = XCreateGC(dpy, p, 0, NULL);
    XSetForeground(dpy, gc, fg);
    XSetBackground(dpy, gc, bg);
    clear(tile, gc, 0x11223344ul & planes, 1, 1);
    XSetTile(dpy, gc, tile);
    XSetStipple(dpy, gc, stipple);
    clear(p, gc, under, W, H);
    /* Copying opaque text on a clear pixmap gives the glyph mask. */
    Pixmap shape = XCreatePixmap(dpy, root, W, H, 1);
    GC shapeGc = XCreateGC(dpy, shape, 0, NULL);
    clear(shape, shapeGc, 0, W, H);
    XSetForeground(dpy, shapeGc, 1);
    drawText(shape, shapeGc, TEXT_POLY);
    XSetFunction(dpy, gc, function);
    XSetPlaneMask(dpy, gc, mask);
    XSetFillStyle(dpy, gc, style);
    drawText(p, gc, call);
    char name[96];
    snprintf(name, sizeof(name),
             "text depth %d call %d fn %d mask %lx style %d", depth, call,
             function, mask, style);
    check(name);
    XImage *glyph = XGetImage(dpy, shape, 0, 0, W, H, 1, ZPixmap);
    XImage *image = XGetImage(dpy, p, 0, 0, W, H, AllPlanes, ZPixmap);
    Bool antialiased =
        depth == 24 && mask == AllPlanes &&
        (call == TEXT_IMAGE || (function == GXcopy && style == FillSolid));
    int ink = 0, badInk = 0, badOutside = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            unsigned long got = XGetPixel(image, x, y);
            unsigned long want = under;
            if (XGetPixel(glyph, x, y) & 1) {
                ink++;
                Bool set = !(x & 1);
                unsigned long source = fg;
                if (call == TEXT_IMAGE)
                    want = masked(GXcopy, mask, depth, fg, under);
                else if (style == FillStippled && !set)
                    want = under;
                else {
                    if (style == FillOpaqueStippled)
                        source = set ? fg : bg;
                    want = masked(function, mask, depth, source, under);
                }
                badInk +=
                    style == FillTiled && call != TEXT_IMAGE ? 0 : got != want;
            } else if (call == TEXT_IMAGE) {
                badOutside += got != under &&
                              got != masked(GXcopy, mask, depth, bg, under);
            } else {
                badOutside += got != under;
            }
        }
    }
    if (antialiased)
        badInk = badOutside = 0;
    printf("%s: ink %d bad %d outside %d\n", name, ink > 0, badInk > 0,
           badOutside > 0);
    XDestroyImage(image);
    XDestroyImage(glyph);
    XFreeGC(dpy, shapeGc);
    XFreeGC(dpy, gc);
    XFreePixmap(dpy, shape);
    XFreePixmap(dpy, stipple);
    XFreePixmap(dpy, tile);
    XFreePixmap(dpy, p);
}

static void textCases(void)
{
    const int depths[] = {24, 32, 16, 1};
    for (int i = 0; i < 4; i++) {
        for (int function = 0; function < 16; function++)
            textCase(depths[i], TEXT_POLY, function, AllPlanes, FillSolid);
        for (int call = 0; call < 4; call++) {
            textCase(depths[i], call, GXcopy, 0x00ff00fful, FillSolid);
            textCase(depths[i], call, GXxor, 0x0f0ff00ful, FillSolid);
            textCase(depths[i], call, GXcopy, AllPlanes, FillStippled);
            textCase(depths[i], call, GXcopy, AllPlanes, FillOpaqueStippled);
            textCase(depths[i], call, GXxor, AllPlanes, FillOpaqueStippled);
        }
    }
}

/* XPutImage */

static void putImageCases(void)
{
    const int depths[] = {24, 32, 16, 1};
    const int formats[] = {ZPixmap, XYPixmap, XYBitmap};
    for (int i = 0; i < 4; i++) {
        int depth = depths[i];
        Pixmap p = XCreatePixmap(dpy, root, 10, 5, depth);
        GC gc = XCreateGC(dpy, p, 0, NULL);
        unsigned long planes = planesOf(depth);
        XSetForeground(dpy, gc, 0xc3f00f35ul & planes);
        XSetBackground(dpy, gc, 0x00182442ul & planes);
        for (int f = 0; f < 3; f++) {
            if (formats[f] == XYPixmap && depth == 1)
                continue;
            int imageDepth = formats[f] == XYBitmap ? 1 : depth;
            char *data = calloc(1, 4 * 4 * 3 * 32);
            XImage *image =
                XCreateImage(dpy, DefaultVisual(dpy, DefaultScreen(dpy)),
                             imageDepth, formats[f], 0, data, 4, 3, 32, 0);
            for (int y = 0; y < 3; y++)
                for (int x = 0; x < 4; x++)
                    XPutPixel(image, x, y,
                              imageDepth == 1
                                  ? (unsigned) (x ^ y) & 1
                                  : (0x00123457ul * (unsigned) (x + 1) +
                                     0x13000000ul * (unsigned) y) &
                                        planes);
            const struct {
                int function;
                unsigned long mask;
                int clipped;
            } runs[] = {{GXcopy, AllPlanes, 0},     {GXxor, AllPlanes, 0},
                        {GXinvert, AllPlanes, 0},   {GXclear, AllPlanes, 0},
                        {GXset, AllPlanes, 0},      {GXnoop, AllPlanes, 0},
                        {GXcopy, 0x0f0ff00ful, 0},  {GXand, 0x00ff00f1ul, 1},
                        {GXcopyInverted, 0x1ul, 1}, {GXcopy, 0, 0}};
            for (size_t r = 0; r < sizeof(runs) / sizeof(runs[0]); r++) {
                clear(p, gc, 0x5a3c9669ul & planes, 10, 5);
                XSetFunction(dpy, gc, runs[r].function);
                XSetPlaneMask(dpy, gc, runs[r].mask);
                XRectangle clip = {3, 1, 2, 2};
                if (runs[r].clipped)
                    XSetClipRectangles(dpy, gc, 0, 0, &clip, 1, Unsorted);
                XPutImage(dpy, p, gc, image, 0, 0, 2, 1, 4, 3);
                XSetClipMask(dpy, gc, None);
                char name[96];
                snprintf(name, sizeof(name),
                         "put depth %d format %d fn %d mask %lx", depth,
                         formats[f], runs[r].function, runs[r].mask);
                dump(name, p, 10, 5);
            }
            XDestroyImage(image);
        }
        XFreeGC(dpy, gc);
        XFreePixmap(dpy, p);
    }
}

/* Depth 16 and depth-32 alpha */

static void depthCases(void)
{
    const int depths[] = {16, 32};
    for (int i = 0; i < 2; i++) {
        int depth = depths[i];
        char name[64];
        Pixmap p = XCreatePixmap(dpy, root, 24, 6, depth);
        Pixmap q = XCreatePixmap(dpy, root, 24, 6, depth);
        Pixmap tile = XCreatePixmap(dpy, root, 2, 2, depth);
        Pixmap stipple = XCreateBitmapFromData(dpy, root, "\1\2", 2, 2);
        GC gc = XCreateGC(dpy, p, 0, NULL);
        clear(p, gc, 0x00000000ul, 24, 6);
        XSetForeground(dpy, gc, 0x00abcdeful);
        XSetBackground(dpy, gc, 0x00000000ul);
        XFillRectangle(dpy, p, gc, 0, 0, 3, 2);
        XDrawPoint(dpy, p, gc, 4, 0);
        XDrawLine(dpy, p, gc, 6, 0, 9, 1);
        XDrawRectangle(dpy, p, gc, 11, 0, 3, 3);
        XPoint pts[] = {{16, 0}, {22, 0}, {16, 5}};
        XFillPolygon(dpy, p, gc, pts, 3, Convex, CoordModeOrigin);
        XSetLineAttributes(dpy, gc, 2, LineSolid, CapButt, JoinMiter);
        XDrawLine(dpy, p, gc, 0, 5, 9, 5);
        snprintf(name, sizeof(name), "depth %d solid", depth);
        dump(name, p, 24, 6);

        clear(tile, gc, 0xfeabcdul, 2, 2);
        clear(tile, gc, 0x00000000ul, 1, 1);
        XSetTile(dpy, gc, tile);
        XSetStipple(dpy, gc, stipple);
        for (int style = FillTiled; style <= FillOpaqueStippled; style++) {
            clear(p, gc, 0x77665544ul, 24, 6);
            XSetFillStyle(dpy, gc, style);
            XFillRectangle(dpy, p, gc, 1, 1, 6, 4);
            XSetFunction(dpy, gc, GXxor);
            XFillRectangle(dpy, p, gc, 9, 1, 6, 4);
            XSetFunction(dpy, gc, GXcopy);
            snprintf(name, sizeof(name), "depth %d style %d", depth, style);
            dump(name, p, 24, 6);
        }
        XSetFillStyle(dpy, gc, FillSolid);
        clear(q, gc, 0x12345678ul, 24, 6);
        XCopyArea(dpy, p, q, gc, 0, 0, 12, 6, 6, 1);
        XSetPlaneMask(dpy, gc, 0xffff00f0ul);
        XFillRectangle(dpy, q, gc, 0, 0, 3, 3);
        XSetPlaneMask(dpy, gc, 0xffff0000ul);
        XFillRectangle(dpy, q, gc, 0, 3, 3, 3);
        XSetPlaneMask(dpy, gc, 0x0000fffful);
        XFillRectangle(dpy, q, gc, 3, 0, 3, 6);
        XSetPlaneMask(dpy, gc, AllPlanes);
        snprintf(name, sizeof(name), "depth %d copy", depth);
        dump(name, q, 24, 6);
        for (unsigned bit = 0; bit < (unsigned) depth; bit += 3) {
            clear(q, gc, 0x12345678ul, 24, 6);
            XSetForeground(dpy, gc, 0xabcdul);
            XSetBackground(dpy, gc, 0x1234ul);
            XCopyPlane(dpy, p, q, gc, 0, 0, 12, 6, 6, 1, 1ul << bit);
            snprintf(name, sizeof(name), "depth %d plane %u", depth, bit);
            dump(name, q, 24, 6);
        }
        XImage *image = XGetImage(dpy, p, 0, 0, 24, 6, 0xff0ul, XYPixmap);
        if (image) {
            printf("depth %d XYPixmap depth %d", depth, image->depth);
            for (int x = 0; x < 24; x++)
                printf(" %lx", XGetPixel(image, x, 2));
            putchar('\n');
            XDestroyImage(image);
        }
        check("XYPixmap");
        Pixmap fromData = XCreatePixmapFromBitmapData(
            dpy, root, "\5\2", 3, 2, 0x00abcdeful, 0x00123456ul, depth);
        snprintf(name, sizeof(name), "depth %d bitmap data", depth);
        dump(name, fromData, 3, 2);
        XFreePixmap(dpy, fromData);
        XFreeGC(dpy, gc);
        XFreePixmap(dpy, stipple);
        XFreePixmap(dpy, tile);
        XFreePixmap(dpy, q);
        XFreePixmap(dpy, p);
    }
}

/* Degenerate arcs */

static void arcCases(void)
{
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    Pixmap p = XCreatePixmap(dpy, root, W, H, depth);
    GC gc = XCreateGC(dpy, p, 0, NULL);
    const struct {
        int w, h;
    } sizes[] = {{0, 0}, {12, 0}, {0, 12}, {13, 0}, {0, 13}, {1, 0}, {0, 1}};
    const struct {
        int start, sweep;
    } angles[] = {{0, 360},  {0, 90},   {45, 90},   {90, 180}, {180, 180},
                  {200, 30}, {30, -75}, {270, 180}, {10, 0}};
    const int widths[] = {0, 1, 4, 5};
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++)
        for (size_t a = 0; a < sizeof(angles) / sizeof(angles[0]); a++)
            for (int l = 0; l < 4; l++)
                for (int xorDraw = 0; xorDraw < (widths[l] ? 2 : 1);
                     xorDraw++) {
                    clear(p, gc, 0x203040, W, H);
                    XSetForeground(dpy, gc, 0xabcdef);
                    int cap = (int) (a % 3) + CapButt;
                    if (cap == CapRound && widths[l] &&
                        (widths[l] % 2 == 0 || (sizes[s].w + sizes[s].h) % 2))
                        continue;
                    XSetLineAttributes(dpy, gc, widths[l], LineSolid, cap,
                                       JoinMiter);
                    XSetFunction(dpy, gc, xorDraw ? GXxor : GXcopy);
                    XDrawArc(dpy, p, gc, 10, 4, sizes[s].w, sizes[s].h,
                             angles[a].start * 64, angles[a].sweep * 64);
                    char name[96];
                    snprintf(name, sizeof(name),
                             "arc %dx%d angles %d %d width %d cap %d xor %d",
                             sizes[s].w, sizes[s].h, angles[a].start,
                             angles[a].sweep, widths[l], cap, xorDraw);
                    dump(name, p, W, H);
                }
    XFreeGC(dpy, gc);
    XFreePixmap(dpy, p);
}

/* Window depth */

static void windowDepthCases(void)
{
    Window parent =
        XCreateSimpleWindow(dpy, root, 0, 0, 30, 30, 0, 0, 0x102030);
    Window child = XCreateWindow(dpy, parent, 0, 0, 10, 10, 0, CopyFromParent,
                                 InputOutput, CopyFromParent, 0, NULL);
    Window input = XCreateWindow(dpy, parent, 0, 0, 10, 10, 0, 0, InputOnly,
                                 CopyFromParent, 0, NULL);
    XWindowAttributes attributes;
    XGetWindowAttributes(dpy, child, &attributes);
    printf("child depth %d\n", attributes.depth);
    XGetWindowAttributes(dpy, input, &attributes);
    printf("input-only depth %d\n", attributes.depth);
    Window r;
    int x, y;
    unsigned int w, h, border, depth;
    XGetGeometry(dpy, child, &r, &x, &y, &w, &h, &border, &depth);
    printf("child geometry depth %u\n", depth);
    XDestroyWindow(dpy, parent);
    check("window depth");
}

/* Large stipple */

static void largeStippleCases(void)
{
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    const struct {
        int w, h;
    } sizes[] = {{5000, 3}, {3, 5000}};
    for (int s = 0; s < 2; s++) {
        Pixmap p = XCreatePixmap(dpy, root, W, H, depth);
        Pixmap stipple = XCreatePixmap(dpy, root, sizes[s].w, sizes[s].h, 1);
        GC bits = XCreateGC(dpy, stipple, 0, NULL);
        clear(stipple, bits, 0, sizes[s].w, sizes[s].h);
        XSetForeground(dpy, bits, 1);
        for (int i = 0; i < 3; i++)
            XFillRectangle(dpy, stipple, bits, i * 2 % sizes[s].w,
                           i % sizes[s].h, 1, 1);
        for (int i = 0; i < 40; i += 3)
            XDrawPoint(dpy, stipple, bits, sizes[s].w > 40 ? i : i % 3,
                       sizes[s].h > 40 ? i : i % 3);
        GC gc = XCreateGC(dpy, p, 0, NULL);
        XSetForeground(dpy, gc, 0xabcdef);
        XSetBackground(dpy, gc, 0x654321);
        XSetStipple(dpy, gc, stipple);
        for (int style = FillStippled; style <= FillOpaqueStippled; style++)
            for (int xorDraw = 0; xorDraw < 2; xorDraw++) {
                clear(p, gc, 0x203040, W, H);
                XSetFillStyle(dpy, gc, style);
                XSetFunction(dpy, gc, xorDraw ? GXxor : GXcopy);
                XFillRectangle(dpy, p, gc, 1, 1, 10, 8);
                XFillArc(dpy, p, gc, 12, 1, 10, 10, 0, 360 * 64);
                XPoint pts[] = {{24, 1}, {36, 1}, {30, 14}};
                XFillPolygon(dpy, p, gc, pts, 3, Convex, CoordModeOrigin);
                char name[64];
                snprintf(name, sizeof(name), "stipple %dx%d style %d xor %d",
                         sizes[s].w, sizes[s].h, style, xorDraw);
                dump(name, p, W, H);
            }
        XFreeGC(dpy, gc);
        XFreeGC(dpy, bits);
        XFreePixmap(dpy, stipple);
        XFreePixmap(dpy, p);
    }
}

/* ClipByChildren */

static void childClipCases(void)
{
    XSetWindowAttributes attributes = {.background_pixel = 0x203040,
                                       .override_redirect = True};
    unsigned long mask = CWBackPixel | CWOverrideRedirect;
    Window parent =
        XCreateWindow(dpy, root, 0, 0, W, H, 0, CopyFromParent, InputOutput,
                      CopyFromParent, mask, &attributes);
    Window child =
        XCreateSimpleWindow(dpy, parent, 10, 5, 12, 8, 0, 0, 0x00ff00);
    Window hidden =
        XCreateSimpleWindow(dpy, parent, 26, 5, 6, 6, 0, 0, 0xff0000);
    XSelectInput(dpy, parent, ExposureMask);
    XSelectInput(dpy, child, ExposureMask);
    XMapWindow(dpy, child);
    XMapWindow(dpy, parent);
    XSync(dpy, False);
    XEvent event;
    do
        XWindowEvent(dpy, parent, ExposureMask, &event);
    while (event.xexpose.count);
    GC gc = XCreateGC(dpy, parent, 0, NULL);
    XSetGraphicsExposures(dpy, gc, False);
    char *data = malloc(W * H * 4);
    XImage *image = XCreateImage(dpy, DefaultVisual(dpy, DefaultScreen(dpy)),
                                 24, ZPixmap, 0, data, W, H, 32, 0);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            XPutPixel(image, x, y, 0x998877);
    Pixmap bitmap = XCreatePixmap(dpy, root, W, H, 1);
    GC bitGc = XCreateGC(dpy, bitmap, 0, NULL);
    clear(bitmap, bitGc, 1, W, H);
    for (int mode = ClipByChildren; mode <= IncludeInferiors; mode++)
        for (int xorDraw = 0; xorDraw < 2; xorDraw++)
            for (int call = 0; call < 16; call++) {
                if (xorDraw && (call == 3 || call == 7))
                    continue;
                XClearWindow(dpy, parent);
                XClearWindow(dpy, child);
                XSync(dpy, True);
                XSetSubwindowMode(dpy, gc, mode);
                XSetFunction(dpy, gc, xorDraw ? GXxor : GXcopy);
                XSetForeground(dpy, gc, 0xabcdef);
                XSetLineAttributes(dpy, gc, 0, LineSolid, CapButt, JoinMiter);
                XPoint line[] = {{2, 7}, {35, 7}, {35, 16}};
                XSegment segments[] = {{2, 7, 36, 7}, {15, 1, 15, 18}};
                XRectangle rect = {8, 3, 20, 12};
                switch (call) {
                case 0:
                    XDrawLine(dpy, parent, gc, 2, 8, 36, 8);
                    break;
                case 1:
                    XDrawLines(dpy, parent, gc, line, 3, CoordModeOrigin);
                    break;
                case 2:
                    XDrawSegments(dpy, parent, gc, segments, 2);
                    break;
                case 3:
                    XDrawRectangle(dpy, parent, gc, 12, 2, 18, 8);
                    break;
                case 4:
                    XDrawPoint(dpy, parent, gc, 12, 7);
                    break;
                case 5:
                    XDrawPoints(dpy, parent, gc, line, 3, CoordModeOrigin);
                    break;
                case 6:
                    XSetLineAttributes(dpy, gc, 3, LineSolid, CapButt,
                                       JoinMiter);
                    XDrawLine(dpy, parent, gc, 2, 8, 36, 8);
                    break;
                case 7:
                    XDrawArc(dpy, parent, gc, 18, -40, 0, 80, 0, 360 * 64);
                    break;
                case 8:
                    XPutImage(dpy, parent, gc, image, 0, 0, 6, 3, 30, 14);
                    break;
                case 9:
                    XCopyPlane(dpy, bitmap, parent, gc, 0, 0, 20, 10, 6, 3, 1);
                    break;
                case 10:
                    XFillRectangles(dpy, parent, gc, &rect, 1);
                    break;
                case 11:
                    XFillPolygon(dpy, parent, gc, line, 3, Convex,
                                 CoordModeOrigin);
                    break;
                case 12:
                    XCopyArea(dpy, parent, parent, gc, 0, 0, 10, 12, 14, 4);
                    break;
                case 13:
                    XSetLineAttributes(dpy, gc, 3, LineSolid, CapButt,
                                       JoinMiter);
                    XDrawRectangle(dpy, parent, gc, 12, 2, 18, 8);
                    break;
                case 14:
                    XSetLineAttributes(dpy, gc, 1, LineOnOffDash, CapButt,
                                       JoinMiter);
                    XDrawLine(dpy, parent, gc, 2, 8, 36, 8);
                    break;
                case 15:
                    XFillArc(dpy, parent, gc, 6, 2, 24, 14, 0, 360 * 64);
                    break;
                }
                char name[64];
                snprintf(name, sizeof(name), "children mode %d xor %d call %d",
                         mode, xorDraw, call);
                /* IncludeInferiors readback keeps the child's pixels. */
                dump(name, parent, W, H);
                printf("exposed %d\n", XPending(dpy));
            }
    (void) hidden;
    XDestroyImage(image);
    XFreeGC(dpy, bitGc);
    XFreePixmap(dpy, bitmap);
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, parent);
    check("child clip");
}

/* XClearArea and overlapping windows */

static void clearAreaCases(void)
{
    XSetWindowAttributes attributes = {.background_pixel = 0x203040,
                                       .override_redirect = True};
    Window parent = XCreateWindow(
        dpy, root, 0, 0, W, H, 0, CopyFromParent, InputOutput, CopyFromParent,
        CWBackPixel | CWOverrideRedirect, &attributes);
    Window low = XCreateSimpleWindow(dpy, parent, 3, 2, 24, 14, 0, 0, 0x111111);
    Window inner = XCreateSimpleWindow(dpy, low, 5, 4, 6, 5, 0, 0, 0x222222);
    Window high =
        XCreateSimpleWindow(dpy, parent, 18, 6, 18, 12, 0, 0, 0x333333);
    XSelectInput(dpy, parent, ExposureMask);
    int depth = DefaultDepth(dpy, DefaultScreen(dpy));
    Pixmap tile = XCreatePixmap(dpy, root, 5, 3, depth);
    GC tileGc = XCreateGC(dpy, tile, 0, NULL);
    for (int i = 0; i < 15; i++) {
        XSetForeground(dpy, tileGc, 0x100000 + (unsigned long) i * 0x1011);
        XDrawPoint(dpy, tile, tileGc, i % 5, i / 5);
    }
    XMapSubwindows(dpy, low);
    XMapSubwindows(dpy, parent);
    XMapWindow(dpy, parent);
    XEvent event;
    do
        XWindowEvent(dpy, parent, ExposureMask, &event);
    while (event.xexpose.count);
    GC gc = XCreateGC(dpy, parent, 0, NULL);
    XSetSubwindowMode(dpy, gc, IncludeInferiors);
    XSetWindowBackgroundPixmap(dpy, parent, tile);
    for (int background = 0; background < 4; background++) {
        /* 0: pixel, 1: tile, 2: the parent's tile after its id is freed, 3: a
         * pixel that replaces a tile.
         */
        if (background == 1 || background == 2)
            XSetWindowBackgroundPixmap(
                dpy, low, background == 1 ? tile : (Pixmap) ParentRelative);
        else
            XSetWindowBackground(dpy, low, 0x445566 + (unsigned) background);
        if (background == 1)
            XFreePixmap(dpy, tile);
        for (int area = 0; area < 3; area++) {
            clear(parent, gc, 0x999999, W, H);
            if (area == 0)
                XClearArea(dpy, low, 2, 1, 20, 11, False);
            else if (area == 1)
                XClearWindow(dpy, low);
            else
                XClearArea(dpy, parent, 1, 1, 30, 17, False);
            char name[64];
            snprintf(name, sizeof(name), "clear background %d area %d",
                     background, area);
            XSync(dpy, False);
            /* The parent's image holds its children's pixels. */
            dump(name, parent, W, H);
        }
    }
    (void) high;
    XFreeGC(dpy, gc);
    XFreeGC(dpy, tileGc);
    /* Only the uncovered part of the window itself is exposed. */
    XSelectInput(dpy, low, ExposureMask);
    XSelectInput(dpy, inner, ExposureMask);
    XSync(dpy, True);
    XClearArea(dpy, low, 2, 1, 20, 11, True);
    XClearArea(dpy, low, 6, 5, 2, 2, True);
    XSync(dpy, False);
    unsigned char exposed[H][W] = {{0}};
    int strays = 0;
    while (XPending(dpy)) {
        XNextEvent(dpy, &event);
        if (event.type != Expose)
            continue;
        strays += event.xexpose.window != low;
        for (int y = 0; y < event.xexpose.height; y++)
            for (int x = 0; x < event.xexpose.width; x++)
                exposed[event.xexpose.y + y][event.xexpose.x + x]++;
    }
    printf("clear exposures: strays %d\n", strays);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++)
            putchar('0' + exposed[y][x]);
        putchar('\n');
    }
    XDestroyWindow(dpy, parent);
    check("clear area");
}

int main(void)
{
    dpy = XOpenDisplay(NULL);
    if (!dpy)
        return 1;
    root = DefaultRootWindow(dpy);
    XSetErrorHandler(recordError);
    textCases();
    putImageCases();
    depthCases();
    arcCases();
    windowDepthCases();
    largeStippleCases();
    childClipCases();
    clearAreaCases();
    XCloseDisplay(dpy);
    return 0;
}
