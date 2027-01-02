#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <strings.h>
#include <wchar.h>
#include <sys/stat.h>
#include <errno.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <fontconfig/fontconfig.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>

#include "sdl-compat.h"
#include "sdl-ttf-compat.h"
#include "errors.h"
#include "colors.h"
#include "resource-types.h"
#include "atoms.h"
#include "drawing.h"
#include "display.h"
#include "events.h"
#include "gc.h"
#include "util.h"
#include "font.h"
#include "render-stats.h"

typedef struct {
    CompatFontFace face;
    char *XLFName;
    Bool asciiMetrics;
    Bool checkedAsciiMetrics;
    Bool probeOnly;
    Uint32 *probes; /* Sorted codepoint << 1 | provided. */
    size_t probeCount;
    size_t probeCapacity;
} FontCacheEntry;

typedef struct {
    TTF_Font *ttf;
    unsigned int gcRefs;
    Bool closePending;
    Bool hasCoreMetrics;
    short coreAscent;
    short coreDescent;
    short coreWidth;
    Bool useFixedBitmap;

    /* The XLFD/alias name the face was loaded from, kept so the face can be
     * reopened at a different HiDPI scale after the window moves between
     * differently scaled monitors. basePixelSize is the unscaled size parsed
     * from that name once at load (so the per-draw scale check does not reparse
     * the XLFD on the hot path); openedPixelSize is the scaled size the face is
     * currently open at, so a scale change shows up as a size mismatch. See
     * compatFontSyncScale.
     */
    char *name;
    char *filePath;
    char *openedFilePath;
    char *openedName; /* Listed name of the opened face, NULL if unindexed. */
    int faceIndex;
    int openedFaceIndex;
    int basePixelSize;
    int openedPixelSize;

    /* Fixed-width TTF metrics captured once per face open (and re-open on a
     * scale change), so getTextWidthForChars can refresh a client XFontStruct
     * without a per-call TTF_GlyphMetrics lookup on the measurement hot path.
     * Only meaningful for a fixed-width face that has no core-metric override;
     * core-metric fonts use coreAscent/coreDescent/coreWidth instead.
     */
    Bool ttfFixedMetricsValid;
    short ttfAscent;
    short ttfDescent;
    XCharStruct ttfFixedChar;
} CompatFont;

#define GET_FONT_RESOURCE(fontXID) ((CompatFont *) GET_XID_VALUE(fontXID))
#define GET_FONT(fontXID) \
    (GET_FONT_RESOURCE(fontXID) ? GET_FONT_RESOURCE(fontXID)->ttf : NULL)
#define MIN_FONT_SIZE 6
#define MAX_FONT_SIZE 72
#define FIXED_BITMAP_WIDTH 6
#define FIXED_BITMAP_HEIGHT 13

/* Match the core metrics reported for Xvfb's "fixed" alias. The bundled 6x13
 * bitmap has 13 rows, so drawing it in an 11/2 box keeps every glyph pixel
 * inside the row extent clients use when clearing scrolled text.
 */
#define FIXED_BITMAP_ASCENT 11
#define FIXED_BITMAP_DESCENT 2
#define FIXED_BITMAP_CHAR_COUNT 128
typedef struct {
    Bool loaded;
    unsigned char rows[FIXED_BITMAP_CHAR_COUNT][FIXED_BITMAP_HEIGHT];
} FixedBitmapFont;

static FixedBitmapFont fixedBitmapFont;
static SDL_SpinLock fixedBitmapFontLock;

static void finishTextDamage(Drawable drawable, const SDL_Rect *damage)
{
    /* Use the stamp-preserving present: renderText has just recorded a stamp
     * for this cell, and the generic present path would evict it again.
     */
    presentDrawableRectIfVisibleNoStampInvalidate(drawable, damage);
}

/* Project-bundled "fonts" wins for self-contained checkouts; the remaining
 * entries let normal Xlib clients pick up host-system fonts without having to
 * call XSetFontPath. Missing directories are filtered out at scan time.
 */
static const char *DEFAULT_FONT_SEARCH_PATHS[] = {
#if defined(__APPLE__)
    "/System/Library/Fonts",
    "/System/Library/Fonts/Supplemental",
    "/Library/Fonts",
#else
    "/usr/share/fonts",
    "/usr/local/share/fonts",
#endif
};

static pthread_mutex_t fontIndexLock = PTHREAD_MUTEX_INITIALIZER;
static Array defaultPaths;
static Array fontIndex;
static Array fontAliasNames;
static Array *fontSearchPaths;
static Array *fontCache;
static size_t fontOverrideCount;
static size_t fontPreferredCount;

/* coreFontMetricsForName needs to consult loadFixedBitmapFont() (defined
 * further down) to decide whether to advertise the bitmap-font metrics.
 */
static Bool loadFixedBitmapFont(void);
static const char *const *fallbackProbePaths(CompatFallbackFamily family,
                                             size_t *count);
static Bool fillXCharStruct(TTF_Font *font,
                            unsigned int character,
                            XCharStruct *charStruct);

// Check if the given path points to an existing directory
static Bool checkFontPath(const char *path)
{
    if (!path)
        return False;
    struct stat s;
    int err;
    while ((err = stat(path, &s)) == -1 && errno == EAGAIN)
        ;
    return err == 0 && S_ISDIR(s.st_mode);
}

static char *getFontXLFDName(const CompatFontFace *face)
{
    const char *weight = face->weight >= FC_WEIGHT_BOLD     ? "bold"
                         : face->weight < FC_WEIGHT_REGULAR ? "light"
                                                            : "medium";
    char slant = face->slant == FC_SLANT_ITALIC    ? 'i'
                 : face->slant == FC_SLANT_OBLIQUE ? 'o'
                                                   : 'r';
    const char *width = face->width < FC_WIDTH_NORMAL   ? "condensed"
                        : face->width > FC_WIDTH_NORMAL ? "expanded"
                                                        : "normal";
    char spacing = face->spacing >= FC_MONO ? 'm' : 'p';
    /* Keep the compact ADD_STYLE form accepted by Tk. */
    size_t length = strlen(face->family) + 64;
    char *name = malloc(length);
    if (name)
        snprintf(name, length, "--%s-%s-%c-%s-0-0-0-0-%c-0-iso10646-1",
                 face->family, weight, slant, width, spacing);
    return name;
}

static Bool isSupportedFontFileName(const char *name)
{
    const char *ext = strrchr(name, '.');
    static const char *const extensions[] = {".ttf", ".ttc", ".otf", ".dfont",
                                             ".bdf"};
    if (ext) {
        for (size_t i = 0; i < ARRAY_LENGTH(extensions); i++) {
            if (!strcasecmp(ext, extensions[i]))
                return True;
        }
    }
    return False;
}

static Bool fontHasPositiveAdvanceForChar(TTF_Font *font, Uint16 ch)
{
    int minX, maxX, minY, maxY, advance;
    return TTF_GlyphIsProvided(font, ch) &&
           TTF_GlyphMetrics(font, ch, &minX, &maxX, &minY, &maxY, &advance) !=
               -1 &&
           advance > 0;
}

static Bool fontHasAsciiTextMetrics(TTF_Font *font)
{
    if (!fontHasPositiveAdvanceForChar(font, ' ') ||
        !fontHasPositiveAdvanceForChar(font, '0') ||
        !fontHasPositiveAdvanceForChar(font, 'A') ||
        !fontHasPositiveAdvanceForChar(font, 'a'))
        return False;
    return compatFontCanRenderText(font);
}

static int compareCodepointToRange(const void *key, const void *element)
{
    Uint32 codepoint = *(const Uint32 *) key;
    const CompatFontRange *range = element;
    return (codepoint > range->last) - (codepoint < range->first);
}

Bool compatFontFaceHasChar(const CompatFontFace *face, Uint32 codepoint)
{
    return face->rangeCount &&
           bsearch(&codepoint, face->ranges, face->rangeCount,
                   sizeof(*face->ranges), compareCodepointToRange);
}

static FontCacheEntry *findEntryByFace(const char *path, int index)
{
    for (size_t i = 0; i < fontCache->length; i++) {
        FontCacheEntry *entry = fontCache->array[i];
        if (entry->face.index == index && !strcmp(entry->face.filePath, path))
            return entry;
    }
    return NULL;
}

#define PROBE_CACHE_LIMIT 4096

static size_t findProbe(const FontCacheEntry *entry, Uint32 codepoint)
{
    size_t low = 0, high = entry->probeCount;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (entry->probes[mid] >> 1 < codepoint)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

Bool compatFontRecallProbe(const CompatFontFace *face,
                           Uint32 codepoint,
                           Bool *provided)
{
    /* The visited face is the first member of its cache entry. */
    const FontCacheEntry *entry = (const FontCacheEntry *) face;
    size_t at = findProbe(entry, codepoint);
    if (at == entry->probeCount || entry->probes[at] >> 1 != codepoint)
        return False;
    *provided = entry->probes[at] & 1;
    return True;
}

void compatFontRememberProbe(const CompatFontFace *face,
                             Uint32 codepoint,
                             Bool provided)
{
    FontCacheEntry *entry = (FontCacheEntry *) face;

    /* A request can name every codepoint, on every face. Past the limit, later
     * queries probe again.
     */
    if (entry->probeCount >= PROBE_CACHE_LIMIT)
        return;
    if (entry->probeCount == entry->probeCapacity) {
        size_t capacity = entry->probeCapacity ? entry->probeCapacity * 2 : 16;
        Uint32 *probes = realloc(entry->probes, capacity * sizeof(*probes));
        if (!probes)
            return; /* A later query probes again. */
        entry->probes = probes;
        entry->probeCapacity = capacity;
    }
    size_t at = findProbe(entry, codepoint);
    memmove(entry->probes + at + 1, entry->probes + at,
            (entry->probeCount - at) * sizeof(*entry->probes));
    entry->probes[at] = codepoint << 1 | (provided != False);
    entry->probeCount++;
}

static void freeFontEntry(FontCacheEntry *entry)
{
    free((void *) entry->face.filePath);
    free((void *) entry->face.family);
    free((void *) entry->face.style);
    free((void *) entry->face.ranges);
    free((void *) entry->face.pixelSizes);
    free(entry->probes);
    free(entry->XLFName);
    free(entry);
}

static void *copyArray(const void *items, size_t count, size_t size)
{
    void *copy = count ? malloc(count * size) : NULL;
    if (copy)
        memcpy(copy, items, count * size);
    return copy;
}

static Bool collectFontFace(const CompatFontFace *face, void *data)
{
    CompatFontSource source = *(const CompatFontSource *) data;
    FontCacheEntry *entry = calloc(1, sizeof(*entry));
    if (!entry)
        return False;
    entry->face = *face;
    entry->face.source = source;
    memset(entry->face.probeRank, UCHAR_MAX, sizeof(entry->face.probeRank));
    entry->face.filePath = strdup(face->filePath);
    entry->face.family = strdup(face->family);
    entry->face.style = strdup(face->style);
    entry->face.ranges =
        copyArray(face->ranges, face->rangeCount, sizeof(*face->ranges));
    entry->face.pixelSizes =
        copyArray(face->pixelSizes, face->sizeCount, sizeof(*face->pixelSizes));
    entry->XLFName = getFontXLFDName(face);
    if (!entry->face.filePath || !entry->face.family || !entry->face.style ||
        (face->rangeCount && !entry->face.ranges) ||
        (face->sizeCount && !entry->face.pixelSizes) || !entry->XLFName ||
        !insertArray(fontCache, entry)) {
        freeFontEntry(entry);
        return False;
    }
    return True;
}

/* The attributes SDL_ttf can report for an open face. */
static CompatFontFace faceFromTtf(TTF_Font *font)
{
    const char *family = TTF_FontFaceFamilyName(font);
    int style = TTF_GetFontStyle(font);
    return (CompatFontFace) {
        .family = family ? family : "",
        .weight = style & TTF_STYLE_BOLD ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR,
        .slant = style & TTF_STYLE_ITALIC ? FC_SLANT_ITALIC : FC_SLANT_ROMAN,
        .width = FC_WIDTH_NORMAL,
        .spacing = TTF_FontFaceIsFixedWidth(font) ? FC_MONO : FC_PROPORTIONAL,
    };
}

/* Retain font discovery on builds without usable FreeType headers/library. */
static Bool collectSdlFont(const char *path, CompatFontSource source)
{
    TTF_Font *font = TTF_OpenFont(path, DEFAULT_FONT_SIZE);
    if (!font)
        return True;
    int style = TTF_GetFontStyle(font);
    const char *styleName = "Regular";
    if (style & TTF_STYLE_BOLD)
        styleName = style & TTF_STYLE_ITALIC ? "Bold Italic" : "Bold";
    else if (style & TTF_STYLE_ITALIC)
        styleName = "Italic";
    CompatFontRange ranges[COMPAT_FONT_SAMPLE_LIMIT - COMPAT_FONT_SAMPLE_FIRST];
    size_t rangeCount = 0;
    for (Uint32 cp = COMPAT_FONT_SAMPLE_FIRST; cp < COMPAT_FONT_SAMPLE_LIMIT;
         cp++) {
        if (!xc_TTF_GlyphIsProvidedUcs4(font, cp))
            continue;
        if (rangeCount && cp == ranges[rangeCount - 1].last + 1)
            ranges[rangeCount - 1].last = cp;
        else
            ranges[rangeCount++] = (CompatFontRange) {cp, cp};
    }
    CompatFontFace face = faceFromTtf(font);
    face.filePath = path;
    face.style = styleName;
    face.scalable = True;
    face.ranges = ranges;
    face.rangeCount = rangeCount;
    face.sampledCoverage = True;
    Bool success = collectFontFace(&face, &source);
    TTF_CloseFont(font);
    return success;
}

static char *joinFontPath(const char *dir, size_t length, const char *suffix)
{
    size_t suffixLength = strlen(suffix);
    char *path = malloc(length + suffixLength + 1);
    if (path) {
        memcpy(path, dir, length);
        memcpy(path + length, suffix, suffixLength + 1);
    }
    return path;
}

static Bool stringArrayContains(const Array *array, const char *string)
{
    if (!array || !string)
        return False;
    for (size_t i = 0; i < array->length; i++) {
        const char *entry = array->array[i];
        if (entry && !strcmp(entry, string))
            return True;
    }
    return False;
}

static Bool addFontPath(Array *paths,
                        const char *dir,
                        size_t length,
                        const char *suffix)
{
    while (length > 1 && dir[length - 1] == '/')
        length--;
    if (!length)
        return True;
    if (length == 1 && *dir == '/' && *suffix == '/')
        suffix++;
    char *path = joinFontPath(dir, length, suffix);
    if (!path)
        return False;
    if (!checkFontPath(path)) {
        free(path);
        return True;
    }
    if (stringArrayContains(paths, path)) {
        free(path);
        return True;
    }
    if (insertArray(paths, path))
        return True;
    free(path);
    return False;
}

static Bool addFontPathList(Array *paths,
                            const char *list,
                            const char *suffix,
                            Bool absolute)
{
    for (const char *part = list; part && *part;) {
        const char *end = strchr(part, ':');
        size_t length = end ? (size_t) (end - part) : strlen(part);
        if ((!absolute || *part == '/') &&
            !addFontPath(paths, part, length, suffix))
            return False;
        part = end ? end + 1 : NULL;
    }
    return True;
}

static Bool setDefaultFontPaths(Array *paths,
                                size_t *overrideCount,
                                size_t *preferredCount)
{
    if (!addFontPathList(paths, getenv("LIBX11_COMPAT_FONT_PATH"), "", False))
        return False;
    *overrideCount = paths->length;
    if (!addFontPath(paths, "fonts", sizeof("fonts") - 1, ""))
        return False;
    *preferredCount = paths->length;
#ifndef __APPLE__
    const char *home = getenv("HOME");
    const char *xdgHome = getenv("XDG_DATA_HOME");
    if (xdgHome && *xdgHome == '/') {
        if (!addFontPath(paths, xdgHome, strlen(xdgHome), "/fonts"))
            return False;
    }
    if (home && *home &&
        (!addFontPath(paths, home, strlen(home), "/.local/share/fonts") ||
         !addFontPath(paths, home, strlen(home), "/.fonts")))
        return False;
    const char *xdgDirs = getenv("XDG_DATA_DIRS");
    if (!xdgDirs || !*xdgDirs)
        xdgDirs = "/usr/local/share:/usr/share";
    if (!addFontPathList(paths, xdgDirs, "/fonts", True))
        return False;
#endif
    for (size_t i = 0; i < ARRAY_LENGTH(DEFAULT_FONT_SEARCH_PATHS); i++) {
        const char *path = DEFAULT_FONT_SEARCH_PATHS[i];
        if (!addFontPath(paths, path, strlen(path), ""))
            return False;
    }
    return True;
}

static void freeFontPaths(Array *paths)
{
    for (size_t i = 0; i < paths->length; i++)
        free(paths->array[i]);
    freeArray(paths);
}

static Bool ensureFontPaths(void)
{
    if (fontSearchPaths)
        return True;
    if (!setDefaultFontPaths(&defaultPaths, &fontOverrideCount,
                             &fontPreferredCount)) {
        freeFontPaths(&defaultPaths);
        return False;
    }
    fontSearchPaths = &defaultPaths;
    return True;
}

static int compareDirent(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name);
}

static Bool scanFontDirectory(const char *path,
                              CompatFontSource source,
                              CompatFontMetadata *metadata,
                              Array *visited,
                              unsigned int depth)
{
    /* Root path aliases are allowed; don't follow directory symlinks while
     * descending. Deduplicate overlapping roots such as Apple's Supplemental
     * directory and the default XDG/system directories.
     */
    if (depth >= 64)
        return True;
    char *real = realpath(path, NULL);
    if (!real)
        return True;
    if (stringArrayContains(visited, real)) {
        free(real);
        return True;
    }
    if (!insertArray(visited, real)) {
        free(real);
        return False;
    }
    struct dirent **entries;
    int count = scandir(path, &entries, NULL, compareDirent);
    if (count < 0)
        return errno != ENOMEM;
    Bool success = True;
    for (int i = 0; i < count; i++) {
        const char *name = entries[i]->d_name;
        if (success && strcmp(name, ".") && strcmp(name, "..")) {
            size_t pathLength = strlen(path);
            size_t nameLength = strlen(name);
            Bool separator = path[pathLength - 1] != '/';
            char *child = malloc(pathLength + separator + nameLength + 1);
            if (child) {
                memcpy(child, path, pathLength);
                if (separator)
                    child[pathLength++] = '/';
                memcpy(child + pathLength, name, nameLength + 1);
            }
            if (!child) {
                success = False;
            } else {
                struct stat st;
                if (lstat(child, &st) == 0) {
                    if (S_ISDIR(st.st_mode)) {
                        success = scanFontDirectory(child, source, metadata,
                                                    visited, depth + 1);
                    } else if (isSupportedFontFileName(name) &&
                               (S_ISREG(st.st_mode) ||
                                (S_ISLNK(st.st_mode) && stat(child, &st) == 0 &&
                                 S_ISREG(st.st_mode)))) {
                        success = metadata ? compatFontMetadataRead(
                                                 metadata, child,
                                                 collectFontFace, &source)
                                           : collectSdlFont(child, source);
                    }
                }
                free(child);
            }
        }
        free(entries[i]);
    }
    free(entries);
    return success;
}

static void clearFontIndex(void)
{
    if (!fontCache)
        return;
    for (size_t i = 0; i < fontCache->length; i++)
        freeFontEntry(fontCache->array[i]);
    freeArray(fontCache);
    fontCache = NULL;
}

static void rankProbeFamilies(void)
{
    for (CompatFallbackFamily list = FALLBACK_MONOSPACE; list <= FALLBACK_SANS;
         list++) {
        size_t count;
        const char *const *paths = fallbackProbePaths(list, &count);
        /* Walk backwards so an earlier probe path overwrites a later one. */
        while (count-- > 0) {
            const char *family = NULL;
            for (size_t i = 0; i < fontCache->length && !family; i++) {
                FontCacheEntry *entry = fontCache->array[i];
                if (!strcmp(entry->face.filePath, paths[count]))
                    family = entry->face.family;
            }
            for (size_t i = 0; family && i < fontCache->length; i++) {
                FontCacheEntry *entry = fontCache->array[i];
                if (!strcasecmp(entry->face.family, family))
                    entry->face.probeRank[list] = (unsigned char) count;
            }
        }
    }
}

static Bool ensureFontIndex(void)
{
    if (fontCache)
        return True;
    if (!ensureFontPaths())
        return False;
    fontCache = &fontIndex;
    CompatFontMetadata *metadata = compatFontMetadataOpen();
    Bool sdl = !metadata && TTF_Init() == 0;
    Array visited = {0};
    Bool success = True;
    for (size_t i = 0;
         (metadata || sdl) && i < fontSearchPaths->length && success; i++) {
        CompatFontSource source = i < fontOverrideCount ? COMPAT_FONT_OVERRIDE
                                  : i < fontPreferredCount ? COMPAT_FONT_BUNDLED
                                                           : COMPAT_FONT_HOST;
        success = scanFontDirectory(fontSearchPaths->array[i], source, metadata,
                                    &visited, 0);
    }
    freeFontPaths(&visited);
    if (sdl)
        TTF_Quit();
    compatFontMetadataClose(metadata);
    if (success)
        rankProbeFamilies();
    else
        clearFontIndex();
    return success;
}

static FontCacheEntry *findProbeEntry(const char *path);

/* Visit the system fonts the font path leaves out. They back the aliases and a
 * match the path cannot satisfy, as real fontconfig ignores XSetFontPath.
 */
static Bool visitProbeFaces(Bool (*visit)(const CompatFontFace *, void *),
                            void *data)
{
    if (TTF_Init() != 0)
        return True;
    Bool success = True;
    for (CompatFallbackFamily list = FALLBACK_MONOSPACE;
         list <= FALLBACK_SANS && success; list++) {
        size_t count;
        const char *const *paths = fallbackProbePaths(list, &count);
        for (size_t i = 0; i < count && success; i++) {
            FontCacheEntry *entry = findProbeEntry(paths[i]);
            if (entry && entry->probeOnly)
                success = visit(&entry->face, data);
        }
    }
    TTF_Quit();
    return success;
}

Bool compatFontVisitIndex(Bool (*visit)(const CompatFontFace *, void *),
                          Bool (*wantsProbes)(void *),
                          Bool (*finish)(void *),
                          void *data)
{
    pthread_mutex_lock(&fontIndexLock);
    Bool success = ensureFontIndex();
    for (size_t i = 0; success && i < fontCache->length; i++) {
        FontCacheEntry *entry = fontCache->array[i];
        if (!entry->probeOnly)
            success = visit(&entry->face, data);
    }
    if (success && wantsProbes && wantsProbes(data))
        success = visitProbeFaces(visit, data);
    if (success && finish)
        success = finish(data);
    pthread_mutex_unlock(&fontIndexLock);
    return success;
}

Bool initFontStorage(void)
{
    pthread_mutex_lock(&fontIndexLock);
    Bool success = ensureFontPaths();
    pthread_mutex_unlock(&fontIndexLock);
    return success;
}

void freeFontStorage(void)
{
    /* Drop cached text textures before their renderers are destroyed. */
    freeTextCache();
    freeTextStamps();
    pthread_mutex_lock(&fontIndexLock);
    clearFontIndex();
    if (fontSearchPaths) {
        freeFontPaths(fontSearchPaths);
        fontSearchPaths = NULL;
    }
    freeFontPaths(&fontAliasNames);
    pthread_mutex_unlock(&fontIndexLock);
}
static int requestedFontSize(const char *name);

static Bool containsIgnoreCase(const char *text, const char *needle)
{
    if (!text || !needle || !*needle)
        return False;
    size_t needleLen = strlen(needle);
    for (const char *p = text; *p; p++) {
        size_t i = 0;
        while (i < needleLen && p[i]) {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z')
                a = (char) (a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (char) (b - 'A' + 'a');
            if (a != b)
                break;
            i++;
        }
        if (i == needleLen)
            return True;
    }
    return False;
}

static Bool wantsMonospaceFallback(const char *name);

static Bool isFontAlias(const char *name)
{
    if (!name)
        return False;

    /* Discrete short aliases plus a few XLFD prefixes that real X11 clients
     * request when there is no font server. findFontCacheEntry ByName checks
     * the cache first, so an XLFD that does happen to be scanned in is honored
     * verbatim; this list is only the fallback after exact match misses.
     * -adobe-times- is not fixed-width, but x11perf requests it for TR10/TR24
     * tests and would otherwise abort on XOpenFont(None).
     */
    return wantsMonospaceFallback(name) || !strcasecmp(name, "fixed") ||
           !strcasecmp(name, "variable") || !strcasecmp(name, "cursor") ||
           !strcasecmp(name, "6x13") || !strcasecmp(name, "7x13") ||
           !strcasecmp(name, "7x13bold") || !strcasecmp(name, "8x13") ||
           !strcasecmp(name, "7x14") || !strcasecmp(name, "9x13") ||
           !strcasecmp(name, "9x15") || !strcasecmp(name, "9x18") ||
           !strcasecmp(name, "12x24") ||
           containsIgnoreCase(name, "helvetica") ||
           containsIgnoreCase(name, "helv") ||
           containsIgnoreCase(name, "adobe-times") ||
           containsIgnoreCase(name, "times") ||
           containsIgnoreCase(name, "schoolbook") ||
           (name[0] == '-' && containsIgnoreCase(name, "iso8859")) ||
           ((containsIgnoreCase(name, "-medium-r-") ||
             containsIgnoreCase(name, "-bold-r-")) &&
            containsIgnoreCase(name, "-p-"));
}

/* Probe paths for a monospace face when the search-path scan does not pick one
 * up. For example, macOS keeps its fonts as .ttc which the .ttf-only scan
 * skips, and minimal Linux containers may have only freefont present in a
 * deeper subdirectory. The first path that TTF_OpenFont accepts is adopted into
 * the cache so subsequent XLoadFont calls hit the fast path.
 */
static const char *MONOSPACE_PROBE_PATHS[] = {
#if defined(__APPLE__)
    "/System/Library/Fonts/Menlo.ttc",
    "/System/Library/Fonts/Monaco.ttf",
    "/System/Library/Fonts/Courier.dfont",
#else
    "/usr/share/fonts/truetype/freefont/FreeMono.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",
#endif
};

static const char *SANS_PROBE_PATHS[] = {
#if defined(__APPLE__)
    "/System/Library/Fonts/Helvetica.ttc",
    "/System/Library/Fonts/LucidaGrande.ttc",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
#else

    /* Regular width first: a plain Helvetica/sans request must map to a
     * regular-width face. The Narrow (condensed) URW/Liberation variants were
     * ordered first here, so Linux menus rendered in a squished font that did
     * not match the macOS Helvetica. Keep Narrow only as a last resort for
     * hosts that ship nothing else.
     */
    "/usr/share/fonts/opentype/urw-base35/NimbusSans-Regular.otf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/opentype/urw-base35/NimbusSansNarrow-Regular.otf",
    "/usr/share/fonts/truetype/liberation/LiberationSansNarrow-Regular.ttf",
#endif
};

static const char *SANS_BOLD_PROBE_PATHS[] = {
#if defined(__APPLE__)
    "/System/Library/Fonts/Helvetica.ttc",
    "/System/Library/Fonts/LucidaGrande.ttc",
    "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
#else

    /* Regular width first, matching SANS_PROBE_PATHS: the Narrow bold faces
     * belong last so a bold sans request does not render condensed.
     */
    "/usr/share/fonts/opentype/urw-base35/NimbusSans-Bold.otf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/opentype/urw-base35/NimbusSansNarrow-Bold.otf",
    "/usr/share/fonts/truetype/liberation/LiberationSansNarrow-Bold.ttf",
#endif
};

static const char *SERIF_PROBE_PATHS[] = {
#if defined(__APPLE__)
    "/System/Library/Fonts/Times.ttc",
    "/System/Library/Fonts/Supplemental/Times New Roman.ttf",
#else
    "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSerif.ttf",
#endif
};

static int clampFontSize(int size)
{
    if (size < MIN_FONT_SIZE)
        return MIN_FONT_SIZE;
    if (size > MAX_FONT_SIZE)
        return MAX_FONT_SIZE;
    return size;
}

int compatFontFallbackSize(int size)
{
    return clampFontSize(size);
}

static Bool coreFontsUseHiDpiScale(void)
{
    /* Scale core fonts only for apps whose geometry is promoted; a uniform
     * upscale app (self-scaling, GTK core-font, or Xt/Athena) must keep 1x
     * metrics or the font scale and the present upscale compound. The shared
     * predicate keeps this in lockstep with the geometry-promotion path.
     */
    return compatHiDpiPromoteToolkits();
}

/* Backing scale used to enlarge core fonts. Clamp to a 1x floor so a
 * low-density or anomalous SDL size ratio below 1.0 cannot shrink text below
 * its requested size; the promotion path only ever enlarges, never reduces.
 */
static double coreFontHiDpiScale(void)
{
    double scale = compatGlobalHiDpiScale();
    return scale < 1.0 ? 1.0 : scale;
}

static int hiDpiScaledPixelSize(int size)
{
    if (!coreFontsUseHiDpiScale())
        return size;
    double scaled = (double) size * coreFontHiDpiScale();
    if (scaled < MIN_FONT_SIZE)
        return MIN_FONT_SIZE;
    return scaled > INT_MAX ? INT_MAX : (int) lround(scaled);
}

static int fixedBitmapHiDpiScale(void)
{
    if (!coreFontsUseHiDpiScale())
        return 1;
    int scale = (int) lround(compatGlobalHiDpiScale());
    return scale > 1 ? scale : 1;
}

static short hiDpiScaledMetric(short value)
{
    if (!coreFontsUseHiDpiScale() || value == 0)
        return value;
    double scaled = (double) value * coreFontHiDpiScale();
    if (scaled > SHRT_MAX)
        return SHRT_MAX;
    if (scaled < SHRT_MIN)
        return SHRT_MIN;
    return (short) lround(scaled);
}

/* Fixed-bitmap variant of hiDpiScaledMetric: fonts drawn by
 * renderFixedBitmapText are painted at the nearest-integer factor, so their
 * reported metrics must use the same integer factor rather than the raw
 * fractional one. Otherwise, on a fractional backing scale (e.g. 1.5x) the
 * client measures a 6*1.5=9px advance while glyphs paint in 6*round(1.5)=12px
 * cells.
 */
static short fixedBitmapScaledMetric(short value)
{
    if (value == 0)
        return value;
    int scaled = value * fixedBitmapHiDpiScale();
    if (scaled > SHRT_MAX)
        return SHRT_MAX;
    if (scaled < SHRT_MIN)
        return SHRT_MIN;
    return (short) scaled;
}

static int decipointsToPixelSize(int decipoints)
{
    /* Xvfb resolves wildcard-resolution XLFD requests against its 100 DPI
     * core-font catalog. SDL_ttf takes a pixel-sized request here, so convert
     * decipoints with the same default DPI: pixels = points * 100 / 72.
     */
    return clampFontSize((decipoints * 100 + 360) / 720);
}

static Bool parsePositiveIntBounded(const char *text,
                                    int saturationCap,
                                    int *valueReturn)
{
    if (!text || !*text)
        return False;
    int value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9')
            return False;
        int digit = *p - '0';

        /* XLFD numeric fields are caller-controlled. Reject the multiply before
         * it can wrap, and saturate once the running value exceeds the caller's
         * cap. The remaining digits are drained without arithmetic so a bogus
         * trailing non-digit still flags the whole field as non-numeric.
         */
        if (value > (INT_MAX - digit) / 10 || value > saturationCap) {
            value = saturationCap;
            for (++p; *p; p++) {
                if (*p < '0' || *p > '9')
                    return False;
            }
            break;
        }
        value = value * 10 + digit;
    }

    /* The in-loop guard uses the value before the current digit, so a final
     * digit can push the result just past saturationCap (e.g. "21474833"
     * against a decipoint cap). Clamp on exit so callers can rely on the return
     * never exceeding the cap, keeping downstream math (decipoints * 100 + 360)
     * inside int range.
     */
    if (value > saturationCap)
        value = saturationCap;
    *valueReturn = value;
    return True;
}

static Bool parsePositiveInt(const char *text, int *valueReturn)
{
    return parsePositiveIntBounded(text, MAX_FONT_SIZE, valueReturn);
}

static int wildcardStylePixelSize(const char *name)
{
    static const char *const styleMarkers[] = {"-r-*-", "-i-*-", "-o-*-"};
    for (size_t i = 0; i < ARRAY_LENGTH(styleMarkers); i++) {
        const char *start = strstr(name, styleMarkers[i]);
        if (!start)
            continue;
        start += strlen(styleMarkers[i]);
        const char *end = strchr(start, '-');
        if (!end || end == start)
            continue;
        size_t len = (size_t) (end - start);
        if (len >= 16)
            continue;
        char buffer[16];
        int pixelSize = 0;
        memcpy(buffer, start, len);
        buffer[len] = '\0';
        if (parsePositiveInt(buffer, &pixelSize))
            return clampFontSize(pixelSize);
    }
    return 0;
}

/* Read the number the compact XEphem/Motif wildcard puts between its 2nd and
 * 3rd dash, e.g. "10" in "*-lucidatypewriter*medium*-10-*-iso8859-1" or "13" in
 * "*-fixed-13-*".
 *
 * Returns the raw field value; the caller decides whether it is a pixel or a
 * point size (see xlfdHasWeightToken).
 */
static Bool compactWildcardField(const char *name, int *valueReturn)
{
    if (!name || name[0] == '-')
        return False;
    const char *firstDash = strchr(name, '-');
    if (!firstDash)
        return False;
    const char *sizeStart = strchr(firstDash + 1, '-');
    if (!sizeStart)
        return False;
    sizeStart++;
    const char *sizeEnd = strchr(sizeStart, '-');
    if (!sizeEnd || sizeEnd == sizeStart)
        return False;
    size_t len = (size_t) (sizeEnd - sizeStart);
    if (len >= 16)
        return False;
    char buffer[16];
    memcpy(buffer, sizeStart, len);
    buffer[len] = '\0';
    return parsePositiveInt(buffer, valueReturn);
}

static Bool isFontNameAlpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* A weight token proves an XLFD carries its foundry/family/weight prefix, so a
 * trailing compact number sits past the pixel slot and is a POINT size. Its
 * absence (e.g. "*-fixed-13-*") means the number is a PIXEL size. Match only a
 * delimited token ("*medium*", "-bold-"), never a bare substring: otherwise a
 * family like Bookman ("book") or Enlighten ("light") would flip a pixel field
 * into a point field.
 */
static Bool xlfdHasWeightToken(const char *name)
{
    static const char *const weights[] = {
        "medium", "bold",    "demibold", "light", "book",
        "black",  "regular", "thin",     "heavy",
    };
    for (const char *p = name; *p; p++) {
        for (size_t i = 0; i < ARRAY_LENGTH(weights); i++) {
            size_t len = strlen(weights[i]);
            if (strncasecmp(p, weights[i], len) != 0)
                continue;
            char before = p == name ? '\0' : p[-1];
            if (!isFontNameAlpha(before) && !isFontNameAlpha(p[len]))
                return True;
        }
    }
    return False;
}

/* Extract the dash-delimited XLFD field at the given logical index (a leading
 * '-' makes field 0 empty) and parse it as a positive font dimension.
 *
 * Returns False for an absent field, a wildcard/empty field, a literal zero, or
 * any non-numeric text, so a caller can fall through to the next field. The cap
 * is generous enough for a decipoint POINT_SIZE (e.g. 140); pixel callers clamp
 * the result with clampFontSize.
 */
static Bool xlfdNumericField(const char *name, int index, int *valueReturn)
{
    int cap = (INT_MAX - 360) / 100;
    const char *fieldStart = name;
    int field = 0;
    for (const char *p = name;; p++) {
        if (*p != '-' && *p != '\0')
            continue;
        if (field == index) {
            size_t len = (size_t) (p - fieldStart);
            if (len == 0 || len >= 16)
                return False;
            char buffer[16];
            int value = 0;
            memcpy(buffer, fieldStart, len);
            buffer[len] = '\0';
            if (!parsePositiveIntBounded(buffer, cap, &value) || value == 0)
                return False;
            *valueReturn = value;
            return True;
        }
        if (*p == '\0')
            return False;
        field++;
        fieldStart = p + 1;
    }
}

/* Return the XLFD SPACING field (logical index 11, the single-letter pitch code
 * p/m/c) folded to lower case, or 0 when it is absent, wildcarded, or not a
 * single letter. Reading the actual field, rather than a substring match on
 * "-m-"/"-c-", avoids tripping on a one-letter foundry/family and catches an
 * upper-case code.
 */
static char xlfdSpacingCode(const char *name)
{
    if (!name)
        return 0;

    /* Field 11 with the leading '-', one less without it, matching the
     * pixel/point field offsets in requestedFontSize.
     */
    int spacingField = name[0] == '-' ? 11 : 10;
    const char *fieldStart = name;
    int field = 0;
    for (const char *p = name;; p++) {
        if (*p != '-' && *p != '\0')
            continue;
        if (field == spacingField) {
            if ((size_t) (p - fieldStart) != 1)
                return 0;
            char c = fieldStart[0];
            if (c >= 'A' && c <= 'Z')
                c = (char) (c - 'A' + 'a');
            return c;
        }
        if (*p == '\0')
            return 0;
        field++;
        fieldStart = p + 1;
    }
}

/* True when a family hint or XLFD asks for a fixed-pitch face: a known
 * monospace family or an XLFD SPACING code of m (monospaced) or c (character
 * cell). Single source of truth shared by the core alias resolver, the alias
 * gate, and the Xft fallback openers so every path picks the same pitch for the
 * same request.
 */
static Bool wantsMonospaceFallback(const char *name)
{
    char spacing = xlfdSpacingCode(name);
    return containsIgnoreCase(name, "-misc-fixed-") ||
           containsIgnoreCase(name, "-jis-fixed-") ||
           containsIgnoreCase(name, "courier") ||
           containsIgnoreCase(name, "typewriter") ||
           containsIgnoreCase(name, "monospace") ||
           !strcasecmp(name ? name : "", "fixed") || spacing == 'm' ||
           spacing == 'c';
}

/* True for the serif families the fallback chain routes to a Times substitute.
 */
static Bool wantsSerifFallback(const char *name)
{
    return containsIgnoreCase(name, "times") ||
           containsIgnoreCase(name, "adobe-times") ||
           containsIgnoreCase(name, "schoolbook") ||
           (containsIgnoreCase(name, "serif") &&
            !containsIgnoreCase(name, "sans"));
}

/* Longest chain fallbackChain can emit: a bold serif degrades through SERIF,
 * SANS_BOLD, SANS, then the MONOSPACE net. Callers size their chain buffer with
 * this so the bound and the producer stay in lockstep.
 */
#define FALLBACK_CHAIN_MAX 4

CompatFallbackFamily compatFontClassifyFallback(const char *name)
{
    if (wantsMonospaceFallback(name))
        return FALLBACK_MONOSPACE;
    if (wantsSerifFallback(name))
        return FALLBACK_SERIF;
    if (containsIgnoreCase(name, "bold"))
        return FALLBACK_SANS_BOLD;
    return FALLBACK_SANS;
}

static const char *const *fallbackProbePaths(CompatFallbackFamily family,
                                             size_t *count)
{
    switch (family) {
    case FALLBACK_MONOSPACE:
        *count = ARRAY_LENGTH(MONOSPACE_PROBE_PATHS);
        return MONOSPACE_PROBE_PATHS;
    case FALLBACK_SERIF:
        *count = ARRAY_LENGTH(SERIF_PROBE_PATHS);
        return SERIF_PROBE_PATHS;
    case FALLBACK_SANS_BOLD:
        *count = ARRAY_LENGTH(SANS_BOLD_PROBE_PATHS);
        return SANS_BOLD_PROBE_PATHS;
    case FALLBACK_SANS:
        *count = ARRAY_LENGTH(SANS_PROBE_PATHS);
        return SANS_PROBE_PATHS;
    }
    *count = 0;
    return NULL;
}

/* Ordered families an Xft opener tries for one request: the classified family
 * first, then graceful degradations for a host missing the preferred faces.
 * Monospace is the universal fixed-pitch net, so it trails every non-monospace
 * request and appears exactly once; a monospace request has nothing better to
 * fall back to.
 *
 * Returns the entry count, filling chain (needs room for FALLBACK_CHAIN_MAX).
 */
static size_t fallbackChain(const char *name, CompatFallbackFamily *chain)
{
    Bool bold = containsIgnoreCase(name, "bold");
    size_t n = 0;
    switch (compatFontClassifyFallback(name)) {
    case FALLBACK_MONOSPACE:
        chain[n++] = FALLBACK_MONOSPACE;
        break;
    case FALLBACK_SERIF:
        chain[n++] = FALLBACK_SERIF;
        if (bold)
            chain[n++] = FALLBACK_SANS_BOLD;
        chain[n++] = FALLBACK_SANS;
        chain[n++] = FALLBACK_MONOSPACE;
        break;
    case FALLBACK_SANS_BOLD:
        chain[n++] = FALLBACK_SANS_BOLD;
        chain[n++] = FALLBACK_SANS;
        chain[n++] = FALLBACK_MONOSPACE;
        break;
    case FALLBACK_SANS:
        chain[n++] = FALLBACK_SANS;
        chain[n++] = FALLBACK_MONOSPACE;
        break;
    }
    return n;
}

/* Convert an XLFD POINT_SIZE (decipoints) to pixels at the catalog DPI, then
 * apply the one differential-verified nudge: Helvetica's 12pt (120 decipoints)
 * baseline renders at 16px, not the 17px the naive conversion yields.
 */
static int decipointsToPixelsForName(const char *name, int decipoints)
{
    int pixels = decipointsToPixelSize(decipoints);
    if (pixels == 17 && containsIgnoreCase(name, "helvetica"))
        return 16;
    return pixels;
}

static int requestedFontSize(const char *name)
{
    if (!name)
        return DEFAULT_FONT_SIZE;

    const char *x = strchr(name, 'x');
    if (x && x > name && x[1] != '\0') {
        char widthBuffer[16];
        char heightBuffer[16];
        size_t widthLen = (size_t) (x - name);
        const char *heightEnd = x + 1;
        while (*heightEnd >= '0' && *heightEnd <= '9')
            heightEnd++;
        size_t heightLen = (size_t) (heightEnd - (x + 1));
        int width = 0;
        int height = 0;
        if (widthLen < sizeof(widthBuffer) && heightLen > 0 &&
            heightLen < sizeof(heightBuffer)) {
            memcpy(widthBuffer, name, widthLen);
            widthBuffer[widthLen] = '\0';
            memcpy(heightBuffer, x + 1, heightLen);
            heightBuffer[heightLen] = '\0';
            if (parsePositiveInt(widthBuffer, &width) &&
                parsePositiveInt(heightBuffer, &height)) {
                (void) width;
                return clampFontSize(height);
            }
        }
    }

    /* A well-formed XLFD carries PIXEL_SIZE and POINT_SIZE at fixed field
     * positions (7 and 8 with the leading '-', one less without it). Read them
     * by position and prefer a real pixel size, falling back to the point size.
     * A wildcard, empty, or zero pixel field means "unspecified" and defers to
     * the point size, exactly as a font server resolves a scalable request.
     * This is the unambiguous path; the shape heuristics below only catch
     * glob-merged wildcards that are not strictly 14-field.
     */
    int pixelField = name[0] == '-' ? 7 : 6;
    int pointField = name[0] == '-' ? 8 : 7;
    int pixelSize = 0;
    if (xlfdNumericField(name, pixelField, &pixelSize))
        return clampFontSize(pixelSize);
    int pointSize = 0;
    if (xlfdNumericField(name, pointField, &pointSize))
        return decipointsToPixelsForName(name, pointSize);

    const char *doubleDash = strstr(name, "--");
    if (doubleDash) {
        int dashPixelSize = 0;
        const char *start = doubleDash + 2;
        const char *end = strchr(start, '-');
        if (end && end > start) {
            char buffer[16];
            size_t len = (size_t) (end - start);
            if (len < sizeof(buffer)) {
                memcpy(buffer, start, len);
                buffer[len] = '\0';
                if (parsePositiveInt(buffer, &dashPixelSize))
                    return clampFontSize(dashPixelSize);
            }
        }
    }

    int wildcardPixelSize = wildcardStylePixelSize(name);
    if (wildcardPixelSize)
        return wildcardPixelSize;

    /* Compact XEphem names put a size where a strict XLFD would carry many
     * fields. Read it as a POINT size only when a weight token proves the field
     * sits past the pixel slot; otherwise ("*-fixed-13-*") the number is a
     * pixel size and must not be inflated through the decipoint conversion.
     */
    int compactValue = 0;
    if (compactWildcardField(name, &compactValue)) {
        if (xlfdHasWeightToken(name))
            return decipointsToPixelsForName(name, compactValue * 10);
        return clampFontSize(compactValue);
    }

    return DEFAULT_FONT_SIZE;
}

/* Test hook: expose the resolved XLFD pixel size so the unit suite can assert
 * exact resolution for names that never load as a full font (for example the
 * "*-fixed-13-*" pixel/point ambiguity). The lowercase name keeps it out of the
 * public X11 symbol audit (tests/check-api-symbols.py).
 */
int x11compat_font_pixel_size(const char *name)
{
    return requestedFontSize(name);
}

static Bool coreFontMetricsForNameRaw(const char *name,
                                      short *ascent,
                                      short *descent,
                                      short *width)
{
    if (!name)
        return False;

    /* Legacy misc-fixed bitmap fonts. The name spells width x pixel-height, but
     * the ascent/descent split is font-specific, so keep it in an explicit
     * table rather than deriving it from the height. Reporting these instead of
     * the smaller TTF metrics stops Motif/Xt widgets packing too many text rows
     * compared with native libX11. Only advertise them when the bundled BDF
     * actually loaded; otherwise the renderer falls back to TTF and the layout
     * engine would lay out at the bitmap metrics while glyphs draw at TTF size,
     * overlapping adjacent lines.
     */
    static const struct {
        const char *name;
        short ascent, descent, width;
    } fixedFonts[] = {
        {"6x13", 11, 2, 6}, {"7x13", 11, 2, 7}, {"7x13bold", 11, 2, 7},
        {"8x13", 11, 2, 8}, {"9x13", 11, 2, 9}, {"7x14", 12, 2, 7},
        {"9x15", 12, 3, 9}, {"9x18", 14, 4, 9}, {"12x24", 22, 2, 12},
    };
    if (loadFixedBitmapFont()) {
        /* "fixed" and "cursor" are the classic bitmap aliases X clients expect
         * to resolve to the 6x13 core geometry.
         */
        const char *lookup = name;
        if (!strcasecmp(name, "fixed") || !strcasecmp(name, "cursor"))
            lookup = "6x13";
        for (size_t i = 0; i < sizeof(fixedFonts) / sizeof(fixedFonts[0]);
             i++) {
            if (!strcasecmp(lookup, fixedFonts[i].name)) {
                *ascent = fixedFonts[i].ascent;
                *descent = fixedFonts[i].descent;
                *width = fixedFonts[i].width;
                return True;
            }
        }
    }

    /* XLFD family names are case-insensitive per the X11 spec, so "-Helvetica-"
     * / "-HELVETICA-" must take the same override path as the lowercase form.
     * These pin Helvetica ascent/descent to the native-X baseline so layout
     * stays identical across hosts whose TTF Helvetica substitute differs
     * (macOS Helvetica vs Linux DejaVu Sans). Enforced by check.c and the Motif
     * layout differential, so this is metric normalization, not the times-14
     * monospace trap that was removed.
     */
    if (containsIgnoreCase(name, "-helvetica-")) {
        int size = requestedFontSize(name);
        if (size == 16 || size == 19) {
            *ascent = (short) size;
            *descent = 4;
            *width = 0;
            return True;
        }
    }
    return False;
}

static Bool usesFixedFallbackFont(const char *name);

/* HiDPI-aware wrapper over the 1x core metric table. Scaling here (rather than
 * in applyCoreFontMetrics) makes the scaled values the single source of truth:
 * XLoadFont caches them in CompatFont, so both the XFontStruct clients query
 * and the image-string background box in drawImageString stay consistent with
 * the HiDPI-scaled glyph rendering. A no-op when the global factor is 1.0.
 *
 * Fonts that render through the embedded 6x13 bitmap (usesFixedFallbackFont)
 * are painted at the nearest-integer factor, so their metrics use the matching
 * integer scaler; the other table entries render via TTF and keep the raw
 * fractional scale.
 */
static Bool coreFontMetricsForName(const char *name,
                                   short *ascent,
                                   short *descent,
                                   short *width)
{
    if (!coreFontMetricsForNameRaw(name, ascent, descent, width))
        return False;
    if (usesFixedFallbackFont(name)) {
        *ascent = fixedBitmapScaledMetric(*ascent);
        *descent = fixedBitmapScaledMetric(*descent);
        *width = fixedBitmapScaledMetric(*width);
        return True;
    }
    *ascent = hiDpiScaledMetric(*ascent);
    *descent = hiDpiScaledMetric(*descent);
    *width = hiDpiScaledMetric(*width);
    return True;
}

static Bool usesFixedFallbackFont(const char *name)
{
    if (!name)
        return False;
    return !strcasecmp(name, "fixed") || !strcasecmp(name, "cursor") ||
           !strcasecmp(name, "6x13");
}

#include "font-6x13-bitmap.h"

static void useEmbeddedFixedBitmap(void)
{
    /* The renderer reads fixedBitmapFont.rows directly, so a one-shot memcpy
     * from the generated table is enough.
     */
    memcpy(fixedBitmapFont.rows, EMBEDDED_FIXED_BITMAP_ROWS,
           sizeof(EMBEDDED_FIXED_BITMAP_ROWS));
    fixedBitmapFont.loaded = True;
}

static Bool loadFixedBitmapFont(void)
{
    SDL_AtomicLock(&fixedBitmapFontLock);
    if (fixedBitmapFont.loaded) {
        SDL_AtomicUnlock(&fixedBitmapFontLock);
        return True;
    }

    useEmbeddedFixedBitmap();
    SDL_AtomicUnlock(&fixedBitmapFontLock);
    return True;
}

static Bool fontEntryHasAsciiMetrics(FontCacheEntry *entry)
{
    if (!entry->checkedAsciiMetrics) {
        entry->checkedAsciiMetrics = True;
        const CompatFontFace *face = &entry->face;
        if (face->rangeCount && (!compatFontFaceHasChar(face, ' ') ||
                                 !compatFontFaceHasChar(face, '0') ||
                                 !compatFontFaceHasChar(face, 'A') ||
                                 !compatFontFaceHasChar(face, 'a')))
            return False;
        TTF_Font *font = xc_TTF_OpenFontIndex(face->filePath, DEFAULT_FONT_SIZE,
                                              face->index);
        if (font) {
            entry->asciiMetrics = fontHasAsciiTextMetrics(font);
            TTF_CloseFont(font);
        }
    }
    return entry->asciiMetrics;
}

static FontCacheEntry *findProbeEntry(const char *path)
{
    FontCacheEntry *indexed = findEntryByFace(path, 0);
    if (indexed)
        return indexed;
    /* XSetFontPath can omit a system probe that still backs a core alias. */
    size_t previous = fontCache->length;
    if (!collectSdlFont(path, COMPAT_FONT_HOST) ||
        fontCache->length == previous)
        return NULL;
    FontCacheEntry *entry = fontCache->array[previous];
    entry->probeOnly = True;
    return entry;
}

static Bool matchesFallbackFamily(const FontCacheEntry *entry,
                                  CompatFallbackFamily family)
{
    if (family == FALLBACK_MONOSPACE)
        return entry->face.spacing >= FC_MONO;
    if (entry->face.spacing >= FC_MONO)
        return False;
    Bool serif = wantsSerifFallback(entry->face.family);
    if (family == FALLBACK_SERIF)
        return serif;
    return !serif && (family != FALLBACK_SANS_BOLD ||
                      entry->face.weight >= FC_WEIGHT_BOLD);
}

static FontCacheEntry *findAliasFace(CompatFallbackFamily family)
{
    for (size_t i = 0; i < fontCache->length; i++) {
        FontCacheEntry *entry = fontCache->array[i];
        if (entry->face.source == COMPAT_FONT_HOST)
            break;
        if (matchesFallbackFamily(entry, family) &&
            fontEntryHasAsciiMetrics(entry))
            return entry;
    }
    size_t count;
    const char *const *paths = fallbackProbePaths(family, &count);
    for (size_t i = 0; i < count; i++) {
        FontCacheEntry *entry = findProbeEntry(paths[i]);
        if (entry &&
            (family != FALLBACK_MONOSPACE || entry->face.spacing >= FC_MONO) &&
            fontEntryHasAsciiMetrics(entry))
            return entry;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < fontCache->length; i++) {
            FontCacheEntry *entry = fontCache->array[i];
            if ((pass || (entry->face.spacing >= FC_MONO) ==
                             (family == FALLBACK_MONOSPACE)) &&
                fontEntryHasAsciiMetrics(entry))
                return entry;
        }
    }
    return NULL;
}

static FontCacheEntry *findAliasedFontForName(const char *name)
{
    if (usesFixedFallbackFont(name))
        return findAliasFace(FALLBACK_MONOSPACE);

    /* Core bitmap aliases (7x13, 8x13, 9x15, 12x24, ...) carry fixed-pitch
     * metrics from the table in coreFontMetricsForNameRaw, which reports a
     * width there and 0 for the proportional Helvetica pins. Render them
     * fixed-pitch so glyph advances match those metrics; sans below would draw
     * proportional glyphs under monospace metrics.
     */
    short coreAscent, coreDescent, coreWidth;
    if (coreFontMetricsForNameRaw(name, &coreAscent, &coreDescent,
                                  &coreWidth) &&
        coreWidth > 0)
        return findAliasFace(FALLBACK_MONOSPACE);

    /* Classify the family once, then map it to a face. Monospace is opt-in: a
     * known fixed-pitch family or an XLFD SPACING code of "m" (monospaced) or
     * "c" (character cell), which compatFontClassifyFallback tests first so
     * lucidatypewriter stays fixed rather than taking a "lucida" sans branch,
     * and which resolves to the core fixed bitmap. Every other family maps to
     * its TTF probe list: a generic or wildcarded
     * "-*-*-<weight>-r-normal-...-iso8859-1", which is what Motif's label and
     * button fontLists request, defaults to proportional sans, weight aware.
     * Real X hands a generic request a variable font, so defaulting to
     * monospace here made Motif menu push buttons (medium weight) render
     * fixed-pitch while bold labels came out proportional, splitting one menu
     * across two fonts.
     */
    return findAliasFace(compatFontClassifyFallback(name));
}

static TTF_Font *openCandidate(const CompatFaceOpener *opener,
                               const char *path,
                               int size,
                               int index)
{
    return opener ? opener->open(path, size, index, opener->context)
                  : xc_TTF_OpenFontIndex(path, size, index);
}

static void closeCandidate(const CompatFaceOpener *opener, TTF_Font *font)
{
    if (opener)
        opener->close(font, opener->context);
    else
        TTF_CloseFont(font);
}

static TTF_Font *recordOpenedPath(TTF_Font *font,
                                  const char *path,
                                  char **openedPath,
                                  const CompatFaceOpener *opener)
{
    if (!openedPath)
        return font;
    *openedPath = strdup(path);
    if (*openedPath)
        return font;
    closeCandidate(opener, font);
    return NULL;
}

static Bool fallbackFontProvides(TTF_Font *font,
                                 Uint32 codepoint,
                                 const CompatFaceOpener *opener)
{
    Bool locked = opener && opener->lock && opener->unlock;
    if (locked)
        opener->lock(font, opener->context);
    Bool provides = codepoint == UINT32_MAX
                        ? compatFontCanRenderText(font)
                        : xc_TTF_GlyphIsProvidedUcs4(font, codepoint);
    if (locked)
        opener->unlock(font, opener->context);
    return provides;
}

static TTF_Font *openIndexedFallback(int size,
                                     const char *skipPath,
                                     Uint32 codepoint,
                                     char **openedPath,
                                     int *openedIndex,
                                     Bool preferredOnly,
                                     CompatFallbackFamily family,
                                     const CompatFaceOpener *opener)
{
    if (!ensureFontIndex())
        return NULL;
    for (size_t i = 0; i < fontCache->length; i++) {
        FontCacheEntry *entry = fontCache->array[i];
        const CompatFontFace *face = &entry->face;
        if (preferredOnly && entry->face.source == COMPAT_FONT_HOST)
            break;
        if ((skipPath && !strcmp(face->filePath, skipPath)) ||
            (preferredOnly && codepoint == UINT32_MAX &&
             !matchesFallbackFamily(entry, family)) ||
            (codepoint == UINT32_MAX && !fontEntryHasAsciiMetrics(entry)) ||
            (codepoint != UINT32_MAX && face->rangeCount &&
             (!face->sampledCoverage ||
              (codepoint >= COMPAT_FONT_SAMPLE_FIRST &&
               codepoint < COMPAT_FONT_SAMPLE_LIMIT)) &&
             !compatFontFaceHasChar(face, codepoint)))
            continue;
        TTF_Font *font =
            openCandidate(opener, face->filePath, size, face->index);
        if (!font)
            continue;
        if (fallbackFontProvides(font, codepoint, opener)) {
            if (openedIndex)
                *openedIndex = face->index;
            return recordOpenedPath(font, face->filePath, openedPath, opener);
        }
        closeCandidate(opener, font);
    }
    return NULL;
}

static TTF_Font *openRenderableFallbackFont(const char *name,
                                            int size,
                                            const char *skipPath,
                                            Uint32 codepoint,
                                            char **openedPath,
                                            int *openedIndex,
                                            const CompatFaceOpener *opener)
{
    CompatFallbackFamily chain[FALLBACK_CHAIN_MAX];
    size_t stages = fallbackChain(name, chain);
    pthread_mutex_lock(&fontIndexLock);
    TTF_Font *font = openIndexedFallback(size, skipPath, codepoint, openedPath,
                                         openedIndex, True, chain[0], opener);
    pthread_mutex_unlock(&fontIndexLock);
    if (font)
        return font;
    for (size_t stage = 0; stage < stages; stage++) {
        size_t count;
        const char *const *paths = fallbackProbePaths(chain[stage], &count);
        for (size_t i = 0; i < count; i++) {
            if (skipPath && !strcmp(paths[i], skipPath))
                continue;
            font = openCandidate(opener, paths[i], size, 0);
            if (!font)
                continue;
            if (fallbackFontProvides(font, codepoint, opener)) {
                if (openedIndex)
                    *openedIndex = 0;
                return recordOpenedPath(font, paths[i], openedPath, opener);
            }
            closeCandidate(opener, font);
        }
    }
    pthread_mutex_lock(&fontIndexLock);
    font = openIndexedFallback(size, skipPath, codepoint, openedPath,
                               openedIndex, False, chain[0], opener);
    pthread_mutex_unlock(&fontIndexLock);
    return font;
}

TTF_Font *compatFontOpenFallbackFace(const char *familyHint,
                                     int size,
                                     const Uint32 *codepoint,
                                     char **path,
                                     int *index,
                                     const CompatFaceOpener *opener)
{
    if (path)
        *path = NULL;
    if (index)
        *index = 0;
    return openRenderableFallbackFont(
        familyHint ? familyHint : "sans", clampFontSize(size), NULL,
        codepoint ? *codepoint : UINT32_MAX, path, index, opener);
}

/* XLFD names keep only coarse weight and width classes, so several faces can
 * share one.
 *
 * Return the face nearest to what the name says: Bold rather than Black,
 * Regular rather than SemiBold.
 */
static FontCacheEntry *nearestNamedEntry(FontCacheEntry *match)
{
    FontCacheEntry *nearest = match;
    int nearestScore = INT_MAX;
    for (size_t i = 0; i < fontCache->length; i++) {
        FontCacheEntry *entry = fontCache->array[i];
        if (entry->probeOnly || strcasecmp(entry->XLFName, match->XLFName))
            continue;
        const CompatFontFace *face = &entry->face;
        int weight = face->weight >= FC_WEIGHT_BOLD     ? FC_WEIGHT_BOLD
                     : face->weight < FC_WEIGHT_REGULAR ? FC_WEIGHT_LIGHT
                                                        : FC_WEIGHT_REGULAR;
        int width = face->width < FC_WIDTH_NORMAL   ? FC_WIDTH_CONDENSED
                    : face->width > FC_WIDTH_NORMAL ? FC_WIDTH_EXPANDED
                                                    : FC_WIDTH_NORMAL;
        int score = 1000 * (int) face->source + abs(face->weight - weight) +
                    abs(face->width - width);
        if (score < nearestScore) {
            nearest = entry;
            nearestScore = score;
        }
    }
    return nearest;
}

static FontCacheEntry *findFontCacheEntryByName(const char *name)
{
    /* Exact cache match wins so a real scanned font is never shadowed by an
     * alias prefix. Aliases only kick in when no entry matches. Tk's font
     * matching (GetScreenFont) can hand XLoadQueryFont a NULL family name;
     * without this guard the strcmp below dereferences NULL. Treat it as a miss
     * so XLoadQueryFont returns NULL and the caller tries the next candidate.
     */
    if (!name || !ensureFontIndex())
        return NULL;
    FontCacheEntry *family = NULL;
    int familyScore = INT_MAX;
    for (size_t i = 0; i < fontCache->length; i++) {
        FontCacheEntry *entry = fontCache->array[i];
        if (!strcasecmp(entry->XLFName, name))
            return nearestNamedEntry(entry);

        /* A fallback outside the font path answers only to its listed name,
         * which XA_FONT reports, not to searches.
         */
        if (!entry->probeOnly && !strcasecmp(entry->face.family, name)) {
            int score = 1000 * (int) entry->face.source +
                        abs(entry->face.weight - FC_WEIGHT_REGULAR) +
                        abs(entry->face.slant - FC_SLANT_ROMAN) +
                        abs(entry->face.width - FC_WIDTH_NORMAL);
            if (score < familyScore) {
                family = entry;
                familyScore = score;
            }
        }
    }
    if (family)
        return family;
    if (strchr(name, '*') || strchr(name, '?')) {
        Bool aliasRequest = isFontAlias(name);
        for (size_t i = 0; i < fontCache->length; i++) {
            FontCacheEntry *entry = fontCache->array[i];
            if (entry->face.source == COMPAT_FONT_HOST)
                break;
            if (!entry->probeOnly && matchWildcard(name, entry->XLFName) &&
                (!aliasRequest || fontEntryHasAsciiMetrics(entry))) {
                FontCacheEntry *nearest = nearestNamedEntry(entry);
                return !aliasRequest || fontEntryHasAsciiMetrics(nearest)
                           ? nearest
                           : entry;
            }
        }
        if (aliasRequest) {
            FontCacheEntry *fallback = findAliasedFontForName(name);
            if (fallback)
                return fallback;
        }
        for (size_t i = 0; i < fontCache->length; i++) {
            FontCacheEntry *entry = fontCache->array[i];
            if (!entry->probeOnly && matchWildcard(name, entry->XLFName) &&
                (!aliasRequest || fontEntryHasAsciiMetrics(entry))) {
                FontCacheEntry *nearest = nearestNamedEntry(entry);
                return !aliasRequest || fontEntryHasAsciiMetrics(nearest)
                           ? nearest
                           : entry;
            }
        }
    }
    if (isFontAlias(name)) {
        FontCacheEntry *aliased = findAliasedFontForName(name);
        if (aliased)
            return aliased;
    }
    return NULL;
}

/* The listed name of an indexed face, which reloads that face. The attributes
 * SDL_ttf reports cannot express its weight, slant or width.
 */
static char *copyIndexedFontName(const char *path, int index)
{
    if (!path)
        return NULL;
    char *name = NULL;
    pthread_mutex_lock(&fontIndexLock);
    FontCacheEntry *entry =
        ensureFontIndex() ? findEntryByFace(path, index) : NULL;
    if (entry)
        name = strdup(entry->XLFName);
    pthread_mutex_unlock(&fontIndexLock);
    return name;
}

/* Open (or reopen) the TTF face for a CompatFont at the current HiDPI scale.
 * Mirrors the primary-then-fallback open sequence XLoadFont uses, so a rebuild
 * on a scale change picks the same face the client originally got. Closes any
 * existing face first and records the pixel size it was opened at.
 *
 * Returns True on success, leaving resource->ttf unchanged on failure.
 */
static Bool compatFontOpenFace(CompatFont *resource, const char *name)
{
    if (!resource->filePath) {
        pthread_mutex_lock(&fontIndexLock);
        FontCacheEntry *fontEntry = findFontCacheEntryByName(name);
        if (fontEntry) {
            resource->filePath = strdup(fontEntry->face.filePath);
            resource->faceIndex = fontEntry->face.index;
        }
        pthread_mutex_unlock(&fontIndexLock);
        if (!resource->filePath)
            return False;
    }
    int baseSize = requestedFontSize(name);
    int fontSize = hiDpiScaledPixelSize(baseSize);
    const char *openPath = resource->openedFilePath ? resource->openedFilePath
                                                    : resource->filePath;
    int index = resource->openedFilePath ? resource->openedFaceIndex
                                         : resource->faceIndex;
    TTF_Font *ttf = xc_TTF_OpenFontIndex(openPath, fontSize, index);
    if (!ttf || !compatFontCanRenderText(ttf)) {
        /* Search for a renderable substitute whenever the opened face cannot
         * render, including on a reopen at a new scale: a face that rendered at
         * the load size can become unrenderable at another size (a bitmap-only
         * strike), so keep it only if no substitute is found. Skip the path
         * just tried (openPath) rather than always the primary, so a rescale
         * skips the failing face and not merely the original request.
         */
        char *fallbackPath = NULL;
        int fallbackIndex;
        TTF_Font *fallback =
            openRenderableFallbackFont(name, fontSize, openPath, UINT32_MAX,
                                       &fallbackPath, &fallbackIndex, NULL);
        if (fallback) {
            if (ttf)
                TTF_CloseFont(ttf);
            ttf = fallback;
            free(resource->openedFilePath);
            resource->openedFilePath = fallbackPath;
            resource->openedFaceIndex = fallbackIndex;
            free(resource->openedName);
            resource->openedName = NULL;
        } else {
            free(fallbackPath);
        }
    }
    if (!ttf)
        return False;
    if (!resource->openedFilePath) {
        resource->openedFilePath = strdup(resource->filePath);
        resource->openedFaceIndex = resource->faceIndex;
        if (!resource->openedFilePath) {
            TTF_CloseFont(ttf);
            return False;
        }
    }
    if (!resource->openedName)
        resource->openedName = copyIndexedFontName(resource->openedFilePath,
                                                   resource->openedFaceIndex);
    if (resource->ttf)
        TTF_CloseFont(resource->ttf);
    resource->ttf = ttf;
    resource->basePixelSize = baseSize;
    resource->openedPixelSize = fontSize;

    /* Capture the face metrics once here so the measurement path can refresh a
     * client XFontStruct after a scale change without a per-call TTF lookup.
     * ttfAscent/ttfDescent mirror exactly what fillFontStructFromTTF stores, so
     * re-applying them when the scale is unchanged is a no-op; ttfFixedChar is
     * only meaningful for a fixed-width face. Recomputed on every reopen, so
     * all three stay correct across a scale change.
     */
    resource->ttfAscent = (short) TTF_FontAscent(ttf);
    resource->ttfDescent = (short) abs(TTF_FontDescent(ttf));
    resource->ttfFixedMetricsValid =
        TTF_FontFaceIsFixedWidth(ttf) &&
        fillXCharStruct(ttf, 'n', &resource->ttfFixedChar);
    return True;
}

/* Rebuild the face if the process HiDPI scale changed since it was opened, so
 * text drawn (or measured) after a monitor move lands at the destination
 * monitor's physical size instead of the source monitor's. hiDpiScaledPixelSize
 * folds the current global scale into the target pixel size, so an unchanged
 * scale (the common single-monitor case) leaves openedPixelSize matching and
 * this is a cheap no-op. On a real rebuild the font's cached glyph textures are
 * evicted so they re-render at the new size.
 *
 * The scale tracked is the process-global one (compatGlobalHiDpiScale), not the
 * destination drawable's, which matches X11's single dpi-per-screen model and
 * how core fonts were already sized at load. A Font is display-wide, so if a
 * promoted app kept two top-levels on differently scaled monitors and shared
 * one font, only the monitor matching the current global scale would render at
 * the right physical size. That is inherent to a single global font scale and
 * no worse than the pre-change frozen-at-load size; the in-tree promoted
 * consumer (xwpe) is single-top-level, so it does not arise. Keying a set of
 * faces and the text cache by target scale would fix the multi-top-level case,
 * but that is not a real workload here.
 *
 * Called from the drawing/measuring consumers on the thread about to use the
 * face, not eagerly from the DISPLAY_CHANGED handler. The rebuild closes the
 * old face, so it is confined to single-threaded clients: the compat font paths
 * do not take LockDisplay, so under XInitThreads another thread could be inside
 * an SDL_ttf call on the same face and freeing it there would be a
 * use-after-free. A multi-threaded client on a mixed-DPI move keeps the
 * pre-existing behavior (text at the source scale until the client reloads the
 * font), never a crash. The single-threaded case covers the interactive
 * window-drag this targets.
 */
static void compatFontSyncScale(Font fontXid, CompatFont *resource)
{
    if (!resource || !resource->name || !resource->ttf)
        return;
    if (compatDisplayThreadsInitialized())
        return;
    if (hiDpiScaledPixelSize(resource->basePixelSize) ==
        resource->openedPixelSize)
        return;
    if (compatFontOpenFace(resource, resource->name)) {
        resource->hasCoreMetrics = coreFontMetricsForName(
            resource->name, &resource->coreAscent, &resource->coreDescent,
            &resource->coreWidth);
        invalidateTextCacheForFont(fontXid);
    }
}

Font XLoadFont(Display *display, _Xconst char *name)
{
    SET_X_SERVER_REQUEST(display, X_OpenFont);
    XID font = ALLOC_XID();
    if (font == None) {
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }
    SET_XID_TYPE(font, FONT);
    CompatFont *resource = calloc(1, sizeof(*resource));
    if (!resource) {
        FREE_XID(font);
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }

    /* Guard NULL before strdup: Tk's font matching can hand XLoadQueryFont a
     * NULL family name, which must stay a BadName miss (not a crash). A NULL
     * name leaves resource->name NULL and short-circuits the open below.
     */
    if (name)
        resource->name = strdup(name);

    /* Use the unified lookup (inside compatFontOpenFace) so XLoadFont and the
     * rest of the font code agree on cache-first, alias-second ordering.
     * Open-coding the alias check here used to shadow exact XLFD matches. A
     * non-NULL name whose strdup failed is out of memory, not a bad name;
     * report it like the calloc failure above rather than as BadName.
     */
    if (name && !resource->name) {
        free(resource);
        FREE_XID(font);
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }

#ifdef __EMSCRIPTEN__

    /* In the browser, let the built-in bitmap aliases (fixed / cursor / 6x13)
     * load with no TTF face. compatFontOpenFace would otherwise scan for and
     * open a freetype face, so an app that uses only these core fonts could not
     * link the nofont stub and drop the ~1.6 MB freetype/harfbuzz stack. The
     * embedded 6x13 bitmap covers them: the draw path already renders a
     * NULL-face fixed font through it, and queryFontStruct builds the
     * XFontStruct from the core metrics. Native keeps opening a TTF face here,
     * so its "fixed" rendering is unchanged.
     */
    if (usesFixedFallbackFont(name)) {
        resource->useFixedBitmap = True;
        resource->hasCoreMetrics = coreFontMetricsForName(
            name, &resource->coreAscent, &resource->coreDescent,
            &resource->coreWidth);
        SET_XID_VALUE(font, resource);
        return font;
    }
#endif

    if (!resource->name || !compatFontOpenFace(resource, name)) {
        free(resource->name);
        free(resource->filePath);
        free(resource->openedFilePath);
        free(resource->openedName);
        free(resource);
        FREE_XID(font);
        LOG("Failed to load font %s!\n", name ? name : "(null)");
        handleError(0, display, None, 0, BadName, 0);
        return None;
    }
    resource->hasCoreMetrics =
        coreFontMetricsForName(name, &resource->coreAscent,
                               &resource->coreDescent, &resource->coreWidth);
    resource->useFixedBitmap = usesFixedFallbackFont(name);
    SET_XID_VALUE(font, resource);
    return font;
}

Bool compatFontIsClientUsable(Font fontXid)
{
    if (fontXid == None || !IS_TYPE(fontXid, FONT))
        return False;
    CompatFont *resource = GET_FONT_RESOURCE(fontXid);

    /* A fixed-bitmap alias with no TTF face (the wasm freetype-free path) is
     * still client usable: it renders and measures through the embedded 6x13
     * bitmap. Native fixed fonts keep a TTF face, so this disjunct never
     * changes a native outcome.
     */
    return resource && (resource->ttf || resource->useFixedBitmap) &&
           !resource->closePending;
}

Bool compatFontDrawsBytes(Font fontXid)
{
    if (fontXid == None || !IS_TYPE(fontXid, FONT))
        return False;
    CompatFont *resource = GET_FONT_RESOURCE(fontXid);
    return resource && !resource->ttf && resource->useFixedBitmap;
}

Bool compatFontRetainForGC(Font fontXid)
{
    if (fontXid == None || !IS_TYPE(fontXid, FONT))
        return False;
    CompatFont *resource = GET_FONT_RESOURCE(fontXid);

    /* Retain a fixed-bitmap alias (NULL TTF face) for GC use as well; it draws
     * through the embedded bitmap. Native fixed fonts keep a face, so this is a
     * no-op there.
     */
    if (!resource || (!resource->ttf && !resource->useFixedBitmap))
        return False;
    resource->gcRefs++;
    return True;
}

static void freeFontResource(Font fontXid, CompatFont *resource)
{
    if (!resource)
        return;
    invalidateTextCacheForFont(fontXid);
    if (resource->ttf)
        TTF_CloseFont(resource->ttf);
    free(resource->name);
    free(resource->filePath);
    free(resource->openedFilePath);
    free(resource->openedName);
    free(resource);
    SET_XID_VALUE(fontXid, NULL);
    SET_XID_TYPE(fontXid, CLOSED_FONT);
}

void compatFontReleaseForGC(Font fontXid)
{
    if (fontXid == None || !IS_TYPE(fontXid, FONT))
        return;
    CompatFont *resource = GET_FONT_RESOURCE(fontXid);
    if (!resource)
        return;
    if (resource->gcRefs > 0)
        resource->gcRefs--;
    if (resource->gcRefs == 0 && resource->closePending)
        freeFontResource(fontXid, resource);
}

int compatFontClose(Display *display, Font fontXid)
{
    (void) display;
    if (fontXid == None || !IS_TYPE(fontXid, FONT))
        return 1;
    CompatFont *resource = GET_FONT_RESOURCE(fontXid);
    if (!resource)
        return 1;
    resource->closePending = True;
    if (resource->gcRefs > 0) {
        invalidateTextCacheForFont(fontXid);
        return 1;
    }
    freeFontResource(fontXid, resource);
    return 1;
}

int XFreeFontPath(char **list)
{
    free(list);
    return 1;
}

static char *internAliasFontName(const char *name)
{
    if (!name)
        return NULL;
    for (size_t i = 0; i < fontAliasNames.length; i++) {
        char *cached = fontAliasNames.array[i];
        if (cached && !strcmp(cached, name))
            return cached;
    }
    char *copy = strdup(name);
    if (!copy)
        return NULL;
    if (!insertArray(&fontAliasNames, copy)) {
        free(copy);
        return NULL;
    }
    return copy;
}

static const char *aliasFamilyForPattern(const char *pattern)
{
    if (containsIgnoreCase(pattern, "times"))
        return "Times";
    if (containsIgnoreCase(pattern, "helvetica") ||
        containsIgnoreCase(pattern, "helv"))
        return "Helvetica";
    if (containsIgnoreCase(pattern, "courier"))
        return "Courier";
    if (containsIgnoreCase(pattern, "fixed") ||
        containsIgnoreCase(pattern, "jis-fixed"))
        return "Fixed";
    if (!strcmp(pattern, "variable"))
        return "Helvetica";
    return "Fixed";
}

static char aliasSlantForPattern(const char *pattern)
{
    if (containsIgnoreCase(pattern, "-i-") ||
        containsIgnoreCase(pattern, "-o-"))
        return 'i';
    return 'r';
}

static char aliasSpacingForPattern(const char *pattern)
{
    if (containsIgnoreCase(pattern, "fixed") ||
        containsIgnoreCase(pattern, "courier") || !strcmp(pattern, "fixed") ||
        !strcmp(pattern, "cursor"))
        return 'm';
    return 'p';
}

static char *concreteAliasNameForPattern(const char *pattern)
{
    if (!pattern)
        return NULL;
    if (!strchr(pattern, '*') && !strchr(pattern, '?'))
        return internAliasFontName(pattern);
    const char *family = aliasFamilyForPattern(pattern);
    const char *weight =
        containsIgnoreCase(pattern, "bold") ? "bold" : "medium";
    char slant = aliasSlantForPattern(pattern);
    char spacing = aliasSpacingForPattern(pattern);
    int pixelSize = requestedFontSize(pattern);
    char name[256];
    snprintf(name, sizeof(name),
             "-compat-%s-%s-%c-normal--%d-0-0-0-%c-0-iso10646-1", family,
             weight, slant, pixelSize, spacing);
    return internAliasFontName(name);
}

static Bool aliasPatternNeedsSyntheticName(const char *pattern)
{
    return containsIgnoreCase(pattern, "times") ||
           containsIgnoreCase(pattern, "helvetica") ||
           containsIgnoreCase(pattern, "helv") ||
           containsIgnoreCase(pattern, "arial") ||
           containsIgnoreCase(pattern, "lucida") ||
           ((strstr(pattern, "-medium-r-") || strstr(pattern, "-bold-r-")) &&
            strstr(pattern, "-p-"));
}

char **XGetFontPath(Display *display, int *npaths_return)
{
    SET_X_SERVER_REQUEST(display, X_GetFontPath);
    *npaths_return = 0;
    pthread_mutex_lock(&fontIndexLock);
    char **list = NULL;
    if (ensureFontPaths()) {
        size_t count = fontSearchPaths->length;
        size_t bytes = (count + 1) * sizeof(char *);
        for (size_t i = 0; i < count; i++)
            bytes += strlen(fontSearchPaths->array[i]) + 1;
        list = malloc(bytes);
        if (list) {
            char *path = (char *) (list + count + 1);
            for (size_t i = 0; i < count; i++) {
                size_t size = strlen(fontSearchPaths->array[i]) + 1;
                list[i] = memcpy(path, fontSearchPaths->array[i], size);
                path += size;
            }
            list[count] = NULL;
            *npaths_return = (int) count;
        }
    }
    pthread_mutex_unlock(&fontIndexLock);
    if (!list)
        handleOutOfMemory(0, display, 0, 0);
    return list;
}

int XSetFontPath(Display *display, char **directories, int ndirs)
{
    SET_X_SERVER_REQUEST(display, X_SetFontPath);
    if (ndirs < 0)
        return 0;
    Array next = {0};
    size_t overrides = 0;
    size_t preferred = 0;
    Bool success = True;
    if (!directories || !ndirs) {
        success = setDefaultFontPaths(&next, &overrides, &preferred);
    } else {
        for (int i = 0; i < ndirs && success; i++) {
            if (directories[i])
                success = addFontPath(&next, directories[i],
                                      strlen(directories[i]), "");
        }
    }
    if (!success) {
        freeFontPaths(&next);
        handleOutOfMemory(0, display, 0, 0);
        return 0;
    }
    pthread_mutex_lock(&fontIndexLock);
    clearFontIndex();
    freeFontPaths(&defaultPaths);
    defaultPaths = next;
    fontSearchPaths = &defaultPaths;
    fontOverrideCount = overrides;
    fontPreferredCount = preferred;
    pthread_mutex_unlock(&fontIndexLock);
    return 1;
}

static char **listFontsLocked(const char *pattern,
                              int maxnames,
                              int *actual_count_return)
{
    if (!ensureFontIndex())
        return NULL;
    Array names;
    initArray(&names, 0);
    static char *aliases[] = {"fixed", "cursor", "9x13", "9x15"};
    if (fontCache->length > 0) {
        for (size_t i = 0; i < ARRAY_LENGTH(aliases); i++) {
            if (matchWildcard(pattern, aliases[i])) {
                insertArray(&names, aliases[i]);
                if ((int) names.length >= maxnames)
                    break;
            }
        }
    }
    Bool aliasPattern = isFontAlias(pattern);
    if (aliasPattern && (int) names.length < maxnames) {
        FontCacheEntry *aliased = findAliasedFontForName(pattern);
        char *aliasName = aliasPatternNeedsSyntheticName(pattern)
                              ? concreteAliasNameForPattern(pattern)
                              : (aliased ? aliased->XLFName : NULL);
        if (aliased && aliasName && !stringArrayContains(&names, aliasName))
            insertArray(&names, aliasName);
    }
    size_t i;
    for (i = 0; i < fontCache->length && (int) names.length < maxnames; i++) {
        FontCacheEntry *entry = fontCache->array[i];
        char *name = entry->XLFName;
        if (!entry->probeOnly && matchWildcard(pattern, name) &&
            (!aliasPattern || fontEntryHasAsciiMetrics(entry)) &&
            !stringArrayContains(&names, name))
            insertArray(&names, name);
    }

    /* Resolve aliases to a stable cache-owned name. Returning the caller's
     * pattern would alias caller-owned memory and could embed wildcards in the
     * result list.
     */
    if (names.length == 0 && isFontAlias(pattern)) {
        FontCacheEntry *aliased = findAliasedFontForName(pattern);
        char *aliasName = aliasPatternNeedsSyntheticName(pattern)
                              ? concreteAliasNameForPattern(pattern)
                              : (aliased ? aliased->XLFName : NULL);
        if (aliased && aliasName)
            insertArray(&names, aliasName);
    }
    *actual_count_return = (int) names.length;
    if (names.length == 0) {
        freeArray(&names);
        return NULL;
    }

    /* Copy names into caller-owned storage. Returning raw cache or alias-intern
     * pointers would dangle after XSetFontPath rebuilds the font cache, so each
     * entry is duplicated. The trailing NULL lets XFreeFontNames walk the list
     * without needing a separate count.
     */
    char **list = malloc(sizeof(char *) * (names.length + 1));
    if (!list) {
        freeArray(&names);
        *actual_count_return = 0;
        return NULL;
    }
    for (size_t k = 0; k < names.length; k++) {
        list[k] = strdup((const char *) names.array[k]);
        if (!list[k]) {
            for (size_t f = 0; f < k; f++)
                free(list[f]);
            free(list);
            freeArray(&names);
            *actual_count_return = 0;
            return NULL;
        }
    }
    list[names.length] = NULL;
    freeArray(&names);
    return list;
}

char **XListFonts(Display *display,
                  _Xconst char *pattern,
                  int maxnames,
                  int *actual_count_return)
{
    SET_X_SERVER_REQUEST(display, X_ListFonts);
    if (!actual_count_return)
        return NULL;
    *actual_count_return = 0;
    if (!pattern || maxnames <= 0)
        return NULL;
    pthread_mutex_lock(&fontIndexLock);
    char **names = listFontsLocked(pattern, maxnames, actual_count_return);
    pthread_mutex_unlock(&fontIndexLock);
    return names;
}

int XFreeFontNames(char **list)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XFreeFontNames.html
    if (!list)
        return 1;
    for (char **p = list; *p; p++)
        free(*p);
    free(list);
    return 1;
}

static void freeFontStructContents(XFontStruct *font_struct)
{
    if (!font_struct)
        return;
    free(font_struct->properties);
    free(font_struct->per_char);
    font_struct->properties = NULL;
    font_struct->per_char = NULL;
}

static void freeFontStruct(XFontStruct *font_struct)
{
    if (!font_struct)
        return;
    freeFontStructContents(font_struct);
    free(font_struct);
}

int XFreeFont(Display *display, XFontStruct *font_struct)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XFreeFont.html
    SET_X_SERVER_REQUEST(display, X_CloseFont);
    if (!font_struct)
        return 1;
    if (font_struct->fid != None)
        compatFontClose(display, font_struct->fid);
    freeFontStruct(font_struct);
    return 1;
}

int XFreeFontInfo(char **names, XFontStruct *free_info, int actual_count)
{
    if (names)
        XFreeFontNames(names);
    if (free_info) {
        for (int i = 0; i < actual_count; i++)
            freeFontStructContents(free_info + i);
        free(free_info);
    }
    return 1;
}

Bool XGetFontProperty(XFontStruct *font_struct,
                      Atom atom,
                      unsigned long *value_return)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XGetFontProperty.html
    Bool res = False;
    char *name;
    switch (atom) {
    case XA_FONT: {
        TTF_Font *font = GET_FONT(font_struct->fid);
        CompatFont *opened = GET_FONT_RESOURCE(font_struct->fid);
        if (font && opened && opened->openedName)
            name = strdup(opened->openedName);
        else if (font) {
            CompatFontFace face = faceFromTtf(font);
            name = getFontXLFDName(&face);
        } else
            name = NULL;
        if (name) {
            *value_return = (unsigned long) internalInternAtom(name);
            free(name);
            res = True;
        } else {
            CompatFont *resource = GET_FONT_RESOURCE(font_struct->fid);
            if (resource && resource->useFixedBitmap && resource->name) {
                *value_return =
                    (unsigned long) internalInternAtom(resource->name);
                res = True;
            }
        }
        break;
    }
    default:
        LOG("%s: Got unknown atom %lu!\n", __func__, atom);
    }
    // Can't provide values for XA_UNDERLINE_POSITION and XA_UNDERLINE_THICKNESS
    return res;
}

#ifdef __EMSCRIPTEN__
int x11compat_wasm_fixed_font_property_selftest(void)
{
    Font font = ALLOC_XID();
    if (font == None)
        return 1;

    CompatFont *resource = calloc(1, sizeof(*resource));
    if (!resource) {
        FREE_XID(font);
        return 1;
    }
    resource->name = strdup("fixed");
    if (!resource->name) {
        free(resource);
        FREE_XID(font);
        return 1;
    }
    resource->useFixedBitmap = True;
    SET_XID_TYPE(font, FONT);
    SET_XID_VALUE(font, resource);

    XFontStruct fontStruct = {.fid = font};
    unsigned long value = None;
    Bool ok = XGetFontProperty(&fontStruct, XA_FONT, &value);
    const char *name = ok ? getAtomName(NULL, (Atom) value) : NULL;
    int failed = !name || strcmp(name, "fixed") != 0;

    free(resource->name);
    free(resource);
    FREE_XID(font);
    return failed;
}
#endif

short compatFontClampMetric(long value)
{
    if (value > SHRT_MAX)
        return SHRT_MAX;
    if (value < SHRT_MIN)
        return SHRT_MIN;
    return (short) value;
}

static Bool fillXCharStruct(TTF_Font *font,
                            unsigned int character,
                            XCharStruct *charStruct)
{
    int minX, maxX, minY, maxY, advance;
    if (character > 0xffff ||
        TTF_GlyphMetrics(font, (Uint16) character, &minX, &maxX, &minY, &maxY,
                         &advance) == -1) {
        LOG("Failed to determine metrics for character '%u': %s\n", character,
            TTF_GetError());
        return False;
    }
    memset(charStruct, 0, sizeof(*charStruct));
    charStruct->lbearing = compatFontClampMetric(minX);
    charStruct->width = compatFontClampMetric(advance);
    charStruct->rbearing = compatFontClampMetric(maxX);
    charStruct->ascent = compatFontClampMetric(maxY);
    charStruct->descent = compatFontClampMetric(-(long) minY);
    return True;
}

static void updateBounds(XFontStruct *fontStruct, XCharStruct *charStruct)
{
    if (charStruct->lbearing < fontStruct->min_bounds.lbearing)
        fontStruct->min_bounds.lbearing = charStruct->lbearing;
    if (charStruct->rbearing < fontStruct->min_bounds.rbearing)
        fontStruct->min_bounds.rbearing = charStruct->rbearing;
    if (charStruct->width < fontStruct->min_bounds.width)
        fontStruct->min_bounds.width = charStruct->width;
    if (charStruct->ascent < fontStruct->min_bounds.ascent)
        fontStruct->min_bounds.ascent = charStruct->ascent;
    if (charStruct->descent < fontStruct->min_bounds.descent)
        fontStruct->min_bounds.descent = charStruct->descent;

    if (charStruct->lbearing > fontStruct->max_bounds.lbearing)
        fontStruct->max_bounds.lbearing = charStruct->lbearing;
    if (charStruct->rbearing > fontStruct->max_bounds.rbearing)
        fontStruct->max_bounds.rbearing = charStruct->rbearing;
    if (charStruct->width > fontStruct->max_bounds.width)
        fontStruct->max_bounds.width = charStruct->width;
    if (charStruct->ascent > fontStruct->max_bounds.ascent)
        fontStruct->max_bounds.ascent = charStruct->ascent;
    if (charStruct->descent > fontStruct->max_bounds.descent)
        fontStruct->max_bounds.descent = charStruct->descent;
}

static short fallbackPrintableWidth(const XFontStruct *fontStruct)
{
    if (fontStruct->per_char && 'n' >= fontStruct->min_char_or_byte2 &&
        'n' <= fontStruct->max_char_or_byte2) {
        short nWidth =
            fontStruct->per_char['n' - fontStruct->min_char_or_byte2].width;
        if (nWidth > 0)
            return nWidth;
    }
    if (fontStruct->max_bounds.width > 0)
        return fontStruct->max_bounds.width;
    if (fontStruct->min_bounds.width > 0)
        return fontStruct->min_bounds.width;
    short halfHeight = (short) ((fontStruct->ascent + fontStruct->descent) / 2);
    return halfHeight > 0 ? halfHeight : 1;
}

static void normalizePrintableAsciiWidths(XFontStruct *fontStruct)
{
    short fallback = fallbackPrintableWidth(fontStruct);
    if (fontStruct->per_char) {
        for (unsigned int ch = ' '; ch <= '~'; ch++) {
            if (ch < fontStruct->min_char_or_byte2 ||
                ch > fontStruct->max_char_or_byte2) {
                continue;
            }
            XCharStruct *charStruct =
                &fontStruct->per_char[ch - fontStruct->min_char_or_byte2];
            if (charStruct->width <= 0) {
                charStruct->width = fallback;
                if (charStruct->rbearing <= charStruct->lbearing)
                    charStruct->rbearing = fallback;
                updateBounds(fontStruct, charStruct);
            }
        }
    } else if (fontStruct->min_bounds.width <= 0) {
        fontStruct->min_bounds.width = fallback;
        fontStruct->max_bounds.width = fallback;
        fontStruct->min_bounds.rbearing = fallback;
        fontStruct->max_bounds.rbearing = fallback;
    }
}

static Bool fillFontStructFromTTF(Display *display,
                                  Font fontId,
                                  TTF_Font *font,
                                  XFontStruct *fontStruct)
{
    memset(fontStruct, 0, sizeof(*fontStruct));
    fontStruct->fid = fontId;
    fontStruct->direction = FontLeftToRight;
    fontStruct->min_char_or_byte2 = 0;
    fontStruct->max_char_or_byte2 = 255;
    fontStruct->min_byte1 = 0;
    fontStruct->max_byte1 = 0;
    fontStruct->all_chars_exist = False;
    fontStruct->default_char = '?';
    fontStruct->ascent = TTF_FontAscent(font);
    fontStruct->descent = abs(TTF_FontDescent(font));

    Bool monospace = TTF_FontFaceIsFixedWidth(font);
    XCharStruct firstChar;
    Bool foundChar = False;
    for (unsigned int i = fontStruct->min_char_or_byte2;
         i <= fontStruct->max_char_or_byte2; i++) {
        if (TTF_GlyphIsProvided(font, (Uint16) i) &&
            fillXCharStruct(font, i, &firstChar)) {
            fontStruct->min_bounds = firstChar;
            fontStruct->max_bounds = firstChar;
            foundChar = True;
            break;
        }
    }

    if (!foundChar) {
        short fallback =
            (short) ((fontStruct->ascent + fontStruct->descent) / 2);
        if (fallback <= 0)
            fallback = 1;
        fontStruct->min_bounds.width = fallback;
        fontStruct->min_bounds.lbearing = 0;
        fontStruct->min_bounds.rbearing = fallback;
        fontStruct->min_bounds.ascent = fontStruct->ascent;
        fontStruct->min_bounds.descent = fontStruct->descent;
        fontStruct->max_bounds = fontStruct->min_bounds;
        return True;
    }

    if (!monospace) {
        size_t charCount =
            fontStruct->max_char_or_byte2 - fontStruct->min_char_or_byte2 + 1;
        fontStruct->per_char = calloc(charCount, sizeof(XCharStruct));
        if (!fontStruct->per_char) {
            handleOutOfMemory(0, display, 0, 0);
            return False;
        }
    }

    Bool allCharsExist = True;
    for (unsigned int i = fontStruct->min_char_or_byte2;
         i <= fontStruct->max_char_or_byte2; i++) {
        XCharStruct charStruct;
        if (!TTF_GlyphIsProvided(font, (Uint16) i) ||
            !fillXCharStruct(font, i, &charStruct)) {
            allCharsExist = False;
            continue;
        }
        if (fontStruct->per_char) {
            fontStruct->per_char[i - fontStruct->min_char_or_byte2] =
                charStruct;
        }
        updateBounds(fontStruct, &charStruct);
    }
    normalizePrintableAsciiWidths(fontStruct);
    fontStruct->all_chars_exist = allCharsExist;
    return True;
}

static void applyCoreFontMetrics(XFontStruct *fontStruct,
                                 short ascent,
                                 short descent,
                                 short width)
{
    fontStruct->ascent = ascent;
    fontStruct->descent = descent;
    if (width > 0) {
        free(fontStruct->per_char);
        fontStruct->per_char = NULL;
        fontStruct->min_bounds.width = width;
        fontStruct->min_bounds.lbearing = 0;
        fontStruct->min_bounds.rbearing = width;
        fontStruct->max_bounds.width = width;
        fontStruct->max_bounds.lbearing = 0;
        fontStruct->max_bounds.rbearing = width;
    }
    fontStruct->min_bounds.ascent = ascent;
    fontStruct->min_bounds.descent = descent;
    fontStruct->max_bounds.ascent = ascent;
    fontStruct->max_bounds.descent = descent;
}

char **XListFontsWithInfo(Display *display,
                          _Xconst char *pattern,
                          int maxnames,
                          int *actual_count_return,
                          XFontStruct **info_return)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XListFontsWithInfo.html
    SET_X_SERVER_REQUEST(display, X_ListFontsWithInfo);
    if (actual_count_return)
        *actual_count_return = 0;
    if (info_return)
        *info_return = NULL;
    if (!actual_count_return || !info_return)
        return NULL;

    char **names = XListFonts(display, pattern, maxnames, actual_count_return);
    if (!names || *actual_count_return == 0)
        return names;

    XFontStruct *infos =
        calloc((size_t) *actual_count_return, sizeof(XFontStruct));
    if (!infos) {
        XFreeFontNames(names);
        *actual_count_return = 0;
        handleOutOfMemory(0, display, 0, 0);
        return NULL;
    }

    for (int i = 0; i < *actual_count_return; i++) {
        pthread_mutex_lock(&fontIndexLock);
        FontCacheEntry *entry = findFontCacheEntryByName(names[i]);
        TTF_Font *font =
            entry ? xc_TTF_OpenFontIndex(
                        entry->face.filePath,
                        hiDpiScaledPixelSize(requestedFontSize(names[i])),
                        entry->face.index)
                  : NULL;
        pthread_mutex_unlock(&fontIndexLock);
        if (!font)
            continue;
        fillFontStructFromTTF(display, None, font, &infos[i]);
        short ascent;
        short descent;
        short width;
        if (coreFontMetricsForName(names[i], &ascent, &descent, &width))
            applyCoreFontMetrics(&infos[i], ascent, descent, width);
        TTF_CloseFont(font);
    }

    *info_return = infos;
    return names;
}

XFontStruct *XLoadQueryFont(Display *display, _Xconst char *name)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XLoadQueryFont.html
#ifdef __EMSCRIPTEN__

    /* A fixed-bitmap alias has no TTF cache entry in a freetype-free build, so
     * the cache preflight below would miss it even though XLoadFont builds it
     * from the embedded bitmap. Route straight to the load+query path so
     * XLoadQueryFont("fixed") works there too.
     */
    if (usesFixedFallbackFont(name)) {
        Font fontId = XLoadFont(display, name);
        if (fontId == None)
            return NULL;
        XFontStruct *fontStruct = XQueryFont(display, fontId);
        if (!fontStruct)
            compatFontClose(display, fontId);
        return fontStruct;
    }
#endif
    pthread_mutex_lock(&fontIndexLock);
    FontCacheEntry *cacheEntry = findFontCacheEntryByName(name);
    Bool cacheHit = cacheEntry != NULL;
    if (cacheHit) {
        LOG("XLoadQueryFont HIT: req='%s' -> XLF='%s' file='%s'\n", name,
            cacheEntry->XLFName, cacheEntry->face.filePath);
    } else {
        LOG("XLoadQueryFont MISS: %s\n", name ? name : "(null)");
    }
    pthread_mutex_unlock(&fontIndexLock);
    if (!cacheHit)
        return NULL;

    Font fontId = XLoadFont(display, name);
    if (fontId == None)
        return NULL;
    XFontStruct *fontStruct = XQueryFont(display, fontId);
    if (!fontStruct)
        compatFontClose(display, fontId);
    return fontStruct;
}

/* Counts successful XFontStruct allocations so tests can prove the text-item
 * draw paths query a font once per run, not once per item.
 */
static size_t fontQueryCount = 0;

size_t compatFontQueryCount(void)
{
    return fontQueryCount;
}

/* Build an XFontStruct for a fixed-bitmap alias that has no TTF face (the wasm
 * freetype-free path). The embedded 6x13 bitmap is monospace and covers the
 * Latin-1 range, so the struct is the core-metric fixed cell with per_char left
 * NULL, mirroring what applyCoreFontMetrics produces for a TTF fixed font.
 */
static void fillFontStructFixedBitmap(XFontStruct *fontStruct,
                                      Font fontId,
                                      const CompatFont *resource)
{
    fontStruct->fid = fontId;
    fontStruct->direction = FontLeftToRight;

    /* The embedded bitmap covers 0..127 only (FIXED_BITMAP_CHAR_COUNT);
     * advertise exactly that so all_chars_exist is truthful and a client does
     * not expect a high-bit glyph the renderer would refuse. Native fixed fonts
     * keep a TTF face and their own 0..255 range, so this is a wasm-only shape.
     */
    fontStruct->min_char_or_byte2 = 0;
    fontStruct->max_char_or_byte2 = FIXED_BITMAP_CHAR_COUNT - 1;
    fontStruct->min_byte1 = 0;
    fontStruct->max_byte1 = 0;
    fontStruct->all_chars_exist = True;
    fontStruct->default_char = '?';
    applyCoreFontMetrics(fontStruct, resource->coreAscent,
                         resource->coreDescent, resource->coreWidth);
}

static XFontStruct *queryFontStruct(Display *display,
                                    XID fontId,
                                    Bool requireClientUsable)
{
    TYPE_CHECK(fontId, FONT, display, NULL);
    if (requireClientUsable && !compatFontIsClientUsable(fontId)) {
        handleError(0, display, fontId, 0, BadFont, 0);
        return NULL;
    }

    /* Report metrics for the face at the current scale: if the window moved to
     * a differently scaled monitor since load, rebuild before measuring so the
     * XFontStruct the client caches matches what will actually be drawn.
     */
    compatFontSyncScale(fontId, GET_FONT_RESOURCE(fontId));
    TTF_Font *font = GET_FONT(fontId);
    if (!font) {
        /* A fixed-bitmap alias has no TTF face; report the embedded 6x13
         * metrics instead of BadFont so XLoadQueryFont("fixed") works without
         * freetype.
         */
        CompatFont *resource = GET_FONT_RESOURCE(fontId);
        if (resource && resource->useFixedBitmap && resource->hasCoreMetrics) {
            XFontStruct *fontStruct = calloc(1, sizeof(XFontStruct));
            if (!fontStruct) {
                handleOutOfMemory(0, display, 0, 0);
                return NULL;
            }
            fillFontStructFixedBitmap(fontStruct, fontId, resource);
            fontQueryCount++;
            return fontStruct;
        }
        handleError(0, display, fontId, 0, BadFont, 0);
        return NULL;
    }
    XFontStruct *fontStruct = calloc(1, sizeof(XFontStruct));
    if (!fontStruct) {
        handleOutOfMemory(0, display, 0, 0);
        return NULL;
    }
    if (!fillFontStructFromTTF(display, fontId, font, fontStruct)) {
        freeFontStruct(fontStruct);
        return NULL;
    }
    CompatFont *resource = GET_FONT_RESOURCE(fontId);
    if (resource && resource->hasCoreMetrics) {
        applyCoreFontMetrics(fontStruct, resource->coreAscent,
                             resource->coreDescent, resource->coreWidth);
    }
    fontQueryCount++;
    return fontStruct;
}

XFontStruct *XQueryFont(Display *display, XID fontId)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XQueryFont.html
    SET_X_SERVER_REQUEST(display, X_QueryFont);
    return queryFontStruct(display, fontId, True);
}

XFontStruct *compatFontQueryRetained(Display *display, Font fontXid)
{
    return queryFontStruct(display, fontXid, False);
}

/* XDrawString and friends take a length-bounded buffer that may or may not be
 * NUL-terminated. Downstream SDL_ttf calls expect a C string, so decodeString
 * copies "count" bytes into a fresh allocation and NUL-terminates. The payload
 * is rendered as-is: real Xlib treats every byte as a glyph index into the
 * font, so escape interpretation (\n, \xHH, ...) would silently mangle
 * legitimate Latin-1/file-path input.
 */
static char *decodeString(const char *string, int count)
{
    if (!string || count < 0)
        return NULL;
    char *text = malloc((size_t) count + 1);
    if (!text)
        return NULL;
    if (count > 0)
        memcpy(text, string, (size_t) count);
    text[count] = '\0';
    return text;
}

int compatFontTextWidth(XFontStruct *font_struct,
                        const char *string,
                        size_t byteLength,
                        size_t fixedCharCount)
{
    if (!font_struct || !string)
        return 0;
    if (font_struct->fid != None && IS_TYPE(font_struct->fid, FONT)) {
        CompatFont *fontResource = GET_FONT_RESOURCE(font_struct->fid);
        compatFontSyncScale(font_struct->fid, fontResource);
        if (fontResource && fontResource->hasCoreMetrics)
            applyCoreFontMetrics(font_struct, fontResource->coreAscent,
                                 fontResource->coreDescent,
                                 fontResource->coreWidth);
        else if (fontResource && fontResource->ttf) {
            /* Non-core face: refresh the scalar metrics captured at face open
             * so a scale change is reflected here, with no per-call TTF lookup.
             * ascent/descent apply to every face (variable-width included) so a
             * proportional font's line height tracks the new scale; the fixed-
             * width bounds are only meaningful for a fixed-width face and drive
             * the fast path below. per_char is deliberately not rebuilt here
             * (it is a variable array whose reflow belongs to XQueryFont, not
             * the measurement path); a client wanting fresh per-glyph widths
             * after a scale change re-queries, and XTextWidth itself already
             * measures the rebuilt face directly, so its result is
             * current-scale correct.
             */
            font_struct->ascent = fontResource->ttfAscent;
            font_struct->descent = fontResource->ttfDescent;
            if (fontResource->ttfFixedMetricsValid && !font_struct->per_char) {
                /* Refresh only the fixed advance so the fast path below
                 * reflects the current scale. Do not copy the whole 'n'
                 * XCharStruct into max_bounds: 'n' has no descender, so clients
                 * that size text rows or clear rectangles from
                 * max_bounds.descent would clip real descenders. The aggregate
                 * bounds stay as XLoadQueryFont measured them.
                 */
                font_struct->min_bounds.width =
                    fontResource->ttfFixedChar.width;
                font_struct->max_bounds.width =
                    fontResource->ttfFixedChar.width;
            }
        }
    }
    if (!font_struct->per_char &&
        font_struct->min_bounds.width == font_struct->max_bounds.width) {
        /* Promote to 64-bit so a wide font times a long string can't wrap the
         * int return; clamp at INT_MAX on overflow.
         */
        int64_t product =
            (int64_t) font_struct->max_bounds.width * (int64_t) fixedCharCount;
        return product > INT_MAX ? INT_MAX : (int) product;
    }
    int width, height;

    /* A font id can resolve to a NULL face (for example after the client closed
     * and reopened its display, retiring the old font table, as Motif fileview
     * does after its language dialog). SDL_ttf dereferences the font pointer,
     * so a NULL here must not reach TTF_SizeUTF8. Fall back to the fixed-width
     * estimate, matching how real Xlib keeps measuring with a default font
     * rather than crashing the client.
     */
    TTF_Font *ttfFont = GET_FONT(font_struct->fid);
    if (!ttfFont || TTF_SizeUTF8(ttfFont, string, &width, &height) != 0) {
        if (ttfFont)
            LOG("Failed to calculate the text width in XTextWidth[16]: %s! "
                "Returning max width of font.\n",
                TTF_GetError());
        int64_t product = (int64_t) font_struct->max_bounds.rbearing *
                          (int64_t) fixedCharCount;
        return product > INT_MAX ? INT_MAX : (int) product;
    }
    if (strlen(string) != byteLength) {
        int64_t product = (int64_t) font_struct->max_bounds.rbearing *
                          (int64_t) fixedCharCount;
        return product > INT_MAX ? INT_MAX : (int) product;
    }
    return width;
}

static int getTextWidth(XFontStruct *font_struct, const char *string)
{
    if (!string)
        return 0;
    size_t length = strlen(string);
    return compatFontTextWidth(font_struct, string, length, length);
}

static size_t utf8LengthForCodepoint(unsigned int codepoint)
{
    if (codepoint <= 0x7f)
        return 1;
    if (codepoint <= 0x7ff)
        return 2;
    return 3;
}

static char *decodeChar2bString(const XChar2b *string,
                                int count,
                                size_t *length)
{
    /* Reject negative counts and bound the buffer so the worst-case 3 bytes per
     * codepoint plus the NUL cannot wrap size_t on 32-bit.
     */
    if (!string || count < 0)
        return NULL;
    if ((size_t) count > (SIZE_MAX - 1) / 3)
        return NULL;
    size_t bytes = 0;
    for (int i = 0; i < count; i++) {
        unsigned int codepoint =
            ((unsigned int) string[i].byte1 << 8) | string[i].byte2;
        bytes += utf8LengthForCodepoint(codepoint);
    }
    char *text = malloc(bytes + 1);
    if (!text)
        return NULL;
    char *out = text;
    for (int i = 0; i < count; i++) {
        unsigned int codepoint =
            ((unsigned int) string[i].byte1 << 8) | string[i].byte2;
        if (codepoint <= 0x7f) {
            *out++ = (char) codepoint;
        } else if (codepoint <= 0x7ff) {
            *out++ = (char) (0xc0 | (codepoint >> 6));
            *out++ = (char) (0x80 | (codepoint & 0x3f));
        } else {
            *out++ = (char) (0xe0 | (codepoint >> 12));
            *out++ = (char) (0x80 | ((codepoint >> 6) & 0x3f));
            *out++ = (char) (0x80 | (codepoint & 0x3f));
        }
    }
    *out = '\0';
    if (length)
        *length = bytes;
    return text;
}

static char *makeMissingGlyphFallbackText(int count)
{
    if (count < 0)
        return NULL;
    char *text = malloc((size_t) count + 1);
    if (!text)
        return NULL;
    for (int i = 0; i < count; i++)
        text[i] = '?';
    text[count] = '\0';
    return text;
}

int XTextWidth16(XFontStruct *font_struct, _Xconst XChar2b *string, int count)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XTextWidth16.html
    size_t length;
    char *text = decodeChar2bString(string, count, &length);
    if (!text) {
        LOG("Out of memory: Failed to allocate memory in %s! "
            "Returning max width of font.\n",
            __func__);
        return font_struct->max_bounds.rbearing * count;
    }
    int width = compatFontTextWidth(font_struct, text, length,
                                    count > 0 ? (size_t) count : 0);
    free(text);
    return width;
}

int XTextWidth(XFontStruct *font_struct, _Xconst char *string, int count)
{
    // https://tronche.com/gui/x/xlib/graphics/font-metrics/XTextWidth.html
    char *text = decodeString(string, count);
    if (!text) {
        LOG("Out of memory: Failed to allocate memory in XTextWidth! "
            "Returning max width of font.\n");
        return font_struct->max_bounds.rbearing * count;
    }
    int width =
        compatFontTextWidth(font_struct, text, count > 0 ? (size_t) count : 0,
                            count > 0 ? (size_t) count : 0);
    free(text);
    return width;
}

/* Text-render cache. Motif's expose-driven repaints hit XDrawString with
 * identical (font, string, color) tuples per label/menu/button on every frame;
 * round-tripping through TTF_RenderUTF8_Blended + SDL_CreateTextureFromSurface
 * per call costs milliseconds and shows up as visible jitter in
 * panner/file-manager demos. The cache memoizes the GPU texture per (font,
 * foreground, renderer, string, character count), with LRU eviction so memory
 * stays bounded. Entries are invalidated when their renderer is destroyed (see
 * destroyWindow paths).
 */
#define TEXT_CACHE_CAPACITY 128
#define TEXT_CACHE_MAX_STRLEN 256

typedef struct {
    Font fontXid;
    Uint32 foreground;
    SDL_Renderer *renderer;
    char *string;
    size_t charCount; /* sets the width in a fixed cell */
    SDL_Texture *texture;
    int width;
    int height;
    int ascent;
    Uint64 lastUsed;
    Bool inUse;
} TextCacheEntry;

static TextCacheEntry textCache[TEXT_CACHE_CAPACITY];
static Uint64 textCacheClock = 0;

/* The cache is shared global state, but renderText, the invalidate*ForRenderer
 * / *ForFont helpers, and freeTextCache can be called from multiple X Display
 * threads concurrently. Without a lock a concurrent LRU eviction could free a
 * texture while another thread is mid-SDL_RenderCopy on it; the in-use flag
 * could also tear when two threads race to claim the same empty slot. A single
 * mutex covering every entry into the cache is coarse but matches the cost of a
 * 128-slot linear walk and keeps the eviction lifecycle simple.
 *
 * Held during SDL_RenderCopy as well, so cache evictions cannot free a texture
 * out from under an in-flight draw.
 */
static SDL_mutex *textCacheMutex = NULL;
static SDL_SpinLock textCacheMutexInitLock = 0;

static SDL_mutex *textCacheEnsureMutex(void)
{
    if (!textCacheMutex) {
        SDL_AtomicLock(&textCacheMutexInitLock);
        if (!textCacheMutex)
            textCacheMutex = SDL_CreateMutex();
        SDL_AtomicUnlock(&textCacheMutexInitLock);
    }
    return textCacheMutex;
}

static void textCacheLock(void)
{
    SDL_mutex *m = textCacheEnsureMutex();
    if (m)
        SDL_LockMutex(m);
}

static void textCacheUnlock(void)
{
    if (textCacheMutex)
        SDL_UnlockMutex(textCacheMutex);
}

static void textCacheEvictEntry(TextCacheEntry *entry)
{
    if (entry->texture) {
        SDL_DestroyTexture(entry->texture);
        entry->texture = NULL;
    }
    free(entry->string);
    entry->string = NULL;
    entry->inUse = False;
}

void invalidateTextCacheForRenderer(SDL_Renderer *renderer)
{
    if (!renderer)
        return;
    textCacheLock();
    for (int i = 0; i < TEXT_CACHE_CAPACITY; i++) {
        if (textCache[i].inUse && textCache[i].renderer == renderer)
            textCacheEvictEntry(&textCache[i]);
    }
    textCacheUnlock();
}

void invalidateTextCacheForFont(Font fontXid)
{
    if (fontXid == None)
        return;
    textCacheLock();
    for (int i = 0; i < TEXT_CACHE_CAPACITY; i++) {
        if (textCache[i].inUse && textCache[i].fontXid == fontXid)
            textCacheEvictEntry(&textCache[i]);
    }
    textCacheUnlock();
}

void freeTextCache(void)
{
    textCacheLock();
    for (int i = 0; i < TEXT_CACHE_CAPACITY; i++) {
        if (textCache[i].inUse)
            textCacheEvictEntry(&textCache[i]);
    }
    textCacheUnlock();
}

static TextCacheEntry *textCacheLookup(Font fontXid,
                                       Uint32 foreground,
                                       SDL_Renderer *renderer,
                                       const char *string,
                                       size_t charCount)
{
    for (int i = 0; i < TEXT_CACHE_CAPACITY; i++) {
        TextCacheEntry *e = &textCache[i];
        if (!e->inUse)
            continue;
        if (e->fontXid != fontXid || e->foreground != foreground ||
            e->renderer != renderer || e->charCount != charCount)
            continue;
        if (e->string && !strcmp(e->string, string)) {
            e->lastUsed = ++textCacheClock;
            return e;
        }
    }
    return NULL;
}

static TextCacheEntry *textCacheReserveSlot(void)
{
    /* Prefer an empty slot. Otherwise evict the LRU entry. */
    TextCacheEntry *victim = NULL;
    Uint64 victimAge = UINT64_MAX;
    for (int i = 0; i < TEXT_CACHE_CAPACITY; i++) {
        TextCacheEntry *e = &textCache[i];
        if (!e->inUse)
            return e;
        if (e->lastUsed < victimAge) {
            victimAge = e->lastUsed;
            victim = e;
        }
    }
    if (victim)
        textCacheEvictEntry(victim);
    return victim;
}

static Bool fixedBitmapCanRenderText(const char *string, size_t length)
{
    /* Length-counted: a 16-bit request with a {0,0} XChar2b decodes to a NUL
     * byte mid-buffer that must still render as glyph 0, not end the scan.
     */
    const unsigned char *bytes = (const unsigned char *) string;
    for (size_t i = 0; i < length; i++) {
        if (bytes[i] >= FIXED_BITMAP_CHAR_COUNT)
            return False;
    }
    return True;
}

static Bool renderFixedBitmapText(Drawable drawable,
                                  SDL_Renderer *renderer,
                                  GC gc,
                                  int x,
                                  int y,
                                  const char *string,
                                  size_t length,
                                  GraphicContext *paint,
                                  SDL_Rect *drawnBounds)
{
    if (!loadFixedBitmapFont() || !fixedBitmapCanRenderText(string, length))
        return False;

    /* When realizeTopLevelWindow promotes a window to physical pixels the core
     * metrics reported for the fixed aliases are HiDPI-scaled, so the embedded
     * 6x13 cell must be drawn at the same integer factor or the glyphs shrink
     * and drift out of the advance grid clients measured. Nearest-integer scale
     * keeps each source pixel a crisp square block. A no-op at 1x. The metrics
     * reported by coreFontMetricsForName use this same factor via
     * fixedBitmapScaledMetric, so measured advance == painted cell width.
     */
    const int scale = fixedBitmapHiDpiScale();
    const int cellW = FIXED_BITMAP_WIDTH * scale;
    const int cellH = FIXED_BITMAP_HEIGHT * scale;
    const int ascent = FIXED_BITMAP_ASCENT * scale;

    /* Cap so (int)(len * cellW) cannot overflow SDL_Rect's int width.
     * Pathological inputs would otherwise wrap negative and either skip
     * clipping or paint outside the intended damage area.
     */
    size_t len = length;
    if (len > (size_t) (INT_MAX / cellW))
        len = (size_t) (INT_MAX / cellW);
    SDL_Rect bounds = {x, y - ascent, (int) (len * cellW), cellH};
    if (drawnBounds)
        *drawnBounds = bounds;
    ShapeGuard sg;
    shapeGuardBegin(&sg, drawable, renderer, &bounds);

    Bool ok = True;
    SDL_Rect rects[512];
    int rectCount = 0;
    for (size_t i = 0; i < len && ok; i++) {
        const unsigned char ch = (unsigned char) string[i];
        int charX = x + (int) i * cellW;
        for (int row = 0; row < FIXED_BITMAP_HEIGHT && ok; row++) {
            unsigned char bits = fixedBitmapFont.rows[ch][row];

            /* Pack consecutive set bits on this row into a single rect. Each
             * source pixel spans scale x scale.
             */
            int col = 0;
            while (col < FIXED_BITMAP_WIDTH && ok) {
                if (!(bits & (0x80 >> col))) {
                    col++;
                    continue;
                }
                int runStart = col;
                do {
                    col++;
                } while (col < FIXED_BITMAP_WIDTH && (bits & (0x80 >> col)));
                rects[rectCount++] = (SDL_Rect) {
                    charX + runStart * scale, bounds.y + row * scale,
                    (col - runStart) * scale, scale};
                if (rectCount == (int) ARRAY_LENGTH(rects)) {
                    ok = fillRectsWithContext(renderer, gc, drawable, rects,
                                              rectCount, paint);
                    rectCount = 0;
                }
            }
        }
    }
    if (ok && rectCount)
        ok = fillRectsWithContext(renderer, gc, drawable, rects, rectCount,
                                  paint);
    shapeGuardEnd(&sg);
    return ok;
}

static Bool renderFixedBitmapTextAndInvalidate(Drawable drawable,
                                               SDL_Renderer *renderer,
                                               GC gc,
                                               int x,
                                               int y,
                                               const char *string,
                                               size_t length,
                                               GraphicContext *paint,
                                               SDL_Rect *drawnBounds)
{
    SDL_Rect bounds;
    SDL_Rect *boundsOut = drawnBounds ? drawnBounds : &bounds;
    if (!renderFixedBitmapText(drawable, renderer, gc, x, y, string, length,
                               paint, boundsOut))
        return False;
    invalidateTextStampsForDrawableRect(drawable, boundsOut);
    return True;
}

/* Returns True if the cache took ownership of "texture". False if the caller is
 * responsible for destroying it (e.g., string too long or out-of-memory key
 * allocation).
 */
static Bool textCacheInsert(Font fontXid,
                            Uint32 foreground,
                            SDL_Renderer *renderer,
                            const char *string,
                            size_t charCount,
                            SDL_Texture *texture,
                            int width,
                            int height,
                            int ascent)
{
    if (!string || strlen(string) > TEXT_CACHE_MAX_STRLEN || !texture)
        return False;
    TextCacheEntry *e = textCacheReserveSlot();
    if (!e)
        return False;
    e->fontXid = fontXid;
    e->foreground = foreground;
    e->renderer = renderer;
    e->string = strdup(string);
    if (!e->string) {
        e->inUse = False;
        return False;
    }
    e->charCount = charCount;
    e->texture = texture;
    e->width = width;
    e->height = height;
    e->ascent = ascent;
    e->lastUsed = ++textCacheClock;
    e->inUse = True;
    return True;
}

/* Stretch a blended glyph surface so its densest pixel is fully opaque while
 * preserving the relative anti-aliasing gradient. FreeType/SDL_ttf builds
 * differ in how much coverage a small glyph reaches: some never produce a fully
 * covered pixel, so opaque text composites to gray instead of its intended
 * color. Normalizing the peak to 255 keeps the core solid (opaque black stays
 * black) without flattening the anti-aliased edges. A no-op when the peak is
 * already 0 or 255.
 */
static void normalizeGlyphAlpha(SDL_Surface *surface)
{
    if (!surface || XC_SURFACE_BYTESPERPIXEL(surface) != 4)
        return;
    XcPixelFormat fmt = XC_SURFACE_FORMAT(surface);
    if (SDL_MUSTLOCK(surface) && SDL_LockSurface(surface) != 0)
        return;
    Uint8 peak = 0;
    for (int yy = 0; yy < surface->h; yy++) {
        Uint32 *row =
            (Uint32 *) ((Uint8 *) surface->pixels + yy * surface->pitch);
        for (int xx = 0; xx < surface->w; xx++) {
            Uint8 r, g, b, a;
            SDL_GetRGBA(row[xx], fmt, &r, &g, &b, &a);
            if (a > peak)
                peak = a;
        }
    }

    /* peak == 0 (blank) or 255 (already opaque somewhere) needs no rescale.
     * Otherwise a <= peak guarantees a * 255 / peak stays within 255.
     */
    if (peak != 0 && peak != 255) {
        for (int yy = 0; yy < surface->h; yy++) {
            Uint32 *row =
                (Uint32 *) ((Uint8 *) surface->pixels + yy * surface->pitch);
            for (int xx = 0; xx < surface->w; xx++) {
                Uint8 r, g, b, a;
                SDL_GetRGBA(row[xx], fmt, &r, &g, &b, &a);
                Uint8 scaled = (Uint8) ((unsigned) a * 255u / peak);
                row[xx] = SDL_MapRGBA(fmt, r, g, b, scaled);
            }
        }
    }
    if (SDL_MUSTLOCK(surface))
        SDL_UnlockSurface(surface);
}

/* Glyph coverage from which a pixel counts as ink when text cannot be blended.
 * Below one half so a one-pixel stem split over two columns survives.
 */
#define TEXT_INK_THRESHOLD 96

Bool drawTextMask(SDL_Renderer *renderer,
                  GC gc,
                  Drawable drawable,
                  SDL_Surface *glyphs,
                  const SDL_Rect *dest,
                  GraphicContext *paint)
{
    if (dest->w <= 0 || dest->h <= 0 || XC_SURFACE_BYTESPERPIXEL(glyphs) != 4)
        return True;
    normalizeGlyphAlpha(glyphs);
    int columns = dest->w, rows = dest->h;
    size_t capacity = 256, count = 0;
    SDL_Rect *runs = malloc(capacity * sizeof(*runs));
    Bool ok = runs != NULL;
    for (int row = 0; ok && row < rows; row++) {
        int y1 = (int) ((int64_t) row * glyphs->h / rows);
        int y2 = (int) (((int64_t) row + 1) * glyphs->h / rows);
        if (y2 <= y1)
            y2 = y1 + 1;
        Bool open = False;
        for (int column = 0; ok && column < columns; column++) {
            int x1 = (int) ((int64_t) column * glyphs->w / columns);
            int x2 = (int) (((int64_t) column + 1) * glyphs->w / columns);
            if (x2 <= x1)
                x2 = x1 + 1;
            uint64_t sum = 0;
            for (int y = y1; y < y2; y++)
                for (int x = x1; x < x2; x++) {
                    Uint8 r, g, b, a;
                    SDL_GetRGBA(getPixel(glyphs, (unsigned) x, (unsigned) y),
                                XC_SURFACE_FORMAT(glyphs), &r, &g, &b, &a);
                    sum += a;
                }
            Bool ink =
                sum >= (uint64_t) TEXT_INK_THRESHOLD * (y2 - y1) * (x2 - x1);
            if (ink && open) {
                runs[count - 1].w++;
            } else if (ink) {
                if (count == capacity) {
                    SDL_Rect *grown =
                        realloc(runs, 2 * capacity * sizeof(*runs));
                    if (!grown) {
                        ok = False;
                        break;
                    }
                    runs = grown;
                    capacity *= 2;
                }
                runs[count++] =
                    (SDL_Rect) {dest->x + column, dest->y + row, 1, 1};
            }
            open = ink;
        }
    }
    if (ok && count)
        ok = count <= INT_MAX && fillRectsWithContext(renderer, gc, drawable,
                                                      runs, (int) count, paint);
    free(runs);
    return ok;
}

/* Smooth text is blended, which only means something for an opaque plain copy
 * onto true-color storage. Anything else draws the glyph bitmap.
 */
static Bool textCanBlend(const GraphicContext *paint, Drawable drawable)
{
    return paint->fillStyle == FillSolid && gcIsPlainCopy(paint, drawable) &&
           drawableCanBlend(drawable) &&
           drawablePixel(drawable, paint->foreground) >> 24 == 0xff;
}

/* Where rendered text lands: the X11-visible character cells for a font with
 * core metrics, the rendered size otherwise.
 */
static SDL_Rect textDestRect(const CompatFont *font,
                             int x,
                             int y,
                             size_t charCount,
                             int width,
                             int height,
                             int ascent)
{
    if (!font || !font->hasCoreMetrics || font->coreWidth <= 0)
        return (SDL_Rect) {x, y - ascent, width, height};
    if (charCount > (size_t) (INT_MAX / font->coreWidth))
        charCount = (size_t) (INT_MAX / font->coreWidth);
    return (SDL_Rect) {x, y - font->coreAscent,
                       (int) charCount * font->coreWidth,
                       font->coreAscent + font->coreDescent};
}

/* Fit glyphs to their cell. Here rather than as SDL draws them, because a
 * scaled copy samples differently in each part a clip cuts it into. Replaces
 * the surface; returns NULL when out of memory.
 */
static SDL_Surface *scaleGlyphs(SDL_Surface *glyphs,
                                int width,
                                int height,
                                Bool nearest)
{
    if (glyphs->w == width && glyphs->h == height)
        return glyphs;
    SDL_Surface *scaled = SDL_CreateRGBSurfaceWithFormat(
        0, width, height, 32, SDL_PIXELFORMAT_ARGB8888);
    if (scaled) {
        SDL_SetSurfaceBlendMode(glyphs, SDL_BLENDMODE_NONE);
        int failed;
#if defined(LIBX11_COMPAT_SDL3)
        failed = xc_BlitScaledMode(
            glyphs, NULL, scaled, NULL,
            nearest ? XC_SCALEMODE_NEAREST : XC_SCALEMODE_LINEAR);
#elif SDL_VERSION_ATLEAST(2, 0, 16)
        failed = !nearest && compatSdlAtLeast(2, 0, 16)
                     ? SDL_SoftStretchLinear(glyphs, NULL, scaled, NULL)
                     : SDL_BlitScaled(glyphs, NULL, scaled, NULL);
#else
        (void) nearest;
        failed = SDL_BlitScaled(glyphs, NULL, scaled, NULL);
#endif
        if (failed) {
            SDL_FreeSurface(scaled);
            scaled = NULL;
        }
    }
    SDL_FreeSurface(glyphs);
    return scaled;
}

/* paint supplies the colors, fill style, function and plane mask; the GC only
 * its font and clip.
 */
static Bool renderText(Display *display,
                       Drawable drawable,
                       SDL_Renderer *renderer,
                       GC gc,
                       int x,
                       int y,
                       const char *string,
                       size_t length,
                       size_t fixedCharCount,
                       GraphicContext *paint,
                       SDL_Rect *drawnBounds)
{
    if (!string || length == 0)
        return True;
    LOG("Rendering text (length=%zu): '%s'\n", length, string);
    GraphicContext *gContext = GET_GC(gc);
    Bool blend = textCanBlend(paint, drawable);
    Uint32 foreground =
        blend ? drawablePixel(drawable, paint->foreground) : 0xffffffffu;
    SDL_Color color = {
        GET_RED_FROM_COLOR(foreground),
        GET_GREEN_FROM_COLOR(foreground),
        GET_BLUE_FROM_COLOR(foreground),
        0xff,
    };
    if (gContext->font == None) {
        /* Lazily match Xlib's default-GC behavior: a GC without an explicit
         * font still draws with the server's fixed font.
         */
        gContext->font = XLoadFont(display, "fixed");
        if (gContext->font == None)
            return False;
        if (!compatFontRetainForGC(gContext->font)) {
            compatFontClose(display, gContext->font);
            gContext->font = None;
            return False;
        }
    }
    CompatFont *fontResource = GET_FONT_RESOURCE(gContext->font);

    /* Rebuild the face first if the window has moved to a differently scaled
     * monitor since the font was opened, so the glyphs render at the new
     * monitor's physical size. Done before the cache lock below (the rebuild
     * takes that lock to evict stale textures).
     */
    compatFontSyncScale(gContext->font, fontResource);

    /* A font id with no loaded face (NULL ttf, for example after the client
     * closed and reopened its display) must not reach SDL_ttf: TTF_Render* and
     * TTF_FontAscent below dereference the font pointer. Prefer the
     * fixed-bitmap fallback; otherwise skip the draw rather than crash,
     * matching Xlib's tolerance of a missing font.
     */
    if (!GET_FONT(gContext->font)) {
        if (fontResource && fontResource->useFixedBitmap &&
            renderFixedBitmapTextAndInvalidate(drawable, renderer, gc, x, y,
                                               string, length, paint,
                                               drawnBounds))
            return True;
        return False;
    }
    Bool stringHasEmbeddedNul = strlen(string) != length;
    if (stringHasEmbeddedNul && fontResource && fontResource->useFixedBitmap &&
        renderFixedBitmapTextAndInvalidate(drawable, renderer, gc, x, y, string,
                                           length, paint, drawnBounds)) {
        return True;
    }

    if (!blend) {
        renderStatsAdd(RENDER_STAT_RASTERIZATIONS, 1);
        SDL_Surface *glyphs =
            TTF_RenderUTF8_Blended(GET_FONT(gContext->font), string, color);
        if (!glyphs)
            return fontResource && fontResource->useFixedBitmap &&
                   renderFixedBitmapTextAndInvalidate(drawable, renderer, gc, x,
                                                      y, string, length, paint,
                                                      drawnBounds);
        SDL_Rect dest =
            textDestRect(fontResource, x, y, fixedCharCount, glyphs->w,
                         glyphs->h, TTF_FontAscent(GET_FONT(gContext->font)));
        ShapeGuard maskGuard;
        shapeGuardBegin(&maskGuard, drawable, renderer, &dest);
        Bool drawn = drawTextMask(renderer, gc, drawable, glyphs, &dest, paint);
        drawn = shapeGuardEnd(&maskGuard) && drawn;
        SDL_FreeSurface(glyphs);
        invalidateTextStampsForDrawableRect(drawable, &dest);
        if (drawn && drawnBounds)
            *drawnBounds = dest;
        return drawn;
    }

    /* TTF_RenderUTF8_Solid stops at the first NUL, so embedded NULs only render
     * their prefix here (the fixed-bitmap path above covers Motif's default
     * "fixed" font, which is the realistic case). The cache key uses strdup, so
     * skip lookup and insert when length != strlen to avoid storing or
     * mis-hitting a truncated key.
     */
    SDL_Texture *fontTexture = NULL;
    int textureWidth = 0;
    int textureHeight = 0;
    int textureAscent = 0;
    Bool textureOwned = False; /* True means caller frees. */
    /* Hold the cache lock across lookup, possible insert, and the copy.
     * Releasing earlier would let a concurrent invalidate-eviction free the
     * texture out from under the active blit.
     */
    textCacheLock();
    TextCacheEntry *hit =
        stringHasEmbeddedNul
            ? NULL
            : textCacheLookup(gContext->font, (Uint32) foreground, renderer,
                              string, fixedCharCount);
    if (hit) {
        fontTexture = hit->texture;
        textureWidth = hit->width;
        textureHeight = hit->height;
        textureAscent = hit->ascent;
    } else {
        renderStatsAdd(RENDER_STAT_RASTERIZATIONS, 1);
        SDL_Surface *fontSurface =
            TTF_RenderUTF8_Blended(GET_FONT(gContext->font), string, color);
        if (!fontSurface) {
            textCacheUnlock();
            if (fontResource && fontResource->useFixedBitmap &&
                renderFixedBitmapTextAndInvalidate(drawable, renderer, gc, x, y,
                                                   string, length, paint,
                                                   drawnBounds)) {
                return True;
            }
            return False;
        }
        normalizeGlyphAlpha(fontSurface);
        textureAscent = TTF_FontAscent(GET_FONT(gContext->font));
        SDL_Rect cell =
            textDestRect(fontResource, x, y, fixedCharCount, fontSurface->w,
                         fontSurface->h, textureAscent);
        fontSurface = scaleGlyphs(fontSurface, cell.w, cell.h,
                                  fontResource && fontResource->useFixedBitmap);
        textureWidth = cell.w;
        textureHeight = cell.h;
        fontTexture = SDL_CreateTextureFromSurface(renderer, fontSurface);
        if (fontTexture)
            renderStatsAdd(RENDER_STAT_TEXTURES, 1);
        SDL_FreeSurface(fontSurface);
        if (!fontTexture) {
            textCacheUnlock();
            if (fontResource && fontResource->useFixedBitmap &&
                renderFixedBitmapTextAndInvalidate(drawable, renderer, gc, x, y,
                                                   string, length, paint,
                                                   drawnBounds)) {
                return True;
            }
            return False;
        }
        SDL_SetTextureBlendMode(fontTexture, SDL_BLENDMODE_BLEND);
        if (stringHasEmbeddedNul ||
            !textCacheInsert(gContext->font, (Uint32) foreground, renderer,
                             string, fixedCharCount, fontTexture, textureWidth,
                             textureHeight, textureAscent)) {
            textureOwned = True;
        }
    }

    SDL_Rect destR = textDestRect(fontResource, x, y, fixedCharCount,
                                  textureWidth, textureHeight, textureAscent);
    if (drawnBounds)
        *drawnBounds = destR;

    /* Anti-aliased glyph edges are not idempotent under SDL alpha blending, so
     * Motif's expose/arm redraws (an identical XDrawString to the same cell
     * with no interior clear) would thicken the text on every pass. When the
     * draw is an unclipped GXcopy of NUL-free text, skip the re-blit if the
     * identical label is already stamped at this cell, and record a stamp once
     * it is drawn. Clipped draws and other raster ops are left untouched, as
     * they are not safely idempotent. Any other draw over the cell, or a
     * structural change, drops the stamp (see drawing.c).
     */
    Bool idempotent = !stringHasEmbeddedNul &&
                      gContext->subWindowMode == ClipByChildren &&
                      !gContext->clipRectanglesSet;
    if (idempotent && textStampLookup(drawable, &destR, gContext->font,
                                      (Uint32) foreground, string)) {
        textCacheUnlock();
        if (textureOwned)
            SDL_DestroyTexture(fontTexture);
        return True;
    }
    ShapeGuard sg;
    shapeGuardBegin(&sg, drawable, renderer, &destR);
    Bool ok =
        copyTextureClipped(renderer, gc, drawable, fontTexture, 0, 0, &destR);
    shapeGuardEnd(&sg);
    textCacheUnlock();
    if (textureOwned)
        SDL_DestroyTexture(fontTexture);
    if (ok) {
        /* finishTextDamage marks this cell present without touching stamps, so
         * keep the stamp set consistent here: record the freshly drawn label
         * when it is safely idempotent, otherwise drop any stamp this draw
         * overwrote.
         */
        if (idempotent)
            textStampRecord(drawable, &destR, gContext->font,
                            (Uint32) foreground, string);
        else
            invalidateTextStampsForDrawableRect(drawable, &destR);
    }
    if (!ok && drawnBounds)
        drawnBounds->w = drawnBounds->h = 0;
    return ok;
}

static int drawImageString(Display *display,
                           Drawable drawable,
                           GC gc,
                           int x,
                           int y,
                           const char *text,
                           size_t length,
                           size_t fixedCharCount)
{
    TYPE_CHECK(drawable, DRAWABLE, display, 0);
    if (!gc) {
        handleError(0, display, None, 0, BadGC, 0);
        return 0;
    }
    if (!text || length == 0)
        return 1;

    SDL_Renderer *renderer = NULL;
    GET_RENDERER(drawable, renderer);
    if (!renderer) {
        LOG("Failed to get the render target in %s\n", __func__);
        handleError(0, display, drawable, 0, BadDrawable, 0);
        return 0;
    }

    GraphicContext *gContext = GET_GC(gc);
    if (gContext->font == None) {
        gContext->font = XLoadFont(display, "fixed");
        if (gContext->font == None)
            return 0;
        if (!compatFontRetainForGC(gContext->font)) {
            compatFontClose(display, gContext->font);
            gContext->font = None;
            return 0;
        }
    }
    int width = 0;
    int height = 0;
    int ascent = 0;
    int descent = 0;
    CompatFont *fontResource = GET_FONT_RESOURCE(gContext->font);
    compatFontSyncScale(gContext->font, fontResource);

    /* The clear box must match the renderer that will actually run. The fixed
     * aliases render through SDL_ttf now, but their X11-visible metrics stay at
     * the historical 6x13 cell so Xt/Xaw layout does not shift.
     */
    if (fontResource && fontResource->hasCoreMetrics &&
        fontResource->coreWidth > 0) {
        size_t textLen = fixedCharCount;
        if (textLen > (size_t) (INT_MAX / fontResource->coreWidth))
            textLen = (size_t) (INT_MAX / fontResource->coreWidth);
        width = (int) textLen * fontResource->coreWidth;
        ascent = fontResource->coreAscent;
        descent = fontResource->coreDescent;
    } else {
        /* A NULL face (font id no longer backed by a loaded font) must not
         * reach SDL_ttf, which dereferences it. Take width, ascent and descent
         * from XQueryFont instead, so the image-string background box below
         * keeps its height rather than collapsing to zero and skipping the
         * background clear XDrawImageString owes its caller.
         */
        TTF_Font *font = GET_FONT(gContext->font);
        if (!font || TTF_SizeUTF8(font, text, &width, &height) != 0) {
            XFontStruct *metrics = XQueryFont(display, gContext->font);
            width = 0;
            if (metrics) {
                /* Keep the legacy C-string fallback for byte-sized drawing. */
                width = fixedCharCount == length
                            ? getTextWidth(metrics, text)
                            : compatFontTextWidth(metrics, text, length,
                                                  fixedCharCount);
            }
            ascent = metrics ? metrics->ascent : 0;
            descent = metrics ? metrics->descent : 0;
            freeFontStruct(metrics);
        } else {
            ascent = TTF_FontAscent(font);
            descent = abs(TTF_FontDescent(font));
        }
    }
    SDL_Rect background = {x, y - ascent, width, ascent + descent};

    /* Image text ignores the GC's function and fill style, but not its plane
     * mask or clip.
     */
    GraphicContext paint = *gContext;
    paint.function = GXcopy;
    paint.fillStyle = FillSolid;
    paint.foreground = gContext->background;
    ShapeGuard sg;
    shapeGuardBegin(&sg, drawable, renderer, &background);
    Bool cleared =
        fillRectsWithContext(renderer, gc, drawable, &background, 1, &paint);
    shapeGuardEnd(&sg);
    if (!cleared) {
        handleError(0, display, drawable, 0, BadAlloc, 0);
        return 0;
    }
    /* Or text drawn here before would count as still there. */
    invalidateTextStampsForDrawableRect(drawable, &background);
    paint.foreground = gContext->foreground;
    SDL_Rect damage = {0, 0, 0, 0};
    int result = renderText(display, drawable, renderer, gc, x, y, text, length,
                            fixedCharCount, &paint, &damage);
    if (result) {
        /* The background fill above paints across the entire text width x font
         * height rectangle, which can extend past the glyph damage on both
         * sides (e.g. trailing whitespace, descent gap). The dirty-region
         * pipeline needs the union of both rects, or pixels in the cleared
         * background outside the glyph extents stay stale on the SDL window
         * surface.
         */
        SDL_Rect imageDamage;
        unionRect(&background, &damage, &imageDamage);

        /* The opaque background fill plus text overwrote this region without
         * recording a stamp, so drop any stamp it covered before the
         * stamp-preserving present in finishTextDamage runs.
         */
        invalidateTextStampsForDrawableRect(drawable, &imageDamage);
        finishTextDamage(drawable, &imageDamage);
    }
    return result;
}

int compatFontDrawImageString(Display *display,
                              Drawable drawable,
                              GC gc,
                              int x,
                              int y,
                              const char *text,
                              int byteLength,
                              size_t fixedCharCount)
{
    SET_X_SERVER_REQUEST(display, X_ImageText8);
    if (byteLength <= 0)
        return 1;
    return drawImageString(display, drawable, gc, x, y, text,
                           (size_t) byteLength, fixedCharCount);
}

int XDrawImageString(Display *display,
                     Drawable drawable,
                     GC gc,
                     int x,
                     int y,
                     _Xconst char *string,
                     int length)
{
    // https://tronche.com/gui/x/xlib/graphics/drawing-text/XDrawImageString.html
    SET_X_SERVER_REQUEST(display, X_ImageText8);
    if (length <= 0 || !string)
        return 1;
    char *text = decodeString(string, length);
    if (!text) {
        handleError(0, display, drawable, 0, BadAlloc, 0);
        return 0;
    }
    int result = drawImageString(display, drawable, gc, x, y, text,
                                 (size_t) length, (size_t) length);
    free(text);
    return result;
}

int XDrawImageString16(Display *display,
                       Drawable drawable,
                       GC gc,
                       int x,
                       int y,
                       _Xconst XChar2b *string,
                       int length)
{
    // https://tronche.com/gui/x/xlib/graphics/drawing-text/XDrawImageString16.html
    SET_X_SERVER_REQUEST(display, X_ImageText16);

    /* Length-counted Xlib API: glyph U+0000 is still part of the request and
     * must be drawn. Only short-circuit on a missing buffer or zero length,
     * never on a leading NUL glyph.
     */
    if (length <= 0 || !string)
        return 1;
    size_t size;
    char *text = decodeChar2bString(string, length, &size);
    if (!text) {
        handleError(0, display, drawable, 0, BadAlloc, 0);
        return 0;
    }
    /* The core 16-bit draw path uses its historical encoded-width layout. */
    int result = drawImageString(display, drawable, gc, x, y, text, size, size);
    free(text);
    return result;
}

int XDrawString16(Display *display,
                  Drawable drawable,
                  GC gc,
                  int x,
                  int y,
                  _Xconst XChar2b *string,
                  int length)
{
    // https://tronche.com/gui/x/xlib/graphics/drawing-text/XDrawString16.html
    SET_X_SERVER_REQUEST(display, X_PolyText16);
    LOG("%s: Drawing on %lu\n", __func__, drawable);
    TYPE_CHECK(drawable, DRAWABLE, display, 0);
    if (!gc) {
        handleError(0, display, None, 0, BadGC, 0);
        return 0;
    }
    /* See XDrawImageString16: a leading U+0000 glyph is real data. */
    if (length <= 0 || !string)
        return 1;
    SDL_Renderer *renderer;
    GET_RENDERER(drawable, renderer);
    if (!renderer) {
        LOG("Failed to get the render target in %s\n", __func__);
        handleError(0, display, None, 0, BadDrawable, 0);
        return 0;
    }
    size_t size;
    char *text = decodeChar2bString(string, length, &size);
    if (!text) {
        LOG("Out of memory: Failed to allocate memory in XDrawString16, "
            "raising BadMatch error.\n");
        handleError(0, display, drawable, 0, BadMatch, 0);
        return 0;
    }
    SDL_Rect damage = {0, 0, 0, 0};
    /* Match the historical encoded-width layout of XDrawImageString16. */
    if (renderText(display, drawable, renderer, gc, x, y, text, size, size,
                   GET_GC(gc), &damage)) {
        free(text);
        finishTextDamage(drawable, &damage);
        return 1;
    }

    LOG("Rendering 16-bit text failed in %s, retrying with fallback glyphs: "
        "%s\n",
        __func__, SDL_GetError());
    char *fallback = makeMissingGlyphFallbackText(length);
    if (fallback) {
        SDL_Rect fallbackDamage = {0, 0, 0, 0};
        if (renderText(display, drawable, renderer, gc, x, y, fallback,
                       (size_t) length, (size_t) length, GET_GC(gc),
                       &fallbackDamage)) {
            free(fallback);
            free(text);
            finishTextDamage(drawable, &fallbackDamage);
            return 1;
        }
        free(fallback);
    }

    LOG("Rendering the text failed in %s: %s\n", __func__, SDL_GetError());
    handleError(0, display, drawable, 0, BadMatch, 0);
    free(text);
    return 0;
}

int compatFontDrawString(Display *display,
                         Drawable drawable,
                         GC gc,
                         int x,
                         int y,
                         const char *string,
                         int byteLength,
                         size_t fixedCharCount)
{
    SET_X_SERVER_REQUEST(display, X_PolyText8);
    LOG("%s: Drawing on %lu\n", __func__, drawable);
    TYPE_CHECK(drawable, DRAWABLE, display, 0);
    if (!gc) {
        handleError(0, display, None, 0, BadGC, 0);
        return 0;
    }
    if (byteLength <= 0 || !string)
        return 1;
    SDL_Renderer *renderer;
    GET_RENDERER(drawable, renderer);
    if (!renderer) {
        LOG("Failed to get the render target in %s\n", __func__);
        handleError(0, display, None, 0, BadDrawable, 0);
        return 0;
    }
    char *text = decodeString(string, byteLength);
    if (!text) {
        LOG("Out of memory: Failed to allocate decoded string in XDrawString, "
            "raising BadMatch error.\n");
        handleError(0, display, None, 0, BadMatch, 0);
        return 0;
    }
    int res = 1;
    SDL_Rect damage = {0, 0, 0, 0};
    if (!renderText(display, drawable, renderer, gc, x, y, text,
                    (size_t) byteLength, fixedCharCount, GET_GC(gc), &damage)) {
        LOG("Rendering the text failed in %s: %s\n", __func__, SDL_GetError());
        handleError(0, display, drawable, 0, BadMatch, 0);
        res = 0;
    }
    free(text);
    if (res)
        finishTextDamage(drawable, &damage);
    return res;
}

int XDrawString(Display *display,
                Drawable drawable,
                GC gc,
                int x,
                int y,
                _Xconst char *string,
                int length)
{
    return compatFontDrawString(display, drawable, gc, x, y, string, length,
                                length);
}
