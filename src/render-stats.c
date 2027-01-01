#include <stdatomic.h>
#include <string.h>
#include "render-stats.h"

static atomic_bool statsEnabled;
static _Atomic uint64_t statCounts[RENDER_STAT_COUNT];

void renderStatsSetEnabled(Bool enabled)
{
    atomic_store_explicit(&statsEnabled, enabled != False,
                          memory_order_relaxed);
}

void renderStatsAdd(RenderStat stat, uint64_t amount)
{
    if (stat < 0 || stat >= RENDER_STAT_COUNT ||
        !atomic_load_explicit(&statsEnabled, memory_order_relaxed))
        return;
    atomic_fetch_add_explicit(&statCounts[stat], amount, memory_order_relaxed);
}

void renderStatsCountRead(SDL_Renderer *renderer,
                          const SDL_Rect *rect,
                          Uint32 format)
{
    if (!atomic_load_explicit(&statsEnabled, memory_order_relaxed))
        return;
    int w = 0, h = 0;
    if (rect) {
        w = rect->w;
        h = rect->h;
    } else if (renderer) {
        /* A read of no rect takes the viewport, or the whole output. */
        SDL_Rect viewport;
        SDL_RenderGetViewport(renderer, &viewport);
        w = viewport.w;
        h = viewport.h;
        if (w <= 0 || h <= 0)
            SDL_GetRendererOutputSize(renderer, &w, &h);
    }
    uint64_t pixels = w > 0 && h > 0 ? (uint64_t) w * (uint64_t) h : 0;
    atomic_fetch_add_explicit(&statCounts[RENDER_STAT_READ_CALLS], 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&statCounts[RENDER_STAT_READ_PIXELS], pixels,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&statCounts[RENDER_STAT_READ_BYTES],
                              pixels * (uint64_t) SDL_BYTESPERPIXEL(format),
                              memory_order_relaxed);
}

void renderStatsSnapshot(RenderStatsSnapshot *out)
{
    for (int i = 0; i < RENDER_STAT_COUNT; i++)
        out->counts[i] =
            atomic_load_explicit(&statCounts[i], memory_order_relaxed);
}
