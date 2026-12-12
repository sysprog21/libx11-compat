#include "errors.h"
#include "sdl-compat.h"
#include <stdio.h>
#include <stdlib.h>
#include "display.h"

typedef int (*errorHandlerFunction)(Display *, XErrorEvent *);
static errorHandlerFunction error_handler = defaultErrorHandler;

/* Repeat-collapse state for defaultErrorHandler: an unbroken run of the
 * identical (code, request) prints once and then a tally when the run ends. The
 * run can still be open when the process exits (the client keeps reissuing the
 * bad request right up to shutdown), so an atexit hook flushes the final tally
 * instead of silently dropping it. A multi-threaded client (XInitThreads) can
 * deliver protocol errors from several threads at once, so these counters and
 * the one-shot atexit registration are guarded by the same side-table lock the
 * request tracking uses (see acquireLastRequestLock).
 */
static unsigned char errRepeatLastCode;
static unsigned char errRepeatLastRequest;
static unsigned long errRepeatCount;

/* Caller must hold the side-table lock. Snapshot and clear the current repeat
 * run, returning its length so the caller can print the tally after releasing
 * the lock. The fprintf must stay out of the locked region, or a slow stderr
 * sink would stall all request bookkeeping and error handling.
 */
static unsigned long takeRepeatedErrorTallyLocked(void)
{
    unsigned long count = errRepeatCount;
    errRepeatCount = 0;
    return count;
}

/* Print the collapsed-repeat tally for a run of count identical errors. Call
 * only after releasing the side-table lock.
 */
static void printRepeatedErrorTally(unsigned long count)
{
    if (count > 1)
        fprintf(stderr, "  (previous error repeated %lu more times)\n",
                count - 1);
}

/* Per-Display last request code tracking. The upstream _XDisplay struct has no
 * request_code slot, so a side table keyed by Display* lets independent Display
 * connections record their last request without clobbering each other.
 *
 * The list is guarded by lastRequestLock so concurrent threads sharing a
 * Display (a multi-threaded client that called XInitThreads) can safely record,
 * look up, and drop entries without racing on the linked-list links or on the
 * inserted entry's code field. The lock is lazily allocated on first use; if
 * SDL_CreateMutex fails the request-list helpers run unsynchronized rather than
 * crash. Lock and unlock are no-ops on NULL.
 *
 * Typical clients open one Display; a linked list is plenty. The fallback for
 * an unknown Display returns X_NoOperation, matching the previous behavior when
 * error_code lookup runs against a Display that has not yet recorded any
 * request.
 */
typedef struct LastRequestEntry {
    Display *display;
    unsigned char code;
    struct LastRequestEntry *next;
} LastRequestEntry;

static LastRequestEntry *lastRequestList = NULL;
static SDL_mutex *lastRequestLock = NULL;

/* Return a stable mutex pointer for the side table. The pointer is published
 * exactly once via atomic CAS so concurrent first-callers don't create and leak
 * duplicate mutexes (the prior naive single-check assignment could split
 * callers across different mutexes). The returned pointer must be used for both
 * lock and unlock; re-reading the global between Lock and Unlock would risk
 * unlocking a different mutex if a publication happened in between.
 */
static SDL_mutex *acquireLastRequestLock(void)
{
    SDL_mutex *cur = __atomic_load_n(&lastRequestLock, __ATOMIC_ACQUIRE);
    if (cur)
        return cur;
    SDL_mutex *fresh = SDL_CreateMutex();
    if (!fresh) {
        fprintf(stderr,
                "libx11-compat: SDL_CreateMutex failed; error.c side "
                "table will run unsynchronized: %s\n",
                SDL_GetError());
        return NULL;
    }
    SDL_mutex *expected = NULL;
    if (__atomic_compare_exchange_n(&lastRequestLock, &expected, fresh, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    /* Lost the publish race; free the local mutex and use the winner. */
    SDL_DestroyMutex(fresh);
    return expected;
}

static void lockSide(SDL_mutex *lk)
{
    if (lk)
        SDL_LockMutex(lk);
}

static void unlockSide(SDL_mutex *lk)
{
    if (lk)
        SDL_UnlockMutex(lk);
}

/* atexit hook: flush any still-open repeat run under the lock. Every holder of
 * this lock releases it before any fprintf or exit and none call exit while
 * holding it, so acquiring it here cannot self-deadlock or block on a stuck
 * holder; taking it keeps the errRepeatCount read/reset free of a data race
 * with a concurrent error still arriving at shutdown.
 */
static void flushRepeatedErrorTallyAtExit(void)
{
    SDL_mutex *lk = acquireLastRequestLock();
    lockSide(lk);
    unsigned long count = takeRepeatedErrorTallyLocked();
    unlockSide(lk);
    printRepeatedErrorTally(count);
}

static LastRequestEntry *findLastRequestEntryLocked(Display *display)
{
    for (LastRequestEntry *e = lastRequestList; e; e = e->next) {
        if (e->display == display)
            return e;
    }
    return NULL;
}

void setLastRequestCode(Display *display, unsigned char requestCode)
{
    SDL_mutex *lk = acquireLastRequestLock();
    lockSide(lk);
    LastRequestEntry *entry = findLastRequestEntryLocked(display);
    if (!entry) {
        entry = malloc(sizeof(*entry));
        if (!entry) {
            unlockSide(lk);
            return;
        }
        entry->display = display;
        entry->next = lastRequestList;
        lastRequestList = entry;
    }
    entry->code = requestCode;
    unlockSide(lk);
}

unsigned char getLastRequestCode(Display *display)
{
    SDL_mutex *lk = acquireLastRequestLock();
    lockSide(lk);
    LastRequestEntry *entry = findLastRequestEntryLocked(display);

    /* Read the byte under the lock. Returning the pointer would let another
     * thread (releaseLastRequestCode) free the node between the unlock and the
     * caller's deref.
     */
    unsigned char code = entry ? entry->code : (unsigned char) X_NoOperation;
    unlockSide(lk);
    return code;
}

/* Drop a Display's per-Display state on XCloseDisplay so the side table doesn't
 * leak across long-running test harnesses.
 */
void releaseLastRequestCode(Display *display)
{
    SDL_mutex *lk = acquireLastRequestLock();
    lockSide(lk);
    LastRequestEntry **link = &lastRequestList;
    while (*link) {
        LastRequestEntry *e = *link;
        if (e->display == display) {
            *link = e->next;
            free(e);
            unlockSide(lk);
            return;
        }
        link = &e->next;
    }
    unlockSide(lk);
}

/* Called from XCloseDisplay's "last display closing" branch BEFORE SDL_Quit so
 * the destroy reaches a still-valid SDL subsystem. The function is idempotent
 * and safe when no entries remain.
 */
void freeLastRequestStorage(void)
{
    SDL_mutex *lk =
        __atomic_exchange_n(&lastRequestLock, NULL, __ATOMIC_ACQ_REL);
    if (lk) {
        SDL_LockMutex(lk);
        LastRequestEntry *e = lastRequestList;
        lastRequestList = NULL;
        while (e) {
            LastRequestEntry *next = e->next;
            free(e);
            e = next;
        }
        SDL_UnlockMutex(lk);
        SDL_DestroyMutex(lk);
    } else {
        /* Lock never created (SDL_CreateMutex failed); still drain the list. */
        LastRequestEntry *e = lastRequestList;
        lastRequestList = NULL;
        while (e) {
            LastRequestEntry *next = e->next;
            free(e);
            e = next;
        }
    }
}

errorHandlerFunction XSetErrorHandler(errorHandlerFunction handler)
{
    errorHandlerFunction prev_error_handler = error_handler;
    if (!handler)
        handler = defaultErrorHandler;
    error_handler = handler;
    return prev_error_handler;
}

int _XDefaultError(Display *display, XErrorEvent *event)
{
    return defaultErrorHandler(display, event);
}

/* Shared per-code error table. `format` is the request-specific printf format
 * used by defaultErrorHandler (NULL when the handler has none and falls back to
 * its generic line); `text` is the request-independent description that
 * XGetErrorText reports via errorCodeText().
 */
static const struct errorMessage {
    unsigned char code;
    const char *format;
    const char *text;
} errorMessages[] = {
    {BadRequest, NULL,
     "BadRequest (invalid request code or no such operation)"},
    {BadValue,
     "Parameter mismatch: An int parameter was out of range for "
     "request %d!\n",
     "BadValue (integer parameter out of range for operation)"},
    {BadWindow,
     "Parameter mismatch: A parameter was not a Window for request %d!\n",
     "BadWindow (invalid Window parameter)"},
    {BadPixmap,
     "Parameter mismatch: A parameter was not a Pixmap for request %d!\n",
     "BadPixmap (invalid Pixmap parameter)"},
    {BadAtom, "Parameter invalid: Got an invalid Atom for request %d!\n",
     "BadAtom (invalid Atom parameter)"},
    {BadCursor,
     "Parameter mismatch: A parameter was not a Cursor for request %d!\n",
     "BadCursor (invalid Cursor parameter)"},
    {BadFont,
     "Parameter mismatch: A parameter was not a Font for request %d!\n",
     "BadFont (invalid Font parameter)"},
    {BadMatch,
     "Parameter mismatch: A parameter was not valid for request %d!\n",
     "BadMatch (parameter mismatch)"},
    {BadDrawable,
     "Parameter mismatch: A parameter was not a Drawable for "
     "request %d!\n",
     "BadDrawable (invalid Pixmap or Window parameter)"},
    {BadAccess, NULL, "BadAccess (attempt to access private resource denied)"},
    {BadAlloc,
     "Out of memory: Failed to allocate memory while processing "
     "request : %d\n",
     "BadAlloc (insufficient resources for operation)"},
    {BadColor,
     "Parameter invalid: A parameter did not name a defined "
     "color for request %d!\n",
     "BadColor (invalid Colormap parameter)"},
    {BadGC, "Parameter mismatch: A parameter was not a GC for request %d!\n",
     "BadGC (invalid GC parameter)"},
    {BadIDChoice, NULL,
     "BadIDChoice (invalid resource ID chosen for this connection)"},
    {BadName, "Parameter invalid: Got an unknown name for request %d!\n",
     "BadName (named color or font does not exist)"},
    {BadLength, NULL, "BadLength (request length incorrect)"},
    {BadImplementation, NULL, "BadImplementation (server is defective)"},
};

static const struct errorMessage *findErrorMessage(int code)
{
    for (size_t i = 0; i < sizeof(errorMessages) / sizeof(errorMessages[0]);
         i++) {
        if (errorMessages[i].code == code)
            return &errorMessages[i];
    }
    return NULL;
}

const char *errorCodeText(int code)
{
    const struct errorMessage *message = findErrorMessage(code);
    return message ? message->text : NULL;
}

int defaultErrorHandler(Display *display, XErrorEvent *event)
{
    (void) display;
    const struct errorMessage *message = findErrorMessage(event->error_code);
    const char *format = message ? message->format : NULL;

    /* Now that the handler returns instead of exiting, a client that reissues
     * the same bad request every frame (a Tk redraw hitting one over-strict
     * check, say) would flood stderr forever. Collapse an unbroken run of the
     * identical (code, request) into one line plus a final tally, so a genuine
     * new error still prints immediately.
     */
    static Bool tallyFlushRegistered;
    SDL_mutex *tallyLock = acquireLastRequestLock();
    lockSide(tallyLock);
    if (!tallyFlushRegistered) {
        tallyFlushRegistered = True;
        atexit(flushRepeatedErrorTallyAtExit);
    }
    Bool sameAsLast = errRepeatCount > 0 &&
                      errRepeatLastCode == event->error_code &&
                      errRepeatLastRequest == event->request_code;
    if (sameAsLast) {
        errRepeatCount++;
        unlockSide(tallyLock);
        return 0;
    }
    unsigned long pendingTally = takeRepeatedErrorTallyLocked();
    errRepeatLastCode = event->error_code;
    errRepeatLastRequest = event->request_code;
    errRepeatCount = 1;
    unlockSide(tallyLock);
    printRepeatedErrorTally(pendingTally);
    if (format) {
        fprintf(stderr, format, event->request_code);
    } else {
        fprintf(stderr, "An unknown error occurred for request %d: %u\n",
                event->request_code, event->error_code);
    }

    fflush(stdout);
    fflush(stderr);

    /* Deliberate divergence from Xlib. Real Xlib's default handler is fatal for
     * a decodable core error (_XDefaultError prints, then exit(1)). The compat
     * layer instead prints and returns, because on this in-process layer a
     * single non-fatal BadValue (an over-strict XCopyArea during a Tk
     * file-dialog scroll, say) was killing the whole app, and toolkits (Tk,
     * Motif) are written assuming a benign protocol error is survivable. Every
     * in-tree handleError caller returns an error code right after the call, so
     * control flow stays well defined once this no longer exits. Set
     * LIBX11_COMPAT_FATAL_ERRORS to restore the fatal behavior when debugging,
     * so a masked error that leaves a client in a state it assumed unreachable
     * is not hidden. Resolve the env flag once, race-free for XInitThreads
     * clients: two threads hitting an error concurrently would otherwise race
     * the lazy init. The value is idempotent, so an atomic load/store (no lock)
     * is enough; -1 marks unresolved.
     */
    static int fatalErrors = -1;
    int fatal = __atomic_load_n(&fatalErrors, __ATOMIC_ACQUIRE);
    if (fatal < 0) {
        fatal = getenv("LIBX11_COMPAT_FATAL_ERRORS") != NULL;
        __atomic_store_n(&fatalErrors, fatal, __ATOMIC_RELEASE);
    }
    if (fatal)
        exit(1);
    return 0;
}

inline void handleOutOfMemory(int type,
                              Display *display,
                              unsigned long serial,
                              unsigned char minor_code)
{
    handleError(type, display, None, serial, BadAlloc, minor_code);
}
void handleError(int type,
                 Display *display,
                 XID resourceId,
                 unsigned long serial,
                 unsigned char error_code,
                 unsigned char minor_code)
{
    XErrorEvent event;
    event.type = type;
    event.display = display;
    event.resourceid = resourceId;
    event.serial = serial;
    event.error_code = error_code;
    event.request_code = getLastRequestCode(display);
    event.minor_code = minor_code;
    error_handler(display, &event);
}

unsigned char resourceTypeToErrorCode(XResourceType resourceType)
{
    switch (resourceType) {
    case WINDOW:
        return BadWindow;
    case DRAWABLE:
        return BadDrawable;
    case PIXMAP:
        return BadPixmap;
    case GRAPHICS_CONTEXT:
        return BadGC;
    case FONT:
        return BadFont;
    case CURSOR:
        return BadCursor;
    case COLORMAP:
        return BadColor;
    default:
        return BadMatch;
    }
}
