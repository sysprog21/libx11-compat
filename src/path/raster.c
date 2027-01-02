/*
 * Scanline path rasterization
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#include "raster.h"

#include <math.h>
#include <stdlib.h>

#include "../drawing.h"
#include "../gc.h"
#include "cover.h"

/* A wide line keeps a relative sum of 16-bit coordinates in full, so its points
 * reach 32767 for each point of the request.
 */
enum { WIDE_LIMIT = 1 << 24 };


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

/* Add the pixels of a thin path stroked without dashes. It is an arc, which
 * keeps its last pixel even with CapNotLast. A wide line is coverWideLine's.
 */
static Bool coverAddStroke(TiledCover *cover, const Path *path)
{
    PathPoint *points = NULL;
    size_t pointCount = 0;
    if (!pathFlatten(path, 0.25, &points, &pointCount))
        return False;
    for (size_t i = 0; i + 1 < pointCount; i++) {
        if (pathPointIsBreak(points[i]) || pathPointIsBreak(points[i + 1]))
            continue;
        tiledCoverAddLine(cover, (int) lround(points[i].x),
                          (int) lround(points[i].y),
                          (int) lround(points[i + 1].x),
                          (int) lround(points[i + 1].y), True, NULL, NULL);
    }
    free(points);
    return True;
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

    /* A wide line is one polyline of the integer points of the protocol; the
     * arcs that reach here are thin, and a wide arc is rasterWideArcs'.
     */
    if (gContext->lineWidth > 0) {
        for (size_t i = 0; i < pointCount; i++) {
            if (pathPointIsBreak(points[i]) ||
                !(fabs(points[i].x) <= WIDE_LIMIT) ||
                !(fabs(points[i].y) <= WIDE_LIMIT))
                goto cleanup;
            points[i].x = round(points[i].x);
            points[i].y = round(points[i].y);
        }
        *backgroundFirst = True;
        ok = coverWideLine(renderer, d, gc, points, pointCount, cover, offCover,
                           solid);
        goto cleanup;
    }
    if (solid) {
        ok = coverAddStroke(cover, path);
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
    }
    if (ok)
        ok = coverAddStroke(cover, &onPath);
    if (ok && dashedLineStyle == LineDoubleDash)
        ok = coverAddStroke(offCover, &offPath);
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
