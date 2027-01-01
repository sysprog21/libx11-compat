#include <X11/Xatom.h>
#include <X11/Xft/Xft.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "render-stats.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static char directory[] = "/tmp/libx11-font-index.XXXXXX";
static char nested[sizeof(directory) + sizeof("/nested")];
static char latinPath[sizeof(nested) + sizeof("/latin.ttf")];
static char monoPath[sizeof(nested) + sizeof("/mono.ttc")];
static char cjkPath[sizeof(nested) + sizeof("/cjk.otf")];

static void cleanup(void)
{
    unlink(latinPath);
    unlink(monoPath);
    unlink(cjkPath);
    rmdir(nested);
    rmdir(directory);
}

static void copyFixture(const char *source, const char *target)
{
    FILE *input = fopen(source, "rb");
    FILE *output = fopen(target, "wb");
    CHECK(input && output);
    unsigned char buffer[4096];
    size_t bytes;
    while ((bytes = fread(buffer, 1, sizeof(buffer), input)) > 0)
        CHECK(fwrite(buffer, 1, bytes, output) == bytes);
    CHECK(!ferror(input));
    CHECK(fclose(input) == 0);
    CHECK(fclose(output) == 0);
}

static void stageFixtures(void)
{
    CHECK(mkdtemp(directory));
    CHECK(atexit(cleanup) == 0);
    snprintf(nested, sizeof(nested), "%s/nested", directory);
    CHECK(mkdir(nested, 0700) == 0);
    snprintf(latinPath, sizeof(latinPath), "%s/latin.ttf", nested);
    snprintf(monoPath, sizeof(monoPath), "%s/mono.ttc", nested);
    snprintf(cjkPath, sizeof(cjkPath), "%s/cjk.otf", nested);
    copyFixture("tests/data/font-index/latin.ttf", latinPath);
    copyFixture("tests/data/font-index/mono.ttc", monoPath);
    copyFixture("tests/data/font-index/cjk.otf", cjkPath);
    CHECK(setenv("LIBX11_COMPAT_FONT_PATH", directory, 1) == 0);
}

static Bool patternStringEquals(FcPattern *pattern,
                                const char *key,
                                const char *expected)
{
    FcChar8 *actual;
    return FcPatternGetString(pattern, key, 0, &actual) == FcResultMatch &&
           !strcmp((const char *) actual, expected);
}

static Bool patternIntEquals(FcPattern *pattern, const char *key, int expected)
{
    int actual;
    return FcPatternGetInteger(pattern, key, 0, &actual) == FcResultMatch &&
           actual == expected;
}

static void checkOverride(Display *display)
{
    int count;
    char **paths = XGetFontPath(display, &count);
    CHECK(paths && count > 0 && !strcmp(paths[0], directory));
    CHECK(XSetFontPath(display, NULL, 0));
    CHECK(!strcmp(paths[0], directory));
    XFreeFontPath(paths);

    char **names = XListFonts(display, "--Compat Fixture Sans-*", 8, &count);
    CHECK(names && count == 1);
    XFontStruct *font = XLoadQueryFont(display, names[0]);
    CHECK(font && XTextWidth(font, "Aa0", 3) > 0);
    XFreeFont(display, font);
    XFreeFontNames(names);

    font = XLoadQueryFont(display, "fixed");
    CHECK(font);
    unsigned long property;
    CHECK(XGetFontProperty(font, XA_FONT, &property));
    char *name = XGetAtomName(display, (Atom) property);
    CHECK(name && strstr(name, "Compat Fixture Mono"));
    XFree(name);
    XFreeFont(display, font);

    /* XA_FONT names the face itself, whatever its weight, slant and width. */
    names = XListFonts(display, "--Compat Fixture*", 16, &count);
    CHECK(names && count > 1);
    for (int i = 0; i < count; i++) {
        font = XLoadQueryFont(display, names[i]);
        CHECK(font && XGetFontProperty(font, XA_FONT, &property));
        name = XGetAtomName(display, (Atom) property);
        CHECK(name && !strcmp(name, names[i]));
        XFree(name);
        XFreeFont(display, font);
    }
    XFreeFontNames(names);
}

static void checkMatch(Display *display)
{
    FcPattern *request = FcPatternCreate();
    CHECK(request);
    CHECK(
        FcPatternAddString(request, FC_FAMILY, (const FcChar8 *) "monospace"));
    CHECK(FcConfigSubstitute(NULL, request, FcMatchPattern));
    CHECK(patternIntEquals(request, FC_SPACING, FC_MONO));
    CHECK(FcPatternAddInteger(request, FC_WEIGHT, FC_WEIGHT_BOLD));
    CHECK(FcPatternAddInteger(request, FC_SLANT, FC_SLANT_ITALIC));
    CHECK(FcPatternAddInteger(request, FC_WIDTH, FC_WIDTH_NORMAL));
    CHECK(FcPatternAddDouble(request, FC_PIXEL_SIZE, 20));
    FcResult result = FcResultNoMatch;
    FcPattern *match =
        XftFontMatch(display, DefaultScreen(display), request, &result);
    CHECK(match && result == FcResultMatch);
    CHECK(patternStringEquals(match, FC_FILE, monoPath));
    CHECK(patternStringEquals(match, FC_FAMILY, "Compat Fixture Mono"));
    CHECK(patternStringEquals(match, FC_STYLE, "Bold Italic"));
    CHECK(patternIntEquals(match, FC_INDEX, 1));
    CHECK(patternIntEquals(match, FC_WEIGHT, FC_WEIGHT_BOLD));
    CHECK(patternIntEquals(match, FC_SLANT, FC_SLANT_ITALIC));
    CHECK(patternIntEquals(match, FC_WIDTH, FC_WIDTH_NORMAL));
    CHECK(patternIntEquals(match, FC_SPACING, FC_MONO));

    XftFont *font = XftFontOpenPattern(display, match);
    CHECK(font && XftCharExists(display, font, 'A'));
    CHECK(font->max_advance_width == 16);
    FcPatternDestroy(match);
    XftFontClose(display, font);

    FcPattern *sans =
        FcNameParse((const FcChar8 *) "Uninstalled Helvetica Fixture");
    CHECK(sans);
    match = FcFontMatch(NULL, sans, &result);
    CHECK(match && patternStringEquals(match, FC_FILE, latinPath));
    FcPatternDestroy(match);
    FcPatternDestroy(sans);

    CHECK(FcPatternDel(request, FC_FAMILY));
    CHECK(FcPatternAddString(request, FC_FAMILY,
                             (const FcChar8 *) "No Such Fixture Family"));
    match = FcFontMatch(NULL, request, &result);
    CHECK(match && patternStringEquals(match, FC_FILE, monoPath));
    FcPatternDestroy(match);

    CHECK(
        FcPatternAddString(request, FC_FILE, (const FcChar8 *) "/nonexistent"));
    CHECK(!FcFontMatch(NULL, request, &result) && result == FcResultNoMatch);
    FcPatternDestroy(request);
}

static void checkSort(Bool metadata)
{
    FcPattern *request = FcPatternCreate();
    FcCharSet *charset = FcCharSetCreate();
    CHECK(request && charset);

    /* Equal requested coverage lets the preferred Latin family lead. The
     * CJK-only face must follow it, before redundant Latin faces.
     */
    CHECK(FcPatternAddString(request, FC_FAMILY,
                             (const FcChar8 *) "Compat Fixture Sans"));
    CHECK(FcCharSetAddChar(charset, 0x4e00) && FcCharSetAddChar(charset, 'A'));
    CHECK(FcPatternAddCharSet(request, FC_CHARSET, charset));
    FcCharSetDestroy(charset);

    FcResult result = FcResultNoMatch;
    FcCharSet *coverage = NULL;
    FcFontSet *set = FcFontSort(NULL, request, FcTrue, &coverage, &result);
    CHECK(set && result == FcResultMatch && set->nfont >= 2);
    if (metadata)
        CHECK(set->nfont == 2);
    CHECK(patternStringEquals(set->fonts[0], FC_FILE, latinPath));
    CHECK(patternStringEquals(set->fonts[1], FC_FILE, cjkPath));
    CHECK(FcCharSetHasChar(coverage, 'A') &&
          FcCharSetHasChar(coverage, 0x4e00));
    CHECK(!FcCharSetHasChar(coverage, 'B'));
    if (metadata)
        CHECK(FcCharSetHasChar(coverage, 0x20000));
    FcCharSetDestroy(coverage);
    FcFontSetDestroy(set);

    set = FcFontSort(NULL, request, FcFalse, NULL, &result);
    CHECK(set && result == FcResultMatch && set->nfont >= 2);
    if (metadata)
        CHECK(set->nfont == 5);
    CHECK(patternStringEquals(set->fonts[0], FC_FILE, latinPath));
    CHECK(patternStringEquals(set->fonts[1], FC_FILE, cjkPath));
    FcFontSetDestroy(set);
    FcPatternDestroy(request);
}

static void checkList(void)
{
    FcPattern *request = FcPatternCreate();
    FcObjectSet *objects = FcObjectSetCreate();
    CHECK(request && objects);
    CHECK(FcPatternAddInteger(request, FC_WIDTH, FC_WIDTH_CONDENSED));
    CHECK(FcObjectSetAdd(objects, FC_FILE) &&
          FcObjectSetAdd(objects, FC_INDEX));
    FcFontSet *set = FcFontList(NULL, request, objects);
    CHECK(set && set->nfont == 1);
    CHECK(patternStringEquals(set->fonts[0], FC_FILE, monoPath));
    CHECK(patternIntEquals(set->fonts[0], FC_INDEX, 2));
    CHECK(FcPatternGetString(set->fonts[0], FC_FAMILY, 0, NULL) ==
          FcResultNoMatch);
    FcFontSetDestroy(set);
    set = XftListFonts(NULL, 0, FC_WIDTH, FcTypeInteger, FC_WIDTH_CONDENSED,
                       NULL, FC_FILE, FC_INDEX, NULL);
    CHECK(set && set->nfont == 1);
    CHECK(patternIntEquals(set->fonts[0], FC_INDEX, 2));
    CHECK(FcPatternGetString(set->fonts[0], FC_FAMILY, 0, NULL) ==
          FcResultNoMatch);
    FcFontSetDestroy(set);
    set = XftListFonts(NULL, 0, NULL, NULL);
    CHECK(set && set->nfont == 1);
    CHECK(FcPatternGetString(set->fonts[0], FC_FAMILY, 0, NULL) ==
          FcResultNoMatch);
    FcFontSetDestroy(set);
    FcCharSet *han = FcCharSetCreate();
    CHECK(han && FcCharSetAddChar(han, 0x4e00));
    set = XftListFonts(NULL, 0, FC_CHARSET, FcTypeCharSet, han, NULL, FC_FILE,
                       NULL);
    CHECK(set && set->nfont == 1);
    CHECK(patternStringEquals(set->fonts[0], FC_FILE, cjkPath));
    FcCharSetDestroy(han);
    FcFontSetDestroy(set);
    set = XftListFonts(NULL, 0, FC_FULLNAME, FcTypeString, "No Such Face", NULL,
                       FC_FILE, NULL);
    CHECK(set && set->nfont == 0);
    FcFontSetDestroy(set);
    set = XftListFonts(NULL, 0, FC_PIXEL_SIZE, FcTypeDouble, 12345.0, NULL,
                       FC_FILE, NULL);
    CHECK(set && set->nfont == 0);
    FcFontSetDestroy(set);
    set = XftListFonts(NULL, 0, FC_OUTLINE, FcTypeBool, FcTrue, NULL, FC_FILE,
                       FC_INDEX, NULL);
    FcFontSet *bitmap = XftListFonts(NULL, 0, FC_OUTLINE, FcTypeBool, FcFalse,
                                     NULL, FC_FILE, FC_INDEX, NULL);
    CHECK(set && bitmap && set->nfont + bitmap->nfont == 5);
    FcFontSetDestroy(bitmap);
    FcFontSetDestroy(set);
    set = XftListFonts(NULL, 0, NULL, FC_FULLNAME, NULL);
    CHECK(set && set->nfont > 0);
    FcChar8 *fullname = NULL;
    CHECK(FcPatternGetString(set->fonts[0], FC_FULLNAME, 0, &fullname) ==
          FcResultMatch);
    FcFontSet *named = XftListFonts(NULL, 0, FC_FULLNAME, FcTypeString,
                                    fullname, NULL, FC_FILE, NULL);
    CHECK(named && named->nfont > 0);
    FcFontSetDestroy(named);
    FcFontSetDestroy(set);
    set = XftListFonts(NULL, 0, NULL, FC_FILE, FC_INDEX, NULL);
    CHECK(set && set->nfont == 5);

    /* Rendering options only the request carries survive preparation. */
    FcPattern *options = FcPatternCreate();
    CHECK(options && FcPatternAddBool(options, FC_ANTIALIAS, FcFalse));
    FcPattern *prepared = FcFontRenderPrepare(NULL, options, set->fonts[0]);
    FcBool antialias = FcTrue;
    CHECK(prepared && FcPatternGetBool(prepared, FC_ANTIALIAS, 0, &antialias) ==
                          FcResultMatch);
    CHECK(!antialias);
    FcPatternDestroy(prepared);
    FcPatternDestroy(options);
    FcFontSetDestroy(set);
    set = FcFontList(NULL, NULL, objects);
    CHECK(set && set->nfont == 5);
    FcFontSetDestroy(set);
    FcObjectSetDestroy(objects);
    FcPatternDestroy(request);
}

static Bool metadataAvailable(void)
{
    FcPattern *request = FcPatternCreate();
    CHECK(request);
    CHECK(FcPatternAddString(request, FC_FILE, (const FcChar8 *) monoPath));
    CHECK(FcPatternAddInteger(request, FC_INDEX, 1));
    FcResult result;
    FcPattern *face = FcFontMatch(NULL, request, &result);
    CHECK(face || result == FcResultNoMatch);
    Bool available = face != NULL;
    FcPatternDestroy(face);
    FcPatternDestroy(request);
    return available;
}

static void checkGlyphFallback(Display *display)
{
    FcPattern *request = FcPatternCreate();
    FcCharSet *charset = FcCharSetCreate();
    CHECK(request && charset);
    CHECK(FcCharSetAddChar(charset, 0x4e00));
    CHECK(FcPatternAddCharSet(request, FC_CHARSET, charset));
    CHECK(FcPatternAddString(request, FC_FILE, (const FcChar8 *) latinPath));
    FcCharSetDestroy(charset);

    XftFont *font = XftFontOpenPattern(display, request);
    CHECK(font && XftCharExists(display, font, 0x4e00));
    FcChar32 cjk = 0x4e00;
    XGlyphInfo extents;
    XftTextExtents32(display, font, &cjk, 1, &extents);
    CHECK(extents.xOff > 0);
    XftFontClose(display, font);
}

static uint64_t faceOpens(void)
{
    RenderStatsSnapshot now;
    renderStatsSnapshot(&now);
    return now.counts[RENDER_STAT_XFT_FACE_OPENS];
}

static XftFont *openMono(Display *display, int index, double size)
{
    FcPattern *request = FcPatternCreate();
    CHECK(request);
    CHECK(FcPatternAddString(request, FC_FILE, (const FcChar8 *) monoPath));
    CHECK(FcPatternAddInteger(request, FC_INDEX, index));
    CHECK(FcPatternAddDouble(request, FC_PIXEL_SIZE, size));
    XftFont *font = XftFontOpenPattern(display, request);
    FcPatternDestroy(request);
    CHECK(font);
    return font;
}

static int glyphWidth(Display *display, XftFont *font)
{
    FcChar32 ch = 'A';
    XGlyphInfo extents;
    XftTextExtents32(display, font, &ch, 1, &extents);
    return extents.xOff;
}

/* Fonts asking for one face share it, and the face outlives whichever closes
 * first. Other collection indices and sizes are other faces.
 */
static void checkSharedFaces(Display *display)
{
    renderStatsSetEnabled(True);
    for (int closeFirst = 0; closeFirst < 2; closeFirst++) {
        uint64_t start = faceOpens();
        XftFont *a = openMono(display, 0, 16);
        XftFont *b = openMono(display, 0, 16);
        CHECK(faceOpens() == start + 1);
        int width = glyphWidth(display, a);
        CHECK(width > 0 && width == glyphWidth(display, b));
        CHECK(a->max_advance_width == b->max_advance_width);
        XftFont *other = openMono(display, 1, 16);
        XftFont *larger = openMono(display, 0, 24);
        CHECK(faceOpens() == start + 3);
        XftFontClose(display, closeFirst ? b : a);
        XftFont *survivor = closeFirst ? a : b;
        CHECK(glyphWidth(display, survivor) == width);
        CHECK(XftCharExists(display, survivor, 'A'));
        XftFontClose(display, survivor);
        XftFontClose(display, other);
        XftFontClose(display, larger);

        /* With every handle closed the face is gone, so this opens again. */
        XftFont *again = openMono(display, 0, 16);
        CHECK(faceOpens() == start + 4);
        XftFontClose(display, again);
    }
    renderStatsSetEnabled(False);
}

/* Two requests that settle on one fallback face open it once between them: the
 * second finds the face the first still holds. Either font may be closed first
 * and the other keeps measuring.
 */
static XftFont *openCjkFallback(Display *display)
{
    FcPattern *request = FcPatternCreate();
    FcCharSet *charset = FcCharSetCreate();
    CHECK(request && charset);
    CHECK(FcCharSetAddChar(charset, 0x4e00));
    CHECK(FcPatternAddCharSet(request, FC_CHARSET, charset));
    CHECK(FcPatternAddString(request, FC_FILE, (const FcChar8 *) latinPath));
    FcCharSetDestroy(charset);
    XftFont *font = XftFontOpenPattern(display, request);
    CHECK(font);
    return font;
}

static void checkSharedFallback(Display *display)
{
    renderStatsSetEnabled(True);
    for (int closeFirst = 0; closeFirst < 2; closeFirst++) {
        uint64_t start = faceOpens();
        XftFont *a = openCjkFallback(display);
        uint64_t firstCost = faceOpens() - start;
        start = faceOpens();
        XftFont *b = openCjkFallback(display);
        uint64_t secondCost = faceOpens() - start;
        CHECK(firstCost > 0 && secondCost < firstCost);

        FcChar32 cjk = 0x4e00;
        XGlyphInfo extents;
        XftFont *gone = closeFirst ? a : b;
        XftFont *kept = closeFirst ? b : a;
        XftFontClose(display, gone);
        XftTextExtents32(display, kept, &cjk, 1, &extents);
        CHECK(extents.xOff > 0);
        XftFontClose(display, kept);
    }
    renderStatsSetEnabled(False);
}

/* A request for a letter and a CJK ideograph fits no single face, so the search
 * rejects candidates and ends on a best-effort one. Every rejected candidate
 * must be released: once all the fonts are closed, asking again opens as many
 * faces as the first time did, instead of finding leaked ones still open.
 */
static void checkPartialFallbackReleases(Display *display)
{
    renderStatsSetEnabled(True);
    uint64_t costs[2] = {0, 0};
    for (int round = 0; round < 2; round++) {
        FcPattern *request = FcPatternCreate();
        FcCharSet *charset = FcCharSetCreate();
        CHECK(request && charset);
        CHECK(FcCharSetAddChar(charset, 'A'));
        CHECK(FcCharSetAddChar(charset, 0x4e00));
        CHECK(FcPatternAddCharSet(request, FC_CHARSET, charset));
        CHECK(
            FcPatternAddString(request, FC_FILE, (const FcChar8 *) latinPath));
        FcCharSetDestroy(charset);
        uint64_t start = faceOpens();
        XftFont *font = XftFontOpenPattern(display, request);
        costs[round] = faceOpens() - start;
        CHECK(font);
        XftFontClose(display, font);
    }
    CHECK(costs[0] > 0 && costs[0] == costs[1]);
    renderStatsSetEnabled(False);
}

/* Two handles of one shared face, used from two threads at once. SDL_ttf does
 * not allow that on one font without the face's own lock, so measuring and
 * asking for glyphs from both must still finish with the right answers.
 */
typedef struct {
    Display *display;
    XftFont *font;
    int salt;
    int failures;
} FaceWorker;

static void *faceWorker(void *argument)
{
    FaceWorker *worker = argument;
    XGlyphInfo narrow, wide;
    for (int i = 0; i < 400; i++) {
        /* A new string each time, so the extents cache cannot answer. */
        char text[64];
        int length = snprintf(text, sizeof text, "w%d-%d", worker->salt, i);
        XftTextExtentsUtf8(worker->display, worker->font,
                           (const FcChar8 *) text, length, &narrow);
        snprintf(text, sizeof text, "wide %d-%d wide", worker->salt, i);
        XftTextExtentsUtf8(worker->display, worker->font,
                           (const FcChar8 *) text, (int) strlen(text), &wide);
        if (wide.xOff <= narrow.xOff ||
            !XftCharExists(worker->display, worker->font, 'A'))
            worker->failures++;
    }
    return NULL;
}

static void checkSharedFaceThreads(Display *display)
{
    FaceWorker workers[2] = {
        {display, openMono(display, 0, 16), 1, 0},
        {display, openMono(display, 0, 16), 2, 0},
    };
    pthread_t threads[2];
    CHECK(workers[0].font && workers[1].font);
    for (int i = 0; i < 2; i++)
        CHECK(pthread_create(&threads[i], NULL, faceWorker, &workers[i]) == 0);
    for (int i = 0; i < 2; i++)
        CHECK(pthread_join(threads[i], NULL) == 0);
    for (int i = 0; i < 2; i++) {
        CHECK(workers[i].failures == 0);
        XftFontClose(display, workers[i].font);
    }
}

static void checkCjkDiscovery(void)
{
    FcPattern *request = FcPatternCreate();
    FcCharSet *charset = FcCharSetCreate();
    CHECK(request && charset);
    CHECK(FcPatternAddString(request, FC_FAMILY,
                             (const FcChar8 *) "Compat Fixture Sans"));
    CHECK(FcCharSetAddChar(charset, 0x4e00));
    CHECK(FcPatternAddCharSet(request, FC_CHARSET, charset));

    FcResult result;
    FcPattern *match = FcFontMatch(NULL, request, &result);
    CHECK(match && result == FcResultMatch);
    CHECK(patternStringEquals(match, FC_FILE, cjkPath));
    FcCharSet *matched;
    CHECK(FcPatternGetCharSet(match, FC_CHARSET, 0, &matched) == FcResultMatch);
    CHECK(FcCharSetHasChar(matched, 0x4e00) && !FcCharSetHasChar(matched, 'A'));
    FcPatternDestroy(match);

    CHECK(FcPatternDel(request, FC_FAMILY));
    FcFontSet *set = FcFontList(NULL, request, NULL);
    CHECK(set && set->nfont == 1);
    CHECK(patternStringEquals(set->fonts[0], FC_FILE, cjkPath));
    FcFontSetDestroy(set);

    CHECK(FcCharSetAddChar(charset, 'A'));
    CHECK(FcPatternDel(request, FC_CHARSET));
    CHECK(FcPatternAddCharSet(request, FC_CHARSET, charset));
    set = FcFontList(NULL, request, NULL);
    CHECK(set && set->nfont == 0);
    FcFontSetDestroy(set);
    FcCharSetDestroy(charset);
    FcPatternDestroy(request);
}

static unsigned int readBig(const unsigned char *bytes, int count)
{
    unsigned int value = 0;
    while (count--)
        value = value << 8 | *bytes++;
    return value;
}

/* The Latin fixture with another OS/2 weight and its advances scaled, so two
 * faces sharing an XLFD name can be told apart by measuring text.
 */
static void writeWeightVariant(const char *target,
                               unsigned int weight,
                               unsigned int scale)
{
    unsigned char font[8192];
    FILE *input = fopen("tests/data/font-index/latin.ttf", "rb");
    CHECK(input);
    size_t size = fread(font, 1, sizeof(font), input);
    CHECK(size > 12 && size < sizeof(font) && fclose(input) == 0);
    unsigned char *os2 = NULL, *hhea = NULL, *hmtx = NULL;
    for (unsigned int i = 0; i < readBig(font + 4, 2); i++) {
        const unsigned char *record = font + 12 + 16 * i;
        unsigned char *table = font + readBig(record + 8, 4);
        if (!memcmp(record, "OS/2", 4))
            os2 = table;
        else if (!memcmp(record, "hhea", 4))
            hhea = table;
        else if (!memcmp(record, "hmtx", 4))
            hmtx = table;
    }
    CHECK(os2 && hhea && hmtx);
    os2[4] = (unsigned char) (weight >> 8);
    os2[5] = (unsigned char) weight;
    for (unsigned int i = 0; i < readBig(hhea + 34, 2); i++) {
        unsigned int advance = readBig(hmtx + 4 * i, 2) * scale;
        hmtx[4 * i] = (unsigned char) (advance >> 8);
        hmtx[4 * i + 1] = (unsigned char) advance;
    }
    FILE *output = fopen(target, "wb");
    CHECK(output && fwrite(font, 1, size, output) == size);
    CHECK(fclose(output) == 0);
}

static int loadedWidth(Display *display, const char *pattern)
{
    int count;
    char **names = XListFonts(display, pattern, 4, &count);
    CHECK(names && count == 1);
    XFontStruct *font = XLoadQueryFont(display, names[0]);
    CHECK(font);
    int width = XTextWidth(font, "Aa0", 3);
    XFreeFont(display, font);
    XFreeFontNames(names);
    return width;
}

/* Bold and Black share one XLFD weight class; its name loads the Bold face. */
static void checkNearestWeight(Display *display)
{
    char weights[sizeof(directory) + sizeof("/weights")];
    char black[sizeof(weights) + sizeof("/a-black.ttf")];
    char bold[sizeof(weights) + sizeof("/b-bold.ttf")];
    snprintf(weights, sizeof(weights), "%s/weights", directory);
    snprintf(black, sizeof(black), "%s/a-black.ttf", weights);
    snprintf(bold, sizeof(bold), "%s/b-bold.ttf", weights);
    CHECK(mkdir(weights, 0700) == 0);
    writeWeightVariant(black, 900, 2);
    writeWeightVariant(bold, 700, 1);

    int regular = loadedWidth(display, "--Compat Fixture Sans-medium-r-*");
    char *paths[] = {weights};
    CHECK(XSetFontPath(display, paths, 1));
    CHECK(loadedWidth(display, "--Compat Fixture Sans-bold-r-*") == regular);

    CHECK(unlink(black) == 0 && unlink(bold) == 0 && rmdir(weights) == 0);
}

/* A font path with nothing usable narrows core fonts, not Xft's fallbacks. */
static void checkFallbackOutsideFontPath(Display *display)
{
    if (access("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", R_OK) &&
        access("/System/Library/Fonts/Helvetica.ttc", R_OK))
        return;
    char empty[sizeof(directory) + sizeof("/empty")];
    snprintf(empty, sizeof(empty), "%s/empty", directory);
    CHECK(mkdir(empty, 0700) == 0);
    char *paths[] = {empty};
    CHECK(XSetFontPath(display, paths, 1));

    FcPattern *request = FcNameParse((const FcChar8 *) "sans");
    CHECK(request);
    FcResult result = FcResultNoMatch;
    FcPattern *match = FcFontMatch(NULL, request, &result);
    CHECK(match && result == FcResultMatch);
    FcPatternDestroy(match);
    /* XftFontOpenPattern takes ownership of the pattern it opens. */
    XftFont *font = XftFontOpenPattern(display, FcPatternDuplicate(request));
    CHECK(font && XftCharExists(display, font, 'A'));
    XftFontClose(display, font);

    FcFontSet *listed = FcFontList(NULL, request, NULL);
    CHECK(listed && listed->nfont == 0);
    FcFontSetDestroy(listed);
    FcPatternDestroy(request);
    CHECK(rmdir(empty) == 0);

    /* Nor do unrelated faces on the path hide the family that was asked for. */
    if (access("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", R_OK))
        return;
    char *fixtures[] = {directory};
    CHECK(XSetFontPath(display, fixtures, 1));
    request = FcNameParse((const FcChar8 *) "DejaVu Sans");
    CHECK(request);
    match = FcFontMatch(NULL, request, &result);
    CHECK(match && patternStringEquals(match, FC_FAMILY, "DejaVu Sans"));
    FcPatternDestroy(match);
    FcPatternDestroy(request);
}

int main(void)
{
    stageFixtures();

    FcPattern *named = FcNameParse(
        (const FcChar8 *) "Compat Fixture Sans:bold:slant=italic:pixelsize=20");
    CHECK(named);
    CHECK(patternStringEquals(named, FC_FAMILY, "Compat Fixture Sans"));
    CHECK(patternIntEquals(named, FC_WEIGHT, FC_WEIGHT_BOLD));
    CHECK(patternIntEquals(named, FC_SLANT, FC_SLANT_ITALIC));
    CHECK(patternIntEquals(named, FC_PIXEL_SIZE, 20));
    FcPatternDestroy(named);
    named = FcNameParse((const FcChar8 *) "monospace-9:size=14");
    CHECK(named && patternStringEquals(named, FC_FAMILY, "monospace"));
    CHECK(patternIntEquals(named, FC_SIZE, 14));
    FcPatternDestroy(named);

    /* Varargs builders, subset compare and filter, as Motif's font dialog and
     * render-table fallback use them.
     */
    FcObjectSet *styleSet = FcObjectSetBuild(FC_FAMILY, FC_WEIGHT, NULL);
    FcPattern *built = FcPatternBuild(
        NULL, FC_FAMILY, FcTypeString, "Compat Fixture Sans", FC_WEIGHT,
        FcTypeInteger, FC_WEIGHT_BOLD, FC_SIZE, FcTypeDouble, 12.0, NULL);
    CHECK(styleSet && built);
    CHECK(patternStringEquals(built, FC_FAMILY, "Compat Fixture Sans"));
    CHECK(patternIntEquals(built, FC_WEIGHT, FC_WEIGHT_BOLD));
    FcPattern *filtered = FcPatternFilter(built, styleSet);
    CHECK(filtered &&
          FcPatternGet(filtered, FC_SIZE, 0, NULL) != FcResultMatch);
    CHECK(FcPatternEqualSubset(built, filtered, styleSet));
    CHECK(FcPatternAddInteger(filtered, FC_WEIGHT, FC_WEIGHT_LIGHT));
    CHECK(!FcPatternEqualSubset(built, filtered, styleSet));
    FcPattern *equivalent =
        FcPatternBuild(NULL, FC_FAMILY, FcTypeString, "compat fixture sans",
                       FC_WEIGHT, FcTypeDouble, (double) FC_WEIGHT_BOLD, NULL);
    CHECK(equivalent && FcPatternEqualSubset(built, equivalent, styleSet));
    CHECK(FcPatternEqualSubset(equivalent, built, styleSet));
    CHECK(FcPatternDel(equivalent, FC_WEIGHT));
    CHECK(FcPatternAddDouble(equivalent, FC_WEIGHT, FC_WEIGHT_BOLD + 0.5));
    CHECK(!FcPatternEqualSubset(built, equivalent, styleSet));
    FcPatternDestroy(equivalent);
    CHECK(!FcPatternBuild(NULL, FC_FAMILY, -1, 0, NULL));
    /* A lang set triple is consumed and dropped, not fatal. */
    FcPattern *langs =
        FcPatternBuild(NULL, FC_LANG, FcTypeLangSet, (void *) NULL, FC_SIZE,
                       FcTypeDouble, 12.0, NULL);
    CHECK(langs && FcPatternGet(langs, FC_LANG, 0, NULL) != FcResultMatch &&
          FcPatternGet(langs, FC_SIZE, 0, NULL) == FcResultMatch);
    FcPatternDestroy(langs);
    /* A failed build leaves a caller-supplied pattern alive and usable. */
    FcPattern *kept = FcPatternCreate();
    CHECK(kept && !FcPatternBuild(kept, FC_FAMILY, -1, 0, NULL));
    FcBool scalable = FcFalse;
    CHECK(FcPatternBuild(kept, FC_SCALABLE, FcTypeBool, FcTrue, NULL) == kept);
    CHECK(FcPatternGetBool(kept, FC_SCALABLE, 0, &scalable) == FcResultMatch &&
          scalable);
    FcPatternDestroy(kept);
    FcPatternDestroy(filtered);
    FcPatternDestroy(built);
    FcObjectSetDestroy(styleSet);

    /* Faces that agree on every listed property are listed once. */
    FcPattern *everything = FcPatternCreate();
    FcObjectSet *families = FcObjectSetCreate();
    CHECK(everything && families && FcObjectSetAdd(families, FC_FAMILY));
    FcFontSet *listed = FcFontList(NULL, everything, families);
    CHECK(listed && listed->nfont > 0);
    for (int i = 0; i < listed->nfont; i++) {
        FcChar8 *family;
        CHECK(FcPatternGetString(listed->fonts[i], FC_FAMILY, 0, &family) ==
              FcResultMatch);
        for (int j = 0; j < i; j++)
            CHECK(!patternStringEquals(listed->fonts[j], FC_FAMILY,
                                       (const char *) family));
    }
    FcFontSetDestroy(listed);
    FcObjectSetDestroy(families);
    FcPatternDestroy(everything);

    /* Fontconfig is usable before SDL or an X display is initialized. */
    FcPattern *request =
        FcNameParse((const FcChar8 *) "Compat Fixture Sans-12");
    CHECK(request);
    FcPattern *match = FcFontMatch(NULL, request, NULL);
    CHECK(match && patternStringEquals(match, FC_FILE, latinPath));
    FcPatternDestroy(match);
    FcPatternDestroy(request);

    Display *display = XOpenDisplay(NULL);
    CHECK(display);
    checkOverride(display);
    Bool metadata = metadataAvailable();
    if (getenv("LIBX11_COMPAT_NO_FREETYPE"))
        CHECK(!metadata);
    if (metadata)
        checkMatch(display);
    else
        CHECK(!getenv("LIBX11_COMPAT_REQUIRE_FREETYPE"));

    /* Restrict the inventory so installed CJK fonts cannot alter the order. */
    char *paths[] = {directory};
    CHECK(XSetFontPath(display, paths, 1));
    checkCjkDiscovery();
    checkGlyphFallback(display);
    if (metadata) {
        checkSharedFaces(display);
        checkSharedFaceThreads(display);
    }
    checkSharedFallback(display);
    checkPartialFallbackReleases(display);
    checkSort(metadata);
    if (metadata) {
        checkList();
        CHECK(XSetFontPath(display, NULL, 0));
        checkNearestWeight(display);
        checkFallbackOutsideFontPath(display);
        puts(
            "test-font-index: override, collection matching and charset "
            "fallback OK");
    } else
        puts("test-font-index: override and SDL-only charset fallback OK");
    XCloseDisplay(display);
    return 0;
}
