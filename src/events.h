#ifndef _EVENTS_H_
#define _EVENTS_H_

#include <X11/Xlib.h>
#include "sdl-compat.h"
#include "input.h"

#define SEND_EVENT_CODE 1
#define INTERNAL_EVENT_CODE 2

/* Snapshot the replay target window's backing surface to a path. Carried on
 * SDL_USEREVENT.user.data1 (path, allocated by replay thread, freed by the
 * main-thread handler). Used by the in-process smoke-snapshot path to bypass
 * macOS screencapture, which deactivates NSApp briefly and stalls the SDL event
 * pump just long enough that synthetic input goes undelivered.
 */
#define SNAPSHOT_EVENT_CODE 3

/* Resize the replay target window. user.data1 carries width, user.data2 carries
 * height, each as intptr_t. Runs synchronously on the main thread
 * (SDL_SetWindowSize is main-thread only on macOS). Used by the replay engine's
 * resize command so the smoke can exercise ViolaWWW's ConfigureNotify reflow
 * without depending on the OS window manager.
 */
#define RESIZE_EVENT_CODE 4

/* Flush pending top-level backing textures to their SDL windows. Posted by the
 * drawing layer after X drawing operations that happen away from a blocking
 * XNextEvent/XFlush path, such as Motif popup menu expose redraws.
 */
#define PRESENT_EVENT_CODE 5

/* Set keyboard focus to the X subwindow under a replay-target-local point.
 * user.data1 carries the target-local x, user.data2 the y, each as intptr_t.
 * Runs synchronously on the main thread so the window-tree walk and
 * XSetInputFocus mutation never race with main-thread mutators. Used by the
 * replay engine's focus-at verb.
 */
#define FOCUS_AT_EVENT_CODE 6

/* Run an arbitrary thunk on the main event thread. user.data1 carries a
 * MainDispatchCmd pointer (see src/main-dispatch.c) that lives on the blocked
 * worker's stack. Off-main-thread Xlib entry points that touch SDL route their
 * whole body through this so window-tree mutation and SDL calls both run on the
 * SDL-owning thread; the worker blocks until the main thread has run the thunk.
 */
#define MAIN_DISPATCH_EVENT_CODE 7

/* A key XTest injects, posted with the library's registered event type.
 * user.windowID is the window it is for. user.data1 holds the SDL keycode and
 * user.data2 the modifier mask, with INJECTED_KEY_PRESSED set for a press, each
 * stored through uintptr_t. No host input method saw the key, so it is
 * delivered as typed and never read as a host key.
 */
#define INJECTED_KEY_EVENT_CODE 8
#define INJECTED_KEY_PRESSED 0x10000u

/* Fill event with the injected key described above.
 *
 * Returns False when the library's event type could not be registered.
 */
Bool makeInjectedKeyEvent(SDL_Event *event,
                          Uint32 windowId,
                          SDL_Keycode key,
                          Uint16 modifiers,
                          Bool pressed);

#define HAS_EVENT_MASK(window, mask) \
    ((GET_WINDOW_STRUCT(window)->eventMask & mask) == mask)

/* Names an open display for window event routing; 0 is none. */
unsigned int eventDisplayId(Display *display);
int initEventPipe(Display *display);
void closeEventPipe(Display *display);
void captureMainEventThreadIfUnset(void);
void releaseMainEventThread(void);

/* True when the current thread is the captured main event thread, or when no
 * main thread has been captured yet (still single-threaded). runOnMainThread
 * and the SDL-touching entry points that route through it test this to decide
 * whether to run inline or hop to the main thread.
 */
Bool libx11CompatOnMainEventThread(void);

/* Refresh SDL's cached input state (mouse buttons, position, modifiers) when
 * the caller is on the main event thread. XQueryPointer relies on this so a
 * client busy-polling pointer state, like xwpe's button-release wait, observes
 * a real release instead of spinning forever on a stale pressed bitmask.
 */
void pumpEventsSafe(void);
void wakeEventPipeForExternalEvent(Display *display);
unsigned int convertModifierState(Uint16 mod);
Bool postEvent(Display *display, Window eventWindow, unsigned int eventId, ...);

/* Post a WM_DELETE_WINDOW ClientMessage if the window opted into the protocol
 * via WM_PROTOCOLS; returns True when posted. Shared by the SDL window-close
 * path (convertEvent) and the EWMH _NET_CLOSE_WINDOW path (events-ewmh.c) so
 * the two cannot diverge.
 */
Bool postWmDeleteIfHandled(Display *display, Window window, Time time);
Bool postReparentUnmapNotify(Display *display,
                             Window eventWindow,
                             Window oldParent);
Bool enqueueEvent(Display *display, Window eventWindow, void *event);
void discardQueuedEventsForWindow(Display *display, Window window);
void discardAllQueuedEvents(Display *display);
Bool postCrossingEvent(Display *display,
                       Window window,
                       int type,
                       int mode,
                       int detail,
                       unsigned int state);
Bool postFocusEvent(Display *display, Window window, int type, int detail);

void postFocusChange(Display *display,
                     FocusKind oldKind,
                     Window oldFocus,
                     FocusKind newKind,
                     Window newFocus);
void postExposeEvent(Display *display,
                     Window window,
                     const SDL_Rect *damagedAreaList,
                     size_t numAreas);
void postSyntheticWindowResize(Display *display,
                               Window eventWindow,
                               int width,
                               int height);
void clearActivePointerWindow(void);
void clearPointerStateForWindow(Window window);
void releaseButtonGrabsForWindow(Window window);
void clearReplayPointerPress(void);
Bool replayPointerGrabPress(Display *display);
void resetPointerResolveDescentCount(void);
unsigned long pointerResolveDescentCount(void);

/* Option 1b: SDL delivers pointer coordinates in logical points while X11
 * window geometry is stored in physical pixels. Multiply an incoming SDL point
 * by the target top-level's cached per-axis HiDPI ratio so the coordinate lands
 * in X11 pixel space before any window/root translation. A no-op (ratio 1.0) on
 * non-HiDPI hosts and under the CI dummy driver. Shared by the event delivery
 * path and XQueryPointer so both agree on rounding and scale selection.
 */
void scaleSdlPointToPixels(Window sdlWindow,
                           int inX,
                           int inY,
                           int *outX,
                           int *outY);

/* Map a physical-pixel point local to `window` to the logical global screen
 * coordinate SDL_WarpMouseGlobal expects, routing through the top-level's real
 * SDL window position and effective HiDPI scale.
 *
 * Returns False when the window has no realized top-level SDL window. Exposed
 * for XWarpPointer and its test.
 */
Bool libx11CompatWarpTargetGlobal(Window window,
                                  int localX,
                                  int localY,
                                  int *globalX,
                                  int *globalY);

/* Snap one axis of a physical-pixel size DOWN to the nearest whole resize
 * increment the ICCCM way: size = base + i * inc for i >= 0. The base size (i
 * == 0) is a valid result and is preserved; the result never drops below the
 * client's declared minimum. A real window manager quantizes user resizes to
 * these increments; there is none here, so the drag-end snap
 * (snapTopLevelToResizeIncrements) replays it. Pure arithmetic, exposed so it
 * can be unit-tested without SDL. An inc <= 0 (client published no PResizeInc)
 * is a defined no-op that returns current unchanged.
 */
int libx11CompatSnapAxisToIncrement(int current, int inc, int base, int min);

/* Which Option keys act as Meta (Alt, Mod1Mask) instead of composing text.
 *
 * By default an Option key composes, as XQuartz's Mode_switch does: the client
 * gets the composed character with no Mod1Mask, so layouts that type "@", "[",
 * "{" or "|" on the Option layer stay usable. A client that wants Alt
 * accelerators (an editor with Alt-F for its File menu) asks for the sides it
 * needs; the other side keeps composing. The sides are a mask of
 * LIBX11_COMPAT_OPTION_META_LEFT and LIBX11_COMPAT_OPTION_META_RIGHT, 0 for
 * none. The call overrides the environment variable
 * LIBX11_COMPAT_OPTION_AS_META (none, left, right or both), which gives the
 * same choice to a client that does not call. Like the live-resize hook, the
 * function is meant to be called through a weak reference, so a build against a
 * real libX11 leaves it absent.
 *
 * Limit: on a Meta side the shim only drops the commit, the Cocoa input method
 * still consumes the key. A dead key still composes there: Meta-e is followed
 * by an accented e when the user types e next. Keeping Meta chords away from
 * the input method needs a backend hook, a follow-up under #41.
 */
#define LIBX11_COMPAT_OPTION_META_LEFT 1
#define LIBX11_COMPAT_OPTION_META_RIGHT 2
void libx11CompatSetOptionAsMeta(int sides);

/* Test hook: the Option policy above applies on the Cocoa backend only. Tests
 * run on the dummy driver, so they force it: 1 on, 0 off, -1 detect again.
 */
void libx11CompatForceOptionPolicyForTest(int mode);

/* Test hook: the X events the calling thread's last conversion queued behind
 * its first and no retrieval path has read yet. Zero between conversions.
 */
int libx11CompatFollowingEventCountForTest(void);

/* Event-queue hooks for a sibling shim that shares this Display. The owner hook
 * reports whether Xlib may still consume events; the cancel hook lets a pending
 * wait be interrupted. The access counter marks the window in which the shim is
 * itself draining the queue, so the owner hook does not lock it out.
 */
void libx11CompatSetEventQueueOwnerHook(int (*hook)(Display *display));
void libx11CompatSetEventWaitCancelledHook(int (*hook)(Display *display));
void libx11CompatBeginXcbEventAccess(void);
void libx11CompatEndXcbEventAccess(void);

#endif /* _EVENTS_H_ */
