#include <X11/Xft/Xft.h>
#include <X11/Xlib.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "font.h"

#if defined(__has_include) && !defined(XC_NO_FREETYPE)
#if __has_include(<ft2build.h>)
#include <ft2build.h>
#include FT_FREETYPE_H
#include <dlfcn.h>
#define HAVE_FT 1
#endif
#endif

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                      \
        }                                                                  \
    } while (0)

static int width32(Display *d, XftFont *f, FcChar32 cp)
{
    XGlyphInfo e;
    XftTextExtents32(d, f, &cp, 1, &e);
    return e.xOff;
}

/* Pure advance of one glyph. XftTextExtents32 reports SDL_ttf's string width,
 * which also counts ink overhang before the first glyph and after the last, so
 * sandwich the glyph between spaces (which have none) and subtract the width of
 * two bare spaces.
 */
static int advance32(Display *d, XftFont *f, FcChar32 cp)
{
    FcChar32 three[3] = {0x20, cp, 0x20}, two[2] = {0x20, 0x20};
    XGlyphInfo a, b;
    XftTextExtents32(d, f, three, 3, &a);
    XftTextExtents32(d, f, two, 2, &b);
    return a.xOff - b.xOff;
}

#ifdef HAVE_FT
/* Independent reference: face->size->metrics.max_advance for file at size, via
 * a separately dlopen'd libfreetype.
 *
 * Returns -1 when FreeType is absent at run time.
 */
static int reference_max_advance(const char *path, int size)
{
    /* Keep these runtime locations in sync with src/font-metrics.c. */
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
        return -1;
    FT_Error (*init)(FT_Library *) =
        (FT_Error (*)(FT_Library *)) dlsym(h, "FT_Init_FreeType");
    FT_Error (*newf)(FT_Library, const char *, FT_Long, FT_Face *) =
        (FT_Error (*)(FT_Library, const char *, FT_Long, FT_Face *)) dlsym(
            h, "FT_New_Face");
    FT_Error (*setp)(FT_Face, FT_UInt, FT_UInt) = (FT_Error (*)(
        FT_Face, FT_UInt, FT_UInt)) dlsym(h, "FT_Set_Pixel_Sizes");
    FT_Error (*donef)(FT_Face) =
        (FT_Error (*)(FT_Face)) dlsym(h, "FT_Done_Face");
    FT_Error (*donelib)(FT_Library) =
        (FT_Error (*)(FT_Library)) dlsym(h, "FT_Done_FreeType");
    int out = -1;
    FT_Library lib = NULL;
    FT_Face face = NULL;
    if (init && newf && setp && donef && donelib && init(&lib) == 0 &&
        newf(lib, path, 0, &face) == 0 && setp(face, 0, size) == 0)
        out = (int) ((face->size->metrics.max_advance + 63) >> 6);
    if (face)
        donef(face);
    if (lib)
        donelib(lib);
    dlclose(h);
    return out;
}

static int check_width(Display *d,
                       const char *path,
                       int size,
                       int ref,
                       int force_fallback)
{
    FcPattern *pattern = FcPatternCreate();
    CHECK(pattern != NULL);
    CHECK(FcPatternAddString(pattern, FC_FILE, (const FcChar8 *) path));
    CHECK(FcPatternAddDouble(pattern, FC_PIXEL_SIZE, size));
    if (force_fallback)
        CHECK(setenv("LIBX11_COMPAT_NO_FREETYPE", "1", 1) == 0);
    XftFont *font = XftFontOpenPattern(d, pattern);
    if (force_fallback)
        CHECK(unsetenv("LIBX11_COMPAT_NO_FREETYPE") == 0);
    if (!font) {
        FcPatternDestroy(pattern);
        fprintf(stderr, "FAIL cannot open %s at %d px\n", path, size);
        return 1;
    }
    int advance = font->max_advance_width;
    XftFontClose(d, font);
    if (advance == ref)
        return 0;
    fprintf(stderr, "FAIL %s at %d px: %s advance %d, expected %d\n", path,
            size, force_fallback ? "fallback" : "FreeType", advance, ref);
    return 1;
}

/* The two standalone TrueType signatures have the same table directory. Make a
 * temporary legacy Apple face from the proportional system font.
 */
static int test_apple_signature(Display *d, const char *path)
{
    FILE *input = fopen(path, "rb");
    CHECK(input != NULL);
    unsigned char buf[8192];
    int is_truetype =
        fread(buf, 1, 4, input) == 4 &&
        (memcmp(buf, "\0\1\0\0", 4) == 0 || memcmp(buf, "true", 4) == 0);
    if (!is_truetype) {
        fclose(input);
        puts("  no standalone TrueType source for Apple signature check");
        return 0;
    }

    char fixture[] = "/tmp/libx11-apple-sfnt-XXXXXX";
    int fd = mkstemp(fixture);
    FILE *output = fd >= 0 ? fdopen(fd, "wb") : NULL;
    int ok = output && fwrite("true", 1, 4, output) == 4;
    for (size_t n; ok && (n = fread(buf, 1, sizeof(buf), input)) != 0;)
        ok = fwrite(buf, 1, n, output) == n;
    ok = ok && !ferror(input);
    fclose(input);
    if (output)
        ok = fclose(output) == 0 && ok;
    else if (fd >= 0)
        close(fd);

    int rc = 1;
    if (ok) {
        int ref = reference_max_advance(fixture, 14);
        rc = ref > 0 ? check_width(d, fixture, 14, ref, 1) : 1;
    }
    if (fd >= 0)
        unlink(fixture);
    if (!rc)
        puts("  Apple true fallback agrees with FreeType");
    else
        fputs("FAIL Apple true SFNT fixture or fallback\n", stderr);
    return rc;
}
#endif

static int test_exactness(Display *d, const char *name)
{
    CHECK(compatFontMaxAdvance(NULL, "/nonexistent", 12) == 0);
    int require_freetype = getenv("LIBX11_COMPAT_REQUIRE_FREETYPE") != NULL;
#ifdef HAVE_FT
    /* The in-tree fontconfig does not resolve files, so probe well-known host
     * paths and open the first one explicitly: the selected path is then known
     * and can be checked against an independent FreeType measurement.
     */
    static const char *const candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Supplemental/Courier New.ttf",
    };
    const char *picked = NULL;
    int wantMono = strstr(name, "Mono") != NULL;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++)
        if (((strstr(candidates[i], "Mono") != NULL ||
              strstr(candidates[i], "Courier") != NULL)) == wantMono &&
            access(candidates[i], R_OK) == 0) {
            picked = candidates[i];
            break;
        }
    if (!picked) {
        puts("  no known host font file: exactness cross-check skipped");
        return require_freetype;
    }
    const int sizes[] = {8, 10, 12, 14, 16, 24};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        int size = sizes[i];
        int ref = reference_max_advance(picked, size);
        if (ref <= 0) {
            printf("  FreeType reference unavailable for %s at %d px\n", picked,
                   size);
            return require_freetype;
        }

        if (check_width(d, picked, size, ref, 0) ||
            check_width(d, picked, size, ref, 1))
            return 1;
    }
    printf("  %s: FreeType and scalable fallback agree at six sizes (%s)\n",
           name, picked);
    return wantMono ? 0 : test_apple_signature(d, picked);
#else
    (void) d;
    (void) name;
    puts("  built without FreeType headers: exactness cross-check skipped");
    return require_freetype;
#endif
}

static int test_font(Display *d, const char *name)
{
    XftFont *f = XftFontOpenName(d, DefaultScreen(d), name);
    if (!f) {
        fprintf(stderr, "cannot open %s\n", name);
        return 1;
    }
    /* max_advance_width is the face-wide maximum, not just 'W'. */
    CHECK(f->max_advance_width > 0);
    for (FcChar32 c = 0x20; c < 0x7f; c++)
        CHECK(advance32(d, f, c) <= f->max_advance_width);
    CHECK(width32(d, f, 'W') <= f->max_advance_width);

    /* A text extent is not a single-glyph advance: shaping can insert glyphs
     * (for example, a dotted circle before a standalone combining mark). The
     * face-wide assertion is therefore the independent FreeType metrics
     * comparison in test_exactness, not a bound on every shaped string.
     */

    /* Invalid UCS-4 must not wrap or produce malformed UTF-8: each behaves as
     * the U+FFFD replacement, and never crashes.
     */
    int repl = width32(d, f, 0xfffd);
    CHECK(width32(d, f, 0xd800) == repl);
    CHECK(width32(d, f, 0xdfff) == repl);
    CHECK(width32(d, f, 0x110000) == repl);
    CHECK(width32(d, f, 0xffffffffu) == repl);

    /* Glyph 0 / U+0000 is .notdef: it must draw the missing-glyph form, not
     * truncate the string to nothing.
     */
    CHECK(repl > 0);
    CHECK(width32(d, f, 0) == repl);
    FT_UInt g0 = 0;
    XGlyphInfo n0;
    XftGlyphExtents(d, f, &g0, 1, &n0);
    CHECK(n0.xOff == repl);

    /* UTF-16: lone surrogate -> U+FFFD, valid pair == the non-BMP scalar. */
    FcChar16 lone = 0xd83d, pair[2] = {0xd83d, 0xde00};
    XGlyphInfo a, b;
    XftTextExtents16(d, f, &lone, 1, &a);
    CHECK(a.xOff == repl);
    XftTextExtents16(d, f, pair, 2, &a);
    FcChar32 smile = 0x1f600;
    XftTextExtents32(d, f, &smile, 1, &b);
    CHECK(a.xOff == b.xOff);

    /* Known limitation: glyph index == codepoint, so non-BMP round-trips. */
    CHECK(XftCharIndex(d, f, 0x1f600) == 0x1f600);
    FT_UInt g = 0x1f600;
    XftGlyphExtents(d, f, &g, 1, &b);
    CHECK(b.xOff == a.xOff);
    XftFontClose(d, f);
    return test_exactness(d, name);
}

/* XCharStruct fields are short: out-of-range metrics saturate, never wrap. */
static int test_clamp(void)
{
    CHECK(compatFontClampMetric(0) == 0);
    CHECK(compatFontClampMetric(-5) == -5);
    CHECK(compatFontClampMetric(SHRT_MAX) == SHRT_MAX);
    CHECK(compatFontClampMetric(SHRT_MIN) == SHRT_MIN);
    CHECK(compatFontClampMetric((long) SHRT_MAX + 1) == SHRT_MAX);
    CHECK(compatFontClampMetric(40000) == SHRT_MAX);
    CHECK(compatFontClampMetric(65536 + 7) == SHRT_MAX); /* would wrap to 7 */
    CHECK(compatFontClampMetric((long) SHRT_MIN - 1) == SHRT_MIN);
    CHECK(compatFontClampMetric(-70000) == SHRT_MIN);
    CHECK(compatFontClampMetric(LONG_MAX) == SHRT_MAX);
    CHECK(compatFontClampMetric(LONG_MIN) == SHRT_MIN);
    return 0;
}

/* Family fallback clamps to 6..72 pixels; its face metric must be measured at
 * the same size as the TTF_Font, even when the requested size differs.
 */
static int test_fallback_size(Display *d)
{
    const int requested[] = {1, 6, 72, 100};
    int widths[4], heights[4];
    for (size_t i = 0; i < sizeof(requested) / sizeof(requested[0]); ++i) {
        FcPattern *p = FcPatternCreate();
        CHECK(p != NULL);
        CHECK(FcPatternAddString(p, FC_FAMILY, (const FcChar8 *) "sans"));
        CHECK(FcPatternAddDouble(p, FC_PIXEL_SIZE, requested[i]));
        XftFont *font = XftFontOpenPattern(d, p);
        CHECK(font != NULL);
        widths[i] = font->max_advance_width;
        heights[i] = font->height;
        XftFontClose(d, font);
    }
    CHECK(widths[0] == widths[1] && heights[0] == heights[1]);
    CHECK(widths[2] == widths[3] && heights[2] == heights[3]);
    CHECK(widths[0] < widths[2]);
    return 0;
}

int main(void)
{
    /* This test chooses the FreeType and fallback paths explicitly. */
    CHECK(unsetenv("LIBX11_COMPAT_NO_FREETYPE") == 0);
    Display *d = XOpenDisplay(NULL);
    if (!d) {
        fprintf(stderr, "XOpenDisplay failed\n");
        return 1;
    }
    int rc = test_clamp() || test_fallback_size(d) || test_font(d, "Sans-12") ||
             test_font(d, "Monospace-12");
    XCloseDisplay(d);
    if (!rc)
        puts("test-xft-bounds: OK");
    return rc;
}
