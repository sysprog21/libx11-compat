#include <X11/Xft/Xft.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include "sdl-compat.h"
#include <stdio.h>
#include <string.h>
#include "bench-common.h"
#include "window.h"
#include "render-stats.h"

/* --json writes one object per case to stdout and everything else to stderr, so
 * the output can be read as it is.
 */
static int jsonMode;

/* With --only NAME, run just the benchmarks whose function name contains NAME,
 * so one case can be profiled without the rest.
 */
static const char *onlyName;
#define RUN(fn, ...)                            \
    do {                                        \
        if (!onlyName || strstr(#fn, onlyName)) \
            fn(__VA_ARGS__);                    \
    } while (0)
#define INFO (jsonMode ? stderr : stdout)

static double now_seconds(void)
{
    return benchNowNs() / 1e9;
}

static void report(const char *id, double elapsed, double operations)
{
    if (jsonMode)
        benchEmitRow(id, elapsed * 1e9, operations);
    else
        printf("%s %.6f sec %.3f usec/op\n", id, elapsed,
               elapsed * 1000000.0 / operations);
}

static void bench_many_small_draw_arcs(Display *display, Pixmap pixmap, GC gc)
{
    double start = now_seconds();
    for (int i = 0; i < 2000; i++) {
        int x = i % 96;
        int y = (i / 96) % 96;
        XDrawArc(display, pixmap, gc, x, y, 8, 8, 0, 180 * 64);
    }
    double elapsed = now_seconds() - start;
    report("many-small-XDrawArc", elapsed, 2000.0);
}

static void bench_large_fill_arc(Display *display, Pixmap pixmap, GC gc)
{
    double start = now_seconds();
    for (int i = 0; i < 50; i++)
        XFillArc(display, pixmap, gc, 8, 8, 112, 112, 0, 360 * 64);
    double elapsed = now_seconds() - start;
    report("large-XFillArc", elapsed, 50.0);
}

static void bench_convex_polygon(Display *display, Pixmap pixmap, GC gc)
{
    XPoint points[] = {{8, 8}, {120, 12}, {80, 120}, {16, 96}};
    double start = now_seconds();
    for (int i = 0; i < 1000; i++)
        XFillPolygon(display, pixmap, gc, points, 4, Convex, CoordModeOrigin);
    double elapsed = now_seconds() - start;
    report("convex-XFillPolygon", elapsed, 1000.0);
}

static void bench_self_intersecting_polygon(Display *display,
                                            Pixmap pixmap,
                                            GC gc)
{
    XPoint points[] = {{16, 16}, {112, 112}, {112, 16}, {16, 112}};
    double start = now_seconds();
    for (int i = 0; i < 1000; i++)
        XFillPolygon(display, pixmap, gc, points, 4, Complex, CoordModeOrigin);
    double elapsed = now_seconds() - start;
    report("self-intersecting-XFillPolygon", elapsed, 1000.0);
}

static void bench_wide_line(Display *display, Pixmap pixmap, GC gc)
{
    XSetLineAttributes(display, gc, 5, LineSolid, CapButt, JoinMiter);
    double start = now_seconds();
    for (int i = 0; i < 1000; i++)
        XDrawLine(display, pixmap, gc, 4, 4, 124, 124);
    double elapsed = now_seconds() - start;
    report("wide-XDrawLine", elapsed, 1000.0);
}

static void bench_idle_window_flush(Display *display, Window root)
{
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, 400, 300, 0, 0, 0xFFFFFFFF);
    XMapWindow(display, window);
    GC gc = XCreateGC(display, window, 0, NULL);
    XSetForeground(display, gc, 0xFF3366CC);
    XFillRectangle(display, window, gc, 0, 0, 400, 300);
    XSync(display, False);

    double start = now_seconds();
    for (int i = 0; i < 2000; i++)
        XFlush(display);
    double elapsed = now_seconds() - start;
    report("idle-window-XFlush", elapsed, 2000.0);

    XFreeGC(display, gc);
    XDestroyWindow(display, window);
}

static void bench_visible_window_fill_rectangles(Display *display, Window root)
{
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, 400, 300, 0, 0, 0xFFFFFFFF);
    XMapWindow(display, window);
    GC gc = XCreateGC(display, window, 0, NULL);
    XSetForeground(display, gc, 0xFF3366CC);
    XSync(display, False);

    const int operations = 2000;
    double start = now_seconds();
    for (int i = 0; i < operations; i++) {
        int x = (i * 17) % 384;
        int y = (i * 29) % 284;
        XFillRectangle(display, window, gc, x, y, 16, 16);
    }
    XSync(display, False);
    double elapsed = now_seconds() - start;
    report("visible-window-XFillRectangle-burst", elapsed, operations);

    XFreeGC(display, gc);
    XDestroyWindow(display, window);
}

static void bench_visible_window_draw_strings(Display *display, Window root)
{
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, 400, 300, 0, 0, 0xFFFFFFFF);
    XMapWindow(display, window);
    GC gc = XCreateGC(display, window, 0, NULL);
    XSetForeground(display, gc, 0xFF000000);
    XSync(display, False);

    const char *text = "Motif";
    const int operations = 1000;
    double start = now_seconds();
    for (int i = 0; i < operations; i++) {
        int x = (i * 19) % 340;
        int y = 20 + ((i * 31) % 260);
        XDrawString(display, window, gc, x, y, text, 5);
    }
    XSync(display, False);
    double elapsed = now_seconds() - start;
    report("visible-window-XDrawString-burst", elapsed, operations);

    XFreeGC(display, gc);
    XDestroyWindow(display, window);
}

static void bench_next_event_with_queued_motion(Display *display, Window root)
{
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, 400, 300, 0, 0, 0xFFFFFFFF);
    XSelectInput(display, window, PointerMotionMask);
    XMapWindow(display, window);
    XSync(display, False);
    while (XPending(display)) {
        XEvent drain;
        XNextEvent(display, &drain);
    }

    Uint32 windowId = SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    const int operations = 1000;
    double start = now_seconds();
    for (int i = 0; i < operations; i++) {
        SDL_Event motion;
        SDL_zero(motion);
        motion.type = SDL_MOUSEMOTION;
        motion.motion.windowID = windowId;
        motion.motion.x = (i * 17) % 400;
        motion.motion.y = (i * 29) % 300;
        SDL_PushEvent(&motion);
        XEvent out;
        XNextEvent(display, &out);
    }
    double elapsed = now_seconds() - start;
    report("queued-motion-XNextEvent", elapsed, operations);

    XDestroyWindow(display, window);
}

/* A 512x512 checkerboard clip: one tiny request each, so the time is the cost
 * of applying the clip and not of painting. The origin moves on every request
 * to show that moving it is cheap. Setup stays outside the timed loop.
 */
static void bench_checkerboard_clip_draw_point(Display *display, Window root)
{
    enum { SIZE = 512 };
    static char bits[SIZE * SIZE / 8];
    for (int y = 0; y < SIZE; y++)
        memset(bits + y * (SIZE / 8), y & 1 ? 0xAA : 0x55, SIZE / 8);
    Pixmap mask = XCreateBitmapFromData(display, root, bits, SIZE, SIZE);
    Pixmap target =
        XCreatePixmap(display, root, SIZE, SIZE, DefaultDepth(display, 0));
    GC gc = XCreateGC(display, target, 0, NULL);
    XSetForeground(display, gc, 0xFF00FF00);
    XSetClipMask(display, gc, mask);
    XSync(display, False);

    const int operations = 1000;
    double start = now_seconds();
    for (int i = 0; i < operations; i++) {
        XSetClipOrigin(display, gc, i & 7, (i >> 3) & 7);
        XDrawPoint(display, target, gc, 100 + (i % 200), 100 + (i / 5) % 200);
    }
    XSync(display, False);
    double elapsed = now_seconds() - start;
    report("checkerboard-clip-XDrawPoint", elapsed, operations);

    /* Half of the points land on set bits, so a clip that hid or ignored them
     * would show here and not in the time.
     */
    XImage *image =
        XGetImage(display, target, 0, 0, SIZE, SIZE, AllPlanes, ZPixmap);
    int painted = 0;
    if (image) {
        for (int y = 0; y < SIZE; y++)
            for (int x = 0; x < SIZE; x++)
                painted += (XGetPixel(image, x, y) & 0xFFFFFF) == 0x00FF00;
        XDestroyImage(image);
    } else {
        fprintf(stderr, "checkerboard-clip-XDrawPoint: XGetImage failed\n");
    }
    fprintf(INFO,
            "checkerboard-clip-XDrawPoint painted %d pixels from %d requests\n",
            painted, operations);

    XFreeGC(display, gc);
    XFreePixmap(display, target);
    XFreePixmap(display, mask);
}

/* A copy out of a window with a 1000x1000 round shape, which has to cut the
 * copy to the shape every time. Setup stays outside the timed loop.
 */
static void bench_shaped_window_copy(Display *display, Window root)
{
    enum { SIZE = 1000 };
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, SIZE, SIZE, 0, 0, 0xFFFFFFFF);
    Pixmap bitmap = XCreatePixmap(display, root, SIZE, SIZE, 1);
    GC bits = XCreateGC(display, bitmap, 0, NULL);
    XSetForeground(display, bits, 0);
    XFillRectangle(display, bitmap, bits, 0, 0, SIZE, SIZE);
    XSetForeground(display, bits, 1);
    XFillArc(display, bitmap, bits, 0, 0, SIZE, SIZE, 0, 360 * 64);
    XShapeCombineMask(display, window, ShapeBounding, 0, 0, bitmap, ShapeSet);
    XMapWindow(display, window);
    Pixmap target =
        XCreatePixmap(display, root, SIZE, SIZE, DefaultDepth(display, 0));
    GC gc = XCreateGC(display, window, 0, NULL);
    XSetForeground(display, gc, 0xFF3366CC);
    XFillRectangle(display, window, gc, 0, 0, SIZE, SIZE);
    XSync(display, False);

    const int operations = 20;
    double start = now_seconds();
    for (int i = 0; i < operations; i++)
        XCopyArea(display, window, target, gc, 0, 0, SIZE, SIZE, 0, 0);
    XSync(display, False);
    double elapsed = now_seconds() - start;
    report("shaped-window-XCopyArea", elapsed, operations);

    /* The same copy once the shape is cleared, for what the shape costs. */
    XShapeCombineMask(display, window, ShapeBounding, 0, 0, None, ShapeSet);
    XSync(display, False);
    start = now_seconds();
    for (int i = 0; i < operations; i++)
        XCopyArea(display, window, target, gc, 0, 0, SIZE, SIZE, 0, 0);
    XSync(display, False);
    elapsed = now_seconds() - start;
    report("unshaped-window-XCopyArea", elapsed, operations);

    XFreeGC(display, gc);
    XFreeGC(display, bits);
    XFreePixmap(display, target);
    XFreePixmap(display, bitmap);
    XDestroyWindow(display, window);
}

/* What one request costs in reads of its destination, counted after the setup
 * and before anything reads the pixmap back to check it.
 */
static void report_reads(const char *name,
                         const RenderStatsSnapshot *before,
                         const RenderStatsSnapshot *after,
                         const SDL_Rect *clipped,
                         double elapsed)
{
    uint64_t calls = renderStatsDelta(before, after, RENDER_STAT_READ_CALLS);
    uint64_t bytes = renderStatsDelta(before, after, RENDER_STAT_READ_BYTES);
    uint64_t budget = 4ull * (uint64_t) clipped->w * (uint64_t) clipped->h * 4;
    report(name, elapsed, 1);
    fprintf(INFO,
            "%s: %llu reads, %llu bytes (budget: 1 read, %llu bytes) %s\n",
            name, (unsigned long long) calls, (unsigned long long) bytes,
            (unsigned long long) budget,
            calls <= 1 && bytes <= budget ? "within" : "OVER");
}

/* A software XOR circle of about 500 pixels and a steep tiled XOR line, each
 * one request on a pixmap under a small fixed clip. Both have to read the
 * destination to combine with it, and should do that once.
 */
static void bench_software_xor_reads(Display *display, Window root)
{
    enum { SIZE = 256 };
    Pixmap target =
        XCreatePixmap(display, root, SIZE, SIZE, DefaultDepth(display, 0));
    Pixmap tile = XCreatePixmap(display, root, 8, 8, DefaultDepth(display, 0));
    GC tileGc = XCreateGC(display, tile, 0, NULL);
    XSetForeground(display, tileGc, 0xFF204080);
    XFillRectangle(display, tile, tileGc, 0, 0, 8, 8);
    XSetForeground(display, tileGc, 0xFFC0A040);
    XFillRectangle(display, tile, tileGc, 0, 0, 4, 4);
    GC gc = XCreateGC(display, target, 0, NULL);
    XRectangle clip = {16, 16, 224, 224};
    XSetClipRectangles(display, gc, 0, 0, &clip, 1, Unsorted);
    XSetFunction(display, gc, GXxor);
    XSetForeground(display, gc, 0xFF606060);
    XSetTile(display, gc, tile);

    /* Warm the tile and the target's own cache before counting. */
    XSetFillStyle(display, gc, FillTiled);
    XDrawLine(display, target, gc, 30, 20, 40, 230);
    XSetFillStyle(display, gc, FillSolid);
    XDrawArc(display, target, gc, 40, 40, 160, 160, 0, 360 * 64);
    XSync(display, False);

    RenderStatsSnapshot before, after;
    renderStatsSetEnabled(True);

    renderStatsSnapshot(&before);
    double start = now_seconds();
    XDrawArc(display, target, gc, 48, 48, 160, 160, 0, 360 * 64);
    XSync(display, False);
    double elapsed = now_seconds() - start;
    renderStatsSnapshot(&after);
    SDL_Rect circle = {48, 48, 161, 161};
    report_reads("software-xor-circle", &before, &after, &circle, elapsed);

    XSetFillStyle(display, gc, FillTiled);
    renderStatsSnapshot(&before);
    start = now_seconds();
    XDrawLine(display, target, gc, 60, 20, 72, 230);
    XSync(display, False);
    elapsed = now_seconds() - start;
    renderStatsSnapshot(&after);
    SDL_Rect line = {60, 20, 13, 211};
    report_reads("tiled-xor-steep-line", &before, &after, &line, elapsed);
    fprintf(INFO, "tiled-xor-steep-line tile conversions %llu (warm: 0)\n",
            (unsigned long long) renderStatsDelta(&before, &after,
                                                  RENDER_STAT_TILE_SNAPSHOTS));

    renderStatsSetEnabled(False);
    XFreeGC(display, gc);
    XFreeGC(display, tileGc);
    XFreePixmap(display, tile);
    XFreePixmap(display, target);
}

/* Copies between pixmaps, a put and get of image data, Xft text, a tiled fill
 * and the making and freeing of pixmaps, each timed over its own requests with
 * the setup outside.
 */
static void bench_pixmap_requests(Display *display, Window root)
{
    enum { SIZE = 256, COPIES = 200, IMAGES = 50, CHURN = 200 };
    const int depth = DefaultDepth(display, 0);
    Pixmap source = XCreatePixmap(display, root, SIZE, SIZE, depth);
    Pixmap target = XCreatePixmap(display, root, SIZE, SIZE, depth);
    GC gc = XCreateGC(display, target, 0, NULL);
    XSetForeground(display, gc, 0xFF3060A0);
    XFillRectangle(display, source, gc, 0, 0, SIZE, SIZE);
    XSync(display, False);

    double start = now_seconds();
    for (int i = 0; i < COPIES; i++)
        XCopyArea(display, source, target, gc, 0, 0, SIZE, SIZE, i & 3, i & 3);
    XSync(display, False);
    report("pixmap-XCopyArea-256", now_seconds() - start, COPIES);

    XImage *image =
        XGetImage(display, source, 0, 0, SIZE, SIZE, AllPlanes, ZPixmap);
    if (image) {
        start = now_seconds();
        for (int i = 0; i < IMAGES; i++) {
            XPutImage(display, target, gc, image, 0, 0, 0, 0, SIZE, SIZE);
            XImage *back = XGetImage(display, target, 0, 0, SIZE, SIZE,
                                     AllPlanes, ZPixmap);
            if (back)
                XDestroyImage(back);
        }
        report("pixmap-XPutImage-XGetImage-256", now_seconds() - start, IMAGES);
        XDestroyImage(image);
    } else {
        fprintf(stderr, "pixmap-XPutImage-XGetImage-256: XGetImage failed\n");
    }

    Pixmap tile = XCreatePixmap(display, root, 8, 8, depth);
    XSetForeground(display, gc, 0xFFC0A040);
    XFillRectangle(display, tile, gc, 0, 0, 4, 4);
    XSetTile(display, gc, tile);
    XSetFillStyle(display, gc, FillTiled);
    XSync(display, False);
    start = now_seconds();
    for (int i = 0; i < COPIES; i++)
        XFillRectangle(display, target, gc, i & 7, i & 7, 200, 200);
    XSync(display, False);
    report("pixmap-FillTiled-200", now_seconds() - start, COPIES);
    XSetFillStyle(display, gc, FillSolid);

    start = now_seconds();
    for (int i = 0; i < CHURN; i++) {
        Pixmap made = XCreatePixmap(display, root, 64, 64, depth);
        XFillRectangle(display, made, gc, 0, 0, 64, 64);
        XFreePixmap(display, made);
    }
    XSync(display, False);
    report("pixmap-create-fill-free-64", now_seconds() - start, CHURN);

    XFreePixmap(display, tile);
    XFreeGC(display, gc);
    XFreePixmap(display, target);
    XFreePixmap(display, source);
}

/* Xft text drawn again and again: a label a toolkit repaints. */
static void bench_xft_text(Display *display, Window root)
{
    enum { SIZE = 256, OPERATIONS = 1000 };
    const int screen = DefaultScreen(display);
    Pixmap target =
        XCreatePixmap(display, root, SIZE, 32, DefaultDepth(display, screen));
    XftDraw *draw =
        XftDrawCreate(display, target, DefaultVisual(display, screen),
                      DefaultColormap(display, screen));
    XftFont *font = XftFontOpenName(display, screen, "sans-12");
    XRenderColor value = {0xffff, 0xffff, 0xffff, 0xffff};
    XftColor color;
    if (!draw || !font ||
        !XftColorAllocValue(display, DefaultVisual(display, screen),
                            DefaultColormap(display, screen), &value, &color)) {
        fprintf(stderr, "xft-text: setup failed\n");
    } else {
        const FcChar8 *label = (const FcChar8 *) "File Edit View Help";
        XSync(display, False);
        double start = now_seconds();
        for (int i = 0; i < OPERATIONS; i++)
            XftDrawStringUtf8(draw, &color, font, 2 + (i & 3), 20, label, 19);
        XSync(display, False);
        report("xft-XftDrawStringUtf8", now_seconds() - start, OPERATIONS);
    }
    if (font)
        XftFontClose(display, font);
    if (draw)
        XftDrawDestroy(draw);
    XFreePixmap(display, target);
}

/* Installing a 1000x1000 round mask reads every pixel of it, and asking for the
 * extents afterwards is a query that can be answered from what is installed.
 */
static void bench_shape_mask(Display *display, Window root)
{
    enum { SIZE = 1000, INSTALLS = 20, QUERIES = 100 };
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, SIZE, SIZE, 0, 0, 0);

    /* Two different masks, installed in turn: setting the shape a window
     * already has does nothing, and that is not what is being timed.
     */
    Pixmap mask = XCreatePixmap(display, root, SIZE, SIZE, 1);
    Pixmap other = XCreatePixmap(display, root, SIZE, SIZE, 1);
    GC gc = XCreateGC(display, mask, 0, NULL);
    Pixmap masks[2] = {mask, other};
    for (int i = 0; i < 2; i++) {
        XSetForeground(display, gc, 0);
        XFillRectangle(display, masks[i], gc, 0, 0, SIZE, SIZE);
        XSetForeground(display, gc, 1);
        XFillArc(display, masks[i], gc, i * 100, i * 100, SIZE - i * 200,
                 SIZE - i * 200, 0, 360 * 64);
    }
    XSync(display, False);

    double start = now_seconds();
    for (int i = 0; i < INSTALLS; i++)
        XShapeCombineMask(display, window, ShapeBounding, 0, 0, masks[i & 1],
                          ShapeSet);
    XSync(display, False);
    report("shape-XShapeCombineMask-1000", now_seconds() - start, INSTALLS);

    start = now_seconds();
    for (int i = 0; i < QUERIES; i++) {
        Bool bounding, clip;
        int x, y, cx, cy;
        unsigned int w, h, cw, ch;
        XShapeQueryExtents(display, window, &bounding, &x, &y, &w, &h, &clip,
                           &cx, &cy, &cw, &ch);
    }
    report("shape-XShapeQueryExtents", now_seconds() - start, QUERIES);

    XFreeGC(display, gc);
    XFreePixmap(display, mask);
    XFreePixmap(display, other);
    XDestroyWindow(display, window);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            jsonMode = 1;
        } else if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
            onlyName = argv[++i];
        } else {
            fprintf(stderr, "usage: bench-paths [--json] [--only NAME]\n");
            return 2;
        }
    }
    Display *display = XOpenDisplay(NULL);
    if (!display) {
        fprintf(stderr, "XOpenDisplay failed\n");
        return 1;
    }
    Window root = RootWindow(display, DefaultScreen(display));
    Pixmap pixmap =
        XCreatePixmap(display, root, 128, 128, DefaultDepth(display, 0));
    GC gc = XCreateGC(display, pixmap, 0, NULL);
    XSetForeground(display, gc, 0xFFFF0000);
    RUN(bench_many_small_draw_arcs, display, pixmap, gc);
    RUN(bench_large_fill_arc, display, pixmap, gc);
    RUN(bench_convex_polygon, display, pixmap, gc);
    RUN(bench_self_intersecting_polygon, display, pixmap, gc);
    RUN(bench_wide_line, display, pixmap, gc);
    RUN(bench_idle_window_flush, display, root);
    RUN(bench_visible_window_fill_rectangles, display, root);
    RUN(bench_visible_window_draw_strings, display, root);
    RUN(bench_next_event_with_queued_motion, display, root);
    RUN(bench_checkerboard_clip_draw_point, display, root);
    RUN(bench_shaped_window_copy, display, root);
    RUN(bench_software_xor_reads, display, root);
    RUN(bench_pixmap_requests, display, root);
    RUN(bench_shape_mask, display, root);
    RUN(bench_xft_text, display, root);
    XFreeGC(display, gc);
    XFreePixmap(display, pixmap);
    XCloseDisplay(display);
    return 0;
}
