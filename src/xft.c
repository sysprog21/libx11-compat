#include <pthread.h>
#include <X11/Xft/Xft.h>
#include <X11/Xregion.h>
#include <X11/Xutil.h>
#include "sdl-ttf-compat.h"
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "colors.h"
#include "display.h"
#include "drawing.h"
#include "font.h"
#include "gc.h"
#include "util.h"
#include "window-internal.h"
#include "render-stats.h"

typedef struct {
    char *object;
    FcType type;
    union {
        char *s;
        int i;
        double d;
        FcBool b;
        FcCharSet *c;
    } value;
} FcPatternEntry;

struct _FcCharSet {
    CompatFontRange *ranges;
    size_t length;
    size_t capacity;
    FcBool universal;
};

struct _FcObjectSet {
    char **objects;
    int length;
    int capacity;
};

static FcCharSet *copyCharSet(const FcCharSet *src)
{
    FcCharSet *dst = calloc(1, sizeof(FcCharSet));
    if (!dst)
        return NULL;
    if (!src) {
        dst->universal = FcTrue;
        return dst;
    }
    dst->universal = src->universal;
    if (src->length == 0)
        return dst;
    size_t size = src->length * sizeof(*src->ranges);
    dst->ranges = malloc(size);
    if (!dst->ranges) {
        free(dst);
        return NULL;
    }
    memcpy(dst->ranges, src->ranges, size);
    dst->length = src->length;
    dst->capacity = src->length;
    return dst;
}

struct _FcPattern {
    FcPatternEntry *entries;
    int length;
    int capacity;
    FcBool faceCoverage;

    /* Real fontconfig reference-counts patterns; many Xft clients (Motif, older
     * GTK) destroy the pattern they pass to XftFontOpenPattern as soon as the
     * call returns and rely on the font's internal pattern surviving via the
     * refcount. Track our own refcount so destroying a caller-side reference
     * does not crash the font.
     */
    int refcount;
};

struct _XftDraw {
    Display *display;
    Drawable drawable;
    Visual *visual;
    Colormap colormap;
    XRectangle *clipRects;
    int clipOriginX, clipOriginY;
    int clipRectCount;
    int64_t clipLeft, clipTop, clipRight, clipBottom; /* extents, if clipSet */
    Bool clipSet;
    GC gc;            /* created by xftDrawGC on first use */
    Bool gcClipStale; /* the clip changed since gc got it */
};

/* A string measured by TTF_SizeUTF8 and what it said. */
typedef struct {
    char *text;
    int width, height;
    uint64_t lastUse;
} ExtentsEntry;

enum { EXTENTS_CACHE_SIZE = 64 };

/* A longer string is a document, not a label: keeping 64 of them would hold
 * megabytes for the life of the font, and it is never asked for twice.
 */
enum { EXTENTS_MAX_TEXT = 512 };

/* A face opened from a file, shared by every font that asked for the same file,
 * collection index and pixel size. Nothing changes a face once it is open, so
 * handles can read through one. Guarded by faceLock.
 */
typedef struct SharedFace {
    struct SharedFace *next;
    char *path;
    int index, size;
    TTF_Font *ttf;
    int refs;
    int maxAdvance; /* measured on first use, -1 until then */

    /* SDL_ttf does not allow two threads in one TTF_Font, so every use of the
     * font takes this, whichever handle it came through.
     */
    pthread_mutex_t use;
} SharedFace;

static char *xftStrdup(const char *s);
static void runCacheDropFont(const void *font);

static SharedFace *sharedFaces;
static pthread_mutex_t faceLock = PTHREAD_MUTEX_INITIALIZER;

/* The face for file/index/size with one more reference, opened if no live font
 * has it. NULL when it cannot be opened.
 */
static SharedFace *findSharedFaceLocked(const char *file, int size, int index)
{
    for (SharedFace *face = sharedFaces; face; face = face->next) {
        if (face->size == size && face->index == index &&
            strcmp(face->path, file) == 0) {
            face->refs++;
            return face;
        }
    }
    return NULL;
}

static SharedFace *acquireSharedFace(const char *file, int size, int index)
{
    pthread_mutex_lock(&faceLock);
    SharedFace *face = findSharedFaceLocked(file, size, index);
    pthread_mutex_unlock(&faceLock);
    if (face)
        return face;

    /* Opened outside the lock: a slow file must not hold up other fonts. */
    renderStatsAdd(RENDER_STAT_XFT_FACE_OPENS, 1);
    TTF_Font *ttf = xc_TTF_OpenFontIndex(file, size, index);
    if (!ttf)
        return NULL;
    SharedFace *fresh = calloc(1, sizeof(*fresh));
    char *path = xftStrdup(file);
    if (!fresh || !path) {
        free(fresh);
        free(path);
        TTF_CloseFont(ttf);
        return NULL;
    }
    fresh->path = path;
    fresh->size = size;
    fresh->index = index;
    fresh->ttf = ttf;
    fresh->refs = 1;
    fresh->maxAdvance = -1;
    pthread_mutex_init(&fresh->use, NULL);

    /* Another thread may have opened the same face meanwhile; keep theirs. */
    pthread_mutex_lock(&faceLock);
    face = findSharedFaceLocked(file, size, index);
    if (!face) {
        fresh->next = sharedFaces;
        sharedFaces = fresh;
    }
    pthread_mutex_unlock(&faceLock);
    if (!face)
        return fresh;
    TTF_CloseFont(ttf);
    pthread_mutex_destroy(&fresh->use);
    free(path);
    free(fresh);
    return face;
}

static void releaseSharedFace(SharedFace *face)
{
    pthread_mutex_lock(&faceLock);
    if (--face->refs > 0) {
        pthread_mutex_unlock(&faceLock);
        return;
    }
    for (SharedFace **link = &sharedFaces; *link; link = &(*link)->next) {
        if (*link == face) {
            *link = face->next;
            break;
        }
    }
    pthread_mutex_unlock(&faceLock);
    TTF_CloseFont(face->ttf);
    pthread_mutex_destroy(&face->use);
    free(face->path);
    free(face);
}

/* Take and drop the use lock of a face; a font that is not shared has none. */
static void faceUseLock(SharedFace *face)
{
    if (face)
        pthread_mutex_lock(&face->use);
}

static void faceUseUnlock(SharedFace *face)
{
    if (face)
        pthread_mutex_unlock(&face->use);
}

/* The shared face a font from acquireSharedFace belongs to, or NULL. No
 * reference is taken: the caller already holds the one the open gave it.
 */
static SharedFace *sharedFaceOf(const TTF_Font *ttf)
{
    pthread_mutex_lock(&faceLock);
    SharedFace *face = sharedFaces;
    while (face && face->ttf != ttf)
        face = face->next;
    pthread_mutex_unlock(&faceLock);
    return face;
}

/* The opener for a fallback search: candidates come from, and go back to, the
 * shared table, so two requests that settle on one face open it once.
 */
static TTF_Font *openSharedCandidate(const char *path,
                                     int size,
                                     int index,
                                     void *context)
{
    (void) context;
    SharedFace *face = acquireSharedFace(path, size, index);
    return face ? face->ttf : NULL;
}

static void closeSharedCandidate(TTF_Font *font, void *context)
{
    (void) context;
    SharedFace *face = sharedFaceOf(font);
    if (face)
        releaseSharedFace(face);
}

static void lockSharedCandidate(TTF_Font *font, void *context)
{
    (void) context;
    faceUseLock(sharedFaceOf(font));
}

static void unlockSharedCandidate(TTF_Font *font, void *context)
{
    (void) context;
    faceUseUnlock(sharedFaceOf(font));
}

static const CompatFaceOpener sharedOpener = {
    openSharedCandidate, closeSharedCandidate, lockSharedCandidate,
    unlockSharedCandidate, NULL};

typedef struct {
    XftFont public;
    TTF_Font *ttf;
    SharedFace *face; /* what ttf belongs to, when it is shared */
    FcBool patternReferenced;

    /* The strings measured lately, so a toolkit that asks for the same label on
     * each redraw pays once. Guarded by this font's extentsLock, so fonts do
     * not wait on each other: it may be shared by threads, and a lookup writes
     * the use counter.
     */
    ExtentsEntry extents[EXTENTS_CACHE_SIZE];
    uint64_t extentsClock;
    pthread_mutex_t extentsLock;
} CompatXftFont;


/* The size of text in font, measured at most once while it stays cached. Only a
 * success is kept; the caller clamps what comes back.
 */
static Bool extentsLookup(CompatXftFont *font,
                          const char *text,
                          int *width,
                          int *height)
{
    Bool found = False;
    pthread_mutex_lock(&font->extentsLock);
    for (int i = 0; i < EXTENTS_CACHE_SIZE && !found; i++) {
        ExtentsEntry *entry = &font->extents[i];
        if (entry->text && strcmp(entry->text, text) == 0) {
            entry->lastUse = ++font->extentsClock;
            *width = entry->width;
            *height = entry->height;
            found = True;
        }
    }
    pthread_mutex_unlock(&font->extentsLock);
    return found;
}

/* Keep a measurement in the entry of the string, else an empty one, else the
 * least recently used.
 */
static void extentsStore(CompatXftFont *font,
                         const char *text,
                         int width,
                         int height)
{
    char *copy = strdup(text);
    if (!copy)
        return;
    pthread_mutex_lock(&font->extentsLock);
    ExtentsEntry *victim = &font->extents[0];
    for (int i = 0; i < EXTENTS_CACHE_SIZE; i++) {
        ExtentsEntry *entry = &font->extents[i];
        if (entry->text && strcmp(entry->text, text) == 0) {
            victim = entry;
            break;
        }
        if (!entry->text || entry->lastUse < victim->lastUse)
            victim = entry;
    }
    char *old = victim->text;
    victim->text = copy;
    victim->width = width;
    victim->height = height;
    victim->lastUse = ++font->extentsClock;
    pthread_mutex_unlock(&font->extentsLock);
    free(old);
}

static Bool measureUtf8Cached(CompatXftFont *font,
                              const char *text,
                              int *width,
                              int *height)
{
    Bool cacheable = memchr(text, '\0', EXTENTS_MAX_TEXT + 1) != NULL;
    if (cacheable && extentsLookup(font, text, width, height))
        return True;

    /* Measured outside the lock: it can be slow, and the lock (this font's,
     * held only to read or write an entry) must not wait on it. Two threads may
     * measure the same new string; both get the same answer and the second only
     * refreshes the entry.
     */
    renderStatsAdd(RENDER_STAT_XFT_MEASURES, 1);
    faceUseLock(font->face);
    int measured = TTF_SizeUTF8(font->ttf, text, width, height);
    faceUseUnlock(font->face);
    if (measured != 0)
        return False;
    if (cacheable)
        extentsStore(font, text, *width, *height);
    return True;
}

static char *xftStrdup(const char *s)
{
    if (!s)
        return NULL;
    size_t len = strlen(s) + 1;
    char *copy = malloc(len);
    if (copy)
        memcpy(copy, s, len);
    return copy;
}

static FcPatternEntry *findPatternEntry(const FcPattern *pattern,
                                        const char *object,
                                        int n)
{
    if (!pattern || !object || n < 0)
        return NULL;
    int seen = 0;
    for (int i = 0; i < pattern->length; i++) {
        if (strcmp(pattern->entries[i].object, object))
            continue;
        if (seen == n)
            return &pattern->entries[i];
        seen++;
    }
    return NULL;
}

static FcBool reservePatternEntry(FcPattern *pattern)
{
    if (pattern->length < pattern->capacity)
        return FcTrue;
    int newCapacity = pattern->capacity ? pattern->capacity * 2 : 8;
    if (newCapacity <= pattern->capacity)
        return FcFalse;

    /* Guard newCapacity * sizeof(FcPatternEntry) against size_t wrap before
     * realloc - relevant on 32-bit hosts where a very large caller-built
     * pattern could overflow the multiplication.
     */
    if ((size_t) newCapacity > SIZE_MAX / sizeof(FcPatternEntry))
        return FcFalse;
    FcPatternEntry *entries = realloc(
        pattern->entries, sizeof(FcPatternEntry) * (size_t) newCapacity);
    if (!entries)
        return FcFalse;
    pattern->entries = entries;
    pattern->capacity = newCapacity;
    return FcTrue;
}

static Bool faceIdentityField(const char *object)
{
    return !strcmp(object, FC_FILE) || !strcmp(object, FC_INDEX) ||
           !strcmp(object, FC_CHARSET);
}

static FcBool addPatternEntry(FcPattern *pattern,
                              const char *object,
                              FcType type,
                              const void *value,
                              FcBool append)
{
    if (!pattern || !object || !reservePatternEntry(pattern))
        return FcFalse;
    if (faceIdentityField(object))
        pattern->faceCoverage = FcFalse;
    int index = pattern->length;
    if (!append) {
        for (int i = 0; i < pattern->length; i++) {
            if (!strcmp(pattern->entries[i].object, object)) {
                index = i;
                break;
            }
        }
    }
    FcPatternEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.object = xftStrdup(object);
    if (!entry.object)
        return FcFalse;
    entry.type = type;
    switch (type) {
    case FcTypeString:
        entry.value.s = xftStrdup((const char *) value);
        if (!entry.value.s) {
            free(entry.object);
            return FcFalse;
        }
        break;
    case FcTypeInteger:
        entry.value.i = *(const int *) value;
        break;
    case FcTypeDouble:
        entry.value.d = *(const double *) value;
        break;
    case FcTypeBool:
        entry.value.b = *(const FcBool *) value;
        break;
    case FcTypeCharSet:
        entry.value.c = copyCharSet((const FcCharSet *) value);
        if (!entry.value.c) {
            free(entry.object);
            return FcFalse;
        }
        break;
    default:
        free(entry.object);
        return FcFalse;
    }
    for (int i = pattern->length; i > index; i--)
        pattern->entries[i] = pattern->entries[i - 1];
    pattern->entries[index] = entry;
    pattern->length++;
    return FcTrue;
}

FcPattern *FcPatternCreate(void)
{
    FcPattern *pattern = calloc(1, sizeof(FcPattern));
    if (pattern)
        pattern->refcount = 1;
    return pattern;
}

void FcPatternReference(FcPattern *pattern)
{
    if (pattern && pattern->refcount > 0)
        pattern->refcount++;
}

void FcPatternDestroy(FcPattern *pattern)
{
    if (!pattern)
        return;
    if (pattern->refcount > 1) {
        pattern->refcount--;
        return;
    }
    for (int i = 0; i < pattern->length; i++) {
        free(pattern->entries[i].object);
        if (pattern->entries[i].type == FcTypeString)
            free(pattern->entries[i].value.s);
        if (pattern->entries[i].type == FcTypeCharSet)
            FcCharSetDestroy(pattern->entries[i].value.c);
    }
    free(pattern->entries);
    free(pattern);
}

FcBool FcPatternDel(FcPattern *pattern, const char *object)
{
    if (!pattern || !object)
        return FcFalse;
    FcBool found = FcFalse;
    int dst = 0;
    for (int src = 0; src < pattern->length; src++) {
        if (!strcmp(pattern->entries[src].object, object)) {
            free(pattern->entries[src].object);
            if (pattern->entries[src].type == FcTypeString)
                free(pattern->entries[src].value.s);
            if (pattern->entries[src].type == FcTypeCharSet)
                FcCharSetDestroy(pattern->entries[src].value.c);
            found = FcTrue;
            continue;
        }
        if (dst != src)
            pattern->entries[dst] = pattern->entries[src];
        dst++;
    }
    pattern->length = dst;
    if (found && faceIdentityField(object))
        pattern->faceCoverage = FcFalse;
    return found;
}

/* Encode a single codepoint as UTF-8.
 *
 * Returns the number of bytes written into dest (1..4) or 0 if the codepoint is
 * out of range. Mirrors fontconfig's FcUcs4ToUtf8 contract; xfig's w_canvas.c
 * uses this to encode the in-progress IM commit string.
 */
int FcUcs4ToUtf8(FcChar32 ucs4, FcChar8 dest[FC_UTF8_MAX_LEN])
{
    if (!dest)
        return 0;
    if (ucs4 < 0x80) {
        dest[0] = (FcChar8) ucs4;
        return 1;
    }
    if (ucs4 < 0x800) {
        dest[0] = (FcChar8) (0xc0 | (ucs4 >> 6));
        dest[1] = (FcChar8) (0x80 | (ucs4 & 0x3f));
        return 2;
    }
    if (ucs4 < 0x10000) {
        dest[0] = (FcChar8) (0xe0 | (ucs4 >> 12));
        dest[1] = (FcChar8) (0x80 | ((ucs4 >> 6) & 0x3f));
        dest[2] = (FcChar8) (0x80 | (ucs4 & 0x3f));
        return 3;
    }
    if (ucs4 < 0x110000) {
        dest[0] = (FcChar8) (0xf0 | (ucs4 >> 18));
        dest[1] = (FcChar8) (0x80 | ((ucs4 >> 12) & 0x3f));
        dest[2] = (FcChar8) (0x80 | ((ucs4 >> 6) & 0x3f));
        dest[3] = (FcChar8) (0x80 | (ucs4 & 0x3f));
        return 4;
    }
    return 0;
}

/* Drop only the n-th value bound to "object". FcPatternDel wipes them all;
 * FcPatternRemove is the surgical version Xfig uses to clear a single antialias
 * / hintstyle / rgba slot before the font configures its final substitution
 * chain.
 */
FcBool FcPatternRemove(FcPattern *pattern, const char *object, int n)
{
    if (!pattern || !object || n < 0)
        return FcFalse;
    int seen = 0;
    for (int i = 0; i < pattern->length; i++) {
        if (strcmp(pattern->entries[i].object, object))
            continue;
        if (seen == n) {
            free(pattern->entries[i].object);
            if (pattern->entries[i].type == FcTypeString)
                free(pattern->entries[i].value.s);
            if (pattern->entries[i].type == FcTypeCharSet)
                FcCharSetDestroy(pattern->entries[i].value.c);
            for (int j = i; j + 1 < pattern->length; j++)
                pattern->entries[j] = pattern->entries[j + 1];
            pattern->length--;
            if (faceIdentityField(object))
                pattern->faceCoverage = FcFalse;
            return FcTrue;
        }
        seen++;
    }
    return FcFalse;
}

FcResult FcPatternGet(const FcPattern *pattern,
                      const char *object,
                      int n,
                      FcValue *value)
{
    FcPatternEntry *entry = findPatternEntry(pattern, object, n);
    if (!entry)
        return FcResultNoMatch;
    if (!value)
        return FcResultMatch;
    value->type = entry->type;
    switch (entry->type) {
    case FcTypeString:
        value->u.s = (const FcChar8 *) entry->value.s;
        break;
    case FcTypeInteger:
        value->u.i = entry->value.i;
        break;
    case FcTypeDouble:
        value->u.d = entry->value.d;
        break;
    case FcTypeBool:
        value->u.b = entry->value.b;
        break;
    case FcTypeCharSet:
        value->u.c = entry->value.c;
        break;
    default:
        return FcResultTypeMismatch;
    }
    return FcResultMatch;
}

FcBool FcPatternAddString(FcPattern *pattern,
                          const char *object,
                          const FcChar8 *s)
{
    return addPatternEntry(pattern, object, FcTypeString,
                           s ? s : (FcChar8 *) "", FcTrue);
}

FcBool FcPatternAddInteger(FcPattern *pattern, const char *object, int i)
{
    return addPatternEntry(pattern, object, FcTypeInteger, &i, FcTrue);
}

FcBool FcPatternAddDouble(FcPattern *pattern, const char *object, double d)
{
    return addPatternEntry(pattern, object, FcTypeDouble, &d, FcTrue);
}

FcBool FcPatternAddBool(FcPattern *pattern, const char *object, FcBool b)
{
    return addPatternEntry(pattern, object, FcTypeBool, &b, FcTrue);
}

FcBool FcPatternAddCharSet(FcPattern *pattern,
                           const char *object,
                           const FcCharSet *c)
{
    return addPatternEntry(pattern, object, FcTypeCharSet, c, FcTrue);
}

static FcBool addMatrixPatternEntry(FcPattern *pattern,
                                    const char *object,
                                    const FcMatrix *matrix,
                                    FcBool append)
{
    if (!pattern || !object || !matrix)
        return FcFalse;

    char buf[sizeof(FcMatrix) * 2 + 1];
    static const char hex[] = "0123456789abcdef";
    const unsigned char *src = (const unsigned char *) matrix;
    for (size_t i = 0; i < sizeof(FcMatrix); i++) {
        buf[i * 2] = hex[(src[i] >> 4) & 0x0f];
        buf[i * 2 + 1] = hex[src[i] & 0x0f];
    }
    buf[sizeof(FcMatrix) * 2] = '\0';
    return addPatternEntry(pattern, object, FcTypeString, buf, append);
}

FcBool FcPatternAddMatrix(FcPattern *pattern,
                          const char *object,
                          const FcMatrix *matrix)
{
    /* Stash matrices as a raw byte blob behind the FcTypeString slot: Xfig only
     * uses XftPatternAddMatrix to forward a rotation / shear hint into the font
     * path and then forgets about it; the compat layer rasterizes via SDL_ttf
     * which has no transform surface, so the value never needs to round-trip
     * cleanly through FcPatternGet. Reject NULL matrices loudly so a miswired
     * caller does not stash an uninitialized scratch entry.
     */
    return addMatrixPatternEntry(pattern, object, matrix, FcTrue);
}

FcBool FcPatternAdd(FcPattern *pattern,
                    const char *object,
                    FcValue value,
                    FcBool append)
{
    switch (value.type) {
    case FcTypeString:
        return addPatternEntry(pattern, object, FcTypeString,
                               value.u.s ? value.u.s : (FcChar8 *) "", append);
    case FcTypeInteger:
        return addPatternEntry(pattern, object, FcTypeInteger, &value.u.i,
                               append);
    case FcTypeDouble:
        return addPatternEntry(pattern, object, FcTypeDouble, &value.u.d,
                               append);
    case FcTypeBool:
        return addPatternEntry(pattern, object, FcTypeBool, &value.u.b, append);
    case FcTypeMatrix:
        return addMatrixPatternEntry(pattern, object, value.u.m, append);
    case FcTypeCharSet:
        return addPatternEntry(pattern, object, FcTypeCharSet, value.u.c,
                               append);
    default:
        return FcFalse;
    }
}

/* Deep copy a pattern. Each entry's heap-owned string is duplicated so
 * destroying the original does not free the copy's payload.
 *
 * Returns a fresh pattern with refcount=1.
 */
static FcBool copyPatternEntry(FcPattern *dst, const FcPatternEntry *e)
{
    switch (e->type) {
    case FcTypeString:
        return FcPatternAddString(dst, e->object, (const FcChar8 *) e->value.s);
    case FcTypeInteger:
        return FcPatternAddInteger(dst, e->object, e->value.i);
    case FcTypeDouble:
        return FcPatternAddDouble(dst, e->object, e->value.d);
    case FcTypeBool:
        return FcPatternAddBool(dst, e->object, e->value.b);
    case FcTypeCharSet:
        return addPatternEntry(dst, e->object, FcTypeCharSet, e->value.c,
                               FcTrue);
    default:
        return FcFalse;
    }
}

FcPattern *FcPatternDuplicate(const FcPattern *src)
{
    if (!src)
        return NULL;
    FcPattern *dst = FcPatternCreate();
    if (!dst)
        return NULL;
    for (int i = 0; i < src->length; i++) {
        if (!copyPatternEntry(dst, &src->entries[i])) {
            FcPatternDestroy(dst);
            return NULL;
        }
    }
    dst->faceCoverage = src->faceCoverage;
    return dst;
}

/* Append (object, type, value) triples until a NULL object, the calling
 * convention FcPatternBuild, XftListFonts and XftFontOpen share. Stops at the
 * first unknown type, whose value width is unknown, or failed add; FT face and
 * lang set values are skipped.
 */
static FcBool addPatternArguments(FcPattern *pattern, va_list *ap)
{
    const char *object;
    while ((object = va_arg(*ap, const char *))) {
        FcValue v = {.type = va_arg(*ap, int)};
        switch (v.type) {
        case FcTypeString:
            v.u.s = va_arg(*ap, const FcChar8 *);
            break;
        case FcTypeInteger:
            v.u.i = va_arg(*ap, int);
            break;
        case FcTypeBool:
            v.u.b = va_arg(*ap, FcBool);
            break;
        case FcTypeDouble:
            v.u.d = va_arg(*ap, double);
            break;
        case FcTypeMatrix:
            v.u.m = va_arg(*ap, const FcMatrix *);
            break;
        case FcTypeCharSet:
            v.u.c = va_arg(*ap, const FcCharSet *);
            break;
        case FcTypeFTFace:
        case FcTypeLangSet:
            /* Pointer-valued types with no storage here: consume the value and
             * drop the triple, as the Xft callers always have, so a request
             * naming one still opens or lists a font.
             */
            (void) va_arg(*ap, void *);
            continue;
        default:
            return FcFalse;
        }
        if (!FcPatternAdd(pattern, object, v, FcTrue))
            return FcFalse;
    }
    return FcTrue;
}

/* A NULL pattern starts a fresh one. On failure NULL is returned and only a
 * pattern created here is destroyed: a caller-supplied one stays the caller's
 * to free, as in fontconfig, and may hold the triples added before the failure.
 */
FcPattern *FcPatternBuild(FcPattern *orig, ...)
{
    FcPattern *pattern = orig ? orig : FcPatternCreate();
    if (!pattern)
        return NULL;
    va_list ap;
    va_start(ap, orig);
    FcBool ok = addPatternArguments(pattern, &ap);
    va_end(ap);
    if (ok)
        return pattern;
    if (!orig)
        FcPatternDestroy(pattern);
    return NULL;
}

static Bool includesFontProperty(const FcObjectSet *os, const char *field)
{
    if (!os)
        return True;
    for (int i = 0; i < os->length; i++) {
        if (!strcmp(field, os->objects[i]))
            return True;
    }
    return False;
}

/* A NULL object set keeps everything, matching fontconfig. The copy keeps the
 * face coverage mark only while every file, index and charset entry survives:
 * copying them clears it, and dropping one leaves the charset unproven.
 */
FcPattern *FcPatternFilter(FcPattern *pattern, const FcObjectSet *os)
{
    if (!pattern)
        return NULL;
    FcPattern *dst = FcPatternCreate();
    if (!dst)
        return NULL;
    FcBool coverage = pattern->faceCoverage;
    for (int i = 0; i < pattern->length; i++) {
        const FcPatternEntry *e = &pattern->entries[i];
        if (!includesFontProperty(os, e->object)) {
            if (faceIdentityField(e->object))
                coverage = FcFalse;
            continue;
        }
        if (!copyPatternEntry(dst, e)) {
            FcPatternDestroy(dst);
            return NULL;
        }
    }
    dst->faceCoverage = coverage;
    return dst;
}

static FcBool charSetEqual(const FcCharSet *a, const FcCharSet *b)
{
    if (a == b)
        return FcTrue;
    if (!a || !b || a->universal != b->universal || a->length != b->length)
        return FcFalse;
    return !a->length ||
           !memcmp(a->ranges, b->ranges, a->length * sizeof(*a->ranges));
}

static FcBool entryValueEqual(const FcPatternEntry *a, const FcPatternEntry *b)
{
    if (a->type == FcTypeInteger && b->type == FcTypeDouble)
        return a->value.i == b->value.d;
    if (a->type == FcTypeDouble && b->type == FcTypeInteger)
        return a->value.d == b->value.i;
    if (a->type != b->type)
        return FcFalse;
    switch (a->type) {
    case FcTypeString:
        return !strcasecmp(a->value.s, b->value.s);
    case FcTypeInteger:
        return a->value.i == b->value.i;
    case FcTypeDouble:
        return a->value.d == b->value.d;
    case FcTypeBool:
        return a->value.b == b->value.b;
    case FcTypeCharSet:
        return charSetEqual(a->value.c, b->value.c);
    default:
        return FcFalse;
    }
}

/* Each listed object must carry the same value list, in order, in both. */
FcBool FcPatternEqualSubset(const FcPattern *pa,
                            const FcPattern *pb,
                            const FcObjectSet *os)
{
    if (!pa || !pb || !os)
        return FcFalse;
    for (int i = 0; i < os->length; i++) {
        for (int n = 0;; n++) {
            const FcPatternEntry *a = findPatternEntry(pa, os->objects[i], n);
            const FcPatternEntry *b = findPatternEntry(pb, os->objects[i], n);
            if (!a && !b)
                break;
            if (!a || !b || !entryValueEqual(a, b))
                return FcFalse;
        }
    }
    return FcTrue;
}

FcCharSet *FcCharSetCreate(void)
{
    return calloc(1, sizeof(FcCharSet));
}

/* Index of the first range whose end is at or after the codepoint. */
static size_t charSetPosition(const FcCharSet *charset, FcChar32 codepoint)
{
    size_t left = 0, right = charset->length;
    while (left < right) {
        size_t middle = left + (right - left) / 2;
        if (charset->ranges[middle].last < codepoint)
            left = middle + 1;
        else
            right = middle;
    }
    return left;
}

FcBool FcCharSetHasChar(const FcCharSet *charset, FcChar32 ucs4)
{
    if (!charset)
        return FcFalse;
    if (charset->universal)
        return FcTrue;
    size_t pos = charSetPosition(charset, ucs4);
    return pos < charset->length && charset->ranges[pos].first <= ucs4;
}

FcBool FcCharSetAddChar(FcCharSet *charset, FcChar32 ucs4)
{
    if (!charset)
        return FcFalse;
    if (charset->universal)
        return FcTrue;
    size_t pos = charSetPosition(charset, ucs4);
    if (pos < charset->length && charset->ranges[pos].first <= ucs4)
        return FcTrue;

    Bool touchesLeft = pos && charset->ranges[pos - 1].last + 1 == ucs4;
    Bool touchesRight =
        pos < charset->length && charset->ranges[pos].first - 1 == ucs4;
    if (touchesLeft && touchesRight) {
        charset->ranges[pos - 1].last = charset->ranges[pos].last;
        charset->length--;
        memmove(charset->ranges + pos, charset->ranges + pos + 1,
                (charset->length - pos) * sizeof(*charset->ranges));
    } else if (touchesLeft) {
        charset->ranges[pos - 1].last = ucs4;
    } else if (touchesRight) {
        charset->ranges[pos].first = ucs4;
    } else {
        if (charset->length == charset->capacity) {
            if (charset->capacity > SIZE_MAX / sizeof(*charset->ranges) / 2)
                return FcFalse;
            size_t capacity = charset->capacity ? charset->capacity * 2 : 8;
            CompatFontRange *ranges =
                realloc(charset->ranges, capacity * sizeof(*ranges));
            if (!ranges)
                return FcFalse;
            charset->ranges = ranges;
            charset->capacity = capacity;
        }
        memmove(charset->ranges + pos + 1, charset->ranges + pos,
                (charset->length - pos) * sizeof(*charset->ranges));
        charset->ranges[pos] = (CompatFontRange) {ucs4, ucs4};
        charset->length++;
    }
    return FcTrue;
}

typedef struct {
    size_t range;
    FcChar32 cursor;
} CharSetIterator;

static Bool charSetNext(const FcCharSet *charset,
                        CharSetIterator *iter,
                        FcChar32 *codepoint)
{
    if (iter->range == charset->length)
        return False;
    const CompatFontRange *range = &charset->ranges[iter->range];
    *codepoint = iter->cursor < range->first ? range->first : iter->cursor;
    if (*codepoint == range->last) {
        iter->range++;
        iter->cursor = 0;
    } else {
        iter->cursor = *codepoint + 1;
    }
    return True;
}

void FcCharSetDestroy(FcCharSet *charset)
{
    if (!charset)
        return;
    free(charset->ranges);
    free(charset);
}

/* Deep copy. Real fontconfig ref-counts and returns the same object; our
 * FcCharSet is unshared, so callers (Tk stores one per face and destroys it
 * independently) get their own copy.
 */
FcCharSet *FcCharSetCopy(FcCharSet *src)
{
    /* Delegate to the shared deep-copy. The NULL guard stays here because
     * copyCharSet maps a NULL source to a universal set, whereas FcCharSetCopy
     * of NULL must stay NULL.
     */
    return src ? copyCharSet(src) : NULL;
}

FcResult FcPatternGetString(const FcPattern *pattern,
                            const char *object,
                            int n,
                            FcChar8 **s)
{
    FcPatternEntry *entry = findPatternEntry(pattern, object, n);
    if (!entry)
        return FcResultNoMatch;
    if (entry->type != FcTypeString)
        return FcResultTypeMismatch;
    if (s)
        *s = (FcChar8 *) entry->value.s;
    return FcResultMatch;
}

FcResult FcPatternGetInteger(const FcPattern *pattern,
                             const char *object,
                             int n,
                             int *i)
{
    FcPatternEntry *entry = findPatternEntry(pattern, object, n);
    if (!entry)
        return FcResultNoMatch;
    if (entry->type != FcTypeInteger)
        return FcResultTypeMismatch;
    if (i)
        *i = entry->value.i;
    return FcResultMatch;
}

FcResult FcPatternGetDouble(const FcPattern *pattern,
                            const char *object,
                            int n,
                            double *d)
{
    FcPatternEntry *entry = findPatternEntry(pattern, object, n);
    if (!entry)
        return FcResultNoMatch;
    if (entry->type == FcTypeInteger) {
        if (d)
            *d = (double) entry->value.i;
        return FcResultMatch;
    }
    if (entry->type != FcTypeDouble)
        return FcResultTypeMismatch;
    if (d)
        *d = entry->value.d;
    return FcResultMatch;
}

FcResult FcPatternGetBool(const FcPattern *pattern,
                          const char *object,
                          int n,
                          FcBool *b)
{
    FcPatternEntry *entry = findPatternEntry(pattern, object, n);
    if (!entry)
        return FcResultNoMatch;
    if (entry->type != FcTypeBool)
        return FcResultTypeMismatch;
    if (b)
        *b = entry->value.b;
    return FcResultMatch;
}

FcResult FcPatternGetCharSet(const FcPattern *pattern,
                             const char *object,
                             int n,
                             FcCharSet **c)
{
    FcPatternEntry *entry = findPatternEntry(pattern, object, n);
    if (!entry)
        return FcResultNoMatch;
    if (entry->type != FcTypeCharSet)
        return FcResultTypeMismatch;
    if (c)
        *c = entry->value.c;
    return FcResultMatch;
}

/* The symbolic constants a font name may carry, alone or as a property value.
 */
static const struct {
    const char *name;
    const char *object;
    int value;
} nameConstants[] = {
    {"thin", FC_WEIGHT, FC_WEIGHT_THIN},
    {"extralight", FC_WEIGHT, FC_WEIGHT_EXTRALIGHT},
    {"light", FC_WEIGHT, FC_WEIGHT_LIGHT},
    {"book", FC_WEIGHT, FC_WEIGHT_BOOK},
    {"regular", FC_WEIGHT, FC_WEIGHT_REGULAR},
    {"medium", FC_WEIGHT, FC_WEIGHT_MEDIUM},
    {"demibold", FC_WEIGHT, FC_WEIGHT_DEMIBOLD},
    {"semibold", FC_WEIGHT, FC_WEIGHT_DEMIBOLD},
    {"bold", FC_WEIGHT, FC_WEIGHT_BOLD},
    {"extrabold", FC_WEIGHT, FC_WEIGHT_EXTRABOLD},
    {"black", FC_WEIGHT, FC_WEIGHT_BLACK},
    {"roman", FC_SLANT, FC_SLANT_ROMAN},
    {"italic", FC_SLANT, FC_SLANT_ITALIC},
    {"oblique", FC_SLANT, FC_SLANT_OBLIQUE},
    {"condensed", FC_WIDTH, FC_WIDTH_CONDENSED},
    {"expanded", FC_WIDTH, FC_WIDTH_EXPANDED},
    {"proportional", FC_SPACING, FC_PROPORTIONAL},
    {"mono", FC_SPACING, FC_MONO},
    {"charcell", FC_SPACING, FC_CHARCELL},
};

static Bool addNameNumber(FcPattern *pattern, const char *object, double value)
{
    FcPatternDel(pattern, object);
    return value == (int) value
               ? FcPatternAddInteger(pattern, object, (int) value)
               : FcPatternAddDouble(pattern, object, value);
}

/* One ":" separated property of a font name. Unknown ones are ignored. */
static Bool addNameProperty(FcPattern *pattern, char *property)
{
    char *value = strchr(property, '=');
    const char *key = NULL;
    if (value) {
        *value++ = '\0';
        key = property;
    } else {
        value = property;
    }
    if (key && !strcasecmp(key, FC_STYLE))
        return FcPatternAddString(pattern, FC_STYLE, (const FcChar8 *) value);
    for (size_t i = 0; i < ARRAY_LENGTH(nameConstants); i++) {
        if (!strcasecmp(value, nameConstants[i].name) &&
            (!key || !strcasecmp(key, nameConstants[i].object)))
            return addNameNumber(pattern, nameConstants[i].object,
                                 nameConstants[i].value);
    }
    static const char *const numeric[] = {FC_SIZE,  FC_PIXEL_SIZE, FC_WEIGHT,
                                          FC_SLANT, FC_WIDTH,      FC_SPACING,
                                          FC_DPI};
    for (size_t i = 0; key && i < ARRAY_LENGTH(numeric); i++) {
        if (strcasecmp(key, numeric[i]))
            continue;
        char *end;
        double number = strtod(value, &end);
        if (end != value && !*end && number >= 0 && number <= INT_MAX)
            return addNameNumber(pattern, numeric[i], number);
    }
    return True;
}

/* Parse "family[-size][:property[=value]]...". */
FcPattern *FcNameParse(const FcChar8 *name)
{
    FcPattern *pattern = FcPatternCreate();
    const char *text = name ? (const char *) name : "Sans-12";
    char *family = xftStrdup(text);
    if (!pattern || !family) {
        FcPatternDestroy(pattern);
        free(family);
        return NULL;
    }
    char *properties = strchr(family, ':');
    if (properties)
        *properties++ = '\0';
    double size = 12;
    char *dash = strrchr(family, '-');
    if (dash && dash != family) {
        char *end;
        double suffix = strtod(dash + 1, &end);
        if (!*end && suffix >= 1 && suffix <= 256) {
            *dash = '\0';
            size = suffix;
        }
    }
    Bool success = (!*family || FcPatternAddString(pattern, FC_FAMILY,
                                                   (const FcChar8 *) family)) &&
                   addNameNumber(pattern, FC_SIZE, size);
    while (success && properties) {
        char *next = strchr(properties, ':');
        if (next)
            *next++ = '\0';
        success = addNameProperty(pattern, properties);
        properties = next;
    }
    free(family);
    if (!success) {
        FcPatternDestroy(pattern);
        return NULL;
    }
    return pattern;
}

/* Library init/teardown. Real fontconfig lazily scans config and font dirs
 * here; this shim discovers fonts on demand through src/font.c, so there is
 * nothing to build up front. Motif's Display.c calls FcInit at display open and
 * FcFini at close when built --with-xft, so both must exist and FcInit must
 * report success or Motif treats the Xft subsystem as unavailable.
 */
FcBool FcInit(void)
{
    return FcTrue;
}

void FcFini(void) {}

static const FcCharSet *patternCharSet(FcPattern *pattern);
static double patternPixelSize(FcPattern *pattern);

typedef enum {
    FAMILY_NAMED,
    FAMILY_SANS,
    FAMILY_SERIF,
    FAMILY_MONO,
} FontFamilyKind;

static FontFamilyKind genericFamily(const char *family)
{
    if (!family || !strcasecmp(family, "sans") ||
        !strcasecmp(family, "sans-serif"))
        return FAMILY_SANS;
    if (!strcasecmp(family, "serif"))
        return FAMILY_SERIF;
    if (!strcasecmp(family, "monospace") || !strcasecmp(family, "fixed"))
        return FAMILY_MONO;
    return FAMILY_NAMED;
}

static Bool familyContains(const char *family, const char *part)
{
    size_t length = strlen(part);
    for (; *family; family++) {
        if (!strncasecmp(family, part, length))
            return True;
    }
    return False;
}

static Bool genericFamilyMatches(FontFamilyKind kind,
                                 const CompatFontFace *face)
{
    if (kind == FAMILY_MONO)
        return face->spacing >= FC_MONO;
    if (kind == FAMILY_NAMED || face->spacing >= FC_MONO)
        return False;
    Bool sans = familyContains(face->family, "sans") ||
                familyContains(face->family, "gothic") ||
                familyContains(face->family, "helvetica") ||
                familyContains(face->family, "arial");
    Bool serif = familyContains(face->family, "serif") ||
                 familyContains(face->family, "times") ||
                 familyContains(face->family, "roman");
    return kind == FAMILY_SANS ? sans : serif && !sans;
}

static FcBool substituteAlias(FcPattern *pattern)
{
    FcChar8 *family;
    if (FcPatternGetString(pattern, FC_FAMILY, 0, &family) != FcResultMatch)
        return FcPatternAddString(pattern, FC_FAMILY,
                                  (const FcChar8 *) "sans-serif");
    switch (genericFamily((const char *) family)) {
    case FAMILY_SANS:
        if (strcasecmp((const char *) family, "sans-serif")) {
            for (int i = 1; FcPatternGetString(pattern, FC_FAMILY, i,
                                               &family) == FcResultMatch;
                 i++) {
                if (!strcasecmp((const char *) family, "sans-serif"))
                    return FcTrue;
            }
            return FcPatternAddString(pattern, FC_FAMILY,
                                      (const FcChar8 *) "sans-serif");
        }
        break;
    case FAMILY_MONO:
        if (FcPatternGetInteger(pattern, FC_SPACING, 0, NULL) ==
            FcResultNoMatch)
            return FcPatternAddInteger(pattern, FC_SPACING, FC_MONO);
        break;
    default:
        break;
    }
    return FcTrue;
}

FcBool FcConfigSubstitute(FcConfig *config, FcPattern *pattern, int kind)
{
    (void) config;
    return pattern && (kind != FcMatchPattern || substituteAlias(pattern));
}

void FcDefaultSubstitute(FcPattern *pattern)
{
    if (!pattern)
        return;
    if (FcPatternGetDouble(pattern, FC_SIZE, 0, NULL) == FcResultNoMatch)
        FcPatternAddInteger(pattern, FC_SIZE, 12);
}

typedef struct {
    FcPattern *pattern;
    const char *file;
    const char *style;
    const FcCharSet *charset;
    int index;
    int weight;
    int slant;
    int width;
    int spacing;
    FontFamilyKind fallbackFamily;
    CompatFallbackFamily probeList; /* Indexes CompatFontFace.probeRank. */
    double pixels;
} FontRequest;

static const char *patternString(FcPattern *pattern, const char *object)
{
    FcChar8 *value;
    return FcPatternGetString(pattern, object, 0, &value) == FcResultMatch
               ? (const char *) value
               : NULL;
}

static FontRequest fontRequest(FcPattern *pattern)
{
    FontRequest request = {
        .pattern = pattern,
        .file = patternString(pattern, FC_FILE),
        .style = patternString(pattern, FC_STYLE),
        .charset = patternCharSet(pattern),
        .index = -1,
        .weight = FC_WEIGHT_REGULAR,
        .slant = FC_SLANT_ROMAN,
        .width = FC_WIDTH_NORMAL,
        .spacing = -1,
        .pixels = patternPixelSize(pattern),
    };
    FcPatternGetInteger(pattern, FC_INDEX, 0, &request.index);
    FcPatternGetInteger(pattern, FC_WEIGHT, 0, &request.weight);
    FcPatternGetInteger(pattern, FC_SLANT, 0, &request.slant);
    FcPatternGetInteger(pattern, FC_WIDTH, 0, &request.width);
    FcPatternGetInteger(pattern, FC_SPACING, 0, &request.spacing);
    CompatFallbackFamily fallback =
        compatFontClassifyFallback(patternString(pattern, FC_FAMILY));
    request.fallbackFamily =
        request.spacing >= FC_MONO || fallback == FALLBACK_MONOSPACE
            ? FAMILY_MONO
        : fallback == FALLBACK_SERIF ? FAMILY_SERIF
                                     : FAMILY_SANS;
    request.probeList =
        request.fallbackFamily == FAMILY_MONO    ? FALLBACK_MONOSPACE
        : request.fallbackFamily == FAMILY_SERIF ? FALLBACK_SERIF
                                                 : FALLBACK_SANS;
    return request;
}

static Bool fileMatches(const FontRequest *request, const CompatFontFace *face)
{
    return (!request->file || !strcmp(request->file, face->filePath)) &&
           (request->index < 0 || request->index == face->index);
}

static unsigned int familyRank(FcPattern *pattern, const CompatFontFace *face)
{
    Bool hasFamily = False;
    unsigned int rank = 0;
    FcChar8 *family;
    while (FcPatternGetString(pattern, FC_FAMILY, (int) rank, &family) ==
           FcResultMatch) {
        hasFamily = True;
        if (!strcasecmp((const char *) family, face->family) ||
            genericFamilyMatches(genericFamily((const char *) family), face))
            return rank;
        rank++;
    }
    if (!hasFamily && genericFamilyMatches(FAMILY_SANS, face))
        return 0;
    return UINT_MAX;
}

#define UNICODE_LIMIT 0x110000u

static FcCharSet faceCharSet(const CompatFontFace *face,
                             const FcCharSet *probed)
{
    return probed ? *probed
                  : (FcCharSet) {.ranges = (CompatFontRange *) face->ranges,
                                 .length = face->rangeCount};
}

/* SDL_ttf exposes point queries. Probe only the requested characters outside
 * the sample so ordinary discovery stays cheap on SDL-only builds. If the file
 * can no longer be opened, retain the coverage already indexed.
 */
static Bool queryFaceCoverage(const CompatFontFace *face,
                              const FcCharSet *requested,
                              FcCharSet **probed)
{
    *probed = NULL;
    if (!face->sampledCoverage || !requested || requested->universal)
        return True;
    TTF_Font *font = NULL;
    FcCharSet base = faceCharSet(face, NULL);
    CharSetIterator iter = {0};
    FcChar32 cp;
    Bool success = True;
    while (charSetNext(requested, &iter, &cp) && cp < UNICODE_LIMIT) {
        if (cp >= COMPAT_FONT_SAMPLE_FIRST && cp < COMPAT_FONT_SAMPLE_LIMIT)
            continue;
        Bool provided;
        if (!compatFontRecallProbe(face, cp, &provided)) {
            if (!font) {
                if (TTF_Init() != 0)
                    break;
                font = xc_TTF_OpenFontIndex(face->filePath, DEFAULT_FONT_SIZE,
                                            face->index);
                if (!font) {
                    TTF_Quit();
                    break;
                }
            }
            provided = xc_TTF_GlyphIsProvidedUcs4(font, cp);
            compatFontRememberProbe(face, cp, provided);
        }
        if (!provided)
            continue;
        if (!*probed)
            *probed = copyCharSet(&base);
        if (!*probed || !FcCharSetAddChar(*probed, cp)) {
            FcCharSetDestroy(*probed);
            *probed = NULL;
            success = False;
            break;
        }
    }
    if (font) {
        TTF_CloseFont(font);
        TTF_Quit();
    }
    return success;
}

static long long missingChars(const FcCharSet *charset,
                              const FcCharSet *available)
{
    long long missing = 0;
    if (!charset || charset->universal)
        return missing;
    size_t pos = 0;
    for (size_t i = 0; i < charset->length; i++) {
        const CompatFontRange *request = &charset->ranges[i];
        missing += 1ll + request->last - request->first;
        while (pos < available->length &&
               available->ranges[pos].last < request->first)
            pos++;
        while (pos < available->length &&
               available->ranges[pos].first <= request->last) {
            const CompatFontRange *range = &available->ranges[pos];
            Uint32 first =
                range->first > request->first ? range->first : request->first;
            Uint32 last =
                range->last < request->last ? range->last : request->last;
            missing -= 1ll + last - first;
            if (range->last >= request->last)
                break;
            pos++;
        }
    }
    return missing;
}

static unsigned int scoreFamily(const FontRequest *request,
                                const CompatFontFace *face)
{
    unsigned int rank = familyRank(request->pattern, face);
    if (rank != UINT_MAX)
        return rank;
    return genericFamilyMatches(request->fallbackFamily, face) ? UINT_MAX - 1
                                                               : UINT_MAX;
}

static double facePixelSize(const CompatFontFace *face, double requested)
{
    if (!face->sizeCount)
        return requested;
    int best = face->pixelSizes[0];
    for (size_t i = 1; i < face->sizeCount; i++) {
        int size = face->pixelSizes[i];
        double distance = requested - size, previous = requested - best;
        if (distance * distance < previous * previous)
            best = size;
    }
    return best;
}

/* Compare lexicographically. Index traversal order breaks equal scores. */
typedef struct {
    long long fields[11];
} FontScore;

static FontScore scoreFont(const FontRequest *request,
                           const CompatFontFace *face,
                           const FcCharSet *coverage)
{
    double pixels = facePixelSize(face, request->pixels);
    return (FontScore) {{
        missingChars(request->charset, coverage),
        scoreFamily(request, face),
        face->source,
        request->style && strcasecmp(request->style, face->style),
        request->spacing < 0
            ? 0
            : llabs((long long) request->spacing - face->spacing),
        llabs((long long) request->slant - face->slant),
        llabs((long long) request->width - face->width),
        llabs((long long) request->weight - face->weight),
        face->probeRank[request->probeList],
        llabs((long long) ((request->pixels - pixels) * 64)),
        !compatFontFaceHasChar(face, 'A'),
    }};
}

static int compareFontScores(const FontScore *a, const FontScore *b)
{
    for (size_t i = 0; i < ARRAY_LENGTH(a->fields); i++) {
        if (a->fields[i] != b->fields[i])
            return a->fields[i] < b->fields[i] ? -1 : 1;
    }
    return 0;
}

static FcPattern *makeFacePattern(const CompatFontFace *face,
                                  const FcCharSet *probed,
                                  FcPattern *request,
                                  const FcObjectSet *os)
{
    FcPattern *pattern =
        request ? FcPatternDuplicate(request) : FcPatternCreate();
    if (!pattern)
        return NULL;

    const struct {
        const char *name;
        FcValue value;
    } properties[] = {
        {FC_FAMILY, {FcTypeString, {.s = (const FcChar8 *) face->family}}},
        {FC_STYLE, {FcTypeString, {.s = (const FcChar8 *) face->style}}},
        {FC_FILE, {FcTypeString, {.s = (const FcChar8 *) face->filePath}}},
        {FC_INDEX, {FcTypeInteger, {.i = face->index}}},
        {FC_WEIGHT, {FcTypeInteger, {.i = face->weight}}},
        {FC_SLANT, {FcTypeInteger, {.i = face->slant}}},
        {FC_WIDTH, {FcTypeInteger, {.i = face->width}}},
        {FC_SPACING, {FcTypeInteger, {.i = face->spacing}}},
        {FC_SCALABLE, {FcTypeBool, {.b = face->scalable}}},
        {FC_OUTLINE, {FcTypeBool, {.b = face->scalable}}},
    };
    for (size_t i = 0; i < ARRAY_LENGTH(properties); i++) {
        if (!includesFontProperty(os, properties[i].name))
            continue;
        FcPatternDel(pattern, properties[i].name);
        if (!FcPatternAdd(pattern, properties[i].name, properties[i].value,
                          FcTrue))
            goto failure;
    }
    if (includesFontProperty(os, FC_FULLNAME)) {
        size_t size = strlen(face->family) + strlen(face->style) + 2;
        char *fullname = malloc(size);
        if (!fullname)
            goto failure;
        snprintf(fullname, size, "%s %s", face->family, face->style);
        FcPatternDel(pattern, FC_FULLNAME);
        FcBool success = FcPatternAddString(pattern, FC_FULLNAME,
                                            (const FcChar8 *) fullname);
        free(fullname);
        if (!success)
            goto failure;
    }
    if (includesFontProperty(os, FC_CHARSET)) {
        FcPatternDel(pattern, FC_CHARSET);
        FcCharSet charset = faceCharSet(face, probed);
        if (!FcPatternAddCharSet(pattern, FC_CHARSET, &charset))
            goto failure;
        pattern->faceCoverage = FcTrue;
    }
    if (includesFontProperty(os, FC_PIXEL_SIZE) &&
        (request || face->sizeCount)) {
        FcPatternDel(pattern, FC_PIXEL_SIZE);
        if (request) {
            if (!FcPatternAddDouble(
                    pattern, FC_PIXEL_SIZE,
                    facePixelSize(face, patternPixelSize(request))))
                goto failure;
        } else {
            for (size_t i = 0; i < face->sizeCount; i++) {
                if (!FcPatternAddDouble(pattern, FC_PIXEL_SIZE,
                                        face->pixelSizes[i]))
                    goto failure;
            }
        }
    }
    return pattern;

failure:
    FcPatternDestroy(pattern);
    return NULL;
}

typedef struct {
    FontRequest request;
    FontScore score;
    const CompatFontFace *best;
    FcCharSet *probed;
    FcPattern *match;
} FontMatch;

static Bool matchFontFace(const CompatFontFace *face, void *data)
{
    FontMatch *match = data;
    if (!fileMatches(&match->request, face))
        return True;
    FcCharSet *probed;
    if (!queryFaceCoverage(face, match->request.charset, &probed))
        return False;
    FcCharSet coverage = faceCharSet(face, probed);
    FontScore score = scoreFont(&match->request, face, &coverage);
    if (!match->best || compareFontScores(&score, &match->score) < 0) {
        FcCharSetDestroy(match->probed);
        match->best = face;
        match->score = score;
        match->probed = probed;
    } else
        FcCharSetDestroy(probed);
    return True;
}

/* XSetFontPath narrows core fonts, not what Xft can fall back on. */
static Bool matchWantsProbes(void *data)
{
    const FontMatch *match = data;
    /* Missing characters, or no face of the family asked for. */
    return !match->best || match->score.fields[0] > 0 ||
           match->score.fields[1] >= UINT_MAX - 1;
}

static Bool finishFontMatch(void *data)
{
    FontMatch *match = data;
    if (!match->best)
        return True;
    match->match = makeFacePattern(match->best, match->probed,
                                   match->request.pattern, NULL);
    return match->match != NULL;
}

FcPattern *FcFontMatch(FcConfig *config, FcPattern *pattern, FcResult *result)
{
    (void) config;
    FontMatch match = {.request = fontRequest(pattern)};
    Bool success =
        pattern && compatFontVisitIndex(matchFontFace, matchWantsProbes,
                                        finishFontMatch, &match);
    FcCharSetDestroy(match.probed);
    if (result)
        *result = pattern && !success ? FcResultOutOfMemory
                  : match.match       ? FcResultMatch
                                      : FcResultNoMatch;
    return match.match;
}

FcObjectSet *FcObjectSetCreate(void)
{
    return calloc(1, sizeof(FcObjectSet));
}

FcBool FcObjectSetAdd(FcObjectSet *os, const char *object)
{
    if (!os || !object)
        return FcFalse;
    if (os->length == os->capacity) {
        if (os->capacity > INT_MAX / 2)
            return FcFalse;
        int capacity = os->capacity ? os->capacity * 2 : 8;
        if ((size_t) capacity > SIZE_MAX / sizeof(char *))
            return FcFalse;
        char **objects =
            realloc(os->objects, sizeof(char *) * (size_t) capacity);
        if (!objects)
            return FcFalse;
        os->objects = objects;
        os->capacity = capacity;
    }
    os->objects[os->length] = xftStrdup(object);
    if (!os->objects[os->length])
        return FcFalse;
    os->length++;
    return FcTrue;
}

/* Object names until a NULL terminator; NULL if any add fails. */
FcObjectSet *FcObjectSetBuild(const char *first, ...)
{
    FcObjectSet *os = FcObjectSetCreate();
    if (!os)
        return NULL;
    va_list ap;
    va_start(ap, first);
    for (const char *o = first; o; o = va_arg(ap, const char *)) {
        if (!FcObjectSetAdd(os, o)) {
            FcObjectSetDestroy(os);
            os = NULL;
            break;
        }
    }
    va_end(ap);
    return os;
}

void FcObjectSetDestroy(FcObjectSet *os)
{
    if (!os)
        return;
    for (int i = 0; i < os->length; i++)
        free(os->objects[i]);
    free(os->objects);
    free(os);
}

static Bool listFaceMatches(const FontRequest *request,
                            const CompatFontFace *face)
{
    if (!fileMatches(request, face))
        return False;
    if (patternString(request->pattern, FC_FAMILY) &&
        familyRank(request->pattern, face) == UINT_MAX)
        return False;
    if (request->style && strcasecmp(request->style, face->style))
        return False;
    const char *const names[] = {FC_WEIGHT, FC_SLANT, FC_WIDTH, FC_SPACING};
    const int values[] = {face->weight, face->slant, face->width,
                          face->spacing};
    for (size_t i = 0; i < ARRAY_LENGTH(names); i++) {
        int requested;
        if (FcPatternGetInteger(request->pattern, names[i], 0, &requested) ==
                FcResultMatch &&
            requested != values[i])
            return False;
    }
    FcBool scalable;
    if (FcPatternGetBool(request->pattern, FC_SCALABLE, 0, &scalable) ==
            FcResultMatch &&
        scalable != face->scalable)
        return False;
    FcBool outline;
    if (FcPatternGetBool(request->pattern, FC_OUTLINE, 0, &outline) ==
            FcResultMatch &&
        outline != face->scalable)
        return False;
    const char *fullname = patternString(request->pattern, FC_FULLNAME);
    if (fullname) {
        size_t family = strlen(face->family);
        if (strncasecmp(fullname, face->family, family) ||
            fullname[family] != ' ' ||
            strcasecmp(fullname + family + 1, face->style))
            return False;
    }
    double pixel;
    if (FcPatternGetDouble(request->pattern, FC_PIXEL_SIZE, 0, &pixel) ==
        FcResultMatch) {
        size_t i = 0;
        while (i < face->sizeCount && face->pixelSizes[i] != pixel)
            i++;
        if (i == face->sizeCount)
            return False;
    }
    return True;
}

static FcFontSet *createFontSet(size_t capacity)
{
    if (capacity > INT_MAX || capacity > SIZE_MAX / sizeof(FcPattern *))
        return NULL;
    FcFontSet *set = calloc(1, sizeof(*set));
    if (set && capacity) {
        set->fonts = malloc(capacity * sizeof(*set->fonts));
        if (!set->fonts) {
            free(set);
            return NULL;
        }
        set->sfont = (int) capacity;
    }
    return set;
}

typedef struct {
    FontRequest request;
    const FcObjectSet *objects;
    Array patterns;
} FontList;

static Bool samePatternEntry(const FcPatternEntry *a, const FcPatternEntry *b)
{
    return !strcmp(a->object, b->object) && entryValueEqual(a, b);
}

/* Faces can agree on every property the object set asked for. */
static Bool patternListed(const Array *patterns, const FcPattern *pattern)
{
    for (size_t i = 0; i < patterns->length; i++) {
        const FcPattern *other = patterns->array[i];
        int j = 0;
        if (other->length != pattern->length)
            continue;
        while (j < pattern->length &&
               samePatternEntry(&other->entries[j], &pattern->entries[j]))
            j++;
        if (j == pattern->length)
            return True;
    }
    return False;
}

static Bool listFontFace(const CompatFontFace *face, void *data)
{
    FontList *list = data;
    if (!listFaceMatches(&list->request, face))
        return True;
    FcCharSet *probed;
    if (!queryFaceCoverage(face, list->request.charset, &probed))
        return False;
    FcCharSet coverage = faceCharSet(face, probed);
    Bool matches = !missingChars(list->request.charset, &coverage);
    FcPattern *pattern =
        matches ? makeFacePattern(face, probed, NULL, list->objects) : NULL;
    FcCharSetDestroy(probed);
    if (!matches)
        return True;
    if (pattern && list->objects && patternListed(&list->patterns, pattern)) {
        FcPatternDestroy(pattern);
        return True;
    }
    if (!pattern || !insertArray(&list->patterns, pattern)) {
        FcPatternDestroy(pattern);
        return False;
    }
    return True;
}

FcFontSet *FcFontList(FcConfig *config, FcPattern *pattern, FcObjectSet *os)
{
    (void) config;
    FontList list = {.request = fontRequest(pattern), .objects = os};
    FcFontSet *set = NULL;
    if (compatFontVisitIndex(listFontFace, NULL, NULL, &list))
        set = createFontSet(list.patterns.length);
    for (size_t i = 0; i < list.patterns.length; i++) {
        FcPattern *face = list.patterns.array[i];
        if (set)
            set->fonts[set->nfont++] = face;
        else
            FcPatternDestroy(face);
    }
    freeArray(&list.patterns);
    return set;
}

typedef struct {
    const CompatFontFace *face;
    FcCharSet *probed;
    FontScore score;
    size_t order;
    Bool selected;
} FontCandidate;

typedef struct {
    FontRequest request;
    Array candidates;
    Bool trim;
    FcCharSet **csp;
    FcFontSet *set;
} FontCatalog;

static Bool collectFontCandidate(const CompatFontFace *face, void *data)
{
    FontCatalog *catalog = data;
    if (!fileMatches(&catalog->request, face))
        return True;
    FcCharSet *probed;
    if (!queryFaceCoverage(face, catalog->request.charset, &probed))
        return False;
    FontCandidate *candidate = malloc(sizeof(*candidate));
    if (!candidate) {
        FcCharSetDestroy(probed);
        return False;
    }
    FcCharSet coverage = faceCharSet(face, probed);
    *candidate = (FontCandidate) {
        .face = face,
        .probed = probed,
        .score = scoreFont(&catalog->request, face, &coverage),
        .order = catalog->candidates.length,
    };
    if (!insertArray(&catalog->candidates, candidate)) {
        FcCharSetDestroy(probed);
        free(candidate);
        return False;
    }
    return True;
}

static int compareFontCandidates(const void *left, const void *right)
{
    const FontCandidate *a = *(void *const *) left;
    const FontCandidate *b = *(void *const *) right;
    int order = compareFontScores(&a->score, &b->score);
    return order ? order : (a->order > b->order) - (a->order < b->order);
}

#define COVERAGE_BYTES (UNICODE_LIMIT / 8)

static Bool addCoverage(unsigned char *coverage, const FcCharSet *charset)
{
    Bool added = False;
    for (size_t i = 0; i < charset->length; i++) {
        const CompatFontRange *range = &charset->ranges[i];
        for (Uint32 cp = range->first; cp <= range->last; cp++) {
            int bit = 1 << (cp % 8);
            if (!(coverage[cp / 8] & bit)) {
                coverage[cp / 8] |= bit;
                added = True;
            }
        }
    }
    return added;
}

static FcCharSet *coverageCharSet(const unsigned char *coverage)
{
    FcCharSet *charset = FcCharSetCreate();
    if (!charset)
        return NULL;
    for (unsigned int byte = 0; byte < COVERAGE_BYTES; byte++) {
        if (!coverage[byte])
            continue;
        for (unsigned int bit = 0; bit < 8; bit++) {
            if ((coverage[byte] & (1 << bit)) &&
                !FcCharSetAddChar(charset, 8 * byte + bit)) {
                FcCharSetDestroy(charset);
                return NULL;
            }
        }
    }
    return charset;
}

static size_t coverRequestedChars(const FcCharSet *requested,
                                  const FcCharSet *available,
                                  unsigned char *pending)
{
    size_t covered = 0;
    CharSetIterator iter = {0};
    FcChar32 cp;
    while (charSetNext(requested, &iter, &cp) && cp < UNICODE_LIMIT) {
        int bit = 1 << (cp % 8);
        if ((pending[cp / 8] & bit) && FcCharSetHasChar(available, cp)) {
            pending[cp / 8] &= ~bit;
            covered++;
        }
    }
    return covered;
}

static Bool appendSortedFace(FcFontSet *set,
                             FontCandidate *candidate,
                             unsigned char *coverage,
                             Bool trim)
{
    candidate->selected = True;
    FcCharSet charset = faceCharSet(candidate->face, candidate->probed);
    Bool added = coverage && addCoverage(coverage, &charset);
    /* An SDL sample cannot establish that the face adds no other glyphs. */
    if (trim && set->nfont && !added && !candidate->face->sampledCoverage)
        return True;
    FcPattern *pattern =
        makeFacePattern(candidate->face, candidate->probed, NULL, NULL);
    if (!pattern)
        return False;
    set->fonts[set->nfont++] = pattern;
    return True;
}

static Bool sortFontCatalog(void *data)
{
    FontCatalog *catalog = data;
    Array *candidates = &catalog->candidates;
    FcFontSet *set = createFontSet(candidates->length);
    if (!set)
        return False;
    const FcCharSet *requested = catalog->request.charset;
    Bool prioritizeCoverage =
        requested && !requested->universal && requested->length;
    unsigned char *pending =
        prioritizeCoverage ? calloc(COVERAGE_BYTES, 1) : NULL;
    unsigned char *coverage =
        catalog->trim || catalog->csp ? calloc(COVERAGE_BYTES, 1) : NULL;
    if ((prioritizeCoverage && !pending) ||
        ((catalog->trim || catalog->csp) && !coverage))
        goto failure;
    if (candidates->length)
        qsort(candidates->array, candidates->length, sizeof(*candidates->array),
              compareFontCandidates);
    if (pending) {
        CharSetIterator iter = {0};
        FcChar32 cp;
        size_t remaining = 0;
        while (charSetNext(requested, &iter, &cp) && cp < UNICODE_LIMIT) {
            pending[cp / 8] |= 1 << (cp % 8);
            remaining++;
        }

        /* Keep the best face first and bring forward remaining faces that cover
         * request characters before the rest of the sorted list.
         */
        for (size_t i = 0; i < candidates->length && remaining; i++) {
            FontCandidate *candidate = candidates->array[i];
            FcCharSet charset = faceCharSet(candidate->face, candidate->probed);
            size_t covered = coverRequestedChars(requested, &charset, pending);
            remaining -= covered;
            if ((!i || covered) &&
                !appendSortedFace(set, candidate, coverage, catalog->trim))
                goto failure;
        }
    }
    for (size_t i = 0; i < candidates->length; i++) {
        FontCandidate *candidate = candidates->array[i];
        if (!candidate->selected &&
            !appendSortedFace(set, candidate, coverage, catalog->trim))
            goto failure;
    }
    if (catalog->csp) {
        *catalog->csp = coverageCharSet(coverage);
        if (!*catalog->csp)
            goto failure;
    }
    free(pending);
    free(coverage);
    catalog->set = set;
    return True;

failure:
    free(pending);
    free(coverage);
    FcFontSetDestroy(set);
    return False;
}

FcFontSet *FcFontSort(FcConfig *config,
                      FcPattern *pattern,
                      FcBool trim,
                      FcCharSet **csp,
                      FcResult *result)
{
    (void) config;
    if (csp)
        *csp = NULL;
    FontCatalog catalog = {
        .request = fontRequest(pattern), .trim = trim, .csp = csp};
    Bool success = compatFontVisitIndex(collectFontCandidate, NULL,
                                        sortFontCatalog, &catalog);
    for (size_t i = 0; i < catalog.candidates.length; i++) {
        FontCandidate *candidate = catalog.candidates.array[i];
        FcCharSetDestroy(candidate->probed);
        free(candidate);
    }
    freeArray(&catalog.candidates);
    if (result)
        *result = !success             ? FcResultOutOfMemory
                  : catalog.set->nfont ? FcResultMatch
                                       : FcResultNoMatch;
    return catalog.set;
}

void FcFontSetDestroy(FcFontSet *set)
{
    if (!set)
        return;
    for (int i = 0; i < set->nfont; i++)
        FcPatternDestroy(set->fonts[i]);
    free(set->fonts);
    free(set);
}

/* Produce the pattern to actually render: the resolved font augmented with the
 * requested size and DPI, matching what real fontconfig returns so the caller
 * opens the font at the size it asked for. config is unused (no config db).
 */
FcPattern *FcFontRenderPrepare(FcConfig *config,
                               FcPattern *pat,
                               FcPattern *font)
{
    (void) config;
    if (!font)
        return NULL;
    FcPattern *result = FcPatternDuplicate(font);
    if (!result || !pat)
        return result;
    FcBool scalable = FcTrue;
    FcPatternGetBool(font, FC_SCALABLE, 0, &scalable);
    double pixel = patternPixelSize(pat);
    double preferred = pixel;
    double option;
    if (!scalable && FcPatternGetDouble(font, FC_PIXEL_SIZE, 0, &preferred) ==
                         FcResultMatch) {
        for (int i = 1; FcPatternGetDouble(font, FC_PIXEL_SIZE, i, &option) ==
                        FcResultMatch;
             i++) {
            double distance = option - pixel;
            double best = preferred - pixel;
            if (distance * distance < best * best)
                preferred = option;
        }
    }
    FcPatternDel(result, FC_PIXEL_SIZE);
    Bool success = FcPatternAddDouble(result, FC_PIXEL_SIZE, preferred);

    /* What only the request says, such as rendering options, carries over.
     * Coverage stays the face's: a request cannot add glyphs to it.
     */
    FcValue present;
    for (int i = 0; i < pat->length && success; i++) {
        const FcPatternEntry *entry = &pat->entries[i];
        if (entry->type != FcTypeCharSet &&
            strcmp(entry->object, FC_PIXEL_SIZE) &&
            FcPatternGet(font, entry->object, 0, &present) != FcResultMatch)
            success = copyPatternEntry(result, entry);
    }
    const char *const fields[] = {FC_SIZE, FC_DPI};
    for (size_t i = 0; i < ARRAY_LENGTH(fields) && success; i++) {
        FcValue value;
        if (FcPatternGet(pat, fields[i], 0, &value) == FcResultMatch) {
            FcPatternDel(result, fields[i]);
            success = FcPatternAdd(result, fields[i], value, FcTrue);
        }
    }
    if (!success) {
        FcPatternDestroy(result);
        return NULL;
    }
    return result;
}

static double patternDoubleField(FcPattern *pattern, const char *field)
{
    double value;
    return FcPatternGetDouble(pattern, field, 0, &value) == FcResultMatch
               ? value
               : -1.0;
}

/* Resolve a font's pixel size the way fontconfig does. An explicit pixelsize is
 * already in device pixels and wins outright. A bare size is in points and must
 * be scaled by the pattern DPI (pixels = points * dpi / 72); passing the point
 * value straight to SDL_ttf as pixels is what made every Xft client here render
 * a font a third too small. XftDefaultSubstitute stamps FC_DPI from the screen
 * resolution, so a client that runs the normal match path lands on the same
 * pixel size a native X server would. Fall back to 96 DPI, the value the compat
 * screen advertises, when no DPI is present.
 */
static double patternPixelSize(FcPattern *pattern)
{
    double pixel = patternDoubleField(pattern, FC_PIXEL_SIZE);
    if (pixel > 0 && pixel <= 256)
        return pixel;
    double point = patternDoubleField(pattern, FC_SIZE);
    if (!(point > 0 && point <= 256))
        point = 12;
    double dpi = patternDoubleField(pattern, FC_DPI);
    if (!(dpi > 0 && dpi <= 2000))
        dpi = 96.0;
    pixel = point * dpi / 72.0;
    return pixel > 256 ? 256 : pixel;
}

static int patternSize(FcPattern *pattern)
{
    int pixels = (int) (patternPixelSize(pattern) + 0.5);
    return pixels < 1 ? 1 : pixels;
}

static const FcCharSet *patternCharSet(FcPattern *pattern)
{
    FcCharSet *charset;
    return FcPatternGetCharSet(pattern, FC_CHARSET, 0, &charset) ==
                   FcResultMatch
               ? charset
               : NULL;
}

/* face is sharedFaceOf(font), found once by a loop over many codepoints: the
 * lookup takes faceLock and walks the list. It is NULL for a font the table
 * does not hold, which faceUseLock accepts.
 */
static FcBool ttfProvidesCodepoint(TTF_Font *font,
                                   SharedFace *face,
                                   FcChar32 codepoint)
{
    if (!font)
        return FcFalse;
    faceUseLock(face);
    FcBool provided = xc_TTF_GlyphIsProvidedUcs4(font, codepoint);
    faceUseUnlock(face);
    return provided ? FcTrue : FcFalse;
}

static FcBool ttfProvidesCharSet(TTF_Font *font, const FcCharSet *charset)
{
    if (!charset || charset->universal || charset->length <= 0)
        return FcTrue;
    CharSetIterator iter = {0};
    FcChar32 cp;
    SharedFace *face = sharedFaceOf(font);
    while (charSetNext(charset, &iter, &cp)) {
        if (!ttfProvidesCodepoint(font, face, cp))
            return FcFalse;
    }
    return FcTrue;
}

static TTF_Font *openFallbackForCharSet(const char *family,
                                        int size,
                                        const FcCharSet *charset,
                                        char **path,
                                        int *index)
{
    *path = NULL;
    if (!charset || charset->universal || charset->length <= 0)
        return compatFontOpenFallbackFace(family, size, NULL, path, index,
                                          &sharedOpener);
    CharSetIterator iter = {0};
    FcChar32 cp;
    while (charSetNext(charset, &iter, &cp)) {
        TTF_Font *font = compatFontOpenFallbackFace(family, size, &cp, path,
                                                    index, &sharedOpener);
        if (ttfProvidesCharSet(font, charset))
            return font;
        if (font)
            closeSharedCandidate(font, NULL);
        free(*path);
        *path = NULL;
    }

    /* No single host font covers the whole requested charset (for example a
     * Latin + CJK mix on a box without a CJK font). Real Xft never refuses the
     * pattern here; it returns a base font and resolves the rest per glyph at
     * draw time. Mirror that and hand back the best-effort family fallback
     * instead of NULL so XftFontOpenPattern stays non-NULL.
     */
    return compatFontOpenFallbackFace(family, size, NULL, path, index,
                                      &sharedOpener);
}

/* *path receives the malloc'd file the returned face was opened from (NULL if
 * unknown); *size the pixel size it was opened at.
 */
static TTF_Font *openFontFromPattern(FcPattern *pattern,
                                     char **path,
                                     int *indexOut,
                                     int *sizeOut,
                                     FcCharSet **indexedCharset,
                                     SharedFace **shared)
{
    *shared = NULL;
    int size = patternSize(pattern);
    const FcCharSet *requested = patternCharSet(pattern);
    *path = NULL;
    *indexOut = 0;
    *sizeOut = size;
    *indexedCharset = NULL;

    /* An explicit file already identifies a face. For a bare request use the
     * shared index, retaining the historical family-fallback size clamp.
     */
    FcPattern *match = NULL;
    FcPattern *selected = pattern;
    if (!patternString(pattern, FC_FILE)) {
        match = FcFontMatch(NULL, pattern, NULL);
        if (match) {
            selected = match;
            FcBool scalable = FcTrue;
            FcPatternGetBool(match, FC_SCALABLE, 0, &scalable);
            size = patternSize(match);
            if (scalable)
                size = compatFontFallbackSize(size);
        }
    }
    const char *file = patternString(selected, FC_FILE);
    if (file) {
        int index = 0;
        FcPatternGetInteger(selected, FC_INDEX, 0, &index);
        SharedFace *face =
            index >= 0 ? acquireSharedFace(file, size, index) : NULL;
        TTF_Font *font = face ? face->ttf : NULL;
        /* Only a face asked for ASCII has to render it. */
        Bool rendersText = False;
        if (font &&
            (selected->faceCoverage || ttfProvidesCharSet(font, requested))) {
            if (requested && !FcCharSetHasChar(requested, 'A')) {
                rendersText = True;
            } else {
                faceUseLock(face);
                rendersText = compatFontCanRenderText(font);
                faceUseUnlock(face);
            }
        }
        if (rendersText) {
            *path = xftStrdup(file);
            if (selected->faceCoverage)
                *indexedCharset = copyCharSet(patternCharSet(selected));
            FcPatternDestroy(match);
            if (!*path) {
                FcCharSetDestroy(*indexedCharset);
                *indexedCharset = NULL;
                releaseSharedFace(face);
                return NULL;
            }
            *indexOut = index;
            *sizeOut = size;
            *shared = face;
            return font;
        }
        if (face)
            releaseSharedFace(face);
    }
    FcPatternDestroy(match);
    *sizeOut = compatFontFallbackSize(size);
    TTF_Font *fallback = openFallbackForCharSet(
        patternString(pattern, FC_FAMILY), *sizeOut, requested, path, indexOut);
    *shared = fallback ? sharedFaceOf(fallback) : NULL;
    return fallback;
}

static FcCharSet *charSetForTtf(TTF_Font *ttf, const FcCharSet *requested)
{
    FcCharSet *charset = FcCharSetCreate();
    if (!charset)
        return NULL;
    SharedFace *face = sharedFaceOf(ttf);
    if (requested && !requested->universal) {
        CharSetIterator iter = {0};
        FcChar32 cp;
        while (charSetNext(requested, &iter, &cp)) {
            if (!ttfProvidesCodepoint(ttf, face, cp))
                continue;
            if (!FcCharSetAddChar(charset, cp)) {
                FcCharSetDestroy(charset);
                return NULL;
            }
        }
        return charset;
    }

    for (FcChar32 c = 0x20; c <= 0x2ff; c++) {
        if (!ttfProvidesCodepoint(ttf, face, c))
            continue;
        if (!FcCharSetAddChar(charset, c)) {
            FcCharSetDestroy(charset);
            return NULL;
        }
    }
    for (FcChar32 c = 0x370; c <= 0x3ff; c++) {
        if (!ttfProvidesCodepoint(ttf, face, c))
            continue;
        if (!FcCharSetAddChar(charset, c)) {
            FcCharSetDestroy(charset);
            return NULL;
        }
    }
    return charset;
}

Bool XftInit(const char *config)
{
    (void) config;
    return TTF_WasInit() || TTF_Init() == 0;
}

int XftGetVersion(void)
{
    return 20399;
}

Bool XftDefaultHasRender(Display *dpy)
{
    (void) dpy;
    return True;
}

void XftDefaultSubstitute(Display *dpy, int screen, FcPattern *pattern)
{
    /* Real Xft seeds FC_DPI from the screen resolution before matching so the
     * point-to-pixel conversion in patternSize uses the same DPI a native
     * server would. Only add it when the client has not pinned one already.
     */
    if (dpy && pattern && screen >= 0 && screen < ScreenCount(dpy) &&
        FcPatternGetDouble(pattern, FC_DPI, 0, NULL) == FcResultNoMatch &&
        FcPatternGetInteger(pattern, FC_DPI, 0, NULL) == FcResultNoMatch) {
        int hmm = DisplayHeightMM(dpy, screen);
        int hpx = DisplayHeight(dpy, screen);
        if (hmm > 0 && hpx > 0) {
            double dpi = (double) hpx * 25.4 / (double) hmm;
            if (dpi > 0 && dpi <= 2000)
                FcPatternAddDouble(pattern, FC_DPI, dpi);
        }
    }
    FcDefaultSubstitute(pattern);
}

FcPattern *XftNameParse(const char *name)
{
    return FcNameParse((const FcChar8 *) name);
}

FcPattern *XftFontMatch(Display *dpy,
                        int screen,
                        FcPattern *pattern,
                        FcResult *result)
{
    (void) dpy;
    (void) screen;
    FcResult status;
    FcPattern *match = FcFontMatch(NULL, pattern, &status);
    if (pattern && status == FcResultNoMatch) {
        match = FcPatternDuplicate(pattern);
        status = match ? FcResultMatch : FcResultOutOfMemory;
    }
    if (result)
        *result = status;
    return match;
}

/* Let go of a face: a shared one drops a reference, any other is closed. */
static void closeFace(TTF_Font *ttf, SharedFace *shared)
{
    if (shared)
        releaseSharedFace(shared);
    else
        TTF_CloseFont(ttf);
}

/* The widest advance of a face, measured once for all who share it. */
static int sharedMaxAdvance(SharedFace *shared,
                            TTF_Font *ttf,
                            const char *path,
                            int index,
                            int size)
{
    if (!shared)
        return compatFontMaxAdvanceForIndex(ttf, path, index, size);
    pthread_mutex_lock(&faceLock);
    int known = shared->maxAdvance;
    pthread_mutex_unlock(&faceLock);
    if (known >= 0)
        return known;
    faceUseLock(shared);
    int measured = compatFontMaxAdvanceForIndex(ttf, path, index, size);
    faceUseUnlock(shared);
    pthread_mutex_lock(&faceLock);
    if (measured >= 0)
        shared->maxAdvance = measured;
    pthread_mutex_unlock(&faceLock);
    return measured;
}

XftFont *XftFontOpenPattern(Display *dpy, FcPattern *pattern)
{
    (void) dpy;
    if (!XftInit(NULL) || !pattern)
        return NULL;
    char *facePath = NULL;
    int faceSize = 0;
    int faceIndex = 0;
    FcCharSet *indexedCharset = NULL;
    SharedFace *shared = NULL;
    TTF_Font *ttf = openFontFromPattern(pattern, &facePath, &faceIndex,
                                        &faceSize, &indexedCharset, &shared);
    if (!ttf) {
        free(facePath);
        return NULL;
    }
    CompatXftFont *font = calloc(1, sizeof(*font));
    if (!font) {
        closeFace(ttf, shared);
        free(facePath);
        FcCharSetDestroy(indexedCharset);
        return NULL;
    }
    pthread_mutex_init(&font->extentsLock, NULL);
    font->ttf = ttf;
    font->face = shared;
    faceUseLock(shared);
    font->public.ascent = TTF_FontAscent(ttf);
    font->public.descent = -TTF_FontDescent(ttf);
    faceUseUnlock(shared);
    font->public.height = font->public.ascent + font->public.descent;

    /* Measure the selected face at its opened size. The fallback uses the
     * scalable face's nominal maximum or the widest glyph SDL_ttf can probe.
     */
    font->public.max_advance_width =
        sharedMaxAdvance(shared, ttf, facePath, faceIndex, faceSize);
    free(facePath);
    font->public.charset = indexedCharset
                               ? indexedCharset
                               : charSetForTtf(ttf, patternCharSet(pattern));
    if (!font->public.charset) {
        closeFace(ttf, shared);
        pthread_mutex_destroy(&font->extentsLock);
        free(font);
        return NULL;
    }

    /* Take a protective reference for clients that destroy the pattern after
     * this call. XftFontClose releases this extra reference as well as the
     * ownership reference transferred to XftFontOpenPattern.
     */
    FcPatternReference(pattern);
    font->patternReferenced = FcTrue;
    font->public.pattern = pattern;
    return &font->public;
}

XftFont *XftFontOpenName(Display *dpy, int screen, const char *name)
{
    (void) screen;
    FcPattern *pattern = FcNameParse((const FcChar8 *) name);
    if (!pattern)
        return NULL;
    XftFont *font = XftFontOpenPattern(dpy, pattern);
    FcPatternDestroy(pattern);
    return font;
}

XftFont *XftFontOpenXlfd(Display *dpy, int screen, const char *xlfd)
{
    if (!xlfd || xlfd[0] != '-')
        return XftFontOpenName(dpy, screen, xlfd);
    FcPattern *pattern = XftXlfdParse(xlfd, FcFalse, FcFalse);
    if (!pattern)
        return NULL;
    XftFont *font = XftFontOpenPattern(dpy, pattern);
    FcPatternDestroy(pattern);
    return font;
}

/* Parse an X Logical Font Description into a pattern (family plus pixel size).
 * XLFD fields are dash-separated: -foundry-family-weight-slant-setwidth-
 * addstyle-pixelsize-pointsize-... A non-XLFD string is taken as a family name.
 * ignore_scalable / complete tune real fontconfig heuristics we do not model.
 */
FcPattern *XftXlfdParse(const char *xlfd_orig,
                        FcBool ignore_scalable,
                        FcBool complete)
{
    (void) ignore_scalable;
    (void) complete;
    FcPattern *pattern = FcPatternCreate();
    if (!pattern)
        return NULL;
    if (!xlfd_orig || xlfd_orig[0] != '-') {
        FcPatternAddString(
            pattern, FC_FAMILY,
            (const FcChar8 *) (xlfd_orig && xlfd_orig[0] ? xlfd_orig : "Sans"));
        return pattern;
    }
    char *copy = xftStrdup(xlfd_orig);
    if (!copy) {
        FcPatternDestroy(pattern);
        return NULL;
    }
    char *tokens[14] = {0};
    int nt = 0;
    tokens[nt++] = copy; /* leading empty field before the first dash */
    for (char *q = copy; *q && nt < 14; q++) {
        if (*q == '-') {
            *q = '\0';
            tokens[nt++] = q + 1;
        }
    }
    const char *family =
        (nt > 2 && tokens[2][0] && strcmp(tokens[2], "*")) ? tokens[2] : "Sans";
    FcPatternAddString(pattern, FC_FAMILY, (const FcChar8 *) family);
    if (nt > 3 && !strcasecmp(tokens[3], "bold"))
        FcPatternAddInteger(pattern, FC_WEIGHT, FC_WEIGHT_BOLD);
    if (nt > 4 && !strcasecmp(tokens[4], "i"))
        FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ITALIC);
    if (nt > 4 && !strcasecmp(tokens[4], "o"))
        FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_OBLIQUE);
    if (nt > 5 && !strcasecmp(tokens[5], "condensed"))
        FcPatternAddInteger(pattern, FC_WIDTH, FC_WIDTH_CONDENSED);
    if (nt > 11 &&
        (!strcasecmp(tokens[11], "m") || !strcasecmp(tokens[11], "c")))
        FcPatternAddInteger(pattern, FC_SPACING, FC_MONO);
    if (nt > 7 && tokens[7][0]) {
        long px = strtol(tokens[7], NULL, 10);
        if (px >= 1 && px <= 256)
            FcPatternAddDouble(pattern, FC_PIXEL_SIZE, (double) px);
    }
    free(copy);
    return pattern;
}

/* Read the object, type and value triples of the Xft varargs calls, up to the
 * NULL that ends them. The arguments are the pattern to match, NULL, the
 * objects to list, NULL.
 */
FcFontSet *XftListFonts(Display *dpy, int screen, ...)
{
    (void) dpy;
    (void) screen;
    FcPattern *pattern = FcPatternCreate();
    FcObjectSet *objects = FcObjectSetCreate();
    Bool success = pattern && objects;
    if (success) {
        va_list ap;
        va_start(ap, screen);
        success = addPatternArguments(pattern, &ap);
        const char *object;
        while (success && (object = va_arg(ap, const char *)))
            success = FcObjectSetAdd(objects, object);
        va_end(ap);
    }

    /* As in Xft, naming no object lists no property. */
    FcFontSet *set = success ? FcFontList(NULL, pattern, objects) : NULL;
    FcObjectSetDestroy(objects);
    FcPatternDestroy(pattern);
    return set;
}

XftFont *XftFontOpen(Display *dpy, int screen, ...)
{
    FcPattern *pattern = FcPatternCreate();
    if (!pattern)
        return NULL;
    va_list ap;
    va_start(ap, screen);
    FcBool ok = addPatternArguments(pattern, &ap);
    va_end(ap);
    XftFont *font = ok ? XftFontOpenPattern(dpy, pattern) : NULL;
    FcPatternDestroy(pattern);
    return font;
}

void XftFontClose(Display *dpy, XftFont *font)
{
    (void) dpy;
    if (!font)
        return;
    CompatXftFont *compat = (CompatXftFont *) font;
    runCacheDropFont(compat);
    closeFace(compat->ttf, compat->face);
    for (int i = 0; i < EXTENTS_CACHE_SIZE; i++)
        free(compat->extents[i].text);
    pthread_mutex_destroy(&compat->extentsLock);
    if (compat->patternReferenced && font->pattern &&
        font->pattern->refcount > 1)
        FcPatternDestroy(font->pattern);
    FcPatternDestroy(font->pattern);
    FcCharSetDestroy(font->charset);
    free(compat);
}

XftDraw *XftDrawCreate(Display *dpy,
                       Drawable drawable,
                       Visual *visual,
                       Colormap colormap)
{
    XftDraw *draw = calloc(1, sizeof(*draw));
    if (!draw)
        return NULL;
    draw->display = dpy;
    draw->drawable = drawable;
    draw->visual = visual;
    draw->colormap = colormap;
    return draw;
}

/* Draw target bound to a 1-bit pixmap rather than a visual. Motif calls this
 * only as a fallback for when XftDrawCreate returns NULL (XmRenderT.c), which
 * this shim's XftDrawCreate never does for a valid drawable, so in practice it
 * is unreachable; it exists so the Motif Xft path links. A mono bitmap has no
 * visual or colormap, matching real XftDrawCreateBitmap.
 */
XftDraw *XftDrawCreateBitmap(Display *dpy, Pixmap bitmap)
{
    return XftDrawCreate(dpy, bitmap, NULL, None);
}

void XftDrawDestroy(XftDraw *draw)
{
    if (!draw)
        return;
    if (draw->gc)
        XFreeGC(draw->display, draw->gc);
    free(draw->clipRects);
    free(draw);
}

void XftDrawChange(XftDraw *draw, Drawable drawable)
{
    if (!draw || draw->drawable == drawable)
        return;
    draw->drawable = drawable;
    /* Creating one again checks that the new drawable can be drawn on. */
    if (draw->gc)
        XFreeGC(draw->display, draw->gc);
    draw->gc = NULL;
}

/* The part of a rectangle that can show: inside the drawable and the extents of
 * the clip. Intersected before narrowing, so a large position or size neither
 * wraps around nor hides it.
 *
 * Returns False when there is none.
 */
static Bool xftVisibleRect(const XftDraw *draw,
                           int64_t x,
                           int64_t y,
                           unsigned int width,
                           unsigned int height,
                           SDL_Rect *out)
{
    TYPE_CHECK(draw->drawable, DRAWABLE, draw->display, False);
    int dw, dh;
    if (!getDrawableSize(draw->drawable, &dw, &dh))
        return False;
    int64_t left = MAX(x, 0), top = MAX(y, 0);
    int64_t right = MIN(x + width, dw), bottom = MIN(y + height, dh);
    if (draw->clipSet) {
        left = MAX(left, draw->clipLeft);
        top = MAX(top, draw->clipTop);
        right = MIN(right, draw->clipRight);
        bottom = MIN(bottom, draw->clipBottom);
    }
    if (left >= right || top >= bottom)
        return False;
    *out = (SDL_Rect) {(int) left, (int) top, (int) (right - left),
                       (int) (bottom - top)};
    return True;
}

/* Replace the clip and take over rects. */
static void xftSetClip(XftDraw *draw,
                       Bool set,
                       int x,
                       int y,
                       XRectangle *rects,
                       int count)
{
    free(draw->clipRects);
    draw->clipRects = rects;
    draw->clipRectCount = count;
    draw->clipSet = set;
    draw->clipOriginX = x;
    draw->clipOriginY = y;
    draw->gcClipStale = True;
    draw->clipLeft = draw->clipTop = INT64_MAX;
    draw->clipRight = draw->clipBottom = INT64_MIN;
    for (int i = 0; i < count; i++) {
        if (!rects[i].width || !rects[i].height)
            continue;
        int64_t left = (int64_t) x + rects[i].x;
        int64_t top = (int64_t) y + rects[i].y;
        draw->clipLeft = MIN(draw->clipLeft, left);
        draw->clipTop = MIN(draw->clipTop, top);
        draw->clipRight = MAX(draw->clipRight, left + rects[i].width);
        draw->clipBottom = MAX(draw->clipBottom, top + rects[i].height);
    }
}

Bool XftDrawSetClipRectangles(XftDraw *draw,
                              int x_origin,
                              int y_origin,
                              const XRectangle *rects,
                              int n)
{
    if (!draw || n < 0 || (n > 0 && !rects) ||
        (size_t) n > SIZE_MAX / sizeof(XRectangle))
        return False;

    /* Build the replacement before touching the live clip so a failed
     * allocation leaves the existing clip intact instead of silently dropping
     * it.
     */
    XRectangle *copy = NULL;
    if (n > 0) {
        size_t size = (size_t) n * sizeof(*copy);
        copy = malloc(size);
        if (!copy)
            return False;
        memcpy(copy, rects, size);
    }
    xftSetClip(draw, True, x_origin, y_origin, copy, n);
    return True;
}

Bool XftDrawSetClip(XftDraw *draw, Region region)
{
    if (!draw)
        return False;
    if (!region) {
        xftSetClip(draw, False, 0, 0, NULL, 0);
        return True;
    }
    if (region->numRects <= 0)
        return XftDrawSetClipRectangles(draw, 0, 0, NULL, 0);
    if (region->numRects > INT_MAX ||
        (size_t) region->numRects > SIZE_MAX / sizeof(XRectangle))
        return False;
    XRectangle *rects = malloc(sizeof(*rects) * (size_t) region->numRects);
    if (!rects)
        return False;
    int count = 0;
    for (long i = 0; i < region->numRects; i++) {
        const BOX *box = &region->rects[i];
        if (box->x1 < box->x2 && box->y1 < box->y2)
            rects[count++] = (XRectangle) {box->x1, box->y1, box->x2 - box->x1,
                                           box->y2 - box->y1};
    }
    xftSetClip(draw, True, 0, 0, rects, count);
    return True;
}

Display *XftDrawDisplay(XftDraw *draw)
{
    return draw ? draw->display : NULL;
}

Drawable XftDrawDrawable(XftDraw *draw)
{
    return draw ? draw->drawable : None;
}

Colormap XftDrawColormap(XftDraw *draw)
{
    return draw ? draw->colormap : None;
}

Visual *XftDrawVisual(XftDraw *draw)
{
    return draw ? draw->visual : NULL;
}

Bool XftColorAllocValue(Display *dpy,
                        Visual *visual,
                        Colormap cmap,
                        const XRenderColor *color,
                        XftColor *result)
{
    (void) dpy;
    (void) visual;
    (void) cmap;
    if (!color || !result)
        return False;
    result->color = *color;
    result->pixel = ((unsigned long) (color->alpha >> 8) << ALPHA_SHIFT) |
                    ((unsigned long) (color->red >> 8) << RED_SHIFT) |
                    ((unsigned long) (color->green >> 8) << GREEN_SHIFT) |
                    ((unsigned long) (color->blue >> 8) << BLUE_SHIFT);
    return True;
}

Bool XftColorAllocName(Display *dpy,
                       Visual *visual,
                       Colormap cmap,
                       const char *name,
                       XftColor *result)
{
    XColor exact;
    XColor screen;
    if (!result || !XAllocNamedColor(dpy, cmap, name, &screen, &exact))
        return False;
    XRenderColor color = {
        .red = exact.red,
        .green = exact.green,
        .blue = exact.blue,
        .alpha = 0xffff,
    };
    return XftColorAllocValue(dpy, visual, cmap, &color, result);
}

void XftColorFree(Display *dpy, Visual *visual, Colormap cmap, XftColor *color)
{
    (void) dpy;
    (void) visual;
    (void) cmap;
    (void) color;
}

static char *copyUtf8(const FcChar8 *string, int len)
{
    if (!string || len < 0)
        return NULL;
    char *copy = malloc((size_t) len + 1);
    if (!copy)
        return NULL;
    memcpy(copy, string, (size_t) len);
    copy[len] = '\0';
    return copy;
}

static int appendUtf8(char *out, int offset, uint32_t codepoint)
{
    /* Substitute U+FFFD for invalid scalars and glyph zero: SDL_ttf takes a C
     * string, where a literal NUL would truncate the text.
     */
    if (codepoint == 0 || (codepoint >= 0xd800 && codepoint <= 0xdfff) ||
        codepoint > 0x10ffff)
        codepoint = 0xfffd;
    return offset + FcUcs4ToUtf8(codepoint, (FcChar8 *) out + offset);
}

static char *utf16ToUtf8(const FcChar16 *string, int len)
{
    if (!string || len < 0 || len > INT_MAX / 4)
        return NULL;
    char *out = malloc((size_t) len * 4 + 1);
    if (!out)
        return NULL;
    int offset = 0;
    for (int i = 0; i < len; i++) {
        uint32_t cp = string[i];

        /* Join a valid high+low surrogate pair; lone halves become U+FFFD in
         * appendUtf8.
         */
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < len &&
            string[i + 1] >= 0xdc00 && string[i + 1] <= 0xdfff) {
            cp = 0x10000 + ((cp - 0xd800) << 10) + (string[i + 1] - 0xdc00);
            i++;
        }
        offset = appendUtf8(out, offset, cp);
    }
    out[offset] = '\0';
    return out;
}

static char *latin1ToUtf8(const FcChar8 *string, int len)
{
    /* A Latin-1 byte encodes to at most three bytes: U+FFFD replaces NUL. */
    if (!string || len < 0 || len > INT_MAX / 3)
        return NULL;
    char *out = malloc((size_t) len * 3 + 1);
    if (!out)
        return NULL;
    int offset = 0;
    for (int i = 0; i < len; i++)
        offset = appendUtf8(out, offset, string[i]);
    out[offset] = '\0';
    return out;
}

/* Encode a run of UCS-4 codepoints (or any unsigned-int glyph indices the
 * caller has already mapped 1:1 to codepoints, see XftCharIndex) to a fresh
 * UTF-8 string. Shared by the FcChar32 / FT_UInt entry points since both source
 * types are unsigned int.
 */
static char *codepointsToUtf8(const unsigned int *codepoints, int len)
{
    if (!codepoints || len < 0 || len > INT_MAX / 4)
        return NULL;
    char *out = malloc((size_t) len * 4 + 1);
    if (!out)
        return NULL;
    int offset = 0;
    for (int i = 0; i < len; i++)
        offset = appendUtf8(out, offset, codepoints[i]);
    out[offset] = '\0';
    return out;
}

static char *utf16BytesToUtf8(const FcChar8 *string, FcEndian endian, int len)
{
    if (!string || len < 0)
        return NULL;
    int chars = len / 2;
    if ((size_t) chars > SIZE_MAX / sizeof(FcChar16))
        return NULL;
    FcChar16 *tmp = malloc(sizeof(FcChar16) * (size_t) chars);
    if (!tmp)
        return NULL;
    for (int i = 0; i < chars; i++) {
        unsigned int a = string[i * 2];
        unsigned int b = string[i * 2 + 1];
        tmp[i] = endian == FcEndianBig ? (FcChar16) ((a << 8) | b)
                                       : (FcChar16) ((b << 8) | a);
    }
    char *out = utf16ToUtf8(tmp, chars);
    free(tmp);
    return out;
}

static SDL_Color sdlColorFromXft(const XftColor *color)
{
    SDL_Color sdl = {
        .r = color ? (Uint8) (color->color.red >> 8) : 0,
        .g = color ? (Uint8) (color->color.green >> 8) : 0,
        .b = color ? (Uint8) (color->color.blue >> 8) : 0,
        .a = color ? (Uint8) (color->color.alpha >> 8) : 255,
    };
    return sdl;
}

/* What a color stores in a drawable without blending it. A bitmap keeps only
 * coverage, so like Xft's own, its ink is the color's alpha. Other shallow
 * depths have nowhere to keep alpha: returns False for a mostly transparent
 * color, which leaves their pixels alone.
 */
static Bool xftStoredPixel(Drawable drawable,
                           const XftColor *color,
                           unsigned long *pixel)
{
    Bool opaque = !color || color->color.alpha >= 0x8000;
    if (drawableDepth(drawable) == 1) {
        *pixel = opaque;
        return True;
    }
    *pixel = color ? color->pixel : 0;
    return opaque || drawableCanBlend(drawable);
}

/* The GC of draw, set to paint color under its clip. NULL if there is nothing
 * to paint.
 */
static GC xftDrawGC(XftDraw *draw, const XftColor *color)
{
    unsigned long pixel;
    if (!xftStoredPixel(draw->drawable, color, &pixel))
        return NULL;
    if (!draw->gc) {
        draw->gc = XCreateGC(draw->display, draw->drawable, 0, NULL);
        if (!draw->gc)
            return NULL;
        draw->gcClipStale = True;
    }
    if (GET_GC(draw->gc)->foreground != pixel)
        XSetForeground(draw->display, draw->gc, pixel);
    if (draw->gcClipStale) {
        if (!draw->clipSet)
            XSetClipMask(draw->display, draw->gc, None);
        else if (!XSetClipRectangles(draw->display, draw->gc, draw->clipOriginX,
                                     draw->clipOriginY, draw->clipRects,
                                     draw->clipRectCount, Unsorted))
            return NULL;
        draw->gcClipStale = False;
    }
    return draw->gc;
}

/* Draw text as a bitmap, like core text, on a drawable without true color. */
static void drawXftInk(XftDraw *draw,
                       const XftColor *color,
                       TTF_Font *font,
                       SharedFace *face,
                       int x,
                       int64_t y,
                       const char *text)
{
    GC gc = xftDrawGC(draw, color);
    if (!gc)
        return;
    renderStatsAdd(RENDER_STAT_RASTERIZATIONS, 1);
    renderStatsAdd(RENDER_STAT_XFT_RASTERIZATIONS, 1);
    faceUseLock(face);
    SDL_Surface *glyphs =
        TTF_RenderUTF8_Blended(font, text, (SDL_Color) {0, 0, 0, 0xff});
    faceUseUnlock(face);
    if (!glyphs)
        return;
    SDL_Rect visible;
    if (!xftVisibleRect(draw, x, y, glyphs->w, glyphs->h, &visible)) {
        SDL_FreeSurface(glyphs);
        return;
    }
    /* The mask sampler needs the unclipped destination to locate its source. */
    SDL_Rect dest = {x, (int) y, glyphs->w, glyphs->h};
    SDL_Renderer *renderer = NULL;
    GET_RENDERER(draw->drawable, renderer);
    if (renderer) {
        ShapeGuard sg;
        shapeGuardBegin(&sg, draw->drawable, renderer, &visible);
        drawTextMask(renderer, gc, draw->drawable, glyphs, &dest, GET_GC(gc));
        if (shapeGuardEnd(&sg))
            presentDrawableRectIfVisible(draw->drawable, &visible);
    }
    SDL_FreeSurface(glyphs);
}

/* The textures of recently drawn runs, so text drawn again is not rasterized
 * and uploaded again. Keyed by renderer, font handle, bytes and color; where
 * the run lands and how it is clipped are not part of the key.
 *
 * A draw uses an entry after unlocking, so each carries a count of users; an
 * entry dropped while in use is unlinked at once and destroyed by its last
 * user. The budget counts 4 bytes a pixel of every cached texture.
 */
enum { RUN_CACHE_SLOTS = 256, RUN_CACHE_MAX_TEXT = 512 };
#define RUN_CACHE_BUDGET ((size_t) 4 << 20)

typedef struct {
    SDL_Renderer *renderer;
    const void *font;
    char *text;
    SDL_Color color;
    SDL_Texture *texture;
    int width, height;
    size_t bytes;
    uint64_t lastUse;
    int users;
    Bool doomed; /* dropped from the table while a draw still holds it */
} RunEntry;

static RunEntry *runCache[RUN_CACHE_SLOTS];
static size_t runCacheBytes;
static uint64_t runCacheClock;
static pthread_mutex_t runLock = PTHREAD_MUTEX_INITIALIZER;

/* A run a draw uses: the texture, and the entry to release afterwards, or NULL
 * when the texture is the draw's own to destroy.
 */
typedef struct {
    SDL_Texture *texture;
    int width, height;
    RunEntry *entry;
} RunTexture;

static void runEntryFree(RunEntry *entry)
{
    if (entry->texture)
        SDL_DestroyTexture(entry->texture);
    free(entry->text);
    free(entry);
}

/* Take slot out of the table; runLock held. */
static void runCacheUnlink(int slot)
{
    RunEntry *entry = runCache[slot];
    runCache[slot] = NULL;
    runCacheBytes -= entry->bytes;
    if (entry->users > 0)
        entry->doomed = True;
    else
        runEntryFree(entry);
}

static void runCacheRelease(RunTexture *run)
{
    if (!run->entry) {
        SDL_DestroyTexture(run->texture);
        return;
    }
    pthread_mutex_lock(&runLock);
    RunEntry *entry = run->entry;
    Bool last = --entry->users == 0 && entry->doomed;
    pthread_mutex_unlock(&runLock);
    if (last)
        runEntryFree(entry);
}

static void runCacheDropRenderer(SDL_Renderer *renderer)
{
    pthread_mutex_lock(&runLock);
    for (int i = 0; i < RUN_CACHE_SLOTS; i++) {
        if (runCache[i] && runCache[i]->renderer == renderer) {
            /* SDL_DestroyRenderer frees the textures itself; a draw still
             * holding the entry must not destroy this one afterwards.
             */
            if (runCache[i]->users > 0)
                runCache[i]->texture = NULL;
            runCacheUnlink(i);
        }
    }
    pthread_mutex_unlock(&runLock);
}

static void runCacheDropFont(const void *font)
{
    pthread_mutex_lock(&runLock);
    for (int i = 0; i < RUN_CACHE_SLOTS; i++) {
        if (runCache[i] && runCache[i]->font == font)
            runCacheUnlink(i);
    }
    pthread_mutex_unlock(&runLock);
}

static Bool sameColor(SDL_Color a, SDL_Color b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

/* The cached texture of a run, with a user counted, or False. */
static Bool runCacheFind(SDL_Renderer *renderer,
                         const void *font,
                         const char *text,
                         SDL_Color color,
                         RunTexture *run)
{
    Bool found = False;
    pthread_mutex_lock(&runLock);
    for (int i = 0; i < RUN_CACHE_SLOTS && !found; i++) {
        RunEntry *entry = runCache[i];
        if (entry && entry->renderer == renderer && entry->font == font &&
            sameColor(entry->color, color) && strcmp(entry->text, text) == 0) {
            entry->lastUse = ++runCacheClock;
            entry->users++;
            *run = (RunTexture) {entry->texture, entry->width, entry->height,
                                 entry};
            found = True;
        }
    }
    pthread_mutex_unlock(&runLock);
    return found;
}

static pthread_once_t runHookOnce = PTHREAD_ONCE_INIT;

/* Without the hook a cached texture could outlive its renderer, so the cache
 * stays off when no slot was free to ask.
 */
static Bool runHookRegistered;

static void registerRunHook(void)
{
    runHookRegistered = registerRendererDestroyHook(runCacheDropRenderer);
}

/* The hook is code of this library: take it out before the library is unloaded,
 * or the next renderer to be destroyed would call into nothing.
 */
__attribute__((destructor)) static void unregisterRunHook(void)
{
    if (runHookRegistered)
        unregisterRendererDestroyHook(runCacheDropRenderer);
}

/* runCacheFind, having first asked to hear when a renderer goes. */
static Bool runCacheFindOrRegister(SDL_Renderer *renderer,
                                   const void *font,
                                   const char *text,
                                   SDL_Color color,
                                   RunTexture *run)
{
    pthread_once(&runHookOnce, registerRunHook);
    return runHookRegistered && runCacheFind(renderer, font, text, color, run);
}

/* Keep run's texture under the key, making room by dropping the least recently
 * used. The entry is counted as used by the caller, which then releases it.
 * Without room or memory the run stays the caller's own.
 */
static void runCacheAdd(SDL_Renderer *renderer,
                        const void *font,
                        const char *text,
                        SDL_Color color,
                        RunTexture *run)
{
    if (!runHookRegistered || run->width <= 0 || run->height <= 0 ||
        strlen(text) > RUN_CACHE_MAX_TEXT)
        return;
    size_t bytes = (size_t) run->width;
    if (bytes > SIZE_MAX / 4 / (size_t) run->height)
        return;
    bytes *= (size_t) run->height * 4;
    if (bytes > RUN_CACHE_BUDGET)
        return;
    RunEntry *entry = calloc(1, sizeof(*entry));
    char *copy = xftStrdup(text);
    if (!entry || !copy) {
        free(entry);
        free(copy);
        return;
    }
    *entry =
        (RunEntry) {renderer,    font,  copy, color, run->texture, run->width,
                    run->height, bytes, 0,    1,     False};
    pthread_mutex_lock(&runLock);
    for (;;) {
        int empty = -1, oldest = -1;
        for (int i = 0; i < RUN_CACHE_SLOTS; i++) {
            if (!runCache[i]) {
                if (empty < 0)
                    empty = i;
            } else if (oldest < 0 ||
                       runCache[i]->lastUse < runCache[oldest]->lastUse) {
                oldest = i;
            }
        }
        if (empty >= 0 && runCacheBytes + bytes <= RUN_CACHE_BUDGET) {
            entry->lastUse = ++runCacheClock;
            runCache[empty] = entry;
            runCacheBytes += bytes;
            break;
        }
        if (oldest < 0) /* nothing left to drop */
            break;
        runCacheUnlink(oldest);
    }
    Bool kept = entry->lastUse != 0;
    pthread_mutex_unlock(&runLock);
    if (!kept) {
        entry->texture = NULL; /* still the draw's */
        runEntryFree(entry);
        return;
    }
    run->entry = entry;
}

static void drawUtf8String(XftDraw *draw,
                           const XftColor *color,
                           XftFont *font,
                           int x,
                           int y,
                           const char *text)
{
    if (!draw || !font || !text)
        return;
    CompatXftFont *compat = (CompatXftFont *) font;
    int64_t top = (int64_t) y - font->ascent;
    SDL_Rect destRect;

    /* Before rendering only the start is known: skip text that begins past all
     * that shows.
     */
    if (!xftVisibleRect(draw, x, top, INT_MAX, INT_MAX, &destRect))
        return;
    if (!drawableCanBlend(draw->drawable)) {
        drawXftInk(draw, color, compat->ttf, compat->face, x, top, text);
        return;
    }
    SDL_Color sdlColor = sdlColorFromXft(color);

    /* Composite the glyph on the GPU instead of reading the destination back
     * for a CPU blend. The previous XGetImage/blendPixel/XPutImage path forced
     * a full-pixmap SDL_RenderReadPixels per glyph (XPutImage re-dirties the
     * readback cache), which dominated typing latency. Uploading the blended
     * glyph as a BLEND texture and letting SDL_RenderCopy alpha-composite it
     * keeps the whole draw in renderer space.
     */
    SDL_Renderer *renderer = NULL;
    GET_RENDERER(draw->drawable, renderer);
    if (!renderer)
        return;
    RunTexture run;
    if (!runCacheFindOrRegister(renderer, compat, text, sdlColor, &run)) {
        renderStatsAdd(RENDER_STAT_RASTERIZATIONS, 1);
        renderStatsAdd(RENDER_STAT_XFT_RASTERIZATIONS, 1);
        faceUseLock(compat->face);
        SDL_Surface *glyphs =
            TTF_RenderUTF8_Blended(compat->ttf, text, sdlColor);
        faceUseUnlock(compat->face);
        if (!glyphs)
            return;
        if (!xftVisibleRect(draw, x, top, glyphs->w, glyphs->h, &destRect)) {
            SDL_FreeSurface(glyphs);
            return;
        }
        SDL_Texture *texture = SDL_CreateTextureFromSurface(renderer, glyphs);
        if (texture) {
            renderStatsAdd(RENDER_STAT_TEXTURES, 1);
            renderStatsAdd(RENDER_STAT_XFT_TEXTURES, 1);
        }
        run = (RunTexture) {texture, glyphs->w, glyphs->h, NULL};
        SDL_FreeSurface(glyphs);
        if (!texture)
            return;
        SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);

        /* TTF_RenderUTF8_Blended already bakes the colour's alpha into the
         * surface pixels (per-glyph coverage * colour alpha) on the SDL_ttf
         * versions this links against, so the texture alpha comes solely from
         * those pixels; an extra SDL_SetTextureAlphaMod(sdlColor.a) would
         * multiply the colour alpha a second time and render translucent text
         * too faintly. The core-font path (font.c) copies the blended texture
         * the same way without an alpha mod.
         */
#if defined(LIBX11_COMPAT_SDL3) || SDL_VERSION_ATLEAST(2, 0, 12)
        if (compatSdlAtLeast(2, 0, 12))
            SDL_SetTextureScaleMode(texture, XC_SCALEMODE_LINEAR);
#endif
        runCacheAdd(renderer, compat, text, sdlColor, &run);
    } else if (!xftVisibleRect(draw, x, top, run.width, run.height,
                               &destRect)) {
        runCacheRelease(&run);
        return;
    }
    SDL_Texture *texture = run.texture;
    int srcX = destRect.x - x;
    int srcY = (int) (destRect.y - top);
    ShapeGuard sg;
    shapeGuardBegin(&sg, draw->drawable, renderer, &destRect);

    GC gc = xftDrawGC(draw, color);
    if (gc)
        copyTextureClipped(renderer, gc, draw->drawable, texture, srcX, srcY,
                           &destRect);

    /* If the post-draw shape composite failed, masked-out pixels may still be
     * on the renderer; skip the present so the next draw recomposes from a
     * fresh baseline rather than flashing stale output (mirrors image.c).
     */
    Bool shapeOk = shapeGuardEnd(&sg);
    runCacheRelease(&run);
    if (shapeOk)
        presentDrawableRectIfVisible(draw->drawable, &destRect);
}

void XftDrawStringUtf8(XftDraw *draw,
                       const XftColor *color,
                       XftFont *font,
                       int x,
                       int y,
                       const FcChar8 *string,
                       int len)
{
    char *text = copyUtf8(string, len);
    drawUtf8String(draw, color, font, x, y, text);
    free(text);
}

void XftDrawString8(XftDraw *draw,
                    const XftColor *color,
                    XftFont *font,
                    int x,
                    int y,
                    const FcChar8 *string,
                    int len)
{
    char *text = latin1ToUtf8(string, len);
    drawUtf8String(draw, color, font, x, y, text);
    free(text);
}

void XftDrawString16(XftDraw *draw,
                     const XftColor *color,
                     XftFont *font,
                     int x,
                     int y,
                     const FcChar16 *string,
                     int len)
{
    char *text = utf16ToUtf8(string, len);
    drawUtf8String(draw, color, font, x, y, text);
    free(text);
}

void XftDrawString32(XftDraw *draw,
                     const XftColor *color,
                     XftFont *font,
                     int x,
                     int y,
                     const FcChar32 *string,
                     int len)
{
    char *text = codepointsToUtf8(string, len);
    drawUtf8String(draw, color, font, x, y, text);
    free(text);
}

void XftDrawStringUtf16(XftDraw *draw,
                        const XftColor *color,
                        XftFont *font,
                        int x,
                        int y,
                        const FcChar8 *string,
                        FcEndian endian,
                        int len)
{
    char *text = utf16BytesToUtf8(string, endian, len);
    drawUtf8String(draw, color, font, x, y, text);
    free(text);
}

static void textExtentsUtf8(XftFont *font,
                            const char *text,
                            XGlyphInfo *extents)
{
    if (!extents)
        return;
    memset(extents, 0, sizeof(*extents));
    if (!font || !text)
        return;
    CompatXftFont *compat = (CompatXftFont *) font;
    int w = 0;
    int h = 0;
    if (!measureUtf8Cached(compat, text, &w, &h))
        return;

    /* XGlyphInfo packs width/height as unsigned short and x/y/xOff/yOff as
     * signed short. SDL_ttf returns int and silently widens; raw casting wraps
     * long strings (advances flip negative) and a client doing layout math sees
     * junk. Clamp to the representable range; downstream consumers see "as wide
     * as it gets" instead of a negative advance.
     */
    if (w < 0)
        w = 0;
    if (h < 0)
        h = 0;
    extents->width = w > 0xffff ? (unsigned short) 0xffff : (unsigned short) w;
    extents->height = h > 0xffff ? (unsigned short) 0xffff : (unsigned short) h;
    extents->xOff = w > 0x7fff ? (short) 0x7fff : (short) w;
    extents->yOff = 0;
}

void XftTextExtentsUtf8(Display *dpy,
                        XftFont *font,
                        const FcChar8 *string,
                        int len,
                        XGlyphInfo *extents)
{
    (void) dpy;
    char *text = copyUtf8(string, len);
    textExtentsUtf8(font, text, extents);
    free(text);
}

void XftTextExtents8(Display *dpy,
                     XftFont *font,
                     const FcChar8 *string,
                     int len,
                     XGlyphInfo *extents)
{
    (void) dpy;
    char *text = latin1ToUtf8(string, len);
    textExtentsUtf8(font, text, extents);
    free(text);
}

void XftTextExtents16(Display *dpy,
                      XftFont *font,
                      const FcChar16 *string,
                      int len,
                      XGlyphInfo *extents)
{
    char *text = utf16ToUtf8(string, len);
    textExtentsUtf8(font, text, extents);
    free(text);
}

void XftTextExtents32(Display *dpy,
                      XftFont *font,
                      const FcChar32 *string,
                      int len,
                      XGlyphInfo *extents)
{
    char *text = codepointsToUtf8(string, len);
    textExtentsUtf8(font, text, extents);
    free(text);
}

void XftTextExtentsUtf16(Display *dpy,
                         XftFont *font,
                         const FcChar8 *string,
                         FcEndian endian,
                         int len,
                         XGlyphInfo *extents)
{
    char *text = utf16BytesToUtf8(string, endian, len);
    textExtentsUtf8(font, text, extents);
    free(text);
}

/* Re-open a font through the same pattern so the returned XftFont is an
 * independently-owned instance with its own refcount on the underlying pattern.
 * Real Xft returns the SAME pointer (it reference-counts XftFont itself); we
 * settle for opening a fresh TTF backing because we don't track XftFont
 * refcounts.
 */
XftFont *XftFontCopy(Display *dpy, XftFont *font)
{
    if (!font || !font->pattern)
        return NULL;
    FcPatternReference(font->pattern);
    XftFont *copy = XftFontOpenPattern(dpy, font->pattern);
    if (!copy)
        FcPatternDestroy(font->pattern);
    return copy;
}

/* Known limitation: the glyph index IS the codepoint, so it round-trips only
 * through XftCharIndex -> XftDrawGlyphs / XftGlyphExtents. It is not a real
 * FreeType glyph id; non-BMP codepoints (e.g. U+1F600) survive that round trip
 * but a raw FreeType id from elsewhere is misread as a codepoint, and invalid
 * values draw U+FFFD.
 *
 * SDL_ttf has no public glyph-index surface; XftCharIndex normally returns a
 * per-font integer the caller passes to XftDrawGlyphs / XftGlyphExtents.
 * Returning the codepoint as-is is a degenerate but valid mapping: our
 * implementation of XftDrawGlyphs / XftGlyphExtents accepts the same int and
 * rebuilds a UTF-8 buffer for the SDL_ttf rasterizer.
 */
FT_UInt XftCharIndex(Display *dpy, XftFont *font, FcChar32 ucs4)
{
    (void) dpy;
    (void) font;
    return (FT_UInt) ucs4;
}

FcBool XftCharExists(Display *dpy, XftFont *font, FcChar32 ucs4)
{
    (void) dpy;
    if (!font)
        return FcFalse;

    /* The synthesized charset only seeds a few default ranges, so it is not a
     * reliable authority on what the rasterizer can draw. A universal charset
     * still short-circuits to FcTrue; otherwise defer to TTF_GlyphIsProvided,
     * which reflects the actual font.
     */
    if (font->charset && font->charset->universal)
        return FcTrue;
    CompatXftFont *compat = (CompatXftFont *) font;
    if (!compat->ttf)
        return FcFalse;
    faceUseLock(compat->face);
    FcBool provided = xc_TTF_GlyphIsProvidedUcs4(compat->ttf, ucs4);
    faceUseUnlock(compat->face);
    return provided ? FcTrue : FcFalse;
}

void XftGlyphExtents(Display *dpy,
                     XftFont *font,
                     const FT_UInt *glyphs,
                     int nglyphs,
                     XGlyphInfo *extents)
{
    (void) dpy;
    char *text = codepointsToUtf8(glyphs, nglyphs);
    textExtentsUtf8(font, text, extents);
    free(text);
}

void XftDrawGlyphs(XftDraw *draw,
                   const XftColor *color,
                   XftFont *font,
                   int x,
                   int y,
                   const FT_UInt *glyphs,
                   int nglyphs)
{
    char *text = codepointsToUtf8(glyphs, nglyphs);
    drawUtf8String(draw, color, font, x, y, text);
    free(text);
}

/* Draw glyphs that each carry their own font and position. Tk uses this to lay
 * out a line that mixes fonts (fallback glyphs). Render one at a time through
 * the single-font path; the runs Tk passes are short.
 */
void XftDrawGlyphFontSpec(XftDraw *draw,
                          const XftColor *color,
                          const XftGlyphFontSpec *glyphs,
                          int len)
{
    if (!draw || !color || !glyphs)
        return;
    for (int i = 0; i < len; i++) {
        FT_UInt glyph = glyphs[i].glyph;
        XftDrawGlyphs(draw, color, glyphs[i].font, glyphs[i].x, glyphs[i].y,
                      &glyph, 1);
    }
}

/* Fill an axis-aligned rectangle under the draw's GC clip. */
void XftDrawRect(XftDraw *draw,
                 const XftColor *color,
                 int x,
                 int y,
                 unsigned int width,
                 unsigned int height)
{
    SDL_Rect rect;
    if (!draw || !color || !xftVisibleRect(draw, x, y, width, height, &rect))
        return;
    GC gc = xftDrawGC(draw, color);
    if (gc)
        fillDrawableRects(draw->display, draw->drawable, gc, &rect, 1);
}

/* Decode the next UTF-8 codepoint in `src`.
 *
 * Returns the number of bytes consumed, or 0 on a malformed lead byte. Mirrors
 * fontconfig's FcUtf8ToUcs4 shape; Xft re-exports the same surface so clients
 * (Xfig, gtk2) link either name.
 */
int XftUtf8ToUcs4(const FcChar8 *src, FcChar32 *dst, int len)
{
    if (!src || !dst || len <= 0)
        return 0;
    unsigned char c = src[0];
    if (c < 0x80) {
        *dst = c;
        return 1;
    }
    int extra;
    FcChar32 cp;
    FcChar32 minCp;
    if ((c & 0xe0) == 0xc0) {
        extra = 1;
        cp = c & 0x1f;
        minCp = 0x80;
    } else if ((c & 0xf0) == 0xe0) {
        extra = 2;
        cp = c & 0x0f;
        minCp = 0x800;
    } else if ((c & 0xf8) == 0xf0) {
        extra = 3;
        cp = c & 0x07;
        minCp = 0x10000;
    } else {
        return 0;
    }
    if (len < 1 + extra)
        return 0;
    for (int i = 0; i < extra; i++) {
        unsigned char cont = src[1 + i];
        if ((cont & 0xc0) != 0x80)
            return 0;
        cp = (cp << 6) | (cont & 0x3f);
    }
    if (cp < minCp || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
        return 0;
    *dst = cp;
    return 1 + extra;
}

int FcUtf8ToUcs4(const FcChar8 *src, FcChar32 *dst, int len)
{
    return XftUtf8ToUcs4(src, dst, len);
}

/* Walk `string` counting UTF-8 codepoints; record the count in *nchar and the
 * minimum UCS bytes-per-character needed to represent the widest codepoint in
 * *wchar. Per fontconfig's FcUtf8Len contract this is 1 for pure ASCII /
 * Latin-1, 2 for the rest of the BMP, and 4 for supplementary planes - never
 * the UTF-8 encoded byte width itself. Clients (Xfig's d_text.c) size
 * wide-buffer allocations off this value so reporting "3 bytes" for a 3-byte
 * UTF-8 sequence that represents a BMP codepoint would over-allocate and could
 * mis-align downstream.
 * Returns FcTrue on success, FcFalse on a malformed sequence.
 */
FcBool XftUtf8Len(const FcChar8 *string, int len, int *nchar, int *wchar)
{
    int countOut = 0;
    FcChar32 maxCp = 0;
    if (!string || len < 0) {
        if (nchar)
            *nchar = 0;
        if (wchar)
            *wchar = 0;
        return FcFalse;
    }
    int i = 0;
    FcBool ok = FcTrue;
    while (i < len) {
        FcChar32 cp = 0;
        int step = XftUtf8ToUcs4(string + i, &cp, len - i);
        if (step <= 0) {
            ok = FcFalse;
            break;
        }
        i += step;
        countOut++;
        if (cp > maxCp)
            maxCp = cp;
    }
    if (nchar)
        *nchar = countOut;
    if (wchar)
        *wchar = maxCp < 0x100 ? 1 : (maxCp < 0x10000 ? 2 : 4);
    return ok;
}
