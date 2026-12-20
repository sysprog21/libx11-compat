#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/extensions/XKB.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/sync.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrandr.h>
#include <X11/Xatom.h>
#include <X11/Xregion.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <X11/Xlibint.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include "sdl-compat.h"
#ifndef LIBX11_COMPAT_SDL3
#include <SDL_syswm.h>
#endif
#include <limits.h>
#include <poll.h>
#include <wchar.h>
#include <fontconfig/fontconfig.h>

#include "drawing.h"
#include "display.h"
#include "events.h"
#include "font.h"
#include "gc.h"
#include "mac-live-resize.h"
#include "image.h"
#include "input.h"
#include "input-method.h"
#include "main-dispatch.h"
#include "net-atoms.h"
#include "path/compose.h"
#include "path/edges.h"
#include "path/path.h"
#include "replay-target.h"
#include "selection.h"
#include "state-snapshot.h"
#include "timeline.h"
#include "util.h"
#include <dlfcn.h>
#include <pthread.h>
#include <sys/shm.h>

int convertEvent(Display *display,
                 SDL_Event *sdlEvent,
                 XEvent *xEvent,
                 Bool freeInternalEvents);
int convertEventBehind(Display *display,
                       SDL_Event *sdlEvent,
                       XEvent *xEvent,
                       Bool freeInternalEvents,
                       const SDL_Event *behind,
                       int behindCount);
int optionAsMetaSidesFromEnv(void);
extern Bool mouseFrozen;

/* Test hook: resolve an XLFD/wildcard name to its pixel size without loading a
 * font, so the table below can pin names that never resolve to a loadable face
 * (e.g. the "*-fixed-13-*" pixel/point ambiguity).
 */
extern int x11compat_font_pixel_size(const char *name);

#include <stdio.h>

static int preeditDrawCount;
static int preeditStartCount;
static int preeditDoneCount;
static int preeditCaretCount;
static int preeditCaretLastPos = -1;
static char preeditDrawText[32];

static void test_preedit_start_done_callback(XIM im,
                                             XPointer client_data,
                                             XPointer call_data)
{
    (void) im;
    (void) call_data;
    int *count = (int *) client_data;
    (*count)++;
}

static void test_preedit_draw_callback(XIM im,
                                       XPointer client_data,
                                       XPointer call_data)
{
    (void) im;
    (void) client_data;
    XIMPreeditDrawCallbackStruct *draw =
        (XIMPreeditDrawCallbackStruct *) call_data;
    preeditDrawCount++;
    preeditDrawText[0] = '\0';
    if (draw && draw->text && !draw->text->encoding_is_wchar &&
        draw->text->string.multi_byte) {
        snprintf(preeditDrawText, sizeof(preeditDrawText), "%.*s",
                 draw->text->length, draw->text->string.multi_byte);
    }
}

static void test_preedit_caret_callback(XIM im,
                                        XPointer client_data,
                                        XPointer call_data)
{
    (void) im;
    (void) client_data;
    XIMPreeditCaretCallbackStruct *caret =
        (XIMPreeditCaretCallbackStruct *) call_data;
    if (caret) {
        preeditCaretCount++;
        preeditCaretLastPos = caret->position;
    }
}

static void set_text_input_event(SDL_Event *event, const char *text)
{
    SDL_zero(*event);
    event->type = SDL_TEXTINPUT;
    XC_SET_TEXT_EVENT(*event, text);
}

#if defined(__linux__) && !defined(LIBX11_COMPAT_SDL3)
/* Queue an event the way a video backend does, inside SDL itself. An
 * application push of a text event lands in the wrapper's side queue, which
 * stopping text input does not flush. sdl2-compat (patch 50 and up) cannot take
 * this push, so report failure there.
 */
static Bool push_native_sdl_event(SDL_Event *event)
{
    SDL_version version;
    SDL_GetVersion(&version);
    void *sdl = version.patch < 50
                    ? dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_NOLOAD)
                    : NULL;
    if (!sdl)
        return False;
    int (*push)(SDL_Event *);
    *(void **) &push = dlsym(sdl, "SDL_PushEvent");
    Bool queued = push && push(event) > 0;
    dlclose(sdl);
    return queued;
}
#endif

static Bool anyKeyPressPredicate(Display *display, XEvent *event, XPointer arg)
{
    (void) display;
    (void) arg;
    return event->type == KeyPress;
}

static XIC reentrantIC;
static int reentrantDrawCount;
static int reentrantCaretCount;
static Bool reentrantDestroyOnDraw;

/* Pathological client: destroys its own IC from inside the draw callback. The
 * handler must not recurse, double free, or use the IC after this returns.
 */
static void test_preedit_reentrant_draw_callback(XIM im,
                                                 XPointer client_data,
                                                 XPointer call_data)
{
    (void) im;
    (void) client_data;
    (void) call_data;
    reentrantDrawCount++;
    if (reentrantDestroyOnDraw && reentrantIC) {
        XIC victim = reentrantIC;
        reentrantIC = NULL;
        XDestroyIC(victim);
    }
}

static void test_preedit_reentrant_caret_callback(XIM im,
                                                  XPointer client_data,
                                                  XPointer call_data)
{
    (void) im;
    (void) client_data;
    (void) call_data;
    reentrantCaretCount++;
}

static XIC focusSwitchVictim;
static int focusSwitchDoneCount;

/* Pathological client: the outgoing IC's done callback destroys the IC being
 * focused. XSetICFocus must not install or dereference that freed IC.
 */
static void test_focus_switch_done_callback(XIM im,
                                            XPointer client_data,
                                            XPointer call_data)
{
    (void) im;
    (void) client_data;
    (void) call_data;
    focusSwitchDoneCount++;
    if (focusSwitchVictim) {
        XIC victim = focusSwitchVictim;
        focusSwitchVictim = NULL;
        XDestroyIC(victim);
    }
}

#include <dirent.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int failures = 0;

#define CHECK(condition, message)                                          \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, (message)); \
            failures++;                                                    \
            return 0;                                                      \
        }                                                                  \
    } while (0)

#define CHECK_ABORT(condition, message)                                    \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, (message)); \
            fflush(stderr);                                                \
            abort();                                                       \
        }                                                                  \
    } while (0)

/* Fetch the next queued event of a given type, skipping unrelated events that a
 * process-global SDL event queue can leave ahead of a freshly pushed one (stale
 * StructureNotify, focus changes, in-process WM housekeeping). A bare
 * XNextEvent returns whichever event is at the head of the queue, so a
 * push-then-assert sequence is flaky whenever an earlier async event has not
 * been drained. XCheckTypedEvent scans the whole queue for the wanted type and
 * puts the rest back; the bounded pump covers events SDL has not surfaced yet,
 * and the trailing check picks up an event produced by the final pump. Matching
 * by type only (not window) mirrors the bare XNextEvent this replaces, so it
 * cannot regress when the host reports keyboard focus on a different window.
 *
 * Returns True and fills event on match, False if none arrived.
 */
static Bool next_typed_event(Display *display, int type, XEvent *event)
{
    for (int spins = 0; spins < 500; spins++) {
        if (XCheckTypedEvent(display, type, event))
            return True;
        SDL_PumpEvents();
        SDL_Delay(1);
    }
    return XCheckTypedEvent(display, type, event);
}

/* Wait for an SDL window flag to reach the wanted state. SDL applies window
 * state changes such as fullscreen asynchronously on real video drivers, so a
 * flag read immediately after the request can miss it. Poll briefly with an
 * event pump; a state that genuinely never lands still times out and fails.
 * Returns True once the flag matches wantSet, False on timeout.
 */
static Bool wait_window_flag(SDL_Window *w, Uint32 mask, Bool wantSet)
{
    for (int spins = 0; spins < 500; spins++) {
        if (((SDL_GetWindowFlags(w) & mask) != 0) == (wantSet != False))
            return True;
        SDL_PumpEvents();
        SDL_Delay(1);
    }
    return ((SDL_GetWindowFlags(w) & mask) != 0) == (wantSet != False);
}

/* True when a rectangle shows a single flat colour, meaning no preedit glyphs
 * are on screen there. The preedit draws dark text on its own background, so a
 * uniform area is the observable for "nothing is being composed".
 *
 * Deliberately not a check for white. The internal preedit lives in a
 * library-owned child window, so taking it down uncovers the client's own
 * background and hands the client an Expose; which colour surfaces is the
 * client's business, not the input method's. Asserting white here would only
 * re-encode the old behaviour of painting the preedit background straight onto
 * the client's drawable.
 */
static Bool areaIsUniform(Display *display,
                          Window window,
                          int x,
                          int y,
                          int w,
                          int h)
{
    XImage *img = XGetImage(display, window, x, y, (unsigned int) w,
                            (unsigned int) h, AllPlanes, ZPixmap);
    if (!img)
        return False;
    unsigned long first = XGetPixel(img, 0, 0);
    Bool uniform = True;
    for (int py = 0; py < h && uniform; py++) {
        for (int px = 0; px < w; px++) {
            if (XGetPixel(img, px, py) != first) {
                uniform = False;
                break;
            }
        }
    }
    XDestroyImage(img);
    return uniform;
}

static Bool windowHasProperty(Display *display, Window window, Atom property)
{
    int count = 0;
    Atom *props = XListProperties(display, window, &count);
    Bool found = False;
    for (int i = 0; i < count; i++)
        found |= props[i] == property;
    XFree(props);
    return found;
}

static XEvent make_event(int type, Window window)
{
    XEvent event;
    memset(&event, 0, sizeof(event));
    event.xany.type = type;
    event.xany.window = window;
    if (type == ClientMessage) {
        event.xclient.type = ClientMessage;
        event.xclient.window = window;
        event.xclient.format = 32;
    } else if (type == Expose) {
        event.xexpose.type = Expose;
        event.xexpose.window = window;
        event.xexpose.width = 10;
        event.xexpose.height = 10;
    }
    return event;
}

static int font_struct_char_width(XFontStruct *font, unsigned int ch)
{
    if (!font)
        return 0;
    if (font->per_char && ch >= font->min_char_or_byte2 &&
        ch <= font->max_char_or_byte2) {
        return font->per_char[ch - font->min_char_or_byte2].width;
    }
    return font->min_bounds.width;
}

static int expect_map_state(Display *display, Window window, int expected)
{
    XWindowAttributes attrs;
    CHECK(XGetWindowAttributes(display, window, &attrs),
          "XGetWindowAttributes failed");
    CHECK(attrs.map_state == expected, "unexpected map_state");
    return 1;
}

static int modifier_slot_has(XModifierKeymap *map,
                             int modifier,
                             KeyCode keycode)
{
    for (int i = 0; i < map->max_keypermod; i++) {
        if (map->modifiermap[modifier * map->max_keypermod + i] == keycode)
            return 1;
    }
    return 0;
}

static int ignored_error(Display *display, XErrorEvent *event)
{
    (void) display;
    (void) event;
    return 0;
}

static int last_error_code = 0;
static int last_error_count = 0;

static int record_error(Display *display, XErrorEvent *event)
{
    (void) display;
    last_error_code = event->error_code;
    last_error_count++;
    return 0;
}

static int extension_close_count = 0;

static int counted_extension_close(Display *display, XExtCodes *codes)
{
    (void) display;
    (void) codes;
    extension_close_count++;
    return 0;
}

static int pixel_is_rgb(SDL_Surface *surface,
                        int x,
                        int y,
                        Uint8 red,
                        Uint8 green,
                        Uint8 blue);
static int pixel_is_rgba(SDL_Surface *surface,
                         int x,
                         int y,
                         Uint8 red,
                         Uint8 green,
                         Uint8 blue,
                         Uint8 alpha);
static int pixel_is_between_black_and_white(SDL_Surface *surface, int x, int y);

static int count_open_file_descriptors(void)
{
#if defined(__APPLE__)
    const char *fdDir = "/dev/fd";
#elif defined(__linux__)
    const char *fdDir = "/proc/self/fd";
#else
    return -1;
#endif

    DIR *dir = opendir(fdDir);
    if (!dir)
        return -1;

    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
            count++;
    }
    closedir(dir);
    return count;
}

static int ignored_io_error(Display *display)
{
    (void) display;
    return 0;
}

extern int _XDefaultError(Display *display, XErrorEvent *event);

static int test_smoke(Display *display)
{
    /* The default error handler matches Xlib: it reports a protocol error and
     * returns rather than terminating the process. Fire an invalid request (bad
     * depth) in a child and confirm the child survives to exit cleanly.
     */
    pid_t pid = fork();
    CHECK(pid >= 0, "fork for default error handler check failed");
    if (pid == 0) {
        XSetErrorHandler(NULL);
        XCreatePixmap(display, RootWindow(display, DefaultScreen(display)), 1,
                      1, 7);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid,
          "waitpid for default error handler check failed");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "default error handler must report and return, not terminate");

    XErrorEvent event = {
        .error_code = BadWindow,
        .request_code = X_DestroyWindow,
    };
    CHECK(_XDefaultError(display, &event) == 0,
          "_XDefaultError must delegate to the default handler");

    int minKeycode = 0;
    int maxKeycode = 0;
    XDisplayKeycodes(display, &minKeycode, &maxKeycode);
    CHECK(minKeycode > 0 && maxKeycode >= minKeycode, "invalid keycode range");

    Atom atom = XInternAtom(display, "SDL2X11_SMOKE", False);
    CHECK(atom != None, "XInternAtom returned None");

    Window root = RootWindow(display, DefaultScreen(display));
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0,
                            BlackPixel(display, 0), WhitePixel(display, 0));
    CHECK(window != None, "XCreateSimpleWindow returned None");
    XDestroyWindow(display, window);
    return 1;
}

static int test_atoms(Display *display)
{
    Atom wmName = XInternAtom(display, "WM_NAME", True);
    CHECK(wmName == XA_WM_NAME, "WM_NAME did not map to predefined XA_WM_NAME");

    char *predefinedName = XGetAtomName(display, wmName);
    CHECK(predefinedName != NULL, "XGetAtomName failed for predefined atom");
    CHECK(!strcmp(predefinedName, "WM_NAME"),
          "unexpected predefined atom name");
    XFree(predefinedName);

    Atom netWmIcon = XInternAtom(display, "_NET_WM_ICON", True);
    CHECK(netWmIcon != None, "_NET_WM_ICON predefined atom was not found");
    char *netName = XGetAtomName(display, netWmIcon);
    CHECK(netName != NULL, "XGetAtomName failed for _NET_WM_ICON");
    CHECK(!strcmp(netName, "_NET_WM_ICON"), "unexpected _NET atom name");
    XFree(netName);

    Atom dynamic = XInternAtom(display, "SDL2X11_DYNAMIC_ATOM", False);
    CHECK(dynamic != None, "dynamic atom intern failed");
    CHECK(dynamic <= UINT32_MAX, "dynamic atom exceeded 32 bits");
    CHECK(XInternAtom(display, "SDL2X11_DYNAMIC_ATOM", True) == dynamic,
          "dynamic atom lookup did not return the existing atom");

    char *dynamicName = XGetAtomName(display, dynamic);
    CHECK(dynamicName != NULL, "XGetAtomName failed for dynamic atom");
    CHECK(!strcmp(dynamicName, "SDL2X11_DYNAMIC_ATOM"),
          "unexpected dynamic atom name");
    XFree(dynamicName);

    char *names[] = {"SDL2X11_BATCH_ATOM", "SDL2X11_MISSING_BATCH_ATOM"};
    Atom atoms[2] = {None, None};
    CHECK(XInternAtoms(display, names, 2, True, atoms) == 0,
          "XInternAtoms unexpectedly found missing atoms");
    CHECK(atoms[0] == None && atoms[1] == None,
          "missing batch atoms should be None");
    CHECK(XInternAtoms(display, names, 2, False, atoms) != 0,
          "XInternAtoms failed to create atoms");
    CHECK(atoms[0] != None && atoms[1] != None,
          "created batch atoms should be non-None");

    char *returnedNames[2] = {NULL, NULL};
    CHECK(XGetAtomNames(display, atoms, 2, returnedNames) != 0,
          "XGetAtomNames failed");
    CHECK(!strcmp(returnedNames[0], names[0]),
          "first batch atom name mismatch");
    CHECK(!strcmp(returnedNames[1], names[1]),
          "second batch atom name mismatch");
    XFree(returnedNames[0]);
    XFree(returnedNames[1]);
    return 1;
}

static int test_keyboard(Display *display)
{
    KeyCode aCode = XKeysymToKeycode(display, XK_a);
    CHECK(aCode != 0, "XKeysymToKeycode(XK_a) returned 0");
    CHECK(XKeysymToKeycode(display, XK_A) == aCode,
          "XKeysymToKeycode(XK_A) did not map to the A key");

    int keysymsPerKeycode = 0;
    KeySym *mapping =
        XGetKeyboardMapping(display, aCode, 2, &keysymsPerKeycode);
    CHECK(mapping != NULL, "XGetKeyboardMapping returned NULL");
    CHECK(keysymsPerKeycode == 2, "expected 2 keysyms per keycode");
    CHECK(mapping[0] == XK_a && mapping[1] == XK_A && mapping[2] == XK_b &&
              mapping[3] == XK_B,
          "unexpected keyboard mapping");
    XFree(mapping);

    CHECK(XStringToKeysym("a") == XK_a, "XStringToKeysym(\"a\") failed");
    CHECK(XStringToKeysym("A") == XK_A, "XStringToKeysym(\"A\") failed");
    CHECK(XStringToKeysym("1") == XK_1, "XStringToKeysym(\"1\") failed");
    CHECK(XStringToKeysym("KDelete") == XK_Delete,
          "XStringToKeysym(\"KDelete\") failed");

    unsigned int consumedModifiers = ShiftMask;
    KeySym lookupSym = NoSymbol;
    CHECK(XkbLookupKeySym(display, aCode, ShiftMask, &consumedModifiers,
                          &lookupSym),
          "XkbLookupKeySym failed");
    CHECK(lookupSym == XK_A, "XkbLookupKeySym did not return XK_A for Shift+a");
    CHECK(consumedModifiers == ShiftMask,
          "XkbLookupKeySym did not consume ShiftMask");

    /* Shift maps the whole US top row / punctuation, not just letters. */
    KeySym shiftSym = NoSymbol;
    CHECK(XkbLookupKeySym(display, XKeysymToKeycode(display, XK_1), ShiftMask,
                          NULL, &shiftSym) &&
              shiftSym == XK_exclam,
          "Shift+1 did not produce '!'");
    CHECK(XkbLookupKeySym(display, XKeysymToKeycode(display, XK_slash),
                          ShiftMask, NULL, &shiftSym) &&
              shiftSym == XK_question,
          "Shift+/ did not produce '?'");
    CHECK(XkbLookupKeySym(display, XKeysymToKeycode(display, XK_minus),
                          ShiftMask, NULL, &shiftSym) &&
              shiftSym == XK_underscore,
          "Shift+- did not produce '_'");

    /* Reverse direction must agree: a shifted symbol resolves to its base key
     * plus ShiftMask, so accelerators bound on the keysym match Shift+key.
     */
    CHECK(
        XKeysymToKeycode(display, XK_exclam) == XKeysymToKeycode(display, XK_1),
        "XKeysymToKeycode(!) did not resolve to the '1' key");
    CHECK(XkbKeysymToModifiers(display, XK_exclam) == ShiftMask,
          "XkbKeysymToModifiers(!) did not report ShiftMask");
    CHECK(XKeysymToKeycode(display, XK_question) ==
              XKeysymToKeycode(display, XK_slash),
          "XKeysymToKeycode(?) did not resolve to the '/' key");

    /* XKeysymToKeycode must not alias a scancode key (XK_Execute is
     * SDLK_EXECUTE 0x40000074, whose low byte is the 't' keycode) onto an ASCII
     * letter; otherwise Motif binds osfActivate onto 't'. Every keycode it
     * returns must round-trip back to the requested keysym.
     */
    KeyCode tCode = XKeysymToKeycode(display, XK_t);
    KeyCode execCode = XKeysymToKeycode(display, XK_Execute);
    CHECK(tCode != 0 && XkbKeycodeToKeysym(display, tCode, 0, 0) == XK_t,
          "XKeysymToKeycode(XK_t) does not round-trip");
    CHECK(execCode == 0 || execCode != tCode,
          "XKeysymToKeycode(XK_Execute) aliases onto the 't' keycode");

    /* Forward direction: an ASCII/canonical key must win over a 0x4000xxxx
     * scancode key that truncates onto the same 8-bit keycode. The raw keycode
     * 13 that a Return key event carries is shared with SDLK_AC_HOME
     * (0x4000010d); it must resolve to XK_Return, not XK_Home, so Enter reaches
     * clients (e.g. opening a file in xwpe) instead of being swallowed.
     */
    CHECK(XkbKeycodeToKeysym(display, (KeyCode) 13, 0, 0) == XK_Return,
          "keycode 13 did not resolve to XK_Return (shadowed by XK_Home)");
    CHECK(XKeysymToKeycode(display, XK_Down) != XKeysymToKeycode(display, XK_Q),
          "XKeysymToKeycode(XK_Down) aliases onto Q");
    CHECK(XkbKeycodeToKeysym(display, XKeysymToKeycode(display, XK_Down), 0,
                             0) == XK_Down,
          "XK_Down keycode did not round-trip");
    CHECK(XkbKeycodeToKeysym(display, XKeysymToKeycode(display, XK_F10), 0,
                             0) == XK_F10,
          "XK_F10 keycode did not round-trip");
    CHECK(XKeysymToKeycode(display, XStringToKeysym("osfDown")) ==
              XKeysymToKeycode(display, XK_Down),
          "osfDown did not resolve to the Down keycode");
    CHECK(XKeysymToKeycode(display, XStringToKeysym("osfMenuBar")) ==
              XKeysymToKeycode(display, XK_F10),
          "osfMenuBar did not resolve to the F10 keycode");
    CHECK(XKeysymToKeycode(display, XStringToKeysym("osfActivate")) ==
              XKeysymToKeycode(display, XK_Return),
          "osfActivate did not resolve to the Return keycode");

    /* XK_Return is carried by both SDLK_RETURN (physical, keycode 13) and
     * SDLK_RETURN2 (a scancode key, keycode 128+). Real Return events arrive as
     * keycode 13, so XKeysymToKeycode must return the physical key or a Motif
     * grab/translation keyed by XK_Return would never match it. The consistency
     * checks above pass even when both sides pick the wrong duplicate, so pin
     * the absolute value.
     */
    CHECK(XKeysymToKeycode(display, XK_Return) == 13,
          "XKeysymToKeycode(XK_Return) did not resolve to the physical Return "
          "keycode 13");
    CHECK(XkbKeysymToModifiers(display, XK_A) == ShiftMask,
          "XkbKeysymToModifiers did not report ShiftMask for XK_A");
    CHECK(XkbKeysymToModifiers(display, XK_Control_L) == ControlMask,
          "XkbKeysymToModifiers did not report ControlMask for XK_Control_L");
    CHECK(XkbKeysymToModifiers(display, XK_Alt_L) == Mod1Mask,
          "XkbKeysymToModifiers did not report Mod1Mask for XK_Alt_L");
    CHECK(XkbKeysymToModifiers(display, XK_Alt_R) == Mod1Mask,
          "XkbKeysymToModifiers did not report Mod1Mask for XK_Alt_R");
    CHECK(XkbKeysymToModifiers(display, XK_Caps_Lock) == LockMask,
          "XkbKeysymToModifiers did not report LockMask for XK_Caps_Lock");
    CHECK(XkbKeysymToModifiers(display, XK_Num_Lock) == Mod2Mask,
          "XkbKeysymToModifiers did not report Mod2Mask for XK_Num_Lock");

    XModifierKeymap *modmap = XGetModifierMapping(display);
    CHECK(modmap != NULL, "XGetModifierMapping returned NULL");
    CHECK(modmap->max_keypermod == 2, "unexpected max_keypermod");
    CHECK(modifier_slot_has(modmap, ShiftMapIndex,
                            XKeysymToKeycode(display, XK_Shift_L)),
          "modifier map missing left shift");
    CHECK(modifier_slot_has(modmap, ShiftMapIndex,
                            XKeysymToKeycode(display, XK_Shift_R)),
          "modifier map missing right shift");
    CHECK(modifier_slot_has(modmap, ControlMapIndex,
                            XKeysymToKeycode(display, XK_Control_L)),
          "modifier map missing left control");
    CHECK(modifier_slot_has(modmap, ControlMapIndex,
                            XKeysymToKeycode(display, XK_Control_R)),
          "modifier map missing right control");
    CHECK(modifier_slot_has(modmap, LockMapIndex,
                            XKeysymToKeycode(display, XK_Caps_Lock)),
          "modifier map missing caps lock");

    /* Both Alt halves share Mod1 to match the standard X server convention and
     * stay consistent with convertModifierState's KMOD_ALT -> Mod1Mask mapping.
     */
    CHECK(modifier_slot_has(modmap, Mod1MapIndex,
                            XKeysymToKeycode(display, XK_Alt_L)),
          "modifier map missing left alt");
    CHECK(modifier_slot_has(modmap, Mod1MapIndex,
                            XKeysymToKeycode(display, XK_Alt_R)),
          "modifier map missing right alt on Mod1");
    CHECK(modifier_slot_has(modmap, Mod2MapIndex,
                            XKeysymToKeycode(display, XK_Num_Lock)),
          "modifier map missing num lock");
    CHECK(XFreeModifiermap(modmap) == 1, "XFreeModifiermap failed");

    /* XSetInputFocus updates internal focus tracking; XGetInputFocus reads it
     * back. None and PointerRoot both collapse to "no focus." Motif's modal
     * dialog path relies on the round-trip.
     */
    Window focusedBefore = None;
    int revertBefore = 0;
    XGetInputFocus(display, &focusedBefore, &revertBefore);
    Window probeWindow = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 10, 10, 0, 0, 0);
    CHECK(probeWindow != None, "XCreateSimpleWindow for focus probe failed");
    XSelectInput(display, probeWindow, FocusChangeMask);
    XEvent keyEvent;
    memset(&keyEvent, 0, sizeof(keyEvent));
    keyEvent.xkey.type = KeyPress;
    keyEvent.xkey.display = display;
    keyEvent.xkey.window = probeWindow;
    keyEvent.xkey.keycode = XKeysymToKeycode(display, XK_a);

    /* XFilterEvent must never swallow a real key, regardless of X focus state.
     * The host input method consumes composition at the SDL layer, so anything
     * that reaches a client here is a real key or a committed-IM delivery that
     * the client must process. An earlier build dropped keys whenever
     * getKeyboardFocus() was None, which made Enter and IM commits vanish in a
     * single-window client that never sets X focus.
     */
    syncKeyboardFocusFromHost(None);
    CHECK(!XFilterEvent(&keyEvent, probeWindow),
          "XFilterEvent dropped a real key with no host focus");
    keyEvent.xkey.type = KeyRelease;
    CHECK(!XFilterEvent(&keyEvent, probeWindow),
          "XFilterEvent dropped a KeyRelease with no host focus");
    keyEvent.xkey.type = KeyPress;
    syncKeyboardFocusFromHost(probeWindow);
    CHECK(!XFilterEvent(&keyEvent, probeWindow),
          "XFilterEvent dropped a real key with host focus set");

    /* A committed-IM KeyPress rides a synthetic event with keycode 0 and the
     * commit id in subwindow; it must pass through too so the client can pull
     * the text with XmbLookupString.
     */
    XEvent imCommitEvent;
    memset(&imCommitEvent, 0, sizeof(imCommitEvent));
    imCommitEvent.xkey.type = KeyPress;
    imCommitEvent.xkey.display = display;
    imCommitEvent.xkey.window = probeWindow;
    imCommitEvent.xkey.keycode = 0;
    imCommitEvent.xkey.subwindow = (Window) 1;
    syncKeyboardFocusFromHost(None);
    CHECK(!XFilterEvent(&imCommitEvent, probeWindow),
          "XFilterEvent dropped a committed IM KeyPress with no host focus");
    XSetInputFocus(display, probeWindow, RevertToParent, CurrentTime);
    Window focused = None;
    int revert = 0;
    XGetInputFocus(display, &focused, &revert);
    CHECK(focused == probeWindow,
          "XSetInputFocus did not update keyboard focus");
    CHECK(revert == RevertToParent, "XSetInputFocus did not record revert_to");
    XEvent focusEvent;
    CHECK(XCheckTypedWindowEvent(display, probeWindow, FocusIn, &focusEvent),
          "XSetInputFocus did not queue FocusIn");
    Window focusChild =
        XCreateSimpleWindow(display, probeWindow, 1, 1, 5, 5, 0, 0, 0);
    CHECK(focusChild != None, "XCreateSimpleWindow for focus child failed");
    XSelectInput(display, focusChild, FocusChangeMask);
    XSetInputFocus(display, focusChild, RevertToParent, CurrentTime);
    CHECK(XCheckTypedWindowEvent(display, probeWindow, FocusOut, &focusEvent),
          "parent-to-child focus change did not queue parent FocusOut");
    CHECK(focusEvent.xfocus.detail == NotifyInferior,
          "parent FocusOut to focused child did not use NotifyInferior");
    CHECK(XCheckTypedWindowEvent(display, focusChild, FocusIn, &focusEvent),
          "parent-to-child focus change did not queue child FocusIn");
    CHECK(focusEvent.xfocus.detail == NotifyAncestor,
          "child FocusIn from parent did not use NotifyAncestor");
    XSetInputFocus(display, None, RevertToParent, CurrentTime);
    XGetInputFocus(display, &focused, &revert);

    /* Per Xlib spec XGetInputFocus reports the actual target: None for None,
     * PointerRoot for PointerRoot. The previous behavior collapsed both into
     * PointerRoot, which was non-conformant.
     */
    CHECK(focused == None,
          "XGetInputFocus after None focus should report None");

    /* Window-to-None per Xlib 10.7.1: the relationship between a window and a
     * non-window focus target is nonlinear (no shared hierarchy), so the leaf
     * gets NotifyNonlinear and each strict ancestor below the root gets
     * NotifyNonlinearVirtual. The root also receives a companion FocusIn with
     * detail NotifyDetailNone, not asserted here because the root has no
     * FocusChangeMask.
     */
    CHECK(XCheckTypedWindowEvent(display, focusChild, FocusOut, &focusEvent),
          "XSetInputFocus(None) did not queue FocusOut on focus leaf");
    CHECK(focusEvent.xfocus.detail == NotifyNonlinear,
          "FocusOut to None on focus leaf did not use NotifyNonlinear");
    CHECK(XCheckTypedWindowEvent(display, probeWindow, FocusOut, &focusEvent),
          "XSetInputFocus(None) did not queue FocusOut on focus ancestor");
    CHECK(focusEvent.xfocus.detail == NotifyNonlinearVirtual,
          "FocusOut to None on focus ancestor did not use "
          "NotifyNonlinearVirtual");

    /* Round-trip the PointerRoot case so a future regression that re-collapses
     * the two non-window targets in XGetInputFocus is caught at this test.
     */
    XSetInputFocus(display, (Window) PointerRoot, RevertToParent, CurrentTime);
    XGetInputFocus(display, &focused, &revert);
    CHECK(focused == (Window) PointerRoot,
          "XGetInputFocus after PointerRoot focus should report PointerRoot");

    /* Destroying the focus window must auto-revert per the recorded revert_to
     * (Xlib spec). Without this the focus state stayed pinned to a freed XID
     * and subsequent key events routed to dead memory. The parent must be
     * mapped: RevertToParent walks past unviewable ancestors, which is what a
     * real X server does too.
     */
    Window revertParent = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 8, 8, 0, 0, 0);
    CHECK(revertParent != None, "XCreateSimpleWindow for revert parent failed");
    XMapWindow(display, revertParent);
    Window revertChild =
        XCreateSimpleWindow(display, revertParent, 0, 0, 4, 4, 0, 0, 0);
    CHECK(revertChild != None, "XCreateSimpleWindow for revert child failed");
    XMapWindow(display, revertChild);
    XSetInputFocus(display, revertChild, RevertToParent, CurrentTime);
    XDestroyWindow(display, revertChild);
    XGetInputFocus(display, &focused, &revert);
    CHECK(focused == revertParent,
          "destroying focus window with RevertToParent did not revert to "
          "parent");
    CHECK(revert == RevertToNone,
          "post-revert revert_to should reset to RevertToNone per spec");
    XSetInputFocus(display, revertParent, RevertToPointerRoot, CurrentTime);
    XDestroyWindow(display, revertParent);
    XGetInputFocus(display, &focused, &revert);
    CHECK(focused == (Window) PointerRoot,
          "destroying focus window with RevertToPointerRoot did not revert "
          "to PointerRoot");

    /* RevertToParent with an unmapped parent walks past it to the next viewable
     * ancestor (per spec's "closest viewable ancestor" clause). Setup note:
     * strict Xlib would BadMatch the XSetInputFocus call below because
     * mappedChild is not viewable (its parent is unmapped). The compat layer
     * does not enforce that check by design - Motif sets focus on widgets
     * before they are fully realized and depends on the call landing. This
     * regression is for the compat-layer revert-walk behavior, not for a
     * spec-conformant client scenario.
     */
    Window unmappedParent = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 8, 8, 0, 0, 0);
    CHECK(unmappedParent != None,
          "XCreateSimpleWindow for unmapped revert parent failed");
    Window mappedChild =
        XCreateSimpleWindow(display, unmappedParent, 0, 0, 4, 4, 0, 0, 0);
    CHECK(mappedChild != None,
          "XCreateSimpleWindow for unmapped-parent child failed");
    XMapWindow(display, mappedChild);
    XSetInputFocus(display, mappedChild, RevertToParent, CurrentTime);
    XDestroyWindow(display, mappedChild);
    XGetInputFocus(display, &focused, &revert);
    CHECK(focused != unmappedParent,
          "RevertToParent landed on an unmapped ancestor instead of "
          "walking up");
    XDestroyWindow(display, unmappedParent);

    /* Cascading destroy must preserve the FocusIn(parent) generated by a
     * child's revert. Earlier code drained the parent's queue after recursion
     * (which discarded that just-queued event); the discard now runs before
     * recursion. Verify by selecting FocusChangeMask on the parent, focusing a
     * mapped child with RevertToParent, then destroying the parent (which
     * cascades to the child). The intermediate FocusIn(parent, NotifyInferior)
     * from the child's revert (child is descendant of parent, so the spec
     * detail is NotifyInferior, not NotifyAncestor) must reach the queue.
     */
    Window cascadeParent = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 8, 8, 0, 0, 0);
    CHECK(cascadeParent != None,
          "XCreateSimpleWindow for cascade parent failed");
    XSelectInput(display, cascadeParent, FocusChangeMask);
    XMapWindow(display, cascadeParent);
    Window cascadeChild =
        XCreateSimpleWindow(display, cascadeParent, 0, 0, 4, 4, 0, 0, 0);
    CHECK(cascadeChild != None, "XCreateSimpleWindow for cascade child failed");
    XMapWindow(display, cascadeChild);
    XSetInputFocus(display, cascadeChild, RevertToParent, CurrentTime);
    while (
        XCheckTypedWindowEvent(display, cascadeParent, FocusIn, &focusEvent)) {
    }
    while (
        XCheckTypedWindowEvent(display, cascadeParent, FocusOut, &focusEvent)) {
    }
    XDestroyWindow(display, cascadeParent);
    Bool sawRevertFocusIn = False;
    while (
        XCheckTypedWindowEvent(display, cascadeParent, FocusIn, &focusEvent)) {
        if (focusEvent.xfocus.detail == NotifyInferior)
            sawRevertFocusIn = True;
    }
    CHECK(sawRevertFocusIn,
          "cascading destroy discarded the child-revert FocusIn on the "
          "parent");

    /* Drain any other events the cascade emitted (FocusOut on the parent from
     * its own auto-revert, DestroyNotify, etc.) so they do not bleed into later
     * subtests that assert XNextEvent ordering.
     */
    while (XPending(display) > 0)
        XNextEvent(display, &focusEvent);

    XDestroyWindow(display, probeWindow);
    XSetInputFocus(display, focusedBefore, revertBefore, CurrentTime);

    CHECK(
        XGrabKeyboard(display, DefaultRootWindow(display), False, GrabModeAsync,
                      GrabModeAsync, CurrentTime) == GrabSuccess,
        "XGrabKeyboard did not report GrabSuccess");
    CHECK(XUngrabKeyboard(display, CurrentTime) == 1, "XUngrabKeyboard failed");

    /* Lookup APIs decode physical keycodes through modifiers. */
    XKeyEvent ev = {0};
    ev.type = KeyPress;
    ev.display = display;
    ev.keycode = XKeysymToKeycode(display, XK_a);
    char buf[8] = {0};
    KeySym lookedUp = NoSymbol;
    Status lookupStatus = 0;

    int n = XLookupString(&ev, buf, sizeof(buf), &lookedUp, NULL);
    CHECK(n == 1 && buf[0] == 'a', "XLookupString did not return 'a'");
    CHECK(lookedUp == XK_a, "XLookupString returned wrong keysym");

    memset(buf, 0, sizeof(buf));
    lookedUp = NoSymbol;
    ev.state = ShiftMask;
    n = XLookupString(&ev, buf, sizeof(buf), &lookedUp, NULL);
    CHECK(n == 1 && buf[0] == 'A', "XLookupString did not return shifted 'A'");
    CHECK(lookedUp == XK_A, "XLookupString returned wrong shifted keysym");

    memset(buf, 0, sizeof(buf));
    lookedUp = NoSymbol;
    lookupStatus = 0;
    n = XmbLookupString(NULL, &ev, buf, sizeof(buf), &lookedUp, &lookupStatus);
    CHECK(n == 1 && buf[0] == 'A',
          "XmbLookupString did not return shifted 'A'");
    CHECK(lookedUp == XK_A, "XmbLookupString returned wrong shifted keysym");
    CHECK(lookupStatus == XLookupBoth,
          "XmbLookupString status should be XLookupBoth for ASCII");

    memset(buf, 0, sizeof(buf));
    lookedUp = NoSymbol;
    lookupStatus = 0;
    n = Xutf8LookupString(NULL, &ev, buf, sizeof(buf), &lookedUp,
                          &lookupStatus);
    CHECK(n == 1 && buf[0] == 'A',
          "Xutf8LookupString did not return shifted 'A'");
    CHECK(lookedUp == XK_A, "Xutf8LookupString returned wrong shifted keysym");
    CHECK(lookupStatus == XLookupBoth,
          "Xutf8LookupString status should be XLookupBoth for ASCII");

    struct {
        KeySym keysym;
        char byte;
        const char *name;
    } controls[] = {
        {XK_Return, '\r', "Return"},       {XK_Tab, '\t', "Tab"},
        {XK_BackSpace, '\b', "BackSpace"}, {XK_Escape, 0x1b, "Escape"},
        {XK_Delete, 0x7f, "Delete"},
    };
    for (size_t i = 0; i < ARRAY_LENGTH(controls); i++) {
        ev.keycode = XKeysymToKeycode(display, controls[i].keysym);
        ev.state = 0;
        memset(buf, 0, sizeof(buf));
        lookedUp = NoSymbol;
        n = XLookupString(&ev, buf, sizeof(buf), &lookedUp, NULL);
        CHECK(n == 1 && buf[0] == controls[i].byte,
              "XLookupString did not return control byte");
        CHECK(lookedUp == controls[i].keysym,
              "XLookupString returned wrong control keysym");

        memset(buf, 0, sizeof(buf));
        lookedUp = NoSymbol;
        lookupStatus = 0;
        n = Xutf8LookupString(NULL, &ev, buf, sizeof(buf), &lookedUp,
                              &lookupStatus);
        CHECK(n == 1 && buf[0] == controls[i].byte,
              "Xutf8LookupString did not return control byte");
        CHECK(lookedUp == controls[i].keysym,
              "Xutf8LookupString returned wrong control keysym");
        CHECK(lookupStatus == XLookupBoth,
              "Xutf8LookupString status should be XLookupBoth for controls");

        memset(buf, 0, sizeof(buf));
        lookedUp = NoSymbol;
        lookupStatus = 0;
        n = XmbLookupString(NULL, &ev, buf, sizeof(buf), &lookedUp,
                            &lookupStatus);
        CHECK(n == 1 && buf[0] == controls[i].byte,
              "XmbLookupString did not return control byte");
        CHECK(lookedUp == controls[i].keysym,
              "XmbLookupString returned wrong control keysym");
        CHECK(lookupStatus == XLookupBoth,
              "XmbLookupString status should be XLookupBoth for controls");
    }
    return 1;
}

/* Drain key events until one for keycode and type arrives, decode it, and
 * report whether ShiftMask was set and which UTF-8 byte the lookup produced.
 * Returns False if no matching event is delivered within the guard budget.
 */
static Bool awaitFakeKeyEvent(Display *display,
                              int type,
                              unsigned int keycode,
                              Bool *shiftOut,
                              char *charOut)
{
    for (int guard = 0; guard < 400; guard++) {
        if (XPending(display) <= 0) {
            XSync(display, False);
            continue;
        }
        XEvent ev;
        XNextEvent(display, &ev);
        if (ev.type != type || ev.xkey.keycode != (keycode & 0xFF))
            continue;
        char buf[8] = {0};
        KeySym keysym = NoSymbol;
        Status status = 0;
        int n = Xutf8LookupString(NULL, &ev.xkey, buf, sizeof(buf), &keysym,
                                  &status);
        *shiftOut = (ev.xkey.state & ShiftMask) ? True : False;
        *charOut = (n == 1) ? buf[0] : '\0';
        return True;
    }
    return False;
}

/* Regression guard for XTestFakeKeyEvent modifier threading: synthetic key
 * events carry no modifier state of their own, so a held fake Shift must be
 * stamped onto later fake key events. Without it, replays cannot type
 * uppercase. Mapping a large top-level window registers it as the XTest replay
 * target so the injected events have somewhere to land.
 */
static int test_xtest_modifiers(Display *display)
{
    Window root = DefaultRootWindow(display);
    int sw = DisplayWidth(display, DefaultScreen(display));
    int sh = DisplayHeight(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, (unsigned) sw,
                                     (unsigned) sh, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");
    XSelectInput(display, win, KeyPressMask | KeyReleaseMask);
    XMapWindow(display, win);
    XSync(display, False);
    XSetInputFocus(display, win, RevertToParent, CurrentTime);
    CHECK(replayTargetWindowId() != 0,
          "mapped window was not registered as the XTest target");

    KeyCode shiftCode = XKeysymToKeycode(display, XK_Shift_L);
    KeyCode hCode = XKeysymToKeycode(display, XK_h);
    CHECK(shiftCode != 0 && hCode != 0,
          "modifier/letter keycode lookup failed");

    while (XPending(display) > 0) {
        XEvent drain;
        XNextEvent(display, &drain);
    }

    Bool shifted = False;
    char produced = '\0';
    XTestFakeKeyEvent(display, shiftCode, True, 0);
    CHECK(awaitFakeKeyEvent(display, KeyPress, shiftCode, &shifted, &produced),
          "no KeyPress delivered for fake Shift press");
    CHECK(!shifted, "fake Shift press carried post-press ShiftMask");

    XTestFakeKeyEvent(display, hCode, True, 0);
    CHECK(awaitFakeKeyEvent(display, KeyPress, hCode, &shifted, &produced),
          "no KeyPress delivered for fake Shift+h");
    CHECK(shifted, "held fake Shift was not threaded onto the key event");
    CHECK(produced == 'H', "fake Shift+h did not decode to uppercase 'H'");

    XTestFakeKeyEvent(display, shiftCode, False, 0);
    CHECK(
        awaitFakeKeyEvent(display, KeyRelease, shiftCode, &shifted, &produced),
        "no KeyRelease delivered for fake Shift release");
    CHECK(shifted, "fake Shift release did not carry pre-release ShiftMask");

    XTestFakeKeyEvent(display, hCode, True, 0);
    CHECK(awaitFakeKeyEvent(display, KeyPress, hCode, &shifted, &produced),
          "no KeyPress delivered after Shift release");
    CHECK(!shifted, "Shift state persisted after the fake release");
    CHECK(produced == 'h', "post-release key did not decode to lowercase 'h'");

    XDestroyWindow(display, win);
    return 1;
}

/* Read the key events the client has until none is left, as one string: "P" or
 * "R" and the keycode, which is the character itself for a printable one and
 * "#" and its number for any other, so "Pa Ra" is a press and a release of a.
 * Only the events the library has already queued are read; callers inject first
 * and XSync to bring them in.
 */
static void xtest_collect_keys(Display *display, char *out, size_t size)
{
    out[0] = '\0';
    XSync(display, False);
    while (XPending(display) > 0) {
        XEvent ev;
        XNextEvent(display, &ev);
        if (ev.type != KeyPress && ev.type != KeyRelease)
            continue;
        char note[16];
        char kind = ev.type == KeyPress ? 'P' : 'R';
        unsigned int keycode = ev.xkey.keycode;
        if (keycode >= 0x21 && keycode <= 0x7e)
            snprintf(note, sizeof(note), "%c%c", kind, (char) keycode);
        else
            snprintf(note, sizeof(note), "%c#%u", kind, keycode);
        if (out[0] != '\0')
            strncat(out, " ", size - strlen(out) - 1);
        strncat(out, note, size - strlen(out) - 1);
    }
}

/* A key injected through XTest is the key the client asked for, also under a
 * focused input context. No input method read it, so none owns it, and a key
 * that is not a plain text key for the layer (the keypad) must not be dropped
 * in the hope that text follows.
 */
static int test_xtest_key_under_focused_context(Display *display)
{
    Window root = DefaultRootWindow(display);
    int sw = DisplayWidth(display, DefaultScreen(display));
    int sh = DisplayHeight(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, (unsigned) sw,
                                     (unsigned) sh, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");
    XSelectInput(display, win, KeyPressMask | KeyReleaseMask);
    XMapWindow(display, win);
    XSync(display, False);
    XSetInputFocus(display, win, RevertToParent, CurrentTime);
    CHECK(replayTargetWindowId() != 0,
          "mapped window was not registered as the XTest target");
    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "XCreateIC failed");
    XSetICFocus(ic);
    char got[64];
    xtest_collect_keys(display, got, sizeof(got));

    KeyCode keypad = XKeysymToKeycode(display, XK_KP_1);
    CHECK(keypad != 0, "no keycode for the keypad 1");
    CHECK(XTestFakeKeyEvent(display, keypad, True, 0) == 1, "press refused");
    CHECK(XTestFakeKeyEvent(display, keypad, False, 0) == 1, "release refused");
    xtest_collect_keys(display, got, sizeof(got));
    char want[64];
    snprintf(want, sizeof(want), "P#%u R#%u", (unsigned) keypad,
             (unsigned) keypad);
    CHECK(strcmp(got, want) == 0,
          "XTest keypad key under a focused context was not delivered");

    CHECK(XTestFakeKeyEvent(display, 'a', True, 0) == 1, "press refused");
    CHECK(XTestFakeKeyEvent(display, 'a', False, 0) == 1, "release refused");
    xtest_collect_keys(display, got, sizeof(got));
    CHECK(strcmp(got, "Pa Ra") == 0,
          "XTest letter under a focused context was not delivered as typed");

    XUnsetICFocus(ic);
    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    return 1;
}

/* The converter turns a user event into a key only when it is of the library's
 * own type. A client that also uses SDL, and posts a user event of its own with
 * the code XTest keys carry, must not type a key.
 */
static int test_xtest_key_needs_the_library_event_type(Display *display)
{
    Window root = DefaultRootWindow(display);
    int sw = DisplayWidth(display, DefaultScreen(display));
    int sh = DisplayHeight(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, (unsigned) sw,
                                     (unsigned) sh, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");
    XSelectInput(display, win, KeyPressMask | KeyReleaseMask);
    XMapWindow(display, win);
    XSync(display, False);
    XSetInputFocus(display, win, RevertToParent, CurrentTime);
    CHECK(replayTargetWindowId() != 0,
          "mapped window was not registered as the XTest target");
    char got[64];
    xtest_collect_keys(display, got, sizeof(got));

    Uint32 foreignType = SDL_RegisterEvents(1);
    CHECK(foreignType != (Uint32) -1, "no event type for the client");
    SDL_Event foreign;
    SDL_zero(foreign);
    foreign.type = foreignType;
    foreign.user.windowID = replayTargetWindowId();
    foreign.user.code = INJECTED_KEY_EVENT_CODE;
    foreign.user.data1 = (void *) (uintptr_t) 'q';
    foreign.user.data2 = (void *) (uintptr_t) INJECTED_KEY_PRESSED;
    CHECK(SDL_PushEvent(&foreign) == 1, "could not queue the client's event");

    /* The key after it proves the queue was read to its end. */
    CHECK(XTestFakeKeyEvent(display, 'a', True, 0) == 1, "press refused");
    CHECK(XTestFakeKeyEvent(display, 'a', False, 0) == 1, "release refused");
    xtest_collect_keys(display, got, sizeof(got));
    CHECK(strcmp(got, "Pa Ra") == 0,
          "a user event of another type with the XTest key code typed a key");

    XDestroyWindow(display, win);
    return 1;
}

static int test_gc(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    GC defaultGc = DefaultGC(display, DefaultScreen(display));
    CHECK(defaultGc != NULL, "DefaultGC returned NULL");
    CHECK(XGContextFromGC(defaultGc) != None, "DefaultGC has no XID");
    CHECK(GET_GC(defaultGc)->generation == 0,
          "DefaultGC generation was not initialized");
    XGCValues defaultValues;
    CHECK(XGetGCValues(display, defaultGc, GCForeground | GCBackground,
                       &defaultValues),
          "XGetGCValues failed for DefaultGC");
    CHECK(
        defaultValues.foreground == BlackPixel(display, DefaultScreen(display)),
        "DefaultGC foreground did not match BlackPixel");
    CHECK(
        defaultValues.background == WhitePixel(display, DefaultScreen(display)),
        "DefaultGC background did not match WhitePixel");
    CHECK(defaultValues.foreground <
                  (1ul << DefaultDepth(display, DefaultScreen(display))) &&
              defaultValues.background <
                  (1ul << DefaultDepth(display, DefaultScreen(display))),
          "DefaultGC pixels exceeded DefaultDepth range");

    GC gc = XCreateGC(display, root, 0, NULL);
    CHECK(gc != NULL, "XCreateGC returned NULL");
    CHECK(GET_GC(gc)->generation == 0, "new GC generation was not initialized");

    CHECK(XSetState(display, gc, 0x11223344, 0x55667788, GXxor, 0x00ffffff),
          "XSetState failed");

    XGCValues values;
    CHECK(XGetGCValues(display, gc,
                       GCForeground | GCBackground | GCFunction | GCPlaneMask,
                       &values),
          "XGetGCValues failed");
    CHECK(values.foreground == 0x11223344, "foreground did not round-trip");
    CHECK(values.background == 0x55667788, "background did not round-trip");
    CHECK(values.function == GXxor, "function did not round-trip");
    CHECK(values.plane_mask == 0x00ffffff, "plane mask did not round-trip");

    Pixmap pixmap = XCreatePixmap(
        display, root, 2, 2, DefaultDepth(display, DefaultScreen(display)));
    CHECK(pixmap != None, "XCreatePixmap for GC state failed");
    CHECK(XSetTile(display, gc, pixmap), "XSetTile failed");
    CHECK(XSetStipple(display, gc, pixmap), "XSetStipple failed");
    Pixmap clipBitmap = XCreatePixmap(display, root, 2, 2, 1);
    CHECK(XSetClipMask(display, gc, clipBitmap), "XSetClipMask failed");
    CHECK(XGetGCValues(display, gc, GCTile | GCStipple | GCClipMask, &values),
          "XGetGCValues for pixmap state failed");
    CHECK(values.tile == pixmap, "tile did not round-trip");
    CHECK(values.stipple == pixmap, "stipple did not round-trip");
    CHECK(values.clip_mask == clipBitmap, "clip mask did not round-trip");

    XFreePixmap(display, clipBitmap);

    CHECK(XSetArcMode(display, gc, ArcChord), "XSetArcMode failed");
    CHECK(XSetFillStyle(display, gc, FillTiled), "XSetFillStyle failed");
    CHECK(XSetFillRule(display, gc, WindingRule), "XSetFillRule failed");
    CHECK(XGetGCValues(display, gc, GCArcMode | GCFillStyle | GCFillRule,
                       &values),
          "XGetGCValues for GC convenience setters failed");
    CHECK(values.arc_mode == ArcChord && values.fill_style == FillTiled &&
              values.fill_rule == WindingRule,
          "GC convenience setters did not round-trip");

    /* Generation counter: every GC mutator bumps it so a future per-renderer
     * state cache can skip redundant SDL pushes.
     */
    GraphicContext *gContext = GET_GC(gc);
    CHECK(gContext != NULL, "GET_GC returned NULL");
    unsigned long gen = gContext->generation;
    XSetForeground(display, gc, 0x123456);
    CHECK(gContext->generation > gen,
          "XSetForeground did not bump GC generation");
    gen = gContext->generation;
    XSetBackground(display, gc, 0x654321);
    CHECK(gContext->generation > gen,
          "XSetBackground did not bump GC generation");
    gen = gContext->generation;
    XGCValues genValues = {.function = GXcopy};
    XChangeGC(display, gc, GCFunction, &genValues);
    CHECK(gContext->generation > gen, "XChangeGC did not bump GC generation");

    /* XSetClipRectangles: rectangles stick, clip origin round-trips. */
    XRectangle clipRects[2] = {
        {.x = 0, .y = 0, .width = 4, .height = 4},
        {.x = 10, .y = 10, .width = 4, .height = 4},
    };
    CHECK(XSetClipRectangles(display, gc, 5, 6, clipRects, 2, Unsorted),
          "XSetClipRectangles failed");
    XGCValues clipOut = {0};
    CHECK(XGetGCValues(display, gc, GCClipXOrigin | GCClipYOrigin, &clipOut),
          "XGetGCValues for clip origin failed");
    CHECK(clipOut.clip_x_origin == 5 && clipOut.clip_y_origin == 6,
          "clip origin did not round-trip after XSetClipRectangles");
    Region region = XCreateRegion();
    CHECK(region != NULL, "XCreateRegion failed");
    XUnionRectWithRegion(&clipRects[0], region, region);
    XUnionRectWithRegion(&clipRects[1], region, region);
    CHECK(XSetRegion(display, gc, region), "XSetRegion failed");
    CHECK(gContext->clipRectanglesSet && gContext->clipRectCount == 2,
          "XSetRegion did not preserve region rect count in GC clip");
    XDestroyRegion(region);
    CHECK(XSetClipMask(display, gc, None), "XSetClipMask(None) failed");

    /* Clip rectangles must actually clip the SDL render path. */
    Pixmap clipPixmap = XCreatePixmap(
        display, root, 16, 16, DefaultDepth(display, DefaultScreen(display)));
    CHECK(clipPixmap != None, "XCreatePixmap for clip drawing failed");
    GC clipGc = XCreateGC(display, clipPixmap, 0, NULL);
    CHECK(clipGc != NULL, "XCreateGC for clip drawing failed");
    CHECK(XSetForeground(display, clipGc, 0xff000000),
          "XSetForeground black failed");
    CHECK(XFillRectangle(display, clipPixmap, clipGc, 0, 0, 16, 16),
          "initial fill failed");
    XRectangle innerRect = {.x = 4, .y = 4, .width = 4, .height = 4};
    CHECK(XSetClipRectangles(display, clipGc, 0, 0, &innerRect, 1, Unsorted),
          "XSetClipRectangles for draw failed");
    CHECK(XSetForeground(display, clipGc, 0xffff0000),
          "XSetForeground red failed");
    CHECK(XFillRectangle(display, clipPixmap, clipGc, 0, 0, 16, 16),
          "clipped fill failed");
    SDL_Renderer *clipRenderer = NULL;
    GET_RENDERER(clipPixmap, clipRenderer);
    SDL_Surface *clipSurface = getRenderSurface(clipRenderer);
    CHECK(clipSurface != NULL, "getRenderSurface for clip drawing failed");
    CHECK(pixel_is_rgb(clipSurface, 5, 5, 255, 0, 0),
          "clip rectangle did not allow inside pixel");
    CHECK(pixel_is_rgb(clipSurface, 2, 2, 0, 0, 0),
          "clip rectangle allowed outside pixel");
    SDL_FreeSurface(clipSurface);
    XFreeGC(display, clipGc);
    XFreePixmap(display, clipPixmap);

    Window clipTop =
        XCreateSimpleWindow(display, root, 0, 0, 16, 24, 0, 0, 0xFF000000);
    CHECK(clipTop != None, "ancestor clip top-level creation failed");
    Window clipParent =
        XCreateSimpleWindow(display, clipTop, 0, 0, 16, 10, 0, 0, 0xFF000000);
    CHECK(clipParent != None, "ancestor clip parent creation failed");
    Window clipOverflow = XCreateSimpleWindow(display, clipParent, 0, 0, 16, 24,
                                              0, 0, 0xFF000000);
    CHECK(clipOverflow != None, "ancestor clip child creation failed");
    CHECK(XMapWindow(display, clipOverflow), "ancestor clip child map failed");
    CHECK(XMapWindow(display, clipParent), "ancestor clip parent map failed");
    CHECK(XMapWindow(display, clipTop), "ancestor clip top-level map failed");

    GC ancestorGc = XCreateGC(display, clipTop, 0, NULL);
    CHECK(ancestorGc != NULL, "ancestor clip GC creation failed");
    CHECK(XSetForeground(display, ancestorGc, 0xFF000000),
          "ancestor clip black foreground failed");
    CHECK(XFillRectangle(display, clipTop, ancestorGc, 0, 0, 16, 24),
          "ancestor clip top-level clear failed");
    CHECK(XSetForeground(display, ancestorGc, 0xFFFF0000),
          "ancestor clip red foreground failed");
    CHECK(XFillRectangle(display, clipOverflow, ancestorGc, 0, 0, 16, 24),
          "ancestor clip overflow draw failed");
    SDL_Renderer *ancestorRenderer = NULL;
    GET_RENDERER(clipTop, ancestorRenderer);
    SDL_Surface *ancestorSurface = getRenderSurface(ancestorRenderer);
    CHECK(ancestorSurface != NULL, "ancestor clip surface readback failed");
    CHECK(pixel_is_rgb(ancestorSurface, 2, 8, 255, 0, 0),
          "ancestor clip removed visible child pixel");
    CHECK(pixel_is_rgb(ancestorSurface, 2, 12, 0, 0, 0),
          "ancestor clip allowed child to draw outside parent");
    SDL_FreeSurface(ancestorSurface);

    XFreeGC(display, ancestorGc);
    XDestroyWindow(display, clipTop);

    /* Aggressive GC clipping must not block Expose generation. */
    Window exposeWindow =
        XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    XSelectInput(display, exposeWindow, ExposureMask);
    XMapWindow(display, exposeWindow);
    XEvent drainEv;
    while (XCheckWindowEvent(display, exposeWindow, ExposureMask, &drainEv)) {
    }
    GC exposeGc = XCreateGC(display, exposeWindow, 0, NULL);
    XRectangle smallClip = {.x = 0, .y = 0, .width = 4, .height = 4};
    XSetClipRectangles(display, exposeGc, 0, 0, &smallClip, 1, Unsorted);
    CHECK(XClearArea(display, exposeWindow, 8, 8, 16, 16, True),
          "XClearArea failed");
    CHECK(XCheckWindowEvent(display, exposeWindow, ExposureMask, &drainEv),
          "Expose was suppressed by GC clip");
    CHECK(drainEv.xexpose.x == 8 && drainEv.xexpose.y == 8,
          "Expose rectangle was wrong");
    XFreeGC(display, exposeGc);
    XDestroyWindow(display, exposeWindow);

    XFreeGC(display, gc);
    XFreePixmap(display, pixmap);
    return 1;
}

static int test_compat_stubs(Display *display)
{
    CHECK(XMaxRequestSize(display) > 0,
          "XMaxRequestSize returned no usable limit");
    CHECK(XExtendedMaxRequestSize(display) == 0,
          "XExtendedMaxRequestSize should report no BIG-REQUESTS support");

    int major = 0;
    int minor = 0;
    CHECK(XkbUseExtension(display, &major, &minor),
          "XkbUseExtension probe failed");
    CHECK(major == XkbMajorVersion && minor == XkbMinorVersion,
          "XkbUseExtension returned unexpected version");
    Bool supported = False;
    CHECK(XkbSetDetectableAutoRepeat(display, True, &supported) && supported,
          "XkbSetDetectableAutoRepeat did not report support");

    CHECK(XAutoRepeatOff(display) == 1 && XAutoRepeatOn(display) == 1,
          "auto-repeat compatibility calls failed");
    int accelNumer = 0;
    int accelDenom = 0;
    int threshold = -1;
    CHECK(
        XGetPointerControl(display, &accelNumer, &accelDenom, &threshold) == 1,
        "XGetPointerControl failed");
    CHECK(accelNumer == 1 && accelDenom == 1 && threshold == 0,
          "unexpected pointer control defaults");
    CHECK(XChangePointerControl(display, True, True, 1, 1, 0) == 1,
          "XChangePointerControl failed");

    XKeyboardState keyboardState;
    CHECK(XGetKeyboardControl(display, &keyboardState) == 1,
          "XGetKeyboardControl failed");
    CHECK(keyboardState.global_auto_repeat == AutoRepeatModeOn,
          "unexpected keyboard auto-repeat default");
    XKeyboardControl keyboardControl;
    memset(&keyboardControl, 0, sizeof(keyboardControl));
    CHECK(XChangeKeyboardControl(display, 0, &keyboardControl) == 1,
          "XChangeKeyboardControl failed");

    Window root = RootWindow(display, DefaultScreen(display));
    unsigned int bestWidth = 0;
    unsigned int bestHeight = 0;
    CHECK(XQueryBestSize(display, CursorShape, root, 17, 19, &bestWidth,
                         &bestHeight),
          "XQueryBestSize failed");
    CHECK(bestWidth == 17 && bestHeight == 19,
          "XQueryBestSize changed dimensions");
    CHECK(XQueryBestTile(display, root, 11, 13, &bestWidth, &bestHeight),
          "XQueryBestTile failed");
    CHECK(bestWidth == 11 && bestHeight == 13,
          "XQueryBestTile changed dimensions");
    CHECK(XQueryBestStipple(display, root, 7, 5, &bestWidth, &bestHeight),
          "XQueryBestStipple failed");
    CHECK(bestWidth == 7 && bestHeight == 5,
          "XQueryBestStipple changed dimensions");

    char errorText[32];
    CHECK(XGetErrorText(display, BadWindow, errorText, sizeof(errorText)) == 0,
          "XGetErrorText failed");
    CHECK(errorText[0] != '\0', "XGetErrorText returned an empty message");
    CHECK(XGetErrorDatabaseText(display, "XlibMessage", "Missing", "fallback",
                                errorText, sizeof(errorText)) == 0,
          "XGetErrorDatabaseText failed");
    CHECK(!strcmp(errorText, "fallback"),
          "XGetErrorDatabaseText ignored fallback");

    XIOErrorHandler previous = XSetIOErrorHandler(ignored_io_error);
    CHECK(XSetIOErrorHandler(previous) == ignored_io_error,
          "XSetIOErrorHandler did not return previous handler");

    /* XParseGeometry parses the standard X geometry string form. */
    int gx = -1, gy = -1;
    unsigned int gw = 0, gh = 0;
    int mask = XParseGeometry("800x600+10-20", &gx, &gy, &gw, &gh);
    CHECK(mask == (WidthValue | HeightValue | XValue | YValue | YNegative),
          "XParseGeometry full spec mask wrong");
    CHECK(gw == 800 && gh == 600 && gx == 10 && gy == -20,
          "XParseGeometry full spec values wrong");
    gx = gy = 99;
    gw = gh = 99;
    mask = XParseGeometry("+10+10", &gx, &gy, &gw, &gh);
    CHECK(mask == (XValue | YValue) && gx == 10 && gy == 10,
          "XParseGeometry position-only failed");
    CHECK(gw == 99 && gh == 99, "XParseGeometry overwrote unset width/height");
    gx = gy = 99;
    mask = XParseGeometry("-0-0", &gx, &gy, &gw, &gh);
    CHECK(
        mask == (XValue | XNegative | YValue | YNegative) && gx == 0 && gy == 0,
        "XParseGeometry negative-zero failed");
    mask = XParseGeometry("", &gx, &gy, &gw, &gh);
    CHECK(mask == NoValue, "XParseGeometry empty string should return NoValue");
    mask = XParseGeometry("bogus", &gx, &gy, &gw, &gh);
    CHECK(mask == 0, "XParseGeometry bogus should return 0");

    XSizeHints geomHints;
    memset(&geomHints, 0, sizeof(geomHints));
    geomHints.flags = PBaseSize | PMinSize | PResizeInc;
    geomHints.base_width = 10;
    geomHints.base_height = 20;
    geomHints.min_width = 30;
    geomHints.min_height = 40;
    geomHints.width_inc = 5;
    geomHints.height_inc = 7;
    int wx = -1, wy = -1, ww = 0, wh = 0, gravity = 0;
    mask = XWMGeometry(display, DefaultScreen(display), NULL, "8x6-0-0", 2,
                       &geomHints, &wx, &wy, &ww, &wh, &gravity);
    CHECK(mask == (XNegative | YNegative),
          "XWMGeometry default negative mask wrong");
    CHECK(ww == 50 && wh == 62, "XWMGeometry did not apply increments/base");
    CHECK(wx == DisplayWidth(display, DefaultScreen(display)) - ww - 4 &&
              wy == DisplayHeight(display, DefaultScreen(display)) - wh - 4,
          "XWMGeometry default negative position wrong");
    CHECK(gravity == SouthEastGravity,
          "XWMGeometry default negative gravity wrong");

    mask = XWMGeometry(display, DefaultScreen(display), "4x3-10+12", "8x6+1+2",
                       1, &geomHints, &wx, &wy, &ww, &wh, &gravity);
    CHECK(mask == (WidthValue | HeightValue | XValue | XNegative | YValue),
          "XWMGeometry user mask wrong");
    CHECK(ww == 30 && wh == 41, "XWMGeometry user size did not apply hints");
    CHECK(wx == DisplayWidth(display, DefaultScreen(display)) - 10 - ww - 2 &&
              wy == 12,
          "XWMGeometry user position wrong");
    CHECK(gravity == NorthEastGravity, "XWMGeometry user gravity wrong");

    mask = XGeometry(display, DefaultScreen(display), "80x24", "120x40-0-0", 1,
                     8, 16, 4, 6, &wx, &wy, &ww, &wh);
    CHECK(mask == (WidthValue | HeightValue),
          "XGeometry returned default position bits");
    CHECK(ww == 80 && wh == 24, "XGeometry did not preserve unit width/height");
    CHECK(wx == DisplayWidth(display, DefaultScreen(display)) - (120 * 8 + 4) -
                      2 &&
              wy == DisplayHeight(display, DefaultScreen(display)) -
                        (40 * 16 + 6) - 2,
          "XGeometry did not use default size for default negative position");

    mask = XGeometry(display, DefaultScreen(display), "80x24+7-9", "120x40+1+2",
                     2, 8, 16, 4, 6, &wx, &wy, &ww, &wh);
    CHECK(mask == (WidthValue | HeightValue | XValue | YValue | YNegative),
          "XGeometry user mask wrong");
    CHECK(ww == 80 && wh == 24, "XGeometry user size was converted to pixels");
    CHECK(wx == 7 && wy == DisplayHeight(display, DefaultScreen(display)) -
                               (24 * 16 + 6) - 4 - 9,
          "XGeometry user position wrong");

    mask = XGeometry(display, DefaultScreen(display), NULL, "120x40-0-0", 1, 0,
                     0, 4, 6, &wx, &wy, &ww, &wh);
    CHECK(mask == NoValue, "XGeometry default-only mask wrong");
    CHECK(wx == DisplayWidth(display, DefaultScreen(display)) - 4 - 2 &&
              wy == DisplayHeight(display, DefaultScreen(display)) - 6 - 2,
          "XGeometry did not preserve zero unit sizes");

    /* The negative-anchor pixel-arithmetic path must saturate when the font
     * cell times the parsed unit count overflows int. The test drives the
     * satMulAdd path with a small parseable spec (so upstream XParseGeometry's
     * signed int math stays in range) and a huge font cell argument;
     * clampInt64ToInt clamps the result.
     */
    int saturatedX = -1;
    int saturatedY = -1;
    int saturatedW = -1;
    int saturatedH = -1;
    XGeometry(display, DefaultScreen(display), "100x100-0-0", "10x10+0+0", 0,
              INT_MAX / 2, INT_MAX / 2, 0, 0, &saturatedX, &saturatedY,
              &saturatedW, &saturatedH);
    CHECK(saturatedW == 100 && saturatedH == 100,
          "XGeometry parsed width/height was clobbered");

    /* anchorPixelWidth = 100 * (INT_MAX/2) is far above INT_MAX, so
     * DisplayWidth - anchorPixelWidth - border clamps to INT_MIN.
     */
    CHECK(saturatedX == INT_MIN,
          "XGeometry negative-anchor X did not saturate at INT_MIN");
    CHECK(saturatedY == INT_MIN,
          "XGeometry negative-anchor Y did not saturate at INT_MIN");

    return 1;
}

static int test_colors(Display *display)
{
    Colormap colormap = DefaultColormap(display, DefaultScreen(display));
    CHECK(colormap != None && colormap != (Colormap) 1 &&
              colormap != (Colormap) 2,
          "DefaultColormap still uses a placeholder id");
    Colormap created = XCreateColormap(
        display, RootWindow(display, DefaultScreen(display)),
        DefaultVisual(display, DefaultScreen(display)), AllocNone);
    CHECK(created != None && created != colormap && created != (Colormap) 1 &&
              created != (Colormap) 2,
          "XCreateColormap did not return a real resource id");
    CHECK(XFreeColormap(display, created),
          "XFreeColormap failed for created colormap");

    XColor exact;
    memset(&exact, 0, sizeof(exact));
    CHECK(XParseColor(display, colormap, "#123456", &exact),
          "XParseColor #rrggbb failed");
    CHECK(exact.red == 0x1200 && exact.green == 0x3400 && exact.blue == 0x5600,
          "XParseColor #rrggbb returned wrong components");
    CHECK((exact.flags & (DoRed | DoGreen | DoBlue)) ==
              (DoRed | DoGreen | DoBlue),
          "XParseColor did not set component flags");

    memset(&exact, 0, sizeof(exact));
    CHECK(XParseColor(display, colormap, "#abc", &exact),
          "XParseColor #rgb failed");
    CHECK(exact.red == 0xa000 && exact.green == 0xb000 && exact.blue == 0xc000,
          "XParseColor #rgb returned wrong components");

    memset(&exact, 0, sizeof(exact));
    CHECK(XParseColor(display, colormap, "rgb:e5/e5/e5", &exact),
          "XParseColor rgb:r/g/b failed");
    CHECK(exact.red == 0xe5e5 && exact.green == 0xe5e5 &&
              exact.blue == 0xe5e5 && exact.pixel == 0xFFE5E5E5,
          "XParseColor rgb:r/g/b returned wrong components");
    memset(&exact, 0, sizeof(exact));
    CHECK(XParseColor(display, colormap, "rgb:f/f/f", &exact),
          "XParseColor rgb:f/f/f failed");
    CHECK(exact.red == 0xffff && exact.green == 0xffff && exact.blue == 0xffff,
          "XParseColor rgb: single-digit not bit-replicated to full intensity");

    XColor screen;
    memset(&exact, 0, sizeof(exact));
    memset(&screen, 0, sizeof(screen));
    CHECK(XLookupColor(display, colormap, "lightgray", &exact, &screen),
          "XLookupColor named color failed");
    CHECK(exact.pixel == screen.pixel && exact.red == screen.red,
          "XLookupColor did not copy exact color to screen color");

    memset(&exact, 0, sizeof(exact));
    memset(&screen, 0, sizeof(screen));
    CHECK(XAllocNamedColor(display, colormap, "red", &screen, &exact),
          "XAllocNamedColor red failed");
    CHECK(exact.pixel == 0xFFFF0000 && screen.pixel == exact.pixel,
          "named red did not use ARGB pixel encoding");
    CHECK(exact.red == 0xffff && exact.green == 0 && exact.blue == 0,
          "named red returned wrong components");

    XColor query = {.pixel = exact.pixel};
    CHECK(XQueryColors(display, colormap, &query, 1), "XQueryColors failed");
    CHECK(query.red == 0xffff && query.green == 0 && query.blue == 0,
          "XQueryColors decoded ARGB pixels incorrectly");

    CHECK(DefaultVisual(display, DefaultScreen(display))->CLASS_ATTRIBUTE ==
              TrueColor,
          "default visual should be TrueColor");
    unsigned long plane = ~0UL, pixel = ~0UL;
    CHECK(!XAllocColorCells(display, colormap, False, &plane, 1, &pixel, 1) &&
              plane == 0 && pixel == 0,
          "TrueColor unexpectedly allocated writable cells");
    XColor green = {.green = 0xffff, .flags = DoRed | DoGreen | DoBlue};
    CHECK(XAllocColor(display, colormap, &green),
          "read-only color allocation failed");
    green.pixel = exact.pixel;
    CHECK(!XStoreColor(display, colormap, &green) &&
              !XStoreColors(display, colormap, &green, 1) &&
              !XStoreNamedColor(display, colormap, "green", green.pixel,
                                green.flags),
          "TrueColor accepted a write to a read-only cell");
    CHECK(XQueryColors(display, colormap, &query, 1) && query.red == 0xffff &&
              query.green == 0 && query.blue == 0,
          "TrueColor changed a read-only cell");

    Window root = RootWindow(display, DefaultScreen(display));
    Pixmap pixmap = XCreatePixmap(
        display, root, 2, 2, DefaultDepth(display, DefaultScreen(display)));
    CHECK(pixmap != None, "XCreatePixmap for named color draw failed");
    GC gc = XCreateGC(display, pixmap, 0, NULL);
    CHECK(gc != NULL, "XCreateGC for named color draw failed");
    CHECK(XSetForeground(display, gc, screen.pixel),
          "XSetForeground for named color draw failed");
    CHECK(XDrawPoint(display, pixmap, gc, 0, 0),
          "XDrawPoint for named color draw failed");
    SDL_Renderer *renderer = NULL;
    GET_RENDERER(pixmap, renderer);
    SDL_Surface *surface = getRenderSurface(renderer);
    CHECK(surface != NULL, "getRenderSurface for named color draw failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 255, 0, 0),
          "drawing with named red rendered the wrong color");
    SDL_FreeSurface(surface);
    XFreeGC(display, gc);
    XFreePixmap(display, pixmap);

    exact.pixel = 0x12345678;
    screen.pixel = 0x87654321;
    CHECK(!XParseColor(display, colormap, "#12xx56", &exact),
          "XParseColor accepted invalid hex");
    CHECK(!XParseColor(display, colormap, "rgb:e5/e5", &exact),
          "XParseColor accepted invalid rgb spec");
    CHECK(!XLookupColor(display, colormap, "not-a-real-color", &exact, &screen),
          "XLookupColor accepted invalid color");
    CHECK(!XAllocNamedColor(display, colormap, "not-a-real-color", &screen,
                            &exact),
          "XAllocNamedColor accepted invalid color");

    /* XSetRGBColormaps / XGetRGBColormaps round-trip. Locks in the ICCCM
     * section 6.4 wire-format ordering (visualid, killid, colormap, red_max,
     * red_mult, green_max, green_mult, blue_max, blue_mult, base_pixel). If
     * anyone edits the field order in one direction without the other, this
     * test fails.
     */
    Window stdCmapTarget = RootWindow(display, DefaultScreen(display));
    Atom rgbProbe = XInternAtom(display, "_LIBX11_COMPAT_TEST_RGB", False);
    XStandardColormap inCmap = {0};
    inCmap.colormap = colormap;
    inCmap.red_max = 31;
    inCmap.red_mult = 0x800;
    inCmap.green_max = 63;
    inCmap.green_mult = 0x20;
    inCmap.blue_max = 31;
    inCmap.blue_mult = 1;
    inCmap.base_pixel = 0x42;
    inCmap.visualid =
        XVisualIDFromVisual(DefaultVisual(display, DefaultScreen(display)));
    inCmap.killid = (XID) 0x99;
    XSetRGBColormaps(display, stdCmapTarget, &inCmap, 1, rgbProbe);
    XStandardColormap *outCmap = NULL;
    int outCount = 0;
    CHECK(
        XGetRGBColormaps(display, stdCmapTarget, &outCmap, &outCount, rgbProbe),
        "XGetRGBColormaps did not find the entry just installed");
    CHECK(outCount == 1, "XGetRGBColormaps returned wrong count");
    CHECK(outCmap[0].visualid == inCmap.visualid &&
              outCmap[0].killid == inCmap.killid &&
              outCmap[0].colormap == inCmap.colormap &&
              outCmap[0].red_max == 31 && outCmap[0].red_mult == 0x800 &&
              outCmap[0].green_max == 63 && outCmap[0].green_mult == 0x20 &&
              outCmap[0].blue_max == 31 && outCmap[0].blue_mult == 1 &&
              outCmap[0].base_pixel == 0x42,
          "XStandardColormap fields did not round-trip");
    XFree(outCmap);
    XDeleteProperty(display, stdCmapTarget, rgbProbe);

    return 1;
}

static int pixel_is_rgb(SDL_Surface *surface,
                        int x,
                        int y,
                        Uint8 red,
                        Uint8 green,
                        Uint8 blue)
{
    return pixel_is_rgba(surface, x, y, red, green, blue, 255);
}

static int pixel_is_rgba(SDL_Surface *surface,
                         int x,
                         int y,
                         Uint8 red,
                         Uint8 green,
                         Uint8 blue,
                         Uint8 alpha)
{
    Uint8 gotRed = 0;
    Uint8 gotGreen = 0;
    Uint8 gotBlue = 0;
    Uint8 gotAlpha = 0;
    SDL_GetRGBA(getPixel(surface, (unsigned int) x, (unsigned int) y),
                XC_SURFACE_FORMAT(surface), &gotRed, &gotGreen, &gotBlue,
                &gotAlpha);
    return gotRed == red && gotGreen == green && gotBlue == blue &&
           gotAlpha == alpha;
}

static int pixel_is_between_black_and_white(SDL_Surface *surface, int x, int y)
{
    Uint8 red = 0;
    Uint8 green = 0;
    Uint8 blue = 0;
    Uint8 alpha = 0;
    SDL_GetRGBA(getPixel(surface, (unsigned int) x, (unsigned int) y),
                XC_SURFACE_FORMAT(surface), &red, &green, &blue, &alpha);
    return alpha == 255 && red == green && green == blue && red > 0 &&
           red < 255;
}

static int count_rgb_pixels(SDL_Surface *surface,
                            Uint8 red,
                            Uint8 green,
                            Uint8 blue)
{
    int count = 0;
    for (int y = 0; y < surface->h; y++) {
        for (int x = 0; x < surface->w; x++) {
            if (pixel_is_rgb(surface, x, y, red, green, blue))
                count++;
        }
    }
    return count;
}

/* Read the pixmap back and count pure-black pixels, or -1 if readback fails.
 * Used to prove each text draw put ink down on its own, not riding on a
 * previous draw's pixels.
 */
static int readback_black_count(SDL_Renderer *renderer)
{
    SDL_Surface *surface = getRenderSurface(renderer);
    if (!surface)
        return -1;
    int count = count_rgb_pixels(surface, 0, 0, 0);
    SDL_FreeSurface(surface);
    return count;
}

/* Rightmost x column holding a black pixel, or -1 if the surface is blank. Lets
 * a text draw prove that per-item deltas advance ink horizontally.
 */
static int readback_rightmost_black(SDL_Renderer *renderer)
{
    SDL_Surface *surface = getRenderSurface(renderer);
    if (!surface)
        return -1;
    int rightmost = -1;
    for (int y = 0; y < surface->h; y++) {
        for (int x = surface->w - 1; x > rightmost; x--) {
            if (pixel_is_rgb(surface, x, y, 0, 0, 0)) {
                rightmost = x;
                break;
            }
        }
    }
    SDL_FreeSurface(surface);
    return rightmost;
}

static int exercise_fixed_font_program(Display *display)
{
    XFontStruct *fixed = XLoadQueryFont(display, "fixed");
    CHECK(fixed != NULL && fixed->fid != None, "fixed alias did not load");
    unsigned long fontNameAtom = None;
    CHECK(
        XGetFontProperty(fixed, XA_FONT, &fontNameAtom) && fontNameAtom != None,
        "fixed alias XA_FONT property did not resolve");
    char *fontName = XGetAtomName(display, (Atom) fontNameAtom);
    CHECK(fontName && *fontName, "fixed alias XA_FONT atom has no name");
    XFree(fontName);
    CHECK(fixed->ascent == 11 && fixed->descent == 2,
          "fixed alias did not use core 6x13 ascent/descent");
    CHECK(fixed->min_bounds.width == 6 && fixed->max_bounds.width == 6,
          "fixed alias did not use core 6x13 width");
    CHECK(XTextWidth(fixed, "Motif", 5) == 30,
          "fixed alias XTextWidth did not use core width");
    CHECK(XTextWidth(fixed, "\xc3\xa9", 2) == 12,
          "fixed alias XTextWidth did not count core-font bytes");
    const char fixedWithNul[] = {'A', '\0', 'B'};
    CHECK(XTextWidth(fixed, fixedWithNul, 3) == 18,
          "fixed alias XTextWidth did not honor byte count through NUL");
    XChar2b fixedWide[] = {{0, 0xe9}};
    CHECK(XTextWidth16(fixed, fixedWide, 1) == 6,
          "fixed alias XTextWidth16 did not count 16-bit characters");

    XFontStruct *upperFixed = XLoadQueryFont(display, "Fixed");
    CHECK(upperFixed != NULL && upperFixed->fid != None,
          "capitalized Fixed alias did not load");
    CHECK(upperFixed->ascent == 11 && upperFixed->descent == 2,
          "capitalized Fixed alias did not use core 6x13 ascent/descent");
    CHECK(
        upperFixed->min_bounds.width == 6 && upperFixed->max_bounds.width == 6,
        "capitalized Fixed alias did not use core 6x13 width");
    CHECK(XTextWidth(upperFixed, "A", 1) == 6,
          "capitalized Fixed alias XTextWidth did not use core width");
    XFreeFont(display, upperFixed);

    XFontStruct *sixByThirteen = XLoadQueryFont(display, "6x13");
    CHECK(sixByThirteen != NULL && sixByThirteen->fid != None,
          "6x13 alias did not load");
    CHECK(sixByThirteen->ascent == 11 && sixByThirteen->descent == 2,
          "6x13 alias did not use native ascent/descent");
    CHECK(XTextWidth(sixByThirteen, "Motif", 5) == 30,
          "6x13 alias XTextWidth did not use native width");
    XFreeFont(display, sixByThirteen);

    Window root = RootWindow(display, DefaultScreen(display));
    Pixmap pixmap = XCreatePixmap(
        display, root, 128, 48, DefaultDepth(display, DefaultScreen(display)));
    CHECK(pixmap != None, "fixed-font program pixmap creation failed");
    GC gc = XCreateGC(display, pixmap, 0, NULL);
    CHECK(gc != NULL, "fixed-font program GC creation failed");
    CHECK(XSetFont(display, gc, fixed->fid),
          "fixed-font program XSetFont failed");
    SDL_Renderer *renderer = NULL;
    GET_RENDERER(pixmap, renderer);

    /* Promotion is disabled, so core-font metrics must stay at their native 1x
     * values regardless of the global HiDPI scale. Lock in the inverse of the
     * old scale-sync behavior: changing the scale must not move the metrics.
     */
    double savedScale = compatGlobalHiDpiScale();
    XFontStruct *scaleFixed = XLoadQueryFont(display, "fixed");
    int scaleLoaded = scaleFixed != NULL && scaleFixed->fid != None;
    int scaleStartedAt1x = scaleLoaded && scaleFixed->ascent == 11 &&
                           XTextWidth(scaleFixed, "A", 1) == 6;
    compatSetGlobalHiDpiScale(2.0);
    int scaleWidthPinned = scaleLoaded && XTextWidth(scaleFixed, "A", 1) == 6;
    int scaleStructPinned =
        scaleLoaded && scaleFixed->ascent == 11 && scaleFixed->descent == 2;
    compatPublishHiDpiScaleProperty(display);
    Atom scaleAtom = XInternAtom(display, HIDPI_SCALE_PROPERTY_NAME, False);
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nitems = 0, bytesAfter = 0;
    unsigned char *prop = NULL;
    int propertyPinned =
        XGetWindowProperty(display, root, scaleAtom, 0, 1, False, XA_CARDINAL,
                           &actualType, &actualFormat, &nitems, &bytesAfter,
                           &prop) == Success &&
        actualType == XA_CARDINAL && actualFormat == 32 && nitems == 1 &&
        prop && ((long *) prop)[0] == HIDPI_SCALE_PROPERTY_FIXED_POINT;
    if (prop)
        XFree(prop);
    if (scaleFixed)
        XFreeFont(display, scaleFixed);
    compatSetGlobalHiDpiScale(savedScale);
    compatPublishHiDpiScaleProperty(display);
    CHECK(scaleLoaded, "scale-pin fixed font did not load");
    CHECK(scaleStartedAt1x, "scale-pin fixed font did not start at 1x metrics");
    CHECK(scaleWidthPinned,
          "scale-pin XTextWidth moved with global scale despite disabled "
          "promotion");
    CHECK(scaleStructPinned,
          "scale-pin ascent/descent moved with global scale despite disabled "
          "promotion");
    CHECK(propertyPinned,
          "scale-pin root property advertised global scale despite disabled "
          "promotion");

    /* Verify each text API in isolation: clear to white, draw once, and confirm
     * that draw alone put black pixels down. Sharing one pixmap across all
     * three draws would let a dead XDrawImageString or XDrawText ride on the
     * pixels left by XDrawString and still pass.
     */
    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program white setup failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program background fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program black setup failed");
    CHECK(XDrawString(display, pixmap, gc, 2, fixed->ascent, "fixed", 5),
          "fixed-font program XDrawString failed");
    CHECK(readback_black_count(renderer) > 0,
          "fixed-font program XDrawString rendered no pixels");

    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program image-string clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program image-string fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program image-string black setup failed");
    CHECK(XDrawImageString(display, pixmap, gc, 2, fixed->ascent, "image", 5),
          "fixed-font program XDrawImageString failed");
    CHECK(readback_black_count(renderer) > 0,
          "fixed-font program XDrawImageString rendered no pixels");

    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program text-item clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program text-item fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program text-item black setup failed");
    XTextItem item = {
        .chars = "text",
        .nchars = 4,
        .delta = 0,
        .font = fixed->fid,
    };
    CHECK(XDrawText(display, pixmap, gc, 2, fixed->ascent, &item, 1),
          "fixed-font program XDrawText failed");
    CHECK(readback_black_count(renderer) > 0,
          "fixed-font program XDrawText rendered no pixels");

    /* A multi-item run over one font must query the font once, not per item
     * (the None-font items keep the current font, so the whole run is a single
     * distinct font), and must still render ink and advance the cursor by each
     * item delta. Clear first so the assertions measure this draw alone.
     */
    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program multi-item clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program multi-item fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program multi-item black setup failed");
    XTextItem multi[3] = {
        {.chars = "aa", .nchars = 2, .delta = 0, .font = fixed->fid},
        {.chars = "bb", .nchars = 2, .delta = 1, .font = None},
        {.chars = "cc", .nchars = 2, .delta = 1, .font = None},
    };
    size_t queriesBefore = compatFontQueryCount();
    CHECK(XDrawText(display, pixmap, gc, 2, fixed->ascent, multi, 3),
          "fixed-font program multi-item XDrawText failed");
    CHECK(compatFontQueryCount() - queriesBefore == 1,
          "multi-item XDrawText queried the font more than once per run");
    CHECK(readback_black_count(renderer) > 0,
          "multi-item XDrawText rendered no pixels");
    int multiRight = readback_rightmost_black(renderer);
    CHECK(multiRight >= 0, "multi-item XDrawText produced no ink to locate");

    /* Redraw with a large leading delta: the same glyphs must land farther
     * right, proving the per-item delta actually shifts the cursor.
     */
    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program delta-shift clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program delta-shift fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program delta-shift black setup failed");
    multi[0].delta = 40;
    CHECK(XDrawText(display, pixmap, gc, 2, fixed->ascent, multi, 3),
          "fixed-font program delta-shifted XDrawText failed");
    CHECK(readback_rightmost_black(renderer) > multiRight,
          "XDrawText did not advance ink by the item delta");

    /* Same render, query-once, and delta coverage for the 16-bit path. */
    XChar2b wideAa[] = {{0, 'a'}, {0, 'a'}};
    XChar2b wideBb[] = {{0, 'b'}, {0, 'b'}};
    XChar2b wideCc[] = {{0, 'c'}, {0, 'c'}};
    XTextItem16 multi16[3] = {
        {.chars = wideAa, .nchars = 2, .delta = 0, .font = fixed->fid},
        {.chars = wideBb, .nchars = 2, .delta = 1, .font = None},
        {.chars = wideCc, .nchars = 2, .delta = 1, .font = None},
    };
    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program multi-item16 clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program multi-item16 fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program multi-item16 black setup failed");
    queriesBefore = compatFontQueryCount();
    CHECK(XDrawText16(display, pixmap, gc, 2, fixed->ascent, multi16, 3),
          "fixed-font program multi-item XDrawText16 failed");
    CHECK(compatFontQueryCount() - queriesBefore == 1,
          "multi-item XDrawText16 queried the font more than once per run");
    CHECK(readback_black_count(renderer) > 0,
          "multi-item XDrawText16 rendered no pixels");
    int multi16Right = readback_rightmost_black(renderer);
    CHECK(multi16Right >= 0,
          "multi-item XDrawText16 produced no ink to locate");

    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program delta-shift16 clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program delta-shift16 fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program delta-shift16 black setup failed");
    multi16[0].delta = 40;
    CHECK(XDrawText16(display, pixmap, gc, 2, fixed->ascent, multi16, 3),
          "fixed-font program delta-shifted XDrawText16 failed");
    CHECK(readback_rightmost_black(renderer) > multi16Right,
          "XDrawText16 did not advance ink by the item delta");

    /* Exercise the font-switch re-query path the retain-one refactor added:
     * item 1 selects a second, distinct font, so the loop must free the first
     * retained XFontStruct and query the second. That is exactly two queries
     * for the run, and the only place a double-free or leak could hide.
     */
    XFontStruct *second = XLoadQueryFont(display, "9x15");
    CHECK(second != NULL && second->fid != None,
          "second distinct font did not load");
    CHECK(second->fid != fixed->fid, "second font shares the fixed font id");
    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program switch clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program switch fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program switch black setup failed");
    XTextItem switchItems[3] = {
        {.chars = "aa", .nchars = 2, .delta = 0, .font = fixed->fid},
        {.chars = "bb", .nchars = 2, .delta = 1, .font = second->fid},
        {.chars = "cc", .nchars = 2, .delta = 1, .font = None},
    };
    queriesBefore = compatFontQueryCount();
    CHECK(XDrawText(display, pixmap, gc, 2, fixed->ascent, switchItems, 3),
          "fixed-font program font-switch XDrawText failed");
    CHECK(compatFontQueryCount() - queriesBefore == 2,
          "font-switch XDrawText did not re-query once per distinct font");
    CHECK(readback_black_count(renderer) > 0,
          "font-switch XDrawText rendered no pixels");

    XChar2b switchAa[] = {{0, 'a'}, {0, 'a'}};
    XChar2b switchBb[] = {{0, 'b'}, {0, 'b'}};
    XChar2b switchCc[] = {{0, 'c'}, {0, 'c'}};
    XTextItem16 switch16[3] = {
        {.chars = switchAa, .nchars = 2, .delta = 0, .font = fixed->fid},
        {.chars = switchBb, .nchars = 2, .delta = 1, .font = second->fid},
        {.chars = switchCc, .nchars = 2, .delta = 1, .font = None},
    };
    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program switch16 clear failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program switch16 fill failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program switch16 black setup failed");
    queriesBefore = compatFontQueryCount();
    CHECK(XDrawText16(display, pixmap, gc, 2, fixed->ascent, switch16, 3),
          "fixed-font program font-switch XDrawText16 failed");
    CHECK(compatFontQueryCount() - queriesBefore == 2,
          "font-switch XDrawText16 did not re-query once per distinct font");
    CHECK(readback_black_count(renderer) > 0,
          "font-switch XDrawText16 rendered no pixels");
    XFreeFont(display, second);

    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program clear color setup failed");
    int rowHeight = fixed->ascent + fixed->descent;
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128, 48),
          "fixed-font program second clear failed");
    CHECK(XSetForeground(display, gc, 0x00000000),
          "fixed-font program second black setup failed");
    CHECK(XDrawString(display, pixmap, gc, 0, fixed->ascent, "gjpqy", 5),
          "fixed-font program descender draw failed");
    CHECK(XSetForeground(display, gc, 0x00FFFFFF),
          "fixed-font program row clear color setup failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 128,
                         (unsigned int) rowHeight),
          "fixed-font program row clear failed");
    SDL_Surface *surface = getRenderSurface(renderer);
    CHECK(surface, "fixed-font program row readback failed");
    int escapedPixel = 0;
    for (int y = rowHeight; y < surface->h && !escapedPixel; y++) {
        for (int x = 0; x < surface->w; x++) {
            if (pixel_is_rgb(surface, x, y, 0, 0, 0)) {
                escapedPixel = 1;
                break;
            }
        }
    }
    SDL_FreeSurface(surface);
    CHECK(!escapedPixel,
          "fixed-font program rendered outside advertised row metrics");

    XFreeGC(display, gc);
    XFreePixmap(display, pixmap);
    XFreeFont(display, fixed);
    return 1;
}

static int test_pixmaps(Display *display)
{
    int formatCount = 0;
    XPixmapFormatValues *formats = XListPixmapFormats(display, &formatCount);
    CHECK(formats != NULL, "XListPixmapFormats returned NULL");
    int hasDepth1 = 0;
    int hasDepth16 = 0;
    int hasDepth24 = 0;
    int hasDepth32 = 0;
    for (int i = 0; i < formatCount; i++) {
        if (formats[i].depth == 1)
            hasDepth1 = 1;
        if (formats[i].depth == 16)
            hasDepth16 = 1;
        if (formats[i].depth == 24)
            hasDepth24 = 1;
        if (formats[i].depth == 32)
            hasDepth32 = 1;
    }
    CHECK(hasDepth1 && hasDepth16 && hasDepth24 && hasDepth32,
          "XListPixmapFormats missing common depths");
    XFree(formats);

    Window root = RootWindow(display, DefaultScreen(display));
    unsigned int pixmapDepths[] = {1, 16, 24, 32};
    for (size_t i = 0; i < sizeof(pixmapDepths) / sizeof(pixmapDepths[0]);
         i++) {
        Pixmap depthPixmap =
            XCreatePixmap(display, root, 3, 2, pixmapDepths[i]);
        CHECK(depthPixmap != None, "XCreatePixmap supported depth failed");
        Window geomRoot = None;
        int geomX = 0;
        int geomY = 0;
        unsigned int geomWidth = 0;
        unsigned int geomHeight = 0;
        unsigned int geomBorder = 0;
        unsigned int geomDepth = 0;
        CHECK(XGetGeometry(display, depthPixmap, &geomRoot, &geomX, &geomY,
                           &geomWidth, &geomHeight, &geomBorder, &geomDepth),
              "XGetGeometry on pixmap failed");
        CHECK(geomRoot == root && geomX == 0 && geomY == 0 && geomWidth == 3 &&
                  geomHeight == 2 && geomBorder == 0 &&
                  geomDepth == pixmapDepths[i],
              "pixmap geometry/depth metadata was incorrect");
        XFreePixmap(display, depthPixmap);
    }
    int (*oldErrorHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(ignored_error);
    CHECK(XCreatePixmap(display, root, 3, 2, 7) == None,
          "XCreatePixmap accepted an unsupported depth");
    XSetErrorHandler(oldErrorHandler);

    /* XCreateBitmapFromData expects ceil(width/8) * height packed bytes. For a
     * 2x2 bitmap that is two bytes (one per row); supplying a single byte
     * tripped AddressSanitizer's stack-buffer-overflow check.
     */
    char bits[] = {0x01, 0x00};
    Pixmap bitmap = XCreateBitmapFromData(display, root, bits, 2, 2);
    CHECK(bitmap != None, "XCreateBitmapFromData failed");
    Window geomRoot = None;
    int geomX = 0;
    int geomY = 0;
    unsigned int geomWidth = 0;
    unsigned int geomHeight = 0;
    unsigned int geomBorder = 0;
    unsigned int geomDepth = 0;
    CHECK(XGetGeometry(display, bitmap, &geomRoot, &geomX, &geomY, &geomWidth,
                       &geomHeight, &geomBorder, &geomDepth),
          "XGetGeometry on bitmap failed");
    CHECK(geomDepth == 1, "XCreateBitmapFromData did not preserve depth 1");
    SDL_Renderer *renderer = NULL;
    GET_RENDERER(bitmap, renderer);
    SDL_Surface *surface = getRenderSurface(renderer);
    CHECK(surface != NULL, "getRenderSurface for bitmap failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 255, 255, 255),
          "bitmap set bit did not become white");
    CHECK(pixel_is_rgb(surface, 1, 0, 0, 0, 0),
          "bitmap clear bit did not become black");
    SDL_FreeSurface(surface);
    XImage *bitmapImage =
        XGetImage(display, bitmap, 0, 0, 2, 2, AllPlanes, ZPixmap);
    CHECK(bitmapImage != NULL, "XGetImage for bitmap failed");
    CHECK(XGetPixel(bitmapImage, 0, 0) == 1,
          "XGetImage lost the set bitmap bit");
    CHECK(XGetPixel(bitmapImage, 1, 0) == 0,
          "XGetImage turned a clear bitmap bit into one");
    CHECK(XGetPixel(bitmapImage, 0, 1) == 0,
          "XGetImage treated opaque black as a set bitmap bit");
    XDestroyImage(bitmapImage);

    Pixmap planeDest =
        XCreatePixmap(display, root, 2, 2, DefaultDepth(display, 0));
    CHECK(planeDest != None, "XCopyPlane destination pixmap failed");
    GC planeGc = XCreateGC(display, planeDest, 0, NULL);
    CHECK(planeGc, "XCopyPlane GC failed");
    XSetForeground(display, planeGc, 0xFFFF0000);
    XSetBackground(display, planeGc, 0xFF000000);
    CHECK(XCopyPlane(display, bitmap, planeDest, planeGc, 0, 0, 2, 2, 0, 0, 1),
          "XCopyPlane failed");
    oldErrorHandler = XSetErrorHandler(ignored_error);
    CHECK(!XCopyPlane(display, bitmap, planeDest, planeGc, 0, 0, 2, 2, 0, 0, 3),
          "XCopyPlane accepted a multi-bit plane mask");
    XSetErrorHandler(oldErrorHandler);
    GET_RENDERER(planeDest, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface, "getRenderSurface for XCopyPlane failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 255, 0, 0),
          "XCopyPlane set bit did not use GC foreground");
    CHECK(pixel_is_rgb(surface, 1, 0, 0, 0, 0),
          "XCopyPlane clear bit did not use GC background");
    SDL_FreeSurface(surface);
    XFreeGC(display, planeGc);
    XFreePixmap(display, planeDest);
    XFreePixmap(display, bitmap);

    Pixmap stalePixmap =
        XCreatePixmap(display, root, 4, 4, DefaultDepth(display, 0));
    Window staleDest = XCreateSimpleWindow(display, root, 0, 0, 4, 4, 0, 0, 0);
    CHECK(stalePixmap != None && staleDest != None,
          "stale pixmap XCopyArea setup failed");
    CHECK(XMapWindow(display, staleDest),
          "stale pixmap destination map failed");
    GC staleGc = XCreateGC(display, staleDest, 0, NULL);
    CHECK(staleGc != NULL, "stale pixmap GC creation failed");
    CHECK(XFreePixmap(display, stalePixmap), "stale pixmap free failed");
    last_error_code = 0;
    oldErrorHandler = XSetErrorHandler(record_error);
    CHECK(
        !XCopyArea(display, stalePixmap, staleDest, staleGc, 0, 0, 1, 1, 0, 0),
        "XCopyArea accepted a freed source pixmap");
    XSetErrorHandler(oldErrorHandler);
    CHECK(last_error_code == BadDrawable,
          "XCopyArea freed source pixmap did not report BadDrawable");
    XFreeGC(display, staleGc);
    XDestroyWindow(display, staleDest);
    while (XPending(display)) {
        XEvent pending;
        XNextEvent(display, &pending);
    }

    Window staleSource =
        XCreateSimpleWindow(display, root, 0, 0, 4, 4, 0, 0, 0);
    staleDest = XCreateSimpleWindow(display, root, 0, 0, 4, 4, 0, 0, 0);
    CHECK(staleSource != None && staleDest != None,
          "stale window XCopyArea setup failed");
    CHECK(XMapWindow(display, staleSource), "stale source window map failed");
    CHECK(XMapWindow(display, staleDest), "stale dest window map failed");
    staleGc = XCreateGC(display, staleDest, 0, NULL);
    CHECK(staleGc != NULL, "stale window GC creation failed");
    CHECK(XDestroyWindow(display, staleSource), "stale source destroy failed");
    last_error_code = 0;
    oldErrorHandler = XSetErrorHandler(record_error);
    CHECK(
        !XCopyArea(display, staleSource, staleDest, staleGc, 0, 0, 1, 1, 0, 0),
        "XCopyArea accepted a destroyed source window");
    XSetErrorHandler(oldErrorHandler);
    CHECK(last_error_code == BadDrawable,
          "XCopyArea destroyed source window did not report BadDrawable");
    XFreeGC(display, staleGc);
    XDestroyWindow(display, staleDest);
    while (XPending(display)) {
        XEvent pending;
        XNextEvent(display, &pending);
    }

    Pixmap arcPixmap =
        XCreatePixmap(display, root, 16, 16, DefaultDepth(display, 0));
    CHECK(arcPixmap != None, "arc pixmap creation failed");
    GC arcGc = XCreateGC(display, arcPixmap, 0, NULL);
    CHECK(arcGc, "arc GC creation failed");
    XSetForeground(display, arcGc, 0xFFFF0000);
    CHECK(XFillArc(display, arcPixmap, arcGc, 2, 2, 12, 12, 0, 360 * 64),
          "XFillArc failed");
    GET_RENDERER(arcPixmap, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface, "getRenderSurface for XFillArc failed");
    CHECK(pixel_is_rgb(surface, 8, 8, 255, 0, 0),
          "XFillArc did not fill ellipse center");
    SDL_FreeSurface(surface);
    XSetForeground(display, arcGc, 0xFF00FF00);
    CHECK(XDrawArc(display, arcPixmap, arcGc, 2, 2, 12, 12, 0, 90 * 64),
          "XDrawArc failed");
    surface = getRenderSurface(renderer);
    CHECK(surface, "getRenderSurface for XDrawArc failed");
    CHECK(pixel_is_rgb(surface, 14, 8, 0, 255, 0),
          "XDrawArc did not draw the arc start point");
    SDL_FreeSurface(surface);
    XFreeGC(display, arcGc);
    XFreePixmap(display, arcPixmap);

    char colorBits[] = {0x02};
    Pixmap colorPixmap = XCreatePixmapFromBitmapData(
        display, root, colorBits, 2, 1, 0xFFFF0000, 0xFF000000, 24);
    CHECK(colorPixmap != None, "XCreatePixmapFromBitmapData failed");
    CHECK(XGetGeometry(display, colorPixmap, &geomRoot, &geomX, &geomY,
                       &geomWidth, &geomHeight, &geomBorder, &geomDepth),
          "XGetGeometry on color pixmap failed");
    CHECK(geomDepth == 24,
          "XCreatePixmapFromBitmapData did not preserve requested depth");
    GET_RENDERER(colorPixmap, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface != NULL, "getRenderSurface for color pixmap failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 0, 0, 0),
          "pixmap clear bit did not use background");
    CHECK(pixel_is_rgb(surface, 1, 0, 255, 0, 0),
          "pixmap set bit did not use foreground");
    SDL_FreeSurface(surface);
    XFreePixmap(display, colorPixmap);

    colorPixmap = XCreatePixmapFromBitmapData(display, root, colorBits, 2, 1, 0,
                                              0x00FFFFFF, 24);
    CHECK(colorPixmap != None,
          "XCreatePixmapFromBitmapData with X11 pixel colors failed");
    GET_RENDERER(colorPixmap, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface != NULL,
          "getRenderSurface for X11 pixel color pixmap failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 255, 255, 255),
          "pixmap clear bit treated alpha-less white as transparent");
    CHECK(pixel_is_rgb(surface, 1, 0, 0, 0, 0),
          "pixmap set bit treated X11 black pixel as transparent");
    SDL_FreeSurface(surface);
    XFreePixmap(display, colorPixmap);

    Pixmap copySrc = XCreatePixmap(
        display, root, 8, 8, DefaultDepth(display, DefaultScreen(display)));
    Pixmap copyDest = XCreatePixmap(
        display, root, 8, 8, DefaultDepth(display, DefaultScreen(display)));
    CHECK(copySrc != None && copyDest != None,
          "XCopyArea pixmap regression pixmap creation failed");
    GC copyGc = XCreateGC(display, copySrc, 0, NULL);
    CHECK(copyGc != NULL, "XCopyArea pixmap regression GC creation failed");
    CHECK(XSetForeground(display, copyGc, 0xFFFFFFFF),
          "XCopyArea pixmap regression source clear color failed");
    CHECK(XFillRectangle(display, copySrc, copyGc, 0, 0, 8, 8),
          "XCopyArea pixmap regression source fill failed");
    CHECK(XSetForeground(display, copyGc, 0xFF000000),
          "XCopyArea pixmap regression source mark color failed");
    CHECK(XFillRectangle(display, copySrc, copyGc, 2, 2, 3, 3),
          "XCopyArea pixmap regression source mark failed");
    Drawable narrowedCopySrc = (Drawable) (unsigned int) copySrc;
    CHECK(narrowedCopySrc == copySrc,
          "allocated pixmap XID does not round-trip through 32 bits");
    CHECK(XSetForeground(display, copyGc, 0xFFFFFFFF),
          "XCopyArea pixmap regression destination clear color failed");
    CHECK(XFillRectangle(display, copyDest, copyGc, 0, 0, 8, 8),
          "XCopyArea pixmap regression destination clear failed");
    CHECK(XCopyArea(display, copySrc, copyDest, copyGc, 2, 2, 3, 3, 0, 0),
          "XCopyArea to pixmap failed");
    CHECK(
        XCopyArea(display, narrowedCopySrc, copyDest, copyGc, 2, 2, 3, 3, 0, 0),
        "XCopyArea rejected a 32-bit-round-tripped pixmap XID");
    GET_RENDERER(copyDest, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface != NULL,
          "getRenderSurface for XCopyArea pixmap destination failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 0, 0, 0),
          "XCopyArea to pixmap did not copy source pixels");
    CHECK(pixel_is_rgb(surface, 4, 4, 255, 255, 255),
          "XCopyArea to pixmap damaged unrelated pixels");
    SDL_FreeSurface(surface);

    Window copyParent =
        XCreateSimpleWindow(display, root, 30, 30, 8, 8, 0, 0, 0xFFFFFFFF);
    CHECK(copyParent != None, "InputOnly XCopyArea parent creation failed");
    CHECK(XMapWindow(display, copyParent),
          "InputOnly XCopyArea parent map failed");
    CHECK(XCopyArea(display, copySrc, copyParent, copyGc, 2, 2, 3, 3, 0, 0),
          "baseline XCopyArea to parent window failed");
    GET_RENDERER(copyParent, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface != NULL,
          "getRenderSurface for baseline XCopyArea parent failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 0, 0, 0),
          "baseline XCopyArea to parent window did not copy source pixels");
    SDL_FreeSurface(surface);
    CHECK(XSetForeground(display, copyGc, 0xFFFFFFFF),
          "InputOnly XCopyArea parent reset color failed");
    CHECK(XFillRectangle(display, copyParent, copyGc, 0, 0, 8, 8),
          "InputOnly XCopyArea parent reset failed");
    XSetWindowAttributes inputCopyAttrs;
    memset(&inputCopyAttrs, 0, sizeof(inputCopyAttrs));
    Window inputCopyChild =
        XCreateWindow(display, copyParent, 0, 0, 4, 4, 0, CopyFromParent,
                      InputOnly, CopyFromParent, 0, &inputCopyAttrs);
    CHECK(inputCopyChild != None, "InputOnly XCopyArea child creation failed");
    CHECK(XMapWindow(display, inputCopyChild),
          "InputOnly XCopyArea child map failed");
    CHECK(XCopyArea(display, copySrc, copyParent, copyGc, 2, 2, 3, 3, 0, 0),
          "XCopyArea to parent with InputOnly child failed");
    GET_RENDERER(copyParent, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface != NULL,
          "getRenderSurface for InputOnly XCopyArea parent failed");
    CHECK(pixel_is_rgb(surface, 0, 0, 0, 0, 0),
          "InputOnly child incorrectly clipped parent XCopyArea");
    SDL_FreeSurface(surface);
    XDestroyWindow(display, copyParent);

    /* Non-GXcopy XCopyArea: the raster-op fallback should now respect the GC
     * function. GXxor of opaque white over black yields white, GXand yields
     * black. Skip the assertion if SDL_RenderReadPixels returns 0 (some
     * headless SDL configs), but at minimum the call must report success.
     */
    CHECK(XSetForeground(display, copyGc, 0xFFFFFFFF),
          "raster-op src fill color setup failed");
    CHECK(XFillRectangle(display, copySrc, copyGc, 0, 0, 8, 8),
          "raster-op src fill failed");
    CHECK(XSetForeground(display, copyGc, 0xFF000000),
          "raster-op dest clear color setup failed");
    CHECK(XFillRectangle(display, copyDest, copyGc, 0, 0, 8, 8),
          "raster-op dest clear failed");
    XGCValues rasterValues;
    rasterValues.function = GXxor;
    CHECK(XChangeGC(display, copyGc, GCFunction, &rasterValues),
          "raster-op GXxor configuration failed");
    CHECK(XCopyArea(display, copySrc, copyDest, copyGc, 0, 0, 8, 8, 0, 0) == 1,
          "XCopyArea with GXxor failed");
    rasterValues.function = GXcopy;
    XChangeGC(display, copyGc, GCFunction, &rasterValues);
    /* Verify actual pixel output: white XOR black = white (0xFFFFFF). Without
     * this assertion the test would pass even if the raster-op helper read the
     * wrong renderer or fed uninitialized memory into applyRasterFunction.
     */
    {
        SDL_Renderer *rasterRenderer = NULL;
        GET_RENDERER(copyDest, rasterRenderer);
        SDL_Surface *rasterSurface = getRenderSurface(rasterRenderer);
        if (rasterSurface) {
            CHECK(pixel_is_rgb(rasterSurface, 0, 0, 255, 255, 255),
                  "GXxor XCopyArea did not produce white = black ^ white");
            CHECK(pixel_is_rgb(rasterSurface, 4, 4, 255, 255, 255),
                  "GXxor XCopyArea did not cover the full rect");
            SDL_FreeSurface(rasterSurface);
        }
    }

    CHECK(XSetForeground(display, copyGc, 0xFF000000),
          "clipped raster-op dest clear color setup failed");
    CHECK(XFillRectangle(display, copyDest, copyGc, 0, 0, 8, 8),
          "clipped raster-op dest clear failed");
    rasterValues.function = GXxor;
    CHECK(XChangeGC(display, copyGc, GCFunction, &rasterValues),
          "clipped raster-op GXxor configuration failed");
    CHECK(
        XCopyArea(display, copySrc, copyDest, copyGc, 0, 0, 4, 4, -2, -2) == 1,
        "clipped GXxor XCopyArea failed");
    CHECK(XCopyArea(display, copySrc, copyDest, copyGc, 0, 2, 1,
                    (unsigned int) -39, 0, 6) == 1,
          "raster-op XCopyArea rejected protocol-truncated height");
    rasterValues.function = GXcopy;
    XChangeGC(display, copyGc, GCFunction, &rasterValues);
    {
        SDL_Renderer *rasterRenderer = NULL;
        GET_RENDERER(copyDest, rasterRenderer);
        SDL_Surface *rasterSurface = getRenderSurface(rasterRenderer);
        if (rasterSurface) {
            CHECK(pixel_is_rgb(rasterSurface, 0, 0, 255, 255, 255),
                  "clipped GXxor XCopyArea did not write visible pixels");
            CHECK(pixel_is_rgb(rasterSurface, 2, 2, 0, 0, 0),
                  "clipped GXxor XCopyArea damaged outside clipped region");
            SDL_FreeSurface(rasterSurface);
        }
    }

    /* XCopyArea must reject geometries whose extents would overflow signed int
     * instead of wrapping into SDL_Rect math. Combine a near- INT_MAX
     * coordinate with a non-zero width to force the extent over the int
     * boundary.
     */
    int (*xcOldHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(record_error);
    last_error_code = 0;
    CHECK(XCopyArea(display, copySrc, copyDest, copyGc, INT_MAX, 0, 16u, 1u, 0,
                    0) == 0,
          "XCopyArea accepted src_x + width past INT_MAX");
    XSync(display, False);
    CHECK(last_error_code == BadValue,
          "XCopyArea src extent overflow did not raise BadValue");
    last_error_code = 0;
    CHECK(XCopyArea(display, copySrc, copyDest, copyGc, 0, 0, 16u, 1u, INT_MAX,
                    0) == 0,
          "XCopyArea accepted dest_x + width past INT_MAX");
    XSync(display, False);
    CHECK(last_error_code == BadValue,
          "XCopyArea dest extent overflow did not raise BadValue");
    last_error_code = 0;
    CHECK(XCopyArea(display, copySrc, copyDest, copyGc, 0, 0,
                    (unsigned int) INT_MAX + 1u, 1u, 0, 0) == 0,
          "XCopyArea accepted width over INT_MAX");
    XSync(display, False);
    CHECK(last_error_code == BadValue,
          "XCopyArea width over INT_MAX did not raise BadValue");
    XSetErrorHandler(xcOldHandler);

    XFreeGC(display, copyGc);
    XFreePixmap(display, copySrc);
    XFreePixmap(display, copyDest);

    /* XBM file round-trip: parse a hand-written file, then read back a file
     * produced by XWriteBitmapFile.
     */
    char xbmPath[] = "/tmp/libx11-compat-bitmap-XXXXXX";
    int xbmFd = mkstemp(xbmPath);
    CHECK(xbmFd >= 0, "mkstemp for XBM failed");
    close(xbmFd);
    FILE *xbmFile = fopen(xbmPath, "w");
    CHECK(xbmFile != NULL, "fopen XBM for write failed");
    fprintf(xbmFile,
            "#define img_width 8\n"
            "#define img_height 2\n"
            "#define img_x_hot 1\n"
            "#define img_y_hot 1\n"
            "static char img_bits[] = {\n"
            "  0xff, 0x00\n"
            "};\n");
    fclose(xbmFile);

    unsigned int rw = 0, rh = 0;
    int xh = -99, yh = -99;
    Pixmap loaded = None;
    int rcXbm =
        XReadBitmapFile(display, root, xbmPath, &rw, &rh, &loaded, &xh, &yh);
    CHECK(rcXbm == BitmapSuccess, "XReadBitmapFile failed");
    CHECK(rw == 8 && rh == 2, "XReadBitmapFile returned wrong dimensions");
    CHECK(xh == 1 && yh == 1, "XReadBitmapFile lost hotspot");
    CHECK(loaded != None, "XReadBitmapFile produced no pixmap");
    XFreePixmap(display, loaded);

    char xbmOutPath[] = "/tmp/libx11-compat-bitmap-out-XXXXXX";
    int xbmOutFd = mkstemp(xbmOutPath);
    CHECK(xbmOutFd >= 0, "mkstemp for XBM out failed");
    close(xbmOutFd);
    Pixmap roundTrip = XCreateBitmapFromData(
        display, root, (char[]) {(char) 0xff, 0x00}, 8, 2);
    CHECK(roundTrip != None, "XCreateBitmapFromData for XBM out failed");
    rcXbm = XWriteBitmapFile(display, xbmOutPath, roundTrip, 8, 2, 0, 0);
    CHECK(rcXbm == BitmapSuccess, "XWriteBitmapFile failed");
    XFreePixmap(display, roundTrip);

    Pixmap reloaded = None;
    rcXbm = XReadBitmapFile(display, root, xbmOutPath, &rw, &rh, &reloaded, &xh,
                            &yh);
    CHECK(rcXbm == BitmapSuccess, "XReadBitmapFile on written file failed");
    CHECK(rw == 8 && rh == 2,
          "XReadBitmapFile after write got wrong dimensions");
    CHECK(reloaded != None, "XReadBitmapFile after write produced no pixmap");
    XFreePixmap(display, reloaded);

    unlink(xbmPath);
    unlink(xbmOutPath);
    while (XPending(display)) {
        XEvent pending;
        XNextEvent(display, &pending);
    }
    return 1;
}

/* ---- FillTiled (TODO R3) ------------------------------------------------ */

#define TILE_W 4
#define TILE_H 3
#define TILE_DEST 64

static int tileErrorCount;
static int tileErrorCode;
static int tile_error_handler(Display *display, XErrorEvent *event)
{
    (void) display;
    tileErrorCount++;
    tileErrorCode = event->error_code;
    return 0;
}

/* Paint a TILE_W x TILE_H pixmap whose twelve pixels are all distinct, and
 * return its pixels as read back so expectations do not depend on the pixel
 * format. The tile is deliberately not square so axis mix-ups show.
 */
static Bool make_tile(Display *display,
                      Pixmap tile,
                      GC gc,
                      int salt,
                      unsigned long pixels[TILE_H][TILE_W])
{
    for (int y = 0; y < TILE_H; y++)
        for (int x = 0; x < TILE_W; x++) {
            unsigned long c = 0xFF000000ul |
                              ((unsigned long) (40 + 50 * x + salt) << 16) |
                              ((unsigned long) (30 + 70 * y) << 8) |
                              (unsigned long) (20 + 11 * (x + y * TILE_W));
            XSetForeground(display, gc, c);
            XDrawPoint(display, tile, gc, x, y);
        }
    XImage *img =
        XGetImage(display, tile, 0, 0, TILE_W, TILE_H, AllPlanes, ZPixmap);
    if (!img)
        return False;
    for (int y = 0; y < TILE_H; y++)
        for (int x = 0; x < TILE_W; x++)
            pixels[y][x] = XGetPixel(img, x, y);
    XDestroyImage(img);
    return True;
}

static unsigned long tile_expect(unsigned long tile[TILE_H][TILE_W],
                                 int x,
                                 int y,
                                 int ox,
                                 int oy)
{
    int tx = ((x - ox) % TILE_W + TILE_W) % TILE_W;
    int ty = ((y - oy) % TILE_H + TILE_H) % TILE_H;
    return tile[ty][tx];
}

static void clear_drawable(Display *display,
                           Drawable d,
                           GC gc,
                           unsigned long color,
                           int w,
                           int h)
{
    XSetFillStyle(display, gc, FillSolid);
    XSetForeground(display, gc, color);
    XFillRectangle(display, d, gc, 0, 0, (unsigned) w, (unsigned) h);
}

/* Exercise both the unwrapped geometry and the shim's signed span-coordinate
 * conversion. The wrapped case is deliberately a shim-only assertion. */
static int test_eccentric_arc_coverage(Display *display)
{
    enum { SIDE = 12, CENTER = 8, LONG_AXIS = 65000, SHORT_AXIS = 32 };
    const unsigned long background = 0x294967;
    const unsigned long planeMask = 0xffff00;
    Window root = DefaultRootWindow(display);
    int depth = DefaultDepth(display, DefaultScreen(display));
    Pixmap dest = XCreatePixmap(display, root, SIDE, SIDE, depth);
    Pixmap tile = XCreatePixmap(display, root, TILE_W, TILE_H, depth);
    CHECK(dest != None && tile != None,
          "eccentric arc pixmap allocation failed");
    GC gc = XCreateGC(display, dest, 0, NULL);
    GC tileGc = XCreateGC(display, tile, 0, NULL);
    CHECK(gc && tileGc, "eccentric arc GC allocation failed");
    unsigned long tilePx[TILE_H][TILE_W];
    CHECK(make_tile(display, tile, tileGc, 0, tilePx), "arc tile setup failed");
    XSetTile(display, gc, tile);
    XSetTSOrigin(display, gc, 1, 2);
    XRectangle clip = {2, 2, 9, 9};
    for (int layout = 0; layout < 3; ++layout) {
        Bool tall = layout != 0;
        Bool wrapped = layout == 2;
        for (int chord = 0; chord < 2; ++chord) {
            clear_drawable(display, dest, gc, background, SIDE, SIDE);
            XSetClipRectangles(display, gc, 0, 0, &clip, 1, Unsorted);
            XSetFillStyle(display, gc, FillTiled);
            XSetFunction(display, gc, GXxor);
            XSetPlaneMask(display, gc, planeMask);
            XSetArcMode(display, gc, chord ? ArcChord : ArcPieSlice);
            int width = tall ? SHORT_AXIS : LONG_AXIS;
            int height = tall ? LONG_AXIS : SHORT_AXIS;
            int originY = wrapped ? SHRT_MAX : CENTER - height / 2;
            CHECK(XFillArc(display, dest, gc, CENTER - width / 2, originY,
                           width, height, 35 * 64, 215 * 64),
                  "eccentric arc fill failed");

            XImage *image =
                XGetImage(display, dest, 0, 0, SIDE, SIDE, AllPlanes, ZPixmap);
            CHECK(image != NULL, "eccentric arc readback failed");
            for (int y = 0; y < SIDE; ++y)
                for (int x = 0; x < SIDE; ++x) {
                    int axis = tall ? x : y;
                    Bool clipped = x < clip.x || x >= clip.x + clip.width ||
                                   y < clip.y || y >= clip.y + clip.height;
                    /* The tall crops sample rows close to the horizontal axis
                     * (y + 65536 in the wrapped case). Their left and right
                     * columns are near 180 and 0 degrees respectively.
                     * The wide arc samples the 90 and 270 degree sides.
                     * The chord contains the entire crop in both cases.
                     * Skip the pie boundary where pixel quantization matters.
                     */
                    if (!clipped && !chord && axis >= CENTER - 1 &&
                        axis <= CENTER + 1)
                        continue;
                    /* Red varies with x and green with y in make_tile.
                     * The nonzero background distinguishes XOR from copy. */
                    unsigned long expected = background;
                    if (!clipped && (chord || axis < CENTER))
                        expected ^= tile_expect(tilePx, x, y, 1, 2) & planeMask;
                    CHECK((XGetPixel(image, x, y) & 0xffffff) == expected,
                          "eccentric arc coverage differs from geometry");
                }
            XDestroyImage(image);
            XSetClipMask(display, gc, None);
            XSetFunction(display, gc, GXcopy);
            XSetPlaneMask(display, gc, AllPlanes);
        }
    }
    XFreeGC(display, tileGc);
    XFreeGC(display, gc);
    XFreePixmap(display, tile);
    XFreePixmap(display, dest);
    return 1;
}

static unsigned long pixel_at(Display *display, Drawable d, int x, int y)
{
    XImage *img = XGetImage(display, d, x, y, 1, 1, AllPlanes, ZPixmap);
    if (!img)
        return ~0ul;
    unsigned long value = XGetPixel(img, 0, 0);
    XDestroyImage(img);
    return value;
}

/* The mask a drawable's depth calls complete, and the bits it protects, have to
 * be honored by lines, fills, points and outlines. Expected values are Xvfb's.
 */
static int test_depth32_plane_mask(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Pixmap pix = XCreatePixmap(display, root, 16, 16, 32);
    GC gc = XCreateGC(display, pix, 0, NULL);
    CHECK(pix != None && gc, "depth-32 pixmap setup failed");

    const struct {
        unsigned long mask, want;
    } cases[] = {
        {0x00fffffful, 0x80a0b0c0ul},
        {0x0000ff00ul, 0x8010b030ul},
        {0xfffffffful, 0x40a0b0c0ul},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        XSetPlaneMask(display, gc, AllPlanes);
        XSetForeground(display, gc, 0x80102030ul);
        XFillRectangle(display, pix, gc, 0, 0, 16, 16);
        XSetPlaneMask(display, gc, cases[i].mask);
        XSetForeground(display, gc, 0x40a0b0c0ul);
        XDrawLine(display, pix, gc, 1, 1, 6, 1);
        XFillRectangle(display, pix, gc, 1, 3, 4, 2);
        XPoint pts[] = {{8, 1}, {12, 1}, {12, 4}};
        XDrawLines(display, pix, gc, pts, 3, CoordModeOrigin);
        XDrawPoint(display, pix, gc, 14, 6);
        XDrawRectangle(display, pix, gc, 1, 8, 4, 3);
        XSegment seg = {8, 8, 12, 8};
        XDrawSegments(display, pix, gc, &seg, 1);
        CHECK(pixel_at(display, pix, 3, 1) == cases[i].want, "line mask");
        CHECK(pixel_at(display, pix, 2, 3) == cases[i].want, "fill mask");
        CHECK(pixel_at(display, pix, 10, 1) == cases[i].want, "polyline mask");
        CHECK(pixel_at(display, pix, 14, 6) == cases[i].want, "point mask");
        CHECK(pixel_at(display, pix, 1, 9) == cases[i].want, "outline mask");
        CHECK(pixel_at(display, pix, 10, 8) == cases[i].want, "segment mask");
    }

    XFreeGC(display, gc);
    XFreePixmap(display, pix);
    return 1;
}

/* A set depth-1 pixel may be stored as any nonzero color; raster ops still have
 * to treat it as the single bit 1.
 */
static int test_depth1_raster_ops(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    char bits[] = {0x03, 0x03, 0x03, 0x03};
    Pixmap data = XCreateBitmapFromData(display, root, bits, 4, 4);
    Pixmap solid = XCreateBitmapFromData(display, root, bits, 4, 4);
    Pixmap tiled = XCreatePixmap(display, root, 4, 4, 1);
    Pixmap copied = XCreatePixmap(display, root, 4, 4, 1);
    GC gc = XCreateGC(display, data, 0, NULL);
    CHECK(data && solid && tiled && copied && gc, "bitmap setup failed");

    XSetForeground(display, gc, 1);
    XFillRectangle(display, tiled, gc, 0, 0, 4, 4);
    XFillRectangle(display, copied, gc, 0, 0, 4, 4);
    XSetFunction(display, gc, GXxor);

    XFillRectangle(display, solid, gc, 0, 0, 4, 4);
    CHECK(pixel_at(display, solid, 0, 0) == 0 &&
              pixel_at(display, solid, 3, 0) == 1,
          "solid XOR on a bitmap");
    /* Only the low bit of a depth-1 foreground counts. */
    XSetForeground(display, gc, 2);
    XFillRectangle(display, solid, gc, 0, 0, 4, 4);
    CHECK(pixel_at(display, solid, 0, 0) == 0 &&
              pixel_at(display, solid, 3, 0) == 1,
          "even foreground set a bitmap bit");
    XSetForeground(display, gc, 1);

    XCopyArea(display, data, copied, gc, 0, 0, 4, 4, 0, 0);
    CHECK(pixel_at(display, copied, 0, 0) == 0 &&
              pixel_at(display, copied, 3, 0) == 1,
          "XOR copy between bitmaps");

    XSetTile(display, gc, data);
    XSetFillStyle(display, gc, FillTiled);
    XFillRectangle(display, tiled, gc, 0, 0, 4, 4);
    CHECK(pixel_at(display, tiled, 0, 0) == 0 &&
              pixel_at(display, tiled, 3, 0) == 1,
          "tiled XOR on a bitmap");

    /* A plain copy has to reduce the foreground to its low bit too. */
    XSetFunction(display, gc, GXcopy);
    XSetFillStyle(display, gc, FillSolid);
    XSetForeground(display, gc, 2);
    XFillRectangle(display, solid, gc, 0, 0, 4, 4);
    CHECK(pixel_at(display, solid, 3, 0) == 0,
          "copy with an even foreground set a bitmap bit");

    XFreeGC(display, gc);
    XFreePixmap(display, data);
    XFreePixmap(display, solid);
    XFreePixmap(display, tiled);
    XFreePixmap(display, copied);
    return 1;
}

/* Small arcs take a point loop when they can; a raster function or a partial
 * plane mask must still reach them. Expected values are Xvfb's.
 */
static int test_thin_arc_raster_ops(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Pixmap pix = XCreatePixmap(display, root, 16, 16, 24);
    GC gc = XCreateGC(display, pix, 0, NULL);
    CHECK(pix != None && gc, "arc pixmap setup failed");

    for (int masked = 0; masked < 2; masked++) {
        XSetFunction(display, gc, GXcopy);
        XSetPlaneMask(display, gc, AllPlanes);
        XSetForeground(display, gc, 0x102030ul);
        XFillRectangle(display, pix, gc, 0, 0, 16, 16);
        XSetForeground(display, gc, 0xa0b0c0ul);
        if (masked)
            XSetPlaneMask(display, gc, 0x00ff00ul);
        else
            XSetFunction(display, gc, GXxor);
        XDrawArc(display, pix, gc, 2, 2, 8, 8, 0, 360 * 64);
        unsigned long want = masked ? 0x10b030ul : 0xb090f0ul;
        CHECK((pixel_at(display, pix, 10, 6) & 0xfffffful) == want,
              "small arc ignored the GC");

        /* Separate arcs apply separately, so XOR twice restores. */
        XArc twice[] = {{2, 2, 8, 8, 0, 360 * 64}, {2, 2, 8, 8, 0, 360 * 64}};
        XDrawArcs(display, pix, gc, twice, 2);
        CHECK((pixel_at(display, pix, 10, 6) & 0xfffffful) == want,
              "overlapping arcs were merged");
    }

    /* With no stipple set, a stippled arc paints solid foreground. */
    const int styles[] = {FillStippled, FillOpaqueStippled};
    XSetPlaneMask(display, gc, AllPlanes);
    XSetBackground(display, gc, 0x445566ul);
    for (int i = 0; i < 2; i++) {
        XSetFunction(display, gc, GXcopy);
        XSetFillStyle(display, gc, FillSolid);
        XSetForeground(display, gc, 0x102030ul);
        XFillRectangle(display, pix, gc, 0, 0, 16, 16);
        XSetForeground(display, gc, 0xa0b0c0ul);
        XSetFillStyle(display, gc, styles[i]);
        XSetFunction(display, gc, GXxor);
        XDrawArc(display, pix, gc, 2, 2, 8, 8, 0, 360 * 64);
        CHECK((pixel_at(display, pix, 10, 6) & 0xfffffful) == 0xb090f0ul,
              "arc without a stipple was not solid");
    }

    XFreeGC(display, gc);
    XFreePixmap(display, pix);
    return 1;
}

/* The software raster path has to keep what the renderer would have done for
 * it: GC clip, window offset, mapped children, dashes and the drawable's real
 * depth.
 */
static int test_raster_path_limits(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Pixmap pix = XCreatePixmap(display, root, 16, 16, 24);
    Pixmap source = XCreatePixmap(display, root, 40, 40, 24);
    GC gc = XCreateGC(display, pix, 0, NULL);
    CHECK(pix && source && gc, "raster limit setup failed");

    XSetForeground(display, gc, 0x112233ul);
    XFillRectangle(display, pix, gc, 0, 0, 16, 16);
    XRectangle clip = {1, 0, 1, 1};
    XSetClipRectangles(display, gc, 0, 0, &clip, 1, Unsorted);
    XSetForeground(display, gc, 0xfful);
    XSetPlaneMask(display, gc, 0xfful);
    XFillRectangle(display, pix, gc, 0, 0, 3, 1);
    XDrawLine(display, pix, gc, 0, 0, 3, 0);
    CHECK((pixel_at(display, pix, 0, 0) & 0xfffffful) == 0x112233ul &&
              (pixel_at(display, pix, 1, 0) & 0xfffffful) == 0x1122fful &&
              (pixel_at(display, pix, 2, 0) & 0xfffffful) == 0x112233ul,
          "masked drawing ignored the GC clip");
    XSetClipMask(display, gc, None);

    XSetLineAttributes(display, gc, 0, LineOnOffDash, CapButt, JoinMiter);
    XDrawRectangle(display, pix, gc, 1, 2, 12, 12);
    CHECK((pixel_at(display, pix, 6, 2) & 0xfffffful) == 0x112233ul,
          "plane mask turned a dashed rectangle solid");
    XSetPlaneMask(display, gc, AllPlanes);
    XSetForeground(display, gc, 0x112233ul);
    XFillRectangle(display, pix, gc, 0, 0, 16, 16);
    XSetFunction(display, gc, GXxor);
    XSetForeground(display, gc, 0xfful);
    XDrawRectangle(display, pix, gc, 1, 2, 12, 12);
    CHECK((pixel_at(display, pix, 2, 2) & 0xfffffful) == 0x1122ccul &&
              (pixel_at(display, pix, 6, 2) & 0xfffffful) == 0x112233ul,
          "XOR drew a dashed rectangle solid");
    XSetFunction(display, gc, GXcopy);
    XSetLineAttributes(display, gc, 0, LineSolid, CapButt, JoinMiter);

    Window parent =
        XCreateSimpleWindow(display, root, 0, 0, 40, 40, 0, 0, 0x112233ul);
    Window child =
        XCreateSimpleWindow(display, parent, 10, 10, 20, 20, 0, 0, 0x112233ul);
    XMapWindow(display, parent);
    XMapWindow(display, child);
    XSetPlaneMask(display, gc, AllPlanes);
    XSetForeground(display, gc, 0x112233ul);
    XFillRectangle(display, child, gc, 0, 0, 20, 20);
    XSetForeground(display, gc, 0xfful);
    XSetPlaneMask(display, gc, 0xfful);
    XFillRectangle(display, child, gc, 12, 12, 3, 3);
    CHECK((pixel_at(display, child, 13, 13) & 0xfffffful) == 0x1122fful,
          "masked drawing missed the child window's offset");

    XSetPlaneMask(display, gc, AllPlanes);
    XSetForeground(display, gc, 0x112233ul);
    XFillRectangle(display, child, gc, 0, 0, 20, 20);
    XSetForeground(display, gc, 0xfful);
    XSetPlaneMask(display, gc, 0xfful);
    XFillRectangle(display, parent, gc, 0, 0, 40, 40);
    CHECK((pixel_at(display, child, 5, 5) & 0xfffffful) == 0x112233ul,
          "masked fill painted over a mapped child");

    XSetPlaneMask(display, gc, AllPlanes);
    XSetForeground(display, gc, 0x445566ul);
    XFillRectangle(display, child, gc, 0, 0, 20, 20);
    XFillRectangle(display, source, gc, 0, 0, 40, 40);
    XSetPlaneMask(display, gc, 0xfful);
    XSetFunction(display, gc, GXinvert);
    XCopyArea(display, source, parent, gc, 0, 0, 40, 40, 0, 0);
    CHECK((pixel_at(display, child, 5, 5) & 0xfffffful) == 0x445566ul,
          "raster copy painted over a mapped child");
    XDestroyWindow(display, parent);

    XSetWindowAttributes attrs = {0};
    Window deep = XCreateWindow(display, root, 0, 0, 16, 16, 0, 32, InputOutput,
                                CopyFromParent, 0, &attrs);
    Window inherited =
        XCreateWindow(display, deep, 0, 0, 8, 8, 0, CopyFromParent, InputOutput,
                      CopyFromParent, 0, &attrs);
    XMapWindow(display, deep);
    XMapWindow(display, inherited);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);
    XSetForeground(display, gc, 0x80102030ul);
    XFillRectangle(display, inherited, gc, 0, 0, 8, 8);
    XSetPlaneMask(display, gc, 0x00fffffful);
    XSetForeground(display, gc, 0x40a0b0c0ul);
    XFillRectangle(display, inherited, gc, 0, 0, 8, 8);
    CHECK(pixel_at(display, inherited, 2, 2) == 0x80a0b0c0ul,
          "inherited depth-32 alpha was overwritten");
    /* A freed stipple stays usable through the GC that holds it. */
    char stippleBits[] = {0x01};
    Pixmap stipple = XCreateBitmapFromData(display, root, stippleBits, 2, 1);
    Pixmap stippled = XCreatePixmap(display, root, 4, 4, 24);
    GC stippleGc = XCreateGC(display, stippled, 0, NULL);
    XFillRectangle(display, stippled, stippleGc, 0, 0, 4, 4);
    XSetForeground(display, stippleGc, 0x123456ul);
    XSetStipple(display, stippleGc, stipple);
    XFreePixmap(display, stipple);
    XSetFillStyle(display, stippleGc, FillStippled);
    XFillRectangle(display, stippled, stippleGc, 0, 0, 4, 4);
    CHECK((pixel_at(display, stippled, 2, 1) & 0xfffffful) == 0x123456ul &&
              (pixel_at(display, stippled, 1, 1) & 0xfffffful) != 0x123456ul,
          "a freed stipple lost its pattern");
    XCopyArea(display, stippled, stippled, NULL, 0, 0, 1, 1, 1, 1);
    CHECK((pixel_at(display, stippled, 1, 1) & 0xfffffful) == 0x123456ul,
          "XCopyArea without a GC did not copy");
    XFreeGC(display, stippleGc);
    XFreePixmap(display, stippled);

    /* Growing a depth-32 window keeps pixels whose alpha byte is zero. */
    XSetWindowAttributes argbAttributes = {.background_pixel = 0xff00ff00ul};
    Window argb = XCreateWindow(display, root, 0, 0, 16, 16, 0, 32, InputOutput,
                                DefaultVisual(display, DefaultScreen(display)),
                                CWBackPixel, &argbAttributes);
    CHECK(argb != None, "depth-32 window creation failed");
    XMapWindow(display, argb);
    GC argbGc = XCreateGC(display, argb, 0, NULL);
    XSetForeground(display, argbGc, 0x00ff0000ul);
    XFillRectangle(display, argb, argbGc, 0, 0, 16, 16);
    XResizeWindow(display, argb, 24, 24);
    CHECK(pixel_at(display, argb, 4, 4) == 0x00ff0000ul,
          "a resize lost depth-32 pixels with zero alpha");
    CHECK(pixel_at(display, argb, 20, 20) == 0xff00ff00ul,
          "a grown depth-32 window did not show its background");
    XFreeGC(display, argbGc);
    XDestroyWindow(display, argb);

    /* CopyFromParent is resolved at creation, not against a later parent. */
    Window shallow = XCreateSimpleWindow(display, root, 0, 0, 16, 16, 0, 0, 0);
    XWindowAttributes inheritedAttributes;
    XReparentWindow(display, inherited, shallow, 0, 0);
    CHECK(XGetWindowAttributes(display, inherited, &inheritedAttributes) &&
              inheritedAttributes.depth == 32,
          "reparenting changed an inherited window depth");
    XDestroyWindow(display, shallow);
    XDestroyWindow(display, deep);

    XFreeGC(display, gc);
    XFreePixmap(display, source);
    XFreePixmap(display, pix);
    return 1;
}

static int test_fill_tiled(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    int depth = DefaultDepth(display, DefaultScreen(display));
    Pixmap tile =
        XCreatePixmap(display, root, TILE_W, TILE_H, (unsigned) depth);
    Pixmap dest =
        XCreatePixmap(display, root, TILE_DEST, TILE_DEST, (unsigned) depth);
    CHECK(tile != None && dest != None, "tile test pixmaps failed");
    GC gc = XCreateGC(display, dest, 0, NULL);
    GC tileGc = XCreateGC(display, tile, 0, NULL);
    CHECK(gc && tileGc, "tile test GCs failed");

    unsigned long tilePx[TILE_H][TILE_W];
    CHECK(make_tile(display, tile, tileGc, 0, tilePx), "tile paint failed");

    unsigned long black = 0xFF000000ul;
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XImage *img = XGetImage(display, dest, 0, 0, 1, 1, AllPlanes, ZPixmap);
    CHECK(img != NULL, "readback of cleared dest failed");
    unsigned long bgPixel = XGetPixel(img, 0, 0);
    XDestroyImage(img);
    for (int y = 0; y < TILE_H; y++)
        for (int x = 0; x < TILE_W; x++)
            CHECK(tilePx[y][x] != bgPixel, "tile pixel equals background");

    XSetTile(display, gc, tile);
    XSetFillStyle(display, gc, FillTiled);

    /* 1. Rectangle with a non-zero and a negative-component origin. */
    int ox = 3, oy = -2;
    XSetTSOrigin(display, gc, ox, oy);
    XFillRectangle(display, dest, gc, 5, 7, 40, 30);
    img = XGetImage(display, dest, 0, 0, TILE_DEST, TILE_DEST, AllPlanes,
                    ZPixmap);
    CHECK(img != NULL, "tiled rectangle readback failed");
    for (int y = 0; y < TILE_DEST; y++)
        for (int x = 0; x < TILE_DEST; x++) {
            Bool inside = x >= 5 && x < 45 && y >= 7 && y < 37;
            unsigned long want =
                inside ? tile_expect(tilePx, x, y, ox, oy) : bgPixel;
            if (XGetPixel(img, x, y) != want) {
                XDestroyImage(img);
                CHECK(0, "tiled rectangle pixel mismatch (phase/bounds)");
            }
        }
    XDestroyImage(img);

    /* A huge negative origin must wrap, not overflow. */
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    ox = -2000000001;
    oy = 1999999999;
    XSetTSOrigin(display, gc, ox, oy);
    XFillRectangle(display, dest, gc, 0, 0, 16, 16);
    img = XGetImage(display, dest, 0, 0, 16, 16, AllPlanes, ZPixmap);
    CHECK(img != NULL, "huge-origin readback failed");
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++)
            CHECK(XGetPixel(img, x, y) ==
                      tile_expect(tilePx, x, y, ox % TILE_W, oy % TILE_H),
                  "huge tile origin did not wrap");
    XDestroyImage(img);

    /* 2. GC clip rectangle limits a tiled fill, with a clip origin. */
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, 1, 1);
    XRectangle clip = {2, 3, 9, 6};
    XSetClipRectangles(display, gc, 10, 20, &clip, 1, Unsorted);
    XFillRectangle(display, dest, gc, 0, 0, TILE_DEST, TILE_DEST);
    XSetClipMask(display, gc, None);
    img = XGetImage(display, dest, 0, 0, TILE_DEST, TILE_DEST, AllPlanes,
                    ZPixmap);
    CHECK(img != NULL, "clipped tile readback failed");
    for (int y = 0; y < TILE_DEST; y++)
        for (int x = 0; x < TILE_DEST; x++) {
            Bool inside = x >= 12 && x < 21 && y >= 23 && y < 29;
            unsigned long want =
                inside ? tile_expect(tilePx, x, y, 1, 1) : bgPixel;
            CHECK(XGetPixel(img, x, y) == want,
                  "GC clip did not bound the tiled fill");
        }
    XDestroyImage(img);

    /* 3. Polygons: axis-aligned square (all pixels), triangle (same coverage
     * as a solid fill), concave star under even-odd.
     */
    XSetTSOrigin(display, gc, -5, 4);
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XPoint square[] = {{10, 10}, {40, 10}, {40, 30}, {10, 30}};
    XFillPolygon(display, dest, gc, square, 4, Convex, CoordModeOrigin);
    img = XGetImage(display, dest, 0, 0, TILE_DEST, TILE_DEST, AllPlanes,
                    ZPixmap);
    CHECK(img != NULL, "tiled square readback failed");
    for (int y = 0; y < TILE_DEST; y++)
        for (int x = 0; x < TILE_DEST; x++) {
            Bool inside = x >= 10 && x < 40 && y >= 10 && y < 30;
            unsigned long want =
                inside ? tile_expect(tilePx, x, y, -5, 4) : bgPixel;
            if (XGetPixel(img, x, y) != want) {
                XDestroyImage(img);
                CHECK(0, "tiled polygon square mismatch");
            }
        }
    XDestroyImage(img);

    /* Xvfb reference coverage for a sloped polygon. Pixel-center sampling
     * moves both edges; X uses integer scanlines for this primitive. */
    static const int polygonXvfbSpans[20][2] = {
        {0, -1},  {0, -1},  {0, -1},  {12, 16}, {12, 21}, {12, 21}, {12, 21},
        {12, 21}, {12, 21}, {12, 20}, {12, 20}, {12, 20}, {12, 20}, {12, 19},
        {11, 19}, {14, 19}, {17, 19}, {0, -1},  {0, -1},  {0, -1},
    };
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XPoint sloped[] = {{12, 2}, {22, 4}, {19, 17}, {11, 14}};
    XFillPolygon(display, dest, gc, sloped, 4, Convex, CoordModeOrigin);
    img = XGetImage(display, dest, 0, 0, 24, 20, AllPlanes, ZPixmap);
    CHECK(img != NULL, "sloped polygon readback failed");
    for (int y = 0; y < 20; ++y)
        for (int x = 0; x < 24; ++x) {
            Bool inside =
                x >= polygonXvfbSpans[y][0] && x <= polygonXvfbSpans[y][1];
            unsigned long want =
                inside ? tile_expect(tilePx, x, y, -5, 4) : bgPixel;
            CHECK(XGetPixel(img, x, y) == want,
                  "sloped tiled polygon differs from Xvfb reference");
        }
    XDestroyImage(img);

    Pixmap ref =
        XCreatePixmap(display, root, TILE_DEST, TILE_DEST, (unsigned) depth);
    GC refGc = XCreateGC(display, ref, 0, NULL);
    CHECK(ref != None && refGc, "reference pixmap failed");
    XPoint star[] = {{32, 2},  {40, 24}, {62, 24}, {44, 38}, {50, 60},
                     {32, 46}, {14, 60}, {20, 38}, {2, 24},  {24, 24}};
    XPoint tri[] = {{4, 4}, {60, 20}, {20, 58}};
    XPoint *shapes[] = {tri, star};
    int counts[] = {3, 10};
    int shapeKinds[] = {Convex, Nonconvex};
    int rules[] = {WindingRule, EvenOddRule};
    for (int k = 0; k < 2; k++) {
        clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
        clear_drawable(display, ref, refGc, black, TILE_DEST, TILE_DEST);
        XSetFillStyle(display, gc, FillTiled);
        XSetFillRule(display, gc, rules[k]);
        XSetFillRule(display, refGc, rules[k]);
        XSetForeground(display, refGc, 0xFFFFFFFFul);
        XFillPolygon(display, ref, refGc, shapes[k], counts[k], shapeKinds[k],
                     CoordModeOrigin);
        XFillPolygon(display, dest, gc, shapes[k], counts[k], shapeKinds[k],
                     CoordModeOrigin);
        XImage *r = XGetImage(display, ref, 0, 0, TILE_DEST, TILE_DEST,
                              AllPlanes, ZPixmap);
        img = XGetImage(display, dest, 0, 0, TILE_DEST, TILE_DEST, AllPlanes,
                        ZPixmap);
        CHECK(r && img, "polygon readback failed");
        int painted = 0;
        for (int y = 0; y < TILE_DEST; y++)
            for (int x = 0; x < TILE_DEST; x++) {
                Bool solid = XGetPixel(r, x, y) != bgPixel;
                unsigned long want =
                    solid ? tile_expect(tilePx, x, y, -5, 4) : bgPixel;
                painted += solid;
                if (XGetPixel(img, x, y) != want) {
                    XDestroyImage(r);
                    XDestroyImage(img);
                    CHECK(0, "tiled polygon differs from solid coverage");
                }
            }
        XDestroyImage(r);
        XDestroyImage(img);
        CHECK(painted > 400, "polygon reference painted too little");
    }
    XSetFillRule(display, gc, WindingRule);

    /* Polygon hugely larger than the drawable stays bounded and correct. */
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XPoint huge[] = {
        {-30000, -30000}, {30000, -30000}, {30000, 30000}, {-30000, 30000}};
    XFillPolygon(display, dest, gc, huge, 4, Convex, CoordModeOrigin);
    img = XGetImage(display, dest, 0, 0, TILE_DEST, TILE_DEST, AllPlanes,
                    ZPixmap);
    CHECK(img != NULL, "huge polygon readback failed");
    CHECK(XGetPixel(img, 0, 0) == tile_expect(tilePx, 0, 0, -5, 4) &&
              XGetPixel(img, 63, 63) == tile_expect(tilePx, 63, 63, -5, 4),
          "oversized tiled polygon not painted to the drawable edges");
    XDestroyImage(img);

    XFillRectangle(display, dest, gc, 0, 0, 65535u, 65535u);
    img = XGetImage(display, dest, 0, 0, TILE_DEST, TILE_DEST, AllPlanes,
                    ZPixmap);
    CHECK(img != NULL &&
              XGetPixel(img, 63, 63) == tile_expect(tilePx, 63, 63, -5, 4),
          "oversized tiled rectangle not painted to the drawable edge");
    XDestroyImage(img);

    /* 4. Solid and tiled pie and chord fills share their span coverage. */
    int arcModes[] = {ArcPieSlice, ArcChord};
    for (int m = 0; m < 2; m++) {
        for (int pass = 0; pass < 2; pass++) {
            int a1 = pass ? 30 * 64 : 0, a2 = pass ? 250 * 64 : 360 * 64;
            clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
            clear_drawable(display, ref, refGc, black, TILE_DEST, TILE_DEST);
            XSetFillStyle(display, gc, FillTiled);
            XSetArcMode(display, gc, arcModes[m]);
            XSetArcMode(display, refGc, arcModes[m]);
            XSetForeground(display, refGc, 0xFFFFFFFFul);
            XFillArc(display, ref, refGc, 6, 8, 50, 44, a1, a2);
            XFillArc(display, dest, gc, 6, 8, 50, 44, a1, a2);
            XImage *r = XGetImage(display, ref, 0, 0, TILE_DEST, TILE_DEST,
                                  AllPlanes, ZPixmap);
            img = XGetImage(display, dest, 0, 0, TILE_DEST, TILE_DEST,
                            AllPlanes, ZPixmap);
            CHECK(r && img, "arc readback failed");
            int disagree = 0, painted = 0;
            for (int y = 0; y < TILE_DEST; y++)
                for (int x = 0; x < TILE_DEST; x++) {
                    unsigned long got = XGetPixel(img, x, y);
                    Bool solid = XGetPixel(r, x, y) != bgPixel;
                    if (got != bgPixel) {
                        painted++;
                        CHECK(got == tile_expect(tilePx, x, y, -5, 4),
                              "tiled arc pixel is not the phased tile color");
                    }
                    disagree += solid != (got != bgPixel);
                }
            XDestroyImage(r);
            XDestroyImage(img);
            CHECK(painted > 600, "tiled arc painted too little");
            CHECK(disagree == 0, "tiled arc coverage differs from solid arc");
        }
    }
    XSetArcMode(display, gc, ArcPieSlice);

    /* 5. Raster op: GXxor against a known destination, and plane mask. */
    clear_drawable(display, dest, gc, 0xFF102030ul, TILE_DEST, TILE_DEST);
    XImage *base = XGetImage(display, dest, 0, 0, 1, 1, AllPlanes, ZPixmap);
    CHECK(base != NULL, "xor base readback failed");
    unsigned long basePx = XGetPixel(base, 0, 0);
    XDestroyImage(base);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, 2, 1);
    XSetFunction(display, gc, GXxor);
    XFillRectangle(display, dest, gc, 8, 8, 20, 12);
    XSetFunction(display, gc, GXcopy);
    img = XGetImage(display, dest, 0, 0, 32, 32, AllPlanes, ZPixmap);
    CHECK(img != NULL, "xor readback failed");
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++) {
            Bool inside = x >= 8 && x < 28 && y >= 8 && y < 20;
            unsigned long want =
                inside ? ((basePx ^ tile_expect(tilePx, x, y, 2, 1)) &
                          0x00FFFFFFul) |
                             (basePx & 0xFF000000ul)
                       : basePx;
            unsigned long got = XGetPixel(img, x, y);
            if ((got & 0x00FFFFFFul) != (want & 0x00FFFFFFul)) {
                XDestroyImage(img);
                CHECK(0, "GXxor tiled fill mismatch");
            }
        }
    XDestroyImage(img);

    clear_drawable(display, dest, gc, 0xFF102030ul, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetPlaneMask(display, gc, 0x0000FF00ul);
    XFillRectangle(display, dest, gc, 0, 0, 12, 12);
    XSetPlaneMask(display, gc, AllPlanes);
    img = XGetImage(display, dest, 0, 0, 12, 12, AllPlanes, ZPixmap);
    CHECK(img != NULL, "plane-mask readback failed");
    for (int y = 0; y < 12; y++)
        for (int x = 0; x < 12; x++) {
            unsigned long want =
                (basePx & ~0x0000FF00ul) |
                (tile_expect(tilePx, x, y, 2, 1) & 0x0000FF00ul);
            CHECK(
                (XGetPixel(img, x, y) & 0x00FFFFFFul) == (want & 0x00FFFFFFul),
                "plane mask ignored by tiled fill");
        }
    XDestroyImage(img);

    /* 6. Tile mutation: a redrawn tile must show up in the next fill. */
    unsigned long tile2[TILE_H][TILE_W];
    CHECK(make_tile(display, tile, tileGc, 90, tile2), "tile repaint failed");
    CHECK(tile2[0][0] != tilePx[0][0], "repainted tile identical");
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, 0, 0);
    XFillRectangle(display, dest, gc, 0, 0, 16, 16);
    img = XGetImage(display, dest, 0, 0, 16, 16, AllPlanes, ZPixmap);
    CHECK(img != NULL, "mutation readback failed");
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++)
            CHECK(XGetPixel(img, x, y) == tile_expect(tile2, x, y, 0, 0),
                  "tiled fill used a stale tile after mutation");
    XDestroyImage(img);

    /* 7. Tile as destination: result is the snapshot, shifted. */
    CHECK(make_tile(display, tile, tileGc, 0, tilePx), "tile reset failed");
    XSetTSOrigin(display, gc, 1, 0);
    XFillRectangle(display, tile, gc, 0, 0, TILE_W, TILE_H);
    img = XGetImage(display, tile, 0, 0, TILE_W, TILE_H, AllPlanes, ZPixmap);
    CHECK(img != NULL, "self-fill readback failed");
    for (int y = 0; y < TILE_H; y++)
        for (int x = 0; x < TILE_W; x++)
            CHECK(XGetPixel(img, x, y) == tile_expect(tilePx, x, y, 1, 0),
                  "tile-as-destination fill was not snapshot-based");
    XDestroyImage(img);
    CHECK(make_tile(display, tile, tileGc, 0, tilePx), "tile reset 2 failed");

    /* 8. Depth mismatch raises BadMatch and draws nothing. */
    Pixmap bitmap = XCreatePixmap(display, root, 2, 2, 1);
    CHECK(bitmap != None, "depth-1 tile failed");
    clear_drawable(display, dest, gc, black, TILE_DEST, TILE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetTile(display, gc, bitmap);
    int (*oldHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(tile_error_handler);
    tileErrorCount = 0;
    XFillRectangle(display, dest, gc, 0, 0, 8, 8);
    XSync(display, False);
    XSetErrorHandler(oldHandler);
    CHECK(tileErrorCount == 1 && tileErrorCode == BadMatch,
          "mismatched tile depth did not raise BadMatch");
    img = XGetImage(display, dest, 0, 0, 8, 8, AllPlanes, ZPixmap);
    CHECK(img != NULL && XGetPixel(img, 3, 3) == bgPixel,
          "BadMatch tiled fill still drew");
    XDestroyImage(img);
    XSetTile(display, gc, tile);

    /* 9. Two top-level windows (separate renderers) tile the same pixmap, and
     * the pixmap survives destruction of one of them.
     */
    Window wins[2];
    for (int i = 0; i < 2; i++) {
        wins[i] = XCreateSimpleWindow(display, root, 10 * i, 10 * i, 40, 30, 0,
                                      0, black);
        CHECK(wins[i] != None, "tile window creation failed");
        XMapWindow(display, wins[i]);
    }
    XSync(display, False);
    for (int i = 0; i < 2; i++) {
        GC wgc = XCreateGC(display, wins[i], 0, NULL);
        XSetTile(display, wgc, tile);
        XSetFillStyle(display, wgc, FillTiled);
        XSetTSOrigin(display, wgc, 2 + i, 1);
        XFillRectangle(display, wins[i], wgc, 4, 5, 30, 20);
        img = XGetImage(display, wins[i], 0, 0, 40, 30, AllPlanes, ZPixmap);
        CHECK(img != NULL, "window tiled readback failed");
        for (int y = 5; y < 25; y++)
            for (int x = 4; x < 34; x++)
                CHECK(
                    XGetPixel(img, x, y) == tile_expect(tilePx, x, y, 2 + i, 1),
                    "tiled fill into window renderer mismatch");
        XDestroyImage(img);
        XFreeGC(display, wgc);
        XDestroyWindow(display, wins[i]);
    }

    /* 10. A GC with FillTiled but no tile falls back to the foreground. */
    GC bare = XCreateGC(display, dest, 0, NULL);
    clear_drawable(display, dest, bare, black, TILE_DEST, TILE_DEST);
    XSetForeground(display, bare, 0xFF00FF00ul);
    XSetFillStyle(display, bare, FillTiled);
    XFillRectangle(display, dest, bare, 0, 0, 4, 4);
    img = XGetImage(display, dest, 0, 0, 4, 4, AllPlanes, ZPixmap);
    CHECK(img != NULL && XGetPixel(img, 1, 1) != bgPixel,
          "tile-less FillTiled painted nothing");
    XDestroyImage(img);

    /* Public pixmap deletion preserves the tiles held by GCs. The copy must
     * take its own reference, even though the original XID is already gone. */
    XGCValues tiledValues = {.tile = tile, .fill_style = FillTiled};
    CHECK(XChangeGC(display, bare, GCTile | GCFillStyle, &tiledValues),
          "could not change GC tile");
    XFreeGC(display, tileGc);
    XFreePixmap(display, tile);
    CHECK(XCopyGC(display, bare, GCTile | GCFillStyle, refGc),
          "could not copy retained GC tile");
    XFreeGC(display, bare);
    XFreeGC(display, gc);
    XFillRectangle(display, dest, refGc, 0, 0, TILE_W, TILE_H);
    img = XGetImage(display, dest, 0, 0, TILE_W, TILE_H, AllPlanes, ZPixmap);
    CHECK(img != NULL, "retained tile readback failed");
    for (int y = 0; y < TILE_H; y++)
        for (int x = 0; x < TILE_W; x++)
            CHECK(XGetPixel(img, x, y) == tile_expect(tilePx, x, y, 0, 0),
                  "GC copy lost a tile after its pixmap and source GC were "
                  "freed");
    XDestroyImage(img);
    XFreeGC(display, refGc);
    XFreePixmap(display, bitmap);
    XFreePixmap(display, ref);
    XFreePixmap(display, dest);
    return 1;
}


/* Tiled-fill edge cases from review: phase across stamp boundaries, a tile
 * that is also the destination, extreme arc angles, tiles larger than 4096,
 * and wide lines.
 */
#define BIG_DEST 200

static int test_fill_tiled_limits(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    int depth = DefaultDepth(display, DefaultScreen(display));
    Pixmap tile =
        XCreatePixmap(display, root, TILE_W, TILE_H, (unsigned) depth);
    Pixmap dest =
        XCreatePixmap(display, root, BIG_DEST, BIG_DEST, (unsigned) depth);
    CHECK(tile != None && dest != None, "limits pixmaps failed");
    GC gc = XCreateGC(display, dest, 0, NULL);
    GC tileGc = XCreateGC(display, tile, 0, NULL);
    CHECK(gc && tileGc, "limits GCs failed");
    unsigned long tilePx[TILE_H][TILE_W];
    CHECK(make_tile(display, tile, tileGc, 0, tilePx), "limits tile failed");
    unsigned long black = 0xFF000000ul;
    clear_drawable(display, dest, gc, black, BIG_DEST, BIG_DEST);
    XImage *img = XGetImage(display, dest, 0, 0, 1, 1, AllPlanes, ZPixmap);
    CHECK(img != NULL, "limits bg readback failed");
    unsigned long bgPixel = XGetPixel(img, 0, 0);
    XDestroyImage(img);

    /* 1. The 4x3 tile is stamped as a 64x66 block. A fill several blocks wide
     * and tall, started mid-block, with origins that do not line up with the
     * block grid, must stay in phase across every block boundary.
     */
    static const int origins[][2] = {{0, 0}, {5, -7}, {-61, 65}, {63, 1}};
    for (unsigned o = 0; o < sizeof origins / sizeof origins[0]; o++) {
        int ox = origins[o][0], oy = origins[o][1];
        clear_drawable(display, dest, gc, black, BIG_DEST, BIG_DEST);
        XSetTile(display, gc, tile);
        XSetFillStyle(display, gc, FillTiled);
        XSetTSOrigin(display, gc, ox, oy);
        XFillRectangle(display, dest, gc, 37, 29, 150, 140);
        img = XGetImage(display, dest, 0, 0, BIG_DEST, BIG_DEST, AllPlanes,
                        ZPixmap);
        CHECK(img != NULL, "stamp-boundary readback failed");
        for (int y = 0; y < BIG_DEST; y++)
            for (int x = 0; x < BIG_DEST; x++) {
                Bool inside = x >= 37 && x < 187 && y >= 29 && y < 169;
                unsigned long want =
                    inside ? tile_expect(tilePx, x, y, ox, oy) : bgPixel;
                if (XGetPixel(img, x, y) != want) {
                    XDestroyImage(img);
                    CHECK(0, "tile phase broke across a stamp boundary");
                }
            }
        XDestroyImage(img);
    }

    /* 2. Same through a GC clip that begins inside a stamp block. */
    clear_drawable(display, dest, gc, black, BIG_DEST, BIG_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, 2, 3);
    XRectangle clip = {70, 66, 100, 90};
    XSetClipRectangles(display, gc, 0, 0, &clip, 1, Unsorted);
    XFillRectangle(display, dest, gc, 0, 0, BIG_DEST, BIG_DEST);
    XSetClipMask(display, gc, None);
    img =
        XGetImage(display, dest, 0, 0, BIG_DEST, BIG_DEST, AllPlanes, ZPixmap);
    CHECK(img != NULL, "clipped stamp readback failed");
    for (int y = 0; y < BIG_DEST; y++)
        for (int x = 0; x < BIG_DEST; x++) {
            Bool inside = x >= 70 && x < 170 && y >= 66 && y < 156;
            CHECK(XGetPixel(img, x, y) ==
                      (inside ? tile_expect(tilePx, x, y, 2, 3) : bgPixel),
                  "clip inside a stamp block broke tile phase");
        }
    XDestroyImage(img);

    /* 3. The tile as its own destination, repeatedly and through every fill
     * entry point: each fill must read the tile as it was before the fill and
     * the pixmap's cached readback must reflect the result afterwards.
     */
    GC selfGc = XCreateGC(display, tile, 0, NULL);
    XSetTile(display, selfGc, tile);
    XSetFillStyle(display, selfGc, FillTiled);
    unsigned long cur[TILE_H][TILE_W];
    memcpy(cur, tilePx, sizeof cur);
    XPoint whole[] = {{0, 0}, {TILE_W, 0}, {TILE_W, TILE_H}, {0, TILE_H}};
    for (int step = 0; step < 4; step++) {
        int how = step % 3;
        XSetTSOrigin(display, selfGc, 1, 1);
        if (how == 0)
            XFillRectangle(display, tile, selfGc, 0, 0, TILE_W, TILE_H);
        else if (how == 1)
            XFillPolygon(display, tile, selfGc, whole, 4, Convex,
                         CoordModeOrigin);
        else
            XFillArc(display, tile, selfGc, -20, -20, 80, 80, 0, 360 * 64);
        unsigned long next[TILE_H][TILE_W];
        for (int y = 0; y < TILE_H; y++)
            for (int x = 0; x < TILE_W; x++)
                next[y][x] = tile_expect(cur, x, y, 1, 1);
        memcpy(cur, next, sizeof cur);
        img =
            XGetImage(display, tile, 0, 0, TILE_W, TILE_H, AllPlanes, ZPixmap);
        CHECK(img != NULL, "self tile readback failed");
        for (int y = 0; y < TILE_H; y++)
            for (int x = 0; x < TILE_W; x++)
                CHECK(XGetPixel(img, x, y) == cur[y][x],
                      "self-tiled fill stale or not snapshot-based");
        XDestroyImage(img);
    }
    /* The software raster-op route (GXxor) and a no-op must also leave the
     * tile readable and correct.
     */
    XSetFunction(display, selfGc, GXnoop);
    XFillRectangle(display, tile, selfGc, 0, 0, TILE_W, TILE_H);
    XSetFunction(display, selfGc, GXcopy);
    img = XGetImage(display, tile, 0, 0, TILE_W, TILE_H, AllPlanes, ZPixmap);
    CHECK(img != NULL, "noop self readback failed");
    for (int y = 0; y < TILE_H; y++)
        for (int x = 0; x < TILE_W; x++)
            CHECK(XGetPixel(img, x, y) == cur[y][x], "GXnoop altered a tile");
    XDestroyImage(img);
    XSetFunction(display, selfGc, GXxor);
    XSetTSOrigin(display, selfGc, 0, 0);
    XFillRectangle(display, tile, selfGc, 0, 0, TILE_W, TILE_H);
    XSetFunction(display, selfGc, GXcopy);
    img = XGetImage(display, tile, 0, 0, TILE_W, TILE_H, AllPlanes, ZPixmap);
    CHECK(img != NULL, "xor self readback failed");
    for (int y = 0; y < TILE_H; y++)
        for (int x = 0; x < TILE_W; x++)
            CHECK((XGetPixel(img, x, y) & 0xFFFFFFul) == 0,
                  "x XOR x through a self tile is not zero");
    XDestroyImage(img);
    XFreeGC(display, selfGc);
    CHECK(make_tile(display, tile, tileGc, 0, tilePx), "tile restore failed");

    /* 4. XFillArc stores all six arguments in 16-bit wire fields. */
    for (int pass = 0; pass < 2; pass++) {
        int offset = pass ? -65536 : 65536;
        Pixmap shots[2];
        for (int k = 0; k < 2; k++) {
            clear_drawable(display, dest, gc, black, BIG_DEST, BIG_DEST);
            XSetFillStyle(display, gc, FillTiled);
            XSetTSOrigin(display, gc, 1, 2);
            XSetArcMode(display, gc, ArcPieSlice);
            XFillArc(display, dest, gc, 20 + k * offset, 20 - k * offset,
                     120u + k * 65536u, 100u + k * 65536u, 30 * 64 + k * offset,
                     250 * 64 - k * offset);
            shots[k] = XCreatePixmap(display, root, BIG_DEST, BIG_DEST,
                                     (unsigned) depth);
            XCopyArea(display, dest, shots[k], gc, 0, 0, BIG_DEST, BIG_DEST, 0,
                      0);
        }
        XImage *a = XGetImage(display, shots[0], 0, 0, BIG_DEST, BIG_DEST,
                              AllPlanes, ZPixmap);
        XImage *b = XGetImage(display, shots[1], 0, 0, BIG_DEST, BIG_DEST,
                              AllPlanes, ZPixmap);
        CHECK(a && b, "arc argument truncation readback failed");
        int painted = 0;
        for (int y = 0; y < BIG_DEST; y++)
            for (int x = 0; x < BIG_DEST; x++) {
                painted += XGetPixel(a, x, y) != bgPixel;
                CHECK(XGetPixel(a, x, y) == XGetPixel(b, x, y),
                      "arc argument differs after wire truncation");
            }
        CHECK(painted > 2000,
              "arc argument truncation fixture painted too little");
        XDestroyImage(a);
        XDestroyImage(b);
        XFreePixmap(display, shots[0]);
        XFreePixmap(display, shots[1]);
    }
    /* A width or sweep that truncates to zero paints nothing. */
    clear_drawable(display, dest, gc, black, BIG_DEST, BIG_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XFillArc(display, dest, gc, 20, 20, 60, 60, INT_MAX, INT_MIN);
    XFillArc(display, dest, gc, 20, 20, 65536u, 60, 0, 360 * 64);
    img =
        XGetImage(display, dest, 0, 0, BIG_DEST, BIG_DEST, AllPlanes, ZPixmap);
    CHECK(img != NULL, "empty arc readback failed");
    for (int y = 0; y < BIG_DEST; y++)
        for (int x = 0; x < BIG_DEST; x++)
            CHECK(XGetPixel(img, x, y) == bgPixel, "empty arc painted a pixel");
    XDestroyImage(img);

    /* 5. Tiles wider than 4096 are used, not silently replaced by solid. The
     * test tile marks columns 4097 and 4099 and the wrap to column 0.
     */
    enum { WIDE = 4100 };
    Pixmap wide = XCreatePixmap(display, root, WIDE, 2, (unsigned) depth);
    CHECK(wide != None, "wide tile creation failed");
    GC wideGc = XCreateGC(display, wide, 0, NULL);
    XSetForeground(display, wideGc, 0xFF204060ul);
    XFillRectangle(display, wide, wideGc, 0, 0, WIDE, 2);
    XSetForeground(display, wideGc, 0xFFC03020ul);
    XDrawPoint(display, wide, wideGc, 4097, 1);
    XSetForeground(display, wideGc, 0xFF30C020ul);
    XDrawPoint(display, wide, wideGc, 0, 0);
    XImage *wi = XGetImage(display, wide, 0, 0, WIDE, 2, AllPlanes, ZPixmap);
    CHECK(wi != NULL, "wide tile readback failed");
    unsigned long wideBase = XGetPixel(wi, 100, 0);
    unsigned long wideMark = XGetPixel(wi, 4097, 1);
    unsigned long wideWrap = XGetPixel(wi, 0, 0);
    CHECK(wideBase != wideMark && wideBase != wideWrap && wideMark != wideWrap,
          "wide tile marks not distinct");
    XDestroyImage(wi);
    clear_drawable(display, dest, gc, black, BIG_DEST, BIG_DEST);
    XSetTile(display, gc, wide);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, 10 - 4097, 0);
    XFillRectangle(display, dest, gc, 0, 0, 40, 4);
    img = XGetImage(display, dest, 0, 0, 40, 4, AllPlanes, ZPixmap);
    CHECK(img != NULL, "wide tiled readback failed");
    CHECK(XGetPixel(img, 10, 1) == wideMark, "tile column 4097 not drawn");
    CHECK(XGetPixel(img, 10, 0) == wideBase, "wide tile row phase wrong");
    CHECK(XGetPixel(img, 13, 0) == wideWrap, "wide tile did not wrap at 4100");
    CHECK(XGetPixel(img, 30, 2) == XGetPixel(img, 30, 0),
          "wide tile height phase wrong");
    XDestroyImage(img);
    XFreeGC(display, wideGc);
    XFreePixmap(display, wide);
    XSetTile(display, gc, tile);

    /* 6. Wide lines honor the tile (previously a 1-pixel solid fallback). */
    clear_drawable(display, dest, gc, black, BIG_DEST, BIG_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, -3, 5);
    XSetLineAttributes(display, gc, 6, LineSolid, CapButt, JoinMiter);
    XDrawLine(display, dest, gc, 20, 50, 150, 50);
    XSetLineAttributes(display, gc, 0, LineSolid, CapButt, JoinMiter);
    img =
        XGetImage(display, dest, 0, 0, BIG_DEST, BIG_DEST, AllPlanes, ZPixmap);
    CHECK(img != NULL, "wide line readback failed");
    int stroked = 0;
    for (int y = 0; y < BIG_DEST; y++)
        for (int x = 0; x < BIG_DEST; x++) {
            unsigned long got = XGetPixel(img, x, y);
            if (got != bgPixel) {
                stroked++;
                CHECK(got == tile_expect(tilePx, x, y, -3, 5),
                      "wide tiled line pixel is not the phased tile color");
            }
        }
    CHECK(stroked >= 130 * 6 - 12 && stroked <= 130 * 6 + 12,
          "wide tiled line has wrong coverage");
    CHECK(XGetPixel(img, 80, 47) != bgPixel &&
              XGetPixel(img, 80, 52) != bgPixel &&
              XGetPixel(img, 80, 44) == bgPixel &&
              XGetPixel(img, 80, 56) == bgPixel,
          "wide tiled line has wrong thickness");
    XDestroyImage(img);

    XFreeGC(display, tileGc);
    XFreeGC(display, gc);
    XFreePixmap(display, dest);
    XFreePixmap(display, tile);
    return 1;
}


/* ---- Tiled strokes: thin lines, arcs, non-GXcopy wide lines ------------- */

#define STROKE_DEST 100

typedef void (*StrokeDraw)(Display *display, Drawable d, GC gc);

static void stroke_attrs(Display *display,
                         GC gc,
                         int width,
                         int style,
                         int cap,
                         int join)
{
    static const char dashes[] = {6, 4};
    XSetLineAttributes(display, gc, (unsigned) width, style, cap, join);
    if (style != LineSolid)
        XSetDashes(display, gc, 0, dashes, 2);
}

static void draw_thin_closed_polyline(Display *display, Drawable d, GC gc)
{
    /* Closes on its start point and runs a diagonal over existing pixels. */
    XPoint pts[] = {{10, 10}, {50, 10}, {50, 50}, {10, 50},
                    {10, 10}, {50, 50}, {50, 10}};
    stroke_attrs(display, gc, 0, LineSolid, CapButt, JoinMiter);
    XDrawLines(display, d, gc, pts, 7, CoordModeOrigin);
}

static void draw_thin_crossing_segments(Display *display, Drawable d, GC gc)
{
    XSegment segs[] = {{10, 10, 60, 60},
                       {10, 60, 60, 10},
                       {20, 20, 40, 40}, /* collinear overlap with the first */
                       {5, 35, 70, 35},
                       {35, 5, 35, 70}};
    stroke_attrs(display, gc, 1, LineSolid, CapButt, JoinMiter);
    XDrawSegments(display, d, gc, segs, 5);
}

static void draw_thin_dashed_line(Display *display, Drawable d, GC gc)
{
    stroke_attrs(display, gc, 0, LineOnOffDash, CapButt, JoinMiter);
    XDrawLine(display, d, gc, 8, 20, 90, 70);
}

static void draw_wide_zigzag(Display *display, Drawable d, GC gc)
{
    /* Sharp miter joins and a self-crossing tail. */
    XPoint pts[] = {{10, 70}, {30, 12}, {50, 70}, {70, 12}, {20, 40}};
    stroke_attrs(display, gc, 7, LineSolid, CapProjecting, JoinMiter);
    XDrawLines(display, d, gc, pts, 5, CoordModeOrigin);
}

static void draw_wide_round_segments(Display *display, Drawable d, GC gc)
{
    XSegment segs[] = {{10, 10, 80, 70}, {10, 70, 80, 10}, {45, 5, 45, 80}};
    stroke_attrs(display, gc, 6, LineSolid, CapRound, JoinRound);
    XDrawSegments(display, d, gc, segs, 3);
}

static void draw_wide_dashed(Display *display, Drawable d, GC gc)
{
    XPoint pts[] = {{8, 20}, {85, 20}, {85, 75}, {15, 40}};
    stroke_attrs(display, gc, 4, LineOnOffDash, CapButt, JoinBevel);
    XDrawLines(display, d, gc, pts, 4, CoordModeOrigin);
}

static void draw_wide_double_dash(Display *display, Drawable d, GC gc)
{
    stroke_attrs(display, gc, 3, LineDoubleDash, CapRound, JoinRound);
    XDrawLine(display, d, gc, 8, 30, 90, 62);
}

static void draw_thin_arcs(Display *display, Drawable d, GC gc)
{
    /* One request with two independently drawn, crossing outlines. */
    XArc arcs[] = {{10, 10, 60, 50, 0, 360 * 64},
                   {30, 20, 40, 40, 30 * 64, 250 * 64}};
    stroke_attrs(display, gc, 0, LineSolid, CapButt, JoinMiter);
    XDrawArcs(display, d, gc, arcs, 2);
}

static void draw_wide_arcs(Display *display, Drawable d, GC gc)
{
    XArc arcs[] = {{10, 10, 70, 60, 0, 360 * 64},
                   {30, 20, 60, 60, 40 * 64, 200 * 64}};
    stroke_attrs(display, gc, 6, LineSolid, CapButt, JoinMiter);
    XDrawArcs(display, d, gc, arcs, 2);
}

static void draw_thin_rectangle(Display *display, Drawable d, GC gc)
{
    stroke_attrs(display, gc, 0, LineSolid, CapButt, JoinMiter);
    XDrawRectangle(display, d, gc, 12, 14, 60, 40);
}

static void draw_wide_rectangle(Display *display, Drawable d, GC gc)
{
    stroke_attrs(display, gc, 5, LineSolid, CapButt, JoinMiter);
    XDrawRectangle(display, d, gc, 12, 14, 60, 40);
}

/* Draw one shape tiled three ways and compare:
 *  - GXcopy: every stroked pixel carries the phased tile color. When
 *    exactSolid, the stroked set also equals the solid stroke of the same
 *    geometry (wide strokes share one rasterizer with the solid path).
 *  - GXxor over a known base: polyline pixels read base ^ tile and every
 *    other pixel is untouched. XDrawSegments and XDrawArcs are tested
 *    separately because intersections are drawn once per primitive.
 *  - the same again through a GC clip rectangle.
 * Returns the stroked pixel count, or -1 on failure.
 */
static int stroke_case(Display *display,
                       Pixmap dest,
                       Pixmap ref,
                       GC gc,
                       GC refGc,
                       unsigned long tilePx[TILE_H][TILE_W],
                       StrokeDraw draw,
                       Bool exactSolid,
                       const char *name)
{
    enum { W = STROKE_DEST };
    unsigned long black = 0xFF000000ul, base = 0xFF102030ul;
    static unsigned char covered[W][W];
    const int ox = -3, oy = 5;
    int count = -1;

    clear_drawable(display, dest, gc, black, W, W);
    XImage *img = XGetImage(display, dest, 0, 0, 1, 1, AllPlanes, ZPixmap);
    unsigned long bg = img ? XGetPixel(img, 0, 0) : 0;
    if (img)
        XDestroyImage(img);

    XSetTSOrigin(display, gc, ox, oy);
    XSetFillStyle(display, gc, FillTiled);
    XSetFunction(display, gc, GXcopy);
    draw(display, dest, gc);
    img = XGetImage(display, dest, 0, 0, W, W, AllPlanes, ZPixmap);
    if (!img) {
        fprintf(stderr, "stroke case %s: readback failed\n", name);
        return -1;
    }
    count = 0;
    memset(covered, 0, sizeof covered);
    for (int y = 0; y < W; y++)
        for (int x = 0; x < W; x++) {
            unsigned long got = XGetPixel(img, x, y);
            if (got == bg)
                continue;
            covered[y][x] = 1;
            count++;
            if (got != tile_expect(tilePx, x, y, ox, oy)) {
                fprintf(stderr, "stroke case %s: pixel %d,%d is not tile\n",
                        name, x, y);
                XDestroyImage(img);
                return -1;
            }
        }
    XDestroyImage(img);

    if (exactSolid) {
        clear_drawable(display, ref, refGc, black, W, W);
        XSetFillStyle(display, refGc, FillSolid);
        XSetForeground(display, refGc, 0xFFFFFFFFul);
        XSetBackground(display, refGc, 0xFFFFFFFFul);
        draw(display, ref, refGc);
        XImage *r = XGetImage(display, ref, 0, 0, W, W, AllPlanes, ZPixmap);
        if (!r)
            return -1;
        for (int y = 0; y < W; y++)
            for (int x = 0; x < W; x++)
                if ((XGetPixel(r, x, y) != bg) != (covered[y][x] != 0)) {
                    fprintf(
                        stderr,
                        "stroke case %s: tiled coverage != solid at %d,%d\n",
                        name, x, y);
                    XDestroyImage(r);
                    return -1;
                }
        XDestroyImage(r);
    }

    /* X repeats some pixels of these: crossings, and the first pixel of a
     * closed thin line that is not solid.
     */
    if (draw == draw_thin_closed_polyline || draw == draw_thin_rectangle ||
        draw == draw_thin_crossing_segments ||
        draw == draw_wide_round_segments || draw == draw_thin_arcs ||
        draw == draw_wide_arcs)
        return count;

    XRectangle clip = {20, 18, 50, 40};
    for (int pass = 0; pass < 2; pass++) {
        clear_drawable(display, dest, gc, base, W, W);
        XSetFillStyle(display, gc, FillTiled);
        XSetTSOrigin(display, gc, ox, oy);
        if (pass)
            XSetClipRectangles(display, gc, 0, 0, &clip, 1, Unsorted);
        XSetFunction(display, gc, GXxor);
        draw(display, dest, gc);
        XSetFunction(display, gc, GXcopy);
        XSetClipMask(display, gc, None);
        img = XGetImage(display, dest, 0, 0, W, W, AllPlanes, ZPixmap);
        if (!img)
            return -1;
        XImage *b =
            XGetImage(display, dest, W - 1, W - 1, 1, 1, AllPlanes, ZPixmap);
        unsigned long basePx = b ? XGetPixel(b, 0, 0) : 0;
        if (b)
            XDestroyImage(b);
        for (int y = 0; y < W; y++)
            for (int x = 0; x < W; x++) {
                Bool in = covered[y][x] != 0;
                if (pass)
                    in = in && x >= clip.x && x < clip.x + clip.width &&
                         y >= clip.y && y < clip.y + clip.height;
                unsigned long want =
                    in ? basePx ^ tile_expect(tilePx, x, y, ox, oy) : basePx;
                if ((XGetPixel(img, x, y) & 0xFFFFFFul) !=
                    (want & 0xFFFFFFul)) {
                    fprintf(stderr,
                            "stroke case %s: GXxor%s pixel %d,%d is not "
                            "base^tile exactly once (got %06lx want %06lx)\n",
                            name, pass ? " clipped" : "", x, y,
                            XGetPixel(img, x, y) & 0xFFFFFFul,
                            want & 0xFFFFFFul);
                    XDestroyImage(img);
                    return -1;
                }
            }
        XDestroyImage(img);
    }
    return count;
}

static int test_fill_tiled_strokes(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    int depth = DefaultDepth(display, DefaultScreen(display));
    Pixmap tile =
        XCreatePixmap(display, root, TILE_W, TILE_H, (unsigned) depth);
    Pixmap dest = XCreatePixmap(display, root, STROKE_DEST, STROKE_DEST,
                                (unsigned) depth);
    Pixmap ref = XCreatePixmap(display, root, STROKE_DEST, STROKE_DEST,
                               (unsigned) depth);
    CHECK(tile != None && dest != None && ref != None, "stroke pixmaps");
    GC gc = XCreateGC(display, dest, 0, NULL);
    GC refGc = XCreateGC(display, ref, 0, NULL);
    GC tileGc = XCreateGC(display, tile, 0, NULL);
    CHECK(gc && refGc && tileGc, "stroke GCs");
    unsigned long tilePx[TILE_H][TILE_W];
    CHECK(make_tile(display, tile, tileGc, 0, tilePx), "stroke tile paint");
    XSetTile(display, gc, tile);

    static const struct {
        const char *name;
        StrokeDraw draw;
        Bool exactSolid;
        int minCover;
    } cases[] = {
        {"thin closed polyline", draw_thin_closed_polyline, False, 150},
        {"thin crossing segments", draw_thin_crossing_segments, False, 200},
        {"thin dashed line", draw_thin_dashed_line, False, 30},
        {"wide zigzag", draw_wide_zigzag, True, 500},
        {"wide round segments", draw_wide_round_segments, True, 800},
        {"wide dashed", draw_wide_dashed, True, 300},
        {"wide double dash", draw_wide_double_dash, True, 250},
        {"thin arcs", draw_thin_arcs, False, 200},
        {"wide arcs", draw_wide_arcs, True, 800},
        {"thin rectangle", draw_thin_rectangle, False, 150},
        {"wide rectangle", draw_wide_rectangle, True, 600},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int n = stroke_case(display, dest, ref, gc, refGc, tilePx,
                            cases[i].draw, cases[i].exactSolid, cases[i].name);
        CHECK(n >= 0, "tiled stroke case failed (see stderr)");
        if (n < cases[i].minCover)
            fprintf(stderr, "stroke case %s painted only %d pixels\n",
                    cases[i].name, n);
        CHECK(n >= cases[i].minCover, "tiled stroke painted too little");
    }

    /* Xvfb reference: independent segments apply GXxor twice at a crossing. */
    clear_drawable(display, dest, gc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    XImage *crossBase =
        XGetImage(display, dest, 0, 0, 1, 1, AllPlanes, ZPixmap);
    CHECK(crossBase != NULL, "segment background readback");
    unsigned long crossBg = XGetPixel(crossBase, 0, 0);
    XDestroyImage(crossBase);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, -3, 5);
    XSetLineAttributes(display, gc, 0, LineSolid, CapButt, JoinMiter);
    XSetFunction(display, gc, GXxor);
    XSegment crossing[] = {{12, 40, 80, 40}, {40, 12, 40, 80}};
    XDrawSegments(display, dest, gc, crossing, 2);
    XSetFunction(display, gc, GXcopy);
    XImage *cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST,
                              AllPlanes, ZPixmap);
    CHECK(cross != NULL, "crossing segment readback");
    CHECK((XGetPixel(cross, 40, 40) & 0xFFFFFFul) == (crossBg & 0xFFFFFFul),
          "intersecting segments did not apply XOR twice");
    CHECK((XGetPixel(cross, 30, 40) & 0xFFFFFFul) ==
              ((crossBg ^ tile_expect(tilePx, 30, 40, -3, 5)) & 0xFFFFFFul),
          "nonintersecting segment pixel did not apply XOR once");
    XDestroyImage(cross);

    /* Thin polyline crossings paint twice; adjacent segment endpoints once. */
    clear_drawable(display, dest, gc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, -3, 5);
    XSetLineAttributes(display, gc, 0, LineSolid, CapButt, JoinMiter);
    XSetFunction(display, gc, GXxor);
    XPoint crossingLine[] = {{12, 40}, {80, 40}, {40, 12}, {40, 80}};
    XDrawLines(display, dest, gc, crossingLine, 4, CoordModeOrigin);
    XSetFunction(display, gc, GXcopy);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "crossing polyline readback");
    CHECK((XGetPixel(cross, 40, 40) & 0xFFFFFFul) == (crossBg & 0xFFFFFFul),
          "nonadjacent polyline crossing did not apply XOR twice");
    CHECK((XGetPixel(cross, 80, 40) & 0xFFFFFFul) ==
              ((crossBg ^ tile_expect(tilePx, 80, 40, -3, 5)) & 0xFFFFFFul),
          "adjacent polyline join did not apply XOR once");
    XDestroyImage(cross);

    /* Dash phase advances by major-axis pixels and continues through joins. */
    clear_drawable(display, dest, gc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, -3, 5);
    const char dashPattern[] = {2, 3};
    XSetDashes(display, gc, 1, dashPattern, 2);
    XSetLineAttributes(display, gc, 0, LineOnOffDash, CapButt, JoinMiter);
    XPoint dashLine[] = {{10, 10}, {13, 12}, {17, 12}};
    XDrawLines(display, dest, gc, dashLine, 3, CoordModeOrigin);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "dashed polyline readback");
    CHECK((XGetPixel(cross, 10, 10) & 0xFFFFFFul) ==
              (tile_expect(tilePx, 10, 10, -3, 5) & 0xFFFFFFul),
          "initial dash pixel missing");
    CHECK((XGetPixel(cross, 13, 12) & 0xFFFFFFul) == (crossBg & 0xFFFFFFul),
          "dash phase did not continue across join");
    CHECK((XGetPixel(cross, 14, 12) & 0xFFFFFFul) ==
              (tile_expect(tilePx, 14, 12, -3, 5) & 0xFFFFFFul),
          "dash phase did not resume after join");
    XDestroyImage(cross);

    /* An off-screen prefix must not change visible rasterization or dash
     * phase. These collinear segments differ by a multiple of the dash period
     * before reaching the drawable, but the first exceeds 16 million steps. */
    clear_drawable(display, dest, gc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    clear_drawable(display, ref, refGc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    XSetTile(display, refGc, tile);
    XSetFillStyle(display, gc, FillTiled);
    XSetFillStyle(display, refGc, FillTiled);
    XSetTSOrigin(display, gc, -3, 5);
    XSetTSOrigin(display, refGc, -3, 5);
    XSetDashes(display, gc, 1, dashPattern, 2);
    XSetDashes(display, refGc, 1, dashPattern, 2);
    XSetLineAttributes(display, gc, 0, LineOnOffDash, CapButt, JoinMiter);
    XSetLineAttributes(display, refGc, 0, LineOnOffDash, CapButt, JoinMiter);
    XDrawLine(display, dest, gc, -20000000, -10000001, 20000000, 9999999);
    XDrawLine(display, ref, refGc, -100, -51, 100, 49);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    XImage *shortLine = XGetImage(display, ref, 0, 0, STROKE_DEST, STROKE_DEST,
                                  AllPlanes, ZPixmap);
    CHECK(cross && shortLine, "long dashed line readback");
    for (int y = 0; y < STROKE_DEST; ++y)
        for (int x = 0; x < STROKE_DEST; ++x)
            CHECK(XGetPixel(cross, x, y) == XGetPixel(shortLine, x, y),
                  "off-screen prefix changed line pixels or dash phase");
    XDestroyImage(cross);
    XDestroyImage(shortLine);

    /* A tiled double dash uses the same tile for both halves. In X11 it is
     * therefore a continuous wide stroke, including the joins and caps. */
    clear_drawable(display, dest, gc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    clear_drawable(display, ref, refGc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetFillStyle(display, refGc, FillTiled);
    XSetFunction(display, gc, GXxor);
    XSetFunction(display, refGc, GXxor);
    XSetLineAttributes(display, gc, 9, LineDoubleDash, CapRound, JoinRound);
    XSetLineAttributes(display, refGc, 9, LineSolid, CapRound, JoinRound);
    XPoint wideLine[] = {{12, 12}, {60, 25}, {25, 65}, {80, 80}};
    XDrawLines(display, dest, gc, wideLine, 4, CoordModeOrigin);
    XDrawLines(display, ref, refGc, wideLine, 4, CoordModeOrigin);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    shortLine = XGetImage(display, ref, 0, 0, STROKE_DEST, STROKE_DEST,
                          AllPlanes, ZPixmap);
    CHECK(cross && shortLine, "tiled double dash readback");
    for (int y = 0; y < STROKE_DEST; ++y)
        for (int x = 0; x < STROKE_DEST; ++x)
            CHECK(XGetPixel(cross, x, y) == XGetPixel(shortLine, x, y),
                  "tiled double dash differs from continuous stroke");
    XDestroyImage(cross);
    XDestroyImage(shortLine);
    XSetFunction(display, gc, GXcopy);
    XSetFunction(display, refGc, GXcopy);

    /* A solid wide XOR line applies the plane mask to its entire coverage. */
    clear_drawable(display, dest, gc, 0xFF203040ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillSolid);
    XSetForeground(display, gc, 0xABCDEFul);
    XSetFunction(display, gc, GXxor);
    XSetPlaneMask(display, gc, 0x00FF00ul);
    XSetLineAttributes(display, gc, 9, LineSolid, CapButt, JoinMiter);
    XDrawLine(display, dest, gc, 10, 20, 30, 20);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "solid wide XOR readback");
    CHECK((XGetPixel(cross, 15, 16) & 0xFFFFFFul) == 0x20FD40ul,
          "wide XOR did not cover upper edge with plane mask");
    CHECK((XGetPixel(cross, 15, 24) & 0xFFFFFFul) == 0x20FD40ul,
          "wide XOR did not cover lower edge with plane mask");
    CHECK((XGetPixel(cross, 30, 20) & 0xFFFFFFul) == 0x203040ul,
          "butt cap included its far endpoint");
    XDestroyImage(cross);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);

    /* Wide segments are independent, while a polyline's overlapping coverage
     * is combined before applying XOR. */
    clear_drawable(display, dest, gc, 0xFF203040ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillSolid);
    XSetForeground(display, gc, 0xABCDEFul);
    XSetFunction(display, gc, GXxor);
    XSetPlaneMask(display, gc, 0x00FF00ul);
    XSetLineAttributes(display, gc, 9, LineSolid, CapButt, JoinMiter);
    XSegment wideSegments[] = {{10, 30, 80, 30}, {40, 10, 40, 80}};
    XDrawSegments(display, dest, gc, wideSegments, 2);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "wide segment XOR readback");
    CHECK((XGetPixel(cross, 40, 30) & 0xFFFFFFul) == 0x203040ul,
          "overlapping wide segments did not apply XOR twice");
    CHECK((XGetPixel(cross, 20, 27) & 0xFFFFFFul) == 0x20FD40ul,
          "wide segment raster operation missed covered pixels");
    XDestroyImage(cross);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);
    clear_drawable(display, dest, gc, 0xFF203040ul, STROKE_DEST, STROKE_DEST);
    XSetForeground(display, gc, 0xABCDEFul);
    XSetFunction(display, gc, GXxor);
    XSetPlaneMask(display, gc, 0x00FF00ul);
    XPoint wideCrossing[] = {{10, 30}, {80, 30}, {40, 10}, {40, 80}};
    XDrawLines(display, dest, gc, wideCrossing, 4, CoordModeOrigin);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "wide polyline XOR readback");
    CHECK((XGetPixel(cross, 40, 30) & 0xFFFFFFul) == 0x20FD40ul,
          "wide polyline crossing did not apply XOR once");
    XDestroyImage(cross);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);

    /* Width one is a wide X11 stroke: a butt cap excludes its far endpoint. */
    clear_drawable(display, dest, gc, 0xFF203040ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillSolid);
    XSetForeground(display, gc, 0xABCDEFul);
    XSetFunction(display, gc, GXxor);
    XSetPlaneMask(display, gc, 0x00FF00ul);
    XSetLineAttributes(display, gc, 1, LineSolid, CapButt, JoinMiter);
    XDrawLine(display, dest, gc, 10, 20, 30, 20);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "width-one line readback");
    CHECK((XGetPixel(cross, 29, 20) & 0xFFFFFFul) == 0x20FD40ul,
          "width-one line did not cover the last interior pixel");
    CHECK((XGetPixel(cross, 30, 20) & 0xFFFFFFul) == 0x203040ul,
          "width-one butt cap included its far endpoint");
    XDestroyImage(cross);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);

    /* Wide rectangle outlines must retain their width under masked XOR. */
    clear_drawable(display, dest, gc, 0xFF203040ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillSolid);
    XSetForeground(display, gc, 0xABCDEFul);
    XSetFunction(display, gc, GXxor);
    XSetPlaneMask(display, gc, 0x00FF00ul);
    XSetLineAttributes(display, gc, 9, LineSolid, CapButt, JoinMiter);
    XDrawRectangle(display, dest, gc, 10, 10, 40, 30);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "wide rectangle XOR readback");
    CHECK((XGetPixel(cross, 20, 7) & 0xFFFFFFul) == 0x20FD40ul,
          "wide rectangle did not cover its outer stroke");
    CHECK((XGetPixel(cross, 10, 10) & 0xFFFFFFul) == 0x20FD40ul,
          "wide rectangle corner did not apply XOR once");
    CHECK((XGetPixel(cross, 30, 25) & 0xFFFFFFul) == 0x203040ul,
          "wide rectangle filled its interior");
    XDestroyImage(cross);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);
    clear_drawable(display, dest, gc, 0xFF203040ul, STROKE_DEST, STROKE_DEST);
    XSetForeground(display, gc, 0xABCDEFul);
    XSetFunction(display, gc, GXxor);
    XSetPlaneMask(display, gc, 0x00FF00ul);
    XSetLineAttributes(display, gc, 5, LineSolid, CapButt, JoinMiter);
    XDrawRectangle(display, dest, gc, 10, 10, 3, 12);
    cross = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                      ZPixmap);
    CHECK(cross != NULL, "narrow wide rectangle readback");
    CHECK((XGetPixel(cross, 11, 16) & 0xFFFFFFul) == 0x203040ul,
          "overlapping rectangle sides did not apply XOR twice");
    CHECK((XGetPixel(cross, 9, 16) & 0xFFFFFFul) == 0x20FD40ul,
          "rectangle side did not apply XOR once");
    XDestroyImage(cross);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);

    /* Repeated solid chord fills with XOR must restore the original pixels. */
    clear_drawable(display, dest, gc, 0xFF203040ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillSolid);
    XSetForeground(display, gc, 0xABCDEFul);
    XSetFunction(display, gc, GXxor);
    XSetPlaneMask(display, gc, 0x00FF00ul);
    XSetArcMode(display, gc, ArcChord);
    XFillArc(display, dest, gc, 10, 10, 50, 40, 10 * 64, 0);
    /* X11's scan conversion leaves one-pixel-wide odd-height arcs empty. */
    XFillArc(display, dest, gc, 10, 10, 1, 21, 0, 360 * 64);
    XImage *emptyArc = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST,
                                 AllPlanes, ZPixmap);
    CHECK(emptyArc != NULL, "empty arc readback");
    for (int y = 0; y < STROKE_DEST; ++y)
        for (int x = 0; x < STROKE_DEST; ++x)
            CHECK((XGetPixel(emptyArc, x, y) & 0xFFFFFFul) == 0x203040ul,
                  "empty arc painted pixels");
    XDestroyImage(emptyArc);
    XFillArc(display, dest, gc, 10, 10, 50, 40, 10 * 64, 210 * 64);
    XImage *arcOnce = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST,
                                AllPlanes, ZPixmap);
    CHECK(arcOnce != NULL, "solid XOR arc first readback");
    int arcChanged = 0;
    for (int y = 0; y < STROKE_DEST; ++y)
        for (int x = 0; x < STROKE_DEST; ++x)
            if ((XGetPixel(arcOnce, x, y) & 0xFFFFFFul) != 0x203040ul)
                ++arcChanged;
    CHECK(arcChanged > 0, "solid XOR arc did not paint");
    XDestroyImage(arcOnce);
    XFillArc(display, dest, gc, 10, 10, 50, 40, 10 * 64, 210 * 64);
    arcOnce = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST,
                        AllPlanes, ZPixmap);
    CHECK(arcOnce != NULL, "solid XOR arc second readback");
    for (int y = 0; y < STROKE_DEST; ++y)
        for (int x = 0; x < STROKE_DEST; ++x)
            CHECK((XGetPixel(arcOnce, x, y) & 0xFFFFFFul) == 0x203040ul,
                  "solid XOR arc did not restore background");
    XDestroyImage(arcOnce);
    XSetFunction(display, gc, GXcopy);
    XSetPlaneMask(display, gc, AllPlanes);
    XSetArcMode(display, gc, ArcPieSlice);

    /* Xvfb reference: identical arcs in one request cancel under GXxor. */
    clear_drawable(display, dest, gc, 0xFF000000ul, STROKE_DEST, STROKE_DEST);
    XSetFillStyle(display, gc, FillTiled);
    XSetLineAttributes(display, gc, 0, LineSolid, CapButt, JoinMiter);
    XSetFunction(display, gc, GXxor);
    XArc duplicateArcs[] = {{20, 20, 40, 40, 0, 360 * 64},
                            {20, 20, 40, 40, 0, 360 * 64}};
    XDrawArcs(display, dest, gc, duplicateArcs, 2);
    XSetFunction(display, gc, GXcopy);
    XImage *arcs = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST,
                             AllPlanes, ZPixmap);
    CHECK(arcs != NULL, "duplicate arcs readback");
    for (int y = 0; y < STROKE_DEST; ++y)
        for (int x = 0; x < STROKE_DEST; ++x)
            CHECK(
                (XGetPixel(arcs, x, y) & 0xFFFFFFul) == (crossBg & 0xFFFFFFul),
                "duplicate arcs did not apply XOR twice");
    XDestroyImage(arcs);

    /* Exact thin geometry: a horizontal and a 45 degree line paint exactly
     * their pixels (endpoints included), and a shallow line paints one pixel
     * per column.
     */
    unsigned long black = 0xFF000000ul;
    clear_drawable(display, dest, gc, black, STROKE_DEST, STROKE_DEST);
    XImage *bgImg = XGetImage(display, dest, 0, 0, 1, 1, AllPlanes, ZPixmap);
    CHECK(bgImg != NULL, "thin geometry bg readback");
    unsigned long bg = XGetPixel(bgImg, 0, 0);
    XDestroyImage(bgImg);
    XSetFillStyle(display, gc, FillTiled);
    XSetTSOrigin(display, gc, 1, 2);
    XSetLineAttributes(display, gc, 0, LineSolid, CapButt, JoinMiter);
    XDrawLine(display, dest, gc, 10, 20, 40, 20);
    XDrawLine(display, dest, gc, 50, 5, 80, 35);
    XDrawLine(display, dest, gc, 10, 60, 90, 70);
    XImage *img = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST,
                            AllPlanes, ZPixmap);
    CHECK(img != NULL, "thin geometry readback");
    int hLine = 0, dLine = 0, shallow = 0, other = 0;
    int perColumn[STROKE_DEST] = {0};
    for (int y = 0; y < STROKE_DEST; y++)
        for (int x = 0; x < STROKE_DEST; x++) {
            if (XGetPixel(img, x, y) == bg)
                continue;
            CHECK(XGetPixel(img, x, y) == tile_expect(tilePx, x, y, 1, 2),
                  "thin tiled line pixel is not the phased tile color");
            if (y == 20 && x >= 10 && x <= 40)
                hLine++;
            else if (x >= 50 && x <= 80 && y - 5 == x - 50)
                dLine++;
            else if (x >= 10 && x <= 90 && y >= 60 && y <= 70) {
                shallow++;
                perColumn[x]++;
            } else
                other++;
        }
    XDestroyImage(img);
    CHECK(hLine == 31, "thin horizontal tiled line has wrong length");
    CHECK(dLine == 31, "thin diagonal tiled line has wrong length");
    CHECK(shallow == 81 && other == 0, "thin shallow tiled line coverage");
    for (int x = 10; x <= 90; x++)
        CHECK(perColumn[x] == 1, "shallow tiled line is not 1 pixel/column");

    /* A tiled XDrawLine under a depth-mismatched tile raises BadMatch and
     * draws nothing, as the fills do.
     */
    Pixmap bitmap = XCreatePixmap(display, root, 2, 2, 1);
    CHECK(bitmap != None, "depth-1 stroke tile");
    GC badGc = XCreateGC(display, dest, 0, NULL);
    XSetTile(display, badGc, bitmap);
    XSetFillStyle(display, badGc, FillTiled);
    clear_drawable(display, dest, gc, black, STROKE_DEST, STROKE_DEST);
    int (*oldHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(tile_error_handler);
    tileErrorCount = 0;
    XSetLineAttributes(display, badGc, 3, LineSolid, CapButt, JoinMiter);
    XDrawLine(display, dest, badGc, 5, 5, 60, 40);
    XDrawArc(display, dest, badGc, 5, 5, 40, 40, 0, 360 * 64);
    XSync(display, False);
    XSetErrorHandler(oldHandler);
    CHECK(tileErrorCount == 2 && tileErrorCode == BadMatch,
          "mismatched tile depth did not raise BadMatch for strokes");
    img = XGetImage(display, dest, 0, 0, STROKE_DEST, STROKE_DEST, AllPlanes,
                    ZPixmap);
    CHECK(img != NULL, "BadMatch stroke readback");
    for (int y = 0; y < STROKE_DEST; y++)
        for (int x = 0; x < STROKE_DEST; x++)
            CHECK(XGetPixel(img, x, y) == bg, "BadMatch stroke still drew");
    XDestroyImage(img);
    XFreeGC(display, badGc);
    XFreePixmap(display, bitmap);

    /* A window renderer takes the same tiled strokes. */
    Window win = XCreateSimpleWindow(display, root, 0, 0, 80, 60, 0, 0, black);
    CHECK(win != None, "stroke window");
    XMapWindow(display, win);
    XSync(display, False);
    GC wgc = XCreateGC(display, win, 0, NULL);
    XSetTile(display, wgc, tile);
    XSetFillStyle(display, wgc, FillTiled);
    XSetTSOrigin(display, wgc, 2, 1);
    XSetLineAttributes(display, wgc, 5, LineSolid, CapButt, JoinMiter);
    XSetFunction(display, wgc, GXcopy);
    XDrawLine(display, win, wgc, 10, 30, 70, 30);
    img = XGetImage(display, win, 0, 0, 80, 60, AllPlanes, ZPixmap);
    CHECK(img != NULL, "window stroke readback");
    for (int x = 10; x < 70; x++)
        for (int y = 28; y <= 32; y++)
            CHECK(XGetPixel(img, x, y) == tile_expect(tilePx, x, y, 2, 1),
                  "tiled wide line in a window is not the phased tile");
    CHECK(XGetPixel(img, 40, 27) == XGetPixel(img, 40, 40) &&
              XGetPixel(img, 40, 33) == XGetPixel(img, 40, 40) &&
              XGetPixel(img, 40, 32) != XGetPixel(img, 40, 40),
          "window tiled line has the wrong thickness");
    XDestroyImage(img);
    XFreeGC(display, wgc);
    XDestroyWindow(display, win);

    XFreeGC(display, tileGc);
    XFreeGC(display, refGc);
    XFreeGC(display, gc);
    XFreePixmap(display, ref);
    XFreePixmap(display, dest);
    XFreePixmap(display, tile);
    return 1;
}


static int test_drawables_and_gcs(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Pixmap pixmap =
        XCreatePixmap(display, root, 32, 32, DefaultDepth(display, 0));
    CHECK(pixmap != None, "drawables pixmap creation failed");
    GC gc = XCreateGC(display, pixmap, 0, NULL);
    CHECK(gc, "drawables GC creation failed");

    CHECK(XSetForeground(display, gc, 0xFF000000), "set black failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 32, 32),
          "clear drawable failed");

    XPoint triangle[] = {{2, 2}, {14, 2}, {2, 14}};
    CHECK(XSetForeground(display, gc, 0xFFFF0000), "set red failed");
    CHECK(
        XFillPolygon(display, pixmap, gc, triangle, 3, Convex, CoordModeOrigin),
        "XFillPolygon convex triangle failed");

    XPoint previousTriangle[] = {{18, 2}, {12, 0}, {-12, 12}};
    CHECK(XSetForeground(display, gc, 0xFF0000FF), "set blue failed");
    CHECK(XFillPolygon(display, pixmap, gc, previousTriangle, 3, Convex,
                       CoordModePrevious),
          "XFillPolygon CoordModePrevious failed");

    XPoint bowtie[] = {{4, 18}, {14, 30}, {14, 18}, {4, 30}};
    CHECK(XSetFillRule(display, gc, EvenOddRule), "set even-odd failed");
    CHECK(XSetForeground(display, gc, 0xFFFFFF00), "set yellow failed");
    CHECK(
        XFillPolygon(display, pixmap, gc, bowtie, 4, Complex, CoordModeOrigin),
        "XFillPolygon bowtie failed");

    XRectangle clip = {.x = 24, .y = 24, .width = 4, .height = 4};
    CHECK(XSetClipRectangles(display, gc, 0, 0, &clip, 1, Unsorted),
          "set polygon clip failed");
    XPoint clippedPoly[] = {{22, 22}, {31, 22}, {31, 31}, {22, 31}};
    CHECK(XSetForeground(display, gc, 0xFF00FF00), "set green failed");
    CHECK(XFillPolygon(display, pixmap, gc, clippedPoly, 4, Convex,
                       CoordModeOrigin),
          "XFillPolygon clipped square failed");
    CHECK(XSetClipMask(display, gc, None), "clear polygon clip failed");

    XArc fillArcs[] = {
        {
            .x = 18,
            .y = 18,
            .width = 8,
            .height = 8,
            .angle1 = 0,
            .angle2 = 360 * 64,
        },
        {
            .x = 24,
            .y = 2,
            .width = 6,
            .height = 6,
            .angle1 = 0,
            .angle2 = 360 * 64,
        },
    };
    CHECK(XSetForeground(display, gc, 0xFFFF00FF), "set magenta failed");
    CHECK(XFillArcs(display, pixmap, gc, fillArcs, 2), "XFillArcs failed");
    XArc drawArcs[] = {
        {
            .x = 2,
            .y = 22,
            .width = 8,
            .height = 8,
            .angle1 = 0,
            .angle2 = 90 * 64,
        },
        {
            .x = 16,
            .y = 2,
            .width = 8,
            .height = 8,
            .angle1 = 0,
            .angle2 = 90 * 64,
        },
    };
    CHECK(XSetForeground(display, gc, 0xFFFFFFFF), "set white failed");
    CHECK(XDrawArcs(display, pixmap, gc, drawArcs, 2), "XDrawArcs failed");

    CHECK(XSetForeground(display, gc, 0xFF112233), "set base failed");
    CHECK(XSetFunction(display, gc, GXcopy), "set GXcopy failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 3, 3),
          "raster base fill failed");
    CHECK(XSetForeground(display, gc, 0xFF010203), "set xor source failed");
    CHECK(XSetFunction(display, gc, GXxor), "set GXxor failed");
    CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 1, 1),
          "GXxor fill rectangle failed");
    CHECK(XDrawPoint(display, pixmap, gc, 1, 0), "GXxor draw point failed");
    CHECK(XDrawLine(display, pixmap, gc, 0, 1, 2, 1), "GXxor draw line failed");
    CHECK(XSetFunction(display, gc, GXnoop), "set GXnoop failed");
    CHECK(XSetForeground(display, gc, 0xFFFFFFFF), "set noop source failed");
    CHECK(XFillRectangle(display, pixmap, gc, 2, 2, 1, 1),
          "GXnoop fill rectangle failed");
    CHECK(XSetFunction(display, gc, GXcopy), "set mask base copy failed");
    CHECK(XSetForeground(display, gc, 0xFF112233), "set mask base failed");
    CHECK(XFillRectangle(display, pixmap, gc, 3, 0, 1, 1),
          "plane-mask base fill failed");
    CHECK(XSetPlaneMask(display, gc, 0x000000FF), "set plane mask failed");
    CHECK(XSetForeground(display, gc, 0xFF010203),
          "set mask xor source failed");
    CHECK(XSetFunction(display, gc, GXxor), "set masked GXxor failed");
    CHECK(XFillRectangle(display, pixmap, gc, 3, 0, 1, 1),
          "plane-masked GXxor fill rectangle failed");
    CHECK(XSetPlaneMask(display, gc, 0xFFFFFFFF), "reset plane mask failed");
    CHECK(XSetFunction(display, gc, GXcopy), "reset GXcopy failed");
    XPoint alphaPoly[] = {{4, 0}, {8, 0}, {4, 4}};
    CHECK(XSetForeground(display, gc, 0x80112233), "set alpha polygon failed");
    CHECK(XFillPolygon(display, pixmap, gc, alphaPoly, 3, Convex,
                       CoordModeOrigin),
          "alpha XFillPolygon failed");
    CHECK(XSetForeground(display, gc, 0x80667788), "set alpha arc failed");
    CHECK(XFillArc(display, pixmap, gc, 10, 0, 6, 6, 0, 360 * 64),
          "alpha XFillArc failed");

    SDL_Renderer *renderer = NULL;
    GET_RENDERER(pixmap, renderer);
    SDL_Surface *surface = getRenderSurface(renderer);
    CHECK(surface, "getRenderSurface for drawables failed");
    int bowtieYellowPixels = 0;
    for (int by = 18; by < 31; by++) {
        for (int bx = 4; bx < 15; bx++) {
            if (pixel_is_rgb(surface, bx, by, 255, 255, 0))
                bowtieYellowPixels++;
        }
    }
    CHECK(pixel_is_rgb(surface, 4, 4, 255, 0, 0),
          "convex triangle did not fill expected pixel");
    CHECK(pixel_is_rgb(surface, 22, 4, 0, 0, 255),
          "CoordModePrevious polygon did not fill expected pixel");
    CHECK(bowtieYellowPixels > 0, "even-odd bowtie produced no filled pixels");
    CHECK(pixel_is_rgb(surface, 25, 25, 0, 255, 0),
          "clipped polygon did not fill inside clip");
    CHECK(pixel_is_rgb(surface, 28, 28, 0, 0, 0),
          "clipped polygon wrote outside clip");
    CHECK(pixel_is_rgb(surface, 22, 22, 255, 0, 255),
          "first XFillArcs arc did not land");
    CHECK(pixel_is_rgb(surface, 27, 5, 255, 0, 255),
          "second XFillArcs arc did not land");
    CHECK(pixel_is_rgb(surface, 10, 26, 255, 255, 255),
          "first XDrawArcs arc did not land");
    CHECK(pixel_is_rgb(surface, 24, 6, 255, 255, 255),
          "second XDrawArcs arc did not land");
    CHECK(pixel_is_rgb(surface, 0, 0, 0x10, 0x20, 0x30),
          "GXxor fill rectangle produced wrong pixel");
    CHECK(pixel_is_rgb(surface, 1, 0, 0x10, 0x20, 0x30),
          "GXxor draw point produced wrong pixel");
    CHECK(pixel_is_rgb(surface, 2, 1, 0x10, 0x20, 0x30),
          "GXxor draw line produced wrong pixel");
    CHECK(pixel_is_rgba(surface, 0, 0, 0x10, 0x20, 0x30, 255),
          "GXxor fill rectangle did not preserve alpha");
    CHECK(pixel_is_rgba(surface, 1, 0, 0x10, 0x20, 0x30, 255),
          "GXxor draw point did not preserve alpha");
    CHECK(pixel_is_rgb(surface, 2, 2, 0x11, 0x22, 0x33),
          "GXnoop changed the destination pixel");
    CHECK(pixel_is_rgba(surface, 3, 0, 0x11, 0x22, 0x30, 255),
          "GXxor ignored the GC plane mask");
    /* Depth 24 has no alpha planes: the top byte of the pixel is ignored. */
    CHECK(pixel_is_rgba(surface, 5, 1, 0x11, 0x22, 0x33, 255),
          "GXcopy polygon fill blended instead of replacing");
    CHECK(pixel_is_rgba(surface, 13, 3, 0x66, 0x77, 0x88, 255),
          "GXcopy arc fill blended instead of replacing");
    SDL_FreeSurface(surface);

    Pixmap starPixmap =
        XCreatePixmap(display, root, 32, 32, DefaultDepth(display, 0));
    CHECK(starPixmap != None, "star pixmap creation failed");
    GC starGc = XCreateGC(display, starPixmap, 0, NULL);
    CHECK(starGc, "star GC creation failed");
    CHECK(XSetForeground(display, starGc, 0xFF0000FF),
          "star background blue failed");
    CHECK(XFillRectangle(display, starPixmap, starGc, 0, 0, 32, 32),
          "star background fill failed");
    CHECK(XSetFillRule(display, starGc, EvenOddRule),
          "star even-odd setup failed");
    CHECK(XSetForeground(display, starGc, 0xFFFFFFFF),
          "star foreground white failed");
    XPoint star[] = {{16, 4},  {19, 12}, {28, 12}, {21, 17}, {24, 28},
                     {16, 22}, {8, 28},  {11, 17}, {4, 12},  {13, 12}};
    CHECK(XFillPolygon(display, starPixmap, starGc, star, 10, Nonconvex,
                       CoordModeOrigin),
          "nonconvex star fill failed");
    SDL_Renderer *starRenderer = NULL;
    GET_RENDERER(starPixmap, starRenderer);
    SDL_Surface *starSurface = getRenderSurface(starRenderer);
    CHECK(starSurface, "star surface readback failed");
    CHECK(pixel_is_rgb(starSurface, 16, 8, 255, 255, 255),
          "nonconvex star missed top arm");
    CHECK(pixel_is_rgb(starSurface, 16, 16, 255, 255, 255),
          "nonconvex star missed center");
    CHECK(pixel_is_rgb(starSurface, 5, 5, 0, 0, 255),
          "nonconvex star overfilled upper-left bounding box");
    CHECK(pixel_is_rgb(starSurface, 27, 5, 0, 0, 255),
          "nonconvex star overfilled upper-right bounding box");
    SDL_FreeSurface(starSurface);
    XFreeGC(display, starGc);
    XFreePixmap(display, starPixmap);

    Window clipTop =
        XCreateSimpleWindow(display, root, 120, 40, 24, 24, 0, 0, 0);
    CHECK(clipTop != None, "child clip top-level creation failed");
    Window clipChild =
        XCreateSimpleWindow(display, clipTop, 8, 8, 8, 8, 0, 0, 0);
    CHECK(clipChild != None, "child clip window creation failed");
    CHECK(XMapWindow(display, clipChild), "child clip child map failed");
    CHECK(XMapWindow(display, clipTop), "child clip top-level map failed");
    GC childClipGc = XCreateGC(display, clipChild, 0, NULL);
    CHECK(childClipGc != NULL, "child clip GC creation failed");
    CHECK(XSetForeground(display, childClipGc, 0xFF000000),
          "child clip black failed");
    CHECK(XFillRectangle(display, clipTop, childClipGc, 0, 0, 24, 24),
          "child clip top clear failed");
    XRectangle childClip = {.x = 0, .y = 0, .width = 4, .height = 4};
    CHECK(
        XSetClipRectangles(display, childClipGc, 0, 0, &childClip, 1, Unsorted),
        "child clip rect setup failed");
    CHECK(XSetForeground(display, childClipGc, 0xFFFF0000),
          "child clip red failed");
    CHECK(XFillRectangle(display, clipChild, childClipGc, 0, 0, 8, 8),
          "child clipped fill failed");
    XSetClipMask(display, childClipGc, None);
    SDL_Renderer *clipTopRenderer = NULL;
    GET_RENDERER(clipTop, clipTopRenderer);
    SDL_Surface *clipTopSurface = getRenderSurface(clipTopRenderer);
    CHECK(clipTopSurface != NULL, "child clip surface readback failed");
    CHECK(pixel_is_rgb(clipTopSurface, 8, 8, 255, 0, 0),
          "child clip missed drawable-local inside pixel");
    CHECK(pixel_is_rgb(clipTopSurface, 12, 8, 0, 0, 0),
          "child clip allowed outside pixel");
    SDL_FreeSurface(clipTopSurface);

    CHECK(XSetClipMask(display, childClipGc, None),
          "child copy clip reset failed");
    CHECK(XSetForeground(display, childClipGc, 0xFF000000),
          "child copy black failed");
    CHECK(XFillRectangle(display, clipTop, childClipGc, 0, 0, 24, 24),
          "child copy top reset failed");
    CHECK(XMoveResizeWindow(display, clipChild, 5, 5, 8, 8),
          "child copy geometry reset failed");
    CHECK(XSetForeground(display, childClipGc, 0xFFFF0000),
          "child copy red failed");
    CHECK(XFillRectangle(display, clipChild, childClipGc, 0, 0, 8, 4),
          "child copy top fill failed");
    CHECK(XSetForeground(display, childClipGc, 0xFF00FF00),
          "child copy green failed");
    CHECK(XFillRectangle(display, clipChild, childClipGc, 0, 4, 8, 4),
          "child copy bottom fill failed");
    CHECK(
        XCopyArea(display, clipChild, clipChild, childClipGc, 0, 4, 8, 4, 0, 0),
        "child same-window XCopyArea failed");
    GET_RENDERER(clipTop, clipTopRenderer);
    clipTopSurface = getRenderSurface(clipTopRenderer);
    CHECK(clipTopSurface != NULL, "child copy surface readback failed");
    CHECK(pixel_is_rgb(clipTopSurface, 5, 5, 0, 255, 0),
          "child same-window XCopyArea read from wrong coordinates");
    SDL_FreeSurface(clipTopSurface);

    CHECK(XSetClipMask(display, childClipGc, None),
          "child move clear clip reset failed");
    CHECK(XSetForeground(display, childClipGc, 0xFF000000),
          "child move clear black failed");
    CHECK(XFillRectangle(display, clipTop, childClipGc, 0, 0, 24, 24),
          "child move clear top reset failed");
    CHECK(XSetForeground(display, childClipGc, 0xFFFF0000),
          "child move clear red failed");
    CHECK(XFillRectangle(display, clipChild, childClipGc, 0, 0, 8, 8),
          "child move clear initial child fill failed");
    CHECK(XMoveWindow(display, clipChild, 12, 12),
          "child move clear move failed");
    GET_RENDERER(clipTop, clipTopRenderer);
    clipTopSurface = getRenderSurface(clipTopRenderer);
    CHECK(clipTopSurface != NULL, "child move clear surface readback failed");
    CHECK(pixel_is_rgb(clipTopSurface, 8, 8, 0, 0, 0),
          "moving child left stale pixels in old parent area");
    SDL_FreeSurface(clipTopSurface);

    CHECK(XSetForeground(display, childClipGc, 0xFF000000),
          "child resize gravity black failed");
    CHECK(XFillRectangle(display, clipTop, childClipGc, 0, 0, 24, 24),
          "child resize gravity top reset failed");
    CHECK(XMoveResizeWindow(display, clipChild, 4, 4, 8, 8),
          "child resize gravity reset failed");
    CHECK(XSetForeground(display, childClipGc, 0xFFFF0000),
          "child resize gravity red failed");
    CHECK(XFillRectangle(display, clipChild, childClipGc, 0, 0, 8, 8),
          "child resize gravity initial fill failed");
    CHECK(XResizeWindow(display, clipChild, 10, 10),
          "child resize gravity resize failed");
    GET_RENDERER(clipTop, clipTopRenderer);
    clipTopSurface = getRenderSurface(clipTopRenderer);
    CHECK(clipTopSurface != NULL,
          "child resize gravity surface readback failed");
    CHECK(pixel_is_rgb(clipTopSurface, 4, 4, 0, 0, 0),
          "ForgetGravity resize preserved stale child pixels");
    SDL_FreeSurface(clipTopSurface);
    XFreeGC(display, childClipGc);
    XDestroyWindow(display, clipTop);

    Pixmap pathArcPixmap =
        XCreatePixmap(display, root, 40, 40, DefaultDepth(display, 0));
    CHECK(pathArcPixmap != None, "path arc pixmap creation failed");
    GC pathArcGc = XCreateGC(display, pathArcPixmap, 0, NULL);
    CHECK(pathArcGc, "path arc GC creation failed");
    CHECK(XSetForeground(display, pathArcGc, 0xFF000000),
          "path arc black failed");
    CHECK(XFillRectangle(display, pathArcPixmap, pathArcGc, 0, 0, 40, 40),
          "path arc clear failed");
    CHECK(XSetForeground(display, pathArcGc, 0xFF00FFFF),
          "path arc cyan failed");
    CHECK(
        XFillArc(display, pathArcPixmap, pathArcGc, 8, 8, 24, 24, 0, 360 * 64),
        "large path XFillArc failed");
    CHECK(XSetForeground(display, pathArcGc, 0xFFFFFFFF),
          "path arc white failed");
    CHECK(XDrawArc(display, pathArcPixmap, pathArcGc, 2, 2, 24, 24, 0, 90 * 64),
          "large path XDrawArc failed");
    XArc overlappingArcs[] = {
        {
            .x = 4,
            .y = 16,
            .width = 20,
            .height = 20,
            .angle1 = 0,
            .angle2 = 360 * 64,
        },
        {
            .x = 14,
            .y = 16,
            .width = 20,
            .height = 20,
            .angle1 = 0,
            .angle2 = 360 * 64,
        },
    };
    CHECK(XSetForeground(display, pathArcGc, 0xFFFFAA00),
          "path arc orange failed");
    CHECK(XFillArcs(display, pathArcPixmap, pathArcGc, overlappingArcs, 2),
          "overlapping path XFillArcs failed");
    GET_RENDERER(pathArcPixmap, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface, "getRenderSurface for path arcs failed");
    CHECK(pixel_is_rgb(surface, 20, 12, 0, 255, 255),
          "path XFillArc did not fill center");
    CHECK(pixel_is_rgb(surface, 26, 14, 255, 255, 255),
          "path XDrawArc did not draw expected point");
    CHECK(pixel_is_rgb(surface, 19, 26, 255, 170, 0),
          "overlapping XFillArcs canceled the overlap");
    SDL_FreeSurface(surface);
    XFreeGC(display, pathArcGc);
    XFreePixmap(display, pathArcPixmap);

    Pixmap widePixmap =
        XCreatePixmap(display, root, 48, 48, DefaultDepth(display, 0));
    CHECK(widePixmap != None, "wide stroke pixmap creation failed");
    GC wideGc = XCreateGC(display, widePixmap, 0, NULL);
    CHECK(wideGc, "wide stroke GC creation failed");
    CHECK(XSetForeground(display, wideGc, 0xFF000000), "wide black failed");
    CHECK(XFillRectangle(display, widePixmap, wideGc, 0, 0, 48, 48),
          "wide clear failed");
    CHECK(XSetForeground(display, wideGc, 0xFFFF0000), "wide red failed");
    CHECK(XSetLineAttributes(display, wideGc, 6, LineSolid, CapButt, JoinMiter),
          "wide line attributes failed");
    CHECK(XDrawLine(display, widePixmap, wideGc, 4, 8, 28, 8),
          "wide XDrawLine failed");
    CHECK(XSetForeground(display, wideGc, 0xFF00FF00), "wide green failed");
    CHECK(
        XSetLineAttributes(display, wideGc, 6, LineSolid, CapRound, JoinRound),
        "round line attributes failed");
    XPoint widePoints[] = {{8, 20}, {20, 32}, {32, 20}};
    CHECK(
        XDrawLines(display, widePixmap, wideGc, widePoints, 3, CoordModeOrigin),
        "wide XDrawLines failed");
    CHECK(XSetForeground(display, wideGc, 0xFF0000FF), "wide blue failed");
    CHECK(XSetLineAttributes(display, wideGc, 6, LineSolid, CapProjecting,
                             JoinBevel),
          "projecting line attributes failed");
    CHECK(XDrawRectangle(display, widePixmap, wideGc, 34, 4, 8, 8),
          "wide XDrawRectangle failed");
    CHECK(XSetForeground(display, wideGc, 0xFFFFFF00), "wide yellow failed");
    CHECK(
        XSetLineAttributes(display, wideGc, 6, LineSolid, CapRound, JoinRound),
        "zero-length round attributes failed");
    CHECK(XDrawLine(display, widePixmap, wideGc, 8, 40, 8, 40),
          "zero-length round XDrawLine failed");
    CHECK(XSetForeground(display, wideGc, 0xFFFF00FF), "wide magenta failed");
    CHECK(XSetLineAttributes(display, wideGc, 6, LineSolid, CapProjecting,
                             JoinBevel),
          "zero-length projecting attributes failed");
    XSegment zeroSegment = {28, 40, 28, 40};
    CHECK(XDrawSegments(display, widePixmap, wideGc, &zeroSegment, 1),
          "zero-length projecting XDrawSegments failed");
    char zeroDash[] = {4, 4};
    CHECK(XSetDashes(display, wideGc, 0, zeroDash, 2),
          "zero-length dash setup failed");
    CHECK(XSetForeground(display, wideGc, 0xFF00FFFF), "wide cyan failed");
    CHECK(XSetLineAttributes(display, wideGc, 6, LineOnOffDash, CapRound,
                             JoinRound),
          "zero-length dashed round attributes failed");
    CHECK(XDrawLine(display, widePixmap, wideGc, 40, 40, 40, 40),
          "zero-length dashed round XDrawLine failed");
    GET_RENDERER(widePixmap, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface, "getRenderSurface for wide strokes failed");
    CHECK(pixel_is_rgb(surface, 12, 8, 255, 0, 0),
          "wide butt line missed center");
    CHECK(pixel_is_rgb(surface, 12, 10, 255, 0, 0),
          "wide butt line missed half-width pixel");
    CHECK(pixel_is_rgb(surface, 20, 28, 0, 255, 0),
          "wide round join missed interior");
    CHECK(pixel_is_rgb(surface, 42, 8, 0, 0, 255),
          "wide rectangle missed right edge");
    CHECK(pixel_is_rgb(surface, 8, 40, 255, 255, 0),
          "zero-length round line was dropped");
    CHECK(pixel_is_rgb(surface, 28, 40, 255, 0, 255),
          "zero-length projecting segment was dropped");
    CHECK(pixel_is_rgb(surface, 40, 40, 0, 255, 255),
          "zero-length dashed round line was dropped");
    SDL_FreeSurface(surface);
    XFreeGC(display, wideGc);
    XFreePixmap(display, widePixmap);

    Pixmap dashPixmap =
        XCreatePixmap(display, root, 32, 20, DefaultDepth(display, 0));
    CHECK(dashPixmap != None, "dash pixmap creation failed");
    GC dashGc = XCreateGC(display, dashPixmap, 0, NULL);
    CHECK(dashGc, "dash GC creation failed");
    CHECK(XSetForeground(display, dashGc, 0xFF000000), "dash black failed");
    CHECK(XFillRectangle(display, dashPixmap, dashGc, 0, 0, 32, 20),
          "dash clear failed");
    char dashList[] = {4, 4};
    CHECK(XSetDashes(display, dashGc, 0, dashList, 2), "XSetDashes failed");
    CHECK(XSetForeground(display, dashGc, 0xFFFF0000), "dash red failed");
    CHECK(XSetLineAttributes(display, dashGc, 1, LineOnOffDash, CapButt,
                             JoinMiter),
          "on-off dash attributes failed");
    CHECK(XDrawLine(display, dashPixmap, dashGc, 2, 4, 24, 4),
          "LineOnOffDash draw failed");
    CHECK(XSetForeground(display, dashGc, 0xFF00FF00), "dash green failed");
    CHECK(XSetBackground(display, dashGc, 0xFF0000FF), "dash blue failed");
    CHECK(XSetLineAttributes(display, dashGc, 1, LineDoubleDash, CapButt,
                             JoinMiter),
          "double dash attributes failed");
    CHECK(XDrawLine(display, dashPixmap, dashGc, 2, 12, 24, 12),
          "LineDoubleDash draw failed");
    GET_RENDERER(dashPixmap, renderer);
    surface = getRenderSurface(renderer);
    CHECK(surface, "getRenderSurface for dashed strokes failed");
    CHECK(pixel_is_rgb(surface, 3, 4, 255, 0, 0),
          "LineOnOffDash missed on dash");
    CHECK(pixel_is_rgb(surface, 7, 4, 0, 0, 0), "LineOnOffDash drew off dash");
    CHECK(pixel_is_rgb(surface, 3, 12, 0, 255, 0),
          "LineDoubleDash missed foreground dash");
    CHECK(pixel_is_rgb(surface, 7, 12, 0, 0, 255),
          "LineDoubleDash missed background dash");
    SDL_FreeSurface(surface);
    XFreeGC(display, dashGc);
    XFreePixmap(display, dashPixmap);

    XFreeGC(display, gc);
    XFreePixmap(display, pixmap);
    return 1;
}

/* Regression coverage for the fixes that closed out the Drawables / Pixmaps /
 * GC review pass: small-arc ArcChord routing, batched point and rectangle
 * primitives, non-GXcopy line batches, and dashed small arcs.
 */
static int test_drawing_coverage(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));

    Pixmap arcPx =
        XCreatePixmap(display, root, 24, 12, DefaultDepth(display, 0));
    CHECK(arcPx != None, "arc-mode pixmap creation failed");
    GC arcGc = XCreateGC(display, arcPx, 0, NULL);
    CHECK(arcGc, "arc-mode GC creation failed");
    CHECK(XSetForeground(display, arcGc, 0xFF000000), "arc-mode black failed");
    CHECK(XFillRectangle(display, arcPx, arcGc, 0, 0, 24, 12),
          "arc-mode clear failed");
    CHECK(XSetForeground(display, arcGc, 0xFFFF0000), "arc-mode red failed");

    /* Width 10 stays under the legacy 16-pixel cutoff. Before the fix, the
     * small-arc fallback always rendered as ArcPieSlice and would have filled
     * the center pixel for both modes. After the fix the path accelerator
     * handles ArcChord regardless of size, so the center pixel stays unfilled
     * for chord but stays filled for pie.
     */
    CHECK(XSetArcMode(display, arcGc, ArcChord), "set ArcChord failed");
    CHECK(XFillArc(display, arcPx, arcGc, 0, 1, 10, 10, 0, 90 * 64),
          "small ArcChord fill failed");
    CHECK(XSetArcMode(display, arcGc, ArcPieSlice), "set ArcPieSlice failed");
    CHECK(XFillArc(display, arcPx, arcGc, 12, 1, 10, 10, 0, 90 * 64),
          "small ArcPieSlice fill failed");
    SDL_Renderer *arcRenderer;
    GET_RENDERER(arcPx, arcRenderer);
    SDL_Surface *arcSurface = getRenderSurface(arcRenderer);
    CHECK(arcSurface, "arc-mode getRenderSurface failed");

    /* Pixel (cx+2, cy-1) relative to each arc lies inside the pie wedge
     * triangle but on the center side of the chord, i.e. inside pie and outside
     * chord. Chord arc is at (0,1); pie arc is at (12,1).
     */
    CHECK(pixel_is_rgb(arcSurface, 7, 5, 0, 0, 0),
          "small ArcChord still filled the triangle (legacy pie fallback?)");
    CHECK(pixel_is_rgb(arcSurface, 19, 5, 255, 0, 0),
          "small ArcPieSlice failed to fill the wedge triangle");
    SDL_FreeSurface(arcSurface);
    XFreeGC(display, arcGc);
    XFreePixmap(display, arcPx);

    /* XDrawPoints / XDrawRectangles were previously WARN_UNIMPLEMENTED stubs in
     * missing.c. Exercise both batched forms and verify the pixels actually
     * land.
     */
    Pixmap batchPx =
        XCreatePixmap(display, root, 16, 16, DefaultDepth(display, 0));
    CHECK(batchPx != None, "batch pixmap creation failed");
    GC batchGc = XCreateGC(display, batchPx, 0, NULL);
    CHECK(batchGc, "batch GC creation failed");
    CHECK(XSetForeground(display, batchGc, 0xFF000000), "batch black failed");
    CHECK(XFillRectangle(display, batchPx, batchGc, 0, 0, 16, 16),
          "batch clear failed");
    CHECK(XSetForeground(display, batchGc, 0xFFFFFFFF), "batch white failed");
    XPoint originPts[] = {{1, 1}, {2, 2}, {3, 3}};
    CHECK(XDrawPoints(display, batchPx, batchGc, originPts, 3, CoordModeOrigin),
          "XDrawPoints CoordModeOrigin failed");
    XPoint prevPts[] = {{10, 1}, {1, 1}, {1, 1}};
    CHECK(XDrawPoints(display, batchPx, batchGc, prevPts, 3, CoordModePrevious),
          "XDrawPoints CoordModePrevious failed");
    CHECK(XSetForeground(display, batchGc, 0xFF0000FF), "batch blue failed");
    XRectangle rects[] = {{5, 8, 3, 3}, {10, 10, 4, 4}};
    CHECK(XDrawRectangles(display, batchPx, batchGc, rects, 2),
          "XDrawRectangles failed");
    SDL_Renderer *batchRenderer;
    GET_RENDERER(batchPx, batchRenderer);
    SDL_Surface *batchSurface = getRenderSurface(batchRenderer);
    CHECK(batchSurface, "batch getRenderSurface failed");
    CHECK(pixel_is_rgb(batchSurface, 1, 1, 255, 255, 255),
          "XDrawPoints origin point 0 missing");
    CHECK(pixel_is_rgb(batchSurface, 3, 3, 255, 255, 255),
          "XDrawPoints origin point 2 missing");
    CHECK(pixel_is_rgb(batchSurface, 10, 1, 255, 255, 255),
          "XDrawPoints previous start point missing");
    CHECK(pixel_is_rgb(batchSurface, 11, 2, 255, 255, 255),
          "XDrawPoints CoordModePrevious accumulation broke");
    CHECK(pixel_is_rgb(batchSurface, 12, 3, 255, 255, 255),
          "XDrawPoints CoordModePrevious second accumulation broke");

    /* XDrawRectangles per X11 spec outlines (w+1)x(h+1): rect {5,8,3,3} has
     * corners (5,8) and (8,11); rect {10,10,4,4} has corners (10,10) and
     * (14,14). The far corner check would fail under the old SDL w-by-h
     * behavior, which only reached (13,13).
     */
    CHECK(pixel_is_rgb(batchSurface, 5, 8, 0, 0, 255),
          "XDrawRectangles first rect missing top-left corner");
    CHECK(pixel_is_rgb(batchSurface, 8, 11, 0, 0, 255),
          "XDrawRectangles first rect missing bottom-right corner");
    CHECK(pixel_is_rgb(batchSurface, 14, 14, 0, 0, 255),
          "XDrawRectangles second rect missing X11-spec bottom-right corner");

    /* Interior must stay background to confirm the call outlined, not filled.
     */
    CHECK(pixel_is_rgb(batchSurface, 6, 9, 0, 0, 0),
          "XDrawRectangles filled instead of outlined");
    CHECK(pixel_is_rgb(batchSurface, 12, 12, 0, 0, 0),
          "XDrawRectangles filled second rect instead of outlining");
    SDL_FreeSurface(batchSurface);
    XFreeGC(display, batchGc);
    XFreePixmap(display, batchPx);

    /* Non-GXcopy XDrawSegments and XDrawLines: before the fix, batched line
     * primitives fell through to plain SDL blending and silently dropped the GC
     * function. With the software walker the XOR pattern applies to every span
     * pixel.
     */
    Pixmap xorPx =
        XCreatePixmap(display, root, 16, 16, DefaultDepth(display, 0));
    CHECK(xorPx != None, "xor pixmap creation failed");
    GC xorGc = XCreateGC(display, xorPx, 0, NULL);
    CHECK(xorGc, "xor GC creation failed");
    CHECK(XSetForeground(display, xorGc, 0xFF112233), "xor base failed");
    CHECK(XFillRectangle(display, xorPx, xorGc, 0, 0, 16, 16),
          "xor clear failed");
    CHECK(XSetForeground(display, xorGc, 0xFF010203), "xor source failed");
    CHECK(XSetFunction(display, xorGc, GXxor), "xor set GXxor failed");
    XSegment segments[] = {{0, 4, 5, 4}, {8, 4, 12, 4}};
    CHECK(XDrawSegments(display, xorPx, xorGc, segments, 2),
          "GXxor XDrawSegments failed");
    XPoint linePts[] = {{0, 8}, {5, 8}, {10, 8}};
    CHECK(XDrawLines(display, xorPx, xorGc, linePts, 3, CoordModeOrigin),
          "GXxor XDrawLines failed");
    SDL_Renderer *xorRenderer;
    GET_RENDERER(xorPx, xorRenderer);
    SDL_Surface *xorSurface = getRenderSurface(xorRenderer);
    CHECK(xorSurface, "xor getRenderSurface failed");
    /* 0x11^0x01=0x10, 0x22^0x02=0x20, 0x33^0x03=0x30. */
    CHECK(pixel_is_rgb(xorSurface, 0, 4, 0x10, 0x20, 0x30),
          "GXxor XDrawSegments left endpoint not XORed");
    CHECK(pixel_is_rgb(xorSurface, 12, 4, 0x10, 0x20, 0x30),
          "GXxor XDrawSegments right endpoint not XORed");
    /* Gap between the two segments stays at the base color. */
    CHECK(pixel_is_rgb(xorSurface, 6, 4, 0x11, 0x22, 0x33),
          "GXxor XDrawSegments filled the gap between disjoint segments");
    CHECK(pixel_is_rgb(xorSurface, 0, 8, 0x10, 0x20, 0x30),
          "GXxor XDrawLines start not XORed");
    CHECK(pixel_is_rgb(xorSurface, 5, 8, 0x10, 0x20, 0x30),
          "GXxor XDrawLines join was XORed twice");
    CHECK(pixel_is_rgb(xorSurface, 10, 8, 0x10, 0x20, 0x30),
          "GXxor XDrawLines end not XORed");
    SDL_FreeSurface(xorSurface);
    XFreeGC(display, xorGc);
    XFreePixmap(display, xorPx);

    Pixmap dashSegPx =
        XCreatePixmap(display, root, 16, 16, DefaultDepth(display, 0));
    CHECK(dashSegPx != None, "dash segment pixmap creation failed");
    GC dashSegGc = XCreateGC(display, dashSegPx, 0, NULL);
    CHECK(dashSegGc, "dash segment GC creation failed");
    CHECK(XSetForeground(display, dashSegGc, 0xFF000000),
          "dash segment black failed");
    CHECK(XFillRectangle(display, dashSegPx, dashSegGc, 0, 0, 16, 16),
          "dash segment clear failed");

    /* Pattern {2, 2} with length-8 segments gives a verifiable on/off/on/off
     * sequence. The off-dash pixels (3 and 7 along each segment) must be
     * background; pass a length where only an end-pixel check would pass
     * trivially even if dashes were ignored.
     */
    char dashSegmentsPattern[] = {2, 2};
    CHECK(XSetDashes(display, dashSegGc, 0, dashSegmentsPattern, 2),
          "dash segment XSetDashes failed");
    CHECK(XSetForeground(display, dashSegGc, 0xFFFFFFFF),
          "dash segment white failed");
    CHECK(XSetLineAttributes(display, dashSegGc, 1, LineOnOffDash, CapButt,
                             JoinMiter),
          "dash segment attributes failed");
    XSegment dashSegments[] = {{0, 12, 8, 12}, {0, 14, 8, 14}};
    CHECK(XDrawSegments(display, dashSegPx, dashSegGc, dashSegments, 2),
          "dashed XDrawSegments failed");
    SDL_Renderer *dashSegRenderer;
    GET_RENDERER(dashSegPx, dashSegRenderer);
    SDL_Surface *dashSegSurface = getRenderSurface(dashSegRenderer);
    CHECK(dashSegSurface, "dash segment getRenderSurface failed");
    CHECK(pixel_is_rgb(dashSegSurface, 0, 12, 255, 255, 255),
          "dashed XDrawSegments first segment did not start on");
    CHECK(pixel_is_rgb(dashSegSurface, 3, 12, 0, 0, 0),
          "dashed XDrawSegments off-gap pixel was drawn");
    CHECK(pixel_is_rgb(dashSegSurface, 4, 12, 255, 255, 255),
          "dashed XDrawSegments second on-dash missing");

    /* Segment 2 must restart the dash pattern: the same gap at the same
     * relative offset confirms the per-segment phase reset.
     */
    CHECK(pixel_is_rgb(dashSegSurface, 0, 14, 255, 255, 255),
          "dashed XDrawSegments did not reset dash phase");
    CHECK(pixel_is_rgb(dashSegSurface, 3, 14, 0, 0, 0),
          "dashed XDrawSegments reset broke off-dash on segment 2");
    SDL_FreeSurface(dashSegSurface);
    XFreeGC(display, dashSegGc);
    XFreePixmap(display, dashSegPx);

    /* Dashed small arcs: before shouldUsePathArc gated on lineStyle, a sub-16
     * arc with LineOnOffDash routed to the legacy point spray which ignores the
     * dash list entirely. Now the dashed arc must leave visible gaps. The test
     * compares against the same arc drawn solid and requires the dashed pixel
     * count to be strictly smaller.
     */
    Pixmap dashArcPx =
        XCreatePixmap(display, root, 32, 14, DefaultDepth(display, 0));
    CHECK(dashArcPx != None, "dash-arc pixmap creation failed");
    GC dashArcGc = XCreateGC(display, dashArcPx, 0, NULL);
    CHECK(dashArcGc, "dash-arc GC creation failed");
    CHECK(XSetForeground(display, dashArcGc, 0xFF000000),
          "dash-arc black failed");
    CHECK(XFillRectangle(display, dashArcPx, dashArcGc, 0, 0, 32, 14),
          "dash-arc clear failed");
    CHECK(XSetForeground(display, dashArcGc, 0xFFFFFFFF),
          "dash-arc white failed");
    CHECK(XDrawArc(display, dashArcPx, dashArcGc, 1, 1, 12, 12, 0, 360 * 64),
          "solid small XDrawArc failed");
    char dashPattern[] = {2, 2};
    CHECK(XSetDashes(display, dashArcGc, 0, dashPattern, 2),
          "dash-arc XSetDashes failed");
    CHECK(XSetLineAttributes(display, dashArcGc, 1, LineOnOffDash, CapButt,
                             JoinMiter),
          "dash-arc XSetLineAttributes failed");
    CHECK(XDrawArc(display, dashArcPx, dashArcGc, 17, 1, 12, 12, 0, 360 * 64),
          "dashed small XDrawArc failed");
    SDL_Renderer *dashArcRenderer;
    GET_RENDERER(dashArcPx, dashArcRenderer);
    SDL_Surface *dashArcSurface = getRenderSurface(dashArcRenderer);
    CHECK(dashArcSurface, "dash-arc getRenderSurface failed");
    int solidCount = 0;
    int dashedCount = 0;
    for (int yy = 0; yy < 14; yy++) {
        for (int xx = 0; xx < 16; xx++) {
            if (pixel_is_rgb(dashArcSurface, xx, yy, 255, 255, 255))
                solidCount++;
        }
        for (int xx = 16; xx < 32; xx++) {
            if (pixel_is_rgb(dashArcSurface, xx, yy, 255, 255, 255))
                dashedCount++;
        }
    }
    CHECK(solidCount > 0, "solid small XDrawArc rendered nothing");
    CHECK(dashedCount > 0, "dashed small XDrawArc rendered nothing");
    CHECK(dashedCount < solidCount,
          "dashed XDrawArc covered as many pixels as solid (legacy fallback?)");
    SDL_FreeSurface(dashArcSurface);
    XFreeGC(display, dashArcGc);
    XFreePixmap(display, dashArcPx);

    return 1;
}

/* GXxor must be self-inverse: drawing the same primitive twice through a GXxor
 * GC with the same foreground must restore the original pixels bit-for-bit.
 * xfig's rubber-band relies on this for the drag preview: each mouse-move
 * XOR-erases the previous frame and XOR-draws the new one. If the read / modify
 * / write round-trip through SDL is not bit-exact (e.g. because SDL_RenderCopy
 * of the staging texture goes through a shader pipeline with float conversion /
 * premultiplied alpha / sRGB), the second XOR fails to cancel and we leak a
 * trail of stale rubber-band outlines on screen.
 */
static int test_gxxor_self_inverse(Display *display)
{
    int screen = DefaultScreen(display);
    Window root = RootWindow(display, screen);
    enum { TEST_W = 48, TEST_H = 32 };
    Pixmap pm = XCreatePixmap(display, root, TEST_W, TEST_H,
                              (unsigned int) DefaultDepth(display, screen));
    CHECK(pm != None, "XCreatePixmap for GXxor test failed");

    /* Solid background fill so XGetImage returns a deterministic baseline. */
    GC fill = XCreateGC(display, pm, 0, NULL);
    XSetForeground(display, fill, WhitePixel(display, screen));
    XFillRectangle(display, pm, fill, 0, 0, TEST_W, TEST_H);
    XFreeGC(display, fill);

    XImage *before =
        XGetImage(display, pm, 0, 0, TEST_W, TEST_H, AllPlanes, ZPixmap);
    CHECK(before != NULL, "XGetImage(before) failed");

    XGCValues gcv;
    gcv.function = GXxor;
    gcv.foreground = 0xFFAABBCCul;
    GC xorGc = XCreateGC(display, pm, GCFunction | GCForeground, &gcv);
    CHECK(xorGc != NULL, "XCreateGC(GXxor) failed");

    XDrawRectangle(display, pm, xorGc, 4, 4, 32, 18);
    XDrawRectangle(display, pm, xorGc, 4, 4, 32, 18);

    XImage *after =
        XGetImage(display, pm, 0, 0, TEST_W, TEST_H, AllPlanes, ZPixmap);
    CHECK(after != NULL, "XGetImage(after) failed");

    int mismatches = 0;
    unsigned long beforeSample = 0, afterSample = 0;
    int sampleX = -1, sampleY = -1;
    for (int y = 0; y < TEST_H; y++) {
        for (int x = 0; x < TEST_W; x++) {
            unsigned long b = XGetPixel(before, x, y);
            unsigned long a = XGetPixel(after, x, y);
            if (b != a) {
                if (mismatches == 0) {
                    beforeSample = b;
                    afterSample = a;
                    sampleX = x;
                    sampleY = y;
                }
                mismatches++;
            }
        }
    }
    if (mismatches) {
        fprintf(stderr,
                "GXxor self-inverse leaked %d pixels; first at (%d, %d): "
                "before=0x%08lx after=0x%08lx\n",
                mismatches, sampleX, sampleY, beforeSample, afterSample);
    }
    XDestroyImage(before);
    XDestroyImage(after);
    XFreeGC(display, xorGc);
    XFreePixmap(display, pm);
    CHECK(mismatches == 0,
          "GXxor was not self-inverse - rubber-band drag will leak trails");

    Window win = XCreateSimpleWindow(display, root, 0, 0, TEST_W, TEST_H, 0, 0,
                                     WhitePixel(display, screen));
    CHECK(win != None, "XCreateSimpleWindow for GXxor window test failed");
    XMapWindow(display, win);
    GC winGc = XCreateGC(display, win, 0, NULL);
    CHECK(winGc != NULL, "XCreateGC for GXxor window test failed");
    CHECK(XSetForeground(display, winGc, WhitePixel(display, screen)),
          "GXxor window background setup failed");
    CHECK(XSetFunction(display, winGc, GXcopy),
          "GXxor window copy setup failed");
    CHECK(XFillRectangle(display, win, winGc, 0, 0, TEST_W, TEST_H),
          "GXxor window background fill failed");

    unsigned long outline = 0x0000AA33ul;
    unsigned long background = WhitePixel(display, screen);
    CHECK(XSetForeground(display, winGc, outline),
          "GXxor window outline setup failed");
    CHECK(XDrawRectangle(display, win, winGc, 4, 4, 32, 18),
          "GXcopy initial hover rectangle failed");
    CHECK(XSetForeground(display, winGc, outline ^ background),
          "GXxor erase source setup failed");
    CHECK(XSetFunction(display, winGc, GXxor),
          "GXxor window erase setup failed");
    CHECK(XDrawRectangle(display, win, winGc, 4, 4, 32, 18),
          "GXxor hover erase failed");

    SDL_Renderer *winRenderer = NULL;
    GET_RENDERER(win, winRenderer);
    SDL_Surface *winSurface = getRenderSurface(winRenderer);
    CHECK(winSurface, "GXxor window readback failed");
    int hoverLeaks = 0;
    for (int y = 0; y < TEST_H; y++) {
        for (int x = 0; x < TEST_W; x++) {
            if (!pixel_is_rgb(winSurface, x, y, 255, 255, 255))
                hoverLeaks++;
        }
    }
    SDL_FreeSurface(winSurface);
    XFreeGC(display, winGc);
    XDestroyWindow(display, win);
    CHECK(hoverLeaks == 0,
          "GXcopy hover rectangle was not erased by the following GXxor draw");
    return 1;
}

/* The lazy readback cache must collapse a run of XGetImage calls on an
 * unchanged Pixmap into a single SDL_RenderReadPixels, and a draw between reads
 * must invalidate the cache so the next read reflects the new pixels.
 */
static int test_pixmap_readback_cache(Display *display)
{
    int screen = DefaultScreen(display);
    Window root = RootWindow(display, screen);
    enum { TEST_W = 32, TEST_H = 24, LOOPS = 8 };
    Pixmap pm = XCreatePixmap(display, root, TEST_W, TEST_H,
                              (unsigned int) DefaultDepth(display, screen));
    CHECK(pm != None, "XCreatePixmap for readback-cache test failed");

    GC gc = XCreateGC(display, pm, 0, NULL);
    XSetForeground(display, gc, WhitePixel(display, screen));
    XFillRectangle(display, pm, gc, 0, 0, TEST_W, TEST_H);

    unsigned long before = x11compat_pixmap_readback_reads;
    unsigned long whiteVal = 0;
    for (int i = 0; i < LOOPS; i++) {
        XImage *img =
            XGetImage(display, pm, 0, 0, TEST_W, TEST_H, AllPlanes, ZPixmap);
        CHECK(img != NULL, "XGetImage in readback-cache loop failed");
        unsigned long px = XGetPixel(img, 1, 1);
        if (i == 0)
            whiteVal = px;
        CHECK(px == whiteVal, "cached readback returned inconsistent pixels");
        XDestroyImage(img);
    }
    unsigned long reads = x11compat_pixmap_readback_reads - before;
    CHECK(reads == 1,
          "N XGetImage calls on an unchanged Pixmap issued more than one "
          "SDL_RenderReadPixels");

    /* A draw between reads must dirty the cache: the next read reflects it. */
    XSetForeground(display, gc, BlackPixel(display, screen));
    XFillRectangle(display, pm, gc, 0, 0, TEST_W, TEST_H);
    XImage *afterDraw =
        XGetImage(display, pm, 0, 0, TEST_W, TEST_H, AllPlanes, ZPixmap);
    CHECK(afterDraw != NULL, "XGetImage after invalidating draw failed");
    CHECK(XGetPixel(afterDraw, 1, 1) != whiteVal,
          "draw did not invalidate the pixmap readback cache");
    CHECK(x11compat_pixmap_readback_reads - before == 2,
          "a draw between reads did not force exactly one cache refresh");
    XDestroyImage(afterDraw);

    /* Test that an active clip rect on the shared renderer from a previous draw
     * does not clip or corrupt the pixmap readback cache when it gets
     * refreshed.
     */
    Window win = XCreateSimpleWindow(display, root, 0, 0, 100, 100, 0, 0, 0);
    GC winGC = XCreateGC(display, win, 0, NULL);

    Pixmap pm2 = XCreatePixmap(display, root, TEST_W, TEST_H,
                               (unsigned int) DefaultDepth(display, screen));
    GC gc2 = XCreateGC(display, pm2, 0, NULL);
    XSetForeground(display, gc2, WhitePixel(display, screen));
    XFillRectangle(display, pm2, gc2, 0, 0, TEST_W, TEST_H);

    /* Populate the cache once. */
    XImage *imgCheck =
        XGetImage(display, pm2, 0, 0, TEST_W, TEST_H, AllPlanes, ZPixmap);
    CHECK(imgCheck != NULL, "initial XGetImage failed");
    XDestroyImage(imgCheck);

    /* Force the cache to be dirty again. */
    markPixmapReadbackDirty(pm2);

    /* Set a clip rect on the window and draw to it. The renderer now has a clip
     * rect.
     */
    XRectangle clipRect = {10, 10, 5, 5};
    XSetClipRectangles(display, winGC, 0, 0, &clipRect, 1, Unsorted);
    XSetForeground(display, winGC, BlackPixel(display, screen));
    XFillRectangle(display, win, winGC, 0, 0, 100, 100);

    /* Get the image of the pixmap again. The cache will refresh. If the clip
     * rect from the window GC is still active, it will corrupt/restrict the
     * read.
     */
    XImage *imgCheck2 =
        XGetImage(display, pm2, 0, 0, TEST_W, TEST_H, AllPlanes, ZPixmap);
    CHECK(imgCheck2 != NULL, "XGetImage after window draw failed");
    unsigned long px0_0 = XGetPixel(imgCheck2, 0, 0);
    XDestroyImage(imgCheck2);

    XFreeGC(display, gc2);
    XFreePixmap(display, pm2);
    XFreeGC(display, winGC);
    XDestroyWindow(display, win);
    CHECK(px0_0 == whiteVal,
          "active clip rect corrupted cached pixmap readback");

    XFreeGC(display, gc);
    XFreePixmap(display, pm);
    return 1;
}

/* A pixmap larger than the cache pixel cap must read through the uncached
 * direct path (readPixmapRectUncached), returning correct pixels without
 * populating the persistent cache. The readback counter stays flat because that
 * path bypasses ensurePixmapReadback, which is how the test proves the size
 * guard routed here.
 */
static int test_pixmap_readback_uncached(Display *display)
{
    int screen = DefaultScreen(display);
    Window root = RootWindow(display, screen);

    /* BIG * BIG must exceed MAX_CACHED_PIXMAP_PIXELS (2048 * 2048); both sides
     * stay well under common max-texture limits.
     */
    enum { BIG = 2050 };
    Pixmap pm = XCreatePixmap(display, root, BIG, BIG,
                              (unsigned int) DefaultDepth(display, screen));
    CHECK(pm != None, "XCreatePixmap for uncached readback test failed");

    GC gc = XCreateGC(display, pm, 0, NULL);
    XSetForeground(display, gc, WhitePixel(display, screen));
    XFillRectangle(display, pm, gc, 0, 0, BIG, BIG);
    /* A distinct patch so the sub-rect read returns real drawn content. */
    XSetForeground(display, gc, BlackPixel(display, screen));
    XFillRectangle(display, pm, gc, 10, 10, 8, 8);

    unsigned long before = x11compat_pixmap_readback_reads;
    XImage *img = XGetImage(display, pm, 8, 8, 12, 12, AllPlanes, ZPixmap);
    CHECK(img != NULL, "XGetImage on large (uncached) pixmap failed");

    /* XGetImage returns the compat's canonical XColor (0xAARRGGBB), so mask off
     * the alpha byte to compare RGB. Patch (10,10) maps to (2,2) in a read that
     * starts at (8,8).
     */
    CHECK((XGetPixel(img, 2, 2) & 0x00FFFFFFul) == 0,
          "uncached readback returned the wrong pixel for the drawn patch");
    CHECK((XGetPixel(img, 0, 0) & 0x00FFFFFFul) != 0,
          "uncached readback lost the background pixel");
    XDestroyImage(img);
    CHECK(
        x11compat_pixmap_readback_reads == before,
        "large pixmap read went through the cache instead of the direct path");

    XFreeGC(display, gc);
    XFreePixmap(display, pm);
    return 1;
}

/* A colour read back from a Pixmap must round-trip through XPutImage and
 * through the compat's GET_*_FROM_COLOR accessors unchanged. Regression guard
 * for the XGetImage/XPutImage channel-order bug: XGetImage used to hand back
 * RGBA8888 words while XPutImage and the Xft glyph blend read them as canonical
 * 0xAARRGGBB, so a saturated non-grey fill (cyan) came back a byte-shifted
 * lavender and swallowed white glyphs drawn on it (issue #33). Grey hid the
 * shift, which is why the existing readback tests missed it - so fill with
 * cyan.
 */
static int test_xgetimage_color_roundtrip(Display *display)
{
    int screen = DefaultScreen(display);
    Window root = RootWindow(display, screen);
    Colormap cmap = DefaultColormap(display, screen);
    enum { W = 8, H = 8 };

    /* Compare RGB only; the pixmap has no meaningful alpha and the bug was a
     * channel shift, not an alpha change. RGB occupies the low 24 bits of the
     * compat's XColor.
     */
    const unsigned long RGB = 0x00FFFFFFul;
    Pixmap pm = XCreatePixmap(display, root, W, H,
                              (unsigned int) DefaultDepth(display, screen));
    CHECK(pm != None, "XCreatePixmap for colour round-trip test failed");

    /* Turquoise3 (xwpe's File-Manager button face): a saturated non-grey colour
     * so a byte-shifted read is visible. Grey hid the bug from other tests.
     */
    XColor col;
    col.red = 0;
    col.green = 197 * 257;
    col.blue = 205 * 257;
    col.flags = DoRed | DoGreen | DoBlue;
    CHECK(XAllocColor(display, cmap, &col), "XAllocColor(cyan) failed");

    GC gc = XCreateGC(display, pm, 0, NULL);
    XSetForeground(display, gc, col.pixel);
    XFillRectangle(display, pm, gc, 0, 0, W, H);

    XImage *img = XGetImage(display, pm, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(img != NULL, "XGetImage for colour round-trip failed");
    CHECK((XGetPixel(img, 4, 4) & RGB) == (col.pixel & RGB),
          "XGetImage shifted the channels of a cyan Pixmap fill");

    /* The XGetImage->XPutImage software-copy path apps rely on must survive
     * too. Overwrite the Pixmap with black first so the readback below reports
     * cyan only if XPutImage actually wrote the image back, not the
     * pre-existing fill, and check XPutImage's own status so a rejected put
     * fails the test.
     */
    XSetForeground(display, gc, BlackPixel(display, screen));
    XFillRectangle(display, pm, gc, 0, 0, W, H);
    CHECK(XPutImage(display, pm, gc, img, 0, 0, 0, 0, W, H),
          "XPutImage of the read-back cyan image failed");
    XDestroyImage(img);
    XImage *again = XGetImage(display, pm, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(again != NULL, "second XGetImage for colour round-trip failed");
    CHECK((XGetPixel(again, 4, 4) & RGB) == (col.pixel & RGB),
          "XGetImage->XPutImage round-trip corrupted a cyan fill");
    XDestroyImage(again);

    XFreeGC(display, gc);
    XFreePixmap(display, pm);
    return 1;
}

static int test_xshm_put_image(Display *display)
{
    int screen = DefaultScreen(display);
    Window root = RootWindow(display, screen);
    enum { W = 2, H = 2 };

    int ownedShmid =
        shmget(IPC_PRIVATE, W * H * (int) sizeof(Uint32), IPC_CREAT | 0600);
    CHECK(ownedShmid >= 0, "shmget for owned XShm attach failed");
    XShmSegmentInfo ownedInfo = {
        .shmid = ownedShmid,
        .shmaddr = NULL,
        .readOnly = False,
    };
    CHECK(XShmAttach(display, &ownedInfo), "owned XShmAttach failed");
    CHECK(ownedInfo.shmaddr, "owned XShmAttach did not map shmaddr");
    CHECK(XShmAttach(display, &ownedInfo),
          "owned XShm duplicate attach failed");
    CHECK(ownedInfo.shmaddr, "owned XShm duplicate attach cleared shmaddr");
    CHECK(XShmDetach(display, &ownedInfo), "owned XShmDetach failed");
    CHECK(!ownedInfo.shmaddr, "owned XShmDetach left stale shmaddr");
    CHECK(XShmAttach(display, &ownedInfo), "owned XShm reattach failed");
    CHECK(ownedInfo.shmaddr, "owned XShm reattach did not remap");
    CHECK(XShmDetach(display, &ownedInfo), "owned XShm second detach failed");
    shmctl(ownedShmid, IPC_RMID, NULL);

    int shmid =
        shmget(IPC_PRIVATE, W * H * (int) sizeof(Uint32), IPC_CREAT | 0600);
    CHECK(shmid >= 0, "shmget for XShm upload failed");
    Uint32 *pixels = shmat(shmid, NULL, 0);
    CHECK(pixels != (void *) -1, "shmat for XShm upload failed");

    /* Canonical X11 pixel words, the layout every real client feeds through
     * this layer's default (ARGB) visual: red at RED_SHIFT, alpha byte zero.
     */
    for (int i = 0; i < W * H; i++)
        pixels[i] = 0x00FF0000u;
    XShmSegmentInfo shminfo = {
        .shmid = shmid,
        .shmaddr = (char *) pixels,
        .readOnly = False,
    };
    CHECK(XShmAttach(display, &shminfo), "XShmAttach segment failed");
    shmctl(shmid, IPC_RMID, NULL);
    XImage *img = XShmCreateImage(display, DefaultVisual(display, screen), 32,
                                  ZPixmap, (char *) pixels, &shminfo, W, H);
    CHECK(img, "XShmCreateImage failed");

    Pixmap pm = XCreatePixmap(display, root, W, H,
                              (unsigned int) DefaultDepth(display, screen));
    CHECK(pm != None, "XCreatePixmap for XShm upload failed");
    GC gc = XCreateGC(display, pm, 0, NULL);
    CHECK(gc, "XCreateGC for XShm upload failed");
    CHECK(XShmPutImage(display, pm, gc, img, 0, 0, 0, 0, W, H, False),
          "XShmPutImage failed");

    char *normalData = calloc(W * H, sizeof(Uint32));
    CHECK(normalData, "normal XShm fallback image allocation failed");
    Uint32 *normalPixels = (Uint32 *) normalData;
    for (int i = 0; i < W * H; i++)
        normalPixels[i] = 0x00FF0000u;
    XImage *normalImg = XCreateImage(display, DefaultVisual(display, screen),
                                     32, ZPixmap, 0, normalData, W, H, 32, 0);
    CHECK(normalImg, "normal XShm fallback image creation failed");
    CHECK(!normalImg->obdata, "XCreateImage left obdata uninitialized");
    CHECK(XShmPutImage(display, pm, gc, normalImg, 0, 0, 0, 0, W, H, False),
          "normal image XShmPutImage fallback failed");
    XDestroyImage(normalImg);

    XImage *readback = XGetImage(display, pm, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(readback, "XGetImage after XShm upload failed");
    CHECK((XGetPixel(readback, 0, 0) & 0x00FFFFFFul) == 0x00FF0000ul,
          "XShm upload corrupted canonical X11 pixel words");
    XDestroyImage(readback);

    /* A put to a freed drawable must surface exactly one BadDrawable, not
     * silently retry.
     */
    Pixmap freedPm = XCreatePixmap(
        display, root, W, H, (unsigned int) DefaultDepth(display, screen));
    CHECK(freedPm != None, "XCreatePixmap for failed XShm upload failed");
    XFreePixmap(display, freedPm);
    last_error_code = 0;
    last_error_count = 0;
    int (*oldErrorHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(record_error);
    CHECK(!XShmPutImage(display, freedPm, gc, img, 0, 0, 0, 0, W, H, False),
          "XShmPutImage to freed pixmap should fail");
    XSetErrorHandler(oldErrorHandler);
    CHECK(last_error_code == BadDrawable && last_error_count == 1,
          "failed XShmPutImage should raise exactly one BadDrawable");

    XFreeGC(display, gc);
    XFreePixmap(display, pm);
    XDestroyImage(img);
    XShmDetach(display, &shminfo);
    shmdt(pixels);
    return 1;
}

/* Drive the XPutImage RGBA8888 fast path at one depth. Depth 32 carries a real
 * alpha channel and takes the zero-copy direct upload; a lower depth has a
 * padding low byte the fast path must force opaque through the scratch buffer.
 * lowByte is OR'd into every source pixel (0xFFu for depth 32, 0u for the pad
 * case), and expectDirect says whether the direct-upload counter should tick.
 * Either way the visible RGB must survive intact.
 *
 * Returns 1 on success, 0 on the first failed check (which also bumps the
 * shared failure count).
 */
static int check_rgba8888_putimage(Display *display,
                                   Window window,
                                   GC gc,
                                   int depth,
                                   Uint32 lowByte,
                                   Bool expectDirect)
{
    Uint32 *pixels = calloc(4, sizeof(Uint32));
    CHECK(pixels, "RGBA8888 image data allocation failed");
    pixels[0] = 0x11223300u | lowByte;
    pixels[1] = 0x44556600u | lowByte;
    pixels[2] = 0x77889900u | lowByte;
    pixels[3] = 0xAABBCC00u | lowByte;
    XImage *image =
        XCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                     depth, ZPixmap, 0, (char *) pixels, 2, 2, 32, 0);
    CHECK(image, "RGBA8888 XCreateImage failed");
    image->red_mask = 0xFF000000ul;
    image->green_mask = 0x00FF0000ul;
    image->blue_mask = 0x0000FF00ul;
    Pixmap pixmap = XCreatePixmap(
        display, window, 2, 2, DefaultDepth(display, DefaultScreen(display)));
    CHECK(pixmap != None, "RGBA8888 pixmap creation failed");
    unsigned long directBefore = x11compat_xputimage_direct_uploads;
    CHECK(XPutImage(display, pixmap, gc, image, 0, 0, 0, 0, 2, 2) == 1,
          "RGBA8888 XPutImage failed");
    CHECK(x11compat_xputimage_direct_uploads ==
              directBefore + (expectDirect ? 1u : 0u),
          "RGBA8888 XPutImage took the wrong upload path");
    SDL_Renderer *renderer = NULL;
    GET_RENDERER(pixmap, renderer);
    SDL_Surface *surface = getRenderSurface(renderer);
    CHECK(surface, "RGBA8888 render surface unavailable");
    CHECK(pixel_is_rgb(surface, 0, 0, 0x11, 0x22, 0x33),
          "RGBA8888 upload corrupted the first pixel");
    CHECK(pixel_is_rgb(surface, 1, 1, 0xAA, 0xBB, 0xCC),
          "RGBA8888 upload corrupted the last pixel");
    SDL_FreeSurface(surface);
    XDestroyImage(image);
    XFreePixmap(display, pixmap);
    return 1;
}

static int test_images(Display *display)
{
    CHECK(XImageByteOrder(display) == ImageByteOrder(display),
          "XImageByteOrder did not match display byte order");

#if defined(LIBX11_COMPAT_SDL3)
    SDL_Surface *scaleSrc =
        SDL_CreateRGBSurfaceWithFormat(0, 2, 1, 32, SDL_PIXELFORMAT_RGBA8888);
    SDL_Surface *scaleDst =
        SDL_CreateRGBSurfaceWithFormat(0, 4, 1, 32, SDL_PIXELFORMAT_RGBA8888);
    CHECK(scaleSrc && scaleDst, "scale-mode surface creation failed");
    putPixel(scaleSrc, 0, 0,
             SDL_MapRGBA(XC_SURFACE_FORMAT(scaleSrc), 0, 0, 0, 255));
    putPixel(scaleSrc, 1, 0,
             SDL_MapRGBA(XC_SURFACE_FORMAT(scaleSrc), 255, 255, 255, 255));
    SDL_Rect scaleDstRect = {0, 0, 4, 1};
    CHECK(SDL_BlitScaled(scaleSrc, NULL, scaleDst, &scaleDstRect) == 0,
          "SDL3 scaled blit wrapper failed");
    CHECK(pixel_is_between_black_and_white(scaleDst, 1, 0),
          "SDL3 scaled blit wrapper used nearest-neighbor sampling");
    SDL_FreeSurface(scaleDst);
    SDL_FreeSurface(scaleSrc);
#endif

    char *data = calloc(1, 16);
    CHECK(data != NULL, "image data allocation failed");
    XImage *image =
        XCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                     32, ZPixmap, 0, data, 2, 2, 32, 0);
    CHECK(image != NULL, "XCreateImage failed");
    CHECK(image->bits_per_pixel == 32 && image->bytes_per_line == 8,
          "unexpected 32-bit image layout");
    CHECK(image->red_mask == 0x00FF0000ul &&
              image->green_mask == 0x0000FF00ul &&
              image->blue_mask == 0x000000FFul,
          "XCreateImage masks did not match canonical pixel words");

    /* A 32bpp ZPixmap must report the canonical channel masks that match this
     * layer's fixed pixel decode, even when a client supplies a Visual with
     * different masks: reporting the Visual's masks would make image->red_mask
     * disagree with how XPutImage actually renders and reads back the word.
     */
    Visual customVisual = *DefaultVisual(display, DefaultScreen(display));
    customVisual.red_mask = 0x0000FF00ul;
    customVisual.green_mask = 0x00FF0000ul;
    customVisual.blue_mask = 0xFF000000ul;
    XImage *maskImage =
        XCreateImage(display, &customVisual, 32, ZPixmap, 0, NULL, 2, 2, 32, 0);
    CHECK(maskImage, "custom-visual XCreateImage failed");
    CHECK(
        maskImage->red_mask == 0x00FF0000ul &&
            maskImage->green_mask == 0x0000FF00ul &&
            maskImage->blue_mask == 0x000000FFul,
        "32bpp XCreateImage should report canonical masks matching the decode");
    XDestroyImage(maskImage);

    CHECK(XPutPixel(image, 0, 0, 0x11223344), "XPutPixel 32-bit failed");
    CHECK(XPutPixel(image, 1, 0, 0x55667788), "XPutPixel second pixel failed");
    CHECK(XGetPixel(image, 0, 0) == 0x11223344, "XGetPixel 32-bit failed");
    CHECK(image->f.add_pixel, "XImage add_pixel function was not installed");
    CHECK(image->f.add_pixel(image, 1), "XImage add_pixel failed");
    CHECK(XGetPixel(image, 0, 0) == 0x11223345,
          "XImage add_pixel did not update first pixel");
    CHECK(XGetPixel(image, 1, 0) == 0x55667789,
          "XImage add_pixel did not update second pixel");
    CHECK(!XGetPixel(image, -1, 0), "XGetPixel accepted negative x");
    CHECK(!XGetPixel(image, 0, -1), "XGetPixel accepted negative y");
    CHECK(!XGetPixel(image, 2, 0), "XGetPixel accepted x past width");
    CHECK(!XGetPixel(image, 0, 2), "XGetPixel accepted y past height");
    XImage *subImage = XSubImage(image, 1, 0, 1, 1);
    CHECK(subImage != NULL, "XSubImage failed");
    CHECK(XGetPixel(subImage, 0, 0) == 0x55667789,
          "XSubImage copied wrong pixel");
    CHECK(subImage->red_mask == image->red_mask &&
              subImage->green_mask == image->green_mask &&
              subImage->blue_mask == image->blue_mask,
          "XSubImage did not inherit parent channel masks");
    XDestroyImage(subImage);
    XDestroyImage(image);

    XImage *noDataImage =
        XCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                     32, ZPixmap, 0, NULL, 1, 1, 32, 0);
    CHECK(noDataImage, "NULL-data XCreateImage failed");
    CHECK(!XGetPixel(noDataImage, 0, 0), "XGetPixel accepted NULL image data");
    CHECK(!XPutPixel(noDataImage, 0, 0, 1),
          "XPutPixel accepted NULL image data");
    XDestroyImage(noDataImage);

    char *byteData = calloc(1, 2);
    CHECK(byteData != NULL, "8-bit image data allocation failed");
    XImage *byteImage =
        XCreateImage(display, NULL, 8, ZPixmap, 0, byteData, 2, 1, 8, 0);
    CHECK(byteImage != NULL, "8-bit XCreateImage failed");
    CHECK(byteImage->bytes_per_line == 2, "unexpected 8-bit image stride");
    XPutPixel(byteImage, 1, 0, 0x7f);
    CHECK(XGetPixel(byteImage, 1, 0) == 0x7f, "8-bit pixel did not round-trip");
    XDestroyImage(byteImage);

    char *bitData = calloc(1, 1);
    CHECK(bitData != NULL, "1-bit image data allocation failed");
    XImage *bitImage =
        XCreateImage(display, NULL, 1, XYBitmap, 0, bitData, 3, 1, 8, 0);
    CHECK(bitImage != NULL, "1-bit XCreateImage failed");
    CHECK(bitImage->bytes_per_line == 1, "unexpected 1-bit image stride");
    XPutPixel(bitImage, 2, 0, 1);
    CHECK(XGetPixel(bitImage, 2, 0) == 1 && XGetPixel(bitImage, 1, 0) == 0,
          "1-bit pixel did not round-trip");
    XDestroyImage(bitImage);

    char *xyData = calloc(1, 2);
    CHECK(xyData, "XYPixmap image data allocation failed");
    XImage *xyImage =
        XCreateImage(display, NULL, 2, XYPixmap, 0, xyData, 4, 1, 8, 0);
    CHECK(xyImage, "XYPixmap XCreateImage failed");
    CHECK(XPutPixel(xyImage, 1, 0, 3), "XYPixmap XPutPixel failed");
    CHECK(XGetPixel(xyImage, 1, 0) == 3, "XYPixmap pixel did not round-trip");
    XDestroyImage(xyImage);

    Window firstWindow = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 2, 2, 0, 0, 0);
    CHECK(firstWindow != None, "first XPutImage cache window creation failed");
    Window secondWindow = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 2, 2, 0, 0, 0);
    CHECK(secondWindow != None,
          "second XPutImage cache window creation failed");
    CHECK(XMapWindow(display, firstWindow),
          "first XPutImage window map failed");
    CHECK(XMapWindow(display, secondWindow),
          "second XPutImage window map failed");
    GC imageGc = XCreateGC(display, firstWindow, 0, NULL);
    CHECK(imageGc, "XPutImage cache GC creation failed");
    XImage *nullDataImage =
        XCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                     32, ZPixmap, 0, NULL, 2, 2, 32, 0);
    CHECK(nullDataImage, "NULL-data XPutImage image creation failed");
    int (*oldErrorHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(ignored_error);
    CHECK(XPutImage(display, firstWindow, imageGc, nullDataImage, 0, 0, 0, 0, 2,
                    2) != 1,
          "NULL-data XPutImage should fail with BadMatch");
    XSetErrorHandler(oldErrorHandler);
    XDestroyImage(nullDataImage);
    char *cacheData = calloc(1, 16);
    CHECK(cacheData, "XPutImage cache image data allocation failed");
    XImage *cacheImage =
        XCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                     32, ZPixmap, 0, cacheData, 2, 2, 32, 0);
    CHECK(cacheImage, "XPutImage cache image creation failed");
    CHECK(XPutImage(display, firstWindow, imageGc, cacheImage, 0, 0, 0, 0, 2,
                    2) == 1,
          "first XPutImage cache draw failed");

    /* Renderer-unification: mapped top-level windows share the SCREEN renderer,
     * so XDestroyWindow no longer triggers a renderer destruction or a
     * corresponding cache invalidation. The load- bearing safety property is
     * that the cached renderer stays valid across the destroy boundary; if a
     * future change reverts to per- window renderers, the invalidate hook must
     * still fire and this assertion must be tightened back to NULL.
     */
    SDL_Renderer *firstStagingRenderer = getPutImageStagingTextureRenderer();
    CHECK(firstStagingRenderer,
          "XPutImage cache renderer not recorded after first draw");
    XDestroyWindow(display, firstWindow);
    CHECK(XPutImage(display, secondWindow, imageGc, cacheImage, 0, 0, 0, 0, 2,
                    2) == 1,
          "second XPutImage cache draw after first-window destroy failed");
    SDL_Renderer *secondStagingRenderer = getPutImageStagingTextureRenderer();
    CHECK(secondStagingRenderer,
          "XPutImage cache renderer cleared unexpectedly");
    CHECK(secondStagingRenderer == firstStagingRenderer,
          "shared SCREEN renderer should survive window destroy");
    XImage *windowImage =
        XGetImage(display, secondWindow, 0, 0, 2, 2, AllPlanes, ZPixmap);
    CHECK(windowImage, "XGetImage on window failed");
    CHECK(windowImage->depth == DefaultDepth(display, DefaultScreen(display)),
          "XGetImage window used the wrong depth");
    XDestroyImage(windowImage);

    Pixmap imagePixmap =
        XCreatePixmap(display, secondWindow, 2, 2,
                      DefaultDepth(display, DefaultScreen(display)));
    CHECK(imagePixmap != None, "XGetImage pixmap creation failed");
    XSetForeground(display, imageGc, 0xFFFFFFFF);
    CHECK(XDrawPoint(display, imagePixmap, imageGc, 0, 0),
          "XGetImage pixmap draw failed");
    XImage *pixmapImage =
        XGetImage(display, imagePixmap, 0, 0, 2, 2, AllPlanes, ZPixmap);
    CHECK(pixmapImage, "XGetImage on pixmap failed");
    CHECK(pixmapImage->depth == DefaultDepth(display, DefaultScreen(display)),
          "XGetImage pixmap used the wrong depth");
    CHECK(XGetPixel(pixmapImage, 0, 0), "XGetImage pixmap missed drawn pixel");
    XDestroyImage(pixmapImage);
    XImage *xyReadback =
        XGetImage(display, imagePixmap, 0, 0, 2, 2, AllPlanes, XYPixmap);
    CHECK(xyReadback, "XGetImage XYPixmap readback failed");
    CHECK(XGetPixel(xyReadback, 0, 0),
          "XGetImage XYPixmap returned a zero-filled image");
    XDestroyImage(xyReadback);

    Pixmap onePlane = XCreatePixmap(display, secondWindow, 2, 2, 1);
    CHECK(onePlane != None, "depth-one pixmap creation failed");
    last_error_count = 0;
    oldErrorHandler = XSetErrorHandler(record_error);
    XImage *emptyMask =
        XGetImage(display, imagePixmap, 0, 0, 2, 2, 0, XYPixmap);
    XImage *absentPlane = XGetImage(display, onePlane, 0, 0, 2, 2, 2, XYPixmap);
    XSync(display, False);
    XSetErrorHandler(oldErrorHandler);
    CHECK(!emptyMask && !absentPlane && last_error_count == 0,
          "Empty XYPixmap plane masks must return NULL silently");
    XFreePixmap(display, onePlane);

    /* Verify the ZPixmap 32-bit fast path promotes X11 pixel colors (upper byte
     * == 0) to opaque alpha so SDL2 renders them visible. Without the alpha
     * promotion the entire surface would read as fully transparent.
     */
    char *alphaTestData = calloc(1, 16);
    CHECK(alphaTestData, "alpha-promotion image data allocation failed");
    XImage *alphaImage =
        XCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                     32, ZPixmap, 0, alphaTestData, 2, 2, 32, 0);
    CHECK(alphaImage, "alpha-promotion XCreateImage failed");
    XPutPixel(alphaImage, 0, 0, 0x00FFFFFF);
    XPutPixel(alphaImage, 1, 0, 0x00000000);
    Pixmap alphaPixmap =
        XCreatePixmap(display, secondWindow, 2, 1,
                      DefaultDepth(display, DefaultScreen(display)));
    CHECK(alphaPixmap != None, "alpha-promotion pixmap creation failed");
    CHECK(XPutImage(display, alphaPixmap, imageGc, alphaImage, 0, 0, 0, 0, 2,
                    1) == 1,
          "ZPixmap XPutImage with X11 pixel colors failed");
    SDL_Renderer *alphaRenderer = NULL;
    GET_RENDERER(alphaPixmap, alphaRenderer);
    SDL_Surface *alphaSurface = getRenderSurface(alphaRenderer);
    CHECK(alphaSurface, "alpha-promotion render surface unavailable");
    CHECK(pixel_is_rgb(alphaSurface, 0, 0, 255, 255, 255),
          "ZPixmap XPutImage treated alpha-less white as transparent");
    CHECK(pixel_is_rgb(alphaSurface, 1, 0, 0, 0, 0),
          "ZPixmap XPutImage treated alpha-less black as transparent");
    SDL_FreeSurface(alphaSurface);
    XFreePixmap(display, alphaPixmap);
    XDestroyImage(alphaImage);

    /* Depth 32 has a real alpha channel and takes the zero-copy direct upload.
     * Depth 24 shares the RGBA8888 masks but its low byte is padding, so the
     * fast path must force it opaque through the scratch buffer and must not
     * tick the direct-upload counter.
     */
    CHECK(check_rgba8888_putimage(display, secondWindow, imageGc, 32, 0xFFu,
                                  True),
          "depth-32 RGBA8888 direct upload failed");
    CHECK(
        check_rgba8888_putimage(display, secondWindow, imageGc, 24, 0u, False),
        "depth-24 RGBA8888 opaque upload failed");

    XSetWindowAttributes inputAttrs;
    memset(&inputAttrs, 0, sizeof(inputAttrs));
    Window inputOnly =
        XCreateWindow(display, DefaultRootWindow(display), 0, 0, 2, 2, 0, 0,
                      InputOnly, CopyFromParent, 0, &inputAttrs);
    CHECK(inputOnly != None, "InputOnly window creation failed");
    oldErrorHandler = XSetErrorHandler(ignored_error);
    CHECK(!XGetImage(display, inputOnly, 0, 0, 1, 1, AllPlanes, ZPixmap),
          "XGetImage accepted an InputOnly window");
    CHECK(XPutImage(display, inputOnly, imageGc, cacheImage, 0, 0, 0, 0, 1,
                    1) != 1,
          "XPutImage accepted an InputOnly window");
    XSetErrorHandler(oldErrorHandler);
    XDestroyWindow(display, inputOnly);
    XFreePixmap(display, imagePixmap);

    XDestroyImage(cacheImage);
    XFreeGC(display, imageGc);
    XDestroyWindow(display, secondWindow);
    return 1;
}

static int test_path_accelerator(Display *display)
{
    (void) display;

    Path cubic;
    CHECK(pathInit(&cubic), "pathInit failed");
    CHECK(pathMoveTo(&cubic, 0.0, 0.0), "pathMoveTo failed");
    CHECK(pathCubicTo(&cubic, 0.0, 10.0, 10.0, 10.0, 10.0, 0.0),
          "pathCubicTo failed");
    PathPoint *points = NULL;
    size_t count = 0;
    CHECK(pathFlatten(&cubic, 0.25, &points, &count), "pathFlatten failed");
    CHECK(count > 2, "cubic flattened to too few points");
    for (size_t i = 0; i < count; i++) {
        CHECK(points[i].x >= -0.001 && points[i].x <= 10.001,
              "flattened x left expected bounds");
        CHECK(points[i].y >= -0.001 && points[i].y <= 10.001,
              "flattened y left expected bounds");
    }
    free(points);
    pathFree(&cubic);

    Path cusp;
    CHECK(pathInit(&cusp), "cusp pathInit failed");
    CHECK(pathMoveTo(&cusp, 0.0, 0.0), "cusp pathMoveTo failed");
    CHECK(pathCubicTo(&cusp, 1000.0, 0.001, -1000.0, -0.001, 1.0, 0.0),
          "cusp pathCubicTo failed");
    points = NULL;
    count = 0;
    CHECK(pathFlatten(&cusp, 0.25, &points, &count),
          "near-cusp cubic should flatten with default tolerance");
    CHECK(count < 65536, "near-cusp cubic exceeded output cap");
    free(points);
    pathFree(&cusp);

    Path overdeep;
    CHECK(pathInit(&overdeep), "overdeep pathInit failed");
    CHECK(pathMoveTo(&overdeep, 0.0, 0.0), "overdeep pathMoveTo failed");
    CHECK(pathCubicTo(&overdeep, 0.0, 100.0, 100.0, -100.0, 100.0, 0.0),
          "overdeep pathCubicTo failed");
    points = NULL;
    count = 0;
    CHECK(!pathFlatten(&overdeep, 1e-30, &points, &count),
          "overdeep flatten unexpectedly succeeded");
    CHECK(points == NULL && count == 0, "failed flatten returned output");
    pathFree(&overdeep);

    Path pie;
    CHECK(pathInit(&pie), "pie pathInit failed");
    CHECK(pathAddArc(&pie, 10.0, 10.0, 5.0, 5.0, 0.0, M_PI / 2.0, ArcPieSlice),
          "pie pathAddArc failed");
    CHECK(pie.commandCount >= 4, "pie arc emitted too few commands");
    CHECK(pie.commands[0] == PATH_CMD_MOVE && pie.commands[1] == PATH_CMD_LINE,
          "pie arc did not start through center");
    CHECK(pie.commands[pie.commandCount - 1] == PATH_CMD_CLOSE,
          "pie arc did not close");
    pathFree(&pie);

    Path chord;
    CHECK(pathInit(&chord), "chord pathInit failed");
    CHECK(pathAddArc(&chord, 10.0, 10.0, 5.0, 5.0, 0.0, M_PI / 2.0, ArcChord),
          "chord pathAddArc failed");
    CHECK(chord.commandCount >= 3, "chord arc emitted too few commands");
    CHECK(chord.commands[0] == PATH_CMD_MOVE &&
              chord.commands[1] == PATH_CMD_CUBIC,
          "chord arc should connect endpoints directly");
    CHECK(chord.commands[chord.commandCount - 1] == PATH_CMD_CLOSE,
          "chord arc did not close");
    pathFree(&chord);

    Uint32 buffer[4] = {0};
    PathSpan composeSpans[] = {
        {.y = 0, .xStart = 0, .xEnd = 1, .coverage = 255},
        {.y = 1, .xStart = 1, .xEnd = 1, .coverage = 255},
    };
    PathSpanList composeList = {
        .spans = composeSpans,
        .count = 2,
        .capacity = 2,
    };
    CHECK(pathComposeSpansToBuffer(buffer, 2, 2, &composeList, 0xFF112233),
          "pathComposeSpansToBuffer failed");
    CHECK(buffer[0] == 0x112233FF && buffer[1] == 0x112233FF,
          "compose did not write RGBA8888 pixels");
    CHECK(buffer[2] == 0 && buffer[3] == 0x112233FF,
          "compose wrote the wrong span locations");

    PathPoint huge[] = {
        {.x = 0.0, .y = 0.0},
        {.x = 100000000000.0, .y = 1.0},
    };
    PathEdgeList edges;
    CHECK(!pathBuildEdges(huge, 2, &edges),
          "pathBuildEdges accepted out-of-range fixed coordinates");
    CHECK(edges.edges == NULL && edges.count == 0,
          "failed edge build leaked partial storage");

    Uint32 pixel = 0;
    PathSpan singleSpan = {.y = 0, .xStart = 0, .xEnd = 0, .coverage = 255};
    PathSpanList singleSpanList = {
        .spans = &singleSpan,
        .count = 1,
        .capacity = 1,
    };
    CHECK(!pathComposeSpansToBuffer(&pixel, -1, 1, &singleSpanList, 0xFFFFFFFF),
          "compose accepted negative width");
    CHECK(!pathComposeSpansToBuffer(NULL, 1, 1, &singleSpanList, 0xFFFFFFFF),
          "compose accepted NULL buffer");
    return 1;
}

static int add_region_rect(Region region,
                           short x,
                           short y,
                           unsigned short width,
                           unsigned short height)
{
    XRectangle rect = {x, y, width, height};
    return XUnionRectWithRegion(&rect, region, region);
}

static int check_region_boxes(Region region, const BOX *boxes, long count)
{
    CHECK(region->numRects == count, "Region public rect count wrong");
    for (long i = 0; i < count; i++) {
        CHECK(region->rects[i].x1 == boxes[i].x1 &&
                  region->rects[i].y1 == boxes[i].y1 &&
                  region->rects[i].x2 == boxes[i].x2 &&
                  region->rects[i].y2 == boxes[i].y2,
              "Region public rect box wrong");
    }
    if (count == 0) {
        CHECK(region->extents.x1 == 0 && region->extents.y1 == 0 &&
                  region->extents.x2 == 0 && region->extents.y2 == 0,
              "Region public empty extents wrong");
        return 1;
    }
    BOX extents = boxes[0];
    for (long i = 1; i < count; i++) {
        if (boxes[i].x1 < extents.x1)
            extents.x1 = boxes[i].x1;
        if (boxes[i].y1 < extents.y1)
            extents.y1 = boxes[i].y1;
        if (boxes[i].x2 > extents.x2)
            extents.x2 = boxes[i].x2;
        if (boxes[i].y2 > extents.y2)
            extents.y2 = boxes[i].y2;
    }
    CHECK(region->extents.x1 == extents.x1 &&
              region->extents.y1 == extents.y1 &&
              region->extents.x2 == extents.x2 &&
              region->extents.y2 == extents.y2,
          "Region public extents wrong");
    return 1;
}

static int test_regions(Display *display)
{
    (void) display;
    Region a = XCreateRegion();
    Region b = XCreateRegion();
    Region out = XCreateRegion();
    CHECK(a != NULL && b != NULL && out != NULL, "XCreateRegion failed");

    XRectangle rectA = {0, 0, 10, 10};
    XRectangle rectB = {5, 0, 10, 10};
    CHECK(XUnionRectWithRegion(&rectA, a, a), "XUnionRectWithRegion A failed");
    CHECK(XUnionRectWithRegion(&rectB, b, b), "XUnionRectWithRegion B failed");
    CHECK(!XEmptyRegion(a), "region unexpectedly empty");
    CHECK(XPointInRegion(a, 2, 2), "XPointInRegion missed included point");
    CHECK(!XPointInRegion(a, 20, 20), "XPointInRegion accepted excluded point");
    CHECK(XRectInRegion(a, 1, 1, 2, 2) == RectangleIn,
          "XRectInRegion in failed");
    CHECK(XRectInRegion(a, 8, 8, 8, 8) == RectanglePart,
          "XRectInRegion part failed");
    CHECK(XRectInRegion(a, 20, 20, 1, 1) == RectangleOut,
          "XRectInRegion out failed");

    CHECK(XUnionRegion(a, b, out), "XUnionRegion failed");
    XRectangle clip;
    CHECK(XClipBox(out, &clip), "XClipBox failed");
    CHECK(clip.x == 0 && clip.y == 0 && clip.width == 15 && clip.height == 10,
          "XUnionRegion clip box wrong");

    CHECK(XIntersectRegion(a, b, out), "XIntersectRegion failed");
    CHECK(XClipBox(out, &clip), "XClipBox intersect failed");
    CHECK(clip.x == 5 && clip.y == 0 && clip.width == 5 && clip.height == 10,
          "XIntersectRegion clip box wrong");

    CHECK(XSubtractRegion(a, b, out), "XSubtractRegion failed");
    CHECK(XClipBox(out, &clip), "XClipBox subtract failed");
    CHECK(clip.x == 0 && clip.y == 0 && clip.width == 5 && clip.height == 10,
          "XSubtractRegion clip box wrong");

    CHECK(XXorRegion(a, b, out), "XXorRegion failed");
    CHECK(XPointInRegion(out, 2, 2) && !XPointInRegion(out, 7, 2) &&
              XPointInRegion(out, 12, 2),
          "XXorRegion membership wrong");

    CHECK(XOffsetRegion(out, 10, 5), "XOffsetRegion failed");
    CHECK(XPointInRegion(out, 12, 7), "XOffsetRegion did not move region");
    CHECK(XShrinkRegion(out, 1, 1), "XShrinkRegion failed");
    CHECK(!XPointInRegion(out, 10, 5), "XShrinkRegion did not shrink edge");

    Region copy = XCreateRegion();
    CHECK(copy != NULL, "copy XCreateRegion failed");
    CHECK(XUnionRegion(a, a, copy), "copy via XUnionRegion failed");
    CHECK(XEqualRegion(a, copy), "XEqualRegion failed for identical regions");
    CHECK(!XEqualRegion(a, b), "XEqualRegion accepted different regions");

    CHECK(XUnionRegion(a, a, copy), "clone via XUnionRegion failed");
    CHECK(XOffsetRegion(copy, 4, -2), "translate clone failed");
    BOX translated[] = {{4, 14, -2, 8}};
    CHECK(check_region_boxes(copy, translated, 1),
          "translated public boxes wrong");
    CHECK(XPointInRegion(copy, 4, -2) && !XPointInRegion(copy, 14, 8),
          "translated half-open membership wrong");

    Region full = XCreateRegion();
    Region cut = XCreateRegion();
    CHECK(full != NULL && cut != NULL, "photon Region allocation failed");
    CHECK(add_region_rect(full, 0, 0, 10, 10), "full rect add failed");
    CHECK(add_region_rect(cut, 3, 3, 4, 4), "center cut add failed");
    CHECK(XSubtractRegion(full, cut, out), "center subtract failed");
    BOX centerBoxes[] = {
        {0, 10, 0, 3},
        {0, 3, 3, 7},
        {7, 10, 3, 7},
        {0, 10, 7, 10},
    };
    CHECK(check_region_boxes(out, centerBoxes, 4),
          "center subtract boxes wrong");
    CHECK(XPointInRegion(out, 1, 1) && !XPointInRegion(out, 4, 4) &&
              XPointInRegion(out, 8, 4),
          "center subtract membership wrong");

    XDestroyRegion(cut);
    cut = XCreateRegion();
    CHECK(cut != NULL, "corner cut Region allocation failed");
    CHECK(add_region_rect(cut, 0, 0, 4, 4), "corner cut add failed");
    CHECK(XSubtractRegion(full, cut, out), "corner subtract failed");
    BOX cornerBoxes[] = {
        {4, 10, 0, 4},
        {0, 10, 4, 10},
    };
    CHECK(check_region_boxes(out, cornerBoxes, 2),
          "corner subtract boxes wrong");

    CHECK(XSubtractRegion(full, full, out), "full cover subtract failed");
    CHECK(XEmptyRegion(out), "full cover subtract left region non-empty");
    CHECK(check_region_boxes(out, NULL, 0), "empty public boxes wrong");

    XDestroyRegion(cut);
    cut = XCreateRegion();
    CHECK(cut != NULL, "non-overlap cut Region allocation failed");
    CHECK(add_region_rect(cut, 20, 0, 4, 4), "non-overlap cut add failed");
    CHECK(XSubtractRegion(full, cut, out), "non-overlap subtract failed");
    BOX fullBox[] = {{0, 10, 0, 10}};
    CHECK(check_region_boxes(out, fullBox, 1), "non-overlap changed region");

    CHECK(XIntersectRegion(full, cut, out), "non-overlap intersect failed");
    CHECK(XEmptyRegion(out), "non-overlap intersect was not empty");
    CHECK(check_region_boxes(out, NULL, 0),
          "non-overlap intersect public boxes wrong");

    CHECK(add_region_rect(out, 0, 0, 0, 10), "zero width add failed");
    CHECK(add_region_rect(out, 0, 0, 10, 0), "zero height add failed");
    CHECK(XEmptyRegion(out), "zero-size rectangles produced a region");
    CHECK(check_region_boxes(out, NULL, 0), "zero-size public boxes wrong");

    Region left = XCreateRegion();
    Region right = XCreateRegion();
    CHECK(left != NULL && right != NULL, "adjacent Region allocation failed");
    CHECK(add_region_rect(left, 0, 0, 5, 10), "left rect add failed");
    CHECK(add_region_rect(right, 5, 0, 5, 10), "right rect add failed");
    CHECK(XIntersectRegion(left, right, out), "shared-edge intersect failed");
    CHECK(XEmptyRegion(out), "shared-edge rectangles intersected");
    CHECK(XUnionRegion(left, right, out), "horizontal coalesce failed");
    CHECK(check_region_boxes(out, fullBox, 1),
          "horizontal coalesce boxes wrong");
    CHECK(XUnionRegion(left, right, left), "in-place union failed");
    CHECK(check_region_boxes(left, fullBox, 1), "in-place union boxes wrong");

    Region top = XCreateRegion();
    Region bottom = XCreateRegion();
    CHECK(top != NULL && bottom != NULL, "vertical Region allocation failed");
    CHECK(add_region_rect(top, 0, 0, 10, 5), "top rect add failed");
    CHECK(add_region_rect(bottom, 0, 5, 10, 5), "bottom rect add failed");
    CHECK(XUnionRegion(top, bottom, out), "vertical coalesce failed");
    CHECK(check_region_boxes(out, fullBox, 1), "vertical coalesce boxes wrong");

    Region aliasFull = XCreateRegion();
    Region aliasCut = XCreateRegion();
    CHECK(aliasFull != NULL && aliasCut != NULL,
          "alias Region allocation failed");
    CHECK(add_region_rect(aliasFull, 0, 0, 10, 10), "alias full add failed");
    CHECK(add_region_rect(aliasCut, 3, 3, 4, 4), "alias cut add failed");
    CHECK(XSubtractRegion(aliasFull, aliasCut, aliasFull),
          "in-place subtract failed");
    CHECK(check_region_boxes(aliasFull, centerBoxes, 4),
          "in-place subtract boxes wrong");
    CHECK(XIntersectRegion(aliasFull, full, aliasFull),
          "in-place intersect failed");
    CHECK(check_region_boxes(aliasFull, centerBoxes, 4),
          "in-place intersect boxes wrong");

    XPoint triangle[] = {{0, 0}, {6, 0}, {0, 6}};
    Region polygon = XPolygonRegion(triangle, 3, EvenOddRule);
    CHECK(polygon != NULL, "XPolygonRegion failed");
    CHECK(XPointInRegion(polygon, 1, 1),
          "XPolygonRegion missed interior point");
    CHECK(!XPointInRegion(polygon, 5, 5),
          "XPolygonRegion accepted exterior point");
    XDestroyRegion(polygon);

    XDestroyRegion(bottom);
    XDestroyRegion(top);
    XDestroyRegion(aliasCut);
    XDestroyRegion(aliasFull);
    XDestroyRegion(right);
    XDestroyRegion(left);
    XDestroyRegion(cut);
    XDestroyRegion(full);
    XDestroyRegion(copy);
    XDestroyRegion(out);
    XDestroyRegion(b);
    XDestroyRegion(a);
    return 1;
}

static int test_send_event_propagation(Display *display)
{
    Window root = DefaultRootWindow(display);
    Window ancestor = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    Window parent =
        XCreateSimpleWindow(display, ancestor, 0, 0, 16, 16, 0, 0, 0);
    Window child = XCreateSimpleWindow(display, parent, 0, 0, 8, 8, 0, 0, 0);
    CHECK(ancestor != None && parent != None && child != None,
          "could not create SendEvent propagation windows");

    XSetWindowAttributes barrier = {.do_not_propagate_mask = ButtonPressMask};
    XChangeWindowAttributes(display, child, CWDontPropagate, &barrier);
    barrier.do_not_propagate_mask = ButtonReleaseMask;
    XChangeWindowAttributes(display, parent, CWDontPropagate, &barrier);

    /* ClientMessage has no intrinsic selection mask. The request supplies the
     * filter, and its surviving bits carry across every hop.
     */
    const long buttons = ButtonPressMask | ButtonReleaseMask;
    const struct {
        const char *name;
        Bool propagate;
        long sendMask;
        long childMask;
        long parentMask;
        long ancestorMask;
        Bool delivered;
    } cases[] = {
        {"blocked caller mask", True, ButtonPressMask, 0, ButtonPressMask, 0,
         False},
        {"blocked bit cannot select parent", True, buttons, 0, ButtonPressMask,
         0, False},
        {"surviving bit selects parent before its barrier", True, buttons, 0,
         ButtonReleaseMask, 0, True},
        {"successive barriers exhaust the mask", True, buttons, 0, 0, buttons,
         False},
        {"unblocked bit reaches ancestor", True, buttons | KeyPressMask, 0, 0,
         KeyPressMask, True},
        {"destination selection precedes its barrier", True, ButtonPressMask,
         ButtonPressMask, 0, 0, True},
        {"ancestor selection requires propagation", False, ButtonReleaseMask, 0,
         ButtonReleaseMask, 0, False},
        {"zero mask reaches destination", True, NoEventMask, 0, 0, 0, True},
    };
    Atom message =
        XInternAtom(display, "_LIBX11_COMPAT_TEST_SEND_EVENT", False);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        XSelectInput(display, child, cases[i].childMask);
        XSelectInput(display, parent, cases[i].parentMask);
        XSelectInput(display, ancestor, cases[i].ancestorMask);

        XEvent event = make_event(ClientMessage, child);
        event.xclient.message_type = message;
        event.xclient.data.l[0] = (long) i + 1;
        CHECK(XSendEvent(display, child, cases[i].propagate, cases[i].sendMask,
                         &event),
              "XSendEvent failed");
        XSync(display, False);
        XEvent received;
        CHECK(XCheckTypedEvent(display, ClientMessage, &received) ==
                  cases[i].delivered,
              cases[i].name);
        if (cases[i].delivered) {
            CHECK(received.xclient.send_event &&
                      received.xclient.window == child &&
                      received.xclient.message_type == message &&
                      received.xclient.format == 32 &&
                      received.xclient.data.l[0] == (long) i + 1,
                  "XSendEvent altered the ClientMessage payload");
            CHECK(!XCheckTypedEvent(display, ClientMessage, &received),
                  "XSendEvent queued a duplicate ClientMessage");
        }
    }
    XDestroyWindow(display, ancestor);
    return 1;
}

static int test_events(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(window != None, "XCreateSimpleWindow returned None");

    XSelectInput(display, window, ExposureMask);
    XMapWindow(display, window);
    SDL_Renderer *renderer;
    GET_RENDERER(window, renderer);
    CHECK(renderer, "mapped window renderer was not available");
    XEvent out;
    int mapExposeCount = 0;
    while (XCheckWindowEvent(display, window, ExposureMask, &out)) {
        CHECK(out.type == Expose && out.xexpose.count == 0,
              "map Expose had unexpected type/count");
        mapExposeCount++;
    }
    CHECK(mapExposeCount == 1, "XMapWindow posted duplicate Expose events");
    while (XCheckWindowEvent(display, window, ExposureMask, &out)) {
    }
    CHECK(XClearArea(display, window, 3, 4, 0, 0, True), "XClearArea failed");
    CHECK(XCheckWindowEvent(display, window, ExposureMask, &out),
          "XClearArea did not generate Expose");
    CHECK(out.xexpose.x == 3 && out.xexpose.y == 4 && out.xexpose.width == 29 &&
              out.xexpose.height == 28,
          "XClearArea Expose rectangle was incorrect");
    Window clipChild =
        XCreateSimpleWindow(display, window, 10, 10, 8, 8, 0, 0, 0);
    CHECK(clipChild != None, "exposure clipping child creation failed");
    XSelectInput(display, clipChild, ExposureMask);
    CHECK(XMapWindow(display, clipChild), "exposure clipping child map failed");
    while (XCheckTypedWindowEvent(display, clipChild, Expose, &out)) {
    }
    CHECK(XClearArea(display, window, 12, 13, 10, 10, True),
          "XClearArea clipping case failed");
    CHECK(!XCheckTypedWindowEvent(display, clipChild, Expose, &out),
          "XClearArea exposed a child it did not touch");
    /* The 10x10 area less the 6x5 corner under the child. */
    int clearedArea = 0, lastCount = -1;
    while (XCheckTypedWindowEvent(display, window, Expose, &out)) {
        clearedArea += out.xexpose.width * out.xexpose.height;
        CHECK(lastCount == -1 || out.xexpose.count == lastCount - 1,
              "XClearArea Expose counts did not count down");
        lastCount = out.xexpose.count;
    }
    CHECK(lastCount == 0, "XClearArea Expose run did not end at count 0");
    CHECK(clearedArea == 100 - 6 * 5,
          "XClearArea Expose did not cover just the uncovered area");
    while (XCheckTypedWindowEvent(display, window, Expose, &out)) {
    }

    Window restackLower =
        XCreateSimpleWindow(display, window, 1, 1, 10, 10, 0, 0, 0);
    CHECK(restackLower != None, "restack lower child creation failed");
    Window restackUpper =
        XCreateSimpleWindow(display, window, 5, 5, 10, 10, 0, 0, 0);
    CHECK(restackUpper != None, "restack upper child creation failed");
    XSelectInput(display, restackLower, ExposureMask);
    CHECK(XMapWindow(display, restackLower), "restack lower child map failed");
    CHECK(XMapWindow(display, restackUpper), "restack upper child map failed");
    while (XCheckTypedWindowEvent(display, restackLower, Expose, &out)) {
    }
    GC restackGc = XCreateGC(display, restackLower, 0, NULL);
    CHECK(restackGc != NULL, "restack GC creation failed");
    CHECK(XDrawLine(display, restackLower, restackGc, 0, 0, 9, 9),
          "covered lower child draw failed");
    CHECK(XRaiseWindow(display, restackLower), "restack raise failed");
    CHECK(XCheckTypedWindowEvent(display, restackLower, Expose, &out),
          "restack did not expose newly uncovered child pixels");
    CHECK(out.xexpose.x == 4 && out.xexpose.y == 4 && out.xexpose.width == 6 &&
              out.xexpose.height == 6,
          "restack Expose rectangle was not newly uncovered child area");
    while (XCheckTypedWindowEvent(display, restackLower, Expose, &out)) {
    }
    XFreeGC(display, restackGc);
    CHECK(XDestroyWindow(display, restackUpper),
          "restack upper child destroy failed");
    CHECK(XDestroyWindow(display, restackLower),
          "restack lower child destroy failed");
    while (XCheckTypedEvent(display, Expose, &out)) {
    }

    /* Drain any other events the window setup left queued (async map/configure
     * notifications from the shared SDL queue) so the ordering assertion below
     * sees exactly the send-event followed by the generated Expose, not a stale
     * event that happens to sit at the head.
     */
    while (XPending(display) > 0)
        XNextEvent(display, &out);

    /* XSendEvent's contract is sizeof(XEvent), so the buffer must be full-union
     * sized; passing a bare XClientMessageEvent triggers a
     * stack-buffer-overflow under ASan.
     */
    XEvent olderClient;
    memset(&olderClient, 0, sizeof(olderClient));
    olderClient.xclient.type = ClientMessage;
    olderClient.xclient.display = display;
    olderClient.xclient.window = window;
    olderClient.xclient.message_type = XA_STRING;
    olderClient.xclient.format = 32;
    olderClient.xclient.data.l[0] = 0x1234;
    CHECK(XSendEvent(display, window, False, NoEventMask, &olderClient),
          "event-order ClientMessage send failed");
    CHECK(XClearArea(display, window, 21, 22, 5, 6, True),
          "event-order XClearArea failed");
    XNextEvent(display, &out);
    CHECK(out.type == ClientMessage && out.xany.window == window,
          "generated Expose jumped ahead of older queued SDL event");
    XNextEvent(display, &out);
    CHECK(out.type == Expose && out.xany.window == window &&
              out.xexpose.x == 21 && out.xexpose.y == 22,
          "generated Expose was not delivered after older SDL event");

    GC parentDrawGc = XCreateGC(display, window, 0, NULL);
    CHECK(parentDrawGc != NULL, "parent child-overlap GC creation failed");
    unsigned long childPixel = pixel_at(display, clipChild, 4, 4);
    XSetForeground(display, parentDrawGc, childPixel ^ 0x00fffffful);
    CHECK(XDrawLine(display, window, parentDrawGc, 0, 14, 31, 14),
          "parent draw across child failed");
    /* ClipByChildren keeps the line off the child, so nothing needs repair. */
    CHECK(!XCheckTypedWindowEvent(display, clipChild, Expose, &out),
          "parent drawing across mapped child exposed the child");
    for (int row = 0; row < 8; row++)
        CHECK(pixel_at(display, clipChild, 4, row) == childPixel,
              "parent drawing overwrote a mapped child");

    Window unmaskedChild =
        XCreateSimpleWindow(display, window, 4, 4, 20, 20, 0, 0, 0);
    CHECK(unmaskedChild != None, "unmasked exposure child creation failed");
    Window nestedExposeChild =
        XCreateSimpleWindow(display, unmaskedChild, 6, 6, 8, 8, 0, 0, 0);
    CHECK(nestedExposeChild != None, "nested exposure child creation failed");
    XSelectInput(display, nestedExposeChild, ExposureMask);
    CHECK(XMapWindow(display, nestedExposeChild),
          "nested exposure child map failed");
    CHECK(XMapWindow(display, unmaskedChild),
          "unmasked exposure child map failed");
    while (XCheckTypedWindowEvent(display, nestedExposeChild, Expose, &out)) {
    }
    CHECK(XDrawLine(display, window, parentDrawGc, 0, 12, 31, 12),
          "parent draw across nested child failed");
    CHECK(!XCheckTypedWindowEvent(display, nestedExposeChild, Expose, &out),
          "parent drawing across nested child exposed the child");
    while (XCheckTypedWindowEvent(display, clipChild, Expose, &out)) {
    }
    CHECK(XDestroyWindow(display, unmaskedChild),
          "unmasked exposure child destroy failed");
    while (XCheckTypedEvent(display, Expose, &out)) {
    }

    XPoint framePolyline[] = {
        {0, 9},
        {31, 9},
        {31, 14},
        {0, 14},
    };
    CHECK(XDrawLines(display, window, parentDrawGc, framePolyline,
                     (int) (sizeof(framePolyline) / sizeof(framePolyline[0])),
                     CoordModeOrigin),
          "parent polyline across child failed");
    CHECK(!XCheckTypedWindowEvent(display, clipChild, Expose, &out),
          "parent polyline across mapped child exposed the child");
    XFreeGC(display, parentDrawGc);

    Window offsetWindow =
        XCreateSimpleWindow(display, root, 70, 80, 30, 30, 0, 0, 0);
    CHECK(offsetWindow != None, "offset exposure parent creation failed");
    Window offsetChild =
        XCreateSimpleWindow(display, offsetWindow, 4, 5, 10, 10, 0, 0, 0);
    CHECK(offsetChild != None, "offset exposure child creation failed");
    XSelectInput(display, offsetChild, ExposureMask);
    CHECK(XMapWindow(display, offsetChild),
          "offset exposure child map request failed");
    CHECK(XMapWindow(display, offsetWindow),
          "offset exposure parent map failed");
    CHECK(XCheckTypedWindowEvent(display, offsetChild, Expose, &out),
          "offset top-level map did not expose mapped child");
    CHECK(out.xexpose.x == 0 && out.xexpose.y == 0 && out.xexpose.width == 10 &&
              out.xexpose.height == 10,
          "offset child Expose was not child-local");
    while (XCheckTypedWindowEvent(display, offsetChild, Expose, &out)) {
    }

    int translatedX = -1;
    int translatedY = -1;
    Window translatedChild = None;
    CHECK(XTranslateCoordinates(display, offsetWindow, offsetWindow, 5, 16,
                                &translatedX, &translatedY, &translatedChild),
          "XTranslateCoordinates same-window failed");
    CHECK(translatedX == 5 && translatedY == 16,
          "XTranslateCoordinates same-window changed coordinates");
    CHECK(translatedChild == None,
          "XTranslateCoordinates returned child outside y bounds");
    CHECK(XTranslateCoordinates(display, offsetWindow, offsetWindow, 5, 6,
                                &translatedX, &translatedY, &translatedChild),
          "XTranslateCoordinates child lookup failed");
    CHECK(translatedX == 5 && translatedY == 6,
          "XTranslateCoordinates child lookup changed coordinates");
    CHECK(translatedChild == offsetChild,
          "XTranslateCoordinates did not return containing child");
    CHECK(XTranslateCoordinates(display, offsetChild, root, 2, 3, &translatedX,
                                &translatedY, &translatedChild),
          "XTranslateCoordinates child-to-root failed");
    CHECK(translatedX == 76 && translatedY == 88,
          "XTranslateCoordinates child-to-root used wrong absolute origin");
    CHECK(XTranslateCoordinates(display, root, offsetChild, 76, 88,
                                &translatedX, &translatedY, &translatedChild),
          "XTranslateCoordinates root-to-child failed");
    CHECK(translatedX == 2 && translatedY == 3,
          "XTranslateCoordinates root-to-child used wrong relative origin");

    Window lowerOverlap =
        XCreateSimpleWindow(display, offsetWindow, 6, 6, 8, 8, 0, 0, 0);
    CHECK(lowerOverlap != None, "lower overlap child creation failed");
    Window upperOverlap =
        XCreateSimpleWindow(display, offsetWindow, 8, 8, 8, 8, 0, 0, 0);
    CHECK(upperOverlap != None, "upper overlap child creation failed");
    CHECK(XMapWindow(display, lowerOverlap), "lower overlap child map failed");
    CHECK(XMapWindow(display, upperOverlap), "upper overlap child map failed");
    CHECK(XTranslateCoordinates(display, offsetWindow, offsetWindow, 9, 9,
                                &translatedX, &translatedY, &translatedChild),
          "XTranslateCoordinates overlap lookup failed");
    CHECK(translatedChild == upperOverlap,
          "XTranslateCoordinates did not return topmost child");
    XUnmapWindow(display, upperOverlap);
    CHECK(XTranslateCoordinates(display, offsetWindow, offsetWindow, 9, 9,
                                &translatedX, &translatedY, &translatedChild),
          "XTranslateCoordinates unmapped overlap lookup failed");
    CHECK(translatedChild == lowerOverlap,
          "XTranslateCoordinates returned an unmapped child");

    /* Tear the offsetWindow subtree down before the rest of the test reuses
     * `window` for unrelated checks; XDestroyWindow recursively frees
     * offsetChild, lowerOverlap, and upperOverlap.
     */
    XDestroyWindow(display, offsetWindow);

    Pixmap backgroundPixmap = XCreatePixmap(
        display, window, 4, 4, DefaultDepth(display, DefaultScreen(display)));
    CHECK(backgroundPixmap != None, "XCreatePixmap for background failed");
    CHECK(XSetWindowBackgroundPixmap(display, window, backgroundPixmap),
          "XSetWindowBackgroundPixmap failed");
    CHECK(XSetWindowBackgroundPixmap(display, window, (Pixmap) ParentRelative),
          "XSetWindowBackgroundPixmap ParentRelative failed");
    CHECK(XSetWindowBackgroundPixmap(display, window, None),
          "XSetWindowBackgroundPixmap None failed");
    while (XCheckTypedEvent(display, Expose, &out)) {
    }

    XEvent expose = make_event(Expose, window);
    XEvent client = make_event(ClientMessage, window);
    XSelectInput(display, window, NoEventMask);
    CHECK(XSendEvent(display, window, False, ExposureMask, &expose),
          "XSendEvent rejected unmatched Expose");
    CHECK(!XCheckTypedEvent(display, Expose, &out),
          "XSendEvent delivered Expose without selected ExposureMask");

    XSelectInput(display, window, ExposureMask);
    XSendEvent(display, window, False, ExposureMask, &expose);
    XSendEvent(display, window, False, 0, &client);

    CHECK(XCheckTypedEvent(display, ClientMessage, &out),
          "XCheckTypedEvent did not find ClientMessage");
    CHECK(out.type == ClientMessage && out.xany.window == window,
          "unexpected typed event");

    CHECK(XCheckWindowEvent(display, window, ExposureMask, &out),
          "XCheckWindowEvent did not preserve Expose");
    CHECK(out.type == Expose && out.xany.window == window,
          "unexpected window event");

    uint64_t exposeTaps = timelineCounter(TIMELINE_KIND_EXPOSE);
    XSendEvent(display, window, False, ExposureMask, &expose);
    XSendEvent(display, window, False, 0, &client);
    CHECK(XCheckTypedEvent(display, ClientMessage, &out),
          "XCheckTypedEvent did not find ClientMessage after Expose");
    CHECK(timelineCounter(TIMELINE_KIND_EXPOSE) == exposeTaps + 1,
          "deferred converted Expose was not tapped once");
    XNextEvent(display, &out);
    CHECK(out.type == Expose && out.xany.window == window,
          "XNextEvent did not preserve deferred Expose");
    CHECK(timelineCounter(TIMELINE_KIND_EXPOSE) == exposeTaps + 1,
          "deferred converted Expose was tapped twice");

    Window ignoredChild =
        XCreateSimpleWindow(display, window, 0, 0, 8, 8, 0, 0, 0);
    CHECK(ignoredChild != None, "child creation failed");
    CHECK(!XCheckTypedEvent(display, CreateNotify, &out),
          "CreateNotify was delivered without SubstructureNotifyMask");

    XSelectInput(display, window, ExposureMask | SubstructureNotifyMask);
    Window notifiedChild =
        XCreateSimpleWindow(display, window, 0, 0, 8, 8, 0, 0, 0);
    CHECK(notifiedChild != None, "notified child creation failed");
    CHECK(XCheckTypedWindowEvent(display, window, CreateNotify, &out),
          "CreateNotify was not delivered with SubstructureNotifyMask");
    CHECK(out.xcreatewindow.parent == window &&
              out.xcreatewindow.window == notifiedChild,
          "CreateNotify fields were incorrect");

    XSendEvent(display, window, False, ExposureMask, &expose);
    int queuedBeforePutBack = XEventsQueued(display, QueuedAlready);
    CHECK(XPutBackEvent(display, &client) == 0, "XPutBackEvent failed");
    CHECK(XEventsQueued(display, QueuedAlready) == queuedBeforePutBack + 1,
          "QueuedAlready double-counted put-back event");
    CHECK(XPending(display) > 0, "XPending did not see put-back event");
    XNextEvent(display, &out);
    CHECK(out.type == ClientMessage && out.xany.window == window,
          "XPutBackEvent did not place event at the head");
    XNextEvent(display, &out);
    CHECK(out.type == Expose && out.xany.window == window,
          "XPutBackEvent disturbed queued event order");

    XSendEvent(display, window, False, 0, &client);
    XNextEvent(display, &out);
    CHECK(out.type == ClientMessage && out.xany.window == window,
          "XNextEvent did not drain normal event after empty put-back check");
    CHECK(XPutBackEvent(display, &client) == 0,
          "XPutBackEvent deadlocked after empty put-back pop");
    XNextEvent(display, &out);
    CHECK(out.type == ClientMessage && out.xany.window == window,
          "post-empty-pop XPutBackEvent was not readable");

    XSendEvent(display, window, False, ExposureMask, &expose);
    CHECK(XCheckMaskEvent(display, ExposureMask, &out),
          "XCheckMaskEvent did not find Expose");
    CHECK(out.type == Expose && out.xany.window == window,
          "XCheckMaskEvent returned unexpected event");

    XSendEvent(display, window, False, ExposureMask, &expose);
    CHECK(XPeekEvent(display, &out) == 0, "XPeekEvent failed");
    CHECK(out.type == Expose && out.xany.window == window,
          "XPeekEvent returned unexpected event");
    CHECK(XCheckMaskEvent(display, ExposureMask, &out),
          "XPeekEvent removed the event");

    XSendEvent(display, window, False, ExposureMask, &expose);
    CHECK(XMaskEvent(display, ExposureMask, &out) == 0, "XMaskEvent failed");
    CHECK(out.type == Expose && out.xany.window == window,
          "XMaskEvent returned unexpected event");

    Window resetWindow =
        XCreateSimpleWindow(display, root, 40, 0, 24, 24, 0, 0, 0);
    CHECK(resetWindow != None, "reset coverage window creation failed");
    XSelectInput(display, window, ExposureMask | PointerMotionMask);
    XSelectInput(display, resetWindow, ExposureMask);
    CHECK(XMapWindow(display, resetWindow), "reset coverage map failed");
    while (XCheckTypedWindowEvent(display, window, Expose, &out)) {
    }
    while (XCheckTypedWindowEvent(display, resetWindow, Expose, &out)) {
    }
    SDL_Event resetEvent;
    SDL_zero(resetEvent);
    resetEvent.type = SDL_RENDER_DEVICE_RESET;
    SDL_PushEvent(&resetEvent);
    SDL_Event motionEvent;
    SDL_zero(motionEvent);
    motionEvent.type = SDL_MOUSEMOTION;
    motionEvent.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    motionEvent.motion.x = 3;
    motionEvent.motion.y = 4;
    SDL_PushEvent(&motionEvent);
    XNextEvent(display, &out);
    CHECK(out.type == Expose,
          "reset-induced Expose was not prioritized before normal input");
    CHECK(out.xany.window == window || out.xany.window == resetWindow,
          "reset-induced Expose used an unexpected window");
    SDL_FlushEvent(SDL_MOUSEMOTION);
    while (XPending(display)) {
        XNextEvent(display, &out);
    }

    SDL_zero(motionEvent);
    motionEvent.type = SDL_MOUSEMOTION;
    motionEvent.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    motionEvent.motion.x = 7;
    motionEvent.motion.y = 8;
    unsigned long requestBeforeMotion = XNextRequest(display);
    SDL_PushEvent(&motionEvent);
    XNextEvent(display, &out);
    CHECK(out.type == MotionNotify,
          "synthetic SDL motion did not convert to MotionNotify");
    CHECK(XNextRequest(display) == requestBeforeMotion,
          "internal event coordinate translation changed request serial");

    Uint32 presentType = SDL_RegisterEvents(1);
    CHECK(presentType != (Uint32) -1,
          "failed to register present wake test event");
    SDL_Event presentEvent;
    SDL_zero(presentEvent);
    presentEvent.type = presentType;
    presentEvent.user.code = PRESENT_EVENT_CODE;
    SDL_PushEvent(&presentEvent);
    SDL_zero(motionEvent);
    motionEvent.type = SDL_MOUSEMOTION;
    motionEvent.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    motionEvent.motion.x = 5;
    motionEvent.motion.y = 6;
    SDL_PushEvent(&motionEvent);
    XNextEvent(display, &out);
    CHECK(out.type == MotionNotify,
          "present wake was not deferred behind queued motion");
    CHECK(XEventsQueued(display, QueuedAfterReading) == 0,
          "deferred present wake left a phantom queued event");

    SDL_zero(resetEvent);
    resetEvent.type = SDL_RENDER_DEVICE_RESET;
    SDL_PushEvent(&resetEvent);
    CHECK(XCheckTypedWindowEvent(display, window, Expose, &out),
          "device reset did not expose first mapped top-level");
    CHECK(XCheckTypedWindowEvent(display, resetWindow, Expose, &out),
          "device reset did not expose second mapped top-level");
    while (XCheckTypedEvent(display, Expose, &out)) {
    }

    GC copyGc = XCreateGC(display, window, 0, NULL);
    CHECK(copyGc, "NoExpose GC creation failed");
    CHECK(XCopyArea(display, window, window, copyGc, 0, 0, 4, 4, 1, 1),
          "XCopyArea for NoExpose failed");
    CHECK(XCheckTypedEvent(display, NoExpose, &out),
          "XCopyArea did not generate NoExpose");
    CHECK(out.xnoexpose.drawable == window &&
              out.xnoexpose.major_code == X_CopyArea,
          "NoExpose fields were incorrect");
    CHECK(XCopyArea(display, window, window, copyGc, -1, 0, 4, 4, 0, 0),
          "XCopyArea for GraphicsExpose failed");
    CHECK(XCheckTypedEvent(display, GraphicsExpose, &out),
          "XCopyArea did not generate GraphicsExpose");
    CHECK(
        out.xgraphicsexpose.drawable == window && out.xgraphicsexpose.x == 0 &&
            out.xgraphicsexpose.y == 0 && out.xgraphicsexpose.width == 1 &&
            out.xgraphicsexpose.height == 4 &&
            out.xgraphicsexpose.major_code == X_CopyArea,
        "GraphicsExpose covered the copied pixels instead of the missing area");
    XFreeGC(display, copyGc);

    XSelectInput(display, root, ColormapChangeMask);
    CHECK(XInstallColormap(display,
                           DefaultColormap(display, DefaultScreen(display))),
          "XInstallColormap failed");
    CHECK(XCheckTypedWindowEvent(display, root, ColormapNotify, &out),
          "XInstallColormap did not generate ColormapNotify");
    CHECK(out.xcolormap.state == ColormapInstalled,
          "install ColormapNotify state was incorrect");
    CHECK(XUninstallColormap(display,
                             DefaultColormap(display, DefaultScreen(display))),
          "XUninstallColormap failed");
    CHECK(XCheckTypedWindowEvent(display, root, ColormapNotify, &out),
          "XUninstallColormap did not generate ColormapNotify");
    CHECK(out.xcolormap.state == ColormapUninstalled,
          "uninstall ColormapNotify state was incorrect");

    SDL_Event textEvent;
    set_text_input_event(&textEvent, "a");
    int queuedBeforeText = XEventsQueued(display, QueuedAlready);
    SDL_PushEvent(&textEvent);
    CHECK(XEventsQueued(display, QueuedAlready) == queuedBeforeText + 1,
          "side-queued SDL_TEXTINPUT was not reflected in X event accounting");
    CHECK(SDL_HasEvent(SDL_TEXTINPUT),
          "SDL_HasEvent did not see queued SDL_TEXTINPUT");
    SDL_FlushEvent(SDL_TEXTINPUT);
    CHECK(XEventsQueued(display, QueuedAlready) == queuedBeforeText,
          "flushed SDL_TEXTINPUT left stale X event accounting");
    CHECK(!SDL_HasEvent(SDL_TEXTINPUT),
          "SDL_FlushEvent did not remove queued SDL_TEXTINPUT");
    SDL_PushEvent(&textEvent);
    SDL_Event peepedTextEvent;
    SDL_zero(peepedTextEvent);
    CHECK(SDL_PeepEvents(&peepedTextEvent, 1, SDL_GETEVENT, SDL_TEXTINPUT,
                         SDL_TEXTINPUT) == 1,
          "SDL_PeepEvents did not return queued SDL_TEXTINPUT");
    CHECK(XEventsQueued(display, QueuedAlready) == queuedBeforeText,
          "peeped SDL_TEXTINPUT left stale X event accounting");
    CHECK(peepedTextEvent.type == SDL_TEXTINPUT,
          "SDL_PeepEvents returned the wrong text event type");
    CHECK(strcmp(peepedTextEvent.text.text, "a") == 0,
          "SDL_PeepEvents returned the wrong text payload");
    SDL_PushEvent(&textEvent);
    CHECK(XEventsQueued(display, QueuedAlready) == queuedBeforeText + 1,
          "side-queued SDL_TEXTINPUT was not reflected before wait");
    SDL_Event waitedTextEvent;
    SDL_zero(waitedTextEvent);
    CHECK(SDL_WaitEvent(&waitedTextEvent) == 1,
          "SDL_WaitEvent did not return queued SDL_TEXTINPUT");
    CHECK(XEventsQueued(display, QueuedAlready) == queuedBeforeText,
          "waited SDL_TEXTINPUT left stale X event accounting");
    CHECK(waitedTextEvent.type == SDL_TEXTINPUT,
          "SDL_WaitEvent returned the wrong text event type");
    CHECK(strcmp(waitedTextEvent.text.text, "a") == 0,
          "SDL_WaitEvent returned the wrong text payload");
    CHECK(!XCheckTypedEvent(display, KeyPress, &out),
          "SDL_TEXTINPUT was converted into a duplicate KeyPress");

    /* Wheel up -> ButtonPress + matching ButtonRelease for Button4. Real X11
     * always pairs wheel button events, so the conversion layer queues both;
     * the test must drain both so leftover Releases do not pollute the put-back
     * queue ahead of the crossing assertions further down.
     */
    SDL_Event wheelEvent;
    XSelectInput(display, window, ButtonPressMask | ButtonReleaseMask);
    SDL_zero(wheelEvent);
    wheelEvent.type = SDL_MOUSEWHEEL;
    wheelEvent.wheel.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    wheelEvent.wheel.y = 1;
    wheelEvent.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    SDL_PushEvent(&wheelEvent);
    CHECK(XCheckTypedEvent(display, ButtonPress, &out),
          "SDL_MOUSEWHEEL did not produce ButtonPress");
    CHECK(out.xbutton.button == Button4, "wheel-up did not map to Button4");
    CHECK(XCheckTypedEvent(display, ButtonRelease, &out),
          "SDL_MOUSEWHEEL did not produce paired ButtonRelease");
    CHECK(out.xbutton.button == Button4,
          "wheel-up ButtonRelease did not match Button4");

    SDL_zero(wheelEvent);
    wheelEvent.type = SDL_MOUSEWHEEL;
    wheelEvent.wheel.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    wheelEvent.wheel.y = -1;
    wheelEvent.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    SDL_PushEvent(&wheelEvent);
    CHECK(XCheckTypedEvent(display, ButtonPress, &out),
          "wheel-down did not produce ButtonPress");
    CHECK(out.xbutton.button == Button5, "wheel-down did not map to Button5");
    CHECK(XCheckTypedEvent(display, ButtonRelease, &out),
          "wheel-down did not produce paired ButtonRelease");
    CHECK(out.xbutton.button == Button5,
          "wheel-down ButtonRelease did not match Button5");

#if SDL_VERSION_ATLEAST(2, 0, 18)
    SDL_zero(wheelEvent);
    wheelEvent.type = SDL_MOUSEWHEEL;
    wheelEvent.wheel.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_SET_WHEEL_Y(&wheelEvent, 0.25f);
    wheelEvent.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    CHECK(convertEvent(display, &wheelEvent, &out, True) == -1,
          "fractional precise wheel delta converted directly");
    CHECK(!XCheckTypedEvent(display, ButtonPress, &out),
          "fractional precise wheel delta produced a full click");

    SDL_zero(wheelEvent);
    wheelEvent.type = SDL_MOUSEWHEEL;
    wheelEvent.wheel.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_SET_WHEEL_Y(&wheelEvent, 0.75f);
    wheelEvent.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    CHECK(convertEvent(display, &wheelEvent, &out, True) == -1,
          "accumulated precise wheel delta converted directly");
    CHECK(XCheckTypedEvent(display, ButtonPress, &out),
          "accumulated precise wheel delta did not produce ButtonPress");
    CHECK(out.xbutton.button == Button4,
          "accumulated precise wheel delta did not map to Button4");
    CHECK(XCheckTypedEvent(display, ButtonRelease, &out),
          "accumulated precise wheel delta did not produce ButtonRelease");
    CHECK(out.xbutton.button == Button4,
          "accumulated precise wheel ButtonRelease did not match Button4");
#endif

    SDL_Event hintMotion;
    SDL_zero(hintMotion);
    hintMotion.type = SDL_MOUSEMOTION;
    hintMotion.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    hintMotion.motion.x = 20;
    hintMotion.motion.y = 20;
    XSelectInput(display, window, PointerMotionMask);
    CHECK(convertEvent(display, &hintMotion, &out, True) == 0,
          "normal SDL motion did not convert");
    CHECK(out.xmotion.is_hint == NotifyNormal,
          "motion without PointerMotionHintMask used NotifyHint");
    XSelectInput(display, window, PointerMotionMask | PointerMotionHintMask);
    CHECK(convertEvent(display, &hintMotion, &out, True) == 0,
          "hint SDL motion did not convert");
    CHECK(out.xmotion.is_hint == NotifyHint,
          "motion with PointerMotionHintMask did not use NotifyHint");

    Window pointerParent =
        XCreateSimpleWindow(display, root, 0, 0, 80, 80, 0, 0, 0);
    CHECK(pointerParent != None, "pointer parent creation failed");
    Window pointerChild =
        XCreateSimpleWindow(display, pointerParent, 10, 12, 20, 22, 0, 0, 0);
    CHECK(pointerChild != None, "pointer child creation failed");
    XSelectInput(display, pointerChild,
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
    CHECK(XMapWindow(display, pointerChild), "pointer child map failed");
    CHECK(XMapWindow(display, pointerParent), "pointer parent map failed");
    while (XCheckTypedWindowEvent(display, pointerChild, Expose, &out)) {
    }

    XSelectInput(display, pointerChild, EnterWindowMask);
    SDL_Event enterOnlyMotion;
    SDL_zero(enterOnlyMotion);
    enterOnlyMotion.type = SDL_MOUSEMOTION;
    enterOnlyMotion.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(pointerParent)->sdlWindow);
    enterOnlyMotion.motion.x = 15;
    enterOnlyMotion.motion.y = 18;
    CHECK(convertEvent(display, &enterOnlyMotion, &out, True) != 0,
          "enter-only child unexpectedly received MotionNotify");
    CHECK(XCheckTypedWindowEvent(display, pointerChild, EnterNotify, &out),
          "enter-only child did not receive crossing event");
    CHECK(out.xcrossing.x == 5 && out.xcrossing.y == 6,
          "enter-only child crossing coordinates were not child-local");
    CHECK(!XCheckTypedWindowEvent(display, pointerChild, MotionNotify, &out),
          "enter-only child queued MotionNotify without selecting motion");

    XSelectInput(display, pointerChild, LeaveWindowMask);
    enterOnlyMotion.motion.x = 70;
    enterOnlyMotion.motion.y = 70;
    CHECK(convertEvent(display, &enterOnlyMotion, &out, True) != 0,
          "leave-only child unexpectedly received MotionNotify");
    CHECK(XCheckTypedWindowEvent(display, pointerChild, LeaveNotify, &out),
          "leave-only child did not receive crossing event");

    XSelectInput(display, pointerChild, EnterWindowMask | PointerMotionMask);
    enterOnlyMotion.motion.x = 15;
    enterOnlyMotion.motion.y = 18;
    CHECK(convertEvent(display, &enterOnlyMotion, &out, True) != 0,
          "crossing motion should be queued behind EnterNotify");
    XNextEvent(display, &out);
    CHECK(out.type == EnterNotify && out.xcrossing.window == pointerChild,
          "crossing motion did not deliver EnterNotify first");
    XNextEvent(display, &out);
    CHECK(out.type == MotionNotify && out.xmotion.window == pointerChild,
          "crossing motion did not deliver MotionNotify after EnterNotify");

    XSelectInput(display, pointerParent, EnterWindowMask | LeaveWindowMask);
    XSelectInput(display, pointerChild, EnterWindowMask | LeaveWindowMask);
    enterOnlyMotion.motion.x = 70;
    enterOnlyMotion.motion.y = 70;
    CHECK(convertEvent(display, &enterOnlyMotion, &out, True) != 0,
          "child-to-parent crossing unexpectedly produced MotionNotify");
    CHECK(XCheckTypedWindowEvent(display, pointerChild, LeaveNotify, &out),
          "child-to-parent crossing did not leave child");
    CHECK(out.xcrossing.detail == NotifyAncestor,
          "child-to-parent LeaveNotify did not use NotifyAncestor");
    CHECK(XCheckTypedWindowEvent(display, pointerParent, EnterNotify, &out),
          "child-to-parent crossing did not enter parent");
    CHECK(out.xcrossing.detail == NotifyInferior,
          "child-to-parent EnterNotify did not use NotifyInferior");

    enterOnlyMotion.motion.x = 15;
    enterOnlyMotion.motion.y = 18;
    CHECK(convertEvent(display, &enterOnlyMotion, &out, True) != 0,
          "parent-to-child crossing unexpectedly produced MotionNotify");
    CHECK(XCheckTypedWindowEvent(display, pointerParent, LeaveNotify, &out),
          "parent-to-child crossing did not leave parent");
    CHECK(out.xcrossing.detail == NotifyInferior,
          "parent-to-child LeaveNotify did not use NotifyInferior");
    CHECK(XCheckTypedWindowEvent(display, pointerChild, EnterNotify, &out),
          "parent-to-child crossing did not enter child");
    CHECK(out.xcrossing.detail == NotifyAncestor,
          "parent-to-child EnterNotify did not use NotifyAncestor");

    SDL_Event topLeave;
    SDL_zero(topLeave);
    XC_INIT_WINDOW_EVENT(&topLeave);
    topLeave.window.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(pointerParent)->sdlWindow);
    XC_SET_WINDOW_SUBEVENT(&topLeave, SDL_WINDOWEVENT_LEAVE);
    CHECK(convertEvent(display, &topLeave, &out, True) != 0,
          "top-level leave should queue child leave first");
    XNextEvent(display, &out);
    CHECK(out.type == LeaveNotify && out.xcrossing.window == pointerChild,
          "top-level leave did not deliver nested child LeaveNotify first");
    CHECK(out.xcrossing.x_root == 15 && out.xcrossing.y_root == 18,
          "nested child LeaveNotify did not preserve root coordinates");
    CHECK(out.xcrossing.x == 5 && out.xcrossing.y == 6,
          "nested child LeaveNotify did not preserve child-local coordinates");
    XNextEvent(display, &out);
    CHECK(out.type == LeaveNotify && out.xcrossing.window == pointerParent,
          "top-level leave did not deliver parent LeaveNotify after child");

    XSelectInput(display, pointerParent, NoEventMask);
    XSelectInput(
        display, pointerChild,
        ButtonPressMask | ButtonReleaseMask | PointerMotionMask | KeyPressMask);
    XSetInputFocus(display, pointerParent, RevertToParent, CurrentTime);

    SDL_Event buttonEvent;
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(pointerParent)->sdlWindow);
    buttonEvent.button.x = 14;
    buttonEvent.button.y = 17;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "SDL button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == pointerChild,
          "SDL button did not target containing child");
    CHECK(out.xbutton.x == 4 && out.xbutton.y == 5 &&
              out.xbutton.x_root == 14 && out.xbutton.y_root == 17,
          "SDL button coordinates were not child-local");
    CHECK((out.xbutton.state & Button1Mask) == 0,
          "ButtonPress state included the newly pressed button");
    Window buttonFocus = None;
    int buttonRevert = 0;
    XGetInputFocus(display, &buttonFocus, &buttonRevert);
    CHECK(buttonFocus == pointerParent,
          "ButtonPress changed keyboard focus without an XSetInputFocus call");

    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "SDL button release did not convert");
    CHECK(out.type == ButtonRelease && out.xbutton.window == pointerChild,
          "SDL button release did not target containing child");
    CHECK((out.xbutton.state & Button1Mask) != 0,
          "ButtonRelease state did not include the released button");

    Window offsetPointerParent =
        XCreateSimpleWindow(display, root, 90, 70, 80, 80, 0, 0, 0);
    CHECK(offsetPointerParent != None, "offset pointer parent creation failed");
    Window offsetPointerChild = XCreateSimpleWindow(
        display, offsetPointerParent, 10, 12, 20, 22, 0, 0, 0);
    CHECK(offsetPointerChild != None, "offset pointer child creation failed");
    XSelectInput(display, offsetPointerChild,
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
    CHECK(XMapWindow(display, offsetPointerChild),
          "offset pointer child map failed");
    CHECK(XMapWindow(display, offsetPointerParent),
          "offset pointer parent map failed");
    while (XCheckTypedWindowEvent(display, offsetPointerChild, Expose, &out)) {
    }
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    buttonEvent.button.x = 14;
    buttonEvent.button.y = 17;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "offset SDL button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerChild,
          "offset SDL button did not target containing child");
    CHECK(out.xbutton.root == SCREEN_WINDOW && out.xbutton.x_root == 104 &&
              out.xbutton.y_root == 87,
          "offset SDL button did not report root coordinates");
    CHECK(out.xbutton.x == 4 && out.xbutton.y == 5,
          "offset SDL button coordinates were not child-local");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "offset SDL button release did not convert");

    XSelectInput(display, offsetPointerParent, KeyPressMask);
    XSetInputFocus(display, offsetPointerParent, RevertToParent, CurrentTime);
    SDL_Event keyEvent;
    SDL_zero(keyEvent);
    keyEvent.type = SDL_KEYDOWN;
    keyEvent.key.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_DOWN);
    XC_EVENT_SET_KEYMOD(&keyEvent, 0);
    XC_EVENT_SET_KEY_PRESSED(&keyEvent, True);
    replayTargetRememberPointer(14, 17);
    CHECK(convertEvent(display, &keyEvent, &out, True) == 0,
          "offset SDL key did not convert");
    CHECK(out.type == KeyPress && out.xkey.window == offsetPointerParent,
          "offset SDL key did not target focused parent");
    CHECK(out.xkey.subwindow == offsetPointerChild,
          "offset SDL key did not report child under pointer as subwindow");
    XSetWindowAttributes keyBarrier = {.do_not_propagate_mask = KeyPressMask};
    CHECK(XChangeWindowAttributes(display, offsetPointerChild, CWDontPropagate,
                                  &keyBarrier),
          "could not set key propagation barrier");
    CHECK(convertEvent(display, &keyEvent, &out, True) == 0 &&
              out.xkey.window == offsetPointerParent &&
              out.xkey.subwindow == None,
          "explicit focus lost direct key delivery after propagation stopped");
    XSelectInput(display, offsetPointerParent, NoEventMask);
    CHECK(convertEvent(display, &keyEvent, &out, True) < 0,
          "unselected focus received a key after propagation stopped");
    XSetInputFocus(display, PointerRoot, RevertToParent, CurrentTime);
    CHECK(convertEvent(display, &keyEvent, &out, True) < 0,
          "key propagated through an unselected child with PointerRoot focus");
    XSetInputFocus(display, offsetPointerParent, RevertToParent, CurrentTime);
    keyBarrier.do_not_propagate_mask = NoEventMask;
    CHECK(XChangeWindowAttributes(display, offsetPointerChild, CWDontPropagate,
                                  &keyBarrier),
          "could not clear key propagation barrier");

    XSelectInput(display, offsetPointerChild, KeyPressMask);
    XSetInputFocus(display, offsetPointerChild, RevertToParent, CurrentTime);
    CHECK(XGrabKeyboard(display, offsetPointerParent, True, GrabModeAsync,
                        GrabModeAsync, CurrentTime) == GrabSuccess,
          "owner-events keyboard grab failed");
    CHECK(convertEvent(display, &keyEvent, &out, True) == 0,
          "owner-events keyboard grab key did not convert");
    CHECK(out.type == KeyPress && out.xkey.window == offsetPointerChild,
          "owner-events keyboard grab did not route through keyboard focus");
    CHECK(XUngrabKeyboard(display, CurrentTime),
          "owner-events keyboard ungrab failed");

    XSetInputFocus(display, offsetPointerChild, RevertToParent, CurrentTime);
    CHECK(XGrabKeyboard(display, offsetPointerParent, False, GrabModeAsync,
                        GrabModeAsync, CurrentTime) == GrabSuccess,
          "non-owner-events keyboard grab failed");
    CHECK(convertEvent(display, &keyEvent, &out, True) == 0,
          "non-owner-events keyboard grab key did not convert");
    CHECK(out.type == KeyPress && out.xkey.window == offsetPointerParent,
          "non-owner-events keyboard grab did not route to grab window");
    CHECK(XUngrabKeyboard(display, CurrentTime),
          "non-owner-events keyboard ungrab failed");
    XSelectInput(display, offsetPointerChild,
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask);

    Window outsideTop =
        XCreateSimpleWindow(display, root, 220, 70, 80, 80, 0, 0, 0);
    CHECK(outsideTop != None, "outside top-level creation failed");
    CHECK(XMapWindow(display, outsideTop), "outside top-level map failed");
    CHECK(XGrabPointer(display, offsetPointerParent, True,
                       ButtonPressMask | ButtonReleaseMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "outside active pointer grab failed");
    SDL_Event outsideMotion;
    SDL_zero(outsideMotion);
    outsideMotion.type = SDL_MOUSEMOTION;
    outsideMotion.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(outsideTop)->sdlWindow);
    outsideMotion.motion.x = 5;
    outsideMotion.motion.y = 7;
    CHECK(convertEvent(display, &outsideMotion, &out, True) < 0,
          "outside hover motion unexpectedly delivered an event");
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    buttonEvent.button.x = 79;
    buttonEvent.button.y = 40;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "outside grabbed button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerParent,
          "outside grabbed button did not route to grab window");
    CHECK(out.xbutton.x_root == 225 && out.xbutton.y_root == 77,
          "outside grabbed button did not preserve hover root coordinates");
    CHECK(out.xbutton.x == 135 && out.xbutton.y == 7,
          "outside grabbed button did not report outside grab-window coords");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "outside grabbed button release did not convert");
    CHECK(XUngrabPointer(display, CurrentTime),
          "outside active pointer ungrab failed");
    XDestroyWindow(display, outsideTop);

    Window replayTop =
        XCreateSimpleWindow(display, root, 220, 70, 80, 80, 0, 0, 0);
    CHECK(replayTop != None, "replay target top-level creation failed");
    XSelectInput(display, replayTop, ButtonPressMask | ButtonReleaseMask);
    CHECK(XMapWindow(display, replayTop), "replay target top-level map failed");
    CHECK(XGrabPointer(display, offsetPointerParent, True,
                       ButtonPressMask | ButtonReleaseMask, GrabModeSync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "replay active pointer grab failed");
    SDL_Event replayMotion = {
        .motion =
            {
                .windowID =
                    SDL_GetWindowID(GET_WINDOW_STRUCT(replayTop)->sdlWindow),
                .type = SDL_MOUSEMOTION,
                .x = 5,
                .y = 7,
            },
    };
    CHECK(convertEvent(display, &replayMotion, &out, True) < 0,
          "replay hover motion unexpectedly delivered an event");
    SDL_Event replayPress = {
        .button =
            {
                .windowID = SDL_GetWindowID(
                    GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow),
                .type = SDL_MOUSEBUTTONDOWN,
                .x = 79,
                .y = 40,
                .button = SDL_BUTTON_LEFT,
            },
    };
    CHECK(convertEvent(display, &replayPress, &out, True) == 0,
          "replay grabbed button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == replayTop,
          "owner-events grab did not deliver initial press to replay target");
    CHECK(XAllowEvents(display, ReplayPointer, CurrentTime),
          "ReplayPointer with cached press failed");
    CHECK(!mouseFrozen, "ReplayPointer with cached press did not thaw pointer");
    CHECK(getGrabbedPointerWindow() == None,
          "ReplayPointer with cached press did not release active grab");
    CHECK(XCheckTypedWindowEvent(display, replayTop, ButtonPress, &out),
          "ReplayPointer did not queue replayed active-grab press");
    CHECK(out.xbutton.x_root == 225 && out.xbutton.y_root == 77,
          "ReplayPointer replay used stale grabbed-window root coordinates");
    SDL_Event replayRelease = {
        .button =
            {
                .windowID =
                    SDL_GetWindowID(GET_WINDOW_STRUCT(replayTop)->sdlWindow),
                .type = SDL_MOUSEBUTTONUP,
                .x = 5,
                .y = 7,
                .button = SDL_BUTTON_LEFT,
            },
    };
    CHECK(convertEvent(display, &replayRelease, &out, True) == 0,
          "replay grabbed button release did not convert");
    XDestroyWindow(display, replayTop);

    Window unmappedCover = XCreateSimpleWindow(display, offsetPointerParent, 0,
                                               0, 80, 80, 0, 0, 0);
    CHECK(unmappedCover != None, "unmapped cover creation failed");
    XSelectInput(display, unmappedCover, ButtonPressMask);
    XSelectInput(display, offsetPointerChild,
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.x = 14;
    buttonEvent.button.y = 17;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "covered SDL button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerChild,
          "unmapped sibling stole pointer hit-test from visible child");
    CHECK(out.xbutton.subwindow == None,
          "button event reported an unmapped sibling as subwindow");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "covered SDL button release did not convert");

    CHECK(XGrabButton(display, Button1, AnyModifier, offsetPointerChild, False,
                      ButtonPressMask | ButtonReleaseMask, GrabModeAsync,
                      GrabModeAsync, None, None) == Success,
          "nested passive button grab failed");
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "nested passive-grab button press did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerChild,
          "nested passive grab did not activate on deepest child");
    CHECK(out.xbutton.subwindow == None,
          "nested passive grab reported unexpected subwindow");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "nested passive-grab button release did not convert");
    CHECK(out.type == ButtonRelease && out.xbutton.window == offsetPointerChild,
          "nested passive grab did not keep release on grab window");
    CHECK(XUngrabButton(display, Button1, AnyModifier, offsetPointerChild) ==
              Success,
          "nested passive button ungrab failed");

    CHECK(XGrabButton(display, Button1, AnyModifier, offsetPointerParent, False,
                      ButtonPressMask | ButtonReleaseMask, GrabModeAsync,
                      GrabModeAsync, None, None) == Success,
          "passive button grab failed");
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "passive-grab button press did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerParent,
          "passive button grab did not route press to grab window");
    CHECK(out.xbutton.subwindow == offsetPointerChild,
          "passive button grab did not preserve direct subwindow");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "passive-grab button release did not convert");
    CHECK(
        out.type == ButtonRelease && out.xbutton.window == offsetPointerParent,
        "passive button grab did not keep release on grab window");
    CHECK(XUngrabButton(display, Button1, AnyModifier, offsetPointerParent) ==
              Success,
          "passive button ungrab failed");
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "post-passive-ungrab button press did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerChild,
          "post-passive-ungrab press did not return to normal hit-testing");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "post-passive-ungrab button release did not convert");

    CHECK(XGrabButton(display, Button1, AnyModifier, offsetPointerParent, False,
                      ButtonPressMask | ButtonReleaseMask, GrabModeSync,
                      GrabModeAsync, None, None) == Success,
          "sync passive button grab failed");
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "sync passive-grab button press did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerParent,
          "sync passive button grab did not route press to grab window");
    CHECK(mouseFrozen, "sync passive button grab did not freeze pointer");
    CHECK(XAllowEvents(display, ReplayPointer, CurrentTime),
          "ReplayPointer failed for passive button grab");
    CHECK(!mouseFrozen, "ReplayPointer did not thaw pointer");
    CHECK(
        XCheckTypedWindowEvent(display, offsetPointerChild, ButtonPress, &out),
        "ReplayPointer did not replay passive grabbed press");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "post-ReplayPointer button release did not convert");
    CHECK(out.type == ButtonRelease && out.xbutton.window == offsetPointerChild,
          "ReplayPointer did not release passive button grab routing");
    CHECK(XUngrabButton(display, Button1, AnyModifier, offsetPointerParent) ==
              Success,
          "sync passive button ungrab failed");

    CHECK(XGrabButton(display, Button1, AnyModifier, offsetPointerParent, True,
                      ButtonReleaseMask, GrabModeSync, GrabModeAsync, None,
                      None) == Success,
          "Motif-style passive button grab failed");
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "Motif-style passive-grab button press did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerChild,
          "owner-events passive grab did not deliver press to selected child");
    CHECK(mouseFrozen, "Motif-style sync passive grab did not freeze pointer");
    CHECK(XGrabPointer(display, offsetPointerParent, True,
                       ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                       GrabModeSync, GrabModeAsync, None, None,
                       CurrentTime) == GrabSuccess,
          "XGrabPointer did not upgrade active passive grab");
    CHECK(mouseFrozen, "upgraded menu pointer grab did not preserve sync mode");
    CHECK(XUngrabPointer(display, CurrentTime),
          "upgraded menu pointer grab did not ungrab");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "Motif-style passive-grab button release did not convert");
    CHECK(XUngrabButton(display, Button1, AnyModifier, offsetPointerParent) ==
              Success,
          "Motif-style passive button ungrab failed");

    SDL_zero(hintMotion);
    hintMotion.type = SDL_MOUSEMOTION;
    hintMotion.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    hintMotion.motion.x = 14;
    hintMotion.motion.y = 17;
    XSelectInput(display, offsetPointerChild, Button1MotionMask);
    CHECK(convertEvent(display, &hintMotion, &out, True) < 0,
          "Button1MotionMask received motion with no held Button1");
    XSelectInput(display, offsetPointerChild,
                 ButtonPressMask | ButtonReleaseMask | Button1MotionMask);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "Button1Motion setup press did not convert");
    CHECK(convertEvent(display, &hintMotion, &out, True) == 0,
          "Button1MotionMask missed drag motion with held Button1");
    CHECK(out.type == MotionNotify && out.xmotion.window == offsetPointerChild,
          "Button1MotionMask drag targeted the wrong window");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "Button1Motion cleanup release did not convert");
    XSelectInput(display, offsetPointerChild,
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask);

    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(pointerParent)->sdlWindow);
    buttonEvent.button.x = 14;
    buttonEvent.button.y = 17;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, False) == 0,
          "SDL button probe did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == pointerChild,
          "SDL button probe targeted the wrong window");
    CHECK((out.xbutton.state & Button1Mask) == 0,
          "ButtonPress probe state included the newly pressed button");
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "SDL button delivery after probe did not convert");
    CHECK((out.xbutton.state & Button1Mask) == 0,
          "ButtonPress delivery observed state mutated by probe");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "SDL button release after probe did not convert");

    XSetWindowAttributes pointerBarrier = {
        .do_not_propagate_mask = ButtonPressMask | PointerMotionMask};
    Window pointerGrandchild = XCreateWindow(
        display, pointerChild, 3, 4, 6, 7, 0, CopyFromParent, InputOutput,
        CopyFromParent, CWDontPropagate, &pointerBarrier);
    CHECK(pointerGrandchild != None, "pointer grandchild creation failed");
    XWindowAttributes barrierAttrs;
    CHECK(XGetWindowAttributes(display, pointerGrandchild, &barrierAttrs) &&
              barrierAttrs.do_not_propagate_mask ==
                  pointerBarrier.do_not_propagate_mask,
          "create-time do-not-propagate mask did not round-trip");
    CHECK(XMapWindow(display, pointerGrandchild),
          "pointer grandchild map failed");
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(pointerParent)->sdlWindow);
    buttonEvent.button.x = 16;
    buttonEvent.button.y = 19;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, False) < 0,
          "button propagated through an unselected grandchild");
    XSelectInput(display, pointerGrandchild, ButtonPressMask);
    CHECK(convertEvent(display, &buttonEvent, &out, False) == 0 &&
              out.xbutton.window == pointerGrandchild,
          "propagation barrier suppressed a locally selected button");
    XSelectInput(display, pointerGrandchild, NoEventMask);
    SDL_zero(hintMotion);
    hintMotion.type = SDL_MOUSEMOTION;
    hintMotion.motion.windowID = buttonEvent.button.windowID;
    hintMotion.motion.x = buttonEvent.button.x;
    hintMotion.motion.y = buttonEvent.button.y;
    CHECK(convertEvent(display, &hintMotion, &out, False) < 0,
          "motion propagated through an unselected grandchild");
    XEvent sentButton = {0};
    sentButton.xbutton.type = ButtonPress;
    sentButton.xbutton.window = pointerGrandchild;
    CHECK(XSendEvent(display, pointerGrandchild, True, ButtonPressMask,
                     &sentButton) &&
              !XCheckTypedWindowEvent(display, pointerGrandchild, ButtonPress,
                                      &out),
          "sent button propagated through an unselected grandchild");
    pointerBarrier.do_not_propagate_mask = KeyPressMask;
    CHECK(XChangeWindowAttributes(display, pointerGrandchild, CWDontPropagate,
                                  &pointerBarrier),
          "could not change the grandchild propagation mask");
    CHECK(convertEvent(display, &buttonEvent, &out, False) == 0 &&
              out.xbutton.window == pointerChild,
          "unrelated key barrier suppressed a device button");
    CHECK(XSendEvent(display, pointerGrandchild, True, ButtonPressMask,
                     &sentButton) &&
              XCheckTypedWindowEvent(display, pointerGrandchild, ButtonPress,
                                     &out),
          "unrelated key barrier suppressed a sent button");
    pointerBarrier.do_not_propagate_mask = NoEventMask;
    CHECK(XChangeWindowAttributes(display, pointerGrandchild, CWDontPropagate,
                                  &pointerBarrier) &&
              XGetWindowAttributes(display, pointerGrandchild, &barrierAttrs) &&
              barrierAttrs.do_not_propagate_mask == NoEventMask,
          "clearing do-not-propagate mask did not round-trip");
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "SDL nested-child button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == pointerChild,
          "SDL nested-child button did not propagate to selected ancestor");
    CHECK(out.xbutton.subwindow == pointerGrandchild,
          "SDL nested-child button did not preserve direct subwindow");
    CHECK(out.xbutton.x == 6 && out.xbutton.y == 7 &&
              out.xbutton.x_root == 16 && out.xbutton.y_root == 19,
          "SDL nested-child button coordinates were not ancestor-local");
    CHECK((out.xbutton.state & Button1Mask) == 0,
          "nested ButtonPress state included the newly pressed button");

    hintMotion.motion.x = 18;
    hintMotion.motion.y = 21;
    resetPointerResolveDescentCount();
    CHECK(convertEvent(display, &hintMotion, &out, True) == 0,
          "SDL child motion did not convert");
    CHECK(pointerResolveDescentCount() == 1,
          "SDL child motion resolved pointer target more than once");
    CHECK(out.type == MotionNotify && out.xmotion.window == pointerChild,
          "SDL motion did not target containing child");
    CHECK(out.xmotion.x == 8 && out.xmotion.y == 9 &&
              out.xmotion.x_root == 18 && out.xmotion.y_root == 21,
          "SDL motion coordinates were not child-local");
    CHECK((out.xmotion.state & Button1Mask) != 0,
          "SDL drag motion did not include active Button1 state");

    hintMotion.motion.x = 17;
    hintMotion.motion.y = 20;
    CHECK(convertEvent(display, &hintMotion, &out, True) == 0,
          "SDL nested-child motion did not convert");
    CHECK(out.type == MotionNotify && out.xmotion.window == pointerChild,
          "SDL nested-child motion did not propagate to selected ancestor");
    CHECK(out.xmotion.subwindow == pointerGrandchild,
          "SDL nested-child motion did not preserve direct subwindow");
    CHECK(out.xmotion.x == 7 && out.xmotion.y == 8 &&
              out.xmotion.x_root == 17 && out.xmotion.y_root == 20,
          "SDL nested-child motion coordinates were not ancestor-local");

    buttonEvent.type = SDL_MOUSEBUTTONUP;
    buttonEvent.button.x = 70;
    buttonEvent.button.y = 70;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "SDL nested-child button release did not convert");
    CHECK(out.type == ButtonRelease && out.xbutton.window == pointerChild,
          "SDL nested-child release did not stay on active pointer window");
    CHECK(out.xbutton.subwindow == None,
          "SDL outside release incorrectly reported a direct subwindow");
    CHECK(out.xbutton.x == 60 && out.xbutton.y == 58 &&
              out.xbutton.x_root == 70 && out.xbutton.y_root == 70,
          "SDL outside release coordinates were not active-window-local");
    CHECK((out.xbutton.state & Button1Mask) != 0,
          "nested ButtonRelease state did not include released Button1");

    CHECK(convertEvent(display, &hintMotion, &out, True) == 0,
          "SDL post-release motion did not convert");
    CHECK((out.xmotion.state & Button1Mask) == 0,
          "SDL motion kept Button1 state after release");

    XSelectInput(display, pointerChild, Button1MotionMask);
    pointerBarrier.do_not_propagate_mask = PointerMotionMask;
    CHECK(XChangeWindowAttributes(display, pointerGrandchild, CWDontPropagate,
                                  &pointerBarrier),
          "could not set drag propagation barrier");
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.x = hintMotion.motion.x;
    buttonEvent.button.y = hintMotion.motion.y;
    CHECK(convertEvent(display, &buttonEvent, &out, True) < 0,
          "unselected drag press started an implicit grab");
    CHECK(convertEvent(display, &hintMotion, &out, True) < 0,
          "PointerMotion barrier let a held-button motion propagate");
    pointerBarrier.do_not_propagate_mask = NoEventMask;
    CHECK(XChangeWindowAttributes(display, pointerGrandchild, CWDontPropagate,
                                  &pointerBarrier) &&
              convertEvent(display, &hintMotion, &out, True) == 0 &&
              out.xmotion.window == pointerChild &&
              (out.xmotion.state & Button1Mask),
          "held-button motion did not propagate after clearing the barrier");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) < 0,
          "unselected drag release converted");
    XSelectInput(
        display, pointerChild,
        ButtonPressMask | ButtonReleaseMask | PointerMotionMask | KeyPressMask);

    Window stalePressWindow =
        XCreateSimpleWindow(display, root, 180, 0, 30, 30, 0, 0, 0);
    CHECK(stalePressWindow != None, "stale press window creation failed");
    XSelectInput(display, stalePressWindow,
                 ButtonPressMask | ButtonReleaseMask);
    CHECK(XMapWindow(display, stalePressWindow),
          "stale press window map failed");
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(stalePressWindow)->sdlWindow);
    buttonEvent.button.x = 5;
    buttonEvent.button.y = 5;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "stale press setup did not convert");
    CHECK(XDestroyWindow(display, stalePressWindow),
          "stale press window destroy failed");
    Window freshPressWindow =
        XCreateSimpleWindow(display, root, 220, 0, 30, 30, 0, 0, 0);
    CHECK(freshPressWindow != None, "fresh press window creation failed");
    XSelectInput(display, freshPressWindow,
                 ButtonPressMask | ButtonReleaseMask);
    CHECK(XMapWindow(display, freshPressWindow),
          "fresh press window map failed");
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(freshPressWindow)->sdlWindow);
    buttonEvent.button.x = 5;
    buttonEvent.button.y = 5;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "fresh press after destroyed active window did not convert");
    CHECK((out.xbutton.state & Button1Mask) == 0,
          "destroyed active window left Button1 stuck down");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "fresh cleanup release did not convert");

    XSelectInput(display, window, EnterWindowMask | LeaveWindowMask);
    SDL_Event crossingEvent;
    SDL_zero(crossingEvent);
    XC_INIT_WINDOW_EVENT(&crossingEvent);
    crossingEvent.window.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_SET_WINDOW_SUBEVENT(&crossingEvent, SDL_WINDOWEVENT_ENTER);
    CHECK(convertEvent(display, &crossingEvent, &out, True) == 0,
          "SDL window enter did not convert");
    CHECK(out.type == EnterNotify && out.xcrossing.mode == NotifyNormal,
          "SDL window enter crossing fields were incorrect");
    XC_SET_WINDOW_SUBEVENT(&crossingEvent, SDL_WINDOWEVENT_LEAVE);
    CHECK(convertEvent(display, &crossingEvent, &out, True) == 0,
          "SDL window leave did not convert");
    CHECK(out.type == LeaveNotify && out.xcrossing.mode == NotifyNormal,
          "SDL window leave crossing fields were incorrect");
    CHECK(XGrabPointer(display, window, False,
                       EnterWindowMask | LeaveWindowMask, GrabModeSync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "XGrabPointer failed");
    CHECK(mouseFrozen, "XGrabPointer did not freeze sync pointer mode");
    CHECK(XCheckTypedWindowEvent(display, window, EnterNotify, &out),
          "XGrabPointer did not post EnterNotify");
    CHECK(out.xcrossing.mode == NotifyGrab,
          "XGrabPointer EnterNotify used wrong mode");

    /* A second active grab by the same client is a regrab: it updates the
     * active grab instead of reporting AlreadyGrabbed.
     */
    CHECK(XGrabPointer(display, window, False,
                       ButtonPressMask | ButtonReleaseMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "same-client XGrabPointer regrab did not report GrabSuccess");
    CHECK(!mouseFrozen, "same-client XGrabPointer regrab did not thaw pointer");
    CHECK(getPointerGrabEventMask() == (ButtonPressMask | ButtonReleaseMask),
          "same-client XGrabPointer regrab did not update event mask");
    /* A grab on None or on a non-window must report BadWindow. */
    CHECK(XGrabPointer(display, None, False, 0, GrabModeAsync, GrabModeAsync,
                       None, None, CurrentTime) == BadWindow,
          "XGrabPointer(None) did not report BadWindow");
    CHECK(SDL_GetRelativeMouseMode() == SDL_FALSE,
          "XGrabPointer enabled SDL relative mouse mode");
    CHECK(XAllowEvents(display, SyncPointer, CurrentTime),
          "XAllowEvents(SyncPointer) failed");
    CHECK(!mouseFrozen, "SyncPointer did not thaw pointer freeze");
    CHECK(getGrabbedPointerWindow() == window,
          "SyncPointer released the active pointer grab");
    CHECK(XAllowEvents(display, AsyncPointer, CurrentTime),
          "XAllowEvents failed");
    CHECK(!mouseFrozen, "AsyncPointer did not keep pointer thawed");
    CHECK(XUngrabPointer(display, CurrentTime), "XUngrabPointer failed");
    CHECK(XCheckTypedWindowEvent(display, window, LeaveNotify, &out),
          "XUngrabPointer did not post LeaveNotify");
    CHECK(out.xcrossing.mode == NotifyUngrab,
          "XUngrabPointer LeaveNotify used wrong mode");

    CHECK(XGrabPointer(display, window, False, ButtonPressMask, GrabModeSync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "ReplayPointer active grab setup failed");
    CHECK(mouseFrozen,
          "ReplayPointer active grab setup did not freeze pointer");
    CHECK(XAllowEvents(display, ReplayPointer, CurrentTime),
          "ReplayPointer active grab failed");
    CHECK(!mouseFrozen, "ReplayPointer active grab did not thaw pointer");
    CHECK(getGrabbedPointerWindow() == window,
          "ReplayPointer released active grab without a cached press");
    CHECK(XUngrabPointer(display, CurrentTime),
          "ReplayPointer active grab cleanup failed");

    CHECK(XGrabPointer(display, window, False, ButtonPressMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "ReplayPointer async active grab setup failed");
    CHECK(!mouseFrozen, "ReplayPointer async active grab setup froze pointer");
    CHECK(XAllowEvents(display, ReplayPointer, CurrentTime),
          "ReplayPointer async active grab failed");
    CHECK(getGrabbedPointerWindow() == window,
          "ReplayPointer released async active pointer grab");
    CHECK(XUngrabPointer(display, CurrentTime),
          "ReplayPointer async active grab cleanup failed");

    Window viewableRequestedChild =
        XCreateSimpleWindow(display, window, 3, 4, 16, 16, 0, 0, 0);
    CHECK(viewableRequestedChild != None,
          "viewable MapRequested child creation failed");
    CHECK(XMapWindow(display, viewableRequestedChild),
          "viewable MapRequested child map failed");
    GET_WINDOW_STRUCT(viewableRequestedChild)->mapState = MapRequested;
    XWindowAttributes requestedAttrs;
    CHECK(
        XGetWindowAttributes(display, viewableRequestedChild, &requestedAttrs),
        "viewable MapRequested child attributes failed");
    CHECK(requestedAttrs.map_state == IsViewable,
          "test setup did not produce an effectively viewable child");
    CHECK(XGrabPointer(display, viewableRequestedChild, False, ButtonPressMask,
                       GrabModeAsync, GrabModeAsync, None, None,
                       CurrentTime) == GrabSuccess,
          "XGrabPointer rejected effectively viewable child");
    CHECK(XUngrabPointer(display, CurrentTime),
          "effectively viewable child pointer ungrab failed");

    XSelectInput(display, window, LeaveWindowMask);
    while (XCheckTypedWindowEvent(display, window, LeaveNotify, &out)) {
    }
    CHECK(XGrabPointer(display, window, False, LeaveWindowMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "regrab old-window pointer grab failed");
    while (XCheckTypedWindowEvent(display, window, EnterNotify, &out)) {
    }
    CHECK(XGrabPointer(display, viewableRequestedChild, False, ButtonPressMask,
                       GrabModeAsync, GrabModeAsync, None, None,
                       CurrentTime) == GrabSuccess,
          "regrab new-window pointer grab failed");
    CHECK(XCheckTypedWindowEvent(display, window, LeaveNotify, &out),
          "regrab did not notify old grab window");
    CHECK(out.xcrossing.mode == NotifyUngrab,
          "regrab old-window leave used wrong mode");
    CHECK(XUngrabPointer(display, CurrentTime),
          "regrab cleanup pointer ungrab failed");

    CHECK(XGrabPointer(display, pointerChild, False,
                       ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                       GrabModeAsync, GrabModeAsync, None, None,
                       CurrentTime) == GrabSuccess,
          "explicit pointer grab failed");
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    buttonEvent.button.x = 14;
    buttonEvent.button.y = 17;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "explicit-grab SDL button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == pointerChild,
          "explicit pointer grab did not route ButtonPress to grab window");
    CHECK(out.xbutton.x == 94 && out.xbutton.y == 75 &&
              out.xbutton.x_root == 104 && out.xbutton.y_root == 87,
          "explicit pointer grab ButtonPress coordinates were wrong");
    SDL_zero(hintMotion);
    hintMotion.type = SDL_MOUSEMOTION;
    hintMotion.motion.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    hintMotion.motion.x = 16;
    hintMotion.motion.y = 19;
    CHECK(convertEvent(display, &hintMotion, &out, True) == 0,
          "explicit-grab SDL motion did not convert");
    CHECK(out.type == MotionNotify && out.xmotion.window == pointerChild,
          "explicit pointer grab did not route MotionNotify to grab window");
    CHECK(out.xmotion.x == 96 && out.xmotion.y == 77 &&
              out.xmotion.x_root == 106 && out.xmotion.y_root == 89,
          "explicit pointer grab MotionNotify coordinates were wrong");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    buttonEvent.button.x = 16;
    buttonEvent.button.y = 19;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "explicit-grab SDL button release did not convert");
    CHECK(out.type == ButtonRelease && out.xbutton.window == pointerChild,
          "explicit pointer grab did not route ButtonRelease to grab window");
    CHECK(XUngrabPointer(display, CurrentTime),
          "explicit pointer ungrab failed");
    while (XCheckTypedWindowEvent(display, pointerChild, LeaveNotify, &out)) {
    }

    CHECK(XGrabPointer(display, pointerChild, False,
                       ButtonPressMask | ButtonReleaseMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "explicit pointer grab for ungrab-release failed");
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    buttonEvent.button.x = 14;
    buttonEvent.button.y = 17;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "explicit-grab press before ungrab did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == pointerChild,
          "explicit pointer grab before ungrab did not route to grab window");
    CHECK(XUngrabPointer(display, CurrentTime),
          "explicit pointer ungrab during button hold failed");
    while (XCheckTypedWindowEvent(display, pointerChild, LeaveNotify, &out)) {
    }
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "post-ungrab button release did not convert");
    CHECK(out.type == ButtonRelease && out.xbutton.window == offsetPointerChild,
          "post-ungrab release kept routing to stale grab window");
    CHECK((out.xbutton.state & Button1Mask) != 0,
          "post-ungrab release lost the held Button1 state");

    CHECK(XGrabPointer(display, pointerChild, True, ButtonPressMask,
                       GrabModeAsync, GrabModeAsync, None, None,
                       CurrentTime) == GrabSuccess,
          "owner-events pointer grab failed");
    SDL_zero(buttonEvent);
    buttonEvent.type = SDL_MOUSEBUTTONDOWN;
    buttonEvent.button.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(offsetPointerParent)->sdlWindow);
    buttonEvent.button.x = 14;
    buttonEvent.button.y = 17;
    buttonEvent.button.button = SDL_BUTTON_LEFT;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "owner-events grab SDL button did not convert");
    CHECK(out.type == ButtonPress && out.xbutton.window == offsetPointerChild,
          "owner-events pointer grab did not preserve normal owner routing");
    buttonEvent.type = SDL_MOUSEBUTTONUP;
    CHECK(convertEvent(display, &buttonEvent, &out, True) == 0,
          "owner-events grab SDL button release did not convert");
    CHECK(XUngrabPointer(display, CurrentTime),
          "owner-events pointer ungrab failed");
    while (XCheckTypedWindowEvent(display, pointerChild, LeaveNotify, &out)) {
    }

    /* CWOverrideRedirect must round-trip through XGetWindowAttributes. */
    XSetWindowAttributes ovAttrs;
    ovAttrs.override_redirect = True;
    XChangeWindowAttributes(display, window, CWOverrideRedirect, &ovAttrs);
    XWindowAttributes ovQuery;
    CHECK(XGetWindowAttributes(display, window, &ovQuery),
          "XGetWindowAttributes after CWOverrideRedirect failed");
    CHECK(ovQuery.override_redirect == True,
          "CWOverrideRedirect did not stick on the window");

    XSelectInput(display, window, StructureNotifyMask | ExposureMask);
    while (XCheckTypedWindowEvent(display, window, ConfigureNotify, &out)) {
    }
    while (XCheckTypedWindowEvent(display, window, Expose, &out)) {
    }
    unsigned long resizeRequest = XNextRequest(display);
    CHECK(XResizeWindow(display, window, 52, 41),
          "XResizeWindow for serial check failed");
    CHECK(XCheckTypedWindowEvent(display, window, ConfigureNotify, &out),
          "XResizeWindow did not post ConfigureNotify");
    CHECK(out.xconfigure.serial >= resizeRequest,
          "ConfigureNotify serial did not satisfy the triggering request");
    while (XCheckTypedWindowEvent(display, window, Expose, &out)) {
    }

    SDL_Event resizeEvent;
    SDL_zero(resizeEvent);
    XC_INIT_WINDOW_EVENT(&resizeEvent);
    XC_SET_WINDOW_SUBEVENT(&resizeEvent, SDL_WINDOWEVENT_RESIZED);
    resizeEvent.window.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    resizeEvent.window.data1 = 48;
    resizeEvent.window.data2 = 40;
    CHECK(convertEvent(display, &resizeEvent, &out, True) == 0,
          "SDL resize did not convert to ConfigureNotify");
    CHECK(out.type == ConfigureNotify && out.xconfigure.window == window,
          "SDL resize converted to the wrong X event");
    CHECK(out.xconfigure.width == 48 && out.xconfigure.height == 40,
          "ConfigureNotify did not report the SDL resize dimensions");
    CHECK(XCheckTypedWindowEvent(display, window, Expose, &out),
          "SDL resize did not post a full-window Expose");
    CHECK(out.xexpose.x == 0 && out.xexpose.y == 0 && out.xexpose.width == 48 &&
              out.xexpose.height == 40,
          "SDL resize Expose rectangle was incorrect");
    int textureWidth = 0;
    int textureHeight = 0;
    SDL_QueryTexture(GET_WINDOW_STRUCT(window)->sdlTexture, NULL, NULL,
                     &textureWidth, &textureHeight);
    CHECK(textureWidth == 48 && textureHeight == 40,
          "backing texture did not resize to SDL dimensions");

    /* HiDPI promotion is disabled. Fixed-size raw Xlib clients create/draw in
     * logical X dimensions, so promoting their backing to physical pixels
     * leaves their content in the top-left quadrant on Retina displays.
     */
    CHECK(!compatHiDpiPromoteToolkits(), "HiDPI promotion should default off");
    CHECK(GET_WINDOW_STRUCT(window)->hiDpiScaleX == 1.0 &&
              GET_WINDOW_STRUCT(window)->hiDpiScaleY == 1.0,
          "HiDPI scale should be 1.0 under the unit-test SDL driver");
    GC resizeGc = XCreateGC(display, window, 0, NULL);
    CHECK(resizeGc != NULL, "resize backing GC creation failed");
    CHECK(XSetForeground(display, resizeGc, 0xFFFF0000),
          "resize backing red foreground failed");
    CHECK(XFillRectangle(display, window, resizeGc, 0, 0, 12, 12),
          "resize backing stale fill failed");

    /* A resize that grows a dimension must wipe the subtree to background so no
     * stale pixels from the old (smaller) frame survive: exercise that path by
     * resizing larger than the current 48x40 backing. A same-size or shrinking
     * resize intentionally preserves the overlap-copied content (avoiding the
     * black flash during the macOS modal resize loop), so it is not the case
     * that guards this stale-pixel invariant.
     */
    resizeEvent.window.data1 = 52;
    resizeEvent.window.data2 = 44;
    CHECK(convertEvent(display, &resizeEvent, &out, True) == 0,
          "second SDL resize did not convert to ConfigureNotify");
    SDL_Renderer *resizeRenderer = NULL;
    GET_RENDERER(window, resizeRenderer);
    CHECK(resizeRenderer != NULL, "resize backing renderer lookup failed");
    SDL_Surface *resizeSurface = getRenderSurface(resizeRenderer);
    CHECK(resizeSurface != NULL, "resize backing readback failed");
    CHECK(!pixel_is_rgb(resizeSurface, 1, 1, 255, 0, 0),
          "top-level resize preserved stale backing pixels");
    SDL_FreeSurface(resizeSurface);
    XFreeGC(display, resizeGc);
    SDL_Event windowEvent;
    SDL_zero(windowEvent);
    XC_INIT_WINDOW_EVENT(&windowEvent);
    windowEvent.window.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_MOVED);
    windowEvent.window.data1 = 11;
    windowEvent.window.data2 = 12;
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL move did not convert to ConfigureNotify");
    XWindowAttributes movedWindowAttrs;
    CHECK(XGetWindowAttributes(display, window, &movedWindowAttrs),
          "XGetWindowAttributes after SDL move failed");
    CHECK(movedWindowAttrs.x == out.xconfigure.x &&
              movedWindowAttrs.y == out.xconfigure.y,
          "SDL move did not update window attributes");

    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_HIDDEN);
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL hidden did not convert to UnmapNotify");
    CHECK(expect_map_state(display, window, IsUnmapped),
          "SDL hidden did not update map state");
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_SHOWN);
    GET_WINDOW_STRUCT(window)->needsPresent = False;
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL shown did not convert to MapNotify");
    CHECK(expect_map_state(display, window, IsViewable),
          "SDL shown did not update map state");
    CHECK(GET_WINDOW_STRUCT(window)->needsPresent,
          "SDL shown did not request repaint of the mapped window");
    GET_WINDOW_STRUCT(window)->needsPresent = False;
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_EXPOSED);
    CHECK(convertEvent(display, &windowEvent, &out, True) < 0,
          "SDL exposed should be consumed internally");
    CHECK(GET_WINDOW_STRUCT(window)->needsPresent,
          "SDL exposed did not request repaint of the existing backing store");
    GET_WINDOW_STRUCT(window)->needsPresent = False;
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_MINIMIZED);
    CHECK(convertEvent(display, &windowEvent, &out, True) < 0,
          "SDL minimized should be consumed internally");
    CHECK(expect_map_state(display, window, IsUnmapped),
          "SDL minimized did not update map state");
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_RESTORED);
    CHECK(convertEvent(display, &windowEvent, &out, True) < 0,
          "SDL restored should be consumed internally");
    CHECK(expect_map_state(display, window, IsViewable),
          "SDL restored did not update map state");
    CHECK(GET_WINDOW_STRUCT(window)->needsPresent,
          "SDL restored did not request repaint of the existing backing store");
    while (XCheckTypedWindowEvent(display, window, Expose, &out)) {
    }

    /* A host focus-out/in cycle must not clobber a client XSetInputFocus that
     * targets a child widget. The SDL focus events name the top-level window;
     * adopting it would mis-route later keys to the parent. Regression for the
     * asymmetric FOCUS_GAINED path that used to overwrite the child focus.
     */
    Window focusKeepChild =
        XCreateSimpleWindow(display, window, 1, 1, 6, 6, 0, 0, 0);
    CHECK(focusKeepChild != None, "focus-keep child creation failed");
    XSetInputFocus(display, focusKeepChild, RevertToParent, CurrentTime);
    Window focusKeepResult = None;
    int focusKeepRevert = 0;
    XGetInputFocus(display, &focusKeepResult, &focusKeepRevert);
    CHECK(focusKeepResult == focusKeepChild,
          "XSetInputFocus did not target child before host focus cycle");
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_FOCUS_LOST);
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL focus lost did not convert to FocusOut");
    XGetInputFocus(display, &focusKeepResult, &focusKeepRevert);
    CHECK(focusKeepResult == focusKeepChild,
          "host focus loss on top-level cleared client child focus");
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_FOCUS_GAINED);
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL focus gained did not convert to FocusIn");
    XGetInputFocus(display, &focusKeepResult, &focusKeepRevert);
    CHECK(focusKeepResult == focusKeepChild,
          "host focus gain on top-level clobbered client child focus");
    CHECK(XDestroyWindow(display, focusKeepChild),
          "focus-keep child destroy failed");

    XSetInputFocus(display, window, RevertToParent, CurrentTime);
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_FOCUS_LOST);
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL focus lost on explicit top-level did not convert to FocusOut");
    XGetInputFocus(display, &focusKeepResult, &focusKeepRevert);
    CHECK(focusKeepResult == window,
          "host focus loss on top-level cleared explicit top-level focus");

    SDL_RaiseWindow(GET_WINDOW_STRUCT(window)->sdlWindow);
    XSetInputFocus(display, None, RevertToParent, CurrentTime);
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_FOCUS_GAINED);
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL focus gain after explicit None did not convert to FocusIn");
    XGetInputFocus(display, &focusKeepResult, &focusKeepRevert);
    CHECK(focusKeepResult == None,
          "host focus gain on top-level clobbered explicit None focus");
    SDL_Event focusNoneKey;
    SDL_zero(focusNoneKey);
    focusNoneKey.type = SDL_KEYDOWN;
    focusNoneKey.key.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_EVENT_SET_KEYSYM(&focusNoneKey, SDLK_a);
    XC_EVENT_SET_KEYMOD(&focusNoneKey, 0);
    XC_EVENT_SET_KEY_PRESSED(&focusNoneKey, True);
    CHECK(convertEvent(display, &focusNoneKey, &out, True) == 0,
          "SDL key after explicit None did not convert");
    XGetInputFocus(display, &focusKeepResult, &focusKeepRevert);
    CHECK(focusKeepResult == None, "SDL key clobbered explicit None focus");

    XSetInputFocus(display, (Window) PointerRoot, RevertToParent, CurrentTime);
    XC_SET_WINDOW_SUBEVENT(&windowEvent, SDL_WINDOWEVENT_FOCUS_GAINED);
    CHECK(convertEvent(display, &windowEvent, &out, True) == 0,
          "SDL focus gained after PointerRoot did not convert to FocusIn");
    XGetInputFocus(display, &focusKeepResult, &focusKeepRevert);
    CHECK(focusKeepResult == (Window) PointerRoot,
          "host focus gain on top-level clobbered PointerRoot focus");


    XDestroyWindow(display, window);
    XDestroyWindow(display, resetWindow);
    SDL_zero(resetEvent);
    resetEvent.type = SDL_RENDER_TARGETS_RESET;
    SDL_PushEvent(&resetEvent);
    CHECK(!XCheckTypedEvent(display, Expose, &out),
          "render reset with no top-level children posted Expose");
    XFreePixmap(display, backgroundPixmap);
    return 1;
}

/* Window-gravity moves and host-driven parent resizes. Split out of
 * test_events: CHECK returns on the first failure, so keeping these behind 1500
 * lines of unrelated assertions meant any earlier failure silently skipped
 * every one of them.
 */
static int test_event_window_gravity(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(window != None, "gravity: parent window creation failed");
    XSelectInput(display, window, ExposureMask | StructureNotifyMask);
    CHECK(XMapWindow(display, window), "gravity: parent map failed");
    XEvent out;
    while (XCheckWindowEvent(display, window, ExposureMask, &out)) {
    }

    Window gravityChild =
        XCreateSimpleWindow(display, window, 2, 3, 8, 8, 0, 0, 0);
    CHECK(gravityChild != None, "gravity child creation failed");
    XSetWindowAttributes gravityAttrs;
    memset(&gravityAttrs, 0, sizeof(gravityAttrs));
    gravityAttrs.win_gravity = EastGravity;
    CHECK(XChangeWindowAttributes(display, gravityChild, CWWinGravity,
                                  &gravityAttrs),
          "CWWinGravity XChangeWindowAttributes failed");
    XSelectInput(display, gravityChild, StructureNotifyMask);
    CHECK(XMapWindow(display, gravityChild), "XMapWindow gravity child failed");
    while (XCheckTypedWindowEvent(display, gravityChild, GravityNotify, &out)) {
    }
    XWindowAttributes parentBeforeGravity;
    XWindowAttributes childBeforeGravity;
    CHECK(XGetWindowAttributes(display, window, &parentBeforeGravity),
          "XGetWindowAttributes gravity parent failed");
    CHECK(XGetWindowAttributes(display, gravityChild, &childBeforeGravity),
          "XGetWindowAttributes gravity child before resize failed");
    CHECK(XResizeWindow(display, window, 56, 44), "parent resize failed");
    CHECK(XCheckTypedWindowEvent(display, gravityChild, GravityNotify, &out),
          "parent resize did not generate GravityNotify");
    CHECK(out.xgravity.event == gravityChild &&
              out.xgravity.window == gravityChild,
          "GravityNotify fields were incorrect");
    XWindowAttributes movedAttrs;
    CHECK(XGetWindowAttributes(display, gravityChild, &movedAttrs),
          "XGetWindowAttributes gravity child failed");
    int expectedGravityX =
        childBeforeGravity.x + 56 - parentBeforeGravity.width;
    int expectedGravityY =
        childBeforeGravity.y + (44 - parentBeforeGravity.height) / 2;
    CHECK(movedAttrs.x == expectedGravityX && movedAttrs.y == expectedGravityY,
          "window gravity did not move child before GravityNotify");

    /* A gravity-driven move generates GravityNotify only, never a
     * ConfigureNotify: the child's parent-relative geometry changed but it was
     * not reconfigured.
     */
    CHECK(!XCheckTypedWindowEvent(display, gravityChild, ConfigureNotify, &out),
          "gravity-moved child got spurious ConfigureNotify");

    Window gravityGrandchild =
        XCreateSimpleWindow(display, gravityChild, 1, 1, 4, 4, 0, 0, 0);
    CHECK(gravityGrandchild != None, "gravity grandchild creation failed");
    XSelectInput(display, gravityGrandchild,
                 StructureNotifyMask | ExposureMask);
    CHECK(XMapWindow(display, gravityGrandchild),
          "XMapWindow gravity grandchild failed");
    while (XCheckWindowEvent(display, gravityGrandchild,
                             StructureNotifyMask | ExposureMask, &out)) {
    }
    CHECK(XResizeWindow(display, window, 60, 44), "third parent resize failed");
    CHECK(XCheckTypedWindowEvent(display, gravityChild, GravityNotify, &out),
          "second parent resize did not move gravity child");

    /* The grandchild's geometry relative to its parent is unchanged, so it gets
     * neither GravityNotify nor ConfigureNotify. It is still exposed because a
     * top-level resize repaints the whole subtree.
     */
    CHECK(!XCheckTypedWindowEvent(display, gravityGrandchild, ConfigureNotify,
                                  &out),
          "unmoved grandchild got spurious ConfigureNotify");
    CHECK(!XCheckTypedWindowEvent(display, gravityGrandchild, GravityNotify,
                                  &out),
          "unmoved grandchild got spurious GravityNotify");
    CHECK(XCheckTypedWindowEvent(display, gravityGrandchild, Expose, &out),
          "top-level resize did not expose grandchild");

    Window stableChild =
        XCreateSimpleWindow(display, window, 2, 3, 8, 8, 0, 0, 0);
    CHECK(stableChild != None, "stable gravity child creation failed");
    XSelectInput(display, stableChild, StructureNotifyMask);
    CHECK(XMapWindow(display, stableChild), "XMapWindow stable child failed");
    while (XCheckWindowEvent(display, stableChild, StructureNotifyMask, &out)) {
    }
    CHECK(XResizeWindow(display, window, 64, 48),
          "second parent resize failed");
    CHECK(!XCheckTypedWindowEvent(display, stableChild, ConfigureNotify, &out),
          "NorthWestGravity child got spurious ConfigureNotify");
    CHECK(!XCheckTypedWindowEvent(display, stableChild, GravityNotify, &out),
          "NorthWestGravity child got spurious GravityNotify");
    while (XCheckTypedEvent(display, Expose, &out)) {
    }

    /* The XResizeWindow (configureWindow) path must also unmap UnmapGravity
     * children, with UnmapNotify.from_configure == True.
     */
    Window unmapGravityChild =
        XCreateSimpleWindow(display, window, 4, 4, 6, 6, 0, 0, 0);
    CHECK(unmapGravityChild != None, "unmap gravity child creation failed");
    XSetWindowAttributes unmapGravAttrs;
    memset(&unmapGravAttrs, 0, sizeof(unmapGravAttrs));
    unmapGravAttrs.win_gravity = UnmapGravity;
    CHECK(XChangeWindowAttributes(display, unmapGravityChild, CWWinGravity,
                                  &unmapGravAttrs),
          "unmap gravity CWWinGravity failed");
    XSelectInput(display, unmapGravityChild, StructureNotifyMask);
    CHECK(XMapWindow(display, unmapGravityChild),
          "XMapWindow unmap gravity child failed");
    while (XCheckWindowEvent(display, unmapGravityChild, StructureNotifyMask,
                             &out)) {
    }
    CHECK(XResizeWindow(display, window, 68, 48),
          "configure-path parent resize failed");
    CHECK(XCheckTypedWindowEvent(display, unmapGravityChild, UnmapNotify, &out),
          "XResizeWindow did not unmap UnmapGravity child");
    CHECK(out.xunmap.from_configure,
          "configure-path UnmapNotify.from_configure was not True");
    XWindowAttributes ugAttrs;
    CHECK(XGetWindowAttributes(display, unmapGravityChild, &ugAttrs),
          "unmap gravity child attrs failed");
    CHECK(ugAttrs.map_state == IsUnmapped,
          "UnmapGravity child still mapped after XResizeWindow");
    while (XCheckTypedEvent(display, Expose, &out)) {
    }

    Window moveClip =
        XCreateSimpleWindow(display, window, 0, 0, 20, 10, 0, 0, 0);
    CHECK(moveClip != None, "move expose clip window creation failed");
    Window moveChild =
        XCreateSimpleWindow(display, moveClip, 0, 0, 20, 30, 0, 0, 0);
    CHECK(moveChild != None, "move expose child window creation failed");
    XSelectInput(display, moveChild, ExposureMask);
    CHECK(XMapWindow(display, moveChild), "move expose child map failed");
    CHECK(XMapWindow(display, moveClip), "move expose clip map failed");
    while (XCheckTypedWindowEvent(display, moveChild, Expose, &out)) {
    }
    CHECK(XMoveWindow(display, moveChild, 0, -10),
          "move expose child move failed");
    CHECK(XCheckTypedWindowEvent(display, moveChild, Expose, &out),
          "moving clipped child did not expose newly visible area");
    CHECK(out.xexpose.x <= 0 && out.xexpose.y <= 10 &&
              out.xexpose.x + out.xexpose.width >= 20 &&
              out.xexpose.y + out.xexpose.height >= 20,
          "moving clipped child expose did not cover newly visible area");
    while (XCheckTypedEvent(display, Expose, &out)) {
    }

    /* Host-driven resize (the SDL RESIZED path, entered here through
     * postSyntheticWindowResize) must honor child win_gravity: the gravity
     * child gets GravityNotify only, and an unmoved child gets neither
     * GravityNotify nor ConfigureNotify. GravityNotify is never generated at
     * map time, so it cleanly attributes to this resize.
     */
    Window hostResizeWin =
        XCreateSimpleWindow(display, root, 0, 0, 40, 40, 0, 0, 0);
    CHECK(hostResizeWin != None, "host resize window creation failed");
    XSelectInput(display, hostResizeWin, StructureNotifyMask);
    CHECK(XMapWindow(display, hostResizeWin), "host resize window map failed");
    Window hostStillChild =
        XCreateSimpleWindow(display, hostResizeWin, 1, 1, 10, 10, 0, 0, 0);
    CHECK(hostStillChild != None, "host resize still child creation failed");
    XSelectInput(display, hostStillChild, StructureNotifyMask);
    CHECK(XMapWindow(display, hostStillChild),
          "host resize still child map failed");
    Window hostGravityChild =
        XCreateSimpleWindow(display, hostResizeWin, 2, 2, 6, 6, 0, 0, 0);
    CHECK(hostGravityChild != None,
          "host resize gravity child creation failed");
    XSetWindowAttributes hostGravAttrs;
    memset(&hostGravAttrs, 0, sizeof(hostGravAttrs));
    hostGravAttrs.win_gravity = EastGravity;
    CHECK(XChangeWindowAttributes(display, hostGravityChild, CWWinGravity,
                                  &hostGravAttrs),
          "host resize gravity CWWinGravity failed");
    XSelectInput(display, hostGravityChild, StructureNotifyMask);
    CHECK(XMapWindow(display, hostGravityChild),
          "host resize gravity child map failed");
    Window hostUnmapChild =
        XCreateSimpleWindow(display, hostResizeWin, 3, 3, 5, 5, 0, 0, 0);
    CHECK(hostUnmapChild != None, "host resize unmap child creation failed");
    XSetWindowAttributes hostUnmapAttrs;
    memset(&hostUnmapAttrs, 0, sizeof(hostUnmapAttrs));
    hostUnmapAttrs.win_gravity = UnmapGravity;
    CHECK(XChangeWindowAttributes(display, hostUnmapChild, CWWinGravity,
                                  &hostUnmapAttrs),
          "host resize unmap CWWinGravity failed");
    XSelectInput(display, hostUnmapChild, StructureNotifyMask);
    CHECK(XMapWindow(display, hostUnmapChild),
          "host resize unmap child map failed");
    while (XCheckWindowEvent(display, hostGravityChild, StructureNotifyMask,
                             &out)) {
    }
    while (
        XCheckWindowEvent(display, hostStillChild, StructureNotifyMask, &out)) {
    }
    while (
        XCheckWindowEvent(display, hostUnmapChild, StructureNotifyMask, &out)) {
    }
    postSyntheticWindowResize(display, hostResizeWin, 60, 40);
    CHECK(
        XCheckTypedWindowEvent(display, hostGravityChild, GravityNotify, &out),
        "host resize did not move gravity child");
    CHECK(!XCheckTypedWindowEvent(display, hostGravityChild, ConfigureNotify,
                                  &out),
          "host resize gravity child got spurious ConfigureNotify");
    CHECK(!XCheckTypedWindowEvent(display, hostStillChild, GravityNotify, &out),
          "host resize gave unmoved child a spurious GravityNotify");
    CHECK(
        !XCheckTypedWindowEvent(display, hostStillChild, ConfigureNotify, &out),
        "host resize gave unmoved child a spurious ConfigureNotify");

    /* UnmapGravity children are unmapped by the resize, with an UnmapNotify
     * whose from_configure is True (the unmap is a side effect of the resize).
     */
    CHECK(XCheckTypedWindowEvent(display, hostUnmapChild, UnmapNotify, &out),
          "host resize did not unmap UnmapGravity child");
    CHECK(out.xunmap.from_configure,
          "host resize UnmapNotify.from_configure was not True");
    XWindowAttributes unmapChildAttrs;
    CHECK(XGetWindowAttributes(display, hostUnmapChild, &unmapChildAttrs),
          "host resize unmap child attrs failed");
    CHECK(unmapChildAttrs.map_state == IsUnmapped,
          "UnmapGravity child still mapped after parent resize");
    XDestroyWindow(display, hostResizeWin);

    XDestroyWindow(display, window);
    return 1;
}

static int test_properties(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));

    /* _XSETTINGS_SETTINGS on the root window publishes a binary payload with at
     * least Gtk/FontName so GTK probes have real defaults.
     */
    Atom xs = XInternAtom(display, "_XSETTINGS_SETTINGS", False);
    CHECK(xs != None, "XInternAtom _XSETTINGS_SETTINGS failed");
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nItems = 0, bytesAfter = 0;
    unsigned char *data = NULL;
    int rc = XGetWindowProperty(display, root, xs, 0, 1024, False,
                                AnyPropertyType, &actualType, &actualFormat,
                                &nItems, &bytesAfter, &data);
    CHECK(rc == Success, "XGetWindowProperty _XSETTINGS_SETTINGS failed");
    CHECK(actualType == xs && actualFormat == 8 && nItems > 16,
          "_XSETTINGS_SETTINGS payload shape wrong");
    CHECK(data != NULL, "_XSETTINGS_SETTINGS payload missing");
    int found = 0;
    for (unsigned long i = 0; i + 11 < nItems; i++) {
        if (memcmp(data + i, "Gtk/FontName", 12) == 0) {
            found = 1;
            break;
        }
    }
    CHECK(found, "_XSETTINGS_SETTINGS missing Gtk/FontName");
    XFree(data);

    /* _MOTIF_WM_HINTS: synthesize a default reply when unset; return the stored
     * value verbatim once the client writes one.
     */
    Window window = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    Atom motif = XInternAtom(display, "_MOTIF_WM_HINTS", False);
    CHECK(motif != None, "XInternAtom for _MOTIF_WM_HINTS failed");
    data = NULL;
    nItems = 0;
    bytesAfter = 0;
    rc = XGetWindowProperty(display, window, motif, 0, 5, False,
                            AnyPropertyType, &actualType, &actualFormat,
                            &nItems, &bytesAfter, &data);
    CHECK(rc == Success, "XGetWindowProperty(_MOTIF_WM_HINTS) failed");
    CHECK(actualType == motif && actualFormat == 32 && nItems == 5,
          "synthesized _MOTIF_WM_HINTS has wrong shape");
    CHECK(data != NULL, "synthesized _MOTIF_WM_HINTS data missing");
    long *values = (long *) data;
    CHECK(values[0] != 0, "synthesized flags should be non-zero");
    XFree(data);

    long stored[5] = {0x7, 0x3, 0x5, 0x1, 0x0};
    XChangeProperty(display, window, motif, motif, 32, PropModeReplace,
                    (unsigned char *) stored, 5);
    data = NULL;
    nItems = 0;
    bytesAfter = 0;
    rc = XGetWindowProperty(display, window, motif, 0, 5, False,
                            AnyPropertyType, &actualType, &actualFormat,
                            &nItems, &bytesAfter, &data);
    CHECK(rc == Success, "XGetWindowProperty after store failed");
    CHECK(actualType == motif && actualFormat == 32 && nItems == 5,
          "stored _MOTIF_WM_HINTS lost shape");
    long *back = (long *) data;
    CHECK(back[0] == 0x7 && back[1] == 0x3 && back[2] == 0x5 &&
              back[3] == 0x1 && back[4] == 0x0,
          "stored _MOTIF_WM_HINTS did not round-trip");
    XFree(data);

    char *cmd[] = {"app", "--flag", "value"};
    CHECK(XSetCommand(display, window, cmd, 3), "XSetCommand failed");
    char **cmdBack = NULL;
    int argcBack = 0;
    CHECK(XGetCommand(display, window, &cmdBack, &argcBack),
          "XGetCommand failed");
    CHECK(argcBack == 3 && !strcmp(cmdBack[0], "app") &&
              !strcmp(cmdBack[1], "--flag") && !strcmp(cmdBack[2], "value"),
          "WM_COMMAND did not round-trip");
    for (int i = 0; i < argcBack; i++)
        XFree(cmdBack[i]);
    XFree(cmdBack);

    char longArg[5000];
    memset(longArg, 'c', sizeof(longArg) - 1);
    longArg[sizeof(longArg) - 1] = '\0';
    char *longCmd[] = {"app", longArg, "tail"};
    CHECK(XSetCommand(display, window, longCmd, 3), "long XSetCommand failed");
    cmdBack = NULL;
    argcBack = 0;
    CHECK(XGetCommand(display, window, &cmdBack, &argcBack),
          "long XGetCommand failed");
    CHECK(argcBack == 3 && !strcmp(cmdBack[0], "app") &&
              !strcmp(cmdBack[1], longArg) && !strcmp(cmdBack[2], "tail"),
          "long WM_COMMAND did not round-trip");
    for (int i = 0; i < argcBack; i++)
        XFree(cmdBack[i]);
    XFree(cmdBack);

    XClassHint classHint = {.res_name = "sample", .res_class = "Sample"};
    CHECK(XSetClassHint(display, window, &classHint), "XSetClassHint failed");
    XClassHint classBack;
    CHECK(XGetClassHint(display, window, &classBack), "XGetClassHint failed");
    CHECK(!strcmp(classBack.res_name, "sample") &&
              !strcmp(classBack.res_class, "Sample"),
          "WM_CLASS did not round-trip");
    XFree(classBack.res_name);
    XFree(classBack.res_class);

    char longName[5000];
    char longClass[5000];
    memset(longName, 'n', sizeof(longName) - 1);
    longName[sizeof(longName) - 1] = '\0';
    memset(longClass, 'C', sizeof(longClass) - 1);
    longClass[sizeof(longClass) - 1] = '\0';
    XClassHint longClassHint = {.res_name = longName, .res_class = longClass};
    CHECK(XSetClassHint(display, window, &longClassHint),
          "long XSetClassHint failed");
    CHECK(XGetClassHint(display, window, &classBack),
          "long XGetClassHint failed");
    CHECK(!strcmp(classBack.res_name, longName) &&
              !strcmp(classBack.res_class, longClass),
          "long WM_CLASS did not round-trip");
    XFree(classBack.res_name);
    XFree(classBack.res_class);

    Window transientFor =
        XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
    CHECK(transientFor != None, "transient parent creation failed");
    CHECK(XSetTransientForHint(display, window, transientFor),
          "XSetTransientForHint failed");
    Window transientBack = None;
    CHECK(XGetTransientForHint(display, window, &transientBack),
          "XGetTransientForHint failed");
    CHECK(transientBack == transientFor, "WM_TRANSIENT_FOR did not round-trip");

    XSelectInput(display, window, PropertyChangeMask);
    Atom notifyProp = XInternAtom(display, "SDL2X11_PROPERTY_NOTIFY", False);
    unsigned long notifyValue = 0x11111111;
    CHECK(XChangeProperty(display, window, notifyProp, XA_CARDINAL, 32,
                          PropModeReplace, (unsigned char *) &notifyValue, 1),
          "PropertyNotify XChangeProperty failed");
    XEvent propEvent;
    CHECK(XCheckTypedWindowEvent(display, window, PropertyNotify, &propEvent),
          "XChangeProperty did not post PropertyNotify");
    CHECK(propEvent.xproperty.atom == notifyProp &&
              propEvent.xproperty.state == PropertyNewValue,
          "XChangeProperty PropertyNotify fields were incorrect");
    CHECK(XDeleteProperty(display, window, notifyProp),
          "PropertyNotify XDeleteProperty failed");
    CHECK(XCheckTypedWindowEvent(display, window, PropertyNotify, &propEvent),
          "XDeleteProperty did not post PropertyNotify");
    CHECK(propEvent.xproperty.atom == notifyProp &&
              propEvent.xproperty.state == PropertyDelete,
          "XDeleteProperty PropertyNotify fields were incorrect");

    Atom rotateA = XInternAtom(display, "SDL2X11_ROTATE_A", False);
    Atom rotateB = XInternAtom(display, "SDL2X11_ROTATE_B", False);
    unsigned long rotateValueA = 0xaaaaaaaa;
    unsigned long rotateValueB = 0xbbbbbbbb;
    CHECK(XChangeProperty(display, window, rotateA, XA_CARDINAL, 32,
                          PropModeReplace, (unsigned char *) &rotateValueA, 1),
          "rotate property A setup failed");
    CHECK(XChangeProperty(display, window, rotateB, XA_CARDINAL, 32,
                          PropModeReplace, (unsigned char *) &rotateValueB, 1),
          "rotate property B setup failed");
    while (
        XCheckTypedWindowEvent(display, window, PropertyNotify, &propEvent)) {
    }
    Atom rotateProps[2] = {rotateA, rotateB};
    CHECK(XRotateWindowProperties(display, window, rotateProps, 2, 1),
          "XRotateWindowProperties failed");
    CHECK(XCheckTypedWindowEvent(display, window, PropertyNotify, &propEvent),
          "XRotateWindowProperties did not post first PropertyNotify");
    CHECK(propEvent.xproperty.state == PropertyNewValue,
          "rotate PropertyNotify state was incorrect");
    CHECK(XCheckTypedWindowEvent(display, window, PropertyNotify, &propEvent),
          "XRotateWindowProperties did not post second PropertyNotify");
    data = NULL;
    CHECK(XGetWindowProperty(display, window, rotateA, 0, 1, False, XA_CARDINAL,
                             &actualType, &actualFormat, &nItems, &bytesAfter,
                             &data) == Success,
          "XGetWindowProperty rotateA failed");
    CHECK(data && ((unsigned long *) data)[0] == rotateValueB,
          "rotateA did not receive rotateB value");
    XFree(data);

    /* XChangeProperty(_NET_WM_NAME, UTF8_STRING) must route through the
     * top-level title path so SDL's window title reflects what Motif/ GTK/Qt
     * published. Regression for the WM_NAME detour added to XChangeProperty.
     */
    {
        Window titleWin =
            XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
        CHECK(titleWin != None, "title test window creation failed");
        CHECK(XMapWindow(display, titleWin), "title window map failed");
        Atom netWmName = XInternAtom(display, "_NET_WM_NAME", False);
        Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
        const char *desired = "compat-net-name-detour";
        CHECK(XChangeProperty(display, titleWin, netWmName, utf8, 8,
                              PropModeReplace, (unsigned char *) desired,
                              (int) strlen(desired)),
              "XChangeProperty(_NET_WM_NAME) failed");
        SDL_Window *sdlw = GET_WINDOW_STRUCT(titleWin)->sdlWindow;
        CHECK(sdlw != NULL, "title window has no SDL backing");
        const char *sdlTitle = SDL_GetWindowTitle(sdlw);
        CHECK(sdlTitle && !strcmp(sdlTitle, desired),
              "_NET_WM_NAME XChangeProperty did not update SDL title");

        /* Plain XA_WM_NAME with XA_STRING should detour when it is the
         * preferred title source.
         */
        CHECK(XDeleteProperty(display, titleWin, netWmName),
              "title detour _NET_WM_NAME delete failed");
        const char *wmDesired = "compat-wm-name-detour";
        CHECK(XChangeProperty(display, titleWin, XA_WM_NAME, XA_STRING, 8,
                              PropModeReplace, (unsigned char *) wmDesired,
                              (int) strlen(wmDesired)),
              "XChangeProperty(WM_NAME) failed");
        sdlTitle = SDL_GetWindowTitle(sdlw);
        CHECK(sdlTitle && !strcmp(sdlTitle, wmDesired),
              "WM_NAME XChangeProperty did not update SDL title");
        CHECK(XChangeProperty(display, titleWin, netWmName, utf8, 8,
                              PropModeReplace, (unsigned char *) desired,
                              (int) strlen(desired)),
              "XChangeProperty(_NET_WM_NAME restore) failed");
        CHECK(XChangeProperty(display, titleWin, XA_WM_NAME, XA_STRING, 8,
                              PropModeReplace, (unsigned char *) wmDesired,
                              (int) strlen(wmDesired)),
              "XChangeProperty(WM_NAME under _NET_WM_NAME) failed");
        sdlTitle = SDL_GetWindowTitle(sdlw);
        CHECK(sdlTitle && !strcmp(sdlTitle, desired),
              "WM_NAME write incorrectly overrode _NET_WM_NAME title");

        /* Non-text property writes to WM_NAME (atom payload) must NOT touch the
         * title: detour only triggers on XA_STRING / UTF8_STRING /
         * COMPOUND_TEXT format=8 payloads.
         */
        Atom atomPayload = XA_CARDINAL;
        CHECK(
            XChangeProperty(display, titleWin, XA_WM_NAME, XA_ATOM, 32,
                            PropModeReplace, (unsigned char *) &atomPayload, 1),
            "XChangeProperty(WM_NAME, ATOM) failed");
        sdlTitle = SDL_GetWindowTitle(sdlw);
        CHECK(sdlTitle && !strcmp(sdlTitle, desired),
              "non-text WM_NAME write should not change SDL title");
        XDestroyWindow(display, titleWin);
    }

    /* Xutf8TextPropertyToTextList must reject attacker-controlled nitems BEFORE
     * the calloc/memcpy or the +1 NUL terminator wraps SIZE_MAX and the
     * subsequent memcpy writes ULONG_MAX bytes off the heap. Additionally, only
     * UTF8_STRING / XA_STRING encodings are decoded verbatim; COMPOUND_TEXT and
     * unknown atoms must return XConverterNotFound, not silently mis-decode.
     */
    {
        XTextProperty tp;
        memset(&tp, 0, sizeof(tp));
        tp.value = (unsigned char *) "hello";
        tp.encoding = XInternAtom(display, "UTF8_STRING", False);
        tp.format = 8;
        tp.nitems = 5;
        char **listOut = NULL;
        int countOut = -1;
        CHECK(Xutf8TextPropertyToTextList(display, &tp, &listOut, &countOut) ==
                  Success,
              "Xutf8TextPropertyToTextList UTF8_STRING failed");
        CHECK(countOut == 1 && listOut && listOut[0] &&
                  !strcmp(listOut[0], "hello"),
              "UTF8_STRING decode did not round-trip");
        XFreeStringList(listOut);
        listOut = NULL;
        countOut = -1;

        tp.encoding = XA_STRING;
        CHECK(Xutf8TextPropertyToTextList(display, &tp, &listOut, &countOut) ==
                  Success,
              "Xutf8TextPropertyToTextList XA_STRING failed");
        CHECK(countOut == 1 && listOut && listOut[0] &&
                  !strcmp(listOut[0], "hello"),
              "XA_STRING decode did not round-trip");
        XFreeStringList(listOut);
        listOut = NULL;
        countOut = -1;

        unsigned char latin1Value[] = {'c', 'a', 'f', 0xe9};
        char utf8Cafe[] = {'c', 'a', 'f', '\xc3', '\xa9', '\0'};
        tp.value = latin1Value;
        tp.nitems = sizeof(latin1Value);
        CHECK(Xutf8TextPropertyToTextList(display, &tp, &listOut, &countOut) ==
                  Success,
              "Xutf8TextPropertyToTextList Latin-1 XA_STRING failed");
        CHECK(countOut == 1 && listOut && listOut[0] &&
                  !strcmp(listOut[0], utf8Cafe),
              "XA_STRING Latin-1 byte was not transcoded to UTF-8");
        XFreeStringList(listOut);
        listOut = NULL;
        countOut = -1;

        unsigned char multiValue[] = {'o', 'n', 'e', '\0', 't', 'w', 'o'};
        tp.value = multiValue;
        tp.encoding = XInternAtom(display, "UTF8_STRING", False);
        tp.nitems = sizeof(multiValue);
        CHECK(Xutf8TextPropertyToTextList(display, &tp, &listOut, &countOut) ==
                  Success,
              "Xutf8TextPropertyToTextList multi-string UTF8_STRING failed");
        CHECK(countOut == 2 && listOut && listOut[0] && listOut[1] &&
                  !strcmp(listOut[0], "one") && !strcmp(listOut[1], "two"),
              "UTF8_STRING NUL-separated list was not split");
        XFreeStringList(listOut);
        listOut = NULL;
        countOut = -1;

        tp.value = (unsigned char *) "hello";
        tp.nitems = 5;
        tp.encoding = XInternAtom(display, "COMPOUND_TEXT", False);
        CHECK(
            Xutf8TextPropertyToTextList(display, &tp, &listOut, &countOut) ==
                XConverterNotFound,
            "COMPOUND_TEXT must return XConverterNotFound, not silent decode");
        CHECK(listOut == NULL && countOut == 0,
              "unsupported encoding must leave list_ret NULL");

        tp.encoding = XA_STRING;
        tp.format = 16;
        CHECK(Xutf8TextPropertyToTextList(display, &tp, &listOut, &countOut) ==
                  XConverterNotFound,
              "non-8-bit format must return XConverterNotFound");

        tp.encoding = XA_STRING;
        tp.format = 8;
        tp.nitems = (unsigned long) INT_MAX + 1ul;
        CHECK(Xutf8TextPropertyToTextList(display, &tp, &listOut, &countOut) ==
                  XNoMemory,
              "huge nitems must reject before allocation");
        CHECK(listOut == NULL && countOut == 0,
              "overflow path must leave outputs cleared");

        CHECK(Xutf8TextPropertyToTextList(display, NULL, &listOut, &countOut) ==
                  XNoMemory,
              "NULL text_prop must reject");
    }

    /* XwcTextPropertyToTextList shares the NUL-splitting contract with the
     * UTF-8 path. ICCCM list properties (WM_COMMAND, etc.) round through the
     * wide-char surface inside libXaw text widgets, so a collapsed list there
     * cuts off every argv entry past the first.
     */
    {
        XTextProperty tp;
        memset(&tp, 0, sizeof(tp));
        unsigned char multiValue[] = {'o', 'n', 'e', '\0', 't', 'w', 'o'};
        tp.value = multiValue;
        tp.encoding = XInternAtom(display, "UTF8_STRING", False);
        tp.format = 8;
        tp.nitems = sizeof(multiValue);
        wchar_t **wlistOut = NULL;
        int wcountOut = -1;
        CHECK(XwcTextPropertyToTextList(display, &tp, &wlistOut, &wcountOut) ==
                  Success,
              "XwcTextPropertyToTextList multi-string UTF8_STRING failed");
        CHECK(wcountOut == 2 && wlistOut && wlistOut[0] && wlistOut[1] &&
                  wcslen(wlistOut[0]) == 3 && wlistOut[0][0] == L'o' &&
                  wlistOut[0][1] == L'n' && wlistOut[0][2] == L'e' &&
                  wcslen(wlistOut[1]) == 3 && wlistOut[1][0] == L't' &&
                  wlistOut[1][1] == L'w' && wlistOut[1][2] == L'o',
              "Xwc NUL-separated UTF-8 list was not split");
        XwcFreeStringList(wlistOut);
        wlistOut = NULL;
        wcountOut = -1;

        unsigned char latin1Value[] = {'c', 'a', 'f', 0xe9};
        tp.value = latin1Value;
        tp.encoding = XA_STRING;
        tp.nitems = sizeof(latin1Value);
        CHECK(XwcTextPropertyToTextList(display, &tp, &wlistOut, &wcountOut) ==
                  Success,
              "XwcTextPropertyToTextList Latin-1 XA_STRING failed");
        CHECK(wcountOut == 1 && wlistOut && wlistOut[0] &&
                  wlistOut[0][0] == L'c' && wlistOut[0][1] == L'a' &&
                  wlistOut[0][2] == L'f' &&
                  (FcChar32) wlistOut[0][3] == 0xe9u && wlistOut[0][4] == 0,
              "XA_STRING Latin-1 byte was not widened to its codepoint");
        XwcFreeStringList(wlistOut);
        wlistOut = NULL;
        wcountOut = -1;

        tp.nitems = (unsigned long) INT_MAX + 1ul;
        CHECK(XwcTextPropertyToTextList(display, &tp, &wlistOut, &wcountOut) ==
                  XNoMemory,
              "Xwc huge nitems must reject before allocation");
    }

    /* Wide-char text properties must label bytes with the encoding actually
     * emitted. Non-UTF-8 styles use the same 8-bit Latin-1 path that
     * XwcTextPropertyToTextList decodes for XA_STRING, TEXT, and COMPOUND_TEXT.
     */
    {
        wchar_t cafe[] = {L'c', L'a', L'f', (wchar_t) 0xe9, 0};
        wchar_t *wlistIn[] = {cafe};
        XTextProperty tp;
        wchar_t **wlistOut = NULL;
        int wcountOut = -1;

        CHECK(XwcTextListToTextProperty(display, wlistIn, 1, XStringStyle,
                                        &tp) == Success,
              "XwcTextListToTextProperty XStringStyle failed");
        CHECK(tp.encoding == XA_STRING && tp.format == 8 && tp.nitems == 4 &&
                  tp.value && tp.value[0] == 'c' && tp.value[1] == 'a' &&
                  tp.value[2] == 'f' && tp.value[3] == 0xe9,
              "XStringStyle must emit Latin-1 bytes");
        CHECK(XwcTextPropertyToTextList(display, &tp, &wlistOut, &wcountOut) ==
                  Success,
              "XStringStyle round-trip decode failed");
        CHECK(wcountOut == 1 && wlistOut && wlistOut[0] &&
                  wlistOut[0][0] == L'c' && wlistOut[0][1] == L'a' &&
                  wlistOut[0][2] == L'f' &&
                  (FcChar32) wlistOut[0][3] == 0xe9u && wlistOut[0][4] == 0,
              "XStringStyle wide-char round-trip corrupted Latin-1");
        XwcFreeStringList(wlistOut);
        XFree(tp.value);
        wlistOut = NULL;
        wcountOut = -1;

        CHECK(XwcTextListToTextProperty(display, wlistIn, 1, XTextStyle, &tp) ==
                  Success,
              "XwcTextListToTextProperty XTextStyle failed");
        CHECK(tp.encoding == XInternAtom(display, "TEXT", False) &&
                  tp.nitems == 4 && tp.value && tp.value[3] == 0xe9,
              "XTextStyle must emit Latin-1 bytes");
        CHECK(XwcTextPropertyToTextList(display, &tp, &wlistOut, &wcountOut) ==
                  Success,
              "XTextStyle round-trip decode failed");
        CHECK(wcountOut == 1 && wlistOut && wlistOut[0] &&
                  (FcChar32) wlistOut[0][3] == 0xe9u && wlistOut[0][4] == 0,
              "XTextStyle wide-char round-trip corrupted Latin-1");
        XwcFreeStringList(wlistOut);
        XFree(tp.value);
        wlistOut = NULL;
        wcountOut = -1;

        CHECK(XwcTextListToTextProperty(display, wlistIn, 1, XCompoundTextStyle,
                                        &tp) == Success,
              "XwcTextListToTextProperty XCompoundTextStyle failed");
        CHECK(tp.encoding == XInternAtom(display, "COMPOUND_TEXT", False) &&
                  tp.nitems == 4 && tp.value && tp.value[3] == 0xe9,
              "XCompoundTextStyle must emit Latin-1 bytes");
        CHECK(XwcTextPropertyToTextList(display, &tp, &wlistOut, &wcountOut) ==
                  Success,
              "XCompoundTextStyle round-trip decode failed");
        CHECK(wcountOut == 1 && wlistOut && wlistOut[0] &&
                  (FcChar32) wlistOut[0][3] == 0xe9u && wlistOut[0][4] == 0,
              "XCompoundTextStyle wide-char round-trip corrupted Latin-1");
        XwcFreeStringList(wlistOut);
        XFree(tp.value);
        wlistOut = NULL;
        wcountOut = -1;

        CHECK(XwcTextListToTextProperty(display, wlistIn, 1, XUTF8StringStyle,
                                        &tp) == Success,
              "XwcTextListToTextProperty XUTF8StringStyle failed");
        CHECK(tp.encoding == XInternAtom(display, "UTF8_STRING", False) &&
                  tp.nitems == 5 && tp.value && tp.value[0] == 'c' &&
                  tp.value[1] == 'a' && tp.value[2] == 'f' &&
                  tp.value[3] == 0xc3 && tp.value[4] == 0xa9,
              "XUTF8StringStyle must keep UTF-8 bytes");
        CHECK(XwcTextPropertyToTextList(display, &tp, &wlistOut, &wcountOut) ==
                  Success,
              "XUTF8StringStyle round-trip decode failed");
        CHECK(wcountOut == 1 && wlistOut && wlistOut[0] &&
                  (FcChar32) wlistOut[0][3] == 0xe9u && wlistOut[0][4] == 0,
              "XUTF8StringStyle wide-char round-trip corrupted UTF-8");
        XwcFreeStringList(wlistOut);
        XFree(tp.value);
    }

    /* XGetWMProtocols reads the WM_PROTOCOLS atom list. A window with no such
     * property must report zero protocols; once set, the list round-trips.
     */
    {
        Atom *protoBack = NULL;
        int protoCount = -1;
        Window bareWindow =
            XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
        CHECK(
            XGetWMProtocols(display, bareWindow, &protoBack, &protoCount) == 0,
            "XGetWMProtocols must report failure when WM_PROTOCOLS is absent");
        CHECK(protoCount == 0 && protoBack == NULL,
              "XGetWMProtocols absent case must yield no protocols");

        /* WM_PROTOCOLS and WM_DELETE_WINDOW are predefined atoms (net-atoms.h);
         * only WM_TAKE_FOCUS still needs interning.
         */
        Atom wmTakeFocus = XInternAtom(display, "WM_TAKE_FOCUS", False);
        Atom protoSet[2] = {WM_DELETE_WINDOW, wmTakeFocus};
        XChangeProperty(display, bareWindow, WM_PROTOCOLS, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *) protoSet, 2);
        protoBack = NULL;
        protoCount = -1;
        CHECK(XGetWMProtocols(display, bareWindow, &protoBack, &protoCount),
              "XGetWMProtocols must succeed once WM_PROTOCOLS is set");
        CHECK(protoCount == 2 && protoBack &&
                  protoBack[0] == WM_DELETE_WINDOW &&
                  protoBack[1] == wmTakeFocus,
              "WM_PROTOCOLS atom list did not round-trip");
        XFree(protoBack);
        XDestroyWindow(display, bareWindow);
    }

    XDestroyWindow(display, transientFor);
    XDestroyWindow(display, window);
    return 1;
}

/* EWMH _NET_WM_STATE ClientMessage routing: a _NET_WM_STATE ClientMessage
 * targeting the root window must be dispatched to the in-process WM rather than
 * walked up the event-mask propagation chain. The stored _NET_WM_STATE property
 * must mirror the post-action atom set.
 */
static int test_ewmh_wm_state_clientmessage(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(window != None, "ewmh: window creation failed");
    CHECK(XMapWindow(display, window), "ewmh: window map failed");

    Atom netWmState = XInternAtom(display, "_NET_WM_STATE", False);
    Atom netWmStateFullscreen =
        XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False);
    CHECK(netWmState != None && netWmStateFullscreen != None,
          "ewmh: atom intern failed");

    XEvent event = {
        .xclient = {
            .type = ClientMessage,
            .window = window,
            .message_type = netWmState,
            .format = 32,
            .data.l = {1 /* _NET_WM_STATE_ADD */, (long) netWmStateFullscreen},
        }};

    /* SendEvent to root should be consumed by the EWMH dispatch and NOT
     * propagate as a queued ClientMessage to root or to the target.
     */
    CHECK(XSendEvent(display, root, False,
                     SubstructureNotifyMask | SubstructureRedirectMask, &event),
          "ewmh: XSendEvent to root failed");

    XEvent drained;
    CHECK(!XCheckTypedEvent(display, ClientMessage, &drained),
          "ewmh: EWMH ClientMessage to root leaked into the event queue");

    /* Property mirror: stored _NET_WM_STATE must now include the fullscreen
     * atom.
     */
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nItems = 0, bytesAfter = 0;
    unsigned char *data = NULL;
    int rc = XGetWindowProperty(display, window, netWmState, 0, 16, False,
                                XA_ATOM, &actualType, &actualFormat, &nItems,
                                &bytesAfter, &data);
    CHECK(rc == Success, "ewmh: XGetWindowProperty(_NET_WM_STATE) failed");
    CHECK(actualType == XA_ATOM && actualFormat == 32,
          "ewmh: _NET_WM_STATE has wrong type/format after mirror");
    Bool sawFullscreen = False;
    if (data) {
        Atom *atoms = (Atom *) data;
        for (unsigned long i = 0; i < nItems; i++) {
            if (atoms[i] == netWmStateFullscreen) {
                sawFullscreen = True;
                break;
            }
        }
    }
    XFree(data);
    CHECK(sawFullscreen,
          "ewmh: _NET_WM_STATE property mirror missed FULLSCREEN");

    /* Toggle action removes the atom. */
    event.xclient.data.l[0] = 2; /* _NET_WM_STATE_TOGGLE */
    CHECK(XSendEvent(display, root, False, 0, &event),
          "ewmh: toggle XSendEvent failed");
    data = NULL;
    nItems = 0;
    bytesAfter = 0;
    rc = XGetWindowProperty(display, window, netWmState, 0, 16, False, XA_ATOM,
                            &actualType, &actualFormat, &nItems, &bytesAfter,
                            &data);
    CHECK(rc == Success, "ewmh: XGetWindowProperty after toggle failed");
    Bool stillSawFullscreen = False;
    if (data) {
        Atom *atoms = (Atom *) data;
        for (unsigned long i = 0; i < nItems; i++) {
            if (atoms[i] == netWmStateFullscreen) {
                stillSawFullscreen = True;
                break;
            }
        }
    }
    XFree(data);
    CHECK(!stillSawFullscreen, "ewmh: toggle did not clear FULLSCREEN atom");

    /* Unrecognized message_types fall through. Send a ClientMessage with a
     * private message_type to root with no propagate; the routing should not
     * queue it (no event mask matched on root).
     */
    Atom privateAtom = XInternAtom(display, "SDL2X11_PRIVATE_CLIENT", False);
    event.xclient.message_type = privateAtom;
    CHECK(XSendEvent(display, root, False, NoEventMask, &event),
          "ewmh: private ClientMessage send failed");

    /* NoEventMask should accept on root; either way the dispatch is not
     * involved. Drain any queued events to keep the test isolated.
     */
    while (XCheckTypedEvent(display, ClientMessage, &drained))
        ;

    XDestroyWindow(display, window);
    return 1;
}

static int test_ewmh_wm_state_initial_property(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(window != None, "ewmh-initial: window creation failed");

    Atom netWmState = XInternAtom(display, "_NET_WM_STATE", False);
    Atom netWmStateFullscreen =
        XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False);
    CHECK(netWmState != None && netWmStateFullscreen != None,
          "ewmh-initial: atom intern failed");

    Atom states[1] = {netWmStateFullscreen};
    CHECK(XChangeProperty(display, window, netWmState, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) states, 1),
          "ewmh-initial: _NET_WM_STATE write failed");
    CHECK(GET_WINDOW_STRUCT(window)->sdlWindow == NULL,
          "ewmh-initial: property write realized the window too early");

    CHECK(XMapWindow(display, window), "ewmh-initial: window map failed");
    SDL_Window *sdlWindow = GET_WINDOW_STRUCT(window)->sdlWindow;
    CHECK(sdlWindow != NULL, "ewmh-initial: window has no SDL backing");
    Bool checkNativeFullscreen = True;
#ifdef LIBX11_COMPAT_SDL3
    const char *driver = SDL_GetCurrentVideoDriver();
    const char *noWm = getenv("LIBX11_COMPAT_TEST_X11_NO_WM");
    /* The dedicated Xvfb target starts no EWMH window manager. SDL3's X11
     * fullscreen request in that session cannot be acknowledged. */
    if (driver && strcmp(driver, "x11") == 0 && noWm &&
        strcmp(noWm, "1") == 0) {
        checkNativeFullscreen = False;
        puts(
            "skip ewmh-initial native fullscreen (Xvfb without a window "
            "manager)");
    }
#endif
    if (checkNativeFullscreen)
        CHECK(wait_window_flag(sdlWindow, SDL_WINDOW_FULLSCREEN, True),
              "ewmh-initial: initial FULLSCREEN was not applied on map");

    Atom actualType = None;
    int actualFormat = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char *state = NULL;
    CHECK(XGetWindowProperty(display, window, netWmState, 0, 1, False, XA_ATOM,
                             &actualType, &actualFormat, &count, &remaining,
                             &state) == Success,
          "ewmh-initial: could not read the mapped window state");
    Bool storedFullscreen = actualType == XA_ATOM && actualFormat == 32 &&
                            count == 1 && state &&
                            *(Atom *) state == netWmStateFullscreen;
    XFree(state);
    CHECK(storedFullscreen, "ewmh-initial: mapped window lost FULLSCREEN atom");

    CHECK(XChangeProperty(display, window, netWmState, XA_ATOM, 32,
                          PropModeReplace, NULL, 0),
          "ewmh-initial: empty _NET_WM_STATE rewrite failed");
    state = NULL;
    CHECK(XGetWindowProperty(display, window, netWmState, 0, 1, False, XA_ATOM,
                             &actualType, &actualFormat, &count, &remaining,
                             &state) == Success,
          "ewmh-initial: could not read the cleared window state");
    XFree(state);
    CHECK(count == 0 && remaining == 0,
          "ewmh-initial: empty rewrite left state atoms");
    if (checkNativeFullscreen)
        CHECK(wait_window_flag(sdlWindow, SDL_WINDOW_FULLSCREEN, False),
              "ewmh-initial: direct _NET_WM_STATE rewrite did not clear SDL "
              "state");

    XDestroyWindow(display, window);
    return 1;
}

/* Every property XChangeProperty applies SDL state from must revert that state
 * on XDeleteProperty. Applying on write and never reverting leaves the window
 * wearing decorations, a title, or a mode the client has removed, and the
 * asymmetry stays invisible until a toolkit deletes a property mid-session.
 * Round-tripping each atom through write-then-delete beats comparing two
 * hand-listed tables, since it cannot drift from the handlers.
 *
 * Coverage is uneven because of what the dummy video driver surfaces. The SDL
 * title round-trips fully. SDL_SetWindowBordered and SDL_SetWindowResizable do
 * not move SDL_GetWindowFlags headless (the write path is equally unobservable,
 * which is why test_ewmh_window_type_borderless checks only the decoder), so
 * for those three atoms this pins the store-level revert and that the delete
 * path runs its appliers without faulting. A real video driver is needed to
 * assert the knob itself.
 */
static int test_property_side_effect_symmetry(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(window != None, "symmetry: window creation failed");
    CHECK(XMapWindow(display, window), "symmetry: window map failed");
    SDL_Window *sdlWindow = GET_WINDOW_STRUCT(window)->sdlWindow;
    CHECK(sdlWindow != NULL, "symmetry: window has no SDL backing");

    Atom netWmWindowType = XInternAtom(display, "_NET_WM_WINDOW_TYPE", False);
    Atom netWmWindowTypeMenu =
        XInternAtom(display, "_NET_WM_WINDOW_TYPE_MENU", False);
    Atom motifWmHints = XInternAtom(display, "_MOTIF_WM_HINTS", False);
    Atom netWmName = XInternAtom(display, "_NET_WM_NAME", False);
    Atom utf8String = XInternAtom(display, "UTF8_STRING", False);

    /* Each decoration atom: write it, delete it, and confirm the store no
     * longer holds it. The delete drives reapplyWindowDecorations, so a revert
     * that faults or recurses fails here even though the knob is invisible.
     */
    Atom typeData = netWmWindowTypeMenu;
    CHECK(XChangeProperty(display, window, netWmWindowType, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) &typeData, 1),
          "symmetry: _NET_WM_WINDOW_TYPE write failed");
    CHECK(XDeleteProperty(display, window, netWmWindowType),
          "symmetry: _NET_WM_WINDOW_TYPE delete failed");
    CHECK(!windowHasProperty(display, window, netWmWindowType),
          "symmetry: _NET_WM_WINDOW_TYPE survived its delete");

    long motifData[5] = {2 /* MWM_HINTS_DECORATIONS */, 0, 0 /* no decor */, 0,
                         0};
    CHECK(XChangeProperty(display, window, motifWmHints, motifWmHints, 32,
                          PropModeReplace, (unsigned char *) motifData, 5),
          "symmetry: _MOTIF_WM_HINTS write failed");
    CHECK(XDeleteProperty(display, window, motifWmHints),
          "symmetry: _MOTIF_WM_HINTS delete failed");
    CHECK(!windowHasProperty(display, window, motifWmHints),
          "symmetry: _MOTIF_WM_HINTS survived its delete");

    XSizeHints sizeHints = {0};
    sizeHints.flags = PMinSize | PMaxSize;
    sizeHints.min_width = 40;
    sizeHints.min_height = 30;
    sizeHints.max_width = 400;
    sizeHints.max_height = 300;
    XSetWMNormalHints(display, window, &sizeHints);
    CHECK(XDeleteProperty(display, window, XA_WM_NORMAL_HINTS),
          "symmetry: WM_NORMAL_HINTS delete failed");
    CHECK(!windowHasProperty(display, window, XA_WM_NORMAL_HINTS),
          "symmetry: WM_NORMAL_HINTS survived its delete");

    /* WM_NAME / _NET_WM_NAME: deleting the preferred source falls back to the
     * other, and deleting both leaves an empty title rather than a stale one.
     */
    CHECK(XStoreName(display, window, "legacy-title"),
          "symmetry: WM_NAME write failed");
    CHECK(
        XChangeProperty(display, window, netWmName, utf8String, 8,
                        PropModeReplace, (unsigned char *) "modern-title", 12),
        "symmetry: _NET_WM_NAME write failed");
    CHECK(!strcmp(SDL_GetWindowTitle(sdlWindow), "modern-title"),
          "symmetry: _NET_WM_NAME write did not reach the SDL title");
    CHECK(XDeleteProperty(display, window, netWmName),
          "symmetry: _NET_WM_NAME delete failed");
    CHECK(!strcmp(SDL_GetWindowTitle(sdlWindow), "legacy-title"),
          "symmetry: deleting _NET_WM_NAME did not fall back to WM_NAME");
    CHECK(XDeleteProperty(display, window, XA_WM_NAME),
          "symmetry: WM_NAME delete failed");
    CHECK(!strcmp(SDL_GetWindowTitle(sdlWindow), ""),
          "symmetry: deleting both name properties left a stale SDL title");

    /* The write hook only treats WM_NAME as a title under a text encoding, so
     * the delete revert has to apply the same filter. A format-8 WM_NAME stored
     * under some other type is not a string: the write must leave the title
     * alone, and deleting the preferred _NET_WM_NAME must not promote that
     * payload to the titlebar.
     */
    CHECK(XStoreName(display, window, "text-title"),
          "symmetry: WM_NAME text write failed");
    Atom privateType = XInternAtom(display, "LIBX11_COMPAT_TEST_BLOB", False);
    CHECK(XChangeProperty(display, window, XA_WM_NAME, privateType, 8,
                          PropModeReplace, (unsigned char *) "\x01\x02blob", 6),
          "symmetry: non-text WM_NAME write failed");
    CHECK(!strcmp(SDL_GetWindowTitle(sdlWindow), "text-title"),
          "symmetry: non-text WM_NAME write reached the SDL title");
    CHECK(XChangeProperty(display, window, netWmName, utf8String, 8,
                          PropModeReplace, (unsigned char *) "preferred", 9),
          "symmetry: _NET_WM_NAME write over non-text WM_NAME failed");
    CHECK(!strcmp(SDL_GetWindowTitle(sdlWindow), "preferred"),
          "symmetry: _NET_WM_NAME did not take the title");
    CHECK(XDeleteProperty(display, window, netWmName),
          "symmetry: _NET_WM_NAME delete over non-text WM_NAME failed");
    CHECK(!strcmp(SDL_GetWindowTitle(sdlWindow), ""),
          "symmetry: delete revert promoted a non-text WM_NAME to the title");

    XDestroyWindow(display, window);
    return 1;
}

/* EWMH _NET_ACTIVE_WINDOW ClientMessage routing: a request sent to root is
 * consumed by the in-process WM dispatch and never leaks into the client event
 * queue. Skip target inspection for unmapped or invalid windows.
 */
static int test_ewmh_active_window_clientmessage(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(window != None, "ewmh-active: window creation failed");
    CHECK(XMapWindow(display, window), "ewmh-active: window map failed");

    Atom activeWindow = XInternAtom(display, "_NET_ACTIVE_WINDOW", False);
    CHECK(activeWindow != None, "ewmh-active: atom intern failed");

    XEvent event = {.xclient = {
                        .type = ClientMessage,
                        .window = window,
                        .message_type = activeWindow,
                        .format = 32,
                        .data.l =
                            {
                                1 /* source: application */,
                                CurrentTime,
                            },
                    }};

    CHECK(XSendEvent(display, root, False,
                     SubstructureNotifyMask | SubstructureRedirectMask, &event),
          "ewmh-active: XSendEvent to root failed");

    XEvent drained;
    CHECK(!XCheckTypedEvent(display, ClientMessage, &drained),
          "ewmh-active: ClientMessage leaked into the event queue");

    /* Invalid target window: dispatch must still consume the message silently
     * and not crash on the windowless target lookup.
     */
    event.xclient.window = (Window) 0xdeadbeefUL;
    CHECK(XSendEvent(display, root, False,
                     SubstructureNotifyMask | SubstructureRedirectMask, &event),
          "ewmh-active: invalid-target send failed");
    CHECK(!XCheckTypedEvent(display, ClientMessage, &drained),
          "ewmh-active: invalid-target message leaked");

    XDestroyWindow(display, window);
    return 1;
}

/* EWMH _NET_CLOSE_WINDOW ClientMessage routing: when the target has
 * WM_DELETE_WINDOW listed in WM_PROTOCOLS the dispatcher posts a WM_PROTOCOLS /
 * WM_DELETE_WINDOW ClientMessage to the target rather than unmapping; otherwise
 * it unmaps the window.
 */
static int test_ewmh_close_window_clientmessage(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(window != None, "ewmh-close: window creation failed");
    CHECK(XMapWindow(display, window), "ewmh-close: window map failed");
    XSelectInput(display, window, StructureNotifyMask);

    Atom closeWindow = XInternAtom(display, "_NET_CLOSE_WINDOW", False);

    /* WM_PROTOCOLS / WM_DELETE_WINDOW are predefined atoms (net-atoms.h); only
     * _NET_CLOSE_WINDOW still needs interning here.
     */
    Atom wmProtocols = WM_PROTOCOLS;
    Atom wmDeleteWindow = WM_DELETE_WINDOW;
    CHECK(closeWindow != None, "ewmh-close: atom intern failed");

    /* Path A: target advertises WM_DELETE_WINDOW. Dispatch must post a
     * WM_PROTOCOLS / WM_DELETE_WINDOW ClientMessage to the target and leave the
     * window mapped so the client can decide when to tear it down.
     */
    Atom protocols[1] = {wmDeleteWindow};
    CHECK(XSetWMProtocols(display, window, protocols, 1),
          "ewmh-close: XSetWMProtocols failed");

    /* Verify the property landed so a dispatch mismatch is distinguishable from
     * a missed-post: read WM_PROTOCOLS back and confirm it lists
     * WM_DELETE_WINDOW under XA_ATOM.
     */
    Atom storedType = None;
    int storedFormat = 0;
    unsigned long storedItems = 0, storedAfter = 0;
    unsigned char *storedData = NULL;
    CHECK(XGetWindowProperty(display, window, wmProtocols, 0, 1, False, XA_ATOM,
                             &storedType, &storedFormat, &storedItems,
                             &storedAfter, &storedData) == Success,
          "ewmh-close: XGetWindowProperty(WM_PROTOCOLS) failed");
    CHECK(storedType == XA_ATOM && storedFormat == 32 && storedItems == 1 &&
              storedData && ((Atom *) storedData)[0] == wmDeleteWindow,
          "ewmh-close: WM_PROTOCOLS missing WM_DELETE_WINDOW after store");
    XFree(storedData);
    Atom *readProtocols = NULL;
    int protocolCount = 0;
    CHECK(XGetWMProtocols(display, window, &readProtocols, &protocolCount),
          "ewmh-close: XGetWMProtocols failed");
    CHECK(protocolCount == 1 && readProtocols &&
              readProtocols[0] == wmDeleteWindow,
          "ewmh-close: XGetWMProtocols did not read back WM_DELETE_WINDOW");
    XFree(readProtocols);

    XEvent event = {.xclient = {
                        .type = ClientMessage,
                        .window = window,
                        .message_type = closeWindow,
                        .format = 32,
                    }};

    CHECK(XSendEvent(display, root, False,
                     SubstructureNotifyMask | SubstructureRedirectMask, &event),
          "ewmh-close: XSendEvent(WM_DELETE path) failed");

    XEvent delivered;
    Bool sawWmDelete = False;
    while (XCheckTypedWindowEvent(display, window, ClientMessage, &delivered)) {
        if (delivered.xclient.message_type == wmProtocols &&
            (Atom) delivered.xclient.data.l[0] == wmDeleteWindow) {
            sawWmDelete = True;
            break;
        }
    }
    CHECK(sawWmDelete,
          "ewmh-close: WM_DELETE_WINDOW ClientMessage not delivered to target");
    CHECK(GET_WINDOW_STRUCT(window)->mapState == Mapped,
          "ewmh-close: window unmapped despite WM_DELETE_WINDOW handler");

    SDL_Event closeEvent;
    SDL_zero(closeEvent);
    XC_INIT_WINDOW_EVENT(&closeEvent);
    closeEvent.window.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_SET_WINDOW_SUBEVENT(&closeEvent, SDL_WINDOWEVENT_CLOSE);
    XEvent converted;
    CHECK(convertEvent(display, &closeEvent, &converted, True) < 0,
          "ewmh-close: SDL close event was not consumed internally");
    sawWmDelete = False;
    while (XCheckTypedWindowEvent(display, window, ClientMessage, &delivered)) {
        if (delivered.xclient.message_type == wmProtocols &&
            (Atom) delivered.xclient.data.l[0] == wmDeleteWindow) {
            sawWmDelete = True;
            break;
        }
    }
    CHECK(sawWmDelete,
          "ewmh-close: SDL close did not deliver WM_DELETE_WINDOW");

    XC_SET_WINDOW_SUBEVENT(&closeEvent, SDL_WINDOWEVENT_CLOSE);
    CHECK(SDL_PushEvent(&closeEvent) == 1,
          "ewmh-close: SDL close event was filtered before conversion");

    /* The window selects StructureNotifyMask, so map/configure notifications
     * can sit in the queue ahead of the WM_DELETE_WINDOW ClientMessage the SDL
     * close generates. Drain ClientMessages for this window and keep the one
     * that matches WM_PROTOCOLS / WM_DELETE_WINDOW, so a stale same-window
     * ClientMessage cannot make the assertion stop on the wrong event. Pump
     * before each drain so an event surfaced by the final pump is still seen.
     */
    sawWmDelete = False;
    for (int spins = 0; spins <= 500 && !sawWmDelete; spins++) {
        if (spins > 0) {
            SDL_PumpEvents();
            SDL_Delay(1);
        }
        while (XCheckTypedWindowEvent(display, window, ClientMessage,
                                      &delivered)) {
            if (delivered.xclient.window == window &&
                delivered.xclient.message_type == wmProtocols &&
                (Atom) delivered.xclient.data.l[0] == wmDeleteWindow) {
                sawWmDelete = True;
                break;
            }
        }
    }
    CHECK(sawWmDelete,
          "ewmh-close: XNextEvent did not deliver SDL close WM_DELETE_WINDOW");
    CHECK(
        GET_WINDOW_STRUCT(window)->mapState == Mapped,
        "ewmh-close: SDL close changed map state before client handled delete");

    /* Path B: a window without WM_DELETE_WINDOW in WM_PROTOCOLS is unmapped
     * instead, mirroring SDL_WINDOWEVENT_CLOSE on a client that did not opt in
     * to the delete protocol.
     */
    Window plain = XCreateSimpleWindow(display, root, 0, 0, 48, 48, 0, 0, 0);
    CHECK(plain != None, "ewmh-close: plain window creation failed");
    CHECK(XMapWindow(display, plain), "ewmh-close: plain window map failed");
    CHECK(GET_WINDOW_STRUCT(plain)->mapState == Mapped,
          "ewmh-close: plain window unexpectedly not mapped");

    event.xclient.window = plain;
    CHECK(XSendEvent(display, root, False,
                     SubstructureNotifyMask | SubstructureRedirectMask, &event),
          "ewmh-close: XSendEvent(unmap path) failed");

    CHECK(GET_WINDOW_STRUCT(plain)->mapState == UnMapped,
          "ewmh-close: plain window not unmapped");

    XEvent drained;
    while (XCheckTypedEvent(display, ClientMessage, &drained))
        ;

    XDestroyWindow(display, plain);
    XDestroyWindow(display, window);
    return 1;
}

/* Set membership over a small unsorted atom array. The EWMH assertions below
 * compare atom sets in both directions, where the sets are short enough that a
 * linear scan beats any indexing and keeps the comparison readable.
 */
static Bool atomInSet(const Atom *set, size_t count, Atom atom)
{
    for (size_t i = 0; i < count; i++)
        if (set[i] == atom)
            return True;
    return False;
}

/* EWMH root advertisement: an EWMH-aware toolkit tests for a supporting-WM
 * check window before it bothers sending _NET_WM_STATE / _NET_WM_WINDOW_TYPE
 * requests, so the root must carry _NET_SUPPORTING_WM_CHECK pointing at a child
 * that points back at itself and carries _NET_WM_NAME. _NET_SUPPORTED must list
 * exactly the atoms the shim acts on: an atom we ignore would make clients wait
 * on state changes that never arrive, a missing one loses the request.
 */
static int test_ewmh_root_supported(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Atom supportingCheck =
        XInternAtom(display, "_NET_SUPPORTING_WM_CHECK", False);
    Atom supported = XInternAtom(display, "_NET_SUPPORTED", False);
    Atom activeWindow = XInternAtom(display, "_NET_ACTIVE_WINDOW", False);
    Atom closeWindow = XInternAtom(display, "_NET_CLOSE_WINDOW", False);
    Atom utf8String = XInternAtom(display, "UTF8_STRING", False);
    CHECK(supportingCheck != None && supported != None &&
              activeWindow != None && closeWindow != None && utf8String != None,
          "ewmh-supported: atom intern failed");

    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nItems = 0, bytesAfter = 0;
    unsigned char *data = NULL;
    CHECK(XGetWindowProperty(display, root, supportingCheck, 0, 1, False,
                             XA_WINDOW, &actualType, &actualFormat, &nItems,
                             &bytesAfter, &data) == Success,
          "ewmh-supported: root _NET_SUPPORTING_WM_CHECK read failed");
    CHECK(actualType == XA_WINDOW && actualFormat == 32 && nItems == 1 && data,
          "ewmh-supported: root _NET_SUPPORTING_WM_CHECK missing or malformed");
    Window checkWindow = (Window) ((long *) data)[0];
    XFree(data);
    CHECK(checkWindow != None && checkWindow != root,
          "ewmh-supported: check window is not a distinct window");

    /* Same ID read back off the child, per the two-property handshake. */
    data = NULL;
    CHECK(XGetWindowProperty(display, checkWindow, supportingCheck, 0, 1, False,
                             XA_WINDOW, &actualType, &actualFormat, &nItems,
                             &bytesAfter, &data) == Success,
          "ewmh-supported: check window _NET_SUPPORTING_WM_CHECK read failed");
    CHECK(actualType == XA_WINDOW && actualFormat == 32 && nItems == 1 &&
              data && (Window) ((long *) data)[0] == checkWindow,
          "ewmh-supported: check window does not point at itself");
    XFree(data);

    data = NULL;
    CHECK(XGetWindowProperty(display, checkWindow, _NET_WM_NAME, 0, 64, False,
                             utf8String, &actualType, &actualFormat, &nItems,
                             &bytesAfter, &data) == Success,
          "ewmh-supported: check window _NET_WM_NAME read failed");
    CHECK(actualType == utf8String && actualFormat == 8 && nItems > 0 && data,
          "ewmh-supported: check window carries no UTF8_STRING _NET_WM_NAME");
    XFree(data);

    /* The check window is library plumbing, not a client top-level. */
    Window queryRoot = None, queryParent = None, *queryChildren = NULL;
    unsigned int queryCount = 0;
    CHECK(XQueryTree(display, root, &queryRoot, &queryParent, &queryChildren,
                     &queryCount),
          "ewmh-supported: XQueryTree(root) failed");
    Bool checkVisibleToClients = False;
    for (unsigned int i = 0; i < queryCount; i++) {
        if (queryChildren[i] == checkWindow)
            checkVisibleToClients = True;
    }
    if (queryChildren)
        XFree(queryChildren);
    CHECK(!checkVisibleToClients,
          "ewmh-supported: check window surfaced in XQueryTree");

    /* Advertised set == honored set. The honored substates and window types are
     * the tables window-wm.c / window-property.c read, so this list is the
     * contract both sides share; equality is checked in both directions.
     */
    const Atom expected[] = {
        supported,
        supportingCheck,
        _NET_WM_STATE,
        _NET_WM_STATE_MODAL,
        _NET_WM_STATE_FULLSCREEN,
        _NET_WM_STATE_MAXIMIZED_HORZ,
        _NET_WM_STATE_MAXIMIZED_VERT,
        _NET_WM_STATE_HIDDEN,
        _NET_WM_WINDOW_TYPE,
        _NET_WM_WINDOW_TYPE_MENU,
        _NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
        _NET_WM_WINDOW_TYPE_POPUP_MENU,
        _NET_WM_WINDOW_TYPE_TOOLTIP,
        _NET_WM_WINDOW_TYPE_SPLASH,
        _NET_WM_WINDOW_TYPE_DOCK,
        _NET_WM_WINDOW_TYPE_NOTIFICATION,
        _NET_WM_WINDOW_TYPE_COMBO,
        closeWindow,
        _NET_WM_NAME,
        _NET_WM_ICON,
#if SDL_VERSION_ATLEAST(2, 0, 16)
        /* Last, to drop it below: always-on-top needs 2.0.16 both to compile
         * and to run, and the atom must not be advertised without it.
         */
        _NET_WM_STATE_ABOVE,
#endif
    };
    size_t expectedCount = sizeof(expected) / sizeof(expected[0]);
#if SDL_VERSION_ATLEAST(2, 0, 16)
    if (!compatSdlAtLeast(2, 0, 16))
        expectedCount--;
#endif

    data = NULL;
    CHECK(XGetWindowProperty(display, root, supported, 0, 128, False, XA_ATOM,
                             &actualType, &actualFormat, &nItems, &bytesAfter,
                             &data) == Success,
          "ewmh-supported: root _NET_SUPPORTED read failed");
    CHECK(actualType == XA_ATOM && actualFormat == 32 && data,
          "ewmh-supported: _NET_SUPPORTED has wrong type or format");
    CHECK(nItems == expectedCount,
          "ewmh-supported: _NET_SUPPORTED length does not match honored set");

    Atom *advertised = (Atom *) data;
    Bool setsMatch = True;
    for (size_t i = 0; i < expectedCount; i++)
        setsMatch &= atomInSet(advertised, nItems, expected[i]);
    for (unsigned long j = 0; j < nItems; j++)
        setsMatch &= atomInSet(expected, expectedCount, advertised[j]);
    XFree(data);
    CHECK(setsMatch,
          "ewmh-supported: _NET_SUPPORTED does not equal the honored atom set");

    /* _NET_ACTIVE_WINDOW must stay out until the root property it implies is
     * actually maintained: the ClientMessage handler alone is not the whole
     * hint, and a client reading the root property would otherwise see nothing.
     * Pinned so re-adding the atom without the property fails here.
     */
    CHECK(!atomInSet(expected, expectedCount, activeWindow),
          "ewmh-supported: _NET_ACTIVE_WINDOW advertised without the root "
          "property");

    /* The snapshot's popup classifier is a deliberate strict subset of the
     * borderless types (SPLASH and DOCK are borderless but not popups). Pin the
     * subset relation so a type added to the honored table forces a decision
     * about popup_window_count instead of silently diverging.
     */
    Bool popupSubset = netWmWindowTypePopupCount > 0;
    for (size_t i = 0; i < netWmWindowTypePopupCount; i++)
        popupSubset &=
            atomInSet(expected, expectedCount, netWmWindowTypePopup[i]);
    CHECK(popupSubset,
          "ewmh-supported: popup window types are not a subset of the "
          "advertised types");

    /* A secondary display (Motif and Xt probes open one) shares the root, so it
     * must adopt the existing check window instead of stacking up a fresh
     * internal window per open.
     */
    Display *nested = XOpenDisplay(NULL);
    CHECK(nested != NULL, "ewmh-supported: nested XOpenDisplay failed");

    /* Close the nested display before any CHECK can return: leaving it open
     * pins numDisplaysOpen above 1, and the harness's final XCloseDisplay would
     * then skip destroyScreenWindow / freeAtomStorage / SDL_Quit entirely,
     * burying one real failure under a flood of teardown leak reports.
     */
    data = NULL;
    int nestedRead = XGetWindowProperty(
        display, root, supportingCheck, 0, 1, False, XA_WINDOW, &actualType,
        &actualFormat, &nItems, &bytesAfter, &data);
    Bool checkWindowStable = nestedRead == Success && nItems == 1 && data &&
                             (Window) ((long *) data)[0] == checkWindow;
    XFree(data);
    XCloseDisplay(nested);
    CHECK(nestedRead == Success,
          "ewmh-supported: re-read after nested open failed");
    CHECK(checkWindowStable,
          "ewmh-supported: nested display replaced the check window");
    return 1;
}

/* _NET_WM_WINDOW_TYPE borderless decision. The _NET_SUPPORTED assertions above
 * only read the shared table; they cannot see the code that matches against it,
 * and SDL_SetWindowBordered is a no-op under the dummy video driver, so the SDL
 * flag proves nothing headlessly. Assert the pure decoder directly instead, and
 * additionally check the SDL flag when the driver honors the toggle.
 */
static int test_ewmh_window_type_borderless(Display *display)
{
    /* Every honored type must decode as borderless, alone and buried in a
     * multi-entry list the way a real toolkit writes it. Iterating the shared
     * table means a type added there is exercised here for free.
     */
    for (size_t i = 0; i < netWmWindowTypeHonoredCount; i++) {
        Atom single = netWmWindowTypeHonored[i];
        CHECK(netWmWindowTypeWantsBorderless(&single, 1),
              "window-type: honored type did not decode as borderless");
        Atom mixed[3] = {_NET_WM_WINDOW_TYPE_NORMAL, single,
                         _NET_WM_WINDOW_TYPE_DIALOG};
        CHECK(netWmWindowTypeWantsBorderless(mixed, 3),
              "window-type: honored type missed inside a type list");
    }

    /* Types outside the table must not reach the borderless path. Without this
     * the loop above would still pass against an unconditional True.
     */
    Atom unhonored[] = {_NET_WM_WINDOW_TYPE_NORMAL, _NET_WM_WINDOW_TYPE_DIALOG,
                        _NET_WM_WINDOW_TYPE_UTILITY,
                        _NET_WM_WINDOW_TYPE_TOOLBAR,
                        _NET_WM_WINDOW_TYPE_DESKTOP};
    for (size_t i = 0; i < sizeof(unhonored) / sizeof(unhonored[0]); i++) {
        CHECK(!netWmWindowTypeWantsBorderless(&unhonored[i], 1),
              "window-type: unhonored type decoded as borderless");
    }
    CHECK(!netWmWindowTypeWantsBorderless(
              unhonored, sizeof(unhonored) / sizeof(unhonored[0])),
          "window-type: all-unhonored list decoded as borderless");
    CHECK(!netWmWindowTypeWantsBorderless(NULL, 4),
          "window-type: NULL type list decoded as borderless");
    Atom empty = _NET_WM_WINDOW_TYPE_MENU;
    CHECK(!netWmWindowTypeWantsBorderless(&empty, 0),
          "window-type: zero-length type list decoded as borderless");

    /* End to end through XChangeProperty: the property must round-trip, and on
     * a driver that honors the toggle the border must actually drop.
     */
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 64, 48, 0, 0, 0);
    CHECK(window != None, "window-type: window creation failed");
    CHECK(XMapWindow(display, window), "window-type: window map failed");
    SDL_Window *sdlWindow = GET_WINDOW_STRUCT(window)->sdlWindow;
    CHECK(sdlWindow != NULL, "window-type: window has no SDL backing");

    Uint32 flagsBefore = SDL_GetWindowFlags(sdlWindow);
    SDL_SetWindowBordered(sdlWindow, SDL_FALSE);
    Uint32 flagsAfter = SDL_GetWindowFlags(sdlWindow);
    SDL_SetWindowBordered(sdlWindow, SDL_TRUE);
    Bool driverHonorsBorder = (flagsAfter & SDL_WINDOW_BORDERLESS) !=
                              (flagsBefore & SDL_WINDOW_BORDERLESS);

    long type = (long) _NET_WM_WINDOW_TYPE_MENU;
    CHECK(XChangeProperty(display, window, _NET_WM_WINDOW_TYPE, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) &type, 1),
          "window-type: menu type write failed");
    if (driverHonorsBorder) {
        CHECK((SDL_GetWindowFlags(sdlWindow) & SDL_WINDOW_BORDERLESS) != 0,
              "window-type: menu type did not drop the SDL border");
    }

    /* EWMH has clients set the type before the map request, which is what GTK,
     * Qt and Motif do. The SDL window does not exist yet at that point, so the
     * write handler cannot apply it and the realize replay has to.
     */
    Window premap = XCreateSimpleWindow(display, root, 0, 0, 64, 48, 0, 0, 0);
    CHECK(premap != None, "window-type: premap window creation failed");
    long premapType = (long) _NET_WM_WINDOW_TYPE_SPLASH;
    CHECK(XChangeProperty(display, premap, _NET_WM_WINDOW_TYPE, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) &premapType, 1),
          "window-type: premap type write failed");
    CHECK(GET_WINDOW_STRUCT(premap)->sdlWindow == NULL,
          "window-type: premap write realized the window too early");
    CHECK(XMapWindow(display, premap), "window-type: premap map failed");
    SDL_Window *premapSdl = GET_WINDOW_STRUCT(premap)->sdlWindow;
    CHECK(premapSdl != NULL, "window-type: premap window has no SDL backing");
    if (driverHonorsBorder) {
        CHECK((SDL_GetWindowFlags(premapSdl) & SDL_WINDOW_BORDERLESS) != 0,
              "window-type: type set before map did not drop the SDL border");
    }
    XDestroyWindow(display, premap);

    Atom storedType = None;
    int storedFormat = 0;
    unsigned long storedItems = 0, storedAfter = 0;
    unsigned char *storedData = NULL;
    CHECK(XGetWindowProperty(display, window, _NET_WM_WINDOW_TYPE, 0, 1, False,
                             XA_ATOM, &storedType, &storedFormat, &storedItems,
                             &storedAfter, &storedData) == Success,
          "window-type: read back failed");
    Bool storedOk = storedType == XA_ATOM && storedFormat == 32 &&
                    storedItems == 1 && storedData &&
                    ((Atom *) storedData)[0] == _NET_WM_WINDOW_TYPE_MENU;
    XFree(storedData);
    CHECK(storedOk, "window-type: property did not round-trip");
    XDestroyWindow(display, window);
    return 1;
}

/* MWM _MOTIF_WM_HINTS write routing: a XChangeProperty write that clears
 * MWM_DECOR_BORDER must drop the SDL window border; clearing MWM_FUNC_RESIZE
 * must drop SDL_WINDOW_RESIZABLE. Under SDL's dummy video driver
 * SDL_SetWindowBordered / SDL_SetWindowResizable are no-ops because the driver
 * has no host window. The test probes for that and falls back to verifying the
 * property storage round-trip when the driver does not honor the flag flip.
 */
static int test_mwm_hints_apply(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 96, 64, 0, 0, 0);
    CHECK(window != None, "motif-hints: window creation failed");
    CHECK(XMapWindow(display, window), "motif-hints: window map failed");

    SDL_Window *sdlWindow = GET_WINDOW_STRUCT(window)->sdlWindow;
    CHECK(sdlWindow != NULL, "motif-hints: window has no SDL backing");

    /* Driver-capability probe. Dummy: SetWindowBordered is unimplemented so
     * SDL_GetWindowFlags never reports SDL_WINDOW_BORDERLESS even after a
     * successful call. Real drivers honor the toggle.
     */
    Uint32 flagsBefore = SDL_GetWindowFlags(sdlWindow);
    SDL_SetWindowBordered(sdlWindow, SDL_FALSE);
    Uint32 flagsAfter = SDL_GetWindowFlags(sdlWindow);
    SDL_SetWindowBordered(sdlWindow, SDL_TRUE); /* restore for the test */
    Bool driverHonorsBorder = (flagsAfter & SDL_WINDOW_BORDERLESS) !=
                              (flagsBefore & SDL_WINDOW_BORDERLESS);
#if SDL_VERSION_ATLEAST(2, 0, 5)
    flagsBefore = SDL_GetWindowFlags(sdlWindow);
    SDL_SetWindowResizable(sdlWindow, SDL_FALSE);
    flagsAfter = SDL_GetWindowFlags(sdlWindow);
    SDL_SetWindowResizable(sdlWindow, SDL_TRUE);
    Bool driverHonorsResizable = (flagsAfter & SDL_WINDOW_RESIZABLE) !=
                                 (flagsBefore & SDL_WINDOW_RESIZABLE);
#else
    Bool driverHonorsResizable = False;
#endif

    Atom motif = XInternAtom(display, "_MOTIF_WM_HINTS", False);
    CHECK(motif != None, "motif-hints: atom intern failed");

    Window premap = XCreateSimpleWindow(display, root, 0, 0, 72, 48, 0, 0, 0);
    CHECK(premap != None, "motif-hints: premap window creation failed");
    long premapHints[5] = {
        0x3 /* MWM_HINTS_FUNCTIONS | MWM_HINTS_DECORATIONS */,
        0x1 /* MWM_FUNC_ALL */,
        0 /* no decorations */,
        0,
        0,
    };
    CHECK(XChangeProperty(display, premap, motif, motif, 32, PropModeReplace,
                          (unsigned char *) premapHints, 5),
          "motif-hints: premap XChangeProperty failed");
    CHECK(GET_WINDOW_STRUCT(premap)->sdlWindow == NULL,
          "motif-hints: premap write realized window too early");
    CHECK(XMapWindow(display, premap), "motif-hints: premap map failed");
    SDL_Window *premapSdl = GET_WINDOW_STRUCT(premap)->sdlWindow;
    CHECK(premapSdl != NULL, "motif-hints: premap window has no SDL backing");
    if (driverHonorsBorder) {
        Uint32 flags = SDL_GetWindowFlags(premapSdl);
        CHECK((flags & SDL_WINDOW_BORDERLESS) != 0,
              "motif-hints: premap decorations did not drop SDL border");
    }
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(premapSdl);
        CHECK((flags & SDL_WINDOW_RESIZABLE) != 0,
              "motif-hints: premap FUNC_ALL did not enable resize");
    }
    XDestroyWindow(display, premap);

    Atom reparentNetWmState = XInternAtom(display, "_NET_WM_STATE", False);
    Atom reparentModalAtom = XInternAtom(display, "_NET_WM_STATE_MODAL", False);
    Atom reparentStates[1] = {reparentModalAtom};

    Window shell = XCreateSimpleWindow(display, root, 0, 0, 96, 64, 0, 0, 0);
    Window child = XCreateSimpleWindow(display, shell, 0, 0, 72, 48, 0, 0, 0);
    CHECK(shell != None && child != None, "motif-hints: reparent setup failed");
    CHECK(XChangeProperty(display, child, motif, motif, 32, PropModeReplace,
                          (unsigned char *) premapHints, 5),
          "motif-hints: reparent XChangeProperty failed");

    /* Modal + transient_for on window (already mapped above) so the replay has
     * a driver-independent observable: deferredTransientApplied flips iff
     * applyTransientForRelationship ran after the reparent. The border / resize
     * assertions below stay no-ops on the SDL dummy driver, but this flag
     * survives across drivers.
     */
    CHECK(XChangeProperty(display, child, reparentNetWmState, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) reparentStates, 1),
          "motif-hints: reparent modal write failed");
    CHECK(XSetTransientForHint(display, child, window),
          "motif-hints: reparent transient_for failed");
    CHECK(XMapWindow(display, shell), "motif-hints: shell map failed");
    CHECK(XMapWindow(display, child), "motif-hints: child map failed");
    CHECK(XReparentWindow(display, child, root, 0, 0),
          "motif-hints: reparent to root failed");
    SDL_Window *reparentedSdl = GET_WINDOW_STRUCT(child)->sdlWindow;
    CHECK(reparentedSdl != NULL,
          "motif-hints: reparented top-level has no SDL backing");
#if SDL_VERSION_ATLEAST(2, 0, 5)
    CHECK(GET_WINDOW_STRUCT(child)->deferredTransientApplied,
          "motif-hints: reparent did not run deferred WM replay");
#endif
    if (driverHonorsBorder) {
        Uint32 flags = SDL_GetWindowFlags(reparentedSdl);
        CHECK((flags & SDL_WINDOW_BORDERLESS) != 0,
              "motif-hints: reparent replay did not drop SDL border");
    }
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(reparentedSdl);
        CHECK((flags & SDL_WINDOW_RESIZABLE) != 0,
              "motif-hints: reparent replay did not enable resize");
    }
    XDestroyWindow(display, child);
    XDestroyWindow(display, shell);

    /* MapRequested to Mapped promotion: a child mapped under an unmapped shell
     * sits at MapRequested. Reparenting to root must promote it to Mapped so
     * XGetWindowAttributes does not report IsUnviewable on a now-top-level
     * window, and the new replay site must still fire.
     */
    Window unmappedShell =
        XCreateSimpleWindow(display, root, 0, 0, 96, 64, 0, 0, 0);
    Window mrChild =
        XCreateSimpleWindow(display, unmappedShell, 0, 0, 72, 48, 0, 0, 0);
    CHECK(unmappedShell != None && mrChild != None,
          "motif-hints: map-requested setup failed");
    CHECK(XChangeProperty(display, mrChild, motif, motif, 32, PropModeReplace,
                          (unsigned char *) premapHints, 5),
          "motif-hints: map-requested motif write failed");
    CHECK(XChangeProperty(display, mrChild, reparentNetWmState, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) reparentStates, 1),
          "motif-hints: map-requested modal write failed");
    CHECK(XSetTransientForHint(display, mrChild, window),
          "motif-hints: map-requested transient_for failed");
    CHECK(XMapWindow(display, mrChild),
          "motif-hints: map-requested child map failed");
    CHECK(GET_WINDOW_STRUCT(mrChild)->mapState == MapRequested,
          "motif-hints: child under unmapped shell did not enter MapRequested");
    CHECK(XReparentWindow(display, mrChild, root, 0, 0),
          "motif-hints: map-requested reparent failed");
    CHECK(GET_WINDOW_STRUCT(mrChild)->sdlWindow != NULL,
          "motif-hints: map-requested reparent did not realize");
    CHECK(GET_WINDOW_STRUCT(mrChild)->mapState == Mapped,
          "motif-hints: reparent-to-root did not promote MapRequested");
#if SDL_VERSION_ATLEAST(2, 0, 5)
    CHECK(GET_WINDOW_STRUCT(mrChild)->deferredTransientApplied,
          "motif-hints: reparent-to-root did not run deferred WM replay");
#endif
    XDestroyWindow(display, mrChild);
    XDestroyWindow(display, unmappedShell);

    /* Decorations: explicit decoration set EXCLUDING border / title bits.
     * Without MWM_DECOR_ALL, only the listed bits are honored, so an empty set
     * means "no decorations" → borderless window.
     */
    long hints[5] = {
        0x2 /* MWM_HINTS_DECORATIONS */, 0, 0 /* no decorations */, 0, 0,
    };
    CHECK(XChangeProperty(display, window, motif, motif, 32, PropModeReplace,
                          (unsigned char *) hints, 5),
          "motif-hints: XChangeProperty failed");
    if (driverHonorsBorder) {
        Uint32 flags = SDL_GetWindowFlags(sdlWindow);
        CHECK((flags & SDL_WINDOW_BORDERLESS) != 0,
              "motif-hints: cleared decorations did not drop SDL border");
    }

    /* Decorations restored to a set INCLUDING border AND title → bordered. */
    hints[2] = 0xa; /* MWM_DECOR_BORDER (1<<1) | MWM_DECOR_TITLE (1<<3) */
    CHECK(XChangeProperty(display, window, motif, motif, 32, PropModeReplace,
                          (unsigned char *) hints, 5),
          "motif-hints: re-enable XChangeProperty failed");
    if (driverHonorsBorder) {
        Uint32 flags = SDL_GetWindowFlags(sdlWindow);
        CHECK((flags & SDL_WINDOW_BORDERLESS) == 0,
              "motif-hints: restoring decor did not re-add border");
    }

    /* Functions: explicit set without MWM_FUNC_ALL excluding RESIZE means
     * resize is NOT allowed.
     */
    hints[0] = 0x1; /* MWM_HINTS_FUNCTIONS */
    hints[1] = 0x4; /* MWM_FUNC_MOVE (1<<2) only, no RESIZE */
    hints[2] = 0;
    CHECK(XChangeProperty(display, window, motif, motif, 32, PropModeReplace,
                          (unsigned char *) hints, 5),
          "motif-hints: functions XChangeProperty failed");
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(sdlWindow);
        CHECK((flags & SDL_WINDOW_RESIZABLE) == 0,
              "motif-hints: cleared MWM_FUNC_RESIZE did not drop resizable");
    }

    /* MWM_FUNC_ALL with no listed exclusions → resize back. */
    hints[1] = 0x1; /* MWM_FUNC_ALL only */
    CHECK(XChangeProperty(display, window, motif, motif, 32, PropModeReplace,
                          (unsigned char *) hints, 5),
          "motif-hints: FUNC_ALL-only XChangeProperty failed");
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(sdlWindow);
        CHECK((flags & SDL_WINDOW_RESIZABLE) != 0,
              "motif-hints: FUNC_ALL-only did not re-enable resize");
    }

    /* The property itself must round-trip verbatim regardless of driver
     * capability, so a real WM downstream can read what was written.
     */
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nItems = 0, bytesAfter = 0;
    unsigned char *data = NULL;
    int rc = XGetWindowProperty(display, window, motif, 0, 5, False,
                                AnyPropertyType, &actualType, &actualFormat,
                                &nItems, &bytesAfter, &data);
    CHECK(rc == Success && actualType == motif && actualFormat == 32 &&
              nItems == 5,
          "motif-hints: stored property did not round-trip");
    XFree(data);

    XDestroyWindow(display, window);
    return 1;
}

/* WM_NORMAL_HINTS (XSizeHints) resizability, mirroring a real WM: a top-level
 * is resizable unless the client pinned a fixed size (PMinSize and PMaxSize
 * present with min == max). A Motif client that declares MWM_HINTS_FUNCTIONS
 * keeps the resizable decision, so WM_NORMAL_HINTS must defer to it. Like
 * test_mwm_hints_apply, the SDL dummy driver ignores SDL_SetWindowResizable, so
 * the flag assertions are gated on a driver-capability probe.
 */
static int test_normal_hints_resizable(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));

#if SDL_VERSION_ATLEAST(2, 0, 5)
    Window probe = XCreateSimpleWindow(display, root, 0, 0, 96, 64, 0, 0, 0);
    CHECK(probe != None, "normal-hints: probe window creation failed");
    CHECK(XMapWindow(display, probe), "normal-hints: probe map failed");
    SDL_Window *probeSdl = GET_WINDOW_STRUCT(probe)->sdlWindow;
    CHECK(probeSdl != NULL, "normal-hints: probe has no SDL backing");
    Uint32 flagsBefore = SDL_GetWindowFlags(probeSdl);
    SDL_SetWindowResizable(probeSdl, SDL_FALSE);
    Uint32 flagsAfter = SDL_GetWindowFlags(probeSdl);
    SDL_SetWindowResizable(probeSdl, SDL_TRUE);
    Bool driverHonorsResizable = (flagsAfter & SDL_WINDOW_RESIZABLE) !=
                                 (flagsBefore & SDL_WINDOW_RESIZABLE);
    XDestroyWindow(display, probe);
#else
    Bool driverHonorsResizable = False;
#endif

    /* xwpe-like: PMinSize + PResizeInc + PBaseSize, no PMaxSize cap. A real WM
     * treats this as resizable; this is exactly the case that left xwpe stuck
     * fixed-size before the fix.
     */
    Window resizable =
        XCreateSimpleWindow(display, root, 0, 0, 640, 400, 0, 0, 0);
    CHECK(resizable != None, "normal-hints: resizable window creation failed");
    CHECK(XMapWindow(display, resizable), "normal-hints: resizable map failed");
    SDL_Window *resizableSdl = GET_WINDOW_STRUCT(resizable)->sdlWindow;
    CHECK(resizableSdl != NULL, "normal-hints: resizable has no SDL backing");
    XSizeHints openHints;
    memset(&openHints, 0, sizeof(openHints));
    openHints.flags = PMinSize | PResizeInc | PBaseSize;
    openHints.min_width = 80;
    openHints.min_height = 40;
    openHints.width_inc = 8;
    openHints.height_inc = 16;
    openHints.base_width = 80;
    openHints.base_height = 40;
    XSetWMNormalHints(display, resizable, &openHints);

    /* Driver-independent observable: the pure decoder must say resizable. This
     * is what fails without the fix, even under SDL_VIDEODRIVER=dummy.
     */
    CHECK(topLevelResizableFromNormalHints(resizable),
          "normal-hints: ranged size hints not decoded as resizable");
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(resizableSdl);
        CHECK((flags & SDL_WINDOW_RESIZABLE) != 0,
              "normal-hints: ranged size hints did not enable resize");
    }
    XDestroyWindow(display, resizable);

    /* Fixed-size dialog: PMinSize == PMaxSize. Stays non-resizable. */
    Window fixed = XCreateSimpleWindow(display, root, 0, 0, 200, 120, 0, 0, 0);
    CHECK(fixed != None, "normal-hints: fixed window creation failed");
    CHECK(XMapWindow(display, fixed), "normal-hints: fixed map failed");
    SDL_Window *fixedSdl = GET_WINDOW_STRUCT(fixed)->sdlWindow;
    CHECK(fixedSdl != NULL, "normal-hints: fixed has no SDL backing");
#if SDL_VERSION_ATLEAST(2, 0, 5)
    SDL_SetWindowResizable(fixedSdl, SDL_TRUE); /* start resizable to observe */
#endif
    XSizeHints fixedHints;
    memset(&fixedHints, 0, sizeof(fixedHints));
    fixedHints.flags = PMinSize | PMaxSize;
    fixedHints.min_width = fixedHints.max_width = 200;
    fixedHints.min_height = fixedHints.max_height = 120;
    XSetWMNormalHints(display, fixed, &fixedHints);
    CHECK(!topLevelResizableFromNormalHints(fixed),
          "normal-hints: fixed size hints decoded as resizable");
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(fixedSdl);
        CHECK((flags & SDL_WINDOW_RESIZABLE) == 0,
              "normal-hints: fixed size hints did not stay non-resizable");
    }

    /* Transition fixed -> ranged: dropping PMaxSize must re-enable resize and
     * clear the stale SDL maximum, otherwise the window stays effectively fixed
     * even once resize is on. The decoder decision is the driver-independent
     * observable; the max-clearing is applied in XSetWMNormalHints.
     */
    XSizeHints rangedHints;
    memset(&rangedHints, 0, sizeof(rangedHints));
    rangedHints.flags = PMinSize | PResizeInc;
    rangedHints.min_width = 100;
    rangedHints.min_height = 60;
    rangedHints.width_inc = 8;
    rangedHints.height_inc = 8;
    XSetWMNormalHints(display, fixed, &rangedHints);
    CHECK(topLevelResizableFromNormalHints(fixed),
          "normal-hints: fixed->ranged not decoded as resizable");
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(fixedSdl);
        CHECK((flags & SDL_WINDOW_RESIZABLE) != 0,
              "normal-hints: fixed->ranged did not re-enable resize");
    }
    XDestroyWindow(display, fixed);

    /* Motif precedence: a client that cleared MWM_FUNC_RESIZE owns the
     * decision. A later ranged WM_NORMAL_HINTS must NOT override it back to
     * resizable.
     */
    Atom motif = XInternAtom(display, "_MOTIF_WM_HINTS", False);
    CHECK(motif != None, "normal-hints: motif atom intern failed");
    Window motifOwned =
        XCreateSimpleWindow(display, root, 0, 0, 300, 200, 0, 0, 0);
    CHECK(motifOwned != None, "normal-hints: motif window creation failed");
    long noResize[5] = {
        0x1 /* MWM_HINTS_FUNCTIONS */,
        0x4 /* MWM_FUNC_MOVE, no RESIZE */,
        0,
        0,
        0,
    };
    CHECK(XChangeProperty(display, motifOwned, motif, motif, 32,
                          PropModeReplace, (unsigned char *) noResize, 5),
          "normal-hints: motif write failed");
    CHECK(XMapWindow(display, motifOwned), "normal-hints: motif map failed");
    SDL_Window *motifSdl = GET_WINDOW_STRUCT(motifOwned)->sdlWindow;
    CHECK(motifSdl != NULL, "normal-hints: motif window has no SDL backing");
    XSetWMNormalHints(display, motifOwned, &openHints);
    CHECK(!topLevelResizableFromNormalHints(motifOwned),
          "normal-hints: decoder did not defer to Motif functions");
    if (driverHonorsResizable) {
        Uint32 flags = SDL_GetWindowFlags(motifSdl);
        CHECK((flags & SDL_WINDOW_RESIZABLE) == 0,
              "normal-hints: WM_NORMAL_HINTS overrode Motif no-resize");
    }
    XDestroyWindow(display, motifOwned);
    return 1;
}

/* The drag-end resize-increment snap (snapTopLevelToResizeIncrements) replays
 * the ICCCM size = base + i * inc quantization a real WM performs, so a text-UI
 * client whose grid is whole font cells settles on an exact number of cells and
 * leaves no sub-cell remainder band. This exercises the pure axis arithmetic
 * (libx11CompatSnapAxisToIncrement) directly, driver-independent: base
 * anchoring, rounding DOWN to the nearest whole increment, and the two lower
 * clamps (never below the declared minimum, never below one increment above
 * base).
 */
static int test_snap_axis_to_increment(Display *display)
{
    (void) display; /* pure arithmetic; no X connection needed */
    /* Non-multiple rounds DOWN, anchored at base: base 80 + 8*i. 207 -> 80 +
     * ((207-80)/8)*8 = 80 + (127/8)*8 = 80 + 15*8 = 200.
     */
    CHECK(libx11CompatSnapAxisToIncrement(207, 8, 80, 40) == 200,
          "snap: 207 with base 80 inc 8 should round down to 200");
    /* Exact multiple is unchanged: 80 + 8*15 = 200. */
    CHECK(libx11CompatSnapAxisToIncrement(200, 8, 80, 80) == 200,
          "snap: exact multiple should be preserved");

    /* Just past a boundary drops to the boundary: 80 + 8*14 = 192; 199 -> 192.
     */
    CHECK(libx11CompatSnapAxisToIncrement(199, 8, 80, 40) == 192,
          "snap: one below a multiple should round down");

    /* Zero base (PBaseSize absent) anchors at 0: (1730/font)*font. With inc 12,
     * 1730 -> (1730/12)*12 = 144*12 = 1728. This is the xwpe remainder-band
     * case: a 1730px window snaps to 1728, killing the 2px band.
     */
    CHECK(libx11CompatSnapAxisToIncrement(1730, 12, 0, 12) == 1728,
          "snap: zero-base 1730 inc 12 should snap to 1728");

    /* Minimum clamp: rounding down would fall below min, and min sits above the
     * base+inc floor, so min wins. base 0 inc 20, current 30 -> (30/20)*20 =
     * 20, below min 50; base+inc is 20, so 50 (>= 20) is the final result.
     */
    CHECK(libx11CompatSnapAxisToIncrement(30, 20, 0, 50) == 50,
          "snap: result below min should clamp to min");

    /* Base size (i == 0) is reachable: a size in [base, base+inc) rounds down
     * to base, not up to base+inc. base 80 inc 8, current 84 -> 80 + (4/8)*8 =
     * 80.
     */
    CHECK(libx11CompatSnapAxisToIncrement(84, 8, 80, 0) == 80,
          "snap: a size within one increment of base rounds down to base");

    /* Both clamps active: pick the larger (min beats base+inc when min bigger).
     * base 80 inc 8 gives base+inc 88; min 100 is larger, so 100 wins.
     */
    CHECK(libx11CompatSnapAxisToIncrement(84, 8, 80, 100) == 100,
          "snap: min above base+inc should take precedence");

    /* Guard: non-positive increment is a no-op (returns current unchanged), so
     * a client that never published PResizeInc is never resized.
     */
    CHECK(libx11CompatSnapAxisToIncrement(137, 0, 0, 0) == 137,
          "snap: zero increment should leave the size unchanged");
    return 1;
}

/* ICCCM WM_TRANSIENT_FOR + modal hint must wire SDL_SetWindowModalFor; without
 * the modal hint, transient_for alone is a no-op for the modal call.
 */
static int test_icccm_transient_for_modal(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window parent = XCreateSimpleWindow(display, root, 0, 0, 128, 96, 0, 0, 0);
    Window child = XCreateSimpleWindow(display, root, 0, 0, 64, 48, 0, 0, 0);
    CHECK(parent != None && child != None, "transient: window creation failed");
    CHECK(XMapWindow(display, parent), "transient: parent map failed");
    CHECK(XMapWindow(display, child), "transient: child map failed");

    /* Plain transient_for without a modal hint should NOT mark applied; SDL2
     * has no non-modal parent primitive.
     */
    CHECK(XSetTransientForHint(display, child, parent),
          "transient: XSetTransientForHint failed");
    CHECK(!GET_WINDOW_STRUCT(child)->deferredTransientApplied,
          "transient: non-modal transient_for unexpectedly applied modal-for");
    CHECK(GET_WINDOW_STRUCT(child)->deferredTransientParent == parent,
          "transient: deferredTransientParent not recorded");

    Atom netWmState = XInternAtom(display, "_NET_WM_STATE", False);
    Atom modalAtom = XInternAtom(display, "_NET_WM_STATE_MODAL", False);
    Atom states[1] = {modalAtom};
    CHECK(XChangeProperty(display, child, netWmState, XA_CARDINAL, 32,
                          PropModeReplace, (unsigned char *) states, 1),
          "transient: malformed _NET_WM_STATE write failed");
    CHECK(!GET_WINDOW_STRUCT(child)->deferredTransientApplied,
          "transient: non-ATOM _NET_WM_STATE unexpectedly marked modal");

    /* Now add _NET_WM_STATE_MODAL and re-set transient_for: pairing should now
     * apply if SDL supports modal-for.
     */
    CHECK(XChangeProperty(display, child, netWmState, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) states, 1),
          "transient: _NET_WM_STATE write failed");
#if SDL_VERSION_ATLEAST(2, 0, 5)
    CHECK(GET_WINDOW_STRUCT(child)->deferredTransientApplied,
          "transient: modal hint did not trigger SDL_SetWindowModalFor");
#ifdef LIBX11_COMPAT_SDL3
    bool driverTracksParent =
        SDL_GetWindowParent(GET_WINDOW_STRUCT(child)->sdlWindow) ==
        GET_WINDOW_STRUCT(parent)->sdlWindow;
#endif

    GET_WINDOW_STRUCT(child)->deferredTransientApplied = False;
    XEvent event = {.xclient = {
                        .type = ClientMessage,
                        .window = child,
                        .message_type = netWmState,
                        .format = 32,
                        .data.l = {1 /* _NET_WM_STATE_ADD */, (long) modalAtom},
                    }};
    CHECK(XSendEvent(display, root, False,
                     SubstructureNotifyMask | SubstructureRedirectMask, &event),
          "transient: idempotent modal ClientMessage failed");
    CHECK(GET_WINDOW_STRUCT(child)->deferredTransientApplied,
          "transient: idempotent modal ADD did not reapply modal-for");
#endif

    /* Clear modal: applied flag must drop. */
    CHECK(XDeleteProperty(display, child, netWmState),
          "transient: XDeleteProperty(_NET_WM_STATE) failed");
    CHECK(!GET_WINDOW_STRUCT(child)->deferredTransientApplied,
          "transient: clearing modal did not drop applied flag");
#ifdef LIBX11_COMPAT_SDL3
    CHECK(!driverTracksParent ||
              SDL_GetWindowParent(GET_WINDOW_STRUCT(child)->sdlWindow) == NULL,
          "transient: clearing modal did not drop SDL3 native parent");
#endif

    /* XDeleteProperty(WM_TRANSIENT_FOR) clears the deferred parent. */
    CHECK(XChangeProperty(display, child, netWmState, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) states, 1),
          "transient: re-arming modal failed");
    CHECK(XDeleteProperty(display, child, XA_WM_TRANSIENT_FOR),
          "transient: XDeleteProperty(WM_TRANSIENT_FOR) failed");
    CHECK(GET_WINDOW_STRUCT(child)->deferredTransientParent == None,
          "transient: delete did not clear deferredTransientParent");

    /* Motif input mode also marks the child modal. Defer the transient pairing
     * here: write the property BEFORE the child has any realized SDL window by
     * destroying and recreating.
     */
    Window deferredChild =
        XCreateSimpleWindow(display, root, 0, 0, 32, 24, 0, 0, 0);
    CHECK(deferredChild != None, "transient: deferred child creation failed");
    Atom motif = XInternAtom(display, "_MOTIF_WM_HINTS", False);
    long mwm[5] = {
        0x4 /* MWM_HINTS_INPUT_MODE */,           0, 0,
        3 /* MWM_INPUT_FULL_APPLICATION_MODAL */, 0,
    };
    CHECK(XChangeProperty(display, deferredChild, motif, motif, 32,
                          PropModeReplace, (unsigned char *) mwm, 5),
          "transient: deferred MWM write failed");
    CHECK(XSetTransientForHint(display, deferredChild, parent),
          "transient: deferred XSetTransientForHint failed");
    /* deferredTransientParent stashed before realize. */
    CHECK(GET_WINDOW_STRUCT(deferredChild)->deferredTransientParent == parent,
          "transient: deferred path lost parent before realize");
    CHECK(XMapWindow(display, deferredChild),
          "transient: deferred child map failed");
#if SDL_VERSION_ATLEAST(2, 0, 5)
    CHECK(GET_WINDOW_STRUCT(deferredChild)->deferredTransientApplied,
          "transient: deferred realize did not apply modal-for");
#endif

    XDestroyWindow(display, deferredChild);

    /* Parent-realized-after-child: a Motif/Xt pattern where the modal child is
     * mapped first and the parent shell is mapped second. realizeTopLevelWindow
     * on the parent must scan top-level siblings for any whose
     * deferredTransientParent points at it and re-resolve the pairing.
     */
    Window lateParent =
        XCreateSimpleWindow(display, root, 0, 0, 144, 96, 0, 0, 0);
    Window earlyChild =
        XCreateSimpleWindow(display, root, 0, 0, 80, 48, 0, 0, 0);
    CHECK(lateParent != None && earlyChild != None,
          "transient: late-parent setup failed");
    Atom netWmState2 = XInternAtom(display, "_NET_WM_STATE", False);
    Atom modalAtom2 = XInternAtom(display, "_NET_WM_STATE_MODAL", False);
    Atom modalStates[1] = {modalAtom2};
    CHECK(XChangeProperty(display, earlyChild, netWmState2, XA_ATOM, 32,
                          PropModeReplace, (unsigned char *) modalStates, 1),
          "transient: early-child modal write failed");
    CHECK(XSetTransientForHint(display, earlyChild, lateParent),
          "transient: early-child transient hint failed");
    CHECK(XMapWindow(display, earlyChild), "transient: early-child map failed");
    /* Parent not yet realized: applyTransientForRelationship bails out. */
    CHECK(!GET_WINDOW_STRUCT(earlyChild)->deferredTransientApplied,
          "transient: child paired before parent existed");
    CHECK(XMapWindow(display, lateParent), "transient: late-parent map failed");
#if SDL_VERSION_ATLEAST(2, 0, 5)
    CHECK(GET_WINDOW_STRUCT(earlyChild)->deferredTransientApplied,
          "transient: late parent did not pick up waiting modal child");
#endif
    XDestroyWindow(display, earlyChild);
    XDestroyWindow(display, lateParent);

    XDestroyWindow(display, child);
    XDestroyWindow(display, parent);
    return 1;
}

static int test_windows(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window parent = XCreateSimpleWindow(display, root, 3, 4, 64, 48, 1, 0, 0);
    Window child1 = XCreateSimpleWindow(display, parent, 1, 2, 16, 16, 0, 0, 0);
    Window child2 = XCreateSimpleWindow(display, parent, 5, 6, 16, 16, 0, 0, 0);
    CHECK(parent != None && child1 != None && child2 != None,
          "window creation failed");

    Window normalTop =
        XCreateSimpleWindow(display, root, 12, 12, 32, 24, 0, 0, 0);
    CHECK(normalTop != None, "normal top-level window creation failed");
    CHECK(XMapWindow(display, normalTop), "normal top-level map failed");
    SDL_Window *normalSdl = GET_WINDOW_STRUCT(normalTop)->sdlWindow;
    CHECK(normalSdl != NULL, "normal top-level did not realize");
    CHECK((SDL_GetWindowFlags(normalSdl) & SDL_WINDOW_BORDERLESS) == 0,
          "normal top-level with X border_width 0 became SDL borderless");

    Window overrideTop =
        XCreateSimpleWindow(display, root, 16, 16, 32, 24, 0, 0, 0);
    CHECK(overrideTop != None, "override-redirect window creation failed");
    XSetWindowAttributes overrideAttrs;
    memset(&overrideAttrs, 0, sizeof(overrideAttrs));
    overrideAttrs.override_redirect = True;
    CHECK(XChangeWindowAttributes(display, overrideTop, CWOverrideRedirect,
                                  &overrideAttrs),
          "CWOverrideRedirect change failed");
    CHECK(XMapWindow(display, overrideTop), "override-redirect map failed");
    SDL_Window *overrideSdl = GET_WINDOW_STRUCT(overrideTop)->sdlWindow;
    CHECK(overrideSdl != NULL, "override-redirect top-level did not realize");
    Uint64 decorationFree = SDL_WINDOW_BORDERLESS;
#ifdef LIBX11_COMPAT_SDL3
    decorationFree |= SDL_WINDOW_POPUP_MENU;
#endif
    CHECK(
        (SDL_GetWindowFlags(overrideSdl) & decorationFree) != 0,
        "override-redirect top-level was neither an SDL popup nor borderless");

    Window partialTop =
        XCreateSimpleWindow(display, root, 20, 20, 64, 48, 0, 0, 0);
    Window partialChild =
        XCreateSimpleWindow(display, partialTop, 5, 7, 20, 16, 0, 0, 0);
    CHECK(partialTop != None && partialChild != None,
          "partial present window setup failed");
    CHECK(XMapWindow(display, partialTop), "partial present top map failed");
    CHECK(XMapWindow(display, partialChild),
          "partial present child map failed");
    WindowStruct *partialTopStruct = GET_WINDOW_STRUCT(partialTop);
    partialTopStruct->hasPresented = True;
    partialTopStruct->needsPresent = False;
    partialTopStruct->hasPresentRect = False;
    SDL_Rect partialDamage = {2, 3, 4, 5};
    presentDrawableRectIfVisible(partialChild, &partialDamage);
    CHECK(partialTopStruct->needsPresent,
          "child rectangle damage did not schedule top-level present");
    CHECK(partialTopStruct->hasPresentRect,
          "child rectangle damage did not store present rectangle");
    CHECK(partialTopStruct->presentRect.x == 7 &&
              partialTopStruct->presentRect.y == 10 &&
              partialTopStruct->presentRect.w == 4 &&
              partialTopStruct->presentRect.h == 5,
          "child rectangle damage was not translated to top-level coordinates");
    XDestroyWindow(display, partialTop);

    Window wideRectTop =
        XCreateSimpleWindow(display, root, 24, 24, 64, 48, 0, 0, 0);
    CHECK(wideRectTop != None, "wide rectangle present window setup failed");
    CHECK(XMapWindow(display, wideRectTop),
          "wide rectangle present map failed");
    GC wideRectGc = XCreateGC(display, wideRectTop, 0, NULL);
    CHECK(wideRectGc != NULL, "wide rectangle present GC failed");
    CHECK(XSetLineAttributes(display, wideRectGc, 9, LineSolid, CapButt,
                             JoinMiter),
          "wide rectangle line attributes failed");
    WindowStruct *wideRectTopStruct = GET_WINDOW_STRUCT(wideRectTop);
    wideRectTopStruct->hasPresented = True;
    wideRectTopStruct->needsPresent = False;
    wideRectTopStruct->hasPresentRect = False;
    CHECK(XDrawRectangle(display, wideRectTop, wideRectGc, 16, 16, 8, 8),
          "wide rectangle present draw failed");
    CHECK(wideRectTopStruct->needsPresent,
          "wide rectangle draw did not schedule a present");
    CHECK(wideRectTopStruct->hasPresentRect,
          "wide rectangle draw did not store a present rectangle");

    /* Wide-line XDrawRectangle stores the geometric rect inflated by the stroke
     * pad on each side (arcStrokePad returns lineWidth when > 1), matching what
     * arcDamageRect produces for arcs. For (16, 16, 8, 8) with lineWidth = 9
     * that is (7, 7, 27, 27). The previous "always full window" behavior was
     * over-conservative and defeated the dirty-region read-side coalescing.
     */
    CHECK(wideRectTopStruct->presentRect.x == 7 &&
              wideRectTopStruct->presentRect.y == 7 &&
              wideRectTopStruct->presentRect.w == 27 &&
              wideRectTopStruct->presentRect.h == 27,
          "wide rectangle draw did not store stroke-padded present rect");
    XFreeGC(display, wideRectGc);
    XDestroyWindow(display, wideRectTop);

    Cursor fontCursor = XCreateFontCursor(display, XC_left_ptr);
    CHECK(fontCursor != None, "XCreateFontCursor failed");
    CHECK(XDefineCursor(display, parent, fontCursor), "XDefineCursor failed");
    XColor cursorFg = {.red = 0xffff, .green = 0, .blue = 0};
    XColor cursorBg = {.red = 0, .green = 0, .blue = 0xffff};
    CHECK(XRecolorCursor(display, fontCursor, &cursorFg, &cursorBg),
          "XRecolorCursor failed");
    XSetWindowAttributes cursorAttrs;
    memset(&cursorAttrs, 0, sizeof(cursorAttrs));
    cursorAttrs.cursor = fontCursor;
    CHECK(XChangeWindowAttributes(display, child1, CWCursor, &cursorAttrs),
          "CWCursor XChangeWindowAttributes failed");
    CHECK(XUndefineCursor(display, child1), "XUndefineCursor failed");

    Window gotRoot = None;
    int x = 0, y = 0;
    unsigned int width = 0, height = 0, border = 0, depth = 0;
    CHECK(XGetGeometry(display, parent, &gotRoot, &x, &y, &width, &height,
                       &border, &depth),
          "XGetGeometry failed");
    CHECK(gotRoot == root && x == 3 && y == 4 && width == 64 && height == 48 &&
              border == 1,
          "XGetGeometry returned unexpected parent geometry");

    Window colormapList[2] = {child1, child2};
    CHECK(XSetWMColormapWindows(display, parent, colormapList, 2),
          "XSetWMColormapWindows failed");
    colormapList[0] = parent;
    Window *colormapBack = NULL;
    int colormapCount = 0;
    CHECK(XGetWMColormapWindows(display, parent, &colormapBack, &colormapCount),
          "XGetWMColormapWindows failed");
    CHECK(colormapCount == 2 && colormapBack[0] == child1 &&
              colormapBack[1] == child2,
          "WM_COLORMAP_WINDOWS was not deep-copied");
    XFree(colormapBack);
    int (*oldErrorHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(ignored_error);
    CHECK(!XSetWMColormapWindows(display, parent, colormapList, -1),
          "XSetWMColormapWindows accepted a negative count");
    Window invalidColormapWindow = (Window) fontCursor;
    CHECK(!XSetWMColormapWindows(display, parent, &invalidColormapWindow, 1),
          "XSetWMColormapWindows accepted a non-window entry");
    XSetErrorHandler(oldErrorHandler);

    CHECK(XSetWindowBorder(display, parent, 0xff00ff00),
          "XSetWindowBorder failed");
    CHECK(XSetWindowBorderWidth(display, parent, 3),
          "XSetWindowBorderWidth failed");
    CHECK(XGetGeometry(display, parent, &gotRoot, &x, &y, &width, &height,
                       &border, &depth),
          "XGetGeometry after border width failed");
    CHECK(border == 3, "XSetWindowBorderWidth did not update geometry");
    Pixmap borderPixmap =
        XCreatePixmap(display, parent, 4, 4, DefaultDepth(display, 0));
    CHECK(borderPixmap != None, "border pixmap creation failed");
    CHECK(XSetWindowBorderPixmap(display, parent, borderPixmap),
          "XSetWindowBorderPixmap failed");
    oldErrorHandler = XSetErrorHandler(ignored_error);
    CHECK(!XSetWindowBorderPixmap(display, parent, child1),
          "XSetWindowBorderPixmap accepted a non-pixmap");
    XSetErrorHandler(oldErrorHandler);
    XFreePixmap(display, borderPixmap);

    Atom lifetimeProperty =
        XInternAtom(display, "SDL2X11_LIFETIME_PROPERTY", False);
    unsigned long firstValue = 0x01020304;
    unsigned long secondValue[2] = {0x05060708, 0x090a0b0c};
    CHECK(XChangeProperty(display, parent, lifetimeProperty, XA_CARDINAL, 32,
                          PropModeReplace, (unsigned char *) &firstValue, 1),
          "initial XChangeProperty failed");
    CHECK(XChangeProperty(display, parent, lifetimeProperty, XA_CARDINAL, 32,
                          PropModeReplace, (unsigned char *) secondValue, 2),
          "replacement XChangeProperty failed");
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long itemCount = 0;
    unsigned long bytesAfter = 0;
    unsigned char *propertyData = NULL;
    CHECK(XGetWindowProperty(display, parent, lifetimeProperty, 0, 4, False,
                             XA_CARDINAL, &actualType, &actualFormat,
                             &itemCount, &bytesAfter, &propertyData) == Success,
          "XGetWindowProperty failed for replacement property");
    CHECK(actualType == XA_CARDINAL && actualFormat == 32 && itemCount == 2 &&
              bytesAfter == 0,
          "replacement property metadata was incorrect");
    XFree(propertyData);
    CHECK(XDeleteProperty(display, parent, lifetimeProperty),
          "XDeleteProperty failed");
    CHECK(XGetWindowProperty(display, parent, lifetimeProperty, 0, 1, False,
                             XA_CARDINAL, &actualType, &actualFormat,
                             &itemCount, &bytesAfter, &propertyData) == Success,
          "XGetWindowProperty failed after delete");
    CHECK(actualType == None && itemCount == 0 && bytesAfter == 0,
          "deleted property was still visible");

    Window queryRoot = None;
    Window queryParent = None;
    Window *children = NULL;
    unsigned int nchildren = 0;
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree failed");
    CHECK(queryRoot == root && queryParent == root && nchildren == 2 &&
              children[0] == child1 && children[1] == child2,
          "XQueryTree returned unexpected children");
    XFree(children);
    CHECK(!addChildToWindow(parent, child1),
          "addChildToWindow accepted a duplicate child");
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after duplicate insert failed");
    CHECK(nchildren == 2 && children[0] == child1 && children[1] == child2,
          "duplicate child insertion changed child order");
    XFree(children);

    Window reparentOld =
        XCreateSimpleWindow(display, root, 20, 20, 40, 40, 0, 0, 0);
    Window reparentNew =
        XCreateSimpleWindow(display, root, 30, 30, 40, 40, 0, 0, 0);
    Window reparentChild =
        XCreateSimpleWindow(display, reparentOld, 1, 1, 10, 10, 0, 0, 0);
    CHECK(reparentOld != None && reparentNew != None && reparentChild != None,
          "unmapped reparent setup failed");
    XSelectInput(display, reparentChild, StructureNotifyMask | ExposureMask);
    CHECK(XReparentWindow(display, reparentChild, reparentNew, 7, 8),
          "unmapped XReparentWindow failed");
    XEvent reparentEvent;
    CHECK(XCheckTypedWindowEvent(display, reparentChild, ReparentNotify,
                                 &reparentEvent),
          "unmapped reparent did not post ReparentNotify");
    CHECK(reparentEvent.xreparent.parent == reparentNew &&
              reparentEvent.xreparent.x == 7 && reparentEvent.xreparent.y == 8,
          "unmapped ReparentNotify fields were incorrect");
    CHECK(!XCheckTypedWindowEvent(display, reparentChild, ConfigureNotify,
                                  &reparentEvent),
          "unmapped reparent posted a spurious ConfigureNotify");
    CHECK(!XCheckTypedWindowEvent(display, reparentChild, MapNotify,
                                  &reparentEvent),
          "unmapped reparent posted a spurious MapNotify");
    CHECK(!XCheckTypedWindowEvent(display, reparentChild, UnmapNotify,
                                  &reparentEvent),
          "unmapped reparent posted a spurious UnmapNotify");
    CHECK(
        !XCheckTypedWindowEvent(display, reparentChild, Expose, &reparentEvent),
        "unmapped reparent posted a spurious Expose");
    CHECK(XGetGeometry(display, reparentChild, &gotRoot, &x, &y, &width,
                       &height, &border, &depth),
          "XGetGeometry after unmapped reparent failed");
    CHECK(x == 7 && y == 8, "unmapped reparent did not update geometry");
    XDestroyWindow(display, reparentOld);
    XDestroyWindow(display, reparentNew);

    XCirculateSubwindowsUp(display, parent);
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after unmapped circulate-up failed");
    CHECK(nchildren == 2 && children[0] == child1 && children[1] == child2,
          "XCirculateSubwindowsUp changed unmapped children");
    XFree(children);

    XRaiseWindow(display, child1);
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after raise failed");
    CHECK(nchildren == 2 && children[1] == child1,
          "XRaiseWindow did not move child to top");
    XFree(children);

    XLowerWindow(display, child1);
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after lower failed");
    CHECK(nchildren == 2 && children[0] == child1,
          "XLowerWindow did not move child to bottom");
    XFree(children);

    XMapRaised(display, child1);
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after map-raised failed");
    CHECK(nchildren == 2 && children[1] == child1,
          "XMapRaised did not move child to top");
    XFree(children);

    XWindowChanges stackChanges;
    memset(&stackChanges, 0, sizeof(stackChanges));
    stackChanges.sibling = child2;
    stackChanges.stack_mode = Below;
    CHECK(XConfigureWindow(display, child1, CWSibling | CWStackMode,
                           &stackChanges),
          "sibling restack below failed");
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after sibling restack below failed");
    CHECK(nchildren == 2 && children[0] == child1 && children[1] == child2,
          "sibling restack below returned unexpected child order");
    XFree(children);
    stackChanges.stack_mode = Above;
    CHECK(XConfigureWindow(display, child1, CWSibling | CWStackMode,
                           &stackChanges),
          "sibling restack above failed");
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after sibling restack above failed");
    CHECK(nchildren == 2 && children[0] == child2 && children[1] == child1,
          "sibling restack above returned unexpected child order");
    XFree(children);

    XEvent visibility;
    XSelectInput(display, child1, VisibilityChangeMask);
    Window delayedParent =
        XCreateSimpleWindow(display, root, 10, 10, 32, 32, 0, 0, 0);
    Window delayedChild =
        XCreateSimpleWindow(display, delayedParent, 1, 1, 8, 8, 0, 0, 0);
    CHECK(delayedParent != None && delayedChild != None,
          "delayed map window creation failed");
    XSelectInput(display, delayedParent, SubstructureNotifyMask);
    XSelectInput(display, delayedChild, StructureNotifyMask | ExposureMask);
    CHECK(XMapWindow(display, delayedChild),
          "mapping child of unmapped parent failed");
    CHECK(expect_map_state(display, delayedChild, IsUnviewable),
          "child mapped under unmapped parent should be unviewable");
    CHECK(GET_WINDOW_STRUCT(delayedParent)->sdlTexture == NULL,
          "unmapped parent should not merge map-requested child backing");
    CHECK(
        !XCheckTypedWindowEvent(display, delayedParent, MapNotify, &visibility),
        "map-requested child notified parent before ancestor mapped");
    CHECK(
        !XCheckTypedWindowEvent(display, delayedChild, MapNotify, &visibility),
        "map-requested child notified itself before ancestor mapped");
    CHECK(XMapWindow(display, delayedParent), "mapping delayed parent failed");
    CHECK(expect_map_state(display, delayedChild, IsViewable),
          "map-requested child was not viewable after parent map");
    CHECK(
        XCheckTypedWindowEvent(display, delayedParent, MapNotify, &visibility),
        "map-requested child did not notify parent on realization");
    CHECK(visibility.xmap.event == delayedParent &&
              visibility.xmap.window == delayedChild,
          "map-requested child parent MapNotify fields were wrong");
    CHECK(XCheckTypedWindowEvent(display, delayedChild, MapNotify, &visibility),
          "map-requested child did not notify itself on realization");
    CHECK(visibility.xmap.event == delayedChild &&
              visibility.xmap.window == delayedChild,
          "map-requested child self MapNotify fields were wrong");
    CHECK(XCheckTypedWindowEvent(display, delayedChild, Expose, &visibility),
          "map-requested child did not receive realization Expose");
    CHECK(visibility.xexpose.x == 0 && visibility.xexpose.y == 0 &&
              visibility.xexpose.width == 8 && visibility.xexpose.height == 8 &&
              visibility.xexpose.count == 0,
          "map-requested child realization Expose fields were wrong");
    CHECK(XUnmapWindow(display, delayedParent),
          "unmapping delayed parent failed");
    CHECK(expect_map_state(display, delayedChild, IsUnviewable),
          "unmapping ancestor should leave descendant unviewable");
    CHECK(XMapWindow(display, delayedParent),
          "remapping delayed parent failed");
    CHECK(expect_map_state(display, delayedChild, IsViewable),
          "descendant did not become viewable after ancestor remap");
    CHECK(XCheckTypedWindowEvent(display, delayedChild, Expose, &visibility),
          "mapped descendant did not receive Expose after ancestor remap");
    CHECK(visibility.xexpose.x == 0 && visibility.xexpose.y == 0 &&
              visibility.xexpose.width == 8 && visibility.xexpose.height == 8 &&
              visibility.xexpose.count == 0,
          "mapped descendant remap Expose fields were wrong");
    XDestroyWindow(display, delayedParent);

    Window inputParent =
        XCreateSimpleWindow(display, root, 12, 12, 40, 40, 0, 0, 0);
    CHECK(inputParent != None, "InputOnly map parent creation failed");
    CHECK(XMapWindow(display, inputParent), "InputOnly map parent failed");
    XSetWindowAttributes inputAttrs;
    memset(&inputAttrs, 0, sizeof(inputAttrs));
    Window directInput =
        XCreateWindow(display, inputParent, 0, 0, 20, 20, 0, CopyFromParent,
                      InputOnly, CopyFromParent, 0, &inputAttrs);
    CHECK(directInput != None, "direct InputOnly child creation failed");
    XSelectInput(display, directInput, StructureNotifyMask | ExposureMask);
    last_error_code = 0;
    oldErrorHandler = XSetErrorHandler(record_error);
    CHECK(XMapRaised(display, directInput), "direct InputOnly map failed");
    XSetErrorHandler(oldErrorHandler);
    CHECK(last_error_code == 0,
          "mapping direct InputOnly child generated an X error");
    CHECK(expect_map_state(display, directInput, IsViewable),
          "direct InputOnly child was not viewable after map");
    CHECK(XCheckTypedWindowEvent(display, directInput, MapNotify, &visibility),
          "direct InputOnly child did not receive MapNotify");
    CHECK(!XCheckTypedWindowEvent(display, directInput, Expose, &visibility),
          "direct InputOnly child received Expose");

    Window delayedInputParent =
        XCreateSimpleWindow(display, root, 14, 14, 40, 40, 0, 0, 0);
    Window delayedInput = XCreateWindow(display, delayedInputParent, 0, 0, 20,
                                        20, 0, CopyFromParent, InputOnly,
                                        CopyFromParent, 0, &inputAttrs);
    CHECK(delayedInputParent != None && delayedInput != None,
          "delayed InputOnly setup failed");
    XSelectInput(display, delayedInputParent, SubstructureNotifyMask);
    XSelectInput(display, delayedInput, StructureNotifyMask | ExposureMask);
    CHECK(XMapWindow(display, delayedInput),
          "mapping InputOnly child under unmapped parent failed");
    CHECK(expect_map_state(display, delayedInput, IsUnviewable),
          "delayed InputOnly child should be unviewable before parent map");
    last_error_code = 0;
    oldErrorHandler = XSetErrorHandler(record_error);
    CHECK(XMapWindow(display, delayedInputParent),
          "mapping delayed InputOnly parent failed");
    XSetErrorHandler(oldErrorHandler);
    CHECK(last_error_code == 0,
          "realizing delayed InputOnly child generated an X error");
    CHECK(expect_map_state(display, delayedInput, IsViewable),
          "delayed InputOnly child was not viewable after parent map");
    CHECK(XCheckTypedWindowEvent(display, delayedInput, MapNotify, &visibility),
          "delayed InputOnly child did not receive MapNotify");
    CHECK(!XCheckTypedWindowEvent(display, delayedInput, Expose, &visibility),
          "delayed InputOnly child received Expose");
    XDestroyWindow(display, delayedInputParent);
    XDestroyWindow(display, inputParent);
    while (XPending(display)) {
        XNextEvent(display, &visibility);
    }

    Window delayedSubParent =
        XCreateSimpleWindow(display, root, 0, 0, 24, 24, 0, 0, 0);
    Window delayedSubChild =
        XCreateSimpleWindow(display, delayedSubParent, 1, 1, 8, 8, 0, 0, 0);
    CHECK(delayedSubParent != None && delayedSubChild != None,
          "delayed XMapSubwindows setup failed");
    CHECK(XMapWindow(display, delayedSubParent),
          "mapping XMapSubwindows parent failed");
    Window directMapChild =
        XCreateSimpleWindow(display, delayedSubParent, 4, 4, 8, 8, 0, 0, 0);
    CHECK(directMapChild != None, "direct child map setup failed");
    CHECK(GET_WINDOW_STRUCT(directMapChild)->sdlWindow == NULL,
          "child window unexpectedly owns an SDL window");
    CHECK(XMapWindow(display, directMapChild),
          "mapping child of mapped parent failed");
    CHECK(GET_WINDOW_STRUCT(directMapChild)->mapState == Mapped,
          "direct child map did not mark child mapped");
    GET_WINDOW_STRUCT(delayedSubChild)->mapState = MapRequested;
    CHECK(XMapSubwindows(display, delayedSubParent),
          "XMapSubwindows with map-requested child failed");
    CHECK(expect_map_state(display, delayedSubChild, IsViewable),
          "XMapSubwindows skipped map-requested child");
    XDestroyWindow(display, delayedSubParent);

    XMapWindow(display, parent);
    XMapSubwindows(display, parent);
    CHECK(expect_map_state(display, child1, IsViewable),
          "child1 was not viewable");
    CHECK(expect_map_state(display, child2, IsViewable),
          "child2 was not viewable");
    SDL_Renderer *childRenderer = getWindowRenderer(child2);
    SDL_Rect viewport;
    SDL_RenderGetViewport(childRenderer, &viewport);
    CHECK(viewport.x == 5 && viewport.y == 6 && viewport.w == 16 &&
              viewport.h == 16,
          "child renderer viewport did not use top-left X coordinates");
    SDL_Rect negativeViewport = {.x = -5, .y = -6, .w = 16, .h = 16};
    CHECK(SDL_RenderSetViewport(childRenderer, &negativeViewport) == 0,
          "negative viewport setup failed");
    SDL_Rect negativeRead = {.x = 0, .y = 0, .w = 16, .h = 16};
    SDL_Surface *negativeSurface =
        getRenderSurfaceRect(childRenderer, &negativeRead);
    CHECK(negativeSurface != NULL,
          "getRenderSurfaceRect failed for negative viewport");
    SDL_FreeSurface(negativeSurface);
    CHECK(SDL_RenderSetViewport(childRenderer, &viewport) == 0,
          "viewport restore failed");
    GC childClipGc = XCreateGC(display, parent, 0, NULL);
    CHECK(childClipGc != NULL, "ClipByChildren GC creation failed");

    /* Earlier in this test child1 was stacked above child2, so child2's (0, 0,
     * 4, 4) corner now falls under child1 and the sibling occlusion clip would
     * drop the fill before it ever reaches parent's shared backing. Raise
     * child2 back to the top so the ClipByChildren probe is testing what it
     * intends to test: that XClearArea on parent does NOT erase the pixels that
     * map to a mapped child's frame.
     */
    XRaiseWindow(display, child2);
    CHECK(XSetForeground(display, childClipGc, 0xFFFFFFFF),
          "ClipByChildren parent clear setup failed");
    CHECK(XFillRectangle(display, parent, childClipGc, 0, 0, 32, 32),
          "ClipByChildren parent initial fill failed");
    CHECK(XSetForeground(display, childClipGc, 0xFF112233),
          "ClipByChildren child draw setup failed");
    CHECK(XFillRectangle(display, child2, childClipGc, 0, 0, 4, 4),
          "ClipByChildren child fill failed");
    CHECK(XClearArea(display, parent, 0, 0, 32, 32, False),
          "ClipByChildren parent clear failed");
    SDL_Renderer *parentRenderer = getWindowRenderer(parent);
    SDL_Surface *clipSurface = getRenderSurface(parentRenderer);
    CHECK(clipSurface != NULL, "ClipByChildren readback failed");
    CHECK(pixel_is_rgb(clipSurface, 5, 6, 17, 34, 51),
          "parent clear erased mapped child contents");
    SDL_FreeSurface(clipSurface);
    XFreeGC(display, childClipGc);

    /* Restore the pre-probe stacking order so the XCirculateSubwindowsUp test
     * below still sees [child2, child1] and raises child2 to the top as
     * expected.
     */
    XLowerWindow(display, child2);
    CHECK(
        XCheckTypedWindowEvent(display, child1, VisibilityNotify, &visibility),
        "VisibilityNotify was not delivered for mapped child");
    CHECK(visibility.xvisibility.state == VisibilityUnobscured ||
              visibility.xvisibility.state == VisibilityPartiallyObscured ||
              visibility.xvisibility.state == VisibilityFullyObscured,
          "VisibilityNotify returned invalid state");

    XSelectInput(display, parent, ExposureMask);
    XSelectInput(display, child2, StructureNotifyMask);
    while (XCheckTypedWindowEvent(display, parent, Expose, &visibility)) {
    }
    while (
        XCheckTypedWindowEvent(display, child2, ConfigureNotify, &visibility)) {
    }
    CHECK(XMoveWindow(display, child2, 9, 10), "child move configure failed");
    CHECK(XCheckTypedWindowEvent(display, child2, ConfigureNotify, &visibility),
          "child move did not post ConfigureNotify");
    CHECK(visibility.xconfigure.x == 9 && visibility.xconfigure.y == 10,
          "child move ConfigureNotify coordinates were incorrect");
    CHECK(XCheckTypedWindowEvent(display, parent, Expose, &visibility),
          "child move did not expose uncovered parent pixels");
    CHECK(visibility.xexpose.x == 5 && visibility.xexpose.y == 6,
          "parent Expose after child move used unexpected coordinates");

    Window moveTop =
        XCreateSimpleWindow(display, root, 140, 140, 40, 40, 0, 0, 0);
    Window moveChild =
        XCreateSimpleWindow(display, moveTop, 4, 4, 12, 12, 0, 0, 0);
    CHECK(moveTop != None && moveChild != None,
          "overlapping child move setup failed");
    XSelectInput(display, moveTop, ExposureMask);
    XSelectInput(display, moveChild, StructureNotifyMask | ExposureMask);
    CHECK(XMapWindow(display, moveTop), "child move top map failed");
    CHECK(XMapWindow(display, moveChild), "child move child map failed");
    GC moveGc = XCreateGC(display, moveChild, 0, NULL);
    CHECK(moveGc, "child move GC failed");
    CHECK(XSetForeground(display, moveGc, 0xFF112233),
          "child move color setup failed");
    CHECK(XFillRectangle(display, moveChild, moveGc, 0, 0, 12, 12),
          "child move fill failed");
    while (XCheckWindowEvent(display, moveTop, ExposureMask, &visibility)) {
    }
    while (XCheckWindowEvent(display, moveChild,
                             StructureNotifyMask | ExposureMask, &visibility)) {
    }
    WindowStruct *moveTopStruct = GET_WINDOW_STRUCT(moveTop);
    moveTopStruct->hasPresented = True;
    moveTopStruct->needsPresent = False;
    moveTopStruct->hasPresentRect = False;
    CHECK(XMoveWindow(display, moveChild, 8, 8),
          "overlapping child move configure failed");
    SDL_Renderer *moveRenderer = getWindowRenderer(moveTop);
    SDL_Surface *moveSurface = getRenderSurface(moveRenderer);
    CHECK(moveSurface, "overlapping child move readback failed");
    CHECK(pixel_is_rgb(moveSurface, 8, 8, 17, 34, 51),
          "overlapping child move did not preserve child contents");
    SDL_FreeSurface(moveSurface);
    CHECK(moveTopStruct->needsPresent && moveTopStruct->hasPresentRect,
          "overlapping child move did not schedule preserved contents");
    CHECK(moveTopStruct->presentRect.x == 4 &&
              moveTopStruct->presentRect.y == 4 &&
              moveTopStruct->presentRect.w == 16 &&
              moveTopStruct->presentRect.h == 16,
          "overlapping child move present rect missed old or new footprint");
    XFreeGC(display, moveGc);
    XDestroyWindow(display, moveTop);

    Window mappedParent =
        XCreateSimpleWindow(display, root, 70, 70, 64, 64, 0, 0, 0);
    Window mappedChild =
        XCreateSimpleWindow(display, mappedParent, 2, 3, 12, 12, 0, 0, 0);
    CHECK(mappedParent != None && mappedChild != None,
          "mapped reparent setup failed");
    XSelectInput(display, mappedChild, StructureNotifyMask | ExposureMask);
    CHECK(XMapWindow(display, mappedParent),
          "mapped reparent parent map failed");
    CHECK(XMapWindow(display, mappedChild), "mapped reparent child map failed");
    while (XCheckWindowEvent(display, mappedChild,
                             StructureNotifyMask | ExposureMask,
                             &reparentEvent)) {
    }
    CHECK(XReparentWindow(display, mappedChild, root, 90, 91),
          "child to top-level XReparentWindow failed");
    CHECK(expect_map_state(display, mappedChild, IsViewable),
          "child to top-level reparent did not keep mapped state");
    CHECK(GET_WINDOW_STRUCT(mappedChild)->sdlWindow != NULL,
          "child to top-level reparent did not realize an SDL window");
    CHECK(GET_WINDOW_STRUCT(mappedChild)->hasPresented,
          "child to top-level reparent did not present before show");
    CHECK(XCheckWindowEvent(display, mappedChild, StructureNotifyMask,
                            &reparentEvent),
          "child to top-level did not post UnmapNotify");
    CHECK(reparentEvent.type == UnmapNotify &&
              !reparentEvent.xunmap.from_configure,
          "child to top-level first structure event was not UnmapNotify");
    CHECK(XCheckWindowEvent(display, mappedChild, StructureNotifyMask,
                            &reparentEvent),
          "child to top-level did not post ReparentNotify");
    CHECK(reparentEvent.type == ReparentNotify &&
              reparentEvent.xreparent.parent == root &&
              reparentEvent.xreparent.x == 90 &&
              reparentEvent.xreparent.y == 91,
          "child to top-level ReparentNotify fields were incorrect");
    CHECK(XCheckWindowEvent(display, mappedChild, StructureNotifyMask,
                            &reparentEvent),
          "child to top-level did not post MapNotify");
    CHECK(reparentEvent.type == MapNotify,
          "child to top-level third structure event was not MapNotify");
    CHECK(!XCheckTypedWindowEvent(display, mappedChild, ConfigureNotify,
                                  &reparentEvent),
          "child to top-level posted a spurious ConfigureNotify");
    CHECK(XReparentWindow(display, mappedChild, mappedParent, 4, 5),
          "top-level to child XReparentWindow failed");
    CHECK(expect_map_state(display, mappedChild, IsViewable),
          "top-level to child reparent did not keep mapped state");
    CHECK(XCheckWindowEvent(display, mappedChild, StructureNotifyMask,
                            &reparentEvent),
          "top-level to child did not post UnmapNotify");
    CHECK(reparentEvent.type == UnmapNotify &&
              !reparentEvent.xunmap.from_configure,
          "top-level to child first structure event was not UnmapNotify");
    CHECK(XCheckWindowEvent(display, mappedChild, StructureNotifyMask,
                            &reparentEvent),
          "top-level to child did not post ReparentNotify");
    CHECK(reparentEvent.type == ReparentNotify &&
              reparentEvent.xreparent.parent == mappedParent &&
              reparentEvent.xreparent.x == 4 && reparentEvent.xreparent.y == 5,
          "top-level to child ReparentNotify fields were incorrect");
    CHECK(XCheckWindowEvent(display, mappedChild, StructureNotifyMask,
                            &reparentEvent),
          "top-level to child did not post MapNotify");
    CHECK(reparentEvent.type == MapNotify,
          "top-level to child third structure event was not MapNotify");
    CHECK(!XCheckTypedWindowEvent(display, mappedChild, ConfigureNotify,
                                  &reparentEvent),
          "top-level to child posted a spurious ConfigureNotify");
    XDestroyWindow(display, mappedParent);

    XCirculateSubwindowsUp(display, parent);
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after circulate-up failed");
    CHECK(nchildren == 2 && children[0] == child1 && children[1] == child2,
          "XCirculateSubwindowsUp did not raise lowest occluded child");
    XFree(children);

    XCirculateSubwindows(display, parent, LowerHighest);
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after circulate-down failed");
    CHECK(nchildren == 2 && children[0] == child2 && children[1] == child1,
          "XCirculateSubwindows Down did not lower highest occluding child");
    XFree(children);

    Window farParent =
        XCreateSimpleWindow(display, root, 0, 0, 80, 24, 0, 0, 0);
    Window farChild1 =
        XCreateSimpleWindow(display, farParent, 1, 2, 16, 16, 0, 0, 0);
    Window farChild2 =
        XCreateSimpleWindow(display, farParent, 40, 2, 16, 16, 0, 0, 0);
    CHECK(farParent != None && farChild1 != None && farChild2 != None,
          "non-overlap window creation failed");
    XMapWindow(display, farParent);
    XMapSubwindows(display, farParent);
    XCirculateSubwindowsUp(display, farParent);
    CHECK(XQueryTree(display, farParent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after non-overlap circulate-up failed");
    CHECK(
        nchildren == 2 && children[0] == farChild1 && children[1] == farChild2,
        "XCirculateSubwindowsUp changed non-overlapping siblings");
    XFree(children);
    XCirculateSubwindowsDown(display, farParent);
    CHECK(XQueryTree(display, farParent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after non-overlap circulate-down failed");
    CHECK(
        nchildren == 2 && children[0] == farChild1 && children[1] == farChild2,
        "XCirculateSubwindowsDown changed non-overlapping siblings");
    XFree(children);
    XDestroyWindow(display, farParent);

    XUnmapSubwindows(display, parent);
    CHECK(expect_map_state(display, child1, IsUnmapped),
          "child1 was not unmapped");
    CHECK(expect_map_state(display, child2, IsUnmapped),
          "child2 was not unmapped");

    XDestroySubwindows(display, parent);
    CHECK(XQueryTree(display, parent, &queryRoot, &queryParent, &children,
                     &nchildren),
          "XQueryTree after destroy-subwindows failed");
    CHECK(nchildren == 0, "XDestroySubwindows did not remove all children");
    XFree(children);

    XDestroyWindow(display, parent);
    XDestroyWindow(display, normalTop);
    XDestroyWindow(display, overrideTop);
    XFreeCursor(display, fontCursor);
    while (XPending(display)) {
        XEvent pending;
        XNextEvent(display, &pending);
    }
    return 1;
}

static int test_wide_text(Display *display)
{
    XFontSet small =
        XCreateFontSet(display, "*medium*-r-*--14*", NULL, NULL, NULL);
    XFontSet large =
        XCreateFontSet(display, "*medium*-r-*--18*", NULL, NULL, NULL);
    CHECK(small && large, "wide text font sets did not load");

    /* U+00E9 occupies one cell even though it encodes to two UTF-8 bytes. */
    enum { CELL = 7, LARGE_CELL = 9 };
    CHECK(XwcTextEscapement(small, L"A", 1) == CELL &&
              XwcTextEscapement(large, L"A", 1) == LARGE_CELL,
          "wide text fixture fonts have unexpected cell widths");
    wchar_t wide[] = L"\u00e9A";
    const char utf8[] =
        "\xc3\xa9"
        "A";
    XRectangle wcInk, wcLogical;
    CHECK(XmbTextEscapement(small, utf8, 3) == 3 * CELL &&
              Xutf8TextEscapement(small, utf8, 3) == 3 * CELL,
          "byte-oriented font-set escapement changed");
    CHECK(XwcTextEscapement(small, wide, 2) == 2 * CELL &&
              XwcTextExtents(small, wide, 2, &wcInk, &wcLogical) == 2 * CELL &&
              wcInk.width == 2 * CELL && wcLogical.width == 2 * CELL,
          "wide metrics counted UTF-8 bytes as fixed cells");
    CHECK(XwcTextEscapement(NULL, wide, 2) == 16,
          "fontless wide escapement should use eight pixels per character");
    CHECK(XwcTextEscapement(small, L"\u20ac\0A", 3) == 3 * CELL,
          "wide metrics lost a three-byte character or a length-counted NUL");

    XRectangle ink[2], logical[2];
    XRectangle expectedInk = wcInk, expectedLogical = wcLogical;
    XRectangle firstInk = expectedInk, firstLogical = expectedLogical;
    firstInk.width = firstLogical.width = CELL;
    XRectangle secondInk = firstInk, secondLogical = firstLogical;
    secondInk.x = secondLogical.x = CELL;
    int count = -1;
    CHECK(XwcTextPerCharExtents(small, wide, 2, ink, logical, 2, &count, &wcInk,
                                &wcLogical) &&
              count == 2,
          "wide per-character extents did not report two characters");
    CHECK(!memcmp(&ink[0], &firstInk, sizeof(firstInk)) &&
              !memcmp(&ink[1], &secondInk, sizeof(secondInk)) &&
              !memcmp(&logical[0], &firstLogical, sizeof(firstLogical)) &&
              !memcmp(&logical[1], &secondLogical, sizeof(secondLogical)) &&
              !memcmp(&wcInk, &expectedInk, sizeof(wcInk)) &&
              !memcmp(&wcLogical, &expectedLogical, sizeof(wcLogical)),
          "wide per-character rectangles or overall extents differ");
    ink[0].width = ink[1].width = wcInk.width = wcLogical.width = 999;
    CHECK(
        !XwcTextPerCharExtents(small, wide, 2, ink, NULL, 1, &count, &wcInk,
                               &wcLogical) &&
            count == 2 && ink[0].width == firstInk.width &&
            ink[1].width == 999 && wcInk.width == 999 && wcLogical.width == 999,
        "short per-character array lost required size or wrote past capacity");
    CHECK(XwcTextPerCharExtents(small, L"", 0, NULL, NULL, 0, &count, &wcInk,
                                &wcLogical) &&
              count == 0 && wcInk.width == 0 && wcInk.height == 0 &&
              wcLogical.width == 0 && wcLogical.height == 0,
          "empty wide run has nonempty per-character extents");

    enum { LONG_RUN = SHRT_MAX / CELL + 2 };
    wchar_t longRun[LONG_RUN];
    XRectangle longInk[LONG_RUN];
    wmemset(longRun, L'A', LONG_RUN);
    CHECK(XwcTextPerCharExtents(small, longRun, LONG_RUN, longInk, NULL,
                                LONG_RUN, &count, NULL, NULL) &&
              count == LONG_RUN && longInk[LONG_RUN - 1].x == SHRT_MAX,
          "wide per-character x wrapped past the XRectangle coordinate range");

#if WCHAR_MAX > 0x10ffff
    const wchar_t skipped[] = {L'\u00e9', 0x110000, L'A'};
    XRectangle skippedLogical[3];
    CHECK(XwcTextEscapement(small, skipped, 3) == 2 * CELL &&
              XwcTextPerCharExtents(small, skipped, 3, NULL, skippedLogical, 3,
                                    &count, NULL, &wcLogical) &&
              count == 3 && skippedLogical[1].width == 0 &&
              skippedLogical[2].x == CELL && wcLogical.width == 2 * CELL,
          "unencodable wide character should leave a zero-width entry");
#endif

    enum { W = 96, H = 64, GLYPH_X = 5, BASELINE = 24, REF_BASELINE = 54 };
    enum { MARKER_X = GLYPH_X + CELL + 4 + 5, IMAGE_X = 52 };
    int screen = DefaultScreen(display);
    Window root = DefaultRootWindow(display);
    Pixmap wc =
        XCreatePixmap(display, root, W, H, DefaultDepth(display, screen));
    GC gc = XCreateGC(display, wc, 0, NULL);
    CHECK(wc && gc, "wide text pixmap setup failed");
    unsigned long white = WhitePixel(display, screen);
    unsigned long black = BlackPixel(display, screen);
    XSetForeground(display, gc, white);
    XFillRectangle(display, wc, gc, 0, 0, W, H);
    XSetForeground(display, gc, black);

    /* Ignore the leading fontless item. The empty item changes the font and
     * advances the drawing origin for the inherited font in the last item.
     */
    XwcTextItem items[] = {{wide + 1, 1, 12, NULL},
                           {wide, 1, 3, small},
                           {NULL, 0, 4, large},
                           {wide + 1, 1, 5, NULL}};
    XwcDrawText(display, wc, gc, 2, BASELINE, items, 4);
    XGCValues gcValues;
    CHECK(XGetGCValues(display, gc, GCFont, &gcValues) && gcValues.font == None,
          "wide item draw left its font in the GC");

    XFontStruct **fonts;
    CHECK(XFontsOfFontSet(large, &fonts, NULL) == 1,
          "large font set did not expose its font");

    /* Standalone wide drawing uses the font set's font, not the GC's, and
     * leaves the GC font as it found it.
     */
    Font gcFont = fonts[0]->fid;
    XSetFont(display, gc, gcFont);
    XwcDrawString(display, wc, small, gc, GLYPH_X, REF_BASELINE, wide, 1);
    XmbDrawString(display, wc, large, gc, MARKER_X, REF_BASELINE, "A", 1);
    XSetForeground(display, gc, white);
    XSetBackground(display, gc, black);
    XwcDrawImageString(display, wc, small, gc, IMAGE_X, REF_BASELINE,
                       L"\u00e9 ", 2);
    CHECK(
        XGetGCValues(display, gc, GCFont, &gcValues) && gcValues.font == gcFont,
        "standalone wide draw did not restore the GC font");

    /* The GC can hold the only reference to a font the client unloaded. */
    Font unloaded = XLoadFont(display, "fixed");
    CHECK(unloaded != None, "could not load a font to unload");
    XSetFont(display, gc, unloaded);
    XUnloadFont(display, unloaded);
    Pixmap scratch =
        XCreatePixmap(display, root, W, H, DefaultDepth(display, screen));
    XwcDrawString(display, scratch, small, gc, GLYPH_X, BASELINE, wide, 1);
    CHECK(XGetGCValues(display, gc, GCFont, &gcValues) &&
              gcValues.font == unloaded,
          "font set draw lost the GC's unloaded font");
    XFreePixmap(display, scratch);
    XSetFont(display, gc, gcFont);

    XImage *image = XGetImage(display, wc, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(image, "wide text readback failed");
    unsigned long blank = XGetPixel(image, 0, 0);
    int glyphPixels = 0, markerPixels = 0, imageGlyphPixels = 0;
    for (int y = 0; y < H / 2; y++) {
        for (int x = 0; x < W; x++) {
            unsigned long pixel = XGetPixel(image, x, y);
            if (x >= GLYPH_X && x < GLYPH_X + CELL)
                glyphPixels += pixel != blank;
            else if (x >= MARKER_X && x < MARKER_X + LARGE_CELL)
                markerPixels += pixel != blank;
            else
                CHECK(pixel == blank,
                      "wide item ink outside its expected cell");
            if (x < IMAGE_X && y + REF_BASELINE - BASELINE < H)
                CHECK(pixel == XGetPixel(image, x, y + REF_BASELINE - BASELINE),
                      "wide item pixels differ at the expected positions");
        }
    }
    CHECK(glyphPixels > 0 && markerPixels > 0,
          "wide item draw did not paint both glyphs");
    for (int y = H / 2; y < H; y++)
        for (int x = IMAGE_X; x < IMAGE_X + CELL; x++)
            imageGlyphPixels += XGetPixel(image, x, y) !=
                                XGetPixel(image, IMAGE_X + 2 * CELL - 1, y);
    /* The blank cell has the GC background and ends exactly at two cells. */
    CHECK((XGetPixel(image, IMAGE_X + 2 * CELL - 1, REF_BASELINE - 1) &
           0xffffff) == black &&
              XGetPixel(image, IMAGE_X + 2 * CELL, REF_BASELINE - 1) == blank,
          "wide image string cleared the wrong number of cells");
    CHECK(imageGlyphPixels > 0,
          "wide image string did not paint its multibyte glyph");

    XDestroyImage(image);
    XFreeGC(display, gc);
    XFreePixmap(display, wc);
    XFreeFontSet(display, large);
    XFreeFontSet(display, small);
    return 1;
}

static int test_fonts(Display *display)
{
    /* The names list passed to XFreeFontInfo must follow the same caller-owned,
     * NULL-terminated convention that XListFonts now returns: each entry is
     * heap-allocated and the array carries a trailing NULL sentinel that
     * XFreeFontNames walks.
     */
    char **names = malloc(sizeof(char *) * 3);
    CHECK(names != NULL, "font names allocation failed");
    names[0] = strdup("font-a");
    names[1] = strdup("font-b");
    names[2] = NULL;
    CHECK(names[0] != NULL && names[1] != NULL, "font names strdup failed");

    XFontStruct *infos = calloc(2, sizeof(XFontStruct));
    CHECK(infos != NULL, "font info allocation failed");
    infos[0].properties = calloc(1, sizeof(XFontProp));
    infos[0].per_char = calloc(1, sizeof(XCharStruct));
    infos[1].per_char = calloc(1, sizeof(XCharStruct));
    CHECK(infos[0].properties != NULL && infos[0].per_char != NULL &&
              infos[1].per_char != NULL,
          "font info sub-allocation failed");
    CHECK(XFreeFontInfo(names, infos, 2) == 1, "XFreeFontInfo failed");

    int fontCount = -1;
    XFontStruct *listedInfo = (XFontStruct *) 1;
    char **listedNames =
        XListFontsWithInfo(display, "*", 1, &fontCount, &listedInfo);
    if (listedNames == NULL) {
        CHECK(fontCount == 0 && listedInfo == NULL,
              "XListFontsWithInfo empty result did not reset outputs");
    } else {
        CHECK(fontCount > 0 && listedInfo != NULL,
              "XListFontsWithInfo returned incomplete font data");
        if (listedNames[0][0] == '-') {
            int dashCount = 0;
            for (const char *p = listedNames[0]; *p; p++) {
                if (*p == '-')
                    dashCount++;
            }
            CHECK(dashCount >= 12 && strstr(listedNames[0], "iso10646-1"),
                  "generated XLFD name missed charset fields");
        }
        CHECK(XFreeFontInfo(listedNames, listedInfo, fontCount) == 1,
              "XFreeFontInfo failed for listed fonts");
    }

    CHECK(exercise_fixed_font_program(display),
          "fixed-font program compatibility failed");

    const char *fontDirs[] = {
        "fonts",
        "/System/Library/Fonts",
        "/Library/Fonts",
        "/usr/share/fonts",
        "/usr/local/share/fonts",
    };
    for (size_t i = 0; i < sizeof(fontDirs) / sizeof(fontDirs[0]); i++) {
        char *path = (char *) fontDirs[i];
        int fdCountBefore = count_open_file_descriptors();
        XSetFontPath(display, &path, 1);
        int fdCountAfter = count_open_file_descriptors();
        CHECK(fdCountBefore < 0 || fdCountAfter <= fdCountBefore + 8,
              "XSetFontPath leaked font file descriptors");
        int count = 0;
        char **availableFonts = XListFonts(display, "*", 1, &count);
        if (availableFonts == NULL || count == 0) {
            XFreeFontNames(availableFonts);
            continue;
        }
        XFreeFontNames(availableFonts);

        int aliasCount = 0;
        char **aliases = XListFonts(display, "9x1?", 4, &aliasCount);
        CHECK(aliases != NULL && aliasCount >= 2,
              "fixed-size aliases were not listed");
        XFreeFontNames(aliases);

        int cappedAliasCount = 0;
        aliases = XListFonts(display, "9x13", 1, &cappedAliasCount);
        CHECK(aliases != NULL && cappedAliasCount == 1,
              "XListFonts alias results exceeded maxnames");
        XFreeFontNames(aliases);

        /* XListFonts must not return the caller's pattern buffer as a list
         * entry. Mutate the buffer after the call and confirm the returned name
         * is unchanged.
         */
        char patternBuf[64];
        snprintf(patternBuf, sizeof(patternBuf), "-*helv*medium-r-*-12-*");
        int aliasResolved = 0;
        char **aliasList = XListFonts(display, patternBuf, 1, &aliasResolved);
        if (aliasList != NULL && aliasResolved > 0) {
            char first[64];
            snprintf(first, sizeof(first), "%s", aliasList[0]);
            memset(patternBuf, 'X', sizeof(patternBuf) - 1);
            patternBuf[sizeof(patternBuf) - 1] = '\0';
            CHECK(!strcmp(aliasList[0], first),
                  "XListFonts aliased the caller's pattern buffer");
            CHECK(!strchr(aliasList[0], '*'),
                  "XListFonts returned a wildcard pattern as a font name");
        }
        XFreeFontNames(aliasList);

        XFontStruct *variable = XLoadQueryFont(display, "variable");
        CHECK(variable != NULL && variable->fid != None,
              "variable alias did not load");
        XFreeFont(display, variable);

        XFontStruct *sevenByThirteenBold = XLoadQueryFont(display, "7x13bold");
        CHECK(sevenByThirteenBold != NULL && sevenByThirteenBold->fid != None,
              "7x13bold alias did not load");
        CHECK(sevenByThirteenBold->ascent == 11 &&
                  sevenByThirteenBold->descent == 2,
              "7x13bold alias did not use native ascent/descent");
        CHECK(XTextWidth(sevenByThirteenBold, "Menu", 4) == 28,
              "7x13bold alias did not use native width");
        XFreeFont(display, sevenByThirteenBold);

        XFontStruct *nineByThirteen = XLoadQueryFont(display, "9x13");
        CHECK(nineByThirteen != NULL && nineByThirteen->fid != None,
              "9x13 alias did not load");
        CHECK(nineByThirteen->ascent + nineByThirteen->descent <= 24,
              "9x13 alias opened with inflated metrics");
        CHECK(XTextWidth(nineByThirteen, "A", 1) > 0,
              "XTextWidth ASCII width failed");
        CHECK(XTextWidth(nineByThirteen, "\xc3\xa9", 2) > 0,
              "XTextWidth UTF-8 width failed");
        XChar2b wideA[] = {{0, 'A'}};
        CHECK(XTextWidth16(nineByThirteen, wideA, 1) ==
                  XTextWidth(nineByThirteen, "A", 1),
              "XTextWidth16 ASCII decoding mismatch");
        XChar2b wideWithNul[] = {{0, 0}, {0, 'A'}};
        CHECK(XTextWidth16(nineByThirteen, wideWithNul, 2) > 0,
              "XTextWidth16 ignored length-counted text after U+0000");
        XFreeFont(display, nineByThirteen);

        XFontStruct *nineByFifteen = XLoadQueryFont(display, "9x15");
        CHECK(nineByFifteen != NULL && nineByFifteen->fid != None,
              "9x15 alias did not load");
        CHECK(XTextWidth(nineByFifteen, "Viola", 5) > 0,
              "9x15 alias selected a font without ASCII metrics");
        CHECK(XTextWidth(nineByFifteen, " ", 1) > 0,
              "9x15 alias did not provide a usable space width");
        XFreeFont(display, nineByFifteen);

        int motifFixedCount = 0;
        char **motifFixedNames =
            XListFonts(display, "-misc-fixed-medium-r-*-*-14-*-*-*-*-*-*-*", 1,
                       &motifFixedCount);
        CHECK(motifFixedNames != NULL && motifFixedCount == 1,
              "Viola fixed XLFD alias was not listed");
        XFontStruct *motifFixed = XLoadQueryFont(display, motifFixedNames[0]);
        CHECK(motifFixed != NULL && motifFixed->fid != None,
              "listed Viola fixed XLFD alias did not load");
        CHECK(font_struct_char_width(motifFixed, ' ') > 0,
              "listed Viola fixed XLFD alias had zero space width");
        XFreeFont(display, motifFixed);
        XFreeFontNames(motifFixedNames);

        int motifHelveticaCount = 0;
        char **motifHelveticaNames = XListFonts(
            display, "-adobe-helvetica-medium-r-*-*-14-*-*-*-p-*-*-*", 1,
            &motifHelveticaCount);
        CHECK(motifHelveticaNames != NULL && motifHelveticaCount == 1,
              "Viola Helvetica XLFD alias was not listed");
        XFontStruct *motifHelvetica =
            XLoadQueryFont(display, motifHelveticaNames[0]);
        CHECK(motifHelvetica != NULL && motifHelvetica->fid != None,
              "listed Viola Helvetica XLFD alias did not load");
        CHECK(font_struct_char_width(motifHelvetica, ' ') > 0,
              "listed Viola Helvetica XLFD alias had zero space width");
        Pixmap motifTextPixmap = XCreatePixmap(
            display, RootWindow(display, DefaultScreen(display)), 160, 32,
            DefaultDepth(display, DefaultScreen(display)));
        CHECK(motifTextPixmap != None,
              "Viola Helvetica alias text pixmap creation failed");
        GC motifTextGc = XCreateGC(display, motifTextPixmap, 0, NULL);
        CHECK(motifTextGc != NULL, "Viola Helvetica alias GC creation failed");
        CHECK(XSetFont(display, motifTextGc, motifHelvetica->fid),
              "Viola Helvetica alias XSetFont failed");
        CHECK(XSetForeground(display, motifTextGc, 0x00FFFFFF),
              "Viola Helvetica alias white foreground failed");
        CHECK(XFillRectangle(display, motifTextPixmap, motifTextGc, 0, 0, 160,
                             32),
              "Viola Helvetica alias background fill failed");
        CHECK(XSetForeground(display, motifTextGc, 0x00000000),
              "Viola Helvetica alias black foreground failed");
        last_error_code = 0;
        int (*oldErrorHandler)(Display *, XErrorEvent *) =
            XSetErrorHandler(record_error);
        CHECK(XDrawString(display, motifTextPixmap, motifTextGc, 4, 18,
                          "World Wide Web", 14),
              "Viola Helvetica alias XDrawString failed");
        XSync(display, False);
        XSetErrorHandler(oldErrorHandler);
        CHECK(last_error_code == 0,
              "Viola Helvetica alias XDrawString raised an X error");
        SDL_Renderer *motifTextRenderer = NULL;
        GET_RENDERER(motifTextPixmap, motifTextRenderer);
        SDL_Surface *motifTextSurface = getRenderSurface(motifTextRenderer);
        CHECK(motifTextSurface,
              "getRenderSurface for anti-aliased Helvetica text failed");
        int sawAntialiasedEdge = 0;
        for (int ty = 0; ty < motifTextSurface->h && !sawAntialiasedEdge;
             ty++) {
            for (int tx = 0; tx < motifTextSurface->w; tx++) {
                if (pixel_is_between_black_and_white(motifTextSurface, tx,
                                                     ty)) {
                    sawAntialiasedEdge = 1;
                    break;
                }
            }
        }
        SDL_FreeSurface(motifTextSurface);
        CHECK(sawAntialiasedEdge,
              "Viola Helvetica alias text did not render anti-aliased edges");
        XFreeGC(display, motifTextGc);
        XFreePixmap(display, motifTextPixmap);
        XFreeFont(display, motifHelvetica);
        XFreeFontNames(motifHelveticaNames);

        XFontStruct *helvetica =
            XLoadQueryFont(display, "*-helvetica-medium-r-normal--14-*");
        if (helvetica) {
            CHECK(helvetica->fid != None,
                  "helvetica XLFD returned invalid font id");
            CHECK(XTextWidth(helvetica, "iiii", 4) <
                      XTextWidth(helvetica, "WWWW", 4),
                  "helvetica XLFD alias did not use proportional metrics");
            XFreeFont(display, helvetica);

            /* Re-probing the same wildcard must not duplicate font cache
             * entries. fontCache is now static, so check it black-box: since
             * XListFonts enumerates the cache, a duplicate entry would show up
             * as an extra or repeated name here.
             */
            const char *helvPattern = "*-helvetica-medium-r-normal--14-*";
            int helvBeforeCount = 0;
            char **helvBefore =
                XListFonts(display, helvPattern, 64, &helvBeforeCount);
            XFreeFontNames(helvBefore);
            XFontStruct *helvReprobe = XLoadQueryFont(display, helvPattern);
            if (helvReprobe)
                XFreeFont(display, helvReprobe);
            int helvAfterCount = 0;
            char **helvAfter =
                XListFonts(display, helvPattern, 64, &helvAfterCount);
            CHECK(helvAfterCount == helvBeforeCount,
                  "repeated helvetica probe duplicated font cache entries");
            for (int a = 0; a < helvAfterCount; a++) {
                for (int b = a + 1; b < helvAfterCount; b++) {
                    CHECK(strcmp(helvAfter[a], helvAfter[b]) != 0,
                          "font cache listed a duplicate name");
                }
            }
            XFreeFontNames(helvAfter);
        }
        XFontStruct *helvetica140 = XLoadQueryFont(
            display, "-*-helvetica-medium-r-*-*-*-140-*-*-*-*-*-*");
        if (helvetica140) {
            CHECK(helvetica140->fid != None,
                  "helvetica 140-decipoint XLFD returned invalid font id");
            CHECK(helvetica140->ascent == 19 && helvetica140->descent == 4,
                  "helvetica 140-decipoint XLFD alias used wrong vertical "
                  "metrics");
            CHECK(XTextWidth(helvetica140, "Motif", 5) > 30,
                  "helvetica 140-decipoint XLFD alias ignored point size");
            CHECK(
                XTextWidth(helvetica140, "iiii", 4) <
                    XTextWidth(helvetica140, "WWWW", 4),
                "helvetica 140-decipoint XLFD alias lost proportional metrics");
            XFreeFont(display, helvetica140);
        }
        XFontStruct *helvBold = XLoadQueryFont(display, "*helv*bold*-r-*-12-*");
        CHECK(helvBold != NULL,
              "Motif helv bold wildcard did not resolve to a fallback font");
        CHECK(helvBold->fid != None,
              "Motif helv bold wildcard returned invalid font id");
        CHECK(helvBold->ascent + helvBold->descent >= 12,
              "Motif helv bold wildcard fell back to the default font size");
        XFreeFont(display, helvBold);

        XFontStruct *xephemFont = XLoadQueryFont(
            display, "*-lucidatypewriter*medium*-10-*-iso8859-1");
        CHECK(xephemFont != NULL,
              "XEphem lucidatypewriter wildcard did not resolve");
        CHECK(xephemFont->ascent + xephemFont->descent >= 13,
              "XEphem lucidatypewriter wildcard used 10 pixels, not 10pt");
        XFreeFont(display, xephemFont);

        XFontStruct *times14 =
            XLoadQueryFont(display, "-*times*medium*-r-*--14-*");
        CHECK(times14 != NULL,
              "Motif Times 14 wildcard did not resolve to a fallback font");
        CHECK(times14->fid != None,
              "Motif Times 14 wildcard returned invalid font id");
        XFreeFont(display, times14);

        int times14ListedCount = 0;
        char **times14Listed = XListFonts(display, "-*times*medium*-r-*--14-*",
                                          1, &times14ListedCount);
        CHECK(times14Listed != NULL && times14ListedCount == 1,
              "Motif Times 14 wildcard was not listed");
        CHECK(
            !strchr(times14Listed[0], '*') && strstr(times14Listed[0], "--14-"),
            "Motif Times 14 listed alias did not preserve requested size");
        times14 = XLoadQueryFont(display, times14Listed[0]);
        CHECK(times14 != NULL && times14->fid != None,
              "listed Motif Times 14 alias did not load");
        CHECK(times14->ascent + times14->descent >= 14,
              "listed Motif Times 14 alias loaded at default size");
        XFreeFont(display, times14);
        XFreeFontNames(times14Listed);

        XFontStruct *timesBoldMenu =
            XLoadQueryFont(display, "*times*bold*-r-*-14-*");
        CHECK(timesBoldMenu != NULL,
              "Motif Times bold menu wildcard did not resolve to a fallback "
              "font");
        CHECK(timesBoldMenu->fid != None,
              "Motif Times bold menu wildcard returned invalid font id");
        CHECK(timesBoldMenu->ascent + timesBoldMenu->descent >= 14,
              "Motif Times bold menu wildcard fell back to the default font "
              "size");
        XFreeFont(display, timesBoldMenu);

        /* One XLFD field tokenizer resolves the pixel size for every name
         * shape, so pin the resolution of representative XLFD / wildcard /
         * compact names. The "*-fixed-13-*" row is the ambiguity the old
         * compact heuristic got wrong (it read 13 as a point size -> 18px); the
         * number is a pixel field with no weight token, so it must stay
         * 13. Point-size rows exercise the decipoint conversion and the
         * Helvetica 120-decipoint -> 16px baseline nudge.
         */
        struct {
            const char *name;
            int expected;
        } xlfdSizeTable[] = {
            {"-misc-fixed-medium-r-*-*-14-*-*-*-*-*-*-*", 14},
            {"-adobe-helvetica-medium-r-*-*-14-*-*-*-p-*-*-*", 14},
            {"-*-helvetica-medium-r-normal--12-*-*-*-p-*-iso8859-1", 12},
            {"-adobe-helvetica-bold-r-normal--24-*-*-*-p-*-iso8859-1", 24},
            {"-*-helvetica-medium-r-*-*-*-140-*-*-*-*-*-*", 19},
            {"-*-helvetica-medium-r-normal-*-*-120-*-*-*-*-iso8859-1", 16},
            {"*-lucidatypewriter*medium*-10-*-iso8859-1", 14},
            {"*helv*bold*-r-*-12-*", 12},
            {"-*times*medium*-r-*--14-*", 14},
            {"*-fixed-13-*", 13},
            {"6x13", 13},
            {"9x15", 15},
        };
        for (size_t t = 0; t < sizeof(xlfdSizeTable) / sizeof(xlfdSizeTable[0]);
             t++) {
            int resolved = x11compat_font_pixel_size(xlfdSizeTable[t].name);
            if (resolved != xlfdSizeTable[t].expected) {
                fprintf(stderr, "XLFD size '%s': expected %d, got %d\n",
                        xlfdSizeTable[t].name, xlfdSizeTable[t].expected,
                        resolved);
            }
            CHECK(resolved == xlfdSizeTable[t].expected,
                  "XLFD pixel-size resolution regressed for a table entry");
        }

        /* Family resolution must be pitch-correct. A wildcarded generic family,
         * which is what Motif's default label and button fontLists request, is
         * proportional; fixed pitch is opt-in through a known monospace family
         * or an XLFD "m"/"c" spacing field. The menu push button (medium) and
         * label or toggle (bold) rows are the regression that split one
         * pulldown across a proportional and a fixed-pitch font when the
         * wildcard default was monospace: both must resolve proportional so the
         * menu stays one font. min_bounds.width != max_bounds.width is the
         * precise pitch test, cross checked against the glyph advance below.
         */
        struct {
            const char *name;
            int proportional;
        } pitchTable[] = {
            {"-*-*-medium-r-normal-*-14-*-iso8859-1", 1},
            {"-*-*-bold-r-normal-*-14-*-*-*-*-*-iso8859-1", 1},
            {"-adobe-times-medium-r-normal-*-20-*-*-*-*-*-*-*", 1},
            {"-adobe-helvetica-medium-r-normal-*-14-*-*-*-*-*-*-*", 1},
            {"-misc-fixed-medium-r-normal--13-*-*-*-*-*-iso8859-1", 0},
            {"-jis-fixed-medium-r-normal--13-*-*-*-*-*-iso8859-1", 0},
            {"-adobe-courier-medium-r-normal-*-17-*-*-*-*-*-*-*", 0},
            {"-*-lucidatypewriter-medium-r-normal-*-14-*-*-*-*-*-iso8859-1", 0},
            {"-foo-bar-medium-r-normal--14-*-*-*-m-*-iso8859-1", 0},
            {"-foo-bar-medium-r-normal--14-*-*-*-M-*-iso8859-1", 0},
            /* A c-spacing XLFD with a non-iso8859 registry must still resolve
             * fixed-pitch: the alias gate has to see the parsed spacing field,
             * not just the iso8859 registry, to route it to the resolver.
             */
            {"-foo-bar-medium-r-normal--14-*-*-*-c-*-iso10646-1", 0},
            {"fixed", 0},
            {"9x15", 0},
            {"12x24", 0},
        };
        for (size_t t = 0; t < sizeof(pitchTable) / sizeof(pitchTable[0]);
             t++) {
            XFontStruct *pf = XLoadQueryFont(display, pitchTable[t].name);
            CHECK(pf != NULL && pf->fid != None,
                  "font pitch table entry failed to load");
            int isProportional = pf->min_bounds.width != pf->max_bounds.width;
            if (isProportional != pitchTable[t].proportional) {
                fprintf(
                    stderr, "font pitch '%s': expected %s, got %s\n",
                    pitchTable[t].name,
                    pitchTable[t].proportional ? "proportional" : "monospace",
                    isProportional ? "proportional" : "monospace");
            }
            CHECK(isProportional == pitchTable[t].proportional,
                  "font family resolved to the wrong pitch");
            int narrow = XTextWidth(pf, "iiii", 4);
            int wide = XTextWidth(pf, "WWWW", 4);
            if (pitchTable[t].proportional) {
                CHECK(narrow < wide,
                      "proportional font did not vary glyph advance");
            } else {
                CHECK(narrow == wide, "fixed-pitch font varied glyph advance");
            }
            XFreeFont(display, pf);
        }

        Window root = RootWindow(display, DefaultScreen(display));
        Pixmap pixmap =
            XCreatePixmap(display, root, 96, 32,
                          DefaultDepth(display, DefaultScreen(display)));
        CHECK(pixmap != None, "font pixmap creation failed");
        GC gc = XCreateGC(display, pixmap, 0, NULL);
        CHECK(gc != NULL, "font GC creation failed");
        CHECK(
            XSetState(display, gc, 0xFF112233, 0xFF445566, GXcopy, 0xFFFFFFFF),
            "font GC state setup failed");
        CHECK(XDrawImageString(display, pixmap, gc, 2, 18, "text", 4),
              "XDrawImageString failed");
        for (int draw = 0; draw < 64; draw++) {
            CHECK(XDrawString(display, pixmap, gc, 2, 18, "text", 4),
                  "repeated XDrawString benchmark draw failed");
        }
        Font implicitFont = GET_GC(gc)->font;
        CHECK(implicitFont != None, "text draw did not attach implicit font");
        CHECK(XUnloadFont(display, implicitFont),
              "XUnloadFont rejected implicit fixed font");
        CHECK(XDrawString(display, pixmap, gc, 2, 18, "text", 4),
              "GC-held font stopped drawing after XUnloadFont");
        CHECK(XSetForeground(display, gc, 0x00FFFFFF),
              "font background color setup failed");
        CHECK(XFillRectangle(display, pixmap, gc, 0, 0, 96, 32),
              "font background fill failed");
        CHECK(XSetForeground(display, gc, 0),
              "font X11 black pixel setup failed");
        CHECK(XDrawString(display, pixmap, gc, 2, 18, "text", 4),
              "XDrawString with X11 black pixel failed");
        SDL_Renderer *renderer = NULL;
        GET_RENDERER(pixmap, renderer);
        SDL_Surface *textSurface = getRenderSurface(renderer);
        CHECK(textSurface, "getRenderSurface for X11 black text failed");
        int sawBlackTextPixel = 0;
        for (int ty = 0; ty < textSurface->h && !sawBlackTextPixel; ty++) {
            for (int tx = 0; tx < textSurface->w; tx++) {
                if (pixel_is_rgb(textSurface, tx, ty, 0, 0, 0)) {
                    sawBlackTextPixel = 1;
                    break;
                }
            }
        }
        SDL_FreeSurface(textSurface);
        CHECK(sawBlackTextPixel,
              "XDrawString treated X11 black pixel as transparent");

        /* Text-stamp invalidation regression. The stamp cache only tracks
         * window drawables, and only a TTF (non-fixed) font records a stamp, so
         * draw with a helvetica GC on a mapped window. An identical redraw of a
         * stamped cell is skipped to keep anti-aliased text from accumulating;
         * overwriting the cell must drop the stamp so the redraw actually
         * repaints. A stale stamp would skip the redraw and leave the overwrite
         * showing, which is the missing-text failure mode of the cache.
         */
        Window stampDrawWindow =
            XCreateSimpleWindow(display, root, 0, 0, 96, 32, 0, 0, 0x00FFFFFF);
        CHECK(stampDrawWindow != None,
              "text stamp draw window creation failed");
        XMapWindow(display, stampDrawWindow);
        GC stampDrawGc = XCreateGC(display, stampDrawWindow, 0, NULL);
        CHECK(stampDrawGc != NULL, "text stamp draw GC creation failed");
        XFontStruct *stampDrawFont =
            XLoadQueryFont(display, "*-helvetica-medium-r-normal--14-*");
        CHECK(stampDrawFont && stampDrawFont->fid != None,
              "text stamp draw font load failed");
        CHECK(XSetFont(display, stampDrawGc, stampDrawFont->fid),
              "text stamp draw set font failed");
        CHECK(XSetForeground(display, stampDrawGc, 0),
              "text stamp draw black setup failed");
        CHECK(
            XDrawString(display, stampDrawWindow, stampDrawGc, 2, 18, "MM", 2),
            "text stamp draw first draw failed");
        GET_RENDERER(stampDrawWindow, renderer);
        textSurface = getRenderSurface(renderer);
        CHECK(textSurface, "text stamp draw first readback failed");
        int stampBlackFirst = count_rgb_pixels(textSurface, 0, 0, 0);
        SDL_FreeSurface(textSurface);
        CHECK(stampBlackFirst > 0, "text stamp first draw produced no black");

        /* Overwrite the stamped cell with the background; this must invalidate
         * the stamp recorded by the first draw.
         */
        CHECK(XSetForeground(display, stampDrawGc, 0x00FFFFFF),
              "text stamp draw white setup failed");
        CHECK(
            XFillRectangle(display, stampDrawWindow, stampDrawGc, 0, 0, 96, 32),
            "text stamp draw overwrite failed");
        textSurface = getRenderSurface(renderer);
        CHECK(textSurface, "text stamp draw overwrite readback failed");
        int stampBlackCleared = count_rgb_pixels(textSurface, 0, 0, 0);
        SDL_FreeSurface(textSurface);
        CHECK(stampBlackCleared < stampBlackFirst,
              "text stamp overwrite did not clear the cell");

        /* Redraw the identical label. If the overwrite failed to drop the
         * stamp, the skip leaves the cell cleared and the black never returns.
         */
        CHECK(XSetForeground(display, stampDrawGc, 0),
              "text stamp draw redraw black setup failed");
        CHECK(
            XDrawString(display, stampDrawWindow, stampDrawGc, 2, 18, "MM", 2),
            "text stamp draw redraw failed");
        textSurface = getRenderSurface(renderer);
        CHECK(textSurface, "text stamp draw redraw readback failed");
        int stampBlackRedraw = count_rgb_pixels(textSurface, 0, 0, 0);
        SDL_FreeSurface(textSurface);
        CHECK(stampBlackRedraw > stampBlackCleared,
              "overwriting a stamped cell left a stale skip that dropped the "
              "redraw");

        /* Text a parent draws under a child paints nothing there, so it must
         * not make the child skip the same text in the same place.
         */
        Window stampChild = XCreateSimpleWindow(display, stampDrawWindow, 0, 0,
                                                96, 32, 0, 0, 0x00FFFFFF);
        CHECK(stampChild != None, "text stamp child creation failed");
        XMapWindow(display, stampChild);
        CHECK(XClearWindow(display, stampChild), "text stamp child clear");
        XDrawString(display, stampDrawWindow, stampDrawGc, 2, 18, "WW", 2);
        textSurface = getRenderSurface(renderer);
        CHECK(textSurface, "text stamp covered readback failed");
        int stampBlackCovered = count_rgb_pixels(textSurface, 0, 0, 0);
        SDL_FreeSurface(textSurface);
        CHECK(stampBlackCovered == 0, "parent text painted over its child");
        XDrawString(display, stampChild, stampDrawGc, 2, 18, "WW", 2);
        textSurface = getRenderSurface(renderer);
        CHECK(textSurface, "text stamp child readback failed");
        int stampBlackChild = count_rgb_pixels(textSurface, 0, 0, 0);
        SDL_FreeSurface(textSurface);
        CHECK(stampBlackChild > 0,
              "text drawn by a parent suppressed its child's text");
        XFreeFont(display, stampDrawFont);
        XFreeGC(display, stampDrawGc);
        XDestroyWindow(display, stampDrawWindow);

        Window stampWindow =
            XCreateSimpleWindow(display, root, 0, 0, 96, 32, 0, 0, 0x00FFFFFF);
        CHECK(stampWindow != None, "text stamp unmap window creation failed");
        XMapWindow(display, stampWindow);
        Window stampCover = XCreateSimpleWindow(display, stampWindow, 0, 0, 48,
                                                32, 0, 0, 0x00FFFFFF);
        CHECK(stampCover != None, "text stamp unmap cover creation failed");
        XMapWindow(display, stampCover);
        SDL_Rect stampCell = {2, 4, 24, 16};
        textStampRecord(stampWindow, &stampCell, GET_GC(gc)->font, 0, "MM");
        CHECK(
            textStampLookup(stampWindow, &stampCell, GET_GC(gc)->font, 0, "MM"),
            "text stamp unmap setup did not record a stamp");
        CHECK(XUnmapWindow(display, stampCover),
              "text stamp unmap cover unmap failed");
        CHECK(!textStampLookup(stampWindow, &stampCell, GET_GC(gc)->font, 0,
                               "MM"),
              "unmapping an overlapping child left a stale XDrawString stamp");
        XDestroyWindow(display, stampWindow);

        XGCValues values;
        CHECK(XGetGCValues(display, gc, GCForeground | GCBackground, &values),
              "font GC readback failed");
        CHECK(values.foreground == 0 && values.background == 0xFF445566,
              "XDrawImageString mutated GC colors");
        XFreeGC(display, gc);
        XFreePixmap(display, pixmap);

        pixmap = XCreatePixmap(display, root, 96, 32,
                               DefaultDepth(display, DefaultScreen(display)));
        gc = XCreateGC(display, pixmap, 0, NULL);
        Font heldFont = XLoadFont(display, "fixed");
        CHECK(heldFont != None, "explicit fixed font did not load");
        CHECK(XSetFont(display, gc, heldFont), "XSetFont rejected fixed font");
        CHECK(XUnloadFont(display, heldFont), "XUnloadFont rejected held font");
        CHECK(XDrawString(display, pixmap, gc, 2, 18, "held", 4),
              "GC-held explicit font stopped drawing after XUnloadFont");
        int (*fontPreviousErrorHandler)(Display *, XErrorEvent *) =
            XSetErrorHandler(ignored_error);
        CHECK(!XSetFont(display, gc, heldFont),
              "XSetFont accepted a closed client font id");
        XSetErrorHandler(fontPreviousErrorHandler);
        XFreeGC(display, gc);
        XFreePixmap(display, pixmap);

        pixmap = XCreatePixmap(display, root, 96, 32,
                               DefaultDepth(display, DefaultScreen(display)));
        gc = XCreateGC(display, pixmap, 0, NULL);
        Font closedFont = XLoadFont(display, "fixed");
        CHECK(closedFont != None, "stale-id fixed font did not load");
        CHECK(XUnloadFont(display, closedFont),
              "XUnloadFont rejected unreferenced font");
        fontPreviousErrorHandler = XSetErrorHandler(ignored_error);
        CHECK(!XSetFont(display, gc, closedFont),
              "XSetFont accepted an immediately closed font id");
        XSetErrorHandler(fontPreviousErrorHandler);
        XFreeGC(display, gc);
        XFreePixmap(display, pixmap);
        break;
    }
    XSetFontPath(display, NULL, 0);

    int (*previousErrorHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(ignored_error);
    XFontStruct *invalid = XQueryFont(display, None);
    XSetErrorHandler(previousErrorHandler);
    CHECK(invalid == NULL, "XQueryFont accepted None");

    /* XQueryTextExtents Status contract: nonzero means success. The pre-fix
     * code returned 0 after filling outputs, which Motif/Xt measurement paths
     * interpreted as failure and discarded valid metrics.
     */
    {
        Font measureFont = XLoadFont(display, "fixed");
        if (measureFont != None) {
            int dir = 0;
            int ascent = 0;
            int descent = 0;
            XCharStruct overall;
            memset(&overall, 0, sizeof(overall));
            Status st = XQueryTextExtents(display, measureFont, "hello", 5,
                                          &dir, &ascent, &descent, &overall);
            CHECK(st != 0,
                  "XQueryTextExtents Status must be nonzero on success");
            CHECK(overall.width > 0,
                  "XQueryTextExtents filled overall.width == 0");
            XChar2b wide[] = {{0, 'h'}, {0, 'i'}};
            st = XQueryTextExtents16(display, measureFont, wide, 2, &dir,
                                     &ascent, &descent, &overall);
            CHECK(st != 0,
                  "XQueryTextExtents16 Status must be nonzero on success");
            GC measureGc =
                XCreateGC(display, DefaultRootWindow(display), 0, NULL);
            CHECK(measureGc != NULL,
                  "XQueryTextExtents GC metric GC creation failed");

            /* A GC with no font set must still measure via a temporary fallback
             * font, and must not retain that font afterward.
             */
            memset(&overall, 0, sizeof(overall));
            st = XQueryTextExtents(display, XGContextFromGC(measureGc), "hello",
                                   5, &dir, &ascent, &descent, &overall);
            CHECK(st != 0, "XQueryTextExtents must accept a fontless GC id");
            CHECK(overall.width > 0,
                  "XQueryTextExtents fontless GC filled overall.width == 0");
            XGCValues gcValues;
            memset(&gcValues, 0, sizeof(gcValues));
            CHECK(XGetGCValues(display, measureGc, GCFont, &gcValues),
                  "XQueryTextExtents fontless GC XGetGCValues failed");
            CHECK(gcValues.font == None,
                  "XQueryTextExtents fontless GC retained the temporary font");
            CHECK(XSetFont(display, measureGc, measureFont),
                  "XQueryTextExtents GC metric XSetFont failed");
            CHECK(XUnloadFont(display, measureFont),
                  "XQueryTextExtents GC metric XUnloadFont failed");
            memset(&overall, 0, sizeof(overall));
            st = XQueryTextExtents(display, XGContextFromGC(measureGc), "hello",
                                   5, &dir, &ascent, &descent, &overall);
            CHECK(st != 0,
                  "XQueryTextExtents must accept a GC-retained unloaded font");
            CHECK(overall.width > 0,
                  "XQueryTextExtents GC id filled overall.width == 0");
            memset(&overall, 0, sizeof(overall));
            st = XQueryTextExtents16(display, XGContextFromGC(measureGc), wide,
                                     2, &dir, &ascent, &descent, &overall);
            CHECK(
                st != 0,
                "XQueryTextExtents16 must accept a GC-retained unloaded font");
            XFreeGC(display, measureGc);
        }
    }

    /* Promotion is disabled, so a TTF face queried through the non-core
     * "helvetica" alias must not track the global HiDPI scale: moving the
     * window to a 2x monitor must leave its metrics unchanged. Lock in the
     * inverse of the old mixed-DPI rebuild behavior. Free each struct and
     * restore the scale before asserting so a failing CHECK cannot leak the
     * font or leave the scale changed for later tests. -1 marks a NULL query.
     */
    {
        double savedScale = compatGlobalHiDpiScale();
        Font scaleFont = XLoadFont(display, "helvetica");
        int ascent1 = -1, ascent2 = -1, ascentBack = -1;
        if (scaleFont != None) {
            compatSetGlobalHiDpiScale(1.0);
            XFontStruct *at1x = XQueryFont(display, scaleFont);
            if (at1x) {
                ascent1 = at1x->ascent;
                XFreeFontInfo(NULL, at1x, 1);
            }
            compatSetGlobalHiDpiScale(2.0); /* window moved to a 2x monitor */
            XFontStruct *at2x = XQueryFont(display, scaleFont);
            if (at2x) {
                ascent2 = at2x->ascent;
                XFreeFontInfo(NULL, at2x, 1);
            }
            compatSetGlobalHiDpiScale(1.0); /* and back to a 1x monitor */
            XFontStruct *back = XQueryFont(display, scaleFont);
            if (back) {
                ascentBack = back->ascent;
                XFreeFontInfo(NULL, back, 1);
            }
            XUnloadFont(display, scaleFont);
        }
        compatSetGlobalHiDpiScale(savedScale);
        if (scaleFont != None) {
            CHECK(ascent1 > 0, "mixed-DPI: XQueryFont at 1x failed");
            CHECK(ascent2 == ascent1,
                  "mixed-DPI: face enlarged with scale despite disabled "
                  "promotion");
            CHECK(ascentBack == ascent1,
                  "mixed-DPI: face metrics drifted after scale round-trip");
        }
    }
    return 1;
}

static int test_contexts(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 16, 16, 0, 0, 0);
    CHECK(window != None, "XCreateSimpleWindow for context test failed");

    int value = 42;
    XPointer found = NULL;
    XContext context = XUniqueContext();
    CHECK(context != 0, "XUniqueContext returned 0");
    CHECK(XSaveContext(display, window, context, (const char *) &value) == 0,
          "XSaveContext failed");
    CHECK(XFindContext(display, window, context, &found) == 0,
          "XFindContext failed");
    CHECK(found == (XPointer) &value, "XFindContext returned wrong value");
    CHECK(XDeleteContext(display, window, context) == 0,
          "XDeleteContext failed");
    CHECK(XFindContext(display, window, context, &found) != 0,
          "XFindContext found deleted context");

    XrmQuark quark = XrmStringToQuark("app.window.title");
    CHECK(quark != NULLQUARK, "XrmStringToQuark returned NULLQUARK");
    CHECK(!strcmp(XrmQuarkToString(quark), "app.window.title"),
          "XrmQuarkToString returned wrong string");

    XrmQuark quarks[4];
    XrmStringToQuarkList("app.window.title", quarks);
    CHECK(!strcmp(XrmQuarkToString(quarks[0]), "app") &&
              !strcmp(XrmQuarkToString(quarks[1]), "window") &&
              !strcmp(XrmQuarkToString(quarks[2]), "title") &&
              quarks[3] == NULLQUARK,
          "XrmStringToQuarkList returned wrong quarks");

    XrmBinding bindings[4];
    XrmStringToBindingQuarkList("app.window*title", bindings, quarks);
    CHECK(bindings[0] == XrmBindTightly && bindings[1] == XrmBindTightly &&
              bindings[2] == XrmBindLoosely && quarks[3] == NULLQUARK,
          "XrmStringToBindingQuarkList returned wrong bindings");

    XrmStringToBindingQuarkList("app*.title", bindings, quarks);
    CHECK(bindings[0] == XrmBindTightly && bindings[1] == XrmBindLoosely &&
              !strcmp(XrmQuarkToString(quarks[1]), "title") &&
              quarks[2] == NULLQUARK,
          "XrmStringToBindingQuarkList tightened loose empty component");

    XDestroyWindow(display, window);
    return 1;
}

static int test_extensions(Display *display)
{
    int major = 99;
    int event = 98;
    int error = 97;
    CHECK(!XQueryExtension(display, "GLX", &major, &event, &error),
          "XQueryExtension reported unsupported GLX");
    CHECK(major == 0 && event == 0 && error == 0,
          "XQueryExtension did not clear unsupported outputs");
    CHECK(XInitExtension(display, "GLX") == NULL,
          "XInitExtension returned codes for unsupported extension");

    int xkbOpcode = 0, xkbEvent = 0, xkbError = 0, xkbMajor = 0, xkbMinor = 0;
    CHECK(XkbQueryExtension(display, &xkbOpcode, &xkbEvent, &xkbError,
                            &xkbMajor, &xkbMinor),
          "XkbQueryExtension must report supported");
    CHECK(XQueryExtension(display, XkbName, &major, &event, &error) &&
              major == xkbOpcode && event == xkbEvent && error == xkbError,
          "Generic and dedicated XKB extension codes disagree");

    const char *const expected[] = {SHAPENAME, "MIT-SHM", "XTEST", XkbName};
    int count = 0;
    char **names = XListExtensions(display, &count);
    CHECK(names != NULL, "XListExtensions returned NULL");
    CHECK(count == (int) ARRAY_LENGTH(expected) && names[count] == NULL,
          "XListExtensions returned an incorrect count or terminator");
    for (int i = 0; i < count; i++)
        CHECK(names[i] != NULL &&
                  XQueryExtension(display, names[i], NULL, NULL, NULL),
              "A listed extension did not round-trip through XQueryExtension");

    for (int i = 0; i < count; i++) {
        int matches = 0;
        for (int j = 0; j < count; j++)
            matches += strcmp(expected[i], names[j]) == 0;
        CHECK(matches == 1,
              "Expected extension missing or listed more than once");
    }
    CHECK(XFreeExtensionList(names) == 1, "XFreeExtensionList failed");
    CHECK(XFreeExtensionList(NULL) == 1, "XFreeExtensionList rejected NULL");

    /* MIT-SHM holds the highest built-in event base; derive the bound from it
     * rather than a literal so a reserve bump cannot silently invalidate this.
     */
    int shmOp = 0, shmEv = 0, shmErr = 0;
    CHECK(XQueryExtension(display, "MIT-SHM", &shmOp, &shmEv, &shmErr),
          "XQueryExtension must report MIT-SHM");

    XExtCodes *first = XAddExtension(display);
    XExtCodes *second = XAddExtension(display);
    CHECK(first != NULL && second != NULL, "XAddExtension returned NULL");
    CHECK(first->extension != second->extension,
          "extension ids were not unique");
    CHECK(first->major_opcode > 0 && first->first_event > 0 &&
              first->first_error > 0,
          "extension codes were not populated");

    /* Auto-assigned codes must sit above fixed built-ins plus synthetic XKB so
     * directly-registered extensions never land on a reserved code.
     */
    CHECK(first->major_opcode > xkbOpcode && second->major_opcode > xkbOpcode,
          "XAddExtension opcode collides with a built-in extension");
    CHECK(first->first_event > shmEv && first->first_error > xkbError,
          "XAddExtension event/error base collides with a built-in extension");
    for (int i = 0; i < 6; ++i) {
        XExtCodes *extra = XAddExtension(display);
        CHECK(extra != NULL, "extra XAddExtension returned NULL");
        CHECK(extra->major_opcode > xkbOpcode && extra->first_event > shmEv &&
                  extra->first_error > xkbError,
              "later XAddExtension code collides with a built-in extension");
    }
    CHECK(XESetCloseDisplay(display, first->extension,
                            counted_extension_close) == NULL,
          "first XESetCloseDisplay did not return NULL previous handler");
    CHECK(XESetCloseDisplay(display, first->extension, NULL) ==
              counted_extension_close,
          "second XESetCloseDisplay did not return previous handler");

    Display *nested = XOpenDisplay(NULL);
    CHECK(nested != NULL, "nested XOpenDisplay failed");
    XExtCodes *nestedCodes = XAddExtension(nested);
    CHECK(nestedCodes != NULL, "nested XAddExtension failed");
    extension_close_count = 0;
    XESetCloseDisplay(nested, nestedCodes->extension, counted_extension_close);
    XCloseDisplay(nested);
    CHECK(extension_close_count == 1,
          "extension close callback was not called");

    /* Safe stubs for XSync and MIT-SHM: probing clients should get stable
     * answers with zeroed outputs where an extension is unsupported.
     */
    int evBase = 99, errBase = 98;
    CHECK(!XSyncQueryExtension(display, &evBase, &errBase),
          "XSyncQueryExtension should report unsupported");
    CHECK(evBase == 0 && errBase == 0,
          "XSyncQueryExtension did not zero outputs");
    int nCounters = 99;
    CHECK(XSyncListSystemCounters(display, &nCounters) == NULL,
          "XSyncListSystemCounters should return NULL");
    CHECK(nCounters == 0, "XSyncListSystemCounters did not zero count");
    XSyncValue dummy = {.hi = 0, .lo = 0};
    CHECK(XSyncCreateCounter(display, dummy) == None,
          "XSyncCreateCounter should return None");

    evBase = 99;
    errBase = 98;
    int shapeOpcode = 99;
    CHECK(XQueryExtension(display, SHAPENAME, &shapeOpcode, &evBase, &errBase),
          "XQueryExtension should report SHAPE");
    CHECK(shapeOpcode > 0 && evBase > 0 && errBase > 0,
          "XQueryExtension returned invalid SHAPE codes");
    evBase = 99;
    errBase = 98;
    CHECK(XShapeQueryExtension(display, &evBase, &errBase),
          "XShapeQueryExtension should report SHAPE");
    CHECK(evBase > 0 && errBase > 0,
          "XShapeQueryExtension returned invalid bases");
    int shapeMajor = 0, shapeMinor = 0;
    CHECK(XShapeQueryVersion(display, &shapeMajor, &shapeMinor),
          "XShapeQueryVersion failed");
    CHECK(
        shapeMajor == SHAPE_MAJOR_VERSION && shapeMinor == SHAPE_MINOR_VERSION,
        "XShapeQueryVersion returned wrong version");
    Bool bShaped = True, cShaped = True;
    int xbs = 99, ybs = 98, xcs = 97, ycs = 96;
    unsigned int wbs = 0, hbs = 0, wcs = 0, hcs = 0;
    CHECK(
        XShapeQueryExtents(display, RootWindow(display, 0), &bShaped, &xbs,
                           &ybs, &wbs, &hbs, &cShaped, &xcs, &ycs, &wcs, &hcs),
        "XShapeQueryExtents failed");
    CHECK(!bShaped && !cShaped,
          "XShapeQueryExtents should report rectangular windows");
    CHECK(xbs == 0 && ybs == 0 && xcs == 0 && ycs == 0,
          "XShapeQueryExtents returned non-zero rectangular origins");
    CHECK(wbs == (unsigned int) DisplayWidth(display, 0) &&
              hbs == (unsigned int) DisplayHeight(display, 0) && wcs == wbs &&
              hcs == hbs,
          "XShapeQueryExtents did not return rectangular extents");
    int xc = 99, oc = 98;
    XRectangle *rootRects = XShapeGetRectangles(display, RootWindow(display, 0),
                                                ShapeBounding, &xc, &oc);
    CHECK(rootRects && xc == 1 && oc == YXBanded,
          "XShapeGetRectangles should return the default rectangle");
    CHECK(rootRects[0].x == 0 && rootRects[0].y == 0 &&
              rootRects[0].width == DisplayWidth(display, 0) &&
              rootRects[0].height == DisplayHeight(display, 0),
          "XShapeGetRectangles returned the wrong default rectangle");
    XFree(rootRects);

    /* Rectangle shaping: two disjoint squares define a non-rectangular bounding
     * shape. QueryExtents reports the union bbox, GetRectangles reads the
     * installed shape back, and the read-back rectangles cover the same total
     * area (round-trip through the mask decomposition).
     */
    Window shapeWin = XCreateSimpleWindow(
        display, RootWindow(display, DefaultScreen(display)), 0, 0, 32, 32, 0,
        0, 0);
    CHECK(shapeWin != None, "shape window creation failed");
    XRectangle shapeRects[2] = {
        {0, 0, 10, 10},
        {16, 16, 8, 8},
    };
    XShapeCombineRectangles(display, shapeWin, ShapeBounding, 0, 0, shapeRects,
                            2, ShapeSet, Unsorted);
    Bool sb = False, sc = True;
    int sbx = 9, sby = 9;
    unsigned int sbw = 0, sbh = 0, scw = 0, sch = 0;
    int scx = 0, scy = 0;
    CHECK(XShapeQueryExtents(display, shapeWin, &sb, &sbx, &sby, &sbw, &sbh,
                             &sc, &scx, &scy, &scw, &sch),
          "XShapeQueryExtents after rectangle shaping failed");
    CHECK(sb && !sc, "rectangle shaping should mark only the bounding shape");
    CHECK(sbx == 0 && sby == 0 && sbw == 24 && sbh == 24,
          "rectangle-shaped bounding extents wrong");

    int rectCount = 0, rectOrder = 99;
    XRectangle *readBack = XShapeGetRectangles(display, shapeWin, ShapeBounding,
                                               &rectCount, &rectOrder);
    CHECK(readBack && rectCount > 0,
          "XShapeGetRectangles should read installed rectangle shape");
    CHECK(rectOrder == YXBanded, "read-back rectangles should be YXBanded");
    long shapedArea = 0;
    for (int i = 0; i < rectCount; i++)
        shapedArea += (long) readBack[i].width * (long) readBack[i].height;
    CHECK(shapedArea == 10 * 10 + 8 * 8,
          "read-back rectangles cover the wrong area");
    XFree(readBack);

    /* Union grows the shape; Subtract removes part of it. */
    XRectangle unionRect = {24, 0, 8, 8};
    XShapeCombineRectangles(display, shapeWin, ShapeBounding, 0, 0, &unionRect,
                            1, ShapeUnion, Unsorted);
    CHECK(XShapeQueryExtents(display, shapeWin, &sb, &sbx, &sby, &sbw, &sbh,
                             &sc, &scx, &scy, &scw, &sch) &&
              sbw == 32,
          "ShapeUnion did not extend the bounding shape");
    XShapeCombineRectangles(display, shapeWin, ShapeBounding, 0, 0, &unionRect,
                            1, ShapeSubtract, Unsorted);
    readBack = XShapeGetRectangles(display, shapeWin, ShapeBounding, &rectCount,
                                   &rectOrder);
    long afterSub = 0;
    for (int i = 0; i < rectCount; i++)
        afterSub += (long) readBack[i].width * (long) readBack[i].height;
    CHECK(afterSub == 10 * 10 + 8 * 8,
          "ShapeSubtract did not restore the original area");
    XFree(readBack);

    /* A Region shape must produce the same result as the equivalent rectangle
     * list.
     */
    Window regionWin = XCreateSimpleWindow(
        display, RootWindow(display, DefaultScreen(display)), 0, 0, 32, 32, 0,
        0, 0);
    Region shapeRegion = XCreateRegion();
    XUnionRectWithRegion(&shapeRects[0], shapeRegion, shapeRegion);
    XUnionRectWithRegion(&shapeRects[1], shapeRegion, shapeRegion);
    XShapeCombineRegion(display, regionWin, ShapeBounding, 0, 0, shapeRegion,
                        ShapeSet);
    XDestroyRegion(shapeRegion);
    unsigned int rbw = 0, rbh = 0, rcw = 0, rch = 0;
    int rbx = 0, rby = 0, rcx = 0, rcy = 0;
    Bool rsb = False, rsc = True;
    CHECK(XShapeQueryExtents(display, regionWin, &rsb, &rbx, &rby, &rbw, &rbh,
                             &rsc, &rcx, &rcy, &rcw, &rch) &&
              rsb && rbx == 0 && rby == 0 && rbw == 24 && rbh == 24,
          "region shaping did not match the equivalent rectangle shape");
    XDestroyWindow(display, regionWin);

    /* XShapeOffsetShape translates the installed shape; extents shift by the
     * offset while the covered area is unchanged.
     */
    XShapeOffsetShape(display, shapeWin, ShapeBounding, 5, 5);
    CHECK(XShapeQueryExtents(display, shapeWin, &sb, &sbx, &sby, &sbw, &sbh,
                             &sc, &scx, &scy, &scw, &sch) &&
              sbx == 5 && sby == 5 && sbw == 24 && sbh == 24,
          "XShapeOffsetShape did not translate the bounding shape");
    XShapeOffsetShape(display, shapeWin, ShapeBounding, -5, -5);
    CHECK(XShapeQueryExtents(display, shapeWin, &sb, &sbx, &sby, &sbw, &sbh,
                             &sc, &scx, &scy, &scw, &sch) &&
              sbx == 0 && sby == 0,
          "XShapeOffsetShape did not translate back to the origin");

    /* XShapeCombineShape copies another window's installed shape. */
    Window copyWin = XCreateSimpleWindow(
        display, RootWindow(display, DefaultScreen(display)), 0, 0, 32, 32, 0,
        0, 0);
    XShapeCombineShape(display, copyWin, ShapeBounding, 0, 0, shapeWin,
                       ShapeBounding, ShapeSet);
    CHECK(XShapeQueryExtents(display, copyWin, &sb, &sbx, &sby, &sbw, &sbh, &sc,
                             &scx, &scy, &scw, &sch) &&
              sb && sbx == 0 && sby == 0 && sbw == 24 && sbh == 24,
          "XShapeCombineShape did not copy the source window shape");
    readBack = XShapeGetRectangles(display, copyWin, ShapeBounding, &rectCount,
                                   &rectOrder);
    long copyArea = 0;
    for (int i = 0; i < rectCount; i++)
        copyArea += (long) readBack[i].width * (long) readBack[i].height;
    CHECK(copyArea == 10 * 10 + 8 * 8,
          "XShapeCombineShape copied the wrong area");
    XFree(readBack);
    XDestroyWindow(display, copyWin);

    /* An unshaped source contributes its full window rectangle, positioned by
     * the offset.
     */
    Window plainWin = XCreateSimpleWindow(
        display, RootWindow(display, DefaultScreen(display)), 0, 0, 12, 10, 0,
        0, 0);
    Window destWin = XCreateSimpleWindow(
        display, RootWindow(display, DefaultScreen(display)), 0, 0, 32, 32, 0,
        0, 0);
    XShapeCombineShape(display, destWin, ShapeBounding, 2, 3, plainWin,
                       ShapeBounding, ShapeSet);
    CHECK(XShapeQueryExtents(display, destWin, &sb, &sbx, &sby, &sbw, &sbh, &sc,
                             &scx, &scy, &scw, &sch) &&
              sb && sbx == 2 && sby == 3 && sbw == 12 && sbh == 10,
          "XShapeCombineShape from an unshaped source should copy the full "
          "window rectangle");
    XDestroyWindow(display, destWin);
    XDestroyWindow(display, plainWin);

    /* An empty rectangle list under ShapeSet clips the window away entirely
     * (fully shaped, nothing visible), which is not the same as clearing the
     * shape.
     */
    XShapeCombineRectangles(display, shapeWin, ShapeBounding, 0, 0, NULL, 0,
                            ShapeSet, Unsorted);
    CHECK(XShapeQueryExtents(display, shapeWin, &sb, &sbx, &sby, &sbw, &sbh,
                             &sc, &scx, &scy, &scw, &sch) &&
              sb,
          "empty ShapeSet rectangle list should leave the window shaped");
    CHECK(XShapeGetRectangles(display, shapeWin, ShapeBounding, &rectCount,
                              &rectOrder) == NULL &&
              rectCount == 0,
          "empty-shaped window should expose no visible rectangles");

    /* A non-Set combine that grows the shape to cover the whole window must
     * keep the window shaped, exactly as an equivalent full ShapeSet would. The
     * window is shaped iff a mask was installed, regardless of coverage.
     */
    XRectangle fullRect = {0, 0, 32, 32};
    XShapeCombineRectangles(display, shapeWin, ShapeBounding, 0, 0, &fullRect,
                            1, ShapeSet, Unsorted);
    XShapeCombineRectangles(display, shapeWin, ShapeBounding, 0, 0, NULL, 0,
                            ShapeUnion, Unsorted);
    CHECK(XShapeQueryExtents(display, shapeWin, &sb, &sbx, &sby, &sbw, &sbh,
                             &sc, &scx, &scy, &scw, &sch) &&
              sb,
          "full-cover ShapeUnion should leave the window shaped");
    XDestroyWindow(display, shapeWin);

    CHECK(XShmQueryExtension(display), "XShmQueryExtension should be true");
    CHECK(XShmGetEventBase(display) != 0,
          "XShmGetEventBase should return a synthetic base");

    /* The generic probe must agree with XShmGetEventBase: report MIT-SHM
     * present and hand back the same event base, so ShmCompletion derives to
     * one value from either path.
     */
    int shmOpcode = 99, shmEvBase = 99, shmErrBase = 98;
    CHECK(XQueryExtension(display, "MIT-SHM", &shmOpcode, &shmEvBase,
                          &shmErrBase),
          "XQueryExtension should report MIT-SHM");
    CHECK(shmOpcode > 0 && shmEvBase == XShmGetEventBase(display),
          "XQueryExtension MIT-SHM disagrees with XShmGetEventBase");

    /* MIT-SHM must not reuse another extension's error base; SHAPE holds 128.
     */
    int shapeOp2 = 0, shapeEv2 = 0, shapeErr2 = 0;
    CHECK(XQueryExtension(display, SHAPENAME, &shapeOp2, &shapeEv2, &shapeErr2),
          "XQueryExtension should report SHAPE");
    CHECK(shmErrBase != shapeErr2,
          "MIT-SHM error base collides with SHAPE error base");
    int shmMajor = 99, shmMinor = 98;
    Bool sharedPix = True;
    CHECK(XShmQueryVersion(display, &shmMajor, &shmMinor, &sharedPix),
          "XShmQueryVersion failed");

    /* XShmCreatePixmap currently ignores its shared-memory buffer (creates a
     * regular pixmap), so the compat layer reports shared_pixmaps=False to keep
     * callers from relying on semantics the implementation does not honor.
     */
    CHECK(shmMajor == 1 && shmMinor == 2 && sharedPix == False,
          "XShmQueryVersion returned wrong values");

    char shmPixels[16] = {0};
    XShmSegmentInfo shminfo = {.shmaddr = shmPixels};
    XImage *shmImage =
        XShmCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                        32, ZPixmap, shmPixels, &shminfo, 2, 2);
    CHECK(shmImage, "XShmCreateImage failed");
    CHECK(shmImage->data == shmPixels, "XShmCreateImage did not alias shmaddr");
    Window shmWindow = XCreateSimpleWindow(
        display, RootWindow(display, DefaultScreen(display)), 0, 0, 2, 2, 0, 0,
        0);
    CHECK(shmWindow != None, "XShm completion window creation failed");
    CHECK(XShmPutImage(display, shmWindow,
                       DefaultGC(display, DefaultScreen(display)), shmImage, 0,
                       0, 0, 0, 2, 2, True),
          "XShmPutImage with completion failed");
    XEvent shmEvent;
    CHECK(XCheckTypedEvent(display, XShmGetEventBase(display) + ShmCompletion,
                           &shmEvent),
          "XShmPutImage did not queue completion event");
    XShmCompletionEvent *completion = (XShmCompletionEvent *) &shmEvent;
    CHECK(completion->drawable == shmWindow &&
              completion->major_code == X_ShmPutImage,
          "XShm completion event fields were incorrect");

    /* Attach/Detach track the client segment in the in-process model, and the
     * delegating readers/pixmap path must round-trip without crashing.
     */
    CHECK(XShmAttach(display, &shminfo), "XShmAttach should report success");
    CHECK(XShmGetImage(display, shmWindow, shmImage, 0, 0, AllPlanes),
          "XShmGetImage should read back the window via XGetSubImage");
    Pixmap shmPixmap =
        XShmCreatePixmap(display, shmWindow, shmPixels, &shminfo, 2, 2,
                         DefaultDepth(display, DefaultScreen(display)));
    CHECK(shmPixmap != None, "XShmCreatePixmap should return a valid pixmap");
    XFreePixmap(display, shmPixmap);
    CHECK(XShmDetach(display, &shminfo), "XShmDetach should report success");

    /* Library-owned mapping (shmaddr NULL, so XShmAttach shmat's it itself):
     * exercise the in-flight pin/unpin around XShmPutImage and the immediate
     * unmap on XShmDetach.
     */
    int ownShmid =
        shmget(IPC_PRIVATE, 2 * 2 * (int) sizeof(Uint32), IPC_CREAT | 0600);
    CHECK(ownShmid >= 0, "shmget for library-owned XShm test failed");
    XShmSegmentInfo ownInfo = {.shmid = ownShmid, .shmaddr = NULL};
    CHECK(XShmAttach(display, &ownInfo),
          "XShmAttach of a library-owned segment should succeed");
    shmctl(ownShmid, IPC_RMID, NULL);
    CHECK(ownInfo.shmaddr,
          "XShmAttach should map a NULL-shmaddr segment itself");
    XImage *ownImage =
        XShmCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                        32, ZPixmap, ownInfo.shmaddr, &ownInfo, 2, 2);
    CHECK(ownImage, "library-owned XShmCreateImage failed");
    CHECK(XShmPutImage(display, shmWindow,
                       DefaultGC(display, DefaultScreen(display)), ownImage, 0,
                       0, 0, 0, 2, 2, False),
          "library-owned XShmPutImage failed");
    XDestroyImage(ownImage);
    CHECK(XShmDetach(display, &ownInfo),
          "XShmDetach of a library-owned segment should succeed");
    CHECK(!ownInfo.shmaddr,
          "XShmDetach should clear a library-owned shmaddr after unmapping");

    /* A read-only self-mapped segment must be rejected by XShmGetImage, not
     * faulted: XGetSubImage writes the copied-back pixels into a read-only
     * mapping otherwise.
     */
    int roShmid =
        shmget(IPC_PRIVATE, 2 * 2 * (int) sizeof(Uint32), IPC_CREAT | 0600);
    CHECK(roShmid >= 0, "shmget for read-only XShm test failed");
    XShmSegmentInfo roInfo = {
        .shmid = roShmid, .shmaddr = NULL, .readOnly = True};
    CHECK(XShmAttach(display, &roInfo),
          "XShmAttach read-only self-map should succeed");
    shmctl(roShmid, IPC_RMID, NULL);
    XImage *roImage =
        XShmCreateImage(display, DefaultVisual(display, DefaultScreen(display)),
                        32, ZPixmap, roInfo.shmaddr, &roInfo, 2, 2);
    CHECK(roImage, "read-only XShmCreateImage failed");
    CHECK(!XShmGetImage(display, shmWindow, roImage, 0, 0, AllPlanes),
          "XShmGetImage into a read-only segment must be rejected");
    XDestroyImage(roImage);
    XShmDetach(display, &roInfo);
    if (roInfo.shmaddr)
        shmdt(roInfo.shmaddr);

    XDestroyWindow(display, shmWindow);
    XDestroyImage(shmImage);

    evBase = 99;
    errBase = 98;
    CHECK(
        !XRenderQueryExtension(display, &evBase, &errBase),
        "XRenderQueryExtension should report unsupported while ops are stubs");
    CHECK(evBase == 0 && errBase == 0,
          "XRenderQueryExtension did not zero outputs");

    evBase = 99;
    errBase = 98;
    CHECK(!XFixesQueryExtension(display, &evBase, &errBase),
          "XFixesQueryExtension should report unsupported");
    CHECK(evBase == 0 && errBase == 0,
          "XFixesQueryExtension did not zero outputs");
    evBase = 99;
    errBase = 98;
    CHECK(!XDamageQueryExtension(display, &evBase, &errBase),
          "XDamageQueryExtension should report unsupported");
    CHECK(evBase == 0 && errBase == 0,
          "XDamageQueryExtension did not zero outputs");
    evBase = 99;
    errBase = 98;
    CHECK(!XRRQueryExtension(display, &evBase, &errBase),
          "XRRQueryExtension should report unsupported");
    CHECK(evBase == 0 && errBase == 0,
          "XRRQueryExtension did not zero outputs");
    int opcode = 77;
    xkbMajor = 1;
    xkbMinor = 1;
    evBase = 99;
    errBase = 98;

    /* xfreerdp / Motif / GTK probe XkbUseExtension and XkbQueryExtension before
     * any keyboard work and refuse to start when either reports unavailable.
     * The compat layer reports "available" with synthetic opcode / event /
     * error base codes chosen above the core protocol range so "event.type -
     * eventBase" math against the synthetic event base does not collide with X
     * core events. The two probes must agree; the prior inconsistency
     * (UseExtension true, QueryExtension false) was diagnosed by Codex as
     * load-bearing on xfreerdp boot.
     */
    CHECK(XkbQueryExtension(display, &opcode, &evBase, &errBase, &xkbMajor,
                            &xkbMinor),
          "XkbQueryExtension must report supported to match XkbUseExtension");
    CHECK(opcode != 0 && evBase != 0 && errBase != 0,
          "XkbQueryExtension synthetic bases must be nonzero");
    CHECK(evBase > 34,
          "XkbQueryExtension event base must clear the core event range");
    int useMajor = 0;
    int useMinor = 0;
    CHECK(XkbUseExtension(display, &useMajor, &useMinor),
          "XkbUseExtension must report supported");

    /* XDoubleToFixed must clamp out-of-range and NaN inputs instead of invoking
     * undefined behavior on the double->int cast.
     */
    CHECK(XDoubleToFixed(0.0) == 0, "XDoubleToFixed zero failed");
    CHECK(XDoubleToFixed(1.0) == 0x10000, "XDoubleToFixed one failed");
    CHECK(XDoubleToFixed(-1.0) == -0x10000, "XDoubleToFixed minus one failed");
    CHECK(XDoubleToFixed(1.0e100) == 0x7FFFFFFF,
          "XDoubleToFixed positive overflow did not saturate");
    CHECK(XDoubleToFixed(-1.0e100) == (int) (-0x7FFFFFFF - 1),
          "XDoubleToFixed negative overflow did not saturate");
    double nanVal = strtod("NaN", NULL);
    CHECK(XDoubleToFixed(nanVal) == 0, "XDoubleToFixed NaN did not return 0");
    return 1;
}

static int test_selection(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 16, 16, 0, 0, 0);
    XSelectInput(display, window,
                 PropertyChangeMask | SubstructureNotifyMask | NoEventMask);
    Atom clipboard = XInternAtom(display, "CLIPBOARD", False);
    Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
    Atom targets = XInternAtom(display, "TARGETS", False);
    Atom prop = XInternAtom(display, "SDL2X11_SEL_TEST", False);

    XSelectInput(display, root, SubstructureNotifyMask);

    /* A clipboard update during the very first fetch, before anything has been
     * pushed (so lastPushed is NULL and the echo guard cannot classify it),
     * must not expire the owner we are fetching from. Regression for a spurious
     * startup SDL_CLIPBOARDUPDATE aborting the fetch. Runs first, while
     * lastPushed is still NULL.
     */
    Window firstWin = XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
    XEvent rootEvent;
    while (XCheckTypedWindowEvent(display, root, CreateNotify, &rootEvent)) {
    }
    Window qtRoot, qtParent, *qtKids = NULL;
    unsigned int qtBefore = 0, qtAfter = 0;
    XQueryTree(display, root, &qtRoot, &qtParent, &qtKids, &qtBefore);
    if (qtKids)
        XFree(qtKids);
    XSetSelectionOwner(display, clipboard, firstWin, CurrentTime);
    CHECK(!XCheckTypedWindowEvent(display, root, CreateNotify, &rootEvent),
          "internal clipboard requestor leaked CreateNotify on root");
    XSelectInput(display, root, NoEventMask);

    /* Claiming CLIPBOARD lazily creates the hidden requestor as a child of the
     * root; it must stay out of a client's XQueryTree walk.
     */
    qtKids = NULL;
    XQueryTree(display, root, &qtRoot, &qtParent, &qtKids, &qtAfter);
    if (qtKids)
        XFree(qtKids);
    CHECK(qtAfter == qtBefore,
          "internal clipboard requestor leaked into XQueryTree(root)");
    XEvent firstDrain;
    while (XCheckTypedEvent(display, SelectionRequest, &firstDrain)) {
    }
    while (XCheckTypedEvent(display, SelectionClear, &firstDrain)) {
    }
    SDL_SetClipboardText("spurious-startup-value");
    clipboardHandleExternalUpdate(display);
    CHECK(!XCheckTypedEvent(display, SelectionClear, &firstDrain),
          "clipboard update during the first fetch (lastPushed NULL) must not "
          "expire the owner");
    CHECK(XGetSelectionOwner(display, clipboard) == firstWin,
          "owner was revoked by an update during the first fetch");
    XSetSelectionOwner(display, clipboard, None, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &firstDrain)) {
    }
    XDestroyWindow(display, firstWin);

    /* No owner: XConvertSelection emits SelectionNotify with property=None. */
    SDL_SetClipboardText("");
    XConvertSelection(display, XInternAtom(display, "PRIMARY", False), utf8,
                      prop, window, CurrentTime);
    XEvent ev;
    CHECK(XCheckTypedEvent(display, SelectionNotify, &ev),
          "missing SelectionNotify for no-owner");
    CHECK(ev.xselection.property == None,
          "no-owner SelectionNotify should carry property=None");

    /* Destroying an owner releases all its selections, including when the
     * owner is a descendant destroyed as part of a window tree. */
    Atom primary = XInternAtom(display, "PRIMARY", False);
    Atom secondary = XInternAtom(display, "SECONDARY", False);
    Atom survivingSelection =
        XInternAtom(display, "TEST_SURVIVING_SELECTION", False);
    Window selectionParent =
        XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
    Window selectionChild =
        XCreateSimpleWindow(display, selectionParent, 0, 0, 4, 4, 0, 0, 0);
    XSetSelectionOwner(display, primary, selectionChild, CurrentTime);
    XSetSelectionOwner(display, secondary, selectionChild, CurrentTime);
    XSetSelectionOwner(display, survivingSelection, window, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &ev)) {
    }
    XDestroyWindow(display, selectionParent);
    CHECK(XGetSelectionOwner(display, primary) == None &&
              XGetSelectionOwner(display, secondary) == None,
          "destroyed window retained a selection");
    CHECK(XGetSelectionOwner(display, survivingSelection) == window,
          "destroying another window cleared an unrelated selection");
    CHECK(!XCheckTypedEvent(display, SelectionClear, &ev),
          "destroyed owner received SelectionClear");
    XConvertSelection(display, primary, utf8, prop, window, CurrentTime);
    CHECK(XCheckTypedEvent(display, SelectionNotify, &ev) &&
              ev.xselection.property == None &&
              ev.xselection.requestor == window &&
              ev.xselection.selection == primary &&
              ev.xselection.target == utf8,
          "destroyed owner did not result in a refusing SelectionNotify");
    Window replacement =
        XCreateSimpleWindow(display, root, 0, 0, 4, 4, 0, 0, 0);
    XSetSelectionOwner(display, primary, replacement, CurrentTime);
    CHECK(XGetSelectionOwner(display, primary) == replacement &&
              !XCheckTypedEvent(display, SelectionClear, &ev),
          "replacing a destroyed owner sent SelectionClear or failed");
    XDestroyWindow(display, replacement);
    CHECK(XGetSelectionOwner(display, primary) == None,
          "directly destroyed owner retained selection");
    XSetSelectionOwner(display, survivingSelection, None, CurrentTime);

    /* A destroyed owner keeps the last-change time, so an older claim still
     * loses to it. */
    Atom stamped = XInternAtom(display, "TEST_STAMPED_SELECTION", False);
    Window stampedOwner =
        XCreateSimpleWindow(display, root, 0, 0, 4, 4, 0, 0, 0);
    XSetSelectionOwner(display, stamped, stampedOwner, 100);
    XDestroyWindow(display, stampedOwner);
    Window staleClaim = XCreateSimpleWindow(display, root, 0, 0, 4, 4, 0, 0, 0);
    XSetSelectionOwner(display, stamped, staleClaim, 99);
    CHECK(XGetSelectionOwner(display, stamped) == None,
          "claim older than a destroyed owner's time took the selection");
    XSetSelectionOwner(display, stamped, staleClaim, 101);
    CHECK(XGetSelectionOwner(display, stamped) == staleClaim,
          "newer claim after owner destruction was refused");
    XSetSelectionOwner(display, stamped, None, CurrentTime);
    XDestroyWindow(display, staleClaim);
    while (XCheckTypedEvent(display, SelectionClear, &ev)) {
    }

    /* Owner replacement: setting a new owner posts SelectionClear to the
     * previous owner.
     */
    Window owner1 = XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
    Window owner2 = XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
    XSetSelectionOwner(display, clipboard, owner1, CurrentTime);
    CHECK(XGetSelectionOwner(display, clipboard) == owner1,
          "XGetSelectionOwner did not return new owner");
    XSetSelectionOwner(display, clipboard, owner2, CurrentTime);
    CHECK(XCheckTypedEvent(display, SelectionClear, &ev),
          "missing SelectionClear for previous owner");
    CHECK(ev.xselectionclear.window == owner1,
          "SelectionClear delivered to wrong window");

    /* SDL clipboard text bridge for CLIPBOARD targets. */
    XSetSelectionOwner(display, clipboard, None, CurrentTime);
    SDL_SetClipboardText("hello");
    CHECK(XGetSelectionOwner(display, clipboard) == root,
          "SDL-backed clipboard should report root as owner");
    XConvertSelection(display, clipboard, utf8, prop, window, CurrentTime);
    CHECK(XCheckTypedEvent(display, SelectionNotify, &ev),
          "missing SelectionNotify for SDL-backed conversion");
    CHECK(ev.xselection.property == prop,
          "SDL-backed SelectionNotify wrong property");
    XConvertSelection(display, clipboard, utf8, None, window, CurrentTime);
    CHECK(XCheckTypedEvent(display, SelectionNotify, &ev),
          "missing SelectionNotify for default property conversion");
    CHECK(ev.xselection.property == utf8,
          "property=None conversion did not default to target atom");

    XConvertSelection(display, clipboard, targets, prop, window, CurrentTime);
    CHECK(XCheckTypedEvent(display, SelectionNotify, &ev),
          "missing SelectionNotify for SDL-backed TARGETS conversion");
    CHECK(ev.xselection.property == prop,
          "SDL-backed TARGETS SelectionNotify wrong property");
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nItems = 0;
    unsigned long bytesAfter = 0;
    unsigned char *data = NULL;
    CHECK(XGetWindowProperty(display, window, prop, 0, 3, False, XA_ATOM,
                             &actualType, &actualFormat, &nItems, &bytesAfter,
                             &data) == Success,
          "XGetWindowProperty for SDL-backed TARGETS failed");
    CHECK(actualType == XA_ATOM && actualFormat == 32 && nItems == 3 &&
              bytesAfter == 0,
          "SDL-backed TARGETS property had wrong shape");
    CHECK(data != NULL, "SDL-backed TARGETS property data missing");
    Atom *atoms = (Atom *) data;
    CHECK(atoms[0] == targets && atoms[1] == utf8 && atoms[2] == XA_STRING,
          "SDL-backed TARGETS atom list was incorrect");
    XFree(data);

    /* Outbound push: an X owner's CLIPBOARD is mirrored to SDL so an external
     * host app can paste it. Play the owner here: answer the SelectionRequest
     * the layer fires on XSetSelectionOwner, then confirm the payload landed on
     * SDL's clipboard and the internal SelectionNotify never leaked out. Flush
     * any queued clipboard-change echo while no X owner exists, so it cannot
     * spuriously expire the owner set just below (mirrors real timing, where an
     * external change lands before a client claims ownership).
     */
    for (int i = 0; i < 4; i++)
        XPending(display);

    /* Drain stale SelectionRequests left by the earlier owner1/owner2 claims
     * (each CLIPBOARD claim now fires an outbound fetch); those dummy owners
     * never answered, so only the request from the claim below should remain.
     */
    XEvent flush;
    while (XCheckTypedEvent(display, SelectionRequest, &flush)) {
    }
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent req;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &req),
          "outbound push did not post a SelectionRequest to the owner");
    CHECK(req.xselectionrequest.target == utf8,
          "outbound SelectionRequest target should be UTF8_STRING");
    Window requestor = req.xselectionrequest.requestor;
    Atom reqProp = req.xselectionrequest.property;
    const char *payload = "outbound-clip";
    XChangeProperty(display, requestor, reqProp, utf8, 8, PropModeReplace,
                    (const unsigned char *) payload, (int) strlen(payload));
    XEvent notify;
    memset(&notify, 0, sizeof(notify));
    notify.xselection.type = SelectionNotify;
    notify.xselection.requestor = requestor;
    notify.xselection.selection = clipboard;
    notify.xselection.target = utf8;
    notify.xselection.property = reqProp;
    notify.xselection.time = CurrentTime;
    XSendEvent(display, requestor, False, 0, &notify);

    /* Drain until the swallowed SelectionNotify has driven the push, rather
     * than assuming a fixed pump count.
     */
    char *hostText = NULL;
    for (int i = 0; i < 16; i++) {
        XPending(display);
        hostText = SDL_GetClipboardText();
        if (hostText && strcmp(hostText, payload) == 0)
            break;
        if (hostText) {
            SDL_free(hostText);
            hostText = NULL;
        }
    }
    CHECK(hostText && strcmp(hostText, payload) == 0,
          "outbound push did not reach the SDL clipboard");
    SDL_free(hostText);
    CHECK(!XCheckTypedEvent(display, SelectionNotify, &notify),
          "internal SelectionNotify leaked to the client");

    /* A superseded fetch's late reply must not overwrite the current fetch.
     * Claim CLIPBOARD for two owners back to back, then answer the first
     * (stale) and the second (current); only the current owner's data may reach
     * SDL.
     */
    XEvent flush2;
    while (XCheckTypedEvent(display, SelectionRequest, &flush2)) {
    }
    XSetSelectionOwner(display, clipboard, owner1, CurrentTime);
    XEvent reqA;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqA),
          "no SelectionRequest for the first racing owner");
    Window rqA = reqA.xselectionrequest.requestor;
    Atom propA = reqA.xselectionrequest.property;
    XSetSelectionOwner(display, clipboard, owner2, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &flush2)) {
    }
    XEvent reqB;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqB),
          "no SelectionRequest for the second racing owner");
    Window rqB = reqB.xselectionrequest.requestor;
    Atom propB = reqB.xselectionrequest.property;
    CHECK(propA != propB,
          "consecutive fetches should use distinct receiving properties");
    XChangeProperty(display, rqA, propA, utf8, 8, PropModeReplace,
                    (const unsigned char *) "STALE-A", 7);
    XEvent nA;
    memset(&nA, 0, sizeof(nA));
    nA.xselection.type = SelectionNotify;
    nA.xselection.requestor = rqA;
    nA.xselection.selection = clipboard;
    nA.xselection.target = utf8;
    nA.xselection.property = propA;
    nA.xselection.time = CurrentTime;
    XSendEvent(display, rqA, False, 0, &nA);
    XChangeProperty(display, rqB, propB, utf8, 8, PropModeReplace,
                    (const unsigned char *) "CURRENT-B", 9);
    XEvent nB;
    memset(&nB, 0, sizeof(nB));
    nB.xselection.type = SelectionNotify;
    nB.xselection.requestor = rqB;
    nB.xselection.selection = clipboard;
    nB.xselection.target = utf8;
    nB.xselection.property = propB;
    nB.xselection.time = CurrentTime;
    XSendEvent(display, rqB, False, 0, &nB);
    char *raceText = NULL;
    for (int i = 0; i < 16; i++) {
        XPending(display);
        raceText = SDL_GetClipboardText();
        if (raceText && strcmp(raceText, "CURRENT-B") == 0)
            break;
        if (raceText) {
            SDL_free(raceText);
            raceText = NULL;
        }
    }
    CHECK(raceText && strcmp(raceText, "CURRENT-B") == 0,
          "a superseded fetch reply overwrote the current clipboard");
    SDL_free(raceText);
    XSetSelectionOwner(display, clipboard, None, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &flush2)) {
    }

    /* A superseded fetch's decline must not cancel the current fetch: owner C
     * declines (property None) while owner D supplies text; D's text must still
     * reach SDL rather than being dropped as if unsolicited.
     */
    while (XCheckTypedEvent(display, SelectionRequest, &flush2)) {
    }
    XSetSelectionOwner(display, clipboard, owner1, CurrentTime);
    XEvent reqC;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqC),
          "no SelectionRequest for the declining owner");
    Window rqC = reqC.xselectionrequest.requestor;
    XSetSelectionOwner(display, clipboard, owner2, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &flush2)) {
    }
    XEvent reqD;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqD),
          "no SelectionRequest for the supplying owner");
    Window rqD = reqD.xselectionrequest.requestor;
    Atom propD = reqD.xselectionrequest.property;
    XEvent nC;
    memset(&nC, 0, sizeof(nC));
    nC.xselection.type = SelectionNotify;
    nC.xselection.requestor = rqC;
    nC.xselection.selection = clipboard;
    nC.xselection.target = utf8;
    nC.xselection.property = None;
    nC.xselection.time = CurrentTime;
    XSendEvent(display, rqC, False, 0, &nC);
    XChangeProperty(display, rqD, propD, utf8, 8, PropModeReplace,
                    (const unsigned char *) "DECLINE-D", 9);
    XEvent nD;
    memset(&nD, 0, sizeof(nD));
    nD.xselection.type = SelectionNotify;
    nD.xselection.requestor = rqD;
    nD.xselection.selection = clipboard;
    nD.xselection.target = utf8;
    nD.xselection.property = propD;
    nD.xselection.time = CurrentTime;
    XSendEvent(display, rqD, False, 0, &nD);
    char *declineText = NULL;
    for (int i = 0; i < 16; i++) {
        XPending(display);
        declineText = SDL_GetClipboardText();
        if (declineText && strcmp(declineText, "DECLINE-D") == 0)
            break;
        if (declineText) {
            SDL_free(declineText);
            declineText = NULL;
        }
    }
    CHECK(declineText && strcmp(declineText, "DECLINE-D") == 0,
          "a superseded fetch decline dropped the current fetch reply");
    SDL_free(declineText);
    XSetSelectionOwner(display, clipboard, None, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &flush2)) {
    }

    /* A legacy owner may decline UTF8_STRING but serve XA_STRING. The outbound
     * mirror should retry STRING instead of leaving the old host clipboard.
     */
    while (XCheckTypedEvent(display, SelectionRequest, &flush2)) {
    }
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent reqString1;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqString1),
          "STRING fallback test did not post the UTF8 request");
    CHECK(reqString1.xselectionrequest.target == utf8,
          "STRING fallback test should start with UTF8_STRING");
    Window rqString = reqString1.xselectionrequest.requestor;
    Atom propString = reqString1.xselectionrequest.property;
    XEvent declineUtf8;
    memset(&declineUtf8, 0, sizeof(declineUtf8));
    declineUtf8.xselection.type = SelectionNotify;
    declineUtf8.xselection.requestor = rqString;
    declineUtf8.xselection.selection = clipboard;
    declineUtf8.xselection.target = utf8;
    declineUtf8.xselection.property = None;
    declineUtf8.xselection.time = CurrentTime;
    XSendEvent(display, rqString, False, 0, &declineUtf8);
    XEvent reqString2;
    Bool sawStringRetry = False;
    for (int i = 0; i < 8 && !sawStringRetry; i++) {
        XPending(display);
        sawStringRetry =
            XCheckTypedEvent(display, SelectionRequest, &reqString2);
    }
    CHECK(sawStringRetry, "UTF8 decline did not retry XA_STRING");
    CHECK(reqString2.xselectionrequest.target == XA_STRING,
          "retry target should be XA_STRING");
    CHECK(reqString2.xselectionrequest.requestor == rqString &&
              reqString2.xselectionrequest.property == propString,
          "STRING retry should reuse the active requestor/property");
    XChangeProperty(display, rqString, propString, XA_STRING, 8,
                    PropModeReplace, (const unsigned char *) "latin1-clip", 11);
    XEvent notifyString;
    memset(&notifyString, 0, sizeof(notifyString));
    notifyString.xselection.type = SelectionNotify;
    notifyString.xselection.requestor = rqString;
    notifyString.xselection.selection = clipboard;
    notifyString.xselection.target = XA_STRING;
    notifyString.xselection.property = propString;
    notifyString.xselection.time = CurrentTime;
    XSendEvent(display, rqString, False, 0, &notifyString);
    char *stringText = NULL;
    for (int i = 0; i < 16; i++) {
        XPending(display);
        stringText = SDL_GetClipboardText();
        if (stringText && strcmp(stringText, "latin1-clip") == 0)
            break;
        if (stringText) {
            SDL_free(stringText);
            stringText = NULL;
        }
    }
    CHECK(stringText && strcmp(stringText, "latin1-clip") == 0,
          "XA_STRING fallback did not reach the SDL clipboard");
    SDL_free(stringText);
    XSetSelectionOwner(display, clipboard, None, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &flush2)) {
    }

    /* An XA_STRING (Latin-1) reply is transcoded to UTF-8 before reaching SDL:
     * the byte 0xE9 ('e' acute) must become the two UTF-8 bytes 0xC3 0xA9.
     */
    while (XCheckTypedEvent(display, SelectionRequest, &flush2)) {
    }
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent reqL;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqL),
          "latin1 test did not post the UTF8 request");
    Window rqL = reqL.xselectionrequest.requestor;
    XEvent declineL;
    memset(&declineL, 0, sizeof(declineL));
    declineL.xselection.type = SelectionNotify;
    declineL.xselection.requestor = rqL;
    declineL.xselection.selection = clipboard;
    declineL.xselection.target = utf8;
    declineL.xselection.property = None;
    declineL.xselection.time = CurrentTime;
    XSendEvent(display, rqL, False, 0, &declineL);
    XEvent reqL2;
    Bool sawL2 = False;
    for (int i = 0; i < 8 && !sawL2; i++) {
        XPending(display);
        sawL2 = XCheckTypedEvent(display, SelectionRequest, &reqL2);
    }
    CHECK(sawL2 && reqL2.xselectionrequest.target == XA_STRING,
          "latin1 test did not retry XA_STRING");
    Atom propL = reqL2.xselectionrequest.property;
    const unsigned char latin1[] = {'c', 'a', 'f', 0xE9};
    const char *utf8Expected = "caf\xC3\xA9";
    XChangeProperty(display, rqL, propL, XA_STRING, 8, PropModeReplace, latin1,
                    4);
    XEvent notifyL;
    memset(&notifyL, 0, sizeof(notifyL));
    notifyL.xselection.type = SelectionNotify;
    notifyL.xselection.requestor = rqL;
    notifyL.xselection.selection = clipboard;
    notifyL.xselection.target = XA_STRING;
    notifyL.xselection.property = propL;
    notifyL.xselection.time = CurrentTime;
    XSendEvent(display, rqL, False, 0, &notifyL);
    char *latinText = NULL;
    for (int i = 0; i < 16; i++) {
        XPending(display);
        latinText = SDL_GetClipboardText();
        if (latinText && strcmp(latinText, utf8Expected) == 0)
            break;
        if (latinText) {
            SDL_free(latinText);
            latinText = NULL;
        }
    }
    CHECK(latinText && strcmp(latinText, utf8Expected) == 0,
          "Latin-1 XA_STRING reply was not transcoded to UTF-8");
    SDL_free(latinText);
    XSetSelectionOwner(display, clipboard, None, CurrentTime);
    while (XCheckTypedEvent(display, SelectionClear, &flush2)) {
    }

    /* A reply with a non-text type/format is dropped, not mirrored with a wrong
     * byte length: the host clipboard keeps whatever it held before.
     */
    char *beforeBogus = SDL_GetClipboardText();
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent req2;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &req2),
          "second fetch did not post a SelectionRequest");
    Window requestor2 = req2.xselectionrequest.requestor;
    Atom reqProp2 = req2.xselectionrequest.property;
    Atom bogus[] = {utf8};
    XChangeProperty(display, requestor2, reqProp2, XA_ATOM, 32, PropModeReplace,
                    (const unsigned char *) bogus, 1);
    XEvent notify2;
    memset(&notify2, 0, sizeof(notify2));
    notify2.xselection.type = SelectionNotify;
    notify2.xselection.requestor = requestor2;
    notify2.xselection.selection = clipboard;
    notify2.xselection.target = utf8;
    notify2.xselection.property = reqProp2;
    notify2.xselection.time = CurrentTime;
    XSendEvent(display, requestor2, False, 0, &notify2);
    for (int i = 0; i < 8; i++)
        XPending(display);
    char *afterBogus = SDL_GetClipboardText();
    CHECK(afterBogus && beforeBogus && strcmp(afterBogus, beforeBogus) == 0,
          "non-text clipboard reply should have been dropped, not mirrored");
    SDL_free(afterBogus);
    SDL_free(beforeBogus);

    /* INCR reassembly: an owner too large for one property answers with an INCR
     * size hint, then streams the payload as chunks, each acked by a property
     * delete. Play that owner and confirm the reassembled text reaches SDL.
     */
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent req3;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &req3),
          "INCR fetch did not post a SelectionRequest");
    Window requestor3 = req3.xselectionrequest.requestor;
    Atom incrProp = req3.xselectionrequest.property;
    Atom incrType = XInternAtom(display, "INCR", False);
    long incrSize = 32;
    XChangeProperty(display, requestor3, incrProp, incrType, 32,
                    PropModeReplace, (const unsigned char *) &incrSize, 1);
    XEvent notify3;
    memset(&notify3, 0, sizeof(notify3));
    notify3.xselection.type = SelectionNotify;
    notify3.xselection.requestor = requestor3;
    notify3.xselection.selection = clipboard;
    notify3.xselection.target = utf8;
    notify3.xselection.property = incrProp;
    notify3.xselection.time = CurrentTime;
    XSendEvent(display, requestor3, False, 0, &notify3);

    const char *chunks[] = {
        "Hello, ",
        "this is an ",
        "INCR clipboard payload.",
    };
    const char *incrFull = "Hello, this is an INCR clipboard payload.";
    int nchunks = 3;
    int chunkIdx = 0;
    Bool sentTerminator = False;
    Bool incrDone = False;
    for (int iter = 0; iter < 64 && !incrDone; iter++) {
        XPending(display);
        XEvent pe;

        /* Each property delete the layer posts acks a chunk; send the next one,
         * then a zero-length chunk to terminate.
         */
        while (
            XCheckTypedWindowEvent(display, requestor3, PropertyNotify, &pe)) {
            if (pe.xproperty.state != PropertyDelete)
                continue;
            if (chunkIdx < nchunks) {
                XChangeProperty(display, requestor3, incrProp, utf8, 8,
                                PropModeReplace,
                                (const unsigned char *) chunks[chunkIdx],
                                (int) strlen(chunks[chunkIdx]));
                chunkIdx++;
            } else if (!sentTerminator) {
                XChangeProperty(display, requestor3, incrProp, utf8, 8,
                                PropModeReplace, (const unsigned char *) "", 0);
                sentTerminator = True;
            }
        }
        char *cur = SDL_GetClipboardText();
        if (cur && strcmp(cur, incrFull) == 0)
            incrDone = True;
        if (cur)
            SDL_free(cur);
    }
    CHECK(incrDone, "INCR payload did not reassemble onto the SDL clipboard");

    /* A malformed INCR size hint (wrong format) is dropped, not entered as a
     * streaming transfer: the clipboard keeps the reassembled payload.
     */
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent reqBad;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqBad),
          "malformed-INCR test did not post a SelectionRequest");
    Window requestorBad = reqBad.xselectionrequest.requestor;
    Atom incrPropBad = reqBad.xselectionrequest.property;
    char badHint = 1;
    XChangeProperty(display, requestorBad, incrPropBad, incrType, 8,
                    PropModeReplace, (const unsigned char *) &badHint, 1);
    XEvent notifyBad;
    memset(&notifyBad, 0, sizeof(notifyBad));
    notifyBad.xselection.type = SelectionNotify;
    notifyBad.xselection.requestor = requestorBad;
    notifyBad.xselection.selection = clipboard;
    notifyBad.xselection.target = utf8;
    notifyBad.xselection.property = incrPropBad;
    notifyBad.xselection.time = CurrentTime;
    XSendEvent(display, requestorBad, False, 0, &notifyBad);
    for (int i = 0; i < 8; i++)
        XPending(display);
    char *afterBadHint = SDL_GetClipboardText();
    CHECK(afterBadHint && strcmp(afterBadHint, incrFull) == 0,
          "malformed INCR size hint should have been dropped");
    SDL_free(afterBadHint);

    /* Clearing the owner mid-INCR abandons the transfer: a late chunk from the
     * old request must not push. Start an INCR, let the layer ack it, clear the
     * owner, then send a chunk and confirm the SDL clipboard is untouched.
     */
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent req4;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &req4),
          "cancel test did not post a SelectionRequest");
    Window requestor4 = req4.xselectionrequest.requestor;
    Atom incrProp4 = req4.xselectionrequest.property;
    XChangeProperty(display, requestor4, incrProp4, incrType, 32,
                    PropModeReplace, (const unsigned char *) &incrSize, 1);
    XEvent notify4;
    memset(&notify4, 0, sizeof(notify4));
    notify4.xselection.type = SelectionNotify;
    notify4.xselection.requestor = requestor4;
    notify4.xselection.selection = clipboard;
    notify4.xselection.target = utf8;
    notify4.xselection.property = incrProp4;
    notify4.xselection.time = CurrentTime;
    XSendEvent(display, requestor4, False, 0, &notify4);
    XEvent drain;
    for (int i = 0; i < 4; i++)
        XPending(display);
    while (
        XCheckTypedWindowEvent(display, requestor4, PropertyNotify, &drain)) {
    }
    XSetSelectionOwner(display, clipboard, None, CurrentTime);
    XChangeProperty(display, requestor4, incrProp4, utf8, 8, PropModeReplace,
                    (const unsigned char *) "SHOULD-NOT-APPEAR", 17);
    for (int i = 0; i < 8; i++)
        XPending(display);
    char *afterCancel = SDL_GetClipboardText();
    CHECK(afterCancel && strcmp(afterCancel, incrFull) == 0,
          "chunk after owner-clear must not push to the SDL clipboard");
    SDL_free(afterCancel);

    /* An empty selection pushes "" without its own SDL_CLIPBOARDUPDATE echo
     * being mistaken for an external change and revoking the owner.
     */
    XEvent flushE;
    while (XCheckTypedEvent(display, SelectionRequest, &flushE)) {
    }
    while (XCheckTypedEvent(display, SelectionClear, &flushE)) {
    }
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent reqE;
    CHECK(XCheckTypedEvent(display, SelectionRequest, &reqE),
          "empty-push test did not post a SelectionRequest");
    Window rqE = reqE.xselectionrequest.requestor;
    Atom propE = reqE.xselectionrequest.property;
    XChangeProperty(display, rqE, propE, utf8, 8, PropModeReplace,
                    (const unsigned char *) "", 0);
    XEvent nE;
    memset(&nE, 0, sizeof(nE));
    nE.xselection.type = SelectionNotify;
    nE.xselection.requestor = rqE;
    nE.xselection.selection = clipboard;
    nE.xselection.target = utf8;
    nE.xselection.property = propE;
    nE.xselection.time = CurrentTime;
    XSendEvent(display, rqE, False, 0, &nE);

    /* Drain the reply and its own SDL_CLIPBOARDUPDATE echo. The echo must be
     * recognized as ours and not revoke the owner we just set.
     */
    for (int i = 0; i < 8; i++)
        XPending(display);
    CHECK(!XCheckTypedEvent(display, SelectionClear, &flushE),
          "empty push echo must not expire its own owner");

    /* Ownership expiry: an external host clipboard change revokes any X owner
     * that still thinks it holds CLIPBOARD.
     */
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XEvent stray;
    while (XCheckTypedEvent(display, SelectionRequest, &stray)) {
    }

    /* Drain any SelectionClear left over from earlier owner transitions so the
     * one asserted below is unambiguously from the expiry.
     */
    while (XCheckTypedEvent(display, SelectionClear, &stray)) {
    }
    SDL_SetClipboardText("host-app-external-copy");
    clipboardHandleExternalUpdate(display);
    XEvent clr;
    CHECK(XCheckTypedEvent(display, SelectionClear, &clr),
          "external clipboard change did not revoke the X owner");
    CHECK(clr.xselectionclear.window == window,
          "expiry SelectionClear went to the wrong window");

    XDestroyWindow(display, owner1);
    XDestroyWindow(display, owner2);
    XDestroyWindow(display, window);
    return 1;
}

static int test_xrm(Display *display)
{
    XrmInitialize();
    const char *src =
        "App.window.title: Hello\n"
        "App*background:  white\n"
        "! a comment line\n"
        "App.window.color: red\n";
    XrmDatabase db = XrmGetStringDatabase(src);
    CHECK(db != NULL, "XrmGetStringDatabase returned NULL");

    XrmValue value = {.size = 0, .addr = NULL};
    char *type = NULL;
    CHECK(XrmGetResource(db, "App.window.title", "Application.Window.Title",
                         &type, &value),
          "XrmGetResource missed exact match");
    CHECK(value.addr != NULL && !strcmp((char *) value.addr, "Hello"),
          "XrmGetResource returned wrong value");

    char longName[301];
    memset(longName, 'a', sizeof(longName) - 1);
    longName[sizeof(longName) - 1] = '\0';
    char longSpec[sizeof("App.") + sizeof(longName) + sizeof(": QLong")];
    snprintf(longSpec, sizeof(longSpec), "App.%s: QLong", longName);
    XrmPutLineResource(&db, longSpec);
    XrmName qLongNames[] = {
        XrmStringToQuark("App"),
        XrmStringToQuark(longName),
        NULLQUARK,
    };
    XrmClass qLongClasses[] = {
        XrmStringToQuark("Application"),
        XrmStringToQuark("LongName"),
        NULLQUARK,
    };
    XrmRepresentation qLongType = 0;
    XrmValue qLongValue = {.size = 0, .addr = NULL};
    CHECK(
        XrmQGetResource(db, qLongNames, qLongClasses, &qLongType, &qLongValue),
        "XrmQGetResource missed long quark resource path");
    CHECK(qLongValue.addr != NULL && !strcmp((char *) qLongValue.addr, "QLong"),
          "XrmQGetResource returned wrong value for long path");

    XrmName deepNames[66];
    XrmClass deepClasses[66];
    for (size_t i = 0; i < ARRAY_LENGTH(deepNames) - 1; i++) {
        deepNames[i] = XrmStringToQuark("deepName");
        deepClasses[i] = XrmStringToQuark("DeepClass");
    }
    deepNames[ARRAY_LENGTH(deepNames) - 1] = NULLQUARK;
    deepClasses[ARRAY_LENGTH(deepClasses) - 1] = NULLQUARK;

    /* The prefix-encoding bridge needs 3 + 2 * n slots (db + count + name
     * quarks + class quarks + NULL terminator). A list_length too small for
     * that layout must return False so libXt's _XtDisplayInitialize doubling
     * loop can enlarge the buffer and retry; an adequate buffer encodes the
     * prefix and returns True. Verify both branches so neither alloca- smashes
     * the stack (always-False regression) nor lies about contents (always-True
     * regression).
     */
    XrmHashTable tinySearch[1];
    CHECK(!XrmQGetSearchList(db, deepNames, deepClasses, tinySearch, 1),
          "XrmQGetSearchList should signal buffer-too-small with False");
    XrmHashTable deepSearch[200];
    CHECK(XrmQGetSearchList(db, deepNames, deepClasses, deepSearch, 200),
          "XrmQGetSearchList should encode 65-component prefix in 200 slots");
    CHECK(!XrmQGetSearchResource(deepSearch, XrmStringToQuark("leaf"),
                                 XrmStringToQuark("Leaf"), &qLongType,
                                 &qLongValue),
          "deep no-match search list should not resolve resources");
    XrmDatabase deepDb = NULL;
    XrmPutStringResource(&deepDb, "*labelString", "deep label");
    XrmHashTable deepLabelSearch[200];
    CHECK(
        XrmQGetSearchList(deepDb, deepNames, deepClasses, deepLabelSearch, 200),
        "XrmQGetSearchList should encode deep label prefix");
    CHECK(XrmQGetSearchResource(
              deepLabelSearch, XrmStringToQuark("labelString"),
              XrmStringToQuark("LabelString"), &qLongType, &qLongValue),
          "deep search list missed loose label resource");
    CHECK(!strcmp((char *) qLongValue.addr, "deep label"),
          "deep loose label resource returned wrong value");
    XrmDestroyDatabase(deepDb);

    /* Loose binding via '*'. */
    value.addr = NULL;
    CHECK(XrmGetResource(db, "App.window.background", "App.Window.Background",
                         &type, &value),
          "XrmGetResource did not match through loose '*' binding");
    CHECK(!strcmp((char *) value.addr, "white"),
          "XrmGetResource through '*' returned wrong value");

    XrmPutStringResource(&db, "App.window.?.font", "question-font");
    value.addr = NULL;
    CHECK(XrmGetResource(db, "App.window.label.font",
                         "Application.Window.Label.Font", &type, &value),
          "XrmGetResource did not match '?' component");
    CHECK(!strcmp((char *) value.addr, "question-font"),
          "XrmGetResource '?' component returned wrong value");
    XrmName qQuestionNames[] = {
        XrmStringToQuark("App"),
        XrmStringToQuark("window"),
        XrmStringToQuark("button"),
        XrmStringToQuark("font"),
        NULLQUARK,
    };
    XrmClass qQuestionClasses[] = {
        XrmStringToQuark("Application"),
        XrmStringToQuark("Window"),
        XrmStringToQuark("Button"),
        XrmStringToQuark("Font"),
        NULLQUARK,
    };
    qLongValue.addr = NULL;
    CHECK(XrmQGetResource(db, qQuestionNames, qQuestionClasses, &qLongType,
                          &qLongValue),
          "XrmQGetResource did not match '?' component");
    CHECK(!strcmp((char *) qLongValue.addr, "question-font"),
          "XrmQGetResource '?' component returned wrong value");

    XrmDatabase questionPrec = NULL;
    XrmPutStringResource(&questionPrec, "A.B.foo", "exact");
    XrmPutStringResource(&questionPrec, "?.B.foo", "wildcard");
    value.addr = NULL;
    CHECK(XrmGetResource(questionPrec, "A.B.foo", "A.B.Foo", &type, &value),
          "XrmGetResource exact-vs-'?' lookup failed");
    CHECK(!strcmp((char *) value.addr, "exact"),
          "'?' component should not outrank exact name component");
    XrmDestroyDatabase(questionPrec);

    questionPrec = NULL;
    XrmPutStringResource(&questionPrec, "A.B.foo", "class");
    XrmPutStringResource(&questionPrec, "?.B.foo", "wildcard");
    value.addr = NULL;
    CHECK(XrmGetResource(questionPrec, "Other.B.foo", "A.B.Foo", &type, &value),
          "XrmGetResource class-vs-'?' lookup failed");
    CHECK(!strcmp((char *) value.addr, "class"),
          "'?' component should not outrank exact class component");
    XrmDestroyDatabase(questionPrec);

    /* Specificity: a later, tighter rule must beat an earlier loose one. */
    XrmDatabase prec = NULL;
    XrmPutStringResource(&prec, "App*background", "white");
    XrmPutStringResource(&prec, "App.window.background", "red");
    XrmValue precVal = {.size = 0, .addr = NULL};
    char *precType = NULL;
    CHECK(XrmGetResource(prec, "App.window.background",
                         "Application.Window.Background", &precType, &precVal),
          "specificity lookup failed");
    CHECK(!strcmp((char *) precVal.addr, "red"),
          "tight rule should beat earlier loose rule");
    XrmDestroyDatabase(prec);

    /* XrmParseCommand handles SepArg / StickyArg / IsArg. */
    XrmDatabase parsed = NULL;
    static XrmOptionDescRec opts[] = {
        {.option = "-geometry",
         .specifier = ".geometry",
         .argKind = XrmoptionSepArg,
         .value = NULL},
        {.option = "-fg",
         .specifier = "*foreground",
         .argKind = XrmoptionSepArg,
         .value = NULL},
    };
    char *argv[] = {(char *) "demo", (char *) "-fg", (char *) "yellow",
                    (char *) "extra", NULL};
    int argc = 4;
    XrmParseCommand(&parsed, opts, sizeof(opts) / sizeof(opts[0]), "MyApp",
                    &argc, argv);
    CHECK(parsed != NULL, "XrmParseCommand did not populate database");
    CHECK(argc == 2 && !strcmp(argv[0], "demo") && !strcmp(argv[1], "extra"),
          "XrmParseCommand left wrong argv");
    XrmValue parsedValue = {.size = 0, .addr = NULL};
    char *parsedType = NULL;
    CHECK(XrmGetResource(parsed, "MyApp.foreground", "MyApp.Foreground",
                         &parsedType, &parsedValue),
          "XrmParseCommand did not store -fg");
    CHECK(!strcmp((char *) parsedValue.addr, "yellow"),
          "-fg parsed to wrong value");
    XrmDestroyDatabase(parsed);

    /* XrmGetDatabase / XrmSetDatabase round-trip through display->db. */
    XrmDatabase mine = NULL;
    XrmPutStringResource(&mine, "App.color", "blue");
    CHECK(XrmGetDatabase(display) == NULL,
          "fresh display should report NULL Xrm database");
    XrmSetDatabase(display, mine);
    CHECK(XrmGetDatabase(display) == mine,
          "XrmSetDatabase did not stick on display");
    XrmSetDatabase(display, NULL);
    XrmDestroyDatabase(mine);

    /* Motif-style cascade: '*XmLabel.fontList' must match the widget path
     * 'top.frame.row.col.button.label.fontList' / class
     * 'Top.Frame.Row.Col.Button.XmLabel.FontList'. The leading loose binding
     * skips the four ancestor segments and pins on the 'XmLabel' class quark;
     * the trailing tight binding hits 'fontList' as the leaf. Regression for
     * the bindingQuarkListToPattern bug that dropped the leading '*' from
     * loosely-bound patterns built through XrmQPutStringResource.
     */
    {
        XrmDatabase motifDb = NULL;
        XrmBinding bindings[2] = {XrmBindLoosely, XrmBindTightly};
        XrmQuark quarks[3] = {
            XrmStringToQuark("XmLabel"),
            XrmStringToQuark("fontList"),
            NULLQUARK,
        };
        XrmQPutStringResource(&motifDb, bindings, quarks,
                              "-*-helvetica-medium-r-*-12-*");
        XrmValue mv = {.size = 0, .addr = NULL};
        char *mt = NULL;
        CHECK(XrmGetResource(motifDb, "top.frame.row.col.button.label.fontList",
                             "Top.Frame.Row.Col.Button.XmLabel.FontList", &mt,
                             &mv),
              "Motif *XmLabel.fontList cascade missed");
        CHECK(mv.addr != NULL &&
                  !strcmp((char *) mv.addr, "-*-helvetica-medium-r-*-12-*"),
              "Motif fontList resource returned wrong value");
        XrmDestroyDatabase(motifDb);
    }

    /* Backslash continuation in resource source: '*XmLabel.fontList' lines in
     * Motif app-defaults routinely split across multiple physical lines with
     * trailing '\'. The parser must join them before looking for the ':'.
     */
    {
        const char *multiline =
            "*App.fontList:\\\n"
            "    -*-helvetica-medium-r-normal--12-*-*-*-p-*-iso8859-1\n"
            "*App.foreground: black\n";
        XrmDatabase mlDb = XrmGetStringDatabase(multiline);
        CHECK(mlDb != NULL, "multiline XrmGetStringDatabase returned NULL");
        XrmValue mlv = {.size = 0, .addr = NULL};
        char *mlt = NULL;
        CHECK(XrmGetResource(mlDb, "App.fontList", "App.FontList", &mlt, &mlv),
              "backslash-continued resource missed lookup");
        CHECK(
            mlv.addr != NULL && strstr((char *) mlv.addr, "iso8859-1") != NULL,
            "backslash-continued value missing tail");
        XrmDestroyDatabase(mlDb);
    }

    /* Class-vs-name specificity: a class match scores lower than a name match
     * at the same path depth.
     */
    {
        XrmDatabase cn = NULL;
        XrmPutStringResource(&cn, "*Label.color", "byClass");
        XrmPutStringResource(&cn, "*label.color", "byName");
        XrmValue cv = {.size = 0, .addr = NULL};
        char *ct = NULL;
        CHECK(
            XrmGetResource(cn, "app.label.color", "App.Label.Color", &ct, &cv),
            "class-vs-name lookup missed");
        CHECK(!strcmp((char *) cv.addr, "byName"),
              "name match should beat class match at same depth");
        XrmDestroyDatabase(cn);
    }

    XrmDestroyDatabase(db);
    return 1;
}

/* Composing over content the client has already drawn must leave that content
 * intact. The internal preedit renderer used to paint the client's own drawable
 * and erase it with a plain fill, so the text under the preedit was destroyed
 * with no Expose behind it: XNEdit showed a blank strip at the caret for the
 * rest of the session, and while composing, the client's repaints and the
 * preedit fought over the same pixels. Compose and commit over a known colour,
 * repainting on Expose the way a real client does, and require the colour back.
 */
static int test_preedit_preserves_client_content(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 240, 60, 0, 0, 0);
    CHECK(win != None, "preedit-content: window creation failed");
    XSelectInput(display, win, ExposureMask | SubstructureNotifyMask);
    CHECK(XMapWindow(display, win), "preedit-content: map failed");

    GC gc = XCreateGC(display, win, 0, NULL);
    CHECK(gc != NULL, "preedit-content: GC creation failed");
    const unsigned long clientColor = 0xff0000ff;
    XSetForeground(display, gc, clientColor);
    XFillRectangle(display, win, gc, 0, 0, 240, 60);

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "preedit-content: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "preedit-content: XCreateIC failed");
    XSetICFocus(ic);

    XEvent ev;
    while (XCheckWindowEvent(display, win, ExposureMask, &ev)) {
    }

    SDL_Event compose;
    SDL_zero(compose);
    compose.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(compose, "ni");
    XEvent ignored;
    CHECK(convertEvent(display, &compose, &ignored, True) == -1,
          "preedit-content: compose produced a committed X event");

    /* Reading the client drawable is the right way to observe the preedit even
     * though it now lives in a child window: a child renders into its parent's
     * backing here, so XGetImage on the parent returns the composited result.
     * Verified directly, the same region reads back as the preedit's own
     * background (0xffffffff) mid-compose rather than the client colour below.
     * If children ever gain separate backing this assertion goes quiet rather
     * than failing, so it would have to move to the preedit drawable.
     */
    CHECK(!areaIsUniform(display, win, 2, 2, 40, 18),
          "preedit-content: preedit was not visibly drawn");

    /* Commit clears the preedit. The client must be told to repaint what it
     * covered, and repainting must restore its own pixels.
     */
    SDL_Event commit;
    set_text_input_event(&commit, "\xe4\xbd\xa0");
    convertEvent(display, &commit, &ignored, True);

    int exposes = 0;
    while (XCheckWindowEvent(display, win, ExposureMask, &ev)) {
        exposes++;
        XFillRectangle(display, win, gc, ev.xexpose.x, ev.xexpose.y,
                       (unsigned int) ev.xexpose.width,
                       (unsigned int) ev.xexpose.height);
    }
    CHECK(exposes > 0,
          "preedit-content: clearing the preedit asked for no repaint");

    XImage *img = XGetImage(display, win, 2, 2, 40, 18, AllPlanes, ZPixmap);
    CHECK(img, "preedit-content: XGetImage failed");

    /* RGB only: the alpha byte is not guaranteed to survive the render and
     * readback round trip on a depth-24 visual or a backend that drops it, and
     * the question here is whether the client's content came back, not how the
     * top byte was encoded. Matches every other colour readback in this file.
     */
    Bool restored =
        (XGetPixel(img, 20, 9) & 0x00ffffff) == (clientColor & 0x00ffffff);
    XDestroyImage(img);
    CHECK(restored,
          "preedit-content: client content under the preedit was destroyed");

    /* The preedit lives in a library-owned child mapped over the caret. It is
     * hidden from XQueryTree and generates no CreateNotify, so the pointer must
     * not see it either: winning the hit test would hand the client crossing
     * events and an xbutton.subwindow XID for a window it was never told
     * exists, and steal clicks from the widget underneath. Every pointer
     * descent funnels through getDirectChildContainingPoint.
     */
    SDL_Event composeAgain;
    SDL_zero(composeAgain);
    composeAgain.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(composeAgain, "ni");
    convertEvent(display, &composeAgain, &ignored, True);
    CHECK(!areaIsUniform(display, win, 2, 2, 40, 18),
          "preedit-content: second compose did not draw");
    CHECK(getDirectChildContainingPoint(win, 10, 10) == None,
          "preedit-content: preedit window captured the pointer hit test");

    /* Motif text widgets select SubstructureNotifyMask. The preedit window is
     * hidden from XQueryTree and issues no CreateNotify, so its structure
     * notifications have to be suppressed too: it remaps on every composition
     * keystroke, and a client cannot resolve the child those events name.
     */
    int strays = 0;
    while (XCheckWindowEvent(display, win, SubstructureNotifyMask, &ev)) {
        Window subject = ev.type == MapNotify     ? ev.xmap.window
                         : ev.type == UnmapNotify ? ev.xunmap.window
                                                  : ev.xconfigure.window;
        if (subject != win)
            strays++;
    }
    CHECK(strays == 0,
          "preedit-content: preedit leaked structure events to the client");

    XFreeGC(display, gc);
    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    return 1;
}

/* Every event a client sees must carry its own serial. Xt calls XPending before
 * each XNextEvent, so the queue is drained and converted in
 * drainSdlEventsToPutBack and XNextEvent then pops an already-converted event
 * without reaching its own bump; leaving that path unbumped gave every event
 * serial 1 for the whole session.
 *
 * IM commits are where that bites. Clients dedupe key events on the triple
 * (serial, keycode, time), and a commit's synthetic KeyPress always carries
 * keycode 0, so a constant serial leaves only the millisecond timestamp to tell
 * two commits apart. NEdit's text widget caches its IM lookup on exactly that
 * triple, so two commits in one millisecond would resolve to the same cached
 * text.
 */
static int test_event_serials_advance(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "serial: window creation failed");
    XSelectInput(display, win, KeyPressMask);
    CHECK(XMapWindow(display, win), "serial: map failed");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "serial: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "serial: XCreateIC failed");
    XSetICFocus(ic);
    XEvent drain;
    while (XPending(display))
        XNextEvent(display, &drain);

    /* Three commits with no delay between them, so they land in the same
     * millisecond and the timestamp cannot be the discriminator.
     */
    static const char *const commits[] = {"a", "b", "c"};
    unsigned long serials[3] = {0, 0, 0};
    int got = 0;
    for (size_t i = 0; i < ARRAY_LENGTH(commits); i++) {
        SDL_Event commit;
        set_text_input_event(&commit, commits[i]);
        SDL_PushEvent(&commit);
        for (int spin = 0; spin < 200 && got == (int) i; spin++) {
            while (XPending(display)) {
                XEvent ev;
                XNextEvent(display, &ev);
                if (ev.type == KeyPress && got < 3)
                    serials[got++] = ev.xkey.serial;
            }
            SDL_PumpEvents();
        }
    }
    CHECK(got == 3, "serial: not every IM commit produced a KeyPress");
    CHECK(serials[1] > serials[0] && serials[2] > serials[1],
          "serial: consecutive events reused a serial");

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    return 1;
}

static void test_sync_in_preedit_start(XIM context,
                                       XPointer client_data,
                                       XPointer call_data)
{
    (void) call_data;
    *(Bool *) client_data = True;
    XSync(XDisplayOfIM(XIMOfIC((XIC) context)), True);
}

static void test_sync_in_preedit_draw(XIM context,
                                      XPointer client_data,
                                      XPointer call_data)
{
    (void) call_data;
    static const char *const updates[] = {"ab", "abc"};
    int *draws = (int *) client_data;
    if ((*draws)++ >= (int) ARRAY_LENGTH(updates))
        return;
    SDL_Event next;
    SDL_zero(next);
    next.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(next, updates[*draws - 1]);
    SDL_PushEvent(&next);
    XSync(XDisplayOfIM(XIMOfIC((XIC) context)), True);
}

typedef struct {
    Display *display;
    SDL_atomic_t done;
} SyncDiscardWorker;

static void *sync_discard_off_thread(void *arg)
{
    SyncDiscardWorker *job = arg;
    XSync(job->display, True);
    SDL_AtomicSet(&job->done, 1);
    return NULL;
}

static int sync_discard_xcb_owns(Display *display)
{
    (void) display;
    return 1;
}

/* poll's result, so a check for quiet does not pass on an error. */
static int connection_readable(Display *display)
{
    struct pollfd wake = {ConnectionNumber(display), POLLIN, 0};
    return poll(&wake, 1, 0);
}

/* Whether an empty queue's connection goes quiet. The pump-wake timer of a real
 * video driver may make it readable now and then.
 */
static Bool connection_goes_quiet(Display *display)
{
    for (int i = 0; i < 2000; i++) {
        if (connection_readable(display) == 0)
            return True;
        if (XPending(display) != 0)
            return False;
        SDL_Delay(1);
    }
    return False;
}

typedef struct {
    SDL_atomic_t requested, pushed, failed, stop;
    Uint32 type;
} WakePusher;

static XC_EVENTFILTER_RET wake_accept_filter(void *userdata, SDL_Event *event)
{
    (void) userdata;
    (void) event;
    return 1;
}

static void *wake_pusher(void *data)
{
    WakePusher *pusher = data;
    int round = 0;
    while (!SDL_AtomicGet(&pusher->stop)) {
        if (SDL_AtomicGet(&pusher->requested) == round)
            continue;
        round++;
        SDL_Event event;
        SDL_zero(event);
        event.type = pusher->type;
        if (SDL_PushEvent(&event) != 1)
            SDL_AtomicSet(&pusher->failed, 1);
        SDL_AtomicSet(&pusher->pushed, round);
    }
    return NULL;
}

typedef struct {
    SDL_EventFilter callback;
    void *userdata;
    Uint32 type;
    SDL_atomic_t done;
} WakeFilter;

static void *wake_filter_reinstaller(void *data)
{
    WakeFilter *filter = data;
    for (int i = 0; i < 5000; i++) {
        SDL_Event event;
        SDL_zero(event);
        event.type = filter->type;
        SDL_PushEvent(&event);
        SDL_SetEventFilter(filter->callback, filter->userdata);
    }
    SDL_AtomicSet(&filter->done, 1);
    return NULL;
}

/* SDL3 runs a filter being installed over its queue with the queue locked, so
 * the library must not reach for that lock while holding its own. A failure
 * hangs.
 */
static int test_wake_filter_reinstall(Display *display)
{
    WakeFilter filter = {.type = SDL_RegisterEvents(1)};
    CHECK(filter.type != (Uint32) -1, "wake: no event type left");
    SDL_GetEventFilter(&filter.callback, &filter.userdata);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, wake_filter_reinstaller, &filter) == 0,
          "wake: could not start a thread");
    while (!SDL_AtomicGet(&filter.done))
        XPending(display);
    pthread_join(thread, NULL);
    XSync(display, True);
    CHECK(connection_goes_quiet(display),
          "wake: reinstalling the filter left the connection readable");
    return 1;
}

/* A flat ellipse at the protocol limit, less a slice too thin for any pixel. By
 * the X server's arithmetic each half fills both rows, the center pixel of the
 * first and all of the second, so with GXxor nothing stays. The server itself
 * overruns a buffer here (see probe-arc-large.c), so it cannot be asked.
 */
static int test_extreme_pie(Display *display)
{
    enum { SIDE = 12 };
    Pixmap pixmap =
        XCreatePixmap(display, DefaultRootWindow(display), SIDE, SIDE, 24);
    GC gc = XCreateGC(display, pixmap, 0, NULL);
    XSetArcMode(display, gc, ArcPieSlice);
    for (int twice = 0; twice < 2; twice++) {
        XSetFunction(display, gc, GXcopy);
        clear_drawable(display, pixmap, gc, 0, SIDE, SIDE);
        XSetForeground(display, gc, 0x123456);
        XSetFunction(display, gc, twice ? GXxor : GXcopy);
        XFillArc(display, pixmap, gc, -32767, 2, 65534, 2, 17 * 64, 359 * 64);
        XImage *image =
            XGetImage(display, pixmap, 0, 0, SIDE, SIDE, AllPlanes, ZPixmap);
        CHECK(image, "pie readback failed");
        for (int y = 0; y < SIDE; y++)
            for (int x = 0; x < SIDE; x++) {
                Bool inside = (y == 2 && x == 0) || y == 3;
                CHECK((XGetPixel(image, x, y) & 0xffffff) ==
                          (inside && !twice ? 0x123456ul : 0ul),
                      "an extreme pie slice has wrong pixels");
            }
        XDestroyImage(image);
    }
    XFreeGC(display, gc);
    XFreePixmap(display, pixmap);
    return 1;
}

/* The pixels of long strokes overlap far beyond what a cover holds apart, and
 * the cap style does not shorten a thin arc.
 */
static int test_long_strokes(Display *display)
{
    enum { W = 800, H = 600, POINTS = 12000 };
    Pixmap pixmap =
        XCreatePixmap(display, DefaultRootWindow(display), W, H, 24);
    GC gc = XCreateGC(display, pixmap, 0, NULL);
    XPoint *points = malloc(POINTS * sizeof(*points));
    CHECK(points, "polyline allocation failed");
    for (int i = 0; i < POINTS; i++)
        points[i] = (XPoint) {(short) (i % W), (short) (i % 2 ? H - 1 : 0)};
    for (int width = 0; width < 4; width += 3) {
        XSetForeground(display, gc, 0);
        XFillRectangle(display, pixmap, gc, 0, 0, W, H);
        XSetForeground(display, gc, 0xffffff);
        XSetLineAttributes(display, gc, (unsigned) width, LineSolid, CapButt,
                           JoinMiter);
        CHECK(XDrawLines(display, pixmap, gc, points, POINTS, CoordModeOrigin),
              "a long polyline failed");
        XImage *image =
            XGetImage(display, pixmap, 400, 300, 1, 1, AllPlanes, ZPixmap);
        CHECK((XGetPixel(image, 0, 0) & 0xffffff) == 0xffffff,
              "a long polyline left a gap");
        XDestroyImage(image);
    }
    free(points);
    int counts[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        XSetForeground(display, gc, 0);
        XFillRectangle(display, pixmap, gc, 0, 0, W, H);
        XSetForeground(display, gc, 0xffffff);
        XSetLineAttributes(display, gc, 0, LineSolid, i ? CapNotLast : CapButt,
                           JoinMiter);
        XDrawArc(display, pixmap, gc, 5, 5, 50, 40, 30 * 64, 200 * 64);
        XImage *image =
            XGetImage(display, pixmap, 0, 0, 60, 50, AllPlanes, ZPixmap);
        for (int y = 0; y < 50; y++)
            for (int x = 0; x < 60; x++)
                counts[i] += (XGetPixel(image, x, y) & 0xffffff) != 0;
        XDestroyImage(image);
    }
    CHECK(counts[0] > 50 && counts[0] == counts[1],
          "the cap style changed a thin arc");
    XFreeGC(display, gc);
    XFreePixmap(display, pixmap);
    return 1;
}

/* A clip may only hide pixels of a line, an arc or a string, never move them,
 * and where its rectangles overlap a raster operation still applies once.
 */
static int test_clip_keeps_pixels(Display *display)
{
    enum { W = 60, H = 40, SHAPES = 6 };
    Window root = DefaultRootWindow(display);
    Pixmap pixmap = XCreatePixmap(display, root, W, H, 24);
    Pixmap mask = XCreatePixmap(display, root, W, H, 1);
    GC bits = XCreateGC(display, mask, 0, NULL);
    XSetForeground(display, bits, 0);
    XFillRectangle(display, mask, bits, 0, 0, W, H);
    XSetForeground(display, bits, 1);
    for (int y = 0; y < H; y++)
        for (int x = y % 3; x < W; x += 3)
            XDrawPoint(display, mask, bits, x, y);
    XFreeGC(display, bits);
    GC gc = XCreateGC(display, pixmap, 0, NULL);
    Font font = XLoadFont(display, "9x15");
    XSetFont(display, gc, font);
    XSegment segments[] = {{0, 3, 59, 20}, {50, 0, 41, 39}, {59, 30, 2, 37}};
    XPoint points[] = {{1, 1}, {55, 9}, {4, 33}, {58, 38}};
    XRectangle overlapping[] = {{0, 0, 30, 30}, {10, 10, 40, 25}};
    for (int shape = 0; shape < SHAPES; shape++) {
        XImage *images[2];
        for (int clipped = 0; clipped < 2; clipped++) {
            XSetFunction(display, gc, GXcopy);
            XSetClipMask(display, gc, None);
            XSetForeground(display, gc, 0);
            XFillRectangle(display, pixmap, gc, 0, 0, W, H);
            XSetForeground(display, gc, 0xf0c0a0);
            if (shape == 5) {
                XSetFunction(display, gc, GXxor);
                if (clipped)
                    XSetClipRectangles(display, gc, 0, 0, overlapping, 2,
                                       Unsorted);
            } else if (clipped) {
                XSetClipMask(display, gc, mask);
            }
            XSetLineAttributes(display, gc, 0,
                               shape == 2 ? LineOnOffDash : LineSolid, CapButt,
                               JoinMiter);
            if (shape == 0)
                XDrawSegments(display, pixmap, gc, segments, 3);
            else if (shape < 3)
                XDrawLines(display, pixmap, gc, points, 4, CoordModeOrigin);
            else if (shape == 3)
                XDrawArc(display, pixmap, gc, 3, 2, 50, 33, 0, 300 * 64);
            else if (shape == 4)
                XDrawString(display, pixmap, gc, 2, 25, "Wxgj", 4);
            else
                XFillRectangle(display, pixmap, gc, 0, 0, W, H);
            images[clipped] =
                XGetImage(display, pixmap, 0, 0, W, H, AllPlanes, ZPixmap);
            CHECK(images[clipped], "clip readback failed");
        }
        int drawn = 0;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                Bool inside = shape == 5
                                  ? (x < 30 && y < 30) ||
                                        (x >= 10 && x < 50 && y >= 10 && y < 35)
                                  : x % 3 == y % 3;
                unsigned long want =
                    inside ? XGetPixel(images[0], x, y) & 0xffffff : 0;
                drawn += want != 0;
                CHECK((XGetPixel(images[1], x, y) & 0xffffff) == want,
                      "a clip changed the pixels it lets through");
            }
        CHECK(drawn > 20, "clipped drawing left nothing to compare");
        XDestroyImage(images[0]);
        XDestroyImage(images[1]);
    }
    XUnloadFont(display, font);
    XFreeGC(display, gc);
    XFreePixmap(display, mask);
    XFreePixmap(display, pixmap);
    return 1;
}

/* A bitmap clip mask counts as it was when set, moves with the clip origin, and
 * goes along with XCopyGC.
 */
static int test_clip_mask(Display *display)
{
    Window root = DefaultRootWindow(display);
    Window window = XCreateSimpleWindow(display, root, 0, 0, 20, 20, 0, 0, 0);
    XSetWindowBackground(display, window, 0x505050);
    XMapWindow(display, window);
    Pixmap mask = XCreatePixmap(display, root, 8, 8, 1);
    GC bits = XCreateGC(display, mask, 0, NULL);
    XSetForeground(display, bits, 0);
    XFillRectangle(display, mask, bits, 0, 0, 8, 8);
    XSetForeground(display, bits, 1);
    XFillRectangle(display, mask, bits, 2, 2, 4, 3);
    GC gc = XCreateGC(display, window, 0, NULL);
    CHECK(XSetClipMask(display, gc, mask), "clip mask: not accepted");
    GraphicContext *context = GET_GC(gc);
    CHECK(context->clipRectCount == 1 && context->clipRects[0].h == 3,
          "clip mask: equal rows were not merged");
    unsigned long next = NextRequest(display);
    XSetClipMask(display, gc, mask);
    CHECK(NextRequest(display) == next + 1,
          "clip mask: reading the bitmap counted as a request");
    XFillRectangle(display, mask, bits, 0, 0, 8, 8);
    XFreePixmap(display, mask);
    XSetClipOrigin(display, gc, 5, 0);
    GC copy = XCreateGC(display, window, 0, NULL);
    CHECK(XCopyGC(display, gc, GCClipMask | GCClipXOrigin, copy),
          "clip mask: XCopyGC failed");
    GC used[] = {gc, copy};
    for (int i = 0; i < 2; i++) {
        XClearWindow(display, window);
        XSetForeground(display, used[i], 0x202020);
        XFillRectangle(display, window, used[i], 0, 0, 20, 20);
        CHECK((pixel_at(display, window, 7, 2) & 0xffffff) == 0x202020 &&
                  (pixel_at(display, window, 10, 4) & 0xffffff) == 0x202020,
              "clip mask: nothing drawn inside the mask");
        CHECK((pixel_at(display, window, 6, 2) & 0xffffff) == 0x505050 &&
                  (pixel_at(display, window, 7, 5) & 0xffffff) == 0x505050,
              "clip mask: drew outside the mask");
    }
    char dash = 7;
    XSetDashes(display, gc, 0, &dash, 1);
    XCopyGC(display, gc, GCClipMask, copy);
    CHECK(GET_GC(copy)->dashes[0] == 4, "clip mask: XCopyGC took the dashes");

    /* A copy that fails leaves the old clip along with its old origin. */
    GC failing = XCreateGC(display, window, 0, NULL);
    GET_GC(failing)->font = (Font) ~0UL;
    XRectangle other = {0, 0, 1, 1};
    XSetClipRectangles(display, failing, 9, 9, &other, 1, Unsorted);
    XErrorHandler oldHandler = XSetErrorHandler(ignored_error);
    int copied =
        XCopyGC(display, failing,
                GCFont | GCClipMask | GCClipXOrigin | GCClipYOrigin, copy);
    XSetErrorHandler(oldHandler);
    GET_GC(failing)->font = None;
    XFreeGC(display, failing);
    CHECK(!copied && GET_GC(copy)->clipRects[0].w == 4 &&
              GET_GC(copy)->clipOriginX == 5,
          "clip mask: a failed XCopyGC changed the clip");

    /* A copy from outside its source paints and reports only inside the clip.
     */
    Pixmap source = XCreatePixmap(display, root, 4, 4, 24);
    XFillRectangle(display, window, copy, 0, 0, 20, 20);
    XSync(display, True);
    XCopyArea(display, source, window, copy, 50, 50, 20, 20, 0, 0);
    XEvent event;
    CHECK(XCheckTypedEvent(display, GraphicsExpose, &event) &&
              event.xgraphicsexpose.x == 7 && event.xgraphicsexpose.y == 2 &&
              event.xgraphicsexpose.width == 4 &&
              event.xgraphicsexpose.height == 3,
          "clip mask: the wrong missing area was reported");
    XFreePixmap(display, source);
    XFreeGC(display, bits);
    XFreeGC(display, copy);
    XFreeGC(display, gc);
    XDestroyWindow(display, window);
    return 1;
}

/* The software renderer can hold mask runs beyond signed 16-bit positions. */
static int test_wide_clip_mask(Display *display)
{
    if (strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0)
        return 1;

    enum { START = 32767, WIDTH = 33000 };
    Window root = DefaultRootWindow(display);
    Pixmap mask = XCreatePixmap(display, root, WIDTH, 1, 1);
    Pixmap target = XCreatePixmap(display, root, 6, 1, 1);
    CHECK(mask && target, "wide clip mask: could not allocate pixmaps");
    GC gc = XCreateGC(display, mask, 0, NULL);
    CHECK(gc, "wide clip mask: could not allocate GC");
    clear_drawable(display, mask, gc, 0, WIDTH, 1);
    clear_drawable(display, target, gc, 0, 6, 1);
    XSetForeground(display, gc, 1);
    XFillRectangle(display, mask, gc, START, 0, 4, 1);
    CHECK(XSetClipMask(display, gc, mask),
          "wide clip mask: could not set mask");
    XSetClipOrigin(display, gc, 1 - START, 0);
    XFillRectangle(display, target, gc, 0, 0, 6, 1);
    for (int x = 0; x < 6; x++)
        CHECK(pixel_at(display, target, x, 0) == (x >= 1 && x <= 4),
              "wide clip mask: incorrect pixel under translated mask");
    XFreeGC(display, gc);
    XFreePixmap(display, target);
    XFreePixmap(display, mask);
    return 1;
}

/* A copy moves only what its source shows; the rest of the destination gets the
 * window background and is reported.
 */
static int test_copy_source_region(Display *display)
{
    Window root = DefaultRootWindow(display);
    Window top = XCreateSimpleWindow(display, root, 0, 0, 60, 30, 0, 0, 0);
    Window from = XCreateSimpleWindow(display, top, 0, 0, 20, 20, 0, 0, 0);
    Window child =
        XCreateSimpleWindow(display, from, 5, 5, 5, 5, 0, 0, 0x202020);
    Window to =
        XCreateSimpleWindow(display, top, 30, 0, 20, 20, 0, 0, 0x505050);
    XMapWindow(display, top);
    XMapWindow(display, from);
    XMapWindow(display, child);
    XMapWindow(display, to);
    GC gc = XCreateGC(display, to, 0, NULL);
    for (int step = 0; step < 5; step++) {
        /* 0: covered; 1: child included; 2: no background; 3: unmapped; 4: a
         * hole in the source's shape in place of the child.
         */
        XSetForeground(display, gc, 0x101010);
        XFillRectangle(display, from, gc, 0, 0, 20, 20);
        XClearWindow(display, child);
        XSetForeground(display, gc, 0x404040);
        XFillRectangle(display, to, gc, 0, 0, 20, 20);
        XSetSubwindowMode(display, gc,
                          step == 1 ? IncludeInferiors : ClipByChildren);
        if (step == 2)
            XSetWindowBackgroundPixmap(display, to, None);
        if (step == 3) {
            XSetWindowBackground(display, to, 0x505050);
            XUnmapWindow(display, from);
        }
        if (step == 4) {
            XRectangle solid[] = {
                {0, 0, 20, 5}, {0, 5, 5, 5}, {10, 5, 10, 5}, {0, 10, 20, 10}};
            XMapWindow(display, from);
            XFillRectangle(display, to, gc, 0, 0, 20, 20);
            XUnmapWindow(display, child);
            XSetForeground(display, gc, 0x101010);
            XFillRectangle(display, from, gc, 0, 0, 20, 20);
            XShapeCombineRectangles(display, from, ShapeBounding, 0, 0, solid,
                                    4, ShapeSet, Unsorted);
        }
        XSync(display, True);
        CHECK(XCopyArea(display, from, to, gc, 0, 0, 20, 20, 0, 0),
              "copy source: copy failed");
        static const unsigned long covered[] = {0x505050, 0x202020, 0x404040,
                                                0x505050, 0x505050};
        CHECK((pixel_at(display, to, 7, 7) & 0xffffff) == covered[step],
              "copy source: wrong pixel where a child covers the source");
        CHECK((pixel_at(display, to, 1, 1) & 0xffffff) ==
                  (step == 3 ? 0x505050ul : 0x101010ul),
              "copy source: wrong pixel where the source is clear");
        XEvent event;
        if (step == 1) {
            CHECK(XCheckTypedEvent(display, NoExpose, &event),
                  "copy source: a whole copy reported a missing area");
            continue;
        }
        CHECK(XCheckTypedEvent(display, GraphicsExpose, &event),
              "copy source: the missing area was not reported");
        int size = step == 3 ? 20 : 5;
        CHECK(event.xgraphicsexpose.x == (step == 3 ? 0 : 5) &&
                  event.xgraphicsexpose.width == size &&
                  event.xgraphicsexpose.height == size &&
                  event.xgraphicsexpose.count == 0,
              "copy source: the wrong area was reported");
    }

    /* A destination that shows nothing misses nothing: first an unmapped one,
     * then one that its grandparent clips away.
     */
    Window outside = XCreateSimpleWindow(display, top, 80, 0, 15, 15, 0, 0, 0);
    Window hidden =
        XCreateSimpleWindow(display, outside, -5, -5, 20, 20, 0, 0, 0);
    XMapWindow(display, hidden);
    XMapWindow(display, outside);
    XUnmapWindow(display, to);
    Window unseen[] = {to, hidden};
    for (int i = 0; i < 2; i++) {
        XEvent event;
        XSync(display, True);
        CHECK(XCopyArea(display, from, unseen[i], gc, -10, 0, 20, 20, 0, 0),
              "copy source: copy to an unseen window failed");
        CHECK(!XCheckTypedEvent(display, GraphicsExpose, &event),
              "copy source: an unseen window reported a missing area");
        CHECK(XCheckTypedEvent(display, NoExpose, &event),
              "copy source: a copy to an unseen window reported nothing");
    }

    /* The host hiding a top-level keeps its pixels, and showing it sends no
     * Expose, so a scroll in between must still happen.
     */
    XShapeCombineMask(display, from, ShapeBounding, 0, 0, None, ShapeSet);
    XSetForeground(display, gc, 0x101010);
    XFillRectangle(display, from, gc, 0, 0, 20, 10);
    XSetForeground(display, gc, 0x404040);
    XFillRectangle(display, from, gc, 0, 10, 20, 10);
    XSync(display, True);
    SDL_Event host;
    SDL_zero(host);
    XC_INIT_WINDOW_EVENT(&host);
    host.window.windowID = SDL_GetWindowID(GET_WINDOW_STRUCT(top)->sdlWindow);
    XEvent converted;
    XC_SET_WINDOW_SUBEVENT(&host, SDL_WINDOWEVENT_HIDDEN);
    CHECK(convertEvent(display, &host, &converted, True) == 0,
          "copy source: the host could not hide the window");
    XCopyArea(display, from, from, gc, 0, 10, 20, 10, 0, 0);
    XC_SET_WINDOW_SUBEVENT(&host, SDL_WINDOWEVENT_SHOWN);
    CHECK(convertEvent(display, &host, &converted, True) == 0,
          "copy source: the host could not show the window");
    CHECK((pixel_at(display, from, 1, 1) & 0xffffff) == 0x404040,
          "copy source: a scroll in a hidden window was lost");
    XFreeGC(display, gc);
    XDestroyWindow(display, top);
    return 1;
}

/* A queued event keeps the connection readable even when another thread pushes
 * it while this one rewrites the wake pipes, and nothing stays readable once
 * the queue is empty.
 */
static int test_wake_pipe(Display *display)
{
    enum { ROUNDS = 20000, MANY = 6000 };
    XSync(display, True);
    WakePusher pusher = {.type = SDL_RegisterEvents(1)};
    CHECK(pusher.type != (Uint32) -1, "wake: no event type left");
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, wake_pusher, &pusher) == 0,
          "wake: could not start a thread");
    int lost = 0;
    for (int round = 1; round <= ROUNDS; round++) {
        SDL_AtomicSet(&pusher.requested, round);
        while (SDL_AtomicGet(&pusher.pushed) != round)
            wakeEventPipeForExternalEvent(display);
        lost += connection_readable(display) != 1;
        SDL_FlushEvent(pusher.type);
    }
    SDL_AtomicSet(&pusher.stop, 1);
    pthread_join(thread, NULL);
    CHECK(!SDL_AtomicGet(&pusher.failed), "wake: a push failed");
    CHECK(lost == 0, "wake: a queued event left the connection quiet");

    CHECK(connection_goes_quiet(display),
          "wake: an empty queue left the connection readable");

    /* More events than a pipe holds bytes, put back and then in SDL's queue. */
#ifdef F_SETPIPE_SZ
    fcntl(ConnectionNumber(display), F_SETPIPE_SZ, 4096);
#endif
    XEvent message = make_event(ClientMessage, DefaultRootWindow(display));
    message.xclient.display = display;
    XEvent event = message;
    for (int i = 0; i < MANY; i++)
        XPutBackEvent(display, &event);
    int quiet = 0;
    for (int i = 0; i < MANY; i++) {
        quiet += connection_readable(display) != 1;
        XNextEvent(display, &event);
    }
    CHECK(quiet == 0, "wake: many events lost wakeups");
    CHECK(connection_goes_quiet(display),
          "wake: a drained connection stayed readable");
    SDL_Event unconverted;
    SDL_zero(unconverted);
    unconverted.type = pusher.type;
    for (int i = 0; i < MANY; i++)
        CHECK(SDL_PushEvent(&unconverted) == 1, "wake: a push failed");
    CHECK(connection_readable(display) == 1, "wake: pushes were not signaled");
    CHECK(XPending(display) == 0, "wake: an SDL event became an X event");
    CHECK(connection_goes_quiet(display),
          "wake: discarded events left the connection readable");

    /* An event posted past a client's filter still counts once the put-back
     * event ahead of it is gone.
     */
    SDL_EventFilter filter = NULL;
    void *userdata = NULL;
    SDL_GetEventFilter(&filter, &userdata);
    XEvent *posted = malloc(sizeof(*posted));
    CHECK(posted != NULL, "wake: out of memory");
    *posted = message;
    SDL_SetEventFilter(wake_accept_filter, NULL);
    XPutBackEvent(display, &event);
    Bool enqueued = enqueueEvent(display, DefaultRootWindow(display), posted);
    XNextEvent(display, &event);
    int readable = connection_readable(display);
    int pending = XPending(display);
    XSync(display, True);
    SDL_SetEventFilter(filter, userdata);
    if (!enqueued)
        free(posted);
    CHECK(enqueued, "wake: could not post an event");
    CHECK(pending == 1, "wake: the posted event was lost");
    CHECK(readable == 1, "wake: an uncounted post left the connection quiet");
    return 1;
}

static int test_sync_discard(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "sync: window creation failed");
    XSelectInput(display, win, KeyPressMask | ExposureMask);
    CHECK(XMapWindow(display, win), "sync: map failed");
    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "sync: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "sync: XCreateIC failed");
    XSetICFocus(ic);
    XSync(display, True);

    XEvent message = make_event(ClientMessage, win);
    message.xclient.format = 32;

    /* One event in each place: already converted, and still in SDL's queue or
     * the wrapper's text queue.
     */
    XPutBackEvent(display, &message);
    CHECK(XSendEvent(display, win, False, NoEventMask, &message),
          "sync: XSendEvent failed");
    XClearArea(display, win, 0, 0, 0, 0, True);
    SDL_Event commit;
    set_text_input_event(&commit, "stale");
    CHECK(SDL_PushEvent(&commit) > 0, "sync: could not queue text");

    XSync(display, False);
    CHECK(XPending(display) >= 4, "sync: XSync without discard lost events");
    XSync(display, True);
    CHECK(XEventsQueued(display, QueuedAlready) == 0,
          "sync: XSync discard left converted events");
    CHECK(XPending(display) == 0, "sync: XSync discard left queued events");
    CHECK(connection_readable(display) == 0,
          "sync: XSync discard left the pipe readable");

    CHECK(XSendEvent(display, win, False, NoEventMask, &message),
          "sync: XSendEvent after discard failed");
    XEvent next;
    CHECK(XCheckTypedEvent(display, ClientMessage, &next),
          "sync: no delivery after discard");

    /* A worker's discard runs on the event thread, at its next drain. */
    CHECK(XSendEvent(display, win, False, NoEventMask, &message),
          "sync: XSendEvent before worker sync failed");
    SyncDiscardWorker job = {display, {0}};
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, sync_discard_off_thread, &job),
          "sync: could not start worker");
    while (!SDL_AtomicGet(&job.done)) {
        XPending(display);
        SDL_Delay(1);
    }
    pthread_join(worker, NULL);
    CHECK(!XCheckTypedEvent(display, ClientMessage, &next),
          "sync: discard from a worker left the event queued");

    /* Discarding a put-back copy leaves the text the original still names. */
    set_text_input_event(&commit, "kept");
    CHECK(SDL_PushEvent(&commit) > 0, "sync: could not queue kept text");
    CHECK(XCheckTypedEvent(display, KeyPress, &next), "sync: no commit event");
    XPutBackEvent(display, &next);
    XSync(display, True);
    char text[16];
    Status status;
    int length =
        XmbLookupString(ic, &next.xkey, text, sizeof(text), NULL, &status);
    CHECK(length == 4 && !memcmp(text, "kept", 4),
          "sync: discarding a put-back copy released the original's text");

    /* A callback that syncs while its batch is being converted also drops the
     * events behind it in that batch.
     */
    Bool synced = False;
    XIMCallback startCb = {(XPointer) &synced, test_sync_in_preedit_start};
    XVaNestedList attributes =
        XVaCreateNestedList(0, XNPreeditStartCallback, &startCb, NULL);
    CHECK(attributes, "sync: no preedit attributes");
    XIC composing =
        XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                  XNClientWindow, win, XNFocusWindow, win, XNPreeditAttributes,
                  attributes, NULL);
    XFree(attributes);
    CHECK(composing, "sync: preedit XCreateIC failed");
    XSetICFocus(composing);
    XSync(display, True);
    SDL_Event editing;
    SDL_zero(editing);
    editing.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(editing, "x");
    set_text_input_event(&commit, "behind");
    CHECK(SDL_PushEvent(&editing) > 0 && SDL_PushEvent(&commit) > 0,
          "sync: could not queue preedit and text");
    XPending(display);
    CHECK(synced, "sync: preedit start callback did not run");
    CHECK(!XCheckTypedEvent(display, KeyPress, &next),
          "sync: discard from a callback left the rest of the batch");
    CHECK(!XmbResetIC(composing),
          "sync: preedit outlived the commit discarded from its callback");
    XDestroyIC(composing);

    /* The commit being converted when its own callback syncs goes too. */
    synced = False;
    XIMCallback doneCb = {(XPointer) &synced, test_sync_in_preedit_start};
    attributes = XVaCreateNestedList(0, XNPreeditDoneCallback, &doneCb, NULL);
    CHECK(attributes, "sync: no preedit-done attributes");
    composing =
        XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                  XNClientWindow, win, XNFocusWindow, win, XNPreeditAttributes,
                  attributes, NULL);
    XFree(attributes);
    CHECK(composing, "sync: preedit-done XCreateIC failed");
    XSetICFocus(composing);
    XSync(display, True);
    set_text_input_event(&commit, "own");
    CHECK(SDL_PushEvent(&editing) > 0 && SDL_PushEvent(&commit) > 0,
          "sync: could not queue preedit and its commit");
    XPending(display);
    CHECK(synced, "sync: preedit done callback did not run");
    CHECK(!XCheckTypedEvent(display, KeyPress, &next),
          "sync: the commit that synced was delivered");
    XDestroyIC(composing);

    /* An update raised while applying a deferred one is not lost either. */
    int draws = 0;
    XIMCallback drawCb = {(XPointer) &draws, test_sync_in_preedit_draw};
    attributes = XVaCreateNestedList(0, XNPreeditDrawCallback, &drawCb, NULL);
    CHECK(attributes, "sync: no preedit-draw attributes");
    composing =
        XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                  XNClientWindow, win, XNFocusWindow, win, XNPreeditAttributes,
                  attributes, NULL);
    XFree(attributes);
    CHECK(composing, "sync: preedit-draw XCreateIC failed");
    XSetICFocus(composing);
    XSync(display, True);
    CHECK(SDL_PushEvent(&editing) > 0, "sync: could not queue first update");
    XPending(display);
    CHECK(draws == 3, "sync: a nested preedit update was dropped");
    XDestroyIC(composing);

    /* XCB's own queue access must not let XSync drop what XCB owns. */
    XPutBackEvent(display, &message);
    libx11CompatSetEventQueueOwnerHook(sync_discard_xcb_owns);
    libx11CompatBeginXcbEventAccess();
    XSync(display, True);
    libx11CompatEndXcbEventAccess();
    libx11CompatSetEventQueueOwnerHook(NULL);
    CHECK(XCheckTypedEvent(display, ClientMessage, &next),
          "sync: discard reached a queue XCB owns");

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    XSync(display, True);
    return 1;
}

static Bool take_message(Display *display, long tag)
{
    XEvent event;
    return XCheckTypedEvent(display, ClientMessage, &event) &&
           event.xclient.data.l[0] == tag && event.xany.display == display;
}

static Bool send_message(Display *from, Window to, long tag)
{
    XEvent message = make_event(ClientMessage, to);
    message.xclient.data.l[0] = tag;
    return XSendEvent(from, to, False, NoEventMask, &message) != 0;
}

typedef struct {
    Display *display;
    int queued;
} CountArgs;

static void *count_queued(void *data)
{
    CountArgs *args = data;
    args->queued = XEventsQueued(args->display, QueuedAlready);
    return NULL;
}

/* SDL has one event queue for every display, so each event has to find the one
 * it is for, whichever drains it.
 */
static int test_event_ownership(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "owner: window creation failed");
    XSync(display, True);

    /* Opening or closing another display loses nothing. */
    CHECK(send_message(display, win, 1), "owner: send failed");
    Display *other = XOpenDisplay(NULL);
    CHECK(other, "owner: second XOpenDisplay failed");
    CHECK(take_message(display, 1), "owner: opening a display lost an event");
    CHECK(send_message(display, win, 2), "owner: send failed");
    XCloseDisplay(other);
    CHECK(take_message(display, 2), "owner: closing a display lost an event");

    other = XOpenDisplay(NULL);
    CHECK(other, "owner: reopen failed");
    Window theirs = XCreateSimpleWindow(other, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(theirs != None, "owner: second window creation failed");
    XSync(other, True);
    XSync(display, True);

    /* Another display's drains keep it, and leave its own to it. */
    XEvent event;
    CHECK(send_message(display, win, 3), "owner: send failed");
    CHECK(!XCheckTypedEvent(other, ClientMessage, &event),
          "owner: the wrong display took an event");
    CHECK(connection_readable(display) == 1, "owner: owner was not woken");
    CHECK(connection_readable(other) == 0,
          "owner: an event woke a display it is not for");
    CHECK(take_message(display, 3), "owner: event lost to another drain");

    CHECK(send_message(display, win, 4) && send_message(display, theirs, 5),
          "owner: send failed");
    XNextEvent(other, &event);
    CHECK(event.type == ClientMessage && event.xclient.data.l[0] == 5 &&
              event.xany.display == other,
          "owner: XNextEvent returned another display's event");
    CHECK(take_message(display, 4), "owner: XNextEvent dropped an event");

    /* Discard and window teardown touch only what is theirs. */
    CHECK(send_message(display, win, 6) && send_message(display, theirs, 7),
          "owner: send failed");
    XSync(other, True);
    CHECK(take_message(display, 6), "owner: discard took another's event");
    CHECK(!take_message(other, 7), "owner: discard left its own event");
    CHECK(send_message(display, win, 8) && send_message(display, theirs, 9),
          "owner: send failed");
    XSync(display, True);
    CHECK(take_message(other, 9), "owner: discard took the other's event");
    CHECK(!take_message(display, 8), "owner: discard left an event behind");
    CHECK(send_message(display, win, 10), "owner: send failed");
    XDestroyWindow(other, theirs);
    CHECK(take_message(display, 10), "owner: teardown took another's event");

    /* The display that selects a window's events gets them. */
    XSelectInput(other, win, ExposureMask);
    XMapWindow(display, win);
    XSync(other, True);
    XSync(display, True);
    XClearArea(display, win, 0, 0, 0, 0, True);
    CHECK(!XCheckTypedEvent(display, Expose, &event) &&
              XCheckTypedEvent(other, Expose, &event) &&
              event.xany.display == other,
          "owner: Expose did not go to the selecting display");

    /* Counting without reading still leaves another's events out. */
    theirs = XCreateSimpleWindow(other, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(theirs != None, "owner: third window creation failed");
    XSync(other, True);
    XSync(display, True);
    CHECK(send_message(display, theirs, 12), "owner: send failed");
    CHECK(XEventsQueued(display, QueuedAlready) == 0,
          "owner: QueuedAlready counted another display's event");
    CHECK(take_message(other, 12), "owner: counting lost an event");
    CHECK(send_message(display, theirs, 14), "owner: send failed");
    CountArgs count = {display, -1};
    pthread_t counter;
    CHECK(pthread_create(&counter, NULL, count_queued, &count) == 0,
          "owner: thread creation failed");
    pthread_join(counter, NULL);
    CHECK(count.queued == 0, "owner: a worker counted another display's event");
    CHECK(take_message(other, 14), "owner: a worker's count lost an event");

    /* A closed display's events and claims go with it. */
    CHECK(send_message(display, theirs, 13), "owner: send failed");
    XCloseDisplay(other);
    CHECK(connection_readable(display) == 0,
          "owner: a closed display's event left the pipe readable");
    CHECK(XEventsQueued(display, QueuedAlready) == 0,
          "owner: a closed display's event is still counted");
    CHECK(!XCheckTypedEvent(display, ClientMessage, &event),
          "owner: a closed display's event was delivered to another");
    XClearArea(display, win, 0, 0, 0, 0, True);
    CHECK(XCheckTypedEvent(display, Expose, &event) &&
              event.xany.display == display,
          "owner: a closed display still claimed the window");
    XSelectInput(display, win, ExposureMask);
    XSync(display, True);
    CHECK(send_message(display, win, 11), "owner: send after close failed");
    CHECK(take_message(display, 11), "owner: no delivery after close");
    XDestroyWindow(display, win);
    XSync(display, True);
    return 1;
}

static void test_reset_in_preedit_start(XIM context,
                                        XPointer client_data,
                                        XPointer call_data)
{
    (void) call_data;
    *(char **) client_data = XmbResetIC((XIC) context);
}

static void test_destroy_ic_in_preedit_done(XIM context,
                                            XPointer client_data,
                                            XPointer call_data)
{
    (void) call_data;
    (*(int *) client_data)++;
    XDestroyIC((XIC) context);
}

/* A mapped window that holds the host keyboard focus. SDL3 runs text input on
 * that window, so a context focused with no such window has no text input to
 * commit from.
 */
static Window open_host_focus_window(Display *display)
{
    /* SDL's clock starts at 0 with the display, and an event of time 0 reads
     * as one without a timestamp.
     */
    while (XC_EVENT_TIME_MS(XC_NOW_EVENT_TS()) == 0)
        SDL_Delay(1);

    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    if (win == None || !XMapWindow(display, win))
        return None;
    SDL_Window *sdlWindow = GET_WINDOW_STRUCT(win)->sdlWindow;
    SDL_RaiseWindow(sdlWindow);
    if (SDL_GetKeyboardFocus() != sdlWindow)
        return None;
    return win;
}

static int test_im_reset(Display *display)
{
    Window focusWindow = open_host_focus_window(display);
    CHECK(focusWindow != None, "reset test could not take the host focus");
    CHECK(!XDisplayOfIM(NULL) && !XLocaleOfIM(NULL) && !XIMOfIC(NULL) &&
              !XmbResetIC(NULL) && !XwcResetIC(NULL) && !Xutf8ResetIC(NULL),
          "IM accessors or reset rejected null input");

    char *savedLocale = strdup(setlocale(LC_CTYPE, NULL));
    CHECK(savedLocale, "could not save LC_CTYPE");
    setlocale(LC_CTYPE, "C");
    XIM im = XOpenIM(display, NULL, NULL, NULL);
    const char *locale = setlocale(LC_CTYPE, "C.UTF-8");
    if (!locale)
        locale = setlocale(LC_CTYPE, "en_US.UTF-8");
    if (!locale)
        locale = setlocale(LC_CTYPE, NULL);
    XIM other = XOpenIM(display, NULL, NULL, NULL);
    Bool otherLocaleMatches =
        other && XLocaleOfIM(other) && !strcmp(XLocaleOfIM(other), locale);
    Bool localeRestored = setlocale(LC_CTYPE, savedLocale) != NULL;
    free(savedLocale);
    CHECK(localeRestored, "could not restore LC_CTYPE");
    CHECK(im && other && im != other && otherLocaleMatches &&
              XDisplayOfIM(im) == display && XDisplayOfIM(other) == display &&
              XLocaleOfIM(im) && !strcmp(XLocaleOfIM(im), "C"),
          "IM did not keep its opening locale and display");

    int done = 0;
    XIMCallback doneCb = {(XPointer) &done, test_preedit_start_done_callback};
    XVaNestedList attributes =
        XVaCreateNestedList(0, XNPreeditDoneCallback, &doneCb, NULL);
    CHECK(attributes, "could not allocate reset callback attributes");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                       XNPreeditAttributes, attributes, NULL);
    XIC otherIC = XCreateIC(other, XNInputStyle,
                            XIMPreeditNothing | XIMStatusNothing, NULL);
    XFree(attributes);
    CHECK(ic && otherIC && XIMOfIC(ic) == im && XIMOfIC(otherIC) == other,
          "IC did not keep its owning IM");
    XSetICFocus(ic);

    SDL_Event committed;
    set_text_input_event(&committed, "\xc3\xa9");
    XEvent event;
    CHECK(convertEvent(display, &committed, &event, True) == 0 &&
              event.type == KeyPress && event.xkey.keycode == 0,
          "reset test could not queue committed IM text");

    const char pending[] = "\xe4\xbd\xa0\xe5\xa5\xbd";
    SDL_Event editing;
    SDL_zero(editing);
    editing.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(editing, pending);
    XEvent ignored;
    CHECK(convertEvent(display, &editing, &ignored, True) == -1,
          "reset test could not set preedit");

    /* Keep both a converted commit and one still in SDL's queue across reset,
     * while discarding a stale composition update in the same queue.
     */
    XSync(display, True);
    CHECK(SDL_PushEvent(&editing) > 0, "could not queue stale preedit");
    set_text_input_event(&committed, "\xc3\xb1");
    CHECK(SDL_PushEvent(&committed) > 0, "could not queue text before reset");
    CHECK(!XmbResetIC(otherIC) && SDL_HasEvent(SDL_TEXTEDITING),
          "reset of an unfocused IC touched the focused IC's preedit");

    CHECK(XCloseIM(other), "XCloseIM reported failure");
    CHECK(!XIMOfIC(otherIC) && XIMOfIC(ic) == im,
          "closing an IM did not detach just its own IC");
    XSetICFocus(otherIC);
    XDestroyIC(otherIC);

    char *mb = XmbResetIC(ic);
    CHECK(mb && !strcmp(mb, pending) && done == 1,
          "multibyte reset did not return and clear pending preedit");
    XFree(mb);
    CHECK(!XmbResetIC(ic) && !XwcResetIC(ic) && done == 1,
          "empty reset repeated the prior preedit or done callback");
    CHECK(inputMethodHasActiveTextInput(),
          "reset disabled focused IC text input");

    char committedText[4];
    Status status;
    CHECK(Xutf8LookupString(ic, &event.xkey, committedText,
                            sizeof(committedText), NULL, &status) == 2 &&
              status == XLookupChars && !memcmp(committedText, "\xc3\xa9", 2),
          "reset or unrelated close discarded an existing IM commit");
    CHECK(XCheckTypedEvent(display, KeyPress, &event) &&
              XmbLookupString(ic, &event.xkey, committedText,
                              sizeof(committedText), NULL, &status) == 2 &&
              status == XLookupChars && !memcmp(committedText, "\xc3\xb1", 2) &&
              done == 1,
          "reset lost queued SDL text or revived stale preedit");

    CHECK(convertEvent(display, &editing, &ignored, True) == -1,
          "wide reset test could not set preedit");
    wchar_t *wide = XwcResetIC(ic);
    CHECK(wide && !wcscmp(wide, L"\u4f60\u597d") && done == 2,
          "wide reset did not return and clear the Unicode preedit");
    XFree(wide);

    int doneBefore = done;

    /* A commit already queued completes the composition, so reset must not
     * return it a second time.
     */
    XSync(display, True);
    CHECK(convertEvent(display, &editing, &ignored, True) == -1,
          "queued-commit test could not set preedit");
    SDL_Event cleared = editing;
    XC_SET_EDITING_EVENT(cleared, "");
    CHECK(SDL_PushEvent(&cleared) > 0 && SDL_PushEvent(&committed) > 0,
          "could not queue a commit before reset");
    CHECK(!XmbResetIC(ic), "reset returned a composition already committed");
    CHECK(XCheckTypedEvent(display, KeyPress, &event) &&
              Xutf8LookupString(ic, &event.xkey, committedText,
                                sizeof(committedText), NULL, &status) == 2 &&
              !memcmp(committedText, "\xc3\xb1", 2),
          "reset lost the commit that completed the composition");

#if defined(__linux__) && !defined(LIBX11_COMPAT_SDL3)
    /* The commit can sit behind more updates than one peek used to read. */
    XSync(display, True);
    CHECK(convertEvent(display, &editing, &ignored, True) == -1,
          "long-queue test could not set preedit");
    if (push_native_sdl_event(&editing)) {
        for (int i = 0; i < 70; i++)
            CHECK(push_native_sdl_event(&editing), "could not queue an update");
        CHECK(push_native_sdl_event(&cleared) &&
                  push_native_sdl_event(&committed),
              "could not queue a commit behind the updates");
        CHECK(!XmbResetIC(ic),
              "reset missed a commit queued behind many updates");
        while (XCheckTypedEvent(display, KeyPress, &event))
            ;
    }
#endif

#if defined(__linux__) && !defined(LIBX11_COMPAT_SDL3)
    /* Moving the focused IC to another window restarts host text input. */
    Window client = XCreateSimpleWindow(display, DefaultRootWindow(display), 0,
                                        0, 40, 40, 0, 0, 0);
    CHECK(client && XMapWindow(display, client), "could not map IM client");
    XSync(display, True);
    if (push_native_sdl_event(&committed)) {
        CHECK(!XSetICValues(ic, XNClientWindow, client, NULL),
              "could not move the IC to another window");
        CHECK(
            XCheckTypedEvent(display, KeyPress, &event) &&
                Xutf8LookupString(ic, &event.xkey, committedText,
                                  sizeof(committedText), NULL, &status) == 2 &&
                !memcmp(committedText, "\xc3\xb1", 2),
            "moving the IC dropped queued text");
    }
    XDestroyWindow(display, client);

    /* Losing focus stops host text input, which must not take along what was
     * typed before.
     */
    XSync(display, True);
    if (push_native_sdl_event(&committed)) {
        XUnsetICFocus(ic);
        CHECK(
            XCheckTypedEvent(display, KeyPress, &event) &&
                Xutf8LookupString(ic, &event.xkey, committedText,
                                  sizeof(committedText), NULL, &status) == 2 &&
                !memcmp(committedText, "\xc3\xb1", 2),
            "unsetting IC focus dropped queued text");
        XSetICFocus(ic);
    }
#endif

    /* A key and its commit queued before focus left arrive once, as they would
     * have with focus kept. Text queued afterwards is not the IC's.
     */
    XSync(display, True);
    SDL_Event typedKey;
    SDL_zero(typedKey);
    typedKey.type = SDL_KEYDOWN;
    XC_EVENT_SET_KEYSYM(&typedKey, SDLK_q);
    XC_EVENT_SET_KEYMOD(&typedKey, 0);
    XC_EVENT_SET_KEY_PRESSED(&typedKey, True);
    SDL_Event typedText = committed;
    XC_SET_TEXT_EVENT(typedText, "q");
    CHECK(SDL_PushEvent(&typedKey) > 0 && SDL_PushEvent(&typedText) > 0,
          "could not queue a key and its commit");
    XUnsetICFocus(ic);
    CHECK(XCheckTypedEvent(display, KeyPress, &event) &&
              Xutf8LookupString(ic, &event.xkey, committedText,
                                sizeof(committedText), NULL, &status) == 1 &&
              committedText[0] == 'q',
          "unsetting IC focus lost the queued commit of a key");
    CHECK(!XCheckTypedEvent(display, KeyPress, &event),
          "a key typed before focus left arrived twice");
    SDL_Delay(2);
    SDL_Event lateText = typedText;
    lateText.common.timestamp = 0;
    CHECK(SDL_PushEvent(&lateText) > 0, "could not queue late text");
    CHECK(!XCheckTypedEvent(display, KeyPress, &event),
          "text typed after focus left reached the input method");
    XSetICFocus(ic);
    done = doneBefore;

    /* Reset from a preedit callback while another editing update is in the same
     * drained batch. That stale update must never restart preedit.
     */
    char *reentered = NULL;
    XIMCallback startCb = {(XPointer) &reentered, test_reset_in_preedit_start};
    attributes = XVaCreateNestedList(0, XNPreeditStartCallback, &startCb, NULL);
    CHECK(attributes, "could not allocate reentrant reset callbacks");
    CHECK(!XSetICValues(ic, XNPreeditAttributes, attributes, NULL),
          "could not install reentrant reset callbacks");
    XFree(attributes);
    CHECK(SDL_PushEvent(&editing) > 0 && SDL_PushEvent(&editing) > 0 &&
              SDL_PushEvent(&committed) > 0,
          "could not queue reentrant preedit updates and text");
    CHECK(XCheckTypedEvent(display, KeyPress, &event) && reentered &&
              !strcmp(reentered, pending) && done == 3,
          "reentrant reset revived stale preedit or lost a batched commit");
    CHECK(XLookupString(&event.xkey, committedText, sizeof(committedText), NULL,
                        NULL) == 2 &&
              !memcmp(committedText, "\xc3\xb1", 2),
          "reentrant reset changed the batched commit");
    XFree(reentered);
    reentered = NULL;

    /* The string returned by reset survives destruction in the done callback.
     */
    doneCb.callback = test_destroy_ic_in_preedit_done;
    attributes = XVaCreateNestedList(0, XNPreeditDoneCallback, &doneCb, NULL);
    CHECK(attributes, "could not allocate teardown callback attributes");
    CHECK(!XSetICValues(ic, XNPreeditAttributes, attributes, NULL),
          "could not install teardown callback");
    XFree(attributes);
    CHECK(convertEvent(display, &editing, &ignored, True) == -1 && reentered &&
              !strcmp(reentered, pending) && done == 4,
          "reentrant reset did not clear preedit before destroying its IC");
    XFree(reentered);
    XCloseIM(im);
    XDestroyWindow(display, focusWindow);
    return 1;
}

static void test_refocus_in_preedit_done(XIM context,
                                         XPointer client_data,
                                         XPointer call_data)
{
    (void) context;
    (void) call_data;
    XSetICFocus((XIC) client_data);
}

static int test_im_commit_ownership(Display *display)
{
    Window focusWindow = open_host_focus_window(display);
    CHECK(focusWindow != None, "ownership test could not take the host focus");
    XIM first = XOpenIM(display, NULL, NULL, NULL);
    XIM second = XOpenIM(display, NULL, NULL, NULL);
    CHECK(first && second, "could not open two IMs");
    XIMStyle style = XIMPreeditNothing | XIMStatusNothing;
    XIC sibling = XCreateIC(first, XNInputStyle, style, NULL);
    XIC other = XCreateIC(second, XNInputStyle, style, NULL);
    XIMCallback done = {(XPointer) other, test_refocus_in_preedit_done};
    XVaNestedList attributes =
        XVaCreateNestedList(0, XNPreeditDoneCallback, &done, NULL);
    CHECK(attributes, "could not allocate focus-switch callback attributes");
    XIC owner =
        XCreateIC(first, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                  XNPreeditAttributes, attributes, NULL);
    XFree(attributes);
    CHECK(owner && sibling && other, "could not create ownership test ICs");
    XSync(display, True);

    /* Text queued before focus moves straight to another method's IC is still
     * the first method's.
     */
    XSetICFocus(sibling);
    SDL_Event early;
    set_text_input_event(&early, "early");
    CHECK(SDL_PushEvent(&early) > 0, "could not queue text before refocus");
    SDL_Delay(2);
    XSetICFocus(other);
    SDL_Delay(2);
    XSetICFocus(sibling);
    XEvent earlyKey;
    char earlyBytes[8];
    Status earlyStatus;
    CHECK(XCheckTypedEvent(display, KeyPress, &earlyKey) &&
              Xutf8LookupString(sibling, &earlyKey.xkey, earlyBytes,
                                sizeof(earlyBytes), NULL, &earlyStatus) == 5 &&
              !memcmp(earlyBytes, "early", 5),
          "refocus handed queued text to the next input method");
    XSync(display, True);

    /* A commit still queued for the first method does not complete what the
     * second one is composing.
     */
    SDL_Event stale;
    SDL_zero(stale);
    stale.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(stale, "");
    CHECK(SDL_PushEvent(&stale) > 0, "could not queue a stale clear");
    set_text_input_event(&early, "stale");
    CHECK(SDL_PushEvent(&early) > 0, "could not queue a stale commit");
    SDL_Delay(2);
    XSetICFocus(other);
    SDL_Event composing = stale;
    XC_SET_EDITING_EVENT(composing, "mine");
    XEvent ignored;
    CHECK(convertEvent(display, &composing, &ignored, True) == -1,
          "could not set the second method's preedit");
    char *mine = XmbResetIC(other);
    CHECK(mine && !strcmp(mine, "mine"),
          "another method's queued commit discarded this preedit");
    XFree(mine);
    XEvent leftover;
    while (XCheckTypedEvent(display, KeyPress, &leftover))
        ;
    XSetICFocus(owner);

    SDL_Event text;
    set_text_input_event(&text, "purged");
    CHECK(SDL_PushEvent(&text) > 0, "could not queue first IM's commit");
    XEvent purged;
    CHECK(XCheckTypedEvent(display, KeyPress, &purged),
          "first IM's commit did not produce a KeyPress");

    SDL_Event editing;
    SDL_zero(editing);
    editing.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(editing, "preedit");
    set_text_input_event(&text, "\xc3\xa9");
    CHECK(SDL_PushEvent(&editing) > 0 && SDL_PushEvent(&text) > 0,
          "could not queue preedit and commit for focus-switch callback");
    XEvent switched;
    CHECK(XCheckTypedEvent(display, KeyPress, &switched),
          "commit with focus-switch callback did not produce a KeyPress");

    char bytes[8];
    wchar_t wide[8];
    Status status;
    CHECK(Xutf8LookupString(other, &switched.xkey, bytes, sizeof(bytes), NULL,
                            &status) == 0 &&
              status == XLookupNone &&
              XmbLookupString(other, &switched.xkey, bytes, sizeof(bytes), NULL,
                              &status) == 0 &&
              status == XLookupNone &&
              XwcLookupString(other, &switched.xkey, wide, ARRAY_LENGTH(wide),
                              NULL, &status) == 0 &&
              status == XLookupNone &&
              Xutf8LookupString(NULL, &switched.xkey, bytes, sizeof(bytes),
                                NULL, &status) == 0 &&
              status == XLookupNone,
          "a lookup without the commit's IM returned text");
    CHECK(
        XwcLookupString(sibling, &switched.xkey, wide, 0, NULL, &status) == 1 &&
            status == XBufferOverflow &&
            XwcLookupString(sibling, &switched.xkey, wide, ARRAY_LENGTH(wide),
                            NULL, &status) == 1 &&
            status == XLookupChars && wide[0] == L'\u00e9',
        "same-IM lookup lost the commit across refocus or overflow");

    /* The done callback focused the second IM. Its commit must survive closing
     * the first IM, while even the legacy event-only lookup loses access to the
     * purged first IM's commit.
     */
    set_text_input_event(&text, "kept");
    CHECK(SDL_PushEvent(&text) > 0, "could not queue second IM's commit");
    XEvent kept;
    CHECK(XCheckTypedEvent(display, KeyPress, &kept),
          "second IM's commit did not produce a KeyPress");
    XCloseIM(first);
    CHECK(XLookupString(&purged.xkey, bytes, sizeof(bytes), NULL, NULL) == 0 &&
              XmbLookupString(owner, &kept.xkey, bytes, sizeof(bytes), NULL,
                              &status) == 0 &&
              status == XLookupNone,
          "closed IM retained a commit or its orphan IC could look up text");
    CHECK(Xutf8LookupString(other, &kept.xkey, bytes, sizeof(bytes), NULL,
                            &status) == 4 &&
              status == XLookupChars && !memcmp(bytes, "kept", 4),
          "closing one IM erased another IM's commit");

    XDestroyIC(owner);
    XDestroyIC(sibling);
    XDestroyIC(other);
    XCloseIM(second);
    XDestroyWindow(display, focusWindow);
    return 1;
}

#if defined(__linux__) && !defined(LIBX11_COMPAT_SDL3)
/* Queue an SDL_SYSWMEVENT in SDL's own queue. SDL2 cannot save the text queued
 * ahead of a stop while one is pending, so a stop that keeps the queue is
 * skipped and text input stays on.
 */
static Bool queue_syswm_event(void)
{
    static SDL_SysWMmsg message;
    SDL_Event event;
    SDL_zero(event);
    event.type = SDL_SYSWMEVENT;
    event.syswm.msg = &message;
    return push_native_sdl_event(&event);
}

/* A window that selects key events while no context is focused must turn the
 * host's text input off, or each key arrives twice, as a KeyPress and as a
 * text event. The stop is the plain one: the keeping stop is skipped when SDL
 * cannot save the queue, and nothing is waiting for text then.
 */
static int test_im_key_selection_stops_text_input(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    Window other = XCreateSimpleWindow(display, root, 80, 0, 64, 64, 0, 0, 0);
    CHECK(win != None && other != None, "im-key-select: windows failed");
    CHECK(XMapWindow(display, win), "im-key-select: map failed");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-key-select: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "im-key-select: XCreateIC failed");
    XSetICFocus(ic);
    CHECK(SDL_IsTextInputActive(),
          "im-key-select: a focused context did not start text input");
    XUnsetICFocus(ic);

    if (!queue_syswm_event()) {
        puts(
            "skip im_key_selection_stops_text_input (sdl2-compat cannot "
            "queue SDL_SYSWMEVENT)");
        XDestroyIC(ic);
        XCloseIM(im);
        XDestroyWindow(display, other);
        XDestroyWindow(display, win);
        return 1;
    }
    SDL_StartTextInput();
    XSelectInput(display, win, KeyPressMask);
    CHECK(!SDL_IsTextInputActive(),
          "im-key-select: XSelectInput left text input running");

    XSelectInput(display, other, KeyPressMask);
    SDL_StartTextInput();
    CHECK(XMapWindow(display, other), "im-key-select: second map failed");
    CHECK(!SDL_IsTextInputActive(),
          "im-key-select: XMapWindow left text input running");

    SDL_FlushEvent(SDL_SYSWMEVENT);
    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, other);
    XDestroyWindow(display, win);
    return 1;
}
#endif

/* Feed one keydown for @window with @modifiers through the converter, with the
 * events already drained behind it (none when behindCount is 0).
 */
static int convert_keydown_with_mod_behind(Display *display,
                                           Window window,
                                           SDL_Keycode keycode,
                                           SDL_Keymod modifiers,
                                           const SDL_Event *behind,
                                           int behindCount,
                                           XEvent *out)
{
    SDL_Event keyEvent;
    SDL_zero(keyEvent);
    keyEvent.type = SDL_KEYDOWN;
    keyEvent.key.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_EVENT_SET_KEYSYM(&keyEvent, keycode);
    XC_EVENT_SET_KEYMOD(&keyEvent, modifiers);
    return convertEventBehind(display, &keyEvent, out, True, behind,
                              behindCount);
}

/* Feed one printable keydown for @window through the converter, with the
 * events already drained behind it (none when behindCount is 0).
 */
static int convert_plain_keydown_behind(Display *display,
                                        Window window,
                                        SDL_Keycode keycode,
                                        const SDL_Event *behind,
                                        int behindCount,
                                        XEvent *out)
{
    return convert_keydown_with_mod_behind(display, window, keycode, 0, behind,
                                           behindCount, out);
}

/* Feed one printable keydown for @window through the converter. */
static int convert_plain_keydown(Display *display,
                                 Window window,
                                 SDL_Keycode keycode,
                                 XEvent *out)
{
    return convert_plain_keydown_behind(display, window, keycode, NULL, 0, out);
}

/* Whether the host would send a commit for a printable key now: SDL2 runs
 * text input for the whole application, SDL3 only on the focused window.
 */
static Bool host_text_input_running(void)
{
#ifdef LIBX11_COMPAT_SDL3
    SDL_Window *focused = SDL_GetKeyboardFocus();
    return focused && SDL_TextInputActive(focused);
#else
    return SDL_IsTextInputActive();
#endif
}

/* Feed a FOCUS_LOST or FOCUS_GAINED for @window through the converter. */
static void convert_focus_event(Display *display,
                                SDL_Window *window,
                                int subevent)
{
    XEvent out;
    SDL_Event windowEvent;
    SDL_zero(windowEvent);
    XC_INIT_WINDOW_EVENT(&windowEvent);
    windowEvent.window.windowID = SDL_GetWindowID(window);
    XC_SET_WINDOW_SUBEVENT(&windowEvent, subevent);
    convertEvent(display, &windowEvent, &out, True);
}

/* What a client reads for a run of SDL events: every key event the converter
 * delivers, in order, with the text its lookup gives. The rows below assert
 * this and never the converter's return value for a single event, so a row
 * does not encode the mechanism that produced the key.
 */
enum { CLIENT_KEY_SLOTS = 96 };

typedef struct {
    int type;
    unsigned int keycode;
    unsigned int state;
    Window window;
    char text[8];
} ClientKey;

typedef struct {
    ClientKey keys[CLIENT_KEY_SLOTS];
    int count;
} ClientKeys;

static Bool anyKeyEventPredicate(Display *display, XEvent *event, XPointer arg)
{
    (void) display;
    (void) arg;
    return event->type == KeyPress || event->type == KeyRelease;
}

static void client_note_key(ClientKeys *client, XIC ic, XEvent *event)
{
    if ((event->type != KeyPress && event->type != KeyRelease) ||
        client->count >= CLIENT_KEY_SLOTS)
        return;
    ClientKey *key = &client->keys[client->count++];
    memset(key, 0, sizeof(*key));
    key->type = event->type;
    key->keycode = event->xkey.keycode;
    key->state = event->xkey.state;
    key->window = event->xkey.window;
    if (event->type == KeyPress) {
        Status status;
        int length =
            Xutf8LookupString(ic, &event->xkey, key->text,
                              (int) sizeof(key->text) - 1, NULL, &status);
        key->text[length > 0 ? length : 0] = '\0';
    }
}

/* Convert one SDL event as the event loop does and note what the client gets:
 * the event itself, then anything the converter queued behind it.
 */
static void client_feed(Display *display,
                        XIC ic,
                        ClientKeys *client,
                        SDL_Event *event)
{
    XEvent out;
    memset(&out, 0, sizeof(out));
    if (convertEvent(display, event, &out, True) == 0)
        client_note_key(client, ic, &out);
    /* Only what the converter queued. Reading the display's queue converts
     * what waits in SDL's, so while a row keeps keydowns waiting there, what
     * the converter queued is read by the first feed after they are gone.
     */
    if (inputMethodKeydownAwaitsConversion())
        return;
    while (XCheckIfEvent(display, &out, anyKeyEventPredicate, NULL))
        client_note_key(client, ic, &out);
}

static int client_press_count(const ClientKeys *client)
{
    int presses = 0;
    for (int i = 0; i < client->count; i++)
        presses += client->keys[i].type == KeyPress;
    return presses;
}

/* The text of every KeyPress, concatenated. */
static const char *client_text(const ClientKeys *client)
{
    static char text[CLIENT_KEY_SLOTS * 8];
    text[0] = '\0';
    for (int i = 0; i < client->count; i++)
        if (client->keys[i].type == KeyPress)
            strcat(text, client->keys[i].text);
    return text;
}

static void set_keydown_event(SDL_Event *event, Window window, SDL_Keycode key)
{
    SDL_zero(*event);
    event->type = SDL_KEYDOWN;
    event->key.windowID = SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);
    XC_EVENT_SET_KEYSYM(event, key);
    XC_EVENT_SET_SCANCODE(event, SDL_GetScancodeFromKey(key));
}

/* Queue a keydown in SDL, as the host does when a key is pressed. */
static Bool queue_keydown(Window window, SDL_Keycode key)
{
    SDL_Event event;
    set_keydown_event(&event, window, key);
    event.key.timestamp = XC_NOW_EVENT_TS();
    return SDL_PushEvent(&event) > 0;
}

/* Take the oldest queued keydown out of SDL, to convert it next. */
static Bool take_queued_keydown(SDL_Event *event)
{
    return SDL_PeepEvents(event, 1, SDL_GETEVENT, SDL_KEYDOWN, SDL_KEYDOWN) ==
           1;
}

/* Convert every keydown still queued in SDL, in order. */
static void feed_queued_keydowns(Display *display, XIC ic, ClientKeys *client)
{
    SDL_Event event;
    while (take_queued_keydown(&event))
        client_feed(display, ic, client, &event);
}

/* A text event the host made at @madeAt: the clock reading taken before the
 * state of the input method changed.
 */
static void set_text_made_at(SDL_Event *event, const char *text, Uint64 madeAt)
{
    set_text_input_event(event, text);
    event->text.timestamp = madeAt;
}

/* Set the composition of the focused context, "" to end it. */
static void feed_composition(Display *display, const char *text)
{
    SDL_Event event;
    XEvent ignored;
    SDL_zero(event);
    event.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(event, text);
    convertEvent(display, &event, &ignored, True);
}

/* A client that makes its input context at start-up, before its window is
 * shown, has the context focused while no window holds the host's keyboard
 * focus, so the host cannot start text input yet and sends no commit for the
 * keys typed then. Those keys must not wait for a commit that never comes:
 * once the window is shown and the client focuses the context again (on its
 * FocusIn), the next key's commit was paired with the stale wait and typed a
 * second time, so the first letter after switching to the window came out
 * doubled.
 */
static int test_im_keys_before_host_text_input(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "im-before-host: window creation failed");
    XSelectInput(display, win, KeyPressMask | FocusChangeMask);
    CHECK(SDL_GetKeyboardFocus() == NULL,
          "im-before-host: a window already holds the host keyboard focus");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-before-host: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "im-before-host: XCreateIC failed");

    XEvent out;
    CHECK(convert_plain_keydown(display, win, SDLK_a, &out) == 0 &&
              out.type == KeyPress && out.xkey.keycode == SDLK_a,
          "im-before-host: a key typed before text input was not delivered");

    /* A host whose text input already runs (SDL2's is application-wide)
     * sends this key's commit; SDL3 with no focused window sends none.
     */
    SDL_Event commit;
    if (host_text_input_running()) {
        set_text_input_event(&commit, "a");
        CHECK(convertEvent(display, &commit, &out, True) == -1,
              "im-before-host: a running host's commit was delivered twice");
    }

    CHECK(XMapWindow(display, win), "im-before-host: map failed");
    XSetICFocus(ic);
    CHECK(convert_plain_keydown(display, win, SDLK_b, &out) == 0 &&
              out.type == KeyPress && out.xkey.keycode == SDLK_b,
          "im-before-host: the first key with text input was not delivered");
    set_text_input_event(&commit, "b");
    CHECK(convertEvent(display, &commit, &out, True) == -1,
          "im-before-host: the first key's commit was delivered a second "
          "time");

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    return 1;
}

/* A client that focuses its input context at start-up, before any window
 * holds the host's keyboard focus, must get text input started when a window
 * gains focus. The start at XSetICFocus had no window to run on (SDL3), and
 * nothing retried it, so a layout or input method that only composes through
 * commits typed nothing until the client focused the context a second time.
 */
static int test_im_starts_text_input_on_focus_gain(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "im-focus-gain: window creation failed");
    XSelectInput(display, win, KeyPressMask | FocusChangeMask);
    CHECK(SDL_GetKeyboardFocus() == NULL,
          "im-focus-gain: a window already holds the host keyboard focus");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-focus-gain: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "im-focus-gain: XCreateIC failed");
    XSetICFocus(ic);
    /* SDL3 has no window to run text input on yet; SDL2's runs for the whole
     * application from the start of the context's focus.
     */
#ifdef LIBX11_COMPAT_SDL3
    CHECK(!inputMethodHasActiveTextInput(),
          "im-focus-gain: text input reported running with no focused window");
#else
    CHECK(inputMethodHasActiveTextInput(),
          "im-focus-gain: application-wide text input did not start");
#endif

    CHECK(XMapWindow(display, win), "im-focus-gain: map failed");
    SDL_RaiseWindow(GET_WINDOW_STRUCT(win)->sdlWindow);
    CHECK(SDL_GetKeyboardFocus() != NULL,
          "im-focus-gain: the window did not take the host keyboard focus");

    XEvent out;
    convert_focus_event(display, GET_WINDOW_STRUCT(win)->sdlWindow,
                        SDL_WINDOWEVENT_FOCUS_GAINED);
    CHECK(inputMethodHasActiveTextInput() && host_text_input_running(),
          "im-focus-gain: focus gain did not start the text input the IC "
          "asked for");

    SDL_Event commit;
    set_text_input_event(&commit, "\xd0\x96");
    CHECK(
        convertEvent(display, &commit, &out, True) == 0 && out.type == KeyPress,
        "im-focus-gain: a Cyrillic commit was not delivered");

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    return 1;
}

/* SDL sends no focus event for a window that is born with keyboard focus, so
 * a context focused before that window existed never sees a focus gain and its
 * text input was never started. A key from the window shows that it holds the
 * focus: the context starts text input then, and the commits that follow are
 * delivered.
 */
static int test_im_starts_text_input_on_born_focused_window(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "im-born-focused: window creation failed");
    XSelectInput(display, win, KeyPressMask | FocusChangeMask);
    CHECK(SDL_GetKeyboardFocus() == NULL,
          "im-born-focused: a window already holds the host keyboard focus");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-born-focused: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "im-born-focused: XCreateIC failed");
    XSetICFocus(ic);

    CHECK(XMapWindow(display, win), "im-born-focused: map failed");
    SDL_RaiseWindow(GET_WINDOW_STRUCT(win)->sdlWindow);
    CHECK(SDL_GetKeyboardFocus() != NULL,
          "im-born-focused: the window did not take the host keyboard focus");

    /* No focus event is converted: the window was born focused. */
    XEvent out;
    CHECK(convert_plain_keydown(display, win, SDLK_a, &out) == 0 &&
              out.type == KeyPress && out.xkey.keycode == SDLK_a,
          "im-born-focused: the first key was not delivered");
    CHECK(inputMethodHasActiveTextInput() && host_text_input_running(),
          "im-born-focused: a key from the window did not start text input");

    SDL_Event commit;
    set_text_input_event(&commit, "\xd0\x96");
    CHECK(
        convertEvent(display, &commit, &out, True) == 0 && out.type == KeyPress,
        "im-born-focused: a Cyrillic commit was not delivered");

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    return 1;
}

#ifdef LIBX11_COMPAT_SDL3
/* A key converted on a thread that is not the main one. */
typedef struct {
    Display *display;
    Window window;
    XEvent out;
    int result;
    Bool offMain;
} WorkerKeyRow;

static void *convert_key_on_worker(void *arg)
{
    WorkerKeyRow *row = arg;
    row->offMain = !libx11CompatOnMainEventThread();
    row->result =
        convert_plain_keydown(row->display, row->window, SDLK_a, &row->out);
    return NULL;
}
#endif

/* A client thread that reads events can convert the first key of a window born
 * focused. SDL allows its text input calls on the main thread only, so that
 * thread starts nothing itself: the main thread does, before it next asks the
 * host for keys. SDL2 runs text input for the whole application from the
 * start of the context's focus, so there it has nothing to start.
 */
static int test_im_worker_key_leaves_the_start_to_main(void)
{
#ifdef LIBX11_COMPAT_SDL3
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "im-worker-key: window creation failed");
    XSelectInput(display, win, KeyPressMask | FocusChangeMask);
    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-worker-key: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "im-worker-key: XCreateIC failed");
    XSetICFocus(ic);
    CHECK(XMapWindow(display, win), "im-worker-key: map failed");
    SDL_RaiseWindow(GET_WINDOW_STRUCT(win)->sdlWindow);
    CHECK(SDL_GetKeyboardFocus() != NULL && !inputMethodHasActiveTextInput(),
          "im-worker-key: setup: text input already runs");

    WorkerKeyRow row = {.display = display, .window = win};
    pthread_t worker;
    CHECK_ABORT(pthread_create(&worker, NULL, convert_key_on_worker, &row) == 0,
                "im-worker-key: pthread_create failed");
    pthread_join(worker, NULL);
    Bool startedByWorker =
        inputMethodHasActiveTextInput() || host_text_input_running();
    XPending(display);
    Bool startedByMain =
        inputMethodHasActiveTextInput() && host_text_input_running();
    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    XCloseDisplay(display);
    CHECK(row.offMain && row.result == 0 && row.out.type == KeyPress,
          "im-worker-key: the worker did not get the key");
    CHECK(!startedByWorker,
          "im-worker-key: a thread other than the main one started text input");
    CHECK(startedByMain,
          "im-worker-key: the main thread did not start text input at its "
          "next pump");
#endif
    puts("ok im_worker_key_leaves_the_start_to_main");
    return 1;
}

/* Text input runs on one window under SDL3. With the context focused while
 * window A runs it, moving the host focus to window B must start it on B too,
 * or a layout or input method that composes through commits goes silent there.
 */
static int test_im_text_input_follows_window_focus(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window winA = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    Window winB = XCreateSimpleWindow(display, root, 80, 0, 64, 64, 0, 0, 0);
    CHECK(winA != None && winB != None,
          "im-focus-move: window creation failed");
    XSelectInput(display, winA, KeyPressMask | FocusChangeMask);
    XSelectInput(display, winB, KeyPressMask | FocusChangeMask);
    CHECK(XMapWindow(display, winA), "im-focus-move: map A failed");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-focus-move: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, winA, XNFocusWindow, winA, NULL);
    CHECK(ic, "im-focus-move: XCreateIC failed");
    SDL_Window *sdlA = GET_WINDOW_STRUCT(winA)->sdlWindow;
    SDL_RaiseWindow(sdlA);
    CHECK(SDL_GetKeyboardFocus() == sdlA,
          "im-focus-move: window A did not take the host keyboard focus");
    XSetICFocus(ic);
    CHECK(host_text_input_running(),
          "im-focus-move: text input did not start on window A");

    CHECK(XUnmapWindow(display, winA), "im-focus-move: unmap A failed");
    CHECK(XMapWindow(display, winB), "im-focus-move: map B failed");
    SDL_Window *sdlB = GET_WINDOW_STRUCT(winB)->sdlWindow;
    CHECK(sdlB != NULL, "im-focus-move: window B has no host window");
    SDL_RaiseWindow(sdlB);
    CHECK(SDL_GetKeyboardFocus() == sdlB,
          "im-focus-move: window B did not take the host keyboard focus");
    convert_focus_event(display, sdlA, SDL_WINDOWEVENT_FOCUS_LOST);
    convert_focus_event(display, sdlB, SDL_WINDOWEVENT_FOCUS_GAINED);
    CHECK(host_text_input_running(),
          "im-focus-move: text input did not start on window B");

    XEvent out;
    SDL_Event commit;
    set_text_input_event(&commit, "\xd0\x96");
    CHECK(
        convertEvent(display, &commit, &out, True) == 0 && out.type == KeyPress,
        "im-focus-move: a Cyrillic commit on window B was not delivered");

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, winA);
    XDestroyWindow(display, winB);
    return 1;
}

/* Whether host text input runs on one SDL window: per window under SDL3,
 * application-wide under SDL2 (the window is ignored).
 */
static Bool host_text_input_running_on(SDL_Window *window)
{
#ifdef LIBX11_COMPAT_SDL3
    return SDL_TextInputActive(window);
#else
    (void) window;
    return SDL_IsTextInputActive();
#endif
}

/* Text input is stopped on the window it ran on whenever it moves or ends.
 * Moving focus from A to B must leave A stopped, and an unset or destroyed
 * context must leave every window stopped, or the host keeps committing text
 * into a window that no context listens to. A focus-gain event queued for a
 * window that has since lost focus must not start text input on it, and the
 * recorded window may be destroyed before the context goes.
 */
static int test_im_text_input_stops_on_every_window(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window winA = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    Window winB = XCreateSimpleWindow(display, root, 80, 0, 64, 64, 0, 0, 0);
    CHECK(winA != None && winB != None, "im-stop-all: window creation failed");
    XSelectInput(display, winA, KeyPressMask | FocusChangeMask);
    XSelectInput(display, winB, KeyPressMask | FocusChangeMask);
    CHECK(XMapWindow(display, winA), "im-stop-all: map A failed");
    SDL_Window *sdlA = GET_WINDOW_STRUCT(winA)->sdlWindow;
    CHECK(sdlA, "im-stop-all: window A has no host window");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-stop-all: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, winA, XNFocusWindow, winA, NULL);
    CHECK(ic, "im-stop-all: XCreateIC failed");

    SDL_RaiseWindow(sdlA);
    CHECK(SDL_GetKeyboardFocus() == sdlA,
          "im-stop-all: window A did not take the host keyboard focus");
    XSetICFocus(ic);
    CHECK(host_text_input_running_on(sdlA),
          "im-stop-all: text input did not start on window A");

    CHECK(XMapWindow(display, winB), "im-stop-all: map B failed");
    SDL_Window *sdlB = GET_WINDOW_STRUCT(winB)->sdlWindow;
    CHECK(sdlB, "im-stop-all: window B has no host window");
    SDL_RaiseWindow(sdlB);
    CHECK(SDL_GetKeyboardFocus() == sdlB,
          "im-stop-all: window B did not take the host keyboard focus");
    convert_focus_event(display, sdlA, SDL_WINDOWEVENT_FOCUS_LOST);
    convert_focus_event(display, sdlB, SDL_WINDOWEVENT_FOCUS_GAINED);
    CHECK(host_text_input_running_on(sdlB),
          "im-stop-all: text input did not start on window B");
#ifdef LIBX11_COMPAT_SDL3
    CHECK(!host_text_input_running_on(sdlA),
          "im-stop-all: text input kept running on window A after the move");
#endif

    XUnsetICFocus(ic);
    CHECK(!inputMethodHasActiveTextInput(),
          "im-stop-all: the flag stayed set after the context lost focus");
    CHECK(!host_text_input_running_on(sdlB),
          "im-stop-all: text input kept running on window B after the unset");
    CHECK(XUnmapWindow(display, winA) && XMapWindow(display, winA),
          "im-stop-all: remap A failed");

    /* Unmapping destroys the host window and mapping makes a new one. */
    sdlA = GET_WINDOW_STRUCT(winA)->sdlWindow;
    CHECK(sdlA, "im-stop-all: window A has no host window after the remap");
    SDL_RaiseWindow(sdlA);
#ifdef LIBX11_COMPAT_SDL3
    CHECK(SDL_GetKeyboardFocus() == sdlA,
          "im-stop-all: window A did not regain the host keyboard focus");
#endif
    CHECK(!host_text_input_running_on(sdlA),
          "im-stop-all: text input came back on window A after the unset");

    /* A gain event for A that waited in the queue while B took focus. */
    CHECK(XUnmapWindow(display, winB) && XMapWindow(display, winB),
          "im-stop-all: remap B failed");
    sdlB = GET_WINDOW_STRUCT(winB)->sdlWindow;
    CHECK(sdlB, "im-stop-all: window B has no host window after the remap");
    SDL_RaiseWindow(sdlB);
#ifdef LIBX11_COMPAT_SDL3
    CHECK(SDL_GetKeyboardFocus() == sdlB,
          "im-stop-all: window B did not regain the host keyboard focus");
#endif
    XSetICFocus(ic);
    CHECK(host_text_input_running_on(sdlB),
          "im-stop-all: text input did not start on window B again");
    convert_focus_event(display, sdlA, SDL_WINDOWEVENT_FOCUS_GAINED);
#ifdef LIBX11_COMPAT_SDL3
    CHECK(!host_text_input_running_on(sdlA),
          "im-stop-all: a stale focus gain started text input on window A");
#endif
    XUnsetICFocus(ic);
    CHECK(!host_text_input_running_on(sdlB),
          "im-stop-all: the stale gain left window B running after the unset");

    /* The recorded window goes away before the context does. */
    XSetICFocus(ic);
    CHECK(host_text_input_running_on(sdlB),
          "im-stop-all: text input did not start on window B a third time");
    XDestroyWindow(display, winB);
    XDestroyIC(ic);
    CHECK(!inputMethodHasActiveTextInput(),
          "im-stop-all: the flag stayed set after the context was destroyed");
#ifdef LIBX11_COMPAT_SDL3
    CHECK(SDL_GetKeyboardFocus() == NULL,
          "im-stop-all: a destroyed window kept the host keyboard focus");
#endif

    XCloseIM(im);
    XDestroyWindow(display, winA);
    return 1;
}

/* A window born focused sends no focus event, so its first key is the only
 * sign that text input must move to it. With the context focused while window
 * A runs text input, a key from B must start it on B, or a layout or input
 * method that composes through commits goes silent there.
 */
static int test_im_key_moves_text_input_to_its_window(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window winA = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    Window winB = XCreateSimpleWindow(display, root, 80, 0, 64, 64, 0, 0, 0);
    CHECK(winA != None && winB != None, "im-key-move: window creation failed");
    XSelectInput(display, winA, KeyPressMask | FocusChangeMask);
    XSelectInput(display, winB, KeyPressMask | FocusChangeMask);
    CHECK(XMapWindow(display, winA), "im-key-move: map A failed");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-key-move: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, winA, XNFocusWindow, winA, NULL);
    CHECK(ic, "im-key-move: XCreateIC failed");
    SDL_Window *sdlA = GET_WINDOW_STRUCT(winA)->sdlWindow;
    SDL_RaiseWindow(sdlA);
    XSetICFocus(ic);
    CHECK(host_text_input_running_on(sdlA),
          "im-key-move: text input did not start on window A");

    CHECK(XMapWindow(display, winB), "im-key-move: map B failed");
    SDL_Window *sdlB = GET_WINDOW_STRUCT(winB)->sdlWindow;
    SDL_RaiseWindow(sdlB);
    CHECK(SDL_GetKeyboardFocus() == sdlB,
          "im-key-move: window B did not take the host keyboard focus");

    /* No focus event is converted: the key is the first sign B has focus. */
    XEvent out;
    CHECK(convert_plain_keydown(display, winB, SDLK_a, &out) == 0,
          "im-key-move: the key from window B was not delivered");
    CHECK(host_text_input_running_on(sdlB),
          "im-key-move: a key from window B did not start text input there");
#ifdef LIBX11_COMPAT_SDL3
    CHECK(!host_text_input_running_on(sdlA),
          "im-key-move: text input kept running on window A");
#endif

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, winB);
    XDestroyWindow(display, winA);
    return 1;
}

/* One window holding the host keyboard focus, with a method and a context for
 * it that is not focused yet.
 */
typedef struct {
    Window win;
    XIM im;
    XIC ic;
} ImRow;

static Bool im_row_open(Display *display, ImRow *row)
{
    row->win = open_host_focus_window(display);
    if (row->win == None)
        return False;
    XSelectInput(display, row->win,
                 KeyPressMask | KeyReleaseMask | FocusChangeMask);
    row->im = XOpenIM(display, NULL, NULL, NULL);
    if (!row->im)
        return False;
    row->ic =
        XCreateIC(row->im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                  XNClientWindow, row->win, XNFocusWindow, row->win, NULL);
    /* XCreateIC focuses the first context; a row decides when to focus it. */
    if (row->ic)
        XUnsetICFocus(row->ic);
    XSync(display, True);

    /* A composition event ends whatever an earlier row left half matched. */
    SDL_Event clear;
    XEvent ignored;
    SDL_zero(clear);
    clear.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(clear, "");
    convertEvent(display, &clear, &ignored, True);
    return row->ic != NULL && !inputMethodHasActiveTextInput();
}

static void im_row_close(Display *display, ImRow *row)
{
    SDL_Event event;
    while (take_queued_keydown(&event)) {
        /* nothing a row leaves queued may reach the next one */
    }
    XSync(display, True);
    if (row->ic)
        XDestroyIC(row->ic);
    if (row->im)
        XCloseIM(row->im);
    XDestroyWindow(display, row->win);
}

/* A keydown converted with its text queued behind it, as the host makes them
 * together; the commit carries the time it was made.
 */
static void type_key_with_text(Display *display,
                               XIC ic,
                               ClientKeys *client,
                               Window win,
                               SDL_Keycode key,
                               const char *text)
{
    SDL_Event keydown, commit;
    set_keydown_event(&keydown, win, key);
    keydown.key.timestamp = XC_NOW_EVENT_TS();
    set_text_made_at(&commit, text, XC_NOW_EVENT_TS());
    client_feed(display, ic, client, &keydown);
    client_feed(display, ic, client, &commit);
}

/* Keys SDL generated before the client focused its context were made without
 * host text input, so they get no text. They must be delivered as typed, and
 * text input must start only after the last of them is converted, or a key
 * converted after the start is taken for the input method's and lost.
 */
static int test_im_start_waits_for_queued_keys(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-start-waits: setup failed");
    CHECK(queue_keydown(row.win, SDLK_a) && queue_keydown(row.win, SDLK_b),
          "im-start-waits: could not queue the keys");
    XSetICFocus(row.ic);
    CHECK(!inputMethodHasActiveTextInput(),
          "im-start-waits: text input started with keys queued");

    ClientKeys client = {0};
    SDL_Event event;
    CHECK(take_queued_keydown(&event), "im-start-waits: first key missing");
    CHECK(inputMethodKeydownAwaitsConversion(), "im-start-waits: b gone");
    client_feed(display, row.ic, &client, &event);
    CHECK(!inputMethodHasActiveTextInput(),
          "im-start-waits: text input started before the last key");
    CHECK(take_queued_keydown(&event), "im-start-waits: second key missing");
    client_feed(display, row.ic, &client, &event);
    CHECK(inputMethodHasActiveTextInput() && host_text_input_running(),
          "im-start-waits: text input did not start after the last key");

    type_key_with_text(display, row.ic, &client, row.win, SDLK_c, "c");
    CHECK(!strcmp(client_text(&client), "abc") &&
              client_press_count(&client) == 3,
          "im-start-waits: the keys were not typed once each");
    im_row_close(display, &row);
    return 1;
}

/* The text of keys typed into a context that then lost focus is still the
 * context's. Text input stays on until the last such key is converted, so each
 * key is typed once, and then it stops.
 */
static int test_im_stop_waits_for_queued_keys(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-stop-waits: setup failed");
    XSetICFocus(row.ic);
    CHECK(inputMethodHasActiveTextInput(),
          "im-stop-waits: text input did not start");
    Uint64 madeAt = XC_NOW_EVENT_TS();
    SDL_Delay(2);
    CHECK(queue_keydown(row.win, SDLK_a), "im-stop-waits: queueing failed");
    XUnsetICFocus(row.ic);
    CHECK(inputMethodHasActiveTextInput(),
          "im-stop-waits: text input stopped with a key queued");

    ClientKeys client = {0};
    feed_queued_keydowns(display, row.ic, &client);
    CHECK(!inputMethodHasActiveTextInput(),
          "im-stop-waits: text input kept running after the last key");
    SDL_Event commit;
    set_text_made_at(&commit, "a", madeAt);
    client_feed(display, row.ic, &client, &commit);
    CHECK(
        !strcmp(client_text(&client), "a") && client_press_count(&client) == 1,
        "im-stop-waits: the key was not typed once");
    im_row_close(display, &row);
    return 1;
}

/* Text the input method composes after the context lost focus, while a key
 * typed before it still waits to be converted, is typed once. It is made while
 * text input still runs, so it is the context's also after the stop applies.
 */
static int test_im_text_after_unset_focus_arrives(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-after-unset: setup failed");
    XSetICFocus(row.ic);
    Uint64 firstMadeAt = XC_NOW_EVENT_TS();
    SDL_Delay(2);
    CHECK(queue_keydown(row.win, SDLK_a), "im-after-unset: queueing failed");
    XUnsetICFocus(row.ic);
    CHECK(inputMethodHasActiveTextInput(),
          "im-after-unset: text input stopped with a key queued");
    SDL_Delay(2); /* the composed letter is made after focus left */
    Uint64 composedAt = XC_NOW_EVENT_TS();
    SDL_Delay(2);

    ClientKeys client = {0};
    feed_queued_keydowns(display, row.ic, &client);
    Bool stopped = !inputMethodHasActiveTextInput();
    SDL_Event commit;
    set_text_made_at(&commit, "a", firstMadeAt);
    client_feed(display, row.ic, &client, &commit);
    set_text_made_at(&commit, "\xc3\xa9", composedAt);
    client_feed(display, row.ic, &client, &commit);
    im_row_close(display, &row);
    CHECK(stopped, "im-after-unset: text input kept running after the key");
    CHECK(!strcmp(client_text(&client), "a\xc3\xa9") &&
              client_press_count(&client) == 2,
          "im-after-unset: the letters were not typed once each");
    return 1;
}

/* A window that selects key events while no context is focused asks for a
 * plain stop. With the keys of the context that just lost focus still queued,
 * that stop waits as well: it must not make them raw while their text is still
 * owned by the context, which would type them twice.
 */
static int test_im_plain_stop_waits_for_queued_keys(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-plain-stop: setup failed");
    XSetICFocus(row.ic);
    Uint64 madeAt = XC_NOW_EVENT_TS();
    SDL_Delay(2);
    CHECK(queue_keydown(row.win, SDLK_a), "im-plain-stop: queueing failed");
    XUnsetICFocus(row.ic);
    XSelectInput(display, row.win, KeyPressMask | KeyReleaseMask);
    CHECK(inputMethodHasActiveTextInput(),
          "im-plain-stop: the plain stop ran with a key queued");

    ClientKeys client = {0};
    feed_queued_keydowns(display, row.ic, &client);
    SDL_Event commit;
    set_text_made_at(&commit, "a", madeAt);
    client_feed(display, row.ic, &client, &commit);
    CHECK(!inputMethodHasActiveTextInput() && !host_text_input_running(),
          "im-plain-stop: the stop did not apply after the last key");
    CHECK(
        !strcmp(client_text(&client), "a") && client_press_count(&client) == 1,
        "im-plain-stop: the key was not typed once");
    im_row_close(display, &row);
    return 1;
}

/* Closing the method text input runs for ends the wait: nothing can take the
 * text of the queued keys, so they are converted as typed and the text, which
 * has no owner, is dropped.
 */
static int test_im_closed_method_ends_the_wait(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-closed: setup failed");
    XSetICFocus(row.ic);
    Uint64 madeAt = XC_NOW_EVENT_TS();
    SDL_Delay(2);
    CHECK(queue_keydown(row.win, SDLK_a), "im-closed: queueing failed");
    XUnsetICFocus(row.ic);
    XDestroyIC(row.ic);
    row.ic = NULL;
    XCloseIM(row.im);
    row.im = NULL;
    CHECK(!inputMethodHasActiveTextInput(),
          "im-closed: text input kept running for a closed method");

    ClientKeys client = {0};
    feed_queued_keydowns(display, NULL, &client);
    SDL_Event commit;
    set_text_made_at(&commit, "a", madeAt);
    client_feed(display, NULL, &client, &commit);
    CHECK(
        !strcmp(client_text(&client), "a") && client_press_count(&client) == 1,
        "im-closed: the key was not typed once");
    im_row_close(display, &row);
    return 1;
}

#ifdef LIBX11_COMPAT_SDL3
/* SDL3 text input runs on one window. Moving it to another window changes what
 * the keys already generated for the first window were made under, so it waits
 * for them too, and then the keys of the first window are still typed once.
 */
static int test_im_move_waits_for_queued_keys(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-move-waits: setup failed");
    Window root = RootWindow(display, DefaultScreen(display));
    Window other = XCreateSimpleWindow(display, root, 80, 0, 64, 64, 0, 0, 0);
    CHECK(other != None, "im-move-waits: second window failed");
    XSelectInput(display, other, KeyPressMask | FocusChangeMask);
    SDL_Window *sdlA = GET_WINDOW_STRUCT(row.win)->sdlWindow;
    XSetICFocus(row.ic);
    CHECK(host_text_input_running_on(sdlA),
          "im-move-waits: text input did not start on window A");

    CHECK(queue_keydown(row.win, SDLK_a), "im-move-waits: queueing failed");
    CHECK(XMapWindow(display, other), "im-move-waits: map B failed");
    SDL_Window *sdlB = GET_WINDOW_STRUCT(other)->sdlWindow;
    SDL_RaiseWindow(sdlB);
    CHECK(SDL_GetKeyboardFocus() == sdlB,
          "im-move-waits: window B did not take the host focus");
    convert_focus_event(display, sdlB, SDL_WINDOWEVENT_FOCUS_GAINED);
    CHECK(host_text_input_running_on(sdlA) && !host_text_input_running_on(sdlB),
          "im-move-waits: text input moved with a key of window A queued");

    ClientKeys client = {0};
    feed_queued_keydowns(display, row.ic, &client);
    CHECK(host_text_input_running_on(sdlB) && !host_text_input_running_on(sdlA),
          "im-move-waits: text input did not move after the last key");
    XDestroyWindow(display, other);
    im_row_close(display, &row);
    return 1;
}
#endif

/* A stop that waited for a queued key applies when the last such key has been
 * converted, also when that key was taken out of SDL's queue by the drain and
 * not by the test. The number of waiting keys must be lowered before the
 * conversion settles, or the settle still sees the key and nothing applies the
 * stop afterwards.
 */
static int test_im_settle_applies_after_last_drained_keydown(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-settle: setup failed");
    XSetICFocus(row.ic);
    CHECK(inputMethodHasActiveTextInput() && host_text_input_running(),
          "im-settle: text input did not start");
    CHECK(queue_keydown(row.win, SDLK_a), "im-settle: queueing failed");
    XUnsetICFocus(row.ic);
    CHECK(inputMethodHasActiveTextInput(),
          "im-settle: text input stopped with a key queued");
    XPending(display);
    CHECK(!inputMethodHasActiveTextInput() && !host_text_input_running(),
          "im-settle: the stop did not apply when the drain converted the key");
    im_row_close(display, &row);
    return 1;
}

/* Keys XTest injects are not keydowns SDL made, so no text input state decides
 * them and none of them holds a start of text input back.
 */
static int test_im_injected_keys_do_not_delay_text_input(Display *display)
{
    ImRow row;
    CHECK(im_row_open(display, &row), "im-injected: setup failed");
    Window root = DefaultRootWindow(display);
    int sw = DisplayWidth(display, DefaultScreen(display));
    int sh = DisplayHeight(display, DefaultScreen(display));
    Window target = XCreateSimpleWindow(display, root, 0, 0, (unsigned) sw,
                                        (unsigned) sh, 0, 0, 0);
    CHECK(target != None, "im-injected: target window failed");
    XMapWindow(display, target);
    XSync(display, False);
    CHECK(replayTargetWindowId() != 0, "im-injected: no XTest target");
    XSetInputFocus(display, row.win, RevertToParent, CurrentTime);
    for (int i = 0; i < 3; i++)
        CHECK(XTestFakeKeyEvent(display, 'a', True, 0) == 1,
              "im-injected: injection refused");
    XSetICFocus(row.ic);
    CHECK(host_text_input_running(),
          "im-injected: injected keys held the start of text input back");
    ClientKeys client = {0};
    XSync(display, False);
    XEvent ev;
    while (XCheckIfEvent(display, &ev, anyKeyEventPredicate, NULL))
        client_note_key(&client, row.ic, &ev);
    CHECK(client_press_count(&client) == 3 && client.keys[0].keycode == 'a',
          "im-injected: the injected presses were not delivered as typed");
    XDestroyWindow(display, target);
    im_row_close(display, &row);
    return 1;
}

static void *hostSendsCommitsThread(void *result)
{
    *(Bool *) result = inputMethodHasActiveTextInput();
    return NULL;
}

/* A thread that drains SDL's queue converts keys and asks whether the host
 * sends commits for them. SDL3 allows its keyboard-focus and text-input
 * queries on the main thread only, so the answer is the library's own flag,
 * kept by the main thread, and does not depend on which window SDL has focused
 * at that moment. With the window hidden SDL has no focused window, yet the
 * context still owns running text input: that thread must keep seeing that.
 */
static int test_im_commit_flag_is_readable_off_main_thread(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window win = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(win != None, "im-thread-flag: window creation failed");
    XSelectInput(display, win, KeyPressMask | FocusChangeMask);
    CHECK(XMapWindow(display, win), "im-thread-flag: map failed");

    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "im-thread-flag: XOpenIM failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                       XNClientWindow, win, XNFocusWindow, win, NULL);
    CHECK(ic, "im-thread-flag: XCreateIC failed");
    XSetICFocus(ic);
    CHECK(host_text_input_running(),
          "im-thread-flag: host text input did not start on a shown window");

    Bool seen = False;
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, hostSendsCommitsThread, &seen) == 0,
          "im-thread-flag: thread creation failed");
    pthread_join(thread, NULL);
    CHECK(seen, "im-thread-flag: the other thread did not see text input");

    CHECK(XUnmapWindow(display, win), "im-thread-flag: unmap failed");
    CHECK(SDL_GetKeyboardFocus() == NULL,
          "im-thread-flag: hiding the window left a focused window");
    seen = False;
    CHECK(pthread_create(&thread, NULL, hostSendsCommitsThread, &seen) == 0,
          "im-thread-flag: second thread creation failed");
    pthread_join(thread, NULL);
    CHECK(seen, "im-thread-flag: the other thread asked SDL for the focus");

    XDestroyIC(ic);
    XCloseIM(im);
    XDestroyWindow(display, win);
    return 1;
}

static int test_input_methods(Display *display)
{
    XIM im = XOpenIM(display, NULL, NULL, NULL);
    CHECK(im, "XOpenIM failed");
    Window root = RootWindow(display, DefaultScreen(display));
    Window client = XCreateSimpleWindow(display, root, 0, 0, 120, 60, 0, 0, 0);
    Window focus = XCreateSimpleWindow(display, client, 1, 1, 20, 12, 0, 0, 0);
    CHECK(client != None && focus != None, "input method windows failed");

    XRectangle area = {.x = 2, .y = 3, .width = 48, .height = 18};
    XFontSet fontSet = (XFontSet) (uintptr_t) 0x1234;
    unsigned long foreground = 0x112233;
    unsigned long background = 0xffffffff;
    XIMCallback preeditStartCallback = {(XPointer) &preeditStartCount,
                                        test_preedit_start_done_callback};
    XIMCallback preeditDoneCallback = {(XPointer) &preeditDoneCount,
                                       test_preedit_start_done_callback};
    XIMCallback preeditDrawCallback = {NULL, test_preedit_draw_callback};
    XIMCallback preeditCaretCallback = {NULL, test_preedit_caret_callback};
    XVaNestedList preedit = XVaCreateNestedList(
        0, XNArea, &area, XNForeground, (XPointer) (uintptr_t) foreground,
        XNBackground, (XPointer) (uintptr_t) background, XNFontSet, fontSet,
        XNPreeditStartCallback, &preeditStartCallback, XNPreeditDoneCallback,
        &preeditDoneCallback, XNPreeditDrawCallback, &preeditDrawCallback,
        XNPreeditCaretCallback, &preeditCaretCallback, NULL);
    CHECK(preedit, "XVaCreateNestedList for preedit failed");
    XIC ic = XCreateIC(im, XNInputStyle, XIMPreeditArea | XIMStatusNothing,
                       XNClientWindow, client, XNFocusWindow, focus,
                       XNPreeditAttributes, preedit, NULL);
    CHECK(ic, "XCreateIC failed");

    XIMStyle style = 0;
    Window clientBack = None;
    Window focusBack = None;
    XRectangle areaBack = {0, 0, 0, 0};
    unsigned long foregroundBack = 0;
    unsigned long backgroundBack = 0;
    XFontSet fontSetBack = NULL;
    XVaNestedList preeditBack = XVaCreateNestedList(
        0, XNArea, &areaBack, XNForeground, &foregroundBack, XNBackground,
        &backgroundBack, XNFontSet, &fontSetBack, NULL);
    CHECK(preeditBack, "XVaCreateNestedList for preedit return failed");
    unsigned long filterEvents = 0;
    CHECK(!XGetICValues(ic, XNInputStyle, &style, XNClientWindow, &clientBack,
                        XNFocusWindow, &focusBack, XNPreeditAttributes,
                        preeditBack, XNFilterEvents, &filterEvents, NULL),
          "XGetICValues failed");
    CHECK(style == (XIMPreeditArea | XIMStatusNothing),
          "XGetICValues returned wrong style");
    CHECK(clientBack == client && focusBack == focus,
          "XGetICValues returned wrong client/focus windows");
    CHECK(areaBack.x == area.x && areaBack.y == area.y &&
              areaBack.width == area.width && areaBack.height == area.height,
          "XGetICValues returned wrong preedit area");
    CHECK(foregroundBack == foreground && backgroundBack == background,
          "XGetICValues returned wrong preedit colors");
    CHECK(fontSetBack == fontSet, "XGetICValues returned wrong font set");
    CHECK(filterEvents == (KeyPressMask | KeyReleaseMask),
          "XGetICValues returned wrong filter events");

    {
        /* xwpe creates an IC and immediately calls XmbLookupString without an
         * explicit XSetICFocus. Treat the first IC as focused so SDL text input
         * is live for that legacy pattern. SDL3 runs it on the window that
         * holds the host keyboard focus, so the client window takes it first.
         */
#ifdef LIBX11_COMPAT_SDL3
        CHECK(XMapWindow(display, client), "first IC client map failed");
        SDL_Window *sdlClient = GET_WINDOW_STRUCT(client)->sdlWindow;
        SDL_RaiseWindow(sdlClient);
        CHECK(SDL_GetKeyboardFocus() == sdlClient,
              "first IC client did not take the host keyboard focus");
        convert_focus_event(display, sdlClient, SDL_WINDOWEVENT_FOCUS_GAINED);
#endif
        SDL_Event textEvent;
        set_text_input_event(&textEvent, "u");
        XEvent out;
        CHECK(convertEvent(display, &textEvent, &out, True) == 0 &&
                  out.type == KeyPress && out.xkey.keycode == 0,
              "first XCreateIC did not enable IM text input");
        char buf[4] = {0};
        KeySym keysym = NoSymbol;
        Status status = XLookupNone;
        int n =
            XmbLookupString(ic, &out.xkey, buf, sizeof(buf), &keysym, &status);
        CHECK(
            n == 1 && buf[0] == 'u' && keysym == XK_u && status == XLookupBoth,
            "first XCreateIC auto-focus did not expose committed text");
    }

    GC preeditGc = XCreateGC(display, client, 0, NULL);
    CHECK(preeditGc, "preedit visibility GC creation failed");
    CHECK(XSetForeground(display, preeditGc, 0xffffffff),
          "preedit visibility white foreground failed");
    CHECK(XFillRectangle(display, client, preeditGc, 0, 0, 120, 60),
          "preedit visibility background fill failed");
    XFreeGC(display, preeditGc);

    XIMStyles *styles = NULL;
    CHECK(!XGetIMValues(im, XNQueryInputStyle, &styles, NULL) && styles,
          "XGetIMValues did not return input styles");
    Bool hasCallbackStyle = False;
    Bool hasServerDrawnStyle = False;
    for (unsigned short i = 0; i < styles->count_styles; i++) {
        if (styles->supported_styles[i] ==
            (XIMPreeditCallbacks | XIMStatusNothing)) {
            hasCallbackStyle = True;
        }
        if (styles->supported_styles[i] &
            (XIMPreeditArea | XIMPreeditPosition)) {
            hasServerDrawnStyle = True;
        }
    }
    XFree(styles);
    CHECK(hasCallbackStyle, "XIMPreeditCallbacks was not advertised");

    /* XGetIMValues must advertise the same styles XCreateIC accepts, including
     * the over-the-spot Area/Position styles served by the internal renderer,
     * so clients can actually select them.
     */
    CHECK(hasServerDrawnStyle,
          "over-the-spot (Area/Position) preedit styles were not advertised");

    XSetInputFocus(display, focus, RevertToNone, CurrentTime);
    XSelectInput(display, focus, KeyPressMask);
    {
        unsigned long blackBackground = 0;
        unsigned long whiteForeground = 0xffffffff;
        void *blackPreedit[] = {
            XNArea,       &area,
            XNForeground, (XPointer) (uintptr_t) whiteForeground,
            XNBackground, (XPointer) (uintptr_t) blackBackground,
            NULL};
        XIC blackBgIC =
            XCreateIC(im, XNInputStyle, XIMPreeditArea | XIMStatusNothing,
                      XNClientWindow, client, XNFocusWindow, focus,
                      XNPreeditAttributes, blackPreedit, NULL);
        CHECK(blackBgIC, "XCreateIC failed for black preedit background");
        preeditGc = XCreateGC(display, client, 0, NULL);
        CHECK(preeditGc, "black preedit GC creation failed");
        CHECK(XSetForeground(display, preeditGc, 0xffffffff),
              "black preedit white foreground failed");
        CHECK(XFillRectangle(display, client, preeditGc, 0, 0, 120, 60),
              "black preedit background fill failed");
        XFreeGC(display, preeditGc);
        XSetICFocus(blackBgIC);
        SDL_Event blackEdit;
        SDL_zero(blackEdit);
        blackEdit.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(blackEdit, "bg");
        XEvent blackIgnored;
        CHECK(convertEvent(display, &blackEdit, &blackIgnored, True) == -1,
              "black-background SDL_TEXTEDITING produced a committed X event");
        XImage *blackImage =
            XGetImage(display, client, area.x, area.y, area.width, area.height,
                      AllPlanes, ZPixmap);
        CHECK(blackImage, "black preedit XGetImage failed");
        unsigned long blackPixel = XGetPixel(blackImage, 1, 1);
        CHECK((blackPixel & 0x00ffffff) == 0,
              "black preedit background pixel was not honored");
        XDestroyImage(blackImage);
        XUnsetICFocus(blackBgIC);
        XDestroyIC(blackBgIC);
    }
    XSetICFocus(ic);
    preeditStartCount = 0;
    preeditDoneCount = 0;
    preeditDrawCount = 0;
    preeditCaretCount = 0;
    preeditCaretLastPos = -1;
    preeditDrawText[0] = '\0';
    SDL_Event editingEvent;
    SDL_zero(editingEvent);
    editingEvent.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(editingEvent, "zh");

    /* Caret sits between the two composed characters; it must be reported as
     * such, not snapped to the end of the preedit.
     */
    editingEvent.edit.start = 1;
    XEvent ignored;
    CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
          "SDL_TEXTEDITING should not produce a committed X event");
    CHECK(preeditDrawCount == 1 && strcmp(preeditDrawText, "zh") == 0,
          "SDL_TEXTEDITING did not reach XNPreeditDrawCallback");
    CHECK(preeditStartCount == 1 && preeditDoneCount == 0 &&
              preeditCaretCount == 1,
          "SDL_TEXTEDITING did not deliver preedit lifecycle callbacks");
    CHECK(preeditCaretLastPos == 1,
          "SDL_TEXTEDITING caret position not threaded from edit.start");
    XImage *preeditImage =
        XGetImage(display, client, area.x, area.y, area.width, area.height,
                  AllPlanes, ZPixmap);
    CHECK(preeditImage, "preedit visibility XGetImage failed");
    int darkPixels = 0;
    for (int py = 0; py < area.height; py++) {
        for (int px = 0; px < area.width; px++) {
            if ((XGetPixel(preeditImage, px, py) & 0x00ffffff) != 0x00ffffff)
                darkPixels++;
        }
    }
    XDestroyImage(preeditImage);
    CHECK(darkPixels > 0, "area-style preedit was not visibly drawn");
    {
        SDL_Event returnDuringPreedit;
        SDL_zero(returnDuringPreedit);
        returnDuringPreedit.type = SDL_KEYDOWN;
        returnDuringPreedit.key.windowID =
            SDL_GetWindowID(GET_WINDOW_STRUCT(client)->sdlWindow);
        XC_EVENT_SET_KEYSYM(&returnDuringPreedit, SDLK_RETURN);
        XC_EVENT_SET_KEYMOD(&returnDuringPreedit, 0);
        CHECK(convertEvent(display, &returnDuringPreedit, &ignored, True) == -1,
              "Return keydown escaped while preedit was active");

        SDL_Event commitAfterReturn;
        set_text_input_event(&commitAfterReturn, "z");
        XEvent committed;
        CHECK(
            convertEvent(display, &commitAfterReturn, &committed, True) == 0 &&
                committed.type == KeyPress && committed.xkey.keycode == 0,
            "preedit Return commit did not produce IM KeyPress");
        char commitBuf[4] = {0};
        KeySym commitKeysym = NoSymbol;
        Status commitStatus = XLookupNone;
        int commitLen =
            XmbLookupString(ic, &committed.xkey, commitBuf, sizeof(commitBuf),
                            &commitKeysym, &commitStatus);
        CHECK(commitLen == 1 && commitBuf[0] == 'z' && commitKeysym == XK_z &&
                  commitStatus == XLookupBoth,
              "preedit Return commit was not readable through XmbLookupString");
    }

    XIC switchIC =
        XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                  XNClientWindow, client, XNFocusWindow, focus, NULL);
    CHECK(switchIC, "XCreateIC failed for focus-switch IC");
    XSetICFocus(switchIC);
    CHECK(
        areaIsUniform(display, client, area.x, area.y, area.width, area.height),
        "focus switch did not clear old preedit");
    CHECK(preeditDoneCount == 1, "focus switch did not finish old preedit");
    XDestroyIC(switchIC);
    XSetICFocus(ic);
    Window replacementClient =
        XCreateSimpleWindow(display, root, 0, 0, 120, 60, 0, 0, 0);
    CHECK(replacementClient != None, "replacement IM client creation failed");
    CHECK(XMapWindow(display, replacementClient),
          "replacement IM client map failed");
    CHECK(!XSetICValues(ic, XNClientWindow, replacementClient, NULL),
          "XSetICValues failed for replacement IM client");
    {
        XIC ic2 =
            XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                      XNClientWindow, client, XNFocusWindow, focus, NULL);
        CHECK(ic2, "XCreateIC failed for second IC");

        /* Modifying a non-focused IC must not disable text input for the
         * currently focused IC
         */
        CHECK(!XSetICValues(ic2, XNClientWindow, replacementClient, NULL),
              "XSetICValues failed for second IC client window");

        /* Verify that text input still works on the focused IC: ASCII keydown
         * is delivered raw, and the paired SDL_TEXTINPUT is suppressed.
         */
        SDL_Event keyEvent;
        SDL_zero(keyEvent);
        keyEvent.type = SDL_KEYDOWN;
        keyEvent.key.windowID =
            SDL_GetWindowID(GET_WINDOW_STRUCT(client)->sdlWindow);
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_a);
        XC_EVENT_SET_KEYMOD(&keyEvent, 0);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "setting client window on a non-focused IC disabled active IM "
              "text input");
        SDL_Event duplicateText;
        set_text_input_event(&duplicateText, "a");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == -1,
              "duplicate ASCII SDL_TEXTINPUT survived non-focused IC change");
        XDestroyIC(ic2);
    }
    {
        SDL_Event keyEvent;
        SDL_zero(keyEvent);
        keyEvent.type = SDL_KEYDOWN;
        keyEvent.key.windowID =
            SDL_GetWindowID(GET_WINDOW_STRUCT(client)->sdlWindow);
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_a);
        XC_EVENT_SET_KEYMOD(&keyEvent, 0);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0 &&
                  ignored.type == KeyPress && ignored.xkey.keycode == SDLK_a,
              "plain ASCII SDL_KEYDOWN under IC focus was not delivered raw");
        SDL_Event duplicateText;
        set_text_input_event(&duplicateText, "a");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == -1,
              "duplicate ASCII SDL_TEXTINPUT was not suppressed after raw key");
        set_text_input_event(&duplicateText, "a");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == 0 &&
                  ignored.type == KeyPress && ignored.xkey.keycode == 0,
              "repeated ASCII SDL_TEXTINPUT was suppressed after duplicate");
        char repeatedBuf[4] = {0};
        KeySym repeatedKeysym = NoSymbol;
        Status repeatedStatus = XLookupNone;
        CHECK(
            XmbLookupString(ic, &ignored.xkey, repeatedBuf, sizeof(repeatedBuf),
                            &repeatedKeysym, &repeatedStatus) == 1 &&
                repeatedBuf[0] == 'a' && repeatedKeysym == XK_a &&
                repeatedStatus == XLookupBoth,
            "repeated ASCII SDL_TEXTINPUT did not commit text");

        set_text_input_event(&duplicateText, "b");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == 0 &&
                  ignored.type == KeyPress && ignored.xkey.keycode == 0,
              "leading ASCII SDL_TEXTINPUT did not commit text");
        char leadingBuf[4] = {0};
        KeySym leadingKeysym = NoSymbol;
        Status leadingStatus = XLookupNone;
        CHECK(XmbLookupString(ic, &ignored.xkey, leadingBuf, sizeof(leadingBuf),
                              &leadingKeysym, &leadingStatus) == 1 &&
                  leadingBuf[0] == 'b' && leadingKeysym == XK_b &&
                  leadingStatus == XLookupBoth,
              "leading ASCII SDL_TEXTINPUT was not readable");
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_b);
        XC_EVENT_SET_KEYMOD(&keyEvent, 0);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "matching keydown after ASCII SDL_TEXTINPUT was not suppressed");

        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_1);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_SHIFT);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0 &&
                  ignored.type == KeyPress && ignored.xkey.keycode == SDLK_1,
              "shifted ASCII SDL_KEYDOWN under IC focus was not delivered raw");
        set_text_input_event(&duplicateText, "!");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == -1,
              "duplicate shifted ASCII SDL_TEXTINPUT was not suppressed");

        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_a);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_CAPS);
        CHECK(
            convertEvent(display, &keyEvent, &ignored, True) == 0 &&
                ignored.type == KeyPress && ignored.xkey.keycode == SDLK_a,
            "CapsLock ASCII SDL_KEYDOWN under IC focus was not delivered raw");
        set_text_input_event(&duplicateText, "A");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == -1,
              "duplicate CapsLock ASCII SDL_TEXTINPUT was not suppressed");

        XC_EVENT_SET_KEYMOD(&keyEvent, 0);

        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_KP_1);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "keypad SDL_KEYDOWN under IC focus produced duplicate KeyPress");

        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_KP_LEFTPAREN);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "keypad punctuation under IC focus produced duplicate KeyPress");

        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_a);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "ASCII keydown before suppressed key was not delivered raw");
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_KP_1);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "keypad key after raw ASCII was not suppressed");
        set_text_input_event(&duplicateText, "a");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == -1,
              "raw ASCII duplicate marker was suppressed from the ring");

        /* Non-ASCII printable keys also arrive as SDL_TEXTINPUT, so their raw
         * keydown must be suppressed too (Latin-1 and arbitrary Unicode).
         */
        XC_EVENT_SET_KEYSYM(&keyEvent, 0xe9); /* Latin-1 e-acute */
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "Latin-1 SDL_KEYDOWN under IC focus produced duplicate KeyPress");

        XC_EVENT_SET_KEYSYM(&keyEvent, 0x4e2d); /* CJK codepoint */
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "Unicode SDL_KEYDOWN under IC focus produced duplicate KeyPress");

        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_RETURN);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "non-text SDL_KEYDOWN under IC focus was suppressed");

        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_KP_ENTER);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "keypad Enter under IC focus was suppressed");

        /* Option as Meta (the opt-in): Option-f on macOS is one KeyPress with
         * Mod1Mask, and the composed commit for the same press must not arrive
         * as a second KeyPress.
         */
        SDL_Event chordText;
        libx11CompatForceOptionPolicyForTest(1);
        libx11CompatSetOptionAsMeta(LIBX11_COMPAT_OPTION_META_LEFT |
                                    LIBX11_COMPAT_OPTION_META_RIGHT);
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_f);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_ALT);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0 &&
                  ignored.type == KeyPress && ignored.xkey.keycode == SDLK_f &&
                  (ignored.xkey.state & Mod1Mask),
              "Alt chord SDL_KEYDOWN was not delivered with Mod1Mask");
        set_text_input_event(&chordText, "\xc6\x92");
        CHECK(convertEvent(display, &chordText, &ignored, True) == -1,
              "Alt chord commit was delivered as a second KeyPress");
        /* The window is one commit wide: the next commit is real text. */
        set_text_input_event(&chordText, "\xc6\x92");
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0 &&
                  ignored.type == KeyPress && ignored.xkey.keycode == 0,
              "text commit after an Alt chord was dropped");

        /* A stale chord flag must not eat commits after a later key. */
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_ALT);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "second Alt chord SDL_KEYDOWN was not delivered");
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_a);
        XC_EVENT_SET_KEYMOD(&keyEvent, 0);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "plain key after an Alt chord was not delivered");
        set_text_input_event(&chordText, "\xc3\xa5");
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0 &&
                  ignored.xkey.keycode == 0,
              "commit after chord and plain key was dropped");

        /* A key up ends the chord's window too: the next commit is text. */
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_f);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_ALT);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "Alt chord SDL_KEYDOWN before a key up was not delivered");
        keyEvent.type = SDL_KEYUP;
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0 &&
                  ignored.type == KeyRelease,
              "Alt chord SDL_KEYUP was not delivered");
        keyEvent.type = SDL_KEYDOWN;
        set_text_input_event(&chordText, "\xc6\x92");
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0 &&
                  ignored.xkey.keycode == 0,
              "commit after an Alt chord key up was dropped");

        /* Ctrl and Cmd chords never arm the drop. */
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_f);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_ALT | KMOD_CTRL);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "Ctrl+Alt chord SDL_KEYDOWN was not delivered");
        set_text_input_event(&chordText, "\xc6\x92");
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0,
              "Ctrl+Alt chord armed the commit drop");
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_ALT | KMOD_GUI);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "Cmd+Alt chord SDL_KEYDOWN was not delivered");
        set_text_input_event(&chordText, "\xc6\x92");
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0,
              "Cmd+Alt chord armed the commit drop");

        /* A Return that finalizes a composition ends the chord's window before
         * the preedit shortcut returns: the commit it produces is text, not the
         * chord's duplicate.
         */
        SDL_Event composing;
        SDL_zero(composing);
        composing.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(composing, "ni");
        CHECK(convertEvent(display, &composing, &ignored, True) == -1,
              "preedit for the Return under preedit case was committed");
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_f);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_ALT);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0,
              "Alt chord SDL_KEYDOWN under preedit was not delivered");
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_RETURN);
        XC_EVENT_SET_KEYMOD(&keyEvent, 0);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "Return under preedit was delivered as a KeyPress");
        set_text_input_event(&chordText, "ni");
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0 &&
                  ignored.xkey.keycode == 0,
              "Return under preedit left the chord drop armed");

        /* Option composes by default: the commit is the one event, with no
         * Mod1Mask, so a layout that types "@" on Option-l stays usable. The
         * platform queues the commit with the keydown; the test queues it the
         * same way.
         */
        libx11CompatSetOptionAsMeta(0);
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_l);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_LALT);
        set_text_input_event(&chordText, "@");
        SDL_PushEvent(&chordText);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "Option-l with a queued commit was delivered as a KeyPress");
        SDL_FlushEvent(SDL_TEXTINPUT);
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0 &&
                  ignored.type == KeyPress && ignored.xkey.keycode == 0 &&
                  !(ignored.xkey.state & Mod1Mask),
              "the commit of Option-l was not delivered without Mod1Mask");
        /* With no commit queued the chord is delivered as it always was. */
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0 &&
                  ignored.xkey.keycode == SDLK_l &&
                  (ignored.xkey.state & Mod1Mask),
              "Option-l with no commit queued was not delivered");

        /* Option as Meta on the left only: the left key is Meta-l and drops
         * the commit, the right key keeps composing.
         */
        libx11CompatSetOptionAsMeta(LIBX11_COMPAT_OPTION_META_LEFT);
        set_text_input_event(&chordText, "@");
        SDL_PushEvent(&chordText);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == 0 &&
                  ignored.xkey.keycode == SDLK_l &&
                  (ignored.xkey.state & Mod1Mask),
              "left Option as Meta did not deliver Meta-l");
        SDL_FlushEvent(SDL_TEXTINPUT);
        CHECK(convertEvent(display, &chordText, &ignored, True) == -1,
              "left Option as Meta delivered the commit as well");
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_RALT);
        set_text_input_event(&chordText, "@");
        SDL_PushEvent(&chordText);
        CHECK(convertEvent(display, &keyEvent, &ignored, True) == -1,
              "right Option kept Meta when only the left one was asked");
        SDL_FlushEvent(SDL_TEXTINPUT);
        CHECK(convertEvent(display, &chordText, &ignored, True) == 0 &&
                  ignored.xkey.keycode == 0,
              "the commit of the right Option was not delivered");

        /* The retrieval paths drain SDL's queue into their own batch before
         * converting, so the commit of the keydown is no longer in SDL's queue
         * when the keydown is converted. Each path must still deliver the
         * Option keypress as the one commit.
         */
        libx11CompatSetOptionAsMeta(0);
        XC_EVENT_SET_KEYSYM(&keyEvent, SDLK_l);
        XC_EVENT_SET_KEYMOD(&keyEvent, KMOD_LALT);
        XEvent batched;
        for (int path = 0; path < 3; path++) {
            while (XCheckTypedEvent(display, KeyPress, &batched))
                ;
            SDL_PushEvent(&keyEvent);
            set_text_input_event(&chordText, "@");
            SDL_PushEvent(&chordText);
            if (path == 0)
                CHECK(XCheckTypedEvent(display, KeyPress, &batched) &&
                          batched.xkey.keycode == 0 &&
                          !(batched.xkey.state & Mod1Mask),
                      "XCheckTypedEvent delivered the Option keydown "
                      "before its commit");
            else if (path == 1) {
                XPending(display);
                CHECK(XCheckTypedEvent(display, KeyPress, &batched) &&
                          batched.xkey.keycode == 0 &&
                          !(batched.xkey.state & Mod1Mask),
                      "XPending delivered the Option keydown before its "
                      "commit");
            } else
                CHECK(XCheckIfEvent(display, &batched, anyKeyPressPredicate,
                                    NULL) &&
                          batched.xkey.keycode == 0 &&
                          !(batched.xkey.state & Mod1Mask),
                      "XCheckIfEvent delivered the Option keydown before its "
                      "commit");
            CHECK(!XCheckTypedEvent(display, KeyPress, &batched),
                  "the Option commit was delivered twice");
        }

        /* The text behind a later key belongs to that key, not to the Option
         * keydown ahead of it: the chord has no commit of its own and stays a
         * chord, and the later key is delivered once (its text is the
         * duplicate of its own raw keydown).
         */
        while (XCheckTypedEvent(display, KeyPress, &batched))
            ;
        SDL_PushEvent(&keyEvent);
        SDL_Event laterKey = keyEvent;
        XC_EVENT_SET_KEYSYM(&laterKey, SDLK_a);
        XC_EVENT_SET_KEYMOD(&laterKey, 0);
        SDL_PushEvent(&laterKey);
        set_text_input_event(&chordText, "a");
        SDL_PushEvent(&chordText);
        XPending(display);
        CHECK(XCheckTypedEvent(display, KeyPress, &batched) &&
                  batched.xkey.keycode == SDLK_l &&
                  (batched.xkey.state & Mod1Mask),
              "Option keydown lost its chord to the text of a later key");
        CHECK(XCheckTypedEvent(display, KeyPress, &batched) &&
                  batched.xkey.keycode == SDLK_a,
              "the later key was not delivered once");
        CHECK(!XCheckTypedEvent(display, KeyPress, &batched),
              "the later key produced an extra KeyPress");

        /* The same rule on SDL's live queue, read by XNextEvent one event at a
         * time: Option keyup, a plain key and its commit are queued behind the
         * Option keydown, and that commit belongs to the plain key. A batch
         * converted before leaves no tail behind for a lone keydown. XNextEvent
         * returns whatever is first, so nothing of any type may be left over
         * from earlier checks, converted or not.
         */
        while (XPending(display))
            XNextEvent(display, &batched);
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
        SDL_PushEvent(&keyEvent);
        SDL_Event optionUp = keyEvent;
        optionUp.type = SDL_KEYUP;
        SDL_PushEvent(&optionUp);
        SDL_PushEvent(&laterKey);
        set_text_input_event(&chordText, "a");
        SDL_PushEvent(&chordText);
        XNextEvent(display, &batched);
        CHECK(batched.type == KeyPress && batched.xkey.keycode == SDLK_l &&
                  (batched.xkey.state & Mod1Mask),
              "XNextEvent lost the Option chord to the commit of a later key");
        while (XPending(display))
            XNextEvent(display, &batched);
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
        SDL_PushEvent(&keyEvent);
        XNextEvent(display, &batched);
        CHECK(batched.type == KeyPress && batched.xkey.keycode == SDLK_l &&
                  (batched.xkey.state & Mod1Mask),
              "a lone Option keydown after a batch saw a stale commit");

        /* A drained batch that holds neither key nor text behind the keydown
         * (only a mouse motion) decides nothing: the commit is looked for in
         * SDL's live queue next.
         */
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
        SDL_Event motionBehind;
        SDL_zero(motionBehind);
        motionBehind.type = SDL_MOUSEMOTION;
        set_text_input_event(&chordText, "@");
        SDL_PushEvent(&chordText);
        CHECK(convertEventBehind(display, &keyEvent, &batched, True,
                                 &motionBehind, 1) == -1,
              "a batch with no key or text hid the live commit of an Option "
              "keydown");
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
        CHECK(convertEventBehind(display, &keyEvent, &batched, True,
                                 &motionBehind, 1) == 0,
              "an Option keydown with no commit anywhere was suppressed");

        /* The live queue is searched whole: unrelated events between the
         * keydown and its commit do not hide the commit.
         */
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
        for (int i = 0; i < 20; i++)
            SDL_PushEvent(&motionBehind);
        set_text_input_event(&chordText, "@");
        SDL_PushEvent(&chordText);
        CHECK(convertEvent(display, &keyEvent, &batched, True) == -1,
              "20 queued events hid the commit of an Option keydown");
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);

        /* A non-empty composition behind a composing Option key is a dead-key
         * chord: the platform owns the press, no Mod1Mask KeyPress. An empty
         * one only clears marked text and is skipped.
         */
        SDL_Event editing;
        SDL_zero(editing);
        editing.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(editing, "\xc2\xb4");
        SDL_PushEvent(&editing);
        CHECK(convertEvent(display, &keyEvent, &batched, True) == -1,
              "a dead-key composition behind Option left a Meta KeyPress");
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
        XC_SET_EDITING_EVENT(editing, "");
        SDL_PushEvent(&editing);
        CHECK(convertEvent(display, &keyEvent, &batched, True) == 0 &&
                  (batched.xkey.state & Mod1Mask),
              "an empty composition swallowed the Option chord");
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);

        /* The environment variable is read in any letter case. */
        setenv("LIBX11_COMPAT_OPTION_AS_META", "Both", 1);
        CHECK(optionAsMetaSidesFromEnv() == (LIBX11_COMPAT_OPTION_META_LEFT |
                                             LIBX11_COMPAT_OPTION_META_RIGHT),
              "LIBX11_COMPAT_OPTION_AS_META=Both was not read as both");
        setenv("LIBX11_COMPAT_OPTION_AS_META", "LEFT", 1);
        CHECK(optionAsMetaSidesFromEnv() == LIBX11_COMPAT_OPTION_META_LEFT,
              "LIBX11_COMPAT_OPTION_AS_META=LEFT was not read as left");
        setenv("LIBX11_COMPAT_OPTION_AS_META", "lft", 1);
        CHECK(optionAsMetaSidesFromEnv() == 0,
              "a typo in LIBX11_COMPAT_OPTION_AS_META was not none");
        unsetenv("LIBX11_COMPAT_OPTION_AS_META");

        /* Off macOS the Option policy does not apply: the Alt chord is a
         * KeyPress with Mod1Mask and the backend's text is not touched.
         */
        libx11CompatForceOptionPolicyForTest(0);
        while (XCheckTypedEvent(display, KeyPress, &batched))
            ;
        SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
        SDL_PushEvent(&keyEvent);
        set_text_input_event(&chordText, "@");
        SDL_PushEvent(&chordText);
        XPending(display);
        CHECK(XCheckTypedEvent(display, KeyPress, &batched) &&
                  batched.xkey.keycode == SDLK_l &&
                  (batched.xkey.state & Mod1Mask),
              "off macOS the Alt chord lost its Mod1Mask KeyPress");
        CHECK(XCheckTypedEvent(display, KeyPress, &batched) &&
                  batched.xkey.keycode == 0,
              "off macOS the backend text was dropped");
        libx11CompatForceOptionPolicyForTest(-1);
        libx11CompatSetOptionAsMeta(0);
    }
    XSelectInput(display, focus, KeyPressMask);
    {
        SDL_Event selectedKeyEvent;
        SDL_zero(selectedKeyEvent);
        selectedKeyEvent.type = SDL_KEYDOWN;
        selectedKeyEvent.key.windowID =
            SDL_GetWindowID(GET_WINDOW_STRUCT(client)->sdlWindow);
        XC_EVENT_SET_KEYSYM(&selectedKeyEvent, SDLK_a);
        XC_EVENT_SET_KEYMOD(&selectedKeyEvent, 0);
        CHECK(convertEvent(display, &selectedKeyEvent, &ignored, True) == 0,
              "XSelectInput disabled active IM text input");
        SDL_Event duplicateText;
        set_text_input_event(&duplicateText, "a");
        CHECK(convertEvent(display, &duplicateText, &ignored, True) == -1,
              "XSelectInput left duplicate ASCII text input active");
    }
    XSetICFocus(ic);
    while (XCheckTypedEvent(display, KeyRelease, &ignored))
        ;
    for (int i = 0; i < 4; i++) {
        SDL_Event textEvent;
        set_text_input_event(&textEvent, "z");
        SDL_PushEvent(&textEvent);
        XEvent out;
        CHECK(
            next_typed_event(display, KeyPress, &out) && out.xkey.keycode == 0,
            "SDL_TEXTINPUT under IC focus did not produce IM KeyPress");
        if (i == 0) {
            CHECK(areaIsUniform(display, client, area.x, area.y, area.width,
                                area.height),
                  "commit did not clear visible preedit area");
        }
        Status lookupStatus = XLookupNone;
        KeySym keysym = NoSymbol;
        if (i == 0) {
            char buf[4] = {0};
            int n = Xutf8LookupString(ic, &out.xkey, buf, sizeof(buf), &keysym,
                                      &lookupStatus);
            CHECK(n == 1 && buf[0] == 'z' && keysym == XK_z &&
                      lookupStatus == XLookupBoth,
                  "Xutf8LookupString did not return focused SDL text");
        } else if (i == 1) {
            char buf[4] = {0};
            int n = XmbLookupString(ic, &out.xkey, buf, sizeof(buf), &keysym,
                                    &lookupStatus);
            CHECK(n == 1 && buf[0] == 'z' && keysym == XK_z &&
                      lookupStatus == XLookupBoth,
                  "XmbLookupString did not return focused SDL text");
        } else if (i == 2) {
            wchar_t buf[4] = {0};
            int n =
                XwcLookupString(ic, &out.xkey, buf, 4, &keysym, &lookupStatus);
            CHECK(n == 1 && buf[0] == L'z' && keysym == XK_z &&
                      lookupStatus == XLookupBoth,
                  "XwcLookupString did not return focused SDL text");
        } else {
            /* Clients reading the commit with the simple 8-bit XLookupString
             * (as Mosaic's URL field does) must also get the text.
             */
            char buf[4] = {0};
            int n = XLookupString(&out.xkey, buf, sizeof(buf), &keysym, NULL);
            CHECK(n == 1 && buf[0] == 'z' && keysym == XK_z,
                  "XLookupString did not return focused SDL text");
        }
    }
    {
        /* XLookupString into a buffer too small for the commit must copy the
         * prefix without consuming, so a retry with a larger buffer recovers
         * the whole text instead of dropping the remainder.
         */
        SDL_Event textEvent;
        set_text_input_event(&textEvent, "ab");
        SDL_PushEvent(&textEvent);
        XEvent out;
        CHECK(
            next_typed_event(display, KeyPress, &out) && out.xkey.keycode == 0,
            "two-char SDL_TEXTINPUT did not produce IM KeyPress");
        char small[1];
        KeySym ks = NoSymbol;
        int n = XLookupString(&out.xkey, small, 1, &ks, NULL);
        CHECK(n == 1 && small[0] == 'a',
              "XLookupString did not return the truncated prefix");
        char full[4] = {0};
        n = XLookupString(&out.xkey, full, sizeof(full), &ks, NULL);
        CHECK(n == 2 && full[0] == 'a' && full[1] == 'b',
              "XLookupString lost committed text after a truncated read");
    }
    {
        SDL_Event textEvent;
        set_text_input_event(&textEvent, "\xe4\xb8\xad");
        SDL_PushEvent(&textEvent);
        XEvent out;
        CHECK(
            next_typed_event(display, KeyPress, &out) && out.xkey.keycode == 0,
            "wide-overflow SDL_TEXTINPUT did not produce IM KeyPress");
        wchar_t small[1] = {0};
        Status overflowStatus = XLookupNone;
        KeySym overflowKeysym = NoSymbol;
        int needed = XwcLookupString(ic, &out.xkey, small, 0, &overflowKeysym,
                                     &overflowStatus);
        CHECK(needed == 1 && overflowStatus == XBufferOverflow,
              "XwcLookupString did not report wide overflow");
        wchar_t retry[2] = {0};
        int got = XwcLookupString(ic, &out.xkey, retry, 2, &overflowKeysym,
                                  &overflowStatus);
        CHECK(got == 1 && retry[0] == (wchar_t) 0x4e2d &&
                  overflowKeysym == NoSymbol && overflowStatus == XLookupChars,
              "XwcLookupString lost pending text after overflow");
    }
    for (int i = 0; i < 2; i++) {
        SDL_Event textEvent;
        set_text_input_event(&textEvent, "\xe4\xb8\xad");
        SDL_PushEvent(&textEvent);
        XEvent out;
        CHECK(
            next_typed_event(display, KeyPress, &out) && out.xkey.keycode == 0,
            "CJK SDL_TEXTINPUT under IC focus did not produce IM KeyPress");
        Status lookupStatus = XLookupNone;
        KeySym keysym = NoSymbol;
        if (i == 0) {
            char buf[8] = {0};
            int n = Xutf8LookupString(ic, &out.xkey, buf, sizeof(buf), &keysym,
                                      &lookupStatus);
            CHECK(n == 3 && memcmp(buf, "\xe4\xb8\xad", 3) == 0 &&
                      keysym == NoSymbol && lookupStatus == XLookupChars,
                  "Xutf8LookupString did not return focused CJK SDL text");
        } else {
            wchar_t buf[4] = {0};
            int n =
                XwcLookupString(ic, &out.xkey, buf, 4, &keysym, &lookupStatus);
            CHECK(n == 1 && buf[0] == (wchar_t) 0x4e2d && keysym == NoSymbol &&
                      lookupStatus == XLookupChars,
                  "XwcLookupString did not return focused CJK SDL text");
        }
    }
    {
        /* drainSdlEventsToPutBack converts a whole SDL batch into put-back
         * KeyPress events before the client looks any commit up. Each commit is
         * bound to its event by id, so a batch must not collapse into the last
         * commit; reproduce that batch conversion here.
         */
        SDL_Event firstText, secondText;
        set_text_input_event(&firstText, "a");
        set_text_input_event(&secondText, "b");
        XEvent firstOut, secondOut;
        CHECK(convertEvent(display, &firstText, &firstOut, True) == 0 &&
                  convertEvent(display, &secondText, &secondOut, True) == 0,
              "batched SDL_TEXTINPUT conversion failed");
        char buf[4] = {0};
        Status batchStatus = XLookupNone;
        KeySym batchKeysym = NoSymbol;
        int n = Xutf8LookupString(ic, &firstOut.xkey, buf, sizeof(buf),
                                  &batchKeysym, &batchStatus);
        CHECK(n == 1 && buf[0] == 'a',
              "batched IM commits collapsed: first commit lost");
        buf[0] = '\0';
        n = Xutf8LookupString(ic, &secondOut.xkey, buf, sizeof(buf),
                              &batchKeysym, &batchStatus);
        CHECK(n == 1 && buf[0] == 'b',
              "batched IM commits collapsed: second commit wrong");
    }
    {
        /* Event scans (XCheckWindowEvent and friends) can hand the client a
         * later IM commit before an earlier one. Each commit is bound to its
         * event by id, so an out-of-order lookup must still fetch its own text;
         * a plain FIFO would return them swapped.
         */
        SDL_Event firstText, secondText;
        set_text_input_event(&firstText, "p");
        set_text_input_event(&secondText, "q");
        XEvent firstOut, secondOut;
        CHECK(convertEvent(display, &firstText, &firstOut, True) == 0 &&
                  convertEvent(display, &secondText, &secondOut, True) == 0,
              "out-of-order IM conversion failed");
        char buf[4] = {0};
        Status st = XLookupNone;
        KeySym ks = NoSymbol;
        int n =
            Xutf8LookupString(ic, &secondOut.xkey, buf, sizeof(buf), &ks, &st);
        CHECK(n == 1 && buf[0] == 'q',
              "out-of-order IM lookup fetched the wrong commit");
        buf[0] = '\0';
        n = Xutf8LookupString(ic, &firstOut.xkey, buf, sizeof(buf), &ks, &st);
        CHECK(n == 1 && buf[0] == 'p',
              "out-of-order IM lookup lost the earlier commit");
    }
    XUnsetICFocus(ic);

    XIC callbackIC =
        XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                  XNClientWindow, client, XNFocusWindow, focus,
                  XNPreeditAttributes, preedit, NULL);
    CHECK(callbackIC, "XCreateIC failed for XIMPreeditCallbacks");
    XSetICFocus(callbackIC);
    preeditStartCount = 0;
    preeditDoneCount = 0;
    preeditDrawCount = 0;
    preeditCaretCount = 0;
    preeditDrawText[0] = '\0';
    SDL_zero(editingEvent);
    editingEvent.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(editingEvent, "xy");
    CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
          "callback-style SDL_TEXTEDITING produced a committed X event");
    CHECK(preeditStartCount == 1 && preeditDrawCount == 1 &&
              preeditCaretCount == 1 && strcmp(preeditDrawText, "xy") == 0,
          "callback-style IC did not receive visible preedit callbacks");
    SDL_Event commitEvent;
    set_text_input_event(&commitEvent, "x");
    CHECK(convertEvent(display, &commitEvent, &ignored, True) != -1 &&
              ignored.type == KeyPress,
          "callback-style SDL_TEXTINPUT did not commit through XIM");
    CHECK(preeditDoneCount == 1, "commit did not finish active preedit");
    Status callbackStatus = XLookupNone;
    KeySym callbackKeysym = NoSymbol;
    char callbackBuf[4] = {0};
    int callbackLen = Xutf8LookupString(callbackIC, &ignored.xkey, callbackBuf,
                                        sizeof(callbackBuf), &callbackKeysym,
                                        &callbackStatus);
    CHECK(callbackLen == 1 && callbackBuf[0] == 'x' && callbackKeysym == XK_x &&
              callbackStatus == XLookupBoth,
          "callback-style committed text was not available to lookup");

    /* A plain commit with no preedit in progress (events.c still clears preedit
     * with an empty string first) must not emit a spurious empty draw callback.
     */
    int drawBeforePlainCommit = preeditDrawCount;
    SDL_Event plainCommit;
    set_text_input_event(&plainCommit, "y");
    CHECK(convertEvent(display, &plainCommit, &ignored, True) != -1 &&
              ignored.type == KeyPress,
          "plain callback-style SDL_TEXTINPUT did not commit through XIM");
    CHECK(preeditDrawCount == drawBeforePlainCommit,
          "plain commit fired a spurious empty preedit draw callback");
    callbackStatus = XLookupNone;
    callbackBuf[0] = '\0';
    callbackLen = Xutf8LookupString(callbackIC, &ignored.xkey, callbackBuf,
                                    sizeof(callbackBuf), &callbackKeysym,
                                    &callbackStatus);
    CHECK(callbackLen == 1 && callbackBuf[0] == 'y',
          "plain callback-style commit text was not available to lookup");
    XUnsetICFocus(callbackIC);
    XDestroyIC(callbackIC);

    {
        /* A preedit callback that destroys its own IC must not recurse, double
         * free, or fire later callbacks. With the reentrancy and focus guards
         * the draw callback runs exactly once and the caret callback, which
         * would deref the freed IC, never runs.
         */
        reentrantDrawCount = 0;
        reentrantCaretCount = 0;
        reentrantDestroyOnDraw = True;
        XIMCallback reDraw = {NULL, test_preedit_reentrant_draw_callback};
        XIMCallback reCaret = {NULL, test_preedit_reentrant_caret_callback};
        XVaNestedList rePreedit =
            XVaCreateNestedList(0, XNPreeditDrawCallback, &reDraw,
                                XNPreeditCaretCallback, &reCaret, NULL);
        CHECK(rePreedit, "XVaCreateNestedList for reentrant preedit failed");
        XIC reIC =
            XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                      XNClientWindow, client, XNFocusWindow, focus,
                      XNPreeditAttributes, rePreedit, NULL);
        CHECK(reIC, "XCreateIC failed for reentrant IC");
        XFree(rePreedit);
        reentrantIC = reIC;
        XSetICFocus(reIC);
        SDL_zero(editingEvent);
        editingEvent.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(editingEvent, "z");
        CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
              "reentrant SDL_TEXTEDITING produced a committed X event");
        CHECK(reentrantDrawCount == 1,
              "reentrant draw callback did not fire exactly once");
        CHECK(reentrantCaretCount == 0,
              "caret callback ran after the IC was destroyed mid-draw");
        reentrantIC = NULL;
        reentrantDestroyOnDraw = False;
    }

    {
        /* Same reentrant destruction, but while XDestroyIC itself clears active
         * preedit through inputMethodUnsetFocus.
         */
        reentrantDrawCount = 0;
        reentrantCaretCount = 0;
        reentrantDestroyOnDraw = False;
        XIMCallback reDraw = {NULL, test_preedit_reentrant_draw_callback};
        XIMCallback reCaret = {NULL, test_preedit_reentrant_caret_callback};
        XVaNestedList rePreedit =
            XVaCreateNestedList(0, XNPreeditDrawCallback, &reDraw,
                                XNPreeditCaretCallback, &reCaret, NULL);
        CHECK(rePreedit,
              "XVaCreateNestedList for teardown reentrant preedit failed");
        XIC reIC =
            XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                      XNClientWindow, client, XNFocusWindow, focus,
                      XNPreeditAttributes, rePreedit, NULL);
        CHECK(reIC, "XCreateIC failed for teardown reentrant IC");
        XFree(rePreedit);
        reentrantIC = reIC;
        XSetICFocus(reIC);
        SDL_zero(editingEvent);
        editingEvent.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(editingEvent, "w");
        CHECK(
            convertEvent(display, &editingEvent, &ignored, True) == -1,
            "teardown reentrant SDL_TEXTEDITING produced a committed X event");
        CHECK(reentrantDrawCount == 1 && reentrantCaretCount == 1,
              "teardown reentrant IC did not enter active preedit");
        reentrantDestroyOnDraw = True;
        XDestroyIC(reIC);
        CHECK(reentrantDrawCount == 2,
              "teardown reentrant draw callback did not fire exactly once");
        CHECK(reentrantCaretCount == 1,
              "caret callback ran after the IC was destroyed during teardown");
        reentrantIC = NULL;
        reentrantDestroyOnDraw = False;
    }

    {
        /* Destroying an IC with active preedit must still fire the done
         * callback so a callback client's start/done stay balanced; the caret
         * is skipped during teardown.
         */
        int balanceStart = 0;
        int balanceDone = 0;
        XIMCallback balanceStartCb = {(XPointer) &balanceStart,
                                      test_preedit_start_done_callback};
        XIMCallback balanceDoneCb = {(XPointer) &balanceDone,
                                     test_preedit_start_done_callback};
        XIMCallback balanceDrawCb = {NULL, test_preedit_draw_callback};
        XVaNestedList balancePreedit = XVaCreateNestedList(
            0, XNPreeditStartCallback, &balanceStartCb, XNPreeditDoneCallback,
            &balanceDoneCb, XNPreeditDrawCallback, &balanceDrawCb, NULL);
        CHECK(balancePreedit, "XVaCreateNestedList for balance preedit failed");
        XIC balanceIC =
            XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                      XNClientWindow, client, XNFocusWindow, focus,
                      XNPreeditAttributes, balancePreedit, NULL);
        CHECK(balanceIC, "XCreateIC failed for balance IC");
        XFree(balancePreedit);
        XSetICFocus(balanceIC);
        SDL_zero(editingEvent);
        editingEvent.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(editingEvent, "ab");
        CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
              "balance SDL_TEXTEDITING produced a committed X event");
        CHECK(balanceStart == 1 && balanceDone == 0,
              "balance preedit start did not fire or done fired early");
        XDestroyIC(balanceIC);
        CHECK(balanceDone == 1,
              "destroying an IC mid-preedit did not fire the done callback");
    }

    {
        /* Focus switch where the outgoing IC's done callback destroys the
         * incoming IC. XSetICFocus must detect the freed target and bail rather
         * than installing and dereferencing it.
         */
        focusSwitchDoneCount = 0;
        XIMCallback outDone = {NULL, test_focus_switch_done_callback};
        XIMCallback outDraw = {NULL, test_preedit_draw_callback};
        XVaNestedList outPreedit =
            XVaCreateNestedList(0, XNPreeditDoneCallback, &outDone,
                                XNPreeditDrawCallback, &outDraw, NULL);
        CHECK(outPreedit, "XVaCreateNestedList for focus-switch out IC failed");
        XIC outIC =
            XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                      XNClientWindow, client, XNFocusWindow, focus,
                      XNPreeditAttributes, outPreedit, NULL);
        CHECK(outIC, "XCreateIC failed for focus-switch out IC");
        XFree(outPreedit);
        XIC inIC =
            XCreateIC(im, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing,
                      XNClientWindow, client, XNFocusWindow, focus, NULL);
        CHECK(inIC, "XCreateIC failed for focus-switch in IC");
        XSetICFocus(outIC);
        SDL_zero(editingEvent);
        editingEvent.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(editingEvent, "q");
        CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
              "focus-switch SDL_TEXTEDITING produced a committed X event");
        focusSwitchVictim = inIC;
        XSetICFocus(inIC);
        CHECK(focusSwitchDoneCount == 1,
              "outgoing IC done callback did not fire during focus switch");
        CHECK(focusSwitchVictim == NULL,
              "incoming IC was not destroyed by the focus-switch callback");

        /* Focus must remain on the live outgoing IC, not the freed incoming
         * one: a further edit still reaches outIC's draw callback. If the freed
         * IC had been installed this would dereference it.
         */
        preeditDrawCount = 0;
        preeditDrawText[0] = '\0';
        SDL_zero(editingEvent);
        editingEvent.type = SDL_TEXTEDITING;
        XC_SET_EDITING_EVENT(editingEvent, "r");
        CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
              "post-switch SDL_TEXTEDITING produced a committed X event");
        CHECK(preeditDrawCount >= 1 && strcmp(preeditDrawText, "r") == 0,
              "focus did not stay on the live IC after the aborted switch");
        XDestroyIC(outIC);
    }

    XIC rootStyleIC =
        XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                  XNClientWindow, client, XNFocusWindow, client, NULL);
    CHECK(rootStyleIC, "XCreateIC failed for XIMPreeditNothing");
    preeditGc = XCreateGC(display, client, 0, NULL);
    CHECK(preeditGc, "root-style preedit GC creation failed");
    CHECK(XSetForeground(display, preeditGc, 0xffffffff),
          "root-style preedit white foreground failed");
    CHECK(XFillRectangle(display, client, preeditGc, 0, 0, 120, 60),
          "root-style preedit background fill failed");
    XFreeGC(display, preeditGc);
    XSetICFocus(rootStyleIC);
    SDL_zero(editingEvent);
    editingEvent.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(editingEvent, "rt");
    CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
          "root-style SDL_TEXTEDITING produced a committed X event");
    preeditImage = XGetImage(display, client, 2, 2, 24, 18, AllPlanes, ZPixmap);
    CHECK(preeditImage, "root-style preedit XGetImage failed");
    darkPixels = 0;
    for (int py = 0; py < 18; py++) {
        for (int px = 0; px < 24; px++) {
            if ((XGetPixel(preeditImage, px, py) & 0x00ffffff) != 0x00ffffff)
                darkPixels++;
        }
    }
    XDestroyImage(preeditImage);
    CHECK(darkPixels > 0, "root-style preedit was not visibly drawn");
    XUnsetICFocus(rootStyleIC);
    XDestroyIC(rootStyleIC);

    XIC positionIC =
        XCreateIC(im, XNInputStyle, XIMPreeditPosition | XIMStatusNothing,
                  XNClientWindow, client, XNFocusWindow, client, NULL);
    CHECK(positionIC, "XCreateIC failed for XIMPreeditPosition");
    XPoint spot = {.x = 32, .y = 22};
    XVaNestedList spotAttrs =
        XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
    CHECK(spotAttrs, "XVaCreateNestedList for spot location failed");
    CHECK(!XSetICValues(positionIC, XNPreeditAttributes, spotAttrs, NULL),
          "XSetICValues failed for spot location");
    XFree(spotAttrs);
    preeditGc = XCreateGC(display, client, 0, NULL);
    CHECK(preeditGc, "position preedit GC creation failed");
    CHECK(XSetForeground(display, preeditGc, 0xffffffff),
          "position preedit white foreground failed");
    CHECK(XFillRectangle(display, client, preeditGc, 0, 0, 120, 60),
          "position preedit background fill failed");
    XFreeGC(display, preeditGc);
    XSetICFocus(positionIC);
    SDL_zero(editingEvent);
    editingEvent.type = SDL_TEXTEDITING;
    XC_SET_EDITING_EVENT(editingEvent, "os");
    CHECK(convertEvent(display, &editingEvent, &ignored, True) == -1,
          "position SDL_TEXTEDITING produced a committed X event");
    preeditImage =
        XGetImage(display, client, spot.x, spot.y, 24, 18, AllPlanes, ZPixmap);
    CHECK(preeditImage, "position preedit XGetImage failed");
    darkPixels = 0;
    for (int py = 0; py < 18; py++) {
        for (int px = 0; px < 24; px++) {
            if ((XGetPixel(preeditImage, px, py) & 0x00ffffff) != 0x00ffffff)
                darkPixels++;
        }
    }
    XDestroyImage(preeditImage);
    CHECK(darkPixels > 0, "position preedit was not drawn at spot location");
    XUnsetICFocus(positionIC);
    XDestroyIC(positionIC);

    XFree(preedit);
    XFree(preeditBack);
    XDestroyIC(ic);

    XVaNestedList nestedIC = XVaCreateNestedList(
        0, XNInputStyle,
        (XPointer) (uintptr_t) (XIMPreeditNothing | XIMStatusNothing),
        XNClientWindow, client, XNFocusWindow, focus, NULL);
    CHECK(nestedIC, "XVaCreateNestedList for IC failed");
    ic = XCreateIC(im, XNVaNestedList, nestedIC, NULL);
    CHECK(ic, "XCreateIC failed for XNVaNestedList");
    style = 0;
    CHECK(!XGetICValues(ic, XNInputStyle, &style, NULL),
          "XGetICValues failed for nested-list IC");
    CHECK(style == (XIMPreeditNothing | XIMStatusNothing),
          "XCreateIC did not apply nested-list input style");
    XFree(nestedIC);
    XDestroyIC(ic);

    char **missingCharsets = NULL;
    int missingCharsetCount = -1;
    char *defaultString = NULL;
    XFontSet fixed14 =
        XCreateFontSet(display, "*medium*-r-*--14*", &missingCharsets,
                       &missingCharsetCount, &defaultString);
    CHECK(fixed14 != NULL, "14-pixel medium fontset did not load");
    CHECK(missingCharsetCount == 0, "fontset reported missing charsets");
    XFontStruct **fontStructs = NULL;
    char **fontNames = NULL;
    CHECK(XFontsOfFontSet(fixed14, &fontStructs, &fontNames) == 1,
          "fontset did not expose one compatibility font");
    CHECK(fontStructs[0]->ascent == 12 && fontStructs[0]->descent == 2 &&
              fontStructs[0]->max_bounds.width == 7,
          "14-pixel medium fontset did not use native fixed metrics");
    CHECK(XmbTextEscapement(fixed14, "Hello", 5) == 35,
          "XmbTextEscapement ignored fontset fixed width");
    XFreeFontSet(display, fixed14);

    XFontSet fixed18 =
        XCreateFontSet(display, "*medium*-r-*--18*", NULL, NULL, NULL);
    CHECK(fixed18 != NULL, "18-pixel medium fontset did not load");
    CHECK(XmbTextEscapement(fixed18, "Hello", 5) == 45,
          "18-pixel fontset escapement did not use native fixed width");
    XFreeFontSet(display, fixed18);

    XDestroyWindow(display, client);
    XCloseIM(im);
    return 1;
}

static int test_defaults(Display *display)
{
    int screenNumber = DefaultScreen(display);
    Screen *screen = DefaultScreenOfDisplay(display);
    Window root = RootWindow(display, screenNumber);
    CHECK(XBitmapUnit(display) == 32, "XBitmapUnit returned unexpected value");
    CHECK(XBitmapPad(display) == 32, "XBitmapPad returned unexpected value");
    CHECK(XBitmapBitOrder(display) == ImageByteOrder(display),
          "XBitmapBitOrder did not match image byte order");
    CHECK(XRootWindowOfScreen(screen) == root, "XRootWindowOfScreen mismatch");
    CHECK(XBlackPixelOfScreen(screen) == BlackPixel(display, screenNumber),
          "XBlackPixelOfScreen mismatch");
    CHECK(XWhitePixelOfScreen(screen) == WhitePixel(display, screenNumber),
          "XWhitePixelOfScreen mismatch");
    unsigned long defaultPixelLimit =
        1ul << (unsigned int) DefaultDepth(display, screenNumber);
    CHECK(BlackPixel(display, screenNumber) < defaultPixelLimit &&
              WhitePixel(display, screenNumber) < defaultPixelLimit,
          "default black/white pixels exceeded default depth range");
    CHECK(XDefaultColormapOfScreen(screen) ==
              DefaultColormap(display, screenNumber),
          "XDefaultColormapOfScreen mismatch");
    CHECK(XDefaultDepthOfScreen(screen) == DefaultDepth(display, screenNumber),
          "XDefaultDepthOfScreen mismatch");
    CHECK(XDefaultGCOfScreen(screen) == DefaultGC(display, screenNumber),
          "XDefaultGCOfScreen mismatch");
    CHECK(XWidthOfScreen(screen) == DisplayWidth(display, screenNumber),
          "XWidthOfScreen mismatch");
    CHECK(XHeightOfScreen(screen) == DisplayHeight(display, screenNumber),
          "XHeightOfScreen mismatch");
    CHECK(XWidthMMOfScreen(screen) == DisplayWidthMM(display, screenNumber),
          "XWidthMMOfScreen mismatch");
    CHECK(XHeightMMOfScreen(screen) == DisplayHeightMM(display, screenNumber),
          "XHeightMMOfScreen mismatch");
    int displayWidthMM = DisplayWidthMM(display, screenNumber);
    int displayHeightMM = DisplayHeightMM(display, screenNumber);
    int reportedXDpi =
        (DisplayWidth(display, screenNumber) * 254 + displayWidthMM * 5) /
        (displayWidthMM * 10);
    int reportedYDpi =
        (DisplayHeight(display, screenNumber) * 254 + displayHeightMM * 5) /
        (displayHeightMM * 10);
    CHECK(reportedXDpi >= 95 && reportedXDpi <= 97,
          "DisplayWidthMM did not report 96 DPI logical width");
    CHECK(reportedYDpi >= 95 && reportedYDpi <= 97,
          "DisplayHeightMM did not report 96 DPI logical height");
    CHECK(XPlanesOfScreen(screen) == DisplayPlanes(display, screenNumber),
          "XPlanesOfScreen mismatch");
    CHECK(XCellsOfScreen(screen) == DisplayCells(display, screenNumber),
          "XCellsOfScreen mismatch");
    CHECK(XMinCmapsOfScreen(screen) == 1 && XMaxCmapsOfScreen(screen) == 1,
          "screen colormap limits mismatch");
    CHECK(!XDoesSaveUnders(screen), "XDoesSaveUnders should be false");
    CHECK(XDoesBackingStore(screen) == NotUseful, "XDoesBackingStore mismatch");
    CHECK(XEventMaskOfScreen(screen) == NoEventMask,
          "XEventMaskOfScreen mismatch");
    CHECK(XScreenNumberOfScreen(screen) == screenNumber,
          "XScreenNumberOfScreen mismatch");
    CHECK(ServerVendor(display), "ServerVendor returned no string");
    CHECK(strncmp(ServerVendor(display), "SDL ", 4) == 0,
          "ServerVendor did not report compiled SDL policy");
    CHECK(DefaultScreen(display) == 0, "DefaultScreen policy changed");
    CHECK(DefaultScreen(display) < ScreenCount(display),
          "DefaultScreen outside screen bounds");
    CHECK(XBell(display, 0) == 1 && XBell(display, -100) == 1 &&
              XBell(display, 100) == 1,
          "XBell rejected a valid percent");
    last_error_code = 0;
    int (*oldErrorHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(record_error);
    CHECK(XBell(display, 101) == 1, "XBell invalid percent call failed");
    XSetErrorHandler(oldErrorHandler);
    CHECK(last_error_code == BadValue,
          "XBell invalid percent did not report BadValue");
    CHECK(matchWildcard("*ab??", "bla-abab--"),
          "matchWildcard failed backtracking case");
    CHECK(matchWildcard("demo.*.font", "demo.ui.font"),
          "matchWildcard failed interior star case");
    CHECK(matchWildcard("demo.??", "demo.ui"),
          "matchWildcard failed question mark case");
    CHECK(!matchWildcard("demo.??", "demo.u"),
          "matchWildcard accepted too-short question match");
    CHECK(matchWildcard("demo*", "demo"), "matchWildcard failed trailing star");
    CHECK(matchWildcard("", ""), "matchWildcard failed empty pattern");
    CHECK(!matchWildcard(NULL, "demo"), "matchWildcard accepted NULL pattern");
    CHECK(!matchWildcard("demo", NULL), "matchWildcard accepted NULL string");

    int depthCount = 0;
    int *depths = XListDepths(display, screenNumber, &depthCount);
    CHECK(depths != NULL && depthCount >= 4,
          "XListDepths returned too few depths");
    int hasDepth1 = 0;
    int hasDepth16 = 0;
    int hasDepth24 = 0;
    int hasDepth32 = 0;
    for (int i = 0; i < depthCount; i++) {
        if (depths[i] == 1)
            hasDepth1 = 1;
        if (depths[i] == 16)
            hasDepth16 = 1;
        if (depths[i] == 24)
            hasDepth24 = 1;
        if (depths[i] == 32)
            hasDepth32 = 1;
    }
    XFree(depths);
    CHECK(hasDepth1 && hasDepth16 && hasDepth24 && hasDepth32,
          "XListDepths missing common depths");

    Visual *defaultVisual = DefaultVisual(display, screenNumber);
    CHECK(defaultVisual, "DefaultVisual returned no visual");
    XVisualInfo visualTemplate;
    memset(&visualTemplate, 0, sizeof(visualTemplate));
    visualTemplate.screen = screenNumber;
    visualTemplate.depth = DefaultDepth(display, screenNumber);
    int visualCount = 0;
    XVisualInfo *visuals =
        XGetVisualInfo(display, VisualScreenMask | VisualDepthMask,
                       &visualTemplate, &visualCount);
    CHECK(visuals && visualCount > 0,
          "XGetVisualInfo did not match default screen/depth");
    CHECK(visuals[0].screen == screenNumber &&
              visuals[0].depth == DefaultDepth(display, screenNumber),
          "XGetVisualInfo returned incorrect screen/depth");
    XFree(visuals);
    CHECK(XMatchVisualInfo(display, screenNumber,
                           DefaultDepth(display, screenNumber), TrueColor,
                           &visualTemplate),
          "XMatchVisualInfo did not match the default TrueColor visual");
    CHECK(visualTemplate.visual == defaultVisual,
          "XMatchVisualInfo returned a non-default visual");
    CHECK(!XMatchVisualInfo(display, screenNumber, 64, TrueColor,
                            &visualTemplate),
          "XMatchVisualInfo accepted an unsupported depth");

    char path[] = "/tmp/libx11-compat-defaults-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp failed for defaults test");
    const char defaults[] =
        "demo.font: 9x13\n"
        "*dpi: 144\n"
        "other.theme: ignored\n";
    CHECK(write(fd, defaults, sizeof(defaults) - 1) ==
              (ssize_t) sizeof(defaults) - 1,
          "writing defaults failed");
    close(fd);

    setenv("XENVIRONMENT", path, 1);
    CHECK(!strcmp(XGetDefault(display, "/usr/bin/demo", "font"), "9x13"),
          "XGetDefault did not read program-specific value");
    CHECK(!strcmp(XGetDefault(display, "other", "dpi"), "144"),
          "XGetDefault did not read wildcard value");
    unsetenv("XENVIRONMENT");
    unlink(path);

    char *oldDefaults = display->xdefaults;
    display->xdefaults =
        "demo.font: 10x20\n"
        "*foreground: navy\n";
    CHECK(XResourceManagerString(display) == display->xdefaults,
          "XResourceManagerString did not expose display defaults");
    CHECK(XScreenResourceString(screen) == display->xdefaults,
          "XScreenResourceString did not expose screen defaults");
    CHECK(!strcmp(XGetDefault(display, "demo", "font"), "10x20"),
          "XGetDefault did not read display resource manager string");
    display->xdefaults = oldDefaults;

    CHECK(!strcmp(XGetDefault(display, "demo", "font"), "fixed"),
          "XGetDefault built-in font default failed");
    CHECK(!strcmp(XGetDefault(display, "demo", "Xft.dpi"), "96"),
          "XGetDefault built-in DPI default failed");
    CHECK(XGetDefault(display, "demo", "unknownOption") == NULL,
          "XGetDefault returned value for unknown option");
    return 1;
}

/* ICCCM WM_HINTS / WM_NORMAL_HINTS / WM_NAME round-trip plus pass-through for
 * _NET_WM_ICON edge inputs (empty / truncated).
 */
static int test_icccm_wm_hints(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 16, 16, 0, 0, 0);
    CHECK(window != None, "XCreateSimpleWindow for WM hint test failed");

    XWMHints *hints = XAllocWMHints();
    CHECK(hints != NULL, "XAllocWMHints failed");
    hints->flags = InputHint | StateHint | IconPositionHint;
    hints->input = True;
    hints->initial_state = NormalState;
    hints->icon_x = 7;
    hints->icon_y = 9;
    CHECK(XSetWMHints(display, window, hints), "XSetWMHints failed");
    XWMHints *readHints = XGetWMHints(display, window);
    CHECK(readHints != NULL, "XGetWMHints failed");
    CHECK(readHints->flags == hints->flags && readHints->input == True &&
              readHints->initial_state == NormalState &&
              readHints->icon_x == 7 && readHints->icon_y == 9,
          "WM hints did not round-trip");
    XFree(hints);
    XFree(readHints);

    XSizeHints *sizeHints = XAllocSizeHints();
    CHECK(sizeHints != NULL, "XAllocSizeHints failed");
    sizeHints->flags = PMinSize | PMaxSize | PBaseSize | PWinGravity;
    sizeHints->min_width = 10;
    sizeHints->min_height = 11;
    sizeHints->max_width = 100;
    sizeHints->max_height = 101;
    sizeHints->base_width = 8;
    sizeHints->base_height = 9;
    sizeHints->win_gravity = StaticGravity;
    XSetWMNormalHints(display, window, sizeHints);

    XSizeHints readSizeHints;
    long supplied = 0;
    CHECK(XGetWMNormalHints(display, window, &readSizeHints, &supplied),
          "XGetWMNormalHints failed");
    CHECK(supplied == sizeHints->flags && readSizeHints.min_width == 10 &&
              readSizeHints.max_height == 101 &&
              readSizeHints.base_width == 8 &&
              readSizeHints.win_gravity == StaticGravity,
          "WM normal hints did not round-trip");
    XFree(sizeHints);

    char *nameList[] = {"libx11-compat"};
    XTextProperty text;
    CHECK(XStringListToTextProperty(nameList, 1, &text),
          "XStringListToTextProperty failed");
    XSetTextProperty(display, window, &text, XA_WM_NAME);
    XTextProperty readText;
    CHECK(XGetTextProperty(display, window, &readText, XA_WM_NAME),
          "XGetTextProperty failed");
    CHECK(readText.encoding == XA_STRING && readText.format == 8 &&
              !strcmp((char *) readText.value, "libx11-compat"),
          "text property did not round-trip");
    XFree(text.value);
    XFree(readText.value);

    Atom netWmIcon = XInternAtom(display, "_NET_WM_ICON", False);
    CHECK(XChangeProperty(display, window, netWmIcon, XA_CARDINAL, 32,
                          PropModeReplace, NULL, 0),
          "empty _NET_WM_ICON property failed");
    unsigned long badIcon[] = {64, 64, 0xFFFFFFFF};
    CHECK(XChangeProperty(display, window, netWmIcon, XA_CARDINAL, 32,
                          PropModeReplace, (unsigned char *) badIcon, 3),
          "truncated _NET_WM_ICON property failed");

    XDestroyWindow(display, window);
    return 1;
}

/* The ICCCM name getters read the same property store the setters write, so
 * every pair here has to round-trip. XGetWMName additionally prefers
 * _NET_WM_NAME, and setting only _NET_WM_NAME must not synthesize a WM_NAME
 * entry as a side effect of the SDL title update.
 */
static int test_icccm_window_names(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 16, 16, 0, 0, 0);
    CHECK(window != None, "XCreateSimpleWindow for window name test failed");
    Atom utf8Atom = XInternAtom(display, "UTF8_STRING", False);

    char *fetchName = NULL;
    CHECK(XStoreName(display, window, "fetch-name") &&
              XFetchName(display, window, &fetchName),
          "XFetchName failed after XStoreName");
    CHECK(fetchName && !strcmp(fetchName, "fetch-name"),
          "XFetchName did not round-trip WM_NAME");
    XFree(fetchName);
    CHECK(XChangeProperty(display, window, XA_WM_NAME, utf8Atom, 8,
                          PropModeReplace, (unsigned char *) "utf8-fetch", 10),
          "UTF8 WM_NAME setup failed");
    fetchName = (char *) 1;
    CHECK(!XFetchName(display, window, &fetchName) && fetchName == NULL,
          "XFetchName should reject non-XA_STRING WM_NAME");

    char *iconName = NULL;
    CHECK(XSetIconName(display, window, "icon-name") &&
              XGetIconName(display, window, &iconName),
          "XGetIconName failed after XSetIconName");
    CHECK(iconName && !strcmp(iconName, "icon-name"),
          "XGetIconName did not round-trip WM_ICON_NAME");
    XFree(iconName);

    Xutf8SetWMProperties(display, window, "utf8-name", NULL, NULL, 0, NULL,
                         NULL, NULL);
    XTextProperty wmName;
    CHECK(XGetWMName(display, window, &wmName), "XGetWMName failed");
    CHECK(wmName.encoding == utf8Atom && wmName.format == 8 &&
              !strcmp((char *) wmName.value, "utf8-name"),
          "XGetWMName did not return UTF8_STRING WM_NAME");
    XFree(wmName.value);

    CHECK(XChangeProperty(display, window, XA_WM_NAME, XA_STRING, 8,
                          PropModeReplace, (unsigned char *) "legacy", 6),
          "WM_NAME setup failed");
    CHECK(XChangeProperty(display, window, _NET_WM_NAME, utf8Atom, 8,
                          PropModeReplace, (unsigned char *) "modern", 6),
          "_NET_WM_NAME setup failed");
    CHECK(XGetWMName(display, window, &wmName), "XGetWMName preference failed");
    CHECK(
        wmName.encoding == utf8Atom && !strcmp((char *) wmName.value, "modern"),
        "XGetWMName did not prefer _NET_WM_NAME");
    XFree(wmName.value);

    XTextProperty clientMachine = {
        .value = (unsigned char *) "client-machine",
        .encoding = XA_STRING,
        .format = 8,
        .nitems = 14,
    };
    XSetWMClientMachine(display, window, &clientMachine);
    XTextProperty readClientMachine;
    CHECK(XGetWMClientMachine(display, window, &readClientMachine),
          "XGetWMClientMachine failed");
    CHECK(readClientMachine.encoding == XA_STRING &&
              !strcmp((char *) readClientMachine.value, "client-machine"),
          "XGetWMClientMachine did not round-trip");
    XFree(readClientMachine.value);

    CHECK(windowHasProperty(display, window, XA_WM_NAME) &&
              windowHasProperty(display, window, _NET_WM_NAME) &&
              windowHasProperty(display, window, XA_WM_CLIENT_MACHINE),
          "XListProperties missed stored atoms");

    Window bare = XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
    int bareCount = -1;
    CHECK(!XListProperties(display, bare, &bareCount) && bareCount == 0,
          "XListProperties on a property-free window should return NULL");
    XDestroyWindow(display, bare);

    Window netOnly = XCreateSimpleWindow(display, root, 0, 0, 8, 8, 0, 0, 0);
    CHECK(XChangeProperty(display, netOnly, _NET_WM_NAME, utf8Atom, 8,
                          PropModeReplace, (unsigned char *) "net-only", 8),
          "_NET_WM_NAME-only setup failed");
    CHECK(!windowHasProperty(display, netOnly, XA_WM_NAME) &&
              windowHasProperty(display, netOnly, _NET_WM_NAME),
          "_NET_WM_NAME title side effect synthesized WM_NAME");
    XDestroyWindow(display, netOnly);

    /* XTextPropertyToStringList is the conventional consumer of what the
     * getters above return, so it has to invert XStringListToTextProperty
     * exactly: n separators means n+1 strings, empty entries survive, and the
     * array is NULL-terminated for XFreeStringList.
     */
    char *inList[] = {"first", "", "third"};
    XTextProperty packed;
    CHECK(XStringListToTextProperty(inList, 3, &packed),
          "XStringListToTextProperty failed");
    char **outList = NULL;
    int outCount = 0;
    CHECK(XTextPropertyToStringList(&packed, &outList, &outCount),
          "XTextPropertyToStringList failed");
    CHECK(outCount == 3, "XTextPropertyToStringList lost an entry");
    CHECK(outList && !strcmp(outList[0], "first") && !strcmp(outList[1], "") &&
              !strcmp(outList[2], "third"),
          "XTextPropertyToStringList did not round-trip the list");
    CHECK(!outList[3],
          "XTextPropertyToStringList array is not NULL-terminated");
    XFreeStringList(outList);
    XFree(packed.value);

    CHECK(XStringListToTextProperty(NULL, 0, &packed),
          "empty XStringListToTextProperty failed");
    outList = (char **) 1;
    outCount = -1;
    CHECK(XTextPropertyToStringList(&packed, &outList, &outCount) && !outList &&
              outCount == 0,
          "XTextPropertyToStringList should return zero strings for empty "
          "properties");
    XFree(packed.value);

    XTextProperty emptyProp = {
        .value = NULL,
        .encoding = XA_STRING,
        .format = 8,
        .nitems = 0,
    };
    outList = (char **) 1;
    outCount = -1;
    CHECK(XTextPropertyToStringList(&emptyProp, &outList, &outCount) &&
              !outList && outCount == 0,
          "XTextPropertyToStringList should accept NULL empty properties");

    /* A UTF8_STRING property is not a STRING list; libX11 rejects it rather
     * than handing back mojibake.
     */
    XTextProperty utf8Prop = {
        .value = (unsigned char *) "nope",
        .encoding = utf8Atom,
        .format = 8,
        .nitems = 4,
    };
    outList = (char **) 1;
    CHECK(!XTextPropertyToStringList(&utf8Prop, &outList, &outCount),
          "XTextPropertyToStringList should reject non-XA_STRING encoding");

    /* The single-string case has no separator at all. */
    char *oneList[] = {"solo"};
    CHECK(XStringListToTextProperty(oneList, 1, &packed),
          "single-entry XStringListToTextProperty failed");
    CHECK(XTextPropertyToStringList(&packed, &outList, &outCount) &&
              outCount == 1 && !strcmp(outList[0], "solo"),
          "XTextPropertyToStringList mishandled a single-entry property");
    XFreeStringList(outList);
    XFree(packed.value);

    /* Pin the one asymmetry the trailing-NUL rule creates. A property that is a
     * lone NUL is one terminated empty string, so it decodes to a single empty
     * entry, while a zero-length property carries no entries at all. Both are
     * defensible readings of the same encoding, and nothing else distinguishes
     * them, so the choice has to be nailed down or it can flip unnoticed the
     * next time the counting is touched.
     */
    XTextProperty nulOnly = {
        .value = (unsigned char *) "",
        .encoding = XA_STRING,
        .format = 8,
        .nitems = 1,
    };
    outList = NULL;
    outCount = -1;
    CHECK(XTextPropertyToStringList(&nulOnly, &outList, &outCount) &&
              outCount == 1 && outList && !outList[0][0] && !outList[1],
          "a lone NUL should decode as one empty string");
    XFreeStringList(outList);

    /* The two ICCCM writers here disagree about whether nitems counts the final
     * NUL: XStringListToTextProperty excludes it, XSetCommand includes it (as
     * libX11's does). Counting separators alone turns a WM_COMMAND this library
     * wrote into argc + 1 entries with a bogus empty argument on the end, so
     * round-trip the writer that terminates every element.
     */
    char *cmdArgv[] = {"xnedit", "-read", "notes.txt"};
    CHECK(XSetCommand(display, window, cmdArgv, 3), "XSetCommand failed");
    XTextProperty command;
    CHECK(XGetTextProperty(display, window, &command, XA_WM_COMMAND),
          "WM_COMMAND read failed");
    CHECK(XTextPropertyToStringList(&command, &outList, &outCount),
          "WM_COMMAND XTextPropertyToStringList failed");
    CHECK(outCount == 3,
          "XSetCommand round-trip invented a trailing empty argument");
    CHECK(!strcmp(outList[0], "xnedit") && !strcmp(outList[1], "-read") &&
              !strcmp(outList[2], "notes.txt"),
          "XSetCommand round-trip corrupted the argument vector");
    XFreeStringList(outList);
    XFree(command.value);

    XDestroyWindow(display, window);
    return 1;
}

/* An active grab is released when its grab window becomes unviewable. Without
 * this a Motif menu's pointer grab outlives the unmapped menu shell and
 * swallows all later input (the Help-menu freeze). Exercise unmap, destroy, the
 * ancestor-unmap path, and reparent-under-an-unmapped-parent.
 */
static int test_grab_release_on_unviewable(Display *display)
{
    Window root = DefaultRootWindow(display);

    /* Pointer grab dropped when the grab window itself unmaps. */
    Window win = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(win != None, "grab-release: window creation failed");
    XMapWindow(display, win);
    CHECK(XGrabPointer(display, win, False, ButtonPressMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "grab-release: XGrabPointer failed");
    CHECK(getGrabbedPointerWindow() == win,
          "grab-release: pointer grab not active on the window");
    CHECK(XUnmapWindow(display, win), "grab-release: unmap failed");
    CHECK(getGrabbedPointerWindow() == None,
          "unmapping the grab window left the pointer grab active");
    XDestroyWindow(display, win);

    /* Keyboard grab dropped on unmap as well. */
    win = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(win != None, "grab-release: keyboard window creation failed");
    XMapWindow(display, win);
    CHECK(XGrabKeyboard(display, win, False, GrabModeAsync, GrabModeAsync,
                        CurrentTime) == GrabSuccess,
          "grab-release: XGrabKeyboard failed");
    CHECK(getGrabbedKeyboardWindow() == win,
          "grab-release: keyboard grab not active on the window");
    CHECK(XUnmapWindow(display, win), "grab-release: keyboard unmap failed");
    CHECK(getGrabbedKeyboardWindow() == None,
          "unmapping the grab window left the keyboard grab active");
    XDestroyWindow(display, win);

    /* Pointer grab dropped when the grab window is destroyed. */
    win = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(win != None, "grab-release: destroy window creation failed");
    XMapWindow(display, win);
    CHECK(XGrabPointer(display, win, False, ButtonPressMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "grab-release: XGrabPointer (destroy) failed");
    CHECK(getGrabbedPointerWindow() == win,
          "grab-release: pointer grab not active before destroy");
    XDestroyWindow(display, win);
    CHECK(getGrabbedPointerWindow() == None,
          "destroying the grab window left the pointer grab active");

    /* Grab on a child dropped when an ancestor unmaps (isParent path). */
    Window parent = XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(parent != None, "grab-release: ancestor parent creation failed");
    XMapWindow(display, parent);
    Window child = XCreateSimpleWindow(display, parent, 0, 0, 32, 32, 0, 0, 0);
    CHECK(child != None, "grab-release: ancestor child creation failed");
    XMapWindow(display, child);
    CHECK(XGrabPointer(display, child, False, ButtonPressMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "grab-release: XGrabPointer on child failed");
    CHECK(getGrabbedPointerWindow() == child,
          "grab-release: child grab not active");
    CHECK(XUnmapWindow(display, parent), "grab-release: ancestor unmap failed");
    CHECK(getGrabbedPointerWindow() == None,
          "unmapping an ancestor of the grab window left the grab active");
    XDestroyWindow(display, parent);

    /* Grab dropped when a mapped grab window is reparented under an unmapped
     * parent, which makes it unviewable without an XUnmapWindow.
     */
    Window hiddenParent =
        XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0, 0, 0);
    CHECK(hiddenParent != None, "grab-release: hidden parent creation failed");
    win = XCreateSimpleWindow(display, root, 0, 0, 32, 32, 0, 0, 0);
    CHECK(win != None, "grab-release: reparent window creation failed");
    XMapWindow(display, win);
    CHECK(XGrabPointer(display, win, False, ButtonPressMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "grab-release: XGrabPointer (reparent) failed");
    CHECK(getGrabbedPointerWindow() == win,
          "grab-release: grab not active before reparent");
    XReparentWindow(display, win, hiddenParent, 0, 0);
    CHECK(getGrabbedPointerWindow() == None,
          "reparenting the grab window under an unmapped parent left the grab "
          "active");
    XDestroyWindow(display, hiddenParent);

    return 1;
}

/* Records the arguments the live-resize reflow hook was invoked with, so the
 * dispatch seam can be exercised without the macOS run-loop observer or a real
 * SDL window surface (neither exists under the dummy driver used in CI).
 */
static int liveResizeReflowCalls;
static int liveResizeReflowLastW;
static int liveResizeReflowLastH;

static void test_live_resize_reflow_recorder(int newPixelWidth,
                                             int newPixelHeight)
{
    liveResizeReflowCalls++;
    liveResizeReflowLastW = newPixelWidth;
    liveResizeReflowLastH = newPixelHeight;
}

/* Number of Displays the shim currently has open; XOpenDisplay/XCloseDisplay
 * maintain it. Used below to observe that a re-entrant XCloseDisplay is
 * deferred (count unchanged) and only performed by the drain (count drops).
 */
extern int numDisplaysOpen;

/* Re-entrancy recorder: runs as a live-resize reflow callback, i.e. inside a
 * present frame, and re-enters XCloseDisplay on a throwaway display to exercise
 * the deferred-close seam.
 */
static Display *liveResizeReentrantCloseTarget;
static int liveResizeReentrantSawInPresent;
static int liveResizeReentrantCountDuringClose;

static void test_live_resize_reentrant_close(int newPixelWidth,
                                             int newPixelHeight)
{
    (void) newPixelWidth;
    (void) newPixelHeight;
    /* The present frame must be active while a reflow callback runs. */
    liveResizeReentrantSawInPresent = libx11CompatInLiveResizePresent();
    if (liveResizeReentrantCloseTarget) {
        XCloseDisplay(liveResizeReentrantCloseTarget);

        /* If the close were NOT deferred it would have torn the display down
         * here, dropping the open count; capture it to assert deferral.
         */
        liveResizeReentrantCountDuringClose = numDisplaysOpen;
    }
}

/* The live-resize reflow hook lets a client (xwpe) repaint real content into
 * the grown area during a macOS modal resize drag, where its own event loop is
 * blocked. Verify the shim's registration/dispatch seam: nothing is registered
 * by default, registering flips Has() and routes Invoke() to the callback with
 * the exact size once, and registering NULL clears it again.
 */
static int test_coalesce_gate(Display *display)
{
    (void) display;

    /* Zero-clock guard: if the monotonic clock ever reads 0 (unavailable), the
     * coalesce gate must count as expired so a stuck deadline cannot suppress
     * presents forever. This is the whole point of the guard in coalesceActive.
     */
    CHECK(coalesceGateExpired(0, 1),
          "dead clock (now=0) did not expire a near coalesce deadline");
    CHECK(coalesceGateExpired(0, (uint64_t) -1),
          "dead clock (now=0) did not expire a far-future coalesce deadline");

    /* A live clock still gates normally: active before the deadline, expired at
     * or after it.
     */
    CHECK(!coalesceGateExpired(5, 10),
          "live clock before the deadline wrongly expired the gate");
    CHECK(coalesceGateExpired(10, 10),
          "live clock at the deadline did not expire the gate");
    CHECK(coalesceGateExpired(20, 10),
          "live clock past the deadline did not expire the gate");
    return 1;
}

static int test_present_software_fallback(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));

    /* Force a window onto the accelerated present path and make its present
     * fail, so the mid-run demotion to the software SDL_GetWindowSurface path
     * runs. Forcing the path plus injecting the failure is the only way to
     * reach the fallback deterministically.
     */
    int demotionsBefore = libx11CompatSoftwareDemotionCountForTest();
    Window w = XCreateSimpleWindow(display, root, 0, 0, 40, 30, 0, 0, 0);
    CHECK(w != None, "software-fallback: window create failed");

    /* Arm the global fault-injection knobs only after the one early-return
     * CHECK above, so a window-create failure cannot leak forced-accelerated
     * mode or a still-armed one-shot present failure into later tests. The
     * one-shot clears itself when consumed by an accelerated present below;
     * forced mode is reset before the remaining asserts.
     */
    libx11CompatForceAcceleratedPresentForTest(True);
    libx11CompatFailAcceleratedPresentOnceForTest();
    XMapWindow(display, w);
    XFlush(display);

    /* XMapWindow presents synchronously; pump and present a few more times so
     * the assertions do not depend on that timing.
     */
    for (int i = 0; i < 8; i++) {
        SDL_PumpEvents();
        drawWindowDataToScreen();
    }
    WindowStruct *ws = GET_WINDOW_STRUCT(w);
    int demoted = ws && ws->presentUsesSoftware;
    int rendererGone = ws && ws->presentRenderer == NULL;
    int presented = ws && !ws->needsPresent;
    int demotionHappened =
        libx11CompatSoftwareDemotionCountForTest() > demotionsBefore;

    /* Some drivers cannot create an accelerated renderer even when the force
     * flag is set: SDL2's dummy video driver on headless CI hands back none, so
     * realizeTopLevelWindow puts the window on the software path immediately
     * and the mid-run demotion is unreachable. That shows up as a window that
     * ended on software with no demotion recorded (never promoted, so nothing
     * to demote). Skip there rather than fail; the fallback stays covered on
     * any driver that can host an accelerated renderer (SDL3 dummy, real
     * drivers).
     */
    int neverAccelerated = ws && ws->presentUsesSoftware &&
                           !ws->presentRenderer && !demotionHappened;

    /* Restore global test state and clean up before asserting so a failure
     * cannot leak the forced-accelerated mode into later tests.
     */
    libx11CompatForceAcceleratedPresentForTest(False);
    XDestroyWindow(display, w);
    if (neverAccelerated) {
        fprintf(stderr,
                "software-fallback: accelerated renderer unavailable on "
                "this driver; skipping demotion check\n");
        return 1;
    }
    CHECK(ws != NULL, "software-fallback: no window struct");
    CHECK(demotionHappened,
          "software-fallback: no accelerated->software demotion occurred (was "
          "the window ever on the accelerated path?)");
    CHECK(demoted,
          "software-fallback: window not demoted to software after accelerated "
          "failure");
    CHECK(rendererGone,
          "software-fallback: presentRenderer not torn down on demotion");
    CHECK(presented,
          "software-fallback: frame not presented via the software fallback");
    return 1;
}

/* showTopLevelWindow posts its own MapNotify and arms a one-shot so the SDL
 * SHOWN echo does not deliver a second one. Swallowing that echo must report no
 * event: convertEvent returning 0 promises a filled XEvent, and XNextEvent
 * hands the caller's buffer straight back to the client.
 */
static int test_suppressed_show_echo_reports_no_event(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window = XCreateSimpleWindow(display, root, 0, 0, 40, 30, 0, 0, 0);
    CHECK(window != None, "suppressed show echo: window create failed");
    XMapWindow(display, window);
    XSync(display, False);
    CHECK(GET_WINDOW_STRUCT(window)->sdlWindow != NULL,
          "suppressed show echo: window was never realized");

    SDL_AtomicSet(&GET_WINDOW_STRUCT(window)->suppressSdlShowMap, 1);
    SDL_Event shownEvent;
    SDL_zero(shownEvent);
    XC_INIT_WINDOW_EVENT(&shownEvent);
    XC_SET_WINDOW_SUBEVENT(&shownEvent, SDL_WINDOWEVENT_SHOWN);
    shownEvent.window.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(window)->sdlWindow);

    /* Fill the caller's event with a sentinel and require it back untouched.
     * The return code alone would still pass if a future swallow path filled
     * part of the event before bailing, which is the half of the contract that
     * actually reaches the client.
     */
    XEvent out, sentinel;
    memset(&out, 0xAB, sizeof(out));
    memset(&sentinel, 0xAB, sizeof(sentinel));
    int rc = convertEvent(display, &shownEvent, &out, True);
    CHECK(rc == -1,
          "suppressed SDL show echo reported an event it never filled in");
    CHECK(memcmp(&out, &sentinel, sizeof(out)) == 0,
          "suppressed SDL show echo wrote the caller's event buffer");
    XDestroyWindow(display, window);
    return 1;
}

static int test_present_dirty_rect_coalescing(Display *display)
{
    (void) display;

    /* Test data, not production tuning: these cases assert what the cost model
     * decides at one call/pixel exchange rate, so retuning the present path
     * must not move them.
     */
    const uint64_t OVERHEAD = 64u * 1024u;

    SDL_Rect clustered[] = {
        {0, 0, 8, 8},
        {10, 0, 8, 8},
        {0, 10, 8, 8},
        {10, 10, 8, 8},
    };
    int nclustered = coalescePresentDirtyRects(clustered, 4, OVERHEAD);
    CHECK(nclustered == 1, "clustered present dirty rects were not coalesced");
    CHECK(clustered[0].x == 0 && clustered[0].y == 0 && clustered[0].w == 18 &&
              clustered[0].h == 18,
          "clustered present dirty rects coalesced to the wrong bounds");

    SDL_Rect scattered[] = {
        {0, 0, 8, 8},
        {500, 500, 8, 8},
    };
    CHECK(coalescePresentDirtyRects(scattered, 2, OVERHEAD) == 2,
          "far-apart present dirty rects coalesced into an over-read");

    /* Many tiny rects drop many readback calls, but the pixels they cost must
     * stay inside the over-read budget: twice the damaged area (16 rects of 64
     * pixels) plus one call's worth of slack.
     */
    SDL_Rect spread[16];
    for (int i = 0; i < 16; i++)
        spread[i] = (SDL_Rect) {i * 100, 0, 8, 8};
    CHECK(coalescePresentDirtyRects(spread, 16, OVERHEAD) == 1,
          "cheap present dirty rect merge was not taken");
    unsigned long long spreadPixels =
        (unsigned long long) spread[0].w * spread[0].h;
    CHECK(spreadPixels <= 16 * 64 * 2 + OVERHEAD / 4,
          "present dirty rect coalescing exceeded the over-read budget");
    return 1;
}

/* Child windows share the top-level backing, so a child's pixels linger there
 * after it moves. When the old and new footprints overlap, clearing the vacated
 * area must not be clipped by the child at its new position, or stale pixels in
 * the overlap survive as a ghost (seen as doubled text on XEphem's splash
 * toggle when a post-realize layout pass nudged the widget up a few pixels).
 * This covers a grandchild whose glyph-like content is not repainted after the
 * move: only the grandparent's vacated-area clear can erase the ghost.
 */
static int test_moved_child_clears_overlap(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    unsigned long white = 0xFFFFFFFF;
    Window grand =
        XCreateSimpleWindow(display, root, 0, 0, 100, 100, 0, 0, white);
    CHECK(grand != None, "moved-child: grandparent create failed");
    Window parent =
        XCreateSimpleWindow(display, grand, 10, 10, 40, 40, 0, 0, white);
    CHECK(parent != None, "moved-child: parent create failed");
    Window kid =
        XCreateSimpleWindow(display, parent, 0, 0, 40, 40, 0, 0, white);
    CHECK(kid != None, "moved-child: child create failed");

    /* A red sibling of parent overlapping the parent's old footprint. Excluding
     * only the mover from the clear must still clip this sibling, so its pixels
     * survive the move.
     */
    Window sibling =
        XCreateSimpleWindow(display, grand, 10, 46, 40, 10, 0, 0, 0xFFFF0000);
    CHECK(sibling != None, "moved-child: sibling create failed");
    XMapWindow(display, grand);
    XMapWindow(display, parent);
    XMapWindow(display, kid);
    XMapWindow(display, sibling);
    XFlush(display);

    /* A thin black strip in the child, like a glyph row, at child y=5 so it
     * lands at grandparent-absolute y=15 while the parent sits at y=10.
     */
    GC gc = XCreateGC(display, kid, 0, NULL);
    CHECK(gc, "moved-child: GC create failed");
    CHECK(XSetForeground(display, gc, 0xFF000000),
          "moved-child: set black failed");
    CHECK(XFillRectangle(display, kid, gc, 0, 5, 40, 2),
          "moved-child: strip fill failed");
    XFlush(display);

    /* Nudge the parent up 5px: old footprint (10,10 40x40) and new footprint
     * (10,5 40x40) overlap over y 10..45, so the strip at y=15 sits inside the
     * overlap that the buggy clip-by-children would have skipped.
     */
    CHECK(XMoveWindow(display, parent, 10, 5), "moved-child: move failed");
    XFlush(display);

    SDL_Renderer *renderer = NULL;
    GET_RENDERER(grand, renderer);
    SDL_Surface *surface = getRenderSurface(renderer);
    CHECK(surface != NULL, "moved-child: grandparent readback failed");

    /* The strip's old row (grandparent-absolute y=15) must be back to the white
     * background; the child is not repainted here, so a surviving black pixel
     * is the ghost.
     */
    int cleared = pixel_is_rgb(surface, 20, 15, 255, 255, 255);

    /* The sibling (grandparent-absolute y=46..56) overlaps the cleared old
     * footprint at y=46..50 and must still be clipped out of it, so its red
     * pixels stay put.
     */
    int siblingKept = pixel_is_rgb(surface, 20, 48, 255, 0, 0);
    SDL_FreeSurface(surface);
    XFreeGC(display, gc);
    XDestroyWindow(display, grand);
    CHECK(cleared, "moved-child: stale overlap pixels left a ghost after move");
    CHECK(siblingKept, "moved-child: clear wrongly erased a clipped sibling");
    return 1;
}

/* Companion to test_moved_child_clears_overlap: a shrink in place keeps its
 * origin, so the smaller footprint is a top-left subset of the old one and
 * still holds valid pixels. Only the vacated L-shape must be cleared; the
 * retained region must stay clipped. This guards against the mover-exclusion
 * leaking into the shrink caller and wiping live content back to parent
 * background.
 */
static int test_shrink_child_keeps_content(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window parent =
        XCreateSimpleWindow(display, root, 0, 0, 100, 100, 0, 0, 0xFFFFFFFF);
    CHECK(parent != None, "shrink-child: parent create failed");
    Window kid =
        XCreateSimpleWindow(display, parent, 10, 10, 40, 40, 0, 0, 0xFFFF0000);
    CHECK(kid != None, "shrink-child: child create failed");
    XMapWindow(display, parent);
    XMapWindow(display, kid);
    XFlush(display);

    /* Shrink 40x40 -> 20x20 with the origin fixed at (10,10). The retained
     * footprint is parent-absolute (10,10 20x20); the vacated L-shape is the
     * rest of the old (10,10 40x40).
     */
    CHECK(XResizeWindow(display, kid, 20, 20), "shrink-child: resize failed");
    XFlush(display);

    SDL_Renderer *renderer = NULL;
    GET_RENDERER(parent, renderer);
    SDL_Surface *surface = getRenderSurface(renderer);
    CHECK(surface != NULL, "shrink-child: parent readback failed");

    /* Inside the retained footprint the child's red must survive; the vacated
     * L-shape must be back to the white parent background.
     */
    int retained = pixel_is_rgb(surface, 15, 15, 255, 0, 0);
    int vacatedCleared = pixel_is_rgb(surface, 40, 40, 255, 255, 255);
    SDL_FreeSurface(surface);
    XDestroyWindow(display, parent);
    CHECK(retained, "shrink-child: clear wiped the retained top-left content");
    CHECK(vacatedCleared, "shrink-child: vacated L-shape not cleared");
    return 1;
}

static int test_live_resize_reflow_hook(Display *display)
{
    (void) display;

    /* No client opted in yet, so the present path keeps its fallback fill. */
    if (libx11CompatHasLiveResizeReflow()) {
        fprintf(stderr,
                "reflow hook reported registered before any register\n");
        return 0;
    }
    /* Invoking with nothing registered must be a safe no-op. */
    libx11CompatInvokeLiveResizeReflow(10, 20);

    liveResizeReflowCalls = 0;
    liveResizeReflowLastW = liveResizeReflowLastH = -1;
    libx11CompatRegisterLiveResizeReflow(test_live_resize_reflow_recorder);
    if (!libx11CompatHasLiveResizeReflow()) {
        fprintf(stderr, "reflow hook not reported registered after register\n");
        return 0;
    }

    libx11CompatInvokeLiveResizeReflow(1234, 567);
    if (liveResizeReflowCalls != 1 || liveResizeReflowLastW != 1234 ||
        liveResizeReflowLastH != 567) {
        fprintf(stderr, "reflow hook dispatch mismatch: calls=%d w=%d h=%d\n",
                liveResizeReflowCalls, liveResizeReflowLastW,
                liveResizeReflowLastH);
        libx11CompatRegisterLiveResizeReflow(NULL);
        return 0;
    }

    /* Unregister so later tests see a clean, opted-out state. */
    libx11CompatRegisterLiveResizeReflow(NULL);
    if (libx11CompatHasLiveResizeReflow()) {
        fprintf(stderr, "reflow hook still registered after clearing\n");
        return 0;
    }

    /* Phase 1 re-entrancy / deferred-close seam. Outside any present frame the
     * in-present flag is false and the drain is a safe no-op.
     */
    if (libx11CompatInLiveResizePresent()) {
        fprintf(stderr,
                "in-live-resize-present true outside a present frame\n");
        return 0;
    }
    libx11CompatRunDeferredDisplayClose(); /* nothing pending -> no-op */

    /* A reflow callback that re-enters XCloseDisplay (as a client quitting
     * mid-drag would) must NOT tear the display down from inside the observer
     * frame: the shim detects the in-present state and defers. Use a throwaway
     * second display so the drained close cannot disturb the suite's own.
     */
    Display *victim = XOpenDisplay(NULL);
    if (victim == NULL) {
        fprintf(stderr,
                "reentrant-close: XOpenDisplay(victim) returned NULL\n");
        return 0;
    }
    int openBefore = numDisplaysOpen;
    liveResizeReentrantCloseTarget = victim;
    liveResizeReentrantSawInPresent = -1;
    liveResizeReentrantCountDuringClose = -1;
    libx11CompatRegisterLiveResizeReflow(test_live_resize_reentrant_close);
    libx11CompatInvokeLiveResizeReflow(100, 200);
    libx11CompatRegisterLiveResizeReflow(NULL);
    liveResizeReentrantCloseTarget = NULL;

    if (liveResizeReentrantSawInPresent != 1) {
        fprintf(stderr,
                "reentrant-close: reflow ran outside a present frame\n");
        libx11CompatRunDeferredDisplayClose(); /* drain the deferred victim */
        return 0;
    }

    /* Deferred: the re-entrant close left the open count untouched, both at the
     * moment of the call and after the present frame unwound.
     */
    if (liveResizeReentrantCountDuringClose != openBefore ||
        numDisplaysOpen != openBefore) {
        fprintf(stderr,
                "reentrant-close: display closed instead of deferred "
                "(during=%d after=%d expected=%d)\n",
                liveResizeReentrantCountDuringClose, numDisplaysOpen,
                openBefore);
        libx11CompatRunDeferredDisplayClose(); /* drain the deferred victim */
        return 0;
    }
    if (libx11CompatInLiveResizePresent()) {
        fprintf(stderr, "reentrant-close: still in present after unwind\n");
        libx11CompatRunDeferredDisplayClose(); /* drain the deferred victim */
        return 0;
    }
    /* The drain now performs the deferred close exactly once. */
    libx11CompatRunDeferredDisplayClose();
    if (numDisplaysOpen != openBefore - 1) {
        fprintf(stderr,
                "reentrant-close: drain did not close once (open=%d "
                "expected=%d)\n",
                numDisplaysOpen, openBefore - 1);
        return 0;
    }
    /* A second drain must be a no-op (nothing left pending). */
    libx11CompatRunDeferredDisplayClose();
    if (numDisplaysOpen != openBefore - 1) {
        fprintf(stderr, "reentrant-close: second drain was not a no-op\n");
        return 0;
    }
    return 1;
}

/* Test-suite watchdog. A threading test that deadlocks (a worker parked in
 * runOnMainThread, which has no timeout) would otherwise hang the whole binary
 * until CI cancels it minutes later. The watchdog aborts with the running
 * test's name after a bound far above any healthy run, turning an indefinite
 * hang into a fast, diagnostic failure. main() exits normally on success, so
 * the detached watchdog is reaped with the process before it ever fires.
 */
static volatile const char *g_currentTest = "(startup)";

static void *suiteWatchdog(void *unused)
{
    (void) unused;
    SDL_Delay(180000);
    fprintf(stderr,
            "\nWATCHDOG: test suite hung in '%s'; aborting after 180s\n",
            (const char *) g_currentTest);
    fflush(stderr);
    abort();
    return NULL;
}

/* XWarpPointer resolves a destination window plus offset to the logical global
 * screen point SDL warps to. The pre-fix code translated root -> dest_window,
 * which yields the negated destination origin, so a window away from (0,0)
 * warped to the wrong place (and a promoted HiDPI window compounded it). Verify
 * the forward mapping lands at the top-level's real SDL host origin plus the
 * offset. Runs at scale 1.0 under the dummy driver, which pins the sign fix and
 * the child-offset accumulation; the HiDPI divide is a no-op there.
 */
static int test_warp_pointer_target(Display *display)
{
    Window root = DefaultRootWindow(display);
    Window win = XCreateSimpleWindow(display, root, 60, 40, 200, 150, 0, 0, 0);
    CHECK(win != None, "warp-target: window creation failed");
    XMapWindow(display, win);
    XEvent out;
    while (XCheckTypedWindowEvent(display, win, Expose, &out)) {
    }
    WindowStruct *ws = GET_WINDOW_STRUCT(win);
    CHECK(ws->sdlWindow != NULL, "warp-target: SDL window not realized");
    int hostX = 0, hostY = 0;
    SDL_GetWindowPosition(ws->sdlWindow, &hostX, &hostY);

    int gx = 0, gy = 0;
    CHECK(libx11CompatWarpTargetGlobal(win, 25, 30, &gx, &gy),
          "warp-target: mapping a realized top-level failed");
    CHECK(
        gx == hostX + 25 && gy == hostY + 30,
        "warp-target: destination did not resolve to host origin plus offset");

    CHECK(libx11CompatWarpTargetGlobal(win, 0, 0, &gx, &gy) && gx == hostX &&
              gy == hostY,
          "warp-target: window origin did not map to the SDL host position");

    Window child = XCreateSimpleWindow(display, win, 10, 8, 40, 30, 0, 0, 0);
    CHECK(child != None, "warp-target: child creation failed");
    CHECK(libx11CompatWarpTargetGlobal(child, 5, 6, &gx, &gy),
          "warp-target: mapping a child failed");
    CHECK(gx == hostX + 10 + 5 && gy == hostY + 8 + 6,
          "warp-target: child destination did not accumulate its offset");

    /* HiDPI regression: force the top-level to a promoted 2x scale (a real
     * Retina host; the dummy driver never promotes on its own) and confirm the
     * physical-to-logical divide is applied. A relative XWarpPointer adds its
     * offset in this same pixel space before resolving, so this divide is what
     * keeps a 2x warp from landing twice as far as asked. The scale-1.0 checks
     * above leave this path untested.
     */
    ws->hiDpiPromoted = True;
    ws->hiDpiScaleX = 2.0;
    ws->hiDpiScaleY = 2.0;
    CHECK(libx11CompatWarpTargetGlobal(win, 40, 60, &gx, &gy) &&
              gx == hostX + 20 && gy == hostY + 30,
          "warp-target: HiDPI 2x did not halve the physical offset");
    CHECK(libx11CompatWarpTargetGlobal(win, 0, 0, &gx, &gy) && gx == hostX &&
              gy == hostY,
          "warp-target: HiDPI origin drifted from the SDL host position");
    ws->hiDpiPromoted = False;

    /* An unrealized/root window has no top-level SDL position to resolve. */
    CHECK(!libx11CompatWarpTargetGlobal(root, 0, 0, &gx, &gy),
          "warp-target: the root window unexpectedly resolved a position");

    XDestroyWindow(display, win);
    return 1;
}

static int run_test(const char *name, int (*test)(Display *))
{
    g_currentTest = name;
    Display *display = XOpenDisplay(NULL);
    if (display == NULL) {
        fprintf(stderr, "%s: XOpenDisplay returned NULL\n", name);
        failures++;
        return 0;
    }
    int ok = test(display);
    XCloseDisplay(display);
    if (ok) {
        printf("ok %s\n", name);
    }
    return ok;
}

/* Run a Display-less threading test, recording its name for the watchdog and
 * folding the failure count so main() reads as a flat list.
 */
static void run_thread_test(const char *name, int (*test)(void))
{
    g_currentTest = name;
    if (!test())
        failures++;
}

/* XmbTextPropertyToTextList used to be a stub that returned Success while
 * leaving its output pointers untouched, so Motif callers (the DataField text
 * widget, the XmString-to-text-property converter, and the file-selection path)
 * read garbage - a selected filename like "spectrum.agr" came back as random
 * bytes and could not be opened. Guard the round-trip: poison the outputs, run
 * the conversion, and require the real string back, for both an XA_STRING
 * (Latin-1) and a UTF8_STRING property, single and multi item.
 */
static int test_text_property_list(Display *display)
{
    Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
    struct {
        const char *bytes;
        unsigned long nitems;
        Atom encoding;
        int expect_count;
        const char *expect0;
        const char *expect1;
    } cases[] = {
        {
            .bytes = "spectrum.agr",
            .nitems = 12,
            .encoding = XA_STRING,
            .expect_count = 1,
            .expect0 = "spectrum.agr",
        },
        {
            .bytes = "spectrum.agr",
            .nitems = 12,
            .encoding = 0 /* filled below */,
            .expect_count = 1,
            .expect0 = "spectrum.agr",
        },
        {
            .bytes = "a.agr\0b.agr",
            .nitems = 11,
            .encoding = XA_STRING,
            .expect_count = 2,
            .expect0 = "a.agr",
            .expect1 = "b.agr",
        },
    };
    cases[1].encoding = utf8;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        XTextProperty tp = {
            .value = (unsigned char *) cases[i].bytes,
            .encoding = cases[i].encoding,
            .format = 8,
            .nitems = cases[i].nitems,
        };
        char **list = (char **) (size_t) 0xdeadbeef;
        int count = -12345;
        int rc = XmbTextPropertyToTextList(display, &tp, &list, &count);
        CHECK(rc == Success, "text_property_list: conversion did not succeed");
        CHECK(count == cases[i].expect_count,
              "text_property_list: wrong item count");
        CHECK(list != NULL && list != (char **) (size_t) 0xdeadbeef,
              "text_property_list: output list left unset");
        CHECK(list[0] && !strcmp(list[0], cases[i].expect0),
              "text_property_list: first string garbled");
        if (cases[i].expect1)
            CHECK(list[1] && !strcmp(list[1], cases[i].expect1),
                  "text_property_list: second string garbled");
        XFreeStringList(list);
    }

    const char *currentLocale = setlocale(LC_CTYPE, NULL);
    char *oldLocale = strdup(currentLocale ? currentLocale : "C");
    CHECK(oldLocale != NULL, "text_property_list: could not save locale");
    const char *isoLocales[] = {"fr_FR.ISO8859-1", "en_IE.ISO8859-1",
                                "pt_PT.ISO8859-1"};
    const char *isoLocale = NULL;
    for (size_t i = 0; i < sizeof(isoLocales) / sizeof(isoLocales[0]); i++) {
        if (setlocale(LC_CTYPE, isoLocales[i])) {
            isoLocale = isoLocales[i];
            break;
        }
    }
    if (isoLocale) {
        unsigned char cafe[] = {'c', 'a', 'f', 0xe9};
        XTextProperty tp = {
            .value = cafe,
            .encoding = XA_STRING,
            .format = 8,
            .nitems = sizeof(cafe),
        };
        char **list = NULL;
        int count = 0;
        int rc = XmbTextPropertyToTextList(display, &tp, &list, &count);
        int ok = rc == Success && count == 1 && list && list[0] &&
                 !memcmp(list[0], "caf\xe9", 5);
        XFreeStringList(list);
        setlocale(LC_CTYPE, oldLocale);
        free(oldLocale);
        CHECK(ok, "text_property_list: Xmb did not return locale bytes");
    } else {
        setlocale(LC_CTYPE, oldLocale);
        free(oldLocale);
    }

    /* COMPOUND_TEXT is refused (no iconv), but it must fail cleanly with the
     * outputs cleared, not the old stub's Success-with-garbage.
     */
    XTextProperty ct = {
        .value = (unsigned char *) "spectrum.agr",
        .encoding = XInternAtom(display, "COMPOUND_TEXT", False),
        .format = 8,
        .nitems = 12,
    };
    char **ctlist = (char **) (size_t) 0xdeadbeef;
    int ctcount = -12345;
    int ctrc = XmbTextPropertyToTextList(display, &ct, &ctlist, &ctcount);
    CHECK(ctrc != Success,
          "text_property_list: COMPOUND_TEXT should be refused");
    CHECK(ctlist == NULL && ctcount == 0,
          "text_property_list: refused conversion left outputs unset");
    return 1;
}

/* End-to-end check that an installed shape mask carves a hole in subsequent
 * draw primitives. The mask is opaque-white except for a BLACK_HOLE rect in the
 * middle, which the spec says should clip the shape; pixels in that hole must
 * NOT receive the foreground fill applied afterwards.
 */
static int test_shape_mask(Display *display)
{
    enum { W = 16, H = 16, HOLE_X = 6, HOLE_Y = 6, HOLE_W = 4, HOLE_H = 4 };
    Window root = DefaultRootWindow(display);
    int screen = DefaultScreen(display);
    int depth = DefaultDepth(display, screen);

    Window window = XCreateSimpleWindow(display, root, 0, 0, W, H, 0, 0, 0);
    CHECK(window != None, "shape: window creation failed");
    CHECK(XMapWindow(display, window), "shape: window map failed");

    GC gc = XCreateGC(display, window, 0, NULL);
    CHECK(gc, "shape: GC creation failed");

    /* Build the mask pixmap first (white everywhere, black inside HOLE) and
     * install it. XShapeCombineMask paints visual indicators for the masked-out
     * region as part of its install, so the "baseline" the test preserves
     * across later draws is the state AFTER that install.
     */
    Pixmap mask = XCreatePixmap(display, window, W, H, depth);
    CHECK(mask != None, "shape: mask pixmap creation failed");
    GC maskGC = XCreateGC(display, mask, 0, NULL);
    CHECK(maskGC, "shape: mask GC creation failed");
    XSetForeground(display, maskGC, 0xFFFFFFFF);
    CHECK(XFillRectangle(display, mask, maskGC, 0, 0, W, H),
          "shape: mask white fill failed");
    XSetForeground(display, maskGC, 0xFF000000);
    CHECK(XFillRectangle(display, mask, maskGC, HOLE_X, HOLE_Y, HOLE_W, HOLE_H),
          "shape: mask hole fill failed");
    XFreeGC(display, maskGC);

    /* Seed the entire window with a baseline color before installing the mask
     * so the mask-install indicator + the surrounding region give the
     * post-install snapshot something stable to capture.
     */
    unsigned long blue = 0xFF0000FF;
    unsigned long red = 0xFFFF0000;
    XSetForeground(display, gc, blue);
    CHECK(XFillRectangle(display, window, gc, 0, 0, W, H),
          "shape: baseline fill failed");

    Bool bShaped = False;
    Bool cShaped = False;
    int xbs = 0, ybs = 0, xcs = 0, ycs = 0;
    unsigned int wbs = 0, hbs = 0, wcs = 0, hcs = 0;

    XShapeCombineMask(display, window, ShapeClip, 1, 2, mask, ShapeSet);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "shape: query after clip-only mask failed");
    CHECK(!bShaped && cShaped && xbs == 0 && ybs == 0 && wbs == W && hbs == H &&
              xcs == 1 && ycs == 2 && wcs == W && hcs == H,
          "shape: clip-only mask polluted bounding extents");
    XShapeCombineMask(display, window, ShapeClip, 0, 0, None, ShapeSet);

    XShapeCombineMask(display, window, ShapeBounding, 0, 0, mask, ShapeSet);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "shape: query after bounding mask failed");
    CHECK(bShaped && !cShaped && xbs == 0 && ybs == 0 && wbs == W && hbs == H &&
              xcs == 0 && ycs == 0 && wcs == W && hcs == H,
          "shape: bounding mask polluted clip extents");

    XShapeCombineMask(display, window, ShapeClip, 1, 2, mask, ShapeSet);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "shape: query after clip mask failed");
    CHECK(bShaped && cShaped && xbs == 0 && ybs == 0 && wbs == W && hbs == H &&
              xcs == 1 && ycs == 2 && wcs == W && hcs == H,
          "shape: clip mask overwrote bounding extents");

    XShapeCombineMask(display, window, ShapeClip, 0, 0, None, ShapeSet);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "shape: query after clearing clip mask failed");
    CHECK(bShaped && !cShaped && xbs == 0 && ybs == 0 && wbs == W && hbs == H,
          "shape: clearing clip mask cleared bounding mask");

    Pixmap sparseMask = XCreatePixmap(display, window, 8, 8, depth);
    CHECK(sparseMask != None, "shape: sparse pixmap creation failed");
    GC sparseGC = XCreateGC(display, sparseMask, 0, NULL);
    CHECK(sparseGC, "shape: sparse GC creation failed");
    XSetForeground(display, sparseGC, 0xFF000000);
    CHECK(XFillRectangle(display, sparseMask, sparseGC, 0, 0, 8, 8),
          "shape: sparse black fill failed");
    XSetForeground(display, sparseGC, 0xFFFFFFFF);
    CHECK(XFillRectangle(display, sparseMask, sparseGC, 2, 3, 3, 2),
          "shape: sparse active fill failed");
    XFreeGC(display, sparseGC);
    XShapeCombineMask(display, window, ShapeClip, 4, 5, sparseMask, ShapeSet);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "shape: query after sparse clip mask failed");
    CHECK(cShaped && xcs == 6 && ycs == 8 && wcs == 3 && hcs == 2,
          "shape: sparse clip extents ignored active pixels");
    XShapeCombineMask(display, window, ShapeClip, 0, 0, None, ShapeSet);

    Pixmap smallMask = XCreatePixmap(display, window, 4, 4, depth);
    CHECK(smallMask != None, "shape: small pixmap creation failed");
    GC smallGC = XCreateGC(display, smallMask, 0, NULL);
    CHECK(smallGC, "shape: small GC creation failed");
    XSetForeground(display, smallGC, 0xFFFFFFFF);
    CHECK(XFillRectangle(display, smallMask, smallGC, 0, 0, 4, 4),
          "shape: small mask fill failed");
    XFreeGC(display, smallGC);
    XImage *beforeSmall =
        XGetImage(display, window, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(beforeSmall, "shape: small mask baseline XGetImage failed");
    unsigned long beforeOutsideSmall = XGetPixel(beforeSmall, 10, 10);
    XDestroyImage(beforeSmall);
    XShapeCombineMask(display, window, ShapeBounding, 2, 2, smallMask,
                      ShapeSet);
    XImage *smallReadback =
        XGetImage(display, window, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(smallReadback, "shape: small mask XGetImage failed");
    unsigned long outsideSmall = XGetPixel(smallReadback, 10, 10);
    XDestroyImage(smallReadback);
    CHECK(outsideSmall != beforeOutsideSmall,
          "shape: smaller bounding mask left stale outside pixel visible");
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "shape: query after small bounding mask failed");
    CHECK(bShaped && xbs == 2 && ybs == 2 && wbs == 4 && hbs == 4,
          "shape: small bounding extents ignored mask offset");
    XShapeCombineMask(display, window, ShapeBounding, 0, 0, mask, ShapeSet);

    /* Capture the post-install state and compare later readbacks against this
     * stored baseline byte-for-byte instead of guessing a channel layout.
     */
    XImage *baseline =
        XGetImage(display, window, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(baseline, "shape: baseline XGetImage failed");
    unsigned long holeBaseline = XGetPixel(baseline, HOLE_X + 1, HOLE_Y + 1);
    unsigned long outsideBaseline = XGetPixel(baseline, 1, 1);
    XDestroyImage(baseline);

    /* Now paint red over the whole window. The shape mask should keep the HOLE
     * pixels at their preserved baseline and turn everything else red.
     */
    XSetForeground(display, gc, red);
    CHECK(XFillRectangle(display, window, gc, 0, 0, W, H),
          "shape: post-mask fill failed");

    XImage *readback =
        XGetImage(display, window, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(readback, "shape: XGetImage failed");
    unsigned long inside = XGetPixel(readback, HOLE_X + 1, HOLE_Y + 1);
    unsigned long outside = XGetPixel(readback, 1, 1);
    CHECK(inside == holeBaseline,
          "shape: inside-hole pixel lost its preserved baseline");
    CHECK(outside != outsideBaseline,
          "shape: outside-hole pixel did not receive the red fill");
    XDestroyImage(readback);

    /* Remove the mask and verify that a fresh fill now reaches the hole. */
    XShapeCombineMask(display, window, ShapeBounding, 0, 0, None, ShapeSet);
    XSetForeground(display, gc, red);
    CHECK(XFillRectangle(display, window, gc, 0, 0, W, H),
          "shape: post-uninstall fill failed");
    XImage *readback2 =
        XGetImage(display, window, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(readback2, "shape: second XGetImage failed");
    unsigned long after = XGetPixel(readback2, HOLE_X + 1, HOLE_Y + 1);
    CHECK(after != holeBaseline,
          "shape: hole still preserved after mask removed");
    XDestroyImage(readback2);

    /* repaintBoundingMask paints the masked-out area black. Reusing the same
     * unmodified GC afterwards must still draw red, not black left behind by a
     * stale SDL draw-state cache entry.
     */
    GC otherGC = XCreateGC(display, window, 0, NULL);
    CHECK(otherGC, "shape: cache-check GC creation failed");
    XSetForeground(display, otherGC, blue);
    CHECK(XFillRectangle(display, window, otherGC, 0, 0, W, H),
          "shape: pre-combine contrast fill failed");
    XFreeGC(display, otherGC);
    CHECK(XFillRectangle(display, window, gc, 0, 0, 1, 1),
          "shape: pre-combine cache-seed fill failed");
    XShapeCombineMask(display, window, ShapeBounding, 0, 0, mask, ShapeSet);
    CHECK(XFillRectangle(display, window, gc, 0, 0, W, H),
          "shape: post-combine cached-GC fill failed");
    CHECK(pixel_at(display, window, 1, 1) == after,
          "shape: XShapeCombineMask poisoned SDL draw state cache");

    /* Seed the draw cache with the red GC. The rectangle must avoid the hole:
     * a fill that restores masked pixels invalidates the cache, and the check
     * below would then pass without the fix.
     */
    CHECK(XFillRectangle(display, window, gc, 0, 0, HOLE_X, HOLE_Y),
          "shape: pre-offset cache-seed fill failed");
    XShapeOffsetShape(display, window, ShapeBounding, 1, 0);
    CHECK(XFillRectangle(display, window, gc, 0, 0, W, H),
          "shape: post-offset cached-GC fill failed");
    CHECK(pixel_at(display, window, HOLE_X, HOLE_Y) == after,
          "shape: XShapeOffsetShape poisoned SDL draw state cache");

    XFreePixmap(display, smallMask);
    XFreePixmap(display, sparseMask);
    XFreePixmap(display, mask);
    XFreeGC(display, gc);
    XDestroyWindow(display, window);
    return 1;
}

/* Bounding and clip masks must compose by intersection: a pixel is preserved
 * when EITHER mask excludes it. Install two disjoint holes, one via
 * ShapeBounding and one via ShapeClip, and verify that pixels in either hole
 * survive the post-mask fill while pixels admitted by both masks are
 * overwritten.
 */
static int test_shape_mask_intersection(Display *display)
{
    enum { W = 20, H = 20 };

    /* The bounding hole sits in the top-left quadrant, the clip hole in the
     * bottom-right; they don't overlap so each verifies one mask independently.
     */
    enum { B_X = 4, B_Y = 4, B_W = 4, B_H = 4 };
    enum { C_X = 12, C_Y = 12, C_W = 4, C_H = 4 };

    Window root = DefaultRootWindow(display);
    int screen = DefaultScreen(display);
    int depth = DefaultDepth(display, screen);

    Window window = XCreateSimpleWindow(display, root, 0, 0, W, H, 0, 0, 0);
    CHECK(window != None, "intersect: window creation failed");
    CHECK(XMapWindow(display, window), "intersect: window map failed");
    GC gc = XCreateGC(display, window, 0, NULL);
    CHECK(gc, "intersect: GC creation failed");

    Pixmap boundingMask = XCreatePixmap(display, window, W, H, depth);
    CHECK(boundingMask != None, "intersect: bounding pixmap failed");
    Pixmap clipMask = XCreatePixmap(display, window, W, H, depth);
    CHECK(clipMask != None, "intersect: clip pixmap failed");
    GC maskGC = XCreateGC(display, boundingMask, 0, NULL);
    CHECK(maskGC, "intersect: mask GC failed");
    XSetForeground(display, maskGC, 0xFFFFFFFF);
    CHECK(XFillRectangle(display, boundingMask, maskGC, 0, 0, W, H),
          "intersect: bounding white failed");
    CHECK(XFillRectangle(display, clipMask, maskGC, 0, 0, W, H),
          "intersect: clip white failed");
    XSetForeground(display, maskGC, 0xFF000000);
    CHECK(XFillRectangle(display, boundingMask, maskGC, B_X, B_Y, B_W, B_H),
          "intersect: bounding hole failed");
    CHECK(XFillRectangle(display, clipMask, maskGC, C_X, C_Y, C_W, C_H),
          "intersect: clip hole failed");
    XFreeGC(display, maskGC);

    XSetForeground(display, gc, 0xFF0000FF);
    CHECK(XFillRectangle(display, window, gc, 0, 0, W, H),
          "intersect: baseline fill failed");

    XShapeCombineMask(display, window, ShapeBounding, 0, 0, boundingMask,
                      ShapeSet);
    XShapeCombineMask(display, window, ShapeClip, 0, 0, clipMask, ShapeSet);

    XImage *baseline =
        XGetImage(display, window, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(baseline, "intersect: baseline XGetImage failed");
    unsigned long bHoleBaseline = XGetPixel(baseline, B_X + 1, B_Y + 1);
    unsigned long cHoleBaseline = XGetPixel(baseline, C_X + 1, C_Y + 1);
    unsigned long openBaseline = XGetPixel(baseline, W / 2, 1);
    XDestroyImage(baseline);

    XSetForeground(display, gc, 0xFFFF0000);
    CHECK(XFillRectangle(display, window, gc, 0, 0, W, H),
          "intersect: post-mask fill failed");

    XImage *readback =
        XGetImage(display, window, 0, 0, W, H, AllPlanes, ZPixmap);
    CHECK(readback, "intersect: XGetImage failed");
    unsigned long bHole = XGetPixel(readback, B_X + 1, B_Y + 1);
    unsigned long cHole = XGetPixel(readback, C_X + 1, C_Y + 1);
    unsigned long openPixel = XGetPixel(readback, W / 2, 1);
    CHECK(bHole == bHoleBaseline,
          "intersect: bounding-only hole was overwritten");
    CHECK(cHole == cHoleBaseline, "intersect: clip-only hole was overwritten");
    CHECK(openPixel != openBaseline,
          "intersect: pixel admitted by both masks was not drawn");
    XDestroyImage(readback);

    XFreePixmap(display, boundingMask);
    XFreePixmap(display, clipMask);
    XFreeGC(display, gc);
    XDestroyWindow(display, window);
    return 1;
}

/* What later draws and reads must not lose: text under image text, bits in the
 * RGBA layout, the root's own pixels and a parent's beside a child.
 */
static int test_kept_pixels(Display *display)
{
    enum { SIDE = 40 };
    Window root = DefaultRootWindow(display);
    XSetWindowAttributes attributes = {.override_redirect = True};
    Window window = XCreateWindow(
        display, root, 0, 0, SIDE, SIDE, 0, CopyFromParent, InputOutput,
        CopyFromParent, CWOverrideRedirect | CWBackPixel, &attributes);
    Window child =
        XCreateSimpleWindow(display, window, 0, 0, 10, 10, 0, 0, 0xff00);
    CHECK(window != None && child != None, "kept pixels: no windows");
    XMapWindow(display, window);
    GC gc = XCreateGC(display, window, 0, NULL);
    CHECK(gc != NULL, "kept pixels: no GC");
    XFontStruct *font = XLoadQueryFont(display, "fixed");
    CHECK(font != NULL, "kept pixels: no font");
    XSetFont(display, gc, font->fid);
    XSetForeground(display, gc, 0xffffff);

    for (int rop = 0; rop < 2; rop++) {
        XSetFunction(display, gc, GXcopy);
        XDrawString(display, window, gc, 5, 30, "A", 1);
        XSetFunction(display, gc, rop ? GXxor : GXcopy);
        XDrawImageString(display, window, gc, 5, 30, "A", 1);
        XImage *text =
            XGetImage(display, window, 0, 0, SIDE, SIDE, AllPlanes, ZPixmap);
        CHECK(text != NULL, "kept pixels: no text readback");
        int inked = 0;
        for (int y = 0; y < SIDE; y++)
            for (int x = 0; x < SIDE; x++)
                inked += (XGetPixel(text, x, y) & 0xffffff) != 0;
        XDestroyImage(text);
        CHECK(inked > 0, "kept pixels: image text erased itself");
    }

    /* A shape reaches no further than its window. */
    XRectangle wide = {0, 0, 20, 10};
    XShapeCombineRectangles(display, child, ShapeBounding, 0, 0, &wide, 1,
                            ShapeSet, Unsorted);
    XMapWindow(display, child);
    XSetFunction(display, gc, GXcopy);
    XFillRectangle(display, window, gc, 0, 0, SIDE, SIDE);
    XClearArea(display, window, 0, 0, SIDE, 10, False);
    XImage *beside =
        XGetImage(display, window, 15, 5, 1, 1, AllPlanes, ZPixmap);
    CHECK(beside != NULL, "kept pixels: no window readback");
    unsigned long pixel = XGetPixel(beside, 0, 0) & 0xffffff;
    XDestroyImage(beside);
    CHECK(pixel == 0, "kept pixels: a shape hid its parent beside the child");

    /* Pixels in the RGBA layout take a raster op like any other. */
    Pixmap pixmap = XCreatePixmap(display, window, 1, 1, 24);
    XSetForeground(display, gc, 0);
    XFillRectangle(display, pixmap, gc, 0, 0, 1, 1);
    uint32_t word = 0x112233ff;
    XImage *rgba = XCreateImage(display, NULL, 24, ZPixmap, 0, (char *) &word,
                                1, 1, 32, 4);
    CHECK(rgba != NULL, "kept pixels: no image");
    rgba->red_mask = 0xff000000;
    rgba->green_mask = 0x00ff0000;
    rgba->blue_mask = 0x0000ff00;
    XSetFunction(display, gc, GXor);
    XPutImage(display, pixmap, gc, rgba, 0, 0, 0, 0, 1, 1);
    rgba->data = NULL;
    XDestroyImage(rgba);
    XImage *stored = XGetImage(display, pixmap, 0, 0, 1, 1, AllPlanes, ZPixmap);
    CHECK(stored != NULL, "kept pixels: no pixmap readback");
    pixel = XGetPixel(stored, 0, 0) & 0xffffff;
    XDestroyImage(stored);
    CHECK(pixel == 0x112233, "kept pixels: a raster op misread RGBA rows");

    /* A clip out of range hides everything instead of wrapping around. */
    XRectangle clip = {1, 0, 1, 1};
    XSetClipRectangles(display, gc, INT_MAX, 0, &clip, 1, Unsorted);
    XSetFunction(display, gc, GXset);
    XFillRectangle(display, pixmap, gc, 0, 0, 1, 1);
    stored = XGetImage(display, pixmap, 0, 0, 1, 1, AllPlanes, ZPixmap);
    CHECK(stored != NULL, "kept pixels: no clipped readback");
    pixel = XGetPixel(stored, 0, 0) & 0xffffff;
    XDestroyImage(stored);
    CHECK(pixel == 0x112233, "kept pixels: a far clip let a fill through");

    /* Clearing the root exposes it, though it has no region of its own. */
    XEvent event;
    XSync(display, True);
    XSelectInput(display, root, ExposureMask);
    XClearArea(display, root, 0, 0, 1, 1, True);
    Bool exposed = XCheckTypedWindowEvent(display, root, Expose, &event);
    XSelectInput(display, root, NoEventMask);
    CHECK(exposed, "kept pixels: clearing the root sent no Expose");

    /* An empty plane mask does not excuse a bad drawable. */
    last_error_count = 0;
    int (*oldHandler)(Display *, XErrorEvent *) =
        XSetErrorHandler(record_error);
    XImage *none = XGetImage(display, None, 0, 0, 1, 1, 0, XYPixmap);
    XSetErrorHandler(oldHandler);
    CHECK(!none && last_error_count == 1,
          "kept pixels: reading no drawable raised no error");

    XFreePixmap(display, pixmap);
    XFreeFont(display, font);
    XFreeGC(display, gc);
    XDestroyWindow(display, window);
    return 1;
}

/* What a line paints past its points, a miter tip or the long cap of a dash,
 * must stay inside the shape of the window.
 */
static int test_shape_line_tips(Display *display)
{
    XSetWindowAttributes attributes = {.override_redirect = True};
    Window parent =
        XCreateWindow(display, DefaultRootWindow(display), 0, 0, 80, 80, 0,
                      CopyFromParent, InputOutput, CopyFromParent,
                      CWOverrideRedirect | CWBackPixel, &attributes);
    Window window =
        XCreateWindow(display, parent, 0, 0, 80, 80, 0, CopyFromParent,
                      InputOutput, CopyFromParent, CWBackPixel, &attributes);
    CHECK(parent != None && window != None, "shape line: no windows");
    XMapWindow(display, window);
    XMapWindow(display, parent);
    GC gc = XCreateGC(display, window, 0, NULL);
    CHECK(gc != NULL, "shape line: no GC");
    XSetForeground(display, gc, 0xffffff);
    XSetBackground(display, gc, 0xffffff);

    static const struct {
        XPoint points[4];
        int count, width, line, cap, rows;
        const char *failure;
    } cases[] = {
        {{{37, 5}, {45, 42}, {53, 5}},
         3,
         8,
         LineSolid,
         CapButt,
         50,
         "shape line: miter tip escaped the shape"},
        {{{20, 10}, {22, 20}, {24, 10}},
         3,
         1,
         LineSolid,
         CapButt,
         22,
         "shape line: thin miter tip escaped the shape"},
        {{{30, 30}, {20, 40}},
         2,
         10,
         LineSolid,
         CapProjecting,
         46,
         "shape line: projecting cap escaped the shape"},
        {{{45, 42}, {37, 5}, {53, 5}, {45, 42}},
         4,
         8,
         LineDoubleDash,
         CapButt,
         50,
         "shape line: closing miter tip escaped the shape"},
        {{{20, 25}, {20, 8}, {35, 12}, {20, 25}},
         4,
         4,
         LineOnOffDash,
         CapProjecting,
         32,
         "shape line: long cap escaped the shape"},
    };
    static const char dashes[] = {3, 2};
    XSetDashes(display, gc, 0, dashes, 2);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        XRectangle shape = {0, 0, 80, (unsigned short) cases[i].rows};
        XShapeCombineRectangles(display, window, ShapeBounding, 0, 0, &shape, 1,
                                ShapeSet, Unsorted);
        XClearWindow(display, parent);
        XClearWindow(display, window);
        XSetLineAttributes(display, gc, (unsigned) cases[i].width,
                           cases[i].line, cases[i].cap, JoinMiter);
        XDrawLines(display, window, gc, (XPoint *) cases[i].points,
                   cases[i].count, CoordModeOrigin);
        XSync(display, False);
        XImage *image =
            XGetImage(display, parent, 0, 0, 80, 80, AllPlanes, ZPixmap);
        CHECK(image != NULL, "shape line: XGetImage failed");
        int painted[2] = {0, 0}; /* inside the shape and outside */
        for (int y = 0; y < 80; y++)
            for (int x = 0; x < 80; x++)
                painted[y >= cases[i].rows] +=
                    (XGetPixel(image, x, y) & 0xffffff) != 0;
        XDestroyImage(image);
        CHECK(painted[0] > 0, "shape line: nothing drawn");
        CHECK(painted[1] == 0, cases[i].failure);
    }
    XFreeGC(display, gc);
    XDestroyWindow(display, parent);
    return 1;
}

/* The X server takes no depth it does not offer, and none for InputOnly. */
static int test_window_depths(Display *display)
{
    static const struct {
        int depth, clazz, error;
    } cases[] = {
        {CopyFromParent, InputOutput, 0}, {24, InputOutput, 0},
        {-1, InputOutput, BadMatch},      {7, InputOutput, BadMatch},
        {40, InputOutput, BadMatch},      {CopyFromParent, InputOnly, 0},
        {24, InputOnly, BadMatch},        {-1, InputOnly, BadMatch},
    };
    for (size_t i = 0; i < ARRAY_LENGTH(cases); i++) {
        last_error_code = 0;
        XErrorHandler old = XSetErrorHandler(record_error);
        Window window = XCreateWindow(display, DefaultRootWindow(display), 0, 0,
                                      9, 9, 0, cases[i].depth, cases[i].clazz,
                                      CopyFromParent, 0, NULL);
        XSync(display, False);
        XSetErrorHandler(old);
        CHECK(last_error_code == cases[i].error,
              "window depth: wrong error for a depth");
        CHECK((window != None) == !cases[i].error,
              "window depth: window does not match the error");
        if (window != None)
            XDestroyWindow(display, window);
    }
    return 1;
}

static int test_shape_combine_ops(Display *display)
{
    enum { W = 16, H = 10, MW = 8, MH = 6 };
    Window root = DefaultRootWindow(display);
    int screen = DefaultScreen(display);
    int depth = DefaultDepth(display, screen);
    Window window = XCreateSimpleWindow(display, root, 0, 0, W, H, 0, 0, 0);
    CHECK(window != None, "combine: window creation failed");

    Pixmap base = XCreatePixmap(display, window, MW, MH, depth);
    Pixmap src = XCreatePixmap(display, window, MW, MH, depth);
    CHECK(base != None && src != None, "combine: pixmap creation failed");
    GC gc = XCreateGC(display, base, 0, NULL);
    CHECK(gc, "combine: GC creation failed");
    XSetForeground(display, gc, 0xFFFFFFFF);
    CHECK(XFillRectangle(display, base, gc, 0, 0, MW, MH),
          "combine: base fill failed");
    CHECK(XFillRectangle(display, src, gc, 0, 0, MW, MH),
          "combine: source fill failed");

    Bool bShaped = False;
    Bool cShaped = False;
    int xbs = 0, ybs = 0, xcs = 0, ycs = 0;
    unsigned int wbs = 0, hbs = 0, wcs = 0, hcs = 0;

    XShapeCombineMask(display, window, ShapeBounding, 0, 0, base, ShapeSet);
    XShapeCombineMask(display, window, ShapeBounding, 4, 0, src, ShapeUnion);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "combine: union query failed");
    CHECK(bShaped && xbs == 0 && ybs == 0 && wbs == 12 && hbs == 6,
          "combine: ShapeUnion did not expand extents");

    XShapeCombineMask(display, window, ShapeBounding, 0, 0, base, ShapeSet);
    XShapeCombineMask(display, window, ShapeBounding, 4, 0, src,
                      ShapeIntersect);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "combine: intersect query failed");
    CHECK(bShaped && xbs == 4 && ybs == 0 && wbs == 4 && hbs == 6,
          "combine: ShapeIntersect did not shrink extents");

    XShapeCombineMask(display, window, ShapeBounding, 0, 0, base, ShapeSet);
    XShapeCombineMask(display, window, ShapeBounding, 4, 0, src, ShapeSubtract);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "combine: subtract query failed");
    CHECK(bShaped && xbs == 0 && ybs == 0 && wbs == 4 && hbs == 6,
          "combine: ShapeSubtract did not remove source region");

    XShapeCombineMask(display, window, ShapeBounding, 0, 0, base, ShapeSet);
    XShapeCombineMask(display, window, ShapeBounding, 4, 0, src, ShapeInvert);
    CHECK(XShapeQueryExtents(display, window, &bShaped, &xbs, &ybs, &wbs, &hbs,
                             &cShaped, &xcs, &ycs, &wcs, &hcs),
          "combine: invert query failed");
    CHECK(bShaped && xbs == 8 && ybs == 0 && wbs == 4 && hbs == 6,
          "combine: ShapeInvert did not compute source-minus-dest");

    XFreeGC(display, gc);
    XFreePixmap(display, src);
    XFreePixmap(display, base);
    XDestroyWindow(display, window);
    return 1;
}

/* Sibling-occlusion clipping regression. Two child windows overlap on the same
 * parent; we raise one above the other, then fill the lower window's full area
 * and assert that pixels mapping to the upper sibling's frame were NOT touched.
 * Without the cached visibleRegion clip, the lower window's draw would "punch
 * through" the upper sibling on the shared backing texture; with it, those
 * pixels stay at their pre-draw value.
 */
static int test_sibling_occlusion_clip(Display *display)
{
    enum { W = 64, H = 48 };
    enum { LOWER_X = 4, LOWER_Y = 4, LOWER_W = 32, LOWER_H = 32 };
    enum { UPPER_X = 20, UPPER_Y = 12, UPPER_W = 24, UPPER_H = 24 };
    Window root = RootWindow(display, DefaultScreen(display));
    Window parent = XCreateSimpleWindow(display, root, 0, 0, W, H, 0, 0, 0);
    CHECK(parent != None, "sibling: parent creation failed");
    Window lower = XCreateSimpleWindow(display, parent, LOWER_X, LOWER_Y,
                                       LOWER_W, LOWER_H, 0, 0, 0);
    Window upper = XCreateSimpleWindow(display, parent, UPPER_X, UPPER_Y,
                                       UPPER_W, UPPER_H, 0, 0, 0);
    CHECK(lower != None && upper != None, "sibling: children creation failed");
    CHECK(XMapWindow(display, parent), "sibling: parent map failed");
    CHECK(XMapWindow(display, lower), "sibling: lower map failed");
    CHECK(XMapWindow(display, upper), "sibling: upper map failed");

    GC gc = XCreateGC(display, parent, 0, NULL);
    CHECK(gc != NULL, "sibling: GC creation failed");

    unsigned long warmColor = 0xFF778899;
    CHECK(XSetForeground(display, gc, warmColor),
          "sibling: warm foreground setup failed");
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "sibling: warm fill failed");

    CHECK(XRaiseWindow(display, upper),
          "sibling: raise upper above lower failed");

    unsigned long baselineColor = 0xFF445566;
    unsigned long lowerColor = 0xFF112233;
    CHECK(XSetForeground(display, gc, baselineColor),
          "sibling: baseline foreground setup failed");

    /* Pre-fill the entire lower window to give every pixel inside it a stable
     * baseline. With sibling occlusion clipping, the pixels that fall under
     * "upper" do not receive the baseline either, so the test captures the
     * actual pre-test pixel at the probe coordinate and uses it as the
     * "untouched" reference for both assertions below.
     */
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "sibling: baseline fill failed");

    /* The probe point sits in the overlap: lower-local (LOWER overlaps UPPER
     * starting at upperX - lowerX, upperY - lowerY). Pick a pixel inside the
     * overlap and a pixel outside it, both expressed in lower-local coords.
     */
    int probeInsideX = (UPPER_X - LOWER_X) + 4;
    int probeInsideY = (UPPER_Y - LOWER_Y) + 4;
    int probeOutsideX = 2, probeOutsideY = 2;

    XImage *pre =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(pre != NULL, "sibling: pre XGetImage failed");
    unsigned long preInside = XGetPixel(pre, probeInsideX, probeInsideY);
    unsigned long preOutside = XGetPixel(pre, probeOutsideX, probeOutsideY);
    XDestroyImage(pre);

    CHECK(XSetForeground(display, gc, lowerColor),
          "sibling: lower color setup failed");
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "sibling: post-baseline fill failed");

    XImage *post =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(post != NULL, "sibling: post XGetImage failed");
    unsigned long postInside = XGetPixel(post, probeInsideX, probeInsideY);
    unsigned long postOutside = XGetPixel(post, probeOutsideX, probeOutsideY);
    XDestroyImage(post);

    /* The non-occluded outside pixel must have received the new fill; the
     * occluded inside pixel must have kept its pre-fill value.
     */
    CHECK(postOutside != preOutside,
          "sibling: outside-overlap pixel did not receive the fill");
    CHECK(postInside == preInside,
          "sibling: fill punched through the upper sibling");

    XFreeGC(display, gc);
    XDestroyWindow(display, upper);
    XDestroyWindow(display, lower);
    XDestroyWindow(display, parent);
    return 1;
}

static int test_sibling_occlusion_respects_shape(Display *display)
{
    enum { W = 64, H = 48 };
    enum { LOWER_X = 4, LOWER_Y = 4, LOWER_W = 32, LOWER_H = 32 };
    enum { UPPER_X = 20, UPPER_Y = 12, UPPER_W = 24, UPPER_H = 24 };
    Window root = RootWindow(display, DefaultScreen(display));
    int screen = DefaultScreen(display);
    int depth = DefaultDepth(display, screen);
    Window parent = XCreateSimpleWindow(display, root, 0, 0, W, H, 0, 0, 0);
    CHECK(parent != None, "shape sibling: parent creation failed");
    Window lower = XCreateSimpleWindow(display, parent, LOWER_X, LOWER_Y,
                                       LOWER_W, LOWER_H, 0, 0, 0);
    Window upper = XCreateSimpleWindow(display, parent, UPPER_X, UPPER_Y,
                                       UPPER_W, UPPER_H, 0, 0, 0);
    CHECK(lower != None && upper != None,
          "shape sibling: children creation failed");

    Pixmap mask = XCreatePixmap(display, upper, UPPER_W, UPPER_H, depth);
    CHECK(mask != None, "shape sibling: mask creation failed");
    GC maskGC = XCreateGC(display, mask, 0, NULL);
    CHECK(maskGC != NULL, "shape sibling: mask GC creation failed");
    XSetForeground(display, maskGC, 0x00000000);
    CHECK(XFillRectangle(display, mask, maskGC, 0, 0, UPPER_W, UPPER_H),
          "shape sibling: mask black fill failed");
    XSetForeground(display, maskGC, 0xFFFFFFFF);
    CHECK(XFillRectangle(display, mask, maskGC, 0, 0, UPPER_W / 2, UPPER_H),
          "shape sibling: mask white fill failed");
    XShapeCombineMask(display, upper, ShapeBounding, 0, 0, mask, ShapeSet);

    CHECK(XMapWindow(display, parent), "shape sibling: parent map failed");
    CHECK(XMapWindow(display, lower), "shape sibling: lower map failed");
    CHECK(XMapWindow(display, upper), "shape sibling: upper map failed");
    CHECK(XRaiseWindow(display, upper),
          "shape sibling: raise upper above lower failed");

    GC gc = XCreateGC(display, parent, 0, NULL);
    CHECK(gc != NULL, "shape sibling: GC creation failed");
    unsigned long baselineColor = 0xFF102030;
    unsigned long lowerColor = 0xFF405060;
    CHECK(XSetForeground(display, gc, baselineColor),
          "shape sibling: baseline foreground setup failed");
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "shape sibling: baseline fill failed");

    int activeX = UPPER_X - LOWER_X + 2;
    int transparentX = UPPER_X - LOWER_X + UPPER_W / 2 + 2;
    int probeY = UPPER_Y - LOWER_Y + 4;

    XImage *pre =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(pre != NULL, "shape sibling: pre XGetImage failed");
    unsigned long preActive = XGetPixel(pre, activeX, probeY);
    unsigned long preTransparent = XGetPixel(pre, transparentX, probeY);
    XDestroyImage(pre);

    CHECK(XSetForeground(display, gc, lowerColor),
          "shape sibling: lower color setup failed");
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "shape sibling: lower fill failed");

    XImage *post =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(post != NULL, "shape sibling: post XGetImage failed");
    unsigned long postActive = XGetPixel(post, activeX, probeY);
    unsigned long postTransparent = XGetPixel(post, transparentX, probeY);
    XDestroyImage(post);

    CHECK(postActive == preActive,
          "shape sibling: fill punched through active shape");
    CHECK(postTransparent != preTransparent,
          "shape sibling: transparent shape area stayed clipped");

    XShapeCombineMask(display, upper, ShapeBounding, 0, 0, None, ShapeSet);
    XImage *preClear =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(preClear != NULL, "shape sibling: pre-clear XGetImage failed");
    unsigned long preClearTransparent =
        XGetPixel(preClear, transparentX, probeY);
    XDestroyImage(preClear);

    CHECK(XSetForeground(display, gc, 0xFF708090),
          "shape sibling: cleared lower color setup failed");
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "shape sibling: cleared lower fill failed");

    XImage *postClear =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(postClear != NULL, "shape sibling: post-clear XGetImage failed");
    unsigned long postClearTransparent =
        XGetPixel(postClear, transparentX, probeY);
    XDestroyImage(postClear);

    CHECK(postClearTransparent == preClearTransparent,
          "shape sibling: cleared shape did not restore rectangle occlusion");

    XFreeGC(display, gc);
    XFreeGC(display, maskGC);
    XFreePixmap(display, mask);
    XDestroyWindow(display, upper);
    XDestroyWindow(display, lower);
    XDestroyWindow(display, parent);
    return 1;
}

/* A bounding shape hides nothing outside its own window, however far it
 * extends. Xvfb draws there too.
 */
static int test_sibling_occlusion_shape_ends_at_frame(Display *display)
{
    enum { W = 72, H = 48 };
    enum { LOWER_X = 4, LOWER_Y = 8, LOWER_W = 32, LOWER_H = 24 };
    enum { UPPER_X = 44, UPPER_Y = 8, UPPER_W = 8, UPPER_H = 16 };
    enum { MASK_W = 32, MASK_H = 16, MASK_OFFSET_X = -24 };
    Window root = RootWindow(display, DefaultScreen(display));
    int screen = DefaultScreen(display);
    int depth = DefaultDepth(display, screen);
    Window parent = XCreateSimpleWindow(display, root, 0, 0, W, H, 0, 0, 0);
    CHECK(parent != None, "shape extent: parent creation failed");
    Window lower = XCreateSimpleWindow(display, parent, LOWER_X, LOWER_Y,
                                       LOWER_W, LOWER_H, 0, 0, 0);
    Window upper = XCreateSimpleWindow(display, parent, UPPER_X, UPPER_Y,
                                       UPPER_W, UPPER_H, 0, 0, 0);
    CHECK(lower != None && upper != None,
          "shape extent: children creation failed");

    Pixmap mask = XCreatePixmap(display, upper, MASK_W, MASK_H, depth);
    CHECK(mask != None, "shape extent: mask creation failed");
    GC maskGC = XCreateGC(display, mask, 0, NULL);
    CHECK(maskGC != NULL, "shape extent: mask GC creation failed");
    XSetForeground(display, maskGC, 0xFFFFFFFF);
    CHECK(XFillRectangle(display, mask, maskGC, 0, 0, MASK_W, MASK_H),
          "shape extent: mask fill failed");
    XShapeCombineMask(display, upper, ShapeBounding, MASK_OFFSET_X, 0, mask,
                      ShapeSet);

    CHECK(XMapWindow(display, parent), "shape extent: parent map failed");
    CHECK(XMapWindow(display, lower), "shape extent: lower map failed");
    CHECK(XMapWindow(display, upper), "shape extent: upper map failed");
    CHECK(XRaiseWindow(display, upper),
          "shape extent: raise upper above lower failed");

    GC gc = XCreateGC(display, parent, 0, NULL);
    CHECK(gc != NULL, "shape extent: GC creation failed");
    CHECK(XSetForeground(display, gc, 0xFF203040),
          "shape extent: baseline foreground setup failed");
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "shape extent: baseline fill failed");

    int underX = UPPER_X + MASK_OFFSET_X - LOWER_X + 2;
    int underY = UPPER_Y - LOWER_Y + 2;
    int openX = 2, openY = 2;

    XImage *pre =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(pre != NULL, "shape extent: pre XGetImage failed");
    unsigned long preUnder = XGetPixel(pre, underX, underY);
    unsigned long preOpen = XGetPixel(pre, openX, openY);
    XDestroyImage(pre);

    CHECK(XSetForeground(display, gc, 0xFF506070),
          "shape extent: lower color setup failed");
    CHECK(XFillRectangle(display, lower, gc, 0, 0, LOWER_W, LOWER_H),
          "shape extent: lower fill failed");

    XImage *post =
        XGetImage(display, lower, 0, 0, LOWER_W, LOWER_H, AllPlanes, ZPixmap);
    CHECK(post != NULL, "shape extent: post XGetImage failed");
    unsigned long postUnder = XGetPixel(post, underX, underY);
    unsigned long postOpen = XGetPixel(post, openX, openY);
    XDestroyImage(post);

    CHECK(postUnder != preUnder,
          "shape extent: a shape hid pixels outside its window");
    CHECK(postOpen != preOpen,
          "shape extent: open lower pixel did not receive fill");

    XFreeGC(display, gc);
    XFreeGC(display, maskGC);
    XFreePixmap(display, mask);
    XDestroyWindow(display, upper);
    XDestroyWindow(display, lower);
    XDestroyWindow(display, parent);
    return 1;
}

static int test_timeline_counters(Display *display)
{
    /* Counters always increment regardless of LIBX11_COMPAT_TIMELINE so Phase
     * 3's wait-converge works in an untapped build.
     */
    uint64_t baseExpose = timelineCounter(TIMELINE_KIND_EXPOSE);
    uint64_t baseConfigure = timelineCounter(TIMELINE_KIND_CONFIGURE);
    uint64_t baseDestroy = timelineCounter(TIMELINE_KIND_DESTROY);

    Window root = RootWindow(display, DefaultScreen(display));
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, 64, 64, 0,
                            BlackPixel(display, 0), WhitePixel(display, 0));
    CHECK(window != None, "XCreateSimpleWindow returned None");
    XSelectInput(display, window, ExposureMask | StructureNotifyMask);
    XMapWindow(display, window);

    /* configureWindow taps emit on geometry mutation; resize twice. */
    XResizeWindow(display, window, 96, 96);
    XResizeWindow(display, window, 128, 128);

    XDestroyWindow(display, window);

    CHECK(timelineCounter(TIMELINE_KIND_CONFIGURE) > baseConfigure,
          "configure counter did not advance");
    CHECK(timelineCounter(TIMELINE_KIND_DESTROY) > baseDestroy,
          "destroy counter did not advance");

    /* Don't assert Expose: dummy SDL driver may not always deliver one in the
     * time check_test gives, and the unit-test path runs synchronously without
     * an event pump iteration.
     */
    (void) baseExpose;
    return 1;
}

static int test_timeline_wait_converge_idle(Display *display)
{
    (void) display;

    int rc = timelineWaitConverge(timelineNowMs(), 1, 2, 16, 32, 50);
    CHECK(rc == 1, "idle wait-converge did not settle");
    return 1;
}

static int test_state_snapshot(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));
    Window window =
        XCreateSimpleWindow(display, root, 0, 0, 100, 80, 0,
                            BlackPixel(display, 0), WhitePixel(display, 0));
    CHECK(window != None, "XCreateSimpleWindow returned None");
    Atom wm_class_atom = XInternAtom(display, "WM_CLASS", False);
    XChangeProperty(display, window, wm_class_atom, XA_STRING, 8,
                    PropModeReplace, (const unsigned char *) "TestProbe", 9);

    /* The snapshot tracks WM_PROTOCOLS by compile-time constant
     * (TRACKED_ATOMS), so the atom a client interns and stores must equal that
     * fixed predefined id, not a dynamically assigned one. Guard the invariant
     * directly: it holds even in the unit environment where the SDL round-trip
     * below may not drain.
     */
    Atom wm_protocols_atom = XInternAtom(display, "WM_PROTOCOLS", False);
    Atom wm_delete_atom = XInternAtom(display, "WM_DELETE_WINDOW", False);
    CHECK(wm_protocols_atom == WM_PROTOCOLS,
          "WM_PROTOCOLS did not intern to its predefined id");
    CHECK(wm_delete_atom == WM_DELETE_WINDOW,
          "WM_DELETE_WINDOW did not intern to its predefined id");
    Atom protocols[] = {wm_delete_atom};
    XChangeProperty(display, window, wm_protocols_atom, XA_ATOM, 32,
                    PropModeReplace, (const unsigned char *) protocols, 1);
    XMapWindow(display, window);

    /* mkstemp under $TMPDIR (falls back to /tmp) so parallel test runs and
     * symlink-attack vectors on a shared multi-user /tmp do not collide. The
     * temp file gets unlinked after readback.
     */
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !*tmpdir)
        tmpdir = "/tmp";
    char path[256];
    int written =
        snprintf(path, sizeof(path),
                 "%s/libx11-compat-state-snapshot-check.XXXXXX", tmpdir);
    CHECK(written > 0 && (size_t) written < sizeof(path),
          "snapshot path template truncated");
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp failed");

    /* stateSnapshotRequestAndWait reopens the path with fopen("w") on the main
     * thread; close our fd so the open does not race the kernel handle.
     */
    close(fd);

    int rc = stateSnapshotRequestAndWait(path);

    /* In the unit-test environment the SDL event pump may not drain the
     * SDL_USEREVENT round-trip; treat -4 (timed-out wait) as a soft skip but
     * still verify that the request was at least dispatched without a hard
     * error.
     */
    int hard_error = !(rc == 0 || rc == -4);
    if (rc == 0) {
        FILE *fp = fopen(path, "r");
        if (fp) {
            /* Read the whole file: the snapshot enumerates up to
             * UI_SNAPSHOT_MAX_WINDOWS records, so the target window's record
             * can sit past a fixed-size prefix and a stored-record needle would
             * false-fail on truncation.
             */
            fseek(fp, 0, SEEK_END);
            long jsonLen = ftell(fp);
            rewind(fp);
            char *json = jsonLen > 0 ? malloc((size_t) jsonLen + 1) : NULL;
            if (json) {
                size_t r = fread(json, 1, (size_t) jsonLen, fp);
                json[r] = '\0';
            }
            fclose(fp);
            if (!json) {
                fprintf(stderr, "%s:%d: snapshot JSON read failed\n", __FILE__,
                        __LINE__);
                failures++;
                unlink(path);
                XDestroyWindow(display, window);
                return 0;
            }

            /* Match the stored record, not just the tracked slot: every tracked
             * atom emits a record even when absent (source "none"), so a bare
             * "atom":129 needle would pass without the property being captured.
             * Require format 32, length 1, source "stored", exactly the
             * XA_ATOM[1] value written above.
             */
            char needle[96];
            snprintf(needle, sizeof(needle),
                     "\"atom\":%lu,\"format\":32,\"length\":1,"
                     "\"source\":\"stored\"",
                     (unsigned long) WM_PROTOCOLS);
            if (!strstr(json, "\"focused_window\"") || !strstr(json, needle)) {
                fprintf(stderr,
                        "%s:%d: snapshot JSON missing focused_window or "
                        "stored WM_PROTOCOLS record\n",
                        __FILE__, __LINE__);
                failures++;
                free(json);
                unlink(path);
                XDestroyWindow(display, window);
                return 0;
            }
            free(json);
        } else {
            fprintf(stderr, "%s:%d: snapshot JSON file missing\n", __FILE__,
                    __LINE__);
            failures++;
            unlink(path);
            XDestroyWindow(display, window);
            return 0;
        }
    }
    unlink(path);
    CHECK(!hard_error, "stateSnapshotRequestAndWait hard error");

    XDestroyWindow(display, window);
    return 1;
}

/* A pointer event must route to the top-level SDL reports it for, even when a
 * later-created top-level overlaps the click point in the window model. This
 * guards the GIMP regression where opening an image created a canvas window
 * that overlapped the toolbox in the model, so toolbox menu clicks were
 * misrouted to the canvas and menus stopped posting.
 */
static int test_overlap_pointer_routing(Display *display)
{
    Window root = RootWindow(display, DefaultScreen(display));

    Window lower = XCreateSimpleWindow(display, root, 0, 0, 60, 60, 0, 0, 0);
    CHECK(lower != None, "overlap lower-window creation failed");
    XSelectInput(display, lower, ButtonPressMask | ButtonReleaseMask);
    CHECK(XMapWindow(display, lower), "overlap lower-window map failed");

    /* Created after lower and covering the same point, so it sits above lower
     * in the model and getContainingWindow alone would pick it.
     */
    Window upper = XCreateSimpleWindow(display, root, 0, 0, 120, 120, 0, 0, 0);
    CHECK(upper != None, "overlap upper-window creation failed");
    XSetWindowAttributes upperAttrs;
    memset(&upperAttrs, 0, sizeof(upperAttrs));
    upperAttrs.override_redirect = True;
#ifndef LIBX11_COMPAT_SDL3
    CHECK(XChangeWindowAttributes(display, upper, CWOverrideRedirect,
                                  &upperAttrs),
          "overlap upper-window override_redirect setup failed");
#endif
    XSelectInput(display, upper, ButtonPressMask | ButtonReleaseMask);
    CHECK(XMapWindow(display, upper), "overlap upper-window map failed");
    XSync(display, False);

    XEvent out;
    while (XPending(display))
        XNextEvent(display, &out);

    SDL_Window *lowerSdl = GET_WINDOW_STRUCT(lower)->sdlWindow;
    CHECK(lowerSdl, "overlap lower-window has no SDL window");

    SDL_Event ev;
    SDL_zero(ev);
    ev.type = SDL_MOUSEBUTTONDOWN;
    ev.button.windowID = SDL_GetWindowID(lowerSdl);
    ev.button.button = SDL_BUTTON_LEFT;
    ev.button.x = 20;
    ev.button.y = 20;
    SDL_PushEvent(&ev);

    CHECK(XCheckTypedEvent(display, ButtonPress, &out),
          "overlap click produced no ButtonPress");
    CHECK(out.xbutton.window == lower,
          "click on SDL-reported window was misrouted to the overlapping "
          "top-level");

    ev.type = SDL_MOUSEBUTTONUP;
    SDL_PushEvent(&ev);
    CHECK(XCheckTypedEvent(display, ButtonRelease, &out),
          "overlap button release produced no ButtonRelease");

    CHECK(XGrabPointer(display, lower, True, ButtonPressMask, GrabModeAsync,
                       GrabModeAsync, None, None, CurrentTime) == GrabSuccess,
          "overlap owner-events pointer grab failed");
    ev.type = SDL_MOUSEBUTTONDOWN;
    SDL_PushEvent(&ev);

    CHECK(XCheckTypedEvent(display, ButtonPress, &out),
          "overlap owner-events grab click produced no ButtonPress");
    CHECK(out.xbutton.window == lower,
          "owner-events grab click on SDL-reported window was misrouted to the "
          "overlapping top-level");
    ev.type = SDL_MOUSEBUTTONUP;
    SDL_PushEvent(&ev);
    CHECK(XCheckTypedEvent(display, ButtonRelease, &out),
          "overlap owner-events grab release produced no ButtonRelease");
    CHECK(XUngrabPointer(display, CurrentTime),
          "overlap owner-events pointer ungrab failed");

#ifdef LIBX11_COMPAT_SDL3
    /* The explicit-grab case above uses an unrelated toplevel. Under SDL3
     * marking it override-redirect before mapping can turn it into an
     * anchored popup, which has its own routing behavior during capture. */
    CHECK(XChangeWindowAttributes(display, upper, CWOverrideRedirect,
                                  &upperAttrs),
          "overlap upper-window override_redirect setup failed");
#endif

    SDL_Event hover;
    SDL_zero(hover);
    hover.type = SDL_MOUSEMOTION;
    hover.motion.windowID = SDL_GetWindowID(lowerSdl);
    hover.motion.x = 20;
    hover.motion.y = 20;

    /* Primes internal hover tracking so the passive grab below resolves through
     * the override-redirect window. Neither window selects motion or crossing
     * masks, so this delivers no X event and convertEvent reports -1.
     */
    CHECK(convertEvent(display, &hover, &out, True) == -1,
          "overlap hover motion unexpectedly produced a delivered event");

    CHECK(
        XGrabButton(display, Button1, AnyModifier, upper, True, ButtonPressMask,
                    GrabModeAsync, GrabModeAsync, None, None) == Success,
        "overlap passive button grab failed");
    ev.type = SDL_MOUSEBUTTONDOWN;
    SDL_PushEvent(&ev);

    CHECK(XCheckTypedEvent(display, ButtonPress, &out),
          "overlap owner-events passive grab click produced no ButtonPress");
    CHECK(out.xbutton.window == upper,
          "owner-events passive grab did not route through the active "
          "override-redirect grab");
    ev.type = SDL_MOUSEBUTTONUP;
    SDL_PushEvent(&ev);
    CHECK(
        XCheckTypedEvent(display, ButtonRelease, &out),
        "overlap owner-events passive grab release produced no ButtonRelease");
    CHECK(XUngrabButton(display, Button1, AnyModifier, upper) == Success,
          "overlap passive button ungrab failed");
    XDestroyWindow(display, upper);
    while (XPending(display))
        XNextEvent(display, &out);

    Window popup = XCreateSimpleWindow(display, root, 8, 8, 40, 40, 0, 0, 0);
    Window popupChild =
        XCreateSimpleWindow(display, popup, 5, 5, 20, 20, 0, 0, 0);
    CHECK(popup != None && popupChild != None,
          "anchored popup routing setup failed");
    XSetWindowAttributes popupAttrs;
    memset(&popupAttrs, 0, sizeof(popupAttrs));
    popupAttrs.override_redirect = True;
    CHECK(XChangeWindowAttributes(display, popup, CWOverrideRedirect,
                                  &popupAttrs),
          "anchored popup override_redirect setup failed");
    XSelectInput(display, popupChild,
                 EnterWindowMask | LeaveWindowMask | ButtonPressMask |
                     Button1MotionMask);
    CHECK(XMapWindow(display, popupChild), "anchored popup child map failed");
    CHECK(XMapWindow(display, popup), "anchored popup map failed");
    XSync(display, False);
    GET_WINDOW_STRUCT(popup)->popupParent = lower;
    GET_WINDOW_STRUCT(popup)->popupAnchorX = GET_WINDOW_STRUCT(popup)->x;
    GET_WINDOW_STRUCT(popup)->popupAnchorY = GET_WINDOW_STRUCT(popup)->y;
    while (XPending(display))
        XNextEvent(display, &out);

    CHECK(XGrabPointer(display, lower, True,
                       ButtonPressMask | ButtonReleaseMask | Button1MotionMask,
                       GrabModeAsync, GrabModeAsync, None, None,
                       CurrentTime) == GrabSuccess,
          "anchored popup owner-events grab failed");
    ev.type = SDL_MOUSEBUTTONDOWN;
    ev.button.windowID = SDL_GetWindowID(lowerSdl);
    ev.button.button = SDL_BUTTON_LEFT;
    ev.button.x = 15;
    ev.button.y = 15;
    SDL_PushEvent(&ev);
    CHECK(XCheckTypedEvent(display, ButtonPress, &out),
          "anchored popup held press produced no ButtonPress");
    CHECK(out.xbutton.window == popupChild,
          "active grab press over anchored popup child was misrouted");

    SDL_Event drag;
    SDL_zero(drag);
    drag.type = SDL_MOUSEMOTION;
    drag.motion.windowID = SDL_GetWindowID(lowerSdl);
    drag.motion.x = 15;
    drag.motion.y = 15;
    SDL_PushEvent(&drag);
    CHECK(XCheckTypedEvent(display, EnterNotify, &out),
          "held drag over anchored popup child produced no EnterNotify");
    CHECK(out.xcrossing.window == popupChild,
          "held drag entered the wrong anchored popup window");
    CHECK(XCheckTypedEvent(display, MotionNotify, &out),
          "held drag over anchored popup child produced no MotionNotify");
    CHECK(out.xmotion.window == popupChild,
          "held drag motion did not route to anchored popup child");
    ev.type = SDL_MOUSEBUTTONUP;
    ev.button.x = 15;
    ev.button.y = 15;
    SDL_PushEvent(&ev);
    CHECK(XCheckTypedEvent(display, ButtonRelease, &out),
          "anchored popup held release produced no ButtonRelease");
    CHECK(XUngrabPointer(display, CurrentTime),
          "anchored popup owner-events ungrab failed");

    XDestroyWindow(display, popup);
    XDestroyWindow(display, lower);
    return 1;
}

/* Display locking under XInitThreads. Runs last, on its own display, because
 * XInitThreads is process-global and permanent: every earlier test then
 * exercises the single-threaded no-op lock path, and this one exercises the
 * installed recursive lock. Proves (a) app-level XLockDisplay nests recursively
 * without the non-recursive-mutex self-deadlock, (b) an app lock held across
 * internal-locking calls (XPutBackEvent, XCheckTypedEvent) does not deadlock,
 * and (c) N threads hammering the event queue stay consistent. Run under
 * ThreadSanitizer (CFLAGS_EXTRA=-fsanitize=thread) for the race gate.
 */
#define LOCK_HAMMER_THREADS 4
#define LOCK_HAMMER_ITERS 2000

/* Fixed sentinel in message_type identifies an event this test pushed; the
 * payload carries a self-consistent signature (data.l[1] == ~data.l[0], with
 * data.l[0] the pushing thread's index) so a drained event that was torn,
 * swapped across two in-flight events, or otherwise corrupted fails the check
 * even though every thread pushes to the same window.
 */
#define LOCK_HAMMER_MARK 0x58314331L /* 'X1C1' */

struct lockHammerArgs {
    Display *display;
    Window window;
    int index;

    /* Single-display phase asserts the returned event's window; the two-display
     * phase does not, because the one shared SDL queue can cross-deliver a
     * legitimately-signed event to the other display's drain.
     */
    int checkWindow;
    int corrupt; /* written only by this thread's own slot; read after join */
};

static void *lockHammerThread(void *p)
{
    struct lockHammerArgs *a = (struct lockHammerArgs *) p;
    Display *display = a->display;
    for (int i = 0; i < LOCK_HAMMER_ITERS; i++) {
        XEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = ClientMessage;
        ev.xclient.window = a->window;
        ev.xclient.format = 32;
        ev.xclient.message_type = LOCK_HAMMER_MARK;
        ev.xclient.data.l[0] = a->index;
        ev.xclient.data.l[1] = ~(long) a->index;
        XLockDisplay(display);
        XPutBackEvent(display, &ev);
        XUnlockDisplay(display);

        /* Also route a copy through the SDL event queue so the XPending /
         * XEventsQueued / XCheckTypedEvent drains below actually contend on
         * drainSdlEventsToPutBack's SDL_PeepEvents path, not just the put-back
         * list. XPutBackEvent alone leaves the SDL queue empty (qlen == 0).
         */
        XSendEvent(display, a->window, False, NoEventMask, &ev);

        /* Another thread may drain this thread's event, so "found" is racy and
         * not asserted. But anything returned that carries our sentinel must
         * still be internally consistent: a broken lock corrupts the payload or
         * mixes two events, and the signature check below catches it.
         */
        XEvent got;
        if (XCheckTypedEvent(display, ClientMessage, &got) &&
            got.xclient.message_type == LOCK_HAMMER_MARK &&
            (got.type != ClientMessage || got.xclient.format != 32 ||
             (a->checkWindow && got.xclient.window != a->window) ||
             got.xclient.data.l[1] != ~got.xclient.data.l[0] ||
             got.xclient.data.l[0] < 0 ||
             got.xclient.data.l[0] >= LOCK_HAMMER_THREADS * 2))
            a->corrupt = 1;
        XPending(display);
        XEventsQueued(display, QueuedAlready);
    }
    return NULL;
}

/* Spawn n threads over the pre-filled args, joining every one actually started
 * (a mid-loop pthread_create failure must not leave a live thread reading a
 * stack slot the caller is about to abandon).
 *
 * Returns 1 if all n started.
 */
static int runLockHammerBatch(pthread_t *threads,
                              struct lockHammerArgs *args,
                              int n)
{
    int created = 0;
    for (int i = 0; i < n; i++) {
        if (pthread_create(&threads[i], NULL, lockHammerThread, &args[i]) != 0)
            break;
        created++;
    }
    for (int i = 0; i < created; i++)
        pthread_join(threads[i], NULL);
    return created == n;
}

static int test_display_lock_threads(void)
{
    /* XInitThreads must precede XOpenDisplay: the lock hooks are read at open.
     */
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay after XInitThreads failed");
    CHECK(display->lock_fns != NULL,
          "XInitThreads did not install display lock hooks");

    /* Recursive re-entry from one thread must not deadlock. */
    XLockDisplay(display);
    XLockDisplay(display);
    XUnlockDisplay(display);
    XUnlockDisplay(display);

    Window win = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                     64, 64, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");

    pthread_t threads[LOCK_HAMMER_THREADS * 2];
    struct lockHammerArgs args[LOCK_HAMMER_THREADS * 2];

    /* One display: N threads push events (XPutBackEvent + XSendEvent) and drain
     * them (XCheckTypedEvent / XPending / XEventsQueued) under XLockDisplay,
     * asserting per-thread event integrity including the window.
     */
    for (int i = 0; i < LOCK_HAMMER_THREADS; i++) {
        args[i].display = display;
        args[i].window = win;
        args[i].index = i;
        args[i].checkWindow = 1;
        args[i].corrupt = 0;
    }
    CHECK(runLockHammerBatch(threads, args, LOCK_HAMMER_THREADS),
          "pthread_create failed");
    for (int i = 0; i < LOCK_HAMMER_THREADS; i++)
        CHECK(!args[i].corrupt, "event queue returned a corrupted event");

    /* Then a second display: exercise the event queue across two displays (the
     * shared SDL queue plus per-display put-back lists) under contention, with
     * threads split across both. The shared queue can cross-deliver, so the
     * window is not asserted here.
     */
    Display *display2 = XOpenDisplay(NULL);
    CHECK(display2 != NULL, "second XOpenDisplay failed");
    Window win2 = XCreateSimpleWindow(display2, DefaultRootWindow(display2), 0,
                                      0, 32, 32, 0, 0, 0);
    CHECK(win2 != None, "second XCreateSimpleWindow failed");
    for (int i = 0; i < LOCK_HAMMER_THREADS * 2; i++) {
        int even = (i % 2) == 0;
        args[i].display = even ? display : display2;
        args[i].window = even ? win : win2;
        args[i].index = i;       /* unique across all 2N threads */
        args[i].checkWindow = 0; /* shared SDL queue may cross-deliver */
        args[i].corrupt = 0;
    }
    CHECK(runLockHammerBatch(threads, args, LOCK_HAMMER_THREADS * 2),
          "pthread_create failed (two-display)");
    for (int i = 0; i < LOCK_HAMMER_THREADS * 2; i++)
        CHECK(!args[i].corrupt,
              "event queue returned a corrupted event "
              "(two-display)");

    XDestroyWindow(display2, win2);
    XCloseDisplay(display2);
    XDestroyWindow(display, win);
    XCloseDisplay(display);
    printf("ok display_lock_threads\n");
    return 1;
}

/* runOnMainThread must run its thunk on the main event thread (the one that
 * captured ownership at the first XOpenDisplay), whether the caller is that
 * thread (inline) or a worker (round-trip through the SDL event queue). The
 * worker blocks inside runOnMainThread until the main thread drains the queued
 * event, so the main thread here must pump (XPending) until the thunk has run
 * or the two deadlock.
 */
struct dispatchProbe {
    SDL_threadID ranOn;
    SDL_atomic_t ran;
};

static void dispatchProbeFn(void *p)
{
    struct dispatchProbe *probe = (struct dispatchProbe *) p;

    /* Publish ranOn before ran: a correct dispatch runs this on the main thread
     * and the main-thread reader sees both, but if a regression ran it on the
     * worker the SDL_AtomicSet release orders ranOn so the reader still
     * observes the wrong id deterministically instead of racing it.
     */
    probe->ranOn = SDL_ThreadID();
    SDL_AtomicSet(&probe->ran, 1);
}

static void *dispatchWorker(void *p)
{
    runOnMainThread(dispatchProbeFn, p);
    return NULL;
}

static int test_main_dispatch(Display *display)
{
    SDL_threadID mainId = SDL_ThreadID();

    /* Inline path: on the main thread, the thunk runs immediately on the caller
     * with no queueing.
     */
    struct dispatchProbe inline_probe = {0, {0}};
    runOnMainThread(dispatchProbeFn, &inline_probe);
    CHECK(SDL_AtomicGet(&inline_probe.ran), "inline dispatch did not run");
    CHECK(inline_probe.ranOn == mainId, "inline dispatch ran on wrong thread");

    /* Round-trip path: a worker's thunk must execute on the main thread, not
     * the worker.
     */
    struct dispatchProbe probe = {0, {0}};
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, dispatchWorker, &probe) == 0,
          "pthread_create failed");

    /* Pump until the queued thunk has run. Cap the spin so a broken dispatch
     * fails instead of hanging the suite.
     */
    for (int i = 0; i < 100000 && !SDL_AtomicGet(&probe.ran); i++)
        XPending(display);

    /* Assert before joining: a broken dispatch leaves the worker blocked
     * forever in runOnMainThread, so joining it would hang. Abort instead of
     * returning with a worker still pointing at this stack frame.
     */
    CHECK_ABORT(SDL_AtomicGet(&probe.ran), "off-thread dispatch never ran");
    pthread_join(worker, NULL);
    CHECK(probe.ranOn == mainId,
          "off-thread thunk did not run on the main thread");
    return 1;
}

/* XMapWindow and XStoreName touch SDL, so called from a worker thread they must
 * route to the main thread rather than touch SDL directly. mapWindowImpl /
 * storeNameImpl call requireMainEventThread() at their SDL sites, which aborts
 * if a broken router let the SDL work reach a worker thread. The worker maps
 * first, then stores a title, which drives XStoreName's mapped-top-level
 * SDL_SetWindowTitle branch.
 */
struct offThreadWinArgs {
    Display *display;
    Window window;

    /* Interned on the main thread and passed in: the WM-state property writes
     * below need them, and interning off-thread would race the main thread's
     * XPending on the shared atom table.
     */
    Window parent;
    Atom netWmState;
    Atom netWmStateFullscreen;
    Atom netWmStateModal;
    Atom motifWmHints;
    Atom netWmWindowType;
    Atom netWmWindowTypeMenu;
    Atom netWmIcon;
    Atom netWmName;
    Atom utf8String;
    SDL_atomic_t done;
};

static void *offThreadWinWorker(void *p)
{
    struct offThreadWinArgs *a = (struct offThreadWinArgs *) p;
    XMapWindow(a->display, a->window);
    XStoreName(a->display, a->window, "worker-title");

    /* A raw WM_NAME / _NET_WM_NAME write is the path Motif, GTK, and Qt take
     * instead of XStoreName, and it reaches the SDL title update without going
     * through XStoreName's entry point. The title updater has to self-route on
     * its own or this aborts on the requireMainEventThread guard.
     */
    XChangeProperty(a->display, a->window, XA_WM_NAME, XA_STRING, 8,
                    PropModeReplace, (unsigned char *) "worker-wm-name", 14);
    XChangeProperty(a->display, a->window, a->netWmName, a->utf8String, 8,
                    PropModeReplace, (unsigned char *) "worker-net-name", 15);

    /* WM-state property writes drive the self-routing appliers off-thread:
     * XSetWMNormalHints (size constraints + resizable), _NET_WM_STATE,
     * _MOTIF_WM_HINTS, _NET_WM_WINDOW_TYPE (borderless), and _NET_WM_ICON. Each
     * touches SDL on a mapped top-level, so a broken self-route would run SDL
     * on this worker (a macOS crash) or race the main thread under TSan.
     */
    XSizeHints sizeHints = {0};
    sizeHints.flags = PMinSize | PMaxSize;
    sizeHints.min_width = 40;
    sizeHints.min_height = 30;
    sizeHints.max_width = 200;
    sizeHints.max_height = 150;
    XSetWMNormalHints(a->display, a->window, &sizeHints);

    /* Map the parent and make the window transient-for + modal so the routed
     * applyTransientForRelationship reaches SDL_SetWindowModalFor on the main
     * thread. The _NET_WM_STATE write carries both fullscreen (applyNetWmState)
     * and modal (drives the transient applier's SDL_SetWindowModalFor).
     */
    XMapWindow(a->display, a->parent);
    Window transientTarget = a->parent;
    XChangeProperty(a->display, a->window, XA_WM_TRANSIENT_FOR, XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *) &transientTarget, 1);

    long netWmStateData[2] = {(long) a->netWmStateFullscreen,
                              (long) a->netWmStateModal};
    XChangeProperty(a->display, a->window, a->netWmState, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *) netWmStateData, 2);

    long motifData[5] = {3 /* FUNCTIONS | DECORATIONS */, 2 /* FUNC_RESIZE */,
                         2 /* DECOR_BORDER */, 0, 0};
    XChangeProperty(a->display, a->window, a->motifWmHints, a->motifWmHints, 32,
                    PropModeReplace, (unsigned char *) motifData, 5);

    long windowTypeData = (long) a->netWmWindowTypeMenu;
    XChangeProperty(a->display, a->window, a->netWmWindowType, XA_ATOM, 32,
                    PropModeReplace, (unsigned char *) &windowTypeData, 1);

    long iconData[3] = {1 /* width */, 1 /* height */, (long) 0xffffffff};
    XChangeProperty(a->display, a->window, a->netWmIcon, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *) iconData, 3);

    /* Raise/resize/move drive the newly-routed SDL branches off-thread; a
     * broken router trips the requireMainEventThread / configureWindow abort
     * guards.
     */
    XRaiseWindow(a->display, a->window);
    XResizeWindow(a->display, a->window, 100, 70);
    XMoveWindow(a->display, a->window, 8, 8);
    XReparentWindow(a->display, a->window, DefaultRootWindow(a->display), 12,
                    12);

    /* XDeleteProperty is a public entry point too, and its reverts read the
     * property store and write SDL-facing state just like the write hooks
     * above, so drive them from a worker as well. Every revert self-routes
     * (reapplyWindowDecorations and reapplyWindowTitle in window-property.c,
     * cacheResizeIncrementsFromNormalHintsProperty in display.c), so each
     * delete blocks here while the pump loop below runs the revert on the main
     * thread. That handoff, and the store access on both sides of it, is what
     * the sanitizers get to see.
     *
     * Scope, measured rather than assumed: this exercises those paths but does
     * not prove the routing is required. Removing the routing leaves TSan
     * quiet, because nothing on the main thread touches the increment cache or
     * the decoration state while the worker runs; and nothing aborts either,
     * since the self-routing appliers carry no requireMainEventThread assertion
     * (none of the family does, the assertion belongs to the non-self-routing
     * Impl bodies). Pinning the routing would need a concurrent main-thread
     * reader this test does not have.
     */
    XDeleteProperty(a->display, a->window, XA_WM_NORMAL_HINTS);
    XDeleteProperty(a->display, a->window, a->netWmWindowType);
    XDeleteProperty(a->display, a->window, XA_WM_NAME);
    SDL_AtomicSet(&a->done, 1);
    return NULL;
}

static int test_off_thread_window_calls(Display *display)
{
    Window win = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                     80, 60, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");
    Window parent = XCreateSimpleWindow(display, DefaultRootWindow(display), 0,
                                        0, 90, 70, 0, 0, 0);
    CHECK(parent != None, "XCreateSimpleWindow (parent) failed");

    struct offThreadWinArgs a = {
        display,
        win,
        parent,
        XInternAtom(display, "_NET_WM_STATE", False),
        XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False),
        XInternAtom(display, "_NET_WM_STATE_MODAL", False),
        XInternAtom(display, "_MOTIF_WM_HINTS", False),
        XInternAtom(display, "_NET_WM_WINDOW_TYPE", False),
        XInternAtom(display, "_NET_WM_WINDOW_TYPE_MENU", False),
        XInternAtom(display, "_NET_WM_ICON", False),
        XInternAtom(display, "_NET_WM_NAME", False),
        XInternAtom(display, "UTF8_STRING", False),
        {0},
    };
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, offThreadWinWorker, &a) == 0,
          "pthread_create failed");

    /* Pump so the routed calls run on this (main) thread. Bound the wait so a
     * broken router fails instead of hanging (see test_main_dispatch). This
     * worker makes over a dozen blocking handoffs, each waiting on this loop to
     * drain it, so a fixed spin count is a latency bound rather than a hang
     * check: a loaded machine trips it while the router is working fine. A
     * wall-clock deadline stays a hang check no matter how many handoffs the
     * worker adds or how slow the host is. Generous on purpose. This worker
     * makes over a dozen blocking handoffs, each waiting on the loop below to
     * drain it, and under TSan the whole gate already runs 26 to 43 seconds; a
     * 30 second bound was tight enough to abort once. The bound exists to fail
     * instead of hanging when the router is broken, so it only has to beat
     * "never", not any particular latency.
     */
    Uint64 deadline = SDL_GetTicks() + 300000;
    while (!SDL_AtomicGet(&a.done) && SDL_GetTicks() < deadline)
        XPending(display);
    CHECK_ABORT(SDL_AtomicGet(&a.done),
                "off-thread window calls never completed");
    pthread_join(worker, NULL);

    /* The routed XMapWindow must actually have mapped the window. */
    XWindowAttributes attrs;
    CHECK(XGetWindowAttributes(display, win, &attrs),
          "XGetWindowAttributes failed");
    CHECK(attrs.map_state != IsUnmapped,
          "off-thread XMapWindow did not map the window");
    XDestroyWindow(display, win);
    XDestroyWindow(display, parent);
    return 1;
}

struct offThreadCloseArgs {
    Display *display;
};

static void *offThreadCloseWorker(void *p)
{
    struct offThreadCloseArgs *a = (struct offThreadCloseArgs *) p;
    XCloseDisplay(a->display);
    return NULL;
}

static int test_off_thread_close_display_teardown(void)
{
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    Window child = XCreateSimpleWindow(display, DefaultRootWindow(display), 0,
                                       0, 20, 20, 0, 0, 0);
    CHECK(child != None, "XCreateSimpleWindow failed");

    struct offThreadCloseArgs a = {display};
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, offThreadCloseWorker, &a) == 0,
          "pthread_create failed");

    /* Pump only until the routed teardown dispatch (destroyScreenWindow) has
     * run, then stop touching SDL and join. XCloseDisplay routes exactly that
     * one call to the main thread; its remaining teardown (SDL_Quit, TTF_Quit)
     * runs on the worker after the dispatch completes, so continuing to poll
     * SDL here would race that SDL_Quit. Abort if it never routes: the worker
     * would otherwise stay parked in runOnMainThread and the join would hang.
     */
    int handled = 0;
    for (int i = 0; i < 100000 && !handled; i++) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (mainDispatchOwnsEventType(ev.type) &&
                ev.user.code == MAIN_DISPATCH_EVENT_CODE) {
                mainDispatchHandleEvent(&ev);
                handled = 1;
                break;
            }
        }
        if (!handled)
            SDL_Delay(1);
    }
    CHECK_ABORT(handled,
                "off-thread XCloseDisplay teardown did not route to main");
    pthread_join(worker, NULL);
    printf("ok off_thread_close_display_teardown\n");
    return 1;
}

/* Regression for the deadlock a naive router would cause: a worker holds
 * XLockDisplay across a routed XMapWindow/XUnmapWindow. The main thread needs
 * that same process-global lock to drain the SDL queue and run the handoff, so
 * unless runOnMainThread sheds the worker's lock while it blocks, the main
 * thread wedges in LockDisplay and the whole thing hangs. This needs the lock
 * hooks installed, so XInitThreads must precede the display open; it opens its
 * own display for that (ignoring the run_test one). XInitThreads is global and
 * idempotent, so calling it here and again in test_display_lock_threads is
 * fine.
 */
struct lockedMapArgs {
    Display *display;
    Window window;
    SDL_atomic_t done;
};

static void *lockedMapWorker(void *p)
{
    struct lockedMapArgs *a = (struct lockedMapArgs *) p;
    XLockDisplay(a->display);
    XMapWindow(a->display, a->window);

    /* Store under the lock while mapped: drives XStoreName's SDL_SetWindowTitle
     * branch through the handoff with the display lock held.
     */
    XStoreName(a->display, a->window, "locked-title");
    XUnmapWindow(a->display, a->window);
    XUnlockDisplay(a->display);
    SDL_AtomicSet(&a->done, 1);
    return NULL;
}

static int test_off_thread_locked_map(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    CHECK(display->lock_fns != NULL, "lock hooks not installed");

    Window win = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                     70, 50, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");

    struct lockedMapArgs a = {display, win, {0}};
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, lockedMapWorker, &a) == 0,
          "pthread_create failed");

    /* Pump so the routed calls run here. If the deadlock fix regressed, the
     * worker holds the lock while blocked and this XPending wedges in
     * LockDisplay (a hang, surfaced as a CI timeout) rather than returning.
     */
    for (int i = 0; i < 100000 && !SDL_AtomicGet(&a.done); i++)
        XPending(display);
    CHECK_ABORT(SDL_AtomicGet(&a.done),
                "worker holding XLockDisplay across a routed map never "
                "completed");
    pthread_join(worker, NULL);

    XDestroyWindow(display, win);
    XCloseDisplay(display);
    printf("ok off_thread_locked_map\n");
    return 1;
}

/* Exercises the handoff gate under contention: one worker holds XLockDisplay
 * and routes (map/unmap), which sheds the lock for the handoff, while a second
 * worker competes for the same lock. The gate must let the main thread run the
 * thunk and make the contender wait out the holder's critical section, without
 * deadlocking. A regressed gate either deadlocks (this hangs -> CI/TSan
 * timeout) or races (TSan flags it). Both workers loop so the shed/reacquire
 * path is hit repeatedly.
 */
struct contendArgs {
    Display *display;
    Window window;
    int routes; /* holder routes under the lock; contender just reads under it
                 */
    SDL_atomic_t done;
};

static void *contendWorker(void *p)
{
    struct contendArgs *a = (struct contendArgs *) p;
    for (int i = 0; i < 50; i++) {
        XLockDisplay(a->display);
        if (a->routes) {
            XMapWindow(a->display, a->window);
            XUnmapWindow(a->display, a->window);
        } else {
            XWindowAttributes attrs;
            XGetWindowAttributes(a->display, a->window, &attrs);
        }
        XUnlockDisplay(a->display);
    }
    SDL_AtomicSet(&a->done, 1);
    return NULL;
}

static int test_off_thread_lock_contention(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    CHECK(display->lock_fns != NULL, "lock hooks not installed");

    Window win = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                     60, 40, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");

    struct contendArgs holder = {display, win, 1, {0}};
    struct contendArgs contender = {display, win, 0, {0}};
    pthread_t t1, t2;
    CHECK(pthread_create(&t1, NULL, contendWorker, &holder) == 0,
          "pthread_create failed");
    CHECK_ABORT(pthread_create(&t2, NULL, contendWorker, &contender) == 0,
                "pthread_create failed");

    /* Pump so the holder's handoffs run on this thread. A deadlocked gate
     * wedges XPending in LockDisplay (hang -> timeout); a working gate drains
     * promptly.
     */
    for (int i = 0; i < 2000000 && !(SDL_AtomicGet(&holder.done) &&
                                     SDL_AtomicGet(&contender.done));
         i++)
        XPending(display);
    CHECK_ABORT(SDL_AtomicGet(&holder.done) && SDL_AtomicGet(&contender.done),
                "lock-contention workers did not both finish");
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

    XDestroyWindow(display, win);
    XCloseDisplay(display);
    printf("ok off_thread_lock_contention\n");
    return 1;
}

struct handoffOrderArgs {
    Display *display;
    SDL_atomic_t interleaved;
    SDL_atomic_t handoffDone;
    SDL_atomic_t normalDone;
};

static void handoffOrderLockedThunk(void *p)
{
    struct handoffOrderArgs *a = (struct handoffOrderArgs *) p;
    SDL_AtomicSet(&a->handoffDone, 1);
}

static void handoffOrderNormalThunk(void *p)
{
    struct handoffOrderArgs *a = (struct handoffOrderArgs *) p;
    if (displayLockHandoffPending())
        SDL_AtomicSet(&a->interleaved, 1);
    SDL_AtomicSet(&a->normalDone, 1);
}

static void *handoffOrderNormalWorker(void *p)
{
    runOnMainThread(handoffOrderNormalThunk, p);
    return NULL;
}

static void *handoffOrderLockedWorker(void *p)
{
    struct handoffOrderArgs *a = (struct handoffOrderArgs *) p;
    XLockDisplay(a->display);
    runOnMainThread(handoffOrderLockedThunk, p);
    XUnlockDisplay(a->display);
    return NULL;
}

static int test_main_dispatch_handoff_order(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    CHECK(display->lock_fns != NULL, "lock hooks not installed");

    struct handoffOrderArgs a = {display, {0}, {0}, {0}};
    pthread_t normal, locked;
    CHECK(pthread_create(&normal, NULL, handoffOrderNormalWorker, &a) == 0,
          "pthread_create failed");
    SDL_Delay(10);
    CHECK_ABORT(
        pthread_create(&locked, NULL, handoffOrderLockedWorker, &a) == 0,
        "pthread_create failed");
    for (int i = 0; i < 10000 && !displayLockHandoffPending(); i++)
        SDL_Delay(1);
    CHECK_ABORT(displayLockHandoffPending(),
                "locked worker did not enter handoff");

    for (int i = 0; i < 100000 && !(SDL_AtomicGet(&a.handoffDone) &&
                                    SDL_AtomicGet(&a.normalDone));
         i++)
        XPending(display);
    CHECK_ABORT(SDL_AtomicGet(&a.handoffDone) && SDL_AtomicGet(&a.normalDone),
                "handoff-order workers did not both finish");
    pthread_join(normal, NULL);
    pthread_join(locked, NULL);
    CHECK(!SDL_AtomicGet(&a.interleaved),
          "normal dispatch ran during a display-lock handoff");

    XCloseDisplay(display);
    printf("ok main_dispatch_handoff_order\n");
    return 1;
}

struct deferredXNextArgs {
    Display *display;
    Window window;
    SDL_atomic_t lockedDone;
    SDL_atomic_t normalDone;
};

static void deferredXNextLockedThunk(void *p)
{
    struct deferredXNextArgs *a = (struct deferredXNextArgs *) p;
    SDL_AtomicSet(&a->lockedDone, 1);
}

static void deferredXNextNormalThunk(void *p)
{
    struct deferredXNextArgs *a = (struct deferredXNextArgs *) p;
    XEvent ev = make_event(ClientMessage, a->window);
    XSendEvent(a->display, a->window, False, NoEventMask, &ev);
    SDL_AtomicSet(&a->normalDone, 1);
}

static void *deferredXNextLockedWorker(void *p)
{
    struct deferredXNextArgs *a = (struct deferredXNextArgs *) p;
    XLockDisplay(a->display);
    runOnMainThread(deferredXNextLockedThunk, p);
    XUnlockDisplay(a->display);
    return NULL;
}

static void *deferredXNextNormalWorker(void *p)
{
    runOnMainThread(deferredXNextNormalThunk, p);
    return NULL;
}

static int test_main_dispatch_deferred_xnext(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    CHECK(display->lock_fns != NULL, "lock hooks not installed");

    Window win = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                     40, 30, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");

    struct deferredXNextArgs a = {display, win, {0}, {0}};
    pthread_t locked, normal;
    CHECK(pthread_create(&locked, NULL, deferredXNextLockedWorker, &a) == 0,
          "pthread_create failed");
    for (int i = 0; i < 10000 && !displayLockHandoffPending(); i++)
        SDL_Delay(1);
    CHECK_ABORT(displayLockHandoffPending(),
                "locked worker did not enter handoff");
    CHECK_ABORT(
        pthread_create(&normal, NULL, deferredXNextNormalWorker, &a) == 0,
        "pthread_create failed");

    /* Pump the event loop until both dispatches have run and the deferred
     * ClientMessage arrives. A single XNextEvent is not enough: it returns the
     * first queued X event, which may be an unrelated one left by an earlier
     * test, and when an X event is already queued it need not drain the SDL
     * queue that carries the MAIN_DISPATCH thunks. Draining here guarantees the
     * handoff owner's thunk runs, so the locked worker is never stranded in
     * runOnMainThread (which, via the still-pending handoff, would deadlock the
     * next test). Bounded so a genuine flush failure fails fast instead of
     * hanging.
     */
    int gotMsg = 0;
    for (int i = 0; i < 5000 && !(gotMsg && SDL_AtomicGet(&a.lockedDone) &&
                                  SDL_AtomicGet(&a.normalDone));
         i++) {
        while (XPending(display) > 0) {
            XEvent out;
            XNextEvent(display, &out);
            if (out.type == ClientMessage && out.xany.window == win)
                gotMsg = 1;
        }
        SDL_Delay(1);
    }

    Bool serviced =
        SDL_AtomicGet(&a.lockedDone) && SDL_AtomicGet(&a.normalDone);
    CHECK_ABORT(
        serviced,
        "deferred main dispatch did not flush under XNextEvent pumping");
    pthread_join(locked, NULL);
    pthread_join(normal, NULL);
    CHECK(gotMsg, "XNextEvent did not deliver the deferred ClientMessage");

    XDestroyWindow(display, win);
    XCloseDisplay(display);
    printf("ok main_dispatch_deferred_xnext\n");
    return 1;
}

/* Regression for the drained-off-main bug: convertEvent runs on whatever thread
 * drained the SDL queue, and XPending/XCheckTypedEvent let a SECOND client
 * thread drain it. A MAIN_DISPATCH thunk touches SDL and must run on the main
 * thread only, so when a non-main thread drains it, convertEvent must put it
 * back rather than run it (which would trip requireMainEventThread's abort, or
 * crash off-main without the guard). One worker routes map/unmap (no
 * XLockDisplay, so the handoff gate does not cover it); a second worker hammers
 * XPending to steal the events; the main thread also pumps. A regression aborts
 * the process; the fix routes every thunk back to the main thread.
 *
 * Needs XInitThreads: without it LockDisplay is a no-op and the two concurrent
 * drains race the compound drain-convert-refill that T1 serialized under
 * LockDisplay (which is undefined multi-thread Xlib use anyway). So it opens
 * its own display after XInitThreads, like test_off_thread_locked_map.
 */
struct drainRaceArgs {
    Display *display;
    Window window;
    SDL_atomic_t routerDone;
};

static void *drainRaceRouter(void *p)
{
    struct drainRaceArgs *a = (struct drainRaceArgs *) p;
    for (int i = 0; i < 30; i++) {
        XMapWindow(a->display, a->window);
        XUnmapWindow(a->display, a->window);
    }
    SDL_AtomicSet(&a->routerDone, 1);
    return NULL;
}

static void *drainRaceDrainer(void *p)
{
    struct drainRaceArgs *a = (struct drainRaceArgs *) p;

    /* XCheckTypedEvent drains the SDL queue and runs convertEvent (so it can
     * steal the router's MAIN_DISPATCH events and exercise the re-push), but
     * does not flush/present, so it does not add a second off-main
     * drawWindowDataToScreen racing the main thread's map. (XPending would, via
     * XFlush -- a separate pre-existing off-main-present concern, not what this
     * test targets.)
     */
    XEvent ev;
    while (!SDL_AtomicGet(&a->routerDone))
        XCheckTypedEvent(a->display, ClientMessage, &ev);
    return NULL;
}

static int test_off_thread_drain_race(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    CHECK(display->lock_fns != NULL, "lock hooks not installed");

    Window win = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0,
                                     50, 40, 0, 0, 0);
    CHECK(win != None, "XCreateSimpleWindow failed");

    struct drainRaceArgs a = {display, win, {0}};
    pthread_t router, drainer;
    CHECK(pthread_create(&router, NULL, drainRaceRouter, &a) == 0,
          "pthread_create failed");
    CHECK_ABORT(pthread_create(&drainer, NULL, drainRaceDrainer, &a) == 0,
                "pthread_create failed");

    /* Main pumps so the routed thunks run here; the drainer steals some events
     * and must re-queue them rather than run them off-main.
     */
    for (int i = 0; i < 5000000 && !SDL_AtomicGet(&a.routerDone); i++)
        XPending(display);
    CHECK_ABORT(SDL_AtomicGet(&a.routerDone),
                "router did not complete under a concurrent off-main drainer");
    pthread_join(router, NULL);
    pthread_join(drainer, NULL);

    XDestroyWindow(display, win);
    XCloseDisplay(display);
    printf("ok off_thread_drain_race\n");
    return 1;
}

/* The keydowns still in SDL's queue. */
static int queued_keydown_count(void)
{
    return SDL_PeepEvents(NULL, 0, SDL_PEEKEVENT, SDL_KEYDOWN, SDL_KEYDOWN);
}

/* What a thread that drains SDL's queue shares with the main thread in the row
 * below: the context, what the thread reads, and the steps of the wait.
 */
typedef struct {
    Display *display;
    XIC ic;
    ClientKeys client;
    int holding; /* the thread read its first key and waits */
    int release; /* the main thread lets the thread go on */
    SDL_atomic_t done;
} OtherThreadRow;

/* Flags the thread sanitizer sees the order of, which it does not for SDL's
 * atomics.
 */
static void raise_flag(int *flag)
{
    __atomic_store_n(flag, 1, __ATOMIC_RELEASE);
}

static Bool flag_is_raised(const int *flag)
{
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE) != 0;
}

/* The thread's predicate: on the first key it reads it reports that and waits
 * for the main thread, with the other keys drained and not yet converted.
 */
static Bool other_thread_hold_predicate(Display *display,
                                        XEvent *event,
                                        XPointer arg)
{
    OtherThreadRow *row = (OtherThreadRow *) arg;
    if (event->type == KeyPress && !flag_is_raised(&row->holding)) {
        raise_flag(&row->holding);
        for (int i = 0; i < 5000 && !flag_is_raised(&row->release); i++)
            SDL_Delay(1);
    }
    return anyKeyEventPredicate(display, event, NULL);
}

static void *other_thread_reader(void *arg)
{
    OtherThreadRow *row = arg;
    XEvent event;
    while (XCheckIfEvent(row->display, &event, other_thread_hold_predicate,
                         (XPointer) row))
        client_note_key(&row->client, row->ic, &event);
    SDL_AtomicSet(&row->done, 1);
    return NULL;
}

/* Another thread drains F1, then the keys `a` and `b` with their commits, in
 * one batch. It converts F1, a key with no text, and waits, holding the two
 * text keys: the batch is in no queue the main thread can read. The main thread
 * stops text input then. The keys the thread holds were made under the running
 * text input, so the stop waits for them, and the main thread applies it at its
 * next pump once the thread is done. Each text key is typed once.
 */
static int test_im_stop_waits_for_another_threads_keys(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    ImRow im;
    CHECK(im_row_open(display, &im), "other-thread: setup failed");
    OtherThreadRow row;
    memset(&row, 0, sizeof(row));
    row.display = display;
    row.ic = im.ic;
    XSetICFocus(row.ic);
    CHECK(inputMethodHasActiveTextInput() && host_text_input_running(),
          "other-thread: text input did not start");
    XSync(display, True);

    SDL_Event commit;
    CHECK(queue_keydown(im.win, SDLK_F1), "other-thread: queueing failed");
    CHECK(queue_keydown(im.win, SDLK_a), "other-thread: queueing failed");
    set_text_made_at(&commit, "a", XC_NOW_EVENT_TS());
    CHECK(SDL_PushEvent(&commit) > 0, "other-thread: queueing failed");
    CHECK(queue_keydown(im.win, SDLK_b), "other-thread: queueing failed");
    set_text_made_at(&commit, "b", XC_NOW_EVENT_TS());
    CHECK(SDL_PushEvent(&commit) > 0, "other-thread: queueing failed");
    pthread_t reader;
    CHECK(pthread_create(&reader, NULL, other_thread_reader, &row) == 0,
          "other-thread: pthread_create failed");

    for (int i = 0; i < 5000 && !flag_is_raised(&row.holding); i++)
        SDL_Delay(1);
    CHECK_ABORT(flag_is_raised(&row.holding) && queued_keydown_count() == 0,
                "other-thread: the thread did not hold the rest of its batch");
    XUnsetICFocus(row.ic);
    Bool runningAfterUnset =
        inputMethodHasActiveTextInput() && host_text_input_running();
    raise_flag(&row.release);
    for (int i = 0; i < 5000 && !SDL_AtomicGet(&row.done); i++)
        SDL_Delay(1);
    CHECK_ABORT(SDL_AtomicGet(&row.done), "other-thread: the thread hung");
    pthread_join(reader, NULL);
    XPending(display); /* the main thread's next pump applies the stop */

    CHECK(runningAfterUnset,
          "other-thread: the stop applied with the thread's key waiting");
    CHECK(!inputMethodHasActiveTextInput() && !host_text_input_running(),
          "other-thread: the stop did not apply after the thread's last key");
    CHECK(!strcmp(client_text(&row.client), "ab") &&
              client_press_count(&row.client) == 3,
          "other-thread: the keys were not typed once each");

    im_row_close(display, &im);
    XCloseDisplay(display);
    printf("ok im_stop_waits_for_another_threads_keys\n");
    return 1;
}

/* A thread that reads key events and nothing else. */
typedef struct {
    Display *display;
    Bool typedEvent; /* read with XCheckTypedEvent, not XCheckIfEvent */
    int keysRead;
    Bool offMain;
    SDL_atomic_t done;
} KeyDrainRow;

static void *drain_keys(void *arg)
{
    KeyDrainRow *row = arg;
    row->offMain = !libx11CompatOnMainEventThread();
    XEvent event;
    while (row->typedEvent ? XCheckTypedEvent(row->display, KeyPress, &event)
                           : XCheckIfEvent(row->display, &event,
                                           anyKeyEventPredicate, NULL))
        row->keysRead++;
    SDL_AtomicSet(&row->done, 1);
    return NULL;
}

/* How long a drain may take while the main thread is busy. */
enum { KEY_DRAIN_LIMIT_MS = 3000 };

/* Drain two queued keys on another thread while the main thread stays out of
 * the event loop, as one that joins the thread does. True when the thread read
 * both keys in time. One that did not is released by pumping afterwards, so the
 * suite goes on.
 */
static Bool keys_drain_without_main(Display *display,
                                    Window window,
                                    Bool typedEvent)
{
    KeyDrainRow row;
    memset(&row, 0, sizeof(row));
    row.display = display;
    row.typedEvent = typedEvent;
    pthread_t reader;
    CHECK_ABORT(queue_keydown(window, SDLK_a) &&
                    queue_keydown(window, SDLK_b) &&
                    pthread_create(&reader, NULL, drain_keys, &row) == 0,
                "key-drain: setup failed");
    for (int i = 0; i < KEY_DRAIN_LIMIT_MS && !SDL_AtomicGet(&row.done); i++)
        SDL_Delay(1);
    Bool finished = SDL_AtomicGet(&row.done) != 0;
    for (int i = 0; i < 5000 && !SDL_AtomicGet(&row.done); i++) {
        XPending(display);
        SDL_Delay(1);
    }
    CHECK_ABORT(SDL_AtomicGet(&row.done), "key-drain: the thread hung");
    pthread_join(reader, NULL);
    return finished && row.offMain && row.keysRead == 2;
}

/* A client thread that reads keys does not wait for the main thread, so a main
 * thread that joins it does not hang.
 */
static int test_im_key_drain_does_not_wait_for_main(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    ImRow im;
    CHECK(im_row_open(display, &im), "key-drain: setup failed");
    XSync(display, True);
    Bool ifEvent = keys_drain_without_main(display, im.win, False);
    Bool typedEvent = keys_drain_without_main(display, im.win, True);
    im_row_close(display, &im);
    XCloseDisplay(display);
    CHECK(ifEvent, "key-drain: XCheckIfEvent waited for the main thread");
    CHECK(typedEvent, "key-drain: XCheckTypedEvent waited for the main thread");
    printf("ok im_key_drain_does_not_wait_for_main\n");
    return 1;
}

/* What a thread other than the main one does to a context in the rows below. */
typedef enum {
    COMMIT_WHOSE_CALLBACK_UNSETS_FOCUS,
    SET_FOCUS,
    UNSET_FOCUS,
    SET_SPOT,
    RESET_CONTEXT,
    DESTROY_CONTEXT,
    CLOSE_METHOD,
    IC_CALL_COUNT
} IcCall;

typedef struct {
    IcCall call;
    ImRow im;
    SDL_Event commit;
    ClientKeys client;
    int done;
} IcCallRow;

static void unset_focus_in_done(XIM context,
                                XPointer clientData,
                                XPointer callData)
{
    (void) clientData;
    (void) callData;
    XUnsetICFocus((XIC) context);
}

/* Replace the row's context by one with a spot location, or one whose preedit
 * callback drops the focus.
 */
static Bool ic_call_context(Display *display, IcCallRow *row)
{
    Bool callbacks = row->call == COMMIT_WHOSE_CALLBACK_UNSETS_FOCUS;
    XPoint spot = {4, 4};
    XIMCallback done = {NULL, unset_focus_in_done};
    XVaNestedList attributes =
        callbacks ? XVaCreateNestedList(0, XNPreeditDoneCallback, &done, NULL)
                  : XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
    if (!attributes)
        return False;
    XDestroyIC(row->im.ic);
    row->im.ic =
        XCreateIC(row->im.im, XNInputStyle,
                  (callbacks ? XIMPreeditCallbacks : XIMPreeditPosition) |
                      XIMStatusNothing,
                  XNClientWindow, row->im.win, XNFocusWindow, row->im.win,
                  XNPreeditAttributes, attributes, NULL);
    XFree(attributes);
    if (!row->im.ic)
        return False;
    if (row->call == SET_FOCUS)
        XUnsetICFocus(row->im.ic);
    else
        XSetICFocus(row->im.ic);
    XSync(display, True);
    if (callbacks)
        feed_composition(display, "x");
    return inputMethodHasActiveTextInput() == (row->call != SET_FOCUS);
}

static void *make_ic_call(void *arg)
{
    IcCallRow *row = arg;
    XPoint spot = {9, 9};
    XVaNestedList attributes;
    switch (row->call) {
    case COMMIT_WHOSE_CALLBACK_UNSETS_FOCUS:
        client_feed(row->im.im->display, row->im.ic, &row->client,
                    &row->commit);
        break;
    case SET_FOCUS:
        XSetICFocus(row->im.ic);
        break;
    case UNSET_FOCUS:
        XUnsetICFocus(row->im.ic);
        break;
    case SET_SPOT:
        attributes = XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
        XSetICValues(row->im.ic, XNPreeditAttributes, attributes, NULL);
        XFree(attributes);
        break;
    case RESET_CONTEXT:
        XFree(XmbResetIC(row->im.ic));
        break;
    case DESTROY_CONTEXT:
        XDestroyIC(row->im.ic);
        row->im.ic = NULL;
        break;
    default:
        XCloseIM(row->im.im);
        row->im.im = NULL;
        break;
    }
    raise_flag(&row->done);
    return NULL;
}

/* Run the call on another thread while the main thread stays out of the event
 * loop. True when it returned in time. One that did not is released by pumping
 * afterwards, so the suite goes on.
 */
static Bool ic_call_returns_without_main(Display *display, IcCallRow *row)
{
    pthread_t caller;
    CHECK_ABORT(pthread_create(&caller, NULL, make_ic_call, row) == 0,
                "ic-call: pthread_create failed");
    for (int i = 0; i < KEY_DRAIN_LIMIT_MS && !flag_is_raised(&row->done); i++)
        SDL_Delay(1);
    Bool returned = flag_is_raised(&row->done);
    for (int i = 0; i < 5000 && !flag_is_raised(&row->done); i++) {
        XPending(display);
        SDL_Delay(1);
    }
    CHECK_ABORT(flag_is_raised(&row->done), "ic-call: the thread hung");
    pthread_join(caller, NULL);
    return returned;
}

/* Host text input makes no input context call wait for the main thread, which
 * may be joining the thread that calls. The main thread then applies the call
 * at its next pump, before SDL can make another key, also when the context or
 * its method no longer exists. No row draws a preedit window here: that is a
 * window call, and those do wait.
 */
static int test_im_ic_calls_do_not_wait_for_main(void)
{
    static const char *const waited[IC_CALL_COUNT] = {
        "ic-call: a commit whose callback unsets focus waited for main",
        "ic-call: XSetICFocus waited for the main thread",
        "ic-call: XUnsetICFocus waited for the main thread",
        "ic-call: XSetICValues waited for the main thread",
        "ic-call: XmbResetIC waited for the main thread",
        "ic-call: XDestroyIC waited for the main thread",
        "ic-call: XCloseIM waited for the main thread"};
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    for (int call = 0; call < IC_CALL_COUNT; call++) {
        IcCallRow row;
        memset(&row, 0, sizeof(row));
        row.call = (IcCall) call;
        CHECK(im_row_open(display, &row.im) && ic_call_context(display, &row),
              "ic-call: setup failed");
        set_text_made_at(&row.commit, "a", XC_NOW_EVENT_TS());
        row.commit.text.windowID =
            SDL_GetWindowID(GET_WINDOW_STRUCT(row.im.win)->sdlWindow);
        Bool returned = ic_call_returns_without_main(display, &row);
        XPending(display);
        Bool running =
            inputMethodHasActiveTextInput() && host_text_input_running();
        Bool stopped =
            !inputMethodHasActiveTextInput() && !host_text_input_running();
        im_row_close(display, &row.im);
        CHECK(returned, waited[call]);
        Bool focused =
            call == SET_FOCUS || call == SET_SPOT || call == RESET_CONTEXT;
        CHECK(focused ? running : stopped,
              "ic-call: the main thread did not apply the call");
        CHECK(call != COMMIT_WHOSE_CALLBACK_UNSETS_FOCUS ||
                  !strcmp(client_text(&row.client), "a"),
              "ic-call: the letter was lost");
    }
    XCloseDisplay(display);
    printf("ok im_ic_calls_do_not_wait_for_main\n");
    return 1;
}

static void *refocus_and_retarget(void *arg)
{
    ImRow *im = arg;
    XSetICFocus(im->ic);
    XSetICValues(im->ic, XNClientWindow, im->win, NULL);
    return NULL;
}

/* A stop waits for a key while another thread focuses the context again and
 * names its client window. Both calls reach the main thread as one, and text
 * input goes on running after the key.
 */
static int test_im_refocus_and_retarget_cancel_a_stop(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    ImRow im;
    CHECK(im_row_open(display, &im), "im-retarget: setup failed");
    XSetICFocus(im.ic);
    XSync(display, True);
    CHECK(queue_keydown(im.win, SDLK_F1),
          "im-retarget: queueing the key failed");
    XUnsetICFocus(im.ic);
    CHECK(inputMethodHasActiveTextInput(),
          "im-retarget: the stop did not wait for the key");
    pthread_t caller;
    CHECK_ABORT(pthread_create(&caller, NULL, refocus_and_retarget, &im) == 0,
                "im-retarget: pthread_create failed");
    pthread_join(caller, NULL);
    XSync(display, True);
    XPending(display);
    Bool running = inputMethodHasActiveTextInput() && host_text_input_running();
    im_row_close(display, &im);
    XCloseDisplay(display);
    CHECK(running, "im-retarget: text input stopped under a focused context");
    printf("ok im_refocus_and_retarget_cancel_a_stop\n");
    return 1;
}

/* Another thread closes the method text input runs for, and before the main
 * thread has stopped it, it focuses a context of another method. That method's
 * text input goes on running.
 */
static int test_im_closing_a_method_spares_the_next(void)
{
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    IcCallRow row;
    memset(&row, 0, sizeof(row));
    row.call = CLOSE_METHOD;
    CHECK(im_row_open(display, &row.im), "im-spare: setup failed");
    XIM next = XOpenIM(display, NULL, NULL, NULL);
    CHECK(next, "im-spare: XOpenIM failed");
    XIC context =
        XCreateIC(next, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                  XNClientWindow, row.im.win, XNFocusWindow, row.im.win, NULL);
    CHECK(context, "im-spare: XCreateIC failed");
    XSetICFocus(row.im.ic);
    CHECK(inputMethodHasActiveTextInput(), "im-spare: setup failed");

    pthread_t closer;
    CHECK_ABORT(pthread_create(&closer, NULL, make_ic_call, &row) == 0,
                "im-spare: pthread_create failed");
    for (int i = 0; i < 500 && !flag_is_raised(&row.done); i++)
        SDL_Delay(1);
    XSetICFocus(context);
    for (int i = 0; i < 5000 && !flag_is_raised(&row.done); i++) {
        XPending(display);
        SDL_Delay(1);
    }
    CHECK_ABORT(flag_is_raised(&row.done), "im-spare: the thread hung");
    pthread_join(closer, NULL);
    XPending(display);
    Bool running = inputMethodHasActiveTextInput() && host_text_input_running();
    SDL_Event commit;
    set_text_made_at(&commit, "a", XC_NOW_EVENT_TS());
    commit.text.windowID =
        SDL_GetWindowID(GET_WINDOW_STRUCT(row.im.win)->sdlWindow);
    client_feed(display, context, &row.client, &commit);
    XDestroyIC(context);
    XCloseIM(next);
    im_row_close(display, &row.im);
    XCloseDisplay(display);
    CHECK(running,
          "im-spare: closing a method stopped the next method's text input");
    CHECK(!strcmp(client_text(&row.client), "a"),
          "im-spare: the next method got no text");
    printf("ok im_closing_a_method_spares_the_next\n");
    return 1;
}

typedef struct {
    XIM method;
    int go;
} MethodCloser;

static void *close_method_when_told(void *arg)
{
    MethodCloser *closer = arg;
    while (!flag_is_raised(&closer->go))
        sched_yield();
    XCloseIM(closer->method);
    return NULL;
}

/* Focus left a method whose text still waits, and another thread closes the
 * method while the text is converted, or while the client looks it up. The
 * client gets the whole text or none, nothing reads the closed method, and its
 * text does not outlive it.
 */
static int test_im_closing_a_method_races_its_text(void)
{
    enum { ROUNDS = 200 };
    CHECK(XInitThreads() != 0, "XInitThreads failed");
    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");
    ImRow im;
    CHECK(im_row_open(display, &im), "im-race: setup failed");
    XUnsetICFocus(im.ic);
    int lost = 0, torn = 0, kept = 0;
    for (int round = 0; round < ROUNDS; round++) {
        Bool whileConverting = round % 2 == 0;
        MethodCloser closer = {XOpenIM(display, NULL, NULL, NULL), 0};
        CHECK(closer.method, "im-race: XOpenIM failed");
        XIC ic = XCreateIC(closer.method, XNInputStyle,
                           XIMPreeditNothing | XIMStatusNothing, XNClientWindow,
                           im.win, XNFocusWindow, im.win, NULL);
        CHECK(ic, "im-race: XCreateIC failed");
        XSetICFocus(ic);
        SDL_Event commit;
        set_text_made_at(&commit, "\xc3\xa9", XC_NOW_EVENT_TS());
        commit.text.windowID =
            SDL_GetWindowID(GET_WINDOW_STRUCT(im.win)->sdlWindow);
        XUnsetICFocus(ic);

        pthread_t thread;
        CHECK_ABORT(
            pthread_create(&thread, NULL, close_method_when_told, &closer) == 0,
            "im-race: pthread_create failed");
        XEvent press;
        char text[8] = "";
        int length = 0;
        if (whileConverting)
            raise_flag(&closer.go);
        Bool converted = convertEvent(display, &commit, &press, True) == 0;
        raise_flag(&closer.go);
        lost += !whileConverting && !converted;
        if (converted)
            length = Xutf8LookupString(ic, &press.xkey, text, sizeof(text) - 1,
                                       NULL, NULL);
        pthread_join(thread, NULL);
        torn += length != 0 && (length != 2 || strcmp(text, "\xc3\xa9") != 0);
        kept += converted && XLookupString(&press.xkey, text, sizeof(text) - 1,
                                           NULL, NULL) != 0;
        XDestroyIC(ic);
    }
    im_row_close(display, &im);
    XCloseDisplay(display);
    CHECK(lost == 0, "im-race: the text of a method still open was lost");
    CHECK(torn == 0, "im-race: a client got part of a closed method's text");
    CHECK(kept == 0, "im-race: a closed method's text outlived it");
    printf("ok im_closing_a_method_races_its_text\n");
    return 1;
}

int main(void)
{
    /* Bound the whole run: a deadlocked threading test aborts with its name
     * instead of hanging CI. Detached, so a normal exit reaps it before it
     * fires.
     */
    pthread_t watchdog;
    if (pthread_create(&watchdog, NULL, suiteWatchdog, NULL) == 0)
        pthread_detach(watchdog);

    /* Openbox can change focus and placement assumptions in other tests. */
    if (getenv("LIBX11_COMPAT_TEST_FULLSCREEN_ONLY")) {
        Display *display = XOpenDisplay(NULL);
        if (!display) {
            fputs("cannot open display for fullscreen test\n", stderr);
            return 1;
        }
        int ok = test_ewmh_wm_state_initial_property(display);
        XCloseDisplay(display);
        if (ok)
            puts("ok ewmh_wm_state_initial_property");
        return ok ? 0 : 1;
    }

    /* Race gate: LIBX11_COMPAT_THREAD_TEST_ONLY runs just the threading test so
     * it can be driven under ThreadSanitizer without paying for the whole suite
     * (CFLAGS_EXTRA=-fsanitize=thread LDLIBS_EXTRA=-fsanitize=thread).
     */
    if (getenv("LIBX11_COMPAT_THREAD_TEST_ONLY")) {
        /* main_dispatch first (no XInitThreads needed): it hops a worker thread
         * to the main thread, exercising the ownership-globals atomics and the
         * per-request condvar under TSan.
         */
        Display *dispatchDisplay = XOpenDisplay(NULL);
        if (dispatchDisplay) {
            if (!test_main_dispatch(dispatchDisplay))
                failures++;
            if (!test_off_thread_window_calls(dispatchDisplay))
                failures++;
            XCloseDisplay(dispatchDisplay);
        } else {
            failures++;
        }
        run_thread_test("off_thread_close_display_teardown",
                        test_off_thread_close_display_teardown);
        run_thread_test("off_thread_drain_race", test_off_thread_drain_race);
        run_thread_test("off_thread_locked_map", test_off_thread_locked_map);
        run_thread_test("off_thread_lock_contention",
                        test_off_thread_lock_contention);
        run_thread_test("main_dispatch_handoff_order",
                        test_main_dispatch_handoff_order);
        run_thread_test("main_dispatch_deferred_xnext",
                        test_main_dispatch_deferred_xnext);
        run_thread_test("im_worker_key_leaves_the_start_to_main",
                        test_im_worker_key_leaves_the_start_to_main);
        run_thread_test("im_stop_waits_for_another_threads_keys",
                        test_im_stop_waits_for_another_threads_keys);
        run_thread_test("im_key_drain_does_not_wait_for_main",
                        test_im_key_drain_does_not_wait_for_main);
        run_thread_test("im_ic_calls_do_not_wait_for_main",
                        test_im_ic_calls_do_not_wait_for_main);
        run_thread_test("im_refocus_and_retarget_cancel_a_stop",
                        test_im_refocus_and_retarget_cancel_a_stop);
        run_thread_test("im_closing_a_method_spares_the_next",
                        test_im_closing_a_method_spares_the_next);
        run_thread_test("im_closing_a_method_races_its_text",
                        test_im_closing_a_method_races_its_text);
        run_thread_test("display_lock_threads", test_display_lock_threads);
        return failures == 0 ? 0 : 1;
    }

    run_test("smoke", test_smoke);
    run_test("timeline_counters", test_timeline_counters);
    run_test("timeline_wait_converge_idle", test_timeline_wait_converge_idle);
    run_test("state_snapshot", test_state_snapshot);
    run_test("atoms", test_atoms);
    run_test("keyboard", test_keyboard);
    run_test("xtest_modifiers", test_xtest_modifiers);
    run_test("xtest_key_under_focused_context",
             test_xtest_key_under_focused_context);
    run_test("xtest_key_needs_the_library_event_type",
             test_xtest_key_needs_the_library_event_type);
    run_test("gc", test_gc);
    run_test("compat_stubs", test_compat_stubs);
    run_test("colors", test_colors);
    run_test("pixmaps", test_pixmaps);
    run_test("drawables_and_gcs", test_drawables_and_gcs);
    run_test("depth32_plane_mask", test_depth32_plane_mask);
    run_test("depth1_raster_ops", test_depth1_raster_ops);
    run_test("thin_arc_raster_ops", test_thin_arc_raster_ops);
    run_test("raster_path_limits", test_raster_path_limits);
    run_test("fill_tiled", test_fill_tiled);
    run_test("fill_tiled_limits", test_fill_tiled_limits);
    run_test("eccentric_arc_coverage", test_eccentric_arc_coverage);
    run_test("fill_tiled_strokes", test_fill_tiled_strokes);
    run_test("drawing_coverage", test_drawing_coverage);
    run_test("gxxor_self_inverse", test_gxxor_self_inverse);
    run_test("pixmap_readback_cache", test_pixmap_readback_cache);
    run_test("pixmap_readback_uncached", test_pixmap_readback_uncached);
    run_test("xgetimage_color_roundtrip", test_xgetimage_color_roundtrip);
    run_test("xshm_put_image", test_xshm_put_image);
    run_test("images", test_images);
    run_test("path_accelerator", test_path_accelerator);
    run_test("regions", test_regions);
    run_test("send_event_propagation", test_send_event_propagation);
    run_test("events", test_events);
    run_test("event_window_gravity", test_event_window_gravity);
    run_test("grab_release_on_unviewable", test_grab_release_on_unviewable);
    run_test("warp_pointer_target", test_warp_pointer_target);
    run_test("windows", test_windows);
    run_test("present_dirty_rect_coalescing",
             test_present_dirty_rect_coalescing);
    run_test("suppressed_show_echo_reports_no_event",
             test_suppressed_show_echo_reports_no_event);
    run_test("fonts", test_fonts);
    run_test("wide_text", test_wide_text);
    run_test("contexts", test_contexts);
    run_test("extensions", test_extensions);
    run_test("selection", test_selection);
    run_test("properties", test_properties);
    run_test("text_property_list", test_text_property_list);

    /* ICCCM / EWMH / MWM compliance block. ICCCM covers the WM_* core (hints,
     * transient_for); EWMH covers _NET_WM_* state and root ClientMessage
     * routing; MWM covers Motif-specific _MOTIF_WM_HINTS decoding. Grouped here
     * so the suite output reads as a window-manager-convention pass.
     */
    run_test("icccm_wm_hints", test_icccm_wm_hints);
    run_test("icccm_window_names", test_icccm_window_names);
    run_test("icccm_transient_for_modal", test_icccm_transient_for_modal);
    run_test("ewmh_wm_state_clientmessage", test_ewmh_wm_state_clientmessage);
    run_test("ewmh_wm_state_initial_property",
             test_ewmh_wm_state_initial_property);
    run_test("property_side_effect_symmetry",
             test_property_side_effect_symmetry);
    run_test("ewmh_active_window_clientmessage",
             test_ewmh_active_window_clientmessage);
    run_test("ewmh_close_window_clientmessage",
             test_ewmh_close_window_clientmessage);
    run_test("ewmh_root_supported", test_ewmh_root_supported);
    run_test("ewmh_window_type_borderless", test_ewmh_window_type_borderless);
    run_test("mwm_hints_apply", test_mwm_hints_apply);
    run_test("normal_hints_resizable", test_normal_hints_resizable);
    run_test("snap_axis_to_increment", test_snap_axis_to_increment);
    run_test("xrm", test_xrm);
    run_test("preedit_preserves_client_content",
             test_preedit_preserves_client_content);
    run_test("event_serials_advance", test_event_serials_advance);
    run_test("clip_mask", test_clip_mask);
    run_test("wide_clip_mask", test_wide_clip_mask);
    run_test("clip_keeps_pixels", test_clip_keeps_pixels);
    run_test("long_strokes", test_long_strokes);
    run_test("extreme_pie", test_extreme_pie);
    run_test("copy_source_region", test_copy_source_region);
    run_test("wake_pipe", test_wake_pipe);
    run_test("wake_filter_reinstall", test_wake_filter_reinstall);
    run_test("sync_discard", test_sync_discard);
    run_test("event_ownership", test_event_ownership);
#if defined(__linux__) && !defined(LIBX11_COMPAT_SDL3)
    run_test("im_key_selection_stops_text_input",
             test_im_key_selection_stops_text_input);
#endif
    run_test("im_keys_before_host_text_input",
             test_im_keys_before_host_text_input);
    run_test("im_starts_text_input_on_focus_gain",
             test_im_starts_text_input_on_focus_gain);
    run_test("im_starts_text_input_on_born_focused_window",
             test_im_starts_text_input_on_born_focused_window);
    run_test("im_text_input_follows_window_focus",
             test_im_text_input_follows_window_focus);
    run_test("im_text_input_stops_on_every_window",
             test_im_text_input_stops_on_every_window);
    run_test("im_key_moves_text_input_to_its_window",
             test_im_key_moves_text_input_to_its_window);
    run_test("im_start_waits_for_queued_keys",
             test_im_start_waits_for_queued_keys);
    run_test("im_stop_waits_for_queued_keys",
             test_im_stop_waits_for_queued_keys);
    run_test("im_text_after_unset_focus_arrives",
             test_im_text_after_unset_focus_arrives);
    run_test("im_plain_stop_waits_for_queued_keys",
             test_im_plain_stop_waits_for_queued_keys);
    run_test("im_closed_method_ends_the_wait",
             test_im_closed_method_ends_the_wait);
#ifdef LIBX11_COMPAT_SDL3
    run_test("im_move_waits_for_queued_keys",
             test_im_move_waits_for_queued_keys);
#endif
    run_test("im_settle_applies_after_last_drained_keydown",
             test_im_settle_applies_after_last_drained_keydown);
    run_test("im_injected_keys_do_not_delay_text_input",
             test_im_injected_keys_do_not_delay_text_input);
    run_test("im_commit_flag_is_readable_off_main_thread",
             test_im_commit_flag_is_readable_off_main_thread);
    run_test("input_methods", test_input_methods);
    run_test("im_reset", test_im_reset);
    run_test("im_commit_ownership", test_im_commit_ownership);
    run_test("defaults", test_defaults);
    run_test("shape_mask", test_shape_mask);
    run_test("shape_mask_intersection", test_shape_mask_intersection);
    run_test("shape_line_tips", test_shape_line_tips);
    run_test("kept_pixels", test_kept_pixels);
    run_test("window_depths", test_window_depths);
    run_test("shape_combine_ops", test_shape_combine_ops);
    run_test("sibling_occlusion_clip", test_sibling_occlusion_clip);
    run_test("sibling_occlusion_respects_shape",
             test_sibling_occlusion_respects_shape);
    run_test("sibling_occlusion_shape_ends_at_frame",
             test_sibling_occlusion_shape_ends_at_frame);
    run_test("overlap_pointer_routing", test_overlap_pointer_routing);
    run_test("coalesce_gate", test_coalesce_gate);
    run_test("present_software_fallback", test_present_software_fallback);
    run_test("moved_child_clears_overlap", test_moved_child_clears_overlap);
    run_test("shrink_child_keeps_content", test_shrink_child_keeps_content);
    run_test("live_resize_reflow_hook", test_live_resize_reflow_hook);
    run_test("main_dispatch", test_main_dispatch);
    run_test("off_thread_window_calls", test_off_thread_window_calls);
    run_thread_test("off_thread_close_display_teardown",
                    test_off_thread_close_display_teardown);
    run_thread_test("off_thread_drain_race", test_off_thread_drain_race);
    run_thread_test("off_thread_locked_map", test_off_thread_locked_map);
    run_thread_test("off_thread_lock_contention",
                    test_off_thread_lock_contention);
    run_thread_test("main_dispatch_handoff_order",
                    test_main_dispatch_handoff_order);
    run_thread_test("main_dispatch_deferred_xnext",
                    test_main_dispatch_deferred_xnext);
    run_thread_test("im_worker_key_leaves_the_start_to_main",
                    test_im_worker_key_leaves_the_start_to_main);
    run_thread_test("im_stop_waits_for_another_threads_keys",
                    test_im_stop_waits_for_another_threads_keys);
    run_thread_test("im_key_drain_does_not_wait_for_main",
                    test_im_key_drain_does_not_wait_for_main);
    run_thread_test("im_ic_calls_do_not_wait_for_main",
                    test_im_ic_calls_do_not_wait_for_main);
    run_thread_test("im_refocus_and_retarget_cancel_a_stop",
                    test_im_refocus_and_retarget_cancel_a_stop);
    run_thread_test("im_closing_a_method_spares_the_next",
                    test_im_closing_a_method_spares_the_next);
    run_thread_test("im_closing_a_method_races_its_text",
                    test_im_closing_a_method_races_its_text);

    /* Threading last: XInitThreads is global and permanent (see the note above
     * test_display_lock_threads).
     */
    run_thread_test("display_lock_threads", test_display_lock_threads);
    return failures == 0 ? 0 : 1;
}
