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

/* Drawable d is the destination of the rasterized path. The raster
 * helpers forward it into setGcClipForIteration so sibling occlusion
 * applies inside path renders just like in the primitive paths.
 * Callers may pass None / a pixmap when no sibling clipping is
 * required.
 */
Bool rasterFillPathOnRenderer(SDL_Renderer *renderer,
                              Drawable d,
                              GC gc,
                              const Path *path);
Bool rasterFillPathOnRendererWithOptions(SDL_Renderer *renderer,
                                         Drawable d,
                                         GC gc,
                                         const Path *path,
                                         Bool coalesceWithPixman);
Bool rasterStrokePathOnRenderer(SDL_Renderer *renderer,
                                Drawable d,
                                GC gc,
                                const Path *path);
Bool rasterThinPolyline(SDL_Renderer *renderer,
                             Drawable d,
                             GC gc,
                             const SDL_Point *points,
                             int count);

#endif /* PATH_RASTER_H */
