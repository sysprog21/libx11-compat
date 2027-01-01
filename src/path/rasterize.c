/*
 * Active-edge span rasterization
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#include "rasterize.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    double x;
    int winding;
} Crossing;

static int compareCrossing(const void *left, const void *right)
{
    const Crossing *a = left;
    const Crossing *b = right;
    return (a->x > b->x) - (a->x < b->x);
}

static Bool appendSpan(PathSpanList *list, int y, int xStart, int xEnd)
{
    if (xEnd < xStart)
        return True;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 64;
        if (capacity <= list->capacity ||
            capacity > SIZE_MAX / sizeof(PathSpan)) {
            return False;
        }
        PathSpan *grown = realloc(list->spans, capacity * sizeof(PathSpan));
        if (!grown)
            return False;
        list->spans = grown;
        list->capacity = capacity;
    }
    list->spans[list->count++] = (PathSpan) {
        .y = y,
        .xStart = xStart,
        .xEnd = xEnd,
        .coverage = 255,
    };
    return True;
}

/* Convert a crossing to a pixel column clamped to [lo, hi + 1], so hostile
 * coordinates cannot overflow int and spans stay inside the clip.
 */
static int crossingColumn(double x, int lo, int hi)
{
    double c = ceil(x);
    if (c < (double) lo)
        return lo;
    if (c > (double) hi + 1.0)
        return hi + 1;
    return (int) c;
}

static Bool emitWindingSpans(PathSpanList *out,
                             Crossing *crossings,
                             size_t count,
                             int y,
                             int lo,
                             int hi)
{
    int winding = 0;
    int xStart = 0;
    for (size_t i = 0; i < count; i++) {
        int oldWinding = winding;
        winding += crossings[i].winding;
        if (oldWinding == 0 && winding != 0) {
            xStart = crossingColumn(crossings[i].x, lo, hi);
        } else if (oldWinding != 0 && winding == 0) {
            if (!appendSpan(out, y, xStart,
                            crossingColumn(crossings[i].x, lo, hi) - 1))
                return False;
        }
    }
    return True;
}

static Bool emitEvenOddSpans(PathSpanList *out,
                             Crossing *crossings,
                             size_t count,
                             int y,
                             int lo,
                             int hi)
{
    for (size_t i = 0; i + 1 < count; i += 2) {
        if (!appendSpan(out, y, crossingColumn(crossings[i].x, lo, hi),
                        crossingColumn(crossings[i + 1].x, lo, hi) - 1)) {
            return False;
        }
    }
    return True;
}

static Bool rasterizeEdges(const PathEdgeList *edges,
                           int fillRule,
                           int x0,
                           int y0,
                           int x1,
                           int y1,
                           double sampleOffset,
                           PathSpanList *out)
{
    if (!edges || !out)
        return False;
    memset(out, 0, sizeof(*out));
    if (edges->count == 0)
        return True;

    Crossing *crossings = malloc(edges->count * sizeof(Crossing));
    if (!crossings)
        return False;

    Bool ok = True;
    if (x1 < x0 || y1 < y0) {
        free(crossings);
        return True;
    }
    double dMinY = floor((double) edges->minY / (double) PATH_EDGE_FIXED_ONE);
    double dMaxY = ceil((double) edges->maxY / (double) PATH_EDGE_FIXED_ONE);
    if (dMinY < (double) y0)
        dMinY = y0;
    if (dMaxY > (double) y1)
        dMaxY = y1;
    int minY = (int) dMinY, maxY = (int) dMaxY;
    for (int64_t y = minY; ok && y <= maxY; y++) {
        double scanY = y + sampleOffset;
        size_t crossingCount = 0;
        for (size_t i = 0; i < edges->count; i++) {
            PathEdge edge = edges->edges[i];
            double ax = (double) edge.x0 / (double) PATH_EDGE_FIXED_ONE;
            double ay = (double) edge.y0 / (double) PATH_EDGE_FIXED_ONE;
            double bx = (double) edge.x1 / (double) PATH_EDGE_FIXED_ONE;
            double by = (double) edge.y1 / (double) PATH_EDGE_FIXED_ONE;
            double edgeMinY = ay < by ? ay : by;
            double edgeMaxY = ay > by ? ay : by;
            if (scanY < edgeMinY || scanY >= edgeMaxY)
                continue;
            crossings[crossingCount].x =
                ax + (scanY - ay) * (bx - ax) / (by - ay);
            crossings[crossingCount].winding = edge.winding;
            crossingCount++;
        }
        if (crossingCount < 2)
            continue;
        qsort(crossings, crossingCount, sizeof(Crossing), compareCrossing);
        ok = fillRule == WindingRule
                 ? emitWindingSpans(out, crossings, crossingCount, (int) y, x0,
                                    x1)
                 : emitEvenOddSpans(out, crossings, crossingCount, (int) y, x0,
                                    x1);
    }

    free(crossings);
    if (!ok)
        pathFreeSpans(out);
    return ok;
}

Bool pathRasterizeEdges(const PathEdgeList *edges,
                        int fillRule,
                        PathSpanList *out)
{
    /* Region callers continue to sample pixel centers. */
    return rasterizeEdges(edges, fillRule, INT_MIN / 2, INT_MIN / 2,
                          INT_MAX / 2, INT_MAX / 2, 0.5, out);
}

Bool pathRasterizeEdgesClipped(const PathEdgeList *edges,
                               int fillRule,
                               int x0,
                               int y0,
                               int x1,
                               int y1,
                               PathSpanList *out)
{
    return rasterizeEdges(edges, fillRule, x0, y0, x1, y1, 0.0, out);
}

void pathFreeSpans(PathSpanList *spans)
{
    if (!spans)
        return;
    free(spans->spans);
    memset(spans, 0, sizeof(*spans));
}
