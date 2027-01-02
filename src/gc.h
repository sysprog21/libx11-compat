#ifndef GC_H
#define GC_H

#include <pixman.h>
#include "X11/Xlibint.h"
#include "resource-types.h"
#include "sdl-compat.h"

typedef struct _GraphicContext {
    /* The server draws with 16 bits of the width asked for, and Xlib hands back
     * the whole of it.
     */
    int lineWidth;
    int lineWidthRequested;
    unsigned long foreground;
    unsigned long background;
    int fillStyle;
    Pixmap stipple;
    struct PixmapStruct *stipplePixmap;
    Font font;
    int function;
    unsigned long planeMask;
    int lineStyle;
    int capStyle;
    int joinStyle;
    int fillRule;
    Pixmap tile;
    struct PixmapStruct *tilePixmap;
    int tileStipOriginX;
    int tileStipOriginY;
    int subWindowMode;
    int graphicsExposures;
    int clipOriginX;
    int clipOriginY;
    Pixmap clipMask; /* for XGetGCValues; clipRegion holds its set bits */

    /* The clip from XSetClipMask, XSetClipRectangles or XSetRegion, in mask
     * coordinates, before the clip origin is applied. Kept as a region so that
     * a request only intersects it with its own bounds. clipRectanglesSet tells
     * an empty clip, which hides everything, from none.
     */
    Bool clipRectanglesSet;
    pixman_region32_t clipRegion;
    int dashOffset;
    char *dashes;  // If numDashes is uneven, this has to be treated as
                   // concatenated with itself.
    size_t numDashes;
    int arcMode;

    /* Bumped on every mutation. Lets the draw path skip re-applying unchanged
     * SDL state by caching the (gc, generation) pair per drawable / renderer.
     */
    unsigned long generation;
} GraphicContext;

#define GC_BUMP_GENERATION(gc) ((gc)->generation++)

/* Replace a GC's clip and take over region, which the caller must not finalize
 * afterwards. Not clipped means draw anywhere; clipped with an empty region
 * means draw nothing.
 */
void setGcClip(GraphicContext *gc,
               Pixmap mask,
               Bool clipped,
               pixman_region32_t *region);

#define GET_GC_FROM_XID(id) ((GraphicContext *) GET_XID_VALUE(id))

/* Debug-only NULL guard. Production keeps the bare deref so well-formed callers
 * pay nothing; misbehaving callers (or future regressions like the round-6
 * XCopyArea NULL gc finding) abort with file:line.
 */
#ifdef DEBUG_LIBX11_COMPAT
#include <stdio.h>
#include <stdlib.h>
#define GET_GC(gc)                                                            \
    (__extension__({                                                          \
        GC _gg_gc = (gc);                                                     \
        if (!_gg_gc) {                                                        \
            fprintf(stderr, "%s:%d: GET_GC(NULL) in debug build\n", __FILE__, \
                    __LINE__);                                                \
            abort();                                                          \
        }                                                                     \
        GET_GC_FROM_XID(((struct _XGC *) _gg_gc)->gid);                       \
    }))
#else
#define GET_GC(gc) GET_GC_FROM_XID(((struct _XGC *) (gc))->gid)
#endif

/* Create a GC bound to a caller-chosen resource id. The XCB shim needs this
 * because an XCB client names every resource itself; the id is released here if
 * creation fails.
 */
GC libx11CompatCreateGCWithId(Display *display,
                              GContext contextId,
                              Drawable drawable,
                              unsigned long valueMask,
                              XGCValues *values);

#endif /* GC_H */
