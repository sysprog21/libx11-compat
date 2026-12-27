/* Scanline path rasterization
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#include "raster.h"

#include <limits.h>
#include <math.h>
#include <pixman.h>
#include <stdlib.h>

#include "../drawing.h"
#include "../gc.h"
#include "edges.h"
#include "rasterize.h"

/* A pixel rect that covers every point, with a margin for rounding. */
static SDL_Rect pointBounds(const PathPoint *points, size_t count)
{
    double x1 = INFINITY, y1 = INFINITY, x2 = -INFINITY, y2 = -INFINITY;
    for (size_t i = 0; i < count; i++) {
        if (pathPointIsBreak(points[i]))
            continue;
        x1 = fmin(x1, points[i].x);
        y1 = fmin(y1, points[i].y);
        x2 = fmax(x2, points[i].x);
        y2 = fmax(y2, points[i].y);
    }
    if (x1 > x2)
        return (SDL_Rect) {0};
    /* Far outside any drawable, and safe to convert and subtract. */
    const double limit = 1 << 28;
    int left = (int) floor(fmin(fmax(x1, -limit), limit)) - 1;
    int top = (int) floor(fmin(fmax(y1, -limit), limit)) - 1;
    int right = (int) ceil(fmax(fmin(x2, limit), -limit)) + 2;
    int bottom = (int) ceil(fmax(fmin(y2, limit), -limit)) + 2;
    return (SDL_Rect) {left, top, right - left, bottom - top};
}

static Bool buildPixmanRegionFromSpans(const PathSpanList *spans,
                                       pixman_region16_t *region)
{
    pixman_region_init(region);
    for (size_t i = 0; i < spans->count; i++) {
        PathSpan span = spans->spans[i];
        if (span.coverage == 0 || span.xEnd < span.xStart)
            continue;
        if (!pixman_region_union_rect(
                region, region, span.xStart, span.y,
                (unsigned int) (span.xEnd - span.xStart + 1), 1)) {
            pixman_region_fini(region);
            return False;
        }
    }
    return True;
}

/* Pixels covered by one tiled stroke or fill request, kept as horizontal runs.
 * Overlaps (joins, caps, dash pieces, crossing segments, closing points) are
 * resolved here, before anything is painted, so a raster op such as GXxor is
 * applied to each pixel exactly once. Only runs inside the renderer bounds are
 * kept, which bounds memory for hostile geometry.
 */
typedef struct {
    SDL_Rect *runs;
    size_t count, capacity;
    SDL_Rect bounds;
    Bool failed;
    int firstRow, lastRow;
} TiledCover;

#define TILED_COVER_MAX ((size_t) 1 << 22)
static void tiledCoverInit(TiledCover *cover, SDL_Renderer *renderer)
{
    cover->runs = NULL;
    cover->count = cover->capacity = 0;
    cover->failed = False;
    cover->firstRow = INT_MAX;
    cover->lastRow = INT_MIN;
    SDL_Rect vp = {0, 0, 0, 0};
    SDL_RenderGetViewport(renderer, &vp);
    cover->bounds = (SDL_Rect) {0, 0, vp.w, vp.h};
}

static void tiledCoverFree(TiledCover *cover)
{
    free(cover->runs);
    cover->runs = NULL;
    cover->count = cover->capacity = 0;
}

static void tiledCoverAddRun(TiledCover *cover,
                             int64_t x1,
                             int64_t y,
                             int64_t x2)
{
    if (cover->failed)
        return;
    int64_t bx2 = (int64_t) cover->bounds.x + cover->bounds.w - 1;
    int64_t by2 = (int64_t) cover->bounds.y + cover->bounds.h - 1;
    if (y < cover->bounds.y || y > by2)
        return;
    if (x1 < cover->bounds.x)
        x1 = cover->bounds.x;
    if (x2 > bx2)
        x2 = bx2;
    if (x1 > x2)
        return;
    if (cover->count) {
        SDL_Rect *last = &cover->runs[cover->count - 1];
        int64_t lastEnd = (int64_t) last->x + last->w - 1;
        if (last->y == y && x1 <= lastEnd + 1 && x2 + 1 >= last->x) {
            int64_t first = x1 < last->x ? x1 : last->x;
            int64_t end = x2 > lastEnd ? x2 : lastEnd;
            last->x = (int) first;
            last->w = (int) (end - first + 1);
            return;
        }
    }
    if (cover->count == cover->capacity) {
        if (cover->capacity >= TILED_COVER_MAX) {
            cover->failed = True;
            return;
        }
        size_t newCap = cover->capacity ? cover->capacity * 2 : 256;
        SDL_Rect *grown = realloc(cover->runs, newCap * sizeof(SDL_Rect));
        if (!grown) {
            cover->failed = True;
            return;
        }
        cover->runs = grown;
        cover->capacity = newCap;
    }
    cover->runs[cover->count++] =
        (SDL_Rect) {(int) x1, (int) y, (int) (x2 - x1 + 1), 1};
}

static void tiledCoverAddSpans(TiledCover *cover, const PathSpanList *spans)
{
    for (size_t i = 0; i < spans->count; i++) {
        PathSpan span = spans->spans[i];
        if (span.coverage == 0 || span.xEnd < span.xStart)
            continue;
        tiledCoverAddRun(cover, span.xStart, span.y, span.xEnd);
    }
}

/* A closed form for Bresenham's major-axis steps lets us skip off-screen
 * prefixes without changing its pixels or the dash phase. */
typedef struct {
    const GraphicContext *gc;
    size_t index;
    unsigned int remaining;
    Bool on;
    uint64_t period;
} TiledDash;

static void tiledDashAdvance(TiledDash *dash, uint64_t steps)
{
    steps %= dash->period;
    while (steps >= dash->remaining) {
        steps -= dash->remaining;
        dash->index = (dash->index + 1) % dash->gc->numDashes;
        dash->remaining = (unsigned char) dash->gc->dashes[dash->index];
        dash->on = !dash->on;
    }
    dash->remaining -= (unsigned int) steps;
}

static void tiledCoverAddLine(TiledCover *cover,
                              int x1,
                              int y1,
                              int x2,
                              int y2,
                              Bool drawLast,
                              TiledDash *dash)
{
    uint64_t dx = llabs((int64_t) x2 - x1), dy = llabs((int64_t) y2 - y1);
    Bool xMajor = dx >= dy;
    uint64_t major = xMajor ? dx : dy, minor = xMajor ? dy : dx;
    int64_t sx = x1 < x2 ? 1 : -1, sy = y1 < y2 ? 1 : -1;
    int64_t start = xMajor ? x1 : y1;
    int64_t direction = xMajor ? sx : sy;
    int64_t low = xMajor ? cover->bounds.x : cover->bounds.y;
    int64_t extent = xMajor ? cover->bounds.w : cover->bounds.h;
    if (extent <= 0 || (!drawLast && major == 0))
        return;
    int64_t high = low + extent - 1;
    int64_t first = direction > 0 ? low - start : start - high;
    int64_t last = direction > 0 ? high - start : start - low;
    if (first < 0)
        first = 0;
    int64_t lastPixel = (int64_t) major - (drawLast ? 0 : 1);
    if (last > lastPixel)
        last = lastPixel;
    if (first > last)
        return;
    if (dash)
        tiledDashAdvance(dash, (uint64_t) first);
    for (int64_t k = first; k <= last; ++k) {
        uint64_t product = (uint64_t) k * minor;
        uint64_t displacement = major ? product / major : 0;
        if (major && product % major >= (major + 1) / 2)
            ++displacement;
        int64_t px = (int64_t) x1 + sx * (int64_t) (xMajor ? k : displacement);
        int64_t py = (int64_t) y1 + sy * (int64_t) (xMajor ? displacement : k);
        if (!dash || dash->on || dash->gc->lineStyle == LineDoubleDash)
            tiledCoverAddRun(cover, px, py, px);
        if (cover->failed)
            break;
        if (dash)
            tiledDashAdvance(dash, 1);
    }
}

static int compareRuns(const void *left, const void *right)
{
    const SDL_Rect *a = left, *b = right;
    if (a->y != b->y)
        return (a->y > b->y) - (a->y < b->y);
    return (a->x > b->x) - (a->x < b->x);
}

/* Merge overlapping or touching runs on each row into disjoint ones, then
 * paint everything once in the GC fill style. Returns False if the cover
 * overflowed or the allocation failed (nothing is painted then).
 */
static Bool tiledCoverFlush(TiledCover *cover,
                            SDL_Renderer *renderer,
                            Drawable d,
                            GC gc,
                            Bool background)
{
    if (cover->failed || cover->count > (size_t) INT_MAX)
        return False;
    if (cover->count == 0)
        return True;
    qsort(cover->runs, cover->count, sizeof(SDL_Rect), compareRuns);
    size_t out = 0;
    for (size_t i = 0; i < cover->count; i++) {
        SDL_Rect cur = cover->runs[i];
        if (out > 0) {
            SDL_Rect *last = &cover->runs[out - 1];
            if (last->y == cur.y && cur.x <= last->x + last->w) {
                int right = cur.x + cur.w;
                if (right > last->x + last->w)
                    last->w = right - last->x;
                continue;
            }
        }
        cover->runs[out++] = cur;
    }
    /* Stack identical-extent rows into one rect (axis-aligned strokes). */
    size_t stacked = 0;
    for (size_t i = 0; i < out; i++) {
        SDL_Rect cur = cover->runs[i];
        Bool merged = False;
        /* Only rows directly above in sort order can match when each row has a
         * single run; otherwise just keep the run.
         */
        if (stacked > 0) {
            SDL_Rect *prev = &cover->runs[stacked - 1];
            if (prev->x == cur.x && prev->w == cur.w &&
                prev->y + prev->h == cur.y) {
                prev->h++;
                merged = True;
            }
        }
        if (!merged)
            cover->runs[stacked++] = cur;
    }
    return background
               ? fillRectsWithForeground(renderer, gc, d, cover->runs,
                                         (int) stacked, GET_GC(gc)->background)
               : fillRectsWithStyle(renderer, gc, d, cover->runs,
                                    (int) stacked);
}

static Bool integerProtocolPoint(PathPoint p)
{
    return p.x >= INT16_MIN && p.x <= INT16_MAX && p.y >= INT16_MIN &&
           p.y <= INT16_MAX && p.x == trunc(p.x) && p.y == trunc(p.y);
}

static Bool integerStrokePoints(const PathPoint *points, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (!integerProtocolPoint(points[i]) ||
            (i && points[i].x == points[i - 1].x &&
             points[i].y == points[i - 1].y))
            return False;
    }
    return True;
}

static int64_t ceilRatio(int64_t num, int64_t den)
{
    if (den < 0) {
        num = -num;
        den = -den;
    }
    return num / den + (num % den > 0);
}

static void coverRecordRows(TiledCover *cover, int top, int bottom)
{
    if (top > bottom)
        return;
    if (top < cover->firstRow)
        cover->firstRow = top;
    if (bottom > cover->lastRow)
        cover->lastRow = bottom;
}

/* Match the directed integer edge intersections used by X's wide segment.
 * Round an edge's constant once, then advance it by the integer slope. */
static void coverButtSegment(TiledCover *cover,
                             PathPoint a,
                             PathPoint b,
                             int width,
                             double from,
                             double to,
                             int64_t firstConstant,
                             int64_t lastConstant)
{
    int64_t originalDx = (int64_t) (b.x - a.x);
    int64_t originalDy = (int64_t) (b.y - a.y);
    int64_t lengthSquared = originalDx * originalDx + originalDy * originalDy;
    if (from == 0.0 && to == 1.0)
        lastConstant = lengthSquared;
    if (a.y > b.y || (a.y == b.y && a.x > b.x)) {
        PathPoint swap = a;
        a = b;
        b = swap;
        double first = 1.0 - to;
        to = 1.0 - from;
        from = first;
        int64_t constant = lengthSquared - lastConstant;
        lastConstant = lengthSquared - firstConstant;
        firstConstant = constant;
    }
    int64_t ax = (int64_t) a.x, ay = (int64_t) a.y;
    int64_t bx = (int64_t) b.x, by = (int64_t) b.y;
    int64_t dx = bx - ax, dy = by - ay;
    if (!dx || !dy) {
        /* Axis-aligned segment lengths and dash offsets are integers. Recover
         * those offsets without letting fraction arithmetic move a tie. */
        int64_t left = dx ? ax + llround(from * dx) : ax - width / 2;
        int64_t right = dx ? ax + llround(to * dx) - 1 : left + width - 1;
        int64_t top = dy ? ay + llround(from * dy) : ay - width / 2;
        int64_t bottom = dy ? ay + llround(to * dy) : top + width;
        coverRecordRows(cover, (int) top, (int) bottom - 1);
        if (top < 0)
            top = 0;
        if (bottom > cover->bounds.h)
            bottom = cover->bounds.h;
        for (int64_t y = top; y < bottom; y++)
            tiledCoverAddRun(cover, left, y, right);
        return;
    }
    double length = hypot((double) dx, (double) dy);
    double halfWidth = width / 2.0;
    double extension = halfWidth * llabs(dx) / length;
    int64_t top = ay + (int64_t) ceil(from * dy - extension);
    int64_t bottom = ay + (int64_t) ceil(to * dy + extension);
    coverRecordRows(cover, (int) top, (int) bottom - 1);
    int64_t leftConstant = (int64_t) ceil(-halfWidth * length);
    int64_t rightConstant = (int64_t) ceil(halfWidth * length);
    if (top < 0)
        top = 0;
    if (bottom > cover->bounds.h)
        bottom = cover->bounds.h;
    for (int64_t y = top; y < bottom; y++) {
        int64_t offset = (y - ay) * dx;
        int64_t left = ax + ceilRatio(leftConstant + offset, dy);
        int64_t right = ax + ceilRatio(rightConstant + offset, dy) - 1;
        int64_t start = ax + ceilRatio(firstConstant + (ay - y) * dy, dx);
        int64_t end = ax + ceilRatio(lastConstant + (ay - y) * dy, dx);
        int64_t capLeft = dx > 0 ? start : end;
        int64_t capRight = (dx > 0 ? end : start) - 1;
        tiledCoverAddRun(cover, left > capLeft ? left : capLeft, y,
                         right < capRight ? right : capRight);
    }
}

/* Include the top and left ties of an integer-center circle. The caller
 * unions these caps and the segment before applying its raster operation. */
static void coverRoundCap(TiledCover *cover, PathPoint center, int width)
{
    int cx = (int) center.x, cy = (int) center.y;
    int top = cy - width / 2, bottom = cy + (width - 1) / 2;
    if (top < 0)
        top = 0;
    if (bottom >= cover->bounds.h)
        bottom = cover->bounds.h - 1;
    int64_t diameterSquared = (int64_t) width * width;
    for (int y = top; y <= bottom; y++) {
        int64_t dy = 2 * (int64_t) (y - cy);
        int64_t chordSquared = diameterSquared - dy * dy;
        int64_t dx = (int64_t) (sqrt((double) chordSquared) / 2);
        int64_t right = dx - (dx > 0 && 4 * dx * dx == chordSquared);
        tiledCoverAddRun(cover, cx - dx, y, cx + right);
    }
}

typedef struct {
    int64_t dx, dy, constant;
    int top, bottom;
} JoinEdge;

static JoinEdge bevelEdge(PathPoint a,
                          PathPoint b,
                          double dx,
                          double dy,
                          Bool throughCenter)
{
    if (dy < 0) {
        dx = -dx;
        dy = -dy;
    }
    int64_t ix = (int64_t) dx, iy = (int64_t) dy;
    double constant =
        throughCenter ? 0.0 : ((a.x + b.x) * iy - (a.y + b.y) * ix) / 2.0;
    return (JoinEdge) {ix, iy, (int64_t) ceil(constant),
                       (int) ceil(fmin(a.y, b.y)), (int) ceil(fmax(a.y, b.y))};
}

/* Bevel edges meet the exact segment edges. Use their directed slopes so
 * the join does not lose a pixel when the bevel crosses an integer column. */
static void coverBevelJoin(TiledCover *cover,
                           PathPoint a,
                           PathPoint b,
                           PathPoint c,
                           int width)
{
    double ux = b.x - a.x, uy = b.y - a.y;
    double vx = c.x - b.x, vy = c.y - b.y;
    double cross = ux * vy - uy * vx;
    if (!cross)
        return;
    double offset = cross < 0.0 ? width / 2.0 : -width / 2.0;
    double ua = offset / hypot(ux, uy), va = offset / hypot(vx, vy);
    PathPoint start = {-ua * uy, ua * ux};
    PathPoint end = {-va * vy, va * vx};
    double dx = end.x - start.x, dy = end.y - start.y;
    double scale = fmax(fabs(dx), fabs(dy)) / 65536.0;
    JoinEdge edges[] = {
        bevelEdge((PathPoint) {0, 0}, start, -uy, ux, True),
        bevelEdge(start, end, dx / scale, dy / scale, False),
        bevelEdge(end, (PathPoint) {0, 0}, -vy, vx, True),
    };
    int cx = (int) b.x, cy = (int) b.y;
    int top = (int) ceil(fmin(0.0, fmin(start.y, end.y)));
    int bottom = (int) ceil(fmax(0.0, fmax(start.y, end.y)));
    if (top < -cy)
        top = -cy;
    if (bottom > cover->bounds.h - cy)
        bottom = cover->bounds.h - cy;
    for (int y = top; y < bottom; y++) {
        int64_t left = INT64_MAX, right = INT64_MIN;
        for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
            JoinEdge edge = edges[i];
            if (!edge.dy || y < edge.top || y >= edge.bottom)
                continue;
            int64_t x = ceilRatio(edge.constant + y * edge.dx, edge.dy);
            if (x < left)
                left = x;
            if (x > right)
                right = x;
        }
        if (left < right)
            tiledCoverAddRun(cover, cx + left, cy + y, cx + right - 1);
    }
}

/* A zero-width X polyline applies the raster operation to each segment
 * in order. Intermediate segments omit their last pixel, so adjacent joins are
 * painted once but nonadjacent crossings are painted once per segment. */
Bool rasterThinPolyline(SDL_Renderer *renderer,
                        Drawable d,
                        GC gc,
                        const SDL_Point *points,
                        int count)
{
    if (!renderer || !gc || !points || count < 2)
        return False;
    GraphicContext *gContext = GET_GC(gc);
    TiledDash dash = {gContext, 0, 0, True, 0};
    Bool dashed = gContext->lineStyle != LineSolid && gContext->numDashes > 0;
    uint64_t period = 0;
    if (dashed) {
        for (size_t i = 0; i < gContext->numDashes; ++i) {
            unsigned int length = (unsigned char) gContext->dashes[i];
            if (!length)
                return False;
            period += length;
        }
        if (gContext->numDashes & 1u)
            period *= 2;
        dash.period = period;
        dash.remaining = (unsigned char) gContext->dashes[0];
        int64_t offset = gContext->dashOffset;
        int64_t normalized = offset % (int64_t) period;
        if (normalized < 0)
            normalized += (int64_t) period;
        tiledDashAdvance(&dash, (uint64_t) normalized);
    }
    for (int i = 0; i + 1 < count; ++i) {
        TiledCover cover;
        tiledCoverInit(&cover, renderer);
        Bool drawLast = i == count - 2 && GET_GC(gc)->capStyle != CapNotLast;
        TiledDash segmentDash = dash;
        tiledCoverAddLine(&cover, points[i].x, points[i].y, points[i + 1].x,
                          points[i + 1].y, drawLast,
                          dashed ? &segmentDash : NULL);
        if (dashed) {
            uint64_t dx = llabs((int64_t) points[i + 1].x - points[i].x);
            uint64_t dy = llabs((int64_t) points[i + 1].y - points[i].y);
            tiledDashAdvance(&dash, (dx > dy ? dx : dy) % period);
        }
        /* A thin solid copy visits each pixel at most once per segment. Send
         * those spans directly to the renderer without sorting them. */
        Bool plain =
            gContext->fillStyle == FillSolid && gcIsPlainCopy(gContext, d);
        Bool ok = plain ? (!cover.failed &&
                           fillRectsWithStyle(renderer, gc, d, cover.runs,
                                              (int) cover.count))
                        : tiledCoverFlush(&cover, renderer, d, gc, False);
        tiledCoverFree(&cover);
        if (!ok)
            return False;
    }
    return True;
}

/* Color and fillRule are explicit so the wide-stroke path can force WindingRule
 * (its outline self-overlaps at joins) and dashed strokes can fill each
 * sub-path with foreground or background without mutating the live GC.
 */
static Bool rasterFillPathInternal(SDL_Renderer *renderer,
                                   Drawable d,
                                   GC gc,
                                   const Path *path,
                                   int fillRule,
                                   unsigned long color,
                                   Bool coalesceWithPixman,
                                   TiledCover *cover)
{
    if (!renderer || !gc || !path)
        return False;
    GraphicContext *gContext = GET_GC(gc);
    /* A tiled shape is collected as disjoint runs and painted once, so any
     * raster op applies exactly once per pixel. A caller-supplied cover
     * accumulates several fills (dash pieces) before that single paint.
     */
    Bool tiled = gContext->fillStyle == FillTiled;
    if (!tiled && !cover &&
        (gContext->fillStyle != FillSolid || !gcIsPlainCopy(gContext, d))) {
        return False;
    }
    SDL_Rect vp = {0, 0, 0, 0};
    SDL_RenderGetViewport(renderer, &vp);

    PathPoint *points = NULL;
    size_t pointCount = 0;
    PathEdgeList edges;
    PathSpanList spans;
    pixman_region16_t spanRegion;
    Bool spanRegionInitialized = False;
    Bool ok = False;
    edges.edges = NULL;
    spans.spans = NULL;
    if (!pathFlatten(path, 0.25, &points, &pointCount))
        goto cleanup;
    if (pointCount < 3) {
        ok = True;
        goto cleanup;
    }
    if (!pathBuildEdges(points, pointCount, &edges))
        goto cleanup;
    if (edges.count == 0) {
        ok = True;
        goto cleanup;
    }
    /* Clip scan conversion to the drawable before iterating rows. */
    if (!pathRasterizeEdgesClipped(&edges, fillRule, 0, 0, vp.w - 1, vp.h - 1,
                                   &spans))
        goto cleanup;
    if (coalesceWithPixman && !tiled) {
        if (!buildPixmanRegionFromSpans(&spans, &spanRegion))
            goto cleanup;
        spanRegionInitialized = True;
    }

    if (tiled || cover) {
        /* The tile supplies the pixels, so the stroke/fill color is unused. A
         * tile that cannot be drawn paints nothing; returning False here would
         * make callers fall back to 1-pixel solid lines, which is worse.
         */
        if (cover) {
            tiledCoverAddSpans(cover, &spans);
            ok = True; /* overflow is reported when the cover is flushed */
        } else {
            TiledCover local;
            tiledCoverInit(&local, renderer);
            tiledCoverAddSpans(&local, &spans);
            ok = tiledCoverFlush(&local, renderer, d, gc, False);
            if (!ok)
                LOG("Tiled path fill could not be drawn\n");
            tiledCoverFree(&local);
        }
        goto cleanup;
    }

    applySdlDrawState(renderer, d, gc, color);
    int clipCount = getGcClipIterationCount(gc, d);
    SDL_Rect bounds = pointBounds(points, pointCount);
    if (spanRegionInitialized) {
        int rectCount = 0;
        pixman_box16_t *rects =
            pixman_region_rectangles(&spanRegion, &rectCount);
        for (int clip = 0; clip < clipCount; clip++) {
            if (!setGcClipForIteration(renderer, gc, clip, d, &bounds))
                continue;
            for (int i = 0; i < rectCount; i++) {
                SDL_Rect rect = {
                    .x = rects[i].x1,
                    .y = rects[i].y1,
                    .w = rects[i].x2 - rects[i].x1,
                    .h = rects[i].y2 - rects[i].y1,
                };
                SDL_RenderFillRect(renderer, &rect);
            }
        }
    } else {
        for (int clip = 0; clip < clipCount; clip++) {
            if (!setGcClipForIteration(renderer, gc, clip, d, &bounds))
                continue;
            for (size_t i = 0; i < spans.count; i++) {
                PathSpan span = spans.spans[i];
                if (span.xEnd < span.xStart)
                    continue;
                SDL_RenderDrawLine(renderer, span.xStart, span.y, span.xEnd,
                                   span.y);
            }
        }
    }
    clearRendererClip(renderer);
    ok = True;

cleanup:
    if (spanRegionInitialized)
        pixman_region_fini(&spanRegion);
    pathFreeSpans(&spans);
    pathFreeEdges(&edges);
    free(points);
    return ok;
}

Bool rasterFillPathOnRendererWithOptions(SDL_Renderer *renderer,
                                         Drawable d,
                                         GC gc,
                                         const Path *path,
                                         Bool coalesceWithPixman)
{
    if (!renderer || !gc || !path)
        return False;
    GraphicContext *gContext = GET_GC(gc);
    return rasterFillPathInternal(renderer, d, gc, path, gContext->fillRule,
                                  gContext->foreground, coalesceWithPixman,
                                  NULL);
}

Bool rasterFillPathOnRenderer(SDL_Renderer *renderer,
                              Drawable d,
                              GC gc,
                              const Path *path)
{
    return rasterFillPathOnRendererWithOptions(renderer, d, gc, path, True);
}

static Bool rasterStrokeSolidPath(SDL_Renderer *renderer,
                                  Drawable d,
                                  GC gc,
                                  const Path *path,
                                  unsigned long color,
                                  int lineWidth,
                                  int capStyle,
                                  int joinStyle,
                                  TiledCover *cover,
                                  Bool omitLast)
{
    if (!renderer || !gc || !path)
        return False;

    PathPoint *points = NULL;
    size_t pointCount = 0;
    Bool ok = False;
    if (!pathFlatten(path, 0.25, &points, &pointCount))
        goto cleanup;
    if (pointCount < 2) {
        ok = True;
        goto cleanup;
    }

    const GraphicContext *ctx = GET_GC(gc);
    Bool continuous =
        ctx->lineStyle == LineSolid ||
        (ctx->lineStyle == LineDoubleDash &&
         (ctx->fillStyle == FillTiled || ctx->fillStyle == FillOpaqueStippled));
    Bool integerStroke = lineWidth > 0 && lineWidth <= UINT16_MAX &&
                         (capStyle == CapButt || capStyle == CapNotLast ||
                          capStyle == CapRound) &&
                         continuous && integerStrokePoints(points, pointCount);
    if (integerStroke) {
        TiledCover local;
        if (!cover)
            tiledCoverInit(&local, renderer);
        TiledCover *runs = cover ? cover : &local;
        for (size_t i = 1; i < pointCount; i++)
            coverButtSegment(runs, points[i - 1], points[i], lineWidth, 0, 1, 0,
                             0);
        size_t last = pointCount - 1;
        Bool closed = pointCount > 2 && points[0].x == points[last].x &&
                      points[0].y == points[last].y;
        if (!closed && capStyle == CapRound) {
            coverRoundCap(runs, points[0], lineWidth);
            coverRoundCap(runs, points[last], lineWidth);
        }
        ok = True;
        if (joinStyle == JoinRound) {
            for (size_t i = 1; i < last; i++)
                coverRoundCap(runs, points[i], lineWidth);
            if (closed)
                coverRoundCap(runs, points[0], lineWidth);
        } else if (joinStyle == JoinBevel) {
            for (size_t i = 1; i < last; i++)
                coverBevelJoin(runs, points[i - 1], points[i], points[i + 1],
                               lineWidth);
            if (closed)
                coverBevelJoin(runs, points[last - 1], points[0], points[1],
                               lineWidth);
        } else if (pointCount > 2) {
            Path joins;
            ok = pathInit(&joins);
            for (size_t i = 1; ok && i < last; i++)
                ok = pathAppendStrokeJoin(&joins, points[i - 1], points[i],
                                          points[i + 1], lineWidth / 2.0,
                                          joinStyle);
            if (ok && closed)
                ok =
                    pathAppendStrokeJoin(&joins, points[last - 1], points[0],
                                         points[1], lineWidth / 2.0, joinStyle);
            if (ok)
                ok = rasterFillPathInternal(renderer, d, gc, &joins,
                                            WindingRule, color, False, runs);
            pathFree(&joins);
        }
        if (ok && !cover)
            ok = tiledCoverFlush(&local, renderer, d, gc, False);
        if (!cover)
            tiledCoverFree(&local);
        if (ok || cover)
            goto cleanup;
    }

    if (lineWidth > 0) {
        Path outline;
        if (!pathInit(&outline))
            goto cleanup;
        size_t start = 0;
        ok = True;
        for (size_t i = 0; i <= pointCount; i++) {
            if (i < pointCount && !pathPointIsBreak(points[i]))
                continue;
            if (i > start + 1) {
                ok =
                    pathStrokePolyline(&outline, &points[start], i - start,
                                       (double) lineWidth, capStyle, joinStyle);
                if (!ok)
                    break;
            }
            start = i + 1;
        }
        if (ok) {
            /* Force WindingRule: see rasterFillPathInternal. */
            ok = rasterFillPathInternal(renderer, d, gc, &outline, WindingRule,
                                        color, False, cover);
        }
        pathFree(&outline);
        goto cleanup;
    }

    if (cover) {
        /* Tiled thin line: collect pixels; the caller paints them once. */
        for (size_t i = 0; i + 1 < pointCount; i++) {
            if (pathPointIsBreak(points[i]) || pathPointIsBreak(points[i + 1]))
                continue;
            Bool drawLast = !omitLast || (i + 2 < pointCount &&
                                          !pathPointIsBreak(points[i + 2]));
            tiledCoverAddLine(cover, (int) lround(points[i].x),
                              (int) lround(points[i].y),
                              (int) lround(points[i + 1].x),
                              (int) lround(points[i + 1].y), drawLast, NULL);
        }
        ok = True;
        goto cleanup;
    }

    applySdlDrawState(renderer, d, gc, color);
    int clipCount = getGcClipIterationCount(gc, d);
    SDL_Rect bounds = pointBounds(points, pointCount);
    for (int clip = 0; clip < clipCount; clip++) {
        if (!setGcClipForIteration(renderer, gc, clip, d, &bounds))
            continue;
        for (size_t i = 0; i + 1 < pointCount; i++) {
            if (pathPointIsBreak(points[i]) || pathPointIsBreak(points[i + 1]))
                continue;
            SDL_RenderDrawLine(
                renderer, (int) lround(points[i].x), (int) lround(points[i].y),
                (int) lround(points[i + 1].x), (int) lround(points[i + 1].y));
        }
    }
    clearRendererClip(renderer);
    ok = True;

cleanup:
    free(points);
    return ok;
}

/* Add one primitive's spans to its color, withdrawing any earlier
 * coverage of the other color before a non-idempotent raster operation. */
typedef struct {
    pixman_region32_t region;
    int firstRow, lastRow;
} DashPaint;

static Bool assignDashSpans(TiledCover *piece,
                            DashPaint *paint,
                            DashPaint *previous)
{
    if (piece->failed)
        return False;
    int firstRow = piece->firstRow, lastRow = piece->lastRow;
    if (firstRow > lastRow && piece->count) {
        firstRow = piece->runs[0].y;
        lastRow = piece->runs[piece->count - 1].y;
    }
    if (firstRow < paint->firstRow)
        paint->firstRow = firstRow;
    if (lastRow > paint->lastRow)
        paint->lastRow = lastRow;
    piece->firstRow = INT_MAX;
    piece->lastRow = INT_MIN;
    if (!piece->count)
        return True;
    enum { INLINE_BOXES = 64 };
    pixman_box32_t inlineBoxes[INLINE_BOXES];
    pixman_box32_t *boxes = piece->count <= INLINE_BOXES
                                ? inlineBoxes
                                : malloc(piece->count * sizeof(*boxes));
    if (!boxes)
        return False;
    for (size_t i = 0; i < piece->count; ++i) {
        const SDL_Rect *r = &piece->runs[i];
        boxes[i] = (pixman_box32_t) {r->x, r->y, r->x + r->w, r->y + r->h};
    }
    pixman_region32_t span;
    Bool ok = pixman_region32_init_rects(&span, boxes, (int) piece->count);
    if (boxes != inlineBoxes)
        free(boxes);
    if (ok) {
        /* X's span groups use inclusive Y extents and a strict overlap test
         * before subtracting earlier paint. A shared endpoint row may stay
         * in both groups and receive the raster operation twice. */
        if (previous->firstRow < lastRow && firstRow < previous->lastRow)
            ok = pixman_region32_subtract(&previous->region, &previous->region,
                                          &span);
    }
    if (ok)
        ok = pixman_region32_union(&paint->region, &paint->region, &span);
    pixman_region32_fini(&span);
    piece->count = 0;
    return ok;
}

static void coverAddRegion(TiledCover *cover, pixman_region32_t *region)
{
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(region, &count);
    for (int i = 0; i < count; ++i)
        for (int y = boxes[i].y1; y < boxes[i].y2; ++y)
            tiledCoverAddRun(cover, boxes[i].x1, y, boxes[i].x2 - 1);
}

/* cover is non-NULL for a tiled stroke: every solid piece (thin or wide,
 * on-dash or off-dash) is appended to it instead of being painted.
 */
static Bool rasterStrokeInternal(SDL_Renderer *renderer,
                                 Drawable d,
                                 GC gc,
                                 const Path *path,
                                 TiledCover *cover,
                                 TiledCover *offCover)
{
    if (!renderer || !gc || !path)
        return False;
    GraphicContext *gContext = GET_GC(gc);
    if (!cover && !gcIsPlainCopy(gContext, d))
        return False;

    /* Non-dashed, OR dashed-with-empty-dash-list (treat as solid since there is
     * no pattern to apply). The dash loop would spin forever if numDashes is 0
     * because dashLeft can never refill.
     */
    Bool dashed = gContext->lineStyle == LineOnOffDash ||
                  gContext->lineStyle == LineDoubleDash;
    /* X uses continuous coverage for a wide double dash with a two-color
     * pattern: the tile or opaque stipple already supplies both colors. */
    Bool patternDouble = cover && gContext->lineStyle == LineDoubleDash &&
                         (gContext->fillStyle == FillTiled ||
                          gContext->fillStyle == FillOpaqueStippled);
    if (patternDouble)
        dashed = False;
    if (!dashed || gContext->numDashes == 0) {
        if (!dashed && gContext->lineStyle != LineSolid && !patternDouble)
            return False;
        return rasterStrokeSolidPath(renderer, d, gc, path,
                                     gContext->foreground, gContext->lineWidth,
                                     gContext->capStyle, gContext->joinStyle,
                                     cover, gContext->capStyle == CapNotLast);
    }

    /* Split the flattened polyline into on/off sub-paths by dash phase, then
     * stroke each with the appropriate color via the helper above.
     */
    PathPoint *points = NULL;
    size_t pointCount = 0;
    Bool ok = False;
    if (!pathFlatten(path, 0.25, &points, &pointCount))
        goto cleanup;
    if (pointCount < 2) {
        ok = True;
        goto cleanup;
    }

    Bool directedDashes = cover && gContext->lineWidth > 0 &&
                          gContext->lineWidth <= UINT16_MAX &&
                          gContext->capStyle == CapButt &&
                          (gContext->lineStyle != LineDoubleDash || offCover) &&
                          integerStrokePoints(points, pointCount);
    Bool closed = points[0].x == points[pointCount - 1].x &&
                  points[0].y == points[pointCount - 1].y;
    directedDashes = directedDashes && !closed &&
                     (pointCount == 2 || gContext->joinStyle == JoinMiter);
    Bool ordered = directedDashes && pointCount > 2 && offCover;

    Path onPath;
    Path offPath;
    if (!pathInit(&onPath))
        goto cleanup;
    if (!pathInit(&offPath)) {
        pathFree(&onPath);
        goto cleanup;
    }
    DashPaint paints[2];
    TiledCover piece;
    if (ordered) {
        for (unsigned int i = 0; i < 2; ++i) {
            pixman_region32_init(&paints[i].region);
            paints[i].firstRow = INT_MAX;
            paints[i].lastRow = INT_MIN;
        }
        tiledCoverInit(&piece, renderer);
    }
    size_t dashIndex = 0;
    double dashLeft =
        gContext->numDashes > 0 ? (unsigned char) gContext->dashes[0] : 1.0;
    Bool dashOn = True;
    /* Reduce dashOffset mod the pattern period before consuming it. Unsigned
     * negation dodges -INT_MIN UB; modulo caps the consume loop iteration
     * count. X11 doubles the period for odd-length lists.
     */
    unsigned int patternTotal = 0;
    for (size_t k = 0; k < gContext->numDashes; k++)
        patternTotal += (unsigned char) gContext->dashes[k];
    if (gContext->numDashes > 0 && (gContext->numDashes & 1u))
        patternTotal *= 2u;
    unsigned int dashOffset = 0;
    if (patternTotal > 0) {
        int rawOffset = gContext->dashOffset;
        unsigned int absOffset = rawOffset >= 0 ? (unsigned int) rawOffset
                                                : -(unsigned int) rawOffset;
        absOffset %= patternTotal;
        if (rawOffset < 0 && absOffset > 0)
            absOffset = patternTotal - absOffset;
        dashOffset = absOffset;
    }
    while (gContext->numDashes > 0 && dashOffset > 0) {
        double consume = fmin((double) dashOffset, dashLeft);
        dashLeft -= consume;
        dashOffset -= (unsigned int) consume;
        if (dashLeft <= 0.0) {
            dashIndex = (dashIndex + 1) % gContext->numDashes;
            dashLeft = (unsigned char) gContext->dashes[dashIndex];
            dashOn = !dashOn;
        }
    }
    ok = True;
    /* Dash state lives outside the contour loop: X11 carries phase across
     * MoveTo boundaries instead of restarting per subpath.
     */
    int dashedLineStyle = gContext->lineStyle;
    /* A dash that runs through a polyline vertex stays one sub-path, so the
     * stroker applies the join style there instead of capping both sides. */
    Bool onOpen = False, offOpen = False, previousOn = False;
    for (size_t i = 0; ok && i + 1 < pointCount; i++) {
        if (pathPointIsBreak(points[i]) || pathPointIsBreak(points[i + 1])) {
            onOpen = offOpen = False;
            continue;
        }
        PathPoint a = points[i];
        PathPoint b = points[i + 1];
        double dx = b.x - a.x;
        double dy = b.y - a.y;
        double len = hypot(dx, dy);
        if (len == 0.0) {
            Path *target = dashOn ? &onPath : &offPath;
            if (dashOn || dashedLineStyle == LineDoubleDash)
                ok = pathMoveTo(target, a.x, a.y) &&
                     pathLineTo(target, b.x, b.y);
            onOpen = offOpen = False;
            continue;
        }
        Bool startOn = dashOn;
        Bool endOn = startOn;
        double pos = 0.0;
        double normalScale =
            directedDashes ? (gContext->lineWidth / 2.0) / len : 0.0;
        double edgeX = normalScale * dy, edgeY = -normalScale * dx;
        int sign = dx < 0 ? -1 : 1;
        int64_t startConstant = 0;
        while (ok && pos < len) {
            double run = fmin(dashLeft, len - pos);
            double t0 = pos / len;
            Bool lastRun = run == len - pos;
            double t1 = lastRun ? 1.0 : (pos + run) / len;
            endOn = dashOn;
            int64_t endConstant = 0;
            if (directedDashes) {
                edgeX += (run * dx) / len;
                edgeY += (run * dy) / len;
                double constant =
                    lastRun ? dx * dx + dy * dy : edgeX * dx + edgeY * dy;
                endConstant = sign * (int64_t) ceil(sign * constant);
            }
            PathPoint p0 = {a.x + dx * t0, a.y + dy * t0};
            PathPoint p1 = {a.x + dx * t1, a.y + dy * t1};
            Path *target = dashOn ? &onPath : &offPath;
            Bool *open = dashOn ? &onOpen : &offOpen;
            if (dashOn || dashedLineStyle == LineDoubleDash) {
                if (directedDashes) {
                    TiledCover *runs =
                        ordered ? &piece : (dashOn ? cover : offCover);
                    coverButtSegment(runs, a, b, gContext->lineWidth, t0, t1,
                                     startConstant, endConstant);
                    if (ordered)
                        ok = assignDashSpans(&piece, &paints[dashOn],
                                             &paints[!dashOn]);
                } else {
                    ok = (*open ? True : pathMoveTo(target, p0.x, p0.y)) &&
                         pathLineTo(target, p1.x, p1.y);
                    *open = True;
                }
            }
            pos = lastRun ? len : pos + run;
            startConstant = endConstant;
            dashLeft -= run;
            if (dashLeft <= 0.0 && gContext->numDashes > 0) {
                dashIndex = (dashIndex + 1) % gContext->numDashes;
                dashLeft = (unsigned char) gContext->dashes[dashIndex];
                dashOn = !dashOn;
                onOpen = offOpen = False;
            }
        }
        /* The wide-dash protocol renderer carries an integer dash remainder
         * between segments even for a segment with a fractional length. */
        if (gContext->lineWidth > 0) {
            dashLeft = floor(dashLeft);
            if (dashLeft == 0.0) {
                dashIndex = (dashIndex + 1) % gContext->numDashes;
                dashLeft = (unsigned char) gContext->dashes[dashIndex];
                dashOn = !dashOn;
                onOpen = offOpen = False;
            }
        }
        if (directedDashes && ok && i &&
            (dashedLineStyle == LineDoubleDash || (startOn && previousOn))) {
            Path join;
            TiledCover *runs = ordered ? &piece : (startOn ? cover : offCover);
            ok = pathInit(&join) &&
                 pathAppendStrokeJoin(&join, points[i - 1], a, b,
                                      gContext->lineWidth / 2.0,
                                      gContext->joinStyle) &&
                 rasterFillPathInternal(renderer, d, gc, &join, WindingRule,
                                        gContext->foreground, False, runs);
            pathFree(&join);
            if (ok && ordered)
                ok = assignDashSpans(&piece, &paints[startOn],
                                     &paints[!startOn]);
        }
        previousOn = endOn;
    }
    if (ok && !directedDashes)
        ok = rasterStrokeSolidPath(
            renderer, d, gc, &onPath, gContext->foreground, gContext->lineWidth,
            gContext->capStyle, gContext->joinStyle, cover, False);
    if (ok && !directedDashes && dashedLineStyle == LineDoubleDash)
        ok = rasterStrokeSolidPath(renderer, d, gc, &offPath,
                                   gContext->background, gContext->lineWidth,
                                   gContext->capStyle, gContext->joinStyle,
                                   offCover ? offCover : cover, False);
    if (ordered) {
        if (ok) {
            coverAddRegion(cover, &paints[1].region);
            coverAddRegion(offCover, &paints[0].region);
        }
        pixman_region32_fini(&paints[1].region);
        pixman_region32_fini(&paints[0].region);
        tiledCoverFree(&piece);
    }
    pathFree(&offPath);
    pathFree(&onPath);

cleanup:
    free(points);
    return ok;
}

Bool rasterStrokePathOnRenderer(SDL_Renderer *renderer,
                                Drawable d,
                                GC gc,
                                const Path *path)
{
    if (!renderer || !gc || !path)
        return False;
    GraphicContext *gContext = GET_GC(gc);
    Bool patterned = gContext->fillStyle != FillSolid;
    Bool wideDash = gContext->lineWidth > 0 && gContext->capStyle == CapButt &&
                    gContext->lineStyle != LineSolid;
    if (!patterned && !wideDash && gcIsPlainCopy(gContext, d))
        return rasterStrokeInternal(renderer, d, gc, path, NULL, NULL);

    /* Apply raster operations once over each wide-stroke cover. Double-dash
     * strokes with a solid or transparent stipple fill also track the odd
     * dashes, which use the background as the paint source. */
    Bool needOff = gContext->lineStyle == LineDoubleDash &&
                   gContext->numDashes > 0 &&
                   (gContext->fillStyle == FillSolid ||
                    gContext->fillStyle == FillStippled);
    TiledCover cover, offCover;
    tiledCoverInit(&cover, renderer);
    tiledCoverInit(&offCover, renderer);
    Bool done = rasterStrokeInternal(renderer, d, gc, path, &cover,
                                     needOff ? &offCover : NULL);
    if (done && !tiledCoverFlush(&cover, renderer, d, gc, False)) {
        LOG("Tiled stroke could not be drawn\n");
        done = False;
    }
    if (done && needOff && (offCover.failed || offCover.count > 0)) {
        Bool flushed = tiledCoverFlush(&offCover, renderer, d, gc, True);
        if (!flushed) {
            LOG("Tiled stroke could not be drawn\n");
            done = False;
        }
    }
    tiledCoverFree(&offCover);
    tiledCoverFree(&cover);
    return done;
}
