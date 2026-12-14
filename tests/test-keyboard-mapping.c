#define XLIB_ILLEGAL_ACCESS 1
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#define CHECK(c, m)                                             \
    do {                                                        \
        if (!(c)) {                                             \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, m); \
            return 1;                                           \
        }                                                       \
    } while (0)

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    CHECK(d, "XOpenDisplay");
    KeyCode a = XKeysymToKeycode(d, XK_a), one = XKeysymToKeycode(d, XK_1);
    KeyCode ret = XKeysymToKeycode(d, XK_Return);
    CHECK(a && one && ret, "keycodes");

    int per = 0;
    KeySym *m = XGetKeyboardMapping(d, a, 2, &per);
    CHECK(m && per == 2, "per keycode");
    CHECK(m[0] == XK_a && m[1] == XK_A && m[2] == XK_b && m[3] == XK_B,
          "alpha rows");
    XFree(m);
    m = XGetKeyboardMapping(d, one, 1, &per);
    CHECK(m && per == 2 && m[0] == XK_1 && m[1] == XK_exclam, "digit row");
    XFree(m);
    m = XGetKeyboardMapping(d, ret, 1, &per);
    CHECK(m && per == 2 && m[0] == XK_Return && m[1] == NoSymbol, "Return row");
    XFree(m);

    /* Whole range, to catch heap overflow under sanitizers. */
    int lo, hi;
    XDisplayKeycodes(d, &lo, &hi);
    m = XGetKeyboardMapping(d, lo, hi - lo + 1, &per);
    CHECK(m && per == 2, "full range");
    XFree(m);

    CHECK(XGetKeyboardMapping(d, a, INT_MAX, &per) == NULL, "INT_MAX count");

    /* Scancode keys have keycodes from 128 up and must not also appear at the
     * low byte of their SDL keycode.
     */
    CHECK(XKeycodeToKeysym(d, 12, 0) != XK_Find, "phantom XK_Find");
    CHECK(XKeycodeToKeysym(d, 'A', 0) != XK_F8, "phantom XK_F8");
    KeyCode find = XKeysymToKeycode(d, XK_Find);
    CHECK(find >= 128 && XKeycodeToKeysym(d, find, 0) == XK_Find,
          "XK_Find round trip");

    CHECK(XKeycodeToKeysym(d, a, 0) == XK_a, "level0");
    CHECK(XKeycodeToKeysym(d, a, 1) == XK_A, "level1");
    CHECK(XKeycodeToKeysym(d, a, 2) == NoSymbol, "level2");
    CHECK(XKeycodeToKeysym(d, ret, 1) == NoSymbol, "Return level1");
    CHECK(XkbKeycodeToKeysym(d, a, 0, -1) == NoSymbol &&
              XkbKeycodeToKeysym(d, a, 0, 3) == NoSymbol,
          "unsupported levels");
    KeyCode minus = XKeysymToKeycode(d, XK_minus);
    KeyCode f1 = XKeysymToKeycode(d, XK_F1);
    CHECK(minus && XkbKeycodeToKeysym(d, minus, 0, 1) == XK_underscore,
          "shifted punctuation");
    CHECK(f1 && XkbKeycodeToKeysym(d, f1, 0, 0) == XK_F1 &&
              XkbKeycodeToKeysym(d, f1, 0, 1) == NoSymbol,
          "function key levels");
    XKeyEvent ev = {.type = KeyPress, .display = d, .keycode = one};
    CHECK(XLookupKeysym(&ev, 0) == XK_1 && XLookupKeysym(&ev, 1) == XK_exclam,
          "XLookupKeysym");

    /* XLookupString unchanged: Shift+a -> 'A', plain a -> 'a'. */
    char buf[8];
    KeySym ks;
    ev.keycode = a;
    ev.state = 0;
    CHECK(XLookupString(&ev, buf, sizeof buf, &ks, NULL) == 1 &&
              buf[0] == 'a' && ks == XK_a,
          "lookup a");
    ev.state = ShiftMask;
    CHECK(XLookupString(&ev, buf, sizeof buf, &ks, NULL) == 1 &&
              buf[0] == 'A' && ks == XK_A,
          "lookup A");
    ev.keycode = one;
    CHECK(XLookupString(&ev, buf, sizeof buf, &ks, NULL) == 1 &&
              buf[0] == '!' && ks == XK_exclam,
          "lookup shifted digit");
    ev.keycode = ret;
    CHECK(XLookupString(&ev, buf, sizeof buf, &ks, NULL) == 1 &&
              buf[0] == '\r' && ks == XK_Return,
          "lookup shifted Return");

    KeySym replacement[] = {XK_z, XK_Z};
    CHECK(XChangeKeyboardMapping(d, a, 2, replacement, 1) == BadImplementation,
          "keyboard mapping change must fail explicitly");
    m = XGetKeyboardMapping(d, a, 1, &per);
    CHECK(m && per == 2 && m[0] == XK_a && m[1] == XK_A,
          "rejected keyboard mapping change altered the keymap");
    XFree(m);

    const unsigned char rebound[] = "z";
    CHECK(XRebindKeysym(d, XK_a, NULL, 0, rebound, 1) == BadImplementation,
          "keysym rebind must fail explicitly");
    ev.keycode = a;
    ev.state = 0;
    CHECK(XLookupString(&ev, buf, sizeof buf, &ks, NULL) == 1 &&
              buf[0] == 'a' && ks == XK_a,
          "rejected keyboard changes altered lookup");

    XModifierKeymap *modifiers = XGetModifierMapping(d);
    CHECK(modifiers && modifiers->max_keypermod > 0, "modifier map");
    KeyCode originalShift = modifiers->modifiermap[0];
    modifiers->modifiermap[0] = a;
    CHECK(XSetModifierMapping(d, modifiers) == MappingFailed,
          "modifier map change must fail explicitly");
    modifiers->modifiermap[0] = originalShift;
    XModifierKeymap *after = XGetModifierMapping(d);
    CHECK(after && after->max_keypermod == modifiers->max_keypermod &&
              memcmp(after->modifiermap, modifiers->modifiermap,
                     8 * (size_t) modifiers->max_keypermod * sizeof(KeyCode)) ==
                  0,
          "rejected modifier mapping change altered the modifier map");
    XFreeModifiermap(after);
    XFreeModifiermap(modifiers);

    XCloseDisplay(d);
    puts("test-keyboard-mapping: ok");
    return 0;
}
