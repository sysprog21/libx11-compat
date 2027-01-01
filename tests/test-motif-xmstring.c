#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>

#include <X11/Intrinsic.h>
#include <X11/Xft/Xft.h>
#include <X11/Xutil.h>
#include <Xm/Xm.h>

static char utf8[] = "\xc3\xa9";
static char latin1[] = "\xe9";
static char xft_tag[] = "tk6-xft-rendition";
static unsigned warnings;
static int parse_warning;

static void record_warning(String message)
{
    ++warnings;
    parse_warning = strstr(message, "XmStringParse:") != NULL;
    fprintf(stderr, "%s\n", message);
}

static void check_text(XmString string,
                       XmTextType output_type,
                       const char *expected)
{
    assert(string);
    char *text = XmStringUnparse(string, NULL, XmCHARSET_TEXT, output_type,
                                 NULL, 0, XmOUTPUT_ALL);
    if (!text || strcmp(text, expected))
        fprintf(stderr, "Unparse type %d: expected '%s', got '%s'\n",
                output_type, expected, text ? text : "(null)");
    assert(text && strcmp(text, expected) == 0);
    XtFree(text);
}

static XmString parse(char *input, XmStringTag tag, XmTextType input_type)
{
    XtPointer end = input + strlen(input);
    XmString result =
        XmStringParseText(input, &end, tag, input_type, NULL, 0, NULL);
    assert(end == input + strlen(input));
    return result;
}

static void check_conversion(int legacy)
{
    char unicode[] = "caf\xc3\xa9 \xe6\xbc\xa2 \xf0\x9f\x98\x80";
    char *locale_text = legacy ? latin1 : utf8;

    XmString created = XmStringCreate(unicode, "UTF-8");
    check_text(created, XmUTF8_TEXT, unicode);
    XmStringFree(created);

    XmString localized = XmStringCreateLocalized(locale_text);
    check_text(localized, XmUTF8_TEXT, utf8);
    check_text(localized, XmMULTIBYTE_TEXT, locale_text);
    XmStringFree(localized);

    localized = parse(locale_text, NULL, XmMULTIBYTE_TEXT);
    check_text(localized, XmUTF8_TEXT, utf8);
    check_text(localized, XmMULTIBYTE_TEXT, locale_text);
    XmStringFree(localized);

    localized = parse(locale_text, NULL, XmCHARSET_TEXT);
    check_text(localized, XmUTF8_TEXT, utf8);
    XmStringFree(localized);

    XmString inferred = parse(locale_text, xft_tag, XmCHARSET_TEXT);
    check_text(inferred, XmUTF8_TEXT, utf8);
    XmStringFree(inferred);

    XmString latin = XmStringCreate(latin1, "ISO8859-1");
    check_text(latin, XmUTF8_TEXT, utf8);
    check_text(latin, XmMULTIBYTE_TEXT, locale_text);
    XmStringFree(latin);

    /* A rendition tag is eligible for fallback. The same text with an explicit
     * ASCII charset has to report the final conversion failure.
     */
    XmString fallback = parse(latin1, xft_tag, XmCHARSET_TEXT);
    check_text(fallback, XmUTF8_TEXT, utf8);
    XmStringFree(fallback);
    assert(warnings == 0);

    if (!legacy) {
        /* Neither the default tag nor a UTF-8 declaration may lose a label over
         * Latin-1 bytes: the first transcodes them, the second keeps the bytes
         * as given.
         */
        XmString untagged = XmStringCreateLocalized(latin1);
        check_text(untagged, XmUTF8_TEXT, utf8);
        XmStringFree(untagged);
        XmString declared = XmStringCreate(latin1, "UTF-8");
        check_text(declared, XmUTF8_TEXT, latin1);
        XmStringFree(declared);
        XmString alias = XmStringCreate(latin1, "UTF8");
        check_text(alias, XmUTF8_TEXT, latin1);
        XmStringFree(alias);
        assert(warnings == 0);
    }

    char cafe[] = "caf\xc3\xa9";
    XmString rejected = parse(cafe, "ASCII", XmCHARSET_TEXT);
    assert(warnings == 1 && parse_warning);
    check_text(rejected, XmUTF8_TEXT, "");
    XmStringFree(rejected);
}

enum { CANVAS = 64, DRAW_X = 8, DRAW_Y = 8 };

static void check_pixels(Display *display, Pixmap actual, Pixmap expected)
{
    XImage *a =
        XGetImage(display, actual, 0, 0, CANVAS, CANVAS, AllPlanes, ZPixmap);
    XImage *b =
        XGetImage(display, expected, 0, 0, CANVAS, CANVAS, AllPlanes, ZPixmap);
    assert(a && b);
    Pixel background = XGetPixel(b, 0, 0);
    unsigned ink = 0;
    for (int y = 0; y < CANVAS; ++y) {
        for (int x = 0; x < CANVAS; ++x) {
            Pixel pixel = XGetPixel(b, x, y);
            assert(XGetPixel(a, x, y) == pixel);
            ink += pixel != background;
        }
    }
    assert(ink);
    XDestroyImage(b);
    XDestroyImage(a);
}

static void check_rendering(Widget shell)
{
    Display *display = XtDisplay(shell);
    int screen = DefaultScreen(display);
    Window root = RootWindow(display, screen);
    unsigned depth = DefaultDepth(display, screen);
    Pixel background = BlackPixel(display, screen);
    Pixel foreground = WhitePixel(display, screen);
    Pixmap actual = XCreatePixmap(display, root, CANVAS, CANVAS, depth);
    Pixmap expected = XCreatePixmap(display, root, CANVAS, CANVAS, depth);
    GC gc = XCreateGC(display, actual, 0, NULL);
    XFontStruct *core = XLoadQueryFont(display, "fixed");
    XftFont *xft = XftFontOpenName(display, screen, "Sans-18");
    assert(core && xft && XftCharExists(display, xft, 0xe9));

    Arg args[2];
    XtSetArg(args[0], XmNfontType, XmFONT_IS_FONT);
    XtSetArg(args[1], XmNfont, core);
    XmRendition renditions[2];
    renditions[0] = XmRenditionCreate(shell, "UTF-8", args, 2);
    XtSetArg(args[0], XmNfontType, XmFONT_IS_XFT);
    XtSetArg(args[1], XmNxftFont, XftFontCopy(display, xft));
    renditions[1] = XmRenditionCreate(shell, xft_tag, args, 2);
    assert(renditions[0] && renditions[1]);
    XmRenderTable table =
        XmRenderTableAddRenditions(NULL, renditions, 2, XmMERGE_NEW);
    assert(table);

    XSetBackground(display, gc, background);
    XSetFont(display, gc, core->fid);

    /* The UTF-8 tag selects core. An unmatched charset resolves through the
     * locale charset, which is UTF-8 here, so it also lands on core. The named
     * Xft rendition works with either charset fallback.
     */
    XmString strings[] = {XmStringCreate(utf8, "UTF-8"),
                          XmStringCreate(latin1, "ISO8859-1"),
                          parse(utf8, xft_tag, XmCHARSET_TEXT),
                          parse(latin1, xft_tag, XmCHARSET_TEXT)};
    for (size_t i = 0; i < XtNumber(strings); ++i) {
        assert(strings[i]);
        XSetForeground(display, gc, background);
        XFillRectangle(display, actual, gc, 0, 0, CANVAS, CANVAS);
        XFillRectangle(display, expected, gc, 0, 0, CANVAS, CANVAS);
        XSetForeground(display, gc, foreground);
        XmStringDraw(display, actual, table, strings[i], gc, DRAW_X, DRAW_Y,
                     CANVAS - DRAW_X, XmALIGNMENT_BEGINNING,
                     XmSTRING_DIRECTION_L_TO_R, NULL);

        if (i <= 1) {
            XChar2b glyph = {0, 0xe9};
            XDrawString16(display, expected, gc, DRAW_X, DRAW_Y + core->ascent,
                          &glyph, 1);
        } else {
            XftDraw *draw =
                XftDrawCreate(display, expected, DefaultVisual(display, screen),
                              DefaultColormap(display, screen));
            assert(draw);
            XftColor color = {foreground, {0xffff, 0xffff, 0xffff, 0xffff}};
            FcChar32 glyph = 0xe9;
            XftDrawString32(draw, &color, xft, DRAW_X, DRAW_Y + xft->ascent,
                            &glyph, 1);
            XftDrawDestroy(draw);
        }
        check_pixels(display, actual, expected);
        XmStringFree(strings[i]);
    }

    XmRenderTableFree(table);
    XmRenditionFree(renditions[0]);
    XmRenditionFree(renditions[1]);
    XftFontClose(display, xft);
    XFreeFont(display, core);
    XFreeGC(display, gc);
    XFreePixmap(display, expected);
    XFreePixmap(display, actual);
}

int main(int argc, char **argv)
{
    int legacy = argc == 2 && strcmp(argv[1], "--latin1") == 0;
    int conversion_only =
        argc == 2 && strcmp(argv[1], "--conversion-only") == 0;
    assert(argc == 1 || legacy || conversion_only);

    if (legacy) {
        if (!setlocale(LC_ALL, "en_US.ISO-8859-1")) {
            puts("test_motif_xmstring: skip Latin-1 locale (unavailable)");
            return 0;
        }
    } else if (!setlocale(LC_ALL, "C.UTF-8") &&
               !setlocale(LC_ALL, "en_US.UTF-8")) {
        fputs("test_motif_xmstring: UTF-8 locale required\n", stderr);
        return 1;
    }
    XtToolkitInitialize();
    XtSetWarningHandler(record_warning);
    check_conversion(legacy);
    if (conversion_only || legacy) {
        puts("test_motif_xmstring: conversion ok");
        return 0;
    }

    XtAppContext app;
    Widget shell = XtVaAppInitialize(&app, "MotifXmString", NULL, 0, &argc,
                                     argv, NULL, NULL);
    assert(shell);
    Display *display = XtDisplay(shell);
    check_rendering(shell);
    assert(warnings == 1);
    XtDestroyWidget(shell);
    XtCloseDisplay(display);
    XtDestroyApplicationContext(app);
    puts("test_motif_xmstring: ok");
    return 0;
}
