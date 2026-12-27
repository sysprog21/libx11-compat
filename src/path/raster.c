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

/* Pixels covered by one drawing request, as horizontal runs. Overlaps within a
 * stroke (joins, caps, dash pieces, closing points) are resolved here, before
 * anything is painted, so a raster op such as GXxor applies to each pixel once;
 * thin lines keep the crossings of their segments, which apply it for each.
 * Only runs inside the renderer bounds are kept, which bounds memory for
 * hostile geometry.
 */
typedef struct {
    SDL_Rect *runs;
    size_t count, capacity;
    size_t primitive; /* runs before this one are never merged into */
    SDL_Rect bounds;
    Bool failed;
    Bool keepSegments; /* for thin lines: keep runs in order, tall ones whole */
    int firstRow, lastRow;
} TiledCover;

#define TILED_COVER_MAX ((size_t) 1 << 22)
#define MERGE_RUNS ((size_t) 1 << 16)
static void tiledCoverInit(TiledCover *cover, SDL_Renderer *renderer)
{
    cover->runs = NULL;
    cover->count = cover->capacity = cover->primitive = 0;
    cover->failed = cover->keepSegments = False;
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

static int compareRuns(const void *left, const void *right)
{
    const SDL_Rect *a = left, *b = right;
    if (a->y != b->y)
        return (a->y > b->y) - (a->y < b->y);
    return (a->x > b->x) - (a->x < b->x);
}

/* Sort the runs by row and join those that overlap or touch. */
static void tiledCoverMerge(TiledCover *cover)
{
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
    cover->count = out;
}

static void tiledCoverPush(TiledCover *cover, SDL_Rect run)
{
    /* A long stroke covers the same pixels many times over, so join its runs
     * before growing. Thin lines keep the runs of each segment apart. Grow all
     * the same if little was joined, or every few runs would sort again.
     */
    Bool grow = cover->count == cover->capacity;
    if (grow && cover->count >= MERGE_RUNS && !cover->keepSegments) {
        tiledCoverMerge(cover);
        grow = cover->count == cover->capacity ||
               (cover->count > cover->capacity / 2 &&
                cover->capacity < TILED_COVER_MAX);
    }
    if (grow) {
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
    cover->runs[cover->count++] = run;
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
    if (cover->count > cover->primitive) {
        SDL_Rect *last = &cover->runs[cover->count - 1];
        int64_t lastEnd = (int64_t) last->x + last->w - 1;
        if (last->h == 1 && last->y == y && x1 <= lastEnd + 1 &&
            x2 + 1 >= last->x) {
            int64_t first = x1 < last->x ? x1 : last->x;
            int64_t end = x2 > lastEnd ? x2 : lastEnd;
            last->x = (int) first;
            last->w = (int) (end - first + 1);
            return;
        }
    }
    tiledCoverPush(cover,
                   (SDL_Rect) {(int) x1, (int) y, (int) (x2 - x1 + 1), 1});
}

static void tiledCoverAddColumn(TiledCover *cover,
                                int64_t x,
                                int64_t y1,
                                int64_t y2)
{
    if (!cover->keepSegments) {
        for (int64_t y = y1; y <= y2 && !cover->failed; y++)
            tiledCoverAddRun(cover, x, y, x);
        return;
    }
    int64_t bottom = (int64_t) cover->bounds.y + cover->bounds.h - 1;
    y1 = MAX(y1, cover->bounds.y);
    y2 = MIN(y2, bottom);
    if (!cover->failed && y1 <= y2 && x >= cover->bounds.x &&
        x < (int64_t) cover->bounds.x + cover->bounds.w)
        tiledCoverPush(cover,
                       (SDL_Rect) {(int) x, (int) y1, 1, (int) (y2 - y1 + 1)});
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

/* A tile or an opaque stipple has both colors of a double dash already. */
static Bool fillHasBothColors(const GraphicContext *gContext)
{
    return gContext->fillStyle == FillTiled ||
           gContext->fillStyle == FillOpaqueStippled;
}

/* A closed form for Bresenham's major-axis steps lets us skip off-screen
 * prefixes without changing its pixels or the dash phase. The pixels of odd
 * dashes go to offCover, if any.
 */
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
                              TiledDash *dash,
                              TiledCover *offCover)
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
    /* The displacement passes n + 1/2 at this k, where a new run starts. */
    uint64_t half = (major + 1) / 2;
    if (!dash) {
        uint64_t moved =
            major ? ((uint64_t) first * minor + major - half) / major : 0;
        for (int64_t k = first; k <= last && !cover->failed; moved++) {
            int64_t end = last;
            if (minor) {
                uint64_t next = (moved * major + half + minor - 1) / minor;
                end = MIN(last, (int64_t) next - 1);
            }
            int64_t a = start + direction * k, b = start + direction * end;
            if (xMajor)
                tiledCoverAddRun(cover, MIN(a, b), y1 + sy * (int64_t) moved,
                                 MAX(a, b));
            else
                tiledCoverAddColumn(cover, x1 + sx * (int64_t) moved, MIN(a, b),
                                    MAX(a, b));
            k = end + 1;
        }
        return;
    }
    tiledDashAdvance(dash, (uint64_t) first);
    uint64_t whole = major ? (uint64_t) first * minor / major : 0;
    uint64_t part = major ? (uint64_t) first * minor % major : 0;
    for (int64_t k = first; k <= last; ++k) {
        int64_t moved = (int64_t) whole + (major && part >= half);
        part += minor;
        if (major && part >= major) {
            part -= major;
            ++whole;
        }
        int64_t px = x1 + sx * (xMajor ? k : moved);
        int64_t py = y1 + sy * (xMajor ? moved : k);
        TiledCover *runs = dash->on ? cover : offCover;
        if (runs) {
            tiledCoverAddRun(runs, px, py, px);
            if (runs->failed)
                break;
        }
        tiledDashAdvance(dash, 1);
    }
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
    tiledCoverMerge(cover);
    /* Stack identical-extent rows into one rect (axis-aligned strokes). */
    size_t stacked = 0;
    for (size_t i = 0; i < cover->count; i++) {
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

/* Thin lines, either joined into a polyline or one for each pair of points. The
 * raster operation applies to each segment in order: a joined one omits its
 * last pixel, so adjacent joins are painted once but other crossings once per
 * segment. As in the X server, a polyline that ends where it began omits its
 * very last pixel too, but not if it is dashed or patterned.
 */
Bool rasterThinLines(SDL_Renderer *renderer,
                     Drawable d,
                     GC gc,
                     const SDL_Point *points,
                     int count,
                     Bool joined)
{
    /* Runs to gather before painting, which bounds memory. */
    enum { BATCH_RUNS = 1 << 16 };
    if (!renderer || !gc || !points || count < 2)
        return False;
    GraphicContext *gContext = GET_GC(gc);
    TiledDash dash = {gContext, 0, 0, True, 0};
    Bool dashed = gContext->lineStyle != LineSolid && gContext->numDashes > 0;
    if (dashed) {
        uint64_t period = 0;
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
        int64_t offset = gContext->dashOffset % (int64_t) period;
        if (offset < 0)
            offset += (int64_t) period;
        tiledDashAdvance(&dash, (uint64_t) offset);
    }
    TiledCover cover, offCover;
    tiledCoverInit(&cover, renderer);
    tiledCoverInit(&offCover, renderer);
    cover.keepSegments = offCover.keepSegments = True;

    /* The runs of odd dashes, unless they are not drawn or a tile or opaque
     * stipple already supplies both colors.
     */
    Bool twoCovers = False;
    TiledCover *off = NULL;
    if (dashed && gContext->lineStyle == LineDoubleDash) {
        twoCovers = !fillHasBothColors(gContext);
        off = twoCovers ? &offCover : &cover;
    }
    const PixmapStruct *pattern = gContext->fillStyle == FillSolid ? NULL
                                  : gContext->fillStyle == FillTiled
                                      ? gContext->tilePixmap
                                      : gContext->stipplePixmap;
    Bool selfPattern =
        pattern && IS_TYPE(d, PIXMAP) && pattern == GET_PIXMAP_STRUCT(d);
    Bool ok = True;
    int step = joined ? 1 : 2;
    for (int i = 0; ok && i + 1 < count; i += step) {
        SDL_Point from = points[i], to = points[i + 1];
        Bool last = i + step + 1 >= count;
        Bool returns = !dashed && gContext->fillStyle == FillSolid &&
                       to.x == points[0].x && to.y == points[0].y;
        Bool drawLast =
            (!joined || (last && !returns)) && gContext->capStyle != CapNotLast;
        TiledDash segmentDash = dash;
        cover.primitive = cover.count;
        tiledCoverAddLine(&cover, from.x, from.y, to.x, to.y, drawLast,
                          dashed ? &segmentDash : NULL, off);
        if (dashed && joined) {
            uint64_t dx = llabs((int64_t) to.x - from.x);
            uint64_t dy = llabs((int64_t) to.y - from.y);
            tiledDashAdvance(&dash, dx > dy ? dx : dy);
        }

        /* A later segment may cross an earlier one in the other color, or read
         * what it painted when the tile or stipple is d itself.
         */
        if (!last && !twoCovers && !selfPattern && cover.count < BATCH_RUNS)
            continue;
        ok =
            !cover.failed && !offCover.failed &&
            fillRectsWithStyle(renderer, gc, d, cover.runs,
                               (int) cover.count) &&
            fillRectsWithForeground(renderer, gc, d, offCover.runs,
                                    (int) offCover.count, gContext->background);
        cover.count = offCover.count = 0;
    }
    tiledCoverFree(&offCover);
    tiledCoverFree(&cover);
    return ok;
}

/* Add the pixels of a filled path. An overflow shows when cover is flushed. */
static Bool coverAddPath(TiledCover *cover, const Path *path, int fillRule)
{
    PathPoint *points = NULL;
    size_t pointCount = 0;
    PathEdgeList edges = {0};
    PathSpanList spans = {0};
    Bool ok = pathFlatten(path, 0.25, &points, &pointCount);
    if (ok && pointCount >= 3)
        ok = pathBuildEdges(points, pointCount, &edges);
    /* Clip scan conversion to the drawable before iterating rows. */
    if (ok && edges.count)
        ok = pathRasterizeEdgesClipped(&edges, fillRule, 0, 0,
                                       cover->bounds.w - 1, cover->bounds.h - 1,
                                       &spans);
    if (ok)
        tiledCoverAddSpans(cover, &spans);
    pathFreeSpans(&spans);
    pathFreeEdges(&edges);
    free(points);
    return ok;
}

/* Add the pixels of a path stroked without dashes. A thin one is an arc, which
 * keeps its last pixel even with CapNotLast.
 */
static Bool coverAddStroke(TiledCover *cover,
                           const GraphicContext *gContext,
                           const Path *path)
{
    PathPoint *points = NULL;
    size_t pointCount = 0;
    if (!pathFlatten(path, 0.25, &points, &pointCount))
        return False;
    if (pointCount < 2) {
        free(points);
        return True;
    }

    int lineWidth = gContext->lineWidth;
    int capStyle = gContext->capStyle, joinStyle = gContext->joinStyle;
    Bool continuous =
        gContext->lineStyle == LineSolid ||
        (gContext->lineStyle == LineDoubleDash && fillHasBothColors(gContext));
    Bool ok = True;
    if (lineWidth > 0 && lineWidth <= UINT16_MAX &&
        (capStyle == CapButt || capStyle == CapNotLast ||
         capStyle == CapRound) &&
        continuous && integerStrokePoints(points, pointCount)) {
        for (size_t i = 1; i < pointCount; i++)
            coverButtSegment(cover, points[i - 1], points[i], lineWidth, 0, 1,
                             0, 0);
        size_t last = pointCount - 1;
        Bool closed = pointCount > 2 && points[0].x == points[last].x &&
                      points[0].y == points[last].y;
        if (!closed && capStyle == CapRound) {
            coverRoundCap(cover, points[0], lineWidth);
            coverRoundCap(cover, points[last], lineWidth);
        }
        if (joinStyle == JoinRound) {
            for (size_t i = 1; i < last; i++)
                coverRoundCap(cover, points[i], lineWidth);
            if (closed)
                coverRoundCap(cover, points[0], lineWidth);
        } else if (joinStyle == JoinBevel) {
            for (size_t i = 1; i < last; i++)
                coverBevelJoin(cover, points[i - 1], points[i], points[i + 1],
                               lineWidth);
            if (closed)
                coverBevelJoin(cover, points[last - 1], points[0], points[1],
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
                ok = coverAddPath(cover, &joins, WindingRule);
            pathFree(&joins);
        }
    } else if (lineWidth > 0) {
        Path outline;
        ok = pathInit(&outline);
        size_t start = 0;
        for (size_t i = 0; ok && i <= pointCount; i++) {
            if (i < pointCount && !pathPointIsBreak(points[i]))
                continue;
            if (i > start + 1)
                ok =
                    pathStrokePolyline(&outline, &points[start], i - start,
                                       (double) lineWidth, capStyle, joinStyle);
            start = i + 1;
        }
        /* Winding, as the outline overlaps itself at joins. */
        if (ok)
            ok = coverAddPath(cover, &outline, WindingRule);
        pathFree(&outline);
    } else {
        for (size_t i = 0; i + 1 < pointCount; i++) {
            if (pathPointIsBreak(points[i]) || pathPointIsBreak(points[i + 1]))
                continue;
            tiledCoverAddLine(cover, (int) lround(points[i].x),
                              (int) lround(points[i].y),
                              (int) lround(points[i + 1].x),
                              (int) lround(points[i + 1].y), True, NULL, NULL);
        }
    }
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

/* Add the pixels of a stroked path: those of odd dashes, unless one fill
 * supplies both colors, to offCover.
 */
static Bool coverAddDashedStroke(SDL_Renderer *renderer,
                                 const GraphicContext *gContext,
                                 const Path *path,
                                 TiledCover *cover,
                                 TiledCover *offCover)
{
    /* X covers a wide double dash without gaps when a tile or opaque stipple
     * already supplies both colors. An empty dash list has no pattern to apply.
     */
    if (gContext->lineStyle == LineSolid || gContext->numDashes == 0 ||
        (gContext->lineStyle == LineDoubleDash && fillHasBothColors(gContext)))
        return coverAddStroke(cover, gContext, path);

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

    Bool directedDashes = gContext->lineWidth > 0 &&
                          gContext->lineWidth <= UINT16_MAX &&
                          gContext->capStyle == CapButt &&
                          integerStrokePoints(points, pointCount);
    Bool closed = points[0].x == points[pointCount - 1].x &&
                  points[0].y == points[pointCount - 1].y;
    directedDashes = directedDashes && !closed &&
                     (pointCount == 2 || gContext->joinStyle == JoinMiter);
    Bool ordered = directedDashes && pointCount > 2 &&
                   gContext->lineStyle == LineDoubleDash;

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
                 coverAddPath(runs, &join, WindingRule);
            pathFree(&join);
            if (ok && ordered)
                ok = assignDashSpans(&piece, &paints[startOn],
                                     &paints[!startOn]);
        }
        previousOn = endOn;
    }
    if (ok && !directedDashes)
        ok = coverAddStroke(cover, gContext, &onPath);
    if (ok && !directedDashes && dashedLineStyle == LineDoubleDash)
        ok = coverAddStroke(offCover, gContext, &offPath);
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
    /* One cover for each color, so a raster operation applies once. */
    TiledCover cover, offCover;
    tiledCoverInit(&cover, renderer);
    tiledCoverInit(&offCover, renderer);
    Bool done =
        coverAddDashedStroke(renderer, GET_GC(gc), path, &cover, &offCover) &&
        tiledCoverFlush(&cover, renderer, d, gc, False) &&
        tiledCoverFlush(&offCover, renderer, d, gc, True);
    if (!done)
        LOG("A stroke could not be drawn\n");
    tiledCoverFree(&offCover);
    tiledCoverFree(&cover);
    return done;
}
