#ifndef LIBX11_COMPAT_RENDER_STATS_H
#define LIBX11_COMPAT_RENDER_STATS_H

#include <stdint.h>
#include <X11/Xlib.h>
#include "sdl-compat.h"

/* Counters of the costly work the render paths do: reads back from the
 * renderer, textures made from surfaces and glyphs rasterized. They back the
 * budgets that tests and replay runs assert, so that a change doing more of it
 * fails even when it is not slower on the machine that ran it.
 *
 * Off until renderStatsSetEnabled(True), which costs a relaxed load and a
 * branch per count. Safe to call from any thread. Exported because src/xft.c is
 * also built into libXft-compat, which counts through it.
 */
typedef enum {
    /* Counted where the work is done in src/drawing.c, src/font.c and
     * src/xft.c; a texture made elsewhere (the move snapshot in
     * src/window-internal.c) is not counted.
     */
    RENDER_STAT_READ_CALLS = 0, /* SDL_RenderReadPixels attempts */
    RENDER_STAT_READ_PIXELS,    /* pixels those attempts asked for */
    RENDER_STAT_READ_BYTES,     /* and their bytes */
    RENDER_STAT_TEXTURES,       /* textures made from surfaces */
    RENDER_STAT_RASTERIZATIONS, /* TTF_RenderUTF8_Blended attempts */
    RENDER_STAT_XFT_TEXTURES,   /* the part of the above made for Xft */
    RENDER_STAT_XFT_RASTERIZATIONS,
    RENDER_STAT_TILE_SNAPSHOTS, /* tile pixmaps converted to ARGB for a fill */
    RENDER_STAT_XFT_MEASURES,   /* TTF_SizeUTF8 calls made for Xft extents */
    RENDER_STAT_XFT_FACE_OPENS, /* faces Xft opened from a file by itself */

    /* Levels, not counts: the bytes of the pixmap and window backing textures
     * alive now, and the most there have been at once. Only what
     * renderStatsTextureCharge and renderStatsTextureRelease are told of.
     */
    RENDER_STAT_TEXTURE_BYTES,
    RENDER_STAT_TEXTURE_BYTES_PEAK,
    RENDER_STAT_COUNT
} RenderStat;

typedef struct {
    uint64_t counts[RENDER_STAT_COUNT];
} RenderStatsSnapshot;

void renderStatsSetEnabled(Bool enabled);

/* With LIBX11_COMPAT_RENDER_COUNTERS naming a file, keep the counts in a
 * mapping of it and count from then on: an outside reader sees the totals of a
 * process that is killed, not only of one that exits. The counter names go one
 * to a line in the same path with ".names" added, in the order of the file's
 * 64-bit values. Called by the first display; a no-op when the variable is
 * unset.
 */
void renderStatsStartFromEnvironment(void);

/* A zeroed, shared mapping of bytes of the file at path, created if need be, or
 * NULL. What an outside reader sees of a counter block while its client runs.
 */
void *mapCounterFile(const char *path, size_t bytes);
void renderStatsAdd(RenderStat stat, uint64_t amount);

/* A pixmap or window backing texture now exists.
 *
 * Returns the bytes it added to the level (its size in its own pixel format),
 * or 0 for NULL or while counting is off. Keep the result with the texture and
 * pass it back to renderStatsTextureRelease when the texture is destroyed, so a
 * texture is released exactly as it was charged however counting was switched
 * between the two, and the texture is not queried again once it may be gone.
 */
uint64_t renderStatsTextureCharge(SDL_Texture *texture);

/* Take bytes a renderStatsTextureCharge returned back off the level, which
 * never goes below zero. Applies while counting is off too.
 */
void renderStatsTextureRelease(uint64_t bytes);

/* Every backing texture went with the renderer that owned them (the last
 * display closing), whatever was charged for pixmaps a client never freed. Put
 * the level back to zero. A leaked pixmap freed afterwards gives its bytes back
 * against the new level, which never goes below zero.
 */
void renderStatsTextureLevelReset(void);

/* Start the peak again from the level now. For tests, with no other thread
 * charging textures: the read and the store are two steps.
 */
void renderStatsTexturePeakReset(void);

/* Count one read of rect (the whole target when NULL) in format. */
void renderStatsCountRead(SDL_Renderer *renderer,
                          const SDL_Rect *rect,
                          Uint32 format);

/* The counts so far. Counts of a disabled period are not there, and the fields
 * are read one by one, so take snapshots while the counted work is quiet. The
 * Xft counters are part of the totals: a texture made for Xft adds to both.
 */
void renderStatsSnapshot(RenderStatsSnapshot *out);

/* What happened between two snapshots, for one counter. */
static inline uint64_t renderStatsDelta(const RenderStatsSnapshot *before,
                                        const RenderStatsSnapshot *after,
                                        RenderStat stat)
{
    return after->counts[stat] - before->counts[stat];
}

#endif
