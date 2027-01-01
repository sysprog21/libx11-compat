#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "render-stats.h"

static atomic_bool statsEnabled;
static _Atomic uint64_t localCounts[RENDER_STAT_COUNT];

/* Where counting goes: the private array, or a file mapping once one is asked
 * for. Only changed by renderStatsStartFromEnvironment, before clients run.
 */
static _Atomic uint64_t *statCounts = localCounts;

static const char *const statNames[RENDER_STAT_COUNT] = {
    [RENDER_STAT_READ_CALLS] = "read_calls",
    [RENDER_STAT_READ_PIXELS] = "read_pixels",
    [RENDER_STAT_READ_BYTES] = "read_bytes",
    [RENDER_STAT_TEXTURES] = "textures",
    [RENDER_STAT_RASTERIZATIONS] = "rasterizations",
    [RENDER_STAT_XFT_TEXTURES] = "xft_textures",
    [RENDER_STAT_XFT_RASTERIZATIONS] = "xft_rasterizations",
    [RENDER_STAT_TILE_SNAPSHOTS] = "tile_snapshots",
    [RENDER_STAT_XFT_MEASURES] = "xft_measures",
    [RENDER_STAT_XFT_FACE_OPENS] = "xft_face_opens",
    [RENDER_STAT_TEXTURE_BYTES] = "texture_bytes",
    [RENDER_STAT_TEXTURE_BYTES_PEAK] = "texture_bytes_peak",
};

void *mapCounterFile(const char *path, size_t bytes)
{
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    if (fd < 0)
        return NULL;
    void *map = NULL;
    if (ftruncate(fd, (off_t) bytes) == 0) {
        map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED)
            map = NULL;
        else
            /* Count from zero even when the file is left from a run. */
            memset(map, 0, bytes);
    }
    close(fd);
    return map;
}

static void startFromEnvironment(void)
{
    const char *path = getenv("LIBX11_COMPAT_RENDER_COUNTERS");
    if (!path || !*path)
        return;
    char names[4096];
    if (snprintf(names, sizeof names, "%s.names", path) >= (int) sizeof names)
        return;
    void *map = mapCounterFile(path, sizeof(localCounts));
    if (!map)
        return;

    /* Without its names the counts cannot be read, so count only if they are
     * written.
     */
    FILE *list = fopen(names, "w");
    if (!list) {
        munmap(map, sizeof(localCounts));
        return;
    }
    for (int i = 0; i < RENDER_STAT_COUNT; i++)
        fprintf(list, "%s\n", statNames[i] ? statNames[i] : "");
    fclose(list);
    statCounts = map;
    renderStatsSetEnabled(True);
}

void renderStatsStartFromEnvironment(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, startFromEnvironment);
}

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

static uint64_t textureBytes(SDL_Texture *texture)
{
    Uint32 format = 0;
    int w = 0, h = 0;
    if (SDL_QueryTexture(texture, &format, NULL, &w, &h) != 0 || w <= 0 ||
        h <= 0)
        return 0;
    return (uint64_t) w * (uint64_t) h * (uint64_t) SDL_BYTESPERPIXEL(format);
}

uint64_t renderStatsTextureCharge(SDL_Texture *texture)
{
    if (!texture || !atomic_load_explicit(&statsEnabled, memory_order_relaxed))
        return 0;
    uint64_t bytes = textureBytes(texture);
    uint64_t now =
        atomic_fetch_add_explicit(&statCounts[RENDER_STAT_TEXTURE_BYTES], bytes,
                                  memory_order_relaxed) +
        bytes;
    uint64_t peak = atomic_load_explicit(
        &statCounts[RENDER_STAT_TEXTURE_BYTES_PEAK], memory_order_relaxed);
    while (now > peak && !atomic_compare_exchange_weak_explicit(
                             &statCounts[RENDER_STAT_TEXTURE_BYTES_PEAK], &peak,
                             now, memory_order_relaxed, memory_order_relaxed))
        ;
    return bytes;
}

void renderStatsTextureRelease(uint64_t bytes)
{
    if (!bytes)
        return;
    uint64_t level = atomic_load_explicit(
        &statCounts[RENDER_STAT_TEXTURE_BYTES], memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(
        &statCounts[RENDER_STAT_TEXTURE_BYTES], &level,
        level > bytes ? level - bytes : 0, memory_order_relaxed,
        memory_order_relaxed))
        ;
}

void renderStatsTextureLevelReset(void)
{
    atomic_store_explicit(&statCounts[RENDER_STAT_TEXTURE_BYTES], 0,
                          memory_order_relaxed);
}

void renderStatsTexturePeakReset(void)
{
    atomic_store_explicit(
        &statCounts[RENDER_STAT_TEXTURE_BYTES_PEAK],
        atomic_load_explicit(&statCounts[RENDER_STAT_TEXTURE_BYTES],
                             memory_order_relaxed),
        memory_order_relaxed);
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
