/*
 * STUB6: stubs must set every out-parameter and allocators must return usable,
 * XFree-compatible memory. Display-less calls are used where the stub ignores
 * the display, so this runs without a server.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <limits.h>
#include <X11/Xatom.h>
#include <X11/Xcms.h>
#include <X11/XKBlib.h>
#include <stdio.h>
#include <wchar.h>
#include <string.h>

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            return 1;                                                        \
        }                                                                    \
    } while (0)

int main(void)
{
    int n = 12345;
    Colormap *cmaps = XListInstalledColormaps(NULL, 0, &n);
    CHECK(n == 0 && cmaps == NULL);
    XFree(cmaps);
    CHECK(XListInstalledColormaps(NULL, 0, NULL) == NULL); /* NULL out-param */

    n = 12345;
    XTimeCoord *ev = XGetMotionEvents(NULL, 0, 0, CurrentTime, &n);
    CHECK(n == 0 && ev == NULL);
    XFree(ev);
    CHECK(XGetMotionEvents(NULL, 0, 0, CurrentTime, NULL) == NULL);
    CHECK(XDisplayMotionBufferSize(NULL) == 0);

    const unsigned char swapped[] = {3, 2, 1, 4, 5};
    unsigned char map[6] = {0};
    CHECK(XGetPointerMapping(NULL, NULL, 0) == 5);
    CHECK(XGetPointerMapping(NULL, map, -1) == 5 && map[0] == 0);
    CHECK(XGetPointerMapping(NULL, map, 2) == 5);
    CHECK(map[0] == 1 && map[1] == 2 && map[2] == 0);
    CHECK(XSetPointerMapping(NULL, swapped, sizeof(swapped)) == MappingSuccess);
    CHECK(XGetPointerMapping(NULL, map, sizeof(map)) == 5);
    for (int i = 0; i < 5; i++)
        CHECK(map[i] == i + 1);
    CHECK(map[5] == 0);

    XIconSize *is = XAllocIconSize();
    CHECK(is != NULL);
    is->min_width = 16; /* writable, zero-initialised */
    CHECK(is->max_width == 0 && is->width_inc == 0);
    XFree(is);

    XStandardColormap *sc = XAllocStandardColormap();
    CHECK(sc != NULL);
    CHECK(sc->colormap == 0 && sc->red_max == 0 && sc->base_pixel == 0);
    sc->red_max = 255;
    XFree(sc);

    /* Only "no uninitialised bytes" is promised: the content is not a report of
     * real key state, so it is deliberately not asserted.
     */
    char keys[33];
    memset(keys, 0x5a, sizeof(keys));
    XQueryKeymap(NULL, keys);
    CHECK(keys[32] == 0x5a); /* never writes past 32 bytes */
    for (int i = 0; i < 32; i++)
        CHECK(keys[i] != 0x5a);

    int t = 1, iv = 1, pb = 1, ae = 1;
    CHECK(XSetScreenSaver(NULL, 10, 5, PreferBlanking, AllowExposures) == 1);
    CHECK(XActivateScreenSaver(NULL) == 1);
    CHECK(XGetScreenSaver(NULL, &t, &iv, &pb, &ae) == 1);
    CHECK(t == 0 && iv == 0 && pb == DontPreferBlanking &&
          ae == DontAllowExposures);
    CHECK(XGetScreenSaver(NULL, NULL, NULL, NULL, NULL) == 1);
    CHECK(XExtendedMaxRequestSize(NULL) == 0);

    CHECK(XAddHost(NULL, NULL) == 1);
    CHECK(XRemoveHost(NULL, NULL) == 1);
    CHECK(XEnableAccessControl(NULL) == 1);
    CHECK(XSetAccessControl(NULL, EnableAccess) == 1);
    CHECK(XKillClient(NULL, AllTemporary) == 1);
    XFlushGC(NULL, NULL);
    CHECK(XSetIconSizes(NULL, None, NULL, 0) == 1);
    CHECK(XChangeSaveSet(NULL, None, SetModeInsert) == 1);
    CHECK(XAddToSaveSet(NULL, None) == 1);
    CHECK(XRemoveFromSaveSet(NULL, None) == 1);

    n = 99;
    char *bytes = XFetchBytes(NULL, &n);
    CHECK(bytes == NULL && n == 0);
    n = 99;
    bytes = XFetchBuffer(NULL, &n, 0);
    CHECK(bytes == NULL && n == 0);

    XModifierKeymap *mm = XNewModifiermap(2);
    CHECK(XNewModifiermap(-1) == NULL);
    CHECK(XNewModifiermap(INT_MAX) == NULL);
    CHECK(mm != NULL && mm->max_keypermod == 2 && mm->modifiermap != NULL);
    for (int i = 0; i < 16; i++)
        CHECK(mm->modifiermap[i] == 0);
    CHECK(XFreeModifiermap(mm) != 0);
    mm = XNewModifiermap(0);
    CHECK(mm != NULL && mm->max_keypermod == 0);
    XFreeModifiermap(mm);

    XRectangle ink, logical, max_ink, max_logical;
    memset(&ink, 0x7f, sizeof(ink));
    memset(&logical, 0x7f, sizeof(logical));
    XwcTextExtents(NULL, L"a", 1, &ink, &logical);
    CHECK(ink.width == 0 && ink.height == 0 && logical.width == 0);
    n = 77;
    memset(&max_ink, 0x7f, sizeof(max_ink));
    memset(&max_logical, 0x7f, sizeof(max_logical));
    CHECK(!XwcTextPerCharExtents(NULL, L"a", 1, NULL, NULL, 0, &n, &max_ink,
                                 &max_logical));
    CHECK(n == 1 && max_ink.width == 0x7f7f && max_logical.height == 0x7f7f);

    /* Xcms query stubs: failure return, but the result must be zeroed. */
    XcmsColor xc;
    memset(&xc, 0x7f, sizeof(xc));
    CHECK(XcmsQueryRed(NULL, XcmsRGBFormat, &xc) == 0);
    CHECK(xc.pixel == 0 && xc.format == 0);
    memset(&xc, 0x7f, sizeof(xc));
    CHECK(XcmsTekHVCQueryMaxV(NULL, 0, 0, &xc) == 0);
    CHECK(xc.pixel == 0);
    XcmsColor xe, xs;
    memset(&xe, 0x7f, sizeof(xe));
    memset(&xs, 0x7f, sizeof(xs));
    CHECK(XcmsLookupColor(NULL, 0, "red", &xe, &xs, XcmsRGBFormat) == 0);
    CHECK(xe.pixel == 0 && xs.pixel == 0);
    CHECK(XcmsDefaultCCC(NULL, 0) == NULL); /* no CCC is faked */

    unsigned long masks[4], pixels[4];
    memset(masks, 0x7f, sizeof(masks));
    memset(pixels, 0x7f, sizeof(pixels));
    CHECK(XAllocColorCells(NULL, 0, False, masks, 4, pixels, 4) == 0);
    CHECK(masks[3] == 0 && pixels[3] == 0);

    KeySym ks = 0x61;
    char kb[4];
    int extra = 9;
    memset(kb, 0x7f, sizeof(kb));
    CHECK(XkbTranslateKeySym(NULL, &ks, 0, kb, sizeof(kb), &extra) == 0);
    CHECK(extra == 0 && kb[0] == 0 && ks == 0x61);

    CHECK(XDefaultString() != NULL && XDefaultString()[0] == '\0');

    puts("test-stub6: ok");
    return 0;
}
