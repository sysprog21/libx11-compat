/* Path raster entry points
 *
 * Copyright 2026 libx11-compat contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef PATH_RASTER_H
#define PATH_RASTER_H

#include "sdl-compat.h"
#include <X11/Xlib.h>

#include "path.h"
#include "rasterize.h"

/* Both paint under the GC's clip and the windows above drawable d. */
Bool rasterStrokePathOnRenderer(SDL_Renderer *renderer,
                                Drawable d,
                                GC gc,
                                const Path *path);
Bool rasterThinLines(SDL_Renderer *renderer,
                     Drawable d,
                     GC gc,
                     const SDL_Point *points,
                     int count,
                     Bool joined);

#endif /* PATH_RASTER_H */
