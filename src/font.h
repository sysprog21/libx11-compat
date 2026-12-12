#ifndef FONT_H
#define FONT_H

#include <stddef.h>
#include <X11/Xlib.h>
#include "sdl-ttf-compat.h"

extern void freeFontStorage(void);
Bool initFontStorage(void);

/* Open a TTF font for `familyHint` at `size`, sharing the same per-family
 * probe-path tables (sans / sans-bold / serif / monospace) the core font path
 * uses for XLoadQueryFont fallbacks. familyHint may be NULL (treated as "sans")
 * or any free-form family / XLFD substring - the heuristics inside font.c
 * decide which probe list applies.
 *
 * Returns a TTF_Font * the caller must TTF_CloseFont, or NULL when no probe
 * path is openable on this host.
 */
TTF_Font *compatFontOpenFamilyFallback(const char *familyHint, int size);
/* Pixel size actually used by the fallback font openers. */
int compatFontFallbackSize(int size);
TTF_Font *compatFontOpenFamilyFallbackForChar(const char *familyHint,
                                              int size,
                                              Uint32 codepoint);

/* Same as the openers above, but also report the file the face was opened
 * from through *path (malloc'd, caller frees; NULL when unavailable). Lets a
 * caller re-open the exact selected face, which SDL_ttf cannot hand back.
 */
TTF_Font *compatFontOpenFamilyFallbackPath(const char *familyHint,
                                           int size,
                                           char **path);
TTF_Font *compatFontOpenFamilyFallbackForCharPath(const char *familyHint,
                                                  int size,
                                                  Uint32 codepoint,
                                                  char **path);

/* Face-wide maximum advance in pixels of the face `font` was opened from at
 * `size`. When `path` names that file and FreeType is usable, the value is
 * FreeType's own face->size->metrics.max_advance for the same file and pixel
 * size. Without FreeType, use the rounded nominal advance of a scalable
 * OpenType face. Other fonts use the widest glyph SDL_ttf can probe.
 * Returns 0 for a NULL font. Defined in src/font-metrics.c.
 */
int compatFontMaxAdvance(TTF_Font *font, const char *path, int size);

/* Saturate a glyph metric into XCharStruct's short fields instead of letting
 * the cast wrap (a 40000-pixel advance must not become negative).
 */
short compatFontClampMetric(long value);

Bool compatFontIsClientUsable(Font fontXid);
XFontStruct *compatFontQueryRetained(Display *display, Font fontXid);

/* Best-effort test instrumentation: a monotonic count of XFontStruct
 * allocations via the query path. Read from single-threaded unit tests to
 * confirm the text-item draw loop queries once per font run, not per item. Not
 * synchronized, matching the rest of the unlocked font path.
 */
size_t compatFontQueryCount(void);
Bool compatFontRetainForGC(Font fontXid);
void compatFontReleaseForGC(Font fontXid);
int compatFontClose(Display *display, Font fontXid);

/* Drop cached text textures whose backing renderer is about to be destroyed;
 * callers in destroyWindow / closeRenderer paths must invoke this before
 * SDL_DestroyRenderer to keep the cache from holding a dangling pointer.
 */
void invalidateTextCacheForRenderer(SDL_Renderer *renderer);

/* Drop cached text entries for a Font XID being closed (XUnloadFont,
 * XFreeFont). The TTF_Font behind the entry will be torn down by the caller;
 * without this, a later cache hit would feed a freed font into a re-render
 * path.
 */
void invalidateTextCacheForFont(Font fontXid);
void freeTextCache(void);

#endif /* FONT_H */
