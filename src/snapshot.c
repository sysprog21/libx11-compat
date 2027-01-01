/*
 * In-process window snapshot for the smoke-test pipeline.
 *
 * Why this exists: macOS screencapture deactivates the frontmost NSApp briefly
 * while it grabs pixels, which stalls SDL's Cocoa event pump just long enough
 * that synthetic mouse/wheel events queued by the in-process replay engine
 * never get drained. The result is screenshots that always show the pre-replay
 * state (verified empirically -- 8 wheel events pushed, 8 filtered through, 0
 * delivered to the X client). Capturing inside the target process, directly
 * from the SDL window surface, side-steps the entire NSApplication life-cycle.
 *
 * Threading: the replay parser runs on a detached pthread, but SDL's
 * SDL_GetWindowSurface requires the thread that owns the renderer (in
 * libx11-compat that is the X-client thread that called XOpenDisplay first).
 * snapshotRequestAndWait() solves this by pushing an SDL_USEREVENT with code
 * SNAPSHOT_EVENT_CODE; the main thread's convertEvent path detects that code
 * and calls snapshotHandleEvent(), which performs the surface read on the
 * correct thread and signals the waiter.
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdl-compat.h"

#include "drawing.h"
#include "events.h"
#include "replay-target.h"
#include "snapshot.h"
#include "window.h"
#include "window-internal.h"
#include "util.h"

/* Single-snapshot serialization. Two replay scripts cannot run in the same
 * process, and the replay parser issues snapshots sequentially, so a single
 * mutex + condvar suffices.
 */
static pthread_mutex_t snapshotMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t snapshotCond = PTHREAD_COND_INITIALIZER;
static int snapshotResult = 0;
static int snapshotDone = 0;

/* SDL requires user-event types to be registered via SDL_RegisterEvents to be
 * eligible for SDL_PushEvent + queue processing. Without registration the event
 * survives the push but never appears at the other end of the queue (verified
 * empirically: raw SDL_USEREVENT pushes silently dropped before convertEvent
 * saw them). Register lazily on first request so snapshot delivery shares the
 * per-process event-type registry with enqueueEvent's INTERNAL_EVENT_CODE pump.
 *
 * SDL_atomic-backed so snapshotOwnsEventType can read it from the SDL filter
 * dispatch path without holding snapshotMutex. Plain int reads raced the writer
 * that sets it under the mutex on first use; SDL atomics give an
 * acquire/release barrier matching the fix already applied to state-snapshot.
 */
static SDL_atomic_t snapshotEventType = {(int) (Uint32) -1};

/* Generation counter for in-flight requests. Each call to a request function
 * increments it inside snapshotMutex; the value is packed into the envelope on
 * the SDL_USEREVENT and re-checked inside the handler. A request that times out
 * leaves its event stranded in the queue; when the main thread eventually
 * drains it, the generation mismatch makes the handler skip signaling so it
 * does not satisfy a fresh waiter with the stale result.
 */
static uint64_t snapshotGeneration = 0;

/* Envelope passed via SDL_USEREVENT.user.data1. Carries the generation plus the
 * per-code payload (path for snapshot, dimensions for resize, coords for
 * focus-at). Heap-allocated in the request function and freed in the handler,
 * including the stale-event path so timed-out requests do not leak.
 */
typedef struct SnapshotEnvelope {
    uint64_t generation;
    int intA;
    int intB;
    char *path;
} SnapshotEnvelope;

Bool snapshotOwnsEventType(Uint32 eventType)
{
    Uint32 registered = (Uint32) SDL_AtomicGet(&snapshotEventType);
    return registered != (Uint32) -1 && eventType == registered;
}

/* Lazy-register the shared SDL user-event type, arm the done/result pair, and
 * advance the generation counter for a fresh round-trip. Performed under
 * snapshotMutex so two concurrent first-callers cannot each grab their own type
 * id or skew the generation.
 *
 * Returns the registered SDL event type plus the generation via the out params
 * on success; the function result is False when SDL_RegisterEvents failed and
 * the caller should bail with -2. The tag string is used only for the failure
 * LOG so each call site keeps its own diagnostic prefix.
 */
static Bool prepareSnapshotRoundTrip(const char *tag,
                                     Uint32 *eventTypeOut,
                                     uint64_t *generationOut)
{
    pthread_mutex_lock(&snapshotMutex);
    Uint32 registered = (Uint32) SDL_AtomicGet(&snapshotEventType);
    if (registered == (Uint32) -1) {
        Uint32 newType = SDL_RegisterEvents(1);
        if (newType == (Uint32) -1) {
            pthread_mutex_unlock(&snapshotMutex);
            LOG("%s: SDL_RegisterEvents failed: %s\n", tag, SDL_GetError());
            return False;
        }
        SDL_AtomicSet(&snapshotEventType, (int) newType);
        registered = newType;
    }
    snapshotDone = 0;
    snapshotResult = 0;
    snapshotGeneration++;
    *eventTypeOut = registered;
    *generationOut = snapshotGeneration;
    pthread_mutex_unlock(&snapshotMutex);
    return True;
}

/* Roll back the generation when SDL_PushEvent fails so a subsequent request
 * does not skip past the stale-event window.
 */
static void rollbackSnapshotGeneration(uint64_t generation)
{
    pthread_mutex_lock(&snapshotMutex);
    if (snapshotGeneration == generation)
        snapshotGeneration--;
    pthread_mutex_unlock(&snapshotMutex);
}

/* Test the incoming envelope's generation against the current counter under
 * snapshotMutex.
 *
 * Returns True when the event is stale and the handler should free the envelope
 * and skip signaling. The handler still owns the envelope in both branches.
 */
static Bool snapshotEventIsStale(uint64_t eventGeneration)
{
    pthread_mutex_lock(&snapshotMutex);
    Bool stale = eventGeneration != snapshotGeneration;
    pthread_mutex_unlock(&snapshotMutex);
    return stale;
}

/* Store the main-thread handler's result and wake the worker waiting in
 * waitSnapshotResult. Identical tail across all three handlers; the original
 * gotos remain for clarity at the call sites. The generation is rechecked
 * inside the mutex so a fresh request that bumped the counter while the handler
 * was executing has the stale result quietly dropped.
 */
static void signalSnapshotResult(uint64_t eventGeneration, int rc)
{
    pthread_mutex_lock(&snapshotMutex);
    if (eventGeneration == snapshotGeneration) {
        snapshotResult = rc;
        snapshotDone = 1;
        pthread_cond_signal(&snapshotCond);
    }
    pthread_mutex_unlock(&snapshotMutex);
}

/* Block up to 120s for the main thread to finish the round-trip. 120s covers
 * Motif/Xt reflow bursts (resize, freshly mapped XmMainWindow, focus-driven
 * traversal) and SDL dummy-driver software-render flushes without masking a
 * genuinely stuck main thread. waitRcOut, if non-NULL, receives the underlying
 * pthread_cond_timedwait return so callers can distinguish timeout from
 * spurious wake in their diagnostic LOG.
 */
static int waitSnapshotResult(int *waitRcOut)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 120;
    pthread_mutex_lock(&snapshotMutex);
    int waitRc = 0;
    while (!snapshotDone && waitRc == 0)
        waitRc =
            pthread_cond_timedwait(&snapshotCond, &snapshotMutex, &deadline);
    int rc = snapshotDone ? snapshotResult : -4;
    pthread_mutex_unlock(&snapshotMutex);
    if (waitRcOut)
        *waitRcOut = waitRc;
    return rc;
}

/* In-process snapshots read a single SDL window surface (the replay target). Qt
 * popup menus and other override-redirect shells live in their own borderless
 * SDL windows, so they are absent from that read even though they render
 * correctly. Composite every mapped override-redirect top-level onto a copy of
 * the target surface, in stacking order, so the snapshot matches what a
 * whole-screen capture (the system side's import) would see.
 *
 * Returns a newly allocated surface the caller must free, or NULL when no popup
 * is present, in which case the caller saves the target surface unchanged.
 * Upper bound on override-redirect popups folded into one snapshot. Menus,
 * submenus, and dialog shells rarely stack more than a handful deep; the parked
 * off-screen menu shells Motif keeps around also count but blit-clip away.
 */
#define UI_SNAPSHOT_MAX_POPUPS 64

static SDL_Surface *composeOverlayPopups(SDL_Surface *target, Window targetWin)
{
    if (SCREEN_WINDOW == None || targetWin == None)
        return NULL;
    WindowStruct *targetStruct = GET_WINDOW_STRUCT(targetWin);

    /* Source the popup list from the realized-window registry, not
     * SCREEN_WINDOW's children array: a freshly posted Motif menu shell is
     * realized and mapped (with a valid SDL window) before it is threaded into
     * the root's children array, so a children-only scan misses exactly the
     * menu a snapshot is trying to capture. The collector returns newest-first;
     * blit oldest-first (reverse) so a later submenu lands on top of its
     * parent. Order tracks realize order, not post-realize
     * XRaiseWindow/XRestackWindows, which is correct for the menu/submenu case
     * (a submenu is realized after its parent) and only approximate for
     * already-realized popups that are later restacked among themselves - not a
     * case the snapshot smokes hit.
     */
    Window popups[UI_SNAPSHOT_MAX_POPUPS];
    size_t popupCount =
        collectMappedOverrideRedirectWindows(popups, UI_SNAPSHOT_MAX_POPUPS);
    SDL_Surface *composed = NULL;
    for (size_t i = popupCount; i-- > 0;) {
        Window child = popups[i];
        if (child == targetWin || !IS_TYPE(child, WINDOW))
            continue;
        WindowStruct *childStruct = GET_WINDOW_STRUCT(child);
        if (!childStruct)
            continue;

        /* Read the popup pixels back through its renderer, not
         * SDL_GetWindowSurface: libx11-compat draws every window through an
         * SDL_Renderer with a per-window backing texture, so the window surface
         * is absent (the target capture takes the same renderer-readback path).
         * getWindowRenderer leaves the shared renderer targeting this window's
         * texture, so getRenderSurfaceRect reads exactly the popup's content.
         */
        SDL_Renderer *childRenderer = getWindowRenderer(child);
        if (!childRenderer)
            continue;
        SDL_Rect childRect = {
            .x = 0,
            .y = 0,
            .w = (int) childStruct->w,
            .h = (int) childStruct->h,
        };
        SDL_Surface *childSurface =
            getRenderSurfaceRect(childRenderer, &childRect);
        if (!childSurface)
            continue;
        if (!composed) {
            /* SDL_DuplicateSurface is absent from the older SDL2 on the
             * differential runners, so build the copy the way drawing.c does: a
             * matching-format surface plus a base blit. The blit return is not
             * checked on purpose: SDL2 returns 0 on success while SDL3 returns
             * true (non-zero), so a != 0 test would misread every SDL3 success
             * as failure and drop the whole overlay.
             */
            composed = SDL_CreateRGBSurfaceWithFormat(
                0, target->w, target->h, 32, XC_SURFACE_FMT_ENUM(target));
            if (!composed) {
                SDL_FreeSurface(childSurface);
                return NULL;
            }
            SDL_BlitSurface(target, NULL, composed, NULL);
        }

        /* Relative popup origin in the composed target's space, in int64_t so
         * two extreme opposite-sign coordinates cannot overflow the subtraction
         * (UB) before the range checks below; the SDL_Rect fields are int, so
         * narrow only once the popup is known to intersect. This uses a 1:1
         * X-logical to backing-pixel mapping, correct on the Xvfb / scale-1.0
         * CI path; a HiDPI host would need the target's surface-to-logical
         * scale folded into the offset, which the snapshot path does not yet
         * model.
         */
        int64_t relX = (int64_t) childStruct->x - targetStruct->x;
        int64_t relY = (int64_t) childStruct->y - targetStruct->y;
        int64_t right = relX + childSurface->w;
        int64_t bottom = relY + childSurface->h;

        /* Reject popups that share no pixels with the composed target instead
         * of letting a fully-left/top popup silently blit-clip to nothing while
         * a fully-right/bottom one drives an expansion. A popup is visible only
         * if it overlaps [0, composed->w) x [0, composed->h).
         */
        if (right <= 0 || bottom <= 0 || relX >= composed->w ||
            relY >= composed->h) {
            SDL_FreeSurface(childSurface);
            continue;
        }
        SDL_Rect dst = {
            .x = (int) relX,
            .y = (int) relY,
            .w = childSurface->w,
            .h = childSurface->h,
        };

        /* Expand the canvas to cover right/bottom overflow, but cap the growth
         * at the display extent so a popup mapped far off-screen cannot request
         * an oversized SDL_CreateRGBSurfaceWithFormat allocation. Left/top
         * overflow is handled by SDL_BlitSurface, which clips a negative dst.
         */
        WindowStruct *screenStruct = GET_WINDOW_STRUCT(SCREEN_WINDOW);
        int64_t capW = screenStruct ? (int64_t) screenStruct->w : right;
        int64_t capH = screenStruct ? (int64_t) screenStruct->h : bottom;
        if (capW < composed->w)
            capW = composed->w;
        if (capH < composed->h)
            capH = composed->h;
        if (right > capW)
            right = capW;
        if (bottom > capH)
            bottom = capH;
        if (right > composed->w || bottom > composed->h) {
            int expandedW = right > composed->w ? (int) right : composed->w;
            int expandedH = bottom > composed->h ? (int) bottom : composed->h;
            SDL_Surface *expanded = SDL_CreateRGBSurfaceWithFormat(
                0, expandedW, expandedH, 32, XC_SURFACE_FMT_ENUM(composed));
            if (expanded) {
                SDL_BlitSurface(composed, NULL, expanded, NULL);
                SDL_FreeSurface(composed);
                composed = expanded;
            }
        }
        SDL_BlitSurface(childSurface, NULL, composed, &dst);
        SDL_FreeSurface(childSurface);
    }
    return composed;
}

int snapshotHandleEvent(const SDL_Event *event)
{
    SnapshotEnvelope *env = (SnapshotEnvelope *) event->user.data1;
    if (snapshotEventIsStale(env->generation)) {
        LOG("snapshot: dropping stale event gen=%llu cur=%llu\n",
            (unsigned long long) env->generation,
            (unsigned long long) snapshotGeneration);
        free(env->path);
        free(env);
        return -5;
    }
    char *path = env->path;
    int rc = 0;
    SDL_Surface *ownedSurface = NULL;
    SDL_Surface *composed = NULL;
    Uint32 winId = replayTargetWindowId();
    SDL_Window *win = (winId != 0) ? SDL_GetWindowFromID(winId) : NULL;
    if (!win) {
        LOG("snapshot: no target window (winId=%u)\n", winId);
        rc = -1;
        goto signal;
    }
    drawWindowDataToScreen();

    /* A window on the accelerated present path must never touch
     * SDL_GetWindowSurface (it is mutually exclusive with the per-window
     * renderer, see WindowStruct.presentRenderer). Some backends refuse the
     * call, but others (SDL3 on Windows) hand back a separate, never-presented
     * framebuffer, which would save a black image. Read the X window's pixels
     * back from the backing renderer instead.
     */
    Window targetWindow = getWindowFromId(winId);
    WindowStruct *targetStruct =
        targetWindow != None ? GET_WINDOW_STRUCT(targetWindow) : NULL;
    Bool accelerated = targetStruct && targetStruct->presentRenderer &&
                       !targetStruct->presentUsesSoftware;
    SDL_Surface *surface = accelerated ? NULL : SDL_GetWindowSurface(win);
    if (!surface) {
        if (!accelerated)
            LOG("snapshot: SDL_GetWindowSurface failed: %s\n", SDL_GetError());
        if (targetWindow != None) {
            SDL_Renderer *renderer = getWindowRenderer(targetWindow);
            if (targetStruct) {
                SDL_Rect rect = {
                    .x = 0,
                    .y = 0,
                    .w = (int) targetStruct->w,
                    .h = (int) targetStruct->h,
                };
                surface = getRenderSurfaceRect(renderer, &rect);
            }
            ownedSurface = surface;
        }
        if (!surface) {
            LOG("snapshot: render-surface fallback failed\n");
            rc = -3;
            goto signal;
        }
    }

    /* Fold any mapped popup windows (Qt menus etc.) into the saved image so the
     * single-window read matches the system side's whole-screen capture.
     */
    composed = composeOverlayPopups(surface, getWindowFromId(winId));
    SDL_Surface *saveSurface = composed ? composed : surface;

    /* SDL_SaveBMP writes incrementally to the open file, so a runner that polls
     * for this path can observe a non-empty but truncated BMP and fail to
     * decode it (PIL "image file is truncated"). Write to a temp file and
     * rename into place; rename is atomic within one filesystem, so the reader
     * sees either no file or the complete one.
     */
    size_t pathLen = strlen(path);
    if (pathLen > SIZE_MAX - sizeof(".tmp")) {
        LOG("snapshot: path too long for temp suffix\n");
        rc = -3;
        goto signal;
    }
    char *tmpPath = malloc(pathLen + sizeof(".tmp"));
    if (!tmpPath) {
        LOG("snapshot: out of memory for temp path\n");
        rc = -3;
        goto signal;
    }
    memcpy(tmpPath, path, pathLen);
    memcpy(tmpPath + pathLen, ".tmp", sizeof(".tmp"));
    if (SDL_SaveBMP(saveSurface, tmpPath) != 0) {
        LOG("snapshot: SDL_SaveBMP(%s) failed: %s\n", tmpPath, SDL_GetError());
        free(tmpPath);
        rc = -3;
        goto signal;
    }
    if (rename(tmpPath, path) != 0) {
        LOG("snapshot: rename(%s -> %s) failed: %s\n", tmpPath, path,
            strerror(errno));
        free(tmpPath);
        rc = -3;
        goto signal;
    }
    free(tmpPath);
    LOG("snapshot: wrote %s (%dx%d)\n", path, saveSurface->w, saveSurface->h);
signal:
    if (composed)
        SDL_FreeSurface(composed);
    if (ownedSurface)
        SDL_FreeSurface(ownedSurface);
    signalSnapshotResult(env->generation, rc);
    free(path);
    free(env);
    return rc;
}

/* Resize round-trip uses the same global cond+mutex as snapshot since the
 * replay engine issues both serially. A single SDL_RegisterEvents type id is
 * shared with the snapshot path (the dispatch in convertEvent keys off
 * user.code, not event type).
 */
int snapshotHandleResizeEvent(Display *display, const SDL_Event *event)
{
    SnapshotEnvelope *env = (SnapshotEnvelope *) event->user.data1;
    if (snapshotEventIsStale(env->generation)) {
        LOG("resize: dropping stale event gen=%llu cur=%llu\n",
            (unsigned long long) env->generation,
            (unsigned long long) snapshotGeneration);
        free(env);
        return -5;
    }
    int width = env->intA;
    int height = env->intB;
    int rc = 0;
    Uint32 winId = replayTargetWindowId();
    SDL_Window *win = (winId != 0) ? SDL_GetWindowFromID(winId) : NULL;
    if (!win) {
        LOG("resize: no target window (winId=%u)\n", winId);
        rc = -1;
    } else {
        Window xwin = getWindowFromId(winId);
        if (xwin == None) {
            LOG("resize: no X window for SDL target %u\n", winId);
            rc = -1;
            goto signal;
        }
        SDL_SetWindowSize(win, width, height);
        LOG("resize: target window %u -> %dx%d\n", winId, width, height);
        postSyntheticWindowResize(display, xwin, width, height);
    }
signal:
    signalSnapshotResult(env->generation, rc);
    free(env);
    return rc;
}

int snapshotRequestResizeAndWait(int width, int height)
{
    if (width <= 0 || height <= 0)
        return -1;
    SnapshotEnvelope *env = calloc(1, sizeof(*env));
    if (!env)
        return -1;
    env->intA = width;
    env->intB = height;
    Uint32 eventType = 0;
    uint64_t generation = 0;
    if (!prepareSnapshotRoundTrip("resize", &eventType, &generation)) {
        free(env);
        return -2;
    }
    env->generation = generation;
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = eventType;
    ev.user.code = RESIZE_EVENT_CODE;
    ev.user.data1 = env;
    int pushRc = SDL_PushEvent(&ev);
    LOG("resize: request %dx%d pushRc=%d\n", width, height, pushRc);
    if (pushRc <= 0) {
        rollbackSnapshotGeneration(generation);
        free(env);
        return -2;
    }
    wakeEventPipeForExternalEvent(NULL);
    int waitRc = 0;
    int rc = waitSnapshotResult(&waitRc);
    LOG("resize: wait done rc=%d wait_rc=%d\n", rc, waitRc);
    return rc;
}

int snapshotHandleFocusAtEvent(Display *display, const SDL_Event *event)
{
    SnapshotEnvelope *env = (SnapshotEnvelope *) event->user.data1;
    if (snapshotEventIsStale(env->generation)) {
        LOG("focus-at: dropping stale event gen=%llu cur=%llu\n",
            (unsigned long long) env->generation,
            (unsigned long long) snapshotGeneration);
        free(env);
        return -5;
    }

    int x = env->intA, y = env->intB;
    int rc = 0;
    int rootX = 0, rootY = 0;
    if (!replayTargetTranslateLocal(x, y, &rootX, &rootY)) {
        LOG("focus-at: replayTargetTranslateLocal(%d, %d) failed\n", x, y);
        rc = -1;
        goto signal;
    }

    Window target = getContainingWindow(SCREEN_WINDOW, rootX, rootY);

    /* Reject SCREEN_WINDOW because getContainingWindow falls back to the
     * starting window when no child contains the point, which would shift X
     * focus to the synthetic root. Reject None for the obvious reason.
     */
    if (target == None || target == SCREEN_WINDOW) {
        LOG("focus-at: no real window at (%d, %d) -> (%d, %d)\n", x, y, rootX,
            rootY);
        rc = -1;
        goto signal;
    }
    XSetInputFocus(display, target, RevertToNone, CurrentTime);
    LOG("focus-at: focus -> 0x%lx at (%d, %d)\n", target, rootX, rootY);
signal:
    signalSnapshotResult(env->generation, rc);
    free(env);
    return rc;
}

int snapshotRequestFocusAtAndWait(int x, int y)
{
    SnapshotEnvelope *env = calloc(1, sizeof(*env));
    if (!env)
        return -1;

    env->intA = x, env->intB = y;
    Uint32 eventType = 0;
    uint64_t generation = 0;
    if (!prepareSnapshotRoundTrip("focus-at", &eventType, &generation)) {
        free(env);
        return -2;
    }
    env->generation = generation;
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = eventType;
    ev.user.code = FOCUS_AT_EVENT_CODE;
    ev.user.data1 = env;
    int pushRc = SDL_PushEvent(&ev);
    LOG("focus-at: request (%d, %d) pushRc=%d\n", x, y, pushRc);
    if (pushRc <= 0) {
        rollbackSnapshotGeneration(generation);
        free(env);
        return -2;
    }
    wakeEventPipeForExternalEvent(NULL);
    int waitRc = 0;
    int rc = waitSnapshotResult(&waitRc);
    LOG("focus-at: wait done rc=%d wait_rc=%d\n", rc, waitRc);
    return rc;
}

int snapshotRequestAndWait(const char *path)
{
    if (!path || !*path)
        return -1;
    SnapshotEnvelope *env = calloc(1, sizeof(*env));
    if (!env)
        return -1;
    env->path = strdup(path);
    if (!env->path) {
        free(env);
        return -1;
    }
    Uint32 eventType = 0;
    uint64_t generation = 0;
    if (!prepareSnapshotRoundTrip("snapshot", &eventType, &generation)) {
        free(env->path);
        free(env);
        return -2;
    }
    env->generation = generation;
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = eventType;
    ev.user.code = SNAPSHOT_EVENT_CODE;
    ev.user.data1 = env;
    int pushRc = SDL_PushEvent(&ev);
    LOG("snapshot: request path=%s type=%u pushRc=%d\n", path, eventType,
        pushRc);
    if (pushRc <= 0) {
        rollbackSnapshotGeneration(generation);
        free(env->path);
        free(env);
        return -2;
    }
    wakeEventPipeForExternalEvent(NULL);
    int waitRc = 0;
    int rc = waitSnapshotResult(&waitRc);
    LOG("snapshot: wait done rc=%d wait_rc=%d\n", rc, waitRc);
    return rc;
}
