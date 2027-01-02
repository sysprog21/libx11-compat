/*
 * Wide arcs: the pixels the X server gives an arc of some width, joins and
 * dashes included.
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#include <limits.h>
#include <math.h>
#include <stdlib.h>

#include "cover.h"
#include "raster.h"
#include "../drawing.h"
#include "../gc.h"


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
