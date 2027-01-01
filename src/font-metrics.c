/*
 * Face-wide maximum advance of the face SDL_ttf actually opened.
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
 *   - Emscripten links the FreeType port directly for full-font consumers.
 *     The no-font examples compile this unit with XC_NO_FREETYPE because
 *     the Emscripten sysroot can still contain the port's headers.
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

#include <fontconfig/fontconfig.h>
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
#include FT_TRUETYPE_TABLES_H
#ifndef __EMSCRIPTEN__
#include <dlfcn.h>
#endif

typedef struct {
    FT_Error (*initFreeType)(FT_Library *);
    FT_Error (*doneFreeType)(FT_Library);
    FT_Error (*newFace)(FT_Library, const char *, FT_Long, FT_Face *);
    FT_Error (*setPixelSizes)(FT_Face, FT_UInt, FT_UInt);
    FT_Error (*doneFace)(FT_Face);
    FT_Error (*selectCharmap)(FT_Face, FT_Encoding);
    FT_ULong (*firstChar)(FT_Face, FT_UInt *);
    FT_ULong (*nextChar)(FT_Face, FT_ULong, FT_UInt *);
    void *(*sfntTable)(FT_Face, FT_Sfnt_Tag);
} XcFt;

#ifdef __EMSCRIPTEN__
static void *xcFtOpen(XcFt *ft)
{
    ft->initFreeType = FT_Init_FreeType;
    ft->doneFreeType = FT_Done_FreeType;
    ft->newFace = FT_New_Face;
    ft->setPixelSizes = FT_Set_Pixel_Sizes;
    ft->doneFace = FT_Done_Face;
    ft->selectCharmap = FT_Select_Charmap;
    ft->firstChar = FT_Get_First_Char;
    ft->nextChar = FT_Get_Next_Char;
    ft->sfntTable = FT_Get_Sfnt_Table;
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
    *(void **) &ft->selectCharmap = dlsym(h, "FT_Select_Charmap");
    *(void **) &ft->firstChar = dlsym(h, "FT_Get_First_Char");
    *(void **) &ft->nextChar = dlsym(h, "FT_Get_Next_Char");
    *(void **) &ft->sfntTable = dlsym(h, "FT_Get_Sfnt_Table");
    if (!ft->initFreeType || !ft->doneFreeType || !ft->newFace ||
        !ft->setPixelSizes || !ft->doneFace || !ft->selectCharmap ||
        !ft->firstChar || !ft->nextChar || !ft->sfntTable) {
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

struct CompatFontMetadata {
    XcFt ft;
    void *handle;
    FT_Library library;
};

CompatFontMetadata *compatFontMetadataOpen(void)
{
    if (getenv("LIBX11_COMPAT_NO_FREETYPE"))
        return NULL;
    CompatFontMetadata *metadata = malloc(sizeof(*metadata));
    if (!metadata)
        return NULL;
    metadata->handle = xcFtOpen(&metadata->ft);
    if (!metadata->handle || metadata->ft.initFreeType(&metadata->library)) {
        if (metadata->handle)
            xcFtClose(metadata->handle);
        free(metadata);
        return NULL;
    }
    return metadata;
}

void compatFontMetadataClose(CompatFontMetadata *metadata)
{
    if (!metadata)
        return;
    metadata->ft.doneFreeType(metadata->library);
    xcFtClose(metadata->handle);
    free(metadata);
}

static int fontWeight(unsigned int weight)
{
    static const int weights[] = {
        FC_WEIGHT_THIN,    FC_WEIGHT_EXTRALIGHT, FC_WEIGHT_LIGHT,
        FC_WEIGHT_REGULAR, FC_WEIGHT_MEDIUM,     FC_WEIGHT_DEMIBOLD,
        FC_WEIGHT_BOLD,    FC_WEIGHT_EXTRABOLD,  FC_WEIGHT_BLACK,
    };
    if (weight <= 100)
        return weights[0];
    if (weight >= 900)
        return weights[8];
    unsigned int base = weight / 100 - 1;
    return weights[base] +
           (weights[base + 1] - weights[base]) * (int) (weight % 100) / 100;
}

static Bool visitMetadataFace(XcFt *ft,
                              FT_Face face,
                              CompatFontFace *entry,
                              Bool (*visit)(const CompatFontFace *, void *),
                              void *data)
{
    entry->family = face->family_name ? face->family_name : "";
    entry->style = face->style_name ? face->style_name : "Regular";
    entry->weight = face->style_flags & FT_STYLE_FLAG_BOLD ? FC_WEIGHT_BOLD
                                                           : FC_WEIGHT_REGULAR;
    entry->slant = face->style_flags & FT_STYLE_FLAG_ITALIC ? FC_SLANT_ITALIC
                                                            : FC_SLANT_ROMAN;
    if (strstr(entry->style, "Oblique"))
        entry->slant = FC_SLANT_OBLIQUE;
    entry->width = FC_WIDTH_NORMAL;
    entry->spacing = FT_IS_FIXED_WIDTH(face) ? FC_MONO : FC_PROPORTIONAL;
    entry->scalable = !!FT_IS_SCALABLE(face);

    const TT_OS2 *os2 = ft->sfntTable(face, FT_SFNT_OS2);
    if (os2 && os2->version != 0xffff) {
        static const int widths[] = {
            FC_WIDTH_ULTRACONDENSED, FC_WIDTH_EXTRACONDENSED,
            FC_WIDTH_CONDENSED,      FC_WIDTH_SEMICONDENSED,
            FC_WIDTH_NORMAL,         FC_WIDTH_SEMIEXPANDED,
            FC_WIDTH_EXPANDED,       FC_WIDTH_EXTRAEXPANDED,
            FC_WIDTH_ULTRAEXPANDED,
        };
        if (os2->usWeightClass)
            entry->weight = fontWeight(os2->usWeightClass);
        if (os2->usWidthClass >= 1 && os2->usWidthClass <= 9)
            entry->width = widths[os2->usWidthClass - 1];
        if (os2->version >= 4 && (os2->fsSelection & (1 << 9)))
            entry->slant = FC_SLANT_OBLIQUE;
    }

    CompatFontRange *ranges = NULL;
    size_t rangeCount = 0, capacity = 0;
    if (!ft->selectCharmap(face, FT_ENCODING_UNICODE)) {
        FT_UInt glyph;
        for (FT_ULong cp = ft->firstChar(face, &glyph); glyph && cp <= 0x10ffff;
             cp = ft->nextChar(face, cp, &glyph)) {
            if (rangeCount && cp == ranges[rangeCount - 1].last + 1) {
                ranges[rangeCount - 1].last = (Uint32) cp;
                continue;
            }
            if (rangeCount == capacity) {
                capacity = capacity ? capacity * 2 : 32;
                CompatFontRange *grown =
                    realloc(ranges, capacity * sizeof(*ranges));
                if (!grown) {
                    free(ranges);
                    return False;
                }
                ranges = grown;
            }
            ranges[rangeCount++] = (CompatFontRange) {(Uint32) cp, (Uint32) cp};
        }
    }
    int *sizes = NULL;
    if (!entry->scalable && face->num_fixed_sizes > 0) {
        sizes = calloc((size_t) face->num_fixed_sizes, sizeof(*sizes));
        if (!sizes) {
            free(ranges);
            return False;
        }
        for (int i = 0; i < face->num_fixed_sizes; i++)
            sizes[i] = (int) (face->available_sizes[i].y_ppem / 64);
    }
    entry->ranges = ranges;
    entry->rangeCount = rangeCount;
    entry->pixelSizes = sizes;
    entry->sizeCount = sizes ? (size_t) face->num_fixed_sizes : 0;
    Bool success = visit(entry, data);
    free(sizes);
    free(ranges);
    return success;
}

Bool compatFontMetadataRead(CompatFontMetadata *metadata,
                            const char *path,
                            Bool (*visit)(const CompatFontFace *, void *),
                            void *data)
{
    XcFt *ft = &metadata->ft;
    FT_Long count = 1;
    for (int index = 0; index < count && index <= 0xffff; index++) {
        FT_Face face;
        if (ft->newFace(metadata->library, path, index, &face))
            continue;
        count = XC_TTF_HAS_FACE_INDEX ? face->num_faces : 1;
        CompatFontFace entry = {.filePath = path, .index = index};
        Bool success = visitMetadataFace(ft, face, &entry, visit, data);
        ft->doneFace(face);
        if (!success)
            return False;
    }
    return True;
}

/* Returns the FreeType max advance in pixels (> 0), or 0 when unavailable. */
static int freetypeMaxAdvance(const char *path, int index, int size)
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
        /* A bitmap-only face may reject the size and use the fallback. */
        if (ft.newFace(lib, path, index, &face) == 0) {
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
CompatFontMetadata *compatFontMetadataOpen(void)
{
    return NULL;
}

void compatFontMetadataClose(CompatFontMetadata *metadata)
{
    (void) metadata;
}

Bool compatFontMetadataRead(CompatFontMetadata *metadata,
                            const char *path,
                            Bool (*visit)(const CompatFontFace *, void *),
                            void *data)
{
    (void) metadata;
    (void) path;
    (void) visit;
    (void) data;
    return False;
}

static int freetypeMaxAdvance(const char *path, int index, int size)
{
    (void) path;
    (void) index;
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
 * relative to the beginning of the file.
 */
static int sfntAdvance(FILE *file, long length, int index, int size)
{
    unsigned char header[16];
    uint64_t directory = 0;
    if (!readFontBytes(file, length, 0, header, 12))
        return 0;
    if (memcmp(header, "ttcf", 4) == 0) {
        if ((uint32_t) index >= sfntU32(header + 8) ||
            !readFontBytes(file, length, 12 + 4ull * (unsigned int) index,
                           header, 4))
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

static int sfntMaxAdvance(const char *path, int index, int size)
{
    if (!path || size <= 0)
        return 0;
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    int advance = length >= 0 ? sfntAdvance(file, length, index, size) : 0;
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

int compatFontMaxAdvanceForIndex(TTF_Font *font,
                                 const char *path,
                                 int index,
                                 int size)
{
    if (!font)
        return 0;
    int advance = freetypeMaxAdvance(path, index, size);
    if (!advance)
        advance = sfntMaxAdvance(path, index, size);
    return advance > 0 ? advance : scanMaxAdvance(font);
}

int compatFontMaxAdvance(TTF_Font *font, const char *path, int size)
{
    return compatFontMaxAdvanceForIndex(font, path, 0, size);
}
