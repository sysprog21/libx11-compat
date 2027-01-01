#include "input-method.h"
#include <limits.h>
#include <locale.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include "X11/keysym.h"
#include "X11/XKBlib.h"
#include "display.h"
#include "errors.h"
#include "events.h"
#include "main-dispatch.h"
#include "window-internal.h"

// http://www.x.org/archive/X11R7.6/doc/man/man3/XOpenIM.3.xhtml
// http://www.x.org/archive/X11R7.6/doc/man/man3/XCreateIC.3.xhtml

static char *currLocaleModifierList = defaultLocaleModifierList;
static XIC focusedInputConnection = NULL;

/* The IC XSetICFocus is about to install, live only across its preedit-clear
 * callback. XDestroyIC nulls it if that callback destroys the incoming IC, so
 * XSetICFocus can bail instead of dereferencing freed memory.
 */
static XIC pendingFocusTarget = NULL;

/* What the host runs of text input: whether it runs, the SDL window it was
 * started on (0 when none) and the input method it runs for. Text and keys that
 * SDL made while text input ran belong to that method, also after its IC lost
 * focus and until the stop is applied. The method is NULL while text input does
 * not run, and after the method was closed. Abandoned means that a method was
 * closed that keys or text may still wait for, or that SDL refused the stop:
 * what waits is nobody's, and no method starts before it is converted.
 */
typedef struct {
    Bool active;
    Uint32 windowId;
    XIM method;
    Bool abandoned;
} HostTextInput;

/* The main thread writes this after it told SDL. A thread that drains SDL's
 * queue converts keys and reads it, never asking SDL, whose text input calls
 * are main-thread only. Read and written whole under the lock, so no reader
 * pairs the window of one start with the owner of another. The lock is a leaf.
 * Any thread changes the method alone, to the one it focuses, or closes the
 * method: then it is NULL and what waits is abandoned.
 *
 * XCloseIM takes the method out of all that this lock guards, the contexts of
 * the method and the pending commits included, before it frees it. So a method
 * found under the lock is alive while the lock is held.
 */
static HostTextInput hostTextInput = {False, 0, NULL, False};
static pthread_mutex_t hostTextInputLock = PTHREAD_MUTEX_INITIALIZER;

/* Where an IC wants the candidate window: a rectangle in one of its windows.
 * The window is None when it asked for no place.
 */
typedef struct {
    Window window;
    SDL_Rect rect;
} CandidateArea;

/* What the focused IC asked for: whether an IC is focused, the method the next
 * start runs for, NULL once that method was closed, and the place. A copy, so
 * starting text input for a focus event or a key reads no IC, which another
 * thread may be destroying. Under hostTextInputLock.
 */
static struct {
    Bool focused;
    XIM method;
    CandidateArea area;
} wantedTextInput = {False, NULL, {None, {0, 0, 0, 0}}};

static HostTextInput readHostTextInput(void)
{
    pthread_mutex_lock(&hostTextInputLock);
    HostTextInput now = hostTextInput;
    pthread_mutex_unlock(&hostTextInputLock);
    return now;
}

static Bool textInputActive(void)
{
    return readHostTextInput().active;
}

/* Text typed into an IC can still be queued when focus leaves it, and belongs
 * to that IC's method. Focus can move several times before the text is
 * converted, so keep each method it has left with the time it left, oldest
 * first. The method is NULL once it was closed: its text is nobody's. Under
 * hostTextInputLock, because the owner of a key is read from both.
 */
static struct {
    XIM method;
    Uint32 atMs;
} departures[8];
static int departureCount = 0;
static Bool handlingPreedit = False;

/* The latest preedit update that arrived while a callback was running, to be
 * applied once it returns. A NULL text clears the composition.
 */
static XIC deferredPreeditIC = NULL;
static char *deferredPreeditText = NULL;
static int deferredPreeditCaret = 0;

static void deferPreedit(XIC ic, const char *text, int caret)
{
    free(deferredPreeditText);
    deferredPreeditText = text && *text ? strdup(text) : NULL;
    deferredPreeditCaret = caret;
    deferredPreeditIC = ic;
}

/* Committed IM strings awaiting a lookup, keyed by a unique id the synthetic
 * KeyPress carries in xkey.subwindow. There is one host IME, but each commit
 * belongs to the focused IC's XIM when the text arrives. Bounded so a client
 * that drops commit events without looking them up cannot grow this without
 * limit. Under hostTextInputLock, so none is queued for a method that closed
 * meanwhile. focusedInputConnection and the preedit state are not guarded: they
 * assume the single-threaded host event loop the rest of the layer relies on.
 */
static PendingCommit *pendingCommits = NULL;
static unsigned long nextCommitId = 1;
static int pendingCommitCount = 0;
#define MAX_PENDING_COMMITS 64

/* Count UTF-8 codepoints (not bytes) in a NUL-terminated string. Preedit and
 * lookup callbacks report character positions, so byte lengths would tell the
 * host app to delete or replace the wrong run of CJK text. Counting lead bytes
 * agrees with the validating decoder in missing.c on well-formed UTF-8, which
 * is all SDL emits; the two could only diverge on malformed input that never
 * reaches here.
 */
static int countUtf8Chars(const char *s)
{
    int count = 0;
    for (; s && *s; s++) {
        if ((*s & 0xc0) != 0x80)
            count++;
    }
    return count;
}

/* Encode a Latin-1/ASCII keysym as UTF-8.
 *
 * Returns the number of bytes the encoding needs (0 if the keysym is not
 * encodable). Writes into buffer only when it fits, so a return value greater
 * than nbytes means the caller must report XBufferOverflow rather than treating
 * the keysym as undecodable.
 */
static int appendKeysymUtf8(KeySym keysym, char *buffer, int nbytes)
{
    unsigned int codepoint;
    switch (keysym) {
    case XK_BackSpace:
        codepoint = '\b';
        break;
    case XK_Tab:
        codepoint = '\t';
        break;
    case XK_Linefeed:
        codepoint = '\n';
        break;
    case XK_Return:
    case XK_KP_Enter:
        codepoint = '\r';
        break;
    case XK_Escape:
        codepoint = 0x1b;
        break;
    case XK_Delete:
        codepoint = 0x7f;
        break;
    default:
        if (keysym >= XK_space && keysym <= XK_asciitilde)
            codepoint = (unsigned int) keysym;
        else if (keysym >= XK_nobreakspace && keysym <= XK_ydiaeresis)
            codepoint = (unsigned int) (keysym & 0xff);
        else if (((unsigned long) keysym & 0xff000000UL) == 0x01000000UL)
            /* X11 Unicode keysyms: 0x01000000 | codepoint. */
            codepoint = (unsigned int) ((unsigned long) keysym & 0x00ffffffUL);
        else
            return 0;
        break;
    }

    int needed;
    if (codepoint < 0x80)
        needed = 1;
    else if (codepoint < 0x800)
        needed = 2;
    else if (codepoint < 0x10000)
        needed = 3;
    else if (codepoint <= 0x10ffff)
        needed = 4;
    else
        return 0;

    if (!buffer || nbytes < needed)
        return needed;
    switch (needed) {
    case 1:
        buffer[0] = (char) codepoint;
        break;
    case 2:
        buffer[0] = (char) (0xc0 | (codepoint >> 6));
        buffer[1] = (char) (0x80 | (codepoint & 0x3f));
        break;
    case 3:
        buffer[0] = (char) (0xe0 | (codepoint >> 12));
        buffer[1] = (char) (0x80 | ((codepoint >> 6) & 0x3f));
        buffer[2] = (char) (0x80 | (codepoint & 0x3f));
        break;
    default:
        buffer[0] = (char) (0xf0 | (codepoint >> 18));
        buffer[1] = (char) (0x80 | ((codepoint >> 12) & 0x3f));
        buffer[2] = (char) (0x80 | ((codepoint >> 6) & 0x3f));
        buffer[3] = (char) (0x80 | (codepoint & 0x3f));
        break;
    }
    return needed;
}

/* Call this and the three below with hostTextInputLock held. */
static void removePendingCommit(PendingCommit **link)
{
    PendingCommit *node = *link;
    *link = node->next;
    if (!node->transient)
        pendingCommitCount--;
    free(node->text);
    free(node);
}

/* Count a commit that waits for the client, and drop the oldest one the client
 * never looked up when there are too many.
 */
static void countPendingCommit(void)
{
    if (++pendingCommitCount <= MAX_PENDING_COMMITS)
        return;
    PendingCommit **oldest = &pendingCommits;
    while ((*oldest)->transient)
        oldest = &(*oldest)->next;
    LOG("InputMethod commit queue full; dropping unconsumed commit '%s'\n",
        (*oldest)->text);
    removePendingCommit(oldest);
}

static PendingCommit *findPendingCommit(unsigned long commitId)
{
    for (PendingCommit *node = pendingCommits; node; node = node->next) {
        if (node->id == commitId)
            return node;
    }
    return NULL;
}

static void queuePendingCommitLocked(PendingCommit *node)
{
    /* id 0 is reserved to mean "no commit" (a real KeyPress leaves subwindow
     * None == 0), so skip it on wraparound. A collision with a still-live id
     * would need ~2^64 commits with one never consumed, so it is not guarded.
     */
    if (nextCommitId == 0)
        nextCommitId = 1;
    node->id = nextCommitId++;
    PendingCommit **link = &pendingCommits;
    while (*link)
        link = &(*link)->next;
    *link = node;
    if (!node->transient)
        countPendingCommit();
}

static XIM textOwnerLocked(const SDL_Event *event);

unsigned long inputMethodCommitText(char *text,
                                    const SDL_Event *event,
                                    Bool transient)
{
    PendingCommit *node = calloc(1, sizeof(*node));
    unsigned long id = 0;
    Bool endsPreedit = False;
    pthread_mutex_lock(&hostTextInputLock);
    XIM owner = textOwnerLocked(event);
    if (owner && !owner->closing) {
        endsPreedit = !node || XIMOfIC(focusedInputConnection) == owner;
        if (node) {
            node->owner = owner;
            node->text = text;
            node->transient = transient;
            queuePendingCommitLocked(node);
            id = node->id;
        }
    }
    pthread_mutex_unlock(&hostTextInputLock);
    if (id == 0) {
        free(node);
        free(text);
    }

    /* The done callback can change focus or close the original IM. Record
     * ownership before calling it and publish the event only if the commit is
     * still queued afterward.
     */
    if (endsPreedit)
        inputMethodHandlePreedit("", 0);
    pthread_mutex_lock(&hostTextInputLock);
    Bool queued = id != 0 && findPendingCommit(id);
    pthread_mutex_unlock(&hostTextInputLock);
    return queued ? id : 0;
}

void inputMethodKeepPendingText(unsigned long commitId)
{
    pthread_mutex_lock(&hostTextInputLock);
    PendingCommit *node = findPendingCommit(commitId);
    if (node && node->transient) {
        node->transient = False;
        countPendingCommit();
    }
    pthread_mutex_unlock(&hostTextInputLock);
}

char *inputMethodCopyPendingText(unsigned long commitId)
{
    pthread_mutex_lock(&hostTextInputLock);
    PendingCommit *node = findPendingCommit(commitId);
    char *copy = node ? strdup(node->text) : NULL;
    pthread_mutex_unlock(&hostTextInputLock);
    return copy;
}

char *inputMethodCopyPendingTextForIC(unsigned long commitId, XIC ic)
{
    pthread_mutex_lock(&hostTextInputLock);
    XIM owner = XIMOfIC(ic);
    PendingCommit *node = owner ? findPendingCommit(commitId) : NULL;
    char *copy = node && node->owner == owner ? strdup(node->text) : NULL;
    pthread_mutex_unlock(&hostTextInputLock);
    return copy;
}

void inputMethodConsumePendingText(unsigned long commitId)
{
    if (commitId == 0)
        return;
    pthread_mutex_lock(&hostTextInputLock);
    PendingCommit **link = &pendingCommits;
    while (*link && (*link)->id != commitId)
        link = &(*link)->next;
    if (*link)
        removePendingCommit(link);
    pthread_mutex_unlock(&hostTextInputLock);
}

Bool inputMethodHasFocusedIC(void)
{
    return !!focusedInputConnection;
}

/* True when a focused IC has host text input running, so the host makes text
 * for the keys typed. An IC focused before any window holds the host's keyboard
 * focus (a client that makes its context at start-up) has text input wanted but
 * not started: the host makes no text, and the keys typed then are delivered as
 * typed. The flag follows what the host runs, not the focused IC: after
 * XUnsetICFocus it stays set until the stop is applied, so keys typed before
 * the stop keep their owner. Safe from any thread.
 */
Bool inputMethodHasActiveTextInput(void)
{
    return textInputActive();
}

Bool inputMethodOwnsKeysOf(Uint32 windowId)
{
    HostTextInput now = readHostTextInput();
    if (!now.active || !now.method)
        return False;
#ifdef LIBX11_COMPAT_SDL3
    return windowId == now.windowId; /* SDL3: text input is per window */
#else
    (void) windowId; /* SDL2: text input is application-wide */
    return True;
#endif
}

/* True when the event was made before focus left some method; *owner is that
 * method. Text of the millisecond focus moved in is for the method that has
 * focus now, if any. Call it with hostTextInputLock held.
 */
static Bool departedOwnerLocked(const SDL_Event *event, XIM *owner)
{
    /* An event without a timestamp cannot be placed before the departure. */
    if (!departureCount || !event->common.timestamp)
        return False;
    Uint32 queuedMs = XC_EVENT_TIME_MS(event->common.timestamp);
    for (int i = 0; i < departureCount; i++) {
        Sint32 sinceMs = (Sint32) (queuedMs - departures[i].atMs);
        Bool last = i == departureCount - 1;
        if (sinceMs < 0 || (sinceMs == 0 && last && !wantedTextInput.focused)) {
            *owner = departures[i].method;
            return True;
        }
    }
    return False;
}

static XIM textOwnerLocked(const SDL_Event *event)
{
    XIM owner = NULL;
    if (!departedOwnerLocked(event, &owner) && hostTextInput.active)
        owner = hostTextInput.method;
    return owner;
}

XIM inputMethodTextOwner(const SDL_Event *event)
{
    pthread_mutex_lock(&hostTextInputLock);
    XIM owner = textOwnerLocked(event);
    pthread_mutex_unlock(&hostTextInputLock);
    return owner;
}

Bool inputMethodHasActivePreedit(void)
{
    return focusedInputConnection &&
           GET_XIC_STRUCT(focusedInputConnection)->preeditActive;
}

/* What a stop does with text already queued for the window. A context that lost
 * focus keeps the text typed into it queued; with no context wanting text the
 * stop is outright.
 */
typedef enum { KEEP_QUEUED_TEXT, DROP_QUEUED_TEXT } QueuedTextPolicy;

/* Host text input owner. Every start, stop and input-rect call into SDL for an
 * IC goes through the three host*On helpers below, on the main thread. The rest
 * of the library leaves a TextInputRequest, and only the close of the last
 * display stops text input directly.
 *
 * SDL3 runs text input per window; SDL2's is application-wide and the window is
 * ignored.
 */
static Uint32 focusedWindowId(void)
{
    SDL_Window *focused = SDL_GetKeyboardFocus();
    return focused ? SDL_GetWindowID(focused) : 0;
}

/* Start host text input on the window and say whether it started. SDL3 has
 * nothing to start before a window exists, so an unknown id fails and the
 * caller starts again once a window gains focus; SDL2 always starts.
 */
static Bool hostStartTextInputOn(Uint32 windowId)
{
#ifdef LIBX11_COMPAT_SDL3
    SDL_Window *window = SDL_GetWindowFromID(windowId);
    return window && xc_StartTextInputOn(window);
#else
    (void) windowId;
    SDL_StartTextInput();
    return True;
#endif
}

/* Stop host text input on the window, if it still exists. SDL2 stops the
 * application-wide input, including the start SDL2 makes at video init, and
 * flushes the text queued for it: KEEP_QUEUED_TEXT saves the queue and restores
 * it around the stop, DROP_QUEUED_TEXT is the plain stop. SDL3 never flushes
 * queued text.
 *
 * Returns False when text input still runs, because SDL2 could not save the
 * queue.
 */
static Bool hostStopTextInputOn(Uint32 windowId, QueuedTextPolicy queuedText)
{
#ifdef LIBX11_COMPAT_SDL3
    (void) queuedText;
    SDL_Window *window = SDL_GetWindowFromID(windowId);
    if (window)
        xc_StopTextInputOn(window);
#else
    (void) windowId;
    if (queuedText == KEEP_QUEUED_TEXT)
        return xc_StopTextInputKeepingQueue();
    SDL_StopTextInput();
#endif
    return True;
}

/* Place the IME candidate rectangle for the window text input runs on. */
static void hostSetTextInputRectOn(Uint32 windowId, const SDL_Rect *rect)
{
#ifdef LIBX11_COMPAT_SDL3
    SDL_Window *window = SDL_GetWindowFromID(windowId);
    if (window)
        xc_SetTextInputRectOn(window, rect);
#else
    (void) windowId;
    /* SDL2 before 2.0.22 declares the rect parameter without const. */
    SDL_SetTextInputRect((SDL_Rect *) rect);
#endif
#ifdef __EMSCRIPTEN__
    char script[160];
    snprintf(script, sizeof(script),
             "if(window.__libx11CompatSetImeRect)"
             "window.__libx11CompatSetImeRect(%d,%d,%d,%d)",
             rect->x, rect->y, rect->w, rect->h);
    emscripten_run_script(script);
#endif
}

/* A change of host text input that a caller asks for. */
typedef enum {
    CHANGE_NOTHING,         /* only place the candidate rectangle */
    START_ON_WINDOW,        /* on a window seen to hold keyboard focus */
    START_ON_FOCUS,         /* on the window that holds keyboard focus */
    RESTART_ON_FOCUS,       /* the same, also where it runs already */
    STOP_AFTER_WAITING_KEYS /* once no keydown waits */
} TextInputChange;

/* What the main thread is asked to do with host text input. It holds all the
 * main thread needs: the IC and its method can be gone when it is applied.
 */
typedef struct {
    Bool methodClosed; /* before the change, stop what ran for the method */
    TextInputChange change;
    Uint32 windowId;             /* START_ON_WINDOW */
    QueuedTextPolicy stopPolicy; /* STOP_AFTER_WAITING_KEYS */
    CandidateArea area;
    Bool clearComposition; /* drop the host's composition first */
} TextInputRequest;

/* The calls not applied yet, merged into one. Under hostTextInputLock. */
static TextInputRequest requestedTextInput = {.change = CHANGE_NOTHING};

/* What the focused IC wants of host text input, once a request was taken. Main
 * thread only. SDL is told by settleHostTextInput, below.
 */
typedef struct {
    Bool on;
    Uint32 windowId;
    Bool stopPending; /* a stop was asked for and SDL was not told yet */
    QueuedTextPolicy stopPolicy;
} TextInputWish;

static TextInputWish wishedTextInput = {False, 0, False, DROP_QUEUED_TEXT};

/* The text and keys made up to now belong to the method, whatever runs next.
 * Call it with hostTextInputLock held.
 */
static void noteDepartureLocked(XIM method)
{
    Uint32 nowMs = XC_EVENT_TIME_MS(XC_NOW_EVENT_TS());
    int capacity = (int) (sizeof(departures) / sizeof(departures[0]));
    if (!departureCount || departures[departureCount - 1].method != method) {
        if (departureCount == capacity)
            memmove(departures, departures + 1,
                    (size_t) --departureCount * sizeof(departures[0]));
        departures[departureCount++].method = method;
    }
    departures[departureCount - 1].atMs = nowMs;
}

static void forgetDepartures(void)
{
    pthread_mutex_lock(&hostTextInputLock);
    departureCount = 0;
    pthread_mutex_unlock(&hostTextInputLock);
}

/* Say what the host runs from now on. Text input that ran for another method,
 * or that no longer runs, leaves text behind that is still its method's. A
 * closed method leaves none here: another that takes over without a stop takes
 * the keys that wait, and so their text. Call it with hostTextInputLock held.
 */
static void setHostTextInputLocked(HostTextInput next)
{
    if (hostTextInput.method && next.method != hostTextInput.method)
        noteDepartureLocked(hostTextInput.method);
    hostTextInput = next;
}

/* Tell SDL to start text input for the focused IC on the window. The flag says
 * what the host did, so a start that had no window leaves it clear. Does
 * nothing when text input already runs there, so a client that calls
 * XSetICFocus on every FocusIn keeps its session. SDL3 stops the window it ran
 * on before starting the new one, because the drivers keep device-wide state
 * (Cocoa's field editor, Wayland's seat text-input object) that the old window
 * would otherwise keep using.
 */
static void startHostTextInputNow(Uint32 windowId)
{
#ifdef LIBX11_COMPAT_SDL3
    Uint32 previous = readHostTextInput().windowId;
    if (previous && previous != windowId)
        hostStopTextInputOn(previous, KEEP_QUEUED_TEXT);
#endif
    Bool started = hostStartTextInputOn(windowId);
    pthread_mutex_lock(&hostTextInputLock);
    HostTextInput next = {False, 0, NULL, False};
    if (started)
        next = (HostTextInput) {True, windowId, wantedTextInput.method, False};
    setHostTextInputLocked(next);
    pthread_mutex_unlock(&hostTextInputLock);
}

/* Tell SDL to stop text input on the window it runs on, and say it no longer
 * runs. When SDL could not, it still makes text for the keys: the state stays
 * as it is and the function returns False.
 */
static Bool stopHostTextInputNow(QueuedTextPolicy queuedText)
{
    if (!hostStopTextInputOn(readHostTextInput().windowId, queuedText))
        return False;
    pthread_mutex_lock(&hostTextInputLock);
    setHostTextInputLocked((HostTextInput) {False, 0, NULL, False});
    pthread_mutex_unlock(&hostTextInputLock);
    return True;
}

/* True when SDL already runs text input where the IC now wants it. Abandoned
 * text input is started again, once the keys that are nobody's are converted.
 */
static Bool hostTextInputRunsWhereWished(void)
{
    HostTextInput now = readHostTextInput();
    if (now.abandoned)
        return False;
#ifdef LIBX11_COMPAT_SDL3
    return now.active && now.windowId == wishedTextInput.windowId;
#else
    return now.active; /* application-wide: only the window is noted */
#endif
}

/* Move SDL's text input to what the focused IC wants, but only while no keydown
 * SDL already made waits to be converted. SDL decides at the pump whether a key
 * gets text, and the library decides at conversion whether the input method
 * owns that key. A change in between makes a key owned with no text (lost) or
 * raw with text (doubled). A start that fails is not tried again here: the next
 * focus or key asks for it. A stop SDL could not make goes on waiting, and is
 * tried again at the next pump. Main thread only.
 */
static void settleHostTextInput(void)
{
    if (wishedTextInput.on ? hostTextInputRunsWhereWished()
                           : !wishedTextInput.stopPending)
        return;

    /* Only a running text input has keys the input method owns. */
    if ((wishedTextInput.on || textInputActive()) &&
        inputMethodKeydownAwaitsConversion())
        return;

    /* Text for a key that was nobody's would go to the method that starts. */
    if (readHostTextInput().abandoned && inputMethodTextAwaitsConversion())
        return;
    if (wishedTextInput.on) {
        startHostTextInputNow(wishedTextInput.windowId);
        wishedTextInput.on = textInputActive();
    } else if (stopHostTextInputNow(wishedTextInput.stopPolicy)) {
        wishedTextInput.stopPending = False;
    }
}

/* The focused IC wants host text input on the window. SDL is told when no
 * keydown waits. SDL2's runs for the whole application, so there the window is
 * only noted.
 */
static void wishHostTextInputOn(Uint32 windowId)
{
    wishedTextInput.on = True;
    wishedTextInput.stopPending = False;
    wishedTextInput.windowId = windowId;
#ifndef LIBX11_COMPAT_SDL3
    pthread_mutex_lock(&hostTextInputLock);
    if (hostTextInput.active)
        hostTextInput.windowId = windowId;
    pthread_mutex_unlock(&hostTextInputLock);
#endif
}

/* The host makes text for the window the IC now serves. On the window it runs
 * on already the restart is immediate, with no state a queued key could see
 * change; on another window it is a move, which waits for the keys already
 * generated. Either way it is a start, which takes back a stop that waits.
 */
static void restartHostTextInputOn(Uint32 windowId)
{
    HostTextInput now = readHostTextInput();
    wishHostTextInputOn(windowId);
    if (now.active && !now.abandoned && windowId == now.windowId) {
        stopHostTextInputNow(KEEP_QUEUED_TEXT);
        startHostTextInputNow(windowId);
    }
}

/* No IC wants host text input. A stop that keeps the queued text stays a
 * keeping stop when a later request asks for a plain one: the text queued for
 * keys the input method owns must not be flushed.
 */
static void wishHostTextInputOff(QueuedTextPolicy queuedText)
{
    if (!wishedTextInput.stopPending || queuedText == KEEP_QUEUED_TEXT)
        wishedTextInput.stopPolicy = queuedText;
    wishedTextInput.on = False;
    wishedTextInput.stopPending = True;
}

/* Stop host text input at once, whatever waits, because the method it ran for
 * was closed: keys that wait are converted raw and the text that waits has no
 * owner. A method that took text input over since then keeps it. When SDL
 * refuses the stop, the keys typed until it is made are nobody's as well.
 */
static void stopHostTextInputWithoutMethod(void)
{
    HostTextInput now = readHostTextInput();
    if (!now.active || now.method)
        return;
    wishedTextInput.on = False;
    wishedTextInput.stopPolicy = KEEP_QUEUED_TEXT;
    wishedTextInput.stopPending = !stopHostTextInputNow(KEEP_QUEUED_TEXT);
    /* Look after the stop: the host can commit its composition as it stops. */
    Bool keysWait = inputMethodKeydownAwaitsConversion();
    Bool textWaits = inputMethodTextAwaitsConversion();
    pthread_mutex_lock(&hostTextInputLock);
    hostTextInput.abandoned = !hostTextInput.method &&
                              (keysWait || textWaits || hostTextInput.active);
    pthread_mutex_unlock(&hostTextInputLock);
}

/* Place the candidate rectangle, in the coordinates of the top-level window the
 * area is in now. Its window can be gone by the time the request is applied.
 */
static void placeCandidateArea(Uint32 windowId, const CandidateArea *area)
{
    if (area->window == None || !IS_TYPE(area->window, WINDOW))
        return;
    Window top = area->window;
    while (GET_PARENT(top) != None && GET_PARENT(top) != SCREEN_WINDOW)
        top = GET_PARENT(top);
    SDL_Rect rect = area->rect;
    translateWindowPoint(area->window, top, rect.x, rect.y, &rect.x, &rect.y);
    hostSetTextInputRectOn(windowId, &rect);
}

/* Do what the request says, on the main thread. */
static void applyTextInputRequest(const TextInputRequest *request)
{
    if (request->clearComposition)
        xc_ClearComposition();
    if (request->methodClosed)
        stopHostTextInputWithoutMethod();
    Bool starts = request->change == START_ON_WINDOW ||
                  request->change == START_ON_FOCUS ||
                  request->change == RESTART_ON_FOCUS;
    Uint32 windowId = 0;
    if (request->change == START_ON_WINDOW)
        windowId = request->windowId;
    else if (starts || request->area.window != None)
        windowId = focusedWindowId();
#ifdef LIBX11_COMPAT_SDL3
    /* Focus moved on while the event that said so waited in the queue; a later
     * gain event starts the window that holds focus now.
     */
    if (request->change == START_ON_WINDOW && focusedWindowId() != windowId)
        return;
#endif
    placeCandidateArea(windowId, &request->area);
    if (request->change == RESTART_ON_FOCUS)
        restartHostTextInputOn(windowId);
    else if (starts)
        wishHostTextInputOn(windowId);
    else if (request->change == STOP_AFTER_WAITING_KEYS)
        wishHostTextInputOff(request->stopPolicy);
}

/* Merge a newer call into the request not applied yet, so that applying the
 * result does what applying both in turn would have done.
 */
static void mergeTextInputRequest(TextInputRequest *waiting,
                                  const TextInputRequest *newer)
{
    TextInputRequest merged = *newer;
    merged.clearComposition |= waiting->clearComposition;
    merged.methodClosed |= waiting->methodClosed;
    if (newer->area.window == None)
        merged.area = waiting->area;
    if (newer->change == CHANGE_NOTHING) {
        merged.change = waiting->change;
        merged.windowId = waiting->windowId;
        merged.stopPolicy = waiting->stopPolicy;
    }

    /* The window that holds focus is looked up when the start is applied, so it
     * covers the window a later event names. A restart also starts.
     */
    if (newer->change == START_ON_WINDOW &&
        (waiting->change == START_ON_FOCUS ||
         waiting->change == RESTART_ON_FOCUS))
        merged.change = waiting->change;
    if (newer->change == START_ON_FOCUS && waiting->change == RESTART_ON_FOCUS)
        merged.change = RESTART_ON_FOCUS;
    if (newer->change == STOP_AFTER_WAITING_KEYS &&
        waiting->change == STOP_AFTER_WAITING_KEYS &&
        waiting->stopPolicy == KEEP_QUEUED_TEXT)
        merged.stopPolicy = KEEP_QUEUED_TEXT;
    /* A closed method's stop is at once, so none is left to wait for keys. */
    if (merged.methodClosed && merged.change == STOP_AFTER_WAITING_KEYS)
        merged.change = CHANGE_NOTHING;
    *waiting = merged;
}

/* Ask for a change of host text input from any thread. The main thread applies
 * it at once. Another thread only leaves it, for the main thread to apply
 * before it next asks the host for keys: that is when SDL decides whether a key
 * gets text, so nothing is gained by waiting, and the main thread may itself be
 * waiting for that thread.
 */
static void askHostTextInput(const TextInputRequest *request)
{
    pthread_mutex_lock(&hostTextInputLock);
    mergeTextInputRequest(&requestedTextInput, request);
    pthread_mutex_unlock(&hostTextInputLock);
    inputMethodSettleTextInput();
}

static CandidateArea candidateAreaOf(const _XIC *ic);

/* The IC that its caller found focused wants host text input. Text input that
 * runs already is its method's from now on, also while a move to another window
 * waits, unless it is abandoned: then the method starts after the keys that
 * wait. What is wanted and the request change under one lock, here and below,
 * so that calls from two threads leave both saying the same. The caller passes
 * the IC, because another thread can move the focus meanwhile. That thread
 * clears the focus before it asks for its stop, so an IC that is still focused
 * under the lock has no stop behind it that this start would undo.
 */
static void askStartForIC(XIC inputConnection, TextInputChange change)
{
    TextInputRequest request = {
        .change = change,
        .area = candidateAreaOf(GET_XIC_STRUCT(inputConnection))};
    pthread_mutex_lock(&hostTextInputLock);
    if (focusedInputConnection != inputConnection) {
        pthread_mutex_unlock(&hostTextInputLock);
        return;
    }
    XIM method = XIMOfIC(inputConnection);
    wantedTextInput.focused = True;
    wantedTextInput.method = method;
    wantedTextInput.area = request.area;
    if (hostTextInput.active && !hostTextInput.abandoned)
        setHostTextInputLocked(
            (HostTextInput) {True, hostTextInput.windowId, method, False});
    mergeTextInputRequest(&requestedTextInput, &request);
    pthread_mutex_unlock(&hostTextInputLock);
    inputMethodSettleTextInput();
}

/* The IC lost focus, so nothing starts text input until one is focused. */
static void askStopForLostFocus(void)
{
    TextInputRequest request = {.change = STOP_AFTER_WAITING_KEYS,
                                .stopPolicy = KEEP_QUEUED_TEXT};
    pthread_mutex_lock(&hostTextInputLock);
    wantedTextInput.focused = False;
    mergeTextInputRequest(&requestedTextInput, &request);
    pthread_mutex_unlock(&hostTextInputLock);
    inputMethodSettleTextInput();
}

/* The method is closed. It owns no key or text from here on, whichever thread
 * closes it. When keys wait and text input went on for another method, that one
 * takes them, so the text that waits goes there too. Otherwise what waits is
 * nobody's: text input that ran for the method is to stop, and the next method
 * starts after the waiting keys and text, also when text input stopped before
 * the close.
 *
 * Returns True when text input ran for the method, so that the caller asks for
 * that stop. Call it with hostTextInputLock held.
 */
static Bool disownHostTextInputLocked(XIM method, Bool keysWait)
{
    Bool ranForIt = hostTextInput.active && hostTextInput.method == method;
    Bool runsForAnother =
        hostTextInput.active && hostTextInput.method && !ranForIt;
    Bool leftEarlier = False;
    int kept = 0;
    for (int i = 0; i < departureCount; i++) {
        if (departures[i].method == method) {
            leftEarlier = True;
            if (runsForAnother && keysWait)
                continue;
            departures[i].method = NULL;
        }
        departures[kept++] = departures[i];
    }
    departureCount = kept;
    if (ranForIt) {
        hostTextInput.method = NULL;

        /* The keys that wait are raw now, whichever method had focus as they
         * were typed, so none of them keeps the text for one.
         */
        if (keysWait)
            departureCount = 0;
    }
    if (ranForIt || (leftEarlier && !hostTextInput.active))
        hostTextInput.abandoned = True;
    if (wantedTextInput.method == method)
        wantedTextInput.method = NULL;
    return ranForIt;
}

/* The last display closes and SDL with it, so nothing can wait or be retried:
 * when the queued text cannot be kept it goes too, since nobody can read it.
 */
static void endHostTextInputOnMain(void *unused)
{
    (void) unused;
    pthread_mutex_lock(&hostTextInputLock);
    requestedTextInput = (TextInputRequest) {.change = CHANGE_NOTHING};
    wantedTextInput.method = NULL;
    pthread_mutex_unlock(&hostTextInputLock);
    wishedTextInput.on = False;
    wishedTextInput.stopPending = False;
    if (!stopHostTextInputNow(KEEP_QUEUED_TEXT))
        stopHostTextInputNow(DROP_QUEUED_TEXT);
}

/* Stop host text input while no IC is focused, so a window that selects key
 * events gets one KeyPress per key and no doubled text event. Another thread
 * can focus one after the caller looked, and then it keeps its text input.
 */
void inputMethodStopHostTextInput(void)
{
    TextInputRequest request = {.change = STOP_AFTER_WAITING_KEYS,
                                .stopPolicy = DROP_QUEUED_TEXT};
    pthread_mutex_lock(&hostTextInputLock);
    if (!wantedTextInput.focused)
        mergeTextInputRequest(&requestedTextInput, &request);
    pthread_mutex_unlock(&hostTextInputLock);
    inputMethodSettleTextInput();
}

/* Start the text input an IC asked for before any window had keyboard focus. A
 * client that makes its context at start-up focuses it then, and the start was
 * skipped; without this a Russian layout or an IME produces no commit until the
 * client happens to focus the context again. SDL3 runs text input per window,
 * so a focus event for a window that no longer holds focus starts nothing. Call
 * it when the SDL window windowId gains keyboard focus.
 */
void inputMethodStartTextInputOnFocus(Uint32 windowId)
{
    TextInputRequest request = {.change = START_ON_WINDOW,
                                .windowId = windowId};
    pthread_mutex_lock(&hostTextInputLock);
    Bool focused = wantedTextInput.focused;
    request.area = wantedTextInput.area;
    if (focused)
        mergeTextInputRequest(&requestedTextInput, &request);
    pthread_mutex_unlock(&hostTextInputLock);
    if (focused)
        inputMethodSettleTextInput();
}

/* Apply what was asked for and any change that waited for keydowns. The main
 * thread calls this before it asks the host for keys, which is when SDL decides
 * whether a key gets text, and after each keydown it converts. Another thread
 * that converts keydowns leaves the change to that next pump and never waits:
 * the main thread may be waiting for it.
 */
void inputMethodSettleTextInput(void)
{
    if (!libx11CompatOnMainEventThread())
        return;
    pthread_mutex_lock(&hostTextInputLock);
    TextInputRequest request = requestedTextInput;
    requestedTextInput = (TextInputRequest) {.change = CHANGE_NOTHING};
    pthread_mutex_unlock(&hostTextInputLock);
    applyTextInputRequest(&request);
    settleHostTextInput();
}

/* A key arrived from the window, so it holds the host keyboard focus even when
 * SDL sent no focus event for it (a window born focused). Starts the text input
 * the focused IC is still waiting for. SDL3 runs text input per window, so a
 * key from another window moves it there; SDL2 only notes the window. Costs one
 * read of the state once text input runs on the key's window.
 */
void inputMethodStartTextInputOnKey(Uint32 windowId)
{
    HostTextInput now = readHostTextInput();
    if (now.active && now.windowId == windowId)
        return;
    inputMethodStartTextInputOnFocus(windowId);
}

static void discardPreedit(_XIC *ic)
{
    free(ic->preeditText);
    ic->preeditText = NULL;
    ic->preeditActive = False;
    ic->preeditLength = 0;
    if (deferredPreeditIC == (XIC) ic)
        deferredPreeditIC = NULL;
}

/* Text already queued for this IC is still its method's once focus leaves. */
static void noteDeparture(XIC inputConnection)
{
    if (!inputConnection)
        return;
    pthread_mutex_lock(&hostTextInputLock);
    if (hostTextInput.active && !hostTextInput.abandoned)
        noteDepartureLocked(XIMOfIC(inputConnection));
    pthread_mutex_unlock(&hostTextInputLock);
}

void inputMethodUnsetFocus(XIC inputConnection)
{
    if (inputConnection && focusedInputConnection != inputConnection)
        return;
    if (focusedInputConnection)
        inputMethodHandlePreedit("", 0);

    /* The clear above can fire a done callback that re-focuses another IC; do
     * not clobber that. Only finish the unset when this IC still holds focus.
     */
    if (inputConnection && focusedInputConnection != inputConnection)
        return;

    /* If that clear was only deferred (we were called from inside a preedit
     * callback), preeditActive may still be set; clear it, which also voids the
     * deferred update, so the IC is not stuck mid-preedit and skipping its
     * start callback when focused again.
     */
    if (focusedInputConnection)
        discardPreedit(GET_XIC_STRUCT(focusedInputConnection));
    noteDeparture(focusedInputConnection);
    focusedInputConnection = NULL;
    askStopForLostFocus();
}

/* Drop the preedit window entirely, used when the IC goes away or retargets. */
static void destroyInternalPreeditWindow(_XIC *ic)
{
    if (ic->preeditWindow != None && IS_TYPE(ic->preeditWindow, WINDOW))
        XDestroyWindow(ic->display, ic->preeditWindow);
    ic->preeditWindow = None;
    ic->preeditParent = None;
    ic->preeditRect = (SDL_Rect) {0, 0, 0, 0};
}

/* Take the preedit off screen. Unmapping a child of a mapped parent already
 * clears the uncovered region and posts the Expose that makes the client
 * repaint it, so the common path needs nothing else and never touches pixels
 * the client owns.
 *
 * A child of an unmapped parent takes neither step, because nothing is on
 * screen to repair. Its pixels are still sitting in the parent's backing
 * though, and would surface the moment the client maps, so clear that case
 * here. Clients do compose into a window before mapping it.
 */
static void clearInternalPreedit(_XIC *ic)
{
    if (ic->preeditWindow == None)
        return;
    if (!IS_TYPE(ic->preeditWindow, WINDOW)) {
        /* The client destroyed its window and took our child with it. */
        ic->preeditWindow = None;
        ic->preeditParent = None;
        return;
    }

    Window parent = ic->preeditParent;
    Bool parentMapped = IS_TYPE(parent, WINDOW) &&
                        GET_WINDOW_STRUCT(parent)->mapState != UnMapped;
    XUnmapWindow(ic->display, ic->preeditWindow);
    if (!parentMapped && IS_TYPE(parent, WINDOW)) {
        XClearArea(ic->display, parent, ic->preeditRect.x, ic->preeditRect.y,
                   (unsigned int) ic->preeditRect.w,
                   (unsigned int) ic->preeditRect.h, False);
    }
}

static void setInternalPreeditFont(_XIC *ic, GC gc)
{
    static const char *const preeditFonts[] = {
        "*Arial Unicode*",       "*Hiragino Sans GB*", "*STHeiti*",
        "*Noto Sans CJK*",       "*Source Han Sans*",  "*WenQuanYi*",
        "*Droid Sans Fallback*", "helvetica"};

    /* Resolve the preedit font once per IC and cache it. Probing up to eight
     * patterns on every keystroke while composing is needless work, and
     * XDestroyIC frees the cached font.
     */
    if (!ic->preeditFontResolved) {
        for (size_t i = 0; i < sizeof(preeditFonts) / sizeof(preeditFonts[0]);
             i++) {
            ic->preeditFont = XLoadQueryFont(ic->display, preeditFonts[i]);
            if (ic->preeditFont)
                break;
        }
        ic->preeditFontResolved = True;
    }
    if (ic->preeditFont)
        XSetFont(ic->display, gc, ic->preeditFont->fid);
}

static void drawInternalPreedit(_XIC *ic, const char *text, int len)
{
    if ((ic->style &
         (XIMPreeditArea | XIMPreeditPosition | XIMPreeditNothing)) == 0)
        return;
    Window target = (ic->style & XIMPreeditArea) ? ic->client : ic->focus;
    if (target == None)
        target = ic->focus != None ? ic->focus : ic->client;
    if (target == None || !IS_TYPE(target, WINDOW) || IS_INPUT_ONLY(target))
        return;
    clearInternalPreedit(ic);
    if (len <= 0)
        return;

    /* Preedit strings are short; cap before len * 8 so a pathological length
     * cannot overflow the rect math or hand XDrawString a huge count.
     */
    if (len > 4096)
        len = 4096;
    int minWidth = len * 8 + 8;
    SDL_Rect rect = {0, 0, minWidth, 18};
    if (ic->inputRect) {
        rect.x = ic->inputRect->x;
        rect.y = ic->inputRect->y;
        if (ic->inputRect->w > 0)
            rect.w = ic->inputRect->w;
        if (ic->inputRect->h > 0)
            rect.h = ic->inputRect->h;
    }
    if ((ic->style & XIMPreeditNothing) && !ic->inputRect) {
        rect.x = 2;
        rect.y = 2;
    }
    if (rect.w < minWidth)
        rect.w = minWidth;
    if (rect.h < 18)
        rect.h = 18;

    /* Draw into a library-owned child of the target rather than onto the
     * client's own drawable. Painting straight on the client destroys pixels it
     * owns: the erase carries no Expose, so the text under the preedit stays
     * blank until something unrelated repaints, and while composing the
     * client's repaints and the preedit fight over the same pixels, which is
     * the flicker. A child window keeps them separate and hands the repaint
     * back through the normal expose path on unmap. It is also what a real XIM
     * does for every non-callback style: the input method owns the preedit
     * window, the client never sees it drawn on.
     */
    if (ic->preeditWindow != None &&
        (!IS_TYPE(ic->preeditWindow, WINDOW) || ic->preeditParent != target))
        destroyInternalPreeditWindow(ic);
    if (ic->preeditWindow == None) {
        ic->preeditWindow = createInternalWindow(
            ic->display, target, rect.x, rect.y, (unsigned int) rect.w,
            (unsigned int) rect.h, 0, CopyFromParent, InputOutput,
            CopyFromParent, 0, NULL);
        if (ic->preeditWindow == None)
            return;
        ic->preeditParent = target;
        ic->preeditRect = rect;
    } else {
        /* Already unmapped, and its previous area already repaired, by the
         * clearInternalPreedit above.
         */
        XMoveResizeWindow(ic->display, ic->preeditWindow, rect.x, rect.y,
                          (unsigned int) rect.w, (unsigned int) rect.h);
        ic->preeditRect = rect;
    }

    GC gc = XCreateGC(ic->display, ic->preeditWindow, 0, NULL);
    if (!gc)
        return;
    unsigned long bg =
        ic->hasPreeditBackground ? ic->preeditBackground : 0xffffffff;
    unsigned long fg =
        ic->preeditForeground ? ic->preeditForeground : 0xff000000;
    XMapRaised(ic->display, ic->preeditWindow);
    XSetForeground(ic->display, gc, bg);
    XFillRectangle(ic->display, ic->preeditWindow, gc, 0, 0,
                   (unsigned int) rect.w, (unsigned int) rect.h);
    XSetForeground(ic->display, gc, fg);
    XSetBackground(ic->display, gc, bg);
    setInternalPreeditFont(ic, gc);
    Xutf8DrawString(ic->display, ic->preeditWindow, NULL, gc, 4, rect.h - 5,
                    text, len);
    XFreeGC(ic->display, gc);
}

/* The place the IC asks for, in the window it is given in. */
static CandidateArea candidateAreaOf(const _XIC *ic)
{
    CandidateArea area = {None, {0, 0, 0, 0}};
    if (!ic->inputRect)
        return area;
    Window source = (ic->style & XIMPreeditArea) ? ic->client : ic->focus;
    if (source == None || !IS_TYPE(source, WINDOW))
        source = ic->focus != None ? ic->focus : ic->client;
    area.window = source;
    area.rect = *ic->inputRect;
    if (area.rect.w <= 0)
        area.rect.w = 1;
    if (area.rect.h <= 0)
        area.rect.h = 18;
    return area;
}

/* Place the candidate rectangle on the window that holds keyboard focus. */
static void applyTextInputRectForIC(XIC inputConnection)
{
    TextInputRequest request = {
        .change = CHANGE_NOTHING,
        .area = candidateAreaOf(GET_XIC_STRUCT(inputConnection))};
    if (request.area.window == None)
        return;
    if (inputConnection == focusedInputConnection) {
        pthread_mutex_lock(&hostTextInputLock);
        wantedTextInput.area = request.area;
        pthread_mutex_unlock(&hostTextInputLock);
    }
    askHostTextInput(&request);
}

static void handlePreeditImpl(const char *text, int caret)
{
    if (!focusedInputConnection)
        return;

    /* User preedit callbacks below can re-enter Xlib and XDestroyIC or unfocus
     * this IC. Capture it so each callback can be followed by a check that
     * bails before touching freed or no-longer-focused state.
     */
    XIC self = focusedInputConnection;
    _XIC *ic = GET_XIC_STRUCT(self);
    const char *s = text ? text : "";
    free(ic->preeditText);
    ic->preeditText = *s ? strdup(s) : NULL;
    int len = (int) strlen(s);
    int charLen = countUtf8Chars(s);

    /* The host reports where the insertion point sits inside the composition;
     * clamp it into the preedit so a bogus backend value cannot drive the caret
     * past the text. A negative value means "unreported", so trail at the end
     * where a fresh composition normally sits.
     */
    if (caret < 0 || caret > charLen)
        caret = charLen;
    if ((ic->style & XIMPreeditCallbacks) == 0)
        drawInternalPreedit(ic, s, len);

    /* Start fires once when preedit text first appears; it is independent of
     * whether the IC registered a draw callback.
     */
    if (!ic->preeditActive && charLen > 0) {
        ic->preeditActive = True;
        if (ic->hasPreeditStartCallback && ic->preeditStartCallback.callback) {
            ic->preeditStartCallback.callback(
                (XIM) self, ic->preeditStartCallback.client_data, NULL);

            /* A callback that destroyed/unfocused this IC drops focus, so bail
             * before touching freed or no-longer-focused state. While merely
             * destroying (focus unchanged, IC still alive) keep going so the
             * done callback below still fires and start/done stay balanced.
             */
            if (focusedInputConnection != self)
                return;
        }
    }

    /* Only deliver draw/caret while a preedit is actually live. events.c clears
     * preedit with an empty string before every commit, so without this gate a
     * callback-style client gets a spurious empty draw on each plain keystroke.
     * A real clear still fires here because preeditActive is not reset until
     * the done block below. During teardown the clearing draw fires but the
     * caret is skipped, then control falls through to the done callback.
     */
    if ((ic->preeditActive || charLen > 0) && ic->hasPreeditDrawCallback &&
        ic->preeditDrawCallback.callback) {
        XIMText ximText = {
            .length =
                (unsigned short) (charLen > USHRT_MAX ? USHRT_MAX : charLen),
            .feedback = NULL,
            .encoding_is_wchar = False,
            .string.multi_byte = (char *) s,
        };
        XIMPreeditDrawCallbackStruct draw = {
            .caret = caret,
            .chg_first = 0,
            .chg_length = ic->preeditLength,
            .text = &ximText,
        };
        ic->preeditDrawCallback.callback(
            (XIM) self, ic->preeditDrawCallback.client_data, (XPointer) &draw);
        if (focusedInputConnection != self)
            return;
        if (!ic->destroying && ic->hasPreeditCaretCallback &&
            ic->preeditCaretCallback.callback) {
            XIMPreeditCaretCallbackStruct caretCb = {
                .position = caret,
                .direction = XIMAbsolutePosition,
                .style = XIMIsPrimary,
            };
            ic->preeditCaretCallback.callback(
                (XIM) self, ic->preeditCaretCallback.client_data,
                (XPointer) &caretCb);
            if (focusedInputConnection != self)
                return;
        }
    }
    ic->preeditLength = charLen;

    /* Done fires when preedit text clears, also independent of the draw
     * callback so start/done stay balanced for status-only ICs.
     */
    if (ic->preeditActive && charLen == 0) {
        ic->preeditActive = False;
        if (ic->hasPreeditDoneCallback && ic->preeditDoneCallback.callback)
            ic->preeditDoneCallback.callback(
                (XIM) self, ic->preeditDoneCallback.client_data, NULL);
    }
}

void inputMethodHandlePreedit(const char *text, int caret)
{
    /* A preedit callback may unfocus or XDestroyIC its IC, and both route back
     * through inputMethodUnsetFocus -> inputMethodHandlePreedit("", 0), which
     * would re-fire the callbacks and recurse. Run the body at most one level
     * deep and apply a nested update afterwards. It can also come from a
     * callback that drains events, as XSync does, and dropping a commit's clear
     * would strand the composition. Teardown drops focus, which voids it.
     */
    if (handlingPreedit) {
        deferPreedit(focusedInputConnection, text, caret);
        return;
    }
    handlingPreedit = True;
    handlePreeditImpl(text, caret);

    /* Applying one can raise the next. Each normally comes from a queued event,
     * so the bound only stops a callback that feeds itself.
     */
    for (int round = 0; round < 16 && deferredPreeditIC &&
                        deferredPreeditIC == focusedInputConnection;
         round++) {
        char *nested = deferredPreeditText;
        deferredPreeditText = NULL;
        deferredPreeditIC = NULL;
        handlePreeditImpl(nested, deferredPreeditCaret);
        free(nested);
    }
    free(deferredPreeditText);
    deferredPreeditText = NULL;
    deferredPreeditIC = NULL;
    handlingPreedit = False;
}

char *XmbResetIC(XIC inputConnection)
{
    if (!inputConnection)
        return NULL;
    _XIC *ic = GET_XIC_STRUCT(inputConnection);

    /* Transfer ownership before notifying callbacks, which can destroy the IC.
     * Follow the UTF-8 convention of SDL preedit and XmbLookupString commits.
     */
    char *text = ic->preeditText;
    ic->preeditText = NULL;
    if (focusedInputConnection == inputConnection) {
        Bool hadPreedit = text || ic->preeditActive;
        if (inputMethodQueuedCommitEndsPreedit(XIMOfIC(inputConnection))) {
            /* Returning it too would deliver the composition twice. */
            free(text);
            text = NULL;
        }

        /* Cancel even before an editing event has reached the IC. Do this
         * before the preedit callbacks can transfer focus to another IC.
         */
        TextInputRequest clear = {.change = CHANGE_NOTHING,
                                  .clearComposition = True};
        askHostTextInput(&clear);
        if (focusedInputConnection != inputConnection)
            return text;
        applyTextInputRectForIC(inputConnection);
        if (focusedInputConnection != inputConnection)
            return text;
        inputMethodDiscardQueuedPreedit();
        if (hadPreedit)
            inputMethodHandlePreedit("", 0);
    }
    return text;
}

/* Preedit text is held as UTF-8, the same as XmbResetIC returns it. */
char *Xutf8ResetIC(XIC inputConnection)
{
    return XmbResetIC(inputConnection);
}

KeySym getKeySymForChar(char c)
{
    const static struct {
        char character;
        KeySym keySym;
    } charMapping[] = {
        {' ', XK_space},        {'\n', XK_Linefeed},   {'\r', XK_Return},
        {'\t', XK_Tab},         {'\b', XK_BackSpace},  {'-', XK_minus},
        {'+', XK_plus},         {'#', XK_numbersign},  {'*', XK_asterisk},
        {'~', XK_asciitilde},   {'\'', XK_quoteright}, {'"', XK_quotedbl},
        {'!', XK_exclam},       {'@', XK_at},          {'%', XK_percent},
        {'&', XK_ampersand},    {'$', XK_dollar},      {'/', XK_slash},
        {'(', XK_parenleft},    {')', XK_parenright},  {'[', XK_bracketleft},
        {']', XK_bracketright}, {'{', XK_braceleft},   {'}', XK_braceright},
        {'?', XK_question},     {'\\', XK_backslash},  {'<', XK_less},
        {'>', XK_greater},      {'|', XK_bar},         {'_', XK_underscore},
        {'^', XK_asciicircum},  {',', XK_comma},       {';', XK_semicolon},
        {'.', XK_period},       {':', XK_colon},       {'=', XK_equal},
        {'`', XK_quoteleft},
    };
    if (c >= 'a' && c <= 'z')
        return XK_a + (c - 'a');
    if (c >= 'A' && c <= 'Z')
        return XK_A + (c - 'A');
    if (c >= '0' && c <= '9')
        return XK_0 + (c - '0');
    for (size_t i = 0; i < sizeof(charMapping) / sizeof(charMapping[0]); i++) {
        if (charMapping[i].character == c)
            return charMapping[i].keySym;
    }
    LOG("Did not Found mapping for char '%c' (%d)\n", c, c);
    return NoSymbol;
}

void inputMethodReset(void)
{
    /* Drop focus and all queued commits on final XCloseDisplay. Unsetting focus
     * clears active preedit and stops host text input.
     */
    if (focusedInputConnection)
        inputMethodUnsetFocus(focusedInputConnection);
    if (textInputActive())
        runOnMainThread(endHostTextInputOnMain, NULL);
    forgetDepartures();
    pthread_mutex_lock(&hostTextInputLock);
    while (pendingCommits)
        removePendingCommit(&pendingCommits);
    pthread_mutex_unlock(&hostTextInputLock);
}

static void dropCommitsOfLocked(XIM inputMethod)
{
    PendingCommit **link = &pendingCommits;
    while (*link) {
        if ((*link)->owner == inputMethod)
            removePendingCommit(link);
        else
            link = &(*link)->next;
    }
}

/* ICs can still be explicitly destroyed after their IM is closed. */
static void detachContextsLocked(XIM inputMethod)
{
    for (XIC context = inputMethod->contexts; context;) {
        _XIC *ic = GET_XIC_STRUCT(context);
        XIC next = ic->next;
        if (pendingFocusTarget == context)
            pendingFocusTarget = NULL;
        ic->im = NULL;
        ic->next = NULL;
        context = next;
    }
}

Status XCloseIM(XIM inputMethod)
{
    if (!inputMethod)
        return 0;
    pthread_mutex_lock(&hostTextInputLock);
    Bool closing = inputMethod->closing;
    inputMethod->closing = True;
    Bool focused = XIMOfIC(focusedInputConnection) == inputMethod;
    pthread_mutex_unlock(&hostTextInputLock);
    if (closing)
        return 0;
    if (focused)
        inputMethodUnsetFocus(focusedInputConnection);

    /* All at once, so no other thread finds the method half removed. */
    Bool keysWait = inputMethodKeydownAwaitsConversion();
    pthread_mutex_lock(&hostTextInputLock);
    Bool ranForIt = disownHostTextInputLocked(inputMethod, keysWait);
    dropCommitsOfLocked(inputMethod);
    detachContextsLocked(inputMethod);
    pthread_mutex_unlock(&hostTextInputLock);
    if (ranForIt) {
        TextInputRequest request = {.methodClosed = True};
        askHostTextInput(&request);
    }
    free(inputMethod->locale);
    free(inputMethod);
    return True;
}

Display *XDisplayOfIM(XIM inputMethod)
{
    return inputMethod ? inputMethod->display : NULL;
}

char *XLocaleOfIM(XIM inputMethod)
{
    return inputMethod ? inputMethod->locale : NULL;
}

XIM XIMOfIC(XIC inputConnection)
{
    return inputConnection ? GET_XIC_STRUCT(inputConnection)->im : NULL;
}

char *XSetLocaleModifiers(_Xconst char *modifier_list)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XSetLocaleModifiers.3.xhtml
    if (!modifier_list || modifier_list[0] == '\0')
        return currLocaleModifierList;
    Bool isImSpec = modifier_list[0] == '@' && modifier_list[1] == 'i' &&
                    modifier_list[2] == 'm' && modifier_list[3] == '=';
    Bool currentIsDefault =
        !strcmp(currLocaleModifierList, defaultLocaleModifierList);
    if (!isImSpec && !currentIsDefault)
        return NULL;
    char *curr = currLocaleModifierList;
    currLocaleModifierList = strdup(modifier_list);
    if (!currLocaleModifierList) {
        currLocaleModifierList = curr;
        return NULL;
    }
    return curr;
}

XIM XOpenIM(Display *display,
            struct _XrmHashBucketRec *db,
            char *res_name,
            char *res_class)
{
    if (!display)
        return NULL;
    const char *locale = setlocale(LC_CTYPE, NULL);
    if (!locale)
        return NULL;

    XIM im = calloc(1, sizeof(*im));
    if (!im)
        return NULL;
    im->locale = strdup(locale);
    if (!im->locale) {
        free(im);
        return NULL;
    }
    im->display = display;

    char *envXModifiers = getenv("XMODIFIERS");
    if (envXModifiers)
        XSetLocaleModifiers(envXModifiers);
    return im;
}

void XDestroyIC(XIC inputConnection)
{
    if (!inputConnection)
        return;
    _XIC *ic = GET_XIC_STRUCT(inputConnection);
    if (ic->destroying)
        return;
    ic->destroying = True;

    /* If XSetICFocus is mid-switch into this IC, tell it the target died so it
     * does not install and dereference this freed connection.
     */
    if (pendingFocusTarget == inputConnection)
        pendingFocusTarget = NULL;
    inputMethodUnsetFocus(inputConnection);
    pthread_mutex_lock(&hostTextInputLock);
    if (ic->im) {
        XIC *link = &ic->im->contexts;
        while (*link != inputConnection)
            link = &GET_XIC_STRUCT(*link)->next;
        *link = ic->next;
    }
    pthread_mutex_unlock(&hostTextInputLock);
    discardPreedit(ic);
    destroyInternalPreeditWindow(ic);
    free(ic->inputRect);
    if (ic->preeditFont)
        XFreeFont(ic->display, ic->preeditFont);
    free(inputConnection);
}

static Bool styleIsSupported(XIMStyle style)
{
    for (int i = 0; i < supportedStyles.count_styles; i++) {
        if (supportedStyles.supported_styles[i] == style)
            return True;
    }
    return False;
}

static void consumeICAttributeValue(void **attrs, int *index)
{
    (void) attrs[(*index)++];
}

static Bool parseCommonICAttributes(XIC inputConnection,
                                    XVaNestedList attributes,
                                    Bool preedit)
{
    if (!attributes)
        return False;
    void **attrs = (void **) attributes;
    int i = 0;
    char *key;
    while ((key = attrs[i++])) {
        if (!strcmp(key, XNVaNestedList)) {
            if (!parseCommonICAttributes(inputConnection, attrs[i++], preedit))
                return False;
        } else if (!strcmp(key, XNArea)) {
            XRectangle *rect = attrs[i++];
            if ((XIMPreeditArea & GET_XIC_STRUCT(inputConnection)->style) !=
                0) {
                SDL_Rect *inputRect;
                if ((inputRect = GET_XIC_STRUCT(inputConnection)->inputRect) ==
                    NULL) {
                    inputRect = malloc(sizeof(SDL_Rect));
                    if (!inputRect)
                        return False;
                    GET_XIC_STRUCT(inputConnection)->inputRect = inputRect;
                }
                inputRect->x = rect->x;
                inputRect->y = rect->y;
                inputRect->w = rect->width;
                inputRect->h = rect->height;
                applyTextInputRectForIC(inputConnection);
            }
        } else if (!strcmp(key, XNAreaNeeded)) {
            consumeICAttributeValue(attrs, &i);
        } else if (!strcmp(key, XNSpotLocation)) {
            XPoint *point = attrs[i++];
            if ((XIMPreeditPosition & GET_XIC_STRUCT(inputConnection)->style) !=
                0) {
                SDL_Rect *inputRect;
                if ((inputRect = GET_XIC_STRUCT(inputConnection)->inputRect) ==
                    NULL) {
                    inputRect = malloc(sizeof(SDL_Rect));
                    if (!inputRect)
                        return False;
                    GET_XIC_STRUCT(inputConnection)->inputRect = inputRect;
                }
                inputRect->x = point->x;
                inputRect->y = point->y;
                inputRect->w = 0;
                inputRect->h = 0;
                applyTextInputRectForIC(inputConnection);
            }
        } else if (!strcmp(key, XNColormap) || !strcmp(key, XNStdColormap) ||
                   !strcmp(key, XNBackgroundPixmap) ||
                   !strcmp(key, XNLineSpace) || !strcmp(key, XNCursor) ||
                   !strcmp(key, XNStatusStartCallback) ||
                   !strcmp(key, XNStatusDoneCallback) ||
                   !strcmp(key, XNStatusDrawCallback)) {
            consumeICAttributeValue(attrs, &i);
        } else if (!strcmp(key, XNPreeditStartCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback) {
                GET_XIC_STRUCT(inputConnection)->preeditStartCallback =
                    *callback;
                GET_XIC_STRUCT(inputConnection)->hasPreeditStartCallback = True;
            }
        } else if (!strcmp(key, XNPreeditDoneCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback) {
                GET_XIC_STRUCT(inputConnection)->preeditDoneCallback =
                    *callback;
                GET_XIC_STRUCT(inputConnection)->hasPreeditDoneCallback = True;
            }
        } else if (!strcmp(key, XNPreeditDrawCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback) {
                GET_XIC_STRUCT(inputConnection)->preeditDrawCallback =
                    *callback;
                GET_XIC_STRUCT(inputConnection)->hasPreeditDrawCallback = True;
            }
        } else if (!strcmp(key, XNPreeditCaretCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback) {
                GET_XIC_STRUCT(inputConnection)->preeditCaretCallback =
                    *callback;
                GET_XIC_STRUCT(inputConnection)->hasPreeditCaretCallback = True;
            }
        } else if (!strcmp(key, XNForeground)) {
            unsigned long value = (unsigned long) (uintptr_t) attrs[i++];
            if (preedit)
                GET_XIC_STRUCT(inputConnection)->preeditForeground = value;
            else
                GET_XIC_STRUCT(inputConnection)->statusForeground = value;
        } else if (!strcmp(key, XNBackground)) {
            unsigned long value = (unsigned long) (uintptr_t) attrs[i++];
            if (preedit) {
                GET_XIC_STRUCT(inputConnection)->preeditBackground = value;
                GET_XIC_STRUCT(inputConnection)->hasPreeditBackground = True;
            } else {
                GET_XIC_STRUCT(inputConnection)->statusBackground = value;
            }
        } else if (!strcmp(key, XNFontSet)) {
            GET_XIC_STRUCT(inputConnection)->fontSet = attrs[i++];
        } else {
            LOG("parseCommonICAttributes failed for key %s\n", key);
            return False;
        }
    }
    return True;
}

static Bool parsePreEditAttributes(XIC inputConnection,
                                   XVaNestedList attributes)
{
    return parseCommonICAttributes(inputConnection, attributes, True);
}

static Bool parseStatusAttributes(XIC inputConnection, XVaNestedList attributes)
{
    return parseCommonICAttributes(inputConnection, attributes, False);
}

static Bool fillCommonICAttributes(XIC inputConnection,
                                   XVaNestedList returnArgs,
                                   Bool preedit)
{
    if (!returnArgs)
        return False;
    void **attrs = (void **) returnArgs;
    int i = 0;
    char *key;
    while ((key = attrs[i++])) {
        if (!strcmp(key, XNVaNestedList)) {
            if (!fillCommonICAttributes(inputConnection, attrs[i++], preedit))
                return False;
        } else if (!strcmp(key, XNArea)) {
            if (!GET_XIC_STRUCT(inputConnection)->inputRect) {
                XRectangle *rect = attrs[i++];
                rect->x = 0;
                rect->y = 0;
                rect->width = 0;
                rect->height = 0;
                continue;
            }
            XRectangle *rect = attrs[i++];
            rect->x = GET_XIC_STRUCT(inputConnection)->inputRect->x;
            rect->y = GET_XIC_STRUCT(inputConnection)->inputRect->y;
            rect->width = GET_XIC_STRUCT(inputConnection)->inputRect->w;
            rect->height = GET_XIC_STRUCT(inputConnection)->inputRect->h;
        } else if (!strcmp(key, XNAreaNeeded)) {
            XRectangle *rect = attrs[i++];
            rect->x = 0;
            rect->y = 0;
            rect->width = 0;
            rect->height = 0;
        } else if (!strcmp(key, XNSpotLocation)) {
            if (!GET_XIC_STRUCT(inputConnection)->inputRect) {
                XPoint *point = attrs[i++];
                point->x = 0;
                point->y = 0;
                continue;
            }
            XPoint *point = attrs[i++];
            point->x = GET_XIC_STRUCT(inputConnection)->inputRect->x;
            point->y = GET_XIC_STRUCT(inputConnection)->inputRect->y;
        } else if (!strcmp(key, XNFontSet)) {
            XFontSet *fontSet = attrs[i++];
            *fontSet = GET_XIC_STRUCT(inputConnection)->fontSet;
        } else if (!strcmp(key, XNForeground)) {
            unsigned long *value = attrs[i++];
            *value = preedit
                         ? GET_XIC_STRUCT(inputConnection)->preeditForeground
                         : GET_XIC_STRUCT(inputConnection)->statusForeground;
        } else if (!strcmp(key, XNBackground)) {
            unsigned long *value = attrs[i++];
            *value = preedit
                         ? GET_XIC_STRUCT(inputConnection)->preeditBackground
                         : GET_XIC_STRUCT(inputConnection)->statusBackground;
        } else if (!strcmp(key, XNColormap) || !strcmp(key, XNStdColormap) ||
                   !strcmp(key, XNBackgroundPixmap) ||
                   !strcmp(key, XNLineSpace) || !strcmp(key, XNCursor) ||
                   !strcmp(key, XNStatusStartCallback) ||
                   !strcmp(key, XNStatusDoneCallback) ||
                   !strcmp(key, XNStatusDrawCallback)) {
            consumeICAttributeValue(attrs, &i);
        } else if (!strcmp(key, XNPreeditStartCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback &&
                GET_XIC_STRUCT(inputConnection)->hasPreeditStartCallback)
                *callback =
                    GET_XIC_STRUCT(inputConnection)->preeditStartCallback;
        } else if (!strcmp(key, XNPreeditDoneCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback &&
                GET_XIC_STRUCT(inputConnection)->hasPreeditDoneCallback)
                *callback =
                    GET_XIC_STRUCT(inputConnection)->preeditDoneCallback;
        } else if (!strcmp(key, XNPreeditDrawCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback &&
                GET_XIC_STRUCT(inputConnection)->hasPreeditDrawCallback)
                *callback =
                    GET_XIC_STRUCT(inputConnection)->preeditDrawCallback;
        } else if (!strcmp(key, XNPreeditCaretCallback)) {
            XIMCallback *callback = attrs[i++];
            if (preedit && callback &&
                GET_XIC_STRUCT(inputConnection)->hasPreeditCaretCallback)
                *callback =
                    GET_XIC_STRUCT(inputConnection)->preeditCaretCallback;
        } else {
            LOG("fillCommonICAttributes failed for key %s\n", key);
            return False;
        }
    }
    return True;
}

static Bool fillPreEditAttributes(XIC inputConnection, XVaNestedList returnArgs)
{
    return fillCommonICAttributes(inputConnection, returnArgs, True);
}

static Bool fillStatusAttributes(XIC inputConnection, XVaNestedList returnArgs)
{
    return fillCommonICAttributes(inputConnection, returnArgs, False);
}

static char *setICListValues(XIC inputConnection,
                             XVaNestedList attributes,
                             Bool allowSetReadOnly)
{
    if (!attributes)
        return NULL;
    void **attrs = (void **) attributes;
    int i = 0;
    char *key;
    while ((key = attrs[i++])) {
        if (!strcmp(key, XNVaNestedList)) {
            char *failed =
                setICListValues(inputConnection, attrs[i++], allowSetReadOnly);
            if (failed)
                return failed;
        } else if (!strcmp(key, XNInputStyle)) {
            if (!allowSetReadOnly)
                return key;
            XIMStyle style = (XIMStyle) (uintptr_t) attrs[i++];
            if (!styleIsSupported(style))
                return key;
            GET_XIC_STRUCT(inputConnection)->style = style;
        } else if (!strcmp(key, XNClientWindow)) {
            Window clientWindow = (Window) attrs[i++];
            if (!IS_TYPE(clientWindow, WINDOW) ||
                clientWindow == SCREEN_WINDOW) {
                return key;
            }
            Window topLevel = clientWindow;
            while (GET_PARENT(topLevel) != SCREEN_WINDOW)
                topLevel = GET_PARENT(topLevel);
            if (IS_MAPPED_TOP_LEVEL_WINDOW(topLevel)) {
                SDL_Window *sdlWindow = GET_WINDOW_STRUCT(topLevel)->sdlWindow;
                SDL_RaiseWindow(sdlWindow);

                /* The input rect and host text input belong to the IC that owns
                 * focus; reconfiguring an unfocused IC must not retarget or
                 * stop the focused one's IME.
                 */
                if (focusedInputConnection == inputConnection)
                    askStartForIC(inputConnection, RESTART_ON_FOCUS);
            }
            GET_XIC_STRUCT(inputConnection)->client = clientWindow;
            if (GET_XIC_STRUCT(inputConnection)->focus == None)
                GET_XIC_STRUCT(inputConnection)->focus = clientWindow;
        } else if (!strcmp(key, XNFocusWindow)) {
            Window focusWindow = (Window) attrs[i++];
            if (!IS_TYPE(focusWindow, WINDOW) || focusWindow == SCREEN_WINDOW)
                return key;
            GET_XIC_STRUCT(inputConnection)->focus = focusWindow;
        } else if (!strcmp(key, XNPreeditAttributes)) {
            if (!parsePreEditAttributes(inputConnection, attrs[i++]))
                return key;
        } else if (!strcmp(key, XNStatusAttributes)) {
            if (!parseStatusAttributes(inputConnection, attrs[i++]))
                return key;
        } else if (!strcmp(key, XNFilterEvents)) {
            GET_XIC_STRUCT(inputConnection)->eventFilter =
                (unsigned long) (uintptr_t) attrs[i++];
        } else if (!strcmp(key, XNGeometryCallback) ||
                   !strcmp(key, XNDestroyCallback) ||
                   !strcmp(key, XNResourceName) ||
                   !strcmp(key, XNResourceClass)) {
            consumeICAttributeValue(attrs, &i);
        } else {
            return key;
        }
    }
    return NULL;
}

static char *setICValues(XIC inputConnection,
                         va_list arguments,
                         Bool allowSetReadOnly)
{
    char *key = NULL;
    while ((key = va_arg(arguments, char *))) {
        if (!strcmp(key, XNVaNestedList)) {
            char *failed = setICListValues(inputConnection,
                                           va_arg(arguments, XVaNestedList),
                                           allowSetReadOnly);
            if (failed)
                return failed;
        } else if (!strcmp(key, XNInputStyle)) {
            if (!allowSetReadOnly)
                break;
            GET_XIC_STRUCT(inputConnection)->style =
                va_arg(arguments, XIMStyle);
            if (!styleIsSupported(GET_XIC_STRUCT(inputConnection)->style))
                break;
        } else if (!strcmp(key, XNClientWindow)) {
            Window clientWindow = va_arg(arguments, Window);
            if (!IS_TYPE(clientWindow, WINDOW) ||
                clientWindow == SCREEN_WINDOW) {
                break;
            }
            Window topLevel = clientWindow;
            while (GET_PARENT(topLevel) != SCREEN_WINDOW)
                topLevel = GET_PARENT(topLevel);
            if (IS_MAPPED_TOP_LEVEL_WINDOW(topLevel)) {
                SDL_Window *sdlWindow = GET_WINDOW_STRUCT(topLevel)->sdlWindow;
                SDL_RaiseWindow(sdlWindow);

                /* Retarget SDL's IM window only for the IC that owns focus, so
                 * reconfiguring an unfocused IC does not move or stop the
                 * focused one's host text input. The restart keeps the host
                 * making text for the IC's window.
                 */
                if (focusedInputConnection == inputConnection)
                    askStartForIC(inputConnection, RESTART_ON_FOCUS);
            }
            GET_XIC_STRUCT(inputConnection)->client = clientWindow;
            if (GET_XIC_STRUCT(inputConnection)->focus == None)
                GET_XIC_STRUCT(inputConnection)->focus = clientWindow;
        } else if (!strcmp(key, XNFocusWindow)) {
            Window focusWindow = va_arg(arguments, Window);
            if (!IS_TYPE(focusWindow, WINDOW) || focusWindow == SCREEN_WINDOW)
                break;
            GET_XIC_STRUCT(inputConnection)->focus = focusWindow;
        } else if (!strcmp(key, XNPreeditAttributes)) {
            if (!parsePreEditAttributes(inputConnection,
                                        va_arg(arguments, XVaNestedList)))
                break;
        } else if (!strcmp(key, XNStatusAttributes)) {
            if (!parseStatusAttributes(inputConnection,
                                       va_arg(arguments, XVaNestedList)))
                break;
        } else if (!strcmp(key, XNFilterEvents)) {
            GET_XIC_STRUCT(inputConnection)->eventFilter =
                va_arg(arguments, unsigned long);
        } else if (!strcmp(key, XNGeometryCallback) ||
                   !strcmp(key, XNDestroyCallback) ||
                   !strcmp(key, XNResourceName) ||
                   !strcmp(key, XNResourceClass)) {
            (void) va_arg(arguments, void *);
        } else {
            break;
        }
    }
    return key;
}

XIC XCreateIC(XIM inputMethod, ...)
{
    if (!inputMethod || inputMethod->closing)
        return NULL;
    XIC inputConnection = malloc(sizeof(_XIC));
    if (!inputConnection) {
        handleOutOfMemory(0, inputMethod->display, 0, 0);
        return NULL;
    }
    *inputConnection = (_XIC) {
        .display = inputMethod->display,
        .im = inputMethod,
        .style = XIMUndefined,
        .eventFilter = KeyPressMask | KeyReleaseMask,
    };
    pthread_mutex_lock(&hostTextInputLock);
    GET_XIC_STRUCT(inputConnection)->next = inputMethod->contexts;
    inputMethod->contexts = inputConnection;
    pthread_mutex_unlock(&hostTextInputLock);
    va_list argumentList;
    va_start(argumentList, inputMethod);
    char *key;
    if ((key = setICValues(inputConnection, argumentList, True))) {
        LOG("setICValues failed in %s because of key %s!\n", __func__, key);
        va_end(argumentList);

        /* setICValues may have allocated inputRect before failing; XDestroyIC
         * tolerates a partially built IC and frees it.
         */
        XDestroyIC(inputConnection);
        return NULL;
    }
    va_end(argumentList);
    if (GET_XIC_STRUCT(inputConnection)->style == XIMUndefined) {
        XDestroyIC(inputConnection);
        return NULL;
    }
    if (!focusedInputConnection)
        XSetICFocus(inputConnection);
    return inputConnection;
}

char *XSetICValues(XIC inputConnection, ...)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XGetICValues.3.xhtml
    va_list argumentList;
    va_start(argumentList, inputConnection);
    char *res = setICValues(inputConnection, argumentList, False);
    va_end(argumentList);
    return res;
}

XVaNestedList XVaCreateNestedList(int dummy, ...)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XVaCreateNestedList.3.xhtml
    (void) dummy;
    va_list argumentList, argCount;
    size_t i = 0, nArgs = 0;
    void *item;
    va_start(argumentList, dummy);
    va_copy(argCount, argumentList);
    while (va_arg(argCount, void *))
        nArgs++;
    va_end(argCount);
    void **list = malloc(sizeof(void *) * (nArgs + 1));
    if (!list) {
        va_end(argumentList);
        return NULL;
    }
    while ((item = va_arg(argumentList, void *)))
        list[i++] = item;
    va_end(argumentList);
    list[i] = NULL;
    return list;
}

char *XGetICValues(XIC inputConnection, ...)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XGetICValues.3.xhtml
    va_list argumentList;
    va_start(argumentList, inputConnection);
    char *key = NULL;
    while ((key = va_arg(argumentList, char *))) {
        if (!strcmp(key, XNInputStyle)) {
            XIMStyle *styleReturn = va_arg(argumentList, XIMStyle *);
            *styleReturn = GET_XIC_STRUCT(inputConnection)->style;
        } else if (!strcmp(key, XNClientWindow)) {
            Window *clientReturn = va_arg(argumentList, Window *);
            *clientReturn = GET_XIC_STRUCT(inputConnection)->client;
        } else if (!strcmp(key, XNFocusWindow)) {
            Window *focusReturn = va_arg(argumentList, Window *);
            *focusReturn = GET_XIC_STRUCT(inputConnection)->focus;
        } else if (!strcmp(key, XNPreeditAttributes)) {
            if (!fillPreEditAttributes(inputConnection,
                                       va_arg(argumentList, XVaNestedList)))
                break;
        } else if (!strcmp(key, XNStatusAttributes)) {
            if (!fillStatusAttributes(inputConnection,
                                      va_arg(argumentList, XVaNestedList)))
                break;
        } else if (!strcmp(key, XNFilterEvents)) {
            unsigned long *filterEvents = va_arg(argumentList, unsigned long *);
            *filterEvents = GET_XIC_STRUCT(inputConnection)->eventFilter;
        } else if (!strcmp(key, XNGeometryCallback) ||
                   !strcmp(key, XNDestroyCallback) ||
                   !strcmp(key, XNResourceName) ||
                   !strcmp(key, XNResourceClass)) {
            (void) va_arg(argumentList, void *);
        } else {
            break;
        }
    }
    va_end(argumentList);
    return key;
}

static Bool methodIsOpen(XIC inputConnection)
{
    pthread_mutex_lock(&hostTextInputLock);
    XIM im = XIMOfIC(inputConnection);
    Bool open = im && !im->closing;
    pthread_mutex_unlock(&hostTextInputLock);
    return open;
}

void XSetICFocus(XIC inputConnection)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XSetICFocus.3. Nothing to
    // do beyond enabling SDL's host IME while this IC owns focus.
    if (!methodIsOpen(inputConnection) ||
        GET_XIC_STRUCT(inputConnection)->destroying)
        return;

    /* Switching focus directly from another IC (no XUnsetICFocus in between)
     * must tear down the old IC's on-screen preedit; clear it while it is still
     * the focused connection. That clear can fire the old IC's preedit
     * callbacks, one of which could XDestroyIC the IC being focused; publish it
     * as the pending target so XDestroyIC nulls it and we bail instead of
     * dereferencing freed memory.
     */
    XIC previous = focusedInputConnection;
    if (previous && previous != inputConnection) {
        noteDeparture(previous);
        pendingFocusTarget = inputConnection;
        inputMethodHandlePreedit("", 0);
        Bool targetAlive = pendingFocusTarget == inputConnection;
        pendingFocusTarget = NULL;
        if (!targetAlive)
            return;
        if (focusedInputConnection == previous)
            discardPreedit(GET_XIC_STRUCT(previous));
    }
    focusedInputConnection = inputConnection;
    askStartForIC(inputConnection, START_ON_FOCUS);
}

char *XGetIMValues(XIM inputMethod, ...)
{
    va_list argumentList;
    va_start(argumentList, inputMethod);
    char *key;
    while ((key = va_arg(argumentList, char *))) {
        if (!strcmp(key, XNQueryInputStyle)) {
            XIMStyles **styles = va_arg(argumentList, XIMStyles **);
            if (!styles)
                break;
            XIMStyles *copy = malloc(sizeof(*copy) + sizeof(SUPPORTED_STYLES));
            if (!copy)
                break;
            copy->count_styles = supportedStyles.count_styles;
            copy->supported_styles = (XIMStyle *) (copy + 1);
            memcpy(copy->supported_styles, SUPPORTED_STYLES,
                   sizeof(SUPPORTED_STYLES));
            *styles = copy;
        } else {
            break;
        }
    }
    va_end(argumentList);
    return key;
}

char *XSetIMValues(XIM inputMethod, ...)
{
    // https://www.x.org/archive/X11R7.6/doc/man/man3/XSetIMValues.3.xhtml
    WARN_UNIMPLEMENTED;
    return NULL;
}

void XFreeFontSet(Display *display, XFontSet font_set)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XCreateFontSet.3.xhtml
    if (!font_set)
        return;
    CompatFontSet *set = GET_FONT_SET(font_set);
    if (set->font)
        XFreeFont(display ? display : set->display, set->font);
    free(set->baseName);
    free(set->locale);
    free(set);
}

void XFreeStringList(char **list)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XFreeStringList.3.xhtml
    if (!list)
        return;
    for (char **item = list; *item; item++)
        free(*item);
    free(list);
}

static char *firstFontSetPattern(_Xconst char *base_font_name_list)
{
    if (!base_font_name_list || !*base_font_name_list)
        return strdup("fixed");
    const char *start = base_font_name_list;
    while (*start == ' ' || *start == '\t')
        start++;
    const char *end = start;
    while (*end && *end != ',')
        end++;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
        end--;
    if (end == start)
        return strdup("fixed");
    size_t len = (size_t) (end - start);
    char *pattern = malloc(len + 1);
    if (!pattern)
        return NULL;
    memcpy(pattern, start, len);
    pattern[len] = '\0';
    return pattern;
}

static char *nativeLikeFontSetAlias(const char *pattern)
{
    if (!pattern)
        return NULL;
    if (strstr(pattern, "*medium*") || strstr(pattern, "*medium-r*")) {
        if (strstr(pattern, "--14"))
            return strdup("7x14");
        if (strstr(pattern, "--18"))
            return strdup("9x18");
        if (strstr(pattern, "--24"))
            return strdup("12x24");
    }
    if (pattern[0] == '*' && strstr(pattern, "-times-"))
        return strdup("fixed");
    return NULL;
}

XFontSet XCreateFontSet(Display *display,
                        _Xconst char *base_font_name_list,
                        char ***missing_charset_list_return,
                        int *missing_charset_count_return,
                        char **def_string_return)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/XCreateFontSet.3.xhtml
    if (missing_charset_list_return)
        *missing_charset_list_return = NULL;
    if (missing_charset_count_return)
        *missing_charset_count_return = 0;
    if (def_string_return)
        *def_string_return = "";

    LOG("XCreateFontSet request: '%s'\n",
        base_font_name_list ? base_font_name_list : "(null)");
    char *pattern = firstFontSetPattern(base_font_name_list);
    if (!pattern)
        return NULL;

    /* Try the alias first when one exists; if it fails (or there is no alias)
     * try the original caller-supplied pattern before falling back to "fixed".
     * Otherwise an alias miss silently downgrades a loadable user pattern to
     * the default font.
     */
    char *loadName = nativeLikeFontSetAlias(pattern);
    XFontStruct *font = NULL;
    if (loadName)
        font = XLoadQueryFont(display, loadName);
    if (!font)
        font = XLoadQueryFont(display, pattern);
    free(loadName);
    if (!font && strcmp(pattern, "fixed") != 0)
        font = XLoadQueryFont(display, "fixed");
    if (!font) {
        free(pattern);
        return NULL;
    }

    CompatFontSet *set = calloc(1, sizeof(*set));
    if (!set) {
        XFreeFont(display, font);
        free(pattern);
        return NULL;
    }
    set->display = display;
    set->font = font;
    set->fontStructList[0] = font;
    set->fontNameList[0] = pattern;
    set->baseName = pattern;
    const char *locale = setlocale(LC_CTYPE, NULL);
    set->locale = strdup(locale ? locale : "C");

    /* XLocaleOfFontSet hands this straight back to the client, which is within
     * its rights to strcmp it, so a failed copy is a failed font set rather
     * than a set that returns NULL from an accessor Xlib documents as a string.
     */
    if (!set->locale) {
        free(set);
        XFreeFont(display, font);
        free(pattern);
        return NULL;
    }
    set->extents.max_ink_extent.x = 0;
    set->extents.max_ink_extent.y = (short) -font->ascent;
    set->extents.max_ink_extent.width = font->max_bounds.width;
    set->extents.max_ink_extent.height =
        (unsigned short) (font->ascent + font->descent);
    set->extents.max_logical_extent = set->extents.max_ink_extent;
    return (XFontSet) set;
}

int Xutf8LookupString(XIC inputConnection,
                      XKeyPressedEvent *event,
                      char *buffer_return,
                      int bytes_buffer,
                      KeySym *keysym_return,
                      Status *status_return)
{
    // http://www.x.org/archive/X11R7.6/doc/man/man3/Xutf8LookupString.3.xhtml
    if (!event) {
        if (status_return)
            *status_return = XLookupNone;
        return 0;
    }
    if (event->keycode == 0) {
        /* convertEvent stamped the commit id into subwindow; look up that exact
         * commit so out-of-order delivery cannot fetch the wrong one.
         */
        unsigned long commitId = (unsigned long) event->subwindow;
        char *pendingText =
            inputMethodCopyPendingTextForIC(commitId, inputConnection);
        if (!pendingText) {
            if (status_return)
                *status_return = XLookupNone;
            return 0;
        }
        LOG("InputMethod Event! text = '%s'.\n", pendingText);

        /* Xutf8LookupString returns a byte count and an unterminated string, so
         * the NUL is excluded from the length, the buffer check, and the copy.
         * size_t throughout: narrowing strlen to int first would let a >INT_MAX
         * commit wrap negative, slip past the bounds check, and turn the copy
         * into a huge memcpy.
         */
        size_t textLen = strlen(pendingText);
        if (!buffer_return || bytes_buffer < 0 ||
            textLen > (size_t) bytes_buffer) {
            if (status_return)
                *status_return = XBufferOverflow;
            free(pendingText);
            return textLen > (size_t) INT_MAX ? INT_MAX : (int) textLen;
        }

        /* A single ASCII byte maps to a keysym (XLookupBoth); a multi-byte or
         * multi-character commit is text only, so report XLookupChars with no
         * keysym rather than deriving one from a UTF-8 continuation byte.
         */
        if (textLen == 1) {
            if (status_return)
                *status_return = XLookupBoth;
            if (keysym_return)
                *keysym_return = getKeySymForChar(pendingText[0]);
        } else {
            if (status_return)
                *status_return = XLookupChars;
            if (keysym_return)
                *keysym_return = NoSymbol;
        }
        memcpy(buffer_return, pendingText, textLen);
        free(pendingText);
        inputMethodConsumePendingText(commitId);
        return (int) textLen;
    }

    LOG("Normal Event, Keycode = %d, '%c'\n", event->keycode, event->keycode);
    unsigned int consumedModifiers = 0;
    KeySym keysym = NoSymbol;
    XkbLookupKeySym(event->display, event->keycode, event->state,
                    &consumedModifiers, &keysym);
    int needed = appendKeysymUtf8(keysym, buffer_return, bytes_buffer);
    if (keysym_return)
        *keysym_return = keysym;
    if (needed > 0 && (!buffer_return || needed > bytes_buffer)) {
        /* Encodable keysym but there is nowhere to put it (no buffer or it is
         * too small): report the required size instead of claiming a write that
         * did not happen.
         */
        if (status_return)
            *status_return = XBufferOverflow;
        return needed;
    }
    if (status_return) {
        if (keysym == NoSymbol && needed == 0)
            *status_return = XLookupNone;
        else if (needed == 0)
            *status_return = XLookupKeySym;
        else
            *status_return = XLookupBoth;
    }
    return needed;
}

Bool XRegisterIMInstantiateCallback(Display *display,
                                    struct _XrmHashBucketRec *rdb,
                                    char *resName,
                                    char *resClass,
                                    XIDProc callback,
                                    XPointer callbackData)
{
    // https://linux.die.net/man/3/xregisteriminstantiatecallback
    WARN_UNIMPLEMENTED;
    return False;
}
Bool XUnregisterIMInstantiateCallback(Display *display,
                                      struct _XrmHashBucketRec *rdb,
                                      char *resName,
                                      char *resClass,
                                      XIDProc callback,
                                      XPointer callbackData)
{
    // https://linux.die.net/man/3/xunregisteriminstantiatecallback
    WARN_UNIMPLEMENTED;
    return False;
}
