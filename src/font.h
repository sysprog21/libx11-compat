#ifndef FONT_H
#define FONT_H

#include <stddef.h>
#include <X11/Xlib.h>
#include "gc.h"
#include "sdl-ttf-compat.h"

extern void freeFontStorage(void);
Bool initFontStorage(void);

typedef enum {
    COMPAT_FONT_OVERRIDE,
    COMPAT_FONT_BUNDLED,
    COMPAT_FONT_HOST,
} CompatFontSource;

typedef struct {
    Uint32 first;
    Uint32 last;
} CompatFontRange;

#define DEFAULT_FONT_SIZE 10
#define COMPAT_FONT_SAMPLE_FIRST 0x20u
#define COMPAT_FONT_SAMPLE_LIMIT 0x400u

typedef struct {
    const char *filePath;
    const char *family;
    const char *style;
    int index;
    int weight;
    int slant;
    int width;
    int spacing;
    Bool scalable;
    CompatFontSource source;
    const CompatFontRange *ranges; /* Sorted, disjoint Unicode ranges. */
    size_t rangeCount;
    Bool sampledCoverage; /* Only the sample interval has been checked. */
    const int *pixelSizes;
    size_t sizeCount;

    /* Position of the family in each CompatFallbackFamily probe list, so Xft
     * prefers the same families as core fonts. UCHAR_MAX when unlisted.
     */
    unsigned char probeRank[4];
} CompatFontFace;

/* Indexed face data is valid during visit and finish. All callbacks run under
 * the index lock and must avoid re-entering the font index. When wantsProbes is
 * given and returns True, the system fonts outside the font path are visited
 * too.
 */
Bool compatFontVisitIndex(Bool (*visit)(const CompatFontFace *, void *),
                          Bool (*wantsProbes)(void *),
                          Bool (*finish)(void *),
                          void *data);
Bool compatFontFaceHasChar(const CompatFontFace *face, Uint32 codepoint);

/* Remember SDL_ttf point probes for a face, so sampled coverage opens a file at
 * most once per character. Only valid inside compatFontVisitIndex.
 */
Bool compatFontRecallProbe(const CompatFontFace *face,
                           Uint32 codepoint,
                           Bool *provided);
void compatFontRememberProbe(const CompatFontFace *face,
                             Uint32 codepoint,
                             Bool provided);

/* Metadata reader used by a single scan, independent of SDL_ttf rendering. */
typedef struct CompatFontMetadata CompatFontMetadata;
CompatFontMetadata *compatFontMetadataOpen(void);
void compatFontMetadataClose(CompatFontMetadata *metadata);
Bool compatFontMetadataRead(CompatFontMetadata *metadata,
                            const char *path,
                            Bool (*visit)(const CompatFontFace *, void *),
                            void *data);

typedef enum {
    FALLBACK_MONOSPACE,
    FALLBACK_SERIF,
    FALLBACK_SANS_BOLD,
    FALLBACK_SANS,
} CompatFallbackFamily;

CompatFallbackFamily compatFontClassifyFallback(const char *name);

/* Pixel size actually used by the fallback font openers. */
int compatFontFallbackSize(int size);

/* How a caller that shares faces wants the candidates of a fallback search
 * opened and dropped: each candidate is opened with open, and every one that is
 * rejected, or that the caller later abandons, goes back through close. With no
 * opener the search uses TTF_OpenFont-style opens and TTF_CloseFont.
 */
typedef struct {
    TTF_Font *(*open)(const char *path, int size, int index, void *context);
    void (*close)(TTF_Font *font, void *context);

    /* Held around each probe of a candidate, which reads glyphs from a face
     * that other handles may be using. Both or neither: one alone is ignored.
     */
    void (*lock)(TTF_Font *font, void *context);
    void (*unlock)(TTF_Font *font, void *context);
    void *context;
} CompatFaceOpener;

/* Open a fallback face for `familyHint` at `size`, sharing the per-family
 * probe-path tables (sans / sans-bold / serif / monospace) the core font path
 * uses for XLoadQueryFont fallbacks. familyHint may be NULL (treated as "sans")
 * or any free-form family / XLFD substring - the heuristics inside font.c
 * decide which probe list applies. A NULL codepoint requests a base text face.
 *
 * Returns a TTF_Font * the caller must TTF_CloseFont (or give to opener->close
 * when one was passed), or NULL when no probe path is openable on this host.
 * *path (malloc'd, caller frees; NULL when unavailable) and *index identify the
 * face so a caller can reopen it, which SDL_ttf cannot hand back.
 */
TTF_Font *compatFontOpenFallbackFace(const char *familyHint,
                                     int size,
                                     const Uint32 *codepoint,
                                     char **path,
                                     int *index,
                                     const CompatFaceOpener *opener);

#define ASCII_RENDER_PROBE_TEXT "Aa0 "

/* True if font renders ASCII text at its opened size. A face can open and
 * report glyphs yet fail to load any of them at some sizes: a bitmap-only
 * strike, or hinting bytecode the FreeType interpreter rejects at small ppem
 * (macOS Helvetica below 8 pixels). Inline because the standalone libXft-compat
 * build of xft.c calls it too.
 */
static inline Bool compatFontCanRenderText(TTF_Font *font)
{
    if (!font)
        return False;
    SDL_Color black = {0, 0, 0, 255};
    SDL_Surface *surface =
        TTF_RenderUTF8_Solid(font, ASCII_RENDER_PROBE_TEXT, black);
    if (!surface)
        return False;
    Bool renderable = surface->w > 0 && surface->h > 0;
    SDL_FreeSurface(surface);
    return renderable;
}

/* Face-wide maximum advance in pixels of the face `font` was opened from at
 * `size`. When `path` names that file and FreeType is usable, the value is
 * FreeType's own face->size->metrics.max_advance for the same file and pixel
 * size. Without FreeType, use the rounded nominal advance of a scalable
 * OpenType face. Other fonts use the widest glyph SDL_ttf can probe.
 * Returns 0 for a NULL font. Defined in src/font-metrics.c.
 */
int compatFontMaxAdvance(TTF_Font *font, const char *path, int size);
int compatFontMaxAdvanceForIndex(TTF_Font *font,
                                 const char *path,
                                 int index,
                                 int size);

/* Keep the encoded length and the fixed-cell advance count separate. */
int compatFontTextWidth(XFontStruct *font,
                        const char *text,
                        size_t byteLength,
                        size_t fixedCharCount);
int compatFontDrawString(Display *display,
                         Drawable drawable,
                         GC gc,
                         int x,
                         int y,
                         const char *text,
                         int byteLength,
                         size_t fixedCharCount);
int compatFontDrawImageString(Display *display,
                              Drawable drawable,
                              GC gc,
                              int x,
                              int y,
                              const char *text,
                              int byteLength,
                              size_t fixedCharCount);

/* Saturate a glyph metric into XCharStruct's short fields instead of letting
 * the cast wrap (a 40000-pixel advance must not become negative).
 */
short compatFontClampMetric(long value);

Bool compatFontIsClientUsable(Font fontXid);

/* True when the font draws through the embedded bitmap, one glyph per byte. */
Bool compatFontDrawsBytes(Font fontXid);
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

/* Paint a glyph surface as a bitmap, the way a server draws core text: each ink
 * pixel goes once through the paint context's fill style, function and plane
 * mask. The surface is averaged down (or repeated up) to dest, after its
 * coverage is stretched in place so that thin glyphs still leave ink.
 */
Bool drawTextMask(SDL_Renderer *renderer,
                  GC gc,
                  Drawable drawable,
                  SDL_Surface *glyphs,
                  const SDL_Rect *dest,
                  GraphicContext *paint);

#endif /* FONT_H */
