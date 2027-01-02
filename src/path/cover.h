#ifndef PATH_COVER_H
#define PATH_COVER_H

#include "sdl-compat.h"
#include <X11/Xlib.h>
#include <stddef.h>
#include <stdint.h>

#include "../gc.h"
#include "path.h"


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


/* An edge of a wide line primitive. The X server rounds its constant once, then
 * steps it by the integer slope.
 */
typedef struct {
    int64_t dx, dy, constant;
    int x, y; /* the origin of the primitive */
    int top;  /* the first row */
} WideEdge;


/* The left or right side of a convex primitive, from top to bottom. */
typedef struct {
    WideEdge edges[4];
    int count;
} WideSide;


/* The slope from one vertex to the next, with constant = x * dy - y * dx. */
typedef struct {
    int64_t dx, dy;
    double constant;
} WideSlope;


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

void tiledCoverInit(TiledCover *cover, SDL_Renderer *renderer);
void tiledCoverFree(TiledCover *cover);
void tiledCoverAddRun(TiledCover *cover, int64_t x1, int64_t y, int64_t x2);
Bool fillHasBothColors(const GraphicContext *gContext);
void tiledDashAdvance(TiledDash *dash, uint64_t steps);
TiledDash tiledDashStart(const GraphicContext *gc);
void tiledCoverAddLine(TiledCover *cover,
                       int x1,
                       int y1,
                       int x2,
                       int y2,
                       Bool drawLast,
                       TiledDash *dash,
                       TiledCover *offCover);
Bool tiledCoverFlush(TiledCover *cover,
                     SDL_Renderer *renderer,
                     Drawable d,
                     GC gc,
                     Bool background);
void coverRecordRows(TiledCover *cover, int top, int bottom);
WideEdge wideEdge(double y0,
                  double constant,
                  int64_t dx,
                  int64_t dy,
                  int x,
                  int y);
int64_t wideEdgeAt(const WideEdge *edge, int64_t row);
void coverRows(TiledCover *cover,
               int64_t left,
               int64_t right,
               int64_t top,
               int64_t bottom);
void coverPolygon(TiledCover *cover,
                  const PathPoint *vertices,
                  const WideSlope *slopes,
                  int count,
                  int x,
                  int y);
CapClip capClip(WideFace face, double constant, Bool join);
void coverClippedCircle(TiledCover *cover,
                        double centerX,
                        double centerY,
                        int width,
                        CapClip *clips,
                        int clipCount);

/* A wide line of integer points, as miWideDash and miWideLine draw it. */
Bool coverWideLine(SDL_Renderer *renderer,
                   Drawable d,
                   GC handle,
                   const PathPoint *points,
                   size_t count,
                   TiledCover *cover,
                   TiledCover *offCover,
                   Bool solid);

#endif
