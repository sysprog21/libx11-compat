/*
 * Wide lines: the pixels the X server gives a line of some width, dashes, caps
 * and joins included.
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#include <limits.h>
#include <math.h>
#include <stdlib.h>

#include "../drawing.h"
#include "../gc.h"
#include "cover.h"
#include "raster.h"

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
Bool coverWideLine(SDL_Renderer *renderer,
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
