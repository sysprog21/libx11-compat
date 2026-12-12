/* Face-wide maximum advance of the face SDL_ttf actually opened.
 *
 * Neither SDL2_ttf nor SDL3_ttf exposes its FT_Face, so FreeType's
 * face->size->metrics.max_advance (the value real Xft reports as
 * max_advance_width) is unreachable from a TTF_Font. The caller therefore
 * passes the file path the face was opened from and we re-open exactly that
 * file at the same pixel size through FreeType. That is exact for every glyph
 * in the face, including unmapped ones, with no code-point range limit.
 *
 * FreeType stays optional so the SDL2 wrapper shims and the freetype-free wasm
 * build keep their dependency story:
 *   - Native builds compile against the FreeType headers when they are found
 *     (__has_include) but resolve the library with dlopen at run time, so
 *     libX11 gains no link-time dependency and a host without libfreetype
 *     degrades instead of failing to load.
 *   - Emscripten links the FreeType port directly when the port is enabled;
 *     with the port filtered out (nofont build) the headers are absent and the
 *     fallback below is used.
 *
 * -DXC_NO_FREETYPE forces the fallback at build time; setting the environment
 * variable LIBX11_COMPAT_NO_FREETYPE (any value) forces it at run time, which
 * is how the tests exercise the fallback on a host that has FreeType.
 *
 * For scalable SFNTs, the fallback scales and rounds the nominal advance
 * declared by the selected face. Other formats use the widest advance SDL_ttf
 * reports over the available scan range.
 */
#include "font.h"
#include "sdl-ttf-compat.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_include) && !defined(XC_NO_FREETYPE)
#if __has_include(<ft2build.h>)
#define XC_HAVE_FREETYPE_HEADERS 1
#endif
#endif

#ifdef XC_HAVE_FREETYPE_HEADERS
#include <ft2build.h>
#include FT_FREETYPE_H
#ifndef __EMSCRIPTEN__
#include <dlfcn.h>
#endif

typedef struct {
    FT_Error (*initFreeType)(FT_Library *);
    FT_Error (*doneFreeType)(FT_Library);
    FT_Error (*newFace)(FT_Library, const char *, FT_Long, FT_Face *);
    FT_Error (*setPixelSizes)(FT_Face, FT_UInt, FT_UInt);
    FT_Error (*doneFace)(FT_Face);
} XcFt;

#ifdef __EMSCRIPTEN__
static void *xcFtOpen(XcFt *ft)
{
    ft->initFreeType = FT_Init_FreeType;
    ft->doneFreeType = FT_Done_FreeType;
    ft->newFace = FT_New_Face;
    ft->setPixelSizes = FT_Set_Pixel_Sizes;
    ft->doneFace = FT_Done_Face;
    return ft;
}
static void xcFtClose(void *handle)
{
    (void) handle;
}
#else
static void *xcFtOpen(XcFt *ft)
{
    static const char *const names[] = {
        "libfreetype.so.6",
        "libfreetype.6.dylib",
        "libfreetype.dylib",
        "libfreetype.so",
#ifdef __APPLE__
        "/opt/homebrew/lib/libfreetype.6.dylib",
        "/usr/local/lib/libfreetype.6.dylib",
        "/opt/X11/lib/libfreetype.6.dylib",
#endif
    };
    void *h = NULL;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]) && !h; i++)
        h = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
    if (!h)
        return NULL;
    /* Function-pointer casts through dlsym are the POSIX-sanctioned idiom. */
    *(void **) &ft->initFreeType = dlsym(h, "FT_Init_FreeType");
    *(void **) &ft->doneFreeType = dlsym(h, "FT_Done_FreeType");
    *(void **) &ft->newFace = dlsym(h, "FT_New_Face");
    *(void **) &ft->setPixelSizes = dlsym(h, "FT_Set_Pixel_Sizes");
    *(void **) &ft->doneFace = dlsym(h, "FT_Done_Face");
    if (!ft->initFreeType || !ft->doneFreeType || !ft->newFace ||
        !ft->setPixelSizes || !ft->doneFace) {
        dlclose(h);
        return NULL;
    }
    return h;
}
static void xcFtClose(void *handle)
{
    dlclose(handle);
}
#endif

/* Returns the FreeType max advance in pixels (> 0), or 0 when unavailable. */
static int freetypeMaxAdvance(const char *path, int size)
{
    if (!path || size <= 0 || getenv("LIBX11_COMPAT_NO_FREETYPE"))
        return 0;
    XcFt ft;
    void *handle = xcFtOpen(&ft);
    if (!handle)
        return 0;
    int result = 0;
    FT_Library lib;
    if (ft.initFreeType(&lib) == 0) {
        FT_Face face;
        /* Face index 0 and FT_Set_Pixel_Sizes match what TTF_OpenFont does. A
         * bitmap-only face that rejects the size simply yields 0 -> fallback.
         */
        if (ft.newFace(lib, path, 0, &face) == 0) {
            if (ft.setPixelSizes(face, 0, (FT_UInt) size) == 0 && face->size) {
                FT_Pos units = face->size->metrics.max_advance;
                FT_Pos adv = units / 64 + (units % 64 > 0);
                if (adv > 0 && adv <= INT_MAX)
                    result = (int) adv;
            }
            ft.doneFace(face);
        }
        ft.doneFreeType(lib);
    }
    xcFtClose(handle);
    return result;
}
#else
static int freetypeMaxAdvance(const char *path, int size)
{
    (void) path;
    (void) size;
    return 0;
}
#endif

static unsigned int sfntU16(const unsigned char *p)
{
    return ((unsigned int) p[0] << 8) | p[1];
}

static uint32_t sfntU32(const unsigned char *p)
{
    return ((uint32_t) sfntU16(p) << 16) | sfntU16(p + 2);
}

static int readFontBytes(FILE *file,
                         long length,
                         uint64_t offset,
                         void *bytes,
                         size_t count)
{
    return offset <= (uint64_t) length && count <= (uint64_t) length - offset &&
           fseek(file, (long) offset, SEEK_SET) == 0 &&
           fread(bytes, 1, count, file) == count;
}

/* OpenType head.unitsPerEm and hhea.advanceWidthMax are face-wide design
 * metrics. For a collection, SDL_ttf opens face zero and table offsets are
 * relative to the beginning of the file. */
static int sfntAdvance(FILE *file, long length, int size)
{
    unsigned char header[16];
    uint64_t directory = 0;
    if (!readFontBytes(file, length, 0, header, 12))
        return 0;
    if (memcmp(header, "ttcf", 4) == 0) {
        if (!sfntU32(header + 8) || !readFontBytes(file, length, 12, header, 4))
            return 0;
        directory = sfntU32(header);
        if (!readFontBytes(file, length, directory, header, 12))
            return 0;
    }
    if (sfntU32(header) != 0x00010000 && memcmp(header, "OTTO", 4) != 0 &&
        memcmp(header, "true", 4) != 0)
        return 0;

    unsigned int tables = sfntU16(header + 4);
    if (directory + 12 + 16u * tables > (uint64_t) length)
        return 0;
    unsigned int units = 0, advance = 0;
    int outlines = 0;
    for (unsigned int i = 0; i < tables && !(units && advance && outlines);
         ++i) {
        unsigned char data[20];
        if (!readFontBytes(file, length, directory + 12 + 16u * i, header, 16))
            return 0;
        uint32_t offset = sfntU32(header + 8), bytes = sfntU32(header + 12);
        if ((uint64_t) offset + bytes > (uint64_t) length)
            return 0;
        if (memcmp(header, "head", 4) == 0 && bytes >= 54 &&
            readFontBytes(file, length, offset, data, 20))
            units = sfntU16(data + 18);
        else if (memcmp(header, "hhea", 4) == 0 && bytes >= 36 &&
                 readFontBytes(file, length, offset, data, 12))
            advance = sfntU16(data + 10);
        else if (memcmp(header, "glyf", 4) == 0 ||
                 memcmp(header, "CFF ", 4) == 0 ||
                 memcmp(header, "CFF2", 4) == 0)
            outlines = 1;
    }
    /* FreeType exposes max_advance_width as an FT_Short. */
    if (!outlines || units < 16 || units > 16384 || advance > INT16_MAX)
        return 0;

    /* Match FreeType's scalable size metrics: form a 16.16 scale from the
     * requested 26.6 width, round the scaled advance to 26.6, then to pixels.
     */
    uint64_t scale = ((uint64_t) size * 64 * 65536 + units / 2) / units;
    uint64_t scaled = (advance * scale + 32768) / 65536;
    uint64_t pixels = (scaled + 32) / 64;
    return pixels <= INT_MAX ? (int) pixels : 0;
}

static int sfntMaxAdvance(const char *path, int size)
{
    if (!path || size <= 0)
        return 0;
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    int advance = length >= 0 ? sfntAdvance(file, length, size) : 0;
    fclose(file);
    return advance;
}

#ifdef LIBX11_COMPAT_SDL3
#define SCAN_LIMIT 0x30000u
#else
#define SCAN_LIMIT 0x10000u
#endif

static int scanMaxAdvance(TTF_Font *font)
{
    int widest = 0;
    for (Uint32 cp = 0; cp < SCAN_LIMIT; cp++) {
        if (!xc_TTF_GlyphIsProvidedUcs4(font, cp))
            continue;
        int advance;
        if (TTF_GlyphMetrics(font, cp, NULL, NULL, NULL, NULL, &advance) != 0)
            continue;
        if (advance > widest)
            widest = advance;
    }
    return widest;
}

int compatFontMaxAdvance(TTF_Font *font, const char *path, int size)
{
    if (!font)
        return 0;
    int advance = freetypeMaxAdvance(path, size);
    if (!advance)
        advance = sfntMaxAdvance(path, size);
    return advance > 0 ? advance : scanMaxAdvance(font);
}
