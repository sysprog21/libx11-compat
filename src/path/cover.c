/*
 * Coverage of drawing requests: the runs a stroke or a fill paints, gathered
 * before anything is painted, and the helpers that put lines, polygons and
 * circles into them.
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#include "cover.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>

#include "../drawing.h"
#include "../gc.h"

void tiledCoverInit(TiledCover *cover, SDL_Renderer *renderer)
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


void tiledCoverFree(TiledCover *cover)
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


void tiledCoverAddRun(TiledCover *cover, int64_t x1, int64_t y, int64_t x2)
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


/* A tile or an opaque stipple has both colors of a double dash already. */
Bool fillHasBothColors(const GraphicContext *gContext)
{
    return gContext->fillStyle == FillTiled ||
           gContext->fillStyle == FillOpaqueStippled;
}


void tiledDashAdvance(TiledDash *dash, uint64_t steps)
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
TiledDash tiledDashStart(const GraphicContext *gc)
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


void tiledCoverAddLine(TiledCover *cover,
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
Bool tiledCoverFlush(TiledCover *cover,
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


static int64_t ceilRatio(int64_t num, int64_t den)
{
    if (den < 0) {
        num = -num;
        den = -den;
    }
    return num / den + (num % den > 0);
}


void coverRecordRows(TiledCover *cover, int top, int bottom)
{
    if (top > bottom)
        return;
    if (top < cover->firstRow)
        cover->firstRow = top;
    if (bottom > cover->lastRow)
        cover->lastRow = bottom;
}


WideEdge wideEdge(double y0,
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
int64_t wideEdgeAt(const WideEdge *edge, int64_t row)
{
    return edge->x +
           ceilRatio(edge->constant + (row - edge->y) * edge->dx, edge->dy);
}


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


void coverRows(TiledCover *cover,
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


/* Fill the convex polygon around (x, y) as miPolyBuildPoly does. */
void coverPolygon(TiledCover *cover,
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


CapClip capClip(WideFace face, double constant, Bool join)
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
void coverClippedCircle(TiledCover *cover,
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
