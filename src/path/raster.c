/*
 * Scanline path rasterization
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#include "raster.h"

#include <limits.h>
#include <math.h>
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
    Bool keepSegments; /* keep runs in order and apart, tall ones whole */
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

/* The dash that is current at the GC's dash offset; the GC must have dashes. */
static TiledDash tiledDashStart(const GraphicContext *gc)
{
    TiledDash dash = {gc, 0, (unsigned char) gc->dashes[0], True, 0};
    for (size_t i = 0; i < gc->numDashes; ++i)
        dash.period += (unsigned char) gc->dashes[i];
    /* An odd list counts twice, the colors swapped the second time. */
    if (gc->numDashes & 1u)
        dash.period *= 2;
    int64_t offset = gc->dashOffset % (int64_t) dash.period;
    if (offset < 0)
        offset += (int64_t) dash.period;
    tiledDashAdvance(&dash, (uint64_t) offset);
    return dash;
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

/* Merge overlapping or touching runs on each row into disjoint ones, then paint
 * everything once in the GC fill style.
 *
 * Returns False if the cover overflowed or the allocation failed (nothing is
 * painted then).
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
    if (!cover->keepSegments)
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
                prev->h += cur.h;
                merged = True;
            }
        }
        if (!merged)
            cover->runs[stacked++] = cur;
    }
    cover->count = cover->primitive = 0;
    /* A tile or opaque stipple supplies both colors itself. */
    return background && !fillHasBothColors(GET_GC(gc))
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

static Bool integerPoints(const PathPoint *points, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        if (!integerProtocolPoint(points[i]))
            return False;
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

/* Include the top and left ties of an integer-center circle. The caller unions
 * these caps and the segment before applying its raster operation.
 */
static void coverRoundCap(TiledCover *cover, PathPoint center, int width)
{
    int cx = (int) center.x, cy = (int) center.y;
    int top = cy - width / 2, bottom = cy + (width - 1) / 2;
    coverRecordRows(cover, top, bottom);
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
    Bool dashed = gContext->lineStyle != LineSolid && gContext->numDashes > 0;
    TiledDash dash = {0};
    if (dashed)
        dash = tiledDashStart(gContext);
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
    Bool ok = True;
    if (lineWidth > 0) {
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

/* How the two colors of a wide double dash meet where they overlap. */
typedef enum {
    DASH_LATER_WINS, /* the operation ignores the old pixel */
    DASH_BOTH,       /* both apply, in either order */
    DASH_GROUPS      /* X's span groups */
} DashOverlap;

/* The colors a wide double dash gave each pixel so far, a bit for each. */
typedef struct {
    unsigned char *pixels;
    int (*extents)[2]; /* the painted columns of each row, end excluded */
    int width;
    int firstRow[2], lastRow[2]; /* of each color, visible or not */
} DashPaint;

/* Give one primitive's spans its color, withdrawing any earlier coverage of the
 * other color where the raster operation calls for it.
 */
static void assignDashSpans(DashPaint *paint,
                            TiledCover *piece,
                            Bool on,
                            DashOverlap overlap)
{
    /* X's span groups use inclusive Y extents and a strict overlap test before
     * subtracting earlier paint. A shared endpoint row may stay in both groups
     * and receive the raster operation twice.
     */
    Bool withdraw =
        overlap == DASH_LATER_WINS ||
        (overlap == DASH_GROUPS && paint->firstRow[!on] < piece->lastRow &&
         piece->firstRow < paint->lastRow[!on]);
    unsigned char bit = 1 << on;
    for (size_t i = 0; i < piece->count; i++) {
        const SDL_Rect *run = &piece->runs[i];
        unsigned char *pixel =
            &paint->pixels[(size_t) run->y * paint->width + run->x];
        int *extent = paint->extents[run->y];
        if (extent[0] >= extent[1]) {
            extent[0] = run->x;
            extent[1] = run->x + run->w;
        } else {
            extent[0] = MIN(extent[0], run->x);
            extent[1] = MAX(extent[1], run->x + run->w);
        }
        for (int x = 0; x < run->w; x++)
            pixel[x] = withdraw ? bit : pixel[x] | bit;
    }
    paint->firstRow[on] = MIN(paint->firstRow[on], piece->firstRow);
    paint->lastRow[on] = MAX(paint->lastRow[on], piece->lastRow);
    piece->firstRow = INT_MAX;
    piece->lastRow = INT_MIN;
    piece->count = 0;
}

static void coverAddPaint(TiledCover *cover, const DashPaint *paint, Bool on)
{
    int top = MAX(paint->firstRow[on], 0);
    int bottom = MIN(paint->lastRow[on], cover->bounds.h - 1);
    for (int y = top; y <= bottom; y++) {
        const unsigned char *pixels = &paint->pixels[(size_t) y * paint->width];
        int end = paint->extents[y][1];
        for (int x = paint->extents[y][0]; x < end; x++) {
            int start = x;
            while (x < end && pixels[x] >> on & 1)
                x++;
            if (x > start)
                tiledCoverAddRun(cover, start, y, x - 1);
        }
    }
}

/* An edge of a wide line primitive. The X server rounds its constant once, then
 * steps it by the integer slope.
 */
typedef struct {
    int64_t dx, dy, constant;
    int x, y; /* the origin of the primitive */
    int top;  /* the first row */
} WideEdge;

static WideEdge wideEdge(double y0,
                         double constant,
                         int64_t dx,
                         int64_t dy,
                         int x,
                         int y)
{
    if (dy < 0) {
        dx = -dx;
        dy = -dy;
        constant = -constant;
    }
    return (WideEdge) {dx, dy, (int64_t) ceil(constant),
                       x,  y,  y + (int) ceil(y0)};
}

/* The first column to the right of the edge, itself included. */
static int64_t wideEdgeAt(const WideEdge *edge, int64_t row)
{
    return edge->x +
           ceilRatio(edge->constant + (row - edge->y) * edge->dx, edge->dy);
}

/* The left or right side of a convex primitive, from top to bottom. */
typedef struct {
    WideEdge edges[4];
    int count;
} WideSide;

static int64_t wideSideAt(const WideSide *side, int64_t row)
{
    int i = side->count - 1;
    while (i > 0 && side->edges[i].top > row)
        i--;
    return wideEdgeAt(&side->edges[i], row);
}

static void coverSides(TiledCover *cover,
                       const WideSide *left,
                       const WideSide *right,
                       int64_t top,
                       int64_t bottom)
{
    if (!left->count || !right->count)
        return;
    while (top < bottom && wideSideAt(left, top) >= wideSideAt(right, top))
        top++;
    while (top < bottom &&
           wideSideAt(left, bottom - 1) >= wideSideAt(right, bottom - 1))
        bottom--;
    coverRecordRows(cover, (int) top, (int) bottom - 1);
    top = MAX(top, 0);
    bottom = MIN(bottom, cover->bounds.h);
    for (int64_t y = top; y < bottom; y++)
        tiledCoverAddRun(cover, wideSideAt(left, y), y,
                         wideSideAt(right, y) - 1);
}

static void coverRows(TiledCover *cover,
                      int64_t left,
                      int64_t right,
                      int64_t top,
                      int64_t bottom)
{
    coverRecordRows(cover, (int) top, (int) bottom - 1);
    top = MAX(top, 0);
    bottom = MIN(bottom, cover->bounds.h);
    for (int64_t y = top; y < bottom; y++)
        tiledCoverAddRun(cover, left, y, right);
}

/* The slope from one vertex to the next, with constant = x * dy - y * dx. */
typedef struct {
    int64_t dx, dy;
    double constant;
} WideSlope;

/* Fill the convex polygon around (x, y) as miPolyBuildPoly does. */
static void coverPolygon(TiledCover *cover,
                         const PathPoint *vertices,
                         const WideSlope *slopes,
                         int count,
                         int x,
                         int y)
{
    int top = 0, bottom = 0;
    for (int i = 1; i < count; i++) {
        if (vertices[i].y < vertices[top].y)
            top = i;
        if (vertices[i].y >= vertices[bottom].y)
            bottom = i;
    }
    const WideSlope *in = &slopes[(top + count - 1) % count];
    const WideSlope *out = &slopes[top];
    Bool clockwise = in->dy * out->dx <= out->dy * in->dx;
    /* The side that follows the vertices, then the one against them. */
    WideSide sides[2] = {{.count = 0}, {.count = 0}};
    for (int side = 0; side < 2; side++) {
        int step = side ? count - 1 : 1;
        for (int i = top; i != bottom; i = (i + step) % count) {
            const WideSlope *slope = &slopes[side ? (i + step) % count : i];
            if (slope->dy)
                sides[side].edges[sides[side].count++] = wideEdge(
                    vertices[i].y, slope->constant, slope->dx, slope->dy, x, y);
        }
    }
    const WideSide *right = &sides[!clockwise], *left = &sides[clockwise];
    if (right->count)
        coverSides(cover, left, right, right->edges[0].top,
                   y + (int64_t) ceil(vertices[bottom].y));
}

/* The end of a segment: the offset of one corner from the end point, and the
 * direction into the segment.
 */
typedef struct {
    double xa, ya, constant;
    int64_t dx, dy;
    int x, y;
} WideFace;

/* A cut through a round cap or join along the face it belongs to. */
typedef struct {
    WideEdge edge;
    Bool left, flat; /* bounds the left side; follows a row */
    int row;
} CapClip;

static CapClip capClip(WideFace face, double constant, Bool join)
{
    int64_t dx = -face.dy, dy = face.dx;
    double ya = join ? fmin(face.ya, 0.0) : face.ya;
    Bool left = False;
    if (dy < 0 || (dy == 0 && dx > 0)) {
        dx = -dx;
        dy = -dy;
        if (!join)
            ya = -ya;
        left = True;
    }
    if (dx == 0 && dy == 0)
        dy = 1;
    CapClip clip = {.left = left, .flat = dy == 0};
    if (clip.flat) {
        clip.row = face.y + (int) ceil(face.ya);
    } else {
        clip.edge = wideEdge(ya, constant, dx, dy, face.x, face.y);
        clip.row = clip.edge.top;
    }
    return clip;
}

/* A circle around any point, less what the clips cut off, as miLineArcD. */
static void coverClippedCircle(TiledCover *cover,
                               double centerX,
                               double centerY,
                               int width,
                               CapClip *clips,
                               int clipCount)
{
    int xbase = (int) floor(centerX), row = (int) ceil(centerY);
    double x0 = centerX - xbase, y0 = centerY - row;
    double leftStep = 2 * x0 + 1, rightStep = 2 * x0 - 1, yk = 2 * y0 - 1;
    double radius = width / 2.0;
    int y = (int) floor(radius - y0 + 1);
    row -= y;
    int first = INT_MAX, last = INT_MAX;
    for (int i = 0; i < clipCount; i++) {
        CapClip *clip = &clips[i];
        if (clip->flat ? clip->left : (clip->edge.dx < 0) == clip->left)
            first = MIN(first, clip->row);
        else if (clip->flat)
            last = clip->row;
    }
    if (first == INT_MAX)
        first = row;
    double el = radius * radius - (y + y0) * (y + y0) - x0 * x0;
    double er = el + rightStep;
    int left = 1, right = 0;
    if (x0 < 0.5) {
        left = 0;
        el -= leftStep;
    }
    for (int half = 0; half < 2; half++) {
        int end = half ? (int) floor(1 - y0 - radius) : y0 < -0.5;
        if (half) {
            er = rightStep - 2 * right - er;
            el = 2 * left - leftStep - el;
        }
        if ((int64_t) row + y - end > last)
            end = last - row - y;
        while (y > end) {
            double k = 2 * y + yk;
            if (!half) {
                for (er += k; er > 0; er += rightStep - 2 * right)
                    right++;
                for (el += k; el >= 0; el += 2 * left - leftStep)
                    left--;
            } else {
                for (er -= k; er >= 0 && right >= 0;
                     er += rightStep - 2 * right)
                    right--;
                for (el -= k; el > 0 && left <= 0; el += 2 * left - leftStep)
                    left++;
            }
            y--;
            row++;
            if (row < first)
                continue;
            int64_t x1 = (int64_t) xbase + left, x2 = (int64_t) xbase + right;
            for (int i = 0; i < clipCount; i++) {
                CapClip *clip = &clips[i];
                /* A cut that starts above the circle never applies. */
                if (clip->flat || row != clip->row)
                    continue;
                clip->row++;
                int64_t x = wideEdgeAt(&clip->edge, row);
                if (clip->left)
                    x1 = MAX(x1, x);
                else
                    x2 = MIN(x2, x - 1);
            }
            if (x1 <= x2) {
                coverRecordRows(cover, row, row);
                tiledCoverAddRun(cover, x1, row, x2);
            }
        }
    }
}

/* One wide polyline in progress. */
typedef struct {
    SDL_Renderer *renderer;
    Drawable d;
    GC handle;
    const GraphicContext *gc;
    TiledCover *covers[2]; /* the background's and the foreground's */
    TiledCover piece;
    DashPaint paint;
    DashOverlap overlap;
    Bool ordered;  /* the colors can overlap */
    Bool separate; /* the operation applies again where pieces overlap */
    TiledDash dash;
    Bool solid; /* one dash without end */
} WideStroke;

static Bool dashDrawn(const WideStroke *stroke, Bool on)
{
    return on || stroke->gc->lineStyle == LineDoubleDash;
}

/* X tells the dashes apart by color, so equal ones overlap as one. */
static Bool strokeForeground(const WideStroke *stroke, Bool on)
{
    return on || stroke->gc->foreground == stroke->gc->background;
}

static TiledCover *strokeTarget(WideStroke *stroke, Bool on)
{
    on = strokeForeground(stroke, on);
    return stroke->ordered ? &stroke->piece : stroke->covers[on];
}

/* End a primitive that went to strokeTarget. */
static void strokeCommit(WideStroke *stroke, Bool on)
{
    on = strokeForeground(stroke, on);
    TiledCover *cover = stroke->covers[on];
    if (stroke->ordered) {
        if (stroke->piece.failed)
            cover->failed = True;
        else
            assignDashSpans(&stroke->paint, &stroke->piece, on,
                            stroke->overlap);
    } else if (stroke->separate) {
        cover->primitive = cover->count;

        /* Overlapping dashes cannot be merged, so paint them as they come, or
         * they would outgrow the cover.
         */
        if (cover->count >= MERGE_RUNS) {
            if (!tiledCoverFlush(cover, stroke->renderer, stroke->d,
                                 stroke->handle, !on))
                cover->failed = True;
        }
    }
}

/* A round cap on one face, or a round join between two. */
static void wideRound(WideStroke *stroke,
                      Bool on,
                      const WideFace *face,
                      const WideFace *other,
                      const PathPoint *center)
{
    int cap = stroke->gc->capStyle, join = stroke->gc->joinStyle;
    int width = stroke->gc->lineWidth;
    TiledCover *target = strokeTarget(stroke, on);
    PathPoint at = center ? *center : (PathPoint) {face->x, face->y};
    CapClip clips[2];
    int count = 0;
    if ((stroke->gc->lineStyle != LineSolid || width > 2) &&
        ((cap == CapRound && join != JoinRound) ||
         (join == JoinRound && cap == CapButt))) {
        if (other) {
            WideFace faces[2] = {*face, *other};
            double turn = (double) (other->dx * face->dy) -
                          (double) (face->dx * other->dy);
            WideFace *inner = &faces[turn < 0];
            inner->ya = -inner->ya;
            clips[count++] = capClip(faces[0], 0, True);
            clips[count++] = capClip(faces[1], 0, True);
        } else {
            clips[count++] = capClip(*face, center ? face->constant : 0, False);
        }
    }
    int64_t reach = (int64_t) width / 2 + 2;
    Bool visible = at.x + reach >= 0 && at.y + reach >= 0 &&
                   at.x - reach <= target->bounds.w &&
                   at.y - reach <= target->bounds.h;
    if (visible || stroke->overlap == DASH_GROUPS)
        coverClippedCircle(target, at.x, at.y, width, clips, count);
    strokeCommit(stroke, on);
}

/* Fill the quadrilateral of a dash around (x, y). Dashes beside the drawable
 * only matter for the rows they span.
 */
static void widePolygon(WideStroke *stroke,
                        Bool on,
                        const PathPoint *corners,
                        const WideSlope *slopes,
                        int x,
                        int y)
{
    TiledCover *target = strokeTarget(stroke, on);
    double left = corners[0].x, right = left;
    double top = corners[0].y, bottom = top;
    for (int i = 1; i < 4; i++) {
        left = fmin(left, corners[i].x);
        right = fmax(right, corners[i].x);
        top = fmin(top, corners[i].y);
        bottom = fmax(bottom, corners[i].y);
    }
    if (stroke->overlap == DASH_GROUPS ||
        (x + right >= -1 && x + left <= target->bounds.w + 1 &&
         y + bottom >= -1 && y + top <= target->bounds.h + 1))
        coverPolygon(target, corners, slopes, 4, x, y);
    strokeCommit(stroke, on);
}

static void wideJoin(WideStroke *stroke, Bool on, WideFace left, WideFace right)
{
    int style = stroke->gc->joinStyle, width = stroke->gc->lineWidth;
    Bool alone = width == 1 && stroke->overlap != DASH_GROUPS;
    /* One of the segments draws the joining pixel already. */
    if (alone && (left.dx > 0 || (left.dx == 0 && left.dy > 0) ||
                  right.dx > 0 || (right.dx == 0 && right.dy > 0)))
        return;
    if (style == JoinRound && !alone) {
        wideRound(stroke, on, &left, &right, NULL);
        return;
    }
    double turn = (double) (right.dx * left.dy) - (double) (left.dx * right.dy);
    if (turn == 0 && style != JoinRound)
        return;
    TiledCover *target = strokeTarget(stroke, on);
    if (alone && style != JoinMiter) {
        coverRows(target, left.x, left.x, left.y, (int64_t) left.y + 1);
        strokeCommit(stroke, on);
        return;
    }
    WideFace *inner = turn > 0 ? &left : &right;
    inner->xa = -inner->xa;
    inner->ya = -inner->ya;
    inner->dx = -inner->dx;
    inner->dy = -inner->dy;
    PathPoint vertices[4] = {{right.xa, right.ya}, {0, 0}, {left.xa, left.ya}};
    WideSlope slopes[4] = {{-right.dy, right.dx, 0}, {left.dy, -left.dx, 0}};
    int count = 3;
    if (style == JoinMiter) {
        double y = (left.dy * (right.xa * right.dy - right.ya * right.dx) -
                    right.dy * (left.xa * left.dy - left.ya * left.dx)) /
                   turn;
        const WideFace *side = left.dy ? &left : &right;
        double x =
            side->xa + (y - side->ya) * (double) side->dx / (double) side->dy;
        /* The miter limit: 1 / sin(5.5 degrees), squared. */
        if ((x * x + y * y) * 4 <= 108.856472512142 * width * width) {
            int sign = turn > 0 ? 1 : -1;
            vertices[3] = (PathPoint) {x, y};
            slopes[2] = (WideSlope) {sign * left.dx, sign * left.dy,
                                     sign * left.constant};
            slopes[3] = (WideSlope) {sign * right.dx, sign * right.dy,
                                     sign * right.constant};
            count = 4;
        }
    }
    if (count == 3) {
        double dx = right.xa - left.xa, dy = right.ya - left.ya;
        double scale = fmax(fabs(dx), fabs(dy));
        WideSlope *bevel = &slopes[2];
        bevel->dx = (int64_t) (dx * 65536 / scale);
        bevel->dy = (int64_t) (dy * 65536 / scale);
        bevel->constant = ((left.xa + right.xa) * bevel->dy -
                           (left.ya + right.ya) * bevel->dx) /
                          2;
    }
    coverPolygon(target, vertices, slopes, count, left.x, left.y);
    strokeCommit(stroke, on);
}

/* The projecting cap that a closed line gets at its start when it ends in a
 * gap, as miLineProjectingCap. On a vertical segment the X server's cap runs on
 * for the length of the segment, downwards either way.
 */
static void wideProjectingCap(WideStroke *stroke, WideFace face)
{
    int width = stroke->gc->lineWidth, half = width / 2;
    TiledCover *target = strokeTarget(stroke, True);
    int64_t x = face.x, y = face.y;
    if (face.dy == 0) {
        coverRows(target, x - half, x, y - half, y - half + width);
    } else if (face.dx == 0) {
        coverRows(target, x - half, x - half + width - 1,
                  y - (face.dy > 0 ? half : 0),
                  y + llabs(face.dy) + (face.dy > 0 ? 0 : half));
    } else {
        double xa = face.xa, ya = face.ya, k = face.constant;
        double offX = -ya, offY = xa;
        int64_t dx = face.dx, dy = face.dy;
        WideEdge right = wideEdge(ya, k, dx, dy, face.x, face.y);
        WideEdge left = wideEdge(-ya - offY, -k, dx, dy, face.x, face.y);
        if (dx < 0) {
            xa = -xa;
            ya = -ya;
        }
        double capX = xa - offX, capY = ya - offY;
        WideEdge top =
            wideEdge(capY, capX * dx + capY * dy, -dy, dx, face.x, face.y);
        WideEdge bottom = wideEdge(ya, 0, -dy, dx, face.x, face.y);

        /* The X server walks down the two sides by the heights of their edges.
         * One side has its long edge first, which starts below the cap but is
         * drawn from the first row on, and a height can be negative.
         */
        int end = face.y + (int) ceil(-ya);
        WideEdge *longEdge = dx < 0 ? &left : &right;
        WideEdge *far = dx < 0 ? &right : &left;
        const WideEdge *edges[2][2] = {{longEdge, &bottom}, {&top, far}};
        int heights[2][2] = {{bottom.top - longEdge->top, end - bottom.top},
                             {far->top - top.top, end - far->top}};
        const WideEdge *edge[2] = {NULL, NULL};
        int next[2] = {0, 0}, rows[2] = {0, 0}, at[2] = {0, 0};
        int row = top.top;
        /* The X server fails to allocate a negative total and draws nothing. */
        if (end < row)
            return;
        while ((next[0] < 2 || rows[0]) && (next[1] < 2 || rows[1])) {
            for (int side = 0; side < 2; side++) {
                if (rows[side] || next[side] == 2)
                    continue;
                edge[side] = edges[side][next[side]];
                rows[side] = heights[side][next[side]++];
                at[side] = edge[side]->top;
            }
            int height = MIN(rows[0], rows[1]);
            rows[0] -= height;
            rows[1] -= height;
            for (; height > 0; height--, row++) {
                int64_t x[2];
                for (int side = 0; side < 2; side++)
                    x[side] = wideEdgeAt(edge[side], at[side]++);
                int64_t first = x[dx > 0], last = x[dx < 0] - 1;
                if (first <= last)
                    coverRows(target, first, last, row, (int64_t) row + 1);
            }
        }
    }
    strokeCommit(stroke, True);
}

enum { TOP, RIGHT, BOTTOM, LEFT };

static void wideStartCap(WideStroke *stroke,
                         Bool on,
                         WideFace face,
                         const PathPoint *corners,
                         const WideSlope *slopes,
                         const PathPoint *center)
{
    face.ya = face.dx < 0 ? -corners[LEFT].y : corners[TOP].y;
    face.constant = slopes[LEFT].constant * (face.dx < 0 ? 1 : -1);
    wideRound(stroke, on, &face, NULL, center);
}

static void shiftCorners(PathPoint *corners, int a, int b, double x, double y)
{
    corners[a].x += x;
    corners[a].y += y;
    corners[b].x += x;
    corners[b].y += y;
}

/* The constant of the edge across a segment at a corner. Which of the two
 * corners it is taken from can change how it rounds.
 */
static double projectedConstant(const PathPoint *corner, int64_t dx, int64_t dy)
{
    return corner->x * dx + corner->y * dy;
}

/* Draw the dashes of one segment and report its two faces. The corners are in
 * the order of miWideDashSegment, named for a segment that goes down and to the
 * right.
 */
static void wideSegment(WideStroke *stroke,
                        PathPoint a,
                        PathPoint b,
                        Bool projectStart,
                        Bool projectEnd,
                        WideFace *startFace,
                        WideFace *endFace)
{
    int x1 = (int) a.x, y1 = (int) a.y, x2 = (int) b.x, y2 = (int) b.y;
    int64_t dx = x2 - x1, dy = y2 - y1;
    double half = stroke->gc->lineWidth / 2.0;
    double length =
        !dx || !dy ? (double) llabs(dx + dy) : hypot((double) dx, (double) dy);
    /* Half the width along the segment. The X server divides first. */
    double scale = half / length;
    double alongX = dy ? scale * dx : copysign(half, (double) dx);
    double alongY = dx ? scale * dy : copysign(half, (double) dy);
    if (!dx)
        alongX = 0;
    if (!dy)
        alongY = 0;
    double k = half * length;
    Bool gaps = stroke->gc->lineStyle == LineOnOffDash;
    Bool projecting = gaps && stroke->gc->capStyle == CapProjecting;
    Bool round = gaps && stroke->gc->capStyle == CapRound;

    WideSlope slopes[4] = {
        {dx, dy, k}, {-dy, dx, 0}, {-dx, -dy, k}, {dy, -dx, 0}};
    PathPoint corners[4];
    corners[TOP] = corners[RIGHT] = (PathPoint) {alongY, -alongX};
    corners[BOTTOM] = corners[LEFT] = (PathPoint) {-alongY, alongX};
    if (projectStart) {
        shiftCorners(corners, TOP, LEFT, -alongX, -alongY);
        slopes[LEFT].constant = alongX * dx + alongY * dy;
        if (stroke->solid) {
            /* Round before the edge moves to the end of the segment, to the
             * side that wideEdge would.
             */
            double constant =
                projectedConstant(&corners[dx > 0 ? TOP : LEFT], dx, dy);
            slopes[LEFT].constant = dx > 0 ? -ceil(constant) : ceil(-constant);
        }
    }
    WideFace startCap = {.dx = dx, .dy = dy, .x = x1, .y = y1};
    WideFace endCap = {.dx = -dx, .dy = -dy, .x = x1, .y = y1};
    PathPoint from = {x1, y1}, to = {0, 0};
    double remaining = length;
    Bool first = True;
    while (!stroke->solid && remaining > stroke->dash.remaining) {
        double stepX = stroke->dash.remaining * (double) dx / length;
        double stepY = stroke->dash.remaining * (double) dy / length;
        to = (PathPoint) {from.x + stepX, from.y + stepY};
        shiftCorners(corners, RIGHT, BOTTOM, stepX, stepY);
        slopes[RIGHT].constant = corners[RIGHT].x * dx + corners[RIGHT].y * dy;

        Bool on = stroke->dash.on;
        if (dashDrawn(stroke, on)) {
            PathPoint piece[4];
            WideSlope pieceSlopes[4];
            for (int i = 0; i < 4; i++) {
                piece[i] = corners[i];
                pieceSlopes[i] = slopes[i];
            }
            if (projecting) {
                for (int i = 0; i < 4; i++) {
                    int sign = i == RIGHT || i == BOTTOM ? 1 : -1;
                    if (sign < 0 && first)
                        continue;
                    piece[i].x += sign * alongX;
                    piece[i].y += sign * alongY;
                }
                pieceSlopes[RIGHT].constant =
                    piece[RIGHT].x * dx + piece[RIGHT].y * dy;
                if (!first)
                    pieceSlopes[LEFT].constant =
                        -piece[LEFT].x * dx - piece[LEFT].y * dy;
            }
            widePolygon(stroke, on, piece, pieceSlopes, x1, y1);
            if (round) {
                if (!first)
                    wideStartCap(stroke, on, startCap, corners, slopes, &from);
                endCap.ya = dx < 0 ? corners[BOTTOM].y : -corners[RIGHT].y;
                endCap.constant =
                    dx < 0 ? slopes[RIGHT].constant : -slopes[RIGHT].constant;
                wideRound(stroke, on, &endCap, NULL, &to);
            }
        }
        remaining -= stroke->dash.remaining;
        tiledDashAdvance(&stroke->dash, stroke->dash.remaining);
        from = to;
        corners[TOP] = corners[RIGHT];
        corners[LEFT] = corners[BOTTOM];
        slopes[LEFT].constant = -slopes[RIGHT].constant;
        first = False;
    }

    Bool on = stroke->dash.on;
    if (dashDrawn(stroke, on)) {
        /* The last dash is relative to the end of the segment. */
        shiftCorners(corners, TOP, LEFT, -dx, -dy);
        corners[RIGHT] = (PathPoint) {alongY, -alongX};
        corners[BOTTOM] = (PathPoint) {-alongY, alongX};
        slopes[RIGHT].constant = 0;
        if (projectEnd) {
            shiftCorners(corners, RIGHT, BOTTOM, alongX, alongY);
            slopes[RIGHT].constant = projectedConstant(
                &corners[stroke->solid && dx < 0 ? BOTTOM : RIGHT], dx, dy);
        }
        if (!first && projecting) {
            shiftCorners(corners, TOP, LEFT, -alongX, -alongY);
            slopes[LEFT].constant =
                -corners[LEFT].x * dx - corners[LEFT].y * dy;
        } else {
            slopes[LEFT].constant += (double) (dx * dx + dy * dy);
        }
        widePolygon(stroke, on, corners, slopes, x2, y2);
        if (!first && round) {
            startCap.x = x2;
            startCap.y = y2;
            wideStartCap(stroke, on, startCap, corners, slopes, &from);
        }
    }
    /* Only whole units carry over to the next segment. */
    if (!stroke->solid) {
        unsigned int left = (unsigned int) (stroke->dash.remaining - remaining);
        tiledDashAdvance(&stroke->dash, stroke->dash.remaining - left);
    }

    *startFace = (WideFace) {alongY, -alongX, k, dx, dy, x1, y1};
    *endFace = (WideFace) {-alongY, alongX, k, -dx, -dy, x2, y2};
}

/* A wide line of integer points, pixel for pixel as miWideDash and miWideLine
 * in the X server: each dash is a polygon of its own, capped as a line would
 * be, and a closed line joins its ends if both are drawn. A solid line is one
 * dash without end.
 */
static Bool coverWideLine(SDL_Renderer *renderer,
                          Drawable d,
                          GC handle,
                          const PathPoint *points,
                          size_t count,
                          TiledCover *cover,
                          TiledCover *offCover,
                          Bool solid)
{
    const GraphicContext *gc = GET_GC(handle);
    /* An invalid function draws as a copy. */
    unsigned int operation = (unsigned int) gc->function;
    if (operation > GXset)
        operation = GXcopy;

    /* The X server collects the pixels of a line first if the operation, done
     * twice, would show.
     */
    Bool careful = (operation & 0xc) == 0x8 || (operation & 0x3) == 0x2;
    Bool grouped = careful && (count > 2 || gc->capStyle == CapRound);
    Bool separate = careful && !grouped;
    WideStroke stroke = {
        .renderer = renderer,
        .d = d,
        .handle = handle,
        .gc = gc,
        .covers = {offCover, cover},
        .overlap = grouped                                     ? DASH_GROUPS
                   : ((operation >> 1) & 5) == (operation & 5) ? DASH_LATER_WINS
                                                               : DASH_BOTH,
        .ordered = gc->lineStyle == LineDoubleDash && !separate && !solid,
        .separate = separate,
        .dash = solid ? (TiledDash) {.on = True} : tiledDashStart(gc),
        .solid = solid,
    };
    cover->keepSegments = offCover->keepSegments = stroke.separate;
    if (stroke.ordered) {
        int w = cover->bounds.w, h = cover->bounds.h;
        if (w <= 0 || h <= 0)
            return True;
        stroke.paint = (DashPaint) {
            .pixels = calloc((size_t) w, (size_t) h),
            .extents = calloc((size_t) h, sizeof(*stroke.paint.extents)),
            .width = w,
            .firstRow = {INT_MAX, INT_MAX},
            .lastRow = {INT_MIN, INT_MIN},
        };
        if (!stroke.paint.pixels || !stroke.paint.extents) {
            free(stroke.paint.extents);
            free(stroke.paint.pixels);
            return False;
        }
        tiledCoverInit(&stroke.piece, renderer);
    }

    const PathPoint *last = &points[count - 1];
    Bool closed = points[0].x == last->x && points[0].y == last->y;
    Bool projecting = gc->capStyle == CapProjecting;
    Bool round = gc->capStyle == CapRound;
    Bool drawn = False, firstOn = False, previousOn = False;
    WideFace firstFace = {0}, startFace, endFace = {0}, previousFace = {0};
    for (size_t i = 1; i < count && !cover->failed && !offCover->failed; i++) {
        PathPoint a = points[i - 1], b = points[i];
        if (a.x == b.x && a.y == b.y)
            continue;
        Bool startOn = stroke.dash.on;
        wideSegment(&stroke, a, b, projecting && !closed && !drawn,
                    projecting && i == count - 1 && !(closed && firstOn),
                    &startFace, &endFace);
        if (dashDrawn(&stroke, startOn)) {
            if (drawn && dashDrawn(&stroke, previousOn)) {
                wideJoin(&stroke, startOn, startFace, previousFace);
            } else if (!drawn && closed) {
                firstFace = startFace;
                firstOn = startOn;
            } else if (round) {
                wideRound(&stroke, startOn, &startFace, NULL, NULL);
            }
        }
        /* The dash that reached the end, even if it ended there. */
        previousOn = True;
        if (!solid)
            previousOn = stroke.dash.on ^
                         (stroke.dash.remaining ==
                          (unsigned char) gc->dashes[stroke.dash.index]);
        previousFace = endFace;
        drawn = True;
    }

    if (!drawn) {
        /* All points coincide. */
        Bool on = stroke.dash.on;
        if (solid && round) {
            /* The two caps of a line to the right, which may leave out some of
             * the circle.
             */
            double half = gc->lineWidth / 2.0;
            int x = (int) points[0].x, y = (int) points[0].y;
            WideFace start = {.ya = -half, .x = x, .y = y};
            WideFace end = {.ya = half, .dx = -1, .x = x, .y = y};
            wideRound(&stroke, True, &start, NULL, NULL);
            wideRound(&stroke, True, &end, NULL, NULL);
        } else if (dashDrawn(&stroke, on) && round) {
            coverRoundCap(strokeTarget(&stroke, on), points[0], gc->lineWidth);
        } else if (dashDrawn(&stroke, on) && projecting) {
            int64_t left = (int64_t) points[0].x - gc->lineWidth / 2;
            int64_t top = (int64_t) points[0].y - gc->lineWidth / 2;
            coverRows(strokeTarget(&stroke, on), left, left + gc->lineWidth - 1,
                      top, top + gc->lineWidth);
        }
        strokeCommit(&stroke, on);
    } else if (dashDrawn(&stroke, previousOn)) {
        if (closed && dashDrawn(&stroke, firstOn))
            wideJoin(&stroke, previousOn, firstFace, endFace);
        else if (round)
            wideRound(&stroke, previousOn, &endFace, NULL, NULL);
    } else if (closed && firstOn) {
        if (projecting)
            wideProjectingCap(&stroke, firstFace);
        else if (round)
            wideRound(&stroke, True, &firstFace, NULL, NULL);
    }

    if (stroke.ordered) {
        coverAddPaint(cover, &stroke.paint, True);
        coverAddPaint(offCover, &stroke.paint, False);
        free(stroke.paint.extents);
        free(stroke.paint.pixels);
        tiledCoverFree(&stroke.piece);
    }
    return !cover->failed && !offCover->failed;
}

static Bool coverAddDashedStroke(SDL_Renderer *renderer,
                                 Drawable d,
                                 GC gc,
                                 const Path *path,
                                 TiledCover *cover,
                                 TiledCover *offCover,
                                 Bool *backgroundFirst)
{
    const GraphicContext *gContext = GET_GC(gc);

    /* X covers a wide double dash without gaps when a tile or opaque stipple
     * already supplies both colors. An empty dash list has no pattern to apply.
     */
    Bool solid =
        gContext->lineStyle == LineSolid || gContext->numDashes == 0 ||
        (gContext->lineStyle == LineDoubleDash && fillHasBothColors(gContext));

    PathPoint *points = NULL;
    size_t pointCount = 0;
    Bool ok = False;
    if (!pathFlatten(path, 0.25, &points, &pointCount))
        goto cleanup;
    if (pointCount < 2) {
        ok = True;
        goto cleanup;
    }

    Bool integer = gContext->lineWidth > 0 &&
                   gContext->lineWidth <= UINT16_MAX &&
                   integerPoints(points, pointCount);
    if (solid && !integer) {
        ok = coverAddStroke(cover, gContext, path);
        goto cleanup;
    }
    if (integer) {
        *backgroundFirst = True;
        ok = coverWideLine(renderer, d, gc, points, pointCount, cover, offCover,
                           solid);
        goto cleanup;
    }

    /* Split the flattened polyline into on/off sub-paths by dash phase, then
     * stroke each with the appropriate color via the helper above.
     */
    Path onPath;
    Path offPath;
    if (!pathInit(&onPath))
        goto cleanup;
    if (!pathInit(&offPath)) {
        pathFree(&onPath);
        goto cleanup;
    }
    TiledDash dash = tiledDashStart(gContext);
    size_t dashIndex = dash.index;
    double dashLeft = dash.remaining;
    Bool dashOn = dash.on;
    ok = True;

    /* Dash state lives outside the contour loop: X11 carries phase across
     * MoveTo boundaries instead of restarting per subpath.
     */
    int dashedLineStyle = gContext->lineStyle;

    /* A dash that runs through a polyline vertex stays one sub-path, so the
     * stroker applies the join style there instead of capping both sides.
     */
    Bool onOpen = False, offOpen = False;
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
        double pos = 0.0;
        while (ok && pos < len) {
            double run = fmin(dashLeft, len - pos);
            double t0 = pos / len;
            Bool lastRun = run == len - pos;
            double t1 = lastRun ? 1.0 : (pos + run) / len;
            PathPoint p0 = {a.x + dx * t0, a.y + dy * t0};
            PathPoint p1 = {a.x + dx * t1, a.y + dy * t1};
            Path *target = dashOn ? &onPath : &offPath;
            Bool *open = dashOn ? &onOpen : &offOpen;
            if (dashOn || dashedLineStyle == LineDoubleDash) {
                ok = (*open ? True : pathMoveTo(target, p0.x, p0.y)) &&
                     pathLineTo(target, p1.x, p1.y);
                *open = True;
            }
            pos = lastRun ? len : pos + run;
            dashLeft -= run;
            if (dashLeft <= 0.0) {
                dashIndex = (dashIndex + 1) % gContext->numDashes;
                dashLeft = (unsigned char) gContext->dashes[dashIndex];
                dashOn = !dashOn;
                onOpen = offOpen = False;
            }
        }

        /* The wide-dash protocol renderer carries an integer dash remainder
         * between segments even for a segment with a fractional length.
         */
        if (gContext->lineWidth > 0) {
            dashLeft = floor(dashLeft);
            if (dashLeft == 0.0) {
                dashIndex = (dashIndex + 1) % gContext->numDashes;
                dashLeft = (unsigned char) gContext->dashes[dashIndex];
                dashOn = !dashOn;
                onOpen = offOpen = False;
            }
        }
    }
    if (ok)
        ok = coverAddStroke(cover, gContext, &onPath);
    if (ok && dashedLineStyle == LineDoubleDash)
        ok = coverAddStroke(offCover, gContext, &offPath);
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
    Bool backgroundFirst = False;
    Bool done = coverAddDashedStroke(renderer, d, gc, path, &cover, &offCover,
                                     &backgroundFirst);
    for (int i = 0; done && i < 2; i++) {
        Bool background = backgroundFirst == !i;
        done = tiledCoverFlush(background ? &offCover : &cover, renderer, d, gc,
                               background);
    }
    if (!done)
        LOG("A stroke could not be drawn\n");
    tiledCoverFree(&offCover);
    tiledCoverFree(&cover);
    return done;
}

/* Lengths along a quarter of an ellipse from its horizontal axis, a degree
 * apart, by which the X server finds where the dashes of an arc end.
 */
typedef struct {
    double length[91];
} ArcLengths;

enum { ARC_DEGREE = 64, ARC_QUARTER = 90 * 64, ARC_TURN = 360 * 64 };

/* Cosine and sine of an angle in degrees, exact on the axes. */
static PathPoint directionAt(double degrees)
{
    static const PathPoint axes[] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};
    double quarters = degrees / 90;
    if (floor(quarters) == quarters)
        return axes[(int64_t) quarters & 3];
    double radians = degrees * M_PI / 180.0;
    return (PathPoint) {cos(radians), sin(radians)};
}

static PathPoint arcDirection(double angle)
{
    return directionAt(angle / ARC_DEGREE);
}

static void arcLengths(ArcLengths *lengths, double rx, double ry)
{
    lengths->length[0] = 0;
    PathPoint previous = {rx, 0};
    for (int i = 1; i <= 90; i++) {
        PathPoint at = arcDirection(i * ARC_DEGREE);
        at = (PathPoint) {at.x * rx, at.y * ry};
        lengths->length[i] = lengths->length[i - 1] +
                             hypot(at.x - previous.x, at.y - previous.y);
        previous = at;
    }
}

/* The length from angle 0 to an angle that is not negative. */
static double arcLengthAt(const ArcLengths *lengths, int angle)
{
    /* Add up one quarter at a time, for the rounding of the X server. */
    double quarter = lengths->length[90], total = 0;
    Bool odd = False;
    for (; angle >= ARC_QUARTER; angle -= ARC_QUARTER) {
        total += quarter;
        odd = !odd;
    }
    if (odd)
        angle = ARC_QUARTER - angle;
    int degree = angle / ARC_DEGREE, excess = angle % ARC_DEGREE;
    double length = lengths->length[degree];
    if (excess)
        length += (lengths->length[degree + 1] - length) * excess / ARC_DEGREE;
    return total + (odd ? quarter - length : length);
}

/* The inverse, rounded down within a quarter as the X server does. */
static int arcAngleAt(const ArcLengths *lengths, double length)
{
    double quarter = lengths->length[90];
    if (quarter == 0)
        return 2 * ARC_TURN;
    int angle = 0;
    Bool odd = False;
    while (length >= quarter) {
        angle += ARC_QUARTER;
        length -= quarter;
        odd = !odd;
    }
    if (odd)
        length = quarter - length;
    int low = 0, high = 90;
    while (high - low > 1) {
        int middle = (low + high) / 2;
        if (length > lengths->length[middle])
            low = middle;
        else
            high = middle;
    }
    double from = lengths->length[low];
    int within =
        (int) (low * ARC_DEGREE +
               (length - from) / (lengths->length[high] - from) * ARC_DEGREE);
    return angle + (odd ? ARC_QUARTER - within : within);
}

/* The end of a dash that starts at an angle, no further than the arc's end.
 * Takes what the arc used from the length.
 */
static int arcDashEnd(const ArcLengths *lengths,
                      int start,
                      int end,
                      int *length)
{
    Bool backwards = end < start;
    if (backwards) {
        start = ARC_TURN - start;
        end = ARC_TURN - end;
    }
    double from = arcLengthAt(lengths, start);
    int angle = arcAngleAt(lengths, from + *length);
    if (angle > end) {
        angle = end;
        *length = (int) (*length - (arcLengthAt(lengths, end) - from));
    } else {
        *length = 0;
    }
    /* Always move, even if a dash is shorter than an angle can tell. */
    if (angle == start)
        angle++;
    return backwards ? ARC_TURN - angle : angle;
}

/* An arc about (x + rx, y + ry). Offsets are taken from that center and rounded
 * after rx and ry are added, but before x and y are, as in the X server.
 */
typedef struct {
    int x, y;
    double rx, ry, half;
} WideArc;

/* The offset of an arc's point at an angle, and half the line width along its
 * normal, which points away from the center.
 */
static PathPoint arcNormal(const WideArc *arc, double degrees, PathPoint *point)
{
    PathPoint direction = directionAt(degrees);
    *point = (PathPoint) {arc->rx * direction.x, -arc->ry * direction.y};
    double x = arc->ry * direction.x, y = -arc->rx * direction.y;
    double scale = arc->half / hypot(x, y);
    return (PathPoint) {x * scale, y * scale};
}

/* The ellipse offset solver below is adapted from Xorg miarc.c.
 *
 * Copyright 1987, 1998  The Open Group
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that copyright
 * notice and this permission notice appear in supporting documentation.
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * OPEN GROUP BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * Except as contained in this notice, the name of The Open Group shall not be
 * used in advertising or otherwise to promote the sale, use or other dealings
 * in this Software without prior written authorization from The Open Group.
 *
 * Copyright 1987 by Digital Equipment Corporation, Maynard, Massachusetts.
 *
 * All Rights Reserved
 *
 * Permission to use, copy, modify, and distribute this software and its
 * documentation for any purpose and without fee is hereby granted, provided
 * that the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Digital not be used in advertising or
 * publicity pertaining to distribution of the software without specific,
 * written prior permission.
 *
 * DIGITAL DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE, INCLUDING ALL
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO EVENT SHALL DIGITAL
 * BE LIABLE FOR ANY SPECIAL, INDIRECT OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* The offset curve of an ellipse intersects a row at the roots of a quartic.
 * Keep the root selection and rounding of Xorg's miComputeEllipseSpans so ties
 * and folded inner curves agree with the X server.
 */
typedef struct {
    double width, height, radiusSquared;
    double cubicY, quarticY, quarticConstant;
} EllipseOffsets;

static EllipseOffsets ellipseOffsets(const WideArc *arc)
{
    double w = arc->rx, h = arc->ry, r = arc->half;
    double h2 = h * h, h4 = h2 * h2, difference = w * w - h2;
    double wr = w * r;
    return (EllipseOffsets) {
        .width = w,
        .height = h,
        .radiusSquared = r * r,
        .cubicY = wr * h2 / (2 * difference),
        .quarticY = h4 / difference,
        .quarticConstant = (h4 - wr * wr) / difference,
    };
}

static double ellipseRootX(const EllipseOffsets *shape,
                           double row,
                           double y,
                           int side)
{
    if (y > shape->height - 0.000001)
        y = shape->height;
    double t = y / shape->height;
    double x = shape->width * sqrt(1 - t * t);
    double dy = row - y;
    return x + side * sqrt(fmax(0, shape->radiusSquared - dy * dy));
}

static void ellipseRowEdges(const EllipseOffsets *shape,
                            double row,
                            double *outer,
                            double *inner)
{
    double n = (row * row + shape->quarticConstant) / 6;
    double cube = n * n * n, v = shape->cubicY * row;
    double t = cube + v * v, discriminant = cube + t;
    double z;
    int flip = 0;
    if (discriminant < 0) {
        double b = n, d = cube;
        if ((b < 0) == (t < 0)) {
            b = -b;
            d = -d;
        }
        z = n - 2 * b * cos(acos(-t / d) / 3);
        flip = (z < 0) == (v < 0) ? 2 : 1;
    } else {
        double d = v * sqrt(discriminant);
        z = n + cbrt(t + d) + cbrt(t - d);
    }
    double a = sqrt(2 * z - shape->quarticConstant);
    double shift = (shape->quarticY - z) * row / a;
    double b = row - a;
    double d = b * b - 4 * (z + shift);
    double limit = shape->height + 0.000001;
    Bool found = False;
    *inner = 0;
    if (d >= 0) {
        double y = (b + sqrt(d)) / 2;
        if (0 <= y && y < limit) {
            found = True;
            if (flip == 2)
                *inner = ellipseRootX(shape, row, y, -1);
            else
                *outer = ellipseRootX(shape, row, y, 1);
        }
    }
    b = row + a;
    d = b * b - 4 * (z - shift);
    if (d < 0 && !found)
        d = 0; /* Precision loss near the axis can hide a repeated root. */
    if (d >= 0) {
        double root = sqrt(d);
        double y = (b + root) / 2;
        if (y < limit)
            *inner = ellipseRootX(shape, row, y, -1);
        y = (b - root) / 2;
        if (y >= 0) {
            if (flip == 1)
                *inner = ellipseRootX(shape, row, y, -1);
            else
                *outer = ellipseRootX(shape, row, y, 1);
        }
    }
}

typedef struct {
    int left, leftWidth, right, rightWidth;
} EllipseSpan;

static EllipseSpan ellipseSpan(double fraction, double outer, double inner)
{
    int left = (int) ceil(fraction - outer);
    int right = (int) ceil(fraction + inner);
    int other = (int) ceil(fraction - inner);
    int end = (int) ceil(fraction + outer);
    if (inner > 0)
        return (EllipseSpan) {left, other - left, right, end - right};
    return (EllipseSpan) {left, end - left, 0, 0};
}

static void coverEllipseSpan(TiledCover *cover,
                             int cx,
                             int row,
                             EllipseSpan span)
{
    int left = cx + span.left, right = cx + span.right;
    tiledCoverAddRun(cover, left, row, left + span.leftWidth - 1);
    tiledCoverAddRun(cover, right, row, right + span.rightWidth - 1);
}

static void coverWideCircle(TiledCover *cover, const WideArc *arc, Bool tip)
{
    double radius = arc->rx, outer = radius + arc->half;
    double inner = radius - arc->half;
    double cx = arc->x + radius, cy = arc->y + radius;
    int top = MAX(0, (int) floor(cy - outer) + 1);
    int stop = MIN(cover->bounds.h, (int) ceil(cy + outer));
    for (int row = top; row < stop; row++) {
        double y = fabs(row - cy);
        double edge = sqrt((outer - y) * (outer + y));
        double hole = y < inner ? sqrt((inner - y) * (inner + y)) : 0;
        EllipseSpan span = ellipseSpan(cx - floor(cx), edge, hole);
        Bool holeTip = tip && inner > 0 && row == cy - inner;
        if (holeTip) {
            span.right = 1;
            span.rightWidth = span.left + span.leftWidth - 1;
            span.leftWidth = -span.left;
        }
        coverEllipseSpan(cover, (int) floor(cx), row, span);
    }
}

static void coverWideEllipse(TiledCover *cover, const WideArc *arc)
{
    double w = arc->rx, h = arc->ry, r = arc->half;
    int cx = arc->x + (int) w, cy = arc->y + (int) h;
    double fraction = w - (int) w, dy = h - (int) h;
    Bool topPixel = fraction == 0 && r == floor(r);
    if (topPixel)
        tiledCoverAddRun(cover, cx, arc->y - (int) r, cx);
    if (w == h) {
        coverWideCircle(cover, arc, topPixel);
        return;
    }

    int k = (int) h + ((int) (2 * r) - 1) / 2;
    int odd = dy != 0, rows = k + odd;
    EllipseOffsets shape = ellipseOffsets(arc);
    double edge, hole;

    /* If the hole starts exactly at a pixel, the upper half skips that pixel
     * and the lower half includes it. That row is the last without a hole. It
     * is where the hole should begin, give or take rounding.
     */
    int tip = -1;
    if (topPixel && r < h && h * r <= w * w) {
        const int slack = 3;
        int near = MAX(k - (int) (h - r) - slack, 0);
        tip = near - 1;
        for (int i = near; i < MIN(near + 2 * slack + 2, rows); i++) {
            ellipseRowEdges(&shape, k - i + dy, &edge, &hole);
            tip += hole <= 0;
        }
    }
    int height = cover->bounds.h;
    int solved = -1; /* the row above one that needs its edge */
    edge = 0;
    for (int i = 0; i < rows; i++) {
        int upper = cy - k + i, lower = cy + k - i + odd;
        if ((upper < 0 || upper >= height) && (lower < 0 || lower >= height))
            continue;

        /* Where rounding loses the outer root, the server keeps the edge of the
         * row before, which may be one skipped here.
         */
        if (solved != i - 1)
            edge = -1;
        ellipseRowEdges(&shape, k - i + dy, &edge, &hole);
        for (int j = i - 1; edge < 0 && j >= 0; j--) {
            double unused;
            ellipseRowEdges(&shape, k - j + dy, &edge, &unused);
        }
        if (edge < 0)
            edge = 0;
        solved = i;
        EllipseSpan span = ellipseSpan(fraction, edge, hole);
        if (i == tip) {
            span.leftWidth = -span.left;
            span.right = 1;
            span.rightWidth = span.leftWidth;
            tiledCoverAddRun(cover, cx, lower, cx);
        }
        coverEllipseSpan(cover, cx, upper, span);
        coverEllipseSpan(cover, cx, lower, span);
    }

    if (dy == 0) {
        double constant = shape.quarticConstant;
        hole = w - r;
        if (r >= h && r <= w)
            hole = 0;
        else if (constant < 0 && -constant < h * h)
            hole = fmin(hole, w * sqrt(1 + constant / (h * h)) -
                                  sqrt(r * r + constant));
        EllipseSpan middle = ellipseSpan(fraction, w + r, hole);
        coverEllipseSpan(cover, cx, cy, middle);
    }
}

/* Widen the columns [x[0], x[1]) of a row to where an edge crosses it. */
static void arcEdgeAt(PathPoint a, PathPoint b, int row, double x[2])
{
    if (a.y > b.y) {
        PathPoint swap = a;
        a = b;
        b = swap;
    }
    if (row < a.y || row > b.y || a.y == b.y)
        return;
    double at = a.x + (b.x - a.x) * (row - a.y) / (b.y - a.y);
    x[0] = fmin(x[0], at);
    x[1] = fmax(x[1], at);
}

/* How far to go along an arc between two triangles. Neither the arc nor the
 * edge at half the line width may bend by more than a hundredth of a pixel.
 */
typedef struct {
    double angle;  /* for the arc, in degrees */
    double normal; /* for the edge, in radians */
    Bool even;     /* the arc always needs the smaller step */
} ArcStep;

static ArcStep arcStep(const WideArc *arc)
{
    double large = fmax(arc->rx, arc->ry), small = fmin(arc->rx, arc->ry);
    ArcStep step = {
        .angle = 2 * acos(1 - fmin(1, 0.01 / large)) * 180 / M_PI,
        .normal = 2 * acos(1 - fmin(1, 0.01 / arc->half)),
    };
    step.even = step.angle < 0.99 * step.normal * 180 / M_PI * small / large;
    return step;
}

/* The next angle in degrees. At the tip of a thin ellipse the normal turns much
 * faster than the angle.
 */
static double nextArcAngle(const WideArc *arc,
                           const ArcStep *step,
                           double angle)
{
    if (step->even)
        return angle + step->angle;
    PathPoint at = directionAt(angle);
    double normal = atan2(arc->rx * at.y, arc->ry * at.x) + step->normal;
    double next = atan2(arc->ry * sin(normal), arc->rx * cos(normal));
    double ahead = fmod(next * 180 / M_PI - angle, 360);
    if (ahead < 0)
        ahead += 360;

    /* Rounding can leave the angle behind. The least step has to stay below one
     * at the tip of the thinnest ellipse, which is about 0.0000014.
     */
    if (ahead < 0.000001 || ahead > 180)
        ahead = 0.000001;
    return angle + fmin(step->angle, ahead);
}

/* Sweep the width of the line along part of an arc, a triangle at a time. The
 * line folds over itself where the arc bends more than its width allows.
 */
static void coverArcSweep(TiledCover *cover,
                          const WideArc *arc,
                          int start,
                          int end)
{
    double angle = MIN(start, end) / (double) ARC_DEGREE;
    double last = MAX(start, end) / (double) ARC_DEGREE;
    ArcStep step = arcStep(arc);
    PathPoint corners[4]; /* outer and inner, then the next outer and inner */
    for (int i = 0;; i++) {
        if (i)
            angle = fmin(nextArcAngle(arc, &step, angle), last);
        PathPoint p, n = arcNormal(arc, angle, &p);
        p = (PathPoint) {p.x + arc->rx, p.y + arc->ry};
        corners[2] = (PathPoint) {p.x + n.x, p.y + n.y};
        corners[3] = (PathPoint) {p.x - n.x, p.y - n.y};
        for (int t = 0; i && t < 2; t++) {
            const PathPoint *v = &corners[t];
            double top = fmin(v[0].y, fmin(v[1].y, v[2].y));
            double bottom = fmax(v[0].y, fmax(v[1].y, v[2].y));
            /* Rows from the top edge to above the bottom, on the drawable. */
            int row = (int) fmax(ceil(top), -(double) arc->y);
            int stop =
                (int) fmin(ceil(bottom), (double) cover->bounds.h - arc->y);
            for (; row < stop; row++) {
                double x[2] = {INFINITY, -INFINITY};
                arcEdgeAt(v[0], v[1], row, x);
                arcEdgeAt(v[1], v[2], row, x);
                arcEdgeAt(v[2], v[0], row, x);
                int left = (int) ceil(x[0]), right = (int) ceil(x[1]) - 1;
                if (left <= right)
                    tiledCoverAddRun(cover, (int64_t) arc->x + left,
                                     (int64_t) arc->y + row,
                                     (int64_t) arc->x + right);
            }
        }
        if (angle >= last)
            break;
        corners[0] = corners[2];
        corners[1] = corners[3];
    }
}

/* Fill a convex polygon as miFillSppPoly does, a run of rows for each pair of
 * edges, at least one and no part of one.
 */
static void coverArcPolygon(TiledCover *cover,
                            const WideArc *arc,
                            const PathPoint *points,
                            int count)
{
    const double epsilon = 0.000001;
    int top = 0;
    double low = points[0].y;
    for (int i = 1; i < count; i++) {
        if (points[i].y < points[top].y)
            top = i;
        low = fmax(low, points[i].y);
    }
    double y0 = arc->ry;
    int y = (int) ceil(points[top].y + y0), last = (int) ceil(low + y0 - 1);
    /* The next point of each side, and how often it was reached. */
    int next[2] = {top, top};
    Bool started = False;
    int used = 0;
    double x[2] = {0, 0}, slope[2] = {0, 0};
    while (y <= last) {
        for (int side = 0; side < 2; side++) {
            const PathPoint *from = &points[next[side]];
            if (y <= from->y + y0 && fabs(y - (from->y + y0)) > epsilon)
                continue;
            if (used >= count)
                return;
            used++;
            next[side] = (next[side] + (side ? count - 1 : 1)) % count;
            const PathPoint *to = &points[next[side]];
            double rise = to->y - from->y;
            if (rise != 0.0) {
                slope[side] = (to->x - from->x) / rise;
                x[side] = from->x + arc->rx +
                          slope[side] * fmax(y - (from->y + y0), 0);
            }
            started = True;
        }
        double room = fmin(points[next[0]].y, points[next[1]].y) + y0 - y;
        if (room < epsilon) {
            if (!started)
                return;
            started = False;
            continue;
        }
        for (int rows = MAX((int) room, 1); rows > 0; rows--, y++) {
            int64_t at = (int64_t) arc->y + y;
            if (at >= cover->bounds.h)
                return;
            if (at >= 0) {
                int a = (int) ceil(x[0]), b = (int) ceil(x[1]);
                tiledCoverAddRun(cover, (int64_t) arc->x + MIN(a, b), at,
                                 (int64_t) arc->x + MAX(a, b) - 1);
            }
            x[0] += slope[0];
            x[1] += slope[1];
        }
    }
}

static double arcDegrees(PathPoint v)
{
    if (v.y == 0)
        return v.x >= 0 ? 0 : 180;
    if (v.x == 0)
        return v.y > 0 ? 90 : -90;
    if (fabs(v.x) == fabs(v.y))
        return v.y > 0 ? (v.x > 0 ? 45 : 135) : (v.x > 0 ? 315 : 225);
    return atan2(v.y, v.x) * 180 / M_PI;
}

/* The end of an arc: its point and half the line width along the tangent that
 * leads out of it.
 */
typedef struct {
    PathPoint at, tangent;
} ArcFace;

/* Fill a slice of the circle about a point, from an offset on it clockwise or
 * back, in steps of about a pixel by the recurrence of miGetArcPts. The polygon
 * starts with up to three given points.
 */
static Bool coverArcCircle(TiledCover *cover,
                           const WideArc *arc,
                           PathPoint at,
                           PathPoint offset,
                           double sweep,
                           const PathPoint *given,
                           int givenCount)
{
    double radius = fmax(arc->half, 1);
    double first = arcDegrees(offset);
    double step = radius == 1 ? 90 : asin(1 / radius) * 180 / M_PI;
    int steps = abs((int) (sweep / step)) + 1;
    PathPoint *points =
        malloc((size_t) (givenCount + steps + 1) * sizeof(*points));
    if (!points)
        return False;
    PathPoint *out = points;
    for (int i = 0; i < givenCount; i++)
        *out++ = given[i];
    double turn = sweep / steps, twice = 2 * directionAt(turn).x;
    PathPoint a = directionAt(first), b = directionAt(first + turn);
    PathPoint last = directionAt(first + sweep);
    a = (PathPoint) {arc->half * a.x, arc->half * a.y};
    b = (PathPoint) {arc->half * b.x, arc->half * b.y};
    double left = at.x - arc->half + arc->half;
    double top = at.y - arc->half + arc->half;
    for (int i = 0; i < steps; i++) {
        *out++ = (PathPoint) {left + a.x, top + a.y};
        PathPoint c = {twice * b.x - a.x, twice * b.y - a.y};
        a = b;
        b = c;
    }
    *out = (PathPoint) {last.x * arc->half + left, last.y * arc->half + top};

    /* The X server does not count the given points, so a round join lacks as
     * many at its end.
     */
    coverArcPolygon(cover, arc, points, steps + 1);
    free(points);
    return True;
}

static Bool coverArcCap(TiledCover *cover,
                        const WideArc *arc,
                        ArcFace face,
                        int style)
{
    PathPoint at = face.at, tangent = face.tangent;
    /* A line of many dashes can have most of its caps off the drawable. */
    double middle = arc->y + arc->ry + at.y, reach = 2 * arc->half + 2;
    if (middle + reach < 0 || middle - reach > cover->bounds.h)
        return True;
    PathPoint n = {-tangent.y, tangent.x};
    if (style == CapRound)
        return coverArcCircle(cover, arc, at, n, -180, NULL, 0);
    PathPoint corner = {at.x + n.x, at.y + n.y};
    PathPoint other = {at.x - n.x, at.y - n.y};
    PathPoint points[] = {
        other,
        corner,
        {corner.x + tangent.x, corner.y + tangent.y},
        {other.x + tangent.x, other.y + tangent.y},
        other,
    };
    coverArcPolygon(cover, arc, points, 5);
    return True;
}

static ArcFace arcFace(const WideArc *arc, int start, int end, Bool atEnd)
{
    ArcFace face;
    if (arc->rx == 0 || arc->ry == 0) {
        PathPoint a = arcDirection(start), b = arcDirection(end);
        double along =
            arc->rx * b.x - arc->rx * a.x - (arc->ry * b.y - arc->ry * a.y);
        double out = (along < 0) == !atEnd ? arc->half : -arc->half;
        PathPoint at = atEnd ? b : a;
        face.at = (PathPoint) {arc->rx * at.x, -arc->ry * at.y};
        face.tangent =
            arc->ry == 0 ? (PathPoint) {out, 0} : (PathPoint) {0, out};
    } else {
        PathPoint n = arcNormal(
            arc, (atEnd ? end : start) / (double) ARC_DEGREE, &face.at);
        /* Counterclockwise is up from the right end. */
        double sign = (end < start) == !atEnd ? 1 : -1;
        face.tangent = (PathPoint) {sign * n.y, -sign * n.x};
    }
    return face;
}

/* The angle between two offsets, counterclockwise. */
static double arcAngleBetween(PathPoint a, PathPoint b)
{
    double angle = arcDegrees((PathPoint) {b.x, -b.y}) -
                   arcDegrees((PathPoint) {a.x, -a.y});
    if (angle <= -180)
        return angle + 360;
    return angle > 180 ? angle - 360 : angle;
}

/* How many half widths a miter reaches: one over the sine of half of 11 degrees
 * is 10.4.
 */
#define ARC_MITER_REACH 11

/* Join the end of one arc to the start of another, as miArcJoin does: from the
 * middle of their origins, which rounds the points of both alike.
 */
static Bool coverArcJoin(TiledCover *cover,
                         const WideArc *left,
                         ArcFace leftFace,
                         const WideArc *right,
                         ArcFace rightFace,
                         int style)
{
    WideArc middle = {.x = (right->x + left->x) / 2,
                      .y = (right->y + left->y) / 2,
                      .rx = (left->rx + right->rx) / 2,
                      .ry = (left->ry + right->ry) / 2,
                      .half = left->half};
    PathPoint sides[2][2]; /* the clockwise and other side of each face */
    PathPoint center = {0, 0};
    for (int i = 0; i < 2; i++) {
        const WideArc *arc = i ? right : left;
        ArcFace face = i ? rightFace : leftFace;
        double x = middle.rx - arc->rx + (middle.x - arc->x);
        double y = middle.ry - arc->ry + (middle.y - arc->y);
        PathPoint n = {-face.tangent.y, face.tangent.x};
        sides[i][0] = (PathPoint) {face.at.x + n.x - x, face.at.y + n.y - y};
        sides[i][1] = (PathPoint) {face.at.x - n.x - x, face.at.y - n.y - y};
        center = (PathPoint) {face.at.x - x, face.at.y - y};
    }
    double reach = ARC_MITER_REACH * middle.half + 2;
    double x = middle.x + middle.rx + center.x;
    double y = middle.y + middle.ry + center.y;
    if (x + reach < 0 || x - reach > cover->bounds.w || y + reach < 0 ||
        y - reach > cover->bounds.h)
        return True;
    if (sides[1][0].x == sides[0][1].x && sides[1][0].y == sides[0][1].y)
        return True;
    PathPoint corner, other;
    double angle = 0;
    for (int i = 1; i >= 0; i--) {
        corner = sides[i][0];
        other = sides[!i][1];
        angle = arcAngleBetween(
            (PathPoint) {corner.x - center.x, corner.y - center.y},
            (PathPoint) {other.x - center.x, other.y - center.y});
        if (angle >= 0 && angle <= 180)
            break;
    }
    PathPoint points[5] = {corner, center, other, corner, corner};
    if (style == JoinRound) {
        PathPoint given[] = {other, center, corner};
        PathPoint offset = {corner.x - center.x, corner.y - center.y};
        return coverArcCircle(cover, &middle, center, offset, -angle, given, 3);
    }
    int count = 4;

    /* The X server bevels arcs with less than 11 degrees between them. One that
     * folds straight back can come out as -180.
     */
    if (style == JoinMiter && fabs(angle) < 169) {
        double quarter = ((corner.x - other.x) * (corner.x - other.x) +
                          (corner.y - other.y) * (corner.y - other.y)) /
                         4;
        double side = (corner.x - center.x) * (corner.x - center.x) +
                      (corner.y - center.y) * (corner.y - center.y);
        double height = sqrt(side - quarter), out = quarter / height;
        PathPoint edge = {(corner.x + other.x) / 2, (corner.y + other.y) / 2};
        points[3] = (PathPoint) {
            edge.x + out * (edge.x - center.x) / height,
            edge.y + out * (edge.y - center.y) / height,
        };
        count = 5;
    }
    coverArcPolygon(cover, &middle, points, count);
    return True;
}

/* Whether an arc comes near the drawable, with so many half widths around it.
 */
static Bool arcVisible(const WideArc *arc, const TiledCover *cover, int reach)
{
    double pad = reach * arc->half + 2;
    return arc->x + 2 * arc->rx + pad >= 0 && arc->x - pad <= cover->bounds.w &&
           arc->y + 2 * arc->ry + pad >= 0 && arc->y - pad <= cover->bounds.h;
}

/* A flat arc passes over a stretch of its axis. */
static void coverFlatPiece(TiledCover *cover,
                           const WideArc *arc,
                           int start,
                           int end)
{
    int first = MIN(start, end), last = MAX(start, end);
    double low = INFINITY, high = -INFINITY;
    Bool vertical = arc->rx == 0;
    for (int angle = first;;) {
        PathPoint at = arcDirection(angle);
        double position = vertical ? -arc->ry * at.y : arc->rx * at.x;
        low = fmin(low, position);
        high = fmax(high, position);
        if (angle == last)
            break;
        int next =
            ((angle + ARC_TURN) / ARC_QUARTER + 1) * ARC_QUARTER - ARC_TURN;
        angle = MIN(next, last);
    }
    if (low >= high)
        return;
    int from = (int) ceil(low + arc->rx + arc->ry);
    int to = (int) ceil(high + arc->rx + arc->ry);
    int row = (int) ceil(-arc->half), rows = (int) ceil(arc->half);
    if (vertical)
        coverRows(cover, (int64_t) arc->x + row, (int64_t) arc->x + rows - 1,
                  (int64_t) arc->y + from, (int64_t) arc->y + to);
    else
        coverRows(cover, (int64_t) arc->x + from, (int64_t) arc->x + to - 1,
                  (int64_t) arc->y + row, (int64_t) arc->y + rows);
}

/* One dash of an arc, or all of a solid one. */
typedef struct {
    WideArc arc;
    int start, end;
    int caps, joins; /* how many of its color come up to here */
    Bool last;       /* nothing joins it to what follows */
    Bool selfJoin;   /* the end of a whole turn that began in its color */
} ArcPiece;

typedef struct {
    int piece;
    Bool atEnd;
} ArcCap;

typedef struct {
    int left, right; /* pieces */
    Bool leftOn, rightOn;
} ArcJoin;

/* What a request draws in one color, listed as miComputeArcs does. */
typedef struct {
    ArcPiece *pieces;
    ArcCap *caps;
    ArcJoin *joins;
    int pieceCount, capCount, joinCount;
} ArcColor;

typedef struct {
    ArcColor colors[2]; /* the background's and the foreground's */
    Bool failed;
} ArcPlan;

/* Make room for one more item in an array that grows by doubling. */
static void *growArcArray(ArcPlan *plan, void *items, int count, size_t size)
{
    if (count & (count - 1) || count < 0)
        return items;
    void *grown = count > INT_MAX / 2 || (size_t) count > SIZE_MAX / 2 / size
                      ? NULL
                      : realloc(items, (count ? (size_t) count * 2 : 1) * size);
    if (!grown)
        plan->failed = True;
    return grown ? grown : items;
}

static ArcPiece *addArcPiece(ArcPlan *plan,
                             Bool on,
                             const WideArc *arc,
                             int start,
                             int end)
{
    ArcColor *color = &plan->colors[on];
    color->pieces = growArcArray(plan, color->pieces, color->pieceCount,
                                 sizeof(*color->pieces));
    if (plan->failed)
        return NULL;
    ArcPiece *piece = &color->pieces[color->pieceCount++];
    *piece = (ArcPiece) {.arc = *arc, .start = start, .end = end};
    return piece;
}

static void addArcCap(ArcPlan *plan, Bool on, int piece, Bool atEnd)
{
    ArcColor *color = &plan->colors[on];
    color->caps =
        growArcArray(plan, color->caps, color->capCount, sizeof(*color->caps));
    if (!plan->failed)
        color->caps[color->capCount++] = (ArcCap) {piece, atEnd};
}

static void addArcJoin(ArcPlan *plan, Bool on, ArcJoin join)
{
    ArcColor *color = &plan->colors[on];
    color->joins = growArcArray(plan, color->joins, color->joinCount,
                                sizeof(*color->joins));
    if (!plan->failed)
        color->joins[color->joinCount++] = join;
}

/* An arc of a request with its angles in range and where it starts and ends. */
typedef struct {
    WideArc arc;
    int start, end;
    Bool whole;
    Bool straight; /* dashed by pixels, not by angle */
    PathPoint from, to;
} ArcRequest;

/* Split one arc into the dashes from *dash on, and leave the dash after it
 * there.
 *
 * Returns the last piece, and in *lastOn the color of the last dash, drawn or
 * not.
 */
static ArcPiece *addArcDashes(ArcPlan *plan,
                              const ArcRequest *request,
                              Bool both,
                              TiledDash *dash,
                              Bool *lastOn)
{
    const WideArc *arc = &request->arc;
    int start = request->start, end = request->end;
    Bool straight = request->straight;
    Bool selfJoin = request->whole && (dash->on || both);
    int size = straight ? (int) (2 * (arc->rx + arc->ry)) : end - start;
    ArcLengths lengths;
    if (!straight)
        arcLengths(&lengths, arc->rx, arc->ry);
    ArcPiece *piece = NULL;
    for (int at = 0; at != size && !plan->failed;) {
        int from = at, left = (int) dash->remaining;
        WideArc part = *arc;
        int first = start, stop = end;
        if (straight) {
            int length = MIN(left, size - at);
            left -= length;
            at += length;
            if (arc->rx > 0) {
                part.x += from;
                part.rx = length / 2.0;
            } else {
                part.y += from;
                part.ry = length / 2.0;
            }
        } else {
            at = arcDashEnd(&lengths, start + from, end, &left) - start;
            first = start + from;
            stop = start + at;
        }
        Bool on = *lastOn = dash->on;
        if (on || both) {
            piece = addArcPiece(plan, on, &part, first, stop);
            if (!piece)
                return NULL;
            int index = plan->colors[on].pieceCount - 1;
            if (!both && from)
                addArcCap(plan, on, index, False);
            if (!both && at != size)
                addArcCap(plan, on, index, True);
            piece->selfJoin = at == size && selfJoin;
        }
        if (left <= 0)
            tiledDashAdvance(dash, dash->remaining);
        else
            dash->remaining = (unsigned int) left;
    }
    if (size == 0) {
        /* An arc of no length still has caps. */
        *lastOn = dash->on || !both;
        piece = addArcPiece(plan, *lastOn, arc, start, end);
    }
    return piece;
}

static ArcRequest arcRequest(const XArc *arc, double half)
{
    ArcRequest request = {
        .arc = {.x = arc->x,
                .y = arc->y,
                .rx = arc->width / 2.0,
                .ry = arc->height / 2.0,
                .half = half},
        .start = (arc->angle1 % ARC_TURN + ARC_TURN) % ARC_TURN,
    };
    int sweep = MAX(-ARC_TURN, MIN(arc->angle2, ARC_TURN));
    request.end = request.start + sweep;
    request.whole = abs(sweep) == ARC_TURN;

    /* Half a turn over a flat arc, which the X server does not notice if the
     * angle is negative.
     */
    request.straight =
        sweep == ARC_TURN / 2 && arc->angle1 >= 0 &&
        ((arc->height == 0 && request.start == ARC_TURN / 2) ||
         (arc->height > 0 && arc->width == 0 && request.start == ARC_QUARTER));
    PathPoint a = arcDirection(request.start), b = arcDirection(request.end);
    const WideArc *shape = &request.arc;
    request.from = (PathPoint) {shape->x + shape->rx * (1 + a.x),
                                shape->y + shape->ry * (1 - a.y)};
    request.to = (PathPoint) {shape->x + shape->rx * (1 + b.x),
                              shape->y + shape->ry * (1 - b.y)};
    return request;
}

static Bool arcsMeet(const ArcRequest *left, const ArcRequest *right)
{
    return fabs(left->to.x - right->from.x) <= 0.000001 &&
           fabs(left->to.y - right->from.y) <= 0.000001;
}

/* List what to draw, starting after a break between two arcs if there is one,
 * so that no join is left for the end.
 */
static void planArcs(ArcPlan *plan,
                     const GraphicContext *gc,
                     const ArcRequest *arcs,
                     int count)
{
    Bool dashed = gc->lineStyle != LineSolid && gc->numDashes > 0;
    Bool both = gc->lineStyle == LineDoubleDash;
    TiledDash first = {.on = True};
    if (dashed)
        first = tiledDashStart(gc);
    TiledDash dash = first;
    int start = 0;
    for (int i = count - 1; i >= 0; i--) {
        int next = (i + 1) % count;
        if (arcs[i].whole || i == next || !arcsMeet(&arcs[i], &arcs[next])) {
            if (dash.on || both)
                addArcCap(plan, dash.on, 0, False);
            start = next;
            break;
        }
    }
    for (int i = start; !plan->failed;) {
        int next = (i + 1) % count;
        const ArcRequest *arc = &arcs[i];
        ArcPiece *piece;
        Bool lastOn = True;
        if (dashed) {
            piece = addArcDashes(plan, arc, both, &dash, &lastOn);
        } else {
            piece = addArcPiece(plan, True, &arc->arc, arc->start, arc->end);
            if (piece)
                piece->selfJoin = arc->whole;
        }
        if (plan->failed)
            return;
        Bool meet = i != next && !arc->whole && !arcs[next].whole &&
                    arcsMeet(arc, &arcs[next]);
        if (!meet || next == start)
            dash = first;
        /* The pieces about the meeting of the two arcs. */
        int left = plan->colors[lastOn].pieceCount - 1;
        int right = next == start ? 0 : plan->colors[dash.on].pieceCount;
        Bool joined = meet && ((lastOn && dash.on) || both);
        if (joined) {
            /* A join between two colors has the foreground's, drawn last. */
            addArcJoin(plan, lastOn || dash.on,
                       (ArcJoin) {left, right, lastOn, dash.on});
        } else if ((lastOn || both) && !piece->selfJoin) {
            addArcCap(plan, lastOn, left, True);
        }
        if (piece) {
            const ArcColor *color = &plan->colors[lastOn || !both];
            piece->last = !meet;
            piece->caps = color->capCount;
            piece->joins = color->joinCount;
        }
        if (!joined && (dash.on || both) && (next != start || meet))
            addArcCap(plan, dash.on, right, False);
        i = next;
        if (i == start)
            break;
    }
    for (int i = 0; i < 2; i++) {
        ArcColor *color = &plan->colors[i];
        if (color->pieceCount) {
            ArcPiece *piece = &color->pieces[color->pieceCount - 1];
            piece->last = True;
            piece->caps = color->capCount;
            piece->joins = color->joinCount;
        }
    }
}

static ArcFace arcPieceFace(const ArcPiece *piece, Bool atEnd)
{
    return arcFace(&piece->arc, piece->start, piece->end, atEnd);
}

/* Draw one color, each run of joined arcs at once. */
static Bool paintArcColor(const ArcPlan *plan,
                          Bool on,
                          TiledCover *cover,
                          SDL_Renderer *renderer,
                          Drawable d,
                          GC gc)
{
    const GraphicContext *gContext = GET_GC(gc);
    const ArcColor *color = &plan->colors[on];
    int cap = 0, join = 0;
    Bool hasCaps =
        gContext->capStyle == CapRound || gContext->capStyle == CapProjecting;
    Bool ok = True;
    for (int i = 0; ok && i < color->pieceCount; i++) {
        const ArcPiece *piece = &color->pieces[i];
        const WideArc *arc = &piece->arc;
        if (arc->rx == 0 || arc->ry == 0)
            coverFlatPiece(cover, arc, piece->start, piece->end);
        else if (!arcVisible(arc, cover, 2))
            ; /* nothing to cover */
        else if (gContext->lineStyle == LineSolid && piece->selfJoin)
            coverWideEllipse(cover, arc);
        else
            coverArcSweep(cover, arc, piece->start, piece->end);
        if (!piece->last)
            continue;
        /* A whole turn meets itself, so its start has no cap after all. */
        if (piece->selfJoin && cap < piece->caps)
            cap++;
        if (!hasCaps)
            cap = piece->caps;
        for (; ok && cap < piece->caps; cap++) {
            const ArcCap *at = &color->caps[cap];
            const ArcPiece *capped = &color->pieces[at->piece];
            ok = coverArcCap(cover, &capped->arc,
                             arcPieceFace(capped, at->atEnd),
                             gContext->capStyle);
        }
        for (; ok && join < piece->joins; join++) {
            const ArcJoin *at = &color->joins[join];
            const ArcPiece *left = &plan->colors[at->leftOn].pieces[at->left];
            const ArcPiece *right =
                &plan->colors[at->rightOn].pieces[at->right];
            ok = coverArcJoin(cover, &left->arc, arcPieceFace(left, True),
                              &right->arc, arcPieceFace(right, False),
                              gContext->joinStyle);
        }
        ok = ok && tiledCoverFlush(cover, renderer, d, gc, !on);
    }
    return ok;
}

/* Draw a ring of arcs, each of which can join the next. */
static Bool drawArcList(SDL_Renderer *renderer,
                        Drawable d,
                        GC gc,
                        TiledCover *cover,
                        ArcRequest *arcs,
                        int count)
{
    const GraphicContext *gContext = GET_GC(gc);
    /* A miter reaches further than half the width, as do projecting caps. */
    Bool visible = False;
    for (int i = 0; i < count; i++) {
        visible |=
            arcVisible(&arcs[i].arc, cover, count > 1 ? ARC_MITER_REACH : 2);
    }
    if (!visible)
        return True;

    /* A hidden arc that nothing joins needs no dashes. But the dashes of a
     * double dash decide which gaps and caps of other arcs are drawn together.
     */
    Bool keepDashes = gContext->lineStyle == LineDoubleDash;
    for (int i = 0; !keepDashes && i < count; i++) {
        ArcRequest *arc = &arcs[i];
        if (!arcVisible(&arc->arc, cover, 2) &&
            (arc->whole || (!arcsMeet(arc, &arcs[(i + 1) % count]) &&
                            !arcsMeet(&arcs[(i + count - 1) % count], arc)))) {
            arc->end = arc->start;
            arc->straight = False;
        }
    }
    ArcPlan plan = {.failed = False};
    planArcs(&plan, gContext, arcs, count);
    /* The gaps of every arc come before any dash. */
    Bool ok = !plan.failed;
    for (int on = 0; on < 2; on++) {
        ok = ok && paintArcColor(&plan, on, cover, renderer, d, gc);
    }
    for (int on = 0; on < 2; on++) {
        free(plan.colors[on].pieces);
        free(plan.colors[on].caps);
        free(plan.colors[on].joins);
    }
    return ok;
}

Bool rasterWideArcs(SDL_Renderer *renderer,
                    Drawable d,
                    GC gc,
                    const XArc *arcs,
                    int count)
{
    const GraphicContext *gContext = GET_GC(gc);
    double half = MIN(gContext->lineWidth, UINT16_MAX) / 2.0;
    TiledCover cover;
    tiledCoverInit(&cover, renderer);
    ArcRequest *requests = NULL;
    if ((size_t) count <= SIZE_MAX / sizeof(*requests))
        requests = malloc((size_t) count * sizeof(*requests));
    if (!requests) {
        tiledCoverFree(&cover);
        return False;
    }
    for (int i = 0; i < count; i++)
        requests[i] = arcRequest(&arcs[i], half);

    /* The X server draws the solid ellipses that come first on their own, so
     * the last arc can still join the first one after them.
     */
    Bool ok = True;
    int first = 0;
    while (ok && gContext->lineStyle == LineSolid && first < count &&
           requests[first].whole && arcs[first].width && arcs[first].height) {
        ok = drawArcList(renderer, d, gc, &cover, &requests[first], 1);
        first++;
    }
    if (ok && first < count)
        ok = drawArcList(renderer, d, gc, &cover, &requests[first],
                         count - first);
    free(requests);
    if (!ok)
        LOG("Arcs could not be drawn\n");
    tiledCoverFree(&cover);
    return ok;
}
